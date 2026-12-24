/*
 * relmac.c - the current (non-v110) mml_macros.compress_macros()
 * pipeline: mml_relative_state.normalize(), mml_macro_phrases
 * .prepare(), the macro selection of py/mml_macros.py,
 * mml_relative_state.compact_callers() and the signature() check.
 * Used by blueprint rendering, where production_policy.macro_mode
 * is still at its 'current' default.
 */
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mmltext.h"
#include "relmac.h"
#include "util.h"

#define GROW(arr, n, cap)                                                  \
    do {                                                                   \
        if ((n) >= (cap)) {                                                \
            (cap) = (cap) ? (cap) * 2 : 8;                                 \
            (arr) = xrealloc((arr), (cap) * sizeof *(arr));                \
        }                                                                  \
    } while (0)

/* ---------------------------------------------------------------- */
/* PNode helpers.                                                   */
/* ---------------------------------------------------------------- */

static PNode node_dup(const PNode *node)
{
    PNode copy;
    size_t i;
    memset(&copy, 0, sizeof copy);
    copy.is_loop = node->is_loop;
    copy.count = node->count;
    copy.text = node->text ? xstrdup(node->text) : NULL;
    for (i = 0; i < node->nchildren; i++)
        pnode_push(&copy, node_dup(&node->children[i]));
    return copy;
}

static PNode *forest_dup(const PNode *nodes, size_t n)
{
    PNode *out = xmalloc((n ? n : 1) * sizeof *out);
    size_t i;
    for (i = 0; i < n; i++)
        out[i] = node_dup(&nodes[i]);
    return out;
}

static void forest_free(PNode *nodes, size_t n)
{
    if (nodes)
        pnode_free_forest(nodes, n);
}

static int node_eq(const PNode *a, const PNode *b)
{
    size_t i;
    if (a->is_loop != b->is_loop)
        return 0;
    if (!a->is_loop)
        return strcmp(a->text, b->text) == 0;
    if (a->count != b->count || a->nchildren != b->nchildren)
        return 0;
    for (i = 0; i < a->nchildren; i++)
        if (!node_eq(&a->children[i], &b->children[i]))
            return 0;
    return 1;
}

static int forest_eq(const PNode *a, size_t na, const PNode *b, size_t nb)
{
    size_t i;
    if (na != nb)
        return 0;
    for (i = 0; i < na; i++)
        if (!node_eq(&a[i], &b[i]))
            return 0;
    return 1;
}

/* Join _text() of a forest with single spaces. */
static char *forest_text(const PNode *nodes, size_t n)
{
    StrBuf out;
    size_t i;
    sb_init(&out);
    for (i = 0; i < n; i++) {
        char *t = pnode_text(&nodes[i]);
        if (i)
            sb_putc(&out, ' ');
        sb_puts(&out, t);
        free(t);
    }
    return out.buf ? out.buf : xstrdup("");
}

/* ---------------------------------------------------------------- */
/* Parts (structured_macros.parts_from / emit), mirrored from the   */
/* decompose implementation in blueprint.c.                         */
/* ---------------------------------------------------------------- */

typedef struct {
    int is_track;
    char *line;
    char channel;
    PNode *nodes;
    size_t n_nodes;
} RPart;

typedef struct {
    char **numbers;
    char **bodies;
    size_t n, cap;
} RDefs;

static const char *rdefs_find(const RDefs *defs, const char *number)
{
    size_t i;
    for (i = 0; i < defs->n; i++)
        if (strcmp(defs->numbers[i], number) == 0)
            return defs->bodies[i];
    return NULL;
}

static char *rexpand_macros(const RDefs *defs, const char *body,
                            char **stack, size_t n_stack, int *ok)
{
    StrBuf out;
    const char *p = body;
    sb_init(&out);
    *ok = 1;
    while (*p) {
        if (*p == '*' && isdigit((unsigned char)p[1])) {
            size_t len = 1, i;
            char number[24];
            const char *replacement;
            int recursive = 0;
            while (isdigit((unsigned char)p[len]))
                len++;
            if (isalnum((unsigned char)p[len]) || p[len] == '_') {
                sb_putc(&out, *p++);
                continue;
            }
            snprintf(number, sizeof number, "%.*s", (int)(len - 1),
                     p + 1);
            replacement = rdefs_find(defs, number);
            for (i = 0; i < n_stack; i++)
                if (strcmp(stack[i], number) == 0)
                    recursive = 1;
            if (!replacement || recursive) {
                sb_free(&out);
                *ok = 0;
                return NULL;
            }
            {
                char **new_stack = xmalloc((n_stack + 1) *
                                           sizeof(char *));
                char *expanded;
                for (i = 0; i < n_stack; i++)
                    new_stack[i] = stack[i];
                new_stack[n_stack] = number;
                expanded = rexpand_macros(defs, replacement, new_stack,
                                          n_stack + 1, ok);
                free(new_stack);
                if (!expanded) {
                    sb_free(&out);
                    return NULL;
                }
                sb_puts(&out, expanded);
                free(expanded);
            }
            p += len;
        } else {
            sb_putc(&out, *p++);
        }
    }
    return out.buf ? out.buf : xstrdup("");
}

static void rparts_free(RPart *parts, size_t n)
{
    size_t i;
    if (!parts)
        return;
    for (i = 0; i < n; i++) {
        free(parts[i].line);
        forest_free(parts[i].nodes, parts[i].n_nodes);
    }
    free(parts);
}

/* parts_from(): 0 on success. */
static int rparts_from(const char *text, RPart **out_parts,
                       size_t *out_n, int *out_rhythm)
{
    RDefs defs;
    StrBuf plain;
    RPart *parts = NULL;
    size_t n_parts = 0, cap_parts = 0;
    const char *p = text;
    int rhythm = 0;
    memset(&defs, 0, sizeof defs);
    sb_init(&plain);
    while (*p) {
        int at_line_start = (p == text || p[-1] == '\n');
        if (at_line_start && *p == '*') {
            const char *q = p + 1;
            char number[24];
            size_t ni = 0;
            while (isdigit((unsigned char)*q) && ni < 20)
                number[ni++] = *q++;
            number[ni] = 0;
            if (ni > 0) {
                while (*q == ' ' || *q == '\t')
                    q++;
                if (*q == '=') {
                    q++;
                    while (*q == ' ' || *q == '\t')
                        q++;
                    if (*q == '{') {
                        const char *close = strchr(q, '}');
                        if (close) {
                            const char *r = close + 1;
                            while (*r == ' ' || *r == '\t' ||
                                   *r == '\r')
                                r++;
                            if (*r == '\n' || *r == 0) {
                                GROW(defs.numbers, defs.n, defs.cap);
                                defs.bodies = xrealloc(
                                    defs.bodies,
                                    defs.cap * sizeof(char *));
                                defs.numbers[defs.n] = xstrdup(number);
                                defs.bodies[defs.n] =
                                    xstrndup(q + 1,
                                             (size_t)(close - q - 1));
                                defs.n++;
                                p = close + 1;
                                while (*p &&
                                       isspace((unsigned char)*p))
                                    p++;
                                continue;
                            }
                        }
                    }
                }
            }
        }
        sb_putc(&plain, *p++);
    }
    {
        const char *q = strstr(text, "#opll_mode");
        rhythm = q && (q[10] == ' ' || q[10] == '\t') && q[11] == '1' &&
                 (q[12] == 0 || q[12] == '\n' || q[12] == ' ' ||
                  q[12] == '\t' || q[12] == '\r');
    }
    {
        char *copy = plain.buf ? plain.buf : xstrdup("");
        char *cursor = copy;
        int ok = 1;
        while (1) {
            char *eol = strchr(cursor, '\n');
            size_t len = eol ? (size_t)(eol - cursor) : strlen(cursor);
            char *line = xstrndup(cursor, len);
            unsigned char c0 = (unsigned char)line[0];
            if (len >= 2 &&
                ((c0 >= '1' && c0 <= '9') || (c0 >= 'a' && c0 <= 'h') ||
                 (c0 >= 'A' && c0 <= 'H')) &&
                isspace((unsigned char)line[1])) {
                size_t bi = 1;
                char *expanded;
                char ch = (char)tolower(c0);
                int mok;
                while (isspace((unsigned char)line[bi]))
                    bi++;
                expanded = rexpand_macros(&defs, line + bi, NULL, 0,
                                          &mok);
                free(line);
                if (!expanded) {
                    ok = 0;
                    break;
                }
                if (n_parts && parts[n_parts - 1].is_track &&
                    parts[n_parts - 1].channel == ch) {
                    RPart *prev = &parts[n_parts - 1];
                    StrBuf merged;
                    sb_init(&merged);
                    sb_puts(&merged, prev->line);
                    sb_putc(&merged, ' ');
                    sb_puts(&merged, expanded);
                    free(prev->line);
                    free(expanded);
                    prev->line = merged.buf;
                } else {
                    RPart *part;
                    GROW(parts, n_parts, cap_parts);
                    part = &parts[n_parts++];
                    memset(part, 0, sizeof *part);
                    part->is_track = 1;
                    part->channel = ch;
                    part->line = expanded;
                }
            } else {
                RPart *part;
                GROW(parts, n_parts, cap_parts);
                part = &parts[n_parts++];
                memset(part, 0, sizeof *part);
                part->is_track = 0;
                part->line = line;
            }
            if (!eol)
                break;
            cursor = eol + 1;
            if (*cursor == 0)
                break;
        }
        free(copy);
        if (!ok) {
            rparts_free(parts, n_parts);
            return -1;
        }
    }
    {
        size_t i;
        for (i = 0; i < n_parts; i++) {
            if (!parts[i].is_track)
                continue;
            {
                PNode *root = mparse(parts[i].line,
                                     rhythm && parts[i].channel == 'f',
                                     0);
                if (!root) {
                    rparts_free(parts, n_parts);
                    return -1;
                }
                parts[i].nodes = root->children;
                parts[i].n_nodes = root->nchildren;
                root->children = NULL;
                root->nchildren = 0;
                pnode_free(root);
            }
        }
        for (i = 0; i < defs.n; i++) {
            free(defs.numbers[i]);
            free(defs.bodies[i]);
        }
        free(defs.numbers);
        free(defs.bodies);
    }
    *out_parts = parts;
    *out_n = n_parts;
    *out_rhythm = rhythm;
    return 0;
}

