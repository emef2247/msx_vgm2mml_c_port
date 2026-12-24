/*
 * ties.h - py/mgs_envelope_ties.py compensate(), milestone 6.
 *
 * Rewrites the @e definitions of the given chip texts (PSG/SCC
 * target MML) in place when tied software-envelope notes need hold
 * compensation. Returns 0 on success, -1 on any ValueError the
 * Python stage raises (the caller then runs the fallback pipeline).
 */
#ifndef VGM2MML_TIES_H
#define VGM2MML_TIES_H

#include <stddef.h>

/* texts: array of *count char* (owned, replaced on success).
 * tempo must be 225 for the production route. */
int ties_compensate(char **texts, int count, long tempo);

/* ---- the compensation report (milestone 10) ---- */

typedef struct {
    int text_index;
    char channel;
    long start_step, duration_frames;
    long *tie_frames;
    size_t ntie;
} TieUsage;

typedef struct {
    long number;
    long *original;             /* (volume, length) pairs, 2*nruns */
    long *encoded;              /* padded (volume, length) pairs */
    size_t nruns;
    long padded_holds;
    TieUsage *usages;
    size_t nusages;
} TieDefRow;

typedef struct {
    TieDefRow *rows;            /* ascending envelope number */
    size_t nrows;
    long affected_usages;
} TieReport;

/* ties_compensate() plus the report dict data of
 * py/mgs_envelope_ties.py (definitions rows in ascending order,
 * usages in scan order). report is filled only on success. */
int ties_compensate_r(char **texts, int count, long tempo,
                      TieReport *report);
/* The Python ValueError text of the last compensate failure. */
const char *ties_error(void);
void ties_report_free(TieReport *report);

#endif /* VGM2MML_TIES_H */
