#define _POSIX_C_SOURCE 200809L
#include "audio.h"
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

int
volume_percent(const pa_cvolume *volume)
{
	return pa_cvolume_valid(volume)
		   ? (int)lround(100.0 * pa_cvolume_max(volume) / PA_VOLUME_NORM)
		   : 0;
}

char *
clean_text(const char *text, guint limit)
{
	char *valid = g_utf8_make_valid(text ? text : "", -1);
	GString *result = g_string_new(NULL);
	guint length = 0;
	for (const char *p = valid; *p && length < limit; p = g_utf8_next_char(p)) {
		gunichar c = g_utf8_get_char(p);
		if (!g_unichar_iscntrl(c)) {
			g_string_append_unichar(result, c);
			length++;
		}
	}
	g_free(valid);
	return g_string_free(result, FALSE);
}

static void
sink_free(gpointer data)
{
	Sink *s = data;
	g_free(s->name);
	g_free(s->label);
	g_free(s);
}

static void
stream_free(gpointer data)
{
	Stream *s = data;
	g_free(s->key);
	g_free(s->name);
	g_free(s->media);
	g_free(s->icon);
	g_free(s->restore);
	g_free(s);
}

static void
app_free(gpointer data)
{
	App *a = data;
	g_free(a->key);
	g_free(a->name);
	g_free(a->icon);
	g_ptr_array_unref(a->streams);
	g_free(a);
}

Snapshot *
snapshot_new(void)
{
	Snapshot *s = g_new0(Snapshot, 1);
	s->sinks = g_ptr_array_new_with_free_func(sink_free);
	s->streams = g_ptr_array_new_with_free_func(stream_free);
	s->apps = g_ptr_array_new_with_free_func(app_free);
	return s;
}

void
snapshot_free(Snapshot *s)
{
	if (!s)
		return;
	g_ptr_array_unref(s->apps);
	g_ptr_array_unref(s->streams);
	g_ptr_array_unref(s->sinks);
	g_free(s->default_sink);
	g_free(s);
}

Sink *
find_sink(Snapshot *s, const char *name)
{
	for (guint i = 0; s && i < s->sinks->len; i++) {
		Sink *sink = g_ptr_array_index(s->sinks, i);
		if (g_strcmp0(sink->name, name) == 0)
			return sink;
	}
	return NULL;
}

Sink *
find_sink_id(Snapshot *s, uint32_t id)
{
	for (guint i = 0; s && i < s->sinks->len; i++) {
		Sink *sink = g_ptr_array_index(s->sinks, i);
		if (sink->id == id)
			return sink;
	}
	return NULL;
}

App *
find_app(Snapshot *s, const char *key)
{
	for (guint i = 0; s && i < s->apps->len; i++) {
		App *a = g_ptr_array_index(s->apps, i);
		if (g_strcmp0(a->key, key) == 0)
			return a;
	}
	return NULL;
}

Stream *
find_stream(Snapshot *s, uint32_t id)
{
	for (guint i = 0; s && i < s->streams->len; i++) {
		Stream *stream = g_ptr_array_index(s->streams, i);
		if (stream->id == id)
			return stream;
	}
	return NULL;
}

char *
application_key(const char *app_id, const char *binary, const char *name)
{
	/* Stable across restarts; never a PID or a temporary sink-input index. */
	const char *value = app_id && *app_id ? app_id : binary && *binary ? binary : name;
	char *clean = clean_text(value, 200);
	char *key = g_strdup_printf("%s:%s",
				    app_id && *app_id	? "id"
				    : binary && *binary ? "bin"
							: "name",
				    clean);
	g_free(clean);
	return key;
}

static pid_t
parent_pid(pid_t pid)
{
	char path[64], buffer[4096];
	g_snprintf(path, sizeof(path), "/proc/%ld/stat", (long)pid);
	FILE *file = fopen(path, "r");
	if (!file)
		return 0;
	char *read = fgets(buffer, sizeof(buffer), file);
	fclose(file);
	char *end = read ? strrchr(buffer, ')') : NULL;
	long parent = 0;
	if (end && sscanf(end + 1, " %*c %ld", &parent) == 1 && parent > 0)
		return (pid_t)parent;
	return 0;
}

static char *
process_exe(pid_t pid)
{
	char path[64];
	g_snprintf(path, sizeof(path), "/proc/%ld/exe", (long)pid);
	return g_file_read_link(path, NULL);
}

static gboolean
process_related(pid_t window_pid, pid_t stream_pid)
{
	if (window_pid <= 1 || stream_pid <= 1)
		return FALSE;
	pid_t anchor = window_pid;
	char *exe = process_exe(anchor);
	/* A renderer window and its audio sibling may share a browser ancestor.
	 * Only ascend through the exact same executable, never through a shell/session. */
	for (int depth = 0; exe && depth < 64; depth++) {
		pid_t parent = parent_pid(anchor);
		char *parent_exe = parent > 1 ? process_exe(parent) : NULL;
		gboolean same = parent_exe && strcmp(exe, parent_exe) == 0;
		g_free(parent_exe);
		if (!same || parent == anchor)
			break;
		anchor = parent;
	}
	g_free(exe);
	for (int depth = 0; stream_pid > 1 && depth < 128; depth++) {
		if (stream_pid == anchor)
			return TRUE;
		pid_t next = parent_pid(stream_pid);
		if (next == stream_pid)
			break;
		stream_pid = next;
	}
	return FALSE;
}

