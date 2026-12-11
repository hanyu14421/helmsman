#!/bin/sh
# Supervision: real children, real signals, real reaping.
set -eu

bin="$1"
# ExecStart must be absolute, and a caller may hand us a relative path.
helper="$(cd "$(dirname "$2")" && pwd)/$(basename "$2")"
wrk="$(mktemp -d)"
trap 'rm -rf "$wrk"' EXIT

fail() {
    echo "FAIL: $*" >&2
    if [ -n "${log:-}" ] && [ -f "$log" ]; then
        echo "--- log ---" >&2
        cat "$log" >&2
    fi
    exit 1
}

# wait_for FILE TEXT SECONDS
wait_for() {
    i=0
    while [ "$i" -lt "$(( $3 * 20 ))" ]; do
        if [ -f "$1" ] && grep -q "$2" "$1"; then
            return 0
        fi
        sleep 0.05
        i=$((i + 1))
    done
    return 1
}

# --- oneshot that succeeds: run, reap, exit clean ---------------------------
log="$wrk/oneshot.log"
cat > "$wrk/one.service" <<UNIT
[Service]
Type=oneshot
ExecStart=/bin/true
UNIT
"$bin" --allow-non-pid1 --unit="$wrk/one.service" >"$log" 2>&1 || fail "oneshot exited nonzero"
grep -q "stopped (normal)" "$log" || fail "oneshot did not report a normal stop"

# --- internal service: no process, still start/stop cleanly -----------------
log="$wrk/internal.log"
cat > "$wrk/internal.service" <<UNIT
[Service]
Type=internal
UNIT
"$bin" --allow-non-pid1 --unit="$wrk/internal.service" >"$log" 2>&1 &
mgr=$!
wait_for "$log" "started" 5 || fail "internal service did not start"
kill -TERM "$mgr"
wait "$mgr" 2>/dev/null || fail "internal service exited nonzero"
grep -q "stopped (stop-requested)" "$log" || fail "internal service did not stop"

# --- a unit that does not load: exit 2, and say why -------------------------
log="$wrk/badunit.log"
cat > "$wrk/bad.service" <<UNIT
[Service]
Type=simple
ExecStart=/bin/true
Nonsense=1
UNIT
rc=0
"$bin" --allow-non-pid1 --unit="$wrk/bad.service" >"$log" 2>&1 || rc=$?
[ "$rc" -eq 2 ] || fail "a rejected unit exited $rc, want 2"
grep -q "Nonsense" "$log" || fail "the rejection did not name the bad key"

# --- immediate restart (no delay) -------------------------------------------
log="$wrk/fast.log"
cat > "$wrk/fast.service" <<UNIT
[Service]
Type=oneshot
ExecStart=/bin/false
Restart=on-failure
RestartLimit=1
RestartSec=0s
UNIT
if "$bin" --allow-non-pid1 --unit="$wrk/fast.service" >"$log" 2>&1; then
    fail "immediate restart of a failing service exited zero"
fi
grep -q "giving up after 1 restart(s)" "$log" || fail "immediate restart path did not give up"

# --- exec failure is a failure, not a silent success ------------------------
log="$wrk/execfail.log"
cat > "$wrk/execfail.service" <<UNIT
[Service]
Type=oneshot
ExecStart=/nonexistent/program
UNIT
if "$bin" --allow-non-pid1 --unit="$wrk/execfail.service" >"$log" 2>&1; then
    fail "a service whose exec failed reported success"
fi
grep -q "exec failed" "$log" || fail "exec failure was not logged"
grep -q "stopped (exec-failed)" "$log" || fail "exec failure did not reach the state machine"

# --- restart policy: three runs, then give up -------------------------------
log="$wrk/restart.log"
cat > "$wrk/restart.service" <<UNIT
[Service]
Type=oneshot
ExecStart=/bin/false
Restart=on-failure
RestartLimit=2
RestartSec=10ms
UNIT
if "$bin" --allow-non-pid1 --unit="$wrk/restart.service" >"$log" 2>&1; then
    fail "a failing service with Restart=on-failure exited zero"
fi
grep -q "giving up after 2 restart(s)" "$log" || fail "restart limit was not enforced"
runs=$(grep -c "stopped (exited-nonzero)" "$log" || true)
[ "$runs" -eq 3 ] || fail "expected 3 runs before giving up, saw $runs"

# --- SIGTERM to the manager reaches the child -------------------------------
log="$wrk/stop.log"
cat > "$wrk/stop.service" <<UNIT
[Service]
Type=simple
ExecStart=/bin/sleep 30
TimeoutStopSec=5s
UNIT
"$bin" --allow-non-pid1 --unit="$wrk/stop.service" >"$log" 2>&1 &
mgr=$!
wait_for "$log" "started" 5 || fail "service did not start"
kill -TERM "$mgr"
i=0
# 10 s of patience: on a loaded machine a 5 s stop timeout plus scheduling
# delay can outlast a 3 s poll, and this is not what the test is measuring.
while kill -0 "$mgr" 2>/dev/null && [ "$i" -lt 200 ]; do
    sleep 0.05
    i=$((i + 1))
done
if kill -0 "$mgr" 2>/dev/null; then
    kill -KILL "$mgr"
    fail "manager did not exit after SIGTERM (child kept it alive?)"
fi
wait "$mgr" 2>/dev/null || true
grep -q "stopped (stop-requested)" "$log" || fail "child did not die from SIGTERM (inherited mask?)"

# --- SIGTERM is ignored: escalate to SIGKILL --------------------------------
log="$wrk/kill.log"
cat > "$wrk/kill.service" <<UNIT
[Service]
Type=simple
ExecStart=$helper
TimeoutStopSec=300ms
UNIT
"$bin" --allow-non-pid1 --unit="$wrk/kill.service" >"$log" 2>&1 &
mgr=$!
wait_for "$log" "started" 5 || fail "helper did not start"
kill -TERM "$mgr"
i=0
while kill -0 "$mgr" 2>/dev/null && [ "$i" -lt 200 ]; do
    sleep 0.05
    i=$((i + 1))
done
if kill -0 "$mgr" 2>/dev/null; then
    kill -KILL "$mgr"
    fail "manager did not exit after escalation"
fi
wait "$mgr" 2>/dev/null || true
grep -q "ignored SIGTERM" "$log" || fail "escalation was not logged"
grep -q "stopped (timed-out)" "$log" || fail "escalation did not reach the state machine"

echo "supervise: ok"
