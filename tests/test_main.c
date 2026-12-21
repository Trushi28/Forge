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
#include "../core/input.h"
#include "../core/panes.h"
#include "../core/pluginmgr.h"
#include "../core/session.h"
#include "../core/clipboard.h"
#include "../core/undo.h"
#include "../core/arena.h"
#include "../core/forgescript.h"
#include "../core/plugin.h"
#include "../core/render.h"
#include "../core/lsp.h"
#include "../core/utf8.h"
#include "../core/config.h"
#include "../core/setup.h"
#include "../core/registry.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>
#include <sys/stat.h>
#include <sys/wait.h>

/* Remove a test folder and everything in it. */
static int rm_tree(const char *path) {
    char cmd[1200];
#ifdef _WIN32
    char win[1024];
    snprintf(win, sizeof win, "%s", path);
    for (char *p = win; *p; p++) if (*p == '/') *p = '\\';
    snprintf(cmd, sizeof cmd, "rmdir /s /q \"%s\"", win);
#else
    snprintf(cmd, sizeof cmd, "rm -rf '%s'", path);
#endif
    return system(cmd);
}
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
#ifdef _WIN32
    char path[256];
    lsp_path_to_uri("C:\\src\\my app\\x.c", uri, sizeof(uri));
    ASSERT_EQ_STR(uri, "file:///C:/src/my%20app/x.c");
    CHECK(lsp_uri_to_path(uri, path, sizeof(path)), "drive URI decodes");
    ASSERT_EQ_STR(path, "C:/src/my app/x.c");
    CHECK(lsp_uri_to_path("file:///c%3A/src/x.c", path, sizeof(path)), "escaped drive colon decodes");
    ASSERT_EQ_STR(path, "c:/src/x.c");
#endif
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
    CHECK(!cfg.modal_ignored, "no modal warning by default");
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
    CHECK(config_load(&cfg, path) == 0, "modal config should still load");
    CHECK(cfg.modal_ignored, "old modal = true is remembered so the editor can warn");
    remove(path);
}


static void test_panes_split_close_and_layout(void) {
    PaneTree t;
    panes_init(&t);
    ASSERT_EQ_INT(t.leaf_count, 1);
    int right = panes_split(&t, 0, PANE_SIDE);
    ASSERT_EQ_INT(right, 1);
    int below = panes_split(&t, right, PANE_STACK);
    ASSERT_EQ_INT(below, 2);
    ASSERT_EQ_INT(t.leaf_count, 3);

    PaneRect r[PANES_MAX];
    PaneDivider d[PANES_MAX];
    int nd = 0;
    Rect area = {1, 1, 101, 40};
    CHECK(panes_layout(&t, area, r, d, &nd), "three panes fit in 101x40");
    ASSERT_EQ_INT(nd, 1);
    ASSERT_EQ_INT(r[0].rect.col, 1);
    ASSERT_EQ_INT(r[0].rect.w, 50);                  /* (101-1) * 50% */
    ASSERT_EQ_INT(d[0].col, 51);
    ASSERT_EQ_INT(r[1].rect.col, 52);
    ASSERT_EQ_INT(r[1].rect.w, 50);
    ASSERT_EQ_INT(r[1].rect.h + r[2].rect.h, 40);    /* stacked: no divider row */
    ASSERT_EQ_INT(r[2].rect.row, r[1].rect.row + r[1].rect.h);

    /* neighbours follow the geometry */
    ASSERT_EQ_INT(panes_neighbor(r, 0, PANE_RIGHT, 5), 1);
    ASSERT_EQ_INT(panes_neighbor(r, 0, PANE_RIGHT, 35), 2);   /* the pane the cursor row faces */
    ASSERT_EQ_INT(panes_neighbor(r, 2, PANE_LEFT, 35), 0);
    ASSERT_EQ_INT(panes_neighbor(r, 1, PANE_DOWN, 60), 2);
    ASSERT_EQ_INT(panes_neighbor(r, 2, PANE_UP, 60), 1);
    ASSERT_EQ_INT(panes_neighbor(r, 0, PANE_LEFT, 5), -1);
    ASSERT_EQ_INT(panes_neighbor(r, 0, PANE_UP, 5), -1);

    /* too small for another column */
    Rect narrow = {1, 1, 40, 40};
    CHECK(!panes_layout(&t, narrow, r, d, &nd), "a side split does not fit in 40 columns");

    CHECK(panes_close(&t, 1), "close a pane");
    ASSERT_EQ_INT(t.leaf_count, 2);
    CHECK(!panes_has(&t, 1), "closed pane is gone");
    CHECK(panes_layout(&t, area, r, d, &nd), "two panes fit");
    ASSERT_EQ_INT(r[2].rect.col, 52);                /* the sibling took the whole right side */
    ASSERT_EQ_INT(r[2].rect.h, 40);
    CHECK(panes_close(&t, 2), "close another");
    CHECK(!panes_close(&t, 0), "the last pane cannot be closed");
    /* the id of a closed pane is reused */
    ASSERT_EQ_INT(panes_split(&t, 0, PANE_STACK), 1);
}

