#!/bin/sh
# KillMode=: who the stop reaches. The children here are real grandchildren
# (`sleep &` behind a shell), because the difference between "the process we
# started" and "the group it leads" only exists once there is a second process.
set -eu

bin=$1
ctl=$2
wrk=$(mktemp -d)
mgr=""
cleanup() {
    [ -n "$mgr" ] && kill "$mgr" 2>/dev/null || true
    # Grandchildren that survived on purpose (the process mode's whole point).
    for f in "$wrk"/child.*; do
        [ -f "$f" ] && kill -9 "$(cat "$f")" 2>/dev/null || true
    done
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

cat >"$units/group.service" <<UNIT
[Service]
Type=simple
KillMode=control-group
TimeoutStopSec=5s
ExecStart=/bin/sh -c 'sleep 300 & echo \$! > $wrk/child.group; sleep 300'
UNIT

cat >"$units/single.service" <<UNIT
[Service]
Type=simple
TimeoutStopSec=5s
ExecStart=/bin/sh -c 'sleep 300 & echo \$! > $wrk/child.single; sleep 300'
UNIT

cat >"$units/late.service" <<UNIT
[Service]
Type=simple
KillMode=none
TimeoutStopSec=1s
ExecStart=/bin/sh -c 'sleep 300 & echo \$! > $wrk/child.late; sleep 300'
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

wait_state() {
    want=$1
    i=0
    while :; do
        "$ctl" --socket="$ctl_sock" list >"$wrk/list" 2>&1 ||
            fail "list failed"
        grep -q "$want" "$wrk/list" && return 0
        i=$((i + 1))
        [ "$i" -gt 200 ] && fail "$want never appeared: $(cat "$wrk/list")"
        sleep 0.05
    done
}

# A zombie is a dead process whose parent has not reaped it: "gone" for the
# purposes of this test, which cares whether anything can still run.
alive() {
    [ -d "/proc/$1" ] || return 1
    state=$(sed 's/.*) //' "/proc/$1/stat" 2>/dev/null | cut -d' ' -f1)
    [ "$state" != "Z" ]
}

wait_dead() {
    what=$1
    pid=$2
    i=0
    while alive "$pid"; do
        i=$((i + 1))
        [ "$i" -gt 100 ] && fail "$what ($pid) is still alive"
        sleep 0.05
    done
}

for unit in group single late; do
    "$ctl" --socket="$ctl_sock" start "$unit.service" >/dev/null 2>&1 ||
        fail "starting $unit.service failed"
done
wait_state "group.service=started"
wait_state "single.service=started"
wait_state "late.service=started"

i=0
while [ ! -f "$wrk/child.group" ] || [ ! -f "$wrk/child.single" ] ||
    [ ! -f "$wrk/child.late" ]; do
    i=$((i + 1))
    [ "$i" -gt 200 ] && fail "the services never wrote their grandchildren's pids"
    sleep 0.05
done
gpid=$(cat "$wrk/child.group")
spid=$(cat "$wrk/child.single")
lpid=$(cat "$wrk/child.late")

"$ctl" --socket="$ctl_sock" stop group.service >/dev/null 2>&1 ||
    fail "stopping group.service failed"
"$ctl" --socket="$ctl_sock" stop single.service >/dev/null 2>&1 ||
    fail "stopping single.service failed"
"$ctl" --socket="$ctl_sock" stop late.service >/dev/null 2>&1 ||
    fail "stopping late.service failed"

wait_state "group.service=stopped"
wait_state "single.service=stopped"
# A stop that had to spend the whole budget is a timed-out stop, and the
# record says so: the unit is not quietly "stopped".
wait_state "late.service=failed"

# control-group: the grandchild dies with the service, because the signal went
# to the group.
wait_dead "the group's grandchild" "$gpid"

# process (the default): the grandchild is not the service, so it survives --
# an operator who wants it gone says control-group.
alive "$spid" ||
    fail "the default mode killed a grandchild it was not asked to kill"

# none: no signal at the first step, so the stop has to spend the budget.
# A TERM sent there would end the service immediately and leave no such line.
grep -q "ignored SIGTERM for 1000 ms, killing" "$wrk/mgr.log" ||
    fail "KillMode=none sent a signal before the deadline"
wait_dead "KillMode=none's grandchild" "$lpid"

echo "kill-mode: ok"
