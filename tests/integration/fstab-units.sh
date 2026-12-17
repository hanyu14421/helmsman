#!/bin/sh
# fstab -> .mount units: the generator, not autofs.
#
# The boot stages mount what fstab says; the generator then says what exists in
# the vocabulary the rest of the manager speaks, so that `RequiresMountsFor=`
# resolves, `list` shows the filesystem, and a stop has something to stop. It
# does not mount: a mount point that is already there is adopted by the unit's
# own start (hs_mount_unit_prepare), which is the whole reason this is cheap.
#
# Every cell below is a rule a wrong generator gets wrong:
#
#   1. one line becomes one unit, named by Where, and it ends up mounted/adopted
#      without a second mount(2) over the same mount point
#   2. a service that needs a path finds that unit through RequiresMountsFor=
#   3. noauto is not a unit: the file said "not now", and a unit would mount it
#      at every boot anyway
#   4. /proc, /sys, /dev and /run are the boot's own: a unit for one of them
#      fights the boot for the same mount point
#
# Usage: tests/integration/fstab-units.sh <helmsman> <helmsmanctl>
set -u

bin=${1:?the manager binary}
ctl=${2:?the client binary}

wrk=$(mktemp -d)
units=$wrk/units
fstab=$wrk/fstab
mgr=""

fail() {
    echo "FAIL: $*" >&2
    echo "--- manager log ---" >&2
    sed -n '1,200p' "$wrk/mgr.log" >&2 2>/dev/null
    exit 1
}

cleanup() {
    if [ -n "$mgr" ]; then
        kill -TERM "$mgr" 2>/dev/null
        wait "$mgr" 2>/dev/null
    fi
    rm -rf "$wrk"
}
trap cleanup EXIT

mkdir -p "$units" || fail "cannot create $units"

# This test must never mount anything, and it has to run as root inside a
# container, where /dev/shm is not always a mount point. So "already there" is
# the first mount point this machine actually has: not /, not one of the four
# the boot owns, and without a space in the path (the unit name would be
# %-escaped, and the shell does not re-implement that). What= and Type= come
# from mountinfo, so the unit describes the mount it finds and adoption is the
# only thing that can happen -- no privileges, no kernel call, no second layer.
pick=$(awk '$5 ~ /^\// && $5 != "/" && $5 !~ /^\/(proc|sys|dev|run)(\/|$)/ && $5 !~ / / { print $1, $5, $9, $10; exit }' /proc/self/mountinfo)
[ -n "$pick" ] || fail "no mount point to adopt on this host"
mid=$(printf '%s' "$pick" | cut -d' ' -f1)
mp=$(printf '%s' "$pick" | cut -d' ' -f2)
fstype=$(printf '%s' "$pick" | cut -d' ' -f3)
what=$(printf '%s' "$pick" | cut -d' ' -f4)
[ -n "$what" ] || what=none
mpname=$(printf '%s' "$mp" | sed 's|^/||; s|/|-|g')

cat >"$fstab" <<FSTAB
$what $mp $fstype defaults 0 0
tmpfs /dev/pts tmpfs defaults,noauto 0 0
proc /proc proc defaults 0 0
/dev/hs-no-such-device /mnt/hs-missing ext4 defaults 0 0
tmpfs /mnt/hs-missing/child tmpfs defaults 0 0
FSTAB

cat >"$units/needs-mount.service" <<UNIT
[Unit]
RequiresMountsFor=$mp

[Service]
Type=simple
AutoStart=true
ExecStart=/bin/sh -c 'sleep 300'
UNIT

# The mount id of that mount point, read from mountinfo. A second mount(2) over
# the same point gets a new id, so comparing the two is a fact about the kernel
# rather than about which "already there" wording the host produced.
mount_id() { awk -v p="$mp" '$5 == p { print $1; exit }' /proc/self/mountinfo; }
before=$(mount_id)
[ "$before" = "$mid" ] || fail "the mount point moved between reads"

