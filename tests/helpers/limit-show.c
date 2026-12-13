/*
 * Print one resource limit as the kernel reports it: "soft hard", with
 * "unlimited" for RLIM_INFINITY. Used by the integration tests because the
 * shell's ulimit silently lacks half the resources (dash has no -u, busybox
 * no -e), and a test that cannot read a limit cannot claim it was set.
 */
#include "helmsman/compat.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>

#include <sys/resource.h>

struct named_limit {
    const char *name;
    int resource;
};

static void show(rlim_t v)
{
    if (v == RLIM_INFINITY)
        printf("unlimited");
    else
        printf("%llu", (unsigned long long)v);
}

int main(int argc, char **argv)
{
    static const struct named_limit limits[] = {
        { "NOFILE", RLIMIT_NOFILE },   { "NPROC", RLIMIT_NPROC },
        { "CORE", RLIMIT_CORE },       { "AS", RLIMIT_AS },
        { "MEMLOCK", RLIMIT_MEMLOCK }, { "STACK", RLIMIT_STACK },
    };
    size_t i;

    if (argc != 2) {
        fprintf(stderr, "usage: limit-show NOFILE|NPROC|CORE|AS|MEMLOCK|STACK\n");
        return 2;
    }
    for (i = 0; i < sizeof(limits) / sizeof(limits[0]); i++) {
        struct rlimit rl;

        if (strcmp(argv[1], limits[i].name) != 0)
            continue;
        if (getrlimit(limits[i].resource, &rl) != 0) {
            fprintf(stderr, "getrlimit: %s\n", strerror(errno));
            return 1;
        }
        show(rl.rlim_cur);
        printf(" ");
        show(rl.rlim_max);
        printf("\n");
        return 0;
    }
    fprintf(stderr, "unknown resource: %s\n", argv[1]);
    return 2;
}
