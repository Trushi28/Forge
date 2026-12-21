/* forge plugin search: the curated list (plugins/REGISTRY.md in the main
   repository) first, then GitHub repositories tagged `forge-plugin`.

   Searching never installs anything: install stays a local folder with a
   manifest, checked as before. Everything read from the network is cut to
   size and has its control characters removed before it is printed. */
#include "registry.h"
#include "compat.h"
#include "netjson.h"
#ifdef _WIN32
#include "win_proc.h"
#endif
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define REGISTRY_URL "https://raw.githubusercontent.com/Trushi28/Forge/main/plugins/REGISTRY.md"
#define REGISTRY_MAX_BYTES (256 * 1024)
#define GITHUB_MAX_BYTES (1024 * 1024)
#define CACHE_FRESH_SECS (24 * 3600)

static void clean(char *s) {
  for (unsigned char *p = (unsigned char *)s; *p; p++)
    if (*p < 0x20 || *p == 0x7f) *p = ' ';
}

static void trim_copy(char *out, size_t cap, const char *s, size_t n) {
  while (n && isspace((unsigned char)*s)) { s++; n--; }
  while (n && isspace((unsigned char)s[n - 1])) n--;
  if (n >= cap) n = cap - 1;
  memcpy(out, s, n);
  out[n] = '\0';
  clean(out);
}

/* A link cell may be `https://...`, `<https://...>` or `[text](https://...)`. */
static void cell_url(char *out, size_t cap, const char *cell) {
  const char *open = strstr(cell, "](");
  const char *s = open ? open + 2 : cell;
  while (*s == '<' || *s == ' ') s++;
  size_t n = strcspn(s, ")> \t");
  trim_copy(out, cap, s, n);
  if (strncmp(out, "https://", 8) != 0) out[0] = '\0';   /* https links only */
}

int registry_parse(const char *text, RegistryEntry *out, int max) {
  int n = 0;
  const char *line = text;
  while (line && *line && n < max) {
    const char *end = strchr(line, '\n');
    size_t len = end ? (size_t)(end - line) : strlen(line);
    char row[1024];
    trim_copy(row, sizeof(row), line, len);
    line = end ? end + 1 : NULL;
    if (row[0] != '|') continue;
    /* Cells between the pipes: name | repo | description | permissions */
    char *cells[5] = {0};
    int count = 0;
    char *p = row + 1;
    while (count < 5) {
      char *bar = strchr(p, '|');
      if (!bar) break;
      *bar = '\0';
      cells[count++] = p;
      p = bar + 1;
    }
    if (count < 4) continue;
    char name[64];
    trim_copy(name, sizeof(name), cells[0], strlen(cells[0]));
    /* The header row and the |---| separator are not plugins. */
    if (!name[0] || name[0] == '-' || name[0] == ':' || !strcasecmp(name, "name")) continue;
    for (char *c = name; *c; c++) if (*c == '`') *c = ' ';
    RegistryEntry *e = &out[n];
    memset(e, 0, sizeof(*e));
    trim_copy(e->name, sizeof(e->name), name, strlen(name));
    cell_url(e->repo, sizeof(e->repo), cells[1]);
    trim_copy(e->description, sizeof(e->description), cells[2], strlen(cells[2]));
    trim_copy(e->permissions, sizeof(e->permissions), cells[3], strlen(cells[3]));
    e->listed = true;
    if (e->name[0] && e->repo[0]) n++;
  }
  return n;
}

int registry_parse_github(const char *json, RegistryEntry *out, int max) {
  int n = 0;
  const char *p = json_array_start(json, "items");
  const char *obj, *end;
  while (p && n < max && (obj = json_next_object(p, &end))) {
    size_t len = (size_t)(end - obj + 1);
    p = end + 1;
    char *one = malloc(len + 1);
    if (!one) break;
    memcpy(one, obj, len);
    one[len] = '\0';
    char full[200] = "", desc[300] = "", name[100] = "";
    /* full_name and name come before the nested "owner" object, so these
       are the repository's own fields. */
    json_get_string(one, "full_name", full, sizeof(full));
    json_get_string(one, "name", name, sizeof(name));
    json_get_string(one, "description", desc, sizeof(desc));
    free(one);
    bool ok = full[0] && strchr(full, '/');
    for (const char *c = full; ok && *c; c++)
      ok = isalnum((unsigned char)*c) || *c == '-' || *c == '_' || *c == '.' || *c == '/';
    if (!ok) continue;
    RegistryEntry *e = &out[n++];
    memset(e, 0, sizeof(*e));
    snprintf(e->name, sizeof(e->name), "%s", name[0] ? name : full);
    snprintf(e->repo, sizeof(e->repo), "https://github.com/%s", full);
    snprintf(e->description, sizeof(e->description), "%s", desc);
    clean(e->name);
    clean(e->description);
    e->listed = false;
  }
  return n;
}

