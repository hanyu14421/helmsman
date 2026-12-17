#!/bin/sh
# RunAsConsole=: the key that was documented and never read.
#
# A getty started by init has to own the console: a session of its own, the
# terminal as its controlling tty, and all three standard descriptors on it.
# The key used to be parsed, written into the config and read by nobody -- the
# service got /dev/null on stdin and no complaint.
#
# A container has no /dev/console, and leaving the claim unproven there is what
# let the key be ignored for a year. The manager takes --console=PATH for
# exactly this: the test opens a pty of its own, hands it over, and the service
# has to end up with that terminal as its controlling tty. The absent case is
# checked too -- without the flag the refusal has to be loud and name the file,
# not run the service with the wrong input.
set -eu

bin=$1
ctl=$2
wrk=$(mktemp -d)
mgr=""
pty_holder=""
cleanup() {
    [ -n "$mgr" ] && kill "$mgr" 2>/dev/null || true
    [ -n "$pty_holder" ] && kill "$pty_holder" 2>/dev/null || true
    rm -rf "$wrk"
}
trap cleanup EXIT

fail() {
    echo "FAIL: $*" >&2
    [ -f "$wrk/mgr.log" ] && cat "$wrk/mgr.log" >&2
    exit 1
}

units=$wrk/units
mkdir -p "$units"

cat >"$units/console.service" <<EOF
[Service]
Type=oneshot
RemainAfterExit=yes
RunAsConsole=yes
ExecStart=/bin/sh -c 'exec 3>&1 4>&0; readlink /proc/self/fd/4 >$wrk/stdin; readlink /proc/self/fd/3 >$wrk/stdout; tty >$wrk/ttyout 2>&1 || true'
EOF

# A pty stands in for the console: the test holds the master end, the slave
# path is what the manager hands out.
# The holder keeps both ends open: the path exists only while the pty does.
python3 - "$wrk/tty" <<'TTY' &
import os, pty, sys, time
master, slave = pty.openpty()
with open(sys.argv[1], "w") as f:
    f.write(os.ttyname(slave) + chr(10))
time.sleep(120)
TTY
pty_holder=$!
i=0
while [ ! -s "$wrk/tty" ]; do
    i=$((i + 1))
    [ "$i" -gt 200 ] && fail "the pty never appeared"
    sleep 0.05
done
pty_line=$(cat "$wrk/tty")

"$bin" --allow-non-pid1 --unit-dir="$units" --control="$wrk/control" \
    --console="$pty_line" >"$wrk/mgr.log" 2>&1 &
mgr=$!
i=0
while [ ! -S "$wrk/control" ]; do
    i=$((i + 1))
    [ "$i" -gt 200 ] && fail "the control socket never appeared"
    sleep 0.05
done

"$ctl" --socket="$wrk/control" start console.service >"$wrk/out" 2>&1 ||
    fail "a console unit did not start: $(cat "$wrk/out")"
i=0
while [ ! -f "$wrk/stdin" ]; do
    i=$((i + 1))
    [ "$i" -gt 100 ] && fail "the command never ran"
    sleep 0.05
done
[ "$(cat "$wrk/stdin")" = "$pty_line" ] ||
    fail "stdin is $(cat "$wrk/stdin"), not the console"
[ "$(cat "$wrk/stdout")" = "$pty_line" ] ||
    fail "stdout is $(cat "$wrk/stdout"), not the console"
# `tty` prints the terminal only when the process has it as its controlling
# tty: "not a tty" is exactly the failure this key exists to prevent.
#
# The file exists from the moment the redirect truncates it, so wait for the
# answer itself: on a loaded runner the write lands a tick after the file.
i=0
while [ ! -s "$wrk/ttyout" ]; do
    i=$((i + 1))
    [ "$i" -gt 100 ] && fail "tty never answered"
    sleep 0.05
done
grep -q "not a tty" "$wrk/ttyout" &&
    fail "the console was opened but never claimed as a controlling tty"
grep -qx "$pty_line" "$wrk/ttyout" ||
    fail "tty answered '$(cat "$wrk/ttyout")', not the console"

kill "$mgr" 2>/dev/null || true
wait "$mgr" 2>/dev/null || true
mgr=""

# Without a console path that exists, the start has to fail and say which file:
# silently running a getty with /dev/null is the defect being fixed.
rm -f "$wrk/stdin" "$wrk/stdout" "$wrk/ttyout"
"$bin" --allow-non-pid1 --unit-dir="$units" --control="$wrk/control2" \
    --console="$wrk/no-such-console" >"$wrk/mgr2.log" 2>&1 &
mgr=$!
i=0
while [ ! -S "$wrk/control2" ]; do
    i=$((i + 1))
    [ "$i" -gt 200 ] && fail "the second manager never came up"
    sleep 0.05
done
"$ctl" --socket="$wrk/control2" start console.service >"$wrk/out2" 2>&1 &&
    fail "a console unit started with no console to claim"
grep -q "no-such-console" "$wrk/mgr2.log" ||
    fail "the refusal did not name the console: $(tail -3 "$wrk/mgr2.log")"
[ -f "$wrk/stdin" ] && fail "the command ran without a console"

echo "run-as-console: ok"
