/*
 * nativepcm.h - Milestone-7 PCM asset builders for the C native
 * stage: MSM6258 (native_msm6258_pcm on the msm6258/pcm_stream
 * analyses) and SegaPCM (native_segapcm_pcm on the segapcm
 * trace). See nativepcm.c.
 */
#ifndef VGM2MML_NATIVEPCM_H
#define VGM2MML_NATIVEPCM_H

#include "native_internal.h"

/* native_msm6258_pcm.add_msm6258_pcm(): MSM6258 ADPCM assets. */
void nfm_msm6258_pcm_build(Builder *b, const NativeEvent *events,
                           size_t n_events);

/* native_segapcm_pcm.add_segapcm_pcm(): SegaPCM assets. */
void nfm_segapcm_pcm_build(Builder *b, const NativeEvent *events,
                           size_t n_events);

#endif /* VGM2MML_NATIVEPCM_H */