/* emit() with no definitions (all callers here pass []). */
static char *rparts_emit(RPart *parts, size_t n_parts)
{
    StrBuf out;
    size_t i;
    sb_init(&out);
    for (i = 0; i < n_parts; i++) {
        RPart *part = &parts[i];
        if (!part->is_track) {
            sb_puts(&out, part->line);
            sb_putc(&out, '\n');
            continue;
        }
        {
            char *text = forest_text(part->nodes, part->n_nodes);
            const char *p = text;
            StrBuf line;
            sb_init(&line);
            sb_putc(&line, part->channel);
            sb_putc(&line, ' ');
            while (*p) {
                const char *start;
                size_t wlen;
                while (*p && isspace((unsigned char)*p))
                    p++;
                if (!*p)
                    break;
                start = p;
                while (*p && !isspace((unsigned char)*p))
                    p++;
                wlen = (size_t)(p - start);
                if (line.len + wlen + 1 > 120) {
                    while (line.len > 0 &&
                           line.buf[line.len - 1] == ' ')
                        line.buf[--line.len] = 0;
                    sb_puts(&out, line.buf);
                    sb_putc(&out, '\n');
                    sb_reset(&line);
                    sb_putc(&line, part->channel);
                    sb_putc(&line, ' ');
                }
                sb_putn(&line, start, wlen);
                sb_putc(&line, ' ');
            }
            free(text);
            while (line.len > 0 && line.buf[line.len - 1] == ' ')
                line.buf[--line.len] = 0;
            sb_puts(&out, line.buf ? line.buf : "");
            sb_putc(&out, '\n');
            sb_free(&line);
        }
    }
    return out.buf ? out.buf : xstrdup("");
}

/* ---------------------------------------------------------------- */
/* mml_relative_state: _step / _table / _end over the o and v       */
/* domains (None plus 1..8 for o, 0..15 for v).                     */
/* ---------------------------------------------------------------- */

/* State value: ok=0 represents None. */
typedef struct {
    int value;
    int ok;
} RVal;

typedef struct {
    RVal o, v;
} RState;

static int domain_size(char key) { return key == 'o' ? 9 : 17; }

static int value_in_domain(char key, int value)
{
    return key == 'o' ? (value >= 1 && value <= 8)
                      : (value >= 0 && value <= 15);
}

static int val_to_idx(char key, RVal v)
{
    if (!v.ok)
        return 0;
    return key == 'o' ? v.value : v.value + 1;
}

static RVal idx_to_val(char key, int idx)
{
    RVal v;
    if (idx == 0) {
        v.value = 0;
        v.ok = 0;
        return v;
    }
    v.ok = 1;
    v.value = key == 'o' ? idx : idx - 1;
    return v;
}

/* fullmatch of key([-+]?\d+) case-insensitively; on match returns 1
 * and sets *number. */
static int absolute_match(const char *token, char key, long *number)
{
    const char *p = token;
    int neg = 0;
    long value = 0;
    if (tolower((unsigned char)*p) != key)
        return 0;
    p++;
    if (*p == '+' || *p == '-') {
        neg = (*p == '-');
        p++;
    }
    if (!isdigit((unsigned char)*p))
        return 0;
    while (isdigit((unsigned char)*p)) {
        value = value * 10 + (*p - '0');
        p++;
    }
    if (*p)
        return 0;
    *number = neg ? -value : value;
    return 1;
}

/* fullmatch of [()]\d* ; returns the delta for key 'v' (0 if the
 * token is not of that form). */
static int paren_delta(const char *token, long *delta)
{
    const char *p = token;
    long value = 0;
    int any = 0;
    if (*p != '(' && *p != ')')
        return 0;
    p++;
    while (isdigit((unsigned char)*p)) {
        value = value * 10 + (*p - '0');
        any = 1;
        p++;
    }
    if (*p)
        return 0;
    if (!any)
        value = 1;
    *delta = value * (token[0] == ')' ? 1 : -1);
    return 1;
}

static RVal step_value(const char *token, char key, RVal value)
{
    long number, delta = 0;
    if (absolute_match(token, key, &number)) {
        RVal out;
        if (value_in_domain(key, (int)number)) {
            out.value = (int)number;
            out.ok = 1;
        } else {
            out.value = 0;
            out.ok = 0;
        }
        return out;
    }
    if (key == 'o' && (strcmp(token, "<") == 0 ||
                       strcmp(token, ">") == 0))
        delta = token[0] == '>' ? 1 : -1;
    else if (key == 'v')
        paren_delta(token, &delta);
    if (!delta)
        return value;
    {
        RVal out;
        int changed;
        if (!value.ok) {
            out.value = 0;
            out.ok = 0;
            return out;
        }
        changed = value.value + (int)delta;
        if (value_in_domain(key, changed)) {
            out.value = changed;
            out.ok = 1;
        } else {
            out.value = 0;
            out.ok = 0;
        }
        return out;
    }
}

/* Transfer table for a forest under one key: out[i] = domain index
 * after the sequence, for each starting domain index i. */
static void transfer_table(const PNode *nodes, size_t n, char key,
                           int *out)
{
    int d = domain_size(key);
    int i;
    size_t k;
    for (i = 0; i < d; i++)
        out[i] = i;
    for (k = 0; k < n; k++) {
        const PNode *node = &nodes[k];
        int table[17];
        if (node->is_loop) {
            int body[17], base[17], res[17];
            long count = node->count;
            transfer_table(node->children, node->nchildren, key, body);
            for (i = 0; i < d; i++) {
                base[i] = body[i];
                res[i] = i;
            }
            while (count) {
                if (count & 1)
                    for (i = 0; i < d; i++)
                        res[i] = base[res[i]];
                {
                    int squared[17];
                    for (i = 0; i < d; i++)
                        squared[i] = base[base[i]];
                    for (i = 0; i < d; i++)
                        base[i] = squared[i];
                }
                count >>= 1;
            }
            for (i = 0; i < d; i++)
                table[i] = res[i];
        } else {
            for (i = 0; i < d; i++)
                table[i] = val_to_idx(key, step_value(
                    node->text, key, idx_to_val(key, i)));
        }
        {
            int next[17];
            for (i = 0; i < d; i++)
                next[i] = table[out[i]];
            for (i = 0; i < d; i++)
                out[i] = next[i];
        }
    }
}

static RState end_state(const PNode *nodes, size_t n, RState state)
{
    int table[17];
    RState out;
    transfer_table(nodes, n, 'o', table);
    out.o = idx_to_val('o', table[val_to_idx('o', state.o)]);
    transfer_table(nodes, n, 'v', table);
    out.v = idx_to_val('v', table[val_to_idx('v', state.v)]);
    return out;
}

/* ---------------------------------------------------------------- */
/* normalize(): rewrite absolute o/v setters as relative steps      */
/* when the previous value is known. hw: -1 unknown, 0 fixed, 1     */
/* hardware envelope.                                               */
/* ---------------------------------------------------------------- */

/* fullmatch ([ov])([-+]?\d+) case-insensitively. */
static int setter_match(const char *token, char *key, long *value)
{
    char k = (char)tolower((unsigned char)token[0]);
    if (k != 'o' && k != 'v')
        return 0;
    if (absolute_match(token, k, value)) {
        *key = k;
        return 1;
    }
    return 0;
}

static int fullmatch_s_num(const char *token)
{
    const char *p = token;
    if (tolower((unsigned char)*p) != 's')
        return 0;
    p++;
    if (!isdigit((unsigned char)*p))
        return 0;
    while (isdigit((unsigned char)*p))
        p++;
    return *p == 0;
}

