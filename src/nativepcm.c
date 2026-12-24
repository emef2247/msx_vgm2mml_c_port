/*
 * nativepcm.c - Milestone-7 PCM asset builders.
 *
 * Ports the PCM side of py/native_source_music.py's native stage:
 * the MSM6258 analysis (py/native_imports/msm6258.py) on the
 * shared stream decoder (py/native_imports/pcm_stream.py) with
 * its asset builder (py/native_msm6258_pcm.py), and the SegaPCM
 * trace (py/native_imports/segapcm.py) with its asset builder
 * (py/native_segapcm_pcm.py). Only the parts that feed the
 * compared native dumps (pcm_assets) are modelled here; the
 * MSM6258 builder decisions come from the full analysis in
 * natmsm6258.c (natmsm6258_facts), the same single analysis the
 * Python builder reads. Exact rational arithmetic (Fraction) is
 * reproduced with __int128 integer arithmetic.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "native_internal.h"
#include "nativepcm.h"
#include "natmsm6258.h"
#include "sha256.h"

/* ------------------------------------------------------------------ */
/* SHA-256 via the shared src/sha256.c (sample digests).            */
/* ------------------------------------------------------------------ */

static void sha256_of(const uint8_t *data, size_t len, char out[65])
{
    sha256_hex_prefix(data, len, out, 64);
}

/* ------------------------------------------------------------------ */
static uint32_t raw_u32(const uint8_t *raw, size_t pos)
{
    return (uint32_t)raw[pos] | ((uint32_t)raw[pos + 1] << 8) |
           ((uint32_t)raw[pos + 2] << 16) |
           ((uint32_t)raw[pos + 3] << 24);
}

/* StreamDecoder (py/native_imports/pcm_stream.py). Only issue     */
/* existence is tracked: issue details never reach the dumps, but  */
/* a non-empty issue list suppresses MSM6258 assets.               */
/* ------------------------------------------------------------------ */

#define SD_ONE (1ULL << 32)

typedef struct {
    int exists;
    int has_bank; long bank_id;
    int has_step; long step;
    int has_base; long base;
    int has_freq; uint32_t frequency;
    int has_offset; long offset;
    int has_count; long count;
    uint64_t phase;
    long index;
    long start_base;       /* -1 = None */
    int instance, reg, valid, running;
    long start_event;
    size_t start_address;
} SdStream;

typedef struct {
    long source_event_id;
    int chip_instance;
} SdSupply;

typedef struct {
    uint8_t *bank;
    size_t bank_len, bank_cap;
    long *block_off;       /* -1 entry = compressed (None) block */
    long *block_len;
    size_t n_blocks, cap_blocks;
    int compressed;
    SdStream streams[256];
    int order[256];
    int n_order;
    uint64_t cursor;
    long transfer_count;
    int n_issues;
    SdSupply *supplies;
    size_t n_supplies, cap_supplies;
} StreamDecoder;

static void sd_init(StreamDecoder *d)
{
    memset(d, 0, sizeof *d);
}

static void sd_free(StreamDecoder *d)
{
    free(d->bank);
    free(d->block_off);
    free(d->block_len);
    free(d->supplies);
}

typedef struct {
    uint64_t tick;
    int order;
    long source_event_id;
    size_t address;
    int stream_id, instance, reg, data;
    long bank_id, block_id, bank_offset, byte_index;
} SdReady;

static int sd_ready_cmp(const void *a, const void *b)
{
    const SdReady *x = (const SdReady *)a, *y = (const SdReady *)b;
    if (x->tick != y->tick)
        return x->tick < y->tick ? -1 : 1;
    return x->order - y->order;
}

/* advance(end): expands supplies in (tick, order) order, appends
 * them to the decoder's supply log, and feeds each row to the
 * optional callback (the MSM6258 walk consumes them live). */
typedef void (*SdFeed)(void *ctx, const SdReady *row);

static void sd_advance(StreamDecoder *d, uint64_t end, SdFeed feed,
                       void *ctx)
{
    SdReady *ready = NULL;
    size_t n_ready = 0, cap_ready = 0, i;
    int oi;
    for (oi = 0; oi < d->n_order; oi++) {
        SdStream *st = &d->streams[d->order[oi]];
        uint64_t increment, local;
        if (!st->running || !st->has_freq || !st->frequency ||
            st->frequency > 44100)
            continue;
        increment = ((uint64_t)st->frequency * SD_ONE + 22050) / 44100;
        local = d->cursor;
        while (local < end && st->running) {
            uint64_t steps = (SD_ONE - st->phase + increment - 1) /
                             increment;
            long bank_offset;
            size_t bi;
            long block_id = -1;
            if (steps < 1)
                steps = 1;
            if (steps > end - local) {
                st->phase += (end - local) * increment;
                break;
            }
            st->phase += steps * increment - SD_ONE;
            bank_offset = st->offset + st->base +
                          st->index * st->step;
            if (bank_offset < 0 || bank_offset >= (long)d->bank_len) {
                d->n_issues++;
                st->running = 0;
                break;
            }
            for (bi = 0; bi < d->n_blocks; bi++) {
                if (d->block_off[bi] >= 0 &&
                    d->block_off[bi] <= bank_offset &&
                    bank_offset < d->block_off[bi] + d->block_len[bi]) {
                    block_id = (long)bi;
                    break;
                }
            }
            if (n_ready == cap_ready)
                ready = (SdReady *)xgrow(ready, &cap_ready,
                                         sizeof *ready);
            ready[n_ready].tick = local + steps - 1;
            ready[n_ready].order = oi;
            ready[n_ready].source_event_id = st->start_event;
            ready[n_ready].address = st->start_address;
            ready[n_ready].stream_id = d->order[oi];
            ready[n_ready].instance = st->instance;
            ready[n_ready].reg = st->reg;
            ready[n_ready].data = d->bank[bank_offset];
            ready[n_ready].bank_id = st->bank_id;
            ready[n_ready].block_id = block_id;
            ready[n_ready].bank_offset = bank_offset;
            ready[n_ready].byte_index = st->index;
            n_ready++;
            st->index++;
            if (st->index == st->count)
                st->running = 0;
            local += steps;
        }
    }
    qsort(ready, n_ready, sizeof *ready, sd_ready_cmp);
    for (i = 0; i < n_ready; i++) {
        if (d->n_supplies == d->cap_supplies)
            d->supplies = (SdSupply *)xgrow(d->supplies,
                                            &d->cap_supplies,
                                            sizeof *d->supplies);
        d->supplies[d->n_supplies].source_event_id =
            ready[i].source_event_id;
        d->supplies[d->n_supplies].chip_instance = ready[i].instance;
        d->n_supplies++;
        d->transfer_count++;
        if (feed)
            feed(ctx, &ready[i]);
    }
    free(ready);
    d->cursor = end;
}

