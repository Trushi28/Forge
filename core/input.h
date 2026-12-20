#ifndef FORGE_INPUT_H
#define FORGE_INPUT_H

#include <stdbool.h>
#include <stddef.h>

/* ── Control keys (ASCII) ────────────────────────────────────── */
enum KeyCode {
  KEY_CTRL_A = 1,  /* line start (Emacs)         */
  KEY_CTRL_B = 2,  /* git blame / timeline        */
  KEY_CTRL_C = 3,  /* quit hint                   */
  KEY_CTRL_D = 4,  /* duplicate line               */
  KEY_CTRL_E = 5,  /* line end (Emacs)             */
  KEY_CTRL_F = 6,  /* find / search                */
  KEY_CTRL_G = 7,  /* guild panel                  */
  KEY_CTRL_H = 8,  /* backspace                    */
  KEY_CTRL_RBRACKET = 29, /* go to definition (Ctrl+])  */
  KEY_CTRL_K = 11, /* hover / kill line            */
  KEY_CTRL_N = 14, /* next (completion)            */
  KEY_CTRL_P = 16, /* command palette / prev       */
  KEY_CTRL_Q = 17, /* quit                         */
  KEY_CTRL_R = 18, /* find previous                */
  KEY_CTRL_S = 19, /* save                         */
  KEY_CTRL_T = 20, /* git timeline                 */
  KEY_CTRL_U = 21, /* delete to line start         */
  KEY_CTRL_V = 22, /* paste from system clipboard  */
  KEY_CTRL_W = 23, /* delete word back             */
  KEY_CTRL_BACKSLASH = 28, /* toggle split view        */
  KEY_CTRL_Y = 25, /* redo                         */
  KEY_CTRL_Z = 26, /* undo                         */
  KEY_ESC = 27,
  KEY_BACKSPACE = 127,

  /* ── Extended keys ──────────────────────────────────────── */
  KEY_ARROW_UP = 1000,
  KEY_ARROW_DOWN,
  KEY_ARROW_LEFT,
  KEY_ARROW_RIGHT,
  KEY_PAGE_UP,
  KEY_PAGE_DOWN,
  KEY_HOME,
  KEY_END,
  KEY_DELETE,

  /* ── Word jump (Ctrl+Arrow) ──────────────────────────────── */
  KEY_WORD_LEFT = 1100,
  KEY_WORD_RIGHT,

  /* ── Tab switching (Ctrl+PageUp/Down) ─────────────────── */
  KEY_CTRL_PAGE_UP = 1150,
  KEY_CTRL_PAGE_DOWN,

  KEY_CTRL_ALT_UP = 1160,
  KEY_CTRL_ALT_DOWN,

  /* ── Shift+Arrow (visual selection) ───────────────────── */
  KEY_SHIFT_UP = 1170,
  KEY_SHIFT_DOWN,
  KEY_SHIFT_LEFT,
  KEY_SHIFT_RIGHT,

  /* ── Mouse events (coordinates in g_mouse_x / g_mouse_y) ── */
  KEY_MOUSE_LEFT = 1200,
  KEY_MOUSE_RIGHT,
  KEY_MOUSE_SCROLL_UP,
  KEY_MOUSE_SCROLL_DOWN,
  KEY_ALT_MOUSE_LEFT = 1205,
  KEY_MOUSE_DRAG = 1206,     /* left button held while moving */
  KEY_MOUSE_UP = 1207,       /* left button released */

  /* ── Alt / Shift modified keys ─────────────────────────── */
  KEY_ALT_UP = 1210,
  KEY_ALT_DOWN,
  KEY_SHIFT_TAB,
  KEY_ALT_ENTER,
  KEY_FOCUS_IN,          /* terminal focus reporting (CSI I) */
  KEY_FOCUS_OUT,         /* terminal focus reporting (CSI O) */

  /* ── Function keys ─────────────────────────────────────── */
  KEY_F1 = 1230, KEY_F2, KEY_F3, KEY_F4, KEY_F5, KEY_F6,
  KEY_F7, KEY_F8, KEY_F9, KEY_F10, KEY_F11, KEY_F12,

  /* Alt+<printable ASCII> is reported as KEY_ALT_BASE + character. */
  KEY_ALT_BASE = 1300,
  KEY_ALT_LAST = KEY_ALT_BASE + 126,
};

#define KEY_ALT(c) (KEY_ALT_BASE + (c))
#define KEY_CTRL_SLASH 31  /* Ctrl+/ and Ctrl+_ send 0x1f */
#define KEY_CTRL_O 15
#define KEY_CTRL_L 12
#define KEY_CTRL_X 24

/* UTF-8 input scalars are returned above the synthetic key-code range so
   characters such as U+03E8 cannot collide with KEY_ARROW_UP. */
#define KEY_UNICODE_BASE 0x110000

/* Set by input_read_key() when a mouse key is returned.
   Both are 0-indexed terminal cell coordinates.               */
extern int g_mouse_x;
extern int g_mouse_y;

/* Raw mode */
void input_enable_raw_mode(void);
void input_disable_raw_mode(void);

/* Mouse reporting — call after entering raw mode */
void input_enable_mouse(void);
void input_disable_mouse(void);

/* Focus-in/out reporting, so the editor can re-check files on disk. */
void input_enable_focus_events(void);
void input_disable_focus_events(void);

/* Parse one already-read key from a byte string (used by tests and macro
   replay). Returns the key and the number of bytes consumed in *used. */
/* Treat byte 8 as Backspace (set from the terminal's VERASE). */
void input_set_erase_is_ctrl_h(bool on);
int input_parse_bytes(const unsigned char *bytes, int len, int *used);

/* Parse a key name used in [keys] ("Ctrl+S", "Alt+M", "Alt+Shift+M", "F5",
   "Alt+Up", "Ctrl+PageDown", ...; modifiers and names are case-insensitive).
   Returns the key code, or 0 and a message in err for a key a terminal can't
   deliver on its own (Ctrl+Shift+letter, Ctrl+I = Tab, Ctrl+M = Enter, ...). */
int input_parse_key_name(const char *name, char *err, size_t errsz);

/* Wait at most `ms` (1..99) for a key instead of the usual 100 ms, so the
   editor can keep a background job (a time-sliced parse) moving. 0 = default. */
void input_set_idle_ms(int ms);

/* Returns a KeyCode, ASCII value, or KEY_UNICODE_BASE + Unicode scalar.
   Returns 0 on timeout (100 ms). */
int input_read_key(void);

/* Terminal size */
int input_get_term_size(int *rows, int *cols);

#endif
