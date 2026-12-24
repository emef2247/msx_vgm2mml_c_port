/*
 * merge.c - py/mml_format.py, py/macro_budget.py,
 * py/mml_layout.py, py/gd3.py and _build_merged_mml()
 * (py/vgm2mml.py), milestone 6.
 *
 * GD3 titles: Python decodes UTF-16LE and finally encodes the
 * whole MML as cp932. Here the title is converted per character
 * through iconv CP932 ('?' for unencodable characters, matching
 * errors='replace'); the mapping can differ from Python's cp932
 * codec for a few extension characters. The fixtures carry no
 * GD3, so this does not affect the equivalence harness.
 */
#include <ctype.h>
#include <iconv.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "merge.h"
#include "mmltext.h"
#include "util.h"

/* ---- _scan(): structural character positions ---- */

typedef struct {
    size_t *idx;
    char *chr;
    size_t n, cap;
} ScanOut;

static void scan_push(ScanOut *out, size_t index, char c)
{
    if (out->n == out->cap) {
        out->cap = out->cap ? out->cap * 2 : 64;
        out->idx = (size_t *)xrealloc(out->idx, out->cap * sizeof *out->idx);
        out->chr = (char *)xrealloc(out->chr, out->cap * sizeof *out->chr);
    }
    out->idx[out->n] = index;
    out->chr[out->n] = c;
    out->n++;
}

static void scan_text(const char *text, size_t len, ScanOut *out)
{
    size_t i;
    int quote = 0, escaped = 0, comment = 0;
    memset(out, 0, sizeof *out);
    for (i = 0; i < len; i++) {
        char c = text[i];
        /* CP932 double-byte characters (e.g. in the GD3 #title
         * line) can carry trail bytes that alias quotes, escapes
         * and braces; Python scans the decoded string, so consume
         * the pair as one opaque character. */
        if (((unsigned char)c >= 0x81 && (unsigned char)c <= 0x9F) ||
            ((unsigned char)c >= 0xE0 && (unsigned char)c <= 0xFC)) {
            if (i + 1 < len) {
                if (!comment && !quote)
                    scan_push(out, i, c);
                i++;
                continue;
            }
        }
        if (comment) {
            if (c == '\r' || c == '\n')
                comment = 0;
            continue;
        }
        if (quote) {
            if (escaped)
                escaped = 0;
            else if (c == '\\')
                escaped = 1;
            else if (c == quote)
                quote = 0;
            continue;
        }
        if (c == ';') {
            comment = 1;
            scan_push(out, i, c);
            continue;
        }
        if (c == '"' || c == '\'')
            quote = c;
        else
            scan_push(out, i, c);
    }
}

static void scan_free(ScanOut *out)
{
    free(out->idx);
    free(out->chr);
    memset(out, 0, sizeof *out);
}

static long scan_balance(const char *text, size_t len)
{
    ScanOut scan;
    long balance = 0;
    size_t i;
    scan_text(text, len, &scan);
    for (i = 0; i < scan.n; i++) {
        if (scan.chr[i] == '{')
            balance++;
        else if (scan.chr[i] == '}')
            balance--;
    }
    scan_free(&scan);
    return balance;
}

/* ---- shared line splitting ---- */

/* Split keeping endings; each entry is a malloc'd line. */
static void split_keepends(const char *text, StrVec *out)
{
    const char *p = text;
    memset(out, 0, sizeof *out);
    while (*p) {
        const char *eol = strchr(p, '\n');
        if (!eol) {
            sv_push_copy(out, p);
            break;
        }
        sv_push(out, xstrndup(p, (size_t)(eol - p) + 1));
        p = eol + 1;
    }
}

/* Python str.split('\n'): every piece, including a trailing ''. */
static void split_char(const char *text, StrVec *out)
{
    const char *p = text;
    memset(out, 0, sizeof *out);
    for (;;) {
        const char *eol = strchr(p, '\n');
        if (!eol) {
            sv_push_copy(out, p);
            break;
        }
        sv_push(out, xstrndup(p, (size_t)(eol - p)));
        p = eol + 1;
    }
}

/* Python str.splitlines() for \n / \r\n text. */
static void split_lines_py(const char *text, StrVec *out)
{
    const char *p = text;
    memset(out, 0, sizeof *out);
    while (*p) {
        const char *eol = p;
        size_t len;
        while (*eol && *eol != '\n' && *eol != '\r')
            eol++;
        len = (size_t)(eol - p);
        if (len && p[len - 1] == '\r')
            len--;
        sv_push(out, xstrndup(p, len));
        if (*eol == '\r' && eol[1] == '\n')
            eol++;
        if (*eol)
            eol++;
        p = eol;
    }
}

static char *strip_span(const char *text, size_t len)
{
    size_t start = 0, end = len;
    while (start < end && isspace((unsigned char)text[start]))
        start++;
    while (end > start && isspace((unsigned char)text[end - 1]))
        end--;
    return xstrndup(text + start, end - start);
}

static char *rstrip_dup(const char *text)
{
    size_t len = strlen(text);
    while (len && isspace((unsigned char)text[len - 1]))
        len--;
    return xstrndup(text, len);
}

/* ---- mml_format._layout ---- */

