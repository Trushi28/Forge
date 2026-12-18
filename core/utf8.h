#ifndef FORGE_UTF8_H
#define FORGE_UTF8_H

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

/* Decode one UTF-8 scalar. Invalid input consumes one byte and returns U+FFFD. */
size_t utf8_decode(const char *s, size_t len, uint32_t *codepoint);
size_t utf8_encode(uint32_t codepoint, char out[4]);
size_t utf8_next(const char *s, size_t len, size_t offset);
size_t utf8_prev(const char *s, size_t len, size_t offset);

/* Grapheme-cluster boundaries (UAX #29; utf8proc when available, otherwise
   an editor-oriented fallback covering combining marks, emoji ZWJ and flags). */
size_t utf8_grapheme_next(const char *s, size_t len, size_t offset);
size_t utf8_grapheme_prev(const char *s, size_t len, size_t offset);
int    utf8_grapheme_width(const char *s, size_t len, size_t offset);
bool   utf8_is_word_at(const char *s, size_t len, size_t offset);

/* Terminal-cell width and conversions between byte and display columns. */
int    utf8_codepoint_width(uint32_t codepoint);
size_t utf8_display_width(const char *s, size_t len);
size_t utf8_display_col(const char *s, size_t len, size_t byte_offset);
size_t utf8_byte_col(const char *s, size_t len, size_t display_col);
/* Tabs advance to the next multiple of the tab width (default 4). The
   display/byte column helpers above honour it; set it to the width of the
   buffer being measured or drawn. */
void   utf8_set_tab_width(int width);
int    utf8_tab_width(void);
/* Width of the grapheme at offset when it starts at display column `col`
   (only differs from utf8_grapheme_width for '\t'). */
int    utf8_cell_width_at(const char *s, size_t len, size_t offset, size_t col);
size_t utf8_utf16_col(const char *s, size_t len, size_t byte_offset);
size_t utf8_byte_from_utf16_col(const char *s, size_t len, size_t utf16_col);

#endif
