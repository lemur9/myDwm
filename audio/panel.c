#include "audio.h"
#include <gdk/gdkx.h>
#include <math.h>
#include <string.h>

typedef struct {
	Service *service;
	char *kind, *key, *owner;
	uint32_t stream_id;
	GtkWidget *scale, *value, *mute, *output, *lock, *remember, *status, *default_button;
	gboolean syncing;
} Row;

struct Panel {
	GtkWidget *window, *notebook, *apps_box, *sinks_box, *target;
	GtkWidget *unlock;
	GPtrArray *rows;
	GHashTable *expanded;
	char *signature;
	gboolean choose;
	guint dragging;
	guint focus_timer;
	gint64 opened_at;
	GdkRectangle bounds;
};

static void
row_free(gpointer data)
{
	Row *r = data;
	g_free(r->kind);
	g_free(r->key);
	g_free(r->owner);
	g_free(r);
}

static GtkWidget *
label_new(const char *text)
{
	GtkWidget *label = gtk_label_new(text);
	gtk_label_set_xalign(GTK_LABEL(label), 0);
	gtk_label_set_ellipsize(GTK_LABEL(label), PANGO_ELLIPSIZE_END);
	gtk_widget_set_hexpand(label, TRUE);
	return label;
}

static void
pack(GtkWidget *box, GtkWidget *child, gboolean expand)
{
	gtk_box_pack_start(GTK_BOX(box), child, expand, expand, 0);
}

static gboolean
command(Service *s, int argc, const char *const *argv)
{
	char *reply = NULL;
	gboolean ok = service_command(s, argc, argv, &reply);
	if (!ok)
		notify_audio("声音控制失败", reply, -1);
	g_free(reply);
	return ok;
}

static void
slider_changed(GtkRange *range, gpointer data)
{
	Row *r = data;
	if (r->syncing)
		return;
	char number[16], id[16];
	g_snprintf(number, sizeof(number), "%d", (int)lround(gtk_range_get_value(range)));
	g_snprintf(id, sizeof(id), "%u", r->stream_id);
	const char *args[] = {"set-volume", r->kind, strcmp(r->kind, "stream") == 0 ? id : r->key,
			      number, r->owner};
	command(r->service, strcmp(r->kind, "stream") == 0 ? 5 : 4, args);
}

static gboolean
drag_start(GtkWidget *widget, GdkEventButton *event, gpointer data)
{
	(void)widget;
	(void)event;
	Row *r = data;
	if (r->service->panel)
		r->service->panel->dragging++;
	return FALSE;
}

static gboolean
drag_end(GtkWidget *widget, GdkEventButton *event, gpointer data)
{
	(void)widget;
	(void)event;
	Row *r = data;
	if (r->service->panel && r->service->panel->dragging)
		r->service->panel->dragging--;
	return FALSE;
}

static void
mute_clicked(GtkButton *button, gpointer data)
{
	(void)button;
	Row *r = data;
	Service *s = r->service;
	gboolean muted = FALSE;
	if (strcmp(r->kind, "app") == 0)
		muted = app_muted(find_app(s->snapshot, r->key));
	else if (strcmp(r->kind, "sink") == 0) {
		Sink *sink = find_sink(s->snapshot, r->key);
		if (!sink)
			return;
		muted = sink->muted;
	} else {
		Stream *stream = find_stream(s->snapshot, r->stream_id);
		if (!stream || strcmp(stream->key, r->owner) != 0)
			return;
		muted = stream->muted;
	}
	char id[16];
	g_snprintf(id, sizeof(id), "%u", r->stream_id);
	const char *args[] = {"set-mute", r->kind, strcmp(r->kind, "stream") == 0 ? id : r->key,
			      muted ? "0" : "1", r->owner};
	command(r->service, strcmp(r->kind, "stream") == 0 ? 5 : 4, args);
}

static void
output_changed(GtkComboBox *combo, gpointer data)
{
	Row *r = data;
	if (r->syncing)
		return;
	const char *sink = gtk_combo_box_get_active_id(combo);
	if (!sink || !*sink)
		return;
	const char *args[] = {"move", r->key, sink};
	command(r->service, 3, args);
}

