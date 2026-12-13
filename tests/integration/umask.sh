#!/bin/sh
# UMask=: the mask a service's own files are created under, visible both as the
# number the shell reports and as the mode of a file the service made. Also:
# an unconfigured unit keeps the manager's mask, because the manager does not
# reset what the unit never mentioned.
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

# The mode of a created file is the only proof that reaches past exec(): the
# mask is read once, at creation, and the shell's own `umask` could in
# principle be reporting something else.
cat >"$units/tight.service" <<UNIT
[Service]
Type=simple
UMask=0077
TimeoutStopSec=5s
StandardOutput=append:$wrk/tight.log
ExecStart=/bin/sh -c 'umask; : >'"$wrk/tight-file"
UNIT

cat >"$units/plain.service" <<UNIT
[Service]
Type=simple
TimeoutStopSec=5s
StandardOutput=append:$wrk/plain.log
ExecStart=/bin/sh -c 'umask; : >'"$wrk/plain-file"
UNIT

# Zero is a mask, not "unset": files come out exactly as wide as the program
# asked.
cat >"$units/open.service" <<UNIT
[Service]
Type=simple
UMask=0000
TimeoutStopSec=5s
StandardOutput=append:$wrk/open.log
ExecStart=/bin/sh -c 'umask; : >'"$wrk/open-file"
UNIT

before=$(umask)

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

wait_log() {
    i=0
    while [ ! -s "$1" ]; do
        i=$((i + 1))
        [ "$i" -gt 100 ] && fail "nothing was written to $1"
        sleep 0.05
    done
}

for unit in tight plain open; do
    "$ctl" --socket="$ctl_sock" start "$unit.service" >/dev/null 2>&1 ||
        fail "starting $unit.service failed"
done

wait_log "$wrk/tight.log"
[ "$(sed -n 1p "$wrk/tight.log")" = "0077" ] ||
    fail "UMask= did not reach the program: $(cat "$wrk/tight.log")"
# The file exists because the program made it after exec; its mode is the mask
# applied to the default 0666.
[ -f "$wrk/tight-file" ] || fail "the service did not create its file"
[ "$(ls -ld "$wrk/tight-file" | cut -c1-10)" = "-rw-------" ] ||
    fail "a file under UMask=0077 was not 0600: $(ls -ld "$wrk/tight-file")"

wait_log "$wrk/plain.log"
[ "$(sed -n 1p "$wrk/plain.log")" = "$before" ] ||
    fail "an unconfigured unit did not keep the manager's mask: $(cat "$wrk/plain.log") vs $before"

wait_log "$wrk/open.log"
[ "$(sed -n 1p "$wrk/open.log")" = "0000" ] ||
    fail "UMask=0000 was treated as unset: $(cat "$wrk/open.log")"
[ -f "$wrk/open-file" ] || fail "the open unit did not create its file"
[ "$(ls -ld "$wrk/open-file" | cut -c1-10)" = "-rw-rw-rw-" ] ||
    fail "a file under UMask=0000 was not 0666: $(ls -ld "$wrk/open-file")"

for unit in tight plain open; do
    "$ctl" --socket="$ctl_sock" stop "$unit.service" >/dev/null 2>&1 || true
done

echo "umask: ok"