static bool contains_ci(const char *hay, const char *needle) {
  size_t nl = strlen(needle);
  if (!nl) return true;
  for (; *hay; hay++)
    if (!strncasecmp(hay, needle, nl)) return true;
  return false;
}

bool registry_matches(const RegistryEntry *e, const char *term) {
  return contains_ci(e->name, term) || contains_ci(e->description, term) ||
         contains_ci(e->repo, term);
}

/* ── Fetching ───────────────────────────────────────────────── */

/* Run curl and return what it printed (at most max bytes), or NULL. */
static char *fetch_url(const char *url, size_t max) {
  int fds[2];
  if (pipe(fds) != 0) return NULL;
#ifdef _WIN32
  char maxsize[32];
  snprintf(maxsize, sizeof(maxsize), "%zu", max);
  /* curl.exe ships with Windows 10 and later. */
  const char *argv[] = {"curl", "-fsSL", "--proto", "=https", "--max-time", "15", "--max-filesize",
                        maxsize, "-H", "Accept: application/vnd.github+json", "-A",
                        "forge-plugin-search", "--", url, NULL};
  pid_t pid = win_spawn(argv, NULL, NULL, -1, fds[1], -1, 0);
  close(fds[1]);
  if (pid < 0) {
    close(fds[0]);
    return NULL;
  }
#else
  pid_t pid = fork();
  if (pid < 0) {
    close(fds[0]);
    close(fds[1]);
    return NULL;
  }
  if (pid == 0) {
    dup2(fds[1], STDOUT_FILENO);
    close(fds[0]);
    close(fds[1]);
    int devnull = open("/dev/null", O_WRONLY);
    if (devnull >= 0) dup2(devnull, STDERR_FILENO);
    char maxsize[32];
    snprintf(maxsize, sizeof(maxsize), "%zu", max);
    execlp("curl", "curl", "-fsSL", "--proto", "=https", "--max-time", "15", "--max-filesize",
           maxsize, "-H", "Accept: application/vnd.github+json", "-A", "forge-plugin-search",
           "--", url, (char *)NULL);
    _exit(127);
  }
  close(fds[1]);
#endif
  size_t cap = 65536, len = 0;
  char *buf = malloc(cap + 1);
  bool too_big = false;
  while (buf) {
    if (len == cap) {
      if (cap >= max) { too_big = true; break; }
      cap = cap * 2 > max ? max : cap * 2;
      char *grown = realloc(buf, cap + 1);
      if (!grown) { free(buf); buf = NULL; break; }
      buf = grown;
    }
    ssize_t got = read(fds[0], buf + len, cap - len);
    if (got < 0 && errno == EINTR) continue;
    if (got <= 0) break;
    len += (size_t)got;
  }
  close(fds[0]);
  int status = 0;
  if (too_big) kill(pid, SIGTERM);
  while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
  if (!buf || too_big || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
    free(buf);
    return NULL;
  }
  buf[len] = '\0';
  return buf;
}

static char *read_file(const char *path, size_t max) {
  FILE *f = fopen(path, "rb");
  if (!f) return NULL;
  char *buf = malloc(max + 1);
  size_t n = buf ? fread(buf, 1, max, f) : 0;
  fclose(f);
  if (buf) buf[n] = '\0';
  return buf;
}

static void cache_path(char *out, size_t cap) {
#ifdef _WIN32
  const char *local = getenv("LOCALAPPDATA");
  if (local && local[0]) { snprintf(out, cap, "%s/forge/registry.md", local); return; }
#endif
  const char *xdg = getenv("XDG_CACHE_HOME");
  const char *home = getenv("HOME");
  if (xdg && forge_path_is_abs(xdg)) snprintf(out, cap, "%s/forge/registry.md", xdg);
  else if (home && home[0]) snprintf(out, cap, "%s/.cache/forge/registry.md", home);
  else out[0] = '\0';
}

static void write_cache(const char *path, const char *text) {
  char dir[1024];
  snprintf(dir, sizeof(dir), "%s", path);
  for (char *p = dir + 1; *p; p++) {
    if (*p != '/') continue;
    *p = '\0';
    mkdir(dir, 0700);
    *p = '/';
  }
  char tmp[1100];
  snprintf(tmp, sizeof(tmp), "%s.XXXXXX", path);
  int fd = mkstemp(tmp);
  if (fd < 0) return;
  size_t len = strlen(text);
  bool ok = write(fd, text, len) == (ssize_t)len;
  ok = close(fd) == 0 && ok;
  if (!ok || rename(tmp, path) != 0) unlink(tmp);
}

