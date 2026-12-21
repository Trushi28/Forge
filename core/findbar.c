#include "findbar.h"
#include "compat.h"
#include "input.h"
#include "prompt.h"
#include "utf8.h"
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

void findbar_free(FindBar *fb) {
    free(fb->matches);
    fb->matches = NULL;
    fb->count = fb->stored = 0;
    fb->current = -1;
    fb->key_valid = false;
}

void findbar_open(FindBar *fb, bool replace, const char *seed) {
    bool was_open = fb->open;
    fb->open = true;
    if (replace) fb->show_replace = true;
    else if (!was_open) fb->show_replace = false;
    fb->focus = replace && was_open ? 1 : 0;
    if (seed && seed[0] && !strchr(seed, '\n')) {
        snprintf(fb->find, sizeof(fb->find), "%s", seed);
        fb->find_len = (int)strlen(fb->find);
    }
    fb->find_cur = fb->find_len;
    fb->repl_cur = fb->repl_len;
    fb->select_all = fb->focus == 0 && fb->find_len > 0;
    fb->key_valid = false;
}

void findbar_close(FindBar *fb) {
    fb->open = false;
}

FindBarAction findbar_handle_key(FindBar *fb, int key) {
    if (!fb->open) return FB_PASS;

    switch (key) {
    case KEY_ESC:
        return FB_CLOSE;
    case '\t': case KEY_SHIFT_TAB: case KEY_CTRL_F: case KEY_CTRL_H:
    case KEY_ARROW_DOWN: case KEY_F3: case KEY_ARROW_UP: case KEY_CTRL_R:
    case KEY_ALT_ENTER: case '\r': case '\n':
        fb->select_all = false;
        break;
    }

    switch (key) {
    case '\t':
    case KEY_SHIFT_TAB:
        fb->show_replace = true;
        fb->focus = !fb->focus;
        return FB_NONE;
    case KEY_CTRL_F:
        fb->focus = 0;
        return fb->find_len ? FB_NEXT : FB_NONE;
    case KEY_CTRL_H:
        /* Byte 8 only arrives as Ctrl+H when the terminal's erase key
           is not ^H (see input.c), so this never eats Backspace. */
        fb->show_replace = true;
        fb->focus = 1;
        return FB_NONE;
    case KEY_ARROW_DOWN:
    case KEY_F3:
        return FB_NEXT;
    case KEY_ARROW_UP:
    case KEY_CTRL_R:
    case KEY_ALT_ENTER:
        return FB_PREV;
    case '\r':
    case '\n':
        return fb->focus == 1 ? FB_REPLACE : FB_NEXT;
    case KEY_ALT('a'):
        return fb->show_replace ? FB_REPLACE_ALL : FB_NONE;
    case KEY_ALT('c'):
        fb->flags ^= TEXTOPS_CASE;
        return FB_QUERY_CHANGED;
    case KEY_ALT('w'):
        fb->flags ^= TEXTOPS_WORD;
        return FB_QUERY_CHANGED;
    case KEY_ALT('r'):
        fb->flags ^= TEXTOPS_REGEX;
        return FB_QUERY_CHANGED;
    }

    int r;
    if (fb->focus == 0 && fb->select_all) {
        fb->select_all = false;
        bool typed = (key >= 32 && key <= 126) ||
                     (key >= KEY_UNICODE_BASE + 128 && key <= KEY_UNICODE_BASE + 0x10ffff);
        if (typed || key == KEY_BACKSPACE || key == KEY_DELETE || key == KEY_CTRL_U) {
            fb->find[0] = '\0';
            fb->find_len = fb->find_cur = 0;
            if (!typed) return FB_QUERY_CHANGED;
        }
    }
    if (fb->focus == 0)
        r = prompt_edit_field(fb->find, (int)sizeof(fb->find), &fb->find_len,
                              &fb->find_cur, key);
    else
        r = prompt_edit_field(fb->repl, (int)sizeof(fb->repl), &fb->repl_len,
                              &fb->repl_cur, key);
    if (r == FIELD_CHANGED) return fb->focus == 0 ? FB_QUERY_CHANGED : FB_NONE;
    if (r == FIELD_MOVED) return FB_NONE;
    return FB_PASS;
}

bool findbar_stale(const FindBar *fb, uint64_t identity, uint64_t revision) {
    return !(fb->key_valid && fb->key_identity == identity &&
             fb->key_revision == revision && fb->key_flags == fb->flags &&
             strcmp(fb->key_query, fb->find) == 0);
}

