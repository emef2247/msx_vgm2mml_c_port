/*
 * natmsm6258.c - Port of py/native_imports/msm6258.py's analyze()
 * and dump(), with the DAC stream decoder of
 * py/native_imports/pcm_stream.py.  Byte supply is observed;
 * decoder consumption is deliberately unknown, exactly as in the
 * Python module.  The walk runs over command_times(raw,
 * loop_count=1) (py/native_imports/vgm_timing.py), reproduced
 * below because the analysis iterates that single-pass event list
 * rather than the replayed bundle events.
 */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "csvw.h"
#include "jsonw.h"
#include "natmsm6258.h"
#include "pyfmt.h"
#include "sha256.h"
#include "util.h"

#define SD_ONE ((uint64_t)1 << 32)
#define STREAM_SCHEDULING_MODEL "libvgm-44100hz-32.32-post-command"
#define STREAM_REFERENCE_REVISION "70e1d1fad8c03df2ce4bfb13f8599c56920dcdc8"

static const int MSM_DIVIDERS[4] = {1024, 768, 512, 512};

static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8)
        | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint32_t rd16(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8);
}

/* Python f'{value:#x}' for a non-negative int. */
static void py_hex(char *out, size_t out_size, unsigned long long value)
{
    snprintf(out, out_size, "0x%llx", value);
}

static char *err_fmt(const char *fmt, ...)
{
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    return xstrdup(buf);
}

/* ------------------------------------------------------------------ */
/* command_times(raw, loop_count=1)                                    */
/* ------------------------------------------------------------------ */

typedef struct {
    uint32_t address;
    int command;
    uint64_t vgmticks;
    uint32_t wait;
} TmEvent;

typedef struct {
    TmEvent *v;
    size_t n, cap;
} TmVec;

static void tm_push(TmVec *tv, TmEvent e)
{
    if (tv->n == tv->cap) {
        tv->cap = tv->cap ? tv->cap * 2 : 256;
        tv->v = (TmEvent *)xrealloc(tv->v, tv->cap * sizeof *tv->v);
    }
    tv->v[tv->n++] = e;
}

/* 0 on success (events in *out), -1 with *err set to the Python
 * ValueError detail. */
static int tm_build(const uint8_t *raw, size_t size, TmVec *out,
                    char **err)
{
    uint32_t version, offset, eof;
    size_t pos, end;
    uint32_t w62 = 735, w63 = 882;
    uint64_t samples = 0;

    memset(out, 0, sizeof *out);
    if (size < 0x40 || memcmp(raw, "Vgm ", 4) != 0) {
        *err = xstrdup("Invalid or truncated VGM header");
        return -1;
    }
    version = rd32(raw + 8);
    offset = version >= 0x150 ? rd32(raw + 0x34) : 0;
    pos = offset ? 0x34 + (size_t)offset : 0x40;
    eof = rd32(raw + 4);
    end = eof ? (size < (size_t)eof + 4 ? size : (size_t)eof + 4) : size;
    if (!(pos >= 0x40 && pos < end)) {
        *err = xstrdup("VGM data offset is outside the file");
        return -1;
    }
    while (pos < end) {
        int cmd = raw[pos];
        size_t csize = 1;
        uint32_t wait = 0;
        TmEvent e;
        if (cmd == 0x61) {
            csize = 3;
            if (pos + csize <= end)
                wait = rd16(raw + pos + 1);
        } else if (cmd == 0x62) {
            wait = w62;
        } else if (cmd == 0x63) {
            wait = w63;
        } else if (cmd >= 0x70 && cmd <= 0x7f) {
            wait = (uint32_t)(cmd & 15) + 1;
        } else if (cmd >= 0x80 && cmd <= 0x8f) {
            wait = (uint32_t)(cmd & 15);
        } else if (cmd == 0x64) {
            csize = 4;
            if (pos + csize <= end) {
                int target = raw[pos + 1];
                char hx[24];
                if (target != 0x62 && target != 0x63) {
                    py_hex(hx, sizeof hx, pos);
                    *err = err_fmt("Invalid wait override at %s", hx);
                    goto fail;
                }
                if (target == 0x62)
                    w62 = rd16(raw + pos + 2);
                else
                    w63 = rd16(raw + pos + 2);
            }
        } else if (cmd == 0x67) {
            csize = 7;
            if (pos + csize > end || raw[pos + 1] != 0x66) {
                char hx[24];
                py_hex(hx, sizeof hx, pos);
                *err = err_fmt("Invalid data block at %s", hx);
                goto fail;
            }
            csize += rd32(raw + pos + 3) & 0x7fffffffu;
        } else if (cmd == 0x68) {
            csize = 12;
        } else if (cmd == 0x4f || cmd == 0x50
                   || (cmd >= 0x30 && cmd <= 0x3f)) {
            csize = 2;
        } else if ((cmd >= 0x51 && cmd <= 0x5f)
                   || (cmd >= 0xa0 && cmd <= 0xbf)) {
            csize = 3;
        } else if (cmd >= 0xc0 && cmd <= 0xdf) {
            csize = 4;
        } else if (cmd == 0xe0 || cmd == 0xe1) {
            csize = 5;
        } else if (cmd >= 0x90 && cmd <= 0x95) {
            static const size_t sizes[6] = {5, 5, 6, 11, 2, 5};
            csize = sizes[cmd - 0x90];
        } else if (cmd != 0x66) {
            char hx1[24], hx2[24];
            py_hex(hx1, sizeof hx1, (unsigned)cmd);
            py_hex(hx2, sizeof hx2, pos);
            *err = err_fmt("Unsupported VGM command %s at %s", hx1, hx2);
            goto fail;
        }
        if (pos + csize > end) {
            char hx[24];
            py_hex(hx, sizeof hx, pos);
            *err = err_fmt("Truncated VGM command at %s", hx);
            goto fail;
        }
        e.address = (uint32_t)pos;
        e.command = cmd;
        e.vgmticks = samples;
        e.wait = wait;
        tm_push(out, e);
        if (cmd == 0x66)
            return 0;
        samples += wait;
        pos += csize;
    }
    *err = xstrdup("VGM stream has no end command");
fail:
    free(out->v);
    out->v = NULL;
    out->n = out->cap = 0;
    return -1;
}

/* ------------------------------------------------------------------ */
/* Shared issue record (PcmIssue in both Python modules).              */
/* ------------------------------------------------------------------ */

typedef struct {
    char *code;
    int has_event;          /* source_event_id is not None */
    long event_id;
    uint64_t vgmticks;
    char *detail;
} PcmIssue;

typedef struct {
    PcmIssue *v;
    size_t n, cap;
} IssueVec;

static void issue_push(IssueVec *iv, const char *code, int has_event,
                       long event_id, uint64_t tick, char *detail_owned)
{
    PcmIssue *it;
    if (iv->n == iv->cap) {
        iv->cap = iv->cap ? iv->cap * 2 : 32;
        iv->v = (PcmIssue *)xrealloc(iv->v, iv->cap * sizeof *iv->v);
    }
    it = &iv->v[iv->n++];
    it->code = xstrdup(code);
    it->has_event = has_event;
    it->event_id = event_id;
    it->vgmticks = tick;
    it->detail = detail_owned;
}

static void issue_push_fmt(IssueVec *iv, const char *code, int has_event,
                           long event_id, uint64_t tick,
                           const char *fmt, ...)
{
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    issue_push(iv, code, has_event, event_id, tick, xstrdup(buf));
}

static void issue_free(IssueVec *iv)
{
    size_t i;
    for (i = 0; i < iv->n; i++) {
        free(iv->v[i].code);
        free(iv->v[i].detail);
    }
    free(iv->v);
    iv->v = NULL;
    iv->n = iv->cap = 0;
}

/* ------------------------------------------------------------------ */
/* StreamDecoder (py/native_imports/pcm_stream.py).                    */
/*                                                                     */
/* A stream's dict fields use has_* flags for Python None.  Streams    */
/* are kept in first-setup (dict insertion) order; advance() sorts     */
/* its supplies by (tick, insertion order) and numbers them with      */
/* the decoder's transfer counter.                                     */
/* ------------------------------------------------------------------ */

typedef struct {
    long transfer_id;
    long source_event_id;   /* the start command's event id */
    uint32_t address;       /* the start command's address */
    uint64_t vgmticks;
    int stream_id;
    int instance, reg, data;
    int bank_id;
    long block_id;
    int64_t bank_offset;
    int64_t byte_index;
} SdSupply;

typedef struct {
    SdSupply *v;
    size_t n, cap;
} SdSupplyVec;

typedef struct {
    long source_event_id;
    uint32_t address;
    uint64_t vgmticks;
    int command;
    int stream_id;
    int has_instance, instance;
    int has_reg, reg;
    int has_bank, bank;
    int has_step;
    int64_t step;
    int has_base, base;
    int has_freq;
    int64_t frequency;
    int running;
    int has_offset;
    int64_t offset;
    int has_count;
    int64_t count;
} SdControl;

typedef struct {
    SdControl *v;
    size_t n, cap;
} SdControlVec;

typedef struct {
    int used;
    int sid;
    /* dict fields; has_* == 0 means None */
    int has_bank, bank;
    int has_step;
    int64_t step;
    int has_base, base;
    int has_freq;
    int64_t frequency;
    int has_offset;
    int64_t offset;
    int has_count;
    int64_t count;
    uint64_t phase;
    int64_t index;
    int has_start_base, start_base;
    int instance, reg, valid, running;
    long start_event;
    uint32_t start_address;
} SdStream;

typedef struct {
    int has_block;          /* 0: the None of a compressed block */
    int64_t start, length;
} SdBlock;