static void sd_process(StreamDecoder *d, const uint8_t *raw,
                       const NativeEvent *e, long event_id)
{
    size_t pos = e->address;
    int cmd = e->command;
    int sid;
    SdStream *st;
    if (cmd == 0x67) {
        int kind = raw[pos + 2];
        uint32_t length = raw_u32(raw, pos + 3) & 0x7FFFFFFFu;
        if (kind == 4 || kind == 0x44) {
            if (d->n_blocks == d->cap_blocks) {
                d->cap_blocks = d->cap_blocks ? d->cap_blocks * 2 : 16;
                d->block_off = (long *)realloc(
                    d->block_off, d->cap_blocks * sizeof *d->block_off);
                d->block_len = (long *)realloc(
                    d->block_len, d->cap_blocks * sizeof *d->block_len);
            }
            if (kind == 4) {
                d->block_off[d->n_blocks] = (long)d->bank_len;
                d->block_len[d->n_blocks] = (long)length;
                if (d->bank_len + length > d->bank_cap) {
                    size_t need = d->bank_len + length;
                    size_t cap = d->bank_cap ? d->bank_cap : 65536;
                    while (cap < need)
                        cap *= 2;
                    d->bank = (uint8_t *)realloc(d->bank, cap);
                    d->bank_cap = cap;
                }
                memcpy(d->bank + d->bank_len, raw + pos + 7, length);
                d->bank_len += length;
            } else {
                d->compressed = 1;
                d->block_off[d->n_blocks] = -1;
                d->block_len[d->n_blocks] = 0;
                d->n_issues++;
            }
            d->n_blocks++;
        }
        return;
    }
    if (cmd < 0x90 || cmd > 0x95)
        return;
    sid = raw[pos + 1];
    if (sid == 255) {
        if (cmd == 0x94) {
            int k;
            for (k = 0; k < d->n_order; k++)
                d->streams[d->order[k]].running = 0;
        }
        return;
    }
    st = &d->streams[sid];
    if (cmd == 0x90) {
        int target = raw[pos + 2], port = raw[pos + 3],
            reg = raw[pos + 4];
        if (!st->exists) {
            memset(st, 0, sizeof *st);
            st->exists = 1;
            st->start_base = -1;
            st->bank_id = -1;
            st->step = -1;
            st->base = -1;
            st->offset = -1;
            st->count = -1;
            d->order[d->n_order++] = sid;
        }
        st->instance = target >> 7;
        st->reg = reg;
        st->valid = target == 0x17 && port == 0 && reg == 1;
        st->running = 0;
        if (!st->valid)
            d->n_issues++;
        return;
    }
    if (!st->exists) {
        d->n_issues++;
        return;
    }
    if (cmd == 0x91) {
        int bank = raw[pos + 2], step = raw[pos + 3],
            base = raw[pos + 4];
        if (st->running) {
            d->n_issues++;
            st->running = 0;
        }
        st->has_bank = 1;
        st->bank_id = bank;
        st->has_step = 1;
        st->step = step ? step : 1;
        st->has_base = 1;
        st->base = base;
        if (bank != 4) {
            d->n_issues++;
            st->running = 0;
        }
    } else if (cmd == 0x92) {
        st->has_freq = 1;
        st->frequency = raw_u32(raw, pos + 2);
        if (st->frequency > 44100) {
            d->n_issues++;
            st->running = 0;
        }
    } else if (cmd == 0x94) {
        st->running = 0;
    } else if (cmd == 0x93 || cmd == 0x95) {
        st->running = 0;
        if (!st->valid) {
            /* pass */
        } else if (!st->has_bank || !st->has_step || !st->has_base ||
                   !st->has_freq) {
            d->n_issues++;
        } else if (st->bank_id != 4 || d->compressed) {
            d->n_issues++;
        } else if (st->frequency > 44100) {
            /* pass */
        } else if (!st->frequency) {
            d->n_issues++;
        } else {
            long offset = -1, count = -1;
            int have = 0;
            if (cmd == 0x95) {
                int block = raw[pos + 2] | (raw[pos + 3] << 8);
                int flags = raw[pos + 4];
                if (flags) {
                    d->n_issues++;
                } else if (block >= (long)d->n_blocks ||
                           d->block_off[block] < 0) {
                    d->n_issues++;
                } else {
                    offset = d->block_off[block];
                    count = d->block_len[block] / st->step;
                    have = 1;
                }
            } else {
                uint32_t off32 = raw_u32(raw, pos + 2);
                int mode = raw[pos + 6];
                uint32_t length = raw_u32(raw, pos + 7);
                if (off32 == 0xFFFFFFFFu) {
                    if (!st->has_offset) {
                        d->n_issues++;
                    } else {
                        offset = st->offset +
                                 (st->start_base - st->base);
                        have = 1;
                    }
                } else {
                    offset = (long)off32;
                    have = 1;
                }
                if (have) {
                    if (mode != 1 && mode != 3) {
                        d->n_issues++;
                        have = 0;
                    } else {
                        count = mode == 1
                                    ? (long)length
                                    : ((long)d->bank_len - offset) /
                                          st->step;
                    }
                }
            }
            if (have) {
                long start = offset + st->base;
                long final = start + (count - 1) * st->step;
                if (count <= 0 || start < 0 || final < start ||
                    final >= (long)d->bank_len) {
                    d->n_issues++;
                } else {
                    uint64_t increment =
                        ((uint64_t)st->frequency * SD_ONE + 22050) /
                        44100;
                    st->has_offset = 1;
                    st->offset = offset;
                    st->has_count = 1;
                    st->count = count;
                    st->index = 0;
                    st->running = 1;
                    st->phase = SD_ONE - increment;
                    st->start_event = event_id;
                    st->start_address = pos;
                    st->start_base = st->base;
                }
            }
        }
    }
}

/* ------------------------------------------------------------------ */
/* MSM6258 analysis (py/native_imports/msm6258.py), reduced to     */
/* what add_msm6258_pcm consumes. Issue details are dropped; only  */
/* existence matters downstream.                                   */
/* ------------------------------------------------------------------ */

static const int MSM_DIVIDERS[4] = {1024, 768, 512, 512};

typedef struct {
    uint8_t *bytes;
    size_t len;
    int codec_adpcm4;      /* options & 4 at finish time */
    char sha256[65];
} MsmSample;

typedef struct {
    long playback_id;
    int sample_id;         /* -1 = None */
    uint64_t start, end;
    long first_id, last_id;
    long transfer_start, transfer_end;
    long stream_start, stream_end;
    long clock_hz, divider;
    long rate_num, rate_den;   /* reduced Fraction(clock, divider) */
    int pan;
    int reset_observed, decoder_reset_known;
    const char *reset_origin;
    const char *termination;
    int cadence_compatible, independently_playable;
    long *control_ids;
    size_t n_control_ids;
    char (*issues)[40];
    size_t n_issues, cap_issues;
} MsmPlayback;

typedef struct {
    long event_id;
    uint64_t tick;
    int reg, pan, playing; /* state after the write */
} MsmControl;

typedef struct {
    long event_id;
    int instance;
} MsmTransfer;

typedef struct {
    /* walk state */
    const uint8_t *raw;
    size_t raw_len;
    uint32_t raw_clock;
    int options;
    long original_clock;
    long clock;
    int divider;
    uint8_t clock_buffer[4];
    int playing;           /* 0/1 (reset initialization) */
    int pan;
    int missing_clock_reported;
    int n_issues;
    StreamDecoder decoder;
    /* active playback accumulation */
    int has_active;
    uint64_t a_start;
    long a_first, a_last;
    uint8_t *a_bytes;
    size_t a_len, a_cap;
    uint64_t *a_ticks;
    size_t a_nticks, a_cap_ticks;
    long a_transfer_start;
    long a_stream_start;
    long a_clock;
    int a_divider, a_pan;
    int a_reset, a_observed;
    const char *a_origin;
    char (*a_issues)[40];
    size_t a_n_issues, a_cap_issues;
    long *a_controls;
    size_t a_n_controls, a_cap_controls;
    /* results */
    MsmSample *samples;
    size_t n_samples, cap_samples;
    MsmPlayback *playbacks;
    size_t n_playbacks, cap_playbacks;
    MsmControl *controls;
    size_t n_controls, cap_controls;
    MsmTransfer *transfers;
    size_t n_transfers, cap_transfers;
    int stopped_supply;    /* any stopped supply (direct or stream) */
} MsmWalk;

static long gcd_long(long a, long b)
{
    if (a < 0)
        a = -a;
    if (b < 0)
        b = -b;
    while (b) {
        long t = a % b;
        a = b;
        b = t;
    }
    return a ? a : 1;
}

static void msm_issue_push(char (**list)[40], size_t *n, size_t *cap,
                           const char *code)
{
    if (*n == *cap)
        *list = (char (*)[40])xgrow(*list, cap, sizeof **list);
    snprintf((*list)[*n], 40, "%s", code);
    (*n)++;
}

static void msm_begin(MsmWalk *w, uint64_t tick, long event_id,
                      int reset, int observed, const char *origin)
{
    w->has_active = 1;
    w->a_start = tick;
    w->a_first = w->a_last = event_id;
    w->a_len = 0;
    w->a_nticks = 0;
    w->a_transfer_start = (long)w->n_transfers;
    w->a_stream_start = w->decoder.transfer_count;
    w->a_clock = w->clock;
    w->a_divider = w->divider;
    w->a_pan = w->pan;
    w->a_reset = reset;
    w->a_observed = observed;
    w->a_origin = origin;
    w->a_n_issues = 0;
    w->a_n_controls = 0;
}

