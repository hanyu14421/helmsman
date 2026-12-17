#!/bin/sh
# RuntimeDirectory= / StateDirectory=: directories the unit is given, not
# directories it has to make for itself.
#
# What must hold: they exist before RunBefore= runs; the service learns the
# absolute path from $RUNTIME_DIRECTORY / $STATE_DIRECTORY; the runtime ones
# are gone after the unit stops, the state ones are not; a name that is not
# relative and clean is refused with a line number.
set -eu

bin=$1
ctl=$2
chk=$3
wrk=$(mktemp -d)
mgr=""
trap 'if [ -n "$mgr" ]; then kill "$mgr" 2>/dev/null || true; fi
      rm -rf "$wrk"' EXIT

fail() {
    echo "FAIL: $*" >&2
    for f in "$wrk"/*.log; do
        [ -f "$f" ] || continue
        echo "--- $f ---" >&2
        cat "$f" >&2
    done
    exit 1
}

state_of() {
    "$ctl" --socket="$wrk/ctl.sock" list | tr ';' '\n' | grep "^$1=" || true
}

wait_state() {
    n=0
    while [ "$n" -lt 100 ]; do
        s=$(state_of "$1")
        [ "$s" = "$1=$2" ] && return 0
        n=$((n + 1))
        sleep 0.1
    done
    fail "$1 did not reach $2; it is '$s'"
}

# "stopped" is announced before RunStopPost= runs -- the cleanup is the tail
# of the stop, and nobody waits for it (DESIGN 10.0.0).  So a cell that wants
# to see what the cleanup did has to wait for the cleanup, not for the state:
# under a loaded machine the fork/exec alone is wider than the gap the state
# change leaves behind.
wait_for() {
    n=0
    while [ "$n" -lt 100 ]; do
        eval "$1" && return 0
        n=$((n + 1))
        sleep 0.05
    done
    return 1
}

run=$wrk/run
state=$wrk/state
cache=$wrk/cache
logs=$wrk/logs
units=$wrk/units
mkdir -p "$units" "$run" "$state" "$cache" "$logs"
cat >"$units/app.service" <<UNIT
[Service]
Ready=spawn
RuntimeDirectory=app app/sub
RuntimeDirectoryMode=0750
StateDirectory=app
CacheDirectory=cache/app
LogsDirectory=log/app
RunBefore=/bin/sh -c 'd=\${RUNTIME_DIRECTORY%%:*}; test -d "\$d" && : >"\$d/pre"'
Run=/bin/sh -c 'printf "%s\\n" "\$RUNTIME_DIRECTORY" >$wrk/runtime.env; printf "%s\\n" "\$STATE_DIRECTORY" >$wrk/state.env; printf "%s\\n" "\$CACHE_DIRECTORY" >$wrk/cache.env; printf "%s\\n" "\$LOGS_DIRECTORY" >$wrk/logs.env; trap "exit 0" TERM; while :; do sleep 1; done'
UNIT

# A restart is not a stop: the unit never went down, so its runtime
# directory must keep what the last generation left there.
cat >"$units/keeper.service" <<UNIT
[Service]
Ready=spawn
AtBoot=no
RuntimeDirectory=keeper
Restart=always
Run=/bin/sh -c 'd=\${RUNTIME_DIRECTORY%%:*}; if [ -f "\$d/first" ]; then echo yes >$wrk/kept; else : >"\$d/first"; exit 1; fi; trap "exit 0" TERM; while :; do sleep 1; done'
UNIT

cat >"$units/late.service" <<UNIT
[Service]
Ready=spawn
AtBoot=no
RuntimeDirectory=late
Run=/bin/sh -c 'trap "exit 0" TERM; while :; do sleep 1; done'
RunStopPost=/bin/sh -c 'd=\${RUNTIME_DIRECTORY%%:*}; test -d "\$d" && : >$wrk/late.seen; n=0; while [ ! -e $wrk/late.go ] && [ "\$n" -lt 100 ]; do n=\$((n + 1)); sleep 0.05; done'
UNIT
# The two link units are loaded when the manager starts, so they exist already.
cat >"$units/evil.service" <<UNIT
[Service]
Ready=spawn
AtBoot=no
RuntimeDirectory=evil/sub
Run=/bin/true
UNIT
cat >"$units/link.service" <<UNIT
[Service]
Ready=spawn
AtBoot=no
RuntimeDirectory=link/sub
Run=/bin/sh -c 'trap "exit 0" TERM; while :; do sleep 1; done'
UNIT

"$bin" --allow-non-pid1 --unit-dir="$units" --control="$wrk/ctl.sock" \
    --runtime-dir="$run" --state-dir="$state" \
    --cache-dir="$cache" --log-dir="$logs" >"$wrk/mgr.log" 2>&1 &
mgr=$!
i=0
while [ ! -S "$wrk/ctl.sock" ]; do
    i=$((i + 1))
    [ "$i" -lt 100 ] || fail "manager did not come up"
    sleep 0.1
done

"$ctl" --socket="$wrk/ctl.sock" start app.service >/dev/null || fail "start app"
wait_state app.service started

# 1: both trees exist, the subdirectory too, and the mode was applied to the
#    thing the unit named -- not to its parents.
[ -d "$run/app" ] || fail "1: $run/app was not created"
[ -d "$run/app/sub" ] || fail "1: $run/app/sub was not created"
[ -d "$state/app" ] || fail "1: $state/app was not created"
mode=$(stat -c %a "$run/app" 2>/dev/null || stat -f %Lp "$run/app")
[ "$mode" = "750" ] || fail "1: mode is $mode, want 750"

# 2: RunBefore= could already see the directory, and the service sees the
#    same path in its environment.
[ -f "$run/app/pre" ] || fail "2: RunBefore= did not see \$RUNTIME_DIRECTORY"
[ "$(cat "$wrk/runtime.env")" = "$run/app:$run/app/sub" ] ||
    fail "2: \$RUNTIME_DIRECTORY was '$(cat "$wrk/runtime.env")'"
[ "$(cat "$wrk/state.env")" = "$state/app" ] ||
    fail "2: \$STATE_DIRECTORY was '$(cat "$wrk/state.env")'"
[ -d "$cache/cache/app" ] || fail "2: $cache/cache/app was not created"
[ -d "$logs/log/app" ] || fail "2: $logs/log/app was not created"
[ "$(cat "$wrk/cache.env")" = "$cache/cache/app" ] ||
    fail "2: \$CACHE_DIRECTORY was '$(cat "$wrk/cache.env")'"
[ "$(cat "$wrk/logs.env")" = "$logs/log/app" ] ||
    fail "2: \$LOGS_DIRECTORY was '$(cat "$wrk/logs.env")'"

# 3: the service wrote something into its runtime directory; stopping removes
#    the whole tree, but state stays.
: >"$run/app/socket.left"
"$ctl" --socket="$wrk/ctl.sock" stop app.service >/dev/null || fail "3: stop"
wait_state app.service stopped
[ -e "$run/app" ] && fail "3: the runtime directory outlived the service"
[ -d "$state/app" ] || fail "3: the state directory was removed with the unit"
[ -d "$cache/cache/app" ] || fail "3: the cache directory was removed with the unit"
[ -d "$logs/log/app" ] || fail "3: the logs directory was removed with the unit"
echo "left" >"$state/app/keep"
"$ctl" --socket="$wrk/ctl.sock" start app.service >/dev/null || fail "3: restart"
wait_state app.service started
[ -f "$state/app/keep" ] || fail "3: state did not survive the restart"
"$ctl" --socket="$wrk/ctl.sock" stop app.service >/dev/null || fail "3: stop again"
wait_state app.service stopped

# 4: a name that is absolute, or walks up, is refused by the checker with a
#    line number instead of being built into a path.
# "." alone is the root: a teardown built from it would walk down from there.
for bad in "/etc/passwd" "../escape" "." "a/." "a:b"; do
    cat >"$wrk/bad.service" <<UNIT
[Service]
Ready=spawn
RuntimeDirectory=$bad
Run=/bin/true
UNIT
    if "$chk" "$wrk/bad.service" >"$wrk/chk.out" 2>&1; then
        fail "4: $bad was accepted"
    fi
    grep -q "bad.service:3" "$wrk/chk.out" ||
        fail "4: $bad was refused without a line number"
done

# 5: a crash-and-restart keeps the directory, contents and all.
"$ctl" --socket="$wrk/ctl.sock" start keeper.service >/dev/null ||
    fail "5: start keeper"
n=0
while [ ! -f "$wrk/kept" ]; do
    n=$((n + 1))
    [ "$n" -lt 100 ] || fail "5: the restarted keeper never saw its own file"
    sleep 0.1
done
[ -f "$run/keeper/first" ] ||
    fail "5: the restart removed the runtime directory"
"$ctl" --socket="$wrk/ctl.sock" stop keeper.service >/dev/null || fail "5: stop"

# 6: with RunStopPost= configured the removal waits for it -- the cleanup can
#    still see the directory, and the directory is gone once it is done.
"$ctl" --socket="$wrk/ctl.sock" start late.service >/dev/null || fail "6: start"
wait_state late.service started
[ -d "$run/late" ] || fail "6: $run/late was not created"
"$ctl" --socket="$wrk/ctl.sock" stop late.service >/dev/null || fail "6: stop"
wait_state late.service stopped
wait_for '[ -f "$wrk/late.seen" ]' ||
    fail "6: RunStopPost= did not see its directory"
# The cleanup is parked (it waits for late.go), so "the directory is still
# there" is a fact about the manager, not about how fast this script runs: a
# removal that did not wait for RunStopPost= would have taken it away by now.
[ -d "$run/late" ] || fail "6: the runtime directory went before RunStopPost="
: >"$wrk/late.go"
wait_for '[ ! -e "$run/late" ]' ||
    fail "6: the runtime directory outlived RunStopPost="

# 7: a symlink planted in the middle of a name is not followed. Creating
#    evil/sub would land outside the root, so the level below the link must not
#    appear anywhere and the service must not start.
outside=$wrk/outside
mkdir -p "$outside"
ln -s "$outside" "$run/evil"
"$ctl" --socket="$wrk/ctl.sock" start evil.service >/dev/null 2>&1 || true
[ -e "$outside/sub" ] && fail "7: a symlinked level was followed out of the root"
[ -d "$run/evil/sub" ] && fail "7: the leaving link was turned into a directory"

# 8: the teardown sees the same link the same way: it removes the link, not
#    what the link points at.
mkdir -p "$outside/keep"
echo "valuable" >"$outside/keep/valuable"
"$ctl" --socket="$wrk/ctl.sock" start link.service >/dev/null || fail "8: start"
wait_state link.service started
rmdir "$run/link/sub"
ln -s "$outside/keep" "$run/link/sub"
"$ctl" --socket="$wrk/ctl.sock" stop link.service >/dev/null || fail "8: stop"
wait_state link.service stopped
[ -e "$run/link/sub" ] && fail "8: the level under the link outlived the service"
[ -f "$outside/keep/valuable" ] ||
    fail "8: the teardown deleted what a symlink pointed at"

echo "--- all passed" >&2
