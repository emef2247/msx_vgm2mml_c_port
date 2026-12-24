#include "opll.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------------ */
/* Small growable string buffer                                        */
/* ------------------------------------------------------------------ */

typedef struct {
    char  *buf;
    size_t len;
    size_t cap;
} StrBuf;

static void sb_init(StrBuf *sb)
{
    sb->cap = 256;
    sb->len = 0;
    sb->buf = (char *)malloc(sb->cap);
    sb->buf[0] = '\0';
}

static void sb_putsn(StrBuf *sb, const char *text, size_t n)
{
    if (sb->len + n + 1 > sb->cap) {
        while (sb->len + n + 1 > sb->cap)
            sb->cap *= 2;
        sb->buf = (char *)realloc(sb->buf, sb->cap);
    }
    memcpy(sb->buf + sb->len, text, n);
    sb->len += n;
    sb->buf[sb->len] = '\0';
}

static void sb_puts(StrBuf *sb, const char *text)
{
    sb_putsn(sb, text, strlen(text));
}

static void sb_putc(StrBuf *sb, char c)
{
    sb_putsn(sb, &c, 1);
}

static void sb_put_u64(StrBuf *sb, uint64_t value)
{
    char tmp[32];
    snprintf(tmp, sizeof tmp, "%llu", (unsigned long long)value);
    sb_puts(sb, tmp);
}

/* ------------------------------------------------------------------ */
/* Python-compatible scalar formatting                                 */
/* ------------------------------------------------------------------ */

/*
 * Format a double exactly like Python's repr(): the shortest decimal
 * string that round-trips, in fixed notation for decimal exponents
 * in [-4, 16) and scientific notation outside that range, with a
 * trailing ".0" for integral fixed-notation values. The shortest
 * digit string is found by trying increasing %e precisions until
 * strtod() reproduces the value; the correctly rounded shortest
 * decimal is unique, so this matches Python's digits.
 */
static void fmt_double_abs(char *out, size_t out_size, double x)
{
    char sci[64];
    char digits[24];
    int prec, exp10, ndig, i, pos;

    if (x == 0.0) {
        snprintf(out, out_size, "0.0");
        return;
    }
    sci[0] = '\0';
    for (prec = 1; prec <= 17; prec++) {
        snprintf(sci, sizeof sci, "%.*e", prec - 1, x);
        if (strtod(sci, NULL) == x)
            break;
    }
    /* sci is "d[.ddd]e±XX": collect digits and the decimal exponent */
    {
        const char *p = sci;
        ndig = 0;
        digits[ndig++] = *p++;            /* leading digit */
        if (*p == '.') {
            p++;
            while (*p >= '0' && *p <= '9')
                digits[ndig++] = *p++;
        }
        digits[ndig] = '\0';
        exp10 = (int)strtol(p + 1, NULL, 10);  /* skip 'e' */
    }

    pos = 0;
    if (exp10 < -4 || exp10 >= 16) {
        /* Scientific: d[.ddd]e±XX, exponent at least two digits */
        out[pos++] = digits[0];
        if (ndig > 1) {
            out[pos++] = '.';
            for (i = 1; i < ndig; i++)
                out[pos++] = digits[i];
        }
        out[pos++] = 'e';
        out[pos++] = exp10 < 0 ? '-' : '+';
        {
            int ae = exp10 < 0 ? -exp10 : exp10;
            if (ae < 10)
                out[pos++] = '0';
            pos += snprintf(out + pos, out_size - (size_t)pos, "%d", ae);
        }
    } else if (exp10 >= 0) {
        /* Fixed, value >= 1: integer part has exp10+1 digits */
        int int_digits = exp10 + 1;
        for (i = 0; i < int_digits; i++)
            out[pos++] = i < ndig ? digits[i] : '0';
        if (ndig > int_digits) {
            out[pos++] = '.';
            for (i = int_digits; i < ndig; i++)
                out[pos++] = digits[i];
        } else {
            out[pos++] = '.';
            out[pos++] = '0';
        }
    } else {
        /* Fixed, value < 1: 0.00ddd */
        out[pos++] = '0';
        out[pos++] = '.';
        for (i = 0; i < -exp10 - 1; i++)
            out[pos++] = '0';
        for (i = 0; i < ndig; i++)
            out[pos++] = digits[i];
    }
    out[pos] = '\0';
    (void)out_size;
}

