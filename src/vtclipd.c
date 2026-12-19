/* SPDX-License-Identifier: MIT */
/* vtclipd: privileged helper that reads and writes the Linux console
 * (gpm / TIOCLINUX) selection on behalf of allowed users.
 * See docs/DESIGN.md for how and why this works. */
#include "proto.h"
#include "text.h"

#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <linux/capability.h>
#include <linux/kd.h>
#include <linux/tiocl.h>
#include <linux/vt.h>
#include <poll.h>
#include <pthread.h>
#include <pwd.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#define MAX_CLIENTS 16
#define MAX_ALLOW 16
#define GET_CAP (1u << 20)
#define SWITCH_TIMEOUT_MS 1000
#define CLIENT_SNDTIMEO_S 2

struct client {
	int fd;
	uid_t uid;
	bool watch;
	unsigned char *in;
	size_t in_len;
};

static struct {
	uid_t allow[MAX_ALLOW];
	int n_allow;
	int stage_vt;
	int reader_vt;
	bool verbose;
} cfg = { .stage_vt = 63, .reader_vt = 62 };

static struct {
	int listen_fd;
	int tty0_fd;
	int stage_fd;
	int reader_fd;
	int active_fd; /* /sys/class/tty/tty0/active */
	struct client clients[MAX_CLIENTS];
	int last_vt;
	int last_mode;
	char *last_set;      /* original text of the last SET */
	size_t last_set_len;
	char *last_kernel;   /* raw kernel buffer right after applying it */
	size_t last_kernel_len;
	char *pending;       /* sanitized text waiting for a text VT */
	size_t pending_len;
} st = { .listen_fd = -1, .tty0_fd = -1, .stage_fd = -1, .reader_fd = -1,
	 .active_fd = -1, .last_vt = -1, .last_mode = -1 };

static volatile sig_atomic_t quit;

