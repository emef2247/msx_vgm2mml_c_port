#include "psgscc.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "mml.h"
#include "opll.h"

/* ---------------------------------------------------------------- */
/* Small helpers                                                     */
/* ---------------------------------------------------------------- */

static void *xgrow(void *ptr, size_t *cap, size_t elem)
{
    *cap = *cap ? *cap * 2 : 16;
    return realloc(ptr, *cap * elem);
}

static char *xstrdup(const char *p)
{
    size_t n = strlen(p) + 1;
    char *out = (char *)malloc(n);
    memcpy(out, p, n);
    return out;
}

static void rowbuf_push(RowBuf *b, const char *line, uint64_t ticks)
{
    if (b->n == b->cap) {
        b->lines = (char **)xgrow(b->lines, &b->cap, sizeof(char *));
        b->ticks = (uint64_t *)realloc(
            b->ticks, b->cap * sizeof(uint64_t));
    }
    b->lines[b->n] = xstrdup(line);
    b->ticks[b->n] = ticks;
    b->n++;
}

static void rowbuf_free(RowBuf *b)
{
    size_t i;
    for (i = 0; i < b->n; i++)
        free(b->lines[i]);
    free(b->lines);
    free(b->ticks);
    b->lines = NULL;
    b->ticks = NULL;
    b->n = b->cap = 0;
}

/* Safely convert a CSV field to int, as py/psg.py / py/scc.py's
 * _int: empty and '{}' become 0. */
static long csv_int(const char *v)
{
    if (!v || !*v || strcmp(v, "{}") == 0)
        return 0;
    return strtol(v, NULL, 10);
}

/* Split a CSV line into freshly allocated field strings. Fields
 * never contain commas on these routes. */
static char **split_fields(const char *line, int *out_n)
{
    int cap = 16, n = 0;
    char **f = (char **)malloc((size_t)cap * sizeof(char *));
    const char *p = line;
    for (;;) {
        const char *comma = strchr(p, ',');
        size_t len = comma ? (size_t)(comma - p) : strlen(p);
        char *field = (char *)malloc(len + 1);
        memcpy(field, p, len);
        field[len] = '\0';
        if (n == cap) {
            cap *= 2;
            f = (char **)realloc(f, (size_t)cap * sizeof(char *));
        }
        f[n++] = field;
        if (!comma)
            break;
        p = comma + 1;
    }
    *out_n = n;
    return f;
}

static void free_fields(char **f, int n)
{
    int i;
    for (i = 0; i < n; i++)
        free(f[i]);
    free(f);
}

static char *join_fields(char **f, int n)
{
    size_t len = 0;
    int i;
    char *out, *w;
    for (i = 0; i < n; i++)
        len += strlen(f[i]) + 1;
    out = (char *)malloc(len + 1);
    w = out;
    for (i = 0; i < n; i++) {
        size_t l;
        if (i)
            *w++ = ',';
        l = strlen(f[i]);
        memcpy(w, f[i], l);
        w += l;
    }
    *w = '\0';
    return out;
}

/* ---------------------------------------------------------------- */
/* PSG tracker (py/vgm_reader.py _PsgState)                          */
/* ---------------------------------------------------------------- */

static int psg_calc_mode(int ch, int reg)
{
    static const int table[4] = {3, 2, 1, 0};
    int mask = 1 << ch;
    int noise_mute = (reg >> 3) & mask;
    int tone_mute = reg & mask;
    return table[(noise_mute ? 2 : 0) + (tone_mute ? 1 : 0)];
}

void psg_init(PsgState *s, int include_vgmticks)
{
    int ch;
    memset(s, 0, sizeof *s);
    s->include_vgmticks = include_vgmticks;
    s->fCtrlA[0] = 85;
    for (ch = 0; ch < 3; ch++) {
        s->vVCtrl[ch] = 187;
        s->envPCtrlL[ch] = 11;
        s->psgMode[ch] = psg_calc_mode(ch, 187);
    }
}

void psg_free(PsgState *s)
{
    int ch;
    for (ch = 0; ch < 3; ch++)
        rowbuf_free(&s->log_ch[ch]);
    rowbuf_free(&s->trace);
}

static void psg_row(PsgState *s, uint64_t vgmticks, int ch,
                    const char *type)
{
    double t = (double)vgmticks / 44100.0;
    char tbuf[64], buf[1024];
    opll_fmt_double(tbuf, sizeof tbuf, t);
    snprintf(buf, sizeof buf,
             "%s,%s,%d,%ld,,,,,,,," /* type,time,ch,ticks, cols 4-11 */
             ",%d"                 /* mode (12) */
             ",,,,,,,,,,,"         /* cols 13-23 */
             ",%d,%d,%d,%d,%d,%d,%d,%d,%d,%d",
             type, tbuf, ch, mml_get_ticks(t), s->psgMode[ch],
             s->fCtrlA[ch], s->fCtrlB[ch], s->wNCtrl[ch], s->vVCtrl[ch],
             s->aVCtrl[ch], s->envPCtrlL[ch], s->envPCtrlM[ch],
             s->envShape[ch], s->ioParallel1[ch], s->ioParallel2[ch]);
    rowbuf_push(&s->log_ch[ch], buf, vgmticks);
    rowbuf_push(&s->trace, buf, vgmticks);
}

void psg_write(PsgState *s, uint64_t vgmticks, int addr, int value)
{
    int ch;
    switch (addr) {
    case 0: case 2: case 4:
        ch = addr / 2;
        s->fCtrlA[ch] = value;
        psg_row(s, vgmticks, ch, "fCA");
        break;
    case 1: case 3: case 5:
        ch = addr / 2;
        s->fCtrlB[ch] = value;
        psg_row(s, vgmticks, ch, "fCB");
        break;
    case 6:
        for (ch = 0; ch < 3; ch++) {
            s->wNCtrl[ch] = value;
            psg_row(s, vgmticks, ch, "wNC");
        }
        break;
    case 7:
        for (ch = 0; ch < 3; ch++) {
            int new_mode;
            s->vVCtrl[ch] = value;
            new_mode = psg_calc_mode(ch, value);
            if (new_mode != s->psgMode[ch]) {
                s->psgMode[ch] = new_mode;
                psg_row(s, vgmticks, ch, "mode");
            }
        }
        break;
    case 8: case 9: case 10:
        ch = addr - 8;
        s->aVCtrl[ch] = value;
        psg_row(s, vgmticks, ch, "aVC");
        break;
    case 11:
        for (ch = 0; ch < 3; ch++) {
            s->envPCtrlL[ch] = value;
            psg_row(s, vgmticks, ch, "ePL");
        }
        break;
    case 12:
        for (ch = 0; ch < 3; ch++) {
            s->envPCtrlM[ch] = value;
            psg_row(s, vgmticks, ch, "evM");
        }
        break;
    case 13:
        for (ch = 0; ch < 3; ch++) {
            s->envShape[ch] = value;
            psg_row(s, vgmticks, ch, "evS");
        }
        break;
    case 14:
        for (ch = 0; ch < 3; ch++) {
            s->ioParallel1[ch] = value;
            psg_row(s, vgmticks, ch, "ioP1");
        }
        break;
    case 15:
        for (ch = 0; ch < 3; ch++) {
            s->ioParallel2[ch] = value;
            psg_row(s, vgmticks, ch, "ioP2");
        }
        break;
    default:
        break;
    }
}

static const char *PSG_HEADER =
    "#type,time,ch,ticks,l,fL,v,fV,f,fF,o,scale,en,fEn,vDiff,vCnt,"
    "oDiff,envlp,envlpIndex,nE,nF,offset,data,wtbIndex,"
    "fCtrlA,fCtrlB,wNCtrl,vVCtrl,aVCtrl,envPCtrlL,envPCtrlM,"
    "envShape,ioParallel1,ioParallel2";

static int psg_write_rows(FILE *fp, const RowBuf *b, int vgmticks)
{
    size_t i;
    for (i = 0; i < b->n; i++) {
        fputs(b->lines[i], fp);
        if (vgmticks)
            fprintf(fp, ",%llu", (unsigned long long)b->ticks[i]);
        fputc('\n', fp);
    }
    return 0;
}

