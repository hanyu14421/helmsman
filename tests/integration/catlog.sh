#!/bin/sh
# `catlog` hands back what a service wrote, through `StandardOutput=pipe`.
# The bytes come out unchanged, the tail is bounded from the old side, and a
# unit that never captured anything answers empty rather than failing.
set -eu

bin=$1
ctl=$2
wrk=$(mktemp -d)
mgr=""
trap 'kill ${mgr:-0} 2>/dev/null || true; rm -rf "$wrk"' EXIT

fail() {
    echo "FAIL: $*" >&2
    if [ -f "$wrk/mgr.log" ]; then
        echo "--- manager log ---" >&2
        cat "$wrk/mgr.log" >&2
    fi
    exit 1
}

cat > "$wrk/chatty.service" <<UNIT
[Service]
Type=oneshot
AutoStart=false
StandardOutput=pipe
ExecStart=/bin/sh -c "printf 'one\ntwo\n'; printf 'err\n' >&2"
UNIT

cat > "$wrk/quiet.service" <<UNIT
[Service]
Type=internal
AutoStart=false
UNIT

sock=$wrk/control
"$bin" --allow-non-pid1 --control="$sock" --unit="$wrk/chatty.service" \
    --unit="$wrk/quiet.service" >"$wrk/mgr.log" 2>&1 &
mgr=$!

i=0
while [ ! -S "$sock" ]; do
    i=$((i + 1))
    [ "$i" -gt 100 ] && fail "the control socket never appeared"
    sleep 0.05
done

"$ctl" --socket="$sock" start chatty >"$wrk/out" 2>&1 || fail "start failed"
i=0
while :; do
    "$ctl" --socket="$sock" status chatty >"$wrk/st" 2>&1 || true
    grep -q "stopped" "$wrk/st" && break
    i=$((i + 1))
    [ "$i" -gt 200 ] && fail "the service never finished"
    sleep 0.05
done

"$ctl" --socket="$sock" catlog chatty >"$wrk/log" 2>"$wrk/sum" ||
    fail "catlog failed"
# stdout and stderr were both captured, in the order they were written.
printf 'one\ntwo\nerr\n' >"$wrk/expect"
cmp -s "$wrk/log" "$wrk/expect" ||
    { echo "--- got ---" >&2; od -c "$wrk/log" >&2; fail "the log is not what the service wrote"; }
grep -q "12 bytes, 0 dropped" "$wrk/sum" ||
    fail "the summary does not match: $(cat "$wrk/sum")"

# A tail request keeps the newest bytes.
"$ctl" --socket="$sock" catlog chatty 4 >"$wrk/tail" 2>/dev/null ||
    fail "catlog with a count failed"
printf 'err\n' >"$wrk/expect"
cmp -s "$wrk/tail" "$wrk/expect" ||
    { echo "--- got ---" >&2; od -c "$wrk/tail" >&2; fail "the tail is wrong"; }

# An internal service never wrote anything: empty, and that is not an error.
"$ctl" --socket="$sock" catlog quiet >"$wrk/log" 2>"$wrk/sum" ||
    fail "catlog on a quiet unit failed"
[ -s "$wrk/log" ] && fail "a quiet unit returned bytes"
grep -q "0 bytes" "$wrk/sum" || fail "the quiet summary is wrong: $(cat "$wrk/sum")"

# A unit that is not loaded is an error, with the name in it.
if "$ctl" --socket="$sock" catlog ghost >"$wrk/log" 2>"$wrk/sum"; then
    fail "catlog on a missing unit succeeded"
fi
grep -q "no such unit" "$wrk/sum" || fail "the missing-unit error is wrong"

# A count that is not a number is refused rather than guessed at.
if "$ctl" --socket="$sock" catlog chatty lots >"$wrk/log" 2>"$wrk/sum"; then
    fail "catlog accepted a bad count"
fi
grep -q "positive number" "$wrk/sum" || fail "the bad-count error is wrong"

echo "catlog: ok"