static int fullmatch_paren(const char *token)
{
    long delta;
    return paren_delta(token, &delta);
}

static void norm_walk(const PNode *nodes, size_t n, RState *state_io,
                      int *hw_io, PNode **out_nodes, size_t *out_n)
{
    PNode *result = NULL;
    size_t nres = 0, capres = 0;
    RState state = *state_io;
    int hw = *hw_io;
    size_t i;
    for (i = 0; i < n; i++) {
        const PNode *node = &nodes[i];
        char key;
        long value;
        if (node->is_loop) {
            PNode *body = NULL;
            size_t nbody = 0;
            RState inner;
            int inner_hw = -1;
            PNode loop;
            inner.o.value = 0; inner.o.ok = 0;
            inner.v.value = 0; inner.v.ok = 0;
            norm_walk(node->children, node->nchildren, &inner,
                      &inner_hw, &body, &nbody);
            memset(&loop, 0, sizeof loop);
            loop.is_loop = 1;
            loop.count = node->count;
            loop.children = body;
            loop.nchildren = nbody;
            loop.capchildren = nbody;
            GROW(result, nres, capres);
            result[nres++] = loop;
            state = end_state(node, 1, state);
            hw = -1;
            continue;
        }
        if (setter_match(node->text, &key, &value)) {
            RVal previous = key == 'o' ? state.o : state.v;
            const char *emitted = node->text;
            char relbuf[40];
            int suppress = 0;
            if (previous.ok &&
                value_in_domain(key, (int)value)) {
                long delta = value - previous.value;
                if (key == 'v' && delta == 0 && hw != 0) {
                    /* keep the absolute spelling */
                } else if (delta == 0) {
                    suppress = 1;
                } else {
                    long a = delta > 0 ? delta : -delta, j;
                    char c = key == 'o' ? (delta > 0 ? '>' : '<')
                                        : (delta > 0 ? ')' : '(');
                    for (j = 0; j < a && j < 39; j++)
                        relbuf[j] = c;
                    relbuf[a < 39 ? a : 39] = 0;
                    emitted = relbuf;
                }
            }
            if (!suppress) {
                if (emitted == relbuf) {
                    /* one token per step character */
                    const char *p;
                    for (p = relbuf; *p; p++) {
                        PNode token;
                        char one[2];
                        memset(&token, 0, sizeof token);
                        one[0] = *p;
                        one[1] = 0;
                        token.text = xstrdup(one);
                        GROW(result, nres, capres);
                        result[nres++] = token;
                    }
                } else {
                    PNode token;
                    memset(&token, 0, sizeof token);
                    token.text = xstrdup(node->text);
                    GROW(result, nres, capres);
                    result[nres++] = token;
                }
            }
            if (key == 'v')
                hw = 0;
        } else {
            PNode token;
            memset(&token, 0, sizeof token);
            token.text = xstrdup(node->text);
            GROW(result, nres, capres);
            result[nres++] = token;
            if (fullmatch_s_num(node->text))
                hw = 1;
            else if (fullmatch_paren(node->text))
                hw = 0;
        }
        {
            RState next;
            next.o = step_value(node->text, 'o', state.o);
            next.v = step_value(node->text, 'v', state.v);
            state = next;
        }
    }
    *state_io = state;
    *hw_io = hw;
    *out_nodes = result;
    *out_n = nres;
}

static char *rel_normalize(const char *text)
{
    RPart *parts = NULL;
    size_t n_parts = 0, i;
    int rhythm = 0;
    /* per-channel states, indexed by channel char */
    RState states[256];
    int hw_states[256];
    char *result;
    memset(states, 0, sizeof states);
    for (i = 0; i < 256; i++)
        hw_states[i] = 0;
    if (rparts_from(text, &parts, &n_parts, &rhythm) != 0)
        return NULL;
    for (i = 0; i < n_parts; i++) {
        RPart *part = &parts[i];
        unsigned char ch;
        PNode *rewritten = NULL;
        size_t nrewritten = 0;
        if (!part->is_track)
            continue;
        ch = (unsigned char)part->channel;
        if (rhythm && part->channel == 'f')
            continue;
        norm_walk(part->nodes, part->n_nodes, &states[ch],
                  &hw_states[ch], &rewritten, &nrewritten);
        forest_free(part->nodes, part->n_nodes);
        part->nodes = rewritten;
        part->n_nodes = nrewritten;
    }
    result = rparts_emit(parts, n_parts);
    rparts_free(parts, n_parts);
    return result;
}

/* ---------------------------------------------------------------- */
/* mml_macro_phrases: shape / contexts / summaries / extend /       */
/* classify / prepare.                                              */
/* ---------------------------------------------------------------- */

typedef struct {
    int attacks, timed, sounding;
    int first_tied;             /* -1 None, 0, 1 */
    int pending, last_rest;
} Shape;

/* fullmatch of _NOTE / _RHYTHM_NOTE (case-insensitive). */
static int note_match(const char *token, int rhythm)
{
    const char *p = token;
    if (rhythm) {
        if (tolower((unsigned char)*p) == 'r') {
            p++;
        } else {
            if (!strchr("bsmchBSMCH", *p))
                return 0;
            while (*p && strchr("bsmchBSMCH", *p))
                p++;
        }
        if (*p == '%') {
            p++;
            if (!isdigit((unsigned char)*p))
                return 0;
            while (isdigit((unsigned char)*p))
                p++;
        } else if (isdigit((unsigned char)*p)) {
            while (isdigit((unsigned char)*p))
                p++;
        } else if (*p == ':') {
            p++;
        }
        while (*p == '.')
            p++;
        return *p == 0;
    }
    {
        char c = (char)tolower((unsigned char)*p);
        if (!((c >= 'a' && c <= 'g') || c == 'r'))
            return 0;
        p++;
        if (*p == '+' || *p == '#' || *p == '-')
            p++;
        if (*p == '%') {
            p++;
            if (!isdigit((unsigned char)*p))
                return 0;
            while (isdigit((unsigned char)*p))
                p++;
        } else {
            while (isdigit((unsigned char)*p))
                p++;
        }
        while (*p == '.')
            p++;
        return *p == 0;
    }
}

static Shape shape_of(const PNode *nodes, size_t n, int rhythm,
                      int incoming_tie)
{
    Shape s;
    size_t i;
    s.attacks = s.timed = s.sounding = 0;
    s.first_tied = -1;
    s.pending = incoming_tie;
    s.last_rest = 0;
    for (i = 0; i < n; i++) {
        const PNode *node = &nodes[i];
        if (node->is_loop) {
            long reps = node->count < 2 ? node->count : 2, r;
            for (r = 0; r < reps; r++) {
                Shape sub = shape_of(node->children, node->nchildren,
                                     rhythm, s.pending);
                s.attacks = s.attacks + sub.attacks > 2
                                ? 2 : s.attacks + sub.attacks;
                s.timed = s.timed + sub.timed > 2
                              ? 2 : s.timed + sub.timed;
                s.sounding = s.sounding + sub.sounding > 2
                                 ? 2 : s.sounding + sub.sounding;
                if (s.first_tied == -1)
                    s.first_tied = sub.first_tied;
                s.pending = sub.pending;
                if (sub.timed)
                    s.last_rest = sub.last_rest;
            }
        } else if (!rhythm && strcmp(node->text, "&") == 0) {
            s.pending = 1;
        } else if (note_match(node->text, rhythm)) {
            int rest = tolower((unsigned char)node->text[0]) == 'r';
            s.timed = s.timed + 1 > 2 ? 2 : s.timed + 1;
            if (!rest) {
                if (s.first_tied == -1)
                    s.first_tied = s.pending;
                s.sounding = s.sounding + 1 > 2 ? 2 : s.sounding + 1;
                s.attacks = s.attacks + (s.pending ? 0 : 1) > 2
                                ? 2 : s.attacks + (s.pending ? 0 : 1);
            }
            s.pending = 0;
            s.last_rest = rest;
        }
    }
    return s;
}

static Shape shape_extend(Shape left, Shape right)
{
    Shape s;
    s.attacks = left.attacks + right.attacks > 2
                    ? 2 : left.attacks + right.attacks;
    s.timed = left.timed + right.timed > 2
                  ? 2 : left.timed + right.timed;
    s.sounding = left.sounding + right.sounding > 2
                     ? 2 : left.sounding + right.sounding;
    s.first_tied = left.first_tied != -1 ? left.first_tied
                                         : right.first_tied;
    s.pending = right.pending;
    s.last_rest = right.timed ? right.last_rest : left.last_rest;
    return s;
}

static int shape_classify(Shape row, int following_tie, int root,
                          int at_end)
{
    if (!row.sounding || row.first_tied == 1 || row.pending)
        return 0;
    if (!row.last_rest && (following_tie || (at_end && !root)))
        return 0;
    if (row.attacks >= 2)
        return 2;
    return (row.attacks == 1 && row.timed >= 2) ? 1 : 0;
}

