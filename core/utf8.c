#include "utf8.h"
#include <stdbool.h>
#include <wchar.h>
#ifdef HAS_UTF8PROC
#include <utf8proc.h>
#endif

size_t utf8_decode(const char *s, size_t len, uint32_t *codepoint) {
  if (!s || len == 0) {
    if (codepoint) *codepoint = 0xfffd;
    return 0;
  }

  const unsigned char *p = (const unsigned char *)s;
  uint32_t cp;
  size_t n;
  if (p[0] < 0x80) {
    cp = p[0]; n = 1;
  } else if (p[0] >= 0xc2 && p[0] <= 0xdf) {
    cp = p[0] & 0x1f; n = 2;
  } else if (p[0] >= 0xe0 && p[0] <= 0xef) {
    cp = p[0] & 0x0f; n = 3;
  } else if (p[0] >= 0xf0 && p[0] <= 0xf4) {
    cp = p[0] & 0x07; n = 4;
  } else {
    if (codepoint) *codepoint = 0xfffd;
    return 1;
  }

  if (n > len) {
    if (codepoint) *codepoint = 0xfffd;
    return 1;
  }
  for (size_t i = 1; i < n; i++) {
    if ((p[i] & 0xc0) != 0x80) {
      if (codepoint) *codepoint = 0xfffd;
      return 1;
    }
    cp = (cp << 6) | (p[i] & 0x3f);
  }
  if ((n == 3 && cp < 0x800) || (n == 4 && cp < 0x10000) ||
      cp > 0x10ffff || (cp >= 0xd800 && cp <= 0xdfff)) {
    if (codepoint) *codepoint = 0xfffd;
    return 1;
  }
  if (codepoint) *codepoint = cp;
  return n;
}

size_t utf8_encode(uint32_t cp, char out[4]) {
  if (cp > 0x10ffff || (cp >= 0xd800 && cp <= 0xdfff)) cp = 0xfffd;
  if (cp < 0x80) {
    out[0] = (char)cp; return 1;
  }
  if (cp < 0x800) {
    out[0] = (char)(0xc0 | (cp >> 6));
    out[1] = (char)(0x80 | (cp & 0x3f)); return 2;
  }
  if (cp < 0x10000) {
    out[0] = (char)(0xe0 | (cp >> 12));
    out[1] = (char)(0x80 | ((cp >> 6) & 0x3f));
    out[2] = (char)(0x80 | (cp & 0x3f)); return 3;
  }
  out[0] = (char)(0xf0 | (cp >> 18));
  out[1] = (char)(0x80 | ((cp >> 12) & 0x3f));
  out[2] = (char)(0x80 | ((cp >> 6) & 0x3f));
  out[3] = (char)(0x80 | (cp & 0x3f)); return 4;
}

size_t utf8_next(const char *s, size_t len, size_t offset) {
  if (offset >= len) return len;
  size_t n = utf8_decode(s + offset, len - offset, NULL);
  return offset + (n ? n : 1);
}

size_t utf8_prev(const char *s, size_t len, size_t offset) {
  if (!s || offset == 0) return 0;
  if (offset > len) offset = len;
  size_t candidate = offset - 1;
  while (candidate > 0 && (((unsigned char)s[candidate] & 0xc0) == 0x80))
    candidate--;
  if (utf8_next(s, len, candidate) == offset) return candidate;
  return offset - 1;
}

#ifndef HAS_UTF8PROC
static bool is_grapheme_extend(uint32_t cp) {
  return (cp >= 0x0300 && cp <= 0x036f) || (cp >= 0x0483 && cp <= 0x0489) ||
         (cp >= 0x0591 && cp <= 0x05bd) || cp == 0x05bf ||
         (cp >= 0x05c1 && cp <= 0x05c2) || (cp >= 0x0610 && cp <= 0x061a) ||
         (cp >= 0x064b && cp <= 0x065f) || cp == 0x0670 ||
         (cp >= 0x06d6 && cp <= 0x06ed) || (cp >= 0x0711 && cp <= 0x0711) ||
         (cp >= 0x0730 && cp <= 0x074a) || (cp >= 0x07a6 && cp <= 0x07b0) ||
         (cp >= 0x0816 && cp <= 0x082d) || (cp >= 0x08d3 && cp <= 0x0903) ||
         (cp >= 0x093a && cp <= 0x094f) || (cp >= 0x1ab0 && cp <= 0x1aff) ||
         (cp >= 0x1dc0 && cp <= 0x1dff) || (cp >= 0x20d0 && cp <= 0x20ff) ||
         (cp >= 0xfe00 && cp <= 0xfe0f) || (cp >= 0xfe20 && cp <= 0xfe2f) ||
         (cp >= 0x1f3fb && cp <= 0x1f3ff) ||
         (cp >= 0xe0100 && cp <= 0xe01ef);
}
#endif

