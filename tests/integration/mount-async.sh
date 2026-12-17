#!/bin/sh
# A .mount whose kernel call takes time -- which is the whole point of moving
# that call into a helper child. Until a mount can be slow, "PID 1 does not
# block" and "mounting is a state you can see" are claims about code, not about
# behaviour. DeviceWait= makes a mount slow on purpose: What= names a device
# that will never appear, so mount(2) says ENOENT and the child sleeps for the
# budget before giving up.
#
# What is asserted here, in the user's words (DESIGN 10.0.3):
#   1. the request enters `mounting`, and another client can read that state;
#   2. while that is true the manager answers other commands -- a blocked PID 1
#      would make the status below time out;
#   3. the answer still arrives, and it is the same one the immediate path would
#      give: `failed enoent`;
#   4. a client that goes away does not cancel the mount; only a stop does;
#   5. two clients waiting on the same unit both get an answer. One settle, two
#      waiters is the shape that a single-waiter sink loses: the first gets its
#      reply, the second is held forever, and the unit looks perfectly settled
#      the whole time.
#
# Runs in a private user+mount namespace like mount-unit.sh: no privilege, and
# the machine's mount table is never touched.
set -eu

if [ "${1:-}" != "--inside" ]; then
    if ! unshare -Urm true 2>/dev/null; then
        # 77: skipped, not passed. Exiting 0 here told CI that five mount
        # questions had been answered on a machine where none were asked.
        echo "SKIP mount-async: no unprivileged user+mount namespace" >&2
        exit 77
    fi
    exec unshare -Urm sh "$0" --inside "$@"
fi
shift

bin=$1
ctl=$2
wrk=$(mktemp -d)
units=$wrk/units
fast=$wrk/mnt/fast
slow=$wrk/mnt2/slow
mgr=""

escaper() {
    printf '%s' "$1" | sed 's|/|-|g'
}

fastname=$(escaper "${fast#/}")
slowname=$(escaper "${slow#/}")

cleanup() {
    [ -n "$mgr" ] && kill "$mgr" 2>/dev/null || true
    umount -l "$fast" 2>/dev/null || true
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

mkdir -p "$fast" "$slow" "$units"
cat >"$units/$fastname.mount" <<UNIT
[Mount]
What = tmpfs
Where = $fast
Type = tmpfs
UNIT
# The wait is the clock: mount(2) is refused at once with ENOENT, and the child
# spends the whole DeviceWait= budget before it says so.
cat >"$units/$slowname.mount" <<UNIT
[Mount]
What = /dev/helmsman-no-such-device
Where = $slow
Type = none
Options = bind
DeviceWait = 2s
UNIT

sock=$wrk/control
"$bin" --allow-non-pid1 --unit-dir="$units" --control="$sock" \
    >"$wrk/mgr.log" 2>&1 &
mgr=$!

i=0
while [ ! -S "$sock" ]; do
    i=$((i + 1))
    [ "$i" -gt 100 ] && fail "the control socket never appeared"
    sleep 0.05
done

# Waited for, not sampled: the state is entered by the request and left by the
# child, and this test can only observe the window in between.
wait_for_state() {
    unit=$1
    state=$2
    n=0
    while :; do
        line=$("$ctl" --socket="$sock" status "$unit" 2>&1) || true
        case $line in
        "$unit $state "*) return 0 ;;
        esac
        n=$((n + 1))
        [ "$n" -gt 200 ] && fail "$unit never reached '$state' (last: $line)"
        sleep 0.02
    done
}

# --- 1/2: a mount in flight, and a manager that still answers --------------
"$ctl" --socket="$sock" start "$slowname.mount" >"$wrk/slow.out" 2>&1 &
slowpid=$!

wait_for_state "$slowname.mount" "mounting"

# The child is inside its sleep now. A PID 1 that made this call itself would
# be unable to answer this at all; a second of budget is a wide margin over the
# milliseconds a reply costs.
timeout 1 "$ctl" --socket="$sock" status "$fastname.mount" >/dev/null 2>&1 ||
    fail "status did not answer while a mount was in flight"

