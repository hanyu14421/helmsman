#!/bin/sh
# The gate under load: a dependency chain, a failure that cascades, and a room
# full of waiters.
#
# hs_deps_notify() re-walks everything that is waiting until nothing moves.
# That loop is the one place where "correct" and "correct and finished" are
# different properties, and each cell below is one way it could be the first
# without being the second:
#
#   1. twelve units, each requiring and ordered after the one before: every
#      one starts, in order, exactly once
#   2. one requirement fails: all eight dependents end failed, none of them
#      runs, and each says why
#   3. sixteen units wait on one requirement that is not started yet: it runs
#      once, they all run once, in no particular order and none twice
#   4. ordering and requirement on the same unit, three deep: no unit is
#      started twice when the hold is released
#
# Usage: tests/integration/gate-stress.sh <helmsman> <helmsmanctl>
set -eu

bin=$1
ctl=$2
wrk=$(mktemp -d)
mgr=""
units=""
log=""
ctl_sock=""
trap 'if [ -n "$mgr" ]; then kill "$mgr" 2>/dev/null || true; fi
      rm -rf "$wrk"' EXIT

fail() {
    echo "FAIL: $*" >&2
    if [ -f "$log" ]; then
        echo "--- manager log ---" >&2
        cat "$log" >&2
    fi
    exit 1
}

# cell <name>: the paths for one cell and an empty unit directory. The files
# are written here and the manager is started afterwards by run_mgr, because a
# unit that exists before the first scan is a different case from one that
# arrives later.
cell() {
    units=$wrk/$1-units
    log=$wrk/$1.log
    ctl_sock=$wrk/$1.ctl
    mark=$wrk/$1.mark
    mkdir -p "$units"
}

run_mgr() {
    "$bin" --allow-non-pid1 --unit-dir="$units" --control="$ctl_sock" \
        >"$log" 2>&1 &
    mgr=$!
    i=0
    while [ ! -S "$ctl_sock" ]; do
        i=$((i + 1))
        [ "$i" -gt 200 ] && fail "$1: the control socket never appeared"
        sleep 0.05
    done
}

# shut: stop the manager so the next cell starts from nothing.
shut() {
    kill "$mgr" 2>/dev/null || true
    wait "$mgr" 2>/dev/null || true
    mgr=""
}

list_out() { "$ctl" --socket="$ctl_sock" list 2>/dev/null; }

wait_lines() {
    i=0
    while [ ! -f "$mark" ] || [ "$(wc -l <"$mark")" -lt "$1" ]; do
        i=$((i + 1))
        [ "$i" -gt 200 ] &&
            fail "$2: the mark file stopped at $(cat "$mark" 2>/dev/null)"
        sleep 0.05
    done
}

# exactly_once <pattern> <what>: the log has exactly one line matching it.
exactly_once() {
    n=$(grep -c "$1" "$log" || true)
    [ "$n" = 1 ] || fail "$2: $n start(s), expected one: $(grep "$1" "$log")"
}

# 1. A chain of twelve: Requires= starts it, After= orders it. A gate that
#    wakes a unit twice here starts the machine's services twice.
cell chain
prev=""
for i in 01 02 03 04 05 06 07 08 09 10 11 12; do
    {
        echo "[Unit]"
        [ -n "$prev" ] && echo "Requires=chain-$prev.service"
        [ -n "$prev" ] && echo "After=chain-$prev.service"
        echo
        echo "[Service]"
        echo "Type=oneshot"
        echo "RemainAfterExit=yes"
        echo "ExecStart=/bin/sh -c 'echo chain-$i >>$mark'"
    } >"$units/chain-$i.service"
    prev=$i
done
run_mgr chain
wait_lines 12 "chain"
i=0
for want in 01 02 03 04 05 06 07 08 09 10 11 12; do
    i=$((i + 1))
    got=$(sed -n "${i}p" "$mark")
    [ "$got" = "chain-$want" ] ||
        fail "chain order: line $i is $got, expected chain-$want: $(cat "$mark")"
done
for i in 01 02 03 04 05 06 07 08 09 10 11 12; do
    exactly_once "service chain-$i.service: started" "chain-$i"
done
shut

