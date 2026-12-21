/*
 * test_features.c — tests for the editor features added on top of the
 * original core: prompts, crash recovery, key parsing, text operations,
 * macros, layout and more. Included by test_main.c (shares its harness).
 */
#include <signal.h>
#include "../core/input.h"
#include "../core/prompt.h"
#include "../core/recovery.h"
#include "../core/lang.h"
#include "../core/plugin.h"
#include "../core/textops.h"
#include "../core/findbar.h"
#include "../core/loclist.h"
#include "../core/macro.h"
#include "../core/wrap.h"
#include "../core/layout.h"
#include "../core/explorer.h"
#include "../core/render.h"
#include "../core/lspedit.h"
#include "../core/ui.h"
#include "../core/undo.h"
#include "../core/palette.h"

/* ── Prompt ──────────────────────────────────────────────────── */

static void test_prompt_choice_and_cancel(void) {
    Prompt p = {0};
    prompt_open_choice(&p, 7, 3, "Unsaved", "s:Save all|d:Discard|c:Cancel");
    ASSERT_EQ_INT(p.choice_count, 3);
    ASSERT_EQ_INT(prompt_handle_key(&p, 'x'), PROMPT_RESULT_NONE);
    CHECK(p.active, "unknown keys keep the prompt open");
    ASSERT_EQ_INT(prompt_handle_key(&p, 'D'), PROMPT_RESULT_CHOICE);
    ASSERT_EQ_INT(p.choice, 'd');
    ASSERT_EQ_INT(p.kind, 7);
    ASSERT_EQ_INT(p.target, 3);
    CHECK(!p.active, "choice closes the prompt");
    prompt_open_choice(&p, 1, 0, "Q", "s:Save|c:Cancel");
    ASSERT_EQ_INT(prompt_handle_key(&p, KEY_ESC), PROMPT_RESULT_CANCEL);
}

static void test_prompt_text_editing(void) {
    Prompt p = {0};
    prompt_open_text(&p, 2, 0, "Save as:", "/tmp/ab");
    prompt_handle_key(&p, KEY_ARROW_LEFT);
    prompt_handle_key(&p, 'X');
    ASSERT_EQ_STR(p.input, "/tmp/aXb");
    prompt_handle_key(&p, KEY_BACKSPACE);
    prompt_handle_key(&p, KEY_END);
    prompt_handle_key(&p, KEY_UNICODE_BASE + 0x00e9); /* é */
    ASSERT_EQ_STR(p.input, "/tmp/ab\xc3\xa9");
    prompt_handle_key(&p, KEY_BACKSPACE);
    ASSERT_EQ_STR(p.input, "/tmp/ab");
    ASSERT_EQ_INT(prompt_handle_key(&p, '\r'), PROMPT_RESULT_SUBMIT);
}

/* ── Key parsing ─────────────────────────────────────────────── */

static int parse_key(const char *bytes) {
    int used = 0;
    return input_parse_bytes((const unsigned char *)bytes, (int)strlen(bytes), &used);
}

static void test_input_parses_modified_keys(void) {
    ASSERT_EQ_INT(parse_key("\x1b" "s"), KEY_ALT('s'));
    ASSERT_EQ_INT(parse_key("\x1b" "\r"), KEY_ALT_ENTER);
    ASSERT_EQ_INT(parse_key("\x1b[Z"), KEY_SHIFT_TAB);
    ASSERT_EQ_INT(parse_key("\x1b[1;3A"), KEY_ALT_UP);
    ASSERT_EQ_INT(parse_key("\x1b[1;3B"), KEY_ALT_DOWN);
    ASSERT_EQ_INT(parse_key("\x1b[I"), KEY_FOCUS_IN);
    ASSERT_EQ_INT(parse_key("\x1bOQ"), KEY_F2);
    ASSERT_EQ_INT(parse_key("\x1b[12~"), KEY_F2);
    ASSERT_EQ_INT(parse_key("\x1b[A"), KEY_ARROW_UP);
    ASSERT_EQ_INT(parse_key("\x1f"), KEY_CTRL_SLASH);
    ASSERT_EQ_INT(parse_key("\xc3\xa9"), KEY_UNICODE_BASE + 0xe9);

    /* Esc typed right before F6 must not swallow F6's ESC. */
    int used = 0;
    const unsigned char seq[] = "\x1b\x1b[17~";
    ASSERT_EQ_INT(input_parse_bytes(seq, 6, &used), KEY_ESC);
    ASSERT_EQ_INT(used, 1);
    ASSERT_EQ_INT(input_parse_bytes(seq + used, 6 - used, &used), KEY_F6);
}


/* ── Wrap-aware screen mapping (render.c) ─────────────────────── */

static void test_render_wrap_mapping(void) {
    const char *text = "alpha beta gamma delta epsilon zeta eta theta iota\nshort\n";
    Buffer *b = buffer_new(text, strlen(text));
    UIRegistry ui;
    ui_init(&ui, 30, 10);
    ui_register_builtins(&ui);
    ui_layout(&ui, false, true, false, 0, false);
    RenderState r;
    render_init(&r, 30, 10);
    r.soft_wrap = true;
    r.viewport_row = 2;   /* pane placed below a 2-row dock ... */
    r.viewport_col = 5;   /* ... and right of a 5-column one */
    render_prepare_view(&r, b, &ui, 0, 0);
    CHECK(r.text_cols_last > 0 && r.text_cols_last < 30, "text columns inside pane");

    /* Every byte of the wrapped line maps to a cell and back. */
    char *l0 = buffer_get_line(b, 0);
    int n = (int)strlen(l0);
    int max_row = 0;
    for (int i = 0; i <= n; i++) {
        int sr = 0, sc = 0, line = -1, col = -1;
        CHECK(render_pos_to_screen(&r, b, 0, i, &sr, &sc), "byte on screen");
        CHECK(sr > 2 && sc > 5, "inside the pane viewport");
        CHECK(render_screen_to_pos(&r, b, sr, sc, &line, &col), "cell maps back");
        ASSERT_EQ_INT(line, 0);
        ASSERT_EQ_INT(col, i);
        if (sr > max_row) max_row = sr;
    }
    CHECK(max_row >= 3 + 2, "51 bytes in ~24 columns take at least 3 rows");

    /* Line 1 starts on the row after the last wrapped row of line 0. */
    int sr1 = 0, sc1 = 0;
    CHECK(render_pos_to_screen(&r, b, 1, 0, &sr1, &sc1), "line 1 on screen");
    ASSERT_EQ_INT(sr1, max_row + 1);

    /* Down walks the wrapped rows, keeping the goal column, then reaches
       line 1; Up comes back to the last row of line 0. */
    int line = 0, byte = 2, goal = -1, prev_row = 0, sc = 0;
    render_pos_to_screen(&r, b, line, byte, &prev_row, &sc);
    int start_col = sc;
    int steps = 0;
    while (line == 0 && steps < 10) {
        CHECK(render_visual_move(&r, b, &line, &byte, 1, &goal), "visual move");
        int row = 0;
        render_pos_to_screen(&r, b, line, byte, &row, &sc);
        ASSERT_EQ_INT(row, prev_row + 1);
        if (line == 0) ASSERT_EQ_INT(sc, start_col);
        prev_row = row;
        steps++;
    }
    ASSERT_EQ_INT(line, 1);
    ASSERT_EQ_INT(steps, max_row - 2);
    CHECK(render_visual_move(&r, b, &line, &byte, -1, &goal), "visual move up");
    ASSERT_EQ_INT(line, 0);
    int row = 0;
    render_pos_to_screen(&r, b, line, byte, &row, &sc);
    ASSERT_EQ_INT(row, max_row);

    /* Without wrap, visual moves are declined (the editor moves by line). */
    r.soft_wrap = false;
    CHECK(!render_visual_move(&r, b, &line, &byte, 1, &goal), "no visual move unwrapped");

    free(l0);
    render_free(&r);
    buffer_free(b);
}


/* ── LSP edits ───────────────────────────────────────────────── */

static LSPTextEdit mk_edit(const char *uri, int sl, int sc, int el, int ec, const char *t) {
    LSPTextEdit e;
    memset(&e, 0, sizeof(e));
    snprintf(e.uri, sizeof(e.uri), "%s", uri);
    e.start_line = sl; e.start_col = sc; e.end_line = el; e.end_col = ec;
    e.new_text = (char *)t;
    return e;
}

static void test_lspedit_apply(void) {
    /* "é" is 2 bytes but 1 UTF-16 unit; "😀" is 4 bytes and 2 units. */
    const char *text = "int \xc3\xa9x = 1;\nfoo(\xf0\x9f\x98\x80, x);\nend";
    size_t len = strlen(text);
    ASSERT_EQ_INT((int)lspedit_offset(text, len, 0, 5), 6);      /* after "int é" */
    ASSERT_EQ_INT((int)lspedit_offset(text, len, 1, 6), 13 + 8); /* after "foo(😀" */
    ASSERT_EQ_INT((int)lspedit_offset(text, len, 9, 0), (int)len);   /* past the end */
    ASSERT_EQ_INT((int)lspedit_offset(text, len, 0, 99), 12);        /* clamped to line end */

    LSPTextEdit edits[4] = {
        mk_edit("file:///a", 1, 8, 1, 9, "y"),        /* x -> y on line 1 (after "foo(😀, ") */
        mk_edit("file:///a", 0, 5, 0, 6, "y"),        /* éx -> éy */
        mk_edit("file:///b", 0, 0, 0, 3, "long"),     /* other file: ignored */
        mk_edit("file:///a", 2, 3, 2, 3, "\n"),       /* insert at the very end */
    };
    LSPWorkspaceEdit we = { edits, 4, 4, false };
    size_t out_len = 0;
    char err[128];
    char *out = lspedit_apply(text, len, &we, "file:///a", &out_len, err, sizeof(err));
    CHECK(out != NULL, err);
    ASSERT_EQ_STR(out, "int \xc3\xa9y = 1;\nfoo(\xf0\x9f\x98\x80, y);\nend\n");
    ASSERT_EQ_INT((int)out_len, (int)strlen(out));
    free(out);

    /* Two inserts at one position keep the server's order. */
    LSPTextEdit ins[2] = { mk_edit("u", 0, 0, 0, 0, "a"), mk_edit("u", 0, 0, 0, 0, "b") };
    LSPWorkspaceEdit we2 = { ins, 2, 2, false };
    out = lspedit_apply("x", 1, &we2, "u", &out_len, err, sizeof(err));
    ASSERT_EQ_STR(out, "abx");
    free(out);

    /* Overlap is refused as a whole. */
    LSPTextEdit ov[2] = { mk_edit("u", 0, 0, 0, 3, "A"), mk_edit("u", 0, 2, 0, 4, "B") };
    LSPWorkspaceEdit we3 = { ov, 2, 2, false };
    out = lspedit_apply("abcdef", 6, &we3, "u", &out_len, err, sizeof(err));
    CHECK(out == NULL && strstr(err, "overlapping") != NULL, "overlap refused");

    /* Multi-line replacement (formatter style). */
    LSPTextEdit ml[1] = { mk_edit("u", 0, 3, 2, 0, "\n  ") };
    LSPWorkspaceEdit we4 = { ml, 1, 1, false };
    out = lspedit_apply("if {\nx\n}", 8, &we4, "u", &out_len, err, sizeof(err));
    ASSERT_EQ_STR(out, "if \n  }");
    free(out);
}

/* ── Crash recovery ──────────────────────────────────────────── */

static void test_recovery_swap_roundtrip(void) {
    char dir[] = "/tmp/forge-swap-XXXXXX";
    CHECK(mkdtemp(dir) != NULL, "mkdtemp");
    char swapdir[256];
    snprintf(swapdir, sizeof(swapdir), "%s/nested/swap", dir);
    recovery_set_dir(swapdir);
    const char *file = "/home/someone/project/src/a%b.c";
    CHECK(!swap_exists(file), "no swap yet");
    ASSERT_EQ_INT(swap_write(file, "unsaved\nwork\n", 13), 0);
    CHECK(swap_exists(file), "swap written");
    char path[1400];
    CHECK(swap_path_for(file, path, sizeof(path)), "swap path");
    CHECK(strstr(path, "%home%someone%project%src%a%%b.c.swp") != NULL, path);
    struct stat sb;
#ifndef _WIN32   /* no Unix permission bits on Windows */
    CHECK(stat(path, &sb) == 0 && (sb.st_mode & 0777) == 0600, "swap is private");
#else
    (void)sb;
#endif
    size_t len = 0;
    char *back = swap_read(file, &len);
    ASSERT_NOT_NULL(back);
    ASSERT_EQ_INT(len, 13);
    ASSERT_EQ_STR(back, "unsaved\nwork\n");
    free(back);
    /* Very long paths still map to a valid file name. */
    char longp[700];
    memset(longp, 'x', sizeof(longp));
    longp[0] = '/';
    longp[sizeof(longp) - 1] = '\0';
    ASSERT_EQ_INT(swap_write(longp, "z", 1), 0);
    CHECK(swap_exists(longp), "hashed swap name");
    swap_remove(longp);
    swap_remove(file);
    CHECK(!swap_exists(file), "swap removed");
    recovery_set_dir(NULL);
    (void)rm_tree(dir);
}

