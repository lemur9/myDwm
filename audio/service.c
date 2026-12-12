#define _POSIX_C_SOURCE 200809L
#include "audio.h"
#include <X11/Xatom.h>
#include <X11/extensions/XInput2.h>
#include <errno.h>
#include <fcntl.h>
#include <glib-unix.h>
#include <glib/gstdio.h>
#include <signal.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <unistd.h>

static void focus_update(Service *s);

void
notify_audio(const char *title, const char *body, int volume)
{
	char *escaped = g_markup_escape_text(body ? body : "", -1);
	char *hint = g_strdup_printf("int:value:%d", CLAMP(volume, 0, 100));
	const char *argv[] = {"notify-send",
			      "--app-name=dwm-audio",
			      "--replace-id=9527",
			      "--expire-time=2400",
			      "--icon=audio-volume-high",
			      volume >= 0 ? "--hint" : "--",
			      volume >= 0 ? hint : title,
			      volume >= 0 ? "--" : escaped,
			      volume >= 0 ? title : NULL,
			      volume >= 0 ? escaped : NULL,
			      NULL};
	g_spawn_async(NULL, (char **)argv, NULL,
		      G_SPAWN_SEARCH_PATH | G_SPAWN_STDOUT_TO_DEV_NULL | G_SPAWN_STDERR_TO_DEV_NULL,
		      NULL, NULL, NULL, NULL);
	g_free(escaped);
	g_free(hint);
}

static void
set_service_error(Service *s, const char *message)
{
	g_free(s->error);
	s->error = g_strdup(message);
}

static gboolean
apply_routes(Service *s)
{
	gboolean moved = FALSE;
	GHashTableIter iter;
	gpointer key, name;
	g_hash_table_iter_init(&iter, s->temporary_outputs);
	while (g_hash_table_iter_next(&iter, &key, &name)) {
		Sink *sink = find_sink(s->snapshot, name);
		if (!sink || !sink->available || !find_app(s->snapshot, key))
			g_hash_table_iter_remove(&iter);
	}
	for (guint i = 0; i < s->snapshot->apps->len; i++) {
		App *app = g_ptr_array_index(s->snapshot->apps, i);
		const char *temporary = g_hash_table_lookup(s->temporary_outputs, app->key);
		char *preferred = temporary ? NULL : preference_sink(s, app->key);
		if (!temporary && !preferred)
			continue;
		Sink *target = find_sink(s->snapshot, temporary ? temporary : preferred);
		gboolean restoring = target && target->available;
		if (!restoring)
			target = fallback_sink(s->snapshot);
		if (target) {
			gboolean changed = FALSE, failed = FALSE;
			for (guint j = 0; j < app->streams->len; j++) {
				Stream *stream = g_ptr_array_index(app->streams, j);
				if (stream->sink == target->id)
					continue;
				GError *error = NULL;
				if (backend_move(s->backend, stream->id, target->id, &error))
					changed = TRUE;
				else {
					failed = TRUE;
					set_service_error(s, error->message);
					g_clear_error(&error);
					break;
				}
			}
			if (changed) {
				moved = TRUE;
				char *body =
				    g_strdup_printf("%s → %s%s", app->name, target->label,
						    failed	? "（部分操作失败）"
						    : temporary ? " · 临时输出"
						    : restoring ? " · 已应用偏好"
								: " · 偏好设备不可用，已自动回退");
				notify_audio("应用输出更新", body, -1);
				g_free(body);
			}
		}
		g_free(preferred);
	}
	return moved;
}

