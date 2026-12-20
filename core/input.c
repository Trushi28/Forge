#include "input.h"
#include <poll.h>
#include <strings.h>
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "utf8.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#ifdef _WIN32
#include "win_console.h"
#else
#include <sys/ioctl.h>
#include <termios.h>
#endif

/* ── Mouse coordinate globals ───────────────────────────────── */
int g_mouse_x = 0;
int g_mouse_y = 0;

/* ── Terminal state ─────────────────────────────────────────── */
#ifndef _WIN32
static struct termios orig_termios;
#endif
static unsigned char pending_input[4];
static int pending_input_count;

/* Bytes normally come from stdin; input_parse_bytes() swaps in a memory
   source so the escape-sequence parser can be unit tested. */
static const unsigned char *mem_src;
static int mem_len, mem_pos;

static int src_read(void *out, int n) {
  if (mem_src) {
    int avail = mem_len - mem_pos;
    if (avail <= 0) return 0;
    if (n > avail) n = avail;
    memcpy(out, mem_src + mem_pos, (size_t)n);
    mem_pos += n;
    return n;
  }
#ifdef _WIN32
  return win_console_read(out, n, 100);      /* VTIME=1 below: 100 ms */
#else
  return (int)read(STDIN_FILENO, out, (size_t)n);
#endif
}

static int read_input_byte(unsigned char *out) {
  if (pending_input_count > 0) {
    *out = pending_input[0];
    memmove(pending_input, pending_input + 1, (size_t)--pending_input_count);
    return 1;
  }
  return src_read(out, 1);
}

static void push_input_bytes(const unsigned char *bytes, int count) {
  while (count-- > 0 && pending_input_count < (int)sizeof(pending_input)) {
    memmove(pending_input + 1, pending_input, (size_t)pending_input_count);
    pending_input[0] = bytes[count];
    pending_input_count++;
  }
}

void input_disable_raw_mode(void) {
#ifdef _WIN32
  win_console_restore();
#else
  tcsetattr(STDIN_FILENO, TCSAFLUSH, &orig_termios);
#endif
}

/* When the terminal's erase character is ^H, byte 8 is Backspace rather
   than Ctrl+H. */
static bool erase_is_ctrl_h;

void input_set_erase_is_ctrl_h(bool on) { erase_is_ctrl_h = on; }

void input_enable_raw_mode(void) {
#ifdef _WIN32
  if (!win_console_raw()) {
    fprintf(stderr, "forge: needs a console (Windows Terminal, cmd or PowerShell)\n");
    exit(1);
  }
  atexit(input_disable_raw_mode);
  return;
#endif
#ifndef _WIN32
  if (tcgetattr(STDIN_FILENO, &orig_termios) == -1)
    exit(1);
  erase_is_ctrl_h = orig_termios.c_cc[VERASE] == 8;
  atexit(input_disable_raw_mode);

  struct termios raw = orig_termios;
  raw.c_lflag &= ~(ECHO | ICANON | IEXTEN | ISIG);
  raw.c_iflag &= ~(IXON | ICRNL | BRKINT | INPCK | ISTRIP);
  raw.c_cflag |= CS8;
  raw.c_oflag &= ~OPOST;
  /* VMIN=0, VTIME=1: non-blocking read with 100 ms timeout.
     This lets the main loop poll LSP/IPC between keypresses
     and re-render when async results arrive.                 */
  raw.c_cc[VMIN] = 0;
  raw.c_cc[VTIME] = 1;
  if (tcsetattr(STDIN_FILENO, TCSAFLUSH, &raw) == -1)
    exit(1);
#endif
}

/* ── Mouse support ──────────────────────────────────────────── */
void input_enable_mouse(void) {
  /* Enable X10 mouse (click) + SGR extended mouse (>220 columns) */
  (void)write(STDOUT_FILENO, "\x1b[?1000h", 8);
  (void)write(STDOUT_FILENO, "\x1b[?1002h", 8);   /* motion while a button is held */
  (void)write(STDOUT_FILENO, "\x1b[?1006h", 8);
}

