#!/bin/sh
# A full job table, and what refusing the next request has to mean.
#
# The table holds HS_CTL_MAX_JOBS (32) jobs; connections are 8 and helper
# children are 8 (HS_HELPER_MAX), so the table can only fill through requests
# that do not need a helper: starts queued behind a stop, and jobs whose client
# left. That is not a corner case, it is the shape of a busy boot -- and it is
# what makes "the table is full" a state an operator can be in.
#
# What is asserted:
#   1. 31 starts queued behind one stop plus one mount in flight fill the table,
#      and every row says `unattended` because every client left;
#   2. the 33rd request is refused and the unit it named was never touched --
#      a refusal that leaves the operation running is not a refusal;
#   3. the refusal does not damage the table: the same 32 jobs, same numbers;
#   4. a slot freed by refusing one job is usable again, at once.
#
# Runs in a private user+mount namespace like mount-async: no privilege, and the
# machine's mount table is never touched.
set -eu

if [ "${1:-}" != "--inside" ]; then
    if ! unshare -Urm true 2>/dev/null; then
        echo "SKIP job-capacity: no unprivileged user+mount namespace" >&2
        exit 77
    fi
    exec unshare -Urm sh "$0" --inside "$@"
fi
shift

bin=$1
ctl=$2
wrk=$(mktemp -d)
units=$wrk/units
mgr=""
jobs_max=32

cleanup() {
    [ -n "$mgr" ] && kill "$mgr" 2>/dev/null || true
    rm -rf "$wrk"
}
trap cleanup EXIT

fail() {
    echo "FAIL: $*" >&2
    if [ -f "$wrk/mgr.log" ]; then
        echo "--- manager log ---" >&2
        tail -60 "$wrk/mgr.log" >&2
    fi
    exit 1
}

escaper() {
    printf '%s' "$1" | sed 's|/|-|g'
}

mkdir -p "$units"
# One unit that takes a long time to stop: its `stopping` window is where 31
# queued starts can pile up without a helper each.
cat >"$units/patient.service" <<UNIT
[Service]
Run = /bin/sleep 1000
RunStop = /bin/sh -c 'sleep 20'
TimeoutStopSec = 60s
AtBoot = no
UNIT
# And one mount in flight, to be the one job a number can end alone: a queued
# start belongs to its park, and cancelling it refuses all of them.
mnt=$wrk/mnt
mkdir -p "$mnt"
mntname=$(escaper "${mnt#/}")
cat >"$units/$mntname.mount" <<UNIT
[Mount]
What = /dev/helmsman-no-such-device
Where = $mnt
Type = none
Options = bind
DeviceWait = 8s
UNIT
# The unit that will be refused: no wait of any kind, so if the refusal is a
# lie the attempt is immediate and visible in its state.
cat >"$units/late.service" <<UNIT
[Service]
Run = /bin/false
AtBoot = no
UNIT

sock=$wrk/control
"$bin" --allow-non-pid1 --unit-dir="$units" --control="$sock" \
    >"$wrk/mgr.log" 2>&1 &
mgr=$!

n=0
while [ ! -S "$sock" ]; do
    n=$((n + 1))
    [ "$n" -gt 100 ] && fail "the control socket never appeared"
    sleep 0.05
done

wait_state() {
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

# --- 1: fill the table ------------------------------------------------------
"$ctl" --socket="$sock" start patient.service >/dev/null 2>&1 ||
    fail "starting patient failed"
wait_state patient.service started
"$ctl" --socket="$sock" stop patient.service >/dev/null 2>&1 ||
    fail "stopping patient failed"
wait_state patient.service stopping

i=0
while [ "$i" -lt 31 ]; do
    timeout 0.2 "$ctl" --socket="$sock" start patient.service >/dev/null 2>&1 ||
        true
    i=$((i + 1))
done
# The mount goes last, into the one free slot, and its child is still in its
# DeviceWait= when the next request arrives.
timeout 0.2 "$ctl" --socket="$sock" start "$mntname.mount" >/dev/null 2>&1 ||
    true

"$ctl" --socket="$sock" list-jobs >"$wrk/full" 2>&1 ||
    fail "list-jobs failed with a full table"
rows=$(grep -c "^JOB id=" "$wrk/full" || true)
[ "$rows" -eq "$jobs_max" ] ||
    fail "the table holds $rows jobs, not $jobs_max: $(cat "$wrk/full")"
unattended=$(grep -c " unattended$" "$wrk/full" || true)
[ "$unattended" -eq "$jobs_max" ] ||
    fail "only $unattended of $jobs_max abandoned jobs said unattended"

# --- 2: the next request is refused before anything happens ----------------
if "$ctl" --socket="$sock" start late.service >"$wrk/late.out" 2>&1; then
    fail "a start was accepted with a full job table"
fi
grep -q "no room for another job" "$wrk/late.out" ||
    fail "a full table said '$(cat "$wrk/late.out")'"
line=$("$ctl" --socket="$sock" status late.service 2>&1) || true
case $line in
"late.service stopped "*) ;;
*) fail "the refused start touched its unit anyway: $line" ;;
esac

# --- 3: the refusal left the table alone -----------------------------------
"$ctl" --socket="$sock" list-jobs >"$wrk/after" 2>&1 ||
    fail "list-jobs failed after a refusal"
grep "^JOB id=" "$wrk/full" | sed 's/ age=[0-9]*ms//' >"$wrk/full.key"
grep "^JOB id=" "$wrk/after" | sed 's/ age=[0-9]*ms//' >"$wrk/after.key"
cmp -s "$wrk/full.key" "$wrk/after.key" ||
    fail "a refusal rewrote the table: $(diff "$wrk/full.key" "$wrk/after.key")"

# --- 4: a slot freed by refusing one job is usable again -------------------
# The mount is in flight, so cancelling it refuses that one request and leaves
# the 31 queued starts alone: they belong to the park, this one does not.
mjob=$(sed -n "s/^JOB id=\([0-9]*\) verb=start unit=$mntname.mount .*/\1/p" \
    "$wrk/after" | head -1)
[ -n "$mjob" ] || fail "the mount in flight is not in the table"
"$ctl" --socket="$sock" cancel "$mjob" >"$wrk/cancel" 2>&1 ||
    fail "cancel of the mount's job failed: $(cat "$wrk/cancel")"
grep -q "job $mjob cancelled" "$wrk/cancel" ||
    fail "cancel said '$(cat "$wrk/cancel")'"
# A cancelled job in flight is answered when it settles, not when it is
# refused: the row goes away with the operation, not with the request to stop
# it. Waiting is the point -- the slot becomes usable then, not before.
n=0
while :; do
    "$ctl" --socket="$sock" list-jobs >"$wrk/freed" 2>&1 ||
        fail "list-jobs failed after a cancel"
    rows=$(grep -c "^JOB id=" "$wrk/freed" || true)
    [ "$rows" -eq $((jobs_max - 1)) ] && break
    n=$((n + 1))
    [ "$n" -gt 900 ] && fail "cancelling one job left $rows rows, not $((jobs_max - 1))"
    sleep 0.02
done
out=$("$ctl" --socket="$sock" start late.service 2>&1) || true
case $out in
*"no room"*) fail "a freed slot was not usable: $out" ;;
esac
wait_state late.service failed

echo "job-capacity: ok"
