/*
 * perfdump.h - The PSG/SCC performance evidence dumps and the
 * software volume-curve projection evidence (milestone 9).
 *
 * Mirrors dump() of py/psg_scc_performance.py (the six files under
 * <stem>.<chip>.<kind>.performance.*) and project() + dump() of
 * py/psg_scc_volume_curves.py (the <stem>.<chip>.volume_curves.*
 * files).  The projection itself is re-implemented here with note
 * identity tracking so candidates and decisions can be reported;
 * perf_project_curves() in perf.c remains the export route's
 * in-place form of the same algorithm.
 */
#ifndef VGM2MML_PERFDUMP_H
#define VGM2MML_PERFDUMP_H

#include <stddef.h>

#include "perf.h"
#include "psgscc.h"

/* Write the six performance dump files for one performance.
 * kind is "native" or "accepted".  Returns 0 on success. */
int perfdump_dump(const char *outdir, const char *stem, const char *kind,
                  const Perf *perf, const GateSet *gates);

/* One row of the volume-curve candidates CSV. */
typedef struct {
    long     channel;
    long    *original_note_ids;
    size_t   nids;
    long    *segment_indices;
    size_t   nseg;
    long     tick_start, tick_end;
    PerfRun *runs;
    size_t   nruns;
    const char *action;     /* static string */
    const char *reason;     /* static string */
} CurveCand;

/* One row of the volume-curve decisions CSV. */
typedef struct {
    long  channel;
    long  left_note, right_note;
    const char *action;     /* static string */
    char *reason;           /* owned */
} CurveDec;

typedef struct {
    CurveCand *cands;
    size_t     ncands, capcands;
    CurveDec  *decs;
    size_t     ndecs, capdecs;
} Curves;

/* project() of py/psg_scc_volume_curves.py with evidence.  On
 * success *out owns the projected performance (free with
 * perf_free() + free()) and curves owns the evidence rows. */
int curves_project(const Perf *src, Perf **out, Curves *curves);
void curves_free(Curves *curves);

/* dump() of py/psg_scc_volume_curves.py: the summary JSON plus,
 * when details is set, the candidates / notes / decisions CSVs. */
int curves_dump(const Curves *curves, const Perf *original,
                const Perf *projected, const char *outdir,
                const char *stem, int details);

#endif /* VGM2MML_PERFDUMP_H */
