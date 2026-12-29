// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * fingerprint-sync: brings the prints fprintd knows and the prints the sensor (its service in front of the TEE) holds
 * into line before fprintd starts (tuxling-fingerprint-sync.service, docs/fingerabdruck.md).
 *
 * fprintd keeps one file per user and finger below /var/lib/fprint/<user>/lisbonfpc/<device>/; the print in
 * it only names the finger id of the HAL. The HAL keeps the templates, sealed by the TEE. After a lost or unreadable
 * template store (new TEE firmware, store moved aside by the bridge) or a lost fprintd directory both sides differ:
 *  - a fprintd file whose finger id the HAL does not list is deleted (the finger would never match);
 *  - a finger id of the HAL that no fprintd file names is deleted in the HAL (nobody could use or delete it).
 * Without an answer of the service (no runtime, HAL not ready) nothing is changed.
 *
 * Usage: fingerprint-sync SOCKET DEVICE [STORE]   (default /var/lib/fprint)
 * DEVICE is the name of the device in the driver. Both empty: the phone names no sensor, nothing to do.
 */
#include <errno.h>
#include <fprint.h>
#include <glib.h>
#include <glib/gstdio.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#define DRIVER "lisbonfpc"
#define MSG_MAX 512
#define ANSWER_MS 10000

static int bridge_connect(const char *path)
{
	struct sockaddr_un addr = { .sun_family = AF_UNIX };
	int fd;

	if (strlen(path) >= sizeof(addr.sun_path))
		return -1;
	strcpy(addr.sun_path, path);
	fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
	if (fd < 0)
		return -1;
	if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
		close(fd);
		return -1;
	}
	return fd;
}

/* one request, the final answer (OK.../ERR...) into buf */
static int bridge_request(int fd, const char *msg, char *buf, size_t size)
{
	struct pollfd p = { .fd = fd, .events = POLLIN };
	ssize_t len;

	if (send(fd, msg, strlen(msg), MSG_NOSIGNAL) < 0)
		return -1;
	for (;;) {
		if (poll(&p, 1, ANSWER_MS) <= 0)
			return -1;
		len = recv(fd, buf, size - 1, 0);
		if (len <= 0)
			return -1;
		buf[len] = 0;
		if (!strncmp(buf, "OK", 2) || !strncmp(buf, "ERR", 3))
			return 0;
	}
}

static guint32 print_fid(const char *file)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(FpPrint) print = NULL;
	g_autoptr(GVariant) data = NULL;
	g_autofree guchar *content = NULL;
	gsize len = 0;
	guint32 fid = 0;

	if (!g_file_get_contents(file, (gchar **)&content, &len, &error)) {
		g_printerr("%s: %s\n", file, error->message);
		return 0;
	}
	print = fp_print_deserialize(content, len, &error);
	if (!print) {
		g_printerr("%s: %s\n", file, error->message);
		return 0;
	}
	g_object_get(print, "fpi-data", &data, NULL);
	if (data && g_variant_check_format_string(data, "(u)", FALSE))
		g_variant_get(data, "(u)", &fid);
	return fid;
}

int main(int argc, char **argv)
{
	const char *sock = argc > 2 ? argv[1] : "";
	const char *device = argc > 2 ? argv[2] : "";
	const char *store = argc > 3 ? argv[3] : "/var/lib/fprint";
	g_autoptr(GHashTable) sensor = g_hash_table_new(g_direct_hash, g_direct_equal);
	g_autoptr(GHashTable) named = g_hash_table_new(g_direct_hash, g_direct_equal);
	g_autoptr(GDir) users = NULL;
	char answer[MSG_MAX];
	const char *user;
	GHashTableIter it;
	gpointer key;
	int fd, removed = 0, kept = 0;

	if (!*sock && !*device) {
		g_print("no sensor named, nothing to compare\n");
		return 0;
	}
	if (!*sock || !*device || strchr(device, '/')) {
		g_printerr("usage: fingerprint-sync SOCKET DEVICE [STORE]\n");
		return 2;
	}
	fd = bridge_connect(sock);
	if (fd < 0) {
		g_print("fingerprint service not reachable (%s), nothing to compare\n", g_strerror(errno));
		return 0;
	}
	if (bridge_request(fd, "HELLO", answer, sizeof(answer)) < 0 || strncmp(answer, "OK 1 ", 5)) {
		g_print("fingerprint sensor not ready, nothing to compare\n");
		return 0;
	}
	if (bridge_request(fd, "LIST", answer, sizeof(answer)) < 0 || strncmp(answer, "OK", 2)) {
		g_printerr("list of the sensor failed: %s\n", answer);
		return 1;
	}
	{
		g_auto(GStrv) ids = g_strsplit(answer + 2, " ", -1);

		for (int i = 0; ids[i]; i++) {
			guint64 fid = g_ascii_strtoull(ids[i], NULL, 10);

			if (fid && fid <= G_MAXUINT32)
				g_hash_table_add(sensor, GUINT_TO_POINTER((guint)fid));
		}
	}

	users = g_dir_open(store, 0, NULL);
	while (users && (user = g_dir_read_name(users))) {
		g_autofree char *dir = g_build_filename(store, user, DRIVER, device, NULL);
		g_autoptr(GDir) fingers = g_dir_open(dir, 0, NULL);
		const char *finger;

		while (fingers && (finger = g_dir_read_name(fingers))) {
			g_autofree char *file = g_build_filename(dir, finger, NULL);
			guint32 fid = print_fid(file);

			if (fid && g_hash_table_contains(sensor, GUINT_TO_POINTER(fid))) {
				g_hash_table_add(named, GUINT_TO_POINTER(fid));
				kept++;
				continue;
			}
			if (g_unlink(file) < 0) {
				g_printerr("%s: %s\n", file, g_strerror(errno));
				continue;
			}
			g_print("removed print of %s (finger %s, id %u): the sensor does not hold it\n", user, finger, fid);
			removed++;
		}
	}

	g_hash_table_iter_init(&it, sensor);
	while (g_hash_table_iter_next(&it, &key, NULL)) {
		g_autofree char *msg = NULL;

		if (g_hash_table_contains(named, key))
			continue;
		msg = g_strdup_printf("DELETE %u", GPOINTER_TO_UINT(key));
		if (bridge_request(fd, msg, answer, sizeof(answer)) < 0 || strcmp(answer, "OK")) {
			g_printerr("deleting id %u in the sensor failed: %s\n", GPOINTER_TO_UINT(key), answer);
			continue;
		}
		g_print("deleted id %u in the sensor: no user owns it\n", GPOINTER_TO_UINT(key));
		removed++;
	}
	close(fd);
	g_print("prints compared: %d in use, %d removed\n", kept, removed);
	return 0;
}
