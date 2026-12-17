#!/bin/sh
# The unit table is finite, and a connection may not take the last slot.
#
# One array holds the units read from disk, the units pull-in fetched and the
# instances a socket accepted. Before the reserve, a busy listener filled it and
# then `load` of any new unit answered "too many units" -- and so did the
# pull-in of a requirement, which has no way to wait. The rule now is that a
# connection may hold at most HS_SUPERVISOR_MAX_INSTANCES of them; eight are
# never given away.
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
    cat "$wrk/mgr.log" >&2 2>/dev/null || true
    exit 1
}

units=$wrk/units
listen=$wrk/listen.sock
mkdir -p "$units"
cat >"$units/busy.socket" <<EOF
[Socket]
ListenStream=$listen
Accept=yes
# No per-socket limit: the table itself is what has to refuse, which is the
# path the reserve introduced.
MaxConnections=0
EOF
cat >"$units/busy@.service" <<EOF
[Service]
Type=simple
# Held open by the client, so every instance stays in flight and no slot is
# recycled while the table fills up.
ExecStart=/bin/sh -c 'cat >/dev/null'
EOF

"$bin" --allow-non-pid1 --unit-dir="$units" --control="$wrk/control" \
    >"$wrk/mgr.log" 2>&1 &
mgr=$!
i=0
while [ ! -S "$wrk/control" ]; do
    i=$((i + 1))
    [ "$i" -gt 200 ] && fail "the control socket never appeared"
    sleep 0.05
done
i=0
while [ ! -S "$listen" ]; do
    i=$((i + 1))
    [ "$i" -gt 200 ] && fail "the listener never appeared"
    sleep 0.05
done

# 40 peers, each holding its connection open. Python rather than a loop of
# clients: one process, forty sockets, nothing to race.
python3 - "$listen" "$wrk" <<'PY' &
import socket, sys, time
socks = []
for _ in range(40):
    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    s.settimeout(10)
    try:
        s.connect(sys.argv[1])
        s.sendall(b"x\n")
        socks.append(s)
    except OSError:
        break
with open(sys.argv[2] + "/clients", "w") as f:
    f.write("%d\n" % len(socks))
time.sleep(60)
PY
clients=$!

i=0
while [ ! -f "$wrk/clients" ]; do
    i=$((i + 1))
    [ "$i" -gt 200 ] && fail "the clients never connected"
    sleep 0.05
done

# Wait for the table to be as full as the reserve allows.
i=0
while :; do
    n=$("$ctl" --socket="$wrk/control" list 2>/dev/null |
        tr ';' '\n' | grep -c '^busy@[0-9]*\.service=' || true)
    [ "$n" -ge 20 ] && break
    i=$((i + 1))
    [ "$i" -gt 200 ] && fail "only $n instances after 10s"
    sleep 0.05
done

# The reserve is real: a unit can still be loaded while the connections hold
# the rest of the table. This is the defect -- the answer used to be
# "too many units" and the manager had no way to free one.
cat >"$wrk/late.service" <<'UNIT'
[Service]
Type=internal
UNIT
"$ctl" --socket="$wrk/control" load "$wrk/late.service" >"$wrk/out" 2>&1 ||
    fail "a full table of instances refused a plain unit: $(cat "$wrk/out")"
lst=$("$ctl" --socket="$wrk/control" list 2>/dev/null | tr ';' '\n')
printf '%s\n' "$lst" | grep -qx "late.service=stopped" ||
    fail "the loaded unit is not in the table: $(printf '%s' "$lst" | tr '\n' ' ')"

# And a pull-in -- the caller with no way to wait -- still finds its slot.
cat >"$wrk/needs.service" <<'UNIT'
[Unit]
Requires=late.service
[Service]
Type=internal
UNIT
"$ctl" --socket="$wrk/control" load "$wrk/needs.service" >"$wrk/out" 2>&1 ||
    fail "a second unit was refused: $(cat "$wrk/out")"

# Instances beyond the reserve are refused with a reason a reader can act on,
# not with silence -- and the count stays under the cap.
grep -q "instances hold the table" "$wrk/mgr.log" ||
    fail "the refusal never said why: $(tail -5 "$wrk/mgr.log")"
n=$("$ctl" --socket="$wrk/control" list | tr ';' '\n' |
    grep -c '^busy@[0-9]*\.service=' || true)
[ "$n" -le 24 ] || fail "$n instances are in the table, the cap is 24"

kill "$clients" 2>/dev/null || true
echo "slots: ok"