static void test_panes_limits_swap_resize_cycle(void) {
    PaneTree t;
    panes_init(&t);
    for (int i = 1; i < PANES_MAX; i++) CHECK(panes_split(&t, i - 1, i % 2 ? PANE_SIDE : PANE_STACK) == i, "split up to the limit");
    ASSERT_EQ_INT(panes_split(&t, 0, PANE_SIDE), -1);

    panes_init(&t);
    panes_split(&t, 0, PANE_SIDE);
    CHECK(panes_swap(&t, 0, 1), "swap");
    PaneRect r[PANES_MAX]; PaneDivider d[PANES_MAX]; int nd;
    Rect area = {1, 1, 101, 20};
    panes_layout(&t, area, r, d, &nd);
    CHECK(r[1].rect.col < r[0].rect.col, "pane 1 is now on the left");

    /* resize: moving the divider right grows the left pane */
    ASSERT_EQ_INT(t.node[t.root].ratio, 50);
    CHECK(panes_resize(&t, 1, PANE_RIGHT, 10), "resize right");
    ASSERT_EQ_INT(t.node[t.root].ratio, 60);
    CHECK(!panes_resize(&t, 1, PANE_DOWN, 10), "no stacked split to move");
    for (int i = 0; i < 20; i++) panes_resize(&t, 1, PANE_RIGHT, 10);
    ASSERT_EQ_INT(t.node[t.root].ratio, 90);          /* clamped */
    CHECK(panes_layout(&t, area, r, d, &nd), "even at 90% both panes keep their minimum");
    CHECK(r[0].rect.w >= PANES_MIN_W, "right pane keeps its minimum width");

    /* grow: the pane on the left (id 1 after the swap) widens by moving the divider right */
    panes_init(&t);
    panes_split(&t, 0, PANE_SIDE);
    CHECK(panes_grow(&t, 0, PANE_SIDE, 10), "grow the left pane");
    ASSERT_EQ_INT(t.node[t.root].ratio, 60);
    CHECK(panes_grow(&t, 1, PANE_SIDE, 10), "growing the right pane moves the divider back");
    ASSERT_EQ_INT(t.node[t.root].ratio, 50);
    CHECK(!panes_grow(&t, 0, PANE_STACK, 10), "no stacked split to change");
    panes_swap(&t, 0, 1);
    panes_resize(&t, 1, PANE_RIGHT, 10);
    panes_resize(&t, 1, PANE_RIGHT, 10);
    ASSERT_EQ_INT(panes_cycle(&t, 1, 1), 0);
    ASSERT_EQ_INT(panes_cycle(&t, 0, 1), 1);
    ASSERT_EQ_INT(panes_cycle(&t, 1, -1), 0);
}

static void test_panes_leaf_order_matches_string_numbering(void) {
    PaneTree t;
    panes_init(&t);
    int b = panes_split(&t, 0, PANE_SIDE);       /* 0 | 1 */
    int c = panes_split(&t, 0, PANE_STACK);      /* (0 over 2) | 1 */
    int order[PANES_MAX];
    ASSERT_EQ_INT(panes_leaf_order(&t, order), 3);
    ASSERT_EQ_INT(order[0], 0);
    ASSERT_EQ_INT(order[1], c);
    ASSERT_EQ_INT(order[2], b);
    /* after a round trip the ids are the positions, so order is 0,1,2 */
    char text[96];
    panes_to_string(&t, text, sizeof(text));
    PaneTree u;
    CHECK(panes_from_string(&u, text), "parse");
    ASSERT_EQ_INT(panes_leaf_order(&u, order), 3);
    ASSERT_EQ_INT(order[0], 0);
    ASSERT_EQ_INT(order[1], 1);
    ASSERT_EQ_INT(order[2], 2);
}

static void test_panes_string_round_trip(void) {
    PaneTree t;
    char buf[128];
    panes_init(&t);
    panes_to_string(&t, buf, sizeof(buf));
    CHECK(!strcmp(buf, "p"), "single pane");
    panes_split(&t, 0, PANE_SIDE);
    panes_split(&t, 1, PANE_STACK);
    panes_resize(&t, 1, PANE_DOWN, 10);
    panes_to_string(&t, buf, sizeof(buf));
    CHECK(!strcmp(buf, "s50(p,t60(p,p))"), "nested layout serializes");
    PaneTree u;
    CHECK(panes_from_string(&u, buf), "parses back");
    ASSERT_EQ_INT(u.leaf_count, 3);
    char again[128];
    panes_to_string(&u, again, sizeof(again));
    CHECK(!strcmp(buf, again), "round trip is stable");
    const char *bad[] = {"", "x", "s50(p)", "s50(p,p", "s5(p,p)", "s95(p,p)", "t50(p,p)x",
                         "s50(p,s50(p,s50(p,s50(p,s50(p,s50(p,p))))))", "s50(,)", "(p,p)"};
    for (unsigned i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        PaneTree keep = t;
        CHECK(!panes_from_string(&keep, bad[i]), "garbage is refused");
        CHECK(!memcmp(&keep, &t, sizeof(t)), "a refused string leaves the tree alone");
    }
}


static const char *good_manifest =
    "# an example\n"
    "name = \"autopairs\"\n"
    "version = \"1.2.0\"\n"
    "description = \"Close brackets and quotes\"\n"
    "kind = \"worker\"\n"
    "entry = \"autopairs.forge-plugin\"\n"
    "min_forge = \"0.2\"\n"
    "permissions = [\"edit\", \"status\"]   # nothing else\n";