static bool is_regional_indicator(uint32_t cp) {
  return cp >= 0x1f1e6 && cp <= 0x1f1ff;
}

size_t utf8_grapheme_next(const char *s, size_t len, size_t offset) {
  if (!s || offset >= len) return len;
  uint32_t prev;
  size_t n = utf8_decode(s + offset, len - offset, &prev);
  if (!n) return len;
  size_t pos = offset + n;
#ifdef HAS_UTF8PROC
  int32_t state = 0;
  while (pos < len) {
    uint32_t next;
    size_t next_n = utf8_decode(s + pos, len - pos, &next);
    if (!next_n || utf8proc_grapheme_break_stateful((utf8proc_int32_t)prev,
            (utf8proc_int32_t)next, &state)) break;
    pos += next_n;
    prev = next;
  }
#else
  unsigned regional_count = is_regional_indicator(prev) ? 1u : 0u;
  while (pos < len) {
    uint32_t next;
    size_t next_n = utf8_decode(s + pos, len - pos, &next);
    if (!next_n) break;
    bool join = is_grapheme_extend(next) || next == 0x200d || prev == 0x200d ||
                (prev == '\r' && next == '\n') ||
                (is_regional_indicator(prev) && is_regional_indicator(next) &&
                 (regional_count & 1u));
    if (!join) break;
    pos += next_n;
    if (is_regional_indicator(next)) regional_count++;
    else if (next != 0x200d && !is_grapheme_extend(next)) regional_count = 0;
    prev = next;
  }
#endif
  return pos;
}

size_t utf8_grapheme_prev(const char *s, size_t len, size_t offset) {
  if (!s || offset == 0) return 0;
  if (offset > len) offset = len;
  size_t prev = 0;
  for (size_t pos = 0; pos < offset;) {
    size_t next = utf8_grapheme_next(s, len, pos);
    if (next >= offset) return pos;
    prev = pos;
    pos = next;
  }
  return prev;
}

int utf8_codepoint_width(uint32_t cp) {
  if (cp == 0) return 0;
  if (cp > 0x10ffff || (cp >= 0xd800 && cp <= 0xdfff)) return 1;
#ifdef HAS_UTF8PROC
  int width = utf8proc_charwidth((utf8proc_int32_t)cp);
#elif defined(_WIN32)
  int width = -1;    /* no wcwidth in the Windows C runtime: the ranges below decide */
#else
  int width = wcwidth((wchar_t)cp);
#endif
  if (width >= 0) return width;
  /* C locale fallback: combining marks are zero cells; East Asian and
     emoji ranges are typically two cells. Ambiguous-width glyphs stay one. */
  if ((cp >= 0x0300 && cp <= 0x036f) || (cp >= 0x1ab0 && cp <= 0x1aff) ||
      (cp >= 0x1dc0 && cp <= 0x1dff) || (cp >= 0x20d0 && cp <= 0x20ff) ||
      (cp >= 0xfe00 && cp <= 0xfe0f) || (cp >= 0xfe20 && cp <= 0xfe2f) ||
      (cp >= 0xe0100 && cp <= 0xe01ef)) return 0;
  if ((cp >= 0x1100 && cp <= 0x115f) || cp == 0x2329 || cp == 0x232a ||
      (cp >= 0x2e80 && cp <= 0xa4cf) || (cp >= 0xac00 && cp <= 0xd7a3) ||
      (cp >= 0xf900 && cp <= 0xfaff) || (cp >= 0xfe10 && cp <= 0xfe6f) ||
      (cp >= 0xff00 && cp <= 0xff60) || (cp >= 0xffe0 && cp <= 0xffe6) ||
      (cp >= 0x1f300 && cp <= 0x1faff) || (cp >= 0x20000 && cp <= 0x3fffd))
    return 2;
  return 1;
}

int utf8_grapheme_width(const char *s, size_t len, size_t offset) {
  if (!s || offset >= len) return 0;
  size_t end = utf8_grapheme_next(s, len, offset);
  int width = 0;
  bool emoji_join = false;
  for (size_t pos = offset; pos < end;) {
    uint32_t cp;
    size_t n = utf8_decode(s + pos, end - pos, &cp);
    if (!n) break;
    if (cp == 0x200d || is_regional_indicator(cp) ||
        (cp >= 0x1f000 && cp <= 0x1faff)) emoji_join = true;
    int w = utf8_codepoint_width(cp);
    if (w > width) width = w;
    pos += n;
  }
  return emoji_join && width > 0 ? 2 : width;
}

