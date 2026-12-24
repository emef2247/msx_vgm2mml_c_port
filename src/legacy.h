/*
 * legacy.h - main()'s _convert_mgs stage for the production debug
 * route (milestone 10): the per-chip legacy pipelines with every
 * debug dump, the envelope-bank flush, the OPLL pipeline, the
 * envelope-tie compensation with its partition fallback, and the
 * merged MML, mirroring py/vgm2mml.py with the production argument
 * set.  The two disabled-normalization records main() writes ahead
 * of the stage are produced here as well.
 */
#ifndef VGM2MML_LEGACY_H
#define VGM2MML_LEGACY_H

#include <stddef.h>
#include <stdint.h>

#include "accplan.h"
#include "jsonw.h"
#include "plan.h"
#include "planbuild.h"
#include "vgm.h"

typedef struct {
    int   failed;
    char *error_type;           /* owned, when failed */
    char *detail;               /* owned, when failed */
    /* The values main() reads back into conversion.json on
     * success: the normalization report (the disabled record until
     * normalize_outputs overwrites it) and the envelope tie report
     * (NULL when the tie stage produced none). */
    JVal *normalization;        /* owned */
    JVal *volume_curve_target;  /* owned, may be NULL */
} LegacyResult;

/* shared is the legacy execution plan the rhythm-layout check
 * reads; mapper is the accepted decision mapper normalize_outputs
 * consumes (borrowed, may be NULL).  Returns 0 always;
 * result.failed distinguishes a conversion failure
 * (error_type/detail filled) from success. */
int legacy_convert(const uint8_t *data, size_t size,
                   const VgmHeader *header, const char *outdir,
                   const char *stem, AccPlan *acc, const Plan *shared,
                   const PlanMapper *mapper, int dump_passes,
                   LegacyResult *result);
void legacy_result_free(LegacyResult *result);

#endif /* VGM2MML_LEGACY_H */