int psg_output_log_csv(FILE *fp, const PsgState *s)
{
    int ch;
    fputs(PSG_HEADER, fp);
    if (s->include_vgmticks)
        fputs(",vgmticks", fp);
    fputc('\n', fp);
    for (ch = 0; ch < 3; ch++) {
        psg_write_rows(fp, &s->log_ch[ch], s->include_vgmticks);
        fputc('\n', fp);
    }
    return 0;
}

int psg_output_trace_csv(FILE *fp, const PsgState *s)
{
    fputs(PSG_HEADER, fp);
    if (s->include_vgmticks)
        fputs(",vgmticks", fp);
    fputc('\n', fp);
    psg_write_rows(fp, &s->trace, s->include_vgmticks);
    return 0;
}

/* ---------------------------------------------------------------- */
/* SCC tracker (py/vgm_reader.py _SccState)                          */
/* ---------------------------------------------------------------- */

void scc_init(SccState *s, int scc_i, int include_vgmticks)
{
    memset(s, 0, sizeof *s);
    s->scc_i = scc_i;
    s->include_vgmticks = include_vgmticks;
}

void scc_free(SccState *s)
{
    int ch;
    size_t i;
    for (ch = 0; ch < 5; ch++)
        rowbuf_free(&s->log_ch[ch]);
    rowbuf_free(&s->trace);
    for (i = 0; i < s->n_wtbl; i++)
        free(s->wtbl[i]);
    free(s->wtbl);
}

static void scc_row(SccState *s, uint64_t vgmticks, int ch,
                    const char *type)
{
    double t = (double)vgmticks / 44100.0;
    char tbuf[64], buf[1024];
    opll_fmt_double(tbuf, sizeof tbuf, t);
    snprintf(buf, sizeof buf,
             "%s,%s,%d,%ld,,,,,,,," /* type,time,ch,ticks, cols 4-11 */
             ",%d"                 /* enBit (12) */
             ",,,,,,,,"            /* cols 13-20 */
             ",%d,%d,%d,%d,%d,%d,%d",
             type, tbuf, ch, mml_get_ticks(t), s->enBit[ch],
             s->wtb_offset[ch], s->wtb_last[ch], s->wtbl_index[ch],
             s->f1Ctrl[ch], s->f2Ctrl[ch], s->vCtrl[ch], s->enCtrl[ch]);
    rowbuf_push(&s->log_ch[ch], buf, vgmticks);
    rowbuf_push(&s->trace, buf, vgmticks);
}

static int scc_wtbl_find(const SccState *s, const char *key)
{
    size_t i;
    for (i = 0; i < s->n_wtbl; i++)
        if (strcmp(s->wtbl[i], key) == 0)
            return (int)i;
    return -1;
}

static void scc_new_wavetable(SccState *s, int ch, int data)
{
    snprintf(s->cur[ch][0], 3, "%02x", data & 0xFF);
    s->cur_len[ch] = 1;
    s->wtb_offset[ch] = 0;
}

static void scc_append_wavetable(SccState *s, int ch, int data,
                                 int has_cell, int cell)
{
    if (s->cur_len[ch] < 32) {
        snprintf(s->cur[ch][s->cur_len[ch]], 3, "%02x", data & 0xFF);
        s->cur_len[ch]++;
        if (s->cur_len[ch] == 32) {
            char key[65];
            int i, idx;
            for (i = 0; i < 32; i++)
                memcpy(key + i * 2, s->cur[ch][i], 2);
            key[64] = '\0';
            idx = scc_wtbl_find(s, key);
            if (idx < 0) {
                if (s->n_wtbl == s->cap_wtbl)
                    s->wtbl = (char **)xgrow(s->wtbl, &s->cap_wtbl,
                                             sizeof(char *));
                s->wtbl[s->n_wtbl++] = xstrdup(key);
                idx = (int)s->n_wtbl - 1;
            }
            s->wtbl_index[ch] = idx;
        }
    }
    s->wtb_offset[ch] = has_cell ? cell : s->cur_len[ch] - 1;
}

void scc_write_wave(SccState *s, uint64_t vgmticks, int offset,
                    int value)
{
    int cell, channels[2], nch, i;
    if (offset >= 160)
        return;
    cell = offset & 31;
    if (s->scc_i || offset < 0x60) {
        channels[0] = offset >> 5;
        nch = 1;
    } else {
        channels[0] = 3;
        channels[1] = 4;
        nch = 2;
    }
    for (i = 0; i < nch; i++) {
        int ch = channels[i];
        if (cell == 0) {
            scc_new_wavetable(s, ch, value);
            s->wtb_last[ch] = value;
            scc_row(s, vgmticks, ch, "wtbNew");
        } else {
            scc_append_wavetable(s, ch, value, 1, cell);
            s->wtb_last[ch] = value;
            scc_row(s, vgmticks, ch, "wtbLast");
        }
    }
}

void scc_write_scc(SccState *s, uint64_t vgmticks, int address,
                   int value)
{
    int ch;
    if (address == 0x9800) {
        scc_new_wavetable(s, 0, value);
        s->wtb_last[0] = value;
        scc_row(s, vgmticks, 0, "wtbNew");
        return;
    }
    if (address > 0x9800 && address < 0x9820) {
        scc_append_wavetable(s, 0, value, 0, 0);
        s->wtb_last[0] = value;
        scc_row(s, vgmticks, 0, "wtbLast");
        return;
    }
    if (address == 0x9820) {
        scc_new_wavetable(s, 1, value);
        s->wtb_last[1] = value;
        scc_row(s, vgmticks, 1, "wtbNew");
        return;
    }
    if (address > 0x9820 && address < 0x9840) {
        scc_append_wavetable(s, 1, value, 0, 0);
        s->wtb_last[1] = value;
        scc_row(s, vgmticks, 1, "wtbLast");
        return;
    }
    if (address == 0x9840) {
        scc_new_wavetable(s, 2, value);
        s->wtb_last[2] = value;
        scc_row(s, vgmticks, 2, "wtbNew");
        return;
    }
    if (address > 0x9840 && address < 0x9860) {
        scc_append_wavetable(s, 2, value, 0, 0);
        s->wtb_last[2] = value;
        scc_row(s, vgmticks, 2, "wtbLast");
        return;
    }
    if (address == 0x9860) {
        scc_new_wavetable(s, 3, value);
        s->wtb_last[3] = value;
        scc_row(s, vgmticks, 3, "wtbNew");
        s->wtb_offset[4] = s->wtb_offset[3];
        s->wtb_last[4] = value;
        scc_row(s, vgmticks, 4, "wtbNew");
        return;
    }
    if (address > 0x9860 && address < 0x9880) {
        scc_append_wavetable(s, 3, value, 0, 0);
        s->wtb_last[3] = value;
        scc_row(s, vgmticks, 3, "wtbLast");
        s->wtb_offset[4] = s->wtb_offset[3];
        s->wtb_last[4] = value;
        s->wtbl_index[4] = s->wtbl_index[3];
        scc_row(s, vgmticks, 4, "wtbLast");
        return;
    }
    if (address >= 0x9880 && address <= 0x9889) {
        ch = (address - 0x9880) / 2;
        if ((address - 0x9880) % 2 == 0)
            s->f1Ctrl[ch] = value;
        else
            s->f2Ctrl[ch] = value;
        scc_row(s, vgmticks, ch,
                (address - 0x9880) % 2 == 0 ? "f1Ctrl" : "f2Ctrl");
        return;
    }
    if (address >= 0x988A && address <= 0x988E) {
        ch = address - 0x988A;
        s->vCtrl[ch] = value;
        scc_row(s, vgmticks, ch, "vCtrl");
        return;
    }
    if (address == 0x988F) {
        for (ch = 0; ch < 5; ch++) {
            int new_bit;
            s->enCtrl[ch] = value;
            new_bit = (value & (1 << ch)) ? 1 : 0;
            if (new_bit != s->enBit[ch]) {
                s->enBit[ch] = new_bit;
                scc_row(s, vgmticks, ch, "enBit");
            }
        }
        return;
    }
}

/* The vgm_reader trace header spells the column "wtblIndex";
 * py/scc.py's pass headers spell it "wtbIndex". Both spellings
 * are mirrored as-is. */
