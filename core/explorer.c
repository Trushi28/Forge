#include "explorer.h"
#include "compat.h"
#include "git.h"
#include "input.h"
#include "utf8.h"
#include <dirent.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

/* ── Tree ────────────────────────────────────────────────────── */

static void node_free_children(ExNode *n) {
    for (int i = 0; i < n->child_count; i++) {
        node_free_children(&n->children[i]);
        free(n->children[i].name);
        free(n->children[i].path);
    }
    free(n->children);
    n->children = NULL;
    n->child_count = 0;
    n->loaded = false;
}

static int node_cmp(const void *a, const void *b) {
    const ExNode *x = a, *y = b;
    if (x->dir != y->dir) return x->dir ? -1 : 1;
    int c = strcasecmp(x->name, y->name);
    return c ? c : strcmp(x->name, y->name);
}

static bool skip_name(const Explorer *ex, const char *name) {
    if (!strcmp(name, ".") || !strcmp(name, "..")) return true;
    if (!strcmp(name, ".git")) return true;
    if (!ex->show_hidden && name[0] == '.') return true;
    return false;
}

static void node_load(Explorer *ex, ExNode *n) {
    node_free_children(n);
    n->loaded = true;
    DIR *d = opendir(n->path);
    if (!d) return;
    int cap = 0;
    struct dirent *de;
    while ((de = readdir(d)) && n->child_count < EXPLORER_MAX_ENTRIES) {
        if (skip_name(ex, de->d_name)) continue;
        char full[PATH_MAX];
        int fl = snprintf(full, sizeof(full), "%s/%s",
                          strcmp(n->path, "/") ? n->path : "", de->d_name);
        if (fl <= 0 || fl >= (int)sizeof(full)) continue;
        struct stat st;
        bool is_dir = stat(full, &st) == 0 && S_ISDIR(st.st_mode);
        if (n->child_count == cap) {
            int nc = cap ? cap * 2 : 16;
            ExNode *nn = realloc(n->children, (size_t)nc * sizeof(ExNode));
            if (!nn) break;
            n->children = nn;
            cap = nc;
        }
        ExNode *c = &n->children[n->child_count];
        memset(c, 0, sizeof(*c));
        c->name = strdup(de->d_name);
        c->path = strdup(full);
        if (!c->name || !c->path) {
            free(c->name);
            free(c->path);
            break;
        }
        c->dir = is_dir;
        c->depth = n->depth + 1;
        n->child_count++;
    }
    closedir(d);
    if (n->child_count > 1)
        qsort(n->children, (size_t)n->child_count, sizeof(ExNode), node_cmp);
}

static void push_row(Explorer *ex, ExNode *n) {
    if (ex->row_count == ex->row_cap) {
        int nc = ex->row_cap ? ex->row_cap * 2 : 64;
        ExNode **nr = realloc(ex->rows, (size_t)nc * sizeof(ExNode *));
        if (!nr) return;
        ex->rows = nr;
        ex->row_cap = nc;
    }
    ex->rows[ex->row_count++] = n;
}

static void flatten_into(Explorer *ex, ExNode *n) {
    for (int i = 0; i < n->child_count; i++) {
        ExNode *c = &n->children[i];
        push_row(ex, c);
        if (c->dir && c->expanded) {
            if (!c->loaded) node_load(ex, c);
            flatten_into(ex, c);
        }
    }
}

void explorer_flatten(Explorer *ex) {
    ex->row_count = 0;
    if (!ex->top.loaded) node_load(ex, &ex->top);
    flatten_into(ex, &ex->top);
    if (ex->selected >= ex->row_count) ex->selected = ex->row_count - 1;
    if (ex->selected < 0) ex->selected = 0;
}

void explorer_free(Explorer *ex) {
    node_free_children(&ex->top);
    free(ex->top.name);
    free(ex->top.path);
    memset(&ex->top, 0, sizeof(ex->top));
    free(ex->rows);
    ex->rows = NULL;
    ex->row_count = ex->row_cap = 0;
    ex->selected = ex->scroll = 0;
}

