/* gzload.c - see gzload.h.
 *
 * The inflate below follows RFC 1951 directly: a bit reader, the
 * canonical Huffman decoding walk (counts per code length, then
 * symbols in order), and the fixed length/distance tables of
 * section 3.2.6.  The output buffer doubles as the back-reference
 * window; a distance may not reach before the start of the
 * current member's output, because each gzip member is an
 * independent DEFLATE stream. */

#include "gzload.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------------ */
/* CRC32 (the gzip polynomial, reflected)                              */

static uint32_t crc_table[256];
static int crc_table_ready = 0;

static void crc_table_build(void)
{
    uint32_t n, k, c;
    for (n = 0; n < 256; n++) {
        c = n;
        for (k = 0; k < 8; k++)
            c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
        crc_table[n] = c;
    }
    crc_table_ready = 1;
}

static uint32_t gz_crc32(uint32_t crc, const uint8_t *buf, size_t len)
{
    size_t i;
    if (!crc_table_ready)
        crc_table_build();
    crc ^= 0xFFFFFFFFu;
    for (i = 0; i < len; i++)
        crc = crc_table[(crc ^ buf[i]) & 0xFF] ^ (crc >> 8);
    return crc ^ 0xFFFFFFFFu;
}

/* ------------------------------------------------------------------ */
/* Growable output buffer                                              */

typedef struct {
    uint8_t *buf;
    size_t len;
    size_t cap;
} OutBuf;

static int out_reserve(OutBuf *o, size_t extra)
{
    size_t need, cap;
    uint8_t *nb;
    if (extra > (size_t)-1 - o->len)
        return -1;
    need = o->len + extra;
    if (need <= o->cap)
        return 0;
    cap = o->cap ? o->cap : 65536;
    while (cap < need) {
        if (cap > (size_t)-1 / 2) {
            cap = need;
            break;
        }
        cap *= 2;
    }
    nb = (uint8_t *)realloc(o->buf, cap);
    if (!nb)
        return -1;
    o->buf = nb;
    o->cap = cap;
    return 0;
}

static int out_byte(OutBuf *o, uint8_t b)
{
    if (out_reserve(o, 1) != 0)
        return -1;
    o->buf[o->len++] = b;
    return 0;
}

/* ------------------------------------------------------------------ */
/* Bit reader over the compressed member                               */

typedef struct {
    const uint8_t *next; /* next unread input byte */
    size_t left;         /* bytes remaining */
    uint32_t bitbuf;     /* pending bits, LSB first */
    int bitcnt;          /* number of pending bits (0..7 after refill) */
} Bits;

static int bits_need(Bits *b, int n, uint32_t *out)
{
    uint32_t v;
    while (b->bitcnt < n) {
        if (b->left == 0)
            return -1;
        b->bitbuf |= (uint32_t)(*b->next++) << b->bitcnt;
        b->left--;
        b->bitcnt += 8;
    }
    v = b->bitbuf & ((n == 32) ? 0xFFFFFFFFu : ((1u << n) - 1u));
    b->bitbuf >>= n;
    b->bitcnt -= n;
    *out = v;
    return 0;
}

/* Drop the partial byte, for stored blocks and the trailer. */
static void bits_align(Bits *b)
{
    b->bitbuf = 0;
    b->bitcnt = 0;
}

/* ------------------------------------------------------------------ */
/* Huffman decoding (canonical codes, RFC 1951 section 3.2.2)          */

#define MAXBITS 15

typedef struct {
    uint16_t count[MAXBITS + 1]; /* number of codes of each length */
    const uint16_t *symbol;      /* symbols in canonical order */
} Huff;

/* Validate a code-length set and build the counts.  Mirrors the
 * checks in zlib's puff: over-subscribed sets are an error, and an
 * incomplete set is an error except for the single-code and empty
 * cases handled by the caller-visible return value:
 *   0 complete, 1 incomplete with exactly one used code length,
 *   2 empty (no codes), -1 over-subscribed / otherwise invalid. */