void input_disable_mouse(void) {
  (void)write(STDOUT_FILENO, "\x1b[?1006l", 8);
  (void)write(STDOUT_FILENO, "\x1b[?1002l", 8);
  (void)write(STDOUT_FILENO, "\x1b[?1000l", 8);
}

void input_enable_focus_events(void) {
  (void)write(STDOUT_FILENO, "\x1b[?1004h", 8);
}

void input_disable_focus_events(void) {
  (void)write(STDOUT_FILENO, "\x1b[?1004l", 8);
}

/* ── Escape sequence parser ─────────────────────────────────── */

/* Read bytes into seq[] until we hit a CSI terminator character
   (letter or '~') or run out of buffer / time.
   Returns number of bytes read.                                */
static int read_escape_seq(char *seq, int maxlen) {
  int n = 0;
  while (n < maxlen - 1) {
    int r = src_read(&seq[n], 1);
    if (r != 1)
      break; /* timeout / error         */
    char c = seq[n++];
    /* CSI terminators: letters and '~'. Stop after we see one. */
    if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '~')
      break;
  }
  seq[n] = '\0';
  return n;
}

/* Read exactly `need` bytes (used for X10 mouse coordinates). */
static int read_exact(char *buf, int need) {
  int got = 0;
  while (got < need) {
    int r = src_read(buf + got, need - got);
    if (r <= 0)
      break;
    got += r;
  }
  return got;
}

/* Parse an integer from *pp, advancing the pointer. */
static int parse_int(const char **pp) {
  int v = 0;
  while (**pp >= '0' && **pp <= '9')
    v = v * 10 + (*(*pp)++ - '0');
  return v;
}

