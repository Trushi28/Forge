#include "lspedit.h"
#include "utf8.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

size_t lspedit_offset(const char *text, size_t len, int line, int utf16_col) {
    size_t pos = 0;
    for (int l = 0; l < line; l++) {
        const char *nl = memchr(text + pos, '\n', len - pos);
        if (!nl) return len;               /* past the last line: end of text */
        pos = (size_t)(nl - text) + 1;
    }
    const char *nl = memchr(text + pos, '\n', len - pos);
    size_t line_len = nl ? (size_t)(nl - (text + pos)) : len - pos;
    if (utf16_col <= 0) return pos;
    size_t b = utf8_byte_from_utf16_col(text + pos, line_len, (size_t)utf16_col);
    return pos + (b > line_len ? line_len : b);
}

typedef struct {
    size_t start, end;
    const char *text;
    size_t text_len;
    int order;
} Span;

static int span_cmp(const void *a, const void *b) {
    const Span *x = a, *y = b;
    if (x->start != y->start) return x->start < y->start ? -1 : 1;
    return x->order - y->order;   /* same start: keep the server's order */
}

char *lspedit_apply(const char *text, size_t len, const LSPWorkspaceEdit *we,
                    const char *uri, size_t *out_len, char *err, size_t errcap) {
    if (err && errcap) err[0] = '\0';
    int n = 0;
    for (int i = 0; we && i < we->count; i++)
        if (!uri || strcmp(we->edits[i].uri, uri) == 0) n++;
    Span *spans = calloc(n ? (size_t)n : 1, sizeof(Span));
    if (!spans) {
        if (err) snprintf(err, errcap, "out of memory");
        return NULL;
    }
    int k = 0;
    for (int i = 0; we && i < we->count; i++) {
        const LSPTextEdit *e = &we->edits[i];
        if (uri && strcmp(e->uri, uri) != 0) continue;
        Span *s = &spans[k];
        s->start = lspedit_offset(text, len, e->start_line, e->start_col);
        s->end = lspedit_offset(text, len, e->end_line, e->end_col);
        if (s->end < s->start) {
            free(spans);
            if (err) snprintf(err, errcap, "edit %d has its end before its start", i + 1);
            return NULL;
        }
        s->text = e->new_text ? e->new_text : "";
        s->text_len = strlen(s->text);
        s->order = k++;
    }
    qsort(spans, (size_t)n, sizeof(Span), span_cmp);
    size_t total = len;
    for (int i = 0; i < n; i++) {
        if (i > 0 && spans[i].start < spans[i - 1].end) {
            free(spans);
            if (err) snprintf(err, errcap, "the server sent overlapping edits");
            return NULL;
        }
        total = total - (spans[i].end - spans[i].start) + spans[i].text_len;
    }
    char *out = malloc(total + 1);
    if (!out) {
        free(spans);
        if (err) snprintf(err, errcap, "out of memory");
        return NULL;
    }
    size_t o = 0, at = 0;
    for (int i = 0; i < n; i++) {
        memcpy(out + o, text + at, spans[i].start - at);
        o += spans[i].start - at;
        memcpy(out + o, spans[i].text, spans[i].text_len);
        o += spans[i].text_len;
        at = spans[i].end;
    }
    memcpy(out + o, text + at, len - at);
    o += len - at;
    out[o] = '\0';
    free(spans);
    if (out_len) *out_len = o;
    return out;
}