/* changes_default_length(): any token l(?:%\d+|\d+)\.* anywhere. */
static int changes_default_length(const PNode *nodes, size_t n)
{
    size_t i;
    for (i = 0; i < n; i++) {
        const PNode *node = &nodes[i];
        const char *p;
        if (node->is_loop) {
            if (changes_default_length(node->children,
                                       node->nchildren))
                return 1;
            continue;
        }
        p = node->text;
        if (tolower((unsigned char)p[0]) != 'l')
            continue;
        p++;
        if (*p == '%') {
            p++;
            if (!isdigit((unsigned char)*p))
                continue;
            while (isdigit((unsigned char)*p))
                p++;
        } else {
            if (!isdigit((unsigned char)*p))
                continue;
            while (isdigit((unsigned char)*p))
                p++;
        }
        while (*p == '.')
            p++;
        if (*p == 0)
            return 1;
    }
    return 0;
}

/* A group of nodes in prepare(): a forest slice. */
typedef struct {
    PNode *nodes;
    size_t n;
} Group;

static void groups_free(Group *groups, size_t n)
{
    size_t i;
    if (!groups)
        return;
    for (i = 0; i < n; i++)
        forest_free(groups[i].nodes, groups[i].n);
    free(groups);
}

static int group_eq(const Group *a, const Group *b)
{
    return forest_eq(a->nodes, a->n, b->nodes, b->n);
}

static PNode *prepare_visit(const PNode *nodes, size_t n,
                            int percussion, size_t *out_n)
{
    Group *groups = NULL;
    size_t n_groups = 0, cap_groups = 0;
    PNode *pending = NULL;
    size_t n_pending = 0, cap_pending = 0;
    PNode *result = NULL;
    size_t n_result = 0, cap_result = 0;
    size_t i, index;
    for (i = 0; i < n; i++) {
        PNode node = node_dup(&nodes[i]);
        int closes;
        if (node.is_loop) {
            size_t nbody = 0;
            PNode *body = prepare_visit(node.children, node.nchildren,
                                        percussion, &nbody);
            forest_free(node.children, node.nchildren);
            node.children = body;
            node.nchildren = nbody;
            node.capchildren = nbody;
        }
        closes = node.is_loop ||
                 (!node.is_loop && note_match(node.text, percussion));
        GROW(pending, n_pending, cap_pending);
        pending[n_pending++] = node;
        if (closes) {
            GROW(groups, n_groups, cap_groups);
            groups[n_groups].nodes = pending;
            groups[n_groups].n = n_pending;
            n_groups++;
            pending = NULL;
            n_pending = cap_pending = 0;
        }
    }
    if (n_pending) {
        GROW(groups, n_groups, cap_groups);
        groups[n_groups].nodes = pending;
        groups[n_groups].n = n_pending;
        n_groups++;
        pending = NULL;
        n_pending = cap_pending = 0;
    }
    index = 0;
    while (index < n_groups) {
        size_t best_width = 0, best_count = 0;
        long best_saving = 0;
        PNode *best_chunks = NULL;
        size_t n_best_chunks = 0;
        size_t max_width = (n_groups - index) / 2;
        size_t width;
        if (max_width > 24)
            max_width = 24;
        for (width = 1; width <= max_width; width++) {
            size_t count = 1, j;
            int equal = 1;
            PNode *body = NULL;
            size_t n_body = 0, cap_body = 0;
            Shape stats;
            PNode *chunks = NULL;
            size_t n_chunks = 0, cap_chunks = 0;
            size_t remaining;
            char *original, *chunk_text;
            long saving;
            while (equal) {
                size_t base = index + count * width;
                if (base + width > n_groups)
                    break;
                for (j = 0; j < width; j++)
                    if (!group_eq(&groups[base + j],
                                  &groups[index + j])) {
                        equal = 0;
                        break;
                    }
                if (equal)
                    count++;
            }
            if (count < 2)
                continue;
            for (j = 0; j < width; j++) {
                size_t k;
                for (k = 0; k < groups[index + j].n; k++) {
                    GROW(body, n_body, cap_body);
                    body[n_body++] =
                        node_dup(&groups[index + j].nodes[k]);
                }
            }
            if (changes_default_length(body, n_body)) {
                forest_free(body, n_body);
                continue;
            }
            stats = shape_of(body, n_body, percussion, 0);
            if (!stats.timed || stats.pending) {
                forest_free(body, n_body);
                continue;
            }
            remaining = count;
            while (remaining) {
                size_t reps = remaining > 255 ? 255 : remaining;
                if (reps > 1) {
                    PNode loop;
                    memset(&loop, 0, sizeof loop);
                    loop.is_loop = 1;
                    loop.count = (long)reps;
                    loop.children = forest_dup(body, n_body);
                    loop.nchildren = n_body;
                    loop.capchildren = n_body;
                    GROW(chunks, n_chunks, cap_chunks);
                    chunks[n_chunks++] = loop;
                } else {
                    size_t k;
                    for (k = 0; k < n_body; k++) {
                        GROW(chunks, n_chunks, cap_chunks);
                        chunks[n_chunks++] = node_dup(&body[k]);
                    }
                }
                remaining -= reps;
            }
            {
                /* original text over width*count groups */
                StrBuf ob;
                size_t g;
                sb_init(&ob);
                for (g = index; g < index + width * count; g++) {
                    size_t k;
                    for (k = 0; k < groups[g].n; k++) {
                        char *t = pnode_text(&groups[g].nodes[k]);
                        if (ob.len)
                            sb_putc(&ob, ' ');
                        sb_puts(&ob, t);
                        free(t);
                    }
                }
                original = ob.buf ? ob.buf : xstrdup("");
            }
            chunk_text = forest_text(chunks, n_chunks);
            saving = (long)strlen(original) - (long)strlen(chunk_text);
            free(original);
            free(chunk_text);
            if (saving > 0 && (!best_width || saving > best_saving)) {
                forest_free(best_chunks, n_best_chunks);
                best_chunks = chunks;
                n_best_chunks = n_chunks;
                best_saving = saving;
                best_width = width;
                best_count = count;
            } else {
                forest_free(chunks, n_chunks);
            }
            forest_free(body, n_body);
        }
        if (best_width) {
            size_t k;
            for (k = 0; k < n_best_chunks; k++) {
                GROW(result, n_result, cap_result);
                result[n_result++] = best_chunks[k];
            }
            free(best_chunks);
            index += best_width * best_count;
        } else {
            size_t k;
            for (k = 0; k < groups[index].n; k++) {
                GROW(result, n_result, cap_result);
                result[n_result++] = node_dup(&groups[index].nodes[k]);
            }
            index += 1;
        }
    }
    groups_free(groups, n_groups);
    *out_n = n_result;
    return result;
}

static char *rel_prepare(const char *text)
{
    RPart *parts = NULL;
    size_t n_parts = 0, i;
    int rhythm = 0;
    char *result;
    if (rparts_from(text, &parts, &n_parts, &rhythm) != 0)
        return NULL;
    for (i = 0; i < n_parts; i++) {
        RPart *part = &parts[i];
        size_t n_out = 0;
        PNode *visited;
        if (!part->is_track)
            continue;
        visited = prepare_visit(part->nodes, part->n_nodes,
                                rhythm && part->channel == 'f',
                                &n_out);
        forest_free(part->nodes, part->n_nodes);
        part->nodes = visited;
        part->n_nodes = n_out;
    }
    result = rparts_emit(parts, n_parts);
    rparts_free(parts, n_parts);
    return result;
}

/* ---------------------------------------------------------------- */
/* compact_callers(): >=3 consecutive relative steps outside        */
/* macros are respelled absolutely.                                 */
/* ---------------------------------------------------------------- */

typedef struct {
    char **numbers;
    char **bodies;
    size_t n, cap;
} CDefs;

/* Expand macro references in a forest (definitions from the text). */
static PNode *cc_expand(const CDefs *defs, const PNode *nodes,
                        size_t n, size_t *out_n)
{
    PNode *result = NULL;
    size_t nres = 0, capres = 0, i;
    for (i = 0; i < n; i++) {
        const PNode *node = &nodes[i];
        if (node->is_loop) {
            PNode loop;
            memset(&loop, 0, sizeof loop);
            loop.is_loop = 1;
            loop.count = node->count;
            loop.children = cc_expand(defs, node->children,
                                      node->nchildren, &loop.nchildren);
            loop.capchildren = loop.nchildren;
            GROW(result, nres, capres);
            result[nres++] = loop;
        } else if (node->text[0] == '*' &&
                   isdigit((unsigned char)node->text[1])) {
            const char *body = NULL;
            size_t j;
            for (j = 0; j < defs->n; j++)
                if (strcmp(defs->numbers[j], node->text + 1) == 0)
                    body = defs->bodies[j];
            if (body) {
                PNode *root = mparse(body, 0, 0);
                if (root) {
                    size_t nsub = 0;
                    PNode *sub = cc_expand(defs, root->children,
                                           root->nchildren, &nsub);
                    size_t k;
                    for (k = 0; k < nsub; k++) {
                        GROW(result, nres, capres);
                        result[nres++] = sub[k];
                    }
                    free(sub);
                    root->children = NULL;
                    root->nchildren = 0;
                    pnode_free(root);
                    continue;
                }
            }
            GROW(result, nres, capres);
            result[nres++] = node_dup(node);
        } else {
            GROW(result, nres, capres);
            result[nres++] = node_dup(node);
        }
    }
    *out_n = nres;
    return result;
}

