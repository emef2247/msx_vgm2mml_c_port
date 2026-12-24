/*
 * nesaproj.h - Port of py/nesapu_projection.py (project / prepare)
 * for the NES APU pre-projection (milestone 12), following the
 * hucproj arrangement: the projection report and the CSV dumps
 * share one JVal representation, as in Python.
 *
 * Gains are the five BALANCE_GAINS kinds in Python dict order
 * (pulse, triangle, noise, dpcm, fds); has_gains=0 mirrors
 * gains=None (identity scaling, empty mapping_gains).
 */
#ifndef VGM2MML_NESAPROJ_H
#define VGM2MML_NESAPROJ_H

#include <stddef.h>
#include <stdint.h>

#include "jsonw.h"
#include "nesatrace.h"

enum {
    NES_GAIN_PULSE = 0, NES_GAIN_TRIANGLE, NES_GAIN_NOISE,
    NES_GAIN_DPCM, NES_GAIN_FDS, NES_GAIN_COUNT
};

typedef struct {
    uint8_t *vgm;               /* owned */
    size_t vgm_size;
    JVal *controls;             /* JV_ARRAY of row objects (owned) */
    JVal *writes;               /* JV_ARRAY of row objects (owned) */
    JVal *gates;                /* JV_ARRAY of row objects (owned) */
    JVal *summary;              /* JV_OBJECT (owned) */
} NesapuProjection;

void nesapu_projection_free(NesapuProjection *proj);

/* project(raw, trace, gains): returns 0 on success; on failure
 * returns -1 and sets *err_type / *err_msg (owned) to the Python
 * exception type and detail. */
int nesapu_project(const uint8_t *raw, size_t size,
                   const NesapuTrace *trace, const double *gains,
                   int has_gains, NesapuProjection *out,
                   char **err_type, char **err_msg);

/* Projection.dump: the four CSVs (allocation rows are read from
 * the summary, as in Python). */
int nesapu_projection_dump(const NesapuProjection *proj,
                           const char *outdir, const char *stem);

typedef struct {
    int has_apu;                /* the source carries 0xB4 commands */
    int blocked;                /* projection failed */
    char *err_type;             /* owned, when blocked */
    char *err_msg;              /* owned, when blocked */
    uint8_t *vgm;               /* owned, when projected */
    size_t vgm_size;
    JVal *report;               /* the projection.json document and
                                   the source_projection value
                                   (owned), when projected */
} NesapuPrepare;

/* prepare(source_path, raw, outdir, stem): writes the trace dump,
 * the projection evidence and _nesapu_target/<stem>.vgm exactly
 * as the Python prepare does.  Returns 0 when the source is not
 * NES APU or the projection succeeded, 1 when it is blocked (the
 * report file is still written), -1 when the trace analysis
 * itself failed (no report file, as in Python). */
int nesapu_prepare(const char *source_path, const uint8_t *raw,
                   size_t size, const char *outdir, const char *stem,
                   const double *gains, int has_gains,
                   NesapuPrepare *out);
void nesapu_prepare_free(NesapuPrepare *prep);

#endif /* VGM2MML_NESAPROJ_H */
