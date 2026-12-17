#!/bin/sh
# After= and Before= in the real start order, not only in a unit test.
#
# The key says "not before", and nothing else: it does not start the unit it
# names, and a unit nobody asked for never holds anybody back. What it does do
# is order the units a single request brings up -- and that has to be visible in
# what the services themselves wrote, not only in a log line.
set -eu

bin=$1
ctl=$2
wrk=$(mktemp -d)
mgr=""
cleanup() {
    [ -n "$mgr" ] && kill "$mgr" 2>/dev/null || true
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
mkdir -p "$units"
mark=$wrk/order

# The first name in the table is the one that must go last: `aaa` comes after
# `zzz`, so any order that agrees with the scan instead of the key fails here.
cat >"$units/aaa.service" <<UNIT
[Unit]
After=zzz.service

[Service]
Type=oneshot
RemainAfterExit=yes
AutoStart=yes
ExecStart=/bin/sh -c 'echo aaa >>$mark.boot'
UNIT
cat >"$units/zzz.service" <<UNIT
[Service]
Type=oneshot
RemainAfterExit=yes
AutoStart=yes
ExecStart=/bin/sh -c 'echo zzz >>$mark.boot'
UNIT

# After= that names a unit nobody starts: no wait, no start, no error.
cat >"$units/solo.service" <<UNIT
[Unit]
After=idle.service

[Service]
Type=oneshot
RemainAfterExit=yes
AutoStart=yes
ExecStart=/bin/sh -c 'echo solo >>$mark.boot'
UNIT
cat >"$units/idle.service" <<UNIT
[Service]
Type=oneshot
RemainAfterExit=yes
AutoStart=no
ExecStart=/bin/sh -c 'echo idle >>$mark.never'
UNIT

# A ring of ordering edges is a start that waits for itself, and it is refused
# at link time -- as a cycle, not as a hang.
cat >"$units/ring-a.service" <<UNIT
[Unit]
After=ring-b.service

[Service]
Type=oneshot
AutoStart=no
ExecStart=/bin/true
UNIT
cat >"$units/ring-b.service" <<UNIT
[Unit]
After=ring-a.service

[Service]
Type=oneshot
AutoStart=no
ExecStart=/bin/true
UNIT

"$bin" --allow-non-pid1 --unit-dir="$units" --control="$wrk/control" \
    >"$wrk/mgr.log" 2>&1 &
mgr=$!

i=0
while [ ! -S "$wrk/control" ]; do
    i=$((i + 1))
    [ "$i" -gt 200 ] && fail "the control socket never appeared"
    sleep 0.05
done

i=0
while [ ! -f "$mark.boot" ] || [ "$(wc -l <"$mark.boot")" -lt 3 ]; do
    i=$((i + 1))
    [ "$i" -gt 200 ] && fail "the boot units never ran: $(cat "$mark.boot" 2>/dev/null)"
    sleep 0.05
done

# Relative order is the claim, not "first line": `solo` names a unit nobody
# starts, so it is free to run at any time.
zpos=$(grep -n '^zzz$' "$mark.boot" | cut -d: -f1 || true)
apos=$(grep -n '^aaa$' "$mark.boot" | cut -d: -f1 || true)
[ -n "$zpos" ] || fail "zzz never ran: $(cat "$mark.boot")"
[ -n "$apos" ] || fail "aaa never ran: $(cat "$mark.boot")"
[ "$zpos" -lt "$apos" ] ||
    fail "aaa ran before the unit it says it comes after: $(cat "$mark.boot")"
grep -qx solo "$mark.boot" || fail "a unit with After= never ran: $(cat "$mark.boot")"
[ -f "$mark.never" ] && fail "After= started the unit it named"
"$ctl" --socket="$wrk/control" list >"$wrk/list" 2>/dev/null ||
    fail "list failed"
grep -q "idle.service=stopped" "$wrk/list" ||
    fail "the unit named by After= is not sitting stopped: $(cat "$wrk/list")"

# The ring: refused, and refused for the honest reason.
"$ctl" --socket="$wrk/control" start ring-a.service >"$wrk/out" 2>&1 &&
    fail "a ring of After= started anyway"
grep -q "dependency cycle" "$wrk/mgr.log" ||
    fail "the ring was not reported as a cycle: $(cat "$wrk/out")"

echo "ordering: ok"
