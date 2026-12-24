/*
 * dvgm.c - see dvgm.h.  Mirrors py/musical_vgm.py's
 * scheduled_writes() and write_vgm() for the accepted (non-native)
 * plan, plus the ownership/staging behaviour of
 * vgm2mml.py:_write_direct_vgm.
 */
#include "dvgm.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "csvw.h"
#include "sha256.h"
#include "util.h"

#define GROW(arr, n, cap)                                                  \
    do {                                                                   \
        if ((n) >= (cap)) {                                                \
            (cap) = (cap) ? (cap) * 2 : 8;                                 \
            (arr) = xrealloc((arr), (cap) * sizeof *(arr));                \
        }                                                                  \
    } while (0)

enum { CHIP_PSG, CHIP_SCC, CHIP_OPLL };

typedef struct {
    long long sample;
    int chip;
    long register_;
    long port;
    long data;
    uint8_t command[4];
    size_t command_len;
    const char *unit_id;        /* borrowed; NULL for None */
    int has_source_sample;
    long long source_sample;
    int has_source_event;
    long long source_event_id;
    const long *source_indices; /* borrowed */
    size_t n_indices;
    const char *reason;         /* borrowed */
    const char *origin;         /* borrowed */
    long long target_address;
} Write;

typedef struct {
    Write *writes;
    size_t n, cap;
    uint8_t ay[16];
    uint8_t opll[64];
    int native_rhythm, overlay_rhythm, overlay_mode;
    long native_rhythm_volumes[56];     /* by register 0x36..0x38 */
    long overlay_levels[5];
    long scc_volumes[5];
    int scc_gates[5];
    int scc_enable;
    long psg_volumes[3];
    int psg_envelopes[3];
    long psg_modes[3];
    int psg_gates[3];
} Sched;

static void emit(Sched *s, int chip, long reg, long data,
                 const PlanControl *control, long port, long long sample,
                 const char *reason)
{
    Write *w;
    GROW(s->writes, s->n, s->cap);
    w = &s->writes[s->n++];
    memset(w, 0, sizeof *w);
    w->chip = chip;
    w->register_ = reg;
    w->port = port;
    w->data = data;
    if (control) {
        w->sample = control->sample;
        w->reason = control->kind;
        w->unit_id = control->unit_id;
        w->has_source_sample = control->has_source_sample;
        w->source_sample = control->source_sample;
        w->has_source_event = control->has_source_event;
        w->source_event_id = control->source_event_id;
        w->source_indices = control->source_indices;
        w->n_indices = control->n_indices;
        w->origin = control->origin;
    } else {
        w->sample = sample;
        w->reason = reason;
        w->origin = "reset_assumption";
    }
    if (chip == CHIP_PSG) {
        w->command[0] = 0xa0;
        w->command[1] = (uint8_t)reg;
        w->command[2] = (uint8_t)data;
        w->command_len = 3;
        s->ay[reg] = (uint8_t)data;
    } else if (chip == CHIP_SCC) {
        w->command[0] = 0xd2;
        w->command[1] = (uint8_t)port;
        w->command[2] = (uint8_t)reg;
        w->command[3] = (uint8_t)data;
        w->command_len = 4;
    } else {
        w->command[0] = 0x51;
        w->command[1] = (uint8_t)reg;
        w->command[2] = (uint8_t)data;
        w->command_len = 3;
        s->opll[reg] = (uint8_t)data;
    }
}

static void psg_mix(Sched *s, const PlanControl *control)
{
    int mixer = (s->ay[7] & 0xc0) | 63;
    int ch;
    for (ch = 0; ch < 3; ch++) {
        long mode = s->psg_gates[ch] ? s->psg_modes[ch] : 0;
        if (mode & 1)
            mixer &= ~(1 << ch);
        if (mode & 2)
            mixer &= ~(1 << (ch + 3));
    }
    emit(s, CHIP_PSG, 7, mixer, control, 0, 0, NULL);
}

static const Plan *sort_plan;

static int control_cmp(const void *a, const void *b)
{
    size_t ia = *(const size_t *)a, ib = *(const size_t *)b;
    const PlanControl *ca = &sort_plan->controls[ia];
    const PlanControl *cb = &sort_plan->controls[ib];
    if (ca->sample != cb->sample)
        return ca->sample < cb->sample ? -1 : 1;
    if (ca->order != cb->order)
        return ca->order < cb->order ? -1 : 1;
    return ia < ib ? -1 : ia > ib ? 1 : 0;
}

