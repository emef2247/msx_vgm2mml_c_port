/*
 * loopstruct.h - Port of py/loop_structure.py (milestone 9):
 * exact-repeat catalog, optimal compact tree, and the two
 * per-channel evidence CSVs used by NativePerformance patterns.
 */
#ifndef VGM2MML_LOOPSTRUCT_H
#define VGM2MML_LOOPSTRUCT_H

#include <stddef.h>

#include "util.h"

typedef struct LSNode {
    int start, end, repeats;
    struct LSNode **children;
    size_t n_children;
} LSNode;

typedef struct {
    int width;
    int max_repeats;
} LSRepeat;

typedef struct {
    LSRepeat **catalog;      /* per start index */
    size_t *catalog_n;
    size_t n;
    LSNode **tree;
    size_t n_tree;
} LoopStruct;

/* keys are borrowed (cloned internally where retained). */
int ls_build(const Key *const *keys, size_t n, LoopStruct *out);
void ls_free(LoopStruct *ls);

/* Write <prefix>.repeat_candidates.csv and
 * <prefix>.loop_structure.csv (keys are the group's unit keys,
 * used for pattern signatures). */
int ls_dump(const LoopStruct *ls, const Key *const *keys,
            const char *prefix);

#endif /* VGM2MML_LOOPSTRUCT_H */
