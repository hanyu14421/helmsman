#!/bin/sh
# Dependencies between real units, driven through the development entry point:
# a requirement comes up first, a failed one blocks the dependent instead of
# being skipped quietly, and a name that does not exist is reported by name.
set -eu

bin=$1
wrk=$(mktemp -d)
trap 'rm -rf "$wrk"' EXIT

fail() {
    echo "FAIL: $*" >&2
    exit 1
}

# --- a requirement is started first ----------------------------------------
cat > "$wrk/base.service" <<UNIT
[Unit]
Description=base
[Service]
Type=internal
UNIT
cat > "$wrk/app.service" <<UNIT
[Unit]
Requires=base
[Service]
Type=oneshot
ExecStart=/bin/true
UNIT
log=$wrk/order.log
"$bin" --allow-non-pid1 --once --unit="$wrk/app.service" --unit="$wrk/base.service" \
    >"$log" 2>&1 || fail "the dependency chain did not finish cleanly"
grep -q "service base.service: started" "$log" || fail "the requirement never started"
# The dependent is a oneshot: it reports "stopped (normal)" when it is done,
# which for a oneshot is success.
grep -q "service app.service: stopped (normal)" "$log" || fail "the dependent never ran"
base_line=$(grep -n "service base.service: started" "$log" | cut -d: -f1)
app_line=$(grep -n "service app.service: starting" "$log" | cut -d: -f1 || true)
[ -n "$app_line" ] || fail "the dependent was never started"
app_line=$(grep -n "service app.service: starting" "$log" | cut -d: -f1)
[ "$base_line" -lt "$app_line" ] || fail "the dependent started before its requirement"

# --- a failed requirement blocks the dependent ------------------------------
cat > "$wrk/bad.service" <<UNIT
[Service]
Type=oneshot
ExecStart=/bin/false
UNIT
cat > "$wrk/dependent.service" <<UNIT
[Unit]
Requires=bad
[Service]
Type=internal
UNIT
log=$wrk/blocked.log
if "$bin" --allow-non-pid1 --once --unit="$wrk/dependent.service" \
    --unit="$wrk/bad.service" >"$log" 2>&1; then
    fail "a dependent of a failed requirement reported success"
fi
grep -q "dependency-failed" "$log" || fail "the failure was not attributed to the dependency"
grep -q "service dependent.service: starting" "$log" && \
    fail "the dependent started although its requirement failed"

# --- a requirement that does not exist is named -----------------------------
cat > "$wrk/orphan.service" <<UNIT
[Unit]
Requires=ghost
[Service]
Type=internal
UNIT
log=$wrk/orphan.log
if "$bin" --allow-non-pid1 --once --unit="$wrk/orphan.service" >"$log" 2>&1; then
    fail "a unit requiring a missing service reported success"
fi
grep -q "requires ghost, which is not defined" "$log" || fail "the missing name was not reported"

# --- names are accepted with or without the .service suffix -----------------
cat > "$wrk/suffix.service" <<UNIT
[Unit]
Requires=base.service
[Service]
Type=internal
UNIT
log=$wrk/suffix.log
"$bin" --allow-non-pid1 --once --unit="$wrk/suffix.service" --unit="$wrk/base.service" \
    >"$log" 2>&1 || fail "a fully qualified dependency name was not resolved"
grep -q "service base.service: started" "$log" || fail "the qualified name did not start the base"

echo "boot: all cases passed"