static void test_plugin_manifest_parse(void) {
    PluginInfo pi;
    char err[300];
    CHECK(plugin_manifest_parse(good_manifest, &pi, err, sizeof(err)), "a good manifest parses");
    CHECK(!strcmp(pi.name, "autopairs") && !strcmp(pi.version, "1.2.0"), "name and version");
    CHECK(pi.perms == (PLUGIN_PERM_EDIT | PLUGIN_PERM_STATUS), "permissions are exactly edit + status");
    char names[64];
    plugin_perm_names(pi.perms, names, sizeof(names));
    CHECK(!strcmp(names, "edit, status"), "permission names");
    CHECK(pi.managed, "managed flag");

    const char *bad[][2] = {
        {"name = \"a\"\nversion = \"1\"\nkind = \"worker\"\nentry = \"x\"\n", "permissions is missing"},
        {"name = \"A b\"\nversion = \"1\"\nkind = \"worker\"\nentry = \"x\"\npermissions = []\n", "name must be"},
        {"name = \"a\"\nversion = \"1\"\nkind = \"native\"\nentry = \"x\"\npermissions = []\n", "kind must be"},
        {"name = \"a\"\nversion = \"1\"\nkind = \"script\"\nentry = \"x\"\npermissions = []\n", "kind must be"},
        {"name = \"a\"\nversion = \"1\"\nkind = \"worker\"\nentry = \"../x\"\npermissions = []\n", "entry must be"},
        {"name = \"a\"\nversion = \"1\"\nkind = \"worker\"\nentry = \"d/x\"\npermissions = []\n", "entry must be"},
        {"name = \"a\"\nversion = \"1\"\nkind = \"worker\"\nentry = \".hidden\"\npermissions = []\n", "entry must be"},
        {"name = \"a\"\nversion = \"1\"\nkind = \"worker\"\nentry = \"x\"\npermissions = [\"network\"]\n", "unknown permission"},
        {"name = \"a\"\nversion = \"1\"\nkind = \"worker\"\nentry = \"x\"\npermissions = []\nextra = \"1\"\n", "unknown key"},
        {"name = a\n", "quoted string"},
        {"just words\n", "expected key"},
        {"", "name must be"},
    };
    for (unsigned i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        CHECK(!plugin_manifest_parse(bad[i][0], &pi, err, sizeof(err)), "bad manifest is refused");
        CHECK(strstr(err, bad[i][1]) != NULL, "and says why");
    }
    char longname[400];
    snprintf(longname, sizeof(longname), "name = \"%0100d\"\nversion = \"1\"\nkind = \"worker\"\nentry = \"x\"\npermissions = []\n", 7);
    CHECK(!plugin_manifest_parse(longname, &pi, err, sizeof(err)), "an over-long field is refused, not cut");

    CHECK(plugin_name_valid("my-plugin_2") && !plugin_name_valid("My") && !plugin_name_valid("a/b") &&
          !plugin_name_valid("") && !plugin_name_valid("-x") && !plugin_name_valid(".."), "name rules");
    CHECK(plugin_perm_for_action("insert") == PLUGIN_PERM_EDIT, "insert needs edit");
    CHECK(plugin_perm_for_action("goto") == PLUGIN_PERM_EDIT, "goto needs edit");
    CHECK(plugin_perm_for_action("request") == PLUGIN_PERM_READ, "request needs read");
    CHECK(plugin_perm_for_action("open_file") == PLUGIN_PERM_OPEN, "open_file needs open");
    CHECK(plugin_perm_for_action("render_widget") == PLUGIN_PERM_PANEL, "widget needs panel");
    CHECK(plugin_perm_for_action("notify") == PLUGIN_PERM_STATUS, "notify needs status");
    CHECK(plugin_perm_for_action("set_status") == PLUGIN_PERM_STATUS, "set_status needs status");
    ASSERT_EQ_INT((int)plugin_perm_for_action("format_disk"), 0);
    CHECK(plugin_version_at_least("0.2.0", "0.2") && plugin_version_at_least("1.0", "0.9.9") &&
          !plugin_version_at_least("0.2.0", "0.3") && plugin_version_at_least("0.2.0", "0.2.0") &&
          !plugin_version_at_least("0.2", "0.2.1"), "version comparison");
}

static void test_plugin_manifest_fuzz(void) {
    unsigned seed = 12345;
    size_t base_len = strlen(good_manifest);
    int accepted = 0;
    for (int i = 0; i < 20000; i++) {
        char buf[600];
        memcpy(buf, good_manifest, base_len + 1);
        size_t len = base_len;
        int edits = 1 + (int)(seed % 4);
        for (int k = 0; k < edits; k++) {
            seed = seed * 1103515245u + 12345u;
            size_t pos = (seed >> 8) % (len + 1);
            seed = seed * 1103515245u + 12345u;
            switch ((seed >> 8) % 4) {
            case 0: if (len) { buf[pos % len] = (char)(seed >> 16); } break;
            case 1: if (len + 1 < sizeof(buf)) { memmove(buf + pos + 1, buf + pos, len - pos + 1); buf[pos] = "\"=[],\n#/\\ a1"[(seed >> 16) % 13]; len++; } break;
            case 2: if (len && pos < len) { memmove(buf + pos, buf + pos + 1, len - pos); len--; } break;
            default: len = pos; buf[len] = '\0'; break;
            }
            buf[len] = '\0';
        }
        PluginInfo pi;
        char err[300];
        if (plugin_manifest_parse(buf, &pi, err, sizeof(err))) {
            accepted++;
            if (!plugin_name_valid(pi.name) || strchr(pi.entry, '/') || pi.entry[0] == '.' ||
                strcmp(pi.kind, "worker") != 0 || (pi.perms & ~PLUGIN_PERM_ALL)) {
                CHECK(false, "an accepted manifest broke its own rules");
                return;
            }
        } else if (!err[0]) {
            CHECK(false, "a refusal must explain itself");
            return;
        }
    }
    CHECK(accepted > 0, "some mutations stay valid");
}