static void layout_into(StrVec *result, const char *body,
                        const char *prefix, long width)
{
    ScanOut scan;
    StrVec chunks;
    size_t consumed = 0, start = 0, i, ci;
    size_t prefix_len = strlen(prefix);
    memset(&chunks, 0, sizeof chunks);
    scan_text(body, strlen(body), &scan);
    for (i = 0; i < scan.n; i++) {
        size_t index = scan.idx[i];
        char c = scan.chr[i];
        size_t end;
        if (index < consumed || (c != '[' && c != ']'))
            continue;
        sv_push(&chunks, xstrndup(body + start, index - start));
        end = index + 1;
        if (c == ']') {
            size_t j = end;
            while (body[j] == ' ' || body[j] == '\t')
                j++;
            if (isdigit((unsigned char)body[j])) {
                size_t k = j;
                while (isdigit((unsigned char)body[k]))
                    k++;
                {
                    StrBuf chunk;
                    sb_init(&chunk);
                    sb_putc(&chunk, ']');
                    sb_putn(&chunk, body + j, k - j);
                    sv_push(&chunks, sb_steal(&chunk));
                }
                end = k;
            } else {
                sv_push_copy(&chunks, "]");
            }
        } else {
            sv_push_copy(&chunks, "[");
        }
        start = consumed = end;
    }
    sv_push_copy(&chunks, body + start);
    scan_free(&scan);
    for (ci = 0; ci < chunks.n; ci++) {
        char *chunk = strip_span(chunks.v[ci], strlen(chunks.v[ci]));
        if (!chunk[0]) {
            free(chunk);
            continue;
        }
        for (;;) {
            ScanOut bounds;
            long limit;
            long cut = -1;
            size_t bi;
            if ((long)(prefix_len + strlen(chunk)) <= width)
                break;
            limit = width - (long)prefix_len;
            scan_text(chunk, strlen(chunk), &bounds);
            for (bi = 0; bi < bounds.n; bi++)
                if ((bounds.chr[bi] == ' ' || bounds.chr[bi] == '\t') &&
                    bounds.idx[bi] > 0 && (long)bounds.idx[bi] <= limit)
                    cut = (long)bounds.idx[bi];
            scan_free(&bounds);
            if (cut < 0)
                break;
            {
                char *head = xstrndup(chunk, (size_t)cut);
                {
                    size_t hlen = strlen(head);
                    while (hlen && isspace((unsigned char)head[hlen - 1]))
                        head[--hlen] = '\0';
                }
                {
                    StrBuf line;
                    sb_init(&line);
                    sb_puts(&line, prefix);
                    sb_puts(&line, head);
                    sv_push(result, sb_steal(&line));
                }
                free(head);
            }
            {
                const char *rest = chunk + cut;
                char *next;
                while (isspace((unsigned char)*rest))
                    rest++;
                next = xstrdup(rest);
                free(chunk);
                chunk = next;
            }
        }
        {
            StrBuf line;
            sb_init(&line);
            sb_puts(&line, prefix);
            sb_puts(&line, chunk);
            sv_push(result, sb_steal(&line));
        }
        free(chunk);
    }
    sv_free(&chunks);
}

/* ^\s*\*\d+\s*=\s*\{ on a code line. */
static int format_macro_match(const char *code)
{
    size_t i = 0;
    while (isspace((unsigned char)code[i]))
        i++;
    if (code[i] != '*')
        return 0;
    i++;
    if (!isdigit((unsigned char)code[i]))
        return 0;
    while (isdigit((unsigned char)code[i]))
        i++;
    while (isspace((unsigned char)code[i]))
        i++;
    if (code[i] != '=')
        return 0;
    i++;
    while (isspace((unsigned char)code[i]))
        i++;
    return code[i] == '{';
}

/* ^(\s*[1-9a-hA-H]\s+)(.*)$ : prefix length and body offset. */
static int format_track_match(const char *code, size_t *prefix_len)
{
    size_t i = 0;
    while (isspace((unsigned char)code[i]))
        i++;
    if (!((code[i] >= '1' && code[i] <= '9') ||
          (code[i] >= 'a' && code[i] <= 'h') ||
          (code[i] >= 'A' && code[i] <= 'H')))
        return 0;
    i++;
    if (!isspace((unsigned char)code[i]))
        return 0;
    while (isspace((unsigned char)code[i]))
        i++;
    *prefix_len = i;
    return 1;
}

