#!/bin/sh
# Accept=yes: one process per connection, from a template unit.
#
# The socket owns the listening end and never starts: each connection is
# handed to a fresh instance of "foo@.service", named "foo@1", "foo@2", ...
# in arrival order. What these tests pin down is that the instance really has
# the connection (its stdin and stdout are the peer, not the manager's), that
# two peers get two instances while both are open, and that MaxConnections=
# parks the rest in the backlog instead of accepting them early.
set -eu

bin=$1
ctl=$2
wrk=$(mktemp -d)
mgr=""
ctl_sock=""
trap 'if [ -n "$mgr" ]; then kill "$mgr" 2>/dev/null || true; fi
      rm -rf "$wrk"' EXIT

fail() {
    echo "FAIL: $*" >&2
    for f in "$wrk"/*.log; do
        [ -f "$f" ] || continue
        echo "--- $f ---" >&2
        cat "$f" >&2
    done
    exit 1
}

# mgr_start <name> -- prints the unit directory.
mgr_start() {
    name=$1
    units=$wrk/$name-units
    ctl_sock=$wrk/$name.ctl
    mkdir -p "$units"
    : >"$wrk/$name.log"
    "$bin" --allow-non-pid1 --unit-dir="$units" --control="$ctl_sock" \
        >"$wrk/$name.log" 2>&1 &
    mgr=$!
    i=0
    while [ ! -S "$ctl_sock" ]; do
        i=$((i + 1))
        [ "$i" -lt 100 ] || fail "$name: manager did not come up"
        sleep 0.1
    done
    echo "$units"
}

mgr_stop() {
    kill "$mgr" 2>/dev/null || true
    wait "$mgr" 2>/dev/null || true
    mgr=""
}

list_once() {
    "$ctl" --socket="$ctl_sock" list
}

# started_count -- how many instances are up right now.
started_count() {
    list_once | tr ';' '\n' | grep -c '^..*@..*\.service=started$' || true
}

# wait_state <unit> <state> [seconds]
wait_state() {
    n=0
    while [ "$n" -lt "${3:-60}" ]; do
        if list_once | tr ';' '\n' | grep -qx "$1=$2"; then
            return 0
        fi
        n=$((n + 1))
        sleep 0.1
    done
    fail "$1=$2 never appeared; list: $(list_once)"
}

# wait_count <n> -- until exactly <n> instances are up. The manager accepts
# connections on its own schedule, so time spent before it looks must be
# waited for, not guessed: a fixed sleep is a bet that a loaded box loses.
wait_count() {
    n=0
    while [ "$n" -lt 80 ]; do
        c=$(started_count)
        [ "$c" -eq "$1" ] && return 0
        n=$((n + 1))
        sleep 0.1
    done
    fail "$1 instances wanted, $c are up; list: $(list_once)"
}

# wait_listen <path> -- the socket unit arms asynchronously.
wait_listen() {
    n=0
    while [ ! -S "$1" ]; do
        n=$((n + 1))
        [ "$n" -lt 100 ] || fail "$1 never appeared; log: $(cat "$wrk"/*.log 2>/dev/null)"
        sleep 0.1
    done
}

# client <socket path> <line> -- sends one line, half-closes, prints the reply.
client() {
    python3 - "$1" "$2" <<'PY'
import socket, sys
s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
s.settimeout(10)
s.connect(sys.argv[1])
s.sendall(sys.argv[2].encode() + b"\n")
s.shutdown(socket.SHUT_WR)
out = b""
while True:
    chunk = s.recv(4096)
    if not chunk:
        break
    out += chunk
print(out.decode().strip())
PY
}

# --- 1: the connection is the instance's stdin and stdout ----------------
units=$wrk/one-units
listen=$wrk/one-listen.sock
mkdir -p "$units"
cat >"$units/echo.socket" <<EOF
[Socket]
ListenStream=$listen
Accept=yes
EOF
cat >"$units/echo@.service" <<EOF
[Service]
Type=simple
ExecStart=/bin/sh -c 'cat >$wrk/one.out; echo done'
EOF
mgr_start one >/dev/null

wait_listen "$listen"
got=$(client "$listen" "hello")
[ "$got" = "done" ] || fail "1: the reply was '$got', not 'done'"
wait_state echo@1.service stopped
[ "$(cat "$wrk/one.out" 2>/dev/null)" = "hello" ] ||
    fail "1: the instance did not read 'hello' on its stdin"
mgr_stop
echo "--- 1 passed" >&2

# --- 2: two peers, two instances at once ---------------------------------
units=$wrk/two-units
listen=$wrk/two-listen.sock
mkdir -p "$units"
cat >"$units/echo.socket" <<EOF
[Socket]
ListenStream=$listen
Accept=yes
EOF
cat >"$units/echo@.service" <<EOF
[Service]
Type=simple
ExecStart=/bin/sh -c 'cat >/dev/null; sleep 2; echo hi'
EOF
mgr_start two >/dev/null

wait_listen "$listen"
client "$listen" "a" >"$wrk/two-a.out" 2>&1 &
ca=$!
client "$listen" "b" >"$wrk/two-b.out" 2>&1 &
cb=$!
wait_count 2
wait "$ca" || fail "2: the first client failed"
wait "$cb" || fail "2: the second client failed"
[ "$(cat "$wrk/two-a.out")" = "hi" ] || fail "2: the first reply was not 'hi'"
[ "$(cat "$wrk/two-b.out")" = "hi" ] || fail "2: the second reply was not 'hi'"
wait_state echo@2.service stopped
mgr_stop
echo "--- 2 passed" >&2

# --- 3: MaxConnections=1 keeps the second peer in the backlog ------------
units=$wrk/max-units
listen=$wrk/max-listen.sock
mkdir -p "$units"
cat >"$units/echo.socket" <<EOF
[Socket]
ListenStream=$listen
Accept=yes
MaxConnections=1
EOF
cat >"$units/echo@.service" <<EOF
[Service]
Type=simple
ExecStart=/bin/sh -c 'cat >/dev/null; sleep 2; echo x'
EOF
mgr_start max >/dev/null

wait_listen "$listen"
client "$listen" "a" >"$wrk/max-a.out" 2>&1 &
ca=$!
client "$listen" "b" >"$wrk/max-b.out" 2>&1 &
cb=$!
wait_count 1
sleep 0.5
n=$(started_count)
[ "$n" -eq 1 ] || fail "3: $n instances are up, want 1; list: $(list_once)"
wait "$ca" || fail "3: the first client failed"
wait "$cb" || fail "3: the second client failed"
[ "$(cat "$wrk/max-a.out")" = "x" ] || fail "3: the first reply was not 'x'"
[ "$(cat "$wrk/max-b.out")" = "x" ] || fail "3: the second reply was not 'x'"
wait_state echo@2.service stopped
mgr_stop
echo "--- 3 passed" >&2

# --- 4: the template is missing ------------------------------------------
# The listener still accepts -- that was asked for -- but there is nothing to
# hand the connection to. The instance that cannot be made must leave the peer
# with a closed connection, not a hung one, and the socket must keep serving.
units=$wrk/miss-units
listen=$wrk/miss-listen.sock
mkdir -p "$units"
cat >"$units/echo.socket" <<EOF
[Socket]
ListenStream=$listen
Accept=yes
Service=missing@.service
EOF
mgr_start miss >/dev/null
wait_listen "$listen"
python3 - "$listen" <<'PY'
import socket, sys
s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
s.settimeout(5)
try:
    s.connect(sys.argv[1])
except OSError:
    # The listener took us and closed us before we finished arriving. That is
    # the same answer as reading EOF, just earlier: the point is that the peer
    # is not left hanging until the timeout.
    raise SystemExit(0)
try:
    s.sendall(b"x\n")
    data = s.recv(64)
except (ConnectionResetError, BrokenPipeError):
    # Already closed while we were talking: closed is closed, however early.
    data = b""
if data != b"":
    raise SystemExit("expected the connection to be closed")
PY
grep -q "template missing@.service" "$wrk/miss.log" ||
    fail "4: the missing template was not reported"
mgr_stop
echo "--- 4 passed" >&2
