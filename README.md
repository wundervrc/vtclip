# vtclip

One clipboard for the Linux text console and X11 apps running in
[gamescope](https://github.com/ValveSoftware/gamescope).

If you live on bare TTYs with `gpm` and only start the occasional GUI app
(a browser, Discord) inside its own `gamescope`, copying between the two
normally does not work: gpm's selection lives in the kernel, the app's
clipboard lives in that gamescope's private Xwayland. vtclip bridges them:

* select text with gpm on a TTY, switch to the gamescope VT, press Ctrl+V
* press Ctrl+C in the app, switch to a TTY, right click (gpm paste)
* copy in one gamescope app, paste in another gamescope app

No X server, Wayland compositor or VM besides the gamescope instances you
already run. Three small C programs, only libX11 and libXfixes.

## How it works

The kernel has no API to set or read the console selection directly, so
`vtclipd` (root) uses the two ioctls gpm uses:

* **text to console:** draw the text invisibly on an unused VT (tty63), flip
  to it for about 70 ms, select it with `TIOCL_SETSEL`, flip back. You may
  notice a short flicker after copying in a GUI app; it happens only while a
  text VT is in the foreground, otherwise it waits until you switch back.
* **console to text:** paste the selection into another unused VT (tty62)
  with `TIOCL_PASTESEL` and read it back.

`vtclip-x` (your user) connects to every Xwayland owned by you
(`/tmp/.X11-unix/XN`, found via inotify), keeps CLIPBOARD in sync between
them and with `vtclipd`, and keeps the text alive after the app that copied
it exits. Details and kernel notes: [docs/DESIGN.md](docs/DESIGN.md).

## Requirements

* Linux with virtual consoles (`CONFIG_VT`), kernel 4.19 or newer
* any console selection tool (gpm, consolation) or none at all (just
  `vtclip get`/`vtclip set`)
* X11 apps under gamescope, or any other X server running as your user
* tty62 and tty63 unused (change with `-r`/`-s`)

Build dependencies:

| Distro          | Packages                                         |
| --------------- | ------------------------------------------------ |
| Arch            | `base-devel libx11 libxfixes`                    |
| Debian / Ubuntu | `build-essential pkg-config libx11-dev libxfixes-dev` |
| Fedora          | `gcc make pkgconf libX11-devel libXfixes-devel`  |
| Alpine          | `build-base pkgconf libx11-dev libxfixes-dev linux-headers` |
| Void            | `base-devel pkg-config libX11-devel libXfixes-devel` |

## Install

```sh
make
make check                   # sanitizer unit tests (SANITIZE= without ASan)
sudo make install            # /usr/local, override with PREFIX=/usr
```

Tell the daemon who may use it (the console selection is shared by
everyone at the machine, so only list people who sit at it). Use
`/etc/conf.d/vtclipd` or `/etc/default/vtclipd`, whichever your distro
uses:

```sh
echo 'VTCLIPD_ARGS="-a YOUR_USER"' | sudo tee /etc/conf.d/vtclipd
```

### systemd

```sh
sudo systemctl daemon-reload
sudo systemctl enable --now vtclipd
systemctl --user enable --now vtclip-x
```

### OpenRC, runit and others

```sh
sudo make install-openrc     # then: rc-update add vtclipd default
sudo make install-runit      # /etc/sv/vtclipd, then link it into your runsvdir
```

Anything else: run `vtclipd -a YOUR_USER` as root at boot. Without systemd's
sandbox the daemon still drops every capability except `CAP_SYS_ADMIN` and
`CAP_SYS_TTY_CONFIG` and sets `no_new_privs`.

Start `vtclip-x` once per login as your user, e.g. from your shell profile:

```sh
pgrep -xu "$USER" vtclip-x >/dev/null || setsid -f vtclip-x >/dev/null 2>&1
```

## Usage

Nothing to do after install. The `vtclip` CLI is there for scripts:

```sh
vtclip get           # print the console selection
vtclip get --raw     # exactly what the kernel holds
vtclip set 'text'    # or: some-command | vtclip set
vtclip watch         # print VT switch events
```

## Security

* `vtclipd` is the only privileged part. It speaks a tiny length-prefixed
  protocol over `/run/vtclip/vtclip.sock`, checks the peer uid with
  `SO_PEERCRED` against `-a` users, and runs under a locked down systemd
  unit with just `CAP_SYS_ADMIN` and `CAP_SYS_TTY_CONFIG`, tty/vcs devices
  only, no network.
* Text sent to the console is sanitized first: valid UTF-8 only, no control
  characters, no escape sequences, no bidi overrides. A web page cannot turn
  its clipboard into terminal escape sequences.
* Pasting injects text into the focused program, exactly like gpm already
  does. Shells with bracketed paste (fish, zsh, bash 5.1+) will not run
  pasted newlines on their own.
* The console selection is global to the machine. Only allow users who sit
  at it.
* Clipboard contents are never logged.

## Limitations

* Text only (UTF-8). No images or rich text.
* Text sent to the console is limited to what fits on one screen; longer
  text is cut there for gpm pasting. Ctrl+V in other gamescope apps still
  gets the full text (up to 1 MiB).
* A console line that exactly fills the screen width loses its line break
  in the kernel selection (the kernel cannot tell it from a wrapped line).
* Tabs become spaces on the console side.
* Needs tty62 and tty63 to be free (configurable with `-r` and `-s`).
* While the text is being staged the foreground VT is briefly a VT without
  a login session, so logind sees your session as inactive for those
  ~70 ms. Already open devices keep working.
* `vtclip-x` only talks to X servers whose socket you own, using
  `$XAUTHORITY` or `~/.Xauthority` if the server wants a cookie. A root
  owned Xorg is skipped.
* If your console keyboard is not in Unicode mode (`kbd_mode -u`), text
  selected there is read as Latin-1.

## License

MIT. Written with AI assistance :3