char *merge_format_mml(const char *text)
{
    StrVec lines;
    StrBuf out;
    long depth = 0;
    size_t li = 0;
    split_keepends(text, &lines);
    sb_init(&out);
    while (li < lines.n) {
        const char *line = lines.v[li];
        size_t llen = strlen(line);
        const char *ending = "";
        size_t elen = 0, clen = llen;
        char *code;
        if (llen >= 2 && strcmp(line + llen - 2, "\r\n") == 0) {
            ending = "\r\n";
            elen = 2;
        } else if (llen >= 1 && line[llen - 1] == '\n') {
            ending = "\n";
            elen = 1;
        }
        clen = llen - elen;
        code = xstrndup(line, clen);
        if (depth == 0 && format_macro_match(code)) {
            StrBuf block;
            long balance;
            size_t opening = SIZE_MAX, closing = SIZE_MAX;
            int comment = 0;
            ScanOut scan;
            size_t si;
            sb_init(&block);
            sb_puts(&block, line);
            balance = scan_balance(block.buf, block.len);
            while (balance > 0 && li + 1 < lines.n) {
                li++;
                sb_puts(&block, lines.v[li]);
                balance = scan_balance(block.buf, block.len);
            }
            scan_text(block.buf, block.len, &scan);
            for (si = 0; si < scan.n; si++) {
                if (scan.chr[si] == '{' && opening == SIZE_MAX)
                    opening = scan.idx[si];
                if (scan.chr[si] == '}' && closing == SIZE_MAX)
                    closing = scan.idx[si];
                if (scan.chr[si] == ';')
                    comment = 1;
            }
            scan_free(&scan);
            if (balance != 0 || closing == SIZE_MAX || comment) {
                sb_puts(&out, block.buf);
            } else {
                const char *newline =
                    strstr(block.buf, "\r\n") ? "\r\n" : "\n";
                char *body = xstrndup(block.buf + opening + 1,
                                      closing - opening - 1);
                StrVec formatted;
                size_t fi;
                memset(&formatted, 0, sizeof formatted);
                layout_into(&formatted, body, "", 120);
                free(body);
                sb_putn(&out, block.buf, opening + 1);
                sb_puts(&out, newline);
                for (fi = 0; fi < formatted.n; fi++) {
                    if (fi)
                        sb_puts(&out, newline);
                    sb_puts(&out, formatted.v[fi]);
                }
                sb_puts(&out, newline);
                sb_putc(&out, '}');
                sb_puts(&out, block.buf + closing + 1);
                sv_free(&formatted);
            }
            sb_free(&block);
            li++;
        } else if (depth == 0) {
            size_t prefix_len = 0;
            if (format_track_match(code, &prefix_len)) {
                const char *body = code + prefix_len;
                ScanOut scan;
                long semicolon = -1;
                size_t si;
                scan_text(body, strlen(body), &scan);
                for (si = 0; si < scan.n; si++)
                    if (scan.chr[si] == ';') {
                        semicolon = (long)scan.idx[si];
                        break;
                    }
                scan_free(&scan);
                if (semicolon < 0) {
                    StrVec formatted;
                    size_t fi;
                    memset(&formatted, 0, sizeof formatted);
                    {
                        char *prefix = xstrndup(code, prefix_len);
                        layout_into(&formatted, body, prefix, 120);
                        free(prefix);
                    }
                    if (formatted.n) {
                        const char *joiner = elen ? ending : "\n";
                        for (fi = 0; fi < formatted.n; fi++) {
                            if (fi)
                                sb_puts(&out, joiner);
                            sb_puts(&out, formatted.v[fi]);
                        }
                        sb_puts(&out, ending);
                    } else {
                        sb_puts(&out, line);
                    }
                    sv_free(&formatted);
                } else {
                    char *music_full = xstrndup(body, (size_t)semicolon);
                    char *music = rstrip_dup(music_full);
                    const char *suffix = body + strlen(music);
                    StrVec formatted;
                    size_t fi;
                    memset(&formatted, 0, sizeof formatted);
                    {
                        char *prefix = xstrndup(code, prefix_len);
                        layout_into(&formatted, music, prefix, 120);
                        free(prefix);
                    }
                    free(music_full);
                    if (formatted.n) {
                        const char *joiner = elen ? ending : "\n";
                        for (fi = 0; fi < formatted.n; fi++) {
                            if (fi)
                                sb_puts(&out, joiner);
                            sb_puts(&out, formatted.v[fi]);
                        }
                        sb_puts(&out, suffix);
                        sb_puts(&out, ending);
                    } else {
                        sb_puts(&out, line);
                    }
                    free(music);
                    sv_free(&formatted);
                }
                li++;
            } else {
                sb_puts(&out, line);
                depth += scan_balance(code, clen);
                li++;
            }
        } else {
            sb_puts(&out, line);
            depth += scan_balance(code, clen);
            li++;
        }
        free(code);
    }
    sv_free(&lines);
    return sb_steal(&out);
}

/* ---- macro_budget ---- */

typedef struct {
    long number;
    size_t start, end;
} DefBlock;

/* ^\*(\d+)\s*=\s*\{? at a line start. */
static int budget_def_start(const char *line, long *number)
{
    size_t i = 1;
    if (line[0] != '*' || !isdigit((unsigned char)line[1]))
        return 0;
    while (isdigit((unsigned char)line[i]))
        i++;
    *number = strtol(line + 1, NULL, 10);
    while (isspace((unsigned char)line[i]))
        i++;
    return line[i] == '=';
}

static size_t count_char(const char *text, char c)
{
    size_t n = 0;
    while (*text) {
        unsigned char uc = (unsigned char)*text;
        /* Skip CP932 double-byte pairs: their trail bytes can
         * alias the counted character (see scan_text). */
        if (((uc >= 0x81 && uc <= 0x9F) || (uc >= 0xE0 && uc <= 0xFC)) &&
            text[1]) {
            text += 2;
            continue;
        }
        if (*text == c)
            n++;
        text++;
    }
    return n;
}

static char *join_lines_range(StrVec *lines, size_t first, size_t last)
{
    StrBuf out;
    size_t i;
    sb_init(&out);
    for (i = first; i <= last && i < lines->n; i++) {
        if (i > first)
            sb_putc(&out, '\n');
        sb_puts(&out, lines->v[i]);
    }
    return sb_steal(&out);
}

