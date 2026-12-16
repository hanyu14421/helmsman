#!/bin/sh
# Type=forking: the unit is a daemon the program handed off to, and the only
# question a start has to answer is which process that is.
#
# The launcher's exit is not the unit's exit, so every cell here is one answer
# to "who is the unit now":
#   1. the clean handover: launcher exits 0, the pid file names a live child,
#      the unit is STARTED and its stop reaches that child
#   2. the launcher fails: there is no daemon, and its own status is the reason
#   3. the launcher is fine and no pid ever appears: the start budget ends it
#   4. the pid file names a process that is already dead
#   5. the pid file names a process that began before this start did -- a stale
#      file, or a pid the kernel has handed out again -- and that process must
#      survive the refusal
#   6. a stop while the launcher is still running ends the launcher
#   7. the daemon ends by itself and the unit says so, without being mistaken
#      for an adopted leftover
set -eu

bin=$1
ctl=$2
wrk=$(mktemp -d)
mgr=""
trap 'if [ -n "$mgr" ]; then kill "$mgr" 2>/dev/null || true; fi
      rm -rf "$wrk"' EXIT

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

# 1. The plain shape: fork once, name the child, exit 0.
cat >"$units/handed.service" <<UNIT
[Service]
Type=forking
PIDFile=$wrk/handed.pid
ExecStart=/bin/sh -c 'sleep 30 & echo \$! >$wrk/handed.pid; exit 0'
UNIT

# 2. A launcher that fails: the daemon it claims never appears.
cat >"$units/broken.service" <<UNIT
[Service]
Type=forking
PIDFile=$wrk/broken.pid
ExecStart=/bin/sh -c 'exit 3'
UNIT

# 3. A launcher that exits 0 and writes nothing.
cat >"$units/silent.service" <<UNIT
[Service]
Type=forking
PIDFile=$wrk/silent.pid
TimeoutStartSec=1
ExecStart=/bin/sh -c 'exit 0'
UNIT

# 4. A pid file that names a process already gone: the file is written from a
# pid the shell waited for, so the number is certain to be dead by the time the
# manager reads it.
cat >"$units/deadpid.service" <<UNIT
[Service]
Type=forking
PIDFile=$wrk/dead.pid
ExecStart=/bin/sh -c 'sleep 0.02 & dead=\$!; wait \$dead; echo \$dead >$wrk/dead.pid; exit 0'
UNIT

# 5. A pid file that names a process older than this start. $$ of the manager's
# own launcher shell would do, but the point is that the pid belongs to
# something that must not be signalled: it is this script's own shell.
stale_pid=$$
cat >"$units/stale.service" <<UNIT
[Service]
Type=forking
PIDFile=$wrk/stale.pid
ExecStart=/bin/sh -c 'echo $stale_pid >$wrk/stale.pid; exit 0'
UNIT

# 6. A launcher that stays: nothing has forked, and a stop ends it.
cat >"$units/lingering.service" <<UNIT
[Service]
Type=forking
PIDFile=$wrk/lingering.pid
TimeoutStartSec=30
ExecStart=/bin/sleep 30
UNIT

# 9. A launcher that dies of a signal: the launcher's own death is the answer,
# and it is not a timeout.
cat >"$units/signalled.service" <<UNIT
[Service]
Type=forking
PIDFile=$wrk/signalled.pid
ExecStart=/bin/sh -c 'kill -TERM \$\$'
UNIT

# 10. A stop that arrives while the start is waiting for its pid file: there is
# nothing to signal, and the stop must finish rather than wait out the budget.
cat >"$units/waiting.service" <<UNIT
[Service]
Type=forking
PIDFile=$wrk/waiting.pid
TimeoutStartSec=30
ExecStart=/bin/sh -c 'exit 0'
UNIT

# 11. A pid file with something else in it: not a race, and not waited out.
cat >"$units/junk.service" <<UNIT
[Service]
Type=forking
PIDFile=$wrk/junk.pid
ExecStart=/bin/sh -c 'echo abc >$wrk/junk.pid; exit 0'
UNIT

