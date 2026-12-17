#!/bin/sh
# The name closure, at the edges the review named: a reference that only becomes
# satisfiable later, references the walk used to skip, a chain long enough for
# the old round ceiling, and a load that must be refused even after the
# diagnostic table has filled up with warnings.
#
# Every cell starts from a directory that is missing the file it will later
# point at, because "on disk but not loaded" and "not on disk yet" are the two
# states the closure exists for.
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
ctl_sock=$wrk/control
mark=$wrk/order

"$bin" --allow-non-pid1 --unit-dir="$units" --control="$ctl_sock" \
    >"$wrk/mgr.log" 2>&1 &
mgr=$!

i=0
while [ ! -S "$ctl_sock" ]; do
    i=$((i + 1))
    [ "$i" -gt 200 ] && fail "the control socket never appeared"
    sleep 0.05
done

# Every call writes its answer to $wrk/out; `list` is the one whose *stdout* is
# read, so it goes through list_out() and not through this wrapper.
ctl_do() {
    "$ctl" --socket="$ctl_sock" "$@" >"$wrk/out" 2>&1
}

list_out() {
    "$ctl" --socket="$ctl_sock" list >"$wrk/list" 2>"$wrk/err"
}

start_ok() {
    ctl_do start "$1" && return 0
    # A start that parks on a dependency is the manager saying "queued", not
    # "refused": the gate runs again when the dependency lands.
    grep -q "waiting for dependencies" "$wrk/out" && return 0
    return 1
}

wait_for_lines() {
    file=$1
    want=$2
    i=0
    while [ ! -f "$file" ] || [ "$(wc -l <"$file")" -lt "$want" ]; do
        i=$((i + 1))
        [ "$i" -gt 200 ] &&
            fail "$file never reached $want line(s): $(cat "$file" 2>/dev/null)"
        sleep 0.05
    done
}

wait_absent_or_lines() {
    file=$1
    want=$2
    wait_for_lines "$file" "$want"
}

# 1. A requirement that arrives after the dependent was loaded and refused.
# The whole point of pull-in is this case: the manager read `app` at boot, the
# name was not there, and an hour later it is.
cat >"$units/app.service" <<UNIT
[Unit]
Requires=database.service

[Service]
Type=oneshot
RemainAfterExit=yes
AutoStart=no
ExecStart=/bin/sh -c 'echo app >>$mark.fresh'
UNIT

"$ctl" --socket="$ctl_sock" reload >"$wrk/out" 2>&1 || fail "reload failed"
start_ok app.service && fail "app.service started without its requirement"
grep -q "database.service, which is not defined" "$wrk/mgr.log" ||
    fail "the refusal did not name the missing requirement"

cat >"$units/database.service" <<UNIT
[Service]
Type=oneshot
RemainAfterExit=yes
AutoStart=no
ExecStart=/bin/sh -c 'echo database >>$mark.fresh'
UNIT

start_ok app.service || fail "starting app.service failed: $(cat "$wrk/out")"
wait_absent_or_lines "$mark.fresh" 2
sed -n '1p' "$mark.fresh" | grep -qx database ||
    fail "the requirement did not run first: $(cat "$mark.fresh")"
sed -n '2p' "$mark.fresh" | grep -qx app ||
    fail "the dependent did not run: $(cat "$mark.fresh")"

# 2. Depends-ms= is a gate, so its target is pulled in like Requires=. The
# milestone used to be the one edge the walk did not read.
cat >"$units/ms-user.service" <<UNIT
[Unit]
Depends-ms=milestone.service

[Service]
Type=oneshot
RemainAfterExit=yes
AutoStart=no
ExecStart=/bin/sh -c 'echo user >>$mark.ms'
UNIT

list_out
grep -q "milestone.service=" "$wrk/list" && fail "the milestone was loaded early"
cat >"$units/milestone.service" <<UNIT
[Service]
Type=oneshot
RemainAfterExit=yes
AutoStart=no
ExecStart=/bin/sh -c 'echo milestone >>$mark.ms'
UNIT

start_ok ms-user.service || fail "starting the dependent failed: $(cat "$wrk/out")"
wait_absent_or_lines "$mark.ms" 2
sed -n '1p' "$mark.ms" | grep -qx milestone ||
    fail "the milestone did not run first: $(cat "$mark.ms")"

