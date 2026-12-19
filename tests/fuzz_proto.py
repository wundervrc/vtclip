#!/usr/bin/env python3
"""Robustness checks against a running vtclipd (manual test).

Run as an allowed user while vtclipd is running:
    python3 -I tests/fuzz_proto.py [path/to/vtclip]

Overwrites the console selection. Every case must leave the daemon serving
requests; the injection case also checks that no control bytes reach the
kernel selection buffer.
"""

import contextlib
import os
import random
import socket
import struct
import subprocess
import sys
import time

SOCK = "/run/vtclip/vtclip.sock"
CLI = sys.argv[1] if len(sys.argv) > 1 else "vtclip"


def connect():
    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    s.connect(SOCK)
    s.settimeout(3)
    return s


def frame(kind, payload=b""):
    return bytes([kind]) + struct.pack("<I", len(payload)) + payload


def get_raw():
    return subprocess.run(
        [CLI, "get", "--raw"], capture_output=True, timeout=5, check=True
    ).stdout


def alive():
    try:
        get_raw()
    except (subprocess.SubprocessError, OSError):
        return False
    return True


def oversize():
    with connect() as s:
        s.sendall(b"S" + struct.pack("<I", 0xFFFFFFFF))
        s.recv(100)


def unknown_type():
    with connect() as s:
        s.sendall(frame(ord("Z"), b"x"))
        s.recv(100)


def truncated():
    with connect() as s:
        s.sendall(b"S\x10\x00")


def slowloris():
    socks = [connect() for _ in range(5)]
    for s in socks:
        s.sendall(b"S\xff\x00\x00\x00abc")  # promise 255 bytes, send 3
    time.sleep(0.5)
    assert alive(), "not served while clients stall"
    for s in socks:
        s.close()


def flood():
    socks = []
    for _ in range(40):
        try:
            socks.append(connect())
        except OSError:
            break
    for s in socks:
        s.close()


def garbage():
    for _ in range(200):
        with connect() as s:
            s.sendall(os.urandom(random.randint(1, 64)))


def injection():
    evil = (
        b"\x1b]0;pwned\x07\x1b[2J\x1b[31mred\x1bP+q\x1b\\\x9b31m"
        b"\xe2\x80\xaeRTL\xe2\x80\xac\x00nul\x7fdel\r\nnext\xff\xfebad"
    )
    with connect() as s:
        s.sendall(frame(ord("S"), evil))
        s.recv(100)
    time.sleep(0.3)
    raw = get_raw()
    bad = [b for b in raw if (b < 0x20 and b != 0x0A) or b == 0x7F]
    assert not bad, f"control bytes in kernel selection: {raw!r}"
    assert b"\xe2\x80\xae" not in raw, "bidi override in kernel selection"


def pipelined():
    with connect() as s:
        s.sendall(frame(ord("G")) * 50)
        replies = 0
        with contextlib.suppress(socket.timeout):
            while replies < 50:
                hdr = s.recv(5, socket.MSG_WAITALL)
                if len(hdr) < 5:
                    break
                n = struct.unpack("<I", hdr[1:])[0]
                if n:
                    s.recv(n, socket.MSG_WAITALL)
                replies += 1
    assert replies == 50, f"{replies}/50 replies"


def main():
    failed = 0
    for fn in (oversize, unknown_type, truncated, slowloris, flood, garbage,
               injection, pipelined):
        err = ""
        try:
            fn()
        except AssertionError as e:
            err = str(e)
        except OSError:
            pass  # the daemon may legitimately drop bad clients
        ok = not err and alive()
        failed += not ok
        print(f"{'ok  ' if ok else 'FAIL'} {fn.__name__} {err}")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
