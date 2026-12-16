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
# Ten cells, one shared idea of what counts as proof. "The process was still
# there a moment later" is not proof of anything -- a process that was never
# adopted also survives. So each cell is judged on four harder questions:
#
#   PPid      the orphan's parent is the manager's pid, read out of /proc
#             afterwards. This is the adoption itself, not a side effect of it.
#   absence   /proc/<pid> is gone once the death line is in the log. A zombie
#             would still have a directory, so this separates "reaped" from
#             "forgotten quietly".
#   once      each adopted pid appears in exactly one line. Twice would mean
#             two owners of the same death, which per-process bookkeeping is
#             supposed not to have.
#   nothing moves  a unit's restart count stays put, the pid it is running
#             stays the pid it is running, and a death in an older generation
#             is not a failure of the one now on -- asserted as `started` with
#             its own pid, not as "anything but failed".
#
#   1. one child, one fork, the unit stops cleanly and the child is adopted
#   2. a double fork: the intermediate shell is adopted too, and so is what it
#      left behind -- both pids are named in the log
#   3. depth: two layers between the service and its grandchild both exit, and
#      the grandchild still lands on the manager rather than on init
#   4. twenty services daemonizing at once do not confuse each other
#   5. none of it moves a unit's state or its restart count
#   6. a helper that exits on a status rather than a signal is reported with it
#   7. stop does not chase an orphan: a unit is not a process tree
#   8. generations: an older generation's child is named when it dies, and the
#      generation now running keeps its pid and its restart count
#   9. the manager exits on request with adopted processes still running, does
#      not kill them on the way out, and stops being their parent
#  10. the log says each of these once, and never calls it an unknown child
set -eu

bin=$1
ctl=$2
wrk=$(mktemp -d)
mgr=""
log=$wrk/mgr.log