bool findbar_search(FindBar *fb, const char *text, size_t len,
                    uint64_t identity, uint64_t revision) {
    if (!findbar_stale(fb, identity, revision))
        return false;
    fb->key_valid = true;
    fb->key_identity = identity;
    fb->key_revision = revision;
    fb->key_flags = fb->flags;
    snprintf(fb->key_query, sizeof(fb->key_query), "%s", fb->find);

    fb->error[0] = '\0';
    long n = textops_find_all(text, len, fb->find, fb->flags, NULL, 0,
                              fb->error, sizeof(fb->error));
    fb->count = n < 0 ? 0 : n;
    fb->stored = 0;
    long want = fb->count < FINDBAR_MAX_MATCHES ? fb->count : FINDBAR_MAX_MATCHES;
    if (want > 0) {
        TextMatch *m = realloc(fb->matches, (size_t)want * sizeof(TextMatch));
        if (m) {
            fb->matches = m;
            fb->stored = textops_find_all(text, len, fb->find, fb->flags, m, want, NULL, 0);
            if (fb->stored > want) fb->stored = want;
        }
    }
    if (fb->current >= fb->stored) fb->current = fb->stored ? 0 : -1;
    if (fb->stored == 0) fb->current = -1;
    return true;
}

long findbar_nearest(const FindBar *fb, size_t offset) {
    if (fb->stored <= 0) return -1;
    long lo = 0, hi = fb->stored;
    while (lo < hi) {
        long mid = lo + (hi - lo) / 2;
        if (fb->matches[mid].start < offset) lo = mid + 1;
        else hi = mid;
    }
    return lo < fb->stored ? lo : 0;
}

void findbar_count_text(const FindBar *fb, char *out, size_t cap) {
    if (fb->error[0]) snprintf(out, cap, "Bad regex");
    else if (fb->find_len == 0) snprintf(out, cap, " ");
    else if (fb->count == 0) snprintf(out, cap, "No results");
    else if (fb->current >= 0)
        snprintf(out, cap, "%ld of %ld%s", fb->current + 1, fb->count,
                 fb->count > fb->stored ? "+" : "");
    else snprintf(out, cap, "%ld match%s", fb->count, fb->count == 1 ? "" : "es");
}

int findbar_height(const FindBar *fb) {
    return fb->open ? (fb->show_replace ? 2 : 1) : 0;
}

/* ── Drawing ─────────────────────────────────────────────────── */

typedef struct { char buf[8192]; int len; } Out;

static void o_put(Out *o, const char *s, int n) {
    if (n <= 0 || o->len + n >= (int)sizeof(o->buf)) return;
    memcpy(o->buf + o->len, s, (size_t)n);
    o->len += n;
}

