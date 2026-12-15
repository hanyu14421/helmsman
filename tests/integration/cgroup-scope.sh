#!/bin/sh
# The per-service scope, as far as it can be tested without a delegated
# hierarchy.
#
# A real cgroup cannot be made here: this machine's /sys/fs/cgroup is mounted
# read-only, and a container that did not delegate the cgroup hierarchy has
# nowhere to put one. HELMSMAN_CGROUP_ROOT points the manager at an ordinary
# directory instead, where mkdir works and cgroup.procs is a plain file -- so
# what runs is the manager's half of the contract: the path it picks for a unit,
# the child that joins by writing its own pid, and the release that consults the
# scope before removing it.
#
# The kernel's half -- that writes to cgroup.procs really move a process -- is
# the kernel's, and is not claimed here.
set -eu

bin=$1
ctl=$2
wrk=$(mktemp -d)
mgr=""
strays=""
cleanup() {
    [ -n "$mgr" ] && kill "$mgr" 2>/dev/null || true
    for p in $strays; do kill "$p" 2>/dev/null || true; done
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
cg=$wrk/cg
mkdir -p "$units" "$cg"

# A directory the kernel would have made, with the files the manager reads:
# cgroup.procs is where the child writes itself, and cgroup.events answers "is
# the subtree empty". `populated 1` is a directory somebody is still inside.
stub() {
    mkdir -p "$cg/$1"
    : >"$cg/$1/cgroup.procs"
    echo "populated $2" >"$cg/$1/cgroup.events"
}

# Says it is empty: an earlier stop got everything out, so this one may reuse it.
stub demo.service 0
# Says it is not: whatever is inside predates this start.
stub stubborn.service 1
# The next generation, free for the taking once the base name is refused.
stub stubborn.service.1 0
# cgroup.procs is a directory instead of a file, so the child's write cannot
# land: the join fails after the manager has already promised a scope.
mkdir -p "$cg/ghost.service/cgroup.procs"
echo "populated 0" >"$cg/ghost.service/cgroup.events"
# Says it is populated, then stops saying so 20ms later: what the kernel does
# between delivering SIGKILL and a task actually leaving.
stub patient.service 0
# Says it is populated and then makes its process list unreadable.
stub unreadable.service 0
stub done.service 0
# Has cgroup.kill, and ignores SIGTERM: the only way to end it is the upgrade.
# The file is made with the stub, before the manager starts, because have_kill
# is read when the scope is opened -- and in this harness the scope is opened
# during the manager's own startup, which starts everything it loaded. Made any
# later, the flag would already be false and this case would pass or fail for
# the wrong reason. A fake file can lie in one way: writing "1" ends nothing.
# That is why the assertion is about the write, not about the process going
# away.
stub hardcase.service 0
: >"$cg/hardcase.service/cgroup.kill"
# Ends by itself and leaves a child behind: release runs from a crash, not from
# a stop, and the wait must still be there.
stub crash.service 0
: >"$cg/crash.service/cgroup.kill"
# Two names that one lossy transliteration would have merged into one.
stub 'a%3ab.service' 0
stub a_b.service 0

while :; do :; done &
strays="$!"

cat >"$units/demo.service" <<UNIT
[Service]
Type=simple
ExecStart=/bin/sh -c 'while :; do :; done'
UNIT

cat >"$units/stubborn.service" <<UNIT
[Service]
Type=simple
TimeoutStopSec=5s
ExecStart=/bin/sh -c 'while :; do :; done'
UNIT

cat >"$units/ghost.service" <<UNIT
[Service]
Type=simple
KillMode=control-group
TimeoutStopSec=5s
ExecStart=/bin/sh -c 'echo \$\$ > $wrk/ghost.pid; exec sleep 300'
UNIT

cat >"$units/patient.service" <<UNIT
[Service]
Type=simple
KillMode=control-group
TimeoutStopSec=5s
ExecStart=/bin/sh -c 'while :; do :; done'
UNIT

cat >"$units/unreadable.service" <<UNIT
[Service]
Type=simple
TimeoutStopSec=5s
ExecStart=/bin/sh -c 'while :; do :; done'
UNIT

# Gone before anyone could look: a stop has nothing to ask about it, and asking
# anyway is how a /bin/true oneshot used to be reported as a failed join.
cat >"$units/done.service" <<UNIT
[Service]
Type=oneshot
RemainAfterExit=no
ExecStart=/bin/true
UNIT

cat >"$units/hardcase.service" <<UNIT
[Service]
Type=simple
KillMode=control-group
TimeoutStopSec=200ms
ExecStart=/bin/sh -c 'echo \$\$ > $wrk/hardcase.pid; trap "" TERM; while :; do sleep 0.05; done'
UNIT

cat >"$units/crash.service" <<UNIT
[Service]
Type=simple
KillMode=control-group
TimeoutStopSec=1s
ExecStart=/bin/sh -c 'sleep 301 & while [ ! -f $wrk/crash.go ]; do sleep 0.02; done'
UNIT

cat >"$units/a:b.service" <<UNIT
[Service]
Type=simple
ExecStart=/bin/sh -c 'while :; do :; done'
UNIT

cat >"$units/a_b.service" <<UNIT
[Service]
Type=simple
ExecStart=/bin/sh -c 'while :; do :; done'
UNIT

ctl_sock=$wrk/control
HELMSMAN_CGROUP_ROOT="$cg" "$bin" --allow-non-pid1 --unit-dir="$units" \
    --control="$ctl_sock" >"$wrk/mgr.log" 2>&1 &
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

start() {
    "$ctl" --socket="$ctl_sock" start "$1" >/dev/null 2>&1 ||
        fail "starting $1 failed"
    wait_state "$1=started"
}

stop() {
    "$ctl" --socket="$ctl_sock" stop "$1" >/dev/null 2>&1 ||
        fail "stopping $1 failed"
}

# A process that is alive and outside the unit, standing in for something the
# service left behind. Its pid is written the way the kernel would list it.
sleep 300 &
leftover=$!
strays="$strays $leftover"
echo "$leftover" >"$cg/stubborn.service/cgroup.procs"

# --- an empty leftover is reused ------------------------------------------
start demo.service

joined=$(cat "$cg/demo.service/cgroup.procs" 2>/dev/null || true)
[ -n "$joined" ] || fail "the service never joined its scope"
case $joined in
*[!0-9]*) fail "the scope holds something that is not a pid: $joined" ;;
esac
[ "$joined" != "$$" ] && [ "$joined" != "$mgr" ] ||
    fail "the manager put itself in the unit's scope"