static void msm_finish(MsmWalk *w, uint64_t tick, const char *reason)
{
    MsmPlayback *p;
    int sample_id = -1;
    long rate_num = 0, rate_den = 1;
    int cadence = 0;
    size_t i;
    if (!w->has_active)
        return;
    if (w->a_len) {
        char digest[65];
        sha256_of(w->a_bytes, w->a_len, digest);
        for (i = 0; i < w->n_samples; i++) {
            if (w->samples[i].len == w->a_len &&
                strcmp(w->samples[i].sha256, digest) == 0 &&
                ((w->samples[i].codec_adpcm4 != 0) ==
                 ((w->options & 4) != 0)) &&
                memcmp(w->samples[i].bytes, w->a_bytes,
                       w->a_len) == 0) {
                sample_id = (int)i;
                break;
            }
        }
        if (sample_id < 0) {
            MsmSample *s;
            if (w->n_samples == w->cap_samples)
                w->samples = (MsmSample *)xgrow(w->samples,
                                                &w->cap_samples,
                                                sizeof *w->samples);
            s = &w->samples[w->n_samples++];
            sample_id = (int)w->n_samples - 1;
            s->bytes = (uint8_t *)malloc(w->a_len);
            memcpy(s->bytes, w->a_bytes, w->a_len);
            s->len = w->a_len;
            s->codec_adpcm4 = (w->options & 4) != 0;
            memcpy(s->sha256, digest, 65);
        }
    }
    if (w->a_clock) {
        long g = gcd_long(w->a_clock, w->a_divider);
        rate_num = w->a_clock / g;
        rate_den = w->a_divider / g;
    }
    if (w->a_len && w->a_clock) {
        /* cadence: |first - start| <= 1, max_i |t_i - first -
         * i*88200*divider/clock| <= 1, tail <= 1 (exact). */
        uint64_t first = w->a_ticks[0];
        __int128 clock = w->a_clock, divider = w->a_divider;
        int ok = 1;
        __int128 tail;
        if (first > w->a_start + 1 || w->a_start > first + 1)
            ok = 0;
        for (i = 0; i < w->a_len && ok; i++) {
            __int128 delta = (__int128)((long long)w->a_ticks[i] -
                                        (long long)first) * clock -
                             (__int128)i * 88200 * divider;
            if (delta < 0)
                delta = -delta;
            if (delta > clock)
                ok = 0;
        }
        tail = (__int128)((long long)tick - (long long)first) * clock -
               (__int128)w->a_len * 88200 * divider;
        if (tail > clock)
            ok = 0;
        cadence = ok;
    }
    /* issue codes, in the Python order */
    {
        char (*codes)[40] = NULL;
        size_t n_codes = 0, cap_codes = 0;
        long nominal = -1;
        int independent;
        for (i = 0; i < w->a_n_issues; i++)
            msm_issue_push(&codes, &n_codes, &cap_codes,
                           w->a_issues[i]);
        if (!w->a_reset)
            msm_issue_push(&codes, &n_codes, &cap_codes,
                           "decoder_start_unknown_or_continuation");
        if (!cadence && w->a_len)
            msm_issue_push(&codes, &n_codes, &cap_codes,
                           "irregular_byte_supply");
        if (!w->a_len)
            msm_issue_push(&codes, &n_codes, &cap_codes,
                           "play_without_data");
        if (!(w->options & 4))
            msm_issue_push(&codes, &n_codes, &cap_codes,
                           "unsupported_adpcm3");
        if (!w->a_clock)
            msm_issue_push(&codes, &n_codes, &cap_codes,
                           "clock_unknown");
        if (w->raw_clock & 0xC0000000u)
            msm_issue_push(&codes, &n_codes, &cap_codes,
                           "unsupported_clock_flags");
        if (w->options & 0xF0)
            msm_issue_push(&codes, &n_codes, &cap_codes,
                           "reserved_options");
        if (w->a_clock) {
            __int128 span = tick > w->a_start
                                ? (__int128)(tick - w->a_start)
                                : 0;
            nominal = (long)(span * w->a_clock /
                             (44100 * (__int128)w->a_divider));
        }
        independent = w->a_len > 0 && n_codes == 0;
        if (w->n_playbacks == w->cap_playbacks)
            w->playbacks = (MsmPlayback *)xgrow(w->playbacks,
                                                &w->cap_playbacks,
                                                sizeof *w->playbacks);
        p = &w->playbacks[w->n_playbacks++];
        memset(p, 0, sizeof *p);
        p->playback_id = (long)w->n_playbacks - 1;
        p->sample_id = sample_id;
        p->start = w->a_start;
        p->end = tick;
        p->first_id = w->a_first;
        p->last_id = w->a_last;
        p->transfer_start = w->a_transfer_start;
        p->transfer_end = (long)w->n_transfers;
        p->stream_start = w->a_stream_start;
        p->stream_end = w->decoder.transfer_count;
        p->clock_hz = w->a_clock;
        p->divider = w->a_divider;
        p->rate_num = rate_num;
        p->rate_den = rate_den;
        p->pan = w->a_pan;
        p->reset_observed = w->a_observed;
        p->decoder_reset_known = w->a_reset;
        p->reset_origin = w->a_origin;
        p->termination = reason;
        p->cadence_compatible = cadence;
        p->independently_playable = independent;
        p->control_ids = w->a_controls;
        p->n_control_ids = w->a_n_controls;
        p->issues = codes;
        p->n_issues = n_codes;
        p->cap_issues = cap_codes;
        (void)nominal;   /* consumed_nibbles stays None downstream */
        w->a_controls = NULL;
        w->a_cap_controls = 0;
    }
    w->has_active = 0;
}

static void msm_chip_write(MsmWalk *w, long event_id, uint64_t tick,
                           int instance, int reg, int value,
                           int derived)
{
    int reset = 0, observed = 0;
    if (!w->original_clock && !w->missing_clock_reported) {
        w->n_issues++;
        w->missing_clock_reported = 1;
    }
    if (instance) {
        w->n_issues++;
        return;
    }
    if (reg == 1) {
        if (w->has_active) {
            if (w->a_len == w->a_cap)
                w->a_bytes = (uint8_t *)xgrow(w->a_bytes, &w->a_cap,
                                              sizeof *w->a_bytes);
            w->a_bytes[w->a_len++] = (uint8_t)value;
            if (w->a_nticks == w->a_cap_ticks)
                w->a_ticks = (uint64_t *)xgrow(w->a_ticks,
                                               &w->a_cap_ticks,
                                               sizeof *w->a_ticks);
            w->a_ticks[w->a_nticks++] = tick;
            w->a_last = event_id;
        } else if (!w->playing) {
            w->stopped_supply = 1;
            (void)derived;
        } else {
            w->n_issues++;
        }
        return;
    }
    if (reg == 0) {
        if ((value & 1) || !(value & 2)) {
            if (w->has_active)
                w->a_last = event_id;
            msm_finish(w, tick, "stop_control");
            w->playing = 0;
        } else if (!w->playing) {
            size_t i;
            reset = 1;
            observed = 0;
            for (i = 0; i < w->n_controls; i++)
                if (w->controls[i].reg == 0 &&
                    !w->controls[i].playing)
                    observed = 1;
            msm_begin(w, tick, event_id, reset, observed,
                      reset && observed
                          ? "observed_stop_then_play"
                          : reset ? "vgm_initialization"
                                  : "unknown_initial_play_state");
            w->playing = 1;
        }
        if ((value & 4) && !(value & 1)) {
            w->n_issues++;
            if (w->has_active)
                msm_issue_push(&w->a_issues, &w->a_n_issues,
                               &w->a_cap_issues,
                               "unsupported_recording");
        }
    } else if (reg == 2 || reg == 0x0B || reg == 0x0C) {
        long old_clock = w->clock;
        int old_divider = w->divider;
        if (w->has_active)
            w->a_last = event_id;
        if (reg == 2) {
            w->pan = value & 3;
            if (w->has_active && !w->a_len)
                w->a_pan = w->pan;
        } else if (reg == 0x0B) {
            w->clock_buffer[3] = (uint8_t)value;
            w->clock = (long)((uint32_t)w->clock_buffer[0] |
                              ((uint32_t)w->clock_buffer[1] << 8) |
                              ((uint32_t)w->clock_buffer[2] << 16) |
                              ((uint32_t)w->clock_buffer[3] << 24));
        } else {
            w->divider = MSM_DIVIDERS[value & 3];
            if (value & ~3)
                w->n_issues++;
        }
        if (w->has_active &&
            (w->clock != old_clock || w->divider != old_divider)) {
            if (w->a_len)
                msm_issue_push(&w->a_issues, &w->a_n_issues,
                               &w->a_cap_issues,
                               "rate_change_during_playback");
            else {
                w->a_clock = w->clock;
                w->a_divider = w->divider;
            }
        }
    } else if (reg >= 8 && reg <= 10) {
        w->clock_buffer[reg - 8] = (uint8_t)value;
    } else if (reg == 0x17) {
        /* observation only */
    } else {
        w->n_issues++;
        if (w->has_active)
            msm_issue_push(&w->a_issues, &w->a_n_issues,
                           &w->a_cap_issues, "unsupported_register");
    }
    if (w->n_controls == w->cap_controls)
        w->controls = (MsmControl *)xgrow(w->controls, &w->cap_controls,
                                          sizeof *w->controls);
    w->controls[w->n_controls].event_id = event_id;
    w->controls[w->n_controls].tick = tick;
    w->controls[w->n_controls].reg = reg;
    w->controls[w->n_controls].pan = w->pan;
    w->controls[w->n_controls].playing = w->playing;
    w->n_controls++;
    if (w->has_active) {
        if (w->a_n_controls == w->a_cap_controls)
            w->a_controls = (long *)xgrow(w->a_controls,
                                          &w->a_cap_controls,
                                          sizeof *w->a_controls);
        w->a_controls[w->a_n_controls++] = event_id;
    }
}

