#include "render.h"
#include "textops.h"
#include "wrap.h"
#include "utf8.h"
#include "buffer.h"
#include "theme.h"
#include "ui.h"
#include "lsp.h"
#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* ══════════════════════════════════════════════════════════════
   Output stream — batches all ANSI output into one write()
   ══════════════════════════════════════════════════════════════ */

static void stream_grow(RenderState *r, int need) {
    if (r->out_len + need <= r->out_cap) return;
    r->out_cap = (r->out_len + need) * 2 + 1024;
    r->output_stream = realloc(r->output_stream, r->out_cap);
}

static void stream_append(RenderState *r, const char *s, int len) {
    stream_grow(r, len);
    memcpy(r->output_stream + r->out_len, s, len);
    r->out_len += len;
}

static void stream_str(RenderState *r, const char *s) {
    stream_append(r, s, (int)strlen(s));
}

static void stream_printf(RenderState *r, const char *fmt, ...) {
    char tmp[256];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(tmp, sizeof(tmp), fmt, ap);
    va_end(ap);
    if (n > 0) stream_append(r, tmp, n < (int)sizeof(tmp) ? n : (int)sizeof(tmp) - 1);
}

/* Emit truecolor foreground */
static void stream_fg(RenderState *r, ThemeColor c) {
    stream_printf(r, "\x1b[38;2;%u;%u;%um", c.r, c.g, c.b);
}

/* Emit truecolor background */
static void stream_bg(RenderState *r, ThemeColor c) {
    stream_printf(r, "\x1b[48;2;%u;%u;%um", c.r, c.g, c.b);
}

/* ══════════════════════════════════════════════════════════════
   Cell buffer helpers
   ══════════════════════════════════════════════════════════════ */

static void alloc_cell_bufs(RenderState *r) {
    r->front_buffer = malloc(r->height * sizeof(char *));
    r->back_buffer  = malloc(r->height * sizeof(char *));
    for (int i = 0; i < r->height; i++) {
        r->front_buffer[i] = malloc(r->width + 1);
        r->back_buffer[i]  = malloc(r->width + 1);
        memset(r->front_buffer[i], 0,   r->width + 1);
        memset(r->back_buffer[i],  ' ', r->width);
        r->back_buffer[i][r->width] = '\0';
    }
}

static void free_cell_bufs(RenderState *r) {
    for (int i = 0; i < r->height; i++) {
        free(r->front_buffer[i]);
        free(r->back_buffer[i]);
    }
    free(r->front_buffer);
    free(r->back_buffer);
}

/* ── Lifecycle ───────────────────────────────────────────────*/

void render_init(RenderState *r, int width, int height) {
    /* Start from zero: the row map, cfg/lsp pointers and every newer field
       must not inherit stack garbage (render_free frees the row map). */
    memset(r, 0, sizeof(*r));
    r->width         = width;
    r->height        = height;
    r->viewport_col  = 0;
    r->clear_terminal = true;
    r->scroll_row    = 0;
    r->scroll_col    = 0;
    r->out_cap       = 65536;
    r->out_len       = 0;
    r->output_stream = malloc(r->out_cap);
    r->status_msg[0] = '\0';
    r->full_redraw   = true;
    r->theme         = NULL;
    r->git           = NULL;
    r->diag_count    = 0;
    r->ui            = NULL;
    r->widget_count  = 0;
    memset(r->widgets, 0, sizeof(r->widgets));
    r->collab_active = false;
    r->collab_cursor_count = 0;
    r->extra_cursor_count = 0;
    memset(r->extra_cx, 0, sizeof(r->extra_cx));
    memset(r->extra_cy, 0, sizeof(r->extra_cy));
    r->syntax_buffer_identity = 0;
    r->syntax_buffer_revision = 0;
    r->syntax_ready = false;
    r->syntax_pending = false;
    r->syntax_win_start = r->syntax_win_end = 0;
    r->syntax_tokens = NULL;
    r->syntax_token_len = 0;
    alloc_cell_bufs(r);
}

void render_free(RenderState *r) {
    free(r->row_line); free(r->row_seg); free(r->row_start); free(r->row_end);
    r->row_line = NULL; r->row_seg = NULL; r->row_start = r->row_end = NULL;
    r->row_map_cap = 0;
    free_cell_bufs(r);
    free(r->output_stream);
    free(r->syntax_tokens);
    r->syntax_tokens = NULL;
    r->syntax_token_len = 0;
}

void render_resize(RenderState *r, int width, int height) {
    free_cell_bufs(r);
    free(r->output_stream);
    r->width         = width;
    r->height        = height;
    r->out_cap       = 65536;
    r->out_len       = 0;
    r->output_stream = malloc(r->out_cap);
    r->full_redraw   = true;
    alloc_cell_bufs(r);
}

void render_set_status(RenderState *r, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(r->status_msg, sizeof(r->status_msg), fmt, ap);
    va_end(ap);
    render_sanitize_text(r->status_msg);
}

/* Messages often carry text from files, peers and plugins: never let it
   reach the terminal as control codes (C0, DEL, or UTF-8 encoded C1). */
void render_sanitize_text(char *s) {
    for (unsigned char *p = (unsigned char *)s; *p; p++) {
        if (*p < 0x20 || *p == 0x7f) *p = ' ';
        else if (*p == 0xc2 && p[1] >= 0x80 && p[1] <= 0x9f) { p[0] = ' '; p[1] = ' '; p++; }
    }
}

void render_set_theme(RenderState *r, ForgeTheme *theme) {
    r->theme = theme;
    r->full_redraw = true;
}

/* ── Diagnostics ─────────────────────────────────────────────*/

void render_clear_diagnostics(RenderState *r) {
    r->diag_count = 0;
}

void render_add_diagnostic(RenderState *r, int line, int severity,
                           const char *msg) {
    if (r->diag_count >= MAX_DIAGNOSTICS) return;
    Diagnostic *d = &r->diagnostics[r->diag_count++];
    d->line     = line;
    d->severity = severity;
    strncpy(d->message, msg, sizeof(d->message) - 1);
    d->message[sizeof(d->message) - 1] = '\0';
}

int render_get_diag_severity(RenderState *r, int line) {
    int worst = DIAG_NONE;
    for (int i = 0; i < r->diag_count; i++) {
        if (r->diagnostics[i].line == line) {
            if (r->diagnostics[i].severity < worst || worst == DIAG_NONE)
                worst = r->diagnostics[i].severity;
        }
    }
    return worst;
}

/* ── Scroll adjustment ───────────────────────────────────────*/

static int line_display_col(Buffer *b, int line_no, int byte_col) {
    if (byte_col < 0) byte_col = 0;
    char *line = buffer_get_line(b, line_no);
    if (!line) return byte_col;
    int col = (int)utf8_display_col(line, strlen(line), (size_t)byte_col);
    free(line);
    return col;
}

static const char *visible_glyph(const char *src, size_t src_len, uint32_t cp,
                                 char replacement[4], size_t *out_len) {
    if (cp < 0x20 || (cp >= 0x7f && cp <= 0x9f) ||
        (cp == 0xfffd && src_len == 1)) {
        *out_len = utf8_encode(0xfffd, replacement);
        return replacement;
    }
    *out_len = src_len;
    return src;
}

static int gutter_width(const RenderState *r, const UIRegistry *ui) {
    (void)r;
    return ui->slots[SLOT_GUTTER].visible ? ui->slots[SLOT_GUTTER].width : GUTTER_WIDTH;
}

/* Columns available for text (after gutter and the diagnostic column). */
static int text_columns(const RenderState *r, const UIRegistry *ui) {
    int c = r->width - gutter_width(r, ui) - 1;
    return c < 1 ? 1 : c;
}

/* Visual rows of a logical line (1 when not wrapping). */
static int line_rows(const RenderState *r, Buffer *b, int line, int cols) {
    if (!r->soft_wrap) return 1;
    char *t = buffer_get_line(b, line);
    if (!t) return 1;
    int n = wrap_line(t, strlen(t), cols, NULL, 0);
    free(t);
    return n;
}

static void cursor_visual(Buffer *b, int cols, int line, int byte, int *seg, int *col) {
    char *t = buffer_get_line(b, line);
    if (!t) { *seg = 0; *col = 0; return; }
    wrap_locate(t, strlen(t), cols, byte < 0 ? 0 : (size_t)byte, seg, col);
    free(t);
}

/* Move the top (line, seg) by `delta` visual rows, clamped to the file. */
static void top_step(RenderState *r, Buffer *b, int cols, int *line, int *seg, int delta) {
    int total = (int)buffer_line_count(b);
    while (delta > 0) {
        int rows = line_rows(r, b, *line, cols);
        if (*seg + 1 < rows) (*seg)++;
        else if (*line + 1 < total) { (*line)++; *seg = 0; }
        else break;
        delta--;
    }
    while (delta < 0) {
        if (*seg > 0) (*seg)--;
        else if (*line > 0) { (*line)--; *seg = line_rows(r, b, *line, cols) - 1; }
        else break;
        delta++;
    }
}

/* Visual rows from (l0,s0) to (l1,s1); positive when the second is below. */
static int visual_distance(RenderState *r, Buffer *b, int cols, int l0, int s0, int l1, int s1) {
    if (l0 == l1) return s1 - s0;
    int sign = 1;
    if (l1 < l0 || (l1 == l0 && s1 < s0)) {
        int t = l0; l0 = l1; l1 = t;
        t = s0; s0 = s1; s1 = t;
        sign = -1;
    }
    int d = line_rows(r, b, l0, cols) - s0;
    for (int l = l0 + 1; l < l1; l++) {
        d += line_rows(r, b, l, cols);
        if (d > 100000) break;
    }
    d += s1;
    return sign * d;
}