static void scheduled_writes(const Plan *plan, Sched *s)
{
    int has_psg = 0, has_scc = 0, has_opll = 0;
    size_t i, *order;
    memset(s, 0, sizeof *s);
    s->ay[7] = 63;
    for (i = 0; i < plan->n_controls; i++) {
        if (strcmp(plan->controls[i].chip, "psg") == 0)
            has_psg = 1;
        else if (strcmp(plan->controls[i].chip, "scc") == 0)
            has_scc = 1;
        else if (strcmp(plan->controls[i].chip, "opll") == 0)
            has_opll = 1;
    }
    if (has_psg) {
        int ch;
        emit(s, CHIP_PSG, 7, 63, NULL, 0, 0, "initial_state");
        for (ch = 0; ch < 3; ch++)
            emit(s, CHIP_PSG, 8 + ch, 0, NULL, 0, 0, "initial_state");
    }
    if (has_scc) {
        int ch;
        emit(s, CHIP_SCC, 0, 0, NULL, 3, 0, "initial_state");
        for (ch = 0; ch < 5; ch++)
            emit(s, CHIP_SCC, ch, 0, NULL, 2, 0, "initial_state");
    }
    if (has_opll) {
        static const int regs[] = {
            0, 1, 2, 3, 4, 5, 6, 7, 0x0e,
            0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17, 0x18,
            0x20, 0x21, 0x22, 0x23, 0x24, 0x25, 0x26, 0x27, 0x28,
            0x30, 0x31, 0x32, 0x33, 0x34, 0x35, 0x36, 0x37, 0x38
        };
        size_t r;
        for (r = 0; r < sizeof regs / sizeof regs[0]; r++)
            emit(s, CHIP_OPLL, regs[r], 0, NULL, 0, 0, "initial_state");
    }
    order = xmalloc((plan->n_controls ? plan->n_controls : 1) *
                    sizeof(size_t));
    for (i = 0; i < plan->n_controls; i++)
        order[i] = i;
    sort_plan = plan;
    qsort(order, plan->n_controls, sizeof(size_t), control_cmp);
    for (i = 0; i < plan->n_controls; i++) {
        const PlanControl *c = &plan->controls[order[i]];
        const char *chip = c->chip, *kind = c->kind;
        long ch = c->channel;
        const long *v = c->value;
        if (strcmp(chip, "psg") == 0) {
            if (strcmp(kind, "pitch") == 0) {
                emit(s, CHIP_PSG, 2 * ch, v[0] & 255, c, 0, 0, NULL);
                emit(s, CHIP_PSG, 2 * ch + 1, v[0] >> 8, c, 0, 0, NULL);
            } else if (strcmp(kind, "volume") == 0) {
                s->psg_volumes[ch] = v[0];
                emit(s, CHIP_PSG, 8 + ch,
                     s->psg_envelopes[ch] ? 16 : v[0], c, 0, 0, NULL);
            } else if (strcmp(kind, "gate") == 0) {
                s->psg_gates[ch] = v[0] != 0;
                psg_mix(s, c);
            } else if (strcmp(kind, "psg_mode") == 0) {
                s->psg_modes[ch] = v[0];
                psg_mix(s, c);
            } else if (strcmp(kind, "psg_noise") == 0) {
                emit(s, CHIP_PSG, 6, v[0], c, 0, 0, NULL);
            } else if (strcmp(kind, "psg_envelope_enable") == 0) {
                s->psg_envelopes[ch] = v[0] != 0;
                emit(s, CHIP_PSG, 8 + ch,
                     v[0] ? 16 : s->psg_volumes[ch], c, 0, 0, NULL);
            } else if (strcmp(kind, "psg_envelope_period") == 0) {
                emit(s, CHIP_PSG, 11, v[0] & 255, c, 0, 0, NULL);
                emit(s, CHIP_PSG, 12, v[0] >> 8, c, 0, 0, NULL);
            } else if (strcmp(kind, "psg_envelope_shape") == 0) {
                emit(s, CHIP_PSG, 13, v[0], c, 0, 0, NULL);
            }
        } else if (strcmp(chip, "scc") == 0) {
            if (strcmp(kind, "pitch") == 0) {
                emit(s, CHIP_SCC, 2 * ch, v[0] & 255, c, 1, 0, NULL);
                emit(s, CHIP_SCC, 2 * ch + 1, v[0] >> 8, c, 1, 0, NULL);
            } else if (strcmp(kind, "volume") == 0) {
                s->scc_volumes[ch] = v[0];
                emit(s, CHIP_SCC, ch, v[0], c, 2, 0, NULL);
            } else if (strcmp(kind, "gate") == 0) {
                int enable = 0, idx;
                s->scc_gates[ch] = v[0] != 0;
                for (idx = 0; idx < 5; idx++)
                    if (s->scc_gates[idx])
                        enable |= 1 << idx;
                s->scc_enable = enable;
                emit(s, CHIP_SCC, 0, enable, c, 3, 0, NULL);
            } else if (strcmp(kind, "waveform") == 0) {
                size_t k;
                long base = (ch < 3 ? ch : 3) * 32;
                for (k = 0; k < c->n_value; k++)
                    emit(s, CHIP_SCC, base + (long)k, v[k], c, 0, 0,
                         NULL);
            } else if (strcmp(kind, "wave_write") == 0) {
                emit(s, CHIP_SCC, v[0] * 32 + v[1], v[2], c, 0, 0,
                     NULL);
            }
        } else if (strcmp(chip, "opll") == 0) {
            if (strcmp(kind, "pitch") == 0) {
                long fnum = v[0], block = v[1], sustain = v[2];
                long high = (s->opll[0x20 + ch] & 16) | (fnum >> 8) |
                            (block << 1) | (sustain << 5);
                emit(s, CHIP_OPLL, 0x10 + ch, fnum & 255, c, 0, 0,
                     NULL);
                emit(s, CHIP_OPLL, 0x20 + ch, high, c, 0, 0, NULL);
            } else if (strcmp(kind, "volume") == 0) {
                emit(s, CHIP_OPLL, 0x30 + ch,
                     (s->opll[0x30 + ch] & 0xf0) | (15 - v[0]), c, 0,
                     0, NULL);
            } else if (strcmp(kind, "instrument") == 0) {
                emit(s, CHIP_OPLL, 0x30 + ch,
                     (v[0] << 4) | (s->opll[0x30 + ch] & 15), c, 0, 0,
                     NULL);
            } else if (strcmp(kind, "gate") == 0) {
                emit(s, CHIP_OPLL, 0x20 + ch,
                     (s->opll[0x20 + ch] & ~16) | (v[0] ? 16 : 0), c,
                     0, 0, NULL);
            } else if (strcmp(kind, "patch_write") == 0) {
                emit(s, CHIP_OPLL, v[0], v[1], c, 0, 0, NULL);
            } else if (strcmp(kind, "rhythm_register") == 0) {
                long reg = v[0], data = v[1];
                if (reg == 0x0e) {
                    s->native_rhythm = (int)(data & 31);
                    s->overlay_rhythm &= ~s->native_rhythm;
                    data = data | s->overlay_rhythm |
                           (s->overlay_mode ? 32 : 0);
                } else if (reg == 0x36 || reg == 0x37 || reg == 0x38) {
                    static const int bits[5] = {16, 8, 4, 2, 1};
                    static const int addrs[5] = {0x36, 0x37, 0x38,
                                                 0x38, 0x37};
                    static const int shifts[5] = {0, 0, 4, 0, 4};
                    int inst;
                    s->native_rhythm_volumes[reg] = data;
                    for (inst = 0; inst < 5; inst++) {
                        if (reg == addrs[inst] &&
                            (s->overlay_rhythm & bits[inst]))
                            data = (data & ~(15 << shifts[inst])) |
                                   ((15 - s->overlay_levels[inst]) <<
                                    shifts[inst]);
                    }
                }
                emit(s, CHIP_OPLL, reg, data, c, 0, 0, NULL);
            } else if (strcmp(kind, "percussion") == 0) {
                static const int bits[5] = {16, 8, 4, 2, 1};
                static const int regs[5] = {0x36, 0x37, 0x38, 0x38,
                                            0x37};
                static const int shifts[5] = {0, 0, 4, 0, 4};
                long inst = v[0], volume = v[1];
                int enabled = v[2] != 0;
                int bit = bits[inst];
                long reg = regs[inst], shift = shifts[inst];
                long data;
                s->overlay_mode = 1;
                if (enabled) {
                    s->overlay_rhythm &= ~bit;
                    emit(s, CHIP_OPLL, 0x0e,
                         32 | s->native_rhythm | s->overlay_rhythm,
                         c, 0, 0, NULL);
                    data = (s->opll[reg] & ~(15 << shift)) |
                           ((15 - volume) << shift);
                    emit(s, CHIP_OPLL, reg, data, c, 0, 0, NULL);
                    s->overlay_rhythm |= bit;
                    s->overlay_levels[inst] = volume;
                } else {
                    s->overlay_rhythm &= ~bit;
                    data = (s->opll[reg] & ~(15 << shift)) |
                           (s->native_rhythm_volumes[reg] &
                            (15 << shift));
                    emit(s, CHIP_OPLL, reg, data, c, 0, 0, NULL);
                }
                emit(s, CHIP_OPLL, 0x0e,
                     32 | s->native_rhythm | s->overlay_rhythm, c, 0,
                     0, NULL);
            }
        }
    }
    free(order);
    if (!plan->has_loop) {
        /* finite end, chips in sorted order: opll, psg, scc */
        if (has_opll) {
            int ch;
            for (ch = 0; ch < 9; ch++)
                emit(s, CHIP_OPLL, 0x20 + ch,
                     s->opll[0x20 + ch] & ~16, NULL, 0,
                     plan->end_sample, "finite_end");
            emit(s, CHIP_OPLL, 0x0e, s->opll[0x0e] & 32, NULL, 0,
                 plan->end_sample, "finite_end");
        }
        if (has_psg) {
            int ch;
            emit(s, CHIP_PSG, 7, 63, NULL, 0, plan->end_sample,
                 "finite_end");
            for (ch = 0; ch < 3; ch++)
                emit(s, CHIP_PSG, 8 + ch, 0, NULL, 0,
                     plan->end_sample, "finite_end");
        }
        if (has_scc)
            emit(s, CHIP_SCC, 0, 0, NULL, 3, plan->end_sample,
                 "finite_end");
    }
}

/* ---------------------------------------------------------------- */
/* write_vgm encoding.                                              */
/* ---------------------------------------------------------------- */

typedef struct {
    uint8_t *bytes;
    size_t len, cap;
} ByteBuf;

static void bb_put(ByteBuf *b, const void *data, size_t n)
{
    if (b->len + n > b->cap) {
        b->cap = (b->len + n) * 2 + 64;
        b->bytes = xrealloc(b->bytes, b->cap);
    }
    memcpy(b->bytes + b->len, data, n);
    b->len += n;
}

static void bb_u32(ByteBuf *b, size_t offset, uint32_t value)
{
    b->bytes[offset] = (uint8_t)value;
    b->bytes[offset + 1] = (uint8_t)(value >> 8);
    b->bytes[offset + 2] = (uint8_t)(value >> 16);
    b->bytes[offset + 3] = (uint8_t)(value >> 24);
}

static void emit_wait(ByteBuf *body, long long samples)
{
    while (samples > 0) {
        long count = samples > 65535 ? 65535 : (long)samples;
        uint8_t w[3] = {0x61, (uint8_t)count, (uint8_t)(count >> 8)};
        bb_put(body, w, 3);
        samples -= count;
    }
}

/* source_gd3(): the GD3 block of the source file, or NULL.  On a
 * malformed block returns non-NULL with *err set. */
