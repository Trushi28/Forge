#ifndef FORGE_FINDBAR_H
#define FORGE_FINDBAR_H

/* Inline find / replace bar.

     ┌ Find    │ query▏                 │ 3 of 12 │ Aa  ab  .* │
     └ Replace │ replacement            │ ↵ replace · Alt+A all │

   The bar owns its text fields, option toggles and the list of matches;
   the editor feeds it buffer text (findbar_search) and performs edits for
   the actions it returns. Nothing here touches the buffer, so it is
   unit tested directly. */

#include "textops.h"
#include "theme.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define FINDBAR_FIELD_MAX 512
#define FINDBAR_MAX_MATCHES 100000

typedef enum {
    FB_NONE = 0,       /* consumed, nothing for the editor to do        */
    FB_QUERY_CHANGED,  /* re-search and jump to the nearest match       */
    FB_NEXT,           /* go to next match                              */
    FB_PREV,           /* go to previous match                          */
    FB_REPLACE,        /* replace the current match, then go to next    */
    FB_REPLACE_ALL,
    FB_CLOSE,          /* Esc: close, keep cursor at the match          */
    FB_PASS,           /* not a bar key: let the editor handle it       */
} FindBarAction;

typedef struct {
    bool open;
    bool show_replace;
    int  focus;                    /* 0 = find, 1 = replace            */
    char find[FINDBAR_FIELD_MAX];
    int  find_len, find_cur;
    char repl[FINDBAR_FIELD_MAX];
    int  repl_len, repl_cur;
    int  flags;                    /* TEXTOPS_CASE | _WORD | _REGEX    */
    bool select_all;               /* query shown selected: typing replaces it */

    /* Matches for the current text (byte offsets). */
    TextMatch *matches;
    long  count;                   /* total found (may exceed stored)  */
    long  stored;
    long  current;                 /* -1 when none                     */
    char  error[128];              /* regex error, shown in the bar    */

    /* Cache key: the search is only redone when one of these changes. */
    uint64_t key_identity, key_revision;
    int      key_flags;
    char     key_query[FINDBAR_FIELD_MAX];
    bool     key_valid;
} FindBar;

void findbar_free(FindBar *fb);

/* Open the bar (replace row too if `replace`). `seed` (the selection or
   word under the cursor) pre-fills the query when it is non-empty. */
void findbar_open(FindBar *fb, bool replace, const char *seed);
void findbar_close(FindBar *fb);

FindBarAction findbar_handle_key(FindBar *fb, int key);

/* Recompute matches if text/query/options changed. Returns true when the
   match list was rebuilt. */
bool findbar_search(FindBar *fb, const char *text, size_t len,
                    uint64_t identity, uint64_t revision);

/* True when findbar_search would redo the search (lets the caller skip
   reading the buffer text). */
bool findbar_stale(const FindBar *fb, uint64_t identity, uint64_t revision);

/* Index of the first match starting at or after `offset` (wrapping), or
   -1 when there are none. */
long findbar_nearest(const FindBar *fb, size_t offset);

/* "3 of 12", "No results", "12 matches", or the regex error. */
void findbar_count_text(const FindBar *fb, char *out, size_t cap);

/* Rows the bar needs (0 when closed). */
int  findbar_height(const FindBar *fb);

/* Draw the bar with its top at screen row `row` (1-based), starting at
   column `col` (1-based) and `width` wide. Leaves the terminal cursor in
   the focused field. */
void findbar_render(const FindBar *fb, const ForgeTheme *t, int row, int col,
                    int width);

#endif
