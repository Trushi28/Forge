#ifndef FORGE_LANG_H
#define FORGE_LANG_H

#include <stdbool.h>

/* Static facts about a language, keyed by file name. Used for per-language
   config ([lang.<id>]), comment toggling and smart indentation. */
typedef struct {
    const char *id;             /* "c", "python", ... ("text" if unknown) */
    const char *line_comment;   /* "//", "#", "--" or NULL                */
    const char *block_open;     /* "/ *" style block comment, or NULL     */
    const char *block_close;
    bool        indent_after_colon; /* Python/YAML: indent after ':'     */
    bool        hard_tabs;      /* Makefiles need real tabs              */
} LangInfo;

/* Never returns NULL. */
const LangInfo *lang_for_path(const char *path);
const LangInfo *lang_by_id(const char *id);

#endif