# The request itself is visible too: `running`, because the attempt is in the
# helper and the answer belongs to it -- not `queued`, which is a request the
# unit has not tried yet.
"$ctl" --socket="$sock" list-jobs >"$wrk/jobs" 2>&1 ||
    fail "list-jobs did not answer while a mount was in flight"
grep -q "verb=start unit=$slowname.mount phase=running" "$wrk/jobs" ||
    fail "a mount in flight is not a running job: $(cat "$wrk/jobs")"
grep -q "age=[0-9]*ms" "$wrk/jobs" ||
    fail "a running job did not say how long it has been waiting"

# --- 3: the answer still arrives, in the words the immediate path uses ------
if wait "$slowpid"; then
    fail "a mount of a device that does not exist succeeded"
fi
case $(cat "$wrk/slow.out") in
*enoent*) ;;
*) fail "the failure was not named enoent: $(cat "$wrk/slow.out")" ;;
esac
wait_for_state "$slowname.mount" "failed"

# --- 4: the client leaving is not a cancellation ----------------------------
# The request is sent, the client is killed while the child is still inside its
# wait, and the unit must still settle on its own.
timeout 0.2 "$ctl" --socket="$sock" start "$slowname.mount" >/dev/null 2>&1 || true
sleep 0.1
# The client is gone and the job is not. A job that belonged to its connection
# would have vanished with it, and an operation nobody is watching would then
# have no record at all -- which is the difference between a reply and a job.
"$ctl" --socket="$sock" list-jobs >"$wrk/orphan" 2>&1 ||
    fail "list-jobs failed after a client left"
grep -q "verb=start unit=$slowname.mount phase=running" "$wrk/orphan" ||
    fail "a job vanished with its client: $(cat "$wrk/orphan")"
# And it says so: a job nobody will read the answer of is a different thing to
# an operator than one somebody is waiting on, and the row is where that shows.
grep -q "verb=start unit=$slowname.mount phase=running.* unattended$" "$wrk/orphan" ||
    fail "a job with nobody listening did not say so: $(cat "$wrk/orphan")"
grep -q "the client left, the job goes on" "$wrk/mgr.log" ||
    fail "the manager did not say the job outlived its listener"
n=0
while :; do
    line=$("$ctl" --socket="$sock" status "$slowname.mount" 2>&1) || true
    case $line in
    "$slowname.mount failed enoent "*) break ;;
    esac
    n=$((n + 1))
    [ "$n" -gt 200 ] && fail "the mount did not settle after its client left: $line"
    sleep 0.02
done
# And when it ended, it said so -- to the log, because there was nobody left to
# tell otherwise.
grep -q "start $slowname.mount result=failed reason=\"enoent\"" "$wrk/mgr.log" ||
    fail "the ended job left no outcome line: $(tail -5 "$wrk/mgr.log")"

# --- 5: two clients on one unit, one settling -------------------------------
# The start is in its DeviceWait= sleep; the stop arrives behind it and also has
# to wait, because the mount's child is still deciding whether there is
# anything to take down (DESIGN 10.5). When it settles, both connections are
# owed an answer -- and the settle sink fires once.
timeout 6 "$ctl" --socket="$sock" start "$slowname.mount" \
    >"$wrk/two-start.out" 2>&1 &
two_start=$!
wait_for_state "$slowname.mount" "mounting"
timeout 6 "$ctl" --socket="$sock" stop "$slowname.mount" \
    >"$wrk/two-stop.out" 2>&1 &
two_stop=$!

rc_start=0
rc_stop=0
wait "$two_start" || rc_start=$?
wait "$two_stop" || rc_stop=$?

# 124 is timeout(1): the client was still waiting when the clock ran out.
[ "$rc_start" -ne 124 ] ||
    fail "the start client was never answered (12s)"
[ "$rc_stop" -ne 124 ] ||
    fail "the stop client was never answered: one settle, two waiters"
