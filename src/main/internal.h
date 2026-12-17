/*
 * The one function main.c and late.c share: the sequence at the end of a
 * bare-metal boot. Declared here rather than in include/helmsman because it is
 * the program's own shape, not a module other code may call.
 */
#ifndef HELMSMAN_MAIN_INTERNAL_H
#define HELMSMAN_MAIN_INTERNAL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#include "helmsman/final.h"
#include "helmsman/install.h"
#include "helmsman/log.h"

#define HS_UNIT_ARGS_MAX 32
#define HS_UNIT_DIR_ARGS_MAX 4

struct hs_control;
struct hs_loop;
struct hs_supervisor;

struct options {
    enum hs_log_level level;
    bool allow_non_pid1;
    bool once;
    bool early_boot;
    const char *root; /* prefix for early-boot probes; "" or a test tree */
    const char *control_path;
    /* Roots for the four directory keys. Empty means the real ones; a test
     * tree passes something under mktemp. */
    const char *runtime_dir;
    const char *state_dir;
    const char *cache_dir;
    const char *logs_dir;
    const char *test_clock;
    const char *notify_dir;
    const char *unit_paths[HS_UNIT_ARGS_MAX];
    size_t unit_count;
    const char *unit_dir_args[HS_UNIT_DIR_ARGS_MAX];
    size_t unit_dir_count;
    /* --fstab=PATH: generate .mount units from this file. The real boot always
     * uses /etc/fstab (under --root, if one is given); this flag exists so a
     * test can hand the generator a file it wrote. */
    const char *fstab_path;
    /* --console=PATH: what RunAsConsole= hands out. Empty means /dev/console,
     * which is what PID 1 uses; a test manager passes a pty. */
    const char *console_path;
};

struct runtime {
    struct hs_loop *loop;
    int signal_fd;
    uint64_t started_msec;
    struct hs_supervisor *sup;
    struct hs_control *ctl;
    /* Where SIGHUP looks for units. Empty when the units came from --unit
     * paths: those are a development fixture, not a directory to rescan. */
    struct hs_unit_dirs reload;
    bool reload_set;
    /* Copied from the options so every supervisor created below gets them. */
    const char *runtime_dir;
    const char *state_dir;
    const char *cache_dir;
    const char *logs_dir;
    const char *notify_dir;
    /* What the machine should end up as. Set by `poweroff`/`reboot`/`halt`,
     * by the immediate signal verbs, and by ctrl-alt-del; NONE while the
     * manager is only running. */
    struct hs_final_request final;
};

void hs_main_late_shutdown(void);

/* The --help text. */
void hs_main_usage(FILE *out);

/* Hand the roots named on the command line to the supervisor: --runtime-dir=,
 * --state-dir=, --cache-dir=, --log-dir= and --notify-dir=. */
void hs_main_apply_roots(struct runtime *rt);

/* --test-clock=: install the file-backed wall clock. False when the file is
 * not there yet, which is not fatal -- the option is for tests. */
bool hs_main_test_clock(const char *path);

#endif /* HELMSMAN_MAIN_INTERNAL_H */
