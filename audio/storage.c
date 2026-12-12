#define _POSIX_C_SOURCE 200809L
#include "audio.h"
#include <errno.h>
#include <glib/gstdio.h>
#include <sys/stat.h>
#include <unistd.h>
#include <string.h>

gboolean
private_directory(const char *path, GError **error)
{
	if (g_mkdir_with_parents(path, 0700) < 0) {
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED, "无法创建目录 %s：%s", path,
			    g_strerror(errno));
		return FALSE;
	}
	struct stat st;
	if (lstat(path, &st) < 0 || !S_ISDIR(st.st_mode) || st.st_uid != getuid() ||
	    (st.st_mode & 0077)) {
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED,
			    "目录必须属于当前用户且权限为 700：%s", path);
		return FALSE;
	}
	return TRUE;
}

gboolean
service_paths(Service *s, GError **error)
{
	const char *base = g_getenv("XDG_RUNTIME_DIR");
	const char *display = g_getenv("DISPLAY");
	char *canonical = g_strdup(display ? display : "no-display");
	char *dot = strrchr(canonical, '.');
	if (dot && strchr(canonical, ':') && dot > strchr(canonical, ':'))
		*dot = '\0';
	char *scope = g_strdup_printf("%s|%s", canonical,
				      g_getenv("XDG_SESSION_ID") ? g_getenv("XDG_SESSION_ID") : "");
	char *hash = g_compute_checksum_for_string(G_CHECKSUM_SHA256, scope, -1);
	char *name = g_strdup_printf("dwm-audio-c-%lu-%.12s", (unsigned long)getuid(), hash);
	s->runtime = g_build_filename(base ? base : g_get_tmp_dir(), name, NULL);
	s->state_dir = g_build_filename(g_get_user_state_dir(), "dwm-audio", NULL);
	s->pref_path = g_build_filename(s->state_dir, "preferences.ini", NULL);
	s->socket_path = g_build_filename(s->runtime, "control.sock", NULL);
	g_free(canonical);
	g_free(scope);
	g_free(hash);
	g_free(name);
	if (strlen(s->socket_path) > 103) {
		g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
				    "运行目录过长，请设置较短的 XDG_RUNTIME_DIR");
		return FALSE;
	}
	return TRUE;
}

gboolean
preferences_load(Service *s, GError **error)
{
	s->preferences = g_key_file_new();
	if (!g_file_test(s->pref_path, G_FILE_TEST_EXISTS))
		return TRUE;
	struct stat st;
	if (lstat(s->pref_path, &st) < 0 || !S_ISREG(st.st_mode) || st.st_uid != getuid() ||
	    st.st_size > 1024 * 1024) {
		g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
				    "输出偏好文件类型、所有者或大小异常，原文件已保留");
		return FALSE;
	}
	if (!g_key_file_load_from_file(s->preferences, s->pref_path, G_KEY_FILE_NONE, error))
		return FALSE;
	if (g_key_file_get_integer(s->preferences, "meta", "version", NULL) != 1) {
		g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
				    "不支持的偏好版本，原文件已保留");
		return FALSE;
	}
	gsize count;
	char **groups = g_key_file_get_groups(s->preferences, &count);
	for (gsize i = 0; i < count; i++) {
		if (strcmp(groups[i], "meta") == 0)
			continue;
		char *key = g_key_file_get_string(s->preferences, groups[i], "key", NULL);
		char *sink = g_key_file_get_string(s->preferences, groups[i], "sink", NULL);
		gboolean valid = key && *key && sink && *sink;
		g_free(key);
		g_free(sink);
		if (!valid) {
			g_strfreev(groups);
			g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
					    "输出偏好包含无效记录，原文件已保留");
			return FALSE;
		}
	}
	g_strfreev(groups);
	return TRUE;
}

char *
preference_sink(Service *s, const char *key)
{
	if (s->preference_error || !key)
		return NULL;
	char *group = g_compute_checksum_for_string(G_CHECKSUM_SHA256, key, -1);
	char *stored_key = g_key_file_get_string(s->preferences, group, "key", NULL);
	char *sink = g_strcmp0(stored_key, key) == 0
			 ? g_key_file_get_string(s->preferences, group, "sink", NULL)
			 : NULL;
	g_free(stored_key);
	g_free(group);
	return sink;
}

gboolean
preference_set(Service *s, const char *key, const char *name, const char *sink, GError **error)
{
	if (s->preference_error) {
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "%s；请修复后重启控制器",
			    s->preference_error);
		return FALSE;
	}
	if (!private_directory(s->state_dir, error))
		return FALSE;
	/* Keep the old data for rollback only. The service serializes all writes. */
	GKeyFile *prefs = s->preferences;
	gsize old_length, length;
	g_autofree char *old = g_key_file_to_data(prefs, &old_length, NULL);
	g_autofree char *group = g_compute_checksum_for_string(G_CHECKSUM_SHA256, key, -1);
	g_key_file_set_integer(prefs, "meta", "version", 1);
	if (sink) {
		g_key_file_set_string(prefs, group, "key", key);
		g_key_file_set_string(prefs, group, "name", name);
		g_key_file_set_string(prefs, group, "sink", sink);
	} else {
		g_key_file_remove_group(prefs, group, NULL);
	}
	g_autofree char *data = g_key_file_to_data(prefs, &length, NULL);
	if (g_file_set_contents_full(s->pref_path, data, length,
				     G_FILE_SET_CONTENTS_CONSISTENT | G_FILE_SET_CONTENTS_DURABLE,
				     0600, error))
		return TRUE;

	g_key_file_unref(prefs);
	s->preferences = g_key_file_new();
	if (old_length)
		g_key_file_load_from_data(s->preferences, old, old_length, G_KEY_FILE_NONE, NULL);
	return FALSE;
}
