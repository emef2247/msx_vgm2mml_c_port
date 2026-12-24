/*
 * blueprint.h - The score blueprint stage (milestone 9 step 8):
 * py/musical_blueprint.py's score_timing_view + write_blueprint,
 * py/native_blueprint.py's render, py/blueprint_midi.py,
 * py/ndp_blueprint.py, and the MML text finishers they use
 * (py/mml_note_values.py decompose, py/mml_notation.py compact).
 */
#ifndef VGM2MML_BLUEPRINT_H
#define VGM2MML_BLUEPRINT_H

#include <stddef.h>

#include "bperf.h"
#include "jsonw.h"
#include "plan.h"

/* Run score_timing_view (when the plan does not already carry an
 * enabled score_normalization) and write_blueprint into outdir.
 * `plan` is the shared plan (borrowed); `source` is the native
 * performance when one was built (borrowed; NULL selects the
 * legacy plan-derived performance).  On success *report_out
 * receives the write_blueprint report (owned; used by the
 * conversion report) and 0 is returned.  Returns 1 when a Python
 * exception outside write_blueprint's ValueError/OSError net
 * would have propagated (e.g. decompose's meaning assertion);
 * no blueprint files are written in that case beyond what the
 * score timing dump already produced. */
int blueprint_stage(const Plan *plan, const BPerf *source,
                    const char *outdir, const char *stem,
                    JVal **report_out);

#endif /* VGM2MML_BLUEPRINT_H */
