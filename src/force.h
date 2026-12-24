/*
 * force.h - Port of py/mgs_force.py's inspect_projection
 * (milestone 9).
 *
 * Validates the whole command stream against the finite MGSDRV
 * projection scope and always writes the three evidence files
 * (<stem>.mgs.force.json / .csv, <stem>.mgs.source.json), even
 * when the projection is blocked.  The returned summary mirrors
 * the Python dict (and is embedded in execution.json by the
 * accepted-plan route).
 */
#ifndef VGM2MML_FORCE_H
#define VGM2MML_FORCE_H

#include <stddef.h>
#include <stdint.h>

#include "jsonw.h"

typedef struct {
    int blocked;      /* summary['blocked'] is non-empty */
    JVal *summary;    /* owned by the caller */
    char *message;    /* MgsProjectionError text when blocked (owned) */
} ForceResult;

/* raw is the decompressed VGM image; source_path is the path as
 * given on the command line (it is recorded verbatim). */
int force_inspect(const char *source_path, const uint8_t *raw,
                  size_t raw_size, const char *outdir,
                  const char *stem, int force, ForceResult *out);

#endif /* VGM2MML_FORCE_H */