static void msm_feed(void *ctx, const SdReady *row)
{
    MsmWalk *w = (MsmWalk *)ctx;
    msm_chip_write(w, row->source_event_id, row->tick, row->instance,
                   row->reg, row->data, 1);
}

static void msm_analyze(Builder *b, const NativeEvent *events,
                        size_t n_events, MsmWalk *w)
{
    size_t i;
    memset(w, 0, sizeof *w);
    w->raw = b->raw;
    w->raw_len = b->raw_size;
    w->raw_clock = native_field(b, 0x90, 4, 0x161);
    w->options = (int)native_field(b, 0x94, 1, 0x161);
    w->clock = (long)(w->raw_clock & 0x3FFFFFFFu);
    w->original_clock = w->clock;
    w->divider = MSM_DIVIDERS[w->options & 3];
    w->clock_buffer[0] = (uint8_t)(w->clock & 0xFF);
    w->clock_buffer[1] = (uint8_t)((w->clock >> 8) & 0xFF);
    w->clock_buffer[2] = (uint8_t)((w->clock >> 16) & 0xFF);
    w->clock_buffer[3] = (uint8_t)((w->clock >> 24) & 0xFF);
    w->playing = 0;
    w->pan = 0;
    sd_init(&w->decoder);
    if (w->raw_clock & 0xC0000000u)
        w->n_issues++;
    if (w->options & 0xF0)
        w->n_issues++;
    for (i = 0; i < n_events; i++) {
        const NativeEvent *e = &events[i];
        size_t pos = e->address;
        sd_advance(&w->decoder, e->vgmticks, msm_feed, w);
        sd_process(&w->decoder, b->raw, e, (long)i);
        if (e->command == 0xB7) {
            int addr = b->raw[pos + 1], value = b->raw[pos + 2];
            if (w->n_transfers == w->cap_transfers)
                w->transfers = (MsmTransfer *)xgrow(
                    w->transfers, &w->cap_transfers,
                    sizeof *w->transfers);
            w->transfers[w->n_transfers].event_id = (long)i;
            w->transfers[w->n_transfers].instance = addr >> 7;
            w->n_transfers++;
            msm_chip_write(w, (long)i, e->vgmticks, addr >> 7,
                           addr & 0x7F, value, 0);
        }
    }
    sd_advance(&w->decoder, b->end_sample, msm_feed, w);
    w->n_issues += w->decoder.n_issues;
    msm_finish(w, b->end_sample, "source_end");
}

static void msm_walk_free(MsmWalk *w)
{
    size_t i;
    for (i = 0; i < w->n_samples; i++)
        free(w->samples[i].bytes);
    for (i = 0; i < w->n_playbacks; i++) {
        free(w->playbacks[i].control_ids);
        free(w->playbacks[i].issues);
    }
    free(w->samples);
    free(w->playbacks);
    free(w->controls);
    free(w->transfers);
    free(w->a_bytes);
    free(w->a_ticks);
    free(w->a_issues);
    free(w->a_controls);
    sd_free(&w->decoder);
}

/* decode_msm4: known-reset low-nibble-first 10-bit MSM4. */
static const int MSM_STEPS[49] = {
    16, 17, 19, 21, 23, 25, 28, 31, 34, 37, 41, 45, 50, 55, 60, 66,
    73, 80, 88, 97, 107, 118, 130, 143, 157, 173, 190, 209, 230,
    253, 279, 307, 337, 371, 408, 449, 494, 544, 598, 658, 724,
    796, 876, 963, 1060, 1166, 1282, 1411, 1552
};
static const int MSM_INDEX[8] = {-1, -1, -1, -1, 2, 4, 6, 8};

static size_t msm_decode(const uint8_t *encoded, size_t len,
                         int32_t *out)
{
    long signal = -2;
    int index = 0;
    size_t n = 0, i;
    int half;
    for (i = 0; i < len; i++) {
        for (half = 0; half < 2; half++) {
            int nibble = half ? (encoded[i] >> 4) : (encoded[i] & 15);
            int step = MSM_STEPS[index];
            int delta = step / 8;
            if (nibble & 4)
                delta += step;
            if (nibble & 2)
                delta += step / 2;
            if (nibble & 1)
                delta += step / 4;
            signal += (nibble & 8) ? -delta : delta;
            if (signal < -512)
                signal = -512;
            if (signal > 511)
                signal = 511;
            index += MSM_INDEX[nibble & 7];
            if (index < 0)
                index = 0;
            if (index > 48)
                index = 48;
            out[n++] = (int32_t)(signal * 64);
        }
    }
    return n;
}

/* ------------------------------------------------------------------ */
/* add_msm6258_pcm (py/native_msm6258_pcm.py).                     */
/* ------------------------------------------------------------------ */

static const char *MSM_POLICY[] = {
    "irregular_byte_supply", "rate_change_during_playback",
    "delivery_cadence_unresolved", "not_independently_playable",
    "midplay_pan_change",
    "source_gate_exceeds_finite_decoded_samples"
};

static int msm_is_policy(const char *code)
{
    size_t i;
    for (i = 0; i < sizeof MSM_POLICY / sizeof *MSM_POLICY; i++)
        if (strcmp(code, MSM_POLICY[i]) == 0)
            return 1;
    return 0;
}

static void reasons_push(char (**list)[48], size_t *n, size_t *cap,
                         const char *code)
{
    if (*n == *cap)
        *list = (char (*)[48])xgrow(*list, cap, sizeof **list);
    snprintf((*list)[*n], 48, "%s", code);
    (*n)++;
}

