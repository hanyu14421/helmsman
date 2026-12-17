#!/bin/sh
# User= and Group=: the fork drops, the environment follows, and a name that
# does not resolve stops the start instead of running as root.
#
# Needs root: setuid() is the point of the key, and a test that cannot drop
# privileges cannot claim they were dropped.
set -eu

bin=$1
ctl=$2

if [ "$(id -u)" -ne 0 ]; then
    echo "SKIP user: the test gives a service its own uid, which needs root"
    exit 77
fi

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
# Root-only, so a child that reached it did so before dropping.
private=$wrk/private
mkdir -p "$private"
chmod 700 "$private"

cat >"$units/who.service" <<UNIT
[Service]
Type=simple
User=nobody
TimeoutStopSec=5s
StandardOutput=append:$wrk/who.log
ExecStart=/bin/sh -c 'id -un; id -gn; echo "HOME=\$HOME"; echo "USER=\$USER"; env | grep -E "^(UID|GID|SHELL)="; sleep 300'
UNIT

cat >"$units/private.service" <<UNIT
[Service]
Type=simple
User=nobody
WorkingDirectory=$private
TimeoutStopSec=5s
StandardOutput=append:$wrk/private.log
ExecStart=/bin/sh -c 'pwd; sleep 300'
UNIT

cat >"$units/override.service" <<UNIT
[Service]
Type=simple
User=nobody
Environment=HOME=/declared
TimeoutStopSec=5s
StandardOutput=append:$wrk/override.log
ExecStart=/bin/sh -c 'echo "HOME=\$HOME"; sleep 300'
UNIT

# A number with no passwd entry: the id is the identity, the environment says
# so in digits, and the supplementary group list is cleared rather than looked
# up -- an account somewhere in NSS named the same digits is not this service.
cat >"$units/bare.service" <<UNIT
[Service]
Type=simple
User=1000001
TimeoutStopSec=5s
StandardOutput=append:$wrk/bare.log
ExecStart=/bin/sh -c 'id -u; echo "USER=\$USER"; echo "HOME=\$HOME"; env | grep -c "^SHELL=" || true; grep "^Groups:" /proc/self/status; sleep 300'
UNIT

# ExportPasswdVars=no: the whole passwd layer is skipped, not half of it. The
# program sees the manager's HOME, which is how "not injected" is visible.
cat >"$units/plain.service" <<UNIT
[Service]
Type=simple
User=nobody
ExportPasswdVars=no
TimeoutStopSec=5s
StandardOutput=append:$wrk/plain.log
ExecStart=/bin/sh -c 'env | grep -E "^(HOME|USER|LOGNAME|SHELL|UID|GID)=" | sort; sleep 300'
UNIT

cat >"$units/ghost.service" <<UNIT
[Service]
Type=simple
User=hs-no-such-user-2471
ExecStart=/bin/true
UNIT

ctl_sock=$wrk/control
# The manager's own environment, made distinctive on purpose: a program that
# ends up with any of these values was not given its own identity, and the test
# must be able to tell.
SHELL=/bin/sh HOME=/mgr-home USER=mgruser LOGNAME=mgrlog \
    "$bin" --allow-non-pid1 --unit-dir="$units" --control="$ctl_sock" \
    >"$wrk/mgr.log" 2>&1 &
mgr=$!

i=0
while [ ! -S "$ctl_sock" ]; do
    i=$((i + 1))
    [ "$i" -gt 100 ] && fail "the control socket never appeared"
    sleep 0.05
done

wait_state() {
    want=$1
    i=0
    while :; do
        "$ctl" --socket="$ctl_sock" list >"$wrk/list" 2>&1 ||
            fail "list failed"
        grep -q "$want" "$wrk/list" && return 0
        i=$((i + 1))
        [ "$i" -gt 100 ] && fail "$want never appeared: $(cat "$wrk/list")"
        sleep 0.05
    done
}

# A name that does not resolve is a failed start, not a service running as the
# manager because nobody noticed.
if "$ctl" --socket="$ctl_sock" start ghost.service >/dev/null 2>&1; then
    fail "a start with an unknown user reported success"
fi
grep -q "no such user" "$wrk/mgr.log" ||
    fail "the unknown user was not named in the log"

"$ctl" --socket="$ctl_sock" start who.service >/dev/null 2>&1 ||
    fail "starting who.service failed"
"$ctl" --socket="$ctl_sock" start private.service >/dev/null 2>&1 ||
    fail "starting private.service failed"
"$ctl" --socket="$ctl_sock" start override.service >/dev/null 2>&1 ||
    fail "starting override.service failed"
"$ctl" --socket="$ctl_sock" start bare.service >/dev/null 2>&1 ||
    fail "starting bare.service failed"

