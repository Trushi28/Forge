#ifndef FORGE_LSPEDIT_H
#define FORGE_LSPEDIT_H

#include <stdbool.h>
#include <stddef.h>
#include "lsp.h"

/* Apply the edits of `we` whose uri equals `uri` to `text`.
   LSP positions are (line, UTF-16 column); a line past the end means the
   end of the text, a column past the line's end means its end. Edits are
   applied as one transaction: overlapping edits make the whole call fail.
   Returns a malloc'd result (*out_len set) or NULL with a reason in err. */
char *lspedit_apply(const char *text, size_t len, const LSPWorkspaceEdit *we,
                    const char *uri, size_t *out_len, char *err, size_t errcap);

/* Byte offset of an LSP position in `text` (clamped as above). */
size_t lspedit_offset(const char *text, size_t len, int line, int utf16_col);

#endif
