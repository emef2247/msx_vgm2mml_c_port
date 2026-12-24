/*
 * natopna.c - Port of py/native_imports/opna.py.
 *
 * Mirrors OpnaRegisterState / build_segments / _flatten /
 * dump_analysis / dump_unmodeled_writes.
 */
#include "natopna.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "csvw.h"
#include "util.h"

extern void opll_fmt_double(char *out, size_t out_size,
                            double x);

typedef struct { int has; long v; } NI;
#define NI_NONE ((NI){0, 0})
#define NI_SOME(x) ((NI){1, (x)})

static int ni_eq(NI a, NI b)
{
    return a.has == b.has && (!a.has || a.v == b.v);
}

static void ni_put(FILE *out, NI x)
{
    if (x.has)
        fprintf(out, "%ld", x.v);
}

static int bits_of(NI value, int shift, int mask, NI *out)
{
    if (!value.has) { *out = NI_NONE; return 0; }
    *out = NI_SOME((value.v >> shift) & mask);
    return 1;
}

/* ---------------- register_channel / register_role --------------- */

int natopna_register_channel(int reg, int data, int port)
{
    if (port == 0 && reg == 0x28) {
        int local = data & 3;
        return local == 3 ? -1 : local + ((data & 4) ? 3 : 0);
    }
    if (0x30 <= reg && reg <= 0x9f && (reg & 3) != 3)
        return (reg & 3) + port * 3;
    if ((0xa0 <= reg && reg <= 0xa2) || (0xa4 <= reg && reg <= 0xa6)
        || (0xb0 <= reg && reg <= 0xb2) || (0xb4 <= reg && reg <= 0xb6))
        return (reg & 3) + port * 3;
    if (port == 0 && ((0xa8 <= reg && reg <= 0xaa)
                      || (0xac <= reg && reg <= 0xae)))
        return 2;
    return -1;
}

enum Role {
    ROLE_SSG, ROLE_RHYTHM, ROLE_ADPCM_B, ROLE_IRQ, ROLE_KEY,
    ROLE_COMMON_TIMER, ROLE_PRESCALER, ROLE_COMMON_LFO,
    ROLE_CHANNEL_ENABLE, ROLE_OPERATOR_LEVEL, ROLE_OPERATOR_VOICE,
    ROLE_PITCH, ROLE_VOICE, ROLE_PAN_MODULATION, ROLE_UNINTERPRETED
};

static const char *role_name(int role)
{
    switch (role) {
    case ROLE_SSG: return "ssg";
    case ROLE_RHYTHM: return "rhythm";
    case ROLE_ADPCM_B: return "adpcm_b";
    case ROLE_IRQ: return "irq_flag_control";
    case ROLE_KEY: return "key";
    case ROLE_COMMON_TIMER: return "common_timer";
    case ROLE_PRESCALER: return "prescaler";
    case ROLE_COMMON_LFO: return "common_lfo";
    case ROLE_CHANNEL_ENABLE: return "channel_enable";
    case ROLE_OPERATOR_LEVEL: return "operator_level";
    case ROLE_OPERATOR_VOICE: return "operator_voice";
    case ROLE_PITCH: return "pitch";
    case ROLE_VOICE: return "voice";
    case ROLE_PAN_MODULATION: return "pan_modulation";
    default: return "uninterpreted";
    }
}

static int role_supported(int role)
{
    return role == ROLE_KEY || role == ROLE_COMMON_TIMER
        || role == ROLE_PRESCALER || role == ROLE_OPERATOR_LEVEL
        || role == ROLE_OPERATOR_VOICE || role == ROLE_PITCH
        || role == ROLE_VOICE || role == ROLE_COMMON_LFO
        || role == ROLE_CHANNEL_ENABLE || role == ROLE_PAN_MODULATION;
}

static int register_role(int reg, int port)
{
    if (port == 0 && reg <= 0x0f) return ROLE_SSG;
    if (port == 0 && 0x10 <= reg && reg <= 0x1f) return ROLE_RHYTHM;
    if (port == 1 && reg < 0x10) return ROLE_ADPCM_B;
    if (port == 1 && reg == 0x10) return ROLE_IRQ;
    if (port == 0 && reg == 0x28) return ROLE_KEY;
    if (port == 0 && (reg == 0x24 || reg == 0x25 || reg == 0x26
                      || reg == 0x27))
        return ROLE_COMMON_TIMER;
    if (port == 0 && (reg == 0x2d || reg == 0x2e || reg == 0x2f))
        return ROLE_PRESCALER;
    if (port == 0 && reg == 0x22) return ROLE_COMMON_LFO;
    if (port == 0 && reg == 0x29) return ROLE_CHANNEL_ENABLE;
    if (0x30 <= reg && reg <= 0x9f && (reg & 3) != 3)
        return (reg & 0xf0) == 0x40 ? ROLE_OPERATOR_LEVEL
                                    : ROLE_OPERATOR_VOICE;
    if ((0xa0 <= reg && reg <= 0xa2) || (0xa4 <= reg && reg <= 0xa6)
        || (port == 0 && ((0xa8 <= reg && reg <= 0xaa)
                          || (0xac <= reg && reg <= 0xae))))
        return ROLE_PITCH;
    if (0xb0 <= reg && reg <= 0xb2) return ROLE_VOICE;
    if (0xb4 <= reg && reg <= 0xb6) return ROLE_PAN_MODULATION;
    return ROLE_UNINTERPRETED;
}

