/* forge --setup: ask for the Guild profile (handle, guild, colour, port),
   write profile.toml, start forge-net and list who is on the LAN.

   The checks and the file writer are separate from the prompts so the tests
   can call them without a terminal. */
#include "setup.h"
#include "compat.h"
#include "ipc.h"
#include "netjson.h"
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static const char *const COLOR_NAMES[] = {
  "cyan", "magenta", "pink", "green", "yellow", "orange",
  "red", "blue", "purple", "teal", "white",
};

bool setup_valid_handle(const char *s) {
  size_t n = strlen(s);
  if (n == 0 || n > 32) return false;
  for (size_t i = 0; i < n; i++) {
    unsigned char c = (unsigned char)s[i];
    if (!isalnum(c) && c != '_' && c != '-' && c != '.') return false;
  }
  return true;
}

bool setup_valid_guild(const char *s) {
  size_t n = strlen(s);
  if (n == 0 || n > 64) return false;
  for (size_t i = 0; i < n; i++) {
    unsigned char c = (unsigned char)s[i];
    /* No control characters, and nothing that would end a TOML string. */
    if (c < 0x20 || c == 0x7f || c == '"' || c == '\\') return false;
  }
  return true;
}

bool setup_valid_color(const char *s) {
  for (size_t i = 0; i < sizeof(COLOR_NAMES) / sizeof(COLOR_NAMES[0]); i++)
    if (!strcasecmp(s, COLOR_NAMES[i])) return true;
  if (strlen(s) != 7 || s[0] != '#') return false;
  for (int i = 1; i < 7; i++)
    if (!isxdigit((unsigned char)s[i])) return false;
  return true;
}

int setup_parse_port(const char *s) {
  if (!*s) return 0;
  char *end;
  errno = 0;
  long v = strtol(s, &end, 10);
  if (errno || *end || v < 1024 || v > 65535) return 0;
  return (int)v;
}

void setup_profile_path(char *out, size_t cap) {
  const char *xdg = getenv("XDG_CONFIG_HOME");
  const char *home = getenv("HOME");
  if (xdg && forge_path_is_abs(xdg)) snprintf(out, cap, "%s/forge/profile.toml", xdg);
  else if (home && home[0]) snprintf(out, cap, "%s/.config/forge/profile.toml", home);
  else snprintf(out, cap, "profile.toml");
}

/* Read the values of an existing profile as defaults. */
void setup_read_profile(const char *path, SetupProfile *p) {
  FILE *f = fopen(path, "r");
  if (!f) return;
  char line[512];
  size_t kept = 0;
  p->keep[0] = '\0';
  while (fgets(line, sizeof(line), f)) {
    char *eq = strchr(line, '=');
    if (!eq || line[0] == '#' || line[0] == '[') continue;
    char original[512];
    snprintf(original, sizeof(original), "%s", line);
    original[strcspn(original, "\r\n")] = '\0';
    *eq = '\0';
    char *key = line, *val = eq + 1;
    while (*key == ' ' || *key == '\t') key++;
    char *ke = key + strlen(key);
    while (ke > key && (ke[-1] == ' ' || ke[-1] == '\t')) *--ke = '\0';
    while (*val == ' ' || *val == '\t') val++;
    if (*val == '"') {
      val++;
      char *q = strchr(val, '"');
      if (q) *q = '\0';
    } else {
      char *c = strstr(val, " #");
      if (c) *c = '\0';
    }
    val[strcspn(val, "\r\n")] = '\0';
    char *ve = val + strlen(val);
    while (ve > val && (ve[-1] == ' ' || ve[-1] == '\t')) *--ve = '\0';
    if (!strcmp(key, "handle") && setup_valid_handle(val))
      snprintf(p->handle, sizeof(p->handle), "%s", val);
    else if ((!strcmp(key, "guild") || !strcmp(key, "name")) && setup_valid_guild(val))
      snprintf(p->guild, sizeof(p->guild), "%s", val);
    else if (!strcmp(key, "color") && setup_valid_color(val))
      snprintf(p->color, sizeof(p->color), "%s", val);
    else if (!strcmp(key, "port") && setup_parse_port(val))
      p->port = setup_parse_port(val);
    else if (strcmp(key, "handle") && strcmp(key, "guild") && strcmp(key, "name") &&
             strcmp(key, "color") && strcmp(key, "port")) {
      /* Not ours to change: keep it (if it fits and is plain text). */
      bool plain = true;
      for (const unsigned char *c = (const unsigned char *)original; *c; c++)
        if (*c < 0x20 && *c != '\t') plain = false;
      size_t len = strlen(original);
      if (plain && kept + len + 2 <= sizeof(p->keep)) {
        memcpy(p->keep + kept, original, len);
        kept += len;
        p->keep[kept++] = '\n';
        p->keep[kept] = '\0';
      }
    }
  }
  fclose(f);
}

