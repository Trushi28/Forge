#include "plugin.h"
#include "compat.h"
#ifdef _WIN32
#include "win_proc.h"
#endif
#include "forge_api.h"
#include "buffer.h"
#include "render.h"
#include "utf8.h"
#include <errno.h>
#include <limits.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <sys/wait.h>
#include <dirent.h>
#include <dlfcn.h>
#include <ctype.h>
#include <sys/resource.h>

/* ══════════════════════════════════════════════════════════════
   Global plugin host pointer — used by forge_api functions
   to register callbacks from within loaded plugins.
   ══════════════════════════════════════════════════════════════ */

static PluginHost *g_plugin_host = NULL;
static int g_worker_sandbox_state = -1;

/* Top-level runtime paths differ between distributions: Arch has /lib64 ->
   usr/lib, Debian and Ubuntu have /lib64 -> usr/lib64, and some systems have
   a real /lib. The ELF interpreter is found through /lib64, so the sandbox
   must reproduce the host's layout rather than assume one. */
#define SANDBOX_MAX_ARGS 64

static void sandbox_add_compat_path(const char **argv, int *n, char (*store)[PATH_MAX],
                                    int *used, const char *path) {
    struct stat st;
    if (lstat(path, &st) != 0 || *used >= 8 || *n > SANDBOX_MAX_ARGS - 4) return;
    if (S_ISLNK(st.st_mode)) {
        ssize_t len = readlink(path, store[*used], PATH_MAX - 1);
        if (len <= 0) return;
        store[*used][len] = '\0';
        argv[(*n)++] = "--symlink";
        argv[(*n)++] = store[(*used)++];
        argv[(*n)++] = path;
    } else if (S_ISDIR(st.st_mode)) {
        argv[(*n)++] = "--ro-bind";
        argv[(*n)++] = path;
        argv[(*n)++] = path;
    }
}

/* The argument vector is built in the parent, before fork(): the child runs
   under resource limits (and, in sanitizer builds, cannot allocate), so it
   must do nothing but exec. */
typedef struct {
    const char *argv[SANDBOX_MAX_ARGS + 32];
    char links[8][PATH_MAX];
} SandboxArgs;

/* Describe a worker run with a private mount, PID, IPC, UTS and network
   namespace. Only the system runtime is readable; /tmp is the sole writable
   location. */
static void sandbox_args_build(SandboxArgs *sa, const char *path) {
    const char **argv = sa->argv;
    char (*links)[PATH_MAX] = sa->links;
    int used = 0, n = 0;
    argv[n++] = "bwrap";
    argv[n++] = "--unshare-all";
    argv[n++] = "--die-with-parent";
    argv[n++] = "--new-session";
    argv[n++] = "--ro-bind"; argv[n++] = "/usr"; argv[n++] = "/usr";
    sandbox_add_compat_path(argv, &n, links, &used, "/lib");
    sandbox_add_compat_path(argv, &n, links, &used, "/lib64");
    sandbox_add_compat_path(argv, &n, links, &used, "/bin");
    sandbox_add_compat_path(argv, &n, links, &used, "/sbin");
    argv[n++] = "--ro-bind"; argv[n++] = "/etc"; argv[n++] = "/etc";
    argv[n++] = "--proc"; argv[n++] = "/proc";
    argv[n++] = "--dev"; argv[n++] = "/dev";
    argv[n++] = "--tmpfs"; argv[n++] = "/tmp";
    argv[n++] = "--dir"; argv[n++] = "/plugin";
    argv[n++] = "--ro-bind"; argv[n++] = path; argv[n++] = "/plugin/worker";
    argv[n++] = "--chdir"; argv[n++] = "/tmp";
    argv[n++] = "--clearenv";
    argv[n++] = "--setenv"; argv[n++] = "HOME"; argv[n++] = "/tmp";
    argv[n++] = "--setenv"; argv[n++] = "TMPDIR"; argv[n++] = "/tmp";
    argv[n++] = "--setenv"; argv[n++] = "PATH"; argv[n++] = "/usr/bin:/bin";
    argv[n++] = "--";
    argv[n++] = "/plugin/worker";
    argv[n] = NULL;
}

static void exec_worker_sandboxed(const SandboxArgs *sa) {
    execvp("bwrap", (char *const *)sa->argv);
}

bool plugin_worker_sandbox_available(void) {
    if (g_worker_sandbox_state >= 0) return g_worker_sandbox_state != 0;
    if (access("/usr/bin/true", X_OK) != 0) {
        g_worker_sandbox_state = 0;
        return false;
    }
    static SandboxArgs probe_args;
    sandbox_args_build(&probe_args, "/usr/bin/true");
    pid_t pid = fork();
    if (pid == 0) {
        FILE *null = freopen("/dev/null", "w", stderr);
        (void)null;
        exec_worker_sandboxed(&probe_args);
        _exit(127);
    }
    if (pid < 0) {
        g_worker_sandbox_state = 0;
        return false;
    }
    int status = 0;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno == EINTR) continue;
        g_worker_sandbox_state = 0;
        return false;
    }
    g_worker_sandbox_state = WIFEXITED(status) && WEXITSTATUS(status) == 0;
    return g_worker_sandbox_state != 0;
}

/* ══════════════════════════════════════════════════════════════
   Editor context — set by main.c so plugin API functions can
   access the active buffer, cursor, render state, etc.
   ══════════════════════════════════════════════════════════════ */

static EditorContext *g_editor_ctx = NULL;

static bool plugin_user_dir(char *out, size_t cap) {
    const char *xdg = getenv("XDG_CONFIG_HOME");
    if (xdg && forge_path_is_abs(xdg)) {
        int n = snprintf(out, cap, "%s/forge/plugins", xdg);
        return n >= 0 && (size_t)n < cap;
    }
    const char *home = getenv("HOME");
    if (!home || !home[0]) return false;
    int n = snprintf(out, cap, "%s/.config/forge/plugins", home);
    return n >= 0 && (size_t)n < cap;
}

static bool mkdir_parents(const char *path) {
    char temp[1024];
    size_t len = strlen(path);
    if (len == 0 || len >= sizeof(temp)) return false;
    memcpy(temp, path, len + 1);
    for (char *p = temp + 1; *p; p++) {
        if (*p != '/') continue;
        *p = '\0';
        if (mkdir(temp, 0700) != 0 && errno != EEXIST) return false;
        struct stat st;
        if (stat(temp, &st) != 0 || !S_ISDIR(st.st_mode)) return false;
        *p = '/';
    }
    if (mkdir(temp, 0700) != 0 && errno != EEXIST) return false;
    struct stat st;
    return stat(temp, &st) == 0 && S_ISDIR(st.st_mode);
}

/* Compile a worker. With no output path it goes to the user plugin folder
   as <name>.forge-plugin (a loose, unmanaged worker); with one, it goes
   there instead, e.g. next to a forge-plugin.toml for `forge plugin install`. */