/* Count or replace \*N(?!\d) matches in code. */
static long macro_call_count(const char *code, long number)
{
    char ref[24];
    size_t reflen, i = 0;
    long count = 0;
    snprintf(ref, sizeof ref, "%ld", number);
    reflen = strlen(ref);
    while (code[i]) {
        if (code[i] == '*' && isdigit((unsigned char)code[i + 1])) {
            size_t j = i + 1;
            while (isdigit((unsigned char)code[j]))
                j++;
            if (j - i - 1 == reflen &&
                memcmp(code + i + 1, ref, reflen) == 0)
                count++;
            i = j;
        } else {
            i++;
        }
    }
    return count;
}

static char *macro_call_replace(const char *code, long number,
                                const char *body)
{
    char ref[24];
    size_t reflen, i = 0;
    StrBuf out;
    snprintf(ref, sizeof ref, "%ld", number);
    reflen = strlen(ref);
    sb_init(&out);
    while (code[i]) {
        if (code[i] == '*' && isdigit((unsigned char)code[i + 1])) {
            size_t j = i + 1;
            while (isdigit((unsigned char)code[j]))
                j++;
            if (j - i - 1 == reflen &&
                memcmp(code + i + 1, ref, reflen) == 0) {
                sb_puts(&out, body);
                i = j;
                continue;
            }
            sb_putn(&out, code + i, j - i);
            i = j;
        } else {
            sb_putc(&out, code[i]);
            i++;
        }
    }
    return sb_steal(&out);
}

/* Python len() on the MML text counts characters; the C text is
 * CP932 bytes, so count characters (a double-byte sequence is one
 * character, matching the code points of the Python str). */
static long text_len_chars(const char *s)
{
    long n = 0;
    while (*s) {
        unsigned char b = (unsigned char)*s;
        s += (((b >= 0x81 && b <= 0x9f) || (b >= 0xe0 && b <= 0xfc)) &&
              s[1]) ? 2 : 1;
        n++;
    }
    return n;
}

char *merge_enforce_budget(const char *text, long budget)
{
    StrVec lines;
    split_char(text, &lines);
    for (;;) {
        DefBlock *blocks = NULL;
        size_t nblocks = 0, capblocks = 0, i = 0;
        long prefix_len;
        DefBlock *best = NULL;
        char *best_body = NULL;
        double best_ratio = 0;
        long best_number = 0;
        while (i < lines.n) {
            long number;
            if (budget_def_start(lines.v[i], &number)) {
                size_t j = i;
                long depth = (long)count_char(lines.v[i], '{') -
                             (long)count_char(lines.v[i], '}');
                while (depth > 0 && j + 1 < lines.n) {
                    j++;
                    depth += (long)count_char(lines.v[j], '{') -
                             (long)count_char(lines.v[j], '}');
                }
                if (nblocks == capblocks) {
                    capblocks = capblocks ? capblocks * 2 : 8;
                    blocks = (DefBlock *)xrealloc(
                        blocks, capblocks * sizeof *blocks);
                }
                blocks[nblocks].number = number;
                blocks[nblocks].start = i;
                blocks[nblocks].end = j;
                nblocks++;
                i = j + 1;
            } else {
                i++;
            }
        }
        if (!nblocks) {
            free(blocks);
            break;
        }
        {
            char *prefix = join_lines_range(&lines, 0,
                                            blocks[nblocks - 1].end);
            prefix_len = text_len_chars(prefix);
            free(prefix);
        }
        if (prefix_len <= budget) {
            free(blocks);
            break;
        }
        for (i = 0; i < nblocks; i++) {
            char *joined = join_lines_range(&lines, blocks[i].start,
                                            blocks[i].end);
            const char *eq = strchr(joined, '=');
            char *body_text = strip_span(eq + 1, strlen(eq + 1));
            char *body;
            long freed = text_len_chars(joined) + 1;
            long uses = 0;
            long growth;
            double ratio;
            size_t li;
            free(joined);
            if (body_text[0] == '{')
                memmove(body_text, body_text + 1, strlen(body_text));
            {
                size_t blen = strlen(body_text);
                if (blen && body_text[blen - 1] == '}')
                    body_text[blen - 1] = '\0';
            }
            /* ' '.join(text.split()) */
            {
                StrBuf collapsed;
                const char *p = body_text;
                sb_init(&collapsed);
                while (*p) {
                    while (isspace((unsigned char)*p))
                        p++;
                    if (!*p)
                        break;
                    if (collapsed.len)
                        sb_putc(&collapsed, ' ');
                    while (*p && !isspace((unsigned char)*p))
                        sb_putc(&collapsed, *p++);
                }
                body = sb_steal(&collapsed);
            }
            free(body_text);
            for (li = 0; li < lines.n; li++) {
                const char *semi;
                char *code_part;
                if (li >= blocks[i].start && li <= blocks[i].end)
                    continue;
                semi = strchr(lines.v[li], ';');
                code_part = semi ? xstrndup(lines.v[li],
                                            (size_t)(semi - lines.v[li]))
                                 : xstrdup(lines.v[li]);
                uses += macro_call_count(code_part, blocks[i].number);
                free(code_part);
            }
            {
                char ref[24];
                long diff;
                snprintf(ref, sizeof ref, "*%ld", blocks[i].number);
                diff = text_len_chars(body) - (long)strlen(ref);
                growth = uses * (diff > 0 ? diff : 0);
            }
            ratio = growth ? (double)freed / (double)growth : INFINITY;
            if (!best || ratio > best_ratio ||
                (ratio == best_ratio && blocks[i].number > best_number)) {
                free(best_body);
                best = &blocks[i];
                best_body = body;
                best_ratio = ratio;
                best_number = blocks[i].number;
            } else {
                free(body);
            }
        }
        {
            /* delete the block, then expand calls in the rest */
            StrVec kept;
            size_t li;
            memset(&kept, 0, sizeof kept);
            for (li = 0; li < lines.n; li++) {
                const char *semi;
                char *code_part, *expanded;
                StrBuf rebuilt;
                if (li >= best->start && li <= best->end)
                    continue;
                semi = strchr(lines.v[li], ';');
                code_part = semi ? xstrndup(lines.v[li],
                                            (size_t)(semi - lines.v[li]))
                                 : xstrdup(lines.v[li]);
                expanded = macro_call_replace(code_part, best->number,
                                              best_body);
                free(code_part);
                sb_init(&rebuilt);
                sb_puts(&rebuilt, expanded);
                free(expanded);
                if (semi)
                    sb_puts(&rebuilt, semi);
                sv_push(&kept, sb_steal(&rebuilt));
            }
            sv_free(&lines);
            lines = kept;
        }
        free(best_body);
        free(blocks);
    }
    {
        StrBuf out;
        size_t i;
        sb_init(&out);
        for (i = 0; i < lines.n; i++) {
            if (i)
                sb_putc(&out, '\n');
            sb_puts(&out, lines.v[i]);
        }
        sv_free(&lines);
        return sb_steal(&out);
    }
}

