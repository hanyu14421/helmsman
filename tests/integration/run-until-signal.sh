#!/bin/sh
# Start the manager, deliver SIGTERM through signalfd, expect a clean exit 0.
set -eu

bin="$1"
out="$(mktemp)"
trap 'rm -f "$out"' EXIT

"$bin" --allow-non-pid1 --log-level=debug >"$out" 2>&1 &
pid=$!

sleep 0.4
kill -TERM "$pid"

status=0
wait "$pid" || status=$?

if [ "$status" -ne 0 ]; then
    echo "--- output ---" >&2
    cat "$out" >&2
    echo "FAIL: exit status $status after SIGTERM" >&2
    exit 1
fi

for expect in "starting as pid" "received SIGTERM" "exiting after"; do
    if ! grep -q "$expect" "$out"; then
        echo "--- output ---" >&2
        cat "$out" >&2
        echo "FAIL: missing '$expect'" >&2
        exit 1
    fi
done

echo "signal-shutdown: ok"