static void adjust_scroll(RenderState *r, Buffer *b, UIRegistry *ui, int cx, int cy, int text_rows) {
    /* Scrolloff: keep cursor this many lines from the viewport edge */
    int scrolloff = 0;
    if (r->cfg && r->cfg->scrolloff > 0)
        scrolloff = r->cfg->scrolloff;
    /* Clamp scrolloff to half the visible area to avoid jitter */
    if (scrolloff > text_rows / 2)
        scrolloff = text_rows / 2;
    if (text_rows < 1) text_rows = 1;

    int cols = text_columns(r, ui);
    if (r->soft_wrap) {
        r->scroll_col = 0;
        int total = (int)buffer_line_count(b);
        if (r->scroll_row >= total) { r->scroll_row = total > 0 ? total - 1 : 0; r->wrap_seg = 0; }
        int rows0 = line_rows(r, b, r->scroll_row, cols);
        if (r->wrap_seg >= rows0) r->wrap_seg = rows0 - 1;
        if (r->wrap_seg < 0) r->wrap_seg = 0;
        int cseg = 0, ccol = 0;
        cursor_visual(b, cols, cy, cx, &cseg, &ccol);
        int d = visual_distance(r, b, cols, r->scroll_row, r->wrap_seg, cy, cseg);
        if (d < scrolloff) {
            /* Cursor above the top margin: put it `scrolloff` rows down. */
            r->scroll_row = cy;
            r->wrap_seg = cseg;
            top_step(r, b, cols, &r->scroll_row, &r->wrap_seg, -scrolloff);
        } else if (d >= text_rows - scrolloff) {
            r->scroll_row = cy;
            r->wrap_seg = cseg;
            top_step(r, b, cols, &r->scroll_row, &r->wrap_seg, -(text_rows - 1 - scrolloff));
        }
        return;
    }
    r->wrap_seg = 0;

    if (cy < r->scroll_row + scrolloff)
        r->scroll_row = cy - scrolloff;
    if (cy >= r->scroll_row + text_rows - scrolloff)
        r->scroll_row = cy - text_rows + 1 + scrolloff;
    if (r->scroll_row < 0) r->scroll_row = 0;

    char *line = buffer_get_line(b, cy);
    int visual_cx = line ? (int)utf8_display_col(line, strlen(line), (size_t)cx) : cx;
    free(line);
    if (visual_cx < r->scroll_col)
        r->scroll_col = visual_cx;
    if (visual_cx >= r->scroll_col + cols)
        r->scroll_col = visual_cx - cols + 1;
    if (r->scroll_col < 0) r->scroll_col = 0;
}

static bool ensure_row_map(RenderState *r, int n) {
    if (n <= r->row_map_cap) return true;
    int *l = realloc(r->row_line, (size_t)n * sizeof(int));
    if (l) r->row_line = l;
    int *sg = realloc(r->row_seg, (size_t)n * sizeof(int));
    if (sg) r->row_seg = sg;
    size_t *a = realloc(r->row_start, (size_t)n * sizeof(size_t));
    if (a) r->row_start = a;
    size_t *e = realloc(r->row_end, (size_t)n * sizeof(size_t));
    if (e) r->row_end = e;
    if (!l || !sg || !a || !e) return false;
    r->row_map_cap = n;
    return true;
}

/* Fill the screen-row map for this frame. Rows past EOF get line numbers
   past the end with seg 0. row_end is SIZE_MAX for "to end of line". */
static void build_row_map(RenderState *r, Buffer *b, int text_rows, int cols) {
    if (text_rows < 0) text_rows = 0;
    if (!ensure_row_map(r, text_rows > 0 ? text_rows : 1)) return;
    int total = (int)buffer_line_count(b);
    int y = 0;
    int line = r->scroll_row;
    int seg = r->soft_wrap ? r->wrap_seg : 0;
    size_t stack[64];
    while (y < text_rows) {
        if (line >= total || !r->soft_wrap) {
            r->row_line[y] = line;
            r->row_seg[y] = 0;
            r->row_start[y] = 0;
            r->row_end[y] = (size_t)-1;
            y++;
            line++;
            continue;
        }
        char *t = buffer_get_line(b, line);
        size_t len = t ? strlen(t) : 0;
        int n = wrap_line(t ? t : "", len, cols, stack, 64);
        size_t *st = stack;
        size_t *heap = NULL;
        if (n > 64 && (heap = malloc((size_t)n * sizeof(size_t)))) {
            wrap_line(t, len, cols, heap, n);
            st = heap;
        } else if (n > 64) {
            n = 64;
        }
        for (int k = seg; k < n && y < text_rows; k++, y++) {
            r->row_line[y] = line;
            r->row_seg[y] = k;
            r->row_start[y] = st[k];
            r->row_end[y] = k + 1 < n ? st[k + 1] : (size_t)-1;
        }
        free(heap);
        free(t);
        seg = 0;
        line++;
    }
}

/* ══════════════════════════════════════════════════════════════
   Syntax highlighting — simple state-machine tokenizer

   Recognizes: C/Rust/Go/JS keywords, strings, comments,
   numbers, preprocessor directives, and operators.
   Fast single-pass per line; no regex or AST needed.
   ══════════════════════════════════════════════════════════════ */

typedef SyntaxTokenKind HighlightKind;
#define HL_NORMAL   SYNTAX_TOKEN_NORMAL
#define HL_KEYWORD  SYNTAX_TOKEN_KEYWORD
#define HL_TYPE     SYNTAX_TOKEN_TYPE
#define HL_STRING   SYNTAX_TOKEN_STRING
#define HL_NUMBER   SYNTAX_TOKEN_NUMBER
#define HL_COMMENT  SYNTAX_TOKEN_COMMENT
#define HL_OPERATOR SYNTAX_TOKEN_OPERATOR
#define HL_PREPROC  SYNTAX_TOKEN_PREPROC
#define HL_FUNCTION SYNTAX_TOKEN_FUNCTION
#define HL_CONSTANT SYNTAX_TOKEN_CONSTANT

typedef enum {
    SYNTAX_GENERIC, SYNTAX_C, SYNTAX_RUST, SYNTAX_PYTHON,
    SYNTAX_JS, SYNTAX_GO, SYNTAX_SHELL, SYNTAX_JSON, SYNTAX_TOML
} SyntaxLanguage;

typedef struct {
    bool in_block_comment;
    char multiline_quote;
    int multiline_quote_width;
} SyntaxState;

static const char *const c_keywords[] = {
    "auto", "break", "case", "const", "continue", "default", "do",
    "else", "enum", "extern", "for", "goto", "if", "inline",
    "register", "restrict", "return", "sizeof", "static", "struct",
    "switch", "typedef", "union", "volatile", "while", NULL
};
static const char *const rust_keywords[] = {
    "as", "async", "await", "break", "const", "continue", "crate",
    "dyn", "else", "enum", "extern", "false", "fn", "for", "if",
    "impl", "in", "let", "loop", "match", "mod", "move", "mut",
    "pub", "ref", "return", "self", "Self", "static", "struct",
    "super", "trait", "true", "type", "unsafe", "use", "where",
    "while", "yield", NULL
};
static const char *const python_keywords[] = {
    "and", "as", "assert", "async", "await", "break", "class",
    "continue", "def", "del", "elif", "else", "except", "False",
    "finally", "for", "from", "global", "if", "import", "in",
    "is", "lambda", "None", "nonlocal", "not", "or", "pass",
    "raise", "return", "True", "try", "while", "with", "yield", NULL
};
static const char *const js_keywords[] = {
    "as", "async", "await", "break", "case", "catch", "class",
    "const", "continue", "debugger", "default", "delete", "do",
    "else", "export", "extends", "false", "finally", "for", "from",
    "function", "if", "import", "in", "instanceof", "let", "new",
    "null", "return", "static", "super", "switch", "this", "throw",
    "true", "try", "typeof", "undefined", "var", "void", "while",
    "yield", NULL
};
static const char *const go_keywords[] = {
    "break", "case", "chan", "const", "continue", "default", "defer",
    "else", "fallthrough", "for", "func", "go", "goto", "if",
    "import", "interface", "map", "package", "range", "return",
    "select", "struct", "switch", "type", "var", NULL
};
static const char *const shell_keywords[] = {
    "case", "coproc", "do", "done", "elif", "else", "esac", "export",
    "fi", "for", "function", "if", "in", "local", "readonly", "select",
    "set", "then", "time", "trap", "typeset", "until", "while", NULL
};
static const char *const json_keywords[] = {"false", "null", "true", NULL};
static const char *const toml_keywords[] = {"false", "true", NULL};

static const char *const c_types[] = {
    "bool", "char", "double", "float", "int", "long", "short",
    "signed", "size_t", "ssize_t", "uint8_t", "uint16_t", "uint32_t",
    "uint64_t", "unsigned", "void", NULL
};
static const char *const rust_types[] = {
    "bool", "char", "f32", "f64", "i8", "i16", "i32", "i64",
    "i128", "isize", "str", "String", "u8", "u16", "u32", "u64",
    "u128", "usize", "Vec", "Option", "Result", "Box", "Self", NULL
};
static const char *const go_types[] = {
    "bool", "byte", "complex64", "complex128", "error", "float32",
    "float64", "int", "int8", "int16", "int32", "int64", "rune",
    "string", "uint", "uint8", "uint16", "uint32", "uint64", NULL
};
static const char *const generic_keywords[] = {
    "break", "case", "class", "const", "continue", "else", "enum",
    "for", "function", "if", "import", "let", "return", "struct",
    "switch", "try", "var", "while", NULL
};
static const char *const generic_types[] = {
    "bool", "char", "double", "float", "int", "long", "short", "void", NULL
};
static const char *const common_constants[] = {
    "EOF", "EXIT_FAILURE", "EXIT_SUCCESS", "FALSE", "NULL", "STDERR_FILENO",
    "STDIN_FILENO", "STDOUT_FILENO", "TRUE", "false", "nil", "null",
    "None", "Some", "Ok", "Err", "true", "undefined", NULL
};

static bool word_match(const char *word, int len, const char *const list[]);

static SyntaxLanguage syntax_for_filename(const char *filename) {
    char clean_name[128];
    if (filename) {
        snprintf(clean_name, sizeof(clean_name), "%s", filename);
        char *modified = strstr(clean_name, " ●");
        if (modified && modified[4] == '\0') *modified = '\0';
    } else {
        clean_name[0] = '\0';
    }
    const char *ext = filename ? strrchr(clean_name, '.') : NULL;
    if (!ext) return SYNTAX_GENERIC;
    if (!strcmp(ext, ".c") || !strcmp(ext, ".h") || !strcmp(ext, ".cc") ||
        !strcmp(ext, ".cpp") || !strcmp(ext, ".hpp") || !strcmp(ext, ".cxx"))
        return SYNTAX_C;
    if (!strcmp(ext, ".rs")) return SYNTAX_RUST;
    if (!strcmp(ext, ".py") || !strcmp(ext, ".pyi")) return SYNTAX_PYTHON;
    if (!strcmp(ext, ".js") || !strcmp(ext, ".jsx") || !strcmp(ext, ".ts") ||
        !strcmp(ext, ".tsx")) return SYNTAX_JS;
    if (!strcmp(ext, ".go")) return SYNTAX_GO;
    if (!strcmp(ext, ".sh") || !strcmp(ext, ".bash") || !strcmp(ext, ".zsh"))
        return SYNTAX_SHELL;
    if (!strcmp(ext, ".json") || !strcmp(ext, ".jsonc")) return SYNTAX_JSON;
    if (!strcmp(ext, ".toml")) return SYNTAX_TOML;
    return SYNTAX_GENERIC;
}

static bool filename_uses_tree_sitter_c(const char *filename) {
    if (!filename) return false;
    char clean_name[128];
    snprintf(clean_name, sizeof(clean_name), "%s", filename);
    char *modified = strstr(clean_name, " ●");
    if (modified && modified[4] == '\0') *modified = '\0';
    const char *ext = strrchr(clean_name, '.');
    return ext && (!strcmp(ext, ".c") || !strcmp(ext, ".h"));
}

