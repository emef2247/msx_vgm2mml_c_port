#include "loopplan.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "csvw.h"
#include "pyfmt.h"

/* ---- expanded_tokens ---- */

static void tok_push(char ***v, size_t *n, size_t *cap, char *tok)
{
    if (*n == *cap) {
        *cap = *cap ? *cap * 2 : 16;
        *v = (char **)xrealloc(*v, *cap * sizeof **v);
    }
    (*v)[(*n)++] = tok;
}

typedef struct {
    char **v;
    size_t n, cap;
} TokStack;

char **expanded_tokens(const char *text, size_t *out_n)
{
    TokStack *stack = NULL;
    size_t nstack = 0, capstack = 0;
    const char *p = text;
    char **result = NULL;
    size_t i, j;
    /* the implicit root level */
    capstack = 8;
    stack = (TokStack *)xmalloc(capstack * sizeof *stack);
    stack[0].v = NULL;
    stack[0].n = stack[0].cap = 0;
    nstack = 1;
    while (*p) {
        if (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') {
            p++;
            continue;
        }
        if (nstack == capstack) {
            capstack = capstack ? capstack * 2 : 8;
            stack = (TokStack *)xrealloc(stack, capstack * sizeof *stack);
        }
        if (*p == '[') {
            TokStack *top = &stack[nstack++];
            top->v = NULL;
            top->n = top->cap = 0;
            p++;
            continue;
        }
        if (*p == ']') {
            long count = 0;
            int has_digits = 0;
            TokStack *top, *parent;
            p++;
            while (*p >= '0' && *p <= '9') {
                count = count * 10 + (*p - '0');
                has_digits = 1;
                p++;
            }
            if (!has_digits)
                count = 2;
            if (nstack < 2 || count < 1 || count > 255)
                goto fail;
            top = &stack[nstack - 1];
            parent = &stack[nstack - 2];
            for (i = 0; i < (size_t)count; i++)
                for (j = 0; j < top->n; j++)
                    tok_push(&parent->v, &parent->n, &parent->cap,
                             xstrdup(top->v[j]));
            for (j = 0; j < top->n; j++)
                free(top->v[j]);
            free(top->v);
            nstack--;
            continue;
        }
        {
            const char *start = p;
            TokStack *top;
            while (*p && *p != ' ' && *p != '\t' && *p != '\n' &&
                   *p != '\r' && *p != '[' && *p != ']')
                p++;
            top = &stack[nstack - 1];
            tok_push(&top->v, &top->n, &top->cap, xstrndup(start, (size_t)(p - start)));
        }
    }
    if (nstack != 1)
        goto fail;
    result = stack[0].v;
    *out_n = stack[0].n;
    free(stack);
    if (!result)
        result = (char **)xmalloc(sizeof *result);  /* empty success */
    return result;
fail:
    for (i = 0; i < nstack; i++) {
        for (j = 0; j < stack[i].n; j++)
            free(stack[i].v[j]);
        free(stack[i].v);
    }
    free(stack);
    return NULL;
}

void tokens_free(char **tokens, size_t n)
{
    size_t i;
    for (i = 0; i < n; i++)
        free(tokens[i]);
    free(tokens);
}

/* ---- nodes ---- */

static LNode *node_new(long start, long end, LNode **children,
                       size_t nchildren, long repeats)
{
    LNode *node = (LNode *)xmalloc(sizeof *node);
    node->start = start;
    node->end = end;
    node->children = children;
    node->nchildren = nchildren;
    node->repeats = repeats;
    return node;
}

static LNode *node_leaf(long index)
{
    return node_new(index, index + 1, NULL, 0, 1);
}

static LNode *node_shifted(const LNode *node, long offset)
{
    LNode **children = NULL;
    size_t i;
    if (node->nchildren) {
        children = (LNode **)xmalloc(node->nchildren * sizeof *children);
        for (i = 0; i < node->nchildren; i++)
            children[i] = node_shifted(node->children[i], offset);
    }
    return node_new(node->start + offset, node->end + offset,
                    children, node->nchildren, node->repeats);
}

