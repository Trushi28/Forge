#include "pluginmgr.h"
#include "compat.h"
#include "registry.h"
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static char g_forge_version[16] = "0";

void pluginmgr_set_forge_version(const char *v) {
    snprintf(g_forge_version, sizeof(g_forge_version), "%s", v ? v : "0");
}

/* ── Permissions ───────────────────────────────────────────── */

static const struct { unsigned bit; const char *name; const char *what; } g_perms[] = {
    {PLUGIN_PERM_EDIT,   "edit",   "change the text of the open buffer and move the cursor"},
    {PLUGIN_PERM_READ,   "read",   "read the selection, the current line or the whole buffer"},
    {PLUGIN_PERM_OPEN,   "open",   "open files from the project"},
    {PLUGIN_PERM_STATUS, "status", "show messages and a segment in the status bar"},
    {PLUGIN_PERM_PANEL,  "panel",  "fill the plugin panel"},
};
#define NPERMS ((int)(sizeof(g_perms) / sizeof(g_perms[0])))

const char *plugin_perm_name(unsigned bit) {
    for (int i = 0; i < NPERMS; i++)
        if (g_perms[i].bit == bit) return g_perms[i].name;
    return "?";
}

void plugin_perm_names(unsigned perms, char *out, size_t cap) {
    size_t n = 0;
    if (cap) out[0] = '\0';
    for (int i = 0; i < NPERMS; i++) {
        if (!(perms & g_perms[i].bit)) continue;
        int w = snprintf(out + n, cap - n, "%s%s", n ? ", " : "", g_perms[i].name);
        if (w < 0 || (size_t)w >= cap - n) return;
        n += (size_t)w;
    }
    if (n == 0) snprintf(out, cap, "none");
}

unsigned plugin_perm_for_action(const char *a) {
    if (!a) return 0;
    if (!strcmp(a, "insert") || !strcmp(a, "replace_selection") || !strcmp(a, "delete") ||
        !strcmp(a, "goto")) return PLUGIN_PERM_EDIT;
    if (!strcmp(a, "request")) return PLUGIN_PERM_READ;
    if (!strcmp(a, "open_file")) return PLUGIN_PERM_OPEN;
    if (!strcmp(a, "notify") || !strcmp(a, "set_status")) return PLUGIN_PERM_STATUS;
    if (!strcmp(a, "render_widget")) return PLUGIN_PERM_PANEL;
    return 0;
}

static unsigned perm_from_name(const char *n) {
    for (int i = 0; i < NPERMS; i++)
        if (!strcmp(g_perms[i].name, n)) return g_perms[i].bit;
    return 0;
}

/* ── Names and versions ────────────────────────────────────── */

bool plugin_name_valid(const char *s) {
    if (!s || !*s || strlen(s) > 48) return false;
    if (!(islower((unsigned char)s[0]) || isdigit((unsigned char)s[0]))) return false;
    for (const char *p = s; *p; p++)
        if (!(islower((unsigned char)*p) || isdigit((unsigned char)*p) || *p == '-' || *p == '_'))
            return false;
    return true;
}

bool plugin_version_at_least(const char *have, const char *need) {
    while (*need) {
        long h = strtol(have, (char **)&have, 10), n = strtol(need, (char **)&need, 10);
        if (h != n) return h > n;
        if (*have == '.') have++;
        if (*need == '.') need++;
        if (!*need) break;
        if (!*have) return false;
    }
    return true;
}

static bool simple_token(const char *s, size_t max, bool allow_dot_start) {
    size_t n = strlen(s);
    if (n == 0 || n > max) return false;
    if (!allow_dot_start && s[0] == '.') return false;
    if (strstr(s, "..")) return false;
    for (const char *p = s; *p; p++)
        if (!(isalnum((unsigned char)*p) || *p == '.' || *p == '-' || *p == '_' || *p == '+'))
            return false;
    return true;
}

/* ── Manifest ──────────────────────────────────────────────── */

