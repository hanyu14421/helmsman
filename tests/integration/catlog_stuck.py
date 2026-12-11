#!/usr/bin/env python3
"""Ask for a big catlog and then never read it.

The log is 32 KiB of binary, which escapes to about four times that on the
wire, and we take it with a tiny receive buffer. The manager must give up on
us instead of queueing unboundedly, and it must still be answering other
clients when it does. Exit 0 when we were cut off, 1 when the manager hung.

Usage: catlog_stuck.py SOCKET
"""
import socket
import sys
import time

path = sys.argv[1]

sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 2048)
sock.connect(path)
f = sock.makefile("rb")


def send(line):
    sock.sendall(line.encode() + b"\n")


def read_line():
    sock.settimeout(10.0)
    return f.readline().decode("utf-8", "replace").rstrip("\n")


send("HELMSMAN 1")
if not read_line().startswith("OK "):
    sys.exit("handshake failed")

# 32000 bytes of binary: every byte becomes \xNN on the wire.
send("catlog noisy 32000")

# Read nothing at all while the answer is pushed at us: any read here would
# let the manager make progress and the test would prove nothing.
time.sleep(2.0)

# NOW drain. If the manager gave up, the buffered bytes run out and read()
# returns EOF; if it is still holding the connection, there is nothing more to
# read and we time out, which is the failure this test is about.
sock.settimeout(10.0)
got = 0
try:
    while True:
        chunk = sock.recv(65536)
        if not chunk:
            print("cut off after %d bytes" % got)
            sys.exit(0)
        got += len(chunk)
except socket.timeout:
    print("still connected after %d bytes: the manager kept waiting for us" % got)
    sys.exit(1)
