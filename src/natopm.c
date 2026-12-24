/*
 * natopm.c - see natopm.h.  Mirrors py/native_imports/opm.py:
 * OpmRegisterState snapshots, the build_segments close rules
 * (intervals split on a changed snapshot or on writes to
 * registers 1 / 0x14) and _flatten's exact column order.
 */
#include "natopm.h"

#include <stdio.h>
#include <string.h>

#include "csvw.h"
#include "util.h"

typedef struct { int has; long v; } NI;

static NI ni_none(void) { NI n; n.has = 0; n.v = 0; return n; }
static NI ni_of(long v) { NI n; n.has = 1; n.v = v; return n; }
static NI ni_bits(NI value, int shift, long mask)
{
    if (!value.has)
        return ni_none();
    return ni_of((value.v >> shift) & mask);
}

typedef struct {
    NI dt1, mul, tl, ks, ar, am_enabled, d1r, dt2, d2r, d1l, rr;
} OpmOp;

typedef struct {
    long key_mask;
    NI key_register_raw, kc_raw, kf_raw, octave;
    int note;               /* -1 = None, else 0..11 */
    NI kf, algorithm, feedback, left_enabled, right_enabled, pms, ams;
    OpmOp ops[4];
    NI test_raw, lfo_reset, noise_raw, noise_enabled, noise_rate;
    NI timer_a_high_raw, timer_a_low_raw, timer_b_raw, timer_control_raw;
    NI csm_enabled, lfo_rate_raw, amd, pmd, lfo_control_raw, lfo_waveform, ct;
    int ch_regs[256][2];
    int n_ch_regs;
    int sh_regs[256][2];
    int n_sh_regs;
} OpmState;

static int op_equal(const OpmOp *a, const OpmOp *b)
{
    return memcmp(a, b, sizeof *a) == 0;
}

static int state_equal(const OpmState *a, const OpmState *b)
{
    int i;
    if (a->key_mask != b->key_mask || a->note != b->note
        || a->n_ch_regs != b->n_ch_regs || a->n_sh_regs != b->n_sh_regs)
        return 0;
    if (memcmp(&a->key_register_raw, &b->key_register_raw,
               sizeof(NI) * 4) != 0)
        return 0;
    if (memcmp(&a->kf, &b->kf, sizeof(NI) * 7) != 0)
        return 0;
    for (i = 0; i < 4; i++)
        if (!op_equal(&a->ops[i], &b->ops[i]))
            return 0;
    if (memcmp(&a->test_raw, &b->test_raw, sizeof(NI) * 5) != 0)
        return 0;
    if (memcmp(&a->timer_a_high_raw, &b->timer_a_high_raw,
               sizeof(NI) * 5) != 0)
        return 0;
    if (memcmp(&a->csm_enabled, &b->csm_enabled, sizeof(NI) * 7) != 0)
        return 0;
    if (memcmp(a->ch_regs, b->ch_regs, sizeof(int) * 2 * a->n_ch_regs) != 0)
        return 0;
    if (memcmp(a->sh_regs, b->sh_regs, sizeof(int) * 2 * a->n_sh_regs) != 0)
        return 0;
    return 1;
}

/* ---------------------------------------------------------------- */

typedef struct {
    int regs[256];
    int regs_has[256];
    long keys[8];
    NI key_raw[8];
    long continuity[8];
    NI amd, pmd;
} OpmRegs;

static NI reg_at(const OpmRegs *r, int address)
{
    if (address < 0 || address > 255 || !r->regs_has[address])
        return ni_none();
    return ni_of(r->regs[address]);
}

static const int KC_NOTES[16] = {
    1, 2, 3, -1, 4, 5, 6, -1, 7, 8, 9, -1, 10, 11, 12, -1
};
static const char *const NOTE_NAMES[12] = {
    "c", "c+", "d", "d+", "e", "f", "f+", "g", "g+", "a", "a+", "b"
};