static char *trim(char *s) {
    while (*s == ' ' || *s == '\t') s++;
    size_t n = strlen(s);
    while (n && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\r')) s[--n] = '\0';
    return s;
}

/* "text" with no escapes; returns the end or NULL. */
static const char *quoted(const char *p, char *out, size_t cap) {
    if (*p != '"') return NULL;
    p++;
    size_t n = 0;
    while (*p && *p != '"') {
        if (*p == '\\' || (unsigned char)*p < 0x20) return NULL;
        if (n + 1 >= cap) return NULL;
        out[n++] = *p++;
    }
    if (*p != '"') return NULL;
    out[n] = '\0';
    return p + 1;
}

bool plugin_manifest_parse(const char *text, PluginInfo *out, char *err, size_t cap) {
    memset(out, 0, sizeof(*out));
    bool have_perms = false;
    char *copy = strdup(text ? text : "");
    if (!copy) { snprintf(err, cap, "out of memory"); return false; }
    int lineno = 0;
    bool ok = true;
    for (char *line = strtok(copy, "\n"); line && ok; line = strtok(NULL, "\n")) {
        lineno++;
        char *l = trim(line);
        if (!*l || *l == '#') continue;
        char *eq = strchr(l, '=');
        if (!eq) { snprintf(err, cap, "line %d: expected key = value", lineno); ok = false; break; }
        *eq = '\0';
        char *key = trim(l), *val = trim(eq + 1);
        char tmp[512];
        if (!strcmp(key, "permissions")) {
            have_perms = true;
            out->perms = 0;
            const char *p = val;
            if (*p++ != '[') { snprintf(err, cap, "line %d: permissions must be a list", lineno); ok = false; break; }
            for (;;) {
                while (*p == ' ' || *p == ',') p++;
                if (*p == ']') break;
                const char *next = quoted(p, tmp, sizeof(tmp));
                if (!next) { snprintf(err, cap, "line %d: bad permissions list", lineno); ok = false; break; }
                unsigned bit = perm_from_name(tmp);
                if (!bit) {
                    snprintf(err, cap, "line %d: unknown permission \"%s\" (edit, read, open, status, panel)",
                             lineno, tmp);
                    ok = false;
                    break;
                }
                out->perms |= bit;
                p = next;
            }
            continue;
        }
        const char *end = quoted(val, tmp, sizeof(tmp));
        if (!end || *trim((char *)end)) {
            snprintf(err, cap, "line %d: %s must be a quoted string", lineno, key);
            ok = false;
            break;
        }
        char *dst = NULL;
        size_t dcap = 0;
        if (!strcmp(key, "name")) { dst = out->name; dcap = sizeof(out->name); }
        else if (!strcmp(key, "version")) { dst = out->version; dcap = sizeof(out->version); }
        else if (!strcmp(key, "description")) { dst = out->description; dcap = sizeof(out->description); }
        else if (!strcmp(key, "kind")) { dst = out->kind; dcap = sizeof(out->kind); }
        else if (!strcmp(key, "entry")) { dst = out->entry; dcap = sizeof(out->entry); }
        else if (!strcmp(key, "min_forge")) { dst = out->min_forge; dcap = sizeof(out->min_forge); }
        else { snprintf(err, cap, "line %d: unknown key \"%s\"", lineno, key); ok = false; break; }
        if (strlen(tmp) >= dcap) {
            snprintf(err, cap, "line %d: %s is too long (at most %zu characters)", lineno, key, dcap - 1);
            ok = false;
            break;
        }
        memcpy(dst, tmp, strlen(tmp) + 1);
    }
    free(copy);
    if (!ok) return false;
    if (!plugin_name_valid(out->name)) {
        snprintf(err, cap, "name must be 1-48 characters: lowercase letters, digits, - and _");
        return false;
    }
    if (!out->version[0] || !simple_token(out->version, 31, false)) {
        snprintf(err, cap, "version is missing or has odd characters");
        return false;
    }
    if (strcmp(out->kind, "worker") != 0) {
        snprintf(err, cap, "kind must be \"worker\". Managed plugins are sandboxed workers; "
                           "ForgeScript files go in scripts/ and native .so plugins need "
                           "[plugins] allow_legacy_native");
        return false;
    }
    if (!simple_token(out->entry, 127, false) || strchr(out->entry, '/')) {
        snprintf(err, cap, "entry must be a plain file name inside the plugin folder");
        return false;
    }
    if (!have_perms) {
        snprintf(err, cap, "permissions is missing (use permissions = [] for none)");
        return false;
    }
    if (out->min_forge[0] && !simple_token(out->min_forge, 15, false)) {
        snprintf(err, cap, "min_forge must look like 0.2 or 1.0.1");
        return false;
    }
    out->managed = true;
    return true;
}

/* ── Files and state ───────────────────────────────────────── */

static char *read_small(const char *path, size_t max) {
    FILE *f = fopen(path, "r");
    if (!f) return NULL;
    char *buf = malloc(max + 1);
    if (!buf) { fclose(f); return NULL; }
    size_t n = fread(buf, 1, max, f);
    bool too_big = n == max && fgetc(f) != EOF;
    fclose(f);
    if (too_big) { free(buf); return NULL; }
    buf[n] = '\0';
    return buf;
}

static void state_path(const char *plugins_dir, char *out, size_t cap) {
    snprintf(out, cap, "%s", plugins_dir);
    char *slash = strrchr(out, '/');
    if (slash) snprintf(slash, cap - (size_t)(slash - out), "/plugins.toml");
    else snprintf(out, cap, "plugins.toml");
}

#define STATE_MAX 64
typedef struct { char name[STATE_MAX][64]; int count; } EnabledSet;

static void state_load(const char *plugins_dir, EnabledSet *set) {
    memset(set, 0, sizeof(*set));
    char path[700];
    state_path(plugins_dir, path, sizeof(path));
    char *text = read_small(path, 16384);
    if (!text) return;
    char *p = strstr(text, "enabled");
    if (p && (p = strchr(p, '['))) {
        p++;
        char tmp[128];
        for (;;) {
            while (*p == ' ' || *p == ',' || *p == '\n') p++;
            if (*p == ']' || !*p) break;
            const char *next = quoted(p, tmp, sizeof(tmp));
            if (!next) break;
            if (plugin_name_valid(tmp) && set->count < STATE_MAX)
                { memcpy(set->name[set->count], tmp, strlen(tmp) + 1); set->count++; }
            p = (char *)next;
        }
    }
    free(text);
}

static bool set_has(const EnabledSet *s, const char *name) {
    for (int i = 0; i < s->count; i++)
        if (!strcmp(s->name[i], name)) return true;
    return false;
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
    return (mkdir(tmp, 0700) == 0 || errno == EEXIST);
}

static bool state_save(const char *plugins_dir, const EnabledSet *set) {
    char path[700], tmp[720];
    state_path(plugins_dir, path, sizeof(path));
    snprintf(tmp, sizeof(tmp), "%s.XXXXXX", path);
    int fd = mkstemp(tmp);
    if (fd < 0) return false;
    FILE *f = fdopen(fd, "w");
    if (!f) { close(fd); unlink(tmp); return false; }
    fprintf(f, "# Managed by `forge plugin enable|disable`.\nenabled = [");
    for (int i = 0; i < set->count; i++) fprintf(f, "%s\"%s\"", i ? ", " : "", set->name[i]);
    fprintf(f, "]\n");
    bool ok = fflush(f) == 0 && fsync(fd) == 0;
    ok = fclose(f) == 0 && ok;
    if (!ok || chmod(tmp, 0600) != 0 || rename(tmp, path) != 0) { unlink(tmp); return false; }
    return true;
}

/* ── Scanning ──────────────────────────────────────────────── */

static bool ends_with(const char *s, const char *suffix) {
    size_t a = strlen(s), b = strlen(suffix);
    return a > b && !strcmp(s + a - b, suffix);
}

int pluginmgr_scan(const char *plugins_dir, PluginInfo *out, int max) {
    DIR *d = opendir(plugins_dir);
    if (!d) return 0;
    EnabledSet set;
    state_load(plugins_dir, &set);
    int n = 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL && n < max) {
        if (e->d_name[0] == '.') continue;
        char full[1100];
        if (snprintf(full, sizeof(full), "%s/%s", plugins_dir, e->d_name) >= (int)sizeof(full)) continue;
        struct stat st;
        if (lstat(full, &st) != 0) continue;
        PluginInfo *pi = &out[n];
        memset(pi, 0, sizeof(*pi));
        if (S_ISDIR(st.st_mode)) {
            char mpath[1200];
            snprintf(mpath, sizeof(mpath), "%s/forge-plugin.toml", full);
            char *text = read_small(mpath, 16384);
            if (!text) continue;
            char err[200];
            bool ok = plugin_manifest_parse(text, pi, err, sizeof(err)) && !strcmp(pi->name, e->d_name);
            free(text);
            if (!ok) {
                memset(pi, 0, sizeof(*pi));
                snprintf(pi->name, sizeof(pi->name), "%s", e->d_name);
                snprintf(pi->description, sizeof(pi->description), "broken manifest");
                snprintf(pi->kind, sizeof(pi->kind), "broken");
                snprintf(pi->dir, sizeof(pi->dir), "%s", full);
                n++;
                continue;
            }
            snprintf(pi->dir, sizeof(pi->dir), "%s", full);
            snprintf(pi->entry_path, sizeof(pi->entry_path), "%s/%s", full, pi->entry);
            pi->enabled = set_has(&set, pi->name);
            n++;
        } else if (S_ISREG(st.st_mode) && ends_with(e->d_name, ".forge-plugin")) {
            snprintf(pi->name, sizeof(pi->name), "%.*s", (int)(strlen(e->d_name) - 13), e->d_name);
            snprintf(pi->kind, sizeof(pi->kind), "worker");
            snprintf(pi->legacy_kind, sizeof(pi->legacy_kind), "worker");
            snprintf(pi->dir, sizeof(pi->dir), "%s", plugins_dir);
            snprintf(pi->entry_path, sizeof(pi->entry_path), "%s", full);
            pi->perms = PLUGIN_PERM_ALL;
            pi->enabled = true;
            n++;
        } else if (S_ISREG(st.st_mode) && ends_with(e->d_name, ".so")) {
            snprintf(pi->name, sizeof(pi->name), "%.*s", (int)(strlen(e->d_name) - 3), e->d_name);
            snprintf(pi->kind, sizeof(pi->kind), "native");
            snprintf(pi->legacy_kind, sizeof(pi->legacy_kind), "native");
            snprintf(pi->entry_path, sizeof(pi->entry_path), "%s", full);
            pi->perms = PLUGIN_PERM_ALL;
            n++;
        }
    }
    closedir(d);
    /* stable order for listings and tests */
    for (int i = 1; i < n; i++)
        for (int j = i; j > 0 && strcmp(out[j - 1].name, out[j].name) > 0; j--) {
            PluginInfo t = out[j]; out[j] = out[j - 1]; out[j - 1] = t;
        }
    return n;
}

