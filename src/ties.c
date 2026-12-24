#include "ties.h"

#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "bank.h"
#include "mmltext.h"
#include "util.h"

/* The Python ValueError text of the last compensate() failure. */
static char ties_error_buf[512];

static void ties_set_error(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(ties_error_buf, sizeof ties_error_buf, fmt, ap);
    va_end(ap);
}

const char *ties_error(void)
{
    return ties_error_buf;
}

typedef struct {
    long volume, length;
} CurveRun;

typedef struct {
    long number;
    CurveRun *runs;
    size_t nruns;
    int used;
    char *replacement;          /* owned or NULL */
    long *padded;               /* padded lengths per run (report) */
    long padded_holds;
} Definition;


typedef struct {
    Definition *v;
    size_t n, cap;
} DefVec;

static Definition *def_find(DefVec *defs, long number)
{
    size_t i;
    for (i = 0; i < defs->n; i++)
        if (defs->v[i].number == number)
            return &defs->v[i];
    return NULL;
}

static Definition *def_add(DefVec *defs, long number)
{
    Definition *def;
    if (defs->n == defs->cap) {
        defs->cap = defs->cap ? defs->cap * 2 : 8;
        defs->v = (Definition *)xrealloc(defs->v,
                                         defs->cap * sizeof *defs->v);
    }
    def = &defs->v[defs->n++];
    memset(def, 0, sizeof *def);
    def->number = number;
    return def;
}

static void defs_free(DefVec *defs)
{
    size_t i;
    for (i = 0; i < defs->n; i++) {
        free(defs->v[i].runs);
        free(defs->v[i].replacement);
        free(defs->v[i].padded);
    }
    free(defs->v);
    memset(defs, 0, sizeof *defs);
}

static int curve_eq(const CurveRun *a, size_t na, const CurveRun *b,
                    size_t nb)
{
    size_t i;
    if (na != nb)
        return 0;
    for (i = 0; i < na; i++)
        if (a[i].volume != b[i].volume || a[i].length != b[i].length)
            return 0;
    return 1;
}

/* _curve(): parse a definition body; -1 on an unsupported shape. */
static int parse_curve(const char *body, size_t body_len, CurveRun **out,
                       size_t *out_n)
{
    /* split on ',' with strip */
    char *copy = xstrndup(body, body_len);
    char **items = NULL;
    size_t nitems = 0, capitems = 0;
    char *p = copy, *q;
    CurveRun *runs = NULL;
    size_t nruns = 0, capruns = 0, i;
    int rc = -1;
    for (;;) {
        char *comma = strchr(p, ',');
        char *item = comma ? xstrndup(p, (size_t)(comma - p))
                           : xstrdup(p);
        /* strip */
        char *s = item, *e;
        while (*s && isspace((unsigned char)*s))
            s++;
        e = s + strlen(s);
        while (e > s && isspace((unsigned char)e[-1]))
            *--e = '\0';
        if (nitems == capitems) {
            capitems = capitems ? capitems * 2 : 8;
            items = (char **)xrealloc(items, capitems * sizeof *items);
        }
        items[nitems++] = xstrdup(s);
        free(item);
        if (!comma)
            break;
        p = comma + 1;
    }
    free(copy);
    if (nitems < 3 || strcmp(items[0], "0") != 0 ||
        strcmp(items[1], "0") != 0) {
        ties_set_error("Unsupported software envelope header");
        goto done;
    }
    for (i = 2; i < nitems; i++) {
        const char *item = items[i];
        long volume, length = 1;
        if (!item[0] || !isxdigit((unsigned char)item[0])) {
            ties_set_error("Unsupported software envelope data");
            goto done;
        }
        if (item[1] == ':') {
            char *end;
            if (!item[2]) {
                ties_set_error("Unsupported software envelope data");
                goto done;
            }
            length = strtol(item + 2, &end, 10);
            if (*end) {
                ties_set_error("Unsupported software envelope data");
                goto done;
            }
        } else if (item[1] != '\0') {
            ties_set_error("Unsupported software envelope data");
            goto done;
        }
        volume = (item[0] >= '0' && item[0] <= '9')
                     ? item[0] - '0'
                     : (tolower((unsigned char)item[0]) - 'a' + 10);
        if (length < 1 || length > 255) {
            ties_set_error("Software envelope hold must be 1..255");
            goto done;
        }
        if (nruns && runs[nruns - 1].volume == volume) {
            runs[nruns - 1].length += length;
        } else {
            if (nruns == capruns) {
                capruns = capruns ? capruns * 2 : 8;
                runs = (CurveRun *)xrealloc(runs,
                                            capruns * sizeof *runs);
            }
            runs[nruns].volume = volume;
            runs[nruns].length = length;
            nruns++;
        }
    }
    rc = 0;
    *out = runs;
    *out_n = nruns;
    runs = NULL;
done:
    free(runs);
    (void)q;
    for (i = 0; i < nitems; i++)
        free(items[i]);
    free(items);
    return rc;
}