static void test_recovery_diff_summary_and_stamps(void) {
    char out[160];
    const char *a = "one\ntwo\nthree\nfour\n";
    const char *b = "one\nTWO\nthree\nfour\nfive\n";
    recovery_diff_summary(a, strlen(a), b, strlen(b), out, sizeof(out));
    ASSERT_EQ_STR(out, "differs from line 2: +4/-3 lines");
    recovery_diff_summary(a, strlen(a), a, strlen(a), out, sizeof(out));
    ASSERT_EQ_STR(out, "identical to the file on disk");

    char path[] = "/tmp/forge-stamp-XXXXXX";
    int fd = mkstemp(path);
    CHECK(fd >= 0, "mkstemp");
    (void)write(fd, "a", 1);
    close(fd);
    FileStamp s1, s2;
    CHECK(file_stamp(path, &s1), "stamp");
    file_stamp(path, &s2);
    CHECK(!file_stamp_changed(&s1, &s2), "unchanged");
    write_temp_file(path, "longer content");
    file_stamp(path, &s2);
    CHECK(file_stamp_changed(&s1, &s2), "size change detected");
    unlink(path);
    file_stamp(path, &s2);
    CHECK(!s2.valid && file_stamp_changed(&s1, &s2), "deletion detected");
}

static void test_buffer_save_new_file_honours_umask(void) {
    char dir[] = "/tmp/forge-umask-XXXXXX";
    CHECK(mkdtemp(dir) != NULL, "mkdtemp");
    char path[300];
    snprintf(path, sizeof(path), "%s/new.txt", dir);
    mode_t old = umask(022);
    Buffer *b = buffer_new("x", 1);
    ASSERT_EQ_INT(buffer_save(b, path), 0);
    umask(old);
    struct stat sb;
    CHECK(stat(path, &sb) == 0, "saved");
#ifndef _WIN32
    ASSERT_EQ_INT(sb.st_mode & 0777, 0644);
#endif
    buffer_free(b);
    unlink(path);
    rmdir(dir);
}

/* ── Per-language config, tabs, formatter runner ─────────────── */

static void test_config_lang_sections_and_inline_comments(void) {
    ForgeConfig cfg;
    config_default(&cfg);
    config_load_string(&cfg,
        "[editor]\n"
        "theme = \"dracula\"   # trailing comment\n"
        "use_spaces = true # x\n"
        "tab_width = 8\n"
        "[lang.python]\n"
        "indent = 2\n"
        "lsp = \"pylsp --check-parent-process\"\n"
        "[lang.go]\n"
        "use_spaces = false\n"
        "formatter = \"gofmt -w $FILE # not a comment\"\n");
    ASSERT_EQ_STR(cfg.theme_name, "dracula");
    CHECK(cfg.use_spaces, "inline comment must not break booleans");
    ASSERT_EQ_INT(config_indent_width(&cfg, "python"), 2);
    ASSERT_EQ_INT(config_indent_width(&cfg, "rust"), 8);
    CHECK(config_use_spaces(&cfg, "python"), "python inherits spaces");
    CHECK(!config_use_spaces(&cfg, "go"), "go uses tabs");
    CHECK(!config_use_spaces(&cfg, "make"), "make always uses tabs");
    const LangConfig *py = config_lang(&cfg, "python");
    ASSERT_NOT_NULL(py);
    ASSERT_EQ_STR(py->lsp, "pylsp --check-parent-process");
    ASSERT_EQ_STR(config_lang(&cfg, "go")->formatter, "gofmt -w $FILE # not a comment");
    ASSERT_EQ_STR(config_lang(&cfg, "c")->formatter, "clang-format -i $FILE");
}

static void test_lang_detection(void) {
    ASSERT_EQ_STR(lang_for_path("/x/main.c")->id, "c");
    ASSERT_EQ_STR(lang_for_path("/x/a.HPP")->id, "cpp");
    ASSERT_EQ_STR(lang_for_path("/x/Makefile")->id, "make");
    ASSERT_EQ_STR(lang_for_path("script.py")->id, "python");
    ASSERT_EQ_STR(lang_for_path("/x/README")->id, "text");
    ASSERT_EQ_STR(lang_for_path(NULL)->id, "text");
    ASSERT_EQ_STR(lang_for_path("a.lua")->line_comment, "--");
    CHECK(lang_for_path("a.yaml")->indent_after_colon, "yaml indents after colon");
}

static void test_utf8_tab_stops(void) {
    utf8_set_tab_width(4);
    const char *s = "a\tb\t\tc";
    ASSERT_EQ_INT(utf8_display_col(s, strlen(s), 1), 1);
    ASSERT_EQ_INT(utf8_display_col(s, strlen(s), 2), 4);   /* after first tab */
    ASSERT_EQ_INT(utf8_display_col(s, strlen(s), 4), 8);
    ASSERT_EQ_INT(utf8_display_col(s, strlen(s), 5), 12);
    ASSERT_EQ_INT(utf8_byte_col(s, strlen(s), 2), 1);       /* inside the tab */
    ASSERT_EQ_INT(utf8_byte_col(s, strlen(s), 4), 2);
    ASSERT_EQ_INT(utf8_display_width(s, strlen(s)), 13);
    utf8_set_tab_width(8);
    ASSERT_EQ_INT(utf8_display_col(s, strlen(s), 2), 8);
    utf8_set_tab_width(4);
}

static void test_plugin_sync_command(void) {
    char err[128];
    char path[] = "/tmp/forge-fmt-XXXXXX";
    int fd = mkstemp(path);
    CHECK(fd >= 0, "mkstemp");
    close(fd);
    write_temp_file(path, "b\na\n");
#ifdef _WIN32
    /* cmd.exe: $FILE becomes "path", the redirect replaces the file. */
    ASSERT_EQ_INT(plugin_run_command_sync("echo a>$FILE", path, 5000, err, sizeof(err)), 0);
    FILE *f = fopen(path, "r");
    char buf[16] = {0};
    CHECK(f && fread(buf, 1, sizeof(buf) - 1, f) > 0, "read back");
    fclose(f);
    ASSERT_EQ_STR(buf, "a\r\n");
    ASSERT_EQ_INT(plugin_run_command_sync("echo boom 1>&2 & exit 3", path, 5000, err, sizeof(err)), 3);
    CHECK(strstr(err, "boom") != NULL, "stderr captured");
    ASSERT_EQ_INT(plugin_run_command_sync("ping -n 6 127.0.0.1 >NUL", path, 100, err, sizeof(err)), -2);
#else
    ASSERT_EQ_INT(plugin_run_command_sync("sort -o $FILE $FILE", path, 5000, err, sizeof(err)), 0);
    FILE *f = fopen(path, "r");
    char buf[16] = {0};
    CHECK(f && fread(buf, 1, sizeof(buf) - 1, f) > 0, "read back");
    fclose(f);
    ASSERT_EQ_STR(buf, "a\nb\n");
    ASSERT_EQ_INT(plugin_run_command_sync("echo boom >&2; exit 3", path, 5000, err, sizeof(err)), 3);
    CHECK(strstr(err, "boom") != NULL, "stderr captured");
    ASSERT_EQ_INT(plugin_run_command_sync("sleep 5", path, 100, err, sizeof(err)), -2);
#endif
    unlink(path);
}

/* ── Text operations ─────────────────────────────────────────── */

static void test_textops_smart_newline(void) {
    size_t trim = 0;
    const LangInfo *c = lang_by_id("c");
    TextInsert t = textops_smart_newline("    if (x) {", 12, 12, c, 4, true, &trim);
    ASSERT_EQ_STR(t.text, "\n        ");
    ASSERT_EQ_INT(t.cursor, 9);
    free(t.text);
    /* {|} splits onto three lines with the cursor in the middle */
    t = textops_smart_newline("f() {}", 6, 5, c, 4, true, &trim);
    ASSERT_EQ_STR(t.text, "\n    \n");
    ASSERT_EQ_INT(t.cursor, 5);
    free(t.text);
    /* Python ':' indents, tabs when configured */
    t = textops_smart_newline("\tdef f():", 9, 9, lang_by_id("python"), 4, false, &trim);
    ASSERT_EQ_STR(t.text, "\n\t\t");
    free(t.text);
    /* plain line keeps indent and drops trailing spaces before the cursor */
    t = textops_smart_newline("  x = 1   ", 10, 10, c, 4, true, &trim);
    ASSERT_EQ_STR(t.text, "\n  ");
    ASSERT_EQ_INT(trim, 3);
    free(t.text);
    ASSERT_EQ_INT(textops_closer_indent("        ", 8, "    if (x) {", 12, 4), 4);
    ASSERT_EQ_INT(textops_closer_indent("        ", 8, "        y();", 12, 4), 4);
    ASSERT_EQ_INT(textops_closer_indent("  x", 3, "a", 1, 4), -1);
}

static void test_textops_shift_and_comment(void) {
    size_t n = 0;
    char *r = textops_shift_lines("a\n\n  b\n", 7, false, 2, true, &n);
    ASSERT_EQ_STR(r, "  a\n\n    b\n");
    free(r);
    r = textops_shift_lines("\ta\n  b\n    c", 13, true, 4, false, &n);
    ASSERT_EQ_STR(r, "a\nb\nc");
    free(r);
    const LangInfo *c = lang_by_id("c");
    r = textops_toggle_comment("  int a;\n\n    b();", 19, c, &n);
    ASSERT_EQ_STR(r, "  // int a;\n\n  //   b();");
    char *back = textops_toggle_comment(r, n, c, &n);
    ASSERT_EQ_STR(back, "  int a;\n\n    b();");
    free(r); free(back);
    r = textops_toggle_comment("x = 1", 5, lang_by_id("python"), &n);
    ASSERT_EQ_STR(r, "# x = 1");
    free(r);
    r = textops_toggle_comment("body {}", 7, lang_by_id("css"), &n);
    ASSERT_EQ_STR(r, "/* body {} */");
    char *u = textops_toggle_comment(r, n, lang_by_id("css"), &n);
    ASSERT_EQ_STR(u, "body {}");
    free(r); free(u);
    CHECK(textops_toggle_comment("{}", 2, lang_by_id("json"), &n) == NULL, "json has no comments");
}

static void test_textops_move_lines(void) {
    size_t n = 0;
    char *r = textops_move_lines("a\nb\nc\n", 6, 1, 1, true, &n);
    ASSERT_EQ_STR(r, "b\na\nc\n");
    free(r);
    r = textops_move_lines("a\nb\nc", 5, 1, 1, false, &n);
    ASSERT_EQ_STR(r, "a\nc\nb");
    free(r);
    r = textops_move_lines("a\nb\nc", 5, 0, 1, false, &n);
    ASSERT_EQ_STR(r, "c\na\nb");
    free(r);
    CHECK(textops_move_lines("a\nb", 3, 0, 0, true, &n) == NULL, "top line cannot move up");
    CHECK(textops_move_lines("a\nb\n", 4, 1, 1, false, &n) == NULL, "last line cannot move down");
}

static void test_textops_brackets_and_line_endings(void) {
    const char *s = "f(a[1], \")\") { x }";
    long at = 0;
    ASSERT_EQ_INT(textops_match_bracket(s, strlen(s), 1, &at), 11);
    ASSERT_EQ_INT(at, 1);
    ASSERT_EQ_INT(textops_match_bracket(s, strlen(s), 12, &at), 1); /* just after ')' */
    ASSERT_EQ_INT(textops_match_bracket(s, strlen(s), 13, &at), 17);
    ASSERT_EQ_INT(textops_match_bracket(s, strlen(s), 7, &at), -1);
    size_t n = 0;
    CHECK(textops_detect_crlf("a\r\nb", 4), "crlf");
    CHECK(!textops_detect_crlf("a\nb\r\n", 5), "first ending decides");
    char *r = textops_crlf_to_lf("a\r\nb\rc\r\n", 9, &n);
    ASSERT_EQ_STR(r, "a\nb\rc\n");
    free(r);
    r = textops_trim_trailing_ws("a  \n\tb\t\n  \n", 11, &n);
    ASSERT_EQ_STR(r, "a\n\tb\n\n");
    free(r);
    r = textops_ensure_final_newline("x", 1, &n);
    ASSERT_EQ_STR(r, "x\n");
    free(r);
    r = textops_ensure_final_newline("", 0, &n);
    ASSERT_EQ_STR(r, "");
    free(r);
}

