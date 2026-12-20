#ifndef FORGE_SESSION_H
#define FORGE_SESSION_H

/* What was open in a project when Forge last exited: the files, the cursor in
   each, which file each editor pane showed, and the shape of the panes.

   It is stored per project in the user's state directory
   ($XDG_STATE_HOME/forge/sessions, else ~/.local/state/forge/sessions),
   never inside the project, so a repository cannot make Forge open files by
   shipping a session file. Only regular files inside the project root are
   restored. */

#include <stdbool.h>
#include <stddef.h>

#define SESSION_MAX_FILES 32
#define SESSION_MAX_PANES 6
#define SESSION_PATH_MAX 1024

typedef struct {
    char root[SESSION_PATH_MAX];
    int  file_count;
    char files[SESSION_MAX_FILES][SESSION_PATH_MAX];
    int  line[SESSION_MAX_FILES];       /* 0-based */
    int  col[SESSION_MAX_FILES];        /* byte column */
    int  active;                        /* index into files */
    int  active_pane;                   /* pane leaf id */
    int  pane_file[SESSION_MAX_PANES];  /* index into files, -1 = none, by leaf id */
    char pane_shape[96];                /* panes_to_string(), empty when unsplit */
} Session;

/* True if path is root itself or lies below it (textual check; call it on
   realpath()ed strings). */
bool session_path_inside(const char *root, const char *path);
/* A path that may be written into the file: no quotes, backslashes or control
   characters. */
bool session_path_storable(const char *path);

bool session_file_for(const char *root, char *out, size_t cap);
bool session_save_to(const char *file, const Session *s);
bool session_load_from(const char *file, const char *root, Session *out);

/* Convenience: default location. */
bool session_save(const Session *s);
bool session_load(const char *root, Session *out);

#endif
