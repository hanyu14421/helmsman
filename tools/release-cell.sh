#!/bin/sh
# One cell of the release matrix, run inside the target distribution.
#
# This is a file rather than a single-quoted argument to `docker exec`, and the
# reason is worth keeping: these comments are full of apostrophes, and an
# apostrophe inside a single-quoted shell argument closes that string without a
# word of complaint from anyone. The first run of release-matrix died exactly
# there -- `meson setup` had already succeeded inside the container, and then
# the runner executed the remainder of the script as its own, expanding
# `$EXPECTED_ARCH` under `set -u`: "EXPECTED_ARCH: unbound variable", in a job
# whose build had just finished configuring. A file has no quoting edge.
#
# The caller supplies the cell: DISTRO, EXPECTED_ARCH, CC_NAME, STATIC.
set -eu

: "${EXPECTED_ARCH:?the cell must say which architecture it claims}"
: "${CC_NAME:?the cell must say which compiler it uses}"

actual="$(uname -m)"
test "$actual" = "$EXPECTED_ARCH" || {
    echo "this container is $actual, the cell claims $EXPECTED_ARCH" >&2
    exit 1
}

case "$CC_NAME" in
gcc)
    export CC=gcc
    unset AR RANLIB
    # GCC has no -flto=full, and what it has is not the same thing. `-flto`
    # alone leaves the LTRANS job count to a jobserver that meson and ninja do
    # not hand out, so lto-wrapper answers "using serial compilation of N
    # LTRANS jobs" and the warning gate fails the cell over a build-parallelism
    # remark. `-flto=2` says it explicitly: one WPA pass over the whole program
    # (the promise "full" makes), two LTRANS jobs in parallel to match -j2, no
    # warning.
    #
    # This cell spent one afternoon blaming `-flto-partition=one` for a SIGILL
    # in unit-file on alpine's GCC 15.2 over musl, because that was the flag
    # that had changed. It was the fixture: test_write_short asked hs_write_all
    # for 256 KiB out of a 64 KiB array, and glibc shrugged only because the
    # write went short before a pointer ever reached the end of it. Fixing the
    # test turned this cell green with this very flag still in place: one file
    # changed, red to green, no second variable.
    #
    # What that afternoon did not establish is the part it looked like it had:
    # "at -O2 too, with LTO off, linked dynamically" is a sentence about the
    # knobs, and the knobs never ran a test. Those settings were never measured
    # and must not be quoted. A release gate measures the release; when it goes
    # red, the flag you just added is the least likely suspect and the most
    # tempting one.
    lto="-flto=2"
    ;;
clang)
    export CC=clang
    if command -v llvm-ar >/dev/null 2>&1; then
        export AR=llvm-ar RANLIB=llvm-ranlib
    fi
    # Bitcode in the objects, so the linker has to be lld.
    export LDFLAGS=-fuse-ld=lld
    lto="-flto=full"
    ;;
*)
    echo "unsupported compiler: $CC_NAME" >&2
    exit 2
    ;;
esac

# The workflow creates this before any cell runs; do it again here so the cell
# can be reproduced by hand (which is how the recipe was debugged).
mkdir -p evidence

# The job page shows a log one virtualized window at a time, which makes a
# diagnosis buried near the end almost unreachable. Everything that a reader
# needs in order to start work goes into a summary file as well, and the
# workflow copies it to the run page.
summary_file="evidence/summary-$EXPECTED_ARCH-$CC_NAME.md"
note() {
    echo "$*" | tee -a "$summary_file"
}
: >"$summary_file"

bdir="bdir/release-$EXPECTED_ARCH-$CC_NAME"
echo "::group::$DISTRO / $EXPECTED_ARCH / $CC_NAME / -O3 / $lto"
lto_args=""
if [ -n "$lto" ]; then
    lto_args="-Dc_args=$lto -Dc_link_args=$lto"
fi

# b_lto is off on purpose, and the flag is ours. With b_lto=true meson appends
# its own -flto=auto to the link line after our arguments, and on GCC 13 an
# automatic partition count without a jobserver is eleven lines of
# "lto-wrapper: warning: using serial compilation of N LTRANS jobs" -- a red
# cell that says nothing about the program.
meson setup "$bdir" --buildtype=release -Doptimization=3 \
    -Db_lto=false -Dwerror=true -Dtests=true \
    -Dstatic_link="$STATIC" $lto_args

