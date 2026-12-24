/*
 * natjson.h - NativePerformance.dump's JSON half and the
 * _patterns loop evidence (milestone 9).
 *
 * Writes <stem>.native_music.json plus the per-channel
 * loop_structure / repeat_candidates CSVs, and returns the
 * performance as a JVal tree (the caller owns it) for the
 * execution report and blueprint stages.
 */
#ifndef VGM2MML_NATJSON_H
#define VGM2MML_NATJSON_H

#include "jsonw.h"
#include "natdiag.h"
#include "native_internal.h"

/* Returns 0 on success; -1 with *err set to the Python exception
 * text when the GD3 block is malformed. */
int natjson_write(const Builder *b, const NatDiag *diag,
                  const char *outdir, const char *stem,
                  JVal **performance_out, char **err);

#endif /* VGM2MML_NATJSON_H */
