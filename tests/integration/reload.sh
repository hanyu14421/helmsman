#!/bin/sh
# `reload` re-reads the unit directories without restarting anything: new
# files appear, deleted files go, edited files are picked up only while their
# service is quiescent, and a running one is counted as active instead.
set -eu

bin=$1
ctl=$2
wrk=$(mktemp -d)
mgr=""
trap 'kill ${mgr:-0} 2>/dev/null || true; rm -rf "$wrk"' EXIT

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

cat > "$units/base.service" <<UNIT
[Service]
Type=internal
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

# A file that was not there at boot becomes a unit on reload.
cat > "$units/late.service" <<UNIT
[Service]
Type=oneshot
AutoStart=false
ExecStart=/bin/sh -c "printf first > $wrk/mark"
UNIT

out=$("$ctl" --socket="$sock" reload 2>&1) || fail "reload failed: $out"
echo "$out" | grep -q "1 new" || fail "reload did not count the new unit: $out"
"$ctl" --socket="$sock" list >"$wrk/list" 2>&1 || fail "list failed"
grep -q "late.service=" "$wrk/list" || fail "the new unit is not loaded"
"$ctl" --socket="$sock" start late >/dev/null 2>&1 || fail "start late failed"
i=0
while [ ! -f "$wrk/mark" ]; do
    i=$((i + 1))
    [ "$i" -gt 100 ] && fail "the new unit never ran"
    sleep 0.05
done
[ "$(cat "$wrk/mark")" = "first" ] || fail "the new unit ran the wrong command"

# Editing a stopped unit and reloading gives the next start the new command.
rm -f "$wrk/mark"
cat > "$units/late.service" <<UNIT
[Service]
Type=oneshot
AutoStart=false
ExecStart=/bin/sh -c "printf second > $wrk/mark"
UNIT
out=$("$ctl" --socket="$sock" reload 2>&1) || fail "second reload failed: $out"
echo "$out" | grep -q "1 updated" ||
    fail "reload did not count the edited unit: $out"
"$ctl" --socket="$sock" start late >/dev/null 2>&1 || fail "restart late failed"
i=0
while [ ! -f "$wrk/mark" ]; do
    i=$((i + 1))
    [ "$i" -gt 100 ] && fail "the edited unit never ran"
    sleep 0.05
done
[ "$(cat "$wrk/mark")" = "second" ] ||
    fail "the edit was not applied: $(cat "$wrk/mark")"

# An edit to a running unit is reported as active and not applied in place.
"$ctl" --socket="$sock" start base >/dev/null 2>&1 || fail "start base failed"
cat > "$units/base.service" <<UNIT
[Service]
Type=internal
Description=edited while running
UNIT
out=$("$ctl" --socket="$sock" reload 2>&1) || fail "third reload failed: $out"
echo "$out" | grep -q "1 active" ||
    fail "reload did not report the running unit: $out"
"$ctl" --socket="$sock" stop base >/dev/null 2>&1 || fail "stop base failed"

# A file that went away takes its unit with it.
rm -f "$units/late.service"
out=$("$ctl" --socket="$sock" reload 2>&1) || fail "fourth reload failed: $out"
echo "$out" | grep -q "1 removed" ||
    fail "reload did not count the removed unit: $out"
"$ctl" --socket="$sock" list >"$wrk/list" 2>&1 || fail "list failed"
grep -q "late.service=" "$wrk/list" && fail "the removed unit is still loaded"

# Nothing changed: every counter is zero and the command still succeeds.
out=$("$ctl" --socket="$sock" reload 2>&1) || fail "idle reload failed: $out"
echo "$out" | grep -q "0 new, 0 updated, 0 removed, 0 active" ||
    fail "an idle reload reported changes: $out"

# --- the machine's own status, and SIGHUP as the same reload ----------------

out=$("$ctl" --socket="$sock" status 2>&1) || fail "status without a unit failed: $out"
echo "$out" | grep -qE "^(running|degraded) units=[0-9]+ started=[0-9]+ failed=0 boot=dev$" ||
    fail "status without a unit was not a machine line: $out"

# A unit that fails is what turns running into degraded, and it has to be
# visible without asking about that unit.
cat > "$units/boom.service" <<UNIT
[Service]
Type=oneshot
AutoStart=false
ExecStart=/bin/sh -c "exit 4"
UNIT
"$ctl" --socket="$sock" reload >/dev/null 2>&1 || fail "reload boom failed"
"$ctl" --socket="$sock" start boom >/dev/null 2>&1 || true
i=0
while [ "$i" -lt 40 ]; do i=$((i + 1)); sleep 0.05; done
out=$("$ctl" --socket="$sock" status 2>&1) || fail "status after a failure failed: $out"
echo "$out" | grep -q "^degraded " ||
    fail "a failed unit did not make the machine degraded: $out"
echo "$out" | grep -q "failed=1" ||
    fail "the failed count is wrong: $out"

# SIGHUP goes through the same reload as the verb: a new file shows up.
rm -f "$units/boom.service"
cat > "$units/hup.service" <<UNIT
[Service]
Type=internal
AutoStart=false
UNIT
kill -HUP "$mgr"
i=0
while [ "$i" -lt 40 ]; do i=$((i + 1)); sleep 0.05; done
grep -q "received SIGHUP, reloaded:" "$wrk/mgr.log" ||
    fail "SIGHUP did not reload: $(grep SIGHUP "$wrk/mgr.log" || echo absent)"
"$ctl" --socket="$sock" list >"$wrk/list2" 2>&1 || fail "list after SIGHUP failed"
grep -q "hup.service=" "$wrk/list2" ||
    fail "the unit added before SIGHUP was not loaded"
grep -q "boom.service=" "$wrk/list2" &&
    fail "the unit deleted before SIGHUP is still loaded"

echo "reload: ok"
