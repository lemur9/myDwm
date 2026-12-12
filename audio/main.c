#define _POSIX_C_SOURCE 200809L
#include "audio.h"
#include <errno.h>
#include <fcntl.h>
#include <glib/gstdio.h>
#include <stdio.h>
#include <signal.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static const char *help = "dwm 智能声音控制（原生 C / PulseAudio / GTK3）\n"
			  "  audioctl start | stop | doctor | status | state\n"
			  "  audioctl panel [apps|devices]\n"
			  "  audioctl adjust -100..100 [--device] [--pointer]\n"
			  "  audioctl mute [--device] [--pointer]\n"
			  "  audioctl lock APP_KEY | unlock\n"
			  "  audioctl move APP_KEY SINK_NAME | route APP_KEY SINK_NAME | forget APP_KEY\n"
			  "  audioctl default SINK_NAME\n"
			  "  audioctl set-volume app|sink KEY 0..100\n"
			  "  audioctl set-mute app|sink KEY 0|1\n"
			  "  audioctl set-volume stream ID 0..100 APP_KEY\n"
			  "  audioctl set-mute stream ID 0|1 APP_KEY\n"
			  "state 输出 JSON；status/state/doctor 不自动启动服务。\n";

static gboolean
request(Service *s, int argc, char **argv, char **reply, gboolean *absent, GError **error)
{
	GSocketClient *client = g_socket_client_new();
	g_socket_client_set_timeout(client, 4);
	GSocketAddress *address = g_unix_socket_address_new(s->socket_path);
	GSocketConnection *connection =
	    g_socket_client_connect(client, G_SOCKET_CONNECTABLE(address), NULL, error);
	g_object_unref(address);
	g_object_unref(client);
	if (!connection) {
		if (absent)
			*absent = g_error_matches(*error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND) ||
				  g_error_matches(*error, G_IO_ERROR, G_IO_ERROR_CONNECTION_REFUSED);
		return FALSE;
	}
	GVariant *args = g_variant_ref_sink(g_variant_new_strv((const char *const *)argv, argc));
	char *wire = g_variant_print(args, TRUE), *line = g_strconcat(wire, "\n", NULL);
	g_variant_unref(args);
	g_free(wire);
	gsize count;
	gboolean ok =
	    g_output_stream_write_all(g_io_stream_get_output_stream(G_IO_STREAM(connection)), line,
				      strlen(line), &count, NULL, error);
	g_free(line);
	GVariant *response = NULL;
	if (ok) {
		GDataInputStream *input =
		    g_data_input_stream_new(g_io_stream_get_input_stream(G_IO_STREAM(connection)));
		char *response_line =
		    g_data_input_stream_read_line_utf8(input, &count, NULL, error);
		if (response_line && count < 1024 * 1024)
			response = g_variant_parse(G_VARIANT_TYPE("(bs)"), response_line, NULL,
						   NULL, error);
		g_free(response_line);
		g_object_unref(input);
	}
	gboolean success = FALSE;
	if (response) {
		const char *message;
		g_variant_get(response, "(b&s)", &success, &message);
		*reply = g_strdup(message);
		g_variant_unref(response);
	} else if (ok && error && !*error)
		g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_FAILED,
				    "声音服务没有返回有效响应");
	g_io_stream_close(G_IO_STREAM(connection), NULL, NULL);
	g_object_unref(connection);
	return success;
}

static gboolean
ping(Service *s)
{
	char *args[] = {"ping", NULL}, *reply = NULL;
	gboolean ok = request(s, 1, args, &reply, NULL, NULL);
	g_free(reply);
	return ok;
}

static gboolean
start_service(Service *s, GError **error)
{
	g_autofree char *self = g_file_read_link("/proc/self/exe", error);
	if (!self)
		return FALSE;
	if (!private_directory(s->runtime, error))
		return FALSE;
	char *log = g_build_filename(s->runtime, "daemon.log", NULL);
	struct stat st;
	if (lstat(log, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 1024 * 1024) {
		char *old = g_strconcat(log, ".1", NULL);
		g_rename(log, old);
		g_free(old);
	}
	int fd = g_open(log, O_WRONLY | O_APPEND | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
	if (fd < 0) {
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED, "无法打开日志 %s：%s", log,
			    g_strerror(errno));
		g_free(log);
		return FALSE;
	}
	char *args[] = {self, "daemon", NULL};
	gboolean spawned = g_spawn_async_with_fds(NULL, args, NULL, G_SPAWN_STDIN_FROM_DEV_NULL,
						  NULL, NULL, NULL, -1, fd, fd, error);
	close(fd);
	if (spawned) {
		gint64 deadline = g_get_monotonic_time() + 5 * G_USEC_PER_SEC;
		while (g_get_monotonic_time() < deadline) {
			if (ping(s)) {
				g_free(log);
				return TRUE;
			}
			g_usleep(60000);
		}
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED,
			    "无法启动声音服务，请查看 %s，或执行 audioctl doctor", log);
	}
	g_free(log);
	return FALSE;
}

