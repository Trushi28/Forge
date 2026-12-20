#include "clipboard.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>

static FILE *open_read_command(const char *command) {
    return popen(command, "r");
}

bool clipboard_normalize(const char *input, size_t input_len,
                         char **out, size_t *out_len) {
    if (!input || !out || !out_len || input_len > CLIPBOARD_MAX_BYTES)
        return false;

    char *normalized = malloc(input_len + 1);
    if (!normalized) return false;
    size_t n = 0;
    for (size_t i = 0; i < input_len; i++) {
        if (input[i] == '\0') {
            free(normalized);
            return false;
        }
        if (input[i] == '\r') {
            normalized[n++] = '\n';
            if (i + 1 < input_len && input[i + 1] == '\n') i++;
        } else {
            normalized[n++] = input[i];
        }
    }
    normalized[n] = '\0';
    *out = normalized;
    *out_len = n;
    return true;
}

static bool read_from(const char *command, char **out, size_t *out_len) {
    FILE *pipe = open_read_command(command);
    if (!pipe) return false;
    size_t cap = 4096, len = 0;
    char *raw = malloc(cap);
    if (!raw) {
        pclose(pipe);
        return false;
    }
    bool too_large = false;
    char chunk[4096];
    for (;;) {
        size_t got = fread(chunk, 1, sizeof(chunk), pipe);
        if (got) {
            if (!too_large && got <= CLIPBOARD_MAX_BYTES - len) {
                if (len + got > cap) {
                    size_t next = cap;
                    while (next < len + got) next *= 2;
                    if (next > CLIPBOARD_MAX_BYTES) next = CLIPBOARD_MAX_BYTES;
                    char *grown = realloc(raw, next);
                    if (!grown) {
                        too_large = true;
                    } else {
                        raw = grown;
                        cap = next;
                    }
                }
                if (!too_large) {
                    memcpy(raw + len, chunk, got);
                    len += got;
                }
            } else {
                too_large = true;
            }
        }
        if (got < sizeof(chunk)) {
            if (ferror(pipe)) too_large = true;
            break;
        }
    }
    int status = pclose(pipe);
    if (status != 0 || too_large) {
        free(raw);
        return false;
    }
    bool ok = clipboard_normalize(raw, len, out, out_len);
    free(raw);
    return ok;
}

bool clipboard_read(char **out, size_t *out_len) {
    if (!out || !out_len) return false;
    *out = NULL;
    *out_len = 0;
    static const char *commands[] = {
#ifdef __APPLE__
        /* pbpaste converts by locale; ask for UTF-8 whatever LANG says */
        "LC_CTYPE=UTF-8 pbpaste 2>/dev/null",
#endif
        "wl-paste --no-newline 2>/dev/null",
        "xclip -selection clipboard -o 2>/dev/null",
        "xsel --clipboard --output 2>/dev/null",
    };
    for (size_t i = 0; i < sizeof(commands) / sizeof(commands[0]); i++) {
        if (read_from(commands[i], out, out_len)) return true;
    }
    return false;
}

static bool write_to(const char *command, const char *text, size_t len) {
    FILE *pipe = popen(command, "w");
    if (!pipe) return false;
    struct sigaction ignore_pipe, old_pipe;
    memset(&ignore_pipe, 0, sizeof(ignore_pipe));
    ignore_pipe.sa_handler = SIG_IGN;
    sigemptyset(&ignore_pipe.sa_mask);
    bool changed_handler = sigaction(SIGPIPE, &ignore_pipe, &old_pipe) == 0;
    size_t written = fwrite(text, 1, len, pipe);
    int flush_status = fflush(pipe);
    int status = pclose(pipe);
    if (changed_handler) sigaction(SIGPIPE, &old_pipe, NULL);
    return written == len && flush_status == 0 && status == 0;
}

bool clipboard_write(const char *text, size_t len) {
    if ((!text && len) || len > CLIPBOARD_MAX_BYTES) return false;
    static const char *commands[] = {
#ifdef __APPLE__
        "LC_CTYPE=UTF-8 pbcopy 2>/dev/null",
#endif
        "wl-copy 2>/dev/null",
        "xclip -selection clipboard 2>/dev/null",
        "xsel --clipboard --input 2>/dev/null",
    };
    for (size_t i = 0; i < sizeof(commands) / sizeof(commands[0]); i++)
        if (write_to(commands[i], text ? text : "", len)) return true;
    return false;
}