/* The list: FORGE_REGISTRY_URL (an https URL, or a local file path for
   testing your own list), else the main repository, cached for a day. */
static char *load_registry(bool offline, bool *from_cache) {
  *from_cache = false;
  const char *url = getenv("FORGE_REGISTRY_URL");
  if (url && forge_path_is_abs(url)) return read_file(url, REGISTRY_MAX_BYTES);
  if (!url || !url[0]) url = REGISTRY_URL;
  char cache[1024];
  cache_path(cache, sizeof(cache));
  struct stat st;
  bool fresh = cache[0] && stat(cache, &st) == 0 && time(NULL) - st.st_mtime < CACHE_FRESH_SECS;
  if (cache[0] && (offline || fresh)) {
    char *t = read_file(cache, REGISTRY_MAX_BYTES);
    if (t) { *from_cache = true; return t; }
    if (offline) return NULL;
  }
  if (offline) return NULL;
  char *text = fetch_url(url, REGISTRY_MAX_BYTES);
  if (text && cache[0]) write_cache(cache, text);
  if (!text && cache[0]) {               /* offline right now: an old list beats none */
    text = read_file(cache, REGISTRY_MAX_BYTES);
    if (text) *from_cache = true;
  }
  return text;
}

static void url_encode(const char *s, char *out, size_t cap) {
  static const char hex[] = "0123456789ABCDEF";
  size_t n = 0;
  for (const unsigned char *p = (const unsigned char *)s; *p && n + 4 < cap; p++) {
    if (isalnum(*p) || *p == '-' || *p == '_' || *p == '.' || *p == '~') out[n++] = (char)*p;
    else { out[n++] = '%'; out[n++] = hex[*p >> 4]; out[n++] = hex[*p & 15]; }
  }
  out[n] = '\0';
}

static void print_entry(const RegistryEntry *e) {
  printf("  %-8s %s\n", e->listed ? "listed" : "unlisted", e->name);
  if (e->description[0]) printf("           %s\n", e->description);
  printf("           %s\n", e->repo);
  if (e->permissions[0]) printf("           permissions: %s\n", e->permissions);
}

int registry_search_cli(int argc, char **argv) {
  const char *term = NULL;
  bool offline = false, extra = false;
  for (int i = 0; i < argc; i++) {
    if (!strcmp(argv[i], "--offline")) offline = true;
    else if (!term) term = argv[i];
    else extra = true;
  }
  if (extra || !term || !term[0] || strlen(term) > 100) {
    fprintf(stderr, "usage: forge plugin search <term> [--offline]\n");
    return 2;
  }

  static RegistryEntry listed[256], found[256];
  int nl = 0, nf = 0;
  bool from_cache = false;
  char *text = load_registry(offline, &from_cache);
  bool have_list = text != NULL;
  if (text) {
    RegistryEntry all[256];
    int n = registry_parse(text, all, 256);
    for (int i = 0; i < n; i++)
      if (registry_matches(&all[i], term)) listed[nl++] = all[i];
    free(text);
    text = NULL;
  } else {
    fprintf(stderr, "forge: could not read the plugin list%s\n",
            offline ? " (no cached copy yet; run once without --offline)" : "");
  }

  if (!offline) {
    char q[400], url[600];
    url_encode(term, q, sizeof(q));
    snprintf(url, sizeof(url),
             "https://api.github.com/search/repositories?q=%s+topic:forge-plugin&per_page=30", q);
    char *json = fetch_url(url, GITHUB_MAX_BYTES);
    if (json) {
      RegistryEntry gh[64];
      int n = registry_parse_github(json, gh, 64);
      for (int i = 0; i < n && nf < 256; i++) {
        bool dup = false;
        for (int k = 0; k < nl && !dup; k++) dup = !strcasecmp(listed[k].repo, gh[i].repo);
        if (!dup) found[nf++] = gh[i];
      }
      free(json);
    } else {
      fprintf(stderr, "forge: GitHub search failed (offline, rate-limited, or curl missing)\n");
    }
  }

  if (nl + nf == 0) {
    printf("No plugins match \"%s\".\n", term);
    return have_list || !offline ? 0 : 1;
  }
  if (from_cache) printf("(plugin list from the local cache)\n");
  for (int i = 0; i < nl; i++) print_entry(&listed[i]);
  for (int i = 0; i < nf; i++) print_entry(&found[i]);
  printf("\n\"listed\" plugins are in Forge's curated list; \"unlisted\" ones were only found on\n"
         "GitHub and nobody has looked at them for you. Either way nothing is installed: clone\n"
         "the repository, read it, then run `forge plugin install <folder>`, which shows the\n"
         "permissions it asks for before you enable it.\n");
  return 0;
}
