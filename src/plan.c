/*
 * plan.c - see plan.h.  The dump mirrors py/musical_plan.py's
 * MusicalPlan.dump: asdict-shaped JSON (indent=2, ensure_ascii)
 * and DictWriter CSVs whose tuple values are compact json.dumps
 * text with default (ensure_ascii) escaping.
 */
#include "plan.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "csvw.h"
#include "util.h"

void plan_init(Plan *plan)
{
    memset(plan, 0, sizeof *plan);
    plan->patterns = jv_array();
    plan->decisions = jv_array();
    plan->metadata = jv_array();
}

static void unit_dispose(PlanUnit *u)
{
    free(u->unit_id);
    free(u->chip);
    free(u->articulation);
    free(u->source_indices);
    {
        size_t i;
        for (i = 0; i < u->n_gate_ids; i++)
            free(u->gate_ids[i]);
    }
    free(u->gate_ids);
    if (u->parameters)
        jv_free(u->parameters);
    memset(u, 0, sizeof *u);
}

static void control_dispose(PlanControl *c)
{
    free(c->chip);
    free(c->kind);
    free(c->value);
    free(c->unit_id);
    free(c->source_indices);
    free(c->origin);
    memset(c, 0, sizeof *c);
}

void plan_free(Plan *plan)
{
    size_t i;
    for (i = 0; i < plan->n_units; i++)
        unit_dispose(&plan->units[i]);
    free(plan->units);
    for (i = 0; i < plan->n_controls; i++)
        control_dispose(&plan->controls[i]);
    free(plan->controls);
    for (i = 0; i < plan->n_clocks; i++)
        free(plan->clock_chips[i]);
    free(plan->clock_chips);
    free(plan->clock_hz);
    if (plan->patterns)
        jv_free(plan->patterns);
    if (plan->decisions)
        jv_free(plan->decisions);
    if (plan->metadata)
        jv_free(plan->metadata);
    memset(plan, 0, sizeof *plan);
}

void plan_add_unit(Plan *plan, PlanUnit *unit)
{
    if (plan->n_units == plan->cap_units) {
        plan->cap_units = plan->cap_units ? plan->cap_units * 2 : 16;
        plan->units = (PlanUnit *)xrealloc(plan->units,
                                           plan->cap_units * sizeof *plan->units);
    }
    plan->units[plan->n_units++] = *unit;
    memset(unit, 0, sizeof *unit);
}

void plan_add_control(Plan *plan, PlanControl *ctl)
{
    if (plan->n_controls == plan->cap_controls) {
        plan->cap_controls = plan->cap_controls ? plan->cap_controls * 2 : 32;
        plan->controls = (PlanControl *)xrealloc(
            plan->controls, plan->cap_controls * sizeof *plan->controls);
    }
    plan->controls[plan->n_controls++] = *ctl;
    memset(ctl, 0, sizeof *ctl);
}

void plan_add_clock(Plan *plan, const char *chip, long hz)
{
    size_t i;
    for (i = 0; i < plan->n_clocks; i++)
        if (strcmp(plan->clock_chips[i], chip) == 0) {
            plan->clock_hz[i] = hz;
            return;
        }
    plan->clock_chips = (char **)xrealloc(
        plan->clock_chips, (plan->n_clocks + 1) * sizeof *plan->clock_chips);
    plan->clock_hz = (long *)xrealloc(plan->clock_hz,
                                      (plan->n_clocks + 1) * sizeof *plan->clock_hz);
    plan->clock_chips[plan->n_clocks] = xstrdup(chip);
    plan->clock_hz[plan->n_clocks] = hz;
    plan->n_clocks++;
}

void plan_meta_set(Plan *plan, const char *key, JVal *value)
{
    JVal *pair = jv_array();
    jv_push(pair, jv_string(key));
    jv_push(pair, value);
    jv_push(plan->metadata, pair);
}

const JVal *plan_meta_get(const Plan *plan, const char *key)
{
    size_t i;
    if (!plan->metadata)
        return NULL;
    for (i = plan->metadata->n; i-- > 0;) {
        const JVal *pair = plan->metadata->items[i];
        if (pair->kind == JV_ARRAY && pair->n >= 2 &&
            pair->items[0]->kind == JV_STRING &&
            strcmp(pair->items[0]->text, key) == 0)
            return pair->items[1];
    }
    return NULL;
}

