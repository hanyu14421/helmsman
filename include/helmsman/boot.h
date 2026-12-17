/* Early boot: who we are, and the stage machine that gets the system to the
 * point where services can run.
 *
 * Everything here takes a `root` prefix so the logic can be exercised against
 * a temporary tree instead of the machine it runs on. Real callers pass ""
 * (or "/"), which reads the same paths the kernel would.
 */
#ifndef HELMSMAN_BOOT_H
#define HELMSMAN_BOOT_H

#include "helmsman/compat.h"

struct hs_supervisor;

/* ---- container and PID 1 ------------------------------------------------- */

enum hs_virt {
    HS_VIRT_NONE = 0, /* bare metal */
    HS_VIRT_DOCKER,
    HS_VIRT_PODMAN,
    HS_VIRT_LXC,
    HS_VIRT_SYSTEMD_NSPAWN,
    HS_VIRT_OTHER,
};

struct hs_virt_info {
    enum hs_virt kind;
    bool am_pid1; /* getpid() == 1, passed in: the answer is not a property of / */
    bool in_chroot;
    bool in_initrd;
};

struct hs_virt_probe {
    const char *root;          /* "" for the real root, or a test tree */
    bool am_pid1;
    const char *container_env; /* getenv("container"); NULL when unset */
    /* The pid namespace inode that counts as "the initial one". 0 asks for the
     * kernel's constant; a test passes an inode it can build a file with. */
    unsigned long pidns_init_ino;
};

/* Fills `out`. Never fails: an unreadable probe is simply not evidence.
 * The order of the checks is part of the contract (DESIGN 12.1). */
void hs_virt_detect(const struct hs_virt_probe *probe, struct hs_virt_info *out);

const char *hs_virt_name(enum hs_virt kind);

/* Whether this process may mount on the real root. pid 1 may; a container's
 * own namespace may; a private mount namespace may; a test tree (--root) may.
 * A plain process on the host may not: its mounts would land on the machine
 * it runs on, which is the difference between testing and damage. */
bool hs_virt_may_mount_root(bool am_pid1, bool in_container, bool ns_private,
                            bool have_root_prefix);

/* Reads /proc/self/ns/mnt and /proc/1/ns/mnt and compares their inodes: same
 * inode means this process would mount on the host's tree. False when either
 * cannot be read -- no evidence is not permission. */
bool hs_virt_mount_ns_private(void);

/* True when this process is a system manager for the machine it is in:
 * pid 1 and not a container. The reaction is deliberately not baked in --
 * a container with pid 1 still manages services, it just must not reboot. */
bool hs_virt_is_bare_metal_manager(const struct hs_virt_info *info);

/*
 * The shutdown half of S7: fresh urandom bytes into the seed file the next
 * boot reads. Returns 0, or -errno (the caller warns and keeps going -- a
 * missing seed is less entropy, not a failed shutdown). `root` is the boot
 * root prefix, "" for the real one.
 */
int hs_boot_seed_save(const char *root);

/* ---- the stage machine --------------------------------------------------- */

enum hs_stage_result {
    HS_STAGE_COMPLETE = 0,
    HS_STAGE_SKIP,
    HS_STAGE_FATAL,
    /* The stage could not run yet, but something later in the table may make
     * it possible (S0 needs the console that S3's devtmpfs provides). A
     * deferred stage is not recorded and is retried once, after the last
     * stage; if it is still impossible then, it stays unrecorded so the next
     * boot tries again. Recording it would be a lie the next boot cannot
     * undo -- that is the bug this exists to prevent. */
    HS_STAGE_DEFER,
};

struct hs_boot;

/* One stage: check, act, confirm. Any of the three may be NULL when the stage
 * is purely sequential. Returning <0 from pre or exec is FATAL; pre returning
 * 1 means "already true, nothing to do" and the stage is SKIPped; pre
 * returning 2 means "not possible yet, try again after the rest". */
struct hs_stage {
    const char *id;   /* "S0", "S3b", ... written to the progress file */
    const char *name; /* "console", "devpts", ... */
    bool skip_in_container;
    /* The stage mounts over the filesystem the progress file lives on (/run).
     * The text is read before it runs and written back after, so the record of
     * S0..S3 is not swallowed by the new tmpfs. */
    bool replaces_progress_fs;
    int (*pre)(struct hs_boot *b);  /* 0 run, 1 skip, 2 later, <0 fatal */
    int (*exec)(struct hs_boot *b);
    int (*verify)(struct hs_boot *b);
};

struct hs_boot_failure {
    char stage[16];
    int error;          /* errno from the stage, or -1 for a failed verify */
    char reason[160];   /* one line, for the console and the log file */
};

struct hs_boot {
    const char *root;     /* "" or a test tree; every path below is prefixed */
    bool in_container;
    struct hs_boot_failure failure;
};

/* Writes "id\n" per completed stage to <root>/run/helmsman/boot-stage. Before
 * running, the file is read back so a re-exec continues instead of redoing
 * mounts that are already done. Deferred stages are retried once at the end. */
