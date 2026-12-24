/*
 * loopstruct.c - see loopstruct.h.  The solver mirrors
 * LoopStructure.build: an interval DP whose cost is the pair
 * (stored leaves, repeat nodes), with equal source spans sharing
 * one solution through the interned-symbol signature table, and
 * the distinct-symbol repeated-body shortcut.
 */
#include "loopstruct.h"

#include <stdio.h>
#include <string.h>

#include "csvw.h"

static LSNode *node_new(int start, int end, LSNode **children,
                        size_t n_children, int repeats)
{
    LSNode *node = (LSNode *)xmalloc(sizeof *node);
    node->start = start;
    node->end = end;
    node->repeats = repeats;
    node->children = children;
    node->n_children = n_children;
    return node;
}

static LSNode *node_clone_shifted(const LSNode *node, int offset)
{
    LSNode **children = NULL;
    size_t i;
    if (node->n_children) {
        children = (LSNode **)xmalloc(node->n_children * sizeof *children);
        for (i = 0; i < node->n_children; i++)
            children[i] = node_clone_shifted(node->children[i], offset);
    }
    return node_new(node->start + offset, node->end + offset, children,
                    node->n_children, node->repeats);
}

static void node_free(LSNode *node)
{
    size_t i;
    if (!node)
        return;
    for (i = 0; i < node->n_children; i++)
        node_free(node->children[i]);
    free(node->children);
    free(node);
}

/* ---------------------------------------------------------------- */
/* candidates()                                                      */
/* ---------------------------------------------------------------- */

static void catalog_push(LoopStruct *ls, size_t start, int width,
                         int max_repeats)
{
    LSRepeat *rows = ls->catalog[start];
    size_t n = ls->catalog_n[start];
    rows = (LSRepeat *)xrealloc(rows, (n + 1) * sizeof *rows);
    rows[n].width = width;
    rows[n].max_repeats = max_repeats;
    ls->catalog[start] = rows;
    ls->catalog_n[start] = n + 1;
}

/* ---------------------------------------------------------------- */
/* solve() with span-signature reuse                                 */
/* ---------------------------------------------------------------- */

typedef struct {
    char *signature;         /* bytes of the interned symbol span */
    size_t sig_len;
    int origin;
    LSNode **nodes;
    size_t n_nodes;
    long cost0, cost1;
} SpanEntry;

typedef struct {
    const unsigned int *codes;
    size_t n;
    LoopStruct *ls;
    SpanEntry *spans;
    size_t n_spans, cap_spans;
} Solver;

static LSNode **nodes_clone_shifted(LSNode *const *nodes, size_t n,
                                    int offset)
{
    LSNode **out = NULL;
    size_t i;
    if (n) {
        out = (LSNode **)xmalloc(n * sizeof *out);
        for (i = 0; i < n; i++)
            out[i] = node_clone_shifted(nodes[i], offset);
    }
    return out;
}

static void solve_rec(Solver *s, int lo, int hi, LSNode ***out_nodes,
                      size_t *out_n, long *out_cost0, long *out_cost1);

static void solve_cached(Solver *s, int lo, int hi, LSNode ***out_nodes,
                         size_t *out_n, long *out_cost0, long *out_cost1)
{
    size_t sig_len = (size_t)(hi - lo) * sizeof(unsigned int);
    const char *signature = (const char *)(s->codes + lo);
    size_t i;
    for (i = 0; i < s->n_spans; i++) {
        SpanEntry *entry = &s->spans[i];
        if (entry->sig_len == sig_len
            && (sig_len == 0 || memcmp(entry->signature, signature,
                                       sig_len) == 0)) {
            *out_nodes = nodes_clone_shifted(entry->nodes, entry->n_nodes,
                                             lo - entry->origin);
            *out_n = entry->n_nodes;
            *out_cost0 = entry->cost0;
            *out_cost1 = entry->cost1;
            return;
        }
    }
    solve_rec(s, lo, hi, out_nodes, out_n, out_cost0, out_cost1);
    if (s->n_spans == s->cap_spans) {
        s->cap_spans = s->cap_spans ? s->cap_spans * 2 : 64;
        s->spans = (SpanEntry *)xrealloc(s->spans,
                                         s->cap_spans * sizeof *s->spans);
    }
    {
        SpanEntry *entry = &s->spans[s->n_spans++];
        entry->signature = (char *)xmalloc(sig_len ? sig_len : 1);
        if (sig_len)
            memcpy(entry->signature, signature, sig_len);
        entry->sig_len = sig_len;
        entry->origin = lo;
        entry->nodes = nodes_clone_shifted(*out_nodes, *out_n, 0);
        entry->n_nodes = *out_n;
        entry->cost0 = *out_cost0;
        entry->cost1 = *out_cost1;
    }
}