bool utf8_is_word_at(const char *s, size_t len, size_t offset) {
  if (!s || offset >= len) return false;
  uint32_t cp;
  if (!utf8_decode(s + offset, len - offset, &cp)) return false;
  if (cp == '_' || (cp >= 'a' && cp <= 'z') || (cp >= 'A' && cp <= 'Z') ||
      (cp >= '0' && cp <= '9')) return true;
#ifdef HAS_UTF8PROC
  utf8proc_category_t category = utf8proc_category((utf8proc_int32_t)cp);
  return category == UTF8PROC_CATEGORY_LU || category == UTF8PROC_CATEGORY_LL ||
         category == UTF8PROC_CATEGORY_LT || category == UTF8PROC_CATEGORY_LM ||
         category == UTF8PROC_CATEGORY_LO || category == UTF8PROC_CATEGORY_MN ||
         category == UTF8PROC_CATEGORY_MC || category == UTF8PROC_CATEGORY_ME ||
         category == UTF8PROC_CATEGORY_ND || category == UTF8PROC_CATEGORY_NL ||
         category == UTF8PROC_CATEGORY_NO || category == UTF8PROC_CATEGORY_PC;
#else
  /* In the fallback, treat non-ASCII letters/numbers and attached marks as
     word characters; exclude Unicode whitespace and common punctuation. */
  if (cp < 0x80) return false;
  if (cp == 0x00a0 || cp == 0x1680 || (cp >= 0x2000 && cp <= 0x206f) ||
      cp == 0x2028 || cp == 0x2029 || cp == 0x202f || cp == 0x205f ||
      cp == 0x3000 || (cp >= 0x3001 && cp <= 0x303f) ||
      (cp >= 0xfe10 && cp <= 0xfe1f) || (cp >= 0xff01 && cp <= 0xff0f) ||
      (cp >= 0xff1a && cp <= 0xff20) || (cp >= 0xff3b && cp <= 0xff40) ||
      (cp >= 0xff5b && cp <= 0xff65)) return false;
  return true;
#endif
}

static int g_tab_width = 4;

void utf8_set_tab_width(int width) {
  g_tab_width = width >= 1 && width <= 16 ? width : 4;
}

int utf8_tab_width(void) { return g_tab_width; }

int utf8_cell_width_at(const char *s, size_t len, size_t offset, size_t col) {
  if (!s || offset >= len) return 0;
  if (s[offset] == '\t') return g_tab_width - (int)(col % (size_t)g_tab_width);
  return utf8_grapheme_width(s, len, offset);
}

size_t utf8_display_width(const char *s, size_t len) {
  size_t cells = 0;
  for (size_t i = 0; i < len;) {
    size_t next = utf8_grapheme_next(s, len, i);
    if (next <= i) break;
    int width = utf8_cell_width_at(s, len, i, cells);
    if (width > 0) cells += (size_t)width;
    i = next;
  }
  return cells;
}

size_t utf8_display_col(const char *s, size_t len, size_t byte_offset) {
  if (byte_offset > len) byte_offset = len;
  size_t cells = 0;
  for (size_t i = 0; i < byte_offset;) {
    size_t next = utf8_grapheme_next(s, len, i);
    if (next <= i || next > byte_offset) break;
    int width = utf8_cell_width_at(s, len, i, cells);
    if (width > 0) cells += (size_t)width;
    i = next;
  }
  return cells;
}

size_t utf8_byte_col(const char *s, size_t len, size_t display_col) {
  size_t cells = 0;
  for (size_t i = 0; i < len;) {
    size_t next = utf8_grapheme_next(s, len, i);
    if (next <= i) break;
    int width = utf8_cell_width_at(s, len, i, cells);
    if (width > 0 && cells + (size_t)width > display_col) return i;
    if (width > 0) cells += (size_t)width;
    i = next;
  }
  return len;
}

size_t utf8_utf16_col(const char *s, size_t len, size_t byte_offset) {
  if (byte_offset > len) byte_offset = len;
  size_t units = 0;
  for (size_t i = 0; i < byte_offset;) {
    uint32_t cp;
    size_t n = utf8_decode(s + i, len - i, &cp);
    if (!n || i + n > byte_offset) break;
    units += cp > 0xffff ? 2 : 1;
    i += n;
  }
  return units;
}

size_t utf8_byte_from_utf16_col(const char *s, size_t len, size_t utf16_col) {
  size_t units = 0;
  for (size_t i = 0; i < len;) {
    uint32_t cp;
    size_t n = utf8_decode(s + i, len - i, &cp);
    if (!n) break;
    size_t add = cp > 0xffff ? 2 : 1;
    if (units + add > utf16_col) return i;
    units += add;
    i += n;
  }
  return len;
}