void opll_fmt_double(char *out, size_t out_size, double x)
{
    /* CPython repr: the sign is a prefix on the magnitude form,
     * and negative zero keeps its sign. */
    if (x < 0 || (x == 0.0 && signbit(x))) {
        char tmp[64];
        fmt_double_abs(tmp, sizeof tmp, -x);
        snprintf(out, out_size, "-%s", tmp);
        return;
    }
    fmt_double_abs(out, out_size, x);
}

/*
 * py/mml_utils.py get_ticks(): ceil(time_s * 60) with the Tcl quirk
 * that a result of 1 becomes 0. time_s is vgmticks / 44100.0, and the
 * arithmetic is done in double exactly as in Python.
 */
static long opll_ticks(uint64_t vgmticks)
{
    double t = (double)vgmticks / 44100.0;
    long ticks = (long)ceil(t * 60.0);
    if (ticks == 1)
        ticks = 0;
    return ticks;
}

static void fmt_time(char *out, size_t out_size, uint64_t vgmticks)
{
    opll_fmt_double(out, out_size, (double)vgmticks / 44100.0);
}

/* ------------------------------------------------------------------ */
/* Row list storage                                                    */
/* ------------------------------------------------------------------ */

static void rowlist_push(OpllRowList *list, char *text, int ch,
                         long ticks, uint64_t vgmticks)
{
    OpllRow *row;
    if (list->count == list->cap) {
        list->cap = list->cap ? list->cap * 2 : 64;
        list->rows = (OpllRow *)realloc(list->rows,
                                        list->cap * sizeof *list->rows);
    }
    row = &list->rows[list->count++];
    row->text = text;
    row->ch = ch;
    row->ticks = ticks;
    row->vgmticks = vgmticks;
    row->l = 0;
    row->vgmticks_end = vgmticks;
}

static void rowlist_free(OpllRowList *list)
{
    size_t i;
    for (i = 0; i < list->count; i++)
        free(list->rows[i].text);
    free(list->rows);
    list->rows = NULL;
    list->count = list->cap = 0;
}

/* ------------------------------------------------------------------ */
/* State accessors (mirroring _OpllState's helpers)                    */
/* ------------------------------------------------------------------ */

static int st_fnum9(const OpllState *s, int ch)
{
    return (s->fnum_low[ch] & 0xFF) | ((s->fnum_msb[ch] & 0x01) << 8);
}

static int st_block(const OpllState *s, int ch)
{
    return (s->key_blk[ch] >> 1) & 0x07;
}

static int st_keyon(const OpllState *s, int ch)
{
    return (s->key_blk[ch] >> 4) & 0x01;
}

static int st_sus(const OpllState *s, int ch)
{
    return (s->key_blk[ch] >> 5) & 0x01;
}

static int st_inst(const OpllState *s, int ch)
{
    return (s->inst_vol[ch] >> 4) & 0x0F;
}

/*
 * Python: `if self.rhythm_mode & ch >= 6` -- in Python the bitwise
 * & binds tighter than the comparison, so this reads
 * (rhythm_mode & ch) >= 6, which is never true for a 0/1 flag.
 * _vol() therefore always returns the low nibble. The port keeps
 * the Python behavior exactly; see docs/c_port.md.
 */
static int st_vol(const OpllState *s, int ch)
{
    return s->inst_vol[ch] & 0x0F;
}

