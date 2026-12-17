#!/bin/sh
# `list` tells the truth about a table it cannot fit in one line.
#
# Two reviewers found this from different ends. The answer used to be formatted
# into one 512-byte payload and cut off when that filled: a machine with 32
# units got 25 and no marker, so a grep for a name depended on where in the
# table it sat. Past that, the DONE header no longer fit and the client got no
# answer at all -- `helmsmanctl list` on PID 1 hung for six seconds and said
# nothing. The answer now streams, breaks only at a ";", and starts every line
# with a name; what this test pins is that nothing is lost and no row is cut.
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
    [ -f "$wrk/mgr.log" ] && tail -20 "$wrk/mgr.log" >&2
    exit 1
}

units=$wrk/units
mkdir -p "$units"

# 30 units, one of them with a name near the 63-character limit: the earlier
# row buffer was 128 bytes and cut "=stopped" off a name that long, so the row
# read as a unit with no state.
i=0
while [ "$i" -lt 30 ]; do
    printf '[Service]\nType=internal\n' >"$units/u$(printf '%02d' "$i").service"
    i=$((i + 1))
done
long=$(printf 'a%.0s' $(seq 1 44))
printf '[Service]\nType=internal\n' >"$units/$long.service"

"$bin" --allow-non-pid1 --unit-dir="$units" --control="$wrk/control" \
    >"$wrk/mgr.log" 2>&1 &
mgr=$!
i=0
while [ ! -S "$wrk/control" ]; do
    i=$((i + 1))
    [ "$i" -gt 200 ] && fail "the control socket never appeared"
    sleep 0.05
done

# The client must answer at all: a streamed answer that never ends is the same
# defect wearing a different hat.
"$ctl" --socket="$wrk/control" list >"$wrk/list" 2>"$wrk/err" ||
    fail "list failed: $(cat "$wrk/err")"
[ -s "$wrk/list" ] || fail "list answered nothing"

rows=$(tr ';' '\n' <"$wrk/list")
n=$(printf '%s\n' "$rows" | grep -c '^..*\.service=')
[ "$n" -eq 31 ] || fail "$n rows for 31 units: $(printf '%s' "$rows" | tr '\n' ' ')"

# Every row ends with a state, including the long one.
printf '%s\n' "$rows" | grep -qx "$long.service=started" ||
    fail "the long name lost its state: $(printf '%s' "$rows" | grep "$long")"

# And the same answer read as one string still parses: consumers that treat the
# whole answer as one "name=state;name=state" line must keep working.
tr -d '\n' <"$wrk/list" | grep -q 'u00.service=started;' ||
    fail "the streamed answer does not read as one string"

echo "list-shape: ok"