static gboolean
service_refresh(Service *s)
{
	if (s->refreshing)
		return s->online;
	s->refreshing = TRUE;
	GError *error = NULL;
	Snapshot *fresh = backend_snapshot(s->backend, &error);
	s->online = fresh != NULL;
	if (fresh) {
		group_apps(fresh, s->focus_pid);
		snapshot_free(s->snapshot);
		s->snapshot = fresh;
		set_service_error(s, s->preference_error);
		if (apply_routes(s)) {
			fresh = backend_snapshot(s->backend, &error);
			if (fresh) {
				group_apps(fresh, s->focus_pid);
				snapshot_free(s->snapshot);
				s->snapshot = fresh;
			} else {
				s->online = FALSE;
				set_service_error(s, error ? error->message : "音频状态读取失败");
			}
		}
	} else {
		set_service_error(s, error ? error->message : "PulseAudio 未连接");
		snapshot_free(s->snapshot);
		s->snapshot = snapshot_new();
	}
	update_playback_target(s);
	g_clear_error(&error);
	s->panel_dirty = TRUE;
	s->refreshing = FALSE;
	return s->online;
}

static char *
service_status(Service *s)
{
	if (!s->online)
		return g_strdup(AUDIO_OFFLINE);
	Target t = select_target(s);
	if (t.kind == TARGET_NONE)
		return g_strdup("");
	char *name = clean_text(target_name(s, t), 12);
	char *result;
	if (t.kind == TARGET_APP) {
		result = g_strdup_printf(" %s %s %d%%%s", app_muted(t.app) ? "" : "",
					 name, app_volume(t.app), app_mixed(t.app) ? " ≠" : "");
	} else if (t.kind == TARGET_SINK)
		result = g_strdup_printf("%s %s %d%%", t.sink->muted ? "" : "", name,
					 volume_percent(&t.sink->volume));
	else
		result = g_strdup_printf("%s%s%s", s->lock_key ? " " : " ", name,
					 t.kind == TARGET_MISSING ? " 不可用" : "");
	g_free(name);
	return result;
}

static char *
service_state(Service *s)
{
	Target t = select_target(s);
	GString *out = g_string_new("{\"online\":");
	g_string_append(out, s->online ? "true" : "false");
	g_string_append(out, ",\"error\":");
	json_string(out, s->error);
	g_string_append(out, ",\"lock\":");
	json_string(out, s->lock_key);
	g_string_append(out, ",\"auto_lock\":");
	json_string(out, s->auto_lock_key);
	g_string_append(out, ",\"default_sink\":");
	json_string(out, s->snapshot->default_sink);
	g_string_append_printf(out, ",\"target_kind\":%d,\"target\":", t.kind);
	json_string(out, t.app ? t.app->key : t.sink ? t.sink->name : target_name(s, t));
	g_string_append(out, ",\"apps\":[");
	for (guint i = 0; i < s->snapshot->apps->len; i++) {
		App *app = g_ptr_array_index(s->snapshot->apps, i);
		if (i)
			g_string_append_c(out, ',');
		g_string_append(out, "{\"key\":");
		json_string(out, app->key);
		g_string_append(out, ",\"name\":");
		json_string(out, app->name);
		char *preferred = preference_sink(s, app->key);
		g_string_append(out, ",\"preferred_sink\":");
		json_string(out, preferred);
		g_free(preferred);
		g_string_append_printf(out,
				       ",\"active\":%s,\"playing\":%s,\"volume\":%d,\"muted\":%s,"
				       "\"mixed\":%s,\"streams\":[",
				       app->active ? "true" : "false",
				       app->playing ? "true" : "false", app_volume(app),
				       app_muted(app) ? "true" : "false",
				       app_mixed(app) ? "true" : "false");
		for (guint j = 0; j < app->streams->len; j++) {
			Stream *stream = g_ptr_array_index(app->streams, j);
			if (j)
				g_string_append_c(out, ',');
			g_string_append_printf(
			    out,
			    "{\"id\":%u,\"sink\":%u,\"volume\":%d,\"muted\":%s,\"writable\":%s,"
			    "\"corked\":%s,\"media\":",
			    stream->id, stream->sink, volume_percent(&stream->volume),
			    stream->muted ? "true" : "false", stream->writable ? "true" : "false",
			    stream->corked ? "true" : "false");
			json_string(out, stream->media);
			g_string_append_c(out, '}');
		}
		g_string_append(out, "]}");
	}
	g_string_append(out, "],\"sinks\":[");
	for (guint i = 0; i < s->snapshot->sinks->len; i++) {
		Sink *sink = g_ptr_array_index(s->snapshot->sinks, i);
		if (i)
			g_string_append_c(out, ',');
		g_string_append_printf(out, "{\"id\":%u,\"name\":", sink->id);
		json_string(out, sink->name);
		g_string_append(out, ",\"label\":");
		json_string(out, sink->label);
		g_string_append_printf(out, ",\"available\":%s,\"volume\":%d,\"muted\":%s}",
				       sink->available ? "true" : "false",
				       volume_percent(&sink->volume),
				       sink->muted ? "true" : "false");
	}
	g_string_append(out, "]}");
	return g_string_free(out, FALSE);
}

