#ifndef FORGE_PALETTE_H
#define FORGE_PALETTE_H

#include "theme.h"
#include <stdbool.h>

#define PALETTE_MAX_COMMANDS  192
#define PALETTE_MAX_FILES     512
#define PALETTE_MAX_INPUT     256
#define PALETTE_MAX_VISIBLE   12

/* ── Command callback ───────────────────────────────────────── */

typedef void (*PaletteAction)(void *ctx);

typedef struct {
    char           name[128];
    char           description[128];
    char           shortcut[32];
    PaletteAction  action;
    void          *ctx;
} PaletteCommand;

/* ── File entry (for fuzzy finder) ──────────────────────────── */

typedef struct {
    char path[512];       /* relative path */
    char basename[128];   /* filename only */
} PaletteFile;

/* ── Palette mode ───────────────────────────────────────────── */

typedef enum {
    PALETTE_COMMANDS,     /* default: search commands */
    PALETTE_FILES,        /* file finder mode (> prefix) */
    PALETTE_GOTO_LINE,    /* go to line (: prefix) */
    PALETTE_PICK          /* a list supplied by the editor (@ symbols, code actions) */
} PaletteMode;

#define PALETTE_MAX_PICK 512

typedef struct {
    char label[160];
    char detail[96];
} PalettePickItem;

/* Called with the index (into the order items were added) of the item the
   user accepted. */
typedef void (*PalettePickFn)(int index, void *ctx);

/* ── Palette state ──────────────────────────────────────────── */

typedef struct {
    bool          visible;
    PaletteMode   mode;

    /* Input */
    char          input[PALETTE_MAX_INPUT];
    int           input_len;
    int           cursor;

    /* Commands */
    PaletteCommand commands[PALETTE_MAX_COMMANDS];
    int            command_count;

    /* Files (lazily populated) */
    PaletteFile   files[PALETTE_MAX_FILES];
    int           file_count;
    bool          files_loaded;

    /* Filtered results (indices) */
    int           filtered[PALETTE_MAX_FILES]; /* max of files or commands */
    int           filtered_count;
    int           selected;

    /* Result (set when user accepts) */
    bool          accepted;
    int           result_index;    /* index into filtered[] */
    int           goto_line;       /* for GOTO_LINE mode */
    char          result_path[512]; /* for FILES mode */

    /* Scroll state (reset on each open) */
    int           scroll_offset;

    /* Pick lists */
    PalettePickItem pick_items[PALETTE_MAX_PICK];
    int             pick_count;
    char            pick_title[64];
    char            pick_empty[96];   /* shown while there are no items */
    PalettePickFn   pick_fn;
    void           *pick_ctx;
    bool            pick_loading;     /* items are still on their way */
    bool            wants_symbols;    /* '@' typed: the editor should fill the list */
    bool            wants_workspace_symbols; /* '#' typed: the editor searches the project */
    bool            pick_server_query; /* the editor filters (asks a server) as you type */
} PaletteState;

/* ── API ────────────────────────────────────────────────────── */

void palette_init(PaletteState *ps);

/* Register a command */
void palette_add_command(PaletteState *ps, const char *name,
                         const char *desc, const char *shortcut,
                         PaletteAction action, void *ctx);

/* Open/close */
void palette_show(PaletteState *ps);
void palette_hide(PaletteState *ps);

/* Handle keypress; returns true if consumed */
bool palette_handle_key(PaletteState *ps, int key);

/* Open a pick list. Add items with palette_pick_add, then palette_pick_done.
   `empty` is shown while the list is empty (e.g. "Waiting for the language server"). */
void palette_open_pick(PaletteState *ps, const char *title, const char *empty,
                       PalettePickFn fn, void *ctx);
void palette_pick_add(PaletteState *ps, const char *label, const char *detail);
void palette_pick_done(PaletteState *ps);
/* Empty the pick list (keeping what was typed) before new items arrive. */
void palette_pick_reset(PaletteState *ps, const char *empty);

/* Render overlay */
void palette_render(PaletteState *ps, ForgeTheme *theme,
                    int term_width, int term_height);

/* Scan directory for files (for fuzzy finder) */
void palette_scan_files(PaletteState *ps, const char *root_dir);

#endif
