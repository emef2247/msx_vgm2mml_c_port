#include "mmltext.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- character helpers ---- */

static int is_space_c(char c)
{
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' ||
           c == '\f' || c == '\v';
}

static int is_digit_c(char c) { return c >= '0' && c <= '9'; }

static int is_note_letter(char c)
{
    char l = (char)tolower((unsigned char)c);
    return (l >= 'a' && l <= 'g') || l == 'r';
}

/* ---- PNode ---- */

void pnode_push(PNode *parent, PNode child)
{
    if (parent->nchildren == parent->capchildren) {
        parent->capchildren = parent->capchildren ? parent->capchildren * 2 : 8;
        parent->children = (PNode *)xrealloc(
            parent->children, parent->capchildren * sizeof *parent->children);
    }
    parent->children[parent->nchildren++] = child;
}

static void pnode_free_contents(PNode *node)
{
    size_t i;
    free(node->text);
    node->text = NULL;
    for (i = 0; i < node->nchildren; i++)
        pnode_free_contents(&node->children[i]);
    free(node->children);
    node->children = NULL;
    node->nchildren = node->capchildren = 0;
}

void pnode_free(PNode *node)
{
    if (!node)
        return;
    pnode_free_contents(node);
    free(node);
}

void pnode_free_forest(PNode *nodes, size_t n)
{
    size_t i;
    if (!nodes)
        return;
    for (i = 0; i < n; i++)
        pnode_free_contents(&nodes[i]);
    free(nodes);
}

/* ---- tokenizer ---- */

/* Try one token at body[pos]; returns its length, or -1 when
 * nothing matches. *kind: 0 token, 1 '[', 2 ']' (with *count
 * set), 3 whitespace (consumed, no token). */
static long scan_token(const char *body, size_t pos, int rhythm,
                       int variant, int *kind, long *count)
{
    const char *s = body + pos;
    size_t i;
    *kind = 0;
    *count = 0;
    if (is_space_c(s[0])) {
        i = 1;
        while (is_space_c(s[i]))
            i++;
        *kind = 3;
        return (long)i;
    }
    if (s[0] == '[') {
        *kind = 1;
        return 1;
    }
    if (s[0] == ']') {
        i = 1;
        while (is_digit_c(s[i]))
            i++;
        *kind = 2;
        *count = i > 1 ? strtol(s + 1, NULL, 10) : 2;
        return (long)i;
    }
    if (s[0] == '*') {
        i = 1;
        if (!is_digit_c(s[i]))
            return -1;
        while (is_digit_c(s[i]))
            i++;
        return (long)i;
    }
    if (rhythm) {
        /* v[bsmch]?[-+]?\d+ */
        if (tolower((unsigned char)s[0]) == 'v') {
            i = 1;
            if (s[i] && strchr("bsmchBSMCH", s[i]))
                i++;
            if (s[i] == '+' || s[i] == '-')
                i++;
            if (is_digit_c(s[i])) {
                while (is_digit_c(s[i]))
                    i++;
                return (long)i;
            }
            return -1;
        }
        /* l(?:%\d+|\d+)\.* */
        if (tolower((unsigned char)s[0]) == 'l') {
            i = 1;
            if (s[i] == '%') {
                i++;
                if (!is_digit_c(s[i]))
                    return -1;
                while (is_digit_c(s[i]))
                    i++;
            } else if (is_digit_c(s[i])) {
                while (is_digit_c(s[i]))
                    i++;
            } else {
                return -1;
            }
            while (s[i] == '.')
                i++;
            return (long)i;
        }
        /* (?:[bsmch]+|r)(?:%\d+|\d+|:)?\.* */
        if (strchr("bsmchBSMCH", s[0]) || tolower((unsigned char)s[0]) == 'r') {
            i = 0;
            if (tolower((unsigned char)s[0]) == 'r' &&
                !strchr("bsmchBSMCH", s[0])) {
                i = 1;
            } else {
                while (s[i] && strchr("bsmchBSMCH", s[i]))
                    i++;
            }
            if (s[i] == '%') {
                i++;
                if (!is_digit_c(s[i]))
                    return -1;
                while (is_digit_c(s[i]))
                    i++;
            } else if (is_digit_c(s[i])) {
                while (is_digit_c(s[i]))
                    i++;
            } else if (s[i] == ':') {
                i++;
            }
            while (s[i] == '.')
                i++;
            return (long)i;
        }
        return -1;
    }
    /* melodic grammar */
    if (variant == 0 && s[0] == '^') {
        i = 1;
        if (s[i] == '%') {
            i++;
            if (!is_digit_c(s[i]))
                return -1;
            while (is_digit_c(s[i]))
                i++;
        } else {
            while (is_digit_c(s[i]))
                i++;
        }
        while (s[i] == '.')
            i++;
        return (long)i;
    }
    if (s[0] == '@') {
        size_t j = 1;
        if (s[j] && (isalpha((unsigned char)s[j]) || s[j] == '#' || s[j] == '\\'))
            j++;
        if (s[j] == '+' || s[j] == '-')
            j++;
        if (is_digit_c(s[j])) {
            while (is_digit_c(s[j]))
                j++;
            return (long)j;
        }
        if (tolower((unsigned char)s[1]) == 'f')
            return 2;
        return -1;
    }
    if (tolower((unsigned char)s[0]) == 'l') {
        i = 1;
        if (s[i] == '%') {
            i++;
            if (!is_digit_c(s[i]))
                return -1;
            while (is_digit_c(s[i]))
                i++;
        } else if (is_digit_c(s[i])) {
            while (is_digit_c(s[i]))
                i++;
        } else {
            return -1;
        }
        while (s[i] == '.')
            i++;
        return (long)i;
    }
    if (tolower((unsigned char)s[0]) == 'h') {
        char c = (char)tolower((unsigned char)s[1]);
        if (c == 'o' || c == 'f' || c == 'i')
            return 2;
        return -1;
    }
    if ((tolower((unsigned char)s[0]) == 's' || tolower((unsigned char)s[0]) == 'k') &&
        (tolower((unsigned char)s[1]) == 'o' || tolower((unsigned char)s[1]) == 'f'))
        return 2;
    if (is_note_letter(s[0])) {
        i = 1;
        if (s[i] == '+' || s[i] == '-' || s[i] == '#')
            i++;
        if (s[i] == '%') {
            i++;
            if (!is_digit_c(s[i]))
                return -1;
            while (is_digit_c(s[i]))
                i++;
        } else {
            while (is_digit_c(s[i]))
                i++;
        }
        while (s[i] == '.')
            i++;
        return (long)i;
    }
    if (strchr("ovqktpmnsy/\\", (char)tolower((unsigned char)s[0])) ||
        s[0] == '/' || s[0] == '\\') {
        i = 1;
        if (s[i] == '+' || s[i] == '-')
            i++;
        if (!is_digit_c(s[i]))
            return -1;
        while (is_digit_c(s[i]))
            i++;
        while (s[i] == ',') {
            size_t j = i + 1;
            if (s[j] == '+' || s[j] == '-')
                j++;
            if (!is_digit_c(s[j]))
                break;
            while (is_digit_c(s[j]))
                j++;
            i = j;
        }
        return (long)i;
    }
    if (s[0] == '<' || s[0] == '>' || s[0] == '&')
        return 1;
    if (s[0] == '(' || s[0] == ')') {
        i = 1;
        while (is_digit_c(s[i]))
            i++;
        return (long)i;
    }
    return -1;
}

