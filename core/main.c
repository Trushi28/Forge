#include "arena.h"
#include "buffer.h"
#include "clipboard.h"
#include "completion.h"
#include "config.h"
#include "forgescript.h"
#include "git.h"
#include "input.h"
#include "ipc.h"
#include "lsp.h"
#include "palette.h"
#include "plugin.h"
#include "render.h"
#include "theme.h"
#include "ui.h"
#include "utf8.h"
#include "undo.h"
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <limits.h>
#include <locale.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <libgen.h>

extern Arena *session_arena;

/* ── Multi-buffer entry (one per open file) ─────────────────── */

#define MAX_BUFFERS 32
#define MAX_LSP_SESSIONS 8

typedef struct {
  LSPClient *client;
  char server[128];
  char root[1024];
} LspSession;

typedef struct {
  Buffer    *buf;
  char       filepath[1024];
  char       file_uri[LSP_MAX_URI];
  int        cx, cy;
  bool       modified;
  UndoStack  undo;
  GitState   git;
  int        lsp_session;
  bool       lsp_did_open_sent;
  bool       lsp_dirty;
  struct timespec lsp_last_edit;
} BufferEntry;

typedef struct {
  /* ── Multi-buffer ────────────────────────────────────────── */
  BufferEntry buffers[MAX_BUFFERS];
  int buffer_count;
  int active_buf;
  LspSession lsp_sessions[MAX_LSP_SESSIONS];
  int lsp_session_count;

  /* ── Active buffer shortcuts (point into buffers[active_buf]) */
  Buffer *buf;
  const char *filepath;
  char file_uri[LSP_MAX_URI];
  int cx, cy;
  bool modified;
  UndoStack undo;
  GitState git;

  /* ── Shared state ────────────────────────────────────────── */
  RenderState render;
  UIRegistry ui;
  RenderState split_render;
  UIRegistry split_ui;
  bool split_view;
  int active_pane;
  int pane_buffer[2];
  int pane_scroll_row[2];
  int pane_scroll_col[2];
  int terminal_cols;
  ForgeConfig cfg;
  ForgeTheme theme;
  LSPClient *lsp;
  CompletionState completion;
  PaletteState palette;
  PluginHost plugins;
  ForgeScriptVM scripts;
  IPCBridge ipc;

  bool running;
  bool show_hover;
  char hover_text[4096];
  int hover_row, hover_col;

  int config_poll_counter;
  int config_inotify_fd;
  int config_watch_fd;
  bool lsp_did_open_sent;
  bool refs_panel_visible;
  int  refs_selected_idx;

  /* LSP time-based debounce: sync buffer after 300ms of idle */
  bool lsp_dirty;                /* buffer changed since last sync? */
  struct timespec lsp_last_edit; /* timestamp of last edit */

  /* Guild panel */
  bool guild_panel_visible;
  char guild_chat_input[512];
  int guild_chat_input_len;
  int guild_ipc_timer; /* countdown for IPC reconnect */
  char guild_name[128];
  char guild_handle[64];
  char guild_last_event[256];
  int guild_peer_count;
  int guild_status_timer;

  /* Parsed peer handles from GUILD_STATUS_RESP */
  #define MAX_GUILD_PEERS 32
  char guild_peer_handles[32][64];
  char guild_peer_files[32][128];
  int guild_peer_handle_count;

  /* Incremental search (Ctrl+F / Ctrl+R) */
  bool search_active;
  bool search_forward;
  char search_query[256];
  int search_qlen;
  int search_saved_cx; /* cursor pos when search began */
  int search_saved_cy;
  bool search_found;

  /* Collaboration state */
  char *collab_snapshot;      /* our buffer text at :collab time (initiator) */
  char *collab_incoming;      /* initiator's document (responder)            */
  size_t collab_incoming_len;
  bool collab_active;
  int  collab_session_id;
  char collab_peer[64];
  int  collab_peer_cursor_line;
  int  collab_peer_cursor_col;

  /* Multi-cursor */
  int extra_cx[16], extra_cy[16];
  int extra_cursor_count;

  /* Visual selection */
  bool selection_active;
  int  anchor_cx, anchor_cy;
  bool modal_insert_mode;
  bool modal_visual_mode;
  char modal_pending;
  char *modal_register;
  size_t modal_register_len;
  bool modal_register_linewise;
} EditorState;

static EditorState E;

static Buffer *load_file(const char *path);
static void open_file_at_path(const char *path);
static void activate_lsp_for_active_buffer(void);
static void lsp_flush_active_buffer(void);
static void send_collab_op(int pos, bool is_insert, const char *text, int len);
static void configure_render_views(int rows, int cols);

/* ── Buffer switching ───────────────────────────────────────── */

/* Save current editor state into the active BufferEntry */
static void save_active_buffer(void) {
  if (E.buffer_count == 0) return;
  if (E.active_pane >= 0 && E.active_pane < 2) {
    E.pane_buffer[E.active_pane] = E.active_buf;
    E.pane_scroll_row[E.active_pane] = E.render.scroll_row;
    E.pane_scroll_col[E.active_pane] = E.render.scroll_col;
  }
  lsp_flush_active_buffer();
  BufferEntry *be = &E.buffers[E.active_buf];
  be->buf      = E.buf;
  be->cx       = E.cx;
  be->cy       = E.cy;
  be->modified = E.modified;
  be->undo     = E.undo;
  be->git      = E.git;
  be->lsp_did_open_sent = E.lsp_did_open_sent;
  be->lsp_dirty = E.lsp_dirty;
  be->lsp_last_edit = E.lsp_last_edit;
  if (E.filepath)
    snprintf(be->filepath, sizeof(be->filepath), "%s", E.filepath);
  memcpy(be->file_uri, E.file_uri, sizeof(be->file_uri));
}

/* Load a BufferEntry into the active editor state */
static void load_buffer(int idx) {
  if (idx < 0 || idx >= E.buffer_count) return;
  BufferEntry *be = &E.buffers[idx];
  E.active_buf = idx;
  if (E.active_pane >= 0 && E.active_pane < 2)
    E.pane_buffer[E.active_pane] = idx;
  E.buf        = be->buf;
  E.cx         = be->cx;
  E.cy         = be->cy;
  E.modified   = be->modified;
  E.undo       = be->undo;
  E.git        = be->git;
  E.lsp_did_open_sent = be->lsp_did_open_sent;
  E.lsp_dirty = be->lsp_dirty;
  E.lsp_last_edit = be->lsp_last_edit;
  E.filepath   = be->filepath;
  memcpy(E.file_uri, be->file_uri, sizeof(E.file_uri));
  E.render.scroll_row = E.pane_scroll_row[E.active_pane];
  E.render.scroll_col = E.pane_scroll_col[E.active_pane];
  E.extra_cursor_count = 0;
  activate_lsp_for_active_buffer();
  E.render.lsp = (struct LSPClient *)E.lsp;
}

/* Switch to a different buffer index */
/* Forward declaration — plugin context needs updating on buffer switch */
static EditorContext *g_plugin_ctx;

static void switch_buffer(int idx) {
  if (idx < 0 || idx >= E.buffer_count || idx == E.active_buf) return;
  save_active_buffer();
  load_buffer(idx);
  /* Keep plugin context pointing at the active buffer */
  if (g_plugin_ctx) g_plugin_ctx->buf = E.buf;
  E.render.full_redraw = true;
}

static void restore_pane_scrolls(void) {
  E.render.scroll_row = E.pane_scroll_row[E.active_pane];
  E.render.scroll_col = E.pane_scroll_col[E.active_pane];
  E.split_render.scroll_row = E.pane_scroll_row[1 - E.active_pane];
  E.split_render.scroll_col = E.pane_scroll_col[1 - E.active_pane];
}

static void toggle_split_view(void) {
  if (!E.split_view) {
    if (E.terminal_cols < 80) {
      render_set_status(&E.render, "Split view needs at least 80 columns");
      return;
    }
    E.pane_buffer[E.active_pane] = E.active_buf;
    E.pane_scroll_row[E.active_pane] = E.render.scroll_row;
    E.pane_scroll_col[E.active_pane] = E.render.scroll_col;
    int other = E.buffer_count > 1 ? (E.active_buf + 1) % E.buffer_count : E.active_buf;
    E.pane_buffer[1 - E.active_pane] = other;
    E.pane_scroll_row[1 - E.active_pane] = E.render.scroll_row;
    E.pane_scroll_col[1 - E.active_pane] = E.render.scroll_col;
    E.split_view = true;
  } else {
    save_active_buffer();
    E.pane_buffer[E.active_pane] = E.active_buf;
    E.split_view = false;
  }
  configure_render_views(E.ui.term_h, E.terminal_cols);
  restore_pane_scrolls();
  E.render.full_redraw = true;
  E.split_render.full_redraw = true;
}

static void focus_other_pane(void) {
  if (!E.split_view) return;
  save_active_buffer();
  E.active_pane = 1 - E.active_pane;
  int next = E.pane_buffer[E.active_pane];
  if (next < 0 || next >= E.buffer_count) next = E.active_buf;
  load_buffer(next);
  configure_render_views(E.ui.term_h, E.terminal_cols);
  restore_pane_scrolls();
  E.render.full_redraw = true;
  E.split_render.full_redraw = true;
  if (g_plugin_ctx) g_plugin_ctx->buf = E.buf;
}

/* Add a buffer from a Buffer* and filepath. Returns index. */
static int add_buffer(Buffer *buf, const char *path) {
  if (E.buffer_count >= MAX_BUFFERS) return -1;
  int idx = E.buffer_count;
  BufferEntry *be = &E.buffers[idx];
  be->buf = buf;
  be->cx = 0;
  be->cy = 0;
  be->modified = false;
  undo_init(&be->undo);
  memset(&be->git, 0, sizeof(be->git));
  be->lsp_session = -1;
  be->lsp_did_open_sent = false;
  if (path)
    snprintf(be->filepath, sizeof(be->filepath), "%s", path);
  else
    be->filepath[0] = '\0';
  be->file_uri[0] = '\0';
  E.buffer_count++;
  return idx;
}

static void git_reopen(void) {
  git_state_free(&E.git);

  char target_dir[1024] = {0};
  if (E.filepath) {
    char path_copy[1024];
    strncpy(path_copy, E.filepath, sizeof(path_copy) - 1);
    path_copy[sizeof(path_copy) - 1] = '\0';
    char *dir = dirname(path_copy);
    if (dir) {
      strncpy(target_dir, dir, sizeof(target_dir) - 1);
    }
  }

  if (target_dir[0] == '\0') {
    if (!getcwd(target_dir, sizeof(target_dir))) {
      target_dir[0] = '\0';
    }
  }

  if (target_dir[0] != '\0') {
    if (!git_state_init(&E.git, target_dir)) {
      /* Retry with cwd as fallback if dirname-based path failed */
      char cwd_fallback[1024];
      if (getcwd(cwd_fallback, sizeof(cwd_fallback))) {
        git_state_init(&E.git, cwd_fallback);
      }
    }
    if (E.git.repo_open) {
      if (E.filepath) {
        git_refresh_diff(&E.git, E.filepath);
        git_refresh_log(&E.git, E.filepath);
      }
      git_refresh_branch(&E.git);
    }
  }
}

static bool directory_has_workspace_marker(const char *dir) {
  static const char *markers[] = {
    ".git", "compile_commands.json", "Cargo.toml", "package.json",
    "go.mod", "pyproject.toml", "Makefile", "CMakeLists.txt"
  };
  char candidate[1200];
  struct stat st;
  for (size_t i = 0; i < sizeof(markers) / sizeof(markers[0]); i++) {
    if (snprintf(candidate, sizeof(candidate), "%s/%s", dir, markers[i]) >=
        (int)sizeof(candidate)) continue;
    if (stat(candidate, &st) == 0) return true;
  }
  return false;
}

static void lsp_workspace_root(const char *filepath, char *root, size_t cap) {
  char path[1024];
  if (!filepath || !filepath[0] || strlen(filepath) >= sizeof(path)) {
    if (!getcwd(root, cap)) snprintf(root, cap, ".");
    return;
  }
  snprintf(path, sizeof(path), "%s", filepath);
  char *dir = dirname(path);
  if (!dir || !dir[0]) dir = ".";
  char current[1024];
  /* Walk upward to the closest workspace marker. */
  snprintf(current, sizeof(current), "%s", dir);
  for (;;) {
    if (directory_has_workspace_marker(current)) break;
    char *slash = strrchr(current, '/');
    if (!slash) {
      snprintf(current, sizeof(current), ".");
      break;
    }
    if (slash == current) {
      current[1] = '\0';
      break;
    }
    *slash = '\0';
  }
  snprintf(root, cap, "%s", current);
}

static void activate_lsp_for_active_buffer(void) {
  E.lsp = NULL;
  E.file_uri[0] = '\0';
  if (!E.filepath || !E.filepath[0] || !E.cfg.lsp_auto_detect) return;
  const char *server = lsp_detect_server(E.filepath);
  if (!server) return;

  BufferEntry *be = &E.buffers[E.active_buf];
  char root[1024];
  lsp_workspace_root(E.filepath, root, sizeof(root));
  int idx = -1;
  for (int i = 0; i < E.lsp_session_count; i++) {
    if (strcmp(E.lsp_sessions[i].server, server) == 0 &&
        strcmp(E.lsp_sessions[i].root, root) == 0) {
      idx = i;
      break;
    }
  }
  if (idx < 0) {
    if (E.lsp_session_count >= MAX_LSP_SESSIONS) {
      render_set_status(&E.render, "LSP session limit reached (%d)",
                        MAX_LSP_SESSIONS);
      return;
    }
    idx = E.lsp_session_count++;
    LspSession *session = &E.lsp_sessions[idx];
    memset(session, 0, sizeof(*session));
    snprintf(session->server, sizeof(session->server), "%s", server);
    snprintf(session->root, sizeof(session->root), "%s", root);
  }
  if (!E.lsp_sessions[idx].client || !E.lsp_sessions[idx].client->running) {
    if (E.lsp_sessions[idx].client)
      lsp_stop(E.lsp_sessions[idx].client);
    E.lsp_sessions[idx].client = lsp_start(server, root);
    for (int bi = 0; bi < E.buffer_count; bi++) {
      if (E.buffers[bi].lsp_session == idx)
        E.buffers[bi].lsp_did_open_sent = false;
    }
  }
  be->lsp_session = idx;
  E.lsp = E.lsp_sessions[idx].client;
  E.lsp_did_open_sent = be->lsp_did_open_sent;
  if (E.lsp)
    lsp_path_to_uri(E.filepath, E.file_uri, sizeof(E.file_uri));
}

static void open_file_at_path(const char *path) {
  if (!path || !path[0]) return;

  char abs_target[1024];
  if (!realpath(path, abs_target)) {
    strncpy(abs_target, path, sizeof(abs_target) - 1);
    abs_target[sizeof(abs_target) - 1] = '\0';
  }

  /* Check if already open */
  int found_idx = -1;
  for (int i = 0; i < E.buffer_count; i++) {
    if (!E.buffers[i].filepath[0]) continue;
    char abs_existing[1024];
    if (!realpath(E.buffers[i].filepath, abs_existing)) {
      strncpy(abs_existing, E.buffers[i].filepath, sizeof(abs_existing) - 1);
      abs_existing[sizeof(abs_existing) - 1] = '\0';
    }
    if (strcmp(abs_existing, abs_target) == 0) {
      found_idx = i;
      break;
    }
  }

  if (found_idx >= 0) {
    switch_buffer(found_idx);
  } else {
    Buffer *newbuf = load_file(abs_target);
    int new_idx = add_buffer(newbuf, abs_target);
    if (new_idx >= 0) {
      save_active_buffer();
      load_buffer(new_idx);
      if (g_plugin_ctx) g_plugin_ctx->buf = E.buf;
    } else {
      /* Fallback: replace current buffer */
      buffer_free(E.buf);
      E.buf = newbuf;
      snprintf(E.buffers[E.active_buf].filepath, sizeof(E.buffers[E.active_buf].filepath), "%s", abs_target);
      E.filepath = E.buffers[E.active_buf].filepath;
      E.cx = 0;
      E.cy = 0;
      undo_free(&E.undo);
      undo_init(&E.undo);
    }

  }

  /* Refresh git for new file */
  git_reopen();

  /* Fire on_open hook */
  if (E.cfg.hook_on_open[0])
    plugin_run_hook(E.cfg.hook_on_open, E.filepath);
  plugin_on_open(&E.plugins, E.filepath);

  /* Update plugin context to point to new buffer */
  if (g_plugin_ctx) g_plugin_ctx->buf = E.buf;

  E.modified = false;
  render_set_status(&E.render, "%s", E.filepath);
  E.render.full_redraw = true;
}

/* ── Resize signal ──────────────────────────────────────────── */
static volatile int g_resized = 0;
static void sigwinch_handler(int sig) {
  (void)sig;
  g_resized = 1;
}

/* ── Time helpers ───────────────────────────────────────────── */
static void get_time(struct timespec *ts) {
  clock_gettime(CLOCK_MONOTONIC, ts);
}

/* Returns milliseconds elapsed since `since` */
static long ms_since(struct timespec *since) {
  struct timespec now;
  get_time(&now);
  return (now.tv_sec - since->tv_sec) * 1000 +
         (now.tv_nsec - since->tv_nsec) / 1000000;
}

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

