/*
 * loopplan.h - exact-repeat loop structures of py/loop_structure.py,
 * py/source_loop_plan.py (structural strategy) and
 * py/opll_inner_loops.py, milestone 6.
 *
 * Node trees are heap graphs shared between the span cache and the
 * plans that reference them; they are intentionally not freed
 * (one conversion per process invocation, bounded by track size),
 * mirroring the Python stage's process-lifetime objects.
 */
#ifndef VGM2MML_LOOPPLAN_H
#define VGM2MML_LOOPPLAN_H

#include <stddef.h>

#include "util.h"

typedef struct LNode {
    long start, end;
    struct LNode **children;
    size_t nchildren;
    long repeats;
} LNode;

/* ---- LoopStructure ---- */

typedef struct {
    long width, max_repeats;
} RepeatCand;

typedef struct {
    /* interned symbol ids per key index */
    unsigned *sym;
    size_t n;
    /* catalog[start] = candidate list in increasing width order */
    RepeatCand **catalog;
    size_t *catalog_n;
    LNode **tree;
    size_t ntree;
} LoopStructure;

/* keys: array of Key* (borrowed; interning clones internally). */
LoopStructure *loop_structure_build(Key **keys, size_t n);
void loop_structure_free(LoopStructure *s);

/* ---- SourceLoopPlan (structural) ---- */

typedef struct {
    LNode **tree;
    size_t ntree;
    Key **keys;         /* owned clones of the build-time keys */
    size_t n;
    LoopStructure *structure;   /* owned */
} SourcePlan;

SourcePlan *source_plan_build(Key **keys, size_t n);
/* Leaf starts in traversal order (the representative note indices). */
size_t *source_plan_representatives(const SourcePlan *plan, size_t *out_n);
/* Render n per-note command strings through the tree; returns a
 * malloc'd joined string, or NULL when the expanded-token check
 * fails (the Python stage raises AssertionError there). */
char *source_plan_render(const SourcePlan *plan, char **commands, size_t n);
void source_plan_free(SourcePlan *plan);

/* ---- render reports and dumps (milestone 10) ---- */

/* One SourceLoopPlan.render report row; parent_id -1 renders as
 * the empty string, applied selects the status text
 * ('applied' vs 'expanded_different_commands'). */
typedef struct {
    long occurrence_id;
    long parent_id;
    long depth;
    long pattern_id, unit_start, unit_end, unit_width;
    long repeats, emitted_repeats;
    int applied;
} PlanRow;

typedef struct {
    PlanRow *v;
    size_t n, cap;
} PlanReport;

void plan_report_free(PlanReport *report);
/* source_plan_render with the render's report rows collected
 * (report may be NULL). */
char *source_plan_render_r(const SourcePlan *plan, char **commands,
                           size_t n, PlanReport *report);
/* LoopStructure.dump(): <prefix>.repeat_candidates.csv and
 * <prefix>.loop_structure.csv. */
void loop_structure_dump(const LoopStructure *structure, Key **keys,
                         const char *prefix);
/* SourceLoopPlan.dump(): the structure dumps beside path, the
 * projection report when non-empty, and the plan CSV itself.
 * members[i] lists the source segment indices of unit i. */
void source_plan_dump(const SourcePlan *plan, const char *path,
                      size_t **members, const size_t *member_counts,
                      const PlanReport *report);

/* expanded_tokens() of py/source_loop_plan.py: expand finite loops
 * to a flat token vector; NULL on malformed input. */
char **expanded_tokens(const char *text, size_t *out_n);
void tokens_free(char **tokens, size_t n);

#endif /* VGM2MML_LOOPPLAN_H */
