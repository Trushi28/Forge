/*
 * test_main.c — Forge C core test suite
 *
 * Lightweight test harness for the C editor core:
 *   - Buffer (piece table) tests
 *   - Undo/Redo tests
 *   - Arena allocator tests
 *
 * Build & run:  make test
 */

#include "../core/buffer.h"
#include "../core/clipboard.h"
#include "../core/undo.h"
#include "../core/arena.h"
#include "../core/forgescript.h"
#include "../core/plugin.h"
#include "../core/render.h"
#include "../core/lsp.h"
#include "../core/utf8.h"
#include "../core/config.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>
#include <sys/stat.h>
#include <unistd.h>

/* ═══════════════════════════════════════════════════════════════
   Test harness
   ═══════════════════════════════════════════════════════════════ */

static int tests_run    = 0;
static int tests_passed = 0;
static int tests_failed = 0;
static int tests_skipped = 0;

static void write_temp_file(const char *path, const char *content);

#define ANSI_GREEN  "\033[32m"
#define ANSI_RED    "\033[31m"
#define ANSI_RESET  "\033[0m"
#define ANSI_BOLD   "\033[1m"

#define RUN_TEST(fn) do { \
    tests_run++; \
    printf("  %-50s ", #fn); \
    fflush(stdout); \
    int _failed_before = tests_failed; \
    int _skipped_before = tests_skipped; \
    fn(); \
    if (tests_skipped != _skipped_before) { } \
    else if (tests_failed == _failed_before) { tests_passed++; printf(ANSI_GREEN "PASS" ANSI_RESET "\n"); } \
} while(0)

/* If a test fails via ASSERT, longjmp would be complex in C.
   We just use assert() which aborts on failure. The test output
   up to that point shows which test failed.
   For non-fatal checks: */
#define CHECK(cond, msg) do { \
    if (!(cond)) { \
        printf(ANSI_RED "FAIL" ANSI_RESET " — %s\n", msg); \
        tests_failed++; \
        return; \
    } \
} while(0)

#define ASSERT_EQ_INT(a, b) do { \
    long _a = (long)(a), _b = (long)(b); \
    if (_a != _b) { \
        printf(ANSI_RED "FAIL" ANSI_RESET \
               " — expected %ld, got %ld (%s:%d)\n", \
               _b, _a, __FILE__, __LINE__); \
        tests_failed++; return; \
    } \
} while(0)

#define ASSERT_EQ_STR(a, b) do { \
    const char *_a = (a), *_b = (b); \
    if (!_a || !_b || strcmp(_a, _b) != 0) { \
        printf(ANSI_RED "FAIL" ANSI_RESET \
               " — expected \"%s\", got \"%s\" (%s:%d)\n", \
               _b ? _b : "(null)", _a ? _a : "(null)", \
               __FILE__, __LINE__); \
        tests_failed++; return; \
    } \
} while(0)

#define ASSERT_NOT_NULL(ptr) do { \
    if ((ptr) == NULL) { \
        printf(ANSI_RED "FAIL" ANSI_RESET \
               " — unexpected NULL (%s:%d)\n", __FILE__, __LINE__); \
        tests_failed++; return; \
    } \
} while(0)

/* ═══════════════════════════════════════════════════════════════
   Buffer tests
   ═══════════════════════════════════════════════════════════════ */

static void test_buffer_new_empty(void) {
    Buffer *b = buffer_new("", 0);
    ASSERT_NOT_NULL(b);
    ASSERT_EQ_INT(buffer_total_len(b), 0);
    ASSERT_EQ_INT(buffer_line_count(b), 1); /* empty buffer = 1 line */
    buffer_free(b);
}

static void test_buffer_identity_and_revision(void) {
    Buffer *first = buffer_new("a", 1);
    Buffer *second = buffer_new("b", 1);
    CHECK(first && second, "buffers should allocate");
    if (!first || !second) {
        buffer_free(first);
        buffer_free(second);
        return;
    }
    CHECK(first->identity != second->identity,
          "buffer allocations need unique syntax cache identities");
    uint64_t revision = first->revision;
    buffer_insert(first, 1, "b", 1);
    CHECK(first->revision != revision,
          "insert should invalidate cached syntax tokens");
    revision = first->revision;
    buffer_delete(first, 0, 1);
    CHECK(first->revision != revision,
          "delete should invalidate cached syntax tokens");
    buffer_free(first);
    buffer_free(second);
}

static void test_buffer_new_with_content(void) {
    const char *text = "Hello, world!";
    Buffer *b = buffer_new(text, strlen(text));
    ASSERT_NOT_NULL(b);
    char *got = buffer_get_text(b);
    ASSERT_EQ_STR(got, text);
    ASSERT_EQ_INT(buffer_total_len(b), 13);
    free(got);
    buffer_free(b);
}

static void test_buffer_insert_beginning(void) {
    Buffer *b = buffer_new("world", 5);
    buffer_insert(b, 0, "Hello, ", 7);
    char *got = buffer_get_text(b);
    ASSERT_EQ_STR(got, "Hello, world");
    ASSERT_EQ_INT(buffer_total_len(b), 12);
    free(got);
    buffer_free(b);
}