sock=$wrk/control
"$bin" --allow-non-pid1 --fstab="$fstab" --unit-dir="$units" \
    --control="$sock" >"$wrk/mgr.log" 2>&1 &
mgr=$!
log=$wrk/mgr.log

i=0
while [ ! -S "$sock" ]; do
    i=$((i + 1))
    [ "$i" -gt 100 ] && fail "the control socket never appeared"
    sleep 0.05
done

# 1. The line became a unit, named after Where, and nothing was mounted twice.
grep -q "fstab: $mp -> $mpname.mount" "$log" ||
    fail "the fstab line did not become a unit: $(cat "$log")"
"$ctl" --socket="$sock" status "$mpname.mount" >"$wrk/mnt" 2>&1 ||
    fail "$mpname.mount is not a unit: $(cat "$wrk/mnt")"
grep -q "^$mpname.mount mounted" "$wrk/mnt" ||
    fail "the generated mount unit is not mounted: $(cat "$wrk/mnt")"
after=$(mount_id)
[ "$before" = "$after" ] ||
    fail "the unit mounted a second layer over $mp ($before -> $after)"
grep -q "service $mpname.mount: mounted (already)\|not remounting" "$log" ||
    fail "the unit did not adopt the mount that was already there"

# 2. A service that needs the path resolves to the generated unit.
i=0
while :; do
    "$ctl" --socket="$sock" status needs-mount.service >"$wrk/svc" 2>&1
    grep -q ' started\| mounted' "$wrk/svc" && break
    i=$((i + 1))
    [ "$i" -gt 100 ] &&
        fail "RequiresMountsFor= did not find the generated unit: $(cat "$wrk/svc")"
    sleep 0.05
done

# 3 and 4. noauto and the boot's own paths are not units.
"$ctl" --socket="$sock" list >"$wrk/all" 2>&1 || fail "the manager is not answering"
grep -q "dev-pts.mount" "$wrk/all" &&
    fail "a noauto line became a unit: $(cat "$wrk/all")"
grep -q "proc.mount" "$wrk/all" &&
    fail "a unit was generated for /proc: $(cat "$wrk/all")"
grep -q "fstab: /dev/pts is not a mount unit here (noauto)" "$log" ||
    fail "the noauto line was not reported as skipped"

# 5. A child of a mount that failed is not mounted either. The boot pass
#    skips it (its filesystem would land on whatever the missing one was
#    supposed to cover); the unit was handed the same line, so it carries
#    Requires= and After= and reaches the same conclusion. The device does not
#    exist, so the parent fails for every uid, root included.
i=0
while :; do
    grep -q "service mnt-hs-missing-child.mount: not started" "$log" && break
    i=$((i + 1))
    [ "$i" -gt 100 ] &&
        fail "the child never gave up on its requirement: $(grep "hs-missing" "$log")"
    sleep 0.05
done
grep -q "service mnt-hs-missing.mount: unmounted (" "$log" ||
    fail "the parent did not fail: $(grep "hs-missing.mount:" "$log")"
grep -q "fstab: /mnt/hs-missing/child -> mnt-hs-missing-child.mount" "$log" ||
    fail "the child was not generated"
i=0
while :; do
    "$ctl" --socket="$sock" status mnt-hs-missing-child.mount >"$wrk/child" 2>&1
    grep -q 'started\|mounted' "$wrk/child" && break
    i=$((i + 1))
    [ "$i" -gt 40 ] && break
    sleep 0.05
done
grep -q '^mnt-hs-missing-child.mount started\|^mnt-hs-missing-child.mount mounted' \
    "$wrk/child" &&
    fail "a child of a failed mount was started: $(cat "$wrk/child")"
grep -q "service hs-missing-child.mount: mounted" "$log" &&
    fail "a child of a failed mount was mounted"

# The manager is still answering after all of it.
"$ctl" --socket="$sock" list >"$wrk/all" 2>&1 ||
    fail "the manager stopped answering"
kill -0 "$mgr" 2>/dev/null || fail "the manager is gone"

echo "fstab-units: ok"
