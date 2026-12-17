#!/bin/sh
# A stop that was asked for is final, whatever the exit looked like.
#
# Two failures used to hide behind one line of code:
#   - a service that exits nonzero after SIGTERM was recorded as a plain
#     TERMREQUEST stop, losing the failure;
#   - and with Restart=on-failure it was restarted -- so `stop` started it.
#
# The state machine now keeps the real reason (exited-nonzero) and the
# restart policy is told that this stop was requested, so the record says
# "failed" while the process stays down.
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

# Wait for a background client to be answered, but not for ever: a waiter
# nobody answers is the defect itself, and a plain `wait` would sit on it.
await() {
    i=0
    while kill -0 "$1" 2>/dev/null; do
        i=$((i + 1))
        if [ "$i" -gt 100 ]; then
            kill -9 "$1" 2>/dev/null || true
            wait "$1" 2>/dev/null || true
            fail "$2 was never answered"
        fi
        sleep 0.1
    done
    wait "$1"
}

units=$wrk/units
mkdir -p "$units"

# Ignores SIGTERM for a moment, then exits 3: the exit arrives *because* the
# stop asked it to, but it is still a failure.
cat >"$units/grumpy.service" <<UNIT
[Service]
Ready=spawn
Restart=on-failure
RestartSec=50ms
Run=/bin/sh -c 'trap "exit 3" TERM; while :; do :; done'
TimeoutStopSec=5s
UNIT

# The same shape but exits 0: a clean stop, and nothing may bring it back
# either -- Restart=always must still respect the request.
cat >"$units/polite.service" <<UNIT
[Service]
Ready=spawn
Restart=always
RestartSec=50ms
Run=/bin/sh -c 'trap "exit 0" TERM; while :; do :; done'
TimeoutStopSec=5s
UNIT

# A stop whose cleanup command takes its time: the main process is gone in a
# millisecond, and what is still running is the RunStop= child. That is the
# window where the stop is *joined* rather than performed, and where a park
# used to survive the join.
cat >"$units/cleaner.service" <<UNIT
[Service]
Ready=spawn
Run=/bin/sh -c 'while :; do :; done'
RunStop=/bin/sh -c 'sleep 1.5'
TimeoutStopSec=10s
UNIT

# A stop that takes its time, so a start can arrive while the unit is still
# going down and the queue behind the stop can be watched from outside.
cat >"$units/patient.service" <<UNIT
[Service]
Ready=spawn
Run=/bin/sh -c 'trap "sleep 1.5; exit 0" TERM; while :; do :; done'
TimeoutStopSec=10s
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

wait_state "grumpy.service=started"
wait_state "polite.service=started"

"$ctl" --socket="$ctl_sock" stop grumpy.service >/dev/null 2>&1 ||
    fail "stopping grumpy failed"
"$ctl" --socket="$ctl_sock" stop polite.service >/dev/null 2>&1 ||
    fail "stopping polite failed"

# Well past RestartSec: if the policy were going to fight the request, this
# is where it would.
sleep 1

"$ctl" --socket="$ctl_sock" list >"$wrk/list" 2>&1 || fail "list failed"
# `failed`, not `stopped`: the process is down because it was told to, and the
# record still names the nonzero exit. Losing that word would turn every hard
# kill into a tidy stop.
grep -q "grumpy.service=failed" "$wrk/list" ||
    fail "the stop reason was lost: $(cat "$wrk/list")"
grep -q "polite.service=stopped" "$wrk/list" ||
    fail "Restart=always undid a requested stop: $(cat "$wrk/list")"

# The record still says the stop was a failure, because it was one.
grep -q "stopped (exited-nonzero)" "$wrk/mgr.log" ||
    fail "the nonzero exit after SIGTERM was not recorded as a failure"
grep -q "grumpy.service: restarting" "$wrk/mgr.log" &&
    fail "a requested stop was restarted"

# A start that arrives while the unit is still going down is a request that
# has not happened yet: start_pending keeps it, the stop finishes, and then the
# start runs. Two things must be true of the answer, and they are two different
# cells:
#
#   a. it must not come before the start it describes -- "ok" while the unit is
#      still stopping was a promise made on behalf of an attempt that had not
#      been made, and the queued start can still fail on its own gate;
#   b. if a stop arrives after the request, the request is cancelled, and the
#      answer has to say that rather than report the stop as a success.
"$ctl" --socket="$ctl_sock" start patient.service >/dev/null 2>&1 ||
    fail "starting patient failed"
