#ifndef DWM_AUDIO_H
#define DWM_AUDIO_H

#include <gio/gio.h>
#include <gtk/gtk.h>
#include <pulse/pulseaudio.h>
#include <X11/Xlib.h>

#define AUDIO_OFFLINE " 音频离线"

typedef struct {
	uint32_t id;
	char *name, *label;
	pa_cvolume volume;
	gboolean muted, available;
} Sink;

typedef struct {
	uint32_t id, sink;
	pid_t pid;
	char *key, *name, *media, *icon, *restore;
	pa_cvolume volume;
	gboolean muted, corked, writable;
} Stream;

typedef struct {
	char *key, *name, *icon;
	GPtrArray *streams; /* borrowed Stream pointers */
	gboolean active, playing;
} App;

typedef struct {
	GPtrArray *sinks, *streams, *apps;
	char *default_sink;
} Snapshot;

typedef enum { TARGET_NONE, TARGET_APP, TARGET_SINK, TARGET_CHOOSE, TARGET_MISSING } TargetKind;
typedef struct {
	TargetKind kind;
	App *app;
	Sink *sink;
} Target;
typedef struct Backend Backend;
typedef struct Service Service;
typedef struct Panel Panel;

struct Service {
	Backend *backend;
	Snapshot *snapshot;
	GKeyFile *preferences;
	GHashTable *temporary_outputs;
	char *runtime, *state_dir, *pref_path, *socket_path, *lock_key, *lock_name;
	char *auto_lock_key;
	char *preference_error, *error;
	gboolean online, refreshing, stopping, playback_choice, panel_dirty;
	GMainLoop *loop;
	Display *display;
	Window focus_window;
	pid_t focus_pid;
	int xi_opcode;
	Panel *panel;
};

int volume_percent(const pa_cvolume *volume);
char *clean_text(const char *text, guint limit);
Snapshot *snapshot_new(void);
void snapshot_free(Snapshot *snapshot);
Sink *find_sink(Snapshot *snapshot, const char *name);
Sink *find_sink_id(Snapshot *snapshot, uint32_t id);
App *find_app(Snapshot *snapshot, const char *key);
Stream *find_stream(Snapshot *snapshot, uint32_t id);
char *application_key(const char *app_id, const char *binary, const char *name);
void group_apps(Snapshot *snapshot, pid_t focus_pid);
gboolean app_writable(const App *app);
int app_volume(const App *app);
gboolean app_muted(const App *app);
gboolean app_mixed(const App *app);
void update_playback_target(Service *service);
Target select_target(Service *service);
Target default_device_target(Snapshot *snapshot);
Sink *fallback_sink(Snapshot *snapshot);
const char *target_name(Service *service, Target target);
char *app_output(Snapshot *snapshot, App *app);
void json_string(GString *output, const char *text);

Backend *backend_new(void);
void backend_free(Backend *backend);
gboolean backend_pump(Backend *backend);
gboolean backend_online(Backend *backend);
Snapshot *backend_snapshot(Backend *backend, GError **error);
gboolean backend_volume(Backend *, gboolean sink, uint32_t id, pa_cvolume volume,
			int percent, GError **error);
gboolean backend_mute(Backend *, gboolean sink, uint32_t id, gboolean muted, GError **error);
gboolean backend_move(Backend *, uint32_t stream, uint32_t sink, GError **error);
gboolean backend_default(Backend *, const char *name, GError **error);
gboolean backend_forget(Backend *, App *app, GError **error);

gboolean private_directory(const char *path, GError **error);
gboolean service_paths(Service *service, GError **error);
gboolean preferences_load(Service *service, GError **error);
char *preference_sink(Service *service, const char *key);
gboolean preference_set(Service *, const char *key, const char *name, const char *sink,
			GError **error);
void notify_audio(const char *title, const char *body, int volume);
gboolean service_command(Service *, int argc, const char *const *argv, char **reply);
int run_service(void);

void panel_open(Service *service, const char *page, gboolean choose, gboolean pointer,
		gboolean toggle);
void panel_close(Service *service);
void panel_sync(Service *service);
void panel_outside_click(Service *service);

#endif
