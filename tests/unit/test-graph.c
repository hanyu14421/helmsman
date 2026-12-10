/*
 * The dependency graph on its own: interning, edge folding, topological order,
 * cycle reporting, allocation failure.
 */
#include "helmsman/compat.h"
#include "helmsman/graph.h"

#include "framework/hs_test.h"
#include "framework/fault.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>

static void test_intern(void)
{
    struct hs_graph *g;

    HS_EQ_ERR(hs_graph_new(&g), 0);
    HS_EQ_I64(hs_graph_intern(g, "a"), 0);
    HS_EQ_I64(hs_graph_intern(g, "b"), 1);
    /* Interning the same name twice must not create a second node: otherwise
     * every dependency edge would silently point at a fresh node. */
    HS_EQ_I64(hs_graph_intern(g, "a"), 0);
    HS_EQ_U64(hs_graph_count(g), 2);
    HS_EQ_I64(hs_graph_find(g, "b"), 1);
    HS_EQ_I64(hs_graph_find(g, "c"), -1);
    HS_EQ_STR(hs_graph_name(g, 1), "b");
    HS_EQ_PTR(hs_graph_name(g, 7), NULL);
    hs_graph_free(g);
}

static void test_rejects_bad_names(void)
{
    struct hs_graph *g;
    char long_name[HS_GRAPH_NAME_MAX + 8];

    HS_EQ_ERR(hs_graph_new(&g), 0);
    HS_EQ_I64(hs_graph_intern(g, ""), -1);
    HS_EQ_I64(hs_graph_intern(g, ".hidden"), -1);
    HS_EQ_I64(hs_graph_intern(g, "@flag"), -1);
    HS_EQ_I64(hs_graph_intern(g, "a/b"), -1);
    (void)memset(long_name, 'x', sizeof(long_name) - 1);
    long_name[sizeof(long_name) - 1] = '\0';
    HS_EQ_I64(hs_graph_intern(g, long_name), -1);
    HS_EQ_U64(hs_graph_count(g), 0);
    hs_graph_free(g);
}

static void test_edges_fold(void)
{
    struct hs_graph *g;

    HS_EQ_ERR(hs_graph_new(&g), 0);
    (void)hs_graph_intern(g, "a");
    (void)hs_graph_intern(g, "b");
    HS_EQ_ERR(hs_graph_add_edge(g, 0, 1, HS_EDGE_HARD), 0);
    HS_EQ_ERR(hs_graph_add_edge(g, 0, 1, HS_EDGE_HARD), 0); /* said twice */
    HS_EQ_U64(hs_graph_edge_count(g), 1);
    /* Same pair, different meaning: two edges, deliberately. */
    HS_EQ_ERR(hs_graph_add_edge(g, 0, 1, HS_EDGE_ORDER), 0);
    HS_EQ_U64(hs_graph_edge_count(g), 2);
    HS_EQ_ERR(hs_graph_add_edge(g, 1, 1, HS_EDGE_HARD), EINVAL);
    HS_EQ_ERR(hs_graph_add_edge(g, 0, 9, HS_EDGE_HARD), EINVAL);
    hs_graph_free(g);
}

static void test_toposort(void)
{
    struct hs_graph *g;
    size_t order[8];
    int n;

    /* c <- b <- a, plus d independent. */
    HS_EQ_ERR(hs_graph_new(&g), 0);
    (void)hs_graph_intern(g, "a");
    (void)hs_graph_intern(g, "b");
    (void)hs_graph_intern(g, "c");
    (void)hs_graph_intern(g, "d");
    HS_EQ_ERR(hs_graph_add_edge(g, 1, 0, HS_EDGE_HARD), 0);
    HS_EQ_ERR(hs_graph_add_edge(g, 2, 1, HS_EDGE_SOFT), 0);
    n = hs_graph_toposort(g, order, HS_ARRAY_LEN(order));
    HS_EQ_I64(n, 4);
    /* Every edge must point forward in the result, whatever the order is. */
    {
        size_t pos[4];
        size_t i;

        for (i = 0; i < 4; i++)
            pos[order[i]] = i;
        HS_CHECK(pos[1] < pos[0]);
        HS_CHECK(pos[2] < pos[1]);
    }
    HS_EQ_ERR(hs_graph_toposort(g, order, 2), EINVAL);
    hs_graph_free(g);
}

