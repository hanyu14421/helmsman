#!/bin/sh
# qemu-boot.sh -- boot helmsman as a real PID 1 on a real kernel, without root.
#
# The unit and integration tests prove what we intend to do; only a kernel can
# prove the kernel accepts it -- an ENOENT on a mount target, a /dev/pts hidden
# by devtmpfs, a mount option an older kernel rejects. This boots the static
# binary as init on a real x86 machine (QEMU, TCG, no KVM, no privileges) with
# a real ext4 root it builds itself.
#
# Two boots, three claims:
#   1. every stage S0..S8 finishes, fstab mounts parents before children, noauto
#      is left alone, nofail only warns, and fsck is handed the root device;
#   2. when fsck exits 4 the boot stops at S5.1: no writable remount, no
#      machine-id, no hostname;
#   3. the progress file survives S4's fresh tmpfs over /run -- read back from
#      the file at the end of the boot, not from our own list of what we tried,
#      which is what makes `replaces_progress_fs` a claim about a real PID 1.
#      A unit test can only prove the helper carries a string; this proves the
#      file /run actually ends up holding still says S1 S2 S3 after the mount.
#
# Needs: cc, /usr/sbin/mke2fs, /usr/sbin/debugfs, curl, tar, gzip, python3, and
# a qemu-system-x86_64. If qemu is not installed and cannot be (no root), unpack
# the debs somewhere and point QEMU_ROOT at the tree; the script then uses
# usr/bin/qemu-system-x86_64, usr/lib/x86_64-linux-gnu (+ /qemu modules) and
# the firmware in usr/share/{qemu,seabios}.
#
# The guest is Alpine's 6.6 virt kernel: it has devtmpfs, devpts, cgroup2 and
# virtio built in, and ext4/its block driver as modules, which the initramfs
# this script writes loads. (A kernel with ext4 built in but without devtmpfs,
# like TinyCore's, cannot exercise S3 at all.)
#
# Everything it downloads is cached in $QEMU_WORK (default .qemu-boot), which is
# not committed.

set -eu

here=$(cd "$(dirname "$0")/.." && pwd)
work=${QEMU_WORK:-$here/.qemu-boot}
image=$work/root.img
log=$work/boot.log
alpine_v=3.20
alpine_base=https://dl-cdn.alpinelinux.org/alpine/v$alpine_v/main/x86_64
kernel_apk=linux-virt-6.6.142-r0.apk
busybox_apk=busybox-static-1.36.1-r31.apk
rootdev=/dev/vda

for tool in /usr/sbin/mke2fs /usr/sbin/debugfs curl tar gzip python3 cc; do
    command -v "$tool" >/dev/null 2>&1 || {
        echo "qemu-boot: $tool is missing" >&2
        exit 77
    }
done

if [ -n "${QEMU_ROOT:-}" ]; then
    qemu=$QEMU_ROOT/usr/bin/qemu-system-x86_64
    LD_LIBRARY_PATH=$QEMU_ROOT/usr/lib/x86_64-linux-gnu:$QEMU_ROOT/lib/x86_64-linux-gnu
    QEMU_MODULE_DIR=$QEMU_ROOT/usr/lib/x86_64-linux-gnu/qemu
    export LD_LIBRARY_PATH QEMU_MODULE_DIR
else
    qemu=qemu-system-x86_64
fi
command -v "$qemu" >/dev/null 2>&1 || {
    echo "qemu-boot: $qemu is missing (install qemu-system-x86, or set QEMU_ROOT)" >&2
    exit 77
}

fail() {
    echo "qemu-boot: $*" >&2
    [ -f "$log" ] && tail -40 "$log" >&2
    exit 1
}

fetch() {
    [ -f "$2" ] && return 0
    echo "qemu-boot: fetching $(basename "$2")"
    curl -fsS --max-time 900 -o "$2.part" "$1" ||
        fail "cannot fetch $1 (it is cached in $work)"
    mv "$2.part" "$2"
}