static const char *SCC_HEADER =
    "#type,time,ch,ticks,l,fL,v,fV,f,fF,o,scale,en,fEn,vDiff,vCnt,"
    "oDiff,envlp,envlpIndex,nE,nF,offset,data,wtblIndex,"
    "f1Ctrl,f2Ctrl,vCtrl,enCtrl";
static const char *SCC_PASS_HEADER =
    "#type,time,ch,ticks,l,fL,v,fV,f,fF,o,scale,en,fEn,vDiff,vCnt,"
    "oDiff,envlp,envlpIndex,nE,nF,offset,data,wtbIndex,"
    "f1Ctrl,f2Ctrl,vCtrl,enCtrl";

int scc_output_log_csv(FILE *fp, const SccState *s)
{
    int ch;
    fputs(SCC_HEADER, fp);
    if (s->include_vgmticks)
        fputs(",vgmticks", fp);
    fputc('\n', fp);
    for (ch = 0; ch < 5; ch++) {
        size_t i;
        for (i = 0; i < s->log_ch[ch].n; i++) {
            fputs(s->log_ch[ch].lines[i], fp);
            if (s->include_vgmticks)
                fprintf(fp, ",%llu",
                        (unsigned long long)s->log_ch[ch].ticks[i]);
            fputc('\n', fp);
        }
        fputc('\n', fp);
    }
    return 0;
}

int scc_output_trace_csv(FILE *fp, const SccState *s)
{
    size_t i;
    fputs(SCC_HEADER, fp);
    if (s->include_vgmticks)
        fputs(",vgmticks", fp);
    fputc('\n', fp);
    for (i = 0; i < s->trace.n; i++) {
        fputs(s->trace.lines[i], fp);
        if (s->include_vgmticks)
            fprintf(fp, ",%llu",
                    (unsigned long long)s->trace.ticks[i]);
        fputc('\n', fp);
    }
    return 0;
}

/* ---------------------------------------------------------------- */
/* Segment construction (py/psg.py, py/scc.py, py/chip_segments.py)  */
/*                                                                   */
/* Working rows are lists of field strings, like the Python passes'  */
/* list-of-lists buffers. Column indices match the Python modules.   */
/* ---------------------------------------------------------------- */

/* PSG columns (py/psg.py). */
enum {
    PC_TYPE = 0, PC_TIME, PC_CH, PC_TICKS, PC_L, PC_FL, PC_V, PC_FV, PC_F,
    PC_FF, PC_O, PC_SCALE, PC_EN, PC_FEN, PC_VDIFF, PC_VCNT, PC_ODIFF,
    PC_FCTRLA = 24, PC_FCTRLB, PC_WNCTRL, PC_VVCTRL, PC_AVCTRL,
    PC_ENVPL, PC_ENVPM, PC_ENVSHAPE
};

/* SCC columns (py/scc.py). */
enum {
    SC_TYPE = 0, SC_TIME, SC_CH, SC_TICKS, SC_L, SC_FL, SC_V, SC_FV, SC_F,
    SC_FF, SC_O, SC_SCALE, SC_EN, SC_FEN, SC_VDIFF, SC_VCNT, SC_ODIFF,
    SC_ENVLP, SC_ENVLP_IX, SC_OFFSET = 21, SC_DATA, SC_WTBINDEX,
    SC_F1CTRL, SC_F2CTRL, SC_VCTRL, SC_ENCTRL
};
#define SCC_NUM_COLS 28

typedef struct {
    char **f;
    int    n, cap;
} FRow;

typedef struct {
    FRow  *v;
    size_t n, cap;
} FRowVec;

/* Rows grouped by channel, in first-appearance order. */
typedef struct {
    int     chs[CHIP_MAX_CH];
    int     nch;
    FRowVec per[CHIP_MAX_CH];
} Grouped;

static void frow_init(FRow *r)
{
    r->f = NULL;
    r->n = r->cap = 0;
}

static void frow_free(FRow *r)
{
    int i;
    for (i = 0; i < r->n; i++)
        free(r->f[i]);
    free(r->f);
    r->f = NULL;
    r->n = r->cap = 0;
}

static const char *fr_get(const FRow *r, int idx)
{
    return (idx >= 0 && idx < r->n) ? r->f[idx] : "";
}

static void fr_append(FRow *r, const char *value)
{
    if (r->n == r->cap) {
        r->cap = r->cap ? r->cap * 2 : 40;
        r->f = (char **)realloc(r->f, (size_t)r->cap * sizeof(char *));
    }
    r->f[r->n++] = xstrdup(value);
}

static void fr_set(FRow *r, int idx, const char *value)
{
    while (r->n <= idx)
        fr_append(r, "");
    free(r->f[idx]);
    r->f[idx] = xstrdup(value);
}

static void fr_set_long(FRow *r, int idx, long value)
{
    char tmp[32];
    snprintf(tmp, sizeof tmp, "%ld", value);
    fr_set(r, idx, tmp);
}

static FRow frow_dup(const FRow *r)
{
    FRow out;
    int i;
    frow_init(&out);
    for (i = 0; i < r->n; i++)
        fr_append(&out, r->f[i]);
    return out;
}

static void frowvec_push(FRowVec *vec, FRow row)
{
    if (vec->n == vec->cap)
        vec->v = (FRow *)xgrow(vec->v, &vec->cap, sizeof(FRow));
    vec->v[vec->n++] = row;
}

static void frowvec_free(FRowVec *vec)
{
    size_t i;
    for (i = 0; i < vec->n; i++)
        frow_free(&vec->v[i]);
    free(vec->v);
    vec->v = NULL;
    vec->n = vec->cap = 0;
}

static void grouped_free(Grouped *g)
{
    int i;
    for (i = 0; i < g->nch; i++)
        frowvec_free(&g->per[i]);
    g->nch = 0;
}

/* Group a tracker's trace rows by channel (first-appearance
 * order), appending the vgmticks column when the variant has one -
 * the in-memory equivalent of build_segments reading the trace
 * CSV back. */
static int group_rows(const RowBuf *trace, int has_vgmticks,
                      Grouped *g)
{
    size_t i;
    memset(g, 0, sizeof *g);
    for (i = 0; i < trace->n; i++) {
        int nf, ch, slot, k;
        char **fields = split_fields(trace->lines[i], &nf);
        FRow row;
        ch = (int)csv_int(nf > 2 ? fields[2] : "");
        for (slot = 0; slot < g->nch; slot++)
            if (g->chs[slot] == ch)
                break;
        if (slot == g->nch) {
            if (g->nch >= CHIP_MAX_CH) {
                free_fields(fields, nf);
                return -1;
            }
            g->chs[g->nch++] = ch;
        }
        frow_init(&row);
        for (k = 0; k < nf; k++)
            fr_append(&row, fields[k]);
        free_fields(fields, nf);
        if (has_vgmticks) {
            char tmp[32];
            snprintf(tmp, sizeof tmp, "%llu",
                     (unsigned long long)trace->ticks[i]);
            fr_append(&row, tmp);
        }
        frowvec_push(&g->per[slot], row);
    }
    return 0;
}

/* Write one pass dump: header line, then every row of every
 * channel in order, LF endings (the Python writers open with
 * newline='\n'). */
static int write_pass_file(const char *dir, const char *stem,
                           const char *suffix, const char *header,
                           const Grouped *g)
{
    char path[1024];
    FILE *fp;
    int ci;
    snprintf(path, sizeof path, "%s/%s%s", dir, stem, suffix);
    fp = fopen(path, "wb");
    if (!fp)
        return -1;
    fputs(header, fp);
    fputc('\n', fp);
    for (ci = 0; ci < g->nch; ci++) {
        size_t i;
        for (i = 0; i < g->per[ci].n; i++) {
            char *line = join_fields(g->per[ci].v[i].f,
                                     g->per[ci].v[i].n);
            fputs(line, fp);
            fputc('\n', fp);
            free(line);
        }
    }
    fclose(fp);
    return 0;
}

