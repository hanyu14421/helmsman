#!/bin/sh
# SuccessExitStatus= and RestartPreventExitStatus=: two ways to say "this end
# is the one I meant", and the difference between them.
#
# SuccessExitStatus=3 makes exit 3 a clean end: with Restart=on-failure the
# unit stays down as stopped, not failed. RestartPreventExitStatus=3 leaves the
# failure on the record but vetoes the restart: with Restart=always the unit
# stays down too. A plain exit 3 with neither set is the control -- it must
# restart, or "it did not restart" in the other cases would prove nothing.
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

# Exit 3, named clean: not a failure, so on-failure leaves it alone.
cat >"$units/clean3.service" <<UNIT
[Service]
Type=simple
SuccessExitStatus=3
Restart=on-failure
RestartSec=50ms
ExecStart=/bin/sh -c 'exit 3'
UNIT

# Exit 3, vetoed: still a failure on the record, never restarted.
cat >"$units/veto.service" <<UNIT
[Service]
Type=simple
RestartPreventExitStatus=3
Restart=always
RestartSec=50ms
ExecStart=/bin/sh -c 'exit 3'
UNIT

# The control: the same exit with neither key must restart once, then give up.
cat >"$units/plain.service" <<UNIT
[Service]
Type=simple
Restart=on-failure
RestartLimit=1
RestartSec=50ms
ExecStart=/bin/sh -c 'exit 3'
UNIT

# Exit 0, named as a reason to come back: the key for a service that reports
# trouble with the only status that usually means "done". RestartLimit=1 keeps
# it to one return, so the log has exactly one restart to find.
cat >"$units/force0.service" <<UNIT
[Service]
Type=simple
RestartForceExitStatus=0
Restart=on-failure
RestartLimit=1
RestartSec=50ms
ExecStart=/bin/sh -c 'exit 0'
UNIT

# The control for it: the same exit and the same policy, no key. Stays down.
cat >"$units/quiet0.service" <<UNIT
[Service]
Type=simple
Restart=on-failure
RestartLimit=1
RestartSec=50ms
ExecStart=/bin/sh -c 'exit 0'
UNIT

# A stop asked for it, and the exit it chose is named clean: the stop worked,
# and the record says so instead of filing a failure.
cat >"$units/cooperative.service" <<UNIT
[Service]
Type=simple
SuccessExitStatus=3
Restart=on-failure
TimeoutStopSec=5s
ExecStart=/bin/sh -c 'trap "exit 3" TERM; while :; do :; done'
UNIT

# A oneshot that ends on a named-clean status is done, and RemainAfterExit=
# keeps it up as a record of completed work.
cat >"$units/once.service" <<UNIT
[Service]
Type=oneshot
SuccessExitStatus=3
RemainAfterExit=yes
ExecStart=/bin/sh -c 'exit 3'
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
        [ "$i" -gt 100 ] && fail "$want never appeared: $(cat "$wrk/list")"
        sleep 0.05
    done
}

wait_state "clean3.service=stopped"
wait_state "veto.service=failed"
wait_state "plain.service=failed"
wait_state "quiet0.service=stopped"
wait_state "once.service=started"
wait_state "cooperative.service=started"

"$ctl" --socket="$ctl_sock" stop cooperative.service >/dev/null 2>&1 ||
    fail "stopping cooperative failed"
wait_state "cooperative.service=stopped"

# Well past RestartSec: this is where a policy that ignored the sets would
# bring them back.
sleep 1

"$ctl" --socket="$ctl_sock" list >"$wrk/list" 2>&1 || fail "list failed"

grep -q "clean3.service=stopped" "$wrk/list" ||
    fail "SuccessExitStatus=3 was treated as a failure: $(cat "$wrk/list")"
grep -q "veto.service=failed" "$wrk/list" ||
    fail "RestartPreventExitStatus= should keep the failure: $(cat "$wrk/list")"
grep -q "plain.service=failed" "$wrk/list" ||
    fail "the control never settled: $(cat "$wrk/list")"

grep -q "clean3.service: restarting" "$wrk/mgr.log" &&
    fail "a clean end was restarted"
grep -q "veto.service: restarting" "$wrk/mgr.log" &&
    fail "a prevented status was restarted"
# The control did restart, which is what makes the two negatives meaningful.
grep -q "cooperative.service=failed" "$wrk/list" &&
    fail "a clean end during a stop was recorded as a failure"
grep -q "plain.service: restarting" "$wrk/mgr.log" ||
    fail "the control never restarted, so the test proves nothing"

# RestartForceExitStatus=0: the clean end came back, and its control did not.
grep -q "force0.service: restarting (attempt 1), forced" "$wrk/mgr.log" ||
    fail "RestartForceExitStatus=0 was ignored"
# The restart line says why it contradicts the one above it: a reader who sees
# "stopped (normal), exit 0" followed by a restart should not have to guess.
grep -q "quiet0.service: restarting (attempt 1), forced" "$wrk/mgr.log" &&
    fail "a plain restart was labelled as forced"
# It came back once and then gave up: the limit is not overruled by the key,
# and the end state is the clean one the unit actually had.
grep -q "force0.service: giving up after 1 restart" "$wrk/mgr.log" ||
    fail "the forced restart ignored RestartLimit=: $(cat "$wrk/mgr.log")"
grep -q "force0.service=stopped" "$wrk/list" ||
    fail "a forced status left a failure on the record: $(cat "$wrk/list")"
grep -q "quiet0.service: restarting" "$wrk/mgr.log" &&
    fail "the quiet control restarted, so the case above proves nothing"

# The clean rewrite says what it did, so the record is not silently altered.
grep -q "ended on status 3, named clean" "$wrk/mgr.log" ||
    fail "the clean end was not reported"

echo "success-exit: ok"
