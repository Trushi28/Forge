#ifndef FORGE_WRAP_H
#define FORGE_WRAP_H

/* Soft wrap: how one logical line splits into visual rows of `width`
   display columns. Every logical <-> screen conversion goes through here
   so rendering, cursor movement and mouse clicks agree.

   Rules
   - A row holds at most `width` columns. Rows break after the last space
     or tab that fits; a word longer than a row breaks before the
     character that does not fit. A single space that would overflow a
     row hangs at its end (it is not drawn past the edge).
   - A grapheme wider than the whole row is still placed on an empty row,
     so wrapping always makes progress.
   - Tab stops restart at column 0 on every row.
   - A byte offset belongs to the last row whose start is <= the offset:
     a break offset is shown at column 0 of the following row.
   - If the last row is completely full, an extra empty row is added so
     the end-of-line cursor always has a cell to sit in. */

#include <stddef.h>

/* Number of visual rows (always >= 1). Stores the start offset of the
   first min(rows, max) rows in starts[] (starts may be NULL). */
int    wrap_line(const char *s, size_t len, int width, size_t *starts, int max);

/* Visual row and column (within that row) of byte offset `byte`. The
   column is clamped to width-1 for a hanging space. */
void   wrap_locate(const char *s, size_t len, int width, size_t byte,
                   int *row, int *col);

/* Byte offset at display column `col` of visual row `row` (both clamped).
   On a row that is not the last, the result stays inside the row (it never
   returns the next row's start). */
size_t wrap_byte_at(const char *s, size_t len, int width, int row, int col);

/* Display width of bytes [start, end) laid out from column 0 of a row. */
int    wrap_row_width(const char *s, size_t len, size_t start, size_t end);

#endif