typedef struct {
    const uint8_t *raw;
    size_t raw_size;
    uint8_t *bank;
    size_t bank_len, bank_cap;
    SdBlock *blocks;
    size_t n_blocks, cap_blocks;
    int compressed;
    SdStream streams[256];
    int stream_order[256];  /* sids in insertion order */
    int n_streams;
    SdControlVec controls;
    IssueVec issues;
    uint64_t cursor;
    long transfer_count;
} StreamDecoder;

static void sd_init(StreamDecoder *d, const uint8_t *raw, size_t size)
{
    memset(d, 0, sizeof *d);
    d->raw = raw;
    d->raw_size = size;
}

static void sd_free(StreamDecoder *d)
{
    free(d->bank);
    free(d->blocks);
    free(d->controls.v);
    issue_free(&d->issues);
    memset(d, 0, sizeof *d);
}

static void sd_issue(StreamDecoder *d, const char *code, long event_id,
                     uint64_t tick, char *detail_owned)
{
    issue_push(&d->issues, code, 1, event_id, tick, detail_owned);
}

static void sd_issue_fmt(StreamDecoder *d, const char *code,
                         long event_id, uint64_t tick, const char *fmt,
                         ...)
{
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    sd_issue(d, code, event_id, tick, xstrdup(buf));
}

static SdStream *sd_stream(StreamDecoder *d, int sid, int create)
{
    SdStream *s = &d->streams[sid];
    if (!s->used && create) {
        memset(s, 0, sizeof *s);
        s->used = 1;
        s->sid = sid;
        d->stream_order[d->n_streams++] = sid;
    }
    return s->used ? s : NULL;
}

static void sd_control_push(StreamDecoder *d, const SdControl *c)
{
    if (d->controls.n == d->controls.cap) {
        d->controls.cap = d->controls.cap ? d->controls.cap * 2 : 32;
        d->controls.v = (SdControl *)xrealloc(
            d->controls.v, d->controls.cap * sizeof *d->controls.v);
    }
    d->controls.v[d->controls.n++] = *c;
}

static void sd_bank_extend(StreamDecoder *d, const uint8_t *data,
                           size_t len)
{
    if (d->bank_len + len > d->bank_cap) {
        size_t cap = d->bank_cap ? d->bank_cap : 4096;
        while (cap < d->bank_len + len)
            cap *= 2;
        d->bank = (uint8_t *)xrealloc(d->bank, cap);
        d->bank_cap = cap;
    }
    memcpy(d->bank + d->bank_len, data, len);
    d->bank_len += len;
}

static void sd_block_push(StreamDecoder *d, int has_block, int64_t start,
                          int64_t length)
{
    SdBlock *b;
    if (d->n_blocks == d->cap_blocks) {
        d->cap_blocks = d->cap_blocks ? d->cap_blocks * 2 : 16;
        d->blocks = (SdBlock *)xrealloc(d->blocks,
                                        d->cap_blocks
                                            * sizeof *d->blocks);
    }
    b = &d->blocks[d->n_blocks++];
    b->has_block = has_block;
    b->start = start;
    b->length = length;
}

/* decoder.process(event_id, event); the event's operands are read
 * from the raw bytes at its address, as in Python. */
static void sd_process(StreamDecoder *d, long event_id, int cmd,
                       uint32_t pos, uint64_t tick)
{
    const uint8_t *raw = d->raw;
    int sid;
    SdStream *stream;
    SdControl ctl;

    if (cmd == 0x67) {
        int kind = raw[pos + 2];
        uint32_t length = rd32(raw + pos + 3) & 0x7fffffffu;
        if (kind == 4) {
            sd_block_push(d, 1, (int64_t)d->bank_len, length);
            sd_bank_extend(d, raw + pos + 7, length);
        } else if (kind == 0x44) {
            d->compressed = 1;
            sd_block_push(d, 0, 0, 0);
            sd_issue(d, "unsupported_pcm_data_bank", event_id, tick,
                     xstrdup("Compressed MSM6258 bank retained; "
                             "decompression is not implemented"));
        }
        return;
    }
    if (cmd < 0x90 || cmd > 0x95)
        return;
    sid = raw[pos + 1];
    if (sid == 255) {
        if (cmd == 0x94) {
            int i;
            for (i = 0; i < d->n_streams; i++)
                d->streams[d->stream_order[i]].running = 0;
            memset(&ctl, 0, sizeof ctl);
            ctl.source_event_id = event_id;
            ctl.address = pos;
            ctl.vgmticks = tick;
            ctl.command = cmd;
            ctl.stream_id = sid;
            ctl.running = 0;
            sd_control_push(d, &ctl);
        }
        return;
    }
    stream = sd_stream(d, sid, 0);
    if (cmd == 0x90) {
        int target = raw[pos + 2], port = raw[pos + 3],
            reg = raw[pos + 4];
        int valid = target == 0x17 && port == 0 && reg == 1;
        if (!stream) {
            stream = sd_stream(d, sid, 1);
            /* fresh dict: bank/step/base/frequency/offset/count
             * None, phase 0, index 0, start_base None (the memset
             * in sd_stream), then the update below. */
        }
        stream->instance = target >> 7;
        stream->reg = reg;
        stream->valid = valid;
        stream->running = 0;
        if (!valid) {
            char hx[24];
            py_hex(hx, sizeof hx, (unsigned)target);
            sd_issue_fmt(d, "unsupported_stream_control", event_id,
                         tick, "Stream %d target %s, port %d, register "
                               "%d is unsupported", sid, hx, port, reg);
        }
    } else if (!stream) {
        sd_issue_fmt(d, "stream_configuration_incomplete", event_id,
                     tick, "Stream %d has no setup command", sid);
        return;
    } else if (cmd == 0x91) {
        int bank = raw[pos + 2], step = raw[pos + 3],
            base = raw[pos + 4];
        if (stream->running) {
            sd_issue_fmt(d, "unsupported_stream_control", event_id,
                         tick, "Stream %d data setup changes during "
                               "active supply are not implemented",
                         sid);
            stream->running = 0;
        }
        stream->has_bank = 1;
        stream->bank = bank;
        stream->has_step = 1;
        stream->step = step ? step : 1;
        stream->has_base = 1;
        stream->base = base;
        if (bank != 4) {
            char hx[24];
            py_hex(hx, sizeof hx, (unsigned)bank);
            sd_issue_fmt(d, "invalid_stream_reference", event_id,
                         tick, "Stream %d selects unsupported data "
                               "bank %s", sid, hx);
            stream->running = 0;
        }
    } else if (cmd == 0x92) {
        int64_t frequency = (int64_t)rd32(raw + pos + 2);
        stream->has_freq = 1;
        stream->frequency = frequency;
        if (frequency > 44100) {
            sd_issue_fmt(d, "unsupported_stream_control", event_id,
                         tick, "Stream %d frequency exceeds the "
                               "one-write-per-tick scheduling profile",
                         sid);
            stream->running = 0;
        }
    } else if (cmd == 0x94) {
        stream->running = 0;
    } else if (cmd == 0x93 || cmd == 0x95) {
        stream->running = 0;
        if (!stream->valid) {
            /* pass */
        } else if (!stream->has_bank || !stream->has_step
                   || !stream->has_base || !stream->has_freq) {
            sd_issue_fmt(d, "stream_configuration_incomplete",
                         event_id, tick, "Stream %d start requires "
                                         "data and frequency "
                                         "configuration", sid);
        } else if (stream->bank != 4 || d->compressed) {
            sd_issue_fmt(d, "invalid_stream_reference", event_id,
                         tick, "Stream %d has no fully decoded "
                               "MSM6258 data bank", sid);
        } else if (stream->frequency > 44100) {
            /* pass */
        } else if (!stream->frequency) {
            sd_issue_fmt(d, "unsupported_stream_control", event_id,
                         tick, "Stream %d zero-frequency start "
                               "pre-step behavior is not implemented",
                         sid);
        } else {
            int has_offset = 0, has_count = 0;
            int64_t offset = 0, count = 0;
            if (cmd == 0x95) {
                int block = raw[pos + 2] | (raw[pos + 3] << 8);
                int flags = raw[pos + 4];
                if (flags) {
                    char hx[24];
                    py_hex(hx, sizeof hx, (unsigned)flags);
                    sd_issue_fmt(d, "unsupported_stream_control",
                                 event_id, tick, "Stream %d "
                                                 "reverse/loop/"
                                                 "reserved flags %s "
                                                 "are not implemented",
                                 sid, hx);
                } else if (block >= (int)d->n_blocks
                           || !d->blocks[block].has_block) {
                    sd_issue_fmt(d, "invalid_stream_reference",
                                 event_id, tick, "Stream %d block %d "
                                                 "is not present in "
                                                 "bank 4", sid, block);
                } else {
                    has_offset = 1;
                    offset = d->blocks[block].start;
                    has_count = 1;
                    count = d->blocks[block].length / stream->step;
                }
            } else {
                uint32_t raw_offset = rd32(raw + pos + 2);
                int mode = raw[pos + 6];
                uint32_t length = rd32(raw + pos + 7);
                if (raw_offset == 0xffffffffu) {
                    if (!stream->has_offset) {
                        sd_issue_fmt(
                            d, "stream_configuration_incomplete",
                            event_id, tick, "Stream %d has no "
                                            "previous start offset",
                            sid);
                    } else {
                        has_offset = 1;
                        offset = stream->offset
                            + (stream->start_base - stream->base);
                    }
                } else {
                    has_offset = 1;
                    offset = (int64_t)raw_offset;
                }
                if (mode != 1 && mode != 3) {
                    char hx[24];
                    py_hex(hx, sizeof hx, (unsigned)mode);
                    sd_issue_fmt(d, "unsupported_stream_control",
                                 event_id, tick, "Stream %d length "
                                                 "mode %s is not "
                                                 "implemented",
                                 sid, hx);
                    has_offset = 0;
                } else if (has_offset) {
                    has_count = 1;
                    count = mode == 1
                        ? (int64_t)length
                        : ((int64_t)d->bank_len - offset)
                            / stream->step;
                }
            }
            if (has_offset && has_count) {
                int64_t start = offset + stream->base;
                int64_t final = start + (count - 1) * stream->step;
                if (count <= 0 || start < 0 || start > final
                    || final >= (int64_t)d->bank_len) {
                    sd_issue_fmt(d, "invalid_stream_reference",
                                 event_id, tick, "Stream %d "
                                                 "start/count "
                                                 "exceeds the "
                                                 "available bank "
                                                 "bytes", sid);
                } else {
                    uint64_t increment =
                        ((uint64_t)stream->frequency * SD_ONE + 22050)
                        / 44100;
                    stream->has_offset = 1;
                    stream->offset = offset;
                    stream->has_count = 1;
                    stream->count = count;
                    stream->index = 0;
                    stream->running = 1;
                    stream->phase = SD_ONE - increment;
                    stream->start_event = event_id;
                    stream->start_address = pos;
                    stream->has_start_base = 1;
                    stream->start_base = stream->base;
                }
            }
        }
    }
    memset(&ctl, 0, sizeof ctl);
    ctl.source_event_id = event_id;
    ctl.address = pos;
    ctl.vgmticks = tick;
    ctl.command = cmd;
    ctl.stream_id = sid;
    ctl.has_instance = 1;
    ctl.instance = stream->instance;
    ctl.has_reg = 1;
    ctl.reg = stream->reg;
    ctl.has_bank = stream->has_bank;
    ctl.bank = stream->bank;
    ctl.has_step = stream->has_step;
    ctl.step = stream->step;
    ctl.has_base = stream->has_base;
    ctl.base = stream->base;
    ctl.has_freq = stream->has_freq;
    ctl.frequency = stream->frequency;
    ctl.running = stream->running;
    ctl.has_offset = stream->has_offset;
    ctl.offset = stream->offset;
    ctl.has_count = stream->has_count;
    ctl.count = stream->count;
    sd_control_push(d, &ctl);
}

