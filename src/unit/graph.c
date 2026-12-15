/*
 * Dependency graph. See include/helmsman/graph.h for why this exists.
 *
 * Sizes here are bounded by the number of unit files (tens, not thousands), so
 * the linear scans are deliberate: a hash table would be more code to test for
 * no measurable gain, and every loop in this file is trivially reasoned about.
 */
#include "helmsman/compat.h"
#include "helmsman/graph.h"
#include "helmsman/str.h"

#include "core/alloc.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct hs_graph_edge {
    size_t from;
    size_t to;
    enum hs_edge_kind kind;
};

struct hs_graph {
    char **names;
    size_t count;
    size_t cap;
    struct hs_graph_edge *edges;
    size_t edge_count;
    size_t edge_cap;
};

static bool name_ok(const char *name)
{
    size_t len;

    if (!name || name[0] == '\0')
        return false;
    if (name[0] == '.' || name[0] == '@')
        return false;
    len = strlen(name);
    if (len >= HS_GRAPH_NAME_MAX)
        return false;
    return strchr(name, '/') == NULL;
}

int hs_graph_new(struct hs_graph **out)
{
    struct hs_graph *g;

    if (!out)
        return -EINVAL;
    g = hs_alloc(sizeof(*g));
    if (!g)
        return -ENOMEM;
    *out = g;
    return 0;
}

void hs_graph_free(struct hs_graph *g)
{
    size_t i;

    if (!g)
        return;
    for (i = 0; i < g->count; i++)
        free(g->names[i]);
    free(g->names);
    free(g->edges);
    free(g);
}

long hs_graph_find(const struct hs_graph *g, const char *name)
{
    size_t i;

    if (!g || !name)
        return -1;
    for (i = 0; i < g->count; i++) {
        if (strcmp(g->names[i], name) == 0)
            return (long)i;
    }
    return -1;
}

long hs_graph_intern(struct hs_graph *g, const char *name)
{
    long found;
    char *copy;

    if (!g || !name_ok(name))
        return -1;
    found = hs_graph_find(g, name);
    if (found >= 0)
        return found;
    if (g->count == g->cap) {
        size_t cap = g->cap ? g->cap * 2 : 8;
        char **grown = hs_alloc(cap * sizeof(*grown));

        if (!grown) {
            errno = ENOMEM;
            return -1;
        }
        if (g->count)
            memcpy(grown, g->names, g->count * sizeof(*grown));
        free(g->names);
        g->names = grown;
        g->cap = cap;
    }
    copy = hs_strdup(name);
    if (!copy) {
        errno = ENOMEM;
        return -1;
    }
    g->names[g->count] = copy;
    return (long)g->count++;
}

size_t hs_graph_count(const struct hs_graph *g)
{
    return g ? g->count : 0;
}

const char *hs_graph_name(const struct hs_graph *g, size_t index)
{
    if (!g || index >= g->count)
        return NULL;
    return g->names[index];
}

int hs_graph_add_edge(struct hs_graph *g, size_t from, size_t to,
                      enum hs_edge_kind kind)
{
    size_t i;

    if (!g || from >= g->count || to >= g->count)
        return -EINVAL;
    if (from == to)
        return -EINVAL; /* a unit cannot come before itself */
    for (i = 0; i < g->edge_count; i++) {
        const struct hs_graph_edge *e = &g->edges[i];

        if (e->from == from && e->to == to && e->kind == kind)
            return 0; /* repeated declaration, said twice, meant once */
    }
    if (g->edge_count == g->edge_cap) {
        size_t cap = g->edge_cap ? g->edge_cap * 2 : 16;
        struct hs_graph_edge *grown = hs_alloc(cap * sizeof(*grown));

        if (!grown)
            return -ENOMEM;
        if (g->edge_count)
            memcpy(grown, g->edges, g->edge_count * sizeof(*grown));
        free(g->edges);
        g->edges = grown;
        g->edge_cap = cap;
    }
    g->edges[g->edge_count].from = from;
    g->edges[g->edge_count].to = to;
    g->edges[g->edge_count].kind = kind;
    g->edge_count++;
    return 0;
}

size_t hs_graph_edge_count(const struct hs_graph *g)
{
    return g ? g->edge_count : 0;
}

