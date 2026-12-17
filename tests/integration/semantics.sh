#!/bin/sh
# The dialect rules, and the promise that they are said out loud.
#
# Every rule below exists because the quiet version was worse than the loud one:
# a unit that says something this manager cannot mean either got refused with a
# message about something else, or ran and did the wrong thing on purpose.
# Each case therefore checks three things, not one:
#
#   * the verdict -- refused or accepted, and a refused file leaves no unit
#     behind to answer `start` with a different error later;
#   * the reason -- a message naming the key and the spelling, not "line 0:
#     invalid", and a hint whose advice is true (the case that follows the hint
#     has to load);
#   * the consequence -- what the program actually received, or that the last
#     value of a repeated key is the one in force.
#
# The last block is the one that is easy to leave untested: a warning only
# exists if somebody sees it. A repeated single-value key and the cross-key
# verdicts (`Type=internal` past an `ExecStart=`) have to reach both readers --
# the reply of `load` and the manager's log during a boot scan.
#
# Usage: tests/integration/semantics.sh <helmsman> <helmsmanctl>
set -u

bin=${1:?the manager binary}
ctl=${2:?the client binary}

wrk=$(mktemp -d)
units=$wrk/units
mkdir -p "$units"
mgr=""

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
    echo "--- manager log ---" >&2
    sed -n '1,160p' "$wrk/mgr.log" >&2 2>/dev/null
    echo "--- units ---" >&2
    for f in "$units"/*; do
        [ -f "$f" ] || continue
        echo "### $f" >&2
        cat "$f" >&2
    done
    exit 1
}

# A unit file, one line per argument, so a `%` in it stays a `%`.
unit() {
    name=$1
    shift
    printf '%s\n' "$@" >"$units/$name"
}

start_manager() {
    rm -f "$wrk/c.sock"
    "$bin" --allow-non-pid1 --unit-dir="$units" --control="$wrk/c.sock" \
        >>"$wrk/mgr.log" 2>&1 &
    mgr=$!
    i=0
    while [ ! -S "$wrk/c.sock" ]; do
        i=$((i + 1))
        [ "$i" -lt 100 ] || fail "manager did not come up"
        sleep 0.1
    done
}

state_of() {
    "$ctl" --socket="$wrk/c.sock" list 2>/dev/null | tr ';' '\n' |
        grep "^$1=" || true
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

wait_file() {
    n=0
    while [ "$n" -lt 100 ]; do
        [ -s "$2" ] && return 0
        n=$((n + 1))
        sleep 0.1
    done
    fail "$1: $2 never appeared"
}

# Refuse a file, and insist the refusal names the right thing: a test that only
# looks at the exit status passes on any error at all, including the wrong one.
refuse() {
    what=$1
    name=$2
    want=$3
    out=$("$ctl" --socket="$wrk/c.sock" load "$units/$name" 2>&1)
    rc=$?
    [ "$rc" -ne 0 ] || fail "$what: load of $name was accepted: $out"
    case $out in
    *"$want"*) ;;
    *) fail "$what: the refusal does not mention '$want': $out" ;;
    esac
    [ -z "$(state_of "$name")" ] || fail "$what: $name is in the table anyway"
    echo "$out"
}

accept() {
    what=$1
    name=$2
    out=$("$ctl" --socket="$wrk/c.sock" load "$units/$name" 2>&1)
    rc=$?
    [ "$rc" -eq 0 ] || fail "$what: load of $name was refused: $out"
    echo "$out"
}

start_manager

# 1. A one-shot that restarts itself is an infinite loop, and the loop was real:
# twelve runs of a finished job in 1.2 s, with RestartLimit= -1 the default.
# systemd refuses this pair at load time; so do we now.
unit once.service '[Service]' 'Type=oneshot' 'ExecStart=/bin/true' \
    'Restart=always'
out=$(refuse "1 oneshot+always" once.service "Restart=always on Type=oneshot")
case $out in
*on-failure*) ;;
*) fail "1: the hint does not name the alternative: $out" ;;
esac
# The alternative it names has to be the one that works: a hint that is not
# true is a second bug wearing the first one's clothes.
unit retry.service '[Service]' 'Type=oneshot' 'ExecStart=/bin/false' \
    'Restart=on-failure' 'RestartLimit=2' 'AutoStart=no'
accept "1 retry" retry.service >/dev/null

# 2. A leading '-' is systemd's "ignore this failure". Passing it through hands
# the program a literal "-/bin/false", which is why the old behaviour was two
# bugs: refused with a message about absolute paths on ExecStart=, and
# accepted-then-ENOENT on ExecStartPre=.
unit dash.service '[Service]' 'ExecStart=-/bin/false'
out=$(refuse "2 dash ExecStart" dash.service "ExecStart starts with '-'")
case $out in
*absolute*) fail "2: it reported the wrong reason too: $out" ;;
esac
# The three list keys never reach check_command(), so each one needs its own
# case: a fix made in the wrong place stays invisible otherwise.
for key in ExecStartPre ExecStartPost ExecStopPost; do
    unit "l$key.service" '[Service]' "$key=-/bin/false" 'ExecStart=/bin/true'
    refuse "2 dash $key" "l$key.service" "$key starts with '-'" >/dev/null
done

# 3. '%%' buys one percent in systemd and two here. It is a warning rather than
# a refusal because "${dir%%:*}" is a shell idiom, so the case that matters is
# the one a warning is worth nothing without: what the program receives.
unit pct2.service '[Service]' 'Type=oneshot' 'AutoStart=no' \
    'ExecStart=/bin/echo 100%%' "StandardOutput=file:$wrk/pct2"
out=$(accept "3 %%" pct2.service)
case $out in
*warning:*) ;;
*) fail "3: no warning for %%: $out" ;;
esac
"$ctl" --socket="$wrk/c.sock" start pct2.service >/dev/null || fail "3: start"
wait_file "3" "$wrk/pct2"
[ "$(cat "$wrk/pct2")" = "100%%" ] ||
    fail "3: the program did not receive both percent signs: '$(cat "$wrk/pct2")'"
# The three list keys are checked by a second entry point, so one of them has
# to be in the matrix or a warning that only reaches the scalar path is a
# warning half the units never see.
unit pct2pre.service '[Service]' 'Type=oneshot' 'AutoStart=no' \
    'ExecStartPre=/bin/echo 100%%' 'ExecStart=/bin/true'
out=$(accept "3 %% pre" pct2pre.service)
case $out in
*warning:*) ;;
*) fail "3: no warning on ExecStartPre: $out" ;;
esac

# 4. A single '%x' is a warning, not a refusal -- printf formats and `date +%Y`
# are ordinary arguments -- and the warning has to be true: the program gets
# the text, not an expansion.
unit pct.service '[Service]' 'Type=oneshot' 'AutoStart=no' \
    'ExecStart=/bin/echo %Y' "StandardOutput=file:$wrk/pct"
out=$(accept "4 %" pct.service)
case $out in
*warning:*) ;;
*) fail "4: no warning for %Y: $out" ;;
esac
"$ctl" --socket="$wrk/c.sock" start pct.service >/dev/null || fail "4: start"
wait_file "4" "$wrk/pct"
[ "$(cat "$wrk/pct")" = "%Y" ] ||
    fail "4: the program did not receive the literal %Y: '$(cat "$wrk/pct")'"

# 5. The same for '$': the dollar sign reaches the program and the warning says
# so. Environment= is the key that substitutes, which is why the message points
# there.
unit dollar.service '[Service]' 'Type=oneshot' 'AutoStart=no' \
    'ExecStart=/bin/echo $HOME' "StandardOutput=file:$wrk/var"
out=$(accept "5 dollar" dollar.service)
case $out in
*warning:*) ;;
*) fail "5: no warning for \$HOME: $out" ;;
esac
"$ctl" --socket="$wrk/c.sock" start dollar.service >/dev/null || fail "5: start"
wait_file "5" "$wrk/var"
[ "$(cat "$wrk/var")" = '$HOME' ] ||
    fail "5: \$HOME was expanded: '$(cat "$wrk/var")'"

# 6. A repeated single-value key loads, keeps the last value, and says so in the
# reply -- naming the key, since "key repeated" without a name costs a bisect.
unit dup.service '[Service]' 'Type=simple' 'AutoStart=no' \
    'ExecStart=/bin/false' 'Restart=no' 'Restart=always' 'RestartSec=1s'
out=$(accept "6 duplicate" dup.service)
case $out in
*warning:*) ;;
*) fail "6: the reply carries no warning: $out" ;;
esac
case $out in
*Restart*) ;;
*) fail "6: the warning does not name the key: $out" ;;
esac
# And the last value is the one in force: it restarts. The control plane counts
# the restarts, so the assertion is a number rather than a state that a slow
# poll could catch on either side.
"$ctl" --socket="$wrk/c.sock" start dup.service >/dev/null || fail "6: start"
n=0
while [ "$n" -lt 100 ]; do
    case $("$ctl" --socket="$wrk/c.sock" status dup.service 2>/dev/null) in
    *restarts=0*) ;;
    *restarts=*) break ;;
    esac
    n=$((n + 1))
    sleep 0.1
done
case $("$ctl" --socket="$wrk/c.sock" status dup.service 2>/dev/null) in
*restarts=0*) fail "6: Restart=no won; the last value did not" ;;
esac
# The other order, so "it restarted" cannot be explained by the first value.
unit dupno.service '[Service]' 'Type=simple' 'AutoStart=no' \
    'ExecStart=/bin/false' 'Restart=always' 'Restart=no'
accept "6 last wins" dupno.service >/dev/null
"$ctl" --socket="$wrk/c.sock" start dupno.service >/dev/null || fail "6: start"
wait_state dupno.service failed
sleep 0.3
case $("$ctl" --socket="$wrk/c.sock" status dupno.service 2>/dev/null) in
*restarts=0*) ;;
*) fail "6: Restart=always won; the last value did not" ;;
esac

# 7. A ring the link pass finds is in the reply, not only in the log. The log
# line is written once, and a `load` that answers "loaded a.service" sends the
# operator looking for the reason of the `dependency failed` that follows.
unit a.service '[Unit]' 'Requires=b.service' '[Service]' 'AutoStart=no' \
    'ExecStart=/bin/true'
unit b.service '[Unit]' 'Requires=a.service' '[Service]' 'AutoStart=no' \
    'ExecStart=/bin/true'
# Either half may be the one that closes the ring -- loading a may pull b in
# from the same directory -- so the ring has to appear in one of the two
# replies, and it has to spell its members.
out=$("$ctl" --socket="$wrk/c.sock" load "$units/a.service" 2>&1)
out="$out $("$ctl" --socket="$wrk/c.sock" load "$units/b.service" 2>&1)"
case $out in
*dependency\ cycle*) ;;
*) fail "7: neither reply names the ring: $out" ;;
esac
case $out in
*a.service\ -\>*|*-\>\ a.service*) ;;
*) fail "7: the ring is not spelled: $out" ;;
esac
# A start that cannot move because of the ring says which ring it is; the bare
# "dependency failed" would send the reader to the wrong unit.
out=$("$ctl" --socket="$wrk/c.sock" start a.service 2>&1)
rc=$?
[ "$rc" -ne 0 ] || fail "7: start of a ring member succeeded"
case $out in
*dependency\ failed*) ;;
*) fail "7: start did not fail on the dependency: $out" ;;
esac
case $out in
*dependency\ cycle*) ;;
*) fail "7: start did not name the ring: $out" ;;
esac

# 8. Warnings reach the log during a boot scan, including the ones that have no
# line of their own -- and those must not claim "line 0".
unit w.service '[Service]' 'Type=simple' 'ExecStart=/bin/sleep 30' \
    'Restart=no' 'Restart=always'
unit m.service '[Service]' 'Type=internal' 'ExecStart=/bin/true'
kill "$mgr" 2>/dev/null || true
wait "$mgr" 2>/dev/null || true
mgr=""
start_manager
grep -q "unit w\.service:5: key repeated" "$wrk/mgr.log" ||
    fail "8: the repeated-key warning is not in the log"
grep -q "unit m\.service: Type=internal ignores ExecStart" "$wrk/mgr.log" ||
    fail "8: the cross-key warning is not in the log"
if grep -q "[: ]0: " "$wrk/mgr.log"; then
    fail "8: a diagnostic claimed line 0"
fi

echo "--- all passed" >&2