static void test_buffer_insert_end(void) {
    Buffer *b = buffer_new("Hello", 5);
    buffer_insert(b, 5, ", world", 7);
    char *got = buffer_get_text(b);
    ASSERT_EQ_STR(got, "Hello, world");
    free(got);
    buffer_free(b);
}

static void test_buffer_insert_middle(void) {
    Buffer *b = buffer_new("Helo", 4);
    buffer_insert(b, 3, "l", 1);
    char *got = buffer_get_text(b);
    ASSERT_EQ_STR(got, "Hello");
    free(got);
    buffer_free(b);
}

static void test_buffer_delete_beginning(void) {
    Buffer *b = buffer_new("Hello, world", 12);
    buffer_delete(b, 0, 7);
    char *got = buffer_get_text(b);
    ASSERT_EQ_STR(got, "world");
    free(got);
    buffer_free(b);
}

static void test_buffer_delete_end(void) {
    Buffer *b = buffer_new("Hello, world", 12);
    buffer_delete(b, 5, 7);
    char *got = buffer_get_text(b);
    ASSERT_EQ_STR(got, "Hello");
    free(got);
    buffer_free(b);
}

static void test_buffer_delete_middle(void) {
    Buffer *b = buffer_new("Helllo", 6);
    buffer_delete(b, 2, 1);
    char *got = buffer_get_text(b);
    ASSERT_EQ_STR(got, "Hello");
    free(got);
    buffer_free(b);
}

static void test_buffer_line_count_single(void) {
    Buffer *b = buffer_new("no newlines here", 16);
    ASSERT_EQ_INT(buffer_line_count(b), 1);
    buffer_free(b);
}

static void test_buffer_line_count_multi(void) {
    const char *text = "line1\nline2\nline3\n";
    Buffer *b = buffer_new(text, strlen(text));
    /* 3 lines of content + trailing newline = 4 lines */
    size_t lc = buffer_line_count(b);
    CHECK(lc >= 3, "expected at least 3 lines");
    buffer_free(b);
}

static void test_buffer_get_line(void) {
    const char *text = "alpha\nbeta\ngamma";
    Buffer *b = buffer_new(text, strlen(text));
    char *l0 = buffer_get_line(b, 0);
    char *l1 = buffer_get_line(b, 1);
    char *l2 = buffer_get_line(b, 2);
    ASSERT_NOT_NULL(l0);
    ASSERT_NOT_NULL(l1);
    ASSERT_NOT_NULL(l2);
    ASSERT_EQ_STR(l0, "alpha");
    ASSERT_EQ_STR(l1, "beta");
    ASSERT_EQ_STR(l2, "gamma");
    free(l0); free(l1); free(l2);
    buffer_free(b);
}

static void test_buffer_get_offset(void) {
    const char *text = "abc\ndef\nghi";
    Buffer *b = buffer_new(text, strlen(text));
    /* line 0, col 0 → offset 0 */
    ASSERT_EQ_INT(buffer_get_offset(b, 0, 0), 0);
    /* line 1, col 0 → offset 4 (after "abc\n") */
    ASSERT_EQ_INT(buffer_get_offset(b, 0, 1), 4);
    /* line 2, col 2 → offset 10 (after "abc\ndef\n" + "gh") */
    ASSERT_EQ_INT(buffer_get_offset(b, 2, 2), 10);
    buffer_free(b);
}

static void test_buffer_tree_line_index_and_range(void) {
    const char *text = "one\ntwo\nthree\n";
    Buffer *b = buffer_new(text, strlen(text));
    ASSERT_EQ_INT(buffer_line_count(b), 4);
    ASSERT_EQ_INT(buffer_line_to_offset(b, 0), 0);
    ASSERT_EQ_INT(buffer_line_to_offset(b, 1), 4);
    ASSERT_EQ_INT(buffer_line_to_offset(b, 3), 14);
    ASSERT_EQ_INT(buffer_offset_to_line(b, 0), 0);
    ASSERT_EQ_INT(buffer_offset_to_line(b, 4), 1);
    ASSERT_EQ_INT(buffer_offset_to_line(b, strlen(text)), 3);

    buffer_insert(b, 4, "X\n", 2);
    ASSERT_EQ_INT(buffer_line_count(b), 5);
    buffer_delete(b, 4, 2); /* leaves a zero-length piece in the tree */
    ASSERT_EQ_INT(buffer_line_count(b), 4);
    ASSERT_EQ_INT(buffer_line_to_offset(b, 2), 8);
    ASSERT_EQ_INT(buffer_offset_to_line(b, 8), 2);

    char slice[6] = {0};
    ASSERT_EQ_INT(buffer_read_range(b, 3, slice, 5), 5);
    ASSERT_EQ_STR(slice, "\ntwo\n");
    char *line = buffer_get_line(b, 2);
    ASSERT_NOT_NULL(line);
    ASSERT_EQ_STR(line, "three");
    free(line);
    buffer_free(b);
}