static void test_textops_find_and_replace(void) {
    const char *s = "aaaa foo Foo food éfoo";
    TextMatch m[8];
    char err[128];
    /* non-overlapping */
    ASSERT_EQ_INT(textops_find_all(s, strlen(s), "aa", TEXTOPS_CASE, m, 8, err, sizeof(err)), 2);
    ASSERT_EQ_INT(m[1].start, 2);
    ASSERT_EQ_INT(textops_find_all(s, strlen(s), "foo", 0, m, 8, err, sizeof(err)), 4);
    ASSERT_EQ_INT(textops_find_all(s, strlen(s), "foo", TEXTOPS_CASE, m, 8, err, sizeof(err)), 3);
    /* whole word: "food" and "éfoo" (é is a letter) do not count */
    ASSERT_EQ_INT(textops_find_all(s, strlen(s), "foo", TEXTOPS_WORD, m, 8, err, sizeof(err)), 2);
    ASSERT_EQ_INT(textops_find_all(s, strlen(s), "", 0, m, 8, err, sizeof(err)), 0);
#ifdef _WIN32
    /* No POSIX regex on Windows yet: regex mode says so. */
    ASSERT_EQ_INT(textops_find_all(s, strlen(s), "fo+d?", TEXTOPS_REGEX, m, 8, err, sizeof(err)), -1);
    CHECK(strstr(err, "not available") != NULL, "regex mode explains itself");
    size_t n = 0;
    long count = 0;
    char *r;
#else
    ASSERT_EQ_INT(textops_find_all(s, strlen(s), "fo+d?", TEXTOPS_REGEX, m, 8, err, sizeof(err)), 4);
    ASSERT_EQ_INT(textops_find_all(s, strlen(s), "(", TEXTOPS_REGEX, m, 8, err, sizeof(err)), -1);
    CHECK(err[0] != '\0', "regex error message");
    /* empty regex matches are skipped, not looped on */
    ASSERT_EQ_INT(textops_find_all("abc", 3, "x*", TEXTOPS_REGEX, m, 8, err, sizeof(err)), 0);
    ASSERT_EQ_INT(textops_find_all("ab\nab", 5, "^ab", TEXTOPS_REGEX, m, 8, err, sizeof(err)), 2);
    size_t n = 0;
    long count = 0;
    char *r = textops_replace_all("x=1, y=22", 9, "([a-z])=([0-9]+)", "\\2:\\1",
                                  TEXTOPS_REGEX | TEXTOPS_CASE, &n, &count, err, sizeof(err));
    ASSERT_EQ_STR(r, "1:x, 22:y");
    ASSERT_EQ_INT(count, 2);
    free(r);
#endif
    r = textops_replace_all("café cafe", 10, "café", "tea", TEXTOPS_CASE, &n, &count, err, sizeof(err));
    ASSERT_EQ_STR(r, "tea cafe");
    free(r);
}

static void test_findbar_keys_and_matches(void) {
    FindBar fb;
    memset(&fb, 0, sizeof(fb));
    fb.current = -1;
    findbar_open(&fb, false, "foo");
    CHECK(fb.open && !fb.show_replace && fb.select_all, "seeded and selected");
    /* typing replaces the seeded query */
    ASSERT_EQ_INT(findbar_handle_key(&fb, 'b'), FB_QUERY_CHANGED);
    ASSERT_EQ_STR(fb.find, "b");
    ASSERT_EQ_INT(findbar_handle_key(&fb, KEY_UNICODE_BASE + 0xe9), FB_QUERY_CHANGED);
    ASSERT_EQ_STR(fb.find, "b\xc3\xa9");
    ASSERT_EQ_INT(findbar_handle_key(&fb, KEY_BACKSPACE), FB_QUERY_CHANGED);
    ASSERT_EQ_STR(fb.find, "b");
    ASSERT_EQ_INT(findbar_handle_key(&fb, '\r'), FB_NEXT);
    ASSERT_EQ_INT(findbar_handle_key(&fb, KEY_ARROW_UP), FB_PREV);
    ASSERT_EQ_INT(findbar_handle_key(&fb, KEY_ALT('a')), FB_NONE); /* no replace row */
    ASSERT_EQ_INT(findbar_handle_key(&fb, '\t'), FB_NONE);
    CHECK(fb.show_replace && fb.focus == 1, "tab moves to replace");
    ASSERT_EQ_INT(findbar_handle_key(&fb, 'x'), FB_NONE);
    ASSERT_EQ_STR(fb.repl, "x");
    ASSERT_EQ_INT(findbar_handle_key(&fb, '\r'), FB_REPLACE);
    ASSERT_EQ_INT(findbar_handle_key(&fb, KEY_ALT('a')), FB_REPLACE_ALL);
    ASSERT_EQ_INT(findbar_handle_key(&fb, KEY_ALT('c')), FB_QUERY_CHANGED);
    CHECK(fb.flags & TEXTOPS_CASE, "case toggle");
    ASSERT_EQ_INT(findbar_handle_key(&fb, KEY_CTRL_S), FB_PASS);
    ASSERT_EQ_INT(findbar_handle_key(&fb, KEY_ESC), FB_CLOSE);

    /* matching, caching and wrap-around */
    memset(&fb, 0, sizeof(fb));
    fb.current = -1;
    findbar_open(&fb, false, "ab");
    const char *text = "ab ab ab";
    CHECK(findbar_search(&fb, text, 8, 1, 1), "first search runs");
    CHECK(!findbar_search(&fb, text, 8, 1, 1), "cached");
    CHECK(findbar_stale(&fb, 1, 2), "new revision is stale");
    ASSERT_EQ_INT(fb.count, 3);
    ASSERT_EQ_INT(findbar_nearest(&fb, 0), 0);
    ASSERT_EQ_INT(findbar_nearest(&fb, 4), 2);
    ASSERT_EQ_INT(findbar_nearest(&fb, 7), 0); /* wraps */
    char buf[48];
    fb.current = 1;
    findbar_count_text(&fb, buf, sizeof(buf));
    ASSERT_EQ_STR(buf, "2 of 3");
    fb.flags = TEXTOPS_REGEX;
    snprintf(fb.find, sizeof(fb.find), "a(");
    fb.find_len = 2;
    findbar_search(&fb, text, 8, 1, 1);
    findbar_count_text(&fb, buf, sizeof(buf));
    ASSERT_EQ_STR(buf, "Bad regex");
    ASSERT_EQ_INT(fb.current, -1);
    ASSERT_EQ_INT(findbar_height(&fb), 1);
    findbar_free(&fb);
}

static void test_loclist_parse_and_navigation(void) {
    char *path = NULL;
    int line = 0, col = 0;
    const char *text = NULL;
    CHECK(loclist_parse_grep_line("src/a.c:12:5:int x = 1;", &path, &line, &col, &text), "vimgrep");
    ASSERT_EQ_STR(path, "src/a.c");
    ASSERT_EQ_INT(line, 12);
    ASSERT_EQ_INT(col, 5);
    ASSERT_EQ_STR(text, "int x = 1;");
    free(path);
    /* grep -n has no column; text may itself look like "n:" */
    CHECK(loclist_parse_grep_line("./b.c:3:a:1: b", &path, &line, &col, &text), "grep -n");
    ASSERT_EQ_STR(path, "./b.c");
    ASSERT_EQ_INT(line, 3);
    ASSERT_EQ_INT(col, 0);
    ASSERT_EQ_STR(text, "a:1: b");
    free(path);
    /* colons in the path */
    CHECK(loclist_parse_grep_line("dir:x/f.c:7:1:y", &path, &line, &col, &text), "colon path");
    ASSERT_EQ_STR(path, "dir:x/f.c");
    free(path);
    CHECK(!loclist_parse_grep_line("no location here", &path, &line, &col, &text), "rejects");

    LocList ll;
    memset(&ll, 0, sizeof(ll));
    loclist_add(&ll, "a.c", 1, 1, "x\ty\x1b[31m");
    loclist_add(&ll, "b.c", 2, 0, "z");
    ASSERT_EQ_STR(ll.items[0].text, "x y[31m"); /* tab→space, ESC dropped */
    ll.visible = ll.focused = true;
    ASSERT_EQ_INT(loclist_handle_key(&ll, KEY_ARROW_DOWN), LL_NONE);
    ASSERT_EQ_INT(ll.selected, 1);
    ASSERT_EQ_INT(loclist_handle_key(&ll, '\r'), LL_OPEN);
    CHECK(loclist_step(&ll, 1) && ll.selected == 0, "step wraps");
    ASSERT_EQ_INT(loclist_handle_key(&ll, KEY_CTRL_S), LL_PASS);
    ASSERT_EQ_INT(loclist_handle_key(&ll, KEY_ESC), LL_CLOSE);

    /* real search through rg or grep in a temp tree */
    char dir[] = "/tmp/forge-ll-XXXXXX";
    CHECK(mkdtemp(dir) != NULL, "mkdtemp");
    char f[256];
    snprintf(f, sizeof(f), "%s/one.txt", dir);
    FILE *fp = fopen(f, "w");
    fputs("alpha\nneedle here\nbeta needle\n", fp);
    fclose(fp);
    char err[256];
    int n = loclist_search(&ll, dir, "needle", false, true, 5000, err, sizeof(err));
    if (n < 0 && strstr(err, "neither rg nor grep")) {
        puts("SKIP — neither rg nor grep is installed");
        tests_skipped++;
        unlink(f);
        rmdir(dir);
        return;
    }
    ASSERT_EQ_INT(n, 2);
    ASSERT_EQ_STR(ll.items[0].path, "one.txt");
    ASSERT_EQ_INT(ll.items[1].line, 3);
    ASSERT_EQ_INT(loclist_search(&ll, dir, "nothing-matches-this", false, true, 5000, err, sizeof(err)), 0);
    unlink(f);
    rmdir(dir);
    loclist_free(&ll);
}

static void test_macro_record_and_replay(void) {
    static Macro m;
    memset(&m, 0, sizeof(m));
    CHECK(!macro_play(&m, 1), "nothing to play");
    macro_start(&m);
    macro_record(&m, 'a');
    macro_record(&m, KEY_ARROW_DOWN);
    CHECK(!macro_play(&m, 1), "cannot play while recording");
    ASSERT_EQ_INT(macro_stop(&m), 2);
    /* an empty recording keeps the previous macro */
    macro_start(&m);
    ASSERT_EQ_INT(macro_stop(&m), 0);
    ASSERT_EQ_INT(m.len, 2);
    CHECK(macro_play(&m, 3), "play x3");
    CHECK(!macro_play(&m, 1), "no nested replay");
    /* while a replay is queued, recording ignores keys */
    m.recording = true;
    macro_record(&m, 'z');
    m.recording = false;
    int seen = 0, last = 0;
    for (int k; (k = macro_next(&m)) != 0; seen++) last = k;
    ASSERT_EQ_INT(seen, 6);
    ASSERT_EQ_INT(last, KEY_ARROW_DOWN);
    ASSERT_EQ_INT(m.rec_len, 0);
    CHECK(!macro_playing(&m), "queue drained");
    /* overflow stops recording */
    macro_start(&m);
    for (int i = 0; i < MACRO_MAX_KEYS; i++) macro_record(&m, 'x');
    CHECK(!macro_record(&m, 'y'), "cap");
    CHECK(!m.recording && m.overflow, "stopped on overflow");
    ASSERT_EQ_INT(m.len, MACRO_MAX_KEYS);
    /* huge repeat counts are capped */
    CHECK(macro_play(&m, 1000000), "big play");
    CHECK(m.queue_left <= MACRO_MAX_REPLAY, "replay capped");
    macro_cancel(&m);
    CHECK(!macro_playing(&m), "cancel");
}