/* csv-module QUOTE_MINIMAL field writer (LF line endings). */
static void seg_csv_field(FILE *fp, const char *s, int first)
{
    const char *p;
    int quote = 0;
    if (!first)
        fputc(',', fp);
    for (p = s; *p; p++)
        if (*p == ',' || *p == '"' || *p == '\n' || *p == '\r') {
            quote = 1;
            break;
        }
    if (!quote) {
        fputs(s, fp);
        return;
    }
    fputc('"', fp);
    for (p = s; *p; p++) {
        if (*p == '"')
            fputc('"', fp);
        fputc(*p, fp);
    }
    fputc('"', fp);
}

/* json.dumps of a tuple of strings (ensure_ascii=False). */
static char *json_str_tuple(char **fields, int n)
{
    size_t cap = 64, len = 0;
    char *out = (char *)malloc(cap);
    int i;
    out[len++] = '[';
    for (i = 0; i < n; i++) {
        const unsigned char *p;
        if (i) {
            if (len + 2 >= cap) {
                cap *= 2;
                out = (char *)realloc(out, cap);
            }
            out[len++] = ',';
            out[len++] = ' ';
        }
        if (len + 1 >= cap) {
            cap *= 2;
            out = (char *)realloc(out, cap);
        }
        out[len++] = '"';
        for (p = (const unsigned char *)fields[i]; *p; p++) {
            char esc[8];
            const char *rep = NULL;
            size_t rl;
            switch (*p) {
            case '"': rep = "\\\""; break;
            case '\\': rep = "\\\\"; break;
            case '\n': rep = "\\n"; break;
            case '\r': rep = "\\r"; break;
            case '\t': rep = "\\t"; break;
            case '\b': rep = "\\b"; break;
            case '\f': rep = "\\f"; break;
            default:
                if (*p < 0x20) {
                    snprintf(esc, sizeof esc, "\\u%04x", *p);
                    rep = esc;
                }
                break;
            }
            rl = rep ? strlen(rep) : 1;
            if (len + rl + 1 >= cap) {
                while (len + rl + 1 >= cap)
                    cap *= 2;
                out = (char *)realloc(out, cap);
            }
            if (rep) {
                memcpy(out + len, rep, rl);
                len += rl;
            } else {
                out[len++] = (char)*p;
            }
        }
        if (len + 2 >= cap) {
            cap *= 2;
            out = (char *)realloc(out, cap);
        }
        out[len++] = '"';
    }
    if (len + 2 >= cap) {
        cap *= 2;
        out = (char *)realloc(out, cap);
    }
    out[len++] = ']';
    out[len] = '\0';
    return out;
}

/* py/chip_segments.dump_segments for one chip's segment set. */
static int dump_chip_segments(const char *path, const ChipSegSet *set,
                              int is_scc)
{
    FILE *fp = fopen(path, "wb");
    int ci;
    if (!fp)
        return -1;
    if (is_scc)
        fputs("ev_type,time,ch,ticks,l,tone_period,volume,octave,"
              "scale,volume_delta,pass3_row,vgmticks,vgmticks_end,"
              "previous_tone_period,enabled,volume_run_count,"
              "waveform_id,waveform_hex,enable_register,"
              "tick_start,tick_end\n", fp);
    else
        fputs("ev_type,time,ch,ticks,l,tone_period,volume,octave,"
              "scale,volume_delta,pass3_row,vgmticks,vgmticks_end,"
              "mode,noise_period,envelope_enabled,envelope_period,"
              "envelope_shape,mixer,amplitude_register,"
              "tick_start,tick_end\n", fp);
    for (ci = 0; ci < set->nch; ci++) {
        size_t i;
        for (i = 0; i < set->per[ci].n; i++) {
            const ChipSeg *sg = &set->per[ci].v[i];
            char tmp[64];
            char *json;
            seg_csv_field(fp, sg->ev_type, 1);
            opll_fmt_double(tmp, sizeof tmp, sg->time);
            seg_csv_field(fp, tmp, 0);
            snprintf(tmp, sizeof tmp, "%ld", sg->ch);
            seg_csv_field(fp, tmp, 0);
            snprintf(tmp, sizeof tmp, "%ld", sg->ticks);
            seg_csv_field(fp, tmp, 0);
            snprintf(tmp, sizeof tmp, "%ld", sg->l);
            seg_csv_field(fp, tmp, 0);
            snprintf(tmp, sizeof tmp, "%ld", sg->tone_period);
            seg_csv_field(fp, tmp, 0);
            snprintf(tmp, sizeof tmp, "%ld", sg->volume);
            seg_csv_field(fp, tmp, 0);
            snprintf(tmp, sizeof tmp, "%ld", sg->octave);
            seg_csv_field(fp, tmp, 0);
            seg_csv_field(fp, sg->scale, 0);
            snprintf(tmp, sizeof tmp, "%ld", sg->volume_delta);
            seg_csv_field(fp, tmp, 0);
            json = json_str_tuple(sg->pass3_row, sg->pass3_n);
            seg_csv_field(fp, json, 0);
            free(json);
            if (sg->has_vgmticks)
                snprintf(tmp, sizeof tmp, "%lld", sg->vgmticks);
            else
                tmp[0] = '\0';
            seg_csv_field(fp, tmp, 0);
            if (sg->has_vgmticks_end)
                snprintf(tmp, sizeof tmp, "%lld", sg->vgmticks_end);
            else
                tmp[0] = '\0';
            seg_csv_field(fp, tmp, 0);
            if (is_scc) {
                snprintf(tmp, sizeof tmp, "%ld",
                         sg->previous_tone_period);
                seg_csv_field(fp, tmp, 0);
                snprintf(tmp, sizeof tmp, "%ld", sg->enabled);
                seg_csv_field(fp, tmp, 0);
                snprintf(tmp, sizeof tmp, "%ld",
                         sg->volume_run_count);
                seg_csv_field(fp, tmp, 0);
                snprintf(tmp, sizeof tmp, "%ld", sg->waveform_id);
                seg_csv_field(fp, tmp, 0);
                seg_csv_field(fp, sg->waveform_hex, 0);
                snprintf(tmp, sizeof tmp, "%ld", sg->enable_register);
                seg_csv_field(fp, tmp, 0);
            } else {
                snprintf(tmp, sizeof tmp, "%ld", sg->mode);
                seg_csv_field(fp, tmp, 0);
                snprintf(tmp, sizeof tmp, "%ld", sg->noise_period);
                seg_csv_field(fp, tmp, 0);
                snprintf(tmp, sizeof tmp, "%ld",
                         sg->envelope_enabled);
                seg_csv_field(fp, tmp, 0);
                snprintf(tmp, sizeof tmp, "%ld",
                         sg->envelope_period);
                seg_csv_field(fp, tmp, 0);
                snprintf(tmp, sizeof tmp, "%ld", sg->envelope_shape);
                seg_csv_field(fp, tmp, 0);
                snprintf(tmp, sizeof tmp, "%ld", sg->mixer);
                seg_csv_field(fp, tmp, 0);
                snprintf(tmp, sizeof tmp, "%ld",
                         sg->amplitude_register);
                seg_csv_field(fp, tmp, 0);
            }
            snprintf(tmp, sizeof tmp, "%ld", sg->ticks);
            seg_csv_field(fp, tmp, 0);
            snprintf(tmp, sizeof tmp, "%ld", sg->ticks + sg->l);
            seg_csv_field(fp, tmp, 0);
            fputc('\n', fp);
        }
    }
    fclose(fp);
    return 0;
}

static void chipseg_push(ChipSegVec *vec, const ChipSeg *sg)
{
    if (vec->n == vec->cap)
        vec->v = (ChipSeg *)xgrow(vec->v, &vec->cap, sizeof(ChipSeg));
    vec->v[vec->n++] = *sg;
}

static void chipseg_from_row(ChipSeg *sg, const FRow *row)
{
    int i;
    memset(sg, 0, sizeof *sg);
    sg->pass3_n = row->n;
    sg->pass3_row = (char **)malloc(
        (size_t)(row->n ? row->n : 1) * sizeof(char *));
    for (i = 0; i < row->n; i++)
        sg->pass3_row[i] = xstrdup(row->f[i]);
}

/* ---------------------------------------------------------------- */
/* PSG segment construction (py/psg.py build_segments)               */
/* ---------------------------------------------------------------- */