static void test_lsp_uri_escapes_path_bytes(void) {
    char uri[256];
    lsp_path_to_uri("/tmp/Forge files/a#b%.c", uri, sizeof(uri));
    ASSERT_EQ_STR(uri, "file:///tmp/Forge%20files/a%23b%25.c");
}

static void test_lsp_did_change_keeps_document_identity(void) {
    int fds[2];
    ASSERT_EQ_INT(pipe(fds), 0);
    LSPClient client = {0};
    client.running = true;
    client.stdin_fd = fds[1];
    lsp_send_did_change(&client, "file:///tmp/old.c", "int old_value = 2;\n");
    close(fds[1]);
    char frame[4096];
    size_t total = 0;
    ssize_t got;
    while (total < sizeof(frame) - 1 &&
           (got = read(fds[0], frame + total, sizeof(frame) - 1 - total)) > 0)
        total += (size_t)got;
    close(fds[0]);
    ASSERT_NOT_NULL(total > 0 ? frame : NULL);
    frame[total] = '\0';
    CHECK(strstr(frame, "textDocument/didChange") != NULL,
          "didChange notification should be emitted");
    CHECK(strstr(frame, "file:///tmp/old.c") != NULL,
          "pending change must retain the old document URI");
    CHECK(strstr(frame, "int old_value = 2;\\n") != NULL,
          "didChange must include the pending buffer text");
}

static void test_utf8_decode_and_display_columns(void) {
    const char text[] = "A界e\xCC\x81🙂Z";
    size_t len = sizeof(text) - 1;
    uint32_t cp = 0;
    ASSERT_EQ_INT(utf8_decode(text + 1, len - 1, &cp), 3);
    ASSERT_EQ_INT(cp, 0x754c);
    ASSERT_EQ_INT(utf8_display_width(text, len), 7);
    ASSERT_EQ_INT(utf8_display_col(text, len, 4), 3);
    ASSERT_EQ_INT(utf8_byte_col(text, len, 3), 4);
    ASSERT_EQ_INT(utf8_utf16_col(text, len, 11), 6);
    ASSERT_EQ_INT(utf8_byte_from_utf16_col(text, len, 6), 11);
    ASSERT_EQ_INT(utf8_byte_from_utf16_col(text, len, 5), 7);
    ASSERT_EQ_INT(utf8_prev(text, len, 4), 1);
    ASSERT_EQ_INT(utf8_next(text, len, 1), 4);
    char encoded[4];
    size_t n = utf8_encode(0x1f642, encoded);
    ASSERT_EQ_INT(n, 4);
    ASSERT_EQ_INT(utf8_decode(encoded, n, &cp), n);
    ASSERT_EQ_INT(cp, 0x1f642);
    const char invalid[] = "\xf0\x80\x80\x80";
    ASSERT_EQ_INT(utf8_decode(invalid, sizeof(invalid) - 1, &cp), 1);
    ASSERT_EQ_INT(cp, 0xfffd);
}

static void test_utf8_grapheme_navigation_and_width(void) {
    const char combining[] = "e\xcc\x81x";
    size_t combining_len = sizeof(combining) - 1;
    ASSERT_EQ_INT(utf8_grapheme_next(combining, combining_len, 0), 3);
    ASSERT_EQ_INT(utf8_grapheme_prev(combining, combining_len, 3), 0);
    ASSERT_EQ_INT(utf8_display_width(combining, combining_len), 2);

    const char emoji_zwj[] = "\xf0\x9f\x91\xa9\xe2\x80\x8d\xf0\x9f\x92\xbb";
    size_t emoji_len = sizeof(emoji_zwj) - 1;
    ASSERT_EQ_INT(utf8_grapheme_next(emoji_zwj, emoji_len, 0), emoji_len);
    ASSERT_EQ_INT(utf8_grapheme_prev(emoji_zwj, emoji_len, emoji_len), 0);
    ASSERT_EQ_INT(utf8_grapheme_width(emoji_zwj, emoji_len, 0), 2);

    const char flag[] = "\xf0\x9f\x87\xba\xf0\x9f\x87\xb8";
    size_t flag_len = sizeof(flag) - 1;
    ASSERT_EQ_INT(utf8_grapheme_next(flag, flag_len, 0), flag_len);
    ASSERT_EQ_INT(utf8_grapheme_width(flag, flag_len, 0), 2);

    const char unicode_word[] = "na\xc3\xafve\xe3\x81\x82!";
    size_t word_len = sizeof(unicode_word) - 1;
    CHECK(utf8_is_word_at(unicode_word, word_len, 2),
          "letters outside ASCII should count as word characters");
    CHECK(utf8_is_word_at(unicode_word, word_len, 6),
          "CJK letters should count as word characters");
    CHECK(!utf8_is_word_at(unicode_word, word_len, word_len - 1),
          "punctuation should be a word boundary");
}

static void test_clipboard_normalizes_line_endings(void) {
    const char input[] = "one\r\ntwo\rthree\n";
    char *normalized = NULL;
    size_t len = 0;
    bool ok = clipboard_normalize(input, sizeof(input) - 1, &normalized, &len);
    CHECK(ok, "clipboard text should normalize");
    ASSERT_EQ_STR(normalized, "one\ntwo\nthree\n");
    ASSERT_EQ_INT(len, strlen("one\ntwo\nthree\n"));
    free(normalized);

    const char binary[] = {'a', '\0', 'b'};
    CHECK(!clipboard_normalize(binary, sizeof(binary), &normalized, &len),
          "clipboard text with NUL bytes must be rejected");
}