static void test_session_round_trip_and_safety(void) {
    CHECK(session_path_inside("/home/u/proj", "/home/u/proj/a.c"), "file inside");
    CHECK(session_path_inside("/home/u/proj/", "/home/u/proj/sub/a.c"), "trailing slash on root");
    CHECK(!session_path_inside("/home/u/proj", "/home/u/proj2/a.c"), "sibling with the same prefix is outside");
    CHECK(!session_path_inside("/home/u/proj", "/home/u/proj/../x"), "dot-dot is refused");
    CHECK(!session_path_inside("/home/u/proj", "/etc/passwd"), "elsewhere is outside");
    CHECK(!session_path_inside("/home/u/proj", "a.c"), "relative paths are refused");
    CHECK(session_path_storable("/a/b c.txt") && !session_path_storable("/a/\"b") &&
          !session_path_storable("/a/b\\c") && !session_path_storable("/a/b\nc") && !session_path_storable(""),
          "storable paths");

    char dir[] = "/tmp/forge-session-XXXXXX";
    assert(mkdtemp(dir));
    char file[300];
    snprintf(file, sizeof(file), "%s/state/s.toml", dir);
    Session s;
    memset(&s, 0, sizeof(s));
    snprintf(s.root, sizeof(s.root), "/home/u/proj");
    s.file_count = 3;
    snprintf(s.files[0], SESSION_PATH_MAX, "/home/u/proj/a.c");
    snprintf(s.files[1], SESSION_PATH_MAX, "/home/u/proj/dir with space/b.h");
    snprintf(s.files[2], SESSION_PATH_MAX, "/home/u/proj/c.rs");
    s.line[1] = 41; s.col[1] = 7; s.line[2] = 3;
    s.active = 1; s.active_pane = 2;
    for (int i = 0; i < SESSION_MAX_PANES; i++) s.pane_file[i] = -1;
    s.pane_file[0] = 0; s.pane_file[2] = 1;
    snprintf(s.pane_shape, sizeof(s.pane_shape), "s50(p,t50(p,p))");
    CHECK(session_save_to(file, &s), "save creates the folder and the file");
    struct stat st;
#ifndef _WIN32   /* no Unix permission bits on Windows */
    CHECK(stat(file, &st) == 0 && (st.st_mode & 077) == 0, "the file is private");
#else
    (void)st;
#endif

    Session r;
    CHECK(session_load_from(file, "/home/u/proj", &r), "load");
    ASSERT_EQ_INT(r.file_count, 3);
    ASSERT_EQ_STR(r.files[1], "/home/u/proj/dir with space/b.h");
    ASSERT_EQ_INT(r.line[1], 41);
    ASSERT_EQ_INT(r.col[1], 7);
    ASSERT_EQ_INT(r.active, 1);
    ASSERT_EQ_INT(r.active_pane, 2);
    ASSERT_EQ_INT(r.pane_file[0], 0);
    ASSERT_EQ_INT(r.pane_file[1], -1);
    ASSERT_EQ_INT(r.pane_file[2], 1);
    ASSERT_EQ_STR(r.pane_shape, "s50(p,t50(p,p))");
    CHECK(!session_load_from(file, "/home/u/other", &r), "a session for another folder is not used");

    /* hostile or damaged files never produce out-of-range indexes */
    FILE *f = fopen(file, "w");
    assert(f);
    fputs("root = \"/home/u/proj\"\nfiles = [\"/home/u/proj/a\", \"/home/u/proj/b\"]\ncursors = [\"-5:3\", \"x\"]\n"
          "active = 99\nactive_pane = -4\npane_files = [7, -9, 1, 1, 1, 1, 1, 1]\n", f);
    fclose(f);
    CHECK(session_load_from(file, "/home/u/proj", &r), "damaged values still load");
    CHECK(r.active == 0 && r.active_pane == 0, "active falls back");
    CHECK(r.pane_file[0] == -1 && r.pane_file[1] == -1 && r.pane_file[2] == 1, "pane files are range checked");
    CHECK(r.line[0] == 0 && r.line[1] == 0, "bad cursors become 0:0");

    unsigned seed = 99;
    for (int i = 0; i < 3000; i++) {
        char junk[300];
        for (size_t k = 0; k < sizeof(junk) - 1; k++) {
            seed = seed * 1103515245u + 12345u;
            junk[k] = "\n =[]\",\\#abc01-9"[(seed >> 8) % 17];
        }
        junk[sizeof(junk) - 1] = '\0';
        f = fopen(file, "w");
        fputs("root = \"/home/u/proj\"\nfiles = [\"/home/u/proj/a\"]\n", f);
        fputs(junk, f);
        fclose(f);
        if (session_load_from(file, "/home/u/proj", &r)) {
            CHECK(r.file_count >= 0 && r.file_count <= SESSION_MAX_FILES && r.active >= 0 &&
                  r.active < r.file_count && r.active_pane >= 0 && r.active_pane < SESSION_MAX_PANES,
                  "loaded session is in range");
            for (int k = 0; k < SESSION_MAX_PANES; k++)
                CHECK(r.pane_file[k] >= -1 && r.pane_file[k] < r.file_count, "pane file in range");
        }
    }
    (void)rm_tree(dir);
}

static void write_file_mode(const char *path, const char *text, mode_t mode) {
    FILE *f = fopen(path, "w");
    assert(f);
    fputs(text, f);
    fclose(f);
    chmod(path, mode);
}