static void solve_rec(Solver *s, int lo, int hi, LSNode ***out_nodes,
                      size_t *out_n, long *out_cost0, long *out_cost1)
{
    size_t i;
    if (lo == hi) {
        *out_nodes = NULL;
        *out_n = 0;
        *out_cost0 = 0;
        *out_cost1 = 0;
        return;
    }
    /* Distinct-symbol repeated body shortcut. */
    for (i = 0; i < s->ls->catalog_n[lo]; i++) {
        const LSRepeat *repeat = &s->ls->catalog[lo][i];
        int end = lo + repeat->width * repeat->max_repeats;
        if (end >= hi && (hi - lo) % repeat->width == 0) {
            int count = (hi - lo) / repeat->width;
            if (count > 1) {
                int distinct = 1;
                int a, b;
                for (a = lo; a < lo + repeat->width && distinct; a++)
                    for (b = a + 1; b < lo + repeat->width; b++)
                        if (s->codes[a] == s->codes[b])
                            distinct = 0;
                if (distinct) {
                    LSNode **children =
                        (LSNode **)xmalloc((size_t)repeat->width
                                           * sizeof *children);
                    int k;
                    LSNode **result;
                    for (k = 0; k < repeat->width; k++)
                        children[k] = node_new(lo + k, lo + k + 1,
                                               NULL, 0, 1);
                    result = (LSNode **)xmalloc(sizeof *result);
                    result[0] = node_new(lo, hi, children,
                                         (size_t)repeat->width, count);
                    *out_nodes = result;
                    *out_n = 1;
                    *out_cost0 = repeat->width;
                    *out_cost1 = 1;
                    return;
                }
            }
        }
    }
    {
        int span = hi - lo;
        long *cost0 = (long *)xmalloc((size_t)(span + 1) * sizeof(long));
        long *cost1 = (long *)xmalloc((size_t)(span + 1) * sizeof(long));
        LSNode **choice_node =
            (LSNode **)xmalloc((size_t)(span + 1) * sizeof(LSNode *));
        int *choice_stop = (int *)xmalloc((size_t)(span + 1) * sizeof(int));
        int start;
        cost0[span] = 0;
        cost1[span] = 0;
        choice_node[span] = NULL;
        choice_stop[span] = hi;
        for (start = hi - 1; start >= lo; start--) {
            int si = start - lo;
            cost0[si] = cost0[si + 1] + 1;
            cost1[si] = cost1[si + 1];
            choice_node[si] = node_new(start, start + 1, NULL, 0, 1);
            choice_stop[si] = start + 1;
            for (i = 0; i < s->ls->catalog_n[start]; i++) {
                const LSRepeat *repeat = &s->ls->catalog[start][i];
                int maximum = repeat->max_repeats;
                int count;
                LSNode **body = NULL;
                size_t n_body = 0;
                long body0 = 0, body1 = 0;
                if ((hi - start) / repeat->width < maximum)
                    maximum = (hi - start) / repeat->width;
                if (maximum < 2)
                    continue;
                solve_cached(s, start, start + repeat->width, &body,
                             &n_body, &body0, &body1);
                for (count = 2; count <= maximum; count++) {
                    int stop = start + repeat->width * count;
                    int ti = stop - lo;
                    long c0 = body0 + cost0[ti];
                    long c1 = body1 + cost1[ti] + 1;
                    if (c0 < cost0[si] || (c0 == cost0[si] && c1 < cost1[si])) {
                        LSNode **body_copy =
                            nodes_clone_shifted(body, n_body, 0);
                        node_free(choice_node[si]);
                        cost0[si] = c0;
                        cost1[si] = c1;
                        choice_node[si] = node_new(start, stop, body_copy,
                                                   n_body, count);
                        choice_stop[si] = stop;
                    }
                }
                {
                    size_t k;
                    for (k = 0; k < n_body; k++)
                        node_free(body[k]);
                }
                free(body);
            }
        }
        {
            LSNode **result = NULL;
            size_t n_result = 0, cap_result = 0;
            int at = lo;
            while (at < hi) {
                int si = at - lo;
                if (n_result == cap_result) {
                    cap_result = cap_result ? cap_result * 2 : 8;
                    result = (LSNode **)xrealloc(
                        result, cap_result * sizeof *result);
                }
                result[n_result++] = choice_node[si];
                at = choice_stop[si];
            }
            /* Unchosen choice nodes are discarded. */
            for (start = lo; start < hi; start++) {
                int si = start - lo;
                int used = 0;
                size_t k;
                for (k = 0; k < n_result; k++)
                    if (result[k] == choice_node[si])
                        used = 1;
                if (!used)
                    node_free(choice_node[si]);
            }
            *out_nodes = result;
            *out_n = n_result;
            *out_cost0 = cost0[0];
            *out_cost1 = cost1[0];
        }
        free(cost0);
        free(cost1);
        free(choice_node);
        free(choice_stop);
    }
}

