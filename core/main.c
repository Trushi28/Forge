#include "arena.h"
#include "buffer.h"
#include "clipboard.h"
#include "completion.h"
#include "config.h"
#include "forgescript.h"
#include "git.h"
#include "input.h"
#include "ipc.h"
#include "lang.h"
#include "textops.h"
#include "findbar.h"
#include "loclist.h"
#include "macro.h"
#include "explorer.h"
#include "wrap.h"
#include "lspedit.h"
#include "lsp.h"
#include "palette.h"
#include "plugin.h"
#include "panes.h"
#include "session.h"
#include "prompt.h"
#include "recovery.h"
#include "render.h"
#include "theme.h"
#include "ui.h"
#include "utf8.h"
#include "undo.h"
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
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
#include "compat.h"
#ifdef _WIN32
#include "win_console.h"
#include "win_proc.h"
#endif
#ifdef FORGE_HAVE_INOTIFY
#include <sys/inotify.h>
#endif
#include <sys/stat.h>
#include <libgen.h>

extern Arena *session_arena;

#include "editor.h"
#include "netjson.h"
#include "collab.h"
#include "setup.h"
#include "guildui.h"
#include "lspui.h"

EditorState E;
static Buffer *g_timeline_live; /* live buffer while a past commit is shown */


static Buffer *load_file_ex(const char *path, bool *crlf);
static void activate_lsp_for_active_buffer(void);
static void configure_render_views(int rows, int cols);
static void maybe_write_swaps(bool force);

/* ── Buffer switching ───────────────────────────────────────── */

/* Save current editor state into the active BufferEntry */
static void timeline_leave_view(void);