static void
lock_clicked(GtkButton *button, gpointer data)
{
	(void)button;
	Row *r = data;
	Service *s = r->service;
	gboolean unlocking = g_strcmp0(s->lock_key, r->key) == 0;
	gboolean choose = s->panel && s->panel->choose;
	const char *args[] = {unlocking && !choose ? "unlock" : "lock", r->key};
	if (command(r->service, unlocking && !choose ? 1 : 2, args) && choose)
		panel_close(s);
}

static void
remember_toggled(GtkToggleButton *button, gpointer data)
{
	Row *r = data;
	if (r->syncing)
		return;
	if (!gtk_toggle_button_get_active(button)) {
		const char *args[] = {"forget", r->key};
		command(r->service, 2, args);
	} else {
		const char *sink = gtk_combo_box_get_active_id(GTK_COMBO_BOX(r->output));
		if (!sink || !*sink)
			return;
		const char *args[] = {"route", r->key, sink};
		command(r->service, 3, args);
	}
}

static void
default_clicked(GtkButton *button, gpointer data)
{
	(void)button;
	Row *r = data;
	const char *args[] = {"default", r->key};
	command(r->service, 2, args);
}

static Row *
row_new(Service *s, const char *kind, const char *key, GtkWidget *box)
{
	Row *r = g_new0(Row, 1);
	r->service = s;
	r->kind = g_strdup(kind);
	r->key = g_strdup(key);
	GtkWidget *controls = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
	r->mute = gtk_button_new_with_label("静音");
	gtk_widget_set_tooltip_text(r->mute, "静音与音量为零分别控制");
	r->scale = gtk_scale_new_with_range(GTK_ORIENTATION_HORIZONTAL, 0, 100, 1);
	gtk_scale_set_draw_value(GTK_SCALE(r->scale), FALSE);
	gtk_widget_set_hexpand(r->scale, TRUE);
	r->value = gtk_label_new("0%");
	gtk_widget_set_size_request(r->value, 55, -1);
	pack(controls, r->mute, FALSE);
	pack(controls, r->scale, TRUE);
	pack(controls, r->value, FALSE);
	pack(box, controls, FALSE);
	g_signal_connect(r->scale, "value-changed", G_CALLBACK(slider_changed), r);
	g_signal_connect(r->scale, "button-press-event", G_CALLBACK(drag_start), r);
	g_signal_connect(r->scale, "button-release-event", G_CALLBACK(drag_end), r);
	g_signal_connect(r->mute, "clicked", G_CALLBACK(mute_clicked), r);
	g_ptr_array_add(s->panel->rows, r);
	return r;
}

static GtkWidget *
section(GtkWidget *parent)
{
	GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 9);
	gtk_style_context_add_class(gtk_widget_get_style_context(box), "sound-row");
	pack(parent, box, FALSE);
	return box;
}

static void
expanded_changed(GObject *object, GParamSpec *spec, gpointer data)
{
	(void)spec;
	Row *r = data;
	if (!r->service->panel)
		return;
	if (gtk_expander_get_expanded(GTK_EXPANDER(object)))
		g_hash_table_add(r->service->panel->expanded, g_strdup(r->key));
	else
		g_hash_table_remove(r->service->panel->expanded, r->key);
}

