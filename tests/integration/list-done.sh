#!/bin/sh
# `list-done`: how the last few requests and activations ended, readable
# without a log file.
#
# `list-jobs` answers "what is still owed"; the log answers "what ended" once,
# in a stream nobody can query. These rows are the same endings the log carries
# -- one record, said by one function -- so the two must never disagree, and
# most of this file is that agreement: the row's fields against the log line
# for the same ending, and the same endings in the same order.
#
# Usage: tests/integration/list-done.sh <helmsman> <helmsmanctl>
set -u

bin=${1:?the manager binary}
ctl=${2:?the client binary}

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
    sed -n '1,260p' "$wrk/mgr.log" >&2 2>/dev/null
    echo "--- list-done ---" >&2
    "$ctl" --socket="$wrk/c.sock" list-done >&2 2>&1
    exit 1
}

unit() {
    name=$1
    shift
    printf '%s\n' "$@" >"$units/$name"
}

# Rows and the closing word in one stream: the client sends a DATA answer's
# summary to stderr on purpose (it describes the transfer, not the rows), so
# reading them together is what a person watching a terminal sees.
# The log without its timestamp and pid prefix: the sentence itself, which is
# what a row has to be equal to.
says() {
    sed 's/^[^]]*\] helmsman\[[0-9]*\]: //' "$wrk/mgr.log"
}

ask() {
    "$ctl" --socket="$wrk/c.sock" "$@" 2>&1
}

# One unit that comes up at boot, so the ring starts with an activation; one
# slow unit to park a request behind a stop; one plain unit to start on demand.
unit booty.service \
    '[Service]' \
    'Run=/bin/sleep 100'
unit slow.service \
    '[Service]' \
    'AtBoot=false' \
    'Run=/bin/sleep 100' \
    'RunStop=/bin/sleep 1'
unit plain.service \
    '[Service]' \
    'AtBoot=false' \
    'Run=/bin/sleep 100'

"$bin" --allow-non-pid1 --unit-dir="$units" --control="$wrk/c.sock" \
    >>"$wrk/mgr.log" 2>&1 &
mgr=$!
i=0
while [ ! -S "$wrk/c.sock" ]; do
    i=$((i + 1))
    [ "$i" -lt 100 ] || fail "manager did not come up"
    sleep 0.1
done

# 1. Nothing has ended yet? No -- the boot unit has, and that is the point:
#    the first thing in the ring came from the machine, not from a client.
n=0
while [ "$n" -lt 120 ]; do
    grep -qF "activation booty.service cause=boot result=ok age=" \
        "$wrk/mgr.log" 2>/dev/null && break
    n=$((n + 1))
    sleep 0.1
done
out=$(ask list-done) || fail "list-done was refused"
printf '%s\n' "$out" | grep -qE \
    '^ACTIVATION unit=booty\.service cause=boot result=ok age=[0-9]+ms$' ||
    fail "the boot activation is not in list-done:
$out"
# An activation has no verb: it was not a request, and a row that named one
# would be claiming a client that never existed.
printf '%s\n' "$out" | grep -q 'verb=' &&
    fail "an activation row carries a verb:
$out"
[ "$(printf '%s\n' "$out" | tail -1)" = "outcomes listed" ] ||
    fail "list-done did not end with its word:
$out"

# 2. A request that succeeded: the row must be the log's own sentence, so the
#    age it shows is the age the log recorded for that job.
ask start plain.service >/dev/null 2>&1 || fail "start of plain.service failed"
n=0
while [ "$n" -lt 120 ]; do
    says | grep -qE '^job [0-9]+ start plain\.service result=ok ' && break
    n=$((n + 1))
    sleep 0.1
done
says | grep -qE '^job [0-9]+ start plain\.service result=ok ' ||
    fail "the job's log line never appeared"
