#!/bin/sh
# An activation is a start request, not a way around the requirements.
#
# A connection or a deadline used to call the raw hs_supervisor_start(),
# while `start` from the control plane went through the dependency gate. One
# service could therefore come up with its Requires= unmet depending on how it
# was asked to run. Both paths now use the same gate.
#
# A cycle in the gates is a start that can never happen, and with the gate
# recursing into a requirement's gate it is also an endless one: the loader
# marks the loop and nothing on it is attempted.
set -eu

bin=$1
ctl=$2
wrk=$(mktemp -d)
mgr=""
cleanup() {
    [ -n "$mgr" ] && kill "$mgr" 2>/dev/null || true
    rm -rf "$wrk"
}
trap cleanup EXIT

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
mark=$wrk/mark

# The deadline wants web.service; web.service hard-requires db.service. A
# start through the gate brings db.service up first and only then web.
cat >"$units/db.service" <<UNIT
[Service]
Type=oneshot
AutoStart=no
ExecStart=/bin/sh -c 'echo db >>$mark'
UNIT

cat >"$units/web.service" <<UNIT
[Unit]
Requires=db.service
[Service]
Type=oneshot
AutoStart=no
ExecStart=/bin/sh -c 'echo web >>$mark'
UNIT

cat >"$units/kick.timer" <<UNIT
[Timer]
OnBootSec=100ms
Unit=web.service
UNIT

# Two units that require each other: no order exists, so neither runs.
cat >"$units/loopa.service" <<UNIT
[Unit]
Requires=loopb.service
[Service]
Type=oneshot
ExecStart=/bin/true
UNIT

cat >"$units/loopb.service" <<UNIT
[Unit]
Requires=loopa.service
[Service]
Type=oneshot
ExecStart=/bin/true
UNIT

ctl_sock=$wrk/control
"$bin" --allow-non-pid1 --unit-dir="$units" --control="$ctl_sock" \
    >"$wrk/mgr.log" 2>&1 &
mgr=$!

i=0
while [ ! -S "$ctl_sock" ]; do
    i=$((i + 1))
    [ "$i" -gt 100 ] && fail "the control socket never appeared"
    sleep 0.05
done

wait_gone() {
    name=$1
    i=0
    while :; do
        "$ctl" --socket="$ctl_sock" list >"$wrk/list" 2>&1 ||
            fail "list failed"
        grep -qE "(^|;)$name=(stopped|failed)(;|$)" "$wrk/list" && return 0
        i=$((i + 1))
        [ "$i" -gt 100 ] && fail "$name never settled: $(cat "$wrk/list")"
        sleep 0.05
    done
}

wait_gone "loopa.service"
wait_gone "loopb.service"

# The chain, not just the end of it: web.service is initially Stopped like
# everything else, so "wait for it to settle" would be true before it ran.
i=0
while [ ! -f "$mark" ] || [ "$(wc -l <"$mark")" -lt 2 ]; do
    i=$((i + 1))
    [ "$i" -gt 100 ] &&
        fail "the requirement chain never ran: $(cat "$mark" 2>/dev/null)"
    sleep 0.05
done

# The requirement ran, and it ran first.
grep -qx db "$mark" || fail "db.service never ran: $(cat "$mark" 2>/dev/null)"
[ "$(sed -n '1p' "$mark")" = db ] ||
    fail "web.service ran before its requirement: $(cat "$mark")"
[ "$(sed -n '2p' "$mark")" = web ] ||
    fail "web.service did not run after db.service: $(cat "$mark")"

"$ctl" --socket="$ctl_sock" list >"$wrk/list" 2>&1 || fail "list failed"
grep -q "loopa.service=failed" "$wrk/list" ||
    fail "a cycle was not refused: $(cat "$wrk/list")"
grep -q "loopb.service=failed" "$wrk/list" ||
    fail "a cycle was not refused: $(cat "$wrk/list")"
grep -q "dependency cycle" "$wrk/mgr.log" ||
    fail "the cycle was not named in the log"

echo "activation-deps: ok"