static const uint8_t *source_gd3(const uint8_t *raw, size_t size,
                                 size_t *out_len, char **err)
{
    uint32_t offset;
    size_t start, stop;
    if (size < 0x18) {
        *out_len = 0;
        return NULL;
    }
    offset = (uint32_t)raw[0x14] | ((uint32_t)raw[0x15] << 8) |
             ((uint32_t)raw[0x16] << 16) | ((uint32_t)raw[0x17] << 24);
    if (!offset) {
        *out_len = 0;
        return NULL;
    }
    start = 0x14 + offset;
    if (start + 12 > size || memcmp(raw + start, "Gd3 ", 4) != 0) {
        *err = xstrdup("Invalid source GD3 block");
        return NULL;
    }
    stop = start + 12 +
           ((size_t)raw[start + 8] | ((size_t)raw[start + 9] << 8) |
            ((size_t)raw[start + 10] << 16) |
            ((size_t)raw[start + 11] << 24));
    if (stop > size) {
        *err = xstrdup("Truncated source GD3 block");
        return NULL;
    }
    *out_len = stop - start;
    return raw + start;
}

static void sha256_hex_of_file(const char *path, char out[65])
{
    FILE *f = fopen(path, "rb");
    Sha256 s;
    uint8_t buf[8192], digest[32];
    size_t n, i;
    sha256_init(&s);
    if (f) {
        while ((n = fread(buf, 1, sizeof buf, f)) > 0)
            sha256_update(&s, buf, n);
        fclose(f);
    }
    sha256_final(&s, digest);
    for (i = 0; i < 32; i++)
        snprintf(out + i * 2, 3, "%02x", digest[i]);
    out[64] = 0;
}

static int write_file(const char *path, const uint8_t *data, size_t n)
{
    FILE *f = fopen(path, "wb");
    if (!f)
        return -1;
    if (n && fwrite(data, 1, n, f) != n) {
        fclose(f);
        return -1;
    }
    return fclose(f) == 0 ? 0 : -1;
}

static char *path_join(const char *a, const char *b)
{
    StrBuf sb;
    sb_init(&sb);
    sb_puts(&sb, a);
    if (sb.len && sb.buf[sb.len - 1] != '/')
        sb_putc(&sb, '/');
    sb_puts(&sb, b);
    return sb.buf;
}

/* The writes.csv row text for one write (csv module semantics:
 * \r\n line endings, minimal quoting). */
static void write_writes_csv(const char *path, Sched *s)
{
    FILE *f = fopen(path, "wb");
    size_t i;
    if (!f)
        return;
    fputs("write_id,sample,chip,register,port,data,command_hex,"
          "unit_id,source_sample,source_event_id,source_indices,"
          "reason,origin,target_command_address\r\n",
          f);
    for (i = 0; i < s->n; i++) {
        Write *w = &s->writes[i];
        char hex[16];
        size_t k;
        StrBuf idx;
        for (k = 0; k < w->command_len; k++)
            snprintf(hex + k * 2, 3, "%02x", w->command[k]);
        hex[w->command_len * 2] = 0;
        sb_init(&idx);
        sb_putc(&idx, '[');
        for (k = 0; k < w->n_indices; k++) {
            if (k)
                sb_puts(&idx, ", ");
            sb_printf(&idx, "%ld", w->source_indices[k]);
        }
        sb_putc(&idx, ']');
        {
            /* fields that may need quoting: unit_id, indices,
             * reason, origin (csv QUOTE_MINIMAL) */
            char *fields[14];
            char num[32];
            int fi;
            fields[0] = num;
            snprintf(num, sizeof num, "%zu", i);
            /* build the row manually with csv quoting */
            {
                StrBuf row;
                const char *vals[14];
                char bufs[8][32];
                sb_init(&row);
                snprintf(bufs[0], 32, "%zu", i);
                snprintf(bufs[1], 32, "%lld", w->sample);
                snprintf(bufs[2], 32, "%ld", w->register_);
                snprintf(bufs[3], 32, "%ld", w->port);
                snprintf(bufs[4], 32, "%ld", w->data);
                snprintf(bufs[5], 32, "%lld", w->target_address);
                if (w->has_source_sample)
                    snprintf(bufs[6], 32, "%lld", w->source_sample);
                else
                    bufs[6][0] = 0;
                if (w->has_source_event)
                    snprintf(bufs[7], 32, "%lld", w->source_event_id);
                else
                    bufs[7][0] = 0;
                vals[0] = bufs[0];
                vals[1] = bufs[1];
                vals[2] = w->chip == CHIP_PSG ? "psg"
                            : w->chip == CHIP_SCC ? "scc" : "opll";
                vals[3] = bufs[2];
                vals[4] = bufs[3];
                vals[5] = bufs[4];
                vals[6] = hex;
                vals[7] = w->unit_id ? w->unit_id : "";
                vals[8] = bufs[6];
                vals[9] = bufs[7];
                vals[10] = idx.buf ? idx.buf : "[]";
                vals[11] = w->reason ? w->reason : "";
                vals[12] = w->origin ? w->origin : "";
                vals[13] = bufs[5];
                for (fi = 0; fi < 14; fi++) {
                    const char *v = vals[fi];
                    if (fi)
                        sb_putc(&row, ',');
                    if (strpbrk(v, ",\"\r\n")) {
                        const char *p;
                        sb_putc(&row, '"');
                        for (p = v; *p; p++) {
                            if (*p == '"')
                                sb_putc(&row, '"');
                            sb_putc(&row, *p);
                        }
                        sb_putc(&row, '"');
                    } else {
                        sb_puts(&row, v);
                    }
                }
                sb_puts(&row, "\r\n");
                fputs(row.buf, f);
                sb_free(&row);
            }
            (void)fields;
        }
        sb_free(&idx);
    }
    fclose(f);
}