static void test_optional_tree_sitter_c_highlights(void) {
    const char source[] = "int add(int lhs, int rhs) { /* note */ return lhs + rhs; }\n"
                          "int main(void) { const char *s = \"ok\"; return add(1, 2); }\n";
    uint8_t *tokens = calloc(sizeof(source), sizeof(*tokens));
    CHECK(tokens != NULL, "syntax token buffer should allocate");
    if (!tokens) return;
#ifdef HAS_TREE_SITTER_C
    CHECK(syntax_highlight_c(source, sizeof(source) - 1, tokens),
          "tree-sitter should parse C source");
    const char *comment = strstr(source, "/* note */");
    const char *literal = strstr(source, "\"ok\"");
    const char *function = strstr(source, "add(");
    CHECK(comment && tokens[comment - source] == SYNTAX_TOKEN_COMMENT,
          "C comment should be captured by the grammar");
    CHECK(literal && tokens[literal - source] == SYNTAX_TOKEN_STRING,
          "C string should be captured by the grammar");
    CHECK(function && tokens[function - source] == SYNTAX_TOKEN_FUNCTION,
          "C function declarator should be captured by the grammar");
#else
    CHECK(!syntax_highlight_c(source, sizeof(source) - 1, tokens),
          "tree-sitter support should remain optional");
#endif
    free(tokens);
}

static void test_config_bottombar_visibility_is_independent(void) {
    const char *path = "/tmp/test_forge_layout.toml";
    write_temp_file(path, "[ui]\nsplit_ratio = 62\n[ui.slots.bottombar]\nvisible = false\n");
    ForgeConfig cfg;
    config_default(&cfg);
    CHECK(!cfg.modal_editing, "modal editing should stay opt-in");
    CHECK(cfg.git_timeline, "git timeline defaults should be enabled");
    CHECK(config_load(&cfg, path) == 0, "layout config should load");
    int bottom = layout_slot_index(cfg.slots, cfg.slot_count, "bottom");
    CHECK(bottom >= 0 && !cfg.slots[bottom].visible, "bottom bar visibility should be configurable");
    ASSERT_EQ_INT(cfg.split_ratio, 62);
    CHECK(cfg.git_timeline, "bottom bar visibility must not overwrite git settings");
    remove(path);

    write_temp_file(path, "[ui]\nsplit_ratio = 90\n");
    config_default(&cfg);
    CHECK(config_load(&cfg, path) == 0, "split ratio config should load");
    ASSERT_EQ_INT(cfg.split_ratio, 75);
    remove(path);

    /* Legacy slot names and widget ids still work, and a legacy widget
       list adds to the slot instead of dropping the search panels. */
    write_temp_file(path, "[ui.slots.bottombar]\nwidgets = [\"git_timeline\"]\n"
                          "[ui.slots.right_panel]\nwidth = 40\nwidgets = [\"guild_panel\"]\n"
                          "[ui.slots.files]\nside = \"right\"\nwidgets = [\"explorer\"]\n");
    config_default(&cfg);
    CHECK(config_load(&cfg, path) == 0, "legacy slots load");
    bottom = layout_slot_index(cfg.slots, cfg.slot_count, "bottom");
    int right = layout_slot_index(cfg.slots, cfg.slot_count, "right");
    int files = layout_slot_index(cfg.slots, cfg.slot_count, "files");
    CHECK(bottom >= 0 && right >= 0 && files >= 0, "slots exist");
    ASSERT_EQ_INT(layout_slot_of(cfg.slots, cfg.slot_count, "timeline"), bottom);
    ASSERT_EQ_INT(layout_slot_of(cfg.slots, cfg.slot_count, "results"), bottom);
    ASSERT_EQ_INT(layout_slot_of(cfg.slots, cfg.slot_count, "guild"), right);
    ASSERT_EQ_INT(cfg.slots[right].size, 40);
    ASSERT_EQ_INT(layout_slot_of(cfg.slots, cfg.slot_count, "explorer"), files); /* moved */
    CHECK(cfg.slots[files].side == DOCK_RIGHT, "custom slot side");
    remove(path);

    write_temp_file(path, "[ui]\nlayout = \"minimal\"\n");
    config_default(&cfg);
    CHECK(config_load(&cfg, path) == 0, "preset loads");
    ASSERT_EQ_INT(cfg.slot_count, 1);
    ASSERT_EQ_INT(layout_slot_of(cfg.slots, cfg.slot_count, "tabs"), -1);
    remove(path);

    write_temp_file(path, "[editor]\nmodal = true\n");
    config_default(&cfg);
    CHECK(config_load(&cfg, path) == 0, "modal config should load");
    CHECK(cfg.modal_editing, "modal setting should be configurable");
    remove(path);
}

static char worker_insert_result[1025];

