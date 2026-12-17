#!/bin/sh
# A .mount unit end to end, which nothing else does: the loader reads the file,
# start really mounts, the socket says `mounted` (not `started`), the file
# system is actually there, stop really unmounts, and the socket says
# `unmounted`. The unit tests each cover one of those answers; this is the only
# place they are asked in one run, over the wire, about a real mount.
#
# The mount happens inside a private user+mount namespace, so the test needs no
# privilege and the machine's mount table is never touched -- where that
# namespace cannot be made, skip rather than stub: a stubbed mount answers
# "mounted" from our own bookkeeping, which is the one thing this is not
# testing.
set -eu

# The body has to run inside the namespace, because the manager must be able to
# call mount(2). Re-exec rather than wrap: arguments stay quoted by the shell.
if [ "${1:-}" != "--inside" ]; then
    if ! unshare -Urm true 2>/dev/null; then
        # 77, not 0: automake's "skipped", which meson reports as SKIP. Exiting
        # 0 said "a mount unit works" on a machine where no mount unit had been
        # asked anything -- and the mutation job, which judges by this script,
        # read that as a mutation caught. A test that did not run must not be
        # the same colour as one that passed.
        echo "mount-unit: skipped (no unprivileged user+mount namespace)" >&2
        exit 77
    fi
    exec unshare -Urm sh "$0" --inside "$@"
fi
shift

bin=$1
ctl=$2
wrk=$(mktemp -d)
where=$wrk/mnt/data
units=$wrk/units
# The unit name is Where= escaped: '/' becomes '-', and mktemp's name is plain
# (letters, digits, '.', '-'), so no %XX is needed. Same rule as
# hs_unit_name_escape(), which is what the loader checks the name against.
name=$(printf '%s' "${where#/}" | sed 's|/|-|g')
mgr=""
sub=""

cleanup() {
    for p in $sub $mgr; do
        kill "$p" 2>/dev/null || true
    done
    umount -l "$where" 2>/dev/null || true
    rm -rf "$wrk"
}
trap cleanup EXIT

fail() {
    echo "FAIL: $*" >&2
    if [ -f "$wrk/mgr.log" ]; then
        echo "--- manager log ---" >&2
        cat "$wrk/mgr.log" >&2
    fi
    if [ -f "$wrk/events" ]; then
        echo "--- events ---" >&2
        cat "$wrk/events" >&2
    fi
    exit 1
}

# A second unit, which the kernel will refuse: an option mount(2) does not
# know, with SloppyOptions= left at its default "no". Written before the
# manager starts, because the unit directory is read once.
bad=$wrk/mnt2
badname=$(printf '%s' "${bad#/}" | sed 's|/|-|g')

mkdir -p "$where" "$bad" "$units"
cat >"$units/$name.mount" <<UNIT
[Mount]
What = tmpfs
Where = $where
Type = tmpfs
Options = size=1m
UNIT
cat >"$units/$badname.mount" <<UNIT
[Mount]
What = tmpfs
Where = $bad
Type = tmpfs
Options = nosuchoption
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

# Waited for, not sampled: the subscriber writes its own file on its own
# schedule (see `subscribe`).
wait_for_line() {
    file=$1
    text=$2
    why=${3:-"never saw '$text' in $file"}
    n=0
    while ! grep -qF "$text" "$file" 2>/dev/null; do
        n=$((n + 1))
        [ "$n" -gt 200 ] && fail "$why"
        sleep 0.05
    done
}

"$ctl" --socket="$sock" subscribe >"$wrk/events" 2>&1 &
sub=$!
wait_for_line "$wrk/events" "subscribed"

# The unit is started at boot, before anyone can subscribe, so the run begins
# from a known "not mounted" rather than from whatever the loader did first.
"$ctl" --socket="$sock" stop "$name.mount" >/dev/null 2>&1 ||
    fail "the opening stop failed"

# --- start: the file system is there, and the words say so -------------------
"$ctl" --socket="$sock" start "$name.mount" >/dev/null 2>&1 ||
    fail "start $name.mount failed"

line=$("$ctl" --socket="$sock" status "$name.mount" 2>&1) ||
    fail "status failed: $line"
case $line in
"$name.mount mounted ok "*) ;;
*) fail "status said '$line', not a mounted file system" ;;
esac
case $line in
*"pid="*) fail "a mount reported a pid: $line" ;;
*) ;;
esac