JVal *direct_vgm_write(const Plan *plan, const uint8_t *src,
                       size_t src_size, const char *vgm_path,
                       const char *outdir, const char *stem,
                       char **err_type, char **err_msg)
{
    Sched sched;
    ByteBuf body = {0}, raw = {0};
    long long cursor = 0;
    int has_loop_addr = 0;
    long long loop_address = 0;
    size_t i;
    char *tracks_dir = NULL, *target = NULL, *manifest_path = NULL,
         *mapping_path = NULL;
    char *tmp_vgm = NULL, *tmp_csv = NULL, *tmp_manifest = NULL;
    JVal *record = NULL;
    const uint8_t *gd3 = NULL;
    size_t gd3_len = 0;
    char *gd3_err = NULL;
    int native = 0;
    const JVal *profile = plan_meta_get(plan, "target_profile");
    if (profile && profile->kind == JV_STRING &&
        strcmp(profile->text, "native") == 0)
        native = 1;
    if (native) {
        *err_type = xstrdup("ValueError");
        *err_msg = xstrdup("Native VGM profile is not ported yet");
        return NULL;
    }
    scheduled_writes(plan, &sched);
    /* body with waits and loop point */
    for (i = 0; i < sched.n; i++) {
        Write *w = &sched.writes[i];
        long long sample = w->sample;
        if (sample < cursor) {
            *err_type = xstrdup("ValueError");
            *err_msg = xstrdup("Scheduled musical writes move "
                               "backwards");
            goto fail;
        }
        if (plan->has_loop && !has_loop_addr &&
            cursor <= plan->song_loop_sample &&
            plan->song_loop_sample <= sample) {
            emit_wait(&body, plan->song_loop_sample - cursor);
            cursor = plan->song_loop_sample;
            loop_address = 256 + (long long)body.len;
            has_loop_addr = 1;
        }
        emit_wait(&body, sample - cursor);
        cursor = sample;
        w->target_address = 256 + (long long)body.len;
        bb_put(&body, w->command, w->command_len);
    }
    {
        long long sample = plan->end_sample;
        if (sample < cursor) {
            *err_type = xstrdup("ValueError");
            *err_msg = xstrdup("Scheduled musical writes move "
                               "backwards");
            goto fail;
        }
        if (plan->has_loop && !has_loop_addr &&
            cursor <= plan->song_loop_sample &&
            plan->song_loop_sample <= sample) {
            emit_wait(&body, plan->song_loop_sample - cursor);
            cursor = plan->song_loop_sample;
            loop_address = 256 + (long long)body.len;
            has_loop_addr = 1;
        }
        emit_wait(&body, sample - cursor);
        cursor = sample;
    }
    bb_put(&body, "\x66", 1);
    /* header */
    {
        uint8_t header[256];
        memset(header, 0, sizeof header);
        memcpy(header, "Vgm ", 4);
        bb_put(&raw, header, 256);
        bb_u32(&raw, 8, 0x171);
        bb_u32(&raw, 0x34, 256 - 0x34);
        bb_u32(&raw, 0x18, (uint32_t)plan->end_sample);
        /* Python write_vgm: a clock field is written only for a
         * chip that appears in plan.controls, with the value from
         * chip_clocks when present and a per-chip default
         * otherwise.  chip_clocks entries for chips without
         * controls (e.g. an empty opll lane) write nothing. */
        {
            static const struct {
                const char *chip;
                size_t off;
                uint32_t dflt;
            } clock_fields[3] = {
                { "psg", 0x74, 1789773 },
                { "scc", 0x9c, 1789773 },
                { "opll", 0x10, 3579545 },
            };
            int fi;
            int has_psg = 0;
            for (fi = 0; fi < 3; fi++) {
                const char *chip = clock_fields[fi].chip;
                uint32_t value = clock_fields[fi].dflt;
                int present = 0;
                size_t k;
                for (k = 0; k < plan->n_controls; k++)
                    if (strcmp(plan->controls[k].chip, chip) == 0)
                        present = 1;
                if (!present)
                    continue;
                if (strcmp(chip, "psg") == 0)
                    has_psg = 1;
                for (k = 0; k < plan->n_clocks; k++)
                    if (strcmp(plan->clock_chips[k], chip) == 0)
                        value = (uint32_t)plan->clock_hz[k];
                bb_u32(&raw, clock_fields[fi].off, value);
            }
            if (has_psg)
                raw.bytes[0x78] = 0x10;
        }
        if (has_loop_addr) {
            bb_u32(&raw, 0x1c, (uint32_t)(loop_address - 0x1c));
            bb_u32(&raw, 0x20,
                   (uint32_t)(plan->end_sample - plan->song_loop_sample));
        }
    }
    bb_put(&raw, body.bytes, body.len);
    gd3 = source_gd3(src, src_size, &gd3_len, &gd3_err);
    if (gd3_err) {
        *err_type = xstrdup("ValueError");
        *err_msg = gd3_err;
        goto fail;
    }
    if (gd3) {
        if (gd3_len < 12 ||
            (size_t)((uint32_t)gd3[8] | ((uint32_t)gd3[9] << 8) |
                     ((uint32_t)gd3[10] << 16) |
                     ((uint32_t)gd3[11] << 24)) + 12 != gd3_len) {
            *err_type = xstrdup("ValueError");
            *err_msg = xstrdup("GD3 declared length differs from "
                               "the supplied block");
            goto fail;
        }
        bb_u32(&raw, 0x14, (uint32_t)(raw.len - 0x14));
        bb_put(&raw, gd3, gd3_len);
    }
    bb_u32(&raw, 4, (uint32_t)(raw.len - 4));
    /* paths and ownership */
    tracks_dir = path_join(outdir, "tracks");
    {
        StrBuf t;
        sb_init(&t);
        sb_puts(&t, tracks_dir);
        sb_putc(&t, '/');
        sb_puts(&t, stem);
        sb_puts(&t, ".vgm");
        target = t.buf;
    }
    {
        StrBuf t;
        sb_init(&t);
        sb_puts(&t, outdir);
        sb_putc(&t, '/');
        sb_puts(&t, stem);
        sb_puts(&t, ".direct_vgm.json");
        manifest_path = t.buf;
    }
    {
        StrBuf t;
        sb_init(&t);
        sb_puts(&t, outdir);
        sb_putc(&t, '/');
        sb_puts(&t, stem);
        sb_puts(&t, ".vgm.writes.csv");
        mapping_path = t.buf;
    }
    /* ownership: an existing target must match the previous
     * manifest's digest and source. */
    {
        struct stat st;
        if (stat(target, &st) == 0) {
            FILE *f = fopen(manifest_path, "rb");
            int owned = 0;
            if (f) {
                char *text = NULL;
                long n;
                fseek(f, 0, SEEK_END);
                n = ftell(f);
                fseek(f, 0, SEEK_SET);
                text = xmalloc((size_t)n + 1);
                if (n > 0 && fread(text, 1, (size_t)n, f) != (size_t)n)
                    n = 0;
                text[n] = 0;
                fclose(f);
                {
                    /* extract "vgm_sha256" and "source" strings */
                    char digest[65];
                    sha256_hex_of_file(target, digest);
                    {
                        StrBuf needle;
                        sb_init(&needle);
                        sb_puts(&needle, "\"vgm_sha256\": \"");
                        sb_puts(&needle, digest);
                        sb_putc(&needle, '"');
                        if (strstr(text, needle.buf))
                            owned = 1;
                        sb_free(&needle);
                    }
                    {
                        StrBuf needle;
                        sb_init(&needle);
                        sb_puts(&needle, "\"source\": \"");
                        sb_puts(&needle, vgm_path);
                        sb_putc(&needle, '"');
                        if (!strstr(text, needle.buf))
                            owned = 0;
                        sb_free(&needle);
                    }
                }
                free(text);
            }
            if (!owned) {
                StrBuf m;
                sb_init(&m);
                sb_puts(&m, "Direct VGM target is unowned or "
                            "modified: ");
                sb_puts(&m, target);
                *err_type = xstrdup("ValueError");
                *err_msg = m.buf;
                goto fail;
            }
        }
    }
    mkdir(tracks_dir, 0777);
    /* stage into temp files inside outdir, then replace */
    {
        StrBuf t;
        sb_init(&t);
        sb_puts(&t, outdir);
        sb_puts(&t, "/.direct_vgm_tmp.vgm");
        tmp_vgm = t.buf;
        sb_init(&t);
        sb_puts(&t, outdir);
        sb_puts(&t, "/.direct_vgm_tmp.csv");
        tmp_csv = t.buf;
        sb_init(&t);
        sb_puts(&t, outdir);
        sb_puts(&t, "/.direct_vgm_tmp.json");
        tmp_manifest = t.buf;
    }
    if (write_file(tmp_vgm, raw.bytes, raw.len) != 0) {
        *err_type = xstrdup("OSError");
        *err_msg = xstrdup("could not write direct VGM");
        goto fail;
    }
    write_writes_csv(tmp_csv, &sched);
    record = jv_object();
    jv_set(record, "status", jv_string("success"));
    jv_set(record, "source", jv_string(vgm_path));
    jv_set(record, "vgm", jv_string(target));
    {
        char digest[65];
        sha256_hex_prefix(raw.bytes, raw.len, digest, 64);
        jv_set(record, "vgm_sha256", jv_string(digest));
    }
    jv_set(record, "controls", jv_int((long long)plan->n_controls));
    jv_set(record, "writes", jv_int((long long)sched.n));
    jv_set(record, "end_sample", jv_int(plan->end_sample));
    jv_set(record, "compiler_invoked", jv_bool(0));
    jv_set(record, "mml_generated", jv_bool(0));
    {
        char *text = jv_dumps(record, 2, 0);
        StrBuf with_nl;
        sb_init(&with_nl);
        sb_puts(&with_nl, text);
        sb_putc(&with_nl, '\n');
        free(text);
        if (write_file(tmp_manifest, (const uint8_t *)with_nl.buf,
                       with_nl.len) != 0) {
            sb_free(&with_nl);
            *err_type = xstrdup("OSError");
            *err_msg = xstrdup("could not write direct VGM manifest");
            goto fail;
        }
        sb_free(&with_nl);
    }
    rename(tmp_vgm, target);
    rename(tmp_csv, mapping_path);
    rename(tmp_manifest, manifest_path);
fail:
    free(tracks_dir);
    free(target);
    free(manifest_path);
    free(mapping_path);
    if (tmp_vgm) {
        remove(tmp_vgm);
        free(tmp_vgm);
    }
    if (tmp_csv) {
        remove(tmp_csv);
        free(tmp_csv);
    }
    if (tmp_manifest) {
        remove(tmp_manifest);
        free(tmp_manifest);
    }
    free(body.bytes);
    free(raw.bytes);
    free(sched.writes);
    return record;
}

/* ---------------------------------------------------------------- */
/* Native profile: py/native_vgm.py.                                */
/* ---------------------------------------------------------------- */

#include "jsondom.h"
#include "native_internal.h"