/* ------------------------------ state ---------------------------- */

typedef struct {
    NI dt, mul, tl, ks, ar, am_enabled, d1r, d2r, sl, rr;
    NI ssg_eg_raw, ssg_eg_enabled, ssg_eg_shape;
} OpnaOp;

typedef struct { int p, a, d; } RegTriple;

typedef struct {
    long key_mask;
    NI key_register_raw;
    NI fnum_low_raw, fnum_high_raw, fnum, block;
    NI frequency_high_latch_raw;
    NI algorithm, feedback, left_enabled, right_enabled, ams, pms;
    OpnaOp ops[4];
    NI special_fnum[4], special_block[4];
    NI special_frequency_high_latch_raw;
    int has_special_raw;
    NI special_raw[3][2];
    NI timer_a_high_raw, timer_a_low_raw, timer_b_raw, mode_raw;
    NI channel3_special_enabled, csm_enabled, six_channel_enabled;
    NI channel_enable_raw;
    NI lfo_raw, lfo_enabled, lfo_rate, prescaler_address;
    long fm_prescale_divisor;
    RegTriple channel_regs[64];
    int n_channel_regs;
    RegTriple shared_regs[512];
    int n_shared_regs;
} OpnaState;

static int op_eq(const OpnaOp *a, const OpnaOp *b)
{
    return ni_eq(a->dt, b->dt) && ni_eq(a->mul, b->mul)
        && ni_eq(a->tl, b->tl) && ni_eq(a->ks, b->ks)
        && ni_eq(a->ar, b->ar) && ni_eq(a->am_enabled, b->am_enabled)
        && ni_eq(a->d1r, b->d1r) && ni_eq(a->d2r, b->d2r)
        && ni_eq(a->sl, b->sl) && ni_eq(a->rr, b->rr)
        && ni_eq(a->ssg_eg_raw, b->ssg_eg_raw)
        && ni_eq(a->ssg_eg_enabled, b->ssg_eg_enabled)
        && ni_eq(a->ssg_eg_shape, b->ssg_eg_shape);
}

static int state_eq(const OpnaState *a, const OpnaState *b)
{
    int i, j;
    if (a->key_mask != b->key_mask
        || !ni_eq(a->key_register_raw, b->key_register_raw)
        || !ni_eq(a->fnum_low_raw, b->fnum_low_raw)
        || !ni_eq(a->fnum_high_raw, b->fnum_high_raw)
        || !ni_eq(a->fnum, b->fnum) || !ni_eq(a->block, b->block)
        || !ni_eq(a->frequency_high_latch_raw,
                  b->frequency_high_latch_raw)
        || !ni_eq(a->algorithm, b->algorithm)
        || !ni_eq(a->feedback, b->feedback)
        || !ni_eq(a->left_enabled, b->left_enabled)
        || !ni_eq(a->right_enabled, b->right_enabled)
        || !ni_eq(a->ams, b->ams) || !ni_eq(a->pms, b->pms))
        return 0;
    for (i = 0; i < 4; i++) {
        if (!op_eq(&a->ops[i], &b->ops[i]))
            return 0;
        if (!ni_eq(a->special_fnum[i], b->special_fnum[i])
            || !ni_eq(a->special_block[i], b->special_block[i]))
            return 0;
    }
    if (!ni_eq(a->special_frequency_high_latch_raw,
               b->special_frequency_high_latch_raw)
        || a->has_special_raw != b->has_special_raw)
        return 0;
    for (i = 0; i < 3; i++)
        for (j = 0; j < 2; j++)
            if (!ni_eq(a->special_raw[i][j], b->special_raw[i][j]))
                return 0;
    if (!ni_eq(a->timer_a_high_raw, b->timer_a_high_raw)
        || !ni_eq(a->timer_a_low_raw, b->timer_a_low_raw)
        || !ni_eq(a->timer_b_raw, b->timer_b_raw)
        || !ni_eq(a->mode_raw, b->mode_raw)
        || !ni_eq(a->channel3_special_enabled,
                  b->channel3_special_enabled)
        || !ni_eq(a->csm_enabled, b->csm_enabled)
        || !ni_eq(a->six_channel_enabled, b->six_channel_enabled)
        || !ni_eq(a->channel_enable_raw, b->channel_enable_raw)
        || !ni_eq(a->lfo_raw, b->lfo_raw)
        || !ni_eq(a->lfo_enabled, b->lfo_enabled)
        || !ni_eq(a->lfo_rate, b->lfo_rate)
        || !ni_eq(a->prescaler_address, b->prescaler_address)
        || a->fm_prescale_divisor != b->fm_prescale_divisor
        || a->n_channel_regs != b->n_channel_regs
        || a->n_shared_regs != b->n_shared_regs)
        return 0;
    for (i = 0; i < a->n_channel_regs; i++)
        if (a->channel_regs[i].p != b->channel_regs[i].p
            || a->channel_regs[i].a != b->channel_regs[i].a
            || a->channel_regs[i].d != b->channel_regs[i].d)
            return 0;
    for (i = 0; i < a->n_shared_regs; i++)
        if (a->shared_regs[i].p != b->shared_regs[i].p
            || a->shared_regs[i].a != b->shared_regs[i].a
            || a->shared_regs[i].d != b->shared_regs[i].d)
            return 0;
    return 1;
}