static void test_cycle_is_reported(void)
{
    struct hs_graph *g;
    char buf[64];
    size_t order[8];

    HS_EQ_ERR(hs_graph_new(&g), 0);
    (void)hs_graph_intern(g, "one");
    (void)hs_graph_intern(g, "two");
    (void)hs_graph_intern(g, "free");
    HS_EQ_ERR(hs_graph_add_edge(g, 0, 1, HS_EDGE_HARD), 0);
    HS_EQ_ERR(hs_graph_add_edge(g, 1, 0, HS_EDGE_ORDER), 0);
    HS_EQ_ERR(hs_graph_check_cycle(g, buf, sizeof(buf)), ELOOP);
    HS_CHECK(strstr(buf, "one") != NULL);
    HS_CHECK(strstr(buf, "two") != NULL);
    HS_EQ_I64(hs_graph_toposort(g, order, HS_ARRAY_LEN(order)), -ELOOP);
    hs_graph_free(g);

    /* Acyclic: no report. */
    HS_EQ_ERR(hs_graph_new(&g), 0);
    (void)hs_graph_intern(g, "one");
    (void)hs_graph_intern(g, "two");
    HS_EQ_ERR(hs_graph_add_edge(g, 0, 1, HS_EDGE_HARD), 0);
    HS_EQ_ERR(hs_graph_check_cycle(g, buf, sizeof(buf)), 0);
    HS_EQ_STR(buf, "");
    hs_graph_free(g);
}

static void test_empty_graph(void)
{
    struct hs_graph *g;
    char buf[8];
    size_t order[1];

    HS_EQ_ERR(hs_graph_new(&g), 0);
    HS_EQ_I64(hs_graph_check_cycle(g, buf, sizeof(buf)), 0);
    HS_EQ_I64(hs_graph_toposort(g, order, 1), 0);
    hs_graph_free(g);
}

static void test_allocation_failure(void)
{
    struct hs_graph *g;
    size_t big[4];

    hs_fault_fail_calloc_on(1);
    HS_EQ_ERR(hs_graph_new(&g), ENOMEM);
    hs_fault_disarm();

    HS_EQ_ERR(hs_graph_new(&g), 0);
    hs_fault_fail_all_calloc(true);
    HS_EQ_I64(hs_graph_intern(g, "a"), -1);
    HS_EQ_I64(hs_graph_intern(g, "a"), -1); /* still failing, still clean */
    hs_fault_disarm();
    HS_EQ_I64(hs_graph_intern(g, "a"), 0);
    (void)hs_graph_intern(g, "b");
    hs_fault_fail_calloc_on(1);
    HS_EQ_ERR(hs_graph_add_edge(g, 0, 1, HS_EDGE_HARD), ENOMEM);
    hs_fault_disarm();
    HS_EQ_ERR(hs_graph_add_edge(g, 0, 1, HS_EDGE_HARD), 0);
    hs_fault_fail_calloc_on(1);
    HS_EQ_ERR(hs_graph_toposort(g, big, HS_ARRAY_LEN(big)), ENOMEM);
    hs_fault_disarm();
    hs_graph_free(g);
}

/* Every entry point tolerates a NULL it can name, and says which argument was
 * wrong instead of dying on it. */