static int st_bd_vol(const OpllState *s)  { return s->inst_vol[6] & 0x0F; }
static int st_sd_vol(const OpllState *s)  { return s->inst_vol[7] & 0x0F; }
static int st_hh_vol(const OpllState *s)  { return (s->inst_vol[7] >> 4) & 0x0F; }
static int st_tc_vol(const OpllState *s)  { return s->inst_vol[8] & 0x0F; }
static int st_tom_vol(const OpllState *s) { return (s->inst_vol[8] >> 4) & 0x0F; }

/* _decode_rhythm_bits() in py/vgm_reader.py (note: opll.py's own
 * RhythmReg numbers the instruments in the opposite bit order). */
static void decode_rhythm_bits(int regval, int *is_ryt, int *bd,
                               int *sd, int *tom, int *tc, int *hh)
{
    int bits = regval & 0x1F;
    *is_ryt = (regval >> 5) & 1;
    *bd  = (bits >> 4) & 1;
    *sd  = (bits >> 3) & 1;
    *tom = (bits >> 2) & 1;
    *tc  = (bits >> 1) & 1;
    *hh  = bits & 1;
}

/* ------------------------------------------------------------------ */
/* Row construction                                                    */
/*                                                                     */
/* Trace rows have 56 columns; the indices below follow the          */
/* _HEADER order in py/vgm_reader.py. Unset columns stay empty.        */
/* ------------------------------------------------------------------ */

#define TRACE_NCOLS 56
enum {
    COL_TYPE = 0, COL_TIME, COL_CH, COL_TICKS, COL_L, COL_FL, COL_KL,
    COL_VL, COL_BEAT_POS, COL_BEAT, COL_FB, COL_KB, COL_VB, COL_KEYON,
    COL_IS_LEGATO, COL_IS_VIBRATO, COL_IS_PORTAMENTO, COL_IS_ENVELOPE,
    COL_FNUM, COL_BLOCK, COL_INST, COL_VOL, COL_SUS, COL_SCALE,
    COL_IOI, COL_ONSET, COL_TEMPO, COL_IS_RYT, COL_R_TEMPO, COL_R_IOI,
    COL_R_MODE_IOI, COL_R_HH_IOI, COL_R_HH_MODE_IOI, COL_BDSDTOMTCHH,
    COL_BD, COL_SD, COL_TOM, COL_TC, COL_HH, COL_BD_VOL, COL_SD_VOL,
    COL_TOM_VOL, COL_TC_VOL, COL_HH_VOL, COL_FNUM_CH6, COL_VOL_CH6,
    COL_SUS_CH6, COL_BLOCK_CH6, COL_FNUM_CH7, COL_VOL_CH7, COL_SUS_CH7,
    COL_BLOCK_CH7, COL_FNUM_CH8, COL_VOL_CH8, COL_SUS_CH8, COL_BLOCK_CH8
};

/* Join fields with ',', then apply _source_row(): with vgmticks on,
 * pad to `width` fields with empties and append the sample count. */
static char *join_row(char fields[][48], int nfields, int width,
                      const OpllState *s, uint64_t vgmticks)
{
    StrBuf sb;
    int i, n = nfields;
    sb_init(&sb);
    if (s->include_vgmticks) {
        while (n < width)
            fields[n++][0] = '\0';
    }
    for (i = 0; i < n; i++) {
        if (i)
            sb_putc(&sb, ',');
        sb_puts(&sb, fields[i]);
    }
    if (s->include_vgmticks) {
        sb_putc(&sb, ',');
        sb_put_u64(&sb, vgmticks);
    }
    return sb.buf;
}

static void set_int(char fields[][48], int col, long value)
{
    snprintf(fields[col], 48, "%ld", value);
}

static void clear_fields(char fields[][48], int n)
{
    int i;
    for (i = 0; i < n; i++)
        fields[i][0] = '\0';
}