static void logmsg(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void logmsg(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fputc('\n', stderr);
}

#define dbg(...)                              \
	do {                                  \
		if (cfg.verbose)              \
			logmsg(__VA_ARGS__);  \
	} while (0)

static void on_signal(int sig)
{
	(void)sig;
	quit = 1;
}

static long long now_ms(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return (long long)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static void sleep_ms(long ms)
{
	struct timespec t = { ms / 1000, (ms % 1000) * 1000000L };

	while (nanosleep(&t, &t) < 0 && errno == EINTR)
		;
}

static int open_vt(int n, int flags)
{
	char path[32];

	snprintf(path, sizeof path, "/dev/tty%d", n);
	return open(path, flags | O_NOCTTY | O_CLOEXEC);
}

static int write_full(int fd, const void *buf, size_t len)
{
	const char *p = buf;

	while (len) {
		ssize_t n = write(fd, p, len);

		if (n < 0) {
			if (errno == EINTR)
				continue;
			if (errno == EAGAIN) {
				struct pollfd pf = { fd, POLLOUT, 0 };

				poll(&pf, 1, 100);
				continue;
			}
			return -1;
		}
		p += n;
		len -= (size_t)n;
	}
	return 0;
}

/* ---------------------------------------------------------------- VT state */

static int fg_vt(void)
{
	struct vt_stat vs;

	if (ioctl(st.tty0_fd, VT_GETSTATE, &vs) < 0)
		return -1;
	return vs.v_active;
}

/* KD mode of `vt`, which must be the foreground VT. Returns
 * VTCLIP_MODE_TEXT / VTCLIP_MODE_GRAPHICS, or -1.
 *
 * A logged in user's /dev/ttyN is 0600 user:tty and the unit has no
 * CAP_DAC_OVERRIDE, so it cannot be opened. Instead open /dev/tty0 afresh:
 * an open of tty0 binds to whatever VT is in the foreground at that moment
 * (so the long lived st.tty0_fd cannot be used). Checking the foreground
 * before and after rules out a switch in between. */
static int vt_mode(int vt)
{
	int fd, mode = -1, ret = -1;

	if (vt <= 0 || fg_vt() != vt)
		return -1;
	fd = open("/dev/tty0", O_WRONLY | O_NOCTTY | O_CLOEXEC | O_NONBLOCK);
	if (fd < 0) {
		dbg("cannot open /dev/tty0: %s", strerror(errno));
		return -1;
	}
	if (ioctl(fd, KDGETMODE, &mode) == 0 && fg_vt() == vt)
		ret = mode == KD_TEXT ? VTCLIP_MODE_TEXT : VTCLIP_MODE_GRAPHICS;
	close(fd);
	return ret;
}

static int switch_to(int vt)
{
	long long deadline;

	if (ioctl(st.tty0_fd, VT_ACTIVATE, vt) < 0)
		return -1;
	deadline = now_ms() + SWITCH_TIMEOUT_MS;
	while (now_ms() < deadline) {
		if (fg_vt() == vt)
			return 0;
		sleep_ms(1);
	}
	errno = ETIMEDOUT;
	return -1;
}

static int tiocl_setsel(int fd, int xs, int ys, int xe, int ye, int mode)
{
	struct {
		char sub;
		struct tiocl_selection sel;
	} __attribute__((packed)) arg;

	memset(&arg, 0, sizeof arg);
	arg.sub = TIOCL_SETSEL;
	arg.sel.xs = (unsigned short)xs;
	arg.sel.ys = (unsigned short)ys;
	arg.sel.xe = (unsigned short)xe;
	arg.sel.ye = (unsigned short)ye;
	arg.sel.sel_mode = (unsigned short)mode;
	return ioctl(fd, TIOCLINUX, &arg);
}

/* ---------------------------------------------------------------- GET */

struct reader_ctx {
	int fd;
	char *buf;
	size_t len;
	volatile int done;
};

/* Drains the reader VT while TIOCL_PASTESEL runs on the main thread.
 *
 * Careful: paste_selection() holds the tty buffer lock exclusively for the
 * whole paste and sleeps whenever the 4 KiB n_tty buffer is full. Both
 * n_tty_poll() and n_tty_read() call tty_buffer_flush_work() when the input
 * queue is empty, which waits for that lock: polling or over-reading here
 * deadlocks (reader in D state, paste waiting for unthrottle). So only ever
 * read() exactly the number of bytes TIOCINQ reports, which never flushes,
 * and sleep briefly otherwise. */
static void *reader_thread(void *p)
{
	struct reader_ctx *r = p;
	char tmp[4096];

	for (;;) {
		int avail = 0;
		ssize_t n;

		if (ioctl(r->fd, TIOCINQ, &avail) < 0 || avail <= 0) {
			if (r->done)
				break;
			sleep_ms(1);
			continue;
		}
		if ((size_t)avail > sizeof tmp)
			avail = (int)sizeof tmp;
		n = read(r->fd, tmp, (size_t)avail);
		if (n > 0) {
			size_t take = (size_t)n;

			if (r->len + take > GET_CAP)
				take = GET_CAP - r->len;
			memcpy(r->buf + r->len, tmp, take);
			r->len += take;
		}
	}
	return NULL;
}

/* Reads the raw kernel selection buffer via TIOCL_PASTESEL on the reader
 * VT. Returns malloc'd buffer (NUL terminated) or NULL on error. */
static char *kernel_get(size_t *len)
{
	struct reader_ctx r = { .fd = st.reader_fd };
	pthread_t th;
	char sub = TIOCL_PASTESEL;
	int ret;

	*len = 0;
	r.buf = malloc(GET_CAP + 1);
	if (!r.buf)
		return NULL;
	tcflush(st.reader_fd, TCIFLUSH);
	if (pthread_create(&th, NULL, reader_thread, &r) != 0) {
		free(r.buf);
		return NULL;
	}
	ret = ioctl(st.reader_fd, TIOCLINUX, &sub);
	/* The ioctl returns once everything is in the ldisc; the thread
	 * exits after it has drained TIOCINQ to zero. */
	r.done = 1;
	pthread_join(th, NULL);
	if (ret < 0) {
		logmsg("PASTESEL: %s", strerror(errno));
		free(r.buf);
		return NULL;
	}
	r.buf[r.len] = '\0';
	*len = r.len;
	return r.buf;
}

/* ---------------------------------------------------------------- SET */

/* Reads "ESC [ row ; col R" from the stage VT input. */
static int read_cursor(int fd, int *row, int *col)
{
	char buf[64];
	size_t n = 0;
	long long deadline = now_ms() + 300;

	while (n < sizeof buf - 1 && now_ms() < deadline) {
		struct pollfd pf = { fd, POLLIN, 0 };
		ssize_t k;

		if (poll(&pf, 1, 50) <= 0)
			continue;
		k = read(fd, buf + n, sizeof buf - 1 - n);
		if (k <= 0)
			continue;
		n += (size_t)k;
		buf[n] = '\0';
		if (strchr(buf, 'R')) {
			char *esc = strrchr(buf, '\033');

			if (esc && sscanf(esc, "\033[%d;%dR", row, col) == 2)
				return 0;
			return -1;
		}
	}
	return -1;
}

/* Finds the last non blank cell (1-based column) on 1-based `row` of the
 * stage VT via /dev/vcsuN. Returns 0 if the row is blank, -1 on error. */
static int last_cell(int row, int cols)
{
	char path[32];
	uint32_t *line;
	int fd, x, ret = -1;
	off_t off;

	if (row < 1 || cols < 1)
		return -1;
	snprintf(path, sizeof path, "/dev/vcsu%d", cfg.stage_vt);
	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return -1;
	line = calloc((size_t)cols, sizeof *line);
	if (!line)
		goto out;
	off = (off_t)(row - 1) * cols * (off_t)sizeof(uint32_t);
	if (pread(fd, line, (size_t)cols * sizeof *line, off) !=
	    (ssize_t)((size_t)cols * sizeof *line))
		goto out;
	ret = 0;
	for (x = cols; x >= 1; x--) {
		uint32_t c = line[x - 1];

		if (c != ' ' && c != 0) {
			ret = x;
			break;
		}
	}
out:
	free(line);
	close(fd);
	return ret;
}

static void stage_wipe(void)
{
	static const char wipe[] = "\033c\033[?25l\033[2J\033[H";

	write_full(st.stage_fd, wipe, sizeof wipe - 1);
	tcdrain(st.stage_fd);
}

/* Draws `text` on the stage VT and selects it. Requires a text VT in the
 * foreground. Returns 0 on success. */
static int apply_selection(const char *text, size_t len)
{
	static const char pre[] =
		"\033c"        /* full reset: clears modes, bracketed paste */
		"\033%G"       /* UTF-8 */
		"\033[?25l"    /* hide cursor */
		"\033[30;40m"  /* black on black */
		"\033[2J\033[H";
	struct winsize ws;
	int back, row = 0, col = 0, endx, endy, ret = -1;
	bool ends_nl = len && text[len - 1] == '\n';
	size_t i, start;

	back = fg_vt();
	if (back <= 0 || back == cfg.stage_vt || back == cfg.reader_vt)
		return -1;
	if (vt_mode(back) != VTCLIP_MODE_TEXT)
		return -1;
	if (ioctl(st.stage_fd, TIOCGWINSZ, &ws) < 0 || ws.ws_col == 0)
		return -1;

	tcflush(st.stage_fd, TCIFLUSH);
	if (write_full(st.stage_fd, pre, sizeof pre - 1) < 0)
		return -1;
	for (start = i = 0; i < len; i++) {
		if (text[i] != '\n')
			continue;
		if (write_full(st.stage_fd, text + start, i - start) < 0 ||
		    write_full(st.stage_fd, "\r\n", 2) < 0)
			goto wipe;
		start = i + 1;
	}
	if (write_full(st.stage_fd, text + start, len - start) < 0 ||
	    write_full(st.stage_fd, "\033[6n", 4) < 0)
		goto wipe;
	tcdrain(st.stage_fd);
	if (read_cursor(st.stage_fd, &row, &col) < 0) {
		logmsg("stage: no cursor position report");
		goto wipe;
	}
	if (ends_nl) {
		endy = row > 1 ? row - 1 : 1;
		endx = ws.ws_col;
	} else {
		endy = row;
		endx = last_cell(row, ws.ws_col);
		if (endx <= 0)
			endx = ws.ws_col;
	}
	dbg("stage: %zu bytes, end at row %d col %d", len, endy, endx);

	if (switch_to(cfg.stage_vt) < 0) {
		logmsg("switch to stage vt %d: %s", cfg.stage_vt, strerror(errno));
		switch_to(back);
		goto wipe;
	}
	if (tiocl_setsel(st.stage_fd, 1, 1, endx, endy, TIOCL_SELCHAR) < 0)
		logmsg("SETSEL: %s", strerror(errno));
	else
		ret = 0;
	tiocl_setsel(st.stage_fd, 0, 0, 0, 0, TIOCL_SELCLEAR);
	if (switch_to(back) < 0)
		logmsg("switch back to vt %d: %s", back, strerror(errno));
wipe:
	stage_wipe();
	return ret;
}

static void apply_pending(void)
{
	size_t klen;
	char *k;

	if (!st.pending)
		return;
	if (apply_selection(st.pending, st.pending_len) < 0)
		return; /* keep pending, retry on next switch */
	free(st.pending);
	st.pending = NULL;
	st.pending_len = 0;
	k = kernel_get(&klen);
	free(st.last_kernel);
	st.last_kernel = k;
	st.last_kernel_len = k ? klen : 0;
}

/* ---------------------------------------------------------------- clients */

static void client_close(struct client *c)
{
	if (c->fd >= 0)
		close(c->fd);
	free(c->in);
	memset(c, 0, sizeof *c);
	c->fd = -1;
}

static int client_send(struct client *c, uint8_t type, const void *p, size_t n)
{
	if (vtclip_write_frame(c->fd, type, p, n) < 0) {
		dbg("client fd %d: send failed: %s", c->fd, strerror(errno));
		client_close(c);
		return -1;
	}
	return 0;
}

static void send_err(struct client *c, const char *msg)
{
	client_send(c, VTCLIP_REP_ERR, msg, strlen(msg));
}

static void send_vt_event(struct client *c)
{
	struct vtclip_evt_vt e;
	unsigned char *b = (unsigned char *)&e;
	uint32_t vt = (uint32_t)st.last_vt, mode = (uint32_t)st.last_mode;

	for (int i = 0; i < 4; i++) {
		b[i] = (unsigned char)(vt >> (8 * i));
		b[4 + i] = (unsigned char)(mode >> (8 * i));
	}
	client_send(c, VTCLIP_EVT_VT, &e, sizeof e);
}

static void handle_get(struct client *c, bool raw_only)
{
	size_t len;
	char *raw;

	if (st.pending && !raw_only) {
		client_send(c, VTCLIP_REP_OK, st.last_set, st.last_set_len);
		return;
	}
	raw = kernel_get(&len);
	if (!raw) {
		send_err(c, "cannot read console selection");
		return;
	}
	if (!raw_only && st.last_set && st.last_kernel && len == st.last_kernel_len &&
	    memcmp(raw, st.last_kernel, len) == 0) {
		client_send(c, VTCLIP_REP_OK, st.last_set, st.last_set_len);
	} else {
		len = vtclip_normalize_kernel(raw, len);
		if (!vtclip_utf8_valid(raw, len)) {
			/* Selected on a VT whose keyboard is not in Unicode
			 * mode: one Latin-1 byte per cell. */
			size_t ulen;
			char *u = vtclip_latin1_to_utf8(raw, len, &ulen);

			if (!u) {
				free(raw);
				send_err(c, "out of memory");
				return;
			}
			free(raw);
			raw = u;
			len = ulen;
		}
		client_send(c, VTCLIP_REP_OK, raw, len);
	}
	free(raw);
}

/* Tell the other watchers that the selection text changed. */
static void notify_set(const struct client *from)
{
	for (int i = 0; i < MAX_CLIENTS; i++)
		if (st.clients[i].fd >= 0 && st.clients[i].watch &&
		    &st.clients[i] != from)
			client_send(&st.clients[i], VTCLIP_EVT_SEL, NULL, 0);
}

static void handle_set(struct client *c, const char *p, size_t n)
{
	struct winsize ws;
	size_t rows = 24, cols = 80, slen;
	char *s, *copy;

	if (n == 0) {
		client_send(c, VTCLIP_REP_OK, NULL, 0);
		return;
	}
	if (ioctl(st.stage_fd, TIOCGWINSZ, &ws) == 0 && ws.ws_row > 1 &&
	    ws.ws_col > 0) {
		rows = ws.ws_row;
		cols = ws.ws_col;
	}
	/* Keep one spare row so an underestimated width cannot scroll. */
	s = vtclip_sanitize(p, n, rows - 1, rows * cols * 4, &slen);
	/* Keep the original for GET (fidelity: tabs, long text), but as valid
	 * UTF-8 without NUL bytes, since it is served to X as UTF8_STRING and
	 * C string consumers would truncate at a NUL. */
	copy = vtclip_text_repair(p, n, &n);
	if (!s || !copy) {
		free(s);
		free(copy);
		send_err(c, "out of memory");
		return;
	}
	slen = vtclip_fit_rows(s, slen, cols, rows - 1);

	free(st.last_set);
	st.last_set = copy;
	st.last_set_len = n;
	free(st.last_kernel);
	st.last_kernel = NULL;
	st.last_kernel_len = 0;
	free(st.pending);
	st.pending = NULL;
	st.pending_len = 0;
	if (slen == 0) {
		/* Nothing printable: keep last_set for GET but do not touch
		 * the console selection. */
		free(s);
		client_send(c, VTCLIP_REP_OK, NULL, 0);
		notify_set(c);
		return;
	}
	st.pending = s;
	st.pending_len = slen;
	dbg("set: %zu bytes from uid %u (%zu after sanitizing)", n,
	    (unsigned)c->uid, slen);
	apply_pending();
	client_send(c, VTCLIP_REP_OK, NULL, 0);
	notify_set(c);
}

static void handle_frame(struct client *c, uint8_t type, const char *p, size_t n)
{
	switch (type) {
	case VTCLIP_REQ_GET:
		handle_get(c, false);
		break;
	case VTCLIP_REQ_GET_RAW:
		handle_get(c, true);
		break;
	case VTCLIP_REQ_SET:
		handle_set(c, p, n);
		break;
	case VTCLIP_REQ_WATCH:
		c->watch = true;
		if (client_send(c, VTCLIP_REP_OK, NULL, 0) == 0)
			send_vt_event(c);
		break;
	default:
		send_err(c, "unknown request");
		client_close(c);
	}
}

static void client_readable(struct client *c)
{
	unsigned char tmp[65536];
	ssize_t n = read(c->fd, tmp, sizeof tmp);
	unsigned char *nb;

	if (n <= 0) {
		if (n < 0 && (errno == EINTR || errno == EAGAIN))
			return;
		client_close(c);
		return;
	}
	if (c->in_len + (size_t)n > VTCLIP_MAX_PAYLOAD + VTCLIP_HDR_LEN) {
		logmsg("client uid %u: oversized frame, dropping", (unsigned)c->uid);
		client_close(c);
		return;
	}
	nb = realloc(c->in, c->in_len + (size_t)n);
	if (!nb) {
		client_close(c);
		return;
	}
	c->in = nb;
	memcpy(c->in + c->in_len, tmp, (size_t)n);
	c->in_len += (size_t)n;

	while (c->fd >= 0 && c->in_len >= VTCLIP_HDR_LEN) {
		uint32_t len = (uint32_t)c->in[1] | (uint32_t)c->in[2] << 8 |
			       (uint32_t)c->in[3] << 16 | (uint32_t)c->in[4] << 24;
		size_t total;
		uint8_t type;
		char *payload;

		if (len > VTCLIP_MAX_PAYLOAD) {
			client_close(c);
			return;
		}
		total = VTCLIP_HDR_LEN + (size_t)len;
		if (c->in_len < total)
			break;
		type = c->in[0];
		payload = malloc((size_t)len + 1);
		if (!payload) {
			client_close(c);
			return;
		}
		memcpy(payload, c->in + VTCLIP_HDR_LEN, len);
		payload[len] = '\0';
		memmove(c->in, c->in + total, c->in_len - total);
		c->in_len -= total;
		handle_frame(c, type, payload, len);
		free(payload);
	}
}

static bool uid_allowed(uid_t uid)
{
	if (uid == 0)
		return true;
	for (int i = 0; i < cfg.n_allow; i++)
		if (cfg.allow[i] == uid)
			return true;
	return false;
}

static void accept_client(void)
{
	struct ucred cred;
	socklen_t cl = sizeof cred;
	struct timeval tv = { CLIENT_SNDTIMEO_S, 0 };
	int fd = accept4(st.listen_fd, NULL, NULL, SOCK_CLOEXEC | SOCK_NONBLOCK);
	struct client *slot = NULL;

	if (fd < 0)
		return;
	if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &cl) < 0 ||
	    !uid_allowed(cred.uid)) {
		static long long last_log;
		static unsigned suppressed;
		long long t = now_ms();

		/* Any local user can connect; do not let them flood the log. */
		if (t - last_log >= 10000) {
			logmsg("rejected connection from uid %d (%u more suppressed)",
			       cl == sizeof cred ? (int)cred.uid : -1, suppressed);
			last_log = t;
			suppressed = 0;
		} else {
			suppressed++;
		}
		close(fd);
		return;
	}
	for (int i = 0; i < MAX_CLIENTS; i++) {
		if (st.clients[i].fd < 0) {
			slot = &st.clients[i];
			break;
		}
	}
	if (!slot) {
		dbg("too many clients");
		close(fd);
		return;
	}
	/* Replies are written blocking with a timeout so a stuck client
	 * cannot wedge the daemon forever. */
	fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) & ~O_NONBLOCK);
	setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
	memset(slot, 0, sizeof *slot);
	slot->fd = fd;
	slot->uid = cred.uid;
	dbg("client fd %d uid %u connected", fd, (unsigned)cred.uid);
}

