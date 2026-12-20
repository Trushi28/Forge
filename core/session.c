#include "session.h"
#include "compat.h"
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

bool session_path_inside(const char *root, const char *path) {
    if (!root || !path || !forge_path_is_abs(root) || !forge_path_is_abs(path)) return false;
    size_t rl = strlen(root);
    while (rl > 1 && root[rl - 1] == '/') rl--;
    if (strstr(path, "/../") || strstr(path, "/./")) return false;
    size_t pl = strlen(path);
    if (pl >= 3 && !strcmp(path + pl - 3, "/..")) return false;
    if (rl == 1) return true;
    return strncmp(path, root, rl) == 0 && (path[rl] == '/' || path[rl] == '\0');
}

bool session_path_storable(const char *p) {
    if (!p || !*p || strlen(p) >= SESSION_PATH_MAX) return false;
    for (const unsigned char *c = (const unsigned char *)p; *c; c++)
        if (*c < 0x20 || *c == 0x7f || *c == '"' || *c == '\\') return false;
    return true;
}

static bool state_dir(char *out, size_t cap) {
    const char *xdg = getenv("XDG_STATE_HOME");
    int n;
    if (xdg && forge_path_is_abs(xdg)) n = snprintf(out, cap, "%s/forge/sessions", xdg);
    else {
        const char *home = getenv("HOME");
        if (!home || !*home) return false;
        n = snprintf(out, cap, "%s/.local/state/forge/sessions", home);
    }
    return n > 0 && (size_t)n < cap;
}

bool session_file_for(const char *root, char *out, size_t cap) {
    char dir[900];
    if (!root || !state_dir(dir, sizeof(dir))) return false;
    uint64_t h = 1469598103934665603ull;               /* FNV-1a */
    for (const unsigned char *c = (const unsigned char *)root; *c; c++) {
        h ^= *c;
        h *= 1099511628211ull;
    }
    int n = snprintf(out, cap, "%s/%016llx.toml", dir, (unsigned long long)h);
    return n > 0 && (size_t)n < cap;
}

static bool mkdir_p(const char *path) {
    char tmp[1024];
    if (strlen(path) >= sizeof(tmp)) return false;
    snprintf(tmp, sizeof(tmp), "%s", path);
    for (char *p = tmp + 1; *p; p++) {
        if (*p != '/') continue;
        *p = '\0';
        if (mkdir(tmp, 0700) != 0 && errno != EEXIST) return false;
        *p = '/';
    }
    return mkdir(tmp, 0700) == 0 || errno == EEXIST;
}

bool session_save_to(const char *file, const Session *s) {
    if (!file || !s || !session_path_storable(s->root) || s->file_count < 0 ||
        s->file_count > SESSION_MAX_FILES) return false;
    char dir[1100];
    snprintf(dir, sizeof(dir), "%s", file);
    char *slash = strrchr(dir, '/');
    if (!slash) return false;
    *slash = '\0';
    if (!mkdir_p(dir)) return false;
    char tmp[1200];
    snprintf(tmp, sizeof(tmp), "%s.XXXXXX", file);
    int fd = mkstemp(tmp);
    if (fd < 0) return false;
    FILE *f = fdopen(fd, "w");
    if (!f) { close(fd); unlink(tmp); return false; }
    fprintf(f, "# Forge session for this folder, written on exit. Delete the file to forget it,\n"
               "# or set [ui] restore_session = false.\nroot = \"%s\"\n", s->root);
    fprintf(f, "files = [");
    for (int i = 0; i < s->file_count; i++) fprintf(f, "%s\"%s\"", i ? ", " : "", s->files[i]);
    fprintf(f, "]\ncursors = [");
    for (int i = 0; i < s->file_count; i++) fprintf(f, "%s\"%d:%d\"", i ? ", " : "", s->line[i], s->col[i]);
    fprintf(f, "]\nactive = %d\nactive_pane = %d\npane_files = [", s->active, s->active_pane);
    for (int i = 0; i < SESSION_MAX_PANES; i++) fprintf(f, "%s%d", i ? ", " : "", s->pane_file[i]);
    fprintf(f, "]\n");
    if (s->pane_shape[0]) fprintf(f, "pane_shape = \"%s\"\n", s->pane_shape);
    bool ok = fflush(f) == 0 && fsync(fd) == 0;
    ok = fclose(f) == 0 && ok;
    if (!ok || chmod(tmp, 0600) != 0 || rename(tmp, file) != 0) { unlink(tmp); return false; }
    return true;
}