void plan_combine(Plan *out, Plan **plans, size_t n_plans)
{
    size_t i;
    plan_init(out);
    if (!n_plans)
        return;
    out->end_sample = plans[0]->end_sample;
    out->source_end_sample = plans[0]->source_end_sample;
    for (i = 0; i < n_plans; i++) {
        Plan *p = plans[i];
        size_t j;
        for (j = 0; j < p->n_units; j++)
            plan_add_unit(out, &p->units[j]);
        free(p->units);
        p->units = NULL;
        p->n_units = p->cap_units = 0;
        for (j = 0; j < p->n_controls; j++)
            plan_add_control(out, &p->controls[j]);
        free(p->controls);
        p->controls = NULL;
        p->n_controls = p->cap_controls = 0;
        if (p->end_sample > out->end_sample)
            out->end_sample = p->end_sample;
        if (p->source_end_sample > out->source_end_sample)
            out->source_end_sample = p->source_end_sample;
        for (j = 0; j < p->n_clocks; j++)
            plan_add_clock(out, p->clock_chips[j], p->clock_hz[j]);
        if (p->has_loop) {
            out->has_loop = 1;
            out->song_loop_sample = p->song_loop_sample;
        }
        if (p->patterns) {
            for (j = 0; j < p->patterns->n; j++)
                jv_push(out->patterns, jv_clone(p->patterns->items[j]));
        }
        if (p->decisions) {
            for (j = 0; j < p->decisions->n; j++)
                jv_push(out->decisions, jv_clone(p->decisions->items[j]));
        }
        if (p->metadata && p->metadata->n) {
            char key[32];
            JVal *pair = jv_array();
            snprintf(key, sizeof key, "component_%zu", i);
            jv_push(pair, jv_string(key));
            jv_push(pair, p->metadata);
            p->metadata = NULL;
            jv_push(out->metadata, pair);
        }
        plan_free(p);
    }
    /* chip_clocks are stored sorted by chip name (combine sorts
     * the merged clock dict by key). */
    {
        size_t a, b;
        for (a = 0; a < out->n_clocks; a++)
            for (b = a + 1; b < out->n_clocks; b++)
                if (strcmp(out->clock_chips[b], out->clock_chips[a]) < 0) {
                    char *tc = out->clock_chips[a];
                    long th = out->clock_hz[a];
                    out->clock_chips[a] = out->clock_chips[b];
                    out->clock_hz[a] = out->clock_hz[b];
                    out->clock_chips[b] = tc;
                    out->clock_hz[b] = th;
                }
    }
}

/* ---------------------------------------------------------------- */
/* dump()                                                            */
/* ---------------------------------------------------------------- */

static JVal *long_array(const long *v, size_t n)
{
    JVal *arr = jv_array();
    size_t i;
    for (i = 0; i < n; i++)
        jv_push(arr, jv_int(v[i]));
    return arr;
}

static JVal *str_array(char *const *v, size_t n)
{
    JVal *arr = jv_array();
    size_t i;
    for (i = 0; i < n; i++)
        jv_push(arr, jv_string(v[i]));
    return arr;
}

static JVal *unit_json(const PlanUnit *u)
{
    JVal *o = jv_object();
    jv_set(o, "unit_id", jv_string(u->unit_id));
    jv_set(o, "chip", jv_string(u->chip));
    jv_set(o, "channel", jv_int(u->channel));
    jv_set(o, "start_sample", jv_int(u->start_sample));
    jv_set(o, "end_sample", jv_int(u->end_sample));
    jv_set(o, "rest", jv_bool(u->rest));
    jv_set(o, "articulation", jv_string(u->articulation));
    jv_set(o, "source_indices", long_array(u->source_indices, u->n_indices));
    if (u->has_source_start)
        jv_set(o, "source_start", jv_int(u->source_start));
    else
        jv_set(o, "source_start", jv_null());
    if (u->has_source_end)
        jv_set(o, "source_end", jv_int(u->source_end));
    else
        jv_set(o, "source_end", jv_null());
    jv_set(o, "gate_ids", str_array(u->gate_ids, u->n_gate_ids));
    jv_set(o, "parameters",
           u->parameters ? jv_clone(u->parameters) : jv_array());
    return o;
}

