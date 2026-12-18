#ifndef FORGE_TEXTOPS_H
#define FORGE_TEXTOPS_H

/* Pure text transformations used by editor commands. Nothing here touches
   editor state, so every operation is unit tested in isolation. Unless
   stated otherwise, returned strings are malloc'd and NUL-terminated. */

#include "lang.h"
#include <stdbool.h>
#include <stddef.h>

/* ── Indentation ─────────────────────────────────────────────── */

/* Leading whitespace of a line, in bytes. */
size_t textops_indent_bytes(const char *line, size_t len);
/* Leading whitespace measured in columns (tabs expand to tab_width). */
int    textops_indent_cols(const char *line, size_t len, int tab_width);
/* Whitespace string worth `cols` columns. */
char  *textops_make_indent(int cols, int tab_width, bool spaces);

typedef struct {
    char  *text;        /* what to insert at the cursor (starts with '\n') */
    size_t len;
    size_t cursor;      /* where the cursor goes, as an offset into text   */
} TextInsert;

/* Smart Enter at byte `cx` of `line`: keep the indent, add a level after an
   opening bracket (or ':' for Python/YAML), and split "{|}" pairs onto
   their own lines. `trim_before` reports how many whitespace bytes just
   left of the cursor should be deleted first (trailing spaces). */
TextInsert textops_smart_newline(const char *line, size_t len, size_t cx,
                                 const LangInfo *lang, int tab_width,
                                 bool spaces, size_t *trim_before);

/* Typing a closer (`}` `)` `]`) on a whitespace-only line: the indent that
   line should have instead (columns), or -1 to leave it alone. `above`
   is the nearest non-blank line before it. */
int    textops_closer_indent(const char *line, size_t len, const char *above,
                             size_t above_len, int tab_width);

/* Indent or dedent every line of `text` (whole lines) by one level. Blank
   lines are left alone when indenting. */
char  *textops_shift_lines(const char *text, size_t len, bool dedent,
                           int tab_width, bool spaces, size_t *out_len);

/* ── Comments ────────────────────────────────────────────────── */

/* Toggle line comments on whole lines. If every non-blank line is
   commented they are uncommented, otherwise all get the token, aligned at
   the smallest indent. Languages without a line comment use the block
   pair around each line. Returns NULL if the language has no comments. */
char  *textops_toggle_comment(const char *text, size_t len, const LangInfo *lang,
                              size_t *out_len);

/* ── Lines ───────────────────────────────────────────────────── */

/* Swap the line block [first,last] (0-based, inclusive) with the line
   above (up) or below. Returns NULL if it cannot move. */
char  *textops_move_lines(const char *text, size_t len, int first, int last,
                          bool up, size_t *out_len);

/* ── Brackets ────────────────────────────────────────────────── */

/* Offset of the bracket matching the one at (or just before) `offset`,
   skipping brackets inside quotes on the way. Returns -1 if none.
   *at receives the bracket that was matched from. */
long   textops_match_bracket(const char *text, size_t len, size_t offset, long *at);

/* ── Line endings and whitespace ─────────────────────────────── */

/* True when the first line ending is CRLF. */
bool   textops_detect_crlf(const char *text, size_t len);
/* Turn CRLF into LF (lone CRs stay). */
char  *textops_crlf_to_lf(const char *text, size_t len, size_t *out_len);
/* Remove spaces/tabs before every line end (and at EOF). */
char  *textops_trim_trailing_ws(const char *text, size_t len, size_t *out_len);
/* Append '\n' if the text is non-empty and does not end with one. */
char  *textops_ensure_final_newline(const char *text, size_t len, size_t *out_len);

/* ── Search ──────────────────────────────────────────────────── */

#define TEXTOPS_CASE      1   /* case sensitive          */
#define TEXTOPS_WORD      2   /* whole word only         */
#define TEXTOPS_REGEX     4   /* POSIX extended regex    */

typedef struct TextMatch {
    size_t start, len;
} TextMatch;

/* All non-overlapping matches of `query` in text, in order. Returns the
   number found (may exceed max; only max are stored). Returns -1 for an
   invalid regex (error text in err). Empty queries match nothing. */
long   textops_find_all(const char *text, size_t len, const char *query,
                        int flags, TextMatch *out, long max,
                        char *err, size_t err_cap);

/* Replacement text for one match: for regex searches "\0".."\9" and "&"
   refer to groups (computed by re-running the regex on the match). */
char  *textops_expand_replacement(const char *text, size_t len, TextMatch m,
                                  const char *query, const char *replacement,
                                  int flags, size_t *out_len);

/* Replace every match; *count receives how many. */
char  *textops_replace_all(const char *text, size_t len, const char *query,
                           const char *replacement, int flags, size_t *out_len,
                           long *count, char *err, size_t err_cap);

#endif