int hs_boot_run(struct hs_boot *b, const struct hs_stage *stages, size_t n);

/* ---- /etc/fstab ---------------------------------------------------------
 *
 * S5.5 mounts what fstab asks for, so fstab has to be read, decoded and
 * ordered before anything is mounted. Those three steps are pure: they take
 * text and give back a plan, which is why they can be tested on a machine that
 * will not let anyone mount anything.
 */

/* The longest path a stage builds: /run/helmsman/... with room to spare. */
#define BOOT_PATH_MAX 256

#define HS_FSTAB_WHAT_MAX 256
#define HS_FSTAB_WHERE_MAX 256
#define HS_FSTAB_TYPE_MAX 64
#define HS_FSTAB_OPTS_MAX 512
#define HS_FSTAB_MAX_ENTRIES 64

struct hs_fstab_entry {
    char what[HS_FSTAB_WHAT_MAX];   /* device, LABEL=..., //host/share */
    char where[HS_FSTAB_WHERE_MAX]; /* mount point, decoded, absolute */
    char fstype[HS_FSTAB_TYPE_MAX];
    char options[HS_FSTAB_OPTS_MAX];
    bool noauto;  /* in the file, not mounted at boot */
    bool nofail;  /* a failure here must not stop the boot */
    bool network; /* _netdev, or a filesystem that needs the network first */
    int passno;   /* fsck order; 0 means "do not check" */
};

struct hs_fstab {
    struct hs_fstab_entry *items;
    size_t len;
    size_t cap;
    size_t skipped; /* lines that were not entries, for the log */
};

/* Parses fstab text. Comments, blank lines and malformed lines are skipped
 * (counted), escapes are decoded (\040 space, \011 tab, \012 newline,
 * \134 backslash), and duplicate mount points are collapsed: the last one
 * wins, as it does for the root entry. Never fails on bad input. */
int hs_fstab_parse(const char *text, struct hs_fstab *out);
void hs_fstab_free(struct hs_fstab *f);

/* Orders the entries the way they have to be mounted: by mount point depth,
 * parents before children, then by path so the order is deterministic. */
void hs_fstab_order(struct hs_fstab *f);

/* Why an entry is not mounted at boot, in the order the reasons are worth
 * reporting. HS_FSTAB_MOUNT means "mount it". */
enum hs_fstab_skip {
    HS_FSTAB_MOUNT = 0,
    HS_FSTAB_SKIP_ROOT,    /* the root belongs to S5 */
    HS_FSTAB_SKIP_SWAP,    /* swapon is another stage's business */
    HS_FSTAB_SKIP_NOAUTO,  /* the file says "not now" */
    HS_FSTAB_SKIP_NETWORK, /* no network yet */
    HS_FSTAB_SKIP_OWNED    /* /proc, /sys, /dev, /run: the boot did those */
};

enum hs_fstab_skip hs_fstab_skip_reason(const struct hs_fstab_entry *e);

/* The unit text one fstab line becomes: [Unit] Description, [Mount] What,
 * Where, Type, Options. `name` comes back as the unit name the rest of the tree
 * will use (hs_unit_name_escape() of Where plus .mount), so a log line and the
 * unit file cannot disagree. `parent` is the .mount unit this one sits inside,
 * or NULL; when it is given the text requires and orders after it, so a child
 * of a mount that failed is not mounted over the directory that mount was
 * supposed to cover. Pure: no syscalls, no allocation. */
int hs_fstab_unit_text(const struct hs_fstab_entry *e, const char *parent,
                       char *name, size_t name_cap, char *text,
                       size_t text_cap);

/* Reads an fstab and loads one .mount unit per entry the boot pass would have
 * mounted. Runs after the boot stages, so a mount point that is already there
 * is adopted by the unit's own start rather than mounted a second time. A line
 * that cannot be turned into a unit costs that line, not the rest. */
int hs_fstab_generate(struct hs_supervisor *sup, const char *path,
                      size_t *generated);

/* The same, choosing the file the way the manager is allowed to: an explicit
 * path when one was given, and otherwise /etc/fstab (under `root`) only for a
 * real PID 1 whose own boot ran. A --allow-non-pid1 run must not read the
 * host's fstab: its units would mount into the host's tree. */
void hs_fstab_generate_default(struct hs_supervisor *sup, const char *path,
                               const char *root, bool boot_ran);

/* True when `where` is `parent` or below it, on a path boundary. */
bool hs_fstab_under(const char *where, const char *parent);

/* The entry for `where`, or NULL. */
const struct hs_fstab_entry *hs_fstab_find(const struct hs_fstab *f,
                                           const char *where);

/* The real stage table (S0..S9), for --early-boot and PID 1 boot. */
const struct hs_stage *hs_boot_stages(size_t *n);

/* The one file a failed boot leaves behind, and the line it prints. Both are
 * best effort: a system whose /run is missing cannot be told about its own
 * problems, and pretending otherwise would hide the first failure. */
int hs_boot_record_failure(const struct hs_boot *b);

#endif /* HELMSMAN_BOOT_H */