typedef struct {
    int regs[2][256];
    unsigned char reg_has[2][256];
    long keys[6];
    NI key_raw[6];
    long continuity[6];
    int freq_has[6];
    long freq_low[6];
    NI freq_high[6];
    NI high_latch;
    NI special_high_latch;
    int special_has[3];
    long special_low[3];
    NI special_high[3];
    NI prescaler;
    long prescale_divisor;
} RegState;

static void regstate_init(RegState *s)
{
    int i;
    memset(s, 0, sizeof *s);
    for (i = 0; i < 6; i++)
        s->key_raw[i] = NI_NONE;
    s->high_latch = NI_NONE;
    s->special_high_latch = NI_NONE;
    for (i = 0; i < 3; i++)
        s->special_high[i] = NI_NONE;
    s->prescaler = NI_NONE;
    s->prescale_divisor = 6;
}

static NI reg_get(const RegState *s, int port, int address)
{
    if (address < 0 || address > 255 || !s->reg_has[port][address])
        return NI_NONE;
    return NI_SOME(s->regs[port][address]);
}

static void snapshot(const RegState *s, int ch, OpnaState *out)
{
    int port = ch / 3, local = ch % 3;
    int bank, p, a;
    memset(out, 0, sizeof *out);
    for (bank = 0; bank < 4; bank++) {
        static const int bases[7] = {0x30, 0x40, 0x50, 0x60, 0x70,
                                     0x80, 0x90};
        NI vals[7];
        OpnaOp *op = &out->ops[bank];
        int i;
        for (i = 0; i < 7; i++)
            vals[i] = reg_get(s, port, bases[i] + bank * 4 + local);
        bits_of(vals[0], 4, 7, &op->dt);
        bits_of(vals[0], 0, 15, &op->mul);
        bits_of(vals[1], 0, 127, &op->tl);
        bits_of(vals[2], 6, 3, &op->ks);
        bits_of(vals[2], 0, 31, &op->ar);
        bits_of(vals[3], 7, 1, &op->am_enabled);
        bits_of(vals[3], 0, 31, &op->d1r);
        bits_of(vals[4], 0, 31, &op->d2r);
        bits_of(vals[5], 4, 15, &op->sl);
        bits_of(vals[5], 0, 15, &op->rr);
        op->ssg_eg_raw = vals[6];
        bits_of(vals[6], 3, 1, &op->ssg_eg_enabled);
        bits_of(vals[6], 0, 7, &op->ssg_eg_shape);
    }
    {
        NI low = NI_NONE, high = NI_NONE;
        NI voice, pan, mode, lfo, enable;
        static const int special_index[3] = {1, 2, 0};
        static const char *special_names[3] = {"op1", "op2", "op3"};
        int i;
        (void)special_names;
        if (s->freq_has[ch]) {
            low = NI_SOME(s->freq_low[ch]);
            high = s->freq_high[ch];
        }
        out->key_mask = s->keys[ch];
        out->key_register_raw = s->key_raw[ch];
        out->fnum_low_raw = low;
        out->fnum_high_raw = high;
        if (low.has && high.has)
            out->fnum = NI_SOME(low.v | ((high.v & 7) << 8));
        bits_of(high, 3, 7, &out->block);
        out->frequency_high_latch_raw = s->high_latch;
        voice = reg_get(s, port, 0xb0 + local);
        pan = reg_get(s, port, 0xb4 + local);
        mode = reg_get(s, 0, 0x27);
        lfo = reg_get(s, 0, 0x22);
        enable = reg_get(s, 0, 0x29);
        bits_of(voice, 0, 7, &out->algorithm);
        bits_of(voice, 3, 7, &out->feedback);
        bits_of(pan, 7, 1, &out->left_enabled);
        bits_of(pan, 6, 1, &out->right_enabled);
        bits_of(pan, 4, 3, &out->ams);
        bits_of(pan, 0, 7, &out->pms);
        for (i = 0; i < 3; i++) {
            NI slo = NI_NONE, shi = NI_NONE;
            if (ch == 2 && s->special_has[special_index[i]]) {
                slo = NI_SOME(s->special_low[special_index[i]]);
                shi = s->special_high[special_index[i]];
            }
            if (slo.has && shi.has)
                out->special_fnum[i] =
                    NI_SOME(slo.v | ((shi.v & 7) << 8));
            bits_of(shi, 3, 7, &out->special_block[i]);
        }
        if (low.has && high.has)
            out->special_fnum[3] =
                NI_SOME(low.v | ((high.v & 7) << 8));
        bits_of(high, 3, 7, &out->special_block[3]);
        out->special_frequency_high_latch_raw =
            ch == 2 ? s->special_high_latch : NI_NONE;
        out->has_special_raw = ch == 2;
        if (ch == 2) {
            for (i = 0; i < 3; i++) {
                if (s->special_has[i]) {
                    out->special_raw[i][0] =
                        NI_SOME(s->special_low[i]);
                    out->special_raw[i][1] = s->special_high[i];
                }
            }
        }
        out->timer_a_high_raw = reg_get(s, 0, 0x24);
        out->timer_a_low_raw = reg_get(s, 0, 0x25);
        out->timer_b_raw = reg_get(s, 0, 0x26);
        out->mode_raw = mode;
        if (mode.has)
            out->channel3_special_enabled =
                NI_SOME((mode.v & 0xc0) ? 1 : 0);
        bits_of(mode, 7, 1, &out->csm_enabled);
        bits_of(enable, 7, 1, &out->six_channel_enabled);
        out->channel_enable_raw = enable;
        out->lfo_raw = lfo;
        bits_of(lfo, 3, 1, &out->lfo_enabled);
        bits_of(lfo, 0, 7, &out->lfo_rate);
        out->prescaler_address = s->prescaler;
        out->fm_prescale_divisor = s->prescale_divisor;
    }
    out->n_channel_regs = 0;
    out->n_shared_regs = 0;
    for (p = 0; p < 2; p++)
        for (a = 0; a < 256; a++) {
            int target;
            if (!s->reg_has[p][a])
                continue;
            target = natopna_register_channel(a, s->regs[p][a], p);
            if (target == ch) {
                if (out->n_channel_regs < 64) {
                    out->channel_regs[out->n_channel_regs].p = p;
                    out->channel_regs[out->n_channel_regs].a = a;
                    out->channel_regs[out->n_channel_regs].d =
                        s->regs[p][a];
                    out->n_channel_regs++;
                }
            } else if (target < 0) {
                if (out->n_shared_regs < 512) {
                    out->shared_regs[out->n_shared_regs].p = p;
                    out->shared_regs[out->n_shared_regs].a = a;
                    out->shared_regs[out->n_shared_regs].d =
                        s->regs[p][a];
                    out->n_shared_regs++;
                }
            }
        }
}

