/*
 * doc-stats: a worker plugin (protocol 3) that fills the plugin panel.
 *
 * It shows the line, word and byte counts of the file, and the same for
 * the selection. It never sees the file itself: it asks the editor for
 * "stats" and "selection" with request actions and draws from the replies.
 *
 * Build and install:
 *   ./forge plugin build plugins/examples/doc-stats/doc-stats.c \
 *         plugins/examples/doc-stats/doc-stats.forge-plugin
 *   ./forge plugin install plugins/examples/doc-stats
 *   ./forge plugin enable doc-stats
 * Config: [plugins] allow_workers = true and allow_read = true
 *
 * One JSON object per line in each direction. Lines from the editor look like
 *   {"protocol":3,"event":"save","key":0,"seq":7,"file":"/p/a.c"}
 *   {"protocol":3,"event":"response","id":2,"what":"stats","ok":true,
 *    "truncated":false,"value":"120 800 4100"}
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Read the JSON string after "field": into out (decoding \n \" \\ \uXXXX
   as '?'). Returns 0 if the field is missing. Enough for the editor's
   messages, which are flat objects. */
static int json_string(const char *line, const char *field, char *out, size_t cap) {
    char key[64];
    snprintf(key, sizeof key, "\"%s\":\"", field);
    const char *p = strstr(line, key);
    if (!p || cap == 0) return 0;
    p += strlen(key);
    size_t n = 0;
    while (*p && *p != '"' && n + 1 < cap) {
        if (*p == '\\' && p[1]) {
            p++;
            switch (*p) {
            case 'n': out[n++] = '\n'; break;
            case 't': out[n++] = '\t'; break;
            case 'u': out[n++] = '?'; p += strlen(p) >= 5 ? 4 : 0; break;
            default:  out[n++] = *p; break;
            }
            p++;
        } else {
            out[n++] = *p++;
        }
    }
    out[n] = '\0';
    return 1;
}

static long json_int(const char *line, const char *field) {
    char key[64];
    snprintf(key, sizeof key, "\"%s\":", field);
    const char *p = strstr(line, key);
    return p ? strtol(p + strlen(key), NULL, 10) : -1;
}

static void count(const char *s, unsigned long *lines, unsigned long *words) {
    int in_word = 0;
    *lines = *s ? 1 : 0;
    *words = 0;
    for (; *s; s++) {
        if (*s == '\n' && s[1]) (*lines)++;
        int space = *s == ' ' || *s == '\n' || *s == '\t' || *s == '\r';
        if (!space && !in_word) (*words)++;
        in_word = !space;
    }
}

int main(void) {
    static char line[16384], value[8192];
    char file_stats[64] = "", sel_stats[96] = "nothing selected";
    long next_id = 1, stats_id = 0, sel_id = 0;

    /* Unbuffered output is simplest: every action reaches Forge at once.
       (_IOLBF with size 0 would stop the program on Windows' C runtime.) */
    setvbuf(stdout, NULL, _IONBF, 0);

    while (fgets(line, sizeof line, stdin)) {
        char event[32] = "";
        json_string(line, "event", event, sizeof event);

        if (!strcmp(event, "open") || !strcmp(event, "save") || !strcmp(event, "keypress")) {
            stats_id = next_id++;
            sel_id = next_id++;
            printf("{\"protocol\":3,\"action\":\"request\",\"id\":%ld,\"what\":\"stats\"}\n", stats_id);
            printf("{\"protocol\":3,\"action\":\"request\",\"id\":%ld,\"what\":\"selection\"}\n", sel_id);
            continue;
        }
        if (strcmp(event, "response") != 0) continue;   /* close and unknown events */

        long id = json_int(line, "id");
        if (!strstr(line, "\"ok\":true")) {
            /* Most likely [plugins] allow_read is off: say so in the panel. */
            printf("{\"protocol\":3,\"action\":\"render_widget\",\"title\":\"Doc stats\","
                   "\"lines\":[\"Needs [plugins] allow_read = true\"]}\n");
            continue;
        }
        json_string(line, "value", value, sizeof value);
        if (id == stats_id) {
            unsigned long l = 0, w = 0, b = 0;
            if (sscanf(value, "%lu %lu %lu", &l, &w, &b) == 3)
                snprintf(file_stats, sizeof file_stats, "%lu lines, %lu words, %lu bytes", l, w, b);
        } else if (id == sel_id) {
            unsigned long l, w;
            count(value, &l, &w);
            if (!value[0]) snprintf(sel_stats, sizeof sel_stats, "nothing selected");
            else snprintf(sel_stats, sizeof sel_stats, "%lu lines, %lu words, %zu bytes%s", l, w,
                          strlen(value), strstr(line, "\"truncated\":true") ? " (cut at 3 KB)" : "");
            /* Both replies are in: draw. The texts hold no quotes or
               backslashes, so they go into the JSON as they are. */
            printf("{\"protocol\":3,\"action\":\"render_widget\",\"title\":\"Doc stats\","
                   "\"lines\":[\"File\",\"  %s\",\"\",\"Selection\",\"  %s\"]}\n",
                   file_stats, sel_stats);
        }
    }
    return 0;   /* stdin closed: the editor is done with us; 0 means "do not restart" */
}