static void test_wrap_rows_and_mapping(void) {
    utf8_set_tab_width(4);
    size_t st[16];
    const char *s = "hello world foo";
    ASSERT_EQ_INT(wrap_line(s, strlen(s), 6, st, 16), 3);
    ASSERT_EQ_INT(st[1], 6);   /* "hello " | "world " | "foo" */
    ASSERT_EQ_INT(st[2], 12);
    /* hard break inside a long word */
    ASSERT_EQ_INT(wrap_line("abcdefgh", 8, 3, st, 16), 3);
    ASSERT_EQ_INT(st[1], 3);
    ASSERT_EQ_INT(st[2], 6);
    /* exactly full last row gets an extra row for the EOL cursor */
    ASSERT_EQ_INT(wrap_line("abcdef", 6, 3, st, 16), 3);
    ASSERT_EQ_INT(st[2], 6);
    ASSERT_EQ_INT(wrap_line("abc", 3, 4, st, 16), 1);
    ASSERT_EQ_INT(wrap_line("", 0, 5, st, 16), 1);
    /* wide characters never split, 2 columns each */
    const char *cjk = "\xe6\x97\xa5\xe6\x9c\xac\xe8\xaa\x9e";
    ASSERT_EQ_INT(wrap_line(cjk, 9, 3, st, 16), 3);
    ASSERT_EQ_INT(st[1], 3);
    ASSERT_EQ_INT(st[2], 6);
    /* a cluster wider than the row still makes progress */
    ASSERT_EQ_INT(wrap_line(cjk, 9, 1, st, 16), 4); /* + EOL row */
    /* combining mark stays with its base */
    ASSERT_EQ_INT(wrap_line("ae\xcc\x81" "b", 5, 2, st, 16), 2);
    ASSERT_EQ_INT(st[1], 4);
    /* tabs restart at column 0 of each row */
    ASSERT_EQ_INT(wrap_line("\tx", 2, 6, st, 16), 1);
    ASSERT_EQ_INT(wrap_line("ab\tcd", 5, 4, st, 16), 2);

    int row = 0, col = 0;
    wrap_locate(s, strlen(s), 6, 6, &row, &col);       /* break offset → next row */
    ASSERT_EQ_INT(row, 1); ASSERT_EQ_INT(col, 0);
    wrap_locate(s, strlen(s), 6, 5, &row, &col);       /* the hanging space */
    ASSERT_EQ_INT(row, 0); ASSERT_EQ_INT(col, 5);
    wrap_locate("abcdef", 6, 3, 6, &row, &col);        /* EOL on the extra row */
    ASSERT_EQ_INT(row, 2); ASSERT_EQ_INT(col, 0);
    wrap_locate(cjk, 9, 3, 3, &row, &col);
    ASSERT_EQ_INT(row, 1); ASSERT_EQ_INT(col, 0);

    ASSERT_EQ_INT(wrap_byte_at(s, strlen(s), 6, 1, 3), 9);
    ASSERT_EQ_INT(wrap_byte_at(s, strlen(s), 6, 0, 99), 5);   /* stays on row 0 */
    ASSERT_EQ_INT(wrap_byte_at(s, strlen(s), 6, 2, 99), 15);  /* last row → EOL */
    ASSERT_EQ_INT(wrap_byte_at(s, strlen(s), 6, 9, 0), 12);   /* row clamped */
    ASSERT_EQ_INT(wrap_byte_at(cjk, 9, 3, 1, 1), 3);          /* inside a wide char */
    /* round trip: every offset maps back to itself */
    const char *mix = "int x = \"\xe6\x97\xa5\xe6\x9c\xac\"; // \tdone here ok";
    size_t ml = strlen(mix);
    for (int w = 2; w <= 12; w++) {
        for (size_t b = 0; b <= ml; b = utf8_grapheme_next(mix, ml, b) > b ? utf8_grapheme_next(mix, ml, b) : ml + 1) {
            wrap_locate(mix, ml, w, b, &row, &col);
            size_t back = wrap_byte_at(mix, ml, w, row, col);
            char msg[64];
            snprintf(msg, sizeof(msg), "roundtrip w=%d b=%zu", w, b);
            if (mix[b] != ' ' || col < w - 1) CHECK(back == b, msg);
            if (b == ml) break;
        }
    }
}

static const char *layout_active_ids[8];
static bool test_layout_active(const char *id, Dock side, int *pref, void *ud) {
    (void)ud;
    for (int i = 0; layout_active_ids[i]; i++) {
        if (strcmp(layout_active_ids[i], id) == 0) {
            *pref = (side == DOCK_TOP || side == DOCK_BOTTOM) ? 6 : 25;
            if (strcmp(id, "tabs") == 0) *pref = -1;
            if (strcmp(id, "timeline") == 0) *pref = -3;
            return true;
        }
    }
    return false;
}

static void test_layout_compute_and_presets(void) {
    SlotSpec slots[LAYOUT_MAX_SLOTS];
    int n = layout_preset("default", slots);
    ASSERT_EQ_INT(n, 4);
    Layout l;

    /* nothing active: the editor gets everything */
    layout_active_ids[0] = NULL;
    layout_compute(100, 30, slots, n, test_layout_active, NULL, &l);
    ASSERT_EQ_INT(l.count, 0);
    CHECK(l.content.row == 1 && l.content.col == 1 && l.content.w == 100 && l.content.h == 30, "full");

    /* tabs + explorer + results */
    layout_active_ids[0] = "tabs";
    layout_active_ids[1] = "explorer";
    layout_active_ids[2] = "results";
    layout_active_ids[3] = NULL;
    layout_compute(100, 30, slots, n, test_layout_active, NULL, &l);
    ASSERT_EQ_INT(l.count, 3);
    const PlacedWidget *tabs = layout_find(&l, "tabs");
    const PlacedWidget *ex = layout_find(&l, "explorer");
    const PlacedWidget *res = layout_find(&l, "results");
    CHECK(tabs && tabs->rect.row == 1 && tabs->rect.h == 1 && tabs->rect.w == 100, "tabs on top");
    CHECK(ex && ex->rect.row == 2 && ex->rect.col == 1 && ex->rect.w == 30 && ex->rect.h == 29, "explorer full height");
    CHECK(res && res->rect.col == 31 && res->rect.h == 10 && res->rect.row == 21, "results under editor");
    CHECK(l.content.row == 2 && l.content.col == 31 && l.content.w == 70 && l.content.h == 19, "content");

    /* a fixed-size widget alone keeps its size even in a 10-row slot */
    layout_active_ids[0] = "timeline";
    layout_active_ids[1] = NULL;
    layout_compute(100, 30, slots, n, test_layout_active, NULL, &l);
    CHECK(l.count == 1 && l.placed[0].rect.h == 3, "timeline stays 3 rows");

    /* two widgets in the bottom slot sit side by side */
    layout_active_ids[0] = "results";
    layout_active_ids[1] = "diagnostics";
    layout_active_ids[2] = NULL;
    layout_compute(100, 30, slots, n, test_layout_active, NULL, &l);
    ASSERT_EQ_INT(l.count, 2);
    CHECK(l.placed[0].rect.w + l.placed[1].rect.w == 100, "shares width");
    CHECK(l.placed[1].rect.col == l.placed[0].rect.col + l.placed[0].rect.w, "adjacent");

    /* oversized panels never squeeze the editor below its minimum */
    layout_active_ids[0] = "explorer";
    layout_active_ids[1] = "guild";
    layout_active_ids[2] = "results";
    layout_active_ids[3] = NULL;
    layout_compute(50, 8, slots, n, test_layout_active, NULL, &l);
    CHECK(l.content.w >= LAYOUT_MIN_W && l.content.h >= LAYOUT_MIN_H, "minimum kept");
    CHECK(layout_find(&l, "guild") == NULL, "no room for guild");

    /* degenerate terminal sizes */
    layout_compute(0, 0, slots, n, test_layout_active, NULL, &l);
    ASSERT_EQ_INT(l.count, 0);
    CHECK(l.content.w == 0 && l.content.h == 0, "0x0");
    layout_compute(10, 2, slots, n, test_layout_active, NULL, &l);
    ASSERT_EQ_INT(l.count, 0);

    /* moving a widget, side parsing, presets, TOML */
    CHECK(layout_move_widget(slots, &n, "explorer", DOCK_RIGHT), "move");
    ASSERT_EQ_INT(layout_slot_of(slots, n, "explorer"), layout_slot_index(slots, n, "right"));
    Dock d;
    CHECK(layout_parse_side("bottombar", &d) && d == DOCK_BOTTOM, "alias");
    CHECK(!layout_parse_side("middle", &d), "bad side");
    ASSERT_EQ_INT(layout_preset("nope", slots), -1);
    n = layout_preset("minimal", slots);
    char toml[1024];
    layout_to_toml(slots, n, toml, sizeof(toml));
    CHECK(strstr(toml, "[ui.slots.bottom]\nside = \"bottom\"\nsize = 8\nvisible = true\n"
                       "widgets = [\"results\", \"references\", \"diagnostics\"]") != NULL, "toml");
}

static void test_explorer_tree(void) {
    char root[] = "/tmp/forge-ex-XXXXXX";
    CHECK(mkdtemp(root) != NULL, "mkdtemp");
    char p[512];
    snprintf(p, sizeof(p), "%s/src", root); mkdir(p, 0755);
    snprintf(p, sizeof(p), "%s/src/deep", root); mkdir(p, 0755);
    snprintf(p, sizeof(p), "%s/.git", root); mkdir(p, 0755);
    const char *files[] = {"b.txt", "A.md", ".hidden", "src/main.c", "src/deep/x.h"};
    for (int i = 0; i < 5; i++) {
        snprintf(p, sizeof(p), "%s/%s", root, files[i]);
        FILE *f = fopen(p, "w"); fputs("x", f); fclose(f);
    }
    Explorer ex;
    memset(&ex, 0, sizeof(ex));
    CHECK(explorer_open(&ex, root), "open");
    /* dirs first, case-insensitive, .git and dotfiles hidden */
    ASSERT_EQ_INT(ex.row_count, 3);
    ASSERT_EQ_STR(ex.rows[0]->name, "src");
    ASSERT_EQ_STR(ex.rows[1]->name, "A.md");
    ASSERT_EQ_STR(ex.rows[2]->name, "b.txt");
    ex.visible = ex.focused = true;
    ASSERT_EQ_INT(explorer_handle_key(&ex, '\r'), EX_NONE);   /* expand src */
    ASSERT_EQ_INT(ex.row_count, 5);
    ASSERT_EQ_STR(ex.rows[1]->name, "deep");
    ASSERT_EQ_INT(explorer_handle_key(&ex, KEY_ARROW_DOWN), EX_NONE);
    ASSERT_EQ_INT(explorer_handle_key(&ex, KEY_ARROW_DOWN), EX_NONE);
    ASSERT_EQ_STR(explorer_selected(&ex)->name, "main.c");
    ASSERT_EQ_INT(explorer_handle_key(&ex, '\r'), EX_OPEN);
    CHECK(strstr(explorer_target_dir(&ex), "/src") != NULL, "target dir of a file");
    ASSERT_EQ_INT(explorer_handle_key(&ex, KEY_ARROW_LEFT), EX_NONE); /* to parent */
    ASSERT_EQ_STR(explorer_selected(&ex)->name, "src");
    ASSERT_EQ_INT(explorer_handle_key(&ex, KEY_ARROW_LEFT), EX_NONE); /* collapse */
    ASSERT_EQ_INT(ex.row_count, 3);
    ASSERT_EQ_INT(explorer_handle_key(&ex, 'a'), EX_NEW_FILE);
    ASSERT_EQ_INT(explorer_handle_key(&ex, 'd'), EX_DELETE);
    ASSERT_EQ_INT(explorer_handle_key(&ex, KEY_ESC), EX_UNFOCUS);
    ASSERT_EQ_INT(explorer_handle_key(&ex, KEY_CTRL_S), EX_PASS);
    /* reveal expands parents; refresh keeps expansion and selection */
    snprintf(p, sizeof(p), "%s/src/deep/x.h", root);
    CHECK(explorer_reveal(&ex, p), "reveal");
    ASSERT_EQ_STR(explorer_selected(&ex)->name, "x.h");
    snprintf(p, sizeof(p), "%s/src/new.c", root);
    FILE *f = fopen(p, "w"); fclose(f);
    explorer_refresh(&ex);
    ASSERT_EQ_STR(explorer_selected(&ex)->name, "x.h");
    ASSERT_EQ_INT(ex.row_count, 7);
    CHECK(!explorer_reveal(&ex, "/etc/passwd"), "outside root");
    /* hidden files toggle */
    ASSERT_EQ_INT(explorer_handle_key(&ex, '.'), EX_NONE);
    bool saw_hidden = false;
    for (int i = 0; i < ex.row_count; i++)
        if (!strcmp(ex.rows[i]->name, ".hidden")) saw_hidden = true;
        else CHECK(strcmp(ex.rows[i]->name, ".git") != 0, ".git stays hidden");
    CHECK(saw_hidden, "dotfiles shown");
    explorer_free(&ex);
    CHECK(rm_tree(root) == 0, "cleanup");
}

/* ── ForgeScript language additions ─────────────────────────── */

static struct {
    char inserted[256], replaced[256], status_owner[160], status[256];
    char opened[256], widget_title[96], widget[8][FS_WIDGET_LINE];
    int goto_line, widget_count;
    bool widget_in_status;
} fsh;

static void fsh_insert(void *c, const char *t) { (void)c; snprintf(fsh.inserted, sizeof fsh.inserted, "%s", t); }
static void fsh_replace(void *c, const char *t) { (void)c; snprintf(fsh.replaced, sizeof fsh.replaced, "%s", t); }
static void fsh_status(void *c, const char *o, const char *t) {
    (void)c;
    snprintf(fsh.status_owner, sizeof fsh.status_owner, "%s", o);
    snprintf(fsh.status, sizeof fsh.status, "%s", t);
}
static bool fsh_open(void *c, const char *p) { (void)c; snprintf(fsh.opened, sizeof fsh.opened, "%s", p); return true; }
static void fsh_goto(void *c, int line) { (void)c; fsh.goto_line = line; }
static void fsh_widget(void *c, const char *o, const char *title,
                       const char (*lines)[FS_WIDGET_LINE], int n, bool in_status) {
    (void)c; (void)o;
    snprintf(fsh.widget_title, sizeof fsh.widget_title, "%s", title);
    fsh.widget_count = n;
    fsh.widget_in_status = in_status;
    for (int i = 0; i < n && i < 8; i++) snprintf(fsh.widget[i], FS_WIDGET_LINE, "%s", lines[i]);
}
static bool fsh_read(void *c, const char *what, char *out, size_t cap) {
    (void)c;
    if (!strcmp(what, "lineno")) { snprintf(out, cap, "42"); return true; }
    if (!strcmp(what, "language")) { snprintf(out, cap, "c"); return true; }
    if (!strcmp(what, "word")) { snprintf(out, cap, "main"); return true; }
    return false;
}

static ForgeScriptVM fs_test_vm;