# The mount really happened: a file written at the mount point lives on the
# tmpfs, so it disappears when the file system goes away in the stop below.
echo inside >"$where/probe" || fail "the mount point is not writable"
grep -q " $where " /proc/self/mountinfo || fail "nothing is mounted on $where"

wait_for_line "$wrk/events" "EVENT $name.mount mounted reason=ok" \
    "the mount came up without an event"
# A mount is not a process: nothing about exit codes may be on its line.
grep -F "EVENT $name.mount mounted" "$wrk/events" | grep -q "exit=" &&
    fail "a mount's event line reported a process: $(grep -F "$name.mount mounted" "$wrk/events")"

out=$("$ctl" --socket="$sock" list 2>&1) || fail "list failed"
case $out in
*"$name.mount=mounted"*) ;;
*) fail "list said '$out', not $name.mount=mounted" ;;
esac

# --- stop: the file system is gone, and the words say that -------------------
"$ctl" --socket="$sock" stop "$name.mount" >/dev/null 2>&1 ||
    fail "stop $name.mount failed"

line=$("$ctl" --socket="$sock" status "$name.mount" 2>&1) ||
    fail "status after stop failed: $line"
case $line in
"$name.mount unmounted ok "*) ;;
*) fail "status said '$line', not an unmounted file system" ;;
esac

wait_for_line "$wrk/events" "EVENT $name.mount unmounted" \
    "the unmount happened without an event"

# Nothing announced the window under a mount's own words. `unmounting` is the
# state name a mount shares with a service, but a mount's reason field is an
# errno from mount(2): at the moment a stop is asked for, the only reason that
# exists is the one from the start that put it up, and publishing it would say
# "unmounting (ok)" about a file system that is not unmounted yet.
grep -F "EVENT $name.mount unmounting" "$wrk/events" &&
    fail "a mount stop published the previous start's reason"
# The log says the same thing the socket says, so both are checked: a
# subscriber is one reader, and the CI runner's mount namespace is not this
# one -- if only one of the two carries the line, the guard is gone either way.
grep -q "service $name.mount: unmounting" "$wrk/mgr.log" &&
    fail "the log announced a mount stopping in a mount's words: $(grep "service $name.mount: unmounting" "$wrk/mgr.log")"

# `grep -q " $where "` on mountinfo would also pass while the entry is still
# there under a lazy detach, so the probe file is the assertion that the
# tmpfs's contents are no longer reachable.
[ -f "$where/probe" ] && fail "the tmpfs is still mounted: $where/probe survived"
# The directory is the unit's, not the mount's: umount does not remove it.
[ -d "$where" ] || fail "stop removed the mount point itself"

# --- the fourth state: a mount the kernel refuses ---------------------------
# `start` must say what the unit said, not "dependency failed": nothing here
# has a dependency, and the reader following that sentence edits the wrong file.
out=$("$ctl" --socket="$sock" start "$badname.mount" 2>&1) &&
    fail "a mount with an unknown option started"
case $out in
*"badopt"*) ;;
*) fail "start said '$out', which is not the unit's own reason" ;;
esac

line=$("$ctl" --socket="$sock" status "$badname.mount" 2>&1) ||
    fail "status of the failed unit failed: $line"
case $line in
"$badname.mount failed badopt "*) ;;
*) fail "a refused mount was reported as '$line'" ;;
esac

wait_for_line "$wrk/events" "EVENT $badname.mount failed reason=badopt" \
    "the refusal was not published"
grep -F "EVENT $badname.mount failed" "$wrk/events" | grep -q "exit=" &&
    fail "a mount's failure reported a process"

out=$("$ctl" --socket="$sock" list 2>&1) || fail "list failed"
case $out in
*"$badname.mount=failed"*) ;;
*) fail "list said '$out', not $badname.mount=failed" ;;
esac

# A second stop has nothing to do, which is `ok` rather than a complaint: the
# unit is not mounted and the caller asked for it not to be.
"$ctl" --socket="$sock" stop "$name.mount" >/dev/null 2>&1 ||
    fail "a second stop failed"
line=$("$ctl" --socket="$sock" status "$name.mount" 2>&1) ||
    fail "status after the second stop failed: $line"
case $line in
"$name.mount unmounted ok "*) ;;
*) fail "a second stop said '$line', not unmounted ok" ;;
esac

echo "mount-unit: ok"
