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
    # GCC has no -flto=full, and the two things that stand in for it are not
    # the same. `-flto-partition=one` (the whole program in one WPA partition)
    # was this cell's first spelling, and it miscompiled the unit-file test
    # into a SIGILL on alpine's GCC 15.2 over musl -- at -O2 and -O3, static
    # and dynamic -- while the same test stayed green on every glibc
    # distribution under the very same flag. `-flto` alone leaves the LTRANS
    # partition count to a jobserver that meson does not provide, so
    # lto-wrapper answers "using serial compilation of N LTRANS jobs" and the
    # warning gate fails the cell for a build-parallelism remark.
    #
    # `-flto=2` is the honest middle: one WPA pass over the whole program (the
    # promise "full" makes), two LTRANS jobs in parallel to match -j2, no
    # warning, and none of the miscompile. A release gate exists to measure the
    # release; a flag that changes what the program does is measuring the
    # compiler's bug list instead.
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

# What a red cell owes the reader: which knob it turned. `exit status 1` on a
# cell that is -O3 *and* LTO *and* static (on musl) leaves four suspects, and
# three of them would be fixed by changing nothing in the program. So a failing
# cell re-runs just its failed tests with one knob moved at a time, and reports
# which move makes it green.
diagnose() {
    # The full meson name, suite prefix included: `meson test file` matches
    # nothing, `meson test "unit - helmsman:file"` matches one test. One name
    # per line in a file, not a space-separated list -- the first version of
    # this function built a string, word-split it, and handed meson three
    # arguments that matched nothing ("*:unit test name does not match any
    # test"), which made every knob look red.
    names="evidence/failed-tests-$EXPECTED_ARCH-$CC_NAME.txt"
    grep " FAIL " "$tlog" |
        sed -E 's/^ *[0-9]+\/[0-9]+ +//; s/ +FAIL .*$//' |
        grep -v '^$' | sort -u >"$names" || true
    if [ ! -s "$names" ]; then
        note "nothing to narrow: no test was named in the log"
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
        case "$name" in
        "unit - helmsman:"*) ;;
        *) continue ;;
        esac
        bin="$bdir/tests/unit/test-${name#unit - helmsman:}"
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
                    meson test -C "$d" --print-errorlogs --num-processes 2 "$name"
                done <"$names"
        } >"$dlog" 2>&1
        rc=$?
        if [ "$rc" -eq 0 ]; then
            note "$tag -> GREEN (this is the knob that matters)"
        else
            note "$tag -> still red (rc=$rc)"
            grep -E "FAIL|killed by signal|^ERROR" "$dlog" | head -8 || true
        fi
        rm -rf "$d"
    done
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