PNode *mparse(const char *body, int rhythm, int variant)
{
    /* stack of frames; frame 0 is the root list holder */
    PNode *frames = NULL;
    size_t nframes = 0, capframes = 0;
    size_t pos = 0, len = strlen(body);
    PNode *root;
    frames = (PNode *)xmalloc(8 * sizeof *frames);
    capframes = 8;
    memset(&frames[0], 0, sizeof *frames);
    frames[0].is_loop = 1;
    nframes = 1;
    while (pos < len) {
        int kind;
        long count;
        long scanned = scan_token(body, pos, rhythm, variant, &kind, &count);
        if (scanned < 0)
            goto fail;
        if (kind == 3) {
            pos += (size_t)scanned;
            continue;
        }
        if (kind == 1) {
            PNode frame;
            memset(&frame, 0, sizeof frame);
            frame.is_loop = 1;
            if (nframes == capframes) {
                capframes *= 2;
                frames = (PNode *)xrealloc(frames, capframes * sizeof *frames);
            }
            frames[nframes++] = frame;
        } else if (kind == 2) {
            PNode done, node;
            if (nframes < 2 || count == 0)
                goto fail;
            done = frames[--nframes];
            memset(&node, 0, sizeof node);
            node.is_loop = 1;
            node.children = done.children;
            node.nchildren = done.nchildren;
            node.capchildren = done.capchildren;
            node.count = count;
            pnode_push(&frames[nframes - 1], node);
        } else {
            PNode node;
            memset(&node, 0, sizeof node);
            node.is_loop = 0;
            node.text = xstrndup(body + pos, (size_t)scanned);
            pnode_push(&frames[nframes - 1], node);
        }
        pos += (size_t)scanned;
    }
    if (nframes != 1)
        goto fail;
    root = (PNode *)xmalloc(sizeof *root);
    *root = frames[0];
    free(frames);
    return root;
fail:
    {
        size_t i;
        for (i = 0; i < nframes; i++) {
            size_t j;
            for (j = 0; j < frames[i].nchildren; j++) {
                PNode tmp = frames[i].children[j];
                tmp.text = NULL;    /* freed recursively below */
                (void)tmp;
            }
        }
        /* leak on the error path is acceptable; trees are small */
        free(frames);
        return NULL;
    }
}

static void pnode_text_into(const PNode *node, StrBuf *out)
{
    size_t i;
    if (!node->is_loop) {
        sb_puts(out, node->text);
        return;
    }
    sb_putc(out, '[');
    for (i = 0; i < node->nchildren; i++) {
        if (i)
            sb_putc(out, ' ');
        pnode_text_into(&node->children[i], out);
    }
    sb_printf(out, "]%ld", node->count);
}

char *pnode_text(const PNode *node)
{
    StrBuf out;
    sb_init(&out);
    pnode_text_into(node, &out);
    return sb_steal(&out);
}

long mduration(const char *length, const char *dots, long dflt)
{
    long value, addition;
    if (!length || !length[0]) {
        value = dflt;
    } else if (length[0] == '%') {
        value = strtol(length + 1, NULL, 10);
    } else {
        long denominator = strtol(length, NULL, 10);
        if (denominator <= 0)
            return -1;
        value = 192 / denominator;
    }
    addition = value;
    if (dots) {
        const char *d;
        for (d = dots; *d; d++) {
            addition /= 2;
            value += addition;
        }
    }
    return value;
}

/* Split a note token into (length, dots) spans like _NOTE's groups.
 * Returns 1 when the token is a note (melodic or rhythm grammar). */
static int note_parts(const char *token, int rhythm, const char **length,
                      size_t *length_len, const char **dots,
                      size_t *dots_len)
{
    size_t i = 0;
    if (rhythm) {
        if (strchr("bsmchBSMCH", token[0])) {
            while (token[i] && strchr("bsmchBSMCH", token[i]))
                i++;
        } else if (tolower((unsigned char)token[0]) == 'r') {
            i = 1;
        } else {
            return 0;
        }
    } else {
        if (!is_note_letter(token[0]))
            return 0;
        i = 1;
        if (token[i] == '+' || token[i] == '-' || token[i] == '#')
            i++;
    }
    *length = token + i;
    if (token[i] == '%') {
        i++;
        if (!is_digit_c(token[i]))
            return 0;
        while (is_digit_c(token[i]))
            i++;
    } else if (token[i] == ':') {
        i++;
    } else {
        while (is_digit_c(token[i]))
            i++;
    }
    *length_len = (size_t)((token + i) - *length);
    *dots = token + i;
    while (token[i] == '.')
        i++;
    *dots_len = (size_t)((token + i) - *dots);
    if (token[i] != '\0')
        return 0;
    return 1;
}

/* ---- timing ---- */

typedef struct {
    long step;
    long dflt;
    long tokens;
    int rhythm;
    int variant;
    char *last_note;    /* owned or NULL */
} TimeState;

typedef struct {
    const char *name;
    const char *body;
} MacroDef;

static void tnode_push(TNode **arr, size_t *n, size_t *cap, TNode node)
{
    if (*n == *cap) {
        *cap = *cap ? *cap * 2 : 8;
        *arr = (TNode *)xrealloc(*arr, *cap * sizeof **arr);
    }
    (*arr)[(*n)++] = node;
}

static int time_nodes(const PNode *nodes, size_t nnodes, TimeState *state,
                      const MacroDef *macros, size_t nmacros,
                      StrVec *expanding, TNode **out, size_t *out_n);

