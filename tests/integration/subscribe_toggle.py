#!/usr/bin/env python3
"""subscribe, hear something, unsubscribe, and prove the stream stopped.

The shell test cannot do this one: `helmsmanctl` opens one connection per
command, and unsubscribe only means anything on the connection that
subscribed. So this script holds the connection and the shell drives the
manager around it, with files as rendezvous points.

Usage: subscribe_toggle.py SOCKET ROUND1 ROUND2

ROUND1 + ".ready" is created once the subscription is in place. The shell must
wait for it before causing the transition: a fixed sleep here loses the race
under load, and losing it looks exactly like a broken stream.
  1. subscribe, wait for ROUND1 to appear (the shell has changed some state)
  2. report how many EVENT lines arrived -- must be more than zero
  3. unsubscribe, then create ROUND2
  4. wait for the shell to change state again, then report lines since -- must
     be zero
"""
import os
import socket
import sys
import time

path, round1, round2 = sys.argv[1], sys.argv[2], sys.argv[3]

sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
sock.connect(path)

# No makefile(): a buffered reader keeps whatever arrived with the last line it
# returned, and the next raw recv() then sees nothing. EVENTs travel in the same
# packet as the reply that preceded them often enough for that to be the reason
# this test used to fail under load -- so all reading goes through one buffer.
buf = bytearray()


def send(line):
    sock.sendall(line.encode() + b"\n")


def read_line(timeout=5.0):
    deadline = time.time() + timeout
    while b"\n" not in buf:
        sock.settimeout(max(0.01, deadline - time.time()))
        chunk = sock.recv(65536)
        if not chunk:
            sys.exit("disconnected")
        buf.extend(chunk)
    line, _, rest = bytes(buf).partition(b"\n")
    buf[:] = rest
    return line.decode("utf-8", "replace").rstrip("\r")


def wait_for(name, limit=15.0):
    deadline = time.time() + limit
    while not os.path.exists(name):
        if time.time() > deadline:
            sys.exit("timed out waiting for %s" % name)
        time.sleep(0.02)


def drain(quiet=0.5):
    """Every complete line that arrives before the stream goes quiet."""
    lines = buf.count(b"\n")
    del buf[:]
    sock.settimeout(quiet)
    while True:
        try:
            chunk = sock.recv(65536)
        except socket.timeout:
            return lines
        if not chunk:
            sys.exit("disconnected while subscribed")
        lines += chunk.count(b"\n")
        # Keep a trailing partial line for the next read instead of dropping it.
        tail = chunk.rfind(b"\n")
        if tail != len(chunk) - 1:
            buf.extend(chunk[tail + 1:])


send("HELMSMAN 1")
if not read_line().startswith("OK "):
    sys.exit("handshake failed")
send("subscribe")
if not read_line().startswith("DONE "):
    sys.exit("subscribe refused")
open(round1 + ".ready", "w").close()

wait_for(round1)
time.sleep(0.2)
before = drain(1.0)

send("unsubscribe")
if not read_line().startswith("DONE "):
    sys.exit("unsubscribe refused")

open(round2, "w").close()
wait_for(round2 + ".done")
time.sleep(0.3)
after = drain(0.4)

print("lines while subscribed: %d, after unsubscribe: %d" % (before, after))
sys.exit(0 if before > 0 and after == 0 else 1)