static void capture_worker_insert(const char *text, size_t len) {
    if (len >= sizeof(worker_insert_result)) return;
    memcpy(worker_insert_result, text, len);
    worker_insert_result[len] = '\0';
}

static void test_plugin_worker_event_and_notify(void) {
    if (!plugin_worker_sandbox_available()) {
        puts("SKIP — Bubblewrap namespaces are unavailable in this environment");
        tests_skipped++;
        return;
    }
    char dir[] = "/tmp/forge-worker-test-XXXXXX";
    ASSERT_NOT_NULL(mkdtemp(dir));
    const char *old_xdg_value = getenv("XDG_CONFIG_HOME");
    char *old_xdg = old_xdg_value ? strdup(old_xdg_value) : NULL;
    bool had_old_xdg = old_xdg_value != NULL;
    ASSERT_EQ_INT(setenv("XDG_CONFIG_HOME", dir, 1), 0);
    char source[256], plugin_dir[512], plugin_path[768];
    snprintf(source, sizeof(source), "%s/echo.c", dir);
    FILE *source_file = fopen(source, "w");
    ASSERT_NOT_NULL(source_file);
    fputs("#include <stdio.h>\n#include <string.h>\n"
          "int main(void) { char event[4096];\n"
          "while (fgets(event, sizeof event, stdin)) {\n"
          "if (strstr(event, \"\\\"event\\\":\\\"save\\\"\")) {\n"
          "puts(\"{\\\"protocol\\\":2,\\\"action\\\":\\\"insert\\\",\\\"text\\\":\\\"inserted\\\\u754c\\\"}\");\n"
          "puts(\"{\\\"protocol\\\":2,\\\"action\\\":\\\"notify\\\",\\\"message\\\":\\\"worker alive\\\"}\");\n"
          "fflush(stdout); } } return 0; }\n", source_file);
    fclose(source_file);

    PluginHost host;
    RenderState render = {0};
    EditorContext context = {0};
    context.render = &render;
    context.worker_insert = capture_worker_insert;
    worker_insert_result[0] = '\0';
    plugin_host_init(&host);
    plugin_set_editor_context(&context);
    char *build_args[] = {"plugin", "build", source};
    ASSERT_EQ_INT(plugin_cli(3, build_args), 0);
    snprintf(plugin_dir, sizeof(plugin_dir), "%s/forge/plugins", dir);
    snprintf(plugin_path, sizeof(plugin_path), "%s/echo.forge-plugin", plugin_dir);
    ASSERT_EQ_INT(plugin_workers_load_dir(&host, plugin_dir), 1);
    plugin_on_save(&host, "/tmp/unicode-界.c");
    for (int i = 0; i < 100 && strcmp(render.status_msg, "worker alive") != 0; i++) {
        usleep(1000);
        plugin_workers_poll(&host);
    }
    ASSERT_EQ_STR(render.status_msg, "worker alive");
    ASSERT_EQ_STR(worker_insert_result, "inserted界");

    plugin_host_free(&host);
    plugin_set_editor_context(NULL);
    unlink(plugin_path);
    rmdir(plugin_dir);
    char forge_dir[512];
    snprintf(forge_dir, sizeof(forge_dir), "%s/forge", dir);
    rmdir(forge_dir);
    unlink(source);
    rmdir(dir);
    if (had_old_xdg) {
        setenv("XDG_CONFIG_HOME", old_xdg, 1);
        free(old_xdg);
    } else {
        unsetenv("XDG_CONFIG_HOME");
    }
}

static void test_buffer_total_len(void) {
    Buffer *b = buffer_new("12345", 5);
    ASSERT_EQ_INT(buffer_total_len(b), 5);
    buffer_insert(b, 5, "67890", 5);
    ASSERT_EQ_INT(buffer_total_len(b), 10);
    buffer_delete(b, 0, 3);
    ASSERT_EQ_INT(buffer_total_len(b), 7);
    buffer_free(b);
}

static void test_buffer_large_insert(void) {
    /* Stress test: 1000 single-char inserts */
    Buffer *b = buffer_new("", 0);
    for (int i = 0; i < 1000; i++) {
        buffer_insert(b, (size_t)i, "x", 1);
    }
    ASSERT_EQ_INT(buffer_total_len(b), 1000);
    char *got = buffer_get_text(b);
    ASSERT_NOT_NULL(got);
    /* All chars should be 'x' */
    CHECK(got[0] == 'x' && got[999] == 'x', "stress content mismatch");
    free(got);
    buffer_free(b);
}

static void test_buffer_empty_operations(void) {
    Buffer *b = buffer_new("", 0);
    /* Delete from empty buffer (should not crash) */
    buffer_delete(b, 0, 0);
    ASSERT_EQ_INT(buffer_total_len(b), 0);
    /* Insert empty string */
    buffer_insert(b, 0, "", 0);
    ASSERT_EQ_INT(buffer_total_len(b), 0);
    buffer_free(b);
}

static void test_buffer_multiline_insert(void) {
    Buffer *b = buffer_new("", 0);
    buffer_insert(b, 0, "a\nb\nc", 5);
    ASSERT_EQ_INT(buffer_line_count(b), 3);
    char *got = buffer_get_text(b);
    ASSERT_EQ_STR(got, "a\nb\nc");
    free(got);
    buffer_free(b);
}

