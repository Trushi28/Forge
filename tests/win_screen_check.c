/* win_screen_check.c: does Forge's screen come out right in a real Windows
 * console? Unit tests cannot see that, and Wine's console does not draw
 * escape sequences, so this runs in CI on Windows:
 *
 *   win_screen_check.exe path\to\forge.exe
 *
 * It writes a small file, starts forge.exe on it in a new console of its
 * own (hidden), attaches to that console and reads back the characters the
 * console shows. It passes when the file's text is there (accents and the
 * em dash included) and no escape sequence was printed as text, which is
 * what a console without VT processing does. Then it ends forge.exe.
 * Exit status 0 = pass. */
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <wchar.h>

static wchar_t g_screen[300 * 120 + 300];

/* The visible part of the console of process pid, row by row. */
static bool read_screen(DWORD pid, int *rows, int *cols) {
    FreeConsole();
    if (!AttachConsole(pid)) return false;
    HANDLE out = CreateFileW(L"CONOUT$", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                             NULL, OPEN_EXISTING, 0, NULL);
    bool ok = false;
    CONSOLE_SCREEN_BUFFER_INFO info;
    if (out != INVALID_HANDLE_VALUE && GetConsoleScreenBufferInfo(out, &info)) {
        int w = info.srWindow.Right - info.srWindow.Left + 1;
        int h = info.srWindow.Bottom - info.srWindow.Top + 1;
        if (w > 300) w = 300;
        if (h > 120) h = 120;
        size_t n = 0;
        for (int y = 0; y < h; y++) {
            COORD at = {info.srWindow.Left, (SHORT)(info.srWindow.Top + y)};
            DWORD got = 0;
            ReadConsoleOutputCharacterW(out, g_screen + n, (DWORD)w, at, &got);
            n += got;
            g_screen[n++] = L'\n';
        }
        g_screen[n] = 0;
        *rows = h;
        *cols = w;
        ok = true;
    }
    if (out != INVALID_HANDLE_VALUE) CloseHandle(out);
    FreeConsole();
    return ok;
}

int main(int argc, char **argv) {
    if (argc != 2) {
        fprintf(stderr, "usage: win_screen_check path\\to\\forge.exe\n");
        return 2;
    }
    wchar_t dir[MAX_PATH], file[MAX_PATH + 32], cfg[MAX_PATH + 32];
    GetTempPathW(MAX_PATH, dir);
    swprintf(file, MAX_PATH + 32, L"%lsforge-screen-check.txt", dir);
    swprintf(cfg, MAX_PATH + 32, L"%lsforge-screen-check-config", dir);
    FILE *f = _wfopen(file, L"wb");
    if (!f) { fprintf(stderr, "cannot write the test file\n"); return 2; }
    fputs("forge-screen-check first line\n"
          "caf\xc3\xa9 \xe2\x80\x94 second line\n", f);   /* "café — second line" in UTF-8 */
    fclose(f);

    /* A config folder of its own, so no user config changes the screen. */
    CreateDirectoryW(cfg, NULL);
    SetEnvironmentVariableW(L"XDG_CONFIG_HOME", cfg);

    wchar_t exe[MAX_PATH], cmd[2 * MAX_PATH + 64];
    MultiByteToWideChar(CP_UTF8, 0, argv[1], -1, exe, MAX_PATH);
    swprintf(cmd, 2 * MAX_PATH + 64, L"\"%ls\" \"%ls\"", exe, file);
    STARTUPINFOW si;
    ZeroMemory(&si, sizeof si);
    si.cb = sizeof si;
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi;
    if (!CreateProcessW(NULL, cmd, NULL, NULL, FALSE, CREATE_NEW_CONSOLE, NULL, NULL, &si, &pi)) {
        fprintf(stderr, "cannot start %s (error %lu)\n", argv[1], GetLastError());
        return 2;
    }

    /* Wait for the first full screen: up to 15 s. */
    int rows = 0, cols = 0;
    bool has_text = false, has_dash = false, raw_escape = false, exited = false;
    for (int i = 0; i < 60; i++) {
        Sleep(250);
        if (WaitForSingleObject(pi.hProcess, 0) == WAIT_OBJECT_0) { exited = true; break; }
        if (!read_screen(pi.dwProcessId, &rows, &cols)) continue;
        has_text = wcsstr(g_screen, L"forge-screen-check first line") != NULL;
        has_dash = wcsstr(g_screen, L"caf\u00e9 \u2014 second line") != NULL;
        raw_escape = wcschr(g_screen, 0x1b) != NULL || wcsstr(g_screen, L"[48;2;") != NULL ||
                     wcsstr(g_screen, L"[38;2;") != NULL || wcsstr(g_screen, L"[?25") != NULL;
        if ((has_text && has_dash) || raw_escape) break;
    }
    DWORD code = 0;
    if (exited) GetExitCodeProcess(pi.hProcess, &code);
    else TerminateProcess(pi.hProcess, 0);
    WaitForSingleObject(pi.hProcess, 5000);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    DeleteFileW(file);

    bool pass = !exited && has_text && has_dash && !raw_escape;
    printf("console %dx%d: file text %s, accents and em dash %s, raw escape codes %s%s\n", cols, rows,
           has_text ? "shown" : "MISSING", has_dash ? "shown" : "MISSING", raw_escape ? "PRINTED" : "none",
           exited ? " (forge.exe exited early)" : "");
    if (exited) printf("forge.exe exit status %lu\n", code);
    if (!pass) {
        /* The screen as read, for the log. */
        char utf8[sizeof(g_screen) / sizeof(g_screen[0]) * 3];
        WideCharToMultiByte(CP_UTF8, 0, g_screen, -1, utf8, (int)sizeof utf8, NULL, NULL);
        printf("--- screen ---\n%s--- end ---\n", utf8);
    }
    printf("%s\n", pass ? "PASS" : "FAIL");
    return pass ? 0 : 1;
}
#else
int main(void) { return 0; }
#endif