static int time_one(const PNode *node, TimeState *state,
                    const MacroDef *macros, size_t nmacros,
                    StrVec *expanding, TNode *result)
{
    long start = state->step;
    size_t i;
    if (node->is_loop) {
        TNode *children = NULL;
        size_t nchildren = 0, capchildren = 0;
        long rep;
        for (rep = 0; rep < node->count; rep++) {
            TNode *part = NULL;
            size_t npart = 0, k;
            if (time_nodes(node->children, node->nchildren, state, macros,
                           nmacros, expanding, &part, &npart) != 0)
                return -1;
            for (k = 0; k < npart; k++)
                tnode_push(&children, &nchildren, &capchildren, part[k]);
            free(part);
        }
        result->text = pnode_text(node);
        result->start = start;
        result->end = state->step;
        result->children = children;
        result->nchildren = nchildren;
        return 0;
    }
    if (node->text[0] == '*') {
        const char *name = node->text + 1;
        const char *body = NULL;
        PNode *parsed;
        TNode *children = NULL;
        size_t nchildren = 0;
        for (i = 0; i < expanding->n; i++)
            if (strcmp(expanding->v[i], name) == 0)
                return -1;
        for (i = 0; i < nmacros; i++)
            if (strcmp(macros[i].name, name) == 0)
                body = macros[i].body;
        if (!body)
            return -1;
        parsed = mparse(body, state->rhythm, state->variant);
        if (!parsed)
            return -1;
        sv_push_copy(expanding, name);
        if (time_nodes(parsed->children, parsed->nchildren, state, macros,
                       nmacros, expanding, &children, &nchildren) != 0)
            return -1;
        expanding->n--;
        free(expanding->v[expanding->n]);
        result->text = xstrdup(node->text);
        result->start = start;
        result->end = state->step;
        result->children = children;
        result->nchildren = nchildren;
        pnode_free(parsed);
        return 0;
    }
    state->tokens++;
    if (state->tokens > 3000000)
        return -1;
    if (tolower((unsigned char)node->text[0]) == 'l' && node->text[1]) {
        /* l(%\d+|\d+)(\.*): parse the l body directly */
        char lbuf[32], dbuf[32];
        long value;
        {
            const char *s = node->text + 1;
            size_t j = 0, dj;
            if (s[j] == '%')
                j++;
            if (!is_digit_c(s[j]))
                return -1;
            while (is_digit_c(s[j]))
                j++;
            if (j >= sizeof lbuf)
                return -1;
            memcpy(lbuf, s, j);
            lbuf[j] = '\0';
            dj = 0;
            while (s[j] == '.') {
                if (dj + 1 >= sizeof dbuf)
                    return -1;
                dbuf[dj++] = '.';
                j++;
            }
            dbuf[dj] = '\0';
            if (s[j] != '\0')
                return -1;
            value = mduration(lbuf, dbuf, state->dflt);
            if (value < 0)
                return -1;
            state->dflt = value;
        }
        result->text = xstrdup(node->text);
        result->start = start;
        result->end = state->step;
        result->children = NULL;
        result->nchildren = 0;
        return 0;
    }
    if (state->variant == 0 && node->text[0] == '^') {
        const char *s = node->text + 1;
        size_t j = 0, dj = 0;
        char lbuf[32], dbuf[32];
        long value;
        TNode *children;
        if (!state->last_note)
            return -1;
        if (s[j] == '%')
            j++;
        while (is_digit_c(s[j]))
            j++;
        if (j >= sizeof lbuf)
            return -1;
        memcpy(lbuf, s, j);
        lbuf[j] = '\0';
        while (s[j] == '.') {
            if (dj + 1 >= sizeof dbuf)
                return -1;
            dbuf[dj++] = '.';
            j++;
        }
        dbuf[dj] = '\0';
        if (s[j] != '\0')
            return -1;
        value = mduration(lbuf[0] ? lbuf : NULL, dbuf, state->dflt);
        if (value < 0)
            return -1;
        state->step += value;
        children = (TNode *)xmalloc(2 * sizeof *children);
        children[0].text = xstrdup("&");
        children[0].start = start;
        children[0].end = start;
        children[0].children = NULL;
        children[0].nchildren = 0;
        {
            StrBuf sb;
            sb_init(&sb);
            sb_puts(&sb, state->last_note);
            sb_puts(&sb, s);
            children[1].text = sb_steal(&sb);
        }
        children[1].start = start;
        children[1].end = state->step;
        children[1].children = NULL;
        children[1].nchildren = 0;
        result->text = xstrdup(node->text);
        result->start = start;
        result->end = state->step;
        result->children = children;
        result->nchildren = 2;
        return 0;
    }
    {
        const char *length, *dots;
        size_t length_len, dots_len;
        if (note_parts(node->text, state->rhythm, &length, &length_len,
                       &dots, &dots_len)) {
            char lbuf[32], dbuf[32];
            long value;
            if (length_len >= sizeof lbuf || dots_len >= sizeof dbuf)
                return -1;
            memcpy(lbuf, length, length_len);
            lbuf[length_len] = '\0';
            memcpy(dbuf, dots, dots_len);
            dbuf[dots_len] = '\0';
            value = mduration(lbuf[0] == ':' ? "" : lbuf, dbuf, state->dflt);
            if (value < 0)
                return -1;
            state->step += value;
            if (!state->rhythm && state->variant == 0) {
                /* last_note = leading [a-gr][+#-]? of the token */
                char lead[4];
                size_t li = 1;
                lead[0] = node->text[0];
                if (node->text[1] == '+' || node->text[1] == '-' ||
                    node->text[1] == '#') {
                    lead[1] = node->text[1];
                    li = 2;
                }
                lead[li] = '\0';
                free(state->last_note);
                state->last_note = xstrdup(lead);
            }
        }
        result->text = xstrdup(node->text);
        result->start = start;
        result->end = state->step;
        result->children = NULL;
        result->nchildren = 0;
        return 0;
    }
}

static int time_nodes(const PNode *nodes, size_t nnodes, TimeState *state,
                      const MacroDef *macros, size_t nmacros,
                      StrVec *expanding, TNode **out, size_t *out_n)
{
    TNode *result = NULL;
    size_t n = 0, cap = 0, i;
    for (i = 0; i < nnodes; i++) {
        TNode timed;
        memset(&timed, 0, sizeof timed);
        if (time_one(&nodes[i], state, macros, nmacros, expanding, &timed) != 0) {
            free(result);
            return -1;
        }
        tnode_push(&result, &n, &cap, timed);
    }
    *out = result;
    *out_n = n;
    return 0;
}

void tnode_free(TNode *node)
{
    size_t i;
    if (!node)
        return;
    free(node->text);
    for (i = 0; i < node->nchildren; i++)
        tnode_free(&node->children[i]);
    free(node->children);
}

static void leaves_collect(TNode *nodes, size_t n, TNode ***out,
                           size_t *count, size_t *cap)
{
    size_t i;
    for (i = 0; i < n; i++) {
        if (nodes[i].nchildren) {
            leaves_collect(nodes[i].children, nodes[i].nchildren, out,
                           count, cap);
        } else {
            if (*count == *cap) {
                *cap = *cap ? *cap * 2 : 16;
                *out = (TNode **)xrealloc(*out, *cap * sizeof **out);
            }
            (*out)[(*count)++] = &nodes[i];
        }
    }
}

size_t tnode_leaves(TNode *nodes, size_t n, TNode ***out)
{
    size_t count = 0, cap = 0;
    *out = NULL;
    leaves_collect(nodes, n, out, &count, &cap);
    return count;
}

/* ---- analyze_mml ---- */

static int track_match(const char *code, char *channel, const char **body)
{
    char c = code[0];
    size_t i;
    if (!((c >= '1' && c <= '9') || (c >= 'a' && c <= 'h') ||
          (c >= 'A' && c <= 'H')))
        return 0;
    if (!is_space_c(code[1]))
        return 0;
    i = 1;
    while (is_space_c(code[i]))
        i++;
    *channel = (char)tolower((unsigned char)c);
    *body = code + i;
    return 1;
}

