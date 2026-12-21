#include "textops.h"
#include "utf8.h"
#include <ctype.h>
/* Regex search needs POSIX regex with REG_STARTEND (glibc, macOS, the BSDs,
   MSYS2's libsystre). Without it, regex mode says so instead of searching. */
#if defined(_WIN32)
   /* not used on Windows (see below), and MSVC has no <regex.h> */
#elif defined(__has_include)
#  if __has_include(<regex.h>)
#    include <regex.h>
#  endif
#else
#  include <regex.h>
#endif
#if defined(REG_EXTENDED) && defined(REG_STARTEND) && !defined(_WIN32)
#  define TEXTOPS_HAVE_REGEX 1
#else
typedef long regoff_t;
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

/* ── Small growable string ───────────────────────────────────── */

typedef struct { char *p; size_t len, cap; bool oom; } SB;

static void sb_put(SB *b, const char *s, size_t n) {
    if (b->oom) return;
    if (b->len + n + 1 > b->cap) {
        size_t nc = b->cap ? b->cap * 2 : 64;
        while (nc < b->len + n + 1) nc *= 2;
        char *np = realloc(b->p, nc);
        if (!np) { b->oom = true; return; }
        b->p = np;
        b->cap = nc;
    }
    memcpy(b->p + b->len, s, n);
    b->len += n;
    b->p[b->len] = '\0';
}

static void sb_ch(SB *b, char c) { sb_put(b, &c, 1); }

static char *sb_done(SB *b, size_t *out_len) {
    if (b->oom) { free(b->p); if (out_len) *out_len = 0; return NULL; }
    if (!b->p) sb_put(b, "", 0);
    if (b->oom) { free(b->p); return NULL; }
    if (out_len) *out_len = b->len;
    return b->p;
}

/* ── Indentation ─────────────────────────────────────────────── */

size_t textops_indent_bytes(const char *line, size_t len) {
    size_t i = 0;
    while (i < len && (line[i] == ' ' || line[i] == '\t')) i++;
    return i;
}

int textops_indent_cols(const char *line, size_t len, int tab_width) {
    int cols = 0;
    if (tab_width < 1) tab_width = 4;
    for (size_t i = 0; i < len; i++) {
        if (line[i] == ' ') cols++;
        else if (line[i] == '\t') cols += tab_width - cols % tab_width;
        else break;
    }
    return cols;
}

char *textops_make_indent(int cols, int tab_width, bool spaces) {
    if (cols < 0) cols = 0;
    if (tab_width < 1) tab_width = 4;
    SB b = {0};
    if (!spaces) {
        for (int i = 0; i < cols / tab_width; i++) sb_ch(&b, '\t');
        for (int i = 0; i < cols % tab_width; i++) sb_ch(&b, ' ');
    } else {
        for (int i = 0; i < cols; i++) sb_ch(&b, ' ');
    }
    return sb_done(&b, NULL);
}

static bool is_opener(char c) { return c == '{' || c == '(' || c == '['; }
static char closer_for(char c) { return c == '{' ? '}' : c == '(' ? ')' : ']'; }

TextInsert textops_smart_newline(const char *line, size_t len, size_t cx,
                                 const LangInfo *lang, int tab_width,
                                 bool spaces, size_t *trim_before) {
    TextInsert ins = {0};
    if (cx > len) cx = len;
    size_t ib = textops_indent_bytes(line, len);
    int cols = textops_indent_cols(line, len, tab_width);

    /* Whitespace just left of the cursor is dropped (no trailing spaces). */
    size_t trim = 0;
    while (cx - trim > ib && (line[cx - trim - 1] == ' ' || line[cx - trim - 1] == '\t'))
        trim++;
    if (trim_before) *trim_before = cx > ib ? trim : 0;
    size_t before_end = cx - (cx > ib ? trim : 0);

    /* Last meaningful character before the cursor. */
    char last = 0;
    if (before_end > ib) last = line[before_end - 1];
    /* First character after the cursor (skipping spaces). */
    size_t after = cx;
    while (after < len && (line[after] == ' ' || line[after] == '\t')) after++;
    char next = after < len ? line[after] : 0;

    bool open = last && is_opener(last);
    if (!open && last == ':' && lang && lang->indent_after_colon) open = true;
    int inner = open ? cols + tab_width : cols;

    char *in1 = textops_make_indent(inner, tab_width, spaces);
    SB b = {0};
    sb_ch(&b, '\n');
    sb_put(&b, in1 ? in1 : "", in1 ? strlen(in1) : 0);
    ins.cursor = b.len;
    if (open && is_opener(last) && next == closer_for(last)) {
        /* "{|}" → "{\n\t|\n}" */
        char *in0 = textops_make_indent(cols, tab_width, spaces);
        sb_ch(&b, '\n');
        sb_put(&b, in0 ? in0 : "", in0 ? strlen(in0) : 0);
        free(in0);
    }
    free(in1);
    ins.text = sb_done(&b, &ins.len);
    return ins;
}

