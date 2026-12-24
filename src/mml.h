/*
 * mml.h - MML utilities and per-chip compress-MML rendering
 * (milestone 5 of the C port).
 *
 * The utilities mirror py/mml_utils.py (tone table, tick/length
 * conversion, MGS note tokens, text compression). The renderers
 * mirror the debug=False compress outputs of py/opll_mml.py
 * (process_opll_csv), py/psg_mml.py (write_psg_mml) and
 * py/scc_mml.py (write_scc_mml): the two files each stage always
 * writes, <stem>.<chip>.pass3.compress.MGS_pct.mml and
 * <stem>.<chip>.pass3.compress.MGS.mml.
 */
#ifndef VGM2MML_MML_H
#define VGM2MML_MML_H

#include "opll.h"
#include "psgscc.h"
#include "segment.h"

/* py/mml_utils.get_ticks: ceil(t * 60), with the Tcl quirk that a
 * result of 1 becomes 0. */
long mml_get_ticks(double t);

/* py/mml_utils.get_tone: tone string ("o3c+", "r") for a period
 * register value, via the REG2TONE table with nearest-higher
 * fallback. Returns a static string. */
const char *mml_get_tone(long reg);
long mml_get_octave(long reg);
const char *mml_get_scale(long reg);

/*
 * Write the two OPLL compress MML files into outdir. segs is the
 * milestone-3 segment list; opll supplies the voice CSV rows the
 * voice-id assignment reads; opll_mode mirrors
 * py/opll_mode.mode_from_trace over the trace rows.
 * Returns 0 on success.
 */
int mml_write_opll_compress(const char *outdir, const char *stem,
                            const SegmentList *segs,
                            const OpllState *opll, int opll_mode);

/* Write the four debug-only OPLL MML variant files into outdir
 * (milestone 10). */
int mml_write_opll_debug(const char *outdir, const char *stem,
                         const SegmentList *segs,
                         const OpllState *opll, int opll_mode);

/* Write <stem>.opll.pass0.csv (milestone 10). */
int mml_write_opll_pass0(const char *outdir, const char *stem,
                         const SegmentList *segs,
                         const OpllState *opll, int opll_mode);

/* Write the two PSG compress MML files into outdir. */
int mml_write_psg_compress(const char *outdir, const char *stem,
                           const ChipSegSet *set);

/* Write the two SCC compress MML files into outdir. */
int mml_write_scc_compress(const char *outdir, const char *stem,
                           const ChipSegSet *set);

/* Write the four debug-only PSG / SCC MML variant files into
 * outdir (milestone 10). */
int mml_write_psg_debug(const char *outdir, const char *stem,
                        const ChipSegSet *set);
int mml_write_scc_debug(const char *outdir, const char *stem,
                        const ChipSegSet *set);

#endif /* VGM2MML_MML_H */