static gboolean
integer_arg(const char *text, int low, int high, int *result)
{
	char *end;
	if (!text || !*text)
		return FALSE;
	errno = 0;
	gint64 value = g_ascii_strtoll(text, &end, 10);
	if (errno || *end || value < low || value > high)
		return FALSE;
	*result = (int)value;
	return TRUE;
}

static gboolean
control(Service *s, Target t, const char *op, int value, gboolean relative, GError **error)
{
	if ((t.kind != TARGET_APP && t.kind != TARGET_SINK) || (t.kind == TARGET_APP && !t.app) ||
	    (t.kind == TARGET_SINK && !t.sink)) {
		g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND, "音频目标不可用");
		return FALSE;
	}
	gboolean muting = strcmp(op, "mute") == 0 || strcmp(op, "set-mute") == 0;
	gboolean toggle = strcmp(op, "mute") == 0;
	gboolean mute =
	    toggle ? !(t.kind == TARGET_APP ? app_muted(t.app) : t.sink->muted) : value != 0;
	gboolean ok = TRUE;
	if (t.kind == TARGET_APP) {
		for (guint i = 0; ok && i < t.app->streams->len; i++) {
			Stream *stream = g_ptr_array_index(t.app->streams, i);
			if (!stream->writable)
				continue;
			int next =
			    CLAMP((relative ? volume_percent(&stream->volume) : 0) + value, 0, 100);
			ok = muting ? backend_mute(s->backend, FALSE, stream->id, mute, error)
				    : backend_volume(s->backend, FALSE, stream->id, stream->volume,
						     next, error);
		}
	} else {
		int next = CLAMP((relative ? volume_percent(&t.sink->volume) : 0) + value, 0, 100);
		ok = muting ? backend_mute(s->backend, TRUE, t.sink->id, mute, error)
			    : backend_volume(s->backend, TRUE, t.sink->id, t.sink->volume,
					     next, error);
	}
	return ok;
}

static gboolean
move_streams(Service *s, App *app, Sink *sink, GError **error)
{
	for (guint i = 0; i < app->streams->len; i++) {
		Stream *stream = g_ptr_array_index(app->streams, i);
		if (stream->sink != sink->id &&
		    !backend_move(s->backend, stream->id, sink->id, error))
			return FALSE;
	}
	return TRUE;
}

static gboolean
route_app(Service *s, App *app, Sink *sink, gboolean remember, GError **error)
{
	if (!move_streams(s, app, sink, error))
		return FALSE;
	if (remember && !preference_set(s, app->key, app->name, sink->name, error))
		return FALSE;
	char *preferred = preference_sink(s, app->key);
	if (g_strcmp0(preferred, sink->name) == 0)
		g_hash_table_remove(s->temporary_outputs, app->key);
	else
		g_hash_table_replace(s->temporary_outputs, g_strdup(app->key), g_strdup(sink->name));
	g_free(preferred);
	return TRUE;
}

static gboolean
invalid_command(char **reply)
{
	*reply = g_strdup("无效命令或参数；请执行 audioctl help");
	return FALSE;
}