kill -0 "$joined" 2>/dev/null ||
    fail "the pid in the scope ($joined) is not the running service"

stop demo.service
wait_state "demo.service=stopped"

grep -q "service demo.service: .*outlived the stop" "$wrk/mgr.log" &&
    fail "an empty scope was reported as holding something"

# --- a populated leftover is refused, the next name is used ----------------
start stubborn.service

gen=$(cat "$cg/stubborn.service.1/cgroup.procs" 2>/dev/null || true)
[ -n "$gen" ] || fail "the next generation never joined $cg/stubborn.service.1"
[ "$gen" != "$leftover" ] ||
    fail "the new generation adopted the directory of an older one"
grep -q "^$leftover\$" "$cg/stubborn.service/cgroup.procs" ||
    fail "the old generation's directory was emptied"
grep -q "stubborn.service: .*still held by an earlier generation" \
    "$wrk/mgr.log" ||
    fail "the refused directory was not named: $(cat "$wrk/mgr.log")"

stop stubborn.service
wait_state "stubborn.service=stopped"

# A stub directory cannot be rmdir'd -- the files standing in for the kernel's
# are real files -- so "the release ran and found nothing" is what is checked:
# a generation that reported stragglers would have said so.
grep -q "stubborn.service: .*outlived the stop" "$wrk/mgr.log" &&
    fail "an empty generation was reported as holding something"
[ -d "$cg/stubborn.service" ] ||
    fail "the old generation's directory was removed by the new one's stop"
grep -q "^$leftover\$" "$cg/stubborn.service/cgroup.procs" ||
    fail "the new generation's stop cleaned out the old directory"
kill -0 "$leftover" 2>/dev/null ||
    fail "the new generation's stop killed what was not its own"

# --- a join that failed must not make the stop a no-op --------------------
start ghost.service

i=0
while [ ! -f "$wrk/ghost.pid" ]; do
    i=$((i + 1))
    [ "$i" -gt 100 ] && fail "the service never ran"
    sleep 0.05
done
ghost=$(cat "$wrk/ghost.pid")

stop ghost.service
wait_state "ghost.service=stopped"

# The warning belongs to the stop that needed the answer, so it is looked for
# after one.
grep -q "ghost.service: .*does not hold this process" "$wrk/mgr.log" ||
    fail "a service that never joined its scope was reported as in it"

i=0
while kill -0 "$ghost" 2>/dev/null; do
    i=$((i + 1))
    [ "$i" -gt 100 ] && fail "the stop did not reach a service outside its scope"
    sleep 0.05
done

# --- a service that is already over is not a failed join -----------------
# Not start(): that waits for "started", which a /bin/true oneshot never is.
"$ctl" --socket="$ctl_sock" start done.service >/dev/null 2>&1 ||
    fail "starting a oneshot failed"
sleep 0.3
grep -q "done.service: .*does not hold this process" "$wrk/mgr.log" &&
    fail "a oneshot that finished was reported as a scope that does not hold it"