int pluginmgr_enabled_workers(const char *plugins_dir, PluginInfo *out, int max) {
    PluginInfo all[64];
    int total = pluginmgr_scan(plugins_dir, all, 64), n = 0;
    for (int i = 0; i < total && n < max; i++)
        if (all[i].managed && all[i].enabled && !strcmp(all[i].kind, "worker")) out[n++] = all[i];
    return n;
}

/* ── Install / remove / enable ─────────────────────────────── */

static bool copy_file(const char *from, const char *to, mode_t mode, size_t max) {
    int in = open(from, O_RDONLY | O_NOFOLLOW);
    if (in < 0) return false;
    int out = open(to, O_WRONLY | O_CREAT | O_EXCL, mode);
    if (out < 0) { close(in); return false; }
    char buf[8192];
    size_t total = 0;
    ssize_t r;
    bool ok = true;
    while ((r = read(in, buf, sizeof(buf))) > 0) {
        total += (size_t)r;
        if (total > max || write(out, buf, (size_t)r) != r) { ok = false; break; }
    }
    if (r < 0) ok = false;
    close(in);
    ok = close(out) == 0 && ok;
    if (!ok) unlink(to);
    return ok;
}

bool pluginmgr_install(const char *plugins_dir, const char *src_dir, char *msg, size_t cap) {
    char mpath[1100];
    snprintf(mpath, sizeof(mpath), "%s/forge-plugin.toml", src_dir);
    char *text = read_small(mpath, 16384);
    if (!text) { snprintf(msg, cap, "%s: no readable forge-plugin.toml", src_dir); return false; }
    PluginInfo pi;
    char err[240];
    if (!plugin_manifest_parse(text, &pi, err, sizeof(err))) {
        snprintf(msg, cap, "forge-plugin.toml: %s", err);
        free(text);
        return false;
    }
    char src_entry[1300], target[1100], tmpl[1100];
    snprintf(src_entry, sizeof(src_entry), "%s/%s", src_dir, pi.entry);
    struct stat st;
    if (lstat(src_entry, &st) != 0 || !S_ISREG(st.st_mode)) {
        snprintf(msg, cap, "entry \"%s\" is missing or not a regular file", pi.entry);
        free(text);
        return false;
    }
    snprintf(target, sizeof(target), "%s/%s", plugins_dir, pi.name);
    if (lstat(target, &st) == 0) {
        snprintf(msg, cap, "%s is already installed (run: forge plugin remove %s)", pi.name, pi.name);
        free(text);
        return false;
    }
    if (!mkdir_p(plugins_dir)) { snprintf(msg, cap, "cannot create %s", plugins_dir); free(text); return false; }
    snprintf(tmpl, sizeof(tmpl), "%s/.install-XXXXXX", plugins_dir);
    if (!mkdtemp(tmpl)) { snprintf(msg, cap, "cannot create a temporary folder: %s", strerror(errno)); free(text); return false; }
    char dst_manifest[1200], dst_entry[1300];
    snprintf(dst_manifest, sizeof(dst_manifest), "%s/forge-plugin.toml", tmpl);
    snprintf(dst_entry, sizeof(dst_entry), "%s/%s", tmpl, pi.entry);
    bool ok = copy_file(mpath, dst_manifest, 0644, 16384) &&
              copy_file(src_entry, dst_entry, 0755, 64u * 1024 * 1024) &&
              rename(tmpl, target) == 0;
    free(text);
    if (!ok) {
        unlink(dst_manifest);
        unlink(dst_entry);
        rmdir(tmpl);
        snprintf(msg, cap, "copy failed: %s", strerror(errno));
        return false;
    }
    snprintf(msg, cap, "installed %s %s (disabled). Next: forge plugin enable %s", pi.name, pi.version, pi.name);
    return true;
}