static int handle_csi(const char *seq, int slen) {
  if (slen == 0)
    return KEY_ESC;

  /* ── X10 mouse: ESC [ M b x y ──────────────────────────── */
  if (seq[0] == 'M' && slen == 1) {
    char mb[3];
    if (read_exact(mb, 3) == 3) {
      int btn = (unsigned char)mb[0] - 32;
      g_mouse_x = (int)((unsigned char)mb[1]) - 33;
      g_mouse_y = (int)((unsigned char)mb[2]) - 33;
      if (g_mouse_x < 0)
        g_mouse_x = 0;
      if (g_mouse_y < 0)
        g_mouse_y = 0;
      if (btn == 64)
        return KEY_MOUSE_SCROLL_UP;
      if (btn == 65)
        return KEY_MOUSE_SCROLL_DOWN;
      if (btn == 0)
        return KEY_MOUSE_LEFT;
      if (btn == 2)
        return KEY_MOUSE_RIGHT;
    }
    return 0; /* release or unknown — ignore */
  }

  /* ── SGR mouse: ESC [ < btn ; x ; y M/m ────────────────── */
  if (seq[0] == '<') {
    const char *p = seq + 1;
    int btn = parse_int(&p);
    if (*p == ';')
      p++;
    int mx = parse_int(&p);
    if (*p == ';')
      p++;
    int my = parse_int(&p);
    char fin = *p; /* 'M' = press, 'm' = release */
    if (fin == 'm' && btn == 0) {
      g_mouse_x = mx - 1;
      g_mouse_y = my - 1;
      return KEY_MOUSE_UP;
    }
    if (fin == 'M') {
      g_mouse_x = mx - 1;
      g_mouse_y = my - 1;
      if (btn == 32)
        return KEY_MOUSE_DRAG;
      if (btn == 64)
        return KEY_MOUSE_SCROLL_UP;
      if (btn == 65)
        return KEY_MOUSE_SCROLL_DOWN;
      if (btn == 0)
        return KEY_MOUSE_LEFT;
      if (btn == 8 || btn == 16 || btn == 24)
        return KEY_ALT_MOUSE_LEFT;
      if (btn == 2)
        return KEY_MOUSE_RIGHT;
    }
    return 0; /* release — ignore */
  }

  /* ── Simple single-letter sequences: ESC [ A/B/C/D/H/F ─── */
  if (slen == 1 && seq[0] >= 'A') {
    switch (seq[0]) {
    case 'A':
      return KEY_ARROW_UP;
    case 'B':
      return KEY_ARROW_DOWN;
    case 'C':
      return KEY_ARROW_RIGHT;
    case 'D':
      return KEY_ARROW_LEFT;
    case 'H':
      return KEY_HOME;
    case 'F':
      return KEY_END;
    case 'Z':
      return KEY_SHIFT_TAB;
    case 'I':
      return KEY_FOCUS_IN;
    case 'O':
      return KEY_FOCUS_OUT;
    }
    return KEY_ESC;
  }

  /* ── Parse numeric / modifier sequences ─────────────────── */
  const char *p = seq;
  int n1 = parse_int(&p);

  /* ESC [ n ~ */
  if (*p == '~') {
    switch (n1) {
    case 1:
      return KEY_HOME;
    case 3:
      return KEY_DELETE;
    case 4:
      return KEY_END;
    case 5:
      return KEY_PAGE_UP;
    case 6:
      return KEY_PAGE_DOWN;
    case 7:
      return KEY_HOME;
    case 8:
      return KEY_END;
    case 11: return KEY_F1;
    case 12: return KEY_F2;
    case 13: return KEY_F3;
    case 14: return KEY_F4;
    case 15: return KEY_F5;
    case 17: return KEY_F6;
    case 18: return KEY_F7;
    case 19: return KEY_F8;
    case 20: return KEY_F9;
    case 21: return KEY_F10;
    case 23: return KEY_F11;
    case 24: return KEY_F12;
    }
    return KEY_ESC;
  }

  /* ESC [ n ; mod x  — modifier sequences */
  if (*p == ';') {
    p++;
    int mod = parse_int(&p);
    char letter = *p;
    /* mod=5 Ctrl, mod=6 Ctrl+Shift, mod=2 Shift, mod=3 Alt */

    /* Ctrl+PageUp/Down: ESC [ 5;5~ / ESC [ 6;5~ */
    if (letter == '~' && (mod == 5 || mod == 6)) {
      if (n1 == 5) return KEY_CTRL_PAGE_UP;
      if (n1 == 6) return KEY_CTRL_PAGE_DOWN;
    }

    if (mod == 7) {
      if (letter == 'A') return KEY_CTRL_ALT_UP;
      if (letter == 'B') return KEY_CTRL_ALT_DOWN;
    }

    /* Alt+Up/Down move lines (mod=3 Alt). */
    if (mod == 3) {
      if (letter == 'A') return KEY_ALT_UP;
      if (letter == 'B') return KEY_ALT_DOWN;
    }

    if (mod == 5 || mod == 6) {
      switch (letter) {
      case 'C':
        return KEY_WORD_RIGHT;
      case 'D':
        return KEY_WORD_LEFT;
      case 'A':
        return KEY_ARROW_UP;
      case 'B':
        return KEY_ARROW_DOWN;
      }
    }
    /* Shift+Arrow: mod=2 — visual selection keys */
    if (mod == 2) {
      switch (letter) {
      case 'A':
        return KEY_SHIFT_UP;
      case 'B':
        return KEY_SHIFT_DOWN;
      case 'C':
        return KEY_SHIFT_RIGHT;
      case 'D':
        return KEY_SHIFT_LEFT;
      }
    }
    /* Other modifiers: treat as regular arrow */
    switch (letter) {
    case 'A':
      return KEY_ARROW_UP;
    case 'B':
      return KEY_ARROW_DOWN;
    case 'C':
      return KEY_ARROW_RIGHT;
    case 'D':
      return KEY_ARROW_LEFT;
    }
  }

  return KEY_ESC;
}

/* ── Main read function ─────────────────────────────────────── */
static int idle_ms;
void input_set_idle_ms(int ms) { idle_ms = (ms > 0 && ms < 100) ? ms : 0; }