/* ---------------------------------------------------------------- VT watch */

static int read_active(void)
{
	char buf[32];
	ssize_t n;
	int vt;

	n = pread(st.active_fd, buf, sizeof buf - 1, 0);
	if (n <= 0)
		return -1;
	buf[n] = '\0';
	if (sscanf(buf, "tty%d", &vt) != 1)
		return -1;
	return vt;
}

static void vt_changed(void)
{
	int vt = read_active();
	int mode;

	if (vt <= 0 || vt == cfg.stage_vt)
		return; /* our own flip, or garbage */
	mode = vt_mode(vt);
	/* A freshly activated gamescope may switch KD mode a moment after
	 * the VT switch; re-check briefly when it looks like text. */
	if (mode == VTCLIP_MODE_TEXT && vt != st.last_vt) {
		sleep_ms(30);
		if (fg_vt() != vt)
			return;
		mode = vt_mode(vt);
	}
	if (vt == st.last_vt && mode == st.last_mode)
		return;
	st.last_vt = vt;
	st.last_mode = mode;
	dbg("foreground vt %d (%s)", vt, mode == VTCLIP_MODE_TEXT ? "text" : "graphics");
	if (mode == VTCLIP_MODE_TEXT)
		apply_pending();
	for (int i = 0; i < MAX_CLIENTS; i++)
		if (st.clients[i].fd >= 0 && st.clients[i].watch)
			send_vt_event(&st.clients[i]);
}