# 12. A daemon the manager cannot reap, because its parent is still alive: the
# pid file is the only thing that knows it exists, and the stop has to notice
# it is gone rather than signal a number that may now mean somebody else.
cat >"$wrk/stray.sh" <<'HELPER'
#!/bin/sh
# The pid file is this script's job, and this script stays: the daemon it
# starts is never reparented to the manager, so its death never arrives as a
# SIGCHLD there. `wait` is what keeps the corpse from lingering.
sleep 30 &
d=$!
echo "$d" >"$1"
wait "$d"
sleep 300
HELPER
chmod +x "$wrk/stray.sh"
cat >"$units/notours.service" <<UNIT
[Service]
Type=forking
PIDFile=$wrk/notours.pid
ExecStart=/bin/sh -c '$wrk/stray.sh $wrk/notours.pid & exit 0'
UNIT

# 8. The file exists and is empty before the pid arrives: a daemon that
# truncates its file first is a moment away from an answer, not broken, so the
# start must wait rather than reject what it read.
cat >"$units/latewrite.service" <<UNIT
[Service]
Type=forking
PIDFile=$wrk/late.pid
ExecStart=/bin/sh -c ': >$wrk/late.pid; (sleep 0.3; sleep 30 & echo \$! >$wrk/late.pid) & exit 0'
UNIT

# 7. A daemon that ends on its own, soon after the handover.
cat >"$units/shortlived.service" <<UNIT
[Service]
Type=forking
PIDFile=$wrk/short.pid
ExecStart=/bin/sh -c 'sleep 3 & echo \$! >$wrk/short.pid; exit 0'
UNIT

# 13. A daemon two forks away: the pid the file names was never this manager's
# child, and only the file says it exists.
cat >"$wrk/deep.sh" <<'HELPER'
#!/bin/sh
# The subshell forks the daemon and exits at once, so the daemon is a
# grandchild of the launcher and is reparented to the manager twice: once when
# the launcher exits, once when the subshell does. Nothing about that chain is
# visible in a pid, which is the point -- the file is the whole answer.
(sleep 30 &
 echo $! >"$1") &
exit 0
HELPER
chmod +x "$wrk/deep.sh"
cat >"$units/deep.service" <<UNIT
[Service]
Type=forking
PIDFile=$wrk/deep.pid
ExecStart=/bin/sh $wrk/deep.sh $wrk/deep.pid
UNIT

# 14. A pid file path that can never hold a pid: a directory. It exists, so it
# is not a race, and the start must end rather than wait out the whole budget.
mkdir -p "$wrk/isdir.pid"
cat >"$units/isdir.service" <<UNIT
[Service]
Type=forking
PIDFile=$wrk/isdir.pid
TimeoutStartSec=30
ExecStart=/bin/sh -c 'exit 0'
UNIT

# 15. The same answer for a file that never ends: /dev/zero has no pid in it and
# the reader must stop at its bound instead of reading forever.
cat >"$units/zero.service" <<UNIT
[Service]
Type=forking
PIDFile=/dev/zero
TimeoutStartSec=30
ExecStart=/bin/sh -c 'exit 0'
UNIT

# 16. A second generation. The daemon of the first is the one whose start time
# this unit knows; if that identity were carried into the restart, the stop of
# the second daemon would call it a stranger and refuse to end it.
cat >"$units/reborn.service" <<UNIT
[Service]
Type=forking
PIDFile=$wrk/reborn.pid
Restart=always
RestartSec=50ms
ExecStart=/bin/sh -c 'sleep 30 & echo \$! >$wrk/reborn.pid; exit 0'
UNIT

# 17. The daemon is adopted and then ExecStartPost= fails: the start failed, so
# the daemon it adopted is not left running unowned.
cat >"$units/postfail.service" <<UNIT
[Service]
Type=forking
PIDFile=$wrk/postfail.pid
ExecStart=/bin/sh -c 'sleep 30 & echo \$! >$wrk/postfail.pid; exit 0'
ExecStartPost=/bin/false
UNIT