typedef struct {
    uint64_t tick;
    int order;
    SdSupply supply;
} SdPending;

static int sd_pending_cmp(const void *pa, const void *pb)
{
    const SdPending *a = (const SdPending *)pa;
    const SdPending *b = (const SdPending *)pb;
    if (a->tick != b->tick)
        return a->tick < b->tick ? -1 : 1;
    return a->order - b->order;
}

/* decoder.advance(end): appends this call's supplies (transfer ids
 * assigned in sorted order) to out. */
static void sd_advance(StreamDecoder *d, uint64_t end, SdSupplyVec *out)
{
    SdPending *pending = NULL;
    size_t n_pending = 0, cap_pending = 0, i;
    int oi;
    for (oi = 0; oi < d->n_streams; oi++) {
        SdStream *stream = &d->streams[d->stream_order[oi]];
        int64_t frequency = stream->has_freq ? stream->frequency : 0;
        uint64_t increment, cursor;
        if (!stream->running || !frequency || frequency > 44100)
            continue;
        increment = ((uint64_t)frequency * SD_ONE + 22050) / 44100;
        cursor = d->cursor;
        while (cursor < end && stream->running) {
            uint64_t steps = (SD_ONE - stream->phase + increment - 1)
                / increment;
            uint64_t tick;
            int64_t bank_offset;
            long block_id = -1;
            size_t bi;
            SdPending *pd;
            if (steps < 1)
                steps = 1;
            if (steps > end - cursor) {
                stream->phase += (end - cursor) * increment;
                break;
            }
            stream->phase += steps * increment - SD_ONE;
            tick = cursor + steps - 1;
            bank_offset = stream->offset + stream->base
                + stream->index * stream->step;
            if (bank_offset < 0
                || bank_offset >= (int64_t)d->bank_len) {
                sd_issue_fmt(d, "invalid_stream_reference",
                             stream->start_event, tick, "Stream %d "
                                                        "left its "
                                                        "available "
                                                        "bank range",
                             stream->sid);
                stream->running = 0;
                break;
            }
            for (bi = 0; bi < d->n_blocks; bi++)
                if (d->blocks[bi].has_block
                    && d->blocks[bi].start <= bank_offset
                    && bank_offset
                        < d->blocks[bi].start + d->blocks[bi].length) {
                    block_id = (long)bi;
                    break;
                }
            if (n_pending == cap_pending) {
                cap_pending = cap_pending ? cap_pending * 2 : 256;
                pending = (SdPending *)xrealloc(
                    pending, cap_pending * sizeof *pending);
            }
            pd = &pending[n_pending++];
            pd->tick = tick;
            pd->order = oi;
            pd->supply.transfer_id = 0;
            pd->supply.source_event_id = stream->start_event;
            pd->supply.address = stream->start_address;
            pd->supply.vgmticks = tick;
            pd->supply.stream_id = stream->sid;
            pd->supply.instance = stream->instance;
            pd->supply.reg = stream->reg;
            pd->supply.data = d->bank[bank_offset];
            pd->supply.bank_id = stream->bank;
            pd->supply.block_id = block_id;
            pd->supply.bank_offset = bank_offset;
            pd->supply.byte_index = stream->index;
            stream->index += 1;
            if (stream->index == stream->count)
                stream->running = 0;
            cursor += steps;
        }
    }
    if (n_pending)
        qsort(pending, n_pending, sizeof *pending, sd_pending_cmp);
    for (i = 0; i < n_pending; i++) {
        SdSupply *s;
        if (out->n == out->cap) {
            out->cap = out->cap ? out->cap * 2 : 256;
            out->v = (SdSupply *)xrealloc(out->v,
                                          out->cap * sizeof *out->v);
        }
        s = &out->v[out->n++];
        *s = pending[i].supply;
        s->transfer_id = d->transfer_count++;
    }
    free(pending);
    d->cursor = end;
}

/* ------------------------------------------------------------------ */
/* Full analysis (py/native_imports/msm6258.py analyze()).             */
/* ------------------------------------------------------------------ */

typedef struct {
    long source_event_id;
    uint32_t address;
    uint64_t vgmticks;
    int instance, reg, data;
} MsmTransfer;

typedef struct {
    MsmTransfer *v;
    size_t n, cap;
} TransferVec;

typedef struct {
    long source_event_id;
    uint32_t address;
    uint64_t vgmticks;
    int command;
    uint8_t operands[10];
    int n_operands;
} MsmRawCommand;

typedef struct {
    MsmRawCommand *v;
    size_t n, cap;
} RawCommandVec;

typedef struct {
    long source_event_id;
    uint32_t address;
    uint64_t vgmticks;
    int reg, data;
    int64_t clock_hz, divider;
    int pan, playing, reset_observed, decoder_reset_known;
} MsmControl;

typedef struct {
    MsmControl *v;
    size_t n, cap;
} ControlVec;

typedef struct {
    long block_id;
    int block_type;
    int has_bank_offset;
    int64_t bank_offset;
    long source_event_id;
    uint32_t address;
    uint64_t vgmticks;
    uint8_t *payload;
    size_t payload_len;
} MsmBlock;

typedef struct {
    MsmBlock *v;
    size_t n, cap;
} BlockVec;

typedef struct {
    long sample_id;
    int adpcm4;
    uint8_t *bytes;
    size_t len;
    char sha256[65];
} MsmSample;

typedef struct {
    MsmSample *v;
    size_t n, cap;
} SampleVec;

typedef struct {
    long playback_id;
    int has_sample;
    long sample_id;
    uint64_t start, end;
    long first_id, last_id;
    long transfer_start, transfer_end;
    int64_t supplied;
    int64_t clock_hz, divider, rate_num, rate_den;
    int pan, reset_observed, decoder_reset_known;
    const char *reset_origin;
    const char *termination;
    int cadence, independently_playable;
    int has_nominal;
    int64_t nominal;
    char **issues;
    size_t n_issues;
    long *control_ids;
    size_t n_control_ids;
    long stream_start, stream_end;
    int has_maxerr;
    double maxerr;
    int has_tail;
    double tail;
} MsmPlayback;

typedef struct {
    MsmPlayback *v;
    size_t n, cap;
} PlaybackVec;

typedef struct {
    int present;
    uint64_t start;
    long first, last;
    uint8_t *bytes;
    size_t n_bytes, cap_bytes;
    uint64_t *ticks;
    size_t n_ticks, cap_ticks;
    long transfer_start, stream_start;
    int64_t clock, divider;
    int pan, reset, observed;
    const char *origin;
    char **issues;
    size_t n_issues, cap_issues;
    long *controls;
    size_t n_controls, cap_controls;
} MsmActive;

typedef struct {
    const uint8_t *raw;
    size_t raw_size;
    TmVec events;
    uint32_t raw_clock;
    int options;
    int64_t original_clock, clock;
    int64_t divider;
    uint8_t clock_buffer[4];
    int playing, pan;
    ControlVec controls;
    RawCommandVec commands;
    IssueVec issues, observations;
    PlaybackVec playbacks;
    SampleVec samples;
    BlockVec blocks;
    int64_t bank_length;
    TransferVec transfers;
    SdSupplyVec stream_supplies;
    StreamDecoder decoder;
    MsmActive active;
    long stopped_stream_count, stopped_direct_count;
    int stopped_stream_first_set, stopped_direct_first_set;
    long stopped_stream_first_id, stopped_direct_first_id;
    uint64_t stopped_stream_first_tick, stopped_direct_first_tick;
    uint64_t stopped_stream_last_tick, stopped_direct_last_tick;
    int missing_clock_reported;
    /* repeated-issue summary: [0]=data_outside_known_playback,
     * [1]=unsupported_chip_instance */
    long rep_count[2];
    size_t rep_index[2];
    uint64_t end;
    int has_loop_address;
    uint32_t loop_address;
    int has_loop_tick;
    uint64_t loop_tick;
} MsmAnalysis;