# Both answers are the business one, not merely non-empty: a client that got a
# protocol error or half a line is as unanswered as one that got nothing, and
# "non-empty" said yes to all three. `ok` is what the immediate path answers
# for the same request, so the two waiters are owed exactly that.
# Nothing is mounted: the mount(2) in the helper was refused, and the stop
# behind the request was satisfied by that refusal. So the start is not a
# success and must not be answered `ok` -- the unit is not *failed* either,
# because the refusal is what the stop wanted, and "not failed" is exactly the
# shape that used to make this client read `ok` a moment after nothing mounted.
case $(cat "$wrk/two-start.out") in
*"cancelled by a stop"*) ;;
*)
    fail "the start client was answered '$(cat "$wrk/two-start.out")', not a cancellation"
    ;;
esac
[ "$(cat "$wrk/two-stop.out")" = ok ] ||
    fail "the stop client was answered '$(cat "$wrk/two-stop.out")', not ok"
# The stop was satisfied by the refusal, so the unit has to say so, and nothing
# may be mounted at the point.
wait_for_state "$slowname.mount" "unmounted"
if grep -qF " $slow " /proc/self/mountinfo; then
    fail "the unit settled unmounted with a mount still at $slow"
fi

# --- 6: cancelling a mount in flight ---------------------------------------
# The attempt is in the helper, so there is nothing to undo and only a stop to
# ask for: `cancel` says which of the two it did, the client's request says it
# was cancelled rather than reporting the mount's verdict as its own, and the
# unit still settles -- a cancelled request is not a skipped mount.
timeout 6 "$ctl" --socket="$sock" start "$slowname.mount" >"$wrk/c6.out" 2>&1 &
c6=$!
wait_for_state "$slowname.mount" "mounting"
"$ctl" --socket="$sock" list-jobs >"$wrk/c6-jobs" 2>&1 ||
    fail "list-jobs did not answer while a mount was in flight"
job=$(sed -n "s/^JOB id=\([0-9]*\) verb=start unit=$slowname.mount phase=running.*/\1/p" \
    "$wrk/c6-jobs" | head -1)
[ -n "$job" ] || fail "no running job to cancel: $(cat "$wrk/c6-jobs")"
"$ctl" --socket="$sock" cancel "$job" >"$wrk/c6-cancel" 2>&1 ||
    fail "cancel failed: $(cat "$wrk/c6-cancel")"
grep -q "job $job cancelled" "$wrk/c6-cancel" ||
    fail "cancel did not say what it cancelled: $(cat "$wrk/c6-cancel")"
if wait "$c6"; then
    fail "a cancelled mount start was answered ok: $(cat "$wrk/c6.out")"
fi
grep -q "the request was cancelled" "$wrk/c6.out" ||
    fail "a cancelled mount start reported '$(cat "$wrk/c6.out")'"
wait_for_state "$slowname.mount" "unmounted"
if grep -qF " $slow " /proc/self/mountinfo; then
    fail "a cancelled mount was left at $slow"
fi
# Two refusals, because both would be accepted by a lookup that only asks
# "did the number parse": nobody was handed this one, and a stop is not a
# thing to cancel -- it has already been asked for.
if "$ctl" --socket="$sock" cancel 999999 >"$wrk/c6-none" 2>&1; then
    fail "cancel of a number nobody handed out was accepted"
fi
grep -q "no such job" "$wrk/c6-none" ||
    fail "cancel of an unknown number said '$(cat "$wrk/c6-none")'"
# A stop that is itself waiting (the mount in front of it is still in the
# helper) is a job too, and the one job that cannot be cancelled: undoing a
# stop is starting again, which is a new request with its own number.
timeout 6 "$ctl" --socket="$sock" start "$slowname.mount" >"$wrk/c6b.out" 2>&1 &
c6b=$!
wait_for_state "$slowname.mount" "mounting"
timeout 6 "$ctl" --socket="$sock" stop "$slowname.mount" >"$wrk/c6-stop" 2>&1 &
c6s=$!
job=""
for _ in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19 20; do
    job=$("$ctl" --socket="$sock" list-jobs 2>&1 |
        sed -n "s/^JOB id=\([0-9]*\) verb=stop unit=$slowname.mount .*/\1/p" |
        head -1)
    [ -n "$job" ] && break
    sleep 0.02
