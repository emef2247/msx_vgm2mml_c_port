/*
 * nativewave.h - Milestone-7 HuC6280 and NES APU unit builders
 * for the C native stage (py/native_huc6280.py,
 * py/native_nesapu.py, and their PCM helpers). See nativewave.c.
 */
#ifndef VGM2MML_NATIVEWAVE_H
#define VGM2MML_NATIVEWAVE_H

#include "native_internal.h"

/* native_huc6280.add_units(): HuC6280 sounding units (+ DDA PCM
 * assets). Runs when the source has any 0xB9 command. */
void nfm_huc6280_units_build(Builder *b, const NativeEvent *events,
                             size_t n_events);

/* native_nesapu.add_units(): NES APU sounding units (+ DPCM PCM
 * assets). Runs when the source has any 0xB4 command. */
void nfm_nesapu_units_build(Builder *b, const NativeEvent *events,
                            size_t n_events);

#endif /* VGM2MML_NATIVEWAVE_H */