/* Bring the C parse tree up to this buffer revision. The first parse of a big
   file runs in slices (a few ms per frame) and the built-in tokenizer colors
   the text until it is done; edits afterwards are incremental. */
#define SYNTAX_FIRST_SLICE_US 6000    /* first frame appears quickly            */
#define SYNTAX_NEXT_SLICE_US  30000   /* later frames do more of the parse      */
#define SYNTAX_WINDOW_BEHIND 16384
#define SYNTAX_WINDOW_AHEAD 49152

static bool update_tree_sitter_cache(RenderState *r, Buffer *b,
                                     SyntaxLanguage language) {
    bool was_pending = r->syntax_pending;
    r->syntax_pending = false;
    if (language != SYNTAX_C || !b) return false;
    bool same = r->syntax_buffer_identity == b->identity &&
                r->syntax_buffer_revision == b->revision;
    if (same && r->syntax_ready) return true;

    SyntaxStatus st = syntax_c_state(b->identity, b->revision);
    if (st == SYNTAX_STALE || st == SYNTAX_PENDING) {
        char *text = NULL;
        size_t len = buffer_total_len(b);
        if (st == SYNTAX_STALE) {
            text = buffer_get_text(b);
            if (!text) return false;
        }
        st = syntax_c_sync(b->identity, b->revision, text, len,
                           was_pending ? SYNTAX_NEXT_SLICE_US : SYNTAX_FIRST_SLICE_US);
        free(text);
    }
    if (st == SYNTAX_PENDING) {
        r->syntax_pending = true;
        r->syntax_ready = false;
        return false;
    }
    if (st != SYNTAX_READY) {
        r->syntax_ready = false;
        r->syntax_buffer_identity = b->identity;
        r->syntax_buffer_revision = b->revision;
        return false;
    }
    size_t len = buffer_total_len(b);
    if (!same || r->syntax_token_len != len || !r->syntax_tokens) {
        free(r->syntax_tokens);
        r->syntax_tokens = calloc(len ? len : 1, 1);
        if (!r->syntax_tokens) { r->syntax_token_len = 0; return false; }
        r->syntax_token_len = len;
    }
    r->syntax_buffer_identity = b->identity;
    r->syntax_buffer_revision = b->revision;
    r->syntax_win_start = r->syntax_win_end = 0;
    r->syntax_ready = true;
    return true;
}

/* Make sure token kinds exist for bytes [start, end): the query runs over a
   window around the viewport, not the whole file. */
static void syntax_ensure_window(RenderState *r, Buffer *b, size_t start, size_t end) {
    if (!r->syntax_ready || !r->syntax_tokens) return;
    if (end > r->syntax_token_len) end = r->syntax_token_len;
    if (start >= end) return;
    if (r->syntax_win_end > r->syntax_win_start &&
        start >= r->syntax_win_start && end <= r->syntax_win_end)
        return;
    size_t ws = start > SYNTAX_WINDOW_BEHIND ? start - SYNTAX_WINDOW_BEHIND : 0;
    size_t we = end + SYNTAX_WINDOW_AHEAD;
    if (we > r->syntax_token_len) we = r->syntax_token_len;
    memset(r->syntax_tokens + ws, 0, we - ws);
    if (!syntax_c_tokens(b->identity, ws, we, r->syntax_tokens)) {
        r->syntax_ready = false;
        return;
    }
    r->syntax_win_start = ws;
    r->syntax_win_end = we;
}

static bool syntax_word_match(const char *word, int len, SyntaxLanguage lang,
                              bool type_word) {
    const char *const *list = generic_keywords;
    if (type_word) {
        list = generic_types;
        if (lang == SYNTAX_C) list = c_types;
        else if (lang == SYNTAX_RUST) list = rust_types;
        else if (lang == SYNTAX_GO) list = go_types;
    } else {
        if (lang == SYNTAX_C) list = c_keywords;
        else if (lang == SYNTAX_RUST) list = rust_keywords;
        else if (lang == SYNTAX_PYTHON) list = python_keywords;
        else if (lang == SYNTAX_JS) list = js_keywords;
        else if (lang == SYNTAX_GO) list = go_keywords;
        else if (lang == SYNTAX_SHELL) list = shell_keywords;
        else if (lang == SYNTAX_JSON) list = json_keywords;
        else if (lang == SYNTAX_TOML) list = toml_keywords;
    }
    return word_match(word, len, list);
}

static bool is_word_char(char c) {
    return isalnum((unsigned char)c) || c == '_';
}

static bool word_match(const char *word, int len, const char *const list[]) {
    for (int i = 0; list[i]; i++) {
        int wl = (int)strlen(list[i]);
        if (wl == len && memcmp(word, list[i], len) == 0)
            return true;
    }
    return false;
}

/* Classify each character of `line` into hl_out[].
   Handles // comments, "strings", 'chars', numbers, keywords.  */
static void highlight_line(const char *line, int len, HighlightKind *hl_out,
                           SyntaxState *state, SyntaxLanguage language) {
    int i = 0;

    /* If we're inside a block comment from a previous line */
    if (state->in_block_comment) {
        while (i < len) {
            hl_out[i] = HL_COMMENT;
            if (i + 1 < len && line[i] == '*' && line[i + 1] == '/') {
                hl_out[i + 1] = HL_COMMENT;
                i += 2;
                state->in_block_comment = false;
                break;
            }
            i++;
        }
    }

    /* Carry Python triple-quoted strings and JavaScript template literals
       across lines. Interpolation is intentionally colored as string text. */
    if (state->multiline_quote) {
        char quote = state->multiline_quote;
        int width = state->multiline_quote_width;
        while (i < len) {
            bool closes = i + width <= len;
            for (int q = 0; closes && q < width; q++)
                if (line[i + q] != quote) closes = false;
            if (closes) {
                for (int q = 0; q < width; q++) hl_out[i++] = HL_STRING;
                state->multiline_quote = 0;
                state->multiline_quote_width = 0;
                break;
            }
            if (line[i] == '\\' && i + 1 < len) hl_out[i++] = HL_STRING;
            hl_out[i++] = HL_STRING;
        }
        if (state->multiline_quote) return;
    }

    while (i < len) {
        /* Preprocessor: # at start of line (after whitespace) */
        if ((language == SYNTAX_PYTHON || language == SYNTAX_SHELL ||
             language == SYNTAX_TOML) && line[i] == '#') {
            while (i < len) hl_out[i++] = HL_COMMENT;
            break;
        }
        if (language == SYNTAX_C && line[i] == '#') {
            bool at_start = true;
            for (int j = 0; j < i; j++) {
                if (line[j] != ' ' && line[j] != '\t') {
                    at_start = false;
                    break;
                }
            }
            if (at_start) {
                while (i < len) hl_out[i++] = HL_PREPROC;
                break;
            }
        }

        /* Block comment start */
        if (i + 1 < len && line[i] == '/' && line[i + 1] == '*') {
            state->in_block_comment = true;
            while (i < len) {
                hl_out[i] = HL_COMMENT;
                if (i + 1 < len && line[i] == '*' && line[i + 1] == '/') {
                    hl_out[i + 1] = HL_COMMENT;
                    i += 2;
                    state->in_block_comment = false;
                    break;
                }
                i++;
            }
            continue;
        }

        /* Line comment: // */
        if (i + 1 < len && line[i] == '/' && line[i + 1] == '/') {
            while (i < len) hl_out[i++] = HL_COMMENT;
            break;
        }

        /* Python triple-quoted strings can span any number of lines. */
        if (language == SYNTAX_PYTHON &&
            (line[i] == '"' || line[i] == '\'') && i + 2 < len &&
            line[i + 1] == line[i] && line[i + 2] == line[i]) {
            char quote = line[i];
            hl_out[i++] = HL_STRING;
            hl_out[i++] = HL_STRING;
            hl_out[i++] = HL_STRING;
            bool closed = false;
            while (i < len) {
                bool closes = i + 2 < len && line[i] == quote &&
                              line[i + 1] == quote && line[i + 2] == quote;
                if (closes) {
                    hl_out[i++] = HL_STRING;
                    hl_out[i++] = HL_STRING;
                    hl_out[i++] = HL_STRING;
                    closed = true;
                    break;
                }
                if (line[i] == '\\' && i + 1 < len) hl_out[i++] = HL_STRING;
                hl_out[i++] = HL_STRING;
            }
            if (!closed) {
                state->multiline_quote = quote;
                state->multiline_quote_width = 3;
            }
            continue;
        }

        /* Strings: quoted literals and JavaScript template literals. */
        if (line[i] == '"' || (language == SYNTAX_JS && line[i] == '`')) {
            char quote = line[i];
            bool multiline = language == SYNTAX_JS && quote == '`';
            hl_out[i++] = HL_STRING;
            while (i < len && line[i] != quote) {
                if (line[i] == '\\' && i + 1 < len) {
                    hl_out[i++] = HL_STRING;
                }
                hl_out[i++] = HL_STRING;
            }
            if (i < len) hl_out[i++] = HL_STRING;
            else if (multiline) {
                state->multiline_quote = quote;
                state->multiline_quote_width = 1;
            }
            continue;
        }

        /* Char: '...' */
        if (line[i] == '\'') {
            hl_out[i++] = HL_STRING;
            while (i < len && line[i] != '\'') {
                if (line[i] == '\\' && i + 1 < len) {
                    hl_out[i++] = HL_STRING;
                }
                hl_out[i++] = HL_STRING;
            }
            if (i < len) hl_out[i++] = HL_STRING;
            continue;
        }

        /* Numbers */
        if (isdigit((unsigned char)line[i]) ||
            (line[i] == '.' && i + 1 < len && isdigit((unsigned char)line[i + 1]))) {
            /* Don't highlight numbers that are part of identifiers */
            if (i > 0 && is_word_char(line[i - 1])) {
                hl_out[i++] = HL_NORMAL;
                continue;
            }
            while (i < len && (isdigit((unsigned char)line[i]) ||
                               line[i] == '.' || line[i] == 'x' ||
                               line[i] == 'X' ||
                               (line[i] >= 'a' && line[i] <= 'f') ||
                               (line[i] >= 'A' && line[i] <= 'F') ||
                               line[i] == 'u' || line[i] == 'U' ||
                               line[i] == 'l' || line[i] == 'L'))
                hl_out[i++] = HL_NUMBER;
            continue;
        }

        /* Identifiers / keywords / types */
        if (isalpha((unsigned char)line[i]) || line[i] == '_') {
            int start = i;
            while (i < len && is_word_char(line[i])) i++;
            int wlen = i - start;

            /* Check if followed by '(' → function call */
            int j = i;
            while (j < len && (line[j] == ' ' || line[j] == '\t')) j++;
            bool is_func = (j < len && line[j] == '(');

            HighlightKind kind = HL_NORMAL;
            if (syntax_word_match(line + start, wlen, language, false))
                kind = HL_KEYWORD;
            else if (syntax_word_match(line + start, wlen, language, true))
                kind = HL_TYPE;
            else if (word_match(line + start, wlen, common_constants))
                kind = HL_CONSTANT;
            else if (is_func)
                kind = HL_FUNCTION;

            for (int k = start; k < i; k++)
                hl_out[k] = kind;
            continue;
        }

        /* Operators */
        if (strchr("+-*/%=!<>&|^~?:;,.(){}[]", line[i])) {
            hl_out[i++] = HL_OPERATOR;
            continue;
        }

        hl_out[i++] = HL_NORMAL;
    }
}

