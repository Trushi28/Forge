/* win_console.c: the terminal on Windows.
 *
 * Forge speaks VT sequences, which Windows 10 and later understand in both
 * directions once the console is switched to "virtual terminal" mode. Input
 * then arrives as the same bytes a Unix terminal sends (arrows as ESC [ A,
 * mouse as SGR reports), so input.c's parser is reused unchanged: this file
 * only turns console input records into those bytes. Where VT input is not
 * available (old consoles, some emulators) keys are translated here from
 * their virtual-key codes. */
#ifdef _WIN32
#include "win_console.h"
#include <windows.h>
#include <fcntl.h>
#include <io.h>
#include <stdio.h>
#include <string.h>

static HANDLE g_in = INVALID_HANDLE_VALUE, g_out = INVALID_HANDLE_VALUE;
static DWORD g_in_mode, g_out_mode;
static UINT g_in_cp, g_out_cp;
static bool g_saved, g_vt_input;
static volatile LONG g_resized;
static int g_last_rows, g_last_cols;

/* Bytes decoded from input records, waiting to be read. */
static unsigned char g_queue[4096];
static int g_qhead, g_qlen;
static WCHAR g_high_surrogate;

static void queue_put(const char *bytes, int n) {
    for (int i = 0; i < n && g_qlen < (int)sizeof g_queue; i++)
        g_queue[(g_qhead + g_qlen++) % sizeof g_queue] = (unsigned char)bytes[i];
}

static void queue_utf8(unsigned cp) {
    char b[4];
    int n;
    if (cp < 0x80) { b[0] = (char)cp; n = 1; }
    else if (cp < 0x800) { b[0] = (char)(0xc0 | cp >> 6); b[1] = (char)(0x80 | (cp & 63)); n = 2; }
    else if (cp < 0x10000) {
        b[0] = (char)(0xe0 | cp >> 12); b[1] = (char)(0x80 | ((cp >> 6) & 63));
        b[2] = (char)(0x80 | (cp & 63)); n = 3;
    } else {
        b[0] = (char)(0xf0 | cp >> 18); b[1] = (char)(0x80 | ((cp >> 12) & 63));
        b[2] = (char)(0x80 | ((cp >> 6) & 63)); b[3] = (char)(0x80 | (cp & 63)); n = 4;
    }
    queue_put(b, n);
}

/* xterm's modifier parameter: 1 + shift + 2*alt + 4*ctrl */
static int vt_modifier(DWORD state) {
    int m = 0;
    if (state & SHIFT_PRESSED) m |= 1;
    if (state & (LEFT_ALT_PRESSED | RIGHT_ALT_PRESSED)) m |= 2;
    if (state & (LEFT_CTRL_PRESSED | RIGHT_CTRL_PRESSED)) m |= 4;
    return m ? m + 1 : 0;
}

/* A key with no character: send what an xterm would. */
static bool queue_special_key(WORD vk, DWORD state) {
    char seq[16];
    int mod = vt_modifier(state);
    const char *final = NULL;
    int tilde = 0;
    switch (vk) {
    case VK_UP: final = "A"; break;
    case VK_DOWN: final = "B"; break;
    case VK_RIGHT: final = "C"; break;
    case VK_LEFT: final = "D"; break;
    case VK_HOME: final = "H"; break;
    case VK_END: final = "F"; break;
    case VK_INSERT: tilde = 2; break;
    case VK_DELETE: tilde = 3; break;
    case VK_PRIOR: tilde = 5; break;
    case VK_NEXT: tilde = 6; break;
    case VK_F1: final = "P"; break;
    case VK_F2: final = "Q"; break;
    case VK_F3: final = "R"; break;
    case VK_F4: final = "S"; break;
    case VK_F5: tilde = 15; break;
    case VK_F6: tilde = 17; break;
    case VK_F7: tilde = 18; break;
    case VK_F8: tilde = 19; break;
    case VK_F9: tilde = 20; break;
    case VK_F10: tilde = 21; break;
    case VK_F11: tilde = 23; break;
    case VK_F12: tilde = 24; break;
    default: return false;
    }
    int n;
    if (tilde) n = mod ? snprintf(seq, sizeof seq, "\x1b[%d;%d~", tilde, mod)
                       : snprintf(seq, sizeof seq, "\x1b[%d~", tilde);
    else if (vk >= VK_F1 && vk <= VK_F4)
        n = mod ? snprintf(seq, sizeof seq, "\x1b[1;%d%s", mod, final) : snprintf(seq, sizeof seq, "\x1bO%s", final);
    else
        n = mod ? snprintf(seq, sizeof seq, "\x1b[1;%d%s", mod, final) : snprintf(seq, sizeof seq, "\x1b[%s", final);
    queue_put(seq, n);
    return true;
}