static gboolean
adjust_target(Service *s, int argc, const char *const *argv, char **reply)
{
	const char *op = argv[0];
	gboolean adjust = strcmp(op, "adjust") == 0, device = FALSE, pointer = FALSE;
	int value = 0, base = adjust ? 2 : 1;
	if (adjust && (argc < 2 || !integer_arg(argv[1], -100, 100, &value)))
		return invalid_command(reply);
	for (int i = base; i < argc; i++) {
		if (strcmp(argv[i], "--device") == 0 && !device)
			device = TRUE;
		else if (strcmp(argv[i], "--pointer") == 0 && !pointer)
			pointer = TRUE;
		else
			return invalid_command(reply);
	}
	Target t = device ? default_device_target(s->snapshot) : select_target(s);
	if (t.kind == TARGET_CHOOSE) {
		panel_open(s, "apps", TRUE, pointer, FALSE);
		*reply = g_strdup("选择并锁定应用；本次操作未改变音量或静音");
		return TRUE;
	}
	if (t.kind != TARGET_APP && t.kind != TARGET_SINK) {
		*reply = g_strdup(t.kind == TARGET_MISSING
				      ? "锁定应用当前不可用，请解锁或等待恢复"
				      : "没有可用输出设备");
		return FALSE;
	}
	/* Keep only stable identifiers across the post-write refresh. */
	g_autofree char *key = g_strdup(t.app ? t.app->key : t.sink->name);
	g_autofree char *body = t.app ? app_output(s->snapshot, t.app) : g_strdup("默认输出设备");
	g_autoptr(GError) error = NULL;
	gboolean ok = control(s, t, op, value, adjust, &error);
	service_refresh(s);
	if (!ok) {
		*reply = g_strdup(error ? error->message : "声音操作失败");
		return FALSE;
	}
	App *app = t.kind == TARGET_APP ? find_app(s->snapshot, key) : NULL;
	Sink *sink = t.kind == TARGET_SINK ? find_sink(s->snapshot, key) : NULL;
	if (!s->online || (!app && !sink)) {
		*reply = g_strdup("操作后无法确认音频状态");
		return FALSE;
	}
	const char *name = app ? app->name : sink->label;
	int volume = app ? app_volume(app) : volume_percent(&sink->volume);
	gboolean muted = app ? app_muted(app) : sink->muted;
	*reply = muted ? g_strdup_printf("%s · 已静音", name)
		       : g_strdup_printf("%s · %d%%", name, volume);
	notify_audio(*reply, body, volume);
	return TRUE;
}