/* write(): returns channel count; kind is a static string. */
static int reg_write(RegState *s, int reg, int data, int port,
                     const char **kind, long *rising, long *falling,
                     int channels[6])
{
    int role = register_role(reg, port);
    int ch = natopna_register_channel(reg, data, port);
    int i;
    *rising = *falling = 0;
    if (role == ROLE_KEY) {
        long mask;
        if (ch < 0 || ch >= 6) {
            *kind = "invalid_key_channel";
            return 0;
        }
        mask = (data >> 4) & 15;
        *rising = mask & ~s->keys[ch];
        *falling = s->keys[ch] & ~mask;
        s->keys[ch] = mask;
        s->key_raw[ch] = NI_SOME(data);
        if (*rising)
            s->continuity[ch]++;
        *kind = (*rising && *falling) ? "key_change"
            : *rising ? "key_on" : *falling ? "key_off" : "key_nochange";
        channels[0] = ch;
        return 1;
    }
    s->regs[port][reg] = data;
    s->reg_has[port][reg] = 1;
    if (role == ROLE_PRESCALER) {
        s->prescaler = NI_SOME(reg);
        if (reg == 0x2d)
            s->prescale_divisor = 6;
        else if (reg == 0x2e && s->prescale_divisor == 6)
            s->prescale_divisor = 3;
        else if (reg == 0x2f)
            s->prescale_divisor = 2;
    }
    if (0xa4 <= reg && reg <= 0xa6) {
        s->high_latch = NI_SOME(data);
        *kind = "frequency_latch";
        for (i = 0; i < 6; i++)
            channels[i] = i;
        return 6;
    }
    if (0xa0 <= reg && reg <= 0xa2 && ch >= 0 && ch < 6) {
        s->freq_has[ch] = 1;
        s->freq_low[ch] = data;
        s->freq_high[ch] = s->high_latch;
    }
    if (port == 0 && 0xac <= reg && reg <= 0xae)
        s->special_high_latch = NI_SOME(data);
    if (port == 0 && 0xa8 <= reg && reg <= 0xaa) {
        s->special_has[reg - 0xa8] = 1;
        s->special_low[reg - 0xa8] = data;
        s->special_high[reg - 0xa8] = s->special_high_latch;
    }
    *kind = role_name(role);
    if (ch < 0) {
        for (i = 0; i < 6; i++)
            channels[i] = i;
        return 6;
    }
    if (ch < 6) {
        channels[0] = ch;
        return 1;
    }
    return 0;
}

/* ------------------------------ events ---------------------------- */

typedef struct {
    int has_ids;
    long source_event_id, address, command, reg, data;
    long port, chip_instance;
    long clock_hz, clock_raw;
    long ch;
    uint64_t vgmticks;
    const char *ev_type;
    int changed;
    long rising_mask, falling_mask, continuity_id;
    OpnaState state;
    long original_event_id;
    long loop_iteration;
    uint64_t original_vgmticks;
    long segment_id, vgmticks_end;
} Event;

typedef struct {
    long source_event_id, address, command, reg, data, port;
    long chip_instance;
    long clock_hz, clock_raw;
    uint64_t vgmticks;
    const char *domain;
    char domain_buf[64];
    long original_event_id, loop_iteration;
    uint64_t original_vgmticks;
} Unmodeled;

typedef struct {
    Event *v;
    size_t n, cap;
} EventVec;

static void ev_push(EventVec *vec, const Event *e)
{
    if (vec->n == vec->cap) {
        vec->cap = vec->cap ? vec->cap * 2 : 256;
        vec->v = xrealloc(vec->v, vec->cap * sizeof *vec->v);
    }
    vec->v[vec->n++] = *e;
}

