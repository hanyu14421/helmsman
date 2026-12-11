#!/usr/bin/env python3
"""subscribe, hear something, unsubscribe, and prove the stream stopped.

The shell test cannot do this one: `helmsmanctl` opens one connection per
command, and unsubscribe only means anything on the connection that
subscribed. So this script holds the connection and the shell drives the
manager around it, with files as rendezvous points.

Usage: subscribe_toggle.py SOCKET ROUND1 ROUND2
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
f = sock.makefile("rb")


def send(line):
    sock.sendall(line.encode() + b"\n")


def read_line():
    sock.settimeout(5.0)
    return f.readline().decode("utf-8", "replace").rstrip("\n")


def wait_for(name, limit=15.0):
    deadline = time.time() + limit
    while not os.path.exists(name):
        if time.time() > deadline:
            sys.exit("timed out waiting for %s" % name)
        time.sleep(0.02)


def drain(quiet=0.5):
    """Every complete line that arrives before the stream goes quiet."""
    lines = 0
    sock.settimeout(quiet)
    while True:
        try:
            chunk = sock.recv(65536)
        except socket.timeout:
            return lines
        if not chunk:
            sys.exit("disconnected while subscribed")
        lines += chunk.count(b"\n")


send("HELMSMAN 1")
if not read_line().startswith("OK "):
    sys.exit("handshake failed")
send("subscribe")
if not read_line().startswith("DONE "):
    sys.exit("subscribe refused")

wait_for(round1)
time.sleep(0.2)
before = drain()

send("unsubscribe")
if not read_line().startswith("DONE "):
    sys.exit("unsubscribe refused")

open(round2, "w").close()
wait_for(round2 + ".done")
time.sleep(0.3)
after = drain(0.4)

print("lines while subscribed: %d, after unsubscribe: %d" % (before, after))
sys.exit(0 if before > 0 and after == 0 else 1)