static int is_dropped_annotation(const char *line)
{
    const char *p = line;
    while (*p == ' ' || *p == '\t')
        p++;
    if (*p != ';')
        return 0;
    p++;
    while (*p == ' ' || *p == '\t')
        p++;
    if (strncmp(p, "tick count:", 11) == 0)
        return 1;
    if (strncmp(p, "sync marks", 10) == 0 || strncmp(p, "sync points:", 12) == 0)
        return 1;
    if (p[0] == 'c' && p[1] == 'h' &&
        ((p[2] >= '1' && p[2] <= '9') || (p[2] >= 'a' && p[2] <= 'h') ||
         (p[2] >= 'A' && p[2] <= 'H'))) {
        const char *q = p + 3;
        while (*q == ' ' || *q == '\t')
            q++;
        if (strncmp(q, "start", 5) == 0 || strncmp(q, "end:", 4) == 0)
            return 1;
        if (strncmp(q, "--- step", 8) == 0)
            return 1;
    }
    return 0;
}

static int opll_mode_1(const char *text)
{
    /* ^#opll_mode\s+1\b */
    const char *p = text;
    while (*p) {
        const char *line_end = strchr(p, '\n');
        size_t len = line_end ? (size_t)(line_end - p) : strlen(p);
        if (len >= 10 && strncmp(p, "#opll_mode", 10) == 0) {
            size_t i = 10;
            if (i < len && is_space_c(p[i])) {
                while (i < len && is_space_c(p[i]))
                    i++;
                if (i < len && p[i] == '1' &&
                    (i + 1 >= len || !(isalnum((unsigned char)p[i + 1]) || p[i + 1] == '_')))
                    return 1;
            }
        }
        if (!line_end)
            break;
        p = line_end + 1;
    }
    return 0;
}

int analyze_mml(const char *text, int variant, AnalyzedMml *out)
{
    /* split lines */
    StrVec lines = { NULL, 0, 0 };
    const char *p = text;
    /* bodies per channel, first-appearance order */
    char order[32];
    size_t norder = 0;
    StrVec bodies[32];
    MacroDef *macros = NULL;
    size_t nmacros = 0, capmacros = 0;
    long brace_depth = 0;
    size_t li;
    int mode1 = opll_mode_1(text);
    memset(out, 0, sizeof *out);
    memset(bodies, 0, sizeof bodies);
    while (*p) {
        const char *nl = strchr(p, '\n');
        size_t len = nl ? (size_t)(nl - p) : strlen(p);
        char *line = xstrndup(p, len);
        if (len && line[len - 1] == '\r')
            line[len - 1] = '\0';
        sv_push(&lines, line);
        p = nl ? nl + 1 : p + len;
    }
    /* macro definitions over the whole text */
    {
        const char *t = text;
        while (*t) {
            int at_line_start = (t == text || t[-1] == '\n');
            if (at_line_start && *t == '*') {
                const char *q = t + 1;
                char name[16];
                size_t ni = 0;
                while (is_digit_c(*q)) {
                    if (ni + 1 < sizeof name)
                        name[ni++] = *q;
                    q++;
                }
                name[ni] = '\0';
                if (ni) {
                    while (is_space_c(*q))
                        q++;
                    if (*q == '=') {
                        q++;
                        while (is_space_c(*q))
                            q++;
                        if (*q == '{') {
                            const char *close = strchr(q + 1, '}');
                            if (close) {
                                size_t bi;
                                int replaced = 0;
                                for (bi = 0; bi < nmacros; bi++)
                                    if (strcmp(macros[bi].name, name) == 0) {
                                        macros[bi].body = xstrndup(q + 1, (size_t)(close - q - 1));
                                        replaced = 1;
                                    }
                                if (!replaced) {
                                    if (nmacros == capmacros) {
                                        capmacros = capmacros ? capmacros * 2 : 8;
                                        macros = (MacroDef *)xrealloc(macros, capmacros * sizeof *macros);
                                    }
                                    macros[nmacros].name = xstrdup(name);
                                    macros[nmacros].body = xstrndup(q + 1, (size_t)(close - q - 1));
                                    nmacros++;
                                }
                                t = close + 1;
                                continue;
                            }
                        }
                    }
                }
            }
            t++;
        }
    }
    for (li = 0; li < lines.n; li++) {
        char *line = lines.v[li];
        char *code = xstrdup(line);
        char *semi = strchr(code, ';');
        char channel;
        const char *body = NULL;
        size_t ci;
        int matched = 0;
        if (semi)
            *semi = '\0';
        if (brace_depth == 0 && track_match(code, &channel, &body)) {
            size_t oi;
            matched = 1;
            for (oi = 0; oi < norder; oi++)
                if (order[oi] == channel)
                    break;
            if (oi == norder) {
                order[norder] = channel;
                norder++;
            }
            sv_push_copy(&bodies[oi], body);
        } else {
            if (!is_dropped_annotation(line))
                sv_push_copy(&out->header, line);
        }
        {
            const char *q;
            for (q = code; *q; q++) {
                unsigned char uc = (unsigned char)*q;
                /* CP932 double-byte characters (e.g. in the GD3
                 * #title line) can carry trail bytes that alias
                 * '{' / '}'; Python counts braces on the decoded
                 * string, so skip both bytes of the pair. */
                if (((uc >= 0x81 && uc <= 0x9F) ||
                     (uc >= 0xE0 && uc <= 0xFC)) && q[1]) {
                    q++;
                    continue;
                }
                if (*q == '{')
                    brace_depth++;
                else if (*q == '}')
                    brace_depth--;
            }
        }
        free(code);
        (void)ci;
        (void)matched;
    }
    out->tracks = (AnalyzedTrack *)xmalloc(
        (norder ? norder : 1) * sizeof *out->tracks);
    out->ntracks = 0;
    for (li = 0; li < norder; li++) {
        char channel = order[li];
        StrBuf joined;
        PNode *parsed;
        TimeState state;
        TNode *nodes = NULL;
        size_t nnodes = 0, k;
        StrVec expanding = { NULL, 0, 0 };
        int rhythm = (channel == 'f' && mode1);
        sb_init(&joined);
        for (k = 0; k < bodies[li].n; k++) {
            if (k)
                sb_putc(&joined, ' ');
            sb_puts(&joined, bodies[li].v[k]);
        }
        parsed = mparse(joined.buf, rhythm, variant);
        sb_free(&joined);
        if (!parsed) {
            sv_free(&lines);
            return -1;
        }
        memset(&state, 0, sizeof state);
        state.step = 0;
        state.dflt = 48;
        state.rhythm = rhythm;
        state.variant = variant;
        if (time_nodes(parsed->children, parsed->nchildren, &state, macros,
                       nmacros, &expanding, &nodes, &nnodes) != 0) {
            pnode_free(parsed);
            sv_free(&lines);
            return -1;
        }
        pnode_free(parsed);
        free(state.last_note);
        if (state.step > 0) {
            AnalyzedTrack *track = &out->tracks[out->ntracks++];
            TNode **leaves = NULL;
            size_t nleaves, b;
            track->channel = channel;
            track->nodes = nodes;
            track->nnodes = nnodes;
            nleaves = tnode_leaves(nodes, nnodes, &leaves);
            track->bounds = NULL;
            track->nbounds = 0;
            {
                LongVec bounds = { NULL, 0, 0 };
                lv_push(&bounds, 0);
                for (b = 0; b < nleaves; b++) {
                    if (leaves[b]->end > leaves[b]->start) {
                        size_t x;
                        int seen = 0;
                        for (x = 0; x < bounds.n; x++)
                            if (bounds.v[x] == leaves[b]->end)
                                seen = 1;
                        if (!seen)
                            lv_push(&bounds, leaves[b]->end);
                    }
                    if (strcmp(leaves[b]->text, "&") == 0) {
                        size_t x, w = 0;
                        for (x = 0; x < bounds.n; x++)
                            if (bounds.v[x] != leaves[b]->start)
                                bounds.v[w++] = bounds.v[x];
                        bounds.n = w;
                    }
                }
                /* sort ascending (insertion order is already
                 * nondecreasing except for '&' removals) */
                {
                    size_t a, b2;
                    for (a = 0; a < bounds.n; a++)
                        for (b2 = a + 1; b2 < bounds.n; b2++)
                            if (bounds.v[b2] < bounds.v[a]) {
                                long tmp = bounds.v[a];
                                bounds.v[a] = bounds.v[b2];
                                bounds.v[b2] = tmp;
                            }
                }
                track->bounds = bounds.v;
                track->nbounds = bounds.n;
            }
            free(leaves);
        } else {
            size_t b;
            for (b = 0; b < nnodes; b++)
                tnode_free(&nodes[b]);
            free(nodes);
            for (k = 0; k < bodies[li].n; k++) {
                StrBuf sb;
                sb_init(&sb);
                sb_putc(&sb, channel);
                sb_putc(&sb, ' ');
                sb_puts(&sb, bodies[li].v[k]);
                sv_push(&out->header, sb_steal(&sb));
            }
        }
        sv_free(&bodies[li]);
    }
    for (li = 0; li < nmacros; li++) {
        free((char *)macros[li].name);
        free((char *)macros[li].body);
    }
    free(macros);
    sv_free(&lines);
    return 0;
}

