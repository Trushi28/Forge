#ifndef FORGE_CLIPBOARD_H
#define FORGE_CLIPBOARD_H

#include <stdbool.h>
#include <stddef.h>

#define CLIPBOARD_MAX_BYTES (8u * 1024u * 1024u)

/* Read/write the system clipboard using wl-clipboard, xclip, or xsel. */
bool clipboard_read(char **out, size_t *out_len);
bool clipboard_write(const char *text, size_t len);

/* Normalize terminal clipboard line endings and reject embedded NUL bytes. */
bool clipboard_normalize(const char *input, size_t input_len,
                         char **out, size_t *out_len);

#endif