static bool find_managed(const char *plugins_dir, const char *name, PluginInfo *out) {
    if (!plugin_name_valid(name)) return false;
    PluginInfo all[64];
    int n = pluginmgr_scan(plugins_dir, all, 64);
    for (int i = 0; i < n; i++)
        if (all[i].managed && !strcmp(all[i].name, name)) { *out = all[i]; return true; }
    return false;
}

bool pluginmgr_set_enabled(const char *plugins_dir, const char *name, bool on, char *msg, size_t cap) {
    PluginInfo pi;
    if (!find_managed(plugins_dir, name, &pi)) {
        snprintf(msg, cap, "no managed plugin named \"%s\" (see: forge plugin list)", name);
        return false;
    }
    EnabledSet set;
    state_load(plugins_dir, &set);
    bool has = set_has(&set, name);
    if (on && !has) {
        if (set.count >= STATE_MAX) { snprintf(msg, cap, "too many enabled plugins"); return false; }
        snprintf(set.name[set.count++], 64, "%s", name);
    } else if (!on && has) {
        for (int i = 0; i < set.count; i++)
            if (!strcmp(set.name[i], name)) { memmove(&set.name[i], &set.name[i + 1], (size_t)(set.count - i - 1) * 64); set.count--; break; }
    }
    if (!mkdir_p(plugins_dir) || !state_save(plugins_dir, &set)) {
        snprintf(msg, cap, "cannot write plugins.toml: %s", strerror(errno));
        return false;
    }
    snprintf(msg, cap, "%s %s", name, on ? "enabled (a running Forge picks it up within a second)" : "disabled (a running Forge stops it within a second)");
    return true;
}

