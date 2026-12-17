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
    # A mount point the test made itself is the test's to take down, whatever
    # the manager did with the unit.
    if [ "${made:-0}" = 1 ]; then
        drop_tmpfs "$mp" || true
    fi
    rm -rf "$wrk"
}
trap cleanup EXIT

mkdir -p "$units" || fail "cannot create $units"

# The unit has to adopt a mount point that is already there, without mounting
# a second layer over it. Which mount point is safe to adopt is a question with
# three answers, tried in this order:
#
#   1. one under /tmp: scratch by construction, and present on hosts that keep
#      /tmp on its own filesystem
#   2. one the test makes itself, a tmpfs over $wrk/adopt, when it has the
#      privilege (the QEMU boot and distro-container jobs run as root)
#   3. failing both, any directory mount except /, the four the boot owns, and
#      anything that contains the working tree
#
# Why the third pool excludes the tree: adopting is correct, but the unit's
# stop unmounts what it adopted, and a teardown that unmounts /work takes the
# sources out from under the suite -- that is exactly how a distro job failed,
# with FileNotFoundError on the very tests that had not started yet.
#
# Why the pool is not just "the first entry in mountinfo": docker bind-mounts
# files (/etc/hosts and friends), so the first entry is often not a directory.
cwd=$(pwd -P)
awk -v cwd="$cwd" '
    {
        mp = $5
        if (mp !~ /^\// || mp == "/") next
        if (mp ~ /^\/(proc|sys|dev|run)(\/|$)/) next
        if (mp ~ / /) next
        if (cwd == mp || index(cwd, mp "/") == 1) next
        fstype = ""; what = ""
        for (i = 7; i <= NF; i++) if ($i == "-") { fstype = $(i + 1); what = $(i + 2); break }
        print $1, mp, fstype, what
    }' /proc/self/mountinfo >"$wrk/mounts"

mid=""
mp=""
fstype=""
what=""
# make_tmpfs <path> -- mount(2) without assuming a mount(8) exists. chimera
# ships no util-linux, and that is the whole reason this is here: the job that
# proved every other distro adopts a mount point was the one that could not
# make one. ctypes.CDLL(None) is whatever libc the test's python is linked
# against, glibc or musl, so the call is the same on both.
make_tmpfs() {
    if command -v mount >/dev/null 2>&1 &&
        mount -t tmpfs tmpfs "$1" 2>/dev/null; then
        return 0
    fi
    python3 - "$1" <<'MOUNT' 2>/dev/null
import ctypes, os, sys
libc = ctypes.CDLL(None, use_errno=True)
rc = libc.mount(b"tmpfs", os.fsencode(sys.argv[1]), b"tmpfs", 0,
                b"size=1m,mode=755")
sys.exit(0 if rc == 0 else 1)
MOUNT
}

# drop_tmpfs <path> -- the same, for the teardown.
drop_tmpfs() {
    if command -v umount >/dev/null 2>&1 && umount "$1" 2>/dev/null; then
        return 0
    fi
    python3 - "$1" <<'UMOUNT' 2>/dev/null
import ctypes, os, sys
libc = ctypes.CDLL(None, use_errno=True)
sys.exit(0 if libc.umount2(os.fsencode(sys.argv[1]), 0) == 0 else 1)
UMOUNT
}

take() { # $1: a pattern the mount point has to match
    while read -r c_mid c_mp c_type c_what; do
        [ -d "$c_mp" ] || continue
        case "$c_mp" in
        $1) ;;
        *) continue ;;
        esac
        mid=$c_mid
        mp=$c_mp
        fstype=$c_type
        what=$c_what
        return 0
    done <"$wrk/mounts"
    return 1
}

take '/tmp/*' || true
if [ -z "$mp" ]; then
    mp=$wrk/adopt
    mkdir -p "$mp" || fail "cannot create $mp"
    if make_tmpfs "$mp"; then
        made=1
        fstype=tmpfs
        what=tmpfs
        mid=$(awk -v p="$mp" '$5 == p { print $1; exit }' /proc/self/mountinfo)
    else
        mp=""
        take '*' || true
    fi
fi
[ -n "$mp" ] ||
    fail "no mount point to adopt on this host (uid $(id -u), mount(8) $(command -v mount || echo missing))"
[ -n "$mid" ] || fail "cannot read the mount id of $mp"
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
