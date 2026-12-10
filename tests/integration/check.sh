#!/bin/sh
# The checker must agree with the loader PID 1 uses, and must name the line.
set -eu

check="$1"
fixtures="$2"

fail() {
    echo "FAIL: $*" >&2
    exit 1
}

"$check" "$fixtures/good.service" >/dev/null || fail "good.service was rejected"

# Unknown key: rejected, and the suggestion is the key we meant.
out="$("$check" "$fixtures/bad-key.service" 2>&1)" && fail "bad-key.service was accepted"
case "$out" in
    *"error: unknown key"*ExecStart*) ;;
    *) echo "$out" >&2; fail "unknown key diagnostic is wrong" ;;
esac

# Syntax error: the line number has to point at line 3.
out="$("$check" "$fixtures/bad-syntax.service" 2>&1)" && fail "bad-syntax.service was accepted"
case "$out" in
    bad-syntax.service:3:*) ;;
    *) echo "$out" >&2; fail "syntax error did not point at line 3" ;;
esac

out="$("$check" "$fixtures/missing-exec.service" 2>&1)" && fail "a service without ExecStart was accepted"
case "$out" in
    *ExecStart*required*) ;;
    *) echo "$out" >&2; fail "missing ExecStart diagnostic is wrong" ;;
esac

# The field list is the single source of truth and must be printable.
"$check" --fields | grep -q "ExecStart" || fail "--fields does not list ExecStart"

"$check" /nonexistent.service >/dev/null 2>&1 && fail "a missing file must fail"
echo "check: ok"