static void opm_snapshot(const OpmRegs *r, int ch, OpmState *out)
{
    static const int bases[6] = {0x40, 0x60, 0x80, 0xa0, 0xc0, 0xe0};
    int bank, i, n;
    memset(out, 0, sizeof *out);
    out->note = -1;
    out->key_mask = r->keys[ch];
    out->key_register_raw = r->key_raw[ch];
    for (bank = 0; bank < 4; bank++) {
        NI values[6];
        OpmOp *op = &out->ops[bank];
        for (i = 0; i < 6; i++)
            values[i] = reg_at(r, bases[i] + bank * 8 + ch);
        op->dt1 = ni_bits(values[0], 4, 7);
        op->mul = ni_bits(values[0], 0, 15);
        op->tl = ni_bits(values[1], 0, 127);
        op->ks = ni_bits(values[2], 6, 3);
        op->ar = ni_bits(values[2], 0, 31);
        op->am_enabled = ni_bits(values[3], 7, 1);
        op->d1r = ni_bits(values[3], 0, 31);
        op->dt2 = ni_bits(values[4], 6, 3);
        op->d2r = ni_bits(values[4], 0, 31);
        op->d1l = ni_bits(values[5], 4, 15);
        op->rr = ni_bits(values[5], 0, 15);
    }
    {
        NI kc = reg_at(r, 0x28 + ch), kf = reg_at(r, 0x30 + ch);
        NI control = reg_at(r, 0x20 + ch), sens = reg_at(r, 0x38 + ch);
        NI test = reg_at(r, 1), timer = reg_at(r, 0x14), lfo = reg_at(r, 0x1b);
        NI noise = ch == 7 ? reg_at(r, 0x0f) : ni_none();
        int semitone = -1;
        out->kc_raw = kc;
        out->kf_raw = kf;
        if (kc.has)
            semitone = KC_NOTES[kc.v & 15];
        if (semitone >= 0) {
            out->octave = ni_of(((kc.v >> 4) & 7) + semitone / 12);
            out->note = semitone % 12;
        }
        out->kf = ni_bits(kf, 2, 63);
        out->algorithm = ni_bits(control, 0, 7);
        out->feedback = ni_bits(control, 3, 7);
        out->left_enabled = ni_bits(control, 6, 1);
        out->right_enabled = ni_bits(control, 7, 1);
        out->pms = ni_bits(sens, 4, 7);
        out->ams = ni_bits(sens, 0, 3);
        out->test_raw = test;
        out->lfo_reset = ni_bits(test, 1, 1);
        out->noise_raw = noise;
        out->noise_enabled = ni_bits(noise, 7, 1);
        out->noise_rate = ni_bits(noise, 0, 31);
        out->timer_a_high_raw = reg_at(r, 0x10);
        out->timer_a_low_raw = reg_at(r, 0x11);
        out->timer_b_raw = reg_at(r, 0x12);
        out->timer_control_raw = timer;
        out->csm_enabled = ni_bits(timer, 7, 1);
        out->lfo_rate_raw = reg_at(r, 0x18);
        out->amd = r->amd;
        out->pmd = r->pmd;
        out->lfo_control_raw = lfo;
        out->lfo_waveform = ni_bits(lfo, 0, 3);
        out->ct = ni_bits(lfo, 6, 3);
    }
    n = 0;
    for (i = 0; i < 256; i++) {
        if (!r->regs_has[i])
            continue;
        if (i >= 0x20 && (i & 7) == ch) {
            out->ch_regs[n][0] = i;
            out->ch_regs[n][1] = r->regs[i];
            n++;
        }
    }
    out->n_ch_regs = n;
    n = 0;
    for (i = 0; i < 256; i++) {
        if (!r->regs_has[i])
            continue;
        if (i < 0x20 && (i != 0x0f || ch == 7)) {
            out->sh_regs[n][0] = i;
            out->sh_regs[n][1] = r->regs[i];
            n++;
        }
    }
    out->n_sh_regs = n;
}

/* write(): returns the channel count and fills channels/kind/masks. */
static int opm_write(OpmRegs *r, int reg, int data, int *channels,
                     const char **kind, long *rising, long *falling)
{
    *rising = *falling = 0;
    if (reg == 8) {
        int ch = data & 7;
        long mask = (data >> 3) & 15;
        long previous = r->keys[ch];
        *rising = mask & ~previous;
        *falling = previous & ~mask;
        r->keys[ch] = mask;
        r->key_raw[ch] = ni_of(data);
        if (*rising)
            r->continuity[ch] += 1;
        *kind = (*rising && *falling) ? "key_change"
            : *rising ? "key_on" : *falling ? "key_off" : "key_nochange";
        channels[0] = ch;
        return 1;
    }
    r->regs[reg] = data;
    r->regs_has[reg] = 1;
    if (reg == 0x19) {
        if (data & 0x80)
            r->pmd = ni_of(data & 127);
        else
            r->amd = ni_of(data & 127);
    }
    if (reg == 0x0f) {
        *kind = "noise";
        channels[0] = 7;
        return 1;
    }
    if (reg < 0x20) {
        int i;
        *kind = (reg == 1 || reg == 0x0f || reg == 0x10 || reg == 0x11
                 || reg == 0x12 || reg == 0x14 || reg == 0x18
                 || reg == 0x19 || reg == 0x1b)
            ? "shared_control" : "uninterpreted";
        for (i = 0; i < 8; i++)
            channels[i] = i;
        return 8;
    }
    *kind = (0x28 <= reg && reg <= 0x37) ? "pitch"
        : reg < 0x40 ? "channel" : "operator";
    channels[0] = reg & 7;
    return 1;
}

