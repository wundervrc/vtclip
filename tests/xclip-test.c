/* SPDX-License-Identifier: MIT */
/* Minimal X CLIPBOARD helper for manual/integration tests.
 *   xclip-test :N get            print CLIPBOARD (UTF8_STRING) of :N
 *   xclip-test :N own SECONDS    own CLIPBOARD on :N with stdin for SECONDS
 */
#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static long long now_ms(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return (long long)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static int wait_event(Display *d, XEvent *ev, int type, long long deadline)
{
	while (now_ms() < deadline) {
		struct pollfd p = { ConnectionNumber(d), POLLIN, 0 };

		while (XPending(d)) {
			XNextEvent(d, ev);
			if (ev->type == type)
				return 0;
		}
		poll(&p, 1, 50);
	}
	return -1;
}

static int do_get(Display *d, Window w)
{
	Atom clip = XInternAtom(d, "CLIPBOARD", False);
	Atom utf8 = XInternAtom(d, "UTF8_STRING", False);
	Atom prop = XInternAtom(d, "XCLIP_TEST", False);
	Atom type;
	int fmt;
	unsigned long n, after;
	unsigned char *data;
	XEvent ev;

	XSelectInput(d, w, PropertyChangeMask);
	XConvertSelection(d, clip, utf8, prop, w, CurrentTime);
	XFlush(d);
	if (wait_event(d, &ev, SelectionNotify, now_ms() + 3000) < 0) {
		fprintf(stderr, "timeout\n");
		return 1;
	}
	if (ev.xselection.property == None) {
		fprintf(stderr, "no clipboard\n");
		return 1;
	}
	XGetWindowProperty(d, w, prop, 0, 1 << 22, False, AnyPropertyType, &type,
			   &fmt, &n, &after, &data);
	if (type == XInternAtom(d, "INCR", False)) {
		XFree(data);
		XDeleteProperty(d, w, prop);
		XFlush(d);
		for (;;) {
			do {
				if (wait_event(d, &ev, PropertyNotify,
					       now_ms() + 3000) < 0) {
					fprintf(stderr, "INCR timeout\n");
					return 1;
				}
			} while (ev.xproperty.atom != prop ||
				 ev.xproperty.state != PropertyNewValue);
			XGetWindowProperty(d, w, prop, 0, 1 << 22, True,
					   AnyPropertyType, &type, &fmt, &n,
					   &after, &data);
			XFlush(d);
			if (n == 0) {
				XFree(data);
				return 0;
			}
			fwrite(data, 1, n, stdout);
			XFree(data);
		}
	}
	XDeleteProperty(d, w, prop);
	fwrite(data, 1, n, stdout);
	XFree(data);
	return 0;
}

static int do_own(Display *d, Window w, int secs)
{
	Atom clip = XInternAtom(d, "CLIPBOARD", False);
	Atom utf8 = XInternAtom(d, "UTF8_STRING", False);
	Atom targets = XInternAtom(d, "TARGETS", False);
	static char buf[1 << 20];
	size_t len = fread(buf, 1, sizeof buf, stdin);
	long long end = now_ms() + secs * 1000LL;

	XSetSelectionOwner(d, clip, w, CurrentTime);
	XFlush(d);
	while (now_ms() < end) {
		XEvent ev;
		struct pollfd p = { ConnectionNumber(d), POLLIN, 0 };

		if (!XPending(d)) {
			poll(&p, 1, 50);
			continue;
		}
		XNextEvent(d, &ev);
		if (ev.type == SelectionClear)
			return 0;
		if (ev.type == SelectionRequest) {
			XSelectionRequestEvent *r = &ev.xselectionrequest;
			XEvent re = { 0 };

			re.xselection.type = SelectionNotify;
			re.xselection.requestor = r->requestor;
			re.xselection.selection = r->selection;
			re.xselection.target = r->target;
			re.xselection.time = r->time;
			re.xselection.property = r->property;
			if (r->target == targets) {
				Atom t[] = { targets, utf8 };

				XChangeProperty(d, r->requestor, r->property, XA_ATOM, 32,
						PropModeReplace, (unsigned char *)t, 2);
			} else if (r->target == utf8) {
				XChangeProperty(d, r->requestor, r->property, utf8, 8,
						PropModeReplace, (unsigned char *)buf, (int)len);
			} else {
				re.xselection.property = None;
			}
			XSendEvent(d, r->requestor, False, 0, &re);
			XFlush(d);
		}
	}
	return 0;
}

int main(int argc, char **argv)
{
	Display *d;
	Window w;

	if (argc < 3 || !(d = XOpenDisplay(argv[1]))) {
		fprintf(stderr, "usage: xclip-test :N get | own SECONDS\n");
		return 2;
	}
	w = XCreateSimpleWindow(d, DefaultRootWindow(d), 0, 0, 1, 1, 0, 0, 0);
	if (!strcmp(argv[2], "get"))
		return do_get(d, w);
	if (!strcmp(argv[2], "own") && argc > 3)
		return do_own(d, w, atoi(argv[3]));
	return 2;
}
