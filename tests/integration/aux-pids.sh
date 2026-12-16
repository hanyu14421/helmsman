#!/bin/sh
# Every child a unit can own, audited from the outside.
#
# A unit owns five kinds of process: the service itself, and the four commands
# that bracket it (ExecStartPre, ExecStartPost, ExecStop, ExecStopPost). Each
# needs a cancel path -- a second stop, and a forced shutdown -- and each cancel
# path has to leave nothing running behind it. These tests are the ones that
# notice when one of the five is forgotten.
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

mgr_start() {
    name=$1
    units=$wrk/$name-units
    sock=$wrk/$name.sock
    mkdir -p "$units"
    : >"$wrk/$name.log"
    "$bin" --allow-non-pid1 --unit-dir="$units" --control="$sock" \
        >"$wrk/$name.log" 2>&1 &
    mgr=$!
    i=0
    while [ ! -S "$sock" ]; do
        i=$((i + 1))
        [ "$i" -gt 100 ] && fail "the control socket never appeared ($name)"
        sleep 0.05
    done
    log=$wrk/$name.log
}

wait_file() {
    file=$1
    i=0
    while [ ! -s "$file" ]; do
        i=$((i + 1))
        [ "$i" -gt 200 ] && fail "no pid in $file"
        sleep 0.05
    done
}

wait_gone() {
    pid=$1
    why=$2
    i=0
    while kill -0 "$pid" 2>/dev/null; do
        i=$((i + 1))
        [ "$i" -gt 200 ] && fail "$why: pid $pid is still alive"
        sleep 0.05
    done
}

wait_mgr_exit() {
    i=0
    while kill -0 "$mgr" 2>/dev/null; do
        i=$((i + 1))
        [ "$i" -gt 300 ] && fail "the manager did not exit"
        sleep 0.05
    done
    wait "$mgr" || fail "the manager did not exit cleanly"
    mgr=""
}

state_of() {
    "$ctl" --socket="$sock" list >"$wrk/list" 2>&1 || fail "list failed"
    grep -o "$1=[a-z]*" "$wrk/list" | head -n 1 | cut -d= -f2
}

wait_state() {
    want=$1
    i=0
    while :; do
        [ "$(state_of "$want")" = "$2" ] && return 0
        i=$((i + 1))
        [ "$i" -gt 200 ] && fail "$want never reached $2: $(cat "$wrk/list")"
        sleep 0.05
    done
}

# A stop that ran out of budget ends as "failed/timed-out", which is a truthful
# answer and a different word from a clean stop: accept either.
wait_state_any() {
    name=$1
    shift
    i=0
    while :; do
        now=$(state_of "$name")
        for w in "$@"; do
            if [ "$now" = "$w" ]; then
                return 0
            fi
        done
        i=$((i + 1))
        [ "$i" -gt 200 ] && fail "$name never reached $*: $(cat "$wrk/list")"
        sleep 0.05
    done
}

# --- 1. a second stop joins the ExecStop= that is already running -----------
# Two shutdown scripts on one service is not a slower stop, it is two programs
# editing the same files -- and the pid of the first one is forgotten, so its
# exit is reaped as an unknown child.
mkdir -p "$wrk/stoponce-units"
cat >"$wrk/stoponce-units/once.service" <<UNIT
[Service]
Type=simple
ExecStart=/bin/sh -c 'trap "exit 0" TERM; while :; do sleep 1; done'
ExecStop=/bin/sh -c 'echo x >>$wrk/stops; echo \$\$ >>$wrk/stoppids; exec sleep 0.4'
TimeoutStopSec=5s
UNIT
mgr_start stoponce
"$ctl" --socket="$sock" start once.service >/dev/null 2>&1 ||
    fail "could not start once.service"
wait_state once.service started
"$ctl" --socket="$sock" stop once.service >/dev/null 2>&1 &
sleep 0.1
"$ctl" --socket="$sock" stop once.service >/dev/null 2>&1 ||
    fail "the second stop was refused"
wait_state once.service stopped
[ "$(wc -l <"$wrk/stops")" -eq 1 ] ||
    fail "the second stop spawned another ExecStop: $(cat "$wrk/stops")"
# The ExecStop= command's own pid must never be reported as a stranger. Since
# the manager became a child subreaper every unattributed child is adopted
# rather than unknown, so the check names the pid and both messages: a
# forgotten command would now arrive as "adopted process" and this would still
# catch it.
wait_file "$wrk/stoppids"
stop_pid=$(head -1 "$wrk/stoppids")
[ -n "$stop_pid" ] || fail "the ExecStop= command wrote no pid"
grep -qE "(reaped unknown child|adopted process) $stop_pid\b" "$log" &&
    fail "an ExecStop pid ($stop_pid) was forgotten"