void analyzed_free(AnalyzedMml *analyzed)
{
    size_t i, j;
    for (i = 0; i < analyzed->ntracks; i++) {
        for (j = 0; j < analyzed->tracks[i].nnodes; j++)
            tnode_free(&analyzed->tracks[i].nodes[j]);
        free(analyzed->tracks[i].nodes);
        free(analyzed->tracks[i].bounds);
    }
    free(analyzed->tracks);
    sv_free(&analyzed->header);
    memset(analyzed, 0, sizeof *analyzed);
}

/* ---- annotate_sync_points ---- */

static int has_sound(TNode *nodes, size_t n, int rhythm)
{
    TNode **leaves = NULL;
    size_t nleaves = tnode_leaves(nodes, n, &leaves), i;
    int result = 0;
    if (rhythm) {
        long volumes[5] = { 8, 8, 8, 8, 8 };
        const char *letters = "bsmch";
        for (i = 0; i < nleaves && !result; i++) {
            char *token = leaves[i]->text;
            char low[64];
            size_t ti;
            for (ti = 0; token[ti] && ti + 1 < sizeof low; ti++)
                low[ti] = (char)tolower((unsigned char)token[ti]);
            low[ti] = '\0';
            if (low[0] == 'v') {
                /* v([bsmch]?)([-+]?\d+) fullmatch */
                const char *q = low + 1;
                char which = 0;
                long amount;
                int valid = 1;
                if (*q && strchr(letters, *q))
                    which = *q++;
                if (*q == '+' || *q == '-') {
                    /* relative */
                    char *end;
                    amount = strtol(q, &end, 10);
                    if (*end)
                        valid = 0;
                    else {
                        int li;
                        for (li = 0; li < 5; li++)
                            if (!which || letters[li] == which) {
                                long v = volumes[li] + amount;
                                volumes[li] = v < 0 ? 0 : v > 15 ? 15 : v;
                            }
                    }
                } else if (is_digit_c(*q)) {
                    char *end;
                    amount = strtol(q, &end, 10);
                    if (*end)
                        valid = 0;
                    else {
                        int li;
                        for (li = 0; li < 5; li++)
                            if (!which || letters[li] == which)
                                volumes[li] = amount;
                    }
                } else {
                    valid = 0;
                }
                (void)valid;
                continue;
            }
            if (leaves[i]->end > leaves[i]->start && low[0] != 'r') {
                size_t li2 = 0;
                while (low[li2] && strchr(letters, low[li2])) {
                    int li;
                    for (li = 0; li < 5; li++)
                        if (letters[li] == low[li2] && volumes[li] > 0)
                            result = 1;
                    li2++;
                }
            }
        }
        free(leaves);
        return result;
    }
    {
        long volume = 8;
        for (i = 0; i < nleaves && !result; i++) {
            char *token = leaves[i]->text;
            char low[64];
            size_t ti;
            for (ti = 0; token[ti] && ti + 1 < sizeof low; ti++)
                low[ti] = (char)tolower((unsigned char)token[ti]);
            low[ti] = '\0';
            if (low[0] == 'v' && (is_digit_c(low[1]) || low[1] == '+' || low[1] == '-')) {
                char *end;
                long v = strtol(low + 1, &end, 10);
                if (*end == '\0') {
                    volume = v;
                    continue;
                }
            }
            if (low[0] == '(') {
                long amount = low[1] ? strtol(low + 1, NULL, 10) : 1;
                volume -= amount;
                if (volume < 0)
                    volume = 0;
                continue;
            }
            if (low[0] == ')') {
                long amount = low[1] ? strtol(low + 1, NULL, 10) : 1;
                volume += amount;
                if (volume > 15)
                    volume = 15;
                continue;
            }
            if (leaves[i]->end > leaves[i]->start && low[0] != 'r' && volume > 0)
                result = 1;
        }
        free(leaves);
        return result;
    }
}

typedef struct {
    long step;
    char *label;    /* owned */
} Mark;

static int cmp_long(const void *a, const void *b)
{
    long x = *(const long *)a, y = *(const long *)b;
    return x < y ? -1 : x > y ? 1 : 0;
}