/* Scan for (@e(\d+)\s*=\s*\{)([^}]*)(\}) occurrences. Calls the
 * callback with the match span and body span; returns -1 on error. */
typedef int (*DefScanFn)(void *ctx, const char *text, size_t match_start,
                         size_t body_start, size_t body_end,
                         size_t match_end, long number);

static int scan_definitions(const char *text, DefScanFn fn, void *ctx)
{
    size_t i = 0, len = strlen(text);
    while (i < len) {
        if ((text[i] == '@') && i + 1 < len &&
            (text[i + 1] == 'e' || text[i + 1] == 'E')) {
            size_t j = i + 2;
            long number = 0;
            int digits = 0;
            while (j < len && isdigit((unsigned char)text[j])) {
                number = number * 10 + (text[j] - '0');
                j++;
                digits++;
            }
            if (digits) {
                size_t k = j;
                while (k < len && isspace((unsigned char)text[k]))
                    k++;
                if (k < len && text[k] == '=') {
                    k++;
                    while (k < len && isspace((unsigned char)text[k]))
                        k++;
                    if (k < len && text[k] == '{') {
                        size_t body_start = k + 1, body_end = body_start;
                        while (body_end < len && text[body_end] != '}')
                            body_end++;
                        if (body_end < len) {
                            if (fn(ctx, text, i, body_start, body_end,
                                   body_end + 1, number) != 0)
                                return -1;
                            i = body_end + 1;
                            continue;
                        }
                    }
                }
            }
        }
        i++;
    }
    return 0;
}

typedef struct {
    DefVec *defs;
    int failed;
} CollectCtx;

static int collect_fn(void *ctxv, const char *text, size_t match_start,
                      size_t body_start, size_t body_end,
                      size_t match_end, long number)
{
    CollectCtx *ctx = (CollectCtx *)ctxv;
    CurveRun *runs = NULL;
    size_t nruns = 0;
    Definition *existing;
    (void)text;
    (void)match_start;
    (void)match_end;
    if (parse_curve(text + body_start, body_end - body_start, &runs,
                    &nruns) != 0) {
        ctx->failed = 1;
        return -1;
    }
    existing = def_find(ctx->defs, number);
    if (existing) {
        if (!curve_eq(existing->runs, existing->nruns, runs, nruns)) {
            ties_set_error("Conflicting envelope definition @e%ld",
                           number);
            free(runs);
            ctx->failed = 1;
            return -1;
        }
        free(runs);
        return 0;
    }
    {
        Definition *def = def_add(ctx->defs, number);
        def->runs = runs;
        def->nruns = nruns;
    }
    return 0;
}

/* t[-+]?\d+(?:,[-+]?\d+)* fullmatch */
static int dynamic_tempo_match(const char *token)
{
    size_t i = 0, len = strlen(token);
    if (!len || token[0] != 't')
        return 0;
    i = 1;
    for (;;) {
        if (i < len && (token[i] == '-' || token[i] == '+'))
            i++;
        {
            size_t digits = 0;
            while (i < len && isdigit((unsigned char)token[i])) {
                i++;
                digits++;
            }
            if (!digits)
                return 0;
        }
        if (i == len)
            return 1;
        if (token[i] != ',')
            return 0;
        i++;
    }
}

