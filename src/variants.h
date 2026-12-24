/*
 * variants.h - The --variants mode (milestone 8): publish the
 * cartridge variant VGMs of py/musical_variants.py's
 * export_variants under <outdir>/vgm-variants/<folder>/<stem>.vgm,
 * under the export_mgs --vgm-variants option defaults (DCSG gain
 * 0.25, OPL3 key-on wait 0, no OPNA law, no SoundCore levels,
 * the --v-offset-* volume offsets, no writes CSVs). A profile whose
 * projection raises is skipped, mirroring the Python driver's
 * per-profile unavailable records. The score_boundaries argument
 * is the score-boundaries build option for the shared
 * representation (on by default; --no-score-boundaries turns it
 * off).
 */
#ifndef VGM2MML_VARIANTS_H
#define VGM2MML_VARIANTS_H

#include <stddef.h>
#include <stdint.h>

#include "vgm.h"

/* Variant volume offsets in TL steps (0.75 dB each, positive =
 * quieter), mirroring py/musical_variants.py's
 * DEFAULT_VOLUME_OFFSETS and the hidden --v-offset-* export
 * options.  Every rhythm lane sits at 0 since 2026-12-19, when
 * the owner removed the November cartridge corrections lane by
 * lane (derived PCM, Misato rhythm unit and SFG-01 FM one-shots
 * at 30 steps, the OPL3 rhythm unit at 16): faithful means no
 * correction in either direction.  Each lane keeps its own field
 * because the levels were decided separately, and the old value
 * on one option must restore one lane without moving the
 * others. */
typedef struct {
    long opm_melody, opm_rhythm, opna_melody, opna_rhythm;
    long pcm_rhythm, opl3_rhythm;
} VolumeOffsets;

/* Returns 0 when the performance built and the profile sweep ran
 * (individual profiles may still be unavailable), -1 with errbuf
 * set when the shared representation itself cannot be built. */
int variants_run(const uint8_t *data, size_t size,
                 const VgmHeader *header, const char *outdir,
                 const char *stem, int force, int score_boundaries,
                 const VolumeOffsets *offsets,
                 char *errbuf, size_t errbuf_size);

#endif /* VGM2MML_VARIANTS_H */
