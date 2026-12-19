/* SPDX-License-Identifier: MIT */
/* vtclip-x: keeps the X11 CLIPBOARD of every Xwayland/Xorg display owned by
 * the current user (e.g. one per gamescope instance) in sync with each other
 * and with the Linux console selection via vtclipd.
 *
 * Runs unprivileged. Single threaded poll() loop. Never logs clipboard
 * contents. */
#include "proto.h"

#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/extensions/Xfixes.h>
#include <dirent.h>
#include <errno.h>
#include <getopt.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define X11_DIR "/tmp/.X11-unix"
#define MAX_DPY 16
#define MAX_INCR_OUT 8
#define CLIP_CAP VTCLIP_MAX_PAYLOAD
#define FETCH_TIMEOUT_MS 3000
#define INCR_OUT_TIMEOUT_MS 5000
#define INCR_CHUNK (64 * 1024)
#define MAX_PENDING_REQ 32

enum atom_id {
	A_CLIPBOARD,
	A_UTF8_STRING,
	A_TARGETS,
	A_TIMESTAMP,
	A_TEXT,
	A_INCR,
	A_TEXT_PLAIN_UTF8,
	A_TEXT_PLAIN,
	A_MULTIPLE,
	A_VTCLIP_DATA,
	A_VTCLIP_TS,
	A_COUNT
};

static char *atom_names[A_COUNT] = {
	"CLIPBOARD",
	"UTF8_STRING",
	"TARGETS",
	"TIMESTAMP",
	"TEXT",
	"INCR",
	"text/plain;charset=utf-8",
	"text/plain",
	"MULTIPLE",
	"VTCLIP_DATA",
	"VTCLIP_TS",
};

struct incr_out {
	bool active;
	Window requestor;
	Atom property;
	Atom type;
	char *data; /* snapshot of the clipboard for this transfer */
	size_t len;
	size_t off;
	long long deadline;
};

struct display {
	bool used;
	bool dead;
	int num; /* N in :N */
	Display *dpy;
	Window win;
	Atom atoms[A_COUNT];
	int xfixes_event;
	size_t max_prop; /* max bytes per XChangeProperty */
	/* ownership */
	bool own;
	Time own_time;
	bool want_own; /* waiting for a timestamp to claim CLIPBOARD */
	/* incoming transfer */
	bool fetching;
	bool fetch_incr;
	bool fetch_tried_string;
	bool fetch_initial; /* started at connect: adopt only if we have nothing */
	int empty_reclaims; /* consecutive re-claims after an empty owner */
	long long reclaim_at; /* 0 = none scheduled */
	unsigned fetch_gen; /* g.gen when the fetch started */
	Time fetch_time;
	char *fetch_buf;
	size_t fetch_len;
	long long fetch_deadline;
	/* outgoing INCR transfers */
	struct incr_out out[MAX_INCR_OUT];
	/* retry connecting */
	int connect_tries;
	long long next_try;
};

static struct {
	bool verbose;
	bool no_daemon;
	const char *only; /* comma separated display numbers, or NULL */
} cfg;

static struct {
	struct display d[MAX_DPY];
	int inotify_fd;
	int x11_wd; /* -1 while X11_DIR is not watched */
	int daemon_fd;
	long long daemon_next_try;
	long long daemon_backoff;
	uint8_t pending_req[MAX_PENDING_REQ]; /* FIFO of request types sent */
	int n_pending;
	char *clip;   /* current clipboard text (UTF-8), NULL if none */
	size_t clip_len;
	int last_mode;
	unsigned gen; /* bumped on every clipboard change */
} g = { .inotify_fd = -1, .daemon_fd = -1, .last_mode = -1 };

static volatile sig_atomic_t quit;