wait_state "patient.service=started"
"$ctl" --socket="$ctl_sock" stop patient.service >/dev/null 2>&1 ||
    fail "stopping patient failed"
wait_state "patient.service=stopping"
# Synchronous on purpose: this call is the wait. If it returned before the
# queued start landed, the list right behind it would still say `stopping`.
"$ctl" --socket="$ctl_sock" start patient.service >/dev/null 2>&1 ||
    fail "the start behind a stop never landed"
"$ctl" --socket="$ctl_sock" list >"$wrk/list" 2>&1 || fail "list failed"
grep -q "patient.service=started" "$wrk/list" ||
    fail "the reply came before the unit was up: $(cat "$wrk/list")"

# b. the same request, cancelled by the stop that comes after it.
"$ctl" --socket="$ctl_sock" stop patient.service >/dev/null 2>&1 ||
    fail "stopping patient failed"
wait_state "patient.service=stopping"
"$ctl" --socket="$ctl_sock" start patient.service >"$wrk/queued" 2>&1 &
queued=$!
sleep 0.1
# The request is in the table and has not been attempted: that is what a job
# row is for, and its `why` is the same sentence `status` would give.
"$ctl" --socket="$ctl_sock" list-jobs >"$wrk/jobs" 2>&1 ||
    fail "list-jobs failed"
grep -q "verb=start unit=patient.service phase=queued" "$wrk/jobs" ||
    fail "a queued start is not a job: $(cat "$wrk/jobs")"
grep -q 'why="waiting for a stop to finish"' "$wrk/jobs" ||
    fail "a queued job did not say why: $(cat "$wrk/jobs")"
grep -q "age=[0-9]*ms" "$wrk/jobs" ||
    fail "a job did not say how long it has been waiting: $(cat "$wrk/jobs")"
grep -q "phase=queued park=[1-9][0-9]* " "$wrk/jobs" ||
    fail "a queued start did not name the park it is waiting on: $(cat "$wrk/jobs")"
"$ctl" --socket="$ctl_sock" stop patient.service >/dev/null 2>&1 || true
if wait "$queued"; then
    fail "a queued start cancelled by a stop was answered ok: $(cat "$wrk/queued")"
fi
grep -q "cancelled by a stop" "$wrk/queued" ||
    fail "a cancelled start reported something else: $(cat "$wrk/queued")"
wait_state "patient.service=stopped"
# Answered means gone: a job row is a request still owed, not a history. With
# no rows there is no DATA line, so the word arrives on stdout beside it.
"$ctl" --socket="$ctl_sock" list-jobs >"$wrk/jobs" 2>&1 ||
    fail "list-jobs failed"
grep -qx "no jobs" "$wrk/jobs" ||
    fail "a job outlived its answer: $(cat "$wrk/jobs")"


# c. the same request again, this time cancelled by an operator. Two clients
#    queue behind one stop, because that is what a park is: one stop buys one
#    start, so both are waiting on the same thing, and taking it away has to
#    take it away for both -- answering one and leaving the other to wait for a
#    start nobody will run would hang it.
"$ctl" --socket="$ctl_sock" start patient.service >/dev/null 2>&1 ||
    fail "starting patient failed"
wait_state "patient.service=started"
"$ctl" --socket="$ctl_sock" stop patient.service >/dev/null 2>&1 ||
    fail "stopping patient failed"
wait_state "patient.service=stopping"
"$ctl" --socket="$ctl_sock" start patient.service >"$wrk/q1" 2>&1 & q1=$!
"$ctl" --socket="$ctl_sock" start patient.service >"$wrk/q2" 2>&1 & q2=$!
sleep 0.1
"$ctl" --socket="$ctl_sock" list-jobs >"$wrk/jobs" 2>&1 || fail "list-jobs failed"
job=$(sed -n 's/^JOB id=\([0-9]*\) verb=start unit=patient.service phase=queued.*/\1/p' \
    "$wrk/jobs" | head -1)
[ -n "$job" ] || fail "no queued job to cancel: $(cat "$wrk/jobs")"
[ "$(grep -c 'unit=patient.service phase=queued' "$wrk/jobs")" -eq 2 ] ||
    fail "two clients on one park are not two jobs: $(cat "$wrk/jobs")"
