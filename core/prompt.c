#include "prompt.h"
#include "compat.h"
#include "input.h"
#include "utf8.h"
#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

void prompt_close(Prompt *p) {
    p->active = false;
    p->text_mode = false;
    p->choice_count = 0;
    p->input_len = 0;
    p->cursor = 0;
    p->input[0] = '\0';
}

void prompt_open_choice(Prompt *p, int kind, int target, const char *message,
                        const char *choices) {
    prompt_close(p);
    p->active = true;
    p->kind = kind;
    p->target = target;
    p->choice = 0;
    snprintf(p->message, sizeof(p->message), "%s", message ? message : "");
    const char *s = choices ? choices : "";
    while (*s && p->choice_count < PROMPT_MAX_CHOICES) {
        const char *bar = strchr(s, '|');
        size_t n = bar ? (size_t)(bar - s) : strlen(s);
        if (n >= 3 && s[1] == ':') {
            PromptChoice *c = &p->choices[p->choice_count++];
            c->key = (char)tolower((unsigned char)s[0]);
            size_t ln = n - 2;
            if (ln >= sizeof(c->label)) ln = sizeof(c->label) - 1;
            memcpy(c->label, s + 2, ln);
            c->label[ln] = '\0';
        }
        if (!bar) break;
        s = bar + 1;
    }
}

void prompt_open_text(Prompt *p, int kind, int target, const char *label,
                      const char *initial) {
    prompt_close(p);
    p->active = true;
    p->text_mode = true;
    p->kind = kind;
    p->target = target;
    snprintf(p->message, sizeof(p->message), "%s", label ? label : "");
    snprintf(p->input, sizeof(p->input), "%s", initial ? initial : "");
    p->input_len = (int)strlen(p->input);
    p->cursor = p->input_len;
}

int prompt_edit_field(char *buf, int cap, int *len, int *cursor, int key) {
    int L = *len, c = *cursor;
    if (key == KEY_BACKSPACE || key == KEY_CTRL_H) {
        if (c == 0) return FIELD_MOVED;
        size_t prev = utf8_grapheme_prev(buf, (size_t)L, (size_t)c);
        memmove(buf + prev, buf + c, (size_t)(L - c + 1));
        *len = L - (c - (int)prev);
        *cursor = (int)prev;
        return FIELD_CHANGED;
    }
    if (key == KEY_DELETE) {
        if (c >= L) return FIELD_MOVED;
        size_t next = utf8_grapheme_next(buf, (size_t)L, (size_t)c);
        memmove(buf + c, buf + next, (size_t)(L - (int)next + 1));
        *len = L - ((int)next - c);
        return FIELD_CHANGED;
    }
    if (key == KEY_ARROW_LEFT) {
        if (c > 0) *cursor = (int)utf8_grapheme_prev(buf, (size_t)L, (size_t)c);
        return FIELD_MOVED;
    }
    if (key == KEY_ARROW_RIGHT) {
        if (c < L) *cursor = (int)utf8_grapheme_next(buf, (size_t)L, (size_t)c);
        return FIELD_MOVED;
    }
    if (key == KEY_HOME || key == KEY_CTRL_A) { *cursor = 0; return FIELD_MOVED; }
    if (key == KEY_END || key == KEY_CTRL_E) { *cursor = L; return FIELD_MOVED; }
    if (key == KEY_CTRL_U) {
        if (c == 0) return FIELD_MOVED;
        memmove(buf, buf + c, (size_t)(L - c + 1));
        *len = L - c;
        *cursor = 0;
        return FIELD_CHANGED;
    }
    char enc[4];
    int n = 0;
    if (key >= 32 && key <= 126) {
        enc[0] = (char)key;
        n = 1;
    } else if (key >= KEY_UNICODE_BASE + 128 && key <= KEY_UNICODE_BASE + 0x10ffff) {
        n = (int)utf8_encode((uint32_t)(key - KEY_UNICODE_BASE), enc);
    } else {
        return FIELD_IGNORED;
    }
    if (L + n >= cap) return FIELD_MOVED;
    memmove(buf + c + n, buf + c, (size_t)(L - c + 1));
    memcpy(buf + c, enc, (size_t)n);
    *len = L + n;
    *cursor = c + n;
    return FIELD_CHANGED;
}

