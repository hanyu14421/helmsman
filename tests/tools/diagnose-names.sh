#!/bin/sh
# The release matrix's diagnosis is a parser, and this file exists because a
# parser that silently matches nothing looks exactly like an instrument that
# says "red": for one afternoon three knobs ran zero tests and reported
# "still red", and the program's own suite could not notice, because the
# parser lives in the CI tool rather than in the program.
#
# So the functions are read out of tools/release-cell.sh -- extracted from the
# file the cell actually runs, never copied here -- and fed logs shaped like
# the ones meson writes. Two things are checked: that a display name splits
# into the suite and test it carries, and that the name handed back to
# `meson test` is a bare one, since neither `unit - helmsman:file` nor
# `unit:file` is a selector.
set -eu

here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
src="$here/../../tools/release-cell.sh"
tmp=$(mktemp -d) || exit 1
trap 'rm -rf "$tmp"' EXIT HUP INT TERM

sed -n '/^split_name()/,/^}/p;/^failed_names()/,/^}/p' "$src" >"$tmp/fn.sh"
if [ ! -s "$tmp/fn.sh" ]; then
    echo "could not extract split_name/failed_names from $src" >&2
    exit 1
fi
# shellcheck source=/dev/null
. "$tmp/fn.sh"

fail=0
bad() { echo "FAIL: $*" >&2; fail=1; }

# Split: both spellings meson has used, and nothing left over that would make
# the name unselectable.
expect_split() {
    want_suite=$1 want_bare=$2 name=$3
    split_name "$name"
    [ "$suite" = "$want_suite" ] || bad "$name -> suite '$suite', want '$want_suite'"
    [ "$bare" = "$want_bare" ] || bad "$name -> bare '$bare', want '$want_bare'"
    case "$bare" in
    *:* | *' - '* | *' / '*) bad "$name -> bare '$bare' still carries a separator" ;;
    esac
}
expect_split unit file 'unit - helmsman:file'
expect_split unit loop-timer 'unit - helmsman:loop-timer'
expect_split integration mount-async 'integration - helmsman:mount-async'
expect_split integration cgroup-scope 'helmsman:integration / cgroup-scope'
expect_split unit file 'helmsman:unit / file'

# Extraction: every red result word names a test; a passing one does not; the
# summary-of-failures repeat does not produce a second copy.
cat >"$tmp/log" <<'EOF'
  1/116 unit - helmsman:loop-timer           OK        0.10s
 50/116 unit - helmsman:file                 FAIL      0.16s   killed by signal 4 SIGILL
  7/116 integration - helmsman:power         TIMEOUT   90.00s
  8/116 integration - helmsman:mount-async   ERROR     0.00s
  9/116 integration - helmsman:aux-pids      INTERRUPT 1.20s
 10/116 helmsman:integration / cgroup-scope  FAIL      2.00s

Summary of Failures:

 50/116 unit - helmsman:file                 FAIL      0.16s   killed by signal 4 SIGILL
EOF
cat >"$tmp/want" <<'EOF'
helmsman:integration / cgroup-scope
integration - helmsman:aux-pids
integration - helmsman:mount-async
integration - helmsman:power
unit - helmsman:file
EOF
failed_names "$tmp/log" >"$tmp/got"
if ! diff -u "$tmp/want" "$tmp/got"; then
    bad "failed_names did not return the red tests"
fi

# The selector: a display name must never be the thing handed back. This is
# the mistake itself, so it is checked textually against the real file rather
# than by remembering to notice it in a review.
if grep -n 'meson test' "$src" | grep -q '"\$name"'; then
    bad 'release-cell.sh passes "$name" (a display name) to meson test'
fi
if ! grep -q -- '--suite "\$suite" "\$bare"' "$src"; then
    bad 'release-cell.sh no longer selects with --suite "$suite" "$bare"'
fi

if [ "$fail" -ne 0 ]; then
    echo "diagnosis parser: FAILED" >&2
    exit 1
fi
echo "diagnosis parser: suite/bare split, red result words, bare-name selector"
