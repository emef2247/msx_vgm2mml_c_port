/*
 * nattrace.c - Per-chip native trace analyses (the _fm_trace /
 * dump side of py/native_imports/source.py's analyze_source).
 *
 * Registers CSVs are written for every active FM chip; the state
 * reconstruction covers opm (natopm.c), opna (natopna.c), opn
 * (natopn.c) and opn2 (natopn2.c), and the DCSG command analysis
 * lives in natdcsg.c, and the MSM6258 analysis in natmsm6258.c.
 * The remaining PCM-domain chips (msm6295, segapcm, c140) have no
 * ported analysis yet and are reported analysis_available=false
 * with no error entry.
 */
#include <stdio.h>
#include <string.h>

#include "csvw.h"
#include "jsonw.h"
#include "natdcsg.h"
#include "natdiag.h"
#include "natmsm6258.h"
#include "natopm.h"
#include "natopna.h"
#include "natopn.h"
#include "natopn2.h"
#include "util.h"

static const char *chip_type_for(const char *chip, uint32_t clock_raw)
{
    if (strcmp(chip, "opm") == 0)
        return (clock_raw & 0x80000000u) ? "YM2164" : "YM2151";
    if (strcmp(chip, "opna") == 0)
        return "YM2608";
    if (strcmp(chip, "opn") == 0)
        return "YM2203";
    return "YM2612";
}

static int write_chip_of(int cmd, const char *chip)
{
    const char *found = NULL;
    switch (cmd) {
    case 0x54: case 0xa4: found = "opm"; break;
    case 0x56: case 0x57: case 0xa6: case 0xa7: found = "opna"; break;
    case 0x52: case 0x53: case 0xa2: case 0xa3: found = "opn2"; break;
    case 0x55: found = "opn"; break;
    default: break;
    }
    return found && strcmp(found, chip) == 0;
}