/* ---- span cache (reuse_content) ---- */

typedef struct {
    unsigned *sym;      /* owned span symbols */
    size_t n;
    long origin;
    LNode **nodes;
    size_t nnodes;
    long cost0, cost1;
    int used;
} SpanEntry;

typedef struct {
    const LoopStructure *owner;
    unsigned *sym;      /* full symbol array (borrowed) */
    SpanEntry *entries;
    size_t cap, count;
} SpanCache;

static unsigned long span_hash(const unsigned *sym, size_t n)
{
    unsigned long h = 1469598103934665603UL;
    size_t i;
    for (i = 0; i < n; i++) {
        h ^= sym[i] + 0x9e3779b9UL;
        h *= 1099511628211UL;
    }
    h ^= n;
    return h;
}

static void span_cache_init(SpanCache *cache, const unsigned *sym)
{
    cache->sym = (unsigned *)sym;
    cache->cap = 128;
    cache->count = 0;
    cache->entries = (SpanEntry *)xmalloc(cache->cap * sizeof *cache->entries);
    memset(cache->entries, 0, cache->cap * sizeof *cache->entries);
}

static SpanEntry *span_find(SpanCache *cache, const unsigned *sym, size_t n)
{
    size_t h = span_hash(sym, n) & (cache->cap - 1);
    while (cache->entries[h].used) {
        SpanEntry *e = &cache->entries[h];
        if (e->n == n && memcmp(e->sym, sym, n * sizeof *sym) == 0)
            return e;
        h = (h + 1) & (cache->cap - 1);
    }
    return NULL;
}

static void span_store(SpanCache *cache, const unsigned *sym, size_t n,
                       long origin, LNode **nodes, size_t nnodes,
                       long cost0, long cost1)
{
    size_t h;
    SpanEntry *e;
    if ((cache->count + 1) * 2 > cache->cap) {
        /* grow: reinsert */
        size_t ncap = cache->cap * 2, i;
        SpanEntry *ne = (SpanEntry *)xmalloc(ncap * sizeof *ne);
        memset(ne, 0, ncap * sizeof *ne);
        for (i = 0; i < cache->cap; i++) {
            size_t hh;
            if (!cache->entries[i].used)
                continue;
            hh = span_hash(cache->entries[i].sym, cache->entries[i].n) & (ncap - 1);
            while (ne[hh].used)
                hh = (hh + 1) & (ncap - 1);
            ne[hh] = cache->entries[i];
        }
        free(cache->entries);
        cache->entries = ne;
        cache->cap = ncap;
    }
    h = span_hash(sym, n) & (cache->cap - 1);
    while (cache->entries[h].used)
        h = (h + 1) & (cache->cap - 1);
    e = &cache->entries[h];
    e->used = 1;
    e->sym = (unsigned *)xmalloc((n ? n : 1) * sizeof *e->sym);
    memcpy(e->sym, sym, n * sizeof *e->sym);
    e->n = n;
    e->origin = origin;
    e->nodes = nodes;
    e->nnodes = nnodes;
    e->cost0 = cost0;
    e->cost1 = cost1;
    cache->count++;
}

/* ---- solve ---- */

typedef struct {
    const LoopStructure *ls;
    SpanCache *cache;
} Solver;

typedef struct {
    LNode **nodes;
    size_t n;
    long cost0, cost1;
} Solution;

static Solution solve_span(Solver *solver, long lo, long hi);