# The matrix is about LTO, so prove the flag reached the build: a cell that
# quietly lost -flto would report success about -O3 alone.
grep -q -- "-O3" "$bdir/build.ninja" || {
    echo "-O3 did not reach the build" >&2
    exit 1
}
grep -q -- "-flto" "$bdir/build.ninja" || {
    echo "LTO did not reach the build" >&2
    exit 1
}

# Two logs on purpose: the output of the compiler is what "no warnings" is
# about, while a test log legitimately contains the manager saying
# "warning: KillMode=control-group". Keeping them apart is the difference
# between a gate and a grep that always fires.
clog="evidence/compile-$EXPECTED_ARCH-$CC_NAME.log"
tlog="evidence/test-$EXPECTED_ARCH-$CC_NAME.log"

if ! meson compile -C "$bdir" -j2 >"$clog" 2>&1; then
    cat "$clog"
    exit 1
fi
cat "$clog"

# A debugger is the only thing that can say where a SIGILL is, so a failing
# cell installs one and takes a backtrace of the unit test that died. This is
# the part that turns "killed by signal 4" into a line of source.
install_debugger() {
    command -v gdb >/dev/null 2>&1 && return 0
    case "${DISTRO:-}" in
    alpine | chimera) apk add --no-cache gdb >/dev/null 2>&1 || true ;;
    ubuntu) DEBIAN_FRONTEND=noninteractive apt-get install -y -qq gdb >/dev/null 2>&1 || true ;;
    arch) pacman -S --noconfirm --needed gdb >/dev/null 2>&1 || true ;;
    esac
    command -v gdb >/dev/null 2>&1
}

# A name in a meson test log is a display name, and it has two spellings in the
# wild: `unit - helmsman:file` from meson 1.4 and later, and
# `helmsman:unit / file` from before that. Both carry the same two facts -- the
# suite and the test -- and neither can be handed back to `meson test` as a
# selector (neither `unit - helmsman:file` nor `unit:file` resolves). What does
# resolve is `--suite <suite> <test>`. That mistake cost an afternoon: three
# knobs ran zero tests, called it "still red", and the summary read as if four
# settings had been measured. So the two halves are read here, out of either
# spelling, and every knob afterwards has to prove it ran something.
split_name() {
    case "$1" in
    *" / "*) bare=${1##* / }; suite=${1#*:}; suite=${suite%% / *} ;;
    *" - "*) suite=${1%% - *}; bare=${1#*:} ;;
    *) suite=""; bare=$1 ;;
    esac
}

# Which tests the log names as having gone wrong. `FAIL` is not the only word a
# red cell can carry: a test that hangs reports TIMEOUT, one that could not be
# started at all reports ERROR, and a Ctrl-C reports INTERRUPT. Only FAIL used
# to be read, so a cell that died of a timeout reached the knobs with an empty
# list and said "nothing to narrow" -- which reads like a finding and is the
# absence of one.
failed_names() {
    grep -E " (FAIL|TIMEOUT|ERROR|INTERRUPT) " "$1" |
        sed -E 's/^ *[0-9]+\/[0-9]+ +//' |
        sed -E 's/ +(FAIL|TIMEOUT|ERROR|INTERRUPT) .*$//' |
        grep -v '^$' | sort -u || true
}

