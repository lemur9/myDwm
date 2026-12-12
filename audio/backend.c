#include "audio.h"
#include <pulse/ext-stream-restore.h>
#include <string.h>

/* All libpulse work is confined to the service thread. Subscription callbacks
 * only mark the cache dirty; they never issue nested queries or writes.
 * Bounded waits pump only libpulse, not GTK/IPC, so commands stay serialized. */
struct Backend {
	pa_mainloop *loop;
	pa_context *context;
	gboolean dirty, failed, subscribed;
	gint64 reconnect_at;
};

static void
changed(pa_context *c, pa_subscription_event_type_t event, uint32_t id, void *data)
{
	(void)c;
	(void)event;
	(void)id;
	((Backend *)data)->dirty = TRUE;
}
static void
context_changed(pa_context *c, void *data)
{
	(void)c;
	((Backend *)data)->dirty = TRUE;
}

static void
reset(Backend *b)
{
	b->subscribed = FALSE;
	if (b->context) {
		pa_context_set_state_callback(b->context, NULL, NULL);
		pa_context_set_subscribe_callback(b->context, NULL, NULL);
		pa_context_disconnect(b->context);
		pa_context_unref(b->context);
		b->context = NULL;
	}
	b->reconnect_at = g_get_monotonic_time() + G_USEC_PER_SEC;
}

static void
connect_backend(Backend *b)
{
	b->context = pa_context_new(pa_mainloop_get_api(b->loop), "dwm-smart-audio-c");
	pa_context_set_state_callback(b->context, context_changed, b);
	if (pa_context_connect(b->context, NULL, PA_CONTEXT_NOAUTOSPAWN, NULL) < 0)
		reset(b);
}

Backend *
backend_new(void)
{
	Backend *b = g_new0(Backend, 1);
	b->loop = pa_mainloop_new();
	b->dirty = TRUE;
	connect_backend(b);
	return b;
}

void
backend_free(Backend *b)
{
	if (!b)
		return;
	reset(b);
	pa_mainloop_free(b->loop);
	g_free(b);
}

gboolean
backend_online(Backend *b)
{
	return b->context && pa_context_get_state(b->context) == PA_CONTEXT_READY;
}

gboolean
backend_pump(Backend *b)
{
	if (!b->context && g_get_monotonic_time() >= b->reconnect_at)
		connect_backend(b);
	/* Drain a bounded number of pending events without starving GTK or IPC. */
	for (int i = 0; i < 32; i++)
		if (pa_mainloop_iterate(b->loop, 0, NULL) <= 0)
			break;
	if (b->context && !PA_CONTEXT_IS_GOOD(pa_context_get_state(b->context))) {
		reset(b);
		b->dirty = TRUE;
	}
	gboolean dirty = b->dirty;
	b->dirty = FALSE;
	return dirty;
}

static gboolean
wait_operation(Backend *b, pa_operation *operation, GError **error)
{
	if (!operation) {
		g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_FAILED, "无法提交音频操作");
		return FALSE;
	}
	gint64 deadline = g_get_monotonic_time() + 2 * G_USEC_PER_SEC;
	while (pa_operation_get_state(operation) == PA_OPERATION_RUNNING && backend_online(b) &&
	       g_get_monotonic_time() < deadline) {
		pa_mainloop_iterate(b->loop, 0, NULL);
		g_usleep(500);
	}
	gboolean ok = backend_online(b) && pa_operation_get_state(operation) == PA_OPERATION_DONE &&
		      !b->failed;
	if (!ok) {
		pa_operation_cancel(operation);
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED, "音频操作失败或超时：%s",
			    pa_strerror(b->context ? pa_context_errno(b->context)
						   : PA_ERR_CONNECTIONTERMINATED));
	}
	pa_operation_unref(operation);
	return ok;
}

static gboolean
ready(Backend *b, GError **error)
{
	if (backend_online(b)) {
		b->failed = FALSE;
		return TRUE;
	}
	g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_CONNECTED,
			    "PulseAudio 未连接，正在等待恢复");
	return FALSE;
}

typedef struct {
	Backend *backend;
	Snapshot *snapshot;
} Query;
static void
server_info(pa_context *c, const pa_server_info *info, void *data)
{
	(void)c;
	Query *q = data;
	if (info)
		q->snapshot->default_sink = g_strdup(info->default_sink_name);
	else
		q->backend->failed = TRUE;
}

static void
sink_info(pa_context *c, const pa_sink_info *info, int end, void *data)
{
	(void)c;
	Query *q = data;
	if (end < 0)
		q->backend->failed = TRUE;
	if (end || !info)
		return;
	Snapshot *snapshot = q->snapshot;
	Sink *s = g_new0(Sink, 1);
	s->id = info->index;
	s->name = g_strdup(info->name);
	s->label = clean_text(info->description ? info->description : info->name, 120);
	s->muted = info->mute;
	s->volume = info->volume;
	s->available =
	    (!info->active_port || info->active_port->available != PA_PORT_AVAILABLE_NO) &&
	    info->state != PA_SINK_INVALID_STATE && strcmp(info->name, "auto_null") != 0;
	g_ptr_array_add(snapshot->sinks, s);
}

static const char *
property(pa_proplist *p, const char *key)
{
	const char *value = pa_proplist_gets(p, key);
	return value ? value : "";
}