static void test_guards(void)
{
    struct hs_graph *g;
    size_t order[2];
    size_t from = 99;
    size_t to = 99;
    enum hs_edge_kind kind = HS_EDGE_HARD;
    char buf[8];

    HS_EQ_ERR(hs_graph_new(NULL), EINVAL);
    hs_graph_free(NULL);
    HS_EQ_I64(hs_graph_find(NULL, "a"), -1);
    HS_EQ_PTR(hs_graph_name(NULL, 0), NULL);
    HS_EQ_I64(hs_graph_intern(NULL, "a"), -1);
    HS_EQ_U64(hs_graph_edge_count(NULL), 0);
    HS_EQ_ERR(hs_graph_edge_at(NULL, 0, &from, &to, &kind), EINVAL);
    HS_EQ_ERR(hs_graph_toposort(NULL, order, 2), EINVAL);
    HS_EQ_ERR(hs_graph_check_cycle(NULL, buf, sizeof(buf)), EINVAL);

    HS_EQ_ERR(hs_graph_new(&g), 0);
    HS_EQ_I64(hs_graph_find(g, NULL), -1);
    HS_EQ_I64(hs_graph_intern(g, NULL), -1);
    HS_EQ_I64(hs_graph_edge_at(g, 0, &from, &to, &kind), -EINVAL);
    HS_EQ_ERR(hs_graph_toposort(g, NULL, 2), EINVAL);
    HS_EQ_ERR(hs_graph_add_edge(g, 0, 1, HS_EDGE_HARD), EINVAL);
    HS_EQ_U64(hs_graph_count(g), 0);
    /* An empty report buffer is allowed; the caller only wants the verdict. */
    HS_EQ_I64(hs_graph_check_cycle(g, NULL, 0), 0);
    hs_graph_free(g);

    /* A cycle reported into a one-byte buffer still terminates the string. */
    HS_EQ_ERR(hs_graph_new(&g), 0);
    (void)hs_graph_intern(g, "a");
    (void)hs_graph_intern(g, "b");
    HS_EQ_ERR(hs_graph_add_edge(g, 0, 1, HS_EDGE_HARD), 0);
    HS_EQ_ERR(hs_graph_add_edge(g, 1, 0, HS_EDGE_HARD), 0);
    buf[0] = 'x';
    HS_EQ_ERR(hs_graph_check_cycle(g, buf, 1), ELOOP);
    HS_EQ_STR(buf, "");
    hs_graph_free(g);
}

/* The four kinds keep their names, because the diagnostic and the design doc
 * both quote them. */
static void test_edge_kinds(void)
{
    static const struct {
        enum hs_edge_kind kind;
        const char *name;
    } kinds[] = {
        { HS_EDGE_ORDER, "order" },
        { HS_EDGE_HARD, "requires" },
        { HS_EDGE_MILESTONE, "milestone" },
        { HS_EDGE_SOFT, "wants" },
    };
    struct hs_graph *g;
    size_t i;

    HS_EQ_ERR(hs_graph_new(&g), 0);
    for (i = 0; i < HS_ARRAY_LEN(kinds); i++) {
        size_t from = 0;
        size_t to = 0;
        enum hs_edge_kind kind = HS_EDGE_ORDER;

        (void)hs_graph_intern(g, "hub");
        (void)hs_graph_intern(g, kinds[i].name);
        HS_EQ_ERR(hs_graph_add_edge(g, 0, i + 1, kinds[i].kind), 0);
        HS_EQ_U64(hs_graph_edge_count(g), i + 1);
        HS_EQ_ERR(hs_graph_edge_at(g, i, &from, &to, &kind), 0);
        HS_EQ_U64(from, 0);
        HS_EQ_U64(to, i + 1);
        HS_EQ_STR(hs_graph_edge_kind_name(kind), kinds[i].name);
        /* Optional out-parameters really are optional. */
        HS_EQ_ERR(hs_graph_edge_at(g, i, NULL, NULL, NULL), 0);
    }
    HS_EQ_STR(hs_graph_edge_kind_name((enum hs_edge_kind)99), "?");
    hs_graph_free(g);
}

int main(int argc, char **argv)
{
    static const struct hs_test_case cases[] = {
        { "intern", test_intern },
        { "rejects_bad_names", test_rejects_bad_names },
        { "edges_fold", test_edges_fold },
        { "toposort", test_toposort },
        { "cycle_is_reported", test_cycle_is_reported },
        { "empty_graph", test_empty_graph },
        { "allocation_failure", test_allocation_failure },
        { "guards", test_guards },
        { "edge_kinds", test_edge_kinds },
    };

    hs_fault_install();
    return hs_test_run(cases, HS_ARRAY_LEN(cases), argc, argv);
}
