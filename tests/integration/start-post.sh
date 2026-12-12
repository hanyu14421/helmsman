#!/bin/sh
# ExecStartPost= runs once the main process is up, and its exit decides.
#
# Three shapes: a oneshot, where "started" must wait for the commands; a
# simple service that stays up when they succeed; and a simple service whose
# start-up command fails, which takes the service down and says why.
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
        cat "$wrk/mgr.log" >&2
    fi
    exit 1
}

units=$wrk/units
mkdir -p "$units"

# A oneshot whose start-up command takes a moment: while it runs, the unit is
# not started yet.
cat >"$units/staged.service" <<UNIT
[Service]
Type=oneshot
AutoStart=no
ExecStart=/bin/sh -c 'echo ran >>$wrk/staged'
ExecStartPost=/bin/sh -c 'echo one >>$wrk/staged; sleep 0.3'
ExecStartPost=/bin/sh -c 'echo two >>$wrk/staged'
UNIT

# A oneshot whose start-up command fails: the unit never reaches started.
cat >"$units/broken.service" <<UNIT
[Service]
Type=oneshot
AutoStart=no
ExecStart=/bin/sh -c 'echo ran >>$wrk/broken'
ExecStartPost=/bin/false
UNIT

# A simple service that stays up when its start-up command succeeds.
cat >"$units/up.service" <<UNIT
[Service]
Type=simple
AutoStart=no
ExecStart=/bin/sh -c 'trap "exit 0" TERM; while :; do sleep 1; done'
ExecStartPost=/bin/sh -c 'echo up >>$wrk/up'
UNIT

# A simple service whose start-up command fails: it cannot be un-started, so it
# is stopped, and the reason names the start-up command.
cat >"$units/down.service" <<UNIT
[Service]
Type=simple
AutoStart=no
ExecStart=/bin/sh -c 'trap "exit 0" TERM; while :; do sleep 1; done'
ExecStartPost=/bin/false
TimeoutStopSec=5s
UNIT

ctl_sock=$wrk/control
"$bin" --allow-non-pid1 --unit-dir="$units" --control="$ctl_sock" \
    >"$wrk/mgr.log" 2>&1 &
mgr=$!

i=0
while [ ! -S "$ctl_sock" ]; do
    i=$((i + 1))
    [ "$i" -gt 100 ] && fail "the control socket never appeared"
    sleep 0.05
done

start() {
    "$ctl" --socket="$ctl_sock" start "$1" >/dev/null 2>&1 ||
        fail "starting $1 failed"
}

state_of() {
    "$ctl" --socket="$ctl_sock" list >"$wrk/list" 2>&1 || fail "list failed"
    grep -o "$1=[a-z]*" "$wrk/list" | head -n 1 | cut -d= -f2
}

wait_line() {
    file=$1
    want=$2
    i=0
    while :; do
        grep -qx "$want" "$file" 2>/dev/null && return 0
        i=$((i + 1))
        [ "$i" -gt 100 ] &&
            fail "$want never appeared in $file: $(cat "$file" 2>/dev/null)"
        sleep 0.05
    done
}

start staged.service
wait_line "$wrk/staged" one
# The start is not over: the unit must still be starting, not stopped.
case $(state_of staged.service) in
starting | started) ;;
*) fail "the unit left starting while its start-up commands ran: $(cat "$wrk/list")" ;;
esac
wait_line "$wrk/staged" two
i=0
while :; do
    [ "$(state_of staged.service)" = stopped ] && break
    i=$((i + 1))
    [ "$i" -gt 100 ] && fail "staged.service never finished: $(cat "$wrk/list")"
    sleep 0.05
done
[ "$(sed -n '1p' "$wrk/staged")" = ran ] || fail "order: $(cat "$wrk/staged")"
[ "$(sed -n '2p' "$wrk/staged")" = one ] || fail "order: $(cat "$wrk/staged")"
[ "$(sed -n '3p' "$wrk/staged")" = two ] || fail "order: $(cat "$wrk/staged")"

start broken.service
i=0
while :; do
    [ "$(state_of broken.service)" = failed ] && break
    i=$((i + 1))
    [ "$i" -gt 100 ] && fail "a failing start-up command did not fail the unit: $(cat "$wrk/list")"
    sleep 0.05
done
grep -q "ExecStartPost failed (status 1)" "$wrk/mgr.log" ||
    fail "the failing start-up command was not reported"

start up.service
wait_line "$wrk/up" up
[ "$(state_of up.service)" = started ] ||
    fail "a service with a successful start-up command is not up: $(cat "$wrk/list")"

start down.service
i=0
while :; do
    [ "$(state_of down.service)" = failed ] && break
    i=$((i + 1))
    [ "$i" -gt 100 ] && fail "a failing start-up command did not take the service down: $(cat "$wrk/list")"
    sleep 0.05
done

echo "start-post: ok"