static int fm_trace(const uint8_t *raw, const NatDiag *diag,
                    const char *chip, const char *outdir,
                    const char *stem, JVal *chip_issues, char **err)
{
    FmRow *rows = NULL;
    size_t n = 0, cap = 0, i;
    uint32_t clock_raw, clock;
    const char *chip_type;
    char name[1024], path[1200];
    int with_port = strcmp(chip, "opna") == 0 || strcmp(chip, "opn2") == 0;
    int rc = -1;

    *err = NULL;
    if (strcmp(chip, "opm") == 0)
        clock_raw = diag->opm_clock_raw;
    else if (strcmp(chip, "opna") == 0)
        clock_raw = diag->opna_clock_raw;
    else if (strcmp(chip, "opn") == 0)
        clock_raw = diag->opn_clock_raw;
    else
        clock_raw = diag->opn2_clock_raw;
    clock = clock_raw & 0x3fffffffu;
    chip_type = chip_type_for(chip, clock_raw);
    for (i = 0; i < diag->n_events; i++) {
        const NatEvent *e = &diag->events[i];
        FmRow *row;
        if (!write_chip_of(e->command, chip))
            continue;
        if (n == cap) {
            cap = cap ? cap * 2 : 128;
            rows = (FmRow *)xrealloc(rows, cap * sizeof *rows);
        }
        row = &rows[n++];
        row->event_id = (long long)i;
        row->address = e->address;
        row->command = e->command;
        row->instance = (e->command == 0xa4 || e->command == 0xa6
                         || e->command == 0xa7 || e->command == 0xa2
                         || e->command == 0xa3) ? 1 : 0;
        row->chip_type = chip_type;
        row->clock_hz = clock;
        row->clock_raw = clock_raw;
        row->reg = raw[e->address + 1];
        row->data = raw[e->address + 2];
        row->port = (e->command == 0x57 || e->command == 0xa7
                     || e->command == 0x53 || e->command == 0xa3) ? 1 : 0;
        row->ch = -1;
        row->vgmticks = e->vgmticks;
    }
    /* Channel assignment is chip-specific. */
    if (strcmp(chip, "opm") == 0) {
        for (i = 0; i < n; i++)
            rows[i].ch = natopm_register_channel(rows[i].reg, rows[i].data);
    } else if (strcmp(chip, "opna") == 0) {
        for (i = 0; i < n; i++)
            rows[i].ch = natopna_register_channel(rows[i].reg,
                                                  rows[i].data,
                                                  rows[i].port);
    } else if (strcmp(chip, "opn") == 0) {
        for (i = 0; i < n; i++)
            rows[i].ch = natopn_register_channel(rows[i].reg,
                                                 rows[i].data, 0);
    } else if (strcmp(chip, "opn2") == 0) {
        for (i = 0; i < n; i++)
            rows[i].ch = natopn2_register_channel(rows[i].reg,
                                                  rows[i].data,
                                                  rows[i].port);
    }
    snprintf(name, sizeof name, "%s.native.%s.registers.csv", stem, chip);
    csvw_join(path, sizeof path, outdir, name);
    {
        FILE *fp = fopen(path, "wb");
        static const char *fields[] = {
            "event_id", "source_event_id", "original_event_id", "address",
            "command", "chip_instance", "chip_type", "clock_hz", "clock_raw",
            "ch", "register", "data", "vgmticks", "loop_iteration",
            "original_vgmticks"
        };
        size_t k;
        if (fp) {
            for (k = 0; k < 15; k++)
                csvw_field(fp, fields[k], k == 0);
            if (with_port)
                csvw_field(fp, "port", 0);
            csvw_endl(fp);
            for (i = 0; i < n; i++) {
                const FmRow *row = &rows[i];
                csvw_int(fp, row->event_id, 1);
                csvw_int(fp, row->event_id, 0);
                csvw_int(fp, row->event_id, 0);
                csvw_int(fp, (long long)row->address, 0);
                csvw_int(fp, row->command, 0);
                csvw_int(fp, row->instance, 0);
                csvw_field(fp, row->chip_type, 0);
                csvw_int(fp, (long long)row->clock_hz, 0);
                csvw_int(fp, (long long)row->clock_raw, 0);
                if (row->ch < 0)
                    csvw_field(fp, "", 0);
                else
                    csvw_int(fp, row->ch, 0);
                csvw_int(fp, row->reg, 0);
                csvw_int(fp, row->data, 0);
                csvw_int(fp, (long long)row->vgmticks, 0);
                csvw_int(fp, 0, 0);
                csvw_int(fp, (long long)row->vgmticks, 0);
                if (with_port)
                    csvw_int(fp, row->port, 0);
                csvw_endl(fp);
            }
            fclose(fp);
        }
    }
    if (strcmp(chip, "opm") == 0) {
        char states[1200], segments[1200];
        snprintf(name, sizeof name, "%s.native.opm.states.csv", stem);
        csvw_join(states, sizeof states, outdir, name);
        snprintf(name, sizeof name, "%s.native.opm.segments.csv", stem);
        csvw_join(segments, sizeof segments, outdir, name);
        rc = natopm_dump(rows, n, diag->source_end_sample, states,
                         segments, err);
    } else if (strcmp(chip, "opna") == 0) {
        char states[1200], segments[1200], unmodeled[1200];
        snprintf(name, sizeof name, "%s.native.opna.states.csv", stem);
        csvw_join(states, sizeof states, outdir, name);
        snprintf(name, sizeof name, "%s.native.opna.segments.csv", stem);
        csvw_join(segments, sizeof segments, outdir, name);
        snprintf(name, sizeof name, "%s.native.opna.unmodeled.csv",
                 stem);
        csvw_join(unmodeled, sizeof unmodeled, outdir, name);
        rc = natopna_dump(rows, n, diag->source_end_sample, states,
                          segments, unmodeled, chip_issues, err);
    } else if (strcmp(chip, "opn") == 0) {
        char states[1200], segments[1200], unmodeled[1200];
        snprintf(name, sizeof name, "%s.native.opn.states.csv", stem);
        csvw_join(states, sizeof states, outdir, name);
        snprintf(name, sizeof name, "%s.native.opn.segments.csv", stem);
        csvw_join(segments, sizeof segments, outdir, name);
        snprintf(name, sizeof name, "%s.native.opn.unmodeled.csv",
                 stem);
        csvw_join(unmodeled, sizeof unmodeled, outdir, name);
        rc = natopn_dump(rows, n, diag->source_end_sample, states,
                         segments, unmodeled, chip_issues, err);
    } else if (strcmp(chip, "opn2") == 0) {
        char states[1200], segments[1200], unmodeled[1200];
        snprintf(name, sizeof name, "%s.native.opn2.states.csv", stem);
        csvw_join(states, sizeof states, outdir, name);
        snprintf(name, sizeof name, "%s.native.opn2.segments.csv",
                 stem);
        csvw_join(segments, sizeof segments, outdir, name);
        snprintf(name, sizeof name, "%s.native.opn2.unmodeled.csv",
                 stem);
        csvw_join(unmodeled, sizeof unmodeled, outdir, name);
        rc = natopn2_dump(rows, n, diag->source_end_sample, states,
                          segments, unmodeled, chip_issues, err);
    }
    free(rows);
    return rc;
}

