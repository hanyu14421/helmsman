#!/bin/sh
# uml-boot.sh -- boot helmsman as a real PID 1 on a real kernel, without root.
#
# Why UML and not qemu: user-mode Linux is an ordinary process, so it boots a
# kernel and mounts filesystems without KVM, /dev/kvm, or CAP_SYS_ADMIN. That
# makes the parts of the boot that only a kernel can exercise -- mount(2) on a
# real ext4 root, the read-only remount and back, devpts, cgroup2, sethostname
# -- testable on a plain unprivileged machine and in CI.
#
# What it does: builds the static binary, builds a 64 MB ext4 image with
# debugfs (mke2fs -d needs xattr support the host may not have), drops in an
# /init wrapper that runs `helmsman --early-boot --once`, boots it, and checks
# the stage log.
#
# Needs: cc, /usr/sbin/mke2fs, /usr/sbin/debugfs, a linux.uml binary.
# Get the kernel once (Debian, 6.1 builds against old glibc):
#   curl -O https://deb.debian.org/debian/pool/main/u/user-mode-linux/\
#user-mode-linux_6.1um4+b13_amd64.deb && dpkg-deb -x ... && \
#   UML_KERNEL=/tmp/uml/usr/bin/linux.uml tools/uml-boot.sh
#
# Runs in $UML_WORK (default .uml-boot), which is not committed.

set -eu

here=$(cd "$(dirname "$0")/.." && pwd)
work=${UML_WORK:-$here/.uml-boot}
kernel=${UML_KERNEL:-}
image=$work/root.img
log=$work/boot.log

if [ -z "$kernel" ]; then
    echo "uml-boot: set UML_KERNEL to a linux.uml binary (see the header)" >&2
    exit 77
fi
for tool in mke2fs debugfs; do
    if ! command -v "/usr/sbin/$tool" >/dev/null 2>&1; then
        echo "uml-boot: /usr/sbin/$tool is missing" >&2
        exit 77
    fi
done

fail() {
    echo "uml-boot: $*" >&2
    if [ -f "$log" ]; then
        tail -40 "$log" >&2
    fi
    exit 1
}

mkdir -p "$work/root"

# 1. The binary under test: static, because the guest has no libc.
meson setup "$here/build-static" "$here" \
    -Dstatic_link=true -Dtests=false -Dcapabilities=disabled >"$work/meson.log" 2>&1 ||
    meson setup --reconfigure "$here/build-static" "$here" \
        -Dstatic_link=true -Dtests=false -Dcapabilities=disabled >>"$work/meson.log" 2>&1 ||
    fail "meson setup failed (see $work/meson.log)"
ninja -C "$here/build-static" >>"$work/meson.log" 2>&1 || fail "ninja failed"

# 2. Helpers that live in the guest: an /init wrapper (the kernel appends
#    console=... to init's argv, and helmsman refuses unknown options) and a
#    stand-in for fsck.ext4 (the guest has no libc, and real e2fsprogs is
#    dynamic; the shim exits with the code in /etc/fsck-exit).
cat >"$work/init.c" <<'EOF'
#include <unistd.h>
int main(void)
{
    char *argv[] = { "helmsman", "--early-boot", "--log-level=debug",
                     "--once", 0 };
    execv("/bin/helmsman", argv);
    return 127;
}
EOF
cat >"$work/fsck.c" <<'EOF'
#include <stdio.h>
int main(int argc, char **argv)
{
    FILE *f;
    int code = 0, i;
    printf("fsck-shim:");
    for (i = 1; i < argc; i++)
        printf(" %s", argv[i]);
    printf("\n");
    f = fopen("/etc/fsck-exit", "r");
    if (f) {
        if (fscanf(f, "%d", &code) != 1)
            code = 0;
        fclose(f);
    }
    printf("fsck-shim: exit %d\n", code);
    return code;
}
EOF
cc -static -O2 -o "$work/init" "$work/init.c" || fail "cannot build /init"
cc -static -O2 -o "$work/fsck.ext4" "$work/fsck.c" || fail "cannot build fsck"

# 3. The image. /etc/fstab is the point of the exercise: a nested tmpfs pair
#    (order matters), a noauto entry (must not even get a directory), and a
#    nofail entry on a device that is not there (must warn and go on).
rm -f "$image"
/usr/sbin/mke2fs -q -t ext4 -b 1024 -I 128 "$image" 65536 ||
    fail "mke2fs failed"

