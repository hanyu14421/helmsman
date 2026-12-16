#!/bin/sh
# What the manager does with the processes its services leave behind.
#
# A service that forks and exits hands its children to init -- unless the
# manager is PID 1, which is the reaper of everything in its namespace. The
# subreaper call exists so the other modes behave like PID 1 instead of like a
# bystander: the daemonized process reparents to us, we reap it, and we can say
# when it died. Without it none of this file would have anything to observe,
# which is the point: `Type=forking` cannot be built on a manager that cannot
# see a non-child die.
#
# Six cells, each a different shape of the same question:
#   1. one child, one fork, the unit stops cleanly and the child is adopted
#   2. a double fork: the intermediate is adopted too, and neither is the unit
#   3. several services daemonizing at once do not confuse each other
#   4. a helper that dies of a signal is reported with that signal
#   5. none of it moves a unit's state: the unit that left them is stopped and
#      stays stopped
#   6. the manager still exits on request with adopted processes still running
set -eu

bin=$1
ctl=$2
wrk=$(mktemp -d)
mgr=""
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

units=$wrk/units
mkdir -p "$units"

# 1. The plain shape: fork once, print the child's pid, exit 0. The child is
# orphaned by its own parent and adopted by the manager.
cat >"$units/forker.service" <<UNIT
[Service]
Type=simple
ExecStart=/bin/sh -c 'sleep 30 & echo \$! >$wrk/forker.pid; exit 0'
UNIT

# 2. The double fork: the subshell exits immediately, so the final process is
# orphaned twice over.
cat >"$units/double.service" <<UNIT
[Service]
Type=simple
ExecStart=/bin/sh -c '(sleep 30 & echo \$! >$wrk/double.pid) ; exit 0'
UNIT

# 3. Two more of the same, started together: adoption is per process, and the
# manager must not attribute one service's leftover to another.
cat >"$units/many-a.service" <<UNIT
[Service]
Type=simple
ExecStart=/bin/sh -c 'sleep 30 & echo \$! >$wrk/many-a.pid; exit 0'
UNIT
cat >"$units/many-b.service" <<UNIT
[Service]
Type=simple
ExecStart=/bin/sh -c 'sleep 30 & echo \$! >$wrk/many-b.pid; exit 0'
UNIT

# 4. A helper that ends on an exit status rather than a signal: the record has
# to carry which one, and "signal 15" is not a template every line repeats.
cat >"$units/exiter.service" <<UNIT
[Service]
Type=simple
AutoStart=false
ExecStart=/bin/sh -c 'sh -c "exit 7" & echo \$! >$wrk/exiter.pid; exit 0'
UNIT

sock=$wrk/control
"$bin" --allow-non-pid1 --unit-dir="$units" --control="$sock" \
    >"$wrk/mgr.log" 2>&1 &
mgr=$!
log=$wrk/mgr.log

i=0
while [ ! -S "$sock" ]; do
    i=$((i + 1))
    [ "$i" -gt 100 ] && fail "the control socket never appeared"
    sleep 0.05
done

wait_file() {
    i=0
    while [ ! -s "$1" ]; do
        i=$((i + 1))
        [ "$i" -gt 200 ] && fail "no pid in $1"
        sleep 0.05
    done
}

wait_line() {
    i=0
    while ! grep -q "$1" "$log"; do
        i=$((i + 1))
        [ "$i" -gt 200 ] && fail "the log never said: $1"
        sleep 0.05
    done
}

wait_file "$wrk/forker.pid"
wait_file "$wrk/double.pid"
wait_file "$wrk/many-a.pid"
wait_file "$wrk/many-b.pid"
forker=$(cat "$wrk/forker.pid")
double=$(cat "$wrk/double.pid")
a=$(cat "$wrk/many-a.pid")
b=$(cat "$wrk/many-b.pid")

# 5. The units that left them are stopped, and their leftovers are not theirs to
# keep: state is per unit, not per process tree.
"$ctl" --socket="$sock" list >"$wrk/list" 2>&1 || fail "list failed"
for u in forker double many-a many-b; do
    grep -q "$u.service=stopped" "$wrk/list" ||
        fail "$u.service is not stopped after its own exit: $(cat "$wrk/list")"
done

# 6. Kill each leftover and watch the manager say so, with the status.
kill -TERM "$forker" "$double" "$a" "$b" 2>/dev/null || true
wait_line "adopted process $forker ended (exit -1, signal 15)"
wait_line "adopted process $double ended (exit -1, signal 15)"
wait_line "adopted process $a ended (exit -1, signal 15)"
wait_line "adopted process $b ended (exit -1, signal 15)"

# An exit status, not a signal, is reported as one: the advisory is not a
# template that always says "signal 15".
"$ctl" --socket="$sock" start exiter.service >/dev/null 2>&1 ||
    fail "could not start exiter.service"
# The pid is in the file only once the shell has written it. Reading it
# straight after `start` was the same mistake as the stale pidfile below, in
# the other direction: the file did not exist yet, the pattern became
# "adopted process  ended", and the wait could only run out.
wait_file "$wrk/exiter.pid"
wait_line "adopted process $(cat "$wrk/exiter.pid") ended (exit 7, signal 0)"

# None of the above may have disturbed a unit.
"$ctl" --socket="$sock" list >"$wrk/list" 2>&1 || fail "list failed"
grep -q "forker.service=stopped" "$wrk/list" ||
    fail "an adopted death moved a unit: $(cat "$wrk/list")"

# The old wording must be gone: it called normal traffic a warning.
grep -q "reaped unknown child" "$log" &&
    fail "an adopted process was still called an unknown child"

# 6. The manager exits on request with an adopted process still running: they
# are not its to wait for.
#
# The pidfile from the first run is still on disk and still holds the pid that
# was killed two steps ago, so waiting for "a file with a pid in it" would read
# the corpse and call this case green on a fast machine, red on a slow one --
# which is exactly what the distro matrix did (four cells of eight). Remove it
# first: then the only way the wait can end is the new shell writing the new
# pid, and `live` is a process this case started.
rm -f "$wrk/many-b.pid"
"$ctl" --socket="$sock" start many-b.service >/dev/null 2>&1 ||
    fail "could not start many-b.service again"
wait_file "$wrk/many-b.pid"
live=$(cat "$wrk/many-b.pid")
[ "$live" != "$b" ] ||
    fail "the pidfile still names the first run's child ($b): the wait read a corpse"
# kill -0 on a pid the shell has just written can still lose a race with the
# child's own exec on a loaded runner, so it gets the same bounded patience as
# every other wait in this file.
i=0
while ! kill -0 "$live" 2>/dev/null; do
    i=$((i + 1))
    [ "$i" -gt 100 ] && fail "the second many-b child is not running"
    sleep 0.05
done
kill -TERM "$mgr" 2>/dev/null || true
i=0
while kill -0 "$mgr" 2>/dev/null; do
    i=$((i + 1))
    [ "$i" -gt 200 ] && fail "the manager did not exit with a live adopted child"
    sleep 0.05
done
mgr=""

echo "adopt: ok"
