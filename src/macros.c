/*
 * macros.c - the production_v110 macro stages:
 * py/production_v110/mml_macros.py (compress_macros) and
 * py/production_v110/structured_macros.py (select/enhance_macros).
 *
 * Both work on the v110 mml_sync parse trees (mmltext variant 1).
 * The structured stage mutates loop trees, so it uses its own
 * mutable node lists converted from the parse trees.
 */
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "merge.h"
#include "jsonw.h"
#include "mmltext.h"
#include "pyfmt.h"
#include "util.h"

/* ---- line helpers ---- */

static void split_lines(const char *text, StrVec *out)
{
    const char *p = text;
    memset(out, 0, sizeof *out);
    while (*p) {
        const char *eol = strchr(p, '\n');
        if (!eol) {
            sv_push_copy(out, p);
            break;
        }
        sv_push(out, xstrndup(p, (size_t)(eol - p)));
        p = eol + 1;
    }
}

/* ^([1-9a-h])\s+(.*) case-insensitive fullmatch on one line. */
static int track_line(const char *line, char *channel, const char **body)
{
    char c = line[0];
    size_t i = 1;
    if (!((c >= '1' && c <= '9') || (c >= 'a' && c <= 'h') ||
          (c >= 'A' && c <= 'H')))
        return 0;
    if (!isspace((unsigned char)line[1]))
        return 0;
    while (isspace((unsigned char)line[i]))
        i++;
    *channel = (char)tolower((unsigned char)c);
    *body = line + i;
    return 1;
}

static int opll_mode_rhythm(const char *text)
{
    StrVec lines;
    size_t i;
    int result = 0;
    split_lines(text, &lines);
    for (i = 0; i < lines.n; i++) {
        const char *line = lines.v[i];
        if (strncmp(line, "#opll_mode", 10) == 0) {
            const char *p = line + 10;
            while (isspace((unsigned char)*p))
                p++;
            if (p > line + 10 && p[0] == '1' &&
                !(isalnum((unsigned char)p[1]) || p[1] == '_'))
                result = 1;
        }
    }
    sv_free(&lines);
    return result;
}

/* Parts: raw lines and channel blocks with unparsed bodies. */
typedef struct {
    int is_block;
    char *line;                 /* raw line (owned) */
    char channel;
    StrBuf body;                /* merged body text */
} Part;

typedef struct {
    Part *v;
    size_t n, cap;
} PartVec;

static void part_push_block(PartVec *parts, char channel,
                            const char *body)
{
    if (parts->n && parts->v[parts->n - 1].is_block &&
        parts->v[parts->n - 1].channel == channel) {
        Part *last = &parts->v[parts->n - 1];
        sb_putc(&last->body, ' ');
        sb_puts(&last->body, body);
        return;
    }
    if (parts->n == parts->cap) {
        parts->cap = parts->cap ? parts->cap * 2 : 8;
        parts->v = (Part *)xrealloc(parts->v, parts->cap * sizeof *parts->v);
    }
    {
        Part *part = &parts->v[parts->n++];
        memset(part, 0, sizeof *part);
        part->is_block = 1;
        part->channel = channel;
        sb_init(&part->body);
        sb_puts(&part->body, body);
    }
}

static void part_push_line(PartVec *parts, const char *line)
{
    if (parts->n == parts->cap) {
        parts->cap = parts->cap ? parts->cap * 2 : 8;
        parts->v = (Part *)xrealloc(parts->v, parts->cap * sizeof *parts->v);
    }
    {
        Part *part = &parts->v[parts->n++];
        memset(part, 0, sizeof *part);
        part->line = xstrdup(line);
    }
}

static void parts_free(PartVec *parts)
{
    size_t i;
    for (i = 0; i < parts->n; i++) {
        free(parts->v[i].line);
        sb_free(&parts->v[i].body);
    }
    free(parts->v);
    memset(parts, 0, sizeof *parts);
}

/* Wrap one block's words into physical lines (shared emit logic). */
static void emit_block(StrVec *lines, char channel, const char *joined)
{
    StrBuf line;
    const char *p = joined;
    sb_init(&line);
    sb_putc(&line, channel);
    sb_putc(&line, ' ');
    while (*p) {
        const char *word = p;
        size_t wlen;
        while (*p && !isspace((unsigned char)*p))
            p++;
        wlen = (size_t)(p - word);
        if (line.len + wlen + 1 > 120) {
            /* rstrip the current line */
            while (line.len && line.buf[line.len - 1] == ' ')
                line.buf[--line.len] = '\0';
            sv_push(lines, sb_steal(&line));
            sb_init(&line);
            sb_putc(&line, channel);
            sb_putc(&line, ' ');
        }
        sb_putn(&line, word, wlen);
        sb_putc(&line, ' ');
        while (isspace((unsigned char)*p))
            p++;
    }
    while (line.len && line.buf[line.len - 1] == ' ')
        line.buf[--line.len] = '\0';
    sv_push(lines, sb_steal(&line));
}

static char *join_result(StrVec *lines)
{
    StrBuf out;
    size_t i;
    sb_init(&out);
    for (i = 0; i < lines->n; i++) {
        sb_puts(&out, lines->v[i]);
        sb_putc(&out, '\n');
    }
    return sb_steal(&out);
}

/* ---- compress_macros (production_v110) ---- */

/* Borrowed word pointers: a candidate references the round's
 * word strings instead of copying them (Python's candidate
 * tuples likewise share the word objects). Copying every word
 * of every window made width-64 selection on real songs
 * allocate gigabytes. The pointed-to strings must outlive the
 * round; both callers guarantee that. */
typedef struct {
    char **v;
    size_t n, cap;
} PtrVec;

static void ptr_push(PtrVec *vec, char *word)
{
    if (vec->n == vec->cap) {
        vec->cap = vec->cap ? vec->cap * 2 : 8;
        vec->v = (char **)xrealloc(vec->v, vec->cap * sizeof *vec->v);
    }
    vec->v[vec->n++] = word;
}

typedef struct {
    int grammar;
    PtrVec seq;                 /* candidate words (borrowed) */
    size_t *positions;          /* (block, start) pairs */
    size_t npositions, cappositions;
} Cand;

typedef struct {
    Cand *v;
    size_t n, cap;
    /* Open-addressing index over (grammar, seq), mirroring the
     * Python dict. The hash runs over the word bytes directly:
     * building a Key per word window (a clone of every word
     * string, plus a serialized copy for the intern table)
     * made width-64 selection on real songs allocate gigabytes
     * and never finish. Slots hold candidate index + 1. */
    size_t *slots;
    size_t scap, sused;
} CandVec;

static unsigned long long cand_hash(int grammar, char **words,
                                    size_t nwords)
{
    unsigned long long h = 1469598103934665603ULL;
    size_t i;
    h = (h ^ (unsigned long long)(grammar + 1)) * 1099511628211ULL;
    h = (h ^ (unsigned long long)nwords) * 1099511628211ULL;
    for (i = 0; i < nwords; i++) {
        const unsigned char *p = (const unsigned char *)words[i];
        while (*p)
            h = (h ^ (unsigned long long)*p++) * 1099511628211ULL;
        h = (h ^ 0xffULL) * 1099511628211ULL;
    }
    return h;
}

