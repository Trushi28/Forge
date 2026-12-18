#ifndef FORGE_LOCLIST_H
#define FORGE_LOCLIST_H

/* A list of file locations shown in a bottom panel: project search
   results, diagnostics, and anything else that is "path:line:col text".
   The editor owns opening files; this module stores, parses, runs the
   search tool and draws. */

#include "theme.h"
#include <stdbool.h>
#include <stddef.h>

#define LOCLIST_HEIGHT 10        /* rows, including the header */
#define LOCLIST_MAX_ITEMS 5000

typedef struct {
    char *path;     /* as reported (relative to root, or absolute) */
    int   line;     /* 1-based */
    int   col;      /* 1-based, 0 when unknown */
    char *text;     /* the line / message, control characters removed */
} LocItem;

typedef struct {
    bool     visible;
    bool     focused;
    char     title[160];
    char     root[1024];         /* paths are relative to this */
    LocItem *items;
    int      count, cap;
    int      selected, scroll;
    bool     truncated;
} LocList;

typedef enum {
    LL_NONE = 0,  /* consumed */
    LL_OPEN,      /* open items[selected] */
    LL_CLOSE,
    LL_UNFOCUS,   /* give the keyboard back to the editor */
    LL_PASS,      /* not handled */
} LocListAction;

void loclist_clear(LocList *ll);
void loclist_free(LocList *ll);
bool loclist_add(LocList *ll, const char *path, int line, int col, const char *text);

/* Parse one line of `rg --vimgrep` (path:line:col:text) or `grep -n`
   (path:line:text) output. Returns false when it does not look like one. */
bool loclist_parse_grep_line(const char *s, char **path, int *line, int *col,
                             const char **text);

/* Run a project search for `pattern` below `root` (ripgrep when it is
   installed, otherwise grep -rnI). `regex` selects regex vs fixed-string,
   `case_sensitive` disables smart case. Fills the list and returns the
   number of results, or -1 when no tool could be run (message in err). */
int  loclist_search(LocList *ll, const char *root, const char *pattern,
                    bool regex, bool case_sensitive, int timeout_ms,
                    char *err, size_t err_cap);

LocListAction loclist_handle_key(LocList *ll, int key);

/* Move the selection by delta (wrapping); returns false if empty. */
bool loclist_step(LocList *ll, int delta);

/* Draw at screen row `row` (1-based), `height` rows, columns [col, col+width). */
void loclist_render(LocList *ll, const ForgeTheme *t, int row, int col,
                    int width, int height);

#endif
