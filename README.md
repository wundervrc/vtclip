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

## Install

```sh
make
sudo make install            # /usr/local, override with PREFIX=/usr
echo 'VTCLIPD_ARGS="-a YOUR_USER"' | sudo tee /etc/conf.d/vtclipd
sudo systemctl enable --now vtclipd
systemctl --user enable --now vtclip-x
```

Build deps: a C11 compiler, `pkg-config`, `libx11`, `libxfixes`.
Run `make check` for the text sanitizer tests (ASan/UBSan).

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

## License

MIT. Written with AI assistance :3