static void
stream_info(pa_context *c, const pa_sink_input_info *info, int end, void *data)
{
	(void)c;
	Query *q = data;
	if (end < 0)
		q->backend->failed = TRUE;
	if (end || !info)
		return;
	Snapshot *snapshot = q->snapshot;
	Stream *s = g_new0(Stream, 1);
	s->id = info->index;
	s->sink = info->sink;
	s->volume = info->volume;
	s->muted = info->mute;
	s->corked = info->corked;
	s->writable = info->has_volume && info->volume_writable;
	const char *name = property(info->proplist, PA_PROP_APPLICATION_NAME);
	if (!*name)
		name = info->name ? info->name : "未知应用";
	s->name = clean_text(name, 100);
	s->key =
	    application_key(property(info->proplist, PA_PROP_APPLICATION_ID),
			    property(info->proplist, PA_PROP_APPLICATION_PROCESS_BINARY), name);
	s->media = clean_text(property(info->proplist, PA_PROP_MEDIA_NAME), 160);
	s->icon = clean_text(property(info->proplist, PA_PROP_APPLICATION_ICON_NAME), 100);
	s->restore = g_strdup(property(info->proplist, "module-stream-restore.id"));
	s->pid = (pid_t)g_ascii_strtoll(property(info->proplist, PA_PROP_APPLICATION_PROCESS_ID),
					NULL, 10);
	g_ptr_array_add(snapshot->streams, s);
}

static void
success(pa_context *c, int ok, void *data)
{
	(void)c;
	if (!ok)
		((Backend *)data)->failed = TRUE;
}

Snapshot *
backend_snapshot(Backend *b, GError **error)
{
	if (!ready(b, error))
		return NULL;
	/* Subscribe and await its acknowledgement BEFORE the initial snapshot.
	 * Otherwise a stream created between the list reply and subscription can
	 * be missed forever, especially immediately after a server reconnect. */
	if (!b->subscribed) {
		pa_context_set_subscribe_callback(b->context, changed, b);
		if (!wait_operation(b,
				    pa_context_subscribe(b->context,
							 PA_SUBSCRIPTION_MASK_SINK |
							     PA_SUBSCRIPTION_MASK_SINK_INPUT |
							     PA_SUBSCRIPTION_MASK_SERVER |
							     PA_SUBSCRIPTION_MASK_CARD,
							 success, b),
				    error))
			return NULL;
		b->subscribed = TRUE;
	}
	Snapshot *s = snapshot_new();
	Query query = {b, s};
	if (!wait_operation(b, pa_context_get_server_info(b->context, server_info, &query),
			    error) ||
	    !s->default_sink ||
	    !wait_operation(b, pa_context_get_sink_info_list(b->context, sink_info, &query),
			    error) ||
	    !wait_operation(b, pa_context_get_sink_input_info_list(b->context, stream_info, &query),
			    error)) {
		if (error && !*error)
			g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_FAILED,
					    "无法读取音频状态");
		snapshot_free(s);
		return NULL;
	}
	return s;
}

gboolean
backend_volume(Backend *b, gboolean sink, uint32_t id, pa_cvolume volume, int percent,
	       GError **error)
{
	if (!ready(b, error))
		return FALSE;
	/* Scale a copy of the channel volumes from this command's snapshot. */
	pa_cvolume_scale(&volume,
			 (pa_volume_t)(CLAMP(percent, 0, 100) * (double)PA_VOLUME_NORM / 100.0));
	return wait_operation(
	    b,
	    sink ? pa_context_set_sink_volume_by_index(b->context, id, &volume, success, b)
		 : pa_context_set_sink_input_volume(b->context, id, &volume, success, b),
	    error);
}

gboolean
backend_mute(Backend *b, gboolean sink, uint32_t id, gboolean muted, GError **error)
{
	if (!ready(b, error))
		return FALSE;
	return wait_operation(
	    b,
	    sink ? pa_context_set_sink_mute_by_index(b->context, id, muted, success, b)
		 : pa_context_set_sink_input_mute(b->context, id, muted, success, b),
	    error);
}

gboolean
backend_move(Backend *b, uint32_t stream, uint32_t sink, GError **error)
{
	if (!ready(b, error))
		return FALSE;
	return wait_operation(
	    b, pa_context_move_sink_input_by_index(b->context, stream, sink, success, b), error);
}

gboolean
backend_default(Backend *b, const char *name, GError **error)
{
	if (!ready(b, error))
		return FALSE;
	return wait_operation(b, pa_context_set_default_sink(b->context, name, success, b), error);
}

typedef struct {
	Backend *backend;
	App *app;
	GPtrArray *operations;
} Forget;
static void
restore_info(pa_context *c, const pa_ext_stream_restore_info *info, int end, void *data)
{
	Forget *f = data;
	if (end < 0) {
		f->backend->failed = TRUE;
		return;
	}
	if (end || !info)
		return;
	for (guint i = 0; i < f->app->streams->len; i++) {
		Stream *s = g_ptr_array_index(f->app->streams, i);
		if (s->restore && *s->restore && strcmp(s->restore, info->name) == 0) {
			pa_ext_stream_restore_info copy = *info;
			copy.device = NULL;
			/* Queue, do not wait or nest a mainloop inside the callback. */
			pa_operation *operation = pa_ext_stream_restore_write(
			    c, PA_UPDATE_REPLACE, &copy, 1, 0, success, f->backend);
			if (operation)
				g_ptr_array_add(f->operations, operation);
			else
				f->backend->failed = TRUE;
			break;
		}
	}
}

gboolean
backend_forget(Backend *b, App *app, GError **error)
{
	if (!ready(b, error))
		return FALSE;
	Forget f = {b, app, g_ptr_array_new()};
	gboolean ok =
	    wait_operation(b, pa_ext_stream_restore_read(b->context, restore_info, &f), error);
	for (guint i = 0; i < f.operations->len; i++) {
		pa_operation *operation = g_ptr_array_index(f.operations, i);
		if (ok)
			ok = wait_operation(b, operation, error);
		else {
			pa_operation_cancel(operation);
			pa_operation_unref(operation);
		}
	}
	g_ptr_array_unref(f.operations);
	return ok;
}