int ls_build(const Key *const *keys, size_t n, LoopStruct *out)
{
    KeyIntern intern;
    unsigned int *codes;
    size_t i;
    int width;
    Solver solver;

    memset(out, 0, sizeof *out);
    out->n = n;
    out->catalog = (LSRepeat **)calloc(n ? n : 1, sizeof(LSRepeat *));
    out->catalog_n = (size_t *)calloc(n ? n : 1, sizeof(size_t));
    intern_init(&intern);
    codes = (unsigned int *)xmalloc((n ? n : 1) * sizeof *codes);
    for (i = 0; i < n; i++)
        codes[i] = (unsigned int)intern_put(&intern, keys[i]);
    intern_free(&intern);
    for (width = 1; width <= (int)(n / 2); width++) {
        long common = 0;
        long start;
        for (start = (long)n - width - 1; start >= 0; start--) {
            common = (codes[start] == codes[start + width])
                ? common + 1 : 0;
            if (common >= width)
                catalog_push(out, (size_t)start, width,
                             (int)(1 + common / width));
        }
    }
    memset(&solver, 0, sizeof solver);
    solver.codes = codes;
    solver.n = n;
    solver.ls = out;
    {
        LSNode **tree = NULL;
        size_t n_tree = 0;
        long c0, c1;
        solve_cached(&solver, 0, (int)n, &tree, &n_tree, &c0, &c1);
        out->tree = tree;
        out->n_tree = n_tree;
    }
    for (i = 0; i < solver.n_spans; i++) {
        size_t k;
        free(solver.spans[i].signature);
        for (k = 0; k < solver.spans[i].n_nodes; k++)
            node_free(solver.spans[i].nodes[k]);
        free(solver.spans[i].nodes);
    }
    free(solver.spans);
    free(codes);
    return 0;
}

void ls_free(LoopStruct *ls)
{
    size_t i;
    if (!ls)
        return;
    for (i = 0; i < ls->n; i++)
        free(ls->catalog[i]);
    free(ls->catalog);
    free(ls->catalog_n);
    for (i = 0; i < ls->n_tree; i++)
        node_free(ls->tree[i]);
    free(ls->tree);
    memset(ls, 0, sizeof *ls);
}

/* ---------------------------------------------------------------- */
/* dump()                                                            */
/* ---------------------------------------------------------------- */

typedef struct {
    long long id, pattern_id, parent, depth, start, end, width, repeats;
} Marker;