static void
add_app(Service *s, App *app)
{
	Panel *p = s->panel;
	GtkWidget *box = section(p->apps_box);
	GtkWidget *header = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
	GtkWidget *image = gtk_image_new_from_icon_name(*app->icon ? app->icon : "audio-x-generic",
							GTK_ICON_SIZE_LARGE_TOOLBAR);
	GtkWidget *name = label_new(app->name);
	gtk_widget_set_tooltip_text(name, app->name);
	gtk_style_context_add_class(gtk_widget_get_style_context(name), "sound-title");
	pack(header, image, FALSE);
	pack(header, name, TRUE);
	pack(box, header, FALSE);
	Row *r = row_new(s, "app", app->key, box);
	r->lock = gtk_button_new_with_label(p->choose ? "选择并锁定" : "锁定");
	pack(header, r->lock, FALSE);
	g_signal_connect(r->lock, "clicked", G_CALLBACK(lock_clicked), r);
	r->status = label_new("");
	pack(box, r->status, FALSE);
	gtk_style_context_add_class(gtk_widget_get_style_context(r->status), "sound-secondary");
	GtkWidget *outputs = gtk_box_new(
	    p->bounds.width < 520 ? GTK_ORIENTATION_VERTICAL : GTK_ORIENTATION_HORIZONTAL, 8);
	r->output = gtk_combo_box_text_new();
	gtk_widget_set_hexpand(r->output, TRUE);
	for (guint i = 0; i < s->snapshot->sinks->len; i++) {
		Sink *sink = g_ptr_array_index(s->snapshot->sinks, i);
		if (sink->available)
			gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(r->output), sink->name,
						  sink->label);
	}
	GList *cells = gtk_cell_layout_get_cells(GTK_CELL_LAYOUT(r->output));
	for (GList *item = cells; item; item = item->next)
		if (GTK_IS_CELL_RENDERER_TEXT(item->data))
			g_object_set(item->data, "ellipsize", PANGO_ELLIPSIZE_END,
				     "max-width-chars", 24, NULL);
	g_list_free(cells);
	r->remember = gtk_check_button_new_with_label("记住输出");
	pack(outputs, r->output, TRUE);
	pack(outputs, r->remember, FALSE);
	pack(box, outputs, FALSE);
	g_signal_connect(r->output, "changed", G_CALLBACK(output_changed), r);
	g_signal_connect(r->remember, "toggled", G_CALLBACK(remember_toggled), r);
	if (app->streams->len > 1) {
		char *title = g_strdup_printf("%u 条音频流 · 展开分别控制", app->streams->len);
		GtkWidget *expander = gtk_expander_new(title);
		g_free(title);
		GtkWidget *streams = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
		gtk_container_add(GTK_CONTAINER(expander), streams);
		pack(box, expander, FALSE);
		gtk_expander_set_expanded(GTK_EXPANDER(expander),
					  g_hash_table_contains(p->expanded, app->key));
		g_signal_connect(expander, "notify::expanded", G_CALLBACK(expanded_changed), r);
		for (guint i = 0; i < app->streams->len; i++) {
			Stream *stream = g_ptr_array_index(app->streams, i);
			GtkWidget *child = gtk_box_new(GTK_ORIENTATION_VERTICAL, 3);
			char *media = g_strdup_printf(
			    "%s · #%u", *stream->media ? stream->media : "音频流", stream->id);
			GtkWidget *label = label_new(media);
			gtk_widget_set_tooltip_text(label, media);
			g_free(media);
			pack(child, label, FALSE);
			Row *item = row_new(s, "stream", "", child);
			item->stream_id = stream->id;
			item->owner = g_strdup(app->key);
			pack(streams, child, FALSE);
		}
	}
}

static char *
structure_signature(Service *s)
{
	GString *sig = g_string_new(s->online ? "online" : "offline");
	const char *key = s->lock_key ? s->lock_key : s->auto_lock_key;
	g_string_append_printf(sig, "|%s", key ? key : "");
	for (guint i = 0; i < s->snapshot->apps->len; i++) {
		App *app = g_ptr_array_index(s->snapshot->apps, i);
		g_string_append_printf(sig, "|%s", app->key);
		for (guint j = 0; j < app->streams->len; j++)
			g_string_append_printf(sig, ":%u",
					       ((Stream *)g_ptr_array_index(app->streams, j))->id);
	}
	for (guint i = 0; i < s->snapshot->sinks->len; i++) {
		Sink *sink = g_ptr_array_index(s->snapshot->sinks, i);
		g_string_append_printf(sig, "|%s:%d", sink->name, sink->available);
	}
	return g_string_free(sig, FALSE);
}

static void
clear_box(GtkWidget *box)
{
	GList *children = gtk_container_get_children(GTK_CONTAINER(box));
	for (GList *l = children; l; l = l->next)
		gtk_widget_destroy(l->data);
	g_list_free(children);
}