static Solution solve_compute(Solver *solver, long lo, long hi)
{
    const LoopStructure *ls = solver->ls;
    Solution result;
    size_t width_i;
    if (lo == hi) {
        result.nodes = NULL;
        result.n = 0;
        result.cost0 = 0;
        result.cost1 = 0;
        return result;
    }
    /* complete-repeat shortcut */
    for (width_i = 0; width_i < ls->catalog_n[lo]; width_i++) {
        const RepeatCand *repeat = &ls->catalog[lo][width_i];
        long end = lo + repeat->width * repeat->max_repeats;
        if (end >= hi && (hi - lo) % repeat->width == 0) {
            long count = (hi - lo) / repeat->width;
            if (count > 1) {
                /* all symbols in the body distinct? */
                char *seen = (char *)xmalloc(ls->n ? ls->n : 1);
                int distinct = 1;
                long i;
                memset(seen, 0, ls->n ? ls->n : 1);
                for (i = 0; i < repeat->width; i++) {
                    unsigned symbol = ls->sym[lo + i];
                    if (seen[symbol]) {
                        distinct = 0;
                        break;
                    }
                    seen[symbol] = 1;
                }
                free(seen);
                if (distinct) {
                    LNode **children = (LNode **)xmalloc(
                        (size_t)repeat->width * sizeof *children);
                    LNode **nodes = (LNode **)xmalloc(sizeof *nodes);
                    long i2;
                    for (i2 = 0; i2 < repeat->width; i2++)
                        children[i2] = node_leaf(lo + i2);
                    nodes[0] = node_new(lo, hi, children,
                                        (size_t)repeat->width, count);
                    result.nodes = nodes;
                    result.n = 1;
                    result.cost0 = repeat->width;
                    result.cost1 = 1;
                    return result;
                }
            }
        }
    }
    {
        long span = hi - lo, start;
        long *cost0 = (long *)xmalloc((size_t)(span + 1) * sizeof *cost0);
        long *cost1 = (long *)xmalloc((size_t)(span + 1) * sizeof *cost1);
        LNode **choice_node = (LNode **)xmalloc((size_t)(span + 1) * sizeof *choice_node);
        long *choice_next = (long *)xmalloc((size_t)(span + 1) * sizeof *choice_next);
        LNode ***choice_body = (LNode ***)xmalloc((size_t)(span + 1) * sizeof *choice_body);
        size_t *choice_nbody = (size_t *)xmalloc((size_t)(span + 1) * sizeof *choice_nbody);
        long *choice_repeats = (long *)xmalloc((size_t)(span + 1) * sizeof *choice_repeats);
        cost0[span] = 0;
        cost1[span] = 0;
        for (start = hi - 1; start >= lo; start--) {
            long si = start - lo;
            size_t ri;
            cost0[si] = cost0[si + 1] + 1;
            cost1[si] = cost1[si + 1];
            choice_node[si] = node_leaf(start);
            choice_next[si] = start + 1;
            choice_body[si] = NULL;
            choice_nbody[si] = 0;
            choice_repeats[si] = 1;
            for (ri = 0; ri < ls->catalog_n[start]; ri++) {
                const RepeatCand *repeat = &ls->catalog[start][ri];
                long maximum = repeat->max_repeats;
                long by_span = (hi - start) / repeat->width;
                long count;
                Solution body;
                if (by_span < maximum)
                    maximum = by_span;
                if (maximum < 2)
                    continue;
                body = solve_span(solver, start, start + repeat->width);
                for (count = 2; count <= maximum; count++) {
                    long stop = start + repeat->width * count;
                    long ti = stop - lo;
                    long c0 = body.cost0 + cost0[ti];
                    long c1 = body.cost1 + cost1[ti] + 1;
                    if (c0 < cost0[si] || (c0 == cost0[si] && c1 < cost1[si])) {
                        cost0[si] = c0;
                        cost1[si] = c1;
                        choice_node[si] = NULL;
                        choice_body[si] = body.nodes;
                        choice_nbody[si] = body.n;
                        choice_repeats[si] = count;
                        choice_next[si] = stop;
                    }
                }
            }
        }
        {
            LNode **nodes = NULL;
            size_t nnodes = 0, cap = 0;
            long at = lo;
            while (at < hi) {
                long si = at - lo;
                LNode *node;
                if (choice_body[si]) {
                    node = node_new(at, choice_next[si], choice_body[si],
                                    choice_nbody[si], choice_repeats[si]);
                } else {
                    node = choice_node[si];
                }
                if (nnodes == cap) {
                    cap = cap ? cap * 2 : 8;
                    nodes = (LNode **)xrealloc(nodes, cap * sizeof *nodes);
                }
                nodes[nnodes++] = node;
                at = choice_next[si];
            }
            result.nodes = nodes;
            result.n = nnodes;
            result.cost0 = cost0[0];
            result.cost1 = cost1[0];
        }
        free(cost0);
        free(cost1);
        free(choice_node);
        free(choice_next);
        free(choice_body);
        free(choice_nbody);
        free(choice_repeats);
        return result;
    }
}