int natopm_register_channel(int reg, int data)
{
    if (reg == 8)
        return data & 7;
    if (reg == 15)
        return 7;
    return reg >= 32 ? (reg & 7) : -1;
}

static const char *register_role(int reg)
{
    if (reg == 8) return "key";
    if (reg == 15) return "noise";
    if (0x20 <= reg && reg <= 0x27) return "pan_voice";
    if (0x28 <= reg && reg <= 0x37) return "pitch";
    if (0x38 <= reg && reg <= 0x3f) return "modulation_sensitivity";
    if (0x60 <= reg && reg <= 0x7f) return "operator_level";
    if (reg >= 0x40) return "operator_voice";
    if (reg == 0x18 || reg == 0x19 || reg == 0x1b) return "common_lfo";
    if (reg == 0x10 || reg == 0x11 || reg == 0x12 || reg == 0x14)
        return "common_timer";
    return "common_control";
}

/* ---------------------------------------------------------------- */

typedef struct {
    int is_initial;
    long long source_event_id;
    size_t address;
    int command, reg, data;
    int instance;
    const char *chip_type;
    uint32_t clock_hz, clock_raw;
    int ch;
    uint64_t vgmticks;
    const char *ev_type;
    int changed;
    long rising, falling, continuity;
    OpmState state;
    long long original_event_id;
    int has_original;
    uint64_t original_vgmticks;
    /* segment extras */
    long long segment_id;
    uint64_t vgmticks_end;
} OpmEvent;

typedef struct {
    OpmEvent *v;
    size_t n, cap;
} OpmEvents;

static void ev_push(OpmEvents *list, const OpmEvent *event)
{
    if (list->n == list->cap) {
        list->cap = list->cap ? list->cap * 2 : 64;
        list->v = (OpmEvent *)xrealloc(list->v, list->cap * sizeof *list->v);
    }
    list->v[list->n++] = *event;
}

/* CSV field helpers for the flatten layout. */
static void f_ni(FILE *fp, NI value, int first)
{
    if (value.has)
        csvw_int(fp, value.v, first);
    else
        csvw_field(fp, "", first);
}

static void f_bool(FILE *fp, int value, int first)
{
    csvw_field(fp, value ? "True" : "False", first);
}

static void f_regs_json(FILE *fp, const int regs[][2], int n, int first)
{
    StrBuf sb;
    int i;
    sb_init(&sb);
    sb_putc(&sb, '[');
    for (i = 0; i < n; i++) {
        if (i)
            sb_putc(&sb, ',');
        sb_printf(&sb, "[%d,%d]", regs[i][0], regs[i][1]);
    }
    sb_putc(&sb, ']');
    csvw_field(fp, sb.buf ? sb.buf : "[]", first);
    sb_free(&sb);
}

static const char *const OP_FIELDS[11] = {
    "dt1", "mul", "tl", "ks", "ar", "am_enabled", "d1r", "dt2",
    "d2r", "d1l", "rr"
};