kill -TERM "$mgr" 2>/dev/null || true
wait "$mgr" 2>/dev/null || true
mgr=""
# --- 2. a forced shutdown ends an ExecStartPre= that is holding the start ----
mkdir -p "$wrk/forcepre-units"
cat >"$wrk/forcepre-units/slowpre.service" <<UNIT
[Service]
Type=oneshot
ExecStartPre=/bin/sh -c 'echo \$\$ >$wrk/pre.pid; exec sleep 30'
ExecStart=/bin/true
UNIT
mgr_start forcepre
"$ctl" --socket="$sock" start slowpre.service >/dev/null 2>&1 ||
    fail "could not start slowpre.service"
wait_file "$wrk/pre.pid"
pre=$(cat "$wrk/pre.pid")
"$rt" "$mgr" 14 || fail "could not send the immediate poweroff signal"
wait_mgr_exit
wait_gone "$pre" "ExecStartPre"

# --- 3. and an ExecStartPost= that is holding a oneshot's start ------------
mkdir -p "$wrk/forcepost-units"
cat >"$wrk/forcepost-units/slowpost.service" <<UNIT
[Service]
Type=oneshot
ExecStart=/bin/true
ExecStartPost=/bin/sh -c 'echo \$\$ >$wrk/post.pid; exec sleep 30'
UNIT
mgr_start forcepost
"$ctl" --socket="$sock" start slowpost.service >/dev/null 2>&1 ||
    fail "could not start slowpost.service"
wait_file "$wrk/post.pid"
post=$(cat "$wrk/post.pid")
"$rt" "$mgr" 14 || fail "could not send the immediate poweroff signal"
wait_mgr_exit
wait_gone "$post" "ExecStartPost"

# --- 4. and an ExecStopPost= that is the only thing still running ----------
mkdir -p "$wrk/forceclean-units"
cat >"$wrk/forceclean-units/cleany.service" <<UNIT
[Service]
Type=simple
ExecStart=/bin/sh -c 'trap "exit 0" TERM; while :; do sleep 1; done'
ExecStopPost=/bin/sh -c 'echo \$\$ >$wrk/clean.pid; exec sleep 30'
TimeoutStopSec=5s
UNIT
mgr_start forceclean
"$ctl" --socket="$sock" start cleany.service >/dev/null 2>&1 ||
    fail "could not start cleany.service"
wait_state cleany.service started
"$ctl" --socket="$sock" stop cleany.service >/dev/null 2>&1 ||
    fail "could not stop cleany.service"
wait_file "$wrk/clean.pid"
clean=$(cat "$wrk/clean.pid")
"$rt" "$mgr" 14 || fail "could not send the immediate poweroff signal"
wait_mgr_exit
wait_gone "$clean" "ExecStopPost"

# --- 5. a cleanup that never returns does not hold the machine hostage ------
# Nothing waits for ExecStopPost=, which is why nothing else will end it: if it
# hangs, "settled" never comes true and the machine never powers off. Its
# budget is the unit's TimeoutStopSec=.
mkdir -p "$wrk/hangclean-units"
cat >"$wrk/hangclean-units/hang.service" <<UNIT
[Service]
Type=simple
ExecStart=/bin/sh -c 'trap "exit 0" TERM; while :; do sleep 1; done'
ExecStopPost=/bin/sh -c 'echo \$\$ >$wrk/hang.pid; exec sleep 30'
TimeoutStopSec=1s
UNIT
mgr_start hangclean
"$ctl" --socket="$sock" start hang.service >/dev/null 2>&1 ||
    fail "could not start hang.service"
wait_state hang.service started
"$ctl" --socket="$sock" stop hang.service >/dev/null 2>&1 ||
    fail "could not stop hang.service"
wait_file "$wrk/hang.pid"
hang=$(cat "$wrk/hang.pid")
# A plain shutdown now: the service is stopped, the cleanup is the only thing
# left, and it must not be able to keep the manager alive.
before=$(date +%s)
kill -TERM "$mgr"
wait_mgr_exit
after=$(date +%s)
[ $((after - before)) -lt 15 ] ||
    fail "the manager waited $((after - before))s for a hung cleanup"
wait_gone "$hang" "ExecStopPost after its budget"
grep -q "ExecStopPost still running" "$log" ||
    fail "the hung cleanup was not ended by its budget"