static int cand_matches(const Cand *cand, int grammar, char **words,
                        size_t nwords)
{
    size_t i;
    if (cand->grammar != grammar || cand->seq.n != nwords)
        return 0;
    for (i = 0; i < nwords; i++)
        if (strcmp(cand->seq.v[i], words[i]) != 0)
            return 0;
    return 1;
}

static void cand_table_grow(CandVec *cands)
{
    size_t ncap = cands->scap ? cands->scap * 2 : 1024;
    size_t *nslots = (size_t *)xmalloc(ncap * sizeof *nslots);
    size_t i;
    memset(nslots, 0, ncap * sizeof *nslots);
    for (i = 0; i < cands->n; i++) {
        Cand *cand = &cands->v[i];
        size_t h = (size_t)cand_hash(cand->grammar, cand->seq.v,
                                     cand->seq.n) & (ncap - 1);
        while (nslots[h])
            h = (h + 1) & (ncap - 1);
        nslots[h] = i + 1;
    }
    free(cands->slots);
    cands->slots = nslots;
    cands->scap = ncap;
}

static Cand *cand_find_or_add(CandVec *cands, int grammar, char **words,
                              size_t nwords)
{
    size_t i, h;
    if (!cands->scap || (cands->sused + 1) * 4 > cands->scap * 3)
        cand_table_grow(cands);
    h = (size_t)cand_hash(grammar, words, nwords) & (cands->scap - 1);
    while (cands->slots[h]) {
        Cand *cand = &cands->v[cands->slots[h] - 1];
        if (cand_matches(cand, grammar, words, nwords))
            return cand;
        h = (h + 1) & (cands->scap - 1);
    }
    if (cands->n == cands->cap) {
        cands->cap = cands->cap ? cands->cap * 2 : 16;
        cands->v = (Cand *)xrealloc(cands->v, cands->cap * sizeof *cands->v);
    }
    {
        Cand *cand = &cands->v[cands->n];
        memset(cand, 0, sizeof *cand);
        cand->grammar = grammar;
        for (i = 0; i < nwords; i++)
            ptr_push(&cand->seq, words[i]);
        cands->slots[h] = cands->n + 1;
        cands->n++;
        cands->sused++;
        return cand;
    }
}

static void cand_add_position(Cand *cand, size_t block, size_t start)
{
    if (cand->npositions == cand->cappositions) {
        cand->cappositions = cand->cappositions ? cand->cappositions * 2 : 4;
        cand->positions = (size_t *)xrealloc(
            cand->positions, cand->cappositions * 2 * sizeof *cand->positions);
    }
    cand->positions[2 * cand->npositions] = block;
    cand->positions[2 * cand->npositions + 1] = start;
    cand->npositions++;
}

static void cands_free(CandVec *cands)
{
    size_t i;
    for (i = 0; i < cands->n; i++) {
        free(cands->v[i].seq.v);
        free(cands->v[i].positions);
    }
    free(cands->v);
    free(cands->slots);
    memset(cands, 0, sizeof *cands);
}

static int has_existing_definition(const char *text)
{
    StrVec lines;
    size_t i;
    int found = 0;
    split_lines(text, &lines);
    for (i = 0; i < lines.n && !found; i++) {
        const char *line = lines.v[i];
        size_t j = 1;
        if (line[0] != '*')
            continue;
        if (!isdigit((unsigned char)line[1]))
            continue;
        while (isdigit((unsigned char)line[j]))
            j++;
        while (isspace((unsigned char)line[j]))
            j++;
        if (line[j] == '=')
            found = 1;
    }
    sv_free(&lines);
    return found;
}

/* Python len() on the MML text counts characters; the C text is
 * CP932 bytes, so count characters (a double-byte sequence is one
 * character, matching the code points of the Python str). */
static size_t text_len_chars(const char *s)
{
    size_t n = 0;
    while (*s) {
        unsigned char b = (unsigned char)*s;
        s += (((b >= 0x81 && b <= 0x9f) || (b >= 0xe0 && b <= 0xfc)) &&
              s[1]) ? 2 : 1;
        n++;
    }
    return n;
}

