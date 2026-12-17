#!/bin/sh
# The template closure under load: eight connections, one dependency, one
# start.
#
# template-deps.sh pins the shape of one instance's closure. This pins what
# the same path does when eight instances ask for the same missing dependency
# in the same few milliseconds: the dependency is pulled in by name once, it
# is started once, it is started before any instance, and no instance reports
# it as undefined. The second cell is the other half of that: a dependency
# nobody will ever provide has to be refused per instance, loudly, without
# taking the manager or the listener down.
#
# The dependency is written to the unit directory after the manager has
# scanned it. That is not a convenience: a file that is there at scan time is
# loaded by the scan itself, and every version of this code passes.
set -eu

bin=$1
ctl=$2
wrk=$(mktemp -d)
mgr=""
sock=""

cleanup() {
    if [ -n "$mgr" ]; then
        kill "$mgr" 2>/dev/null || true
        wait "$mgr" 2>/dev/null || true
    fi
    rm -rf "$wrk"
}
trap cleanup EXIT

fail() {
    echo "FAIL: $*" >&2
    [ -f "$wrk/log" ] && cat "$wrk/log" >&2
    exit 1
}

# cell <name> -- a unit directory with the socket and its template, and a
# manager on it. The dependency files are written by the caller, afterwards.
cell() {
    units=$wrk/$1-units
    listen=$wrk/$1.sock
    mark=$wrk/$1.mark
    : >"$mark"
    mkdir -p "$units"
    cat >"$units/storm.socket" <<EOF
[Socket]
ListenStream=$listen
Accept=yes
EOF
    cat >"$units/storm@.service" <<EOF
[Unit]
Requires=$2
After=$2

[Service]
Type=simple
ExecStart=/bin/sh -c 'echo worker >>$mark'
EOF
    sock=$wrk/$1.ctl
    "$bin" --allow-non-pid1 --unit-dir="$units" --control="$sock" \
        >"$wrk/log" 2>&1 &
    mgr=$!
    i=0
    while [ ! -S "$sock" ]; do
        i=$((i + 1))
        [ "$i" -lt 100 ] || fail "$1: the manager never came up"
        sleep 0.05
    done
}

stop_cell() {
    kill "$mgr" 2>/dev/null || true
    wait "$mgr" 2>/dev/null || true
    mgr=""
}

connect() {
    python3 - "$listen" <<'PY'
import socket, sys
s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
s.settimeout(10)
s.connect(sys.argv[1])
try:
    s.sendall(b"x\n")
except BrokenPipeError:
    # The manager may close a connection it refused before the byte lands;
    # that is this cell's expected answer, not a failure to connect.
    pass
s.close()
PY
}

# 1. Eight peers, one missing dependency pulled in by name.
cell one db.service
cat >"$units/db.service" <<EOF
[Service]
Type=oneshot
RemainAfterExit=yes
AutoStart=false
ExecStart=/bin/sh -c 'echo db >>$mark'
EOF
"$ctl" --socket="$sock" start storm.socket >"$wrk/out" 2>&1 ||
    fail "1: the socket did not start: $(cat "$wrk/out")"
i=0
while [ ! -S "$listen" ]; do
    i=$((i + 1))
    [ "$i" -lt 100 ] || fail "1: the listener never appeared"
    sleep 0.05
done

# The clients are waited for one by one by pid: a bare wait would also wait
# for the manager, which is a child of this shell and never exits on its own.
peers=""
i=0
while [ "$i" -lt 8 ]; do
    connect &
    peers="$peers $!"
    i=$((i + 1))
done
for p in $peers; do
    wait "$p" || fail "1: a peer could not connect"
done

i=0
while [ "$(grep -c '^worker$' "$mark" || true)" -lt 8 ]; do
    i=$((i + 1))
    [ "$i" -lt 200 ] || fail "1: $(grep -c '^worker$' "$mark" || true) of 8 instances ran"
    sleep 0.05
done

[ "$(grep -c '^db$' "$mark" || true)" -eq 1 ] ||
    fail "1: the dependency ran $(grep -c '^db$' "$mark" || true) times, not once: $(cat "$mark")"
[ "$(head -1 "$mark")" = db ] ||
    fail "1: an instance ran before its dependency: $(cat "$mark")"
[ "$(grep -c '^worker$' "$mark" || true)" -eq 8 ] ||
    fail "1: $(grep -c '^worker$' "$mark" || true) instances ran, not 8: $(cat "$mark")"
grep -q "is not defined" "$wrk/log" &&
    fail "1: the dependency was reported missing: $(cat "$wrk/log")"
"$ctl" --socket="$sock" list >/dev/null 2>&1 || fail "1: the manager stopped answering"
stop_cell
echo "--- 1 passed" >&2

# 2. A dependency nobody provides is refused per instance, and the listener
#    survives it: the alternative is a socket that dies with the first peer.
cell two ghost.service
"$ctl" --socket="$sock" start storm.socket >"$wrk/out2" 2>&1 ||
    fail "2: the socket did not start: $(cat "$wrk/out2")"
i=0
while [ ! -S "$listen" ]; do
    i=$((i + 1))
    [ "$i" -lt 100 ] || fail "2: the listener never appeared"
    sleep 0.05
done

connect || true
connect || true

i=0
while [ "$(grep -c 'requires ghost.service, which is not defined' "$wrk/log" || true)" -lt 2 ]; do
    i=$((i + 1))
    [ "$i" -lt 200 ] ||
        fail "2: the refusal was not repeated per peer: $(grep ghost "$wrk/log")"
    sleep 0.05
done
[ -s "$mark" ] &&
    fail "2: an instance ran without its dependency: $(cat "$mark")"
"$ctl" --socket="$sock" list >/dev/null 2>&1 || fail "2: the manager stopped answering"
kill -0 "$mgr" 2>/dev/null || fail "2: the manager is gone"
stop_cell

echo "template-storm: ok"
