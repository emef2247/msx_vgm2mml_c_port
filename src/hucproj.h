/*
 * hucproj.h - Port of py/huc6280_projection.py (prepare / project /
 * _project_static / loop validation / Projection.dump) and
 * py/huc6280_extended.py (project_extended) for the production
 * (force=False) route, milestone 11.
 *
 * Rows of the projection (allocation / controls / target_writes /
 * gates) are kept as ordered JVal objects so the CSV dumps and the
 * JSON summary share one representation, as in Python.
 */
#ifndef VGM2MML_HUCPROJ_H
#define VGM2MML_HUCPROJ_H

#include <stddef.h>
#include <stdint.h>

#include "huctrace.h"
#include "jsonw.h"

typedef struct {
    uint8_t *vgm;               /* owned */
    size_t vgm_size;
    JVal *allocation;           /* JV_ARRAY of row objects (owned) */
    JVal *controls;             /* JV_ARRAY of row objects (owned) */
    JVal *writes;               /* JV_ARRAY of row objects (owned) */
    JVal *gates;                /* JV_ARRAY of row objects (owned) */
    JVal *summary;              /* JV_OBJECT (owned) */
} HucProjection;

void huc_projection_free(HucProjection *proj);

/* project(raw, trace): static first, extended on ProjectionError.
 * Returns 0 on success; on failure returns -1 and sets
 * *err_type / *err_msg (owned) the way the Python exception would
 * read (error type is "ProjectionError" for projection failures). */
int huc_project(const uint8_t *raw, size_t size,
                const HucTraceFull *trace, HucProjection *out,
                char **err_type, char **err_msg);

/* Projection.dump(outdir, stem): the four CSVs. */
int huc_projection_dump(const HucProjection *proj, const char *outdir,
                        const char *stem);

typedef struct {
    int has_huc;                /* the source carries 0xB9 commands */
    int blocked;                /* projection failed */
    char *err_type;             /* owned, when blocked */
    char *err_msg;              /* owned, when blocked */
    uint8_t *vgm;               /* owned, when projected */
    size_t vgm_size;
    JVal *report;               /* the projection.json document and
                                   the source_projection value
                                   (owned), when projected */
} HucPrepare;

/* prepare(source_path, raw, outdir, stem) with force=False:
 * dumps the native trace evidence, projects, writes the target
 * VGM under <outdir>/_huc6280_target/ and the projection report
 * (also on failure, with status "blocked"). */
int huc_prepare(const char *source_path, const uint8_t *raw,
                size_t size, const char *outdir, const char *stem,
                HucPrepare *out);
void huc_prepare_free(HucPrepare *prep);

#endif /* VGM2MML_HUCPROJ_H */
