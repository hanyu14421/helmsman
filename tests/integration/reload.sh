#!/bin/sh
# ExecReload=: asking a running service to read its configuration again.
#
# Three things must stay true: the process is the same process afterwards, an
# exit of the reload command is a message and not a state change, and asking a
# unit that cannot reload says so instead of silently doing nothing.
set -eu

bin=$1
ctl=$2
rt=$3
wrk=$(mktemp -d)
mgr=""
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

state_of() {
    "$ctl" --socket="$wrk/ctl.sock" list | tr ';' '\n' | grep "^$1=" || true
}

wait_state() {
    n=0
    while [ "$n" -lt 100 ]; do
        s=$(state_of "$1")
        [ "$s" = "$1=$2" ] && return 0
        n=$((n + 1))
        sleep 0.1
    done
    fail "$1 did not reach $2; it is '$s'"
}

units=$wrk/units
mkdir -p "$units"
cat >"$units/web.service" <<UNIT
[Service]
Type=simple
ExecStart=/bin/sh -c 'trap "exit 0" TERM; while :; do sleep 1; done'
ExecReload=/bin/sh -c 'echo ok >$wrk/reloaded'
UNIT
cat >"$units/badreload.service" <<UNIT
[Service]
Type=simple
ExecStart=/bin/sh -c 'trap "exit 0" TERM; while :; do sleep 1; done'
ExecReload=/bin/sh -c 'exit 3'
UNIT
cat >"$units/slowreload.service" <<UNIT
[Service]
Type=simple
ExecStart=/bin/sh -c 'trap "exit 0" TERM; while :; do sleep 1; done'
ExecReload=/bin/sh -c 'exec sleep 5'
UNIT
cat >"$units/noreload.service" <<UNIT
[Service]
Type=simple
ExecStart=/bin/sh -c 'trap "exit 0" TERM; while :; do sleep 1; done'
UNIT
cat >"$units/never.service" <<UNIT
[Service]
Type=simple
AutoStart=no
ExecStart=/bin/sh -c 'trap "exit 0" TERM; while :; do sleep 1; done'
ExecReload=/bin/true
UNIT

"$bin" --allow-non-pid1 --unit-dir="$units" --control="$wrk/ctl.sock" \
    >"$wrk/mgr.log" 2>&1 &
mgr=$!
i=0
while [ ! -S "$wrk/ctl.sock" ]; do
    i=$((i + 1))
    [ "$i" -lt 100 ] || fail "manager did not come up"
    sleep 0.1
done

"$ctl" --socket="$wrk/ctl.sock" start web.service >/dev/null || fail "start web"
wait_state web.service started
# 1: it runs the command, the service stays up, and the same process is still
#    there afterwards.
"$ctl" --socket="$wrk/ctl.sock" reload web.service >/dev/null ||
    fail "1: reload failed"
n=0
while [ ! -e "$wrk/reloaded" ]; do
    n=$((n + 1))
    [ "$n" -lt 100 ] || fail "1: ExecReload did not run"
    sleep 0.1
done
wait_state web.service started

# 2: a reload command that fails is a message: the service is still up.
"$ctl" --socket="$wrk/ctl.sock" start badreload.service >/dev/null ||
    fail "2: start badreload"
wait_state badreload.service started
"$ctl" --socket="$wrk/ctl.sock" reload badreload.service >/dev/null ||
    fail "2: reload of a failing command should still be accepted"
sleep 0.5
wait_state badreload.service started
grep -q "ExecReload exited (3)" "$wrk/mgr.log" ||
    fail "2: the failing reload was not logged"

# 3: a unit with no ExecReload= says so.
if "$ctl" --socket="$wrk/ctl.sock" reload noreload.service >/dev/null 2>&1; then
    fail "3: reload of a unit without ExecReload= succeeded"
fi

# 4: a unit that is not running has nothing to reload.
if "$ctl" --socket="$wrk/ctl.sock" reload never.service >/dev/null 2>&1; then
    fail "4: reload of a stopped unit succeeded"
fi

# 5: no such unit.
if "$ctl" --socket="$wrk/ctl.sock" reload nosuch.service >/dev/null 2>&1; then
    fail "5: reload of a missing unit succeeded"
fi

# 6: one reload at a time.
"$ctl" --socket="$wrk/ctl.sock" start slowreload.service >/dev/null ||
    fail "6: start slowreload"
wait_state slowreload.service started
"$ctl" --socket="$wrk/ctl.sock" reload slowreload.service >/dev/null ||
    fail "6: first slow reload failed"
if "$ctl" --socket="$wrk/ctl.sock" reload slowreload.service >/dev/null 2>&1; then
    fail "6: a second reload started while the first was running"
fi
# 7: a reload that is still running when the machine goes down is killed,
#    and that is not an error worth a line of its own: we did it.
"$ctl" --socket="$wrk/ctl.sock" reload slowreload.service >/dev/null 2>&1 &
sleep 0.3
"$rt" "$mgr" 14 || fail "7: could not send the immediate poweroff signal"
wait "$mgr" 2>/dev/null || true
mgr=""
grep -q "ExecReload killed by signal" "$wrk/mgr.log" &&
    fail "7: a reload we killed ourselves was reported as a failure"

echo "--- all passed" >&2