static gboolean
update_output(Service *s, int argc, const char *const *argv, char **reply)
{
	const char *op = argv[0];
	GError *error = NULL;
	gboolean ok = FALSE;
	char *title = NULL, *body = NULL;
	if (strcmp(op, "lock") == 0 && argc == 2) {
		App *app = find_app(s->snapshot, argv[1]);
		if (!app_writable(app))
			goto unavailable;
		g_free(s->lock_key);
		g_free(s->lock_name);
		s->lock_key = g_strdup(app->key);
		s->lock_name = g_strdup(app->name);
		update_playback_target(s);
		title = g_strdup_printf("已锁定 %s", app->name);
		body = g_strdup("切换窗口不会改变控制目标");
		ok = TRUE;
	} else if ((strcmp(op, "route") == 0 || strcmp(op, "move") == 0) && argc == 3) {
		App *app = find_app(s->snapshot, argv[1]);
		Sink *sink = find_sink(s->snapshot, argv[2]);
		if (!app || !sink || !sink->available)
			goto unavailable;
		title = g_strdup(app->name);
		gboolean remember = strcmp(op, "route") == 0;
		body = g_strdup_printf("→ %s%s", sink->label, remember ? " · 已记住输出" : "");
		ok = route_app(s, app, sink, remember, &error);
	} else if (strcmp(op, "forget") == 0 && argc == 2) {
		App *app = find_app(s->snapshot, argv[1]);
		if (!app)
			goto unavailable;
		ok = backend_forget(s->backend, app, &error);
		if (ok)
			ok = preference_set(s, app->key, app->name, NULL, &error);
		if (ok)
			g_hash_table_remove(s->temporary_outputs, app->key);
		Sink *sink = find_sink(s->snapshot, s->snapshot->default_sink);
		if (ok && sink && sink->available)
			ok = move_streams(s, app, sink, &error);
	} else if (strcmp(op, "default") == 0 && argc == 2) {
		Sink *sink = find_sink(s->snapshot, argv[1]);
		if (!sink || !sink->available)
			goto unavailable;
		ok = backend_default(s->backend, sink->name, &error);
		/* Explicitly move unremembered apps; remembered apps keep their routing. */
		for (guint i = 0; ok && i < s->snapshot->apps->len; i++) {
			App *app = g_ptr_array_index(s->snapshot->apps, i);
			char *preferred = preference_sink(s, app->key);
			if (!preferred && !g_hash_table_contains(s->temporary_outputs, app->key))
				ok = move_streams(s, app, sink, &error);
			g_free(preferred);
		}
	} else if ((strcmp(op, "set-volume") == 0 || strcmp(op, "set-mute") == 0) &&
		   (argc == 4 || argc == 5)) {
		int value;
		gboolean muting = strcmp(op, "set-mute") == 0;
		if (!integer_arg(argv[3], 0, muting ? 1 : 100, &value))
			return invalid_command(reply);
		Target t = {TARGET_NONE, NULL, NULL};
		if (strcmp(argv[1], "app") == 0 && argc == 4) {
			t.app = find_app(s->snapshot, argv[2]);
			t.kind = TARGET_APP;
			if (!app_writable(t.app))
				goto unavailable;
		} else if (strcmp(argv[1], "sink") == 0 && argc == 4) {
			t.sink = find_sink(s->snapshot, argv[2]);
			t.kind = TARGET_SINK;
			if (!t.sink || !t.sink->available)
				goto unavailable;
		} else if (strcmp(argv[1], "stream") == 0 && argc == 5) {
			int id;
			if (!integer_arg(argv[2], 0, G_MAXINT, &id))
				return invalid_command(reply);
			Stream *stream = find_stream(s->snapshot, (uint32_t)id);
			if (!stream || !stream->writable || strcmp(stream->key, argv[4]) != 0)
				goto unavailable;
			ok = muting ? backend_mute(s->backend, FALSE, stream->id, value, &error)
				    : backend_volume(s->backend, FALSE, stream->id, stream->volume,
						     value, &error);
			goto completed;
		} else
			return invalid_command(reply);
		ok = control(s, t, op, value, FALSE, &error);
	} else
		return invalid_command(reply);
completed:
	service_refresh(s);
	if (ok && !s->online) {
		ok = FALSE;
		g_set_error_literal(&error, G_IO_ERROR, G_IO_ERROR_FAILED,
				    "操作后无法确认音频状态");
	}
	if (ok) {
		*reply = g_strdup(title ? title : "已更新");
		if (title)
			notify_audio(title, body, -1);
	} else
		*reply = g_strdup(error ? error->message
					: "操作失败，部分流可能已经更新，请查看实际状态");
	g_clear_error(&error);
	g_free(title);
	g_free(body);
	return ok;
unavailable:
	*reply = g_strdup("应用、音频流或设备已不可用，请刷新后重试");
	return FALSE;
}

