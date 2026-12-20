/* Parser regression test: huge completion reply (arena must not move) and \u escapes.
   Includes lsp.c directly to reach its static helpers. */
#include "../core/lsp.c"
#include <assert.h>

int main(void) {
    LSPClient c; memset(&c, 0, sizeof c); c.running = true;

    /* 1. ~200KB completion reply: used to realloc the arena under live pointers */
    size_t cap = 1 << 20; char *js = malloc(cap); size_t n = 0;
    n += snprintf(js + n, cap - n, "{\"jsonrpc\":\"2.0\",\"id\":7,\"result\":{\"items\":[");
    for (int i = 0; i < 3000; i++)
        n += snprintf(js + n, cap - n, "%s{\"label\":\"sym_%d\",\"kind\":3,\"detail\":\"int sym_%d(void)\"}", i ? "," : "", i, i);
    n += snprintf(js + n, cap - n, "]}}");
    c.pending[0].id = 7; c.pending[0].type = LSP_RESP_COMPLETION; c.pending_count = 1;
    handle_message(&c, js, (int)n);
    assert(c.completion_ready && c.completion_count == LSP_MAX_COMPLETIONS);
    assert(strcmp(c.completions[127].label, "sym_127") == 0 && c.completions[5].kind == 3);
    free(js);

    /* 2. \u escapes + surrogate pair in hover text */
    const char *h = "{\"id\":9,\"result\":{\"contents\":{\"kind\":\"plaintext\",\"value\":\"a\\u003cb\\n\\ud83d\\ude00 \\u00e9\"}}}";
    c.pending[0].id = 9; c.pending[0].type = LSP_RESP_HOVER; c.pending_count = 1;
    handle_message(&c, h, (int)strlen(h));
    assert(c.hover.valid && strcmp(c.hover.contents, "a<b\n\xF0\x9F\x98\x80 \xC3\xA9") == 0);

    /* 3. control chars are escaped on the way out */
    JsonWriter w; jw_init(&w); jw_string(&w, "x\x1b\b"); w.buf[w.len] = 0;
    assert(strcmp(w.buf, "\"x\\u001b\\u0008\",") == 0); jw_free(&w);
    /* Responses to the server go to stdin_fd: capture them in a pipe. */
    int out[2]; assert(pipe(out) == 0); c.stdin_fd = out[1]; c.initialized = true;
    fcntl(out[0], F_SETFL, O_NONBLOCK);
    char rd[8192];

    /* 4. rename: "changes" map and documentChanges (with a create op) */
    const char *rn = "{\"id\":11,\"result\":{\"changes\":{"
        "\"file:///a.c\":[{\"range\":{\"start\":{\"line\":0,\"character\":4},\"end\":{\"line\":0,\"character\":7}},\"newText\":\"bar\"}],"
        "\"file:///b.c\":[{\"range\":{\"start\":{\"line\":2,\"character\":0},\"end\":{\"line\":2,\"character\":3}},\"newText\":\"bar\"},"
                         "{\"range\":{\"start\":{\"line\":5,\"character\":1},\"end\":{\"line\":5,\"character\":4}},\"newText\":\"bar\"}]}}}";
    c.pending[0].id = 11; c.pending[0].type = LSP_RESP_RENAME; c.pending_count = 1;
    handle_message(&c, rn, (int)strlen(rn));
    assert(c.rename_ready && c.rename_edit.count == 3 && !c.rename_edit.unsupported);
    assert(c.rename_edit.edits[0].start_col == 4 && strcmp(c.rename_edit.edits[0].new_text, "bar") == 0);
    const char *files[4];
    assert(lsp_workspace_edit_files(&c.rename_edit, files, 4) == 2 && strcmp(files[1], "file:///b.c") == 0);
    const char *rn2 = "{\"id\":12,\"result\":{\"documentChanges\":["
        "{\"textDocument\":{\"uri\":\"file:///a.c\",\"version\":3},\"edits\":[{\"range\":{\"start\":{\"line\":1,\"character\":0},\"end\":{\"line\":1,\"character\":0}},\"newText\":\"x\\n\"}]},"
        "{\"kind\":\"create\",\"uri\":\"file:///new.c\"}]}}";
    c.pending[0].id = 12; c.pending[0].type = LSP_RESP_RENAME; c.pending_count = 1;
    handle_message(&c, rn2, (int)strlen(rn2));
    assert(c.rename_edit.count == 1 && c.rename_edit.unsupported);
    assert(strcmp(c.rename_edit.edits[0].new_text, "x\n") == 0);

    /* 5. rename error: surfaced, not ready */
    const char *re = "{\"id\":13,\"error\":{\"code\":-32803,\"message\":\"Cannot rename a keyword\"}}";
    c.pending[0].id = 13; c.pending[0].type = LSP_RESP_RENAME; c.pending_count = 1;
    c.rename_ready = false;
    handle_message(&c, re, (int)strlen(re));
    assert(c.error_ready && !c.rename_ready && strcmp(c.last_error, "Cannot rename a keyword") == 0);

    /* 6. formatting: TextEdit[] for the requested document */
    strcpy(c.format_uri, "file:///f.c");
    const char *fm = "{\"id\":14,\"result\":[{\"range\":{\"start\":{\"line\":0,\"character\":0},\"end\":{\"line\":0,\"character\":2}},\"newText\":\"\\t\"}]}";
    c.pending[0].id = 14; c.pending[0].type = LSP_RESP_FORMATTING; c.pending_count = 1;
    handle_message(&c, fm, (int)strlen(fm));
    assert(c.format_ready && c.format_edit.count == 1 && strcmp(c.format_edit.edits[0].uri, "file:///f.c") == 0);

    /* 7. signature help: offsets in UTF-16 (é is one unit, two bytes) and string labels */
    const char *sg = "{\"id\":15,\"result\":{\"signatures\":[{\"label\":\"f(int \\u00e9, char *b)\","
        "\"parameters\":[{\"label\":[2,7]},{\"label\":[9,16]}]}],\"activeSignature\":0,\"activeParameter\":1}}";
    c.pending[0].id = 15; c.pending[0].type = LSP_RESP_SIGNATURE; c.pending_count = 1;
    handle_message(&c, sg, (int)strlen(sg));
    assert(c.signature.valid);
    assert(strncmp(c.signature.label + c.signature.param_start, "char *b",
                   (size_t)(c.signature.param_end - c.signature.param_start)) == 0);
    const char *sg2 = "{\"id\":16,\"result\":{\"signatures\":[{\"label\":\"g(a, b)\",\"parameters\":[{\"label\":\"a\"},{\"label\":\"b\"}],\"activeParameter\":0}]}}";
    c.pending[0].id = 16; c.pending[0].type = LSP_RESP_SIGNATURE; c.pending_count = 1;
    handle_message(&c, sg2, (int)strlen(sg2));
    assert(c.signature.param_start == 2 && c.signature.param_end == 3);

    /* 8. code actions: Command, preferred CodeAction first, disabled dropped */
    const char *ca = "{\"id\":17,\"result\":["
        "{\"title\":\"Run tool\",\"command\":\"tool.run\",\"arguments\":[1,\"x\"]},"
        "{\"title\":\"Disabled\",\"disabled\":{\"reason\":\"no\"}},"
        "{\"title\":\"Add semicolon\",\"kind\":\"quickfix\",\"isPreferred\":true,\"edit\":{\"changes\":{\"file:///a.c\":"
          "[{\"range\":{\"start\":{\"line\":0,\"character\":9},\"end\":{\"line\":0,\"character\":9}},\"newText\":\";\"}]}}}]}";
    c.pending[0].id = 17; c.pending[0].type = LSP_RESP_CODE_ACTIONS; c.pending_count = 1;
    handle_message(&c, ca, (int)strlen(ca));
    assert(c.actions_ready && c.action_count == 2);
    assert(strcmp(c.actions[0].title, "Add semicolon") == 0 && c.actions[0].edit.count == 1);
    assert(c.actions[1].command_json && strstr(c.actions[1].command_json, "\"tool.run\""));
    lsp_execute_command(&c, c.actions[1].command_json);
    ssize_t got = read(out[0], rd, sizeof(rd) - 1); assert(got > 0); rd[got] = 0;
    assert(strstr(rd, "workspace/executeCommand") && strstr(rd, "\"arguments\":[1,\"x\"]") && !strstr(rd, "\"title\""));

    /* 9. document symbols: hierarchical and flat */
    const char *sy = "{\"id\":18,\"result\":[{\"name\":\"Point\",\"kind\":23,\"range\":{\"start\":{\"line\":0,\"character\":0},\"end\":{\"line\":3,\"character\":1}},"
        "\"selectionRange\":{\"start\":{\"line\":0,\"character\":7},\"end\":{\"line\":0,\"character\":12}},"
        "\"children\":[{\"name\":\"x\",\"kind\":8,\"selectionRange\":{\"start\":{\"line\":1,\"character\":6},\"end\":{\"line\":1,\"character\":7}}}]}]}";
    c.pending[0].id = 18; c.pending[0].type = LSP_RESP_SYMBOLS; c.pending_count = 1;
    handle_message(&c, sy, (int)strlen(sy));
    assert(c.symbols_ready && c.symbol_count == 2 && c.symbols[0].col == 7 && c.symbols[1].depth == 1 && c.symbols[1].line == 1);
    const char *sy2 = "{\"id\":19,\"result\":[{\"name\":\"main\",\"kind\":12,\"containerName\":\"app\",\"location\":{\"uri\":\"file:///a.c\","
        "\"range\":{\"start\":{\"line\":9,\"character\":4},\"end\":{\"line\":9,\"character\":8}}}}]}";
    c.pending[0].id = 19; c.pending[0].type = LSP_RESP_SYMBOLS; c.pending_count = 1;
    handle_message(&c, sy2, (int)strlen(sy2));
    assert(c.symbol_count == 1 && c.symbols[0].line == 9 && strcmp(c.symbols[0].detail, "app") == 0);

    /* 10. server requests: applyEdit is queued (string id echoed), configuration answered */
    const char *ae = "{\"jsonrpc\":\"2.0\",\"id\":\"srv-1\",\"method\":\"workspace/applyEdit\",\"params\":{\"label\":\"Fix\","
        "\"edit\":{\"changes\":{\"file:///a.c\":[{\"range\":{\"start\":{\"line\":0,\"character\":0},\"end\":{\"line\":0,\"character\":0}},\"newText\":\"//\"}]}}}}";
    handle_message(&c, ae, (int)strlen(ae));
    assert(c.apply_edit_ready && c.apply_edit.count == 1 && strcmp(c.apply_edit_label, "Fix") == 0);
    lsp_reply_apply_edit(&c, true, NULL);
    got = read(out[0], rd, sizeof(rd) - 1); assert(got > 0); rd[got] = 0;
    assert(strstr(rd, "\"id\":\"srv-1\"") && strstr(rd, "\"applied\":true") && !c.apply_edit_ready);
    const char *cf = "{\"jsonrpc\":\"2.0\",\"id\":5,\"method\":\"workspace/configuration\",\"params\":{\"items\":[{},{}]}}";
    int before = c.pending_count;
    handle_message(&c, cf, (int)strlen(cf));
    got = read(out[0], rd, sizeof(rd) - 1); assert(got > 0); rd[got] = 0;
    assert(strstr(rd, "\"id\":5") && strstr(rd, "[null,null]") && c.pending_count == before);
    const char *uk = "{\"id\":6,\"method\":\"custom/thing\",\"params\":{}}";
    handle_message(&c, uk, (int)strlen(uk));
    got = read(out[0], rd, sizeof(rd) - 1); assert(got > 0); rd[got] = 0;
    assert(strstr(rd, "-32601"));

    /* 11. diagnostics are stored per document, with the raw JSON */
    const char *d1 = "{\"method\":\"textDocument/publishDiagnostics\",\"params\":{\"uri\":\"file:///a.c\",\"diagnostics\":["
        "{\"range\":{\"start\":{\"line\":2,\"character\":1},\"end\":{\"line\":2,\"character\":4}},\"severity\":1,\"code\":\"E1\",\"message\":\"bad\"}]}}";
    const char *d2 = "{\"method\":\"textDocument/publishDiagnostics\",\"params\":{\"uri\":\"file:///b.c\",\"diagnostics\":[]}}";
    handle_message(&c, d1, (int)strlen(d1));
    handle_message(&c, d2, (int)strlen(d2));
    int dn = 0;
    const LSPDiagnostic *da = lsp_diagnostics_for(&c, "file:///a.c", &dn);
    assert(dn == 1 && da[0].start_line == 2 && strcmp(da[0].message, "bad") == 0);
    assert(c.diag_sets[0].raw[0] && strstr(c.diag_sets[0].raw[0], "\"code\":\"E1\""));
    lsp_diagnostics_for(&c, "file:///b.c", &dn); assert(dn == 0);
    lsp_request_code_actions(&c, "file:///a.c", 2, 0, 2, 5);
    got = read(out[0], rd, sizeof(rd) - 1); assert(got > 0); rd[got] = 0;
    assert(strstr(rd, "textDocument/codeAction") && strstr(rd, "\"code\":\"E1\""));

    /* 12. URIs decode; numbers that overflow or use exponents do not break parsing */
    char path[256];
    assert(lsp_uri_to_path("file:///tmp/a%20b/c%2B.c", path, sizeof path) && strcmp(path, "/tmp/a b/c+.c") == 0);
    assert(!lsp_uri_to_path("untitled:1", path, sizeof path));
    assert(!lsp_uri_to_path("file:///x%00y", path, sizeof path));
    const char *big = "{\"id\":99999999999999999999,\"result\":{\"x\":1e5,\"y\":-2.5E-3}}";
    handle_message(&c, big, (int)strlen(big));

    /* 13. rename request carries newName */
    lsp_request_rename(&c, "file:///a.c", 1, 2, "new_name");
    got = read(out[0], rd, sizeof(rd) - 1); assert(got > 0); rd[got] = 0;
    assert(strstr(rd, "\"newName\":\"new_name\"") && strstr(rd, "\"character\":2"));

    /* 14. workspace/symbol: the request carries the query; both reply shapes
          parse; a reply to an older query is dropped */
    const char *init = "{\"id\":1,\"result\":{\"capabilities\":{\"workspaceSymbolProvider\":{\"resolveProvider\":false}}}}";
    c.pending[0].id = 1; c.pending[0].type = LSP_RESP_INITIALIZE; c.pending_count = 1;
    handle_message(&c, init, (int)strlen(init));
    assert(c.caps.workspace_symbols);
    while (read(out[0], rd, sizeof(rd)) > 0) {}          /* the "initialized" notification */
    lsp_request_workspace_symbols(&c, "pars\"e");
    got = read(out[0], rd, sizeof(rd) - 1); assert(got > 0); rd[got] = 0;
    assert(strstr(rd, "workspace/symbol") && strstr(rd, "\"query\":\"pars\\\"e\""));
    int old_id = c.wsymbols_request;
    lsp_request_workspace_symbols(&c, "parse");
    while (read(out[0], rd, sizeof(rd)) > 0) {}
    char ws_reply[1024];
    snprintf(ws_reply, sizeof ws_reply, "{\"id\":%d,\"result\":[{\"name\":\"stale\",\"kind\":12,"
             "\"location\":{\"uri\":\"file:///old.c\"}}]}", old_id);
    handle_message(&c, ws_reply, (int)strlen(ws_reply));
    assert(!c.wsymbols_ready);
    snprintf(ws_reply, sizeof ws_reply, "{\"id\":%d,\"result\":["
             "{\"name\":\"parse_line\",\"kind\":12,\"containerName\":\"parser\",\"location\":{\"uri\":\"file:///src/p.c\","
             "\"range\":{\"start\":{\"line\":41,\"character\":4},\"end\":{\"line\":41,\"character\":14}}}},"
             "{\"name\":\"Parser\",\"kind\":23,\"location\":{\"uri\":\"file:///src/p.h\"}},"
             "{\"name\":\"\",\"kind\":12,\"location\":{\"uri\":\"file:///x.c\"}},"
             "{\"name\":\"no_location\",\"kind\":12}]}", c.wsymbols_request);
    handle_message(&c, ws_reply, (int)strlen(ws_reply));
    assert(c.wsymbols_ready && c.wsymbol_count == 2);
    assert(strcmp(c.wsymbols[0].name, "parse_line") == 0 && c.wsymbols[0].line == 41 &&
           c.wsymbols[0].col == 4 && strcmp(c.wsymbols[0].container, "parser") == 0);
    assert(strcmp(c.wsymbols[1].uri, "file:///src/p.h") == 0 && c.wsymbols[1].line == 0);

    lsp_client_free_results(&c);
    close(out[0]); close(out[1]);
    puts("lsp json ok"); return 0;
}
