/*
 * "Which unit owns this pid?" asked three times, once per kind of child a
 * unit can have: the service itself, its ExecStop= command, and its
 * ExecStartPre= command. Kept together because they answer the same question
 * and must not drift apart -- a pid belongs to at most one of them, and the
 * order the reap asks in is the order of their lifetimes.
 */
#include "helmsman/compat.h"
#include "helmsman/supervise.h"

#include "supervisor-internal.h"

struct hs_service *service_by_pid(struct hs_supervisor *sup, pid_t pid)
{
    size_t i;

    for (i = 0; i < sup->count; i++) {
        if (sup->services[i]->pid == pid)
            return sup->services[i];
    }
    return NULL;
}

struct hs_service *service_by_stop_pid(struct hs_supervisor *sup,
                                              pid_t pid)
{
    size_t i;

    for (i = 0; i < sup->count; i++) {
        if (sup->services[i]->stop_pid == pid)
            return sup->services[i];
    }
    return NULL;
}

struct hs_service *service_by_pre_pid(struct hs_supervisor *sup,
                                             pid_t pid)
{
    size_t i;

    if (pid <= 0)
        return NULL;
    for (i = 0; i < sup->count; i++) {
        if (sup->services[i]->pre_pid == pid)
            return sup->services[i];
    }
    return NULL;
}

struct hs_service *service_by_stop_post_pid(struct hs_supervisor *sup,
                                            pid_t pid)
{
    size_t i;

    if (pid <= 0)
        return NULL;
    for (i = 0; i < sup->count; i++) {
        if (sup->services[i]->stop_post_pid == pid)
            return sup->services[i];
    }
    return NULL;
}

/* The ExecReload= child: short-lived, and owned by nothing else. */
struct hs_service *service_by_reload_pid(struct hs_supervisor *sup, pid_t pid)
{
    size_t i;

    if (pid <= 0)
        return NULL;
    for (i = 0; i < sup->count; i++) {
        if (sup->services[i]->reload_pid == pid)
            return sup->services[i];
    }
    return NULL;
}

/* The ExecStartPost= child: the same shape as the others, a different list. */
struct hs_service *service_by_start_post_pid(struct hs_supervisor *sup,
                                             pid_t pid)
{
    size_t i;

    for (i = 0; i < sup->count; i++) {
        struct hs_service *svc = sup->services[i];

        if (svc->start_post_pid > 0 && svc->start_post_pid == pid)
            return svc;
    }
    return NULL;
}