static void
rebuild(Service *s)
{
	Panel *p = s->panel;
	clear_box(p->apps_box);
	clear_box(p->sinks_box);
	g_ptr_array_set_size(p->rows, 0);
	Target target = select_target(s);
	if (!s->snapshot->apps->len)
		pack(p->apps_box,
		     label_new(s->online ? "暂无应用音频流" : "音频服务未连接，正在等待恢复"),
		     FALSE);
	/* Pin/current target first, then the remaining apps; no volume-driven reorder. */
	if (target.app)
		add_app(s, target.app);
	for (guint i = 0; i < s->snapshot->apps->len; i++) {
		App *app = g_ptr_array_index(s->snapshot->apps, i);
		if (app != target.app)
			add_app(s, app);
	}
	if (!s->snapshot->sinks->len)
		pack(p->sinks_box, label_new("等待输出设备"), FALSE);
	for (guint i = 0; i < s->snapshot->sinks->len; i++) {
		Sink *sink = g_ptr_array_index(s->snapshot->sinks, i);
		GtkWidget *box = section(p->sinks_box),
			  *header = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
		GtkWidget *label = label_new(sink->label);
		gtk_widget_set_tooltip_text(label, sink->label);
		pack(header, label, TRUE);
		pack(box, header, FALSE);
		Row *row = row_new(s, "sink", sink->name, box);
		row->default_button = gtk_button_new_with_label("设为默认");
		pack(header, row->default_button, FALSE);
		g_signal_connect(row->default_button, "clicked", G_CALLBACK(default_clicked), row);
	}
	gtk_widget_show_all(p->apps_box);
	gtk_widget_show_all(p->sinks_box);
	g_free(p->signature);
	p->signature = structure_signature(s);
}