# 18. A daemon that names itself after the start budget is over. A start that
# has failed cannot adopt a process afterwards, so the answer must stay
# "failed" -- and the stop that follows must not signal it.
cat >"$units/toolate.service" <<UNIT
[Service]
Type=forking
PIDFile=$wrk/toolate.pid
TimeoutStartSec=1
ExecStart=/bin/sh -c '(sleep 2; sleep 30 & echo \$! >$wrk/toolate.pid) & exit 0'
UNIT

# 19. A pid file naming the manager itself: older than any start it makes, so
# it must be refused -- and the proof that "refused" does not mean "signalled"
# is that the manager is still there afterwards.
cat >"$units/selfnamed.service" <<UNIT
[Service]
Type=forking
PIDFile=$wrk/selfnamed.pid
ExecStart=/bin/sh -c 'echo \$PPID >$wrk/selfnamed.pid; exit 0'
UNIT

# 20. A second start of a unit that already had a daemon: the new launcher is
# a process this manager forked and knows by pid, and the identity recorded for
# the previous generation must not be compared against it -- an old start time
# would call the new launcher a stranger and let the stop leave it running.
cat >"$wrk/twice.sh" <<'HELPER'
#!/bin/sh
# First run: fork the daemon and exit. Second run: stay, so the stop arrives
# while this process is the only one the unit has.
if [ -f "$1/mark" ]; then
    echo $$ >"$1/launcher.pid"
    sleep 30
    exit 0
fi
: >"$1/mark"
sleep 30 &
echo $! >"$1/pidfile"
exit 0
HELPER
chmod +x "$wrk/twice.sh"
mkdir -p "$wrk/twice"
cat >"$units/twice.service" <<UNIT
[Service]
Type=forking
PIDFile=$wrk/twice/pidfile
TimeoutStartSec=30
ExecStart=/bin/sh $wrk/twice.sh $wrk/twice
UNIT

# 21. A pid file that is not a file. A FIFO has no writer until somebody opens
# it for writing, and open(2) on one waits for that writer -- in the manager's
# single event loop that wait is the whole system waiting, with SIGTERM sitting
# in a signalfd. The start must be refused before any read, and the manager
# must still be answering afterwards.
mkfifo "$wrk/pipe.pid"
cat >"$units/pipe.service" <<UNIT
[Service]
Type=forking
PIDFile=$wrk/pipe.pid
TimeoutStartSec=5
ExecStart=/bin/sh -c 'exit 0'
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

wait_state() {
    i=0
    while :; do
        "$ctl" --socket="$sock" list >"$wrk/list" 2>&1 || fail "list failed"
        grep -q "$1" "$wrk/list" && return 0
        # `list` answers in one bounded line and silently stops when that line
        # fills: with twenty-one units the last ones are simply not in it. Ask
        # about this unit alone before calling its state missing.
        "$ctl" --socket="$sock" status "${1%%=*}" >"$wrk/one" 2>&1 || true
        grep -q "^${1%%=*} ${1#*=} " "$wrk/one" && return 0
        i=$((i + 1))
        [ "$i" -gt 200 ] && fail "$1 never appeared: $(cat "$wrk/list")"
        sleep 0.05
    done
}

wait_gone() {
    i=0
    while kill -0 "$1" 2>/dev/null; do
        i=$((i + 1))
        [ "$i" -gt 200 ] && fail "process $1 is still running"
        sleep 0.05
    done
}

# 1. The handover. The unit is started only because the pid file answered, so
# the state is the observation: "started" cannot be reached on the launcher's
# exit alone.
wait_state "handed.service=started"
wait_file "$wrk/handed.pid"
daemon=$(cat "$wrk/handed.pid")
kill -0 "$daemon" 2>/dev/null || fail "the daemon named in the pid file is not up"
grep -q "daemon $daemon took over" "$log" ||
    fail "the handover was not reported"
