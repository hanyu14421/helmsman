#!/bin/sh
# The control socket, end to end: handshake, list, status, stop/start,
# restart, a bad command, and shutdown taking the manager down.
set -eu

bin=$1
ctl=$2
wrk=$(mktemp -d)
trap 'kill "$mgr" 2>/dev/null || true; rm -rf "$wrk"' EXIT

fail() {
    echo "FAIL: $*" >&2
    exit 1
}

sock=$wrk/control
cat > "$wrk/base.service" <<UNIT
[Service]
Type=internal
UNIT
cat > "$wrk/second.service" <<UNIT
[Unit]
BindsTo=base
[Service]
Type=internal
UNIT

# Units for the environment and signal cases are written before the manager
# starts: there is no dynamic load verb yet, so the unit list is fixed at boot.
cat > "$wrk/envwrite.sh" <<'SH'
#!/bin/sh
printf '%s' "${HELMSMAN_TEST_VAR-unset}" > "$1"
SH
chmod +x "$wrk/envwrite.sh"
cat > "$wrk/envcheck.service" <<UNIT
[Service]
Type=oneshot
AutoStart=false
ExecStart=/bin/sh $wrk/envwrite.sh $wrk/env.out
UNIT
cat > "$wrk/envwin.service" <<UNIT
[Service]
Type=oneshot
AutoStart=false
Environment=HELMSMAN_TEST_VAR=from-unit
ExecStart=/bin/sh $wrk/envwrite.sh $wrk/env2.out
UNIT
cat > "$wrk/sleeper.service" <<UNIT
[Service]
AutoStart=false
ExecStart=/bin/sleep 30
UNIT

"$bin" --allow-non-pid1 --control="$sock" \
    --unit="$wrk/base.service" --unit="$wrk/second.service" \
    --unit="$wrk/envcheck.service" --unit="$wrk/envwin.service" \
    --unit="$wrk/sleeper.service" >"$wrk/mgr.log" 2>&1 &
mgr=$!

i=0
while [ ! -S "$sock" ]; do
    i=$((i + 1))
    [ "$i" -lt 100 ] || fail "the control socket never appeared"
    sleep 0.05
done

# --- list and status --------------------------------------------------------
out=$("$ctl" --socket="$sock" list) || fail "list failed"
case $out in
*base.service=started*) ;;
*) fail "list did not report the base service: $out" ;;
esac
case $out in
*second.service=started*) ;;
*) fail "list did not report the dependent: $out" ;;
esac

out=$("$ctl" --socket="$sock" status base) || fail "status failed"
case $out in
*"base.service started"*) ;;
*) fail "status did not report started: $out" ;;
esac
case $out in
*"pid=-1"*) ;;
*) fail "an internal service should have no pid: $out" ;;
esac

out=$("$ctl" --socket="$sock" version) || fail "version failed"
case $out in
*"protocol 1"*) ;;
*) fail "version did not name the protocol: $out" ;;
esac

# --- stop takes the dependent, start brings it back -------------------------
# second.service says BindsTo=base, so the stop reaches it. Requires= alone
# would not: that is a start gate, and systemd behaves the same way.
"$ctl" --socket="$sock" stop base >/dev/null || fail "stop failed"
out=$("$ctl" --socket="$sock" status second)
case $out in
*"second.service stopped"*) ;;
*) fail "stopping the base did not stop the dependent: $out" ;;
esac

"$ctl" --socket="$sock" start second >/dev/null || fail "start failed"
out=$("$ctl" --socket="$sock" status base)
case $out in
*"base.service started"*) ;;
*) fail "starting the dependent did not start the requirement: $out" ;;
esac

# --- setenv reaches the next child, and only the next child ----------------

# One argv element, two words inside it: the rest of the line is the value.
"$ctl" --socket="$sock" setenv "HELMSMAN_TEST_VAR=two words" >/dev/null ||
    fail "setenv failed"