gboolean
service_command(Service *s, int argc, const char *const *argv, char **reply)
{
	if (!argc) {
		*reply = g_strdup("缺少命令");
		return FALSE;
	}
	focus_update(s);
	const char *op = argv[0];
	if (argc == 1 && strcmp(op, "ping") == 0) {
		*reply = g_strdup("ready");
		return TRUE;
	}
	if (argc == 1 && strcmp(op, "status") == 0) {
		*reply = service_status(s);
		return TRUE;
	}
	if (argc == 1 && strcmp(op, "state") == 0) {
		*reply = service_state(s);
		return TRUE;
	}
	if (argc == 1 && strcmp(op, "stop") == 0) {
		s->stopping = TRUE;
		*reply = g_strdup("stopped");
		return TRUE;
	}
	if (argc == 1 && strcmp(op, "unlock") == 0) {
		if (!s->lock_key) {
			*reply = g_strdup("当前没有手动锁定");
			return TRUE;
		}
		g_clear_pointer(&s->lock_key, g_free);
		g_clear_pointer(&s->lock_name, g_free);
		update_playback_target(s);
		s->panel_dirty = TRUE;
		*reply = g_strdup("已解除锁定");
		notify_audio(*reply, "恢复自动选择播放应用", -1);
		return TRUE;
	}
	if (strcmp(op, "panel") == 0 && argc <= 2 &&
	    (argc == 1 || strcmp(argv[1], "apps") == 0 || strcmp(argv[1], "devices") == 0)) {
		panel_open(s, argc == 2 ? argv[1] : "apps", FALSE, TRUE, TRUE);
		*reply = g_strdup("面板已切换");
		return TRUE;
	}
	if (!service_refresh(s)) {
		*reply = g_strdup(s->error);
		return FALSE;
	}
	if (strcmp(op, "adjust") == 0 || strcmp(op, "mute") == 0)
		return adjust_target(s, argc, argv, reply);

	return update_output(s, argc, argv, reply);
}

static int
ignore_x_error(Display *display, XErrorEvent *error)
{
	(void)display;
	(void)error;
	return 0;
}

static void
focus_update(Service *s)
{
	if (!s->display || s->panel)
		return;
	Atom type;
	int format;
	unsigned long count, remaining;
	unsigned char *data = NULL;
	Atom active = XInternAtom(s->display, "_NET_ACTIVE_WINDOW", False);
	Window window = None;
	if (XGetWindowProperty(s->display, DefaultRootWindow(s->display), active, 0, 1, False,
			       XA_WINDOW, &type, &format, &count, &remaining, &data) == Success &&
	    data && count == 1 && format == 32)
		window = *(Window *)data;
	if (data)
		XFree(data);
	pid_t pid = 0;
	if (window != None) {
		Atom pid_atom = XInternAtom(s->display, "_NET_WM_PID", False);
		data = NULL;
		if (XGetWindowProperty(s->display, window, pid_atom, 0, 1, False, XA_CARDINAL,
				       &type, &format, &count, &remaining, &data) == Success &&
		    data && count == 1 && format == 32)
			pid = (pid_t) * (unsigned long *)data;
		if (data)
			XFree(data);
	}
	s->focus_window = window;
	if (s->focus_pid != pid) {
		s->focus_pid = pid;
		group_apps(s->snapshot, pid);
		update_playback_target(s);
	}
}

static gboolean
tick(gpointer data)
{
	Service *s = data;
	if (s->stopping) {
		g_main_loop_quit(s->loop);
		return G_SOURCE_REMOVE;
	}
	if (s->display)
		while (XPending(s->display)) {
			XEvent event;
			XNextEvent(s->display, &event);
			if (event.type == GenericEvent && event.xcookie.extension == s->xi_opcode &&
			    XGetEventData(s->display, &event.xcookie)) {
				if (event.xcookie.evtype == XI_RawButtonPress) {
					const XIRawEvent *press = event.xcookie.data;
					/* Middle and right clicks on the bar toggle the panel via audioctl. */
					if (press->detail == Button1)
						panel_outside_click(s);
				}
				XFreeEventData(s->display, &event.xcookie);
			}
		}
	focus_update(s);
	gboolean changed = backend_pump(s->backend);
	if (changed || s->online != backend_online(s->backend))
		service_refresh(s);
	if (s->panel && s->panel_dirty)
		panel_sync(s);
	return G_SOURCE_CONTINUE;
}

