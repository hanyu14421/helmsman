#!/bin/sh
# The verbs that end a machine: `poweroff`, `reboot`, `halt`, and the signals
# that mean the same three things (ctrl-alt-del is SIGINT; the realtime numbers
# are systemd's). Development mode never calls reboot(2) -- it says what it
# would have done and exits, which is the whole point of --allow-non-pid1.
set -eu

bin=$1
ctl=$2
rt=$3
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

# Start a manager on a fresh unit directory and socket, wait for the socket.
mgr_start() {
    name=$1
    units=$wrk/$name-units
    sock=$wrk/$name.sock
    mkdir -p "$units"
    : >"$wrk/$name.log"
    "$bin" --allow-non-pid1 --unit-dir="$units" --control="$sock" \
        >"$wrk/$name.log" 2>&1 &
    mgr=$!
    i=0
    while [ ! -S "$sock" ]; do
        i=$((i + 1))
        [ "$i" -gt 100 ] && fail "the control socket never appeared ($name)"
        sleep 0.05
    done
    log=$wrk/$name.log
}

mgr_end() {
    kill -TERM "$mgr" 2>/dev/null || true
    wait "$mgr" 2>/dev/null || true
    mgr=""
}

# --- 1. the verb decides, and the reply says which -------------------------
mgr_start poweroff
out=$("$ctl" --socket="$sock" poweroff 2>&1) || fail "poweroff failed: $out"
case $out in
*"Powering off."*) ;;
*) fail "poweroff did not answer with the verb: $out" ;;
esac
wait "$mgr" || fail "the manager did not exit cleanly after poweroff"
mgr=""
grep -q "shutdown: would power off (not pid 1)" "$log" ||
    fail "poweroff did not reach the final action"
grep -q "shutdown: would reboot" "$log" &&
    fail "poweroff asked for the wrong power state"

# --- 2. ctrl-alt-del is a reboot -------------------------------------------
mgr_start cad
kill -INT "$mgr"
wait "$mgr" || fail "the manager did not exit cleanly after SIGINT"
mgr=""
grep -q "received SIGINT (ctrl-alt-del), rebooting" "$log" ||
    fail "ctrl-alt-del was not recognised"
grep -q "shutdown: would reboot (not pid 1)" "$log" ||
    fail "ctrl-alt-del did not ask for a reboot"

# --- 3. halt ---------------------------------------------------------------
mgr_start halt
out=$("$ctl" --socket="$sock" halt 2>&1) || fail "halt failed: $out"
case $out in
*"Halting system."*) ;;
*) fail "halt did not answer with the verb: $out" ;;
esac
wait "$mgr" || fail "the manager did not exit cleanly after halt"
mgr=""
grep -q "shutdown: would halt (not pid 1)" "$log" ||
    fail "halt did not reach the final action"

# --- 4. an immediate signal does not wait for a service that will not leave --
mkdir -p "$wrk/force-units"
cat >"$wrk/force-units/stubborn.service" <<UNIT
[Service]
Type=simple
ExecStart=/bin/sh -c "trap '' TERM; sleep 30"
TimeoutStopSec=60s
UNIT
mgr_start force
"$ctl" --socket="$sock" start stubborn >/dev/null 2>&1 ||
    fail "could not start the stubborn service"
# SIGRTMIN+14 is "power off now" in systemd's numbering: no ExecStop, no
# SIGTERM, no sixty-second wait for a service that has decided to stay.
"$rt" "$mgr" 14 || fail "could not send the immediate poweroff signal"
wait "$mgr" || fail "the manager did not exit cleanly on the immediate signal"
mgr=""
grep -q "shutdown requested by signal: killing what is left" "$log" ||
    fail "the immediate signal did not take the short way out"
grep -q "shutdown: would power off (not pid 1)" "$log" ||
    fail "the immediate signal asked for the wrong power state"

# --- 5. a restart waiting on its timer does not keep the loop alive ---------
# The service has already failed and the manager is holding a timer to bring it
# back in a minute. The machine is going down instead: if the timer survives the
# forced shutdown, the loop waits for it, finds nothing to do when it fires, and
# the manager never exits with every process already dead.
mkdir -p "$wrk/restart-units"
cat >"$wrk/restart-units/flaky.service" <<UNIT
[Service]
Type=simple
ExecStart=/bin/sh -c "echo \$\$ > $wrk/flaky.pid; exec sleep 300"
Restart=always
RestartSec=60s
UNIT
mgr_start restart
"$ctl" --socket="$sock" start flaky >/dev/null 2>&1 ||
    fail "could not start the flaky service"
i=0
while [ ! -s "$wrk/flaky.pid" ]; do
    i=$((i + 1))
    [ "$i" -gt 100 ] && fail "the flaky service never wrote its pid"
    sleep 0.05