/* definition_allocation over header lines. */
static long definition_allocation(StrVec *header)
{
    StrBuf text;
    long size = 0;
    size_t i;
    sb_init(&text);
    for (i = 0; i < header->n; i++) {
        const char *line = header->v[i];
        const char *semi = strchr(line, ';');
        if (i)
            sb_putc(&text, '\n');
        if (semi)
            sb_putn(&text, line, (size_t)(semi - line));
        else
            sb_puts(&text, line);
    }
    /* #psg_tune count: ^\s*#psg_tune\b per line */
    {
        const char *p = text.buf;
        while (*p) {
            const char *eol = strchr(p, '\n');
            size_t len = eol ? (size_t)(eol - p) : strlen(p);
            size_t j = 0;
            while (j < len && is_space_c(p[j]) && p[j] != '\n')
                j++;
            if (len - j >= 9 && strncmp(p + j, "#psg_tune", 9) == 0) {
                char next = j + 9 < len ? p[j + 9] : '\0';
                if (!next || !(isalnum((unsigned char)next) || next == '_'))
                    size += 25;
            }
            if (!eol)
                break;
            p = eol + 1;
        }
    }
    /* @ definitions */
    {
        const char *t = text.buf;
        while (*t) {
            if (*t == '@') {
                const char *q = t + 1;
                char kind = 0;
                long number;
                if (*q == 'e' || *q == 's' || *q == 'v') {
                    kind = *q;
                    q++;
                }
                if (is_digit_c(*q)) {
                    number = strtol(q, (char **)&q, 10);
                    (void)number;
                    while (is_space_c(*q))
                        q++;
                    if (*q == '=') {
                        q++;
                        while (is_space_c(*q))
                            q++;
                        if (*q == '{') {
                            const char *close = strchr(q + 1, '}');
                            if (close) {
                                char *body = xstrndup(q + 1, (size_t)(close - q - 1));
                                if (kind == 's') {
                                    size += 34;
                                } else if (kind == 'e') {
                                    /* items after the two header fields */
                                    StrVec items = { NULL, 0, 0 };
                                    const char *bp = body;
                                    int all_match = 1;
                                    long extra = 0;
                                    size_t ii;
                                    while (1) {
                                        const char *comma = strchr(bp, ',');
                                        char *item = comma ? xstrndup(bp, (size_t)(comma - bp))
                                                           : xstrdup(bp);
                                        /* strip */
                                        char *a = item, *b;
                                        while (*a == ' ' || *a == '\t' || *a == '\n' || *a == '\r')
                                            a++;
                                        b = a + strlen(a);
                                        while (b > a && (b[-1] == ' ' || b[-1] == '\t' || b[-1] == '\n' || b[-1] == '\r'))
                                            *--b = '\0';
                                        sv_push_copy(&items, a);
                                        free(item);
                                        if (!comma)
                                            break;
                                        bp = comma + 1;
                                    }
                                    if (items.n >= 3) {
                                        for (ii = 2; ii < items.n; ii++) {
                                            const char *v = items.v[ii];
                                            size_t vl = strlen(v);
                                            int ok = vl >= 1 &&
                                                isxdigit((unsigned char)v[0]);
                                            if (ok && vl > 1) {
                                                if (v[1] != ':')
                                                    ok = 0;
                                                else {
                                                    size_t k;
                                                    for (k = 2; k < vl; k++)
                                                        if (!is_digit_c(v[k]))
                                                            ok = 0;
                                                    if (vl == 2)
                                                        ok = 0;
                                                }
                                            }
                                            if (!ok)
                                                all_match = 0;
                                            else
                                                extra += strchr(v, ':') ? 2 : 1;
                                        }
                                    } else {
                                        all_match = 0;
                                    }
                                    if (items.n >= 3 && all_match) {
                                        size += 4 + extra;
                                    } else {
                                        long stripped = 0;
                                        const char *bp2;
                                        for (bp2 = body; *bp2; bp2++)
                                            if (!is_space_c(*bp2))
                                                stripped++;
                                        size += 4 + 2 * stripped;
                                    }
                                    sv_free(&items);
                                } else {
                                    size += 10;
                                }
                                free(body);
                                t = close + 1;
                                continue;
                            }
                        }
                    }
                }
            }
            t++;
        }
    }
    sb_free(&text);
    return size ? size + 1 : 0;
}