/* Look up an integer in a params pair-list JSON text. */
static int params_int(const char *params_json, const char *name,
                      long long dflt, int *found)
{
    JDValue *jd;
    long long out = dflt;
    size_t i;
    *found = 0;
    if (!params_json)
        return 0;
    jd = jd_parse(params_json);
    if (!jd)
        return 0;
    if (jd->type == JD_ARRAY) {
        for (i = 0; i < jd->count; i++) {
            JDValue *pair = jd->items[i];
            if (pair->type == JD_ARRAY && pair->count >= 2 &&
                pair->items[0]->type == JD_STRING &&
                strcmp(pair->items[0]->string, name) == 0) {
                JDValue *v = pair->items[1];
                if (v->type == JD_INT) {
                    out = v->integer;
                    *found = 1;
                } else if (v->type == JD_DOUBLE) {
                    out = (long long)v->number;
                    *found = 1;
                }
            }
        }
    }
    jd_free(jd);
    return (int)out;
}

typedef struct {
    long long sample, order;
    uint8_t *command;           /* owned: full command bytes; a PCM
                                 * data-block packet can be far
                                 * longer than a register write */
    size_t command_len;
    const char *chip;           /* borrowed */
    int has_instance;
    long instance;
    const char *section;        /* borrowed */
    long long source_event_id;
    const char *control_id;     /* borrowed */
    char *unit_ids_json;        /* owned: json.dumps of the id list */
    const char *kind;           /* borrowed */
    int preserved_pcm;
    long long target_address;
    size_t seq;
} NRow;

static int nrow_cmp(const void *a, const void *b)
{
    const NRow *ra = a, *rb = b;
    if (ra->sample != rb->sample)
        return ra->sample < rb->sample ? -1 : 1;
    if (ra->order != rb->order)
        return ra->order < rb->order ? -1 : 1;
    return ra->seq < rb->seq ? -1 : ra->seq > rb->seq ? 1 : 0;
}

