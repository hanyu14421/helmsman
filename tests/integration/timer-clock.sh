#!/bin/sh
# OnCalendar= follows the wall clock. A calendar trigger is a promise about a
# wall-clock instant, so stepping the clock must move it; the alternative (turn
# the instant into a monotonic deadline once) can only be tested by sleeping
# through the interval, which is why the seam exists.
#
# Six things, on one manager whose wall clock this script moves:
#   1  a forward jump over a trigger     -> exactly one fire
#   2  a jump back onto a served instant -> nothing
#   3  a jump over five triggers         -> exactly one fire, not five
#   4  a timezone change                 -> the triggers move with it
#   5  Persistent= across a restart      -> the record dedupes the same instant
#   6  a timezone change with a record   -> the new zone's instant fires once
#
# The clock is a file (--test-clock=): a decimal microsecond count, then an
# optional POSIX TZ. All instants below are 2026-05-01 UTC.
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

state=$wrk/state
units=$wrk/units
clock=$wrk/clock
mkdir -p "$units" "$state/timers"

set_clock() {
    printf '%s\n' "$1" >"$clock.new"
    if [ "$#" -gt 1 ]; then
        printf '%s\n' "$2" >>"$clock.new"
    fi
    mv "$clock.new" "$clock"
}

lines() {
    wc -l <"$1" 2>/dev/null || echo 0
}

wait_lines() {
    want=$2
    i=0
    while [ "$(lines "$1")" -lt "$want" ]; do
        i=$((i + 1))
        [ "$i" -lt 200 ] || fail "$1: wanted $want lines, has $(lines "$1")"
        sleep 0.1
    done
}

cat >"$units/t.timer" <<UNIT
[Timer]
OnCalendar=*-*-* *:*:00
AccuracySec=1ms
UNIT
cat >"$units/t.service" <<UNIT
[Service]
Type=oneshot
AutoStart=no
ExecStart=/bin/sh -c 'echo x >>$wrk/count'
UNIT
cat >"$units/z.timer" <<UNIT
[Timer]
OnCalendar=*-*-* 15:40:00
AccuracySec=1ms
UNIT
cat >"$units/z.service" <<UNIT
[Service]
Type=oneshot
AutoStart=no
ExecStart=/bin/sh -c 'echo x >>$wrk/zcount'
UNIT
cat >"$units/p.timer" <<UNIT
[Timer]
OnCalendar=*-*-* *:*:00
Persistent=yes
UNIT
cat >"$units/p.service" <<UNIT
[Service]
Type=oneshot
AutoStart=no
ExecStart=/bin/sh -c 'echo x >>$wrk/pcount'
UNIT

# 10:00:30 -> the first calendar instant is 10:01:00.
set_clock 1777629630000000 "TZ=GMT"
export TZ=GMT
# The stamp is written under HELMSMAN_STATE_DIR, not --state-dir: the record
# belongs to the timer, not to a unit's StateDirectory=.
export HELMSMAN_STATE_DIR="$state"

start_mgr() {
    rm -f "$wrk/ctl.sock"
    "$bin" --allow-non-pid1 --unit-dir="$units" --control="$wrk/ctl.sock" \
        --state-dir="$state" --test-clock="$clock" >"$wrk/mgr.log" 2>&1 &
    mgr=$!
    i=0
    while [ ! -S "$wrk/ctl.sock" ]; do
        i=$((i + 1))
        [ "$i" -lt 100 ] || fail "manager did not come up"
        sleep 0.1
    done
}

start_mgr
"$ctl" --socket="$wrk/ctl.sock" start t.timer >/dev/null || fail "start t.timer"
"$ctl" --socket="$wrk/ctl.sock" start p.timer >/dev/null || fail "start p.timer"
"$ctl" --socket="$wrk/ctl.sock" start z.timer >/dev/null || fail "start z.timer"
# Persistent= with no record at all counts as never having run: one fire now.
wait_lines "$wrk/pcount" 1
sleep 2
[ "$(lines "$wrk/count")" -eq 0 ] || fail "1: t.timer fired before any jump"

# 1: forward over 10:01:00 -> one fire, and one only.
set_clock 1777629720000000
wait_lines "$wrk/count" 1
sleep 2
[ "$(lines "$wrk/count")" -eq 1 ] || fail "1: expected exactly one fire, got $(lines "$wrk/count")"

# 2: back to 10:00:30, an instant already served -> nothing fires.
set_clock 1777629630000000
sleep 3
[ "$(lines "$wrk/count")" -eq 1 ] || fail "2: a served instant fired again"

# 2b: a first line that is not a number is not a clock reading. The instant
#     stands where it was, so the 10:05 the garbage would have meant never
#     arrives and nothing fires.
printf '1777629900000000x\nTZ=GMT\n' >"$clock.new"
mv "$clock.new" "$clock"
sleep 3
[ "$(lines "$wrk/count")" -eq 1 ] || fail "2b: a bad clock line was taken as an instant"