char *merge_compress_macros(const char *text)
{
    int rhythm;
    StrVec lines;
    PartVec parts;
    StrVec *blocks = NULL;      /* per-block word lists */
    int *block_part = NULL;     /* block index -> part index */
    size_t nblocks = 0;
    StrVec definitions;
    size_t i;
    int number;
    char *result;
    if (has_existing_definition(text))
        return xstrdup(text);
    rhythm = opll_mode_rhythm(text);
    split_lines(text, &lines);
    memset(&parts, 0, sizeof parts);
    for (i = 0; i < lines.n; i++) {
        char ch;
        const char *body;
        if (track_line(lines.v[i], &ch, &body))
            part_push_block(&parts, ch, body);
        else
            part_push_line(&parts, lines.v[i]);
    }
    sv_free(&lines);
    blocks = (StrVec *)xmalloc((parts.n ? parts.n : 1) * sizeof *blocks);
    block_part = (int *)xmalloc((parts.n ? parts.n : 1) * sizeof *block_part);
    memset(blocks, 0, (parts.n ? parts.n : 1) * sizeof *blocks);
    for (i = 0; i < parts.n; i++) {
        if (!parts.v[i].is_block)
            continue;
        {
            PNode *root = mparse(parts.v[i].body.buf
                                     ? parts.v[i].body.buf : "",
                                 rhythm && parts.v[i].channel == 'f', 1);
            size_t k;
            if (!root) {
                size_t b;
                for (b = 0; b < nblocks; b++)
                    sv_free(&blocks[b]);
                free(blocks);
                free(block_part);
                parts_free(&parts);
                return xstrdup(text);
            }
            block_part[nblocks] = (int)i;
            for (k = 0; k < root->nchildren; k++)
                sv_push(&blocks[nblocks],
                        pnode_text(&root->children[k]));
            nblocks++;
            pnode_free(root);
        }
    }
    memset(&definitions, 0, sizeof definitions);
    for (number = 0; number < 32; number++) {
        CandVec cands;
        size_t bi;
        long best_saving = 0;
        Cand *best = NULL;
        size_t *best_selected = NULL;
        size_t best_nselected = 0;
        char ref[16];
        memset(&cands, 0, sizeof cands);
        snprintf(ref, sizeof ref, "*%d", number);
        for (bi = 0; bi < nblocks; bi++) {
            StrVec *words = &blocks[bi];
            int grammar = rhythm &&
                          parts.v[block_part[bi]].channel == 'f';
            size_t start;
            for (start = 0; start < words->n; start++) {
                long body_length = 0;
                size_t width;
                if (strcmp(words->v[start], "&") == 0 ||
                    strchr(words->v[start], '*'))
                    continue;
                for (width = 1;
                     width <= 24 && start + width <= words->n; width++) {
                    size_t stop = start + width;
                    body_length += (long)strlen(words->v[stop - 1]) +
                                   (width > 1 ? 1 : 0);
                    if (body_length > 160 ||
                        strchr(words->v[stop - 1], '*'))
                        break;
                    if (width < 4 ||
                        strcmp(words->v[stop - 1], "&") == 0)
                        continue;
                    if (stop < words->n &&
                        strcmp(words->v[stop], "&") == 0)
                        continue;
                    {
                        Cand *cand = cand_find_or_add(
                            &cands, grammar, words->v + start, width);
                        cand_add_position(cand, bi, start);
                    }
                }
            }
        }
        for (i = 0; i < cands.n; i++) {
            Cand *cand = &cands.v[i];
            StrBuf body_sb;
            char *body;
            size_t def_len, *selected = NULL, nselected = 0, p;
            long *ends = NULL;
            long saving;
            sb_init(&body_sb);
            {
                size_t k;
                for (k = 0; k < cand->seq.n; k++) {
                    if (k)
                        sb_putc(&body_sb, ' ');
                    sb_puts(&body_sb, cand->seq.v[k]);
                }
            }
            body = sb_steal(&body_sb);
            /* len(f'{ref} = {{ {body} }}\n') */
            def_len = strlen(ref) + 5 + strlen(body) + 2 + 1;
            if (cand->npositions < 2 ||
                (long)cand->npositions *
                            ((long)strlen(body) - (long)strlen(ref)) -
                        (long)def_len <=
                    0) {
                free(body);
                continue;
            }
            ends = (long *)xmalloc((nblocks ? nblocks : 1) *
                                   sizeof *ends);
            memset(ends, 0, (nblocks ? nblocks : 1) * sizeof *ends);
            selected = (size_t *)xmalloc(cand->npositions * 2 *
                                         sizeof *selected);
            for (p = 0; p < cand->npositions; p++) {
                size_t b = cand->positions[2 * p];
                size_t s = cand->positions[2 * p + 1];
                if ((long)s >= ends[b]) {
                    selected[2 * nselected] = b;
                    selected[2 * nselected + 1] = s;
                    nselected++;
                    ends[b] = (long)(s + cand->seq.n);
                }
            }
            free(ends);
            saving = (long)nselected *
                         ((long)strlen(body) - (long)strlen(ref)) -
                     (long)def_len;
            if (nselected > 1 && saving > 0 &&
                (!best || saving > best_saving)) {
                free(best_selected);
                best = cand;
                best_saving = saving;
                best_selected = selected;
                best_nselected = nselected;
            } else {
                free(selected);
            }
            free(body);
        }
        if (!best) {
            free(best_selected);
            cands_free(&cands);
            break;
        }
        {
            StrBuf def;
            size_t p;
            sb_init(&def);
            sb_printf(&def, "%s = { ", ref);
            for (i = 0; i < best->seq.n; i++) {
                if (i)
                    sb_putc(&def, ' ');
                sb_puts(&def, best->seq.v[i]);
            }
            sb_puts(&def, " }");
            sv_push(&definitions, sb_steal(&def));
            /* apply replacements in reverse position order */
            for (p = best_nselected; p-- > 0;) {
                size_t b = best_selected[2 * p];
                size_t s = best_selected[2 * p + 1];
                StrVec *words = &blocks[b];
                StrVec next;
                size_t k;
                memset(&next, 0, sizeof next);
                for (k = 0; k < s; k++)
                    sv_push_copy(&next, words->v[k]);
                sv_push_copy(&next, ref);
                for (k = s + best->seq.n; k < words->n; k++)
                    sv_push_copy(&next, words->v[k]);
                sv_free(words);
                *words = next;
            }
        }
        free(best_selected);
        cands_free(&cands);
    }
    if (!definitions.n) {
        size_t b;
        for (b = 0; b < nblocks; b++)
            sv_free(&blocks[b]);
        free(blocks);
        free(block_part);
        parts_free(&parts);
        return xstrdup(text);
    }
    {
        StrVec out_lines;
        int inserted = 0;
        size_t b = 0;
        memset(&out_lines, 0, sizeof out_lines);
        for (i = 0; i < parts.n; i++) {
            if (!parts.v[i].is_block) {
                sv_push_copy(&out_lines, parts.v[i].line);
                continue;
            }
            if (!inserted) {
                size_t d;
                for (d = 0; d < definitions.n; d++)
                    sv_push_copy(&out_lines, definitions.v[d]);
                inserted = 1;
            }
            {
                StrBuf joined;
                size_t k;
                sb_init(&joined);
                for (k = 0; k < blocks[b].n; k++) {
                    if (k)
                        sb_putc(&joined, ' ');
                    sb_puts(&joined, blocks[b].v[k]);
                }
                emit_block(&out_lines, parts.v[i].channel,
                           joined.buf ? joined.buf : "");
                sb_free(&joined);
            }
            b++;
        }
        result = join_result(&out_lines);
        sv_free(&out_lines);
    }
    {
        size_t b;
        for (b = 0; b < nblocks; b++)
            sv_free(&blocks[b]);
    }
    free(blocks);
    free(block_part);
    sv_free(&definitions);
    parts_free(&parts);
    if (text_len_chars(result) < text_len_chars(text))
        return result;
    free(result);
    return xstrdup(text);
}

/* ---- structured_macros (production_v110) ---- */

/* Mutable node lists converted from parse trees. */
typedef struct TList TList;
typedef struct {
    int is_loop;
    char *text;                 /* leaf token (owned) */
    TList *body;                /* loop children (owned) */
    long count;
} MNode;
struct TList {
    MNode *v;
    size_t n, cap;
};

static TList *tlist_new(void)
{
    TList *list = (TList *)xmalloc(sizeof *list);
    memset(list, 0, sizeof *list);
    return list;
}

static void mnode_free(MNode *node)
{
    free(node->text);
    if (node->body) {
        size_t i;
        for (i = 0; i < node->body->n; i++)
            mnode_free(&node->body->v[i]);
        free(node->body->v);
        free(node->body);
    }
}

static void tlist_free(TList *list)
{
    size_t i;
    if (!list)
        return;
    for (i = 0; i < list->n; i++)
        mnode_free(&list->v[i]);
    free(list->v);
    free(list);
}

static TList *tlist_from_pnodes(const PNode *nodes, size_t n)
{
    TList *list = tlist_new();
    size_t i;
    list->v = (MNode *)xmalloc((n ? n : 1) * sizeof *list->v);
    list->cap = n ? n : 1;
    list->n = n;
    for (i = 0; i < n; i++) {
        MNode *node = &list->v[i];
        memset(node, 0, sizeof *node);
        if (nodes[i].is_loop) {
            node->is_loop = 1;
            node->count = nodes[i].count;
            node->body = tlist_from_pnodes(nodes[i].children,
                                           nodes[i].nchildren);
        } else {
            node->text = xstrdup(nodes[i].text);
        }
    }
    return list;
}