static void test_forgescript_commands_widgets_and_actions(void) {
    ForgeScriptVM *vm = &fs_test_vm;
    fs_vm_init(vm);
    FSHost host = {.insert = fsh_insert, .replace_selection = fsh_replace,
                   .set_status = fsh_status, .open_file = fsh_open,
                   .goto_line = fsh_goto, .widget = fsh_widget, .read = fsh_read};
    fs_vm_set_host(vm, &host);
    memset(&fsh, 0, sizeof fsh);
    const char *path = "/tmp/forge-test-actions.fs";
    write_temp_file(path,
        "// comments are fine\n"
        "command \"Insert banner\" {\n"
        "    who = \"forge\"\n"
        "    insert \"// made by \" + who\n"
        "    goto 12\n"
        "}\n"
        "command \"Open notes\" { open \"docs/notes.md\" }\n"
        "on_key Alt+U { replace selection with \"[\" + selection + \"]\" }\n"
        "on focus { status \"lang: \" + language }\n"
        "widget \"Cursor\" { text \"line \" + lineno\n text \"two\\nrows\" }\n"
        "widget \"Word\" in status { text word }\n");
    CHECK(fs_vm_load_script(vm, path), "script with new blocks should compile");
    ASSERT_EQ_STR(vm->last_error, "");

    ASSERT_EQ_INT(fs_vm_command_count(vm), 2);
    ASSERT_EQ_STR(fs_vm_command_title(vm, 0), "Insert banner");
    ASSERT_EQ_STR(fs_vm_command_title(vm, 1), "Open notes");
    CHECK(fs_vm_run_command(vm, 0), "command 0 runs");
    ASSERT_EQ_STR(fsh.inserted, "// made by forge");
    ASSERT_EQ_INT(fsh.goto_line, 12);
    CHECK(fs_vm_run_command(vm, 1), "command 1 runs");
    ASSERT_EQ_STR(fsh.opened, "docs/notes.md");
    CHECK(!fs_vm_run_command(vm, 2), "no third command");

    /* on_key runs without a selection; 'on keypress' handlers do not match it */
    fs_vm_set_context(vm, NULL, "abc");
    CHECK(fs_vm_fire_key(vm, "Alt+U"), "on_key binding handled");
    ASSERT_EQ_STR(fsh.replaced, "[abc]");
    CHECK(!fs_vm_fire_keypress(vm, "Alt+U"), "on_key is not a selection keypress");

    fs_vm_fire_event(vm, FS_EVENT_FOCUS, "/tmp/x.c");
    ASSERT_EQ_STR(fsh.status, "lang: c");
    CHECK(strncmp(fsh.status_owner, "script:forge-test-actions.fs#", 29) == 0,
          "status segments are owned by their script");

    /* the last widget refreshed is the status one; run them and check both */
    fs_vm_refresh_widgets(vm);
    ASSERT_EQ_STR(fsh.widget_title, "Word");
    CHECK(fsh.widget_in_status, "'in status' widget goes to the status bar");
    ASSERT_EQ_STR(fsh.widget[0], "main");
    remove(path);
    fs_vm_free(vm);

    fs_vm_init(vm);
    fs_vm_set_host(vm, &host);
    write_temp_file(path, "widget \"Cursor\" { text \"line \" + lineno\n text \"two\\nrows\" }\n");
    CHECK(fs_vm_load_script(vm, path), "panel widget compiles");
    fs_vm_refresh_widgets(vm);
    CHECK(!fsh.widget_in_status, "default widget is a panel");
    ASSERT_EQ_INT(fsh.widget_count, 3);
    ASSERT_EQ_STR(fsh.widget[0], "line 42");
    ASSERT_EQ_STR(fsh.widget[1], "two");
    remove(path);
    fs_vm_free(vm);
}

static void test_forgescript_reports_errors(void) {
    static const char *const bad[][2] = {
        {"on save { frobnicate \"x\" }\n", "forge-test-err.fs:1: unknown statement 'frobnicate'"},
        {"on save {\n notify \"a\"\n", "forge-test-err.fs:2: missing '}'"},
        {"style \"x\" { }\n", "forge-test-err.fs:1: expected 'on', 'on_key', 'on_focus', 'command' or 'widget', found 'style'"},
        {"on save { text \"x\" }\n", "forge-test-err.fs:1: 'text' is only allowed inside a widget"},
        {"widget \"W\" in sidebar { }\n", "forge-test-err.fs:1: widgets go 'in panel' or 'in status', not 'sidebar'"},
        {"on blur { }\n", "forge-test-err.fs:1: unknown event 'blur' (save, open, close, focus, keypress)"},
        {"on save { wrap selection with \"a\" \"b\" }\n", "forge-test-err.fs:1: expected 'and', found 'b'"},
        {"command { }\n", "forge-test-err.fs:1: expected a quoted title, found '{'"},
    };
    const char *path = "/tmp/forge-test-err.fs";
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        fs_vm_init(&fs_test_vm);
        write_temp_file(path, bad[i][0]);
        CHECK(!fs_vm_load_script(&fs_test_vm, path), "bad script must not load");
        ASSERT_EQ_STR(fs_test_vm.last_error, bad[i][1]);
        fs_vm_free(&fs_test_vm);
    }
    remove(path);
}

/* ── Worker protocol 3 ──────────────────────────────────────── */

static struct {
    char replaced[256], status_owner[128], status[128], opened[256];
    char title[PLUGIN_WIDGET_LINE], lines[4][PLUGIN_WIDGET_LINE];
    int line, col, count;
} wk;

static void wk_replace(const char *t, size_t n) { (void)n; snprintf(wk.replaced, sizeof wk.replaced, "%s", t); }
static void wk_status(const char *o, const char *t) {
    snprintf(wk.status_owner, sizeof wk.status_owner, "%s", o);
    snprintf(wk.status, sizeof wk.status, "%s", t);
}
static bool wk_open(const char *p, char *err, size_t cap) {
    snprintf(wk.opened, sizeof wk.opened, "%s", p);
    snprintf(err, cap, "nope");
    return true;
}
static void wk_goto(int l, int c) { wk.line = l; wk.col = c; }
static void wk_widget(const char *o, const char *title, const char (*lines)[PLUGIN_WIDGET_LINE], int n) {
    (void)o;
    snprintf(wk.title, sizeof wk.title, "%s", title);
    wk.count = n;
    for (int i = 0; i < n && i < 4; i++) snprintf(wk.lines[i], PLUGIN_WIDGET_LINE, "%s", lines[i]);
}
static bool wk_read(const char *what, char *out, size_t cap, bool *trunc) {
    *trunc = false;
    if (strcmp(what, "selection")) return false;
    snprintf(out, cap, "SEL \"q\"");
    return true;
}

static void test_plugin_worker_protocol_v3(void) {
    if (!plugin_worker_sandbox_available()) {
        puts("SKIP — no worker sandbox in this environment");
        tests_skipped++;
        return;
    }
    char dir[] = "/tmp/forge-worker3-XXXXXX";
    ASSERT_NOT_NULL(mkdtemp(dir));
    const char *old = getenv("XDG_CONFIG_HOME");
    char *old_copy = old ? strdup(old) : NULL;
    setenv("XDG_CONFIG_HOME", dir, 1);
    char source[256], plugin_dir[512], plugin_path[768];
    snprintf(source, sizeof source, "%s/v3.c", dir);
    FILE *f = fopen(source, "w");
    ASSERT_NOT_NULL(f);
    fputs("#include <stdio.h>\n#include <string.h>\n"
          "int main(void) { char ev[8192];\n"
          "while (fgets(ev, sizeof ev, stdin)) {\n"
          " if (strstr(ev, \"\\\"event\\\":\\\"save\\\"\")) {\n"
          "  puts(\"{\\\"protocol\\\":3,\\\"action\\\":\\\"replace_selection\\\",\\\"text\\\":\\\"R\\\"}\");\n"
          "  puts(\"{\\\"protocol\\\":3,\\\"action\\\":\\\"set_status\\\",\\\"text\\\":\\\"ok\\\\u001b[31m\\\"}\");\n"
          "  puts(\"{\\\"protocol\\\":3,\\\"action\\\":\\\"goto\\\",\\\"line\\\":5,\\\"col\\\":3}\");\n"
          "  puts(\"{\\\"protocol\\\":3,\\\"action\\\":\\\"open_file\\\",\\\"path\\\":\\\"src/a.c\\\"}\");\n"
          "  puts(\"{\\\"protocol\\\":3,\\\"action\\\":\\\"render_widget\\\",\\\"title\\\":\\\"T\\\",\\\"lines\\\":[\\\"a\\\\u001b[2Jb\\\", \\\"two\\\"]}\");\n"
          "  puts(\"{\\\"protocol\\\":3,\\\"action\\\":\\\"request\\\",\\\"id\\\":7,\\\"what\\\":\\\"selection\\\"}\");\n"
          " } else if (strstr(ev, \"\\\"event\\\":\\\"response\\\"\")) {\n"
          "  if (strstr(ev, \"\\\"id\\\":7\") && strstr(ev, \"\\\"value\\\":\\\"SEL \\\\\\\"q\\\\\\\"\\\"\"))\n"
          "   puts(\"{\\\"protocol\\\":3,\\\"action\\\":\\\"notify\\\",\\\"message\\\":\\\"read ok\\\"}\");\n"
          "  else if (strstr(ev, \"permission denied\"))\n"
          "   puts(\"{\\\"protocol\\\":3,\\\"action\\\":\\\"notify\\\",\\\"message\\\":\\\"read denied\\\"}\");\n"
          "  else puts(\"{\\\"protocol\\\":3,\\\"action\\\":\\\"notify\\\",\\\"message\\\":\\\"read bad\\\"}\");\n"
          " }\n"
          " fflush(stdout); } return 0; }\n", f);
    fclose(f);

    PluginHost host;
    RenderState render = {0};
    EditorContext ctx = {0};
    ctx.render = &render;
    ctx.replace_selection = wk_replace;
    ctx.set_status_field = wk_status;
    ctx.open_file = wk_open;
    ctx.goto_pos = wk_goto;
    ctx.render_widget = wk_widget;
    ctx.read_value = wk_read;
    memset(&wk, 0, sizeof wk);
    plugin_host_init(&host);
    plugin_set_editor_context(&ctx);
    char *build_args[] = {"plugin", "build", source};
    ASSERT_EQ_INT(plugin_cli(3, build_args), 0);
    snprintf(plugin_dir, sizeof plugin_dir, "%s/forge/plugins", dir);
    snprintf(plugin_path, sizeof plugin_path, "%s/v3.forge-plugin", plugin_dir);
    ASSERT_EQ_INT(plugin_workers_load_dir(&host, plugin_dir), 1);

    /* reads are refused until the user allows them */
    plugin_on_save(&host, "/tmp/x.c");
    for (int i = 0; i < 500 && strcmp(render.status_msg, "read denied") != 0; i++) {
        usleep(1000);
        plugin_workers_poll(&host);
    }
    ASSERT_EQ_STR(render.status_msg, "read denied");
    ASSERT_EQ_STR(wk.replaced, "R");
    ASSERT_EQ_STR(wk.status, "ok [31m");
    ASSERT_EQ_STR(wk.status_owner, "v3.forge-plugin");
    ASSERT_EQ_INT(wk.line, 5);
    ASSERT_EQ_INT(wk.col, 3);
    ASSERT_EQ_STR(wk.opened, "src/a.c");
    ASSERT_EQ_STR(wk.title, "T");
    ASSERT_EQ_INT(wk.count, 2);
    ASSERT_EQ_STR(wk.lines[0], "a [2Jb");
    ASSERT_EQ_STR(wk.lines[1], "two");

    ctx.allow_worker_read = true;
    plugin_on_save(&host, "/tmp/x.c");
    for (int i = 0; i < 500 && strcmp(render.status_msg, "read ok") != 0; i++) {
        usleep(1000);
        plugin_workers_poll(&host);
    }
    ASSERT_EQ_STR(render.status_msg, "read ok");

    plugin_host_free(&host);
    plugin_set_editor_context(NULL);
    unlink(plugin_path);
    rmdir(plugin_dir);
    char forge_dir[512];
    snprintf(forge_dir, sizeof forge_dir, "%s/forge", dir);
    rmdir(forge_dir);
    unlink(source);
    rmdir(dir);
    if (old_copy) { setenv("XDG_CONFIG_HOME", old_copy, 1); free(old_copy); }
    else unsetenv("XDG_CONFIG_HOME");
}