static Solution solve_span(Solver *solver, long lo, long hi)
{
    SpanEntry *hit = span_find(solver->cache, solver->ls->sym + lo,
                               (size_t)(hi - lo));
    Solution result;
    size_t i;
    if (hit) {
        long offset = lo - hit->origin;
        result.nodes = NULL;
        result.n = hit->nnodes;
        if (hit->nnodes) {
            result.nodes = (LNode **)xmalloc(hit->nnodes * sizeof *result.nodes);
            for (i = 0; i < hit->nnodes; i++)
                result.nodes[i] = node_shifted(hit->nodes[i], offset);
        }
        result.cost0 = hit->cost0;
        result.cost1 = hit->cost1;
        return result;
    }
    result = solve_compute(solver, lo, hi);
    span_store(solver->cache, solver->ls->sym + lo, (size_t)(hi - lo), lo,
               result.nodes, result.n, result.cost0, result.cost1);
    return result;
}

/* ---- LoopStructure.build ---- */

LoopStructure *loop_structure_build(Key **keys, size_t n)
{
    LoopStructure *ls = (LoopStructure *)xmalloc(sizeof *ls);
    KeyIntern intern;
    size_t i;
    long width, start;
    Solver solver;
    SpanCache cache;
    Solution top;
    memset(ls, 0, sizeof *ls);
    ls->n = n;
    ls->sym = (unsigned *)xmalloc((n ? n : 1) * sizeof *ls->sym);
    intern_init(&intern);
    for (i = 0; i < n; i++)
        ls->sym[i] = (unsigned)intern_put(&intern, keys[i]);
    intern_free(&intern);
    ls->catalog = (RepeatCand **)xmalloc((n ? n : 1) * sizeof *ls->catalog);
    ls->catalog_n = (size_t *)xmalloc((n ? n : 1) * sizeof *ls->catalog_n);
    for (i = 0; i < n; i++) {
        ls->catalog[i] = NULL;
        ls->catalog_n[i] = 0;
    }
    for (width = 1; width <= (long)n / 2; width++) {
        long common = 0;
        for (start = (long)n - width - 1; start >= 0; start--) {
            RepeatCand *cand;
            common = ls->sym[start] == ls->sym[start + width] ? common + 1 : 0;
            if (common >= width) {
                size_t cn = ls->catalog_n[start];
                ls->catalog[start] = (RepeatCand *)xrealloc(
                    ls->catalog[start], (cn + 1) * sizeof *ls->catalog[start]);
                cand = &ls->catalog[start][cn];
                cand->width = width;
                cand->max_repeats = 1 + common / width;
                ls->catalog_n[start] = cn + 1;
            }
        }
    }
    span_cache_init(&cache, ls->sym);
    solver.ls = ls;
    solver.cache = &cache;
    top = solve_span(&solver, 0, (long)n);
    ls->tree = top.nodes;
    ls->ntree = top.n;
    /* The span cache entries are intentionally leaked with the
     * structure (see the header note). */
    free(cache.entries);
    return ls;
}

void loop_structure_free(LoopStructure *s)
{
    size_t i;
    if (!s)
        return;
    free(s->sym);
    for (i = 0; i < s->n; i++)
        free(s->catalog[i]);
    free(s->catalog);
    free(s->catalog_n);
    free(s);
}

/* ---- SourceLoopPlan ---- */