static void cc_walk(const CDefs *defs, const PNode *nodes, size_t n,
                    RState *state_io, PNode **out_nodes, size_t *out_n)
{
    PNode *output = NULL;
    size_t nout = 0, capout = 0, index = 0;
    RState state = *state_io;
    while (index < n) {
        const PNode *node = &nodes[index];
        if (node->is_loop) {
            PNode loop;
            RState inner;
            size_t nexp = 0;
            PNode *expanded;
            memset(&loop, 0, sizeof loop);
            inner.o.value = 0; inner.o.ok = 0;
            inner.v.value = 0; inner.v.ok = 0;
            loop.is_loop = 1;
            loop.count = node->count;
            cc_walk(defs, node->children, node->nchildren, &inner,
                    &loop.children, &loop.nchildren);
            loop.capchildren = loop.nchildren;
            GROW(output, nout, capout);
            output[nout++] = loop;
            expanded = cc_expand(defs, node, 1, &nexp);
            state = end_state(expanded, nexp, state);
            forest_free(expanded, nexp);
            index++;
        } else if (strcmp(node->text, "<") == 0 ||
                   strcmp(node->text, ">") == 0 ||
                   strcmp(node->text, "(") == 0 ||
                   strcmp(node->text, ")") == 0) {
            size_t stop = index + 1;
            char key = (node->text[0] == '<' || node->text[0] == '>')
                           ? 'o' : 'v';
            RState after;
            while (stop < n && !nodes[stop].is_loop &&
                   strcmp(nodes[stop].text, node->text) == 0)
                stop++;
            after = end_state(nodes + index, stop - index, state);
            {
                RVal after_val = key == 'o' ? after.o : after.v;
                if (stop - index >= 3 && after_val.ok) {
                    PNode token;
                    char buf[24];
                    memset(&token, 0, sizeof token);
                    snprintf(buf, sizeof buf, "%c%d", key,
                             after_val.value);
                    token.text = xstrdup(buf);
                    GROW(output, nout, capout);
                    output[nout++] = token;
                } else {
                    size_t k;
                    for (k = index; k < stop; k++) {
                        GROW(output, nout, capout);
                        output[nout++] = node_dup(&nodes[k]);
                    }
                }
            }
            state = after;
            index = stop;
        } else {
            size_t nexp = 0;
            PNode *expanded;
            GROW(output, nout, capout);
            output[nout++] = node_dup(node);
            expanded = cc_expand(defs, node, 1, &nexp);
            state = end_state(expanded, nexp, state);
            forest_free(expanded, nexp);
            index++;
        }
    }
    *state_io = state;
    *out_nodes = output;
    *out_n = nout;
}

/* Split text into parts the compact_callers way (comment-aware,
 * brace-aware), parse channel bodies, walk, and emit. */
static char *rel_compact_callers(const char *text)
{
    CDefs defs;
    RPart *parts = NULL;
    size_t n_parts = 0, cap_parts = 0;
    RState states[256];
    int rhythm = 0;
    long braces = 0;
    const char *cursor = text;
    char *result;
    size_t i;
    memset(&defs, 0, sizeof defs);
    memset(states, 0, sizeof states);
    {
        const char *q = strstr(text, "#opll_mode");
        rhythm = q && (q[10] == ' ' || q[10] == '\t') && q[11] == '1' &&
                 (q[12] == 0 || q[12] == '\n' || q[12] == ' ' ||
                  q[12] == '\t' || q[12] == '\r');
    }
    /* definitions: ^\*(\d+)\s*=\s*\{([^}]*)\} multiline */
    {
        const char *p = text;
        while (*p) {
            const char *eol = strchr(p, '\n');
            size_t len = eol ? (size_t)(eol - p) : strlen(p);
            if (len >= 2 && p[0] == '*' &&
                isdigit((unsigned char)p[1])) {
                size_t j = 1;
                char number[24];
                size_t ni = 0;
                while (j < len && isdigit((unsigned char)p[j]) &&
                       ni < 20)
                    number[ni++] = p[j++];
                number[ni] = 0;
                while (j < len && (p[j] == ' ' || p[j] == '\t'))
                    j++;
                if (j < len && p[j] == '=') {
                    j++;
                    while (j < len && (p[j] == ' ' || p[j] == '\t'))
                        j++;
                    if (j < len && p[j] == '{') {
                        const char *close = memchr(p + j, '}',
                                                   len - j);
                        if (close) {
                            GROW(defs.numbers, defs.n, defs.cap);
                            defs.bodies = xrealloc(
                                defs.bodies,
                                defs.cap * sizeof(char *));
                            defs.numbers[defs.n] = xstrdup(number);
                            defs.bodies[defs.n] = xstrndup(
                                p + j + 1,
                                (size_t)(close - (p + j + 1)));
                            defs.n++;
                        }
                    }
                }
            }
            if (!eol)
                break;
            p = eol + 1;
        }
    }
    while (1) {
        const char *eol = strchr(cursor, '\n');
        size_t len = eol ? (size_t)(eol - cursor) : strlen(cursor);
        char *line = xstrndup(cursor, len);
        char *codebuf = xstrdup(line);
        char *semi = strchr(codebuf, ';');
        char *code = codebuf;
        char *comment = NULL;
        int matched = 0;
        if (semi) {
            *semi = 0;
            comment = semi + 1;
        }
        if (braces == 0) {
            unsigned char c0 = (unsigned char)code[0];
            if (len >= 2 &&
                ((c0 >= '1' && c0 <= '9') || (c0 >= 'a' && c0 <= 'h') ||
                 (c0 >= 'A' && c0 <= 'H')) &&
                isspace((unsigned char)code[1])) {
                size_t bi = 1;
                char ch = (char)tolower(c0);
                while (isspace((unsigned char)code[bi]))
                    bi++;
                matched = 1;
                if (n_parts && parts[n_parts - 1].is_track &&
                    parts[n_parts - 1].channel == ch) {
                    RPart *prev = &parts[n_parts - 1];
                    StrBuf merged;
                    sb_init(&merged);
                    sb_puts(&merged, prev->line);
                    sb_putc(&merged, ' ');
                    sb_puts(&merged, code + bi);
                    free(prev->line);
                    prev->line = merged.buf;
                } else {
                    RPart *part;
                    GROW(parts, n_parts, cap_parts);
                    part = &parts[n_parts++];
                    memset(part, 0, sizeof *part);
                    part->is_track = 1;
                    part->channel = ch;
                    part->line = xstrdup(code + bi);
                }
                if (comment) {
                    RPart *part;
                    GROW(parts, n_parts, cap_parts);
                    part = &parts[n_parts++];
                    memset(part, 0, sizeof *part);
                    part->is_track = 0;
                    part->line = NULL;
                    {
                        StrBuf sb;
                        sb_init(&sb);
                        sb_putc(&sb, ';');
                        sb_puts(&sb, comment);
                        part->line = sb.buf;
                    }
                }
            }
        }
        if (!matched) {
            RPart *part;
            GROW(parts, n_parts, cap_parts);
            part = &parts[n_parts++];
            memset(part, 0, sizeof *part);
            part->is_track = 0;
            part->line = line;
            line = NULL;
        }
        {
            const char *p;
            for (p = code; *p; p++) {
                if (*p == '{')
                    braces++;
                else if (*p == '}')
                    braces--;
            }
        }
        free(line);
        free(codebuf);
        if (!eol)
            break;
        cursor = eol + 1;
        if (*cursor == 0)
            break;
    }
    for (i = 0; i < n_parts; i++) {
        RPart *part = &parts[i];
        PNode *root;
        int percussion;
        if (!part->is_track)
            continue;
        percussion = rhythm && part->channel == 'f';
        root = mparse(part->line, percussion, 0);
        if (!root) {
            rparts_free(parts, n_parts);
            return NULL;
        }
        part->nodes = root->children;
        part->n_nodes = root->nchildren;
        root->children = NULL;
        root->nchildren = 0;
        pnode_free(root);
        free(part->line);
        part->line = NULL;
        if (!percussion) {
            unsigned char ch = (unsigned char)part->channel;
            PNode *walked = NULL;
            size_t nwalked = 0;
            cc_walk(&defs, part->nodes, part->n_nodes, &states[ch],
                    &walked, &nwalked);
            forest_free(part->nodes, part->n_nodes);
            part->nodes = walked;
            part->n_nodes = nwalked;
        }
    }
    result = rparts_emit(parts, n_parts);
    rparts_free(parts, n_parts);
    for (i = 0; i < defs.n; i++) {
        free(defs.numbers[i]);
        free(defs.bodies[i]);
    }
    free(defs.numbers);
    free(defs.bodies);
    return result;
}