static void test_buffer_save_roundtrip(void) {
    const char *text = "Hello\nWorld\n";
    Buffer *b = buffer_new(text, strlen(text));
    const char *path = "/tmp/forge_test_buffer.tmp";
    int rc = buffer_save(b, path);
    ASSERT_EQ_INT(rc, 0);

    /* Read back */
    FILE *f = fopen(path, "r");
    ASSERT_NOT_NULL(f);
    char buf[256] = {0};
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    buf[n] = '\0';
    ASSERT_EQ_STR(buf, text);

    remove(path);
    buffer_free(b);
}

/* ═══════════════════════════════════════════════════════════════
   Undo tests
   ═══════════════════════════════════════════════════════════════ */

static void test_undo_insert_then_undo(void) {
    UndoStack u;
    undo_init(&u);
    undo_record(&u, UNDO_INSERT, 0, "hello", 5, 0, 0);
    CHECK(undo_can_undo(&u), "should be able to undo");
    UndoEntry *e = undo_pop(&u);
    ASSERT_NOT_NULL(e);
    ASSERT_EQ_INT(e->type, UNDO_INSERT);
    ASSERT_EQ_INT(e->len, 5);
    undo_free(&u);
}

static void test_undo_delete_then_undo(void) {
    UndoStack u;
    undo_init(&u);
    undo_record(&u, UNDO_DELETE, 5, "world", 5, 5, 0);
    UndoEntry *e = undo_pop(&u);
    ASSERT_NOT_NULL(e);
    ASSERT_EQ_INT(e->type, UNDO_DELETE);
    ASSERT_EQ_INT(e->pos, 5);
    undo_free(&u);
}

static void test_undo_redo(void) {
    UndoStack u;
    undo_init(&u);
    undo_record(&u, UNDO_INSERT, 0, "abc", 3, 0, 0);
    undo_pop(&u);
    CHECK(undo_can_redo(&u), "should be able to redo");
    UndoEntry *e = undo_redo(&u);
    ASSERT_NOT_NULL(e);
    ASSERT_EQ_INT(e->type, UNDO_INSERT);
    CHECK(!undo_can_redo(&u), "should not redo after redo");
    undo_free(&u);
}

static void test_undo_replace_is_one_operation(void) {
    UndoStack u;
    undo_init(&u);
    undo_record_replace(&u, 4, "word", 4, "**word**", 8, 8, 0);
    UndoEntry *entry = undo_pop(&u);
    ASSERT_NOT_NULL(entry);
    ASSERT_EQ_INT(entry->type, UNDO_REPLACE);
    ASSERT_EQ_STR(entry->text, "word");
    ASSERT_EQ_STR(entry->replacement, "**word**");
    ASSERT_NOT_NULL(undo_redo(&u));
    undo_free(&u);
}

static void test_undo_branch(void) {
    UndoStack u;
    undo_init(&u);
    undo_record(&u, UNDO_INSERT, 0, "abc", 3, 0, 0);
    undo_pop(&u);
    CHECK(undo_can_redo(&u), "should be able to redo before branching");
    /* New edit discards redo history */
    undo_record(&u, UNDO_INSERT, 0, "xyz", 3, 0, 0);
    CHECK(!undo_can_redo(&u), "redo should be discarded after new edit");
    undo_free(&u);
}

static void test_undo_merge_consecutive(void) {
    UndoStack u;
    undo_init(&u);
    /* First char */
    undo_record(&u, UNDO_INSERT, 0, "a", 1, 0, 0);
    /* Try merging consecutive chars */
    bool merged = undo_try_merge(&u, UNDO_INSERT, 1, "b", 1, 1, 0);
    /* Whether merge succeeds depends on implementation; just ensure no crash */
    if (!merged) {
        undo_record(&u, UNDO_INSERT, 1, "b", 1, 1, 0);
    }
    CHECK(undo_can_undo(&u), "should have undo entries");
    undo_free(&u);
}

static void test_undo_multiple_operations(void) {
    UndoStack u;
    undo_init(&u);
    for (int i = 0; i < 100; i++) {
        undo_record(&u, UNDO_INSERT, (size_t)i, "x", 1, i, 0);
    }
    int undone = 0;
    while (undo_can_undo(&u)) {
        undo_pop(&u);
        undone++;
    }
    ASSERT_EQ_INT(undone, 100);
    undo_free(&u);
}

/* ═══════════════════════════════════════════════════════════════
   Arena tests
   ═══════════════════════════════════════════════════════════════ */

static void test_arena_basic_alloc(void) {
    Arena *a = arena_new(4096);
    ASSERT_NOT_NULL(a);
    void *p1 = arena_alloc(a, 100);
    ASSERT_NOT_NULL(p1);
    void *p2 = arena_alloc(a, 200);
    ASSERT_NOT_NULL(p2);
    /* p1 and p2 should not overlap */
    CHECK((char *)p2 >= (char *)p1 + 100, "allocations should not overlap");
    arena_free(a);
}