void nfm_msm6258_pcm_build(Builder *b, const NativeEvent *events,
                           size_t n_events)
{
    int has = 0;
    size_t i;
    MsmWalk w;
    int device;
    long analysis_issue_count = 0;
    for (i = 0; i < b->n_devices; i++)
        if (strcmp(b->devices[i].chip, "msm6258") == 0)
            has = 1;
    if (!has)
        return;
    msm_analyze(b, events, n_events, &w);
    device = device_get(b, "msm6258", 0);
    /* The builder decisions read the full analysis (the reduced
     * walk above only models what pcm_assets needs). */
    {
        NatMsmFacts f_issues, f_obs;
        size_t fi;
        if (natmsm6258_facts(b->raw, b->raw_size, &f_issues,
                             &f_obs) != 0) {
            JVal *decision = jv_array();
            jv_push(decision, jv_string("msm6258_pcm_source_issue"));
            jv_push(decision, jv_string("analysis_unavailable"));
            builder_decide(b, decision);
            msm_walk_free(&w);
            return;
        }
        for (fi = 0; fi < f_issues.n; fi++) {
            JVal *decision = jv_array();
            jv_push(decision, jv_string("msm6258_pcm_source_issue"));
            jv_push(decision, jv_string(f_issues.v[fi].code));
            jv_push(decision,
                    f_issues.v[fi].has_event
                        ? jv_int(f_issues.v[fi].event_id)
                        : jv_null());
            jv_push(decision,
                    jv_int((long long)f_issues.v[fi].vgmticks));
            builder_decide(b, decision);
        }
        for (fi = 0; fi < f_obs.n; fi++) {
            JVal *decision = jv_array();
            jv_push(decision,
                    jv_string("msm6258_pcm_source_observation"));
            jv_push(decision, jv_string(f_obs.v[fi].code));
            jv_push(decision,
                    f_obs.v[fi].has_event
                        ? jv_int(f_obs.v[fi].event_id)
                        : jv_null());
            jv_push(decision,
                    jv_int((long long)f_obs.v[fi].vgmticks));
            builder_decide(b, decision);
        }
        analysis_issue_count = (long)f_issues.n;
        natmsm6258_facts_free(&f_issues);
        natmsm6258_facts_free(&f_obs);
    }
    for (i = 0; i < w.n_playbacks; i++) {
        const MsmPlayback *p = &w.playbacks[i];
        const MsmSample *sample =
            p->sample_id >= 0 ? &w.samples[p->sample_id] : NULL;
        char (*reasons)[48] = NULL;
        size_t n_reasons = 0, cap_reasons = 0, k;
        int gate_exceeded = 0, hard = 0;
        uint64_t end = p->end;
        /* exhaustion = start + len*88200/rate as a reduced
         * fraction (num/den over int128, reduced by gcd). */
        __int128 ex_num = 0, ex_den = 1;
        long count = 0;
        for (k = 0; k < p->n_issues; k++)
            reasons_push(&reasons, &n_reasons, &cap_reasons,
                         p->issues[k]);
        if (analysis_issue_count > 0)
            reasons_push(&reasons, &n_reasons, &cap_reasons,
                         "source_analysis_issues");
        if (w.options & 8)
            reasons_push(&reasons, &n_reasons, &cap_reasons,
                         "unsupported_12bit_output");
        if (!p->decoder_reset_known)
            reasons_push(&reasons, &n_reasons, &cap_reasons,
                         "decoder_reset_unknown");
        if (!p->cadence_compatible)
            reasons_push(&reasons, &n_reasons, &cap_reasons,
                         "delivery_cadence_unresolved");
        if (!p->independently_playable)
            reasons_push(&reasons, &n_reasons, &cap_reasons,
                         "not_independently_playable");
        if (!sample || !sample->len)
            reasons_push(&reasons, &n_reasons, &cap_reasons,
                         "missing_sample_bytes");
        else if (!sample->codec_adpcm4)
            reasons_push(&reasons, &n_reasons, &cap_reasons,
                         "unsupported_source_codec");
        if (p->rate_num <= 0 || p->rate_den <= 0)
            reasons_push(&reasons, &n_reasons, &cap_reasons,
                         "source_rate_unknown");
        /* pan curve over this playback's control ids */
        {
            int midplay = 0;
            size_t ci;
            for (ci = 0; ci < w.n_controls && !midplay; ci++) {
                const MsmControl *c = &w.controls[ci];
                size_t j;
                if (c->reg != 2)
                    continue;
                for (j = 0; j < p->n_control_ids; j++)
                    if (p->control_ids[j] == c->event_id) {
                        if (c->pan != p->pan)
                            midplay = 1;
                        break;
                    }
            }
            if (midplay)
                reasons_push(&reasons, &n_reasons, &cap_reasons,
                             "midplay_pan_change");
        }
        if (end <= p->start)
            reasons_push(&reasons, &n_reasons, &cap_reasons,
                         "empty_playback_interval");
        if (sample && p->rate_num > 0) {
            /* exhaustion = start + len*88200/rate with
             * rate = rate_num/rate_den (already reduced):
             * (start*rate_num + len*88200*rate_den) / rate_num,
             * reduced by gcd below. */
            __int128 num = (__int128)p->start * p->rate_num +
                           (__int128)sample->len * 88200 *
                               p->rate_den;
            __int128 den = p->rate_num;
            {
                /* reduce num/den by gcd (both positive) */
                __int128 a = num, bb = den;
                while (bb) {
                    __int128 t = a % bb;
                    a = bb;
                    bb = t;
                }
                if (a > 1) {
                    num /= a;
                    den /= a;
                }
            }
            ex_num = num;
            ex_den = den;
            if ((__int128)end * den > num) {
                if ((__int128)end * den - num <= den) {
                    end = (uint64_t)(num / den);
                } else {
                    reasons_push(&reasons, &n_reasons, &cap_reasons,
                                 "source_gate_exceeds_finite_decoded_"
                                 "samples");
                    end = (uint64_t)(num / den);
                    gate_exceeded = 1;
                }
            }
        }
        {
            /* count = ceil((end - start) * rate / 44100), exact
             * for either sign (ceil(a/b) = -floor(-a/b), b > 0) */
            __int128 num = (__int128)((long long)end -
                                      (long long)p->start) *
                           p->rate_num;
            __int128 den = (__int128)44100 * p->rate_den;
            if (den > 0)
                count = num >= 0 ? (long)((num + den - 1) / den)
                                 : (long)(-((-num) / den));
        }
        if (end <= p->start)
            reasons_push(&reasons, &n_reasons, &cap_reasons,
                         "finite_playback_below_source_tick");
        /* unique reasons, first-seen order */
        {
            char (*uniq)[48] = NULL;
            size_t n_uniq = 0, cap_uniq = 0;
            for (k = 0; k < n_reasons; k++) {
                size_t j;
                int seen = 0;
                for (j = 0; j < n_uniq; j++)
                    if (strcmp(uniq[j], reasons[k]) == 0)
                        seen = 1;
                if (!seen)
                    reasons_push(&uniq, &n_uniq, &cap_uniq,
                                 reasons[k]);
            }
            free(reasons);
            reasons = uniq;
            n_reasons = n_uniq;
            cap_reasons = cap_uniq;
        }
        for (k = 0; k < n_reasons; k++)
            if (!msm_is_policy(reasons[k]))
                hard = 1;
        if (hard) {
            JVal *decision = jv_array();
            JVal *tuple = jv_array();
            jv_push(decision,
                    jv_string("msm6258_pcm_unresolved_playback"));
            jv_push(decision, jv_string(b->devices[device].device_id));
            jv_push(decision, jv_int(p->playback_id));
            for (k = 0; k < n_reasons; k++)
                jv_push(tuple, jv_string(reasons[k]));
            jv_push(decision, tuple);
            builder_decide(b, decision);
            free(reasons);
            continue;
        }
        {
            int any_policy = 0;
            for (k = 0; k < n_reasons; k++)
                if (msm_is_policy(reasons[k]))
                    any_policy = 1;
            if (any_policy) {
                JVal *decision = jv_array();
                JVal *tuple = jv_array();
                jv_push(decision,
                        jv_string("msm6258_pcm_stream_policy"));
                jv_push(decision,
                        jv_string(b->devices[device].device_id));
                jv_push(decision, jv_int(p->playback_id));
                for (k = 0; k < n_reasons; k++)
                    if (msm_is_policy(reasons[k]))
                        jv_push(tuple, jv_string(reasons[k]));
                jv_push(decision, tuple);
                builder_decide(b, decision);
            }
        }
        if (end != p->end && !gate_exceeded) {
            JVal *decision = jv_array();
            jv_push(decision,
                    jv_string("msm6258_pcm_source_observation"));
            jv_push(decision,
                    jv_string("finite_exhaustion_endpoint_rounding"));
            jv_push(decision, jv_int(p->playback_id));
            jv_push(decision, jv_int((long long)p->end));
            jv_push(decision, jv_int((long long)end));
            jv_push(decision, jv_int((long long)ex_num));
            jv_push(decision, jv_int((long long)ex_den));
            builder_decide(b, decision);
        }
        /* build the asset */
        {
            PcmAsset *a;
            int32_t *decoded;
            size_t n_decoded, take, j;
            long *ids = NULL;
            size_t n_ids = 0, cap_ids = 0;
            NStrBuf pb;
            if (b->n_assets == b->cap_assets)
                b->assets = (PcmAsset *)xgrow(b->assets,
                                              &b->cap_assets,
                                              sizeof *b->assets);
            a = &b->assets[b->n_assets++];
            memset(a, 0, sizeof *a);
            {
                char id[160];
                snprintf(id, sizeof id, "%s:playback:%ld",
                         b->devices[device].device_id,
                         p->playback_id);
                a->asset_id = nxstrdup(id);
            }
            a->device = device;
            a->start = p->start;
            a->end = end;
            a->rate_hz = (double)p->rate_num / (double)p->rate_den;
            a->rate_is_int = 0;
            decoded = (int32_t *)malloc(
                (sample->len ? sample->len * 2 : 1) *
                sizeof(int32_t));
            n_decoded = msm_decode(sample->bytes, sample->len,
                                   decoded);
            take = count < 0 ? 0
                             : ((size_t)count < n_decoded
                                    ? (size_t)count
                                    : n_decoded);
            a->samples = (int32_t *)malloc(
                (take ? take : 1) * sizeof(int32_t));
            memcpy(a->samples, decoded, take * sizeof(int32_t));
            a->n_samples = a->cap_samples = take;
            /* identities: first, controls, last, transfers,
             * supplies (instance-filtered), deduplicated */
            {
                size_t t;
                if (n_ids == cap_ids)
                    ids = (long *)xgrow(ids, &cap_ids, sizeof *ids);
                ids[n_ids++] = p->first_id;
                for (t = 0; t < p->n_control_ids; t++) {
                    if (n_ids == cap_ids)
                        ids = (long *)xgrow(ids, &cap_ids,
                                            sizeof *ids);
                    ids[n_ids++] = p->control_ids[t];
                }
                if (n_ids == cap_ids)
                    ids = (long *)xgrow(ids, &cap_ids, sizeof *ids);
                ids[n_ids++] = p->last_id;
                for (t = (size_t)p->transfer_start;
                     t < (size_t)p->transfer_end; t++)
                    if (w.transfers[t].instance == 0) {
                        if (n_ids == cap_ids)
                            ids = (long *)xgrow(ids, &cap_ids,
                                                sizeof *ids);
                        ids[n_ids++] = w.transfers[t].event_id;
                    }
                for (t = (size_t)p->stream_start;
                     t < (size_t)p->stream_end; t++)
                    if (w.decoder.supplies[t].chip_instance == 0) {
                        if (n_ids == cap_ids)
                            ids = (long *)xgrow(ids, &cap_ids,
                                                sizeof *ids);
                        ids[n_ids++] =
                            w.decoder.supplies[t].source_event_id;
                    }
            }
            for (j = 0; j < n_ids; j++) {
                size_t m;
                int seen = 0;
                for (m = 0; m < a->n_ids; m++)
                    if (a->source_ids[m] == ids[j])
                        seen = 1;
                if (!seen) {
                    if (a->n_ids == a->cap_ids)
                        a->source_ids = (long *)xgrow(
                            a->source_ids, &a->cap_ids,
                            sizeof *a->source_ids);
                    a->source_ids[a->n_ids++] = ids[j];
                }
            }
            free(ids);
            nsb_init(&pb);
            nsb_adds(&pb, "[[\"source_encoding\", ");
            nsb_adds(&pb, sample->codec_adpcm4
                              ? "\"msm6258-adpcm4-low-first\""
                              : "\"msm6258-adpcm3\"");
            nsb_adds(&pb, "], [\"source_sample_id\", ");
            nsb_addi(&pb, p->sample_id);
            nsb_adds(&pb, "], [\"source_sample_sha256\", \"");
            nsb_adds(&pb, sample->sha256);
            nsb_adds(&pb, "\"], [\"source_playback_id\", ");
            nsb_addi(&pb, p->playback_id);
            nsb_adds(&pb, "], [\"source_rate_num\", ");
            nsb_addi(&pb, p->rate_num);
            nsb_adds(&pb, "], [\"source_rate_den\", ");
            nsb_addi(&pb, p->rate_den);
            nsb_adds(&pb, "], [\"source_gate_end_vgmticks\", ");
            nsb_addi(&pb, (long long)p->end);
            nsb_adds(&pb, "], [\"decoded_exhaustion_num\", ");
            nsb_addi(&pb, (long long)ex_num);
            nsb_adds(&pb, "], [\"decoded_exhaustion_den\", ");
            nsb_addi(&pb, (long long)ex_den);
            nsb_adds(&pb, "], [\"source_clock_hz\", ");
            nsb_addi(&pb, p->clock_hz);
            nsb_adds(&pb, "], [\"source_divider\", ");
            nsb_addi(&pb, p->divider);
            nsb_adds(&pb, "], [\"pan\", ");
            nsb_addi(&pb, p->pan);
            nsb_adds(&pb, "], [\"pan_interpretation\", "
                          "\"low2_disable_bits_0_both_1_left_2_"
                          "right_3_mute\"], [\"source_pan_curve\", [");
            {
                size_t ci;
                int first = 1;
                for (ci = 0; ci < w.n_controls; ci++) {
                    const MsmControl *c = &w.controls[ci];
                    size_t j2;
                    int member = 0;
                    if (c->reg != 2)
                        continue;
                    for (j2 = 0; j2 < p->n_control_ids; j2++)
                        if (p->control_ids[j2] == c->event_id)
                            member = 1;
                    if (!member)
                        continue;
                    if (!first)
                        nsb_adds(&pb, ", ");
                    first = 0;
                    nsb_addc(&pb, '[');
                    nsb_addi(&pb, (long long)c->tick);
                    nsb_adds(&pb, ", ");
                    nsb_addi(&pb, c->pan);
                    nsb_adds(&pb, ", ");
                    nsb_addi(&pb, c->event_id);
                    nsb_addc(&pb, ']');
                }
            }
            nsb_adds(&pb, "]], [\"source_options\", ");
            nsb_addi(&pb, w.options);
            nsb_adds(&pb, "], [\"decoder_reset_known\", ");
            nsb_adds(&pb, p->decoder_reset_known ? "true" : "false");
            nsb_adds(&pb, "], [\"reset_observed\", ");
            nsb_adds(&pb, p->reset_observed ? "true" : "false");
            nsb_adds(&pb, "], [\"reset_origin\", \"");
            nsb_adds(&pb, p->reset_origin);
            nsb_adds(&pb, "\"], [\"codec_basis\", "
                          "\"x68k_msm4_10bit_signal_minus2_index0_"
                          "scale64\"], [\"reconstruction\", "
                          "\"nominal_continuous_delivery_not_fifo_"
                          "emulation\"], [\"duration_basis\", "
                          "\"ceil_gate_rate_clipped_finite_content_"
                          "no_held_tail\"], "
                          "[\"decoded_sample_count\", ");
            nsb_addi(&pb, (long long)n_decoded);
            nsb_adds(&pb, "], [\"clipped_samples\", ");
            nsb_addi(&pb, (long long)n_decoded - (long long)count);
            nsb_adds(&pb, "], [\"consumed_nibbles\", null], "
                          "[\"termination\", \"");
            nsb_adds(&pb, p->termination);
            nsb_adds(&pb, "\"], [\"policy_reasons\", [");
            {
                size_t r2;
                int first = 1;
                for (r2 = 0; r2 < n_reasons; r2++) {
                    if (!msm_is_policy(reasons[r2]))
                        continue;
                    if (!first)
                        nsb_adds(&pb, ", ");
                    first = 0;
                    nsb_addc(&pb, '"');
                    nsb_adds(&pb, reasons[r2]);
                    nsb_addc(&pb, '"');
                }
            }
            nsb_adds(&pb, "]]]");
            a->params_json = pb.buf;
            free(decoded);
            (void)gate_exceeded;
        }
        free(reasons);
    }
    msm_walk_free(&w);
}

