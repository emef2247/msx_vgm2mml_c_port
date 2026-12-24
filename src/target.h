/*
 * target.h - the export_mgs production route end to end
 * (scripts/export_mgs.py defaults driving vgm2mml.main and
 * _convert_mgs with a decision context), milestone 6.
 *
 * Writes <stem>.mml and the three per-chip target MML files into
 * the output directory (the files Python keeps under --debug).
 * Returns 0 on success, nonzero on a conversion failure.
 */
#ifndef VGM2MML_TARGET_H
#define VGM2MML_TARGET_H

#include <stddef.h>
#include <stdint.h>

#include "vgm.h"

int target_run(const uint8_t *data, size_t size, const VgmHeader *header,
               const char *outdir, const char *stem, int force);

#endif /* VGM2MML_TARGET_H */