int nattrace_run(const uint8_t *raw, size_t size, const NatDiag *diag,
                 const char *outdir, const char *stem,
                 JVal *errors, JVal *issues, JVal *available)
{
    static const char *const chips[9] = {
        "opm", "opna", "dcsg", "msm6258", "msm6295", "segapcm",
        "c140", "opn2", "opn"
    };
    size_t i, k;
    (void)size;
    for (k = 0; k < 9; k++) {
        const char *chip = chips[k];
        int active = 0, ok = 0;
        for (i = 0; i < diag->n_active; i++)
            if (strcmp(diag->active_chips[i], chip) == 0)
                active = 1;
        if (active && (strcmp(chip, "opm") == 0 || strcmp(chip, "opna") == 0
                       || strcmp(chip, "opn2") == 0
                       || strcmp(chip, "opn") == 0)) {
            char *err = NULL;
            JVal *chip_issues = jv_array();
            if (fm_trace(raw, diag, chip, outdir, stem, chip_issues,
                         &err) == 0) {
                ok = 1;
                if (chip_issues->n > 0) {
                    /* interpretation_issues is a per-chip dict,
                     * present only for chips with issues. */
                    jv_set(issues, chip, chip_issues);
                    chip_issues = NULL;
                }
            } else if (err) {
                JVal *entry = jv_object();
                jv_set(entry, "error_type", jv_string("ValueError"));
                jv_set(entry, "detail", jv_string(err));
                jv_set(entry, "native_commands_retained", jv_bool(1));
                jv_set(errors, chip, entry);
            }
            if (chip_issues)
                jv_free(chip_issues);
            free(err);
        }
        if (active && strcmp(chip, "dcsg") == 0) {
            char *err = NULL;
            if (natdcsg_dump(raw, diag, outdir, stem, issues,
                             &err) == 0) {
                ok = 1;
            } else if (err) {
                JVal *entry = jv_object();
                jv_set(entry, "error_type", jv_string("ValueError"));
                jv_set(entry, "detail", jv_string(err));
                jv_set(entry, "native_commands_retained", jv_bool(1));
                jv_set(errors, chip, entry);
            }
            free(err);
        }
        if (active && strcmp(chip, "msm6258") == 0) {
            char *err = NULL;
            if (natmsm6258_dump(raw, size, diag, outdir, stem, issues,
                                &err) == 0) {
                ok = 1;
            } else if (err) {
                JVal *entry = jv_object();
                jv_set(entry, "error_type", jv_string("ValueError"));
                jv_set(entry, "detail", jv_string(err));
                jv_set(entry, "native_commands_retained", jv_bool(1));
                jv_set(errors, chip, entry);
            }
            free(err);
        }
        jv_set(available, chip, jv_bool(ok));
    }
    return 0;
}
