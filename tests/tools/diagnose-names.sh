#!/bin/sh
# The release matrix's diagnosis is a parser and an arithmetic, and this file
# exists because both have already been wrong in ways that look like answers:
#
#   - three knobs ran zero tests and said "still red", because the log's
#     display name is not a `meson test` selector;
#   - and a knob's status was `$?` after a loop over the failed tests, so a
#     knob that fixed two of three failures and left one standing was reported
#     GREEN -- wrong in the one direction a diagnosis must never be wrong.
#
# Neither was visible from inside the program: this lives in the CI tool, and
# the tool only speaks when a cell is already red. So the functions are read
# out of tools/release-cell.sh -- extracted from the file the cell runs, never
# copied here -- and driven on logs shaped like meson's.
set -eu

here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
src="$here/../../tools/release-cell.sh"
tmp=$(mktemp -d) || exit 1
trap 'rm -rf "$tmp"' EXIT HUP INT TERM

sed -n '/^split_name()/,/^}/p;/^failed_names()/,/^}/p;/^note()/,/^}/p;/^install_debugger()/,/^}/p;/^diagnose()/,/^}/p' \
    "$src" >"$tmp/fn.sh"
if [ ! -s "$tmp/fn.sh" ]; then
    echo "could not extract the diagnosis functions from $src" >&2
    exit 1
fi
# shellcheck source=/dev/null
. "$tmp/fn.sh"

# The installer is not under test, and neither is the debugger: a cell with no
# test binary to open must simply say so, not go looking for apt.
install_debugger() { return 1; }

fail=0
bad() { echo "FAIL: $*" >&2; fail=1; }

# --- the name a log carries is not the name meson accepts -------------------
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

# --- every red result word names a test, a green one does not --------------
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
diff -u "$tmp/want" "$tmp/got" || bad "failed_names did not return the red tests"

# --- the selector ----------------------------------------------------------
# A display name must never be the thing handed back. Checked textually
# against the real file as well as by watching the stub below.
if grep -n 'meson test' "$src" | grep -q '"\$name"'; then
    bad 'release-cell.sh passes "$name" (a display name) to meson test'
fi
if ! grep -q -- '--suite "\$suite" "\$bare"' "$src"; then
    bad 'release-cell.sh no longer selects with --suite "$suite" "$bare"'
fi

# --- the arithmetic: one status per test, not one per knob -----------------
# The stub answers `setup` and `test` the way meson does and records argv, so
# what was asked and what was concluded can both be checked.
mkdir -p "$tmp/bin"
cat >"$tmp/bin/meson" <<'EOF'
#!/bin/sh
cmd=$1
shift
if [ "$cmd" = setup ]; then
    if [ "${STUB_SETUP:-ok}" != ok ]; then
        echo "ERROR: configure failed" >&2
        exit 1
    fi
    exit 0
fi
printf '%s\n' "$*" >>"$STUB_ARGV"
[ "${STUB_SILENT:-0}" = 1 ] && exit 1
name=""
for a in "$@"; do name=$a; done
printf ' 1/1 unit - helmsman:%s FAIL 0.01s\n' "${name:-all}"
case " ${STUB_FAIL:-} " in
*" $name "*) exit 1 ;;
esac
exit 0
EOF
chmod +x "$tmp/bin/meson"
PATH="$tmp/bin:$PATH"
export PATH

# A knob is green only when every name passed under it. The last name in this
# list passes and the first does not: that is the shape that used to read
# GREEN, because `$?` was the last iteration's status.
knob_case() {
    want=$1 setup=$2 silent=$3 failset=$4 want_runs=$5
    : >"$tmp/argv"
    mkdir -p "$tmp/evidence" "$tmp/bdir"
    printf ' 50/116 unit - helmsman:file                 FAIL      0.16s\n' \
        >"$tmp/tlog"
    printf '  1/116 unit - helmsman:loop-timer           FAIL      0.10s\n' \
        >>"$tmp/tlog"
    EXPECTED_ARCH=x86_64 CC_NAME=cc STATIC=false lto_args="-flto=2"
    bdir="$tmp/bdir" tlog="$tmp/tlog"
    summary_file="$tmp/evidence/summary.md"
    STUB_SETUP="$setup" STUB_SILENT="$silent" STUB_FAIL="$failset"
    STUB_ARGV="$tmp/argv"
    export EXPECTED_ARCH CC_NAME STATIC lto_args bdir tlog summary_file
    export STUB_SETUP STUB_SILENT STUB_FAIL STUB_ARGV
    : >"$summary_file"
    (cd "$tmp" && diagnose >/dev/null 2>&1) || true
    if ! grep -q "$want" "$summary_file"; then
        bad "knob case '$want' not reported; summary said:"
        sed 's/^/    /' "$summary_file" >&2
    fi
    if [ "$want" = "still red" ] && grep -q "GREEN" "$summary_file"; then
        bad "a knob that left a failure standing was reported GREEN"
    fi
    # It must have asked for the bare name, once per failed test and knob.
    runs=$(grep -c -- '--suite unit' "$tmp/argv" 2>/dev/null || true)
    [ "$runs" = "$want_runs" ] ||
        bad "expected $want_runs suite-scoped runs (2 tests x 3 knobs), got $runs"
    if grep -q 'unit - helmsman:file' "$tmp/argv" 2>/dev/null; then
        bad "a display name was handed to meson test"
    fi
}

knob_case "still red" ok 0 "file" 6
knob_case "still red" ok 0 "file loop-timer" 6
knob_case "GREEN" ok 0 "" 6
knob_case "DID NOT RUN" fail 0 "" 0
knob_case "DID NOT RUN" ok 1 "" 6

if [ "$fail" -ne 0 ]; then
    echo "diagnosis: FAILED" >&2
    exit 1
fi
echo "diagnosis: names, red result words, one status per test, DID NOT RUN"