static void logmsg(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void logmsg(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	fputs("vtclip-x: ", stderr);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fputc('\n', stderr);
}

#define dbg(...)                             \
	do {                                 \
		if (cfg.verbose)             \
			logmsg(__VA_ARGS__); \
	} while (0)

static long long now_ms(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return (long long)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static void on_signal(int sig)
{
	(void)sig;
	quit = 1;
}

/* ------------------------------------------------------------ X errors */

static int x_error_handler(Display *dpy, XErrorEvent *e)
{
	(void)dpy;
	/* BadWindow etc. are expected when requestors vanish mid transfer. */
	if (cfg.verbose) {
		char msg[128];

		XGetErrorText(dpy, e->error_code, msg, sizeof msg);
		logmsg("X error: %s (request %d)", msg, e->request_code);
	}
	return 0;
}

static struct display *find_by_dpy(Display *dpy)
{
	for (int i = 0; i < MAX_DPY; i++)
		if (g.d[i].used && g.d[i].dpy == dpy)
			return &g.d[i];
	return NULL;
}

static int x_io_error_handler(Display *dpy)
{
	struct display *d = find_by_dpy(dpy);

	if (d)
		d->dead = true;
	return 0;
}

static void x_io_exit_handler(Display *dpy, void *data)
{
	(void)dpy;
	(void)data;
	/* Returning tells Xlib not to exit(); we clean up in the main loop. */
}

/* ------------------------------------------------------------ helpers */

static bool display_allowed(int num)
{
	const char *p = cfg.only;

	if (!p)
		return true;
	while (*p) {
		char *end;
		long v = strtol(p, &end, 10);

		if (end != p && v == num)
			return true;
		p = *end ? end + 1 : end;
	}
	return false;
}

#define HISTORY 4
#define ECHO_WINDOW_MS 3000

/* Recently replaced clipboard values, to recognise echoes. */
static struct {
	uint64_t hash;
	size_t len;
	long long until;
} hist[HISTORY];

static uint64_t fnv1a(const char *p, size_t n)
{
	uint64_t h = 0xcbf29ce484222325ULL;

	for (size_t i = 0; i < n; i++) {
		h ^= (unsigned char)p[i];
		h *= 0x100000001b3ULL;
	}
	return h;
}

/* gamescope's steamcompmgr takes CLIPBOARD over after other owners, serving
 * a copy of what it read from them. If it read an older value of ours, that
 * echo would roll the clipboard back. A value we held moments ago coming
 * back is treated as such an echo. */
static bool is_echo(const char *text, size_t len)
{
	uint64_t h = fnv1a(text, len);
	long long now = now_ms();

	for (int i = 0; i < HISTORY; i++)
		if (hist[i].until > now && hist[i].len == len && hist[i].hash == h)
			return true;
	return false;
}

static void set_clip(const char *text, size_t len)
{
	char *c = malloc(len + 1);

	if (!c)
		return;
	if (g.clip) {
		memmove(&hist[1], &hist[0], sizeof hist[0] * (HISTORY - 1));
		hist[0].hash = fnv1a(g.clip, g.clip_len);
		hist[0].len = g.clip_len;
		hist[0].until = now_ms() + ECHO_WINDOW_MS;
	}
	memcpy(c, text, len);
	c[len] = '\0';
	free(g.clip);
	g.clip = c;
	g.clip_len = len;
}

static bool clip_equals(const char *text, size_t len)
{
	return g.clip && g.clip_len == len && memcmp(g.clip, text, len) == 0;
}

/* ------------------------------------------------------------ daemon link */

static void daemon_close(void)
{
	if (g.daemon_fd >= 0)
		close(g.daemon_fd);
	g.daemon_fd = -1;
	g.n_pending = 0;
	if (g.daemon_backoff < 1000)
		g.daemon_backoff = 1000;
	g.daemon_next_try = now_ms() + g.daemon_backoff;
	if (g.daemon_backoff < 30000)
		g.daemon_backoff *= 2;
}

static void daemon_send(uint8_t type, const void *p, size_t n)
{
	if (g.daemon_fd < 0)
		return;
	if (g.n_pending >= MAX_PENDING_REQ) {
		logmsg("daemon not answering, reconnecting");
		daemon_close();
		return;
	}
	if (vtclip_write_frame(g.daemon_fd, type, p, n) < 0) {
		logmsg("lost vtclipd: %s", strerror(errno));
		daemon_close();
		return;
	}
	g.pending_req[g.n_pending++] = type;
}

static void daemon_try_connect(void)
{
	struct timeval tv = { 5, 0 };

	if (cfg.no_daemon || g.daemon_fd >= 0 || now_ms() < g.daemon_next_try)
		return;
	g.daemon_fd = vtclip_connect();
	if (g.daemon_fd < 0) {
		dbg("vtclipd not reachable: %s", strerror(errno));
		daemon_close();
		return;
	}
	/* Frames are read blocking once poll() says data is there; bound it. */
	setsockopt(g.daemon_fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
	setsockopt(g.daemon_fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
	g.daemon_backoff = 1000;
	g.last_mode = -1;
	logmsg("connected to vtclipd");
	daemon_send(VTCLIP_REQ_WATCH, NULL, 0);
	/* Nothing copied in X yet: start from the console selection. */
	if (!g.clip)
		daemon_send(VTCLIP_REQ_GET, NULL, 0);
}

static bool get_pending(void)
{
	for (int i = 0; i < g.n_pending; i++)
		if (g.pending_req[i] == VTCLIP_REQ_GET)
			return true;
	return false;
}

/* ------------------------------------------------------------ ownership */

static void request_timestamp(struct display *d)
{
	/* Zero-length append generates a PropertyNotify carrying a server
	 * timestamp, the ICCCM-approved way to avoid CurrentTime. */
	XChangeProperty(d->dpy, d->win, d->atoms[A_VTCLIP_TS], XA_STRING, 8,
			PropModeAppend, NULL, 0);
	XFlush(d->dpy);
}

static void claim(struct display *d)
{
	if (!d->used || d->dead || !g.clip)
		return;
	d->want_own = true;
	request_timestamp(d);
}

static void claim_all_except(struct display *except)
{
	for (int i = 0; i < MAX_DPY; i++)
		if (g.d[i].used && g.d[i].dpy && &g.d[i] != except)
			claim(&g.d[i]);
}

static void finish_claim(struct display *d, Time t)
{
	d->want_own = false;
	if (!g.clip)
		return;
	XSetSelectionOwner(d->dpy, d->atoms[A_CLIPBOARD], d->win, t);
	if (XGetSelectionOwner(d->dpy, d->atoms[A_CLIPBOARD]) == d->win) {
		d->own = true;
		d->own_time = t;
		dbg(":%d now owns CLIPBOARD (%zu bytes)", d->num, g.clip_len);
	} else {
		d->own = false;
	}
	XFlush(d->dpy);
}

/* New clipboard text arrived from `src` (NULL = from the console). */
static void new_clip(const char *text, size_t len, struct display *src)
{
	char *t = NULL;

	/* NUL is never text, and C string based clients (steamcompmgr among
	 * them) truncate at it and then re-offer the stub as a new copy. */
	if (memchr(text, '\0', len)) {
		size_t k = 0;

		t = malloc(len);
		if (!t)
			return;
		for (size_t i = 0; i < len; i++)
			if (text[i])
				t[k++] = text[i];
		text = t;
		len = k;
	}
	if (len == 0 || clip_equals(text, len)) {
		free(t);
		return;
	}
	set_clip(text, len);
	free(t);
	g.gen++;
	for (int i = 0; i < MAX_DPY; i++)
		g.d[i].empty_reclaims = 0;
	dbg("clipboard updated from %s%d (%zu bytes)", src ? ":" : "vt",
	    src ? src->num : 0, len);
	if (src)
		daemon_send(VTCLIP_REQ_SET, g.clip, g.clip_len);
	claim_all_except(src);
}

/* ------------------------------------------------------------ fetching */

static void fetch_reset(struct display *d)
{
	free(d->fetch_buf);
	d->fetch_buf = NULL;
	d->fetch_len = 0;
	d->fetching = false;
	d->fetch_incr = false;
	d->fetch_tried_string = false;
}

static void fetch_start(struct display *d, Time t, bool initial)
{
	fetch_reset(d);
	d->fetching = true;
	d->fetch_initial = initial;
	d->fetch_gen = g.gen;
	d->fetch_time = t;
	d->fetch_deadline = now_ms() + FETCH_TIMEOUT_MS;
	XConvertSelection(d->dpy, d->atoms[A_CLIPBOARD], d->atoms[A_UTF8_STRING],
			  d->atoms[A_VTCLIP_DATA], d->win, t);
	XFlush(d->dpy);
}

static bool fetch_append(struct display *d, const unsigned char *p, size_t n)
{
	char *nb;

	if (d->fetch_len + n > CLIP_CAP) {
		logmsg(":%d clipboard larger than %u bytes, ignoring", d->num, CLIP_CAP);
		fetch_reset(d);
		return false;
	}
	nb = realloc(d->fetch_buf, d->fetch_len + n + 1);
	if (!nb) {
		fetch_reset(d);
		return false;
	}
	d->fetch_buf = nb;
	memcpy(d->fetch_buf + d->fetch_len, p, n);
	d->fetch_len += n;
	return true;
}

static char *latin1_to_utf8(const char *in, size_t len, size_t *out_len)
{
	char *o = malloc(len * 2 + 1);
	size_t k = 0;

	if (!o)
		return NULL;
	for (size_t i = 0; i < len; i++) {
		unsigned char c = (unsigned char)in[i];

		if (c < 0x80) {
			o[k++] = (char)c;
		} else {
			o[k++] = (char)(0xc0 | (c >> 6));
			o[k++] = (char)(0x80 | (c & 0x3f));
		}
	}
	o[k] = '\0';
	*out_len = k;
	return o;
}

static void fetch_apply(struct display *d, const char *text, size_t len)
{
	/* The clipboard changed while this transfer was in flight: the result
	 * is older than what we have, so drop it and re-assert ours. Without
	 * this, gamescope's clipboard cache (steamcompmgr re-grabs CLIPBOARD
	 * when its owner exits) can race and resurrect stale text. */
	if (d->fetch_gen != g.gen || (d->fetch_initial && (g.clip || get_pending())) ||
	    (!clip_equals(text, len) && is_echo(text, len))) {
		dbg(":%d dropping stale clipboard transfer", d->num);
		if (!clip_equals(text, len))
			claim(d);
		return;
	}
	d->empty_reclaims = 0;
	new_clip(text, len, d);
}

static void fetch_done(struct display *d, Atom type)
{
	if (type == XA_STRING) {
		size_t n;
		char *u = latin1_to_utf8(d->fetch_buf ? d->fetch_buf : "",
					 d->fetch_len, &n);

		if (u)
			fetch_apply(d, u, n);
		free(u);
	} else if (d->fetch_buf) {
		fetch_apply(d, d->fetch_buf, d->fetch_len);
	}
	fetch_reset(d);
}

/* Reads (and deletes) the whole property in chunks. Returns false on
 * failure. *type receives the property type. */
static bool read_property(struct display *d, Atom *type)
{
	long off = 0;

	for (;;) {
		Atom actual;
		int format;
		unsigned long nitems, after;
		unsigned char *data = NULL;

		if (XGetWindowProperty(d->dpy, d->win, d->atoms[A_VTCLIP_DATA], off,
				       65536, False, AnyPropertyType, &actual,
				       &format, &nitems, &after, &data) != Success)
			return false;
		*type = actual;
		if (actual == d->atoms[A_INCR]) {
			XFree(data);
			return true;
		}
		if (format != 8) {
			XFree(data);
			XDeleteProperty(d->dpy, d->win, d->atoms[A_VTCLIP_DATA]);
			return false;
		}
		if (nitems && !fetch_append(d, data, nitems)) {
			XFree(data);
			XDeleteProperty(d->dpy, d->win, d->atoms[A_VTCLIP_DATA]);
			return false;
		}
		XFree(data);
		off += (long)(nitems / 4);
		if (after == 0)
			break;
	}
	XDeleteProperty(d->dpy, d->win, d->atoms[A_VTCLIP_DATA]);
	return true;
}

static void on_selection_notify(struct display *d, XSelectionEvent *e)
{
	Atom type = None;

	if (!d->fetching || e->selection != d->atoms[A_CLIPBOARD])
		return;
	if (e->property == None) {
		if (!d->fetch_tried_string) {
			d->fetch_tried_string = true;
			XConvertSelection(d->dpy, d->atoms[A_CLIPBOARD], XA_STRING,
					  d->atoms[A_VTCLIP_DATA], d->win,
					  d->fetch_time);
			XFlush(d->dpy);
			return;
		}
		dbg(":%d owner offers no text", d->num);
		fetch_reset(d);
		/* Typically steamcompmgr grabbing CLIPBOARD before it has
		 * data. Put ours back, but never fight it in a loop. */
		if (g.clip && d->empty_reclaims < 3) {
			d->empty_reclaims++;
			d->reclaim_at = now_ms() + 300;
		}
		return;
	}
	if (!read_property(d, &type)) {
		fetch_reset(d);
		return;
	}
	if (type == d->atoms[A_INCR]) {
		/* Deleting the INCR property (done in read_property for the
		 * non-INCR path) starts the transfer. */
		XDeleteProperty(d->dpy, d->win, d->atoms[A_VTCLIP_DATA]);
		XFlush(d->dpy);
		d->fetch_incr = true;
		d->fetch_deadline = now_ms() + FETCH_TIMEOUT_MS;
		return;
	}
	fetch_done(d, type);
}

static void on_incr_chunk(struct display *d)
{
	Atom actual;
	int format;
	unsigned long nitems, after;
	unsigned char *data = NULL;

	if (XGetWindowProperty(d->dpy, d->win, d->atoms[A_VTCLIP_DATA], 0,
			       (long)(CLIP_CAP / 4 + 1), True, AnyPropertyType,
			       &actual, &format, &nitems, &after,
			       &data) != Success) {
		fetch_reset(d);
		return;
	}
	XFlush(d->dpy);
	d->fetch_deadline = now_ms() + FETCH_TIMEOUT_MS;
	if (format != 8 && nitems) {
		XFree(data);
		fetch_reset(d);
		return;
	}
	if (nitems == 0) {
		XFree(data);
		fetch_done(d, actual);
		return;
	}
	if (!fetch_append(d, data, nitems)) {
		XFree(data);
		return;
	}
	XFree(data);
}

/* ------------------------------------------------------------ serving */

static void send_notify(struct display *d, XSelectionRequestEvent *r, Atom prop)
{
	XEvent ev;

	memset(&ev, 0, sizeof ev);
	ev.xselection.type = SelectionNotify;
	ev.xselection.display = d->dpy;
	ev.xselection.requestor = r->requestor;
	ev.xselection.selection = r->selection;
	ev.xselection.target = r->target;
	ev.xselection.property = prop;
	ev.xselection.time = r->time;
	XSendEvent(d->dpy, r->requestor, False, NoEventMask, &ev);
}

static char *utf8_to_latin1(const char *in, size_t len, size_t *out_len)
{
	const unsigned char *s = (const unsigned char *)in;
	char *o = malloc(len + 1);
	size_t i = 0, k = 0;

	if (!o)
		return NULL;
	while (i < len) {
		unsigned char c = s[i];

		if (c < 0x80) {
			o[k++] = (char)c;
			i++;
		} else if ((c & 0xe0) == 0xc0 && i + 1 < len && c <= 0xc3) {
			o[k++] = (char)(((c & 0x03) << 6) | (s[i + 1] & 0x3f));
			i += 2;
		} else {
			o[k++] = '?';
			i++;
			while (i < len && (s[i] & 0xc0) == 0x80)
				i++;
		}
	}
	o[k] = '\0';
	*out_len = k;
	return o;
}

static void serve_data(struct display *d, XSelectionRequestEvent *r, Atom prop,
		       Atom type, const char *data, size_t len)
{
	struct incr_out *o = NULL;

	if (len <= d->max_prop) {
		XChangeProperty(d->dpy, r->requestor, prop, type, 8, PropModeReplace,
				(const unsigned char *)data, (int)len);
		send_notify(d, r, prop);
		return;
	}
	for (int i = 0; i < MAX_INCR_OUT; i++) {
		if (!d->out[i].active) {
			o = &d->out[i];
			break;
		}
	}
	if (!o) {
		send_notify(d, r, None);
		return;
	}
	o->data = malloc(len);
	if (!o->data) {
		send_notify(d, r, None);
		return;
	}
	memcpy(o->data, data, len);
	o->len = len;
	o->off = 0;
	o->requestor = r->requestor;
	o->property = prop;
	o->type = type;
	o->deadline = now_ms() + INCR_OUT_TIMEOUT_MS;
	o->active = true;
	{
		long size = (long)len;

		XSelectInput(d->dpy, r->requestor, PropertyChangeMask);
		XChangeProperty(d->dpy, r->requestor, prop, d->atoms[A_INCR], 32,
				PropModeReplace, (unsigned char *)&size, 1);
	}
	send_notify(d, r, prop);
	dbg(":%d INCR transfer of %zu bytes started", d->num, len);
}

static void incr_out_end(struct display *d, struct incr_out *o)
{
	free(o->data);
	memset(o, 0, sizeof *o);
	(void)d;
}

static void on_requestor_property(struct display *d, XPropertyEvent *e)
{
	if (e->state != PropertyDelete)
		return;
	for (int i = 0; i < MAX_INCR_OUT; i++) {
		struct incr_out *o = &d->out[i];
		size_t n;

		if (!o->active || o->requestor != e->window || o->property != e->atom)
			continue;
		n = o->len - o->off;
		if (n > INCR_CHUNK)
			n = INCR_CHUNK;
		XChangeProperty(d->dpy, o->requestor, o->property, o->type, 8,
				PropModeReplace, (unsigned char *)o->data + o->off,
				(int)n);
		o->deadline = now_ms() + INCR_OUT_TIMEOUT_MS;
		if (n == 0) {
			XSelectInput(d->dpy, o->requestor, NoEventMask);
			incr_out_end(d, o);
		} else {
			o->off += n;
		}
		XFlush(d->dpy);
		return;
	}
}

static void on_selection_request(struct display *d, XSelectionRequestEvent *r)
{
	Atom prop = r->property != None ? r->property : r->target;
	Atom *a = d->atoms;

	if (r->selection != a[A_CLIPBOARD] || !d->own || !g.clip ||
	    (r->time != CurrentTime && r->time < d->own_time)) {
		send_notify(d, r, None);
		return;
	}
	if (r->target == a[A_TARGETS]) {
		Atom targets[] = { a[A_TARGETS],     a[A_TIMESTAMP],
				   a[A_UTF8_STRING], XA_STRING,
				   a[A_TEXT],        a[A_TEXT_PLAIN_UTF8],
				   a[A_TEXT_PLAIN] };

		XChangeProperty(d->dpy, r->requestor, prop, XA_ATOM, 32,
				PropModeReplace, (unsigned char *)targets,
				(int)(sizeof targets / sizeof targets[0]));
		send_notify(d, r, prop);
	} else if (r->target == a[A_TIMESTAMP]) {
		long t = (long)d->own_time;

		XChangeProperty(d->dpy, r->requestor, prop, XA_INTEGER, 32,
				PropModeReplace, (unsigned char *)&t, 1);
		send_notify(d, r, prop);
	} else if (r->target == a[A_UTF8_STRING] || r->target == a[A_TEXT] ||
		   r->target == a[A_TEXT_PLAIN_UTF8]) {
		serve_data(d, r, prop, a[A_UTF8_STRING], g.clip, g.clip_len);
	} else if (r->target == XA_STRING || r->target == a[A_TEXT_PLAIN]) {
		size_t n;
		char *l = utf8_to_latin1(g.clip, g.clip_len, &n);

		if (l)
			serve_data(d, r, prop, XA_STRING, l, n);
		else
			send_notify(d, r, None);
		free(l);
	} else {
		send_notify(d, r, None);
	}
	XFlush(d->dpy);
}

/* ------------------------------------------------------------ displays */

static void display_drop(struct display *d)
{
	dbg("display :%d gone", d->num);
	for (int i = 0; i < MAX_INCR_OUT; i++)
		if (d->out[i].active)
			incr_out_end(d, &d->out[i]);
	fetch_reset(d);
	if (d->dpy && !d->dead)
		XCloseDisplay(d->dpy);
	/* A dead Display is leaked on purpose: Xlib state after an IO error
	 * is unreliable and XCloseDisplay may touch the dead socket. */
	memset(d, 0, sizeof *d);
}

static int display_connect(struct display *d)
{
	char name[16];
	int ev_base, err_base;
	long max;

	snprintf(name, sizeof name, ":%d", d->num);
	d->dpy = XOpenDisplay(name);
	if (!d->dpy)
		return -1;
	XSetIOErrorExitHandler(d->dpy, x_io_exit_handler, NULL);
	if (!XFixesQueryExtension(d->dpy, &ev_base, &err_base)) {
		logmsg(":%d has no XFixes, skipping", d->num);
		XCloseDisplay(d->dpy);
		d->dpy = NULL;
		d->connect_tries = 1000; /* do not retry */
		return -1;
	}
	d->xfixes_event = ev_base;
	XInternAtoms(d->dpy, atom_names, A_COUNT, False, d->atoms);
	d->win = XCreateSimpleWindow(d->dpy, DefaultRootWindow(d->dpy), -10, -10,
				     1, 1, 0, 0, 0);
	XSelectInput(d->dpy, d->win, PropertyChangeMask);
	XStoreName(d->dpy, d->win, "vtclip-x");
	XFixesSelectSelectionInput(d->dpy, d->win, d->atoms[A_CLIPBOARD],
				   XFixesSetSelectionOwnerNotifyMask |
					   XFixesSelectionWindowDestroyNotifyMask |
					   XFixesSelectionClientCloseNotifyMask);
	max = XExtendedMaxRequestSize(d->dpy);
	if (max == 0)
		max = XMaxRequestSize(d->dpy);
	/* Request size is in 4 byte units; keep headroom for the header. */
	d->max_prop = (size_t)max * 4 > 4096 ? (size_t)max * 4 - 1024 : 3072;
	if (d->max_prop > 256 * 1024)
		d->max_prop = 256 * 1024;
	XFlush(d->dpy);
	logmsg("watching display :%d", d->num);

	/* Adopt an existing clipboard, or offer ours to the new display. */
	{
		Window owner = XGetSelectionOwner(d->dpy, d->atoms[A_CLIPBOARD]);

		if (owner != None && owner != d->win)
			fetch_start(d, CurrentTime, true);
		else if (g.clip)
			claim(d);
	}
	return 0;
}

static struct display *display_find(int num)
{
	for (int i = 0; i < MAX_DPY; i++)
		if (g.d[i].used && g.d[i].num == num)
			return &g.d[i];
	return NULL;
}

/* Registers display :num for connection attempts. */
static void display_add(int num)
{
	struct display *d = display_find(num);

	if (d || !display_allowed(num))
		return;
	for (int i = 0; i < MAX_DPY; i++) {
		if (!g.d[i].used) {
			d = &g.d[i];
			break;
		}
	}
	if (!d) {
		logmsg("too many displays, ignoring :%d", num);
		return;
	}
	memset(d, 0, sizeof *d);
	d->used = true;
	d->num = num;
	d->next_try = now_ms();
}

/* Returns the display number for a /tmp/.X11-unix entry we may use. */
static int parse_socket(const char *name)
{
	char path[64], *end;
	struct stat sb;
	long n;

	if (name[0] != 'X' || !name[1])
		return -1;
	n = strtol(name + 1, &end, 10);
	if (*end || n < 0 || n > 9999)
		return -1;
	snprintf(path, sizeof path, X11_DIR "/%s", name);
	if (lstat(path, &sb) < 0 || !S_ISSOCK(sb.st_mode) || sb.st_uid != getuid())
		return -1;
	return (int)n;
}

static void scan_displays(void)
{
	DIR *dir = opendir(X11_DIR);
	struct dirent *e;

	if (!dir)
		return;
	while ((e = readdir(dir))) {
		int n = parse_socket(e->d_name);

		if (n >= 0)
			display_add(n);
	}
	closedir(dir);
}

/* Starts watching X11_DIR and adds the displays already in it. On systems
 * without systemd-tmpfiles the directory may only appear when the first X
 * server starts, so this is retried from the main loop. */
static bool watch_x11_dir(void)
{
	if (g.inotify_fd >= 0) {
		g.x11_wd = inotify_add_watch(g.inotify_fd, X11_DIR,
					     IN_CREATE | IN_DELETE | IN_MOVED_TO |
						     IN_MOVED_FROM | IN_ONLYDIR);
		if (g.x11_wd < 0)
			return false;
	} else if (access(X11_DIR, F_OK) < 0) {
		return false;
	} else {
		g.x11_wd = 0; /* no inotify: scan once */
	}
	scan_displays();
	return true;
}

static void handle_inotify(void)
{
	char buf[4096] __attribute__((aligned(__alignof__(struct inotify_event))));
	ssize_t len = read(g.inotify_fd, buf, sizeof buf);

	for (char *p = buf; len > 0 && p < buf + len;) {
		struct inotify_event *ev = (struct inotify_event *)p;

		if (ev->mask & IN_IGNORED) {
			/* The directory went away; watch_x11_dir() retries. */
			g.x11_wd = -1;
		} else if (ev->len) {
			if (ev->mask & (IN_CREATE | IN_MOVED_TO)) {
				int n = parse_socket(ev->name);

				if (n >= 0)
					display_add(n);
			} else if (ev->mask & (IN_DELETE | IN_MOVED_FROM)) {
				int n;
				char *end;

				if (ev->name[0] == 'X') {
					n = (int)strtol(ev->name + 1, &end, 10);
					if (!*end) {
						struct display *d = display_find(n);

						if (d)
							display_drop(d);
					}
				}
			}
		}
		p += sizeof *ev + ev->len;
	}
}

static void handle_x_event(struct display *d, XEvent *ev)
{
	if (ev->type == d->xfixes_event + XFixesSelectionNotify) {
		XFixesSelectionNotifyEvent *s = (XFixesSelectionNotifyEvent *)ev;

		if (s->selection != d->atoms[A_CLIPBOARD])
			return;
		if (s->owner == d->win)
			return;
		d->own = false;
		if (s->owner != None) {
			fetch_start(d, s->selection_timestamp, false);
		} else if (g.clip) {
			/* Owner went away (app closed): keep the text alive. */
			claim(d);
		}
		return;
	}
	switch (ev->type) {
	case SelectionNotify:
		on_selection_notify(d, &ev->xselection);
		break;
	case SelectionRequest:
		on_selection_request(d, &ev->xselectionrequest);
		break;
	case SelectionClear:
		if (ev->xselectionclear.selection == d->atoms[A_CLIPBOARD])
			d->own = false;
		break;
	case PropertyNotify:
		if (ev->xproperty.window == d->win) {
			if (ev->xproperty.atom == d->atoms[A_VTCLIP_TS] && d->want_own)
				finish_claim(d, ev->xproperty.time);
			else if (ev->xproperty.atom == d->atoms[A_VTCLIP_DATA] &&
				 ev->xproperty.state == PropertyNewValue &&
				 d->fetching && d->fetch_incr)
				on_incr_chunk(d);
		} else {
			on_requestor_property(d, &ev->xproperty);
		}
		break;
	default:
		break;
	}
}

static void process_display(struct display *d)
{
	while (!d->dead && XPending(d->dpy)) {
		XEvent ev;

		XNextEvent(d->dpy, &ev);
		if (d->dead)
			break;
		handle_x_event(d, &ev);
	}
}

static void display_timers(struct display *d, long long now)
{
	if (!d->dpy) {
		if (now < d->next_try)
			return;
		if (display_connect(d) == 0)
			return;
		/* Xwayland may create the socket before it accepts clients. */
		if (++d->connect_tries >= 10) {
			dbg("giving up on :%d", d->num);
			memset(d, 0, sizeof *d);
			return;
		}
		d->next_try = now + 500;
		return;
	}
	if (d->reclaim_at && now >= d->reclaim_at) {
		d->reclaim_at = 0;
		if (!d->own && !d->fetching)
			claim(d);
	}
	if (d->fetching && now > d->fetch_deadline) {
		dbg(":%d clipboard transfer timed out", d->num);
		fetch_reset(d);
	}
	for (int i = 0; i < MAX_INCR_OUT; i++)
		if (d->out[i].active && now > d->out[i].deadline)
			incr_out_end(d, &d->out[i]);
}

/* ------------------------------------------------------------ daemon rx */

static void handle_daemon(void)
{
	uint8_t type;
	char *buf;
	size_t len;

	if (vtclip_read_frame(g.daemon_fd, &type, &buf, &len) < 0) {
		logmsg("lost vtclipd: %s", strerror(errno));
		daemon_close();
		return;
	}
	if (type == VTCLIP_EVT_VT) {
		if (len == sizeof(struct vtclip_evt_vt)) {
			const unsigned char *b = (const unsigned char *)buf;
			uint32_t mode = b[4] | b[5] << 8 | b[6] << 16 |
					(uint32_t)b[7] << 24;

			/* Entering a graphical VT: pull what the user may
			 * have selected with gpm on the console. */
			if (mode == VTCLIP_MODE_GRAPHICS &&
			    g.last_mode != VTCLIP_MODE_GRAPHICS)
				daemon_send(VTCLIP_REQ_GET, NULL, 0);
			g.last_mode = (int)mode;
		}
		free(buf);
		return;
	}
	if (type == VTCLIP_EVT_SEL) {
		/* Someone (e.g. `vtclip set`) changed the selection. */
		free(buf);
		daemon_send(VTCLIP_REQ_GET, NULL, 0);
		return;
	}
	if (g.n_pending == 0) {
		free(buf);
		return;
	}
	{
		uint8_t req = g.pending_req[0];

		memmove(g.pending_req, g.pending_req + 1, (size_t)--g.n_pending);
		dbg("reply '%c' to '%c' (%zu bytes)", type, req, len);
		if (type == VTCLIP_REP_ERR)
			logmsg("vtclipd: %.*s", (int)len, buf);
		else if (req == VTCLIP_REQ_GET && type == VTCLIP_REP_OK)
			new_clip(buf, len, NULL);
	}
	free(buf);
}

/* ------------------------------------------------------------ main */

static void usage(FILE *f)
{
	fprintf(f,
		"usage: vtclip-x [options]\n"
		"  -d, --displays LIST  only these display numbers, e.g. 0,1\n"
		"  -n, --no-daemon      only sync X displays, no console\n"
		"  -v, --verbose        debug logging (never logs clipboard contents)\n"
		"  -h, --help\n");
}

int main(int argc, char **argv)
{
	static const struct option opts[] = {
		{ "displays", required_argument, NULL, 'd' },
		{ "no-daemon", no_argument, NULL, 'n' },
		{ "verbose", no_argument, NULL, 'v' },
		{ "help", no_argument, NULL, 'h' },
		{ NULL, 0, NULL, 0 },
	};
	struct sigaction sa;
	int c;

	while ((c = getopt_long(argc, argv, "d:nvh", opts, NULL)) != -1) {
		switch (c) {
		case 'd':
			cfg.only = optarg;
			break;
		case 'n':
			cfg.no_daemon = true;
			break;
		case 'v':
			cfg.verbose = true;
			break;
		case 'h':
			usage(stdout);
			return 0;
		default:
			usage(stderr);
			return 2;
		}
	}
	if (optind != argc) {
		usage(stderr);
		return 2;
	}
	if (geteuid() == 0)
		logmsg("warning: running as root is not needed nor recommended");

	memset(&sa, 0, sizeof sa);
	sa.sa_handler = on_signal;
	sigaction(SIGTERM, &sa, NULL);
	sigaction(SIGINT, &sa, NULL);
	signal(SIGPIPE, SIG_IGN);
	XSetErrorHandler(x_error_handler);
	XSetIOErrorHandler(x_io_error_handler);

	g.x11_wd = -1;
	g.inotify_fd = inotify_init1(IN_CLOEXEC | IN_NONBLOCK);
	if (g.inotify_fd < 0)
		logmsg("warning: inotify: %s", strerror(errno));
	if (!watch_x11_dir())
		dbg("%s does not exist yet, waiting for it", X11_DIR);
	daemon_try_connect();

	while (!quit) {
		struct pollfd pfd[2 + MAX_DPY];
		struct display *map[MAX_DPY];
		int n = 0, nd = 0, timeout = 1000;
		long long now = now_ms();

		for (int i = 0; i < MAX_DPY; i++) {
			struct display *d = &g.d[i];

			if (!d->used)
				continue;
			if (d->dead) {
				display_drop(d);
				continue;
			}
			display_timers(d, now);
			if (d->used && (!d->dpy || d->reclaim_at))
				timeout = 100;
			if (d->used && d->dpy)
				process_display(d); /* drain Xlib's queue */
		}
		daemon_try_connect();
		if (g.x11_wd < 0)
			watch_x11_dir(); /* poll timeout is <= 1 s */
		if (g.inotify_fd >= 0)
			pfd[n++] = (struct pollfd){ g.inotify_fd, POLLIN, 0 };
		int daemon_idx = -1;

		if (g.daemon_fd >= 0) {
			daemon_idx = n;
			pfd[n++] = (struct pollfd){ g.daemon_fd, POLLIN, 0 };
		}
		for (int i = 0; i < MAX_DPY; i++) {
			struct display *d = &g.d[i];

			if (d->used && d->dpy && !d->dead) {
				map[nd++] = d;
				pfd[n++] = (struct pollfd){ ConnectionNumber(d->dpy),
							    POLLIN, 0 };
			}
		}
		if (poll(pfd, (nfds_t)n, timeout) < 0) {
			if (errno == EINTR)
				continue;
			logmsg("poll: %s", strerror(errno));
			break;
		}
		if (g.inotify_fd >= 0 && pfd[0].revents)
			handle_inotify();
		if (daemon_idx >= 0 && pfd[daemon_idx].revents && g.daemon_fd >= 0)
			handle_daemon();
		for (int i = 0; i < nd; i++) {
			struct pollfd *p = &pfd[n - nd + i];

			if (!map[i]->used || !map[i]->dpy || map[i]->dead)
				continue;
			if (p->revents & (POLLHUP | POLLERR)) {
				map[i]->dead = true;
				continue;
			}
			if (p->revents & POLLIN)
				process_display(map[i]);
		}
	}
	for (int i = 0; i < MAX_DPY; i++)
		if (g.d[i].used)
			display_drop(&g.d[i]);
	return 0;
}
