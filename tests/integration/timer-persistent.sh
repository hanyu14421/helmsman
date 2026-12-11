#!/bin/sh
# Persistent=: a calendar trigger that came due while the manager was down
# runs once on the next start, and one that did not is left alone.
#
# Four timers, because the interesting logic is the difference between them:
#   catchup    no record, Persistent=yes  -> runs now
#   stale      record from 2020           -> runs now
#   fresh      record from just now       -> waits for tomorrow
#   forgetful  record from 2020, Persistent=no -> waits for tomorrow
#
# The state directory is redirected so the test runs as an ordinary user and
# leaves nothing behind.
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

state=$wrk/state
units=$wrk/units
mkdir -p "$units" "$state/timers"

# A calendar that fires once a day, at an hour no test run is likely to reach,
# so "did not run" is a fact about the record rather than about timing.
cal='*-*-* 03:00:00'

for name in catchup stale fresh forgetful; do
    persistent=yes
    [ "$name" = forgetful ] && persistent=no
    cat >"$units/$name.timer" <<UNIT
[Timer]
OnCalendar=$cal
Persistent=$persistent
UNIT
    cat >"$units/$name.service" <<UNIT
[Service]
Type=oneshot
AutoStart=false
ExecStart=/bin/sh -c 'echo $name >> $wrk/run.log'
UNIT
done

# The records: stale and forgetful are old, fresh is from now, catchup has none.
touch -t 202001010000 "$state/timers/stamp-stale.timer"
touch -t 202001010000 "$state/timers/stamp-forgetful.timer"
touch "$state/timers/stamp-fresh.timer"

ctl_sock=$wrk/control
HELMSMAN_STATE_DIR=$state "$bin" --allow-non-pid1 --unit-dir="$units" \
    --control="$ctl_sock" >"$wrk/mgr.log" 2>&1 &
mgr=$!

i=0
while [ ! -S "$ctl_sock" ]; do
    i=$((i + 1))
    [ "$i" -gt 100 ] && fail "the control socket never appeared"
    sleep 0.05
done

# The catch-up run is immediate; give a slow machine two seconds.
i=0
while [ ! -s "$wrk/run.log" ]; do
    i=$((i + 1))
    [ "$i" -gt 40 ] && fail "no timer ran: $(cat "$wrk/mgr.log")"
    sleep 0.05
done
sleep 1.5

runs=$(grep -c . "$wrk/run.log" || true)
[ "$runs" -eq 2 ] || fail "expected catchup and stale to run, got: $(tr '\n' ' ' <"$wrk/run.log")"
grep -qx catchup "$wrk/run.log" || fail "catchup did not run without a record"
grep -qx stale "$wrk/run.log" || fail "stale did not run with a 2020 record"
grep -qx fresh "$wrk/run.log" && fail "fresh ran although it is not due"
grep -qx forgetful "$wrk/run.log" && fail "forgetful ran although Persistent=no"
true

# The fire left a record behind, dated now rather than 2020. `stat -c` is not
# portable enough to rely on here (chimera's stat rejects it), and `-nt` is
# understood by every shell this project builds on.
[ -f "$state/timers/stamp-catchup.timer" ] ||
    fail "the catch-up run left no record"
touch -t 202501010000 "$wrk/marker"
[ "$state/timers/stamp-catchup.timer" -nt "$wrk/marker" ] ||
    fail "the record was not refreshed"

# And the record suppresses a second catch-up: restarting the timer unit must
# not run it again in the same day.
: >"$wrk/run.log"
"$ctl" --socket="$ctl_sock" stop catchup.timer >/dev/null 2>&1 ||
    fail "stopping the timer failed"
"$ctl" --socket="$ctl_sock" start catchup.timer >/dev/null 2>&1 ||
    fail "starting the timer failed"
sleep 1.5
[ -s "$wrk/run.log" ] && fail "restarting the timer ran it again: $(tr '\n' ' ' <"$wrk/run.log")"
true

echo "timer-persistent: ok"