static ThemeColor hl_to_color(ForgeTheme *t, HighlightKind kind) {
    switch (kind) {
        case HL_KEYWORD:   return t->keyword;
        case HL_TYPE:      return t->type_color;
        case HL_STRING:    return t->string_color;
        case HL_NUMBER:    return t->number_color;
        case HL_COMMENT:   return t->comment;
        case HL_OPERATOR:  return t->operator_color;
        case HL_PREPROC:   return t->preprocessor;
        case HL_FUNCTION:  return t->function_color;
        case HL_CONSTANT:  return t->constant;
        default:           return t->fg;
    }
}

#define ESC_RESET       "\x1b[0m"
#define ESC_BOLD        "\x1b[1m"
#define ESC_ITALIC      "\x1b[3m"
#define ESC_HIDE_CURSOR "\x1b[?25l"
#define ESC_SHOW_CURSOR "\x1b[?25h"

static void gutter_widget_render(Widget *self, RenderState *r, Buffer *b) {
    (void)self;
    int text_rows = r->height - 1;
    size_t total_lines = buffer_line_count(b);
    int gutter_w = GUTTER_WIDTH; /* default; overridden if cfg available */
    if (r->cfg) {
        /* Dynamically compute gutter width from config widget list */
        gutter_w = 5; /* base: 4 digits + 1 separator */
    }

    for (int y = 0; y < text_rows; y++) {
        int logical = r->scroll_row + y;
        char *row = r->back_buffer[y];

        if ((size_t)logical < total_lines) {
            int line_no = logical + 1;
            unsigned n = (unsigned)(line_no < 1 ? 1 : line_no > 9999 ? 9999 : line_no);
            row[gutter_w - 1] = ' ';
            row[gutter_w - 2] = (char)('0' + n % 10); n /= 10;
            row[gutter_w - 3] = n ? (char)('0' + n % 10) : ' '; n /= 10;
            row[gutter_w - 4] = n ? (char)('0' + n % 10) : ' '; n /= 10;
            if (gutter_w >= 5)
                row[gutter_w - 5] = n ? (char)('0' + n % 10) : ' ';
        } else {
            row[0] = '~';
            for (int i = 1; i < gutter_w; i++) row[i] = ' ';
        }
    }
}

static void content_widget_render(Widget *self, RenderState *r, Buffer *b) {
    (void)self;
    int text_rows = r->height - 1;
    size_t total_lines = buffer_line_count(b);
    int gutter_w = GUTTER_WIDTH;

    for (int y = 0; y < text_rows; y++) {
        int logical = r->scroll_row + y;
        char *row = r->back_buffer[y];

        if ((size_t)logical < total_lines) {
            char *line = buffer_get_line(b, logical);
            if (line) {
                int text_cols = r->width - gutter_w;
                int llen      = (int)strlen(line);
                int avail     = llen - r->scroll_col;
                if (avail > 0) {
                    int copy = avail < text_cols ? avail : text_cols;
                    memcpy(row + gutter_w, line + r->scroll_col, copy);
                }
                free(line);
            }
        }
    }
}

static void statusbar_widget_render(Widget *self, RenderState *r, Buffer *b) {
    (void)self;
    int cy = r->cy;
    int cx = r->cx;
    size_t total_lines = b ? buffer_line_count(b) : 0;
    char *cursor_line = b ? buffer_get_line(b, cy) : NULL;
    int display_col = cursor_line
        ? (int)utf8_display_col(cursor_line, strlen(cursor_line), (size_t)cx) + 1
        : cx + 1;
    free(cursor_line);

    stream_printf(r, "\x1b[%d;%dH", r->viewport_row + r->height, r->viewport_col + 1);

    if (r->theme) {
        ForgeTheme *t = r->theme;
        const char *mode_badge = r->macro_recording ? "  REC  " : "  FORGE  ";

        /* ── Left: Mode badge ── */
        stream_bg(r, r->macro_recording ? t->error : t->statusbar_accent);
        stream_fg(r, t->statusbar_bg);
        stream_str(r, ESC_BOLD);
        stream_str(r, mode_badge);
        stream_str(r, ESC_RESET);

        /* Powerline separator from accent to statusbar bg */
        stream_fg(r, r->macro_recording ? t->error : t->statusbar_accent);
        stream_bg(r, t->statusbar_bg);
        stream_str(r, "\xee\x82\xb0");
        int left_len = (int)strlen(mode_badge) + 1; /* badge + powerline char */

        /* ── Right section ── */
        char right_buf[256] = "";
        int right_len = 0;

        /* Git branch */
        const char *branch = (r->git && r->git->repo_open && r->git->branch[0])
                               ? r->git->branch : NULL;

        /* Config controls the order and visibility of the right-side fields. */
        const char *filename = (r->tab_count > 0 && r->active_tab >= 0 &&
                                r->active_tab < r->tab_count)
                                   ? r->tab_names[r->active_tab] : NULL;
        const char *lsp_name = (r->lsp && r->lsp->running && r->lsp->initialized)
                                   ? r->lsp->server_name : NULL;
        const char *fields[STATUSBAR_MAX_FIELDS + 1];
        char field_storage[STATUSBAR_MAX_FIELDS + 1][256];
        int field_count = 0;
        if (r->cfg) {
            for (int i = 0; i < r->cfg->statusbar_widget_count && field_count < STATUSBAR_MAX_FIELDS; i++) {
                const char *name = r->cfg->statusbar_widgets[i];
                char field[96];
                field[0] = '\0';
                if (strcmp(name, "mode_indicator") == 0) continue; /* shown on the left */
                if (strcmp(name, "filename") == 0 && filename && filename[0])
                    snprintf(field, sizeof(field), "%s", filename);
                else if (strcmp(name, "git_branch") == 0 && branch)
                    snprintf(field, sizeof(field), "%s", branch);
                else if (strcmp(name, "lsp_status") == 0 && lsp_name)
                    snprintf(field, sizeof(field), "LSP:%s", lsp_name);
                else if (strcmp(name, "cursor_pos") == 0)
                    snprintf(field, sizeof(field), "Ln %d, Col %d", cy + 1, display_col);
                else if (strcmp(name, "theme") == 0)
                    snprintf(field, sizeof(field), "%s", t->name);
                else if (strcmp(name, "encoding") == 0)
                    snprintf(field, sizeof(field), "UTF-8 %s", r->crlf ? "CRLF" : "LF");
                else if (strcmp(name, "line_count") == 0)
                    snprintf(field, sizeof(field), "%zu lines", total_lines);
                else if (strcmp(name, "scroll") == 0) {
                    /* Where the view is: All / Top / Bot / NN% */
                    int rows = r->text_rows_last > 0 ? r->text_rows_last : 1;
                    int last = r->row_line ? r->row_line[rows - 1] : r->scroll_row + rows - 1;
                    if (r->scroll_row == 0 && (size_t)last >= total_lines - (total_lines > 0))
                        snprintf(field, sizeof(field), "All");
                    else if (r->scroll_row == 0)
                        snprintf(field, sizeof(field), "Top");
                    else if ((size_t)last >= total_lines - 1)
                        snprintf(field, sizeof(field), "Bot");
                    else
                        snprintf(field, sizeof(field), "%d%%",
                                 (int)((size_t)r->scroll_row * 100 / (total_lines ? total_lines : 1)));
                } else if (strcmp(name, "clock") == 0) {
                    time_t now = time(NULL);
                    struct tm tmv;
                    if (localtime_r(&now, &tmv)) strftime(field, sizeof(field), "%H:%M", &tmv);
                } else if (strcmp(name, "wrap") == 0) {
                    if (r->soft_wrap) snprintf(field, sizeof(field), "Wrap");
                }
                else
                    continue;
                if (field[0]) {
                    snprintf(field_storage[field_count], sizeof(field_storage[field_count]), "%s", field);
                    fields[field_count] = field_storage[field_count];
                    field_count++;
                }
            }
        }
        for (int i = 0; i < r->extra_status_count && i < 8 &&
                        field_count < STATUSBAR_MAX_FIELDS + 1; i++) {
            if (!r->extra_status[i][0]) continue;
            snprintf(field_storage[field_count], sizeof(field_storage[field_count]), "%s",
                     r->extra_status[i]);
            fields[field_count] = field_storage[field_count];
            field_count++;
        }
        if (!r->cfg) {
            char fallback[256];
            if (branch)
                snprintf(fallback, sizeof(fallback), "%s │ %s │ UTF-8 │ %zu lines │ Ln %d, Col %d",
                         branch, t->name, total_lines, cy + 1, display_col);
            else
                snprintf(fallback, sizeof(fallback), "%s │ UTF-8 │ %zu lines │ Ln %d, Col %d",
                         t->name, total_lines, cy + 1, display_col);
            snprintf(field_storage[field_count], sizeof(field_storage[field_count]), "%s", fallback);
            fields[field_count] = field_storage[field_count];
            field_count++;
        }
        /* Too narrow: drop fields from the front (filename first) until the
           rest fit, keeping plugin segments and the cursor position. A
           status message keeps up to 48 columns before fields are shown. */
        int msg_need = r->status_msg[0]
            ? (int)utf8_display_width(r->status_msg, strlen(r->status_msg)) : 0;
        if (msg_need > 48) msg_need = 48;
        for (int first = 0; first <= field_count; first++) {
            right_buf[0] = '\0';
            for (int i = first; i < field_count; i++) {
                if (i > first) {
                    size_t used = strlen(right_buf);
                    if (used + sizeof(" │ ") <= sizeof(right_buf))
                        strncat(right_buf, " │ ", sizeof(right_buf) - used - 1);
                }
                size_t used = strlen(right_buf);
                if (used < sizeof(right_buf) - 1)
                    strncat(right_buf, fields[i], sizeof(right_buf) - used - 1);
            }
            right_len = (int)utf8_display_width(right_buf, strlen(right_buf));
            if (right_len <= r->width - left_len - 4 - msg_need) break;
        }
        if (right_len > r->width - left_len - 4) {
            right_buf[0] = '\0';
            right_len = 0;
        }

        /* ── Left: Status message (clipped so the bar never wraps) ── */
        stream_fg(r, t->statusbar_fg);
        stream_bg(r, t->statusbar_bg);
        const char *msg = r->status_msg[0] ? r->status_msg : "ready";
        int msg_room = r->width - left_len - right_len - 3;
        if (msg_room < 0) msg_room = 0;
        stream_str(r, " ");
        {
            size_t ml = strlen(msg), i = 0;
            int used = 0;
            /* Long paths: keep the end, which holds the file name. */
            int total = (int)utf8_display_width(msg, ml);
            if (total > msg_room && msg_room > 1) {
                while (i < ml && total > msg_room - 1) {
                    size_t nx = utf8_grapheme_next(msg, ml, i);
                    int w = utf8_grapheme_width(msg, ml, i);
                    total -= w > 0 ? w : 0;
                    i = nx;
                }
                stream_str(r, "…");
                used = 1;
            }
            while (i < ml) {
                size_t nx = utf8_grapheme_next(msg, ml, i);
                int w = utf8_grapheme_width(msg, ml, i);
                if (w < 0) w = 0;
                if (used + w > msg_room) break;
                unsigned char ch = (unsigned char)msg[i];
                if (ch < 0x20 || ch == 0x7f) stream_append(r, " ", 1);
                else stream_append(r, msg + i, (int)(nx - i));
                used += w;
                i = nx;
            }
            left_len += used + 2;
        }
        stream_str(r, " ");

        int pad = r->width - left_len - right_len;
        if (pad < 0) pad = 0;
        for (int i = 0; i < pad; i++) stream_append(r, " ", 1);

        stream_fg(r, t->statusbar_fg);
        stream_append(r, right_buf, (int)strlen(right_buf));
    } else {
        stream_str(r, "\x1b[7m\x1b[1m");

        char left[256];
        const char *mode_badge = r->macro_recording ? "REC" : "FORGE";
        int ll = snprintf(left, sizeof(left), "  %s  │  %s", mode_badge,
                          r->status_msg[0] ? r->status_msg : "ready");
        stream_append(r, left, ll < (int)sizeof(left) - 1 ? ll : (int)sizeof(left) - 1);

        char right[64];
        int rl = snprintf(right, sizeof(right), " Ln %d, Col %d  ", cy + 1, display_col);
        int pad = r->width - ll - rl;
        for (int i = 0; i < pad; i++) stream_append(r, " ", 1);
        stream_append(r, right, rl < (int)sizeof(right) - 1 ? rl : (int)sizeof(right) - 1);
    }

    stream_str(r, ESC_RESET);
}

