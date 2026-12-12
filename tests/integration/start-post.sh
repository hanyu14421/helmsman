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

# A oneshot whose start-up command waits: while it runs, the unit is not
# started yet. A gate file, not a sleep -- "the command is still running" is a
# fact the test should hold open, not a window it has to win a race against.
cat >"$units/staged.service" <<UNIT
[Service]
Type=oneshot
AutoStart=no
ExecStart=/bin/sh -c 'echo ran >>$wrk/staged'
ExecStartPost=/bin/sh -c 'echo one >>$wrk/staged; while [ ! -e $wrk/gate ]; do sleep 0.05; done'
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

# A oneshot whose start-up command outlives the start budget: the budget has
# to end that command too, not just the ones it knew about first.
cat >"$units/slowpost.service" <<UNIT
[Service]
Type=oneshot
AutoStart=no
ExecStart=/bin/sh -c 'echo ran >>$wrk/slow'
ExecStartPost=/bin/sh -c 'echo \$\$ >>$wrk/slowpid; exec sleep 30'
TimeoutStartSec=1s
UNIT

# A start-up command that cannot exist at all: a failed start, not a finished
# list.
cat >"$units/noprog.service" <<UNIT
[Service]
Type=oneshot
AutoStart=no
ExecStart=/bin/true
ExecStartPost=/nonexistent/start-post-helper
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
    out=$("$ctl" --socket="$ctl_sock" start "$1" 2>&1) ||
        fail "starting $1 failed: $out"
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
: >"$wrk/gate"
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

# The budget ends a start-up command that never returns.
before=$(date +%s)
start slowpost.service
i=0
while :; do
    [ "$(state_of slowpost.service)" = failed ] && break
    i=$((i + 1))
    [ "$i" -gt 200 ] && fail "the start budget did not end the start-up command: $(cat "$wrk/list")"
    sleep 0.05
done
after=$(date +%s)
[ $((after - before)) -lt 20 ] ||
    fail "the start took $((after - before))s: the command outlived its budget"
grep -q "ExecStartPost still running" "$wrk/mgr.log" ||
    fail "the budget did not end the start-up command"
# And the command is really gone, not merely ignored: its pid must be dead.
spid=$(head -n 1 "$wrk/slowpid" 2>/dev/null)
[ -n "$spid" ] || fail "the start-up command never reported its pid"
i=0
while kill -0 "$spid" 2>/dev/null; do
    i=$((i + 1))
    [ "$i" -gt 40 ] && fail "the start-up command outlived the budget: pid $spid"
    sleep 0.05
done
# Its exit is the kill we ordered, not a second event on a stopped unit.
grep -q "unexpected exit event" "$wrk/mgr.log" &&
    fail "the reaped command was applied to the state machine again"

# A command that cannot even be created is a failed start, not a finished one.
start noprog.service
i=0
while :; do
    [ "$(state_of noprog.service)" = failed ] && break
    i=$((i + 1))
    [ "$i" -gt 100 ] && fail "an uncreatable start-up command kept the unit up: $(cat "$wrk/list")"
    sleep 0.05
done
grep -q "cannot run ExecStartPost" "$wrk/mgr.log" ||
    fail "the uncreatable command was not reported"

echo "start-post: ok"