"$ctl" --socket="$sock" stop handed.service >/dev/null 2>&1 ||
    fail "stopping handed.service failed"
wait_gone "$daemon"
wait_state "handed.service=stopped"

# 2. The launcher's own failure is the reason, and it is not a timeout: the
# process existed and exited by itself.
wait_state "broken.service=failed"
grep -q "the launcher ended (exit 3, signal 0)" "$log" ||
    fail "the failed launcher was not reported with its status"

# 3. Nothing was named: the start budget is what ends the wait.
wait_state "silent.service=failed"
grep -q "no pid in $wrk/silent.pid" "$log" ||
    fail "the missing pid file was not reported"

# 4. A dead pid in the file is a failed start, not a wait.
wait_state "deadpid.service=failed"
grep -q "which is not running" "$log" ||
    fail "a pid file naming a dead process was not refused"

# 5. A pid older than the start is refused -- and not signalled. Both halves
# are the point: the file is evidence, not a command.
wait_state "stale.service=failed"
grep -q "which began before this start did" "$log" ||
    fail "a stale pid was not refused"
kill -0 "$stale_pid" 2>/dev/null ||
    fail "the manager signalled a process the pid file merely named"

# 6. A stop while the launcher runs: there is no daemon yet, and the stop still
# finishes.
"$ctl" --socket="$sock" start lingering.service >/dev/null 2>&1 ||
    fail "could not start lingering.service"
"$ctl" --socket="$sock" stop lingering.service >/dev/null 2>&1 ||
    fail "stopping a still-starting forking unit failed"
wait_state "lingering.service=stopped"

# 7. The daemon's own end is the unit's end: it was adopted, so the reap names
# it as the main process rather than as a leftover.
wait_state "shortlived.service=started"
short=$(cat "$wrk/short.pid")
wait_state "shortlived.service=stopped"
grep -q "adopted process $short" "$log" &&
    fail "the unit's own daemon was reported as an adopted leftover"

# 8. The empty pid file was waited out, and the daemon that finally wrote it is
# the unit.
"$ctl" --socket="$sock" start latewrite.service >/dev/null 2>&1 ||
    fail "could not start latewrite.service"
wait_state "latewrite.service=started"
wait_file "$wrk/late.pid"
late=$(cat "$wrk/late.pid")
kill -0 "$late" 2>/dev/null || fail "the late-written daemon is not running"
"$ctl" --socket="$sock" stop latewrite.service >/dev/null 2>&1 ||
    fail "stopping latewrite.service failed"
wait_gone "$late"

# 9. The launcher's death by a signal is reported as one.
wait_state "signalled.service=failed"
grep -q "the launcher ended (exit -1, signal 15)" "$log" ||
    fail "a launcher killed by a signal was not reported as one"

# 10. The waiting start is ended by the stop, not by its budget: the launcher is
# gone and no pid ever appeared, so there is nothing to signal and nothing to
# wait for.
"$ctl" --socket="$sock" start waiting.service >/dev/null 2>&1 ||
    fail "could not start waiting.service"
"$ctl" --socket="$sock" stop waiting.service >/dev/null 2>&1 ||
    fail "stopping waiting.service failed"
wait_state "waiting.service=stopped"

# 11. Junk in the file is a failed start, named as such.
wait_state "junk.service=failed"
grep -q "does not hold a pid" "$log" ||
    fail "a pid file with junk in it was not refused"

# 12. The unreapable daemon: adopted by its pid, then killed behind the
# manager's back. Its death arrives as no SIGCHLD at all, so the stop is where
# it is noticed -- and the number is not signalled.
wait_state "notours.service=started"
wait_file "$wrk/notours.pid"
stray=$(cat "$wrk/notours.pid")
kill -KILL "$stray" 2>/dev/null || fail "could not kill the stray daemon"
i=0
while kill -0 "$stray" 2>/dev/null; do
    i=$((i + 1))
    [ "$i" -gt 100 ] && fail "the stray daemon did not die"
    sleep 0.05
