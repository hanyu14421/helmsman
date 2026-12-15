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
TimeoutStopSec=5s
ExecStart=/bin/sh -c 'echo \$\$ > $wrk/ghost.pid; exec sleep 300'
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

grep -q "ghost.service: did not join" "$wrk/mgr.log" ||
    fail "a service that never joined its scope was reported as in it"

stop ghost.service
wait_state "ghost.service=stopped"

i=0
while kill -0 "$ghost" 2>/dev/null; do
    i=$((i + 1))
    [ "$i" -gt 100 ] && fail "the stop did not reach a service outside its scope"
    sleep 0.05
done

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

echo "cgroup-scope: ok"