int input_read_key(void) {
  unsigned char c = 0;
  if (idle_ms && !mem_src && pending_input_count == 0) {
#ifdef _WIN32
    if (!win_console_input_ready(idle_ms)) return 0;
#else
    struct pollfd pfd = {.fd = STDIN_FILENO, .events = POLLIN};
    if (poll(&pfd, 1, idle_ms) == 0) return 0;
#endif
  }
  int nread = read_input_byte(&c);

  if (nread == 0)
    return 0; /* 100 ms timeout — no key */
  if (nread == -1) {
    if (errno == EAGAIN || errno == EINTR)
      return 0;
    exit(1);
  }

  if (c != '\x1b') {
    unsigned char first = c;
    if (first == 8 && erase_is_ctrl_h) return KEY_BACKSPACE;
    if (first < 0x80) return first;
    int need = first >= 0xc2 && first <= 0xdf ? 2 :
               first >= 0xe0 && first <= 0xef ? 3 :
               first >= 0xf0 && first <= 0xf4 ? 4 : 1;
    unsigned char bytes[4] = {first, 0, 0, 0};
    int got = 1;
    while (got < need) {
      int result = src_read(&bytes[got], 1);
      if (result != 1) break;
      got++;
    }
    uint32_t cp;
    size_t consumed = utf8_decode((const char *)bytes, (size_t)got, &cp);
    if (consumed < (size_t)got)
      push_input_bytes(bytes + consumed, got - (int)consumed);
    return KEY_UNICODE_BASE + (int)cp;
  }

  /* ── Escape sequence ──────────────────────────────────────── */
  char intro;
  if (src_read(&intro, 1) != 1)
    return KEY_ESC; /* lone ESC — no follow-up byte */

  if (intro == '[') {
    /* CSI sequence */
    char seq[32];
    int slen = read_escape_seq(seq, sizeof(seq));
    return handle_csi(seq, slen);
  }

  if (intro == 'O') {
    /* SS3 sequence */
    char ch;
    if (src_read(&ch, 1) != 1)
      return KEY_ESC;
    switch (ch) {
    case 'H':
      return KEY_HOME;
    case 'F':
      return KEY_END;
    case 'c':
      return KEY_WORD_RIGHT; /* rxvt Ctrl+Right */
    case 'd':
      return KEY_WORD_LEFT; /* rxvt Ctrl+Left  */
    case 'P': return KEY_F1;
    case 'Q': return KEY_F2;
    case 'R': return KEY_F3;
    case 'S': return KEY_F4;
    }
    return KEY_ESC;
  }

  /* ESC + Enter is Alt+Enter; ESC + printable ASCII is Alt+<key>. */
  if (intro == '\r' || intro == '\n')
    return KEY_ALT_ENTER;
  if (intro >= 32 && intro <= 126)
    return KEY_ALT(intro);
  if (intro == '\x1b') {
    /* Esc pressed right before another key sequence (or Esc Esc): keep
       the second ESC so that sequence still parses. */
    unsigned char esc = 0x1b;
    push_input_bytes(&esc, 1);
    return KEY_ESC;
  }

  /* ESC followed by something unrecognised — return ESC */
  return KEY_ESC;
}

int input_parse_bytes(const unsigned char *bytes, int len, int *used) {
  unsigned char saved_pending[sizeof(pending_input)];
  int saved_count = pending_input_count;
  memcpy(saved_pending, pending_input, sizeof(pending_input));
  pending_input_count = 0;
  mem_src = bytes;
  mem_len = len;
  mem_pos = 0;
  int key = input_read_key();
  if (used) *used = mem_pos - pending_input_count;
  mem_src = NULL;
  memcpy(pending_input, saved_pending, sizeof(pending_input));
  pending_input_count = saved_count;
  return key;
}

/* ── Terminal size ──────────────────────────────────────────── */
int input_get_term_size(int *rows, int *cols) {
#ifdef _WIN32
  return win_console_size(rows, cols) ? 0 : -1;
#else
  struct winsize ws;
  if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == -1 || ws.ws_col == 0)
    return -1;
  *cols = ws.ws_col;
  *rows = ws.ws_row;
  return 0;
#endif
}

/* ── [keys] key names ──────────────────────────────────────── */

static void key_err(char *err, size_t errsz, const char *fmt, const char *a) {
  if (err && errsz) snprintf(err, errsz, fmt, a ? a : "");
}