out=$("$ctl" --socket="$sock" env) || fail "env failed"
case $out in
*"HELMSMAN_TEST_VAR=two words"*) ;;
*) fail "env did not show the variable: $out" ;;
esac

"$ctl" --socket="$sock" start envcheck >/dev/null ||
    fail "starting the env check failed"
i=0
while [ ! -s "$wrk/env.out" ]; do
    i=$((i + 1))
    [ "$i" -lt 100 ] || fail "the env check never wrote its result"
    sleep 0.05
done
got=$(cat "$wrk/env.out")
if [ "$got" != "two words" ]; then
    fail "the child did not inherit the control-set variable: [$got] len=${#got} bytes=$(wc -c < "$wrk/env.out")"
fi

"$ctl" --socket="$sock" start envwin >/dev/null || fail "starting envwin failed"
i=0
while [ ! -s "$wrk/env2.out" ]; do
    i=$((i + 1))
    [ "$i" -lt 100 ] || fail "envwin never wrote its result"
    sleep 0.05
done
got=$(cat "$wrk/env2.out")
if [ "$got" != "from-unit" ]; then
    fail "Environment= did not override the control environment: [$got] len=${#got}"
fi

"$ctl" --socket="$sock" unsetenv HELMSMAN_TEST_VAR >/dev/null ||
    fail "unsetenv failed"
out=$("$ctl" --socket="$sock" env)
[ "$out" = "none" ] || fail "the variable survived unsetenv: $out"
if "$ctl" --socket="$sock" unsetenv HELMSMAN_TEST_VAR >/dev/null 2>&1; then
    fail "unsetenv of a missing variable reported success"
fi
if "$ctl" --socket="$sock" setenv "1BAD=x" >/dev/null 2>&1; then
    fail "setenv accepted an invalid name"
fi

# --- signal reaches the child, and a dead one is refused -------------------
"$ctl" --socket="$sock" start sleeper >/dev/null || fail "starting sleeper failed"
out=$("$ctl" --socket="$sock" status sleeper)
case $out in
*"pid=-1"*) fail "the sleeper has no pid, signal would go nowhere: $out" ;;
*) ;;
esac
"$ctl" --socket="$sock" signal sleeper TERM >/dev/null || fail "signal failed"
i=0
while :; do
    out=$("$ctl" --socket="$sock" status sleeper)
    case $out in
    *pid=-1*) break ;;
    esac
    i=$((i + 1))
    [ "$i" -lt 100 ] || fail "the sleeper ignored SIGTERM: $out"
    sleep 0.05
done
case $out in
*terminated-by-signal*) ;;
*) fail "the stop reason did not name the signal: $out" ;;
esac
# A control connection's fd must not survive into a service. If it does, the
# epoll registration outlives close() and a level-triggered HUP spins the
# manager: every command after the first service start then times out. Enough
# sequential commands to catch both the spin and any per-connection leak.
i=0
while [ "$i" -lt 10 ]; do
    "$ctl" --socket="$sock" list >/dev/null || fail "list failed after $i rounds"
    i=$((i + 1))
done

if "$ctl" --socket="$sock" signal sleeper TERM >/dev/null 2>&1; then
    fail "signalling a stopped service reported success"
fi
if "$ctl" --socket="$sock" signal sleeper NOSUCHSIG >/dev/null 2>&1; then
    fail "an unknown signal reported success"
fi

# Unloading follows the same rules as stopping: only a quiescent unit that
# nothing else names goes away.
"$ctl" --socket="$sock" start sleeper >/dev/null || fail "restarting sleeper failed"
if "$ctl" --socket="$sock" unload sleeper >/dev/null 2>&1; then
    fail "unloading a running unit reported success"
fi
"$ctl" --socket="$sock" signal sleeper TERM >/dev/null || fail "second signal failed"
i=0
while :; do
    out=$("$ctl" --socket="$sock" status sleeper)
    case $out in
    *pid=-1*) break ;;
    esac
    i=$((i + 1))
    [ "$i" -lt 100 ] || fail "the sleeper ignored the second SIGTERM: $out"
    sleep 0.05