static void test_arena_alignment(void) {
    Arena *a = arena_new(4096);
    void *p1 = arena_alloc(a, 1);   /* 1 byte, but should be aligned */
    void *p2 = arena_alloc(a, 1);
    ASSERT_NOT_NULL(p1);
    ASSERT_NOT_NULL(p2);
    /* Allocations should be 8-byte aligned */
    CHECK(((size_t)p1 % 8) == 0 || ((size_t)p2 % 8) == 0,
          "allocations should be aligned");
    arena_free(a);
}

static void test_arena_reset(void) {
    Arena *a = arena_new(4096);
    arena_alloc(a, 1000);
    arena_alloc(a, 1000);
    arena_reset(a);
    /* After reset, we should be able to allocate again from the start */
    void *p = arena_alloc(a, 3000);
    ASSERT_NOT_NULL(p);
    arena_free(a);
}

static void test_arena_overflow(void) {
    Arena *a = arena_new(4096);
    /* Allocate more than capacity */
    void *p = arena_alloc(a, 5000);
    CHECK(p == NULL, "over-capacity allocation should return NULL");
    arena_free(a);
}

static void write_temp_file(const char *path, const char *content) {
    FILE *f = fopen(path, "w");
    assert(f);
    fputs(content, f);
    fclose(f);
}

static void test_forgescript_on_save(void) {
    ForgeScriptVM vm;
    fs_vm_init(&vm);

    RenderState r;
    render_init(&r, 80, 24);
    EditorContext ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.render = &r;
    plugin_set_editor_context(&ctx);

    const char *path = "/tmp/test_save.fs";
    write_temp_file(path, "on save {\n    notify \"save_ok\"\n}\n");

    bool ok = fs_vm_load_script(&vm, path);
    CHECK(ok, "failed to load script");

    r.status_msg[0] = '\0';
    fs_vm_fire_event(&vm, FS_EVENT_SAVE, path);

    ASSERT_EQ_STR(r.status_msg, "save_ok");

    remove(path);
    fs_vm_free(&vm);
    plugin_set_editor_context(NULL);
    render_free(&r);
}

static void test_forgescript_on_keypress(void) {
    ForgeScriptVM vm;
    fs_vm_init(&vm);

    RenderState r;
    render_init(&r, 80, 24);
    EditorContext ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.render = &r;
    plugin_set_editor_context(&ctx);

    const char *path = "/tmp/test_keypress.fs";
    write_temp_file(path, "on keypress Ctrl+B {\n    notify \"key_ok\"\n}\n");

    bool ok = fs_vm_load_script(&vm, path);
    CHECK(ok, "failed to load script");

    r.status_msg[0] = '\0';
    fs_vm_fire_keypress(&vm, "Ctrl+A");
    CHECK(r.status_msg[0] == '\0', "should not fire for Ctrl+A");

    fs_vm_fire_keypress(&vm, "Ctrl+B");
    ASSERT_EQ_STR(r.status_msg, "key_ok");

    remove(path);
    fs_vm_free(&vm);
    plugin_set_editor_context(NULL);
    render_free(&r);
}

static char wrapped_selection[256];
static void capture_wrap_selection(void *ctx, const char *prefix,
                                   const char *suffix) {
    (void)ctx;
    snprintf(wrapped_selection, sizeof(wrapped_selection), "%s%s%s",
             prefix, "selected", suffix);
}

static void test_forgescript_wrap_selection(void) {
    ForgeScriptVM vm;
    fs_vm_init(&vm);
    fs_vm_set_wrap_callback(&vm, capture_wrap_selection, NULL);
    const char *path = "/tmp/test_wrap_selection.fs";
    write_temp_file(path,
        "on keypress Ctrl+X {\n    wrap selection with \"**\" and \"**\"\n}\n");
    CHECK(fs_vm_load_script(&vm, path), "failed to load wrap script");
    wrapped_selection[0] = '\0';
    fs_vm_set_context(&vm, NULL, "selected");
    CHECK(fs_vm_fire_keypress(&vm, "Ctrl+X"), "matching script key should be handled");
    ASSERT_EQ_STR(wrapped_selection, "**selected**");
    remove(path);
    fs_vm_free(&vm);
}

static void test_forgescript_syntax_error(void) {
    ForgeScriptVM vm;
    fs_vm_init(&vm);

    const char *path = "/tmp/test_syntax_error.fs";
    write_temp_file(path, "on save notify \"hello\"\n"); /* missing LBRACE */

    bool ok = fs_vm_load_script(&vm, path);
    CHECK(!ok, "expected compilation failure");

    remove(path);
    fs_vm_free(&vm);
}

static void test_forgescript_nonexistent_file(void) {
    ForgeScriptVM vm;
    fs_vm_init(&vm);

    bool ok = fs_vm_load_script(&vm, "/tmp/nonexistent_file_path.fs");
    CHECK(!ok, "expected failure for nonexistent file");

    fs_vm_free(&vm);
}