# 2. One failure, eight dependents. Each of them must end failed for the
#    reason the gate has, and none may run.
cell cascade
cat >"$units/root.service" <<UNIT
[Service]
Type=oneshot
RemainAfterExit=yes
ExecStart=/bin/false
UNIT
for i in 1 2 3 4 5 6 7 8; do
    cat >"$units/depend-$i.service" <<UNIT
[Unit]
Requires=root.service

[Service]
Type=oneshot
RemainAfterExit=yes
ExecStart=/bin/sh -c 'echo depend-$i >>$mark'
UNIT
done
run_mgr cascade
i=0
while [ "$(grep -c 'not started, a requirement failed' "$log" || true)" -lt 8 ]; do
    i=$((i + 1))
    [ "$i" -gt 200 ] && fail "cascade: not every dependent was refused: $(list_out)"
    sleep 0.05
done
[ ! -f "$mark" ] || fail "a dependent ran although its requirement failed"
for i in 1 2 3 4 5 6 7 8; do
    list_out | tr ';' '\n' | grep -q "^depend-$i.service=failed$" ||
        fail "depend-$i.service is not failed: $(list_out)"
done
shut

# 3. Sixteen waiters, one requirement. late.service is not AutoStart: it is
#    started by the first waiter that needs it, and every waiter must see it.
cell waiters
cat >"$units/late.service" <<UNIT
[Service]
Type=oneshot
RemainAfterExit=yes
AutoStart=false
ExecStart=/bin/sh -c 'echo late >>$mark'
UNIT
for i in $(seq 1 16); do
    cat >"$units/wait-$i.service" <<UNIT
[Unit]
Requires=late.service

[Service]
Type=oneshot
RemainAfterExit=yes
ExecStart=/bin/sh -c 'echo wait-$i >>$mark'
UNIT
done
run_mgr waiters
wait_lines 17 "waiters"
exactly_once "service late.service: started" "late.service"
[ "$(sed -n '1p' "$mark")" = late ] ||
    fail "the requirement did not run first: $(cat "$mark")"
for i in $(seq 1 16); do
    exactly_once "service wait-$i.service: started" "wait-$i"
    [ "$(grep -cx "wait-$i" "$mark")" = 1 ] ||
        fail "wait-$i ran $(grep -cx "wait-$i" "$mark") times"
done
shut

# 4. Ordering and requirement interleaved on the same units: m1 requires m4
#    and is ordered after m2; m2 is ordered after m3; m4 is ordered after m5.
cell interleaved
cat >"$units/m5.service" <<UNIT
[Service]
Type=oneshot
RemainAfterExit=yes
ExecStart=/bin/sh -c 'echo m5 >>$mark'
UNIT
cat >"$units/m4.service" <<UNIT
[Unit]
After=m5.service

[Service]
Type=oneshot
RemainAfterExit=yes
ExecStart=/bin/sh -c 'echo m4 >>$mark'
UNIT
cat >"$units/m3.service" <<UNIT
[Service]
Type=oneshot
RemainAfterExit=yes
ExecStart=/bin/sh -c 'echo m3 >>$mark'
UNIT
cat >"$units/m2.service" <<UNIT
[Unit]
After=m3.service

[Service]
Type=oneshot
RemainAfterExit=yes
ExecStart=/bin/sh -c 'echo m2 >>$mark'
UNIT
cat >"$units/m1.service" <<UNIT
[Unit]
Requires=m4.service
After=m2.service

[Service]
Type=oneshot
RemainAfterExit=yes
ExecStart=/bin/sh -c 'echo m1 >>$mark'
UNIT
run_mgr interleaved
wait_lines 5 "interleaved"
line_of() { sed -n "/^$1\$/=" "$mark" | head -1; }
[ "$(line_of m5)" -lt "$(line_of m4)" ] ||
    fail "m4 was not ordered after m5: $(cat "$mark")"
[ "$(line_of m3)" -lt "$(line_of m2)" ] ||
    fail "m2 was not ordered after m3: $(cat "$mark")"
[ "$(line_of m4)" -lt "$(line_of m1)" ] ||
    fail "m1 ran before the requirement it needs: $(cat "$mark")"
[ "$(line_of m2)" -lt "$(line_of m1)" ] ||
    fail "m1 was not ordered after m2: $(cat "$mark")"
exactly_once "service m1.service: started" "m1"
exactly_once "service m5.service: started" "m5"
shut

echo "gate-stress: ok"
