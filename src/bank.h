/*
 * bank.h - the production_v110 envelope bank and PSG/SCC target
 * renderer (py/production_v110/mml_envelopes.py and
 * py/production_v110/pre_envelope_loops.py), milestone 6.
 *
 * Curves are Key tuples of (volume, length) pairs. The bank's
 * curves dict is kept in registration order; aliases map a curve
 * to the number of a registered curve it is a tick-exact prefix of.
 */
#ifndef VGM2MML_BANK_H
#define VGM2MML_BANK_H

#include <stddef.h>

#include "loopplan.h"
#include "perf.h"
#include "util.h"

typedef struct {
    KeyIntern intern;           /* curve key -> intern id */
    long *numbers;              /* intern id -> curve number or -1 */
    long *alias;                /* intern id -> alias number or -1 */
    size_t intern_cap;
    long *order;                /* intern ids in registration order */
    size_t norder, caporder;
    int prepared;
} EnvBank;

void bank_init(EnvBank *bank);
void bank_free(EnvBank *bank);
/* select() over (curve, count) pairs in Counter order. */
void bank_select(EnvBank *bank, Key **curves, const long *counts, size_t n);
/* definitions(used): appends the @e lines for the used curve
 * numbers (registration order) to lines. */
void bank_definitions(const EnvBank *bank, const long *used, size_t n_used,
                      StrVec *lines);
/* Number for a curve: registered number, else alias, else -1. */
long bank_curve_number(const EnvBank *bank, const Key *curve);
/* Lookup distinguishing a registered/aliased curve from an
 * unknown one (the Python curves.get(curve, aliases.get(curve))
 * chain): returns 1 and sets *out when the curve is known. */
int bank_curve_lookup(const EnvBank *bank, const Key *curve, long *out);

/* envelope_data() text for a curve key (malloc'd). */
char *bank_envelope_data(const Key *curve);

/* prepare(): one SourceLoopPlan per performance channel plus the
 * representative note indices. */
typedef struct {
    int ch;
    SourcePlan *plan;
    size_t *representatives;    /* note indices */
    size_t nrepresentatives;
} ChannelPlan;

typedef struct {
    ChannelPlan *chs;
    size_t nchs;
} PreparedPerf;

int bank_prepare(const Perf *perf, PreparedPerf *out);
void bank_prepared_free(PreparedPerf *prepared);

/* render() with source_plans: returns the target MML text
 * (malloc'd), or NULL on a plan-render failure. waveforms are the
 * SCC waveform registry (hex strings); ignored for PSG. */
char *bank_render(const Perf *perf, const PreparedPerf *prepared,
                  EnvBank *bank, char **waveforms, size_t n_waveforms);

/* Dump context for one chip's flush render (milestone 10): the
 * render additionally writes the target_notes / source_loops /
 * performed / hw_envelope / melody projection dumps and annotates
 * the legacy segments.csv, mirroring the dump_path behaviour of
 * production_v110/mml_envelopes.render(). */
typedef struct {
    const char *outdir;
    const char *stem;
    const char *chip;              /* "psg" / "scc" */
    const ChipSegSet *segments;     /* legacy segments (annotations) */
} BankDump;

char *bank_render_d(const Perf *perf, const PreparedPerf *prepared,
                    EnvBank *bank, char **waveforms, size_t n_waveforms,
                    const BankDump *dump);

#endif /* VGM2MML_BANK_H */
