#include "syntax.h"

#ifdef HAS_TREE_SITTER_C
#include <tree_sitter/api.h>
#include <tree_sitter/tree-sitter-c.h>
#include <string.h>

static const char *const c_highlight_query =
    "(comment) @comment\n"
    "(string_literal) @string\n"
    "(system_lib_string) @string\n"
    "(char_literal) @string\n"
    "(number_literal) @number\n"
    "(primitive_type) @type\n"
    "(type_identifier) @type\n"
    "(preproc_include) @preproc\n"
    "(preproc_def) @preproc\n"
    "(call_expression function: (identifier) @function)\n"
    "(function_declarator declarator: (identifier) @function)\n";

static uint8_t token_kind(const char *name, uint32_t len) {
    if (len == 7 && memcmp(name, "comment", 7) == 0)
        return SYNTAX_TOKEN_COMMENT;
    if (len == 6 && memcmp(name, "string", 6) == 0)
        return SYNTAX_TOKEN_STRING;
    if (len == 6 && memcmp(name, "number", 6) == 0)
        return SYNTAX_TOKEN_NUMBER;
    if (len == 4 && memcmp(name, "type", 4) == 0)
        return SYNTAX_TOKEN_TYPE;
    if (len == 6 && memcmp(name, "preproc", 6) == 0)
        return SYNTAX_TOKEN_PREPROC;
    if (len == 8 && memcmp(name, "function", 8) == 0)
        return SYNTAX_TOKEN_FUNCTION;
    return SYNTAX_TOKEN_NORMAL;
}

bool syntax_highlight_c(const char *source, size_t len, uint8_t *tokens) {
    if ((!source && len) || (!tokens && len) || len > UINT32_MAX)
        return false;
    if (len) memset(tokens, SYNTAX_TOKEN_NORMAL, len);
    if (!len) return true;

    TSParser *parser = ts_parser_new();
    if (!parser) return false;
    if (!ts_parser_set_language(parser, tree_sitter_c())) {
        ts_parser_delete(parser);
        return false;
    }

    TSTree *tree = ts_parser_parse_string(parser, NULL, source, (uint32_t)len);
    if (!tree) {
        ts_parser_delete(parser);
        return false;
    }

    uint32_t error_offset = 0;
    TSQueryError error_type = TSQueryErrorNone;
    TSQuery *query = ts_query_new(tree_sitter_c(), c_highlight_query,
                                  (uint32_t)strlen(c_highlight_query),
                                  &error_offset, &error_type);
    if (!query) {
        (void)error_offset;
        (void)error_type;
        ts_tree_delete(tree);
        ts_parser_delete(parser);
        return false;
    }

    TSQueryCursor *cursor = ts_query_cursor_new();
    if (!cursor) {
        ts_query_delete(query);
        ts_tree_delete(tree);
        ts_parser_delete(parser);
        return false;
    }
    ts_query_cursor_exec(cursor, query, ts_tree_root_node(tree));
    TSQueryMatch match;
    while (ts_query_cursor_next_match(cursor, &match)) {
        for (uint32_t i = 0; i < match.capture_count; i++) {
            TSQueryCapture capture = match.captures[i];
            uint32_t name_len = 0;
            const char *name = ts_query_capture_name_for_id(
                query, capture.index, &name_len);
            uint8_t kind = token_kind(name, name_len);
            uint32_t start = ts_node_start_byte(capture.node);
            uint32_t end = ts_node_end_byte(capture.node);
            if (kind != SYNTAX_TOKEN_NORMAL && end <= len && start <= end)
                memset(tokens + start, kind, end - start);
        }
    }

    ts_query_cursor_delete(cursor);
    ts_query_delete(query);
    ts_tree_delete(tree);
    ts_parser_delete(parser);
    return true;
}


/* ── Incremental documents ───────────────────────────────────── */

#include <stdlib.h>
#include <time.h>

#define SYNTAX_DOCS 8

typedef struct {
    uint64_t  id;            /* buffer identity; 0 = free slot            */
    uint64_t  use;           /* LRU stamp                                  */
    uint64_t  rev;           /* revision that `text` and `tree` describe   */
    char     *text;
    size_t    len;
    TSParser *parser;
    TSTree   *tree;          /* describes `text`; NULL before the first parse */
    /* a parse in flight over newer text */
    bool      parsing;
    bool      resuming;      /* a slice was cut short: continue, don't restart */
    uint64_t  next_rev;
    char     *next_text;
    size_t    next_len;
    TSTree   *old_copy;      /* `tree` with the edit applied (parse input) */
    bool      failed;
    uint64_t  failed_rev;
} SyntaxDoc;

static SyntaxDoc g_docs[SYNTAX_DOCS];
static uint64_t g_use_clock;
static TSQuery *g_query;

