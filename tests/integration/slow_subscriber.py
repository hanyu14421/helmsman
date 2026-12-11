#!/usr/bin/env python3
"""A subscriber that stops reading, on purpose.

Used by subscribe.sh: connect, subscribe, take a tiny receive buffer, then
sleep while the test generates a storm of state changes, then drain and say
whether we were dropped (EOF) or are still connected. Either is acceptable:
the manager may drop a client whose queue fills, or the kernel's send buffer
may absorb it. The assertion that matters is made by the caller -- the manager
kept answering other clients the whole time we refused to read.
"""
import socket
import sys
import time

path = sys.argv[1]
storm_seconds = float(sys.argv[2]) if len(sys.argv) > 2 else 5.0

sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
# Small on purpose: the kernel absorbs about this much and no more, so the
# manager's own buffer is what has to cope.
sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 1024)
sock.connect(path)
sock.sendall(b"HELMSMAN 1\n")
f = sock.makefile("rb")


def line():
    return f.readline().decode("utf-8", "replace").rstrip("\n")


if not line().startswith("OK "):
    sys.exit("handshake failed")
sock.sendall(b"subscribe\n")
if not line().startswith("DONE "):
    sys.exit("subscribe refused")

# Read nothing while the storm happens.
time.sleep(storm_seconds)

# Drain what the kernel already holds, then see what the state is.
sock.settimeout(2.0)
buf = b""
try:
    while True:
        chunk = sock.recv(65536)
        if not chunk:
            print("dropped after %d bytes" % len(buf))
            sys.exit(0)
        buf += chunk
except socket.timeout:
    # Still connected: the kernel's send buffer absorbed what we refused, and
    # nothing in the manager grew without bound. That is a pass too -- what
    # matters is that the storm ran to completion beside us.
    print("still connected after %d bytes" % len(buf))
    sys.exit(0)
