#!/bin/sh
# RemainAfterExit=: a one-shot that stays up after its process is gone.
#
# The unit is a record of completed work, so "started" has to survive the
# exit, its ExecStop= has to run when somebody stops it, and a failed run has
# to fail -- "it stayed up" must never turn a failure into a success.
set -eu

bin=$1
ctl=$2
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

wait_any() {
    n=0
    while [ "$n" -lt 100 ]; do
        s=$(state_of "$1")
        for want in $2; do
            [ "$s" = "$1=$want" ] && return 0
        done
        n=$((n + 1))
        sleep 0.1
    done
    fail "$1 did not reach any of '$2'; it is '$s'"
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
cat >"$units/once.service" <<EOF
[Service]
Type=oneshot
ExecStart=/bin/sh -c 'echo ran >$wrk/a'
ExecStop=/bin/sh -c 'echo undone >$wrk/b'
RemainAfterExit=yes
EOF
cat >"$units/broken.service" <<EOF
[Service]
Type=oneshot
ExecStart=/bin/false
RemainAfterExit=yes
EOF
cat >"$units/plain.service" <<EOF
[Service]
Type=oneshot
ExecStart=/bin/sh -c 'echo plain >$wrk/c'
EOF

# A one-shot that finishes just after a stop was asked for: its exit must not
# be read as "started" when the unit is already stopping.
cat >"$units/racy.service" <<EOF
[Service]
Type=oneshot
ExecStart=/bin/sh -c 'trap "" TERM; sleep 0.5; exit 0'
RemainAfterExit=yes
# Longer than the test's patience: a unit that does get stuck here must still
# be stuck when the assertion looks, not recovered by its stop budget.
TimeoutStopSec=30s
EOF
# An undo command that hangs past TimeoutStopSec=: the record has no process
# left to reap, so nothing else can ever close the stop.
cat >"$units/slowundo.service" <<EOF
[Service]
Type=oneshot
ExecStart=/bin/true
ExecStop=/bin/sh -c 'exec sleep 30'
RemainAfterExit=yes
TimeoutStopSec=1s
EOF
# RemainAfterExit= behind an ExecStartPost= gate: the unit is up only when the
# tail has run, and its undo runs on a stop that has no process to signal.
cat >"$units/staged.service" <<EOF
[Service]
Type=oneshot
ExecStart=/bin/sh -c 'echo main >$wrk/s1'
ExecStartPost=/bin/sh -c 'echo post >$wrk/s2'
ExecStop=/bin/sh -c 'echo undo >$wrk/s3'
RemainAfterExit=yes
EOF

"$bin" --allow-non-pid1 --unit-dir="$units" --control="$wrk/ctl.sock" \
    >"$wrk/mgr.log" 2>&1 &
mgr=$!
i=0
while [ ! -S "$wrk/ctl.sock" ]; do
    i=$((i + 1))
    [ "$i" -lt 100 ] || fail "manager did not come up"
    sleep 0.1
done

# 1: it ran, and it is still up although nothing is running.
wait_state once.service started
[ "$(cat "$wrk/a")" = "ran" ] || fail "1: ExecStart did not run"
# 2: stopping it is what runs ExecStop=.
"$ctl" --socket="$wrk/ctl.sock" stop once.service >/dev/null ||
    fail "2: stop failed"
wait_state once.service stopped
[ "$(cat "$wrk/b")" = "undone" ] || fail "2: ExecStop did not run"
# 3: and it can be started again, doing its work again.
rm -f "$wrk/a"
"$ctl" --socket="$wrk/ctl.sock" start once.service >/dev/null ||
    fail "3: start failed"
wait_state once.service started
[ "$(cat "$wrk/a")" = "ran" ] || fail "3: the second start did not run"
# 4: a failure is a failure, not a record.
wait_state broken.service failed
# 5: without the key a one-shot still ends where it always did.
wait_state plain.service stopped
[ "$(cat "$wrk/c")" = "plain" ] || fail "5: the plain one-shot did not run"
# 6: a stop that lands while the process is still finishing ends the unit,
# not a "started" that the state machine cannot take.
# The start is in flight when the stop arrives: the stop has to land in the
# middle of the one-shot, not after it, or the case tests nothing.
"$ctl" --socket="$wrk/ctl.sock" start racy.service >/dev/null &
started_bg=$!
sleep 0.15
"$ctl" --socket="$wrk/ctl.sock" stop racy.service >/dev/null ||
    fail "6: stop failed"
wait "$started_bg" || true
wait_state racy.service stopped
# 7: the tail gate still holds, and the undo runs with no process to signal.
"$ctl" --socket="$wrk/ctl.sock" start staged.service >/dev/null ||
    fail "7: start failed"
wait_state staged.service started
[ "$(cat "$wrk/s1") " = "main " ] || fail "7: ExecStart did not run"
[ "$(cat "$wrk/s2") " = "post " ] || fail "7: ExecStartPost did not run"
"$ctl" --socket="$wrk/ctl.sock" stop staged.service >/dev/null ||
    fail "7: stop failed"
wait_state staged.service stopped
[ "$(cat "$wrk/s3") " = "undo " ] || fail "7: ExecStop did not run"
# 8: an undo that outlives its budget closes the stop itself; without that the
# unit sits in stopping with no child to wait for, and a shutdown waits with
# it.
"$ctl" --socket="$wrk/ctl.sock" start slowundo.service >/dev/null ||
    fail "8: start failed"
wait_state slowundo.service started
"$ctl" --socket="$wrk/ctl.sock" stop slowundo.service >/dev/null ||
    fail "8: stop failed"
wait_any slowundo.service "stopped failed"
kill -TERM "$mgr" 2>/dev/null || true
n=0
while kill -0 "$mgr" 2>/dev/null; do
    n=$((n + 1))
    [ "$n" -lt 150 ] || fail "8: the manager did not exit after the stop"
    sleep 0.1
done
wait "$mgr" 2>/dev/null || true
mgr=""
echo "--- all passed" >&2
