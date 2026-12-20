#ifndef FORGE_GUILDUI_H
#define FORGE_GUILDUI_H

#include "layout.h"
#include <stdbool.h>

void guild_chat_push(const char *from, const char *text, bool dm);
void guild_request_status(void);
void handle_guild_command(const char *cmd);   /* a ":word ..." typed in the palette */
void handle_net_message(const char *msg);     /* one message from forge-net */
void render_guild_panel(Rect rc);

#endif