static JVal *control_json(const PlanControl *c)
{
    JVal *o = jv_object();
    jv_set(o, "sample", jv_int(c->sample));
    jv_set(o, "chip", jv_string(c->chip));
    if (c->has_channel)
        jv_set(o, "channel", jv_int(c->channel));
    else
        jv_set(o, "channel", jv_null());
    jv_set(o, "kind", jv_string(c->kind));
    jv_set(o, "value", long_array(c->value, c->n_value));
    jv_set(o, "order", jv_int(c->order));
    if (c->unit_id)
        jv_set(o, "unit_id", jv_string(c->unit_id));
    else
        jv_set(o, "unit_id", jv_null());
    if (c->has_source_sample)
        jv_set(o, "source_sample", jv_int(c->source_sample));
    else
        jv_set(o, "source_sample", jv_null());
    if (c->has_source_event)
        jv_set(o, "source_event_id", jv_int(c->source_event_id));
    else
        jv_set(o, "source_event_id", jv_null());
    jv_set(o, "source_indices",
           long_array(c->source_indices, c->n_indices));
    jv_set(o, "origin", jv_string(c->origin));
    return o;
}

typedef struct {
    const PlanControl *ctl;
    size_t index;
} OrderedCtl;

static int ordered_cmp(const void *a, const void *b)
{
    const OrderedCtl *x = (const OrderedCtl *)a;
    const OrderedCtl *y = (const OrderedCtl *)b;
    if (x->ctl->sample != y->ctl->sample)
        return x->ctl->sample < y->ctl->sample ? -1 : 1;
    if (x->ctl->order != y->ctl->order)
        return x->ctl->order < y->ctl->order ? -1 : 1;
    if (x->index != y->index)
        return x->index < y->index ? -1 : 1;
    return 0;
}

/* Compact json.dumps text of a fresh JVal (freed here). */
static char *dumps_owned(JVal *value)
{
    char *text = jv_dumps(value, 0, 1);
    jv_free(value);
    return text;
}

static int write_units_csv(const Plan *plan, const char *path)
{
    FILE *fp = fopen(path, "wb");
    size_t i;
    static const char *hdr[] = {
        "unit_id", "chip", "channel", "start_sample", "end_sample",
        "rest", "articulation", "source_indices", "source_start",
        "source_end", "gate_ids", "parameters"
    };
    if (!fp)
        return -1;
    for (i = 0; i < sizeof hdr / sizeof *hdr; i++)
        csvw_field(fp, hdr[i], i == 0);
    csvw_endl(fp);
    for (i = 0; i < plan->n_units; i++) {
        const PlanUnit *u = &plan->units[i];
        char *text;
        csvw_field(fp, u->unit_id, 1);
        csvw_field(fp, u->chip, 0);
        csvw_int(fp, u->channel, 0);
        csvw_int(fp, u->start_sample, 0);
        csvw_int(fp, u->end_sample, 0);
        csvw_field(fp, u->rest ? "True" : "False", 0);
        csvw_field(fp, u->articulation, 0);
        text = dumps_owned(long_array(u->source_indices, u->n_indices));
        csvw_field(fp, text, 0);
        free(text);
        if (u->has_source_start)
            csvw_int(fp, u->source_start, 0);
        else
            csvw_field(fp, "", 0);
        if (u->has_source_end)
            csvw_int(fp, u->source_end, 0);
        else
            csvw_field(fp, "", 0);
        text = dumps_owned(str_array(u->gate_ids, u->n_gate_ids));
        csvw_field(fp, text, 0);
        free(text);
        text = u->parameters ? jv_dumps(u->parameters, 0, 1)
                             : dumps_owned(jv_array());
        csvw_field(fp, text, 0);
        free(text);
        csvw_endl(fp);
    }
    fclose(fp);
    return 0;
}