/* ---------------------------------------------------------------- */
/* signature(): observable timed commands plus o/v/hw state per     */
/* channel, compared for equality.                                  */
/* ---------------------------------------------------------------- */

typedef struct {
    char channel;
    char **rows;                /* encoded rows */
    size_t n_rows;
    RVal final_o, final_v;
    int final_hw;
} SigTrack;

static int sig_token_is_setter(const char *word)
{
    /* fullmatch [ov][-+]?\d+|[<>]|[()]\d* case-insensitive */
    char c = (char)tolower((unsigned char)word[0]);
    if (word[0] == '<' || word[0] == '>')
        return word[1] == 0;
    if (word[0] == '(' || word[0] == ')') {
        long delta;
        return paren_delta(word, &delta);
    }
    if (c == 'o' || c == 'v') {
        long number;
        return absolute_match(word, c, &number);
    }
    return 0;
}

static int sig_compute(const char *text, SigTrack **out,
                       size_t *out_n)
{
    AnalyzedMml analyzed;
    SigTrack *tracks = NULL;
    size_t n_tracks = 0, cap_tracks = 0;
    int rhythm = 0;
    size_t i;
    {
        const char *q = strstr(text, "#opll_mode");
        rhythm = q && (q[10] == ' ' || q[10] == '\t') && q[11] == '1' &&
                 (q[12] == 0 || q[12] == '\n' || q[12] == ' ' ||
                  q[12] == '\t' || q[12] == '\r');
    }
    if (analyze_mml(text, 0, &analyzed) != 0)
        return -1;
    for (i = 0; i < analyzed.ntracks; i++) {
        AnalyzedTrack *track = &analyzed.tracks[i];
        SigTrack *sig;
        TNode **leaves = NULL;
        size_t n_leaves, li;
        RState state;
        int hw = 0;
        GROW(tracks, n_tracks, cap_tracks);
        sig = &tracks[n_tracks++];
        memset(sig, 0, sizeof *sig);
        sig->channel = track->channel;
        state.o.value = 0; state.o.ok = 0;
        state.v.value = 0; state.v.ok = 0;
        n_leaves = tnode_leaves(track->nodes, track->nnodes, &leaves);
        for (li = 0; li < n_leaves; li++) {
            TNode *leaf = leaves[li];
            const char *word = leaf->text;
            int is_setter = !(rhythm && track->channel == 'f') &&
                            sig_token_is_setter(word);
            if (is_setter) {
                RState next;
                next.o = step_value(word, 'o', state.o);
                next.v = step_value(word, 'v', state.v);
                state = next;
                if (absolute_match(word, 'v', &(long){0}) ||
                    (word[0] == '(' || word[0] == ')'))
                    hw = 0;
            } else {
                char row[512];
                if (fullmatch_s_num(word))
                    hw = 1;
                snprintf(row, sizeof row, "%s|%ld|%ld|%s|%s|%d",
                         word, leaf->start, leaf->end,
                         state.o.ok ? ({ static char b[16];
                             snprintf(b, sizeof b, "%d", state.o.value);
                             b; }) : "None",
                         state.v.ok ? ({ static char b2[16];
                             snprintf(b2, sizeof b2, "%d", state.v.value);
                             b2; }) : "None",
                         hw);
                sig->rows = xrealloc(sig->rows,
                                     (sig->n_rows + 1) *
                                         sizeof(char *));
                sig->rows[sig->n_rows++] = xstrdup(row);
            }
        }
        free(leaves);
        sig->final_o = state.o;
        sig->final_v = state.v;
        sig->final_hw = hw;
    }
    analyzed_free(&analyzed);
    *out = tracks;
    *out_n = n_tracks;
    return 0;
}

static void sig_free(SigTrack *tracks, size_t n)
{
    size_t i, j;
    if (!tracks)
        return;
    for (i = 0; i < n; i++) {
        for (j = 0; j < tracks[i].n_rows; j++)
            free(tracks[i].rows[j]);
        free(tracks[i].rows);
    }
    free(tracks);
}

static int sig_equal(const SigTrack *a, size_t na, const SigTrack *b,
                     size_t nb)
{
    size_t i, j;
    if (na != nb)
        return 0;
    for (i = 0; i < na; i++) {
        const SigTrack *tb = NULL;
        for (j = 0; j < nb; j++)
            if (b[j].channel == a[i].channel) {
                tb = &b[j];
                break;
            }
        if (!tb)
            return 0;
        if (a[i].n_rows != tb->n_rows)
            return 0;
        for (j = 0; j < a[i].n_rows; j++)
            if (strcmp(a[i].rows[j], tb->rows[j]) != 0)
                return 0;
        if (a[i].final_o.ok != tb->final_o.ok ||
            (a[i].final_o.ok && a[i].final_o.value != tb->final_o.value) ||
            a[i].final_v.ok != tb->final_v.ok ||
            (a[i].final_v.ok && a[i].final_v.value != tb->final_v.value) ||
            a[i].final_hw != tb->final_hw)
            return 0;
    }
    return 1;
}

/* finish(): compact_callers + signature check against the
 * pre-compression original. */
static char *rel_finish(const char *result_in, const char *original)
{
    char *result = rel_compact_callers(result_in);
    SigTrack *sa = NULL, *sb = NULL;
    size_t na = 0, nb = 0;
    int equal;
    if (!result)
        return NULL;
    if (sig_compute(result, &sa, &na) != 0 ||
        sig_compute(original, &sb, &nb) != 0) {
        sig_free(sa, na);
        sig_free(sb, nb);
        free(result);
        return NULL;
    }
    equal = sig_equal(sa, na, sb, nb);
    sig_free(sa, na);
    sig_free(sb, nb);
    if (!equal) {
        free(result);
        return NULL;
    }
    return result;
}

/* ---------------------------------------------------------------- */
/* mml_macros.compress_macros() current path.                       */
/* ---------------------------------------------------------------- */

/* ABSOLUTE pattern search: (?<![a-z@])[ov](?:[bsmch])?[-+]?\d+ . */
static int has_absolute_pattern(const char *s)
{
    size_t i, len = strlen(s);
    for (i = 0; i < len; i++) {
        char c = (char)tolower((unsigned char)s[i]);
        size_t j;
        if (c != 'o' && c != 'v')
            continue;
        if (i > 0) {
            char prev = (char)tolower((unsigned char)s[i - 1]);
            if ((prev >= 'a' && prev <= 'z') || prev == '@')
                continue;
        }
        j = i + 1;
        if (j < len && strchr("bsmchBSMCH", s[j]))
            j++;
        if (j < len && (s[j] == '+' || s[j] == '-'))
            j++;
        if (j < len && isdigit((unsigned char)s[j]))
            return 1;
    }
    return 0;
}

typedef struct {
    int percussion;
    int category;
    char **seq;
    size_t seq_len;
    size_t *pos_bi;
    size_t *pos_start;
    size_t n_pos, cap_pos;
} Candidate;

static void candidates_free(Candidate *cands, size_t n)
{
    size_t i, j;
    if (!cands)
        return;
    for (i = 0; i < n; i++) {
        for (j = 0; j < cands[i].seq_len; j++)
            free(cands[i].seq[j]);
        free(cands[i].seq);
        free(cands[i].pos_bi);
        free(cands[i].pos_start);
    }
    free(cands);
}

static int seq_equal(char **a, char **b, size_t n)
{
    size_t i;
    for (i = 0; i < n; i++)
        if (strcmp(a[i], b[i]) != 0)
            return 0;
    return 1;
}