/* ---- mml_layout.format_mml_loops ---- */

typedef struct {
    char channel;
    int *stack;
    size_t nstack, capstack;
} ChannelStack;

typedef struct {
    StrVec pending;
    char channel;               /* 0 = none */
    long level;
    ChannelStack *stacks;
    size_t nstacks, capstacks;
    StrVec *output;
} LayoutState;

static ChannelStack *layout_stack(LayoutState *state, char channel)
{
    size_t i;
    for (i = 0; i < state->nstacks; i++)
        if (state->stacks[i].channel == channel)
            return &state->stacks[i];
    if (state->nstacks == state->capstacks) {
        state->capstacks = state->capstacks ? state->capstacks * 2 : 8;
        state->stacks = (ChannelStack *)xrealloc(
            state->stacks, state->capstacks * sizeof *state->stacks);
    }
    {
        ChannelStack *stack = &state->stacks[state->nstacks++];
        memset(stack, 0, sizeof *stack);
        stack->channel = channel;
        return stack;
    }
}

static void layout_flush(LayoutState *state)
{
    StrBuf line;
    size_t i;
    if (!state->pending.n)
        return;
    sb_init(&line);
    sb_putc(&line, state->channel);
    sb_putc(&line, ' ');
    for (i = 0; i < (size_t)(state->level * 2); i++)
        sb_putc(&line, ' ');
    for (i = 0; i < state->pending.n; i++) {
        if (i)
            sb_putc(&line, ' ');
        sb_puts(&line, state->pending.v[i]);
    }
    sv_push(state->output, sb_steal(&line));
    sv_free(&state->pending);
    memset(&state->pending, 0, sizeof state->pending);
}

static void layout_push_word(LayoutState *state, char *word)
{
    sv_push(&state->pending, word);
}