/* ---------------------------------------------------------------- setup */

static int setup_vt(int vt, const char *role)
{
	struct termios t;
	int fd;

	if (vt < 1 || vt > MAX_NR_CONSOLES) {
		logmsg("%s vt %d out of range", role, vt);
		return -1;
	}
	fd = open_vt(vt, O_RDWR | O_NONBLOCK);
	if (fd < 0) {
		logmsg("open %s vt %d: %s", role, vt, strerror(errno));
		return -1;
	}
	if (ioctl(fd, TIOCEXCL) < 0)
		logmsg("warning: TIOCEXCL on vt %d: %s", vt, strerror(errno));
	if (tcgetattr(fd, &t) == 0) {
		cfmakeraw(&t);
		t.c_cc[VMIN] = 0;
		t.c_cc[VTIME] = 0;
		tcsetattr(fd, TCSANOW, &t);
	}
	/* The kernel stores the selection as UTF-8 only when the foreground
	 * VT keyboard is in K_UNICODE, and the stage is foreground then. */
	if (ioctl(fd, KDSKBMODE, K_UNICODE) < 0)
		logmsg("warning: KDSKBMODE on vt %d: %s", vt, strerror(errno));
	/* Reset: disables bracketed paste on the reader, blank stage. */
	static const char reset[] = "\033c\033%G\033[?25l\033[2J\033[H";

	write_full(fd, reset, sizeof reset - 1);
	return fd;
}

