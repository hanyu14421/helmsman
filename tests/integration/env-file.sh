#!/bin/sh
# EnvironmentFile=: the layer DESIGN 9.4 has described from the start.
#
# The key was missing from the field table, so a unit written to that document
# was refused whole with "unknown key EnvironmentFile" before it ran anything.
# What has to be true now: the file is read, it wins over Environment=, "#" and
# blank lines are fine, a leading "-" makes a missing file acceptable, and a
# missing file without it fails the start instead of quietly running a service
# with half its configuration.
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
    [ -f "$wrk/mgr.log" ] && cat "$wrk/mgr.log" >&2
    exit 1
}

units=$wrk/units
mkdir -p "$units"

cat >"$wrk/env" <<EOF
# a comment, and a blank line follow

FROM_FILE=$wrk/from-file
OVERRIDDEN=file-wins
EOF

cat >"$units/reader.service" <<EOF
[Service]
Type=oneshot
RemainAfterExit=yes
Environment=OVERRIDDEN=unit-value
Environment=FROM_FILE=/never
EnvironmentFile=$wrk/env
ExecStart=/bin/sh -c 'echo "\$OVERRIDDEN \$FROM_FILE" >$wrk/seen'
EOF

# The optional spelling, pointing at a file that is not there.
cat >"$units/optional.service" <<EOF
[Service]
Type=oneshot
RemainAfterExit=yes
EnvironmentFile=-$wrk/absent
ExecStart=/bin/sh -c 'echo ran >$wrk/optional-ran'
EOF

# Required, and absent: the start must fail and say which file.
cat >"$units/required.service" <<EOF
[Service]
Type=oneshot
EnvironmentFile=$wrk/absent-required
ExecStart=/bin/sh -c 'echo ran >$wrk/required-ran'
EOF

# A file that is not KEY=value is a refused start, with file and line.
cat >"$wrk/bad" <<EOF
GOOD=1
this line has no equals sign
EOF
cat >"$units/bad.service" <<EOF
[Service]
Type=oneshot
EnvironmentFile=$wrk/bad
ExecStart=/bin/true
EOF

# A name that could never be a variable.
cat >"$wrk/badname" <<EOF
2FAST=1
EOF
cat >"$units/badname.service" <<EOF
[Service]
Type=oneshot
EnvironmentFile=$wrk/badname
ExecStart=/bin/true
EOF

"$bin" --allow-non-pid1 --unit-dir="$units" --control="$wrk/control" \
    >"$wrk/mgr.log" 2>&1 &
mgr=$!
i=0
while [ ! -S "$wrk/control" ]; do
    i=$((i + 1))
    [ "$i" -gt 200 ] && fail "the control socket never appeared"
    sleep 0.05
done

start() {
    "$ctl" --socket="$wrk/control" start "$1" >"$wrk/out" 2>&1
}

start reader.service || fail "the unit with a valid EnvironmentFile did not start: $(cat "$wrk/out")"
i=0
while [ ! -f "$wrk/seen" ]; do
    i=$((i + 1))
    [ "$i" -gt 100 ] && fail "the command never ran"
    sleep 0.05
done
[ "$(cat "$wrk/seen")" = "file-wins $wrk/from-file" ] ||
    fail "the file did not win over Environment=: $(cat "$wrk/seen")"

start optional.service || fail "an optional EnvironmentFile that is absent failed the start: $(cat "$wrk/out")"

start required.service && fail "a required EnvironmentFile that is absent started anyway"
grep -q "absent-required" "$wrk/mgr.log" ||
    fail "the failure did not name the file: $(tail -3 "$wrk/mgr.log")"
[ -f "$wrk/required-ran" ] && fail "the command ran without its configuration"

start bad.service && fail "a file with a line that is not KEY=value was accepted"
grep -q "$wrk/bad:2" "$wrk/mgr.log" ||
    fail "the refused line was not reported with its number: $(tail -3 "$wrk/mgr.log")"

start badname.service && fail "2FAST= was accepted as a variable name"

echo "env-file: ok"
