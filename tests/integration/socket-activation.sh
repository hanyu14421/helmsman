#!/bin/sh
# A .socket unit: the manager binds the address, and the first connection
# starts the service that was named after it. The descriptor has to arrive on
# fd 3 with $LISTEN_FDS/$LISTEN_PID set, or the service is a program that
# cannot find the socket it is supposed to serve.
#
# The second connection is the part that is easy to get wrong: a level
# triggered watch on a descriptor nobody accepted stays readable forever, so
# the naive version starts the service once and then either spins or never
# fires again. Either way the socket is a one-shot.
set -eu

bin=$1
ctl=$2
here=$(cd "$(dirname "$0")" && pwd)
wrk=$(mktemp -d)
mgr=""
cleanup() {
    [ -n "$mgr" ] && kill "$mgr" 2>/dev/null || true
    rm -rf "$wrk"
}
trap cleanup EXIT

fail() {
    echo "FAIL: $*" >&2
    if [ -f "$wrk/mgr.log" ]; then
        echo "--- manager log ---" >&2
        cat "$wrk/mgr.log" >&2
    fi
    exit 1
}

connect() {
    python3 -c 'import socket,sys
s = socket.socket(socket.AF_UNIX)
s.settimeout(3)
s.connect(sys.argv[1])
s.sendall(sys.argv[2].encode())
sys.stdout.write(s.recv(64).decode())' "$1" "$2"
}

units=$wrk/units
mkdir -p "$units"
sock=$wrk/echo.sock

cat > "$units/echo.socket" <<UNIT
[Socket]
ListenStream=$sock
UNIT

cat > "$units/echo.service" <<UNIT
[Service]
Type=oneshot
AutoStart=false
ExecStart=/usr/bin/env python3 $here/socket_accept.py $wrk/report
UNIT

ctl_sock=$wrk/control
"$bin" --allow-non-pid1 --unit-dir="$units" --control="$ctl_sock" \
    >"$wrk/mgr.log" 2>&1 &
mgr=$!
trap cleanup EXIT

# The socket is bound when the unit is activated, not when someone connects.
i=0
while [ ! -S "$sock" ]; do
    i=$((i + 1))
    [ "$i" -gt 100 ] && fail "the socket unit never bound $sock"
    sleep 0.05
done
while [ ! -S "$ctl_sock" ]; do
    i=$((i + 1))
    [ "$i" -gt 100 ] && fail "the control socket never appeared"
    sleep 0.05
done

answer=$(connect "$sock" ping1) || {
    [ -s "$wrk/report" ] && fail "the service reported: $(cat "$wrk/report")"
    fail "the first connection was not served"
}
[ "$answer" = "pong:ping1" ] || fail "the first connection got: $answer"

i=0
while [ ! -s "$wrk/report" ]; do
    i=$((i + 1))
    [ "$i" -gt 100 ] && fail "the service never reported the environment"
    sleep 0.05
done
read -r fds pid <"$wrk/report"
[ "$fds" = "1" ] || fail "the service got: $(cat "$wrk/report")"
# That the fd really was fd 3 is proven by the pong above: the helper accepts
# on 3 and nothing else. The pid check is the other half of the contract.
[ "$pid" = "$mgr" ] && fail "LISTEN_PID named the manager, not the service"

# The service is oneshot: once it exits the unit is stopped, and the next
# connection has to bring it back.
# The reply arrives before the helper's exit does, so wait for the state
# instead of sampling it once and calling a slow machine a failure.
i=0
while :; do
    "$ctl" --socket="$ctl_sock" list >"$wrk/list" 2>&1 || fail "list failed"
    grep -q "echo.service=stopped" "$wrk/list" && break
    i=$((i + 1))
    [ "$i" -gt 100 ] && fail "the oneshot service did not stop: $(cat "$wrk/list")"
    sleep 0.05
done
grep -q "echo.socket=started" "$wrk/list" ||
    fail "the socket unit is not started: $(cat "$wrk/list")"

answer=$(connect "$sock" ping2) || fail "the second connection was not served"
[ "$answer" = "pong:ping2" ] || fail "the second connection got: $answer"

# Stopping the socket closes the address; the service it started keeps its own
# stop edge and is not signalled by this.
"$ctl" --socket="$ctl_sock" stop echo.socket >/dev/null 2>&1 ||
    fail "stopping the socket unit failed"