mkdir -p "$work" "$work/kernel" "$work/busybox" "$work/initramfs"

# 0. Firmware: QEMU looks in one -L directory, while distributions split the
#    BIOS between seabios and qemu. Give it one directory that has both.
if [ -n "${QEMU_ROOT:-}" ]; then
    rm -rf "$work/fw"
    mkdir -p "$work/fw"
    for dir in "$QEMU_ROOT/usr/share/qemu" "$QEMU_ROOT/usr/share/seabios"; do
        [ -d "$dir" ] || continue
        for f in "$dir"/*; do
            [ -e "$work/fw/$(basename "$f")" ] && continue
            cp -s "$f" "$work/fw/" 2>/dev/null || cp "$f" "$work/fw/" 2>/dev/null || true
        done
    done
    fw="-L $work/fw"
else
    fw=
fi

# 1. The guest kernel and the modules it needs to see an ext4 disk: Alpine
#    builds virtio and devtmpfs in, ext4 and virtio_blk as modules. The init
#    also loads crc32c's software and library pieces, because ext4 will not
#    mount without them ("Cannot load crc32c driver").
if [ ! -f "$work/kernel/vmlinuz" ]; then
    fetch "$alpine_base/$kernel_apk" "$work/kernel.apk"
    tar -xzf "$work/kernel.apk" -C "$work/kernel" || fail "cannot unpack $kernel_apk"
    mv "$work/kernel/boot/vmlinuz-virt" "$work/kernel/vmlinuz"
fi
if [ ! -f "$work/busybox/busybox" ]; then
    fetch "$alpine_base/$busybox_apk" "$work/busybox.apk"
    tar -xzf "$work/busybox.apk" -C "$work/busybox" || fail "cannot unpack $busybox_apk"
    mv "$work/busybox/bin/busybox.static" "$work/busybox/busybox"
fi
mods=$work/kernel/lib/modules
if [ ! -d "$mods" ]; then
    mkdir -p "$mods"
    tar -xzf "$work/kernel.apk" -C "$work/kernel" "lib/modules" ||
        fail "cannot unpack the modules"
fi

# 2. The binary under test: static, because the guest has no libc.
if [ -d "$here/build-static" ]; then
    meson setup --reconfigure "$here/build-static" "$here" \
        -Dstatic_link=true -Dtests=false -Dcapabilities=disabled \
        >>"$work/meson.log" 2>&1 || fail "meson setup failed (see $work/meson.log)"
else
    meson setup "$here/build-static" "$here" \
        -Dstatic_link=true -Dtests=false -Dcapabilities=disabled \
        >>"$work/meson.log" 2>&1 || fail "meson setup failed (see $work/meson.log)"
fi
ninja -C "$here/build-static" >>"$work/meson.log" 2>&1 || fail "ninja failed"

# 3. Helpers that live in the guest: an /init wrapper for the real root (the
#    kernel appends console=... to init's argv and helmsman refuses unknown
#    options) and a stand-in for fsck.ext4 (no libc in the guest, and real
#    e2fsprogs is dynamic; the shim exits with the code in /etc/fsck-exit).
cat >"$work/init.c" <<'EOF'
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <unistd.h>

/*
 * A process that forks on its way out. The child it leaves behind was never
 * in the shutdown's list -- the list was taken before -- so only the cgroup
 * can end it. It says so on the kernel log while it waits, which gives the
 * runner a line number to compare against the sweep: everything it printed
 * must come before the leftover report, and nothing after.
 */
static void escapee(int sig)
{
    int fd;
    char line[96];
    long parent = (long)getppid();

    if (fork() != 0)
        _exit(0);
    fd = open("/dev/kmsg", O_WRONLY);
    if (fd >= 0) {
        int n = snprintf(line, sizeof(line),
                         "helmsman-escapee born: sig %d parent %ld\n", sig,
                         parent);

        if (n > 0)
            (void)write(fd, line, (size_t)n);
    }
    for (;;) {
        if (fd >= 0)
            (void)write(fd, "helmsman-escapee alive\n", 23);
        usleep(800000); /* under printk's ratelimit: every line must land */
    }
}

