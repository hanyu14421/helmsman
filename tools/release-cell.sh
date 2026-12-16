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
    lto="-flto-partition=one"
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
meson setup "$bdir" --buildtype=release -Doptimization=3 \
    -Db_lto=true -Dwerror=true -Dtests=true \
    -Dstatic_link="$STATIC" \
    -Dc_args="$lto" -Dc_link_args="$lto"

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
if ! meson test -C "$bdir" --print-errorlogs --num-processes 2 >"$tlog" 2>&1; then
    cat "$tlog"
    exit 1
fi
tail -n 12 "$tlog"
echo "::endgroup::"