done
"$ctl" --socket="$sock" stop notours.service >/dev/null 2>&1 ||
    fail "stopping notours.service failed"
wait_state "notours.service=stopped"
grep -q "pid $stray is gone" "$log" ||
    fail "the stop did not notice that its daemon was gone"

# 13. Two forks away. Nothing about the daemon was ever this manager's child;
# the file is the only evidence, and the stop has to reach through it.
"$ctl" --socket="$sock" start deep.service >/dev/null 2>&1 ||
    fail "could not start deep.service"
wait_state "deep.service=started"
wait_file "$wrk/deep.pid"
deep=$(cat "$wrk/deep.pid")
kill -0 "$deep" 2>/dev/null || fail "the grandchild daemon is not running"
"$ctl" --socket="$sock" stop deep.service >/dev/null 2>&1 ||
    fail "stopping deep.service failed"
wait_gone "$deep"
wait_state "deep.service=stopped"

# 14. A path that can never hold a pid: the start ends by itself, in the time a
# read takes, not after a budget of waiting for a file that is already there.
before=$(date +%s)
"$ctl" --socket="$sock" start isdir.service >/dev/null 2>&1 ||
    fail "could not start isdir.service"
wait_state "isdir.service=failed"
after=$(date +%s)
[ $((after - before)) -lt 10 ] ||
    fail "a pid file that is a directory was waited out for $((after - before))s"
grep -q "PIDFile= $wrk/isdir.pid is not a regular file" "$log" ||
    fail "a directory named as a pid file was not refused as one"

# 15. A file with no end. The reader's bound is what makes this a failure
# instead of a hang; the cell would time out rather than fail if it were not.
"$ctl" --socket="$sock" start zero.service >/dev/null 2>&1 ||
    fail "could not start zero.service"
wait_state "zero.service=failed"
grep -q "PIDFile= /dev/zero is not a regular file" "$log" ||
    fail "/dev/zero as a pid file was not refused"

# 16. The second generation. Its daemon began after the first generation's
# launcher, but this unit's recorded identity is the second launcher's -- and
# the stop of the second daemon is only possible because the first
# generation's number was forgotten with it.
"$ctl" --socket="$sock" start reborn.service >/dev/null 2>&1 ||
    fail "could not start reborn.service"
wait_state "reborn.service=started"
wait_file "$wrk/reborn.pid"
first=$(cat "$wrk/reborn.pid")
kill -KILL "$first" 2>/dev/null || fail "could not kill the first daemon"
wait_gone "$first"
i=0
while :; do
    second=$(cat "$wrk/reborn.pid" 2>/dev/null || echo "")
    if [ -n "$second" ] && [ "$second" != "$first" ] &&
        kill -0 "$second" 2>/dev/null; then
        break
    fi
    i=$((i + 1))
    [ "$i" -gt 300 ] && fail "the restarted unit never produced a new daemon"
    sleep 0.05
done
wait_state "reborn.service=started"
"$ctl" --socket="$sock" stop reborn.service >/dev/null 2>&1 ||
    fail "stopping the second generation failed"
wait_gone "$second"
wait_state "reborn.service=stopped"

# 17. Adopted, then the start's own last step fails: the daemon it had just
# taken over is ended with the start, not left running with nobody's name on it.
"$ctl" --socket="$sock" start postfail.service >/dev/null 2>&1 ||
    fail "could not start postfail.service"
wait_state "postfail.service=failed"
wait_file "$wrk/postfail.pid"
postp=$(cat "$wrk/postfail.pid")
wait_gone "$postp"
grep -q "postfail.service: ExecStartPost failed" "$log" ||
    fail "the failed ExecStartPost= was not reported"