SourcePlan *source_plan_build(Key **keys, size_t n)
{
    SourcePlan *plan = (SourcePlan *)xmalloc(sizeof *plan);
    size_t i;
    plan->structure = loop_structure_build(keys, n);
    plan->tree = plan->structure->tree;
    plan->ntree = plan->structure->ntree;
    /* The plan keeps its own clones: callers free their key arrays
     * right after building, while the dumps (milestone 10) still
     * need the keys for source_key columns and pattern signatures. */
    plan->keys = (Key **)xmalloc((n ? n : 1) * sizeof *plan->keys);
    for (i = 0; i < n; i++)
        plan->keys[i] = key_clone(keys[i]);
    plan->n = n;
    return plan;
}

void source_plan_free(SourcePlan *plan)
{
    size_t i;
    if (!plan)
        return;
    loop_structure_free(plan->structure);
    for (i = 0; i < plan->n; i++)
        key_free(plan->keys[i]);
    free(plan->keys);
    free(plan);
}

static void representatives_visit(LNode **nodes, size_t nnodes,
                                  size_t **out, size_t *n, size_t *cap)
{
    size_t i;
    for (i = 0; i < nnodes; i++) {
        LNode *node = nodes[i];
        if (node->nchildren) {
            representatives_visit(node->children, node->nchildren, out, n, cap);
        } else {
            if (*n == *cap) {
                *cap = *cap ? *cap * 2 : 16;
                *out = (size_t *)xrealloc(*out, *cap * sizeof **out);
            }
            (*out)[(*n)++] = (size_t)node->start;
        }
    }
}

size_t *source_plan_representatives(const SourcePlan *plan, size_t *out_n)
{
    size_t *out = NULL, n = 0, cap = 0;
    representatives_visit(plan->tree, plan->ntree, &out, &n, &cap);
    *out_n = n;
    return out;
}

static char *source_plan_render_impl(const SourcePlan *plan,
                                     char **commands, size_t n,
                                     PlanReport *report);

void plan_report_free(PlanReport *report)
{
    free(report->v);
    memset(report, 0, sizeof *report);
}

static void report_push(PlanReport *report, PlanRow row)
{
    if (report->n == report->cap) {
        report->cap = report->cap ? report->cap * 2 : 16;
        report->v = (PlanRow *)xrealloc(report->v,
                                        report->cap * sizeof *report->v);
    }
    report->v[report->n++] = row;
}

/* Render one node list at a source offset; returns malloc'd text.
 * Mirrors SourceLoopPlan.render's visit(): a report row is
 * appended for every internal node before its iterations render,
 * and its emitted_repeats/status are updated by the grouping. */
static char *plan_render_visit_r(LNode **nodes, size_t nnodes, long offset,
                                 long parent, long depth,
                                 char **commands, PlanReport *report)
{
    StrBuf out;
    size_t i;
    sb_init(&out);
    for (i = 0; i < nnodes; i++) {
        LNode *node = nodes[i];
        if (i)
            sb_putc(&out, ' ');
        if (!node->nchildren) {
            sb_puts(&out, commands[node->start + offset]);
            continue;
        }
        {
            long width = (node->end - node->start) / node->repeats;
            size_t identity = report->n;
            PlanRow row;
            char **iterations = (char **)xmalloc(
                (size_t)node->repeats * sizeof *iterations);
            long r;
            memset(&row, 0, sizeof row);
            row.occurrence_id = (long)identity;
            row.parent_id = parent;
            row.depth = depth;
            row.pattern_id = node->start;
            row.unit_start = node->start + offset;
            row.unit_end = node->end + offset;
            row.unit_width = width;
            row.repeats = node->repeats;
            report_push(report, row);
            for (r = 0; r < node->repeats; r++)
                iterations[r] = plan_render_visit_r(
                    node->children, node->nchildren,
                    offset + r * width, (long)identity, depth + 1,
                    commands, report);
            r = 0;
            {
                int first_piece = 1;
                while (r < node->repeats) {
                    long end = r + 1, remaining;
                    StrBuf plain, loop;
                    while (end < node->repeats &&
                           strcmp(iterations[end], iterations[r]) == 0)
                        end++;
                    sb_init(&plain);
                    sb_init(&loop);
                    {
                        long k;
                        for (k = r; k < end; k++) {
                            if (k > r)
                                sb_putc(&plain, ' ');
                            sb_puts(&plain, iterations[k]);
                        }
                    }
                    remaining = end - r;
                    while (remaining) {
                        long count = remaining > 255 ? 255 : remaining;
                        if (loop.len)
                            sb_putc(&loop, ' ');
                        if (count > 1) {
                            sb_putc(&loop, '[');
                            sb_puts(&loop, iterations[r]);
                            sb_printf(&loop, "]%ld", count);
                        } else {
                            sb_puts(&loop, iterations[r]);
                        }
                        remaining -= count;
                    }
                    if (!first_piece)
                        sb_putc(&out, ' ');
                    first_piece = 0;
                    if (end - r > 1 && loop.len < plain.len) {
                        sb_puts(&out, loop.buf);
                        report->v[identity].emitted_repeats += end - r;
                        report->v[identity].applied = 1;
                    } else {
                        sb_puts(&out, plain.buf);
                    }
                    sb_free(&plain);
                    sb_free(&loop);
                    r = end;
                }
            }
            for (r = 0; r < node->repeats; r++)
                free(iterations[r]);
            free(iterations);
        }
    }
    return sb_steal(&out);
}