done
"$ctl" --socket="$sock" unload sleeper >/dev/null || fail "unloading a stopped unit failed"
out=$("$ctl" --socket="$sock" list)
case $out in
*sleeper.service*) fail "the unloaded unit is still listed: $out" ;;
*) ;;
esac

# --- load and unload at run time -------------------------------------------
cat > "$wrk/late.service" <<UNIT
[Service]
Type=oneshot
AutoStart=false
ExecStart=/bin/sh $wrk/envwrite.sh $wrk/late.out
UNIT
out=$("$ctl" --socket="$sock" load "$wrk/late.service") || fail "load failed"
case $out in
*"loaded late.service"*) ;;
*) fail "load did not confirm the unit: $out" ;;
esac
out=$("$ctl" --socket="$sock" list)
case $out in
*late.service=stopped*) ;;
*) fail "the loaded unit is not listed: $out" ;;
esac
[ ! -e "$wrk/late.out" ] || fail "load started the unit"

# The name is taken now: a second load is a refusal, not a duplicate.
if "$ctl" --socket="$sock" load "$wrk/late.service" >/dev/null 2>&1; then
    fail "loading the same unit twice reported success"
fi
if "$ctl" --socket="$sock" load "$wrk/nope.service" >/dev/null 2>&1; then
    fail "loading a missing file reported success"
fi

"$ctl" --socket="$sock" start late >/dev/null || fail "starting the loaded unit failed"
i=0
while [ ! -s "$wrk/late.out" ]; do
    i=$((i + 1))
    [ "$i" -lt 100 ] || fail "the loaded unit never ran"
    sleep 0.05
done

# --- errors are errors ------------------------------------------------------
if "$ctl" --socket="$sock" status ghost >/dev/null 2>&1; then
    fail "status of a missing unit reported success"
fi
if "$ctl" --socket="$sock" frobnicate >/dev/null 2>&1; then
    fail "an unknown command reported success"
fi

if "$ctl" --socket="$sock" signal base NOSUCHSIG >/dev/null 2>&1; then
    fail "an unknown signal name was accepted"
fi
if "$ctl" --socket="$sock" load /nonexistent/unit.service >/dev/null 2>&1; then
    fail "loading a missing file reported success"
fi
if "$ctl" --socket="$sock" unload second >/dev/null 2>&1; then
    fail "unloading an active unit reported success"
fi

# --- shutdown ---------------------------------------------------------------
"$ctl" --socket="$sock" shutdown >/dev/null || fail "shutdown failed"
i=0
while kill -0 "$mgr" 2>/dev/null; do
    i=$((i + 1))
    [ "$i" -lt 100 ] || fail "the manager did not exit after shutdown"
    sleep 0.05
done
wait "$mgr" || true
grep -q "control socket listening" "$wrk/mgr.log" || fail "the socket was never logged"

# --- a path that is not ours is not a stale socket --------------------------
# Taking over a socket left by a previous boot is the intent; deleting a
# regular file that happens to sit at that path would be destroying somebody
# else's data to make room for ours.
printf 'do not delete me\n' > "$wrk/occupied"
"$bin" --allow-non-pid1 --control="$wrk/occupied" \
    --runtime-dir="$wrk/rt2" --state-dir="$wrk/st2" \
    >"$wrk/occupied.log" 2>&1 &
occupied_mgr=$!
i=0
while ! grep -q "not available" "$wrk/occupied.log" 2>/dev/null; do
    i=$((i + 1))
    if [ "$i" -ge 100 ]; then
        kill "$occupied_mgr" 2>/dev/null || true
        fail "the occupied control path was never reported"
    fi
    sleep 0.05
done
[ -f "$wrk/occupied" ] || fail "the manager deleted a file it did not create"
grep -q "not this manager's socket" "$wrk/occupied.log" ||
    fail "no explanation for refusing the occupied path"
kill "$occupied_mgr" 2>/dev/null || true
wait "$occupied_mgr" 2>/dev/null || true

echo "control: all cases passed"