jid=$(says | grep -E '^job [0-9]+ start plain\.service result=ok ' |
    tail -1 | sed -n 's/^job \([0-9]*\) .*/\1/p')
jage=$(says | grep -E "^job $jid start plain\.service result=ok " |
    tail -1 | sed -n 's/.* age=\([0-9]*\)ms$/\1/p')
out=$(ask list-done) || fail "list-done was refused"
printf '%s\n' "$out" | grep -qE \
    "^JOB id=$jid verb=start unit=plain\.service result=ok age=$jage"'ms$' ||
    fail "the view and the log disagree about job $jid:
$out"

# 3. A request that failed: the reason travels to the row unchanged. A missing
#    unit is refused before anything runs, which is also the fastest way to heap
#    finishes into the ring later.
ask start nosuch.service >/dev/null 2>&1 &&
    fail "start of a missing unit was accepted"
n=0
while [ "$n" -lt 120 ]; do
    says | grep -qE '^job [0-9]+ start nosuch\.service result=failed ' && break
    n=$((n + 1))
    sleep 0.1
done
nid=$(says | grep -E '^job [0-9]+ start nosuch\.service result=failed ' |
    tail -1 | sed -n 's/^job \([0-9]*\) .*/\1/p')
[ -n "$nid" ] || fail "the refused start has no log line"
nwhy=$(says | grep -E "^job $nid start nosuch\.service result=failed " |
    tail -1 | sed -n 's/.*reason="\([^"]*\)".*/\1/p')
out=$(ask list-done) || fail "list-done was refused"
printf '%s\n' "$out" | grep -qF \
    "JOB id=$nid verb=start unit=nosuch.service result=failed reason=\"$nwhy\"" ||
    fail "the refused start's row does not match its log line:
$out"

# 4. Order: oldest first, and the boot activation is older than every job.
first=$(printf '%s\n' "$out" | head -1)
case $first in
ACTIVATION\ unit=booty.service*) ;;
*) fail "the oldest row is not the boot activation: $first" ;;
esac
last=$(printf '%s\n' "$out" | sed '/^outcomes listed$/d' | tail -1)
case $last in
"JOB id=$nid "*) ;;
*) fail "the newest row is not the refused start: $last" ;;
esac
# Ids strictly increase across the rows that have them.
prev=0
for id in $(printf '%s\n' "$out" | sed -n 's/^JOB id=\([0-9]*\) .*/\1/p'); do
    [ "$id" -gt "$prev" ] || fail "job ids are not in order: $id after $prev"
    prev=$id
done

# 5. The count is a window on the newest end, not a filter on the oldest:
#    `list-done 1` is the last row of the full answer, not the first.
full=$out
one=$(ask list-done 1) || fail "list-done 1 was refused"
[ "$(printf '%s\n' "$one" | sed '/^outcomes listed$/d')" = "$last" ] ||
    fail "list-done 1 is not the newest row:
$one"
two=$(ask list-done 2) || fail "list-done 2 was refused"
want=$(printf '%s\n' "$full" | sed '/^outcomes listed$/d' | tail -2)
[ "$(printf '%s\n' "$two" | sed '/^outcomes listed$/d')" = "$want" ] ||
    fail "list-done 2 is not the last two rows:
$two
want:
$want"

# 6. A count that cannot mean anything is refused, and refusing it must not
#    disturb the ring: the answer afterwards is the same answer.
for bad in 0 17 999 3x -1; do
    if ask list-done "$bad" >"$wrk/bad.out" 2>&1; then
        fail "list-done $bad was accepted"
    fi
    grep -qF "count from 1 to 16" "$wrk/bad.out" ||
        fail "list-done $bad was refused without naming the bound:
$(cat "$wrk/bad.out")"
done
after=$(ask list-done) || fail "list-done was refused after a bad count"
[ "$after" = "$full" ] || fail "a refused count changed the ring:
$after"