/* @e(\d+) / @(\d+) / v(\d+) / s(\d+) fullmatch helpers */
static int prefixed_number(const char *token, char first, char second,
                           long *value)
{
    size_t i, len = strlen(token);
    if (len < 2 || token[0] != first)
        return 0;
    i = 1;
    if (second) {
        if (token[1] != second)
            return 0;
        i = 2;
    }
    if (i >= len)
        return 0;
    for (; i < len; i++)
        if (!isdigit((unsigned char)token[i]))
            return 0;
    *value = strtol(token + (second ? 2 : 1), NULL, 10);
    return 1;
}

/* [()]\d* fullmatch: fills the amount (default 1). */
static int paren_amount(const char *token, long *amount)
{
    size_t i;
    for (i = 1; token[i]; i++)
        if (!isdigit((unsigned char)token[i]))
            return 0;
    *amount = token[1] ? strtol(token + 1, NULL, 10) : 1;
    return 1;
}

/* ties _NOTE fullmatch on a lowered token; *rest set for a bare r. */
static int ties_note_match(const char *token, int *rest)
{
    size_t i = 0, len = strlen(token);
    int accidental = 0;
    *rest = 0;
    if (!len)
        return 0;
    if (!((token[0] >= 'a' && token[0] <= 'g') || token[0] == 'r'))
        return 0;
    i = 1;
    if (i < len && (token[i] == '+' || token[i] == '#' || token[i] == '-')) {
        accidental = 1;
        i++;
    }
    if (i < len && token[i] == '%')
        i++;
    while (i < len && isdigit((unsigned char)token[i]))
        i++;
    while (i < len && token[i] == '.')
        i++;
    if (i != len)
        return 0;
    *rest = token[0] == 'r' && !accidental;
    return 1;
}

typedef struct {
    int active;
    long env;
    int hardware;
    long volume;
    long binding;
    long start;
    long length;                /* frames */
    long *cuts;
    size_t ncuts, capcuts;
} Chain;

/* Usage records for the milestone-10 report. */
typedef struct {
    long number;
    int text_index;
    char channel;
    long start_step, duration_frames;
    long *tie_frames;
    size_t ntie;
} UsageRec;

typedef struct {
    UsageRec *v;
    size_t n, cap;
    int text_index;
    char channel;
} TieCollect;

static void collect_usage(TieCollect *collect, long number,
                          const Chain *chain)
{
    UsageRec *rec;
    size_t i;
    if (!collect)
        return;
    if (collect->n == collect->cap) {
        collect->cap = collect->cap ? collect->cap * 2 : 8;
        collect->v = (UsageRec *)xrealloc(
            collect->v, collect->cap * sizeof *collect->v);
    }
    rec = &collect->v[collect->n++];
    rec->number = number;
    rec->text_index = collect->text_index;
    rec->channel = collect->channel;
    rec->start_step = chain->start;
    rec->duration_frames = chain->length;
    rec->ntie = chain->ncuts;
    rec->tie_frames = (long *)xmalloc(
        (chain->ncuts ? chain->ncuts : 1) * sizeof *rec->tie_frames);
    for (i = 0; i < chain->ncuts; i++)
        rec->tie_frames[i] = chain->cuts[i];
}

static int active_varying(const DefVec *defs, long number, int hardware,
                          long volume)
{
    const Definition *def;
    if (hardware || volume <= 0)
        return 0;
    def = NULL;
    {
        size_t i;
        for (i = 0; i < defs->n; i++)
            if (defs->v[i].number == number)
                def = &defs->v[i];
    }
    return def && def->nruns > 1;
}