# 18. Too late is not "adopted later". The start failed for want of a pid file;
# a daemon that writes one after that is a stranger to this start, so the state
# stays failed and the stop does not signal what was never taken over.
"$ctl" --socket="$sock" start toolate.service >/dev/null 2>&1 ||
    fail "could not start toolate.service"
wait_state "toolate.service=failed"
wait_file "$wrk/toolate.pid"
late=$(cat "$wrk/toolate.pid")
sleep 0.3
# `list` answers in one bounded line and stops when it fills; by this many
# units the question has to be asked about this unit alone.
"$ctl" --socket="$sock" status toolate.service >"$wrk/one" 2>&1 || true
grep -q "^toolate.service failed " "$wrk/one" ||
    fail "a pid file that arrived after the failure changed the unit's state"
grep -q "daemon $late took over" "$log" &&
    fail "a failed start adopted a daemon that named itself afterwards"
"$ctl" --socket="$sock" stop toolate.service >/dev/null 2>&1 ||
    fail "stopping a failed forking unit failed"
kill -0 "$late" 2>/dev/null ||
    fail "the stop signalled a process that was never adopted"
kill -KILL "$late" 2>/dev/null || true

# 19. A pid file naming the manager. Refused, and the manager outlives the
# refusal: the one process a stop must never reach is the one doing the stop.
"$ctl" --socket="$sock" start selfnamed.service >/dev/null 2>&1 ||
    fail "could not start selfnamed.service"
wait_state "selfnamed.service=failed"
grep -q "names pid $mgr, which is this manager" "$log" ||
    fail "the manager's own pid in a pid file was not refused"
kill -0 "$mgr" 2>/dev/null ||
    fail "the manager did not survive a pid file naming it"

# 20. Generation two's launcher is not generation one's daemon. The first
# generation is adopted and stopped, so an identity was recorded; the second
# generation never forks, so the stop has only the launcher to end. If the old
# start time were still attached to the unit, that stop would call the launcher
# a stranger and leave it running.
"$ctl" --socket="$sock" start twice.service >/dev/null 2>&1 ||
    fail "could not start twice.service"
wait_state "twice.service=started"
wait_file "$wrk/twice/pidfile"
gen1=$(cat "$wrk/twice/pidfile")
kill -0 "$gen1" 2>/dev/null || fail "the first generation's daemon is not up"
"$ctl" --socket="$sock" stop twice.service >/dev/null 2>&1 ||
    fail "stopping the first generation failed"
wait_gone "$gen1"
wait_state "twice.service=stopped"
"$ctl" --socket="$sock" start twice.service >/dev/null 2>&1 ||
    fail "could not start twice.service again"
wait_file "$wrk/twice/launcher.pid"
gen2=$(cat "$wrk/twice/launcher.pid")
kill -0 "$gen2" 2>/dev/null || fail "the second launcher did not start"
"$ctl" --socket="$sock" stop twice.service >/dev/null 2>&1 ||
    fail "stopping the second generation failed"
wait_state "twice.service=stopped"
wait_gone "$gen2"
grep -q "pid $gen2 is another process now" "$log" &&
    fail "the second launcher was judged by the first generation's start time"

# 21. The FIFO was refused by name, and the manager is still answering: the
# failure mode this guards against is not "wrong state", it is a manager that
# opened the pipe and stopped existing for everyone else.
wait_state "pipe.service=failed"
grep -q "is not a regular file" "$log" ||
    fail "a FIFO pid file was not refused as not a regular file"
kill -0 "$mgr" 2>/dev/null || fail "the manager died on a FIFO pid file"
"$ctl" --socket="$sock" status handed.service >/dev/null 2>&1 ||
    fail "the manager stopped answering after a FIFO pid file"

# The manager still exits on request with the far end of cell 1 gone.
kill -TERM "$mgr" 2>/dev/null || true
i=0
while kill -0 "$mgr" 2>/dev/null; do
    i=$((i + 1))
    [ "$i" -gt 200 ] && fail "the manager did not exit"
    sleep 0.05
done
mgr=""

echo "forking: ok"
