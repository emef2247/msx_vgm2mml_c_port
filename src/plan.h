/*
 * plan.h - The MusicalPlan data model and its dump
 * (py/musical_plan.py), milestone 9 step 6.
 *
 * Units and controls are kept as vectors; parameters, patterns,
 * decisions and metadata are carried as JSON values (JV_ARRAY
 * trees) because their shapes are heterogeneous and the dump is
 * the only consumer.  Metadata is an array of [key, value] pairs
 * in insertion order, mirroring the Python tuple of pairs.
 */
#ifndef VGM2MML_PLAN_H
#define VGM2MML_PLAN_H

#include <stddef.h>

#include "jsonw.h"

typedef struct {
    char   *unit_id;
    char   *chip;
    long    channel;
    long long start_sample, end_sample;
    int     rest;
    char   *articulation;
    long   *source_indices;
    size_t  n_indices;
    int     has_source_start;
    long long source_start;
    int     has_source_end;
    long long source_end;
    char  **gate_ids;
    size_t  n_gate_ids;
    JVal   *parameters;     /* JV_ARRAY (owned) */
} PlanUnit;

typedef struct {
    long long sample;
    char   *chip;
    int     has_channel;
    long    channel;
    char   *kind;
    long   *value;
    size_t  n_value;
    long long order;
    char   *unit_id;        /* NULL renders as None */
    int     has_source_sample;
    long long source_sample;
    int     has_source_event;
    long long source_event_id;
    long   *source_indices;
    size_t  n_indices;
    char   *origin;
} PlanControl;

typedef struct {
    PlanUnit    *units;
    size_t       n_units, cap_units;
    PlanControl *controls;
    size_t       n_controls, cap_controls;
    long long    end_sample, source_end_sample;
    char       **clock_chips;
    long        *clock_hz;
    size_t       n_clocks;
    int          has_loop;
    long long    song_loop_sample;
    JVal        *patterns;   /* JV_ARRAY of row arrays (owned) */
    JVal        *decisions;  /* JV_ARRAY (owned) */
    JVal        *metadata;   /* JV_ARRAY of [key, value] (owned) */
    int          has_source_performance;
    int          has_score_guide;
} Plan;

void plan_init(Plan *plan);
void plan_free(Plan *plan);
void plan_add_unit(Plan *plan, PlanUnit *unit);       /* takes over */
void plan_add_control(Plan *plan, PlanControl *ctl);  /* takes over */
void plan_add_clock(Plan *plan, const char *chip, long hz);
void plan_meta_set(Plan *plan, const char *key, JVal *value);
const JVal *plan_meta_get(const Plan *plan, const char *key);

/* combine() of py/musical_plan.py over already-built component
 * plans (which are consumed). */
void plan_combine(Plan *out, Plan **plans, size_t n_plans);

/* dump(): <stem>.musical_plan.json + .units.csv + .controls.csv
 * under outdir.  stem here is the full dump stem (the caller
 * passes "<song>.mgs_projection" for the projection dump). */
int plan_dump(const Plan *plan, const char *outdir, const char *stem);

#endif /* VGM2MML_PLAN_H */