static bool build_worker_c(const char *source, const char *output) {
    if (!source || !*source) return false;
    const char *base = strrchr(source, '/');
    base = base ? base + 1 : source;
    size_t base_len = strlen(base);
    if (base_len <= 2 || strcmp(base + base_len - 2, ".c") != 0) {
        fprintf(stderr, "forge: plugin build expects a .c source file\n");
        return false;
    }
    char dir[1024], target[1024], temp[1024];
    int n;
    if (output && *output) {
        n = snprintf(target, sizeof(target), "%s", output);
        if (n < 0 || (size_t)n >= sizeof(target)) return false;
        snprintf(dir, sizeof(dir), "%s", target);
        char *slash = strrchr(dir, '/');
        if (slash == dir) dir[1] = '\0';
        else if (slash) *slash = '\0';
        else snprintf(dir, sizeof(dir), ".");
    } else {
        if (!plugin_user_dir(dir, sizeof(dir)) || !mkdir_parents(dir)) {
            fprintf(stderr, "forge: cannot create plugin directory\n");
            return false;
        }
        n = snprintf(target, sizeof(target), "%s/%.*s.forge-plugin",
                     dir, (int)(base_len - 2), base);
        if (n < 0 || (size_t)n >= sizeof(target)) return false;
    }
    n = snprintf(temp, sizeof(temp), "%s/.plugin-build-XXXXXX", dir);
    if (n < 0 || (size_t)n >= sizeof(temp)) return false;
    int tmpfd = mkstemp(temp);
    if (tmpfd < 0) {
        perror("forge: create plugin build file");
        return false;
    }
    close(tmpfd);

#ifdef _WIN32
    const char *cc_argv[] = {"gcc", "-std=c11", "-O2", "-Wall", "-Wextra", source, "-o", temp, NULL};
    pid_t pid = win_spawn(cc_argv, NULL, NULL, -1, 1, 2, WIN_SPAWN_CONSOLE);
    if (0) {
#else
    pid_t pid = fork();
    if (pid == 0) {
#endif
        execlp("cc", "cc", "-std=c11", "-O2", "-Wall", "-Wextra",
               source, "-o", temp, (char *)NULL);
        perror("forge: execute C compiler");
        _exit(127);
    }
    if (pid < 0) {
        perror("forge: fork compiler");
        unlink(temp);
        return false;
    }
    int status;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno == EINTR) continue;
        unlink(temp);
        return false;
    }
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0 || chmod(temp, 0755) != 0 ||
        rename(temp, target) != 0) {
        fprintf(stderr, "forge: plugin worker build failed\n");
        unlink(temp);
        return false;
    }
    printf("forge: built worker -> %s\n", target);
    return true;
}

int plugin_cli(int argc, char **argv) {
    if ((argc == 3 || argc == 4) && strcmp(argv[1], "build") == 0)
        return build_worker_c(argv[2], argc == 4 ? argv[3] : NULL) ? 0 : 1;
    return pluginmgr_cli(argc, argv);
}

static void worker_close(PluginWorker *worker, bool terminate) {
    if (!worker || !worker->running) return;
    if (worker->input_fd >= 0) close(worker->input_fd);
    if (worker->output_fd >= 0) close(worker->output_fd);
    worker->input_fd = worker->output_fd = -1;
    worker->exit_status = -1;
    if (terminate && worker->pid > 0) {
        int status;
        /* Already gone (a zombie): keep how it ended. Otherwise stop it. */
        if (waitpid(worker->pid, &status, WNOHANG) == worker->pid) {
            worker->exit_status = status;
        } else if (kill(worker->pid, SIGTERM) == 0) {
            usleep(1000);
            if (waitpid(worker->pid, &status, WNOHANG) != worker->pid) {
                kill(worker->pid, SIGKILL);
                while (waitpid(worker->pid, &status, 0) < 0 && errno == EINTR) {}
            }
            worker->exit_status = status;
        }
    }
    worker->running = false;
    worker->pid = 0;
    worker->read_len = 0;
}

static bool json_escape(const char *src, char *dst, size_t cap, size_t *used) {
    static const char hex[] = "0123456789abcdef";
    size_t n = 0;
    for (const unsigned char *p = (const unsigned char *)(src ? src : ""); *p; p++) {
        char escaped[6];
        size_t len = 1;
        escaped[0] = (char)*p;
        if (*p == '"' || *p == '\\') {
            escaped[0] = '\\'; escaped[1] = (char)*p; len = 2;
        } else if (*p < 0x20) {
            escaped[0] = '\\'; escaped[1] = 'u'; escaped[2] = '0'; escaped[3] = '0';
            escaped[4] = hex[*p >> 4]; escaped[5] = hex[*p & 15]; len = 6;
        }
        if (n + len >= cap) return false;
        memcpy(dst + n, escaped, len);
        n += len;
    }
    *used = n;
    return true;
}

static bool worker_write_line(PluginWorker *worker, const char *line, size_t len);
static void worker_crashed(PluginWorker *worker, bool terminate);

static unsigned long g_input_seq;
void plugin_note_input(void) { g_input_seq++; }
unsigned long plugin_input_seq(void) { return g_input_seq; }

static bool worker_send_event(PluginWorker *worker, const char *event,
                              const char *filepath, int key) {
    char line[PLUGIN_WORKER_MAX_LINE];
    int head = snprintf(line, sizeof(line),
                        "{\"protocol\":%d,\"event\":\"%s\",\"key\":%d,\"seq\":%lu,\"file\":\"",
                        PLUGIN_PROTOCOL, event, key, g_input_seq);
    if (head < 0 || (size_t)head >= sizeof(line)) return false;
    size_t escaped = 0;
    if (!json_escape(filepath, line + head, sizeof(line) - (size_t)head, &escaped))
        return false;
    size_t len = (size_t)head + escaped;
    if (len + 3 >= sizeof(line)) return false;
    line[len++] = '"'; line[len++] = '}'; line[len++] = '\n';
    /* Pipes are nonblocking: a full pipe drops the event instead of stalling
       the editor. A partial line would desynchronize the stream, so stop worker. */
    return worker_write_line(worker, line, len);
}

/* Position just after `"field":` (whitespace skipped), or NULL. */
static const char *json_field_value(const char *json, const char *field) {
    char key[64];
    if (snprintf(key, sizeof(key), "\"%s\"", field) >= (int)sizeof(key)) return NULL;
    const char *p = strstr(json, key);
    if (!p) return NULL;
    p += strlen(key);
    while (*p == ' ' || *p == '\t') p++;
    if (*p++ != ':') return NULL;
    while (*p == ' ' || *p == '\t') p++;
    return p;
}

static const char *json_decode_string(const char *p, char *out, size_t out_cap);

static bool json_get_string(const char *json, const char *field,
                            char *out, size_t out_cap) {
    const char *p = json_field_value(json, field);
    return p && json_decode_string(p, out, out_cap) != NULL;
}

static bool json_get_int(const char *json, const char *field, long *out) {
    const char *p = json_field_value(json, field);
    if (!p) return false;
    char *end = NULL;
    errno = 0;
    long v = strtol(p, &end, 10);
    if (errno || end == p) return false;
    *out = v;
    return true;
}

static bool json_get_bool(const char *json, const char *field) {
    const char *p = json_field_value(json, field);
    return p && strncmp(p, "true", 4) == 0;
}

/* Decode the JSON string starting at p (which must point at '"').
   Returns the position after the closing quote, or NULL. */