void
panel_sync(Service *s)
{
	Panel *p = s->panel;
	if (!p)
		return;
	s->panel_dirty = p->dragging || gtk_grab_get_current() != NULL;
	Target target = select_target(s);
	if (target.kind != TARGET_CHOOSE)
		p->choose = FALSE;
	char *signature = structure_signature(s);
	if (g_strcmp0(signature, p->signature) != 0 && !p->dragging && !gtk_grab_get_current())
		rebuild(s);
	g_free(signature);
	gtk_widget_set_visible(p->unlock, s->lock_key != NULL);
	char *output = target.app ? app_output(s->snapshot, target.app) : g_strdup("");
	const char *prefix = s->lock_key ? "已锁定 · " : s->auto_lock_key ? "自动锁定 · " : "";
	char *title = p->choose
			  ? g_strdup("多个应用正在播放，请选择并锁定")
			  : g_strdup_printf("%s%s%s%s%s", prefix,
					    target_name(s, target),
					    target.kind == TARGET_MISSING ? " · 暂不可用" : "",
					    *output ? " → " : "", output);
	gtk_label_set_text(GTK_LABEL(p->target), title);
	gtk_widget_set_visible(p->target, target.kind != TARGET_NONE);
	g_free(title);
	g_free(output);
	for (guint i = 0; i < p->rows->len; i++) {
		Row *r = g_ptr_array_index(p->rows, i);
		r->syncing = TRUE;
		App *app = strcmp(r->kind, "app") == 0 ? find_app(s->snapshot, r->key) : NULL;
		Sink *sink = strcmp(r->kind, "sink") == 0 ? find_sink(s->snapshot, r->key) : NULL;
		Stream *stream =
		    strcmp(r->kind, "stream") == 0 ? find_stream(s->snapshot, r->stream_id) : NULL;
		gboolean writable = app	   ? app_writable(app)
				    : sink ? sink->available
					   : stream && stream->writable;
		int volume = app      ? app_volume(app)
			     : sink   ? volume_percent(&sink->volume)
			     : stream ? volume_percent(&stream->volume)
				      : 0;
		gboolean muted = app	? app_muted(app)
				 : sink ? sink->muted
					: stream && stream->muted;
		if (!p->dragging)
			gtk_range_set_value(GTK_RANGE(r->scale), CLAMP(volume, 0, 100));
		char *value = g_strdup_printf("%d%%%s", volume, app && app_mixed(app) ? " ≠" : "");
		gtk_label_set_text(GTK_LABEL(r->value), value);
		g_free(value);
		gtk_button_set_label(GTK_BUTTON(r->mute), muted ? "取消静音" : "静音");
		gtk_widget_set_sensitive(r->scale, writable);
		gtk_widget_set_sensitive(r->mute, writable);
		if (app) {
			gtk_button_set_label(GTK_BUTTON(r->lock),
					     p->choose				     ? "选择并锁定"
					     : g_strcmp0(s->lock_key, app->key) == 0 ? "解锁"
										     : "锁定");
			gtk_widget_set_sensitive(r->lock, writable);
			char *preferred = preference_sink(s, app->key);
			uint32_t id = ((Stream *)g_ptr_array_index(app->streams, 0))->sink;
			gboolean same = TRUE;
			for (guint j = 1; j < app->streams->len; j++)
				same &= ((Stream *)g_ptr_array_index(app->streams, j))->sink == id;
			Sink *current = same ? find_sink_id(s->snapshot, id) : NULL;
			gboolean available = current && current->available;
			gboolean remembered = available && g_strcmp0(preferred, current->name) == 0;
			gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(r->remember), remembered);
			gtk_widget_set_sensitive(r->remember, available);
			gboolean popup = FALSE;
			g_object_get(r->output, "popup-shown", &popup, NULL);
			if (popup)
				s->panel_dirty = TRUE;
			else
				gtk_combo_box_set_active_id(
				    GTK_COMBO_BOX(r->output),
				    available ? current->name : NULL);
			char *status = g_strdup_printf("%s%s%s%s", app->active ? "当前窗口 · " : "",
						       !writable      ? "不支持音量调节"
						       : app->playing ? "播放流活跃"
								      : "已暂停",
						       app_mixed(app) ? " · 各流状态不同" : "",
						       remembered ? " · 已记住输出" : "");
			gtk_label_set_text(GTK_LABEL(r->status), status);
			g_free(status);
			g_free(preferred);
		}
		if (sink && r->default_button) {
			gboolean is_default = g_strcmp0(sink->name, s->snapshot->default_sink) == 0;
			gtk_button_set_label(GTK_BUTTON(r->default_button),
					     is_default ? "默认输出" : "设为默认");
			gtk_widget_set_sensitive(r->default_button, !is_default && sink->available);
		}
		r->syncing = FALSE;
	}
}

void
panel_close(Service *s)
{
	Panel *p = s->panel;
	if (!p)
		return;
	s->panel = NULL;
	if (p->focus_timer)
		g_source_remove(p->focus_timer);
	gtk_widget_destroy(p->window);
	g_ptr_array_unref(p->rows);
	g_hash_table_unref(p->expanded);
	g_free(p->signature);
	g_free(p);
}

static void
unlock_clicked(GtkButton *button, gpointer data)
{
	(void)button;
	Service *s = data;
	const char *args[] = {"unlock"};
	command(s, 1, args);
}
static gboolean
delete_event(GtkWidget *widget, GdkEvent *event, gpointer data)
{
	(void)widget;
	(void)event;
	panel_close(data);
	return TRUE;
}
static gboolean
key_event(GtkWidget *widget, GdkEventKey *event, gpointer data)
{
	(void)widget;
	if (event->keyval == GDK_KEY_Escape) {
		panel_close(data);
		return TRUE;
	}
	return FALSE;
}
static gboolean
delayed_focus_check(gpointer data)
{
	Service *s = data;
	if (s->panel)
		s->panel->focus_timer = 0;
	if (s->panel && !gtk_window_is_active(GTK_WINDOW(s->panel->window)) &&
	    !gtk_grab_get_current())
		panel_close(s);
	return G_SOURCE_REMOVE;
}
static gboolean
focus_out(GtkWidget *widget, GdkEventFocus *event, gpointer data)
{
	(void)widget;
	(void)event;
	Service *s = data;
	if (s->panel && !s->panel->focus_timer)
		s->panel->focus_timer = g_timeout_add(180, delayed_focus_check, data);
	return FALSE;
}