done
[ -n "$job" ] || fail "a held stop is not a job"
if "$ctl" --socket="$sock" cancel "$job" >"$wrk/c6-nostop" 2>&1; then
    fail "a stop was cancelled"
fi
grep -q "is not cancelled" "$wrk/c6-nostop" ||
    fail "cancelling a stop said '$(cat "$wrk/c6-nostop")'"
wait "$c6b" || true
wait "$c6s" || true
wait_for_state "$slowname.mount" "unmounted"

# --- and the manager is still there, with a working mount -------------------
"$ctl" --socket="$sock" restart "$fastname.mount" >/dev/null 2>&1 ||
    fail "restart of a mount unit failed"
line=$("$ctl" --socket="$sock" status "$fastname.mount" 2>&1) ||
    fail "status after restart failed: $line"
case $line in
"$fastname.mount mounted ok "*) ;;
*) fail "after restart the unit said '$line'" ;;
esac
grep -qF " $fast " /proc/self/mountinfo ||
    fail "the restarted mount is not in mountinfo"

# --- a restart is still a restart while its start half is in the helper ------
# `restart` is a stop and then a start, and the job it holds is the client's
# request: a row that says `verb=start` names an operation nobody asked for and
# hides the one they did.
timeout 8 "$ctl" --socket="$sock" restart "$slowname.mount" >"$wrk/c7.out" 2>&1 &
c7=$!
row=""
for _ in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19 20; do
    row=$("$ctl" --socket="$sock" list-jobs 2>&1 |
        sed -n "s/^JOB \(id=[0-9]* verb=restart unit=$slowname.mount phase=running\).*/\1/p" |
        head -1)
    [ -n "$row" ] && break
    sleep 0.02
done
[ -n "$row" ] ||
    fail "a restart in its start half was listed as something else: $("$ctl" --socket="$sock" list-jobs 2>&1)"
wait "$c7" || true
# Its start half failed on the same missing path as every other attempt here,
# so the unit ends `failed` rather than `unmounted`: wait for it to stop moving.
line=""
for _ in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19 20; do
    line=$("$ctl" --socket="$sock" status "$slowname.mount" 2>&1)
    case $line in
    *" failed "* | *" unmounted "*) break ;;
    esac
    line=""
    sleep 0.02
done
[ -n "$line" ] || fail "the restarted slow mount is still moving: $(cat "$wrk/mgr.log" | tail -3)"

# --- an orphan the operator can still end ------------------------------------
# A job nobody is listening to is not one that cannot be refused: the number in
# `list-jobs` is the handle, and `cancel` goes through it exactly as it does
# for a client that is still sitting there.
timeout 0.2 "$ctl" --socket="$sock" start "$slowname.mount" >/dev/null 2>&1 || true
orphan=""
for _ in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19 20; do
    orphan=$("$ctl" --socket="$sock" list-jobs 2>&1 |
        sed -n "s/^JOB id=\([0-9]*\) verb=start unit=$slowname.mount .*unattended$/\1/p" |
        head -1)
    [ -n "$orphan" ] && break
    sleep 0.02
done
[ -n "$orphan" ] || fail "the orphan job never appeared: $("$ctl" --socket="$sock" list-jobs 2>&1)"
"$ctl" --socket="$sock" cancel "$orphan" >"$wrk/c8.out" 2>&1 ||
    fail "cancelling an orphan failed: $(cat "$wrk/c8.out")"
grep -q "job $orphan cancelled" "$wrk/c8.out" ||
    fail "cancel of an orphan said '$(cat "$wrk/c8.out")'"
wait_for_state "$slowname.mount" "unmounted"
if grep -qF " $slow " /proc/self/mountinfo; then
    fail "a cancelled orphan was left at $slow"
fi
grep -q "start $slowname.mount result=failed reason=\"the request was cancelled\"" "$wrk/mgr.log" ||
    fail "the orphan's outcome was not the cancellation: $(tail -4 "$wrk/mgr.log")"

echo "mount-async: ok"
