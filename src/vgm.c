#include "vgm.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint16_t read_u16(const uint8_t *p)
{
    return (uint16_t)(p[0] | (p[1] << 8));
}

static uint32_t read_u32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

uint8_t *vgm_load(const char *path, size_t *out_size)
{
    FILE *fp = fopen(path, "rb");
    long len;
    uint8_t *buf;

    if (!fp)
        return NULL;
    if (fseek(fp, 0, SEEK_END) != 0) {
        fclose(fp);
        return NULL;
    }
    len = ftell(fp);
    if (len < 0) {
        fclose(fp);
        return NULL;
    }
    rewind(fp);
    buf = (uint8_t *)malloc(len > 0 ? (size_t)len : 1);
    if (!buf) {
        fclose(fp);
        return NULL;
    }
    if (len > 0 && fread(buf, 1, (size_t)len, fp) != (size_t)len) {
        free(buf);
        fclose(fp);
        return NULL;
    }
    fclose(fp);
    *out_size = (size_t)len;
    return buf;
}

int vgm_parse_header(const uint8_t *data, size_t size, VgmHeader *h)
{
    uint32_t rel = 0;

    if (size < 0x40 || memcmp(data, "Vgm ", 4) != 0)
        return -1;
    memset(h, 0, sizeof *h);
    h->eof_offset    = read_u32(data + 0x04);
    h->version       = read_u32(data + 0x08);
    h->ym2413_clock  = read_u32(data + 0x10);
    h->gd3_offset    = read_u32(data + 0x14);
    h->total_samples = read_u32(data + 0x18);
    h->loop_offset   = read_u32(data + 0x1C);
    h->loop_samples  = read_u32(data + 0x20);
    if (h->version >= 0x150) {
        rel = read_u32(data + 0x34);
        h->data_offset = rel;
    }
    h->data_start = rel ? 0x34 + (size_t)rel : 0x40;
    if (h->data_start < 0x40 || h->data_start >= size)
        return -1;
    return 0;
}

/*
 * Core stream walk, mirroring py/vgm_timing.py's command_times():
 * each command is reported with the sample count accumulated before
 * its own wait. Command lengths and error cases follow the Python
 * decoder exactly (0xE0/0xE1 are the only 5-byte commands in the
 * 0xE0 range; anything unlisted is rejected).
 */
int vgm_walk_events(const uint8_t *data, size_t size,
                    const VgmHeader *h, VgmEventFn fn, void *ctx,
                    VgmStats *st)
{
    /* Stream end: the EOF offset bounds the data, as in Python. */
    size_t end = size;
    size_t pos = h->data_start;
    uint64_t samples = 0;
    uint32_t wait62 = 735;  /* 0x62: one 60 Hz frame */
    uint32_t wait63 = 882;  /* 0x63: one 50 Hz frame */
    VgmStats local;

    if (!st)
        st = &local;
    memset(st, 0, sizeof *st);
    if (h->eof_offset) {
        size_t eof_end = (size_t)h->eof_offset + 4;
        if (eof_end < end)
            end = eof_end;
    }

    while (pos < end) {
        uint8_t cmd = data[pos];
        size_t len = 1;
        uint32_t wait = 0;

        if (cmd == 0x66) {
            if (fn)
                fn(ctx, pos, cmd, samples, data + pos);
            st->found_end = 1;
            st->total_samples = samples;
            return 0;
        } else if (cmd == 0x61) {
            len = 3;
            if (pos + len <= end)
                wait = read_u16(data + pos + 1);
        } else if (cmd == 0x62) {
            wait = wait62;
        } else if (cmd == 0x63) {
            wait = wait63;
        } else if (cmd == 0x64) {
            /* Wait override: redefines the 0x62/0x63 length. */
            len = 4;
            if (pos + len <= end) {
                uint16_t value = read_u16(data + pos + 2);
                if (data[pos + 1] == 0x62)
                    wait62 = value;
                else if (data[pos + 1] == 0x63)
                    wait63 = value;
                else {
                    st->error_offset = pos;
                    return -1;
                }
            }
        } else if (cmd == 0x67) {
            /* Data block: 0x67, 0x66, type, 32-bit size, payload. */
            len = 7;
            if (pos + len > end || data[pos + 1] != 0x66) {
                st->error_offset = pos;
                return -1;
            }
            len += read_u32(data + pos + 3) & 0x7FFFFFFFu;
        } else if (cmd == 0x68) {
            len = 12;  /* PCM RAM write */
        } else if (cmd >= 0x70 && cmd <= 0x7F) {
            wait = (cmd & 0x0F) + 1;
        } else if (cmd >= 0x80 && cmd <= 0x8F) {
            /* YM2612 DAC write fed from the data bank (no operand
             * byte in the stream), then a short wait. */
            wait = cmd & 0x0F;
        } else if (cmd == 0x4F || cmd == 0x50 ||
                   (cmd >= 0x30 && cmd <= 0x3F)) {
            len = 2;
        } else if ((cmd >= 0x51 && cmd <= 0x5F) ||
                   (cmd >= 0xA0 && cmd <= 0xBF)) {
            len = 3;
        } else if (cmd >= 0xC0 && cmd <= 0xDF) {
            len = 4;
        } else if (cmd == 0xE0 || cmd == 0xE1) {
            len = 5;
        } else if (cmd >= 0x90 && cmd <= 0x95) {
            static const uint8_t dac_len[6] = { 5, 5, 6, 11, 2, 5 };
            len = dac_len[cmd - 0x90];
        } else {
            st->error_offset = pos;
            return -1;  /* Unsupported command, as in Python */
        }
        if (pos + len > end) {
            st->error_offset = pos;
            return -1;  /* Truncated command */
        }
        if (fn)
            fn(ctx, pos, cmd, samples, data + pos);
        samples += wait;
        pos += len;
    }
    st->error_offset = pos;
    return -1;  /* Stream ended without the 0x66 end command */
}

typedef struct {
    VgmStats *stats;
} CountCtx;

static void count_event(void *ctx, size_t offset, uint8_t cmd,
                        uint64_t vgmticks, const uint8_t *bytes)
{
    CountCtx *c = (CountCtx *)ctx;
    (void)offset;
    (void)vgmticks;
    (void)bytes;
    if (cmd == 0x51)
        c->stats->ym2413_writes++;
    else if (cmd != 0x66 && cmd != 0x61 && cmd != 0x62 && cmd != 0x63 &&
             !(cmd >= 0x70 && cmd <= 0x8F))
        c->stats->other_commands++;
}

int vgm_walk(const uint8_t *data, size_t size, const VgmHeader *h,
             VgmStats *st)
{
    CountCtx ctx;
    ctx.stats = st;
    return vgm_walk_events(data, size, h, count_event, &ctx, st);
}