static int huff_build(Huff *h, const uint8_t *lengths, int n)
{
    int len, left = 1, used = 0, max = 0;
    memset(h->count, 0, sizeof h->count);
    for (len = 0; len < n; len++) {
        if (lengths[len] > MAXBITS)
            return -1;
        h->count[lengths[len]]++;
        if (lengths[len] != 0) {
            used++;
            if (lengths[len] > max)
                max = lengths[len];
        }
    }
    if (h->count[0] == (uint16_t)n)
        return 2;
    for (len = 1; len <= MAXBITS; len++) {
        left <<= 1;
        left -= h->count[len];
        if (left < 0)
            return -1;
    }
    if (left > 0) {
        /* Incomplete: acceptable only when a single symbol uses a
         * single length (the DEFLATE distance-code corner case);
         * the end-of-block code cases are checked by the caller. */
        if (used == 1 && h->count[max] == 1)
            return 1;
        return -1;
    }
    return 0;
}

/* Lay out the symbols in canonical order.  `symbols` must have
 * room for n entries; entries with length 0 are skipped. */
static void huff_symbols(Huff *h, const uint8_t *lengths, int n,
                         uint16_t *symbols)
{
    int offs[MAXBITS + 1];
    int len, i;
    offs[1] = 0;
    for (len = 1; len < MAXBITS; len++)
        offs[len + 1] = offs[len] + h->count[len];
    for (i = 0; i < n; i++)
        if (lengths[i] != 0)
            symbols[offs[lengths[i]]++] = (uint16_t)i;
    h->symbol = symbols;
}

/* Decode one symbol.  Returns the symbol, or -1 on bad input. */
static int huff_decode(Bits *b, const Huff *h)
{
    int len, code = 0, first = 0, index = 0;
    for (len = 1; len <= MAXBITS; len++) {
        uint32_t bit;
        if (bits_need(b, 1, &bit) != 0)
            return -1;
        code |= (int)bit;
        if (code - h->count[len] < first)
            return h->symbol[index + (code - first)];
        index += h->count[len];
        first += h->count[len];
        first <<= 1;
        code <<= 1;
    }
    return -1;
}

/* ------------------------------------------------------------------ */
/* DEFLATE block decoding                                              */