# Two requests, one park: that is what makes cancelling one of them a decision
# about the other, and it is visible from outside instead of being a property
# of the code. A park number per row would be two intents, and the stop would
# owe two starts.
parks=$(sed -n 's/.*unit=patient.service phase=queued park=\([0-9]*\) .*/\1/p' \
    "$wrk/jobs" | sort -u)
[ "$(printf '%s\n' "$parks" | wc -l)" -eq 1 ] ||
    fail "two clients on one park named $(printf '%s ' $parks)parks: $(cat "$wrk/jobs")"
"$ctl" --socket="$ctl_sock" cancel "$job" >"$wrk/cancel" 2>&1 ||
    fail "cancel failed: $(cat "$wrk/cancel")"
grep -q "job $job cancelled" "$wrk/cancel" ||
    fail "cancel did not say what it cancelled: $(cat "$wrk/cancel")"
if await "$q1" "a job that was cancelled"; then
    fail "a cancelled start was answered ok: $(cat "$wrk/q1")"
fi
grep -q "the request was cancelled" "$wrk/q1" ||
    fail "a cancelled start reported something else: $(cat "$wrk/q1")"
if await "$q2" "the second waiter on the same park"; then
    fail "a start nobody will run was answered ok: $(cat "$wrk/q2")"
fi
grep -q "the request was cancelled" "$wrk/q2" ||
    fail "the second waiter on one park reported something else: $(cat "$wrk/q2")"
wait_state "patient.service=stopped"
# The park is gone, not postponed: a stop still running when its park was taken
# must not leave a start behind it.
sleep 0.3
"$ctl" --socket="$ctl_sock" list >"$wrk/list" 2>&1 || fail "list failed"
if grep -q "patient.service=started" "$wrk/list"; then
    fail "a cancelled start ran anyway: $(cat "$wrk/list")"
fi
"$ctl" --socket="$ctl_sock" list-jobs >"$wrk/jobs" 2>&1 || fail "list-jobs failed"
grep -qx "no jobs" "$wrk/jobs" ||
    fail "a job outlived its answer: $(cat "$wrk/jobs")"


# d. the park is withdrawn even when the stop only *joins* a RunStop= that is
#    already running. The join returns early -- there is no second command to
#    spawn -- and if that early return came before the park was cleared, the
#    cleanup would finish and `after_stop()` would run the start nobody wanted
#    any more: the client was told its request was cancelled, and the unit came
#    up anyway.
"$ctl" --socket="$ctl_sock" start cleaner.service >/dev/null 2>&1 ||
    fail "starting cleaner failed"
wait_state "cleaner.service=started"
"$ctl" --socket="$ctl_sock" stop cleaner.service >/dev/null 2>&1 ||
    fail "stopping cleaner failed"
# Into the RunStop= window: the main process is signalled and gone, the cleanup
# child is what is running now. Waited for from the outside, because `stop_pid`
# is the manager's business.
sleep 0.3
"$ctl" --socket="$ctl_sock" start cleaner.service >"$wrk/d-start" 2>&1 & d_start=$!
sleep 0.1
"$ctl" --socket="$ctl_sock" list-jobs >"$wrk/jobs" 2>&1 || fail "list-jobs failed"
job=$(sed -n 's/^JOB id=\([0-9]*\) verb=start unit=cleaner.service phase=queued.*/\1/p' \
    "$wrk/jobs" | head -1)
[ -n "$job" ] || fail "no queued start behind a running cleanup: $(cat "$wrk/jobs")"
# The stop is joined here, not performed: this is the request behind the park.
"$ctl" --socket="$ctl_sock" stop cleaner.service >/dev/null 2>&1 || true
"$ctl" --socket="$ctl_sock" cancel "$job" >"$wrk/d-cancel" 2>&1 ||
    fail "cancel behind a running cleanup failed: $(cat "$wrk/d-cancel")"
if await "$d_start" "a job cancelled behind a running cleanup"; then
    fail "a start withdrawn behind a cleanup was answered ok: $(cat "$wrk/d-start")"
fi
grep -q "the request was cancelled" "$wrk/d-start" ||
    fail "a start withdrawn behind a cleanup said '$(cat "$wrk/d-start")'"
wait_state "cleaner.service=stopped"
sleep 0.4
"$ctl" --socket="$ctl_sock" list >"$wrk/list" 2>&1 || fail "list failed"
if grep -q "cleaner.service=started" "$wrk/list"; then
    fail "a stop started the unit it withdrew the start for: $(cat "$wrk/list")"
fi

echo "stop-restart: ok"