/* ------------------------------------------------------------------ */
/* SegaPCM trace + add_segapcm_pcm (py/native_imports/segapcm.py */
/* and py/native_segapcm_pcm.py). Positions are Fractions with    */
/* denominator dividing 256, kept as numerators over 256; the     */
/* separate fraction field follows the Python state exactly.      */
/* ------------------------------------------------------------------ */

#define SEGA_STEP (44100 * 128)

typedef struct {
    int is_block;
    long event_id;
    uint64_t tick;
    int instance;
    /* write */
    int ram_offset, value, channel, role;
    /* block */
    int malformed;
    uint32_t declared_size, start_address;
    const uint8_t *payload;
    size_t payload_len;
} SegaEvent;

typedef struct {
    uint8_t *image;
    uint8_t *written;
    size_t size;
    uint32_t mask;
} SegaRom;

static int sega_rom_apply(SegaRom *rom, const SegaEvent *e)
{
    size_t size, start;
    if (e->malformed)
        return 0;
    size = e->declared_size;
    start = e->start_address;
    if (size <= 0 || start + e->payload_len > size)
        return 0;
    if (size != rom->size) {
        size_t i;
        rom->image = (uint8_t *)realloc(rom->image, size);
        rom->written = (uint8_t *)realloc(rom->written, size);
        for (i = 0; i < size; i++) {
            rom->image[i] = 0x80;
            rom->written[i] = 0;
        }
        rom->size = size;
        {
            size_t v = size - 1;
            int bits = 0;
            while (v) {
                bits++;
                v >>= 1;
            }
            rom->mask = bits >= 32 ? 0xFFFFFFFFu
                                   : ((1u << bits) - 1);
        }
    }
    memcpy(rom->image + start, e->payload, e->payload_len);
    memset(rom->written + start, 1, e->payload_len);
    return 1;
}