static void mnode_text_sb(const MNode *node, StrBuf *out)
{
    if (!node->is_loop) {
        sb_puts(out, node->text);
        return;
    }
    {
        size_t i;
        sb_putc(out, '[');
        for (i = 0; i < node->body->n; i++) {
            if (i)
                sb_putc(out, ' ');
            mnode_text_sb(&node->body->v[i], out);
        }
        sb_printf(out, "]%ld", node->count);
    }
}

static char *mnode_text(const MNode *node)
{
    StrBuf out;
    sb_init(&out);
    mnode_text_sb(node, &out);
    return sb_steal(&out);
}

/* Replace list[start:start+count] with one leaf token. */
static void tlist_replace(TList *list, size_t start, size_t count,
                          const char *token)
{
    size_t i;
    for (i = 0; i < count; i++)
        mnode_free(&list->v[start + i]);
    memmove(&list->v[start + 1], &list->v[start + count],
            (list->n - start - count) * sizeof *list->v);
    list->n -= count - 1;
    memset(&list->v[start], 0, sizeof list->v[start]);
    list->v[start].text = xstrdup(token);
}

/* Macro definitions: number string -> body string. */
typedef struct {
    char *number;
    char *body;
} MacroDef;

typedef struct {
    MacroDef *v;
    size_t n, cap;
} MacroDefVec;

static const char *macro_def_find(const MacroDefVec *defs,
                                  const char *number)
{
    size_t i;
    for (i = 0; i < defs->n; i++)
        if (strcmp(defs->v[i].number, number) == 0)
            return defs->v[i].body;
    return NULL;
}

static void macro_def_set(MacroDefVec *defs, const char *number,
                          const char *body)
{
    size_t i;
    for (i = 0; i < defs->n; i++)
        if (strcmp(defs->v[i].number, number) == 0) {
            free(defs->v[i].body);
            defs->v[i].body = xstrdup(body);
            return;
        }
    if (defs->n == defs->cap) {
        defs->cap = defs->cap ? defs->cap * 2 : 8;
        defs->v = (MacroDef *)xrealloc(defs->v, defs->cap * sizeof *defs->v);
    }
    defs->v[defs->n].number = xstrdup(number);
    defs->v[defs->n].body = xstrdup(body);
    defs->n++;
}

static void macro_defs_free(MacroDefVec *defs)
{
    size_t i;
    for (i = 0; i < defs->n; i++) {
        free(defs->v[i].number);
        free(defs->v[i].body);
    }
    free(defs->v);
    memset(defs, 0, sizeof *defs);
}

/* ^\*(\d+)\s*=\s*\{ on a line; on a full definition-line match
 * (…\{body\}\s*$) also returns the body span. */
static int def_line(const char *line, char **number_out,
                    const char **body_start, const char **body_end,
                    int *full)
{
    size_t i = 1, j;
    if (line[0] != '*' || !isdigit((unsigned char)line[1]))
        return 0;
    while (isdigit((unsigned char)line[i]))
        i++;
    j = i;
    while (isspace((unsigned char)line[j]))
        j++;
    if (line[j] != '=')
        return 0;
    j++;
    while (isspace((unsigned char)line[j]))
        j++;
    if (line[j] != '{')
        return 0;
    if (number_out)
        *number_out = xstrndup(line + 1, i - 1);
    if (body_start) {
        const char *open = line + j;
        const char *close = strchr(open + 1, '}');
        *full = 0;
        if (close) {
            const char *rest = close + 1;
            while (isspace((unsigned char)*rest))
                rest++;
            if (*rest == '\0') {
                *body_start = open + 1;
                *body_end = close;
                *full = 1;
            }
        }
    }
    return 1;
}

static int word_char(int c)
{
    return isalnum((unsigned char)c) || c == '_';
}

/* expand(): recursive *N substitution; NULL on error. */
static char *macro_expand(const MacroDefVec *defs, const char *body,
                          StrVec *stack)
{
    StrBuf out;
    size_t i = 0;
    sb_init(&out);
    while (body[i]) {
        if (body[i] == '*' && isdigit((unsigned char)body[i + 1])) {
            size_t j = i + 1;
            char *number;
            const char *replacement;
            size_t s;
            int in_stack = 0;
            while (isdigit((unsigned char)body[j]))
                j++;
            if (word_char(body[j])) {
                sb_putc(&out, body[i]);
                i++;
                continue;
            }
            number = xstrndup(body + i + 1, j - i - 1);
            replacement = macro_def_find(defs, number);
            for (s = 0; s < stack->n; s++)
                if (strcmp(stack->v[s], number) == 0)
                    in_stack = 1;
            if (!replacement || in_stack) {
                free(number);
                sb_free(&out);
                return NULL;
            }
            sv_push(stack, number);
            {
                char *expanded = macro_expand(defs, replacement, stack);
                stack->n--;
                free(stack->v[stack->n]);
                if (!expanded) {
                    sb_free(&out);
                    return NULL;
                }
                sb_puts(&out, expanded);
                free(expanded);
            }
            i = j;
            continue;
        }
        sb_putc(&out, body[i]);
        i++;
    }
    return sb_steal(&out);
}

/* A structured part: raw line or a channel block of MNodes. */
typedef struct {
    int is_block;
    char *line;
    char channel;
    TList *nodes;
} SPart;

typedef struct {
    SPart *v;
    size_t n, cap;
} SPartVec;

static void sparts_free(SPartVec *parts)
{
    size_t i;
    for (i = 0; i < parts->n; i++) {
        free(parts->v[i].line);
        tlist_free(parts->v[i].nodes);
    }
    free(parts->v);
    memset(parts, 0, sizeof *parts);
}