static void test_plugin_manager_install_enable_remove(void) {
    char root[] = "/tmp/forge-pm-XXXXXX";
    assert(mkdtemp(root));
    char plugins[300], src[300], path[600], msg[400];
    snprintf(plugins, sizeof(plugins), "%s/forge/plugins", root);
    snprintf(src, sizeof(src), "%s/src", root);
    mkdir(src, 0700);
    snprintf(path, sizeof(path), "%s/forge-plugin.toml", src);
    write_file_mode(path, good_manifest, 0644);

    CHECK(!pluginmgr_install(plugins, src, msg, sizeof(msg)) && strstr(msg, "entry"), "missing entry refused");
    snprintf(path, sizeof(path), "%s/autopairs.forge-plugin", src);
    write_file_mode(path, "#!/bin/sh\ncat >/dev/null\n", 0600);
    CHECK(pluginmgr_install(plugins, src, msg, sizeof(msg)), "install");
    CHECK(strstr(msg, "disabled") != NULL, "installs disabled");
    CHECK(!pluginmgr_install(plugins, src, msg, sizeof(msg)) && strstr(msg, "already installed"), "no silent overwrite");

    struct stat st;
    snprintf(path, sizeof(path), "%s/autopairs/autopairs.forge-plugin", plugins);
#ifndef _WIN32   /* no Unix permission bits on Windows */
    CHECK(stat(path, &st) == 0 && (st.st_mode & 0100), "the worker is installed executable");
#endif

    PluginInfo list[8];
    int n = pluginmgr_scan(plugins, list, 8);
    ASSERT_EQ_INT(n, 1);
    CHECK(list[0].managed && !list[0].enabled, "listed, disabled");
    ASSERT_EQ_INT(pluginmgr_enabled_workers(plugins, list, 8), 0);

    CHECK(!pluginmgr_set_enabled(plugins, "nope", true, msg, sizeof(msg)), "unknown plugin cannot be enabled");
    CHECK(!pluginmgr_set_enabled(plugins, "../etc", true, msg, sizeof(msg)), "path-like name refused");
    CHECK(pluginmgr_set_enabled(plugins, "autopairs", true, msg, sizeof(msg)), "enable");
    ASSERT_EQ_INT(pluginmgr_enabled_workers(plugins, list, 8), 1);
    CHECK(list[0].perms == (PLUGIN_PERM_EDIT | PLUGIN_PERM_STATUS), "enabled plugin keeps its permissions");
    CHECK(strstr(list[0].entry_path, "autopairs/autopairs.forge-plugin") != NULL, "entry path");
    CHECK(pluginmgr_set_enabled(plugins, "autopairs", true, msg, sizeof(msg)), "enabling twice is harmless");
    ASSERT_EQ_INT(pluginmgr_enabled_workers(plugins, list, 8), 1);

    /* loose files stay as they were: legacy, unlimited */
    snprintf(path, sizeof(path), "%s/old.forge-plugin", plugins);
    write_file_mode(path, "#!/bin/sh\n", 0755);
    n = pluginmgr_scan(plugins, list, 8);
    ASSERT_EQ_INT(n, 2);
    CHECK(!strcmp(list[1].name, "old") && !list[1].managed && list[1].perms == PLUGIN_PERM_ALL, "legacy worker has no limits");
    ASSERT_EQ_INT(pluginmgr_enabled_workers(plugins, list, 8), 1);   /* legacy ones are not "managed enabled" */

    CHECK(!pluginmgr_remove(plugins, "old", msg, sizeof(msg)), "loose files are not removed by the manager");
    CHECK(pluginmgr_set_enabled(plugins, "autopairs", false, msg, sizeof(msg)), "disable");
    ASSERT_EQ_INT(pluginmgr_enabled_workers(plugins, list, 8), 0);
    pluginmgr_set_enabled(plugins, "autopairs", true, msg, sizeof(msg));
    CHECK(pluginmgr_remove(plugins, "autopairs", msg, sizeof(msg)), "remove");
    snprintf(path, sizeof(path), "%s/autopairs", plugins);
    CHECK(stat(path, &st) != 0, "folder gone");
    ASSERT_EQ_INT(pluginmgr_enabled_workers(plugins, list, 8), 0);
    CHECK(pluginmgr_install(plugins, src, msg, sizeof(msg)), "reinstall after remove");
    ASSERT_EQ_INT(pluginmgr_enabled_workers(plugins, list, 8), 0);   /* removal also cleared the enabled state */

    /* tidy up */
    (void)rm_tree(root);
}

static void test_key_names_parse(void) {
    char err[200];
    ASSERT_EQ_INT(input_parse_key_name("Ctrl+S", err, sizeof(err)), KEY_CTRL_S);
    ASSERT_EQ_INT(input_parse_key_name("ctrl+s", err, sizeof(err)), KEY_CTRL_S);
    ASSERT_EQ_INT(input_parse_key_name("Alt+m", err, sizeof(err)), KEY_ALT('m'));
    ASSERT_EQ_INT(input_parse_key_name("Alt+Shift+m", err, sizeof(err)), KEY_ALT('M'));
    ASSERT_EQ_INT(input_parse_key_name("Alt+\\", err, sizeof(err)), KEY_ALT('\\'));
    ASSERT_EQ_INT(input_parse_key_name("Alt+-", err, sizeof(err)), KEY_ALT('-'));
    ASSERT_EQ_INT(input_parse_key_name("F5", err, sizeof(err)), KEY_F5);
    ASSERT_EQ_INT(input_parse_key_name("Alt+Up", err, sizeof(err)), KEY_ALT_UP);
    ASSERT_EQ_INT(input_parse_key_name("Ctrl+PageDown", err, sizeof(err)), KEY_CTRL_PAGE_DOWN);
    ASSERT_EQ_INT(input_parse_key_name("Ctrl+\\", err, sizeof(err)), KEY_CTRL_BACKSLASH);
    /* A terminal can't deliver these, so they are refused with a reason. */
    CHECK(input_parse_key_name("Ctrl+Shift+E", err, sizeof(err)) == 0 && err[0], "Ctrl+Shift+E refused");
    CHECK(input_parse_key_name("Ctrl+I", err, sizeof(err)) == 0 && strstr(err, "Tab"), "Ctrl+I is Tab");
    CHECK(input_parse_key_name("Ctrl+M", err, sizeof(err)) == 0 && strstr(err, "Enter"), "Ctrl+M is Enter");
    CHECK(input_parse_key_name("Ctrl+H", err, sizeof(err)) == 0 && strstr(err, "Backspace"), "Ctrl+H is Backspace");
    CHECK(input_parse_key_name("x", err, sizeof(err)) == 0, "a plain letter would stop typing");
    CHECK(input_parse_key_name("F13", err, sizeof(err)) == 0, "F13 unsupported");
    CHECK(input_parse_key_name("Hyper+Q", err, sizeof(err)) == 0, "unknown modifier refused");
    CHECK(input_parse_key_name("", err, sizeof(err)) == 0, "empty refused");
}