int textops_closer_indent(const char *line, size_t len, const char *above,
                          size_t above_len, int tab_width) {
    if (textops_indent_bytes(line, len) != len) return -1; /* not blank */
    if (!above) return 0;
    int cols = textops_indent_cols(above, above_len, tab_width);
    /* If the line above opened a block, the closer lines up with it. */
    size_t e = above_len;
    while (e > 0 && (above[e - 1] == ' ' || above[e - 1] == '\t')) e--;
    if (e > 0 && is_opener(above[e - 1])) return cols;
    int target = cols - tab_width;
    return target < 0 ? 0 : target;
}

char *textops_shift_lines(const char *text, size_t len, bool dedent,
                          int tab_width, bool spaces, size_t *out_len) {
    if (tab_width < 1) tab_width = 4;
    SB b = {0};
    char *unit = textops_make_indent(tab_width, tab_width, spaces);
    size_t i = 0;
    while (i <= len) {
        const char *nl = memchr(text + i, '\n', len - i);
        size_t end = nl ? (size_t)(nl - text) : len;
        const char *line = text + i;
        size_t ll = end - i;
        if (!dedent) {
            if (textops_indent_bytes(line, ll) != ll) sb_put(&b, unit, strlen(unit));
            sb_put(&b, line, ll);
        } else {
            /* Remove one level: a tab, or up to tab_width spaces. */
            size_t k = 0;
            if (ll > 0 && line[0] == '\t') k = 1;
            else while (k < ll && k < (size_t)tab_width && line[k] == ' ') k++;
            sb_put(&b, line + k, ll - k);
        }
        if (!nl) break;
        sb_ch(&b, '\n');
        i = end + 1;
        if (i == len) break; /* text ended with '\n': no extra empty line */
    }
    free(unit);
    return sb_done(&b, out_len);
}

/* ── Comments ────────────────────────────────────────────────── */

static bool starts_with(const char *s, size_t n, const char *p) {
    size_t pl = strlen(p);
    return n >= pl && memcmp(s, p, pl) == 0;
}

char *textops_toggle_comment(const char *text, size_t len, const LangInfo *lang,
                             size_t *out_len) {
    if (!lang) return NULL;
    const char *tok = lang->line_comment;
    const char *bo = lang->block_open, *bc = lang->block_close;
    if (!tok && !(bo && bc)) return NULL;

    /* Pass 1: are all non-blank lines commented? smallest indent? */
    bool all = true, any = false;
    size_t min_ind = (size_t)-1;
    for (size_t i = 0; i <= len;) {
        const char *nl = memchr(text + i, '\n', len - i);
        size_t end = nl ? (size_t)(nl - text) : len;
        const char *line = text + i;
        size_t ll = end - i;
        size_t ind = textops_indent_bytes(line, ll);
        if (ind < ll) {
            any = true;
            if (ind < min_ind) min_ind = ind;
            const char *rest = line + ind;
            size_t rl = ll - ind;
            bool c = tok ? starts_with(rest, rl, tok)
                         : (starts_with(rest, rl, bo) && rl >= strlen(bc) &&
                            memcmp(rest + rl - strlen(bc), bc, strlen(bc)) == 0);
            if (!c) all = false;
        }
        if (!nl) break;
        i = end + 1;
        if (i == len) break;
    }
    if (!any) return NULL;

    SB b = {0};
    for (size_t i = 0; i <= len;) {
        const char *nl = memchr(text + i, '\n', len - i);
        size_t end = nl ? (size_t)(nl - text) : len;
        const char *line = text + i;
        size_t ll = end - i;
        size_t ind = textops_indent_bytes(line, ll);
        if (ind == ll) {
            sb_put(&b, line, ll);
        } else if (all) {
            sb_put(&b, line, ind);
            const char *rest = line + ind;
            size_t rl = ll - ind;
            if (tok) {
                size_t tl = strlen(tok);
                rest += tl; rl -= tl;
                if (rl > 0 && rest[0] == ' ') { rest++; rl--; }
                sb_put(&b, rest, rl);
            } else {
                size_t ol = strlen(bo), cl = strlen(bc);
                rest += ol; rl -= ol + cl;
                if (rl > 0 && rest[0] == ' ') { rest++; rl--; }
                if (rl > 0 && rest[rl - 1] == ' ') rl--;
                sb_put(&b, rest, rl);
            }
        } else {
            size_t at = min_ind <= ind ? min_ind : ind;
            sb_put(&b, line, at);
            if (tok) {
                sb_put(&b, tok, strlen(tok));
                sb_ch(&b, ' ');
                sb_put(&b, line + at, ll - at);
            } else {
                sb_put(&b, bo, strlen(bo));
                sb_ch(&b, ' ');
                sb_put(&b, line + at, ll - at);
                sb_ch(&b, ' ');
                sb_put(&b, bc, strlen(bc));
            }
        }
        if (!nl) break;
        sb_ch(&b, '\n');
        i = end + 1;
        if (i == len) break;
    }
    return sb_done(&b, out_len);
}

