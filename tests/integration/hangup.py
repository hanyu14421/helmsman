#!/usr/bin/env python3
"""Ask for a big answer and hang up before it arrives.

This is the shape that puts SIGPIPE in play: the manager is told the socket is
writable, the peer is already gone by the time it writes, and write() raises
EPIPE. Under PID 1 the kernel ignores it; in development mode the default
action is death, which is why the manager ignores SIGPIPE and uses MSG_NOSIGNAL
on the socket itself.

A close with SO_LINGER {1, 0} sends RST instead of FIN, so the manager's next
write fails immediately instead of succeeding into a buffer nobody will read.

Exit 0 when a fresh client is still served afterwards, 1 when it is not.

Usage: hangup.py SOCKET ROUNDS
"""
import socket
import struct
import sys

path = sys.argv[1]
rounds = int(sys.argv[2]) if len(sys.argv) > 2 else 5


def connect():
    sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    sock.settimeout(10.0)
    sock.connect(path)
    return sock


def handshake(sock):
    f = sock.makefile("rb")
    sock.sendall(b"HELMSMAN 1\n")
    line = f.readline().decode()
    if not line.startswith("OK "):
        sys.exit("handshake failed: %r" % line)
    return f


for _ in range(rounds):
    sock = connect()
    f = handshake(sock)
    # 32 KiB of binary escapes to about four times that; far more than one
    # socket buffer, so the manager has to keep writing after we are gone.
    sock.sendall(b"catlog noisy 32000\n")
    # Read one line (the manager's first chunk) and slam the door.
    try:
        f.readline()
    except OSError:
        pass
    sock.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER,
                    struct.pack("ii", 1, 0))
    sock.close()

# The manager must still be there and still answering.
sock = connect()
f = handshake(sock)
sock.sendall(b"list\n")
first = f.readline().decode()
if not first.startswith("DATA ") and not first.startswith("DONE "):
    sys.exit("list after the hangups answered %r" % first)
print("survived %d hangups" % rounds)