char *rel_compress_macros(const char *text)
{
    char *original, *prepared;
    char *result;
    size_t i;
    /* if re.search(r'^\*\d+\s*=', text, re.M): return text */
    {
        const char *p = text;
        while (1) {
            if (p[0] == '*' && isdigit((unsigned char)p[1])) {
                const char *q = p + 1;
                while (isdigit((unsigned char)*q))
                    q++;
                while (*q == ' ' || *q == '\t' || *q == '\r' ||
                       *q == '\f' || *q == '\v')
                    q++;
                if (*q == '=')
                    return xstrdup(text);
            }
            p = strchr(p, '\n');
            if (!p)
                break;
            p++;
            if (!*p)
                break;
        }
    }
    original = xstrdup(text);
    {
        char *normalized = rel_normalize(text);
        if (!normalized) {
            free(original);
            return NULL;
        }
        prepared = rel_prepare(normalized);
        free(normalized);
        if (!prepared) {
            free(original);
            return NULL;
        }
    }
    /* split prepared into parts like mml_macros does */
    typedef struct {
        int is_block;
        char *line;             /* string parts */
        char channel;
        char **nodes;           /* block parts: token strings */
        size_t n_nodes, cap_nodes;
    } CPart;
    CPart *parts = NULL;
    size_t n_parts = 0, cap_parts = 0;
    int rhythm = 0;
    {
        const char *q = strstr(prepared, "#opll_mode");
        rhythm = q && (q[10] == ' ' || q[10] == '\t') && q[11] == '1' &&
                 (q[12] == 0 || q[12] == '\n' || q[12] == ' ' ||
                  q[12] == '\t' || q[12] == '\r');
    }
    {
        const char *cursor = prepared;
        while (1) {
            const char *eol = strchr(cursor, '\n');
            size_t len = eol ? (size_t)(eol - cursor) : strlen(cursor);
            char *line = xstrndup(cursor, len);
            unsigned char c0 = (unsigned char)line[0];
            if (len >= 2 &&
                ((c0 >= '1' && c0 <= '9') || (c0 >= 'a' && c0 <= 'h') ||
                 (c0 >= 'A' && c0 <= 'H')) &&
                isspace((unsigned char)line[1])) {
                size_t bi = 1;
                char ch = (char)tolower(c0);
                while (isspace((unsigned char)line[bi]))
                    bi++;
                if (n_parts && parts[n_parts - 1].is_block &&
                    parts[n_parts - 1].channel == ch) {
                    CPart *prev = &parts[n_parts - 1];
                    StrBuf merged;
                    sb_init(&merged);
                    /* prev body text is stored in line */
                    sb_puts(&merged, prev->line);
                    sb_putc(&merged, ' ');
                    sb_puts(&merged, line + bi);
                    free(prev->line);
                    prev->line = merged.buf;
                } else {
                    CPart *part;
                    GROW(parts, n_parts, cap_parts);
                    part = &parts[n_parts++];
                    memset(part, 0, sizeof *part);
                    part->is_block = 1;
                    part->channel = ch;
                    part->line = xstrdup(line + bi);
                }
                free(line);
            } else {
                CPart *part;
                GROW(parts, n_parts, cap_parts);
                part = &parts[n_parts++];
                memset(part, 0, sizeof *part);
                part->is_block = 0;
                part->line = line;
            }
            if (!eol)
                break;
            cursor = eol + 1;
            if (*cursor == 0)
                break;
        }
    }
    /* blocks: parse bodies into token strings */
    {
        size_t bi;
        for (bi = 0; bi < n_parts; bi++) {
            CPart *part = &parts[bi];
            PNode *root;
            size_t k;
            if (!part->is_block)
                continue;
            root = mparse(part->line,
                          rhythm && part->channel == 'f', 0);
            if (!root) {
                result = NULL;
                goto out_parts;
            }
            for (k = 0; k < root->nchildren; k++) {
                GROW(part->nodes, part->n_nodes, part->cap_nodes);
                part->nodes[part->n_nodes++] =
                    pnode_text(&root->children[k]);
            }
            pnode_free(root);
            free(part->line);
            part->line = NULL;
        }
    }
    {
        char **definitions = NULL;
        size_t n_defs = 0, cap_defs = 0;
        int number;
        size_t n_blocks = 0, bi;
        /* block indices in parts order */
        for (number = 0; number < 32; number++) {
            Candidate *cands = NULL;
            size_t n_cands = 0, cap_cands = 0;
            char ref[16];
            int best = -1;
            int best_category = 0;
            long best_saving = 0;
            snprintf(ref, sizeof ref, "*%d", number);
            for (bi = 0; bi < n_parts; bi++) {
                CPart *block = &parts[bi];
                int percussion;
                char **policy;
                int *before, *following;
                Shape *shapes0, *shapes1;
                size_t *lengths;
                int *has_macro, *has_absolute;
                size_t start, k;
                if (!block->is_block)
                    continue;
                percussion = rhythm && block->channel == 'f';
                policy = xmalloc((block->n_nodes ? block->n_nodes : 1) *
                                 sizeof(char *));
                for (k = 0; k < block->n_nodes; k++) {
                    if (block->nodes[k][0] == '[') {
                        PNode *root = mparse(block->nodes[k],
                                             percussion, 0);
                        if (root && root->nchildren >= 1) {
                            policy[k] =
                                pnode_text(&root->children[0]);
                        } else {
                            policy[k] = xstrdup(block->nodes[k]);
                        }
                        if (root)
                            pnode_free(root);
                    } else {
                        policy[k] = xstrdup(block->nodes[k]);
                    }
                }
                /* contexts over policy nodes */
                before = xmalloc((block->n_nodes + 1) * sizeof(int));
                following = xmalloc((block->n_nodes + 1) *
                                    sizeof(int));
                shapes0 = xmalloc((block->n_nodes ? block->n_nodes : 1) *
                                  sizeof(Shape));
                shapes1 = xmalloc((block->n_nodes ? block->n_nodes : 1) *
                                  sizeof(Shape));
                {
                    int pending = 0;
                    size_t idx;
                    before[0] = 0;
                    for (idx = 0; idx < block->n_nodes; idx++) {
                        PNode *root = mparse(policy[idx], percussion,
                                             0);
                        Shape s;
                        if (root) {
                            s = shape_of(root->children,
                                         root->nchildren, percussion,
                                         pending);
                            pnode_free(root);
                        } else {
                            memset(&s, 0, sizeof s);
                            s.first_tied = -1;
                        }
                        pending = s.pending;
                        before[idx + 1] = pending;
                    }
                    {
                        int suffix = -1;
                        size_t ridx;
                        following[block->n_nodes] = 0;
                        for (ridx = block->n_nodes; ridx-- > 0;) {
                            PNode *root = mparse(policy[ridx],
                                                 percussion, 0);
                            Shape row;
                            if (root) {
                                row = shape_of(root->children,
                                               root->nchildren,
                                               percussion, 0);
                                pnode_free(root);
                            } else {
                                memset(&row, 0, sizeof row);
                                row.first_tied = -1;
                            }
                            if (row.timed) {
                                suffix = (!row.last_rest ||
                                          row.sounding)
                                             ? row.first_tied
                                             : 0;
                            } else if (strcmp(policy[ridx], "&") ==
                                       0) {
                                suffix = 1;
                            }
                            following[ridx] = suffix == 1;
                        }
                    }
                    for (idx = 0; idx < block->n_nodes; idx++) {
                        PNode *root = mparse(policy[idx], percussion,
                                             0);
                        if (root) {
                            shapes0[idx] = shape_of(
                                root->children, root->nchildren,
                                percussion, 0);
                            shapes1[idx] = shape_of(
                                root->children, root->nchildren,
                                percussion, 1);
                            pnode_free(root);
                        } else {
                            memset(&shapes0[idx], 0, sizeof(Shape));
                            shapes0[idx].first_tied = -1;
                            memset(&shapes1[idx], 0, sizeof(Shape));
                            shapes1[idx].first_tied = -1;
                        }
                    }
                }
                lengths = xmalloc((block->n_nodes ? block->n_nodes : 1) *
                                  sizeof(size_t));
                has_macro = xmalloc((block->n_nodes ? block->n_nodes : 1) *
                                    sizeof(int));
                has_absolute = xmalloc(
                    (block->n_nodes ? block->n_nodes : 1) *
                    sizeof(int));
                for (k = 0; k < block->n_nodes; k++) {
                    lengths[k] = strlen(block->nodes[k]);
                    has_macro[k] = strchr(block->nodes[k], '*') != NULL;
                    has_absolute[k] =
                        !has_absolute_pattern(block->nodes[k]) ? 0 : 1;
                    /* relative_body([node]) is False when ABSOLUTE
                     * matches; has_absolute mirrors that. */
                }
                for (start = 0; start < block->n_nodes; start++) {
                    long body_length = 0;
                    Shape stats;
                    size_t width;
                    if (strcmp(block->nodes[start], "&") == 0 ||
                        has_macro[start])
                        continue;
                    memset(&stats, 0, sizeof stats);
                    stats.first_tied = -1;
                    stats.pending = before[start];
                    {
                        size_t maxw = block->n_nodes - start;
                        if (maxw > 24)
                            maxw = 24;
                        for (width = 1; width <= maxw; width++) {
                            size_t stop = start + width;
                            int category;
                            body_length += (long)lengths[stop - 1] +
                                           (width > 1 ? 1 : 0);
                            if (body_length > 160 ||
                                has_macro[stop - 1] ||
                                has_absolute[stop - 1])
                                break;
                            stats = shape_extend(
                                stats, stats.pending
                                           ? shapes1[stop - 1]
                                           : shapes0[stop - 1]);
                            if (stats.first_tied == 1)
                                break;
                            if (width < 4 ||
                                strcmp(block->nodes[stop - 1],
                                       "&") == 0)
                                continue;
                            if (stop < block->n_nodes &&
                                strcmp(block->nodes[stop], "&") == 0)
                                continue;
                            category = shape_classify(
                                stats, following[stop], 1,
                                stop == block->n_nodes);
                            if (!category)
                                continue;
                            {
                                /* find or add candidate */
                                size_t ci;
                                int found = -1;
                                for (ci = 0; ci < n_cands; ci++) {
                                    if (cands[ci].percussion ==
                                            percussion &&
                                        cands[ci].category ==
                                            category &&
                                        cands[ci].seq_len == width &&
                                        seq_equal(cands[ci].seq,
                                                  block->nodes +
                                                      start,
                                                  width)) {
                                        found = (int)ci;
                                        break;
                                    }
                                }
                                if (found < 0) {
                                    Candidate *cand;
                                    GROW(cands, n_cands, cap_cands);
                                    cand = &cands[n_cands++];
                                    memset(cand, 0, sizeof *cand);
                                    cand->percussion = percussion;
                                    cand->category = category;
                                    cand->seq_len = width;
                                    cand->seq = xmalloc(
                                        width * sizeof(char *));
                                    for (k = 0; k < width; k++)
                                        cand->seq[k] = xstrdup(
                                            block->nodes[start + k]);
                                    found = (int)(n_cands - 1);
                                }
                                {
                                    Candidate *cand = &cands[found];
                                    if (cand->n_pos == cand->cap_pos) {
                                        cand->cap_pos =
                                            cand->cap_pos
                                                ? cand->cap_pos * 2
                                                : 8;
                                        cand->pos_bi = xrealloc(
                                            cand->pos_bi,
                                            cand->cap_pos *
                                                sizeof(size_t));
                                        cand->pos_start = xrealloc(
                                            cand->pos_start,
                                            cand->cap_pos *
                                                sizeof(size_t));
                                    }
                                    cand->pos_bi[cand->n_pos] = bi;
                                    cand->pos_start[cand->n_pos] =
                                        start;
                                    cand->n_pos++;
                                }
                            }
                        }
                    }
                }
                for (k = 0; k < block->n_nodes; k++)
                    free(policy[k]);
                free(policy);
                free(before);
                free(following);
                free(shapes0);
                free(shapes1);
                free(lengths);
                free(has_macro);
                free(has_absolute);
            }
            /* choose best candidate */
            {
                size_t ci;
                for (ci = 0; ci < n_cands; ci++) {
                    Candidate *cand = &cands[ci];
                    char *body;
                    StrBuf bb;
                    size_t k;
                    long def_len, saving;
                    size_t *sel_bi = NULL, *sel_start = NULL;
                    size_t n_sel = 0, cap_sel = 0;
                    size_t *ends = NULL;
                    sb_init(&bb);
                    for (k = 0; k < cand->seq_len; k++) {
                        if (k)
                            sb_putc(&bb, ' ');
                        sb_puts(&bb, cand->seq[k]);
                    }
                    body = bb.buf ? bb.buf : xstrdup("");
                    {
                        StrBuf db;
                        sb_init(&db);
                        sb_puts(&db, ref);
                        sb_puts(&db, " = { ");
                        sb_puts(&db, body);
                        sb_puts(&db, " }\n");
                        def_len = (long)strlen(db.buf);
                        sb_free(&db);
                    }
                    if (cand->n_pos < 2 ||
                        (long)cand->n_pos *
                                ((long)strlen(body) -
                                 (long)strlen(ref)) -
                                def_len <=
                            0) {
                        free(body);
                        continue;
                    }
                    ends = xmalloc((n_parts ? n_parts : 1) *
                                   sizeof(size_t));
                    memset(ends, 0,
                           (n_parts ? n_parts : 1) * sizeof(size_t));
                    for (k = 0; k < cand->n_pos; k++) {
                        size_t b = cand->pos_bi[k];
                        size_t s = cand->pos_start[k];
                        if (s >= ends[b]) {
                            if (n_sel == cap_sel) {
                                cap_sel = cap_sel ? cap_sel * 2 : 8;
                                sel_bi = xrealloc(
                                    sel_bi, cap_sel * sizeof(size_t));
                                sel_start = xrealloc(
                                    sel_start,
                                    cap_sel * sizeof(size_t));
                            }
                            sel_bi[n_sel] = b;
                            sel_start[n_sel] = s;
                            n_sel++;
                            ends[b] = s + cand->seq_len;
                        }
                    }
                    free(ends);
                    saving = (long)n_sel *
                                 ((long)strlen(body) -
                                  (long)strlen(ref)) -
                             def_len;
                    if (n_sel > 1 && saving > 0 &&
                        (best < 0 || cand->category > best_category ||
                         (cand->category == best_category &&
                          saving > best_saving))) {
                        /* remember selection by recomputing later;
                         * store into the candidate */
                        free(cands[ci].pos_bi);
                        free(cands[ci].pos_start);
                        cands[ci].pos_bi = sel_bi;
                        cands[ci].pos_start = sel_start;
                        cands[ci].n_pos = n_sel;
                        cands[ci].cap_pos = cap_sel;
                        best = (int)ci;
                        best_category = cand->category;
                        best_saving = saving;
                    } else {
                        free(sel_bi);
                        free(sel_start);
                    }
                    free(body);
                }
            }
            if (best < 0) {
                candidates_free(cands, n_cands);
                break;
            }
            {
                Candidate *cand = &cands[best];
                StrBuf db;
                size_t k;
                sb_init(&db);
                sb_puts(&db, ref);
                sb_puts(&db, " = { ");
                for (k = 0; k < cand->seq_len; k++) {
                    if (k)
                        sb_putc(&db, ' ');
                    sb_puts(&db, cand->seq[k]);
                }
                sb_puts(&db, " }");
                GROW(definitions, n_defs, cap_defs);
                definitions[n_defs++] = db.buf;
                /* replace in reverse position order */
                for (k = cand->n_pos; k-- > 0;) {
                    CPart *block = &parts[cand->pos_bi[k]];
                    size_t s = cand->pos_start[k];
                    size_t j;
                    for (j = s; j < s + cand->seq_len; j++)
                        free(block->nodes[j]);
                    GROW(block->nodes, block->n_nodes, block->cap_nodes);
                    memmove(block->nodes + s + 1,
                            block->nodes + s + cand->seq_len,
                            (block->n_nodes - s - cand->seq_len) *
                                sizeof(char *));
                    block->nodes[s] = xstrdup(ref);
                    block->n_nodes -= cand->seq_len - 1;
                }
            }
            candidates_free(cands, n_cands);
        }
        (void)n_blocks;
        if (!n_defs) {
            result = rel_finish(prepared, original);
        } else {
            StrBuf out;
            size_t pi;
            int inserted = 0;
            sb_init(&out);
            for (pi = 0; pi < n_parts; pi++) {
                CPart *part = &parts[pi];
                if (!part->is_block) {
                    sb_puts(&out, part->line);
                    sb_putc(&out, '\n');
                    continue;
                }
                if (!inserted) {
                    size_t d;
                    for (d = 0; d < n_defs; d++) {
                        sb_puts(&out, definitions[d]);
                        sb_putc(&out, '\n');
                    }
                    inserted = 1;
                }
                {
                    /* join nodes then wrap words at 120 */
                    StrBuf joined;
                    size_t k;
                    const char *p;
                    StrBuf line;
                    sb_init(&joined);
                    for (k = 0; k < part->n_nodes; k++) {
                        if (k)
                            sb_putc(&joined, ' ');
                        sb_puts(&joined, part->nodes[k]);
                    }
                    sb_init(&line);
                    sb_putc(&line, part->channel);
                    sb_putc(&line, ' ');
                    p = joined.buf ? joined.buf : "";
                    while (*p) {
                        const char *start = p;
                        size_t wlen;
                        while (*p && *p != ' ')
                            p++;
                        wlen = (size_t)(p - start);
                        if (line.len + wlen + 1 > 120) {
                            while (line.len > 0 &&
                                   line.buf[line.len - 1] == ' ')
                                line.buf[--line.len] = 0;
                            sb_puts(&out, line.buf);
                            sb_putc(&out, '\n');
                            sb_reset(&line);
                            sb_putc(&line, part->channel);
                            sb_putc(&line, ' ');
                        }
                        sb_putn(&line, start, wlen);
                        sb_putc(&line, ' ');
                        while (*p == ' ')
                            p++;
                    }
                    while (line.len > 0 &&
                           line.buf[line.len - 1] == ' ')
                        line.buf[--line.len] = 0;
                    sb_puts(&out, line.buf ? line.buf : "");
                    sb_putc(&out, '\n');
                    sb_free(&line);
                    sb_free(&joined);
                }
            }
            {
                char *built = out.buf ? out.buf : xstrdup("");
                if (strlen(built) < strlen(prepared))
                    result = rel_finish(built, original);
                else
                    result = rel_finish(prepared, original);
                free(built);
            }
        }
        for (i = 0; i < n_defs; i++)
            free(definitions[i]);
        free(definitions);
    }
out_parts:
    for (i = 0; i < n_parts; i++) {
        size_t k;
        free(parts[i].line);
        for (k = 0; k < parts[i].n_nodes; k++)
            free(parts[i].nodes[k]);
        free(parts[i].nodes);
    }
    free(parts);
    free(prepared);
    free(original);
    return result;
}
