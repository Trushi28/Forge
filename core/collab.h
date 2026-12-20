#ifndef FORGE_COLLAB_H
#define FORGE_COLLAB_H

#include "render.h"
#include <stdbool.h>

/* Session start, end and who is in it */
void collab_begin(int session_id, const char *peer);
void collab_reset(const char *why);   /* forget the session (no message to the daemon) */
void collab_end(const char *why);     /* tell the daemon, then reset */
struct CollabPerson *collab_person(const char *name, bool add);
void collab_set_roster(const char *msg);
void copy_collab_cursors(RenderState *r);
void collab_send_cursor(void);
bool collab_parse_color(const char *s, unsigned char rgb[3]);

/* The numbered edit link */
void send_collab_op(int pos, bool is_insert, const char *text, int len);
void collab_link_clear(void);
bool collab_pending(void);
void collab_report_seen(void);
void collab_apply_remote(int pos, bool is_insert, int text_len, const char *text,
                         const char *origin);
void collab_flush_held(void);

#endif
