#!/bin/sh
# A .timer unit: when a trigger comes due, the service of the same name runs.
#
# Three triggers are exercised, because they fail in different ways:
#   OnActiveSec=      fired once after the timer unit was activated
#   OnBootSec=        fired once after the manager started
#   OnUnitActiveSec=  fired again one interval after the service last started
#
# The repeating case is the one that matters: a timer that fires once and then
# goes quiet looks correct in a one-shot test and is useless in production.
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

cat > "$units/tick.timer" <<UNIT
[Timer]
OnActiveSec=1
UNIT
cat > "$units/tick.service" <<UNIT
[Service]
Type=oneshot
AutoStart=false
ExecStart=/bin/sh -c 'echo tick >> $wrk/tick.log'
UNIT

cat > "$units/boot.timer" <<UNIT
[Timer]
OnBootSec=1
UNIT
cat > "$units/boot.service" <<UNIT
[Service]
Type=oneshot
AutoStart=false
ExecStart=/bin/sh -c 'echo boot >> $wrk/boot.log'
UNIT

# One first run from OnActiveSec=, then every second after the service last
# started: the interval trigger is the repeating half.
cat > "$units/cycle.timer" <<UNIT
[Timer]
OnActiveSec=1
OnUnitActiveSec=1
UNIT
cat > "$units/cycle.service" <<UNIT
[Service]
Type=oneshot
AutoStart=false
ExecStart=/bin/sh -c 'echo cycle >> $wrk/cycle.log'
UNIT

# Unit= breaks the name mapping: a timer may start a service called anything.
# The repeating trigger is what proves the reverse lookup also honours it --
# OnUnitActiveSec= only advances if the timer learned that *its* target ran.
cat > "$units/indirect.timer" <<UNIT
[Timer]
Unit=renamed.service
OnActiveSec=1
OnUnitActiveSec=1
UNIT
cat > "$units/renamed.service" <<UNIT
[Service]
Type=oneshot
AutoStart=false
ExecStart=/bin/sh -c 'echo indirect >> $wrk/indirect.log'
UNIT

# A timer whose service does not exist: a warning, not a crash, and the timer
# stays started.
cat > "$units/orphan.timer" <<UNIT
[Timer]
OnActiveSec=1
UNIT

ctl_sock=$wrk/control
"$bin" --allow-non-pid1 --unit-dir="$units" --control="$ctl_sock" \
    >"$wrk/mgr.log" 2>&1 &
mgr=$!
trap cleanup EXIT

i=0
while [ ! -S "$ctl_sock" ]; do
    i=$((i + 1))
    [ "$i" -gt 100 ] && fail "the control socket never appeared"
    sleep 0.05
done

wait_for() {
    what=$1
    file=$2
    limit=$3
    i=0
    while [ ! -s "$file" ]; do
        i=$((i + 1))
        [ "$i" -gt "$limit" ] && fail "$what never produced $file"
        sleep 0.1
    done
}

wait_for "OnActiveSec" "$wrk/tick.log" 60
wait_for "OnBootSec" "$wrk/boot.log" 60

# The one-shot triggers must not run a second time.
sleep 1.5
[ "$(grep -c tick "$wrk/tick.log")" -eq 1 ] ||
    fail "OnActiveSec fired more than once: $(wc -l <"$wrk/tick.log")"
[ "$(grep -c boot "$wrk/boot.log")" -eq 1 ] ||
    fail "OnBootSec fired more than once: $(wc -l <"$wrk/boot.log")"

# The interval trigger repeats. Three runs in three seconds is the point;
# anything less means the rearm path is missing.
i=0
while [ ! -s "$wrk/cycle.log" ]; do
    i=$((i + 1))
    [ "$i" -gt 60 ] && fail "OnUnitActiveSec never fired"
    sleep 0.1
done
sleep 2.5
runs=$(grep -c cycle "$wrk/cycle.log")
[ "$runs" -ge 2 ] || fail "OnUnitActiveSec fired only $runs time(s)"

# The indirect timer repeats too, which can only happen if the service it
# started was matched back to it through Unit=.
i=0
while :; do
    runs=$(grep -c indirect "$wrk/indirect.log" 2>/dev/null || true)
    [ "${runs:-0}" -ge 2 ] && break
    i=$((i + 1))
    [ "$i" -gt 60 ] && fail "Unit= did not drive a repeating trigger"
    sleep 0.1
done

# Stopping the timer stops the repetition, and the count stops moving.
"$ctl" --socket="$ctl_sock" stop cycle.timer >/dev/null 2>&1 ||
    fail "stopping the timer failed"
runs=$(grep -c cycle "$wrk/cycle.log")
sleep 2.5
now=$(grep -c cycle "$wrk/cycle.log")
[ "$runs" = "$now" ] ||
    fail "the timer fired after being stopped: $runs then $now"

"$ctl" --socket="$ctl_sock" list >"$wrk/list" 2>&1 || fail "list failed"
grep -q "tick.timer=started" "$wrk/list" ||
    fail "the timer unit is not started: $(cat "$wrk/list")"
grep -q "orphan.timer=started" "$wrk/list" ||
    fail "the orphan timer did not stay started: $(cat "$wrk/list")"
grep -q "no orphan.service to start" "$wrk/mgr.log" ||
    fail "the orphan timer said nothing: $(cat "$wrk/mgr.log")"

echo "timer-activation: ok"