typedef struct {
	Service *service;
	GSocketConnection *connection;
	GString *buffer;
	guint source, timeout;
} Peer;
static void
peer_free(Peer *p)
{
	if (p->source)
		g_source_remove(p->source);
	if (p->timeout)
		g_source_remove(p->timeout);
	g_io_stream_close(G_IO_STREAM(p->connection), NULL, NULL);
	g_object_unref(p->connection);
	g_string_free(p->buffer, TRUE);
	g_free(p);
}
static gboolean
peer_timeout(gpointer data)
{
	Peer *p = data;
	p->timeout = 0;
	peer_free(p);
	return G_SOURCE_REMOVE;
}
static gboolean
peer_read(gint fd, GIOCondition condition, gpointer data)
{
	Peer *p = data;
	char bytes[2048];
	ssize_t count = recv(fd, bytes, sizeof(bytes), MSG_DONTWAIT);
	if (count < 0 && (errno == EAGAIN || errno == EINTR))
		return G_SOURCE_CONTINUE;
	if (count <= 0 || (condition & G_IO_ERR)) {
		p->source = 0;
		peer_free(p);
		return G_SOURCE_REMOVE;
	}
	g_string_append_len(p->buffer, bytes, count);
	if (p->buffer->len > 8192) {
		p->source = 0;
		peer_free(p);
		return G_SOURCE_REMOVE;
	}
	char *newline = strchr(p->buffer->str, '\n');
	if (!newline)
		return G_SOURCE_CONTINUE;
	*newline = '\0';
	GError *error = NULL;
	GVariant *args =
	    g_variant_parse(G_VARIANT_TYPE_STRING_ARRAY, p->buffer->str, NULL, NULL, &error);
	char *message = NULL;
	gboolean ok = FALSE;
	if (args) {
		gsize argc;
		const char **argv = g_variant_get_strv(args, &argc);
		if (argc > 0 && argc <= 8)
			ok = service_command(p->service, (int)argc, argv, &message);
		g_free(argv);
		g_variant_unref(args);
	}
	if (!message)
		message = g_strdup(error ? error->message : "无效请求");
	g_clear_error(&error);
	GVariant *reply = g_variant_ref_sink(g_variant_new("(bs)", ok, message));
	char *wire = g_variant_print(reply, TRUE);
	char *line = g_strconcat(wire, "\n", NULL);
	/* Requests from our own UID only. Bound writes so a stalled peer cannot
	 * hold the service; GSocket's timeout also covers large state replies. */
	g_socket_set_timeout(g_socket_connection_get_socket(p->connection), 1);
	gsize written;
	g_output_stream_write_all(g_io_stream_get_output_stream(G_IO_STREAM(p->connection)), line,
				  strlen(line), &written, NULL, NULL);
	g_free(wire);
	g_free(line);
	g_free(message);
	g_variant_unref(reply);
	p->source = 0;
	peer_free(p);
	return G_SOURCE_REMOVE;
}

static gboolean
incoming(GSocketService *listener, GSocketConnection *connection, GObject *source, gpointer data)
{
	(void)listener;
	(void)source;
	GCredentials *credentials =
	    g_socket_get_credentials(g_socket_connection_get_socket(connection), NULL);
	gboolean allowed =
	    credentials && g_credentials_get_unix_user(credentials, NULL) == getuid();
	if (credentials)
		g_object_unref(credentials);
	if (!allowed)
		return FALSE;
	Peer *p = g_new0(Peer, 1);
	p->service = data;
	p->connection = g_object_ref(connection);
	p->buffer = g_string_new(NULL);
	p->source = g_unix_fd_add(g_socket_get_fd(g_socket_connection_get_socket(connection)),
				  G_IO_IN | G_IO_HUP | G_IO_ERR, peer_read, p);
	p->timeout = g_timeout_add_seconds(3, peer_timeout, p);
	return TRUE;
}

static gboolean
stop_signal(gpointer data)
{
	((Service *)data)->stopping = TRUE;
	return G_SOURCE_CONTINUE;
}

