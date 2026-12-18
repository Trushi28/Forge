#ifndef FORGE_EXPLORER_H
#define FORGE_EXPLORER_H

/* File explorer: a lazily loaded directory tree shown in a dock panel.
   The editor performs file operations (open, new, rename, delete) for the
   actions returned by explorer_handle_key; this module only keeps the tree,
   the selection and draws it. */

#include "theme.h"
#include <limits.h>
#include <stdbool.h>

#define EXPLORER_MAX_ENTRIES 4000   /* per directory */

typedef struct ExNode {
    char *name;
    char *path;                 /* absolute */
    bool  dir;
    bool  expanded;
    bool  loaded;
    int   depth;
    struct ExNode *children;
    int   child_count;
} ExNode;

typedef enum {
    EX_NONE = 0,     /* consumed */
    EX_OPEN,         /* open the selected file */
    EX_NEW_FILE,     /* prompt for a name inside the selected directory */
    EX_NEW_DIR,
    EX_RENAME,
    EX_DELETE,
    EX_REFRESH,
    EX_CLOSE,        /* hide the panel */
    EX_UNFOCUS,      /* back to the editor */
    EX_PASS,
} ExplorerAction;

/* Git status lookup: flags (see git.h GFS_*) for an absolute path, 0 if
   clean. Directories should report the union of their children. */
typedef unsigned (*ExplorerStatusFn)(const char *abs_path, bool dir, void *ud);

typedef struct {
    bool     visible;
    bool     focused;
    bool     show_hidden;
    char     root[PATH_MAX];
    ExNode   top;               /* the root directory itself */
    ExNode **rows;              /* flattened visible nodes */
    int      row_count, row_cap;
    int      selected, scroll;
    bool     border_left;       /* docked on the right: border faces left */
} Explorer;

/* Load `root` (its first level). Keeps expansion state when reopening the
   same root. Returns false if it is not a readable directory. */
bool explorer_open(Explorer *ex, const char *root);
void explorer_free(Explorer *ex);

/* Re-read directories from disk, keeping what was expanded and selected. */
void explorer_refresh(Explorer *ex);

/* Rebuild ex->rows after expanding/collapsing. */
void explorer_flatten(Explorer *ex);

/* Expand every parent of `path` and select it. Returns false if `path` is
   not below the root. */
bool explorer_reveal(Explorer *ex, const char *path);

ExplorerAction explorer_handle_key(Explorer *ex, int key);

/* The selected node, or NULL. */
const ExNode *explorer_selected(const Explorer *ex);
/* Directory for "new file here": the selected directory, or the parent of
   the selected file, or the root. */
const char *explorer_target_dir(const Explorer *ex);

void explorer_render(Explorer *ex, const ForgeTheme *t, int row, int col,
                     int width, int height, ExplorerStatusFn status, void *ud);

#endif