/* _row(): melody/rhythm channel state snapshot */
static void emit_state_row(OpllState *s, int ch, const char *type,
                           uint64_t vgmticks, long ticks)
{
    char f[TRACE_NCOLS + 1][48];
    int is_ryt, bd, sd, tom, tc, hh;
    char *text;

    decode_rhythm_bits(s->rhythm_reg, &is_ryt, &bd, &sd, &tom, &tc, &hh);
    clear_fields(f, TRACE_NCOLS + 1);
    snprintf(f[COL_TYPE], 48, "%s", type);
    fmt_time(f[COL_TIME], 48, vgmticks);
    set_int(f, COL_CH, ch);
    set_int(f, COL_TICKS, ticks);
    set_int(f, COL_KEYON, st_keyon(s, ch));
    set_int(f, COL_FNUM, st_fnum9(s, ch));
    set_int(f, COL_BLOCK, st_block(s, ch));
    set_int(f, COL_INST, st_inst(s, ch));
    set_int(f, COL_VOL, st_vol(s, ch));
    set_int(f, COL_SUS, st_sus(s, ch));
    set_int(f, COL_IS_RYT, is_ryt);
    text = join_row(f, TRACE_NCOLS, 57, s, vgmticks);
    rowlist_push(&s->trace, text, ch, ticks, vgmticks);
    rowlist_push(&s->log_ch[ch], strdup(text), ch, ticks, vgmticks);
}

/* _row_rhythm_vol(): rhythm channel volume snapshot (trace only) */
static void emit_rhythm_vol_row(OpllState *s, int ch, const char *type,
                                uint64_t vgmticks, long ticks)
{
    char f[TRACE_NCOLS + 1][48];
    int is_ryt, bd, sd, tom, tc, hh;
    char *text;

    decode_rhythm_bits(s->rhythm_reg, &is_ryt, &bd, &sd, &tom, &tc, &hh);
    clear_fields(f, TRACE_NCOLS + 1);
    snprintf(f[COL_TYPE], 48, "%s", type);
    fmt_time(f[COL_TIME], 48, vgmticks);
    set_int(f, COL_CH, ch);
    set_int(f, COL_TICKS, ticks);
    set_int(f, COL_IS_RYT, is_ryt);
    set_int(f, COL_BD_VOL, st_bd_vol(s));
    set_int(f, COL_SD_VOL, st_sd_vol(s));
    set_int(f, COL_TOM_VOL, st_tom_vol(s));
    set_int(f, COL_TC_VOL, st_tc_vol(s));
    set_int(f, COL_HH_VOL, st_hh_vol(s));
    text = join_row(f, TRACE_NCOLS, 57, s, vgmticks);
    rowlist_push(&s->trace, text, ch, ticks, vgmticks);
}