static void psg_fill_pass1_row(const FRow *stamp, const FRow *line,
                               long en_stamp, FRow *temp)
{
    long v = csv_int(fr_get(stamp, PC_AVCTRL)) & 0xF;
    long f = csv_int(fr_get(stamp, PC_FCTRLA)) +
             256 * csv_int(fr_get(stamp, PC_FCTRLB));
    long mode = csv_int(fr_get(stamp, PC_EN));
    long hw_env_on = csv_int(fr_get(stamp, PC_AVCTRL)) / 16;
    int audible = mode != 0 && (v > 0 || hw_env_on);
    long o = audible ? mml_get_octave(f) : 1;
    long next_v, next_f;
    fr_set_long(temp, PC_L,
                line ? csv_int(fr_get(line, PC_TICKS)) -
                       csv_int(fr_get(stamp, PC_TICKS)) : 0);
    fr_set_long(temp, PC_V, v);
    fr_set_long(temp, PC_F, f);
    fr_set_long(temp, PC_FF, f);
    fr_set_long(temp, PC_EN, mode);
    fr_set_long(temp, PC_FEN, en_stamp);
    fr_set_long(temp, PC_O, o);
    fr_set(temp, PC_SCALE, audible ? mml_get_scale(f) : "r");
    if (line) {
        next_v = csv_int(fr_get(line, PC_AVCTRL)) & 0xF;
        next_f = csv_int(fr_get(line, PC_FCTRLA)) +
                 256 * csv_int(fr_get(line, PC_FCTRLB));
        fr_set_long(temp, PC_VDIFF, next_v - v);
        fr_set_long(temp, PC_ODIFF, mml_get_octave(next_f) - o);
    } else {
        fr_set_long(temp, PC_VDIFF, 0);
        fr_set_long(temp, PC_ODIFF, 0);
    }
}

int psg_build_segments(const PsgState *s, int has_vgmticks,
                       const char *dump_dir, const char *stem,
                       ChipSegSet *out)
{
    Grouped pass0, pass1, pass2, pass3;
    char header[1024];
    int ci, rc = 0;

    memset(out, 0, sizeof *out);
    memset(&pass1, 0, sizeof pass1);
    memset(&pass2, 0, sizeof pass2);
    memset(&pass3, 0, sizeof pass3);
    if (group_rows(&s->trace, has_vgmticks, &pass0) != 0)
        return -1;

    /* Pass 0: recompute ticks from time. */
    for (ci = 0; ci < pass0.nch; ci++) {
        size_t i;
        for (i = 0; i < pass0.per[ci].n; i++) {
            FRow *row = &pass0.per[ci].v[i];
            const char *ts = fr_get(row, PC_TIME);
            double t = ts[0] ? strtod(ts, NULL) : 0.0;
            fr_set_long(row, PC_TICKS, mml_get_ticks(t));
        }
    }
    if (dump_dir) {
        snprintf(header, sizeof header, "%s%s", PSG_HEADER,
                 has_vgmticks ? ",vgmticks" : "");
        rc |= write_pass_file(dump_dir, stem, ".psg.pass0.csv",
                              header, &pass0);
    }

    /* Pass 1: the line-stamp interpretation loop. */
    pass1.nch = pass0.nch;
    memcpy(pass1.chs, pass0.chs, sizeof pass0.chs);
    for (ci = 0; ci < pass0.nch; ci++) {
        const FRowVec *buf = &pass0.per[ci];
        size_t n = buf->n, index = 0;
        const FRow *stamp = NULL;
        long en_stamp = 0, v_cnt = 0;
        while (index < n) {
            const FRow *line = &buf->v[index];
            const FRow *nxt = index + 1 < n ? &buf->v[index + 1]
                                            : NULL;
            if (stamp) {
                if (nxt &&
                    strcmp(fr_get(line, PC_TYPE), "fCA") == 0 &&
                    strcmp(fr_get(nxt, PC_TYPE), "fCB") == 0 &&
                    csv_int(fr_get(nxt, PC_TICKS)) -
                        csv_int(fr_get(line, PC_TICKS)) == 0) {
                    index += 1;
                    line = &buf->v[index];
                    nxt = index + 1 < n ? &buf->v[index + 1] : NULL;
                }
                {
                    FRow temp = frow_dup(stamp);
                    const char *type = fr_get(stamp, PC_TYPE);
                    if (has_vgmticks)
                        fr_append(&temp, fr_get(line, 34));
                    if (strcmp(type, "aVC") == 0)
                        v_cnt += 1;
                    psg_fill_pass1_row(stamp, line, en_stamp, &temp);
                    /* vCnt is written after the aVC increment;
                     * psg_fill_pass1_row does not set it. */
                    fr_set_long(&temp, PC_VCNT, v_cnt);
                    if (strcmp(type, "mode") == 0)
                        en_stamp = csv_int(fr_get(stamp, PC_EN));
                    frowvec_push(&pass1.per[ci], temp);
                }
            }
            stamp = line;
            index += 1;
        }
        if (stamp && n > 0) {
            FRow temp = frow_dup(stamp);
            if (has_vgmticks)
                fr_append(&temp, fr_get(stamp, 34));
            psg_fill_pass1_row(stamp, NULL, en_stamp, &temp);
            fr_set_long(&temp, PC_VCNT, v_cnt);
            frowvec_push(&pass1.per[ci], temp);
        }
    }
    if (dump_dir) {
        snprintf(header, sizeof header, "%s%s", PSG_HEADER,
                 has_vgmticks ? ",vgmticks,vgmticks_end" : "");
        rc |= write_pass_file(dump_dir, stem, ".psg.pass1.csv",
                              header, &pass1);
    }

    /* Pass 2: keep l != 0 rows and zero-length state changes of
     * the kept types. */
    pass2.nch = pass0.nch;
    memcpy(pass2.chs, pass0.chs, sizeof pass0.chs);
    for (ci = 0; ci < pass0.nch; ci++) {
        size_t i;
        for (i = 0; i < pass1.per[ci].n; i++) {
            FRow *row = &pass1.per[ci].v[i];
            const char *type = fr_get(row, PC_TYPE);
            if (csv_int(fr_get(row, PC_L)) != 0 ||
                strcmp(type, "mode") == 0 || strcmp(type, "fCA") == 0 ||
                strcmp(type, "fCB") == 0 || strcmp(type, "aVC") == 0 ||
                strcmp(type, "evS") == 0 || strcmp(type, "evM") == 0 ||
                strcmp(type, "ePL") == 0 || strcmp(type, "wNC") == 0)
                frowvec_push(&pass2.per[ci], frow_dup(row));
        }
    }
    if (dump_dir)
        rc |= write_pass_file(dump_dir, stem, ".psg.pass2.csv",
                              header, &pass2);

    /* Pass 3: insert lDiff/oDiff/cnt after column 33. */
    pass3.nch = pass0.nch;
    memcpy(pass3.chs, pass0.chs, sizeof pass0.chs);
    for (ci = 0; ci < pass0.nch; ci++) {
        long l_stamp = 0, v_diff_stamp = 0, cnt = 0;
        size_t i;
        for (i = 0; i < pass2.per[ci].n; i++) {
            const FRow *row = &pass2.per[ci].v[i];
            long l = csv_int(fr_get(row, PC_L));
            long v_diff = csv_int(fr_get(row, PC_VDIFF));
            long l_diff = l - l_stamp;
            FRow out_row;
            int k;
            if (l_diff == 0 && v_diff == v_diff_stamp)
                cnt += 1;
            else
                cnt = 1;
            frow_init(&out_row);
            for (k = 0; k < 34 && k < row->n; k++)
                fr_append(&out_row, row->f[k]);
            while (out_row.n < 34)
                fr_append(&out_row, "");
            fr_set_long(&out_row, 34, l_diff);
            fr_set_long(&out_row, 35, csv_int(fr_get(row, PC_ODIFF)));
            fr_set_long(&out_row, 36, cnt);
            for (k = 34; k < row->n; k++)
                fr_append(&out_row, row->f[k]);
            frowvec_push(&pass3.per[ci], out_row);
            l_stamp = l;
            v_diff_stamp = v_diff;
        }
    }
    if (dump_dir) {
        snprintf(header, sizeof header, "%s,vDiff,oDiff,cnt%s",
                 PSG_HEADER, has_vgmticks ? ",vgmticks,vgmticks_end"
                                          : "");
        rc |= write_pass_file(dump_dir, stem, ".psg.pass3.csv",
                              header, &pass3);
    }

    /* Segments. */
    out->nch = pass0.nch;
    memcpy(out->chs, pass0.chs, sizeof pass0.chs);
    for (ci = 0; ci < pass0.nch; ci++) {
        size_t i;
        for (i = 0; i < pass3.per[ci].n; i++) {
            const FRow *row = &pass3.per[ci].v[i];
            ChipSeg sg;
            const char *scale = fr_get(row, PC_SCALE);
            chipseg_from_row(&sg, row);
            sg.ev_type = xstrdup(fr_get(row, PC_TYPE));
            sg.time = fr_get(row, PC_TIME)[0]
                          ? strtod(fr_get(row, PC_TIME), NULL)
                          : 0.0;
            sg.ch = csv_int(fr_get(row, PC_CH));
            sg.ticks = csv_int(fr_get(row, PC_TICKS));
            sg.l = csv_int(fr_get(row, PC_L));
            sg.tone_period = csv_int(fr_get(row, PC_F));
            sg.volume = csv_int(fr_get(row, PC_V));
            sg.octave = csv_int(fr_get(row, PC_O));
            sg.scale = xstrdup(scale[0] ? scale : "r");
            sg.volume_delta = csv_int(fr_get(row, PC_VDIFF));
            sg.mode = csv_int(fr_get(row, PC_EN));
            sg.noise_period = csv_int(fr_get(row, PC_WNCTRL)) & 0x1F;
            sg.envelope_enabled =
                csv_int(fr_get(row, PC_AVCTRL)) / 16;
            sg.envelope_period = csv_int(fr_get(row, PC_ENVPL)) +
                                 256 * csv_int(fr_get(row, PC_ENVPM));
            sg.envelope_shape =
                csv_int(fr_get(row, PC_ENVSHAPE)) & 0xF;
            sg.mixer = csv_int(fr_get(row, PC_VVCTRL));
            sg.amplitude_register = csv_int(fr_get(row, PC_AVCTRL));
            if (row->n > 37 && fr_get(row, 37)[0]) {
                sg.has_vgmticks = 1;
                sg.vgmticks = strtoll(fr_get(row, 37), NULL, 10);
            }
            if (row->n > 38 && fr_get(row, 38)[0]) {
                sg.has_vgmticks_end = 1;
                sg.vgmticks_end = strtoll(fr_get(row, 38), NULL, 10);
            }
            sg.waveform_hex = xstrdup("");
            chipseg_push(&out->per[ci], &sg);
        }
    }
    if (dump_dir) {
        char path[1024];
        snprintf(path, sizeof path, "%s/%s.psg.segments.csv",
                 dump_dir, stem);
        rc |= dump_chip_segments(path, out, 0);
    }
    grouped_free(&pass0);
    grouped_free(&pass1);
    grouped_free(&pass2);
    grouped_free(&pass3);
    return rc;
}