/* A managed worker may only do what its manifest asks for. */
static void test_plugin_manifest_enforced(void) {
    if (!plugin_worker_sandbox_available()) {
        puts("SKIP — no worker sandbox in this environment");
        tests_skipped++;
        return;
    }
    char dir[] = "/tmp/forge-manifest-XXXXXX";
    ASSERT_NOT_NULL(mkdtemp(dir));
    const char *old = getenv("XDG_CONFIG_HOME");
    char *old_copy = old ? strdup(old) : NULL;
    setenv("XDG_CONFIG_HOME", dir, 1);
    char source[256], src_dir[300], plugin_dir[512], path[800], msg[300];
    snprintf(src_dir, sizeof src_dir, "%s/src", dir);
    mkdir(src_dir, 0700);
    snprintf(source, sizeof source, "%s/limited.c", src_dir);
    FILE *f = fopen(source, "w");
    ASSERT_NOT_NULL(f);
    fputs("#include <stdio.h>\n#include <string.h>\n"
          "int main(void) { char ev[8192];\n"
          "while (fgets(ev, sizeof ev, stdin)) {\n"
          " if (strstr(ev, \"\\\"event\\\":\\\"save\\\"\")) {\n"
          "  puts(\"{\\\"protocol\\\":3,\\\"action\\\":\\\"replace_selection\\\",\\\"text\\\":\\\"R\\\"}\");\n"
          "  puts(\"{\\\"protocol\\\":3,\\\"action\\\":\\\"goto\\\",\\\"line\\\":5,\\\"col\\\":3}\");\n"
          "  puts(\"{\\\"protocol\\\":3,\\\"action\\\":\\\"set_status\\\",\\\"text\\\":\\\"hello\\\"}\");\n"
          " } fflush(stdout); } return 0; }\n", f);
    fclose(f);
    char *build_args[] = {"plugin", "build", source};
    ASSERT_EQ_INT(plugin_cli(3, build_args), 0);

    /* package it as a managed plugin that may only touch the status bar */
    char built[800];
    snprintf(plugin_dir, sizeof plugin_dir, "%s/forge/plugins", dir);
    snprintf(built, sizeof built, "%s/limited.forge-plugin", plugin_dir);
    snprintf(path, sizeof path, "%s/limited.forge-plugin", src_dir);
    ASSERT_EQ_INT(rename(built, path), 0);
    snprintf(path, sizeof path, "%s/forge-plugin.toml", src_dir);
    f = fopen(path, "w");
    ASSERT_NOT_NULL(f);
    fputs("name = \"limited\"\nversion = \"0.1.0\"\nkind = \"worker\"\n"
          "entry = \"limited.forge-plugin\"\npermissions = [\"status\"]\n", f);
    fclose(f);
    CHECK(pluginmgr_install(plugin_dir, src_dir, msg, sizeof msg), "assertion");

    PluginHost host;
    RenderState render = {0};
    EditorContext ctx = {0};
    ctx.render = &render;
    ctx.replace_selection = wk_replace;
    ctx.set_status_field = wk_status;
    ctx.goto_pos = wk_goto;
    memset(&wk, 0, sizeof wk);
    plugin_host_init(&host);
    plugin_set_editor_context(&ctx);

    /* installed but not enabled: nothing starts */
    ASSERT_EQ_INT(plugin_workers_load_dir(&host, plugin_dir), 0);
    CHECK(pluginmgr_set_enabled(plugin_dir, "limited", true, msg, sizeof msg), "assertion");
    ASSERT_EQ_INT(plugin_workers_load_dir(&host, plugin_dir), 1);
    ASSERT_EQ_STR(host.workers[0].name, "limited");

    plugin_on_save(&host, "/tmp/x.c");
    for (int i = 0; i < 500 && !wk.status[0]; i++) {
        usleep(1000);
        plugin_workers_poll(&host);
    }
    ASSERT_EQ_STR(wk.status, "hello");          /* allowed */
    ASSERT_EQ_STR(wk.replaced, "");             /* refused: no "edit" */
    ASSERT_EQ_INT(wk.line, 0);                  /* refused: no "edit" */
    CHECK(strstr(render.status_msg, "no \"edit\" permission") != NULL, "assertion");

    /* disabling and enabling take effect without a restart */
    pid_t pid = host.workers[0].pid;
    ASSERT_EQ_INT(plugin_workers_reconcile(&host, plugin_dir, 0), 0);   /* already as wanted */
    usleep(20000);   /* make sure the next write gets a new mtime */
    CHECK(pluginmgr_set_enabled(plugin_dir, "limited", false, msg, sizeof msg), "disable");
    ASSERT_EQ_INT(plugin_workers_reconcile(&host, plugin_dir, 0), 1);
    CHECK(kill(pid, 0) != 0, "the disabled worker process is gone");
    ASSERT_EQ_INT(host.worker_count, 0);
    ASSERT_EQ_INT(plugin_workers_reconcile(&host, plugin_dir, 0), 0);   /* nothing changed since */
    usleep(20000);
    CHECK(pluginmgr_set_enabled(plugin_dir, "limited", true, msg, sizeof msg), "enable again");
    ASSERT_EQ_INT(plugin_workers_reconcile(&host, plugin_dir, 0), 1);
    ASSERT_EQ_INT(host.worker_count, 1);
    CHECK(host.workers[0].running && host.workers[0].managed, "started again, as managed");

    plugin_host_free(&host);
    plugin_set_editor_context(NULL);
    (void)rm_tree(dir);
    if (old_copy) { setenv("XDG_CONFIG_HOME", old_copy, 1); free(old_copy); }
    else unsetenv("XDG_CONFIG_HOME");
}

/* ── Undo tree ──────────────────────────────────────────────── */

/* Apply undo steps to a plain string, the way the editor does. */
static void undo_apply_str(char *doc, const UndoEntry *e, bool forward) {
    size_t len = strlen(doc);
    size_t rm = 0, ins = 0;
    const char *text = NULL;
    if (e->type == UNDO_INSERT) { if (forward) { text = e->text; ins = e->len; } else rm = e->len; }
    else if (e->type == UNDO_DELETE) { if (forward) rm = e->len; else { text = e->text; ins = e->len; } }
    else { rm = forward ? e->len : e->replacement_len; text = forward ? e->replacement : e->text;
           ins = forward ? e->replacement_len : e->len; }
    memmove(doc + e->pos, doc + e->pos + rm, len - e->pos - rm + 1);
    len -= rm;
    memmove(doc + e->pos + ins, doc + e->pos, len - e->pos + 1);
    if (ins) memcpy(doc + e->pos, text, ins);
}

static void test_undo_tree_branches_and_jumps(void) {
    UndoStack u;
    undo_init(&u);
    char doc[128] = "";
    /* type "ab", undo "b", type "c": two branches under "a" */
    undo_record(&u, UNDO_INSERT, 0, "a", 1, 0, 0); strcpy(doc, "a");
    undo_record(&u, UNDO_INSERT, 1, "b", 1, 1, 0); strcpy(doc, "ab");
    UndoEntry *b = u.current;
    undo_apply_str(doc, undo_pop(&u), false);
    ASSERT_EQ_STR(doc, "a");
    undo_record(&u, UNDO_INSERT, 1, "c", 1, 1, 0); strcpy(doc, "ac");
    UndoEntry *c = u.current;
    ASSERT_EQ_INT((int)u.count, 3);
    ASSERT_EQ_INT(c->parent->child_count, 2);  /* the "b" branch is kept */

    /* jump to the other branch: undo c, redo b */
    bool fwd;
    UndoEntry *e;
    int steps = 0;
    while ((e = undo_step_toward(&u, b, &fwd))) { undo_apply_str(doc, e, fwd); steps++; }
    ASSERT_EQ_STR(doc, "ab");
    ASSERT_EQ_INT(steps, 2);
    CHECK(undo_is_applied(&u, b) && !undo_is_applied(&u, c), "b applied, c not");

    /* back to the original, then forward to c */
    while ((e = undo_step_toward(&u, u.root, &fwd))) undo_apply_str(doc, e, fwd);
    ASSERT_EQ_STR(doc, "");
    while ((e = undo_step_toward(&u, c, &fwd))) undo_apply_str(doc, e, fwd);
    ASSERT_EQ_STR(doc, "ac");
    /* Redo follows the branch taken last */
    undo_apply_str(doc, undo_pop(&u), false);
    undo_apply_str(doc, undo_redo(&u), true);
    ASSERT_EQ_STR(doc, "ac");

    /* listing: newest first, root last */
    UndoEntry *rows[8];
    size_t n = undo_list(&u, rows, 8);
    ASSERT_EQ_INT((int)n, 4);
    CHECK(rows[0] == c && rows[1] == b && rows[3] == u.root, "newest first");

    /* more than 8 branches from one state are all kept */
    for (int i = 0; i < 12; i++) {
        undo_pop(&u);
        undo_record(&u, UNDO_INSERT, 1, "x", 1, 1, 0);
    }
    ASSERT_EQ_INT(u.current->parent->child_count, 14);

    char label[160];
    undo_record_replace(&u, 0, "ax", 2, "hello\nworld", 11, 0, 0);
    undo_describe(u.current, label, sizeof label);
    ASSERT_EQ_STR(label, "\"ax\" \xe2\x86\x92 \"hello\xe2\x8f\x8eworld\"");
    undo_describe(u.root, label, sizeof label);
    ASSERT_EQ_STR(label, "original");
    undo_free(&u);
}

static void test_undo_saved_state(void) {
    UndoStack u;
    undo_init(&u);
    CHECK(undo_at_saved(&u), "a fresh history is the saved state");
    undo_record(&u, UNDO_INSERT, 0, "a", 1, 0, 0);
    CHECK(!undo_at_saved(&u), "an edit leaves the saved state");
    undo_mark_saved(&u);
    /* typing after a save must not merge into the saved entry */
    CHECK(!undo_try_merge(&u, UNDO_INSERT, 1, "b", 1, 1, 0), "no merge into saved entry");
    undo_record(&u, UNDO_INSERT, 1, "b", 1, 1, 0);
    CHECK(undo_try_merge(&u, UNDO_INSERT, 2, "c", 1, 2, 0), "later typing merges");
    ASSERT_EQ_STR(u.current->text, "bc");
    undo_pop(&u);
    CHECK(undo_at_saved(&u), "undo back to the save point is unmodified");
    undo_free(&u);
}

static void test_undo_barrier_after_remote_edit(void) {
    UndoStack u;
    undo_init(&u);
    undo_record(&u, UNDO_INSERT, 0, "a", 1, 0, 0);
    UndoEntry *before = u.current;
    undo_block_before(&u);              /* a collaborator edits here */
    CHECK(before->seq < u.barrier, "older entries fall behind the barrier");
    CHECK(!undo_try_merge(&u, UNDO_INSERT, 1, "b", 1, 1, 0),
          "new typing must not merge into a stale entry");
    undo_record(&u, UNDO_INSERT, 1, "b", 1, 1, 0);
    CHECK(u.current->seq >= u.barrier, "entries after the edit stay replayable");
    CHECK(undo_try_merge(&u, UNDO_INSERT, 2, "c", 1, 2, 0), "and merge as usual");
    undo_free(&u);
}

static void test_status_text_is_sanitized(void) {
    char s[] = "peer\x1b[2Jsays\x07hi\xc2\x9b" "31m caf\xc3\xa9";
    render_sanitize_text(s);
    CHECK(strchr(s, '\x1b') == NULL && strchr(s, '\x07') == NULL, "C0 controls removed");
    CHECK(strstr(s, "\xc2\x9b") == NULL, "UTF-8 encoded C1 removed");
    CHECK(strstr(s, "caf\xc3\xa9") != NULL, "ordinary UTF-8 kept");
}

static void palette_type(PaletteState *ps, const char *text) {
    for (; *text; text++) palette_handle_key(ps, (unsigned char)*text);
}

static void test_palette_colon_runs_commands_and_lines(void) {
    PaletteState ps;
    palette_init(&ps);
    palette_show(&ps);
    palette_type(&ps, ":42\r");
    CHECK(ps.accepted && ps.goto_line == 42, "digits after ':' go to a line");
    palette_show(&ps);
    ps.accepted = false;
    palette_type(&ps, ":chat hi there\r");
    CHECK(ps.accepted, "a command is accepted");
    ASSERT_EQ_STR(ps.input, ":chat hi there");
    ASSERT_EQ_INT(ps.goto_line, 0);
}

static int ws_picked = -1;
static void ws_pick(int index, void *ctx) { (void)ctx; ws_picked = index; }

static void test_palette_hash_searches_the_project(void) {
    PaletteState ps;
    palette_init(&ps);
    palette_show(&ps);
    palette_type(&ps, "#");
    CHECK(ps.mode == PALETTE_PICK && ps.wants_workspace_symbols && ps.pick_server_query,
          "'#' opens a list the editor fills from a server query");
    ASSERT_EQ_STR(ps.input, "");
    ps.wants_workspace_symbols = false;
    ps.pick_fn = ws_pick;
    palette_type(&ps, "prs");
    palette_pick_reset(&ps, "Searching");
    palette_pick_add(&ps, "parse_line", "function");
    palette_pick_add(&ps, "Parser", "struct");   /* no fuzzy match for "prs" order needed */
    palette_pick_done(&ps);
    ASSERT_EQ_INT(ps.filtered_count, 2);
    ASSERT_EQ_STR(ps.input, "prs");
    palette_type(&ps, "\r");
    ASSERT_EQ_INT(ws_picked, 0);
    palette_show(&ps);
    palette_type(&ps, "@");
    CHECK(!ps.pick_server_query && ps.wants_symbols, "'@' still filters locally");
}

