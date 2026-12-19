/* SPDX-License-Identifier: MIT */
/* vtclip: command line client for vtclipd. */
#include "proto.h"
#include "text.h"

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static void usage(FILE *f)
{
	fprintf(f,
		"usage: vtclip get [--raw]     print the console selection\n"
		"                              (--raw: exactly what a gpm paste inserts)\n"
		"       vtclip set [TEXT...]   set it (from stdin if no TEXT)\n"
		"       vtclip watch           print foreground VT changes\n");
}

static int die_conn(void)
{
	fprintf(stderr, "vtclip: cannot connect to %s: %s (is vtclipd running?)\n",
		VTCLIP_SOCKET_PATH, strerror(errno));
	return 1;
}

/* Waits for the reply to a request, skipping VT events. */
static int wait_reply(int fd, char **buf, size_t *len)
{
	for (;;) {
		uint8_t type;

		if (vtclip_read_frame(fd, &type, buf, len) < 0) {
			fprintf(stderr, "vtclip: %s\n", strerror(errno));
			return -1;
		}
		if (type == VTCLIP_REP_OK)
			return 0;
		if (type == VTCLIP_REP_ERR) {
			fprintf(stderr, "vtclip: daemon: %.*s\n", (int)*len, *buf);
			free(*buf);
			*buf = NULL;
			return -1;
		}
		free(*buf);
	}
}

static char *read_stdin(size_t *len)
{
	size_t cap = 65536, n = 0;
	char *b = malloc(cap);

	while (b) {
		ssize_t k;

		if (n == cap) {
			char *nb;

			if (cap >= VTCLIP_MAX_PAYLOAD) {
				fprintf(stderr, "vtclip: input larger than %u bytes\n",
					VTCLIP_MAX_PAYLOAD);
				free(b);
				return NULL;
			}
			cap *= 2;
			nb = realloc(b, cap);
			if (!nb) {
				free(b);
				return NULL;
			}
			b = nb;
		}
		k = read(STDIN_FILENO, b + n, cap - n);
		if (k < 0 && errno == EINTR)
			continue;
		if (k < 0) {
			free(b);
			return NULL;
		}
		if (k == 0)
			break;
		n += (size_t)k;
	}
	*len = n;
	return b;
}

static int cmd_get(int fd, int raw)
{
	char *buf;
	size_t len;

	if (vtclip_write_frame(fd, raw ? VTCLIP_REQ_GET_RAW : VTCLIP_REQ_GET, NULL, 0) < 0 ||
	    wait_reply(fd, &buf, &len) < 0)
		return 1;
	if (isatty(STDOUT_FILENO)) {
		/* Clipboard text can come from a web page: never feed escape
		 * sequences to the terminal we are printing on. Pipes get the
		 * exact bytes. */
		size_t n;
		char *s = vtclip_sanitize(buf, len, SIZE_MAX, SIZE_MAX, &n);

		free(buf);
		if (!s)
			return 1;
		buf = s;
		len = n;
	}
	fwrite(buf, 1, len, stdout);
	free(buf);
	return 0;
}

static int cmd_set(int fd, int argc, char **argv)
{
	char *text, *buf;
	size_t len = 0;

	if (argc == 0) {
		text = read_stdin(&len);
		if (!text)
			return 1;
	} else {
		size_t off = 0;

		for (int i = 0; i < argc; i++)
			len += strlen(argv[i]) + 1;
		text = malloc(len);
		if (!text)
			return 1;
		for (int i = 0; i < argc; i++) {
			size_t l = strlen(argv[i]);

			memcpy(text + off, argv[i], l);
			off += l;
			text[off++] = ' ';
		}
		len = off - 1;
	}
	if (vtclip_write_frame(fd, VTCLIP_REQ_SET, text, len) < 0 ||
	    wait_reply(fd, &buf, &len) < 0) {
		free(text);
		return 1;
	}
	free(buf);
	free(text);
	return 0;
}

static int cmd_watch(int fd)
{
	char *buf;
	size_t len;

	if (vtclip_write_frame(fd, VTCLIP_REQ_WATCH, NULL, 0) < 0 ||
	    wait_reply(fd, &buf, &len) < 0)
		return 1;
	free(buf);
	for (;;) {
		uint8_t type;

		if (vtclip_read_frame(fd, &type, &buf, &len) < 0)
			return 1;
		if (type == VTCLIP_EVT_VT && len == sizeof(struct vtclip_evt_vt)) {
			const unsigned char *b = (const unsigned char *)buf;
			uint32_t vt = b[0] | b[1] << 8 | b[2] << 16 | (uint32_t)b[3] << 24;
			uint32_t mode = b[4] | b[5] << 8 | b[6] << 16 | (uint32_t)b[7] << 24;

			printf("vt=%u mode=%s\n", vt,
			       mode == VTCLIP_MODE_TEXT	    ? "text" :
			       mode == VTCLIP_MODE_GRAPHICS ? "graphics" :
							      "unknown");
			fflush(stdout);
		} else if (type == VTCLIP_EVT_SEL) {
			puts("selection changed");
			fflush(stdout);
		}
		free(buf);
	}
}

int main(int argc, char **argv)
{
	int fd;

	if (argc < 2) {
		usage(stderr);
		return 2;
	}
	if (!strcmp(argv[1], "-h") || !strcmp(argv[1], "--help")) {
		usage(stdout);
		return 0;
	}
	if (strcmp(argv[1], "get") && strcmp(argv[1], "set") &&
	    strcmp(argv[1], "watch")) {
		usage(stderr);
		return 2;
	}
	fd = vtclip_connect();
	if (fd < 0)
		return die_conn();
	if (!strcmp(argv[1], "get"))
		return cmd_get(fd, argc > 2 && !strcmp(argv[2], "--raw"));
	if (!strcmp(argv[1], "set"))
		return cmd_set(fd, argc - 2, argv + 2);
	return cmd_watch(fd);
}