static void write_header(FILE *fp, int segment)
{
    static const char *base[] = {
        "source_event_id", "address", "command", "register", "data",
        "chip_instance", "chip_type", "clock_hz", "clock_raw", "ch",
        "vgmticks", "ev_type", "changed", "rising_mask", "falling_mask",
        "continuity_id", "original_event_id", "loop_iteration",
        "original_vgmticks"
    };
    static const char *state_fields[] = {
        "key_mask", "key_register_raw", "kc_raw", "kf_raw", "octave",
        "note", "kf", "algorithm", "feedback", "left_enabled",
        "right_enabled", "pms", "ams", "test_raw", "lfo_reset",
        "noise_raw", "noise_enabled", "noise_rate", "timer_a_high_raw",
        "timer_a_low_raw", "timer_b_raw", "timer_control_raw",
        "csm_enabled", "lfo_rate_raw", "amd", "pmd", "lfo_control_raw",
        "lfo_waveform", "ct", "channel_registers", "shared_registers"
    };
    static const char *names[4] = {"m1", "m2", "c1", "c2"};
    static const char *bits[4] = {"m1", "c1", "m2", "c2"};
    int first = 1;
    size_t i;
    int b, f;
    for (i = 0; i < sizeof base / sizeof *base; i++) {
        csvw_field(fp, base[i], first);
        first = 0;
    }
    if (segment) {
        csvw_field(fp, "segment_id", 0);
        csvw_field(fp, "vgmticks_end", 0);
    }
    for (b = 0; b < 4; b++)
        for (f = 0; f < 11; f++) {
            char name[32];
            snprintf(name, sizeof name, "%s_%s", names[b], OP_FIELDS[f]);
            csvw_field(fp, name, 0);
        }
    for (i = 0; i < sizeof state_fields / sizeof *state_fields; i++)
        csvw_field(fp, state_fields[i], 0);
    csvw_field(fp, "time", 0);
    csvw_field(fp, "key_observed", 0);
    csvw_field(fp, "gate_state", 0);
    csvw_field(fp, "key_reset_assumed", 0);
    csvw_field(fp, "csm_edges_modeled", 0);
    for (b = 0; b < 4; b++) {
        char name[32];
        snprintf(name, sizeof name, "%s_key_on", bits[b]);
        csvw_field(fp, name, 0);
        snprintf(name, sizeof name, "%s_key_on_edge", bits[b]);
        csvw_field(fp, name, 0);
        snprintf(name, sizeof name, "%s_key_off_edge", bits[b]);
        csvw_field(fp, name, 0);
    }
    if (segment)
        csvw_field(fp, "duration_samples", 0);
    csvw_field(fp, "stream_scope", 0);
    csvw_field(fp, "target_ch", 0);
    csvw_field(fp, "event_role", 0);
    csvw_field(fp, "logical_track", 0);
    csvw_endl_lf(fp);
}