bool explorer_open(Explorer *ex, const char *root) {
    char abs_root[PATH_MAX];
    if (!root || !realpath(root, abs_root)) return false;
    struct stat st;
    if (stat(abs_root, &st) != 0 || !S_ISDIR(st.st_mode)) return false;
    if (ex->top.path && strcmp(ex->top.path, abs_root) == 0) {
        explorer_refresh(ex);
        return true;
    }
    explorer_free(ex);
    snprintf(ex->root, sizeof(ex->root), "%s", abs_root);
    const char *base = strrchr(abs_root, '/');
    ex->top.name = strdup(base && base[1] ? base + 1 : abs_root);
    ex->top.path = strdup(abs_root);
    ex->top.dir = true;
    ex->top.expanded = true;
    ex->top.depth = -1;
    if (!ex->top.name || !ex->top.path) return false;
    node_load(ex, &ex->top);
    explorer_flatten(ex);
    return true;
}

/* Remember expanded directories by path across a reload. */
static void collect_expanded(const ExNode *n, char ***list, int *count, int *cap) {
    for (int i = 0; i < n->child_count; i++) {
        const ExNode *c = &n->children[i];
        if (!c->dir || !c->expanded) continue;
        if (*count == *cap) {
            int nc = *cap ? *cap * 2 : 16;
            char **nl = realloc(*list, (size_t)nc * sizeof(char *));
            if (!nl) return;
            *list = nl;
            *cap = nc;
        }
        (*list)[(*count)++] = strdup(c->path);
        collect_expanded(c, list, count, cap);
    }
}

static void restore_expanded(Explorer *ex, ExNode *n, char **list, int count) {
    for (int i = 0; i < n->child_count; i++) {
        ExNode *c = &n->children[i];
        if (!c->dir) continue;
        for (int k = 0; k < count; k++) {
            if (list[k] && strcmp(list[k], c->path) == 0) {
                c->expanded = true;
                node_load(ex, c);
                restore_expanded(ex, c, list, count);
                break;
            }
        }
    }
}

void explorer_refresh(Explorer *ex) {
    if (!ex->top.path) return;
    char **list = NULL;
    int count = 0, cap = 0;
    collect_expanded(&ex->top, &list, &count, &cap);
    char sel[PATH_MAX] = "";
    const ExNode *s = explorer_selected(ex);
    if (s) snprintf(sel, sizeof(sel), "%s", s->path);
    node_load(ex, &ex->top);
    restore_expanded(ex, &ex->top, list, count);
    for (int k = 0; k < count; k++) free(list[k]);
    free(list);
    explorer_flatten(ex);
    if (sel[0]) {
        for (int i = 0; i < ex->row_count; i++)
            if (!strcmp(ex->rows[i]->path, sel)) { ex->selected = i; break; }
    }
}

bool explorer_reveal(Explorer *ex, const char *path) {
    char abs_path[PATH_MAX];
    if (!ex->top.path || !path || !realpath(path, abs_path)) return false;
    size_t rl = strlen(ex->top.path);
    if (strncmp(abs_path, ex->top.path, rl) != 0 || (abs_path[rl] != '/' && rl > 1))
        return false;
    ExNode *n = &ex->top;
    const char *rest = abs_path + rl + (rl > 1 ? 1 : 0);
    while (*rest) {
        const char *slash = strchr(rest, '/');
        size_t seg = slash ? (size_t)(slash - rest) : strlen(rest);
        if (!n->loaded) node_load(ex, n);
        ExNode *next = NULL;
        for (int i = 0; i < n->child_count; i++) {
            if (strlen(n->children[i].name) == seg &&
                strncmp(n->children[i].name, rest, seg) == 0) {
                next = &n->children[i];
                break;
            }
        }
        if (!next) break;
        n = next;
        if (!slash) break;
        n->expanded = true;
        rest = slash + 1;
    }
    explorer_flatten(ex);
    for (int i = 0; i < ex->row_count; i++) {
        if (ex->rows[i] == n) {
            ex->selected = i;
            return true;
        }
    }
    return false;
}

const ExNode *explorer_selected(const Explorer *ex) {
    if (ex->selected < 0 || ex->selected >= ex->row_count) return NULL;
    return ex->rows[ex->selected];
}

const char *explorer_target_dir(const Explorer *ex) {
    static char dir[PATH_MAX];
    const ExNode *s = explorer_selected(ex);
    if (!s) return ex->root;
    if (s->dir) return s->path;
    snprintf(dir, sizeof(dir), "%s", s->path);
    char *slash = strrchr(dir, '/');
    if (slash && slash != dir) *slash = '\0';
    return dir;
}

/* Parent row of the selection, or -1. */
static int parent_row(const Explorer *ex) {
    const ExNode *s = explorer_selected(ex);
    if (!s) return -1;
    for (int i = ex->selected - 1; i >= 0; i--)
        if (ex->rows[i]->depth < s->depth) return i;
    return -1;
}