int hs_graph_edge_at(const struct hs_graph *g, size_t index, size_t *from,
                     size_t *to, enum hs_edge_kind *kind)
{
    if (!g || index >= g->edge_count)
        return -EINVAL;
    if (from)
        *from = g->edges[index].from;
    if (to)
        *to = g->edges[index].to;
    if (kind)
        *kind = g->edges[index].kind;
    return 0;
}

const char *hs_graph_edge_kind_name(enum hs_edge_kind kind)
{
    switch (kind) {
    case HS_EDGE_ORDER:
        return "order";
    case HS_EDGE_HARD:
        return "requires";
    case HS_EDGE_MILESTONE:
        return "milestone";
    case HS_EDGE_SOFT:
        return "wants";
    }
    return "?";
}

/*
 * Kahn's algorithm. `deg` is consumed (it is the caller's scratch), `queue` and
 * `order` are caller-supplied arrays of `count` entries. Returns the number of
 * nodes placed; fewer than count means a cycle.
 */
/*
 * `queue` is as long as the graph has nodes, and that is exactly enough: a node
 * enters it once, at the moment its in-degree reaches zero, and each incoming
 * edge decrements that count once. The two guards below state that invariant
 * instead of relying on it -- an optimization that enqueued a node early would
 * otherwise write past the end of a heap buffer, which is the kind of defect
 * that shows up as a corrupted order rather than as a crash.
 */
static size_t kahn(const struct hs_graph *g, size_t *deg, size_t *queue,
                   size_t *order)
{
    size_t head = 0;
    size_t tail = 0;
    size_t placed = 0;
    size_t i;

    for (i = 0; i < g->count; i++) {
        if (deg[i] == 0 && tail < g->count)
            queue[tail++] = i;
    }
    while (head < tail) {
        size_t v = queue[head++];

        order[placed++] = v;
        for (i = 0; i < g->edge_count; i++) {
            const struct hs_graph_edge *e = &g->edges[i];

            if (e->from != v)
                continue;
            if (--deg[e->to] == 0 && tail < g->count)
                queue[tail++] = e->to;
        }
    }
    return placed;
}

static void count_indegree(const struct hs_graph *g, size_t *deg)
{
    size_t i;

    for (i = 0; i < g->count; i++)
        deg[i] = 0;
    for (i = 0; i < g->edge_count; i++)
        deg[g->edges[i].to]++;
}

int hs_graph_toposort(const struct hs_graph *g, size_t *order, size_t cap)
{
    size_t *deg;
    size_t *queue;
    size_t placed;
    int rc;

    if (!g || !order || cap < g->count)
        return -EINVAL;
    if (g->count == 0)
        return 0;
    deg = hs_alloc(g->count * sizeof(*deg));
    queue = hs_alloc(g->count * sizeof(*queue));
    if (!deg || !queue) {
        free(deg);
        free(queue);
        return -ENOMEM;
    }
    count_indegree(g, deg);
    placed = kahn(g, deg, queue, order);
    free(deg);
    free(queue);
    rc = placed == g->count ? (int)placed : -ELOOP;
    return rc;
}

int hs_graph_check_cycle(const struct hs_graph *g, char *buf, size_t cap)
{
    size_t *deg;
    size_t *queue;
    size_t *order;
    size_t placed;
    size_t i;
    size_t used = 0;

    if (!g)
        return -EINVAL;
    if (g->count == 0)
        return 0;
    deg = hs_alloc(g->count * sizeof(*deg));
    queue = hs_alloc(g->count * sizeof(*queue));
    order = hs_alloc(g->count * sizeof(*order));
    if (!deg || !queue || !order) {
        free(deg);
        free(queue);
        free(order);
        return -ENOMEM;
    }
    count_indegree(g, deg);
    placed = kahn(g, deg, queue, order);
    if (placed == g->count) {
        if (buf && cap > 0)
            buf[0] = '\0';
        free(deg);
        free(queue);
        free(order);
        return 0;
    }
    if (buf && cap > 0) {
        buf[0] = '\0';
        /* Everything still holding an edge is part of the cycle or downstream
         * of it; naming them is enough for the author to find the loop. */
        for (i = 0; i < g->count && used + 1 < cap; i++) {
            int n;

            if (deg[i] == 0)
                continue;
            n = snprintf(buf + used, cap - used, "%s%s", used ? ", " : "",
                         g->names[i]);
            if (n < 0)
                break;
            used += (size_t)n;
        }
    }
    free(deg);
    free(queue);
    free(order);
    return -ELOOP;
}