/* _log_rhythm_event(): one row per 0x0E write (trace only) */
static void emit_rhythm_event_row(OpllState *s, int regval,
                                  uint64_t vgmticks, long ticks)
{
    char f[TRACE_NCOLS + 1][48];
    int is_ryt, bd, sd, tom, tc, hh;
    char *text;

    decode_rhythm_bits(regval, &is_ryt, &bd, &sd, &tom, &tc, &hh);
    clear_fields(f, TRACE_NCOLS + 1);
    snprintf(f[COL_TYPE], 48, "rhythm");
    fmt_time(f[COL_TIME], 48, vgmticks);
    set_int(f, COL_CH, -1);
    set_int(f, COL_TICKS, ticks);
    set_int(f, COL_IS_RYT, is_ryt);
    snprintf(f[COL_BDSDTOMTCHH], 48, "0x%02X", regval & 0x1F);
    set_int(f, COL_BD, bd);
    set_int(f, COL_SD, sd);
    set_int(f, COL_TOM, tom);
    set_int(f, COL_TC, tc);
    set_int(f, COL_HH, hh);
    set_int(f, COL_BD_VOL, st_bd_vol(s));
    set_int(f, COL_SD_VOL, st_sd_vol(s));
    set_int(f, COL_TOM_VOL, st_tom_vol(s));
    set_int(f, COL_TC_VOL, st_tc_vol(s));
    set_int(f, COL_HH_VOL, st_hh_vol(s));
    set_int(f, COL_FNUM_CH6, st_fnum9(s, 6));
    set_int(f, COL_VOL_CH6, st_vol(s, 6));
    set_int(f, COL_SUS_CH6, st_sus(s, 6));
    set_int(f, COL_BLOCK_CH6, st_block(s, 6));
    set_int(f, COL_FNUM_CH7, st_fnum9(s, 7));
    set_int(f, COL_VOL_CH7, st_vol(s, 7));
    set_int(f, COL_SUS_CH7, st_sus(s, 7));
    set_int(f, COL_BLOCK_CH7, st_block(s, 7));
    set_int(f, COL_FNUM_CH8, st_fnum9(s, 8));
    set_int(f, COL_VOL_CH8, st_vol(s, 8));
    set_int(f, COL_SUS_CH8, st_sus(s, 8));
    set_int(f, COL_BLOCK_CH8, st_block(s, 8));
    text = join_row(f, TRACE_NCOLS, 57, s, vgmticks);
    rowlist_push(&s->trace, text, -1, ticks, vgmticks);
}

/* _voice_row(): patch / instVol rows for the voice CSV */
static void emit_voice_row(OpllState *s, const char *type, int ch,
                           int inst, int vol, uint64_t vgmticks,
                           long ticks)
{
    char f[7][48];
    char *text;
    int i;

    clear_fields(f, 7);
    snprintf(f[0], 48, "%s", type);
    fmt_time(f[1], 48, vgmticks);
    set_int(f, 2, ch);
    set_int(f, 3, ticks);
    set_int(f, 4, inst);
    set_int(f, 5, vol);
    for (i = 0; i < 8; i++)
        snprintf(f[6] + i * 2, 48 - (size_t)(i * 2), "%02x",
                 s->user_patch[i]);
    text = join_row(f, 7, 7, s, vgmticks);
    rowlist_push(&s->voice, text, ch, ticks, vgmticks);
}

/* _regs_row(): one row per write for the raw register CSV */
static void emit_regs_row(OpllState *s, const char *type, int addr,
                          int value, int ch, uint64_t vgmticks,
                          long ticks)
{
    char f[6][48];
    char *text;

    clear_fields(f, 6);
    snprintf(f[0], 48, "%s", type);
    fmt_time(f[1], 48, vgmticks);
    set_int(f, 2, ticks);
    snprintf(f[3], 48, "0x%02X", addr);
    set_int(f, 4, value);
    set_int(f, 5, ch);
    text = join_row(f, 6, 6, s, vgmticks);
    rowlist_push(&s->regs, text, ch, ticks, vgmticks);
}

/* ------------------------------------------------------------------ */
/* The write dispatcher (mirrors _OpllState.write)                     */
/* ------------------------------------------------------------------ */