ExplorerAction explorer_handle_key(Explorer *ex, int key) {
    if (!ex->visible || !ex->focused) return EX_PASS;
    ExNode *s = ex->selected >= 0 && ex->selected < ex->row_count ? ex->rows[ex->selected] : NULL;
    switch (key) {
    case KEY_ESC:
    case '\t':
        return EX_UNFOCUS;
    case KEY_ARROW_UP:
    case 'k':
        if (ex->selected > 0) ex->selected--;
        return EX_NONE;
    case KEY_ARROW_DOWN:
    case 'j':
        if (ex->selected < ex->row_count - 1) ex->selected++;
        return EX_NONE;
    case KEY_PAGE_UP:
        ex->selected = ex->selected > 10 ? ex->selected - 10 : 0;
        return EX_NONE;
    case KEY_PAGE_DOWN:
        ex->selected += 10;
        if (ex->selected >= ex->row_count) ex->selected = ex->row_count - 1;
        if (ex->selected < 0) ex->selected = 0;
        return EX_NONE;
    case KEY_HOME:
        ex->selected = 0;
        return EX_NONE;
    case KEY_END:
        ex->selected = ex->row_count > 0 ? ex->row_count - 1 : 0;
        return EX_NONE;
    case KEY_ARROW_RIGHT:
    case 'l':
        if (s && s->dir) {
            if (!s->expanded) {
                s->expanded = true;
                explorer_flatten(ex);
            } else if (ex->selected + 1 < ex->row_count &&
                       ex->rows[ex->selected + 1]->depth > s->depth) {
                ex->selected++;
            }
        }
        return EX_NONE;
    case KEY_ARROW_LEFT:
    case 'h':
        if (s && s->dir && s->expanded) {
            s->expanded = false;
            explorer_flatten(ex);
        } else {
            int p = parent_row(ex);
            if (p >= 0) ex->selected = p;
        }
        return EX_NONE;
    case '\r':
    case '\n':
    case ' ':
        if (!s) return EX_NONE;
        if (s->dir) {
            s->expanded = !s->expanded;
            explorer_flatten(ex);
            return EX_NONE;
        }
        return EX_OPEN;
    case 'a':
    case 'n':
        return EX_NEW_FILE;
    case 'A':
    case 'N':
        return EX_NEW_DIR;
    case 'r':
    case KEY_F2:
        return s ? EX_RENAME : EX_NONE;
    case 'd':
    case KEY_DELETE:
        return s ? EX_DELETE : EX_NONE;
    case 'R':
    case KEY_F5:
        return EX_REFRESH;
    case '.':
        ex->show_hidden = !ex->show_hidden;
        explorer_refresh(ex);
        return EX_NONE;
    case 'q':
        return EX_CLOSE;
    }
    return EX_PASS;
}

/* ── Drawing ─────────────────────────────────────────────────── */

typedef struct { char *buf; size_t len, cap; } Out;

static void o_put(Out *o, const char *s, size_t n) {
    if (o->len + n + 1 > o->cap) {
        size_t nc = o->cap ? o->cap * 2 : 16384;
        while (nc < o->len + n + 1) nc *= 2;
        char *nb = realloc(o->buf, nc);
        if (!nb) return;
        o->buf = nb;
        o->cap = nc;
    }
    memcpy(o->buf + o->len, s, n);
    o->len += n;
}

