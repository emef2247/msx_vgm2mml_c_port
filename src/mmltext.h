/*
 * mmltext.h - the MML text model of py/mml_sync.py: _parse/_text
 * token trees, _time timing, analyze_mml and annotate_sync_points,
 * milestone 6.
 *
 * The variant flag selects the current mml_sync (variant 0) or the
 * production_v110 copy (variant 1), whose tokenizer lacks the ^
 * tie-length token and whose _time lacks the ^ branch and the
 * last-note tracking; structured_macros' expanded() check uses the
 * v110 copy while every other consumer uses the current one.
 */
#ifndef VGM2MML_MMLTEXT_H
#define VGM2MML_MMLTEXT_H

#include <stddef.h>

#include "util.h"

/* Parse tree node: either a token string or a loop. */
typedef struct PNode {
    int is_loop;
    char *text;                 /* token (owned); NULL for loops */
    struct PNode *children;     /* loop body */
    size_t nchildren, capchildren;
    long count;                 /* loop repeats */
} PNode;

/* _parse(): NULL on unsupported/incomplete MML. */
PNode *mparse(const char *body, int rhythm, int variant);
void pnode_free(PNode *node);
/* Free the contents of each node in a forest array, then the
 * array itself (the nodes are elements, not heap objects). */
void pnode_free_forest(PNode *nodes, size_t n);
/* _text() rendering (malloc'd). */
char *pnode_text(const PNode *node);
/* Append a token/loop node to a children array. */
void pnode_push(PNode *parent, PNode child);

/* _duration(length, dots, default); length NULL or "" means the
 * default; returns -1 on a non-positive divisor. */
long mduration(const char *length, const char *dots, long dflt);

/* Timed tree node. */
typedef struct TNode {
    char *text;                 /* owned */
    long start, end;
    struct TNode *children;
    size_t nchildren;
} TNode;

void tnode_free(TNode *node);
/* Collect _leaves() into an array (borrowed pointers). */
size_t tnode_leaves(TNode *nodes, size_t n, TNode ***out);

typedef struct {
    char channel;               /* '1'..'9', 'a'..'h' */
    TNode *nodes;
    size_t nnodes;
    long *bounds;               /* sorted unique boundary steps */
    size_t nbounds;
} AnalyzedTrack;

typedef struct {
    AnalyzedTrack *tracks;
    size_t ntracks;
    StrVec header;              /* header lines (owned strings) */
} AnalyzedMml;

/* analyze_mml(): returns 0 on success, -1 on a parse/timing error
 * (the Python stage raises ValueError). macros are read from the
 * text itself. */
int analyze_mml(const char *text, int variant, AnalyzedMml *out);
void analyzed_free(AnalyzedMml *analyzed);

/* annotate_sync_points() with line_width 120 and the default
 * allocation total; NULL on error. */
char *annotate_sync_points(const char *text, long min_gap, int drop_silent);

#endif /* VGM2MML_MMLTEXT_H */