char *annotate_sync_points(const char *text, long min_gap, int drop_silent)
{
    AnalyzedMml analyzed;
    int rhythm_mode = opll_mode_1(text);
    Mark *marks = NULL;
    size_t nmarks = 0, capmarks = 0;
    StrVec rendered = { NULL, 0, 0 };
    LongVec allocations = { NULL, 0, 0 };   /* parallel to kept tracks */
    StrVec kept_channels = { NULL, 0, 0 };
    size_t ti;
    StrBuf out;
    if (analyze_mml(text, 0, &analyzed) != 0)
        return NULL;
    if (drop_silent) {
        /* filter tracks and header */
        size_t w = 0, i;
        for (i = 0; i < analyzed.ntracks; i++) {
            AnalyzedTrack *track = &analyzed.tracks[i];
            int rhythm = rhythm_mode && track->channel == 'f';
            if (has_sound(track->nodes, track->nnodes, rhythm)) {
                analyzed.tracks[w++] = *track;
            } else {
                size_t j;
                for (j = 0; j < track->nnodes; j++)
                    tnode_free(&track->nodes[j]);
                free(track->nodes);
                free(track->bounds);
            }
        }
        analyzed.ntracks = w;
        {
            size_t w2 = 0, i;
            for (i = 0; i < analyzed.header.n; i++) {
                char channel;
                const char *body;
                char *code = xstrdup(analyzed.header.v[i]);
                if (track_match(code, &channel, &body)) {
                    free(analyzed.header.v[i]);
                    free(code);
                    continue;
                }
                free(code);
                analyzed.header.v[w2++] = analyzed.header.v[i];
            }
            analyzed.header.n = w2;
        }
        {
            int any_melodic = 0;
            for (i = 0; i < analyzed.ntracks; i++)
                if (strchr("9abcdefgh", analyzed.tracks[i].channel))
                    any_melodic = 1;
            if (!any_melodic) {
                StrVec cleaned = { NULL, 0, 0 };
                int in_voice = 0;
                for (i = 0; i < analyzed.header.n; i++) {
                    char *line = analyzed.header.v[i];
                    const char *q = line;
                    int is_voice_def = 0;
                    if (q[0] == '@' && q[1] == 'v' && is_digit_c(q[2])) {
                        const char *r = q + 2;
                        while (is_digit_c(*r))
                            r++;
                        while (*r == ' ' || *r == '\t')
                            r++;
                        if (*r == '=')
                            is_voice_def = 1;
                    }
                    if (is_voice_def) {
                        in_voice = strchr(line, '}') == NULL;
                        free(line);
                        continue;
                    }
                    if (in_voice) {
                        if (strchr(line, '}'))
                            in_voice = 0;
                        free(line);
                        continue;
                    }
                    if (strstr(line, "OPLL part") || strstr(line, "OPLL Voice Table") ||
                        strncmp(line, ";@voice", 7) == 0 ||
                        strncmp(line, "; =================", 19) == 0) {
                        free(line);
                        continue;
                    }
                    sv_push(&cleaned, line);
                }
                /* Kept lines moved into cleaned; the dropped ones
                 * were freed in the loop. Free only the old array
                 * (sv_free would free the kept lines as well). */
                free(analyzed.header.v);
                analyzed.header = cleaned;
            }
        }
    }
    /* envelope definition dedup */
    {
        size_t w = 0, i, j;
        for (i = 0; i < analyzed.header.n; i++) {
            char *line = analyzed.header.v[i];
            int is_env = 0;
            if (line[0] == '@' && line[1] == 'e' && is_digit_c(line[2])) {
                const char *r = line + 2;
                while (is_digit_c(*r))
                    r++;
                while (*r == ' ' || *r == '\t')
                    r++;
                if (*r == '=')
                    is_env = 1;
            }
            if (is_env) {
                int dup = 0;
                for (j = 0; j < w; j++)
                    if (strcmp(analyzed.header.v[j], line) == 0)
                        dup = 1;
                if (dup) {
                    free(line);
                    continue;
                }
            }
            analyzed.header.v[w++] = line;
        }
        analyzed.header.n = w;
    }
    /* sync points */
    {
        long end = 0;
        size_t i;
        LongVec votes_steps = { NULL, 0, 0 };
        LongVec votes_count = { NULL, 0, 0 };
        LongVec totals = { NULL, 0, 0 };
        for (i = 0; i < analyzed.ntracks; i++) {
            AnalyzedTrack *track = &analyzed.tracks[i];
            long total = track->nnodes ? track->nodes[track->nnodes - 1].end : 0;
            lv_push(&totals, total);
            if (total > end)
                end = total;
        }
        if (analyzed.ntracks > 0) {
            /* safe steps per track: bounds ∩ ({0} ∪ node starts/ends) */
            for (i = 0; i < analyzed.ntracks; i++) {
                AnalyzedTrack *track = &analyzed.tracks[i];
                size_t b, nd;
                for (b = 0; b < track->nbounds; b++) {
                    long step = track->bounds[b];
                    int safe = step == 0;
                    for (nd = 0; nd < track->nnodes && !safe; nd++)
                        if (track->nodes[nd].start == step ||
                            track->nodes[nd].end == step)
                            safe = 1;
                    if (!safe)
                        continue;
                    {
                        size_t vi;
                        int found = 0;
                        for (vi = 0; vi < votes_steps.n; vi++)
                            if (votes_steps.v[vi] == step) {
                                votes_count.v[vi]++;
                                found = 1;
                            }
                        if (!found) {
                            lv_push(&votes_steps, step);
                            lv_push(&votes_count, 1);
                        }
                    }
                }
            }
            /* marks */
            {
                Mark start_mark;
                start_mark.step = 0;
                start_mark.label = xstrdup("start");
                if (nmarks == capmarks) {
                    capmarks = capmarks ? capmarks * 2 : 8;
                    marks = (Mark *)xrealloc(marks, capmarks * sizeof *marks);
                }
                marks[nmarks++] = start_mark;
            }
            {
                /* iterate votes in ascending step order */
                LongVec order = { NULL, 0, 0 };
                size_t oi;
                for (oi = 0; oi < votes_steps.n; oi++)
                    lv_push(&order, (long)oi);
                qsort(order.v, order.n, sizeof *order.v, cmp_long);
                /* sort indices by step */
                {
                    size_t a, b;
                    for (a = 0; a < order.n; a++)
                        for (b = a + 1; b < order.n; b++)
                            if (votes_steps.v[order.v[b]] < votes_steps.v[order.v[a]]) {
                                long tmp = order.v[a];
                                order.v[a] = order.v[b];
                                order.v[b] = tmp;
                            }
                }
                long previous = 0;
                for (oi = 0; oi < order.n; oi++) {
                    long step = votes_steps.v[order.v[oi]];
                    long votes = votes_count.v[order.v[oi]];
                    long required = 0;
                    size_t t2;
                    if (!(step > 0 && step < end))
                        continue;
                    for (t2 = 0; t2 < totals.n; t2++)
                        if (totals.v[t2] >= step)
                            required++;
                    if (votes == required && step - previous >= min_gap) {
                        Mark mark;
                        char label[64];
                        snprintf(label, sizeof label, "token-boundary %ld/%ldch",
                                 required, required);
                        mark.step = step;
                        mark.label = xstrdup(label);
                        if (nmarks == capmarks) {
                            capmarks = capmarks ? capmarks * 2 : 8;
                            marks = (Mark *)xrealloc(marks, capmarks * sizeof *marks);
                        }
                        marks[nmarks++] = mark;
                        previous = step;
                    }
                }
                lv_free(&order);
            }
            {
                Mark end_mark;
                end_mark.step = end;
                end_mark.label = xstrdup("end");
                if (nmarks == capmarks) {
                    capmarks = capmarks ? capmarks * 2 : 8;
                    marks = (Mark *)xrealloc(marks, capmarks * sizeof *marks);
                }
                marks[nmarks++] = end_mark;
            }
        }
        lv_free(&votes_steps);
        lv_free(&votes_count);
        lv_free(&totals);
    }
    /* render tracks */
    for (ti = 0; ti < analyzed.ntracks; ti++) {
        AnalyzedTrack *track = &analyzed.tracks[ti];
        StrVec body = { NULL, 0, 0 };
        StrVec pending = { NULL, 0, 0 };
        long pending_size = 0;
        char *emitted = (char *)xmalloc(nmarks ? nmarks : 1);
        size_t nd;
        long used = 0;
        memset(emitted, 0, nmarks ? nmarks : 1);
        for (nd = 0; nd < track->nnodes; nd++) {
            TNode *node = &track->nodes[nd];
            size_t mi;
            for (mi = 0; mi < nmarks; mi++) {
                if (marks[mi].step == node->start && !emitted[mi]) {
                    char comment[128];
                    if (pending.n) {
                        StrBuf line;
                        size_t w;
                        sb_init(&line);
                        sb_putc(&line, track->channel);
                        sb_putc(&line, ' ');
                        for (w = 0; w < pending.n; w++) {
                            if (w)
                                sb_putc(&line, ' ');
                            sb_puts(&line, pending.v[w]);
                        }
                        sv_push(&body, sb_steal(&line));
                        sv_free(&pending);
                        memset(&pending, 0, sizeof pending);
                        pending_size = 0;
                    }
                    snprintf(comment, sizeof comment, "; ch%c --- step %ld : %s ---",
                             track->channel, node->start, marks[mi].label);
                    sv_push_copy(&body, comment);
                    emitted[mi] = 1;
                }
            }
            {
                /* split node text on whitespace */
                char *copy = xstrdup(node->text);
                char *word = strtok(copy, " \t\n\r\f\v");
                while (word) {
                    if (pending.n && pending_size + (long)strlen(word) + 1 > 120) {
                        StrBuf line;
                        size_t w;
                        sb_init(&line);
                        sb_putc(&line, track->channel);
                        sb_putc(&line, ' ');
                        for (w = 0; w < pending.n; w++) {
                            if (w)
                                sb_putc(&line, ' ');
                            sb_puts(&line, pending.v[w]);
                        }
                        sv_push(&body, sb_steal(&line));
                        sv_free(&pending);
                        memset(&pending, 0, sizeof pending);
                        pending_size = 0;
                    }
                    sv_push_copy(&pending, word);
                    pending_size += (long)strlen(word) + 1;
                    word = strtok(NULL, " \t\n\r\f\v");
                }
                free(copy);
            }
        }
        if (pending.n) {
            StrBuf line;
            size_t w;
            sb_init(&line);
            sb_putc(&line, track->channel);
            sb_putc(&line, ' ');
            for (w = 0; w < pending.n; w++) {
                if (w)
                    sb_putc(&line, ' ');
                sb_puts(&line, pending.v[w]);
            }
            sv_push(&body, sb_steal(&line));
            sv_free(&pending);
            memset(&pending, 0, sizeof pending);
        }
        {
            long total = track->nnodes ? track->nodes[track->nnodes - 1].end : 0;
            size_t mi;
            for (mi = 0; mi < nmarks; mi++) {
                if (marks[mi].step == total && !emitted[mi]) {
                    char comment[128];
                    snprintf(comment, sizeof comment, "; ch%c --- step %ld : %s ---",
                             track->channel, total, marks[mi].label);
                    sv_push_copy(&body, comment);
                    emitted[mi] = 1;
                }
            }
        }
        free(emitted);
        {
            size_t bi;
            for (bi = 0; bi < body.n; bi++) {
                const char *line = body.v[bi];
                if (line[0] != ';') {
                    const char *rest = strchr(line, ' ');
                    if (rest) {
                        const char *q;
                        for (q = rest + 1; *q; q++)
                            if (!is_space_c(*q))
                                used++;
                    }
                }
            }
        }
        {
            int rhythm = rhythm_mode && track->channel == 'f';
            lv_push(&allocations, has_sound(track->nodes, track->nnodes, rhythm) ? used : 0);
        }
        {
            char chbuf[2] = { track->channel, '\0' };
            sv_push_copy(&kept_channels, chbuf);
        }
        {
            size_t bi;
            for (bi = 0; bi < body.n; bi++)
                sv_push(&rendered, body.v[bi]);
            free(body.v);
            sv_push_copy(&rendered, "");
        }
    }
    /* header: drop #alloc lines, insert the shared directive */
    {
        StrVec clean = { NULL, 0, 0 };
        int in_alloc = 0;
        size_t i;
        long definition_bytes;
        for (i = 0; i < analyzed.header.n; i++) {
            char *line = analyzed.header.v[i];
            const char *stripped = line;
            while (*stripped == ' ' || *stripped == '\t')
                stripped++;
            if (in_alloc) {
                if (strchr(line, '}'))
                    in_alloc = 0;
                free(line);
                continue;
            }
            if (strncmp(stripped, "#alloc", 6) == 0) {
                in_alloc = strchr(line, '{') && !strchr(line, '}');
                free(line);
                continue;
            }
            sv_push(&clean, line);
        }
        analyzed.header.n = 0;
        free(analyzed.header.v);
        analyzed.header = clean;
        definition_bytes = definition_allocation(&analyzed.header);
        if (definition_bytes >= 16000) {
            analyzed_free(&analyzed);
            return NULL;
        }
        {
            long total = 16000 - definition_bytes;
            /* proportional allocations */
            long weight = 0;
            LongVec shares = { NULL, 0, 0 };
            size_t i2;
            for (i2 = 0; i2 < allocations.n; i2++)
                if (allocations.v[i2] > 0)
                    weight += allocations.v[i2];
            if (weight) {
                long assigned = 0, remaining;
                LongVec order = { NULL, 0, 0 };
                for (i2 = 0; i2 < allocations.n; i2++) {
                    long share = 0;
                    if (allocations.v[i2] > 0) {
                        share = total * allocations.v[i2] / weight;
                        assigned += share;
                    }
                    lv_push(&shares, share);
                }
                remaining = total - assigned;
                for (i2 = 0; i2 < allocations.n; i2++)
                    if (allocations.v[i2] > 0)
                        lv_push(&order, (long)i2);
                {
                    /* Python's sorted() is stable: equal
                     * remainders keep the channel order.  An
                     * insertion sort with a strict comparison
                     * reproduces that; a swap-based selection
                     * pass reorders ties. */
                    size_t a, b;
                    for (a = 1; a < order.n; a++) {
                        long key = order.v[a];
                        long rk = total * allocations.v[key] % weight;
                        b = a;
                        while (b > 0) {
                            long rb = total *
                                allocations.v[order.v[b - 1]] % weight;
                            if (rb >= rk)
                                break;
                            order.v[b] = order.v[b - 1];
                            b--;
                        }
                        order.v[b] = key;
                    }
                }
                for (i2 = 0; i2 < order.n && (long)i2 < remaining; i2++)
                    shares.v[order.v[i2]] += 1;
                lv_free(&order);
            }
            if (weight || definition_bytes) {
                StrBuf directive;
                int any = 0;
                sb_init(&directive);
                sb_puts(&directive, "#alloc { ");
                if (definition_bytes) {
                    sb_printf(&directive, "0=%ld", definition_bytes);
                    any = 1;
                }
                for (i2 = 0; i2 < shares.n; i2++) {
                    if (allocations.v[i2] <= 0)
                        continue;
                    if (any)
                        sb_puts(&directive, ", ");
                    sb_printf(&directive, "%s=%ld", kept_channels.v[i2],
                              shares.v[i2]);
                    any = 1;
                }
                sb_puts(&directive, " }");
                if (any) {
                    /* insert after the #opll_mode line, else at 0 */
                    size_t position = 0, i3;
                    for (i3 = 0; i3 < analyzed.header.n; i3++) {
                        const char *line = analyzed.header.v[i3];
                        const char *q = line;
                        while (*q == ' ' || *q == '\t')
                            q++;
                        if (strncmp(q, "#opll_mode", 10) == 0) {
                            char next = q[10];
                            if (!next || !(isalnum((unsigned char)next) || next == '_')) {
                                position = i3 + 1;
                                break;
                            }
                        }
                    }
                    if (analyzed.header.n == analyzed.header.cap) {
                        analyzed.header.cap = analyzed.header.cap ? analyzed.header.cap * 2 : 8;
                        analyzed.header.v = (char **)xrealloc(
                            analyzed.header.v, analyzed.header.cap * sizeof *analyzed.header.v);
                    }
                    memmove(&analyzed.header.v[position + 1],
                            &analyzed.header.v[position],
                            (analyzed.header.n - position) * sizeof *analyzed.header.v);
                    analyzed.header.v[position] = sb_steal(&directive);
                    analyzed.header.n++;
                } else {
                    sb_free(&directive);
                }
            }
            lv_free(&shares);
        }
    }
    /* compact header and assemble */
    sb_init(&out);
    {
        StrVec compact = { NULL, 0, 0 };
        size_t i;
        for (i = 0; i < analyzed.header.n; i++) {
            char *line = analyzed.header.v[i];
            const char *q = line;
            int blank = 1;
            while (*q) {
                if (!is_space_c(*q))
                    blank = 0;
                q++;
            }
            if (!blank) {
                sv_push_copy(&compact, line);
            } else if (compact.n && compact.v[compact.n - 1][0] != '\0') {
                sv_push_copy(&compact, "");
            }
        }
        for (i = 0; i < compact.n; i++) {
            if (i)
                sb_putc(&out, '\n');
            sb_puts(&out, compact.v[i]);
        }
        /* rstrip */
        while (out.len && is_space_c(out.buf[out.len - 1]))
            out.buf[--out.len] = '\0';
        sv_free(&compact);
    }
    sb_putc(&out, '\n');
    sb_puts(&out, "; sync marks: all active channels at loop-safe token boundaries; clock: %48 = quarter");
    sb_puts(&out, "\n\n");
    {
        size_t i;
        for (i = 0; i < rendered.n; i++) {
            if (i)
                sb_putc(&out, '\n');
            sb_puts(&out, rendered.v[i]);
        }
    }
    sv_free(&rendered);
    lv_free(&allocations);
    sv_free(&kept_channels);
    {
        size_t i;
        for (i = 0; i < nmarks; i++)
            free(marks[i].label);
        free(marks);
    }
    analyzed_free(&analyzed);
    return sb_steal(&out);
}