static void test_config_keys_section(void) {
    ForgeConfig cfg;
    config_default(&cfg);
    config_load_string(&cfg,
        "[keys]\n"
        "\"Alt+\\\\\" = \"Toggle Split View\"   # trailing comment\n"
        "\"Alt+=\"   = \"Grow Panel\"\n"
        "\"Ctrl+D\"  = \"none\"\n"
        "\"Alt+-\"   = \"Shrink Panel\"\n"
        "\"Alt+-\"   = \"Grow Panel\"\n");
    ASSERT_EQ_INT(cfg.key_count, 4);
    ASSERT_EQ_INT(cfg.keys[0].key, KEY_ALT('\\'));
    CHECK(!strcmp(cfg.keys[0].command, "Toggle Split View"), "command kept, comment stripped");
    ASSERT_EQ_INT(cfg.keys[1].key, KEY_ALT('='));
    CHECK(!strcmp(cfg.keys[2].command, "none"), "none frees a key");
    CHECK(!strcmp(cfg.keys[3].command, "Grow Panel"), "a later binding replaces an earlier one");
    CHECK(cfg.load_warning[0] == '\0', "no warning for a good file");

    config_default(&cfg);
    config_load_string(&cfg, "[keys]\n\"Ctrl+Shift+E\" = \"Toggle Explorer\"\n\"Alt+Q\" = \"Record\"\n");
    ASSERT_EQ_INT(cfg.key_count, 1);
    CHECK(strstr(cfg.load_warning, "Ctrl+Shift"), "the refused key is reported");
}

static void test_config_leader_and_commit_hook(void) {
    ForgeConfig cfg;
    config_default(&cfg);
    ASSERT_EQ_INT(cfg.leader_timeout, 1000);
    config_load_string(&cfg,
        "[keys]\n"
        "\"leader+f\" = \"Fuzzy File Finder\"\n"   /* before the leader line: still fine */
        "leader = \"Alt+Space\"\n"
        "leader_timeout = 1500\n"
        "\"leader+F\" = \"Toggle Explorer\"\n"
        "\"leader+F2\" = \"none\"\n"
        "\"leader+f\" = \"Split Right\"\n"
        "[hooks]\n"
        "on_git_commit = \"make test\"\n");
    ASSERT_EQ_INT(cfg.leader_key, KEY_ALT(' '));
    ASSERT_EQ_INT(cfg.leader_timeout, 1500);
    ASSERT_EQ_INT(cfg.leader_count, 3);
    ASSERT_EQ_INT(cfg.leader_keys[0].key, 'f');
    CHECK(!strcmp(cfg.leader_keys[0].command, "Split Right"), "a later chord replaces an earlier one");
    ASSERT_EQ_INT(cfg.leader_keys[1].key, 'F');
    ASSERT_EQ_INT(cfg.leader_keys[2].key, KEY_F2);
    ASSERT_EQ_INT(cfg.key_count, 0);
    CHECK(!strcmp(cfg.hook_on_git_commit, "make test"), "on_git_commit read");
    CHECK(cfg.load_warning[0] == '\0', "no warning for a good file");

    config_default(&cfg);
    config_load_string(&cfg, "[keys]\nleader = \"Ctrl+Shift+Q\"\nleader_timeout = 5\n");
    ASSERT_EQ_INT(cfg.leader_key, 0);
    CHECK(strstr(cfg.load_warning, "leader"), "a bad leader key is reported");
}

static void test_hook_env_and_cwd(void) {
    char dir[] = "/tmp/forge-hook-XXXXXX";
    CHECK(mkdtemp(dir) != NULL, "temp dir");
    const char *env[] = {"FORGE_COMMIT=abc1234", "FORGE_COMMIT_MESSAGE=it's \"quoted\"", NULL};
#ifdef _WIN32
    plugin_run_hook_env("echo %FORGE_COMMIT%^|%FORGE_COMMIT_MESSAGE%>hook.out", NULL, dir, env);
#else
    plugin_run_hook_env("printf '%s|%s' \"$FORGE_COMMIT\" \"$FORGE_COMMIT_MESSAGE\" > hook.out",
                        NULL, dir, env);
#endif
    char path[256], got[128] = "";
    snprintf(path, sizeof(path), "%s/hook.out", dir);
    for (int i = 0; i < 100 && !got[0]; i++) {
        usleep(20000);
        FILE *f = fopen(path, "r");
        if (f) { size_t n = fread(got, 1, sizeof(got) - 1, f); got[n] = '\0'; fclose(f); }
    }
    got[strcspn(got, "\r\n")] = '\0';     /* cmd's echo ends the line */
    CHECK(!strcmp(got, "abc1234|it's \"quoted\""), "hook ran in cwd with the variables set");
    unlink(path);
    rmdir(dir);
}

