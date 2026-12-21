#ifndef FORGE_SETUP_H
#define FORGE_SETUP_H

#include <stdbool.h>
#include <stddef.h>

typedef struct {
  char handle[64];
  char guild[128];
  char color[16];
  int port;
  /* Other `key = value` lines of an existing profile (announce_lan, for
     example), written back unchanged after the four keys above. */
  char keep[1024];
} SetupProfile;

/* forge --setup: interactive; returns the process exit code. */
int forge_setup(void);

/* The pieces, for tests. */
bool setup_valid_handle(const char *s);
bool setup_valid_guild(const char *s);
bool setup_valid_color(const char *s);
int setup_parse_port(const char *s);                 /* 0 if not 1024..65535 */
void setup_profile_path(char *out, size_t cap);
void setup_read_profile(const char *path, SetupProfile *p);
int setup_write_profile(const char *path, const SetupProfile *p);   /* 0 = ok */

#endif
