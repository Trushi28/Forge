#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "loclist.h"
#include "compat.h"
#ifdef _WIN32
#include "win_proc.h"
#endif
#include "input.h"
#include "utf8.h"
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

void loclist_clear(LocList *ll) {
    for (int i = 0; i < ll->count; i++) {
        free(ll->items[i].path);
        free(ll->items[i].text);
    }
    ll->count = 0;
    ll->selected = 0;
    ll->scroll = 0;
    ll->truncated = false;
}

void loclist_free(LocList *ll) {
    loclist_clear(ll);
    free(ll->items);
    ll->items = NULL;
    ll->cap = 0;
}

static char *clean_text(const char *s) {
    size_t n = strlen(s);
    while (n > 0 && (s[n - 1] == '\n' || s[n - 1] == '\r')) n--;
    char *o = malloc(n + 1);
    if (!o) return NULL;
    size_t j = 0;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c == '\t') o[j++] = ' ';
        else if (c < 0x20 || c == 0x7f) continue;
        else o[j++] = (char)c;
    }
    o[j] = '\0';
    return o;
}

bool loclist_add(LocList *ll, const char *path, int line, int col, const char *text) {
    if (ll->count >= LOCLIST_MAX_ITEMS) {
        ll->truncated = true;
        return false;
    }
    if (ll->count == ll->cap) {
        int nc = ll->cap ? ll->cap * 2 : 64;
        LocItem *ni = realloc(ll->items, (size_t)nc * sizeof(LocItem));
        if (!ni) return false;
        ll->items = ni;
        ll->cap = nc;
    }
    LocItem *it = &ll->items[ll->count];
    it->path = strdup(path ? path : "");
    it->text = clean_text(text ? text : "");
    if (!it->path || !it->text) {
        free(it->path);
        free(it->text);
        return false;
    }
    it->line = line < 1 ? 1 : line;
    it->col = col < 0 ? 0 : col;
    ll->count++;
    return true;
}

static bool parse_int(const char **p, int *out) {
    const char *s = *p;
    if (*s < '0' || *s > '9') return false;
    long v = 0;
    while (*s >= '0' && *s <= '9') {
        v = v * 10 + (*s - '0');
        if (v > 100000000) return false;
        s++;
    }
    *out = (int)v;
    *p = s;
    return true;
}

bool loclist_parse_grep_line(const char *s, char **path, int *line, int *col,
                             const char **text) {
    /* The path may contain ':' — look for the first ":<digits>:" run. */
    for (const char *c = strchr(s, ':'); c; c = strchr(c + 1, ':')) {
        const char *p = c + 1;
        int ln = 0, cl = 0;
        if (!parse_int(&p, &ln) || *p != ':') continue;
        p++;
        const char *q = p;
        if (parse_int(&q, &cl) && *q == ':') p = q + 1;
        else cl = 0;
        size_t plen = (size_t)(c - s);
        if (plen == 0) return false;
        *path = strndup(s, plen);
        if (!*path) return false;
        *line = ln;
        *col = cl;
        *text = p;
        return true;
    }
    return false;
}

static bool have_program(const char *name) {
    const char *path = getenv("PATH");
    if (!path) return false;
    char *dup = strdup(path);
    if (!dup) return false;
    bool found = false;
#ifdef _WIN32
    const char *sep = ";", *ext = ".exe";
#else
    const char *sep = ":", *ext = "";
#endif
    for (char *save = NULL, *dir = strtok_r(dup, sep, &save); dir && !found;
         dir = strtok_r(NULL, sep, &save)) {
        char full[1024];
        snprintf(full, sizeof(full), "%s/%s%s", dir, name, ext);
        found = access(full, X_OK) == 0;
    }
    free(dup);
    return found;
}

/* 64 bits: long is 32 bits on Windows, too small for the uptime in ms. */
static long long now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

