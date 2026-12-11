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

# The suffix decides the rules. A .timer used to be checked as if it were a
# service, which reported "ExecStart is required" about a file that may not
# have one, and never looked at its triggers.
"$check" "$fixtures/good.timer" >/dev/null || fail "good.timer was rejected"

# The [Timer] section in a .service file is not a syntax error -- the keys
# exist -- it is a mistake about which kind of unit this is.
out="$("$check" "$fixtures/timer-in-service.service" 2>&1)" && fail "a timer section inside a .service was accepted"
case "$out" in
    *"belong in a .timer"*) ;;
    *) echo "$out" >&2; fail "trigger-in-service diagnostic is wrong" ;;
esac

# The field list is the single source of truth and must be printable.
"$check" --fields | grep -q "ExecStart" || fail "--fields does not list ExecStart"

"$check" /nonexistent.service >/dev/null 2>&1 && fail "a missing file must fail"
echo "check: ok"