PromptResult prompt_handle_key(Prompt *p, int key) {
    if (!p->active) return PROMPT_RESULT_NONE;
    if (key == KEY_ESC || key == KEY_CTRL_C || key == KEY_CTRL_G) {
        p->active = false;
        return PROMPT_RESULT_CANCEL;
    }
    if (!p->text_mode) {
        int k = key;
        if (k >= 'A' && k <= 'Z') k = tolower(k);
        for (int i = 0; i < p->choice_count; i++) {
            if (p->choices[i].key == k) {
                p->choice = p->choices[i].key;
                p->active = false;
                return PROMPT_RESULT_CHOICE;
            }
        }
        if ((key == '\r' || key == '\n') && p->choice_count > 0) {
            p->choice = p->choices[0].key;
            p->active = false;
            return PROMPT_RESULT_CHOICE;
        }
        return PROMPT_RESULT_NONE;
    }

    if (key == '\r' || key == '\n') {
        p->active = false;
        return PROMPT_RESULT_SUBMIT;
    }
    (void)prompt_edit_field(p->input, (int)sizeof(p->input), &p->input_len,
                            &p->cursor, key);
    return PROMPT_RESULT_NONE;
}

static void out(const char *s, size_t n) {
    if (n) (void)write(STDOUT_FILENO, s, n);
}

FORGE_PRINTF(1, 2)
static void outf(const char *fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n > 0) out(buf, (size_t)(n < (int)sizeof(buf) ? n : (int)sizeof(buf) - 1));
}

/* Append at most `cols` display columns of s; returns columns used. */
static int out_clipped(const char *s, int cols) {
    size_t len = strlen(s);
    size_t i = 0;
    int used = 0;
    while (i < len) {
        size_t next = utf8_grapheme_next(s, len, i);
        if (next <= i) break;
        int w = utf8_grapheme_width(s, len, i);
        if (w < 0) w = 0;
        if (used + w > cols) break;
        unsigned char c = (unsigned char)s[i];
        if (c < 0x20 || c == 0x7f) out("?", 1);
        else out(s + i, next - i);
        used += w;
        i = next;
    }
    return used;
}

void prompt_render(const Prompt *p, const ForgeTheme *t, int row, int width) {
    if (!p->active || width <= 0 || row <= 0) return;
    outf("\x1b[%d;1H", row);
    if (t) {
        outf("\x1b[48;2;%u;%u;%um\x1b[38;2;%u;%u;%um",
             t->statusbar_accent.r, t->statusbar_accent.g, t->statusbar_accent.b,
             t->statusbar_bg.r, t->statusbar_bg.g, t->statusbar_bg.b);
    } else {
        out("\x1b[7m", 4);
    }
    int used = 0;
    out(" ", 1); used++;
    used += out_clipped(p->message, width - used - 1);
    out(" ", 1); used++;
    if (t) {
        outf("\x1b[48;2;%u;%u;%um\x1b[38;2;%u;%u;%um",
             t->statusbar_bg.r, t->statusbar_bg.g, t->statusbar_bg.b,
             t->statusbar_fg.r, t->statusbar_fg.g, t->statusbar_fg.b);
    }
    int cursor_col = -1;
    if (p->text_mode) {
        out(" ", 1); used++;
        char before[PROMPT_INPUT_MAX];
        memcpy(before, p->input, (size_t)p->cursor);
        before[p->cursor] = '\0';
        int avail = width - used - 1;
        if (avail < 0) avail = 0;
        int bw = (int)utf8_display_width(before, strlen(before));
        const char *shown = p->input;
        /* Keep the cursor visible for long input by dropping the head. */
        while (bw > avail && *shown) {
            size_t len = strlen(shown);
            size_t next = utf8_grapheme_next(shown, len, 0);
            int w = utf8_grapheme_width(shown, len, 0);
            shown += next;
            bw -= w > 0 ? w : 0;
        }
        cursor_col = used + bw + 1;
        used += out_clipped(shown, avail);
    } else {
        for (int i = 0; i < p->choice_count && used < width; i++) {
            char item[80];
            snprintf(item, sizeof(item), " [%c] %s ", p->choices[i].key, p->choices[i].label);
            used += out_clipped(item, width - used);
        }
    }
    while (used < width) { out(" ", 1); used++; }
    out("\x1b[0m", 4);
    if (cursor_col > 0) outf("\x1b[%d;%dH\x1b[?25h", row, cursor_col);
}