# What a red cell owes the reader: which knob it turned. `exit status 1` on a
# cell that is -O3 *and* LTO *and* static (on musl) leaves four suspects, and
# three of them would be fixed by changing nothing in the program. So a failing
# cell re-runs just its failed tests with one knob moved at a time, and reports
# which move makes it green.
diagnose() {
    names="evidence/failed-tests-$EXPECTED_ARCH-$CC_NAME.txt"
    failed_names "$tlog" >"$names"
    if [ ! -s "$names" ]; then
        note "nothing to narrow: the log names no test result at all"
        return 0
    fi
    {
        echo "failed tests:"
        sed 's/^/  - /' "$names"
        echo
        echo "'$(uname -m)', $("$CC_NAME" --version | head -1)"
    } >>"$summary_file"
    cat "$summary_file"
    "$CC_NAME" -dM -E -x c /dev/null 2>/dev/null | grep -i "fortify" ||
        echo "diagnosis: no _FORTIFY_SOURCE in the default preprocessor macros"
    "$CC_NAME" -Q --help=target 2>/dev/null | grep -E "march=|mtune=" ||
        echo "diagnosis: -Q --help=target said nothing about -march"

    install_debugger || true
    while IFS= read -r name; do
        split_name "$name"
        # Only the unit suite has one binary per test; an integration test is a
        # shell script that needs a manager, not a backtrace.
        [ "$suite" = unit ] || continue
        bin="$bdir/tests/unit/test-$bare"
        [ -x "$bin" ] || continue
        echo "::group::backtrace of ${bin##*/}"
        {
            echo
            echo "backtrace of ${bin##*/}:"
            echo '```'
        } >>"$summary_file"
        if command -v gdb >/dev/null 2>&1; then
            gdb -batch -q -ex run -ex "bt 25" "$bin" 2>&1 | tail -45 |
                tee -a "$summary_file" || true
        else
            echo "no gdb in this image; install one to see where it died" |
                tee -a "$summary_file"
        fi
        echo '```' >>"$summary_file"
        echo "::endgroup::"
    done <"$names"

    set +e
    broken=0
    for spec in "O2-lto:2:true:$STATIC" "O3-nolto:3:false:$STATIC" \
        "O3-lto-dynamic:3:true:false"; do
        tag=${spec%%:*}
        rest=${spec#*:}
        opt=${rest%%:*}
        rest=${rest#*:}
        lt=${rest%%:*}
        st=${rest#*:}
        d="bdir/diag-$tag"
        dlog="evidence/diag-$tag.log"
        knob_rc=0
        fallback=0
        # The knob under test has to be the only thing that moved: asking for
        # no LTO while still passing -flto in c_args would measure nothing.
        extra=""
        if [ "$lt" = true ]; then
            extra="$lto_args"
        fi
        {
            echo "=== $tag: -O$opt, LTO=$lt, static=$st ==="
            meson setup "$d" --buildtype=release -Doptimization="$opt" \
                -Db_lto=false -Dwerror=true -Dtests=true \
                -Dstatic_link="$st" $extra &&
                while IFS= read -r name; do
                    split_name "$name"
                    if [ -n "$suite" ]; then
                        meson test -C "$d" --print-errorlogs --num-processes 2 \
                            --suite "$suite" "$bare" || knob_rc=1
                    else
                        # Unrecognised spelling: ask for everything rather than
                        # for nothing. A run that selected no test at all is
                        # precisely the failure this function must not be able
                        # to produce. Say so, because the whole suite is not a
                        # measurement of the test the log named.
                        fallback=1
                        meson test -C "$d" --print-errorlogs --num-processes 2 ||
                            knob_rc=1
                    fi
                done <"$names"
        } >"$dlog" 2>&1
        # One status per name, not one per knob: `$?` here would be the status
        # of the last `meson test` in the loop, so a knob that fixed two of
        # three failures and left the third standing would have been reported
        # GREEN -- a wrong answer in the one direction a diagnosis must never
        # be wrong.
        rc=$knob_rc
        # Did the suite report anything at all? A selected test prints
        # `<n>/<m> <name> <RESULT>`; no line of that shape means no test ran,
        # and then neither a green nor a red exit code means anything.
        ran=0
        grep -qE "^ *[0-9]+/[0-9]+ " "$dlog" && ran=1
        if [ "$rc" -eq 0 ] && [ "$ran" -eq 1 ]; then
            note "$tag -> GREEN (the run passed with this knob alone changed)"
        elif [ "$ran" -eq 0 ]; then
            note "$tag -> DID NOT RUN (no test reported a result: configure or"
            note "  build failed first, which is a different finding)"
            grep -E "^ERROR|error:|fatal" "$dlog" | head -5 || true
            broken=1
        else
            note "$tag -> still red (rc=$rc)"
            grep -E "FAIL|killed by signal|^ERROR" "$dlog" | head -8 || true
        fi
        if [ "$fallback" -eq 1 ]; then
            note "  FULL SUITE FALLBACK: the log named a test this script"
            note "  cannot split, so this knob ran everything, not that test"
        fi
        rm -rf "$d"
    done
    if [ "$broken" -eq 1 ]; then
        note ""
        note "diagnosis incomplete: at least one knob never ran a test."
    fi
    set -e
}

if ! meson test -C "$bdir" --print-errorlogs --num-processes 2 >"$tlog" 2>&1; then
    cat "$tlog"
    diagnose
    exit 1
fi
tail -n 12 "$tlog"
echo "::endgroup::"

# The workflow greps for warnings and fails the cell on any; the summary says
# which lines they were, so a red cell does not need its artifact downloaded to
# be understood.
if grep -q "warning:" "$clog" 2>/dev/null; then
    {
        echo
        echo "compiler warnings:"
        echo '```'
        grep "warning:" "$clog" | head -10
        echo '```'
    } >>"$summary_file"
fi