static void issue_add(char (*issues)[160], int *n_issues, const char *text)
{
    int i;
    for (i = 0; i < *n_issues; i++)
        if (strcmp(issues[i], text) == 0)
            return;
    if (*n_issues < 16) {
        snprintf(issues[*n_issues], 160, "%s", text);
        (*n_issues)++;
    }
}

static int issue_cmp(const void *a, const void *b)
{
    return strcmp((const char *)a, (const char *)b);
}

/* ---------------------------- flatten ----------------------------- */

static void put_ni(char *buf, size_t cap, NI x)
{
    if (x.has)
        snprintf(buf, cap, "%ld", x.v);
    else
        buf[0] = '\0';
}

static void json_triples(char *buf, size_t cap, const RegTriple *regs,
                         int n)
{
    StrBuf sb;
    int i;
    sb_init(&sb);
    sb_putc(&sb, '[');
    for (i = 0; i < n; i++) {
        char tmp[48];
        if (i)
            sb_putc(&sb, ',');
        snprintf(tmp, sizeof tmp, "[%d,%d,%d]", regs[i].p, regs[i].a,
                 regs[i].d);
        sb_puts(&sb, tmp);
    }
    sb_putc(&sb, ']');
    snprintf(buf, cap, "%s", sb.buf ? sb.buf : "[]");
    sb_free(&sb);
}

static void json_special(char *buf, size_t cap, const OpnaState *st)
{
    static const char *names[4] = {"op1", "op2", "op3", "op4"};
    StrBuf sb;
    int i;
    sb_init(&sb);
    sb_putc(&sb, '[');
    for (i = 0; i < 4; i++) {
        char tmp[64], f[24], b[24];
        if (i)
            sb_putc(&sb, ',');
        put_ni(f, sizeof f, st->special_fnum[i]);
        put_ni(b, sizeof b, st->special_block[i]);
        snprintf(tmp, sizeof tmp, "[\"%s\",%s,%s]", names[i],
                 f[0] ? f : "null", b[0] ? b : "null");
        sb_puts(&sb, tmp);
    }
    sb_putc(&sb, ']');
    snprintf(buf, cap, "%s", sb.buf ? sb.buf : "[]");
    sb_free(&sb);
}

static void json_special_raw(char *buf, size_t cap, const OpnaState *st)
{
    StrBuf sb;
    int i;
    sb_init(&sb);
    sb_putc(&sb, '[');
    if (st->has_special_raw) {
        for (i = 0; i < 3; i++) {
            char tmp[48], lo[24], hi[24];
            if (i)
                sb_putc(&sb, ',');
            put_ni(lo, sizeof lo, st->special_raw[i][0]);
            put_ni(hi, sizeof hi, st->special_raw[i][1]);
            snprintf(tmp, sizeof tmp, "[%s,%s]",
                     lo[0] ? lo : "null", hi[0] ? hi : "null");
            sb_puts(&sb, tmp);
        }
    }
    sb_putc(&sb, ']');
    snprintf(buf, cap, "%s", sb.buf ? sb.buf : "[]");
    sb_free(&sb);
}

#define OP_FIELDS(X) \
    X(dt); X(mul); X(tl); X(ks); X(ar); X(am_enabled); X(d1r); \
    X(d2r); X(sl); X(rr); X(ssg_eg_raw); X(ssg_eg_enabled); \
    X(ssg_eg_shape)

static void write_header(FILE *out, int is_segment)
{
    static const char *op_order[4] = {"op1", "op3", "op2", "op4"};
    static const char *op_fields[13] = {
        "dt", "mul", "tl", "ks", "ar", "am_enabled", "d1r", "d2r",
        "sl", "rr", "ssg_eg_raw", "ssg_eg_enabled", "ssg_eg_shape"};
    static const char *key_names[4] = {"op1", "op2", "op3", "op4"};
    int i, j;
    fputs("source_event_id,address,command,register,data,port,"
          "chip_instance,chip_type,clock_hz,clock_raw,ch,vgmticks,"
          "ev_type,changed,rising_mask,falling_mask,continuity_id,"
          "original_event_id,loop_iteration,original_vgmticks", out);
    if (is_segment)
        fputs(",segment_id,vgmticks_end", out);
    for (i = 0; i < 4; i++)
        for (j = 0; j < 13; j++)
            fprintf(out, ",%s_%s", op_order[i], op_fields[j]);
    fputs(",key_mask,key_register_raw,fnum_low_raw,fnum_high_raw,"
          "fnum,block,frequency_high_latch_raw,algorithm,feedback,"
          "left_enabled,right_enabled,ams,pms,special_frequencies,"
          "special_frequency_high_latch_raw,special_frequencies_raw,"
          "timer_a_high_raw,timer_a_low_raw,timer_b_raw,mode_raw,"
          "channel3_special_enabled,csm_enabled,six_channel_enabled,"
          "channel_enable_raw,lfo_raw,lfo_enabled,lfo_rate,"
          "prescaler_address,fm_prescale_divisor,channel_registers,"
          "shared_registers", out);
    fputs(",time,key_observed,gate_state,key_reset_assumed,"
          "csm_edges_modeled,prescale_reset_assumed", out);
    for (i = 0; i < 4; i++)
        fprintf(out, ",%s_key_on,%s_key_on_edge,%s_key_off_edge",
                key_names[i], key_names[i], key_names[i]);
    if (is_segment)
        fputs(",duration_samples", out);
    fputc('\n', out);
}