int loclist_search(LocList *ll, const char *root, const char *pattern,
                   bool regex, bool case_sensitive, int timeout_ms,
                   char *err, size_t err_cap) {
    if (err && err_cap) err[0] = '\0';
    loclist_clear(ll);
    snprintf(ll->root, sizeof(ll->root), "%s", root ? root : ".");
    if (!pattern || !pattern[0]) return 0;

    const char *argv[24];
    int a = 0;
    if (have_program("rg")) {
        argv[a++] = "rg";
        argv[a++] = "--vimgrep";
        argv[a++] = "--no-heading";
        argv[a++] = "--color=never";
        argv[a++] = "--max-columns=400";
        argv[a++] = "--max-columns-preview";
        argv[a++] = case_sensitive ? "-s" : "-S";
        if (!regex) argv[a++] = "-F";
        argv[a++] = "-e";
        argv[a++] = pattern;
        argv[a++] = "--";
        argv[a++] = ".";
    } else if (have_program("grep")) {
        argv[a++] = "grep";
        argv[a++] = "-rnI";
        argv[a++] = "--exclude-dir=.git";
        argv[a++] = "--exclude-dir=node_modules";
        argv[a++] = "--exclude-dir=target";
        argv[a++] = regex ? "-E" : "-F";
        if (!case_sensitive) argv[a++] = "-i";
        argv[a++] = "-e";
        argv[a++] = pattern;
        argv[a++] = "--";
        argv[a++] = ".";
    } else {
        if (err) snprintf(err, err_cap, "neither rg nor grep is installed");
        return -1;
    }
    argv[a] = NULL;

    int out[2], errp[2];
    if (forge_pipe_cloexec(out) != 0) return -1;
    if (forge_pipe_cloexec(errp) != 0) { close(out[0]); close(out[1]); return -1; }
#ifdef _WIN32
    pid_t pid = win_spawn(argv, ll->root, NULL, -1, out[1], errp[1], 0);
    if (pid < 0) {
        close(out[0]); close(out[1]); close(errp[0]); close(errp[1]);
        if (err) snprintf(err, err_cap, "could not start %s", argv[0]);
        return -1;
    }
    if (0) {
#else
    pid_t pid = fork();
    if (pid < 0) {
        close(out[0]); close(out[1]); close(errp[0]); close(errp[1]);
        if (err) snprintf(err, err_cap, "fork: %s", strerror(errno));
        return -1;
    }
    if (pid == 0) {
#endif
        setpgid(0, 0);
        if (chdir(ll->root) != 0) _exit(126);
        int devnull = open("/dev/null", O_RDONLY);
        if (devnull >= 0) dup2(devnull, STDIN_FILENO);
        dup2(out[1], STDOUT_FILENO);
        dup2(errp[1], STDERR_FILENO);
        execvp(argv[0], (char *const *)argv);
        _exit(127);
    }
    close(out[1]);
    close(errp[1]);

    char *acc = NULL;
    size_t acc_len = 0, acc_cap = 0;
    char ebuf[256];
    size_t elen = 0;
    long long deadline = now_ms() + (timeout_ms > 0 ? timeout_ms : 10000);
    bool timed_out = false, out_open = true, err_open = true;
    while (out_open || err_open) {
        long long left = deadline - now_ms();
        if (left <= 0) { timed_out = true; break; }
        struct pollfd pf[2] = {{out[0], POLLIN, 0}, {errp[0], POLLIN, 0}};
        int pr = poll(pf, 2, (int)(left > 200 ? 200 : left));
        if (pr < 0 && errno != EINTR) break;
        if (out_open && (pf[0].revents & (POLLIN | POLLHUP))) {
            char chunk[8192];
            ssize_t n = read(out[0], chunk, sizeof(chunk));
            if (n <= 0) out_open = false;
            else {
                /* Parse complete lines as they arrive. */
                if (acc_len + (size_t)n + 1 > acc_cap) {
                    size_t nc = acc_cap ? acc_cap * 2 : 16384;
                    while (nc < acc_len + (size_t)n + 1) nc *= 2;
                    char *na = realloc(acc, nc);
                    if (!na) { out_open = false; continue; }
                    acc = na;
                    acc_cap = nc;
                }
                memcpy(acc + acc_len, chunk, (size_t)n);
                acc_len += (size_t)n;
                acc[acc_len] = '\0';
                char *start = acc, *nl;
                while ((nl = memchr(start, '\n', acc_len - (size_t)(start - acc)))) {
                    *nl = '\0';
                    char *path = NULL;
                    int line = 0, col = 0;
                    const char *text = NULL;
                    if (loclist_parse_grep_line(start, &path, &line, &col, &text)) {
                        const char *p = path;
                        if (p[0] == '.' && p[1] == '/') p += 2;
                        loclist_add(ll, p, line, col, text);
                        free(path);
                    }
                    start = nl + 1;
                }
                size_t rest = acc_len - (size_t)(start - acc);
                memmove(acc, start, rest);
                acc_len = rest;
                if (ll->truncated) break;
            }
        }
        if (err_open && (pf[1].revents & (POLLIN | POLLHUP))) {
            char chunk[512];
            ssize_t n = read(errp[0], chunk, sizeof(chunk));
            if (n <= 0) err_open = false;
            else if (elen < sizeof(ebuf) - 1) {
                size_t take = (size_t)n < sizeof(ebuf) - 1 - elen ? (size_t)n : sizeof(ebuf) - 1 - elen;
                memcpy(ebuf + elen, chunk, take);
                elen += take;
            }
        }
    }
    if (timed_out || ll->truncated) kill(-pid, SIGKILL);
    close(out[0]);
    close(errp[0]);
    free(acc);
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    ebuf[elen] = '\0';
    if (timed_out) {
        ll->truncated = true;
        if (err) snprintf(err, err_cap, "search stopped after %d s", timeout_ms / 1000);
    } else if (WIFEXITED(status) && WEXITSTATUS(status) >= 2 && ll->count == 0) {
        /* rg/grep exit 1 = no match, 2 = error (bad regex, ...) */
        char *nl = strchr(ebuf, '\n');
        if (nl) *nl = '\0';
        if (err) snprintf(err, err_cap, "%s", ebuf[0] ? ebuf : "search failed");
        return -1;
    }
    return ll->count;
}

bool loclist_step(LocList *ll, int delta) {
    if (ll->count <= 0) return false;
    ll->selected = ((ll->selected + delta) % ll->count + ll->count) % ll->count;
    return true;
}

LocListAction loclist_handle_key(LocList *ll, int key) {
    if (!ll->visible || !ll->focused) return LL_PASS;
    int page = LOCLIST_HEIGHT - 2;
    switch (key) {
    case KEY_ESC:
        return LL_CLOSE;
    case KEY_ARROW_UP:
    case 'k':
        if (ll->selected > 0) ll->selected--;
        return LL_NONE;
    case KEY_ARROW_DOWN:
    case 'j':
        if (ll->selected < ll->count - 1) ll->selected++;
        return LL_NONE;
    case KEY_PAGE_UP:
        ll->selected = ll->selected > page ? ll->selected - page : 0;
        return LL_NONE;
    case KEY_PAGE_DOWN:
        ll->selected += page;
        if (ll->selected >= ll->count) ll->selected = ll->count - 1;
        if (ll->selected < 0) ll->selected = 0;
        return LL_NONE;
    case KEY_HOME:
        ll->selected = 0;
        return LL_NONE;
    case KEY_END:
        ll->selected = ll->count > 0 ? ll->count - 1 : 0;
        return LL_NONE;
    case '\r':
    case '\n':
        return ll->count > 0 ? LL_OPEN : LL_NONE;
    case '\t':
        return LL_UNFOCUS;
    }
    return LL_PASS;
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
        if (used + w > cols) break;
        o_put(o, s + i, next - i);
        used += w;
        i = next;
    }
    return used;
}