wait_state "who.service=started"
i=0
while [ ! -s "$wrk/who.log" ]; do
    i=$((i + 1))
    [ "$i" -gt 100 ] && fail "who.service wrote nothing"
    sleep 0.05
done

grep -qx "nobody" "$wrk/who.log" ||
    fail "the program did not run as nobody: $(cat "$wrk/who.log")"
grep -qx "$(id -gn nobody)" "$wrk/who.log" ||
    fail "the program did not take the user's primary group"
grep -q "^HOME=" "$wrk/who.log" ||
    fail "HOME= was not set for the user"
nobody_uid=$(id -u nobody)
nobody_gid=$(id -g nobody)
grep -qx "UID=$nobody_uid" "$wrk/who.log" ||
    fail "UID= was not the id the program runs as: $(cat "$wrk/who.log")"
grep -qx "GID=$nobody_gid" "$wrk/who.log" ||
    fail "GID= was not the group the program runs as: $(cat "$wrk/who.log")"
nobody_shell=$(getent passwd nobody | cut -d: -f7)
if [ -n "$nobody_shell" ]; then
    grep -qx "SHELL=$nobody_shell" "$wrk/who.log" ||
        fail "SHELL= was not the account's shell: $(cat "$wrk/who.log")"
fi

wait_state "private.service=started"
i=0
while [ ! -s "$wrk/private.log" ]; do
    i=$((i + 1))
    [ "$i" -gt 100 ] && fail "private.service wrote nothing"
    sleep 0.05
done
grep -qx "$private" "$wrk/private.log" ||
    fail "the working directory was not entered before the drop"

wait_state "override.service=started"
i=0
while [ ! -s "$wrk/override.log" ]; do
    i=$((i + 1))
    [ "$i" -gt 100 ] && fail "override.service wrote nothing"
    sleep 0.05
done
grep -qx "HOME=/declared" "$wrk/override.log" ||
    fail "Environment= did not win over the injected HOME: $(cat "$wrk/override.log")"

wait_state "plain.service=started"
i=0
while [ ! -s "$wrk/plain.log" ]; do
    i=$((i + 1))
    [ "$i" -gt 100 ] && fail "plain.service wrote nothing"
    sleep 0.05
done
for want in "HOME=/mgr-home" "USER=mgruser" "LOGNAME=mgrlog" "SHELL=/bin/sh"; do
    grep -qx "$want" "$wrk/plain.log" ||
        fail "ExportPasswdVars=no did not leave $want from the manager: $(cat "$wrk/plain.log")"
done
if grep -q "^UID=" "$wrk/plain.log" || grep -q "^GID=" "$wrk/plain.log"; then
    fail "ExportPasswdVars=no still exported the identity layer: $(cat "$wrk/plain.log")"
fi
[ "$(wc -l <"$wrk/plain.log")" -eq 4 ] ||
    fail "ExportPasswdVars=no left more than the manager's four values: $(cat "$wrk/plain.log")"

wait_state "bare.service=started"
i=0
while [ ! -s "$wrk/bare.log" ]; do
    i=$((i + 1))
    [ "$i" -gt 100 ] && fail "bare.service wrote nothing"
    sleep 0.05
done
grep -qx "1000001" "$wrk/bare.log" ||
    fail "the numeric user did not become that id: $(cat "$wrk/bare.log")"
grep -qx "USER=1000001" "$wrk/bare.log" ||
    fail "USER= was not the number when there is no name: $(cat "$wrk/bare.log")"
grep -qx "HOME=/" "$wrk/bare.log" ||
    fail "a bare id did not get HOME=/ : $(cat "$wrk/bare.log")"
# No passwd entry means no shell, and the manager's SHELL must not stand in for
# it: the program would read root's shell as its own login shell.
[ "$(sed -n 4p "$wrk/bare.log")" = "0" ] ||
    fail "a bare id kept the manager's SHELL=: $(cat "$wrk/bare.log")"
# The kernel's own list, not `id -G`: with no passwd entry the supplementary
# set must be empty, so no same-named account's groups can leak in. (The
# primary gid is not in this line; it is the one the process always has.)
grep -qE '^Groups:[[:space:]]*$' "$wrk/bare.log" ||
    fail "a bare id picked up supplementary groups: $(cat "$wrk/bare.log")"

"$ctl" --socket="$ctl_sock" stop bare.service >/dev/null 2>&1 || true
"$ctl" --socket="$ctl_sock" stop who.service >/dev/null 2>&1 || true
"$ctl" --socket="$ctl_sock" stop private.service >/dev/null 2>&1 || true
"$ctl" --socket="$ctl_sock" stop override.service >/dev/null 2>&1 || true
"$ctl" --socket="$ctl_sock" stop plain.service >/dev/null 2>&1 || true

echo "user: ok"