/* parts_from(): NULL on expansion/parse error. */
static SPartVec *structured_parts(const char *text, int rhythm)
{
    MacroDefVec defs;
    StrVec lines;
    PartVec raw;
    SPartVec *parts;
    size_t i;
    int ok = 1;
    memset(&defs, 0, sizeof defs);
    split_lines(text, &lines);
    for (i = 0; i < lines.n; i++) {
        char *number = NULL;
        const char *bs = NULL, *be = NULL;
        int full = 0;
        if (def_line(lines.v[i], &number, &bs, &be, &full) && full) {
            char *body = xstrndup(bs, (size_t)(be - bs));
            macro_def_set(&defs, number, body);
            free(body);
        }
        free(number);
    }
    memset(&raw, 0, sizeof raw);
    for (i = 0; i < lines.n && ok; i++) {
        const char *line = lines.v[i];
        char ch;
        const char *body;
        /* re.sub(r'^\*\d+\s*=\s*\{[^}]*\}\s*\n?', ''): drop a
         * definition prefix; keep any remainder of the line. */
        if (line[0] == '*' && isdigit((unsigned char)line[1])) {
            size_t j = 1;
            while (isdigit((unsigned char)line[j]))
                j++;
            while (isspace((unsigned char)line[j]))
                j++;
            if (line[j] == '=') {
                j++;
                while (isspace((unsigned char)line[j]))
                    j++;
                if (line[j] == '{') {
                    const char *close = strchr(line + j + 1, '}');
                    if (close) {
                        line = close + 1;
                        while (isspace((unsigned char)*line))
                            line++;
                        if (!*line)
                            continue;
                    }
                }
            }
        }
        if (track_line(line, &ch, &body)) {
            StrVec stack;
            char *expanded;
            memset(&stack, 0, sizeof stack);
            expanded = macro_expand(&defs, body, &stack);
            sv_free(&stack);
            if (!expanded) {
                ok = 0;
                break;
            }
            part_push_block(&raw, ch, expanded);
            free(expanded);
        } else {
            part_push_line(&raw, line);
        }
    }
    sv_free(&lines);
    macro_defs_free(&defs);
    if (!ok) {
        parts_free(&raw);
        return NULL;
    }
    parts = (SPartVec *)xmalloc(sizeof *parts);
    memset(parts, 0, sizeof *parts);
    for (i = 0; i < raw.n; i++) {
        SPart part;
        memset(&part, 0, sizeof part);
        if (!raw.v[i].is_block) {
            part.line = xstrdup(raw.v[i].line);
        } else {
            PNode *root = mparse(raw.v[i].body.buf ? raw.v[i].body.buf
                                                   : "",
                                 rhythm && raw.v[i].channel == 'f', 1);
            if (!root) {
                SPart empty;
                memset(&empty, 0, sizeof empty);
                sparts_free(parts);
                free(parts);
                parts_free(&raw);
                (void)empty;
                return NULL;
            }
            part.is_block = 1;
            part.channel = raw.v[i].channel;
            part.nodes = tlist_from_pnodes(root->children,
                                           root->nchildren);
            pnode_free(root);
        }
        if (parts->n == parts->cap) {
            parts->cap = parts->cap ? parts->cap * 2 : 8;
            parts->v = (SPart *)xrealloc(parts->v,
                                         parts->cap * sizeof *parts->v);
        }
        parts->v[parts->n++] = part;
    }
    parts_free(&raw);
    return parts;
}

/* Locations: every node list with its index path. */
typedef struct {
    TList *list;
    long *path;
    size_t pathlen;
    int grammar;
} Loc;

typedef struct {
    Loc *v;
    size_t n, cap;
} LocVec;

static void loc_walk(LocVec *locs, TList *list, long *path,
                     size_t pathlen, int grammar)
{
    Loc *loc;
    size_t i;
    if (locs->n == locs->cap) {
        locs->cap = locs->cap ? locs->cap * 2 : 16;
        locs->v = (Loc *)xrealloc(locs->v, locs->cap * sizeof *locs->v);
    }
    loc = &locs->v[locs->n++];
    loc->list = list;
    loc->path = (long *)xmalloc((pathlen ? pathlen : 1) * sizeof *loc->path);
    memcpy(loc->path, path, pathlen * sizeof *loc->path);
    loc->pathlen = pathlen;
    loc->grammar = grammar;
    for (i = 0; i < list->n; i++) {
        if (list->v[i].is_loop) {
            long *child = (long *)xmalloc((pathlen + 1) * sizeof *child);
            memcpy(child, path, pathlen * sizeof *child);
            child[pathlen] = (long)i;
            loc_walk(locs, list->v[i].body, child, pathlen + 1, grammar);
            free(child);
        }
    }
}

static void locs_free(LocVec *locs)
{
    size_t i;
    for (i = 0; i < locs->n; i++)
        free(locs->v[i].path);
    free(locs->v);
    memset(locs, 0, sizeof *locs);
}

/* occupied: path prefix -> appended start list (insertion order). */
typedef struct {
    long *prefix;
    size_t plen;
    long *starts;
    size_t n, cap;
} Occ;

typedef struct {
    Occ *v;
    size_t n, cap;
} OccVec;

static Occ *occ_find(OccVec *occ, const long *prefix, size_t plen,
                     int create)
{
    size_t i;
    for (i = 0; i < occ->n; i++)
        if (occ->v[i].plen == plen &&
            memcmp(occ->v[i].prefix, prefix, plen * sizeof(long)) == 0)
            return &occ->v[i];
    if (!create)
        return NULL;
    if (occ->n == occ->cap) {
        occ->cap = occ->cap ? occ->cap * 2 : 8;
        occ->v = (Occ *)xrealloc(occ->v, occ->cap * sizeof *occ->v);
    }
    {
        Occ *entry = &occ->v[occ->n++];
        memset(entry, 0, sizeof *entry);
        entry->prefix = (long *)xmalloc((plen ? plen : 1) * sizeof(long));
        memcpy(entry->prefix, prefix, plen * sizeof(long));
        entry->plen = plen;
        return entry;
    }
}

static void occ_append(Occ *entry, long start)
{
    if (entry->n == entry->cap) {
        entry->cap = entry->cap ? entry->cap * 2 : 4;
        entry->starts = (long *)xrealloc(entry->starts,
                                         entry->cap * sizeof *entry->starts);
    }
    entry->starts[entry->n++] = start;
}

static void occ_free(OccVec *occ)
{
    size_t i;
    for (i = 0; i < occ->n; i++) {
        free(occ->v[i].prefix);
        free(occ->v[i].starts);
    }
    free(occ->v);
    memset(occ, 0, sizeof *occ);
}

/* bisect_right on the list as stored (insertion order). */
static size_t occ_bisect_right(const Occ *entry, long value)
{
    size_t lo = 0, hi = entry->n;
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (entry->starts[mid] <= value)
            lo = mid + 1;
        else
            hi = mid;
    }
    return lo;
}

/* Python tuple-of-str comparison for ranked sorting. */
static int seq_cmp(const StrVec *a, const StrVec *b)
{
    size_t i, n = a->n < b->n ? a->n : b->n;
    for (i = 0; i < n; i++) {
        int cmp = strcmp(a->v[i], b->v[i]);
        if (cmp)
            return cmp;
    }
    if (a->n == b->n)
        return 0;
    return a->n < b->n ? -1 : 1;
}

typedef struct {
    long saving;
    PtrVec seq;                 /* borrowed from the candidate */
    size_t *selected;           /* (loc, start) pairs, owned */
    size_t nselected;
    int grammar;
} Ranked;

static int ranked_cmp(const void *a, const void *b)
{
    const Ranked *ra = (const Ranked *)a;
    const Ranked *rb = (const Ranked *)b;
    if (ra->saving != rb->saving)
        return ra->saving < rb->saving ? 1 : -1;
    /* PtrVec shares StrVec's layout; compare through a
     * same-shaped view */
    return seq_cmp((const StrVec *)&ra->seq,
                   (const StrVec *)&rb->seq);
}