static Widget gutter_widget;
static Widget content_widget;
static Widget statusbar_widget;

/* ── Timeline scrubber widget ───────────────────────────────── */

void render_timeline_at(RenderState *r, int row, int col, int width) {
    if (!r->git || r->git->commit_count == 0 || width < 20)
        return;

    ForgeTheme *t = r->theme;
    if (!t) return;

    int saved_len = r->out_len;
    int timeline_row = row;
    GitState *gs = r->git;
    int vcol = col - 1;

    /* ── Top border ──────────────────────────────────────── */
    stream_printf(r, "\x1b[%d;%dH", timeline_row, vcol + 1);
    stream_bg(r, t->gutter_bg);
    stream_fg(r, t->accent);
    stream_str(r, "─");
    stream_str(r, " TimeLine ");
    for (int i = 11; i < width; i++) stream_str(r, "─");
    stream_str(r, ESC_RESET);

    /* ── Commit strip ────────────────────────────────────── */
    stream_printf(r, "\x1b[%d;%dH", timeline_row + 1, vcol + 1);
    stream_bg(r, t->gutter_bg);
    stream_fg(r, t->gutter_fg);
    stream_str(r, " ◄ ");

    /* Calculate visible range of commits */
    int avail = width - 6;  /* 3 left arrow, 3 right arrow */
    int entry_width = 14;   /* space per commit entry */
    int visible_count = avail / entry_width;
    if (visible_count < 1) visible_count = 1;
    if (visible_count > gs->commit_count) visible_count = gs->commit_count;

    /* Center selected commit in view */
    int start = gs->timeline_selected - visible_count / 2;
    if (start < 0) start = 0;
    if (start + visible_count > gs->commit_count)
        start = gs->commit_count - visible_count;
    if (start < 0) start = 0;

    int chars_used = 3;  /* initial " ◄ " */

    for (int i = 0; i < visible_count && chars_used + entry_width < width - 3; i++) {
        int idx = start + i;
        bool is_selected = (idx == gs->timeline_selected);

        if (is_selected) {
            stream_fg(r, t->accent);
            stream_str(r, ESC_BOLD);
            stream_str(r, "[");
        } else {
            stream_fg(r, t->gutter_fg);
            stream_str(r, " ");
        }

        /* Show short SHA + abbreviated message */
        char entry[16];
        snprintf(entry, sizeof(entry), "%.7s", gs->commits[idx].short_sha);
        stream_str(r, entry);

        if (is_selected) {
            stream_str(r, "]");
            stream_str(r, ESC_RESET);
            stream_bg(r, t->gutter_bg);
        } else {
            stream_str(r, " ");
        }

        /* Separator */
        stream_fg(r, t->gutter_fg);
        if (i < visible_count - 1)
            stream_str(r, " ── ");
        else
            stream_str(r, " ");

        chars_used += entry_width;
    }

    /* Fill rest + right arrow */
    for (int i = chars_used; i < width - 3; i++)
        stream_append(r, " ", 1);
    stream_fg(r, t->gutter_fg);
    stream_str(r, " ► ");
    stream_str(r, ESC_RESET);

    /* ── Detail row (message + author + date) ────────────── */
    stream_printf(r, "\x1b[%d;%dH", timeline_row + 2, vcol + 1);
    stream_bg(r, t->gutter_bg);
    stream_fg(r, t->statusbar_fg);

    if (gs->timeline_selected >= 0 && gs->timeline_selected < gs->commit_count) {
        GitCommit *c = &gs->commits[gs->timeline_selected];

        /* Format relative date */
        char datestr[32];
        time_t now = time(NULL);
        long diff_secs = (long)(now - c->date);
        if (diff_secs < 60)
            snprintf(datestr, sizeof(datestr), "%lds ago", diff_secs);
        else if (diff_secs < 3600)
            snprintf(datestr, sizeof(datestr), "%ldm ago", diff_secs / 60);
        else if (diff_secs < 86400)
            snprintf(datestr, sizeof(datestr), "%ldh ago", diff_secs / 3600);
        else
            snprintf(datestr, sizeof(datestr), "%ldd ago", diff_secs / 86400);

        char detail[512];
        int dlen = snprintf(detail, sizeof(detail),
                            "  %s  │  %s  │  %s",
                            c->short_sha, c->author, c->message);

        if (dlen > width - 20) dlen = width - 20;
        stream_append(r, detail, dlen > 0 ? dlen : 0);

        /* Right-align the date */
        int date_len = (int)strlen(datestr);
        int pad = width - dlen - date_len - 2;
        for (int i = 0; i < pad; i++) stream_append(r, " ", 1);
        stream_fg(r, t->accent);
        stream_str(r, datestr);
        stream_append(r, "  ", 2);
    } else {
        for (int i = 0; i < width; i++) stream_append(r, " ", 1);
    }

    stream_str(r, ESC_RESET);
    if (r->out_len > saved_len) {
        (void)write(STDOUT_FILENO, r->output_stream + saved_len, (size_t)(r->out_len - saved_len));
        r->out_len = saved_len;
    }
}

/* ── Inline blame rendering ─────────────────────────────────── */

static void blame_render(RenderState *r, int cy) {
    if (!r->git || !r->git->blame_visible || r->git->blame_count == 0)
        return;

    ForgeTheme *t = r->theme;
    if (!t) return;

    int text_rows = r->text_rows_last;

    for (int y = 0; y < text_rows; y++) {
        int logical = r->row_line ? r->row_line[y] : r->scroll_row + y;
        if (r->row_seg && r->row_seg[y] > 0) continue; /* wrapped continuation */
        if (logical < 0 || logical >= r->git->blame_count) continue;

        GitBlameLine *bl = &r->git->blame[logical];

        /* Position at end of line area */
        int blame_col = r->width - BLAME_COL_WIDTH;
        if (blame_col < GUTTER_WIDTH + 20) continue;  /* too narrow */

        stream_printf(r, "\x1b[%d;%dH", y + 1 + r->viewport_row, blame_col + r->viewport_col);

        /* Format relative time */
        char timestr[16];
        time_t now = time(NULL);
        long diff_secs = (long)(now - bl->date);
        if (diff_secs < 60)
            snprintf(timestr, sizeof(timestr), "%lds", diff_secs);
        else if (diff_secs < 3600)
            snprintf(timestr, sizeof(timestr), "%ldm", diff_secs / 60);
        else if (diff_secs < 86400)
            snprintf(timestr, sizeof(timestr), "%ldh", diff_secs / 3600);
        else if (diff_secs < 2592000)
            snprintf(timestr, sizeof(timestr), "%ldd", diff_secs / 86400);
        else
            snprintf(timestr, sizeof(timestr), "%ldmo", diff_secs / 2592000);

        /* Author name (truncated) */
        char author[12];
        snprintf(author, sizeof(author), "%.10s", bl->author);

        ThemeColor blame_bg = (logical == cy) ? t->line_highlight : t->bg;
        stream_bg(r, blame_bg);
        stream_fg(r, t->comment);
        stream_str(r, ESC_ITALIC);

        char blame_str[BLAME_COL_WIDTH + 1];
        int blen = snprintf(blame_str, sizeof(blame_str),
                            " %s • %s ago", author, timestr);
        /* Pad to fixed width */
        for (int i = blen; i < BLAME_COL_WIDTH; i++)
            blame_str[i] = ' ';
        blame_str[BLAME_COL_WIDTH] = '\0';

        stream_str(r, blame_str);
        stream_str(r, ESC_RESET);
    }
}

void render_register_widget(RenderState *r, struct ForgeWidget *w) {
    if (!r || !w) return;
    for (int i = 0; i < r->widget_count; i++) {
        if (r->widgets[i] == w) return;
    }
    if (r->widget_count < 32) {
        r->widgets[r->widget_count++] = w;
    }
}

void render_mark_dirty(RenderState *r, int start_row, int num_rows) {
    if (!r) return;
    for (int i = 0; i < num_rows; i++) {
        int y = start_row + i;
        if (y >= 0 && y < r->height) {
            memset(r->front_buffer[y], 0, r->width + 1);
        }
    }
}