static int setup_socket(void)
{
	struct sockaddr_un sa;
	int fd;

	const mode_t dir_mode = S_IRWXU | S_IRGRP | S_IXGRP | S_IROTH | S_IXOTH;
	const mode_t sock_mode = S_IRUSR | S_IWUSR | S_IRGRP | S_IWGRP |
				 S_IROTH | S_IWOTH; /* access is checked via SO_PEERCRED */

	if (mkdir("/run/vtclip", dir_mode) < 0 && errno != EEXIST) {
		logmsg("mkdir /run/vtclip: %s", strerror(errno));
		return -1;
	}
	chmod("/run/vtclip", dir_mode);
	unlink(VTCLIP_SOCKET_PATH);
	fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
	if (fd < 0)
		return -1;
	memset(&sa, 0, sizeof sa);
	sa.sun_family = AF_UNIX;
	memcpy(sa.sun_path, VTCLIP_SOCKET_PATH, sizeof VTCLIP_SOCKET_PATH);
	if (bind(fd, (struct sockaddr *)&sa, sizeof sa) < 0 ||
	    chmod(VTCLIP_SOCKET_PATH, sock_mode) < 0 || listen(fd, 8) < 0) {
		logmsg("socket %s: %s", VTCLIP_SOCKET_PATH, strerror(errno));
		close(fd);
		return -1;
	}
	return fd;
}