# 3: 10:07:30 is five instants later -> one fire, not five.
set_clock 1777630050000000
wait_lines "$wrk/count" 2
sleep 2
[ "$(lines "$wrk/count")" -eq 2 ] || fail "3: missed instants were not folded"

# 4: the zone moves the instants. z.timer asks for 15:40 local, which is 15:40
#    UTC under GMT and 10:10 UTC under GMT-5:30. Stopping t.timer keeps its
#    every-minute instants out of the way.
"$ctl" --socket="$wrk/ctl.sock" stop t.timer >/dev/null || fail "4: stop t.timer"
set_clock 1777630080000000 "TZ=GMT-5:30"
sleep 3
[ "$(lines "$wrk/zcount")" -eq 0 ] || fail "4: the old zone's instant fired"
set_clock 1777630200000000
wait_lines "$wrk/zcount" 1
sleep 2
[ "$(lines "$wrk/zcount")" -eq 1 ] || fail "4: the moved instant did not fire"

# 5: Persistent= resumes from the record this clock wrote, not from the file's
#    mtime. Step over an instant with p.timer armed: it fires and records the
#    mark. A restart at the same instant is silent, because the mark says that
#    instant was served; the next instant fires once.
kill "$mgr"
wait "$mgr" 2>/dev/null || true
mgr=""
rm -f "$wrk/pcount"
set_clock 1777630800000000
start_mgr
"$ctl" --socket="$wrk/ctl.sock" start p.timer >/dev/null || fail "5: start"
wait_lines "$wrk/pcount" 1
sleep 2
[ "$(lines "$wrk/pcount")" -eq 1 ] ||
    fail "5: expected one fire, pcount=$(lines "$wrk/pcount")"
grep -qx '1777630800999999' "$state/timers/stamp-p.timer" ||
    fail "5: the record is not the mark, it is '$(cat "$state/timers/stamp-p.timer")'"

kill "$mgr"
wait "$mgr" 2>/dev/null || true
start_mgr
"$ctl" --socket="$wrk/ctl.sock" start p.timer >/dev/null || fail "5: start again"
sleep 3
[ "$(lines "$wrk/pcount")" -eq 1 ] ||
    fail "5: a restart at a served instant fired again, pcount=$(lines "$wrk/pcount")"
set_clock 1777630860000000
wait_lines "$wrk/pcount" 2
sleep 2
[ "$(lines "$wrk/pcount")" -eq 2 ] ||
    fail "5: the next instant did not fire, pcount=$(lines "$wrk/pcount")"

# 6: a record written under one zone still dedupes after the zone moves.
#    w.timer asks for 08:00 local. Under GMT the record is 08:00 UTC; under
#    GMT-5:30 (= UTC+5:30) that instant is 13:30 local, already served, so the
#    next fire is 02:30 UTC the following day. A restart then stays silent.
cat >"$units/w.timer" <<UNIT
[Timer]
OnCalendar=*-*-* 08:00:00
Persistent=yes
AccuracySec=1ms
UNIT
cat >"$units/w.service" <<UNIT
[Service]
Type=oneshot
AutoStart=no
ExecStart=/bin/sh -c 'echo x >>$wrk/wcount'
UNIT
kill "$mgr"
wait "$mgr" 2>/dev/null || true
rm -f "$wrk/wcount"
set_clock 1777622340000000 "TZ=GMT"                # 07:59:00 UTC
start_mgr
"$ctl" --socket="$wrk/ctl.sock" start w.timer >/dev/null || fail "6: start"
# No record at all: one fire now, and the record holds this instant.
wait_lines "$wrk/wcount" 1
set_clock 1777622400000000                          # 08:00:00 UTC
# The catch-up fire is the 07:59 instant; 08:00 still comes on its own.
sleep 3
[ "$(lines "$wrk/wcount")" -eq 2 ] ||
    fail "6: expected the catch-up and then 08:00, wcount=$(lines "$wrk/wcount")"

kill "$mgr"
wait "$mgr" 2>/dev/null || true
set_clock 1777622400000000 "TZ=GMT-5:30"
start_mgr
"$ctl" --socket="$wrk/ctl.sock" start w.timer >/dev/null || fail "6: start in the new zone"
sleep 3
[ "$(lines "$wrk/wcount")" -eq 2 ] ||
    fail "6: the old zone's instant fired in the new zone, wcount=$(lines "$wrk/wcount")"
set_clock 1777708200000000                          # 02:30 UTC, 08:00 GMT-5:30
wait_lines "$wrk/wcount" 3
sleep 2
[ "$(lines "$wrk/wcount")" -eq 3 ] ||
    fail "6: the moved instant did not fire, wcount=$(lines "$wrk/wcount")"

kill "$mgr"
wait "$mgr" 2>/dev/null || true
start_mgr
"$ctl" --socket="$wrk/ctl.sock" start w.timer >/dev/null || fail "6: start once more"
sleep 3
[ "$(lines "$wrk/wcount")" -eq 3 ] ||
    fail "6: a restart at a served instant fired again, wcount=$(lines "$wrk/wcount")"

echo "timer-clock: ok"
