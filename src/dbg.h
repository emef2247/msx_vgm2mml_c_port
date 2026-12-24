/*
 * dbg.h - The --debug / --dump-passes production route
 * (milestone 9).
 *
 * Mirrors vgm2mml.py's main flow with the production argument set:
 * build_plan (native plan or accepted plan, with every diagnostic
 * dump), the score blueprint, the direct musical VGM, the force
 * gate for native-profile sources, the conversion report, and the
 * legacy MGS conversion with its debug dumps.  Returns 0 on
 * success and 1 on a conversion failure (the Python tool raises;
 * the diagnostics written up to the failure are the deliverable).
 */
#ifndef VGM2MML_DBG_H
#define VGM2MML_DBG_H

#include <stddef.h>
#include <stdint.h>

#include "vgm.h"

int debug_run(const uint8_t *data, size_t size, const VgmHeader *header,
              const char *vgm_path, const char *outdir, const char *stem,
              int force, int dump_passes);

#endif /* VGM2MML_DBG_H */