/* ---------------------------------------------------------------- */
/* SCC segment construction (py/scc.py build_segments)               */
/* ---------------------------------------------------------------- */

/* Small dynamic string for the pass-3 envelope text. */
typedef struct {
    char  *buf;
    size_t len, cap;
} DynStr;

static void ds_init(DynStr *d)
{
    d->cap = 32;
    d->len = 0;
    d->buf = (char *)malloc(d->cap);
    d->buf[0] = '\0';
}

static void ds_free(DynStr *d)
{
    free(d->buf);
    d->buf = NULL;
    d->len = d->cap = 0;
}

static void ds_assign(DynStr *d, const char *s)
{
    size_t n = strlen(s);
    if (n + 1 > d->cap) {
        while (n + 1 > d->cap)
            d->cap *= 2;
        d->buf = (char *)realloc(d->buf, d->cap);
    }
    memcpy(d->buf, s, n + 1);
    d->len = n;
}

static void ds_append(DynStr *d, const char *s)
{
    size_t n = strlen(s);
    if (d->len + n + 1 > d->cap) {
        while (d->len + n + 1 > d->cap)
            d->cap *= 2;
        d->buf = (char *)realloc(d->buf, d->cap);
    }
    memcpy(d->buf + d->len, s, n + 1);
    d->len += n;
}

/* py/scc.py _WavetableTracker: one waveform assembled across all
 * channels, completed waveforms registered in order. */
typedef struct {
    char   cur[32][3];
    char **list;
    size_t n, cap;
} WtbTracker;

static void wtb_init(WtbTracker *w)
{
    int i;
    memset(w, 0, sizeof *w);
    for (i = 0; i < 32; i++)
        strcpy(w->cur[i], "00");
}

static void wtb_free(WtbTracker *w)
{
    size_t i;
    for (i = 0; i < w->n; i++)
        free(w->list[i]);
    free(w->list);
}

static void wtb_new(WtbTracker *w, int data)
{
    int i;
    snprintf(w->cur[0], 3, "%02x", data & 0xFF);
    for (i = 1; i < 32; i++)
        strcpy(w->cur[i], "00");
}

/* Returns the completed 64-char key when offset == 31, else NULL. */
static const char *wtb_append(WtbTracker *w, long offset, int data)
{
    static char key[65];
    int i;
    if (offset < 0 || offset > 31)
        return NULL;
    snprintf(w->cur[offset], 3, "%02x", data & 0xFF);
    if (offset != 31)
        return NULL;
    for (i = 0; i < 32; i++)
        memcpy(key + i * 2, w->cur[i], 2);
    key[64] = '\0';
    for (i = 0; (size_t)i < w->n; i++)
        if (strcmp(w->list[i], key) == 0)
            return w->list[i];
    if (w->n == w->cap)
        w->list = (char **)xgrow(w->list, &w->cap, sizeof(char *));
    w->list[w->n] = xstrdup(key);
    return w->list[w->n++];
}

static long wtb_index_of(const WtbTracker *w, const char *key)
{
    size_t i;
    if (!key)
        return 0;
    for (i = 0; i < w->n; i++)
        if (strcmp(w->list[i], key) == 0)
            return (long)i;
    return 0;
}

/* py/scc.py _EnvlpTracker over a shared list seeded with 'F'. */
typedef struct {
    char **v;
    size_t n, cap;
} StrList;

static long strlist_add(StrList *l, const char *s)
{
    size_t i;
    for (i = 0; i < l->n; i++)
        if (strcmp(l->v[i], s) == 0)
            return (long)i;
    if (l->n == l->cap)
        l->v = (char **)xgrow(l->v, &l->cap, sizeof(char *));
    l->v[l->n] = xstrdup(s);
    return (long)l->n++;
}

static void strlist_free(StrList *l)
{
    size_t i;
    for (i = 0; i < l->n; i++)
        free(l->v[i]);
    free(l->v);
}

