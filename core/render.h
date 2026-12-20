#ifndef FORGE_RENDER_H
#define FORGE_RENDER_H

#include "buffer.h"
#include "git.h"
#include "ui.h"
#include "theme.h"
#include "config.h"
#include "syntax.h"
#include <stdbool.h>
#include <stdarg.h>

#define GUTTER_WIDTH 5   /* 4 digits + 1 separator space */
#define TIMELINE_HEIGHT 3 /* rows for the git timeline scrubber */
#define BLAME_COL_WIDTH 28 /* width of inline blame annotations */
#define REFS_PANEL_HEIGHT 8 /* height of the Find References bottom panel */

/* ── Diagnostic markers for gutter ──────────────────────────── */
#define DIAG_NONE    0
#define DIAG_ERROR   1
#define DIAG_WARNING 2
#define DIAG_INFO    3
#define DIAG_HINT    4

#define MAX_DIAGNOSTICS 4096

typedef struct {
    int line;          /* 0-indexed */
    int severity;      /* DIAG_ERROR, DIAG_WARNING, etc. */
    char message[256];
} Diagnostic;

struct ForgeBuffer;
struct ForgeWidget {
    char  name[128];
    int   slot;
    int   priority;
    bool  dirty;
    void (*render_cb)(struct ForgeWidget *w, struct ForgeBuffer *buf);
    void (*key_cb)(struct ForgeWidget *w, int key);
};

typedef struct RenderState {
    int   width, height;
    int   viewport_col;      /* zero-based terminal column of this view */
    int   viewport_row;      /* zero-based terminal row of this view    */

    /* Soft wrap: scroll_row is the first logical line shown and wrap_seg
       the first of its visual rows. */
    bool  soft_wrap;
    int   wrap_seg;

    /* Screen row -> (logical line, visual row of that line, byte range),
       rebuilt every frame; used by blame, cursors and mouse mapping. */
    int    *row_line;
    int    *row_seg;
    size_t *row_start, *row_end;
    int     row_map_cap;
    int     text_rows_last;  /* geometry of the last frame */
    int     text_cols_last;
    int     gutter_w_last;
    bool  clear_terminal;    /* full-screen clear on redraw */
    int   scroll_row;
    int   scroll_col;
    bool  full_redraw;       /* force full repaint on next frame  */
    char **front_buffer;     /* what is currently on screen       */
    char **back_buffer;      /* what we want to draw this frame   */
    char  *output_stream;
    int    out_len, out_cap;
    char   status_msg[256];

    /* Theme */
    ForgeTheme *theme;

    /* Diagnostics from LSP */
    Diagnostic diagnostics[MAX_DIAGNOSTICS];
    int        diag_count;

    /* Cursor positions for UI widgets */
    int        cx, cy;

    /* Git state pointer (set by main, read by widgets) */
    GitState  *git;

    /* Config and LSP Client pointers */
    ForgeConfig *cfg;
    struct LSPClient *lsp;

    /* Tab bar state (set by main loop) */
    int  tab_count;
    int  active_tab;
    char tab_names[32][64];  /* basename of each open file */

    /* UI Registry pointer */
    UIRegistry *ui;

    /* Widget registry */
    struct ForgeWidget *widgets[32];
    int widget_count;

    /* Collab: one cursor per other person in the session */
    bool collab_active;
    int  collab_cursor_count;
    struct {
        int  line;                  /* 0-based line                      */
        int  col;                   /* byte column                       */
        bool known;                 /* they have reported a position     */
        bool has_color;
        unsigned char rgb[3];
    } collab_cursors[8];

    /* Multi-cursor */
    int  extra_cx[16];
    int  extra_cy[16];
    int  extra_cursor_count;

    /* Visual selection */
    bool selection_active;
    int  sel_anchor_cx, sel_anchor_cy;
    int  sel_cursor_cx, sel_cursor_cy;

    /* References panel */
    bool refs_panel_visible;

    /* Bracket pair to highlight (line, byte col), when bracket_hl is set */
    bool bracket_hl;
    int  bracket_line[2], bracket_col[2];

    /* Search matches to highlight: sorted byte ranges into the buffer. */
    const struct TextMatch *search_hits;
    long search_hit_count;
    long search_hit_current;

    /* Rows kept free under the text for the find bar; render_frame
       reports the first such row (1-based) in bottom_reserved_row. */
    int  bottom_reserved;
    int  bottom_reserved_row;

    /* Show a REC badge while a keyboard macro is being recorded */
    bool macro_recording;
    /* Segments from plugins and ForgeScript widgets, after the configured fields */
    char   extra_status[8][96];
    int    extra_status_count;

    /* Line ending shown in the status bar */
    bool crlf;

    /* Cached tree-sitter C highlights, refreshed by Buffer identity/revision. */
    uint64_t syntax_buffer_identity;
    uint64_t syntax_buffer_revision;
    bool syntax_ready;            /* tree matches syntax_buffer_revision */
    bool syntax_pending;          /* first parse still running: redraw soon */
    uint8_t *syntax_tokens;       /* whole-buffer array, filled one window at a time */
    size_t syntax_token_len;
    size_t syntax_win_start, syntax_win_end;
} RenderState;

void ui_register_builtins(UIRegistry *ui);

void render_init      (RenderState *r, int width, int height);
void render_free      (RenderState *r);
void render_resize    (RenderState *r, int width, int height);
void render_sanitize_text(char *s);
void render_set_status(RenderState *r, const char *fmt, ...);
void render_set_theme (RenderState *r, ForgeTheme *theme);

void render_frame     (RenderState *r, Buffer *b, UIRegistry *ui, int cx, int cy);

/* Git timeline strip (3 rows) at screen row/col, `width` columns wide. */
void render_timeline_at(RenderState *r, int row, int col, int width);

/* Text rows drawn in the last frame. */
int  render_text_rows(const RenderState *r);
/* Screen position (1-based terminal row/col) of a buffer position, using
   the last frame's layout; false when it is not on screen. */
/* Scroll to keep (cx,cy) visible and build the screen-row map, without
   drawing; render_frame calls it first. Returns whether the bottom
   reserve (find bar) fits. */
bool render_prepare_view(RenderState *r, Buffer *b, UIRegistry *ui, int cx, int cy);
bool render_pos_to_screen(const RenderState *r, Buffer *b, int line, int byte_col,
                          int *srow, int *scol);
/* Buffer position under a terminal cell; false outside the text area. */
bool render_screen_to_pos(const RenderState *r, Buffer *b, int srow, int scol,
                          int *line, int *byte_col);
/* Soft wrap: move by `delta` visual rows keeping *goal_col (set it to -1
   to start from the cursor). Returns false when not wrapping. */
bool render_visual_move(const RenderState *r, Buffer *b, int *line, int *byte_col,
                        int delta, int *goal_col);

/* Diagnostic management */
void render_clear_diagnostics(RenderState *r);
void render_add_diagnostic(RenderState *r, int line, int severity,
                           const char *msg);
int  render_get_diag_severity(RenderState *r, int line);

/* Widget functions */
void render_register_widget(RenderState *r, struct ForgeWidget *w);
void render_mark_dirty(RenderState *r, int start_row, int num_rows);

#endif