static long gcd64(long a, long b)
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

static void ana_issue(MsmAnalysis *a, const char *code, int has_event,
                      long event_id, uint64_t tick, char *detail_owned)
{
    int rep = -1, i;
    for (i = 0; i < 2; i++) {
        const char *rc = i == 0 ? "data_outside_known_playback"
                                : "unsupported_chip_instance";
        if (strcmp(code, rc) == 0)
            rep = i;
    }
    if (rep >= 0) {
        if (a->rep_count[rep] > 0) {
            a->rep_count[rep]++;
            free(detail_owned);
            return;
        }
        a->rep_count[rep] = 1;
        a->rep_index[rep] = a->issues.n;
    }
    issue_push(&a->issues, code, has_event, event_id, tick, detail_owned);
}

static void ana_issue_fmt(MsmAnalysis *a, const char *code, int has_event,
                          long event_id, uint64_t tick, const char *fmt,
                          ...)
{
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    ana_issue(a, code, has_event, event_id, tick, xstrdup(buf));
}

static void active_issue(MsmActive *act, const char *code)
{
    if (act->n_issues == act->cap_issues) {
        act->cap_issues = act->cap_issues ? act->cap_issues * 2 : 8;
        act->issues = (char **)xrealloc(act->issues,
                                        act->cap_issues
                                            * sizeof *act->issues);
    }
    act->issues[act->n_issues++] = xstrdup(code);
}

static void msm_begin(MsmAnalysis *a, uint64_t tick, long event_id,
                      int reset, const char *origin, int observed)
{
    MsmActive *act = &a->active;
    size_t i;
    for (i = 0; i < act->n_issues; i++)
        free(act->issues[i]);
    act->n_issues = 0;
    act->n_controls = 0;
    act->n_bytes = 0;
    act->n_ticks = 0;
    act->present = 1;
    act->start = tick;
    act->first = act->last = event_id;
    act->transfer_start = (long)a->transfers.n;
    act->stream_start = a->decoder.transfer_count;
    act->clock = a->clock;
    act->divider = a->divider;
    act->pan = a->pan;
    act->reset = reset;
    act->observed = observed;
    act->origin = origin;
}

static void msm_finish(MsmAnalysis *a, uint64_t tick, const char *reason)
{
    MsmActive *act = &a->active;
    MsmPlayback *p;
    int has_sample = 0;
    long sample_id = -1;
    int64_t rate_num = 0, rate_den = 1;
    int cadence = 0, has_maxerr = 0, has_tail = 0;
    double maxerr = 0, tail = 0;
    int64_t g;
    size_t i;

    if (!act->present)
        return;
    if (act->n_bytes) {
        Sha256 ctx;
        uint8_t digest[32];
        char hex[65];
        int adpcm4 = (a->options & 4) != 0;
        sha256_init(&ctx);
        sha256_update(&ctx, act->bytes, act->n_bytes);
        sha256_final(&ctx, digest);
        for (i = 0; i < 32; i++)
            snprintf(hex + 2 * i, 3, "%02x", digest[i]);
        hex[64] = 0;
        for (i = 0; i < a->samples.n; i++) {
            MsmSample *s = &a->samples.v[i];
            if (s->adpcm4 == adpcm4 && s->len == act->n_bytes
                && strcmp(s->sha256, hex) == 0
                && memcmp(s->bytes, act->bytes, act->n_bytes) == 0) {
                has_sample = 1;
                sample_id = s->sample_id;
                break;
            }
        }
        if (!has_sample) {
            MsmSample *s;
            if (a->samples.n == a->samples.cap) {
                a->samples.cap = a->samples.cap ? a->samples.cap * 2
                                                 : 16;
                a->samples.v = (MsmSample *)xrealloc(
                    a->samples.v,
                    a->samples.cap * sizeof *a->samples.v);
            }
            s = &a->samples.v[a->samples.n];
            s->sample_id = (long)a->samples.n;
            s->adpcm4 = adpcm4;
            s->bytes = (uint8_t *)xmalloc(act->n_bytes);
            memcpy(s->bytes, act->bytes, act->n_bytes);
            s->len = act->n_bytes;
            memcpy(s->sha256, hex, 65);
            a->samples.n++;
            has_sample = 1;
            sample_id = s->sample_id;
        }
    }
    g = gcd64((long)act->clock, (long)act->divider);
    if (act->clock) {
        rate_num = act->clock / g;
        rate_den = act->divider / g;
    } else {
        rate_num = 0;
        rate_den = 1;
    }
    cadence = act->n_bytes > 0 && act->clock != 0;
    if (cadence) {
        uint64_t first = act->ticks[0];
        __int128 p128 = rate_num, q128 = rate_den;
        __int128 max_n = 0, tail_n;
        int ok = 1;
        for (i = 0; i < act->n_bytes; i++) {
            __int128 n = (__int128)((long long)act->ticks[i]
                                    - (long long)first) * p128
                - (__int128)i * 88200 * q128;
            if (n < 0)
                n = -n;
            if (n > max_n)
                max_n = n;
        }
        tail_n = (__int128)((long long)tick - (long long)first) * p128
            - (__int128)act->n_bytes * 88200 * q128;
        if (first > act->start + 1 || act->start > first + 1)
            ok = 0;
        if (max_n > p128)
            ok = 0;
        if (tail_n > p128)
            ok = 0;
        cadence = ok;
        has_maxerr = 1;
        maxerr = (double)max_n / (double)p128;
        has_tail = 1;
        tail = (double)tail_n / (double)p128;
    }
    if (a->playbacks.n == a->playbacks.cap) {
        a->playbacks.cap = a->playbacks.cap ? a->playbacks.cap * 2 : 16;
        a->playbacks.v = (MsmPlayback *)xrealloc(
            a->playbacks.v, a->playbacks.cap * sizeof *a->playbacks.v);
    }
    p = &a->playbacks.v[a->playbacks.n];
    memset(p, 0, sizeof *p);
    p->playback_id = (long)a->playbacks.n;
    p->has_sample = has_sample;
    p->sample_id = sample_id;
    p->start = act->start;
    p->end = tick;
    p->first_id = act->first;
    p->last_id = act->last;
    p->transfer_start = act->transfer_start;
    p->transfer_end = (long)a->transfers.n;
    p->supplied = (int64_t)act->n_bytes;
    p->clock_hz = act->clock;
    p->divider = act->divider;
    p->rate_num = rate_num;
    p->rate_den = rate_den;
    p->pan = act->pan;
    p->reset_observed = act->observed;
    p->decoder_reset_known = act->reset;
    p->reset_origin = act->origin;
    p->termination = reason;
    p->cadence = cadence;
    {
        char **codes = NULL;
        size_t n_codes = 0, cap_codes = 0;
        #define PUSH_CODE(c) do { \
            if (n_codes == cap_codes) { \
                cap_codes = cap_codes ? cap_codes * 2 : 8; \
                codes = (char **)xrealloc(codes, \
                                          cap_codes * sizeof *codes); \
            } \
            codes[n_codes++] = xstrdup(c); \
        } while (0)
        for (i = 0; i < act->n_issues; i++)
            PUSH_CODE(act->issues[i]);
        if (!act->reset)
            PUSH_CODE("decoder_start_unknown_or_continuation");
        if (!cadence && act->n_bytes)
            PUSH_CODE("irregular_byte_supply");
        if (!act->n_bytes)
            PUSH_CODE("play_without_data");
        if (!(a->options & 4))
            PUSH_CODE("unsupported_adpcm3");
        if (!act->clock)
            PUSH_CODE("clock_unknown");
        if (a->raw_clock & 0xc0000000u)
            PUSH_CODE("unsupported_clock_flags");
        if (a->options & 0xf0)
            PUSH_CODE("reserved_options");
        p->issues = codes;
        p->n_issues = n_codes;
        #undef PUSH_CODE
    }
    p->independently_playable = act->n_bytes > 0 && p->n_issues == 0;
    if (act->clock) {
        uint64_t span = tick > act->start ? tick - act->start : 0;
        p->has_nominal = 1;
        p->nominal = (int64_t)((__int128)span * rate_num
                                / (44100 * (__int128)rate_den));
    }
    p->control_ids = act->controls;
    p->n_control_ids = act->n_controls;
    act->controls = NULL;
    act->n_controls = act->cap_controls = 0;
    p->stream_start = act->stream_start;
    p->stream_end = a->decoder.transfer_count;
    p->has_maxerr = has_maxerr;
    p->maxerr = maxerr;
    p->has_tail = has_tail;
    p->tail = tail;
    a->playbacks.n++;
    act->present = 0;
}

