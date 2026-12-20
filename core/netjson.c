/* The small JSON helpers for forge-net's IPC messages. The messages are flat
   and written by our own daemon, so lookups are by key and not a full parser. */
#include "netjson.h"
#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ── Small JSON helpers for forge-net IPC messages ─────────── */

static int hex4(const char *s) {
  int v = 0;
  for (int k = 0; k < 4; k++) {
    char c = s[k];
    v <<= 4;
    if (c >= '0' && c <= '9') v |= c - '0';
    else if (c >= 'a' && c <= 'f') v |= c - 'a' + 10;
    else if (c >= 'A' && c <= 'F') v |= c - 'A' + 10;
    else return -1;
  }
  return v;
}

bool json_get_string(const char *json, const char *key, char *out,
                            size_t out_sz) {
  if (!json || !key || !out || out_sz == 0)
    return false;

  char pattern[96];
  snprintf(pattern, sizeof(pattern), "\"%s\"", key);
  const char *p = strstr(json, pattern);
  if (!p)
    return false;
  p = strchr(p + strlen(pattern), ':');
  if (!p)
    return false;
  p++;
  while (*p == ' ' || *p == '\t')
    p++;
  if (*p != '"')
    return false;
  p++;

  size_t n = 0;
  while (*p && *p != '"' && n + 4 < out_sz) {
    if (*p == '\\' && p[1]) {
      p++;
      switch (*p) {
      case 'n': out[n++] = '\n'; p++; break;
      case 't': out[n++] = '\t'; p++; break;
      case 'r': out[n++] = '\r'; p++; break;
      case 'b': out[n++] = '\b'; p++; break;
      case 'f': out[n++] = '\f'; p++; break;
      case 'u': {
        int cp = hex4(p + 1);
        if (cp < 0) { out[n++] = 'u'; p++; break; }
        p += 5;
        if (cp < 0x80) out[n++] = (char)cp;
        else if (cp < 0x800) {
          out[n++] = (char)(0xC0 | (cp >> 6));
          out[n++] = (char)(0x80 | (cp & 0x3F));
        } else if (cp >= 0xD800 && cp < 0xE000) {
          out[n++] = '?'; /* lone surrogate */
        } else {
          out[n++] = (char)(0xE0 | (cp >> 12));
          out[n++] = (char)(0x80 | ((cp >> 6) & 0x3F));
          out[n++] = (char)(0x80 | (cp & 0x3F));
        }
        break;
      }
      default: out[n++] = *p++; break;
      }
    } else {
      out[n++] = *p++;
    }
  }
  out[n] = '\0';
  return true;
}

bool json_get_bool(const char *json, const char *key, bool *out) {
  char pattern[96];
  snprintf(pattern, sizeof(pattern), "\"%s\"", key);
  const char *p = strstr(json, pattern);
  if (!p || !(p = strchr(p + strlen(pattern), ':')))
    return false;
  p++;
  while (*p == ' ')
    p++;
  if (strncmp(p, "true", 4) == 0) { *out = true; return true; }
  if (strncmp(p, "false", 5) == 0) { *out = false; return true; }
  return false;
}

/* ── Escaped JSON builder for IPC messages ──────────────────────
   ipc_send_kv("CHAT_SEND", "guild", "", "text", s, NULL)          */

bool str_put(Str *s, const char *d, size_t n) {
  if (s->len + n + 1 > s->cap) {
    size_t nc = s->cap ? s->cap : 256;
    while (s->len + n + 1 > nc) nc *= 2;
    char *np = realloc(s->p, nc);
    if (!np) return false;
    s->p = np;
    s->cap = nc;
  }
  memcpy(s->p + s->len, d, n);
  s->len += n;
  s->p[s->len] = '\0';
  return true;
}

bool str_put_esc(Str *s, const char *d) {
  for (; *d; d++) {
    unsigned char c = (unsigned char)*d;
    char t[8];
    if (c == '"' || c == '\\') {
      t[0] = '\\'; t[1] = (char)c;
      if (!str_put(s, t, 2)) return false;
    } else if (c == '\n') { if (!str_put(s, "\\n", 2)) return false; }
    else if (c == '\t') { if (!str_put(s, "\\t", 2)) return false; }
    else if (c == '\r') { if (!str_put(s, "\\r", 2)) return false; }
    else if (c < 0x20) {
      int n = snprintf(t, sizeof t, "\\u%04x", c);
      if (!str_put(s, t, (size_t)n)) return false;
    } else if (!str_put(s, d, 1)) return false;
  }
  return true;
}


bool json_get_int(const char *json, const char *key, int *out) {
  if (!json || !key || !out)
    return false;

  char pattern[96];
  snprintf(pattern, sizeof(pattern), "\"%s\"", key);
  const char *p = strstr(json, pattern);
  if (!p)
    return false;
  p = strchr(p + strlen(pattern), ':');
  if (!p)
    return false;
  p++;
  while (*p == ' ' || *p == '\t')
    p++;
  *out = atoi(p);
  return true;
}


bool json_get_i64(const char *json, const char *key, long long *out) {
  char pattern[96];
  snprintf(pattern, sizeof(pattern), "\"%s\"", key);
  const char *p = json ? strstr(json, pattern) : NULL;
  if (!p || !(p = strchr(p + strlen(pattern), ':'))) return false;
  p++;
  while (*p == ' ' || *p == '\t') p++;
  *out = strtoll(p, NULL, 10);
  return true;
}

/* Next {...} object in a JSON array starting at p (string-aware); sets *end
   to its closing brace. NULL at the end of the array. */
const char *json_next_object(const char *p, const char **end) {
  while (*p && *p != '{' && *p != ']') p++;
  if (*p != '{') return NULL;
  const char *start = p;
  int depth = 0;
  bool in_str = false;
  for (; *p; p++) {
    if (in_str) {
      if (*p == '\\' && p[1]) p++;
      else if (*p == '"') in_str = false;
      continue;
    }
    if (*p == '"') in_str = true;
    else if (*p == '{') depth++;
    else if (*p == '}' && --depth == 0) { *end = p; return start; }
  }
  return NULL;
}

/* The array value of "key" in msg, positioned just after '['. */
const char *json_array_start(const char *msg, const char *key) {
  char pat[64];
  snprintf(pat, sizeof(pat), "\"%s\"", key);
  const char *k = strstr(msg, pat);
  if (!k) return NULL;
  k += strlen(pat);
  while (*k == ' ' || *k == ':') k++;
  return *k == '[' ? k + 1 : NULL;
}