void
panel_outside_click(Service *s)
{
	/* A primary click on the bar can also open the application chooser. */
	if (!s->panel || gtk_grab_get_current() ||
	    g_get_monotonic_time() - s->panel->opened_at < 150000)
		return;
	int x, y, width, height, rx, ry, wx, wy;
	unsigned mask;
	Window root, child;
	gtk_window_get_position(GTK_WINDOW(s->panel->window), &x, &y);
	gtk_window_get_size(GTK_WINDOW(s->panel->window), &width, &height);
	if (XQueryPointer(s->display, DefaultRootWindow(s->display), &root, &child, &rx, &ry, &wx,
			  &wy, &mask) &&
	    (rx < x || rx >= x + width || ry < y || ry >= y + height))
		panel_close(s);
}

static GtkWidget *
scroll_page(GtkWidget *notebook, const char *title, GtkWidget **box)
{
	GtkWidget *scroll = gtk_scrolled_window_new(NULL, NULL);
	gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll), GTK_POLICY_NEVER,
				       GTK_POLICY_AUTOMATIC);
	*box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 12);
	gtk_container_set_border_width(GTK_CONTAINER(*box), 12);
	gtk_container_add(GTK_CONTAINER(scroll), *box);
	gtk_notebook_append_page(GTK_NOTEBOOK(notebook), scroll, gtk_label_new(title));
	return scroll;
}

