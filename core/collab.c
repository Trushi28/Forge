/* Co-editing, editor side: who is in the session, the numbered link to
   forge-net (see net/src/editsync.rs), and applying collaborators' edits.
   The messages themselves arrive in main.c's handle_net_message. */
#include "collab.h"
#include "editor.h"
#include "netjson.h"
#include "undo.h"
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

/* ── The edit link ─────────────────────────────────────────────── */

void collab_link_clear(void) {
  for (int i = 0; i < E.collab_held_count; i++) free(E.collab_held[i].text);
  free(E.collab_held);
  E.collab_held = NULL;
  E.collab_held_count = E.collab_held_cap = 0;
  E.collab_sent = E.collab_acked = E.collab_seen = 0;
  E.collab_unreported = 0;
  E.collab_pending_since = 0;
}

bool collab_pending(void) { return E.collab_sent > E.collab_acked; }

/* Tell the daemon how far we have applied, when we have not said so with an edit. */
void collab_report_seen(void) {
  if (!E.collab_active || E.collab_unreported <= 0 || !E.ipc.connected) return;
  char json[128];
  int n = snprintf(json, sizeof(json),
                   "{\"type\":\"COLLAB_SEEN\",\"session_id\":%d,\"seen\":%lld}",
                   E.collab_session_id, E.collab_seen);
  if (ipc_send(&E.ipc, json, n)) E.collab_unreported = 0;
}

/* ── Send a local edit to forge-net when collab is active ──────── */
/* Edits are byte offsets into the co-edited buffer; forge-net turns them
   into CRDT operations. Only edits to that buffer are shared. */
void send_collab_op(int pos, bool is_insert, const char *text, int len) {
  if (!E.collab_active || !E.ipc.connected || E.buf != E.collab_buf || pos < 0 || len < 0)
    return;
  char *copy = malloc((size_t)len + 1);
  if (!copy) return;
  memcpy(copy, text, (size_t)len);
  copy[len] = '\0';
  Str inner = {0}, outer = {0};
  char head[64];
  int hn = snprintf(head, sizeof(head), "{\"pos\":%d,\"is_insert\":%s,\"seen\":%lld,\"text\":\"",
                    pos, is_insert ? "true" : "false", E.collab_seen);
  bool ok = str_put(&inner, head, (size_t)hn) && str_put_esc(&inner, copy) &&
            str_put(&inner, "\"}", 2);
  free(copy);
  hn = snprintf(head, sizeof(head), "{\"type\":\"COLLAB_OP\",\"session_id\":%d,\"op_json\":\"",
                E.collab_session_id);
  ok = ok && str_put(&outer, head, (size_t)hn) && str_put_esc(&outer, inner.p) &&
       str_put(&outer, "\"}", 2);
  if (ok && outer.len <= IPC_MAX_MSG_SZ) {
    if (ipc_send(&E.ipc, outer.p, (int)outer.len)) {
      if (E.collab_sent == E.collab_acked) E.collab_pending_since = time(NULL);
      E.collab_sent++;
      E.collab_unreported = 0;   /* the edit carries our `seen` */
    }
  } else
    render_set_status(&E.render, "Collab: edit could not be sent");
  free(inner.p);
  free(outer.p);
}

/* "#rrggbb" or a common color name → RGB. */
bool collab_parse_color(const char *s, unsigned char rgb[3]) {
  static const struct { const char *name, *hex; } names[] = {
    {"cyan", "#00b7c3"}, {"magenta", "#c64fbd"}, {"pink", "#e86aa6"},
    {"green", "#3fae5a"}, {"yellow", "#d7b62a"}, {"orange", "#e5862d"},
    {"red", "#d6454c"}, {"blue", "#3d7fe0"}, {"purple", "#8d63d9"},
    {"teal", "#2a9d8f"}, {"white", "#e6e6e6"},
  };
  for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++)
    if (strcasecmp(s, names[i].name) == 0) { s = names[i].hex; break; }
  if (strlen(s) != 7 || s[0] != '#') return false;
  for (int i = 1; i < 7; i++)
    if (!isxdigit((unsigned char)s[i])) return false;
  for (int i = 0; i < 3; i++) {
    char h[3] = { s[1 + 2 * i], s[2 + 2 * i], 0 };
    rgb[i] = (unsigned char)strtol(h, NULL, 16);
  }
  return true;
}