static void write_row(FILE *fp, const OpmEvent *e, int segment)
{
    const OpmState *s = &e->state;
    static const int key_bits[4] = {1, 2, 4, 8}; /* m1, c1, m2, c2 */
    int b, f;
    if (e->is_initial) {
        csvw_field(fp, "", 1);
        csvw_field(fp, "", 0);
        csvw_field(fp, "", 0);
        csvw_field(fp, "", 0);
        csvw_field(fp, "", 0);
    } else {
        csvw_int(fp, e->source_event_id, 1);
        csvw_int(fp, (long long)e->address, 0);
        csvw_int(fp, e->command, 0);
        csvw_int(fp, e->reg, 0);
        csvw_int(fp, e->data, 0);
    }
    csvw_int(fp, e->instance, 0);
    csvw_field(fp, e->chip_type, 0);
    csvw_int(fp, (long long)e->clock_hz, 0);
    csvw_int(fp, (long long)e->clock_raw, 0);
    csvw_int(fp, e->ch, 0);
    csvw_int(fp, (long long)e->vgmticks, 0);
    csvw_field(fp, e->ev_type, 0);
    f_bool(fp, e->changed, 0);
    csvw_int(fp, e->rising, 0);
    csvw_int(fp, e->falling, 0);
    csvw_int(fp, e->continuity, 0);
    if (e->has_original)
        csvw_int(fp, e->original_event_id, 0);
    else
        csvw_field(fp, "", 0);
    csvw_int(fp, 0, 0); /* loop_iteration */
    if (e->has_original)
        csvw_int(fp, (long long)e->original_vgmticks, 0);
    else
        csvw_field(fp, "", 0);
    if (segment) {
        csvw_int(fp, e->segment_id, 0);
        csvw_int(fp, (long long)e->vgmticks_end, 0);
    }
    for (b = 0; b < 4; b++) {
        const OpmOp *op = &s->ops[b];
        const NI fields[11] = {op->dt1, op->mul, op->tl, op->ks, op->ar,
                               op->am_enabled, op->d1r, op->dt2, op->d2r,
                               op->d1l, op->rr};
        for (f = 0; f < 11; f++)
            f_ni(fp, fields[f], 0);
    }
    csvw_int(fp, s->key_mask, 0);
    f_ni(fp, s->key_register_raw, 0);
    f_ni(fp, s->kc_raw, 0);
    f_ni(fp, s->kf_raw, 0);
    f_ni(fp, s->octave, 0);
    csvw_field(fp, s->note >= 0 ? NOTE_NAMES[s->note] : "", 0);
    f_ni(fp, s->kf, 0);
    f_ni(fp, s->algorithm, 0);
    f_ni(fp, s->feedback, 0);
    f_ni(fp, s->left_enabled, 0);
    f_ni(fp, s->right_enabled, 0);
    f_ni(fp, s->pms, 0);
    f_ni(fp, s->ams, 0);
    f_ni(fp, s->test_raw, 0);
    f_ni(fp, s->lfo_reset, 0);
    f_ni(fp, s->noise_raw, 0);
    f_ni(fp, s->noise_enabled, 0);
    f_ni(fp, s->noise_rate, 0);
    f_ni(fp, s->timer_a_high_raw, 0);
    f_ni(fp, s->timer_a_low_raw, 0);
    f_ni(fp, s->timer_b_raw, 0);
    f_ni(fp, s->timer_control_raw, 0);
    f_ni(fp, s->csm_enabled, 0);
    f_ni(fp, s->lfo_rate_raw, 0);
    f_ni(fp, s->amd, 0);
    f_ni(fp, s->pmd, 0);
    f_ni(fp, s->lfo_control_raw, 0);
    f_ni(fp, s->lfo_waveform, 0);
    f_ni(fp, s->ct, 0);
    f_regs_json(fp, s->ch_regs, s->n_ch_regs, 0);
    f_regs_json(fp, s->sh_regs, s->n_sh_regs, 0);
    csvw_double(fp, (double)e->vgmticks / 44100.0, 0);
    f_bool(fp, s->key_register_raw.has, 0);
    csvw_field(fp, s->key_mask ? "held" : "released", 0);
    f_bool(fp, 1, 0);
    f_bool(fp, 0, 0);
    for (b = 0; b < 4; b++) {
        csvw_int(fp, !!(s->key_mask & key_bits[b]), 0);
        csvw_int(fp, !!(e->rising & key_bits[b]), 0);
        csvw_int(fp, !!(e->falling & key_bits[b]), 0);
    }
    if (segment)
        csvw_int(fp, (long long)(e->vgmticks_end - e->vgmticks), 0);
    if (e->is_initial) {
        csvw_field(fp, "initial", 0);
        csvw_field(fp, "", 0);
        csvw_field(fp, "initial", 0);
        csvw_field(fp, "", 0);
    } else {
        int target = natopm_register_channel(e->reg, e->data);
        csvw_field(fp, target < 0 ? "common" : "channel", 0);
        if (target < 0)
            csvw_field(fp, "", 0);
        else
            csvw_int(fp, target, 0);
        csvw_field(fp, register_role(e->reg), 0);
        csvw_int(fp, target < 0 ? 0 : target + 1, 0);
    }
    csvw_endl_lf(fp);
}

static int segment_cmp(const void *a, const void *b)
{
    const OpmEvent *x = (const OpmEvent *)a, *y = (const OpmEvent *)b;
    if (x->instance != y->instance)
        return x->instance - y->instance;
    if (x->ch != y->ch)
        return x->ch - y->ch;
    if (x->vgmticks != y->vgmticks)
        return x->vgmticks < y->vgmticks ? -1 : 1;
    if (x->segment_id != y->segment_id)
        return x->segment_id < y->segment_id ? -1 : 1;
    return 0;
}