static void doc_reset_parse(SyntaxDoc *d) {
    if (d->parsing && d->parser) ts_parser_reset(d->parser);
    if (d->old_copy) ts_tree_delete(d->old_copy);
    free(d->next_text);
    d->old_copy = NULL;
    d->next_text = NULL;
    d->next_len = 0;
    d->parsing = false;
    d->resuming = false;
}

static void doc_free(SyntaxDoc *d) {
    doc_reset_parse(d);
    if (d->tree) ts_tree_delete(d->tree);
    if (d->parser) ts_parser_delete(d->parser);
    free(d->text);
    memset(d, 0, sizeof(*d));
}

static SyntaxDoc *doc_find(uint64_t id, bool create) {
    SyntaxDoc *free_slot = NULL, *oldest = &g_docs[0];
    for (int i = 0; i < SYNTAX_DOCS; i++) {
        SyntaxDoc *d = &g_docs[i];
        if (d->id == id) { d->use = ++g_use_clock; return d; }
        if (d->id == 0 && !free_slot) free_slot = d;
        if (d->use < oldest->use) oldest = d;
    }
    if (!create) return NULL;
    SyntaxDoc *d = free_slot;
    if (!d) { d = oldest; doc_free(d); }
    memset(d, 0, sizeof(*d));
    d->id = id;
    d->use = ++g_use_clock;
    return d;
}

static TSPoint point_advance(TSPoint p, const char *text, size_t from, size_t to) {
    for (size_t i = from; i < to; i++) {
        if (text[i] == '\n') { p.row++; p.column = 0; }
        else p.column++;
    }
    return p;
}

/* The one edit that turns old text into new text: they share a prefix and a
   suffix, and everything between is replaced. Correct for any sequence of
   buffer changes (typing, undo, paste, remote edits, reload). */
static void diff_edit(const char *old_t, size_t old_len, const char *new_t,
                      size_t new_len, TSInputEdit *e) {
    size_t max = old_len < new_len ? old_len : new_len;
    size_t pre = 0;
    while (pre < max && old_t[pre] == new_t[pre]) pre++;
    size_t suf = 0;
    while (suf < max - pre && old_t[old_len - 1 - suf] == new_t[new_len - 1 - suf]) suf++;
    TSPoint zero = {0, 0};
    TSPoint start = point_advance(zero, old_t, 0, pre);
    e->start_byte = (uint32_t)pre;
    e->old_end_byte = (uint32_t)(old_len - suf);
    e->new_end_byte = (uint32_t)(new_len - suf);
    e->start_point = start;
    e->old_end_point = point_advance(start, old_t, pre, old_len - suf);
    e->new_end_point = point_advance(start, new_t, pre, new_len - suf);
}

typedef struct { const char *text; size_t len; } TextSrc;

static const char *text_read(void *payload, uint32_t byte, TSPoint pos, uint32_t *n) {
    (void)pos;
    const TextSrc *s = payload;
    if (byte >= s->len) { *n = 0; return ""; }
    *n = (uint32_t)(s->len - byte);
    return s->text + byte;
}

typedef struct { struct timespec deadline; bool limited; bool cancelled; } Budget;

static bool progress_cb(TSParseState *st) {
    Budget *b = st->payload;
    if (!b->limited) return false;
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    if (now.tv_sec > b->deadline.tv_sec ||
        (now.tv_sec == b->deadline.tv_sec && now.tv_nsec >= b->deadline.tv_nsec)) {
        b->cancelled = true;
        return true;
    }
    return false;
}

SyntaxStatus syntax_c_state(uint64_t id, uint64_t revision) {
    SyntaxDoc *d = doc_find(id, false);
    if (!d) return SYNTAX_STALE;
    if (d->failed && d->failed_rev == revision) return SYNTAX_UNAVAILABLE;
    if (d->parsing && d->next_rev == revision) return SYNTAX_PENDING;
    if (d->tree && !d->parsing && d->rev == revision) return SYNTAX_READY;
    return SYNTAX_STALE;
}

