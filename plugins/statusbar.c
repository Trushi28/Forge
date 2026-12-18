/*
 * statusbar.c — worker plugin that shows the word count in the status bar.
 *
 * It asks the editor for "stats" when a file is opened or saved. Reading
 * editor data needs  [plugins] allow_read = true; without it the editor
 * refuses the request and this worker shows nothing.
 *
 * Build:   ./forge plugin build plugins/statusbar.c
 * Enable:  [plugins] allow_workers = true  and  allow_read = true
 */
#include <stdio.h>
#include <string.h>

int main(void) {
    char line[8192];
    long next_id = 1;
    while (fgets(line, sizeof line, stdin)) {
        if (strstr(line, "\"event\":\"save\"") || strstr(line, "\"event\":\"open\"")) {
            printf("{\"protocol\":3,\"action\":\"request\",\"id\":%ld,\"what\":\"stats\"}\n",
                   next_id++);
        } else if (strstr(line, "\"event\":\"response\"")) {
            unsigned long lines = 0, words = 0, bytes = 0;
            const char *value = strstr(line, "\"value\":\"");
            if (value && sscanf(value + 9, "%lu %lu %lu", &lines, &words, &bytes) == 3)
                printf("{\"protocol\":3,\"action\":\"set_status\",\"text\":\"%lu words\"}\n",
                       words);
            else
                printf("{\"protocol\":3,\"action\":\"set_status\",\"text\":\"\"}\n");
        } else {
            continue;
        }
        fflush(stdout);
    }
    return 0;
}
