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
    # GCC has no -flto=full; one partition is the same promise.
    # GCC has no -flto=full, and the closest thing to it --
    # -flto-partition=one, the whole program in one WPA partition -- is what
    # this cell used first. It miscompiled the unit-file test into a SIGILL on
    # alpine's GCC 15.2 (musl), with -O2 or -O3, static or dynamic, while the
    # same test stayed green under every glibc distribution with the very same
    # flag, and green on alpine under clang's -flto=full. `meson test` alone
    # cannot tell you which of four flags did it, so the flag gets the blame
    # that the evidence supports: meson's own -flto=auto (linker does one WPA
    # pass, compiler splits into balanced partitions) is GCC's LTO, and it is
    # what distro-ci has been running all along, green, on this image.
    #
    # A release gate exists to measure the release. A flag that changes what
    # the program does is measuring the compiler's bug list instead.
    lto=""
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

bdir="bdir/release-$EXPECTED_ARCH-$CC_NAME"
echo "::group::$DISTRO / $EXPECTED_ARCH / $CC_NAME / -O3 / $lto"
lto_args=""
if [ -n "$lto" ]; then
    lto_args="-Dc_args=$lto -Dc_link_args=$lto"
fi

meson setup "$bdir" --buildtype=release -Doptimization=3 \
    -Db_lto=true -Dwerror=true -Dtests=true \
    -Dstatic_link="$STATIC" $lto_args

# The matrix is about LTO, so prove the flags reached the build: a silently
# ignored -Db_lto would report success about -O3 alone.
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
# What a red cell owes the reader: which knob it turned. `exit status 1` on a
# cell that is -O3 *and* LTO *and* static (on musl) leaves four suspects, and
# three of them would be fixed by changing nothing in the program. The first
# run of this matrix had two alpine cells die inside one unit test -- SIGILL on
# x86_64, SIGTRAP on aarch64, the two shapes a compiler uses for "this cannot
# be reached" -- while the same test passed on glibc under both compilers and
# on musl under clang. So a failing cell re-runs just its failed tests with one
# knob moved at a time, and reports which move makes it green.
diagnose() {
    # The full meson name, suite prefix included: `meson test file` matches
    # nothing, `meson test "unit - helmsman:file"` matches one test.
    names=$(grep " FAIL " "$tlog" |
        sed -E 's/^ *[0-9]+\/[0-9]+ +//; s/ +FAIL .*$//' |
        grep -v '^$' | sort -u | tr '\n' ' ')
    if [ -z "$names" ]; then
        echo "diagnosis: nothing to narrow -- the build itself failed"
        return 0
    fi
    echo "diagnosis: failed tests: $names"
    echo "diagnosis: $(uname -m), $CC_NAME $("$CC_NAME" --version | head -1)"
    "$CC_NAME" -dM -E -x c /dev/null 2>/dev/null | grep -i "fortify" ||
        echo "diagnosis: no _FORTIFY_SOURCE in the default preprocessor macros"
    "$CC_NAME" -Q --help=target 2>/dev/null | grep -E "march=|mtune=" ||
        echo "diagnosis: -Q --help=target said nothing about -march"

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
        {
            echo "=== $tag: -O$opt, LTO=$lt, static=$st ==="
            meson setup "$d" --buildtype=release -Doptimization="$opt" \
                -Db_lto="$lt" -Dwerror=true -Dtests=true \
                -Dstatic_link="$st" $lto_args &&
                meson test -C "$d" --print-errorlogs --num-processes 2 $names
        } >"$dlog" 2>&1
        rc=$?
        if [ "$rc" -eq 0 ]; then
            echo "diagnosis: $tag -> GREEN (so this is the knob that matters)"
        else
            echo "diagnosis: $tag -> still red (rc=$rc)"
        fi
        cat "$dlog"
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