static void op_fields_put(FILE *out, const OpnaOp *op)
{
#define P(field) do { fputc(',', out); ni_put(out, op->field); } while (0)
    OP_FIELDS(P);
#undef P
}

static void write_event(FILE *out, const Event *e, int is_segment)
{
    static const int bank_for_name[4] = {0, 1, 2, 3}; /* columns op1,op3,op2,op4 take banks in order */
    static const int key_bits[4] = {1, 2, 4, 8};
    const OpnaState *st = &e->state;
    char jbuf[8192];
    int i;
    if (e->has_ids)
        fprintf(out, "%ld,%ld,%ld,%ld,%ld,%ld,%ld,YM2608,%ld,%ld,"
                "%ld,%llu,%s,%s,%ld,%ld,%ld,%ld,%ld,%llu",
                e->source_event_id, e->address, e->command, e->reg,
                e->data, e->port, e->chip_instance, e->clock_hz,
                e->clock_raw, e->ch, (unsigned long long)e->vgmticks,
                e->ev_type, e->changed ? "True" : "False",
                e->rising_mask, e->falling_mask, e->continuity_id,
                e->original_event_id, e->loop_iteration,
                (unsigned long long)e->original_vgmticks);
    else
        fprintf(out, ",,,,,%ld,%ld,YM2608,%ld,%ld,%ld,0,initial,"
                "False,0,0,0,,0,", e->port, e->chip_instance,
                e->clock_hz, e->clock_raw, e->ch);
    if (is_segment)
        fprintf(out, ",%ld,%ld", e->segment_id, e->vgmticks_end);
    for (i = 0; i < 4; i++)
        op_fields_put(out, &st->ops[bank_for_name[i]]);
    fprintf(out, ",%ld", st->key_mask);
#define PN(field) do { fputc(',', out); ni_put(out, st->field); } while (0)
    PN(key_register_raw); PN(fnum_low_raw); PN(fnum_high_raw);
    PN(fnum); PN(block); PN(frequency_high_latch_raw);
    PN(algorithm); PN(feedback); PN(left_enabled); PN(right_enabled);
    PN(ams); PN(pms);
#undef PN
    json_special(jbuf, sizeof jbuf, st);
    csvw_field(out, jbuf, 0);
    fputc(',', out);
    ni_put(out, st->special_frequency_high_latch_raw);
    json_special_raw(jbuf, sizeof jbuf, st);
    csvw_field(out, jbuf, 0);
#define PN(field) do { fputc(',', out); ni_put(out, st->field); } while (0)
    PN(timer_a_high_raw); PN(timer_a_low_raw); PN(timer_b_raw);
    PN(mode_raw); PN(channel3_special_enabled); PN(csm_enabled);
    PN(six_channel_enabled); PN(channel_enable_raw); PN(lfo_raw);
    PN(lfo_enabled); PN(lfo_rate); PN(prescaler_address);
#undef PN
    fprintf(out, ",%ld", st->fm_prescale_divisor);
    json_triples(jbuf, sizeof jbuf, st->channel_regs,
                 st->n_channel_regs);
    csvw_field(out, jbuf, 0);
    json_triples(jbuf, sizeof jbuf, st->shared_regs, st->n_shared_regs);
    csvw_field(out, jbuf, 0);
    {
        char tbuf[64];
        opll_fmt_double(tbuf, sizeof tbuf,
                        (double)e->vgmticks / 44100.0);
        fprintf(out, ",%s,%s,%s,True,False,True", tbuf,
                st->key_register_raw.has ? "True" : "False",
                st->key_mask ? "held" : "released");
    }
    for (i = 0; i < 4; i++)
        fprintf(out, ",%d,%d,%d",
                (st->key_mask & key_bits[i]) ? 1 : 0,
                (e->rising_mask & key_bits[i]) ? 1 : 0,
                (e->falling_mask & key_bits[i]) ? 1 : 0);
    if (is_segment)
        fprintf(out, ",%lld",
                (long long)e->vgmticks_end - (long long)e->vgmticks);
    fputc('\n', out);
}

/* ------------------------------ main ------------------------------ */

