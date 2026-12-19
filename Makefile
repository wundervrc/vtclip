PREFIX ?= /usr/local
BINDIR ?= $(PREFIX)/bin
SBINDIR ?= $(PREFIX)/bin
UNITDIR ?= $(PREFIX)/lib/systemd/system
USERUNITDIR ?= $(PREFIX)/lib/systemd/user
DESTDIR ?=

CC ?= cc
PKG_CONFIG ?= pkg-config
CFLAGS ?= -O2 -g
CPPFLAGS += -D_GNU_SOURCE -D_FORTIFY_SOURCE=3
WARN = -Wall -Wextra -Wformat=2 -Wshadow -Wpointer-arith -Wcast-qual \
       -Wstrict-prototypes -Wmissing-prototypes -Wvla -Wnull-dereference
HARDEN = -fstack-protector-strong -fstack-clash-protection -fcf-protection \
         -fPIE -fno-strict-overflow -fno-delete-null-pointer-checks
LDHARDEN = -pie -Wl,-z,relro,-z,now,-z,noexecstack
ALL_CFLAGS = -std=c11 $(WARN) $(HARDEN) $(CFLAGS)
ALL_LDFLAGS = $(LDHARDEN) $(LDFLAGS)

X_CFLAGS := $(shell $(PKG_CONFIG) --cflags x11 xfixes)
X_LIBS := $(shell $(PKG_CONFIG) --libs x11 xfixes)

BINS = vtclipd vtclip vtclip-x

all: $(BINS)

vtclipd: src/vtclipd.c src/text.c src/proto.c src/text.h src/proto.h
	$(CC) $(CPPFLAGS) $(ALL_CFLAGS) -pthread -o $@ src/vtclipd.c src/text.c src/proto.c $(ALL_LDFLAGS)

vtclip: src/vtclip.c src/text.c src/proto.c src/text.h src/proto.h
	$(CC) $(CPPFLAGS) $(ALL_CFLAGS) -o $@ src/vtclip.c src/text.c src/proto.c $(ALL_LDFLAGS)

vtclip-x: src/vtclip-x.c src/proto.c src/proto.h
	$(CC) $(CPPFLAGS) $(ALL_CFLAGS) $(X_CFLAGS) -o $@ src/vtclip-x.c src/proto.c $(ALL_LDFLAGS) $(X_LIBS)

tests/test_text: tests/test_text.c src/text.c src/text.h
	$(CC) $(CPPFLAGS) $(ALL_CFLAGS) -fsanitize=address,undefined -Isrc -o $@ tests/test_text.c src/text.c

check: tests/test_text
	./tests/test_text

install: all
	install -Dm755 vtclipd $(DESTDIR)$(SBINDIR)/vtclipd
	install -Dm755 vtclip $(DESTDIR)$(BINDIR)/vtclip
	install -Dm755 vtclip-x $(DESTDIR)$(BINDIR)/vtclip-x
	sed 's|@SBINDIR@|$(SBINDIR)|g' systemd/vtclipd.service.in > vtclipd.service
	sed 's|@BINDIR@|$(BINDIR)|g' systemd/vtclip-x.service.in > vtclip-x.service
	install -Dm644 vtclipd.service $(DESTDIR)$(UNITDIR)/vtclipd.service
	install -Dm644 vtclip-x.service $(DESTDIR)$(USERUNITDIR)/vtclip-x.service

uninstall:
	rm -f $(DESTDIR)$(SBINDIR)/vtclipd $(DESTDIR)$(BINDIR)/vtclip $(DESTDIR)$(BINDIR)/vtclip-x
	rm -f $(DESTDIR)$(UNITDIR)/vtclipd.service $(DESTDIR)$(USERUNITDIR)/vtclip-x.service

clean:
	rm -f $(BINS) tests/test_text vtclipd.service vtclip-x.service

.PHONY: all check install uninstall clean
