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
# Eight cells, each a different shape of the same question:
#   1. one child, one fork, the unit stops cleanly and the child is adopted
#   2. a double fork: the intermediate shell is adopted too, and so is what it
#      left behind -- both pids are named in the log
#   3. several services daemonizing at once do not confuse each other
#   4. a helper that dies of a signal is reported with that signal
#   5. none of it moves a unit's state: the unit that left them is stopped and
#      stays stopped
#   6. a helper that exits on a status rather than a signal is reported with it
#   7. generations: a service that restarts leaves its older children behind,
#      and their deaths do not reach the generation now running
#   8. the manager still exits on request with adopted processes still running,
#      and does not kill them on the way out
set -eu

bin=$1
ctl=$2
wrk=$(mktemp -d)
mgr=""
# Every process this file starts, killed here: the leftovers it names, the ones
# a generation recorded, and the child that is deliberately still running when
# the manager exits. A test that leaves half-minute sleeps behind ruins the
# machine it runs on and the cells that run after it.
cleanup_leftovers() {
    if [ -n "${live:-}" ]; then
        kill -TERM "$live" 2>/dev/null || true
    fi
    if [ -f "$wrk/gen.pids" ]; then
        while read -r p; do
            [ -n "$p" ] && kill -TERM "$p" 2>/dev/null || true
        done <"$wrk/gen.pids" || true
    fi
}
trap 'if [ -n "$mgr" ]; then kill "$mgr" 2>/dev/null || true; fi
      cleanup_leftovers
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

# 2. A real double fork, written as a script because both pids have to survive
# a layer of quoting: the outer shell backgrounds an inner shell and exits, so
# the inner shell is orphaned while still running; the inner shell keeps a
# sleep of its own in the background and then exec()s into another, so it does
# not die before this file gets to it. A subshell in the foreground
# (`( ... )`) would be waited for by the outer shell and reaped by it, and only
# the last process would ever reach us -- which is what the previous version of
# this cell measured while claiming the opposite.
#
# Both layers are killed by this file and both death lines are asserted: an
# intermediate that died on its own would still be reaped (as a zombie handed
# over when its parent exits), so "adopted while alive" is only provable by
# killing it later and reading signal 15 off its line.
cat >"$wrk/double.sh" <<SH
#!/bin/sh
sh -c 'sleep 30 & echo \$! >"$wrk/double-final.pid"; exec sleep 30' &
echo \$! >"$wrk/double-mid.pid"
exit 0
SH
cat >"$units/double.service" <<UNIT
[Service]
Type=simple
ExecStart=/bin/sh $wrk/double.sh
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

cat >"$wrk/gen.sh" <<SH
#!/bin/sh
sleep 30 & echo \$! >>"$wrk/gen.pids"
exit 0
SH
cat >"$units/gen.service" <<UNIT
[Service]
Type=simple
AutoStart=false
Restart=always
RestartSec=200ms
RestartLimit=-1
ExecStart=/bin/sh $wrk/gen.sh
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
wait_file "$wrk/double-mid.pid"
wait_file "$wrk/double-final.pid"
wait_file "$wrk/many-a.pid"
wait_file "$wrk/many-b.pid"
forker=$(cat "$wrk/forker.pid")
double_mid=$(cat "$wrk/double-mid.pid")
double=$(cat "$wrk/double-final.pid")
[ "$double_mid" != "$double" ] ||
    fail "the double fork recorded one pid twice: $double_mid"
a=$(cat "$wrk/many-a.pid")
b=$(cat "$wrk/many-b.pid")

# 5. The units that left them are stopped, and their leftovers are not theirs to
# keep: state is per unit, not per process tree.
"$ctl" --socket="$sock" list >"$wrk/list" 2>&1 || fail "list failed"
for u in forker double many-a many-b; do
    grep -q "$u.service=stopped" "$wrk/list" ||
        fail "$u.service is not stopped after its own exit: $(cat "$wrk/list")"
done

# The leftovers, killed on purpose: the manager has to say so, with the
# status the child ended on. The intermediate shell of the double fork is in
# this list because it was adopted alive -- its line can only read signal 15 if
# that is true. The
# intermediate shell of the double fork is not killed: it ended on its own,
# before any of this, which is the second half of what that cell is for.
kill -TERM "$forker" "$double" "$double_mid" "$a" "$b" 2>/dev/null || true
wait_line "adopted process $forker ended (exit -1, signal 15)"
wait_line "adopted process $double ended (exit -1, signal 15)"
wait_line "adopted process $double_mid ended (exit -1, signal 15)"
wait_line "adopted process $a ended (exit -1, signal 15)"
wait_line "adopted process $b ended (exit -1, signal 15)"

# 6. An exit status, not a signal, is reported as one: the advisory is not a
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

# 7. Generations. A service that restarts leaves the older generation's
# children behind, and they outlive the generation that made them. When one of
# them dies the log must name it, and nothing else may move: the service now
# running is a different generation, and its state is its own. The pidfile is
# appended to rather than overwritten so that "a second generation happened" is
# a fact this file can wait for instead of a race it hopes to win.
"$ctl" --socket="$sock" start gen.service >/dev/null 2>&1 ||
    fail "could not start gen.service"
wait_file "$wrk/gen.pids"
first=$(head -1 "$wrk/gen.pids")
i=0
while [ "$(wc -l <"$wrk/gen.pids")" -lt 2 ]; do
    i=$((i + 1))
    [ "$i" -gt 200 ] && fail "gen.service never reached a second generation"
    sleep 0.05
done
second=$(sed -n '2p' "$wrk/gen.pids")
[ "$first" != "$second" ] || fail "both generations kept the same child pid"
kill -TERM "$first" 2>/dev/null || true
wait_line "adopted process $first ended (exit -1, signal 15)"
"$ctl" --socket="$sock" list >"$wrk/list" 2>&1 || fail "list failed"
grep -q "gen.service=failed" "$wrk/list" &&
    fail "an older generation's child marked the running one failed: $(cat "$wrk/list")"
"$ctl" --socket="$sock" stop gen.service >/dev/null 2>&1 || true

# 8. The manager exits on request with an adopted process still running: they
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

# The child outlived the manager: that is the promise this cell keeps, so it is
# asserted before the cleanup takes it away.
kill -0 "$live" 2>/dev/null ||
    fail "the manager killed an adopted child on its way out"
cleanup_leftovers

echo "adopt: ok"
