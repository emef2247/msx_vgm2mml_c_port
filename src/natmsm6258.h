/*
 * natmsm6258.h - Port of py/native_imports/msm6258.py (with its
 * py/native_imports/pcm_stream.py DAC stream decoder): MSM6258
 * source evidence (timing/raw/commands/state/segments/issues/
 * observations/stream CSVs, sample and block payloads, and
 * pcm_source.json) for the native source diagnostics.
 */
#ifndef VGM2MML_NATMSM6258_H
#define VGM2MML_NATMSM6258_H

#include <stddef.h>
#include <stdint.h>

#include "jsonw.h"
#include "natdiag.h"

/* Run the MSM6258 analysis over the raw VGM and write the
 * <stem>.native.pcm_* dump set under outdir.  Issue objects
 * (if any) are stored into the report `issues` object under
 * "msm6258".  Returns 0 on success; -1 with *err set on error
 * (the caller records it the way py analyze_source does). */
int natmsm6258_dump(const uint8_t *raw, size_t size,
                    const NatDiag *diag, const char *outdir,
                    const char *stem, JVal *issues, char **err);

/* One analysis issue/observation as the musical layer's decision
 * builder consumes it (py/native_msm6258_pcm.py reads code,
 * source_event_id and vgmticks from each). */
typedef struct {
    char *code;
    int has_event;
    long event_id;
    unsigned long long vgmticks;
} NatMsmFact;

typedef struct {
    NatMsmFact *v;
    size_t n, cap;
} NatMsmFacts;

/* Run the full analysis over raw and return its issue and
 * observation lists.  Returns 0 on success, -1 when the analysis
 * itself failed (Python: analyses['msm6258'] is None). */
int natmsm6258_facts(const uint8_t *raw, size_t size,
                     NatMsmFacts *issues, NatMsmFacts *observations);
void natmsm6258_facts_free(NatMsmFacts *facts);

#endif /* VGM2MML_NATMSM6258_H */