static const char *json_decode_string(const char *p, char *out, size_t out_cap) {
    if (*p++ != '"') return NULL;
    size_t n = 0;
    while (*p && *p != '"') {
        unsigned char c = (unsigned char)*p++;
        if (c == '\\') {
            if (!*p) return NULL;
            c = (unsigned char)*p++;
            if (c == 'n') c = '\n';
            else if (c == 'r') c = '\r';
            else if (c == 't') c = '\t';
            else if (c == 'b') c = '\b';
            else if (c == 'f') c = '\f';
            else if (c == 'u') {
                uint32_t cp = 0;
                for (int i = 0; i < 4; i++) {
                    if (!*p) return NULL;
                    unsigned char h = (unsigned char)*p++;
                    int v = h >= '0' && h <= '9' ? h - '0' :
                            h >= 'a' && h <= 'f' ? h - 'a' + 10 :
                            h >= 'A' && h <= 'F' ? h - 'A' + 10 : -1;
                    if (v < 0) return NULL;
                    cp = (cp << 4) | (uint32_t)v;
                }
                if (cp >= 0xd800 && cp <= 0xdbff) {
                    if (!p[0] || !p[1] || p[0] != '\\' || p[1] != 'u') return NULL;
                    p += 2;
                    uint32_t low = 0;
                    for (int i = 0; i < 4; i++) {
                        if (!*p) return NULL;
                        unsigned char h = (unsigned char)*p++;
                        int v = h >= '0' && h <= '9' ? h - '0' :
                                h >= 'a' && h <= 'f' ? h - 'a' + 10 :
                                h >= 'A' && h <= 'F' ? h - 'A' + 10 : -1;
                        if (v < 0) return NULL;
                        low = (low << 4) | (uint32_t)v;
                    }
                    if (low < 0xdc00 || low > 0xdfff) return NULL;
                    cp = 0x10000 + ((cp - 0xd800) << 10) + (low - 0xdc00);
                } else if (cp >= 0xdc00 && cp <= 0xdfff) {
                    return NULL;
                }
                if (cp == 0) return NULL;
                char encoded[4];
                size_t encoded_len = utf8_encode(cp, encoded);
                if (n + encoded_len >= out_cap) return NULL;
                memcpy(out + n, encoded, encoded_len);
                n += encoded_len;
                continue;
            } else if (c != '"' && c != '\\' && c != '/') return NULL;
        }
        if (c == 0) return NULL;
        if (n + 1 >= out_cap) return NULL;
        out[n++] = (char)c;
    }
    if (*p != '"') return NULL;
    out[n] = '\0';
    return p + 1;
}

/* Terminal-safe text: control characters (including ESC) become spaces. */
static void strip_controls(char *s) {
    for (unsigned char *p = (unsigned char *)s; *p; p++)
        if (*p < 0x20 || *p == 0x7f) *p = ' ';
}

static bool valid_utf8(const char *text, size_t len) {
    for (size_t i = 0; i < len;) {
        uint32_t cp;
        size_t n = utf8_decode(text + i, len - i, &cp);
        if (!n || (cp == 0xfffd && n == 1)) return false;
        i += n;
    }
    return true;
}

/* Write one JSON line to a worker; see worker_send_event about failures. */
static bool worker_write_line(PluginWorker *worker, const char *line, size_t len) {
    ssize_t written = write(worker->input_fd, line, len);
    if (written == (ssize_t)len) return true;
    if (written >= 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR))
        worker_crashed(worker, true);
    return false;
}

#define WORKER_READ_MAX 3072   /* raw bytes in one response value */

static void worker_answer_request(PluginWorker *worker, long id, const char *what) {
    char value[WORKER_READ_MAX + 1] = "";
    bool truncated = false, ok = false;
    const char *error = NULL;
    if (!g_editor_ctx || !g_editor_ctx->read_value)
        error = "unsupported";
    else if (!g_editor_ctx->allow_worker_read)
        error = "permission denied ([plugins] allow_read = false)";
    else if (!(ok = g_editor_ctx->read_value(what, value, sizeof(value), &truncated)))
        error = "unknown value";
    char line[PLUGIN_WORKER_MAX_LINE * 6];
    char what_safe[40];
    snprintf(what_safe, sizeof(what_safe), "%s", what);
    for (char *p = what_safe; *p; p++)
        if (!(isalnum((unsigned char)*p) || *p == '_')) *p = '_';
    int n = snprintf(line, sizeof(line),
                     "{\"protocol\":%d,\"event\":\"response\",\"id\":%ld,\"what\":\"%s\",\"ok\":%s,",
                     PLUGIN_PROTOCOL, id, what_safe, ok ? "true" : "false");
    if (n < 0 || (size_t)n >= sizeof(line)) return;
    size_t len = (size_t)n, used = 0;
    if (ok) {
        len += (size_t)snprintf(line + len, sizeof(line) - len, "\"truncated\":%s,\"value\":\"",
                                truncated ? "true" : "false");
        if (!json_escape(value, line + len, sizeof(line) - len - 4, &used)) return;
        len += used;
        line[len++] = '"';
    } else {
        len += (size_t)snprintf(line + len, sizeof(line) - len, "\"error\":\"%s\"", error);
    }
    line[len++] = '}';
    line[len++] = '\n';
    (void)worker_write_line(worker, line, len);
}

/* Parse "lines":["a","b",...] into rows; returns the count or -1. */
static int json_get_lines(const char *json, const char *field,
                          char (*rows)[PLUGIN_WIDGET_LINE], int max) {
    const char *p = json_field_value(json, field);
    if (!p || *p++ != '[') return -1;
    int n = 0;
    for (;;) {
        while (*p == ' ' || *p == '\t' || *p == ',') p++;
        if (*p == ']') return n;
        if (*p != '"') return -1;
        char tmp[1024];
        const char *next = json_decode_string(p, tmp, sizeof(tmp));
        if (!next) return -1;
        if (n < max) {
            snprintf(rows[n], PLUGIN_WIDGET_LINE, "%s", tmp);
            strip_controls(rows[n]);
            n++;
        }
        p = next;
    }
}

static bool worker_handle_line(PluginWorker *worker, const char *line) {
    if (line[0] != '{') return false;
    long protocol = 0;
    if (!json_get_int(line, "protocol", &protocol) || protocol < 2 || protocol > PLUGIN_PROTOCOL)
        return false;
    char action[32], message[257];
    if (!json_get_string(line, "action", action, sizeof(action))) return false;
    /* A manifest limits what a managed worker may ask for. */
    unsigned need = plugin_perm_for_action(action);
    if (need && !(worker->perms & need)) {
        if (!(worker->denied_notice & need) && g_editor_ctx && g_editor_ctx->render) {
            worker->denied_notice |= need;
            char who[64];
            snprintf(who, sizeof(who), "%s", worker->name);
            strip_controls(who);
            render_set_status(g_editor_ctx->render,
                              "plugin %s was refused \"%s\": its manifest has no \"%s\" permission",
                              who, action, plugin_perm_name(need));
            g_editor_ctx->render->full_redraw = true;
        }
        return true;
    }
    if (strcmp(action, "notify") == 0) {
        if (!json_get_string(line, "message", message, sizeof(message))) return false;
        strip_controls(message);
        if (g_editor_ctx && g_editor_ctx->render) {
            render_set_status(g_editor_ctx->render, "%s", message);
            g_editor_ctx->render->full_redraw = true;
        }
        return true;
    }
    /* Edits tied to an event are dropped once newer input has arrived. */
    long seq = 0;
    bool stale = json_get_int(line, "seq", &seq) && (unsigned long)seq != g_input_seq;
    if (strcmp(action, "insert") == 0 || strcmp(action, "replace_selection") == 0) {
        char text[1025];
        if (!json_get_string(line, "text", text, sizeof(text))) return false;
        size_t len = strlen(text);
        if (!valid_utf8(text, len)) return false;
        if (!g_editor_ctx || stale) return true;
        if (action[0] == 'r') {
            if (protocol < 3) return false;
            if (g_editor_ctx->replace_selection) g_editor_ctx->replace_selection(text, len);
        } else if (len && g_editor_ctx->edit_insert) {
            g_editor_ctx->edit_insert(text, len, json_get_bool(line, "keep_cursor"));
        } else if (len && g_editor_ctx->worker_insert) {
            g_editor_ctx->worker_insert(text, len);
        }
        return true;
    }
    if (protocol < 3) return false;
    if (strcmp(action, "delete") == 0) {
        long before = 0, after = 0;
        (void)json_get_int(line, "before", &before);
        (void)json_get_int(line, "after", &after);
        if (before < 0 || before > 64 || after < 0 || after > 64) return false;
        if (!stale && (before || after) && g_editor_ctx && g_editor_ctx->edit_delete_around)
            g_editor_ctx->edit_delete_around((int)before, (int)after);
        return true;
    }
    if (strcmp(action, "set_status") == 0) {
        if (!json_get_string(line, "text", message, sizeof(message))) return false;
        strip_controls(message);
        if (g_editor_ctx && g_editor_ctx->set_status_field)
            g_editor_ctx->set_status_field(worker->name, message);
        return true;
    }
    if (strcmp(action, "open_file") == 0) {
        char path[1024], err[160] = "";
        if (!json_get_string(line, "path", path, sizeof(path))) return false;
        if (g_editor_ctx && g_editor_ctx->open_file &&
            !g_editor_ctx->open_file(path, err, sizeof(err)) && g_editor_ctx->render) {
            strip_controls(err);
            render_set_status(g_editor_ctx->render, "%s: %s", worker->name, err);
        }
        return true;
    }
    if (strcmp(action, "goto") == 0) {
        long ln = 0, col = 1;
        if (!json_get_int(line, "line", &ln)) return false;
        (void)json_get_int(line, "col", &col);
        if (ln < 1 || ln > INT_MAX || col < 1 || col > INT_MAX) return false;
        if (!stale && g_editor_ctx && g_editor_ctx->goto_pos)
            g_editor_ctx->goto_pos((int)ln, (int)col);
        return true;
    }
    if (strcmp(action, "render_widget") == 0) {
        static char rows[PLUGIN_WIDGET_MAX_LINES][PLUGIN_WIDGET_LINE];
        char title[PLUGIN_WIDGET_LINE] = "";
        if (json_get_string(line, "title", title, sizeof(title))) strip_controls(title);
        int n = json_get_lines(line, "lines", rows, PLUGIN_WIDGET_MAX_LINES);
        if (n < 0) return false;
        if (g_editor_ctx && g_editor_ctx->render_widget)
            g_editor_ctx->render_widget(worker->name, title[0] ? title : worker->name,
                                        (const char (*)[PLUGIN_WIDGET_LINE])rows, n);
        return true;
    }
    if (strcmp(action, "request") == 0) {
        long id = 0;
        char what[32];
        if (!json_get_int(line, "id", &id) || !json_get_string(line, "what", what, sizeof(what)))
            return false;
        worker_answer_request(worker, id, what);
        return true;
    }
    return false;
}