/* Drops every capability except the two TIOCLINUX/VT ioctls need, and
 * forbids regaining any. systemd already sandboxes us much further; this
 * is for other init systems. Done without libcap. */
static int drop_privileges(void)
{
	static const int keep[] = { CAP_SYS_ADMIN, CAP_SYS_TTY_CONFIG };
	struct __user_cap_header_struct h = { _LINUX_CAPABILITY_VERSION_3, 0 };
	struct __user_cap_data_struct d[2];
	uint32_t want[2] = { 0, 0 };

	for (size_t i = 0; i < sizeof keep / sizeof keep[0]; i++)
		want[keep[i] / 32] |= 1u << (keep[i] % 32);
	/* Bounding set: needs CAP_SETPCAP, which a sandboxing init may
	 * already have removed (and then also the caps). Best effort. */
	for (int cap = 0; prctl(PR_CAPBSET_READ, cap, 0, 0, 0) >= 0; cap++)
		if (!(want[cap / 32] & (1u << (cap % 32))))
			prctl(PR_CAPBSET_DROP, cap, 0, 0, 0);
	prctl(PR_CAP_AMBIENT, PR_CAP_AMBIENT_CLEAR_ALL, 0, 0, 0);
	if (syscall(SYS_capget, &h, d) < 0) {
		logmsg("capget: %s", strerror(errno));
		return -1;
	}
	bool minimal = true;

	for (int i = 0; i < 2; i++) {
		if ((d[i].permitted & ~want[i]) || d[i].inheritable ||
		    d[i].effective != d[i].permitted)
			minimal = false;
		d[i].permitted &= want[i];
		d[i].effective = d[i].permitted;
		d[i].inheritable = 0;
	}
	/* Already minimal (systemd unit, whose syscall filter also blocks
	 * capset): nothing to do. */
	if (!minimal && syscall(SYS_capset, &h, d) < 0) {
		logmsg("capset: %s", strerror(errno));
		return -1;
	}
	if ((d[0].effective & want[0]) != want[0] ||
	    (d[1].effective & want[1]) != want[1]) {
		logmsg("missing CAP_SYS_ADMIN or CAP_SYS_TTY_CONFIG");
		return -1;
	}
	if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) < 0) {
		logmsg("no_new_privs: %s", strerror(errno));
		return -1;
	}
	return 0;
}

