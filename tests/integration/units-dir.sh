#!/bin/sh
# Units from a directory: enable links become Wants=, a masked unit is not
# loaded, and enable/disable over the control socket change the tree on disk.
set -eu

bin=$1
ctl=$2
wrk=$(mktemp -d)
mgr=""
trap 'kill ${mgr:-0} 2>/dev/null || true; rm -rf "$wrk"' EXIT

fail() {
    echo "FAIL: $*" >&2
    if [ -f "$wrk/mgr.log" ]; then
        echo "--- manager log ---" >&2
        cat "$wrk/mgr.log" >&2
    fi
    exit 1
}

units=$wrk/units
mkdir -p "$units/base.service.wants"

cat > "$units/base.service" <<UNIT
[Service]
Type=internal
UNIT
cat > "$units/child.service" <<UNIT
[Service]
Type=oneshot
AutoStart=false
ExecStart=/bin/sh -c "printf ran > $wrk/child.out"
UNIT
ln -s ../child.service "$units/base.service.wants/child.service"
ln -s /dev/null "$units/off.service"

"$bin" --allow-non-pid1 --unit-dir="$units" --once >"$wrk/mgr.log" 2>&1 ||
    fail "the manager exited non-zero"

grep -q "units in $units: 2 loaded, 1 masked, 0 rejected" "$wrk/mgr.log" ||
    fail "the directory was not summarised as expected"
grep -q "unit off.service is masked" "$wrk/mgr.log" ||
    fail "the masked unit was not reported"

# The enable link is the only thing that starts child: nothing else wants it.
[ -f "$wrk/child.out" ] || fail "the enable link did not start the unit"

# The masked unit must not be observable through the control plane either.
sock=$wrk/control
mkdir -p "$units/off.service.wants"
"$bin" --allow-non-pid1 --control="$sock" --unit-dir="$units" \
    >"$wrk/mgr.log" 2>&1 &
mgr=$!
i=0
while [ ! -S "$sock" ]; do
    i=$((i + 1))
    [ "$i" -gt 100 ] && fail "the control socket never appeared"
    sleep 0.05
done

"$ctl" --socket="$sock" list >"$wrk/list" 2>&1 || fail "list failed"
grep -q "base.service=" "$wrk/list" || fail "base.service is not listed"
if grep -q "off.service" "$wrk/list"; then
    fail "a masked unit was loaded"
fi

# disable removes the links enable would have written, and says how many.
"$ctl" --socket="$sock" disable child >"$wrk/out" 2>&1 ||
    fail "disable failed"
grep -q "disabled (1 link removed)" "$wrk/out" || fail "disable said nothing useful"
[ -e "$units/base.service.wants/child.service" ] &&
    fail "disable left the link behind"

# Enable needs WantedBy=, and the loaded unit has none: refuse, do not guess.
"$ctl" --socket="$sock" enable base >"$wrk/out" 2>&1 &&
    fail "enable without WantedBy= was accepted"
grep -q "no \[Install\] WantedBy=" "$wrk/out" ||
    fail "the refusal did not name the missing key"

# Masking a unit that exists as a real file must refuse: /etc may be the only
# copy of it, and "mask" is not "delete".
"$ctl" --socket="$sock" mask base >"$wrk/out" 2>&1 &&
    fail "masking a real file was accepted"
grep -q "real file" "$wrk/out" || fail "the mask refusal did not explain itself"
[ -f "$units/base.service" ] || fail "the refused mask damaged the unit"

# A unit that is not there yet can still be masked, and unmasked again.
"$ctl" --socket="$sock" mask ghost >"$wrk/out" 2>&1 || fail "mask ghost failed"
[ -L "$units/ghost.service" ] || fail "mask ghost created nothing"
"$ctl" --socket="$sock" unmask ghost >"$wrk/out" 2>&1 || fail "unmask failed"
[ -e "$units/ghost.service" ] && fail "unmask left the link behind"

kill "$mgr" 2>/dev/null || true
wait "$mgr" 2>/dev/null || true
echo "ok"