static void test_forgescript_two_scripts(void) {
    ForgeScriptVM vm;
    fs_vm_init(&vm);

    RenderState r;
    render_init(&r, 80, 24);
    EditorContext ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.render = &r;
    plugin_set_editor_context(&ctx);

    const char *path1 = "/tmp/test_one.fs";
    const char *path2 = "/tmp/test_two.fs";
    write_temp_file(path1, "on save {\n    notify \"one\"\n}\n");
    write_temp_file(path2, "on save {\n    notify \"two\"\n}\n");

    bool ok1 = fs_vm_load_script(&vm, path1);
    bool ok2 = fs_vm_load_script(&vm, path2);
    CHECK(ok1 && ok2, "failed to load scripts");

    unsigned prev_executed = vm.executed_handlers;
    fs_vm_fire_event(&vm, FS_EVENT_SAVE, "dummy_path");

    ASSERT_EQ_INT(vm.executed_handlers - prev_executed, 2);

    remove(path1);
    remove(path2);
    fs_vm_free(&vm);
    plugin_set_editor_context(NULL);
    render_free(&r);
}

/* ═══════════════════════════════════════════════════════════════
   Main — run all tests
   ═══════════════════════════════════════════════════════════════ */

#include "test_features.c"

int main(void) {
    /* Buffer uses session_arena for PieceNode allocation */
    extern Arena *session_arena;
    session_arena = arena_new(1024 * 1024 * 4);
    setvbuf(stdout, NULL, _IONBF, 0); /* keep output if a sanitizer aborts */

    printf("\n" ANSI_BOLD "═══ Forge C Core Test Suite ═══" ANSI_RESET "\n\n");

    printf(ANSI_BOLD "── Buffer Tests ──" ANSI_RESET "\n");
    RUN_TEST(test_buffer_new_empty);
    RUN_TEST(test_buffer_identity_and_revision);
    RUN_TEST(test_buffer_new_with_content);
    RUN_TEST(test_buffer_insert_beginning);
    RUN_TEST(test_buffer_insert_end);
    RUN_TEST(test_buffer_insert_middle);
    RUN_TEST(test_buffer_delete_beginning);
    RUN_TEST(test_buffer_delete_end);
    RUN_TEST(test_buffer_delete_middle);
    RUN_TEST(test_buffer_line_count_single);
    RUN_TEST(test_buffer_line_count_multi);
    RUN_TEST(test_buffer_get_line);
    RUN_TEST(test_buffer_get_offset);
    RUN_TEST(test_buffer_tree_line_index_and_range);
    RUN_TEST(test_lsp_uri_escapes_path_bytes);
    RUN_TEST(test_lsp_did_change_keeps_document_identity);
    RUN_TEST(test_utf8_decode_and_display_columns);
    RUN_TEST(test_utf8_grapheme_navigation_and_width);
    RUN_TEST(test_clipboard_normalizes_line_endings);
    RUN_TEST(test_optional_tree_sitter_c_highlights);
    RUN_TEST(test_config_bottombar_visibility_is_independent);
    RUN_TEST(test_plugin_worker_event_and_notify);
    RUN_TEST(test_buffer_total_len);
    RUN_TEST(test_buffer_large_insert);
    RUN_TEST(test_buffer_empty_operations);
    RUN_TEST(test_buffer_multiline_insert);
    RUN_TEST(test_buffer_save_roundtrip);

    printf("\n" ANSI_BOLD "── Undo Tests ──" ANSI_RESET "\n");
    RUN_TEST(test_undo_insert_then_undo);
    RUN_TEST(test_undo_delete_then_undo);
    RUN_TEST(test_undo_redo);
    RUN_TEST(test_undo_replace_is_one_operation);
    RUN_TEST(test_undo_branch);
    RUN_TEST(test_undo_merge_consecutive);
    RUN_TEST(test_undo_multiple_operations);

    printf("\n" ANSI_BOLD "── Arena Tests ──" ANSI_RESET "\n");
    RUN_TEST(test_arena_basic_alloc);
    RUN_TEST(test_arena_alignment);
    RUN_TEST(test_arena_reset);
    RUN_TEST(test_arena_overflow);
    printf("\n" ANSI_BOLD "── ForgeScript VM Tests ──" ANSI_RESET "\n");
    RUN_TEST(test_forgescript_on_save);
    RUN_TEST(test_forgescript_on_keypress);
    RUN_TEST(test_forgescript_wrap_selection);
    RUN_TEST(test_forgescript_syntax_error);
    RUN_TEST(test_forgescript_nonexistent_file);
    RUN_TEST(test_forgescript_two_scripts);

    run_feature_tests();

    /* Summary */
    printf("\n" ANSI_BOLD "════════════════════════════════════" ANSI_RESET "\n");
    printf("  Total:  %d\n", tests_run);
    printf("  " ANSI_GREEN "Passed: %d" ANSI_RESET "\n", tests_passed);
    if (tests_skipped > 0)
        printf("  Skipped: %d\n", tests_skipped);
    if (tests_failed > 0)
        printf("  " ANSI_RED "Failed: %d" ANSI_RESET "\n", tests_failed);
    printf(ANSI_BOLD "════════════════════════════════════" ANSI_RESET "\n\n");

    arena_free(session_arena);
    return tests_failed > 0 ? 1 : 0;
}