static void usage(FILE *f)
{
	fprintf(f,
		"usage: vtclipd -a USER [-a USER...] [options]\n"
		"  -a, --allow USER     allow USER to use the socket (repeatable)\n"
		"  -s, --stage-vt N     unused VT used to stage text (default 63)\n"
		"  -r, --reader-vt N    unused VT used to read the selection (default 62)\n"
		"  -v, --verbose        debug logging (never logs clipboard contents)\n"
		"  -h, --help\n");
}

static int parse_args(int argc, char **argv)
{
	static const struct option opts[] = {
		{ "allow", required_argument, NULL, 'a' },
		{ "stage-vt", required_argument, NULL, 's' },
		{ "reader-vt", required_argument, NULL, 'r' },
		{ "verbose", no_argument, NULL, 'v' },
		{ "help", no_argument, NULL, 'h' },
		{ NULL, 0, NULL, 0 },
	};
	int c;

	while ((c = getopt_long(argc, argv, "a:s:r:vh", opts, NULL)) != -1) {
		switch (c) {
		case 'a': {
			struct passwd *pw = getpwnam(optarg);
			char *end;
			unsigned long u;

			if (cfg.n_allow >= MAX_ALLOW) {
				logmsg("too many --allow entries");
				return -1;
			}
			if (pw) {
				cfg.allow[cfg.n_allow++] = pw->pw_uid;
				break;
			}
			errno = 0;
			u = strtoul(optarg, &end, 10);
			if (errno || *end || end == optarg) {
				logmsg("unknown user '%s'", optarg);
				return -1;
			}
			cfg.allow[cfg.n_allow++] = (uid_t)u;
			break;
		}
		case 's':
		case 'r': {
			char *end;
			long v;

			errno = 0;
			v = strtol(optarg, &end, 10);
			if (errno || *end || end == optarg || v < 1 ||
			    v > MAX_NR_CONSOLES) {
				logmsg("invalid VT number '%s' (1-%d)", optarg,
				       MAX_NR_CONSOLES);
				return -1;
			}
			if (c == 's')
				cfg.stage_vt = (int)v;
			else
				cfg.reader_vt = (int)v;
			break;
		}
		case 'v':
			cfg.verbose = true;
			break;
		case 'h':
			usage(stdout);
			exit(0);
		default:
			usage(stderr);
			return -1;
		}
	}
	if (optind != argc) {
		usage(stderr);
		return -1;
	}
	if (cfg.n_allow == 0) {
		logmsg("no users allowed: pass -a USER, e.g. set VTCLIPD_ARGS=\"-a "
		       "yourname\" in /etc/conf.d/vtclipd or /etc/default/vtclipd");
		return -1;
	}
	if (cfg.stage_vt == cfg.reader_vt) {
		logmsg("stage and reader VT must differ");
		return -1;
	}
	return 0;
}

