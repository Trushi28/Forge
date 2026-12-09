#include "syntax.h"

#ifdef HAS_TREE_SITTER_C
#include <tree_sitter/api.h>
#include <tree_sitter/tree-sitter-c.h>
#include <string.h>

static const char *const c_highlight_query =
    "(comment) @comment\n"
    "(string_literal) @string\n"
    "(system_lib_string) @string\n"
    "(char_literal) @string\n"
    "(number_literal) @number\n"
    "(primitive_type) @type\n"
    "(type_identifier) @type\n"
    "(preproc_include) @preproc\n"
    "(preproc_def) @preproc\n"
    "(call_expression function: (identifier) @function)\n"
    "(function_declarator declarator: (identifier) @function)\n";

static uint8_t token_kind(const char *name, uint32_t len) {
    if (len == 7 && memcmp(name, "comment", 7) == 0)
        return SYNTAX_TOKEN_COMMENT;
    if (len == 6 && memcmp(name, "string", 6) == 0)
        return SYNTAX_TOKEN_STRING;
    if (len == 6 && memcmp(name, "number", 6) == 0)
        return SYNTAX_TOKEN_NUMBER;
    if (len == 4 && memcmp(name, "type", 4) == 0)
        return SYNTAX_TOKEN_TYPE;
    if (len == 6 && memcmp(name, "preproc", 6) == 0)
        return SYNTAX_TOKEN_PREPROC;
    if (len == 8 && memcmp(name, "function", 8) == 0)
        return SYNTAX_TOKEN_FUNCTION;
    return SYNTAX_TOKEN_NORMAL;
}

bool syntax_highlight_c(const char *source, size_t len, uint8_t *tokens) {
    if ((!source && len) || (!tokens && len) || len > UINT32_MAX)
        return false;
    if (len) memset(tokens, SYNTAX_TOKEN_NORMAL, len);
    if (!len) return true;

    TSParser *parser = ts_parser_new();
    if (!parser) return false;
    if (!ts_parser_set_language(parser, tree_sitter_c())) {
        ts_parser_delete(parser);
        return false;
    }

    TSTree *tree = ts_parser_parse_string(parser, NULL, source, (uint32_t)len);
    if (!tree) {
        ts_parser_delete(parser);
        return false;
    }

    uint32_t error_offset = 0;
    TSQueryError error_type = TSQueryErrorNone;
    TSQuery *query = ts_query_new(tree_sitter_c(), c_highlight_query,
                                  (uint32_t)strlen(c_highlight_query),
                                  &error_offset, &error_type);
    if (!query) {
        (void)error_offset;
        (void)error_type;
        ts_tree_delete(tree);
        ts_parser_delete(parser);
        return false;
    }

    TSQueryCursor *cursor = ts_query_cursor_new();
    if (!cursor) {
        ts_query_delete(query);
        ts_tree_delete(tree);
        ts_parser_delete(parser);
        return false;
    }
    ts_query_cursor_exec(cursor, query, ts_tree_root_node(tree));
    TSQueryMatch match;
    while (ts_query_cursor_next_match(cursor, &match)) {
        for (uint32_t i = 0; i < match.capture_count; i++) {
            TSQueryCapture capture = match.captures[i];
            uint32_t name_len = 0;
            const char *name = ts_query_capture_name_for_id(
                query, capture.index, &name_len);
            uint8_t kind = token_kind(name, name_len);
            uint32_t start = ts_node_start_byte(capture.node);
            uint32_t end = ts_node_end_byte(capture.node);
            if (kind != SYNTAX_TOKEN_NORMAL && end <= len && start <= end)
                memset(tokens + start, kind, end - start);
        }
    }

    ts_query_cursor_delete(cursor);
    ts_query_delete(query);
    ts_tree_delete(tree);
    ts_parser_delete(parser);
    return true;
}

#else
bool syntax_highlight_c(const char *source, size_t len, uint8_t *tokens) {
    (void)source;
    (void)len;
    (void)tokens;
    return false;
}
#endif
