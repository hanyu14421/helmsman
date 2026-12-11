#!/bin/sh
# S5..S9 against a tree, without privileges: the root stages step aside (a tree
# is not a machine), and what is left is S5.5, S6 and S8 -- the parts whose
# decisions are about the file, not about mount(2).
#
# The progress file is planted with S0..S4 so the run gets past the mounts this
# machine cannot do. That is also the thing being tested: a stage already
# recorded is not repeated, so S5.5 is reached in the order the table says.
set -eu

bin=$1
wrk=$(mktemp -d)
wrk2=$wrk-strict
trap 'rm -rf "$wrk" "$wrk2"' EXIT

fail() {
    echo "FAIL: $*" >&2
    if [ -f "$wrk/log" ]; then
        echo "--- log ---" >&2
        cat "$wrk/log" >&2
    fi
    exit 1
}

seed() {
    mkdir -p "$1/run/helmsman"
    printf 'S0\nS1\nS2\nS3\nS3b\nS3c\nS4\n' >"$1/run/helmsman/boot-stage"
}

# The mounts cannot succeed here, so they all carry nofail: the point is that
# boot carries on, the plan is followed in order, and noauto / _netdev stay
# untouched.
mkdir -p "$wrk/etc"
seed "$wrk"
cat >"$wrk/etc/fstab" <<'EOF'
# a comment, then something too short
tmpfs /tmp

/dev/nonexistent /mnt/a ext4 nofail 0 0
/dev/nonexistent /mnt/a/b ext4 nofail,rw 0 0
/dev/nonexistent /mnt/late ext4 noauto,nofail 0 0
srv:/export /mnt/nfs nfs4 nofail 0 0
EOF

"$bin" --allow-non-pid1 --early-boot --root="$wrk" --once >"$wrk/log" 2>&1 ||
    fail "the manager exited non-zero"

grep -q "boot S5.5 fstab: .*line(s) ignored" "$wrk/log" ||
    fail "the short line in fstab was not reported"

# The plan is ordered by mount point depth: /mnt/a before /mnt/a/b.
a=$(grep -n "/mnt/a\b" "$wrk/log" | head -1 | cut -d: -f1)
b=$(grep -n "/mnt/a/b" "$wrk/log" | head -1 | cut -d: -f1)
[ -n "$a" ] && [ -n "$b" ] && [ "$a" -lt "$b" ] ||
    fail "/mnt/a/b was not planned after /mnt/a"

# noauto means "not at boot", including not creating the directory.
if [ -e "$wrk/mnt/late" ]; then
    fail "a noauto mount point was created"
fi
# It is named in the log ("noauto, not mounted") and nowhere else.
if grep "/mnt/late" "$wrk/log" | grep -qv "noauto"; then
    fail "a noauto entry was planned"
fi

# A network filesystem waits for the network, which early boot does not have.
grep -q "/mnt/nfs needs the network" "$wrk/log" ||
    fail "the network mount was not deferred"

# The mount either went through or failed with nofail; both are fine here.
if grep -q "/mnt/a failed" "$wrk/log"; then
    grep -q "/mnt/a failed (.*), nofail" "$wrk/log" ||
        fail "a nofail failure was not marked as such"
fi

# S6 and S8 come after, and S6 leaves a 32-character id behind.
grep -q "boot S6 machine-id: " "$wrk/log" || fail "S6 did not run"
id=$(cat "$wrk/run/machine-id" 2>/dev/null || echo "")
[ ${#id} -eq 32 ] || fail "run/machine-id is not 32 characters"
case $id in
    *[!0-9a-f]*) fail "run/machine-id is not lowercase hex" ;;
esac
grep -q "boot S8: no /etc/hostname" "$wrk/log" ||
    fail "S8 did not step aside without /etc/hostname"

# A mount that matters is the stage's failure, and the boot stops there.
mkdir -p "$wrk2/etc"
seed "$wrk2"
printf '/dev/nonexistent /srv ext4 rw 0 0\n' >"$wrk2/etc/fstab"
"$bin" --allow-non-pid1 --early-boot --root="$wrk2" --once >"$wrk2/log" 2>&1 ||
    fail "the manager exited non-zero"
grep -q "boot failed at S5.5" "$wrk2/log" ||
    fail "a failed mount without nofail did not fail the boot"
grep -q "^S5.5:" "$wrk2/run/helmsman/boot-failure.log" ||
    fail "boot-failure.log does not name S5.5"
if grep -qx "S5.5" "$wrk2/run/helmsman/boot-stage"; then
    fail "a failed S5.5 was recorded as done"
fi
if [ -e "$wrk2/run/machine-id" ]; then
    fail "S6 ran after a failed S5.5"
fi
