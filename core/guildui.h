#ifndef FORGE_GUILDUI_H
#define FORGE_GUILDUI_H

#include "layout.h"
#include <stdbool.h>

void guild_chat_push(const char *from, const char *text, bool dm);
void guild_request_status(void);
void handle_guild_command(const char *cmd);   /* a ":word ..." typed in the palette */
void handle_net_message(const char *msg);     /* one message from forge-net */
void render_guild_panel(Rect rc);

/* Pings: send one (NULL or "all" = everyone), and the box shown on receipt. */
enum { PING_JUMP, PING_CHAT, PING_COLLAB, PING_DISMISS };
void guild_send_ping(const char *target);
void ping_render(void);
void ping_action(int which);
bool ping_handle_key(int key);           /* true if the key was used */
bool ping_click(int row, int col);       /* 1-based screen cell */
void ping_reply_submit(const char *text);

/* Away status and the shared-files list */
void guild_note_input(void);             /* every keypress */
void guild_idle_tick(void);              /* every loop pass while connected */
bool guild_panel_key(int key);           /* the Guild panel has focus */
bool guild_panel_click(int row);         /* a click on screen row `row` in the panel */
void guild_grab_selected(void);

#endif