# 3. Chain-to= names the successor, and the successor is read by the same walk.
# No RemainAfterExit=: a chain hands over when the unit *ends*, so the head has
# to end. That is the dinit shape -- boot, run, pass the baton.
cat >"$units/link-head.service" <<UNIT
[Unit]
Chain-to=link-tail.service

[Service]
Type=oneshot
AutoStart=no
ExecStart=/bin/sh -c 'echo head >>$mark.chain'
UNIT
# A minimal successor: started by Chain-to when the head finishes.
cat >"$units/link-tail.service" <<UNIT
[Service]
Type=oneshot
RemainAfterExit=yes
AutoStart=no
ExecStart=/bin/sh -c 'echo tail >>$mark.chain'
UNIT

start_ok link-head.service || fail "starting the chain head failed: $(cat "$wrk/out")"
wait_absent_or_lines "$mark.chain" 2
list_out
grep -q "link-tail.service=" "$wrk/list" ||
    fail "the successor was not read by the closure: $(cat "$wrk/list")"

# 4. A socket's Service= and a timer's Unit= are references too: the closure
# has to read them, or the trigger fires at a name nobody loaded.
cat >"$units/fire.service" <<UNIT
[Service]
Type=oneshot
RemainAfterExit=yes
AutoStart=no
ExecStart=/bin/sh -c 'echo fired >>$mark.trigger'
UNIT
cat >"$units/fire.timer" <<UNIT
[Timer]
Unit=fire.service
OnActiveSec=50ms
AccuracySec=1ms
UNIT
cat >"$units/spark.socket" <<UNIT
[Socket]
ListenStream=$wrk/spark.sock
Service=fire.service
UNIT

list_out
grep -q "fire.service=" "$wrk/list" && fail "fire.service was loaded before a name pointed at it"

start_ok fire.timer || fail "starting the timer failed: $(cat "$wrk/out")"
wait_absent_or_lines "$mark.trigger" 1
list_out
grep -q "fire.service=" "$wrk/list" ||
    fail "the timer's Unit= was not read by the closure"

# 5. Seventeen links, one start: the ceiling on rounds must not cut the tail
# off. The deepest unit runs first, so a truncated closure cannot pass.
prev=""
last=""
i=0
while [ "$i" -lt 17 ]; do
    next=$((i + 1))
    cur="depth$i.service"
    if [ "$next" -lt 17 ]; then
        cat >"$units/$cur" <<UNIT
[Unit]
Requires=depth$next.service

[Service]
Type=oneshot
RemainAfterExit=yes
AutoStart=no
ExecStart=/bin/sh -c 'echo depth$i >>$mark.deep'
UNIT
    else
        cat >"$units/$cur" <<UNIT
[Service]
Type=oneshot
RemainAfterExit=yes
AutoStart=no
ExecStart=/bin/sh -c 'echo depth$i >>$mark.deep'
UNIT
    fi
    last=$cur
    i=$next
done

start_ok depth0.service || fail "starting a 17-deep chain failed: $(cat "$wrk/out")"
wait_absent_or_lines "$mark.deep" 17
sed -n '1p' "$mark.deep" | grep -qx depth16 ||
    fail "the end of a 17-deep chain did not run first: $(cat "$mark.deep")"
list_out
grep -q "depth16.service=" "$wrk/list" ||
    fail "the tail of a 17-deep chain was never loaded ($last): $(cat "$wrk/list")"

# 6. Thirty-two warnings cannot hide the error that follows them. The
# diagnostic table is smaller than that, so an error that only the table could
# report would have been lost -- and the unit would have been accepted.
{
    printf '[Unit]\n'
    i=0
    while [ "$i" -lt 32 ]; do
        printf 'Wibble%02d=yes\n' "$i"
        i=$((i + 1))
    done
    printf '[Service]\nType=internal\n'
    printf 'Restart=whenever\n'
} >"$wrk/many-warnings.service"

ctl_do load "$wrk/many-warnings.service" &&
    fail "a unit with 32 warnings and a real error was accepted"
grep -q "rejected" "$wrk/mgr.log" ||
    fail "the rejection was not reported"
ctl_do load "$wrk/many-warnings.service" &&
    fail "the same file was accepted on the second try"
list_out
grep -q "many-warnings.service=" "$wrk/list" &&
    fail "the refused unit is in the table anyway"

echo "closure: ok"
