PREFIX ?= /usr/local
BINDIR ?= $(PREFIX)/bin
SBINDIR ?= $(PREFIX)/bin
UNITDIR ?= $(PREFIX)/lib/systemd/system
USERUNITDIR ?= $(PREFIX)/lib/systemd/user
RUNITDIR ?= /etc/sv
DESTDIR ?=

CC ?= cc
PKG_CONFIG ?= pkg-config
CFLAGS ?= -O2 -g
CPPFLAGS += -D_GNU_SOURCE -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=2
WARN = -Wall -Wextra -Wformat=2 -Wshadow -Wpointer-arith -Wcast-qual \
       -Wstrict-prototypes -Wmissing-prototypes -Wvla -Wnull-dereference
# Hardening flags the compiler/target actually supports (e.g. -fcf-protection
# is x86 only, -fstack-clash-protection needs GCC 8 / Clang 11).
cc_flag = $(shell $(CC) -Werror $(1) -c -x c -o /dev/null /dev/null 2>/dev/null && echo $(1))
HARDEN := -fPIE -fno-strict-overflow -fno-delete-null-pointer-checks \
          $(call cc_flag,-fstack-protector-strong) \
          $(call cc_flag,-fstack-clash-protection) \
          $(call cc_flag,-fcf-protection)
LDHARDEN = -pie -Wl,-z,relro,-z,now,-z,noexecstack
# Set SANITIZE= for `make check` on toolchains without ASan (e.g. musl).
SANITIZE ?= -fsanitize=address,undefined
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
	$(CC) $(CPPFLAGS) $(ALL_CFLAGS) $(SANITIZE) -Isrc -o $@ tests/test_text.c src/text.c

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

# Non-systemd init scripts (run as root; not part of `install`).
install-openrc:
	sed 's|@SBINDIR@|$(SBINDIR)|g' contrib/openrc/vtclipd.in > vtclipd.openrc
	install -Dm755 vtclipd.openrc $(DESTDIR)/etc/init.d/vtclipd

install-runit:
	sed 's|@SBINDIR@|$(SBINDIR)|g' contrib/runit/run.in > vtclipd.runit
	install -Dm755 vtclipd.runit $(DESTDIR)$(RUNITDIR)/vtclipd/run

uninstall:
	rm -f $(DESTDIR)$(SBINDIR)/vtclipd $(DESTDIR)$(BINDIR)/vtclip $(DESTDIR)$(BINDIR)/vtclip-x
	rm -f $(DESTDIR)$(UNITDIR)/vtclipd.service $(DESTDIR)$(USERUNITDIR)/vtclip-x.service

clean:
	rm -f $(BINS) tests/test_text vtclipd.service vtclip-x.service vtclipd.openrc vtclipd.runit

.PHONY: all check install install-openrc install-runit uninstall clean