char *source_plan_render_r(const SourcePlan *plan, char **commands,
                           size_t n, PlanReport *report)
{
    PlanReport scratch;
    char *text;
    memset(&scratch, 0, sizeof scratch);
    if (!report)
        report = &scratch;
    text = source_plan_render_impl(plan, commands, n, report);
    if (report == &scratch)
        plan_report_free(&scratch);
    return text;
}

char *source_plan_render(const SourcePlan *plan, char **commands, size_t n)
{
    return source_plan_render_r(plan, commands, n, NULL);
}

static char *source_plan_render_impl(const SourcePlan *plan,
                                     char **commands, size_t n,
                                     PlanReport *report)
{
    char *text, *joined;
    StrBuf all;
    size_t i, na = 0, nb = 0;
    char **ta, **tb;
    int equal;
    if (n != plan->n)
        return NULL;
    text = plan_render_visit_r(plan->tree, plan->ntree, 0, -1, 0,
                               commands, report);
    sb_init(&all);
    for (i = 0; i < n; i++) {
        if (i)
            sb_putc(&all, ' ');
        sb_puts(&all, commands[i]);
    }
    joined = sb_steal(&all);
    ta = expanded_tokens(text, &na);
    tb = expanded_tokens(joined, &nb);
    equal = ta && tb && na == nb;
    if (equal)
        for (i = 0; i < na; i++)
            if (strcmp(ta[i], tb[i]) != 0) {
                equal = 0;
                break;
            }
    if (ta)
        tokens_free(ta, na);
    if (tb)
        tokens_free(tb, nb);
    free(joined);
    if (!equal) {
        free(text);
        return NULL;
    }
    return text;
}

/* ---- dumps (py/loop_structure.py dump, py/source_loop_plan.py dump) ---- */

static void structure_visit(const LoopStructure *structure, Key **keys,
                            LNode **nodes, size_t nnodes, long parent,
                            long depth, Key ***patterns, size_t *npatterns,
                            size_t *cappatterns, FILE *fp, long *identity)
{
    size_t i;
    for (i = 0; i < nnodes; i++) {
        LNode *node = nodes[i];
        long width, pattern_id = -1;
        Key *signature;
        size_t k;
        if (!node->nchildren)
            continue;
        width = (node->end - node->start) / node->repeats;
        {
            Key **items = (Key **)xmalloc(
                (size_t)(width ? width : 1) * sizeof *items);
            long j;
            for (j = 0; j < width; j++)
                items[j] = key_clone(keys[node->start + j]);
            signature = key_tup(items, (size_t)width);
        }
        for (k = 0; k < *npatterns; k++)
            if (key_eq((*patterns)[k], signature)) {
                pattern_id = (long)k;
                break;
            }
        if (pattern_id < 0) {
            if (*npatterns == *cappatterns) {
                *cappatterns = *cappatterns ? *cappatterns * 2 : 16;
                *patterns = (Key **)xrealloc(
                    *patterns, *cappatterns * sizeof **patterns);
            }
            (*patterns)[*npatterns] = signature;
            pattern_id = (long)(*npatterns)++;
        } else {
            key_free(signature);
        }
        csvw_int(fp, (*identity), 1);
        csvw_int(fp, pattern_id, 0);
        if (parent >= 0)
            csvw_int(fp, parent, 0);
        else
            csvw_field(fp, "", 0);
        csvw_int(fp, depth, 0);
        csvw_int(fp, node->start, 0);
        csvw_int(fp, node->end, 0);
        csvw_int(fp, width, 0);
        csvw_int(fp, node->repeats, 0);
        csvw_endl(fp);
        {
            long mine = (*identity)++;
            structure_visit(structure, keys, node->children,
                            node->nchildren, mine, depth + 1,
                            patterns, npatterns, cappatterns, fp,
                            identity);
        }
    }
}

