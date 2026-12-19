# vtclip design

Goal: one clipboard shared by the Linux text console (gpm / kernel VT
selection) and X11 apps running inside one or more `gamescope` instances
(each gamescope runs its own rootless Xwayland at `/tmp/.X11-unix/XN`).

## Kernel facts this relies on (verified on Linux 7.3)

* gpm copy = `ioctl(TIOCLINUX, TIOCL_SETSEL)` with screen coordinates of the
  *foreground* VT (`vc_cons[fg_console]`). The kernel copies those cells into
  a global selection buffer (UTF-8 when the VT keyboard is in K_UNICODE).
* gpm paste = `ioctl(TIOCLINUX, TIOCL_PASTESEL)`: pushes the global buffer
  into the input queue of the tty the ioctl is issued on (honours bracketed
  paste when the target VT enabled it).
* Both need `CAP_SYS_ADMIN` (since 6.7), so a root helper is unavoidable.
* There is no "set selection to this text" or "read selection" API.
* `/dev/vcsaN` writes do NOT update the kernel's unicode screen copy
  (`vc_uni_lines`), which the selection code prefers once it exists, so
  drawing via vcsa on the user's VT produces stale selections. Text must be
  written as real tty output.
* `/sys/class/tty/tty0/active` gets `sysfs_notify()` on every VT switch, so
  VT switches can be watched with `poll(POLLPRI)`.

## Tricks

* **SET** (text -> kernel selection): draw sanitized text as tty output on a
  dedicated, otherwise unused *stage* VT (default tty63) in black on black
  with the cursor hidden, ask for the cursor position (`ESC[6n`), read
  `/dev/vcsuN` to find the last non-blank cell, `VT_ACTIVATE` the stage,
  `TIOCL_SETSEL` the drawn area, `TIOCL_SELCLEAR`, `VT_ACTIVATE` back, wipe
  the stage. Measured: ~25 ms flip, ~75 ms away. Only done while a text VT is
  in the foreground; otherwise the text is kept pending and applied on the
  next switch to a text VT.
* **GET** (kernel selection -> text): `TIOCL_PASTESEL` into a second unused
  *reader* VT (default tty62) held open in raw mode, read the bytes back on a
  helper thread (the ioctl blocks while the 4 KiB ldisc buffer is full).
  Normalize `\r` -> `\n` and strip the U+200B the kernel stores after wide
  glyphs.
* **Fidelity:** right after a SET the daemon records the resulting kernel
  buffer. A later GET that returns exactly those bytes means the user has not
  selected anything new, so the original unsanitized SET text is returned
  (keeps tabs, trailing spaces and text longer than one screen).

## Processes

* `vtclipd` (root, hardened systemd unit): the only privileged part. No X,
  no parsing beyond a tiny framed protocol (`src/proto.h`). Peer uid checked
  with `SO_PEERCRED` against an allow list.
* `vtclip-x` (user, systemd user unit): X11 + XFixes client. Watches
  `/tmp/.X11-unix` with inotify, connects to every Xwayland owned by the user,
  keeps CLIPBOARD in sync between all of them, caches the last text so it
  survives the owning app exiting, sends it to `vtclipd`, and pulls the
  console selection whenever a graphics VT comes to the foreground.
* `vtclip` (CLI): `vtclip get`, `vtclip set`, `vtclip watch`.

## gamescope quirks

gamescope's `steamcompmgr` is itself a CLIPBOARD client on every Xwayland it
runs: when the owner goes away (or shortly after any ownership change) it
takes CLIPBOARD over and serves a copy of what it last read. That makes it
easy to resurrect stale text. `vtclip-x` therefore:

* tags every transfer with a generation counter and drops results that
  started before the latest clipboard change, re-asserting its own text;
* only adopts text found on a display at connect time when it has nothing
  yet and is not waiting for the console selection;
* treats a value it held within the last 3 s coming back as an echo, not a
  new copy;
* re-claims a display whose owner offers no text, at most 3 times in a row,
  so it can never fight a loop with another clipboard manager.

## Security notes

* Everything written to the console goes through `vtclip_sanitize()`: no C0/C1
  controls, no ESC, no bidi overrides, valid UTF-8 only. Nothing a web page
  puts in the clipboard can become an escape sequence on the console.
* Pasting still injects text into whatever the foreground program is, exactly
  like gpm today. Shells with bracketed paste (fish, zsh, bash >= 5.1) will
  not execute pasted newlines.
* The kernel selection is global: any allowed user can read what any console
  user selected. Only allow the person who sits at the machine.
* Clipboard contents are never logged; `vtclipd` sets `PR_SET_DUMPABLE=0`.

## Portability notes

* **Privileges.** `vtclipd` has to stay uid 0: it reopens `/dev/tty0` to
  read the foreground VT's KD mode (an open fd of tty0 stays bound to the VT
  that was in front when it was opened, and tty0 is often `0600 root`).
  Since `CAP_SYS_ADMIN` is needed anyway, the useful step is dropping every
  other capability (bounding set too, when `CAP_SETPCAP` is available) and
  setting `no_new_privs`. Under systemd that is already true and `capset` is
  filtered, so it is skipped when the set is already minimal.
* **Non-Unicode consoles.** The kernel stores the selection one byte per
  cell when the foreground keyboard is not in `K_UNICODE`. The stage VT is
  forced to `K_UNICODE`, so text we set is always UTF-8; text selected on a
  `K_XLATE` VT is not valid UTF-8 and is read as Latin-1.
* **`/tmp/.X11-unix` may not exist** before the first X server starts on
  systems without systemd-tmpfiles; `vtclip-x` retries the watch every
  second until it appears, and again if it is removed.
* **Compiler flags** are probed (`-fcf-protection` is x86 only), and
  `make check SANITIZE=` builds the tests without ASan for musl.