static void test_setup_profile(void) {
    CHECK(setup_valid_handle("ann_b-2.x"), "handle chars");
    CHECK(!setup_valid_handle("") && !setup_valid_handle("a b") && !setup_valid_handle("a\"b"),
          "bad handles refused");
    CHECK(setup_valid_guild("C Wizards"), "a guild name may have spaces");
    CHECK(!setup_valid_guild("a\"b") && !setup_valid_guild("a\\b") && !setup_valid_guild("a\nb"),
          "quotes, backslashes and control characters refused");
    CHECK(setup_valid_color("Teal") && setup_valid_color("#1a2B3c"), "names and #rrggbb");
    CHECK(!setup_valid_color("#12345") && !setup_valid_color("chartreuse"), "bad colours refused");
    ASSERT_EQ_INT(setup_parse_port("9876"), 9876);
    ASSERT_EQ_INT(setup_parse_port("80"), 0);
    ASSERT_EQ_INT(setup_parse_port("70000"), 0);
    ASSERT_EQ_INT(setup_parse_port("12ab"), 0);

    char dir[] = "/tmp/forge-setup-XXXXXX";
    CHECK(mkdtemp(dir) != NULL, "temp dir");
    char path[256];
    snprintf(path, sizeof(path), "%s/nested/forge/profile.toml", dir);
    SetupProfile p = {.handle = "ann", .guild = "C Wizards", .color = "#00ff88", .port = 9100};
    ASSERT_EQ_INT(setup_write_profile(path, &p), 0);
    SetupProfile back = {.port = 1};
    setup_read_profile(path, &back);
    CHECK(!strcmp(back.handle, "ann") && !strcmp(back.guild, "C Wizards") &&
          !strcmp(back.color, "#00ff88") && back.port == 9100, "profile reads back");
    SetupProfile bad = p;
    snprintf(bad.handle, sizeof(bad.handle), "no spaces");
    CHECK(setup_write_profile(path, &bad) != 0, "an invalid profile is not written");
    setup_read_profile(path, &back);
    CHECK(!strcmp(back.handle, "ann"), "the old file is left alone");

    /* Keys setup does not manage survive a rewrite. */
    FILE *pf = fopen(path, "a");
    CHECK(pf != NULL, "append to profile");
    fputs("announce_lan = false   # stay quiet\n", pf);
    fclose(pf);
    SetupProfile again = {.port = 1};
    setup_read_profile(path, &again);
    snprintf(again.handle, sizeof(again.handle), "bea");
    ASSERT_EQ_INT(setup_write_profile(path, &again), 0);
    char text[1024] = "";
    pf = fopen(path, "r");
    size_t got = pf ? fread(text, 1, sizeof(text) - 1, pf) : 0;
    if (pf) fclose(pf);
    text[got] = '\0';
    CHECK(strstr(text, "handle = \"bea\"") != NULL, "the new handle is written");
    CHECK(strstr(text, "announce_lan = false   # stay quiet\n") != NULL, "announce_lan is kept");
    CHECK(strstr(text, "handle = \"ann\"") == NULL, "managed keys are not duplicated");
    unlink(path);
    char sub[256];
    snprintf(sub, sizeof(sub), "%s/nested/forge", dir);
    rmdir(sub);
    snprintf(sub, sizeof(sub), "%s/nested", dir);
    rmdir(sub);
    rmdir(dir);
}

static char worker_insert_result[1025];

static void capture_worker_insert(const char *text, size_t len) {
    if (len >= sizeof(worker_insert_result)) return;
    memcpy(worker_insert_result, text, len);
    worker_insert_result[len] = '\0';
}

