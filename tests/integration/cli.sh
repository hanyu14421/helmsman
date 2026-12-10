#!/bin/sh
# CLI contract: version, help, and the refusal to run outside PID 1.
set -eu

bin="$1"

fail() {
    echo "FAIL: $*" >&2
    exit 1
}

version="$("$bin" --version)"
case "$version" in
    helmsman\ *) ;;
    *) fail "--version printed '$version'" ;;
esac

help="$("$bin" --help)"
case "$help" in
    *"--allow-non-pid1"*) ;;
    *) fail "--help does not document --allow-non-pid1" ;;
esac

# Default mode must refuse to run outside PID 1 and say so on stderr.
out="$(mktemp)"
if "$bin" >"$out" 2>&1; then
    fail "running outside PID 1 without --allow-non-pid1 must fail"
fi
if ! grep -q "refusing to run as pid" "$out"; then
    echo "--- output ---" >&2
    cat "$out" >&2
    fail "refusal message missing"
fi

if "$bin" --log-level=nonsense >"$out" 2>&1; then
    fail "an unknown log level must be rejected"
fi

# An unknown option is a usage error (2), not "start anyway".
if "$bin" --frobnicate >"$out" 2>&1; then
    fail "an unknown option must be rejected"
fi
if ! grep -q "unknown option" "$out"; then
    fail "the unknown-option refusal did not name it"
fi

# The --unit / --unit-dir lists are bounded; overflowing one is a usage error,
# never a silent truncation of what the operator asked for.
set --
i=0
while [ "$i" -lt 33 ]; do
    set -- "$@" --unit=/dev/null
    i=$((i + 1))
done
if "$bin" "$@" >"$out" 2>&1; then
    fail "33 --unit options must be rejected"
fi

set --
i=0
while [ "$i" -lt 5 ]; do
    set -- "$@" --unit-dir=/nonexistent
    i=$((i + 1))
done
if "$bin" "$@" >"$out" 2>&1; then
    fail "5 --unit-dir options must be rejected"
fi

rm -f "$out"
echo "cli: ok"
