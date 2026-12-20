/* Language-server features in the editor: references and hover panels,
   rename, formatting, code actions, symbols, signature help, diagnostics and
   the Problems panel. */
#include "lspui.h"
#include "editor.h"
#include "layout.h"
#include "input.h"
#include "lspedit.h"
#include <libgen.h>
#include "utf8.h"
#include <ctype.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* ── Find References panel ───────────────────────────────────── */

static char *get_file_line(const char *path, int line_idx) {
  /* 1. Check if already open in a buffer */
  for (int i = 0; i < E.buffer_count; i++) {
    if (E.buffers[i].filepath[0]) {
      char abs_existing[PATH_MAX];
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

void render_references_panel(Rect rc) {
  if (!E.refs_panel_visible || !E.lsp || E.lsp->references.count <= 0) return;

  ForgeTheme *t = E.render.theme;
  if (!t || rc.h < 2) return;

  int panel_row = rc.row;
  int width = rc.w;
  int total_refs = E.lsp->references.count;
  int visible_rows = rc.h - 1;

  // Determine git workspace root dynamically once
  char git_workspace[1024] = {0};
  bool has_git_workspace = false;
  if (E.filepath) {
    char abs_path[PATH_MAX];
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
  snprintf(header_buf, sizeof(header_buf), "── References (%d of %d)%s ──", E.refs_selected_idx + 1,
           total_refs, focus_is("references") ? "  ↑↓ Enter · Esc" : "  F6 to focus");
  int header_len = (int)strlen(header_buf);

  // Buffer writing for fast UI update
  char buf[8192];
  int blen = 0;
#define RPRINTF(...) blen += snprintf(buf + blen, sizeof(buf) - blen, __VA_ARGS__)

  RPRINTF("\x1b[s"); // Save cursor position
  RPRINTF("\x1b[%d;%dH", panel_row, rc.col);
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
    RPRINTF("\x1b[%d;%dH", screen_row, rc.col);

    if (ref_idx < total_refs) {
      LSPReferenceLocation *loc = &E.lsp->references.locations[ref_idx];
      bool is_selected = (ref_idx == E.refs_selected_idx);

      const char *path = loc->uri;
      if (strncmp(path, "file://", 7) == 0) {
        path += 7;
#ifdef _WIN32
        if (path[0] == '/' && path[1] && path[2] == ':') path++;   /* /C:/x */
#endif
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

void render_hover(void) {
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
  int screen_row = 0, screen_col = 0;
  if (!render_pos_to_screen(&E.render, E.buf, E.cy, E.cx, &screen_row, &screen_col))
    return;
  int top = E.render.viewport_row + 1;
  int bottom = E.render.viewport_row + E.render.height;
  int popup_row = screen_row - popup_height;
  if (popup_row < top)
    popup_row = screen_row + 1;
  if (popup_row + popup_height > bottom)
    popup_row = top;
  int right = E.render.viewport_col + E.render.width;
  if (screen_col + popup_width > right)
    screen_col = right - popup_width - 1;
  if (screen_col < E.render.viewport_col + 1)
    screen_col = E.render.viewport_col + 1;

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

/* ══════════════════════════════════════════════════════════════
   LSP features: rename, formatting, code actions, signature help,
   document symbols, diagnostics navigation and the Problems panel
   ══════════════════════════════════════════════════════════════ */

bool lsp_usable(const char *feature, bool supported) {
  if (!E.lsp || !E.lsp->running) {
    render_set_status(&E.render, "%s needs a language server for this file", feature);
    return false;
  }
  if (!E.lsp->initialized) {
    render_set_status(&E.render, "%s: %s is still starting", feature, E.lsp->server_name);
    return false;
  }
  if (!supported) {
    render_set_status(&E.render, "%s does not support %s", E.lsp->server_name, feature);
    return false;
  }
  return true;
}

int buffer_index_of(const Buffer *b) {
  for (int i = 0; i < E.buffer_count; i++)
    if ((i == E.active_buf ? E.buf : E.buffers[i].buf) == b) return i;
  return -1;
}

int buffer_index_for_real_path(const char *path) {
  char want[PATH_MAX], have[PATH_MAX];
  if (!realpath(path, want)) snprintf(want, sizeof(want), "%s", path);
  for (int i = 0; i < E.buffer_count; i++) {
    const char *fp = i == E.active_buf && E.filepath ? E.filepath : E.buffers[i].filepath;
    if (!fp || !fp[0]) continue;
    if (!realpath(fp, have)) snprintf(have, sizeof(have), "%s", fp);
    if (strcmp(want, have) == 0) return i;
  }
  return -1;
}

/* Current text of a document: the open buffer, else the file on disk. */
static char *document_text(const char *path, size_t *len) {
  int bi = buffer_index_for_real_path(path);
  if (bi >= 0) {
    char *t = buffer_get_text(bi == E.active_buf ? E.buf : E.buffers[bi].buf);
    *len = t ? strlen(t) : 0;
    return t;
  }
  bool crlf = false;
  return read_text_normalized(path, len, &crlf);
}

#define WE_MAX_FILES 32

/* Apply a workspace edit as one undo step per file. All edits are computed
   first; if any file cannot be edited, nothing changes. Files that are not
   open are opened in tabs and left modified for review. */
bool apply_workspace_edit(const LSPWorkspaceEdit *we, char *msg, size_t msg_cap) {
  const char *uris[WE_MAX_FILES];
  int nf = lsp_workspace_edit_files(we, uris, WE_MAX_FILES);
  if (nf == 0) {
    snprintf(msg, msg_cap, "nothing to change");
    return false;
  }
  for (int i = 0; i < we->count; i++) {
    bool listed = false;
    for (int k = 0; k < nf; k++) if (strcmp(uris[k], we->edits[i].uri) == 0) listed = true;
    if (!listed) {
      snprintf(msg, msg_cap, "edit touches more than %d files", WE_MAX_FILES);
      return false;
    }
  }
  char paths[WE_MAX_FILES][PATH_MAX];
  char *results[WE_MAX_FILES] = {0};
  size_t result_len[WE_MAX_FILES] = {0};
  int need_tabs = 0;
  bool ok = true;
  for (int f = 0; f < nf && ok; f++) {
    if (!lsp_uri_to_path(uris[f], paths[f], sizeof(paths[f]))) {
      snprintf(msg, msg_cap, "cannot edit %s", uris[f]);
      ok = false;
      break;
    }
    if (buffer_index_for_real_path(paths[f]) < 0) need_tabs++;
    size_t len = 0;
    char *text = document_text(paths[f], &len);
    if (!text) {
      snprintf(msg, msg_cap, "cannot read %s", path_basename(paths[f]));
      ok = false;
      break;
    }
    char err[160];
    results[f] = lspedit_apply(text, len, we, uris[f], &result_len[f], err, sizeof(err));
    free(text);
    if (!results[f]) {
      snprintf(msg, msg_cap, "%s: %s", path_basename(paths[f]), err);
      ok = false;
    }
  }
  if (ok && E.buffer_count + need_tabs > MAX_BUFFERS) {
    snprintf(msg, msg_cap, "needs %d more tabs; close some first", need_tabs);
    ok = false;
  }
  int changed_files = 0;
  if (ok) {
    Buffer *home = E.buf;
    int home_cx = E.cx, home_cy = E.cy;
    for (int f = 0; f < nf; f++) {
      int bi = buffer_index_for_real_path(paths[f]);
      if (bi < 0) {
        open_file_at_path(paths[f]);
        bi = buffer_index_for_real_path(paths[f]);
      }
      if (bi < 0) {
        snprintf(msg, msg_cap, "could not open %s", path_basename(paths[f]));
        ok = false;
        break;
      }
      if (bi != E.active_buf) switch_buffer(bi);
      int cx = E.cx, cy = E.cy;
      if (!replace_active_text(results[f], result_len[f])) {
        snprintf(msg, msg_cap, "%s could not be changed", path_basename(paths[f]));
        ok = false;
        break;
      }
      E.cx = cx;
      E.cy = cy;
      size_t lc = buffer_line_count(E.buf);
      if (lc && (size_t)E.cy >= lc) E.cy = (int)lc - 1;
      clamp_cx(&E.cx, E.cy);
      changed_files++;
    }
    int hi = buffer_index_of(home);
    if (hi >= 0 && hi != E.active_buf) switch_buffer(hi);
    if (E.buf == home) {
      E.cx = home_cx;
      E.cy = home_cy;
      size_t lc = buffer_line_count(E.buf);
      if (lc && (size_t)E.cy >= lc) E.cy = (int)lc - 1;
      clamp_cx(&E.cx, E.cy);
    }
    if (g_plugin_ctx) g_plugin_ctx->buf = E.buf;
    if (ok)
      snprintf(msg, msg_cap, "%d change%s in %d file%s%s", we->count, we->count == 1 ? "" : "s",
               changed_files, changed_files == 1 ? "" : "s",
               we->unsupported ? " (file create/rename/delete steps skipped)" : "");
  }
  for (int f = 0; f < nf; f++) free(results[f]);
  E.render.full_redraw = true;
  return ok;
}

/* ── Rename ──────────────────────────────────────────────── */

static struct {
  bool pending;              /* waiting for the server */
  bool previewing;           /* confirm prompt is open */
  LSPClient *client;
  uint64_t revision, identity;
  char old_name[128], new_name[128];
  LSPWorkspaceEdit edit;
} g_rename;

void rename_finish(void) {
  lsp_workspace_edit_free(&g_rename.edit);
  g_rename.pending = g_rename.previewing = false;
  if (E.results.visible && strncmp(E.results.title, "Rename", 6) == 0) results_close();
}

void cmd_rename_symbol(void *ctx) {
  (void)ctx;
  if (!lsp_usable("Rename", E.lsp && E.lsp->caps.rename)) return;
  char word[128];
  get_word_at_cursor(word, sizeof(word));
  if (!word[0]) {
    render_set_status(&E.render, "Put the cursor on a symbol to rename it");
    return;
  }
  snprintf(g_rename.old_name, sizeof(g_rename.old_name), "%s", word);
  char label[200];
  snprintf(label, sizeof(label), "Rename %s to:", word);
  prompt_open_text(&E.prompt, PK_RENAME, E.active_buf, label, word);
}

void rename_submit(const char *name) {
  if (!name[0] || strcmp(name, g_rename.old_name) == 0) return;
  if (!lsp_usable("Rename", E.lsp && E.lsp->caps.rename)) return;
  lsp_flush_active_buffer();
  snprintf(g_rename.new_name, sizeof(g_rename.new_name), "%s", name);
  g_rename.pending = true;
  g_rename.client = E.lsp;
  g_rename.revision = E.buf->revision;
  g_rename.identity = E.buf->identity;
  E.lsp->error_ready = false;
  lsp_request_rename(E.lsp, E.file_uri, E.cy, cursor_lsp_utf16_col(), name);
  render_set_status(&E.render, "Renaming %s \xe2\x86\x92 %s\xe2\x80\xa6", g_rename.old_name, name);
}

/* Show every change in the results panel and ask before applying. */
void rename_preview(void) {
  LocList *ll = &E.results;
  loclist_clear(ll);
  project_root(ll->root, sizeof(ll->root));
  size_t root_len = strlen(ll->root);
  const char *uris[WE_MAX_FILES];
  int nf = lsp_workspace_edit_files(&g_rename.edit, uris, WE_MAX_FILES);
  for (int f = 0; f < nf; f++) {
    char path[PATH_MAX];
    if (!lsp_uri_to_path(uris[f], path, sizeof(path))) continue;
    size_t len = 0;
    char *text = document_text(path, &len);
    for (int i = 0; i < g_rename.edit.count; i++) {
      const LSPTextEdit *e = &g_rename.edit.edits[i];
      if (strcmp(e->uri, uris[f]) != 0) continue;
      char line_text[256] = "";
      int col = 1;
      if (text) {
        size_t at = lspedit_offset(text, len, e->start_line, 0);
        size_t pos = lspedit_offset(text, len, e->start_line, e->start_col);
        const char *nl = memchr(text + at, '\n', len - at);
        size_t ll_len = nl ? (size_t)(nl - (text + at)) : len - at;
        if (ll_len >= sizeof(line_text)) ll_len = sizeof(line_text) - 1;
        memcpy(line_text, text + at, ll_len);
        line_text[ll_len] = '\0';
        col = (int)(pos - at) + 1;
      }
      const char *trimmed = line_text;
      while (*trimmed == ' ' || *trimmed == '\t') trimmed++;
      const char *shown = path;
      if (root_len > 1 && strncmp(path, ll->root, root_len) == 0 && path[root_len] == '/')
        shown = path + root_len + 1;
      loclist_add(ll, shown, e->start_line + 1, col, trimmed);
    }
    free(text);
  }
  snprintf(ll->title, sizeof(ll->title), "Rename %s \xe2\x86\x92 %s \xc2\xb7 %d change%s in %d file%s",
           g_rename.old_name, g_rename.new_name, g_rename.edit.count,
           g_rename.edit.count == 1 ? "" : "s", nf, nf == 1 ? "" : "s");
  ll->selected = ll->scroll = 0;
  ll->visible = true;
  g_rename.previewing = true;
  char msg[300];
  snprintf(msg, sizeof(msg), "Rename %s \xe2\x86\x92 %s: %d change%s in %d file%s%s",
           g_rename.old_name, g_rename.new_name, g_rename.edit.count,
           g_rename.edit.count == 1 ? "" : "s", nf, nf == 1 ? "" : "s",
           g_rename.edit.unsupported ? " (some file operations will be skipped)" : "");
  prompt_open_choice(&E.prompt, PK_RENAME_CONFIRM, E.active_buf, msg, "a:Apply|c:Cancel");
}

void rename_confirm(PromptResult res) {
  if (res == PROMPT_RESULT_CHOICE && E.prompt.choice == 'a') {
    char msg[200];
    bool ok = apply_workspace_edit(&g_rename.edit, msg, sizeof(msg));
    render_set_status(&E.render, ok ? "Renamed: %s" : "Rename not applied: %s", msg);
  } else {
    render_set_status(&E.render, "Rename cancelled");
  }
  rename_finish();
}

/* ── Formatting through the language server ─────────────── */

static struct {
  bool pending;
  LSPClient *client;
  uint64_t revision, identity;
} g_format;

bool lsp_try_format(void) {
  if (!E.lsp || !E.lsp->running || !E.lsp->initialized || !E.lsp->caps.formatting)
    return false;
  lsp_flush_active_buffer();
  g_format.pending = true;
  g_format.client = E.lsp;
  g_format.revision = E.buf->revision;
  g_format.identity = E.buf->identity;
  E.lsp->error_ready = false;
  lsp_request_formatting(E.lsp, E.file_uri, indent_width(), indent_with_spaces());
  render_set_status(&E.render, "Formatting with %s\xe2\x80\xa6", E.lsp->server_name);
  return true;
}

/* ── Code actions ────────────────────────────────────────── */

static struct {
  bool pending;
  LSPClient *client;
} g_actions;

void code_action_chosen(int index, void *ctx) {
  (void)ctx;
  LSPClient *c = g_actions.client;
  if (!c || c != E.lsp || index < 0 || index >= c->action_count) return;
  LSPCodeAction *a = &c->actions[index];
  bool did = false;
  if (a->edit.count > 0) {
    char msg[200];
    if (!apply_workspace_edit(&a->edit, msg, sizeof(msg))) {
      render_set_status(&E.render, "%s: %s", a->title, msg);
      return;
    }
    did = true;
  }
  if (a->command_json) {
    lsp_flush_active_buffer();
    lsp_execute_command(c, a->command_json);
    did = true;
  }
  render_set_status(&E.render, did ? "%s" : "%s (nothing to do)", a->title);
}

void cmd_code_actions(void *ctx) {
  (void)ctx;
  if (!lsp_usable("Code actions", E.lsp && E.lsp->caps.code_actions)) return;
  lsp_flush_active_buffer();
  int sl = E.cy, sc = 0, el = E.cy, ec = 0;
  if (E.selection_active) {
    sl = E.anchor_cy < E.cy ? E.anchor_cy : E.cy;
    el = E.anchor_cy < E.cy ? E.cy : E.anchor_cy;
  }
  char *line = buffer_get_line(E.buf, el);
  if (line) {
    ec = (int)utf8_utf16_col(line, strlen(line), strlen(line));
    free(line);
  }
  (void)sc;
  g_actions.pending = true;
  g_actions.client = E.lsp;
  lsp_request_code_actions(E.lsp, E.file_uri, sl, 0, el, ec);
  palette_open_pick(&E.palette, "Code Actions", "Asking the language server\xe2\x80\xa6",
                    code_action_chosen, NULL);
}

/* ── Document symbols (palette '@') ──────────────────────── */

static struct {
  bool pending;
  LSPClient *client;
  Buffer *buf;
} g_symbols;

const char *symbol_kind_name(int kind) {
  static const char *names[] = {
    "", "file", "module", "namespace", "package", "class", "method", "property",
    "field", "constructor", "enum", "interface", "function", "variable", "constant",
    "string", "number", "boolean", "array", "object", "key", "null", "enum member",
    "struct", "event", "operator", "type parameter"
  };
  return kind > 0 && kind < (int)(sizeof(names) / sizeof(names[0])) ? names[kind] : "symbol";
}

void symbol_chosen(int index, void *ctx) {
  (void)ctx;
  LSPClient *c = g_symbols.client;
  if (!c || c != E.lsp || E.buf != g_symbols.buf || index < 0 || index >= c->symbol_count)
    return;
  const LSPSymbol *sym = &c->symbols[index];
  size_t lc = buffer_line_count(E.buf);
  int y = sym->line;
  if (lc && (size_t)y >= lc) y = (int)lc - 1;
  E.cy = y < 0 ? 0 : y;
  E.cx = line_byte_col_from_lsp_utf16(E.buf, E.cy, sym->col);
  clamp_cx(&E.cx, E.cy);
  E.selection_active = false;
  E.render.full_redraw = true;
}

void palette_symbols_requested(void) {
  E.palette.wants_symbols = false;
  E.palette.pick_fn = symbol_chosen;
  if (!E.lsp || !E.lsp->running || !E.lsp->initialized || !E.lsp->caps.document_symbols) {
    snprintf(E.palette.pick_empty, sizeof(E.palette.pick_empty), "%s",
             !E.lsp ? "No language server for this file"
                    : !E.lsp->initialized ? "The language server is still starting"
                                          : "The language server has no outline");
    palette_pick_done(&E.palette);
    return;
  }
  lsp_flush_active_buffer();
  g_symbols.pending = true;
  g_symbols.client = E.lsp;
  g_symbols.buf = E.buf;
  lsp_request_document_symbols(E.lsp, E.file_uri);
}

void cmd_goto_symbol(void *ctx) {
  (void)ctx;
  palette_open_pick(&E.palette, "Symbols", "Waiting for the language server\xe2\x80\xa6", NULL, NULL);
  E.palette.wants_symbols = true;
}

/* ── Workspace symbols (palette '#') ─────────────────────── */

/* The list on screen is a copy, so a later reply cannot change what an
   index means between showing it and choosing it. */
static struct {
  bool active;                 /* the '#' list is open */
  bool dirty;                  /* the query changed since the last request */
  bool waiting;                /* a request is out */
  LSPClient *client;
  char query[PALETTE_MAX_INPUT];
  struct timespec changed;
  LSPWorkspaceSymbol *shown;
  int shown_count;
} g_wsym;

#define WSYM_DEBOUNCE_MS 150

static void wsymbol_chosen(int index, void *ctx) {
  (void)ctx;
  if (index < 0 || index >= g_wsym.shown_count || !g_wsym.shown) return;
  const LSPWorkspaceSymbol *ws = &g_wsym.shown[index];
  char path[PATH_MAX];
  if (!lsp_uri_to_path(ws->uri, path, sizeof(path))) {
    render_set_status(&E.render, "Cannot open %s", ws->uri);
    return;
  }
  if (!goto_location("", path, ws->line + 1, 1)) return;
  E.cx = line_byte_col_from_lsp_utf16(E.buf, E.cy, ws->col);
  clamp_cx(&E.cx, E.cy);
  render_set_status(&E.render, "%s (%s)", ws->name, symbol_kind_name(ws->kind));
}

void cmd_goto_workspace_symbol(void *ctx) {
  (void)ctx;
  palette_show(&E.palette);
  palette_handle_key(&E.palette, '#');
}

/* The path shown beside a symbol: relative to the project when inside it. */
static void wsym_where(const LSPWorkspaceSymbol *ws, const char *root, char *out, size_t cap) {
  char path[PATH_MAX];
  if (!lsp_uri_to_path(ws->uri, path, sizeof(path))) snprintf(path, sizeof(path), "%s", ws->uri);
  size_t rl = strlen(root);
  const char *shown = path;
  if (rl && strncmp(path, root, rl) == 0 && path[rl] == '/') shown = path + rl + 1;
  snprintf(out, cap, "%s:%d", shown, ws->line + 1);
}

void workspace_symbols_tick(void) {
  PaletteState *ps = &E.palette;
  if (ps->visible && ps->wants_workspace_symbols) {
    ps->wants_workspace_symbols = false;
    ps->pick_fn = wsymbol_chosen;
    memset(g_wsym.query, 0, sizeof(g_wsym.query));
    g_wsym.active = true;
    g_wsym.dirty = false;
    g_wsym.waiting = false;
    g_wsym.client = E.lsp;
    if (!E.lsp || !E.lsp->running || !E.lsp->initialized || !E.lsp->caps.workspace_symbols) {
      g_wsym.active = false;
      palette_pick_reset(ps, !E.lsp ? "No language server for this file"
                             : !E.lsp->initialized ? "The language server is still starting"
                                                   : "The language server cannot search the project");
      palette_pick_done(ps);
    }
    E.render.full_redraw = true;
    return;
  }
  if (!g_wsym.active) return;
  if (!ps->visible || ps->mode != PALETTE_PICK || ps->pick_fn != wsymbol_chosen ||
      g_wsym.client != E.lsp) {
    g_wsym.active = false;
    return;
  }
  LSPClient *c = g_wsym.client;

  if (strcmp(ps->input, g_wsym.query) != 0) {
    snprintf(g_wsym.query, sizeof(g_wsym.query), "%s", ps->input);
    get_time(&g_wsym.changed);
    g_wsym.dirty = true;
    if (!g_wsym.query[0]) {               /* nothing typed: nothing to search */
      g_wsym.dirty = false;
      g_wsym.shown_count = 0;
      palette_pick_reset(ps, "Type a name to search the whole project");
      palette_pick_done(ps);
      E.render.full_redraw = true;
      return;
    }
  }
  if (g_wsym.dirty && ms_since(&g_wsym.changed) >= WSYM_DEBOUNCE_MS) {
    g_wsym.dirty = false;
    g_wsym.waiting = true;
    lsp_flush_active_buffer();
    lsp_request_workspace_symbols(c, g_wsym.query);
    ps->pick_loading = true;
    snprintf(ps->pick_empty, sizeof(ps->pick_empty), "Searching\xe2\x80\xa6");
    E.render.full_redraw = true;
  }
  if (g_wsym.waiting && c->wsymbols_ready) {
    c->wsymbols_ready = false;
    g_wsym.waiting = false;
    if (!g_wsym.shown) g_wsym.shown = calloc(LSP_MAX_WSYMBOLS, sizeof(*g_wsym.shown));
    int n = g_wsym.shown ? c->wsymbol_count : 0;
    if (n > PALETTE_MAX_PICK) n = PALETTE_MAX_PICK;
    if (n > 0) memcpy(g_wsym.shown, c->wsymbols, (size_t)n * sizeof(*g_wsym.shown));
    g_wsym.shown_count = n;
    char root[PATH_MAX], rroot[PATH_MAX];
    project_root(root, sizeof(root));
    if (!realpath(root, rroot)) snprintf(rroot, sizeof(rroot), "%s", root);
    palette_pick_reset(ps, "No symbols match");
    for (int i = 0; i < n; i++) {
      const LSPWorkspaceSymbol *ws = &g_wsym.shown[i];
      char where[300], detail[400], label[160];
      wsym_where(ws, rroot, where, sizeof(where));
      snprintf(detail, sizeof(detail), "%s%s%s \xc2\xb7 %s", symbol_kind_name(ws->kind),
               ws->container[0] ? " in " : "", ws->container, where);
      snprintf(label, sizeof(label), "%s", ws->name);
      render_sanitize_text(label);
      render_sanitize_text(detail);
      palette_pick_add(ps, label, detail);
    }
    palette_pick_done(ps);
    E.render.full_redraw = true;
  }
}

/* ── Signature help ──────────────────────────────────────── */

void signature_hide(void) {
  if (E.sig_visible) E.render.full_redraw = true;
  E.sig_visible = false;
}

static void signature_request(void) {
  if (!E.lsp || !E.lsp->running || !E.lsp->initialized || !E.lsp->caps.signature_help) return;
  lsp_flush_active_buffer();
  E.sig_line = E.cy;
  lsp_request_signature_help(E.lsp, E.file_uri, E.cy, cursor_lsp_utf16_col());
}

void cmd_signature_help(void *ctx) {
  (void)ctx;
  if (!lsp_usable("Signature help", E.lsp && E.lsp->caps.signature_help)) return;
  signature_request();
}

/* After a key was typed into the buffer: ask on trigger characters, close
   when the call is closed. */
void signature_after_typing(int key) {
  if (key == ')' || key == KEY_ESC) {
    signature_hide();
    return;
  }
  if (!E.lsp || !E.lsp->caps.signature_help || key <= 0 || key > 126) return;
  if (strchr(E.lsp->caps.signature_triggers, key) || (E.sig_visible && key == ' '))
    signature_request();
}

void render_signature_popup(void) {
  if (!E.sig_visible || !E.sig.valid) return;
  if (E.cy != E.sig_line) { E.sig_visible = false; return; }
  int crow = 0, ccol = 0;
  if (!render_pos_to_screen(&E.render, E.buf, E.cy, E.cx, &crow, &ccol)) return;
  ForgeTheme *t = &E.theme;
  int left = E.render.viewport_col + 1;
  int right = E.render.viewport_col + E.render.width;
  int width = (int)utf8_display_width(E.sig.label, strlen(E.sig.label)) + 2;
  char count[24] = "";
  if (E.sig.signature_count > 1)
    snprintf(count, sizeof(count), " %d/%d", E.sig.active_signature + 1, E.sig.signature_count);
  width += (int)strlen(count);
  if (width > right - left + 1) width = right - left + 1;
  if (width < 8) return;
  int col = ccol - 2;
  if (col + width - 1 > right) col = right - width + 1;
  if (col < left) col = left;
  bool has_doc = E.sig.doc[0] != '\0';
  int rows = has_doc ? 2 : 1;
  int row = crow - rows;
  if (row < E.render.viewport_row + 1) row = crow + 1;
  char buf[4096];
  int bl = 0;
#define SP(...) do { int _n = snprintf(buf + bl, sizeof(buf) - (size_t)bl, __VA_ARGS__); \
                     if (_n > 0 && bl + _n < (int)sizeof(buf)) bl += _n; } while (0)
  SP("\x1b[%d;%dH\x1b[0m\x1b[48;2;%u;%u;%um\x1b[38;2;%u;%u;%um ", row, col, t->gutter_bg.r,
     t->gutter_bg.g, t->gutter_bg.b, t->fg.r, t->fg.g, t->fg.b);
  const char *lab = E.sig.label;
  size_t llen = strlen(lab);
  int room = width - 2 - (int)strlen(count);
  size_t cut = utf8_byte_col(lab, llen, (size_t)(room > 0 ? room : 0));
  for (size_t i = 0; i < cut;) {
    bool in_param = E.sig.param_start >= 0 && (int)i >= E.sig.param_start &&
                    (int)i < E.sig.param_end;
    size_t next = i + 1;
    while (next < cut && ((lab[next] & 0xC0) == 0x80)) next++;
    if (in_param && (int)i == E.sig.param_start)
      SP("\x1b[1;4m\x1b[38;2;%u;%u;%um", t->accent.r, t->accent.g, t->accent.b);
    SP("%.*s", (int)(next - i), lab + i);
    if (in_param && (int)next >= E.sig.param_end)
      SP("\x1b[22;24m\x1b[38;2;%u;%u;%um", t->fg.r, t->fg.g, t->fg.b);
    i = next;
  }
  SP("\x1b[22;24m\x1b[38;2;%u;%u;%um", t->comment.r, t->comment.g, t->comment.b);
  int used = (int)utf8_display_width(lab, cut) + 1;
  SP("%s", count);
  used += (int)strlen(count);
  for (; used < width; used++) SP(" ");
  if (has_doc) {
    SP("\x1b[%d;%dH\x1b[48;2;%u;%u;%um\x1b[38;2;%u;%u;%um ", row + 1, col, t->gutter_bg.r,
       t->gutter_bg.g, t->gutter_bg.b, t->comment.r, t->comment.g, t->comment.b);
    char doc[512];
    snprintf(doc, sizeof(doc), "%s", E.sig.doc);
    char *nl = strchr(doc, '\n');
    if (nl) *nl = '\0';
    size_t dcut = utf8_byte_col(doc, strlen(doc), (size_t)(width - 2));
    SP("%.*s", (int)dcut, doc);
    int dused = (int)utf8_display_width(doc, dcut) + 1;
    for (; dused < width; dused++) SP(" ");
  }
  SP("\x1b[0m");
#undef SP
  (void)write(STDOUT_FILENO, buf, (size_t)bl);
}

/* ── Diagnostics: gutter, F8/F7, Problems panel ─────────── */

void lsp_update_diagnostics(void) {
  /* Show the active document's diagnostics; recompute only when the
     server published something or the document changed. */
  static unsigned last_gen;
  static LSPClient *last_client;
  static Buffer *last_buf;
  if (E.lsp == last_client && E.buf == last_buf &&
      (!E.lsp || E.lsp->diag_generation == last_gen))
    return;
  last_client = E.lsp;
  last_buf = E.buf;
  last_gen = E.lsp ? E.lsp->diag_generation : 0;
  if (E.lsp) E.lsp->diagnostics_ready = false;
  render_clear_diagnostics(&E.render);
  int n = 0;
  const LSPDiagnostic *d = lsp_diagnostics_for(E.lsp, E.file_uri, &n);
  for (int i = 0; i < n; i++) {
    int severity = d[i].severity == LSP_DIAG_ERROR     ? DIAG_ERROR
                   : d[i].severity == LSP_DIAG_WARNING ? DIAG_WARNING
                   : d[i].severity == LSP_DIAG_INFO    ? DIAG_INFO
                                                       : DIAG_HINT;
    render_add_diagnostic(&E.render, d[i].start_line, severity, d[i].message);
  }
  E.render.full_redraw = true;
}

static const char *severity_word(int s) {
  return s == LSP_DIAG_ERROR ? "error" : s == LSP_DIAG_WARNING ? "warning"
       : s == LSP_DIAG_INFO ? "info" : "hint";
}

void goto_diagnostic(int dir) {
  int n = 0;
  const LSPDiagnostic *d = lsp_diagnostics_for(E.lsp, E.file_uri, &n);
  if (n == 0) {
    render_set_status(&E.render, E.lsp ? "No problems in this file" : "No language server for this file");
    return;
  }
  int cur_u16 = cursor_lsp_utf16_col();
  int best = -1;
  for (int i = 0; i < n; i++) {
    int l = d[i].start_line, c = d[i].start_col;
    bool after = l > E.cy || (l == E.cy && c > cur_u16);
    bool before = l < E.cy || (l == E.cy && c < cur_u16);
    if (dir > 0 ? !after : !before) continue;
    if (best < 0) { best = i; continue; }
    int bl = d[best].start_line, bc = d[best].start_col;
    bool closer = dir > 0 ? (l < bl || (l == bl && c < bc)) : (l > bl || (l == bl && c > bc));
    if (closer) best = i;
  }
  if (best < 0) { /* wrap around */
    best = 0;
    for (int i = 1; i < n; i++) {
      int l = d[i].start_line, c = d[i].start_col, bl = d[best].start_line, bc = d[best].start_col;
      bool pick = dir > 0 ? (l < bl || (l == bl && c < bc)) : (l > bl || (l == bl && c > bc));
      if (pick) best = i;
    }
  }
  size_t lc = buffer_line_count(E.buf);
  int y = d[best].start_line;
  if (lc && (size_t)y >= lc) y = (int)lc - 1;
  E.cy = y;
  E.cx = line_byte_col_from_lsp_utf16(E.buf, E.cy, d[best].start_col);
  clamp_cx(&E.cx, E.cy);
  E.selection_active = false;
  int pos = 1;
  for (int i = 0; i < n; i++)
    if (d[i].start_line < d[best].start_line ||
        (d[i].start_line == d[best].start_line && d[i].start_col < d[best].start_col))
      pos++;
  render_set_status(&E.render, "%d/%d %s: %s", pos, n, severity_word(d[best].severity),
                    d[best].message);
  E.render.full_redraw = true;
}

void cmd_next_problem(void *ctx) { (void)ctx; goto_diagnostic(1); }
void cmd_prev_problem(void *ctx) { (void)ctx; goto_diagnostic(-1); }

/* Rebuild the Problems list from every document the server reported on. */
void problems_refresh(bool force) {
  static unsigned last_gen;
  static LSPClient *last_client;
  if (!E.problems.visible) return;
  if (!force && E.lsp == last_client && (!E.lsp || E.lsp->diag_generation == last_gen)) return;
  last_client = E.lsp;
  last_gen = E.lsp ? E.lsp->diag_generation : 0;
  LocList *ll = &E.problems;
  int keep = ll->selected;
  loclist_clear(ll);
  project_root(ll->root, sizeof(ll->root));
  size_t root_len = strlen(ll->root);
  int errors = 0, warnings = 0, other = 0;
  for (int pass = 1; E.lsp && pass <= 4; pass++) { /* errors first */
    for (int f = 0; f < E.lsp->diag_set_count; f++) {
      const LSPDiagSet *ds = &E.lsp->diag_sets[f];
      char path[PATH_MAX];
      if (!lsp_uri_to_path(ds->uri, path, sizeof(path))) continue;
      for (int i = 0; i < ds->count; i++) {
        const LSPDiagnostic *d = &ds->items[i];
        int sev = d->severity >= 1 && d->severity <= 4 ? d->severity : 1;
        if (sev != pass) continue;
        if (sev == LSP_DIAG_ERROR) errors++;
        else if (sev == LSP_DIAG_WARNING) warnings++;
        else other++;
        char text[LSP_MAX_DETAIL + 16];
        snprintf(text, sizeof(text), "%s %s", sev == LSP_DIAG_ERROR ? "\xe2\x9c\x96"
                                              : sev == LSP_DIAG_WARNING ? "\xe2\x96\xb2" : "\xe2\x80\xa2",
                 d->message);
        /* col holds the UTF-16 column + 1; converted when opened */
        const char *shown = path;
        if (root_len > 1 && strncmp(path, ll->root, root_len) == 0 && path[root_len] == '/')
          shown = path + root_len + 1;
        loclist_add(ll, shown, d->start_line + 1, d->start_col + 1, text);
      }
    }
  }
  if (!E.lsp)
    snprintf(ll->title, sizeof(ll->title), "Problems \xc2\xb7 no language server for this file");
  else
    snprintf(ll->title, sizeof(ll->title), "Problems \xc2\xb7 %d error%s, %d warning%s%s", errors,
             errors == 1 ? "" : "s", warnings, warnings == 1 ? "" : "s",
             other ? ", and notes" : "");
  ll->selected = keep < ll->count ? keep : 0;
}

void problems_open_selected(void) {
  LocList *ll = &E.problems;
  if (ll->selected < 0 || ll->selected >= ll->count) return;
  LocItem *it = &ll->items[ll->selected];
  if (!goto_location(ll->root[0] ? ll->root : "/", it->path, it->line, 1)) return;
  E.cx = line_byte_col_from_lsp_utf16(E.buf, E.cy, it->col - 1);
  clamp_cx(&E.cx, E.cy);
  render_set_status(&E.render, "%s", it->text);
}

void cmd_toggle_problems(void *ctx) {
  (void)ctx;
  if (E.problems.visible && focus_is("diagnostics")) {
    E.problems.visible = false;
    focus_editor();
  } else {
    E.problems.visible = true;
    problems_refresh(true);
    focus_panel("diagnostics");
  }
  E.render.full_redraw = true;
}

bool handle_problems_key(int key) {
  if (!focus_is("diagnostics")) return false;
  switch (loclist_handle_key(&E.problems, key)) {
  case LL_OPEN:
    problems_open_selected();
    focus_editor();
    break;
  case LL_CLOSE:
    E.problems.visible = false;
    focus_editor();
    break;
  case LL_UNFOCUS:
    focus_editor();
    break;
  case LL_PASS:
    return false;
  case LL_NONE:
    break;
  }
  E.render.full_redraw = true;
  return true;
}

/* ── Results from the server, checked every loop ─────────── */

void lsp_process_feature_results(void) {
  LSPClient *c = E.lsp;
  /* Server-initiated edits can come from any running server. */
  for (int si = 0; si < E.lsp_session_count; si++) {
    LSPClient *sc = E.lsp_sessions[si].client;
    if (!sc || !sc->apply_edit_ready) continue;
    char msg[200];
    bool ok = apply_workspace_edit(&sc->apply_edit, msg, sizeof(msg));
    render_set_status(&E.render, "%s%s%s", sc->apply_edit_label[0] ? sc->apply_edit_label : "Edit",
                      ok ? ": " : " failed: ", msg);
    lsp_reply_apply_edit(sc, ok, ok ? NULL : msg);
  }
  if (g_rename.pending && g_rename.client && g_rename.client->error_ready) {
    g_rename.client->error_ready = false;
    render_set_status(&E.render, "Rename failed: %s", g_rename.client->last_error);
    rename_finish();
  }
  if (g_rename.pending && g_rename.client && g_rename.client->rename_ready) {
    LSPClient *rc = g_rename.client;
    rc->rename_ready = false;
    g_rename.pending = false;
    g_rename.edit = rc->rename_edit;              /* take ownership */
    memset(&rc->rename_edit, 0, sizeof(rc->rename_edit));
    int bi = buffer_index_of(E.buf);
    if (E.buf->identity != g_rename.identity || E.buf->revision != g_rename.revision || bi < 0) {
      render_set_status(&E.render, "The file changed while renaming; run Rename again");
      rename_finish();
    } else if (g_rename.edit.count == 0) {
      render_set_status(&E.render, "Nothing to rename here");
      rename_finish();
    } else if (E.prompt.active) {
      render_set_status(&E.render, "Rename result arrived while a prompt was open; run it again");
      rename_finish();
    } else {
      rename_preview();
    }
  }
  if (g_format.pending && g_format.client && g_format.client->error_ready) {
    g_format.client->error_ready = false;
    g_format.pending = false;
    render_set_status(&E.render, "Format failed: %s", g_format.client->last_error);
  }
  if (g_format.pending && g_format.client && g_format.client->format_ready) {
    LSPClient *fc = g_format.client;
    fc->format_ready = false;
    g_format.pending = false;
    if (fc != E.lsp || E.buf->identity != g_format.identity || E.buf->revision != g_format.revision) {
      render_set_status(&E.render, "The file changed while formatting; format again");
    } else if (fc->format_edit.count == 0) {
      render_set_status(&E.render, "Already formatted");
    } else {
      char *text = buffer_get_text(E.buf);
      size_t out_len = 0;
      char err[160];
      char *out = text ? lspedit_apply(text, strlen(text), &fc->format_edit, fc->format_uri,
                                       &out_len, err, sizeof(err))
                       : NULL;
      if (!out) {
        render_set_status(&E.render, "Format failed: %s", text ? err : "out of memory");
      } else {
        int cx = E.cx, cy = E.cy;
        if (replace_active_text(out, out_len)) {
          E.cy = cy;
          E.cx = cx;
          size_t lc = buffer_line_count(E.buf);
          if (lc && (size_t)E.cy >= lc) E.cy = (int)lc - 1;
          clamp_cx(&E.cx, E.cy);
          render_set_status(&E.render, "Formatted with %s (Ctrl+Z undoes)", fc->server_name);
        }
      }
      free(out);
      free(text);
    }
    lsp_workspace_edit_free(&fc->format_edit);
  }
  if (!c) return;
  if (g_actions.pending && g_actions.client == c && (c->actions_ready || c->error_ready)) {
    g_actions.pending = false;
    bool failed = !c->actions_ready;
    c->actions_ready = false;
    if (E.palette.visible && E.palette.mode == PALETTE_PICK && E.palette.pick_fn == code_action_chosen) {
      if (failed) {
        c->error_ready = false;
        snprintf(E.palette.pick_empty, sizeof(E.palette.pick_empty), "Failed: %s", c->last_error);
      } else {
        snprintf(E.palette.pick_empty, sizeof(E.palette.pick_empty), "No code actions here");
        for (int i = 0; i < c->action_count; i++)
          palette_pick_add(&E.palette, c->actions[i].title,
                           c->actions[i].preferred ? "preferred" : c->actions[i].kind);
      }
      palette_pick_done(&E.palette);
    }
  }
  if (E.palette.visible && E.palette.wants_symbols) palette_symbols_requested();
  if (g_symbols.pending && g_symbols.client == c && (c->symbols_ready || c->error_ready)) {
    g_symbols.pending = false;
    bool failed = !c->symbols_ready;
    c->symbols_ready = false;
    if (E.palette.visible && E.palette.mode == PALETTE_PICK && E.palette.pick_fn == symbol_chosen) {
      if (failed) {
        c->error_ready = false;
        snprintf(E.palette.pick_empty, sizeof(E.palette.pick_empty), "Failed: %s", c->last_error);
      } else {
        snprintf(E.palette.pick_empty, sizeof(E.palette.pick_empty), "No symbols in this file");
        for (int i = 0; i < c->symbol_count; i++) {
          const LSPSymbol *sym = &c->symbols[i];
          char label[160], detail[96];
          int indent = sym->depth * 2 < 16 ? sym->depth * 2 : 16;
          snprintf(label, sizeof(label), "%*s%s", indent, "", sym->name);
          snprintf(detail, sizeof(detail), "%s \xc2\xb7 Ln %d", symbol_kind_name(sym->kind),
                   sym->line + 1);
          palette_pick_add(&E.palette, label, detail);
        }
      }
      palette_pick_done(&E.palette);
    }
  }
  if (c->signature_ready) {
    c->signature_ready = false;
    E.sig = c->signature;
    E.sig_visible = c->signature.valid && E.cy == E.sig_line;
    E.render.full_redraw = true;
  }
  if (c->error_ready && !g_rename.pending && !g_format.pending) {
    c->error_ready = false;
    render_set_status(&E.render, "%s: %s", c->server_name, c->last_error);
  }
}