static int hex_value(char c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

static uint8_t *hex_decode(const char *hex, size_t *out_len)
{
    size_t n = strlen(hex), i;
    uint8_t *out;
    if (n % 2)
        return NULL;
    out = xmalloc(n / 2 + 1);
    for (i = 0; i < n / 2; i++) {
        int hi = hex_value(hex[2 * i]), lo = hex_value(hex[2 * i + 1]);
        if (hi < 0 || lo < 0) {
            free(out);
            return NULL;
        }
        out[i] = (uint8_t)(hi * 16 + lo);
    }
    *out_len = n / 2;
    return out;
}

static void native_fail(char **err_type, char **err_msg,
                        const char *type, const char *msg)
{
    *err_type = xstrdup(type);
    *err_msg = xstrdup(msg);
}

/* encode_control() for one Builder control.  Returns 0 on success. */
static int encode_native_control(const Builder *b, const Control *c,
                                 uint8_t *command, size_t *out_len,
                                 char **err_type, char **err_msg)
{
    const Device *device = &b->devices[c->device];
    const char *chip = device->chip;
    int instance = device->instance;
    int found = 0;
    long reg = params_int(c->params_json, "register", 0, &found);
    long port = params_int(c->params_json, "port", c->port, &found);
    long value = c->value;
    (void)found;
    if (strcmp(chip, "dcsg") == 0) {
        if (strcmp(c->kind, "dcsg_stereo") == 0) {
            long mask = params_int(c->params_json, "stereo_mask", 0,
                                   &found);
            command[0] = instance ? 0x3f : 0x4f;
            command[1] = (uint8_t)mask;
            *out_len = 2;
            return 0;
        }
        if (strcmp(c->kind, "dcsg_latch") == 0) {
            long r = params_int(c->params_json, "register", 0, &found);
            long low = params_int(c->params_json, "low_nibble", 0,
                                  &found);
            command[0] = instance ? 0x30 : 0x50;
            command[1] = (uint8_t)(128 | (r << 4) | low);
            *out_len = 2;
            return 0;
        }
        if (strcmp(c->kind, "dcsg_data") == 0) {
            long bits = params_int(c->params_json, "data_bits", 0,
                                   &found);
            long res = params_int(c->params_json, "reserved", 0,
                                  &found);
            command[0] = instance ? 0x30 : 0x50;
            command[1] = (uint8_t)(bits | res);
            *out_len = 2;
            return 0;
        }
        native_fail(err_type, err_msg, "ValueError",
                    "Unknown DCSG control");
        return -1;
    }
    if (strcmp(chip, "opm") == 0) {
        command[0] = instance ? 0xa4 : 0x54;
        command[1] = (uint8_t)reg;
        command[2] = (uint8_t)value;
        *out_len = 3;
    } else if (strcmp(chip, "opn2") == 0) {
        command[0] = (uint8_t)((instance ? 0xa2 : 0x52) + port);
        command[1] = (uint8_t)reg;
        command[2] = (uint8_t)value;
        *out_len = 3;
    } else if (strcmp(chip, "opna") == 0) {
        command[0] = (uint8_t)((instance ? 0xa6 : 0x56) + port);
        command[1] = (uint8_t)reg;
        command[2] = (uint8_t)value;
        *out_len = 3;
    } else if (strcmp(chip, "opn") == 0) {
        command[0] = 0x55;
        command[1] = (uint8_t)reg;
        command[2] = (uint8_t)value;
        *out_len = 3;
    } else if (strcmp(chip, "opll") == 0) {
        command[0] = instance ? 0xa1 : 0x51;
        command[1] = (uint8_t)reg;
        command[2] = (uint8_t)value;
        *out_len = 3;
    } else if (strcmp(chip, "y8950") == 0) {
        command[0] = 0x5c;
        command[1] = (uint8_t)reg;
        command[2] = (uint8_t)value;
        *out_len = 3;
    } else if (strcmp(chip, "ymf262") == 0) {
        command[0] = port ? 0x5f : 0x5e;
        command[1] = (uint8_t)reg;
        command[2] = (uint8_t)value;
        *out_len = 3;
    } else if (strcmp(chip, "psg") == 0) {
        command[0] = 0xa0;
        command[1] = (uint8_t)(reg | (instance << 7));
        command[2] = (uint8_t)value;
        *out_len = 3;
    } else if (strcmp(chip, "scc") == 0) {
        command[0] = 0xd2;
        command[1] = (uint8_t)(port | (instance << 7));
        command[2] = (uint8_t)reg;
        command[3] = (uint8_t)value;
        *out_len = 4;
    } else if (strcmp(chip, "huc6280") == 0) {
        command[0] = 0xb9;
        command[1] = (uint8_t)(reg | (instance << 7));
        command[2] = (uint8_t)value;
        *out_len = 3;
    } else if (strcmp(chip, "nesapu") == 0) {
        command[0] = 0xb4;
        command[1] = (uint8_t)reg;
        command[2] = (uint8_t)value;
        *out_len = 3;
    } else {
        StrBuf m;
        sb_init(&m);
        sb_puts(&m, "No native register codec for ");
        sb_puts(&m, chip);
        native_fail(err_type, err_msg, "ValueError", m.buf);
        sb_free(&m);
        return -1;
    }
    return 0;
}

static const JVal *perf_meta_get(const JVal *performance,
                                 const char *key)
{
    const JVal *metadata = NULL;
    size_t i;
    if (!performance || performance->kind != JV_OBJECT)
        return NULL;
    for (i = 0; i < performance->on; i++)
        if (strcmp(performance->keys[i], "metadata") == 0)
            metadata = performance->vals[i];
    if (!metadata || metadata->kind != JV_ARRAY)
        return NULL;
    for (i = 0; i < metadata->n; i++) {
        const JVal *pair = metadata->items[i];
        if (pair->kind == JV_ARRAY && pair->n >= 2 &&
            pair->items[0]->kind == JV_STRING &&
            strcmp(pair->items[0]->text, key) == 0)
            return pair->items[1];
    }
    return NULL;
}

static const JVal *perf_obj_get(const JVal *obj, const char *key)
{
    size_t i;
    if (!obj || obj->kind != JV_OBJECT)
        return NULL;
    for (i = 0; i < obj->on; i++)
        if (strcmp(obj->keys[i], key) == 0)
            return obj->vals[i];
    return NULL;
}

static void native_writes_csv(const char *path, NRow *rows, size_t n)
{
    FILE *f = fopen(path, "wb");
    size_t i;
    if (!f)
        return;
    fputs("sample,order,chip,instance,section,source_event_id,"
          "control_id,unit_ids,kind,preserved_pcm,"
          "target_command_address,opcode,bytes,payload_sha256\r\n",
          f);
    for (i = 0; i < n; i++) {
        NRow *r = &rows[i];
        char opcode[8], digest[65], num[32];
        const char *vals[14];
        char bufs[6][32];
        int fi;
        StrBuf row;
        snprintf(opcode, sizeof opcode, "%02x", r->command[0]);
        sha256_hex_prefix(r->command, r->command_len, digest, 64);
        snprintf(bufs[0], 32, "%lld", r->sample);
        snprintf(bufs[1], 32, "%lld", r->order);
        if (r->has_instance)
            snprintf(bufs[2], 32, "%ld", r->instance);
        else
            bufs[2][0] = 0;
        snprintf(bufs[3], 32, "%lld", r->source_event_id);
        snprintf(bufs[4], 32, "%lld", r->target_address);
        snprintf(bufs[5], 32, "%zu", r->command_len);
        vals[0] = bufs[0];
        vals[1] = bufs[1];
        vals[2] = r->chip;
        vals[3] = bufs[2];
        vals[4] = r->section;
        vals[5] = bufs[3];
        vals[6] = r->control_id;
        vals[7] = r->unit_ids_json;
        vals[8] = r->kind;
        vals[9] = r->preserved_pcm ? "True" : "False";
        vals[10] = bufs[4];
        vals[11] = opcode;
        vals[12] = bufs[5];
        vals[13] = digest;
        (void)num;
        sb_init(&row);
        for (fi = 0; fi < 14; fi++) {
            const char *v = vals[fi];
            if (fi)
                sb_putc(&row, ',');
            if (strpbrk(v, ",\"\r\n")) {
                const char *p;
                sb_putc(&row, '"');
                for (p = v; *p; p++) {
                    if (*p == '"')
                        sb_putc(&row, '"');
                    sb_putc(&row, *p);
                }
                sb_putc(&row, '"');
            } else {
                sb_puts(&row, v);
            }
        }
        sb_puts(&row, "\r\n");
        fputs(row.buf, f);
        sb_free(&row);
    }
    fclose(f);
}

JVal *direct_vgm_write_native(const Builder *b,
                              const JVal *performance, int has_loop,
                              const uint8_t *src, size_t src_size,
                              const char *vgm_path, const char *outdir,
                              const char *stem, char **err_type,
                              char **err_msg)
{
    NRow *rows = NULL;
    size_t n_rows = 0, cap_rows = 0, i;
    ByteBuf body = {0};
    uint8_t *header = NULL;
    size_t header_len = 0;
    long long cursor = 0;
    int has_loop_addr = 0;
    long long loop_address = 0, loop_sample = 0;
    int source_loop = has_loop;
    long long loop_order = 0;
    int has_loop_order = 0;
    JVal *record = NULL;
    uint8_t *raw = NULL;
    size_t raw_len = 0;
    const uint8_t *gd3 = NULL;
    size_t gd3_len = 0;
    char *gd3_err = NULL;
    uint8_t *meta_gd3 = NULL;
    size_t meta_gd3_len = 0;
    char *tracks_dir = NULL, *target = NULL, *manifest_path = NULL,
         *mapping_path = NULL, *tmp_vgm = NULL, *tmp_csv = NULL,
         *tmp_manifest = NULL;
    /* rows from controls */
    for (i = 0; i < b->n_controls; i++) {
        const Control *c = &b->controls[i];
        const Device *device = &b->devices[c->device];
        NRow *r;
        GROW(rows, n_rows, cap_rows);
        r = &rows[n_rows];
        memset(r, 0, sizeof *r);
        r->seq = n_rows;
        n_rows++;
        {
            uint8_t encoded[8];
            if (encode_native_control(b, c, encoded, &r->command_len,
                                      err_type, err_msg) != 0)
                goto fail;
            r->command = (uint8_t *)xmalloc(
                r->command_len ? r->command_len : 1);
            memcpy(r->command, encoded, r->command_len);
        }
        if (r->command_len == 0) {
            StrBuf m;
            sb_init(&m);
            sb_puts(&m, "Native codec produced no command: ");
            sb_puts(&m, c->control_id);
            native_fail(err_type, err_msg, "ValueError", m.buf);
            sb_free(&m);
            goto fail;
        }
        r->sample = (long long)c->sample;
        r->order = c->order;
        r->chip = device->chip;
        r->has_instance = 1;
        r->instance = device->instance;
        r->section = c->section;
        r->source_event_id = c->source_event_id;
        r->control_id = c->control_id;
        r->kind = c->kind;
        r->preserved_pcm = 0;
        {
            StrBuf ids;
            size_t k;
            sb_init(&ids);
            sb_putc(&ids, '[');
            for (k = 0; k < c->n_unit_ids; k++) {
                char *quoted;
                JVal *one;
                if (k)
                    sb_puts(&ids, ", ");
                one = jv_string(b->units[c->unit_ids[k]].unit_id);
                quoted = jv_dumps(one, 0, 1);
                sb_puts(&ids, quoted);
                free(quoted);
                jv_free(one);
            }
            sb_putc(&ids, ']');
            r->unit_ids_json = ids.buf ? ids.buf : xstrdup("[]");
        }
    }
    for (i = 0; i < b->n_packets; i++) {
        const Packet *p = &b->packets[i];
        NRow *r;
        size_t len = 0;
        uint8_t *bytes = hex_decode(p->command_hex, &len);
        if (!bytes || len == 0) {
            StrBuf m;
            sb_init(&m);
            sb_puts(&m, "Empty native PCM packet: ");
            sb_puts(&m, p->packet_id);
            free(bytes);
            native_fail(err_type, err_msg, "ValueError", m.buf);
            sb_free(&m);
            goto fail;
        }
        GROW(rows, n_rows, cap_rows);
        r = &rows[n_rows];
        memset(r, 0, sizeof *r);
        r->seq = n_rows;
        n_rows++;
        r->command = bytes;
        r->command_len = len;
        r->sample = (long long)p->sample;
        r->order = p->order;
        r->chip = p->chip;
        r->has_instance = 0;
        r->section = "pcm";
        r->source_event_id = p->source_event_id;
        r->control_id = p->packet_id;
        r->unit_ids_json = xstrdup("[]");
        r->kind = p->kind;
        r->preserved_pcm = 1;
    }
    qsort(rows, n_rows, sizeof(NRow), nrow_cmp);
    for (i = 1; i < n_rows; i++) {
        if (rows[i].sample == rows[i - 1].sample &&
            rows[i].order == rows[i - 1].order) {
            native_fail(err_type, err_msg, "ValueError",
                        "Two native operations claim the same "
                        "source event position");
            goto fail;
        }
    }
    for (i = 0; i < n_rows; i++) {
        if (rows[i].sample < 0 ||
            rows[i].sample > (long long)b->end_sample) {
            native_fail(err_type, err_msg, "ValueError",
                        "Native operation outside the source "
                        "timeline");
            goto fail;
        }
    }
    /* header */
    {
        const JVal *hex = perf_obj_get(performance,
                                       "source_header_hex");
        size_t src_len = 0;
        uint8_t *source;
        uint32_t version;
        if (!hex || hex->kind != JV_STRING) {
            native_fail(err_type, err_msg, "ValueError",
                        "Native performance has no valid source "
                        "header");
            goto fail;
        }
        source = hex_decode(hex->text, &src_len);
        if (!source || src_len < 0x40 ||
            memcmp(source, "Vgm ", 4) != 0) {
            free(source);
            native_fail(err_type, err_msg, "ValueError",
                        "Native performance has no valid source "
                        "header");
            goto fail;
        }
        version = (uint32_t)source[8] | ((uint32_t)source[9] << 8) |
                  ((uint32_t)source[10] << 16) |
                  ((uint32_t)source[11] << 24);
        if (version >= 0x170 && src_len >= 0xc0) {
            uint32_t extra = (uint32_t)source[0xbc] |
                             ((uint32_t)source[0xbd] << 8) |
                             ((uint32_t)source[0xbe] << 16) |
                             ((uint32_t)source[0xbf] << 24);
            if (extra &&
                !(0xc0 <= 0xbc + extra && 0xbc + extra < src_len)) {
                free(source);
                native_fail(err_type, err_msg, "ValueError",
                            "Native VGM extra header outside the "
                            "retained header is unsupported");
                goto fail;
            }
        }
        header_len = src_len < 256 ? 256 : src_len;
        header = xmalloc(header_len);
        memset(header, 0, header_len);
        memcpy(header, source, src_len);
        free(source);
        if (version < 0x151)
            memset(header + 0x38, 0, header_len - 0x38);
        if (version < 0x110)
            memset(header + 0x28, 0, 12);
        {
            static const struct { const char *chip; size_t off; }
            offsets[] = {
                {"dcsg", 0x0c}, {"opll", 0x10}, {"opm", 0x30},
                {"segapcm", 0x38}, {"opna", 0x48}, {"opn2", 0x2c},
                {"nesapu", 0x84}, {"psg", 0x74}, {"msm6258", 0x90},
                {"msm6295", 0x98}, {"scc", 0x9c}, {"c140", 0xa8},
                {"huc6280", 0xa4}
            };
            size_t di;
            for (di = 0; di < b->n_devices; di++) {
                const char *chip = b->devices[di].chip;
                size_t oi;
                int seen_chip = 0;
                for (oi = 0; oi < di; oi++)
                    if (strcmp(b->devices[oi].chip, chip) == 0)
                        seen_chip = 1;
                if (seen_chip)
                    continue;
                {
                    size_t off = 0;
                    int known = 0;
                    const Device *primary = NULL;
                    uint32_t clock;
                    int any_instance = 0;
                    uint32_t first_hz = 0;
                    int distinct = 0;
                    size_t dj;
                    for (oi = 0; oi < sizeof offsets /
                                        sizeof offsets[0]; oi++)
                        if (strcmp(offsets[oi].chip, chip) == 0) {
                            off = offsets[oi].off;
                            known = 1;
                        }
                    if (!known) {
                        StrBuf m;
                        sb_init(&m);
                        sb_puts(&m, "No native VGM header codec "
                                    "for ");
                        sb_puts(&m, chip);
                        native_fail(err_type, err_msg, "ValueError",
                                    m.buf);
                        sb_free(&m);
                        goto fail;
                    }
                    for (dj = 0; dj < b->n_devices; dj++) {
                        const Device *d = &b->devices[dj];
                        if (strcmp(d->chip, chip) != 0)
                            continue;
                        if (!primary)
                            first_hz = d->clock_hz;
                        else if (d->clock_hz != first_hz)
                            distinct = 1;
                        if (!primary || d->instance == 0)
                            if (!primary || primary->instance != 0)
                                primary = d;
                        if (d->instance)
                            any_instance = 1;
                    }
                    if (!primary)
                        primary = &b->devices[di];
                    if (distinct) {
                        native_fail(err_type, err_msg, "ValueError",
                                    "Distinct per-instance clocks "
                                    "require a structured "
                                    "extra-header projection");
                        goto fail;
                    }
                    clock = primary->clock_hz |
                            (primary->clock_raw & 0xc0000000u);
                    if (any_instance)
                        clock |= 0x40000000u;
                    header[off] = (uint8_t)clock;
                    header[off + 1] = (uint8_t)(clock >> 8);
                    header[off + 2] = (uint8_t)(clock >> 16);
                    header[off + 3] = (uint8_t)(clock >> 24);
                    if (strcmp(chip, "dcsg") == 0) {
                        int found = 0;
                        long v = params_int(primary->params_json,
                                            "feedback", 0, &found);
                        if (found) {
                            header[0x28] = (uint8_t)v;
                            header[0x29] = (uint8_t)(v >> 8);
                        }
                        v = params_int(primary->params_json,
                                       "shift_width", 0, &found);
                        if (found)
                            header[0x2a] = (uint8_t)v;
                        v = params_int(primary->params_json,
                                       "flags", 0, &found);
                        if (found)
                            header[0x2b] = (uint8_t)v;
                    } else if (strcmp(chip, "segapcm") == 0) {
                        int found = 0;
                        long v = params_int(primary->params_json,
                                            "interface", 0, &found);
                        if (found) {
                            header[0x3c] = (uint8_t)v;
                            header[0x3d] = (uint8_t)(v >> 8);
                            header[0x3e] = (uint8_t)(v >> 16);
                            header[0x3f] = (uint8_t)(v >> 24);
                        }
                    } else if (strcmp(chip, "msm6258") == 0) {
                        int found = 0;
                        long v = params_int(primary->params_json,
                                            "flags", 0, &found);
                        if (found)
                            header[0x94] = (uint8_t)v;
                    } else if (strcmp(chip, "c140") == 0) {
                        int found = 0;
                        long v = params_int(primary->params_json,
                                            "chip_type", 0, &found);
                        if (found)
                            header[0x96] = (uint8_t)v;
                    }
                }
            }
        }
        {
            uint32_t v = version > 0x171 ? version : 0x171;
            header[8] = (uint8_t)v;
            header[9] = (uint8_t)(v >> 8);
            header[10] = (uint8_t)(v >> 16);
            header[11] = (uint8_t)(v >> 24);
        }
        header[0x34] = (uint8_t)(header_len - 0x34);
        header[0x35] = (uint8_t)((header_len - 0x34) >> 8);
        header[0x36] = (uint8_t)((header_len - 0x34) >> 16);
        header[0x37] = (uint8_t)((header_len - 0x34) >> 24);
        memset(header + 4, 0, 4);
        memset(header + 0x14, 0, 4);
        memset(header + 0x18, 0, 4);
        memset(header + 0x1c, 0, 4);
        memset(header + 0x20, 0, 4);
    }
    /* loop setup */
    if (source_loop) {
        const JVal *ls = perf_obj_get(performance,
                                      "song_loop_sample");
        const JVal *lo = perf_obj_get(performance,
                                      "song_loop_order");
        const JVal *wo = perf_meta_get(performance,
                                       "wait_override_in_loop");
        if (!ls || ls->kind != JV_INT ||
            !(0 <= ls->integer &&
              ls->integer < (long long)b->end_sample)) {
            native_fail(err_type, err_msg, "ValueError",
                        "Source song loop requested without a "
                        "valid native boundary");
            goto fail;
        }
        loop_sample = ls->integer;
        if (lo && lo->kind == JV_INT) {
            has_loop_order = 1;
            loop_order = lo->integer;
        }
        if (wo && wo->kind == JV_BOOL && wo->integer) {
            native_fail(err_type, err_msg, "ValueError",
                        "State-dependent wait overrides require "
                        "explicit native loop validation");
            goto fail;
        }
    }
    /* body */
    for (i = 0; i < n_rows; i++) {
        NRow *r = &rows[i];
        long long sample = r->sample;
        if (source_loop && !has_loop_addr) {
            if (cursor <= loop_sample && loop_sample < sample) {
                emit_wait(&body, loop_sample - cursor);
                cursor = loop_sample;
                loop_address = (long long)header_len +
                               (long long)body.len;
                has_loop_addr = 1;
            } else if (loop_sample == sample &&
                       (!has_loop_order || r->order >= loop_order)) {
                emit_wait(&body, sample - cursor);
                cursor = sample;
                loop_address = (long long)header_len +
                               (long long)body.len;
                has_loop_addr = 1;
            }
        }
        if (sample < cursor) {
            native_fail(err_type, err_msg, "ValueError",
                        "Native writes are not ordered in time");
            goto fail;
        }
        emit_wait(&body, sample - cursor);
        cursor = sample;
        r->target_address = (long long)header_len +
                            (long long)body.len;
        bb_put(&body, r->command, r->command_len);
        if (r->command[0] >= 0x80 && r->command[0] <= 0x8f)
            cursor += r->command[0] & 15;
    }
    {
        long long sample = (long long)b->end_sample;
        if (source_loop && !has_loop_addr) {
            if (cursor <= loop_sample && loop_sample < sample) {
                emit_wait(&body, loop_sample - cursor);
                cursor = loop_sample;
                loop_address = (long long)header_len +
                               (long long)body.len;
                has_loop_addr = 1;
            } else if (loop_sample == sample) {
                emit_wait(&body, sample - cursor);
                cursor = sample;
                loop_address = (long long)header_len +
                               (long long)body.len;
                has_loop_addr = 1;
            }
        }
        if (sample < cursor) {
            native_fail(err_type, err_msg, "ValueError",
                        "Native writes are not ordered in time");
            goto fail;
        }
        emit_wait(&body, sample - cursor);
        cursor = sample;
    }
    bb_put(&body, "\x66", 1);
    header[0x18] = (uint8_t)b->end_sample;
    header[0x19] = (uint8_t)(b->end_sample >> 8);
    header[0x1a] = (uint8_t)(b->end_sample >> 16);
    header[0x1b] = (uint8_t)(b->end_sample >> 24);
    if (has_loop_addr) {
        uint32_t v = (uint32_t)(loop_address - 0x1c);
        header[0x1c] = (uint8_t)v;
        header[0x1d] = (uint8_t)(v >> 8);
        header[0x1e] = (uint8_t)(v >> 16);
        header[0x1f] = (uint8_t)(v >> 24);
        v = (uint32_t)(b->end_sample - loop_sample);
        header[0x20] = (uint8_t)v;
        header[0x21] = (uint8_t)(v >> 8);
        header[0x22] = (uint8_t)(v >> 16);
        header[0x23] = (uint8_t)(v >> 24);
    }
    raw_len = header_len + body.len;
    raw = xmalloc(raw_len);
    memcpy(raw, header, header_len);
    memcpy(raw + header_len, body.bytes, body.len);
    gd3 = source_gd3(src, src_size, &gd3_len, &gd3_err);
    if (gd3_err) {
        *err_type = xstrdup("ValueError");
        *err_msg = gd3_err;
        gd3_err = NULL;
        goto fail;
    }
    if (!gd3) {
        const JVal *g = perf_meta_get(performance, "gd3_hex");
        if (g && g->kind == JV_STRING && g->text[0]) {
            meta_gd3 = hex_decode(g->text, &meta_gd3_len);
            if (meta_gd3) {
                gd3 = meta_gd3;
                gd3_len = meta_gd3_len;
            }
        }
    }
    if (gd3) {
        uint32_t declared;
        if (gd3_len < 12 || memcmp(gd3, "Gd3 ", 4) != 0) {
            native_fail(err_type, err_msg, "ValueError",
                        "Invalid native GD3 metadata");
            goto fail;
        }
        declared = (uint32_t)gd3[8] | ((uint32_t)gd3[9] << 8) |
                   ((uint32_t)gd3[10] << 16) |
                   ((uint32_t)gd3[11] << 24);
        if (declared + 12 != gd3_len) {
            native_fail(err_type, err_msg, "ValueError",
                        "Invalid native GD3 metadata");
            goto fail;
        }
        raw[0x14] = (uint8_t)(raw_len - 0x14);
        raw[0x15] = (uint8_t)((raw_len - 0x14) >> 8);
        raw[0x16] = (uint8_t)((raw_len - 0x14) >> 16);
        raw[0x17] = (uint8_t)((raw_len - 0x14) >> 24);
        raw = xrealloc(raw, raw_len + gd3_len);
        memcpy(raw + raw_len, gd3, gd3_len);
        raw_len += gd3_len;
    }
    raw[4] = (uint8_t)(raw_len - 4);
    raw[5] = (uint8_t)((raw_len - 4) >> 8);
    raw[6] = (uint8_t)((raw_len - 4) >> 16);
    raw[7] = (uint8_t)((raw_len - 4) >> 24);
    /* publication (same ownership/staging as the accepted path) */
    tracks_dir = path_join(outdir, "tracks");
    {
        StrBuf t;
        sb_init(&t);
        sb_puts(&t, tracks_dir);
        sb_putc(&t, '/');
        sb_puts(&t, stem);
        sb_puts(&t, ".vgm");
        target = t.buf;
        sb_init(&t);
        sb_puts(&t, outdir);
        sb_putc(&t, '/');
        sb_puts(&t, stem);
        sb_puts(&t, ".direct_vgm.json");
        manifest_path = t.buf;
        sb_init(&t);
        sb_puts(&t, outdir);
        sb_putc(&t, '/');
        sb_puts(&t, stem);
        sb_puts(&t, ".vgm.writes.csv");
        mapping_path = t.buf;
    }
    {
        struct stat st;
        if (stat(target, &st) == 0) {
            FILE *f = fopen(manifest_path, "rb");
            int owned = 0;
            if (f) {
                char *text = NULL;
                long n;
                fseek(f, 0, SEEK_END);
                n = ftell(f);
                fseek(f, 0, SEEK_SET);
                text = xmalloc((size_t)n + 1);
                if (n > 0 && fread(text, 1, (size_t)n, f) != (size_t)n)
                    n = 0;
                text[n] = 0;
                fclose(f);
                {
                    char digest[65];
                    StrBuf needle;
                    sha256_hex_of_file(target, digest);
                    sb_init(&needle);
                    sb_puts(&needle, "\"vgm_sha256\": \"");
                    sb_puts(&needle, digest);
                    sb_putc(&needle, '"');
                    if (strstr(text, needle.buf))
                        owned = 1;
                    sb_free(&needle);
                    sb_init(&needle);
                    sb_puts(&needle, "\"source\": \"");
                    sb_puts(&needle, vgm_path);
                    sb_putc(&needle, '"');
                    if (!strstr(text, needle.buf))
                        owned = 0;
                    sb_free(&needle);
                }
                free(text);
            }
            if (!owned) {
                StrBuf m;
                sb_init(&m);
                sb_puts(&m, "Direct VGM target is unowned or "
                            "modified: ");
                sb_puts(&m, target);
                native_fail(err_type, err_msg, "ValueError", m.buf);
                sb_free(&m);
                goto fail;
            }
        }
    }
    mkdir(tracks_dir, 0777);
    {
        StrBuf t;
        sb_init(&t);
        sb_puts(&t, outdir);
        sb_puts(&t, "/.direct_vgm_tmp.vgm");
        tmp_vgm = t.buf;
        sb_init(&t);
        sb_puts(&t, outdir);
        sb_puts(&t, "/.direct_vgm_tmp.csv");
        tmp_csv = t.buf;
        sb_init(&t);
        sb_puts(&t, outdir);
        sb_puts(&t, "/.direct_vgm_tmp.json");
        tmp_manifest = t.buf;
    }
    if (write_file(tmp_vgm, raw, raw_len) != 0) {
        native_fail(err_type, err_msg, "OSError",
                    "could not write direct VGM");
        goto fail;
    }
    native_writes_csv(tmp_csv, rows, n_rows);
    record = jv_object();
    jv_set(record, "status", jv_string("success"));
    jv_set(record, "source", jv_string(vgm_path));
    jv_set(record, "vgm", jv_string(target));
    {
        char digest[65];
        sha256_hex_prefix(raw, raw_len, digest, 64);
        jv_set(record, "vgm_sha256", jv_string(digest));
    }
    jv_set(record, "controls", jv_int((long long)b->n_controls));
    jv_set(record, "writes", jv_int((long long)n_rows));
    jv_set(record, "end_sample", jv_int((long long)b->end_sample));
    jv_set(record, "compiler_invoked", jv_bool(0));
    jv_set(record, "mml_generated", jv_bool(0));
    {
        char *text = jv_dumps(record, 2, 0);
        StrBuf with_nl;
        sb_init(&with_nl);
        sb_puts(&with_nl, text);
        sb_putc(&with_nl, '\n');
        free(text);
        if (write_file(tmp_manifest, (const uint8_t *)with_nl.buf,
                       with_nl.len) != 0) {
            sb_free(&with_nl);
            native_fail(err_type, err_msg, "OSError",
                        "could not write direct VGM manifest");
            goto fail;
        }
        sb_free(&with_nl);
    }
    rename(tmp_vgm, target);
    rename(tmp_csv, mapping_path);
    rename(tmp_manifest, manifest_path);
fail:
    for (i = 0; i < n_rows; i++) {
        free(rows[i].command);
        free(rows[i].unit_ids_json);
    }
    free(rows);
    free(header);
    free(raw);
    free(meta_gd3);
    free(gd3_err);
    free(body.bytes);
    free(tracks_dir);
    free(target);
    free(manifest_path);
    free(mapping_path);
    if (tmp_vgm) {
        remove(tmp_vgm);
        free(tmp_vgm);
    }
    if (tmp_csv) {
        remove(tmp_csv);
        free(tmp_csv);
    }
    if (tmp_manifest) {
        remove(tmp_manifest);
        free(tmp_manifest);
    }
    return record;
}