void
panel_open(Service *s, const char *page, gboolean choose, gboolean pointer, gboolean toggle)
{
	int index = strcmp(page, "devices") == 0 ? 0 : 1;
	if (s->panel) {
		if (toggle) {
			panel_close(s);
			return;
		}
		s->panel->choose = choose;
		gtk_notebook_set_current_page(GTK_NOTEBOOK(s->panel->notebook), index);
		panel_sync(s);
		gtk_window_present(GTK_WINDOW(s->panel->window));
		return;
	}
	Panel *p = g_new0(Panel, 1);
	s->panel = p;
	p->choose = choose;
	p->opened_at = g_get_monotonic_time();
	p->rows = g_ptr_array_new_with_free_func(row_free);
	p->expanded = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	p->window = gtk_window_new(GTK_WINDOW_TOPLEVEL);
	gtk_window_set_title(GTK_WINDOW(p->window), "声音控制");
	gtk_window_set_wmclass(GTK_WINDOW(p->window), "dwm-audio", "DwmAudio");
	gtk_window_set_type_hint(GTK_WINDOW(p->window), GDK_WINDOW_TYPE_HINT_DIALOG);
	gtk_window_set_decorated(GTK_WINDOW(p->window), FALSE);
	gtk_window_set_skip_taskbar_hint(GTK_WINDOW(p->window), TRUE);
	gtk_window_set_keep_above(GTK_WINDOW(p->window), TRUE);
	gtk_style_context_add_class(gtk_widget_get_style_context(p->window), "sound-window");
	static gboolean css_installed = FALSE;
	if (!css_installed) {
		GtkCssProvider *css = gtk_css_provider_new();
		gtk_css_provider_load_from_data(
		    css,
		    ".sound-window { background: #11111b; color: #cdd6f4; border: 1px solid "
		    "#89b4fa; font: 13px Sans; }"
		    ".sound-window label { color: #cdd6f4; } .sound-title { font-weight: bold; }"
		    ".sound-row { background: #1e1e2e; border-radius: 8px; padding: 12px; }"
		    ".sound-window button, .sound-window combobox button { background: #313244; "
		    "color: #cdd6f4; border: none; box-shadow: none; }"
		    ".sound-window button:hover { background: #45475a; }"
		    ".sound-window scale highlight { background: #89b4fa; }"
		    ".sound-window scale trough { background: #45475a; }"
		    ".sound-window viewport, .sound-window notebook stack, .sound-window "
		    "scrolledwindow { background: #11111b; color: #cdd6f4; }"
		    ".sound-window .sound-secondary { color: #a6adc8; font-size: 12px; }"
		    ".sound-window notebook > header { background: #181825; }"
		    ".sound-window notebook tab { background: transparent; box-shadow: none; }"
		    ".sound-window notebook tab:hover { background: #303b54; }"
		    ".sound-window notebook tab:hover label { color: #f0f4ff; }"
		    ".sound-window notebook tab:checked { box-shadow: inset 0 -2px #89b4fa; }"
		    ".sound-window notebook tab:checked label { color: #89b4fa; }",
		    -1, NULL);
		gtk_style_context_add_provider_for_screen(gtk_widget_get_screen(p->window),
							  GTK_STYLE_PROVIDER(css),
							  GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
		g_object_unref(css);
		css_installed = TRUE;
	}
	GtkWidget *layout = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
	gtk_container_set_border_width(GTK_CONTAINER(layout), 12);
	gtk_container_add(GTK_CONTAINER(p->window), layout);
	GtkWidget *header = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
	GtkWidget *title = label_new("声音");
	gtk_style_context_add_class(gtk_widget_get_style_context(title), "sound-title");
	p->unlock = gtk_button_new_with_label("解除手动锁定");
	gtk_widget_set_no_show_all(p->unlock, TRUE);
	pack(header, title, TRUE);
	pack(header, p->unlock, FALSE);
	pack(layout, header, FALSE);
	p->target = label_new("");
	gtk_widget_set_no_show_all(p->target, TRUE);
	gtk_label_set_line_wrap(GTK_LABEL(p->target), TRUE);
	gtk_label_set_ellipsize(GTK_LABEL(p->target), PANGO_ELLIPSIZE_NONE);
	pack(layout, p->target, FALSE);
	p->notebook = gtk_notebook_new();
	pack(layout, p->notebook, TRUE);
	scroll_page(p->notebook, "输出设备", &p->sinks_box);
	scroll_page(p->notebook, "应用", &p->apps_box);
	g_signal_connect(p->unlock, "clicked", G_CALLBACK(unlock_clicked), s);
	g_signal_connect(p->window, "delete-event", G_CALLBACK(delete_event), s);
	g_signal_connect(p->window, "key-press-event", G_CALLBACK(key_event), s);
	g_signal_connect(p->window, "focus-out-event", G_CALLBACK(focus_out), s);
	GdkDisplay *display = gtk_widget_get_display(p->window);
	GdkMonitor *monitor = NULL;
	int x = 0, y = 0;
	if (pointer) {
		GdkSeat *seat = gdk_display_get_default_seat(display);
		gdk_device_get_position(gdk_seat_get_pointer(seat), NULL, &x, &y);
		monitor = gdk_display_get_monitor_at_point(display, x, y);
	} else if (s->focus_window) {
		GdkWindow *foreign =
		    gdk_x11_window_foreign_new_for_display(display, s->focus_window);
		if (foreign) {
			monitor = gdk_display_get_monitor_at_window(display, foreign);
			g_object_unref(foreign);
		}
	}
	if (!monitor)
		monitor = gdk_display_get_monitor(display, 0);
	gdk_monitor_get_workarea(monitor, &p->bounds);
	int width = MIN(480, p->bounds.width - 16), height = MIN(580, p->bounds.height - 24);
	gtk_window_set_default_size(GTK_WINDOW(p->window), width, height);
	gtk_window_set_resizable(GTK_WINDOW(p->window), FALSE);
	x = pointer
		? CLAMP(x - width / 2, p->bounds.x + 8, p->bounds.x + p->bounds.width - width - 8)
		: p->bounds.x + (p->bounds.width - width) / 2;
	y = pointer ? CLAMP(y + 16, p->bounds.y + 8, p->bounds.y + p->bounds.height - height - 8)
		    : p->bounds.y + (p->bounds.height - height) / 2;
	gtk_window_move(GTK_WINDOW(p->window), x, y);
	rebuild(s);
	panel_sync(s);
	gtk_widget_show_all(p->window);
	gtk_notebook_set_current_page(GTK_NOTEBOOK(p->notebook), index);
	gtk_window_present(GTK_WINDOW(p->window));
}