int
run_service(void)
{
	Service s = {0};
	GError *error = NULL;
	if (!service_paths(&s, &error) || !private_directory(s.runtime, &error))
		goto fail;
	char *lock_path = g_build_filename(s.runtime, "daemon.lock", NULL);
	int lock = g_open(lock_path, O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
	g_free(lock_path);
	if (lock < 0) {
		g_set_error_literal(&error, G_IO_ERROR, G_IO_ERROR_FAILED, "无法打开服务锁");
		goto fail;
	}
	if (flock(lock, LOCK_EX | LOCK_NB) < 0) {
		close(lock);
		return 0;
	}
	if (!gtk_init_check(NULL, NULL)) {
		g_set_error_literal(&error, G_IO_ERROR, G_IO_ERROR_FAILED,
				    "无法连接 X11 图形桌面，请在 dwm 会话内启动");
		close(lock);
		goto fail;
	}
	XSetErrorHandler(ignore_x_error);
	s.display = XOpenDisplay(NULL);
	if (!s.display) {
		close(lock);
		g_set_error_literal(&error, G_IO_ERROR, G_IO_ERROR_FAILED, "无法打开 X11 显示器");
		goto fail;
	}
	int event, xerror;
	if (XQueryExtension(s.display, "XInputExtension", &s.xi_opcode, &event, &xerror)) {
		int major = 2, minor = 0;
		if (XIQueryVersion(s.display, &major, &minor) == Success) {
			unsigned char bits[XIMaskLen(XI_RawButtonPress)] = {0};
			XISetMask(bits, XI_RawButtonPress);
			XIEventMask mask = {XIAllMasterDevices, sizeof(bits), bits};
			XISelectEvents(s.display, DefaultRootWindow(s.display), &mask, 1);
		}
	}
	s.snapshot = snapshot_new();
	s.temporary_outputs = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	if (!preferences_load(&s, &error)) {
		s.preference_error = g_strdup(error->message);
		g_clear_error(&error);
	}
	s.backend = backend_new();
	s.loop = g_main_loop_new(NULL, FALSE);
	focus_update(&s);
	g_unlink(s.socket_path);
	GSocketService *listener = g_socket_service_new();
	GSocketAddress *address = g_unix_socket_address_new(s.socket_path);
	gboolean bound = g_socket_listener_add_address(
	    G_SOCKET_LISTENER(listener), address, G_SOCKET_TYPE_STREAM, G_SOCKET_PROTOCOL_DEFAULT,
	    NULL, NULL, &error);
	g_object_unref(address);
	if (!bound) {
		close(lock);
		goto fail;
	}
	g_chmod(s.socket_path, 0600);
	g_signal_connect(listener, "incoming", G_CALLBACK(incoming), &s);
	g_socket_service_start(listener);
	guint timer = g_timeout_add(50, tick, &s);
	guint sigterm = g_unix_signal_add(SIGTERM, stop_signal, &s);
	guint sigint = g_unix_signal_add(SIGINT, stop_signal, &s);
	g_main_loop_run(s.loop);
	g_source_remove(sigterm);
	g_source_remove(sigint);
	if (!s.stopping)
		g_source_remove(timer);
	panel_close(&s);
	g_socket_service_stop(listener);
	g_object_unref(listener);
	g_unlink(s.socket_path);
	backend_free(s.backend);
	snapshot_free(s.snapshot);
	g_key_file_unref(s.preferences);
	g_hash_table_unref(s.temporary_outputs);
	XCloseDisplay(s.display);
	g_main_loop_unref(s.loop);
	close(lock);
	g_free(s.runtime);
	g_free(s.state_dir);
	g_free(s.pref_path);
	g_free(s.socket_path);
	g_free(s.lock_key);
	g_free(s.lock_name);
	g_free(s.auto_lock_key);
	g_free(s.error);
	g_free(s.preference_error);
	return 0;
fail:
	g_printerr("audioctl: %s\n", error ? error->message : "启动失败");
	g_clear_error(&error);
	return 1;
}
