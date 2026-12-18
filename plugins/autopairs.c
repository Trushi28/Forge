/*
 * autopairs.c — worker plugin that closes brackets and quotes.
 *
 * Typing ( [ { " ' or ` inserts the closing character after the cursor.
 * Typing that closing character next steps over it instead of doubling it.
 * Every edit carries the event's "seq", so the editor drops it if you kept
 * typing or moved the cursor before the reply arrived.
 *
 * Build:   ./forge plugin build plugins/autopairs.c
 * Enable:  [plugins] allow_workers = true
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static long field(const char *line, const char *name) {
    char key[32];
    snprintf(key, sizeof key, "\"%s\":", name);
    const char *p = strstr(line, key);
    return p ? strtol(p + strlen(key), NULL, 10) : -1;
}

static char closer_for(long key) {
    switch (key) {
        case '(': return ')';
        case '[': return ']';
        case '{': return '}';
        case '"': return '"';
        case '\'': return '\'';
        case '`': return '`';
        default: return 0;
    }
}

static int is_word(long key) {
    return (key >= 'a' && key <= 'z') || (key >= 'A' && key <= 'Z') ||
           (key >= '0' && key <= '9') || key == '_';
}

int main(void) {
    char line[8192];
    char pending[64];          /* closers we inserted, innermost last */
    int depth = 0;
    long last_seq = -1, prev_key = 0;

    while (fgets(line, sizeof line, stdin)) {
        if (!strstr(line, "\"event\":\"keypress\"")) {
            depth = 0;          /* another file, a save, ...: start over */
            continue;
        }
        long key = field(line, "key"), seq = field(line, "seq");
        /* A gap in seq means a key we don't see (arrows, Backspace, Enter):
           the cursor may have left the pair. */
        if (seq != last_seq + 1) depth = 0;
        last_seq = seq;

        if (depth > 0 && key == pending[depth - 1]) {
            /* The editor already inserted the typed closer: remove ours. */
            depth--;
            printf("{\"protocol\":3,\"action\":\"delete\",\"after\":1,\"seq\":%ld}\n", seq);
        } else {
            char closer = closer_for(key);
            /* Don't pair an apostrophe in a word (don't) or a quote after one. */
            if (closer && (key == '\'' || key == '"' || key == '`') && is_word(prev_key))
                closer = 0;
            if (closer) {
                if (depth < (int)sizeof pending) pending[depth++] = closer;
                const char *text = closer == '"' ? "\\\"" : (char[]){closer, 0};
                printf("{\"protocol\":3,\"action\":\"insert\",\"text\":\"%s\","
                       "\"keep_cursor\":true,\"seq\":%ld}\n", text, seq);
            }
        }
        prev_key = key;
        fflush(stdout);
    }
    return 0;
}