static int
doctor(void)
{
	int failures = 0;
	g_print("实现：C（无 Python 依赖）\nlibpulse：%s\nGTK：%u.%u.%u\n",
		pa_get_library_version(), gtk_get_major_version(), gtk_get_minor_version(),
		gtk_get_micro_version());
	if (gtk_init_check(NULL, NULL))
		g_print("[OK] GTK3 / 图形桌面\n");
	else {
		g_print("[失败] 无法连接图形桌面，请在 X11 会话中执行\n");
		failures++;
	}
	Display *display = XOpenDisplay(NULL);
	if (display) {
		g_print("[OK] X11\n");
		XCloseDisplay(display);
	} else {
		g_print("[失败] X11\n");
		failures++;
	}
	Backend *backend = backend_new();
	gint64 deadline = g_get_monotonic_time() + 3 * G_USEC_PER_SEC;
	while (!backend_online(backend) && g_get_monotonic_time() < deadline) {
		backend_pump(backend);
		g_usleep(10000);
	}
	GError *error = NULL;
	Snapshot *snapshot = backend_snapshot(backend, &error);
	if (snapshot) {
		g_print("[OK] PulseAudio：%u 个输出，%u 条应用流\n", snapshot->sinks->len,
			snapshot->streams->len);
		snapshot_free(snapshot);
	} else {
		g_print("[失败] %s\n", error ? error->message : "无法读取音频状态");
		failures++;
	}
	g_clear_error(&error);
	backend_free(backend);
	char *notify = g_find_program_in_path("notify-send");
	g_print("[%s] notify-send\n", notify ? "OK" : "可选缺少");
	g_free(notify);
	return failures ? 1 : 0;
}

int
main(int argc, char **argv)
{
	signal(SIGPIPE, SIG_IGN);
	if (argc < 2 || strcmp(argv[1], "help") == 0 || strcmp(argv[1], "--help") == 0) {
		g_print("%s", help);
		return 0;
	}
	if (strcmp(argv[1], "daemon") == 0)
		return run_service();
	if (strcmp(argv[1], "doctor") == 0)
		return doctor();
	Service s = {0};
	GError *error = NULL;
	char *reply = NULL;
	gboolean ok = service_paths(&s, &error);
	if (!ok)
		goto end;
	for (int i = 1; i < argc; i++) {
		if (!g_utf8_validate(argv[i], -1, NULL) || strlen(argv[i]) > 2048) {
			g_set_error_literal(&error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
					    "命令参数无效或过长");
			ok = FALSE;
			goto end;
		}
	}
	gboolean status = strcmp(argv[1], "status") == 0;
	gboolean state = strcmp(argv[1], "state") == 0;
	gboolean stop = strcmp(argv[1], "stop") == 0;
	gboolean absent = FALSE;
	if (strcmp(argv[1], "start") == 0) {
		ok = ping(&s) || start_service(&s, &error);
	} else {
		ok = request(&s, argc - 1, argv + 1, &reply, &absent, &error);
		if (!ok && status) {
			g_clear_error(&error);
			g_free(reply);
			reply = g_strdup(AUDIO_OFFLINE);
			ok = TRUE;
		} else if (absent && !state) {
			/* Retry only when connect failed before any bytes were sent. */
			g_clear_error(&error);
			ok = stop || (start_service(&s, &error) &&
				      request(&s, argc - 1, argv + 1, &reply, NULL, &error));
		}
	}
end:
	if (ok && reply && (strcmp(argv[1], "state") == 0 || strcmp(argv[1], "status") == 0))
		g_print("%s\n", reply);
	if (!ok) {
		const char *message = error ? error->message : reply ? reply : "声音操作失败";
		g_printerr("audioctl: %s\n", message);
		if (strcmp(argv[1], "state") != 0)
			notify_audio("声音控制失败", message, -1);
	}
	g_clear_error(&error);
	g_free(reply);
	g_free(s.runtime);
	g_free(s.state_dir);
	g_free(s.pref_path);
	g_free(s.socket_path);
	return ok ? 0 : 1;
}