void opll_write(OpllState *s, uint64_t vgmticks, int addr, int value)
{
    long ticks = opll_ticks(vgmticks);
    const char *type = "raw";
    int ch = -1;
    int a = addr, v = value;

    if (a >= 0x00 && a <= 0x07) {
        type = "usrPat";
        ch = -1;
        s->user_patch[a] = (uint8_t)(v & 0xFF);
        emit_voice_row(s, "patch", -1, 0, 0, vgmticks, ticks);
    } else if (a == 0x0E) {
        type = "rhythm";
        ch = -1;
    } else if (a == 0x0F) {
        type = "test";
        ch = -1;
    } else if (a >= 0x10 && a <= 0x18) {
        ch = a - 0x10;
        type = "fNumL";
        s->fnum_low[ch] = (uint8_t)(v & 0xFF);
        /* ch6-8 writes are not logged while rhythm mode is on */
        if (!(s->rhythm_mode && ch >= 6))
            emit_state_row(s, ch, "fNumL", vgmticks, ticks);
    } else if (a >= 0x20 && a <= 0x28) {
        ch = a - 0x20;
        type = "keyBlk";
        s->key_blk[ch] = (uint8_t)(v & 0x3F);
        s->fnum_msb[ch] = (uint8_t)(v & 0x01);
        if (!(s->rhythm_mode && ch >= 6))
            emit_state_row(s, ch, "keyBlk", vgmticks, ticks);
    } else if (a >= 0x30 && a <= 0x38) {
        ch = a - 0x30;
        if (!s->rhythm_mode || ch < 6) {
            type = "instVol";
            s->inst_vol[ch] = (uint8_t)(v & 0xFF);
            emit_state_row(s, ch, "instVol", vgmticks, ticks);
            emit_voice_row(s, "instVol", ch, st_inst(s, ch),
                           st_vol(s, ch), vgmticks, ticks);
        } else {
            type = "rhythmVol";
            s->inst_vol[ch] = (uint8_t)(v & 0xFF);
            emit_rhythm_vol_row(s, ch, "rhythmVol", vgmticks, ticks);
        }
    }

    emit_regs_row(s, type, a, v, ch, vgmticks, ticks);

    if (a == 0x0E) {
        s->rhythm_mode = (v >> 5) & 1;
        s->rhythm_reg = v;
        emit_rhythm_event_row(s, v, vgmticks, ticks);
    }
}

void opll_init(OpllState *s, int include_vgmticks)
{
    memset(s, 0, sizeof *s);
    s->include_vgmticks = include_vgmticks;
}

void opll_free(OpllState *s)
{
    int i;
    rowlist_free(&s->trace);
    rowlist_free(&s->regs);
    rowlist_free(&s->voice);
    for (i = 0; i < OPLL_NUM_CH; i++)
        rowlist_free(&s->log_ch[i]);
}

/* ------------------------------------------------------------------ */
/* CSV output                                                          */
/* ------------------------------------------------------------------ */

static const char *TRACE_HEADER =
    "#type,time,ch,ticks,l,fl,kl,vl,beat_pos,beat,fb,kb,vb,keyon,"
    "is_legato,is_vibrato,is_portamento,is_envelope,fnum,block,inst,"
    "vol,sus,scale,ioi,onset,tempo,is_ryt,r_tempo,r_ioi,r_mode_ioi,"
    "r_hh_ioi,r_hh_mode_ioi,BdSdTomTcHH,bd,sd,tom,tc,hh,bd_vol,sd_vol,"
    "tom_vol,tc_vol,hh_vol,fnum_ch6,vol_ch6,sus_ch6,block_ch6,"
    "fnum_ch7,vol_ch7,sus_ch7,block_ch7,fnum_ch8,vol_ch8,sus_ch8,"
    "block_ch8,";
static const char *REGS_HEADER = "#type,time,ticks,addr,val,ch";
static const char *VOICE_HEADER = "#type,time,ch,ticks,inst,vol,patch_hex";

static int write_header(FILE *fp, const char *header, int vgmticks)
{
    if (fputs(header, fp) == EOF)
        return -1;
    if (vgmticks && fputs(",vgmticks", fp) == EOF)
        return -1;
    return fputc('\n', fp) == EOF ? -1 : 0;
}

static int write_rows(FILE *fp, const OpllRowList *list)
{
    size_t i;
    for (i = 0; i < list->count; i++) {
        if (fputs(list->rows[i].text, fp) == EOF ||
            fputc('\n', fp) == EOF)
            return -1;
    }
    return 0;
}

int opll_output_trace_csv(FILE *fp, const OpllState *s)
{
    if (write_header(fp, TRACE_HEADER, s->include_vgmticks) != 0)
        return -1;
    return write_rows(fp, &s->trace);
}