typedef struct {
    int active;
    long pos_num;          /* position * 256 */
    long fraction_num;     /* fraction * 256 (separate field) */
    int has_gate;
    uint64_t gate_tick;
    long gate_id;
    int has_asset;
    int32_t *samples;
    size_t n_samples, cap_samples;
    long asset_delta;
    uint64_t asset_start;
    long *ids;
    size_t n_ids, cap_ids;
    long vol_left, vol_right;
    long number;
    int zero_delta_hold;
    int addr_low_seen, addr_high_seen;
} SegaChannel;

typedef struct {
    Builder *b;
    int device;
    uint32_t clock;
    int shift;
    uint32_t mask_declared;
    SegaRom rom;
    uint8_t ram[0x800];
    SegaChannel channels[16];
    long frame_now;
    long holes;
} SegaBuild;

static long sega_frame_of(const SegaBuild *s, uint64_t tick)
{
    __int128 num = (__int128)tick * s->clock;
    return (long)((num + SEGA_STEP - 1) / SEGA_STEP);
}

static long sega_frame_time(const SegaBuild *s, long frame)
{
    __int128 num = (__int128)frame * SEGA_STEP;
    return (long)((2 * num + s->clock) / (2 * (__int128)s->clock));
}

static void sega_flush(SegaBuild *s, int channel, uint64_t at)
{
    SegaChannel *st = &s->channels[channel];
    if (st->has_asset && st->n_samples) {
        PcmAsset *a;
        Builder *b = s->b;
        NStrBuf pb;
        size_t j;
        if (b->n_assets == b->cap_assets)
            b->assets = (PcmAsset *)xgrow(b->assets, &b->cap_assets,
                                          sizeof *b->assets);
        a = &b->assets[b->n_assets++];
        memset(a, 0, sizeof *a);
        {
            char id[160];
            snprintf(id, sizeof id, "%s:ch%d:%ld",
                     b->devices[s->device].device_id, channel,
                     st->number);
            a->asset_id = nxstrdup(id);
        }
        a->device = s->device;
        a->start = st->asset_start;
        a->end = at > st->asset_start ? at : st->asset_start + 1;
        a->rate_hz = (double)((__int128)s->clock * st->asset_delta) /
                     32768.0;
        a->rate_is_int = 0;
        a->samples = st->samples;
        a->n_samples = a->cap_samples = st->n_samples;
        st->samples = NULL;
        st->n_samples = st->cap_samples = 0;
        for (j = 0; j < st->n_ids; j++) {
            size_t m;
            int seen = 0;
            for (m = 0; m < a->n_ids; m++)
                if (a->source_ids[m] == st->ids[j])
                    seen = 1;
            if (!seen) {
                if (a->n_ids == a->cap_ids)
                    a->source_ids = (long *)xgrow(a->source_ids,
                                                  &a->cap_ids,
                                                  sizeof *a->source_ids);
                a->source_ids[a->n_ids++] = st->ids[j];
            }
        }
        nsb_init(&pb);
        nsb_adds(&pb, "[[\"source_encoding\", \"unsigned8\"], "
                      "[\"channel\", ");
        nsb_addi(&pb, channel);
        nsb_adds(&pb, "], [\"volume_left\", ");
        nsb_addi(&pb, st->vol_left);
        nsb_adds(&pb, "], [\"volume_right\", ");
        nsb_addi(&pb, st->vol_right);
        nsb_adds(&pb, "], [\"reconstruction\", "
                      "\"frame_model_byte_rate\"], "
                      "[\"stereo_fold_down\", "
                      "\"mean_left_right_amplitude\"]]");
        a->params_json = pb.buf;
        st->number++;
    }
    st->has_asset = 0;
    st->n_samples = 0;
    st->n_ids = 0;
}

static void sega_advance(SegaBuild *s, int channel, long target_frame)
{
    SegaChannel *st = &s->channels[channel];
    long frames = target_frame - s->frame_now;
    int base = channel * 8;
    int delta;
    long vol, end_page, control, loop_position, bank;
    long remaining;
    if (!st->active || frames <= 0)
        return;
    delta = s->ram[base + 7];
    if (delta == 0) {
        st->zero_delta_hold = 1;
        return;
    }
    if (st->has_asset && st->asset_delta != delta)
        sega_flush(s, channel,
                   (uint64_t)sega_frame_time(s, s->frame_now));
    if (!st->has_asset) {
        st->has_asset = 1;
        st->n_samples = 0;
        st->n_ids = 0;
        if (st->has_gate) {
            if (st->n_ids == st->cap_ids)
                st->ids = (long *)xgrow(st->ids, &st->cap_ids,
                                        sizeof *st->ids);
            st->ids[st->n_ids++] = st->gate_id;
            st->has_gate = 0;
        }
        st->asset_delta = delta;
        st->asset_start = (uint64_t)sega_frame_time(s, s->frame_now);
        st->vol_left = s->ram[base + 2] & 0x7F;
        st->vol_right = s->ram[base + 3] & 0x7F;
    }
    vol = (s->ram[base + 2] & 0x7F) + (s->ram[base + 3] & 0x7F);
    end_page = (s->ram[base + 6] + 1) & 0xFF;
    control = s->ram[base + 0x86];
    loop_position = (s->ram[base + 5] << 8) | s->ram[base + 4];
    if (s->rom.size) {
        long bank_mask = (long)((s->mask_declared
                                     ? s->mask_declared
                                     : 0x70) &
                                (s->rom.mask >> s->shift));
        bank = (control & bank_mask) << s->shift;
    } else {
        bank = 0;
    }
    remaining = frames;
    {
        long pos = st->pos_num;   /* committed only on normal exit */
        while (remaining > 0) {
        long byte_index = pos / 256;
        long page = (byte_index >> 8) & 0xFF;
        int value, covered;
        long num, take;
        if (page == end_page) {
            if (!(control & 2) && loop_position != byte_index) {
                pos = loop_position * 256;
                continue;
            }
            {
                long stop_frame = s->frame_now + (frames - remaining);
                st->active = 0;
                st->has_gate = 0;
                st->fraction_num = 0;
                sega_flush(s, channel,
                           (uint64_t)sega_frame_time(s, stop_frame));
                return;
            }
        }
        if (!s->rom.size) {
            value = 0x80;
            covered = 0;
        } else {
            uint32_t addr = (uint32_t)(byte_index + bank) & s->rom.mask;
            value = s->rom.image[addr];
            covered = s->rom.written[addr];
        }
        if (!covered)
            s->holes++;
        {
            long sv = (long)(value - 128) * vol;
            long sample = sv >= 0 ? sv / 2 : -((-sv + 1) / 2);
            if (st->n_samples == st->cap_samples)
                st->samples = (int32_t *)xgrow(st->samples,
                                               &st->cap_samples,
                                               sizeof *st->samples);
            st->samples[st->n_samples++] = (int32_t)sample;
        }
        num = (byte_index + 1) * 256 - pos;
        take = (num + delta - 1) / delta;
        if (take > remaining)
            take = remaining;
        pos += delta * take;
        remaining -= take;
        }
        st->pos_num = pos;
    }
    st->fraction_num = st->pos_num % 256;
}