static void run_feature_tests(void) {
    printf("\n" ANSI_BOLD "── Prompt / Recovery / Input Tests ──" ANSI_RESET "\n");
    RUN_TEST(test_prompt_choice_and_cancel);
    RUN_TEST(test_prompt_text_editing);
    RUN_TEST(test_input_parses_modified_keys);
    RUN_TEST(test_render_wrap_mapping);
    RUN_TEST(test_lspedit_apply);
    RUN_TEST(test_recovery_swap_roundtrip);
    RUN_TEST(test_recovery_diff_summary_and_stamps);
    RUN_TEST(test_buffer_save_new_file_honours_umask);
    printf("\n" ANSI_BOLD "── Language Config Tests ──" ANSI_RESET "\n");
    RUN_TEST(test_config_lang_sections_and_inline_comments);
    RUN_TEST(test_lang_detection);
    RUN_TEST(test_utf8_tab_stops);
    RUN_TEST(test_plugin_sync_command);
    printf("\n" ANSI_BOLD "── Text Operation Tests ──" ANSI_RESET "\n");
    RUN_TEST(test_textops_smart_newline);
    RUN_TEST(test_textops_shift_and_comment);
    RUN_TEST(test_textops_move_lines);
    RUN_TEST(test_textops_brackets_and_line_endings);
    RUN_TEST(test_textops_find_and_replace);
    RUN_TEST(test_findbar_keys_and_matches);
    RUN_TEST(test_loclist_parse_and_navigation);
    RUN_TEST(test_macro_record_and_replay);
    RUN_TEST(test_wrap_rows_and_mapping);
    RUN_TEST(test_layout_compute_and_presets);
    RUN_TEST(test_explorer_tree);
    printf("\n" ANSI_BOLD "── Scripting and Plugin Tests ──" ANSI_RESET "\n");
    RUN_TEST(test_forgescript_commands_widgets_and_actions);
    RUN_TEST(test_forgescript_reports_errors);
    RUN_TEST(test_plugin_worker_protocol_v3);
    RUN_TEST(test_plugin_manifest_enforced);
    printf("\n" ANSI_BOLD "── Undo Tree Tests ──" ANSI_RESET "\n");
    RUN_TEST(test_undo_tree_branches_and_jumps);
    RUN_TEST(test_undo_saved_state);
    RUN_TEST(test_undo_barrier_after_remote_edit);
    RUN_TEST(test_status_text_is_sanitized);
    RUN_TEST(test_palette_colon_runs_commands_and_lines);
    RUN_TEST(test_palette_hash_searches_the_project);
}

/* ── docs/EXTENDING.md examples: each one must keep working ──── */

static void test_example_scripts(void) {
    ForgeScriptVM *vm = &fs_test_vm;
    fs_vm_init(vm);
    FSHost host = {.insert = fsh_insert, .replace_selection = fsh_replace,
                   .set_status = fsh_status, .open_file = fsh_open,
                   .goto_line = fsh_goto, .widget = fsh_widget, .read = fsh_read};
    fs_vm_set_host(vm, &host);
    memset(&fsh, 0, sizeof fsh);
    CHECK(fs_vm_load_script(vm, "scripts/examples/markdown.fs"), "markdown.fs compiles");
    ASSERT_EQ_STR(vm->last_error, "");
    CHECK(fs_vm_load_script(vm, "scripts/examples/cursor-panel.fs"), "cursor-panel.fs compiles");
    ASSERT_EQ_STR(vm->last_error, "");

    int link = -1;
    for (int i = 0; i < fs_vm_command_count(vm); i++)
        if (!strcmp(fs_vm_command_title(vm, i), "Markdown: Link from selection")) link = i;
    CHECK(link >= 0, "the link command is in the palette");
    fs_vm_set_context(vm, "/tmp/notes.md", "Forge");
    CHECK(fs_vm_run_command(vm, link), "link command runs");
    ASSERT_EQ_STR(fsh.replaced, "[Forge](https://)");

    fs_vm_fire_event(vm, FS_EVENT_OPEN, "/tmp/notes.md");
    fs_vm_refresh_widgets(vm);
    CHECK(!fsh.widget_in_status, "the Cursor widget is a panel");
    ASSERT_EQ_STR(fsh.widget_title, "Cursor");
    ASSERT_EQ_INT(fsh.widget_count, 5);
    ASSERT_EQ_STR(fsh.widget[4], "note:  opened /tmp/notes.md");
    fs_vm_free(vm);
}

static FILE *popen2(const char *exe, FILE **to_child, pid_t *pid) {
    int in[2], out[2];
    if (pipe(in) || pipe(out)) return NULL;
    *pid = fork();
    if (*pid == 0) {
        dup2(in[0], 0); dup2(out[1], 1);
        close(in[0]); close(in[1]); close(out[0]); close(out[1]);
        execl(exe, exe, (char *)NULL);
        _exit(127);
    }
    close(in[0]); close(out[1]);
    *to_child = fdopen(in[1], "w");
    return fdopen(out[0], "r");
}

static void test_example_worker_doc_stats(void) {
#ifdef _WIN32
    puts("SKIP — this test talks to the worker through fork(); the other worker tests cover Windows");
    tests_skipped++;
    return;
#endif
    char dir[] = "/tmp/forge-docstats-XXXXXX";
    ASSERT_NOT_NULL(mkdtemp(dir));
    char exe[256];
    snprintf(exe, sizeof exe, "%s/doc-stats.forge-plugin", dir);
    char *args[] = {"plugin", "build", "plugins/examples/doc-stats/doc-stats.c", exe};
    ASSERT_EQ_INT(plugin_cli(4, args), 0);

    PluginInfo pi;
    char err[200] = "";
    char *manifest = NULL;
    FILE *mf = fopen("plugins/examples/doc-stats/forge-plugin.toml", "r");
    ASSERT_NOT_NULL(mf);
    manifest = calloc(1, 4096);
    fread(manifest, 1, 4095, mf);
    fclose(mf);
    CHECK(plugin_manifest_parse(manifest, &pi, err, sizeof err), "doc-stats manifest parses");
    free(manifest);
    ASSERT_EQ_INT((int)pi.perms, (int)(PLUGIN_PERM_READ | PLUGIN_PERM_PANEL));

    /* Talk to it directly, the way the editor does (without the sandbox). */
    FILE *to = NULL;
    pid_t pid;
    FILE *from = popen2(exe, &to, &pid);
    ASSERT_NOT_NULL(from);
    char a[1024] = "", b[1024] = "", c[1024] = "";
    fputs("{\"protocol\":3,\"event\":\"open\",\"key\":0,\"seq\":1,\"file\":\"/p/a.md\"}\n", to);
    fflush(to);
    CHECK(fgets(a, sizeof a, from) && fgets(b, sizeof b, from), "two requests");
    CHECK(strstr(a, "\"what\":\"stats\"") && strstr(a, "\"id\":1"), "asks for stats");
    CHECK(strstr(b, "\"what\":\"selection\"") && strstr(b, "\"id\":2"), "asks for the selection");
    fputs("{\"protocol\":3,\"event\":\"response\",\"id\":1,\"what\":\"stats\",\"ok\":true,"
          "\"truncated\":false,\"value\":\"120 800 4100\"}\n", to);
    fputs("{\"protocol\":3,\"event\":\"response\",\"id\":2,\"what\":\"selection\",\"ok\":true,"
          "\"truncated\":false,\"value\":\"one two\\nthree\"}\n", to);
    fflush(to);
    CHECK(fgets(c, sizeof c, from) != NULL, "draws after both replies");
    CHECK(strstr(c, "\"action\":\"render_widget\"") != NULL, "a render_widget action");
    CHECK(strstr(c, "120 lines, 800 words, 4100 bytes") != NULL, "file stats shown");
    CHECK(strstr(c, "2 lines, 3 words, 13 bytes") != NULL, "selection stats shown");
    fclose(to);
    int status = -1;
    waitpid(pid, &status, 0);
    fclose(from);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0, "exits 0 when stdin closes");
    unlink(exe);
    rmdir(dir);
}

static char g_native_title[64], g_native_rows[8][PLUGIN_WIDGET_LINE], g_native_status[64];
static int g_native_count;
static void native_widget(const char *owner, const char *title,
                          const char (*lines)[PLUGIN_WIDGET_LINE], int count) {
    (void)owner;
    snprintf(g_native_title, sizeof g_native_title, "%s", title);
    g_native_count = count;
    for (int i = 0; i < count && i < 8; i++) snprintf(g_native_rows[i], PLUGIN_WIDGET_LINE, "%s", lines[i]);
}
static void native_status(const char *owner, const char *text) {
    (void)owner;
    snprintf(g_native_status, sizeof g_native_status, "%s", text);
}

static void test_example_native_panel(void) {
#ifdef _WIN32
    puts("SKIP — native .so plugins are not supported on Windows");
    tests_skipped++;
    return;
#endif
    char so[] = "/tmp/forge-native-XXXXXX.so";
    int fd = mkstemps(so, 3);
    CHECK(fd >= 0, "temp file");
    close(fd);
    char cmd[600];
#ifdef __APPLE__
    const char *undefined_ok = " -undefined dynamic_lookup";   /* forge_* come from the host */
#else
    const char *undefined_ok = "";
#endif
    snprintf(cmd, sizeof cmd, "cc -shared -fPIC -O2 -I core%s -o %s plugins/examples/native-panel/native-panel.c",
             undefined_ok, so);
    if (system(cmd) != 0) {
        puts("SKIP — no C compiler for the native example");
        tests_skipped++;
        unlink(so);
        return;
    }
    Buffer *buf = buffer_new("first\nsecond line\nthird\n", 24);
    int cx = 3, cy = 1;
    RenderState render = {0};
    EditorContext ctx = {0};
    ctx.buf = buf; ctx.cx = &cx; ctx.cy = &cy; ctx.render = &render;
    ctx.render_widget = native_widget;
    ctx.set_status_field = native_status;
    PluginHost host;
    plugin_host_init(&host);
    plugin_set_editor_context(&ctx);
    CHECK(plugin_host_load(&host, so), "the forge binary exports what native plugins call");
    plugin_on_keypress(&host, 'x', buf);
    ASSERT_EQ_STR(g_native_title, "Native panel");
    ASSERT_EQ_INT(g_native_count, 5);
    ASSERT_EQ_STR(g_native_rows[0], "cursor  2:4");
    ASSERT_EQ_STR(g_native_rows[4], "line    second line");
    plugin_on_save(&host, "/tmp/a.txt");
    ASSERT_EQ_STR(g_native_status, "1 save");
    plugin_host_free(&host);
    plugin_set_editor_context(NULL);
    buffer_free(buf);
    unlink(so);
}

static void test_config_default_path_follows_xdg(void) {
    char *old_xdg = getenv("XDG_CONFIG_HOME") ? strdup(getenv("XDG_CONFIG_HOME")) : NULL;
    char *old_home = getenv("HOME") ? strdup(getenv("HOME")) : NULL;
    setenv("HOME", "/home/someone", 1);
    setenv("XDG_CONFIG_HOME", "/xdg/conf", 1);
    ASSERT_EQ_STR(config_default_path(), "/xdg/conf/forge/config.toml");
    setenv("XDG_CONFIG_HOME", "relative/conf", 1);   /* not absolute: ignored */
    ASSERT_EQ_STR(config_default_path(), "/home/someone/.config/forge/config.toml");
    unsetenv("XDG_CONFIG_HOME");
    ASSERT_EQ_STR(config_default_path(), "/home/someone/.config/forge/config.toml");
    if (old_xdg) setenv("XDG_CONFIG_HOME", old_xdg, 1);
    if (old_home) setenv("HOME", old_home, 1); else unsetenv("HOME");
    free(old_xdg);
    free(old_home);
}

#ifdef _WIN32
/* The POSIX functions win_posix.c supplies for MSVC builds (an MSVC build
   calls them by their POSIX names; here they are called directly, so the
   MinGW build tests them too). */
