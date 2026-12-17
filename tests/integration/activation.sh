#!/bin/sh
# A start nobody asked for still has an outcome, and it is said out loud.
#
# A `start` typed by a person ends in a job's answer line. A unit the machine
# brought up -- at boot, to satisfy a Gate=, because of Ask=, a connection, a
# timer, the restart policy -- has no client to answer, and before these lines
# existed its outcome could only be inferred from the state words that followed.
# So each cause below is exercised twice over: the line must appear with the
# right cause, and it must appear exactly once per start.
#
# Two things are asserted that a "does the line exist" test would miss:
#
#   * a client's own start gets no activation line -- its answer is the job's,
#     and a second line for the same start would be a second truth;
#   * a start that is still on its way says nothing. A unit parked on a Gate=
#     must not be reported as failed simply because it is not up yet.
#
# Usage: tests/integration/activation.sh <helmsman> <helmsmanctl>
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
    sed -n '1,240p' "$wrk/mgr.log" >&2 2>/dev/null
    echo "--- units ---" >&2
    for f in "$units"/*; do
        echo "### $f" >&2
        cat "$f" >&2
    done
    exit 1
}

unit() {
    name=$1
    shift
    printf '%s\n' "$@" >"$units/$name"
}

wait_log() {
    what=$1
    n=0
    while [ "$n" -lt 120 ]; do
        grep -qF -- "$what" "$wrk/mgr.log" 2>/dev/null && return 0
        n=$((n + 1))
        sleep 0.1
    done
    fail "$what never appeared"
}

# Exactly one line, and exactly the one asked for: a second copy means the
# mark was spent twice, which would make every count in the log wrong.
once() {
    what=$1
    n=$(grep -cF -- "$what" "$wrk/mgr.log" 2>/dev/null)
    [ "$n" = 1 ] || fail "'$what' appears $n time(s), want 1"
}

# Nothing said: for a start that is still on its way, and for a start a client
# asked for.
silent() {
    what=$1
    if grep -qF -- "$what" "$wrk/mgr.log" 2>/dev/null; then
        fail "'$what' was said, and it should not have been"
    fi
}

# 1. Boot. One unit that comes up and one whose exec fails; both are reported,
# and the second says why rather than "failed".
unit booty.service \
    '[Service]' \
    'Run=/bin/sleep 100'
unit badboot.service \
    '[Service]' \
    'Run=/nonexistent/helmsman-activation-test'

# 2. A requirement of a unit a person starts. The dependent has a client
# waiting; the requirement has nobody, and that is exactly the gap.
unit need.service \
    '[Service]' \
    'AtBoot=false' \
    'Run=/bin/sleep 100'
unit user.service \
    '[Unit]' \
    'Gate=need.service' \
    '[Service]' \
    'AtBoot=false' \
    'Run=/bin/sleep 100'

# 3. Ask=: attempted, never awaited.
unit asked.service \
    '[Service]' \
    'AtBoot=false' \
    'Run=/bin/sleep 100'
unit asker.service \
    '[Unit]' \
    'Ask=asked.service' \
    '[Service]' \
    'AtBoot=false' \
    'Run=/bin/sleep 100'

# 4. A connection on a socket, and a timer coming due.
unit conn.socket \
    '[Socket]' \
    "ListenStream=$wrk/conn.sock"
unit conn.service \
    '[Service]' \
    'AtBoot=false' \
    'Run=/bin/sleep 100'
unit tick.timer \
    '[Timer]' \
    'OnActiveSec=1'
unit tick.service \
    '[Service]' \
    'AtBoot=false' \
    'Ready=exit' \
    'Run=/bin/true'

# 5. A start that is still on its way. `blocked` conflicts with a unit that is
# up, so its request is parked in the window a Conflicts= promise leaves open;
# a line written there would report a start that has not begun.
unit up.service \
    '[Service]' \
    'AtBoot=false' \
    'Run=/bin/sleep 100'
unit blocked.service \
    '[Unit]' \
    'Conflicts=up.service' \
    '[Service]' \
    'AtBoot=false' \
    'Run=/bin/sleep 100'

# 6. A start that is asked for while the target is still going down: the
# socket's activation is queued behind the stop, and the queue is not an
# outcome. RunStop= holds the window open long enough to look into.
unit sconn.socket \
    '[Socket]' \
    "ListenStream=$wrk/sconn.sock"
unit sconn.service \
    '[Service]' \
    'AtBoot=false' \
    'Run=/bin/sleep 100' \
    "RunStop=/bin/sh -c 'sleep 1'"

# 7. The restart policy, and a plain client start for the negative case.
unit flap.service \
    '[Service]' \
    'AtBoot=false' \
    'Run=/bin/false' \
    'Restart=on-failure' \
    'RestartLimit=1'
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

wait_log "activation booty.service cause=boot result=ok age="
once "activation booty.service cause=boot result=ok age="

wait_log "activation badboot.service cause=boot result=failed reason="
once "activation badboot.service cause=boot result=failed reason="
grep -F "activation badboot.service cause=boot result=failed reason=" \
    "$wrk/mgr.log" | grep -q 'age=[0-9]*ms$' ||
    fail "the failed boot line has no age"

# A client's start: the job answers, and no activation line is written for the
# unit the client named. The requirement it pulled up is a different unit, and
# that one has no client -- so it does speak.
"$ctl" --socket="$wrk/c.sock" start user.service >/dev/null 2>&1 ||
    fail "start of user.service was refused"
wait_log "activation need.service cause=gate result=ok age="
once "activation need.service cause=gate result=ok age="
wait_log "job "
silent "activation user.service cause="

"$ctl" --socket="$wrk/c.sock" start asker.service >/dev/null 2>&1 ||
    fail "start of asker.service was refused"
wait_log "activation asked.service cause=ask result=ok age="
once "activation asked.service cause=ask result=ok age="

# The connection: the socket unit binds at boot, and one connect is one start.
python3 -c 'import socket,sys
s = socket.socket(socket.AF_UNIX)
s.settimeout(3)
s.connect(sys.argv[1])' "$wrk/conn.sock" || fail "could not connect to conn.sock"
wait_log "activation conn.service cause=socket result=ok age="
once "activation conn.service cause=socket result=ok age="

wait_log "activation tick.service cause=timer result=ok age="
once "activation tick.service cause=timer result=ok age="

# The restart policy brings flap back once and then gives up. The line reports
# the *start*, not the service's health: Ready=simple is up at spawn, so a
# start that then dies inside the same millisecond is still `ok` -- the same
# word a client's `start` of the same unit would have answered with.
"$ctl" --socket="$wrk/c.sock" start flap.service >/dev/null 2>&1 ||
    fail "start of flap.service was refused"
wait_log "activation flap.service cause=restart result=ok age="
once "activation flap.service cause=restart result=ok age="

# A request parked behind a conflict says nothing, and it is a client's
# request, so when the conflict clears it says nothing then either: one start,
# one job line, no activation line at any point.
"$ctl" --socket="$wrk/c.sock" start up.service >/dev/null 2>&1 ||
    fail "start of up.service was refused"
wait_log "service up.service: started"
"$ctl" --socket="$wrk/c.sock" start blocked.service >/dev/null 2>&1
sleep 0.5
silent "activation blocked.service"
"$ctl" --socket="$wrk/c.sock" stop up.service >/dev/null 2>&1 ||
    fail "stop of up.service was refused"
"$ctl" --socket="$wrk/c.sock" stop blocked.service >/dev/null 2>&1
silent "activation blocked.service"

# Queued behind a stop: silence for the length of the stop, then exactly one
# line when the queued start actually happens. A line written at the queueing
# would report a start that has not begun -- and would say `ok` about it,
# because a unit that is merely stopped is not a failed one.
"$ctl" --socket="$wrk/c.sock" start sconn.service >/dev/null 2>&1 ||
    fail "start of sconn.service was refused"
wait_log "service sconn.service: started"
"$ctl" --socket="$wrk/c.sock" stop sconn.service >/dev/null 2>&1 &
stopper=$!
sleep 0.2
python3 -c 'import socket,sys
s = socket.socket(socket.AF_UNIX)
s.settimeout(3)
s.connect(sys.argv[1])' "$wrk/sconn.sock" || fail "could not connect to sconn.sock"
sleep 0.3
silent "activation sconn.service"
wait_log "activation sconn.service cause=socket result=ok age="
# A queued request is not a cancelled start, and the stop settling is not the
# request's outcome: a line saying the start was cancelled by a stop would be
# false about a start that is about to happen.
silent 'activation sconn.service cause=socket result=failed'
# Two lines are expected, not a duplicate: the connection was never accepted
# (the activation was refused while the unit was going down), so the
# level-triggered socket fires again once the service is back. The first line
# carries the age of the queued request; the second is the re-fire.
grep -F "activation sconn.service cause=socket result=ok age=" "$wrk/mgr.log" |
    head -1 | grep -qE 'age=[0-9]{3,}ms$' ||
    fail "the first socket line does not carry the queueing age"
wait "$stopper"

# The negative case with nothing else in the way.
"$ctl" --socket="$wrk/c.sock" start plain.service >/dev/null 2>&1 ||
    fail "start of plain.service was refused"
wait_log "service plain.service: started"
silent "activation plain.service"

echo "ok: every start the machine began said how it ended"