# Every process this file starts, killed here: the leftovers each cell names,
# the ones a generation recorded, the fan-out, and the child that is
# deliberately still running when the manager exits. A test that leaves
# half-minute sleeps behind ruins the machine it runs on and every cell after
# it, so the list is written as the pids appear rather than assembled by hand.
cleanup_leftovers() {
    if [ -n "${live:-}" ]; then
        kill -TERM "$live" 2>/dev/null || true
    fi
    if [ -f "$wrk/pids" ]; then
        while read -r p; do
            [ -n "$p" ] && kill -TERM "$p" 2>/dev/null || true
        done <"$wrk/pids" || true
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

# A pid is a claim until something says it is there: every read of a pidfile in
# this file goes through here, both because the shell may not have written it
# yet and because a stale file from an earlier cell would answer with a corpse.
wait_file() {
    _w=0
    while [ ! -s "$1" ]; do
        _w=$((_w + 1))
        [ "$_w" -gt 200 ] && fail "no pid in $1"
        sleep 0.05
    done
}

wait_line() {
    _w=0
    while ! grep -q "$1" "$log"; do
        _w=$((_w + 1))
        [ "$_w" -gt 200 ] && fail "the log never said: $1"
        sleep 0.05
    done
}

ppid_of() {
    sed -n 's/^PPid:[[:space:]]*//p' "/proc/$1/status" 2>/dev/null || true
}

# Adoption takes a moment after the fork: the write to the pidfile and the
# parent's exit are two events, and the read can land between them.
wait_ppid() {
    _w=0
    while [ "$(ppid_of "$1")" != "$mgr" ]; do
        _w=$((_w + 1))
        if [ "$_w" -gt 200 ]; then
            for _p in "$1" "$(ppid_of "$1")"; do
                [ -n "$_p" ] && {
                    echo "--- process $_p ---" >&2
                    grep -E '^(Name|State|PPid|Pid):' "/proc/$_p/status" >&2
                    tr '\0' ' ' <"/proc/$_p/cmdline" >&2
                    echo >&2
                }
            done
            fail "process $1 has PPid $(ppid_of "$1"), not the manager ($mgr)"
        fi
        sleep 0.05
    done
}

wait_gone() {
    _w=0
    while [ -e "/proc/$1" ]; do
        _w=$((_w + 1))
        [ "$_w" -gt 200 ] &&
            fail "process $1 is still in /proc after its death was logged"
        sleep 0.05
    done
}

# The whole line this file waits for, not just the pid: a line that names the
# process and gets the status wrong is a worse failure than a missing line.
expect_death() {
    _w=0
    while ! grep -qF "adopted process $1 ended (exit $2, signal $3)" "$log"; do
        _w=$((_w + 1))
        if [ "$_w" -gt 200 ]; then
            # Say what the process was doing while the wait ran out: a zombie
            # and a process that never existed are two different bugs, and the
            # line they should have produced looks the same from here.
            echo "--- process $1 when this wait ran out ---" >&2
            grep -E '^(Name|State|PPid|Pid):' "/proc/$1/status" 2>/dev/null ||
                echo "not in /proc" >&2
            fail "the log never said: adopted process $1 ended (exit $2, signal $3)"
        fi
        sleep 0.05
    done
    wait_gone "$1"
    n=$(grep -cF "adopted process $1 " "$log" || true)
    [ "$n" = 1 ] || fail "process $1 was adopted $n times, not once"
}

# `status` is the only view that carries the restart count and the pid, so the
# cells that assert "nothing moved" read it and compare the fields.
expect_status() {
    line=$("$ctl" --socket="$sock" status "$1" 2>&1) ||
        fail "status $1 failed: $line"
    [ "$line" = "$1 $2 $3 pid=$4 restarts=$5 install=${6:-disabled}" ] ||
        fail "$1: expected '$2 $3 pid=$4 restarts=$5', got: $line"
}

state_of() {
    "$ctl" --socket="$sock" status "$1" 2>/dev/null | cut -d' ' -f2
}

record() {
    echo "$1" >>"$wrk/pids"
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
# the last process would ever reach us.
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

# 3. Depth. The service starts a middle layer and leaves; the middle layer
# starts two grandchildren and leaves too. Nothing is left between the
# grandchildren and the manager but a dead parent and a dead grandparent, so a
# manager that is not a subreaper hands them to pid 1 and never sees them die.
# Their PPid is what says which of the two happened.
cat >"$wrk/deep.sh" <<SH
#!/bin/sh
sh "$wrk/deep-mid.sh" &
exit 0
SH
cat >"$wrk/deep-mid.sh" <<SH
#!/bin/sh
echo \$$ >"$wrk/deep-mid.pid"
sleep 30 & echo \$! >"$wrk/deep-leaf.pid"
sleep 30 & echo \$! >"$wrk/deep-second.pid"
exit 0
SH
cat >"$units/deep.service" <<UNIT
[Service]
Type=simple
ExecStart=/bin/sh $wrk/deep.sh
UNIT

# 4. Twenty at once. Adoption is per process, and a per-process table is the
# only thing that cannot lose one, hand one to the wrong unit, or record the
# same death twice. Two units would have passed a table with one slot; twenty
# is past the point where "it happened to work" means anything.
fan=20
i=1
while [ "$i" -le "$fan" ]; do
    n=$(printf '%02d' "$i")
    cat >"$units/fan-$n.service" <<UNIT
[Service]
Type=simple
ExecStart=/bin/sh -c 'sleep 30 & echo \$! >$wrk/fan-$n.pid; exit 0'
UNIT
    i=$((i + 1))
done

# 6. A helper that ends on an exit status rather than a signal: the record has
# to carry which one, and "signal 15" is not a template every line repeats.
cat >"$units/exiter.service" <<UNIT
[Service]
Type=simple
AutoStart=false
ExecStart=/bin/sh -c 'sh -c "exit 7" & echo \$! >$wrk/exiter.pid; exit 0'
UNIT

# 7. A unit that keeps running and leaves a child behind, so `stop` has a live
# unit to stop and a child that is not the unit's to kill.
cat >"$units/holder.service" <<UNIT
[Service]
Type=simple
AutoStart=false
ExecStart=/bin/sh -c 'sleep 30 & echo \$! >$wrk/holder.pid; exec sleep 30'
UNIT

# 8. Generations. The generation number is not guessed from a restart loop: the
# first generation leaves a marker and exits, the second sees the marker and
# stays instead of exiting, so "the generation now running" is a process this
# file can look at for as long as it likes. Both generations keep one child and
# record their own main pid, which is what makes `status` able to be compared
# against a known value rather than against "not failed".
#
# The second generation waits by being a sleep, not by looping on a file: a
# shell loop that sleeps by running /bin/sleep leaves its last child behind
# whenever the loop is cut short, and that child becomes one more orphan for the
# manager to name -- a line this file would then have to explain.
cat >"$wrk/gen.sh" <<SH
#!/bin/sh
echo \$$ >>"$wrk/gen.main.pids"
sleep 30 & echo \$! >>"$wrk/gen.pids"
if [ ! -e "$wrk/gen.second" ]; then
    echo "second generation" >"$wrk/gen.second"
    exit 0
fi
exec sleep 30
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
    >"$log" 2>&1 &
mgr=$!

i=0
while [ ! -S "$sock" ]; do
    i=$((i + 1))
    [ "$i" -gt 100 ] && fail "the control socket never appeared"
    sleep 0.05
done

for f in forker double-mid double-final deep-mid deep-leaf deep-second; do
    wait_file "$wrk/$f.pid"
done
forker=$(cat "$wrk/forker.pid")
double_mid=$(cat "$wrk/double-mid.pid")
double=$(cat "$wrk/double-final.pid")
deep_mid=$(cat "$wrk/deep-mid.pid")
deep_leaf=$(cat "$wrk/deep-leaf.pid")
deep_second=$(cat "$wrk/deep-second.pid")
[ "$double_mid" != "$double" ] ||
    fail "the double fork recorded one pid twice: $double_mid"

# The middle layer of the deep cell is deliberately absent from this list: it
# exits, which is what makes its two children orphans in the first place, so
# there is no process left to ask about a parent. What is asserted is the other
# end of the story -- that the grandchildren became the manager's.
for p in "$forker" "$double_mid" "$deep_leaf" "$deep_second"; do
    record "$p"
    wait_ppid "$p"
done
record "$deep_mid"
# The last layer of the double fork is *not* an orphan yet: its parent, the
# intermediate shell, is still alive, and a child of a live parent belongs to
# that parent. Adoption is something that happens when a parent dies, not when
# a grandparent does, so this pid is asserted later -- after the shell that
# owns it is killed and the manager inherits it.
record "$double"
[ "$(ppid_of "$double")" = "$double_mid" ] ||
    fail "the double fork's last layer is not its shell's child (PPid $(ppid_of "$double"))"
[ "$deep_leaf" != "$deep_second" ] ||
    fail "the middle layer recorded one pid twice: $deep_leaf"

# 4. The fan-out: twenty pids, all different, all children of the manager, all
# belonging to a unit that is already stopped.
j=1
while [ "$j" -le "$fan" ]; do
    n=$(printf '%02d' "$j")
    wait_file "$wrk/fan-$n.pid"
    j=$((j + 1))
done
i=1
while [ "$i" -le "$fan" ]; do
    n=$(printf '%02d' "$i")
    p=$(cat "$wrk/fan-$n.pid")
    record "$p"
    wait_ppid "$p"
    i=$((i + 1))
done
distinct=$(cat "$wrk"/fan-[0-9][0-9].pid | sort -u | wc -l | tr -d ' ')
[ "$distinct" = "$fan" ] ||
    fail "the $fan services produced $distinct distinct children"

# 5. The units that left them are stopped, and their numbers are their own: a
# death the manager reaped on behalf of nobody must not count as a restart of
# anything, and a stopped unit has no pid to show.
for u in forker double deep; do
    expect_status "$u.service" stopped normal -1 0
done
i=1
while [ "$i" -le "$fan" ]; do
    expect_status "fan-$(printf '%02d' "$i").service" stopped normal -1 0
    i=$((i + 1))
done

# 1-4. Killed on purpose, and the manager says so with the status each one
# ended on. Signal 15 is the only status that can be read off a process that
# was alive when it was killed a moment earlier.
for p in "$forker" "$double_mid" "$deep_leaf" \
    "$deep_second"; do
    kill -TERM "$p" 2>/dev/null || true
done
i=1
while [ "$i" -le "$fan" ]; do
    kill -TERM "$(cat "$wrk"/fan-$(printf '%02d' "$i").pid)" 2>/dev/null || true
    i=$((i + 1))
done
expect_death "$forker" -1 15
expect_death "$double_mid" -1 15
expect_death "$deep_mid" 0 0
expect_death "$deep_leaf" -1 15
expect_death "$deep_second" -1 15

# Now that the shell that owned it is dead, the last layer of the double fork
# is the manager's -- and only now, which is the point of not asserting it
# earlier. Its death is read off the same way.
wait_ppid "$double"
kill -TERM "$double" 2>/dev/null || true
expect_death "$double" -1 15
i=1
while [ "$i" -le "$fan" ]; do
    expect_death "$(cat "$wrk"/fan-$(printf '%02d' "$i").pid)" -1 15
    i=$((i + 1))
done

# 5. Still nothing moved: twenty-six deaths later, the units that left them are
# stopped with no pid and no restart counted.
expect_status forker.service stopped normal -1 0
expect_status deep.service stopped normal -1 0

# 6. An exit status, not a signal, is reported as one: the advisory is not a
# template that always says "signal 15".
"$ctl" --socket="$sock" start exiter.service >/dev/null 2>&1 ||
    fail "could not start exiter.service"
wait_file "$wrk/exiter.pid"
exiter=$(cat "$wrk/exiter.pid")
record "$exiter"
expect_death "$exiter" 7 0
expect_status exiter.service stopped normal -1 0

# 7. `stop` does not chase an orphan. A unit owns a main process, not the tree
# that process built: stopping the unit is about the unit, and a child it left
# behind is not the unit's to kill. The child is orphaned by that very stop --
# its parent is gone -- so this cell also shows the adoption happening at a
# moment the manager did not choose, which is the only kind of adoption there
# is.
"$ctl" --socket="$sock" start holder.service >/dev/null 2>&1 ||
    fail "could not start holder.service"
wait_file "$wrk/holder.pid"
orphan=$(cat "$wrk/holder.pid")
record "$orphan"
"$ctl" --socket="$sock" stop holder.service >/dev/null 2>&1 ||
    fail "could not stop holder.service"
expect_status holder.service stopped stop-requested -1 0
kill -0 "$orphan" 2>/dev/null ||
    fail "stop killed a child the unit had already left behind"
wait_ppid "$orphan"
kill -TERM "$orphan" 2>/dev/null || true
expect_death "$orphan" -1 15

# 8. Generations. The first generation exits and is restarted; the second stays
# and refuses to leave. Its child and the first generation's child are both
# alive; one of them is the manager's and one is not. The unit is `started`,
# with the second generation's pid and one restart to its name -- not "anything
# other than failed".
"$ctl" --socket="$sock" start gen.service >/dev/null 2>&1 ||
    fail "could not start gen.service"
wait_file "$wrk/gen.second"
i=0
while [ "$(wc -l <"$wrk/gen.pids" | tr -d ' ')" -lt 2 ]; do
    i=$((i + 1))
    [ "$i" -gt 200 ] && fail "gen.service never reached a second generation"
    sleep 0.05
done
gen_first_child=$(sed -n '1p' "$wrk/gen.pids")
gen_main=$(sed -n '2p' "$wrk/gen.main.pids")
gen_child=$(sed -n '2p' "$wrk/gen.pids")
[ "$gen_first_child" != "$gen_child" ] ||
    fail "both generations kept the same child pid: $gen_child"
record "$gen_first_child"
record "$gen_child"
# Only one of the two is an orphan: the first generation exited, so the child it
# left belongs to the manager, while the child of the second is the child of a
# live parent and belongs to that parent. Asserting both the same way would be
# asserting that adoption is a property of a pid rather than of a parent dying.
wait_ppid "$gen_first_child"
[ "$(ppid_of "$gen_child")" = "$gen_main" ] ||
    fail "the current generation's child is parented by $(ppid_of "$gen_child"), not by gen.sh ($gen_main)"
expect_status gen.service started normal "$gen_main" 1

# The older generation's child dies while the newer one is running. The death
# is named, the running generation keeps its pid, and its restart count does
# not move: this is the line a table keyed by pid gets wrong by writing the
# record onto whichever unit happens to be running.
kill -TERM "$gen_first_child" 2>/dev/null || true
expect_death "$gen_first_child" -1 15
expect_status gen.service started normal "$gen_main" 1
kill -0 "$gen_child" 2>/dev/null ||
    fail "an older generation's death took the current one's child with it"

# Stop the unit: the main process is killed, the unit says who asked for it, and
# the child it left is not the manager's to kill -- the same rule as cell 7, now
# with a live unit in front of it.
"$ctl" --socket="$sock" stop gen.service >/dev/null 2>&1 ||
    fail "could not stop gen.service"
i=0
while [ "$(state_of gen.service)" != stopped ]; do
    i=$((i + 1))
    [ "$i" -gt 200 ] && fail "gen.service never stopped"
    sleep 0.05
done
expect_status gen.service stopped stop-requested -1 0
kill -0 "$gen_child" 2>/dev/null ||
    fail "stopping the unit killed the child it had abandoned"
# Now that gen.sh is gone the child has no parent but the manager: the same
# reparenting as everywhere else, at the moment this file chose to cause it.
wait_ppid "$gen_child"
kill -TERM "$gen_child" 2>/dev/null || true
expect_death "$gen_child" -1 15

# 9. The manager exits on request with an adopted process still running: they
# are not its to wait for, and they stop being its children.
#
# The pidfile from the first run is still on disk and still holds the pid this
# file killed earlier, so waiting for "a file with a pid in it" would read
# the corpse and call this case green on a fast machine, red on a slow one.
# Remove it first: then the only way the wait can end is the new shell writing
# the new pid, and `live` is a process this case started.
rm -f "$wrk/fan-02.pid"
"$ctl" --socket="$sock" start fan-02.service >/dev/null 2>&1 ||
    fail "could not start fan-02.service again"
wait_file "$wrk/fan-02.pid"
live=$(cat "$wrk/fan-02.pid")
wait_ppid "$live"
old_mgr=$mgr
kill -TERM "$mgr" 2>/dev/null || true
i=0
while kill -0 "$mgr" 2>/dev/null; do
    i=$((i + 1))
    [ "$i" -gt 200 ] && fail "the manager did not exit with a live adopted child"
    sleep 0.05
done
mgr=""

# The child outlived the manager: that is the promise this cell keeps, so it is
# asserted before the cleanup takes it away. And it is no longer parented by
# the manager -- it was never the manager's to wait for, which is why the exit
# did not have to care about it.
kill -0 "$live" 2>/dev/null ||
    fail "the manager killed an adopted child on its way out"
[ "$(ppid_of "$live")" != "$old_mgr" ] ||
    fail "the child still has the dead manager as its parent"

# 10. The log says each of these once and nothing else: no death recorded twice,
# no death missing, and no line left that calls normal traffic an unknown child.
total=$(grep -c "adopted process " "$log" || true)
want=$(wc -l <"$wrk/pids" | tr -d ' ')
if [ "$total" != "$want" ]; then
    grep -o "adopted process [0-9]*" "$log" | awk '{print $3}' |
        sort >"$wrk/logged"
    sort "$wrk/pids" >"$wrk/recorded"
    echo "--- adopted but not recorded ---" >&2
    comm -23 "$wrk/logged" "$wrk/recorded" >&2
    echo "--- recorded but not adopted ---" >&2
    comm -13 "$wrk/logged" "$wrk/recorded" >&2
    fail "$total adoption lines for $want adopted processes"
fi
grep -q "reaped unknown child" "$log" &&
    fail "an adopted process was still called an unknown child"

cleanup_leftovers

echo "adopt: ok"