# 7. A request that is still owed is not done, and reading the endings must not
#    take it away from `list-jobs`.
ask start slow.service >/dev/null 2>&1 || fail "start of slow.service failed"
n=0
while [ "$n" -lt 120 ]; do
    grep -q "service slow.service: started" "$wrk/mgr.log" && break
    n=$((n + 1))
    sleep 0.1
done
ask stop slow.service >/dev/null 2>&1 &
stopper=$!
sleep 0.2
ask start slow.service >"$wrk/queued.out" 2>&1 &
waiter=$!
sleep 0.3
out=$(ask list-jobs) || fail "list-jobs was refused"
qid=$(printf '%s\n' "$out" | sed -n 's/^JOB id=\([0-9]*\) .*phase=queued.*/\1/p' |
    head -1)
[ -n "$qid" ] || fail "the queued request is not listed:
$out"
done_out=$(ask list-done) || fail "list-done was refused while a start queued"
printf '%s\n' "$done_out" | grep -qF "JOB id=$qid " &&
    fail "a queued request was already reported as finished:
$done_out"
# ...and reading the endings did not answer or steal it.
out=$(ask list-jobs) || fail "list-jobs was refused after list-done"
printf '%s\n' "$out" | grep -qF "JOB id=$qid " ||
    fail "list-done took a live job out of list-jobs:
$out"

# 8. Cancelled: the finish is a failure with a reason, and it is a finish, so
#    it is in the view.
ask cancel "$qid" >/dev/null 2>&1 || fail "cancel of $qid was refused"
n=0
while [ "$n" -lt 120 ]; do
    says | grep -qE "^job $qid start slow\.service result=failed " && break
    n=$((n + 1))
    sleep 0.1
done
wait "$waiter" 2>/dev/null
wait "$stopper" 2>/dev/null
out=$(ask list-done) || fail "list-done was refused after cancel"
printf '%s\n' "$out" | grep -qF \
    "JOB id=$qid verb=start unit=slow.service result=failed reason=\"the request was cancelled\"" ||
    fail "the cancelled request's row is not the log's sentence:
$out"

# 9. The ring is a window of 16, not a history: heap more finishes than it
#    holds and the oldest is gone while the newest is present, in order.
i=0
while [ "$i" -lt 20 ]; do
    ask start gone.service >/dev/null 2>&1
    i=$((i + 1))
done
n=0
while [ "$n" -lt 120 ]; do
    [ "$(says | grep -cE '^job [0-9]+ start gone\.service result=failed ')"         -ge 20 ] && break
    n=$((n + 1))
    sleep 0.1
done
newest=$(says | grep -oE '^job [0-9]+' | tail -1 | sed 's/^job //')
out=$(ask list-done) || fail "list-done was refused at the end"
# Counted without `wc -l`: on musl's BusyBox it pads the number with spaces,
# and a padded 16 compared to 16 is a test that fails on the right answer.
rows=$(printf '%s\n' "$out" | sed '/^outcomes listed$/d' | awk 'END { print NR }')
[ "$rows" = 16 ] || fail "the view kept $rows rows, not 16:
$out"
ids=$(printf '%s\n' "$out" | sed -n 's/^JOB id=\([0-9]*\) .*/\1/p')
oldest=$(printf '%s\n' "$ids" | head -1)
[ "$oldest" = "$((newest - 15))" ] ||
    fail "the window starts at $oldest, want $((newest - 15)) (newest $newest)"
printf '%s\n' "$out" | grep -qF "JOB id=$newest " ||
    fail "the newest finish is not in the view:
$out"
out2=$(ask list-done 16) || fail "list-done 16 was refused"
[ "$(printf '%s\n' "$out2" | sed '/^outcomes listed$/d')" = \
    "$(printf '%s\n' "$out" | sed '/^outcomes listed$/d')" ] ||
    fail "the default count and the ring's size disagree:
$out2"

echo "ok: the view of the endings is the log's own sentences, in order"