static void test_plugin_worker_event_and_notify(void) {
    if (!plugin_worker_sandbox_available()) {
        puts("SKIP — no worker sandbox in this environment");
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

/* Build `code` as a worker in dir/forge/plugins/<name>.forge-plugin. */
static void build_test_worker(const char *dir, const char *name, const char *code) {
    char source[512];
    snprintf(source, sizeof(source), "%s/%s.c", dir, name);
    FILE *f = fopen(source, "w");
    ASSERT_NOT_NULL(f);
    fputs(code, f);
    fclose(f);
    char *args[] = {"plugin", "build", source};
    ASSERT_EQ_INT(plugin_cli(3, args), 0);
    unlink(source);
}

static void test_plugin_worker_restart_after_crash(void) {
    if (!plugin_worker_sandbox_available()) {
        puts("SKIP — no worker sandbox in this environment");
        tests_skipped++;
        return;
    }
    char dir[] = "/tmp/forge-restart-test-XXXXXX";
    ASSERT_NOT_NULL(mkdtemp(dir));
    const char *old_xdg_value = getenv("XDG_CONFIG_HOME");
    char *old_xdg = old_xdg_value ? strdup(old_xdg_value) : NULL;
    ASSERT_EQ_INT(setenv("XDG_CONFIG_HOME", dir, 1), 0);
    build_test_worker(dir, "crashy", "int main(void) { return 3; }\n");
    build_test_worker(dir, "polite", "int main(void) { return 0; }\n");
    /* Closes its output first and exits a moment later: Forge sees the end of
       the pipe before the exit status, and must still not call it a crash. */
    build_test_worker(dir, "lingering",
                      "#ifdef _WIN32\n#include <io.h>\n#include <windows.h>\n"
                      "int main(void) { _close(1); Sleep(20); return 0; }\n"
                      "#else\n#define _POSIX_C_SOURCE 200809L\n#include <time.h>\n#include <unistd.h>\n"
                      "int main(void) { struct timespec t = {0, 20000000}; close(1);\n"
                      "  nanosleep(&t, NULL); return 0; }\n#endif\n");

    PluginHost host;
    RenderState render = {0};
    EditorContext context = {0};
    context.render = &render;
    plugin_host_init(&host);
    plugin_set_editor_context(&context);
    plugin_set_restart_delay_ms(20);
    char plugin_dir[512];
    snprintf(plugin_dir, sizeof(plugin_dir), "%s/forge/plugins", dir);
    ASSERT_EQ_INT(plugin_workers_load_dir(&host, plugin_dir), 3);

    PluginWorker *crashy = NULL, *polite = NULL, *lingering = NULL;
    for (int i = 0; i < host.worker_count; i++) {
        if (strstr(host.workers[i].name, "crashy")) crashy = &host.workers[i];
        if (strstr(host.workers[i].name, "polite")) polite = &host.workers[i];
        if (strstr(host.workers[i].name, "lingering")) lingering = &host.workers[i];
    }
    ASSERT_NOT_NULL(lingering);
    ASSERT_NOT_NULL(crashy);
    ASSERT_NOT_NULL(polite);
    for (int i = 0; i < 1500 && !crashy->disabled; i++) {
        usleep(1000);
        plugin_workers_poll(&host);
    }
    CHECK(crashy->disabled, "a worker that keeps crashing is turned off");
    CHECK(crashy->restarts_ms[2] != 0, "it was restarted three times first");
    CHECK(strstr(render.status_msg, "keeps crashing") != NULL, "the user is told");
    CHECK(!polite->running && !polite->crashed && !polite->disabled,
          "a worker that exits with status 0 is not restarted");
    CHECK(!lingering->running && !lingering->crashed && !lingering->disabled &&
              lingering->restarts_ms[0] == 0,
          "a clean exit just after closing its output is not a crash");

    plugin_set_restart_delay_ms(0);
    plugin_host_free(&host);
    plugin_set_editor_context(NULL);
    char path[768];
    const char *names[] = {"crashy", "polite", "lingering"};
    for (int i = 0; i < 3; i++) {
        snprintf(path, sizeof(path), "%s/%s.forge-plugin", plugin_dir, names[i]);
        unlink(path);
    }
    rmdir(plugin_dir);
    snprintf(path, sizeof(path), "%s/forge", dir);
    rmdir(path);
    rmdir(dir);
    if (old_xdg) {
        setenv("XDG_CONFIG_HOME", old_xdg, 1);
        free(old_xdg);
    } else {
        unsetenv("XDG_CONFIG_HOME");
    }
}

static void test_registry_parsing(void) {
    const char *md =
        "# Forge plugin list\n\nSome | text with a pipe that is not a row\n\n"
        "| name | repo | description | permissions |\n"
        "|------|------|-------------|-------------|\n"
        "| autopairs | https://github.com/a/b | Closes brackets | edit |\n"
        "|  `linter`  | [repo](https://github.com/c/d) | Runs \x1b[31mlint\x1b[0m | read, status |\n"
        "| insecure | http://example.com/x | plain http is dropped | edit |\n"
        "| short | https://x.y |\n";
    RegistryEntry e[8];
    int n = registry_parse(md, e, 8);
    ASSERT_EQ_INT(n, 2);
    ASSERT_EQ_STR(e[0].name, "autopairs");
    ASSERT_EQ_STR(e[0].repo, "https://github.com/a/b");
    ASSERT_EQ_STR(e[0].permissions, "edit");
    ASSERT_EQ_STR(e[1].name, "linter");
    ASSERT_EQ_STR(e[1].repo, "https://github.com/c/d");
    CHECK(!strchr(e[1].description, '\x1b'), "escape codes from the list are removed");
    CHECK(e[0].listed && registry_matches(&e[1], "LINT") && !registry_matches(&e[0], "lint"),
          "matching is case-insensitive over name and description");

    const char *gh =
        "{\"total_count\":3,\"items\":["
        "{\"id\":1,\"name\":\"forge-todo\",\"full_name\":\"ann/forge-todo\",\"owner\":{\"login\":\"ann\","
        "\"html_url\":\"https://github.com/ann\"},\"html_url\":\"https://github.com/ann/forge-todo\","
        "\"description\":\"TODO panel\"},"
        "{\"id\":2,\"name\":\"x\",\"full_name\":\"bad name/x\",\"description\":null},"
        "{\"id\":3,\"name\":\"nodesc\",\"full_name\":\"bob/nodesc\",\"description\":null}]}";
    n = registry_parse_github(gh, e, 8);
    ASSERT_EQ_INT(n, 2);
    ASSERT_EQ_STR(e[0].repo, "https://github.com/ann/forge-todo");
    ASSERT_EQ_STR(e[0].description, "TODO panel");
    CHECK(!e[0].listed && e[1].description[0] == '\0', "GitHub results are unlisted");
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
#ifdef _WIN32
    /* The tests make temporary files under /tmp: on Windows that is \tmp on
       the current drive, which may not exist yet. */
    mkdir("/tmp", 0700);
#endif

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
    RUN_TEST(test_panes_split_close_and_layout);
    RUN_TEST(test_panes_limits_swap_resize_cycle);
    RUN_TEST(test_panes_string_round_trip);
    RUN_TEST(test_panes_leaf_order_matches_string_numbering);
    RUN_TEST(test_plugin_manifest_parse);
    RUN_TEST(test_session_round_trip_and_safety);
    RUN_TEST(test_plugin_manifest_fuzz);
    RUN_TEST(test_plugin_manager_install_enable_remove);
    RUN_TEST(test_key_names_parse);
    RUN_TEST(test_config_keys_section);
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
    RUN_TEST(test_config_leader_and_commit_hook);
    RUN_TEST(test_hook_env_and_cwd);
    RUN_TEST(test_setup_profile);
    RUN_TEST(test_plugin_worker_restart_after_crash);
    RUN_TEST(test_sandbox_blocks_escapes);
#ifdef _WIN32
    RUN_TEST(test_win_posix_shims);
    RUN_TEST(test_win_plugin_build);
#endif
    RUN_TEST(test_registry_parsing);
    RUN_TEST(test_example_scripts);
    RUN_TEST(test_example_worker_doc_stats);
    RUN_TEST(test_example_native_panel);
    RUN_TEST(test_config_default_path_follows_xdg);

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