bool pluginmgr_remove(const char *plugins_dir, const char *name, char *msg, size_t cap) {
    PluginInfo pi;
    if (!find_managed(plugins_dir, name, &pi)) {
        snprintf(msg, cap, "no managed plugin named \"%s\" (loose files in the plugins folder are removed by hand)", name);
        return false;
    }
    DIR *d = opendir(pi.dir);
    if (!d) { snprintf(msg, cap, "cannot open %s", pi.dir); return false; }
    struct dirent *e;
    bool ok = true;
    while ((e = readdir(d)) != NULL) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        char f[1300];
        snprintf(f, sizeof(f), "%s/%s", pi.dir, e->d_name);
        struct stat st;
        if (lstat(f, &st) != 0 || S_ISDIR(st.st_mode) || unlink(f) != 0) ok = false;
    }
    closedir(d);
    if (!ok || rmdir(pi.dir) != 0) { snprintf(msg, cap, "could not remove %s completely", pi.dir); return false; }
    char ignore[64];
    pluginmgr_set_enabled(plugins_dir, name, false, ignore, sizeof(ignore));   /* fails now: just drop the state */
    EnabledSet set;
    state_load(plugins_dir, &set);
    for (int i = 0; i < set.count; i++)
        if (!strcmp(set.name[i], name)) { memmove(&set.name[i], &set.name[i + 1], (size_t)(set.count - i - 1) * 64); set.count--; state_save(plugins_dir, &set); break; }
    snprintf(msg, cap, "removed %s", name);
    return true;
}