[ -S "$sock" ] && fail "the socket file survived a stop"

# --- the failures a socket unit can be born with ---------------------------

# No service of that name: the connection is not an error, the warning is the
# whole reaction, and the listener stays up for the next one.
cat > "$units/orphan.socket" <<UNIT
[Socket]
ListenStream=$wrk/orphan.sock
UNIT

# Nine addresses where the cap is eight: the unit cannot be activated at all.
{
    printf '[Socket]\n'
    i=1
    while [ "$i" -le 9 ]; do
        printf 'ListenStream=%s/many%d.sock\n' "$wrk" "$i"
        i=$((i + 1))
    done
} >"$units/toomany.socket"

# A path in a directory that does not exist: bind fails, and the unit has to
# say so instead of coming up half bound.
cat > "$units/badpath.socket" <<UNIT
[Socket]
ListenStream=$wrk/missing/here.sock
UNIT

# Service=: the socket names the service itself, so a socket may be called
# anything and one service may be started by more than one address.
cat > "$units/alias.socket" <<UNIT
[Socket]
ListenStream=$wrk/alias.sock
Service=renamed.service
UNIT

cat > "$units/renamed.service" <<UNIT
[Service]
Type=oneshot
AutoStart=false
ExecStart=/usr/bin/env python3 $here/socket_accept.py $wrk/alias-report
UNIT

"$ctl" --socket="$ctl_sock" reload >/dev/null 2>&1 || fail "reload failed"

"$ctl" --socket="$ctl_sock" start alias.socket >/dev/null 2>&1 ||
    fail "starting a socket with Service= failed"
i=0
while [ ! -S "$wrk/alias.sock" ]; do
    i=$((i + 1))
    [ "$i" -gt 100 ] && fail "Service= socket never bound its address"
    sleep 0.05
done
answer=$(connect "$wrk/alias.sock" pingA) ||
    fail "the service behind Service= was not started"
[ "$answer" = "pong:pingA" ] ||
    fail "Service= started the wrong program: $answer"
read -r fds _pid <"$wrk/alias-report"
[ "$fds" = "1" ] ||
    fail "the renamed service got: $(cat "$wrk/alias-report")"

"$ctl" --socket="$ctl_sock" start orphan.socket >/dev/null 2>&1 ||
    fail "starting an orphan socket failed"
connect "$wrk/orphan.sock" ping >/dev/null 2>&1 || true
i=0
while [ "$i" -lt 60 ]; do
    grep -q "no orphan.service to start" "$wrk/mgr.log" && break
    i=$((i + 1))
    sleep 0.05
done
grep -q "no orphan.service to start" "$wrk/mgr.log" ||
    fail "a connection to a socket with no service was not reported"

# --- what is listening, and what it starts ----------------------------------

# One line per address, streamed as DATA; the summary goes to stderr because
# the lines are the answer.
"$ctl" --socket="$ctl_sock" list-sockets >"$wrk/socks" 2>"$wrk/socks.err" ||
    fail "list-sockets failed"
# echo.socket was stopped long before; the address is configuration, so it is
# still listed, and the state column says what happened to it.
grep -q "^$sock.*echo.socket.*echo.service.*stopped" "$wrk/socks" ||
    fail "echo.socket is missing or wrong: $(cat "$wrk/socks")"
grep -q "started" "$wrk/socks" || fail "no socket is shown as started: $(cat "$wrk/socks")"
grep -q "alias.socket.*renamed.service" "$wrk/socks" ||
    fail "Service= target missing from list-sockets"
grep -q "address" "$wrk/socks.err" ||
    fail "list-sockets summary missing: $(cat "$wrk/socks.err")"


# Both of these are expected to fail; the assertion is about the state they
# leave, not the exit status.
"$ctl" --socket="$ctl_sock" start toomany.socket >/dev/null 2>&1 || true
"$ctl" --socket="$ctl_sock" start badpath.socket >/dev/null 2>&1 || true
sleep 0.2
"$ctl" --socket="$ctl_sock" list >"$wrk/list2" 2>&1 || fail "list failed"
grep -q "toomany.socket=failed" "$wrk/list2" ||
    fail "nine addresses did not fail the unit: $(cat "$wrk/list2")"
grep -q "badpath.socket=failed" "$wrk/list2" ||
    fail "a missing directory did not fail the unit: $(cat "$wrk/list2")"

echo "socket-activation: ok"
