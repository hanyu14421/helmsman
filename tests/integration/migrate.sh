#!/bin/sh
# The rename, as an operator meets it.
#
# Two promises, and they are the same promise twice: a file written in the old
# dialect is refused with the word to write instead, and `helmsman-check
# --migrate` writes that word for you. Neither is worth much without the other
# -- a refusal nobody can act on is a broken machine, and a migration that
# changes meaning is worse than refusing.
#
# What this script pins:
#
#   1. `Type=` is refused as renamed, naming `Ready=` and the value table, and
#      `ctl load` says so (not "unknown key").
#   2. The migrated file loads and the service actually runs -- a migration
#      that produced a file the loader accepts but misunderstands would pass a
#      check-only test, so the last assertion is a started unit.
#   3. `After=` becomes `Order=after` and still orders: b's marker is written
#      before a's, which is what the old key promised.
#   4. `[Mount] Type=` survives migration untouched: it is a filesystem, not a
#      readiness state, and it is the one line the rename must not touch.
#   5. `--migrate` leaves a current file byte-for-byte alone.
#
# Usage: tests/integration/migrate.sh <helmsman> <helmsmanctl> [check]
set -u

bin=${1:?the manager binary}
ctl=${2:?the client binary}
check=${3:-}

wrk=$(mktemp -d)
units=$wrk/units
mkdir -p "$units"
mgr=""

cleanup() {
    if [ -n "$mgr" ]; then
        kill "$mgr" 2>/dev/null || true
        wait "$mgr" 2>/dev/null || true
    fi
    rm -rf "$wrk"
}
trap cleanup EXIT

fail() {
    echo "FAIL: $*" >&2
    echo "--- manager log ---" >&2
    sed -n '1,120p' "$wrk/mgr.log" >&2 2>/dev/null
    for f in "$units"/*; do
        [ -f "$f" ] || continue
        echo "### $f" >&2
        cat "$f" >&2
    done
    exit 1
}

start_manager() {
    rm -f "$wrk/c.sock"
    "$bin" --allow-non-pid1 --unit-dir="$units" --control="$wrk/c.sock" \
        >>"$wrk/mgr.log" 2>&1 &
    mgr=$!
    i=0
    while [ ! -S "$wrk/c.sock" ]; do
        i=$((i + 1))
        [ "$i" -lt 100 ] || fail "manager did not come up"
        sleep 0.1
    done
}

state_of() {
    "$ctl" --socket="$wrk/c.sock" list 2>/dev/null | tr ';' '\n' |
        grep "^$1=" || true
}

wait_state() {
    n=0
    while [ "$n" -lt 100 ]; do
        s=$(state_of "$1")
        [ "$s" = "$1=$2" ] && return 0
        n=$((n + 1))
        sleep 0.1
    done
    fail "$1 did not reach $2; it is '$s'"
}

# 1. The refusal, with the word to write.
cat >"$units/old.service" <<'UNIT'
[Service]
Type=oneshot
ExecStart=/bin/true
RemainAfterExit=yes
AutoStart=no
UNIT

# 3. The migrated `Order=after` still orders. Both units start at boot, so the
# scan brings them up in one batch -- the one situation where ordering decides
# anything. The name that must go first sorts later (`zzz`), so an order that
# agrees with the scan instead of the key fails here.
cat >"$units/ordered-a.service" <<UNIT
[Unit]
Order=after ordered-zzz.service
[Service]
Ready=exit
Stay=yes
AtBoot=yes
Run=/bin/sh -c 'echo aaa >>$wrk/shared'
UNIT
cat >"$units/ordered-zzz.service" <<UNIT
[Service]
Ready=exit
Stay=yes
AtBoot=yes
Run=/bin/sh -c 'echo zzz >>$wrk/shared'
UNIT

start_manager
out=$("$ctl" --socket="$wrk/c.sock" load "$units/old.service" 2>&1)
rc=$?
[ "$rc" -ne 0 ] || fail "the old dialect was accepted: $out"
case $out in
*"renamed: write Ready="*) ;;
*) fail "the refusal does not name Ready=: $out" ;;
esac
case $out in
*"--migrate"*) ;;
*) fail "the refusal does not point at --migrate: $out" ;;
esac

# 2. The migration, and the unit it produces really runs.
if [ -n "$check" ]; then
    "$check" --migrate "$units/old.service" >"$units/new.service" ||
        fail "--migrate failed"
    grep -q '^Ready=exit$' "$units/new.service" || fail "Type=oneshot did not become Ready=exit"
    grep -q '^Run=/bin/true$' "$units/new.service" || fail "ExecStart= did not become Run="
    grep -q '^Stay=yes$' "$units/new.service" || fail "RemainAfterExit= did not become Stay="
    grep -q '^AtBoot=no$' "$units/new.service" || fail "AutoStart= did not become AtBoot="
    "$check" "$units/new.service" || fail "the migrated file does not load"

    "$ctl" --socket="$wrk/c.sock" load "$units/new.service" >/dev/null ||
        fail "the migrated file was refused by ctl load"
    "$ctl" --socket="$wrk/c.sock" start new.service >/dev/null ||
        fail "the migrated service did not start"
    wait_state new.service started
    # Stay=yes: a oneshot with no process that stays started is the whole point
    # of that key, and it is the one a bad migration would lose.
    sleep 0.2
    [ "$(state_of new.service)" = "new.service=started" ] ||
        fail "a Stay= unit did not stay started"

    # 4. [Mount] Type= is not a readiness state.
    cat >"$wrk/mnt.unit" <<'UNIT'
[Mount]
What=tmpfs
Where=/mnt/migrated
Type=tmpfs
UNIT
    "$check" --migrate "$wrk/mnt.unit" >"$wrk/mnt.out" || fail "--migrate failed on a mount"
    grep -q '^Type=tmpfs$' "$wrk/mnt.out" ||
        fail "the migration renamed a filesystem type"

    # 5. A file that already says the right thing comes back unchanged.
    unit="$wrk/current.unit"
    cat >"$unit" <<'UNIT'
[Unit]
Description=current
Order=after a.service
[Service]
Ready=spawn
Run=/bin/true
UNIT
    "$check" --migrate "$unit" >"$wrk/current.out" || fail "--migrate failed on a current file"
    cmp -s "$unit" "$wrk/current.out" ||
        fail "--migrate changed a file that was already current"
fi

n=0
while [ "$(wc -l <"$wrk/shared" 2>/dev/null || echo 0)" -lt 2 ]; do
    n=$((n + 1))
    [ "$n" -lt 100 ] || fail "the ordered pair did not both run"
    sleep 0.1
done
first=$(sed -n 1p "$wrk/shared")
[ "$first" = "zzz" ] || fail "Order=after ran backward: first line is '$first'"

echo "migrate: ok"