FORGE_PRINTF(2, 3)
static void o_fmt(Out *o, const char *fmt, ...) {
    char tmp[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(tmp, sizeof(tmp), fmt, ap);
    va_end(ap);
    if (n > (int)sizeof(tmp) - 1) n = (int)sizeof(tmp) - 1;
    o_put(o, tmp, n);
}

static void o_colors(Out *o, ThemeColor fg, ThemeColor bg) {
    o_fmt(o, "\x1b[38;2;%u;%u;%um\x1b[48;2;%u;%u;%um", fg.r, fg.g, fg.b, bg.r, bg.g, bg.b);
}

/* Emit at most `cols` columns of s (control characters as '?'). */
static int o_clip(Out *o, const char *s, size_t len, int cols) {
    size_t i = 0;
    int used = 0;
    while (i < len) {
        size_t next = utf8_grapheme_next(s, len, i);
        if (next <= i) break;
        int w = utf8_grapheme_width(s, len, i);
        if (w < 0) w = 0;
        if (used + w > cols) break;
        unsigned char c = (unsigned char)s[i];
        if (c < 0x20 || c == 0x7f) { o_put(o, "?", 1); w = 1; }
        else o_put(o, s + i, (int)(next - i));
        used += w;
        i = next;
    }
    return used;
}

/* Draw a text field `w` columns wide; returns the cursor column offset. */
static int draw_field(Out *o, const char *text, int len, int cursor, int w) {
    int before = (int)utf8_display_width(text, (size_t)cursor);
    const char *shown = text;
    size_t shown_len = (size_t)len;
    /* Scroll the field so the cursor stays visible. */
    while (before > w - 1 && shown_len > 0) {
        size_t next = utf8_grapheme_next(shown, shown_len, 0);
        int gw = utf8_grapheme_width(shown, shown_len, 0);
        shown += next;
        shown_len -= next;
        before -= gw > 0 ? gw : 0;
    }
    int used = o_clip(o, shown, shown_len, w);
    for (; used < w; used++) o_put(o, " ", 1);
    return before;
}

static void draw_toggle(Out *o, const ForgeTheme *t, const char *label, bool on,
                        ThemeColor bg) {
    if (on) o_colors(o, t->bg, t->accent);
    else o_colors(o, t->comment, bg);
    o_fmt(o, " %s ", label);
    o_colors(o, t->fg, bg);
}

void findbar_render(const FindBar *fb, const ForgeTheme *t, int row, int col,
                    int width) {
    if (!fb->open || !t || width < 20) return;
    Out o = {0};
    ThemeColor bg = t->gutter_bg;
    ThemeColor field_bg = t->line_highlight;

    /* Right-hand block: count + toggles on row 1, hints on row 2. */
    char count[48];
    findbar_count_text(fb, count, sizeof(count));
    const int label_w = 10;            /* " Find    " / " Replace " */
    const int toggles_w = 13;          /* " Aa  ab  .* " */
    int count_w = 13;
    int field_w = width - label_w - count_w - toggles_w - 2;
    bool compact = field_w < 12;
    if (compact) {
        count_w = 0;
        field_w = width - label_w - 2 - (width >= 40 ? toggles_w : 0);
    }
    if (field_w < 4) field_w = 4;

    int cursor_row = row, cursor_col = col;

    /* ── Row 1: find ───────────────────────────────────────────── */
    o_fmt(&o, "\x1b[%d;%dH", row, col);
    o_colors(&o, fb->focus == 0 ? t->accent : t->comment, bg);
    o_fmt(&o, "\x1b[1m %-8s\x1b[22m", "Find");
    o_put(&o, " ", 1);
    if (fb->select_all && fb->focus == 0)
        o_colors(&o, t->bg, t->accent);
    else
        o_colors(&o, fb->error[0] ? t->error : t->fg, field_bg);
    int cpos = draw_field(&o, fb->find, fb->find_len, fb->find_cur, field_w);
    if (fb->focus == 0) { cursor_row = row; cursor_col = col + label_w + cpos; }
    o_colors(&o, t->fg, bg);
    o_put(&o, " ", 1);
    int used = label_w + field_w + 1;
    if (count_w > 0) {
        bool none = fb->find_len > 0 && (fb->count == 0 || fb->error[0]);
        o_colors(&o, none ? t->error : t->comment, bg);
        o_fmt(&o, " %-11.11s ", count);
        o_colors(&o, t->fg, bg);
        used += count_w;
    }
    if (!compact || width >= 40) {
        draw_toggle(&o, t, "Aa", fb->flags & TEXTOPS_CASE, bg);
        draw_toggle(&o, t, "ab", fb->flags & TEXTOPS_WORD, bg);
        draw_toggle(&o, t, ".*", fb->flags & TEXTOPS_REGEX, bg);
        o_put(&o, " ", 1);
        used += toggles_w;
    }
    for (; used < width; used++) o_put(&o, " ", 1);

    /* ── Row 2: replace ────────────────────────────────────────── */
    if (fb->show_replace) {
        o_fmt(&o, "\x1b[%d;%dH", row + 1, col);
        o_colors(&o, fb->focus == 1 ? t->accent : t->comment, bg);
        o_fmt(&o, "\x1b[1m %-8s\x1b[22m", "Replace");
        o_put(&o, " ", 1);
        o_colors(&o, t->fg, field_bg);
        int rpos = draw_field(&o, fb->repl, fb->repl_len, fb->repl_cur, field_w);
        if (fb->focus == 1) { cursor_row = row + 1; cursor_col = col + label_w + rpos; }
        o_colors(&o, t->comment, bg);
        o_put(&o, " ", 1);
        int u2 = label_w + field_w + 1;
        const char *hint = " Enter replace · Alt+A all";
        u2 += o_clip(&o, hint, strlen(hint), width - u2);
        for (; u2 < width; u2++) o_put(&o, " ", 1);
    }
    o_put(&o, "\x1b[0m", 4);
    o_fmt(&o, "\x1b[%d;%dH\x1b[?25h", cursor_row, cursor_col);
    if (o.len) (void)write(STDOUT_FILENO, o.buf, (size_t)o.len);
}