static int chain_finish(DefVec *defs, Chain *chain, long interval,
                        TieCollect *collect)
{
    Definition *def;
    long expected_count, k;
    if (!chain->active || chain->hardware || chain->volume == 0)
        return 0;
    def = def_find(defs, chain->env);
    if (!def) {
        ties_set_error("Undefined software envelope @e%ld", chain->env);
        return -1;
    }
    if (def->nruns < 2)
        return 0;
    /* expected cuts: range(interval, duration, interval) */
    expected_count = 0;
    for (k = interval; k < chain->length; k += interval)
        expected_count++;
    if ((long)chain->ncuts != expected_count) {
        ties_set_error("Nonuniform tied continuations for @e%ld",
                       chain->env);
        return -1;
    }
    for (k = 0; k < expected_count; k++)
        if (chain->cuts[k] != interval + k * interval) {
            ties_set_error("Nonuniform tied continuations for @e%ld",
                           chain->env);
            return -1;
        }
    def->used = 1;
    collect_usage(collect, chain->env, chain);
    return 0;
}

static void chain_reset(Chain *chain)
{
    free(chain->cuts);
    memset(chain, 0, sizeof *chain);
}

static int scan_usages(DefVec *defs, const char *text, long factor,
                       long interval, TieCollect *collect)
{
    AnalyzedMml analyzed;
    size_t t;
    int rc = -1;
    if (analyze_mml(text, 0, &analyzed) != 0)
        return -1;
    for (t = 0; t < analyzed.ntracks; t++) {
        AnalyzedTrack *track = &analyzed.tracks[t];
        TNode **leaves = NULL;
        if (collect)
            collect->channel = track->channel;
        size_t nleaves, i;
        long env = 0, volume = 0, binding = 0;
        int hardware = 0, tied = 0;
        Chain chain;
        memset(&chain, 0, sizeof chain);
        nleaves = tnode_leaves(track->nodes, track->nnodes, &leaves);
        for (i = 0; i < nleaves; i++) {
            char *lower = xstrdup(leaves[i]->text);
            size_t k;
            for (k = 0; lower[k]; k++)
                lower[k] = (char)tolower((unsigned char)lower[k]);
            if (dynamic_tempo_match(lower)) {
                ties_set_error("Dynamic target tempo is unsupported");
                free(lower);
                free(leaves);
                chain_reset(&chain);
                goto done;
            }
            free(lower);
        }
        if (track->channel < '1' || track->channel > '8') {
            free(leaves);
            continue;
        }
        for (i = 0; i < nleaves; i++) {
            const char *token_src = leaves[i]->text;
            char *token = xstrdup(token_src);
            size_t k;
            long number;
            int rest;
            for (k = 0; token[k]; k++)
                token[k] = (char)tolower((unsigned char)token[k]);
            if (dynamic_tempo_match(token)) {
                ties_set_error("Dynamic target tempo is unsupported");
                free(token);
                free(leaves);
                chain_reset(&chain);
                goto done;
            } else if (prefixed_number(token, '@', 'e', &number)) {
                env = number;
                hardware = 0;
                binding++;
            } else if (prefixed_number(token, '@', 0, &number)) {
                env = 0;
                binding++;
            } else if (prefixed_number(token, 'v', 0, &number)) {
                if (volume != number)
                    binding++;
                volume = number;
                hardware = volume == 16;
            } else if ((token[0] == '(' || token[0] == ')') &&
                       paren_amount(token, &number)) {
                long amount = number;
                long next = volume + (token[0] == ')' ? amount : -amount);
                if (next < 0)
                    next = 0;
                if (next > 15)
                    next = 15;
                if (next != volume || hardware)
                    binding++;
                volume = next;
                hardware = 0;
            } else if (prefixed_number(token, 's', 0, &number)) {
                hardware = 1;
                binding++;
            } else if (strcmp(token, "&") == 0) {
                if (!chain.active || tied) {
                    ties_set_error("Unbound tied continuation");
                    free(token);
                    free(leaves);
                    chain_reset(&chain);
                    goto done;
                }
                tied = 1;
            } else if (leaves[i]->end > leaves[i]->start) {
                long length = leaves[i]->end - leaves[i]->start;
                int needs;
                if (!ties_note_match(token, &rest)) {
                    ties_set_error("Unsupported timed target token");
                    free(token);
                    free(leaves);
                    chain_reset(&chain);
                    goto done;
                }
                needs = active_varying(defs, env, hardware, volume) ||
                        (tied && chain.active &&
                         active_varying(defs, chain.env, chain.hardware,
                                        chain.volume));
                if (needs && (leaves[i]->start % factor ||
                              length % factor)) {
                    ties_set_error("Fractional-frame target note is "
                                   "unsupported");
                    free(token);
                    free(leaves);
                    chain_reset(&chain);
                    goto done;
                }
                if (tied) {
                    needs = (chain.active &&
                             active_varying(defs, chain.env, chain.hardware,
                                            chain.volume)) ||
                            active_varying(defs, env, hardware, volume);
                    if (needs && (rest || !chain.active ||
                                  chain.binding != binding ||
                                  chain.env != env ||
                                  chain.hardware != hardware)) {
                        ties_set_error("Envelope binding changes across "
                                       "tied continuation");
                        free(token);
                        free(leaves);
                        chain_reset(&chain);
                        goto done;
                    }
                    if (chain.ncuts == chain.capcuts) {
                        chain.capcuts = chain.capcuts
                                            ? chain.capcuts * 2 : 8;
                        chain.cuts = (long *)xrealloc(
                            chain.cuts, chain.capcuts * sizeof *chain.cuts);
                    }
                    chain.cuts[chain.ncuts++] = chain.length;
                    chain.length += length / factor;
                } else {
                    if (chain_finish(defs, &chain, interval, collect) != 0) {
                        free(token);
                        free(leaves);
                        chain_reset(&chain);
                        goto done;
                    }
                    chain_reset(&chain);
                    if (!rest) {
                        chain.active = 1;
                        chain.env = env;
                        chain.hardware = hardware;
                        chain.volume = volume;
                        chain.binding = binding;
                        chain.start = leaves[i]->start;
                        chain.length = length / factor;
                    }
                }
                tied = 0;
                if (chain.active &&
                    active_varying(defs, env, hardware, volume) &&
                    length > 255) {
                    ties_set_error("Target note exceeds 255-step "
                                   "encoding");
                    free(token);
                    free(leaves);
                    chain_reset(&chain);
                    goto done;
                }
            }
            free(token);
        }
        free(leaves);
        if (tied) {
            ties_set_error("Incomplete tied continuation");
            chain_reset(&chain);
            goto done;
        }
        if (chain_finish(defs, &chain, interval, collect) != 0) {
            chain_reset(&chain);
            goto done;
        }
        chain_reset(&chain);
    }
    rc = 0;
done:
    analyzed_free(&analyzed);
    return rc;
}

