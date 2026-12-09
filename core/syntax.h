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

#endif
