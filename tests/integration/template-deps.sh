#!/bin/sh
# A template's dependencies belong to the template, not to the first instance.
#
# `worker@.service` with `Requires=database.service` says something about every
# instance that will ever exist, and no instance exists when the socket is
# started: the clone is made at accept time. The name closure used to walk the
# service table only, so the dependency was never read -- and the first
# connection instantiated a unit whose requirement was on disk, unloaded, and
# reported as missing.
#
# The trap is that this looks green in every other test: the socket starts, the
# instance starts, and the only thing wrong is which process ran first.
#
#   1. database.service is on disk but was not there at the scan, and nothing
#      but the template names it: a `start` that runs the closure loads it
#   2. a connection instantiated worker@...: the gate starts database first and
#      the instance second
#   3. the log names no missing requirement, and each of the two starts once
#
# The order of events is the whole test. Put database.service in the directory
# before the manager scans it and every cell below passes with the defect still
# in place: the scan loaded it, so the template's Requires= had nothing to do.
#
# Usage: tests/integration/template-deps.sh <helmsman> <helmsmanctl>
set -eu

bin=$1
ctl=$2
wrk=$(mktemp -d)
units=$wrk/units
mark=$wrk/mark
sock=$wrk/accept.sock
ctl_sock=$wrk/control
mgr=""
cleanup() {
    [ -n "$mgr" ] && kill "$mgr" 2>/dev/null || true
    [ -n "$mgr" ] && wait "$mgr" 2>/dev/null || true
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

mkdir -p "$units"

cat >"$units/worker@.service" <<UNIT
[Unit]
Requires=database.service
After=database.service

[Service]
Type=simple
Environment=MARK=$mark
ExecStart=/bin/sh -c 'read line; echo worker >> "\$MARK"'
UNIT

cat >"$units/worker.socket" <<UNIT
[Socket]
ListenStream=$sock
Accept=yes
Service=worker@.service
UNIT

"$bin" --allow-non-pid1 --unit-dir="$units" --control="$ctl_sock" \
    >"$wrk/mgr.log" 2>&1 &
mgr=$!

i=0
while [ ! -S "$ctl_sock" ]; do
    i=$((i + 1))
    [ "$i" -gt 200 ] && fail "the control socket never appeared"
    sleep 0.05
done

list_out() { "$ctl" --socket="$ctl_sock" list 2>"$wrk/err"; }

# 1. The requirement arrives on disk after the scan. Only the closure can find
#    it: no reload, no second scan, no other unit naming it.
cat >"$units/database.service" <<UNIT
[Service]
Type=simple
AutoStart=false
Environment=MARK=$mark
ExecStart=/bin/sh -c 'echo database >> "\$MARK"; sleep 300'
UNIT
"$ctl" --socket="$ctl_sock" start worker.socket >"$wrk/out" 2>&1 ||
    grep -q "already" "$wrk/out" ||
    fail "starting the socket failed: $(cat "$wrk/out")"

i=0
while :; do
    list_out | tr ';' '\n' | grep -qx 'database.service=stopped' && break
    i=$((i + 1))
    [ "$i" -gt 200 ] &&
        fail "database.service was never loaded: $(list_out)"
    sleep 0.05
done
grep -q "database.service, which is not defined" "$wrk/mgr.log" &&
    fail "the closure did not read the template's requirement"
[ ! -s "$mark" ] || fail "database.service ran before anything needed it"

# 2. One connection: the instance and its requirement, in that order.
python3 - "$sock" <<'PY' || fail "the client could not connect"
import socket, sys
s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
s.connect(sys.argv[1])
s.sendall(b"ping\n")
s.close()
PY

i=0
while [ ! -f "$mark" ] || [ "$(wc -l <"$mark")" -lt 2 ]; do
    i=$((i + 1))
    [ "$i" -gt 200 ] &&
        fail "the instance never ran: $(cat "$mark" 2>/dev/null)"
    sleep 0.05
done
# Which of the two children wrote first is not the manager's to promise: both
# are `Type=simple`, so "started" means exec'd, and the write happens after the
# exec -- the scheduler can put the second child's write first and it means
# nothing. The order the gate does promise is the order it announces, and the
# log has one writer, so that is where the ordering cell reads it.
awk '
    /service database\.service: started/ { db = NR }
    /service worker@[0-9]+\.service: started/ { wk = NR }
    END { exit !(db && wk && db < wk) }
' "$wrk/mgr.log" ||
    fail "the requirement was not started first: $(cat "$wrk/mgr.log")"
[ "$(sort "$mark" | tr '\n' ' ')" = "database worker " ] ||
    fail "the two units did not both run: $(cat "$mark")"

# 3. One start each, and an instance that exists by name.
grep -q "service worker@[0-9]*\.service: started" "$wrk/mgr.log" ||
    fail "no instance of the template started"
[ "$(grep -c "service database.service: started" "$wrk/mgr.log")" = 1 ] ||
    fail "database.service started more than once: $(grep "database.service: started" "$wrk/mgr.log")"
[ "$(grep -c "service worker@[0-9]*\.service: started" "$wrk/mgr.log")" = 1 ] ||
    fail "the instance started more than once"

echo "template-deps: ok"