void ui_register_builtins(UIRegistry *ui) {
    memset(&gutter_widget, 0, sizeof(gutter_widget));
    strncpy(gutter_widget.name, "gutter", sizeof(gutter_widget.name) - 1);
    gutter_widget.visible = true;
    gutter_widget.priority = 10;
    gutter_widget.render = gutter_widget_render;
    ui_register_widget(ui, SLOT_GUTTER, &gutter_widget);

    memset(&content_widget, 0, sizeof(content_widget));
    strncpy(content_widget.name, "content", sizeof(content_widget.name) - 1);
    content_widget.visible = true;
    content_widget.priority = 10;
    content_widget.render = content_widget_render;
    ui_register_widget(ui, SLOT_CONTENT, &content_widget);

    memset(&statusbar_widget, 0, sizeof(statusbar_widget));
    strncpy(statusbar_widget.name, "statusbar", sizeof(statusbar_widget.name) - 1);
    statusbar_widget.visible = true;
    statusbar_widget.priority = 10;
    statusbar_widget.render = statusbar_widget_render;
    ui_register_widget(ui, SLOT_STATUSBAR, &statusbar_widget);
}

/* ══════════════════════════════════════════════════════════════
   render_frame — the main render loop

   Now theme-aware with syntax highlighting, current-line
   highlight, themed gutter, diagnostic markers, and themed
   status bar.
   ══════════════════════════════════════════════════════════════ */

