/*
 * merge.h - the merged-MML stages (py/vgm2mml.py's
 * _build_merged_mml, py/production_v110/mml_macros.py,
 * py/production_v110/structured_macros.py, py/mml_format.py,
 * py/macro_budget.py, py/mml_layout.py, py/gd3.py), milestone 6.
 *
 * Only the production v110 macro policy is ported.
 */
#ifndef VGM2MML_MERGE_H
#define VGM2MML_MERGE_H

#include <stddef.h>
#include <stdint.h>

#include "vgm.h"

/* production_v110 compress_macros(). */
char *merge_compress_macros(const char *text);
/* production_v110 structured_macros.enhance_macros(); NULL when
 * the expanded-timeline assertion fails. */
char *merge_enhance_macros(const char *text);

/* One audit row of structured_macros.select() (milestone 10). */
typedef struct {
    long macro_id;
    char *body;                 /* owned */
    long occurrences;
    long estimated_saving;
    int rhythm;
    char *locations;            /* owned JSON text */
} MacroAuditRow;

/* enhance_macros() with the dump_prefix files written:
 * <dump_prefix>.macros.csv and <dump_prefix>.macro_selection.json. */
char *merge_enhance_macros_d(const char *text, const char *dump_prefix);
/* py/mml_format.format_mml() at width 120. */
char *merge_format_mml(const char *text);
/* py/macro_budget.enforce_macro_budget(). */
char *merge_enforce_budget(const char *text, long budget);
/* py/mml_layout.format_mml_loops(). */
char *merge_format_loops(const char *text);

/*
 * _build_merged_mml() with target=True: per-chip target texts
 * (NULL for a missing file), presence flags, the GD3 title and the
 * normalized tempo (-1 for the default 225).
 */
char *merge_build(const char *stem, const char *title, long opll_mode,
                  const char *psg_target, const char *scc_target,
                  const char *opll_target, int has_psg, int has_scc,
                  int has_opll, long tempo);

/* gd3.title_from_gd3(): the title as cp932 bytes (malloc'd);
 * falls back to the stem when there is no usable GD3. Non-Japanese
 * conversion goes through iconv CP932; see merge.c. */
char *gd3_title(const uint8_t *data, size_t size,
                const VgmHeader *header, const char *fallback);

#endif /* VGM2MML_MERGE_H */