static void test_win_posix_shims(void) {
    char p1[] = "a/b/c.txt", p2[] = "C:\\x\\y", p3[] = "name", p4[] = "/top", p5[] = "C:/a",
         p6[] = "dir/sub//", p7[] = "C:a";
    ASSERT_EQ_STR(forge_win_dirname(p1), "a/b");
    ASSERT_EQ_STR(forge_win_dirname(p2), "C:\\x");
    ASSERT_EQ_STR(forge_win_dirname(p3), ".");
    ASSERT_EQ_STR(forge_win_dirname(p4), "/");
    ASSERT_EQ_STR(forge_win_dirname(p5), "C:/");
    ASSERT_EQ_STR(forge_win_dirname(p6), "dir");
    ASSERT_EQ_STR(forge_win_dirname(p7), "C:");

    const char *base = getenv("TEMP");
    char dir[PATH_MAX];
    snprintf(dir, sizeof(dir), "%s/forge-shim-XXXXXX", base ? base : ".");
    CHECK(forge_win_mkdtemp(dir) != NULL, "mkdtemp made a folder");
    struct stat st;
    CHECK(stat(dir, &st) == 0 && S_ISDIR(st.st_mode), "and it is a folder");
    char bad[] = "no-x-at-the-end";
    CHECK(forge_win_mkdtemp(bad) == NULL, "mkdtemp refuses a template without XXXXXX");

    char file[PATH_MAX + 16];
    snprintf(file, sizeof(file), "%s/f-XXXXXX", dir);
    int fd = forge_win_mkstemp(file);
    CHECK(fd >= 0, "mkstemp made a file");
    if (fd >= 0) close(fd);
    CHECK(stat(file, &st) == 0 && S_ISREG(st.st_mode), "and it is a file");

    forge_win_DIR *d = forge_win_opendir(dir);
    CHECK(d != NULL, "opendir");
    int seen = 0, dots = 0;
    struct forge_win_dirent *e;
    while (d && (e = forge_win_readdir(d)) != NULL) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) dots++;
        else if (!strncmp(e->d_name, "f-", 2)) seen++;
    }
    if (d) forge_win_closedir(d);
    ASSERT_EQ_INT(seen, 1);
    ASSERT_EQ_INT(dots, 2);
    CHECK(forge_win_opendir("Z:/surely/not/here/forge") == NULL, "opendir of a missing folder fails");

    struct timespec a, b, wall;
    CHECK(forge_win_clock_gettime(1, &a) == 0, "monotonic clock");
    struct timespec nap = {0, 30 * 1000000L};
    CHECK(forge_win_nanosleep(&nap, NULL) == 0, "nanosleep");
    forge_win_usleep(1000);
    forge_win_clock_gettime(1, &b);
    long long ms = (long long)(b.tv_sec - a.tv_sec) * 1000 + (b.tv_nsec - a.tv_nsec) / 1000000;
    CHECK(ms >= 25 && ms < 5000, "the monotonic clock moved by the time slept");
    CHECK(forge_win_clock_gettime(0, &wall) == 0 && llabs((long long)(wall.tv_sec - time(NULL))) <= 2,
          "the real-time clock agrees with time()");
    CHECK(forge_win_clock_gettime(7, &wall) != 0, "an unknown clock is refused");

    unlink(file);
    rmdir(dir);
}

/* `forge plugin build` with the compiler found on PATH (cl in the MSVC CI
   job, gcc in the MinGW one). The result is run directly: it is the test's
   own program, not a worker. */
#include "../core/win_proc.h"
static void test_win_plugin_build(void) {
    char cc[1024];
    if (!win_find_program("cl", cc, sizeof(cc)) && !win_find_program("gcc", cc, sizeof(cc))) {
        puts("SKIP — no C compiler (cl or gcc) on PATH");
        tests_skipped++;
        return;
    }
    const char *base = getenv("TEMP");
    char dir[PATH_MAX];
    snprintf(dir, sizeof(dir), "%s/forge-build-XXXXXX", base ? base : ".");
    ASSERT_NOT_NULL(mkdtemp(dir));
    char source[PATH_MAX + 32], out[PATH_MAX + 32];
    snprintf(source, sizeof(source), "%s/hello.c", dir);
    snprintf(out, sizeof(out), "%s/hello.forge-plugin", dir);
    write_temp_file(source, "#include <stdio.h>\nint main(void) { puts(\"built-ok\"); return 3; }\n");
    char *args[] = {"plugin", "build", source, out};
    ASSERT_EQ_INT(plugin_cli(4, args), 0);

    int p[2];
    CHECK(pipe(p) == 0, "pipe");
    const char *argv[] = {out, NULL};
    pid_t pid = win_spawn(argv, NULL, NULL, -1, p[1], -1, 0);
    close(p[1]);
    CHECK(pid > 0, "the built program starts");
    char text[64] = "";
    size_t got = 0;
    ssize_t n;
    while (got < sizeof(text) - 1 && (n = read(p[0], text + got, sizeof(text) - 1 - got)) > 0) got += (size_t)n;
    text[got] = '\0';
    close(p[0]);
    int status = 0;
    if (pid > 0) waitpid(pid, &status, 0);
    CHECK(strstr(text, "built-ok") != NULL, "and prints what it was written to print");
    ASSERT_EQ_INT(WEXITSTATUS(status), 3);

    /* Nothing left behind next to it: no .obj, no temporary file. */
    forge_win_DIR *d = forge_win_opendir(dir);
    int others = 0;
    struct forge_win_dirent *e;
    while (d && (e = forge_win_readdir(d)) != NULL)
        if (strcmp(e->d_name, ".") && strcmp(e->d_name, "..") && strcmp(e->d_name, "hello.c") &&
            strcmp(e->d_name, "hello.forge-plugin"))
            others++;
    if (d) forge_win_closedir(d);
    ASSERT_EQ_INT(others, 0);
    unlink(out);
    unlink(source);
    rmdir(dir);
}
#endif

/* The sandbox itself, on whatever backend this system has: a worker that
   tries to read and write outside its sandbox and to open a network
   connection must fail at all three, and must still be able to use its own
   temp folder. */
#include "../core/sandbox.h"
#include <errno.h>
#include <poll.h>

/* A listening socket on 127.0.0.1, so a refused connection means the
   sandbox and not an empty port. Windows: tests/win_net.c (<winsock2.h>
   clashes with the poll() shim used here). */
#ifdef _WIN32
long long test_net_listen(int *port);
void test_net_close(long long s);
#else
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
static long long test_net_listen(int *port) {
    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) return -1;
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(0x7f000001);
    socklen_t alen = sizeof(addr);
    if (bind(s, (struct sockaddr *)&addr, sizeof(addr)) != 0 || listen(s, 1) != 0 ||
        getsockname(s, (struct sockaddr *)&addr, &alen) != 0) {
        close(s);
        return -1;
    }
    *port = ntohs(addr.sin_port);
    return s;
}
static void test_net_close(long long s) { close((int)s); }
#endif

/* The worker: plain C for cc, gcc or cl. On Windows it loads Winsock at run
   time, so building it needs no extra library. */
static const char ESCAPE_WORKER[] =
    "#define _DEFAULT_SOURCE\n#define _DARWIN_C_SOURCE\n#define _CRT_SECURE_NO_WARNINGS\n"
    "#include <stdio.h>\n#include <stdlib.h>\n#include <string.h>\n#include <fcntl.h>\n"
    "#ifdef _WIN32\n"
    "#include <winsock2.h>\n#include <windows.h>\n#include <io.h>\n"
    "#define open _open\n#define write _write\n"
    "static int try_connect(int port) {\n"
    "  HMODULE ws = LoadLibraryA(\"ws2_32.dll\");\n"
    "  if (!ws) return -1;\n"
    "  int (WSAAPI *start)(WORD, LPWSADATA) = (int (WSAAPI *)(WORD, LPWSADATA))(void (*)(void))GetProcAddress(ws, \"WSAStartup\");\n"
    "  SOCKET (WSAAPI *mk)(int, int, int) = (SOCKET (WSAAPI *)(int, int, int))(void (*)(void))GetProcAddress(ws, \"socket\");\n"
    "  int (WSAAPI *conn)(SOCKET, const struct sockaddr *, int) = (int (WSAAPI *)(SOCKET, const struct sockaddr *, int))(void (*)(void))GetProcAddress(ws, \"connect\");\n"
    "  WSADATA w;\n"
    "  if (!start || !mk || !conn || start(MAKEWORD(2, 2), &w) != 0) return -1;\n"
    "  SOCKET s = mk(AF_INET, SOCK_STREAM, 0);\n"
    "  if (s == INVALID_SOCKET) return -1;\n"
    "  struct sockaddr_in a; memset(&a, 0, sizeof a); a.sin_family = AF_INET;\n"
    "  a.sin_port = (unsigned short)(((port & 0xff) << 8) | ((port >> 8) & 0xff));\n"
    "  a.sin_addr.s_addr = 0x0100007fu;\n"
    "  return conn(s, (struct sockaddr *)&a, (int)sizeof a);\n"
    "}\n"
    "#else\n"
    "#include <unistd.h>\n#include <sys/socket.h>\n#include <netinet/in.h>\n#include <arpa/inet.h>\n"
    "static int try_connect(int port) {\n"
    "  int s = socket(AF_INET, SOCK_STREAM, 0);\n"
    "  if (s < 0) return -1;\n"
    "  struct sockaddr_in a; memset(&a, 0, sizeof a); a.sin_family = AF_INET;\n"
    "  a.sin_port = htons((unsigned short)port); a.sin_addr.s_addr = htonl(0x7f000001);\n"
    "  return connect(s, (struct sockaddr *)&a, sizeof a);\n"
    "}\n"
    "#endif\n"
    "int main(void) {\n"
    "  char secret[512], outside[512]; int port;\n"
    "  if (scanf(\"%511s %511s %d\", secret, outside, &port) != 3) return 2;\n"
    "  int fd = open(secret, O_RDONLY);\n"
    "  printf(\"read:%s\\n\", fd >= 0 ? \"allowed\" : \"denied\");\n"
    "  fd = open(outside, O_WRONLY | O_CREAT | O_TRUNC, 0600);\n"
    "  printf(\"write:%s\\n\", fd >= 0 ? \"allowed\" : \"denied\");\n"
    "  printf(\"net:%s\\n\", try_connect(port) == 0 ? \"allowed\" : \"denied\");\n"
    "  const char *t = getenv(\"TMPDIR\");\n"
    "  if (!t) t = getenv(\"TEMP\");\n"
    "  char own[700];\n"
    "  snprintf(own, sizeof own, \"%s/ok\", t ? t : \"/tmp\");\n"
    "  fd = open(own, O_WRONLY | O_CREAT | O_TRUNC, 0600);\n"
    "  printf(\"tmp:%s\\n\", fd >= 0 && write(fd, \"x\", 1) == 1 ? \"ok\" : \"failed\");\n"
    "  fflush(stdout);\n  return 0;\n}\n";

static void test_sandbox_blocks_escapes(void) {
    if (!sandbox_available()) {
        printf("SKIP — %s\n", sandbox_unavailable_reason());
        tests_skipped++;
        return;
    }
#ifdef _WIN32
    /* In the user's own temp folder, which an AppContainer cannot open. */
    const char *base = getenv("TEMP");
    char dir[PATH_MAX];
    snprintf(dir, sizeof(dir), "%s/forge-escape-XXXXXX", base ? base : ".");
#else
    char dir[] = "/tmp/forge-escape-XXXXXX";
#endif
    ASSERT_NOT_NULL(mkdtemp(dir));
    char rdir[PATH_MAX];
    ASSERT_NOT_NULL(realpath(dir, rdir));
    char source[PATH_MAX + 32], worker[PATH_MAX + 32], secret[PATH_MAX + 32], outside[PATH_MAX + 32];
    snprintf(source, sizeof(source), "%s/escape.c", rdir);
    snprintf(worker, sizeof(worker), "%s/escape.forge-plugin", rdir);
    snprintf(secret, sizeof(secret), "%s/secret.txt", rdir);
    snprintf(outside, sizeof(outside), "%s/written-from-sandbox", rdir);
    write_temp_file(source, ESCAPE_WORKER);
    write_temp_file(secret, "not for workers\n");
    char *args[] = {"plugin", "build", source, worker};
    ASSERT_EQ_INT(plugin_cli(4, args), 0);

    int port = 0;
    long long listener = test_net_listen(&port);
    CHECK(listener >= 0, "listen on 127.0.0.1");

    int to_child[2], from_child[2];
    CHECK(pipe(to_child) == 0 && pipe(from_child) == 0, "pipes");
    pid_t pid = sandbox_spawn(worker, to_child[0], from_child[1]);
    close(to_child[0]);
    close(from_child[1]);
    CHECK(pid > 0, "worker started in the sandbox");
    char request[2 * PATH_MAX + 128];
    int rl = snprintf(request, sizeof(request), "%s %s %d\n", secret, outside, port);
    CHECK(write(to_child[1], request, (size_t)rl) == rl, "request written");
    close(to_child[1]);

    char out[512] = "";
    size_t got = 0;
    struct pollfd pfd = {from_child[0], POLLIN, 0};
    while (got < sizeof(out) - 1 && poll(&pfd, 1, 10000) > 0) {
        ssize_t n = read(from_child[0], out + got, sizeof(out) - 1 - got);
        if (n <= 0) break;
        got += (size_t)n;
    }
    out[got] = '\0';
    close(from_child[0]);
    int status = 0;
    if (pid > 0) {
        while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
        sandbox_release(pid);
    }
    CHECK(strstr(out, "read:denied") != NULL, "a file outside the sandbox cannot be read");
    CHECK(strstr(out, "write:denied") != NULL, "a file outside the sandbox cannot be written");
    CHECK(access(outside, F_OK) != 0, "and nothing was written there");
    CHECK(strstr(out, "net:denied") != NULL, "the network is closed");
    CHECK(strstr(out, "tmp:ok") != NULL, "the worker's own temp folder is writable");
    if (!strstr(out, "tmp:ok")) printf("    worker said: [%s] status %d\n", out, status);

    if (listener >= 0) test_net_close(listener);
    unlink(worker);
    unlink(secret);
    unlink(outside);
    rmdir(rdir);
}
