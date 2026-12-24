/*
 * dvgm.h - py/musical_vgm.py (scheduled_writes / write_vgm) and
 * the _write_direct_vgm wrapper of vgm2mml.py, milestone 9 step 9.
 */
#ifndef VGM2MML_DVGM_H
#define VGM2MML_DVGM_H

#include <stddef.h>
#include <stdint.h>

#include "jsonw.h"
#include "native_internal.h"
#include "plan.h"

/* Publish the direct VGM for a non-native plan: writes
 * <outdir>/tracks/<stem>.vgm, <outdir>/<stem>.vgm.writes.csv and
 * <outdir>/<stem>.direct_vgm.json, and returns the manifest record.
 * On failure returns NULL with *err_type / *err_msg set (owned). */
JVal *direct_vgm_write(const Plan *plan, const uint8_t *src,
                       size_t src_size, const char *vgm_path,
                       const char *outdir, const char *stem,
                       char **err_type, char **err_msg);

/* The native-profile route (py/native_vgm.py write_native_vgm):
 * same publication contract, from the native Builder performance.
 * has_loop mirrors plan.song_loop_sample is not None. */
JVal *direct_vgm_write_native(const Builder *builder,
                              const JVal *performance,
                              int has_loop, const uint8_t *src,
                              size_t src_size, const char *vgm_path,
                              const char *outdir, const char *stem,
                              char **err_type, char **err_msg);

#endif /* VGM2MML_DVGM_H */