typedef struct {
    DefVec *defs;
    StrBuf out;
    size_t copied;
} RewriteCtx;

static int rewrite_fn(void *ctxv, const char *text, size_t match_start,
                      size_t body_start, size_t body_end,
                      size_t match_end, long number)
{
    RewriteCtx *ctx = (RewriteCtx *)ctxv;
    Definition *def = def_find(ctx->defs, number);
    sb_putn(&ctx->out, text + ctx->copied, match_start - ctx->copied);
    sb_putn(&ctx->out, text + match_start, body_start - match_start);
    if (def && def->replacement)
        sb_puts(&ctx->out, def->replacement);
    else
        sb_putn(&ctx->out, text + body_start, body_end - body_start);
    sb_putn(&ctx->out, text + body_end, match_end - body_end);
    ctx->copied = match_end;
    return 0;
}

static int ties_compensate_impl(char **texts, int count, long tempo,
                                TieCollect *tie_collect, TieReport *report)
{
    long factor, interval;
    DefVec defs;
    CollectCtx collect;
    int i, rc = -1;
    size_t d;
    ties_error_buf[0] = '\0';
    if (tempo != 75 && tempo != 225) {
        ties_set_error("Envelope tie compensation supports tempo 75 "
                       "or 225 only");
        return -1;
    }
    factor = tempo / 75;
    interval = 255 / factor;
    memset(&defs, 0, sizeof defs);
    /* tempo consistency + definition collection */
    for (i = 0; i < count; i++) {
        const char *text = texts[i];
        const char *line = text;
        while (*line) {
            const char *eol = strchr(line, '\n');
            size_t len = eol ? (size_t)(eol - line) : strlen(line);
            const char *p = line;
            size_t remain = len;
            while (remain && isspace((unsigned char)*p)) {
                p++;
                remain--;
            }
            if (remain >= 6 && memcmp(p, "#tempo", 6) == 0) {
                /* ^\s*#tempo\s+(\S+) case-insensitive */
                const char *q = p;
                int ok = 1;
                size_t r;
                for (r = 0; r < 6; r++)
                    if (tolower((unsigned char)q[r]) != "#tempo"[r])
                        ok = 0;
                if (ok) {
                    q += 6;
                    if (q < line + len &&
                        isspace((unsigned char)*q)) {
                        char clock[16];
                        size_t cn = 0;
                        /* the \s+ of the Python pattern */
                        while (q < line + len &&
                               isspace((unsigned char)*q))
                            q++;
                        while (q < line + len &&
                               !isspace((unsigned char)*q)) {
                            if (cn < 15)
                                clock[cn++] = *q;
                            q++;
                        }
                        clock[cn] = '\0';
                        if (strcmp(clock, tempo == 225 ? "225" : "75") != 0) {
                            ties_set_error("Conflicting target tempo");
                            goto done;
                        }
                    }
                }
            }
            if (!eol)
                break;
            line = eol + 1;
        }
    }
    memset(&collect, 0, sizeof collect);
    collect.defs = &defs;
    for (i = 0; i < count; i++)
        if (scan_definitions(texts[i], collect_fn, &collect) != 0 ||
            collect.failed)
            goto done;
    for (i = 0; i < count; i++) {
        if (tie_collect)
            tie_collect->text_index = i;
        if (scan_usages(&defs, texts[i], factor, interval,
                        tie_collect) != 0)
            goto done;
    }
    /* replacements for used definitions, ascending number */
    for (;;) {
        Definition *best = NULL;
        for (d = 0; d < defs.n; d++) {
            Definition *def = &defs.v[d];
            if (!def->used || def->replacement)
                continue;
            if (!best || def->number < best->number)
                best = def;
        }
        if (!best)
            break;
        {
            CurveRun *curve = best->runs;
            size_t nruns = best->nruns;
            long full_end = 0, cursor = 0;
            Key **items;
            size_t k;
            char *data;
            StrBuf repl;
            for (k = 0; k < nruns; k++)
                full_end += curve[k].length;
            items = (Key **)xmalloc((nruns ? nruns : 1) * sizeof *items);
            best->padded = (long *)xmalloc(
                (nruns ? nruns : 1) * sizeof *best->padded);
            best->padded_holds = 0;
            for (k = 0; k < nruns; k++) {
                Key **pair = (Key **)xmalloc(2 * sizeof *pair);
                long extra = 0, boundary;
                for (boundary = interval; boundary < full_end;
                     boundary += interval)
                    if (cursor <= boundary &&
                        boundary < cursor + curve[k].length)
                        extra++;
                pair[0] = key_int(curve[k].volume);
                pair[1] = key_int(curve[k].length + extra);
                items[k] = key_tup(pair, 2);
                best->padded[k] = curve[k].length + extra;
                best->padded_holds += extra;
                cursor += curve[k].length;
            }
            {
                Key *key = key_tup(items, nruns);
                data = bank_envelope_data(key);
                key_free(key);
            }
            if (strlen(data) > 220) {
                ties_set_error("Compensated @e%ld exceeds definition "
                               "length budget", best->number);
                free(data);
                goto done;
            }
            sb_init(&repl);
            sb_puts(&repl, " 0, 0, ");
            sb_puts(&repl, data);
            sb_putc(&repl, ' ');
            free(data);
            best->replacement = sb_steal(&repl);
        }
    }
    for (i = 0; i < count; i++) {
        RewriteCtx ctx;
        memset(&ctx, 0, sizeof ctx);
        ctx.defs = &defs;
        sb_init(&ctx.out);
        if (scan_definitions(texts[i], rewrite_fn, &ctx) != 0) {
            sb_free(&ctx.out);
            goto done;
        }
        sb_puts(&ctx.out, texts[i] + ctx.copied);
        free(texts[i]);
        texts[i] = sb_steal(&ctx.out);
    }
    rc = 0;
done:
    if (rc == 0 && report) {
        /* Build the report rows (ascending envelope number,
         * usages grouped in scan order). */
        size_t nrows = 0, ri = 0, u;
        for (d = 0; d < defs.n; d++)
            if (defs.v[d].used)
                nrows++;
        memset(report, 0, sizeof *report);
        report->rows = (TieDefRow *)xmalloc(
            (nrows ? nrows : 1) * sizeof *report->rows);
        report->nrows = nrows;
        for (;;) {
            Definition *best = NULL;
            size_t bd = 0;
            for (d = 0; d < defs.n; d++) {
                Definition *def = &defs.v[d];
                if (!def->used)
                    continue;
                if (best && def->number >= best->number)
                    continue;
                /* skip numbers already emitted */
                {
                    size_t e;
                    int emitted = 0;
                    for (e = 0; e < ri; e++)
                        if (report->rows[e].number == def->number)
                            emitted = 1;
                    if (emitted)
                        continue;
                }
                best = def;
                bd = d;
            }
            if (!best)
                break;
            {
                TieDefRow *row = &report->rows[ri++];
                size_t k, cnt = 0;
                (void)bd;
                row->number = best->number;
                row->nruns = best->nruns;
                row->original = (long *)xmalloc(
                    (best->nruns ? best->nruns : 1) * 2 * sizeof(long));
                row->encoded = (long *)xmalloc(
                    (best->nruns ? best->nruns : 1) * 2 * sizeof(long));
                for (k = 0; k < best->nruns; k++) {
                    row->original[2 * k] = best->runs[k].volume;
                    row->original[2 * k + 1] = best->runs[k].length;
                    row->encoded[2 * k] = best->runs[k].volume;
                    row->encoded[2 * k + 1] =
                        best->padded ? best->padded[k]
                                     : best->runs[k].length;
                }
                row->padded_holds = best->padded_holds;
                if (tie_collect) {
                    for (u = 0; u < tie_collect->n; u++)
                        if (tie_collect->v[u].number == best->number)
                            cnt++;
                }
                row->nusages = cnt;
                row->usages = (TieUsage *)xmalloc(
                    (cnt ? cnt : 1) * sizeof *row->usages);
                cnt = 0;
                if (tie_collect) {
                    for (u = 0; u < tie_collect->n; u++) {
                        UsageRec *rec = &tie_collect->v[u];
                        TieUsage *usage;
                        size_t t;
                        if (rec->number != best->number)
                            continue;
                        usage = &row->usages[cnt++];
                        usage->text_index = rec->text_index;
                        usage->channel = rec->channel;
                        usage->start_step = rec->start_step;
                        usage->duration_frames = rec->duration_frames;
                        usage->ntie = rec->ntie;
                        usage->tie_frames = (long *)xmalloc(
                            (rec->ntie ? rec->ntie : 1) *
                            sizeof *usage->tie_frames);
                        for (t = 0; t < rec->ntie; t++)
                            usage->tie_frames[t] = rec->tie_frames[t];
                    }
                }
                report->affected_usages += (long)row->nusages;
            }
        }
    }
    defs_free(&defs);
    return rc;
}

int ties_compensate(char **texts, int count, long tempo)
{
    return ties_compensate_impl(texts, count, tempo, NULL, NULL);
}

int ties_compensate_r(char **texts, int count, long tempo,
                      TieReport *report)
{
    TieCollect collect;
    int rc;
    size_t i;
    memset(&collect, 0, sizeof collect);
    rc = ties_compensate_impl(texts, count, tempo, &collect, report);
    for (i = 0; i < collect.n; i++)
        free(collect.v[i].tie_frames);
    free(collect.v);
    return rc;
}

void ties_report_free(TieReport *report)
{
    size_t i, u;
    if (!report)
        return;
    for (i = 0; i < report->nrows; i++) {
        free(report->rows[i].original);
        free(report->rows[i].encoded);
        for (u = 0; u < report->rows[i].nusages; u++)
            free(report->rows[i].usages[u].tie_frames);
        free(report->rows[i].usages);
    }
    free(report->rows);
    memset(report, 0, sizeof *report);
}