FORGE_PRINTF(2, 3)
static void o_fmt(Out *o, const char *fmt, ...) {
    char tmp[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(tmp, sizeof(tmp), fmt, ap);
    va_end(ap);
    if (n > (int)sizeof(tmp) - 1) n = (int)sizeof(tmp) - 1;
    if (n > 0) o_put(o, tmp, (size_t)n);
}

static void o_colors(Out *o, ThemeColor fg, ThemeColor bg) {
    o_fmt(o, "\x1b[38;2;%u;%u;%um\x1b[48;2;%u;%u;%um", fg.r, fg.g, fg.b, bg.r, bg.g, bg.b);
}

static int o_clip(Out *o, const char *s, int cols) {
    size_t len = strlen(s), i = 0;
    int used = 0;
    while (i < len) {
        size_t next = utf8_grapheme_next(s, len, i);
        if (next <= i) break;
        int w = utf8_grapheme_width(s, len, i);
        if (w < 0) w = 0;
        unsigned char c = (unsigned char)s[i];
        if (c < 0x20 || c == 0x7f) { o_put(o, "?", 1); w = 1; }
        else if (used + w > cols) break;
        else o_put(o, s + i, next - i);
        used += w;
        i = next;
    }
    return used;
}

void explorer_render(Explorer *ex, const ForgeTheme *t, int row, int col,
                     int width, int height, ExplorerStatusFn status, void *ud) {
    if (!t || width < 4 || height < 2) return;
    Out o = {0};
    ThemeColor bg = t->gutter_bg;
    int rows = height - 1;
    if (ex->selected < ex->scroll) ex->scroll = ex->selected;
    if (ex->selected >= ex->scroll + rows) ex->scroll = ex->selected - rows + 1;
    if (ex->scroll > ex->row_count - rows) ex->scroll = ex->row_count - rows;
    if (ex->scroll < 0) ex->scroll = 0;

    /* The border goes on the editor side: right normally, left when the
       explorer is docked on the right. */
    bool bl = ex->border_left;
#define EX_BORDER_LEFT(r) do { if (bl) { o_fmt(&o, "\x1b[%d;%dH", (r), col); \
        o_colors(&o, t->gutter_fg, bg); o_put(&o, "\xe2\x94\x82", 3); } } while (0)
    int ccol = bl ? col + 1 : col;

    /* Header: root folder name */
    EX_BORDER_LEFT(row);
    o_fmt(&o, "\x1b[%d;%dH", row, ccol);
    o_colors(&o, ex->focused ? t->accent : t->comment, bg);
    o_put(&o, "\x1b[1m", 4);
    char head[PATH_MAX + 8];
    snprintf(head, sizeof(head), " %s", ex->top.name ? ex->top.name : "(no folder)");
    int used = o_clip(&o, head, width - 1);
    o_put(&o, "\x1b[22m", 5);
    for (; used < width - 1; used++) o_put(&o, " ", 1);
    if (!bl) {
        o_colors(&o, t->gutter_fg, bg);
        o_put(&o, "\xe2\x94\x82", 3);
    }

    for (int r = 0; r < rows; r++) {
        int idx = ex->scroll + r;
        EX_BORDER_LEFT(row + 1 + r);
        o_fmt(&o, "\x1b[%d;%dH", row + 1 + r, ccol);
        ThemeColor rbg = bg;
        if (idx == ex->selected && idx < ex->row_count)
            rbg = ex->focused ? t->selection : t->line_highlight;
        o_colors(&o, t->fg, rbg);
        int u = 0;
        if (idx < ex->row_count) {
            ExNode *n = ex->rows[idx];
            int indent = n->depth * 2 + 1;
            for (int k = 0; k < indent && u < width - 1; k++, u++) o_put(&o, " ", 1);
            unsigned gs = status ? status(n->path, n->dir, ud) : 0;
            ThemeColor fc = n->dir ? t->function_color : t->fg;
            if (gs & GFS_CONFLICT) fc = t->error;
            else if (gs & GFS_UNTRACKED) fc = t->hint;
            else if (gs & (GFS_MODIFIED | GFS_DELETED)) fc = t->warning;
            else if (gs & GFS_STAGED) fc = t->info;
            o_colors(&o, n->dir ? t->comment : fc, rbg);
            const char *icon = n->dir ? (n->expanded ? "\xe2\x96\xbe " : "\xe2\x96\xb8 ") : "  ";
            u += o_clip(&o, icon, width - 1 - u);
            o_colors(&o, fc, rbg);
            u += o_clip(&o, n->name, width - 1 - u - (gs ? 2 : 0));
            if (gs && u < width - 2) {
                for (; u < width - 3; u++) o_put(&o, " ", 1);
                const char *mark = (gs & GFS_CONFLICT) ? "!" : (gs & GFS_UNTRACKED) ? "U"
                                 : (gs & GFS_DELETED) ? "D" : (gs & GFS_MODIFIED) ? "M" : "S";
                o_put(&o, " ", 1);
                o_put(&o, mark, 1);
                u += 2;
            }
        } else if (idx == 0 && ex->row_count == 0) {
            o_colors(&o, t->comment, rbg);
            u += o_clip(&o, "  (empty — press a for a new file)", width - 1);
        }
        o_colors(&o, t->fg, rbg);
        for (; u < width - 1; u++) o_put(&o, " ", 1);
        if (!bl) {
            o_colors(&o, t->gutter_fg, bg);
            o_put(&o, "\xe2\x94\x82", 3);
        }
    }
#undef EX_BORDER_LEFT
    o_put(&o, "\x1b[0m", 4);
    if (o.len) (void)write(STDOUT_FILENO, o.buf, o.len);
    free(o.buf);
}