static void worker_read_available(PluginWorker *worker) {
    char incoming[512];
    size_t budget = 8192;
    for (;;) {
        size_t request = budget < sizeof(incoming) ? budget : sizeof(incoming);
        ssize_t got = read(worker->output_fd, incoming, request);
        if (got < 0 && errno == EINTR) continue;
        if (got < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
        if (got <= 0) {
            worker_crashed(worker, true);
            return;
        }
        budget -= (size_t)got;
        for (ssize_t i = 0; i < got; i++) {
            char c = incoming[i];
            if (c == '\n') {
                worker->read_buffer[worker->read_len] = '\0';
                if (worker->read_len && !worker_handle_line(worker, worker->read_buffer)) {
                    fprintf(stderr, "forge: invalid worker response from %s\n", worker->name);
                    worker_crashed(worker, true);
                    return;
                }
                worker->read_len = 0;
            } else if (worker->read_len + 1 < sizeof(worker->read_buffer)) {
                worker->read_buffer[worker->read_len++] = c;
            } else {
                fprintf(stderr, "forge: worker response too large: %s\n", worker->name);
                worker_crashed(worker, true);
                return;
            }
        }
        if (budget == 0) break;
    }
    int status = 0;
    pid_t worker_pid_before_close = worker->pid;
    pid_t result = waitpid(worker->pid, &status, WNOHANG);
    if (result == worker->pid || (result < 0 && errno == ECHILD)) {
        worker_close(worker, false);
        worker->exit_status = result == worker_pid_before_close ? status : -1;
        worker_crashed(worker, false);
    }
}

void plugin_set_editor_context(EditorContext *ctx) {
    g_editor_ctx = ctx;
}

/* ══════════════════════════════════════════════════════════════
   Shell hooks — execute shell commands on editor events

   The command string can contain $FILE which is replaced with
   the actual file path. Commands run in the background (forked)
   so they don't block the editor.
   ══════════════════════════════════════════════════════════════ */

/* Expand $FILE as one safely quoted shell argument. In config, write
   `formatter $FILE` without adding quotes around the placeholder.
   Returns false if the result does not fit. */
static bool expand_file_token(const char *command, const char *filepath,
                              char *expanded, size_t cap) {
    size_t elen = 0, clen = strlen(command);
    for (size_t i = 0; i < clen; i++) {
        bool file_token = command[i] == '$' && i + 5 <= clen &&
                          memcmp(command + i + 1, "FILE", 4) == 0 &&
                          (i + 5 == clen || !(isalnum((unsigned char)command[i + 5]) ||
                                               command[i + 5] == '_'));
        if (!file_token) {
            if (elen + 1 >= cap) return false;
            expanded[elen++] = command[i];
            continue;
        }

        const char *value = filepath ? filepath : "";
#ifdef _WIN32
        /* cmd.exe: double quotes (a Windows path cannot contain one). */
        size_t vlen = strlen(value);
        if (strchr(value, '"') || elen + vlen + 3 >= cap) return false;
        expanded[elen++] = '"';
        memcpy(expanded + elen, value, vlen);
        elen += vlen;
        expanded[elen++] = '"';
        i += 4;
        continue;
#endif
        if (elen + 2 >= cap) return false;
        expanded[elen++] = '\'';
        for (const char *p = value; *p; p++) {
            if (*p == '\'') {
                if (elen + 4 >= cap) return false;
                memcpy(expanded + elen, "'\\''", 4);
                elen += 4;
            } else {
                if (elen + 1 >= cap) return false;
                expanded[elen++] = *p;
            }
        }
        if (elen + 1 >= cap) return false;
        expanded[elen++] = '\'';
        i += 4;
    }
    expanded[elen] = '\0';
    return true;
}

void plugin_run_hook(const char *command, const char *filepath) {
    plugin_run_hook_env(command, filepath, NULL, NULL);
}

void plugin_run_hook_env(const char *command, const char *filepath, const char *cwd,
                         const char *const *env) {
    if (!command || command[0] == '\0') return;
    char expanded[4096];
    if (!expand_file_token(command, filepath, expanded, sizeof(expanded))) return;

#ifdef _WIN32
    /* cmd.exe /c, in the background, output discarded, like sh -c below. */
    (void)win_spawn_shell(expanded, cwd, env, -1, -1, -1, WIN_SPAWN_DETACHED);
    while (waitpid(-1, NULL, WNOHANG) > 0) {}
    return;
#endif
    /* Fork and exec in background */
    pid_t pid = fork();
    if (pid == 0) {
        /* Child process */
        setsid();  /* detach from terminal */
        if (cwd && cwd[0] && chdir(cwd) != 0) _exit(127);
        for (int i = 0; env && env[i]; i++) {
            const char *eq = strchr(env[i], '=');
            if (!eq || eq == env[i]) continue;
            char name[64];
            size_t n = (size_t)(eq - env[i]);
            if (n >= sizeof(name)) continue;
            memcpy(name, env[i], n);
            name[n] = '\0';
            setenv(name, eq + 1, 1);
        }

        /* Redirect stdout/stderr to /dev/null */
        freopen("/dev/null", "w", stdout);
        freopen("/dev/null", "w", stderr);

        execl("/bin/sh", "sh", "-c", expanded, (char *)NULL);
        _exit(127);
    }

    /* Parent: don't wait (fire and forget) */
    /* Reap zombie later */
    if (pid > 0) {
        /* Non-blocking wait to reap any previous zombies */
        while (waitpid(-1, NULL, WNOHANG) > 0) {}
    }
}

/* ══════════════════════════════════════════════════════════════
   Legacy in-process C plugin loading

   This path is intentionally opt-in: dlopen plugins run with the
   editor's full privileges and can crash or corrupt the editor.
   ══════════════════════════════════════════════════════════════ */

void plugin_host_init(PluginHost *ph) {
    memset(ph, 0, sizeof(*ph));
    ph->initialized = true;
    g_plugin_host = ph;

    /* Default per-user search path, honoring the XDG config directory. */
    if (plugin_user_dir(ph->search_paths[0], sizeof(ph->search_paths[0]))) {
        ph->search_path_count = 1;
    }
}

static int g_restart_base_ms = 1000;
void plugin_set_restart_delay_ms(int ms) { g_restart_base_ms = ms > 0 ? ms : 1000; }

static long long now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void worker_tell(const char *fmt, const char *name) {
    if (g_editor_ctx && g_editor_ctx->render) {
        render_set_status(g_editor_ctx->render, fmt, name);
        g_editor_ctx->render->full_redraw = true;
    }
    fprintf(stderr, "forge: ");
    fprintf(stderr, fmt, name);
    fputc('\n', stderr);
}

/* The worker ended on its own (or broke the protocol). A clean exit(0) is a
   worker that chose to stop; anything else is restarted with a growing delay,
   at most three times a minute. */
static void worker_crashed(PluginWorker *worker, bool terminate) {
    worker_close(worker, terminate);
    int st = worker->exit_status;
    if (st != -1 && WIFEXITED(st) && WEXITSTATUS(st) == 0) {
        worker->crashed = false;
        return;
    }
    long long now = now_ms();
    int recent = 0;
    for (int i = 0; i < 3; i++)
        if (worker->restarts_ms[i] && now - worker->restarts_ms[i] < 60000) recent++;
    if (recent >= 3) {
        worker->crashed = false;
        worker->disabled = true;
        worker_tell("Plugin %s keeps crashing; it is off until plugins are reloaded", worker->name);
        return;
    }
    worker->crashed = true;
    worker->restart_due_ms = now + ((long long)g_restart_base_ms << recent);   /* 1 s, 2 s, 4 s */
    worker_tell("Plugin %s stopped unexpectedly; restarting it", worker->name);
}

static bool worker_start_as(PluginHost *ph, const char *path, const char *name,
                            unsigned perms, bool managed) {
    if (!ph || !path) return false;
    /* A slot for this path is reused (it keeps its restart history). */
    int slot = -1;
    for (int i = 0; i < ph->worker_count; i++) {
        if (strcmp(ph->workers[i].path, path) != 0) continue;
        if (ph->workers[i].running) return true;
        slot = i;
    }
    if (slot < 0 && ph->worker_count >= PLUGIN_MAX_WORKERS) return false;
    struct stat st;
    if (lstat(path, &st) != 0 || !S_ISREG(st.st_mode) || access(path, X_OK) != 0)
        return false;
    if (!plugin_worker_sandbox_available()) {
        static bool told;           /* once per run, not once per plugin or reload */
        if (!told) {
            told = true;
#ifdef __linux__
            worker_tell("Worker plugins not started: they need Bubblewrap (bwrap) and user namespaces%s", "");
#else
            worker_tell("Worker plugins not started: their sandbox (Bubblewrap) is Linux-only for now%s", "");
#endif
        }
        return false;
    }
    char resolved_path[PATH_MAX];
    if (!realpath(path, resolved_path)) return false;

    int to_child[2], from_child[2];
    if (forge_pipe_cloexec(to_child) != 0) return false;
    if (forge_pipe_cloexec(from_child) != 0) {
        close(to_child[0]); close(to_child[1]); return false;
    }
    static SandboxArgs worker_args;
    sandbox_args_build(&worker_args, resolved_path);
    pid_t pid = fork();
    if (pid == 0) {
        struct rlimit cpu_limit = {30, 30};
        struct rlimit memory_limit = {512u * 1024u * 1024u,
                                      512u * 1024u * 1024u};
        struct rlimit fd_limit = {32, 32};
        struct rlimit core_limit = {0, 0};
        (void)setrlimit(RLIMIT_CPU, &cpu_limit);
        (void)setrlimit(RLIMIT_AS, &memory_limit);
        (void)setrlimit(RLIMIT_NOFILE, &fd_limit);
        (void)setrlimit(RLIMIT_CORE, &core_limit);
        (void)dup2(to_child[0], STDIN_FILENO);
        (void)dup2(from_child[1], STDOUT_FILENO);
        close(to_child[0]); close(to_child[1]);
        close(from_child[0]); close(from_child[1]);
        long max_fd = sysconf(_SC_OPEN_MAX);
        if (max_fd < 0 || max_fd > 65536) max_fd = 65536;
        for (int fd = STDERR_FILENO + 1; fd < max_fd; fd++) close(fd);
        exec_worker_sandboxed(&worker_args);
        _exit(127);
    }
    close(to_child[0]); close(from_child[1]);
    if (pid < 0) {
        close(to_child[1]); close(from_child[0]); return false;
    }

    int in_flags = fcntl(to_child[1], F_GETFL, 0);
    int out_flags = fcntl(from_child[0], F_GETFL, 0);
    if (in_flags < 0 || out_flags < 0 ||
        fcntl(to_child[1], F_SETFL, in_flags | O_NONBLOCK) < 0 ||
        fcntl(from_child[0], F_SETFL, out_flags | O_NONBLOCK) < 0) {
        close(to_child[1]); close(from_child[0]);
        kill(pid, SIGKILL);
        while (waitpid(pid, NULL, 0) < 0 && errno == EINTR) {}
        return false;
    }

    PluginWorker *worker = slot >= 0 ? &ph->workers[slot] : &ph->workers[ph->worker_count++];
    long long history[3] = {0, 0, 0};
    if (slot >= 0) memcpy(history, worker->restarts_ms, sizeof(history));
    memset(worker, 0, sizeof(*worker));
    memcpy(worker->restarts_ms, history, sizeof(history));
    worker->exit_status = -1;
    snprintf(worker->path, sizeof(worker->path), "%s", path);
    const char *base = strrchr(path, '/');
    snprintf(worker->name, sizeof(worker->name), "%s", name ? name : (base ? base + 1 : path));
    worker->perms = perms;
    worker->managed = managed;
    worker->pid = pid;
    worker->input_fd = to_child[1];
    worker->output_fd = from_child[0];
    worker->running = true;
    fprintf(stderr, "forge: started plugin worker: %s\n", worker->name);
    return true;
}

/* A loose .forge-plugin file has no manifest, so nothing limits it. */
static bool worker_start(PluginHost *ph, const char *path) {
    return worker_start_as(ph, path, NULL, PLUGIN_PERM_ALL, false);
}

int plugin_workers_load_dir(PluginHost *ph, const char *dir) {
    if (!ph || !ph->initialized || !dir) return 0;
    /* Reloading forgets crashes: disabled workers get a fresh start. */
    for (int i = 0; i < ph->worker_count;) {
        if (ph->workers[i].running) { i++; continue; }
        ph->workers[i] = ph->workers[--ph->worker_count];
        memset(&ph->workers[ph->worker_count], 0, sizeof(ph->workers[0]));
    }
    DIR *d = opendir(dir);
    if (!d) return 0;
    int loaded = 0;
    struct dirent *entry;
    while ((entry = readdir(d)) != NULL) {
        const char *dot = strrchr(entry->d_name, '.');
        if (!dot || strcmp(dot, ".forge-plugin") != 0) continue;
        char full_path[1024];
        int n = snprintf(full_path, sizeof(full_path), "%s/%s", dir, entry->d_name);
        if (n < 0 || (size_t)n >= sizeof(full_path)) continue;
        if (worker_start(ph, full_path)) loaded++;
    }
    closedir(d);
    /* Managed plugins: only the ones you enabled, held to their manifest. */
    PluginInfo managed[PLUGIN_MAX_WORKERS];
    int m = pluginmgr_enabled_workers(dir, managed, PLUGIN_MAX_WORKERS);
    for (int i = 0; i < m; i++)
        if (worker_start_as(ph, managed[i].entry_path, managed[i].name, managed[i].perms, true))
            loaded++;
    return loaded;
}

static void workers_send_event(PluginHost *ph, const char *event,
                               const char *filepath, int key) {
    for (int i = 0; i < ph->worker_count; i++) {
        PluginWorker *worker = &ph->workers[i];
        if (worker->running)
            (void)worker_send_event(worker, event, filepath, key);
    }
}

void plugin_workers_poll(PluginHost *ph) {
    if (!ph || !ph->initialized) return;
    for (int i = 0; i < ph->worker_count; i++)
        if (ph->workers[i].running) worker_read_available(&ph->workers[i]);
    long long now = now_ms();
    for (int i = 0; i < ph->worker_count; i++) {
        PluginWorker *w = &ph->workers[i];
        if (w->running || !w->crashed || w->disabled || now < w->restart_due_ms) continue;
        char path[sizeof(w->path)], name[sizeof(w->name)];
        snprintf(path, sizeof(path), "%s", w->path);
        snprintf(name, sizeof(name), "%s", w->name);
        unsigned perms = w->perms;
        bool managed = w->managed;
        /* Remember this restart; the oldest of the three drops out. */
        memmove(&w->restarts_ms[1], &w->restarts_ms[0], 2 * sizeof(w->restarts_ms[0]));
        w->restarts_ms[0] = now;
        w->crashed = false;
        if (!worker_start_as(ph, path, name, perms, managed)) {
            w->disabled = true;
            worker_tell("Plugin %s could not be restarted", name);
        }
    }
}

/* Drop slots of workers that are gone for good; a crashed worker waiting
   for its restart keeps its slot. */
static void workers_compact(PluginHost *ph) {
    for (int i = 0; i < ph->worker_count;) {
        if (ph->workers[i].running || (ph->workers[i].crashed && !ph->workers[i].disabled)) {
            i++;
            continue;
        }
        ph->workers[i] = ph->workers[--ph->worker_count];
        memset(&ph->workers[ph->worker_count], 0, sizeof(ph->workers[0]));
    }
}

int plugin_workers_reconcile(PluginHost *ph, const char *dir, int slot) {
    if (!ph || !ph->initialized || !dir || slot < 0 || slot >= 4) return 0;
    char state[1100];
    snprintf(state, sizeof(state), "%s", dir);
    char *slash = strrchr(state, '/');
    if (!slash) return 0;
    snprintf(slash, sizeof(state) - (size_t)(slash - state), "/plugins.toml");
    struct stat st;
    long s = 0, ns = 0;
    if (stat(state, &st) == 0) { s = (long)FORGE_ST_MTIM(st).tv_sec; ns = (long)FORGE_ST_MTIM(st).tv_nsec; }
    if (s == ph->state_stamp[slot][0] && ns == ph->state_stamp[slot][1]) return 0;
    ph->state_stamp[slot][0] = s;
    ph->state_stamp[slot][1] = ns;

    PluginInfo want[PLUGIN_MAX_WORKERS];
    int n = pluginmgr_enabled_workers(dir, want, PLUGIN_MAX_WORKERS);
    int changed = 0;
    for (int i = 0; i < ph->worker_count; i++) {
        PluginWorker *w = &ph->workers[i];
        if (!w->managed || (!w->running && !w->crashed)) continue;
        bool keep = false;
        for (int k = 0; k < n && !keep; k++)
            keep = strcmp(want[k].entry_path, w->path) == 0;
        if (!keep && strncmp(w->path, dir, strlen(dir)) == 0) {
            worker_close(w, true);
            w->crashed = false;          /* disabled while waiting to restart: stay off */
            changed++;
        }
    }
    workers_compact(ph);
    for (int k = 0; k < n; k++) {
        bool running = false;
        for (int i = 0; i < ph->worker_count && !running; i++)
            running = ph->workers[i].running && strcmp(ph->workers[i].path, want[k].entry_path) == 0;
        if (!running && worker_start_as(ph, want[k].entry_path, want[k].name, want[k].perms, true))
            changed++;
    }
    return changed;
}

void plugin_workers_stop_all(PluginHost *ph) {
    if (!ph) return;
    for (int i = 0; i < ph->worker_count; i++)
        worker_close(&ph->workers[i], true);
    ph->worker_count = 0;
}

void plugin_host_free(PluginHost *ph) {
    plugin_workers_stop_all(ph);
    /* Unload all plugins */
    for (int i = 0; i < ph->plugin_count; i++) {
        if (ph->plugins[i].handle) {
            dlclose(ph->plugins[i].handle);
            ph->plugins[i].handle = NULL;
        }
        ph->plugins[i].loaded = false;
    }
    ph->plugin_count = 0;
    ph->on_save_count = 0;
    ph->on_open_count = 0;
    ph->on_close_count = 0;
    ph->on_keypress_count = 0;
    ph->initialized = false;
    g_plugin_host = NULL;
}

bool plugin_host_load(PluginHost *ph, const char *path) {
    if (!ph || !ph->initialized) return false;
    if (ph->plugin_count >= PLUGIN_MAX_LOADED) return false;

    /* Check if already loaded */
    for (int i = 0; i < ph->plugin_count; i++) {
        if (strcmp(ph->plugins[i].path, path) == 0 && ph->plugins[i].loaded)
            return true;  /* already loaded */
    }

    /* dlopen the plugin */
    void *handle = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (!handle) {
        fprintf(stderr, "forge: plugin load error: %s: %s\n", path, dlerror());
        return false;
    }

    /* Register in our list */
    LoadedPlugin *lp = &ph->plugins[ph->plugin_count];
    strncpy(lp->path, path, sizeof(lp->path) - 1);

    /* Extract basename for name */
    const char *basename = strrchr(path, '/');
    basename = basename ? basename + 1 : path;
    strncpy(lp->name, basename, sizeof(lp->name) - 1);

    lp->handle = handle;
    lp->loaded = true;
    ph->plugin_count++;

    /* The plugin's constructor (FORGE_PLUGIN_INIT) has already run
       during dlopen, so callbacks are already registered via the
       plugin_register_on_* functions. */

    fprintf(stderr, "forge: loaded plugin: %s\n", lp->name);
    return true;
}

void plugin_host_unload(PluginHost *ph, const char *name) {
    for (int i = 0; i < ph->plugin_count; i++) {
        if (strcmp(ph->plugins[i].name, name) == 0 && ph->plugins[i].loaded) {
            if (ph->plugins[i].handle)
                dlclose(ph->plugins[i].handle);
            ph->plugins[i].handle = NULL;
            ph->plugins[i].loaded = false;
            fprintf(stderr, "forge: unloaded plugin: %s\n", name);
            return;
        }
    }
}

int plugin_host_load_dir(PluginHost *ph, const char *dir) {
    DIR *d = opendir(dir);
    if (!d) return 0;

    int loaded = 0;
    struct dirent *entry;

    while ((entry = readdir(d)) != NULL) {
        /* Only load .so files */
        const char *dot = strrchr(entry->d_name, '.');
        if (!dot || strcmp(dot, ".so") != 0) continue;

        char full_path[1024];
        snprintf(full_path, sizeof(full_path), "%s/%s", dir, entry->d_name);

        if (plugin_host_load(ph, full_path))
            loaded++;
    }

    closedir(d);
    return loaded;
}

/* ══════════════════════════════════════════════════════════════
   Fire events to all registered plugin callbacks
   ══════════════════════════════════════════════════════════════ */

void plugin_on_save(PluginHost *ph, const char *filepath) {
    if (!ph || !ph->initialized) return;
    workers_send_event(ph, "save", filepath, 0);
    for (int i = 0; i < ph->on_save_count; i++) {
        if (ph->on_save_cbs[i])
            ph->on_save_cbs[i](filepath);
    }
}

void plugin_on_open(PluginHost *ph, const char *filepath) {
    if (!ph || !ph->initialized) return;
    workers_send_event(ph, "open", filepath, 0);
    for (int i = 0; i < ph->on_open_count; i++) {
        if (ph->on_open_cbs[i])
            ph->on_open_cbs[i](filepath);
    }
}

void plugin_on_close(PluginHost *ph, const char *filepath) {
    if (!ph || !ph->initialized) return;
    workers_send_event(ph, "close", filepath, 0);
    for (int i = 0; i < ph->on_close_count; i++) {
        if (ph->on_close_cbs[i])
            ph->on_close_cbs[i](filepath);
    }
}

void plugin_on_keypress(PluginHost *ph, int key, void *buf) {
    if (!ph || !ph->initialized) return;
    workers_send_event(ph, "keypress",
        g_editor_ctx && g_editor_ctx->filepath ? *g_editor_ctx->filepath : NULL, key);
    for (int i = 0; i < ph->on_keypress_count; i++) {
        if (ph->on_keypress_cbs[i])
            ph->on_keypress_cbs[i](key, buf);
    }
}

/* ══════════════════════════════════════════════════════════════
   Plugin API registration — called by plugins via forge_api.h

   These are the implementations of forge_on_save() etc. that
   the loaded .so plugins call during their init.
   ══════════════════════════════════════════════════════════════ */

void plugin_register_on_save(plugin_save_cb cb) {
    if (!g_plugin_host) return;
    if (g_plugin_host->on_save_count < PLUGIN_MAX_CALLBACKS)
        g_plugin_host->on_save_cbs[g_plugin_host->on_save_count++] = cb;
}

void plugin_register_on_open(plugin_open_cb cb) {
    if (!g_plugin_host) return;
    if (g_plugin_host->on_open_count < PLUGIN_MAX_CALLBACKS)
        g_plugin_host->on_open_cbs[g_plugin_host->on_open_count++] = cb;
}

void plugin_register_on_close(plugin_close_cb cb) {
    if (!g_plugin_host) return;
    if (g_plugin_host->on_close_count < PLUGIN_MAX_CALLBACKS)
        g_plugin_host->on_close_cbs[g_plugin_host->on_close_count++] = cb;
}

void plugin_register_on_keypress(plugin_keypress_cb cb) {
    if (!g_plugin_host) return;
    if (g_plugin_host->on_keypress_count < PLUGIN_MAX_CALLBACKS)
        g_plugin_host->on_keypress_cbs[g_plugin_host->on_keypress_count++] = cb;
}

/* ══════════════════════════════════════════════════════════════
   Forge API implementations — called by plugins

   These provide the actual forge_on_save(), forge_insert(), etc.
   function bodies that match the declarations in forge_api.h.
   ══════════════════════════════════════════════════════════════ */

/* ── Event registration ────────────────────────────────────── */

void forge_on_save(forge_save_cb cb)     { plugin_register_on_save(cb); }
void forge_on_open(forge_open_cb cb)     { plugin_register_on_open(cb); }
void forge_on_close(forge_close_cb cb)   { plugin_register_on_close(cb); }
void forge_on_keypress(forge_keypress_cb cb) {
    /* Cast: forge_keypress_cb uses ForgeBuffer*, plugin_keypress_cb uses void*.
       They are ABI-compatible (both pointer-sized). */
    plugin_register_on_keypress((plugin_keypress_cb)cb);
}

/* ── Editor actions ────────────────────────────────────────── */

void forge_notify(const char *message) {
    if (!message) return;
    if (g_editor_ctx && g_editor_ctx->render) {
        render_set_status(g_editor_ctx->render, "%s", message);
    } else {
        /* Fallback if no editor context yet (e.g. during plugin init) */
        fprintf(stderr, "forge-plugin: %s\n", message);
    }
}

void forge_insert(const char *text) {
    if (!text || !g_editor_ctx || !g_editor_ctx->buf) return;
    int len = (int)strlen(text);
    if (len == 0) return;
    if (g_editor_ctx->edit_insert) {     /* undo + collaboration aware */
        g_editor_ctx->edit_insert(text, (size_t)len, false);
        return;
    }

    size_t pos = buffer_get_offset(g_editor_ctx->buf,
                                   *g_editor_ctx->cx,
                                   *g_editor_ctx->cy);
    buffer_insert(g_editor_ctx->buf, pos, text, len);
    *g_editor_ctx->cx += len;
}

void forge_delete(int n) {
    if (n <= 0 || !g_editor_ctx || !g_editor_ctx->buf) return;
    if (g_editor_ctx->edit_delete_before) {
        g_editor_ctx->edit_delete_before(n);
        return;
    }

    size_t pos = buffer_get_offset(g_editor_ctx->buf,
                                   *g_editor_ctx->cx,
                                   *g_editor_ctx->cy);
    if (pos == 0) return;
    size_t del = (size_t)n < pos ? (size_t)n : pos;
    buffer_delete(g_editor_ctx->buf, pos - del, del);
    *g_editor_ctx->cx -= (int)del;
    if (*g_editor_ctx->cx < 0) *g_editor_ctx->cx = 0;
}

void forge_cursor_move(int col_delta, int row_delta) {
    if (!g_editor_ctx) return;
    if (col_delta != 0 && g_editor_ctx->cx) {
        *g_editor_ctx->cx += col_delta;
        if (*g_editor_ctx->cx < 0) *g_editor_ctx->cx = 0;
    }
    if (row_delta != 0 && g_editor_ctx->cy) {
        *g_editor_ctx->cy += row_delta;
        if (*g_editor_ctx->cy < 0) *g_editor_ctx->cy = 0;
    }
}

void forge_replace_selection(const char *text) {
    if (text && g_editor_ctx && g_editor_ctx->replace_selection)
        g_editor_ctx->replace_selection(text, strlen(text));
}

void forge_set_status(const char *text) {
    if (!g_editor_ctx || !g_editor_ctx->set_status_field) return;
    char clean[257];
    snprintf(clean, sizeof(clean), "%s", text ? text : "");
    strip_controls(clean);
    g_editor_ctx->set_status_field("native", clean);
}

bool forge_open_file(const char *path) {
    char err[160];
    return path && g_editor_ctx && g_editor_ctx->open_file &&
           g_editor_ctx->open_file(path, err, sizeof(err));
}

void forge_goto(int line, int col) {
    if (g_editor_ctx && g_editor_ctx->goto_pos && line >= 1 && col >= 1)
        g_editor_ctx->goto_pos(line, col);
}

void forge_render_widget(const char *title, const char *const *lines, int count) {
    if (!g_editor_ctx || !g_editor_ctx->render_widget) return;
    static char rows[PLUGIN_WIDGET_MAX_LINES][PLUGIN_WIDGET_LINE];
    int n = 0;
    for (int i = 0; lines && i < count && n < PLUGIN_WIDGET_MAX_LINES; i++) {
        snprintf(rows[n], PLUGIN_WIDGET_LINE, "%s", lines[i] ? lines[i] : "");
        strip_controls(rows[n]);
        n++;
    }
    char t[PLUGIN_WIDGET_LINE];
    snprintf(t, sizeof(t), "%s", title ? title : "plugin");
    strip_controls(t);
    g_editor_ctx->render_widget("native", t, (const char (*)[PLUGIN_WIDGET_LINE])rows, n);
}

void forge_run(const char *cmd) {
    plugin_run_hook(cmd, NULL);
}

const char *forge_get_filepath(void) {
    if (g_editor_ctx && g_editor_ctx->filepath)
        return *g_editor_ctx->filepath;
    return NULL;
}

/* ── Buffer query ──────────────────────────────────────────── */

/* ForgeBuffer is opaque to plugins. The API functions ignore the
   buf parameter and use the global editor context instead. */
struct ForgeBuffer { int _unused; };

size_t forge_buffer_line_count(ForgeBuffer *buf) {
    (void)buf;  /* use editor context's active buffer */
    if (!g_editor_ctx || !g_editor_ctx->buf) return 0;
    return buffer_line_count(g_editor_ctx->buf);
}

char *forge_buffer_get_line(ForgeBuffer *buf, int line) {
    (void)buf;
    if (!g_editor_ctx || !g_editor_ctx->buf) return NULL;
    return buffer_get_line(g_editor_ctx->buf, line);
}

void forge_buffer_get_cursor(ForgeBuffer *buf, int *line, int *col) {
    (void)buf;
    if (!g_editor_ctx) {
        if (line) *line = 0;
        if (col) *col = 0;
        return;
    }
    if (line) *line = g_editor_ctx->cy ? *g_editor_ctx->cy : 0;
    if (col)  *col  = g_editor_ctx->cx ? *g_editor_ctx->cx : 0;
}

size_t forge_buffer_char_count(ForgeBuffer *buf) {
    (void)buf;
    if (!g_editor_ctx || !g_editor_ctx->buf) return 0;
    return buffer_total_len(g_editor_ctx->buf);
}

size_t forge_buffer_word_count(ForgeBuffer *buf) {
    (void)buf;
    if (!g_editor_ctx || !g_editor_ctx->buf) return 0;

    char *text = buffer_get_text(g_editor_ctx->buf);
    if (!text) return 0;

    size_t words = 0;
    bool in_word = false;
    for (size_t i = 0; text[i]; i++) {
        if (isspace((unsigned char)text[i])) {
            in_word = false;
        } else if (!in_word) {
            in_word = true;
            words++;
        }
    }
    free(text);
    return words;
}

/* ── Legacy widget API ─────────────────────────────────────── */

ForgeWidget *forge_widget_new(const char *name, int slot, int priority) {
    ForgeWidget *w = calloc(1, sizeof(ForgeWidget));
    if (w) {
        if (name) strncpy(w->name, name, sizeof(w->name) - 1);
        w->slot = slot;
        w->priority = priority;
        w->dirty = true;
    }
    return w;
}

void forge_widget_set_render_cb(ForgeWidget *w, forge_widget_render_cb cb) {
    if (w) w->render_cb = cb;
}

void forge_widget_set_key_cb(ForgeWidget *w, forge_widget_key_cb cb) {
    if (w) w->key_cb = cb;
}

void forge_widget_mark_dirty(ForgeWidget *w) {
    if (!w) return;
    w->dirty = true;
    if (g_editor_ctx && g_editor_ctx->render && g_editor_ctx->render->ui) {
        RenderState *r = g_editor_ctx->render;
        int slot_id = w->slot;
        if (slot_id >= 0 && slot_id < SLOT_COUNT) {
            int start_row = r->ui->slots[slot_id].row - 1;
            int num_rows = r->ui->slots[slot_id].height;
            render_mark_dirty(r, start_row, num_rows);
        }
    }
}

void forge_widget_register(ForgeWidget *w) {
    if (w && g_editor_ctx && g_editor_ctx->render) {
        render_register_widget(g_editor_ctx->render, w);
    }
}

void forge_widget_write(ForgeWidget *w, int row, int col,
                        const char *text, unsigned int fg_color,
                        unsigned int bg_color) {
    if (!w || !text) return;
    if (!g_editor_ctx || !g_editor_ctx->render || !g_editor_ctx->render->ui) return;
    
    RenderState *r = g_editor_ctx->render;
    int slot_id = w->slot;
    if (slot_id < 0 || slot_id >= SLOT_COUNT) return;
    
    int slot_row = r->ui->slots[slot_id].row;
    int slot_col = r->ui->slots[slot_id].col;
    int screen_row = slot_row + row;
    int screen_col = slot_col + col;
    
    unsigned int r_fg = (fg_color >> 16) & 0xFF;
    unsigned int g_fg = (fg_color >> 8) & 0xFF;
    unsigned int b_fg = fg_color & 0xFF;
    
    unsigned int r_bg = (bg_color >> 16) & 0xFF;
    unsigned int g_bg = (bg_color >> 8) & 0xFF;
    unsigned int b_bg = bg_color & 0xFF;
    
    char buf[4096];
    int blen = snprintf(buf, sizeof(buf), "\x1b[%d;%dH\x1b[38;2;%u;%u;%um\x1b[48;2;%u;%u;%um%s\x1b[0m",
                        screen_row, screen_col, r_fg, g_fg, b_fg, r_bg, g_bg, b_bg, text);
    if (blen > 0) {
        (void)write(STDOUT_FILENO, buf, blen);
    }
}

int plugin_run_command_sync(const char *command, const char *filepath,
                            int timeout_ms, char *err, size_t err_cap) {
    if (err && err_cap) err[0] = '\0';
    if (!command || !command[0]) return -1;
    char expanded[4096];
    if (!expand_file_token(command, filepath, expanded, sizeof(expanded))) return -1;
    int errpipe[2];
    if (pipe(errpipe) != 0) return -1;
#ifdef _WIN32
    pid_t pid = win_spawn_shell(expanded, NULL, NULL, -1, -1, errpipe[1], 0);
#else
    pid_t pid = fork();
#endif
    if (pid < 0) {
        close(errpipe[0]);
        close(errpipe[1]);
        return -1;
    }
#ifdef _WIN32
    if (0) {
#else
    if (pid == 0) {
#endif
        setsid();
        int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            dup2(devnull, STDIN_FILENO);
            dup2(devnull, STDOUT_FILENO);
        }
        dup2(errpipe[1], STDERR_FILENO);
        close(errpipe[0]);
        execl("/bin/sh", "sh", "-c", expanded, (char *)NULL);
        _exit(127);
    }
    close(errpipe[1]);
    fcntl(errpipe[0], F_SETFL, O_NONBLOCK);
    size_t got = 0;
    int status = 0;
    int waited = 0;
    for (;;) {
        char tmp[256];
        ssize_t n;
        while (
#ifdef _WIN32
               win_fd_readable(errpipe[0]) > 0 &&     /* read() on a pipe blocks there */
#endif
               (n = read(errpipe[0], tmp, sizeof(tmp))) > 0) {
            for (ssize_t k = 0; k < n && err && got + 1 < err_cap; k++)
                err[got++] = tmp[k] == '\n' ? ' ' : tmp[k];
        }
        pid_t r = waitpid(pid, &status, WNOHANG);
        if (r == pid) break;
        if (r < 0) { status = -1; break; }
        if (waited >= timeout_ms) {
            kill(-pid, SIGKILL);
            kill(pid, SIGKILL);
            waitpid(pid, &status, 0);
            close(errpipe[0]);
            if (err && err_cap) snprintf(err, err_cap, "timed out after %d ms", timeout_ms);
            return -2;
        }
        usleep(10000);
        waited += 10;
    }
    ssize_t n;
    char tmp[256];
    while ((n = read(errpipe[0], tmp, sizeof(tmp))) > 0) {
        for (ssize_t k = 0; k < n && err && got + 1 < err_cap; k++)
            err[got++] = tmp[k] == '\n' ? ' ' : tmp[k];
    }
    close(errpipe[0]);
    if (err && err_cap) err[got < err_cap ? got : err_cap - 1] = '\0';
    if (status == -1) return -1;
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}