# --- SIGKILL goes through cgroup.kill, not a walk over a list ------------
# A list is read and then signalled pid by pid; anything forked in between is
# never named. cgroup.kill is one write and the kernel does the walking, so the
# upgrade must use it -- a unit that ignores SIGTERM is the case that can tell
# the two apart, because only one of them leaves the file written.
start hardcase.service
i=0
while [ ! -f "$wrk/hardcase.pid" ]; do
    i=$((i + 1))
    [ "$i" -gt 100 ] && fail "the hard case never ran"
    sleep 0.05
done
hard=$(cat "$wrk/hardcase.pid")
echo "$hard" >>"$cg/hardcase.service/cgroup.procs"
"$ctl" --socket="$ctl_sock" stop hardcase.service >/dev/null 2>&1 &
sleep 0.8
[ "$(cat "$cg/hardcase.service/cgroup.kill")" = "1" ] ||
    fail "the SIGKILL upgrade walked a pid list instead of writing cgroup.kill"
# The stub does not end anything when that file is written, so the process is
# taken out by hand; the assertion above was the whole point of this case.
kill -9 "$hard" 2>/dev/null || true
sleep 0.2

# --- a crash with a leftover waits too -----------------------------------
# Four ends reach release, not just a requested stop: this one is the service
# exiting on its own while a child it started is still inside the scope. The
# wait has to be here as much as it is behind a stop, and the flipper is what
# makes the difference visible -- without the wait the answer is taken from the
# first read, which still says 1.
# The moment it ends is the test's to pick: the service spins until this file
# appears, so the arrival of the exit cannot race the stub being set.
# No start: the manager starts what it loads, and that instance is the one
# that ends. Its own exit is the test's to pick -- it spins until this file
# appears, so the exit cannot race the stub being set.
echo "populated 1" >"$cg/crash.service/cgroup.events"
# The wait budget is 40 x 5 ms (src/service/cgroup.c); the flip has to land
# well inside it, or a runner that is merely busy reports "outlived the stop"
# about a subtree that emptied a moment later.
( sleep 0.03; echo "populated 0" >"$cg/crash.service/cgroup.events" ) &
: >"$wrk/crash.go"
wait_state "crash.service=stopped"
grep -q "crash.service: .*outlived the stop" "$wrk/mgr.log" &&
    fail "a crashed service with a leftover was told it had left one behind"
strays="$strays $(pgrep -f 'sleep 301' || true)"

# --- a stop that is over is waited for, not declared over ---------------
start patient.service
echo "populated 1" >"$cg/patient.service/cgroup.events"
( sleep 0.01; echo "populated 0" >"$cg/patient.service/cgroup.events" ) &
stop patient.service
wait_state "patient.service=stopped"
grep -q "patient.service: .*outlived the stop" "$wrk/mgr.log" &&
    fail "a subtree that emptied during the wait was reported as holding processes"

# --- a list that cannot be read is not a leftover -------------------------
start unreadable.service
echo "populated 1" >"$cg/unreadable.service/cgroup.events"
rm -f "$cg/unreadable.service/cgroup.procs"
mkdir -p "$cg/unreadable.service/cgroup.procs"
stop unreadable.service
wait_state "unreadable.service=stopped"
grep -q "unreadable.service: .*outlived the stop" "$wrk/mgr.log" &&
    fail "an unreadable process list was reported as a process that outlived the stop"
grep -q "unreadable.service: could not read" "$wrk/mgr.log" ||
    fail "an unreadable process list was not reported at all"

# --- two names, two directories -------------------------------------------
start 'a:b.service'
start a_b.service

p1=$(cat "$cg/a%3ab.service/cgroup.procs" 2>/dev/null || true)
p2=$(cat "$cg/a_b.service/cgroup.procs" 2>/dev/null || true)
[ -n "$p1" ] && [ -n "$p2" ] ||
    fail "a name did not spell its own directory: '$p1' '$p2'"
[ "$p1" != "$p2" ] || fail "two units share one directory ($p1)"

stop 'a:b.service'
stop a_b.service

# --- the slice is this manager's to make ----------------------------------
# On a boot where helmsman is PID 1 nobody else has created it, so "the parent
# does not exist" must not be the permanent answer.
kill "$mgr" 2>/dev/null || true
wait "$mgr" 2>/dev/null || true
mgr=""

mkdir -p "$wrk/fresh"
HELMSMAN_CGROUP_ROOT="$wrk/fresh/slice" "$bin" --allow-non-pid1 \
    --unit-dir="$units" --control="$wrk/control2" >"$wrk/mgr2.log" 2>&1 &
mgr=$!

i=0
while [ ! -S "$wrk/control2" ]; do
    i=$((i + 1))
    [ "$i" -gt 100 ] && fail "the second manager never came up"
    sleep 0.05
done
"$ctl" --socket="$wrk/control2" start demo.service >/dev/null 2>&1 ||
    fail "starting a unit without a slice failed"
[ -d "$wrk/fresh/slice" ] || fail "the slice was not created: $(cat "$wrk/mgr2.log")"

echo "cgroup-scope: ok"
