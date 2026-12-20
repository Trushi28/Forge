#ifndef FORGE_SYNTAX_H
#define FORGE_SYNTAX_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef enum {
    SYNTAX_TOKEN_NORMAL,
    SYNTAX_TOKEN_KEYWORD,
    SYNTAX_TOKEN_TYPE,
    SYNTAX_TOKEN_STRING,
    SYNTAX_TOKEN_NUMBER,
    SYNTAX_TOKEN_COMMENT,
    SYNTAX_TOKEN_OPERATOR,
    SYNTAX_TOKEN_PREPROC,
    SYNTAX_TOKEN_FUNCTION,
    SYNTAX_TOKEN_CONSTANT
} SyntaxTokenKind;

/* Parse C source with tree-sitter when the optional C grammar is available.
   Returns false when Forge was built without that grammar or parsing fails. */
bool syntax_highlight_c(const char *source, size_t len, uint8_t *tokens);

/* Incremental, time-sliced C highlighting for the editor.

   Each buffer (by identity) keeps its parse tree between edits. When the text
   changes, the difference from the last parsed text becomes one tree-sitter
   edit, so a keystroke re-parses only what it touched. A first parse of a big
   file is cut into slices of `budget_us` microseconds; until it finishes the
   state is SYNTAX_PENDING and the caller keeps using the built-in tokenizer. */
typedef enum {
    SYNTAX_UNAVAILABLE,   /* no grammar, or the parse failed         */
    SYNTAX_PENDING,       /* parse running: call syntax_c_sync again   */
    SYNTAX_READY,         /* tree matches this revision               */
    SYNTAX_STALE          /* only from syntax_c_state: text is needed  */
} SyntaxStatus;

/* Cheap check: is there anything to do for this revision? */
SyntaxStatus syntax_c_state(uint64_t id, uint64_t revision);
/* Bring the tree to `revision`. `text` is only read when state was STALE
   (it may be NULL while PENDING). budget_us < 0 means no limit. */
SyntaxStatus syntax_c_sync(uint64_t id, uint64_t revision, const char *text,
                           size_t len, int budget_us);
/* Write token kinds for bytes [start, end) into tokens[start..end). Bytes the
   grammar does not classify are left untouched. Needs state READY. */
bool syntax_c_tokens(uint64_t id, size_t start, size_t end, uint8_t *tokens);

#endif