void loop_structure_dump(const LoopStructure *structure, Key **keys,
                         const char *prefix)
{
    char *path;
    FILE *fp;
    size_t start;
    StrBuf sb;
    sb_init(&sb);
    sb_puts(&sb, prefix);
    sb_puts(&sb, ".repeat_candidates.csv");
    path = sb_steal(&sb);
    fp = fopen(path, "wb");
    free(path);
    if (fp) {
        csvw_field(fp, "start_unit", 1);
        csvw_field(fp, "body_units", 0);
        csvw_field(fp, "min_repeats", 0);
        csvw_field(fp, "max_repeats", 0);
        csvw_field(fp, "max_end_unit", 0);
        csvw_endl(fp);
        for (start = 0; start < structure->n; start++) {
            size_t c;
            for (c = 0; c < structure->catalog_n[start]; c++) {
                const RepeatCand *cand = &structure->catalog[start][c];
                csvw_int(fp, (long)start, 1);
                csvw_int(fp, cand->width, 0);
                csvw_int(fp, 2, 0);
                csvw_int(fp, cand->max_repeats, 0);
                csvw_int(fp, (long)start + cand->width * cand->max_repeats, 0);
                csvw_endl(fp);
            }
        }
        fclose(fp);
    }
    sb_init(&sb);
    sb_puts(&sb, prefix);
    sb_puts(&sb, ".loop_structure.csv");
    path = sb_steal(&sb);
    fp = fopen(path, "wb");
    free(path);
    if (fp) {
        Key **patterns = NULL;
        size_t npatterns = 0, cappatterns = 0, k;
        long identity = 0;
        csvw_field(fp, "marker_id", 1);
        csvw_field(fp, "pattern_id", 0);
        csvw_field(fp, "parent_marker_id", 0);
        csvw_field(fp, "depth", 0);
        csvw_field(fp, "start_unit", 0);
        csvw_field(fp, "end_unit", 0);
        csvw_field(fp, "body_units", 0);
        csvw_field(fp, "repeats", 0);
        csvw_endl(fp);
        structure_visit(structure, keys, structure->tree, structure->ntree,
                        -1, 1, &patterns, &npatterns, &cappatterns, fp,
                        &identity);
        for (k = 0; k < npatterns; k++)
            key_free(patterns[k]);
        free(patterns);
        fclose(fp);
    }
}

/* str(path).replace('.csv', '.projection.csv'): every occurrence. */
static char *projection_path(const char *path)
{
    StrBuf out;
    const char *p = path;
    sb_init(&out);
    while (*p) {
        if (strncmp(p, ".csv", 4) == 0) {
            sb_puts(&out, ".projection.csv");
            p += 4;
        } else {
            sb_putc(&out, *p++);
        }
    }
    return sb_steal(&out);
}