void render_frame(RenderState *r, Buffer *b, UIRegistry *ui,
                  int cx, int cy) {
    r->ui = ui;

    /* If blame is visible and terminal is narrow, show blame info as status message */
    if (r->git && r->git->blame_visible && r->git->blame_count > 0 && r->theme &&
        r->width - BLAME_COL_WIDTH < GUTTER_WIDTH + 20) {
        if (cy >= 0 && cy < r->git->blame_count) {
            GitBlameLine *bl = &r->git->blame[cy];
            char timestr[16];
            time_t now = time(NULL);
            long diff_secs = (long)(now - bl->date);
            if (diff_secs < 60)
                snprintf(timestr, sizeof(timestr), "%lds", diff_secs);
            else if (diff_secs < 3600)
                snprintf(timestr, sizeof(timestr), "%ldm", diff_secs / 60);
            else if (diff_secs < 86400)
                snprintf(timestr, sizeof(timestr), "%ldh", diff_secs / 3600);
            else if (diff_secs < 2592000)
                snprintf(timestr, sizeof(timestr), "%ldd", diff_secs / 86400);
            else
                snprintf(timestr, sizeof(timestr), "%ldmo", diff_secs / 2592000);

            render_set_status(r, "Blame: %.10s • %s ago • %.7s • %.50s",
                              bl->author, timestr, bl->sha, bl->summary);
        }
    }

    bool reserve_ok = render_prepare_view(r, b, ui, cx, cy);
    int text_rows = r->text_rows_last;

    r->out_len = 0;
    stream_str(r, ESC_HIDE_CURSOR);

    /* Full clear on first paint / resize */
    if (r->full_redraw) {
        if (r->clear_terminal) stream_str(r, "\x1b[2J");
        /* Set terminal background color for the whole screen */
        if (r->theme) {
            stream_bg(r, r->theme->bg);
            /* Fill every cell with background */
            for (int y = 0; y < r->height; y++) {
                stream_printf(r, "\x1b[%d;%dH", y + 1 + r->viewport_row, r->viewport_col + 1);
                for (int x = 0; x < r->width; x++)
                    stream_append(r, " ", 1);
            }
        }
        r->full_redraw = false;
        /* Poison front buffer so every line repaints */
        for (int y = 0; y < r->height; y++)
            memset(r->front_buffer[y], 0, r->width + 1);
    }

    /* The tab bar is a dock widget now (see main.c); this view only draws
       text rows and its status bar. */
    stream_str(r, ESC_RESET);

    /* Offset row indices when tab bar is present */
    int row_offset = r->viewport_row;
    r->bottom_reserved_row = reserve_ok ? text_rows + 1 + row_offset : 0;

    size_t total_lines = buffer_line_count(b);

    /* Carry comments and multiline literals from the file's start to the view. */
    SyntaxState syntax_state = {0};
    const char *active_filename = (r->tab_count > 0 && r->active_tab >= 0 &&
                                   r->active_tab < r->tab_count)
                                      ? r->tab_names[r->active_tab] : NULL;
    SyntaxLanguage language = syntax_for_filename(active_filename);
    bool tree_c_highlighting = filename_uses_tree_sitter_c(active_filename) &&
                               update_tree_sitter_cache(r, b, language);


    /* ── Build back-buffer (text rows) ───────────────────────*/
    r->cx = cx;
    r->cy = cy;

    for (int y = 0; y < text_rows; y++) {
        char *row = r->back_buffer[y];
        memset(row, ' ', r->width);
        row[r->width] = '\0';
    }

    /* Call slot-based widgets to populate gutter & content */
    ui_render_slots(ui, r, b);

    /* ── Diff & emit text rows with syntax highlighting ──────*/
    if (r->scroll_row > 0) {
        for (int y = 0; y < r->scroll_row && (size_t)y < total_lines; y++) {
            char *line = buffer_get_line(b, y);
            if (line) {
                int llen = (int)strlen(line);
                HighlightKind *hl = malloc(llen * sizeof(HighlightKind));
                memset(hl, 0, llen * sizeof(HighlightKind));
                highlight_line(line, llen, hl, &syntax_state, language);
                free(hl);
                free(line);
            }
        }
    }

    int cached_line_no = -1;
    char *cached_line = NULL;
    HighlightKind *cached_hl = NULL;
    for (int y = 0; y < text_rows; y++) {
        if (memcmp(r->front_buffer[y], r->back_buffer[y], r->width) == 0
            && !r->theme)
            continue;
        stream_printf(r, "\x1b[%d;%dH", y + 1 + row_offset, r->viewport_col + 1);
        stream_str(r, ESC_RESET);

        int logical = r->row_line ? r->row_line[y] : r->scroll_row + y;
        int seg = r->row_seg ? r->row_seg[y] : 0;
        int is_cursor_row = (logical == cy);
        char *row = r->back_buffer[y];

        if (r->theme) {
            ForgeTheme *t = r->theme;

            /* Background for this row */
            ThemeColor row_bg = is_cursor_row ? t->line_highlight : t->bg;

            /* ── Gutter (dynamic width from slot bounds) ────*/
            int gutter_w = ui->slots[SLOT_GUTTER].visible ? ui->slots[SLOT_GUTTER].width : GUTTER_WIDTH;
            stream_bg(r, t->gutter_bg);
            if (is_cursor_row)
                stream_fg(r, t->gutter_active);
            else
                stream_fg(r, t->gutter_fg);

            if ((size_t)logical < total_lines && seg > 0) {
                /* Continuation of a wrapped line */
                stream_fg(r, t->gutter_fg);
                for (int gi = 0; gi < gutter_w - 2; gi++) stream_append(r, " ", 1);
                stream_str(r, gutter_w >= 2 ? "\xe2\x86\xaa" : "");
                stream_append(r, " ", 1);
            } else if ((size_t)logical < total_lines) {
                char num[24];
                int nl = snprintf(num, sizeof(num), "%*d", gutter_w - 1, logical + 1);
                if (nl > gutter_w - 1) nl = gutter_w - 1; /* very long files: keep low digits */
                stream_append(r, num + (strlen(num) - (size_t)nl), nl);
                stream_fg(r, t->gutter_fg);
                stream_append(r, " ", 1);
                (void)row;
            } else {
                /* Past EOF: dim tilde */
                stream_fg(r, t->gutter_fg);
                stream_str(r, "~");
                for (int gi = 1; gi < gutter_w; gi++) stream_append(r, " ", 1);
            }

            /* ── Diagnostic / Git diff marker after gutter ──*/
            int diag = seg == 0 ? render_get_diag_severity(r, logical) : 0;
            if (diag == DIAG_ERROR) {
                stream_fg(r, t->error);
                stream_bg(r, row_bg);
                stream_str(r, "●");
            } else if (diag == DIAG_WARNING) {
                stream_fg(r, t->warning);
                stream_bg(r, row_bg);
                stream_str(r, "▲");
            } else if (r->git && r->git->repo_open) {
                /* Show git diff marker if no diagnostic */
                GitDiffStatus ds = git_line_diff_status(r->git, logical);
                if (ds == GIT_DIFF_ADDED) {
                    stream_fg(r, t->hint);  /* green */
                    stream_bg(r, row_bg);
                    stream_str(r, "┃");
                } else if (ds == GIT_DIFF_MODIFIED) {
                    stream_fg(r, t->warning);  /* yellow */
                    stream_bg(r, row_bg);
                    stream_str(r, "┃");
                } else if (ds == GIT_DIFF_DELETED) {
                    stream_fg(r, t->error);  /* red */
                    stream_bg(r, row_bg);
                    stream_str(r, "▁");
                } else {
                    stream_bg(r, row_bg);
                    stream_append(r, " ", 1);
                }
            } else {
                stream_bg(r, row_bg);
                stream_append(r, " ", 1);
            }

            /* ── Text portion with syntax highlighting ──────*/
            if ((size_t)logical < total_lines) {
                /* A wrapped line spans several rows: highlight it once. */
                if (cached_line_no != logical) {
                    free(cached_hl);
                    free(cached_line);
                    cached_hl = NULL;
                    cached_line = NULL;
                    cached_line_no = logical;
                    char *line = buffer_get_line(b, logical);
                    int llen = line ? (int)strlen(line) : 0;
                    HighlightKind *hl = NULL;
                    if (llen > 0) {
                    hl = malloc(llen * sizeof(HighlightKind));
                    memset(hl, 0, llen * sizeof(HighlightKind));
                    highlight_line(line, llen, hl, &syntax_state, language);
                    if (tree_c_highlighting) {
                        size_t line_offset = buffer_line_to_offset(b, (size_t)logical);
                        syntax_ensure_window(r, b, line_offset, line_offset + (size_t)llen);
                        for (int i = 0; i < llen && line_offset + (size_t)i < r->syntax_token_len; i++) {
                            uint8_t parsed = r->syntax_tokens[line_offset + (size_t)i];
                            if (parsed != SYNTAX_TOKEN_NORMAL)
                                hl[i] = (HighlightKind)parsed;
                        }
                    }
                } else {
                    /* Empty line — still need to maintain block comment state */
                    HighlightKind dummy;
                    highlight_line("", 0, &dummy, &syntax_state, language);
                }
                    cached_line = line;
                    cached_hl = hl;
                }
                char *line = cached_line;
                HighlightKind *hl = cached_hl;
                int llen = line ? (int)strlen(line) : 0;

                int text_cols = r->width - gutter_w - 1; /* -1 for diag col */
                int start_col = r->soft_wrap ? 0 : r->scroll_col;
                size_t seg_start = r->soft_wrap && r->row_start ? r->row_start[y] : 0;
                size_t seg_end = r->soft_wrap && r->row_end && r->row_end[y] != (size_t)-1
                                     ? r->row_end[y] : (size_t)llen;
                ThemeColor prev_color = t->fg;
                bool first = true;

                stream_bg(r, row_bg);

                /* Selection highlight: compute selection range for this line */
                int sel_start_col = -1, sel_end_col = -1;
                if (r->selection_active) {
                    int sa_cx = r->sel_anchor_cx, sa_cy = r->sel_anchor_cy;
                    int sc_cx = r->sel_cursor_cx, sc_cy = r->sel_cursor_cy;
                    /* Normalize: ensure start <= end */
                    int s_sy, s_sx, s_ey, s_ex;
                    if (sa_cy < sc_cy || (sa_cy == sc_cy && sa_cx <= sc_cx)) {
                        s_sy = sa_cy; s_sx = sa_cx; s_ey = sc_cy; s_ex = sc_cx;
                    } else {
                        s_sy = sc_cy; s_sx = sc_cx; s_ey = sa_cy; s_ex = sa_cx;
                    }
                    if (logical >= s_sy && logical <= s_ey) {
                        if (logical == s_sy && logical == s_ey) {
                            sel_start_col = s_sx; sel_end_col = s_ex;
                        } else if (logical == s_sy) {
                            sel_start_col = s_sx; sel_end_col = llen;
                        } else if (logical == s_ey) {
                            sel_start_col = 0; sel_end_col = s_ex;
                        } else {
                            sel_start_col = 0; sel_end_col = llen;
                        }
                    }
                }

                /* Selection background color: blend accent into bg */
                ThemeColor sel_bg_color;
                if (r->theme) {
                    sel_bg_color.r = (uint8_t)((r->theme->accent.r * 2 + r->theme->bg.r * 3) / 5);
                    sel_bg_color.g = (uint8_t)((r->theme->accent.g * 2 + r->theme->bg.g * 3) / 5);
                    sel_bg_color.b = (uint8_t)((r->theme->accent.b * 2 + r->theme->bg.b * 3) / 5);
                } else {
                    sel_bg_color = (ThemeColor){80, 80, 120};
                }

                size_t byte_pos = r->soft_wrap ? seg_start : line
                    ? utf8_byte_col(line, (size_t)llen, (size_t)start_col) : 0;
                size_t display_pos = r->soft_wrap ? 0 : line
                    ? utf8_display_col(line, (size_t)llen, byte_pos) : 0;

                /* Search matches on this line: first hit ending after the
                   line start (binary search), then walk forward. */
                size_t line_off = 0;
                long hit = -1;
                if (r->search_hits && r->search_hit_count > 0 && line) {
                    line_off = buffer_line_to_offset(b, (size_t)logical);
                    long lo = 0, hi = r->search_hit_count;
                    while (lo < hi) {
                        long mid = lo + (hi - lo) / 2;
                        if (r->search_hits[mid].start + r->search_hits[mid].len <= line_off)
                            lo = mid + 1;
                        else
                            hi = mid;
                    }
                    if (lo < r->search_hit_count) hit = lo;
                }
                ThemeColor match_bg = {
                    (uint8_t)((t->warning.r + t->bg.r * 3) / 4),
                    (uint8_t)((t->warning.g + t->bg.g * 3) / 4),
                    (uint8_t)((t->warning.b + t->bg.b * 3) / 4)};
                ThemeColor match_cur_bg = {
                    (uint8_t)((t->warning.r * 2 + t->bg.r) / 3),
                    (uint8_t)((t->warning.g * 2 + t->bg.g) / 3),
                    (uint8_t)((t->warning.b * 2 + t->bg.b) / 3)};
                int x = 0;
                while (x < text_cols) {
                    if (!line || byte_pos >= (size_t)llen || byte_pos >= seg_end) {
                        stream_bg(r, row_bg);
                        stream_append(r, " ", 1);
                        x++;
                        continue;
                    }

                    uint32_t cp;
                    (void)utf8_decode(line + byte_pos,
                                      (size_t)llen - byte_pos, &cp);
                    size_t next = utf8_grapheme_next(line, (size_t)llen,
                                                     byte_pos);
                    size_t n = next - byte_pos;
                    if (!n) break;
                    int width = utf8_cell_width_at(line, (size_t)llen,
                                                   byte_pos, display_pos);
                    bool is_tab = line[byte_pos] == '\t';
                    if (display_pos < (size_t)start_col) {
                        /* The left half of a wide glyph is scrolled away. */
                        size_t hidden = (size_t)start_col - display_pos;
                        int spaces = width > 0 ? width - (int)hidden : 0;
                        if (spaces < 1) spaces = 1;
                        while (spaces-- > 0 && x < text_cols) {
                            stream_bg(r, row_bg);
                            stream_append(r, " ", 1);
                            x++;
                        }
                        display_pos += (size_t)(width > 0 ? width : 0);
                        byte_pos = next;
                        continue;
                    }

                    bool in_selection = sel_start_col >= 0 &&
                        (int)byte_pos >= sel_start_col && (int)byte_pos < sel_end_col;
                    bool is_bracket = r->bracket_hl &&
                        ((logical == r->bracket_line[0] && (int)byte_pos == r->bracket_col[0]) ||
                         (logical == r->bracket_line[1] && (int)byte_pos == r->bracket_col[1]));
                    int in_hit = 0; /* 1 = match, 2 = current match */
                    if (hit >= 0) {
                        size_t abs = line_off + byte_pos;
                        while (hit < r->search_hit_count &&
                               r->search_hits[hit].start + r->search_hits[hit].len <= abs)
                            hit++;
                        if (hit >= r->search_hit_count) hit = -1;
                        else if (r->search_hits[hit].start <= abs)
                            in_hit = hit == r->search_hit_current ? 2 : 1;
                    }
                    stream_bg(r, in_hit == 2 ? match_cur_bg
                                 : in_selection ? sel_bg_color
                                 : in_hit ? match_bg
                                 : is_bracket ? t->gutter_bg : row_bg);
                    if (is_bracket) {
                        stream_str(r, "\x1b[1;4m");
                        first = true; /* re-emit colour after the attribute */
                    }
                    HighlightKind kind = hl ? hl[byte_pos] : HL_NORMAL;
                    ThemeColor fc = hl_to_color(t, kind);
                    if (first || fc.r != prev_color.r ||
                        fc.g != prev_color.g || fc.b != prev_color.b) {
                        stream_fg(r, fc);
                        if (kind == HL_KEYWORD)
                            stream_str(r, ESC_BOLD);
                        else if (kind == HL_COMMENT)
                            stream_str(r, ESC_ITALIC);
                        prev_color = fc;
                        first = false;
                    }

                    if (is_tab) {
                        /* Expand to the next tab stop. */
                        for (int k = 0; k < width && x < text_cols; k++, x++)
                            stream_append(r, " ", 1);
                        display_pos += (size_t)width;
                        byte_pos = next;
                        continue;
                    }
                    if (width <= 0) {
                        char replacement[4];
                        size_t glyph_len;
                        const char *glyph = visible_glyph(line + byte_pos, n, cp,
                                                          replacement, &glyph_len);
                        stream_append(r, glyph, glyph_len);
                    } else if (x + width > text_cols) {
                        while (x < text_cols) {
                            stream_append(r, " ", 1);
                            x++;
                        }
                        break;
                    } else {
                        char replacement[4];
                        size_t glyph_len;
                        const char *glyph = visible_glyph(line + byte_pos, n, cp,
                                                          replacement, &glyph_len);
                        stream_append(r, glyph, glyph_len);
                        x += width;
                        display_pos += (size_t)width;
                    }
                    if (is_bracket) {
                        stream_str(r, "\x1b[22;24m");
                        first = true;
                    }
                    byte_pos = next;
                }

            } else {
                /* Past EOF: fill with background */
                int fill = r->width - gutter_w - 1;
                stream_bg(r, row_bg);
                for (int x = 0; x < fill; x++)
                    stream_append(r, " ", 1);
            }

            stream_str(r, ESC_RESET);
        } else {
            /* Fallback: no theme, basic ANSI colors */
            if (is_cursor_row)
                stream_str(r, "\x1b[0;33m");
            else
                stream_str(r, "\x1b[2;37m");

            int gutter_w_fb = ui->slots[SLOT_GUTTER].visible ? ui->slots[SLOT_GUTTER].width : GUTTER_WIDTH;
            stream_append(r, row, gutter_w_fb);
            stream_str(r, ESC_RESET);
            char *plain_line = (size_t)logical < total_lines
                ? buffer_get_line(b, logical) : NULL;
            int x = 0, cols = r->width - gutter_w_fb;
            if (plain_line) {
                size_t plain_len = strlen(plain_line);
                size_t byte_pos = utf8_byte_col(plain_line, plain_len,
                                                (size_t)r->scroll_col);
                size_t display_pos = utf8_display_col(plain_line, plain_len,
                                                      byte_pos);
                while (x < cols && byte_pos < plain_len) {
                    uint32_t cp;
                    (void)utf8_decode(plain_line + byte_pos,
                                      plain_len - byte_pos, &cp);
                    size_t next = utf8_grapheme_next(plain_line, plain_len,
                                                     byte_pos);
                    size_t n = next - byte_pos;
                    int width = utf8_cell_width_at(plain_line, plain_len,
                                                   byte_pos, display_pos);
                    char replacement[4];
                    size_t glyph_len;
                    const char *glyph = visible_glyph(plain_line + byte_pos, n,
                                                      cp, replacement, &glyph_len);
                    if (plain_line[byte_pos] == '\t' && display_pos >= (size_t)r->scroll_col) {
                        for (int k = 0; k < width && x < cols; k++, x++)
                            stream_append(r, " ", 1);
                        display_pos += (size_t)width;
                        byte_pos = next;
                        continue;
                    }
                    if (display_pos < (size_t)r->scroll_col) {
                        int hidden = r->scroll_col - (int)display_pos;
                        int spaces = width > hidden ? width - hidden : 1;
                        while (spaces-- > 0 && x < cols) {
                            stream_append(r, " ", 1);
                            x++;
                        }
                    } else if (width <= 0) {
                        stream_append(r, glyph, glyph_len);
                    } else if (x + width <= cols) {
                        stream_append(r, glyph, glyph_len);
                        x += width;
                    } else {
                        break;
                    }
                    if (width > 0) display_pos += (size_t)width;
                    byte_pos = next;
                }
                free(plain_line);
            }
            while (x < cols) {
                stream_append(r, " ", 1);
                x++;
            }
        }

        memcpy(r->front_buffer[y], row, r->width);
    }

    free(cached_hl);
    free(cached_line);

    /* ── Render blame overlay ─────────────────────────────────*/
    blame_render(r, cy);

    /* Flush main stream before drawing direct-to-stdout elements */
    if (r->out_len > 0) {
        (void)write(STDOUT_FILENO, r->output_stream, r->out_len);
        r->out_len = 0;
    }

    /* ── Render widgets ───────────────────────────────────────*/
    for (int i = 0; i < r->widget_count; i++) {
        struct ForgeWidget *w = r->widgets[i];
        if (w && w->dirty) {
            if (w->render_cb) {
                w->render_cb(w, (struct ForgeBuffer *)b);
            }
            w->dirty = false;
        }
    }

    /* ── Render the other people's cursors ────────────────────*/
    for (int pi = 0; r->collab_active && pi < r->collab_cursor_count; pi++) {
    if (r->collab_cursors[pi].known &&
        r->collab_cursors[pi].line >= 0 &&
        (size_t)r->collab_cursors[pi].line < buffer_line_count(b)) {
        /* The peer's column is a byte offset into a line that may have
           changed since: clamp it and step back to a character start. */
        char *pline = buffer_get_line(b, r->collab_cursors[pi].line);
        if (pline) {
            size_t plen = strlen(pline);
            size_t pc = r->collab_cursors[pi].col < 0 ? 0 : (size_t)r->collab_cursors[pi].col;
            if (pc > plen) pc = plen;
            while (pc > 0 && ((unsigned char)pline[pc] & 0xC0) == 0x80) pc--;
            r->collab_cursors[pi].col = (int)pc;
            free(pline);
        }
        int p_screen_row = 0, p_screen_col = 0;
        if (render_pos_to_screen(r, b, r->collab_cursors[pi].line, r->collab_cursors[pi].col,
                                 &p_screen_row, &p_screen_col)) {
            {
                char glyph[5] = " ";
                size_t glyph_len = 1;
                char *line = buffer_get_line(b, r->collab_cursors[pi].line);
                if (line) {
                    size_t len = strlen(line);
                    if (r->collab_cursors[pi].col >= 0 &&
                        (size_t)r->collab_cursors[pi].col < len) {
                        uint32_t cp;
                        size_t source_len = utf8_decode(line + r->collab_cursors[pi].col,
                            len - (size_t)r->collab_cursors[pi].col, &cp);
                        char replacement[4];
                        const char *shown = visible_glyph(line + r->collab_cursors[pi].col,
                            source_len, cp, replacement, &glyph_len);
                        if (glyph_len > sizeof(glyph) - 1) glyph_len = 1;
                        memcpy(glyph, shown, glyph_len);
                        glyph[glyph_len] = '\0';
                    }
                    free(line);
                }
                /* a tab or line end shows as a block */
                if (glyph[0] == '\t' || glyph[0] == '\0') { glyph[0] = ' '; glyph[1] = '\0'; glyph_len = 1; }

                char cbuf[256];
                int clen;
                if (r->collab_cursors[pi].has_color) {
                    const unsigned char *c = r->collab_cursors[pi].rgb;
                    unsigned luma = (299u * c[0] + 587u * c[1] + 114u * c[2]) / 1000u;
                    unsigned fg = luma > 140 ? 0 : 255;
                    clen = snprintf(cbuf, sizeof(cbuf), "\x1b[%d;%dH\x1b[48;2;%u;%u;%um\x1b[38;2;%u;%u;%um",
                                    p_screen_row, p_screen_col, c[0], c[1], c[2], fg, fg, fg);
                } else if (r->theme) {
                    clen = snprintf(cbuf, sizeof(cbuf), "\x1b[%d;%dH\x1b[48;2;%u;%u;%um\x1b[38;2;%u;%u;%um",
                                    p_screen_row, p_screen_col,
                                    r->theme->accent.r, r->theme->accent.g, r->theme->accent.b,
                                    r->theme->bg.r, r->theme->bg.g, r->theme->bg.b);
                } else {
                    clen = snprintf(cbuf, sizeof(cbuf), "\x1b[%d;%dH\x1b[43m",
                                    p_screen_row, p_screen_col);
                }
                if (clen > 0) {
                    (void)write(STDOUT_FILENO, cbuf, clen);
                    (void)write(STDOUT_FILENO, glyph, glyph_len);
                    (void)write(STDOUT_FILENO, "\x1b[0m", 4);
                }
            }
        }
    }
    }

    /* ── Render extra cursors ─────────────────────────────────*/
    for (int i = 0; i < r->extra_cursor_count; i++) {
        int screen_row = 0, screen_col = 0;
        if (render_pos_to_screen(r, b, r->extra_cy[i], r->extra_cx[i], &screen_row, &screen_col)) {
            {
                
                char glyph[5] = " ";
                size_t glyph_len = 1;
                char *line = buffer_get_line(b, r->extra_cy[i]);
                if (line) {
                    size_t len = strlen(line);
                    if (r->extra_cx[i] >= 0 && (size_t)r->extra_cx[i] < len) {
                        uint32_t cp;
                        size_t source_len = utf8_decode(line + r->extra_cx[i],
                            len - (size_t)r->extra_cx[i], &cp);
                        char replacement[4];
                        const char *shown = visible_glyph(line + r->extra_cx[i],
                            source_len, cp, replacement, &glyph_len);
                        if (glyph_len > sizeof(glyph) - 1) glyph_len = 1;
                        memcpy(glyph, shown, glyph_len);
                        glyph[glyph_len] = '\0';
                    }
                    free(line);
                }
                
                char cbuf[256];
                int clen;
                if (r->theme) {
                    clen = snprintf(cbuf, sizeof(cbuf), "\x1b[%d;%dH\x1b[38;2;%u;%u;%um\x1b[4m",
                                    screen_row, screen_col,
                                    r->theme->accent.r, r->theme->accent.g, r->theme->accent.b);
                } else {
                    clen = snprintf(cbuf, sizeof(cbuf), "\x1b[%d;%dH\x1b[33m\x1b[4m",
                                    screen_row, screen_col);
                }
                if (clen > 0) {
                    (void)write(STDOUT_FILENO, cbuf, clen);
                    (void)write(STDOUT_FILENO, glyph, glyph_len);
                    (void)write(STDOUT_FILENO, "\x1b[0m", 4);
                }
            }
        }
    }

    /* ── Place cursor ────────────────────────────────────────*/
    int screen_row = 0, screen_col = 0;
    char cbuf[128];
    int clen;
    if (render_pos_to_screen(r, b, cy, cx, &screen_row, &screen_col))
        clen = snprintf(cbuf, sizeof(cbuf), "\x1b[%d;%dH" ESC_SHOW_CURSOR, screen_row, screen_col);
    else
        clen = 0; /* cursor scrolled out of the pane (e.g. split's other view) */
    if (clen > 0) {
        (void)write(STDOUT_FILENO, cbuf, clen);
    }
}