/* ── Command line ──────────────────────────────────────────── */

static bool default_dir(char *out, size_t cap) {
    const char *xdg = getenv("XDG_CONFIG_HOME");
    int n;
    if (xdg && forge_path_is_abs(xdg)) n = snprintf(out, cap, "%s/forge/plugins", xdg);
    else {
        const char *home = getenv("HOME");
        if (!home || !*home) return false;
        n = snprintf(out, cap, "%s/.config/forge/plugins", home);
    }
    return n > 0 && (size_t)n < cap;
}

static void print_usage(void) {
    fprintf(stderr,
        "Usage: forge plugin build <worker.c> [output]\n"
        "       forge plugin list\n"
        "       forge plugin info <name>\n"
        "       forge plugin install <folder>      (folder holds forge-plugin.toml and the worker)\n"
        "       forge plugin enable <name> [--yes]\n"
        "       forge plugin disable <name>\n"
        "       forge plugin remove <name>\n"
        "       forge plugin search <term> [--offline]   (the curated list, then GitHub)\n");
}

static void show_wants(const PluginInfo *pi, FILE *f) {
    fprintf(f, "%s %s (%s)%s%s\n", pi->name, pi->version, pi->kind,
            pi->description[0] ? " - " : "", pi->description);
    fprintf(f, "wants:\n");
    bool any = false;
    unsigned missing = 0;
    for (int i = 0; i < NPERMS; i++) {
        if (pi->perms & g_perms[i].bit) { fprintf(f, "  %-7s %s\n", g_perms[i].name, g_perms[i].what); any = true; }
        else missing |= g_perms[i].bit;
    }
    if (!any) fprintf(f, "  nothing: it can only receive events\n");
    char names[128];
    plugin_perm_names(missing, names, sizeof(names));
    fprintf(f, "not requested: %s, network, your files\n", missing ? names : "(none)");
    fprintf(f, "runs in: Bubblewrap sandbox - no network, no access to your home or project, only a private empty /tmp\n");
    fprintf(f, "needs: [plugins] allow_workers = true in config.toml%s\n",
            (pi->perms & PLUGIN_PERM_READ) ? "; read also needs allow_read = true" : "");
}