int input_parse_key_name(const char *name, char *err, size_t errsz) {
  if (err && errsz) err[0] = '\0';
  if (!name || !*name) { key_err(err, errsz, "empty key name", NULL); return 0; }

  bool ctrl = false, alt = false, shift = false;
  const char *p = name;
  /* Peel "Ctrl+", "Alt+", "Shift+" prefixes; the rest is the key itself. */
  for (;;) {
    if (!strncasecmp(p, "ctrl+", 5) && p[5]) { ctrl = true; p += 5; }
    else if (!strncasecmp(p, "alt+", 4) && p[4]) { alt = true; p += 4; }
    else if (!strncasecmp(p, "shift+", 6) && p[6]) { shift = true; p += 6; }
    else break;
  }
  size_t n = strlen(p);

  /* Function keys */
  if ((p[0] == 'F' || p[0] == 'f') && n >= 2 && isdigit((unsigned char)p[1])) {
    int f = atoi(p + 1);
    if (f >= 1 && f <= 12 && !ctrl && !alt && !shift) return KEY_F1 + f - 1;
    key_err(err, errsz, "'%s': only plain F1-F12 are supported", name);
    return 0;
  }

  /* Named keys */
  static const struct { const char *name; bool c, a, s; int key; } named[] = {
    {"up",       false, true,  false, KEY_ALT_UP},
    {"down",     false, true,  false, KEY_ALT_DOWN},
    {"enter",    false, true,  false, KEY_ALT_ENTER},
    {"space",    false, true,  false, KEY_ALT(' ')},
    {"tab",      false, false, true,  KEY_SHIFT_TAB},
    {"pageup",   true,  false, false, KEY_CTRL_PAGE_UP},
    {"pagedown", true,  false, false, KEY_CTRL_PAGE_DOWN},
    {"left",     true,  false, false, KEY_WORD_LEFT},
    {"right",    true,  false, false, KEY_WORD_RIGHT},
    {"up",       true,  true,  false, KEY_CTRL_ALT_UP},
    {"down",     true,  true,  false, KEY_CTRL_ALT_DOWN},
    {"up",       false, false, true,  KEY_SHIFT_UP},
    {"down",     false, false, true,  KEY_SHIFT_DOWN},
    {"left",     false, false, true,  KEY_SHIFT_LEFT},
    {"right",    false, false, true,  KEY_SHIFT_RIGHT},
  };
  if (n > 1) {
    for (size_t i = 0; i < sizeof(named) / sizeof(named[0]); i++)
      if (!strcasecmp(p, named[i].name) && named[i].c == ctrl &&
          named[i].a == alt && named[i].s == shift)
        return named[i].key;
    key_err(err, errsz, "'%s' is not a key Forge can receive", name);
    return 0;
  }

  /* Single character */
  unsigned char c = (unsigned char)p[0];
  if (c < 32 || c > 126) { key_err(err, errsz, "'%s' is not a printable key", name); return 0; }
  if (ctrl && (shift || alt)) {
    key_err(err, errsz, "'%s': terminals can't tell Ctrl+Shift or Ctrl+Alt combinations "
                        "apart from plain Ctrl+key", name);
    return 0;
  }
  if (ctrl) {
    int k = 0;
    if (isalpha(c)) k = tolower(c) - 'a' + 1;
    else if (c == '\\') k = 28;
    else if (c == ']') k = 29;
    else if (c == '/') k = 31;
    if (!k) { key_err(err, errsz, "'%s': Ctrl works with letters and \\ ] /", name); return 0; }
    if (k == 8)  { key_err(err, errsz, "'%s' is the same key as Backspace", name); return 0; }
    if (k == 9)  { key_err(err, errsz, "'%s' is the same key as Tab", name); return 0; }
    if (k == 13) { key_err(err, errsz, "'%s' is the same key as Enter", name); return 0; }
    return k;
  }
  if (alt) {
    if (shift) {
      if (!isalpha(c)) { key_err(err, errsz, "'%s': Shift only applies to letters here", name); return 0; }
      c = (unsigned char)toupper(c);
    }
    return KEY_ALT(c);
  }
  key_err(err, errsz, "'%s': bind a key with Ctrl, Alt or a function key, "
                      "or a plain key would stop you typing", name);
  return 0;
}