/* "text" at p; returns the end or NULL. No escapes are accepted. */
static const char *quoted(const char *p, char *out, size_t cap) {
    if (*p != '"') return NULL;
    p++;
    size_t n = 0;
    while (*p && *p != '"') {
        if (*p == '\\' || n + 1 >= cap) return NULL;
        out[n++] = *p++;
    }
    if (*p != '"') return NULL;
    out[n] = '\0';
    return p + 1;
}

static char *read_all(const char *path, size_t max) {
    FILE *f = fopen(path, "r");
    if (!f) return NULL;
    char *buf = malloc(max + 1);
    if (!buf) { fclose(f); return NULL; }
    size_t n = fread(buf, 1, max, f);
    bool big = n == max && fgetc(f) != EOF;
    fclose(f);
    if (big) { free(buf); return NULL; }
    buf[n] = '\0';
    return buf;
}

bool session_load_from(const char *file, const char *root, Session *out) {
    memset(out, 0, sizeof(*out));
    for (int i = 0; i < SESSION_MAX_PANES; i++) out->pane_file[i] = -1;
    char *text = read_all(file, 64 * 1024);
    if (!text) return false;
    bool root_ok = false;
    int have_cursors = 0;
    char cursors[SESSION_MAX_FILES][32];
    for (char *line = strtok(text, "\n"); line; line = strtok(NULL, "\n")) {
        while (*line == ' ') line++;
        if (*line == '#' || !*line) continue;
        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq = '\0';
        char *key = line, *val = eq + 1;
        for (size_t n = strlen(key); n && key[n - 1] == ' '; ) key[--n] = '\0';
        while (*val == ' ') val++;
        if (!strcmp(key, "root")) {
            char r[SESSION_PATH_MAX];
            const char *end = quoted(val, r, sizeof(r));
            root_ok = end && !strcmp(r, root);
            if (!root_ok) { free(text); return false; }
            snprintf(out->root, sizeof(out->root), "%s", r);
        } else if (!strcmp(key, "files") || !strcmp(key, "cursors")) {
            bool is_files = key[0] == 'f';
            const char *p = val;
            if (*p++ != '[') continue;
            int n = 0;
            for (;;) {
                while (*p == ' ' || *p == ',') p++;
                if (*p == ']' || !*p) break;
                char item[SESSION_PATH_MAX];
                const char *next = quoted(p, item, sizeof(item));
                if (!next || n >= SESSION_MAX_FILES) break;
                if (is_files) snprintf(out->files[n], SESSION_PATH_MAX, "%s", item);
                else snprintf(cursors[n], sizeof(cursors[n]), "%.31s", item);
                n++;
                p = next;
            }
            if (is_files) out->file_count = n; else have_cursors = n;
        } else if (!strcmp(key, "active")) {
            out->active = atoi(val);
        } else if (!strcmp(key, "active_pane")) {
            out->active_pane = atoi(val);
        } else if (!strcmp(key, "pane_files")) {
            const char *p = val;
            if (*p++ != '[') continue;
            for (int i = 0; i < SESSION_MAX_PANES && *p && *p != ']'; i++) {
                while (*p == ' ' || *p == ',') p++;
                out->pane_file[i] = atoi(p);
                while (*p && *p != ',' && *p != ']') p++;
            }
        } else if (!strcmp(key, "pane_shape")) {
            char shape[sizeof(out->pane_shape)];
            if (quoted(val, shape, sizeof(shape))) snprintf(out->pane_shape, sizeof(out->pane_shape), "%s", shape);
        }
    }
    free(text);
    if (!root_ok) return false;
    for (int i = 0; i < out->file_count; i++) {
        out->line[i] = out->col[i] = 0;
        if (i < have_cursors) {
            int l = 0, c = 0;
            if (sscanf(cursors[i], "%d:%d", &l, &c) == 2 && l >= 0 && c >= 0) { out->line[i] = l; out->col[i] = c; }
        }
    }
    if (out->active < 0 || out->active >= out->file_count) out->active = 0;
    if (out->active_pane < 0 || out->active_pane >= SESSION_MAX_PANES) out->active_pane = 0;
    for (int i = 0; i < SESSION_MAX_PANES; i++)
        if (out->pane_file[i] < -1 || out->pane_file[i] >= out->file_count) out->pane_file[i] = -1;
    return out->file_count > 0;
}

bool session_save(const Session *s) {
    char file[1200];
    return session_file_for(s->root, file, sizeof(file)) && session_save_to(file, s);
}

bool session_load(const char *root, Session *out) {
    char file[1200];
    return session_file_for(root, file, sizeof(file)) && session_load_from(file, root, out);
}