int pluginmgr_cli(int argc, char **argv) {
    char dir[512];
    if (argc < 2 || !default_dir(dir, sizeof(dir))) { print_usage(); return 2; }
    const char *cmd = argv[1];
    char msg[400];

    if (!strcmp(cmd, "search")) return registry_search_cli(argc - 2, argv + 2);

    if (!strcmp(cmd, "list") && argc == 2) {
        PluginInfo all[64];
        int n = pluginmgr_scan(dir, all, 64);
        if (n == 0) { printf("No plugins in %s\n", dir); return 0; }
        printf("%-16s %-9s %-8s %-9s %s\n", "NAME", "VERSION", "KIND", "STATE", "PERMISSIONS");
        for (int i = 0; i < n; i++) {
            const PluginInfo *p = &all[i];
            char perms[128];
            const char *state;
            if (!strcmp(p->kind, "broken")) { state = "broken"; snprintf(perms, sizeof(perms), "see: forge plugin info %s", p->name); }
            else if (p->managed) { state = p->enabled ? "enabled" : "disabled"; plugin_perm_names(p->perms, perms, sizeof(perms)); }
            else if (!strcmp(p->legacy_kind, "native")) { state = "manual"; snprintf(perms, sizeof(perms), "FULL ACCESS (not sandboxed; needs allow_legacy_native)"); }
            else { state = "legacy"; snprintf(perms, sizeof(perms), "all (no manifest, no limits)"); }
            printf("%-16s %-9s %-8s %-9s %s\n", p->name, p->version[0] ? p->version : "-",
                   p->managed ? p->kind : (p->legacy_kind[0] ? p->legacy_kind : p->kind), state, perms);
        }
        return 0;
    }
    if (!strcmp(cmd, "info") && argc == 3) {
        PluginInfo pi;
        if (!find_managed(dir, argv[2], &pi)) {
            /* a broken manifest is still worth explaining */
            char mpath[1100];
            snprintf(mpath, sizeof(mpath), "%s/%s/forge-plugin.toml", dir, argv[2]);
            char *text = plugin_name_valid(argv[2]) ? read_small(mpath, 16384) : NULL;
            char err[240];
            if (text && !plugin_manifest_parse(text, &pi, err, sizeof(err))) {
                fprintf(stderr, "forge-plugin.toml: %s\n", err);
                free(text);
                return 1;
            }
            free(text);
            fprintf(stderr, "no managed plugin named \"%s\"\n", argv[2]);
            return 1;
        }
        show_wants(&pi, stdout);
        printf("state: %s\nfolder: %s\n", pi.enabled ? "enabled" : "disabled", pi.dir);
        if (pi.min_forge[0]) printf("min_forge: %s\n", pi.min_forge);
        return 0;
    }
    if (!strcmp(cmd, "install") && argc == 3) {
        bool ok = pluginmgr_install(dir, argv[2], msg, sizeof(msg));
        if (ok) printf("%s\n", msg); else fprintf(stderr, "forge: %s\n", msg);
        return ok ? 0 : 1;
    }
    if (!strcmp(cmd, "enable") && (argc == 3 || (argc == 4 && !strcmp(argv[3], "--yes")))) {
        PluginInfo pi;
        if (!find_managed(dir, argv[2], &pi)) {
            fprintf(stderr, "forge: no managed plugin named \"%s\" (see: forge plugin list)\n", argv[2]);
            return 1;
        }
        if (pi.min_forge[0] && !plugin_version_at_least(g_forge_version, pi.min_forge)) {
            fprintf(stderr, "forge: %s needs Forge %s or newer (this is %s)\n", pi.name, pi.min_forge, g_forge_version);
            return 1;
        }
        struct stat st;
        if (stat(pi.entry_path, &st) != 0 || !S_ISREG(st.st_mode)) {
            fprintf(stderr, "forge: %s: entry \"%s\" is missing\n", pi.name, pi.entry);
            return 1;
        }
        if (access(pi.entry_path, X_OK) != 0)
            fprintf(stderr, "forge: warning: %s is not executable; Forge cannot start it until you chmod +x it\n", pi.entry_path);
        show_wants(&pi, stdout);
        if (argc == 3) {
            if (!isatty(STDIN_FILENO)) {
                fprintf(stderr, "forge: not a terminal, so I cannot ask. Review the permissions above and pass --yes to enable.\n");
                return 1;
            }
            printf("Enable %s? [y/N] ", pi.name);
            fflush(stdout);
            char answer[16] = "";
            if (!fgets(answer, sizeof(answer), stdin) || (answer[0] != 'y' && answer[0] != 'Y')) {
                printf("not enabled\n");
                return 1;
            }
        }
        bool ok = pluginmgr_set_enabled(dir, pi.name, true, msg, sizeof(msg));
        if (ok) printf("%s\n", msg); else fprintf(stderr, "forge: %s\n", msg);
        return ok ? 0 : 1;
    }
    if ((!strcmp(cmd, "disable") || !strcmp(cmd, "remove")) && argc == 3) {
        bool ok = !strcmp(cmd, "disable") ? pluginmgr_set_enabled(dir, argv[2], false, msg, sizeof(msg))
                                          : pluginmgr_remove(dir, argv[2], msg, sizeof(msg));
        if (ok) printf("%s\n", msg); else fprintf(stderr, "forge: %s\n", msg);
        return ok ? 0 : 1;
    }
    print_usage();
    return 2;
}