static void msm_chip_write(MsmAnalysis *a, long event_id, uint32_t pos,
                           uint64_t tick, int instance, int reg,
                           int value, int derived)
{
    MsmActive *act = &a->active;
    int reset = 0, observed = 0;

    if (!a->original_clock && !a->missing_clock_reported) {
        ana_issue(a, "absent_chip_declaration", 1, event_id, tick,
                  xstrdup("PCM supplies retained, but the VGM header "
                          "declares no MSM6258"));
        a->missing_clock_reported = 1;
    }
    if (instance) {
        ana_issue(a, "unsupported_chip_instance", 1, event_id, tick,
                  xstrdup("Second MSM6258 write retained"));
        return;
    }
    if (reg == 1) {
        if (act->present) {
            if (act->n_bytes == act->cap_bytes) {
                act->cap_bytes = act->cap_bytes ? act->cap_bytes * 2
                                                : 256;
                act->bytes = (uint8_t *)xrealloc(
                    act->bytes, act->cap_bytes * sizeof *act->bytes);
            }
            act->bytes[act->n_bytes++] = (uint8_t)value;
            if (act->n_ticks == act->cap_ticks) {
                act->cap_ticks = act->cap_ticks ? act->cap_ticks * 2
                                                : 256;
                act->ticks = (uint64_t *)xrealloc(
                    act->ticks, act->cap_ticks * sizeof *act->ticks);
            }
            act->ticks[act->n_ticks++] = tick;
            act->last = event_id;
        } else if (!a->playing) {
            if (derived) {
                if (!a->stopped_stream_first_set) {
                    a->stopped_stream_first_set = 1;
                    a->stopped_stream_first_id = event_id;
                    a->stopped_stream_first_tick = tick;
                }
                a->stopped_stream_count++;
                a->stopped_stream_last_tick = tick;
            } else {
                if (!a->stopped_direct_first_set) {
                    a->stopped_direct_first_set = 1;
                    a->stopped_direct_first_id = event_id;
                    a->stopped_direct_first_tick = tick;
                }
                a->stopped_direct_count++;
                a->stopped_direct_last_tick = tick;
            }
        } else {
            ana_issue(a, "data_outside_known_playback", 1, event_id,
                      tick, xstrdup("Data supplied with unknown play "
                                    "state"));
        }
        return;
    }
    if (reg == 0) {
        if ((value & 1) || !(value & 2)) {
            if (act->present)
                act->last = event_id;
            msm_finish(a, tick, "stop_control");
            a->playing = 0;
        } else if (!a->playing) {
            size_t i;
            reset = 1;
            observed = 0;
            for (i = 0; i < a->controls.n; i++)
                if (a->controls.v[i].reg == 0
                    && !a->controls.v[i].playing)
                    observed = 1;
            msm_begin(a, tick, event_id, reset,
                      observed ? "observed_stop_then_play"
                               : "vgm_initialization",
                      observed);
            a->playing = 1;
        }
        if ((value & 4) && !(value & 1)) {
            ana_issue(a, "unsupported_recording", 1, event_id, tick,
                      xstrdup("Recording control observed"));
            if (act->present)
                active_issue(act, "unsupported_recording");
        }
    } else if (reg == 2 || reg == 0x0b || reg == 0x0c) {
        int64_t old_clock = a->clock, old_divider = a->divider;
        if (act->present)
            act->last = event_id;
        if (reg == 2) {
            a->pan = value & 3;
            if (act->present && !act->n_bytes)
                act->pan = a->pan;
            if (value & ~3) {
                char hx1[24], hx2[24];
                py_hex(hx1, sizeof hx1, (unsigned)value);
                py_hex(hx2, sizeof hx2, (unsigned)a->pan);
                issue_push_fmt(&a->observations, "pan_non_audio_bits", 1,
                               event_id, tick,
                               "Raw pan %s; effective disable bits %s; "
                               "libvgm output uses only bits 0 and 1; "
                               "raw value retained", hx1, hx2);
            }
        } else if (reg == 0x0b) {
            a->clock_buffer[3] = (uint8_t)value;
            a->clock = (int64_t)rd32(a->clock_buffer);
        } else {
            a->divider = MSM_DIVIDERS[value & 3];
            if (value & ~3) {
                char hx[24];
                py_hex(hx, sizeof hx, (unsigned)value);
                ana_issue_fmt(a, "reserved_divider_bits", 1, event_id,
                              tick, "Divider %s", hx);
            }
        }
        if (act->present
            && (a->clock != old_clock || a->divider != old_divider)) {
            if (act->n_bytes)
                active_issue(act, "rate_change_during_playback");
            else {
                act->clock = a->clock;
                act->divider = a->divider;
            }
        }
    } else if (reg >= 8 && reg <= 10) {
        a->clock_buffer[reg - 8] = (uint8_t)value;
    } else if (reg == 0x17) {
        char hx[24];
        py_hex(hx, sizeof hx, (unsigned)value);
        issue_push_fmt(&a->observations, "unmapped_register_17", 1,
                       event_id, tick,
                       "Register 0x17 data %s has no handler in the "
                       "libvgm MSM6258 write dispatcher; no hardware "
                       "alias inferred; raw write retained", hx);
    } else {
        char hx[24];
        py_hex(hx, sizeof hx, (unsigned)reg);
        ana_issue_fmt(a, "unsupported_register", 1, event_id, tick,
                      "MSM6258 register %s", hx);
        if (act->present)
            active_issue(act, "unsupported_register");
    }
    {
        MsmControl *c;
        if (a->controls.n == a->controls.cap) {
            a->controls.cap = a->controls.cap ? a->controls.cap * 2 : 64;
            a->controls.v = (MsmControl *)xrealloc(
                a->controls.v, a->controls.cap * sizeof *a->controls.v);
        }
        c = &a->controls.v[a->controls.n++];
        c->source_event_id = event_id;
        c->address = pos;
        c->vgmticks = tick;
        c->reg = reg;
        c->data = value;
        c->clock_hz = a->clock;
        c->divider = a->divider;
        c->pan = a->pan;
        c->playing = a->playing;
        c->reset_observed = reset && observed;
        c->decoder_reset_known = reset;
    }
    if (act->present) {
        if (act->n_controls == act->cap_controls) {
            act->cap_controls = act->cap_controls
                                    ? act->cap_controls * 2 : 16;
            act->controls = (long *)xrealloc(
                act->controls, act->cap_controls * sizeof *act->controls);
        }
        act->controls[act->n_controls++] = event_id;
    }
}

static void msm_supply_until(MsmAnalysis *a, uint64_t tick)
{
    SdSupplyVec fresh;
    size_t i;
    memset(&fresh, 0, sizeof fresh);
    sd_advance(&a->decoder, tick, &fresh);
    for (i = 0; i < fresh.n; i++) {
        const SdSupply *s = &fresh.v[i];
        if (a->stream_supplies.n == a->stream_supplies.cap) {
            a->stream_supplies.cap = a->stream_supplies.cap
                                         ? a->stream_supplies.cap * 2
                                         : 256;
            a->stream_supplies.v = (SdSupply *)xrealloc(
                a->stream_supplies.v,
                a->stream_supplies.cap * sizeof *a->stream_supplies.v);
        }
        a->stream_supplies.v[a->stream_supplies.n++] = *s;
        msm_chip_write(a, s->source_event_id, s->address, s->vgmticks,
                       s->instance, s->reg, s->data, 1);
    }
    free(fresh.v);
}