static int write_controls_csv(const Plan *plan, const char *path)
{
    FILE *fp = fopen(path, "wb");
    size_t i;
    OrderedCtl *ordered;
    static const char *hdr[] = {
        "sample", "chip", "channel", "kind", "value", "order",
        "unit_id", "source_sample", "source_event_id",
        "source_indices", "origin"
    };
    if (!fp)
        return -1;
    for (i = 0; i < sizeof hdr / sizeof *hdr; i++)
        csvw_field(fp, hdr[i], i == 0);
    csvw_endl(fp);
    ordered = (OrderedCtl *)xmalloc((plan->n_controls ? plan->n_controls : 1) *
                                    sizeof *ordered);
    for (i = 0; i < plan->n_controls; i++) {
        ordered[i].ctl = &plan->controls[i];
        ordered[i].index = i;
    }
    qsort(ordered, plan->n_controls, sizeof *ordered, ordered_cmp);
    for (i = 0; i < plan->n_controls; i++) {
        const PlanControl *c = ordered[i].ctl;
        char *text;
        csvw_int(fp, c->sample, 1);
        csvw_field(fp, c->chip, 0);
        if (c->has_channel)
            csvw_int(fp, c->channel, 0);
        else
            csvw_field(fp, "", 0);
        csvw_field(fp, c->kind, 0);
        text = dumps_owned(long_array(c->value, c->n_value));
        csvw_field(fp, text, 0);
        free(text);
        csvw_int(fp, c->order, 0);
        csvw_field(fp, c->unit_id ? c->unit_id : "", 0);
        if (c->has_source_sample)
            csvw_int(fp, c->source_sample, 0);
        else
            csvw_field(fp, "", 0);
        if (c->has_source_event)
            csvw_int(fp, c->source_event_id, 0);
        else
            csvw_field(fp, "", 0);
        text = dumps_owned(long_array(c->source_indices, c->n_indices));
        csvw_field(fp, text, 0);
        free(text);
        csvw_field(fp, c->origin, 0);
        csvw_endl(fp);
    }
    free(ordered);
    fclose(fp);
    return 0;
}

int plan_dump(const Plan *plan, const char *outdir, const char *stem)
{
    char name[1024], path[1200];
    JVal *data = jv_object();
    JVal *units = jv_array();
    JVal *controls = jv_array();
    JVal *clocks = jv_array();
    size_t i;
    int rc = 0;

    for (i = 0; i < plan->n_units; i++)
        jv_push(units, unit_json(&plan->units[i]));
    jv_set(data, "units", units);
    for (i = 0; i < plan->n_controls; i++)
        jv_push(controls, control_json(&plan->controls[i]));
    jv_set(data, "controls", controls);
    jv_set(data, "end_sample", jv_int(plan->end_sample));
    jv_set(data, "source_end_sample", jv_int(plan->source_end_sample));
    for (i = 0; i < plan->n_clocks; i++) {
        JVal *pair = jv_array();
        jv_push(pair, jv_string(plan->clock_chips[i]));
        jv_push(pair, jv_int(plan->clock_hz[i]));
        jv_push(clocks, pair);
    }
    jv_set(data, "chip_clocks", clocks);
    if (plan->has_loop)
        jv_set(data, "song_loop_sample", jv_int(plan->song_loop_sample));
    else
        jv_set(data, "song_loop_sample", jv_null());
    jv_set(data, "patterns",
           plan->patterns ? jv_clone(plan->patterns) : jv_array());
    jv_set(data, "decisions",
           plan->decisions ? jv_clone(plan->decisions) : jv_array());
    jv_set(data, "metadata",
           plan->metadata ? jv_clone(plan->metadata) : jv_array());
    if (plan->has_source_performance) {
        const JVal *ref = plan_meta_get(plan, "source_performance_ref");
        if (ref)
            jv_set(data, "source_performance_ref", jv_clone(ref));
        else {
            char fallback[1024];
            snprintf(fallback, sizeof fallback, "%s.native_music.json",
                     stem);
            jv_set(data, "source_performance_ref", jv_string(fallback));
        }
    }
    if (plan->has_score_guide) {
        const JVal *ref = plan_meta_get(plan, "score_guide_ref");
        if (ref)
            jv_set(data, "score_guide_ref", jv_clone(ref));
        else {
            char fallback[1024];
            snprintf(fallback, sizeof fallback, "%s.score_guide.json",
                     stem);
            jv_set(data, "score_guide_ref", jv_string(fallback));
        }
    }
    jv_set(data, "sample_rate", jv_int(44100));
    jv_set(data, "interval_convention", jv_string("half_open"));
    jv_set(data, "curve_interpolation", jv_string("piecewise_constant"));
    jv_set(data, "patterns_executable", jv_bool(0));

    snprintf(name, sizeof name, "%s.musical_plan.json", stem);
    csvw_join(path, sizeof path, outdir, name);
    if (jv_write_file(path, data) != 0)
        rc = -1;
    jv_free(data);
    snprintf(name, sizeof name, "%s.musical_plan.units.csv", stem);
    csvw_join(path, sizeof path, outdir, name);
    rc |= write_units_csv(plan, path);
    snprintf(name, sizeof name, "%s.musical_plan.controls.csv", stem);
    csvw_join(path, sizeof path, outdir, name);
    rc |= write_controls_csv(plan, path);
    return rc;
}