/* ── Lines ───────────────────────────────────────────────────── */

/* Byte offset where line n starts (n may equal the line count). */
static size_t line_start(const char *text, size_t len, int n) {
    size_t off = 0;
    for (int k = 0; k < n; k++) {
        const char *nl = memchr(text + off, '\n', len - off);
        if (!nl) return len;
        off = (size_t)(nl - text) + 1;
    }
    return off;
}

static int count_lines(const char *text, size_t len) {
    int n = 1;
    for (size_t i = 0; i < len; i++) if (text[i] == '\n') n++;
    return n;
}

char *textops_move_lines(const char *text, size_t len, int first, int last,
                         bool up, size_t *out_len) {
    int lines = count_lines(text, len);
    /* A trailing '\n' does not start a real line we can swap with. */
    bool trailing_nl = len > 0 && text[len - 1] == '\n';
    int real = trailing_nl ? lines - 1 : lines;
    if (first < 0 || last < first || last >= real) return NULL;
    if (up && first == 0) return NULL;
    if (!up && last >= real - 1) return NULL;

    int a0 = up ? first - 1 : first;   /* region [a0, a1] gets rotated */
    int a1 = up ? last : last + 1;
    size_t s0 = line_start(text, len, a0);
    size_t s_mid = line_start(text, len, up ? first : last + 1);
    size_t s1 = line_start(text, len, a1 + 1);
    /* Pieces: A = [s0, s_mid), B = [s_mid, s1). Output B then A, making
       sure both end in '\n' while the region's own termination is kept. */
    bool region_has_nl = s1 > s0 && text[s1 - 1] == '\n';
    SB b = {0};
    sb_put(&b, text, s0);
    const char *A = text + s0; size_t al = s_mid - s0;
    const char *B = text + s_mid; size_t bl = s1 - s_mid;
    sb_put(&b, B, bl);
    if (bl == 0 || B[bl - 1] != '\n') sb_ch(&b, '\n');
    size_t a_body = al;
    if (!region_has_nl && a_body > 0 && A[a_body - 1] == '\n') a_body--;
    sb_put(&b, A, a_body);
    sb_put(&b, text + s1, len - s1);
    return sb_done(&b, out_len);
}

/* ── Brackets ────────────────────────────────────────────────── */

static int bracket_dir(char c, char *pair) {
    switch (c) {
    case '(': *pair = ')'; return 1;
    case '[': *pair = ']'; return 1;
    case '{': *pair = '}'; return 1;
    case ')': *pair = '('; return -1;
    case ']': *pair = '['; return -1;
    case '}': *pair = '{'; return -1;
    }
    return 0;
}

