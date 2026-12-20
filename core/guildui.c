/* Guild in the editor: the colon commands (:invite, :chat, :collab ...), the
   messages that come back from forge-net, and the Guild panel. */
#include "guildui.h"
#include "editor.h"
#include "collab.h"
#include "layout.h"
#include "netjson.h"
#include "utf8.h"
#include <unistd.h>
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

void guild_chat_push(const char *from, const char *text, bool dm) {
  if (E.guild_chat_count == GUILD_CHAT_LOG) {
    memmove(&E.guild_chat[0], &E.guild_chat[1],
            sizeof(E.guild_chat[0]) * (GUILD_CHAT_LOG - 1));
    E.guild_chat_count--;
  }
  int i = E.guild_chat_count++;
  snprintf(E.guild_chat[i].from, sizeof(E.guild_chat[i].from), "%s", from);
  snprintf(E.guild_chat[i].text, sizeof(E.guild_chat[i].text), "%s", text);
  render_sanitize_text(E.guild_chat[i].from);
  render_sanitize_text(E.guild_chat[i].text);
  E.guild_chat[i].dm = dm;
}

void guild_request_status(void) {
  if (!E.ipc.connected) return;
  const char *json = "{\"type\":\"GUILD_STATUS\"}";
  ipc_send(&E.ipc, json, (int)strlen(json));
}

