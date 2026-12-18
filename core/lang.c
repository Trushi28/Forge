#include "lang.h"
#include <string.h>
#include <strings.h>

static const LangInfo LANGS[] = {
    /* id           line   block-open block-close colon  tabs */
    {"text",        NULL,  NULL, NULL,  false, false},
    {"c",           "//",  "/*", "*/",  false, false},
    {"cpp",         "//",  "/*", "*/",  false, false},
    {"rust",        "//",  "/*", "*/",  false, false},
    {"go",          "//",  "/*", "*/",  false, false},
    {"javascript",  "//",  "/*", "*/",  false, false},
    {"typescript",  "//",  "/*", "*/",  false, false},
    {"java",        "//",  "/*", "*/",  false, false},
    {"zig",         "//",  NULL, NULL,  false, false},
    {"css",         NULL,  "/*", "*/",  false, false},
    {"python",      "#",   NULL, NULL,  true,  false},
    {"shell",       "#",   NULL, NULL,  false, false},
    {"ruby",        "#",   NULL, NULL,  false, false},
    {"toml",        "#",   NULL, NULL,  false, false},
    {"yaml",        "#",   NULL, NULL,  true,  false},
    {"make",        "#",   NULL, NULL,  true,  true},
    {"lua",         "--",  "--[[", "]]", false, false},
    {"sql",         "--",  "/*", "*/",  false, false},
    {"html",        NULL,  "<!--", "-->", false, false},
    {"markdown",    NULL,  "<!--", "-->", false, false},
    {"json",        NULL,  NULL, NULL,  false, false},
};

typedef struct { const char *ext; const char *id; } ExtMap;

static const ExtMap EXTS[] = {
    {".c", "c"}, {".h", "c"},
    {".cc", "cpp"}, {".cpp", "cpp"}, {".cxx", "cpp"}, {".hpp", "cpp"}, {".hh", "cpp"},
    {".rs", "rust"}, {".go", "go"},
    {".js", "javascript"}, {".jsx", "javascript"}, {".mjs", "javascript"}, {".cjs", "javascript"},
    {".ts", "typescript"}, {".tsx", "typescript"},
    {".java", "java"}, {".zig", "zig"}, {".css", "css"}, {".scss", "css"},
    {".py", "python"}, {".pyi", "python"},
    {".sh", "shell"}, {".bash", "shell"}, {".zsh", "shell"},
    {".rb", "ruby"}, {".toml", "toml"}, {".yml", "yaml"}, {".yaml", "yaml"},
    {".mk", "make"}, {".lua", "lua"}, {".sql", "sql"},
    {".html", "html"}, {".htm", "html"}, {".xml", "html"},
    {".md", "markdown"}, {".markdown", "markdown"},
    {".json", "json"}, {".jsonc", "json"},
};

const LangInfo *lang_by_id(const char *id) {
    if (id) {
        for (size_t i = 0; i < sizeof(LANGS) / sizeof(LANGS[0]); i++)
            if (strcmp(LANGS[i].id, id) == 0) return &LANGS[i];
    }
    return &LANGS[0];
}

const LangInfo *lang_for_path(const char *path) {
    if (!path || !path[0]) return &LANGS[0];
    const char *base = strrchr(path, '/');
    base = base ? base + 1 : path;
    if (strcmp(base, "Makefile") == 0 || strcmp(base, "makefile") == 0 ||
        strcmp(base, "GNUmakefile") == 0)
        return lang_by_id("make");
    if (strcmp(base, ".bashrc") == 0 || strcmp(base, ".zshrc") == 0 ||
        strcmp(base, ".profile") == 0 || strcmp(base, "PKGBUILD") == 0)
        return lang_by_id("shell");
    const char *ext = strrchr(base, '.');
    if (!ext) return &LANGS[0];
    for (size_t i = 0; i < sizeof(EXTS) / sizeof(EXTS[0]); i++)
        if (strcasecmp(EXTS[i].ext, ext) == 0) return lang_by_id(EXTS[i].id);
    return &LANGS[0];
}