char *merge_format_loops(const char *text)
{
    StrVec lines;
    StrVec output;
    LayoutState state;
    long brace_depth = 0;
    size_t li;
    split_lines_py(text, &lines);
    memset(&output, 0, sizeof output);
    memset(&state, 0, sizeof state);
    state.output = &output;
    for (li = 0; li < lines.n; li++) {
        const char *line = lines.v[li];
        const char *semi = strchr(line, ';');
        char *code = semi ? xstrndup(line, (size_t)(semi - line))
                          : xstrdup(line);
        int matched = 0;
        char current = 0;
        const char *body = NULL;
        if (brace_depth == 0) {
            char c = code[0];
            if (((c >= '1' && c <= '9') || (c >= 'a' && c <= 'h') ||
                 (c >= 'A' && c <= 'H')) &&
                isspace((unsigned char)code[1])) {
                size_t i = 1;
                while (isspace((unsigned char)code[i]))
                    i++;
                matched = 1;
                current = c;
                body = code + i;
            }
        }
        if (!matched) {
            layout_flush(&state);
            state.channel = 0;
            sv_push_copy(&output, line);
        } else {
            ChannelStack *stack;
            const char *p = body;
            if (current != state.channel) {
                layout_flush(&state);
                state.channel = current;
            }
            stack = layout_stack(&state, current);
            while (*p) {
                char *word;
                int kind = 0;   /* 0 plain, 1 '[', 2 ']' */
                while (isspace((unsigned char)*p))
                    p++;
                if (!*p)
                    break;
                if (*p == '[') {
                    word = xstrdup("[");
                    kind = 1;
                    p++;
                } else if (*p == ']') {
                    const char *q = p + 1;
                    while (isspace((unsigned char)*q))
                        q++;
                    while (isdigit((unsigned char)*q))
                        q++;
                    word = xstrndup(p, (size_t)(q - p));
                    kind = 2;
                    p = q;
                } else {
                    const char *q = p;
                    while (*q && !isspace((unsigned char)*q) &&
                           *q != '[' && *q != ']')
                        q++;
                    word = xstrndup(p, (size_t)(q - p));
                    p = q;
                }
                if (kind == 1) {
                    long depth;
                    if (stack->nstack)
                        stack->stack[stack->nstack - 1] = 1;
                    layout_flush(&state);
                    depth = (long)stack->nstack;
                    state.level = depth;
                    layout_push_word(&state, word);
                    if (stack->nstack == stack->capstack) {
                        stack->capstack =
                            stack->capstack ? stack->capstack * 2 : 8;
                        stack->stack = (int *)xrealloc(
                            stack->stack,
                            stack->capstack * sizeof *stack->stack);
                    }
                    stack->stack[stack->nstack++] = 0;
                    continue;
                }
                if (kind == 2) {
                    /* strip whitespace from the word */
                    char *clean = word;
                    size_t r, w = 0;
                    int parent = 0;
                    for (r = 0; clean[r]; r++)
                        if (!isspace((unsigned char)clean[r]))
                            clean[w++] = clean[r];
                    clean[w] = '\0';
                    if (stack->nstack)
                        parent = stack->stack[--stack->nstack];
                    if (parent) {
                        layout_flush(&state);
                        state.level = (long)stack->nstack;
                    } else if (!state.pending.n) {
                        state.level = (long)stack->nstack;
                    }
                    layout_push_word(&state, word);
                    layout_flush(&state);
                    continue;
                }
                if (!state.pending.n)
                    state.level = (long)stack->nstack;
                if (state.pending.n) {
                    long total = 1 + 1 + state.level * 2;
                    size_t wi;
                    for (wi = 0; wi < state.pending.n; wi++)
                        total += (long)strlen(state.pending.v[wi]) + 1;
                    total += (long)strlen(word);
                    if (total > 110) {
                        layout_flush(&state);
                        state.level = (long)stack->nstack;
                    }
                }
                layout_push_word(&state, word);
            }
            if (semi) {
                StrBuf comment;
                layout_flush(&state);
                sb_init(&comment);
                sb_putc(&comment, ';');
                sb_puts(&comment, semi + 1);
                sv_push(&output, sb_steal(&comment));
            }
        }
        brace_depth += (long)count_char(code, '{') -
                       (long)count_char(code, '}');
        free(code);
    }
    layout_flush(&state);
    sv_free(&lines);
    {
        size_t i;
        StrBuf out;
        sb_init(&out);
        for (i = 0; i < output.n; i++) {
            sb_puts(&out, output.v[i]);
            sb_putc(&out, '\n');
        }
        sv_free(&output);
        for (i = 0; i < state.nstacks; i++)
            free(state.stacks[i].stack);
        free(state.stacks);
        sv_free(&state.pending);
        return sb_steal(&out);
    }
}

/* ---- _build_merged_mml ---- */

static const char *const TUNING_HEADER_M =
    "#psg_tune { 3421, 3228, 3047, 2876, 2715, 2562, 2419, 2283, "
    "2155, 2034, 1920, 1812 }";

static char *extract_from_alloc(const char *text)
{
    StrVec lines;
    size_t i, start = SIZE_MAX;
    char *result;
    if (!text)
        return xstrdup("");
    split_lines_py(text, &lines);
    for (i = 0; i < lines.n; i++)
        if (strncmp(lines.v[i], "#alloc", 6) == 0) {
            start = i;
            break;
        }
    if (start == SIZE_MAX) {
        sv_free(&lines);
        return xstrdup(text);
    }
    {
        StrBuf out;
        sb_init(&out);
        for (i = start; i < lines.n; i++) {
            sb_puts(&out, lines.v[i]);
            sb_putc(&out, '\n');
        }
        result = sb_steal(&out);
    }
    sv_free(&lines);
    return result;
}

char *merge_build(const char *stem, const char *title, long opll_mode,
                  const char *psg_target, const char *scc_target,
                  const char *opll_target, int has_psg, int has_scc,
                  int has_opll, long tempo)
{
    static const char *const separators[3] = {
        "\n;-----------------------  psg part "
        "-------------------------------",
        "\n;-----------------------  scc part "
        "-------------------------------",
        "\n;-----------------------  OPLL part "
        "-------------------------------"
    };
    const char *targets[3];
    int present[3];
    StrBuf out;
    char *annotated, *result;
    int i;
    targets[0] = psg_target;
    targets[1] = scc_target;
    targets[2] = opll_target;
    present[0] = has_psg;
    present[1] = has_scc;
    present[2] = has_opll;
    sb_init(&out);
    sb_printf(&out, ";[name=%s lpf=1]\n", stem);
    sb_printf(&out, "#opll_mode %ld\n", opll_mode);
    if (has_psg || has_scc) {
        sb_puts(&out, TUNING_HEADER_M);
        sb_putc(&out, '\n');
    }
    if (tempo >= 0)
        sb_printf(&out, "#tempo %ld\n", tempo);
    else
        sb_puts(&out, "#tempo 225\n");
    sb_printf(&out, "#title { \"%s\"}\n\n", title);
    for (i = 0; i < 3; i++) {
        if (!present[i])
            continue;
        sb_puts(&out, separators[i]);
        sb_putc(&out, '\n');
        {
            char *extracted = extract_from_alloc(targets[i]);
            sb_puts(&out, extracted);
            free(extracted);
        }
    }
    if (!out.len || out.buf[out.len - 1] != '\n')
        sb_putc(&out, '\n');
    {
        char *merged = sb_steal(&out);
        annotated = annotate_sync_points(merged, 1000, 1);
        free(merged);
    }
    if (!annotated)
        return NULL;
    result = merge_compress_macros(annotated);
    free(annotated);
    return result;
}