int main(int argc, char **argv)
{
	struct sigaction sa;
	struct pollfd pfd[3 + MAX_CLIENTS];

	if (parse_args(argc, argv) < 0)
		return 2;
	if (geteuid() != 0) {
		logmsg("vtclipd must run as root (TIOCLINUX needs CAP_SYS_ADMIN)");
		return 1;
	}
	/* Clipboard contents live in this process: no core dumps, no ptrace
	 * by non-root. */
	prctl(PR_SET_DUMPABLE, 0, 0, 0, 0);
	umask(S_IRWXG | S_IRWXO);

	memset(&sa, 0, sizeof sa);
	sa.sa_handler = on_signal;
	sigaction(SIGTERM, &sa, NULL);
	sigaction(SIGINT, &sa, NULL);
	signal(SIGPIPE, SIG_IGN);

	for (int i = 0; i < MAX_CLIENTS; i++)
		st.clients[i].fd = -1;

	st.tty0_fd = open("/dev/tty0", O_RDWR | O_NOCTTY | O_CLOEXEC);
	if (st.tty0_fd < 0) {
		logmsg("open /dev/tty0: %s", strerror(errno));
		return 1;
	}
	if (fg_vt() == cfg.stage_vt || fg_vt() == cfg.reader_vt) {
		logmsg("stage/reader VT is in the foreground, pick unused VTs");
		return 1;
	}
	st.stage_fd = setup_vt(cfg.stage_vt, "stage");
	st.reader_fd = setup_vt(cfg.reader_vt, "reader");
	if (st.stage_fd < 0 || st.reader_fd < 0)
		return 1;
	st.active_fd = open("/sys/class/tty/tty0/active", O_RDONLY | O_CLOEXEC);
	if (st.active_fd < 0) {
		logmsg("open /sys/class/tty/tty0/active: %s", strerror(errno));
		return 1;
	}
	st.listen_fd = setup_socket();
	if (st.listen_fd < 0)
		return 1;
	if (drop_privileges() < 0)
		return 1;
	vt_changed();
	logmsg("vtclipd ready (stage vt %d, reader vt %d, %d allowed user(s))",
	       cfg.stage_vt, cfg.reader_vt, cfg.n_allow);

	while (!quit) {
		int n = 0, map[MAX_CLIENTS];

		pfd[n++] = (struct pollfd){ st.listen_fd, POLLIN, 0 };
		pfd[n++] = (struct pollfd){ st.active_fd, POLLPRI | POLLERR, 0 };
		for (int i = 0; i < MAX_CLIENTS; i++) {
			map[i] = -1;
			if (st.clients[i].fd >= 0) {
				map[i] = n;
				pfd[n++] = (struct pollfd){ st.clients[i].fd, POLLIN, 0 };
			}
		}
		if (poll(pfd, (nfds_t)n, -1) < 0) {
			if (errno == EINTR)
				continue;
			logmsg("poll: %s", strerror(errno));
			break;
		}
		if (pfd[1].revents)
			vt_changed();
		for (int i = 0; i < MAX_CLIENTS; i++) {
			if (map[i] < 0 || st.clients[i].fd < 0)
				continue;
			if (pfd[map[i]].revents & (POLLIN | POLLHUP | POLLERR))
				client_readable(&st.clients[i]);
		}
		if (pfd[0].revents & POLLIN)
			accept_client();
	}

	logmsg("vtclipd exiting");
	unlink(VTCLIP_SOCKET_PATH);
	stage_wipe();
	return 0;
}