/* 0 on success; -1 with *err set to the Python error detail. */
static int msm_analyze_full(const uint8_t *raw, size_t size,
                            MsmAnalysis *a, char **err)
{
    uint32_t version, offset, loop_offset;
    size_t start, i;

    memset(a, 0, sizeof *a);
    a->raw = raw;
    a->raw_size = size;
    sd_init(&a->decoder, raw, size);
    if (tm_build(raw, size, &a->events, err) != 0)
        return -1;
    version = rd32(raw + 8);
    offset = version >= 0x150 ? rd32(raw + 0x34) : 0;
    start = offset ? 0x34 + (size_t)offset : 0x40;
    /* read_vgm_header's field(): 0 when the version predates the
     * field or the field would cross into the command data. */
    a->raw_clock = (version >= 0x161 && 0x90 + 4 <= start)
                       ? rd32(raw + 0x90) : 0;
    a->options = (version >= 0x161 && 0x94 + 1 <= start)
                     ? raw[0x94] : 0;
    a->original_clock = a->clock = a->raw_clock & 0x3fffffffu;
    a->divider = MSM_DIVIDERS[a->options & 3];
    for (i = 0; i < 4; i++)
        a->clock_buffer[i] = (uint8_t)(a->clock >> (8 * i));
    a->playing = 0;
    a->pan = 0;
    loop_offset = rd32(raw + 0x1c);
    a->has_loop_address = loop_offset != 0;
    a->loop_address = 0x1c + loop_offset;
    if (a->raw_clock & 0xc0000000u) {
        char hx[24];
        py_hex(hx, sizeof hx, a->raw_clock >> 30);
        ana_issue_fmt(a, "unsupported_clock_flags", 0, 0, 0,
                      "MSM6258 clock flags %s", hx);
    }
    if (a->options & 0xf0) {
        char hx[24];
        py_hex(hx, sizeof hx, (unsigned)a->options);
        ana_issue_fmt(a, "reserved_options", 0, 0, 0,
                      "MSM6258 options %s", hx);
    }
    for (i = 0; i < a->events.n; i++) {
        const TmEvent *e = &a->events.v[i];
        long event_id = (long)i;
        int cmd = e->command;
        uint32_t pos = e->address;
        uint64_t tick = e->vgmticks;
        msm_supply_until(a, tick);
        a->end = tick + e->wait;
        if (a->has_loop_address && pos == a->loop_address) {
            a->has_loop_tick = 1;
            a->loop_tick = tick;
        }
        sd_process(&a->decoder, event_id, cmd, pos, tick);
        if (cmd == 0x67) {
            int kind = raw[pos + 2];
            if (kind == 4 || kind == 0x44) {
                uint32_t bsize = rd32(raw + pos + 3) & 0x7fffffffu;
                MsmRawCommand *rc;
                MsmBlock *blk;
                if (a->commands.n == a->commands.cap) {
                    a->commands.cap = a->commands.cap
                                          ? a->commands.cap * 2 : 32;
                    a->commands.v = (MsmRawCommand *)xrealloc(
                        a->commands.v,
                        a->commands.cap * sizeof *a->commands.v);
                }
                rc = &a->commands.v[a->commands.n++];
                rc->source_event_id = event_id;
                rc->address = pos;
                rc->vgmticks = tick;
                rc->command = cmd;
                memcpy(rc->operands, raw + pos + 1, 6);
                rc->n_operands = 6;
                if (a->blocks.n == a->blocks.cap) {
                    a->blocks.cap = a->blocks.cap ? a->blocks.cap * 2
                                                  : 16;
                    a->blocks.v = (MsmBlock *)xrealloc(
                        a->blocks.v,
                        a->blocks.cap * sizeof *a->blocks.v);
                }
                blk = &a->blocks.v[a->blocks.n];
                blk->block_id = (long)a->blocks.n;
                blk->block_type = kind;
                blk->has_bank_offset = kind == 4;
                blk->bank_offset = a->bank_length;
                blk->source_event_id = event_id;
                blk->address = pos;
                blk->vgmticks = tick;
                blk->payload = (uint8_t *)xmalloc(bsize ? bsize : 1);
                memcpy(blk->payload, raw + pos + 7, bsize);
                blk->payload_len = bsize;
                a->blocks.n++;
                if (kind == 4)
                    a->bank_length += bsize;
            }
            continue;
        }
        if (cmd >= 0x90 && cmd <= 0x95) {
            static const int sizes[6] = {5, 5, 6, 11, 2, 5};
            MsmRawCommand *rc;
            if (a->commands.n == a->commands.cap) {
                a->commands.cap = a->commands.cap ? a->commands.cap * 2
                                                  : 32;
                a->commands.v = (MsmRawCommand *)xrealloc(
                    a->commands.v,
                    a->commands.cap * sizeof *a->commands.v);
            }
            rc = &a->commands.v[a->commands.n++];
            rc->source_event_id = event_id;
            rc->address = pos;
            rc->vgmticks = tick;
            rc->command = cmd;
            memcpy(rc->operands, raw + pos + 1, sizes[cmd - 0x90] - 1);
            rc->n_operands = sizes[cmd - 0x90] - 1;
            continue;
        }
        if (cmd == 0xb7) {
            int addr = raw[pos + 1], value = raw[pos + 2];
            MsmTransfer *t;
            if (a->transfers.n == a->transfers.cap) {
                a->transfers.cap = a->transfers.cap
                                       ? a->transfers.cap * 2 : 256;
                a->transfers.v = (MsmTransfer *)xrealloc(
                    a->transfers.v,
                    a->transfers.cap * sizeof *a->transfers.v);
            }
            t = &a->transfers.v[a->transfers.n++];
            t->source_event_id = event_id;
            t->address = pos;
            t->vgmticks = tick;
            t->instance = addr >> 7;
            t->reg = addr & 0x7f;
            t->data = value;
            msm_chip_write(a, event_id, pos, tick, addr >> 7,
                           addr & 0x7f, value, 0);
        }
    }
    msm_supply_until(a, a->end);
    for (i = 0; i < a->decoder.issues.n; i++) {
        const PcmIssue *di = &a->decoder.issues.v[i];
        issue_push(&a->issues, di->code, di->has_event, di->event_id,
                   di->vgmticks, xstrdup(di->detail));
    }
    msm_finish(a, a->end, "source_end");
    if (a->stopped_stream_count) {
        issue_push_fmt(&a->observations, "stream_supply_while_stopped",
                       1, a->stopped_stream_first_id,
                       a->stopped_stream_first_tick,
                       "%ld derived supplies while known/assumed "
                       "stopped; last tick %llu; all supplies retained. "
                       "libvgm stop-to-play clears its FIFO; native "
                       "buffered-data behavior is unverified",
                       a->stopped_stream_count,
                       (unsigned long long)a->stopped_stream_last_tick);
    }
    if (a->stopped_direct_count) {
        issue_push_fmt(&a->observations, "direct_supply_while_stopped",
                       1, a->stopped_direct_first_id,
                       a->stopped_direct_first_tick,
                       "%ld direct B7 supplies while known/assumed "
                       "stopped; last tick %llu; all transfers "
                       "retained. libvgm stop-to-play clears its FIFO; "
                       "native buffered-data behavior is unverified",
                       a->stopped_direct_count,
                       (unsigned long long)a->stopped_direct_last_tick);
    }
    if (a->has_loop_address && !a->has_loop_tick)
        ana_issue(a, "invalid_loop_address", 0, 0, a->end,
                  xstrdup("Loop offset does not address a command "
                          "boundary"));
    if (a->has_loop_tick) {
        int inside = 0;
        for (i = 0; i < a->playbacks.n; i++)
            if (a->playbacks.v[i].start <= a->loop_tick
                && a->loop_tick < a->playbacks.v[i].end)
                inside = 1;
        if (inside)
            issue_push(&a->observations,
                       "decoder_continuation_at_song_loop", 0, 0,
                       a->loop_tick,
                       xstrdup("Song loop enters active ADPCM state; "
                               "no independent reset inferred"));
    }
    for (i = 0; i < 2; i++) {
        if (a->rep_count[i] > 1) {
            PcmIssue *first = &a->issues.v[a->rep_index[i]];
            char *detail = err_fmt("%s; %ld writes (all raw rows "
                                   "retained)", first->detail,
                                   a->rep_count[i]);
            free(first->detail);
            first->detail = detail;
        }
    }
    return 0;
}

static void msm_analysis_free(MsmAnalysis *a)
{
    size_t i, j;
    free(a->events.v);
    free(a->controls.v);
    free(a->commands.v);
    issue_free(&a->issues);
    issue_free(&a->observations);
    for (i = 0; i < a->playbacks.n; i++) {
        for (j = 0; j < a->playbacks.v[i].n_issues; j++)
            free(a->playbacks.v[i].issues[j]);
        free(a->playbacks.v[i].issues);
        free(a->playbacks.v[i].control_ids);
    }
    free(a->playbacks.v);
    for (i = 0; i < a->samples.n; i++)
        free(a->samples.v[i].bytes);
    free(a->samples.v);
    for (i = 0; i < a->blocks.n; i++)
        free(a->blocks.v[i].payload);
    free(a->blocks.v);
    free(a->transfers.v);
    free(a->stream_supplies.v);
    sd_free(&a->decoder);
    for (i = 0; i < a->active.n_issues; i++)
        free(a->active.issues[i]);
    free(a->active.issues);
    free(a->active.controls);
    free(a->active.bytes);
    free(a->active.ticks);
    memset(a, 0, sizeof *a);
}

/* ------------------------------------------------------------------ */
/* Dump (py/native_imports/msm6258.py dump()).                         */
/* ------------------------------------------------------------------ */

#include <sys/stat.h>

static void tuple_codes(char *out, size_t out_size, char **codes,
                        size_t n)
{
    size_t i, len = 0;
    len += (size_t)snprintf(out + len, out_size - len, "(");
    for (i = 0; i < n; i++)
        len += (size_t)snprintf(out + len, out_size - len, "%s'%s'",
                                i ? ", " : "", codes[i]);
    if (n == 1)
        len += (size_t)snprintf(out + len, out_size - len, ",");
    snprintf(out + len, out_size - len, ")");
}

static void tuple_ids(char *out, size_t out_size, const long *ids,
                      size_t n)
{
    size_t i, len = 0;
    len += (size_t)snprintf(out + len, out_size - len, "(");
    for (i = 0; i < n; i++)
        len += (size_t)snprintf(out + len, out_size - len, "%s%ld",
                                i ? ", " : "", ids[i]);
    if (n == 1)
        len += (size_t)snprintf(out + len, out_size - len, ",");
    snprintf(out + len, out_size - len, ")");
}

static void dump_issues_csv(const char *path, const IssueVec *vec)
{
    FILE *fp = fopen(path, "wb");
    size_t i;
    if (!fp)
        return;
    csvw_field(fp, "code", 1);
    csvw_field(fp, "source_event_id", 0);
    csvw_field(fp, "vgmticks", 0);
    csvw_field(fp, "detail", 0);
    csvw_endl(fp);
    for (i = 0; i < vec->n; i++) {
        const PcmIssue *it = &vec->v[i];
        csvw_field(fp, it->code, 1);
        if (it->has_event)
            csvw_int(fp, it->event_id, 0);
        else
            csvw_field(fp, "", 0);
        csvw_int(fp, (long long)it->vgmticks, 0);
        csvw_field(fp, it->detail, 0);
        csvw_endl(fp);
    }
    fclose(fp);
}

static JVal *issues_json(const IssueVec *vec)
{
    JVal *arr = jv_array();
    size_t i;
    for (i = 0; i < vec->n; i++) {
        const PcmIssue *it = &vec->v[i];
        JVal *obj = jv_object();
        jv_set(obj, "code", jv_string(it->code));
        jv_set(obj, "source_event_id",
               it->has_event ? jv_int(it->event_id) : jv_null());
        jv_set(obj, "vgmticks", jv_int((long long)it->vgmticks));
        jv_set(obj, "detail", jv_string(it->detail));
        jv_push(arr, obj);
    }
    return arr;
}

static void join_name(char *path, size_t path_size, const char *outdir,
                      const char *stem, const char *suffix)
{
    char name[4200];
    snprintf(name, sizeof name, "%s%s", stem, suffix);
    csvw_join(path, path_size, outdir, name);
}