/* ══════════════════════════════════════════════════════════════
   Buffer <-> screen mapping (wrap and viewport aware)
   ══════════════════════════════════════════════════════════════ */

bool render_prepare_view(RenderState *r, Buffer *b, UIRegistry *ui, int cx, int cy) {
    int text_rows = r->height - 1;
    bool reserve_ok = r->bottom_reserved > 0 && text_rows - r->bottom_reserved >= 3;
    if (reserve_ok)
        text_rows -= r->bottom_reserved;
    if (text_rows < 0) text_rows = 0;
    adjust_scroll(r, b, ui, cx, cy, text_rows);
    build_row_map(r, b, text_rows, text_columns(r, ui));
    r->text_rows_last = text_rows;
    r->text_cols_last = text_columns(r, ui);
    r->gutter_w_last = gutter_width(r, ui);
    return reserve_ok;
}

int render_text_rows(const RenderState *r) { return r->text_rows_last; }

bool render_pos_to_screen(const RenderState *r, Buffer *b, int line, int byte_col,
                          int *srow, int *scol) {
    int cols = r->text_cols_last > 0 ? r->text_cols_last : 1;
    int row = -1, col = 0;
    if (r->soft_wrap && r->row_line) {
        char *t = buffer_get_line(b, line);
        int seg = 0;
        if (t) {
            wrap_locate(t, strlen(t), cols, byte_col < 0 ? 0 : (size_t)byte_col, &seg, &col);
            free(t);
        }
        for (int y = 0; y < r->text_rows_last; y++) {
            if (r->row_line[y] == line && r->row_seg[y] == seg) { row = y; break; }
        }
        if (row < 0) return false;
    } else {
        row = line - r->scroll_row;
        if (row < 0 || row >= r->text_rows_last) return false;
        col = line_display_col(b, line, byte_col) - r->scroll_col;
        if (col < 0 || col > cols) return false;
    }
    *srow = r->viewport_row + row + 1;
    *scol = r->viewport_col + r->gutter_w_last + 1 + col + 1;
    return true;
}

bool render_screen_to_pos(const RenderState *r, Buffer *b, int srow, int scol,
                          int *line, int *byte_col) {
    int y = srow - 1 - r->viewport_row;
    if (y < 0 || y >= r->text_rows_last || !r->row_line) return false;
    int x = scol - 1 - r->viewport_col - r->gutter_w_last - 1;
    if (x < 0) x = 0;
    int total = (int)buffer_line_count(b);
    int l = r->row_line[y];
    if (total <= 0) return false;
    if (l >= total) {
        l = total - 1;
        x = 1 << 20; /* past the end: end of the last line */
    }
    char *t = buffer_get_line(b, l);
    if (!t) return false;
    size_t len = strlen(t);
    size_t at;
    if (r->soft_wrap) {
        int seg = r->row_line[y] == l ? r->row_seg[y] : 1 << 20;
        at = wrap_byte_at(t, len, r->text_cols_last > 0 ? r->text_cols_last : 1, seg, x);
    } else {
        at = utf8_byte_col(t, len, (size_t)(x + r->scroll_col));
    }
    free(t);
    *line = l;
    *byte_col = (int)at;
    return true;
}

bool render_visual_move(const RenderState *r, Buffer *b, int *line, int *byte_col,
                        int delta, int *goal_col) {
    if (!r->soft_wrap) return false;
    int cols = r->text_cols_last > 0 ? r->text_cols_last : 1;
    int total = (int)buffer_line_count(b);
    char *t = buffer_get_line(b, *line);
    if (!t) return false;
    int seg = 0, col = 0;
    wrap_locate(t, strlen(t), cols, (size_t)(*byte_col < 0 ? 0 : *byte_col), &seg, &col);
    if (*goal_col < 0) *goal_col = col;
    int l = *line;
    int rows = wrap_line(t, strlen(t), cols, NULL, 0);
    free(t);
    while (delta > 0) {
        if (seg + 1 < rows) seg++;
        else if (l + 1 < total) { l++; seg = 0; rows = line_rows(r, b, l, cols); }
        else break;
        delta--;
    }
    while (delta < 0) {
        if (seg > 0) seg--;
        else if (l > 0) { l--; rows = line_rows(r, b, l, cols); seg = rows - 1; }
        else break;
        delta++;
    }
    t = buffer_get_line(b, l);
    if (!t) return false;
    *byte_col = (int)wrap_byte_at(t, strlen(t), cols, seg, *goal_col);
    free(t);
    *line = l;
    return true;
}
