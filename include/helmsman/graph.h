/*
 * The dependency graph: names and the edges between them, nothing else.
 *
 * This layer knows no services, no processes and no configs. It exists so that
 * "does this pile of unit files form a sane order" can be answered and tested
 * without a supervisor, and so that PID 1 and the offline checker ask the very
 * same question of the very same code.
 *
 * Edge direction is always "from must be up before to". Gate=/Order=after  are
 * therefore the same edge with a different kind, and Order=before  is stored as the
 * reversed edge.
 */
#ifndef HELMSMAN_GRAPH_H
#define HELMSMAN_GRAPH_H

#include "helmsman/compat.h"

enum hs_edge_kind {
    HS_EDGE_ORDER = 0,  /* Order=after  / Order=before : ordering only, no dependency */
    HS_EDGE_HARD,       /* Gate=: start it, or do not start at all */
    HS_EDGE_MILESTONE,  /* Reach=: it must reach started once; later
                           failure does not affect us */
    HS_EDGE_SOFT,       /* Ask=: try it, ignore its failure */
};

#define HS_GRAPH_NAME_MAX 64

struct hs_graph;

int hs_graph_new(struct hs_graph **out);
void hs_graph_free(struct hs_graph *g);

/* Interns `name`, returning its index. -1 when the name is invalid or out of
 * memory (callers pass a single unit's worth of names, so this is not hot). */
long hs_graph_intern(struct hs_graph *g, const char *name);
long hs_graph_find(const struct hs_graph *g, const char *name);

size_t hs_graph_count(const struct hs_graph *g);
const char *hs_graph_name(const struct hs_graph *g, size_t index);

/* Duplicate edges are folded; a self edge is refused (-EINVAL). */
int hs_graph_add_edge(struct hs_graph *g, size_t from, size_t to,
                      enum hs_edge_kind kind);

size_t hs_graph_edge_count(const struct hs_graph *g);
int hs_graph_edge_at(const struct hs_graph *g, size_t index, size_t *from,
                     size_t *to, enum hs_edge_kind *kind);

/*
 * Topological order over every edge kind. `order` receives node indices,
 * starting nodes in index order so the result is stable. Returns the node
 * count, or -ELOOP when the graph has a cycle.
 */
int hs_graph_toposort(const struct hs_graph *g, size_t *order, size_t cap);

/*
 * 0 when acyclic; -ELOOP with the nodes that could not be ordered written to
 * `buf` (comma separated, so the message names the units, not just the fact).
 */
int hs_graph_check_cycle(const struct hs_graph *g, char *buf, size_t cap);

const char *hs_graph_edge_kind_name(enum hs_edge_kind kind);

#endif /* HELMSMAN_GRAPH_H */