static void take_record(const INPUT_RECORD *r) {
    if (r->EventType == WINDOW_BUFFER_SIZE_EVENT) {
        InterlockedExchange(&g_resized, 1);
        return;
    }
    if (r->EventType != KEY_EVENT || !r->Event.KeyEvent.bKeyDown) return;
    const KEY_EVENT_RECORD *k = &r->Event.KeyEvent;
    WCHAR ch = k->uChar.UnicodeChar;
    for (WORD rep = 0; rep < (k->wRepeatCount ? k->wRepeatCount : 1); rep++) {
        if (ch == 0) {
            if (!g_vt_input) queue_special_key(k->wVirtualKeyCode, k->dwControlKeyState);
            continue;                       /* a modifier on its own */
        }
        if (ch >= 0xd800 && ch <= 0xdbff) { g_high_surrogate = ch; continue; }
        unsigned cp = ch;
        if (ch >= 0xdc00 && ch <= 0xdfff) {
            if (!g_high_surrogate) continue;
            cp = 0x10000 + (((unsigned)g_high_surrogate - 0xd800) << 10) + (ch - 0xdc00);
            g_high_surrogate = 0;
        }
        /* Without VT input, Alt+key comes as the key with a flag: an xterm
           sends ESC first. (AltGr is Ctrl+Alt and types a character.) */
        DWORD st = k->dwControlKeyState;
        bool alt = (st & LEFT_ALT_PRESSED) && !(st & (LEFT_CTRL_PRESSED | RIGHT_CTRL_PRESSED));
        if (!g_vt_input && alt) queue_put("\x1b", 1);
        queue_utf8(cp);
    }
}

/* Move pending console records into the byte queue; wait up to timeout_ms
   for one if there are none. */
static void fill(int timeout_ms) {
    if (g_qlen || g_in == INVALID_HANDLE_VALUE) return;
    if (WaitForSingleObject(g_in, timeout_ms < 0 ? INFINITE : (DWORD)timeout_ms) != WAIT_OBJECT_0)
        return;
    INPUT_RECORD recs[64];
    DWORD n = 0;
    if (!ReadConsoleInputW(g_in, recs, 64, &n)) return;
    for (DWORD i = 0; i < n; i++) take_record(&recs[i]);
}

static const char *g_error = "";

const char *win_console_error(void) { return g_error; }

bool win_console_raw(void) {
    g_in = GetStdHandle(STD_INPUT_HANDLE);
    g_out = GetStdHandle(STD_OUTPUT_HANDLE);
    if (!GetConsoleMode(g_in, &g_in_mode) || !GetConsoleMode(g_out, &g_out_mode)) {
        g_error = "forge: needs a console (Windows Terminal, cmd or PowerShell)";
        return false;
    }
    g_in_cp = GetConsoleCP();
    g_out_cp = GetConsoleOutputCP();
    g_saved = true;
    SetConsoleCP(CP_UTF8);
    SetConsoleOutputCP(CP_UTF8);
    _setmode(_fileno(stdout), _O_BINARY);   /* no \n → \r\n in our escape output */
    _setmode(_fileno(stdin), _O_BINARY);

    DWORD out = g_out_mode | ENABLE_PROCESSED_OUTPUT | ENABLE_VIRTUAL_TERMINAL_PROCESSING |
                DISABLE_NEWLINE_AUTO_RETURN;
    if (!SetConsoleMode(g_out, out))
        SetConsoleMode(g_out, g_out_mode | ENABLE_PROCESSED_OUTPUT | ENABLE_VIRTUAL_TERMINAL_PROCESSING);
    /* The screen is drawn with escape sequences. A console without them
       (before Windows 10 1809) would print them as text, so stop here. */
    DWORD now = 0;
    if (!GetConsoleMode(g_out, &now) || !(now & ENABLE_VIRTUAL_TERMINAL_PROCESSING)) {
        win_console_restore();
        g_error = "forge: this console cannot show escape sequences; Forge needs Windows 10 1809 "
                  "or later (Windows Terminal, or the console of cmd or PowerShell)";
        return false;
    }

    /* Raw input: no line editing, no echo, no Ctrl+C signal; the window size
       changes come as records. */
    DWORD in = ENABLE_WINDOW_INPUT | ENABLE_EXTENDED_FLAGS;
    g_vt_input = SetConsoleMode(g_in, in | ENABLE_VIRTUAL_TERMINAL_INPUT) != 0;
    if (!g_vt_input) SetConsoleMode(g_in, in);
    return true;
}

void win_console_restore(void) {
    if (!g_saved) return;
    SetConsoleMode(g_in, g_in_mode);
    SetConsoleMode(g_out, g_out_mode);
    SetConsoleCP(g_in_cp);
    SetConsoleOutputCP(g_out_cp);
    g_saved = false;
}

int win_console_read(void *out, int n, int timeout_ms) {
    if (n <= 0) return 0;
    fill(timeout_ms);
    int got = 0;
    unsigned char *dst = out;
    while (got < n && g_qlen) {
        dst[got++] = g_queue[g_qhead];
        g_qhead = (g_qhead + 1) % (int)sizeof g_queue;
        g_qlen--;
    }
    return got;
}

bool win_console_input_ready(int timeout_ms) {
    fill(timeout_ms);
    return g_qlen > 0;
}

bool win_console_size(int *rows, int *cols) {
    CONSOLE_SCREEN_BUFFER_INFO info;
    HANDLE h = g_out != INVALID_HANDLE_VALUE ? g_out : GetStdHandle(STD_OUTPUT_HANDLE);
    if (!GetConsoleScreenBufferInfo(h, &info)) return false;
    *cols = info.srWindow.Right - info.srWindow.Left + 1;
    *rows = info.srWindow.Bottom - info.srWindow.Top + 1;
    return *rows > 0 && *cols > 0;
}

bool win_console_take_resize(void) {
    int rows, cols;
    /* Some hosts resize without a record: compare with the last size too. */
    if (win_console_size(&rows, &cols) && (rows != g_last_rows || cols != g_last_cols)) {
        bool first = g_last_rows == 0;
        g_last_rows = rows;
        g_last_cols = cols;
        if (!first) InterlockedExchange(&g_resized, 1);
    }
    return InterlockedExchange(&g_resized, 0) != 0;
}

#endif