SyntaxStatus syntax_c_sync(uint64_t id, uint64_t revision, const char *text,
                           size_t len, int budget_us) {
    if (len > UINT32_MAX) return SYNTAX_UNAVAILABLE;
    SyntaxDoc *d = doc_find(id, true);
    SyntaxStatus st = syntax_c_state(id, revision);
    if (st == SYNTAX_READY || st == SYNTAX_UNAVAILABLE) return st;

    if (st == SYNTAX_STALE) {
        if (!text) return SYNTAX_UNAVAILABLE;
        doc_reset_parse(d);            /* abandon a parse of older text */
        if (!d->parser) {
            d->parser = ts_parser_new();
            if (!d->parser || !ts_parser_set_language(d->parser, tree_sitter_c())) {
                d->failed = true; d->failed_rev = revision;
                return SYNTAX_UNAVAILABLE;
            }
        }
        if (d->tree && d->len == len && d->text && memcmp(d->text, text, len) == 0) {
            d->rev = revision;         /* same text, new revision */
            return SYNTAX_READY;
        }
        d->next_text = malloc(len ? len : 1);
        if (!d->next_text) return SYNTAX_UNAVAILABLE;
        memcpy(d->next_text, text, len);
        d->next_len = len;
        d->next_rev = revision;
        if (d->tree) {
            TSInputEdit e;
            diff_edit(d->text, d->len, d->next_text, d->next_len, &e);
            d->old_copy = ts_tree_copy(d->tree);
            if (d->old_copy) ts_tree_edit(d->old_copy, &e);
        }
        d->parsing = true;
    }

    /* Only a first parse is cut into slices. Resuming a cancelled parse that
       reuses an old tree gives a different tree than a fresh parse (seen with
       tree-sitter 0.26), and an incremental parse is small anyway. */
    Budget budget = {.limited = budget_us >= 0 && !d->old_copy};
    if (budget.limited) {
        clock_gettime(CLOCK_MONOTONIC, &budget.deadline);
        long ns = (long)budget_us * 1000L + budget.deadline.tv_nsec;
        budget.deadline.tv_sec += ns / 1000000000L;
        budget.deadline.tv_nsec = ns % 1000000000L;
    }
    TextSrc src = {d->next_text, d->next_len};
    TSInput in = {.payload = &src, .read = text_read,
                  .encoding = TSInputEncodingUTF8, .decode = NULL};
    TSParseOptions opts = {.payload = &budget, .progress_callback = progress_cb};
    TSTree *tree = ts_parser_parse_with_options(d->parser, d->resuming ? NULL : d->old_copy,
                                                in, opts);
    if (!tree) {
        if (budget.cancelled) { d->resuming = true; return SYNTAX_PENDING; }  /* resumes next call */
        doc_reset_parse(d);
        d->failed = true; d->failed_rev = revision;
        return SYNTAX_UNAVAILABLE;
    }
    if (d->tree) ts_tree_delete(d->tree);
    d->tree = tree;
    free(d->text);
    d->text = d->next_text;
    d->len = d->next_len;
    d->rev = d->next_rev;
    d->next_text = NULL;
    d->next_len = 0;
    if (d->old_copy) ts_tree_delete(d->old_copy);
    d->old_copy = NULL;
    d->parsing = false;
    d->resuming = false;
    return SYNTAX_READY;
}

bool syntax_c_tokens(uint64_t id, size_t start, size_t end, uint8_t *tokens) {
    SyntaxDoc *d = doc_find(id, false);
    if (!d || !d->tree || d->parsing || !tokens) return false;
    if (end > d->len) end = d->len;
    if (start >= end) return true;
    if (!g_query) {
        uint32_t eo = 0;
        TSQueryError et = TSQueryErrorNone;
        g_query = ts_query_new(tree_sitter_c(), c_highlight_query,
                               (uint32_t)strlen(c_highlight_query), &eo, &et);
        if (!g_query) return false;
    }
    TSQueryCursor *cursor = ts_query_cursor_new();
    if (!cursor) return false;
    ts_query_cursor_set_byte_range(cursor, (uint32_t)start, (uint32_t)end);
    ts_query_cursor_exec(cursor, g_query, ts_tree_root_node(d->tree));
    TSQueryMatch match;
    while (ts_query_cursor_next_match(cursor, &match)) {
        for (uint32_t i = 0; i < match.capture_count; i++) {
            TSQueryCapture cap = match.captures[i];
            uint32_t name_len = 0;
            const char *name = ts_query_capture_name_for_id(g_query, cap.index, &name_len);
            uint8_t kind = token_kind(name, name_len);
            size_t s = ts_node_start_byte(cap.node), e = ts_node_end_byte(cap.node);
            if (s < start) s = start;
            if (e > end) e = end;
            if (kind != SYNTAX_TOKEN_NORMAL && s < e) memset(tokens + s, kind, e - s);
        }
    }
    ts_query_cursor_delete(cursor);
    return true;
}

#else
bool syntax_highlight_c(const char *source, size_t len, uint8_t *tokens) {
    (void)source;
    (void)len;
    (void)tokens;
    return false;
}
SyntaxStatus syntax_c_state(uint64_t id, uint64_t revision) {
    (void)id;
    (void)revision;
    return SYNTAX_UNAVAILABLE;
}
SyntaxStatus syntax_c_sync(uint64_t id, uint64_t revision, const char *text,
                           size_t len, int budget_us) {
    (void)id; (void)revision; (void)text; (void)len; (void)budget_us;
    return SYNTAX_UNAVAILABLE;
}
bool syntax_c_tokens(uint64_t id, size_t start, size_t end, uint8_t *tokens) {
    (void)id; (void)start; (void)end; (void)tokens;
    return false;
}
#endif