int natopm_dump(const FmRow *rows, size_t n_rows, uint64_t end_vgmticks,
                const char *states_path, const char *segments_path,
                char **err)
{
    OpmRegs chips[2];
    int chip_seen[2] = {0, 0};
    const char *chip_type_seen[2] = {NULL, NULL};
    uint32_t clock_seen[2] = {0, 0}, clock_raw_seen[2] = {0, 0};
    OpmEvent current[2][8];
    OpmEvents events = {0}, segments = {0};
    long long previous_id = -1;
    size_t previous_address = (size_t)-1;
    uint64_t previous_time = 0;
    size_t i;
    int rc = -1;
    FILE *fp;

    *err = NULL;
    memset(chips, 0, sizeof chips);
    for (i = 0; i < n_rows; i++) {
        const FmRow *row = &rows[i];
        int channels[8];
        const char *kind = NULL;
        long rising = 0, falling = 0;
        int nch, ci;
        OpmRegs *chip;
        if ((row->instance != 0 && row->instance != 1)
            || row->command != (row->instance == 0 ? 0x54 : 0xa4)
            || row->reg < 0 || row->reg > 255 || row->data < 0
            || row->data > 255 || row->clock_hz == 0) {
            *err = xstrdup("Invalid OPM register evidence");
            goto done;
        }
        {
            int expected = natopm_register_channel(row->reg, row->data);
            if (row->ch != expected) {
                *err = xstrdup("OPM trace channel disagrees with register control");
                goto done;
            }
        }
        if (row->event_id <= previous_id
            || (previous_address != (size_t)-1
                && row->address <= previous_address)
            || row->vgmticks < previous_time
            || row->vgmticks > end_vgmticks) {
            *err = xstrdup("OPM evidence must be in source order and within source end");
            goto done;
        }
        previous_id = row->event_id;
        previous_address = row->address;
        previous_time = row->vgmticks;
        if (!chip_seen[row->instance]) {
            int ch;
            chip_seen[row->instance] = 1;
            chip_type_seen[row->instance] = row->chip_type;
            clock_seen[row->instance] = row->clock_hz;
            clock_raw_seen[row->instance] = row->clock_raw;
            for (ch = 0; ch < 8; ch++) {
                OpmEvent *init = &current[row->instance][ch];
                memset(init, 0, sizeof *init);
                init->is_initial = 1;
                init->instance = row->instance;
                init->chip_type = row->chip_type;
                init->clock_hz = row->clock_hz;
                init->clock_raw = row->clock_raw;
                init->ch = ch;
                init->ev_type = "initial";
                opm_snapshot(&chips[row->instance], ch, &init->state);
            }
        } else if (strcmp(chip_type_seen[row->instance], row->chip_type) != 0
                   || clock_seen[row->instance] != row->clock_hz
                   || clock_raw_seen[row->instance] != row->clock_raw) {
            *err = xstrdup("OPM clock/variant changed within one source stream");
            goto done;
        }
        chip = &chips[row->instance];
        nch = opm_write(chip, row->reg, row->data, channels, &kind,
                        &rising, &falling);
        for (ci = 0; ci < nch; ci++) {
            int ch = channels[ci];
            OpmEvent event;
            OpmState state;
            opm_snapshot(chip, ch, &state);
            memset(&event, 0, sizeof event);
            event.source_event_id = row->event_id;
            event.address = row->address;
            event.command = row->command;
            event.reg = row->reg;
            event.data = row->data;
            event.instance = row->instance;
            event.chip_type = row->chip_type;
            event.clock_hz = row->clock_hz;
            event.clock_raw = row->clock_raw;
            event.ch = ch;
            event.vgmticks = row->vgmticks;
            event.ev_type = kind;
            event.changed = !state_equal(&state, &current[row->instance][ch].state);
            event.rising = rising;
            event.falling = falling;
            event.continuity = chip->continuity[ch];
            event.state = state;
            event.original_event_id = row->event_id;
            event.has_original = 1;
            event.original_vgmticks = row->vgmticks;
            ev_push(&events, &event);
            if (event.changed || row->reg == 1 || row->reg == 0x14) {
                OpmEvent seg = current[row->instance][ch];
                seg.segment_id = (long long)segments.n;
                seg.vgmticks_end = row->vgmticks;
                ev_push(&segments, &seg);
                current[row->instance][ch] = event;
            }
        }
    }
    {
        int instance, ch;
        for (instance = 0; instance < 2; instance++) {
            if (!chip_seen[instance])
                continue;
            for (ch = 0; ch < 8; ch++) {
                OpmEvent seg = current[instance][ch];
                seg.segment_id = (long long)segments.n;
                seg.vgmticks_end = end_vgmticks;
                ev_push(&segments, &seg);
            }
        }
    }
    fp = fopen(states_path, "wb");
    if (!fp)
        goto done;
    write_header(fp, 0);
    for (i = 0; i < events.n; i++)
        write_row(fp, &events.v[i], 0);
    fclose(fp);
    if (segments.n > 1)
        qsort(segments.v, segments.n, sizeof *segments.v, segment_cmp);
    fp = fopen(segments_path, "wb");
    if (!fp)
        goto done;
    write_header(fp, 1);
    for (i = 0; i < segments.n; i++)
        write_row(fp, &segments.v[i], 1);
    fclose(fp);
    rc = 0;
done:
    free(events.v);
    free(segments.v);
    return rc;
}