/* Forget the session locally. */
void collab_reset(const char *why) {
  bool was = E.collab_active;
  E.collab_active = false;
  E.collab_hosting = E.collab_requested = E.collab_joining = false;
  E.collab_session_id = 0;
  E.collab_buf = NULL;
  E.collab_people_count = 0;
  collab_link_clear();
  free(E.collab_snapshot);
  E.collab_snapshot = NULL;
  if (why) {
    snprintf(E.guild_last_event, sizeof(E.guild_last_event), "%s", why);
    render_set_status(&E.render, "%s%s", was ? "Collab ended: " : "", why);
  }
  E.collab_peer[0] = '\0';
  E.render.full_redraw = true;
  mark_extras_redraw();
}

/* End the session and tell the peer (through forge-net). */
void collab_end(const char *why) {
  if (E.collab_session_id > 0 && E.ipc.connected) {
    char json[96];
    int n = snprintf(json, sizeof(json), "{\"type\":\"COLLAB_END\",\"session_id\":%d}",
                     E.collab_session_id);
    ipc_send(&E.ipc, json, n);
  }
  collab_reset(why);
}

/* Tell the peer where our cursor is: on change, at most every 120 ms. */
void collab_send_cursor(void) {
  if (!E.collab_active || !E.ipc.connected || E.buf != E.collab_buf) return;
  if (E.cy == E.collab_sent_line && E.cx == E.collab_sent_col) return;
  struct timespec now;
  get_time(&now);
  long long ms = (long long)(now.tv_sec - E.collab_cursor_sent.tv_sec) * 1000 +
                 (now.tv_nsec - E.collab_cursor_sent.tv_nsec) / 1000000;
  if (ms < 120) return;
  char color[8] = "";
  unsigned char rgb[3];
  if (collab_parse_color(E.cfg.guild_color, rgb))
    snprintf(color, sizeof(color), "#%02x%02x%02x", rgb[0], rgb[1], rgb[2]);
  char json[160];
  int n = snprintf(json, sizeof(json),
                   "{\"type\":\"CURSOR_SEND\",\"session_id\":%d,\"line\":%d,\"col\":%d,"
                   "\"color\":\"%s\"}", E.collab_session_id, E.cy, E.cx, color);
  if (ipc_send(&E.ipc, json, n)) {
    E.collab_sent_line = E.cy;
    E.collab_sent_col = E.cx;
    E.collab_cursor_sent = now;
  }
}

/* The person called `name` in the session, added if there is room. */
struct CollabPerson *collab_person(const char *name, bool add) {
  for (int i = 0; i < E.collab_people_count; i++)
    if (strcmp(E.collab_people[i].name, name) == 0) return &E.collab_people[i];
  if (!add || E.collab_people_count >= 8) return NULL;
  struct CollabPerson *p = &E.collab_people[E.collab_people_count++];
  memset(p, 0, sizeof(*p));
  snprintf(p->name, sizeof(p->name), "%s", name);
  render_sanitize_text(p->name);
  return p;
}

/* Everyone but us, from the host's list (which names the host first). */
void collab_set_roster(const char *msg) {
  struct CollabPerson old[8];
  int old_count = E.collab_people_count;
  memcpy(old, E.collab_people, sizeof(old));
  E.collab_people_count = 0;
  const char *p = json_array_start(msg, "members");
  while (p && *p && *p != ']') {
    while (*p == ' ' || *p == ',') p++;
    if (*p != '"') break;
    char name[64];
    size_t n = 0;
    for (p++; *p && *p != '"'; p++) {
      if (*p == '\\' && p[1]) p++;
      if (n + 1 < sizeof(name)) name[n++] = *p;
    }
    name[n] = '\0';
    if (*p == '"') p++;
    const char *me = E.guild_handle[0] ? E.guild_handle : E.cfg.guild_handle;
    if (me[0] && strcmp(name, me) == 0) continue;   /* that is us */
    struct CollabPerson *person = collab_person(name, true);
    if (!person) continue;
    for (int i = 0; i < old_count; i++)          /* keep what we knew about them */
      if (strcmp(old[i].name, person->name) == 0) {
        person->line = old[i].line; person->col = old[i].col;
        person->known = old[i].known; person->has_color = old[i].has_color;
        memcpy(person->rgb, old[i].rgb, 3);
      }
  }
  E.render.full_redraw = true;
  mark_extras_redraw();
}