long textops_match_bracket(const char *text, size_t len, size_t offset, long *at) {
    if (at) *at = -1;
    size_t pos;
    char pair = 0;
    int dir = 0;
    if (offset < len && (dir = bracket_dir(text[offset], &pair)) != 0) pos = offset;
    else if (offset > 0 && offset <= len && (dir = bracket_dir(text[offset - 1], &pair)) != 0)
        pos = offset - 1;
    else return -1;
    if (at) *at = (long)pos;
    char self = text[pos];
    int depth = 0;
    char quote = 0;
    if (dir > 0) {
        for (size_t i = pos; i < len; i++) {
            char c = text[i];
            if (quote) {
                if (c == '\\') { i++; continue; }
                if (c == quote || c == '\n') quote = 0;
                continue;
            }
            if ((c == '"' || c == '\'' || c == '`') && i != pos) { quote = c; continue; }
            if (c == self) depth++;
            else if (c == pair && --depth == 0) return (long)i;
        }
    } else {
        for (size_t i = pos + 1; i-- > 0;) {
            char c = text[i];
            /* Backward scan: treat quoted runs on the same line simply. */
            if (quote) {
                if (c == quote && !(i > 0 && text[i - 1] == '\\')) quote = 0;
                if (c == '\n') quote = 0;
                continue;
            }
            if ((c == '"' || c == '\'' || c == '`') && i != pos &&
                !(i > 0 && text[i - 1] == '\\')) { quote = c; continue; }
            if (c == self) depth++;
            else if (c == pair && --depth == 0) return (long)i;
        }
    }
    return -1;
}

/* ── Line endings and whitespace ─────────────────────────────── */

bool textops_detect_crlf(const char *text, size_t len) {
    const char *nl = memchr(text, '\n', len);
    return nl && nl > text && nl[-1] == '\r';
}

char *textops_crlf_to_lf(const char *text, size_t len, size_t *out_len) {
    SB b = {0};
    size_t i = 0;
    while (i < len) {
        const char *cr = memchr(text + i, '\r', len - i);
        if (!cr) { sb_put(&b, text + i, len - i); break; }
        size_t k = (size_t)(cr - text);
        sb_put(&b, text + i, k - i);
        if (k + 1 < len && text[k + 1] == '\n') i = k + 1; /* drop the CR */
        else { sb_ch(&b, '\r'); i = k + 1; }
    }
    return sb_done(&b, out_len);
}

char *textops_trim_trailing_ws(const char *text, size_t len, size_t *out_len) {
    SB b = {0};
    size_t i = 0;
    while (i <= len) {
        const char *nl = memchr(text + i, '\n', len - i);
        size_t end = nl ? (size_t)(nl - text) : len;
        size_t e = end;
        while (e > i && (text[e - 1] == ' ' || text[e - 1] == '\t')) e--;
        sb_put(&b, text + i, e - i);
        if (!nl) break;
        sb_ch(&b, '\n');
        i = end + 1;
    }
    return sb_done(&b, out_len);
}

char *textops_ensure_final_newline(const char *text, size_t len, size_t *out_len) {
    SB b = {0};
    sb_put(&b, text, len);
    if (len > 0 && text[len - 1] != '\n') sb_ch(&b, '\n');
    return sb_done(&b, out_len);
}

/* ── Search ──────────────────────────────────────────────────── */

static bool word_char_at(const char *s, size_t len, size_t i) {
    return i < len && utf8_is_word_at(s, len, i);
}

static bool word_bounded(const char *text, size_t len, size_t start, size_t mlen) {
    if (start > 0) {
        size_t prev = utf8_prev(text, len, start);
        if (word_char_at(text, len, prev)) return false;
    }
    if (start + mlen < len && word_char_at(text, len, start + mlen)) return false;
    return true;
}

