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

# --- 1. a second stop joins the ExecStop= that is already running -----------
# Two shutdown scripts on one service is not a slower stop, it is two programs
# editing the same files -- and the pid of the first one is forgotten, so its
# exit is reaped as an unknown child.
mkdir -p "$wrk/stoponce-units"
cat >"$wrk/stoponce-units/once.service" <<UNIT
[Service]
Type=simple
ExecStart=/bin/sh -c 'trap "exit 0" TERM; while :; do sleep 1; done'
ExecStop=/bin/sh -c 'echo x >>$wrk/stops; exec sleep 0.4'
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
grep -q "reaped unknown child" "$log" &&
    fail "an ExecStop pid was forgotten"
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

echo "aux-pids: ok"
