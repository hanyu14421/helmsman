#!/usr/bin/env python3
"""The service behind a .socket unit: accept one connection on fd 3.

Started by helmsman after a connection arrived, so the descriptor has to be
there and the environment has to name this very process. Anything else is
reported by exiting nonzero: the manager's own log is the backup, but a test
that only greps the log cannot tell "the fd was right" from "the fd was
closed and the service ignored it".
"""
import os
import socket
import sys

fd_count = int(os.environ.get("LISTEN_FDS", "0"))
listen_pid = int(os.environ.get("LISTEN_PID", "0"))
if fd_count < 1 or listen_pid != os.getpid():
    # The manager's own log may be the only other place this would show up,
    # and it does not carry the child's stderr: leave the reason where the
    # test looks.
    with open(sys.argv[1], "w") as f:
        f.write("bad fds=%d pid=%d self=%d\n"
                % (fd_count, listen_pid, os.getpid()))
    sys.exit(3)

# fd 3 is the inherited listener; the socket object must not close it twice.
listener = socket.socket(fileno=3)
conn, _ = listener.accept()
data = conn.recv(64)
conn.sendall(b"pong:" + data)
conn.close()
listener.close()

with open(sys.argv[1], "w") as f:
    f.write("%d %d\n" % (fd_count, listen_pid))