/* ---- gd3 ---- */

static uint32_t read_u32le(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/* One code point -> cp932 bytes via iconv; '?' when unencodable.
 * Returns the byte count written to out (<= 4). */
static size_t cp932_encode(uint32_t cp, char *out)
{
    char utf8[4];
    size_t ulen = 0;
    iconv_t cd;
    char *in, *op;
    size_t inleft, outleft, rc;
    if (cp < 0x80) {
        out[0] = (char)cp;
        return 1;
    }
    if (cp < 0x800) {
        utf8[0] = (char)(0xC0 | (cp >> 6));
        utf8[1] = (char)(0x80 | (cp & 0x3F));
        ulen = 2;
    } else if (cp < 0x10000) {
        utf8[0] = (char)(0xE0 | (cp >> 12));
        utf8[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        utf8[2] = (char)(0x80 | (cp & 0x3F));
        ulen = 3;
    } else {
        utf8[0] = (char)(0xF0 | (cp >> 18));
        utf8[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
        utf8[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
        utf8[3] = (char)(0x80 | (cp & 0x3F));
        ulen = 4;
    }
    cd = iconv_open("CP932", "UTF-8");
    if (cd == (iconv_t)-1) {
        out[0] = '?';
        return 1;
    }
    in = utf8;
    op = out;
    inleft = ulen;
    outleft = 4;
    rc = iconv(cd, &in, &inleft, &op, &outleft);
    iconv_close(cd);
    if (rc == (size_t)-1 || inleft) {
        out[0] = '?';
        return 1;
    }
    return (size_t)(op - out);
}

typedef struct {
    uint32_t *v;
    size_t n, cap;
} CpVec;

static void cp_push(CpVec *vec, uint32_t cp)
{
    if (vec->n == vec->cap) {
        vec->cap = vec->cap ? vec->cap * 2 : 64;
        vec->v = (uint32_t *)xrealloc(vec->v, vec->cap * sizeof *vec->v);
    }
    vec->v[vec->n++] = cp;
}

static int cp_is_space(uint32_t cp)
{
    return cp == ' ' || cp == '\t' || cp == '\n' || cp == '\r' ||
           cp == '\v' || cp == '\f' || cp == 0xA0 || cp == 0x3000 ||
           cp == 0x1680 || (cp >= 0x2000 && cp <= 0x200A) ||
           cp == 0x2028 || cp == 0x2029 || cp == 0x202F ||
           cp == 0x205F || cp == 0xFEFF || (cp >= 0x1C && cp <= 0x1F) ||
           cp == 0x85;
}

/* str.strip() approximation over a code point span. */
static void cp_strip(const uint32_t *v, size_t n, size_t *first,
                     size_t *last)
{
    size_t a = 0, b = n;
    while (a < b && cp_is_space(v[a]))
        a++;
    while (b > a && cp_is_space(v[b - 1]))
        b--;
    *first = a;
    *last = b;
}

static void cp_append_span(CpVec *out, const uint32_t *v, size_t n)
{
    size_t i;
    for (i = 0; i < n; i++)
        cp_push(out, v[i]);
}

/* choose(index): ja prefers the odd (Japanese) field. */
static void gd3_choose(CpVec *fields_at, size_t *offsets, size_t nfields,
                       size_t index, int ja, CpVec *out)
{
    size_t first = ja ? index + 1 : index;
    size_t second = ja ? index : index + 1;
    size_t a, b;
    (void)nfields;
    cp_strip(fields_at->v + offsets[first],
             offsets[first + 1] - offsets[first], &a, &b);
    if (a == b) {
        size_t a2, b2;
        cp_strip(fields_at->v + offsets[second],
                 offsets[second + 1] - offsets[second], &a2, &b2);
        a = a2 + offsets[second];
        b = b2 + offsets[second];
        cp_append_span(out, fields_at->v + a, b - a);
        return;
    }
    cp_append_span(out, fields_at->v + offsets[first] + a, b - a);
}

static void gd3_ascii_width(CpVec *out, const uint32_t *v, size_t n)
{
    size_t i, a, b;
    CpVec mapped;
    memset(&mapped, 0, sizeof mapped);
    for (i = 0; i < n; i++) {
        uint32_t cp = v[i];
        if (cp >= 0xFF01 && cp <= 0xFF5E)
            cp -= 0xFEE0;
        else if (cp == 0x3000)
            cp = ' ';
        cp_push(&mapped, cp);
    }
    cp_strip(mapped.v, mapped.n, &a, &b);
    cp_append_span(out, mapped.v + a, b - a);
    free(mapped.v);
}

char *gd3_title(const uint8_t *data, size_t size,
                const VgmHeader *header, const char *fallback)
{
    size_t start;
    uint32_t version, byte_size;
    CpVec text;
    CpVec all;                  /* all fields concatenated */
    size_t *offsets = NULL;     /* field boundaries into all */
    size_t nfields = 0, capfields = 0;
    size_t i;
    int ja = 1;
    CpVec track, game, author, system, date, prefix, title;
    char *result = NULL;
    (void)header;
    if (size < 0x18)
        return xstrdup(fallback);
    start = 0x14 + (size_t)read_u32le(data + 0x14);
    if (start + 12 > size)
        return xstrdup(fallback);
    if (memcmp(data + start, "Gd3 ", 4) != 0)
        return xstrdup(fallback);
    version = read_u32le(data + start + 4);
    byte_size = read_u32le(data + start + 8);
    if (version != 0x100 || (byte_size & 1) ||
        start + 12 + byte_size > size)
        return xstrdup(fallback);
    memset(&text, 0, sizeof text);
    {
        size_t pos;
        for (pos = start + 12; pos + 1 < start + 12 + byte_size;
             pos += 2) {
            uint32_t unit = (uint32_t)data[pos] |
                            ((uint32_t)data[pos + 1] << 8);
            if (unit >= 0xD800 && unit <= 0xDBFF &&
                pos + 3 < start + 12 + byte_size) {
                uint32_t low = (uint32_t)data[pos + 2] |
                               ((uint32_t)data[pos + 3] << 8);
                if (low >= 0xDC00 && low <= 0xDFFF) {
                    cp_push(&text, 0x10000 + ((unit - 0xD800) << 10) +
                                       (low - 0xDC00));
                    pos += 2;
                    continue;
                }
            }
            cp_push(&text, unit);
        }
    }
    memset(&all, 0, sizeof all);
    {
        size_t field_start = 0;
        for (i = 0; i <= text.n; i++) {
            if (i == text.n || text.v[i] == 0) {
                if (nfields == capfields) {
                    capfields = capfields ? capfields * 2 : 16;
                    offsets = (size_t *)xrealloc(
                        offsets, (capfields + 1) * sizeof *offsets);
                }
                offsets[nfields] = all.n;
                cp_append_span(&all, text.v + field_start,
                               i - field_start);
                nfields++;
                field_start = i + 1;
            }
        }
        offsets[nfields] = all.n;
    }
    free(text.v);
    if (nfields < 12) {
        free(all.v);
        free(offsets);
        return xstrdup(fallback);
    }
    /* Python title_from_gd3 is called with --gd3-language, whose
     * production default is 'ja'; there is no language detection.
     * ja stays 1 so gd3_choose prefers fields[index + 1]. */
    memset(&track, 0, sizeof track);
    memset(&game, 0, sizeof game);
    memset(&author, 0, sizeof author);
    memset(&system, 0, sizeof system);
    memset(&date, 0, sizeof date);
    memset(&prefix, 0, sizeof prefix);
    memset(&title, 0, sizeof title);
    gd3_choose(&all, offsets, nfields, 0, ja, &track);
    gd3_choose(&all, offsets, nfields, 2, ja, &game);
    gd3_choose(&all, offsets, nfields, 6, ja, &author);
    gd3_ascii_width(&system, all.v + offsets[4],
                    offsets[5] - offsets[4]);
    gd3_ascii_width(&date, all.v + offsets[8], offsets[9] - offsets[8]);
    if (system.n) {
        cp_push(&prefix, '[');
        cp_append_span(&prefix, system.v, system.n);
        cp_push(&prefix, ']');
    }
    if (game.n) {
        if (prefix.n)
            cp_push(&prefix, ' ');
        cp_append_span(&prefix, game.v, game.n);
        if (date.n) {
            cp_push(&prefix, '(');
            cp_append_span(&prefix, date.v, date.n);
            cp_push(&prefix, ')');
        }
    }
    {
        const CpVec *parts[3];
        int pi;
        parts[0] = &prefix;
        parts[1] = &track;
        parts[2] = &author;
        for (pi = 0; pi < 3; pi++) {
            if (!parts[pi]->n)
                continue;
            if (title.n)
                cp_push(&title, ' ');
            cp_append_span(&title, parts[pi]->v, parts[pi]->n);
        }
    }
    if (!title.n) {
        for (i = 0; fallback[i]; i++)
            cp_push(&title, (uint8_t)fallback[i]);
    }
    /* ' '.join(title.split()): collapse whitespace runs */
    {
        CpVec collapsed;
        int pending_space = 0;
        memset(&collapsed, 0, sizeof collapsed);
        for (i = 0; i < title.n; i++) {
            uint32_t cp = title.v[i];
            if (cp_is_space(cp)) {
                pending_space = collapsed.n > 0;
                continue;
            }
            if (pending_space) {
                cp_push(&collapsed, ' ');
                pending_space = 0;
            }
            cp_push(&collapsed, cp);
        }
        free(title.v);
        title = collapsed;
    }
    /* translate + control removal + cp932 truncation at 240 */
    {
        StrBuf bytes;
        size_t total = 0;
        sb_init(&bytes);
        for (i = 0; i < title.n; i++) {
            uint32_t cp = title.v[i];
            char encoded[4];
            size_t elen;
            if (cp == '"')
                cp = '\'';
            else if (cp == ';')
                cp = 0xFF1B;
            else if (cp == '{')
                cp = 0xFF08;
            else if (cp == '}')
                cp = 0xFF09;
            if (cp < 32 || cp == 127)
                continue;
            elen = cp932_encode(cp, encoded);
            if (total + elen > 240)
                break;
            sb_putn(&bytes, encoded, elen);
            total += elen;
        }
        result = sb_steal(&bytes);
    }
    free(all.v);
    free(offsets);
    free(track.v);
    free(game.v);
    free(author.v);
    free(system.v);
    free(date.v);
    free(prefix.v);
    free(title.v);
    return result;
}