static const uint16_t length_base[29] = {
    3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31,
    35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
static const uint8_t length_extra[29] = {
    0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2,
    3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
static const uint16_t dist_base[30] = {
    1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193,
    257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145,
    8193, 12289, 16385, 24577};
static const uint8_t dist_extra[30] = {
    0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6,
    7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};

/* One compressed block (fixed or dynamic tables already built).
 * member_start is the output length when this member began, the
 * bound for back-reference distances. */
static int inflate_codes(Bits *b, OutBuf *o, size_t member_start,
                         const Huff *lit, const Huff *dist)
{
    for (;;) {
        int sym = huff_decode(b, lit);
        uint32_t extra;
        if (sym < 0)
            return -1;
        if (sym < 256) {
            if (out_byte(o, (uint8_t)sym) != 0)
                return -1;
        } else if (sym == 256) {
            return 0;
        } else {
            int len, dsym;
            size_t distance, count, from;
            sym -= 257;
            if (sym >= 29)
                return -1;
            len = length_base[sym];
            if (length_extra[sym]) {
                if (bits_need(b, length_extra[sym], &extra) != 0)
                    return -1;
                len += (int)extra;
            }
            dsym = huff_decode(b, dist);
            if (dsym < 0 || dsym >= 30)
                return -1;
            distance = dist_base[dsym];
            if (dist_extra[dsym]) {
                if (bits_need(b, dist_extra[dsym], &extra) != 0)
                    return -1;
                distance += extra;
            }
            if (distance > o->len - member_start)
                return -1; /* reaches before this member's output */
            if (out_reserve(o, (size_t)len) != 0)
                return -1;
            from = o->len - distance;
            for (count = 0; count < (size_t)len; count++) {
                o->buf[o->len] = o->buf[from + count];
                o->len++;
            }
        }
    }
}

static int inflate_stored(Bits *b, OutBuf *o)
{
    uint32_t len, nlen;
    bits_align(b);
    if (b->left < 4)
        return -1;
    len = (uint32_t)b->next[0] | ((uint32_t)b->next[1] << 8);
    nlen = (uint32_t)b->next[2] | ((uint32_t)b->next[3] << 8);
    if (len != (nlen ^ 0xFFFFu))
        return -1;
    b->next += 4;
    b->left -= 4;
    if (b->left < len)
        return -1;
    if (out_reserve(o, len) != 0)
        return -1;
    memcpy(o->buf + o->len, b->next, len);
    o->len += len;
    b->next += len;
    b->left -= len;
    return 0;
}

static int inflate_fixed(Bits *b, OutBuf *o, size_t member_start)
{
    uint8_t lengths[288 + 32];
    uint16_t symbols[288 + 32];
    Huff lit, dist;
    int i;
    for (i = 0; i < 144; i++) lengths[i] = 8;
    for (; i < 256; i++) lengths[i] = 9;
    for (; i < 280; i++) lengths[i] = 7;
    for (; i < 288; i++) lengths[i] = 8;
    if (huff_build(&lit, lengths, 288) != 0)
        return -1;
    huff_symbols(&lit, lengths, 288, symbols);
    for (i = 0; i < 32; i++) lengths[i] = 5;
    if (huff_build(&dist, lengths, 32) != 0)
        return -1;
    /* The distance table shares the tail of the symbol array. */
    huff_symbols(&dist, lengths, 32, symbols + 288);
    return inflate_codes(b, o, member_start, &lit, &dist);
}

/* Order in which dynamic code-length code lengths arrive. */
static const uint8_t dyn_order[19] = {
    16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};

static int inflate_dynamic(Bits *b, OutBuf *o, size_t member_start)
{
    uint8_t lengths[288 + 32];
    uint16_t symbols[288 + 32];
    Huff lit, dist, codeh;
    uint32_t v;
    int hlit, hdist, hclen, i, rc;

    if (bits_need(b, 5, &v) != 0) return -1;
    hlit = (int)v + 257;
    if (bits_need(b, 5, &v) != 0) return -1;
    hdist = (int)v + 1;
    if (bits_need(b, 4, &v) != 0) return -1;
    hclen = (int)v + 4;
    if (hlit > 288 || hdist > 32)
        return -1;
    memset(lengths, 0, sizeof lengths);
    for (i = 0; i < hclen; i++) {
        if (bits_need(b, 3, &v) != 0)
            return -1;
        lengths[dyn_order[i]] = (uint8_t)v;
    }
    rc = huff_build(&codeh, lengths, 19);
    if (rc < 0 || rc == 2)
        return -1;
    huff_symbols(&codeh, lengths, 19, symbols);

    i = 0;
    while (i < hlit + hdist) {
        int sym = huff_decode(b, &codeh);
        if (sym < 0)
            return -1;
        if (sym < 16) {
            lengths[i++] = (uint8_t)sym;
        } else if (sym == 16) {
            uint8_t prev;
            int repeat;
            if (i == 0)
                return -1;
            prev = lengths[i - 1];
            if (bits_need(b, 2, &v) != 0) return -1;
            repeat = 3 + (int)v;
            if (i + repeat > hlit + hdist)
                return -1;
            while (repeat-- > 0)
                lengths[i++] = prev;
        } else {
            int repeat = (sym == 17) ? 3 : 11;
            if (bits_need(b, sym == 17 ? 3 : 7, &v) != 0) return -1;
            repeat += (int)v;
            if (i + repeat > hlit + hdist)
                return -1;
            while (repeat-- > 0)
                lengths[i++] = 0;
        }
    }
    /* The end-of-block code must be present. */
    if (lengths[256] == 0)
        return -1;
    rc = huff_build(&lit, lengths, hlit);
    if (rc < 0 || rc == 2)
        return -1;
    huff_symbols(&lit, lengths, hlit, symbols);
    rc = huff_build(&dist, lengths + hlit, hdist);
    if (rc == 2) {
        /* No distance codes at all: valid only if the block never
         * uses a back-reference, which inflate_codes cannot know in
         * advance; give it an empty table so any use fails. */
        memset(&dist, 0, sizeof dist);
        dist.symbol = symbols + 288;
    } else if (rc < 0) {
        return -1;
    } else {
        huff_symbols(&dist, lengths + hlit, hdist, symbols + 288);
    }
    return inflate_codes(b, o, member_start, &lit, &dist);
}

/* ------------------------------------------------------------------ */
/* gzip member handling                                                */

static uint32_t read_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static int fail(char *errbuf, size_t errbuf_size, const char *msg)
{
    if (errbuf && errbuf_size)
        snprintf(errbuf, errbuf_size, "gzip: %s", msg);
    return -1;
}

/* One member starting at *pos; advances *pos past the trailer. */
static int gz_member(const uint8_t *src, size_t src_len, size_t *pos,
                     OutBuf *o, char *errbuf, size_t errbuf_size)
{
    size_t p = *pos;
    size_t header_start = p;
    size_t member_start = o->len;
    uint8_t flg;
    Bits b;
    int last = 0;

    if (src_len - p < 10)
        return fail(errbuf, errbuf_size, "truncated header");
    if (src[p] != 0x1F || src[p + 1] != 0x8B)
        return fail(errbuf, errbuf_size, "bad magic");
    if (src[p + 2] != 8)
        return fail(errbuf, errbuf_size, "unknown compression method");
    flg = src[p + 3];
    if (flg & 0xE0)
        return fail(errbuf, errbuf_size, "reserved header flags set");
    p += 10; /* magic, method, flags, mtime, xfl, os */
    if (flg & 0x04) { /* FEXTRA */
        size_t xlen;
        if (src_len - p < 2)
            return fail(errbuf, errbuf_size, "truncated FEXTRA");
        xlen = (size_t)src[p] | ((size_t)src[p + 1] << 8);
        p += 2;
        if (src_len - p < xlen)
            return fail(errbuf, errbuf_size, "truncated FEXTRA");
        p += xlen;
    }
    if (flg & 0x08) { /* FNAME */
        while (p < src_len && src[p] != 0)
            p++;
        if (p >= src_len)
            return fail(errbuf, errbuf_size, "truncated FNAME");
        p++;
    }
    if (flg & 0x10) { /* FCOMMENT */
        while (p < src_len && src[p] != 0)
            p++;
        if (p >= src_len)
            return fail(errbuf, errbuf_size, "truncated FCOMMENT");
        p++;
    }
    if (flg & 0x02) { /* FHCRC: low 16 bits of the header CRC32 */
        uint32_t hcrc;
        if (src_len - p < 2)
            return fail(errbuf, errbuf_size, "truncated FHCRC");
        hcrc = gz_crc32(0, src + header_start, p - header_start);
        if ((uint16_t)(hcrc & 0xFFFF) !=
            (uint16_t)(src[p] | (src[p + 1] << 8)))
            return fail(errbuf, errbuf_size, "header CRC mismatch");
        p += 2;
    }

    b.next = src + p;
    b.left = src_len - p;
    b.bitbuf = 0;
    b.bitcnt = 0;
    while (!last) {
        uint32_t v;
        int rc;
        if (bits_need(&b, 1, &v) != 0)
            return fail(errbuf, errbuf_size, "truncated stream");
        last = (int)v;
        if (bits_need(&b, 2, &v) != 0)
            return fail(errbuf, errbuf_size, "truncated stream");
        switch (v) {
        case 0: rc = inflate_stored(&b, o); break;
        case 1: rc = inflate_fixed(&b, o, member_start); break;
        case 2: rc = inflate_dynamic(&b, o, member_start); break;
        default:
            return fail(errbuf, errbuf_size, "invalid block type");
        }
        if (rc != 0)
            return fail(errbuf, errbuf_size,
                        "corrupt DEFLATE stream (bad code, distance "
                        "or length)");
    }
    bits_align(&b);
    p = src_len - b.left;
    if (src_len - p < 8)
        return fail(errbuf, errbuf_size, "truncated trailer");
    {
        uint32_t want_crc = read_le32(src + p);
        uint32_t want_size = read_le32(src + p + 4);
        uint32_t got_crc = gz_crc32(0, o->buf + member_start,
                                    o->len - member_start);
        if (got_crc != want_crc)
            return fail(errbuf, errbuf_size, "CRC mismatch");
        if ((uint32_t)((o->len - member_start) & 0xFFFFFFFFu) !=
            want_size)
            return fail(errbuf, errbuf_size, "size (ISIZE) mismatch");
    }
    *pos = p + 8;
    return 0;
}

int gz_decompress(const uint8_t *src, size_t src_len,
                  uint8_t **out_data, size_t *out_size,
                  char *errbuf, size_t errbuf_size)
{
    OutBuf o;
    size_t pos = 0;
    memset(&o, 0, sizeof o);
    if (!src || src_len == 0)
        return fail(errbuf, errbuf_size, "empty input");
    while (pos < src_len) {
        if (gz_member(src, src_len, &pos, &o,
                      errbuf, errbuf_size) != 0) {
            free(o.buf);
            return -1;
        }
    }
    if (!o.buf) {
        o.buf = (uint8_t *)malloc(1);
        if (!o.buf)
            return fail(errbuf, errbuf_size, "out of memory");
    }
    *out_data = o.buf;
    *out_size = o.len;
    return 0;
}
