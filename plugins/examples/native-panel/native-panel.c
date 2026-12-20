/*
 * native-panel: an in-process C plugin (forge_api.h, API v1).
 *
 * It runs INSIDE the editor with your full permissions, with no sandbox.
 * Prefer a worker plugin (see ../doc-stats) unless you need to call into
 * the editor directly. Forge only loads these with
 *   [plugins] allow_legacy_native = true
 *
 * Build and install:
 *   cc -shared -fPIC -O2 -I core -o ~/.config/forge/plugins/native-panel.so \
 *      plugins/examples/native-panel/native-panel.c
 * (on macOS add -undefined dynamic_lookup)
 *
 * It fills the "plugin" panel with the cursor position and the buffer size
 * after each typed character, and tells you when a file is saved.
 */
#include "forge_api.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int saves;

static void on_key(int key, ForgeBuffer *buf) {
    (void)key;
    int line = 0, col = 0;
    forge_buffer_get_cursor(buf, &line, &col);

    char rows[5][96];
    const char *lines[5];
    snprintf(rows[0], sizeof rows[0], "cursor  %d:%d", line + 1, col + 1);
    snprintf(rows[1], sizeof rows[1], "lines   %zu", forge_buffer_line_count(buf));
    snprintf(rows[2], sizeof rows[2], "words   %zu", forge_buffer_word_count(buf));
    snprintf(rows[3], sizeof rows[3], "saves   %d", saves);

    /* forge_buffer_get_line returns a copy you must free. */
    char *text = forge_buffer_get_line(buf, line);
    snprintf(rows[4], sizeof rows[4], "line    %.80s", text ? text : "");
    free(text);

    for (int i = 0; i < 5; i++) lines[i] = rows[i];
    forge_render_widget("Native panel", lines, 5);
}

static void on_save(const char *path) {
    saves++;
    char msg[300];
    snprintf(msg, sizeof msg, "native-panel: saved %s", path ? path : "(unnamed)");
    forge_notify(msg);
    char status[32];
    snprintf(status, sizeof status, "%d save%s", saves, saves == 1 ? "" : "s");
    forge_set_status(status);   /* a status bar segment owned by this plugin */
}

/* Runs when the editor dlopens the .so. Register callbacks here only:
   the editor is not drawing yet. */
FORGE_PLUGIN_INIT {
    forge_on_keypress(on_key);
    forge_on_save(on_save);
}