int main(void)
{
    char *argv[] = { "helmsman", "--early-boot", "--log-level=debug",
                     "--once", 0 };
    int i;
    pid_t child;

    /*
     * Two leftovers that no unit knows about: the kind of thing a service
     * leaves behind when it daemonises. One leaves on SIGTERM, one ignores it
     * and has to be killed -- without them the shutdown path is only ever
     * exercised on a machine with nothing left to end.
     */
    child = fork();
    if (child == 0) {
        for (;;)
            pause(); /* default SIGTERM: dies when asked */
    }
    child = fork();
    if (child == 0) {
        (void)signal(SIGTERM, SIG_IGN);
        for (;;)
            pause(); /* and this one does not */
    }
    child = fork();
    if (child == 0) {
        struct sigaction sa;

        (void)memset(&sa, 0, sizeof(sa));
        sa.sa_handler = escapee;
        (void)sigaction(SIGTERM, &sa, NULL);
        for (;;)
            pause(); /* and this one forks by way of leaving */
    }

    /*
     * Mounts to take down that the container we test in cannot make, because
     * unshare(1) is not available there:
     *  - three tmpfs stacked on one path, so mountinfo lists the same mount
     *    point three times and each umount2(2) peels one layer;
     *  - eighty mounts in all, well past the sixty-four the list used to hold.
     */
    (void)mkdir("/mnt", 0755);
    (void)mkdir("/mnt/stack", 0755);
    for (i = 0; i < 3; i++) {
        if (mount("tmpfs", "/mnt/stack", "tmpfs", 0, "size=1m") != 0)
            perror("init: stack mount");
    }
    for (i = 0; i < 80; i++) {
        char dir[32];

        (void)snprintf(dir, sizeof(dir), "/mnt/many%d", i);
        (void)mkdir(dir, 0755);
        if (mount("tmpfs", dir, "tmpfs", 0, "size=1m") != 0)
            perror("init: many mount");
    }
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

# 4. The initramfs: a static busybox, the modules, and a script that mounts the
#    real root and hands over. It mounts devtmpfs/proc/sys only for as long as
#    it takes to find /dev/vda, then unmounts them, so that S1, S2 and S3 still
#    have something to do -- the point is to test those stages, not to do their
#    work for them.
build_initramfs() {
    ir=$work/initramfs
    rm -rf "$ir"
    mkdir -p "$ir/bin" "$ir/mod" "$ir/newroot" "$ir/dev" "$ir/proc" "$ir/sys"
    cp "$work/busybox/busybox" "$ir/bin/busybox"
    ln -sf busybox "$ir/bin/sh"
    for m in lib/crc16 fs/mbcache fs/jbd2/jbd2 fs/ext4/ext4 \
        drivers/block/virtio_blk arch/x86/crypto/crc32c-intel \
        crypto/crc32c_generic; do
        src=$(echo "$mods"/*/kernel/$m.ko.gz)
        [ -f "$src" ] || fail "module $m.ko.gz is not in $kernel_apk"
        gzip -dc "$src" >"$ir/mod/$(basename "$m").ko"
    done
    # libcrc32c is built in (its insmod fails harmlessly) and crc32c-intel
    # needs x86 crypto glue; ext4 is what matters. Failures are ignored above.
    cat >"$ir/init" <<'EOF'
#!/bin/sh
export PATH=/bin
ROOTDEV=@ROOTDEV@
/bin/busybox --install -s /bin
mount -t proc proc /proc
mount -t sysfs sys /sys
mount -t devtmpfs dev /dev
for m in crc16 mbcache jbd2 ext4 virtio_blk crc32c_generic crc32c-intel; do
    [ -f /mod/$m.ko ] || continue
    insmod /mod/$m.ko 2>/dev/null
done
if ! mount -t ext4 "$ROOTDEV" /newroot; then
    echo "qemu-boot: the guest could not mount $ROOTDEV"
    exec /bin/sh
fi
umount /dev 2>/dev/null
umount /proc 2>/dev/null
umount /sys 2>/dev/null
exec switch_root /newroot /init
EOF
    # The device name is the host's business, not the guest's: qemu does not
    # pass its environment into the machine.
    # Redirected rather than -i: the same line has to work on a BSD sed.
    sed "s|@ROOTDEV@|$rootdev|" "$ir/init" >"$ir/init.tmp"
    mv "$ir/init.tmp" "$ir/init"
    chmod +x "$ir/init"
    python3 "$here/tools/mkcpio.py" "$ir" "$work/initramfs.cpio" ||
        fail "cannot write the initramfs"
    gzip -cf "$work/initramfs.cpio" >"$work/initramfs.cpio.gz"
}

# 5. A fresh image every run: /run/helmsman/boot-stage from an earlier boot
#    lives on the root until S4 mounts a tmpfs over /run, and a boot that sees
#    it skips stages that never ran. /etc/fstab is the point of the exercise: a
#    nested tmpfs pair, a noauto entry, and a nofail entry on a device that is
#    not there.
dbg() { /usr/sbin/debugfs -w -R "$1" "$image" >/dev/null 2>&1 || true; }
build_image() {
    rm -f "$image"
    /usr/sbin/mke2fs -q -t ext4 -b 1024 -I 128 "$image" 65536 ||
        fail "mke2fs failed"
    cat >"$work/fstab" <<-EOF
	$rootdev	/	ext4	defaults	0 1
	tmpfs	/mnt/data	tmpfs	defaults	0 0
	tmpfs	/mnt/skip	tmpfs	noauto	0 0
	/dev/nonexistent	/mnt/nofail	ext4	nofail	0 0
	tmpfs	/mnt/nofail/child	tmpfs	defaults	0 0
	tmpfs	/mnt/data/sub	tmpfs	defaults	0 0
	/dev/nonexistent-swap	none	swap	sw	0 0
	EOF
    echo helmsman-qemu >"$work/hostname"
    for dir in bin sbin etc run proc sys dev mnt tmp var; do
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
}

boot() {
    # file.locking=off: on a network or FUSE filesystem QEMU's write lock fails
    # with "Failed to get write lock" before the guest runs a single
    # instruction. -nic none: no network, and no option ROM files to find.
    # panic=1: the guest is expected to power itself off (reboot(2), ACPI S5),
    # which ends QEMU on its own. panic=1 with -no-reboot is the safety net: if
    # helmsman ever returns from main instead, PID 1 is gone, the kernel panics
    # and exits at once rather than sitting there until the timeout below.
    timeout 180 "$qemu" -m 256 $fw -nic none \
        -kernel "$work/kernel/vmlinuz" -initrd "$work/initramfs.cpio.gz" \
        -append "console=ttyS0 root=$rootdev rw rdinit=/init panic=1" \
        -drive file="$image",format=raw,if=virtio,file.locking=off \
        -nographic -no-reboot >"$log" 2>&1 || true
    grep -q "Run /init as init process" "$log" ||
        fail "the kernel never reached /init"
    # A serial console may translate newlines; the logger writes plain ones.
    tr -d '\r' <"$log" >"$log.clean" && mv "$log.clean" "$log"
}

assert_clean_boot() {
    for stage in "S0 console" "S1 proc" "S2 sys" "S3 dev" "S3b devpts" \
        "S3c shm" "S4 run" "S5 root-ro" "S5.1 fsck" "S5.2 root-rw" \
        "S5.3 cgroup" "S5.5 fstab" "S6 machine-id" "S7 random-seed" \
        "S8 hostname"; do
        grep -q "boot $stage: done" "$log" ||
            fail "$stage did not finish: $(grep "boot $stage" "$log" || echo absent)"
    done
    if grep -q "boot failed at" "$log"; then
        fail "a stage failed on a clean boot: $(grep "boot failed at" "$log")"
    fi
    # Claim 3. The progress file lives on /run, and S4 mounts a fresh tmpfs
    # there: unless the record is carried across by hand, S0..S3 are gone by the
    # time S5 runs.
    # The manager prints the file back at the end of the boot, so this is /run
    # after a mount, on a real kernel -- not our own list of what we tried.
    progress=$(grep -o "boot progress: .*" "$log" | tail -1)
    [ -n "$progress" ] || fail "the boot never reported its progress file"
    # The assertion is on the prefix, and the prefix starts at S1: S0 is the one
    # stage that defers (it wants the console that S3 provides), so it is
    # recorded in the second pass and ends the file instead of starting it. A
    # run that assumed S0 came first failed here for that reason, which is the
    # point of asserting on a file the kernel wrote rather than on our list.
    case $progress in
    *"boot progress: S1 "*"S2 "*"S3 "*"S4 "*"S8"*) ;;
    *) fail "the progress file lost a stage across the tmpfs at S4: $progress" ;;
    esac
    case $progress in
    *" S0") ;;
    *) fail "S0 was never recorded in the progress file: $progress" ;;
    esac
    grep -q "boot S5.1: /sbin/fsck.ext4 -a $rootdev" "$log" ||
        fail "fsck was not run on the root device"
    grep -q "fsck-shim: -a $rootdev" "$log" ||
        fail "the fsck process did not get the root device"
    parent=$(grep -n "mounted tmpfs on /mnt/data$" "$log" | cut -d: -f1)
    child=$(grep -n "mounted tmpfs on /mnt/data/sub" "$log" | cut -d: -f1)
    [ -n "$parent" ] && [ -n "$child" ] || fail "the tmpfs entries were not mounted"
    [ "$parent" -lt "$child" ] || fail "/mnt/data/sub was mounted before its parent"
    grep -q "/mnt/skip noauto, not mounted" "$log" || fail "noauto was mounted"
    grep -q "/mnt/nofail failed" "$log" || fail "nofail was not reported"
    # A child of the failed mount point must not be mounted either: it would
    # land on whatever is beneath the missing filesystem.
    grep -q "/mnt/nofail/child sits under /mnt/nofail" "$log" ||
        fail "a child of a failed mount point was still mounted"
    grep -q "swap /dev/nonexistent-swap not enabled" "$log" ||
        fail "the swap entry was not reported"

    # The other half: the machine has to come down as deliberately as it came
    # up. `--once` as PID 1 is a bare-metal manager, so the late sequence runs.
    grep -q "shutdown: seed saved for the next boot" "$log" ||
        fail "no seed was written for the next boot"
    # Read back from mountinfo after the unmounting, so this one is a fact
    # about the machine and not about our own attempts.
    grep -q "shutdown: 0 mounted left" "$log" ||
        fail "mounts were left behind: $(grep "shutdown: .*mounted left" "$log")"
    # 91 = 8 the boot made itself, plus the 3 stacked on /mnt/stack and 80 more
    # on their own paths by /init. Every one of them has to be gone, and the
    # count comes from reading mountinfo back, not from counting attempts.
    grep -q "shutdown: 0 mounted left, 91 unmounted" "$log" ||
        fail "not every mount was unmounted: $(grep "shutdown: .*unmounted" "$log")"
    if grep -q "mounts left unknown" "$log"; then
        fail "the mount table was never read back after unmounting"
    fi
    grep -q "shutdown: / is read-only again" "$log" ||
        fail "the root was not put back to read-only"
    # The last act of a PID 1 is a syscall, not a return: an init that returns
    # from main leaves the kernel with no init and a read-only tree. This is
    # the kernel acknowledging the poweroff, so it is evidence about the
    # machine and not about our own log line.
    grep -q "shutdown: Powering off." "$log" ||
        fail "the manager did not ask for a poweroff"
    grep -q "reboot: Power down" "$log" ||
        fail "the kernel did not power the machine down"
    # /dev is busy at this point (this very process has it open), so it is the
    # one mount that needs the lazy pass. If that ever stops being true, the
    # comment goes, not the assertion.
    grep -q "shutdown: umount /dev: Device or resource busy" "$log" ||
        fail "expected /dev to be busy and retried lazily"
    grep -q "shutdown: .* 1 detached late" "$log" ||
        fail "the lazy pass did not run for /dev"
    # The two processes /init forked to stand in for daemonised children: one
    # leaves on SIGTERM, the other ignores it and gets SIGKILL.
    grep -q "shutdown: ended 3 leftover process(es), 1 needed SIGKILL" "$log" ||
        fail "leftovers were not ended: $(grep "shutdown: .*leftover" "$log")"
    # The child forked on the way out was never in the list: it is found by
    # re-reading the subtree and ended one at a time, by pid. It talks until it
    # dies, so every line it printed has to sit above the report, and none of
    # them may outlive it.
    grep -q "shutdown: 1 swept after the list" "$log" ||
        fail "the forked child was not swept: $(grep "shutdown: .*swept" "$log")"
    if grep -q "the subtree ended in one write" "$log"; then
        fail "a subtree that emptied one at a time was killed in one write"
    fi
    report=$(grep -n "shutdown: ended 3 leftover" "$log" | tail -1 | cut -d: -f1)
    last_escapee=$(grep -n "helmsman-escapee alive" "$log" | tail -1 |
                   cut -d: -f1)
    first_escapee=$(grep -n "helmsman-escapee alive" "$log" | head -1 |
                    cut -d: -f1)
    [ -n "$report" ] || fail "the leftover report never appeared"
    [ -n "$first_escapee" ] || fail "the forked child never ran"
    [ "${last_escapee:-0}" -lt "$report" ] ||
        fail "a process forked on its way out outlived the sweep"
    # cgroup2 was mounted at S5.3 and the scope joined at S5.4: the shutdown had
    # the option of one write, and chose the per-process pass instead.
    # S5.3 does two things, and the second one is the one that fails silently:
    # a controller reaches the scope only if root enabled it in
    # cgroup.subtree_control, and the list has to be read out of
    # cgroup.controllers rather than assumed. On this kernel there is at least
    # one to enable, and the line says which ones took.
    grep -q "boot S5.3: subtree control: +" "$log" ||
        fail "no cgroup controller was delegated to the subtree: $(grep "S5.3" "$log")"
    grep -q "boot S5.4: joined /sys/fs/cgroup/helmsman.scope" "$log" ||
        fail "the boot did not join a scope: $(grep "S5.4" "$log")"
    # The three stand-ins were forked by /init before the scope existed, so they
    # inherited the root cgroup. Adoption at S5.4 is what puts them in it -- and
    # without that the shutdown would leave them alone, because the subtree is
    # the machine it is allowed to end.
    grep -q "boot S5.4: adopted 3 process(es)" "$log" ||
        fail "the boot chain's leftovers were not adopted: $(grep "adopted" "$log")"
    # Nothing on this guest is outside the scope, so the shutdown must not
    # pretend it left something running.
    if grep -q "outside the scope" "$log"; then
        fail "the report counted processes on a machine that has none outside"
    fi
}

build_initramfs
build_image
boot
assert_clean_boot
# Keep the good boot's log: the second boot overwrites $log, and when it is the
# one that fails, the evidence of what did work is what a reader needs.
cp "$log" "$work/boot-clean.log"

# 6. A root that fsck rejects stops the boot where it is.
build_image
printf '4\n' >"$work/fsck-exit"
dbg "write $work/fsck-exit /etc/fsck-exit"
boot
grep -q "boot S5.1: /sbin/fsck.ext4 exited 4" "$log" ||
    fail "a failing fsck was not reported"
grep -q "boot failed at S5.1" "$log" || fail "a failing fsck did not stop the boot"
if grep -qE "boot S6 machine-id: done|S5.2 root-rw: done" "$log"; then
    fail "the boot went on after fsck said the root needs a person"
fi

echo "qemu-boot: ok -- S0..S8 on $(grep -o 'Linux version [^ ]*' "$log" | head -1)"