/* Hand everyone's cursor to a renderer. */
void copy_collab_cursors(RenderState *r) {
  r->collab_cursor_count = E.collab_people_count;
  for (int i = 0; i < E.collab_people_count && i < 8; i++) {
    r->collab_cursors[i].line = E.collab_people[i].line;
    r->collab_cursors[i].col = E.collab_people[i].col;
    r->collab_cursors[i].known = E.collab_people[i].known;
    r->collab_cursors[i].has_color = E.collab_people[i].has_color;
    memcpy(r->collab_cursors[i].rgb, E.collab_people[i].rgb, 3);
  }
}

void collab_begin(int session_id, const char *peer) {
  E.collab_active = true;
  E.collab_requested = E.collab_joining = false;
  E.collab_session_id = session_id;
  E.collab_buf = E.buf;
  E.collab_people_count = 0;
  collab_link_clear();
  E.collab_sent_line = E.collab_sent_col = -1;
  memset(&E.collab_cursor_sent, 0, sizeof(E.collab_cursor_sent));
  undo_block_before(&E.undo);   /* offsets from before the session are not shared */
  if (peer != E.collab_peer) snprintf(E.collab_peer, sizeof(E.collab_peer), "%s", peer);
}

/* Apply one edit from a collaborator to the shared buffer, wherever it is open. */
void collab_apply_remote(int pos, bool is_insert, int text_len, const char *text,
                                const char *origin) {
  /* The co-edited buffer, active or not */
  bool active = E.collab_buf == E.buf;
  BufferEntry *be = NULL;
  for (int i = 0; i < E.buffer_count && !active; i++)
    if (i != E.active_buf && E.buffers[i].buf == E.collab_buf) be = &E.buffers[i];
  if (!active && !be) {
    collab_end("the shared buffer is no longer open");
    return;
  }
  Buffer *b = E.collab_buf;
  size_t total = buffer_total_len(b);
  if (pos < 0 || (size_t)pos > total) return;
  size_t len = is_insert ? strlen(text)
             : (text_len > 0 ? (size_t)text_len : (text[0] ? strlen(text) : 1));
  if (!is_insert && (size_t)pos + len > total) len = total - (size_t)pos;
  if (len == 0) return;

  int *cx = active ? &E.cx : &be->cx, *cy = active ? &E.cy : &be->cy;
  size_t cur = buffer_get_offset(b, *cx, *cy);
  if (is_insert) {
    buffer_insert(b, (size_t)pos, text, len);
    /* Text inserted right at the cursor goes after it: our next character
       follows our previous one in the CRDT, ahead of anything concurrent
       there, so moving past theirs would split the word being typed. */
    if ((size_t)pos < cur) cur += len;
  } else {
    buffer_delete(b, (size_t)pos, len);
    if ((size_t)pos < cur) cur -= cur - (size_t)pos < len ? cur - (size_t)pos : len;
  }
  size_t row = buffer_offset_to_line(b, cur);
  *cy = (int)row;
  *cx = (int)(cur - buffer_line_to_offset(b, row));
  /* earlier undo entries no longer line up with the text */
  undo_block_before(active ? &E.undo : &be->undo);
  if (active) {
    mark_modified();
    gutter_invalidate();
  } else {
    be->modified = true;
    be->lsp_dirty = true;
  }
  /* whoever is typing here: their next cursor report refines this */
  if (origin[0]) {
    struct CollabPerson *who = collab_person(origin, true);
    if (who) {
      size_t at = is_insert ? (size_t)pos + len : (size_t)pos;
      size_t prow = buffer_offset_to_line(b, at);
      who->line = (int)prow;
      who->col = (int)(at - buffer_line_to_offset(b, prow));
      who->known = true;
    }
  }
  E.render.full_redraw = true;
  mark_extras_redraw();
}

/* Apply what was held back, once none of our edits is unanswered. */
void collab_flush_held(void) {
  for (int i = 0; i < E.collab_held_count; i++) {
    struct CollabHeld *h = &E.collab_held[i];
    if (E.collab_active)
      collab_apply_remote(h->pos, h->ins, h->len, h->text, h->origin);
    E.collab_seen = h->id;
    E.collab_unreported++;
    free(h->text);
  }
  E.collab_held_count = 0;
}