static int msm_dump_files(const MsmAnalysis *a, const char *outdir,
                          const char *stem)
{
    char path[4400], buf[512];
    FILE *fp;
    size_t i;
    int k;

    /* pcm_timing.csv */
    join_name(path, sizeof path, outdir, stem, ".native.pcm_timing.csv");
    fp = fopen(path, "wb");
    if (!fp)
        return -1;
    csvw_field(fp, "event_id", 1);
    csvw_field(fp, "address", 0);
    csvw_field(fp, "command", 0);
    csvw_field(fp, "vgmticks", 0);
    csvw_field(fp, "wait_samples", 0);
    csvw_field(fp, "source_event_id", 0);
    csvw_field(fp, "loop_iteration", 0);
    csvw_field(fp, "original_vgmticks", 0);
    csvw_endl(fp);
    for (i = 0; i < a->events.n; i++) {
        const TmEvent *e = &a->events.v[i];
        csvw_int(fp, (long long)i, 1);
        csvw_int(fp, (long long)e->address, 0);
        csvw_int(fp, e->command, 0);
        csvw_int(fp, (long long)e->vgmticks, 0);
        csvw_int(fp, (long long)e->wait, 0);
        csvw_int(fp, (long long)i, 0);
        csvw_int(fp, 0, 0);
        csvw_int(fp, (long long)e->vgmticks, 0);
        csvw_endl(fp);
    }
    fclose(fp);

    /* pcm_raw.csv */
    join_name(path, sizeof path, outdir, stem, ".native.pcm_raw.csv");
    fp = fopen(path, "wb");
    if (!fp)
        return -1;
    csvw_field(fp, "source_event_id", 1);
    csvw_field(fp, "address", 0);
    csvw_field(fp, "vgmticks", 0);
    csvw_field(fp, "chip_instance", 0);
    csvw_field(fp, "register", 0);
    csvw_field(fp, "data", 0);
    csvw_endl(fp);
    for (i = 0; i < a->transfers.n; i++) {
        const MsmTransfer *t = &a->transfers.v[i];
        csvw_int(fp, t->source_event_id, 1);
        csvw_int(fp, (long long)t->address, 0);
        csvw_int(fp, (long long)t->vgmticks, 0);
        csvw_int(fp, t->instance, 0);
        csvw_int(fp, t->reg, 0);
        csvw_int(fp, t->data, 0);
        csvw_endl(fp);
    }
    fclose(fp);

    /* pcm_commands.csv (operands as one hex string) */
    join_name(path, sizeof path, outdir, stem,
              ".native.pcm_commands.csv");
    fp = fopen(path, "wb");
    if (!fp)
        return -1;
    csvw_field(fp, "source_event_id", 1);
    csvw_field(fp, "address", 0);
    csvw_field(fp, "vgmticks", 0);
    csvw_field(fp, "command", 0);
    csvw_field(fp, "operands", 0);
    csvw_endl(fp);
    for (i = 0; i < a->commands.n; i++) {
        const MsmRawCommand *c = &a->commands.v[i];
        char hex[24];
        int j;
        for (j = 0; j < c->n_operands; j++)
            snprintf(hex + 2 * j, 3, "%02x", c->operands[j]);
        hex[2 * c->n_operands] = 0;
        csvw_int(fp, c->source_event_id, 1);
        csvw_int(fp, (long long)c->address, 0);
        csvw_int(fp, (long long)c->vgmticks, 0);
        csvw_int(fp, c->command, 0);
        csvw_field(fp, hex, 0);
        csvw_endl(fp);
    }
    fclose(fp);

    /* pcm_state.csv */
    join_name(path, sizeof path, outdir, stem, ".native.pcm_state.csv");
    fp = fopen(path, "wb");
    if (!fp)
        return -1;
    csvw_field(fp, "source_event_id", 1);
    csvw_field(fp, "address", 0);
    csvw_field(fp, "vgmticks", 0);
    csvw_field(fp, "register", 0);
    csvw_field(fp, "data", 0);
    csvw_field(fp, "clock_hz", 0);
    csvw_field(fp, "divider", 0);
    csvw_field(fp, "pan", 0);
    csvw_field(fp, "playing", 0);
    csvw_field(fp, "reset_observed", 0);
    csvw_field(fp, "decoder_reset_known", 0);
    csvw_endl(fp);
    for (i = 0; i < a->controls.n; i++) {
        const MsmControl *c = &a->controls.v[i];
        csvw_int(fp, c->source_event_id, 1);
        csvw_int(fp, (long long)c->address, 0);
        csvw_int(fp, (long long)c->vgmticks, 0);
        csvw_int(fp, c->reg, 0);
        csvw_int(fp, c->data, 0);
        csvw_int(fp, c->clock_hz, 0);
        csvw_int(fp, c->divider, 0);
        csvw_int(fp, c->pan, 0);
        csvw_field(fp, c->playing ? "True" : "False", 0);
        csvw_field(fp, c->reset_observed ? "True" : "False", 0);
        csvw_field(fp, c->decoder_reset_known ? "True" : "False", 0);
        csvw_endl(fp);
    }
    fclose(fp);

    /* pcm_segments.csv */
    join_name(path, sizeof path, outdir, stem,
              ".native.pcm_segments.csv");
    fp = fopen(path, "wb");
    if (!fp)
        return -1;
    {
        static const char *const cols[] = {
            "playback_id", "chip_instance", "sample_id",
            "start_vgmticks", "end_vgmticks",
            "first_source_event_id", "last_source_event_id",
            "transfer_start", "transfer_end", "supplied_bytes",
            "clock_hz", "divider", "rate_num", "rate_den", "pan",
            "reset_observed", "decoder_reset_known", "reset_origin",
            "termination", "delivery_cadence_compatible",
            "independently_playable", "nominal_nibbles",
            "consumed_nibbles", "issues", "control_event_ids",
            "stream_transfer_start", "stream_transfer_end",
            "delivery_max_error_vgmticks", "unfed_tail_vgmticks"
        };
        for (k = 0; k < 29; k++)
            csvw_field(fp, cols[k], k == 0);
    }
    csvw_endl(fp);
    for (i = 0; i < a->playbacks.n; i++) {
        const MsmPlayback *p = &a->playbacks.v[i];
        csvw_int(fp, p->playback_id, 1);
        csvw_int(fp, 0, 0);
        if (p->has_sample)
            csvw_int(fp, p->sample_id, 0);
        else
            csvw_field(fp, "", 0);
        csvw_int(fp, (long long)p->start, 0);
        csvw_int(fp, (long long)p->end, 0);
        csvw_int(fp, p->first_id, 0);
        csvw_int(fp, p->last_id, 0);
        csvw_int(fp, p->transfer_start, 0);
        csvw_int(fp, p->transfer_end, 0);
        csvw_int(fp, p->supplied, 0);
        csvw_int(fp, p->clock_hz, 0);
        csvw_int(fp, p->divider, 0);
        csvw_int(fp, p->rate_num, 0);
        csvw_int(fp, p->rate_den, 0);
        csvw_int(fp, p->pan, 0);
        csvw_field(fp, p->reset_observed ? "True" : "False", 0);
        csvw_field(fp, p->decoder_reset_known ? "True" : "False", 0);
        csvw_field(fp, p->reset_origin, 0);
        csvw_field(fp, p->termination, 0);
        csvw_field(fp, p->cadence ? "True" : "False", 0);
        csvw_field(fp, p->independently_playable ? "True" : "False",
                   0);
        if (p->has_nominal)
            csvw_int(fp, p->nominal, 0);
        else
            csvw_field(fp, "", 0);
        csvw_field(fp, "", 0);   /* consumed_nibbles: always None */
        {
            size_t cap = 64, j;
            char *tuple;
            for (j = 0; j < p->n_issues; j++)
                cap += strlen(p->issues[j]) + 4;
            tuple = (char *)xmalloc(cap);
            tuple_codes(tuple, cap, p->issues, p->n_issues);
            csvw_field(fp, tuple, 0);
            free(tuple);
            cap = p->n_control_ids * 16 + 4;
            tuple = (char *)xmalloc(cap);
            tuple_ids(tuple, cap, p->control_ids, p->n_control_ids);
            csvw_field(fp, tuple, 0);
            free(tuple);
        }
        csvw_int(fp, p->stream_start, 0);
        csvw_int(fp, p->stream_end, 0);
        if (p->has_maxerr)
            csvw_double(fp, p->maxerr, 0);
        else
            csvw_field(fp, "", 0);
        if (p->has_tail)
            csvw_double(fp, p->tail, 0);
        else
            csvw_field(fp, "", 0);
        csvw_endl(fp);
    }
    fclose(fp);

    /* pcm_issues.csv / pcm_observations.csv */
    join_name(path, sizeof path, outdir, stem, ".native.pcm_issues.csv");
    dump_issues_csv(path, &a->issues);
    join_name(path, sizeof path, outdir, stem,
              ".native.pcm_observations.csv");
    dump_issues_csv(path, &a->observations);

    /* pcm_stream_supplies.csv */
    join_name(path, sizeof path, outdir, stem,
              ".native.pcm_stream_supplies.csv");
    fp = fopen(path, "wb");
    if (!fp)
        return -1;
    csvw_field(fp, "transfer_id", 1);
    csvw_field(fp, "source_event_id", 0);
    csvw_field(fp, "address", 0);
    csvw_field(fp, "vgmticks", 0);
    csvw_field(fp, "stream_id", 0);
    csvw_field(fp, "chip_instance", 0);
    csvw_field(fp, "register", 0);
    csvw_field(fp, "data", 0);
    csvw_field(fp, "bank_id", 0);
    csvw_field(fp, "block_id", 0);
    csvw_field(fp, "bank_offset", 0);
    csvw_field(fp, "byte_index", 0);
    csvw_endl(fp);
    for (i = 0; i < a->stream_supplies.n; i++) {
        const SdSupply *s = &a->stream_supplies.v[i];
        csvw_int(fp, s->transfer_id, 1);
        csvw_int(fp, s->source_event_id, 0);
        csvw_int(fp, (long long)s->address, 0);
        csvw_int(fp, (long long)s->vgmticks, 0);
        csvw_int(fp, s->stream_id, 0);
        csvw_int(fp, s->instance, 0);
        csvw_int(fp, s->reg, 0);
        csvw_int(fp, s->data, 0);
        csvw_int(fp, s->bank_id, 0);
        csvw_int(fp, s->block_id, 0);
        csvw_int(fp, s->bank_offset, 0);
        csvw_int(fp, s->byte_index, 0);
        csvw_endl(fp);
    }
    fclose(fp);

    /* pcm_stream_controls.csv */
    join_name(path, sizeof path, outdir, stem,
              ".native.pcm_stream_controls.csv");
    fp = fopen(path, "wb");
    if (!fp)
        return -1;
    csvw_field(fp, "source_event_id", 1);
    csvw_field(fp, "address", 0);
    csvw_field(fp, "vgmticks", 0);
    csvw_field(fp, "command", 0);
    csvw_field(fp, "stream_id", 0);
    csvw_field(fp, "chip_instance", 0);
    csvw_field(fp, "register", 0);
    csvw_field(fp, "bank_id", 0);
    csvw_field(fp, "step_size", 0);
    csvw_field(fp, "step_base", 0);
    csvw_field(fp, "frequency_hz", 0);
    csvw_field(fp, "running", 0);
    csvw_field(fp, "start_offset", 0);
    csvw_field(fp, "command_count", 0);
    csvw_endl(fp);
    for (i = 0; i < a->decoder.controls.n; i++) {
        const SdControl *c = &a->decoder.controls.v[i];
        csvw_int(fp, c->source_event_id, 1);
        csvw_int(fp, (long long)c->address, 0);
        csvw_int(fp, (long long)c->vgmticks, 0);
        csvw_int(fp, c->command, 0);
        csvw_int(fp, c->stream_id, 0);
        if (c->has_instance)
            csvw_int(fp, c->instance, 0);
        else
            csvw_field(fp, "", 0);
        if (c->has_reg)
            csvw_int(fp, c->reg, 0);
        else
            csvw_field(fp, "", 0);
        if (c->has_bank)
            csvw_int(fp, c->bank, 0);
        else
            csvw_field(fp, "", 0);
        if (c->has_step)
            csvw_int(fp, c->step, 0);
        else
            csvw_field(fp, "", 0);
        if (c->has_base)
            csvw_int(fp, c->base, 0);
        else
            csvw_field(fp, "", 0);
        if (c->has_freq)
            csvw_int(fp, c->frequency, 0);
        else
            csvw_field(fp, "", 0);
        csvw_field(fp, c->running ? "True" : "False", 0);
        if (c->has_offset)
            csvw_int(fp, c->offset, 0);
        else
            csvw_field(fp, "", 0);
        if (c->has_count)
            csvw_int(fp, c->count, 0);
        else
            csvw_field(fp, "", 0);
        csvw_endl(fp);
    }
    fclose(fp);

    /* sample payloads + pcm_samples.csv */
    join_name(path, sizeof path, outdir, stem, ".native.pcm_samples");
    mkdir(path, 0777);
    for (i = 0; i < a->samples.n; i++) {
        const MsmSample *s = &a->samples.v[i];
        snprintf(buf, sizeof buf, ".native.pcm_samples/sample_%04ld"
                                  ".adpcm", s->sample_id);
        join_name(path, sizeof path, outdir, stem, buf);
        fp = fopen(path, "wb");
        if (fp) {
            if (s->len)
                fwrite(s->bytes, 1, s->len, fp);
            fclose(fp);
        }
    }
    join_name(path, sizeof path, outdir, stem,
              ".native.pcm_samples.csv");
    fp = fopen(path, "wb");
    if (!fp)
        return -1;
    csvw_field(fp, "sample_id", 1);
    csvw_field(fp, "codec", 0);
    csvw_field(fp, "byte_length", 0);
    csvw_field(fp, "sha256", 0);
    csvw_field(fp, "filename", 0);
    csvw_endl(fp);
    for (i = 0; i < a->samples.n; i++) {
        const MsmSample *s = &a->samples.v[i];
        csvw_int(fp, s->sample_id, 1);
        csvw_field(fp, s->adpcm4 ? "msm6258-adpcm4-low-first"
                                 : "msm6258-adpcm3", 0);
        csvw_int(fp, (long long)s->len, 0);
        csvw_field(fp, s->sha256, 0);
        snprintf(buf, sizeof buf, "%s.native.pcm_samples/sample_%04ld"
                                  ".adpcm", stem, s->sample_id);
        csvw_field(fp, buf, 0);
        csvw_endl(fp);
    }
    fclose(fp);

    /* block payloads + pcm_blocks.csv */
    if (a->blocks.n) {
        join_name(path, sizeof path, outdir, stem, ".native.pcm_blocks");
        mkdir(path, 0777);
        for (i = 0; i < a->blocks.n; i++) {
            const MsmBlock *b = &a->blocks.v[i];
            snprintf(buf, sizeof buf,
                     ".native.pcm_blocks/block_%04ld_%02x.bin",
                     b->block_id, (unsigned)b->block_type);
            join_name(path, sizeof path, outdir, stem, buf);
            fp = fopen(path, "wb");
            if (fp) {
                if (b->payload_len)
                    fwrite(b->payload, 1, b->payload_len, fp);
                fclose(fp);
            }
        }
    }
    join_name(path, sizeof path, outdir, stem, ".native.pcm_blocks.csv");
    fp = fopen(path, "wb");
    if (!fp)
        return -1;
    csvw_field(fp, "block_id", 1);
    csvw_field(fp, "block_type", 0);
    csvw_field(fp, "bank_offset", 0);
    csvw_field(fp, "source_event_id", 0);
    csvw_field(fp, "address", 0);
    csvw_field(fp, "vgmticks", 0);
    csvw_field(fp, "byte_length", 0);
    csvw_field(fp, "filename", 0);
    csvw_endl(fp);
    for (i = 0; i < a->blocks.n; i++) {
        const MsmBlock *b = &a->blocks.v[i];
        csvw_int(fp, b->block_id, 1);
        csvw_int(fp, b->block_type, 0);
        if (b->has_bank_offset)
            csvw_int(fp, b->bank_offset, 0);
        else
            csvw_field(fp, "", 0);
        csvw_int(fp, b->source_event_id, 0);
        csvw_int(fp, (long long)b->address, 0);
        csvw_int(fp, (long long)b->vgmticks, 0);
        csvw_int(fp, (long long)b->payload_len, 0);
        snprintf(buf, sizeof buf,
                 "%s.native.pcm_blocks/block_%04ld_%02x.bin", stem,
                 b->block_id, (unsigned)b->block_type);
        csvw_field(fp, buf, 0);
        csvw_endl(fp);
    }
    fclose(fp);

    /* pcm_source.json */
    {
        JVal *root = jv_object();
        jv_set(root, "source_end_vgmticks",
               jv_int((long long)a->end));
        jv_set(root, "clock_hz", jv_int(a->clock));
        jv_set(root, "options", jv_int(a->options));
        jv_set(root, "initialization", jv_string("reset"));
        jv_set(root, "source_loop_vgmticks",
               a->has_loop_tick ? jv_int((long long)a->loop_tick)
                                : jv_null());
        jv_set(root, "loop_count", jv_int(1));
        jv_set(root, "consumption_origin",
               jv_string("unknown_not_emulated"));
        jv_set(root, "cadence_tolerance_vgmticks", jv_int(1));
        jv_set(root, "stream_scheduling_model",
               jv_string(STREAM_SCHEDULING_MODEL));
        jv_set(root, "stream_reference_revision",
               jv_string(STREAM_REFERENCE_REVISION));
        jv_set(root, "register_interpretation_profile",
               jv_string("libvgm-msm6258-pan-low2-unmapped17"));
        jv_set(root, "register_reference_revision",
               jv_string(STREAM_REFERENCE_REVISION));
        jv_set(root, "codec_flag_profile",
               jv_string("libvgm-bit2-set-is-adpcm4"));
        jv_set(root, "stream_transfer_count",
               jv_int((long long)a->stream_supplies.n));
        jv_set(root, "transfer_count",
               jv_int((long long)a->transfers.n));
        jv_set(root, "sample_count", jv_int((long long)a->samples.n));
        jv_set(root, "playback_count",
               jv_int((long long)a->playbacks.n));
        jv_set(root, "issues", issues_json(&a->issues));
        jv_set(root, "observations", issues_json(&a->observations));
        join_name(path, sizeof path, outdir, stem,
                  ".native.pcm_source.json");
        jv_write_file(path, root);
        jv_free(root);
    }
    return 0;
}

