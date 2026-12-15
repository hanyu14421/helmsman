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

# KillMode= wider than `process` is a claim about the machine, not about the
# file: without a delegated cgroup the stop only reaches the process group, and
# a service that calls setsid() leaves it. helmsman-check says so where a person
# is looking, and still exits 0 -- the unit runs, it just does not get what it
# asked for.
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
cat >"$tmp/wide.service" <<UNIT
[Service]
Type=simple
KillMode=control-group
ExecStart=/bin/true
UNIT
cat >"$tmp/narrow.service" <<UNIT
[Service]
Type=simple
ExecStart=/bin/true
UNIT

# A root whose parent does not exist is a machine that has no cgroup to give:
# the check cannot tell EROFS from ENOENT, but it can tell "a directory I would
# be able to make this in" from "not even that".
out=$(HELMSMAN_CGROUP_ROOT="$tmp/no-such-dir/no-such-cg" "$check" "$tmp/wide.service" 2>&1) ||
    fail "a unit asking for more than the machine can give must still load"
case "$out" in
    *"warning: KillMode=control-group"*"no cgroup"*) ;;
    *) echo "$out" >&2; fail "the cgroup warning is missing or unshaped" ;;
esac
case "$out" in
    *:0:*) echo "$out" >&2; fail "a file-level warning claimed a line number" ;;
esac

# With a scope to be had, the same file is silent: the warning is about the
# machine and must disappear when the machine changes. "To be had" includes a
# slice that is not there yet -- this manager makes it, so a root whose parent
# is writable is a machine that will have one.
mkdir -p "$tmp/cg"
HELMSMAN_CGROUP_ROOT="$tmp/cg" "$check" "$tmp/wide.service" >"$tmp/out" 2>&1 ||
    fail "the same unit failed once a cgroup existed"
grep -q "warning" "$tmp/out" && {
    cat "$tmp/out" >&2
    fail "a warning survived the machine gaining a cgroup"
}

# And the default mode never asks, whatever the machine can do.
HELMSMAN_CGROUP_ROOT="$tmp/no-such-dir/no-such-cg" "$check" "$tmp/narrow.service" >"$tmp/out" 2>&1 ||
    fail "a plain unit failed on a machine without cgroups"
grep -q "warning" "$tmp/out" && {
    cat "$tmp/out" >&2
    fail "KillMode=process was warned about cgroups it never asks for"
}

"$check" /nonexistent.service >/dev/null 2>&1 && fail "a missing file must fail"
echo "check: ok"
