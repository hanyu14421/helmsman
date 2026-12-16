#!/bin/sh
# A name in a unit file is worth one read of the disk.
#
# dinit's loading model, not systemd's cached one: a manager that has booted
# over an empty directory still answers "start foo" by reading foo, and a unit
# read that way gets the same treatment for the names it mentions. Every cell
# here therefore boots with an empty unit directory and drops the files in
# afterwards -- that is the only shape in which "on disk but not loaded" can
# exist while the boot scan is still eager.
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
loose=$wrk/loose
mkdir -p "$units" "$loose"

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

has_unit() {
    "$ctl" --socket="$ctl_sock" list >"$wrk/list" 2>&1 || fail "list failed"
    grep -q "\(^\|;\)$1=" "$wrk/list"
}

wait_for_lines() {
    file=$1
    want=$2
    i=0
    while [ ! -f "$file" ] || [ "$(wc -l <"$file")" -lt "$want" ]; do
        i=$((i + 1))
        [ "$i" -gt 100 ] &&
            fail "$file never reached $want line(s): $(cat "$file" 2>/dev/null)"
        sleep 0.05
    done
}

mark=$wrk/order

# 1. `ctl load` names a file somewhere else; what that file requires is read
# from the unit directory, and the requirement runs first.
cat >"$units/dep.service" <<UNIT
[Service]
Type=oneshot
RemainAfterExit=yes
AutoStart=no
ExecStart=/bin/sh -c 'echo dep >>$mark'
UNIT

cat >"$loose/only.service" <<UNIT
[Unit]
Requires=dep.service

[Service]
Type=oneshot
RemainAfterExit=yes
AutoStart=no
ExecStart=/bin/sh -c 'echo only >>$mark'
UNIT

has_unit dep.service && fail "dep.service was read before anyone named it"
"$ctl" --socket="$ctl_sock" load "$loose/only.service" >"$wrk/out" 2>&1 ||
    fail "loading only.service failed: $(cat "$wrk/out")"
has_unit dep.service || fail "the name was not read from the unit directory"
"$ctl" --socket="$ctl_sock" start only.service >"$wrk/out" 2>&1 ||
    grep -q "waiting for dependencies" "$wrk/out" ||
    fail "starting only.service failed: $(cat "$wrk/out")"
wait_for_lines "$mark" 2
[ "$(sed -n '1p' "$mark")" = dep ] ||
    fail "the requirement did not run first: $(cat "$mark")"
[ "$(sed -n '2p' "$mark")" = only ] ||
    fail "only.service did not run after its requirement: $(cat "$mark")"

# 2. `start` on a name the manager has never seen reads it: the file appears
# after boot, and the answer is a start, not "no such unit".
cat >"$units/late.service" <<UNIT
[Service]
Type=oneshot
RemainAfterExit=yes
AutoStart=no
ExecStart=/bin/sh -c 'echo late >>$mark.late'
UNIT

has_unit late.service && fail "late.service was loaded without being named"
"$ctl" --socket="$ctl_sock" start late.service >"$wrk/out" 2>&1 ||
    grep -q "waiting for dependencies" "$wrk/out" ||
    fail "start of an unloaded but present unit failed: $(cat "$wrk/out")"
wait_for_lines "$mark.late" 1
has_unit late.service || fail "the name was read but the unit is not listed"

# 3. The closure goes as deep as the names do: one start reads the whole chain.
cat >"$units/head.service" <<UNIT
[Unit]
Requires=mid.service

[Service]
Type=oneshot
RemainAfterExit=yes
AutoStart=no
ExecStart=/bin/sh -c 'echo head >>$mark.chain'
UNIT
cat >"$units/mid.service" <<UNIT
[Unit]
Requires=tail.service

[Service]
Type=oneshot
RemainAfterExit=yes
AutoStart=no
ExecStart=/bin/sh -c 'echo mid >>$mark.chain'
UNIT
cat >"$units/tail.service" <<UNIT
[Service]
Type=oneshot
RemainAfterExit=yes
AutoStart=no
ExecStart=/bin/sh -c 'echo tail >>$mark.chain'
UNIT

has_unit head.service && fail "head.service was loaded without being named"
"$ctl" --socket="$ctl_sock" start head.service >"$wrk/out" 2>&1 ||
    grep -q "waiting for dependencies" "$wrk/out" ||
    fail "starting the head of a chain failed: $(cat "$wrk/out")"
wait_for_lines "$mark.chain" 3
has_unit mid.service || fail "the middle of the chain was not read"
has_unit tail.service || fail "the end of the chain was not read"
sed -n '1p' "$mark.chain" | grep -qx tail ||
    fail "the end of the chain did not run first: $(cat "$mark.chain")"

# 4. Masked outranks named. A reference is not a way to switch a unit back on,
# the dependent has to be told its requirement is not there, and the log has to
# say the mask was the reason (an empty file would answer "not loaded" too).
ln -s /dev/null "$units/off.service"
cat >"$loose/needy.service" <<UNIT
[Unit]
Requires=off.service

[Service]
Type=oneshot
ExecStart=/bin/true
UNIT

"$ctl" --socket="$ctl_sock" load "$loose/needy.service" >"$wrk/out" 2>&1 ||
    fail "loading needy.service failed: $(cat "$wrk/out")"
has_unit off.service && fail "a masked unit was loaded because a name pointed at it"
grep -q "off.service: masked, not read by name" "$wrk/mgr.log" ||
    fail "the mask was not the answer the log gave for the name"
grep -q "rejected while being loaded by name" "$wrk/mgr.log" &&
    fail "a mask was reported as a broken file"
"$ctl" --socket="$ctl_sock" start needy.service >"$wrk/out" 2>&1 &&
    fail "a unit whose requirement is masked started anyway"
grep -q "off.service, which is not defined" "$wrk/mgr.log" ||
    fail "the refusal did not name the missing requirement"

# 5. A name that is neither loaded nor on disk is still just a refusal: the
# loader does not invent a unit out of a string.
"$ctl" --socket="$ctl_sock" start nowhere.service >"$wrk/out" 2>&1 &&
    fail "a unit that does not exist was started"
grep -q "no such unit" "$wrk/out" || fail "the refusal did not say why"

echo "pull-in: ok"