static void sega_advance_all(SegaBuild *s, long target_frame)
{
    int ch;
    if (target_frame <= s->frame_now)
        return;
    for (ch = 0; ch < 16; ch++)
        sega_advance(s, ch, target_frame);
    s->frame_now = target_frame;
}

void nfm_segapcm_pcm_build(Builder *b, const NativeEvent *events,
                           size_t n_events)
{
    int has = 0;
    size_t i;
    uint32_t clock_raw, interface_raw;
    SegaEvent *evs = NULL;
    size_t n_evs = 0, cap_evs = 0;
    SegaBuild s;
    int second_instance = 0;
    for (i = 0; i < b->n_devices; i++)
        if (strcmp(b->devices[i].chip, "segapcm") == 0)
            has = 1;
    if (!has)
        return;
    clock_raw = native_field(b, 0x38, 4, 0x151);
    interface_raw = native_field(b, 0x3C, 4, 0x151);
    if (!(clock_raw & 0x3FFFFFFFu))
        return;
    if (clock_raw & 0x80000000u)
        return;
    if ((interface_raw & 0xFF) >= 32)
        return;
    /* collect the trace (writes and ROM blocks, in event order) */
    for (i = 0; i < n_events; i++) {
        const NativeEvent *e = &events[i];
        size_t pos = e->address;
        SegaEvent *se;
        if (e->command == 0xC0) {
            int offset_raw = b->raw[pos + 1] |
                             (b->raw[pos + 2] << 8);
            int ram_offset = (offset_raw & 0x7FFF) & 0x7FF;
            int reg = (ram_offset & 7) | (ram_offset & 0x80);
            static const int regs[9] = {2, 3, 4, 5, 6, 7,
                                        0x84, 0x85, 0x86};
            int role = -1, k;
            if (n_evs == cap_evs)
                evs = (SegaEvent *)xgrow(evs, &cap_evs, sizeof *evs);
            se = &evs[n_evs++];
            memset(se, 0, sizeof *se);
            se->event_id = (long)i;
            se->tick = e->vgmticks;
            se->instance = (offset_raw >> 15) & 1;
            se->ram_offset = ram_offset;
            se->value = b->raw[pos + 3];
            se->channel = ram_offset < 0x100
                              ? (int)((ram_offset & 0x7F) / 8)
                              : -1;
            if (se->channel >= 0)
                for (k = 0; k < 9; k++)
                    if (regs[k] == reg)
                        role = k;
            se->role = role;
        } else if (e->command == 0x67 && b->raw[pos + 2] == 0x80) {
            uint32_t length_raw = raw_u32(b->raw, pos + 3);
            size_t body_len = length_raw & 0x7FFFFFFFu;
            if (n_evs == cap_evs)
                evs = (SegaEvent *)xgrow(evs, &cap_evs, sizeof *evs);
            se = &evs[n_evs++];
            memset(se, 0, sizeof *se);
            se->is_block = 1;
            se->event_id = (long)i;
            se->tick = e->vgmticks;
            se->instance = (length_raw >> 31) & 1;
            se->malformed = body_len < 8;
            if (!se->malformed) {
                se->declared_size = raw_u32(b->raw, pos + 7);
                se->start_address = raw_u32(b->raw, pos + 11);
                se->payload = b->raw + pos + 15;
                se->payload_len = body_len - 8;
            } else {
                se->payload = b->raw + pos + 7;
                se->payload_len = body_len;
            }
        }
    }
    memset(&s, 0, sizeof s);
    s.b = b;
    s.device = device_get(b, "segapcm", 0);
    s.clock = clock_raw & 0x3FFFFFFFu;
    s.shift = (int)(interface_raw & 0xFF);
    s.mask_declared = (interface_raw >> 16) & 0xFF;
    memset(s.ram, 0xFF, sizeof s.ram);
    for (i = 0; i < n_evs; i++) {
        SegaEvent *se = &evs[i];
        SegaChannel *st;
        int base;
        if (se->instance != 0) {
            second_instance = 1;
            continue;
        }
        sega_advance_all(&s, sega_frame_of(&s, se->tick));
        if (se->is_block) {
            int ch;
            if (!sega_rom_apply(&s.rom, se)) {
                for (ch = 0; ch < 16; ch++) {
                    sega_flush(&s, ch, se->tick);
                    s.channels[ch].active = 0;
                    s.channels[ch].has_gate = 0;
                }
            }
            continue;
        }
        {
            int old = s.ram[se->ram_offset];
            s.ram[se->ram_offset] = (uint8_t)se->value;
            if (se->channel < 0)
                continue;
            st = &s.channels[se->channel];
            base = se->channel * 8;
            if (se->role == 6 || se->role == 7) {
                long integer = (s.ram[base + 0x85] << 8) |
                               s.ram[base + 0x84];
                st->pos_num = integer * 256 + st->fraction_num;
                if (se->role == 6)
                    st->addr_low_seen = 1;
                else
                    st->addr_high_seen = 1;
                if (st->addr_low_seen && st->addr_high_seen) {
                    st->addr_low_seen = st->addr_high_seen = 0;
                    if (!(s.ram[base + 0x86] & 1)) {
                        if (!st->active) {
                            st->active = 1;
                            st->zero_delta_hold = 0;
                            st->has_gate = 1;
                            st->gate_tick = se->tick;
                            st->gate_id = se->event_id;
                            st->pos_num = integer * 256;
                            st->fraction_num = 0;
                        } else if (st->has_asset && st->n_samples) {
                            sega_flush(&s, se->channel, se->tick);
                            st->has_gate = 1;
                            st->gate_tick = se->tick;
                            st->gate_id = se->event_id;
                            st->pos_num = integer * 256;
                            st->fraction_num = 0;
                        }
                    }
                }
            } else if (se->role == 8) {
                st->addr_low_seen = st->addr_high_seen = 0;
                if (se->value & 1) {
                    if (st->active) {
                        st->active = 0;
                        st->has_gate = 0;
                        sega_flush(&s, se->channel, se->tick);
                    }
                } else if (old & 1) {
                    long integer = (s.ram[base + 0x85] << 8) |
                                   s.ram[base + 0x84];
                    st->pos_num = integer * 256 + st->fraction_num;
                    st->active = 1;
                    st->zero_delta_hold = 0;
                    st->has_gate = 1;
                    st->gate_tick = se->tick;
                    st->gate_id = se->event_id;
                }
            }
            if (st->active && st->has_asset) {
                if (st->n_ids == st->cap_ids)
                    st->ids = (long *)xgrow(st->ids, &st->cap_ids,
                                            sizeof *st->ids);
                st->ids[st->n_ids++] = se->event_id;
            }
        }
    }
    sega_advance_all(&s, sega_frame_of(&s, b->end_sample));
    {
        int ch;
        for (ch = 0; ch < 16; ch++)
            sega_flush(&s, ch, b->end_sample);
    }
    (void)second_instance;
    free(evs);
    free(s.rom.image);
    free(s.rom.written);
    {
        int ch;
        for (ch = 0; ch < 16; ch++) {
            free(s.channels[ch].samples);
            free(s.channels[ch].ids);
        }
    }
}