static int mkdir_parents(const char *file_path) {
  char dir[1024];
  snprintf(dir, sizeof(dir), "%s", file_path);
  char *slash = strrchr(dir, '/');
  if (!slash) return 0;
  *slash = '\0';
  for (char *p = dir + 1; *p; p++) {
    if (*p != '/') continue;
    *p = '\0';
    if (mkdir(dir, 0700) != 0 && errno != EEXIST) return -1;
    *p = '/';
  }
  if (mkdir(dir, 0700) != 0 && errno != EEXIST) return -1;
  return 0;
}

/* Write the profile next to its final name and rename it into place, so a
   crash never leaves half a file. Values were checked, so no escaping. */
int setup_write_profile(const char *path, const SetupProfile *p) {
  if (!setup_valid_handle(p->handle) || !setup_valid_guild(p->guild) ||
      !setup_valid_color(p->color) || p->port < 1024 || p->port > 65535)
    return -1;
  if (mkdir_parents(path) != 0) return -1;
  char tmp[1100];
  snprintf(tmp, sizeof(tmp), "%s.XXXXXX", path);
  int fd = mkstemp(tmp);
  if (fd < 0) return -1;
  FILE *f = fdopen(fd, "w");
  if (!f) {
    close(fd);
    unlink(tmp);
    return -1;
  }
  fprintf(f,
          "# Guild profile, written by forge --setup\n"
          "handle = \"%s\"\n"
          "guild  = \"%s\"\n"
          "color  = \"%s\"   # your cursor colour in other people's editors\n"
          "port   = %d\n",
          p->handle, p->guild, p->color, p->port);
  if (p->keep[0]) fputs(p->keep, f);
  bool ok = fflush(f) == 0 && fsync(fileno(f)) == 0;
  ok = fclose(f) == 0 && ok;
  if (ok) (void)chmod(tmp, 0644);
  if (!ok || rename(tmp, path) != 0) {
    unlink(tmp);
    return -1;
  }
  return 0;
}

/* ── The interactive part ───────────────────────────────────── */

/* Ask until the answer passes `valid` (an empty answer keeps `value`).
   Returns false at end of input. */
static bool ask(const char *question, const char *hint, char *value, size_t cap,
                bool (*valid)(const char *)) {
  for (;;) {
    printf("  %-8s [%s] > ", question, value);
    fflush(stdout);
    char line[256];
    if (!fgets(line, sizeof(line), stdin)) return false;
    line[strcspn(line, "\r\n")] = '\0';
    char *s = line;
    while (*s == ' ' || *s == '\t') s++;
    char *e = s + strlen(s);
    while (e > s && (e[-1] == ' ' || e[-1] == '\t')) *--e = '\0';
    if (!*s) {
      if (valid(value)) return true;
    } else if (valid(s)) {
      snprintf(value, cap, "%s", s);
      return true;
    }
    printf("    %s\n", hint);
  }
}

static bool valid_port_text(const char *s) { return setup_parse_port(s) != 0; }

static void sleep_ms(int ms) {
  struct timespec ts = {ms / 1000, (long)(ms % 1000) * 1000000L};
  nanosleep(&ts, NULL);
}