done
kill -9 "$(cat "$wrk/flaky.pid")" || fail "could not kill the flaky service"
# The manager saw it die and armed the restart: the log line is the signal that
# the timer exists, since the timer itself is invisible from outside.
i=0
while ! grep -q "service flaky.service: stopped" "$log"; do
    i=$((i + 1))
    [ "$i" -gt 100 ] && fail "the manager never noticed the flaky service dying"
    sleep 0.05
done
"$rt" "$mgr" 14 || fail "could not send the immediate poweroff signal"
i=0
while kill -0 "$mgr" 2>/dev/null; do
    i=$((i + 1))
    [ "$i" -gt 100 ] && fail "the manager is stuck with a restart timer armed"
    sleep 0.1
done
# The unit itself died of SIGKILL before the shutdown started, so the manager
# exits 1 on purpose ("a service ended failed"); what is being tested here is
# that it exits at all, and that it does not restart it on the way out.
wait "$mgr" 2>/dev/null || true
mgr=""
grep -q "service flaky.service: restarting" "$log" &&
    fail "the service was restarted during shutdown"

# --- 6. a forced stop does not wait for a running ExecStop= ----------------
mkdir -p "$wrk/execstop-units"
cat >"$wrk/execstop-units/slowstop.service" <<UNIT
[Service]
Type=simple
ExecStart=/bin/sleep 300
ExecStop=/bin/sleep 60
TimeoutStopSec=60s
UNIT
mgr_start execstop
"$ctl" --socket="$sock" start slowstop >/dev/null 2>&1 ||
    fail "could not start the slowstop service"
"$ctl" --socket="$sock" stop slowstop >/dev/null 2>&1 ||
    fail "could not stop the slowstop service"
# The stop command is running and will not finish for a minute. The immediate
# signal must not wait for it.
"$rt" "$mgr" 14 || fail "could not send the immediate poweroff signal"
i=0
while kill -0 "$mgr" 2>/dev/null; do
    i=$((i + 1))
    [ "$i" -gt 100 ] && fail "the manager waited for a running ExecStop="
    sleep 0.1
done
wait "$mgr" || fail "the manager did not exit cleanly during ExecStop"
mgr=""
grep -q "shutdown requested by signal: killing what is left" "$log" ||
    fail "the forced shutdown did not take the short way out"

# --- 7. an ordinary shutdown, then a forced one ----------------------------
mkdir -p "$wrk/both-units"
cat >"$wrk/both-units/stubborn.service" <<UNIT
[Service]
Type=simple
ExecStart=/bin/sh -c "trap '' TERM; sleep 30"
TimeoutStopSec=60s
UNIT
mgr_start both
"$ctl" --socket="$sock" start stubborn >/dev/null 2>&1 ||
    fail "could not start the stubborn service"
"$ctl" --socket="$sock" shutdown >/dev/null 2>&1 ||
    fail "the ordinary shutdown was refused"
# It is now waiting out a sixty-second stop timeout; the second request is the
# one that ends it.
"$rt" "$mgr" 14 || fail "could not send the immediate poweroff signal"
i=0
while kill -0 "$mgr" 2>/dev/null; do
    i=$((i + 1))
    [ "$i" -gt 100 ] && fail "the forced request did not cut a normal shutdown short"
    sleep 0.1
done
wait "$mgr" || fail "the manager did not exit cleanly after both requests"
mgr=""
grep -q "shutdown: would power off (not pid 1)" "$log" ||
    fail "the forced request did not decide the power state"

# --- 8. the first verb wins ------------------------------------------------
mkdir -p "$wrk/arbs-units"
cp "$wrk/both-units/stubborn.service" "$wrk/arbs-units/stubborn.service"
mgr_start arbs
"$ctl" --socket="$sock" start stubborn >/dev/null 2>&1 ||
    fail "could not start the stubborn service"
out=$("$ctl" --socket="$sock" reboot 2>&1) || fail "reboot failed: $out"
case $out in
*"Rebooting."*) ;;
*) fail "reboot did not answer with the verb: $out" ;;
esac
# A different verb while the machine is already going: it is logged and the
# first one still decides what happens to the machine.
out=$("$ctl" --socket="$sock" poweroff 2>&1) || fail "poweroff failed: $out"
case $out in
*"Rebooting."*) ;;
*) fail "the second verb was answered with itself: $out" ;;
esac
"$rt" "$mgr" 14 || fail "could not send the immediate reboot signal"
i=0
while kill -0 "$mgr" 2>/dev/null; do
    i=$((i + 1))
    [ "$i" -gt 100 ] && fail "the manager did not exit after the arbitrated shutdown"
    sleep 0.1
done
wait "$mgr" || fail "the manager did not exit cleanly after arbitration"
mgr=""
grep -q "shutdown: already reboot (asked by the control socket), ignoring poweroff" "$log" ||
    fail "the vetoed verb was not reported"
grep -q "shutdown: would reboot (not pid 1)" "$log" ||
    fail "the second verb overrode the first"

echo "power: ok"
