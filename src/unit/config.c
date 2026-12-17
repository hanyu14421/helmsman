/* Config defaults and teardown. Defaults live here, not in the loader, so a
 * test can assert "an empty unit produces exactly this". */
#include "helmsman/compat.h"
#include "helmsman/str.h"
#include "helmsman/tune.h"
#include "helmsman/unit.h"

#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include "helmsman/supervise.h"

void hs_service_config_init(struct hs_service_config *cfg)
{
    if (!cfg)
        return;
    /* Zero first: the string vectors have to start out freeable, and a caller
     * that only ever sees defaults must still be able to call _free(). */
    memset(cfg, 0, sizeof(*cfg));
    cfg->description = NULL;
    cfg->chain_to = NULL;
    cfg->exec_start = NULL;
    cfg->exec_stop = NULL;
    cfg->exec_reload = NULL;
    memset(&cfg->cmd_reload, 0, sizeof(cfg->cmd_reload));
    cfg->working_directory = NULL;
    cfg->exec_user = NULL;
    cfg->exec_group = NULL;
    cfg->log_file = NULL;
    cfg->pid_file = NULL;
    cfg->type = HS_SVC_TYPE_SIMPLE;
    cfg->kind = HS_UNIT_SERVICE;
    cfg->restart = HS_RESTART_NO;
    cfg->log_type = HS_LOG_NONE;
    /* systemd's default and the only safe one: nothing reads the manager's
     * own descriptor unless the unit says StandardInput=inherit. */
    cfg->stdin_type = HS_STDIN_NULL;
    cfg->restart_delay_ms = 200;
    cfg->restart_interval_ms = 60000;
    cfg->start_timeout_ms = HS_START_TIMEOUT_UNSET;
    cfg->kill_signal = SIGTERM;
    /* dinit's behavior, not systemd's: a stop reaches the process it started
     * and nothing else, unless the unit asks for the group. */
    cfg->kill_mode = HS_KILL_PROCESS;
    /* No Limit* named: -1, not 0, because 0 is a legal limit (LimitCORE=0). */
    cfg->limit_nofile = HS_LIMIT_UNSET;
    cfg->limit_nproc = HS_LIMIT_UNSET;
    cfg->limit_core = HS_LIMIT_UNSET;
    cfg->limit_as = HS_LIMIT_UNSET;
    cfg->limit_memlock = HS_LIMIT_UNSET;
    cfg->limit_stack = HS_LIMIT_UNSET;
    cfg->nice = HS_TUNE_UNSET;
    cfg->oom_score_adj = HS_TUNE_UNSET;
    cfg->umask_mode = HS_UMASK_UNSET;
    cfg->stop_timeout_ms = 10000;
    cfg->restart_limit = -1;
    cfg->auto_start = true;
    cfg->run_as_console = false;
    /* The identity the program is given is also the identity it reads back.
     * A program that tests $UID to decide whether it is privileged must not
     * see the manager's. */
    cfg->export_passwd_vars = true;
    /* A trigger is "set" only when the file says so; zero is a legal offset. */
    cfg->on_boot_ms = UINT64_MAX;
    cfg->on_active_ms = UINT64_MAX;
    cfg->on_unit_active_ms = UINT64_MAX;
    cfg->on_unit_inactive_ms = UINT64_MAX;
    /* A listener is root-only until the unit says otherwise. */
    cfg->socket_mode = 0600;
    /* A number, because "no limit" on a public socket is a way to run out of
     * memory one connection at a time -- and the number is what the table can
     * actually hold. systemd's 64 is written against a hash map that grows;
     * ours is 32 slots shared with the units on disk, eight of which a
     * connection may never take. 0 still means no limit, for whoever asks. */

    cfg->max_connections = HS_SUPERVISOR_MAX_INSTANCES;
    /* Directories are 0755 unless the unit says otherwise: readable by
     * everyone, writable by the owner, which is what a service that hands a
     * socket to another user needs. */
    cfg->runtime_directory_mode = 0755;
    cfg->state_directory_mode = 0755;
    cfg->cache_directory_mode = 0755;
    cfg->logs_directory_mode = 0755;
    /* A mount point this unit creates is a directory the mount lands on, not
     * the contents: 0755 keeps it as visible as /mnt is. */
    cfg->mount_directory_mode = 0755;
}

void hs_service_config_free(struct hs_service_config *cfg)
{
    if (!cfg)
        return;
    free(cfg->description);
    free(cfg->chain_to);
    free(cfg->exec_start);
    free(cfg->cmd.buf);
    cfg->cmd.buf = NULL;
    cfg->cmd.argc = 0;
    free(cfg->exec_stop);
    free(cfg->exec_reload);
    cfg->exec_reload = NULL;
    free(cfg->cmd_reload.buf);
    memset(&cfg->cmd_reload, 0, sizeof(cfg->cmd_reload));
    free(cfg->cmd_stop.buf);
    cfg->cmd_stop.buf = NULL;
    cfg->cmd_stop.argc = 0;
    free(cfg->working_directory);
    free(cfg->exec_user);
    free(cfg->exec_group);
    free(cfg->log_file);
    free(cfg->pid_file);
    free(cfg->stdin_file);
    free(cfg->unit);
    free(cfg->mount_what);
    free(cfg->mount_where);
    free(cfg->mount_type);
    free(cfg->mount_options);
    cfg->mount_what = NULL;
    cfg->mount_where = NULL;
    cfg->mount_type = NULL;
    cfg->mount_options = NULL;
    free(cfg->socket_user);
    free(cfg->socket_group);
    free(cfg->service);
    hs_strvec_clear(&cfg->after);
    hs_strvec_clear(&cfg->before);
    hs_strvec_clear(&cfg->requires);
    hs_strvec_clear(&cfg->binds_to);
    hs_strvec_clear(&cfg->part_of);
    hs_strvec_clear(&cfg->wants);
    hs_strvec_clear(&cfg->depends_ms);
    hs_strvec_clear(&cfg->requires_mounts_for);
    hs_strvec_clear(&cfg->conflicts);
    hs_strvec_clear(&cfg->on_failure);
    hs_strvec_clear(&cfg->on_success);
    hs_strvec_clear(&cfg->environment);
    hs_strvec_clear(&cfg->environment_file);
    hs_strvec_clear(&cfg->exec_start_pre);
    hs_strvec_clear(&cfg->exec_start_post);
    hs_strvec_clear(&cfg->exec_stop_post);
    hs_strvec_clear(&cfg->runtime_directory);
    hs_strvec_clear(&cfg->state_directory);
    hs_strvec_clear(&cfg->cache_directory);
    hs_strvec_clear(&cfg->logs_directory);
    hs_strvec_clear(&cfg->wanted_by);
    hs_strvec_clear(&cfg->listen_stream);
    hs_strvec_clear(&cfg->listen_datagram);
    hs_strvec_clear(&cfg->on_calendar);
    cfg->description = NULL;
    cfg->chain_to = NULL;
    cfg->exec_start = NULL;
    cfg->exec_stop = NULL;
    cfg->working_directory = NULL;
    cfg->log_file = NULL;
    cfg->pid_file = NULL;
    cfg->unit = NULL;
    cfg->socket_user = NULL;
    cfg->socket_group = NULL;
    cfg->service = NULL;
}
