/*
 * native.h - Shared musical representation (milestone 4 of the
 * C port).
 *
 * Mirrors the OPLL route of py/native_source_music.py's
 * build_native_performance: the command stream is walked again
 * (py/native_imports' command_times), register writes are decoded
 * into native controls (py/native_registers.py) for the devices
 * present, and the OPLL builder (_opll) reconstructs melodic
 * gates and rhythm percussion as native units on the original
 * 44100 Hz sample clock.
 *
 * The output is the representation's own dump layout - the seven
 * CSV files of py/native_music.py's NativePerformance.dump:
 * <stem>.native_music.{devices,units,controls,voices,percussion,
 * pcm_packets,pcm_assets}.csv. Only the opll/psg/scc control
 * decoders are implemented; a source using another chip's commands
 * makes the stage report an error instead of guessing.
 */
#ifndef VGM2MML_NATIVE_H
#define VGM2MML_NATIVE_H

#include <stddef.h>
#include <stdint.h>

#include "vgm.h"
#include "native_internal.h"

/*
 * Run the native stage over an already header-validated VGM image
 * and write the seven dump CSVs into outdir. Returns 0 on success.
 * On an unsupported command or chip it returns -1 and describes
 * the problem in errbuf; the caller treats that as a skipped
 * stage (the trace/pass outputs are unaffected).
 */
int native_run(const uint8_t *data, size_t size, const VgmHeader *header,
               const char *outdir, const char *stem,
               int score_boundaries,
               char *errbuf, size_t errbuf_size);

/*
 * Milestone 8: build the shared representation in memory and hand
 * the live Builder to the caller (the variants stage). The
 * Builder must be zero-initialised; release it with
 * native_builder_free. Returns 0 on success, -1 with errbuf set
 * on failure (the Builder is then partially built and must still
 * be freed).
 */
int native_build(const uint8_t *data, size_t size, const VgmHeader *header,
                 Builder *builder, char *errbuf, size_t errbuf_size);
/* Write the seven NativePerformance CSV dumps for a built
 * Builder (py/native_music.py's NativePerformance.dump). */
int native_dump(const Builder *b, const char *outdir, const char *stem);
void native_builder_free(Builder *builder);

#endif /* VGM2MML_NATIVE_H */
