#!/bin/sh
# A socket activation that fails before exec must not be a fork loop either.
#
# socket-exec-failure.sh covers a target whose program does not exist. This one
# covers the same failure one step earlier: the program is there, but the
# RuntimeDirectory= it asks for cannot be made. Both leave the connection
# unconsumed, so the listener is still readable and a level-triggered watch
# fires the moment it is rearmed -- and until start-failed was counted by the
# backoff, this case rearmed straight away while the exec case waited.
#
# The judgement below does not count log lines, because a start that never
# reached a process has nothing to log: it waits for the "giving up" line. Old
# behaviour never prints it -- every attempt reset the counter -- so the wait
# itself is the assertion.
set -eu

bin=$1
ctl=$2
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
        tail -40 "$wrk/mgr.log" >&2
    fi
    exit 1
}

units=$wrk/units
mkdir -p "$units"

# ExecStart= is a working program and an ordinary unit; the refusal comes from
# the directory, which is what makes this start-failed and not exec-failed.
cat >"$units/bad.service" <<UNIT
[Service]
Type=simple
AutoStart=no
RuntimeDirectory=sub
ExecStart=/bin/true
UNIT

cat >"$units/bad.socket" <<UNIT
[Socket]
ListenStream=$wrk/bad.sock
UNIT

# A plain file where the runtime root should be. Not a mode trick: the CI
# containers run as root, and root ignores a 0500 directory -- mkdir(2) would
# succeed and the service would start. A file is refused by the kernel for
# everyone, root included, with ENOTDIR.
: >"$wrk/ro"

ctl_sock=$wrk/control
"$bin" --allow-non-pid1 --unit-dir="$units" --runtime-dir="$wrk/ro" \
    --control="$ctl_sock" >"$wrk/mgr.log" 2>&1 &
mgr=$!

i=0
while [ ! -S "$ctl_sock" ]; do
    i=$((i + 1))
    [ "$i" -gt 100 ] && fail "the control socket never appeared"
    sleep 0.05
done

i=0
while [ ! -S "$wrk/bad.sock" ]; do
    i=$((i + 1))
    [ "$i" -gt 100 ] && fail "the socket unit never bound its address"
    sleep 0.05
done

start=$(date +%s)
python3 -c 'import socket,sys
s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
s.connect(sys.argv[1])' "$wrk/bad.sock" 2>/dev/null ||
    fail "connecting to the socket unit failed"

# Six tries with the delays 100/200/400/800/1600/3200ms, then it gives up. Ten
# seconds is the bound; under the old behaviour the line never appears at all.
i=0
while ! grep -q "giving up on activating" "$wrk/mgr.log"; do
    i=$((i + 1))
    [ "$i" -gt 200 ] && fail "the socket never gave up: $(tail -5 "$wrk/mgr.log")"
    sleep 0.05
done
spent=$(($(date +%s) - start))
[ "$spent" -ge 1 ] ||
    fail "gave up after ${spent}s: the attempts were not spaced out"
[ "$(grep -c "giving up on activating" "$wrk/mgr.log")" -eq 1 ] ||
    fail "giving up was reported more than once"

# And then it is quiet: no timer, no watch, nothing to fork.
sleep 1
[ "$(grep -c "giving up on activating" "$wrk/mgr.log")" -eq 1 ] ||
    fail "the socket kept activating after giving up"

# The service never became a process, which is what the reason says.
"$ctl" --socket="$ctl_sock" status bad.service 2>/dev/null |
    grep -q "start-failed" ||
    fail "the service is not reporting start-failed: $("$ctl" --socket="$ctl_sock" status bad.service 2>&1)"

"$ctl" --socket="$ctl_sock" status >/dev/null 2>&1 ||
    fail "the manager stopped answering"

echo "socket-start-failure: ok"