int natmsm6258_dump(const uint8_t *raw, size_t size,
                    const NatDiag *diag, const char *outdir,
                    const char *stem, JVal *issues, char **err)
{
    MsmAnalysis a;
    (void)diag;
    if (msm_analyze_full(raw, size, &a, err) != 0)
        return -1;
    msm_dump_files(&a, outdir, stem);
    if (a.issues.n)
        jv_set(issues, "msm6258", issues_json(&a.issues));
    msm_analysis_free(&a);
    return 0;
}

static void facts_fill(NatMsmFacts *out, const IssueVec *vec)
{
    size_t i;
    out->v = NULL;
    out->n = out->cap = 0;
    for (i = 0; i < vec->n; i++) {
        NatMsmFact *f;
        if (out->n == out->cap) {
            out->cap = out->cap ? out->cap * 2 : 16;
            out->v = (NatMsmFact *)xrealloc(out->v,
                                            out->cap * sizeof *out->v);
        }
        f = &out->v[out->n++];
        f->code = xstrdup(vec->v[i].code);
        f->has_event = vec->v[i].has_event;
        f->event_id = vec->v[i].event_id;
        f->vgmticks = vec->v[i].vgmticks;
    }
}

int natmsm6258_facts(const uint8_t *raw, size_t size,
                     NatMsmFacts *issues, NatMsmFacts *observations)
{
    MsmAnalysis a;
    char *err = NULL;
    if (msm_analyze_full(raw, size, &a, &err) != 0) {
        free(err);
        return -1;
    }
    facts_fill(issues, &a.issues);
    facts_fill(observations, &a.observations);
    msm_analysis_free(&a);
    return 0;
}

void natmsm6258_facts_free(NatMsmFacts *facts)
{
    size_t i;
    for (i = 0; i < facts->n; i++)
        free(facts->v[i].code);
    free(facts->v);
    facts->v = NULL;
    facts->n = facts->cap = 0;
}