cat >"$work/fstab" <<'EOF'
/dev/ubda	/	ext4	defaults	0 1
tmpfs	/mnt/data	tmpfs	defaults	0 0
tmpfs	/mnt/skip	tmpfs	noauto	0 0
/dev/nonexistent	/mnt/nofail	ext4	nofail	0 0
tmpfs	/mnt/data/sub	tmpfs	defaults	0 0
EOF
echo helmsman-uml >"$work/hostname"

dbg() { /usr/sbin/debugfs -w -R "$1" "$image" >/dev/null 2>&1 || true; }
for dir in bin sbin etc run proc sys dev dev/pts dev/shm mnt tmp var; do
    dbg "mkdir /$dir"
done
dbg "write $here/build-static/src/helmsman /bin/helmsman"
dbg "write $work/init /init"
dbg "write $work/fsck.ext4 /sbin/fsck.ext4"
dbg "write $work/fstab /etc/fstab"
dbg "write $work/hostname /etc/hostname"
dbg "sif /bin/helmsman mode 0100755"
dbg "sif /init mode 0100755"
dbg "sif /sbin/fsck.ext4 mode 0100755"

boot() {
    timeout 150 "$kernel" mem=256M ubd0="$image" root=/dev/ubda \
        rootfstype=ext4 rw init=/init con0=fd:0,fd:1 con1=none ssl=null \
        >"$log" 2>&1 || true
    if ! grep -q "Run /init as init process" "$log"; then
        fail "the kernel never ran /init"
    fi
    # UML's fd console goes through a pty, whose line discipline turns every
    # \n into \r\n; the logger itself writes plain newlines.
    tr -d '\r' <"$log" >"$log.clean" && mv "$log.clean" "$log"
}

# 4. A clean boot: every stage must run and report done, in order.
boot
for stage in "S0 console" "S1 proc" "S2 sys" "S3 dev" "S3b devpts" \
    "S3c shm" "S4 run" "S5 root-ro" "S5.1 fsck" "S5.2 root-rw" \
    "S5.3 cgroup" "S5.5 fstab" "S6 machine-id" "S8 hostname"; do
    grep -q "boot $stage: done" "$log" ||
        fail "$stage did not finish: $(grep "boot $stage" "$log" || echo absent)"
done
if grep -q "boot failed at" "$log"; then
    fail "a stage failed on a clean boot: $(grep "boot failed at" "$log")"
fi
grep -q "boot S5.1: /sbin/fsck.ext4 -a /dev/ubda" "$log" ||
    fail "fsck was not run on the root device"
grep -q "fsck-shim: -a /dev/ubda" "$log" ||
    fail "the fsck process did not get the root device"
# The nested tmpfs has to be mounted parent first; a noauto entry leaves no
# directory behind; the missing device only warns.
parent=$(grep -n "mounted tmpfs on /mnt/data$" "$log" | cut -d: -f1)
child=$(grep -n "mounted tmpfs on /mnt/data/sub" "$log" | cut -d: -f1)
[ -n "$parent" ] && [ -n "$child" ] || fail "the tmpfs entries were not mounted"
[ "$parent" -lt "$child" ] || fail "/mnt/data/sub was mounted before its parent"
grep -q "/mnt/skip noauto, not mounted" "$log" || fail "noauto was mounted"
grep -q "/mnt/nofail failed" "$log" || fail "nofail was not reported"

# 5. A root that fsck rejects must stop the boot where it is: no writable
#    remount, no machine-id, no hostname.
printf '4\n' >"$work/fsck-exit"
dbg "rm /etc/fsck-exit"
dbg "write $work/fsck-exit /etc/fsck-exit"
boot
grep -q "boot S5.1: /sbin/fsck.ext4 exited 4" "$log" ||
    fail "a failing fsck was not reported"
grep -q "boot failed at S5.1" "$log" || fail "a failing fsck did not stop the boot"
if grep -qE "boot S6 machine-id: done|S5.2 root-rw: done" "$log"; then
    fail "the boot went on after fsck said the root needs a person"
fi

echo "uml-boot: ok -- S0..S8 on UML $(grep -o 'Linux version [^ ]*' "$log" | head -1)"