void loclist_render(LocList *ll, const ForgeTheme *t, int row, int col,
                    int width, int height) {
    if (!ll->visible || !t || width < 10 || height < 2) return;
    Out o = {0};
    int rows = height - 1;
    if (ll->selected >= ll->count) ll->selected = ll->count ? ll->count - 1 : 0;
    if (ll->selected < ll->scroll) ll->scroll = ll->selected;
    if (ll->selected >= ll->scroll + rows) ll->scroll = ll->selected - rows + 1;
    if (ll->scroll < 0) ll->scroll = 0;

    /* Header */
    char head[256];
    if (ll->count == 0)
        snprintf(head, sizeof(head), " %s — no results", ll->title);
    else
        snprintf(head, sizeof(head), " %s — %d of %d%s", ll->title, ll->selected + 1,
                 ll->count, ll->truncated ? "+" : "");
    const char *hint = ll->focused ? "  ↑↓ move · Enter open · Tab editor · Esc close "
                                   : "  F4 next result · Esc close ";
    o_fmt(&o, "\x1b[%d;%dH", row, col);
    o_colors(&o, ll->focused ? t->accent : t->comment, t->gutter_bg);
    o_put(&o, "\x1b[1m", 4);
    int used = o_clip(&o, head, width);
    o_put(&o, "\x1b[22m", 5);
    int hw = (int)utf8_display_width(hint, strlen(hint));
    if (used + hw <= width) {
        for (; used < width - hw; used++) o_put(&o, " ", 1);
        o_colors(&o, t->comment, t->gutter_bg);
        used += o_clip(&o, hint, width - used);
    }
    for (; used < width; used++) o_put(&o, " ", 1);

    for (int r = 0; r < rows; r++) {
        int idx = ll->scroll + r;
        o_fmt(&o, "\x1b[%d;%dH", row + 1 + r, col);
        if (idx >= ll->count) {
            o_colors(&o, t->fg, t->bg);
            for (int x = 0; x < width; x++) o_put(&o, " ", 1);
            continue;
        }
        LocItem *it = &ll->items[idx];
        bool sel = idx == ll->selected;
        ThemeColor bg = sel ? (ll->focused ? t->selection : t->line_highlight) : t->bg;
        char loc[1200];
        if (it->col > 0) snprintf(loc, sizeof(loc), " %s:%d:%d ", it->path, it->line, it->col);
        else snprintf(loc, sizeof(loc), " %s:%d ", it->path, it->line);
        o_colors(&o, sel ? t->accent : t->function_color, bg);
        int u = o_clip(&o, loc, width / 2);
        o_colors(&o, t->fg, bg);
        const char *txt = it->text;
        while (*txt == ' ') txt++;
        u += o_clip(&o, txt, width - u);
        for (; u < width; u++) o_put(&o, " ", 1);
    }
    o_put(&o, "\x1b[0m", 4);
    if (o.len) (void)write(STDOUT_FILENO, o.buf, o.len);
    free(o.buf);
}