/* Start (or find) forge-net, wait for discovery, and print who it sees. */
static void list_guildmates(const SetupProfile *p) {
  IPCBridge ipc;
  ipc_init(&ipc);
  bool already = ipc_connect(&ipc);
  if (already) {
    printf("\n  forge-net is already running. It read your profile when it started,\n"
           "  so stop it (or quit the editor that started it) to use the new one.\n");
  } else {
    fflush(stdout);   /* or the forked child writes our buffered output again */
    if (!ipc_spawn_net(&ipc)) {
      printf("\n  Could not start forge-net (build it with `make net`). Guild stays off.\n");
      ipc_free(&ipc);
      return;
    }
    for (int i = 0; i < 30 && !ipc_connect(&ipc); i++) sleep_ms(100);
    if (!ipc.connected) {
      printf("\n  forge-net did not answer; see ~/.config/forge/forge-net.log\n");
      ipc_free(&ipc);
      return;
    }
  }
  printf("\n  Scanning LAN...\n");
  fflush(stdout);
  sleep_ms(3000);

  const char *req = "{\"type\":\"GUILD_STATUS\"}";
  char *resp = NULL;
  if (ipc_send(&ipc, req, (int)strlen(req))) {
    for (int i = 0; i < 30 && !resp; i++) {
      if (ipc_poll(&ipc) > 0) {
        char *m;
        while (!resp && (m = ipc_read_message(&ipc))) {
          char type[64] = "";
          if (json_get_string(m, "type", type, sizeof(type)) && !strcmp(type, "GUILD_STATUS_RESP"))
            resp = m;
          else
            free(m);
        }
      }
      if (!resp) sleep_ms(100);
    }
  }
  if (!resp) {
    printf("  No answer from forge-net.\n");
  } else {
    int found = 0, here = 0;
    const char *it = json_array_start(resp, "peers");
    const char *obj, *end;
    while (it && (obj = json_next_object(it, &end))) {
      char one[1024], handle[64] = "", file[128] = "";
      size_t n = (size_t)(end - obj + 1);
      it = end + 1;
      if (n >= sizeof(one)) continue;
      memcpy(one, obj, n);
      one[n] = '\0';
      bool online = false, away = false;
      json_get_string(one, "handle", handle, sizeof(handle));
      json_get_string(one, "current_file", file, sizeof(file));
      json_get_bool(one, "online", &online);
      json_get_bool(one, "away", &away);
      for (char *c = handle; *c; c++) if ((unsigned char)*c < 0x20 || *c == 0x7f) *c = ' ';
      if (!handle[0]) continue;
      if (found == 0) printf("  Found:");
      printf("%s %s%s", found ? "," : "", handle,
             away ? " (away)" : online ? "" : " (not heard from yet)");
      found++;
      if (online) here++;
    }
    if (found) printf("\n");
    printf("\n  \xe2\x9c\x93 You're in guild '%s' as %s. %d guildmate%s online.\n", p->guild,
           p->handle, here, here == 1 ? "" : "s");
    if (!found)
      printf("  Nobody else yet: they appear when they start Forge on this network,\n"
             "  or use :invite for someone on another network.\n");
    free(resp);
  }
  /* A forge-net we started for this is stopped again; the editor starts its own. */
  if (already) ipc_disconnect(&ipc);
  ipc_free(&ipc);
}

int forge_setup(void) {
  char path[1024];
  setup_profile_path(path, sizeof(path));

  SetupProfile p = {.port = 9876};
  const char *user = getenv("USER");
  snprintf(p.handle, sizeof(p.handle), "%s", user && setup_valid_handle(user) ? user : "anon");
  snprintf(p.guild, sizeof(p.guild), "local");
  snprintf(p.color, sizeof(p.color), "cyan");
  setup_read_profile(path, &p);

  char port[16];
  snprintf(port, sizeof(port), "%d", p.port);
  printf("\n  Forge Guild setup (Enter keeps the value in brackets)\n\n");
  if (!ask("Handle", "1-32 letters, digits, '_', '-' or '.'", p.handle, sizeof(p.handle),
           setup_valid_handle) ||
      !ask("Guild", "1-64 characters, no quotes or backslashes", p.guild, sizeof(p.guild),
           setup_valid_guild) ||
      !ask("Color",
           "a name (cyan magenta pink green yellow orange red blue purple teal white) or #rrggbb",
           p.color, sizeof(p.color), setup_valid_color) ||
      !ask("Port", "a TCP port from 1024 to 65535", port, sizeof(port), valid_port_text)) {
    printf("\n  Setup cancelled; nothing was written.\n");
    return 1;
  }
  p.port = setup_parse_port(port);

  if (setup_write_profile(path, &p) != 0) {
    fprintf(stderr, "\n  Could not write %s: %s\n", path, strerror(errno));
    return 1;
  }
  printf("\n  Saved %s\n", path);
  list_guildmates(&p);
  return 0;
}
