#ifndef FORGE_REGISTRY_H
#define FORGE_REGISTRY_H

#include <stdbool.h>

typedef struct {
  char name[64];
  char repo[256];          /* https URL */
  char description[200];
  char permissions[96];    /* as written in the list; empty for GitHub results */
  bool listed;             /* from the curated list, not only from GitHub */
} RegistryEntry;

/* Rows of the curated list: | name | repo | description | permissions | */
int registry_parse(const char *text, RegistryEntry *out, int max);
/* A GitHub repository search reply ("items"). */
int registry_parse_github(const char *json, RegistryEntry *out, int max);
bool registry_matches(const RegistryEntry *e, const char *term);

/* forge plugin search <term> [--offline]; argv starts after "search". */
int registry_search_cli(int argc, char **argv);

#endif