int scc_build_segments(const SccState *s, int has_vgmticks,
                       const char *dump_dir, const char *stem,
                       ChipSegSet *out)
{
    Grouped pass0, pass1, pass2, pass3;
    WtbTracker wtb;
    StrList envlp_tracker;
    char header[1024];
    int ci, rc = 0;

    memset(out, 0, sizeof *out);
    memset(&pass1, 0, sizeof pass1);
    memset(&pass2, 0, sizeof pass2);
    memset(&pass3, 0, sizeof pass3);
    wtb_init(&wtb);
    memset(&envlp_tracker, 0, sizeof envlp_tracker);
    if (group_rows(&s->trace, has_vgmticks, &pass0) != 0)
        return -1;

    /* _parse_input_line normalisation: pad to 28 columns with
     * '{}', truncate to 28 + vgmticks, '' -> '{}'. */
    for (ci = 0; ci < pass0.nch; ci++) {
        size_t i;
        for (i = 0; i < pass0.per[ci].n; i++) {
            FRow *row = &pass0.per[ci].v[i];
            int k, want = SCC_NUM_COLS + (has_vgmticks ? 1 : 0);
            while (row->n < SCC_NUM_COLS)
                fr_append(row, "{}");
            if (row->n > want)
                row->n = want;
            for (k = 0; k < row->n; k++)
                if (row->f[k][0] == '\0')
                    fr_set(row, k, "{}");
        }
    }

    /* Pass 0: recompute ticks, track completed waveforms. */
    for (ci = 0; ci < pass0.nch; ci++) {
        long wave_id = 0;
        size_t i;
        for (i = 0; i < pass0.per[ci].n; i++) {
            FRow *row = &pass0.per[ci].v[i];
            const char *ts = fr_get(row, SC_TIME);
            const char *type = fr_get(row, SC_TYPE);
            double t = (ts[0] && strcmp(ts, "{}") != 0)
                           ? strtod(ts, NULL)
                           : 0.0;
            fr_set_long(row, SC_TICKS, mml_get_ticks(t));
            if (strcmp(type, "wtbNew") == 0) {
                wtb_new(&wtb, (int)csv_int(fr_get(row, SC_DATA)));
            } else if (strcmp(type, "wtbLast") == 0) {
                long offset = csv_int(fr_get(row, SC_OFFSET));
                const char *key = wtb_append(
                    &wtb, offset, (int)csv_int(fr_get(row, SC_DATA)));
                if (offset == 31)
                    wave_id = wtb_index_of(&wtb, key);
            }
            fr_set_long(row, SC_WTBINDEX, wave_id);
        }
    }
    if (dump_dir) {
        snprintf(header, sizeof header, "%s%s", SCC_PASS_HEADER,
                 has_vgmticks ? ",vgmticks" : "");
        rc |= write_pass_file(dump_dir, stem, ".scc.pass0.csv",
                              header, &pass0);
    }

    /* Pass 1: interpret each post-write state over its interval. */
    pass1.nch = pass0.nch;
    memcpy(pass1.chs, pass0.chs, sizeof pass0.chs);
    for (ci = 0; ci < pass0.nch; ci++) {
        const FRowVec *rows = &pass0.per[ci];
        long previous_f = 0, previous_v = 0;
        size_t i;
        for (i = 0; i < rows->n; i++) {
            const FRow *source = &rows->v[i];
            FRow row = frow_dup(source);
            long tick = csv_int(fr_get(source, SC_TICKS));
            long end = i + 1 < rows->n
                           ? csv_int(fr_get(&rows->v[i + 1], SC_TICKS))
                           : tick;
            long f = (csv_int(fr_get(source, SC_F1CTRL)) +
                      256 * csv_int(fr_get(source, SC_F2CTRL))) &
                     0xFFF;
            long v = csv_int(fr_get(source, SC_VCTRL)) & 0xF;
            if (row.n > SCC_NUM_COLS)
                fr_append(&row, i + 1 < rows->n
                                    ? fr_get(&rows->v[i + 1], 28)
                                    : fr_get(&row, 28));
            fr_set_long(&row, SC_L, end - tick);
            fr_set_long(&row, SC_FL, end - tick);
            fr_set_long(&row, SC_F, f);
            fr_set_long(&row, SC_FF, previous_f);
            fr_set_long(&row, SC_V, v);
            fr_set_long(&row, SC_FV, previous_v);
            fr_set_long(&row, SC_O, mml_get_octave(f));
            fr_set(&row, SC_SCALE,
                   (v && csv_int(fr_get(source, SC_EN)))
                       ? mml_get_scale(f)
                       : "r");
            fr_set_long(&row, SC_VDIFF, v - previous_v);
            fr_set(&row, SC_VCNT, "1");
            fr_set_long(&row, SC_ODIFF,
                        mml_get_octave(f) -
                            mml_get_octave(previous_f));
            fr_set(&row, SC_FEN, fr_get(source, SC_EN));
            frowvec_push(&pass1.per[ci], row);
            previous_f = f;
            previous_v = v;
        }
    }
    if (dump_dir) {
        snprintf(header, sizeof header, "%s%s", SCC_PASS_HEADER + 1,
                 has_vgmticks ? ",vgmticks,vgmticks_end" : "");
        rc |= write_pass_file(dump_dir, stem, ".scc.pass1.csv",
                              header, &pass1);
    }

    /* Pass 2: drop zero-length waveform bookkeeping rows. */
    pass2.nch = pass0.nch;
    memcpy(pass2.chs, pass0.chs, sizeof pass0.chs);
    for (ci = 0; ci < pass0.nch; ci++) {
        size_t i;
        for (i = 0; i < pass1.per[ci].n; i++) {
            FRow *row = &pass1.per[ci].v[i];
            const char *type = fr_get(row, SC_TYPE);
            if ((strcmp(type, "wtbNew") != 0 &&
                 strcmp(type, "wtbLast") != 0) ||
                csv_int(fr_get(row, SC_L)) > 0)
                frowvec_push(&pass2.per[ci], frow_dup(row));
        }
    }
    if (dump_dir) {
        snprintf(header, sizeof header, "%s%s", SCC_PASS_HEADER,
                 has_vgmticks ? ",vgmticks,vgmticks_end" : "");
        rc |= write_pass_file(dump_dir, stem, ".scc.pass2.csv",
                              header, &pass2);
    }

    /* Pass 3: envelope text (envlp / envlpIndex). */
    strlist_add(&envlp_tracker, "F");
    pass3.nch = pass0.nch;
    memcpy(pass3.chs, pass0.chs, sizeof pass0.chs);
    for (ci = 0; ci < pass0.nch; ci++) {
        long v_cnt = 0, v_length = 0, v_diff_stamp = 0;
        DynStr v_envlp, v_envlp_temp, envlp;
        size_t i;
        ds_init(&v_envlp);
        ds_init(&v_envlp_temp);
        ds_init(&envlp);
        ds_assign(&envlp, "F");
        for (i = 0; i < pass2.per[ci].n; i++) {
            FRow row = frow_dup(&pass2.per[ci].v[i]);
            const char *type = fr_get(&row, SC_TYPE);
            long l = csv_int(fr_get(&row, SC_L));
            long fL = csv_int(fr_get(&row, SC_FL));
            long v = csv_int(fr_get(&row, SC_VCTRL)) & 0xF;
            long v_diff = csv_int(fr_get(&row, SC_VDIFF));
            if (fL > 0 && (strcmp(type, "f1Ctrl") == 0 ||
                           strcmp(type, "f2Ctrl") == 0)) {
                char tmp[40];
                long idx;
                if (v_cnt > 1) {
                    ds_append(&envlp, ".");
                    ds_append(&envlp, v_envlp.buf);
                } else {
                    ds_assign(&envlp, "F");
                }
                idx = strlist_add(&envlp_tracker, envlp.buf);
                fr_set(&row, SC_ENVLP, envlp.buf);
                fr_set_long(&row, SC_ENVLP_IX, idx);
                v_cnt = 1;
                v_length = l;
                ds_assign(&v_envlp, "");
                ds_assign(&v_envlp_temp, "");
                snprintf(tmp, sizeof tmp, "%lX", (unsigned long)v);
                ds_assign(&envlp, tmp);
            } else if (strcmp(type, "vCtrl") == 0 ||
                       strcmp(type, "enBit") == 0) {
                if (l > 0)
                    v_cnt += 1;
                v_length += l;
                if (v_cnt > 1 || l != 0) {
                    char hex_v[16], tmp[40];
                    DynStr next;
                    snprintf(hex_v, sizeof hex_v, "%lX",
                             (unsigned long)v);
                    ds_init(&next);
                    if (v_envlp_temp.len)
                        ds_append(&next, v_envlp_temp.buf);
                    if (v_envlp_temp.len)
                        ds_append(&next, ".");
                    ds_append(&next, hex_v);
                    if (v_length > 1) {
                        snprintf(tmp, sizeof tmp, "=%ld", v_length);
                        ds_append(&next, tmp);
                    }
                    ds_assign(&v_envlp, next.buf);
                    ds_free(&next);
                }
                if ((v_diff > 0 && v_diff_stamp < 0) ||
                    (v_diff < 0 && v_diff_stamp > 0)) {
                    ds_assign(&v_envlp_temp, v_envlp.buf);
                    v_length = l;
                }
                fr_set(&row, SC_ENVLP,
                       v_envlp.len ? v_envlp.buf : "{}");
            }
            frowvec_push(&pass3.per[ci], row);
            v_diff_stamp = v_diff;
        }
        ds_free(&v_envlp);
        ds_free(&v_envlp_temp);
        ds_free(&envlp);
    }
    if (dump_dir)
        rc |= write_pass_file(dump_dir, stem, ".scc.pass3.csv",
                              header, &pass3);

    /* Waveform registry and segments. */
    out->n_waveforms = wtb.n;
    if (wtb.n) {
        size_t i;
        out->waveforms = (char **)malloc(wtb.n * sizeof(char *));
        for (i = 0; i < wtb.n; i++)
            out->waveforms[i] = xstrdup(wtb.list[i]);
    }
    out->nch = pass0.nch;
    memcpy(out->chs, pass0.chs, sizeof pass0.chs);
    for (ci = 0; ci < pass0.nch; ci++) {
        size_t i;
        for (i = 0; i < pass3.per[ci].n; i++) {
            const FRow *row = &pass3.per[ci].v[i];
            ChipSeg sg;
            const char *scale = fr_get(row, SC_SCALE);
            const char *ts = fr_get(row, SC_TIME);
            chipseg_from_row(&sg, row);
            sg.ev_type = xstrdup(fr_get(row, SC_TYPE));
            sg.time = (ts[0] && strcmp(ts, "{}") != 0)
                          ? strtod(ts, NULL)
                          : 0.0;
            sg.ch = csv_int(fr_get(row, SC_CH));
            sg.ticks = csv_int(fr_get(row, SC_TICKS));
            sg.l = csv_int(fr_get(row, SC_L));
            sg.tone_period = csv_int(fr_get(row, SC_F));
            sg.previous_tone_period = csv_int(fr_get(row, SC_FF));
            sg.volume = csv_int(fr_get(row, SC_VCTRL)) & 0xF;
            sg.octave = csv_int(fr_get(row, SC_O));
            sg.scale = xstrdup(
                (scale[0] && strcmp(scale, "{}") != 0) ? scale
                                                       : "r");
            sg.volume_delta = csv_int(fr_get(row, SC_VDIFF));
            sg.enabled = csv_int(fr_get(row, SC_EN));
            sg.volume_run_count = csv_int(fr_get(row, SC_VCNT));
            sg.waveform_id = csv_int(fr_get(row, SC_WTBINDEX));
            sg.waveform_hex = xstrdup(
                (sg.waveform_id >= 0 &&
                 (size_t)sg.waveform_id < out->n_waveforms)
                    ? out->waveforms[sg.waveform_id]
                    : "");
            sg.enable_register = csv_int(fr_get(row, SC_ENCTRL));
            if (row->n > SCC_NUM_COLS &&
                fr_get(row, SCC_NUM_COLS)[0] &&
                strcmp(fr_get(row, SCC_NUM_COLS), "{}") != 0) {
                sg.has_vgmticks = 1;
                sg.vgmticks =
                    strtoll(fr_get(row, SCC_NUM_COLS), NULL, 10);
            }
            if (row->n > SCC_NUM_COLS + 1 &&
                fr_get(row, SCC_NUM_COLS + 1)[0] &&
                strcmp(fr_get(row, SCC_NUM_COLS + 1), "{}") != 0) {
                sg.has_vgmticks_end = 1;
                sg.vgmticks_end =
                    strtoll(fr_get(row, SCC_NUM_COLS + 1), NULL, 10);
            }
            chipseg_push(&out->per[ci], &sg);
        }
    }
    if (dump_dir) {
        char path[1024];
        FILE *fp;
        size_t i;
        snprintf(path, sizeof path, "%s/%s.scc.segments.csv",
                 dump_dir, stem);
        rc |= dump_chip_segments(path, out, 1);
        snprintf(path, sizeof path, "%s/%s.scc.waveforms.csv",
                 dump_dir, stem);
        fp = fopen(path, "wb");
        if (!fp) {
            rc = -1;
        } else {
            fputs("waveform_id,waveform_hex\n", fp);
            for (i = 0; i < out->n_waveforms; i++)
                fprintf(fp, "%zu,%s\n", i, out->waveforms[i]);
            fclose(fp);
        }
    }
    grouped_free(&pass0);
    grouped_free(&pass1);
    grouped_free(&pass2);
    grouped_free(&pass3);
    wtb_free(&wtb);
    strlist_free(&envlp_tracker);
    return rc;
}