/* ── Guild Layer colon-command dispatcher ──────────────────────── */
void handle_guild_command(const char *cmd) {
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

  /* :invite accept [code] — trust a peer from their invite code. Codes are
     longer than the palette holds, so without one a prompt takes the paste. */
  if (strcmp(cmd, ":invite accept") == 0 || strncmp(cmd, ":invite accept ", 15) == 0) {
    const char *code = cmd + 14;
    while (*code == ' ') code++;
    if (*code) invite_accept_submit(code);
    else prompt_open_text(&E.prompt, PK_INVITE_ACCEPT, 0, "Paste the invite code:", "");
    return;
  }

  /* :invite [host:port] — make a code others can accept */
  if (strcmp(cmd, ":invite") == 0 || strncmp(cmd, ":invite ", 8) == 0) {
    const char *addr = cmd + 7;
    while (*addr == ' ') addr++;
    if (!E.ipc.connected) {
      render_set_status(&E.render, "Not connected to forge-net");
    } else if (*addr) {
      ipc_send_kv("INVITE_CREATE", "addr", addr, NULL);
    } else {
      const char *json = "{\"type\":\"INVITE_CREATE\"}";
      ipc_send(&E.ipc, json, (int)strlen(json));
    }
    return;
  }

  /* :collab <peer> — start collab session with peer */
  if (strcmp(cmd, ":collab_accept") == 0) {
    if (E.collab_active) {
      render_set_status(&E.render, "Already co-editing with %s (:collab_end first)", E.collab_peer);
    } else if (E.collab_joining) {
      render_set_status(&E.render, "Still waiting for %s's document", E.collab_peer);
    } else if (E.collab_requested && E.collab_session_id > 0 && E.ipc.connected) {
      /* The host sends the document next; the tab opens when it arrives. */
      char json[96];
      int len = snprintf(json, sizeof(json),
          "{\"type\":\"COLLAB_ACCEPT\",\"session_id\":%d}", E.collab_session_id);
      ipc_send(&E.ipc, json, len);
      E.collab_requested = false;
      E.collab_joining = true;
      render_set_status(&E.render, "✦ COLLAB — joining %s's session…", E.collab_peer);
    } else {
      render_set_status(&E.render, "No pending collab request");
    }
    return;
  }

  if (strcmp(cmd, ":collab_decline") == 0) {
    if (!E.collab_active && E.collab_session_id > 0 && E.collab_requested && E.ipc.connected) {
      char json[96];
      int len = snprintf(json, sizeof(json),
          "{\"type\":\"COLLAB_DECLINE\",\"session_id\":%d}", E.collab_session_id);
      ipc_send(&E.ipc, json, len);
      collab_reset("Declined the collab request");
    } else {
      render_set_status(&E.render, "No pending collab request");
    }
    return;
  }

  if (strcmp(cmd, ":collab_end") == 0) {
    if (E.collab_active || E.collab_session_id > 0 || E.collab_snapshot)
      collab_end(E.collab_hosting || !E.collab_active ? "you ended the session"
                                                      : "you left the session");
    else
      render_set_status(&E.render, "No collab session");
    return;
  }

  if (strncmp(cmd, ":collab ", 8) == 0) {
    const char *peer = cmd + 8;
    while (*peer == ' ') peer++;
    if (!E.ipc.connected) {
      render_set_status(&E.render, "Not connected to forge-net");
    } else if (E.collab_active && E.collab_hosting && *peer) {
      /* a running session of ours: bring one more person in */
      char json[256];
      char esc[160];
      size_t k = 0;
      for (const char *c = peer; *c && k + 2 < sizeof(esc); c++) {
        if (*c == '"' || *c == '\\') esc[k++] = '\\';
        if ((unsigned char)*c >= 0x20) esc[k++] = *c;
      }
      esc[k] = '\0';
      int n = snprintf(json, sizeof(json),
                       "{\"type\":\"COLLAB_INVITE\",\"session_id\":%d,\"peer\":\"%s\"}",
                       E.collab_session_id, esc);
      if (ipc_send(&E.ipc, json, n))
        render_set_status(&E.render, "Collab invitation sent to %s", peer);
    } else if (E.collab_active) {
      render_set_status(&E.render, "You joined %s's session; only the host can invite (:collab_end to leave)", E.collab_peer);
    } else if (E.collab_requested || E.collab_joining) {
      render_set_status(&E.render, "Answer %s's invitation first (:collab_accept or :collab_decline)", E.collab_peer);
    } else if (*peer) {
      char *text = buffer_get_text(E.buf);
      if (text && strlen(text) < 700 * 1024 &&
          ipc_send_kv("COLLAB_START", "peer", peer, "file",
                      E.filepath ? E.filepath : "", "text", text, NULL)) {
        free(E.collab_snapshot);
        E.collab_snapshot = text;
        E.collab_buf = E.buf;   /* the buffer the request is for */
        E.collab_session_id = 0;
        E.collab_hosting = true;
        snprintf(E.collab_peer, sizeof(E.collab_peer), "%s", peer);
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
      guild_chat_push(E.guild_handle[0] ? E.guild_handle : "you", text, false);
      render_set_status(&E.render, "Chat: %s", text);
      E.render.full_redraw = true;
    }
    return;
  }

  /* :dm <peer> <text> — a private message */
  if (strncmp(cmd, ":dm ", 4) == 0) {
    char peer[64] = "";
    int used = 0;
    const char *text = NULL;
    if (sscanf(cmd + 4, " %63s %n", peer, &used) == 1 && used > 0) text = cmd + 4 + used;
    if (!text || !*text) {
      render_set_status(&E.render, "Usage: :dm <peer> <text>");
    } else if (!E.ipc.connected) {
      render_set_status(&E.render, "Not connected to forge-net");
    } else if (ipc_send_kv("DM_SEND", "target", peer, "text", text, NULL)) {
      char to[80];
      snprintf(to, sizeof(to), "to %s", peer);
      guild_chat_push(to, text, true);
      render_set_status(&E.render, "DM to %s: %s", peer, text);
      E.render.full_redraw = true;
    }
    return;
  }

  render_set_status(&E.render, "Unknown guild command: %s", cmd);
}

void handle_net_message(const char *msg) {
  char type[64];
  if (!json_get_string(msg, "type", type, sizeof(type)))
    return;

  if (strcmp(type, "GUILD_STATUS_RESP") == 0) {
    json_get_string(msg, "guild_name", E.guild_name, sizeof(E.guild_name));
    json_get_string(msg, "my_handle", E.guild_handle, sizeof(E.guild_handle));
    json_get_int(msg, "peer_count", &E.guild_peer_count);

    /* The "peers" array: handle, current_file and online per peer */
    E.guild_peer_handle_count = 0;
    int online = 0;
    bool has_online = false;
    const char *p = json_array_start(msg, "peers");
    const char *obj, *obj_end;
    while (p && E.guild_peer_handle_count < MAX_GUILD_PEERS &&
           (obj = json_next_object(p, &obj_end))) {
      size_t obj_len = (size_t)(obj_end - obj + 1);
      char obj_buf[1024];
      p = obj_end + 1;
      if (obj_len >= sizeof(obj_buf)) continue;
      memcpy(obj_buf, obj, obj_len);
      obj_buf[obj_len] = '\0';
      int idx = E.guild_peer_handle_count;
      if (!json_get_string(obj_buf, "handle", E.guild_peer_handles[idx],
                           sizeof(E.guild_peer_handles[idx])))
        continue;
      if (!json_get_string(obj_buf, "current_file", E.guild_peer_files[idx],
                           sizeof(E.guild_peer_files[idx])))
        E.guild_peer_files[idx][0] = '\0';
      render_sanitize_text(E.guild_peer_handles[idx]);
      render_sanitize_text(E.guild_peer_files[idx]);
      bool on = true;
      if (json_get_bool(obj_buf, "online", &on)) has_online = true;
      E.guild_peer_online[idx] = on;
      if (on) online++;
      E.guild_peer_handle_count++;
    }
    if (has_online) E.guild_peer_count = online;

    snprintf(E.guild_last_event, sizeof(E.guild_last_event), "%d peer%s online",
             E.guild_peer_count, E.guild_peer_count == 1 ? "" : "s");
    E.render.full_redraw = true;
  } else if (strcmp(type, "CHAT_RECV") == 0 || strcmp(type, "DM_RECV") == 0) {
    char from[64] = "", text[192] = "";
    json_get_string(msg, "from", from, sizeof(from));
    json_get_string(msg, "text", text, sizeof(text));
    bool dm = strcmp(type, "DM_RECV") == 0;
    guild_chat_push(from, text, dm);
    snprintf(E.guild_last_event, sizeof(E.guild_last_event), "%s%s: %s",
             dm ? "(dm) " : "", from, text);
    render_set_status(&E.render, "%s", E.guild_last_event);
    E.render.full_redraw = true;
  } else if (strcmp(type, "CHAT_HISTORY") == 0) {
    /* Sent on connect: replaces the log (a reconnect resends it all). */
    E.guild_chat_count = 0;
    const char *p = json_array_start(msg, "messages");
    const char *obj, *obj_end;
    while (p && (obj = json_next_object(p, &obj_end))) {
      size_t obj_len = (size_t)(obj_end - obj + 1);
      char *o = malloc(obj_len + 1);
      p = obj_end + 1;
      if (!o) break;
      memcpy(o, obj, obj_len);
      o[obj_len] = '\0';
      char from[64] = "", text[192] = "";
      bool dm = false;
      json_get_string(o, "from", from, sizeof(from));
      json_get_string(o, "text", text, sizeof(text));
      json_get_bool(o, "dm", &dm);
      guild_chat_push(from, text, dm);
      free(o);
    }
    E.render.full_redraw = true;
  } else if (strcmp(type, "PEER_ONLINE") == 0 || strcmp(type, "PEER_OFFLINE") == 0) {
    char handle[64] = "peer";
    json_get_string(msg, "handle", handle, sizeof(handle));
    bool on = strcmp(type, "PEER_ONLINE") == 0;
    if (!E.collab_requested) {   /* an invitation waiting for an answer keeps the status line */
      snprintf(E.guild_last_event, sizeof(E.guild_last_event), "@%s %s", handle,
               on ? "came online" : "went offline");
      render_set_status(&E.render, "%s", E.guild_last_event);
    }
    guild_request_status();
    E.render.full_redraw = true;
  } else if (strcmp(type, "INVITE_ACCEPTED") == 0) {
    char handle[64] = "peer", fp[128] = "";
    json_get_string(msg, "handle", handle, sizeof(handle));
    json_get_string(msg, "fingerprint", fp, sizeof(fp));
    snprintf(E.guild_last_event, sizeof(E.guild_last_event),
             "Added @%s; fingerprint %.47s", handle, fp);
    render_set_status(&E.render, "%s", E.guild_last_event);
    guild_request_status();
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
    /* Someone invites us into their session */
    char from[64], file[128];
    int session_id = 0;
    json_get_string(msg, "from", from, sizeof(from));
    json_get_string(msg, "file", file, sizeof(file));
    json_get_int(msg, "session_id", &session_id);
    if (E.collab_active || E.collab_requested || E.collab_joining || E.collab_snapshot) {
      /* busy: say no rather than leave them waiting */
      char json[96];
      int n = snprintf(json, sizeof(json),
                       "{\"type\":\"COLLAB_DECLINE\",\"session_id\":%d}", session_id);
      ipc_send(&E.ipc, json, n);
      snprintf(E.guild_last_event, sizeof(E.guild_last_event),
               "Declined %s's collab request (busy)", from);
      render_sanitize_text(E.guild_last_event);
      E.render.full_redraw = true;
      return;
    }
    E.collab_session_id = session_id;
    E.collab_requested = true;
    E.collab_hosting = false;
    snprintf(E.collab_peer, sizeof(E.collab_peer), "%s", from);
    snprintf(E.guild_last_event, sizeof(E.guild_last_event),
             "Collab request from %s on %s — :collab_accept or :collab_decline", from, file);
    render_sanitize_text(E.guild_last_event);
    render_set_status(&E.render, "%.12s invites you (:collab_accept / :collab_decline)", from);
    E.render.full_redraw = true;
  } else if (strcmp(type, "COLLAB_ACCEPTED") == 0) {
    /* We host: someone accepted. The first one starts the session. */
    int session_id = 0;
    char peer[64] = "";
    json_get_int(msg, "session_id", &session_id);
    json_get_string(msg, "peer", peer, sizeof(peer));
    render_sanitize_text(peer);
    if (E.collab_active) {
      if (session_id == E.collab_session_id) {
        snprintf(E.guild_last_event, sizeof(E.guild_last_event), "%s joined the session", peer);
        render_set_status(&E.render, "✦ %s joined", peer);
        E.render.full_redraw = true;
      }
      return;
    }
    if (!E.collab_snapshot) return;
    /* The buffer must still be the one we offered, unchanged, and open. */
    Buffer *target = E.collab_buf;
    bool open = false;
    for (int i = 0; i < E.buffer_count && target; i++)
      if ((i == E.active_buf ? E.buf : E.buffers[i].buf) == target) open = true;
    char *cur_text = open ? buffer_get_text(target) : NULL;
    bool same = cur_text && strcmp(cur_text, E.collab_snapshot) == 0;
    free(cur_text);
    E.collab_session_id = session_id;
    snprintf(E.collab_peer, sizeof(E.collab_peer), "%s", peer);
    if (!same || target != E.buf) {
      collab_end(!open ? "the buffer was closed before anyone accepted"
                 : !same ? "the buffer changed before anyone accepted; run :collab again"
                         : "switch back to the shared buffer and run :collab again");
      return;
    }
    free(E.collab_snapshot);
    E.collab_snapshot = NULL;
    collab_begin(session_id, E.collab_peer);
    E.collab_hosting = true;
    snprintf(E.guild_last_event, sizeof(E.guild_last_event),
             "Collab active with %s", E.collab_peer);
    render_set_status(&E.render, "✦ COLLAB ACTIVE with %s (:collab <peer> invites more people)", E.collab_peer);
    E.render.full_redraw = true;
  } else if (strcmp(type, "COLLAB_STARTED") == 0) {
    /* our request exists: remember its id so cancelling can reach it */
    int session_id = 0;
    json_get_int(msg, "session_id", &session_id);
    if (E.collab_snapshot && !E.collab_active && E.collab_session_id == 0)
      E.collab_session_id = session_id;
  } else if (strcmp(type, "COLLAB_JOINED") == 0) {
    /* We joined: the host's document has arrived. Open it as a new tab. */
    int session_id = 0;
    json_get_int(msg, "session_id", &session_id);
    if (!E.collab_joining || session_id != E.collab_session_id) return;
    size_t mlen = strlen(msg);
    char *text = malloc(mlen + 1);
    if (text && !json_get_string(msg, "text", text, mlen + 1)) text[0] = '\0';
    Buffer *nb = text ? buffer_new(text, strlen(text)) : NULL;
    free(text);
    save_active_buffer();
    int gi = nb ? add_buffer(nb, NULL) : -1;
    if (gi < 0) {
      if (nb) buffer_free(nb);
      collab_end("could not open the shared document (too many open buffers)");
      return;
    }
    load_buffer(gi);
    snprintf(E.buffers[gi].scratch_title, sizeof(E.buffers[gi].scratch_title),
             "collab · %.30s", E.collab_peer);
    if (g_plugin_ctx) g_plugin_ctx->buf = E.buf;
    collab_begin(session_id, E.collab_peer);
    snprintf(E.guild_last_event, sizeof(E.guild_last_event), "Joined %s's session", E.collab_peer);
    render_sanitize_text(E.guild_last_event);
    render_set_status(&E.render, "✦ COLLAB ACTIVE — you joined %s", E.collab_peer);
    E.render.full_redraw = true;
  } else if (strcmp(type, "COLLAB_ROSTER") == 0) {
    int session_id = 0;
    json_get_int(msg, "session_id", &session_id);
    if (E.collab_active && session_id == E.collab_session_id) collab_set_roster(msg);
  } else if (strcmp(type, "COLLAB_MEMBER_LEFT") == 0) {
    int session_id = 0;
    char peer[64] = "", reason[160] = "";
    json_get_int(msg, "session_id", &session_id);
    json_get_string(msg, "peer", peer, sizeof(peer));
    json_get_string(msg, "reason", reason, sizeof(reason));
    render_sanitize_text(peer);
    render_sanitize_text(reason);
    if (E.collab_active && session_id == E.collab_session_id) {
      snprintf(E.guild_last_event, sizeof(E.guild_last_event), "%s", reason[0] ? reason : "someone left");
      render_set_status(&E.render, "%s", E.guild_last_event);
      E.render.full_redraw = true;
    }
  } else if (strcmp(type, "COLLAB_DECLINED") == 0) {
    int session_id = 0;
    char peer[64] = "";
    json_get_int(msg, "session_id", &session_id);
    json_get_string(msg, "peer", peer, sizeof(peer));
    render_sanitize_text(peer);
    if (E.collab_hosting && (session_id == E.collab_session_id || E.collab_snapshot)) {
      snprintf(E.guild_last_event, sizeof(E.guild_last_event), "%s declined the collab request", peer);
      render_set_status(&E.render, "%s", E.guild_last_event);
      E.render.full_redraw = true;   /* if nobody is left, an ended notice follows */
    }
  } else if (strcmp(type, "COLLAB_ENDED") == 0) {
    int session_id = 0;
    char reason[160] = "the session ended";
    char peer[64] = "";
    json_get_int(msg, "session_id", &session_id);
    json_get_string(msg, "reason", reason, sizeof(reason));
    json_get_string(msg, "peer", peer, sizeof(peer));
    render_sanitize_text(reason);
    bool our_request = E.collab_snapshot && !E.collab_active &&
                       strcmp(peer, E.collab_peer) == 0;
    if ((session_id == E.collab_session_id && session_id > 0) || our_request)
      collab_reset(reason);
  } else if (strcmp(type, "CURSOR_REMOTE") == 0) {
    int session_id = 0, line = -1, col = -1;
    char color[16] = "", peer[64] = "";
    json_get_int(msg, "session_id", &session_id);
    json_get_int(msg, "line", &line);
    json_get_int(msg, "col", &col);
    json_get_string(msg, "color", color, sizeof(color));
    json_get_string(msg, "peer", peer, sizeof(peer));
    if (E.collab_active && session_id == E.collab_session_id && line >= 0 && col >= 0) {
      struct CollabPerson *who = collab_person(peer, true);
      if (who) {
        who->line = line;
        who->col = col;
        who->known = true;
        who->has_color = color[0] && collab_parse_color(color, who->rgb);
        E.render.full_redraw = true;
        mark_extras_redraw();
      }
    }
  } else if (strcmp(type, "CRDT_REMOTE") == 0) {
    /* A collaborator's edit: {"id":n,"pos":byte offset,"is_insert":bool,
       "text_len":bytes,"text":"...","origin":"who"} for the co-edited buffer. */
    int session_id = 0;
    json_get_int(msg, "session_id", &session_id);
    if (session_id != E.collab_session_id || !E.collab_active) return;
    size_t mlen = strlen(msg);
    char *op_json = malloc(mlen + 1);
    if (!op_json || !json_get_string(msg, "op_json", op_json, mlen + 1)) {
      free(op_json);
      return;
    }
    long long id = 0;
    int pos = 0, text_len = -1;
    bool is_insert = false;
    char text[1024] = "", origin[64] = "";
    json_get_i64(op_json, "id", &id);
    json_get_int(op_json, "pos", &pos);
    json_get_int(op_json, "text_len", &text_len);
    json_get_bool(op_json, "is_insert", &is_insert);
    json_get_string(op_json, "text", text, sizeof(text));
    json_get_string(op_json, "origin", origin, sizeof(origin));
    render_sanitize_text(origin);
    free(op_json);
    if (collab_pending()) {
      /* we have edits out that the daemon has not answered: wait for it */
      if (E.collab_held_count >= 4096) {
        collab_end("the editing link fell too far behind");
        return;
      }
      if (E.collab_held_count == E.collab_held_cap) {
        int nc = E.collab_held_cap ? E.collab_held_cap * 2 : 16;
        struct CollabHeld *nh = realloc(E.collab_held, (size_t)nc * sizeof(*nh));
        if (!nh) return;
        E.collab_held = nh;
        E.collab_held_cap = nc;
      }
      struct CollabHeld *h = &E.collab_held[E.collab_held_count++];
      h->id = id; h->pos = pos; h->len = text_len; h->ins = is_insert;
      h->text = strdup(text);
      snprintf(h->origin, sizeof(h->origin), "%s", origin);
      if (!h->text) E.collab_held_count--;
      return;
    }
    collab_apply_remote(pos, is_insert, text_len, text, origin);
    E.collab_seen = id;
    if (++E.collab_unreported >= 16) collab_report_seen();
  } else if (strcmp(type, "COLLAB_ACK") == 0) {
    /* The daemon dealt with some of our edits. Remote edits we held back from
       `from_id` on are redone and arrive right after this message. */
    int session_id = 0;
    long long ack = 0, from_id = 0;
    json_get_int(msg, "session_id", &session_id);
    json_get_i64(msg, "ack", &ack);
    json_get_i64(msg, "from_id", &from_id);
    if (session_id != E.collab_session_id || !E.collab_active) return;
    if (ack > E.collab_acked && ack <= E.collab_sent) E.collab_acked = ack;
    int keep = 0;
    for (int i = 0; i < E.collab_held_count; i++) {
      if (E.collab_held[i].id >= from_id) free(E.collab_held[i].text);
      else E.collab_held[keep++] = E.collab_held[i];
    }
    E.collab_held_count = keep;
    E.collab_pending_since = collab_pending() ? time(NULL) : 0;
    if (!collab_pending()) collab_flush_held();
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
    char fp[128] = "";
    size_t mlen = strlen(msg);
    char *code = malloc(mlen + 1);
    json_get_string(msg, "fingerprint", fp, sizeof(fp));
    if (code && json_get_string(msg, "code", code, mlen + 1) && code[0]) {
      /* The code is long: show it in a scratch buffer to copy from. */
      Str t = {0};
      const char *intro =
          "Guild invite\n\n"
          "Send this code to the person you want to work with. They run\n"
          "  :invite accept <code>\n"
          "and check that the fingerprint below matches what you tell them.\n\n"
          "Fingerprint: ";
      bool ok = str_put(&t, intro, strlen(intro)) && str_put(&t, fp, strlen(fp)) &&
                str_put(&t, "\n\n", 2) && str_put(&t, code, strlen(code)) &&
                str_put(&t, "\n", 1);
      Buffer *nb = ok ? buffer_new(t.p, t.len) : NULL;
      free(t.p);
      if (nb) {
        save_active_buffer();
        int gi = add_buffer(nb, NULL);
        if (gi >= 0) {
          load_buffer(gi);
          snprintf(E.buffers[gi].scratch_title, sizeof(E.buffers[gi].scratch_title),
                   "Guild invite");
          if (g_plugin_ctx) g_plugin_ctx->buf = E.buf;
          E.cy = 8;
          E.cx = 0;
        } else {
          buffer_free(nb);
        }
      }
    }
    free(code);
    snprintf(E.guild_last_event, sizeof(E.guild_last_event),
             "Invite created; fingerprint %.60s", fp);
    render_set_status(&E.render, "%s", E.guild_last_event);
    E.render.full_redraw = true;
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

void render_guild_panel(Rect rc) {
  ForgeTheme *t = E.render.theme;
  if (!t || rc.w < 16 || rc.h < 3)
    return;

  int panel_width = rc.w;
  int panel_x = rc.col;
  int top = rc.row;
  int panel_height = rc.h;
  char buf[12288];
  int blen = 0;
#define GP(...) do { int _n = snprintf(buf + blen, sizeof(buf) - (size_t)blen, __VA_ARGS__); \
                     if (_n > 0 && blen + _n < (int)sizeof(buf)) blen += _n; } while (0)
  /* Row k of the panel (0-based), cleared to the panel background */
#define GROW(k) do { GP("\x1b[%d;%dH\x1b[0m\x1b[48;2;%u;%u;%um%*s\x1b[%d;%dH", top + (k), panel_x, \
                        t->gutter_bg.r, t->gutter_bg.g, t->gutter_bg.b, panel_width, "", \
                        top + (k), panel_x); } while (0)
  int text_w = panel_width - 2;

  for (int y = 0; y < panel_height; y++) GROW(y);

  const char *guild_name = E.guild_name[0] ? E.guild_name : E.cfg.guild_name;
  const char *handle = E.guild_handle[0] ? E.guild_handle : E.cfg.guild_handle;

  GROW(0);
  GP("\x1b[38;2;%u;%u;%um\x1b[1m GUILD: %.*s\x1b[22m", t->accent.r, t->accent.g, t->accent.b,
     text_w - 8 > 0 ? text_w - 8 : 0, guild_name[0] ? guild_name : "local");
  GROW(1);
  GP("\x1b[38;2;%u;%u;%um %s", t->gutter_fg.r, t->gutter_fg.g, t->gutter_fg.b,
     E.ipc.connected ? "\xe2\x97\x8f Connected" : "\xe2\x97\x8b Disconnected");
  if (panel_height > 2) {
    GROW(2);
    GP("\x1b[38;2;%u;%u;%um @%.*s  %d online", t->gutter_fg.r, t->gutter_fg.g, t->gutter_fg.b,
       text_w - 12 > 0 ? text_w - 12 : 0, handle[0] ? handle : "anon", E.guild_peer_count);
  }
  int y = 3;
  if (y < panel_height) {
    GROW(y);
    GP("\x1b[38;2;%u;%u;%um", t->gutter_fg.r, t->gutter_fg.g, t->gutter_fg.b);
    for (int i = 0; i < panel_width; i++) GP("\xe2\x94\x80");
    y++;
  }
  int help_rows = panel_height >= 14 ? 4 : 0;
  int limit = panel_height - help_rows;
  if (y < limit) {
    GROW(y);
    GP("\x1b[38;2;%u;%u;%um\x1b[1m Peers\x1b[22m", t->statusbar_fg.r, t->statusbar_fg.g,
       t->statusbar_fg.b);
    y++;
  }
  if (E.collab_active && E.collab_people_count > 0 && y + 2 < limit) {
    GROW(y);
    GP("\x1b[38;2;%u;%u;%um\x1b[1m In this session\x1b[22m", t->statusbar_fg.r, t->statusbar_fg.g,
       t->statusbar_fg.b);
    y++;
    for (int i = 0; i < E.collab_people_count && y < limit - 3; i++, y++) {
      struct CollabPerson *who = &E.collab_people[i];
      GROW(y);
      /* the swatch is the color of their cursor in your editor */
      if (who->has_color)
        GP("  \x1b[38;2;%u;%u;%um\xe2\x96\x88\x1b[0m\x1b[48;2;%u;%u;%um ", who->rgb[0], who->rgb[1],
           who->rgb[2], t->gutter_bg.r, t->gutter_bg.g, t->gutter_bg.b);
      else
        GP("  \x1b[38;2;%u;%u;%um\xe2\x96\x91 ", t->comment.r, t->comment.g, t->comment.b);
      GP("\x1b[38;2;%u;%u;%um%.20s%s", t->fg.r, t->fg.g, t->fg.b, who->name,
         !E.collab_hosting && strcmp(who->name, E.collab_peer) == 0 ? " (host)" : "");
    }
    if (y < limit) y++;
  }
  if (E.guild_peer_handle_count > 0 && E.ipc.connected) {
    int room = limit - y - 3;
    if (room < 1) room = 1;
    int max_show = E.guild_peer_handle_count < room ? E.guild_peer_handle_count : room;
    for (int i = 0; i < max_show && y < limit; i++, y++) {
      const char *file = E.guild_peer_files[i];
      const char *basename = "";
      if (file[0]) {
        basename = strrchr(file, '/');
        basename = basename ? basename + 1 : file;
      }
      GROW(y);
      bool on = E.guild_peer_online[i];
      const ThemeColor *pc = on ? &t->fg : &t->comment;
      GP("\x1b[38;2;%u;%u;%um  %s @%.16s", pc->r, pc->g, pc->b,
         on ? "\xe2\x97\x8f" : "\xe2\x97\x8b", E.guild_peer_handles[i]);
      if (E.collab_active && strcmp(E.guild_peer_handles[i], E.collab_peer) == 0)
        GP("\x1b[38;2;%u;%u;%um \xe2\x9c\xa6", t->accent.r, t->accent.g, t->accent.b);
      if (basename[0])
        GP("\x1b[38;2;%u;%u;%um %.12s", t->comment.r, t->comment.g, t->comment.b, basename);
    }
    if (E.guild_peer_handle_count > max_show && y < limit) {
      GROW(y);
      GP("\x1b[38;2;%u;%u;%um  \xe2\x80\xa6 +%d more", t->comment.r, t->comment.g, t->comment.b,
         E.guild_peer_handle_count - max_show);
      y++;
    }
  } else if (y < limit) {
    GROW(y);
    GP("\x1b[38;2;%u;%u;%um  %s", t->comment.r, t->comment.g, t->comment.b,
       E.ipc.connected ? "No peers online" : "Waiting for forge-net...");
    y++;
  }
  if (y + 1 < limit) {
    y++;
    GROW(y);
    GP("\x1b[38;2;%u;%u;%um\x1b[1m Activity\x1b[22m", t->statusbar_fg.r, t->statusbar_fg.g,
       t->statusbar_fg.b);
    y++;
    GROW(y);
    {
      char ev[sizeof(E.guild_last_event)];
      snprintf(ev, sizeof(ev), "%s",
               E.guild_last_event[0] ? E.guild_last_event : "No network events yet");
      render_sanitize_text(ev);
      int w = text_w - 2 > 0 ? text_w - 2 : 0;
      GP("\x1b[38;2;%u;%u;%um  %.*s", t->comment.r, t->comment.g, t->comment.b,
         (int)utf8_byte_col(ev, strlen(ev), (size_t)w), ev);
    }
    y++;
  }
  /* Chat: the newest messages that fit, oldest at the top */
  if (y + 2 < limit && E.guild_chat_count > 0) {
    y++;
    GROW(y);
    GP("\x1b[38;2;%u;%u;%um\x1b[1m Chat\x1b[22m", t->statusbar_fg.r, t->statusbar_fg.g,
       t->statusbar_fg.b);
    y++;
    int room = limit - y;
    int first = E.guild_chat_count > room ? E.guild_chat_count - room : 0;
    for (int i = first; i < E.guild_chat_count && y < limit; i++, y++) {
      const char *from = E.guild_chat[i].from, *text = E.guild_chat[i].text;
      int w = text_w - 2 > 0 ? text_w - 2 : 0;
      int fw = (int)utf8_display_width(from, strlen(from)) + 1 + (E.guild_chat[i].dm ? 5 : 0);
      if (fw > w / 2) fw = w / 2;
      int rest = w - fw - 1 > 0 ? w - fw - 1 : 0;
      GROW(y);
      GP("\x1b[38;2;%u;%u;%um  %s%.*s:", t->accent.r, t->accent.g, t->accent.b,
         E.guild_chat[i].dm ? "(dm) " : "",
         (int)utf8_byte_col(from, strlen(from), (size_t)(fw > 6 ? fw - 1 : 5)), from);
      GP("\x1b[38;2;%u;%u;%um %.*s", t->fg.r, t->fg.g, t->fg.b,
         (int)utf8_byte_col(text, strlen(text), (size_t)rest), text);
    }
  }
  if (help_rows) {
    int hr = panel_height - help_rows;
    GROW(hr);
    GP("\x1b[38;2;%u;%u;%um", t->gutter_fg.r, t->gutter_fg.g, t->gutter_fg.b);
    for (int i = 0; i < panel_width; i++) GP("\xe2\x94\x80");
    GROW(hr + 1);
    GP("\x1b[38;2;%u;%u;%um :invite :ping  :share  :collab", t->comment.r, t->comment.g, t->comment.b);
    GROW(hr + 2);
    GP("\x1b[38;2;%u;%u;%um :grab  :drop   :chat  :collab_end", t->comment.r, t->comment.g, t->comment.b);
    GROW(hr + 3);
    GP("\x1b[38;2;%u;%u;%um Ctrl+G to close", t->comment.r, t->comment.g, t->comment.b);
  }
  GP("\x1b[0m");
#undef GROW
#undef GP
  if (blen > 0)
    (void)write(STDOUT_FILENO, buf, (size_t)blen);
}

