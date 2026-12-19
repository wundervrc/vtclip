/* SPDX-License-Identifier: MIT */
#include "proto.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

static int write_all(int fd, const void *buf, size_t len)
{
	const char *p = buf;

	while (len) {
		ssize_t n = send(fd, p, len, MSG_NOSIGNAL);

		if (n < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		p += n;
		len -= (size_t)n;
	}
	return 0;
}

static int read_all(int fd, void *buf, size_t len)
{
	char *p = buf;

	while (len) {
		ssize_t n = read(fd, p, len);

		if (n < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		if (n == 0) {
			errno = ECONNRESET;
			return -1;
		}
		p += n;
		len -= (size_t)n;
	}
	return 0;
}

int vtclip_write_frame(int fd, uint8_t type, const void *buf, size_t len)
{
	unsigned char hdr[VTCLIP_HDR_LEN];

	if (len > VTCLIP_MAX_PAYLOAD) {
		errno = EMSGSIZE;
		return -1;
	}
	hdr[0] = type;
	hdr[1] = (unsigned char)(len & 0xff);
	hdr[2] = (unsigned char)((len >> 8) & 0xff);
	hdr[3] = (unsigned char)((len >> 16) & 0xff);
	hdr[4] = (unsigned char)((len >> 24) & 0xff);
	if (write_all(fd, hdr, sizeof hdr) < 0)
		return -1;
	return len ? write_all(fd, buf, len) : 0;
}

int vtclip_read_frame(int fd, uint8_t *type, char **buf, size_t *len)
{
	unsigned char hdr[VTCLIP_HDR_LEN];
	uint32_t n;
	char *p;

	*buf = NULL;
	*len = 0;
	if (read_all(fd, hdr, sizeof hdr) < 0)
		return -1;
	n = (uint32_t)hdr[1] | (uint32_t)hdr[2] << 8 | (uint32_t)hdr[3] << 16 |
	    (uint32_t)hdr[4] << 24;
	if (n > VTCLIP_MAX_PAYLOAD) {
		errno = EMSGSIZE;
		return -1;
	}
	p = malloc((size_t)n + 1);
	if (!p)
		return -1;
	if (n && read_all(fd, p, n) < 0) {
		free(p);
		return -1;
	}
	p[n] = '\0';
	*type = hdr[0];
	*buf = p;
	*len = n;
	return 0;
}

int vtclip_connect(void)
{
	struct sockaddr_un sa;
	int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);

	if (fd < 0)
		return -1;
	memset(&sa, 0, sizeof sa);
	sa.sun_family = AF_UNIX;
	memcpy(sa.sun_path, VTCLIP_SOCKET_PATH, sizeof VTCLIP_SOCKET_PATH);
	if (connect(fd, (struct sockaddr *)&sa, sizeof sa) < 0) {
		int e = errno;

		close(fd);
		errno = e;
		return -1;
	}
	return fd;
}