typedef struct {
    size_t loc, start;
} PosPair;

static int pospair_cmp(const void *a, const void *b)
{
    const PosPair *pa = (const PosPair *)a;
    const PosPair *pb = (const PosPair *)b;
    if (pa->loc != pb->loc)
        return pa->loc < pb->loc ? -1 : 1;
    if (pa->start != pb->start)
        return pa->start < pb->start ? -1 : 1;
    return 0;
}

/* (path length, (loc, start)) ordering for candidate positions,
 * with the location table passed through a file-scope pointer */
static const LocVec *pos_sort_locs;

static int pospair_path_cmp(const void *a, const void *b)
{
    const PosPair *pa = (const PosPair *)a;
    const PosPair *pb = (const PosPair *)b;
    size_t la = pos_sort_locs->v[pa->loc].pathlen;
    size_t lb = pos_sort_locs->v[pb->loc].pathlen;
    if (la != lb)
        return la < lb ? -1 : 1;
    return pospair_cmp(a, b);
}

static int pospair_cmp_desc(const void *a, const void *b)
{
    return -pospair_cmp(a, b);
}

/* textwrap.wrap(definition, width=120, break_long_words=False,
 * break_on_hyphens=False) for single-space-separated words. */
static void wrap_definition(StrVec *lines, const char *definition)
{
    StrVec words;
    StrBuf current;
    size_t i;
    memset(&words, 0, sizeof words);
    {
        const char *p = definition;
        while (*p) {
            const char *start;
            while (*p == ' ' || *p == '\t')
                p++;
            if (!*p)
                break;
            start = p;
            while (*p && *p != ' ' && *p != '\t')
                p++;
            sv_push(&words, xstrndup(start, (size_t)(p - start)));
        }
    }
    sb_init(&current);
    for (i = 0; i < words.n; i++) {
        if (!current.len) {
            sb_puts(&current, words.v[i]);
        } else if (current.len + 1 + strlen(words.v[i]) <= 120) {
            sb_putc(&current, ' ');
            sb_puts(&current, words.v[i]);
        } else {
            sv_push(lines, sb_steal(&current));
            sb_init(&current);
            sb_puts(&current, words.v[i]);
        }
    }
    if (current.len || !words.n)
        sv_push(lines, sb_steal(&current));
    else
        sb_free(&current);
    sv_free(&words);
}

static char *structured_emit(SPartVec *parts, StrVec *definitions)
{
    StrVec lines;
    int inserted = 0;
    size_t i;
    char *result;
    memset(&lines, 0, sizeof lines);
    for (i = 0; i < parts->n; i++) {
        if (!parts->v[i].is_block) {
            sv_push_copy(&lines, parts->v[i].line);
            continue;
        }
        if (!inserted) {
            size_t d;
            for (d = 0; d < definitions->n; d++)
                wrap_definition(&lines, definitions->v[d]);
            inserted = 1;
        }
        {
            StrBuf joined;
            size_t k;
            sb_init(&joined);
            for (k = 0; k < parts->v[i].nodes->n; k++) {
                char *word = mnode_text(&parts->v[i].nodes->v[k]);
                if (k)
                    sb_putc(&joined, ' ');
                sb_puts(&joined, word);
                free(word);
            }
            emit_block(&lines, parts->v[i].channel,
                       joined.buf ? joined.buf : "");
            sb_free(&joined);
        }
    }
    result = join_result(&lines);
    sv_free(&lines);
    return result;
}

/* structured_macros.select(): NULL on error. When audit is
 * non-NULL, the per-macro audit rows are appended to it (caller
 * frees with macro_audit_free()). */