# --- 6. the stop budget is a total, not a delay each step may renew -------
# ExecStop= and the SIGTERM wait are two steps of one stop, and TimeoutStopSec=
# is what the author gave that stop. A shutdown script that spends all of it
# leaves the process nothing: the answer is SIGKILL then, not a second budget.
mkdir -p "$wrk/budget-units"
cat >"$wrk/budget-units/slowstop.service" <<UNIT
[Service]
Type=simple
ExecStart=/bin/sh -c 'trap "" TERM; while :; do sleep 1; done'
# Deliberately longer than the budget: a script that finishes right at the
# deadline makes this case a race with the timer, and on a fast machine the
# script wins and the timeout never fires.
ExecStop=/bin/sh -c 'exec sleep 6'
TimeoutStopSec=3s
UNIT
mgr_start budget
"$ctl" --socket="$sock" start slowstop.service >/dev/null 2>&1 ||
    fail "could not start slowstop.service"
wait_state slowstop.service started
"$ctl" --socket="$sock" stop slowstop.service >/dev/null 2>&1 ||
    fail "could not stop slowstop.service"
# Wait for the budget to run out on the script, then give the process a second
# of wall clock: if it is still stopping a second later, the wait it is in was
# given a fresh budget, which is what this case is about. Elapsed seconds are
# no good here -- a stop that legitimately took 4.2s can read as 5 across a
# second boundary, and the machine running this may be busy.
i=0
while ! grep -q "ExecStop still running" "$log"; do
    i=$((i + 1))
    [ "$i" -gt 200 ] && fail "the stop budget never ran out on ExecStop"
    sleep 0.05
done
sleep 1
[ "$(state_of slowstop.service)" != stopping ] ||
    fail "the steps of the stop were given the budget again"
wait_state_any slowstop.service stopped failed
kill -TERM "$mgr" 2>/dev/null || true
wait "$mgr" 2>/dev/null || true
mgr=""

# --- 7. TimeoutStopSec=0 means "no deadline", not "immediately" -----------
# A zero that turns into arming a timer for now is the worst reading of the
# same character: the shutdown script is killed before it runs and the service
# is escalated as if it had ignored a SIGTERM it never received.
mkdir -p "$wrk/zero-units"
cat >"$wrk/zero-units/patient.service" <<UNIT
[Service]
Type=simple
ExecStart=/bin/sh -c 'trap "" TERM; while :; do sleep 1; done'
ExecStop=/bin/sh -c 'sleep 1; : >$wrk/ran'
TimeoutStopSec=0
UNIT
mgr_start zero
"$ctl" --socket="$sock" start patient.service >/dev/null 2>&1 ||
    fail "could not start patient.service"
wait_state patient.service started
"$ctl" --socket="$sock" stop patient.service >/dev/null 2>&1 ||
    fail "could not stop patient.service"
sleep 1.5
[ -e "$wrk/ran" ] ||
    fail "TimeoutStopSec=0 killed ExecStop instead of waiting for it"
"$rt" "$mgr" 14 || fail "could not send the immediate poweroff signal"
wait_mgr_exit

# --- 8. the cleanup shares that budget, it does not get a second copy ------
# ExecStopPost= is the last step of the same window: a stop whose ExecStop=
# already spent most of TimeoutStopSec= leaves the cleanup a little, not all
# of it again. 4s budget, 3s shutdown script, a cleanup that would run 30s:
# the machine must be done in about 4s, not 7.
#
# The service dies on SIGTERM immediately, and that is part of the case rather
# than decoration: a shell that traps TERM exits at the end of its current
# `sleep 1`, and on a slow machine that second is the whole remainder of the
# budget. When it was written with a trapping shell, the cleanup started with
# nothing left and was killed before it could write its pid -- the case then
# failed on the pid file while the manager was behaving exactly as designed.
mkdir -p "$wrk/share-units"
cat >"$wrk/share-units/share.service" <<UNIT
[Service]
Type=simple
ExecStart=/bin/sh -c 'exec sleep 1000'
ExecStop=/bin/sh -c 'sleep 3'
ExecStopPost=/bin/sh -c 'echo \$\$ >$wrk/share.pid; exec sleep 30'
TimeoutStopSec=4s
UNIT
mgr_start share
"$ctl" --socket="$sock" start share.service >/dev/null 2>&1 ||
    fail "could not start share.service"
wait_state share.service started
before=$(date +%s)
"$ctl" --socket="$sock" stop share.service >/dev/null 2>&1 ||
    fail "could not stop share.service"
wait_file "$wrk/share.pid"
wait_gone "$(cat "$wrk/share.pid")" "ExecStopPost after the stop's budget"
after=$(date +%s)
# About 4s when the cleanup shares the window; about 7 if it is handed a
# second copy of TimeoutStopSec= after the 3s shutdown script.
[ $((after - before)) -lt 6 ] ||
    fail "the cleanup ran on its own $((after - before))s budget, not the stop's"
grep -q "ExecStopPost still running" "$log" ||
    fail "the cleanup outlived the stop budget"

echo "aux-pids: ok"