static void visit_dump(const LoopStruct *ls, const Key *const *keys,
                       KeyIntern *patterns, LSNode *const *nodes,
                       size_t n_nodes, long long parent, long long depth,
                       Marker **markers, size_t *n_markers,
                       size_t *cap_markers)
{
    size_t i;
    for (i = 0; i < n_nodes; i++) {
        const LSNode *node = nodes[i];
        Key *signature;
        Key **items;
        size_t k, width;
        long long identity;
        if (!node->n_children)
            continue;
        width = (size_t)(node->end - node->start) / (size_t)node->repeats;
        items = (Key **)xmalloc(width * sizeof *items);
        for (k = 0; k < width; k++)
            items[k] = key_clone(keys[node->start + (int)k]);
        signature = key_tup(items, width);
        {
            size_t pid = intern_put(patterns, signature);
            key_free(signature);
            identity = (long long)*n_markers;
            if (*n_markers == *cap_markers) {
                *cap_markers = *cap_markers ? *cap_markers * 2 : 16;
                *markers = (Marker *)xrealloc(*markers,
                                              *cap_markers * sizeof **markers);
            }
            (*markers)[*n_markers].id = identity;
            (*markers)[*n_markers].pattern_id = (long long)pid;
            (*markers)[*n_markers].parent = parent;
            (*markers)[*n_markers].depth = depth;
            (*markers)[*n_markers].start = node->start;
            (*markers)[*n_markers].end = node->end;
            (*markers)[*n_markers].width = (long long)width;
            (*markers)[*n_markers].repeats = node->repeats;
            (*n_markers)++;
        }
        visit_dump(ls, keys, patterns, node->children, node->n_children,
                   identity, depth + 1, markers, n_markers, cap_markers);
    }
}

int ls_dump(const LoopStruct *ls, const Key *const *keys,
            const char *prefix)
{
    char path[1200];
    FILE *fp;
    size_t i, k;
    KeyIntern patterns;
    Marker *markers = NULL;
    size_t n_markers = 0, cap_markers = 0;

    snprintf(path, sizeof path, "%s.repeat_candidates.csv", prefix);
    fp = fopen(path, "wb");
    if (!fp)
        return -1;
    csvw_field(fp, "start_unit", 1);
    csvw_field(fp, "body_units", 0);
    csvw_field(fp, "min_repeats", 0);
    csvw_field(fp, "max_repeats", 0);
    csvw_field(fp, "max_end_unit", 0);
    csvw_endl(fp);
    for (i = 0; i < ls->n; i++) {
        for (k = 0; k < ls->catalog_n[i]; k++) {
            const LSRepeat *r = &ls->catalog[i][k];
            csvw_int(fp, (long long)i, 1);
            csvw_int(fp, r->width, 0);
            csvw_int(fp, 2, 0);
            csvw_int(fp, r->max_repeats, 0);
            csvw_int(fp, (long long)i + (long long)r->width * r->max_repeats,
                     0);
            csvw_endl(fp);
        }
    }
    fclose(fp);

    intern_init(&patterns);
    visit_dump(ls, keys, &patterns, ls->tree, ls->n_tree, -1, 1,
               &markers, &n_markers, &cap_markers);
    intern_free(&patterns);
    snprintf(path, sizeof path, "%s.loop_structure.csv", prefix);
    fp = fopen(path, "wb");
    if (!fp) {
        free(markers);
        return -1;
    }
    csvw_field(fp, "marker_id", 1);
    csvw_field(fp, "pattern_id", 0);
    csvw_field(fp, "parent_marker_id", 0);
    csvw_field(fp, "depth", 0);
    csvw_field(fp, "start_unit", 0);
    csvw_field(fp, "end_unit", 0);
    csvw_field(fp, "body_units", 0);
    csvw_field(fp, "repeats", 0);
    csvw_endl(fp);
    for (i = 0; i < n_markers; i++) {
        const Marker *m = &markers[i];
        csvw_int(fp, m->id, 1);
        csvw_int(fp, m->pattern_id, 0);
        if (m->parent < 0)
            csvw_field(fp, "", 0);
        else
            csvw_int(fp, m->parent, 0);
        csvw_int(fp, m->depth, 0);
        csvw_int(fp, m->start, 0);
        csvw_int(fp, m->end, 0);
        csvw_int(fp, m->width, 0);
        csvw_int(fp, m->repeats, 0);
        csvw_endl(fp);
    }
    fclose(fp);
    free(markers);
    return 0;
}
