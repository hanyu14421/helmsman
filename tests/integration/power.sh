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

echo "power: ok"