int natopna_dump(const FmRow *rows, size_t n_rows,
                 uint64_t end_vgmticks, const char *states_path,
                 const char *segments_path, const char *unmodeled_path,
                 JVal *issues, char **err)
{
    RegState *chips[2] = {NULL, NULL};
    long identities[2][2];
    Event *current[2][6];
    EventVec events = {0}, segments = {0};
    Unmodeled *unmodeled = NULL;
    size_t n_unmodeled = 0, cap_unmodeled = 0;
    char issue_set[16][160];
    int n_issues = 0;
    int csm_observed = 0;
    long long previous_id = -1, previous_address = -1;
    uint64_t previous_tick = 0;
    long previous_iteration = 0;
    (void)previous_iteration;
    size_t ri;
    int rc = -1;
    FILE *out;

    *err = NULL;
    memset(current, 0, sizeof current);
    for (ri = 0; ri < n_rows; ri++) {
        const FmRow *row = &rows[ri];
        int instance = row->instance;
        int port = row->port;
        long expected_command;
        int role, supported;
        RegState *chip;
        int channels[6], n_channels, ci;
        const char *kind = NULL;
        long rising = 0, falling = 0;

        expected_command = (0x56 + port) + (instance ? 0x50 : 0);
        if ((instance != 0 && instance != 1) || (port != 0 && port != 1)
            || row->command != expected_command
            || strcmp(row->chip_type, "YM2608") != 0
            || row->reg < 0 || row->reg > 255
            || row->data < 0 || row->data > 255 || row->clock_hz <= 0
            || (row->clock_raw & 0x80000000L)
            || row->clock_hz != (row->clock_raw & 0x3fffffffL)
            || (instance == 1 && !(row->clock_raw & 0x40000000L))) {
            *err = xstrdup("Invalid OPNA register evidence");
            goto done;
        }
        {
            int expected_ch =
                natopna_register_channel(row->reg, row->data, port);
            if (row->ch != expected_ch) {
                *err = xstrdup("OPNA trace channel disagrees with "
                               "register control");
                goto done;
            }
        }
        /* loop_count == 1: iteration is always 0 and the
         * original ids/ticks equal the event's own. */
        if (row->event_id < 0
            || row->event_id <= previous_id
            || (long long)row->address <= previous_address
            || !(previous_tick <= row->vgmticks
                 && row->vgmticks <= end_vgmticks)) {
            *err = xstrdup("OPNA evidence must be in source order and "
                           "within source end");
            goto done;
        }
        previous_id = row->event_id;
        previous_address = row->address;
        previous_tick = row->vgmticks;
        previous_iteration = 0;
        if (!chips[instance]) {
            int ch;
            chips[instance] = xmalloc(sizeof(RegState));
            regstate_init(chips[instance]);
            identities[instance][0] = row->clock_hz;
            identities[instance][1] = row->clock_raw;
            for (ch = 0; ch < 6; ch++) {
                Event *e = xmalloc(sizeof *e);
                memset(e, 0, sizeof *e);
                e->port = ch / 3;
                e->chip_instance = instance;
                e->clock_hz = row->clock_hz;
                e->clock_raw = row->clock_raw;
                e->ch = ch;
                e->ev_type = "initial";
                snapshot(chips[instance], ch, &e->state);
                current[instance][ch] = e;
            }
        } else if (identities[instance][0] != row->clock_hz
                   || identities[instance][1] != row->clock_raw) {
            *err = xstrdup("OPNA clock/variant changed within one "
                           "source stream");
            goto done;
        }
        role = register_role(row->reg, port);
        supported = role_supported(role);
        if (!supported) {
            char text[160];
            if (n_unmodeled == cap_unmodeled) {
                cap_unmodeled = cap_unmodeled ? cap_unmodeled * 2 : 64;
                unmodeled = xrealloc(unmodeled,
                                     cap_unmodeled * sizeof *unmodeled);
            }
            unmodeled[n_unmodeled].source_event_id = row->event_id;
            unmodeled[n_unmodeled].address = row->address;
            unmodeled[n_unmodeled].command = row->command;
            unmodeled[n_unmodeled].reg = row->reg;
            unmodeled[n_unmodeled].data = row->data;
            unmodeled[n_unmodeled].port = port;
            unmodeled[n_unmodeled].chip_instance = instance;
            unmodeled[n_unmodeled].clock_hz = row->clock_hz;
            unmodeled[n_unmodeled].clock_raw = row->clock_raw;
            unmodeled[n_unmodeled].vgmticks = row->vgmticks;
            unmodeled[n_unmodeled].domain = role_name(role);
            unmodeled[n_unmodeled].original_event_id =
                row->event_id;
            unmodeled[n_unmodeled].loop_iteration = 0;
            unmodeled[n_unmodeled].original_vgmticks =
                row->vgmticks;
            n_unmodeled++;
            snprintf(text, sizeof text,
                     "YM2608: %s writes retained without source-domain "
                     "Segment interpretation", role_name(role));
            issue_add(issue_set, &n_issues, text);
            continue;
        }
        chip = chips[instance];
        n_channels = reg_write(chip, row->reg, row->data, port, &kind,
                               &rising, &falling, channels);
        if (n_channels == 0) {
            char text[160];
            if (n_unmodeled == cap_unmodeled) {
                cap_unmodeled = cap_unmodeled ? cap_unmodeled * 2 : 64;
                unmodeled = xrealloc(unmodeled,
                                     cap_unmodeled * sizeof *unmodeled);
            }
            unmodeled[n_unmodeled].source_event_id = row->event_id;
            unmodeled[n_unmodeled].address = row->address;
            unmodeled[n_unmodeled].command = row->command;
            unmodeled[n_unmodeled].reg = row->reg;
            unmodeled[n_unmodeled].data = row->data;
            unmodeled[n_unmodeled].port = port;
            unmodeled[n_unmodeled].chip_instance = instance;
            unmodeled[n_unmodeled].clock_hz = row->clock_hz;
            unmodeled[n_unmodeled].clock_raw = row->clock_raw;
            unmodeled[n_unmodeled].vgmticks = row->vgmticks;
            snprintf(unmodeled[n_unmodeled].domain_buf,
                     sizeof unmodeled[n_unmodeled].domain_buf, "%s",
                     kind);
            unmodeled[n_unmodeled].domain =
                unmodeled[n_unmodeled].domain_buf;
            unmodeled[n_unmodeled].original_event_id =
                row->event_id;
            unmodeled[n_unmodeled].loop_iteration = 0;
            unmodeled[n_unmodeled].original_vgmticks =
                row->vgmticks;
            n_unmodeled++;
            snprintf(text, sizeof text,
                     "YM2608: %s writes retained without FM channel "
                     "effect", kind);
            issue_add(issue_set, &n_issues, text);
        }
        for (ci = 0; ci < n_channels; ci++) {
            int ch = channels[ci];
            Event *prior = current[instance][ch];
            Event event;
            memset(&event, 0, sizeof event);
            event.has_ids = 1;
            event.source_event_id = row->event_id;
            event.address = row->address;
            event.command = row->command;
            event.reg = row->reg;
            event.data = row->data;
            event.port = port;
            event.chip_instance = instance;
            event.clock_hz = row->clock_hz;
            event.clock_raw = row->clock_raw;
            event.ch = ch;
            event.vgmticks = row->vgmticks;
            event.ev_type = kind;
            event.rising_mask = rising;
            event.falling_mask = falling;
            snapshot(chip, ch, &event.state);
            event.changed = !state_eq(&event.state, &prior->state);
            event.continuity_id = chip->continuity[ch];
            event.original_event_id = row->event_id;
            event.loop_iteration = 0;
            event.original_vgmticks = row->vgmticks;
            ev_push(&events, &event);
            if (event.state.csm_enabled.has
                && event.state.csm_enabled.v == 1)
                csm_observed = 1;
            if (event.changed || role == ROLE_COMMON_TIMER
                || role == ROLE_PRESCALER) {
                Event seg = *prior;
                seg.segment_id = (long)segments.n;
                seg.vgmticks_end = (long)row->vgmticks;
                ev_push(&segments, &seg);
                {
                    Event *e = xmalloc(sizeof *e);
                    *e = event;
                    free(prior);
                    current[instance][ch] = e;
                }
            }
        }
    }
    {
        int inst, ch;
        Event *all[12];
        int n_all = 0, i, j;
        for (inst = 0; inst < 2; inst++)
            for (ch = 0; ch < 6; ch++)
                if (current[inst][ch])
                    all[n_all++] = current[inst][ch];
        for (i = 0; i < n_all; i++)
            for (j = i + 1; j < n_all; j++)
                if (all[j]->chip_instance < all[i]->chip_instance
                    || (all[j]->chip_instance == all[i]->chip_instance
                        && all[j]->ch < all[i]->ch)) {
                    Event *tmp = all[i];
                    all[i] = all[j];
                    all[j] = tmp;
                }
        for (i = 0; i < n_all; i++) {
            Event seg = *all[i];
            seg.segment_id = (long)segments.n;
            seg.vgmticks_end = (long)end_vgmticks;
            ev_push(&segments, &seg);
        }
    }
    if (csm_observed)
        issue_add(issue_set, &n_issues,
                  "YM2608: CSM timer-generated key edges are not "
                  "modeled");
    qsort(issue_set, (size_t)n_issues, 160, issue_cmp);
    {
        int i;
        for (i = 0; i < n_issues; i++)
            jv_push(issues, jv_string(issue_set[i]));
    }

    out = fopen(states_path, "wb");
    if (!out) {
        *err = xstrdup("cannot open OPNA states output");
        goto done;
    }
    write_header(out, 0);
    {
        size_t i;
        for (i = 0; i < events.n; i++)
            write_event(out, &events.v[i], 0);
    }
    fclose(out);
    out = fopen(segments_path, "wb");
    if (!out) {
        *err = xstrdup("cannot open OPNA segments output");
        goto done;
    }
    write_header(out, 1);
    {
        size_t i;
        for (i = 0; i < segments.n; i++)
            write_event(out, &segments.v[i], 1);
    }
    fclose(out);
    out = fopen(unmodeled_path, "wb");
    if (!out) {
        *err = xstrdup("cannot open OPNA unmodeled output");
        goto done;
    }
    fputs("source_event_id,address,command,register,data,port,"
          "chip_instance,chip_type,clock_hz,clock_raw,vgmticks,"
          "domain,original_event_id,loop_iteration,original_vgmticks\n",
          out);
    {
        size_t i;
        for (i = 0; i < n_unmodeled; i++) {
            const Unmodeled *u = &unmodeled[i];
            fprintf(out, "%ld,%ld,%ld,%ld,%ld,%ld,%ld,YM2608,%ld,%ld,"
                    "%llu,%s,%ld,%ld,%llu\n",
                    u->source_event_id, u->address, u->command, u->reg,
                    u->data, u->port, u->chip_instance, u->clock_hz,
                    u->clock_raw, (unsigned long long)u->vgmticks,
                    u->domain, u->original_event_id, u->loop_iteration,
                    (unsigned long long)u->original_vgmticks);
        }
    }
    fclose(out);
    rc = 0;

done:
    {
        int inst, ch;
        for (inst = 0; inst < 2; inst++) {
            free(chips[inst]);
            for (ch = 0; ch < 6; ch++)
                free(current[inst][ch]);
        }
    }
    free(events.v);
    free(segments.v);
    free(unmodeled);
    return rc;
}
