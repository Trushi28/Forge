/* Incremental tree-sitter highlighting must give the same tokens as a fresh
   parse after any sequence of edits, including edits that arrive while a
   time-sliced parse is still running. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "../core/syntax.h"

#ifndef HAS_TREE_SITTER_C
int main(void) { puts("syntax incremental: skipped (no tree-sitter C grammar)"); return 0; }
#else

static const char *base_src =
    "#include <stdio.h>\n#define N 10\n"
    "/* block comment */\n"
    "static int add(int a, int b) { return a + b; }\n"
    "struct point { double x, y; };\n"
    "int main(void) {\n"
    "    const char *s = \"hi \\\"there\\\"\"; // trailing\n"
    "    for (int i = 0; i < N; i++) { printf(\"%d\\n\", add(i, 0x1f)); }\n"
    "    char c = 'x';\n"
    "    return 0;\n"
    "}\n";

static const char *frag[] = {
    "x", " ", "\n", "int ", "/*", "*/", "//", "\"", "'", "{", "}", "(", ")", ";",
    "#define A 1\n", "return ", "foo(1);", "\\", "0x", "struct s ", "/* c */", "\n\n",
};

static char *g_text;
static size_t g_len;

static void set_text(const char *t, size_t n) {
    free(g_text);
    g_text = malloc(n + 1);
    memcpy(g_text, t, n);
    g_text[n] = '\0';
    g_len = n;
}

static void random_edit(void) {
    size_t at = g_len ? (size_t)rand() % (g_len + 1) : 0;
    int kind = rand() % 3;
    if (kind == 0 && g_len) {                       /* delete */
        size_t n = 1 + (size_t)rand() % 12;
        if (at + n > g_len) n = g_len - at;
        memmove(g_text + at, g_text + at + n, g_len - at - n + 1);
        g_len -= n;
        return;
    }
    const char *f = frag[rand() % (int)(sizeof(frag) / sizeof(frag[0]))];
    size_t n = strlen(f);
    if (kind == 2 && g_len) {                       /* replace a few bytes */
        size_t d = 1 + (size_t)rand() % 5;
        if (at + d > g_len) d = g_len - at;
        memmove(g_text + at, g_text + at + d, g_len - at - d + 1);
        g_len -= d;
    }
    g_text = realloc(g_text, g_len + n + 1);
    memmove(g_text + at + n, g_text + at, g_len - at + 1);
    memcpy(g_text + at, f, n);
    g_len += n;
}

static int compare(uint64_t id, const char *what, int step) {
    uint8_t *inc = calloc(g_len + 1, 1), *ref = calloc(g_len + 1, 1);
    int bad = 0;
    if (!syntax_c_tokens(id, 0, g_len, inc)) bad = 1;
    else if (!syntax_highlight_c(g_text, g_len, ref)) bad = 1;
    else if (memcmp(inc, ref, g_len) != 0) {
        size_t i = 0;
        while (inc[i] == ref[i]) i++;
        fprintf(stderr, "MISMATCH (%s, step %d) at byte %zu of %zu: incremental %d, fresh %d\n",
                what, step, i, g_len, inc[i], ref[i]);
        bad = 1;
    }
    free(inc);
    free(ref);
    return bad;
}

static SyntaxStatus finish(uint64_t id, uint64_t rev, int budget_us, int *slices) {
    SyntaxStatus st;
    int guard = 0;
    *slices = 0;
    do {
        st = syntax_c_sync(id, rev, g_text, g_len, budget_us);
        (*slices)++;
    } while (st == SYNTAX_PENDING && ++guard < 100000);
    return st;
}

int main(void) {
    srand(12345);
    int failures = 0;
    unsigned seed_runs = 0;

    /* 1. One revision per edit, unlimited and very small budgets. */
    for (int budget = -1; budget <= 50; budget += (budget < 0 ? 1 : 50)) {
        set_text(base_src, strlen(base_src));
        uint64_t id = 7 + (uint64_t)(budget + 1), rev = 1;
        int slices;
        if (finish(id, rev, budget, &slices) != SYNTAX_READY) { puts("first parse failed"); return 1; }
        failures += compare(id, "initial", 0);
        for (int step = 1; step <= 400; step++) {
            random_edit();
            rev++;
            if (finish(id, rev, budget, &slices) != SYNTAX_READY) { puts("sync failed"); return 1; }
            { int f = compare(id, budget < 0 ? "unlimited" : "sliced", step); if (f) fprintf(stderr, "   (took %d slices)\n", slices); failures += f; }
            seed_runs++;
        }
    }

    /* 2. Several edits between syncs (undo-jump, replace-all, remote ops). */
    set_text(base_src, strlen(base_src));
    uint64_t id = 99, rev = 1;
    int slices;
    finish(id, rev, -1, &slices);
    for (int step = 1; step <= 200; step++) {
        int burst = 1 + rand() % 6;
        for (int k = 0; k < burst; k++) { random_edit(); rev++; }
        if (finish(id, rev, -1, &slices) != SYNTAX_READY) return 1;
        failures += compare(id, "burst", step);
    }

    /* 3. A parse is cut short, then the text changes underneath it. */
    {
        size_t cap = 600000;
        char *big = malloc(cap);
        size_t n = 0;
        while (n + strlen(base_src) < cap) { memcpy(big + n, base_src, strlen(base_src)); n += strlen(base_src); }
        set_text(big, n);
        free(big);
        uint64_t bid = 123, brev = 1;
        SyntaxStatus st = syntax_c_sync(bid, brev, g_text, g_len, 1);
        if (st != SYNTAX_PENDING) { fprintf(stderr, "expected PENDING for a 1us budget, got %d\n", st); failures++; }
        if (syntax_c_state(bid, brev) != SYNTAX_PENDING) { fprintf(stderr, "state should be PENDING\n"); failures++; }
        random_edit(); brev++;
        if (syntax_c_state(bid, brev) != SYNTAX_STALE) { fprintf(stderr, "new revision should be STALE\n"); failures++; }
        if (finish(bid, brev, 2000, &slices) != SYNTAX_READY) { fprintf(stderr, "abandoned parse never finished\n"); failures++; }
        failures += compare(bid, "abandoned", 0);
        if (slices < 2) { fprintf(stderr, "a 600 KB first parse should need several slices (got %d)\n", slices); failures++; }
        /* same text under a new revision costs nothing */
        brev++;
        if (syntax_c_sync(bid, brev, g_text, g_len, 0) != SYNTAX_READY) { fprintf(stderr, "same-text revision should be READY\n"); failures++; }
    }

    /* 4. More buffers than cache slots: eviction must not corrupt anything. */
    for (uint64_t b = 1000; b < 1020; b++) {
        set_text(base_src, strlen(base_src));
        random_edit();
        finish(b, 1, -1, &slices);
        failures += compare(b, "eviction", (int)b);
    }

    free(g_text);
    if (failures) { printf("syntax incremental: %d FAILURES\n", failures); return 1; }
    printf("syntax incremental: ok (%u random edits, sliced and unlimited, bursts, abandon, eviction)\n", seed_runs);
    return 0;
}
#endif