void
group_apps(Snapshot *s, pid_t focus_pid)
{
	g_ptr_array_set_size(s->apps, 0);
	for (guint i = 0; i < s->streams->len; i++) {
		Stream *stream = g_ptr_array_index(s->streams, i);
		App *app = find_app(s, stream->key);
		if (!app) {
			app = g_new0(App, 1);
			app->key = g_strdup(stream->key);
			app->name = g_strdup(stream->name);
			app->icon = g_strdup(stream->icon);
			app->streams = g_ptr_array_new();
			g_ptr_array_add(s->apps, app);
		}
		g_ptr_array_add(app->streams, stream);
		app->active |= process_related(focus_pid, stream->pid);
		app->playing |= stream->writable && !stream->corked;
	}
}

gboolean
app_writable(const App *a)
{
	for (guint i = 0; a && i < a->streams->len; i++)
		if (((Stream *)g_ptr_array_index(a->streams, i))->writable)
			return TRUE;
	return FALSE;
}

int
app_volume(const App *a)
{
	int maximum = 0;
	for (guint i = 0; a && i < a->streams->len; i++) {
		Stream *stream = g_ptr_array_index(a->streams, i);
		if (stream->writable)
			maximum = MAX(maximum, volume_percent(&stream->volume));
	}
	return maximum;
}

gboolean
app_muted(const App *a)
{
	gboolean any = FALSE;
	for (guint i = 0; a && i < a->streams->len; i++) {
		Stream *stream = g_ptr_array_index(a->streams, i);
		if (stream->writable) {
			any = TRUE;
			if (!stream->muted)
				return FALSE;
		}
	}
	return any;
}

gboolean
app_mixed(const App *a)
{
	Stream *first = NULL;
	for (guint i = 0; a && i < a->streams->len; i++) {
		Stream *stream = g_ptr_array_index(a->streams, i);
		if (!stream->writable)
			continue;
		if (first && (first->muted != stream->muted ||
			      volume_percent(&first->volume) != volume_percent(&stream->volume)))
			return TRUE;
		first = stream;
	}
	return FALSE;
}

Sink *
fallback_sink(Snapshot *s)
{
	Sink *sink = find_sink(s, s ? s->default_sink : NULL);
	if (sink && sink->available)
		return sink;
	Sink *best = NULL;
	for (guint i = 0; s && i < s->sinks->len; i++) {
		sink = g_ptr_array_index(s->sinks, i);
		if (sink->available && (!best || strcmp(sink->name, best->name) < 0))
			best = sink;
	}
	return best;
}

void
update_playback_target(Service *s)
{
	s->playback_choice = FALSE;
	if (s->online && s->lock_key && !find_app(s->snapshot, s->lock_key)) {
		g_clear_pointer(&s->lock_key, g_free);
		g_clear_pointer(&s->lock_name, g_free);
	}
	if (!s->online || s->lock_key) {
		g_clear_pointer(&s->auto_lock_key, g_free);
		return;
	}
	App *playing = NULL, *foreground = NULL, *previous = NULL;
	guint playing_count = 0, foreground_count = 0;
	for (guint i = 0; i < s->snapshot->apps->len; i++) {
		App *app = g_ptr_array_index(s->snapshot->apps, i);
		if (!app->playing)
			continue;
		playing = app;
		playing_count++;
		if (g_strcmp0(app->key, s->auto_lock_key) == 0)
			previous = app;
		if (app->active) {
			foreground = app;
			foreground_count++;
		}
	}
	App *target = foreground_count == 1 ? foreground : previous;
	if (!target && playing_count == 1)
		target = playing;
	s->playback_choice = !target && playing_count > 1;
	const char *key = target ? target->key : NULL;
	if (g_strcmp0(key, s->auto_lock_key) != 0) {
		g_free(s->auto_lock_key);
		s->auto_lock_key = g_strdup(key);
	}
}

Target
default_device_target(Snapshot *snapshot)
{
	Sink *sink = find_sink(snapshot, snapshot->default_sink);
	if (!sink || !sink->available)
		return (Target){TARGET_NONE, NULL, NULL};
	return (Target){TARGET_SINK, NULL, sink};
}

Target
select_target(Service *s)
{
	Target target = {TARGET_NONE, NULL, NULL};
	if (s->lock_key) {
		target.app = find_app(s->snapshot, s->lock_key);
		target.kind = app_writable(target.app) ? TARGET_APP : TARGET_MISSING;
	} else if (s->auto_lock_key) {
		target.app = find_app(s->snapshot, s->auto_lock_key);
		if (target.app)
			target.kind = TARGET_APP;
	} else if (s->playback_choice) {
		target.kind = TARGET_CHOOSE;
	} else if (s->online) {
		return default_device_target(s->snapshot);
	}
	return target;
}

const char *
target_name(Service *s, Target t)
{
	switch (t.kind) {
	case TARGET_APP:
		return t.app->name;
	case TARGET_SINK:
		return t.sink->label;
	case TARGET_CHOOSE:
		return "选择应用";
	case TARGET_MISSING:
		return s->lock_name ? s->lock_name : "锁定应用";
	default:
		return "没有可用输出设备";
	}
}

char *
app_output(Snapshot *s, App *app)
{
	Sink *first = NULL;
	for (guint i = 0; i < app->streams->len; i++) {
		Stream *stream = g_ptr_array_index(app->streams, i);
		Sink *sink = find_sink_id(s, stream->sink);
		if (first && sink != first)
			return g_strdup("多个设备");
		first = sink;
	}
	return g_strdup(first ? first->label : "等待输出");
}

void
json_string(GString *s, const char *text)
{
	g_string_append_c(s, '"');
	for (const unsigned char *p = (const unsigned char *)(text ? text : ""); *p; p++) {
		if (*p == '"' || *p == '\\')
			g_string_append_c(s, '\\');
		if (*p < 32)
			g_string_append_printf(s, "\\u%04x", *p);
		else
			g_string_append_c(s, (char)*p);
	}
	g_string_append_c(s, '"');
}
