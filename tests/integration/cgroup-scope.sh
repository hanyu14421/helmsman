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
stray=""
cleanup() {
    [ -n "$mgr" ] && kill "$mgr" 2>/dev/null || true
    [ -n "$stray" ] && kill "$stray" 2>/dev/null || true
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

# Two units, two directories made by hand, because the files the kernel would
# put inside are what the manager reads: cgroup.procs is where the child writes
# itself, and cgroup.events is what answers "is the subtree empty".
#
# demo.service says it is empty, so the release may remove it.
# stubborn.service says it is not, and holds a live pid, so the release must
# say so instead of pretending the unit took everything with it.
mkdir -p "$cg/demo.service" "$cg/stubborn.service"
: >"$cg/demo.service/cgroup.procs"
echo "populated 0" >"$cg/demo.service/cgroup.events"
: >"$cg/stubborn.service/cgroup.procs"
echo "populated 1" >"$cg/stubborn.service/cgroup.events"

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

# A process that is alive and outside the unit, standing in for something the
# service left behind. Its pid is written the way the kernel would list it.
sleep 300 &
stray=$!
echo "$stray" >"$cg/stubborn.service/cgroup.procs"

"$ctl" --socket="$ctl_sock" start demo.service >/dev/null 2>&1 ||
    fail "starting demo.service failed"
wait_state "demo.service=started"

# The child joined by writing its own pid: the file is the only place it could
# have done it, and the pid in it is alive and is not the manager.
joined=$(cat "$cg/demo.service/cgroup.procs" 2>/dev/null || true)
[ -n "$joined" ] || fail "the service never joined its scope"
case $joined in
*[!0-9]*) fail "the scope holds something that is not a pid: $joined" ;;
esac
[ "$joined" != "$$" ] && [ "$joined" != "$mgr" ] ||
    fail "the manager put itself in the unit's scope"
kill -0 "$joined" 2>/dev/null ||
    fail "the pid in the scope ($joined) is not the running service"

"$ctl" --socket="$ctl_sock" stop demo.service >/dev/null 2>&1 ||
    fail "stopping demo.service failed"
wait_state "demo.service=stopped"

grep -q "service demo.service: .*outlived the stop" "$wrk/mgr.log" &&
    fail "an empty scope was reported as holding something"

# Not empty: the release must not remove the directory, and must say what is in
# it rather than reporting a clean stop.
"$ctl" --socket="$ctl_sock" start stubborn.service >/dev/null 2>&1 ||
    fail "starting stubborn.service failed"
wait_state "stubborn.service=started"
"$ctl" --socket="$ctl_sock" stop stubborn.service >/dev/null 2>&1 ||
    fail "stopping stubborn.service failed"
wait_state "stubborn.service=stopped"

[ -d "$cg/stubborn.service" ] ||
    fail "a scope that still held a process was removed anyway"
grep -q "stubborn.service: .*outlived the stop" "$wrk/mgr.log" ||
    fail "the leftover in the scope was not reported: $(cat "$wrk/mgr.log")"

echo "cgroup-scope: ok"
