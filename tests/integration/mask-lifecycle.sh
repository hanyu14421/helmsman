#!/bin/sh
# A mask is a fact about the disk, and it has to reach a unit that is already in
# the table. So does a template's life: created, rewritten, masked, unloaded.
# And a directory that cannot be read is not an empty one.
#
# The mask cells are the ones the review named: `reload` cannot always take a
# masked unit out of the table (a hard dependent pins it), reading a name never
# looks at the disk again, and re-linking put the edges back -- three ways for a
# mask to be quietly ignored by a manager that had already booted.
set -eu

bin=$1
ctl=$2
wrk=$(mktemp -d)
mgr=""
cleanup() {
    [ -n "$mgr" ] && kill "$mgr" 2>/dev/null || true
    chmod 755 "$wrk/units" 2>/dev/null || true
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

cat >"$units/base.service" <<UNIT
[Service]
Type=oneshot
RemainAfterExit=yes
AutoStart=yes
ExecStart=/bin/true
UNIT
cat >"$units/top.service" <<UNIT
[Unit]
Requires=base.service

[Service]
Type=oneshot
RemainAfterExit=yes
AutoStart=no
ExecStart=/bin/true
UNIT
cat >"$units/foo@.service" <<UNIT
[Service]
Type=oneshot
RemainAfterExit=yes
ExecStart=/bin/true
UNIT

ctl_sock=$wrk/control
"$bin" --allow-non-pid1 --unit-dir="$units" --control="$ctl_sock" \
    >"$wrk/mgr.log" 2>&1 &
mgr=$!

i=0
while [ ! -S "$ctl_sock" ]; do
    i=$((i + 1))
    [ "$i" -gt 200 ] && fail "the control socket never appeared"
    sleep 0.05
done

ctl_do() {
    "$ctl" --socket="$ctl_sock" "$@" >"$wrk/out" 2>&1
}

# 1. Mask a unit that is loaded *and* referenced, then reload. It stays in the
# table -- `top` requires it, so unloading is refused -- and the mask has to win
# anyway: `start` must refuse, and the log must say the mask is why.
ctl_do start top.service || fail "top.service did not start: $(cat "$wrk/out")"
rm -f "$units/base.service"
ln -s /dev/null "$units/base.service"
ctl_do reload || fail "reload failed: $(cat "$wrk/out")"
grep -q "base.service: gone from disk but still active" "$wrk/mgr.log" ||
    fail "the manager did not notice the mask reached an active unit"

ctl_do stop top.service || fail "stopping top.service failed: $(cat "$wrk/out")"
i=0
while :; do
    ctl_do status top.service || fail "status failed"
    grep -q "top.service stopped" "$wrk/out" && break
    i=$((i + 1))
    [ "$i" -gt 100 ] && fail "top.service never stopped: $(cat "$wrk/out")"
    sleep 0.05
done

# Stop it first: a start of a unit that is already up answers "ok" without
# calling the start path at all, and that would prove nothing about the mask.
ctl_do stop base.service || fail "stopping base.service failed: $(cat "$wrk/out")"
i=0
while :; do
    ctl_do status base.service || fail "status failed"
    grep -q "base.service stopped" "$wrk/out" && break
    i=$((i + 1))
    [ "$i" -gt 100 ] && fail "base.service never stopped"
    sleep 0.05
done

ctl_do start base.service &&
    fail "a masked unit was started after being loaded"
grep -q "base.service: masked, not started" "$wrk/mgr.log" ||
    fail "the refusal did not name the mask"

ctl_do start top.service &&
    fail "a unit whose requirement is masked started anyway"
ctl_do stop top.service 2>/dev/null || true

# 2. A template rewritten on disk is "updated", not "new": it was already here,
# and a count that says otherwise makes every reload look like a load.
rm -f "$units/base.service"
ctl_do reload || fail "reload after unmasking failed: $(cat "$wrk/out")"
cat >"$units/foo@.service" <<UNIT
[Service]
Type=oneshot
RemainAfterExit=yes
ExecStart=/bin/sh -c 'echo rewritten'
UNIT
ctl_do reload || fail "reload of the template failed: $(cat "$wrk/out")"
grep -qE "^0 new, [1-9][0-9]* updated" "$wrk/out" ||
    fail "the template rewrite was not counted as an update: $(cat "$wrk/out")"
grep -qE "^[1-9][0-9]* new" "$wrk/out" &&
    fail "the template rewrite was counted as a new unit: $(cat "$wrk/out")"


# 3. Mask the template: it stops being a template at all. Nothing else in the
# tree ever looked at templates on reload, so a masked factory went on
# manufacturing instances from a file that no longer says that.
ln -sf /dev/null "$units/foo@.service"
ctl_do reload || fail "reload after masking the template failed"
grep -q "template foo@.service: gone from disk, unloaded" "$wrk/mgr.log" ||
    fail "the masked template was not retracted"

# 4. And the other half: `load` a template, then `unload` it. Unloading a
# template used to answer "no such unit", because the lookup only knew services.
cat >"$loose/meal@.service" <<UNIT
[Service]
Type=oneshot
RemainAfterExit=yes
ExecStart=/bin/true
UNIT
ctl_do load "$loose/meal@.service" || fail "loading a template failed: $(cat "$wrk/out")"
ctl_do unload meal@.service || fail "unloading a template failed: $(cat "$wrk/out")"
grep -q "template meal@.service: unloaded" "$wrk/mgr.log" ||
    fail "the unload was not reported as a template's"
ctl_do unload meal@.service &&
    fail "the template was unloaded twice"
grep -q "no such unit" "$wrk/out" ||
    fail "the second unload did not say the template was gone"

# 5. A directory that cannot be read is not an empty one. A manager that treats
# EACCES as "no units" comes up with no units and no complaint, and only the
# operator knows why.
chmod 000 "$units"
# Root (and anyone with CAP_DAC_OVERRIDE, which is how the container jobs run)
# can read a 000 directory, so there is nothing here to report: the cell would
# be asserting a permission the uid does not have. Say so and move on -- a
# silent pass would be a cell that stopped testing anything.
if ls "$units" >/dev/null 2>&1; then
    echo "mask-lifecycle: this uid reads a 000 directory; the scan-error cell"
    echo "mask-lifecycle: cannot be set up here, skipped (root?)" >&2
    chmod 755 "$units"
else
    ctl_do reload &&
        fail "a reload over an unreadable directory reported success"
    grep -q "cannot scan unit directories" "$wrk/mgr.log" ||
        fail "the unreadable directory was not reported: $(cat "$wrk/out")"
    chmod 755 "$units"
    ctl_do reload || fail "reload after restoring permissions failed"
fi

# 6. Two files deleted together, one requiring the other, both go. The batch
# is read in table order, so the required one is asked first and refused by an
# edge whose owner is still in the table; a rescan that stops at that verdict
# leaves a unit nobody on disk can explain. The two-pass answer is what makes
# "both files are gone" mean "both units are gone".
cat >"$units/pair_a.service" <<UNIT
[Service]
Type=oneshot
RemainAfterExit=yes
AutoStart=no
ExecStart=/bin/true
UNIT
cat >"$units/pair_b.service" <<UNIT
[Unit]
Requires=pair_a.service

[Service]
Type=oneshot
RemainAfterExit=yes
AutoStart=no
ExecStart=/bin/true
UNIT
ctl_do reload || fail "loading the pair failed: $(cat "$wrk/out")"
rm -f "$units/pair_a.service" "$units/pair_b.service"
ctl_do reload || fail "the reload that drops the pair failed: $(cat "$wrk/out")"
ctl_do list || fail "the manager is not answering"
grep -q "pair_a.service=\|pair_b.service=" "$wrk/out" &&
    fail "a unit whose file is gone survived the rescan: $(cat "$wrk/out")"
grep -q "service pair_a.service: kept\|service pair_b.service: kept" \
    "$wrk/mgr.log" &&
    fail "a gone unit was kept: $(grep "pair_" "$wrk/mgr.log")"

# 7. Three nodes, one chain, all three files deleted. The scan sorts names, so
# the deepest mount is asked first: chain_a requires nothing, chain_b requires
# chain_a, chain_c requires chain_b, and the table is walked a, b, c -- every
# refusal points at a unit that is still in the table, and a fixed number of
# passes (2, 3, any) leaves the head behind. Only "ask again while asking gets
# somewhere" drops all three.
cat >"$units/chain_a.service" <<UNIT
[Service]
Type=oneshot
RemainAfterExit=yes
AutoStart=no
ExecStart=/bin/true
UNIT
cat >"$units/chain_b.service" <<UNIT
[Unit]
Requires=chain_a.service

[Service]
Type=oneshot
RemainAfterExit=yes
AutoStart=no
ExecStart=/bin/true
UNIT
cat >"$units/chain_c.service" <<UNIT
[Unit]
Requires=chain_b.service

[Service]
Type=oneshot
RemainAfterExit=yes
AutoStart=no
ExecStart=/bin/true
UNIT
ctl_do reload || fail "loading the chain failed: $(cat "$wrk/out")"
rm -f "$units/chain_a.service" "$units/chain_b.service" "$units/chain_c.service"
ctl_do reload || fail "the reload that drops the chain failed: $(cat "$wrk/out")"
ctl_do list || fail "the manager is not answering"
grep -q "chain_[abc].service=" "$wrk/out" &&
    fail "the head of a vanished chain survived: $(cat "$wrk/out")"
grep -q "service chain_[abc].service: kept" "$wrk/mgr.log" &&
    fail "a gone chain unit was kept: $(grep "chain_" "$wrk/mgr.log")"

echo "mask-lifecycle: ok"
