#include "wrap.h"
#include "utf8.h"
#include <stdbool.h>
#include <stdlib.h>

#define NO_BREAK ((size_t)-1)

static size_t next_cluster(const char *s, size_t len, size_t i) {
    size_t n = utf8_grapheme_next(s, len, i);
    return n > i ? n : i + 1;
}

int wrap_row_width(const char *s, size_t len, size_t start, size_t end) {
    int col = 0;
    if (end > len) end = len;
    for (size_t i = start; i < end;) {
        int w = utf8_cell_width_at(s, len, i, (size_t)col);
        if (w > 0) col += w;
        i = next_cluster(s, len, i);
    }
    return col;
}

int wrap_line(const char *s, size_t len, int width, size_t *starts, int max) {
    if (width < 1) width = 1;
    int rows = 0;
#define PUSH(off) do { if (starts && rows < max) starts[rows] = (off); rows++; } while (0)
    PUSH(0);
    size_t row_start = 0;
    size_t last_break = NO_BREAK;  /* offset just after a space in this row */
    int col = 0;
    size_t i = 0;
    while (i < len) {
        size_t next = next_cluster(s, len, i);
        int w = utf8_cell_width_at(s, len, i, (size_t)col);
        if (w < 0) w = 0;
        if (col > 0 && col + w > width) {
            if (s[i] == ' ' && col <= width) {
                /* Hang one space at the end of the row, break after it. */
                col += w;
                i = next;
                last_break = i;
                continue;
            }
            size_t brk = (last_break != NO_BREAK && last_break > row_start && last_break <= i)
                             ? last_break : i;
            PUSH(brk);
            row_start = brk;
            last_break = NO_BREAK;
            col = wrap_row_width(s, len, brk, i);
            continue; /* re-place cluster i on the new row */
        }
        col += w;
        if (s[i] == ' ' || s[i] == '\t') last_break = next;
        i = next;
    }
    if (col >= width) PUSH(len);
#undef PUSH
    return rows;
}

/* Row starts for one line; small lines use the stack buffer. */
static size_t *row_starts(const char *s, size_t len, int width, size_t *stack,
                          int stack_cap, int *rows) {
    int n = wrap_line(s, len, width, stack, stack_cap);
    *rows = n;
    if (n <= stack_cap) return stack;
    size_t *heap = malloc((size_t)n * sizeof(size_t));
    if (!heap) {
        *rows = stack_cap;
        return stack;
    }
    wrap_line(s, len, width, heap, n);
    return heap;
}

void wrap_locate(const char *s, size_t len, int width, size_t byte,
                 int *row, int *col) {
    if (width < 1) width = 1;
    if (byte > len) byte = len;
    size_t stack[64];
    int n = 0;
    size_t *st = row_starts(s, len, width, stack, 64, &n);
    int r = 0;
    for (int k = 1; k < n; k++) {
        if (st[k] <= byte) r = k;
        else break;
    }
    int c = wrap_row_width(s, len, st[r], byte);
    if (c >= width && byte < len) c = width - 1;
    if (st != stack) free(st);
    *row = r;
    *col = c;
}

size_t wrap_byte_at(const char *s, size_t len, int width, int row, int col) {
    if (width < 1) width = 1;
    size_t stack[64];
    int n = 0;
    size_t *st = row_starts(s, len, width, stack, 64, &n);
    if (row < 0) row = 0;
    if (row >= n) row = n - 1;
    if (col < 0) col = 0;
    size_t start = st[row];
    bool last = row == n - 1;
    size_t end = last ? len : st[row + 1];
    if (st != stack) free(st);

    int c = 0;
    size_t i = start, prev = start;
    while (i < end) {
        int w = utf8_cell_width_at(s, len, i, (size_t)c);
        if (w < 0) w = 0;
        if (c + w > col) return i;
        c += w;
        prev = i;
        i = next_cluster(s, len, i);
    }
    /* Past the end of the row: the last row may sit at end of line, other
       rows stay on their last cluster so the cursor stays on this row. */
    if (last) return end;
    return end > start ? prev : start;
}