static char *structured_select(const char *text, int width,
                               int first_rank,
                               MacroAuditRow **audit, size_t *naudit)
{
    int rhythm = opll_mode_rhythm(text);
    SPartVec *parts = structured_parts(text, rhythm);
    StrVec definitions;
    int number;
    char *result;
    size_t capaudit = 0;
    if (!parts)
        return NULL;
    memset(&definitions, 0, sizeof definitions);
    for (number = 0; number < 32; number++) {
        LocVec locs;
        CandVec cands;
        StrVec *loc_words = NULL;   /* per-loc words, round-lived */
        long *ends;             /* per loc, shared across candidates */
        OccVec occupied;
        Ranked *ranked = NULL;
        size_t nranked = 0, capranked = 0;
        size_t i, li;
        char ref[16];
        int have_pick = 0;
        Ranked pick;
        memset(&locs, 0, sizeof locs);
        memset(&cands, 0, sizeof cands);
        memset(&occupied, 0, sizeof occupied);
        snprintf(ref, sizeof ref, "*%d", number);
        for (i = 0; i < parts->n; i++) {
            if (!parts->v[i].is_block)
                continue;
            {
                long path[1];
                path[0] = (long)i;
                loc_walk(&locs, parts->v[i].nodes, path, 1,
                         rhythm && parts->v[i].channel == 'f');
            }
        }
        /* candidate scan; the per-loc word strings live for the
         * whole round because candidates borrow them */
        loc_words = (StrVec *)xmalloc(
            (locs.n ? locs.n : 1) * sizeof *loc_words);
        memset(loc_words, 0,
               (locs.n ? locs.n : 1) * sizeof *loc_words);
        for (li = 0; li < locs.n; li++) {
            TList *list = locs.v[li].list;
            StrVec words;
            size_t start;
            memset(&words, 0, sizeof words);
            for (i = 0; i < list->n; i++)
                sv_push(&words, mnode_text(&list->v[i]));
            for (start = 0; start < words.n; start++) {
                long body_length = 0;
                size_t size;
                if (strcmp(words.v[start], "&") == 0 ||
                    strchr(words.v[start], '*'))
                    continue;
                for (size = 1; size <= (size_t)width &&
                               start + size <= words.n;
                     size++) {
                    size_t stop = start + size;
                    body_length += (long)strlen(words.v[stop - 1]) +
                                   (size > 1 ? 1 : 0);
                    if (body_length > 512 ||
                        strchr(words.v[stop - 1], '*'))
                        break;
                    if (strcmp(words.v[stop - 1], "&") == 0 ||
                        (stop < words.n &&
                         strcmp(words.v[stop], "&") == 0))
                        continue;
                    {
                        Cand *cand = cand_find_or_add(
                            &cands, locs.v[li].grammar, words.v + start,
                            size);
                        cand_add_position(cand, li, start);
                    }
                }
            }
            loc_words[li] = words;
        }
        for (i = 0; i < cands.n; i++) {
            Cand *cand = &cands.v[i];
            /* Python creates ends/occupied fresh for every
             * candidate; sharing them across candidates shrinks
             * later candidates' selections. ends is allocated
             * after the pre-filter below: allocating it here
             * leaked the array for every filtered candidate
             * (hundreds of MB on real songs). */
            ends = NULL;
            memset(&occupied, 0, sizeof occupied);
            StrBuf body_sb;
            char *body;
            size_t def_len, p;
            PosPair *sorted = NULL, *selected = NULL;
            size_t nselected = 0;
            long saving;
            sb_init(&body_sb);
            {
                size_t k;
                for (k = 0; k < cand->seq.n; k++) {
                    if (k)
                        sb_putc(&body_sb, ' ');
                    sb_puts(&body_sb, cand->seq.v[k]);
                }
            }
            body = sb_steal(&body_sb);
            def_len = strlen(ref) + 5 + strlen(body) + 2 + 1;
            if (cand->npositions < 2 ||
                (long)cand->npositions *
                            ((long)strlen(body) - (long)strlen(ref)) -
                        (long)def_len <=
                    0) {
                free(body);
                continue;
            }
            ends = (long *)xmalloc((locs.n ? locs.n : 1) *
                                   sizeof *ends);
            memset(ends, 0, (locs.n ? locs.n : 1) * sizeof *ends);
            sorted = (PosPair *)xmalloc(cand->npositions *
                                        sizeof *sorted);
            for (p = 0; p < cand->npositions; p++) {
                sorted[p].loc = cand->positions[2 * p];
                sorted[p].start = cand->positions[2 * p + 1];
            }
            /* sort by (len(path), (loc, start)), as Python's
             * sorted() does; a bubble sort here is quadratic in
             * the position count and stalls real songs */
            pos_sort_locs = &locs;
            qsort(sorted, cand->npositions, sizeof *sorted,
                  pospair_path_cmp);
            selected = (PosPair *)xmalloc(cand->npositions *
                                          sizeof *selected);
            for (p = 0; p < cand->npositions; p++) {
                size_t loc = sorted[p].loc;
                size_t start = sorted[p].start;
                const Loc *entry = &locs.v[loc];
                size_t depth;
                int covered = 0;
                if ((long)start < ends[loc])
                    continue;
                for (depth = 1; depth < entry->pathlen && !covered;
                     depth++) {
                    Occ *occ = occ_find(&occupied, entry->path,
                                        depth, 0);
                    if (!occ)
                        continue;
                    {
                        long at = entry->path[depth];
                        size_t index = occ_bisect_right(occ, at);
                        if (index > 0 &&
                            at < occ->starts[index - 1] +
                                     (long)cand->seq.n)
                            covered = 1;
                    }
                }
                if (covered)
                    continue;
                selected[nselected].loc = loc;
                selected[nselected].start = start;
                nselected++;
                ends[loc] = (long)(start + cand->seq.n);
                occ_append(occ_find(&occupied, entry->path,
                                    entry->pathlen, 1),
                           (long)start);
            }
            free(sorted);
            saving = (long)nselected *
                         ((long)strlen(body) - (long)strlen(ref)) -
                     (long)def_len;
            if (nselected > 1 && saving > 0) {
                if (nranked == capranked) {
                    capranked = capranked ? capranked * 2 : 8;
                    ranked = (Ranked *)xrealloc(
                        ranked, capranked * sizeof *ranked);
                }
                ranked[nranked].saving = saving;
                ranked[nranked].seq = cand->seq;   /* borrowed */
                ranked[nranked].selected =
                    (size_t *)xmalloc(nselected * 2 * sizeof(size_t));
                for (p = 0; p < nselected; p++) {
                    ranked[nranked].selected[2 * p] = selected[p].loc;
                    ranked[nranked].selected[2 * p + 1] =
                        selected[p].start;
                }
                ranked[nranked].nselected = nselected;
                ranked[nranked].grammar =
                    cand->grammar;
                nranked++;
            }
            free(selected);
            free(body);
            free(ends);
            occ_free(&occupied);
        }
        if (!nranked) {
            for (i = 0; i < nranked; i++)
                free(ranked[i].selected);
            free(ranked);
            for (li = 0; li < locs.n; li++)
                sv_free(&loc_words[li]);
            free(loc_words);
            locs_free(&locs);
            cands_free(&cands);
            break;
        }
        qsort(ranked, nranked, sizeof *ranked, ranked_cmp);
        {
            size_t pick_index = 0;
            if (number == 0 && first_rank > 0)
                pick_index = (size_t)first_rank;
            if (pick_index > nranked - 1)
                pick_index = nranked - 1;
            pick = ranked[pick_index];
            have_pick = 1;
        }
        if (have_pick) {
            StrBuf def;
            PosPair *apply;
            size_t p;
            sb_init(&def);
            sb_printf(&def, "%s = { ", ref);
            for (i = 0; i < pick.seq.n; i++) {
                if (i)
                    sb_putc(&def, ' ');
                sb_puts(&def, pick.seq.v[i]);
            }
            sb_puts(&def, " }");
            sv_push(&definitions, sb_steal(&def));
            if (audit) {
                MacroAuditRow *row;
                JVal *locs_json = jv_array();
                StrBuf body_sb;
                size_t ap;
                if (*naudit == capaudit) {
                    capaudit = capaudit ? capaudit * 2 : 8;
                    *audit = (MacroAuditRow *)xrealloc(
                        *audit, capaudit * sizeof **audit);
                }
                row = &(*audit)[(*naudit)++];
                row->macro_id = number;
                sb_init(&body_sb);
                for (ap = 0; ap < pick.seq.n; ap++) {
                    if (ap)
                        sb_putc(&body_sb, ' ');
                    sb_puts(&body_sb, pick.seq.v[ap]);
                }
                row->body = sb_steal(&body_sb);
                row->occurrences = (long)pick.nselected;
                row->estimated_saving = pick.saving;
                row->rhythm = pick.grammar;
                for (ap = 0; ap < pick.nselected; ap++) {
                    size_t loc = pick.selected[2 * ap];
                    JVal *entry = jv_array();
                    JVal *path = jv_array();
                    size_t d;
                    for (d = 0; d < locs.v[loc].pathlen; d++)
                        jv_push(path, jv_int(locs.v[loc].path[d]));
                    jv_push(entry, path);
                    jv_push(entry,
                            jv_int((long)pick.selected[2 * ap + 1]));
                    jv_push(entry, jv_int((long)pick.seq.n));
                    jv_push(locs_json, entry);
                }
                row->locations = jv_dumps(locs_json, 0, 1);
                jv_free(locs_json);
            }
            apply = (PosPair *)xmalloc(pick.nselected * sizeof *apply);
            for (p = 0; p < pick.nselected; p++) {
                apply[p].loc = pick.selected[2 * p];
                apply[p].start = pick.selected[2 * p + 1];
            }
            qsort(apply, pick.nselected, sizeof *apply,
                  pospair_cmp_desc);
            for (p = 0; p < pick.nselected; p++)
                tlist_replace(locs.v[apply[p].loc].list,
                              apply[p].start, pick.seq.n, ref);
            free(apply);
        }
        for (i = 0; i < nranked; i++)
            free(ranked[i].selected);
        free(ranked);
        for (li = 0; li < locs.n; li++)
            sv_free(&loc_words[li]);
        free(loc_words);
        locs_free(&locs);
        cands_free(&cands);
        if (!have_pick)
            break;
    }
    result = structured_emit(parts, &definitions);
    sv_free(&definitions);
    sparts_free(parts);
    free(parts);
    return result;
}