void source_plan_dump(const SourcePlan *plan, const char *path,
                      size_t **members, const size_t *member_counts,
                      const PlanReport *report)
{
    StrBuf sb;
    char *prefix;
    FILE *fp;
    size_t i, r;
    size_t *reps, nreps = 0;
    sb_init(&sb);
    sb_puts(&sb, path);
    if (sb.len >= 4 && strcmp(sb.buf + sb.len - 4, ".csv") == 0) {
        sb.len -= 4;
        sb.buf[sb.len] = '\0';
    }
    prefix = sb_steal(&sb);
    if (plan->structure)
        loop_structure_dump(plan->structure, plan->keys, prefix);
    free(prefix);
    if (report && report->n) {
        char *ppath = projection_path(path);
        fp = fopen(ppath, "wb");
        free(ppath);
        if (fp) {
            static const char *const cols[] = {
                "occurrence_id", "parent_id", "depth", "pattern_id",
                "unit_start", "unit_end", "unit_width", "repeats",
                "emitted_repeats", "status", "strategy",
                "candidate_status"
            };
            size_t c;
            for (c = 0; c < sizeof cols / sizeof *cols; c++)
                csvw_field(fp, cols[c], c == 0);
            csvw_endl(fp);
            for (r = 0; r < report->n; r++) {
                const PlanRow *row = &report->v[r];
                const char *status = row->applied
                    ? "applied" : "expanded_different_commands";
                csvw_int(fp, row->occurrence_id, 1);
                if (row->parent_id >= 0)
                    csvw_int(fp, row->parent_id, 0);
                else
                    csvw_field(fp, "", 0);
                csvw_int(fp, row->depth, 0);
                csvw_int(fp, row->pattern_id, 0);
                csvw_int(fp, row->unit_start, 0);
                csvw_int(fp, row->unit_end, 0);
                csvw_int(fp, row->unit_width, 0);
                csvw_int(fp, row->repeats, 0);
                csvw_int(fp, row->emitted_repeats, 0);
                csvw_field(fp, status, 0);
                csvw_field(fp, "source_plan", 0);
                csvw_field(fp, status, 0);
                csvw_endl(fp);
            }
            fclose(fp);
        }
    }
    reps = source_plan_representatives(plan, &nreps);
    fp = fopen(path, "wb");
    if (fp) {
        csvw_field(fp, "note_index", 1);
        csvw_field(fp, "segment_indices", 0);
        csvw_field(fp, "structural_representative", 0);
        csvw_field(fp, "source_key", 0);
        csvw_field(fp, "projected_occurrences", 0);
        csvw_endl(fp);
        for (i = 0; i < plan->n; i++) {
            JVal *arr = jv_array();
            char *indices, *source_key;
            StrBuf markers;
            int is_rep = 0;
            size_t k;
            for (k = 0; k < member_counts[i]; k++)
                jv_push(arr, jv_int((long long)members[i][k]));
            indices = jv_dumps(arr, 0, 1);
            jv_free(arr);
            source_key = py_str_key(plan->keys[i]);
            for (k = 0; k < nreps; k++)
                if (reps[k] == i)
                    is_rep = 1;
            /* str(markers): the Python repr of the (occurrence_id,
             * status) tuples whose unit span covers this note. */
            sb_init(&markers);
            sb_putc(&markers, '[');
            if (report) {
                int first = 1;
                for (r = 0; r < report->n; r++) {
                    const PlanRow *row = &report->v[r];
                    if (row->unit_start <= (long)i &&
                        (long)i < row->unit_end) {
                        if (!first)
                            sb_puts(&markers, ", ");
                        first = 0;
                        sb_printf(&markers, "(%ld, '%s')",
                                  row->occurrence_id,
                                  row->applied
                                      ? "applied"
                                      : "expanded_different_commands");
                    }
                }
            }
            sb_putc(&markers, ']');
            csvw_int(fp, (long)i, 1);
            csvw_field(fp, indices, 0);
            csvw_int(fp, is_rep, 0);
            csvw_field(fp, source_key, 0);
            csvw_field(fp, markers.buf ? markers.buf : "[]", 0);
            csvw_endl(fp);
            sb_free(&markers);
            free(indices);
            free(source_key);
        }
        fclose(fp);
    }
    free(reps);
}