long textops_find_all(const char *text, size_t len, const char *query,
                      int flags, TextMatch *out, long max,
                      char *err, size_t err_cap) {
    if (err && err_cap) err[0] = '\0';
    if (!query || !query[0] || !text) return 0;
    long count = 0;
    if (flags & TEXTOPS_REGEX) {
#ifndef TEXTOPS_HAVE_REGEX
        if (err && err_cap) snprintf(err, err_cap, "regex search is not available in this build");
        return -1;
#else
        regex_t re;
        int cflags = REG_EXTENDED | REG_NEWLINE;
        if (!(flags & TEXTOPS_CASE)) cflags |= REG_ICASE;
        int rc = regcomp(&re, query, cflags);
        if (rc != 0) {
            if (err && err_cap) regerror(rc, &re, err, err_cap);
            regfree(&re);
            return -1;
        }
        size_t pos = 0;
        while (pos <= len) {
            regmatch_t m;
            m.rm_so = (regoff_t)pos;
            m.rm_eo = (regoff_t)len;
            int ef = REG_STARTEND;
            if (pos > 0 && text[pos - 1] != '\n') ef |= REG_NOTBOL;
            if (regexec(&re, text, 1, &m, ef) != 0) break;
            size_t s = (size_t)m.rm_so, e = (size_t)m.rm_eo;
            if (e == s) {
                /* Empty match: skip it, advance one character. */
                pos = s < len ? utf8_next(text, len, s) : len + 1;
                continue;
            }
            if (!(flags & TEXTOPS_WORD) || word_bounded(text, len, s, e - s)) {
                if (out && count < max) { out[count].start = s; out[count].len = e - s; }
                count++;
            }
            pos = e;
        }
        regfree(&re);
        return count;
#endif
    }
    size_t ql = strlen(query);
    if (ql > len) return 0;
    for (size_t i = 0; i + ql <= len;) {
        bool hit = (flags & TEXTOPS_CASE) ? memcmp(text + i, query, ql) == 0
                                          : strncasecmp(text + i, query, ql) == 0;
        if (hit && (!(flags & TEXTOPS_WORD) || word_bounded(text, len, i, ql))) {
            if (out && count < max) { out[count].start = i; out[count].len = ql; }
            count++;
            i += ql;
        } else {
            i++;
        }
    }
    return count;
}

char *textops_expand_replacement(const char *text, size_t len, TextMatch m,
                                 const char *query, const char *replacement,
                                 int flags, size_t *out_len) {
    (void)len;
    SB b = {0};
    if (!(flags & TEXTOPS_REGEX)) {
        sb_put(&b, replacement, strlen(replacement));
        return sb_done(&b, out_len);
    }
#ifndef TEXTOPS_HAVE_REGEX
    (void)query; (void)m;
    struct { long rm_so, rm_eo; } g[10];
    bool ok = false;
    if (ok) {
        (void)g;
#else
    regex_t re;
    int cflags = REG_EXTENDED | REG_NEWLINE;
    if (!(flags & TEXTOPS_CASE)) cflags |= REG_ICASE;
    regmatch_t g[10];
    bool ok = regcomp(&re, query, cflags) == 0;
    if (ok) {
        g[0].rm_so = (regoff_t)m.start;
        g[0].rm_eo = (regoff_t)(m.start + m.len);
        ok = regexec(&re, text, 10, g, REG_STARTEND) == 0;
        regfree(&re);
#endif
    }
    for (const char *r = replacement; *r; r++) {
        int grp = -1;
        if (*r == '\\' && r[1] >= '0' && r[1] <= '9') { grp = r[1] - '0'; r++; }
        else if (*r == '\\' && r[1] == '\\') { sb_ch(&b, '\\'); r++; continue; }
        else if (*r == '\\' && r[1] == 'n') { sb_ch(&b, '\n'); r++; continue; }
        else if (*r == '\\' && r[1] == 't') { sb_ch(&b, '\t'); r++; continue; }
        else if (*r == '&') grp = 0;
        if (grp < 0) { sb_ch(&b, *r); continue; }
        if (ok && g[grp].rm_so >= 0)
            sb_put(&b, text + g[grp].rm_so, (size_t)(g[grp].rm_eo - g[grp].rm_so));
    }
    return sb_done(&b, out_len);
}

char *textops_replace_all(const char *text, size_t len, const char *query,
                          const char *replacement, int flags, size_t *out_len,
                          long *count, char *err, size_t err_cap) {
    if (count) *count = 0;
    long n = textops_find_all(text, len, query, flags, NULL, 0, err, err_cap);
    if (n < 0) return NULL;
    TextMatch *ms = n ? malloc((size_t)n * sizeof(TextMatch)) : NULL;
    if (n && !ms) return NULL;
    textops_find_all(text, len, query, flags, ms, n, NULL, 0);
    SB b = {0};
    size_t pos = 0;
    for (long i = 0; i < n; i++) {
        sb_put(&b, text + pos, ms[i].start - pos);
        size_t rl = 0;
        char *rep = textops_expand_replacement(text, len, ms[i], query, replacement,
                                               flags, &rl);
        if (rep) sb_put(&b, rep, rl);
        free(rep);
        pos = ms[i].start + ms[i].len;
    }
    sb_put(&b, text + pos, len - pos);
    free(ms);
    if (count) *count = n;
    return sb_done(&b, out_len);
}
