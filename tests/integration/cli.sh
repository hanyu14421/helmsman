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

rm -f "$out"
echo "cli: ok"