static bool json_get_string(const char *json, const char *key, char *out,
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

static bool json_get_bool(const char *json, const char *key, bool *out) {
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
typedef struct { char *p; size_t len, cap; } Str;

static bool str_put(Str *s, const char *d, size_t n) {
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

static bool str_put_esc(Str *s, const char *d) {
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

static bool ipc_send_kv(const char *type, ...) {
  Str s = {0};
  bool ok = str_put(&s, "{\"type\":\"", 9) && str_put_esc(&s, type) &&
            str_put(&s, "\"", 1);
  va_list ap;
  va_start(ap, type);
  for (const char *k; ok && (k = va_arg(ap, const char *));) {
    const char *v = va_arg(ap, const char *);
    ok = str_put(&s, ",\"", 2) && str_put_esc(&s, k) &&
         str_put(&s, "\":\"", 3) && str_put_esc(&s, v ? v : "") &&
         str_put(&s, "\"", 1);
  }
  va_end(ap);
  ok = ok && str_put(&s, "}", 1);
  ok = ok && s.len <= IPC_MAX_MSG_SZ && ipc_send(&E.ipc, s.p, (int)s.len);
  free(s.p);
  return ok;
}

static bool json_get_int(const char *json, const char *key, int *out) {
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

static char *base64_encode_bytes(const unsigned char *data, size_t len) {
  static const char table[] =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  size_t out_len = ((len + 2) / 3) * 4;
  char *out = malloc(out_len + 1);
  if (!out)
    return NULL;

  size_t i = 0, j = 0;
  while (i < len) {
    unsigned octet_a = i < len ? data[i++] : 0;
    unsigned octet_b = i < len ? data[i++] : 0;
    unsigned octet_c = i < len ? data[i++] : 0;
    unsigned triple = (octet_a << 16) | (octet_b << 8) | octet_c;

    out[j++] = table[(triple >> 18) & 0x3F];
    out[j++] = table[(triple >> 12) & 0x3F];
    out[j++] = table[(triple >> 6) & 0x3F];
    out[j++] = table[triple & 0x3F];
  }

  if (len % 3 == 1) {
    out[out_len - 2] = '=';
    out[out_len - 1] = '=';
  } else if (len % 3 == 2) {
    out[out_len - 1] = '=';
  }
  out[out_len] = '\0';
  return out;
}

/* ── File loading ───────────────────────────────────────────── */
static Buffer *load_file(const char *path) {
  FILE *f = fopen(path, "r");
  if (!f)
    return buffer_new("", 0);
  fseek(f, 0, SEEK_END);
  long sz = ftell(f);
  rewind(f);
  if (sz <= 0) {
    fclose(f);
    return buffer_new("", 0);
  }
  char *data = malloc((size_t)sz + 1);
  size_t got = fread(data, 1, (size_t)sz, f);
  fclose(f);
  data[got] = '\0';
  Buffer *b = buffer_new(data, got);
  free(data);
  return b;
}

/* ── Base64 decode helper ────────────────────────────────────────── */
static unsigned char *base64_decode_bytes(const char *input, size_t *out_len) {
  static const int decode_table[256] = {
    ['A']=0,['B']=1,['C']=2,['D']=3,['E']=4,['F']=5,['G']=6,['H']=7,
    ['I']=8,['J']=9,['K']=10,['L']=11,['M']=12,['N']=13,['O']=14,['P']=15,
    ['Q']=16,['R']=17,['S']=18,['T']=19,['U']=20,['V']=21,['W']=22,['X']=23,
    ['Y']=24,['Z']=25,
    ['a']=26,['b']=27,['c']=28,['d']=29,['e']=30,['f']=31,['g']=32,['h']=33,
    ['i']=34,['j']=35,['k']=36,['l']=37,['m']=38,['n']=39,['o']=40,['p']=41,
    ['q']=42,['r']=43,['s']=44,['t']=45,['u']=46,['v']=47,['w']=48,['x']=49,
    ['y']=50,['z']=51,
    ['0']=52,['1']=53,['2']=54,['3']=55,['4']=56,['5']=57,['6']=58,['7']=59,
    ['8']=60,['9']=61,['+']=62,['/']=63
  };
  size_t ilen = strlen(input);
  if (ilen == 0) { *out_len = 0; return malloc(1); }
  size_t max_out = (ilen * 3) / 4;
  unsigned char *out = malloc(max_out + 1);
  size_t j = 0;
  for (size_t i = 0; i < ilen; ) {
    unsigned a = (i < ilen && input[i] != '=') ? decode_table[(unsigned char)input[i++]] : (i++, 0);
    unsigned b = (i < ilen && input[i] != '=') ? decode_table[(unsigned char)input[i++]] : (i++, 0);
    unsigned c = (i < ilen && input[i] != '=') ? decode_table[(unsigned char)input[i++]] : (i++, 0);
    unsigned d = (i < ilen && input[i] != '=') ? decode_table[(unsigned char)input[i++]] : (i++, 0);
    unsigned triple = (a << 18) | (b << 12) | (c << 6) | d;
    if (j < max_out) out[j++] = (triple >> 16) & 0xFF;
    if (j < max_out) out[j++] = (triple >> 8) & 0xFF;
    if (j < max_out) out[j++] = triple & 0xFF;
  }
  /* Adjust for padding */
  if (ilen >= 2 && input[ilen - 1] == '=') j--;
  if (ilen >= 3 && input[ilen - 2] == '=') j--;
  *out_len = j;
  return out;
}

/* ── Layout update helper ── recomputes layout from config visibility ─── */
static void update_layout(void) {
  bool gutter_visible = E.cfg.show_line_numbers;
  bool topbar_visible = E.cfg.topbar_visible;
  bool right_panel_visible = E.guild_panel_visible || E.cfg.right_panel_visible;
  int right_panel_width = E.cfg.right_panel_width > 0 ? E.cfg.right_panel_width : 35;
  bool bottombar_visible = E.cfg.bottombar_visible &&
                           E.git.timeline_visible && E.cfg.git_timeline;
  ui_layout(&E.ui, topbar_visible, gutter_visible, right_panel_visible, right_panel_width, bottombar_visible);
  if (E.split_view) {
    ui_layout(&E.split_ui, topbar_visible, gutter_visible, right_panel_visible,
              right_panel_width, bottombar_visible);
  }
}

static int split_left_width(int cols) {
  int available = cols - 1; /* reserve the separator column */
  int ratio = E.cfg.split_ratio;
  if (ratio < 25) ratio = 25;
  if (ratio > 75) ratio = 75;
  int left = available * ratio / 100;
  if (left < 20) left = 20;
  if (left > available - 20) left = available - 20;
  return left;
}

static void configure_render_views(int rows, int cols) {
  E.terminal_cols = cols;
  if (E.split_view && cols >= 80) {
    int widths[2] = {split_left_width(cols), 0};
    widths[1] = cols - widths[0] - 1;
    int active_width = widths[E.active_pane];
    int other_width = widths[1 - E.active_pane];
    int active_col = E.active_pane == 0 ? 0 : widths[0] + 1;
    int other_col = E.active_pane == 0 ? widths[0] + 1 : 0;
    render_resize(&E.render, active_width, rows);
    render_resize(&E.split_render, other_width, rows);
    E.render.viewport_col = active_col;
    E.split_render.viewport_col = other_col;
    E.render.clear_terminal = false;
    E.split_render.clear_terminal = false;
    ui_resize(&E.ui, active_width, rows);
    ui_resize(&E.split_ui, other_width, rows);
  } else {
    E.split_view = false;
    render_resize(&E.render, cols, rows);
    E.render.viewport_col = 0;
    E.render.clear_terminal = true;
    ui_resize(&E.ui, cols, rows);
  }
  render_set_theme(&E.render, &E.theme);
  render_set_theme(&E.split_render, &E.theme);
  update_layout();
  E.render.full_redraw = true;
  E.split_render.full_redraw = true;
}

static void refresh_render_views_from_config(void) {
  if (E.split_view) {
    int other = 1 - E.active_pane;
    E.pane_scroll_row[E.active_pane] = E.render.scroll_row;
    E.pane_scroll_col[E.active_pane] = E.render.scroll_col;
    E.pane_scroll_row[other] = E.split_render.scroll_row;
    E.pane_scroll_col[other] = E.split_render.scroll_col;
  } else {
    E.pane_scroll_row[E.active_pane] = E.render.scroll_row;
    E.pane_scroll_col[E.active_pane] = E.render.scroll_col;
  }
  configure_render_views(E.ui.term_h, E.terminal_cols);
  restore_pane_scrolls();
}

/* ── Cursor helpers ─────────────────────────────────────────── */
static int line_len(Buffer *b, int cy) {
  char *l = buffer_get_line(b, cy);
  int n = l ? (int)strlen(l) : 0;
  if (l)
    free(l);
  return n;
}

static int line_byte_col_at_display(Buffer *b, int cy, int display_col) {
  if (display_col < 0) display_col = 0;
  char *line = buffer_get_line(b, cy);
  if (!line) return 0;
  size_t byte_col = utf8_byte_col(line, strlen(line), (size_t)display_col);
  free(line);
  return byte_col > INT_MAX ? INT_MAX : (int)byte_col;
}

static int cursor_lsp_utf16_col(void) {
  char *line = buffer_get_line(E.buf, E.cy);
  if (!line) return E.cx;
  size_t units = utf8_utf16_col(line, strlen(line), (size_t)E.cx);
  free(line);
  return units > INT_MAX ? INT_MAX : (int)units;
}

static int line_byte_col_from_lsp_utf16(Buffer *b, int row, int utf16_col) {
  if (utf16_col <= 0) return 0;
  char *line = buffer_get_line(b, row);
  if (!line) return utf16_col;
  size_t i = utf8_byte_from_utf16_col(line, strlen(line), (size_t)utf16_col);
  free(line);
  return i > INT_MAX ? INT_MAX : (int)i;
}

static int cursor_display_col(void) {
  char *line = buffer_get_line(E.buf, E.cy);
  if (!line) return E.cx;
  int col = (int)utf8_display_col(line, strlen(line), (size_t)E.cx);
  free(line);
  return col;
}

static void clamp_cx(int *cx, int cy) {
  int max = line_len(E.buf, cy);
  if (*cx > max)
    *cx = max;
  if (*cx < 0)
    *cx = 0;
  if (*cx > 0) {
    char *line = buffer_get_line(E.buf, cy);
    if (line) {
      size_t prev = utf8_grapheme_prev(line, (size_t)max, (size_t)*cx);
      if (utf8_grapheme_next(line, (size_t)max, prev) != (size_t)*cx)
        *cx = (int)prev;
      free(line);
    }
  }
}

/* ── Convert flat byte offset → (row, byte column) ──────────── */
static void offset_to_rowcol(size_t offset, int *out_row, int *out_col) {
  size_t row = buffer_offset_to_line(E.buf, offset);
  size_t start = buffer_line_to_offset(E.buf, row);
  *out_row = row > INT_MAX ? INT_MAX : (int)row;
  *out_col = offset >= start && offset - start <= INT_MAX
           ? (int)(offset - start) : INT_MAX;
}

/* ── Incremental search ─────────────────────────────────────── */
static bool search_find_next(const char *query, bool forward, int from_row,
                             int from_col, int *out_row, int *out_col) {
  if (!query || !query[0])
    return false;
  char *text = buffer_get_text(E.buf);
  if (!text)
    return false;
  size_t tlen = strlen(text);
  size_t qlen = strlen(query);
  if (qlen > tlen) {
    free(text);
    return false;
  }

  size_t start = buffer_get_offset(E.buf, from_col, from_row);
  bool found = false;
  size_t found_off = 0;

  if (forward) {
    size_t begin = (start + 1 < tlen) ? start + 1 : tlen;
    for (size_t i = begin; i + qlen <= tlen && !found; i++) {
      if (strncasecmp(text + i, query, qlen) == 0) {
        found = true;
        found_off = i;
      }
    }
    if (!found) {
      for (size_t i = 0; i + qlen <= start + 1 && !found; i++) {
        if (strncasecmp(text + i, query, qlen) == 0) {
          found = true;
          found_off = i;
        }
      }
    }
  } else {
    for (size_t i = start; i > 0 && !found; i--) {
      if (i - 1 + qlen <= tlen && strncasecmp(text + i - 1, query, qlen) == 0) {
        found = true;
        found_off = i - 1;
      }
    }
    if (!found && tlen >= qlen) {
      for (size_t i = tlen - qlen + 1; i > start && !found; i--) {
        if (strncasecmp(text + i - 1, query, qlen) == 0) {
          found = true;
          found_off = i - 1;
        }
      }
    }
  }

  if (found)
    offset_to_rowcol(found_off, out_row, out_col);

  free(text);
  return found;
}

/* ── Word-jump helpers ──────────────────────────────────────── */
static bool is_word_at(const char *line, size_t len, size_t offset) {
  return utf8_is_word_at(line, len, offset);
}

static void move_word_left(void) {
  if (E.cx == 0 && E.cy == 0)
    return;
  if (E.cx == 0) {
    E.cy--;
    E.cx = line_len(E.buf, E.cy);
    return;
  }
  char *line = buffer_get_line(E.buf, E.cy);
  if (!line)
    return;
  size_t len = strlen(line);
  int x = (int)utf8_grapheme_prev(line, len, (size_t)E.cx);
  while (x > 0 && !is_word_at(line, len, (size_t)x))
    x = (int)utf8_grapheme_prev(line, len, (size_t)x);
  while (x > 0) {
    int prev = (int)utf8_grapheme_prev(line, len, (size_t)x);
    if (!is_word_at(line, len, (size_t)prev)) break;
    x = prev;
  }
  E.cx = x;
  free(line);
}

static void move_word_right(void) {
  int ll = line_len(E.buf, E.cy);
  size_t lc = buffer_line_count(E.buf);
  if (E.cx >= ll && (size_t)E.cy >= lc - 1)
    return;
  if (E.cx >= ll) {
    E.cy++;
    E.cx = 0;
    return;
  }
  char *line = buffer_get_line(E.buf, E.cy);
  if (!line)
    return;
  size_t len = strlen(line);
  int x = E.cx;
  while ((size_t)x < len && is_word_at(line, len, (size_t)x))
    x = (int)utf8_grapheme_next(line, len, (size_t)x);
  while ((size_t)x < len && !is_word_at(line, len, (size_t)x))
    x = (int)utf8_grapheme_next(line, len, (size_t)x);
  E.cx = x;
  clamp_cx(&E.cx, E.cy);
  free(line);
}

/* ── Get word at cursor ─────────────────────────────────────── */
static void get_word_at_cursor(char *word, int max_len) {
  word[0] = '\0';
  char *line = buffer_get_line(E.buf, E.cy);
  if (!line)
    return;

  size_t len = strlen(line);
  size_t start = E.cx < 0 ? 0 : (size_t)E.cx;
  size_t end = start;
  while (start > 0) {
    size_t prev = utf8_grapheme_prev(line, len, start);
    if (!is_word_at(line, len, prev)) break;
    start = prev;
  }
  while (end < len && is_word_at(line, len, end))
    end = utf8_grapheme_next(line, len, end);

  size_t wlen = end - start;
  if (wlen > 0 && wlen < (size_t)max_len) {
    memcpy(word, line + start, wlen);
    word[wlen] = '\0';
  }

  free(line);
}

/* ── Mark buffer as modified (shared helper) ────────────────── */
static void mark_modified(void) {
  E.modified = true;
  E.lsp_dirty = true;
  get_time(&E.lsp_last_edit);
  render_set_status(&E.render, "%s [+]",
                    E.filepath ? E.filepath : "[new file]");
}

static void script_wrap_selection(void *ctx, const char *prefix,
                                  const char *suffix) {
  (void)ctx;
  if (!E.selection_active || !prefix || !suffix) return;
  size_t anchor = buffer_get_offset(E.buf, E.anchor_cx, E.anchor_cy);
  size_t cursor = buffer_get_offset(E.buf, E.cx, E.cy);
  size_t start = anchor < cursor ? anchor : cursor;
  size_t end = anchor < cursor ? cursor : anchor;
  char *text = buffer_get_text(E.buf);
  if (!text) return;
  size_t text_len = strlen(text);
  if (end > text_len) end = text_len;
  size_t old_len = end - start;
  size_t prefix_len = strlen(prefix), suffix_len = strlen(suffix);
  if (prefix_len > SIZE_MAX - old_len ||
      prefix_len + old_len > SIZE_MAX - suffix_len) {
    free(text);
    return;
  }
  size_t replacement_len = prefix_len + old_len + suffix_len;
  char *replacement = malloc(replacement_len + 1);
  if (!replacement) { free(text); return; }
  memcpy(replacement, prefix, prefix_len);
  memcpy(replacement + prefix_len, text + start, old_len);
  memcpy(replacement + prefix_len + old_len, suffix, suffix_len);
  replacement[replacement_len] = '\0';

  undo_record_replace(&E.undo, start, text + start, old_len,
                      replacement, replacement_len, E.cx, E.cy);
  buffer_delete(E.buf, start, old_len);
  buffer_insert(E.buf, start, replacement, replacement_len);
  offset_to_rowcol(start + replacement_len, &E.cy, &E.cx);
  E.selection_active = false;
  E.modal_visual_mode = false;
  mark_modified();
  E.render.full_redraw = true;
  render_set_status(&E.render, "Wrapped selection");
  free(replacement);
  free(text);
}

static bool script_key_combo(int key, char out[32]) {
  if (key >= 1 && key <= 26) {
    snprintf(out, 32, "Ctrl+%c", 'A' + key - 1);
    return true;
  }
  return false;
}

static bool fire_selected_script_key(int key) {
  if (!E.selection_active) return false;
  char combo[32];
  if (!script_key_combo(key, combo)) return false;
  size_t a = buffer_get_offset(E.buf, E.anchor_cx, E.anchor_cy);
  size_t c = buffer_get_offset(E.buf, E.cx, E.cy);
  size_t start = a < c ? a : c;
  size_t end = a < c ? c : a;
  char *text = buffer_get_text(E.buf);
  if (!text) return false;
  size_t len = strlen(text);
  if (end > len) end = len;
  char selected[256];
  size_t selected_len = end - start;
  if (selected_len >= sizeof(selected)) selected_len = sizeof(selected) - 1;
  memcpy(selected, text + start, selected_len);
  selected[selected_len] = '\0';
  free(text);
  fs_vm_set_context(&E.scripts, E.filepath, selected);
  bool handled = fs_vm_fire_keypress(&E.scripts, combo);
  if (handled) {
    E.selection_active = false;
    E.render.full_redraw = true;
  }
  return handled;
}

/* ── LSP time-based debounce ────────────────────────────────── */
static void lsp_debounce_sync(void) {
  if (!E.lsp || !E.lsp->running || !E.lsp->initialized)
    return;
  if (!E.lsp_dirty)
    return;

  /* Sync after 300ms of idle */
  if (ms_since(&E.lsp_last_edit) >= 300) {
    char *text = buffer_get_text(E.buf);
    if (text) {
      lsp_send_did_change(E.lsp, E.file_uri, text);
      free(text);
    }
    E.lsp_dirty = false;
  }
}

static void lsp_flush_active_buffer(void) {
  if (!E.lsp_dirty) return;
  if (E.lsp && E.lsp->running && E.lsp->initialized && E.file_uri[0]) {
    char *text = buffer_get_text(E.buf);
    if (text) {
      lsp_send_did_change(E.lsp, E.file_uri, text);
      free(text);
    }
  }
  E.lsp_dirty = false;
}

/* ── Request completion (auto-trigger) ──────────────────────── */
static bool is_identifier_char(int key) {
  return (key >= 'a' && key <= 'z') || (key >= 'A' && key <= 'Z') ||
         (key >= '0' && key <= '9') || key == '_';
}

static bool is_completion_trigger(int key) {
  return key == '.' || key == '>' || key == ':' || key == '/';
}

static void maybe_request_completion(int key) {
  if (!E.lsp || !E.lsp->running || !E.lsp->initialized || !E.cfg.lsp_completion)
    return;

  if (is_completion_trigger(key)) {
    /* Always trigger on special characters */
    lsp_request_completion(E.lsp, E.file_uri, E.cy, cursor_lsp_utf16_col());
  } else if (is_identifier_char(key)) {
    /* Trigger on identifier chars if we have at least 2 chars typed */
    char word[128];
    get_word_at_cursor(word, sizeof(word));
    if ((int)strlen(word) >= 2) {
      lsp_request_completion(E.lsp, E.file_uri, E.cy, cursor_lsp_utf16_col());
    }
  }
}

/* ── Update completion filter (shared for backspace + delete) ── */
static void update_completion_on_edit(void) {
  if (!E.completion.visible)
    return;

  char word[128];
  get_word_at_cursor(word, sizeof(word));
  completion_update_filter(&E.completion, word);
  if (E.completion.filtered_count == 0)
    completion_hide(&E.completion);
  E.render.full_redraw = true;
}

/* ── Palette command callbacks ──────────────────────────────── */

static void cmd_save(void *ctx) {
  (void)ctx;
  if (E.filepath) {
    if (buffer_save(E.buf, E.filepath) == 0) {
      render_set_status(&E.render, "Saved  %s", E.filepath);
      E.modified = false;

      /* Fire shell hook */
      if (E.cfg.hook_on_save[0])
        plugin_run_hook(E.cfg.hook_on_save, E.filepath);

      /* Fire plugin callbacks */
      plugin_on_save(&E.plugins, E.filepath);

      /* Fire ForgeScript event */
      fs_vm_fire_event(&E.scripts, FS_EVENT_SAVE, E.filepath);
    } else {
      render_set_status(&E.render, "ERROR: could not save  %s", E.filepath);
    }
  } else {
    render_set_status(&E.render, "No file path — use :save <path>");
  }
}

static void cmd_quit(void *ctx) {
  (void)ctx;
  E.running = false;
}

static void cmd_toggle_line_numbers(void *ctx) {
  (void)ctx;
  E.cfg.show_line_numbers = !E.cfg.show_line_numbers;
  update_layout();
  E.render.full_redraw = true;
  render_set_status(&E.render, "Line numbers: %s",
                    E.cfg.show_line_numbers ? "on" : "off");
}

static void cmd_next_theme(void *ctx) {
  (void)ctx;
  const char **names = theme_list();
  int current = -1;
  for (int i = 0; names[i]; i++) {
    if (strcmp(names[i], E.theme.name) == 0) {
      current = i;
      break;
    }
  }
  int next = 0;
  if (current >= 0) {
    next = current + 1;
    if (!names[next])
      next = 0;
  }
  theme_load(&E.theme, names[next]);
  render_set_theme(&E.render, &E.theme);
  render_set_status(&E.render, "Theme: %s", E.theme.name);
}

static void cmd_goto_line(void *ctx) {
  (void)ctx;
  /* Switch palette to goto mode */
  palette_show(&E.palette);
  E.palette.mode = PALETTE_GOTO_LINE;
}

static void cmd_open_file(void *ctx) {
  (void)ctx;
  if (!E.palette.files_loaded) {
    char cwd[1024];
    if (getcwd(cwd, sizeof(cwd)))
      palette_scan_files(&E.palette, cwd);
  }
  palette_show(&E.palette);
  E.palette.mode = PALETTE_FILES;
  /* Trigger initial filter */
  E.palette.filtered_count = E.palette.file_count < PALETTE_MAX_FILES
                                 ? E.palette.file_count
                                 : PALETTE_MAX_FILES;
  for (int i = 0; i < E.palette.filtered_count; i++)
    E.palette.filtered[i] = i;
}

static void cmd_format(void *ctx) {
  (void)ctx;
  if (!E.filepath) {
    render_set_status(&E.render, "No file path — save first");
    return;
  }

  /* Save before formatting */
  cmd_save(NULL);

  /* Detect formatter from config based on file extension */
  const char *formatter = NULL;
  const char *ext = strrchr(E.filepath, '.');
  if (ext) {
    if (strcmp(ext, ".c") == 0 || strcmp(ext, ".h") == 0 ||
        strcmp(ext, ".cpp") == 0 || strcmp(ext, ".cc") == 0 ||
        strcmp(ext, ".hpp") == 0)
      formatter = E.cfg.lang_c_formatter;
    else if (strcmp(ext, ".py") == 0)
      formatter = E.cfg.lang_python_formatter;
    else if (strcmp(ext, ".rs") == 0)
      formatter = E.cfg.lang_rust_formatter;
  }

  if (!formatter || !formatter[0]) {
    render_set_status(&E.render, "No formatter configured for this file type");
    return;
  }

  /* Run the formatter (blocking — short command) */
  plugin_run_hook(formatter, E.filepath);

  /* Brief pause to let the formatter finish writing */
  usleep(200000);

  /* Reload the file from disk */
  Buffer *newbuf = load_file(E.filepath);
  buffer_free(E.buf);
  E.buf = newbuf;
  E.buffers[E.active_buf].buf = E.buf;
  if (g_plugin_ctx) g_plugin_ctx->buf = E.buf;
  E.modified = false;
  undo_free(&E.undo);
  undo_init(&E.undo);
  E.render.full_redraw = true;
  render_set_status(&E.render, "Formatted: %s", E.filepath);

  /* Re-sync LSP */
  E.lsp_dirty = true;
  get_time(&E.lsp_last_edit);
}

static void cmd_lsp_restart(void *ctx) {
  (void)ctx;
  if (!E.filepath || E.active_buf < 0 || E.active_buf >= E.buffer_count) return;
  BufferEntry *be = &E.buffers[E.active_buf];
  if (be->lsp_session < 0 || be->lsp_session >= E.lsp_session_count) {
    activate_lsp_for_active_buffer();
    if (!E.lsp) return;
    be->lsp_session = E.active_buf < E.buffer_count ?
                       E.buffers[E.active_buf].lsp_session : -1;
  }
  int idx = be->lsp_session;
  if (idx < 0 || idx >= E.lsp_session_count) return;
  LspSession *session = &E.lsp_sessions[idx];
  if (session->client) lsp_stop(session->client);
  session->client = lsp_start(session->server, session->root);
  E.lsp = session->client;
  for (int i = 0; i < E.buffer_count; i++) {
    if (E.buffers[i].lsp_session == idx)
      E.buffers[i].lsp_did_open_sent = false;
  }
  E.lsp_did_open_sent = false;
  render_set_status(&E.render, "LSP: restarting %s...", session->server);
}

static void cmd_toggle_blame(void *ctx) {
  (void)ctx;
  if (!E.git.repo_open) {
#ifdef HAS_LIBGIT2
    render_set_status(&E.render, "Git not available (no repository found)");
#else
    render_set_status(&E.render, "Git disabled: this build has no libgit2 — install libgit2 (with headers), then run make");
#endif
    return;
  }
  E.git.blame_visible = !E.git.blame_visible;
  if (E.git.blame_visible && E.filepath) {
    git_refresh_blame(&E.git, E.filepath);
  }
  E.render.full_redraw = true;
  render_set_status(&E.render, "Blame: %s", E.git.blame_visible ? "on" : "off");
}

static void cmd_toggle_timeline(void *ctx) {
  (void)ctx;
  if (!E.git.repo_open) {
#ifdef HAS_LIBGIT2
    render_set_status(&E.render, "Git not available (no repository found)");
#else
    render_set_status(&E.render, "Git disabled: this build has no libgit2 — install libgit2 (with headers), then run make");
#endif
    return;
  }
  E.git.timeline_visible = !E.git.timeline_visible;
  if (E.git.timeline_visible && E.filepath) {
    git_refresh_log(&E.git, E.filepath);
  }
  update_layout();
  E.render.full_redraw = true;
  render_set_status(&E.render, "Timeline: %s",
                    E.git.timeline_visible ? "on" : "off");
}

static void cmd_find_references(void *ctx) {
  (void)ctx;
  if (E.lsp && E.lsp->running && E.lsp->initialized) {
    lsp_request_references(E.lsp, E.file_uri, E.cy, cursor_lsp_utf16_col());
    render_set_status(&E.render, "Finding references...");
  } else {
    render_set_status(&E.render, "No LSP server running");
  }
}

static void cmd_goto_definition(void *ctx) {
  (void)ctx;
  if (E.lsp && E.lsp->running && E.lsp->initialized) {
    lsp_request_definition(E.lsp, E.file_uri, E.cy, cursor_lsp_utf16_col());
    render_set_status(&E.render, "Finding definition...");
  } else {
    render_set_status(&E.render, "No LSP server running");
  }
}

static void cmd_show_hover(void *ctx) {
  (void)ctx;
  if (E.lsp && E.lsp->running && E.lsp->initialized) {
    lsp_request_hover(E.lsp, E.file_uri, E.cy, cursor_lsp_utf16_col());
    E.show_hover = true;
    render_set_status(&E.render, "Fetching hover docs...");
  } else {
    render_set_status(&E.render, "No LSP server running");
  }
}

static void cmd_copy_selection(void *ctx) {
  (void)ctx;
  if (!E.selection_active) {
    render_set_status(&E.render, "No selection active");
    return;
  }

  /* Determine selection range (anchor vs cursor) */
  size_t off_a = buffer_get_offset(E.buf, E.anchor_cx, E.anchor_cy);
  size_t off_c = buffer_get_offset(E.buf, E.cx, E.cy);
  size_t start = off_a < off_c ? off_a : off_c;
  size_t end   = off_a < off_c ? off_c : off_a;
  size_t sel_len = end - start;

  if (sel_len == 0) {
    render_set_status(&E.render, "Empty selection");
    return;
  }

  char *text = buffer_get_text(E.buf);
  if (!text) return;

  size_t tlen = strlen(text);
  if (end > tlen) end = tlen;
  sel_len = end - start;

  if (clipboard_write(text + start, sel_len)) {
    render_set_status(&E.render, "Copied %zu chars to clipboard", sel_len);
  } else {
    render_set_status(&E.render, "Clipboard unavailable (install wl-clipboard, xclip, or xsel)");
  }
  free(text);
}

static void cmd_paste_clipboard(void *ctx) {
  (void)ctx;
  char *paste = NULL;
  size_t paste_len = 0;
  if (!clipboard_read(&paste, &paste_len)) {
    render_set_status(&E.render, "Clipboard unavailable or larger than 8 MiB");
    return;
  }
  if (paste_len == 0) {
    free(paste);
    render_set_status(&E.render, "Clipboard is empty");
    return;
  }

  if (E.extra_cursor_count > 0) {
    if (E.selection_active) {
      free(paste);
      render_set_status(&E.render, "Clear the selection before multi-cursor paste");
      return;
    }
    typedef struct { size_t offset; int cx, cy; bool primary; } PasteCursor;
    PasteCursor cursors[17];
    int count = 1;
    cursors[0] = (PasteCursor){buffer_get_offset(E.buf, E.cx, E.cy), E.cx, E.cy, true};
    for (int i = 0; i < E.extra_cursor_count && count < 17; i++) {
      cursors[count++] = (PasteCursor){
          buffer_get_offset(E.buf, E.extra_cx[i], E.extra_cy[i]),
          E.extra_cx[i], E.extra_cy[i], false};
    }
    for (int i = 1; i < count; i++) {
      PasteCursor value = cursors[i];
      int j = i;
      while (j > 0 && cursors[j - 1].offset < value.offset) {
        cursors[j] = cursors[j - 1];
        j--;
      }
      cursors[j] = value;
    }
    int unique = 0;
    for (int i = 0; i < count; i++) {
      if (unique == 0 || cursors[i].offset != cursors[unique - 1].offset)
        cursors[unique++] = cursors[i];
      else if (cursors[i].primary)
        cursors[unique - 1] = cursors[i];
    }
    if (E.collab_active && paste_len > 512) {
      free(paste);
      render_set_status(&E.render, "Paste is too large for the current collaboration protocol");
      return;
    }
    for (int i = 0; i < unique; i++) {
      size_t pos = cursors[i].offset;
      undo_record(&E.undo, UNDO_INSERT, pos, paste, paste_len,
                  cursors[i].cx, cursors[i].cy);
      buffer_insert(E.buf, pos, paste, paste_len);
      send_collab_op((int)pos, true, paste, (int)paste_len);
    }
    int new_extra_x[16], new_extra_y[16], new_extra_count = 0;
    for (int i = 0; i < unique; i++) {
      size_t shifted = cursors[i].offset + paste_len * (size_t)(unique - i);
      int row, col;
      offset_to_rowcol(shifted, &row, &col);
      if (cursors[i].primary) {
        E.cx = col;
        E.cy = row;
      } else if (new_extra_count < 16) {
        new_extra_x[new_extra_count] = col;
        new_extra_y[new_extra_count] = row;
        new_extra_count++;
      }
    }
    for (int i = 0; i < new_extra_count; i++) {
      E.extra_cx[i] = new_extra_x[i];
      E.extra_cy[i] = new_extra_y[i];
    }
    E.extra_cursor_count = new_extra_count;
    mark_modified();
    E.render.full_redraw = true;
    update_completion_on_edit();
    render_set_status(&E.render, "Pasted at %d cursors", unique);
    free(paste);
    return;
  }

  size_t pos = buffer_get_offset(E.buf, E.cx, E.cy);
  size_t old_len = 0;
  char *old_text = NULL;
  if (E.selection_active) {
    size_t anchor = buffer_get_offset(E.buf, E.anchor_cx, E.anchor_cy);
    size_t cursor = buffer_get_offset(E.buf, E.cx, E.cy);
    pos = anchor < cursor ? anchor : cursor;
    size_t end = anchor < cursor ? cursor : anchor;
    char *whole = buffer_get_text(E.buf);
    if (!whole) {
      free(paste);
      return;
    }
    size_t whole_len = strlen(whole);
    if (end > whole_len) end = whole_len;
    if (pos > end) pos = end;
    old_len = end - pos;
    old_text = malloc(old_len + 1);
    if (!old_text) {
      free(whole);
      free(paste);
      return;
    }
    memcpy(old_text, whole + pos, old_len);
    old_text[old_len] = '\0';
    free(whole);
  }

  /* Collaboration currently serializes one small edit per message. Refuse
     oversized edits instead of silently desynchronizing a shared buffer. */
  if (E.collab_active && (paste_len > 512 || old_len > 512)) {
    free(old_text);
    free(paste);
    render_set_status(&E.render, "Paste is too large for the current collaboration protocol");
    return;
  }

  int old_cx = E.cx, old_cy = E.cy;
  if (E.selection_active) {
    undo_record_replace(&E.undo, pos, old_text, old_len,
                        paste, paste_len, old_cx, old_cy);
    buffer_delete(E.buf, pos, old_len);
    if (old_len) send_collab_op((int)pos, false, old_text, (int)old_len);
  } else {
    undo_record(&E.undo, UNDO_INSERT, pos, paste, paste_len, old_cx, old_cy);
  }
  buffer_insert(E.buf, pos, paste, paste_len);
  send_collab_op((int)pos, true, paste, (int)paste_len);
  offset_to_rowcol(pos + paste_len, &E.cy, &E.cx);
  E.selection_active = false;
  E.modal_visual_mode = false;
  mark_modified();
  E.render.full_redraw = true;
  update_completion_on_edit();
  render_set_status(&E.render, "Pasted %zu bytes", paste_len);
  free(old_text);
  free(paste);
}

static void cmd_delete_selection(void) {
  if (!E.selection_active) return;
  size_t anchor = buffer_get_offset(E.buf, E.anchor_cx, E.anchor_cy);
  size_t cursor = buffer_get_offset(E.buf, E.cx, E.cy);
  size_t start = anchor < cursor ? anchor : cursor;
  size_t end = anchor < cursor ? cursor : anchor;
  char *whole = buffer_get_text(E.buf);
  if (!whole) return;
  size_t whole_len = strlen(whole);
  if (end > whole_len) end = whole_len;
  if (start > end) start = end;
  size_t len = end - start;
  if (len == 0) {
    free(whole);
    E.selection_active = false;
    E.modal_visual_mode = false;
    return;
  }
  if (E.collab_active && len > 512) {
    free(whole);
    render_set_status(&E.render, "Selection is too large for the current collaboration protocol");
    return;
  }
  char *deleted = malloc(len + 1);
  if (!deleted) { free(whole); return; }
  memcpy(deleted, whole + start, len);
  deleted[len] = '\0';
  undo_record(&E.undo, UNDO_DELETE, start, deleted, len, E.cx, E.cy);
  buffer_delete(E.buf, start, len);
  send_collab_op((int)start, false, deleted, (int)len);
  offset_to_rowcol(start, &E.cy, &E.cx);
  E.selection_active = false;
  E.modal_visual_mode = false;
  mark_modified();
  E.render.full_redraw = true;
  update_completion_on_edit();
  render_set_status(&E.render, "Deleted selection");
  free(deleted);
  free(whole);
}

static void modal_yank_line(void) {
  char *line = buffer_get_line(E.buf, E.cy);
  if (!line) return;
  size_t len = strlen(line);
  size_t start = buffer_line_to_offset(E.buf, (size_t)E.cy);
  size_t total = buffer_total_len(E.buf);
  bool has_newline = len == 0 || start + len < total;
  char *copy = malloc(len + (has_newline ? 1 : 0) + 1);
  if (!copy) {
    free(line);
    render_set_status(&E.render, "Yank failed: out of memory");
    return;
  }
  memcpy(copy, line, len);
  if (has_newline) copy[len++] = '\n';
  copy[len] = '\0';
  free(line);
  free(E.modal_register);
  E.modal_register = copy;
  E.modal_register_len = len;
  E.modal_register_linewise = true;
  render_set_status(&E.render, "Yanked line");
}

static void modal_delete_line(void) {
  size_t total = buffer_total_len(E.buf);
  size_t start = buffer_line_to_offset(E.buf, (size_t)E.cy);
  char *line = buffer_get_line(E.buf, E.cy);
  if (!line) return;
  size_t line_len_bytes = strlen(line);
  free(line);

  size_t end = start + line_len_bytes;
  if (end < total) {
    end++; /* consume this line's newline */
  } else if (E.cy > 0 && start > 0) {
    start--; /* deleting the last line also removes its preceding newline */
  }
  if (end <= start) return;
  size_t len = end - start;
  char *deleted = malloc(len + 1);
  if (!deleted) {
    render_set_status(&E.render, "Delete failed: out of memory");
    return;
  }
  buffer_read_range(E.buf, start, deleted, len);
  deleted[len] = '\0';
  int old_cx = E.cx, old_cy = E.cy;
  undo_record(&E.undo, UNDO_DELETE, start, deleted, len, old_cx, old_cy);
  buffer_delete(E.buf, start, len);
  send_collab_op((int)start, false, deleted, (int)len);
  size_t line_count = buffer_line_count(E.buf);
  if ((size_t)E.cy >= line_count && E.cy > 0) E.cy--;
  E.cx = 0;
  clamp_cx(&E.cx, E.cy);
  E.selection_active = false;
  E.modal_visual_mode = false;
  E.render.full_redraw = true;
  mark_modified();
  update_completion_on_edit();
  free(deleted);
}

static void modal_paste_register(bool after_cursor) {
  if (!E.modal_register || E.modal_register_len == 0) {
    render_set_status(&E.render, "Register is empty");
    return;
  }
  size_t pos;
  const char *text = E.modal_register;
  size_t len = E.modal_register_len;
  char *joined = NULL;
  if (E.modal_register_linewise) {
    if (after_cursor) {
      size_t next_line = (size_t)E.cy + 1;
      if (next_line < buffer_line_count(E.buf)) {
        pos = buffer_line_to_offset(E.buf, next_line);
      } else {
        pos = buffer_total_len(E.buf);
        if (pos > 0) {
          char last;
          buffer_read_range(E.buf, pos - 1, &last, 1);
          if (last != '\n') {
            joined = malloc(len + 2);
            if (!joined) return;
            joined[0] = '\n';
            memcpy(joined + 1, text, len);
            len++;
            text = joined;
          }
        }
      }
    } else {
      pos = buffer_line_to_offset(E.buf, (size_t)E.cy);
    }
  } else {
    pos = buffer_get_offset(E.buf, E.cx, E.cy);
    if (after_cursor) {
      char *line = buffer_get_line(E.buf, E.cy);
      size_t line_bytes = line ? strlen(line) : 0;
      if ((size_t)E.cx < line_bytes)
        pos = buffer_get_offset(E.buf,
            (int)utf8_grapheme_next(line, line_bytes, (size_t)E.cx), E.cy);
      free(line);
    }
  }
  int old_cx = E.cx, old_cy = E.cy;
  undo_record(&E.undo, UNDO_INSERT, pos, text, len, old_cx, old_cy);
  buffer_insert(E.buf, pos, text, len);
  send_collab_op((int)pos, true, text, (int)len);
  offset_to_rowcol(pos + len, &E.cy, &E.cx);
  free(joined);
  mark_modified();
  E.render.full_redraw = true;
  update_completion_on_edit();
}

static void modal_open_line(bool below) {
  size_t pos;
  if (below) {
    char *line = buffer_get_line(E.buf, E.cy);
    size_t len = line ? strlen(line) : 0;
    free(line);
    pos = buffer_line_to_offset(E.buf, (size_t)E.cy) + len;
    if (pos < buffer_total_len(E.buf)) pos++;
  } else {
    pos = buffer_line_to_offset(E.buf, (size_t)E.cy);
  }
  static const char newline = '\n';
  undo_record(&E.undo, UNDO_INSERT, pos, &newline, 1, E.cx, E.cy);
  buffer_insert(E.buf, pos, &newline, 1);
  send_collab_op((int)pos, true, &newline, 1);
  offset_to_rowcol(pos, &E.cy, &E.cx);
  E.modal_insert_mode = true;
  E.modal_visual_mode = false;
  E.selection_active = false;
  mark_modified();
  E.render.full_redraw = true;
}

static bool modal_translate_key(int *key) {
  if (!E.cfg.modal_editing) return false;
  if (E.modal_insert_mode) {
    if (*key != KEY_ESC) return false;
    E.modal_insert_mode = false;
    E.modal_visual_mode = false;
    E.selection_active = false;
    render_set_status(&E.render, "NORMAL mode");
    E.render.full_redraw = true;
    return true;
  }

  if (E.modal_pending) {
    char pending = E.modal_pending;
    E.modal_pending = 0;
    if (pending == 'd' && *key == 'd') {
      modal_delete_line();
      return true;
    }
    if (pending == 'y' && *key == 'y') {
      modal_yank_line();
      return true;
    }
    if (pending == 'g' && *key == 'g') {
      E.cy = 0;
      E.cx = 0;
      E.render.full_redraw = true;
      return true;
    }
    if (*key == KEY_ESC) {
      render_set_status(&E.render, "NORMAL mode");
      return true;
    }
    render_set_status(&E.render, "Unknown modal command");
    return true;
  }

  switch (*key) {
    case KEY_ESC:
      E.modal_pending = 0;
      E.modal_visual_mode = false;
      E.selection_active = false;
      E.render.full_redraw = true;
      render_set_status(&E.render, "NORMAL mode");
      return true;
    case 'i':
      E.modal_insert_mode = true;
      E.modal_visual_mode = false;
      E.selection_active = false;
      render_set_status(&E.render, "INSERT mode");
      E.render.full_redraw = true;
      return true;
    case 'a': {
      char *line = buffer_get_line(E.buf, E.cy);
      if (line) {
        size_t len = strlen(line);
        if ((size_t)E.cx < len)
          E.cx = (int)utf8_grapheme_next(line, len, (size_t)E.cx);
        free(line);
      }
      E.modal_insert_mode = true;
      E.modal_visual_mode = false;
      E.selection_active = false;
      render_set_status(&E.render, "INSERT mode");
      E.render.full_redraw = true;
      return true;
    }
    case 'I':
      E.cx = 0;
      E.modal_insert_mode = true;
      E.modal_visual_mode = false;
      E.selection_active = false;
      render_set_status(&E.render, "INSERT mode");
      return true;
    case 'A':
      E.cx = line_len(E.buf, E.cy);
      E.modal_insert_mode = true;
      E.modal_visual_mode = false;
      E.selection_active = false;
      render_set_status(&E.render, "INSERT mode");
      return true;
    case 'v':
      E.modal_visual_mode = !E.modal_visual_mode;
      E.selection_active = E.modal_visual_mode;
      E.anchor_cx = E.cx;
      E.anchor_cy = E.cy;
      render_set_status(&E.render, E.modal_visual_mode ? "VISUAL mode" : "NORMAL mode");
      E.render.full_redraw = true;
      return true;
    case 'h': *key = KEY_ARROW_LEFT; return false;
    case 'j': *key = KEY_ARROW_DOWN; return false;
    case 'k': *key = KEY_ARROW_UP; return false;
    case 'l': *key = KEY_ARROW_RIGHT; return false;
    case 'w': *key = KEY_WORD_RIGHT; return false;
    case 'b': *key = KEY_WORD_LEFT; return false;
    case '0': *key = KEY_HOME; return false;
    case '$': *key = KEY_END; return false;
    case 'G':
      E.cy = (int)buffer_line_count(E.buf) - 1;
      if (E.cy < 0) E.cy = 0;
      E.cx = 0;
      E.render.full_redraw = true;
      return true;
    case 'x':
      if (E.modal_visual_mode && E.selection_active) {
        cmd_delete_selection();
        return true;
      }
      *key = KEY_DELETE;
      return false;
    case 'u': *key = KEY_CTRL_Z; return false;
    case 'y':
      if (E.modal_visual_mode && E.selection_active) {
        cmd_copy_selection(NULL);
        E.selection_active = false;
        E.modal_visual_mode = false;
        E.render.full_redraw = true;
        return true;
      }
      E.modal_pending = 'y';
      render_set_status(&E.render, "y pending");
      return true;
    case 'd':
      if (E.modal_visual_mode && E.selection_active) {
        cmd_delete_selection();
        return true;
      }
      E.modal_pending = 'd';
      render_set_status(&E.render, "d pending");
      return true;
    case 'g':
      E.modal_pending = 'g';
      render_set_status(&E.render, "g pending");
      return true;
    case 'p':
      modal_paste_register(true);
      return true;
    case 'P':
      modal_paste_register(false);
      return true;
    case 'o':
      modal_open_line(true);
      return true;
    case 'O':
      modal_open_line(false);
      return true;
    default: break;
  }

  /* Normal mode never inserts printable text; unsupported commands are safe no-ops. */
  if ((*key >= 32 && *key < 127) || *key >= KEY_UNICODE_BASE) return true;
  return false;
}

/* ── Guild commands ──────────────────────────────────────────── */

static void cmd_toggle_guild(void *ctx) {
  (void)ctx;
  E.guild_panel_visible = !E.guild_panel_visible;
  E.render.full_redraw = true;
  if (E.guild_panel_visible) {
    if (!E.ipc.connected)
      ipc_try_connect(&E.ipc);
    if (E.ipc.connected) {
      const char *json = "{\"type\":\"GUILD_STATUS\"}";
      ipc_send(&E.ipc, json, (int)strlen(json));
    }
    render_set_status(&E.render, "Guild panel — %s",
                      E.ipc.connected ? "connected" : "connecting...");
  } else {
    render_set_status(&E.render, "Guild panel closed");
  }
}

static void cmd_toggle_split(void *ctx) {
  (void)ctx;
  toggle_split_view();
  render_set_status(&E.render, E.split_view
                                 ? "Split view — Ctrl+W changes pane"
                                 : "Split view closed");
}

static void cmd_guild_ping(void *ctx) {
  (void)ctx;
  if (!E.ipc.connected) {
    render_set_status(&E.render, "Not connected to forge-net");
    return;
  }
  char json[512];
  int len = snprintf(
      json, sizeof(json),
      "{\"type\":\"PING\",\"target\":\"all\",\"file\":\"%s\",\"line\":%d}",
      E.filepath ? E.filepath : "", E.cy + 1);
  ipc_send(&E.ipc, json, len);
  render_set_status(&E.render, "Pinged all peers at line %d", E.cy + 1);
}

static void cmd_guild_share(void *ctx) {
  (void)ctx;
  if (!E.ipc.connected) {
    render_set_status(&E.render, "Not connected to forge-net");
    return;
  }
  if (!E.filepath) {
    render_set_status(&E.render, "No file to share");
    return;
  }
  const char *basename = strrchr(E.filepath, '/');
  basename = basename ? basename + 1 : E.filepath;

  FILE *f = fopen(E.filepath, "rb");
  if (!f) {
    render_set_status(&E.render, "Could not read file for sharing");
    return;
  }
  if (fseek(f, 0, SEEK_END) != 0) {
    fclose(f);
    render_set_status(&E.render, "Could not size file for sharing");
    return;
  }
  long file_len = ftell(f);
  if (file_len < 0 || file_len > 700 * 1024) { /* IPC frames are capped at 1MB (+33% base64) */
    fclose(f);
    render_set_status(&E.render, "Share limit is 700KB");
    return;
  }
  rewind(f);

  unsigned char *data = malloc((size_t)file_len);
  if (!data) {
    fclose(f);
    render_set_status(&E.render, "Out of memory sharing file");
    return;
  }
  size_t read_len = fread(data, 1, (size_t)file_len, f);
  fclose(f);
  if (read_len != (size_t)file_len) {
    free(data);
    render_set_status(&E.render, "Could not read file for sharing");
    return;
  }

  char *b64 = base64_encode_bytes(data, read_len);
  free(data);
  if (!b64) {
    render_set_status(&E.render, "Out of memory encoding file");
    return;
  }

  size_t json_cap = strlen(basename) + strlen(b64) + 96;
  char *json = malloc(json_cap);
  if (!json) {
    free(b64);
    render_set_status(&E.render, "Out of memory sharing file");
    return;
  }
  int len =
      snprintf(json, json_cap,
               "{\"type\":\"FILE_SHARE\",\"name\":\"%s\",\"data_b64\":\"%s\"}",
               basename, b64);
  free(b64);
  ipc_send(&E.ipc, json, len);
  free(json);
  render_set_status(&E.render, "Shared: %s", basename);
}

static void cmd_guild_collab(void *ctx) {
  (void)ctx;
  if (!E.ipc.connected) {
    render_set_status(&E.render, "Not connected to forge-net");
    return;
  }
  render_set_status(&E.render, "Collab: use :collab <peer> in palette");
}

/* ── Send a local edit to forge-net when collab is active ──────── */
static void send_collab_op(int pos, bool is_insert, const char *text, int len) {
  if (!E.collab_active || !E.ipc.connected) return;
  /* Build a simple edit message: {pos, is_insert, text} */
  /* Escape text for JSON */
  char escaped[2048] = "";
  int eidx = 0;
  for (int i = 0; i < len && eidx < (int)sizeof(escaped) - 6; i++) {
    char c = text[i];
    if (c == '"' || c == '\\') { escaped[eidx++] = '\\'; escaped[eidx++] = c; }
    else if (c == '\n') { escaped[eidx++] = '\\'; escaped[eidx++] = 'n'; }
    else if (c == '\t') { escaped[eidx++] = '\\'; escaped[eidx++] = 't'; }
    else if (c == '\r') { escaped[eidx++] = '\\'; escaped[eidx++] = 'r'; }
    else escaped[eidx++] = c;
  }
  escaped[eidx] = '\0';

  char op_json[4096];
  int op_len = snprintf(op_json, sizeof(op_json),
      "{\"pos\":%d,\"is_insert\":%s,\"text\":\"%s\"}",
      pos, is_insert ? "true" : "false", escaped);

  char json[8192];
  /* Escape op_json for the outer JSON string */
  char op_escaped[4096] = "";
  int oeidx = 0;
  for (int i = 0; i < op_len && oeidx < (int)sizeof(op_escaped) - 4; i++) {
    char c = op_json[i];
    if (c == '"' || c == '\\') { op_escaped[oeidx++] = '\\'; op_escaped[oeidx++] = c; }
    else op_escaped[oeidx++] = c;
  }
  op_escaped[oeidx] = '\0';

  int jlen = snprintf(json, sizeof(json),
      "{\"type\":\"COLLAB_OP\",\"session_id\":%d,\"op_json\":\"%s\"}",
      E.collab_session_id, op_escaped);
  ipc_send(&E.ipc, json, jlen);
}

/* Worker edits enter through the same buffer, undo, and collaboration path as
   keyboard edits. The IPC poll invokes this on the editor thread. */
static void apply_worker_insert(const char *text, size_t len) {
  if (!text || len == 0 || len > 1024 || !E.buf) return;
  size_t pos = buffer_get_offset(E.buf, E.cx, E.cy);
  buffer_insert(E.buf, pos, text, len);
  undo_record(&E.undo, UNDO_INSERT, pos, text, len, E.cx, E.cy);
  int row, col;
  offset_to_rowcol(pos + len, &row, &col);
  E.cy = row;
  E.cx = col;
  clamp_cx(&E.cx, E.cy);
  mark_modified();
  send_collab_op((int)pos, true, text, (int)len);
  E.render.full_redraw = true;
}

/* ── Guild Layer colon-command dispatcher ──────────────────────── */
static void handle_guild_command(const char *cmd) {
  if (strncmp(cmd, ":trust accept ", 14) == 0) {
    char fingerprint[96] = "";
    if (sscanf(cmd + 14, "%95s", fingerprint) == 1 && E.ipc.connected &&
        ipc_send_kv("TRUST_ACCEPT", "fingerprint", fingerprint, NULL)) {
      render_set_status(&E.render, "Trust approval sent; reconnect to peer");
    } else {
      render_set_status(&E.render, "Usage: :trust accept <full fingerprint>");
    }
    return;
  }

  /* :collab <peer> — start collab session with peer */
  if (strncmp(cmd, ":collab_accept", 14) == 0) {
    if (E.collab_session_id > 0 && E.ipc.connected) {
      char json[256];
      int len = snprintf(json, sizeof(json),
          "{\"type\":\"COLLAB_ACCEPT\",\"session_id\":%d}", E.collab_session_id);
      ipc_send(&E.ipc, json, len);
      if (E.collab_incoming) {
        Buffer *nb = buffer_new(E.collab_incoming, E.collab_incoming_len);
        save_active_buffer();
        int gi = add_buffer(nb, NULL);
        if (gi >= 0) {
          load_buffer(gi);
          if (g_plugin_ctx) g_plugin_ctx->buf = E.buf;
        } else {
          buffer_free(nb);
        }
      }
      E.collab_active = true;
      E.render.full_redraw = true;
      render_set_status(&E.render, "✦ COLLAB — accepted session with %s", E.collab_peer);
    } else {
      render_set_status(&E.render, "No pending collab request");
    }
    return;
  }

  if (strncmp(cmd, ":collab ", 8) == 0) {
    const char *peer = cmd + 8;
    while (*peer == ' ') peer++;
    if (!E.ipc.connected) {
      render_set_status(&E.render, "Not connected to forge-net");
    } else if (*peer) {
      char *text = buffer_get_text(E.buf);
      if (text && strlen(text) < 700 * 1024 &&
          ipc_send_kv("COLLAB_START", "peer", peer, "file",
                      E.filepath ? E.filepath : "", "text", text, NULL)) {
        free(E.collab_snapshot);
        E.collab_snapshot = text;
        render_set_status(&E.render, "Collab request sent to %s", peer);
      } else {
        free(text);
        render_set_status(&E.render,
                          "Collab: buffer too large (700KB) or send failed");
      }
    }
    return;
  }

  if (strncmp(cmd, ":ping", 5) == 0) {
    const char *target = cmd + 5;
    while (*target == ' ') target++;
    if (!*target) target = "all";
    cmd_guild_ping(NULL);
    return;
  }

  if (strcmp(cmd, ":share") == 0) {
    cmd_guild_share(NULL);
    return;
  }

  if (strncmp(cmd, ":grab ", 6) == 0) {
    /* :grab <peer> <file> */
    char peer[64] = "", file[128] = "";
    if (sscanf(cmd + 6, "%63s %127s", peer, file) >= 2 && E.ipc.connected) {
      ipc_send_kv("FILE_GRAB", "from", peer, "name", file, NULL);
      render_set_status(&E.render, "Grabbing %s from %s...", file, peer);
    } else {
      render_set_status(&E.render, "Usage: :grab <peer> <file>");
    }
    return;
  }

  if (strncmp(cmd, ":drop ", 6) == 0) {
    const char *file = cmd + 6;
    while (*file == ' ') file++;
    if (*file && E.ipc.connected) {
      ipc_send_kv("FILE_DROP", "name", file, NULL);
      render_set_status(&E.render, "Dropped: %s", file);
    }
    return;
  }

  if (strncmp(cmd, ":save ", 6) == 0) {
    const char *path = cmd + 6;
    while (*path == ' ') path++;
    if (*path) {
      /* Copy path into the BufferEntry's stable storage to avoid
         dangling pointer after palette input is cleared. */
      BufferEntry *be = &E.buffers[E.active_buf];
      snprintf(be->filepath, sizeof(be->filepath), "%s", path);
      E.filepath = be->filepath;
      cmd_save(NULL);
    } else {
      render_set_status(&E.render, "Usage: :save <path>");
    }
    return;
  }

  if (strncmp(cmd, ":chat ", 6) == 0) {
    const char *text = cmd + 6;
    while (*text == ' ') text++;
    if (*text && E.ipc.connected) {
      ipc_send_kv("CHAT_SEND", "guild", "", "text", text, NULL);
      render_set_status(&E.render, "Chat: %s", text);
    }
    return;
  }

  render_set_status(&E.render, "Unknown guild command: %s", cmd);
}

static void handle_net_message(const char *msg) {
  char type[64];
  if (!json_get_string(msg, "type", type, sizeof(type)))
    return;

  if (strcmp(type, "GUILD_STATUS_RESP") == 0) {
    json_get_string(msg, "guild_name", E.guild_name, sizeof(E.guild_name));
    json_get_string(msg, "my_handle", E.guild_handle, sizeof(E.guild_handle));
    json_get_int(msg, "peer_count", &E.guild_peer_count);

    /* Parse the "peers" array to extract individual handles */
    E.guild_peer_handle_count = 0;
    const char *peers_key = strstr(msg, "\"peers\"");
    if (peers_key) {
      const char *arr = strchr(peers_key, '[');
      if (arr) {
        const char *p = arr + 1;
        while (*p && *p != ']' && E.guild_peer_handle_count < MAX_GUILD_PEERS) {
          /* Find the next object '{' */
          const char *obj = strchr(p, '{');
          if (!obj || obj > strchr(p, ']' ) ) break;
          /* Find closing '}' for this object */
          const char *obj_end = strchr(obj, '}');
          if (!obj_end) break;
          /* Extract "handle" from this object */
          size_t obj_len = (size_t)(obj_end - obj + 1);
          char obj_buf[512];
          if (obj_len < sizeof(obj_buf)) {
            memcpy(obj_buf, obj, obj_len);
            obj_buf[obj_len] = '\0';
            int idx = E.guild_peer_handle_count;
            if (json_get_string(obj_buf, "handle",
                                E.guild_peer_handles[idx],
                                sizeof(E.guild_peer_handles[idx]))) {
              /* Also grab current_file if available */
              if (!json_get_string(obj_buf, "current_file",
                                   E.guild_peer_files[idx],
                                   sizeof(E.guild_peer_files[idx])))
                E.guild_peer_files[idx][0] = '\0';
              E.guild_peer_handle_count++;
            }
          }
          p = obj_end + 1;
        }
      }
    }

    snprintf(E.guild_last_event, sizeof(E.guild_last_event), "%d peer%s online",
             E.guild_peer_count, E.guild_peer_count == 1 ? "" : "s");
    E.render.full_redraw = true;
  } else if (strcmp(type, "CHAT_RECV") == 0 || strcmp(type, "DM_RECV") == 0) {
    char from[64], text[128];
    json_get_string(msg, "from", from, sizeof(from));
    json_get_string(msg, "text", text, sizeof(text));
    snprintf(E.guild_last_event, sizeof(E.guild_last_event), "%s: %s", from,
             text);
    render_set_status(&E.render, "%s", E.guild_last_event);
    E.render.full_redraw = true;
  } else if (strcmp(type, "PING_RECV") == 0) {
    char from[64], file[128];
    int line = 0;
    json_get_string(msg, "from", from, sizeof(from));
    json_get_string(msg, "file", file, sizeof(file));
    json_get_int(msg, "line", &line);
    snprintf(E.guild_last_event, sizeof(E.guild_last_event),
             "Ping from %s: %s:%d", from, file, line);
    render_set_status(&E.render, "%s", E.guild_last_event);
    E.render.full_redraw = true;
  } else if (strcmp(type, "COLLAB_REQUEST") == 0) {
    /* Incoming collab request from a peer */
    char from[64], file[128];
    int session_id = 0;
    json_get_string(msg, "from", from, sizeof(from));
    json_get_string(msg, "file", file, sizeof(file));
    json_get_int(msg, "session_id", &session_id);
    E.collab_session_id = session_id;
    snprintf(E.collab_peer, sizeof(E.collab_peer), "%s", from);
    free(E.collab_incoming);
    E.collab_incoming = malloc(strlen(msg) + 1);
    E.collab_incoming_len = 0;
    if (E.collab_incoming &&
        json_get_string(msg, "initial_text", E.collab_incoming, strlen(msg) + 1))
      E.collab_incoming_len = strlen(E.collab_incoming);
    snprintf(E.guild_last_event, sizeof(E.guild_last_event),
             "Collab request from %s on %s — :collab_accept to join", from, file);
    render_set_status(&E.render, "%s", E.guild_last_event);
    E.render.full_redraw = true;
  } else if (strcmp(type, "COLLAB_ACCEPTED") == 0) {
    /* Our collab request was accepted — activate live editing */
    int session_id = 0;
    char peer[64];
    json_get_int(msg, "session_id", &session_id);
    json_get_string(msg, "peer", peer, sizeof(peer));
    char *cur_text = buffer_get_text(E.buf);
    bool same = E.collab_snapshot && cur_text && strcmp(cur_text, E.collab_snapshot) == 0;
    free(cur_text);
    if (!same) {
      render_set_status(&E.render,
                        "Collab: buffer changed since request — run :collab again");
      E.render.full_redraw = true;
      return;
    }
    E.collab_active = true;
    E.collab_session_id = session_id;
    snprintf(E.collab_peer, sizeof(E.collab_peer), "%s", peer);
    snprintf(E.guild_last_event, sizeof(E.guild_last_event),
             "Collab active with %s (session %d)", peer, session_id);
    render_set_status(&E.render, "✦ COLLAB ACTIVE with %s", peer);
    E.render.full_redraw = true;
  } else if (strcmp(type, "COLLAB_DECLINED") == 0) {
    E.collab_active = false;
    E.collab_session_id = 0;
    E.collab_peer[0] = '\0';
    render_set_status(&E.render, "Collab request declined");
    E.render.full_redraw = true;
  } else if (strcmp(type, "CRDT_REMOTE") == 0) {
    /* Incoming CRDT operation from remote peer — apply to buffer */
    int session_id = 0;
    char op_json[4096];
    json_get_int(msg, "session_id", &session_id);
    if (session_id == E.collab_session_id && E.collab_active) {
      if (json_get_string(msg, "op_json", op_json, sizeof(op_json))) {
        /* Parse the operation: expect {"pos":N,"is_insert":true/false,"text":"..."} */
        int pos = 0;
        char text[1024] = "";
        json_get_int(op_json, "pos", &pos);
        json_get_string(op_json, "text", text, sizeof(text));

        /* Store peer's last known cursor position */
        int peer_row = 0, peer_col = 0;
        offset_to_rowcol((size_t)pos, &peer_row, &peer_col);
        E.collab_peer_cursor_line = peer_row;
        E.collab_peer_cursor_col = peer_col;
        /* Check for "is_insert" (simple string check for "true") */
        bool is_insert = false;
        json_get_bool(op_json, "is_insert", &is_insert);
        if (is_insert && text[0]) {
          buffer_insert(E.buf, (size_t)pos, text, (int)strlen(text));
          /* Adjust cursor if insertion is before our position */
          size_t cur_off = buffer_get_offset(E.buf, E.cx, E.cy);
          if ((size_t)pos <= cur_off) {
            int new_row, new_col;
            offset_to_rowcol(cur_off + strlen(text), &new_row, &new_col);
            E.cy = new_row;
            E.cx = new_col;
          }
        } else if (!is_insert) {
          int del_len = (int)strlen(text);
          if (del_len == 0) del_len = 1;
          size_t cur_off = buffer_get_offset(E.buf, E.cx, E.cy);
          buffer_delete(E.buf, (size_t)pos, del_len);
          /* Adjust cursor if deletion is before our position */
          if ((size_t)pos < cur_off) {
            size_t shift = (size_t)del_len;
            if (shift > cur_off - (size_t)pos) shift = cur_off - (size_t)pos;
            int new_row, new_col;
            offset_to_rowcol(cur_off - shift, &new_row, &new_col);
            E.cy = new_row;
            E.cx = new_col;
          }
        }
        mark_modified();
        E.render.full_redraw = true;
        render_set_status(&E.render, "✦ COLLAB — remote edit from %s", E.collab_peer);
      }

      /* Populate extra cursor arrays from remote peer cursor */
      int cursor_row = -1, cursor_col = -1;
      if (json_get_int(msg, "cursor_row", &cursor_row) &&
          json_get_int(msg, "cursor_col", &cursor_col)) {
        /* Find or allocate a slot for this peer (use peer index 0 for now) */
        int peer_idx = 0; /* single-peer collab: always slot 0 */
        if (peer_idx < 16) {
          E.render.extra_cx[peer_idx] = cursor_col;
          E.render.extra_cy[peer_idx] = cursor_row;
          if (peer_idx >= E.render.extra_cursor_count)
            E.render.extra_cursor_count = peer_idx + 1;
        }
      }
    }
  } else if (strcmp(type, "FILE_RECEIVED") == 0) {
    char from[64] = "", name[128] = "";
    int size = 0;
    json_get_string(msg, "from", from, sizeof(from));
    json_get_string(msg, "name", name, sizeof(name));
    json_get_int(msg, "size", &size);
    size_t mlen = strlen(msg);
    char *b64 = malloc(mlen + 1);
    if (b64 && json_get_string(msg, "data_b64", b64, mlen + 1) && b64[0]) {
      size_t dlen = 0;
      unsigned char *dec = base64_decode_bytes(b64, &dlen);
      if (dec) {
        /* Straight into a scratch buffer: no temp file, no stack array. */
        Buffer *grabbed = buffer_new((const char *)dec, dlen);
        save_active_buffer();
        int gi = add_buffer(grabbed, NULL);
        if (gi >= 0) {
          load_buffer(gi);
          if (g_plugin_ctx) g_plugin_ctx->buf = E.buf;
          E.modified = false;
          render_set_status(&E.render, "Grabbed: %s from %s (%zu bytes)", name,
                            from, dlen);
        } else {
          buffer_free(grabbed);
          render_set_status(&E.render, "Too many open buffers to open %s", name);
        }
        free(dec);
      }
    } else {
      snprintf(E.guild_last_event, sizeof(E.guild_last_event),
               "File from %s: %s (%d bytes)", from, name, size);
      render_set_status(&E.render, "%s", E.guild_last_event);
    }
    free(b64);
    E.render.full_redraw = true;
  } else if (strcmp(type, "INVITE_CREATED") == 0) {
    char fp[128];
    json_get_string(msg, "fingerprint", fp, sizeof(fp));
    snprintf(E.guild_last_event, sizeof(E.guild_last_event),
             "Invite created; fingerprint %s", fp);
    render_set_status(&E.render, "%s", E.guild_last_event);
  } else if (strcmp(type, "TRUST_WARNING") == 0) {
    char handle[64] = "peer", expected[96] = "", received[96] = "";
    json_get_string(msg, "handle", handle, sizeof(handle));
    json_get_string(msg, "expected", expected, sizeof(expected));
    json_get_string(msg, "received", received, sizeof(received));
    if (expected[0]) {
      snprintf(E.guild_last_event, sizeof(E.guild_last_event),
               "KEY CHANGE for %s: expected %.40s got %.40s", handle,
               expected, received);
      render_set_status(&E.render, "forge-net: %s", E.guild_last_event);
    } else {
      snprintf(E.guild_last_event, sizeof(E.guild_last_event),
               "Untrusted %s; fingerprint %.47s; verify then :trust accept %.47s",
               handle, received, received);
      render_set_status(&E.render, "%s", E.guild_last_event);
    }
    E.render.full_redraw = true;
  } else if (strcmp(type, "TRUST_ACCEPTED") == 0) {
    char handle[64] = "peer";
    json_get_string(msg, "handle", handle, sizeof(handle));
    render_set_status(&E.render, "Trusted peer %s", handle);
    E.render.full_redraw = true;
  } else if (strcmp(type, "ERROR") == 0) {
    char text[192];
    json_get_string(msg, "message", text, sizeof(text));
    snprintf(E.guild_last_event, sizeof(E.guild_last_event), "%s", text);
    render_set_status(&E.render, "forge-net: %s", text);
    E.render.full_redraw = true;
  }
}

/* ── Guild panel rendering ───────────────────────────────────── */

static void render_guild_panel(void) {
  if (!E.guild_panel_visible)
    return;

  ForgeTheme *t = E.render.theme;
  if (!t)
    return;

  int panel_width = 35;
  int panel_x = E.render.viewport_col + E.render.width - panel_width;
  if (E.render.width < panel_width + GUTTER_WIDTH)
    return;

  int panel_height = E.render.height - 1;
  char buf[8192];
  int blen = 0;

  /* Panel background */
  for (int y = 0; y < panel_height && blen < (int)sizeof(buf) - 256; y++) {
    blen += snprintf(buf + blen, sizeof(buf) - blen,
                     "\x1b[%d;%dH\x1b[48;2;%u;%u;%um", y + 1, panel_x,
                     t->gutter_bg.r, t->gutter_bg.g, t->gutter_bg.b);
    for (int x = 0; x < panel_width && blen < (int)sizeof(buf) - 4; x++)
      buf[blen++] = ' ';
  }

  const char *guild_name = E.guild_name[0] ? E.guild_name : E.cfg.guild_name;
  const char *handle = E.guild_handle[0] ? E.guild_handle : E.cfg.guild_handle;

  /* Header */
  blen += snprintf(buf + blen, sizeof(buf) - blen,
                   "\x1b[1;%dH\x1b[38;2;%u;%u;%um\x1b[1m GUILD: %.20s\x1b[0m",
                   panel_x, t->accent.r, t->accent.g, t->accent.b,
                   guild_name[0] ? guild_name : "local");

  /* Connection status */
  blen += snprintf(buf + blen, sizeof(buf) - blen,
                   "\x1b[2;%dH\x1b[48;2;%u;%u;%um\x1b[38;2;%u;%u;%um %s",
                   panel_x, t->gutter_bg.r, t->gutter_bg.g, t->gutter_bg.b,
                   t->gutter_fg.r, t->gutter_fg.g, t->gutter_fg.b,
                   E.ipc.connected ? "● Connected" : "○ Disconnected");

  blen += snprintf(
      buf + blen, sizeof(buf) - blen,
      "\x1b[3;%dH\x1b[48;2;%u;%u;%um\x1b[38;2;%u;%u;%um @%.18s  %d online",
      panel_x, t->gutter_bg.r, t->gutter_bg.g, t->gutter_bg.b, t->gutter_fg.r,
      t->gutter_fg.g, t->gutter_fg.b, handle[0] ? handle : "anon",
      E.guild_peer_count);

  /* Divider */
  blen +=
      snprintf(buf + blen, sizeof(buf) - blen, "\x1b[4;%dH\x1b[38;2;%u;%u;%um",
               panel_x, t->gutter_fg.r, t->gutter_fg.g, t->gutter_fg.b);
  for (int i = 0; i < panel_width && blen < (int)sizeof(buf) - 8; i++)
    blen += snprintf(buf + blen, sizeof(buf) - blen, "─");

  /* Peers section */
  blen += snprintf(buf + blen, sizeof(buf) - blen,
                   "\x1b[5;%dH\x1b[38;2;%u;%u;%um\x1b[1m Peers\x1b[0m", panel_x,
                   t->statusbar_fg.r, t->statusbar_fg.g, t->statusbar_fg.b);

  if (E.guild_peer_handle_count > 0 && E.ipc.connected) {
    /* Show individual peer handles */
    int max_show = E.guild_peer_handle_count;
    if (max_show > 8) max_show = 8; /* cap to keep panel tidy */
    for (int i = 0; i < max_show && blen < (int)sizeof(buf) - 256; i++) {
      const char *file = E.guild_peer_files[i];
      const char *basename = "";
      if (file[0]) {
        basename = strrchr(file, '/');
        basename = basename ? basename + 1 : file;
      }
      blen += snprintf(buf + blen, sizeof(buf) - blen,
                       "\x1b[%d;%dH\x1b[48;2;%u;%u;%um\x1b[38;2;%u;%u;%um"
                       "  ● @%.16s",
                       6 + i, panel_x,
                       t->gutter_bg.r, t->gutter_bg.g, t->gutter_bg.b,
                       t->fg.r, t->fg.g, t->fg.b,
                       E.guild_peer_handles[i]);
      if (basename[0]) {
        blen += snprintf(buf + blen, sizeof(buf) - blen,
                         "\x1b[38;2;%u;%u;%um %.12s",
                         t->comment.r, t->comment.g, t->comment.b,
                         basename);
      }
    }
    if (E.guild_peer_handle_count > max_show) {
      blen += snprintf(buf + blen, sizeof(buf) - blen,
                       "\x1b[%d;%dH\x1b[48;2;%u;%u;%um\x1b[38;2;%u;%u;%um"
                       "  … +%d more",
                       6 + max_show, panel_x,
                       t->gutter_bg.r, t->gutter_bg.g, t->gutter_bg.b,
                       t->comment.r, t->comment.g, t->comment.b,
                       E.guild_peer_handle_count - max_show);
    }
  } else {
    blen += snprintf(buf + blen, sizeof(buf) - blen,
                     "\x1b[6;%dH\x1b[48;2;%u;%u;%um\x1b[38;2;%u;%u;%um  %s",
                     panel_x, t->gutter_bg.r, t->gutter_bg.g, t->gutter_bg.b,
                     t->comment.r, t->comment.g, t->comment.b,
                     E.ipc.connected ? "No peers online"
                                     : "Waiting for forge-net...");
  }

  blen +=
      snprintf(buf + blen, sizeof(buf) - blen,
               "\x1b[8;%dH\x1b[38;2;%u;%u;%um\x1b[1m Activity\x1b[0m", panel_x,
               t->statusbar_fg.r, t->statusbar_fg.g, t->statusbar_fg.b);
  blen += snprintf(buf + blen, sizeof(buf) - blen,
                   "\x1b[9;%dH\x1b[48;2;%u;%u;%um\x1b[38;2;%u;%u;%um  %.30s",
                   panel_x, t->gutter_bg.r, t->gutter_bg.g, t->gutter_bg.b,
                   t->comment.r, t->comment.g, t->comment.b,
                   E.guild_last_event[0] ? E.guild_last_event
                                         : "No network events yet");

  /* Commands help */
  int hr = panel_height - 4;
  blen += snprintf(buf + blen, sizeof(buf) - blen,
                   "\x1b[%d;%dH\x1b[48;2;%u;%u;%um\x1b[38;2;%u;%u;%um", hr,
                   panel_x, t->gutter_bg.r, t->gutter_bg.g, t->gutter_bg.b,
                   t->gutter_fg.r, t->gutter_fg.g, t->gutter_fg.b);
  for (int i = 0; i < panel_width && blen < (int)sizeof(buf) - 8; i++)
    blen += snprintf(buf + blen, sizeof(buf) - blen, "─");

  blen += snprintf(buf + blen, sizeof(buf) - blen,
                   "\x1b[%d;%dH\x1b[38;2;%u;%u;%um :ping  :share  :collab",
                   hr + 1, panel_x, t->comment.r, t->comment.g, t->comment.b);
  blen += snprintf(buf + blen, sizeof(buf) - blen,
                   "\x1b[%d;%dH :grab  :drop   :chat", hr + 2, panel_x);
  blen += snprintf(buf + blen, sizeof(buf) - blen,
                   "\x1b[%d;%dH Ctrl+G to close", hr + 3, panel_x);

  blen += snprintf(buf + blen, sizeof(buf) - blen, "\x1b[0m");
  if (blen > 0)
    (void)write(STDOUT_FILENO, buf, blen);
}

/* ── Find References panel ───────────────────────────────────── */

static char *get_file_line(const char *path, int line_idx) {
  /* 1. Check if already open in a buffer */
  for (int i = 0; i < E.buffer_count; i++) {
    if (E.buffers[i].filepath[0]) {
      char abs_existing[1024];
      if (realpath(E.buffers[i].filepath, abs_existing) && strcmp(abs_existing, path) == 0) {
        return buffer_get_line(E.buffers[i].buf, line_idx);
      }
    }
  }

  /* 2. Read from disk */
  FILE *f = fopen(path, "r");
  if (!f) return NULL;

  char *line = NULL;
  size_t len = 0;
  ssize_t read_bytes;
  int current = 0;

  while ((read_bytes = getline(&line, &len, f)) != -1) {
    if (current == line_idx) {
      /* Remove trailing newline characters */
      while (read_bytes > 0 && (line[read_bytes - 1] == '\n' || line[read_bytes - 1] == '\r')) {
        line[read_bytes - 1] = '\0';
        read_bytes--;
      }
      fclose(f);
      return line;
    }
    current++;
  }

  free(line);
  fclose(f);
  return NULL;
}

static void render_references_panel(void) {
  if (!E.refs_panel_visible || !E.lsp || E.lsp->references.count <= 0) return;

  ForgeTheme *t = E.render.theme;
  if (!t) return;

  int panel_row = E.render.height - REFS_PANEL_HEIGHT;
  int width = E.render.width;
  int total_refs = E.lsp->references.count;
  int visible_rows = REFS_PANEL_HEIGHT - 1; // 7 rows

  // Determine git workspace root dynamically once
  char git_workspace[1024] = {0};
  bool has_git_workspace = false;
  if (E.filepath) {
    char abs_path[1024];
    if (realpath(E.filepath, abs_path)) {
      char dir[1024];
      strcpy(dir, abs_path);
      while (1) {
        char *parent = dirname(dir);
        if (!parent) break;
        char git_path[1024];
        snprintf(git_path, sizeof(git_path), "%s/.git", parent);
        if (access(git_path, F_OK) == 0) {
          strncpy(git_workspace, parent, sizeof(git_workspace) - 1);
          has_git_workspace = true;
          break;
        }
        if (strcmp(parent, "/") == 0 || strcmp(parent, ".") == 0) {
          break;
        }
        memmove(dir, parent, strlen(parent) + 1);
      }
    }
  }

  // Scroll logic
  static int refs_scroll = 0;
  if (E.refs_selected_idx < refs_scroll) {
    refs_scroll = E.refs_selected_idx;
  }
  if (E.refs_selected_idx >= refs_scroll + visible_rows) {
    refs_scroll = E.refs_selected_idx - visible_rows + 1;
  }
  if (refs_scroll < 0) refs_scroll = 0;
  if (refs_scroll > total_refs - visible_rows) refs_scroll = total_refs - visible_rows;
  if (refs_scroll < 0) refs_scroll = 0;

  // Render header
  char header_buf[256];
  snprintf(header_buf, sizeof(header_buf), "── References (%d of %d) ──", E.refs_selected_idx + 1, total_refs);
  int header_len = (int)strlen(header_buf);

  // Buffer writing for fast UI update
  char buf[8192];
  int blen = 0;
#define RPRINTF(...) blen += snprintf(buf + blen, sizeof(buf) - blen, __VA_ARGS__)

  RPRINTF("\x1b[s"); // Save cursor position
  RPRINTF("\x1b[%d;%dH", panel_row, E.render.viewport_col + 1);
  RPRINTF("\x1b[38;2;%u;%u;%um\x1b[48;2;%u;%u;%um\x1b[1m", t->accent.r, t->accent.g, t->accent.b, t->gutter_bg.r, t->gutter_bg.g, t->gutter_bg.b);
  RPRINTF("%s", header_buf);
  for (int x = header_len; x < width; x++) {
    RPRINTF("─");
  }
  RPRINTF("\x1b[0m");

  // Render references
  for (int r = 0; r < visible_rows; r++) {
    int ref_idx = refs_scroll + r;
    int screen_row = panel_row + 1 + r;
    RPRINTF("\x1b[%d;%dH", screen_row, E.render.viewport_col + 1);

    if (ref_idx < total_refs) {
      LSPReferenceLocation *loc = &E.lsp->references.locations[ref_idx];
      bool is_selected = (ref_idx == E.refs_selected_idx);

      const char *path = loc->uri;
      if (strncmp(path, "file://", 7) == 0) {
        path += 7;
      }
      const char *display_path = path;
      bool matched = false;
      if (has_git_workspace) {
        int ws_len = (int)strlen(git_workspace);
        if (strncmp(path, git_workspace, ws_len) == 0) {
          display_path = path + ws_len;
          if (display_path[0] == '/') display_path++;
          matched = true;
        }
      }
      if (!matched && E.filepath) {
        int i = 0;
        while (E.filepath[i] && path[i] && E.filepath[i] == path[i]) {
          i++;
        }
        if (i > 0) {
          int last_slash_idx = -1;
          for (int j = i - 1; j >= 0; j--) {
            if (E.filepath[j] == '/') {
              last_slash_idx = j;
              break;
            }
          }
          if (last_slash_idx >= 0) {
            display_path = path + last_slash_idx + 1;
            matched = true;
          }
        }
      }
      if (!matched) {
        const char *base = strrchr(path, '/');
        if (base) display_path = base + 1;
      }

      char *line_text = get_file_line(path, loc->line);
      char row_content[512];
      if (line_text) {
        char *trimmed = line_text;
        while (*trimmed == ' ' || *trimmed == '\t') trimmed++;
        size_t line_bytes = strlen(line_text);
        size_t byte_col = utf8_byte_from_utf16_col(line_text, line_bytes,
                                                    (size_t)(loc->col < 0 ? 0 : loc->col));
        int display_col = (int)utf8_display_col(line_text, line_bytes, byte_col) + 1;
        snprintf(row_content, sizeof(row_content), " %s:%d:%d │ %s", display_path, loc->line + 1, display_col, trimmed);
        free(line_text);
      } else {
        snprintf(row_content, sizeof(row_content), " %s:%d:%d", display_path, loc->line + 1, loc->col + 1);
      }

      if (is_selected) {
        RPRINTF("\x1b[38;2;%u;%u;%um\x1b[48;2;%u;%u;%um\x1b[1m", t->bg.r, t->bg.g, t->bg.b, t->accent.r, t->accent.g, t->accent.b);
      } else {
        RPRINTF("\x1b[38;2;%u;%u;%um\x1b[48;2;%u;%u;%um", t->fg.r, t->fg.g, t->fg.b, t->bg.r, t->bg.g, t->bg.b);
      }

      int print_len = (int)strlen(row_content);
      if (print_len > width) print_len = width;
      RPRINTF("%.*s", print_len, row_content);
      for (int x = print_len; x < width; x++) {
        RPRINTF(" ");
      }
      RPRINTF("\x1b[0m");
    } else {
      RPRINTF("\x1b[48;2;%u;%u;%um", t->bg.r, t->bg.g, t->bg.b);
      for (int x = 0; x < width; x++) {
        RPRINTF(" ");
      }
      RPRINTF("\x1b[0m");
    }
  }

  RPRINTF("\x1b[u"); // Restore cursor position
#undef RPRINTF

  if (blen > 0) {
    (void)write(STDOUT_FILENO, buf, blen);
  }
}

/* ── Hover rendering ────────────────────────────────────────── */

static void render_hover(void) {
  if (!E.show_hover || E.hover_text[0] == '\0')
    return;

  char buf[8192];
  int blen = 0;
#define HPRINTF(...)                                                           \
  blen += snprintf(buf + blen, sizeof(buf) - blen, __VA_ARGS__)

  HPRINTF("\x1b[s"); /* Save cursor */

  int popup_width = 60;
  int text_len = (int)strlen(E.hover_text);

  /* Count lines in hover text */
  int line_count = 1;
  for (int i = 0; i < text_len; i++)
    if (E.hover_text[i] == '\n')
      line_count++;
  if (line_count > 15)
    line_count = 15;

  int popup_height = line_count + 2; /* borders */

  /* Position: above cursor if possible */
  int screen_row = E.cy - E.render.scroll_row + 1;
  int screen_col = E.cx - E.render.scroll_col + GUTTER_WIDTH + 2;
  int popup_row = screen_row - popup_height;
  if (popup_row < 1)
    popup_row = screen_row + 1;
  if (popup_row + popup_height > E.render.height)
    popup_row = 1;

  if (screen_col + popup_width > E.render.width)
    screen_col = E.render.width - popup_width - 1;
  if (screen_col < 1)
    screen_col = 1;
  screen_col += E.render.viewport_col;

  ThemeColor bg, fg, border;
  if (E.render.theme) {
    bg = E.render.theme->statusbar_bg;
    fg = E.render.theme->fg;
    border = E.render.theme->accent;
  } else {
    bg = (ThemeColor){40, 40, 40};
    fg = (ThemeColor){200, 200, 200};
    border = (ThemeColor){100, 150, 255};
  }

  /* Top border */
  HPRINTF("\x1b[%d;%dH\x1b[38;2;%u;%u;%um\x1b[48;2;%u;%u;%um", popup_row,
          screen_col, border.r, border.g, border.b, bg.r, bg.g, bg.b);
  HPRINTF("╭");
  for (int i = 0; i < popup_width - 2; i++)
    HPRINTF("─");
  HPRINTF("╮");

  /* Content lines */
  int src_pos = 0;
  for (int y = 0; y < line_count && y < 15; y++) {
    HPRINTF("\x1b[%d;%dH\x1b[38;2;%u;%u;%um\x1b[48;2;%u;%u;%um│ ",
            popup_row + 1 + y, screen_col, border.r, border.g, border.b, bg.r,
            bg.g, bg.b);

    HPRINTF("\x1b[38;2;%u;%u;%um", fg.r, fg.g, fg.b);

    int chars_written = 0;
    int content_width = popup_width - 4;
    while (src_pos < text_len && E.hover_text[src_pos] != '\n' &&
           chars_written < content_width) {
      if (E.hover_text[src_pos] >= 32)
        HPRINTF("%c", E.hover_text[src_pos]);
      else
        HPRINTF(" ");
      chars_written++;
      src_pos++;
    }
    if (src_pos < text_len && E.hover_text[src_pos] == '\n')
      src_pos++;

    for (int j = chars_written; j < content_width; j++)
      HPRINTF(" ");

    HPRINTF("\x1b[38;2;%u;%u;%um │", border.r, border.g, border.b);
  }

  /* Bottom border */
  HPRINTF("\x1b[%d;%dH\x1b[38;2;%u;%u;%um\x1b[48;2;%u;%u;%um",
          popup_row + 1 + line_count, screen_col, border.r, border.g, border.b,
          bg.r, bg.g, bg.b);
  HPRINTF("╰");
  for (int i = 0; i < popup_width - 2; i++)
    HPRINTF("─");
  HPRINTF("╯");

  HPRINTF("\x1b[0m\x1b[u"); /* Reset + restore cursor */
#undef HPRINTF

  (void)write(STDOUT_FILENO, buf, blen);
}

/* ── LSP helpers ────────────────────────────────────────────── */

static void lsp_update_diagnostics(void) {
  if (!E.lsp || !E.lsp->diagnostics_ready)
    return;

  render_clear_diagnostics(&E.render);
  for (int i = 0; i < E.lsp->diagnostic_count; i++) {
    LSPDiagnostic *d = &E.lsp->diagnostics[i];
    int severity;
    switch (d->severity) {
    case LSP_DIAG_ERROR:
      severity = DIAG_ERROR;
      break;
    case LSP_DIAG_WARNING:
      severity = DIAG_WARNING;
      break;
    case LSP_DIAG_INFO:
      severity = DIAG_INFO;
      break;
    default:
      severity = DIAG_HINT;
      break;
    }
    render_add_diagnostic(&E.render, d->start_line, severity, d->message);
  }
  E.lsp->diagnostics_ready = false;
  E.render.full_redraw = true;
}

/* ── Welcome screen ──────────────────────────────────────────── */
static void render_welcome_screen(void) {
  if (E.filepath) return; /* only show when no file is open */
  if (E.modified) return; /* user started typing */

  ForgeTheme *t = E.render.theme;
  if (!t) return;

  int w = E.render.width;
  int h = E.render.height;

  /* ASCII art & shortcuts to render */
  static const char *lines[] = {
    "",
    "⚒  F O R G E",
    "",
    "A terminal text editor for the guild.",
    "",
    "───────────────────────────────────",
    "",
    "   Ctrl+P   Command Palette",
    "   Ctrl+S   Save File",
    "   Ctrl+F   Find / Search",
    "   Ctrl+G   Guild Panel",
    "   Ctrl+T   Git Timeline",
    "   Ctrl+B   Git Blame",
    "   Ctrl+Z   Undo",
    "   Ctrl+Q   Quit",
    "",
    "   :collab <peer>   Start collab",
    "   :chat <text>     Send message",
    "",
    "───────────────────────────────────",
    "",
    NULL
  };

  /* Count lines */
  int line_count = 0;
  while (lines[line_count]) line_count++;

  /* Center vertically */
  int start_row = (h - line_count) / 2;
  if (start_row < 2) start_row = 2;

  char buf[8192];
  int blen = 0;
#define WPRINTF(...) blen += snprintf(buf + blen, sizeof(buf) - blen, __VA_ARGS__)

  for (int i = 0; i < line_count && blen < (int)sizeof(buf) - 256; i++) {
    const char *text = lines[i];
    int text_len = (int)strlen(text);

    /* Center horizontally (approximate — GUTTER_WIDTH offset) */
    int pad_left = (w - text_len) / 2;
    if (pad_left < GUTTER_WIDTH + 2) pad_left = GUTTER_WIDTH + 2;

    WPRINTF("\x1b[%d;%dH", start_row + i,
            pad_left + E.render.viewport_col);

    /* Color: title in accent+bold, shortcuts in fg, separators dim */
    if (i == 1) {
      /* Title line */
      WPRINTF("\x1b[38;2;%u;%u;%um\x1b[1m%s\x1b[0m",
              t->accent.r, t->accent.g, t->accent.b, text);
    } else if (i == 3) {
      /* Subtitle */
      WPRINTF("\x1b[38;2;%u;%u;%um%s\x1b[0m",
              t->comment.r, t->comment.g, t->comment.b, text);
    } else if (i == 5 || i == 19) {
      /* Separators */
      WPRINTF("\x1b[38;2;%u;%u;%um%s\x1b[0m",
              t->gutter_fg.r, t->gutter_fg.g, t->gutter_fg.b, text);
    } else if (text_len > 0 && (text[3] == 'C' || text[3] == ':')) {
      /* Shortcut lines: highlight the key combo */
      /* Find the double-space separator between key and description */
      const char *sep = strstr(text + 3, "   ");
      if (sep) {
        int key_len = (int)(sep - text);
        WPRINTF("\x1b[38;2;%u;%u;%um\x1b[1m",
                t->statusbar_accent.r, t->statusbar_accent.g, t->statusbar_accent.b);
        for (int j = 0; j < key_len; j++) WPRINTF("%c", text[j]);
        WPRINTF("\x1b[0m\x1b[38;2;%u;%u;%um%s\x1b[0m",
                t->fg.r, t->fg.g, t->fg.b, sep);
      } else {
        WPRINTF("\x1b[38;2;%u;%u;%um%s\x1b[0m",
                t->fg.r, t->fg.g, t->fg.b, text);
      }
    }
  }

#undef WPRINTF

  if (blen > 0)
    (void)write(STDOUT_FILENO, buf, blen);
}

typedef struct {
    int cx, cy;
    size_t offset;
    int id; /* 0 for primary, 1..N for extras */
} TempCursor;

static void multi_cursor_insert(const char *text, int len) {
    int total = E.extra_cursor_count + 1;
    TempCursor tcs[17];
    tcs[0].cx = E.cx;
    tcs[0].cy = E.cy;
    tcs[0].offset = buffer_get_offset(E.buf, E.cx, E.cy);
    tcs[0].id = 0;
    for (int i = 0; i < E.extra_cursor_count; i++) {
        tcs[i+1].cx = E.extra_cx[i];
        tcs[i+1].cy = E.extra_cy[i];
        tcs[i+1].offset = buffer_get_offset(E.buf, E.extra_cx[i], E.extra_cy[i]);
        tcs[i+1].id = i + 1;
    }
    
    /* Sort by offset ascending */
    for (int i = 0; i < total - 1; i++) {
        for (int j = 0; j < total - i - 1; j++) {
            if (tcs[j].offset > tcs[j+1].offset) {
                TempCursor tmp = tcs[j];
                tcs[j] = tcs[j+1];
                tcs[j+1] = tmp;
            }
        }
    }
    
    /* Keep track of final offsets */
    size_t final_offsets[17];
    for (int i = 0; i < total; i++) {
        final_offsets[i] = tcs[i].offset;
    }
    
    /* Apply edits in reverse order */
    for (int k = total - 1; k >= 0; k--) {
        size_t pos = tcs[k].offset;
        buffer_insert(E.buf, pos, text, len);
        undo_record(&E.undo, UNDO_INSERT, pos, text, len, tcs[k].cx, tcs[k].cy);
        send_collab_op((int)pos, true, text, len);
        
        final_offsets[k] += len;
        for (int m = k + 1; m < total; m++) {
            final_offsets[m] += len;
        }
    }
    
    /* Update cursor coordinates */
    for (int i = 0; i < total; i++) {
        int r_row, r_col;
        offset_to_rowcol(final_offsets[i], &r_row, &r_col);
        if (tcs[i].id == 0) {
            E.cy = r_row;
            E.cx = r_col;
        } else {
            int idx = tcs[i].id - 1;
            E.extra_cy[idx] = r_row;
            E.extra_cx[idx] = r_col;
        }
    }
    mark_modified();
}

static void multi_cursor_backspace(void) {
    int total = E.extra_cursor_count + 1;
    TempCursor tcs[17];
    tcs[0].cx = E.cx;
    tcs[0].cy = E.cy;
    tcs[0].offset = buffer_get_offset(E.buf, E.cx, E.cy);
    tcs[0].id = 0;
    for (int i = 0; i < E.extra_cursor_count; i++) {
        tcs[i+1].cx = E.extra_cx[i];
        tcs[i+1].cy = E.extra_cy[i];
        tcs[i+1].offset = buffer_get_offset(E.buf, E.extra_cx[i], E.extra_cy[i]);
        tcs[i+1].id = i + 1;
    }
    
    /* Sort by offset ascending */
    for (int i = 0; i < total - 1; i++) {
        for (int j = 0; j < total - i - 1; j++) {
            if (tcs[j].offset > tcs[j+1].offset) {
                TempCursor tmp = tcs[j];
                tcs[j] = tcs[j+1];
                tcs[j+1] = tmp;
            }
        }
    }
    
    /* Keep track of final offsets */
    size_t final_offsets[17];
    for (int i = 0; i < total; i++) {
        final_offsets[i] = tcs[i].offset;
    }
    
    /* Apply edits in reverse order */
    for (int k = total - 1; k >= 0; k--) {
        size_t pos = tcs[k].offset;
        if (pos > 0) {
            char deleted_text[4];
            size_t deleted_len = 1;
            size_t delete_pos = pos - 1;
            if (tcs[k].cx > 0) {
                char *ln = buffer_get_line(E.buf, tcs[k].cy);
                size_t len = ln ? strlen(ln) : 0;
                size_t prev = ln ? utf8_grapheme_prev(ln, len, (size_t)tcs[k].cx) : (size_t)tcs[k].cx - 1;
                deleted_len = (size_t)tcs[k].cx - prev;
                delete_pos = pos - deleted_len;
                if (ln && deleted_len <= sizeof(deleted_text))
                    memcpy(deleted_text, ln + prev, deleted_len);
                else { deleted_len = 1; deleted_text[0] = '\0'; }
                free(ln);
            } else {
                deleted_text[0] = '\n';
            }
            
            buffer_delete(E.buf, delete_pos, deleted_len);
            
            if (!undo_try_merge(&E.undo, UNDO_DELETE, delete_pos, deleted_text, deleted_len, tcs[k].cx, tcs[k].cy)) {
                undo_record(&E.undo, UNDO_DELETE, delete_pos, deleted_text, deleted_len, tcs[k].cx, tcs[k].cy);
            }
            send_collab_op((int)delete_pos, false, deleted_text, deleted_len);
            
            final_offsets[k] -= deleted_len;
            for (int m = k + 1; m < total; m++) {
                final_offsets[m] -= deleted_len;
            }
        }
    }
    
    /* Update cursor coordinates */
    for (int i = 0; i < total; i++) {
        int r_row, r_col;
        offset_to_rowcol(final_offsets[i], &r_row, &r_col);
        if (tcs[i].id == 0) {
            E.cy = r_row;
            E.cx = r_col;
        } else {
            int idx = tcs[i].id - 1;
            E.extra_cy[idx] = r_row;
            E.extra_cx[idx] = r_col;
        }
    }
    mark_modified();
}

static void multi_cursor_delete(void) {
    int total = E.extra_cursor_count + 1;
    TempCursor tcs[17];
    tcs[0].cx = E.cx;
    tcs[0].cy = E.cy;
    tcs[0].offset = buffer_get_offset(E.buf, E.cx, E.cy);
    tcs[0].id = 0;
    for (int i = 0; i < E.extra_cursor_count; i++) {
        tcs[i+1].cx = E.extra_cx[i];
        tcs[i+1].cy = E.extra_cy[i];
        tcs[i+1].offset = buffer_get_offset(E.buf, E.extra_cx[i], E.extra_cy[i]);
        tcs[i+1].id = i + 1;
    }
    
    /* Sort by offset ascending */
    for (int i = 0; i < total - 1; i++) {
        for (int j = 0; j < total - i - 1; j++) {
            if (tcs[j].offset > tcs[j+1].offset) {
                TempCursor tmp = tcs[j];
                tcs[j] = tcs[j+1];
                tcs[j+1] = tmp;
            }
        }
    }
    
    /* Keep track of final offsets */
    size_t final_offsets[17];
    for (int i = 0; i < total; i++) {
        final_offsets[i] = tcs[i].offset;
    }
    
    /* Apply edits in reverse order */
    for (int k = total - 1; k >= 0; k--) {
        size_t pos = tcs[k].offset;
        size_t tlen = buffer_total_len(E.buf);
        if (pos < tlen) {
            char deleted_text[4];
            size_t deleted_len = 1;
            char *ln = buffer_get_line(E.buf, tcs[k].cy);
            int ll = ln ? (int)strlen(ln) : 0;
            if (ln && tcs[k].cx < ll) {
                size_t next = utf8_grapheme_next(ln, (size_t)ll, (size_t)tcs[k].cx);
                deleted_len = next - (size_t)tcs[k].cx;
                if (deleted_len <= sizeof(deleted_text))
                    memcpy(deleted_text, ln + tcs[k].cx, deleted_len);
                else { deleted_len = 1; deleted_text[0] = '\0'; }
            } else {
                deleted_text[0] = '\n';
            }
            free(ln);
            
            buffer_delete(E.buf, pos, deleted_len);
            
            if (!undo_try_merge(&E.undo, UNDO_DELETE, pos, deleted_text, deleted_len, tcs[k].cx, tcs[k].cy)) {
                undo_record(&E.undo, UNDO_DELETE, pos, deleted_text, deleted_len, tcs[k].cx, tcs[k].cy);
            }
            send_collab_op((int)pos, false, deleted_text, deleted_len);
            
            for (int m = k + 1; m < total; m++) {
                final_offsets[m] -= deleted_len;
            }
        }
    }
    
    /* Update cursor coordinates */
    for (int i = 0; i < total; i++) {
        int r_row, r_col;
        offset_to_rowcol(final_offsets[i], &r_row, &r_col);
        if (tcs[i].id == 0) {
            E.cy = r_row;
            E.cx = r_col;
        } else {
            int idx = tcs[i].id - 1;
            E.extra_cy[idx] = r_row;
            E.extra_cx[idx] = r_col;
        }
    }
    mark_modified();
}

static void multi_cursor_tab(void) {
    int total = E.extra_cursor_count + 1;
    TempCursor tcs[17];
    tcs[0].cx = E.cx;
    tcs[0].cy = E.cy;
    tcs[0].offset = buffer_get_offset(E.buf, E.cx, E.cy);
    tcs[0].id = 0;
    for (int i = 0; i < E.extra_cursor_count; i++) {
        tcs[i+1].cx = E.extra_cx[i];
        tcs[i+1].cy = E.extra_cy[i];
        tcs[i+1].offset = buffer_get_offset(E.buf, E.extra_cx[i], E.extra_cy[i]);
        tcs[i+1].id = i + 1;
    }
    
    /* Sort by offset ascending */
    for (int i = 0; i < total - 1; i++) {
        for (int j = 0; j < total - i - 1; j++) {
            if (tcs[j].offset > tcs[j+1].offset) {
                TempCursor tmp = tcs[j];
                tcs[j] = tcs[j+1];
                tcs[j+1] = tmp;
            }
        }
    }
    
    /* Keep track of final offsets */
    size_t final_offsets[17];
    for (int i = 0; i < total; i++) {
        final_offsets[i] = tcs[i].offset;
    }
    
    /* Apply edits in reverse order */
    for (int k = total - 1; k >= 0; k--) {
        size_t pos = tcs[k].offset;
        if (E.cfg.use_spaces) {
            int spaces = E.cfg.tab_width - (tcs[k].cx % E.cfg.tab_width);
            char tab_buf[16];
            for (int i = 0; i < spaces && i < 15; i++)
                tab_buf[i] = ' ';
            tab_buf[spaces] = '\0';
            buffer_insert(E.buf, pos, tab_buf, spaces);
            undo_record(&E.undo, UNDO_INSERT, pos, tab_buf, spaces, tcs[k].cx, tcs[k].cy);
            send_collab_op((int)pos, true, tab_buf, spaces);
            
            final_offsets[k] += spaces;
            for (int m = k + 1; m < total; m++) {
                final_offsets[m] += spaces;
            }
        } else {
            buffer_insert(E.buf, pos, "\t", 1);
            undo_record(&E.undo, UNDO_INSERT, pos, "\t", 1, tcs[k].cx, tcs[k].cy);
            send_collab_op((int)pos, true, "\t", 1);
            
            final_offsets[k] += 1;
            for (int m = k + 1; m < total; m++) {
                final_offsets[m] += 1;
            }
        }
    }
    
    /* Update cursor coordinates */
    for (int i = 0; i < total; i++) {
        int r_row, r_col;
        offset_to_rowcol(final_offsets[i], &r_row, &r_col);
        if (tcs[i].id == 0) {
            E.cy = r_row;
            E.cx = r_col;
        } else {
            int idx = tcs[i].id - 1;
            E.extra_cy[idx] = r_row;
            E.extra_cx[idx] = r_col;
        }
    }
    mark_modified();
}

static void multi_cursor_enter(void) {
    int total = E.extra_cursor_count + 1;
    TempCursor tcs[17];
    tcs[0].cx = E.cx;
    tcs[0].cy = E.cy;
    tcs[0].offset = buffer_get_offset(E.buf, E.cx, E.cy);
    tcs[0].id = 0;
    for (int i = 0; i < E.extra_cursor_count; i++) {
        tcs[i+1].cx = E.extra_cx[i];
        tcs[i+1].cy = E.extra_cy[i];
        tcs[i+1].offset = buffer_get_offset(E.buf, E.extra_cx[i], E.extra_cy[i]);
        tcs[i+1].id = i + 1;
    }
    
    /* Sort by offset ascending */
    for (int i = 0; i < total - 1; i++) {
        for (int j = 0; j < total - i - 1; j++) {
            if (tcs[j].offset > tcs[j+1].offset) {
                TempCursor tmp = tcs[j];
                tcs[j] = tcs[j+1];
                tcs[j+1] = tmp;
            }
        }
    }
    
    /* Keep track of final offsets */
    size_t final_offsets[17];
    for (int i = 0; i < total; i++) {
        final_offsets[i] = tcs[i].offset;
    }
    
    /* Apply edits in reverse order */
    for (int k = total - 1; k >= 0; k--) {
        size_t pos = tcs[k].offset;
        
        int indent = 0;
        char indent_chars[256] = "";
        char *curr_line = buffer_get_line(E.buf, tcs[k].cy);
        if (curr_line) {
            while (curr_line[indent] && (curr_line[indent] == ' ' || curr_line[indent] == '\t')
                   && indent < (int)sizeof(indent_chars) - 1) {
                indent_chars[indent] = curr_line[indent];
                indent++;
            }
            free(curr_line);
        }
        
        char insert_buf[256];
        insert_buf[0] = '\n';
        int ilen = 1;
        for (int i = 0; i < indent && ilen < 255; i++)
            insert_buf[ilen++] = indent_chars[i];
        insert_buf[ilen] = '\0';
        
        buffer_insert(E.buf, pos, insert_buf, ilen);
        undo_record(&E.undo, UNDO_INSERT, pos, insert_buf, ilen, tcs[k].cx, tcs[k].cy);
        send_collab_op((int)pos, true, insert_buf, ilen);
        
        final_offsets[k] += ilen;
        for (int m = k + 1; m < total; m++) {
            final_offsets[m] += ilen;
        }
    }
    
    /* Update cursor coordinates */
    for (int i = 0; i < total; i++) {
        int r_row, r_col;
        offset_to_rowcol(final_offsets[i], &r_row, &r_col);
        if (tcs[i].id == 0) {
            E.cy = r_row;
            E.cx = r_col;
        } else {
            int idx = tcs[i].id - 1;
            E.extra_cy[idx] = r_row;
            E.extra_cx[idx] = r_col;
        }
    }
    mark_modified();
}

/* ---- main ---- */
int main(int argc, char **argv) {
  if (argc >= 2 && strcmp(argv[1], "plugin") == 0)
    return plugin_cli(argc - 1, argv + 1);
  setlocale(LC_CTYPE, "");
  E.filepath = (argc >= 2) ? argv[1] : NULL;

  /* Resolve filepath to absolute path so git_reopen() and other
     subsystems always work with a canonical path. */
  static char resolved_path[1024];
  if (E.filepath) {
    if (realpath(E.filepath, resolved_path)) {
      E.filepath = resolved_path;
    }
  }

  session_arena = arena_new(1024 * 1024 * 16);

  signal(SIGWINCH, sigwinch_handler);
  signal(SIGPIPE, SIG_IGN); /* dead LSP server / forge-net must not kill the editor */
  input_enable_raw_mode();
  input_enable_mouse();

  int term_rows, term_cols;
  if (input_get_term_size(&term_rows, &term_cols) == -1) {
    perror("forge: could not get terminal size");
    exit(1);
  }

  /* ── Load config ──────────────────────────────────────── */
  config_default(&E.cfg);
  config_load(&E.cfg, config_default_path());
  E.config_inotify_fd = inotify_init1(IN_NONBLOCK);
  if (E.config_inotify_fd != -1) {
    E.config_watch_fd = inotify_add_watch(E.config_inotify_fd, config_default_path(), IN_MODIFY);
  } else {
    E.config_watch_fd = -1;
  }
  snprintf(E.guild_name, sizeof(E.guild_name), "%s", E.cfg.guild_name);
  snprintf(E.guild_handle, sizeof(E.guild_handle), "%s", E.cfg.guild_handle);
  snprintf(E.guild_last_event, sizeof(E.guild_last_event), "Not connected");

  /* ── Load theme ───────────────────────────────────────── */
  theme_load(&E.theme, E.cfg.theme_name);

  E.buf = E.filepath ? load_file(E.filepath) : buffer_new("", 0);

  /* Register initial buffer in multi-buffer list */
  add_buffer(E.buf, E.filepath);
  E.active_buf = 0;
  E.pane_buffer[0] = 0;
  E.pane_buffer[1] = 0;
  E.active_pane = 0;
  E.terminal_cols = term_cols;

  ui_init(&E.ui, term_cols, term_rows);
  ui_register_builtins(&E.ui);
  render_init(&E.render, term_cols, term_rows);
  ui_init(&E.split_ui, term_cols / 2, term_rows);
  ui_register_builtins(&E.split_ui);
  render_init(&E.split_render, term_cols / 2, term_rows);
  render_set_theme(&E.render, &E.theme);
  render_set_theme(&E.split_render, &E.theme);
  E.render.cfg = &E.cfg;
  E.split_render.cfg = &E.cfg;
  E.render.lsp = (struct LSPClient *)E.lsp;

  /* ── Initialize undo ──────────────────────────────────── */
  undo_init(&E.undo);

  git_reopen();
  E.render.git = &E.git;

  /* ── Initialize plugins ───────────────────────────────── */
  plugin_host_init(&E.plugins);

  /* Set editor context so plugin API functions (forge_insert, etc.) work */
  static EditorContext plugin_ctx;
  plugin_ctx.buf      = E.buf;
  plugin_ctx.cx       = &E.cx;
  plugin_ctx.cy       = &E.cy;
  plugin_ctx.render   = &E.render;
  plugin_ctx.filepath = &E.filepath;
  plugin_ctx.worker_insert = apply_worker_insert;
  g_plugin_ctx = &plugin_ctx;
  plugin_set_editor_context(&plugin_ctx);

  if (E.cfg.allow_plugin_workers) {
    for (int i = 0; i < E.plugins.search_path_count; i++)
      plugin_workers_load_dir(&E.plugins, E.plugins.search_paths[i]);
  }

  /* Legacy native .so files execute inside the editor process. Require an
     explicit trust opt-in; worker plugins use a separate process protocol. */
  if (E.cfg.allow_legacy_native_plugins) {
    for (int i = 0; i < E.plugins.search_path_count; i++)
      plugin_host_load_dir(&E.plugins, E.plugins.search_paths[i]);
  }
  if (E.filepath)
    plugin_on_open(&E.plugins, E.filepath);

  /* ── Initialize ForgeScript VM ────────────────────────── */
  fs_vm_init(&E.scripts);
  fs_vm_set_shell_enabled(&E.scripts, E.cfg.scripts_allow_shell);
  fs_vm_set_wrap_callback(&E.scripts, script_wrap_selection, NULL);
  {
    char script_dir[1024];
    const char *home = getenv("HOME");
    if (home) {
      snprintf(script_dir, sizeof(script_dir), "%s/.config/forge/scripts",
               home);
      fs_vm_load_dir(&E.scripts, script_dir);
    }
    /* Also load from project-local scripts */
    char cwd[1024];
    if (getcwd(cwd, sizeof(cwd))) {
      snprintf(script_dir, sizeof(script_dir), "%s/scripts/user", cwd);
      fs_vm_load_dir(&E.scripts, script_dir);
    }
  }

  /* ── Initialize IPC (try to connect to forge-net) ─────── */
  ipc_init(&E.ipc);
  /* Auto-spawn forge-net and begin connecting */
  ipc_try_connect(&E.ipc);

  /* ── Initialize completion ────────────────────────────── */
  completion_init(&E.completion);

  /* ── Initialize palette ───────────────────────────────── */
  palette_init(&E.palette);
  palette_add_command(&E.palette, "Save File", "Save current file", "Ctrl+S",
                      cmd_save, NULL);
  palette_add_command(&E.palette, "Quit", "Exit Forge", "Ctrl+Q", cmd_quit,
                      NULL);
  palette_add_command(&E.palette, "Toggle Line Numbers",
                      "Show/hide line numbers", "", cmd_toggle_line_numbers,
                      NULL);
  palette_add_command(&E.palette, "Next Theme", "Cycle through themes", "",
                      cmd_next_theme, NULL);
  palette_add_command(&E.palette, "Go to Line", "Jump to a line number",
                      ":", cmd_goto_line, NULL);
  palette_add_command(&E.palette, "Open File", "Open a file", "", cmd_open_file,
                      NULL);
  palette_add_command(&E.palette, "Format File", "Format with formatter", "",
                      cmd_format, NULL);
  palette_add_command(&E.palette, "Restart LSP", "Restart language server", "",
                      cmd_lsp_restart, NULL);
  palette_add_command(&E.palette, "Toggle Blame", "Show/hide git blame", "",
                      cmd_toggle_blame, NULL);
  palette_add_command(&E.palette, "Toggle Timeline", "Show/hide git timeline",
                      "Ctrl+T", cmd_toggle_timeline, NULL);
  palette_add_command(&E.palette, "Guild Panel", "Toggle guild panel", "Ctrl+G",
                      cmd_toggle_guild, NULL);
  palette_add_command(&E.palette, "Ping", "Ping peers at cursor", "",
                      cmd_guild_ping, NULL);
  palette_add_command(&E.palette, "Share File", "Share file with guild", "",
                      cmd_guild_share, NULL);
  palette_add_command(&E.palette, "Collab", "Start collab session", "",
                      cmd_guild_collab, NULL);
  palette_add_command(&E.palette, "Find References", "Find references of symbol under cursor", "",
                      cmd_find_references, NULL);
  palette_add_command(&E.palette, "Go to Definition", "Jump to definition of symbol under cursor", "Ctrl+]",
                      cmd_goto_definition, NULL);
  palette_add_command(&E.palette, "Show Hover Docs", "Show hover documentation for symbol under cursor", "Ctrl+K",
                      cmd_show_hover, NULL);
  palette_add_command(&E.palette, "Copy Selection", "Copy selected text to clipboard", "",
                      cmd_copy_selection, NULL);
  palette_add_command(&E.palette, "Paste Clipboard", "Insert clipboard text", "Ctrl+V",
                      cmd_paste_clipboard, NULL);
  palette_add_command(&E.palette, "Toggle Split View", "Show two editor panes",
                      "Ctrl+\\", cmd_toggle_split, NULL);

  /* ── Start/reuse the language server for this workspace ── */
  E.lsp_session_count = 0;
  activate_lsp_for_active_buffer();

  if (E.filepath) {
    if (E.git.repo_open)
      render_set_status(&E.render, "%s  [%s]", E.filepath, E.git.branch);
    else
      render_set_status(&E.render, "%s", E.filepath);
  } else {
    render_set_status(&E.render, "[new file]   ^S save   ^Q quit   ^P palette");
  }

  /* Initial full clear */
  (void)write(STDOUT_FILENO, "\x1b[2J\x1b[H", 7);

  E.cx = 0;
  E.cy = 0;
  E.running = true;
  E.modified = false;
  E.show_hover = false;
  E.lsp_dirty = false;
  E.collab_active = false;
  E.collab_session_id = 0;
  E.selection_active = false;
  E.anchor_cx = 0;
  E.anchor_cy = 0;
  E.collab_peer[0] = '\0';
  E.extra_cursor_count = 0;
  get_time(&E.lsp_last_edit);

  /* Apply initial layout from config */
  update_layout();

  /* Send didOpen once LSP initializes — checked in poll loop */
  E.lsp_did_open_sent = false;

  while (E.running) {

    /* Workers communicate through nonblocking, bounded JSON-line pipes. */
    plugin_workers_poll(&E.plugins);

    /* Handle terminal resize */
    if (g_resized) {
      g_resized = 0;
      if (input_get_term_size(&term_rows, &term_cols) == 0) {
        E.pane_scroll_row[E.active_pane] = E.render.scroll_row;
        E.pane_scroll_col[E.active_pane] = E.render.scroll_col;
        configure_render_views(term_rows, term_cols);
        restore_pane_scrolls();
      }
    }

    /* Config hot-reload using inotify or fallback timer */
    if (E.config_inotify_fd != -1) {
      char ibuf[4096] __attribute__ ((aligned(__alignof__(struct inotify_event))));
      ssize_t ilen = read(E.config_inotify_fd, ibuf, sizeof(ibuf));
      if (ilen > 0) {
        bool workers_were_enabled = E.cfg.allow_plugin_workers;
        if (config_poll_reload(&E.cfg)) {
          if (E.cfg.allow_plugin_workers) {
            for (int i = 0; i < E.plugins.search_path_count; i++)
              plugin_workers_load_dir(&E.plugins, E.plugins.search_paths[i]);
          } else if (workers_were_enabled) {
            plugin_workers_stop_all(&E.plugins);
          }
          fs_vm_set_shell_enabled(&E.scripts, E.cfg.scripts_allow_shell);
          theme_load(&E.theme, E.cfg.theme_name);
          render_set_theme(&E.render, &E.theme);
          refresh_render_views_from_config();
          render_set_status(&E.render, "config reloaded");
          /* Re-add watch in case inode changed */
          if (E.config_watch_fd != -1) {
            inotify_rm_watch(E.config_inotify_fd, E.config_watch_fd);
          }
          E.config_watch_fd = inotify_add_watch(E.config_inotify_fd, config_default_path(), IN_MODIFY);
        }
      }
    } else {
      if (++E.config_poll_counter >= 200) {
        E.config_poll_counter = 0;
        bool workers_were_enabled = E.cfg.allow_plugin_workers;
        if (config_poll_reload(&E.cfg)) {
          if (E.cfg.allow_plugin_workers) {
            for (int i = 0; i < E.plugins.search_path_count; i++)
              plugin_workers_load_dir(&E.plugins, E.plugins.search_paths[i]);
          } else if (workers_were_enabled) {
            plugin_workers_stop_all(&E.plugins);
          }
          fs_vm_set_shell_enabled(&E.scripts, E.cfg.scripts_allow_shell);
          theme_load(&E.theme, E.cfg.theme_name);
          render_set_theme(&E.render, &E.theme);
          refresh_render_views_from_config();
          render_set_status(&E.render, "config reloaded");
        }
      }
    }

    /* LSP time-based debounce — sync if idle for 300ms */
    lsp_debounce_sync();

    /* Poll LSP */
    for (int si = 0; si < E.lsp_session_count; si++) {
      LSPClient *client = E.lsp_sessions[si].client;
      if (client && client->running) lsp_poll(client);
    }

    if (E.lsp && E.lsp->running) {

      /* Send didOpen after initialization */
      if (E.lsp->initialized && !E.lsp_did_open_sent && E.filepath) {
        char *text = buffer_get_text(E.buf);
        lsp_send_did_open(E.lsp, E.file_uri, lsp_language_id(E.filepath), text);
        free(text);
        E.lsp_did_open_sent = true;
        E.buffers[E.active_buf].lsp_did_open_sent = true;
        render_set_status(&E.render, "%s  [%s]", E.filepath,
                          E.lsp->server_name);
      }

      /* Process completion results */
      if (E.lsp->completion_ready) {
        if (E.lsp->completion_count > 0) {
          completion_show(&E.completion, E.lsp->completions,
                          E.lsp->completion_count, E.cx, E.cy);
        }
        E.lsp->completion_ready = false;
      }

      /* Process hover results */
      if (E.lsp->hover_ready) {
        if (E.lsp->hover.valid) {
          size_t hlen = strlen(E.lsp->hover.contents);
          if (hlen >= sizeof(E.hover_text))
            hlen = sizeof(E.hover_text) - 1;
          memcpy(E.hover_text, E.lsp->hover.contents, hlen);
          E.hover_text[hlen] = '\0';
          E.show_hover = true;
        }
        E.lsp->hover_ready = false;
      }

      /* Process definition results */
      if (E.lsp->definition_ready) {
        if (E.lsp->definition.valid) {
          const char *target_path = E.lsp->definition.uri;
          if (strncmp(target_path, "file://", 7) == 0) {
            target_path += 7;
          }
          if (!E.filepath || strcmp(target_path, E.filepath) != 0) {
            open_file_at_path(target_path);
          }
          E.cy = E.lsp->definition.line;
          E.cx = line_byte_col_from_lsp_utf16(E.buf, E.cy,
                                              E.lsp->definition.col);
          clamp_cx(&E.cx, E.cy);
          render_set_status(&E.render, "→ Ln %d, Col %d", E.cy + 1,
                            cursor_display_col() + 1);
          E.render.full_redraw = true;
        }
        E.lsp->definition_ready = false;
      }

      /* Process references results */
      if (E.lsp->references_ready) {
        if (E.lsp->references.valid) {
          E.refs_panel_visible = true;
          E.render.refs_panel_visible = true;
          E.refs_selected_idx = 0;
          render_set_status(&E.render, "Found %d references", E.lsp->references.count);
        } else {
          render_set_status(&E.render, "No references found");
        }
        E.lsp->references_ready = false;
        E.render.full_redraw = true;
      }

      /* Process diagnostics */
      lsp_update_diagnostics();
    }

    /* ── Render ──────────────────────────────────────── */
    /* Populate tab bar state */
    E.render.tab_count  = E.buffer_count;
    E.render.active_tab = E.active_buf;
    for (int t = 0; t < E.buffer_count && t < 32; t++) {
      const char *fp = E.buffers[t].filepath;
      if (fp[0]) {
        const char *base = strrchr(fp, '/');
        base = base ? base + 1 : fp;
        snprintf(E.render.tab_names[t], 64, "%s%s",
                 base, E.buffers[t].modified ? " ●" : "");
      } else {
        snprintf(E.render.tab_names[t], 64, "[scratch]");
      }
    }
    E.render.collab_active = E.collab_active;
    E.render.collab_peer_cursor_line = E.collab_peer_cursor_line;
    E.render.collab_peer_cursor_col = E.collab_peer_cursor_col;
    E.render.extra_cursor_count = E.extra_cursor_count;
    for (int i = 0; i < E.extra_cursor_count; i++) {
      E.render.extra_cx[i] = E.extra_cx[i];
      E.render.extra_cy[i] = E.extra_cy[i];
    }
    E.render.selection_active = E.selection_active;
    E.render.modal_editing = E.cfg.modal_editing;
    E.render.insert_mode = E.modal_insert_mode;
    E.render.visual_mode = E.modal_visual_mode;
    E.render.sel_anchor_cx = E.anchor_cx;
    E.render.sel_anchor_cy = E.anchor_cy;
    E.render.sel_cursor_cx = E.cx;
    E.render.sel_cursor_cy = E.cy;
    if (E.split_view) {
      int other_pane = 1 - E.active_pane;
      int other_idx = E.pane_buffer[other_pane];
      if (other_idx < 0 || other_idx >= E.buffer_count) other_idx = E.active_buf;
      BufferEntry *other = &E.buffers[other_idx];
      E.pane_buffer[E.active_pane] = E.active_buf;
      E.pane_scroll_row[E.active_pane] = E.render.scroll_row;
      E.pane_scroll_col[E.active_pane] = E.render.scroll_col;
      E.split_render.scroll_row = E.pane_scroll_row[other_pane];
      E.split_render.scroll_col = E.pane_scroll_col[other_pane];
      E.split_render.theme = &E.theme;
      E.split_render.cfg = &E.cfg;
      E.split_render.git = &other->git;
      E.split_render.lsp = other->lsp_session >= 0 &&
                           other->lsp_session < E.lsp_session_count
                               ? E.lsp_sessions[other->lsp_session].client : NULL;
      E.split_render.tab_count = E.buffer_count;
      E.split_render.active_tab = other_idx;
      for (int t = 0; t < E.buffer_count && t < 32; t++)
        snprintf(E.split_render.tab_names[t], 64, "%s", E.render.tab_names[t]);
      snprintf(E.split_render.status_msg, sizeof(E.split_render.status_msg), "%s",
               E.render.status_msg);
      E.split_render.diag_count = other_idx == E.active_buf ? E.render.diag_count : 0;
      if (other_idx == E.active_buf && E.render.diag_count > 0)
        memcpy(E.split_render.diagnostics, E.render.diagnostics,
               (size_t)E.render.diag_count * sizeof(E.render.diagnostics[0]));
      E.split_render.selection_active = other_idx == E.active_buf && E.selection_active;
      E.split_render.sel_anchor_cx = E.anchor_cx;
      E.split_render.sel_anchor_cy = E.anchor_cy;
      E.split_render.sel_cursor_cx = E.cx;
      E.split_render.sel_cursor_cy = E.cy;
      E.split_render.modal_editing = E.cfg.modal_editing;
      E.split_render.insert_mode = E.modal_insert_mode;
      E.split_render.visual_mode = other_idx == E.active_buf && E.modal_visual_mode;
      E.split_render.collab_active = other_idx == E.active_buf && E.collab_active;
      E.split_render.collab_peer_cursor_line = E.collab_peer_cursor_line;
      E.split_render.collab_peer_cursor_col = E.collab_peer_cursor_col;
      if (other_idx == E.active_buf) {
        render_frame(&E.split_render, other->buf, &E.split_ui, E.cx, E.cy);
      } else {
        render_frame(&E.split_render, other->buf, &E.split_ui, other->cx, other->cy);
      }
      E.pane_scroll_row[other_pane] = E.split_render.scroll_row;
      E.pane_scroll_col[other_pane] = E.split_render.scroll_col;
      int divider_col = (term_cols - 1) / 2 + 1;
      for (int row = 1; row <= term_rows; row++) {
        char divider[64];
        int n = snprintf(divider, sizeof(divider), "\x1b[%d;%dH\x1b[90m│\x1b[0m",
                         row, divider_col);
        if (n > 0) (void)write(STDOUT_FILENO, divider, (size_t)n);
      }
    }
    render_frame(&E.render, E.buf, &E.ui, E.cx, E.cy);

    /* Render overlays */
    if (E.completion.visible) {
      int screen_row = E.cy - E.render.scroll_row + 1;
      int screen_col = cursor_display_col() - E.render.scroll_col + GUTTER_WIDTH + 2;
      screen_col += E.render.viewport_col;
      completion_render(&E.completion, &E.theme, screen_row, screen_col,
                        E.render.width, E.render.height);
    }

    if (E.palette.visible) {
      palette_render(&E.palette, &E.theme,
                     E.split_view ? E.terminal_cols : E.render.width,
                     E.render.height);
    }

    if (E.show_hover) {
      render_hover();
    }

    /* Guild panel overlay */
    if (E.guild_panel_visible) {
      render_guild_panel();
    }

    /* Welcome screen (no-file splash) */
    render_welcome_screen();

    if (E.refs_panel_visible) {
      render_references_panel();
    }

    /* IPC polling and auto-reconnect (always active) */
    if (E.ipc.connected) {
      int msgs = ipc_poll(&E.ipc);
      while (msgs > 0) {
        char *msg = ipc_read_message(&E.ipc);
        if (msg) {
          handle_net_message(msg);
          free(msg);
        }
        msgs--;
      }
      if (E.guild_panel_visible) {
        if (E.guild_status_timer-- <= 0) {
          const char *json = "{\"type\":\"GUILD_STATUS\"}";
          ipc_send(&E.ipc, json, (int)strlen(json));
          E.guild_status_timer = 120;
        }
      }
    } else {
      /* Try reconnecting periodically — auto-spawns forge-net if needed */
      ipc_try_connect(&E.ipc);
    }

    int key = input_read_key();

    /* Timeout — no keypress. Re-render so LSP results appear
       as soon as they arrive without waiting for another key. */
    if (key == 0) {
      E.render.full_redraw = true;
      continue;
    }

    /* Dismiss hover on any key — but DON'T consume the key!
       Re-process it below instead of `continue`. */
    if (E.show_hover) {
      E.show_hover = false;
      E.render.full_redraw = true;
      /* Fall through to process the key normally */
    }

    /* ── Palette takes priority ──────────────────────── */
    if (E.palette.visible) {
      palette_handle_key(&E.palette, key);

      /* Check if palette produced a result */
      if (E.palette.accepted) {
        E.palette.accepted = false;

        /* Check if input starts with ':' — dispatch as Guild command */
        if (E.palette.input[0] == ':') {
          handle_guild_command(E.palette.input);
          E.render.full_redraw = true;
          continue;
        }

        if (E.palette.mode == PALETTE_GOTO_LINE || E.palette.goto_line > 0) {
          int target = E.palette.goto_line - 1;
          if (target < 0)
            target = 0;
          size_t lc = buffer_line_count(E.buf);
          if (lc > 0 && (size_t)target >= lc)
            target = (int)lc - 1;
          E.cy = target;
          E.cx = 0;
          clamp_cx(&E.cx, E.cy);
          E.palette.goto_line = 0;
        }

        if (E.palette.result_path[0]) {
          open_file_at_path(E.palette.result_path);
          E.palette.result_path[0] = '\0';
        }
      }
      E.render.full_redraw = true;
      continue;
    }

    /* ── Completion popup keys ───────────────────────── */
    if (E.completion.visible) {
      if (key == KEY_ARROW_UP) {
        completion_move_up(&E.completion);
        E.render.full_redraw = true;
        continue;
      }
      if (key == KEY_ARROW_DOWN) {
        completion_move_down(&E.completion);
        E.render.full_redraw = true;
        continue;
      }
      if (key == '\t' || key == '\r' || key == '\n') {
        /* Accept completion */
        const LSPCompletionItem *item = completion_get_selected(&E.completion);
        if (item) {
          /* Delete the prefix typed since anchor */
          int prefix_len = E.cx - E.completion.anchor_cx;
          if (prefix_len > 0) {
            size_t pos = buffer_get_offset(E.buf, E.cx, E.cy);
            char *deleted = buffer_get_line(E.buf, E.cy);
            /* Record the delete for undo */
            if (deleted) {
              int dstart = E.completion.anchor_cx;
              if (dstart >= 0 && dstart + prefix_len <= (int)strlen(deleted)) {
                undo_record(&E.undo, UNDO_DELETE, pos - prefix_len,
                            deleted + dstart, prefix_len, E.cx, E.cy);
              }
              free(deleted);
            }
            buffer_delete(E.buf, pos - prefix_len, prefix_len);
            E.cx -= prefix_len;
          }

          /* Insert the completion text */
          const char *text =
              item->insert_text[0] ? item->insert_text : item->label;
          size_t pos = buffer_get_offset(E.buf, E.cx, E.cy);
          int tlen = (int)strlen(text);
          buffer_insert(E.buf, pos, text, tlen);
          undo_record(&E.undo, UNDO_INSERT, pos, text, tlen, E.cx, E.cy);
          E.cx += tlen;
          mark_modified();
        }
        completion_hide(&E.completion);
        E.render.full_redraw = true;
        continue;
      }
      if (key == KEY_ESC) {
        completion_hide(&E.completion);
        E.render.full_redraw = true;
        continue;
      }
      /* Other keys: fall through to normal handling, but update filter */
    }

    /* ForgeScript key bindings run on an active selection. A matching script
       consumes the key so editor commands do not also modify the document. */
    if (fire_selected_script_key(key)) continue;

    /* ── References panel keys ───────────────────────── */
    if (E.refs_panel_visible) {
      if (key == KEY_ARROW_UP) {
        if (E.refs_selected_idx > 0) {
          E.refs_selected_idx--;
        }
        E.render.full_redraw = true;
        continue;
      }
      if (key == KEY_ARROW_DOWN) {
        if (E.refs_selected_idx < E.lsp->references.count - 1) {
          E.refs_selected_idx++;
        }
        E.render.full_redraw = true;
        continue;
      }
      if (key == KEY_ESC) {
        E.refs_panel_visible = false;
        E.render.refs_panel_visible = false;
        E.render.full_redraw = true;
        continue;
      }
      if (key == '\r' || key == '\n') {
        int idx = E.refs_selected_idx;
        if (idx >= 0 && idx < E.lsp->references.count) {
          LSPReferenceLocation *loc = &E.lsp->references.locations[idx];
          const char *target_path = loc->uri;
          if (strncmp(target_path, "file://", 7) == 0) {
            target_path += 7;
          }
          if (!E.filepath || strcmp(target_path, E.filepath) != 0) {
            open_file_at_path(target_path);
          }
          E.cy = loc->line;
          E.cx = line_byte_col_from_lsp_utf16(E.buf, E.cy, loc->col);
          clamp_cx(&E.cx, E.cy);
          render_set_status(&E.render, "Jumped to reference %d: Ln %d, Col %d",
                            idx + 1, E.cy + 1, cursor_display_col() + 1);
        }
        E.render.full_redraw = true;
        continue;
      }
    }

    /* ── Ctrl+P: Command Palette ─────────────────────── */
    if (key == KEY_CTRL_P) {
      palette_show(&E.palette);
      E.render.full_redraw = true;
      continue;
    }

    /* ── Ctrl+K: Hover docs ──────────────────────────── */
    if (key == KEY_CTRL_K) {
      if (E.lsp && E.lsp->running && E.lsp->initialized) {
        lsp_request_hover(E.lsp, E.file_uri, E.cy, cursor_lsp_utf16_col());
        render_set_status(&E.render, "Fetching hover docs...");
      } else {
        render_set_status(&E.render, "No LSP server running");
      }
      continue;
    }

    /* ── Ctrl+G: Guild panel (as advertised in the palette/welcome screen).
       It used to jump to the definition whenever an LSP was running, so the
       guild panel could never be opened in a file with a language server.
       Go-to-definition now lives on Ctrl+] and in the palette. ───────── */
    if (key == KEY_CTRL_G && !E.search_active) {
      cmd_toggle_guild(NULL);
      continue;
    }

    /* ── Ctrl+]: Go to definition ────────────────────── */
    if (key == KEY_CTRL_RBRACKET) {
      cmd_goto_definition(NULL);
      continue;
    }

    /* ── Ctrl+T: Toggle Git Timeline ─────────────────── */
    if (key == KEY_CTRL_T) {
      cmd_toggle_timeline(NULL);
      continue;
    }

    /* ── Ctrl+B: Toggle Git Blame ────────────────────── */
    if (key == KEY_CTRL_B) {
      cmd_toggle_blame(NULL);
      continue;
    }

    /* ── Timeline navigation (when timeline is visible) ── */
    if (E.git.timeline_visible && E.git.commit_count > 0) {
      if (key == KEY_ARROW_LEFT && E.git.timeline_selected > 0) {
        E.git.timeline_selected--;
        E.render.full_redraw = true;
        GitCommit *c = &E.git.commits[E.git.timeline_selected];
        render_set_status(&E.render, "Timeline: %s — %s", c->short_sha,
                          c->message);
        continue;
      }
      if (key == KEY_ARROW_RIGHT &&
          E.git.timeline_selected < E.git.commit_count - 1) {
        E.git.timeline_selected++;
        E.render.full_redraw = true;
        GitCommit *c = &E.git.commits[E.git.timeline_selected];
        render_set_status(&E.render, "Timeline: %s — %s", c->short_sha,
                          c->message);
        continue;
      }
      /* Enter: load file at selected commit (read-only view) */
      if ((key == '\r' || key == '\n') && E.filepath) {
        GitCommit *c = &E.git.commits[E.git.timeline_selected];
        char *content = git_file_at_commit(&E.git, E.filepath, c->sha);
        if (content) {
          /* Replace buffer with historical content (read-only) */
          buffer_free(E.buf);
          E.buf = buffer_new(content, strlen(content));
          E.buffers[E.active_buf].buf = E.buf;
          free(content);
          E.git.timeline_viewing = true;
          E.cx = 0;
          E.cy = 0;
          render_set_status(&E.render,
                            "[READ-ONLY] %s @ %s — %s  (Esc to return)",
                            E.filepath, c->short_sha, c->message);
          E.render.full_redraw = true;
        } else {
          render_set_status(&E.render, "Could not load %s at commit %s",
                            E.filepath, c->short_sha);
        }
        continue;
      }
      /* Escape: return to present */
      if (key == KEY_ESC) {
        if (E.git.timeline_viewing) {
          /* Reload the current file from disk */
          buffer_free(E.buf);
          E.buf = E.filepath ? load_file(E.filepath) : buffer_new("", 0);
          E.buffers[E.active_buf].buf = E.buf;
          E.git.timeline_viewing = false;
          E.cx = 0;
          E.cy = 0;
          render_set_status(&E.render, "%s  [%s]",
                            E.filepath ? E.filepath : "[new file]",
                            E.git.branch);
          E.render.full_redraw = true;
        } else {
          /* Just close timeline */
          E.git.timeline_visible = false;
          E.render.full_redraw = true;
          render_set_status(&E.render, "Timeline closed");
        }
        continue;
      }
    }

    /* ── Block editing when viewing historical file ────── */
    if (E.git.timeline_viewing) {
      /* Ctrl+D: toggle diff overlay in timeline view */
      if (key == KEY_CTRL_D) {
        E.git.diff_overlay_active = !E.git.diff_overlay_active;
        if (E.git.diff_overlay_active && E.filepath) {
          GitCommit *c = &E.git.commits[E.git.timeline_selected];
          git_refresh_diff(&E.git, E.filepath);
          render_set_status(&E.render, "Diff: %s vs HEAD", c->short_sha);
        } else {
          E.git.diff_count = 0;
          render_set_status(&E.render, "Diff overlay off");
        }
        E.render.full_redraw = true;
        continue;
      }
      /* Only allow navigation and escape, not editing */
      if (key == KEY_ARROW_UP || key == KEY_ARROW_DOWN ||
          key == KEY_ARROW_LEFT || key == KEY_ARROW_RIGHT ||
          key == KEY_PAGE_UP || key == KEY_PAGE_DOWN || key == KEY_HOME ||
          key == KEY_END) {
        /* Fall through to normal navigation */
      } else if (key == KEY_CTRL_Q) {
        E.running = false;
        continue;
      } else {
        render_set_status(&E.render,
                          "[READ-ONLY] Press Esc to return to present");
        continue;
      }
    }

    /* ── Ctrl+C: show quit hint ──────────────────────── */
    if (key == KEY_CTRL_C) {
      if (E.selection_active) {
        cmd_copy_selection(NULL);
        E.selection_active = false;
        E.modal_visual_mode = false;
        E.render.full_redraw = true;
        continue;
      }
      render_set_status(&E.render, E.modified
                                       ? "Ctrl+Q to quit (unsaved changes!)"
                                       : "Ctrl+Q to quit");
      continue;
    }

    /* ── Ctrl+V: paste system clipboard ──────────────── */
    if (key == KEY_CTRL_V) {
      cmd_paste_clipboard(NULL);
      continue;
    }

    if (modal_translate_key(&key)) continue;

    if (key == KEY_CTRL_BACKSLASH) {
      cmd_toggle_split(NULL);
      continue;
    }
    if (key == KEY_CTRL_W && E.split_view) {
      focus_other_pane();
      render_set_status(&E.render, "Pane %d", E.active_pane + 1);
      continue;
    }

    /* ── Ctrl+Z: Undo ────────────────────────────────── */
    if (key == KEY_CTRL_Z) {
      UndoEntry *e = undo_pop(&E.undo);
      if (e) {
        if (e->type == UNDO_INSERT)
          buffer_delete(E.buf, e->pos, e->len);
        else if (e->type == UNDO_DELETE)
          buffer_insert(E.buf, e->pos, e->text, e->len);
        else {
          buffer_delete(E.buf, e->pos, e->replacement_len);
          buffer_insert(E.buf, e->pos, e->text, e->len);
        }
        E.cx = e->cx;
        E.cy = e->cy;
        clamp_cx(&E.cx, E.cy);
        E.render.full_redraw = true;
        E.lsp_dirty = true;
        get_time(&E.lsp_last_edit);
        render_set_status(&E.render, "Undo");
      } else {
        render_set_status(&E.render, "Nothing to undo");
      }
      continue;
    }

    /* ── Ctrl+Y: Redo ────────────────────────────────── */
    if (key == KEY_CTRL_Y) {
      UndoEntry *e = undo_redo(&E.undo);
      if (e) {
        if (e->type == UNDO_INSERT)
          buffer_insert(E.buf, e->pos, e->text, e->len);
        else if (e->type == UNDO_DELETE)
          buffer_delete(E.buf, e->pos, e->len);
        else {
          buffer_delete(E.buf, e->pos, e->len);
          buffer_insert(E.buf, e->pos, e->replacement, e->replacement_len);
        }
        E.cx = e->cx;
        E.cy = e->cy;
        clamp_cx(&E.cx, E.cy);
        E.render.full_redraw = true;
        E.lsp_dirty = true;
        get_time(&E.lsp_last_edit);
        render_set_status(&E.render, "Redo");
      } else {
        render_set_status(&E.render, "Nothing to redo");
      }
      continue;
    }

    /* ── Ctrl+F: enter / advance incremental search ─── */
    if (key == KEY_CTRL_F) {
      if (!E.search_active) {
        E.search_active = true;
        E.search_forward = true;
        E.search_qlen = 0;
        E.search_query[0] = '\0';
        E.search_saved_cx = E.cx;
        E.search_saved_cy = E.cy;
        E.search_found = false;
        render_set_status(&E.render, "Search: _");
      } else {
        /* Already searching — find next */
        if (E.search_qlen > 0) {
          int nr, nc;
          E.search_forward = true;
          if (search_find_next(E.search_query, true, E.cy, E.cx, &nr, &nc)) {
            E.cy = nr;
            E.cx = nc;
            E.search_found = true;
            clamp_cx(&E.cx, E.cy);
            E.render.full_redraw = true;
            render_set_status(&E.render, "Search: %s", E.search_query);
          } else {
            render_set_status(&E.render, "Search: %s  [not found]",
                              E.search_query);
          }
        }
      }
      continue;
    }

    /* ── Ctrl+R: find previous (reverse search) ─────── */
    if (key == KEY_CTRL_R) {
      if (!E.search_active) {
        E.search_active = true;
        E.search_forward = false;
        E.search_qlen = 0;
        E.search_query[0] = '\0';
        E.search_saved_cx = E.cx;
        E.search_saved_cy = E.cy;
        E.search_found = false;
        render_set_status(&E.render, "Search ↑: _");
      } else if (E.search_qlen > 0) {
        int nr, nc;
        E.search_forward = false;
        if (search_find_next(E.search_query, false, E.cy, E.cx, &nr, &nc)) {
          E.cy = nr;
          E.cx = nc;
          E.search_found = true;
          clamp_cx(&E.cx, E.cy);
          E.render.full_redraw = true;
          render_set_status(&E.render, "Search ↑: %s", E.search_query);
        } else {
          render_set_status(&E.render, "Search ↑: %s  [not found]",
                            E.search_query);
        }
      }
      continue;
    }

    /* ── Search mode input ───────────────────────────── */
    if (E.search_active) {
      if (key == KEY_ESC || key == KEY_CTRL_G) {
        /* Cancel: restore original position */
        E.search_active = false;
        E.cx = E.search_saved_cx;
        E.cy = E.search_saved_cy;
        clamp_cx(&E.cx, E.cy);
        E.search_query[0] = '\0';
        E.search_qlen = 0;
        E.render.full_redraw = true;
        render_set_status(&E.render, "%s",
                          E.filepath ? E.filepath : "[new file]");
      } else if (key == '\r' || key == '\n') {
        /* Confirm — leave cursor at match, exit search */
        E.search_active = false;
        E.render.full_redraw = true;
        render_set_status(&E.render, "%s  [search: %s]",
                          E.filepath ? E.filepath : "[new file]",
                          E.search_query);
      } else if (key == KEY_BACKSPACE && E.search_qlen > 0) {
        E.search_query[--E.search_qlen] = '\0';
        /* Re-search with shorter query from saved position */
        int nr = E.search_saved_cy, nc = E.search_saved_cx;
        if (E.search_qlen > 0 &&
            search_find_next(E.search_query, E.search_forward, nr, nc, &nr,
                             &nc)) {
          E.cy = nr;
          E.cx = nc;
          E.search_found = true;
        } else {
          E.cy = E.search_saved_cy;
          E.cx = E.search_saved_cx;
          E.search_found = false;
        }
        clamp_cx(&E.cx, E.cy);
        E.render.full_redraw = true;
        render_set_status(&E.render, "Search: %s_", E.search_query);
      } else if (key >= 32 && key <= 126 &&
                 E.search_qlen < (int)sizeof(E.search_query) - 1) {
        E.search_query[E.search_qlen++] = (char)key;
        E.search_query[E.search_qlen] = '\0';
        int nr, nc;
        if (search_find_next(E.search_query, E.search_forward,
                             E.search_saved_cy, E.search_saved_cx, &nr, &nc)) {
          E.cy = nr;
          E.cx = nc;
          E.search_found = true;
          clamp_cx(&E.cx, E.cy);
          E.render.full_redraw = true;
          render_set_status(&E.render, "Search: %s_", E.search_query);
        } else {
          render_set_status(&E.render, "Search: %s_  [not found]",
                            E.search_query);
        }
      }
      continue;
    }

    /* ── Mouse events ────────────────────────────────── */
    if (E.split_view && (key == KEY_MOUSE_LEFT || key == KEY_ALT_MOUSE_LEFT ||
                         key == KEY_MOUSE_SCROLL_UP || key == KEY_MOUSE_SCROLL_DOWN)) {
      int right_start = split_left_width(E.terminal_cols) + 1;
      int clicked_pane = g_mouse_x < right_start ? 0 : 1;
      if (clicked_pane != E.active_pane) focus_other_pane();
      if (clicked_pane == 1) g_mouse_x -= right_start;
    }
    if (key == KEY_MOUSE_LEFT) {
      /* Click to position cursor — account for tab bar offset */
      int tab_offset = (E.buffer_count > 1) ? 1 : 0;
      int buf_row = E.render.scroll_row + (g_mouse_y - tab_offset);
      int buf_col = E.render.scroll_col + (g_mouse_x - GUTTER_WIDTH);
      size_t lc = buffer_line_count(E.buf);
      if (lc > 0) {
        if ((size_t)buf_row >= lc)
          buf_row = (int)lc - 1;
        if (buf_row < 0)
          buf_row = 0;
        if (buf_col < 0)
          buf_col = 0;
        E.cy = buf_row;
        E.cx = line_byte_col_at_display(E.buf, buf_row, buf_col);
        clamp_cx(&E.cx, E.cy);
        E.render.full_redraw = true;
      }
      continue;
    }

    if (key == KEY_ALT_MOUSE_LEFT) {
      int tab_offset = (E.buffer_count > 1) ? 1 : 0;
      int buf_row = E.render.scroll_row + (g_mouse_y - tab_offset);
      int buf_col = E.render.scroll_col + (g_mouse_x - GUTTER_WIDTH);
      size_t lc = buffer_line_count(E.buf);
      if (lc > 0) {
        if ((size_t)buf_row >= lc)
          buf_row = (int)lc - 1;
        if (buf_row < 0)
          buf_row = 0;
        if (buf_col < 0)
          buf_col = 0;
        int target_cx = line_byte_col_at_display(E.buf, buf_row, buf_col);
        int target_cy = buf_row;
        clamp_cx(&target_cx, target_cy);

        int exists = (target_cx == E.cx && target_cy == E.cy);
        for (int i = 0; i < E.extra_cursor_count; i++) {
          if (E.extra_cx[i] == target_cx && E.extra_cy[i] == target_cy) {
            exists = 1;
            break;
          }
        }
        if (!exists && E.extra_cursor_count < 16) {
          E.extra_cx[E.extra_cursor_count] = target_cx;
          E.extra_cy[E.extra_cursor_count] = target_cy;
          E.extra_cursor_count++;
          E.render.full_redraw = true;
        }
      }
      continue;
    }

    if (key == KEY_MOUSE_SCROLL_UP) {
      if (E.cy > 0) {
        int move = 3;
        E.cy -= move;
        if (E.cy < 0)
          E.cy = 0;
        clamp_cx(&E.cx, E.cy);
        E.render.full_redraw = true;
      }
      continue;
    }

    if (key == KEY_MOUSE_SCROLL_DOWN) {
      size_t lc = buffer_line_count(E.buf);
      if (lc > 0 && (size_t)E.cy < lc - 1) {
        E.cy += 3;
        if (lc > 0 && (size_t)E.cy >= lc)
          E.cy = (int)lc - 1;
        clamp_cx(&E.cx, E.cy);
        E.render.full_redraw = true;
      }
      continue;
    }

    if (key == KEY_ESC) {
      if (E.extra_cursor_count > 0) {
        E.extra_cursor_count = 0;
        E.render.full_redraw = true;
        continue;
      }
    }

    if (key == KEY_CTRL_ALT_UP || key == KEY_CTRL_ALT_DOWN) {
      if (E.extra_cursor_count < 16) {
        int last_cy = (E.extra_cursor_count > 0) ? E.extra_cy[E.extra_cursor_count - 1] : E.cy;
        int last_cx = (E.extra_cursor_count > 0) ? E.extra_cx[E.extra_cursor_count - 1] : E.cx;
        int new_cy = (key == KEY_CTRL_ALT_UP) ? last_cy - 1 : last_cy + 1;
        int new_cx = last_cx;
        size_t lc = buffer_line_count(E.buf);
        if (new_cy >= 0 && (size_t)new_cy < lc) {
          clamp_cx(&new_cx, new_cy);
          int exists = (new_cx == E.cx && new_cy == E.cy);
          for (int i = 0; i < E.extra_cursor_count; i++) {
            if (E.extra_cx[i] == new_cx && E.extra_cy[i] == new_cy) {
              exists = 1;
              break;
            }
          }
          if (!exists) {
            E.extra_cx[E.extra_cursor_count] = new_cx;
            E.extra_cy[E.extra_cursor_count] = new_cy;
            E.extra_cursor_count++;
            E.render.full_redraw = true;
          }
        }
      }
      continue;
    }

    /* ── Word jump ───────────────────────────────────── */
    if (key == KEY_WORD_LEFT) {
      move_word_left();
      E.render.full_redraw = true;
      continue;
    }

    if (key == KEY_WORD_RIGHT) {
      move_word_right();
      E.render.full_redraw = true;
      continue;
    }

    /* ── Shift+Arrow: visual selection ───────────────── */
    if (key == KEY_SHIFT_UP || key == KEY_SHIFT_DOWN ||
        key == KEY_SHIFT_LEFT || key == KEY_SHIFT_RIGHT) {
      if (!E.selection_active) {
        E.selection_active = true;
        E.anchor_cx = E.cx;
        E.anchor_cy = E.cy;
      }
      if (key == KEY_SHIFT_UP) {
        if (E.cy > 0) { E.cy--; clamp_cx(&E.cx, E.cy); }
      } else if (key == KEY_SHIFT_DOWN) {
        size_t lc = buffer_line_count(E.buf);
        if (lc > 0 && (size_t)E.cy < lc - 1) { E.cy++; clamp_cx(&E.cx, E.cy); }
      } else if (key == KEY_SHIFT_LEFT) {
        if (E.cx > 0) {
          char *line = buffer_get_line(E.buf, E.cy);
          if (line) { E.cx = (int)utf8_grapheme_prev(line, strlen(line), (size_t)E.cx); free(line); }
        }
        else if (E.cy > 0) { E.cy--; E.cx = line_len(E.buf, E.cy); }
      } else if (key == KEY_SHIFT_RIGHT) {
        int ll = line_len(E.buf, E.cy);
        if (E.cx < ll) {
          char *line = buffer_get_line(E.buf, E.cy);
          if (line) { E.cx = (int)utf8_grapheme_next(line, strlen(line), (size_t)E.cx); free(line); }
        }
        else { size_t lc = buffer_line_count(E.buf); if ((size_t)E.cy < lc - 1) { E.cy++; E.cx = 0; } }
      }
      E.render.full_redraw = true;
      continue;
    }

    /* ── Deactivate selection on non-selection keys ──── */
    if (E.selection_active && !E.modal_visual_mode) {
      /* Ctrl+C copies selection instead of deactivating */
      if (key == KEY_CTRL_C) {
        cmd_copy_selection(NULL);
        E.selection_active = false;
        E.render.full_redraw = true;
        continue;
      }
      /* Any other key deactivates selection */
      E.selection_active = false;
      E.render.full_redraw = true;
    }

    /* ── Ctrl+A: jump to line start ──────────────────── */
    if (key == KEY_CTRL_A) {
      E.cx = 0;
      E.render.full_redraw = true;
      continue;
    }

    /* ── Ctrl+E: jump to line end ────────────────────── */
    if (key == KEY_CTRL_E) {
      E.cx = line_len(E.buf, E.cy);
      E.render.full_redraw = true;
      continue;
    }

    /* ── Ctrl+D: duplicate current line ─────────────── */
    if (key == KEY_CTRL_D) {
      char *line = buffer_get_line(E.buf, E.cy);
      if (line) {
        int ll = (int)strlen(line);
        /* Find end-of-line offset and insert "\n<line>" */
        size_t eol = buffer_get_offset(E.buf, ll, E.cy);
        char *dup = malloc(ll + 2);
        if (dup) {
          dup[0] = '\n';
          memcpy(dup + 1, line, ll);
          dup[ll + 1] = '\0';
          buffer_insert(E.buf, eol, dup, ll + 1);
          undo_record(&E.undo, UNDO_INSERT, eol, dup, ll + 1, E.cx, E.cy);
          free(dup);
          E.cy++;
          mark_modified();
        }
        free(line);
      }
      continue;
    }

    /* ── Ctrl+U: delete to start of line ────────────── */
    if (key == KEY_CTRL_U) {
      if (E.cx > 0) {
        size_t line_start = buffer_get_offset(E.buf, 0, E.cy);
        size_t cur_off = buffer_get_offset(E.buf, E.cx, E.cy);
        size_t del_len = cur_off - line_start;
        if (del_len > 0) {
          char *text = buffer_get_text(E.buf);
          if (text) {
            undo_record(&E.undo, UNDO_DELETE, line_start, text + line_start,
                        del_len, E.cx, E.cy);
            free(text);
          }
          buffer_delete(E.buf, line_start, del_len);
          E.cx = 0;
          mark_modified();
        }
      }
      continue;
    }

    /* ── Ctrl+W: delete word backwards ──────────────── */
    if (key == KEY_CTRL_W) {
      if (E.cx == 0 && E.cy == 0)
        continue;
      if (E.cx == 0) {
        /* Join with previous line */
        size_t pos = buffer_get_offset(E.buf, 0, E.cy);
        if (pos > 0) {
          char *text = buffer_get_text(E.buf);
          char deleted = text ? text[pos - 1] : '\n';
          if (text)
            free(text);
          buffer_delete(E.buf, pos - 1, 1);
          E.cy--;
          E.cx = line_len(E.buf, E.cy);
          undo_record(&E.undo, UNDO_DELETE, pos - 1, &deleted, 1, E.cx, E.cy);
          mark_modified();
        }
      } else {
        char *line = buffer_get_line(E.buf, E.cy);
        if (!line)
          continue;
        size_t line_bytes = strlen(line);
        int x = (int)utf8_grapheme_prev(line, line_bytes, (size_t)E.cx);
        while (x > 0 && !is_word_at(line, line_bytes, (size_t)x))
          x = (int)utf8_grapheme_prev(line, line_bytes, (size_t)x);
        while (x > 0) {
          int prev = (int)utf8_grapheme_prev(line, line_bytes, (size_t)x);
          if (!is_word_at(line, line_bytes, (size_t)prev)) break;
          x = prev;
        }
        int del_len = E.cx - x;
        size_t del_pos = buffer_get_offset(E.buf, x, E.cy);
        char *text = buffer_get_text(E.buf);
        if (text && del_len > 0) {
          undo_record(&E.undo, UNDO_DELETE, del_pos, text + del_pos, del_len,
                      E.cx, E.cy);
          free(text);
          buffer_delete(E.buf, del_pos, del_len);
          E.cx = x;
          mark_modified();
        } else if (text) {
          free(text);
        }
        free(line);
      }
      continue;
    }

    /* ── Quit ─────────────────────────────────────────── */
    if (key == KEY_CTRL_Q) {
      E.running = false;

      /* ── Save ─────────────────────────────────────────── */
    } else if (key == KEY_CTRL_S) {
      cmd_save(NULL);
      /* Immediately sync LSP buffer on save */
      if (E.lsp && E.lsp->running && E.lsp->initialized) {
        char *text = buffer_get_text(E.buf);
        if (text) {
          lsp_send_did_change(E.lsp, E.file_uri, text);
          free(text);
        }
        E.lsp_dirty = false;
      }
      /* Refresh git diff after save */
      if (E.git.repo_open && E.filepath)
        git_refresh_diff(&E.git, E.filepath);
      E.render.full_redraw = true;

      /* ── Navigation ───────────────────────────────────── */
    } else if (key == KEY_ARROW_UP) {
      if (E.cy > 0) {
        E.cy--;
        clamp_cx(&E.cx, E.cy);
      }

    } else if (key == KEY_ARROW_DOWN) {
      size_t lc = buffer_line_count(E.buf);
      if (lc > 0 && (size_t)E.cy < lc - 1) {
        E.cy++;
        clamp_cx(&E.cx, E.cy);
      }

    } else if (key == KEY_ARROW_LEFT) {
      if (E.cx > 0) {
        char *line = buffer_get_line(E.buf, E.cy);
        if (line) { E.cx = (int)utf8_grapheme_prev(line, strlen(line), (size_t)E.cx); free(line); }
      } else if (E.cy > 0) {
        E.cy--;
        E.cx = line_len(E.buf, E.cy);
      }

    } else if (key == KEY_ARROW_RIGHT) {
      int ll = line_len(E.buf, E.cy);
      if (E.cx < ll) {
        char *line = buffer_get_line(E.buf, E.cy);
        if (line) { E.cx = (int)utf8_grapheme_next(line, strlen(line), (size_t)E.cx); free(line); }
      } else {
        size_t lc = buffer_line_count(E.buf);
        if ((size_t)E.cy < lc - 1) {
          E.cy++;
          E.cx = 0;
        }
      }

    } else if (key == KEY_PAGE_UP) {
      E.cy -= E.render.height - 2;
      if (E.cy < 0)
        E.cy = 0;
      clamp_cx(&E.cx, E.cy);

    } else if (key == KEY_PAGE_DOWN) {
      size_t lc = buffer_line_count(E.buf);
      E.cy += E.render.height - 2;
      if (lc > 0 && (size_t)E.cy >= lc)
        E.cy = (int)lc - 1;
      clamp_cx(&E.cx, E.cy);

      /* ── Tab switching (Ctrl+PageUp/Down) ───────────── */
    } else if (key == KEY_CTRL_PAGE_UP) {
      if (E.buffer_count > 1) {
        int prev = (E.active_buf - 1 + E.buffer_count) % E.buffer_count;
        switch_buffer(prev);
        /* Update plugin context to point to new buffer */
        plugin_ctx.buf = E.buf;
        render_set_status(&E.render, "Tab %d/%d: %s",
                          E.active_buf + 1, E.buffer_count,
                          E.filepath ? E.filepath : "[scratch]");
      }

    } else if (key == KEY_CTRL_PAGE_DOWN) {
      if (E.buffer_count > 1) {
        int next = (E.active_buf + 1) % E.buffer_count;
        switch_buffer(next);
        plugin_ctx.buf = E.buf;
        render_set_status(&E.render, "Tab %d/%d: %s",
                          E.active_buf + 1, E.buffer_count,
                          E.filepath ? E.filepath : "[scratch]");
      }

    } else if (key == KEY_HOME) {
      E.cx = 0;

    } else if (key == KEY_END) {
      E.cx = line_len(E.buf, E.cy);

      /* ── Enter ────────────────────────────────────────── */
    } else if (key == '\r' || key == '\n') {
      if (E.extra_cursor_count > 0) {
        multi_cursor_enter();
      } else {
        size_t pos = buffer_get_offset(E.buf, E.cx, E.cy);

        /* Auto-indent: copy leading whitespace from current line,
           preserving the original whitespace characters (spaces vs tabs) */
        char *curr_line = buffer_get_line(E.buf, E.cy);
        int indent = 0;
        char indent_chars[256];
        if (curr_line) {
          while ((curr_line[indent] == ' ' || curr_line[indent] == '\t')
                 && indent < (int)sizeof(indent_chars) - 1) {
            indent_chars[indent] = curr_line[indent];
            indent++;
          }
          free(curr_line);
        }

        /* Insert newline + indent */
        char insert_buf[256];
        insert_buf[0] = '\n';
        int ilen = 1;
        for (int i = 0; i < indent && ilen < 255; i++)
          insert_buf[ilen++] = indent_chars[i];
        insert_buf[ilen] = '\0';

        buffer_insert(E.buf, pos, insert_buf, ilen);
        undo_record(&E.undo, UNDO_INSERT, pos, insert_buf, ilen, E.cx, E.cy);
        E.cy++;
        E.cx = indent;
        mark_modified();
        send_collab_op((int)pos, true, insert_buf, ilen);
      }

      /* ── Backspace ────────────────────────────────────── */
    } else if (key == KEY_BACKSPACE) {
      if (E.extra_cursor_count > 0) {
        multi_cursor_backspace();
      } else {
        size_t pos = buffer_get_offset(E.buf, E.cx, E.cy);
        if (pos > 0) {
          char deleted_text[4];
          size_t deleted_len = 1;
          if (E.cx > 0) {
            char *ln = buffer_get_line(E.buf, E.cy);
            size_t line_len_bytes = ln ? strlen(ln) : 0;
            size_t prev = ln ? utf8_grapheme_prev(ln, line_len_bytes, (size_t)E.cx) : (size_t)E.cx - 1;
            deleted_len = (size_t)E.cx - prev;
            if (ln && deleted_len <= sizeof(deleted_text))
              memcpy(deleted_text, ln + prev, deleted_len);
            else {
              deleted_len = 1;
              deleted_text[0] = '\0';
            }
            free(ln);
          } else {
            deleted_text[0] = '\n'; /* joining lines */
          }

          int old_cx = E.cx, old_cy = E.cy;
          size_t delete_pos = pos - deleted_len;
          buffer_delete(E.buf, delete_pos, deleted_len);

          if (E.cx > 0) {
            E.cx -= (int)deleted_len;
          } else if (E.cy > 0) {
            E.cy--;
            E.cx = line_len(E.buf, E.cy);
          }

          /* Record for undo (try merging consecutive backspaces) */
          if (!undo_try_merge(&E.undo, UNDO_DELETE, delete_pos, deleted_text, deleted_len,
                              old_cx, old_cy)) {
            undo_record(&E.undo, UNDO_DELETE, delete_pos, deleted_text, deleted_len, old_cx,
                        old_cy);
          }

          mark_modified();
          send_collab_op((int)delete_pos, false, deleted_text, deleted_len);
        }
      }

      /* Update completion filter if visible */
      update_completion_on_edit();

      /* ── Delete (forward) ─────────────────────────────── */
    } else if (key == KEY_DELETE) {
      if (E.extra_cursor_count > 0) {
        multi_cursor_delete();
      } else {
        size_t pos = buffer_get_offset(E.buf, E.cx, E.cy);
        size_t tlen = buffer_total_len(E.buf); /* No alloc! */
        if (pos < tlen) {
          /* Get deleted char cheaply — single line alloc */
          char deleted_text[4];
          size_t deleted_len = 1;
          char *ln = buffer_get_line(E.buf, E.cy);
          int ll = ln ? (int)strlen(ln) : 0;
          if (ln && E.cx < ll) {
            size_t next = utf8_grapheme_next(ln, (size_t)ll, (size_t)E.cx);
            deleted_len = next - (size_t)E.cx;
            if (deleted_len <= sizeof(deleted_text))
              memcpy(deleted_text, ln + E.cx, deleted_len);
            else { deleted_len = 1; deleted_text[0] = '\0'; }
          } else {
            deleted_text[0] = '\n';
          }
          free(ln);

          buffer_delete(E.buf, pos, deleted_len);

          /* Record for undo */
          if (!undo_try_merge(&E.undo, UNDO_DELETE, pos, deleted_text, deleted_len, E.cx,
                              E.cy)) {
            undo_record(&E.undo, UNDO_DELETE, pos, deleted_text, deleted_len, E.cx, E.cy);
          }

          mark_modified();
          send_collab_op((int)pos, false, deleted_text, deleted_len);
        }
      }

      /* Update completion filter on forward delete too */
      update_completion_on_edit();

      /* ── Tab ──────────────────────────────────────────── */
    } else if (key == '\t') {
      /* If completion is visible, tab accepts */
      if (E.completion.visible) {
        const LSPCompletionItem *item = completion_get_selected(&E.completion);
        if (item) {
          int prefix_len = E.cx - E.completion.anchor_cx;
          if (prefix_len > 0) {
            size_t pos = buffer_get_offset(E.buf, E.cx, E.cy);
            buffer_delete(E.buf, pos - prefix_len, prefix_len);
            E.cx -= prefix_len;
          }
          const char *ins =
              item->insert_text[0] ? item->insert_text : item->label;
          size_t pos = buffer_get_offset(E.buf, E.cx, E.cy);
          int tlen = (int)strlen(ins);
          buffer_insert(E.buf, pos, ins, tlen);
          undo_record(&E.undo, UNDO_INSERT, pos, ins, tlen, E.cx, E.cy);
          E.cx += tlen;
          mark_modified();
        }
        completion_hide(&E.completion);
        E.render.full_redraw = true;
      } else {
        if (E.extra_cursor_count > 0) {
          multi_cursor_tab();
        } else {
          int spaces = E.cfg.tab_width - (E.cx % E.cfg.tab_width);
          size_t pos = buffer_get_offset(E.buf, E.cx, E.cy);
          if (E.cfg.use_spaces) {
            char tab_buf[16];
            for (int i = 0; i < spaces && i < 15; i++)
              tab_buf[i] = ' ';
            tab_buf[spaces] = '\0';
            buffer_insert(E.buf, pos, tab_buf, spaces);
            undo_record(&E.undo, UNDO_INSERT, pos, tab_buf, spaces, E.cx, E.cy);
            E.cx += spaces;
          } else {
            buffer_insert(E.buf, pos, "\t", 1);
            undo_record(&E.undo, UNDO_INSERT, pos, "\t", 1, E.cx, E.cy);
            E.cx++;
          }
          mark_modified();
          send_collab_op((int)pos, true, E.cfg.use_spaces ? "    " : "\t",
                         E.cfg.use_spaces ? spaces : 1);
        }
      }

      /* ── Printable characters ─────────────────────────── */
    } else if ((key >= 32 && key <= 126) ||
               (key >= KEY_UNICODE_BASE + 128 &&
                key <= KEY_UNICODE_BASE + 0x10ffff)) {
      char encoded[4];
      uint32_t codepoint = key >= KEY_UNICODE_BASE
          ? (uint32_t)(key - KEY_UNICODE_BASE) : (uint32_t)key;
      size_t encoded_len = utf8_encode(codepoint, encoded);
      if (E.extra_cursor_count > 0) {
        multi_cursor_insert(encoded, encoded_len);
      } else {
        size_t pos = buffer_get_offset(E.buf, E.cx, E.cy);
        buffer_insert(E.buf, pos, encoded, encoded_len);

        /* Try merging with previous undo entry for word-level undo */
        if (!undo_try_merge(&E.undo, UNDO_INSERT, pos, encoded, encoded_len, E.cx, E.cy)) {
          undo_record(&E.undo, UNDO_INSERT, pos, encoded, encoded_len, E.cx, E.cy);
        }

        E.cx += (int)encoded_len;
        mark_modified();
        send_collab_op((int)pos, true, encoded, encoded_len);

        /* Auto-trigger completion on identifier chars and trigger chars */
        if (codepoint < 128)
          maybe_request_completion(key);

        /* Fire keypress to plugins (e.g., autopairs auto-closes brackets) */
        plugin_on_keypress(&E.plugins, (int)codepoint, E.buf);

        /* Update completion filter if visible */
        if (E.completion.visible) {
          char word[128];
          get_word_at_cursor(word, sizeof(word));
          completion_update_filter(&E.completion, word);
          E.render.full_redraw = true;
        }
      }
    }
  }

  /* ── Cleanup ──────────────────────────────────────────── */
  for (int si = 0; si < E.lsp_session_count; si++) {
    LSPClient *client = E.lsp_sessions[si].client;
    if (!client) continue;
    for (int bi = 0; bi < E.buffer_count; bi++) {
      BufferEntry *be = &E.buffers[bi];
      if (be->lsp_session == si && be->lsp_did_open_sent && be->file_uri[0])
        lsp_send_did_close(client, be->file_uri);
    }
    lsp_stop(client);
  }

  /* Fire on_close hook */
  if (E.cfg.hook_on_close[0] && E.filepath)
    plugin_run_hook(E.cfg.hook_on_close, E.filepath);
  plugin_on_close(&E.plugins, E.filepath);

  input_disable_mouse();
  (void)write(STDOUT_FILENO, "\x1b[?25h", 6);     /* show cursor  */
  (void)write(STDOUT_FILENO, "\x1b[2J\x1b[H", 7); /* clear screen */
  (void)write(STDOUT_FILENO, "\x1b[0m", 4);       /* reset colors */

  render_free(&E.render);
  render_free(&E.split_render);
  free(E.modal_register);

  /* Free all open buffers and their undo stacks */
  save_active_buffer();
  for (int i = 0; i < E.buffer_count; i++) {
    if (E.buffers[i].buf) {
      buffer_free(E.buffers[i].buf);
      E.buffers[i].buf = NULL;
    }
    undo_free(&E.buffers[i].undo);
  }

  git_state_free(&E.git);
  plugin_host_free(&E.plugins);
  fs_vm_free(&E.scripts);
  ipc_free(&E.ipc);
  free(E.collab_snapshot);
  free(E.collab_incoming);
  if (E.config_inotify_fd != -1) {
    if (E.config_watch_fd != -1) {
      inotify_rm_watch(E.config_inotify_fd, E.config_watch_fd);
    }
    close(E.config_inotify_fd);
  }
  arena_free(session_arena);

  if (E.modified && E.filepath)
    fprintf(stderr, "forge: warning: unsaved changes in %s\n", E.filepath);

  return 0;
}