void chip_segs_free(ChipSegSet *set)
{
    int ci;
    size_t i;
    for (ci = 0; ci < set->nch; ci++) {
        for (i = 0; i < set->per[ci].n; i++) {
            ChipSeg *sg = &set->per[ci].v[i];
            int k;
            free(sg->ev_type);
            free(sg->scale);
            free(sg->waveform_hex);
            for (k = 0; k < sg->pass3_n; k++)
                free(sg->pass3_row[k]);
            free(sg->pass3_row);
        }
        free(set->per[ci].v);
    }
    for (i = 0; i < set->n_waveforms; i++)
        free(set->waveforms[i]);
    free(set->waveforms);
    memset(set, 0, sizeof *set);
}

/* ---------------------------------------------------------------- */
/* Gates (py/psg_scc_performance.py _gates)                          */
/* ---------------------------------------------------------------- */

static int seg_audible(const ChipSeg *sg, int is_scc)
{
    if (is_scc)
        return strcmp(sg->scale, "r") != 0 && sg->enabled &&
               sg->volume;
    if (!(sg->mode && (sg->volume || sg->envelope_enabled)))
        return 0;
    return (sg->mode & 2) || strcmp(sg->scale, "r") != 0;
}

static void gate_finish(GateVec *vec, size_t *active, size_t n_active)
{
    GateIdx gate;
    if (!n_active)
        return;
    gate.idx = (size_t *)malloc(n_active * sizeof(size_t));
    memcpy(gate.idx, active, n_active * sizeof(size_t));
    gate.n = gate.cap = n_active;
    if (vec->n == vec->cap)
        vec->v = (GateIdx *)xgrow(vec->v, &vec->cap, sizeof(GateIdx));
    vec->v[vec->n++] = gate;
}

int psg_scc_gates(const ChipSegSet *set, int is_scc, GateSet *out)
{
    int ci;
    memset(out, 0, sizeof *out);
    for (ci = 0; ci < set->nch; ci++) {
        const ChipSegVec *rows = &set->per[ci];
        size_t *active = NULL, n_active = 0, cap_active = 0, i;
        for (i = 0; i < rows->n; i++) {
            const ChipSeg *sg = &rows->v[i];
            if (!seg_audible(sg, is_scc)) {
                int known = sg->has_vgmticks && sg->has_vgmticks_end;
                long long duration =
                    known ? sg->vgmticks_end - sg->vgmticks : 0;
                if ((known && duration > 0) ||
                    (!known && sg->l > 0))
                    gate_finish(&out->per[ci], active, n_active),
                        n_active = 0;
                continue;
            }
            if (n_active) {
                const ChipSeg *prev = &rows->v[active[n_active - 1]];
                if (prev->has_vgmticks_end && sg->has_vgmticks &&
                    sg->vgmticks > prev->vgmticks_end)
                    gate_finish(&out->per[ci], active, n_active),
                        n_active = 0;
                else if ((!prev->has_vgmticks_end ||
                          !sg->has_vgmticks) &&
                         sg->ticks > prev->ticks + prev->l)
                    gate_finish(&out->per[ci], active, n_active),
                        n_active = 0;
            }
            if (n_active == cap_active) {
                cap_active = cap_active ? cap_active * 2 : 16;
                active = (size_t *)realloc(
                    active, cap_active * sizeof(size_t));
            }
            active[n_active++] = i;
        }
        gate_finish(&out->per[ci], active, n_active);
        free(active);
    }
    return 0;
}

void gates_free(GateSet *g, int nch)
{
    int ci;
    size_t i;
    for (ci = 0; ci < nch; ci++) {
        for (i = 0; i < g->per[ci].n; i++)
            free(g->per[ci].v[i].idx);
        free(g->per[ci].v);
    }
    memset(g, 0, sizeof *g);
}