int opll_output_regs_csv(FILE *fp, const OpllState *s)
{
    if (write_header(fp, REGS_HEADER, s->include_vgmticks) != 0)
        return -1;
    return write_rows(fp, &s->regs);
}

int opll_output_voice_csv(FILE *fp, const OpllState *s)
{
    if (write_header(fp, VOICE_HEADER, s->include_vgmticks) != 0)
        return -1;
    return write_rows(fp, &s->voice);
}

int opll_output_log_csv(FILE *fp, const OpllState *s)
{
    int ch;
    if (write_header(fp, TRACE_HEADER, s->include_vgmticks) != 0)
        return -1;
    for (ch = 0; ch < OPLL_NUM_CH; ch++) {
        if (write_rows(fp, &s->log_ch[ch]) != 0)
            return -1;
        if (fputc('\n', fp) == EOF)
            return -1;
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* Pass 1                                                              */
/* ------------------------------------------------------------------ */

int opll_pass1_compute(OpllState *s)
{
    /* Per-channel rows are already in non-decreasing tick order (the
     * stream is chronological), so the Python per-channel stable
     * sort by ticks keeps this order and "next" is simply the next
     * row on the same channel. Scan backwards keeping the last row
     * seen per channel. */
    long last_idx[OPLL_NUM_CH + 1];
    size_t i;
    int k;

    if (s->trace.count == 0)
        return -1;
    for (k = 0; k <= OPLL_NUM_CH; k++)
        last_idx[k] = -1;
    for (i = s->trace.count; i-- > 0;) {
        OpllRow *row = &s->trace.rows[i];
        int slot = row->ch + 1;  /* ch -1..8 -> slot 0..9 */
        if (last_idx[slot] >= 0) {
            const OpllRow *next = &s->trace.rows[last_idx[slot]];
            row->l = next->ticks - row->ticks;
            row->vgmticks_end = next->vgmticks;
        } else {
            row->l = 0;
            row->vgmticks_end = row->vgmticks;
        }
        last_idx[slot] = (long)i;
    }
    return 0;
}

int opll_output_pass1_csv(FILE *fp, const OpllState *s)
{
    size_t i;

    /* DictWriter header: the trace fieldnames joined by ',' (the
     * trace header already ends with the empty 57th field name),
     * plus vgmticks_end when vgmticks is on. Lines end "\r\n". */
    if (fputs(TRACE_HEADER, fp) == EOF)
        return -1;
    if (s->include_vgmticks &&
        fputs(",vgmticks,vgmticks_end", fp) == EOF)
        return -1;
    if (fputs("\r\n", fp) == EOF)
        return -1;

    for (i = 0; i < s->trace.count; i++) {
        const OpllRow *row = &s->trace.rows[i];
        const char *text = row->text;
        /* Fields 4..6 (l, fl, kl) sit between the 4th and 7th
         * commas; no field value contains a comma, so the segment
         * can be replaced textually. fl/kl are always 0 here: the
         * trace leaves them empty and pass1_compute_l defaults
         * them to 0. */
        const char *p = text;
        const char *head_end, *tail_start;
        int commas = 0;

        head_end = tail_start = NULL;
        while (*p) {
            if (*p == ',') {
                commas++;
                if (commas == 4)
                    head_end = p;
                else if (commas == 7) {
                    tail_start = p;
                    break;
                }
            }
            p++;
        }
        if (!head_end || !tail_start)
            return -1;
        if (fwrite(text, 1, (size_t)(head_end - text) + 1, fp) !=
            (size_t)(head_end - text) + 1)
            return -1;
        fprintf(fp, "%ld,0,0", row->l);
        fputs(tail_start, fp);
        if (s->include_vgmticks)
            fprintf(fp, ",%llu", (unsigned long long)row->vgmticks_end);
        else
            fputc(',', fp);  /* The header's trailing empty field */
        fputs("\r\n", fp);
    }
    return 0;
}
