#ifndef FORGE_NETJSON_H
#define FORGE_NETJSON_H

#include <stdbool.h>
#include <stddef.h>

/* A growing string for building a message. */
typedef struct { char *p; size_t len, cap; } Str;

bool json_get_string(const char *json, const char *key, char *out, size_t out_sz);
bool json_get_bool(const char *json, const char *key, bool *out);
bool json_get_int(const char *json, const char *key, int *out);
bool json_get_i64(const char *json, const char *key, long long *out);

bool str_put(Str *s, const char *d, size_t n);
bool str_put_esc(Str *s, const char *d);   /* JSON-escaped */

/* The next {...} object in a JSON array starting at p; sets *end to its '}'. */
const char *json_next_object(const char *p, const char **end);
/* The array value of "key" in msg, positioned just after '['. */
const char *json_array_start(const char *msg, const char *key);

#endif