void save_active_buffer(void) {
  if (E.buffer_count == 0) return;
  timeline_leave_view(); /* never store a read-only historical copy */
  if (E.active_pane >= 0 && E.active_pane < PANES_MAX) {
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
  /* E.filepath normally points at be->filepath itself; snprintf with
     overlapping source and destination is undefined (glibc empties it). */
  if (E.filepath && E.filepath != be->filepath)
    snprintf(be->filepath, sizeof(be->filepath), "%s", E.filepath);
  E.filepath = be->filepath;
  memcpy(be->file_uri, E.file_uri, sizeof(be->file_uri));
}

/* Load a BufferEntry into the active editor state */
void load_buffer(int idx) {
  if (idx < 0 || idx >= E.buffer_count) return;
  BufferEntry *be = &E.buffers[idx];
  E.active_buf = idx;
  if (E.active_pane >= 0 && E.active_pane < PANES_MAX)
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
EditorContext *g_plugin_ctx;

static void report_script_error(void);

void switch_buffer(int idx) {
  if (idx < 0 || idx >= E.buffer_count || idx == E.active_buf) return;
  maybe_write_swaps(true);
  save_active_buffer();
  load_buffer(idx);
  /* Keep plugin context pointing at the active buffer */
  if (g_plugin_ctx) g_plugin_ctx->buf = E.buf;
  fs_vm_fire_event(&E.scripts, FS_EVENT_FOCUS, E.filepath);
  E.render.full_redraw = true;
}

/* Layout of the panes for this frame (set by configure_panes). */
static int g_pane_gen;                 /* bumped when tree, zoom or focus changes */
static PaneRect g_pane_rects[PANES_MAX];
static PaneDivider g_pane_divs[PANES_MAX];
static int g_pane_div_count;
static Rect g_content_rect;            /* area left for the editor panes */

static void sync_split_flag(void) {
  E.split_view = E.panes.leaf_count > 1;
  g_pane_gen++;
}

void mark_extras_redraw(void) {
  for (int i = 0; i < PANES_MAX; i++) E.xr[i].full_redraw = true;
}

static void set_extras_wrap(void) {
  for (int i = 0; i < PANES_MAX; i++) {
    E.xr[i].soft_wrap = E.soft_wrap;
    E.xr[i].wrap_seg = 0;
  }
}

static int other_pane(void) {
  return panes_cycle(&E.panes, E.active_pane, 1);
}

static void restore_pane_scrolls(void) {
  E.render.scroll_row = E.pane_scroll_row[E.active_pane];
  E.render.scroll_col = E.pane_scroll_col[E.active_pane];
  for (int i = 0; i < PANES_MAX; i++) {
    if (i == E.active_pane) continue;
    E.xr[i].scroll_row = E.pane_scroll_row[i];
    E.xr[i].scroll_col = E.pane_scroll_col[i];
  }
}

/* Remember where every pane is scrolled to. */
static void save_pane_scrolls(void) {
  E.pane_scroll_row[E.active_pane] = E.render.scroll_row;
  E.pane_scroll_col[E.active_pane] = E.render.scroll_col;
  if (!E.split_view) return;
  for (int i = 0; i < PANES_MAX; i++) {
    if (i == E.active_pane || !panes_has(&E.panes, i)) continue;
    E.pane_scroll_row[i] = E.xr[i].scroll_row;
    E.pane_scroll_col[i] = E.xr[i].scroll_col;
  }
}

static void pane_views_changed(void) {
  configure_render_views(E.term_rows, E.terminal_cols);
  restore_pane_scrolls();
  E.render.full_redraw = true;
  mark_extras_redraw();
}

/* Back to one pane without touching buffers (used when the terminal shrinks). */
static void collapse_panes_quiet(void) {
  panes_init(&E.panes);
  E.active_pane = 0;
  E.pane_zoom = false;
  E.pane_buffer[0] = E.active_buf;
  E.pane_scroll_row[0] = E.render.scroll_row;
  E.pane_scroll_col[0] = E.render.scroll_col;
  sync_split_flag();
}

static void collapse_panes(void) {
  save_active_buffer();
  collapse_panes_quiet();
  pane_views_changed();
}

/* Does this tree fit in the editor area? */
static bool panes_fit(const PaneTree *t) {
  PaneRect r[PANES_MAX];
  PaneDivider d[PANES_MAX];
  int nd;
  return panes_layout(t, g_content_rect, r, d, &nd);
}

static bool split_active_pane(PaneSplit how) {
  PaneTree tmp = E.panes;
  int id = panes_split(&tmp, E.active_pane, how);
  if (id < 0) {
    render_set_status(&E.render, "At most %d panes", PANES_MAX);
    return false;
  }
  if (how == PANE_SIDE && E.panes.leaf_count == 1) {
    /* The first side-by-side split starts at [ui].split_ratio. */
    for (int i = 0; i < PANES_NODES; i++)
      if (tmp.node[i].used && tmp.node[i].a < 0 && tmp.node[i].leaf == id)
        panes_set_ratio(&tmp, tmp.node[i].parent, E.cfg.split_ratio);
  }
  if (!panes_fit(&tmp)) {
    render_set_status(&E.render, "No room to split here (a pane needs %d columns by %d rows)",
                      PANES_MIN_W, PANES_MIN_H);
    return false;
  }
  E.panes = tmp;
  E.pane_zoom = false;
  E.pane_buffer[E.active_pane] = E.active_buf;
  save_pane_scrolls();
  E.pane_buffer[id] = E.buffer_count > 1 ? (E.active_buf + 1) % E.buffer_count : E.active_buf;
  E.pane_scroll_row[id] = E.render.scroll_row;
  E.pane_scroll_col[id] = E.render.scroll_col;
  sync_split_flag();
  pane_views_changed();
  return true;
}

static void toggle_split_view(void) {
  if (!E.split_view) split_active_pane(PANE_SIDE);
  else collapse_panes();
}

static void focus_pane(int id) {
  if (!E.split_view || id == E.active_pane || !panes_has(&E.panes, id)) return;
  save_active_buffer();
  save_pane_scrolls();
  E.active_pane = id;
  int next = E.pane_buffer[id];
  if (next < 0 || next >= E.buffer_count) next = E.active_buf;
  load_buffer(next);
  sync_split_flag();
  pane_views_changed();
  if (g_plugin_ctx) g_plugin_ctx->buf = E.buf;
}

static void focus_other_pane(void) {
  if (E.split_view) focus_pane(other_pane());
}

static void close_active_pane(void) {
  if (!E.split_view) {
    render_set_status(&E.render, "Only one pane");
    return;
  }
  save_active_buffer();
  save_pane_scrolls();
  int victim = E.active_pane;
  int target = panes_cycle(&E.panes, victim, -1);
  panes_close(&E.panes, victim);
  E.active_pane = target;
  E.pane_zoom = false;
  int next = E.pane_buffer[target];
  if (next < 0 || next >= E.buffer_count) next = E.active_buf;
  load_buffer(next);
  sync_split_flag();
  pane_views_changed();
  if (g_plugin_ctx) g_plugin_ctx->buf = E.buf;
}

static void focus_pane_dir(PaneDir dir) {
  if (!E.split_view) return;
  if (E.pane_zoom) { E.pane_zoom = false; g_pane_gen++; pane_views_changed(); }
  const PaneRect *me = &g_pane_rects[E.active_pane];
  /* Prefer the neighbour next to the cursor, not just the pane's middle. */
  int cur_row = me->rect.row + (E.cy - E.render.scroll_row);
  int cur_col = me->rect.col + E.cx;
  if (cur_row < me->rect.row) cur_row = me->rect.row;
  if (cur_row >= me->rect.row + me->rect.h) cur_row = me->rect.row + me->rect.h - 1;
  if (cur_col >= me->rect.col + me->rect.w) cur_col = me->rect.col + me->rect.w - 1;
  int anchor = (dir == PANE_LEFT || dir == PANE_RIGHT) ? cur_row : cur_col;
  int next = panes_neighbor(g_pane_rects, E.active_pane, dir, anchor);
  if (next < 0) {
    render_set_status(&E.render, "No pane to the %s",
                      dir == PANE_LEFT ? "left" : dir == PANE_RIGHT ? "right"
                      : dir == PANE_UP ? "top" : "bottom");
    return;
  }
  focus_pane(next);
}

static void swap_with_next_pane(void) {
  if (!E.split_view) return;
  if (panes_swap(&E.panes, E.active_pane, other_pane())) {
    g_pane_gen++;
    pane_views_changed();
  }
}

static void resize_active_pane(PaneSplit axis, int percent) {
  if (!E.split_view) return;
  if (!panes_grow(&E.panes, E.active_pane, axis, percent)) {
    render_set_status(&E.render, "That pane cannot get %s",
                      percent > 0 ? (axis == PANE_SIDE ? "wider" : "taller")
                                  : (axis == PANE_SIDE ? "narrower" : "shorter"));
    return;
  }
  if (!panes_fit(&E.panes)) {                 /* undo: would break a minimum size */
    panes_grow(&E.panes, E.active_pane, axis, -percent);
    render_set_status(&E.render, "No more room");
    return;
  }
  g_pane_gen++;
  pane_views_changed();
}

static void toggle_pane_zoom(void) {
  if (!E.split_view) {
    render_set_status(&E.render, "Only one pane");
    return;
  }
  E.pane_zoom = !E.pane_zoom;
  g_pane_gen++;
  pane_views_changed();
  render_set_status(&E.render, E.pane_zoom ? "Pane maximized (again to restore)" : "Panes restored");
}

/* Add a buffer from a Buffer* and filepath. Returns index. */
int add_buffer(Buffer *buf, const char *path) {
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
  be->lsp_dirty = false;
  if (path)
    snprintf(be->filepath, sizeof(be->filepath), "%s", path);
  else
    be->filepath[0] = '\0';
  be->file_uri[0] = '\0';
  file_stamp(be->filepath, &be->disk_stamp);
  be->swap_revision = 0;
  be->swap_written = false;
  be->check_recovery = be->filepath[0] != '\0';
  be->recovered_view = false;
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
        gutter_invalidate();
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
  if (!E.filepath || !E.filepath[0]) return;
  /* [lang.<id>] lsp = "cmd args" overrides detection; "off" disables. */
  const LangConfig *lc = config_lang(&E.cfg, lang_for_path(E.filepath)->id);
  const char *server = NULL;
  if (lc && lc->lsp[0]) {
    if (strcmp(lc->lsp, "off") == 0 || strcmp(lc->lsp, "none") == 0) return;
    server = lc->lsp;
  } else {
    if (!E.cfg.lsp_auto_detect) return;
    server = lsp_detect_server(E.filepath);
  }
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

static void close_active_buffer_now(void);

void open_file_at_path(const char *path) {
  if (!path || !path[0]) return;

  char abs_target[PATH_MAX];
  if (!realpath(path, abs_target)) {
    strncpy(abs_target, path, sizeof(abs_target) - 1);
    abs_target[sizeof(abs_target) - 1] = '\0';
  }

  /* Check if already open */
  int found_idx = -1;
  for (int i = 0; i < E.buffer_count; i++) {
    if (!E.buffers[i].filepath[0]) continue;
    char abs_existing[PATH_MAX];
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
    /* Already open: just switch. Never reset its modified flag. */
    switch_buffer(found_idx);
    render_set_status(&E.render, "%s", E.filepath);
    E.render.full_redraw = true;
    return;
  }
  if (E.buffer_count >= MAX_BUFFERS) {
    /* Used to replace the current buffer here, silently dropping its
       unsaved edits. Refuse instead. */
    render_set_status(&E.render, "Too many open buffers (%d) — close one first",
                      MAX_BUFFERS);
    return;
  }
  {
    /* An untouched empty scratch tab is replaced, not kept beside the file. */
    int pristine = -1;
    if (!E.filepath && !E.modified && !E.split_view && !E.collab_active &&
        !E.buffers[E.active_buf].scratch_title[0] && buffer_total_len(E.buf) == 0)
      pristine = E.active_buf;
    bool crlf = false;
    Buffer *newbuf = load_file_ex(abs_target, &crlf);
    int new_idx = add_buffer(newbuf, abs_target);
    E.buffers[new_idx].crlf = crlf;
    maybe_write_swaps(true);
    save_active_buffer();
    if (pristine >= 0 && pristine != new_idx) {
      close_active_buffer_now(); /* the scratch is still active here */
      if (pristine < new_idx) new_idx--;
      if (E.active_buf != new_idx) {
        save_active_buffer();
        load_buffer(new_idx);
      }
    } else {
      load_buffer(new_idx);
    }
    if (g_plugin_ctx) g_plugin_ctx->buf = E.buf;
  }

  /* Refresh git for new file */
  git_reopen();

  /* Fire on_open hook */
  if (E.cfg.hook_on_open[0])
    plugin_run_hook(E.cfg.hook_on_open, E.filepath);
  plugin_on_open(&E.plugins, E.filepath);
  fs_vm_fire_event(&E.scripts, FS_EVENT_OPEN, E.filepath);
  report_script_error();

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

/* SIGHUP (terminal closed) / SIGTERM: write swap files, then exit. */
static volatile sig_atomic_t g_terminate = 0;
static void terminate_handler(int sig) {
  (void)sig;
  g_terminate = 1;
}

/* ── Time helpers ───────────────────────────────────────────── */
void get_time(struct timespec *ts) {
  clock_gettime(CLOCK_MONOTONIC, ts);
}

/* Milliseconds from a to b, held at LONG_MAX: long is 32 bits on Windows,
   and a timestamp still at zero is the whole uptime away (over 24.8 days
   that passes 2^31 ms). */
static long ms_clamp(long long ms) {
  return ms > LONG_MAX ? LONG_MAX : ms < LONG_MIN ? LONG_MIN : (long)ms;
}

/* Returns milliseconds elapsed since `since` */
long ms_since(struct timespec *since) {
  struct timespec now;
  get_time(&now);
  return ms_clamp((long long)(now.tv_sec - since->tv_sec) * 1000 +
                  (now.tv_nsec - since->tv_nsec) / 1000000);
}

/* ipc_send_kv("TYPE", "key", "value", ..., NULL): a flat message to forge-net. */
bool ipc_send_kv(const char *type, ...) {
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
/* Whole file as a NUL-terminated string (NULL if it cannot be read). */
static char *read_whole_file(const char *path, size_t *out_len) {
  if (out_len) *out_len = 0;
  FILE *f = fopen(path, "rb");
  if (!f)
    return NULL;
  if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
  long sz = ftell(f);
  if (sz < 0) { fclose(f); return NULL; }
  rewind(f);
  char *data = malloc((size_t)sz + 1);
  if (!data) { fclose(f); return NULL; }
  size_t got = fread(data, 1, (size_t)sz, f);
  fclose(f);
  data[got] = '\0';
  if (out_len) *out_len = got;
  return data;
}


/* Load a file into a new Buffer; CRLF files are converted to LF and
   reported through *crlf so saving can restore them. */
static Buffer *load_file_ex(const char *path, bool *crlf) {
  size_t len = 0;
  char *data = read_text_normalized(path, &len, crlf);
  if (!data)
    return buffer_new("", 0);
  Buffer *b = buffer_new(data, len);
  free(data);
  return b;
}


/* ── Base64 decode helper ────────────────────────────────────────── */
unsigned char *base64_decode_bytes(const char *input, size_t *out_len) {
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
/* Each editor pane only holds its gutter, text and status bar; panels
   around it are dock widgets placed by apply_layout(). */
static void update_layout(void) {
  bool gutter_visible = E.cfg.show_line_numbers;
  ui_layout(&E.ui, false, gutter_visible, false, 0, false);
  for (int i = 0; i < PANES_MAX; i++)
    ui_layout(&E.xui[i], false, gutter_visible, false, 0, false);
}

static Layout g_layout;          /* dock widgets placed this frame */

static bool dock_widget_active(const char *id, Dock side, int *pref, void *ud);

/* Size the editor pane(s) to the content rectangle. */
static void configure_panes(Rect c) {
  memset(g_pane_rects, 0, sizeof(g_pane_rects));
  g_pane_div_count = 0;
  if (E.split_view && !E.pane_zoom &&
      !panes_layout(&E.panes, c, g_pane_rects, g_pane_divs, &g_pane_div_count)) {
    collapse_panes_quiet();
    memset(g_pane_rects, 0, sizeof(g_pane_rects));
    g_pane_div_count = 0;
    render_set_status(&E.render, "Not enough room for split view");
  }
  if (!E.split_view || E.pane_zoom) {
    g_pane_rects[E.active_pane].present = true;
    g_pane_rects[E.active_pane].rect = c;
  }
  bool whole_terminal = !E.split_view || E.pane_zoom;
  for (int id = 0; id < PANES_MAX; id++) {
    if (!g_pane_rects[id].present) continue;
    Rect r = g_pane_rects[id].rect;
    RenderState *rs = id == E.active_pane ? &E.render : &E.xr[id];
    UIRegistry *ui = id == E.active_pane ? &E.ui : &E.xui[id];
    render_resize(rs, r.w, r.h);
    rs->viewport_col = r.col - 1;
    rs->viewport_row = r.row - 1;
    /* Only clear the whole terminal when the pane is the whole terminal;
       docks repaint themselves every frame. */
    rs->clear_terminal = whole_terminal && id == E.active_pane &&
                         c.row == 1 && c.col == 1 && c.w == E.terminal_cols;
    ui_resize(ui, r.w, r.h);
  }
  render_set_theme(&E.render, &E.theme);
  for (int i = 0; i < PANES_MAX; i++) render_set_theme(&E.xr[i], &E.theme);
  update_layout();
  E.render.full_redraw = true;
  mark_extras_redraw();
}

/* Place the dock widgets and resize the panes if the editor area moved.
   Cheap enough to run every frame. */
static void apply_layout(bool force) {
  layout_compute(E.terminal_cols, E.term_rows, E.cfg.slots, E.cfg.slot_count,
                 dock_widget_active, NULL, &g_layout);
  Rect c = g_layout.content;
  static int applied_gen = -1;
  if (force || applied_gen != g_pane_gen ||
      memcmp(&c, &g_content_rect, sizeof(c)) != 0) {
    g_content_rect = c;
    configure_panes(c);
    applied_gen = g_pane_gen;                 /* configure_panes may collapse the tree */
    /* Clear what docks may have left behind */
    (void)write(STDOUT_FILENO, "\x1b[0m\x1b[2J", 8);
  }
}

static void configure_render_views(int rows, int cols) {
  E.terminal_cols = cols;
  E.term_rows = rows;
  apply_layout(true);
}

/* Watch the config folder, so config.toml and layout.toml edits (including
   editors that save by rename) both trigger a reload check. */
static int watch_config_dir(int fd) {
#ifdef FORGE_HAVE_INOTIFY
  char dir[PATH_MAX];
  snprintf(dir, sizeof(dir), "%s", config_default_path());
  char *slash = strrchr(dir, '/');
  if (slash) *slash = '\0';
  return inotify_add_watch(fd, dir, IN_MODIFY | IN_CLOSE_WRITE | IN_MOVED_TO | IN_CREATE);
#else
  (void)fd;
  return -1;
#endif
}

static void refresh_render_views_from_config(void) {
  save_pane_scrolls();
  configure_render_views(E.term_rows, E.terminal_cols);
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

int cursor_lsp_utf16_col(void) {
  char *line = buffer_get_line(E.buf, E.cy);
  if (!line) return E.cx;
  size_t units = utf8_utf16_col(line, strlen(line), (size_t)E.cx);
  free(line);
  return units > INT_MAX ? INT_MAX : (int)units;
}

int line_byte_col_from_lsp_utf16(Buffer *b, int row, int utf16_col) {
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

void clamp_cx(int *cx, int cy) {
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
void get_word_at_cursor(char *word, int max_len) {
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

/* ── Per-language indentation for the active buffer ─────────── */
static const char *active_lang_id(void) {
  return lang_for_path(E.filepath)->id;
}
int indent_width(void) {
  return config_indent_width(&E.cfg, active_lang_id());
}
bool indent_with_spaces(void) {
  return config_use_spaces(&E.cfg, active_lang_id());
}

/* ── Mark buffer as modified (shared helper) ────────────────── */
void mark_modified(void) {
  E.modified = true;
  E.lsp_dirty = true;
  get_time(&E.lsp_last_edit);
  render_set_status(&E.render, "%s [+]",
                    E.filepath ? E.filepath : "[new file]");
}

static bool replace_range_undoable(size_t start, size_t old_len,
                                   const char *new_text, size_t new_len);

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

  free(text);
  if (!replace_range_undoable(start, old_len, replacement, replacement_len)) {
    free(replacement);
    return;
  }
  offset_to_rowcol(start + replacement_len, &E.cy, &E.cx);
  E.selection_active = false;
  E.render.full_redraw = true;
  render_set_status(&E.render, "Wrapped selection");
  free(replacement);
}

static bool script_key_combo(int key, char out[32]) {
  if (key >= 1 && key <= 26) {
    snprintf(out, 32, "Ctrl+%c", 'A' + key - 1);
    return true;
  }
  if (key >= KEY_ALT('a') && key <= KEY_ALT('z')) {
    snprintf(out, 32, "Alt+%c", 'A' + (key - KEY_ALT('a')));
    return true;
  }
  if (key >= KEY_F1 && key <= KEY_F12) {
    snprintf(out, 32, "F%d", key - KEY_F1 + 1);
    return true;
  }
  return false;
}

/* 'on_key' bindings run with or without a selection. */
static bool fire_script_key(int key) {
  char combo[32];
  if (!script_key_combo(key, combo)) return false;
  fs_vm_set_context(&E.scripts, E.filepath, "");
  return fs_vm_fire_key(&E.scripts, combo);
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

/* [keys]: user bindings win over ForgeScript on_key and the built-in keys.
   A command is a palette title ("Split Right"); "none" frees a key. */
static PaletteCommand *find_palette_command(const char *title) {
  for (int i = 0; i < E.palette.command_count; i++)
    if (!strcasecmp(E.palette.commands[i].name, title)) return &E.palette.commands[i];
  return NULL;
}

static bool run_user_binding(int key) {
  for (int i = 0; i < E.cfg.key_count; i++) {
    if (E.cfg.keys[i].key != key) continue;
    const char *cmd = E.cfg.keys[i].command;
    if (!strcasecmp(cmd, "none")) return true;
    PaletteCommand *pc = find_palette_command(cmd);
    if (!pc || !pc->action) {
      render_set_status(&E.render, "[keys] %s: no command named \"%s\" (see Ctrl+P)",
                        E.cfg.keys[i].name, cmd);
      return true;
    }
    pc->action(pc->ctx);
    return true;
  }
  return false;
}

/* [keys] leader = "<key>" and "leader+<key>" = "<command>". After the
   leader, the next key (within leader_timeout ms) picks the command; mouse
   and focus events do not count. Returns true if the key was used. */
static bool g_leader_pending;
static struct timespec g_leader_at;

static bool run_leader(int key) {
  if (!E.cfg.leader_key) return false;
  if (key == KEY_FOCUS_IN || key == KEY_FOCUS_OUT ||
      (key >= KEY_MOUSE_LEFT && key <= KEY_MOUSE_UP))
    return false;
  if (!g_leader_pending) {
    if (key != E.cfg.leader_key) return false;
    g_leader_pending = true;
    get_time(&g_leader_at);
    render_set_status(&E.render, "Leader: press a key (Esc cancels)");
    return true;
  }
  g_leader_pending = false;
  if (ms_since(&g_leader_at) > E.cfg.leader_timeout) {
    render_set_status(&E.render, "");
    return false;                 /* too late: an ordinary key */
  }
  if (key == KEY_ESC) {
    render_set_status(&E.render, "Leader cancelled");
    return true;
  }
  for (int i = 0; i < E.cfg.leader_count; i++) {
    if (E.cfg.leader_keys[i].key != key) continue;
    const char *cmd = E.cfg.leader_keys[i].command;
    render_set_status(&E.render, "");
    if (!strcasecmp(cmd, "none")) return true;
    PaletteCommand *pc = find_palette_command(cmd);
    if (!pc || !pc->action)
      render_set_status(&E.render, "[keys] %s: no command named \"%s\" (see Ctrl+P)",
                        E.cfg.leader_keys[i].name, cmd);
    else
      pc->action(pc->ctx);
    return true;
  }
  render_set_status(&E.render, "Leader: nothing is bound to that key");
  return true;
}

/* One message about a bad config, or NULL. Written to `out`. */
static bool config_problem(char *out, size_t cap) {
  if (E.cfg.load_warning[0]) {
    snprintf(out, cap, "%s", E.cfg.load_warning);
    return true;
  }
  if (E.cfg.modal_ignored) {
    snprintf(out, cap, "modal = true is ignored: Vim-style modal mode was removed (see [keys])");
    return true;
  }
  for (int i = 0; i < E.cfg.key_count; i++) {
    const char *cmd = E.cfg.keys[i].command;
    if (strcasecmp(cmd, "none") && !find_palette_command(cmd)) {
      snprintf(out, cap, "[keys] %s: no command named \"%s\" (see Ctrl+P)",
               E.cfg.keys[i].name, cmd);
      return true;
    }
  }
  for (int i = 0; i < E.cfg.leader_count; i++) {
    const char *cmd = E.cfg.leader_keys[i].command;
    if (strcasecmp(cmd, "none") && !find_palette_command(cmd)) {
      snprintf(out, cap, "[keys] %s: no command named \"%s\" (see Ctrl+P)",
               E.cfg.leader_keys[i].name, cmd);
      return true;
    }
  }
  if (E.cfg.leader_count > 0 && !E.cfg.leader_key) {
    snprintf(out, cap, "[keys] leader+... bindings need a leader key, e.g. leader = \"Alt+Space\"");
    return true;
  }
  return false;
}

static void report_config_loaded(bool reloaded) {
  char msg[256];
  if (config_problem(msg, sizeof(msg))) render_set_status(&E.render, "%s", msg);
  else if (reloaded) render_set_status(&E.render, "config reloaded");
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

void lsp_flush_active_buffer(void) {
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

/* ══════════════════════════════════════════════════════════════
   Editing commands built on textops (indent, comments, lines, brackets)
   ══════════════════════════════════════════════════════════════ */

/* Replace [start, start+old_len) with new text as ONE undo step, and tell
   collaborators. Returns false if nothing changed. */
static bool replace_range_undoable(size_t start, size_t old_len,
                                   const char *new_text, size_t new_len) {
  char *old = malloc(old_len + 1);
  if (!old) return false;
  size_t got = buffer_read_range(E.buf, start, old, old_len);
  old[got] = '\0';
  if (got == new_len && memcmp(old, new_text, new_len) == 0) {
    free(old);
    return false;
  }
  /* The collaboration protocol carries one small edit per message (see
     send_collab_op); refuse rather than silently desynchronize peers. */
  if (E.collab_active && (got > 512 || new_len > 512)) {
    free(old);
    render_set_status(&E.render, "Edit too large while co-editing (limit 512 bytes per change)");
    return false;
  }
  undo_record_replace(&E.undo, start, old, got, new_text, new_len, E.cx, E.cy);
  buffer_delete(E.buf, start, got);
  buffer_insert(E.buf, start, new_text, new_len);
  if (got) send_collab_op((int)start, false, old, (int)got);
  if (new_len) send_collab_op((int)start, true, new_text, (int)new_len);
  free(old);
  mark_modified();
  E.render.full_redraw = true;
  return true;
}

/* Apply a whole-document transformation by replacing only the slice that
   differs (common prefix/suffix trimmed). One undo step. */
static bool apply_text_minimal(const char *old, size_t old_len,
                               const char *neu, size_t new_len) {
  size_t p = 0;
  while (p < old_len && p < new_len && old[p] == neu[p]) p++;
  size_t so = old_len, sn = new_len;
  while (so > p && sn > p && old[so - 1] == neu[sn - 1]) { so--; sn--; }
  if (so == p && sn == p) return false;
  return replace_range_undoable(p, so - p, neu + p, sn - p);
}

/* Lines covered by the selection (or the cursor line). A selection that
   ends at column 0 of a later line does not include that line. */
static void selection_lines(int *first, int *last) {
  if (!E.selection_active) {
    *first = *last = E.cy;
    return;
  }
  int a = E.anchor_cy, b = E.cy, acx = E.anchor_cx, bcx = E.cx;
  if (a > b || (a == b && acx > bcx)) {
    int t = a; a = b; b = t;
    t = acx; acx = bcx; bcx = t;
  }
  if (b > a && bcx == 0) b--;
  *first = a;
  *last = b;
}

/* Byte range of whole lines [first,last] without the final newline. */
static void line_block_range(int first, int last, size_t *start, size_t *len) {
  size_t lc = buffer_line_count(E.buf);
  size_t s = buffer_line_to_offset(E.buf, (size_t)first);
  size_t e = (size_t)last + 1 < lc ? buffer_line_to_offset(E.buf, (size_t)last + 1) - 1
                                   : buffer_total_len(E.buf);
  *start = s;
  *len = e >= s ? e - s : 0;
}

static char *read_range(size_t start, size_t len) {
  char *t = malloc(len + 1);
  if (!t) return NULL;
  size_t got = buffer_read_range(E.buf, start, t, len);
  t[got] = '\0';
  return t;
}

/* Run `fn` over the selected lines, keep them selected afterwards. */
static void transform_selected_lines(char *(*fn)(const char *, size_t, size_t *),
                                     const char *done_msg) {
  int first, last;
  selection_lines(&first, &last);
  size_t start, len;
  line_block_range(first, last, &start, &len);
  char *block = read_range(start, len);
  if (!block) return;
  size_t out_len = 0;
  char *out = fn(block, len, &out_len);
  if (!out) {
    free(block);
    return;
  }
  bool had_selection = E.selection_active;
  int old_line_len = line_len(E.buf, E.cy);
  if (replace_range_undoable(start, len, out, out_len)) {
    if (had_selection) {
      E.anchor_cy = first;
      E.anchor_cx = 0;
      E.cy = last;
      E.cx = line_len(E.buf, last);
      E.selection_active = true;
    } else {
      E.cx += line_len(E.buf, E.cy) - old_line_len;
      clamp_cx(&E.cx, E.cy);
    }
    if (done_msg) render_set_status(&E.render, "%s", done_msg);
  }
  free(out);
  free(block);
}

static char *shift_in_cb(const char *t, size_t n, size_t *o) {
  return textops_shift_lines(t, n, false, indent_width(), indent_with_spaces(), o);
}
static char *shift_out_cb(const char *t, size_t n, size_t *o) {
  return textops_shift_lines(t, n, true, indent_width(), indent_with_spaces(), o);
}
static char *comment_cb(const char *t, size_t n, size_t *o) {
  return textops_toggle_comment(t, n, lang_for_path(E.filepath), o);
}

static void cmd_indent_lines(void *ctx) { (void)ctx; transform_selected_lines(shift_in_cb, NULL); }
static void cmd_dedent_lines(void *ctx) { (void)ctx; transform_selected_lines(shift_out_cb, NULL); }

static void cmd_toggle_comment(void *ctx) {
  (void)ctx;
  const LangInfo *li = lang_for_path(E.filepath);
  if (!li->line_comment && !li->block_open) {
    render_set_status(&E.render, "No comment syntax known for %s files", li->id);
    return;
  }
  transform_selected_lines(comment_cb, NULL);
}

static void move_lines(bool up) {
  int first, last;
  selection_lines(&first, &last);
  char *text = buffer_get_text(E.buf);
  if (!text) return;
  size_t len = strlen(text), out_len = 0;
  char *out = textops_move_lines(text, len, first, last, up, &out_len);
  if (out && apply_text_minimal(text, len, out, out_len)) {
    int d = up ? -1 : 1;
    E.cy += d;
    if (E.selection_active) E.anchor_cy += d;
    clamp_cx(&E.cx, E.cy);
  }
  free(out);
  free(text);
}

static void cmd_move_line_up(void *ctx) { (void)ctx; move_lines(true); }
static void cmd_move_line_down(void *ctx) { (void)ctx; move_lines(false); }

/* Matching bracket for the cursor; returns false if none. */
static bool find_bracket_pair(int *at_line, int *at_col, int *m_line, int *m_col) {
  size_t len = buffer_total_len(E.buf);
  if (len == 0 || len > 4 * 1024 * 1024) return false;
  char *text = buffer_get_text(E.buf);
  if (!text) return false;
  size_t off = buffer_get_offset(E.buf, E.cx, E.cy);
  long at = -1;
  long m = textops_match_bracket(text, len, off, &at);
  free(text);
  if (m < 0 || at < 0) return false;
  offset_to_rowcol((size_t)at, at_line, at_col);
  offset_to_rowcol((size_t)m, m_line, m_col);
  return true;
}

static void cmd_jump_bracket(void *ctx) {
  (void)ctx;
  int al, ac, ml, mc;
  if (!find_bracket_pair(&al, &ac, &ml, &mc)) {
    render_set_status(&E.render, "No bracket pair at the cursor");
    return;
  }
  E.cy = ml;
  E.cx = mc;
  clamp_cx(&E.cx, E.cy);
  E.render.full_redraw = true;
}

/* Smart Enter (single cursor): keep indent, indent after an opener,
   split "{|}", and drop trailing spaces left of the cursor. */
static void smart_enter(void) {
  char *line = buffer_get_line(E.buf, E.cy);
  if (!line) return;
  size_t ll = strlen(line);
  size_t trim = 0;
  TextInsert ins = textops_smart_newline(line, ll, (size_t)E.cx,
                                         lang_for_path(E.filepath), indent_width(),
                                         indent_with_spaces(), &trim);
  free(line);
  if (!ins.text) return;
  size_t pos = buffer_get_offset(E.buf, E.cx, E.cy);
  size_t start = pos - trim;
  if (replace_range_undoable(start, trim, ins.text, ins.len)) {
    offset_to_rowcol(start + ins.cursor, &E.cy, &E.cx);
  }
  free(ins.text);
}

/* After typing a closer on an otherwise blank line, line it up with the
   block it closes. Called with the closer already inserted. */
static void reindent_closer_line(void) {
  char *line = buffer_get_line(E.buf, E.cy);
  if (!line) return;
  size_t ll = strlen(line);
  if (ll == 0 || (size_t)E.cx != ll) { free(line); return; }
  char closer = line[ll - 1];
  if (closer != '}' && closer != ')' && closer != ']') { free(line); return; }
  /* nearest non-blank line above */
  char *above = NULL;
  for (int y = E.cy - 1; y >= 0 && !above; y--) {
    char *l = buffer_get_line(E.buf, y);
    if (l && textops_indent_bytes(l, strlen(l)) < strlen(l)) above = l;
    else free(l);
  }
  int target = textops_closer_indent(line, ll - 1, above, above ? strlen(above) : 0,
                                     indent_width());
  free(above);
  size_t cur = textops_indent_bytes(line, ll - 1);
  free(line);
  if (target < 0) return;
  char *ind = textops_make_indent(target, indent_width(), indent_with_spaces());
  if (!ind) return;
  size_t start = buffer_line_to_offset(E.buf, (size_t)E.cy);
  if (replace_range_undoable(start, cur, ind, strlen(ind)))
    E.cx = (int)strlen(ind) + 1;
  free(ind);
}

/* ══════════════════════════════════════════════════════════════
   Find / replace bar
   ══════════════════════════════════════════════════════════════ */

static size_t cursor_offset(void) {
  return buffer_get_offset(E.buf, E.cx, E.cy);
}

/* Bring the match list up to date with the buffer (cheap when nothing
   changed: the text is only read when the cache key is stale). */
static void find_refresh(void) {
  if (!findbar_stale(&E.find, E.buf->identity, E.buf->revision)) return;
  char *text = buffer_get_text(E.buf);
  if (!text) return;
  findbar_search(&E.find, text, strlen(text), E.buf->identity, E.buf->revision);
  free(text);
}

/* Make match `idx` current: select it and scroll it into view. */
static void find_goto(long idx) {
  if (idx < 0 || idx >= E.find.stored) {
    E.find.current = -1;
    return;
  }
  E.find.current = idx;
  TextMatch m = E.find.matches[idx];
  offset_to_rowcol(m.start, &E.anchor_cy, &E.anchor_cx);
  offset_to_rowcol(m.start + m.len, &E.cy, &E.cx);
  E.selection_active = m.len > 0;
  E.render.full_redraw = true;
}

/* Step to the next (+1) or previous (-1) match, wrapping. */
static void find_step(int dir) {
  long n = E.find.stored;
  if (n <= 0) {
    if (E.find.find_len)
      render_set_status(&E.render, "No results for \"%s\"", E.find.find);
    return;
  }
  long idx = E.find.current;
  if (idx < 0) {
    idx = findbar_nearest(&E.find, cursor_offset());
    if (dir < 0) idx = (idx - 1 + n) % n;
  } else {
    idx = (idx + dir + n) % n;
  }
  find_goto(idx);
}

/* Seed text for a new search: a single-line selection, else (when there
   is no previous query) the word under the cursor. */
static char *find_seed(void) {
  if (E.selection_active) {
    size_t a = buffer_get_offset(E.buf, E.anchor_cx, E.anchor_cy);
    size_t b = cursor_offset();
    size_t s0 = a < b ? a : b, s1 = a < b ? b : a;
    if (s1 > s0 && s1 - s0 < FINDBAR_FIELD_MAX) {
      char *t = read_range(s0, s1 - s0);
      if (t && !strchr(t, '\n')) return t;
      free(t);
    }
    return NULL;
  }
  if (E.find.find_len > 0) return NULL;
  char *line = buffer_get_line(E.buf, E.cy);
  if (!line) return NULL;
  size_t len = strlen(line), cx = (size_t)E.cx;
  if (cx > len) cx = len;
  size_t s0 = cx, s1 = cx;
  while (s0 > 0) {
    size_t p = utf8_prev(line, len, s0);
    if (!utf8_is_word_at(line, len, p)) break;
    s0 = p;
  }
  while (s1 < len && utf8_is_word_at(line, len, s1)) s1 = utf8_next(line, len, s1);
  char *w = NULL;
  if (s1 > s0 && s1 - s0 < FINDBAR_FIELD_MAX) {
    w = malloc(s1 - s0 + 1);
    if (w) {
      memcpy(w, line + s0, s1 - s0);
      w[s1 - s0] = '\0';
    }
  }
  free(line);
  return w;
}

static void open_find_bar(bool replace) {
  char *seed = find_seed();
  bool was_open = E.find.open;
  findbar_open(&E.find, replace, seed);
  free(seed);
  if (!was_open || E.find.current < 0) {
    E.find_origin = cursor_offset();
    if (E.selection_active) {
      size_t a = buffer_get_offset(E.buf, E.anchor_cx, E.anchor_cy);
      if (a < E.find_origin) E.find_origin = a;
    }
    E.find.current = -1;
    find_refresh();
    if (E.find.find_len) find_goto(findbar_nearest(&E.find, E.find_origin));
  }
  E.render.full_redraw = true;
}

static void cmd_find(void *ctx) { (void)ctx; open_find_bar(false); }
static void cmd_find_replace(void *ctx) { (void)ctx; open_find_bar(true); }

static void find_close(void) {
  findbar_close(&E.find);
  E.render.full_redraw = true;
}

/* Replace the current match and move to the following one. */
static void find_replace_current(void) {
  find_refresh();
  long idx = E.find.current;
  if (idx < 0 || idx >= E.find.stored) {
    /* First Enter only shows the match that would be replaced. */
    find_step(1);
    return;
  }
  TextMatch m = E.find.matches[idx];
  char *text = buffer_get_text(E.buf);
  if (!text) return;
  size_t rl = 0;
  char *rep = textops_expand_replacement(text, strlen(text), m, E.find.find, E.find.repl,
                                         E.find.flags, &rl);
  free(text);
  if (!rep) return;
  bool done = replace_range_undoable(m.start, m.len, rep, rl);
  free(rep);
  if (!done) return;
  E.find.current = -1;
  find_refresh();
  long n = E.find.stored;
  if (n <= 0) {
    E.selection_active = false;
    offset_to_rowcol(m.start + rl, &E.cy, &E.cx);
    render_set_status(&E.render, "Replaced the last match");
    return;
  }
  /* Next match at or after the end of the inserted text (so a replacement
     that contains the query is not matched again). */
  find_goto(findbar_nearest(&E.find, m.start + rl));
}

static void find_replace_all(void) {
  char *text = buffer_get_text(E.buf);
  if (!text) return;
  size_t len = strlen(text), out_len = 0;
  long count = 0;
  char err[128];
  char *out = textops_replace_all(text, len, E.find.find, E.find.repl, E.find.flags,
                                  &out_len, &count, err, sizeof(err));
  if (!out) {
    render_set_status(&E.render, "Replace all failed: %s", err[0] ? err : "out of memory");
    free(text);
    return;
  }
  if (count == 0) {
    render_set_status(&E.render, "No results for \"%s\"", E.find.find);
  } else {
    int cy = E.cy, cx = E.cx;
    if (!apply_text_minimal(text, len, out, out_len)) {
      free(out);
      free(text);
      return; /* status already explains why */
    }
    E.selection_active = false;
    E.cy = cy;
    E.cx = cx;
    size_t lc = buffer_line_count(E.buf);
    if (lc && (size_t)E.cy >= lc) E.cy = (int)lc - 1;
    clamp_cx(&E.cx, E.cy);
    E.find.current = -1;
    render_set_status(&E.render, "Replaced %ld occurrence%s (one undo step)", count,
                      count == 1 ? "" : "s");
  }
  free(out);
  free(text);
}

/* Returns true when the key was used by the bar. */
static bool handle_find_key(int key) {
  FindBarAction a = findbar_handle_key(&E.find, key);
  switch (a) {
  case FB_PASS:
    return false;
  case FB_NONE:
    break;
  case FB_QUERY_CHANGED:
    E.find.current = -1;
    find_refresh();
    if (E.find.find_len && E.find.stored > 0)
      find_goto(findbar_nearest(&E.find, E.find_origin));
    else if (E.find.find_len == 0)
      E.selection_active = false;
    break;
  case FB_NEXT:
    find_refresh();
    find_step(1);
    break;
  case FB_PREV:
    find_refresh();
    find_step(-1);
    break;
  case FB_REPLACE:
    find_replace_current();
    break;
  case FB_REPLACE_ALL:
    find_replace_all();
    break;
  case FB_CLOSE:
    find_close();
    break;
  }
  E.render.full_redraw = true;
  return true;
}

static bool entry_modified(int i);
static void close_active_buffer_now(void);

/* ══════════════════════════════════════════════════════════════
   Project search and the results panel
   ══════════════════════════════════════════════════════════════ */

/* Top of the project: the git work tree containing the active file (or the
   current directory), else that directory itself. */
void project_root(char *out, size_t cap) {
  char start[PATH_MAX];
  if (E.filepath && forge_path_is_abs(E.filepath)) {
    snprintf(start, sizeof(start), "%s", E.filepath);
    char *slash = strrchr(start, '/');
    if (slash && slash != start) *slash = '\0';
    else snprintf(start, sizeof(start), "/");
  } else if (!getcwd(start, sizeof(start))) {
    snprintf(start, sizeof(start), ".");
  }
  char dir[PATH_MAX];
  snprintf(dir, sizeof(dir), "%s", start);
  for (;;) {
    char probe[PATH_MAX + 8];
    snprintf(probe, sizeof(probe), "%s/.git", dir);
    if (access(probe, F_OK) == 0) {
      snprintf(out, cap, "%s", dir);
      return;
    }
    char *slash = strrchr(dir, '/');
    if (!slash || slash == dir) break;
    *slash = '\0';
  }
  snprintf(out, cap, "%s", start);
}

Rect editor_content_rect(void) { return g_content_rect; }

/* Open path (absolute, or relative to root) at 1-based line/col. */
bool goto_location(const char *root, const char *path, int line, int col) {
  char full[PATH_MAX];
  if (forge_path_is_abs(path)) snprintf(full, sizeof(full), "%s", path);
  else snprintf(full, sizeof(full), "%s/%s", root, path);
  char abs_target[PATH_MAX];
  if (!realpath(full, abs_target)) {
    render_set_status(&E.render, "Cannot open %s", full);
    return false;
  }
  char cur[PATH_MAX];
  bool same = E.filepath && realpath(E.filepath, cur) && strcmp(cur, abs_target) == 0;
  if (!same) {
    open_file_at_path(abs_target);
    if (!E.filepath || !realpath(E.filepath, cur) || strcmp(cur, abs_target) != 0)
      return false;
  }
  size_t lc = buffer_line_count(E.buf);
  int y = line - 1;
  if (y < 0) y = 0;
  if (lc && (size_t)y >= lc) y = (int)lc - 1;
  E.cy = y;
  /* rg reports byte columns, which is what the buffer uses. */
  E.cx = col > 0 ? col - 1 : 0;
  clamp_cx(&E.cx, E.cy);
  E.selection_active = false;
  E.render.full_redraw = true;
  return true;
}

static void results_open_selected(void) {
  LocList *ll = &E.results;
  if (ll->count <= 0) return;
  LocItem *it = &ll->items[ll->selected];
  if (goto_location(ll->root, it->path, it->line, it->col)) {
    /* Highlight the hit in this file if the find bar is in use. */
    render_set_status(&E.render, "%d of %d: %s:%d", ll->selected + 1, ll->count,
                      it->path, it->line);
  }
}

void results_close(void) {
  E.results.visible = false;
  if (focus_is("results")) focus_editor();
  E.render.full_redraw = true;
}

/* Returns true when the key was used by the panel. */
static bool handle_results_key(int key) {
  if (key == KEY_F4) {
    if (!E.results.visible || E.results.count == 0) {
      render_set_status(&E.render, "No search results (Alt+F searches the project)");
      return true;
    }
    if (loclist_step(&E.results, 1)) results_open_selected();
    E.render.full_redraw = true;
    return true;
  }
  if (!focus_is("results")) return false;
  LocListAction a = loclist_handle_key(&E.results, key);
  switch (a) {
  case LL_PASS:
    return false;
  case LL_OPEN:
    results_open_selected();
    focus_editor();
    break;
  case LL_CLOSE:
    results_close();
    break;
  case LL_UNFOCUS:
    focus_editor();
    break;
  case LL_NONE:
    break;
  }
  E.render.full_redraw = true;
  return true;
}

static void run_project_search(const char *query) {
  char root[PATH_MAX];
  project_root(root, sizeof(root));
  snprintf(E.project_query, sizeof(E.project_query), "%s", query);
  bool regex = E.find.flags & TEXTOPS_REGEX;
  bool cased = E.find.flags & TEXTOPS_CASE;
  render_set_status(&E.render, "Searching %s ...", root);
  char err[256];
  int n = loclist_search(&E.results, root, query, regex, cased, 15000, err, sizeof(err));
  snprintf(E.results.title, sizeof(E.results.title), "Search \"%s\"%s%s", query,
           regex ? " (regex)" : "", cased ? " (case)" : "");
  if (n < 0) {
    results_close();
    render_set_status(&E.render, "Project search failed: %s", err);
    return;
  }
  E.results.visible = true;
  if (n > 0) focus_panel("results");
  E.render.full_redraw = true;
  const char *base = strrchr(root, '/');
  render_set_status(&E.render, "%d result%s in %s%s%s", n, n == 1 ? "" : "s",
                    base ? base + 1 : root, E.results.truncated ? " (truncated)" : "",
                    err[0] ? " — " : "");
  if (err[0]) render_set_status(&E.render, "%d results, %s", n, err);
}

static void cmd_search_project(void *ctx) {
  (void)ctx;
  char *seed = find_seed();
  const char *initial = seed && seed[0] ? seed
                      : E.project_query[0] ? E.project_query
                      : E.find.find;
  prompt_open_text(&E.prompt, PK_PROJECT_SEARCH, 0,
                   (E.find.flags & TEXTOPS_REGEX) ? "Search project (regex):" : "Search project:",
                   initial);
  free(seed);
}

static void cmd_focus_results(void *ctx) {
  (void)ctx;
  if (E.results.count == 0 && !E.results.visible) {
    render_set_status(&E.render, "No search results yet (Alt+F searches the project)");
    return;
  }
  E.results.visible = true;
  focus_panel("results");
  E.render.full_redraw = true;
}

static void play_macro_times(int times);
static void explorer_prompt_result(PromptResult res);
static void move_panel_choice(char c);

static void git_commit_submit(const char *message);
static void git_new_branch_submit(const char *name);

static bool handle_prompt_extra(PromptResult res) {
  switch (E.prompt.kind) {
  case PK_PROJECT_SEARCH:
    if (res == PROMPT_RESULT_SUBMIT && E.prompt.input[0])
      run_project_search(E.prompt.input);
    return true;
  case PK_EX_NEW_FILE:
  case PK_EX_NEW_DIR:
  case PK_EX_RENAME:
  case PK_EX_DELETE:
    explorer_prompt_result(res);
    return true;
  case PK_MOVE_PANEL:
    if (res == PROMPT_RESULT_CHOICE) move_panel_choice(E.prompt.choice);
    return true;
  case PK_RENAME:
    if (res == PROMPT_RESULT_SUBMIT) rename_submit(E.prompt.input);
    return true;
  case PK_RENAME_CONFIRM:
    rename_confirm(res);
    return true;
  case PK_GIT_COMMIT:
    if (res == PROMPT_RESULT_SUBMIT) git_commit_submit(E.prompt.input);
    return true;
  case PK_GIT_NEW_BRANCH:
    if (res == PROMPT_RESULT_SUBMIT) git_new_branch_submit(E.prompt.input);
    return true;
  case PK_INVITE_ACCEPT:
    if (res == PROMPT_RESULT_SUBMIT) invite_accept_submit(E.prompt.input);
    return true;
  case PK_PING_REPLY:
    if (res == PROMPT_RESULT_SUBMIT) ping_reply_submit(E.prompt.input);
    return true;
  case PK_MACRO_TIMES:
    if (res == PROMPT_RESULT_SUBMIT) {
      long n = strtol(E.prompt.input, NULL, 10);
      if (n < 1 || n > 100000)
        render_set_status(&E.render, "Enter a number from 1 to 100000");
      else
        play_macro_times((int)n);
    }
    return true;
  }
  return false;
}

/* ── Keyboard macros ───────────────────────────────────────── */

static void cmd_macro_record(void *ctx) {
  (void)ctx;
  if (!E.macro.recording) {
    macro_start(&E.macro);
    render_set_status(&E.render, "Recording macro — Alt+Q to stop");
  } else {
    int n = macro_stop(&E.macro);
    if (n == 0)
      render_set_status(&E.render, "Empty recording; the previous macro is kept");
    else
      render_set_status(&E.render, "Recorded %d key%s — Alt+P to play", n, n == 1 ? "" : "s");
  }
  E.render.full_redraw = true;
}

static void play_macro_times(int times) {
  if (E.macro.recording) {
    render_set_status(&E.render, "Stop recording (Alt+Q) before playing");
  } else if (!macro_play(&E.macro, times)) {
    render_set_status(&E.render, "No macro recorded (Alt+Q starts recording)");
  } else {
    render_set_status(&E.render, "Played macro%s", times > 1 ? "s" : "");
  }
}

static void cmd_macro_play(void *ctx) { (void)ctx; play_macro_times(1); }

static void cmd_macro_play_n(void *ctx) {
  (void)ctx;
  prompt_open_text(&E.prompt, PK_MACRO_TIMES, 0, "Play macro how many times:", "10");
}

/* ══════════════════════════════════════════════════════════════
   Dock widgets: tab bar, explorer, guild, references, results, timeline
   ══════════════════════════════════════════════════════════════ */


bool focus_is(const char *id) { return strcmp(E.focus, id) == 0; }

static char g_last_panel[32];    /* last focused panel, for Move/Grow */

static void sync_focus_flags(void) {
  E.explorer.focused = focus_is("explorer");
  E.results.focused = focus_is("results");
  E.problems.focused = focus_is("diagnostics");
}

void focus_panel(const char *id) {
  snprintf(E.focus, sizeof(E.focus), "%s", id ? id : "");
  if (E.focus[0]) snprintf(g_last_panel, sizeof(g_last_panel), "%s", E.focus);
  sync_focus_flags();
  E.render.full_redraw = true;
}

void focus_editor(void) { focus_panel(""); }

static bool dock_widget_active(const char *id, Dock side, int *pref, void *ud) {
  (void)ud;
  bool vertical = side == DOCK_LEFT || side == DOCK_RIGHT;
  if (!strcmp(id, "tabs")) {
    *pref = vertical ? 24 : -1;
    return E.buffer_count > 1 || E.cfg.always_show_tabs;
  }
  if (!strcmp(id, "explorer")) {
    *pref = vertical ? 30 : 12;
    return E.explorer.visible;
  }
  if (!strcmp(id, "guild")) {
    *pref = vertical ? 36 : 12;
    return E.guild_panel_visible;
  }
  if (!strcmp(id, "references")) {
    *pref = vertical ? 50 : REFS_PANEL_HEIGHT;
    return E.refs_panel_visible && E.lsp && E.lsp->references.count > 0;
  }
  if (!strcmp(id, "results")) {
    *pref = vertical ? 50 : LOCLIST_HEIGHT;
    return E.results.visible;
  }
  if (!strcmp(id, "diagnostics")) {
    *pref = vertical ? 50 : LOCLIST_HEIGHT;
    return E.problems.visible;
  }
  if (!strcmp(id, "plugin")) {
    *pref = vertical ? 36 : (E.plugin_panel.count + 1 < 12 ? E.plugin_panel.count + 1 : 12);
    return E.plugin_panel.count > 0;
  }
  if (!strcmp(id, "undo_history")) {
    *pref = vertical ? 40 : 10;
    return E.undo_panel.visible;
  }
  if (!strcmp(id, "timeline")) {
    *pref = vertical ? 40 : -TIMELINE_HEIGHT;
    return E.cfg.git_timeline && E.git.timeline_visible && E.git.commit_count > 0;
  }
  return false;
}

/* ── Tab bar ─────────────────────────────────────────────── */

static int g_tab_hit_start[MAX_BUFFERS], g_tab_hit_end[MAX_BUFFERS]; /* cols or rows */
static bool g_tab_hit_vertical;

static void tab_label(int i, char *out, size_t cap) {
  const char *fp = E.buffers[i].filepath;
  const char *name;
  if (fp[0]) {
    name = strrchr(fp, '/');
    name = name ? name + 1 : fp;
  } else {
    name = E.buffers[i].scratch_title[0] ? E.buffers[i].scratch_title : "[scratch]";
  }
  bool modified = i == E.active_buf ? E.modified : E.buffers[i].modified;
  snprintf(out, cap, " %s%s ", name, modified ? " \xe2\x97\x8f" : "");
}

static void render_tabs_widget(Rect rc) {
  ForgeTheme *t = &E.theme;
  char buf[8192];
  int blen = 0;
#define TB(...) do { int _n = snprintf(buf + blen, sizeof(buf) - (size_t)blen, __VA_ARGS__); \
                     if (_n > 0 && blen + _n < (int)sizeof(buf)) blen += _n; } while (0)
  for (int i = 0; i < MAX_BUFFERS; i++) g_tab_hit_start[i] = g_tab_hit_end[i] = -1;
  g_tab_hit_vertical = rc.h > 1 && rc.w < E.terminal_cols;
  if (g_tab_hit_vertical) {
    /* One tab per row */
    int first = E.active_buf >= rc.h ? E.active_buf - rc.h + 1 : 0;
    for (int r = 0; r < rc.h; r++) {
      int i = first + r;
      TB("\x1b[%d;%dH", rc.row + r, rc.col);
      bool active = i == E.active_buf;
      ThemeColor bg = active ? t->bg : t->gutter_bg;
      ThemeColor fg = active ? t->statusbar_accent : t->gutter_fg;
      TB("\x1b[38;2;%u;%u;%um\x1b[48;2;%u;%u;%um%s", fg.r, fg.g, fg.b, bg.r, bg.g, bg.b,
         active ? "\x1b[1m" : "");
      int used = 0;
      if (i < E.buffer_count) {
        char label[96];
        tab_label(i, label, sizeof(label));
        int lw = (int)utf8_display_width(label, strlen(label));
        if (lw > rc.w) lw = rc.w;
        size_t lb = utf8_byte_col(label, strlen(label), (size_t)lw);
        TB("%.*s", (int)lb, label);
        used = lw;
        g_tab_hit_start[i] = rc.row + r;
        g_tab_hit_end[i] = rc.row + r;
      }
      for (; used < rc.w; used++) TB(" ");
      TB("\x1b[0m");
    }
  } else {
    TB("\x1b[%d;%dH", rc.row, rc.col);
    /* Scroll so the active tab is visible */
    int widths[MAX_BUFFERS];
    for (int i = 0; i < E.buffer_count; i++) {
      char label[96];
      tab_label(i, label, sizeof(label));
      widths[i] = (int)utf8_display_width(label, strlen(label)) + 1;
    }
    int first = 0, span = 0;
    for (int i = first; i <= E.active_buf; i++) span += widths[i];
    while (span > rc.w && first < E.active_buf) span -= widths[first++];
    int used = 0;
    if (first > 0) {
      TB("\x1b[38;2;%u;%u;%um\x1b[48;2;%u;%u;%um\xe2\x80\xb9", t->gutter_fg.r, t->gutter_fg.g,
         t->gutter_fg.b, t->gutter_bg.r, t->gutter_bg.g, t->gutter_bg.b);
      used = 1;
    }
    for (int i = first; i < E.buffer_count && used < rc.w; i++) {
      char label[96];
      tab_label(i, label, sizeof(label));
      bool active = i == E.active_buf;
      ThemeColor bg = active ? t->bg : t->gutter_bg;
      ThemeColor fg = active ? t->statusbar_accent : t->gutter_fg;
      TB("\x1b[38;2;%u;%u;%um\x1b[48;2;%u;%u;%um%s", fg.r, fg.g, fg.b, bg.r, bg.g, bg.b,
         active ? "\x1b[1m" : "\x1b[22m");
      int lw = widths[i] - 1;
      int room = rc.w - used;
      if (lw > room) lw = room;
      size_t lb = utf8_byte_col(label, strlen(label), (size_t)lw);
      TB("%.*s", (int)lb, label);
      g_tab_hit_start[i] = rc.col + used;
      used += lw;
      g_tab_hit_end[i] = rc.col + used - 1;
      if (used < rc.w) {
        TB("\x1b[22m\x1b[38;2;%u;%u;%um\x1b[48;2;%u;%u;%um\xe2\x94\x82", t->gutter_fg.r,
           t->gutter_fg.g, t->gutter_fg.b, t->gutter_bg.r, t->gutter_bg.g, t->gutter_bg.b);
        used++;
      }
    }
    TB("\x1b[22m\x1b[48;2;%u;%u;%um", t->gutter_bg.r, t->gutter_bg.g, t->gutter_bg.b);
    for (; used < rc.w; used++) TB(" ");
    TB("\x1b[0m");
  }
#undef TB
  if (blen > 0) (void)write(STDOUT_FILENO, buf, (size_t)blen);
}

/* ── Explorer support ────────────────────────────────────── */

static char g_ex_target[PATH_MAX];  /* path the pending explorer prompt acts on */

static long ms_between(const struct timespec *a, const struct timespec *b) {
  return ms_clamp((long long)(b->tv_sec - a->tv_sec) * 1000 + (b->tv_nsec - a->tv_nsec) / 1000000);
}

static void refresh_git_status(bool force) {
  if (!E.explorer.visible || !E.git.repo_open) return;
  struct timespec now;
  get_time(&now);
  if (!force && E.git_status_time.tv_sec && ms_between(&E.git_status_time, &now) < 3000)
    return;
  free(E.git_status);
  E.git_status = NULL;
  E.git_status_count = git_status_scan(&E.git, &E.git_status);
  if (E.git_status_count < 0) E.git_status_count = 0;
  E.git_status_time = now;
}

static unsigned explorer_git_status(const char *abs_path, bool dir, void *ud) {
  (void)ud;
  const char *wd = git_workdir(&E.git);
  if (!wd || E.git_status_count == 0) return 0;
  size_t wl = strlen(wd);
  if (strncmp(abs_path, wd, wl) != 0) return 0;
  const char *rel = abs_path + wl;
  size_t rl = strlen(rel);
  unsigned f = 0;
  for (int i = 0; i < E.git_status_count; i++) {
    const char *p = E.git_status[i].path;
    if (dir) {
      if (strncmp(p, rel, rl) == 0 && p[rl] == '/') f |= E.git_status[i].flags;
    } else if (strcmp(p, rel) == 0) {
      return E.git_status[i].flags;
    }
  }
  return f & ~GFS_STAGED; /* a folder is "changed", not "staged" */
}

static bool open_explorer_at(const char *root) {
  char dir[PATH_MAX];
  if (root) snprintf(dir, sizeof(dir), "%s", root);
  else project_root(dir, sizeof(dir));
  if (!explorer_open(&E.explorer, dir)) {
    render_set_status(&E.render, "Cannot open folder %s", dir);
    return false;
  }
  E.explorer.visible = true;
  if (E.filepath) explorer_reveal(&E.explorer, E.filepath);
  refresh_git_status(true);
  return true;
}

static void cmd_toggle_explorer(void *ctx) {
  (void)ctx;
  if (!E.explorer.visible) {
    if (open_explorer_at(NULL)) focus_panel("explorer");
  } else if (!focus_is("explorer")) {
    if (E.filepath) explorer_reveal(&E.explorer, E.filepath);
    focus_panel("explorer");
  } else {
    E.explorer.visible = false;
    focus_editor();
  }
  E.render.full_redraw = true;
}

/* A name typed in an explorer prompt: relative, no "..", no empty parts. */
static bool safe_relative_name(const char *name) {
  if (!name || !name[0] || name[0] == '/') return false;
  for (const char *p = name; *p;) {
    const char *slash = strchr(p, '/');
    size_t n = slash ? (size_t)(slash - p) : strlen(p);
    if (n == 0 || (n == 2 && p[0] == '.' && p[1] == '.') || (n == 1 && p[0] == '.'))
      return false;
    if (!slash) break;
    p = slash + 1;
  }
  return true;
}

static bool mkdirs_for(const char *path, bool include_last) {
  char tmp[PATH_MAX];
  snprintf(tmp, sizeof(tmp), "%s", path);
  for (char *p = tmp + 1; *p; p++) {
    if (*p != '/') continue;
    *p = '\0';
    if (mkdir(tmp, 0755) != 0 && errno != EEXIST) return false;
    *p = '/';
  }
  if (include_last && mkdir(tmp, 0755) != 0 && errno != EEXIST) return false;
  return true;
}

static void explorer_after_change(const char *reveal) {
  explorer_refresh(&E.explorer);
  if (reveal) explorer_reveal(&E.explorer, reveal);
  refresh_git_status(true);
  E.render.full_redraw = true;
}

static int buffer_index_for_path(const char *path) {
  for (int i = 0; i < E.buffer_count; i++) {
    const char *fp = i == E.active_buf && E.filepath ? E.filepath : E.buffers[i].filepath;
    if (fp && fp[0] && strcmp(fp, path) == 0) return i;
  }
  return -1;
}

static void explorer_prompt_result(PromptResult res) {
  int kind = E.prompt.kind;
  if (kind == PK_EX_DELETE) {
    if (res != PROMPT_RESULT_CHOICE || E.prompt.choice != 'y') return;
    struct stat st;
    if (lstat(g_ex_target, &st) != 0) return;
    int bi = buffer_index_for_path(g_ex_target);
    if (bi >= 0 && entry_modified(bi)) {
      render_set_status(&E.render, "%s has unsaved changes; save or close it first",
                        path_basename(g_ex_target));
      return;
    }
    int rc = S_ISDIR(st.st_mode) ? rmdir(g_ex_target) : unlink(g_ex_target);
    if (rc != 0) {
      render_set_status(&E.render, "Delete failed: %s%s", strerror(errno),
                        errno == ENOTEMPTY ? " (only empty folders are deleted here)" : "");
      return;
    }
    if (bi >= 0) {
      if (bi != E.active_buf) switch_buffer(bi);
      close_active_buffer_now();
    }
    render_set_status(&E.render, "Deleted %s", path_basename(g_ex_target));
    explorer_after_change(NULL);
    return;
  }
  if (res != PROMPT_RESULT_SUBMIT) return;
  const char *name = E.prompt.input;
  if (!safe_relative_name(name)) {
    render_set_status(&E.render, "Use a relative name without '..'");
    return;
  }
  char target[PATH_MAX];
  if (kind == PK_EX_RENAME) {
    char dir[PATH_MAX];
    snprintf(dir, sizeof(dir), "%s", g_ex_target);
    char *slash = strrchr(dir, '/');
    if (slash) *slash = '\0';
    if (snprintf(target, sizeof(target), "%s/%s", dir, name) >= (int)sizeof(target)) return;
    if (access(target, F_OK) == 0) {
      render_set_status(&E.render, "%s already exists", name);
      return;
    }
    if (!mkdirs_for(target, false) || rename(g_ex_target, target) != 0) {
      render_set_status(&E.render, "Rename failed: %s", strerror(errno));
      return;
    }
    /* Open buffers follow the file: close their old LSP documents, drop
       swap files keyed to the old name, then reload the active entry so
       its URI, language server and git state are rebuilt. */
    save_active_buffer();
    size_t ol = strlen(g_ex_target);
    bool active_moved = false;
    for (int i = 0; i < E.buffer_count; i++) {
      BufferEntry *be = &E.buffers[i];
      char *fp = be->filepath;
      if (strncmp(fp, g_ex_target, ol) != 0 || (fp[ol] != '\0' && fp[ol] != '/')) continue;
      char moved[sizeof(be->filepath)];
      if (snprintf(moved, sizeof(moved), "%s%s", target, fp + ol) >= (int)sizeof(moved))
        continue;
      LSPClient *client = i == E.active_buf ? E.lsp
                        : (be->lsp_session >= 0 && be->lsp_session < E.lsp_session_count
                               ? E.lsp_sessions[be->lsp_session].client : NULL);
      if (client && be->lsp_did_open_sent && be->file_uri[0])
        lsp_send_did_close(client, be->file_uri);
      be->lsp_did_open_sent = false;
      be->file_uri[0] = '\0';
      if (be->swap_written) {
        swap_remove(fp);
        be->swap_written = false;
      }
      snprintf(fp, sizeof(be->filepath), "%s", moved);
      file_stamp(fp, &be->disk_stamp);
      if (i == E.active_buf) active_moved = true;
    }
    if (active_moved) {
      E.lsp_did_open_sent = false;
      load_buffer(E.active_buf);
      git_reopen();
      if (g_plugin_ctx) g_plugin_ctx->buf = E.buf;
    }
    E.palette.files_loaded = false;
    render_set_status(&E.render, "Renamed to %s", name);
    explorer_after_change(target);
    return;
  }
  if (snprintf(target, sizeof(target), "%s/%s", g_ex_target, name) >= (int)sizeof(target))
    return;
  if (kind == PK_EX_NEW_DIR) {
    if (!mkdirs_for(target, true)) {
      render_set_status(&E.render, "Could not create %s: %s", name, strerror(errno));
      return;
    }
    explorer_after_change(target);
    return;
  }
  /* PK_EX_NEW_FILE */
  if (!mkdirs_for(target, false)) {
    render_set_status(&E.render, "Could not create folders for %s", name);
    return;
  }
  int fd = open(target, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0666);
  if (fd < 0) {
    render_set_status(&E.render, "Could not create %s: %s", name, strerror(errno));
    return;
  }
  close(fd);
  explorer_after_change(target);
  open_file_at_path(target);
  focus_editor();
}

static void explorer_action(ExplorerAction a) {
  const ExNode *sel = explorer_selected(&E.explorer);
  switch (a) {
  case EX_OPEN:
    if (sel && !sel->dir) {
      char path[PATH_MAX];
      snprintf(path, sizeof(path), "%s", sel->path);
      open_file_at_path(path);
      focus_editor();
    }
    break;
  case EX_NEW_FILE:
  case EX_NEW_DIR: {
    snprintf(g_ex_target, sizeof(g_ex_target), "%s", explorer_target_dir(&E.explorer));
    char label[PATH_MAX + 32];
    const char *base = strrchr(g_ex_target, '/');
    snprintf(label, sizeof(label), "New %s in %s/:", a == EX_NEW_DIR ? "folder" : "file",
             base && base[1] ? base + 1 : g_ex_target);
    prompt_open_text(&E.prompt, a == EX_NEW_DIR ? PK_EX_NEW_DIR : PK_EX_NEW_FILE, 0, label, "");
    break;
  }
  case EX_RENAME:
    if (!sel) break;
    snprintf(g_ex_target, sizeof(g_ex_target), "%s", sel->path);
    prompt_open_text(&E.prompt, PK_EX_RENAME, 0, "Rename to:", sel->name);
    break;
  case EX_DELETE: {
    if (!sel) break;
    snprintf(g_ex_target, sizeof(g_ex_target), "%s", sel->path);
    char msg[PATH_MAX + 64];
    snprintf(msg, sizeof(msg), "Delete %s%s?", sel->name, sel->dir ? "/ (must be empty)" : "");
    /* Cancel first: Enter must not delete. */
    prompt_open_choice(&E.prompt, PK_EX_DELETE, 0, msg, "n:Cancel|y:Delete");
    break;
  }
  case EX_REFRESH:
    explorer_after_change(NULL);
    break;
  case EX_CLOSE:
    E.explorer.visible = false;
    focus_editor();
    break;
  case EX_UNFOCUS:
    focus_editor();
    break;
  case EX_NONE:
  case EX_PASS:
    break;
  }
  E.render.full_redraw = true;
}

/* ── Drawing and focus cycling ───────────────────────────── */

static void render_plugin_panel(Rect rc);
static void render_undo_panel(Rect rc);
static void undo_panel_jump(void);

static void draw_docks(void) {
  for (int i = 0; i < g_layout.count; i++) {
    const PlacedWidget *pw = &g_layout.placed[i];
    Rect rc = pw->rect;
    if (rc.w <= 0 || rc.h <= 0) continue;
    if (!strcmp(pw->id, "tabs")) render_tabs_widget(rc);
    else if (!strcmp(pw->id, "explorer")) {
      E.explorer.border_left = pw->side == DOCK_RIGHT;
      explorer_render(&E.explorer, &E.theme, rc.row, rc.col, rc.w, rc.h,
                      explorer_git_status, NULL);
    }
    else if (!strcmp(pw->id, "guild")) render_guild_panel(rc);
    else if (!strcmp(pw->id, "references")) render_references_panel(rc);
    else if (!strcmp(pw->id, "results"))
      loclist_render(&E.results, &E.theme, rc.row, rc.col, rc.w, rc.h);
    else if (!strcmp(pw->id, "diagnostics"))
      loclist_render(&E.problems, &E.theme, rc.row, rc.col, rc.w, rc.h);
    else if (!strcmp(pw->id, "plugin"))
      render_plugin_panel(rc);
    else if (!strcmp(pw->id, "undo_history"))
      render_undo_panel(rc);
    else if (!strcmp(pw->id, "timeline"))
      render_timeline_at(&E.render, rc.row, rc.col, rc.w);
  }
  /* Dividers between side-by-side panes (stacked panes use their status bars) */
  if (E.split_view && !E.pane_zoom) {
    char d[64];
    for (int k = 0; k < g_pane_div_count; k++) {
      for (int r = 0; r < g_pane_divs[k].len; r++) {
        int n = snprintf(d, sizeof(d), "\x1b[%d;%dH\x1b[90m\xe2\x94\x82\x1b[0m",
                         g_pane_divs[k].row + r, g_pane_divs[k].col);
        if (n > 0) (void)write(STDOUT_FILENO, d, (size_t)n);
      }
    }
  }
}

/* A panel filled by a plugin: title row, then its lines (already
   stripped of control characters by the plugin host). */
static void render_plugin_panel(Rect rc) {
  ForgeTheme *t = &E.theme;
  char buf[16384];
  int bl = 0;
#define PP(...) do { int _n = snprintf(buf + bl, sizeof(buf) - (size_t)bl, __VA_ARGS__); \
                     if (_n > 0 && bl + _n < (int)sizeof(buf)) bl += _n; } while (0)
  for (int r = 0; r < rc.h; r++) {
    PP("\x1b[%d;%dH\x1b[0m\x1b[48;2;%u;%u;%um", rc.row + r, rc.col, t->gutter_bg.r,
       t->gutter_bg.g, t->gutter_bg.b);
    const char *text = "";
    if (r == 0) {
      PP("\x1b[1m\x1b[38;2;%u;%u;%um ", t->accent.r, t->accent.g, t->accent.b);
      text = E.plugin_panel.title;
    } else {
      PP("\x1b[38;2;%u;%u;%um ", t->fg.r, t->fg.g, t->fg.b);
      if (r - 1 < E.plugin_panel.count) text = E.plugin_panel.lines[r - 1];
    }
    int room = rc.w - 1;
    size_t cut = utf8_byte_col(text, strlen(text), (size_t)(room > 0 ? room : 0));
    PP("%.*s", (int)cut, text);
    int used = (int)utf8_display_width(text, cut) + 1;
    for (; used < rc.w; used++) PP(" ");
    PP("\x1b[22m");
  }
  PP("\x1b[0m");
#undef PP
  (void)write(STDOUT_FILENO, buf, (size_t)bl);
}

static bool panel_focusable(const char *id) {
  return !strcmp(id, "explorer") || !strcmp(id, "results") || !strcmp(id, "references") ||
         !strcmp(id, "diagnostics") || !strcmp(id, "undo_history") || !strcmp(id, "guild");
}

/* F6: editor → each visible focusable panel → editor */
static void cmd_focus_next_panel(void *ctx) {
  (void)ctx;
  int start = -1;
  for (int i = 0; i < g_layout.count; i++)
    if (focus_is(g_layout.placed[i].id)) start = i;
  for (int k = start + 1; k < g_layout.count; k++) {
    if (panel_focusable(g_layout.placed[k].id)) {
      focus_panel(g_layout.placed[k].id);
      return;
    }
  }
  focus_editor();
}

/* ── Layout commands ─────────────────────────────────────── */

static const char *panel_for_command(void) {
  if (E.focus[0]) return E.focus;
  if (g_last_panel[0] && layout_find(&g_layout, g_last_panel)) return g_last_panel;
  if (E.explorer.visible) return "explorer";
  return NULL;
}

static void cmd_move_panel(void *ctx) {
  (void)ctx;
  const char *id = panel_for_command();
  if (!id) {
    render_set_status(&E.render, "Open or focus a panel first (F6 cycles panels)");
    return;
  }
  snprintf(g_ex_target, sizeof(g_ex_target), "%s", id);
  char msg[96];
  snprintf(msg, sizeof(msg), "Move %s to:", id);
  prompt_open_choice(&E.prompt, PK_MOVE_PANEL, 0, msg,
                     "l:Left|r:Right|t:Top|b:Bottom|c:Cancel");
}

static void resize_panel(int delta) {
  const char *id = panel_for_command();
  int si = id ? layout_slot_of(E.cfg.slots, E.cfg.slot_count, id) : -1;
  if (si < 0) {
    render_set_status(&E.render, "Open or focus a panel first (F6 cycles panels)");
    return;
  }
  SlotSpec *sp = &E.cfg.slots[si];
  const PlacedWidget *pw = layout_find(&g_layout, id);
  int cur = sp->size;
  if (cur <= 0 && pw)
    cur = (sp->side == DOCK_LEFT || sp->side == DOCK_RIGHT) ? pw->rect.w : pw->rect.h;
  int step = (sp->side == DOCK_LEFT || sp->side == DOCK_RIGHT) ? 4 : 2;
  cur += delta * step;
  if (cur < 3) cur = 3;
  if (cur > 200) cur = 200;
  sp->size = cur;
  apply_layout(true);
  render_set_status(&E.render, "%s slot is now %d %s (Save Layout keeps it)", sp->name, cur,
                    (sp->side == DOCK_LEFT || sp->side == DOCK_RIGHT) ? "columns" : "rows");
}

/* Give the focused panel all the room it can have: the editor shrinks to its
   minimum. Run it again to put the old size back. */
static char g_maxed_panel[LAYOUT_ID_LEN];
static int g_maxed_size;

static void cmd_maximize_panel(void *ctx) {
  (void)ctx;
  const char *id = panel_for_command();
  int si = id ? layout_slot_of(E.cfg.slots, E.cfg.slot_count, id) : -1;
  if (si < 0) {
    render_set_status(&E.render, "Open or focus a panel first (F6 cycles panels)");
    return;
  }
  SlotSpec *sp = &E.cfg.slots[si];
  if (g_maxed_panel[0] && !strcmp(g_maxed_panel, id)) {
    sp->size = g_maxed_size;
    g_maxed_panel[0] = '\0';
    apply_layout(true);
    render_set_status(&E.render, "%s restored to its old size", id);
    return;
  }
  int saved = sp->size;
  bool sideways = sp->side == DOCK_LEFT || sp->side == DOCK_RIGHT;
  int size = sideways ? E.terminal_cols : E.term_rows;
  for (; size >= 3; size--) {
    sp->size = size;
    Layout probe;
    layout_compute(E.terminal_cols, E.term_rows, E.cfg.slots, E.cfg.slot_count,
                   dock_widget_active, NULL, &probe);
    if (layout_find(&probe, id) && probe.content.w >= LAYOUT_MIN_W &&
        probe.content.h >= LAYOUT_MIN_H)
      break;
  }
  if (size < 3) {
    sp->size = saved;
    render_set_status(&E.render, "No room to enlarge %s", id);
    return;
  }
  snprintf(g_maxed_panel, sizeof(g_maxed_panel), "%s", id);
  g_maxed_size = saved;
  apply_layout(true);
  render_set_status(&E.render, "%s enlarged to %d %s; run Maximize Panel again to restore",
                    id, size, sideways ? "columns" : "rows");
}

static void cmd_grow_panel(void *ctx) { (void)ctx; resize_panel(1); }
static void cmd_shrink_panel(void *ctx) { (void)ctx; resize_panel(-1); }

static void use_layout_preset(const char *name) {
  SlotSpec tmp[LAYOUT_MAX_SLOTS];
  int n = layout_preset(name, tmp);
  if (n < 0) return;
  memcpy(E.cfg.slots, tmp, sizeof(tmp));
  E.cfg.slot_count = n;
  snprintf(E.cfg.layout_name, sizeof(E.cfg.layout_name), "%s", name);
  if (!strcmp(name, "ide") && !E.explorer.visible) open_explorer_at(NULL);
  apply_layout(true);
  render_set_status(&E.render, "Layout: %s (Save Layout keeps it)", name);
}

static void cmd_layout_default(void *ctx) { (void)ctx; use_layout_preset("default"); }
static void cmd_layout_minimal(void *ctx) { (void)ctx; use_layout_preset("minimal"); }
static void cmd_layout_ide(void *ctx) { (void)ctx; use_layout_preset("ide"); }

static void cmd_save_layout(void *ctx) {
  (void)ctx;
  char text[8192];
  int n = layout_to_toml(E.cfg.slots, E.cfg.slot_count, text, (int)sizeof(text));
  if (n <= 0 || n >= (int)sizeof(text)) return;
  if (E.split_view) {                    /* the shape of the editor panes */
    char shape[96];
    panes_to_string(&E.panes, shape, sizeof(shape));
    int m = snprintf(text + n, sizeof(text) - (size_t)n, "\n[ui]\npanes = \"%s\"\n", shape);
    if (m > 0 && n + m < (int)sizeof(text)) n += m;
  }
  const char *path = config_layout_path(&E.cfg);
  if (!mkdirs_for(path, false)) {
    render_set_status(&E.render, "Could not create %s", path);
    return;
  }
  char tmp[PATH_MAX];
  snprintf(tmp, sizeof(tmp), "%s.XXXXXX", path);
  int fd = mkstemp(tmp);
  if (fd < 0) {
    render_set_status(&E.render, "Save layout failed: %s", strerror(errno));
    return;
  }
  bool ok = write(fd, text, (size_t)n) == n && fsync(fd) == 0;
  ok = close(fd) == 0 && ok;
  if (!ok || rename(tmp, path) != 0) {
    unlink(tmp);
    render_set_status(&E.render, "Save layout failed: %s", strerror(errno));
    return;
  }
  chmod(path, 0644);
  render_set_status(&E.render, "Layout saved to %s", path);
}

static void cmd_toggle_tab_bar(void *ctx) {
  (void)ctx;
  int si = layout_slot_of(E.cfg.slots, E.cfg.slot_count, "tabs");
  if (si >= 0) {
    SlotSpec *sp = &E.cfg.slots[si];
    for (int w = 0; w < sp->widget_count; w++) {
      if (strcmp(sp->widgets[w], "tabs") != 0) continue;
      memmove(&sp->widgets[w], &sp->widgets[w + 1],
              (size_t)(sp->widget_count - w - 1) * sizeof(sp->widgets[0]));
      sp->widget_count--;
      break;
    }
    render_set_status(&E.render, "Tab bar hidden (Ctrl+PgUp/PgDn still switch tabs)");
  } else {
    layout_move_widget(E.cfg.slots, &E.cfg.slot_count, "tabs", DOCK_TOP);
    E.cfg.always_show_tabs = true;
    render_set_status(&E.render, "Tab bar shown");
  }
  apply_layout(true);
}

static void cmd_toggle_wrap(void *ctx) {
  (void)ctx;
  E.soft_wrap = !E.soft_wrap;
  E.render.soft_wrap = E.soft_wrap;
  E.render.wrap_seg = 0;
  set_extras_wrap();
  E.render.scroll_col = 0;
  E.render.full_redraw = true;
  mark_extras_redraw();
  render_set_status(&E.render, "Word wrap %s", E.soft_wrap ? "on" : "off");
}

static void move_panel_choice(char c) {
  Dock d;
  switch (c) {
  case 'l': d = DOCK_LEFT; break;
  case 'r': d = DOCK_RIGHT; break;
  case 't': d = DOCK_TOP; break;
  case 'b': d = DOCK_BOTTOM; break;
  default: return;
  }
  if (!layout_move_widget(E.cfg.slots, &E.cfg.slot_count, g_ex_target, d)) {
    render_set_status(&E.render, "No room for another slot");
    return;
  }
  apply_layout(true);
  render_set_status(&E.render, "Moved %s to the %s (Save Layout keeps it)", g_ex_target,
                    layout_side_name(d));
}

/* ── Mouse on docks ───────────────────────────────────────── */

static bool in_rect(Rect r, int row, int col) {
  return row >= r.row && row < r.row + r.h && col >= r.col && col < r.col + r.w;
}

/* Returns true when a dock widget took the click. */
static bool dock_click(int key, int row, int col) {
  for (int i = 0; i < g_layout.count; i++) {
    const PlacedWidget *pw = &g_layout.placed[i];
    if (!in_rect(pw->rect, row, col)) continue;
    if (key == KEY_MOUSE_SCROLL_UP || key == KEY_MOUSE_SCROLL_DOWN) {
      int d = key == KEY_MOUSE_SCROLL_UP ? -3 : 3;
      if (!strcmp(pw->id, "explorer")) {
        E.explorer.selected += d;
        if (E.explorer.selected < 0) E.explorer.selected = 0;
        if (E.explorer.selected >= E.explorer.row_count) E.explorer.selected = E.explorer.row_count - 1;
      } else if (!strcmp(pw->id, "diagnostics")) {
        E.problems.selected += d;
        if (E.problems.selected >= E.problems.count) E.problems.selected = E.problems.count - 1;
        if (E.problems.selected < 0) E.problems.selected = 0;
      } else if (!strcmp(pw->id, "results")) {
        E.results.selected += d;
        if (E.results.selected < 0) E.results.selected = 0;
        if (E.results.selected >= E.results.count) E.results.selected = E.results.count - 1;
      } else if (!strcmp(pw->id, "undo_history")) {
        E.undo_panel.selected += d;
        if (E.undo_panel.selected > (int)E.undo.count) E.undo_panel.selected = (int)E.undo.count;
        if (E.undo_panel.selected < 0) E.undo_panel.selected = 0;
      }
      E.render.full_redraw = true;
      return true;
    }
    if (key != KEY_MOUSE_LEFT) return true;
    if (!strcmp(pw->id, "tabs")) {
      for (int t = 0; t < E.buffer_count; t++) {
        int pos = g_tab_hit_vertical ? row : col;
        if (g_tab_hit_start[t] >= 0 && pos >= g_tab_hit_start[t] && pos <= g_tab_hit_end[t]) {
          if (t != E.active_buf) switch_buffer(t);
          if (g_plugin_ctx) g_plugin_ctx->buf = E.buf;
          break;
        }
      }
      focus_editor();
    } else if (!strcmp(pw->id, "explorer")) {
      focus_panel("explorer");
      int idx = E.explorer.scroll + (row - pw->rect.row - 1);
      if (idx >= 0 && idx < E.explorer.row_count) {
        bool again = idx == E.explorer.selected;
        E.explorer.selected = idx;
        ExNode *n = E.explorer.rows[idx];
        if (n->dir) {
          n->expanded = !n->expanded;
          explorer_flatten(&E.explorer);
        } else {
          (void)again;
          explorer_action(EX_OPEN);
        }
      }
    } else if (!strcmp(pw->id, "results")) {
      focus_panel("results");
      int idx = E.results.scroll + (row - pw->rect.row - 1);
      if (idx >= 0 && idx < E.results.count) {
        E.results.selected = idx;
        results_open_selected();
      }
    } else if (!strcmp(pw->id, "diagnostics")) {
      focus_panel("diagnostics");
      int idx = E.problems.scroll + (row - pw->rect.row - 1);
      if (idx >= 0 && idx < E.problems.count) {
        E.problems.selected = idx;
        problems_open_selected();
      }
    } else if (!strcmp(pw->id, "guild")) {
      focus_panel("guild");
      guild_panel_click(row);
    } else if (!strcmp(pw->id, "references")) {
      focus_panel("references");
    } else if (!strcmp(pw->id, "undo_history")) {
      focus_panel("undo_history");
      int idx = E.undo_panel.scroll + (row - pw->rect.row - 1);
      if (idx >= 0 && idx <= (int)E.undo.count) {
        E.undo_panel.selected = idx;
        undo_panel_jump();
      }
    }
    E.render.full_redraw = true;
    return true;
  }
  return false;
}

/* Up/Down/PageUp/PageDown: by visual rows when wrapping, keeping the
   column the movement started from. */
static void move_vertical(int delta) {
  if (render_visual_move(&E.render, E.buf, &E.cy, &E.cx, delta, &E.goal_col)) {
    clamp_cx(&E.cx, E.cy);
    return;
  }
  if (E.goal_col < 0) E.goal_col = cursor_display_col();
  size_t lc = buffer_line_count(E.buf);
  int y = E.cy + delta;
  if (y < 0) y = 0;
  if (lc > 0 && (size_t)y >= lc) y = (int)lc - 1;
  if (y == E.cy) return;
  E.cy = y;
  E.cx = line_byte_col_at_display(E.buf, E.cy, E.goal_col);
  clamp_cx(&E.cx, E.cy);
}

/* ── Line endings and save-time cleanup ───────────────────── */

/* Load a file, converting CRLF to LF (remembered per buffer). */
char *read_text_normalized(const char *path, size_t *len, bool *crlf) {
  size_t n = 0;
  char *raw = read_whole_file(path, &n);
  if (crlf) *crlf = false;
  if (!raw) {
    if (len) *len = 0;
    return NULL;
  }
  if (textops_detect_crlf(raw, n)) {
    size_t m = 0;
    char *lf = textops_crlf_to_lf(raw, n, &m);
    if (lf) {
      free(raw);
      raw = lf;
      n = m;
      if (crlf) *crlf = true;
    }
  }
  if (len) *len = n;
  return raw;
}

static void cmd_toggle_line_endings(void *ctx) {
  (void)ctx;
  BufferEntry *be = &E.buffers[E.active_buf];
  be->crlf = !be->crlf;
  E.modified = true;
  render_set_status(&E.render, "Line endings: %s (applies on save)", be->crlf ? "CRLF" : "LF");
}

/* ── Palette command callbacks ──────────────────────────────── */

/* ══════════════════════════════════════════════════════════════
   Saving, quitting and crash safety
   ══════════════════════════════════════════════════════════════ */

static char g_pending_save_as[1024];

static bool entry_modified(int i) {
  return i == E.active_buf ? E.modified : E.buffers[i].modified;
}

const char *path_basename(const char *p) {
  if (!p || !p[0]) return "[untitled]";
  const char *b = strrchr(p, '/');
  return b ? b + 1 : p;
}

/* Replace the whole active buffer with `text` as ONE undoable edit. */
static bool apply_text_minimal(const char *old, size_t old_len,
                               const char *neu, size_t new_len);

/* Replace the whole active buffer with `text` as one undo step. Only the
   differing slice is edited (and sent to collaborators). Returns false
   when the edit was refused (too large while co-editing). */
bool replace_active_text(const char *text, size_t len) {
  char *old = buffer_get_text(E.buf);
  size_t old_len = old ? strlen(old) : 0;
  if (old && old_len == len && memcmp(old, text, len) == 0) {
    free(old);
    return true;
  }
  bool ok = apply_text_minimal(old ? old : "", old_len, text, len);
  free(old);
  if (!ok) return false;
  size_t lc = buffer_line_count(E.buf);
  if (lc == 0) lc = 1;
  if ((size_t)E.cy >= lc) E.cy = (int)lc - 1;
  if (E.cy < 0) E.cy = 0;
  clamp_cx(&E.cx, E.cy);
  E.extra_cursor_count = 0;
  E.selection_active = false;
  E.lsp_dirty = true;
  get_time(&E.lsp_last_edit);
  E.render.full_redraw = true;
  return true;
}

static void write_swap_for_entry(BufferEntry *be, Buffer *buf, bool modified) {
  if (!modified || !be->filepath[0] || be->recovered_view || !buf) return;
  if (be->swap_written && be->swap_revision == buf->revision) return;
  if (be->check_recovery) {
    /* A swap from an earlier session has not been offered yet: keep it
       (the user is asked when the tab is shown). Otherwise nothing is
       waiting, and the swap written below is this session's own. */
    if (swap_exists(be->filepath)) return;
    be->check_recovery = false;
  }
  char *text = buffer_get_text(buf);
  if (!text) return;
  if (swap_write(be->filepath, text, strlen(text)) == 0) {
    be->swap_written = true;
    be->swap_revision = buf->revision;
  }
  free(text);
}

/* Swap files: written 2 s after the last edit, at least every 30 s while
   typing continuously, and immediately (force) on buffer switch / focus
   loss / hangup. */
static struct timespec g_last_swap_write;
static void maybe_write_swaps(bool force) {
  if (E.buffer_count == 0 || !E.buf || E.git.timeline_viewing) return;
  BufferEntry *be = &E.buffers[E.active_buf];
  if (!E.modified || !be->filepath[0] || be->recovered_view) return;
  if (be->swap_written && be->swap_revision == E.buf->revision) return;
  if (!force && ms_since(&E.lsp_last_edit) < 2000 &&
      ms_since(&g_last_swap_write) < 30000)
    return;
  write_swap_for_entry(be, E.buf, true);
  get_time(&g_last_swap_write);
}

/* Last-resort: called from atexit() and on SIGHUP/SIGTERM. */
static bool g_buffers_released;
static void emergency_write_swaps(void) {
  if (g_buffers_released) return;
  for (int i = 0; i < E.buffer_count; i++) {
    BufferEntry *be = &E.buffers[i];
    Buffer *buf = i == E.active_buf ? E.buf : be->buf;
    if (i == E.active_buf && E.git.timeline_viewing && g_timeline_live)
      buf = g_timeline_live;
    write_swap_for_entry(be, buf, entry_modified(i));
  }
}

static void after_successful_save(const char *path) {
  BufferEntry *be = &E.buffers[E.active_buf];
  E.modified = false;
  undo_mark_saved(&E.undo);
  be->modified = false;
  file_stamp(path, &be->disk_stamp);
  swap_remove(path);
  be->swap_written = false;
  be->recovered_view = false;

  if (E.cfg.hook_on_save[0])
    plugin_run_hook(E.cfg.hook_on_save, path);
  plugin_on_save(&E.plugins, path);
  fs_vm_fire_event(&E.scripts, FS_EVENT_SAVE, path);

  /* Sync the language server and the git gutter right away. */
  if (E.lsp && E.lsp->running && E.lsp->initialized && E.file_uri[0]) {
    char *text = buffer_get_text(E.buf);
    if (text) {
      lsp_send_did_change(E.lsp, E.file_uri, text);
      free(text);
    }
    E.lsp_dirty = false;
  }
  if (E.lsp_did_open_sent) lsp_send_did_save(E.lsp, E.file_uri);
  if (E.git.repo_open)
    gutter_invalidate();
  E.render.full_redraw = true;
}

static void prepare_buffer_for_save(void);

/* Write the active buffer to its path without any conflict check. */
static bool save_active_now(void) {
  if (!E.filepath || !E.filepath[0]) return false;
  prepare_buffer_for_save();
  if (buffer_save_ex(E.buf, E.filepath, E.buffers[E.active_buf].crlf) != 0) {
    render_set_status(&E.render, "ERROR: could not save %s", E.filepath);
    return false;
  }
  render_set_status(&E.render, "Saved  %s", E.filepath);
  after_successful_save(E.filepath);
  return true;
}

static void open_save_as_prompt(void) {
  char initial[1024];
  if (E.filepath && E.filepath[0]) {
    snprintf(initial, sizeof(initial), "%s", E.filepath);
  } else if (getcwd(initial, sizeof(initial) - 2)) {
    strncat(initial, "/", sizeof(initial) - strlen(initial) - 1);
  } else {
    initial[0] = '\0';
  }
  prompt_open_text(&E.prompt, PK_SAVE_AS, E.active_buf, "Save as:", initial);
}

void cmd_save(void *ctx) {
  (void)ctx;
  if (!E.filepath || !E.filepath[0]) {
    open_save_as_prompt();
    return;
  }
  BufferEntry *be = &E.buffers[E.active_buf];
  FileStamp now;
  file_stamp(E.filepath, &now);
  if (be->disk_stamp.valid && now.valid &&
      file_stamp_changed(&be->disk_stamp, &now)) {
    char msg[512];
    snprintf(msg, sizeof(msg), "%s changed on disk since Forge read it",
             path_basename(E.filepath));
    prompt_open_choice(&E.prompt, PK_SAVE_CONFLICT, E.active_buf, msg,
                       "o:Overwrite|r:Reload from disk|c:Cancel");
    return;
  }
  save_active_now();
}

static void cmd_save_as(void *ctx) {
  (void)ctx;
  open_save_as_prompt();
}

/* Turn user input into an absolute path ("~/x", "rel/x", "/abs/x"). */
static bool absolutize_path(const char *in, char *out, size_t cap) {
  while (*in == ' ') in++;
  if (!in[0]) return false;
  if (in[0] == '~' && (in[1] == '/' || in[1] == '\0')) {
    const char *home = getenv("HOME");
    if (!home) return false;
    return snprintf(out, cap, "%s%s", home, in + 1) < (int)cap;
  }
  if (forge_path_is_abs(in)) return snprintf(out, cap, "%s", in) < (int)cap;
  char cwd[1024];
  if (!getcwd(cwd, sizeof(cwd))) return false;
  return snprintf(out, cap, "%s/%s", cwd, in) < (int)cap;
}

static bool save_active_as(const char *path) {
  BufferEntry *be = &E.buffers[E.active_buf];
  char old_path[1024];
  snprintf(old_path, sizeof(old_path), "%s", be->filepath);
  if (E.lsp && E.lsp_did_open_sent && E.file_uri[0])
    lsp_send_did_close(E.lsp, E.file_uri);
  snprintf(be->filepath, sizeof(be->filepath), "%s", path);
  E.filepath = be->filepath;
  E.lsp_did_open_sent = false;
  be->lsp_did_open_sent = false;
  if (!save_active_now()) {
    snprintf(be->filepath, sizeof(be->filepath), "%s", old_path);
    E.filepath = be->filepath;
    activate_lsp_for_active_buffer();
    return false;
  }
  char real[PATH_MAX];
  if (realpath(path, real))
    snprintf(be->filepath, sizeof(be->filepath), "%s", real);
  E.filepath = be->filepath;
  if (old_path[0] && strcmp(old_path, be->filepath) != 0 && be->swap_written)
    swap_remove(old_path);
  file_stamp(E.filepath, &be->disk_stamp);
  activate_lsp_for_active_buffer();
  git_reopen();
  E.palette.files_loaded = false;
  render_set_status(&E.render, "Saved as %s", E.filepath);
  return true;
}

static void finish_quit_if_requested(void);

static void request_quit(void) {
  save_active_buffer();
  int count = 0;
  char names[400] = "";
  for (int i = 0; i < E.buffer_count; i++) {
    if (!entry_modified(i) || E.buffers[i].recovered_view) continue;
    if (count < 4) {
      if (names[0]) strncat(names, ", ", sizeof(names) - strlen(names) - 1);
      strncat(names, path_basename(E.buffers[i].filepath),
              sizeof(names) - strlen(names) - 1);
    }
    count++;
  }
  if (count == 0) {
    E.running = false;
    return;
  }
  char msg[512];
  snprintf(msg, sizeof(msg), "Unsaved changes in %s%s", names,
           count > 4 ? ", …" : "");
  prompt_open_choice(&E.prompt, PK_QUIT, -1, msg,
                     "s:Save all & quit|d:Discard & quit|c:Cancel");
}

/* Save every modified buffer, then quit. Untitled buffers get a Save As
   prompt; quitting resumes once it is answered. */
static void save_all_then_quit(void) {
  E.quit_after_save = true;
  for (int i = 0; i < E.buffer_count; i++) {
    if (!entry_modified(i) || E.buffers[i].recovered_view) continue;
    switch_buffer(i);
    if (!E.filepath || !E.filepath[0]) {
      open_save_as_prompt();
      return; /* resumes from the PK_SAVE_AS handler */
    }
    if (!save_active_now()) {
      E.quit_after_save = false;
      return; /* error shown in the status bar; stay open */
    }
  }
  E.quit_after_save = false;
  E.running = false;
}

static void finish_quit_if_requested(void) {
  if (E.quit_after_save) save_all_then_quit();
}

static void discard_all_and_quit(void) {
  save_active_buffer();
  for (int i = 0; i < E.buffer_count; i++) {
    if (entry_modified(i) && E.buffers[i].filepath[0])
      swap_remove(E.buffers[i].filepath);
    E.buffers[i].swap_written = false;
    E.buffers[i].modified = false;
  }
  E.modified = false;
  E.running = false;
}

static void cmd_quit(void *ctx) {
  (void)ctx;
  request_quit();
}

static void reset_entry_for_scratch(BufferEntry *be, Buffer *buf) {
  memset(be, 0, sizeof(*be));
  be->buf = buf;
  undo_init(&be->undo);
  be->lsp_session = -1;
}

/* Close the active buffer without asking. The last buffer becomes an
   empty scratch buffer so the editor always has something to show. */
static void close_active_buffer_now(void) {
  int idx = E.active_buf;
  BufferEntry *be = &E.buffers[idx];
  if (E.collab_buf && E.collab_buf == E.buf) {
    if (E.collab_active || E.collab_session_id > 0)
      collab_end("you closed the shared buffer");
    else
      E.collab_buf = NULL;
  }
  if (E.lsp && E.lsp_did_open_sent && E.file_uri[0])
    lsp_send_did_close(E.lsp, E.file_uri);
  if (be->filepath[0]) {
    if (E.cfg.hook_on_close[0]) plugin_run_hook(E.cfg.hook_on_close, be->filepath);
    plugin_on_close(&E.plugins, be->filepath);
    fs_vm_fire_event(&E.scripts, FS_EVENT_CLOSE, be->filepath);
    if (be->swap_written || entry_modified(idx)) swap_remove(be->filepath);
  }
  buffer_free(E.buf);
  undo_free(&E.undo);
  git_state_free(&E.git);
  E.buf = NULL;

  if (E.buffer_count == 1) {
    reset_entry_for_scratch(be, buffer_new("", 0));
    load_buffer(0);
  } else {
    memmove(&E.buffers[idx], &E.buffers[idx + 1],
            (size_t)(E.buffer_count - idx - 1) * sizeof(BufferEntry));
    E.buffer_count--;
    for (int p = 0; p < PANES_MAX; p++) {
      if (E.pane_buffer[p] > idx) E.pane_buffer[p]--;
      else if (E.pane_buffer[p] == idx)
        E.pane_buffer[p] = idx < E.buffer_count ? idx : E.buffer_count - 1;
    }
    int next = idx < E.buffer_count ? idx : E.buffer_count - 1;
    load_buffer(next);
  }
  if (g_plugin_ctx) g_plugin_ctx->buf = E.buf;
  E.selection_active = false;
  E.render.full_redraw = true;
  mark_extras_redraw();
}

static void request_close_buffer(void) {
  if (E.modified && !E.buffers[E.active_buf].recovered_view) {
    char msg[512];
    snprintf(msg, sizeof(msg), "%s has unsaved changes", path_basename(E.filepath));
    prompt_open_choice(&E.prompt, PK_CLOSE_BUFFER, E.active_buf, msg,
                       "s:Save & close|d:Discard & close|c:Cancel");
    return;
  }
  char name[256];
  snprintf(name, sizeof(name), "%s", path_basename(E.filepath));
  close_active_buffer_now();
  render_set_status(&E.render, "Closed %s", name);
}

static void cmd_close_buffer(void *ctx) {
  (void)ctx;
  request_close_buffer();
}

static void cmd_new_file(void *ctx) {
  (void)ctx;
  if (E.buffer_count >= MAX_BUFFERS) {
    render_set_status(&E.render, "Too many open buffers (%d)", MAX_BUFFERS);
    return;
  }
  int idx = add_buffer(buffer_new("", 0), NULL);
  maybe_write_swaps(true);
  save_active_buffer();
  load_buffer(idx);
  git_reopen();
  if (g_plugin_ctx) g_plugin_ctx->buf = E.buf;
  E.render.full_redraw = true;
  render_set_status(&E.render, "New buffer — Ctrl+S to save it");
}

/* Open (or switch to) a titled scratch buffer holding `text`. */
static void open_scratch_view(const char *title, const char *text) {
  for (int i = 0; i < E.buffer_count; i++) {
    if (!E.buffers[i].filepath[0] && strcmp(E.buffers[i].scratch_title, title) == 0) {
      if (i != E.active_buf) switch_buffer(i);
      replace_active_text(text, strlen(text));
      E.modified = false;
      E.buffers[E.active_buf].modified = false;
      E.cx = E.cy = 0;
      E.render.full_redraw = true;
      return;
    }
  }
  if (E.buffer_count >= MAX_BUFFERS) {
    render_set_status(&E.render, "Too many open buffers (%d)", MAX_BUFFERS);
    return;
  }
  int idx = add_buffer(buffer_new(text, strlen(text)), NULL);
  snprintf(E.buffers[idx].scratch_title, sizeof(E.buffers[idx].scratch_title), "%s", title);
  maybe_write_swaps(true);
  save_active_buffer();
  load_buffer(idx);
  git_reopen();
  if (g_plugin_ctx) g_plugin_ctx->buf = E.buf;
  E.render.full_redraw = true;
}

static void cmd_keyboard_shortcuts(void *ctx) {
  (void)ctx;
  size_t cap = 16384, len = 0;
  char *out = malloc(cap);
  if (!out) return;
#define KS_ADD(...) do { \
    int _n = snprintf(out + len, cap - len, __VA_ARGS__); \
    if (_n > 0 && len + (size_t)_n < cap) len += (size_t)_n; \
    else if (_n > 0) { \
      size_t _nc = (len + (size_t)_n + 1) * 2; char *_o = realloc(out, _nc); \
      if (_o) { out = _o; cap = _nc; snprintf(out + len, cap - len, __VA_ARGS__); len += (size_t)_n; } \
    } } while (0)
  KS_ADD("Forge keyboard shortcuts  (close this tab with Alt+W)\n\n");
  KS_ADD("Editing\n");
  const char *core[][2] = {
    {"Ctrl+S / Alt+S", "Save / Save As"},
    {"Ctrl+N", "New buffer"},
    {"Ctrl+Q", "Quit (asks about unsaved changes)"},
    {"Ctrl+Z / Ctrl+Y", "Undo / Redo"},
    {"Shift+Arrows", "Select"},
    {"Ctrl+C / Ctrl+X / Ctrl+V", "Copy / Cut / Paste"},
    {"Tab / Shift+Tab", "Indent / dedent the selection"},
    {"Ctrl+/", "Toggle comment"},
    {"Alt+Up / Alt+Down", "Move line or selection"},
    {"Alt+M", "Jump to matching bracket"},
    {"Ctrl+F / Ctrl+H", "Find / Find and replace"},
    {"  in the bar", "Enter next · Up prev · Tab switch field · Alt+A replace all"},
    {"  options", "Alt+C match case · Alt+W whole word · Alt+R regex"},
    {"Alt+F / F4", "Search in project / next result"},
    {"Ctrl+P", "Command palette (type to filter; this list is generated from it)"},
    {"Ctrl+PageUp/PageDown", "Previous / next tab"},
    {"Alt+W", "Close tab"},
  };
  for (size_t i = 0; i < sizeof(core) / sizeof(core[0]); i++)
    KS_ADD("  %-26s %s\n", core[i][0], core[i][1]);
  if (E.cfg.key_count > 0) {
    KS_ADD("\nYour key bindings ([keys] in config.toml; they override the keys above)\n");
    for (int i = 0; i < E.cfg.key_count; i++)
      KS_ADD("  %-26s %s\n", E.cfg.keys[i].name,
             !strcasecmp(E.cfg.keys[i].command, "none") ? "(unbound)" : E.cfg.keys[i].command);
  }
  if (E.cfg.leader_key && E.cfg.leader_count > 0) {
    KS_ADD("\nLeader bindings (press the leader key, then the key)\n");
    for (int i = 0; i < E.cfg.leader_count; i++)
      KS_ADD("  %-26s %s\n", E.cfg.leader_keys[i].name,
             !strcasecmp(E.cfg.leader_keys[i].command, "none") ? "(unbound)"
                                                             : E.cfg.leader_keys[i].command);
  }
  KS_ADD("\nCommands (Ctrl+P)\n");
  for (int i = 0; i < E.palette.command_count; i++) {
    PaletteCommand *c = &E.palette.commands[i];
    KS_ADD("  %-26s %s%s%s\n", c->shortcut[0] ? c->shortcut : "", c->name,
           c->description[0] ? " — " : "", c->description);
  }
#undef KS_ADD
  open_scratch_view("Shortcuts", out);
  free(out);
}

/* ── Files changed on disk ─────────────────────────────────── */

static void reload_active_from_disk(void) {
  BufferEntry *be = &E.buffers[E.active_buf];
  size_t len = 0;
  char *disk = read_text_normalized(E.filepath, &len, &be->crlf);
  if (!disk) {
    render_set_status(&E.render, "Could not read %s", E.filepath);
    return;
  }
  bool ok = replace_active_text(disk, len);
  free(disk);
  file_stamp(E.filepath, &be->disk_stamp);
  if (!ok) {
    /* Refused while co-editing: keep our text, treat it as modified. */
    E.modified = true;
    be->modified = true;
    return;
  }
  E.modified = false;
  undo_mark_saved(&E.undo);
  be->modified = false;
  swap_remove(E.filepath);
  be->swap_written = false;
  if (E.git.repo_open) gutter_invalidate();
  render_set_status(&E.render, "Reloaded %s from disk (Ctrl+Z restores your version)",
                    path_basename(E.filepath));
}

static void check_active_disk_state(bool force) {
  if (E.prompt.active || E.git.timeline_viewing) return;
  if (!force && ms_since(&E.last_disk_check) < 1000) return;
  get_time(&E.last_disk_check);
  BufferEntry *be = &E.buffers[E.active_buf];
  if (!E.filepath || !E.filepath[0] || be->recovered_view) return;
  FileStamp now;
  file_stamp(E.filepath, &now);
  if (!file_stamp_changed(&be->disk_stamp, &now)) return;

  char msg[512];
  if (!now.valid) {
    snprintf(msg, sizeof(msg), "%s was deleted or moved on disk",
             path_basename(E.filepath));
    prompt_open_choice(&E.prompt, PK_DISK_DELETED, E.active_buf, msg,
                       "k:Keep in editor|c:Close buffer");
    return;
  }
  size_t disk_len = 0;
  char *disk = read_text_normalized(E.filepath, &disk_len, NULL);
  if (!disk) return;
  char *mine = buffer_get_text(E.buf);
  size_t mine_len = mine ? strlen(mine) : 0;
  bool same = mine && mine_len == disk_len && memcmp(mine, disk, disk_len) == 0;
  if (same || !E.modified) {
    free(mine);
    free(disk);
    if (same) {
      be->disk_stamp = now; /* touched, content identical */
      if (E.modified) {
        E.modified = false; /* our edits match the file now */
        undo_mark_saved(&E.undo);
        swap_remove(E.filepath);
      }
    } else {
      reload_active_from_disk();
    }
    return;
  }
  char summary[160];
  recovery_diff_summary(mine, mine_len, disk, disk_len, summary, sizeof(summary));
  free(mine);
  free(disk);
  snprintf(msg, sizeof(msg), "%s changed on disk (%s) and you have unsaved edits",
           path_basename(E.filepath), summary);
  prompt_open_choice(&E.prompt, PK_DISK_CHANGED, E.active_buf, msg,
                     "r:Reload (Ctrl+Z undoes)|k:Keep mine");
}

/* ── Crash recovery ────────────────────────────────────────── */

static void open_recovery_prompt(bool allow_compare) {
  BufferEntry *be = &E.buffers[E.active_buf];
  size_t swap_len = 0, disk_len = 0;
  char *swap = swap_read(be->filepath, &swap_len);
  if (!swap) return;
  char *disk = read_text_normalized(be->filepath, &disk_len, NULL);
  char summary[160];
  recovery_diff_summary(disk ? disk : "", disk_len, swap, swap_len,
                        summary, sizeof(summary));
  free(disk);
  free(swap);
  char swap_path[1400];
  long age_min = -1;
  struct stat sb;
  if (swap_path_for(be->filepath, swap_path, sizeof(swap_path)) &&
      stat(swap_path, &sb) == 0)
    age_min = (long)(time(NULL) - sb.st_mtime) / 60;
  char msg[512];
  if (age_min >= 0)
    snprintf(msg, sizeof(msg), "Unsaved work from an earlier session for %s (%s, %ld min old)",
             path_basename(be->filepath), summary, age_min);
  else
    snprintf(msg, sizeof(msg), "Unsaved work from an earlier session for %s (%s)",
             path_basename(be->filepath), summary);
  prompt_open_choice(&E.prompt, PK_RECOVER, E.active_buf, msg,
                     allow_compare
                         ? "r:Recover|v:Compare side by side|d:Delete it|l:Later"
                         : "r:Recover|d:Delete it|l:Later");
}

static void check_recovery_for_active(void) {
  if (E.prompt.active || E.buffer_count == 0) return;
  BufferEntry *be = &E.buffers[E.active_buf];
  if (!be->check_recovery) return;
  be->check_recovery = false;
  if (!be->filepath[0] || be->recovered_view || !swap_exists(be->filepath)) return;
  size_t swap_len = 0, disk_len = 0;
  char *swap = swap_read(be->filepath, &swap_len);
  char *disk = read_text_normalized(be->filepath, &disk_len, NULL);
  bool same = swap && disk && swap_len == disk_len &&
              memcmp(swap, disk, swap_len) == 0;
  free(swap);
  free(disk);
  if (same || !swap) {
    swap_remove(be->filepath);
    return;
  }
  open_recovery_prompt(true);
}

static void recover_active_from_swap(void) {
  BufferEntry *be = &E.buffers[E.active_buf];
  size_t len = 0;
  char *swap = swap_read(be->filepath, &len);
  if (!swap) return;
  bool ok = replace_active_text(swap, len);
  free(swap);
  if (!ok) return;
  E.modified = true;
  be->swap_written = true;
  be->swap_revision = E.buf->revision;
  render_set_status(&E.render, "Recovered unsaved work — Ctrl+S to keep it");
}

static void compare_active_with_swap(void) {
  int original = E.active_buf;
  BufferEntry *be = &E.buffers[original];
  size_t len = 0;
  char *swap = swap_read(be->filepath, &len);
  if (!swap) return;
  if (E.buffer_count >= MAX_BUFFERS) {
    free(swap);
    render_set_status(&E.render, "Too many open buffers to compare");
    return;
  }
  int idx = add_buffer(buffer_new(swap, len), NULL);
  free(swap);
  E.buffers[idx].recovered_view = true;
  E.buffers[idx].check_recovery = false;
  if (!E.split_view) toggle_split_view();
  if (E.split_view) {
    E.pane_buffer[other_pane()] = idx;
    E.pane_scroll_row[other_pane()] = 0;
    restore_pane_scrolls();
    render_set_status(&E.render, "Left: file on disk · Right: recovered copy");
  } else {
    render_set_status(&E.render, "Recovered copy opened in a new tab");
  }
  E.render.full_redraw = true;
}

static void close_recovered_views(void) {
  for (int i = E.buffer_count - 1; i >= 0; i--) {
    if (!E.buffers[i].recovered_view) continue;
    int keep = E.active_buf;
    save_active_buffer();
    load_buffer(i);
    close_active_buffer_now();
    if (keep > i) keep--;
    if (keep >= 0 && keep < E.buffer_count && keep != E.active_buf) {
      save_active_buffer();
      load_buffer(keep);
    }
  }
  if (E.split_view) toggle_split_view();
}

/* ── Prompt dispatch ───────────────────────────────────────── */

static bool handle_prompt_extra(PromptResult res);

/* Save-time transforms (line endings, whitespace); see the editing basics
   section further down. */
static void prepare_buffer_for_save(void) {
  const char *lang = active_lang_id();
  bool trim = config_trim_whitespace(&E.cfg, lang);
  bool final_nl = config_final_newline(&E.cfg, lang);
  if (!trim && !final_nl) return;
  char *text = buffer_get_text(E.buf);
  if (!text) return;
  size_t len = strlen(text), n = len;
  char *cur = text;
  if (trim) {
    char *t = textops_trim_trailing_ws(cur, n, &n);
    if (t) { if (cur != text) free(cur); cur = t; }
  }
  if (final_nl) {
    char *t = textops_ensure_final_newline(cur, n, &n);
    if (t) { if (cur != text) free(cur); cur = t; }
  }
  if (cur != text) {
    int cy = E.cy, cx = E.cx;
    apply_text_minimal(text, len, cur, n);
    E.cy = cy;
    E.cx = cx;
    size_t lc = buffer_line_count(E.buf);
    if (lc && (size_t)E.cy >= lc) E.cy = (int)lc - 1;
    clamp_cx(&E.cx, E.cy);
    free(cur);
  }
  free(text);
}

static void handle_prompt_key(int key) {
  int kind = E.prompt.kind;
  PromptResult res = prompt_handle_key(&E.prompt, key);
  E.render.full_redraw = true;
  if (res == PROMPT_RESULT_NONE) return;
  char c = E.prompt.choice;

  switch (kind) {
  case PK_QUIT:
    if (res != PROMPT_RESULT_CHOICE || c == 'c') break;
    if (c == 's') save_all_then_quit();
    else if (c == 'd') discard_all_and_quit();
    break;

  case PK_SAVE_AS: {
    if (res != PROMPT_RESULT_SUBMIT) {
      E.quit_after_save = false;
      render_set_status(&E.render, "Save cancelled");
      break;
    }
    char path[1024];
    if (!absolutize_path(E.prompt.input, path, sizeof(path))) {
      E.quit_after_save = false;
      render_set_status(&E.render, "Invalid path");
      break;
    }
    size_t pl = strlen(path);
    if (pl && path[pl - 1] == '/') {
      E.quit_after_save = false;
      render_set_status(&E.render, "Enter a file name, not a directory");
      break;
    }
    struct stat sb;
    bool same = E.filepath && E.filepath[0] && strcmp(path, E.filepath) == 0;
    if (!same && stat(path, &sb) == 0) {
      snprintf(g_pending_save_as, sizeof(g_pending_save_as), "%s", path);
      char msg[512];
      snprintf(msg, sizeof(msg), "%s already exists", path_basename(path));
      prompt_open_choice(&E.prompt, PK_SAVE_AS_OVERWRITE, E.active_buf, msg,
                         "o:Overwrite|c:Cancel");
      break;
    }
    if (save_active_as(path)) finish_quit_if_requested();
    else E.quit_after_save = false;
    break;
  }

  case PK_SAVE_AS_OVERWRITE:
    if (res == PROMPT_RESULT_CHOICE && c == 'o') {
      if (save_active_as(g_pending_save_as)) finish_quit_if_requested();
      else E.quit_after_save = false;
    } else {
      E.quit_after_save = false;
    }
    break;

  case PK_SAVE_CONFLICT:
    if (res != PROMPT_RESULT_CHOICE) break;
    if (c == 'o') save_active_now();
    else if (c == 'r') reload_active_from_disk();
    break;

  case PK_DISK_CHANGED:
    if (res == PROMPT_RESULT_CHOICE && c == 'r') {
      reload_active_from_disk();
    } else {
      /* Keep ours; stop asking until the file changes again. */
      file_stamp(E.filepath, &E.buffers[E.active_buf].disk_stamp);
      render_set_status(&E.render, "Kept your version — saving will overwrite the file");
    }
    break;

  case PK_DISK_DELETED:
    if (res == PROMPT_RESULT_CHOICE && c == 'c') {
      E.modified = false;
      close_active_buffer_now();
    } else {
      E.buffers[E.active_buf].disk_stamp.valid = false;
      E.modified = true;
      render_set_status(&E.render, "File is gone from disk — Ctrl+S writes it again");
    }
    break;

  case PK_RECOVER:
    if (res != PROMPT_RESULT_CHOICE) c = 'l';
    if (c == 'v') {
      compare_active_with_swap();
      open_recovery_prompt(false);
      break;
    }
    close_recovered_views();
    if (c == 'r') recover_active_from_swap();
    else if (c == 'd') {
      swap_remove(E.filepath);
      render_set_status(&E.render, "Deleted the recovery file");
    } else {
      render_set_status(&E.render, "Recovery file kept for later");
    }
    break;

  case PK_CLOSE_BUFFER:
    if (res != PROMPT_RESULT_CHOICE || c == 'c') break;
    if (c == 's') {
      if (!E.filepath || !E.filepath[0]) {
        open_save_as_prompt();
        break;
      }
      if (!save_active_now()) break;
    }
    E.modified = false;
    close_active_buffer_now();
    break;

  default:
    (void)handle_prompt_extra(res);
    break;
  }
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

/* Language-server formatting (textDocument/formatting), see the LSP
   section; returns false when no server offers it. */

/* Format the buffer (not the file on disk): write it to a temp file next to
   the original so the formatter finds its project config, run the
   [lang.<id>] formatter synchronously, and apply the result as ONE undoable
   edit. Falls back to the language server's formatting. */
static void cmd_format(void *ctx) {
  (void)ctx;
  const LangInfo *li = lang_for_path(E.filepath);
  const LangConfig *lc = config_lang(&E.cfg, li->id);
  if (lc && strcmp(lc->formatter, "lsp") == 0) {
    if (!lsp_usable("Formatting", E.lsp && E.lsp->caps.formatting)) return;
    lsp_try_format();
    return;
  }
  if (!lc || !lc->formatter[0]) {
    if (lsp_try_format()) return;
    render_set_status(&E.render, "No formatter for %s — set [lang.%s] formatter",
                      li->id, li->id);
    return;
  }
  char dir[1024];
  if (E.filepath && E.filepath[0]) {
    snprintf(dir, sizeof(dir), "%s", E.filepath);
    char *slash = strrchr(dir, '/');
    if (slash && slash != dir) *slash = '\0';
    else snprintf(dir, sizeof(dir), "/");
  } else if (!getcwd(dir, sizeof(dir))) {
    snprintf(dir, sizeof(dir), "/tmp");
  }
  const char *base = path_basename(E.filepath);
  const char *ext = strrchr(base, '.');
  if (!ext || strlen(ext) > 16) ext = "";
  char tmp[1200];
  snprintf(tmp, sizeof(tmp), "%s/.forge-format-XXXXXX%s", dir, ext);
  int fd = mkstemps(tmp, (int)strlen(ext));
  if (fd < 0) {
    snprintf(tmp, sizeof(tmp), "/tmp/forge-format-XXXXXX%s", ext);
    fd = mkstemps(tmp, (int)strlen(ext));
  }
  if (fd < 0) {
    render_set_status(&E.render, "Format: cannot create a temp file");
    return;
  }
  char *text = buffer_get_text(E.buf);
  size_t len = text ? strlen(text) : 0;
  size_t off = 0;
  while (off < len) {
    ssize_t w = write(fd, text + off, len - off);
    if (w <= 0) break;
    off += (size_t)w;
  }
  close(fd);
  if (off != len) {
    free(text);
    unlink(tmp);
    render_set_status(&E.render, "Format: could not write temp file");
    return;
  }
  char err[256];
  int rc = plugin_run_command_sync(lc->formatter, tmp, 15000, err, sizeof(err));
  if (rc != 0) {
    unlink(tmp);
    free(text);
    if (rc == 127)
      render_set_status(&E.render, "Formatter not found: %s", lc->formatter);
    else
      render_set_status(&E.render, "Formatter failed (%d): %.150s", rc, err);
    return;
  }
  size_t out_len = 0;
  char *formatted = read_whole_file(tmp, &out_len);
  unlink(tmp);
  if (!formatted) {
    free(text);
    render_set_status(&E.render, "Format: could not read the result");
    return;
  }
  if (out_len == len && memcmp(formatted, text, len) == 0) {
    render_set_status(&E.render, "Already formatted");
  } else {
    if (replace_active_text(formatted, out_len)) {
      mark_modified();
      render_set_status(&E.render, "Formatted with %s (Ctrl+Z to undo)", lc->formatter);
    }
  }
  free(formatted);
  free(text);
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

/* ── Timeline: view / restore a past version ──────────────────
   While viewing, E.buf is a read-only historical copy and the live buffer
   waits in g_timeline_live. Every path that could store or save E.buf
   (buffer switch, quit, palette) leaves the view first. */
static int g_timeline_cx, g_timeline_cy, g_timeline_scroll;

static void timeline_leave_view(void) {
  if (!E.git.timeline_viewing || !g_timeline_live) return;
  buffer_free(E.buf);
  E.buf = g_timeline_live;
  g_timeline_live = NULL;
  E.buffers[E.active_buf].buf = E.buf;
  if (g_plugin_ctx) g_plugin_ctx->buf = E.buf;
  E.cx = g_timeline_cx;
  E.cy = g_timeline_cy;
  E.render.scroll_row = g_timeline_scroll;
  E.git.timeline_viewing = false;
  E.git.diff_overlay_active = false;
  if (E.git.repo_open && E.filepath) gutter_invalidate();
  E.render.full_redraw = true;
}

static void timeline_view_commit(int idx) {
  if (idx < 0 || idx >= E.git.commit_count) return;
  if (E.collab_active && E.buf == E.collab_buf && !E.git.timeline_viewing) {
    /* the view swaps the buffer out; the collaborator's edits need it */
    render_set_status(&E.render, "Timeline is unavailable while co-editing this buffer");
    return;
  }
  GitCommit *c = &E.git.commits[idx];
  char *content = git_file_at_commit(&E.git, E.filepath, c->sha);
  if (!content) {
    render_set_status(&E.render, "%s did not exist at %s", path_basename(E.filepath),
                      c->short_sha);
    return;
  }
  if (E.git.timeline_viewing) {
    buffer_free(E.buf); /* replacing an older historical view */
  } else {
    g_timeline_live = E.buf;
    g_timeline_cx = E.cx;
    g_timeline_cy = E.cy;
    g_timeline_scroll = E.render.scroll_row;
  }
  size_t content_len = strlen(content);
  if (textops_detect_crlf(content, content_len)) {
    size_t n = 0;
    char *lf = textops_crlf_to_lf(content, content_len, &n);
    if (lf) {
      free(content);
      content = lf;
      content_len = n;
    }
  }
  E.buf = buffer_new(content, content_len);
  free(content);
  E.buffers[E.active_buf].buf = E.buf;
  if (g_plugin_ctx) g_plugin_ctx->buf = E.buf;
  E.git.timeline_viewing = true;
  E.selection_active = false;
  E.extra_cursor_count = 0;
  size_t lc = buffer_line_count(E.buf);
  if (lc == 0 || (size_t)E.cy >= lc) E.cy = lc ? (int)lc - 1 : 0;
  clamp_cx(&E.cx, E.cy);
  render_set_status(&E.render,
                    "[READ-ONLY] %s @ %s — %s   r restore · Esc back",
                    path_basename(E.filepath), c->short_sha, c->message);
  E.render.full_redraw = true;
}

static void timeline_restore_selected(void) {
  if (E.git.commit_count <= 0 || !E.filepath || !E.filepath[0]) return;
  GitCommit *c = &E.git.commits[E.git.timeline_selected];
  char *content = git_file_at_commit(&E.git, E.filepath, c->sha);
  if (!content) {
    render_set_status(&E.render, "%s did not exist at %s", path_basename(E.filepath),
                      c->short_sha);
    return;
  }
  int cy = E.git.timeline_viewing ? E.cy : -1;
  timeline_leave_view();
  size_t clen = strlen(content);
  if (textops_detect_crlf(content, clen)) {
    /* The buffer holds LF; CRLF is restored on save. */
    size_t n = 0;
    char *lf = textops_crlf_to_lf(content, clen, &n);
    if (lf) {
      free(content);
      content = lf;
      E.buffers[E.active_buf].crlf = true;
    }
  }
  bool ok = replace_active_text(content, strlen(content));
  free(content);
  if (!ok) return;
  if (cy >= 0) {
    size_t lc = buffer_line_count(E.buf);
    E.cy = lc && (size_t)cy >= lc ? (int)lc - 1 : cy;
    clamp_cx(&E.cx, E.cy);
  }
  mark_modified();
  render_set_status(&E.render, "Restored %s from %s — Ctrl+S writes it, Ctrl+Z undoes",
                    path_basename(E.filepath), c->short_sha);
}

static void cmd_timeline_restore(void *ctx) {
  (void)ctx;
  if (!E.git.repo_open || E.git.commit_count == 0) {
    render_set_status(&E.render, "Open the git timeline (Ctrl+T) and pick a commit first");
    return;
  }
  timeline_restore_selected();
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
  mark_modified();
  E.render.full_redraw = true;
  update_completion_on_edit();
  render_set_status(&E.render, "Deleted selection");
  free(deleted);
  free(whole);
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
  bool was_split = E.split_view;
  toggle_split_view();
  if (E.split_view && !was_split)
    render_set_status(&E.render, "Split view — Ctrl+W changes pane");
  else if (!E.split_view && was_split)
    render_set_status(&E.render, "Split view closed");
}

static void cmd_split_right(void *ctx) {
  (void)ctx;
  if (split_active_pane(PANE_SIDE))
    render_set_status(&E.render, "Split right — Ctrl+W changes pane (%d panes)", E.panes.leaf_count);
}
static void cmd_split_down(void *ctx) {
  (void)ctx;
  if (split_active_pane(PANE_STACK))
    render_set_status(&E.render, "Split down — Ctrl+W changes pane (%d panes)", E.panes.leaf_count);
}
static void cmd_close_pane(void *ctx) { (void)ctx; close_active_pane(); }
static void cmd_next_pane(void *ctx) {
  (void)ctx;
  if (E.split_view) focus_other_pane();
  else render_set_status(&E.render, "Only one pane");
}
static void cmd_focus_left(void *ctx)  { (void)ctx; focus_pane_dir(PANE_LEFT); }
static void cmd_focus_right(void *ctx) { (void)ctx; focus_pane_dir(PANE_RIGHT); }
static void cmd_focus_up(void *ctx)    { (void)ctx; focus_pane_dir(PANE_UP); }
static void cmd_focus_down(void *ctx)  { (void)ctx; focus_pane_dir(PANE_DOWN); }
static void cmd_swap_panes(void *ctx)  { (void)ctx; swap_with_next_pane(); }
static void cmd_pane_wider(void *ctx)  { (void)ctx; resize_active_pane(PANE_SIDE, 5); }
static void cmd_pane_narrower(void *ctx) { (void)ctx; resize_active_pane(PANE_SIDE, -5); }
static void cmd_pane_taller(void *ctx) { (void)ctx; resize_active_pane(PANE_STACK, 5); }
static void cmd_pane_shorter(void *ctx) { (void)ctx; resize_active_pane(PANE_STACK, -5); }
static void cmd_zoom_pane(void *ctx)   { (void)ctx; toggle_pane_zoom(); }

void cmd_guild_ping(void *ctx) {
  (void)ctx;
  guild_send_ping(NULL);
}
static void cmd_ping_jump(void *ctx)   { (void)ctx; ping_action(PING_JUMP); }
static void cmd_ping_reply(void *ctx)  { (void)ctx; ping_action(PING_CHAT); }
static void cmd_ping_collab(void *ctx) { (void)ctx; ping_action(PING_COLLAB); }

void cmd_guild_share(void *ctx) {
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

/* ── Plugin host actions (worker protocol 3 and the native API) ── */

static void plugin_edit_insert(const char *text, size_t len, bool keep_cursor) {
  if (!text || len == 0 || len > 1024 || !E.buf) return;
  int cx = E.cx, cy = E.cy;
  apply_worker_insert(text, len);
  if (keep_cursor) {
    E.cx = cx;
    E.cy = cy;
  }
}

static void plugin_edit_delete_before(int n) {
  if (n <= 0 || !E.buf) return;
  size_t pos = buffer_get_offset(E.buf, E.cx, E.cy);
  size_t del = (size_t)n < pos ? (size_t)n : pos;
  if (del == 0) return;
  if (replace_range_undoable(pos - del, del, "", 0)) {
    int row, col;
    offset_to_rowcol(pos - del, &row, &col);
    E.cy = row;
    E.cx = col;
  }
}

/* Delete whole characters (UTF-8 sequences) around the cursor. */
static void plugin_edit_delete_around(int before, int after) {
  if (!E.buf || before < 0 || after < 0) return;
  char *text = buffer_get_text(E.buf);
  if (!text) return;
  size_t len = strlen(text);
  size_t pos = buffer_get_offset(E.buf, E.cx, E.cy);
  if (pos > len) pos = len;
  size_t start = pos, end = pos;
  for (int i = 0; i < before && start > 0; i++) {
    start--;
    while (start > 0 && ((unsigned char)text[start] & 0xC0) == 0x80) start--;
  }
  for (int i = 0; i < after && end < len; i++) {
    end++;
    while (end < len && ((unsigned char)text[end] & 0xC0) == 0x80) end++;
  }
  free(text);
  if (end == start) return;
  if (replace_range_undoable(start, end - start, "", 0)) {
    int row, col;
    offset_to_rowcol(start, &row, &col);
    E.cy = row;
    E.cx = col;
  }
}

static void plugin_replace_selection(const char *text, size_t len) {
  if (!E.buf || len > 65536) return;
  size_t a = buffer_get_offset(E.buf, E.anchor_cx, E.anchor_cy);
  size_t c = buffer_get_offset(E.buf, E.cx, E.cy);
  size_t start = c, end = c;
  if (E.selection_active) {
    start = a < c ? a : c;
    end = a < c ? c : a;
  }
  if (!replace_range_undoable(start, end - start, text, len) && (end > start || len > 0))
    return;
  int row, col;
  offset_to_rowcol(start + len, &row, &col);
  E.cy = row;
  E.cx = col;
  E.selection_active = false;
  E.render.full_redraw = true;
}

static void plugin_set_status_field(const char *owner, const char *text) {
  int slot = -1;
  for (int i = 0; i < E.plugin_status_count; i++)
    if (strcmp(E.plugin_status[i].owner, owner) == 0) slot = i;
  if (!text || !text[0]) {           /* clear */
    if (slot >= 0) {
      memmove(&E.plugin_status[slot], &E.plugin_status[slot + 1],
              (size_t)(E.plugin_status_count - slot - 1) * sizeof(E.plugin_status[0]));
      E.plugin_status_count--;
    }
    return;
  }
  if (slot < 0) {
    if (E.plugin_status_count >= 8) return;
    slot = E.plugin_status_count++;
    snprintf(E.plugin_status[slot].owner, sizeof(E.plugin_status[slot].owner), "%s", owner);
  }
  snprintf(E.plugin_status[slot].text, sizeof(E.plugin_status[slot].text), "%s", text);
}

/* Plugins may only open regular files inside the project. */
static bool plugin_open_file(const char *path, char *err, size_t err_cap) {
  char root[PATH_MAX], real_root[PATH_MAX], target[PATH_MAX], full[PATH_MAX];
  project_root(root, sizeof(root));
  if (!realpath(root, real_root)) {
    snprintf(err, err_cap, "no project");
    return false;
  }
  if (forge_path_is_abs(path)) snprintf(full, sizeof(full), "%s", path);
  else snprintf(full, sizeof(full), "%s/%s", real_root, path);
  struct stat st;
  if (!realpath(full, target) || stat(target, &st) != 0 || !S_ISREG(st.st_mode)) {
    snprintf(err, err_cap, "cannot open %s", path);
    return false;
  }
  size_t rl = strlen(real_root);
  if (strncmp(target, real_root, rl) != 0 || (target[rl] != '/' && rl > 1)) {
    snprintf(err, err_cap, "refused to open a file outside the project");
    return false;
  }
  open_file_at_path(target);
  return true;
}

static void plugin_goto_pos(int line, int col) {
  if (!E.buf) return;
  size_t lc = buffer_line_count(E.buf);
  int y = line - 1;
  if (lc && (size_t)y >= lc) y = (int)lc - 1;
  E.cy = y < 0 ? 0 : y;
  E.cx = col - 1;
  clamp_cx(&E.cx, E.cy);
  E.selection_active = false;
  E.render.full_redraw = true;
}

static void plugin_render_widget(const char *owner, const char *title,
                                 const char (*lines)[PLUGIN_WIDGET_LINE], int count) {
  snprintf(E.plugin_panel.owner, sizeof(E.plugin_panel.owner), "%s", owner);
  snprintf(E.plugin_panel.title, sizeof(E.plugin_panel.title), "%s", title);
  if (count > PLUGIN_WIDGET_MAX_LINES) count = PLUGIN_WIDGET_MAX_LINES;
  for (int i = 0; i < count; i++)
    snprintf(E.plugin_panel.lines[i], PLUGIN_WIDGET_LINE, "%s", lines[i]);
  E.plugin_panel.count = count;
  E.render.full_redraw = true;
}

static bool plugin_read_value(const char *what, char *out, size_t cap, bool *truncated) {
  *truncated = false;
  out[0] = '\0';
  if (!E.buf || cap == 0) return false;
  char *text = NULL;
  size_t len = 0;
  if (!strcmp(what, "selection") || !strcmp(what, "text")) {
    char *all = buffer_get_text(E.buf);
    if (!all) return false;
    size_t start = 0, end = strlen(all);
    if (what[0] == 's') {
      if (!E.selection_active) { free(all); return true; }
      size_t a = buffer_get_offset(E.buf, E.anchor_cx, E.anchor_cy);
      size_t c = buffer_get_offset(E.buf, E.cx, E.cy);
      start = a < c ? a : c;
      end = a < c ? c : a;
    }
    text = all;
    len = end - start;
    if (len >= cap) { len = cap - 1; *truncated = true; }
    /* never cut a UTF-8 sequence in half */
    while (*truncated && len > 0 && ((unsigned char)all[start + len] & 0xC0) == 0x80) len--;
    memmove(out, all + start, len);
    out[len] = '\0';
    free(text);
    return true;
  }
  if (!strcmp(what, "line")) {
    text = buffer_get_line(E.buf, E.cy);
    snprintf(out, cap, "%s", text ? text : "");
    *truncated = text && strlen(text) >= cap;
    free(text);
    return true;
  }
  if (!strcmp(what, "word")) {
    char word[256];
    get_word_at_cursor(word, sizeof(word));
    snprintf(out, cap, "%s", word);
    return true;
  }
  if (!strcmp(what, "cursor")) {
    snprintf(out, cap, "%d:%d", E.cy + 1, E.cx + 1);
    return true;
  }
  if (!strcmp(what, "stats")) {          /* "lines words bytes" */
    char *all = buffer_get_text(E.buf);
    if (!all) return false;
    size_t words = 0, bytes = strlen(all);
    bool in_word = false;
    for (size_t i = 0; i < bytes; i++) {
      bool space = isspace((unsigned char)all[i]);
      if (!space && !in_word) words++;
      in_word = !space;
    }
    free(all);
    snprintf(out, cap, "%zu %zu %zu", buffer_line_count(E.buf), words, bytes);
    return true;
  }
  if (!strcmp(what, "lineno")) {
    snprintf(out, cap, "%d", E.cy + 1);
    return true;
  }
  if (!strcmp(what, "language")) {
    snprintf(out, cap, "%s", lang_for_path(E.filepath)->id);
    return true;
  }
  return false;
}

/* ── ForgeScript host ─────────────────────────────────────────── */

_Static_assert(FS_WIDGET_LINE == PLUGIN_WIDGET_LINE, "widget line widths differ");

static void script_insert(void *ctx, const char *text) {
  (void)ctx;
  plugin_edit_insert(text, strlen(text), false);
}

static void script_replace(void *ctx, const char *text) {
  (void)ctx;
  plugin_replace_selection(text, strlen(text));
}

static void script_status(void *ctx, const char *owner, const char *text) {
  (void)ctx;
  char clean[96];
  snprintf(clean, sizeof(clean), "%s", text);
  for (char *p = clean; *p; p++)
    if ((unsigned char)*p < 0x20 || (unsigned char)*p == 0x7f) *p = ' ';
  plugin_set_status_field(owner, clean);
}

static bool script_open(void *ctx, const char *path) {
  (void)ctx;
  char err[160];
  return plugin_open_file(path, err, sizeof(err));
}

static void script_goto(void *ctx, int line) {
  (void)ctx;
  plugin_goto_pos(line, 1);
}

static void script_widget(void *ctx, const char *owner, const char *title,
                          const char (*lines)[FS_WIDGET_LINE], int count, bool in_status) {
  (void)ctx;
  if (in_status) {
    char joined[96] = "";
    size_t len = 0;
    for (int i = 0; i < count && len + 1 < sizeof(joined); i++) {
      int n = snprintf(joined + len, sizeof(joined) - len, "%s%s", i ? " " : "", lines[i]);
      if (n < 0) break;
      len += (size_t)n;
      if (len >= sizeof(joined)) len = sizeof(joined) - 1;
    }
    plugin_set_status_field(owner, joined);
    return;
  }
  /* An empty widget hides the panel only if it was the one showing. */
  if (count == 0 && strcmp(E.plugin_panel.owner, owner) != 0) return;
  if (count == E.plugin_panel.count && !strcmp(E.plugin_panel.owner, owner) &&
      !strcmp(E.plugin_panel.title, title)) {
    bool same = true;
    for (int i = 0; i < count && same; i++)
      same = !strcmp(E.plugin_panel.lines[i], lines[i]);
    if (same) return;                 /* avoid a redraw on every keystroke */
  }
  plugin_render_widget(owner, title, lines, count);
}

static bool script_read(void *ctx, const char *what, char *out, size_t cap) {
  (void)ctx;
  bool truncated;
  return plugin_read_value(what, out, cap, &truncated);
}

static void run_script_command(void *ctx) {
  fs_vm_set_context(&E.scripts, E.filepath, "");
  fs_vm_run_command(&E.scripts, (int)(intptr_t)ctx);
}

/* Palette entries for 'command' blocks; rebuilt after every (re)load. */
static void sync_script_commands(void) {
  int keep = 0;
  for (int i = 0; i < E.palette.command_count; i++)
    if (E.palette.commands[i].action != run_script_command)
      E.palette.commands[keep++] = E.palette.commands[i];
  E.palette.command_count = keep;
  int n = fs_vm_command_count(&E.scripts);
  for (int i = 0; i < n; i++)
    palette_add_command(&E.palette, fs_vm_command_title(&E.scripts, i),
                        "ForgeScript command", "", run_script_command,
                        (void *)(intptr_t)i);
}

static void clear_script_outputs(void) {
  for (int i = 0; i < E.plugin_status_count;) {
    if (!strncmp(E.plugin_status[i].owner, "script:", 7))
      plugin_set_status_field(E.plugin_status[i].owner, "");
    else
      i++;
  }
  if (!strncmp(E.plugin_panel.owner, "script:", 7)) E.plugin_panel.count = 0;
}

static void script_dirs(char user[PATH_MAX], char project[PATH_MAX]) {
  snprintf(user, PATH_MAX, "%s", config_default_path());
  char *slash = strrchr(user, '/');
  if (slash) snprintf(slash, (size_t)(PATH_MAX - (slash - user)), "/scripts");
  project[0] = '\0';
  if (E.cfg.scripts_allow_project) {
    char root[PATH_MAX];
    project_root(root, sizeof(root));
    if (strlen(root) + 14 < PATH_MAX) snprintf(project, PATH_MAX, "%s/scripts/user", root);
  }
}

static void report_script_error(void) {
  if (!E.scripts.last_error[0]) return;
  render_set_status(&E.render, "ForgeScript: %s", E.scripts.last_error);
  E.scripts.last_error[0] = '\0';
}

/* Load new script files and reload changed or deleted ones. */
static void scripts_rescan(bool initial) {
  char user[PATH_MAX], project[PATH_MAX];
  script_dirs(user, project);
  int before = E.scripts.script_count;
  unsigned failed = E.scripts.failed_loads;
  int changed = initial ? 0 : fs_vm_hot_reload(&E.scripts);
  fs_vm_load_dir(&E.scripts, user);
  if (project[0]) fs_vm_load_dir(&E.scripts, project);
  changed += E.scripts.script_count - before;
  if (initial || changed || E.scripts.failed_loads != failed) {
    clear_script_outputs();
    sync_script_commands();
    fs_vm_set_context(&E.scripts, E.filepath, "");
    fs_vm_refresh_widgets(&E.scripts);
    if (!initial && !E.scripts.last_error[0])
      render_set_status(&E.render, "ForgeScript reloaded");
  }
  report_script_error();
}

/* Widgets follow the cursor and the text. */
static void scripts_refresh_if_moved(void) {
  static unsigned long long last_rev = ~0ull;
  static int last_x = -1, last_y = -1, last_buf = -1;
  if (!E.buf) return;
  unsigned long long rev = (unsigned long long)E.buf->revision;
  if (rev == last_rev && E.cx == last_x && E.cy == last_y && E.active_buf == last_buf)
    return;
  last_rev = rev;
  last_x = E.cx;
  last_y = E.cy;
  last_buf = E.active_buf;
  fs_vm_set_context(&E.scripts, E.filepath, "");
  fs_vm_refresh_widgets(&E.scripts);
}

void invite_accept_submit(const char *code) {
  char clean[PROMPT_INPUT_MAX];
  size_t n = 0;
  for (; *code && n + 1 < sizeof(clean); code++)   /* drop pasted whitespace */
    if (!isspace((unsigned char)*code)) clean[n++] = *code;
  clean[n] = '\0';
  if (!E.ipc.connected) render_set_status(&E.render, "Not connected to forge-net");
  else if (!n) render_set_status(&E.render, "No invite code given");
  else if (ipc_send_kv("INVITE_ACCEPT", "code", clean, NULL))
    render_set_status(&E.render, "Checking invite...");
}

/* ══════════════════════════════════════════════════════════════
   Undo history
   ══════════════════════════════════════════════════════════════ */

static const char *undo_label(const UndoEntry *e) {
  static char label[160];
  undo_describe(e, label, sizeof(label));
  return label;
}

/* Apply one undo-tree step to the buffer (forward = redo). The stack has
   already moved; if the edit can't be applied (too large while co-editing)
   the stack is moved back. Collaborators receive the same edits. */
static bool apply_undo_entry(UndoEntry *e, bool forward) {
  const char *remove_text = forward ? e->text : (e->type == UNDO_REPLACE ? e->replacement : e->text);
  size_t remove_len = 0, insert_len = 0;
  const char *insert_text = NULL;
  switch (e->type) {
  case UNDO_INSERT:
    if (forward) { insert_text = e->text; insert_len = e->len; }
    else remove_len = e->len;
    break;
  case UNDO_DELETE:
    if (forward) remove_len = e->len;
    else { insert_text = e->text; insert_len = e->len; }
    break;
  case UNDO_REPLACE:
    remove_len = forward ? e->len : e->replacement_len;
    insert_text = forward ? e->replacement : e->text;
    insert_len = forward ? e->replacement_len : e->len;
    break;
  }
  if (E.collab_active && (remove_len > 512 || insert_len > 512)) {
    E.undo.current = forward ? e->parent : e;   /* undo the stack move */
    render_set_status(&E.render, "Change too large to undo while co-editing (limit 512 bytes)");
    return false;
  }
  if (e->seq < E.undo.barrier) {
    /* a collaborator edited after this change: its offsets are stale */
    E.undo.current = forward ? e->parent : e;
    render_set_status(&E.render, "Can't undo past a collaborator's edit");
    return false;
  }
  (void)remove_text;
  if (remove_len) {
    char *old = malloc(remove_len + 1);
    size_t got = old ? buffer_read_range(E.buf, e->pos, old, remove_len) : 0;
    buffer_delete(E.buf, e->pos, remove_len);
    if (old) {
      send_collab_op((int)e->pos, false, old, (int)got);
      free(old);
    }
  }
  if (insert_len) {
    buffer_insert(E.buf, e->pos, insert_text, insert_len);
    send_collab_op((int)e->pos, true, insert_text, (int)insert_len);
  }
  if (forward) {
    /* cursor after the re-applied change */
    offset_to_rowcol(e->pos + insert_len, &E.cy, &E.cx);
  } else {
    E.cx = e->cx;
    E.cy = e->cy;
  }
  clamp_cx(&E.cx, E.cy);
  E.selection_active = false;
  E.modified = !undo_at_saved(&E.undo);
  E.render.full_redraw = true;
  E.lsp_dirty = true;
  get_time(&E.lsp_last_edit);
  return true;
}

/* Rows of the panel: entries newest first, the original text last. */
static UndoEntry **undo_panel_rows(size_t *count) {
  size_t cap = E.undo.count + 1;
  UndoEntry **rows = malloc(cap * sizeof(*rows));
  *count = rows ? undo_list(&E.undo, rows, cap) : 0;
  return rows;
}

static void undo_panel_jump(void) {
  size_t n = 0;
  UndoEntry **rows = undo_panel_rows(&n);
  if (!rows) return;
  if (E.undo_panel.selected < 0 || (size_t)E.undo_panel.selected >= n) {
    free(rows);
    return;
  }
  UndoEntry *target = rows[E.undo_panel.selected];
  free(rows);
  int steps = 0;
  bool forward;
  UndoEntry *e;
  while ((e = undo_step_toward(&E.undo, target, &forward)) != NULL) {
    if (!apply_undo_entry(e, forward)) break;
    steps++;
  }
  if (E.undo.current == target)
    render_set_status(&E.render, "Undo history: %s (%d step%s)", undo_label(target),
                      steps, steps == 1 ? "" : "s");
}

static void cmd_toggle_undo_history(void *ctx) {
  (void)ctx;
  E.undo_panel.visible = !E.undo_panel.visible;
  if (E.undo_panel.visible) {
    /* start on the current state */
    size_t n = 0;
    UndoEntry **rows = undo_panel_rows(&n);
    E.undo_panel.selected = 0;
    for (size_t i = 0; rows && i < n; i++)
      if (rows[i] == E.undo.current) E.undo_panel.selected = (int)i;
    free(rows);
    focus_panel("undo_history");
  } else if (focus_is("undo_history")) {
    focus_editor();
  }
  E.render.full_redraw = true;
}

static void render_undo_panel(Rect rc) {
  ForgeTheme *t = &E.theme;
  size_t n = 0;
  UndoEntry **rows = undo_panel_rows(&n);
  if (!rows) return;
  int list_h = rc.h - 1;
  if (E.undo_panel.selected >= (int)n) E.undo_panel.selected = (int)n - 1;
  if (E.undo_panel.selected < 0) E.undo_panel.selected = 0;
  if (E.undo_panel.selected < E.undo_panel.scroll) E.undo_panel.scroll = E.undo_panel.selected;
  if (list_h > 0 && E.undo_panel.selected >= E.undo_panel.scroll + list_h)
    E.undo_panel.scroll = E.undo_panel.selected - list_h + 1;
  bool focused = focus_is("undo_history");
  char buf[32768];
  int bl = 0;
#define UP(...) do { int _n = snprintf(buf + bl, sizeof(buf) - (size_t)bl, __VA_ARGS__); \
                     if (_n > 0 && bl + _n < (int)sizeof(buf)) bl += _n; } while (0)
  for (int r = 0; r < rc.h; r++) {
    UP("\x1b[%d;%dH\x1b[0m\x1b[48;2;%u;%u;%um", rc.row + r, rc.col, t->gutter_bg.r,
       t->gutter_bg.g, t->gutter_bg.b);
    char line[256];
    if (r == 0) {
      UP("\x1b[1m\x1b[38;2;%u;%u;%um", t->accent.r, t->accent.g, t->accent.b);
      snprintf(line, sizeof(line), " Undo history · %zu change%s%s", n - 1, n == 2 ? "" : "s",
               focused ? "  Enter jump · Esc" : "");
    } else {
      int idx = E.undo_panel.scroll + r - 1;
      line[0] = '\0';
      if (idx < (int)n) {
        UndoEntry *e = rows[idx];
        bool current = e == E.undo.current, applied = undo_is_applied(&E.undo, e);
        bool selected = idx == E.undo_panel.selected;
        if (selected && focused)
          UP("\x1b[48;2;%u;%u;%um", t->selection.r, t->selection.g, t->selection.b);
        if (current)
          UP("\x1b[1m\x1b[38;2;%u;%u;%um", t->accent.r, t->accent.g, t->accent.b);
        else if (applied)
          UP("\x1b[38;2;%u;%u;%um", t->fg.r, t->fg.g, t->fg.b);
        else
          UP("\x1b[38;2;%u;%u;%um", t->comment.r, t->comment.g, t->comment.b);
        char when[16] = "";
        struct tm tmv;
        if (localtime_r(&e->time, &tmv)) strftime(when, sizeof(when), "%H:%M:%S", &tmv);
        /* ▶ current · ● applied · ○ undone / another branch; ✓ saved */
        snprintf(line, sizeof(line), " %s %s %s%s", current ? "\xe2\x96\xb6" : applied ? "\xe2\x97\x8f" : "\xe2\x97\x8b",
                 when, undo_label(e), e == E.undo.saved ? " \xe2\x9c\x93" : "");
      }
    }
    size_t cut = utf8_byte_col(line, strlen(line), (size_t)(rc.w > 0 ? rc.w : 0));
    UP("%.*s", (int)cut, line);
    for (int used = (int)utf8_display_width(line, cut); used < rc.w; used++) UP(" ");
    UP("\x1b[22m");
  }
  UP("\x1b[0m");
#undef UP
  free(rows);
  (void)write(STDOUT_FILENO, buf, (size_t)bl);
}

static bool handle_undo_panel_key(int key) {
  if (!focus_is("undo_history")) return false;
  int n = (int)E.undo.count + 1;
  switch (key) {
  case KEY_ARROW_UP: case 'k': if (E.undo_panel.selected > 0) E.undo_panel.selected--; break;
  case KEY_ARROW_DOWN: case 'j': if (E.undo_panel.selected < n - 1) E.undo_panel.selected++; break;
  case KEY_PAGE_UP: E.undo_panel.selected -= 10; if (E.undo_panel.selected < 0) E.undo_panel.selected = 0; break;
  case KEY_PAGE_DOWN: E.undo_panel.selected += 10; if (E.undo_panel.selected >= n) E.undo_panel.selected = n - 1; break;
  case KEY_HOME: E.undo_panel.selected = 0; break;
  case KEY_END: E.undo_panel.selected = n - 1; break;
  case '\r': case '\n': case ' ': undo_panel_jump(); break;
  case KEY_ESC: focus_editor(); break;
  case 'q': E.undo_panel.visible = false; focus_editor(); break;
  default: return false;
  }
  E.render.full_redraw = true;
  return true;
}

/* ══════════════════════════════════════════════════════════════
   Git: live gutter, hunks, commit, branches, compare with HEAD
   ══════════════════════════════════════════════════════════════ */

/* The gutter compares the buffer (saved or not) with the staged version,
   so markers follow typing. The index copy is re-read every 2 s or after
   anything that may change it. */
static struct {
  char *index_text;
  size_t index_len;
  char path[PATH_MAX];
  unsigned long long rev;
  struct timespec checked;
  bool dirty;
} g_gutter;

void gutter_invalidate(void) { g_gutter.dirty = true; }

static void strip_cr(char *text, size_t *len) {
  size_t o = 0;
  for (size_t i = 0; i < *len; i++)
    if (!(text[i] == '\r' && i + 1 < *len && text[i + 1] == '\n')) text[o++] = text[i];
  text[o] = '\0';
  *len = o;
}

static void gutter_update(void) {
  if (!E.git.repo_open || !E.buf || !E.filepath || !E.filepath[0] ||
      E.git.timeline_viewing || E.git.diff_overlay_active ||
      E.buffers[E.active_buf].recovered_view)
    return;
  struct timespec now;
  get_time(&now);
  bool reread = g_gutter.dirty || strcmp(g_gutter.path, E.filepath) != 0 ||
                ms_between(&g_gutter.checked, &now) >= 2000;
  unsigned long long rev = (unsigned long long)E.buf->revision;
  if (!reread && rev == g_gutter.rev) return;
  if (reread) {
    free(g_gutter.index_text);
    g_gutter.index_len = 0;
    g_gutter.index_text = git_index_content(&E.git, E.filepath, &g_gutter.index_len);
    if (g_gutter.index_text && E.buffers[E.active_buf].crlf)
      strip_cr(g_gutter.index_text, &g_gutter.index_len);
    snprintf(g_gutter.path, sizeof(g_gutter.path), "%s", E.filepath);
    g_gutter.checked = now;
    g_gutter.dirty = false;
  }
  g_gutter.rev = rev;
  int before = E.git.diff_count;
  static GitDiffLine prev[64];
  int keep = before < 64 ? before : 64;
  memcpy(prev, E.git.diff, (size_t)keep * sizeof(prev[0]));
  if (!g_gutter.index_text) {          /* untracked or new: nothing to compare */
    E.git.diff_count = 0;
  } else {
    char *text = buffer_get_text(E.buf);
    if (!text) return;
    git_diff_texts(&E.git, g_gutter.index_text, g_gutter.index_len, text, strlen(text));
    free(text);
  }
  if (E.git.diff_count != before ||
      memcmp(prev, E.git.diff, (size_t)keep * sizeof(prev[0])) != 0 || before > 64)
    E.render.full_redraw = true;
}

static bool git_ready(void) {
  if (!E.git.repo_open) {
    render_set_status(&E.render, "Not in a git repository");
    return false;
  }
  if (!E.filepath || !E.filepath[0] || E.buffers[E.active_buf].recovered_view) {
    render_set_status(&E.render, "Git works on files; this tab is not one");
    return false;
  }
  if (E.git.timeline_viewing) timeline_leave_view();
  return true;
}

static void git_after_change(void) {
  gutter_invalidate();
  E.git_status_time.tv_sec = 0;
  refresh_git_status(true);
  git_refresh_branch(&E.git);
  if (E.git.timeline_visible && E.filepath) git_refresh_log(&E.git, E.filepath);
  E.render.full_redraw = true;
}

/* Hunk staging works on the file on disk, so the buffer must be saved. */
static bool git_saved_or_say(void) {
  if (!E.modified) return true;
  render_set_status(&E.render, "Save first (Ctrl+S): staging works on the file on disk");
  return false;
}

static void git_hunk_command(bool stage) {
  if (!git_ready() || !git_saved_or_say()) return;
  char err[256] = "";
  int r = stage ? git_stage_hunk(&E.git, E.filepath, E.cy, err, sizeof(err))
                : git_unstage_hunk(&E.git, E.filepath, E.cy, err, sizeof(err));
  if (r > 0)
    render_set_status(&E.render, "%s the change at line %d", stage ? "Staged" : "Unstaged", E.cy + 1);
  else if (r == 0)
    render_set_status(&E.render, "No %s change at line %d", stage ? "unstaged" : "staged", E.cy + 1);
  else
    render_set_status(&E.render, "Git: %s", err);
  git_after_change();
}

static void cmd_git_stage_hunk(void *ctx) { (void)ctx; git_hunk_command(true); }
static void cmd_git_unstage_hunk(void *ctx) { (void)ctx; git_hunk_command(false); }

static size_t text_line_offset(const char *text, size_t len, int line) {
  size_t off = 0;
  for (int l = 0; l < line && off < len; l++) {
    const char *nl = memchr(text + off, '\n', len - off);
    if (!nl) return len;
    off = (size_t)(nl - text) + 1;
  }
  return off;
}

/* Put the staged version of the block under the cursor back into the
   buffer (one undo step). Works on unsaved edits too. */
static void cmd_git_revert_hunk(void *ctx) {
  (void)ctx;
  if (!git_ready()) return;
  gutter_invalidate();
  gutter_update();
  if (!g_gutter.index_text) {
    render_set_status(&E.render, "This file is not tracked by git");
    return;
  }
  char *text = buffer_get_text(E.buf);
  if (!text) return;
  size_t len = strlen(text);
  GitHunk h;
  if (!git_text_hunk_at(g_gutter.index_text, g_gutter.index_len, text, len, E.cy, &h)) {
    free(text);
    render_set_status(&E.render, "No change at line %d", E.cy + 1);
    return;
  }
  size_t ns = text_line_offset(text, len, h.new_start);
  size_t ne = text_line_offset(text, len, h.new_start + h.new_lines);
  size_t os = text_line_offset(g_gutter.index_text, g_gutter.index_len, h.old_start);
  size_t oe = text_line_offset(g_gutter.index_text, g_gutter.index_len, h.old_start + h.old_lines);
  free(text);
  if (replace_range_undoable(ns, ne - ns, g_gutter.index_text + os, oe - os)) {
    E.cy = h.new_start;
    size_t lc = buffer_line_count(E.buf);
    if (lc && (size_t)E.cy >= lc) E.cy = (int)lc - 1;
    E.cx = 0;
    render_set_status(&E.render, "Reverted %d line%s to the staged version (Ctrl+Z undoes)",
                      h.old_lines > h.new_lines ? h.old_lines : h.new_lines,
                      (h.old_lines > h.new_lines ? h.old_lines : h.new_lines) == 1 ? "" : "s");
  }
}

static void git_file_command(bool stage) {
  if (!git_ready() || !git_saved_or_say()) return;
  char err[256] = "";
  bool ok = stage ? git_stage_file(&E.git, E.filepath, err, sizeof(err))
                  : git_unstage_file(&E.git, E.filepath, err, sizeof(err));
  if (ok)
    render_set_status(&E.render, "%s %s", stage ? "Staged" : "Unstaged", path_basename(E.filepath));
  else
    render_set_status(&E.render, "Git: %s", err);
  git_after_change();
}

static void cmd_git_stage_file(void *ctx) { (void)ctx; git_file_command(true); }
static void cmd_git_unstage_file(void *ctx) { (void)ctx; git_file_command(false); }

static void cmd_git_commit(void *ctx) {
  (void)ctx;
  if (!E.git.repo_open) {
    render_set_status(&E.render, "Not in a git repository");
    return;
  }
  int n = git_staged_count(&E.git);
  if (n == 0) {
    render_set_status(&E.render, "Nothing staged: use Git: Stage File or Stage Hunk first");
    return;
  }
  char label[256];
  snprintf(label, sizeof(label), "Commit %d file%s to %s:", n, n == 1 ? "" : "s",
           E.git.branch[0] ? E.git.branch : "HEAD");
  prompt_open_text(&E.prompt, PK_GIT_COMMIT, 0, label, "");
}

static void git_commit_submit(const char *message) {
  while (*message == ' ') message++;
  if (!message[0]) {
    render_set_status(&E.render, "Commit cancelled: empty message");
    return;
  }
  char err[256] = "", sha[8] = "";
  if (git_commit_index(&E.git, message, sha, err, sizeof(err))) {
    render_set_status(&E.render, "Committed %s: %s", sha, message);
    /* [hooks] on_git_commit runs in the work tree, with $FILE the current
       file and FORGE_COMMIT / FORGE_COMMIT_MESSAGE set. */
    if (E.cfg.hook_on_git_commit[0]) {
      char commit_env[32], msg_env[600];
      snprintf(commit_env, sizeof(commit_env), "FORGE_COMMIT=%s", sha);
      snprintf(msg_env, sizeof(msg_env), "FORGE_COMMIT_MESSAGE=%s", message);
      const char *env[] = {commit_env, msg_env, NULL};
      plugin_run_hook_env(E.cfg.hook_on_git_commit, E.filepath, git_workdir(&E.git), env);
    }
  } else
    render_set_status(&E.render, "Commit failed: %s", err);
  git_after_change();
}

/* After a checkout, every open file is read again. A file the new branch
   does not have keeps its text and is marked unsaved, never emptied. */
static void reload_buffers_after_checkout(int *reloaded, int *missing) {
  *reloaded = *missing = 0;
  int original = E.active_buf;
  for (int i = 0; i < E.buffer_count; i++) {
    if (!E.buffers[i].filepath[0] || E.buffers[i].recovered_view) continue;
    if (i != E.active_buf) switch_buffer(i);
    if (access(E.filepath, F_OK) == 0) {
      reload_active_from_disk();
      file_stamp(E.filepath, &E.buffers[E.active_buf].disk_stamp);
      (*reloaded)++;
    } else {
      E.modified = true;
      E.buffers[E.active_buf].modified = true;
      (*missing)++;
    }
  }
  if (original != E.active_buf && original < E.buffer_count) switch_buffer(original);
}

static bool git_can_switch(void) {
  if (E.collab_active) {
    render_set_status(&E.render, "End the co-editing session before switching branches");
    return false;
  }
  for (int i = 0; i < E.buffer_count; i++) {
    if (entry_modified(i) && E.buffers[i].filepath[0]) {
      render_set_status(&E.render, "Save or close %s before switching branches",
                        path_basename(E.buffers[i].filepath));
      return false;
    }
  }
  return true;
}

static void git_switch_to(const char *name) {
  if (!git_can_switch()) return;
  if (E.git.timeline_viewing) timeline_leave_view();
  char err[256] = "";
  if (!git_switch_branch(&E.git, name, err, sizeof(err))) {
    render_set_status(&E.render, "Can't switch to %s: %s", name, err);
    return;
  }
  int reloaded, missing;
  reload_buffers_after_checkout(&reloaded, &missing);
  git_after_change();
  if (E.explorer.visible) explorer_refresh(&E.explorer);
  if (missing)
    render_set_status(&E.render, "On %s · %d file%s not on this branch, kept as unsaved", name,
                      missing, missing == 1 ? "" : "s");
  else
    render_set_status(&E.render, "On %s", name);
}

static char g_branch_names[64][128];
static int g_branch_count;

static void branch_chosen(int index, void *ctx) {
  (void)ctx;
  if (index == 0) {
    if (git_can_switch())
      prompt_open_text(&E.prompt, PK_GIT_NEW_BRANCH, 0, "New branch from HEAD:", "");
    return;
  }
  if (index - 1 >= g_branch_count) return;
  if (!strcmp(g_branch_names[index - 1], E.git.branch)) {
    render_set_status(&E.render, "Already on %s", E.git.branch);
    return;
  }
  git_switch_to(g_branch_names[index - 1]);
}

static void cmd_git_switch_branch(void *ctx) {
  (void)ctx;
  if (!E.git.repo_open) {
    render_set_status(&E.render, "Not in a git repository");
    return;
  }
  g_branch_count = git_list_branches(&E.git, g_branch_names, 64);
  palette_open_pick(&E.palette, "Switch Branch", "No branches", branch_chosen, NULL);
  palette_pick_add(&E.palette, "+ New branch\xe2\x80\xa6", "from the current commit");
  for (int i = 0; i < g_branch_count; i++)
    palette_pick_add(&E.palette, g_branch_names[i],
                     !strcmp(g_branch_names[i], E.git.branch) ? "current" : "");
  palette_pick_done(&E.palette);
}

static void git_new_branch_submit(const char *name) {
  char err[256] = "";
  if (git_create_branch(&E.git, name, err, sizeof(err))) {
    render_set_status(&E.render, "Created and switched to %s", name);
    git_after_change();
  } else {
    render_set_status(&E.render, "Can't create %s: %s", name, err);
  }
}

/* The HEAD version beside the buffer, in the other pane. */
static void cmd_git_compare_head(void *ctx) {
  (void)ctx;
  if (!git_ready()) return;
  size_t len = 0;
  char *head = git_head_content(&E.git, E.filepath, &len);
  if (!head) {
    render_set_status(&E.render, "%s is not in the last commit", path_basename(E.filepath));
    return;
  }
  if (E.buffers[E.active_buf].crlf) strip_cr(head, &len);
  char title[160];
  snprintf(title, sizeof(title), "HEAD \xc2\xb7 %s", path_basename(E.filepath));
  int idx = -1;
  for (int i = 0; i < E.buffer_count; i++)
    if (i != E.active_buf && !E.buffers[i].filepath[0] && !strcmp(E.buffers[i].scratch_title, title))
      idx = i;
  if (idx >= 0) {
    buffer_free(E.buffers[idx].buf);       /* refresh an existing comparison */
    E.buffers[idx].buf = buffer_new(head, len);
  } else {
    if (E.buffer_count >= MAX_BUFFERS) {
      free(head);
      render_set_status(&E.render, "Too many open buffers to compare");
      return;
    }
    idx = add_buffer(buffer_new(head, len), NULL);
    snprintf(E.buffers[idx].scratch_title, sizeof(E.buffers[idx].scratch_title), "%s", title);
    E.buffers[idx].check_recovery = false;
  }
  free(head);
  if (!E.split_view) toggle_split_view();
  if (E.split_view) {
    E.pane_buffer[other_pane()] = idx;
    E.pane_scroll_row[other_pane()] = E.render.scroll_row;
    restore_pane_scrolls();
    render_set_status(&E.render, "Other pane: %s · gutter marks your changes · Ctrl+W switches pane", title);
  }
  E.render.full_redraw = true;
}

/* Alt+G: every git action in one list. */
static const struct { const char *label, *detail; PaletteAction fn; } g_git_menu[] = {
  {"Stage Hunk", "the change under the cursor", cmd_git_stage_hunk},
  {"Unstage Hunk", "take it back out of the index", cmd_git_unstage_hunk},
  {"Revert Hunk", "restore the staged lines in the buffer", cmd_git_revert_hunk},
  {"Stage File", "the whole file", cmd_git_stage_file},
  {"Unstage File", "", cmd_git_unstage_file},
  {"Commit\xe2\x80\xa6", "the staged changes", cmd_git_commit},
  {"Switch Branch\xe2\x80\xa6", "or create one", cmd_git_switch_branch},
  {"Compare with HEAD", "last commit in the other pane", cmd_git_compare_head},
  {"Timeline", "this file's history (Ctrl+T)", cmd_toggle_timeline},
};

static void git_menu_chosen(int index, void *ctx) {
  (void)ctx;
  if (index >= 0 && index < (int)(sizeof(g_git_menu) / sizeof(g_git_menu[0])))
    g_git_menu[index].fn(NULL);
}

static void cmd_git_menu(void *ctx) {
  (void)ctx;
  char title[160];
  snprintf(title, sizeof(title), "Git%s%s", E.git.branch[0] ? " \xc2\xb7 " : "", E.git.branch);
  palette_open_pick(&E.palette, title, "", git_menu_chosen, NULL);
  for (size_t i = 0; i < sizeof(g_git_menu) / sizeof(g_git_menu[0]); i++)
    palette_pick_add(&E.palette, g_git_menu[i].label, g_git_menu[i].detail);
  palette_pick_done(&E.palette);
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
    "   Alt+E    File Explorer",
    "   F1       All Shortcuts",
    "   Ctrl+Q   Quit",
    "",
    "   :collab <peer>   Co-edit (again: add people)",
    "   :collab_accept   Join an invitation",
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

  /* Shortcut lines share one left edge; everything else is centered. */
  int block_w = 0;
  for (int i = 0; i < line_count; i++) {
    if (strncmp(lines[i], "   ", 3) != 0) continue;
    int dw = (int)utf8_display_width(lines[i], strlen(lines[i]));
    if (dw > block_w) block_w = dw;
  }
  int text_area = w - E.render.gutter_w_last - 1;
  int area_left = E.render.gutter_w_last + 2;

  for (int i = 0; i < line_count && blen < (int)sizeof(buf) - 256; i++) {
    const char *text = lines[i];
    int text_len = (int)strlen(text);
    if (text_len == 0) continue;
    int dw = (int)utf8_display_width(text, (size_t)text_len);
    bool shortcut = strncmp(text, "   ", 3) == 0;
    if ((shortcut ? block_w : dw) > text_area) continue; /* pane too narrow */
    int pad_left = area_left + (text_area - (shortcut ? block_w : dw)) / 2;
    if (start_row + i > h - 1) break;

    WPRINTF("\x1b[%d;%dH", start_row + i + E.render.viewport_row,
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
    } else if (shortcut) {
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
        if (indent_with_spaces()) {
            int spaces = indent_width() - (tcs[k].cx % indent_width());
            char tab_buf[32];
            for (int i = 0; i < spaces && i < 31; i++)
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
#ifndef FORGE_VERSION
#define FORGE_VERSION "0.3.0"
#endif

static void print_usage(FILE *out) {
  fprintf(out,
          "Usage: forge [options] [folder] [file[:line[:col]] ...]\n"
          "       forge plugin build <worker.c> [output]\n"
          "       forge plugin list | info NAME | install DIR | enable NAME | disable NAME | remove NAME\n"
          "       forge plugin search TERM [--offline]\n"
          "\n"
          "Opens each file in its own tab (missing files are created on save).\n"
          "A folder becomes the working directory and opens in the explorer.\n"
          "\n"
          "Options:\n"
          "  -h, --help       show this help and exit\n"
          "  -v, --version    print the version and exit\n"
          "      --setup      set your Guild handle, guild, colour and port, then list who is on the LAN\n"
          "  +N               put the cursor on line N of the next file\n"
          "  --               treat the remaining arguments as file names\n"
          "\n"
          "Config: ~/.config/forge/config.toml   Keys: F1\n");
}

typedef struct {
  const char *path;
  int line, col; /* 1-based, 0 = unset */
} CliFile;

/* Split "path:12:4" into path/line/col when the suffix is numeric and the
   literal path does not exist. */
static void cli_split_position(const char *arg, char *path, size_t cap,
                               int *line, int *col) {
  snprintf(path, cap, "%s", arg);
  *line = *col = 0;
  struct stat sb;
  if (stat(path, &sb) == 0) return;
  for (int pass = 0; pass < 2; pass++) {
    char *colon = strrchr(path, ':');
    if (!colon || colon == path || !colon[1]) return;
    char *end;
    long v = strtol(colon + 1, &end, 10);
    if (*end || v <= 0 || v > INT_MAX) return;
    *colon = '\0';
    if (pass == 0) *line = (int)v;
    else { *col = *line; *line = (int)v; }
    if (stat(path, &sb) == 0) return;
  }
}

/* Draw one pane that does not have the keyboard, with its own view state. */
static void render_other_pane(int other_pane) {
  RenderState *sr = &E.xr[other_pane];
  UIRegistry *su = &E.xui[other_pane];
  int other_idx = E.pane_buffer[other_pane];
  if (other_idx < 0 || other_idx >= E.buffer_count) other_idx = E.active_buf;
  BufferEntry *other = &E.buffers[other_idx];
  E.pane_buffer[E.active_pane] = E.active_buf;
  E.pane_scroll_row[E.active_pane] = E.render.scroll_row;
  E.pane_scroll_col[E.active_pane] = E.render.scroll_col;
  sr->scroll_row = E.pane_scroll_row[other_pane];
  sr->scroll_col = E.pane_scroll_col[other_pane];
  sr->theme = &E.theme;
  sr->cfg = &E.cfg;
  sr->git = &other->git;
  sr->lsp = other->lsp_session >= 0 &&
                       other->lsp_session < E.lsp_session_count
                           ? E.lsp_sessions[other->lsp_session].client : NULL;
  sr->tab_count = E.buffer_count;
  sr->active_tab = other_idx;
  for (int t = 0; t < E.buffer_count && t < 32; t++)
    snprintf(sr->tab_names[t], 64, "%s", E.render.tab_names[t]);
  snprintf(sr->status_msg, sizeof(sr->status_msg), "%s",
           E.render.status_msg);
  sr->diag_count = other_idx == E.active_buf ? E.render.diag_count : 0;
  if (other_idx == E.active_buf && E.render.diag_count > 0)
    memcpy(sr->diagnostics, E.render.diagnostics,
           (size_t)E.render.diag_count * sizeof(E.render.diagnostics[0]));
  sr->selection_active = other_idx == E.active_buf && E.selection_active;
  sr->bracket_hl = false;
  sr->search_hits = NULL;
  sr->bottom_reserved = 0;
  sr->crlf = other->crlf;
  sr->sel_anchor_cx = E.anchor_cx;
  sr->sel_anchor_cy = E.anchor_cy;
  sr->sel_cursor_cx = E.cx;
  sr->sel_cursor_cy = E.cy;
  sr->collab_active = E.collab_active && E.collab_buf &&
      (other_idx == E.active_buf ? E.buf : E.buffers[other_idx].buf) == E.collab_buf;
  copy_collab_cursors(sr);
  utf8_set_tab_width(config_indent_width(
      &E.cfg, lang_for_path(other_idx == E.active_buf ? E.filepath
                                                      : other->filepath)->id));
  if (other_idx == E.active_buf) {
    render_frame(sr, other->buf, su, E.cx, E.cy);
  } else {
    render_frame(sr, other->buf, su, other->cx, other->cy);
  }
  E.pane_scroll_row[other_pane] = sr->scroll_row;
  E.pane_scroll_col[other_pane] = sr->scroll_col;
}

static bool any_syntax_pending(void) {
  if (E.render.syntax_pending) return true;
  for (int i = 0; i < PANES_MAX; i++)
    if (i != E.active_pane && g_pane_rects[i].present && E.xr[i].syntax_pending) return true;
  return false;
}

/* ── Session: reopen what was open in this folder ─────────────── */

static char g_session_root[PATH_MAX];   /* empty = do not save (files were named on the command line) */
static Session g_session;               /* what to restore, already filtered */
static bool g_session_have;

/* Git root of the current directory, else the directory itself, resolved. */
static void session_root_from_cwd(char *out, size_t cap) {
  char start[PATH_MAX];
  out[0] = '\0';
  if (!getcwd(start, sizeof(start))) return;
  char dir[PATH_MAX];
  snprintf(dir, sizeof(dir), "%s", start);
  for (;;) {
    char probe[PATH_MAX + 8];
    snprintf(probe, sizeof(probe), "%s/.git", dir);
    if (access(probe, F_OK) == 0) { snprintf(out, cap, "%s", dir); return; }
    char *slash = strrchr(dir, '/');
    if (!slash || slash == dir) break;
    *slash = '\0';
  }
  snprintf(out, cap, "%s", start);
}

/* Read the saved session and keep only files that are still there. */
static void session_prepare(void) {
  g_session_have = false;
  if (!g_session_root[0]) return;
  Session raw;
  if (!session_load(g_session_root, &raw)) return;
  int map[SESSION_MAX_FILES];
  Session keep;
  memset(&keep, 0, sizeof(keep));
  snprintf(keep.root, sizeof(keep.root), "%s", raw.root);
  for (int i = 0; i < SESSION_MAX_PANES; i++) keep.pane_file[i] = -1;
  for (int i = 0; i < raw.file_count; i++) {
    map[i] = -1;
    char abs[PATH_MAX];
    struct stat st;
    if (!realpath(raw.files[i], abs) || stat(abs, &st) != 0 || !S_ISREG(st.st_mode)) continue;
    if (!session_path_inside(raw.root, abs) || !session_path_storable(abs)) continue;
    map[i] = keep.file_count;
    snprintf(keep.files[keep.file_count], SESSION_PATH_MAX, "%s", abs);
    keep.line[keep.file_count] = raw.line[i];
    keep.col[keep.file_count] = raw.col[i];
    keep.file_count++;
  }
  if (keep.file_count == 0) return;
  keep.active = map[raw.active] >= 0 ? map[raw.active] : 0;
  keep.active_pane = raw.active_pane;
  for (int i = 0; i < SESSION_MAX_PANES; i++)
    keep.pane_file[i] = raw.pane_file[i] >= 0 ? map[raw.pane_file[i]] : -1;
  snprintf(keep.pane_shape, sizeof(keep.pane_shape), "%s", raw.pane_shape);
  g_session = keep;
  g_session_have = true;
}

/* Open the remaining files, put the cursors back, and give each pane its file. */
static void session_apply(void) {
  if (!g_session_have) return;
  int idx[SESSION_MAX_FILES];
  for (int i = 0; i < g_session.file_count; i++) {
    if (i > 0) open_file_at_path(g_session.files[i]);
    idx[i] = buffer_index_for_path(g_session.files[i]);
  }
  for (int i = 0; i < g_session.file_count; i++) {
    if (idx[i] < 0) continue;
    BufferEntry *be = &E.buffers[idx[i]];
    Buffer *b = idx[i] == E.active_buf ? E.buf : be->buf;
    size_t lines = buffer_line_count(b);
    int row = g_session.line[i];
    if (lines > 0 && (size_t)row >= lines) row = (int)lines - 1;
    int col = 0;
    char *text = buffer_get_line(b, row);
    if (text) {
      size_t len = strlen(text);
      col = g_session.col[i] > (int)len ? (int)len : g_session.col[i];
      while (col > 0 && ((unsigned char)text[col] & 0xC0) == 0x80) col--;
      free(text);
    }
    if (idx[i] == E.active_buf) { E.cy = row; E.cx = col; }
    else { be->cy = row; be->cx = col; }
  }
  for (int id = 0; id < PANES_MAX; id++) {
    int f = g_session.pane_file[id];
    E.pane_buffer[id] = f >= 0 && idx[f] >= 0 ? idx[f] : (idx[g_session.active] >= 0 ? idx[g_session.active] : 0);
  }
  if (E.split_view && panes_has(&E.panes, g_session.active_pane)) E.active_pane = g_session.active_pane;
  int want = E.split_view ? E.pane_buffer[E.active_pane] : idx[g_session.active];
  if (want < 0) want = 0;
  switch_buffer(want);
  E.pane_buffer[E.active_pane] = E.active_buf;
  if (E.split_view) pane_views_changed();
  if (g_session.file_count > 1)
    render_set_status(&E.render, "Restored %d files from your last session", g_session.file_count);
}

static void session_save_now(void) {
  if (!g_session_root[0] || !E.cfg.restore_session) return;
  save_active_buffer();
  Session s;
  memset(&s, 0, sizeof(s));
  snprintf(s.root, sizeof(s.root), "%s", g_session_root);
  for (int i = 0; i < SESSION_MAX_PANES; i++) s.pane_file[i] = -1;
  int map[MAX_BUFFERS];
  for (int bi = 0; bi < E.buffer_count; bi++) {
    map[bi] = -1;
    BufferEntry *be = &E.buffers[bi];
    if (!be->filepath[0] || be->scratch_title[0] || be->recovered_view ||
        (E.collab_buf && be->buf == E.collab_buf) || s.file_count >= SESSION_MAX_FILES) continue;
    char abs[PATH_MAX];
    struct stat st;
    if (!realpath(be->filepath, abs) || stat(abs, &st) != 0 || !S_ISREG(st.st_mode)) continue;
    if (!session_path_inside(g_session_root, abs) || !session_path_storable(abs)) continue;
    map[bi] = s.file_count;
    snprintf(s.files[s.file_count], SESSION_PATH_MAX, "%s", abs);
    s.line[s.file_count] = be->cy;
    s.col[s.file_count] = be->cx;
    s.file_count++;
  }
  if (s.file_count == 0) {          /* nothing left open: forget the old session */
    char file[PATH_MAX + 64];
    if (session_file_for(g_session_root, file, sizeof(file))) unlink(file);
    return;
  }
  s.active = map[E.active_buf] >= 0 ? map[E.active_buf] : 0;
  s.active_pane = E.active_pane;
  if (E.split_view) {
    panes_to_string(&E.panes, s.pane_shape, sizeof(s.pane_shape));
    /* Stored in tree order: panes_from_string numbers the panes that way. */
    int order[PANES_MAX];
    int n = panes_leaf_order(&E.panes, order);
    for (int k = 0; k < n && k < SESSION_MAX_PANES; k++) {
      int b = order[k] == E.active_pane ? E.active_buf : E.pane_buffer[order[k]];
      s.pane_file[k] = b >= 0 && b < E.buffer_count ? map[b] : -1;
      if (order[k] == E.active_pane) s.active_pane = k;
    }
  }
  (void)session_save(&s);
}

int main(int argc, char **argv) {
#ifdef _WIN32
  win_env_defaults();
#endif
  if (argc >= 2 && strcmp(argv[1], "plugin") == 0) {
    pluginmgr_set_forge_version(FORGE_VERSION);
    return plugin_cli(argc - 1, argv + 1);
  }

  static CliFile cli_files[MAX_BUFFERS];
  static char cli_paths[MAX_BUFFERS][1024];
  static char cli_dir[1024];
  int cli_count = 0;
  int pending_line = 0;
  bool only_files = false;
  for (int i = 1; i < argc; i++) {
    const char *a = argv[i];
    if (!only_files && strcmp(a, "--") == 0) { only_files = true; continue; }
    if (!only_files && (strcmp(a, "-h") == 0 || strcmp(a, "--help") == 0)) {
      print_usage(stdout);
      return 0;
    }
    if (!only_files && strcmp(a, "--setup") == 0) {
      if (argc != 2) {
        fprintf(stderr, "forge: --setup takes no other arguments\n");
        return 2;
      }
      return forge_setup();
    }
    if (!only_files && (strcmp(a, "-v") == 0 || strcmp(a, "--version") == 0)) {
      printf("forge %s\n", FORGE_VERSION);
      return 0;
    }
    if (!only_files && a[0] == '+' && a[1]) {
      char *end;
      long v = strtol(a + 1, &end, 10);
      if (*end || v <= 0) {
        fprintf(stderr, "forge: bad line number '%s'\n", a);
        return 2;
      }
      pending_line = (int)v;
      continue;
    }
    if (!only_files && a[0] == '-' && a[1]) {
      fprintf(stderr, "forge: unknown option '%s'\n\n", a);
      print_usage(stderr);
      return 2;
    }
    if (cli_count >= MAX_BUFFERS) {
      fprintf(stderr, "forge: at most %d files at once; ignoring the rest\n",
              MAX_BUFFERS);
      break;
    }
    CliFile *cf = &cli_files[cli_count];
    cli_split_position(a, cli_paths[cli_count], sizeof(cli_paths[0]), &cf->line, &cf->col);
    if (pending_line) { cf->line = pending_line; cf->col = 0; pending_line = 0; }
    char resolved[PATH_MAX];
    if (realpath(cli_paths[cli_count], resolved))
      snprintf(cli_paths[cli_count], sizeof(cli_paths[0]), "%s", resolved);
    else if (!forge_path_is_abs(cli_paths[cli_count])) {
      /* New file: make it absolute so LSP/git/swap see a stable path. */
      char cwd[1024], joined[1024];
      if (getcwd(cwd, sizeof(cwd)) &&
          snprintf(joined, sizeof(joined), "%s/%s", cwd, cli_paths[cli_count]) <
              (int)sizeof(joined))
        snprintf(cli_paths[cli_count], sizeof(cli_paths[0]), "%s", joined);
    }
    struct stat dir_check;
    if (stat(cli_paths[cli_count], &dir_check) == 0 && S_ISDIR(dir_check.st_mode)) {
      /* `forge <folder>`: work in that folder with the explorer open */
      if (cli_dir[0]) {
        fprintf(stderr, "forge: only one folder can be opened at a time\n");
        return 2;
      }
      snprintf(cli_dir, sizeof(cli_dir), "%s", cli_paths[cli_count]);
      continue;
    }
    cf->path = cli_paths[cli_count];
    cli_count++;
  }

  setlocale(LC_CTYPE, "");
  E.filepath = cli_count > 0 ? cli_files[0].path : NULL;


  session_arena = arena_new(1024 * 1024 * 16);

  signal(SIGWINCH, sigwinch_handler);
  signal(SIGPIPE, SIG_IGN); /* dead LSP server / forge-net must not kill the editor */
  signal(SIGHUP, terminate_handler);
  signal(SIGTERM, terminate_handler);
  input_enable_raw_mode();
  input_enable_mouse();
  input_enable_focus_events();

  int term_rows, term_cols;
  if (input_get_term_size(&term_rows, &term_cols) == -1) {
    perror("forge: could not get terminal size");
    exit(1);
  }
  E.term_rows = term_rows;

  /* ── Load config ──────────────────────────────────────── */
  config_default(&E.cfg);
  if (cli_dir[0] && chdir(cli_dir) != 0) {
    fprintf(stderr, "forge: cannot enter %s: %s\n", cli_dir, strerror(errno));
    return 2;
  }
  config_load(&E.cfg, config_default_path());
  g_session_root[0] = '\0';
  if (cli_count == 0) {       /* named files mean "just edit these": no restore, no save */
    session_root_from_cwd(g_session_root, sizeof(g_session_root));
    if (E.cfg.restore_session) {
      session_prepare();
      if (g_session_have) E.filepath = g_session.files[0];
    }
  }
  E.soft_wrap = E.cfg.soft_wrap;
  E.goal_col = -1;
#ifdef FORGE_HAVE_INOTIFY
  E.config_inotify_fd = inotify_init1(IN_NONBLOCK);
#else
  E.config_inotify_fd = -1;   /* elsewhere the config is polled (see the main loop) */
#endif
  if (E.config_inotify_fd != -1) {
    E.config_watch_fd = watch_config_dir(E.config_inotify_fd);
  } else {
    E.config_watch_fd = -1;
  }
  snprintf(E.guild_name, sizeof(E.guild_name), "%s", E.cfg.guild_name);
  snprintf(E.guild_handle, sizeof(E.guild_handle), "%s", E.cfg.guild_handle);
  snprintf(E.guild_last_event, sizeof(E.guild_last_event), "Not connected");

  /* ── Load theme ───────────────────────────────────────── */
  theme_load(&E.theme, E.cfg.theme_name);

  bool first_crlf = false;
  E.buf = E.filepath ? load_file_ex(E.filepath, &first_crlf) : buffer_new("", 0);

  /* Register initial buffer in multi-buffer list */
  add_buffer(E.buf, E.filepath);
  E.buffers[0].crlf = first_crlf;
  atexit(emergency_write_swaps);
  E.active_buf = 0;
  for (int i = 0; i < PANES_MAX; i++) E.pane_buffer[i] = 0;
  panes_init(&E.panes);
  E.split_view = false;
  E.active_pane = 0;
  const char *shape_text = g_session_have && g_session.pane_shape[0] ? g_session.pane_shape
                                                                      : E.cfg.pane_layout;
  if (shape_text[0]) {                 /* a saved layout: same shape, buffers fill in */
    PaneTree saved;
    if (panes_from_string(&saved, shape_text)) {
      E.panes = saved;
      E.split_view = E.panes.leaf_count > 1;
    }
  }
  E.terminal_cols = term_cols;

  ui_init(&E.ui, term_cols, term_rows);
  ui_register_builtins(&E.ui);
  render_init(&E.render, term_cols, term_rows);
  for (int i = 0; i < PANES_MAX; i++) {
    ui_init(&E.xui[i], term_cols / 2, term_rows);
    ui_register_builtins(&E.xui[i]);
    render_init(&E.xr[i], term_cols / 2, term_rows);
    render_set_theme(&E.xr[i], &E.theme);
    E.xr[i].cfg = &E.cfg;
  }
  render_set_theme(&E.render, &E.theme);
  E.render.cfg = &E.cfg;
  E.render.lsp = (struct LSPClient *)E.lsp;

  /* ── Initialize undo ──────────────────────────────────── */
  undo_init(&E.undo);

  git_reopen();
  E.render.git = &E.git;
  if (cli_dir[0]) {
    char here[PATH_MAX];
    if (getcwd(here, sizeof(here)) && open_explorer_at(here) && cli_count == 0)
      focus_panel("explorer");
  }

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
  plugin_ctx.edit_insert = plugin_edit_insert;
  plugin_ctx.edit_delete_before = plugin_edit_delete_before;
  plugin_ctx.edit_delete_around = plugin_edit_delete_around;
  plugin_ctx.replace_selection = plugin_replace_selection;
  plugin_ctx.set_status_field = plugin_set_status_field;
  plugin_ctx.open_file = plugin_open_file;
  plugin_ctx.goto_pos = plugin_goto_pos;
  plugin_ctx.render_widget = plugin_render_widget;
  plugin_ctx.read_value = plugin_read_value;
  plugin_ctx.allow_worker_read = E.cfg.allow_plugin_read;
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
    FSHost host = {
      .insert = script_insert, .replace_selection = script_replace,
      .set_status = script_status, .open_file = script_open,
      .goto_line = script_goto, .widget = script_widget, .read = script_read,
    };
    fs_vm_set_host(&E.scripts, &host);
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
  palette_add_command(&E.palette, "Save As", "Save the buffer under a new path",
                      "Alt+S", cmd_save_as, NULL);
  palette_add_command(&E.palette, "New File", "Open an empty untitled buffer",
                      "Ctrl+N", cmd_new_file, NULL);
  palette_add_command(&E.palette, "Close Buffer", "Close the current tab",
                      "Alt+W", cmd_close_buffer, NULL);
  palette_add_command(&E.palette, "Toggle Line Numbers",
                      "Show/hide line numbers", "", cmd_toggle_line_numbers,
                      NULL);
  palette_add_command(&E.palette, "Next Theme", "Cycle through themes", "",
                      cmd_next_theme, NULL);
  palette_add_command(&E.palette, "Go to Line", "Jump to a line number",
                      ":", cmd_goto_line, NULL);
  palette_add_command(&E.palette, "Open File", "Open a file", "", cmd_open_file,
                      NULL);
  palette_add_command(&E.palette, "Format File", "Format with the [lang] formatter or LSP",
                      "Alt+Shift+F", cmd_format, NULL);
  palette_add_command(&E.palette, "Find", "Search in this file (Alt+C case, Alt+W word, Alt+R regex)",
                      "Ctrl+F", cmd_find, NULL);
  palette_add_command(&E.palette, "Find and Replace", "Replace matches one by one or all at once",
                      "Ctrl+H", cmd_find_replace, NULL);
  palette_add_command(&E.palette, "Keyboard Shortcuts", "Show every key binding and command",
                      "F1", cmd_keyboard_shortcuts, NULL);
  palette_add_command(&E.palette, "Rename Symbol", "Rename everywhere via the language server (preview first)",
                      "F2", cmd_rename_symbol, NULL);
  palette_add_command(&E.palette, "Code Actions", "Quick fixes and refactorings at the cursor",
                      "Alt+.", cmd_code_actions, NULL);
  palette_add_command(&E.palette, "Signature Help", "Show the parameters of the call at the cursor",
                      "Alt+K", cmd_signature_help, NULL);
  palette_add_command(&E.palette, "Go to Symbol", "Outline of this file (or type @ in the palette)",
                      "Alt+O", cmd_goto_symbol, NULL);
  palette_add_command(&E.palette, "Go to Symbol in Project",
                      "Search every file's symbols with the language server (or type # in the palette)",
                      "", cmd_goto_workspace_symbol, NULL);
  palette_add_command(&E.palette, "Toggle Problems Panel", "Diagnostics from the language server",
                      "Alt+D", cmd_toggle_problems, NULL);
  palette_add_command(&E.palette, "Git", "All git actions", "Alt+G", cmd_git_menu, NULL);
  palette_add_command(&E.palette, "Git: Stage Hunk", "Stage the change under the cursor", "",
                      cmd_git_stage_hunk, NULL);
  palette_add_command(&E.palette, "Git: Unstage Hunk", "Take the staged change under the cursor back out",
                      "", cmd_git_unstage_hunk, NULL);
  palette_add_command(&E.palette, "Git: Revert Hunk", "Restore the staged lines under the cursor", "",
                      cmd_git_revert_hunk, NULL);
  palette_add_command(&E.palette, "Git: Stage File", "Stage the whole file", "", cmd_git_stage_file, NULL);
  palette_add_command(&E.palette, "Git: Unstage File", "Unstage the whole file", "",
                      cmd_git_unstage_file, NULL);
  palette_add_command(&E.palette, "Git: Commit", "Commit the staged changes", "", cmd_git_commit, NULL);
  palette_add_command(&E.palette, "Git: Switch Branch", "Switch to or create a branch", "",
                      cmd_git_switch_branch, NULL);
  palette_add_command(&E.palette, "Git: Compare with HEAD", "Show the last commit beside the buffer", "",
                      cmd_git_compare_head, NULL);
  palette_add_command(&E.palette, "Undo History", "Browse and restore any earlier state, including undone branches",
                      "Alt+U", cmd_toggle_undo_history, NULL);
  palette_add_command(&E.palette, "Next Problem", "Jump to the next diagnostic in this file",
                      "F8", cmd_next_problem, NULL);
  palette_add_command(&E.palette, "Previous Problem", "Jump to the previous diagnostic",
                      "F7", cmd_prev_problem, NULL);
  palette_add_command(&E.palette, "Toggle Explorer", "Show the file tree (a new · r rename · d delete)",
                      "Alt+E", cmd_toggle_explorer, NULL);
  palette_add_command(&E.palette, "Toggle Word Wrap", "Soft-wrap long lines at the window edge",
                      "Alt+Z", cmd_toggle_wrap, NULL);
  palette_add_command(&E.palette, "Focus Next Panel", "Cycle the keyboard between editor and panels",
                      "F6", cmd_focus_next_panel, NULL);
  palette_add_command(&E.palette, "Move Panel", "Dock the focused panel left, right, top or bottom",
                      "", cmd_move_panel, NULL);
  palette_add_command(&E.palette, "Maximize Panel", "Give the focused panel all the room; the editor shrinks to its minimum", "",
                      cmd_maximize_panel, NULL);
  palette_add_command(&E.palette, "Grow Panel", "Make the focused panel's slot bigger",
                      "", cmd_grow_panel, NULL);
  palette_add_command(&E.palette, "Shrink Panel", "Make the focused panel's slot smaller",
                      "", cmd_shrink_panel, NULL);
  palette_add_command(&E.palette, "Toggle Tab Bar", "Show or hide the tab bar",
                      "", cmd_toggle_tab_bar, NULL);
  palette_add_command(&E.palette, "Layout: Default", "Tabs on top, panels appear when used",
                      "", cmd_layout_default, NULL);
  palette_add_command(&E.palette, "Layout: Minimal", "No tab bar; only search panels",
                      "", cmd_layout_minimal, NULL);
  palette_add_command(&E.palette, "Layout: IDE", "Full-height explorer, tools on the right",
                      "", cmd_layout_ide, NULL);
  palette_add_command(&E.palette, "Save Layout", "Write the current panels to layout.toml",
                      "", cmd_save_layout, NULL);
  palette_add_command(&E.palette, "Record Macro", "Start or stop recording keys",
                      "Alt+Q", cmd_macro_record, NULL);
  palette_add_command(&E.palette, "Play Macro", "Replay the last recorded macro",
                      "Alt+P", cmd_macro_play, NULL);
  palette_add_command(&E.palette, "Play Macro N Times", "Replay the last macro several times",
                      "", cmd_macro_play_n, NULL);
  palette_add_command(&E.palette, "Search in Project", "Search every file under the project root (rg or grep)",
                      "Alt+F", cmd_search_project, NULL);
  palette_add_command(&E.palette, "Focus Search Results", "Move the keyboard to the results panel",
                      "", cmd_focus_results, NULL);
  palette_add_command(&E.palette, "Toggle Comment", "Comment or uncomment the selected lines",
                      "Ctrl+/", cmd_toggle_comment, NULL);
  palette_add_command(&E.palette, "Indent Lines", "Indent the selected lines",
                      "Tab", cmd_indent_lines, NULL);
  palette_add_command(&E.palette, "Dedent Lines", "Remove one indent level",
                      "Shift+Tab", cmd_dedent_lines, NULL);
  palette_add_command(&E.palette, "Move Line Up", "Move the line or selection up",
                      "Alt+Up", cmd_move_line_up, NULL);
  palette_add_command(&E.palette, "Move Line Down", "Move the line or selection down",
                      "Alt+Down", cmd_move_line_down, NULL);
  palette_add_command(&E.palette, "Jump to Matching Bracket", "Go to the bracket that pairs with the cursor",
                      "Alt+M", cmd_jump_bracket, NULL);
  palette_add_command(&E.palette, "Toggle Line Endings", "Switch the buffer between LF and CRLF",
                      "", cmd_toggle_line_endings, NULL);
  palette_add_command(&E.palette, "Restart LSP", "Restart language server", "",
                      cmd_lsp_restart, NULL);
  palette_add_command(&E.palette, "Toggle Blame", "Show/hide git blame", "",
                      cmd_toggle_blame, NULL);
  palette_add_command(&E.palette, "Toggle Timeline", "Show/hide git timeline",
                      "Ctrl+T", cmd_toggle_timeline, NULL);
  palette_add_command(&E.palette, "Git: Restore File from Timeline Commit",
                      "Replace the buffer with the selected commit's version (undoable)",
                      "r", cmd_timeline_restore, NULL);
  palette_add_command(&E.palette, "Guild Panel", "Toggle guild panel", "Ctrl+G",
                      cmd_toggle_guild, NULL);
  palette_add_command(&E.palette, "Ping", "Ping everyone at the cursor (:ping <peer> for one)", "",
                      cmd_guild_ping, NULL);
  palette_add_command(&E.palette, "Ping: Jump to Location", "Open the file and line of the last ping",
                      "Alt+Enter", cmd_ping_jump, NULL);
  palette_add_command(&E.palette, "Ping: Reply", "Send a direct message to whoever pinged you",
                      "", cmd_ping_reply, NULL);
  palette_add_command(&E.palette, "Ping: Collab", "Offer this buffer to whoever pinged you",
                      "", cmd_ping_collab, NULL);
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
  palette_add_command(&E.palette, "Split Right", "Add a pane to the right of this one", "",
                      cmd_split_right, NULL);
  palette_add_command(&E.palette, "Split Down", "Add a pane below this one", "",
                      cmd_split_down, NULL);
  palette_add_command(&E.palette, "Close Pane", "Close this pane (the buffer stays open)", "",
                      cmd_close_pane, NULL);
  palette_add_command(&E.palette, "Next Pane", "Move the keyboard to the next pane", "Ctrl+W",
                      cmd_next_pane, NULL);
  palette_add_command(&E.palette, "Focus Pane Left", "Move to the pane on the left", "",
                      cmd_focus_left, NULL);
  palette_add_command(&E.palette, "Focus Pane Right", "Move to the pane on the right", "",
                      cmd_focus_right, NULL);
  palette_add_command(&E.palette, "Focus Pane Up", "Move to the pane above", "",
                      cmd_focus_up, NULL);
  palette_add_command(&E.palette, "Focus Pane Down", "Move to the pane below", "",
                      cmd_focus_down, NULL);
  palette_add_command(&E.palette, "Swap Panes", "Exchange this pane with the next one", "",
                      cmd_swap_panes, NULL);
  palette_add_command(&E.palette, "Pane Wider", "Give this pane more columns", "",
                      cmd_pane_wider, NULL);
  palette_add_command(&E.palette, "Pane Narrower", "Give this pane fewer columns", "",
                      cmd_pane_narrower, NULL);
  palette_add_command(&E.palette, "Pane Taller", "Give this pane more rows", "",
                      cmd_pane_taller, NULL);
  palette_add_command(&E.palette, "Pane Shorter", "Give this pane fewer rows", "",
                      cmd_pane_shorter, NULL);
  palette_add_command(&E.palette, "Maximize Pane", "Show only this pane; run again to restore", "",
                      cmd_zoom_pane, NULL);
  scripts_rescan(true);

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

  /* Every further file on the command line opens in its own tab; the first
     stays focused. "+N" / "file:line:col" place the cursor. */
  for (int i = 1; i < cli_count; i++)
    open_file_at_path(cli_files[i].path);
  if (cli_count > 1) switch_buffer(0);
  session_apply();
  for (int i = 0; i < cli_count && i < E.buffer_count; i++) {
    if (cli_files[i].line <= 0) continue;
    BufferEntry *be = &E.buffers[i];
    Buffer *b = i == E.active_buf ? E.buf : be->buf;
    size_t lc = buffer_line_count(b);
    int row = cli_files[i].line - 1;
    if (lc > 0 && (size_t)row >= lc) row = (int)lc - 1;
    int col = cli_files[i].col > 0 ? cli_files[i].col - 1 : 0;
    char *line = buffer_get_line(b, row);
    int byte_col = line ? (int)utf8_byte_col(line, strlen(line), (size_t)col) : 0;
    free(line);
    if (i == E.active_buf) { E.cy = row; E.cx = byte_col; }
    else { be->cy = row; be->cx = byte_col; }
  }
  if (cli_count > 1)
    render_set_status(&E.render, "Opened %d files — Ctrl+PgUp/PgDn to switch", cli_count);
  report_config_loaded(false);

  while (E.running) {
    int key = 0;
    bool replayed = false;

    if (g_terminate) {
      save_active_buffer();
      emergency_write_swaps();
      break;
    }

    /* Macro replay feeds keys straight into dispatch, skipping the
       per-frame work (render, polling) until the queue is drained. */
    if (macro_playing(&E.macro)) {
      key = macro_next(&E.macro);
      replayed = true;
      if (key) goto dispatch_key;
    }

    /* Crash safety and on-disk changes (cheap: stat once a second). */
    if (!E.palette.visible) {
      check_recovery_for_active();
      check_active_disk_state(false);
    }
    maybe_write_swaps(false);

    /* Workers communicate through nonblocking, bounded JSON-line pipes. */
    plugin_workers_poll(&E.plugins);

    /* Handle terminal resize */
#ifdef _WIN32
    if (win_console_take_resize()) g_resized = 1;   /* no SIGWINCH on Windows */
#endif
    if (g_resized) {
      g_resized = 0;
      if (input_get_term_size(&term_rows, &term_cols) == 0) {
        E.term_rows = term_rows;
        save_pane_scrolls();
        configure_render_views(term_rows, term_cols);
        restore_pane_scrolls();
      }
    }

    /* Config hot-reload using inotify or fallback timer */
    if (E.config_inotify_fd != -1) {
      _Alignas(8) char ibuf[4096];
      ssize_t ilen = read(E.config_inotify_fd, ibuf, sizeof(ibuf));
      if (ilen > 0) {
        bool workers_were_enabled = E.cfg.allow_plugin_workers;
        bool wrap_was = E.cfg.soft_wrap;
        if (config_poll_reload(&E.cfg)) {
          if (E.cfg.soft_wrap != wrap_was) E.soft_wrap = E.cfg.soft_wrap;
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
          report_config_loaded(true);
          /* Re-add watch in case inode changed */
          if (E.config_watch_fd == -1)
            E.config_watch_fd = watch_config_dir(E.config_inotify_fd);
        }
      }
    } else {
      /* No inotify (macOS, the BSDs): look at the files' times once a second. */
      static struct timespec last_config_poll;
      if (ms_since(&last_config_poll) >= 1000) {
        get_time(&last_config_poll);
        bool workers_were_enabled = E.cfg.allow_plugin_workers;
        bool wrap_was = E.cfg.soft_wrap;
        if (config_poll_reload(&E.cfg)) {
          if (E.cfg.soft_wrap != wrap_was) E.soft_wrap = E.cfg.soft_wrap;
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
          report_config_loaded(true);
        }
      }
    }

    /* ForgeScript: pick up new or edited scripts about once a second, and
       redraw widgets when the cursor or text changes. */
    {
      static struct timespec last_scan;
      if (ms_since(&last_scan) >= 1000) {
        clock_gettime(CLOCK_MONOTONIC, &last_scan);
        scripts_rescan(false);
        if (E.collab_active) {
          collab_report_seen();
          if (collab_pending() && time(NULL) - E.collab_pending_since >= 8)
            collab_end("the editing link stopped answering");
        }
        if (E.cfg.allow_plugin_workers) {
          int moved = 0;
          for (int i = 0; i < E.plugins.search_path_count; i++)
            moved += plugin_workers_reconcile(&E.plugins, E.plugins.search_paths[i], i);
          if (moved) render_set_status(&E.render, "Plugins updated (%d change%s)", moved, moved == 1 ? "" : "s");
        }
      }
      scripts_refresh_if_moved();
      gutter_update();
      if (g_plugin_ctx) g_plugin_ctx->allow_worker_read = E.cfg.allow_plugin_read;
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
          char target_path[PATH_MAX];
          if (!lsp_uri_to_path(E.lsp->definition.uri, target_path, sizeof(target_path)))
            snprintf(target_path, sizeof(target_path), "%s", E.lsp->definition.uri);
          if (!E.filepath || buffer_index_for_real_path(target_path) != E.active_buf) {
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
          focus_panel("references");
          render_set_status(&E.render, "Found %d references", E.lsp->references.count);
        } else {
          render_set_status(&E.render, "No references found");
        }
        E.lsp->references_ready = false;
        E.render.full_redraw = true;
      }

    }
    lsp_update_diagnostics();
    lsp_process_feature_results();
    problems_refresh(false);

    /* ── Render ──────────────────────────────────────── */
    apply_layout(false);
    if (E.focus[0] && !layout_find(&g_layout, E.focus)) focus_editor(); /* panel gone */
    sync_focus_flags();
    if (E.explorer.visible) refresh_git_status(false);
    E.render.soft_wrap = E.soft_wrap;
    for (int i = 0; i < PANES_MAX; i++) E.xr[i].soft_wrap = E.soft_wrap;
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
      } else if (E.buffers[t].scratch_title[0]) {
        snprintf(E.render.tab_names[t], 64, "%s%s", E.buffers[t].scratch_title,
                 E.buffers[t].modified ? " ●" : "");
      } else {
        snprintf(E.render.tab_names[t], 64, "[scratch]");
      }
    }
    E.render.collab_active = E.collab_active && E.buf == E.collab_buf;
    copy_collab_cursors(&E.render);
    E.render.extra_cursor_count = E.extra_cursor_count;
    for (int i = 0; i < E.extra_cursor_count; i++) {
      E.render.extra_cx[i] = E.extra_cx[i];
      E.render.extra_cy[i] = E.extra_cy[i];
    }
    E.render.selection_active = E.selection_active;
    E.render.crlf = E.buffers[E.active_buf].crlf;
    E.render.macro_recording = E.macro.recording;
    E.render.extra_status_count = 0;
    for (int i = 0; i < E.plugin_status_count && E.render.extra_status_count < 8; i++)
      snprintf(E.render.extra_status[E.render.extra_status_count++], 96, "%s",
               E.plugin_status[i].text);
    if (E.find.open) find_refresh();
    E.render.bottom_reserved = findbar_height(&E.find);
    E.render.search_hits = E.find.open && E.find.find_len ? E.find.matches : NULL;
    E.render.search_hit_count = E.render.search_hits ? E.find.stored : 0;
    E.render.search_hit_current = E.find.current;
    {
      /* Matching-bracket highlight, recomputed only when something moved. */
      static uint64_t bk_rev, bk_id;
      static int bk_cx = -1, bk_cy = -1;
      static bool bk_ok;
      static int bk_l[2], bk_c[2];
      if (E.buf->revision != bk_rev || E.buf->identity != bk_id ||
          E.cx != bk_cx || E.cy != bk_cy) {
        bk_rev = E.buf->revision;
        bk_id = E.buf->identity;
        bk_cx = E.cx;
        bk_cy = E.cy;
        bk_ok = find_bracket_pair(&bk_l[0], &bk_c[0], &bk_l[1], &bk_c[1]);
      }
      E.render.bracket_hl = bk_ok;
      for (int k = 0; k < 2; k++) {
        E.render.bracket_line[k] = bk_l[k];
        E.render.bracket_col[k] = bk_c[k];
      }
    }
    E.render.sel_anchor_cx = E.anchor_cx;
    E.render.sel_anchor_cy = E.anchor_cy;
    E.render.sel_cursor_cx = E.cx;
    E.render.sel_cursor_cy = E.cy;
    if (E.split_view) {
      E.pane_buffer[E.active_pane] = E.active_buf;
      E.pane_scroll_row[E.active_pane] = E.render.scroll_row;
      E.pane_scroll_col[E.active_pane] = E.render.scroll_col;
      for (int id = 0; id < PANES_MAX; id++)
        if (id != E.active_pane && g_pane_rects[id].present) render_other_pane(id);
    }
    /* Tab stops follow the active buffer's language; the same width is
       used by cursor movement until the next frame. */
    utf8_set_tab_width(indent_width());
    render_frame(&E.render, E.buf, &E.ui, E.cx, E.cy);
    draw_docks();

    /* Render overlays */
    if (E.completion.visible) {
      int screen_row = 0, screen_col = 0;
      if (render_pos_to_screen(&E.render, E.buf, E.cy, E.cx, &screen_row, &screen_col))
        completion_render(&E.completion, &E.theme, screen_row, screen_col,
                          E.render.viewport_col + E.render.width,
                          E.render.viewport_row + E.render.height);
    }

    workspace_symbols_tick();
    if (E.palette.visible) {
      palette_render(&E.palette, &E.theme, E.terminal_cols, E.term_rows);
    }

    if (E.show_hover) {
      render_hover();
    }
    render_signature_popup();


    /* Welcome screen (no-file splash) */
    render_welcome_screen();
    ping_render();   /* over the welcome screen too: a ping can arrive with no file open */


    if (E.find.open && E.render.bottom_reserved_row > 0)
      findbar_render(&E.find, &E.theme, E.render.bottom_reserved_row,
                     E.render.viewport_col + 1, E.render.width);

    if (E.prompt.active)
      prompt_render(&E.prompt, &E.theme, E.term_rows - 1, E.terminal_cols);

    /* The terminal cursor ends where the keyboard is: in a field that drew
       it, hidden while a panel has focus, otherwise in the text. */
    if (!E.prompt.active && !E.palette.visible && !E.find.open) {
      int crow = 0, ccol = 0;
      char cb[48];
      int cn = 0;
      if (E.focus[0])
        cn = snprintf(cb, sizeof(cb), "\x1b[?25l");
      else if (render_pos_to_screen(&E.render, E.buf, E.cy, E.cx, &crow, &ccol))
        cn = snprintf(cb, sizeof(cb), "\x1b[%d;%dH\x1b[?25h", crow, ccol);
      if (cn > 0) (void)write(STDOUT_FILENO, cb, (size_t)cn);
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
          guild_request_status();
          E.guild_status_timer = 120;
        }
      }
      collab_send_cursor();
    }
    guild_idle_tick();
    if (E.ipc.connected) {
      E.collab_ipc_was_connected = true;
    } else {
      if (E.collab_ipc_was_connected) {
        /* forge-net went away: it ends our sessions, so end them here too */
        E.collab_ipc_was_connected = false;
        if (E.collab_active || E.collab_session_id > 0 || E.collab_snapshot)
          collab_reset("lost the connection to forge-net");
        E.guild_peer_handle_count = 0;
        E.guild_peer_count = 0;
      }
      /* Try reconnecting periodically — auto-spawns forge-net if needed */
      ipc_try_connect(&E.ipc);
    }

    /* A big C file is still being parsed in slices: come back quickly. */
    input_set_idle_ms(any_syntax_pending() ? 2 : 0);
    key = input_read_key();
  dispatch_key:

    /* Timeout — no keypress. Re-render so LSP results appear
       as soon as they arrive without waiting for another key. */
    if (key == 0) {
      E.render.full_redraw = true;
      continue;
    }
    plugin_note_input();
    if (key != KEY_FOCUS_IN && key != KEY_FOCUS_OUT) guild_note_input();

    if (key == KEY_FOCUS_IN) {
      check_active_disk_state(true);
      continue;
    }

    if (key != KEY_ARROW_UP && key != KEY_ARROW_DOWN && key != KEY_PAGE_UP &&
        key != KEY_PAGE_DOWN && key != KEY_SHIFT_UP && key != KEY_SHIFT_DOWN)
      E.goal_col = -1;

    /* ── Keyboard macros ─────────────────────────────── */
    if (key == KEY_ALT('q') || key == KEY_ALT('p')) {
      if (!replayed) {
        if (key == KEY_ALT('q')) cmd_macro_record(NULL);
        else cmd_macro_play(NULL);
      }
      continue;
    }
    if (E.macro.recording && !replayed && key != KEY_FOCUS_OUT &&
        !(key >= KEY_MOUSE_LEFT && key <= KEY_MOUSE_UP)) {
      if (!macro_record(&E.macro, key))
        render_set_status(&E.render, "Macro stopped: more than %d keys", MACRO_MAX_KEYS);
    }
    if (key == KEY_FOCUS_OUT) {
      maybe_write_swaps(true);
      continue;
    }

    /* A open prompt (quit / reload / recover / save as) owns the keyboard. */
    if (E.prompt.active) {
      handle_prompt_key(key);
      continue;
    }

    /* Dismiss hover on any key — but DON'T consume the key!
       Re-process it below instead of `continue`. */
    if (E.show_hover) {
      E.show_hover = false;
      E.render.full_redraw = true;
      /* Fall through to process the key normally */
    }

    /* A ping box takes Esc (dismiss), Alt+Enter (jump) and clicks on its
       buttons; every other key goes on to the editor. */
    if (E.ping.visible && !E.palette.visible) {
      if (ping_handle_key(key)) continue;
      if (key == KEY_MOUSE_LEFT && ping_click(g_mouse_y + 1, g_mouse_x + 1)) continue;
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

    /* [keys] leader: the leader key waits for one more key. */
    if (run_leader(key)) continue;

    /* [keys]: user bindings come before every built-in key, but not before
       a prompt or the palette, which own the keyboard while they are open. */
    if (run_user_binding(key)) continue;

    /* ── Dock panels ─────────────────────────────────── */
    if (key == KEY_F6) {
      cmd_focus_next_panel(NULL);
      continue;
    }
    if (key == KEY_ALT('e')) {
      cmd_toggle_explorer(NULL);
      continue;
    }
    if (key == KEY_ALT('u')) {
      cmd_toggle_undo_history(NULL);
      continue;
    }
    if (key == KEY_ALT('g')) {
      cmd_git_menu(NULL);
      continue;
    }
    if (key == KEY_ALT('z')) {
      cmd_toggle_wrap(NULL);
      continue;
    }
    if (focus_is("explorer")) {
      ExplorerAction a = explorer_handle_key(&E.explorer, key);
      if (a != EX_PASS) {
        explorer_action(a);
        continue;
      }
    }
    if (handle_results_key(key))
      continue;
    if (handle_problems_key(key))
      continue;
    if (handle_undo_panel_key(key)) continue;

    /* ── Find bar owns typing while it is open ────────── */
    if (E.find.open && handle_find_key(key))
      continue;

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
    if (fire_script_key(key)) continue;

    /* ── Guild panel keys (shared files) ─────────────── */
    if (E.guild_panel_visible && focus_is("guild") && guild_panel_key(key)) continue;

    /* ── References panel keys ───────────────────────── */
    if (E.refs_panel_visible && focus_is("references")) {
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
        focus_editor();
        E.render.full_redraw = true;
        continue;
      }
      if (key == '\r' || key == '\n') {
        int idx = E.refs_selected_idx;
        if (idx >= 0 && idx < E.lsp->references.count) {
          LSPReferenceLocation *loc = &E.lsp->references.locations[idx];
          char target_path[PATH_MAX];
          if (!lsp_uri_to_path(loc->uri, target_path, sizeof(target_path)))
            snprintf(target_path, sizeof(target_path), "%s", loc->uri);
          if (!E.filepath || buffer_index_for_real_path(target_path) != E.active_buf) {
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

    /* A focused panel keeps keys it did not use away from the hidden text
       cursor. Chords (Ctrl, Alt, F-keys) are editor commands: they hand
       focus back to the editor and then run. */
    if (E.focus[0]) {
      bool event = (key >= KEY_MOUSE_LEFT && key <= KEY_MOUSE_UP) ||
                   key == KEY_FOCUS_IN || key == KEY_FOCUS_OUT;
      bool chord = (key > 0 && key < 32 && key != '\t' && key != '\r' && key != '\n' &&
                    key != 8 && key != KEY_ESC) ||
                   (key >= KEY_ALT_BASE && key <= KEY_ALT_LAST) ||
                   key == KEY_ALT_UP || key == KEY_ALT_DOWN || key == KEY_ALT_ENTER ||
                   (key >= KEY_F1 && key <= KEY_F12) ||
                   key == KEY_CTRL_PAGE_UP || key == KEY_CTRL_PAGE_DOWN ||
                   key == KEY_CTRL_ALT_UP || key == KEY_CTRL_ALT_DOWN ||
                   key == KEY_WORD_LEFT || key == KEY_WORD_RIGHT;
      if (!event && !chord)
        continue;
      if (chord) focus_editor();
    }

    /* ── Ctrl+P: Command Palette ─────────────────────── */
    if (key == KEY_CTRL_P) {
      timeline_leave_view();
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
    if (key == KEY_CTRL_G) {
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
      /* Enter: view the file at the selected commit (read-only). The live
         buffer — with any unsaved edits — is kept aside, not reloaded. */
      if ((key == '\r' || key == '\n') && E.filepath && E.filepath[0]) {
        timeline_view_commit(E.git.timeline_selected);
        continue;
      }
      /* r: restore the file from the selected commit into the live buffer
         as one undoable edit (only while viewing, so typing still works). */
      if (key == 'r' && E.git.timeline_viewing) {
        timeline_restore_selected();
        continue;
      }
      /* Escape: return to present */
      if (key == KEY_ESC) {
        if (E.git.timeline_viewing) {
          timeline_leave_view();
          render_set_status(&E.render, "%s  [%s]", E.filepath, E.git.branch);
        } else {
          /* Just close timeline */
          E.git.timeline_visible = false;
          update_layout();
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
        /* Mark the lines of the version on screen that differ from your
           current buffer (kept aside while viewing history). */
        E.git.diff_overlay_active = !E.git.diff_overlay_active;
        if (E.git.diff_overlay_active && g_timeline_live) {
          GitCommit *c = &E.git.commits[E.git.timeline_selected];
          char *now = buffer_get_text(g_timeline_live);
          char *then = buffer_get_text(E.buf);
          if (now && then) {
            git_diff_texts(&E.git, now, strlen(now), then, strlen(then));
            render_set_status(&E.render, "Diff: %s vs your current version \xc2\xb7 %d line%s differ",
                              c->short_sha, E.git.diff_count, E.git.diff_count == 1 ? "" : "s");
          }
          free(now);
          free(then);
        } else {
          E.git.diff_overlay_active = false;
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
        request_quit();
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
              E.render.full_redraw = true;
        continue;
      }
      render_set_status(&E.render, E.modified
                                       ? "Ctrl+Q to quit (unsaved changes!)"
                                       : "Ctrl+Q to quit");
      continue;
    }

    /* ── Ctrl+X: cut the selection, or the whole line ── */
    if (key == KEY_CTRL_X) {
      if (!E.selection_active) {
        size_t lc = buffer_line_count(E.buf);
        E.anchor_cy = E.cy;
        E.anchor_cx = 0;
        if ((size_t)E.cy + 1 < lc) {
          E.cy++;
          E.cx = 0;
        } else {
          E.cx = line_len(E.buf, E.cy);
          if (E.cy > 0) { /* last line: take the newline before it */
            E.anchor_cy = E.cy - 1;
            E.anchor_cx = line_len(E.buf, E.cy - 1);
          }
        }
        E.selection_active = true;
      }
      cmd_copy_selection(NULL);
      cmd_delete_selection();
      E.selection_active = false;
      E.render.full_redraw = true;
      continue;
    }

    /* ── Ctrl+V: paste system clipboard ──────────────── */
    if (key == KEY_CTRL_V) {
      cmd_paste_clipboard(NULL);
      continue;
    }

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
      if (!e)
        render_set_status(&E.render, "Nothing to undo");
      else if (apply_undo_entry(e, false))
        render_set_status(&E.render, "Undo: %s", undo_label(e));
      continue;
    }

    /* ── Ctrl+Y: Redo ────────────────────────────────── */
    if (key == KEY_CTRL_Y) {
      UndoEntry *e = undo_redo(&E.undo);
      if (!e)
        render_set_status(&E.render, "Nothing to redo");
      else if (apply_undo_entry(e, true))
        render_set_status(&E.render, "Redo: %s", undo_label(e));
      continue;
    }

    /* ── Find / replace (bar closed) ─────────────────── */
    if (key == KEY_CTRL_F) {
      cmd_find(NULL);
      continue;
    }
    if (key == KEY_CTRL_H) {
      cmd_find_replace(NULL);
      continue;
    }
    if (key == KEY_CTRL_R || key == KEY_F3) {
      if (E.find.find_len == 0) {
        cmd_find(NULL);
      } else {
        find_refresh();
        find_step(key == KEY_F3 ? 1 : -1);
      }
      continue;
    }

    /* ── Dragging a pane divider ─────────────────────── */
    {
      static int drag_div = -1;                       /* index into g_pane_divs */
      if (key == KEY_MOUSE_UP) { drag_div = -1; continue; }
      if (key == KEY_MOUSE_DRAG) {
        if (drag_div >= 0 && drag_div < g_pane_div_count && E.split_view && !E.pane_zoom) {
          PaneDivider dv = g_pane_divs[drag_div];
          int mcol = g_mouse_x + 1;
          int pct = (mcol - dv.area.col) * 100 / (dv.area.w > 1 ? dv.area.w - 1 : 1);
          int old_ratio = E.panes.node[dv.node].ratio;
          if (panes_set_ratio(&E.panes, dv.node, pct)) {
            if (panes_fit(&E.panes)) { g_pane_gen++; pane_views_changed(); }
            else E.panes.node[dv.node].ratio = old_ratio;
          }
        }
        continue;
      }
      if (key == KEY_MOUSE_LEFT && E.split_view && !E.pane_zoom) {
        drag_div = -1;
        int mr = g_mouse_y + 1, mc = g_mouse_x + 1;
        for (int k = 0; k < g_pane_div_count; k++)
          if (mc == g_pane_divs[k].col && mr >= g_pane_divs[k].row &&
              mr < g_pane_divs[k].row + g_pane_divs[k].len) {
            drag_div = k;
            break;
          }
        if (drag_div >= 0) continue;                   /* a click on a divider */
      }
    }

    /* ── Mouse events ────────────────────────────────── */
    if (key == KEY_MOUSE_LEFT || key == KEY_ALT_MOUSE_LEFT ||
        key == KEY_MOUSE_SCROLL_UP || key == KEY_MOUSE_SCROLL_DOWN) {
      int mrow = g_mouse_y + 1, mcol = g_mouse_x + 1;
      if (dock_click(key, mrow, mcol))
        continue;
      Rect c = g_content_rect;
      if (!in_rect(c, mrow, mcol))
        continue;
      if (key == KEY_MOUSE_LEFT || key == KEY_ALT_MOUSE_LEFT) focus_editor();
      int line = 0, col = 0;
      bool mapped = false;
      if (E.split_view) {
        int clicked_pane = -1;
        for (int id = 0; id < PANES_MAX; id++)
          if (g_pane_rects[id].present && in_rect(g_pane_rects[id].rect, mrow, mcol))
            clicked_pane = id;
        if (clicked_pane < 0) continue;            /* on a divider */
        if (clicked_pane != E.active_pane) {
          /* Map with the view that drew that pane, then switch to it. */
          int oi = E.pane_buffer[clicked_pane];
          Buffer *ob = (oi >= 0 && oi < E.buffer_count && oi != E.active_buf)
                           ? E.buffers[oi].buf : E.buf;
          mapped = render_screen_to_pos(&E.xr[clicked_pane], ob, mrow, mcol, &line, &col);
          focus_pane(clicked_pane);
          apply_layout(false); /* the views swapped places */
          if (!mapped && key != KEY_MOUSE_SCROLL_UP && key != KEY_MOUSE_SCROLL_DOWN)
            continue;
        }
      }
      if (key == KEY_MOUSE_SCROLL_UP || key == KEY_MOUSE_SCROLL_DOWN) {
        move_vertical(key == KEY_MOUSE_SCROLL_UP ? -3 : 3);
        E.render.full_redraw = true;
        continue;
      }
      if (!mapped && !render_screen_to_pos(&E.render, E.buf, mrow, mcol, &line, &col))
        continue;
      clamp_cx(&col, line);
      if (key == KEY_MOUSE_LEFT) {
        E.cy = line;
        E.cx = col;
        E.selection_active = false;
      } else {
        int exists = (col == E.cx && line == E.cy);
        for (int i = 0; i < E.extra_cursor_count; i++)
          if (E.extra_cx[i] == col && E.extra_cy[i] == line) exists = 1;
        if (!exists && E.extra_cursor_count < 16) {
          E.extra_cx[E.extra_cursor_count] = col;
          E.extra_cy[E.extra_cursor_count] = line;
          E.extra_cursor_count++;
        }
      }
      E.render.full_redraw = true;
      continue;
    }

    if (key == KEY_ESC && E.sig_visible) {
      signature_hide();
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
      if (key == KEY_SHIFT_UP || key == KEY_SHIFT_DOWN) {
        move_vertical(key == KEY_SHIFT_UP ? -1 : 1);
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

    /* ── Line-oriented editing (works on the selection) ── */
    if (key == '\t' && E.selection_active && !E.completion.visible &&
        E.extra_cursor_count == 0) {
      cmd_indent_lines(NULL);
      continue;
    }
    if (key == KEY_SHIFT_TAB) {
      cmd_dedent_lines(NULL);
      continue;
    }
    if (key == KEY_CTRL_SLASH) {
      cmd_toggle_comment(NULL);
      continue;
    }
    if (key == KEY_ALT_UP || key == KEY_ALT_DOWN) {
      move_lines(key == KEY_ALT_UP);
      continue;
    }
    if (key == KEY_ALT('m')) {
      cmd_jump_bracket(NULL);
      continue;
    }

    /* ── Deactivate selection on non-selection keys ──── */
    if (E.selection_active) {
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
      request_quit();

      /* ── Save ─────────────────────────────────────────── */
    } else if (key == KEY_CTRL_S) {
      cmd_save(NULL);
      E.render.full_redraw = true;

    } else if (key == KEY_ALT('s')) {
      cmd_save_as(NULL);
    } else if (key == KEY_ALT('F')) {
      cmd_format(NULL);
    } else if (key == KEY_ALT('f')) {
      cmd_search_project(NULL);
    } else if (key == KEY_F2) {
      cmd_rename_symbol(NULL);
    } else if (key == KEY_ALT('.')) {
      cmd_code_actions(NULL);
    } else if (key == KEY_ALT('k')) {
      cmd_signature_help(NULL);
    } else if (key == KEY_ALT('o')) {
      cmd_goto_symbol(NULL);
    } else if (key == KEY_ALT('d')) {
      cmd_toggle_problems(NULL);
    } else if (key == KEY_F8) {
      goto_diagnostic(1);
    } else if (key == KEY_F7) {
      goto_diagnostic(-1);
    } else if (key == KEY_F1) {
      cmd_keyboard_shortcuts(NULL);
    } else if (key == KEY_CTRL_N) {
      cmd_new_file(NULL);
    } else if (key == KEY_ALT('w')) {
      request_close_buffer();

      /* ── Navigation ───────────────────────────────────── */
    } else if (key == KEY_ARROW_UP || key == KEY_ARROW_DOWN) {
      move_vertical(key == KEY_ARROW_UP ? -1 : 1);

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

    } else if (key == KEY_PAGE_UP || key == KEY_PAGE_DOWN) {
      int page = render_text_rows(&E.render) - 1;
      if (page < 1) page = 1;
      move_vertical(key == KEY_PAGE_UP ? -page : page);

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
        smart_enter();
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
          int tw = indent_width();
          bool use_spaces = indent_with_spaces();
          int spaces = tw - (cursor_display_col() % tw);
          size_t pos = buffer_get_offset(E.buf, E.cx, E.cy);
          if (use_spaces) {
            char tab_buf[32];
            for (int i = 0; i < spaces && i < 31; i++)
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
          send_collab_op((int)pos, true, use_spaces ? "                " : "\t",
                         use_spaces ? spaces : 1);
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
        if (codepoint == '}' || codepoint == ')' || codepoint == ']')
          reindent_closer_line();

        /* Auto-trigger completion on identifier chars and trigger chars */
        if (codepoint < 128) {
          maybe_request_completion(key);
          signature_after_typing(key);
        }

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
  session_save_now();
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

  input_disable_focus_events();
  input_disable_mouse();
  (void)write(STDOUT_FILENO, "\x1b[?25h", 6);     /* show cursor  */
  (void)write(STDOUT_FILENO, "\x1b[2J\x1b[H", 7); /* clear screen */
  (void)write(STDOUT_FILENO, "\x1b[0m", 4);       /* reset colors */

  render_free(&E.render);
  for (int i = 0; i < PANES_MAX; i++) render_free(&E.xr[i]);

  /* Free all open buffers and their undo stacks */
  save_active_buffer();
  emergency_write_swaps(); /* no-op unless we are exiting on a signal */
  g_buffers_released = true;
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
  if (E.config_inotify_fd != -1) {
    if (E.config_watch_fd != -1) {
#ifdef FORGE_HAVE_INOTIFY
      inotify_rm_watch(E.config_inotify_fd, E.config_watch_fd);
#endif
    }
    close(E.config_inotify_fd);
  }
  arena_free(session_arena);

  if (E.modified && E.filepath)
    fprintf(stderr, "forge: warning: unsaved changes in %s\n", E.filepath);

  return 0;
}