/* expanded() equality via the v110 analyzer (mmltext variant 1). */
static int expanded_equal(const char *a, const char *b)
{
    AnalyzedMml aa, ab;
    size_t i;
    int equal = 1;
    if (analyze_mml(a, 1, &aa) != 0)
        return 0;
    if (analyze_mml(b, 1, &ab) != 0) {
        analyzed_free(&aa);
        return 0;
    }
    if (aa.ntracks != ab.ntracks)
        equal = 0;
    for (i = 0; equal && i < aa.ntracks; i++) {
        TNode **la = NULL, **lb = NULL;
        size_t na, nb, j;
        if (aa.tracks[i].channel != ab.tracks[i].channel) {
            equal = 0;
            break;
        }
        na = tnode_leaves(aa.tracks[i].nodes, aa.tracks[i].nnodes, &la);
        nb = tnode_leaves(ab.tracks[i].nodes, ab.tracks[i].nnodes, &lb);
        if (na != nb)
            equal = 0;
        for (j = 0; equal && j < na; j++) {
            if (strcmp(la[j]->text, lb[j]->text) != 0 ||
                la[j]->start != lb[j]->start ||
                la[j]->end != lb[j]->end)
                equal = 0;
        }
        free(la);
        free(lb);
    }
    analyzed_free(&aa);
    analyzed_free(&ab);
    return equal;
}

char *merge_enhance_macros(const char *text)
{
    static const int choices[4][2] = {
        {24, 0}, {64, 0}, {64, 1}, {64, 2}
    };
    char *best = merge_compress_macros(text);
    size_t i;
    for (i = 0; i < 4; i++) {
        char *result = structured_select(text, choices[i][0],
                                         choices[i][1], NULL, NULL);
        if (!result) {
            free(best);
            return NULL;
        }
        if (!expanded_equal(result, text)) {
            free(result);
            free(best);
            return NULL;
        }
        if (text_len_chars(result) < text_len_chars(best)) {
            free(best);
            best = result;
        } else {
            free(result);
        }
    }
    return best;
}

static void macro_audit_free(MacroAuditRow *rows, size_t nrows)
{
    size_t i;
    for (i = 0; i < nrows; i++) {
        free(rows[i].body);
        free(rows[i].locations);
    }
    free(rows);
}

char *merge_enhance_macros_d(const char *text, const char *dump_prefix)
{
    static const int choices[4][2] = {
        {24, 0}, {64, 0}, {64, 1}, {64, 2}
    };
    static const char *const names[5] = {
        "baseline", "width24-first0", "width64-first0",
        "width64-first1", "width64-first2"
    };
    char *texts[5];
    MacroAuditRow *audits[5];
    size_t naudit[5];
    int best = 0, i;
    for (i = 0; i < 5; i++) {
        texts[i] = NULL;
        audits[i] = NULL;
        naudit[i] = 0;
    }
    texts[0] = merge_compress_macros(text);
    audits[0] = NULL;
    naudit[0] = 0;
    for (i = 0; i < 4; i++) {
        audits[i + 1] = NULL;
        naudit[i + 1] = 0;
        texts[i + 1] = structured_select(text, choices[i][0],
                                         choices[i][1],
                                         &audits[i + 1],
                                         &naudit[i + 1]);
        if (!texts[i + 1] || !expanded_equal(texts[i + 1], text)) {
            int j;
            for (j = 0; j < 5; j++) {
                free(texts[j]);
                macro_audit_free(audits[j], naudit[j]);
            }
            return NULL;
        }
    }
    for (i = 1; i < 5; i++)
        if (text_len_chars(texts[i]) < text_len_chars(texts[best]))
            best = i;
    /* <prefix>.macros.csv */
    {
        CsvTable table;
        char *path = (char *)xmalloc(strlen(dump_prefix) + 16);
        size_t r;
        memset(&table, 0, sizeof table);
        table.nfields = 6;
        table.fields = (char **)xmalloc(6 * sizeof *table.fields);
        table.fields[0] = xstrdup("macro_id");
        table.fields[1] = xstrdup("body");
        table.fields[2] = xstrdup("occurrences");
        table.fields[3] = xstrdup("estimated_saving");
        table.fields[4] = xstrdup("rhythm");
        table.fields[5] = xstrdup("locations");
        sprintf(path, "%s.macros.csv", dump_prefix);
        for (r = 0; r < naudit[best]; r++) {
            MacroAuditRow *row = &audits[best][r];
            char num[32];
            size_t ri = table.nrows++;
            table.rows = (char ***)xrealloc(
                table.rows, table.nrows * sizeof *table.rows);
            table.rows[ri] = (char **)xmalloc(6 * sizeof(char *));
            snprintf(num, sizeof num, "%ld", row->macro_id);
            table.rows[ri][0] = xstrdup(num);
            table.rows[ri][1] = xstrdup(row->body);
            snprintf(num, sizeof num, "%ld", row->occurrences);
            table.rows[ri][2] = xstrdup(num);
            snprintf(num, sizeof num, "%ld", row->estimated_saving);
            table.rows[ri][3] = xstrdup(num);
            table.rows[ri][4] = xstrdup(row->rhythm ? "True" : "False");
            table.rows[ri][5] = xstrdup(row->locations);
        }
        csvtab_write(path, &table);
        csvtab_free(&table);
        free(path);
    }
    /* <prefix>.macro_selection.json */
    {
        JVal *root = jv_object();
        JVal *alts = jv_array();
        char *path = (char *)xmalloc(strlen(dump_prefix) + 24);
        char *json_text;
        FILE *fp;
        jv_set(root, "selected", jv_string(names[best]));
        jv_set(root, "original_characters",
               jv_int((long long)text_len_chars(text)));
        jv_set(root, "selected_characters",
               jv_int((long long)text_len_chars(texts[best])));
        for (i = 0; i < 5; i++) {
            JVal *alt = jv_object();
            jv_set(alt, "strategy", jv_string(names[i]));
            jv_set(alt, "characters",
                   jv_int((long long)text_len_chars(texts[i])));
            jv_push(alts, alt);
        }
        jv_set(root, "alternatives", alts);
        json_text = jv_dumps(root, 2, 1);
        jv_free(root);
        sprintf(path, "%s.macro_selection.json", dump_prefix);
        fp = fopen(path, "wb");
        if (fp) {
            fwrite(json_text, 1, strlen(json_text), fp);
            fputc('\n', fp);
            fclose(fp);
        }
        free(json_text);
        free(path);
    }
    {
        char *result = texts[best];
        for (i = 0; i < 5; i++) {
            if (i != best)
                free(texts[i]);
            macro_audit_free(audits[i], naudit[i]);
        }
        return result;
    }
}
