#ifndef FORGE_PLUGIN_H
#define FORGE_PLUGIN_H

#include <stdbool.h>
#include <sys/types.h>
#include <stddef.h>

/* Forward declarations — avoid pulling in full headers */
struct Buffer;
struct RenderState;

/* ── Shell hooks ────────────────────────────────────────────── */

/* Execute a shell hook command. $FILE is replaced with filepath.
   Non-blocking: fires and forgets. */
void plugin_run_hook(const char *command, const char *filepath);
/* The same, run in `cwd` (NULL: the editor's) with extra "NAME=value"
   variables (NULL-terminated list, or NULL). */
void plugin_run_hook_env(const char *command, const char *filepath, const char *cwd,
                         const char *const *env);
/* Run a command (with $FILE expanded and quoted) and wait for it, killing it
   after timeout_ms. Returns its exit status, -1 on spawn failure, -2 on
   timeout. The first part of its stderr is copied into err. */
int  plugin_run_command_sync(const char *command, const char *filepath,
                             int timeout_ms, char *err, size_t err_cap);

#define PLUGIN_WIDGET_LINE      160
#define PLUGIN_WIDGET_MAX_LINES 40
#define PLUGIN_PROTOCOL         3
#include "pluginmgr.h"

/* ── Editor context — exposes editor state to plugin API ───── */

typedef struct {
    struct Buffer      *buf;       /* active buffer */
    int                *cx;        /* pointer to cursor column */
    int                *cy;        /* pointer to cursor row */
    struct RenderState *render;    /* for forge_notify → status bar */
    const char        **filepath;  /* pointer to current filepath */
    void (*worker_insert)(const char *text, size_t len); /* main-thread edit */

    /* Protocol v3 / native API actions. All run on the editor thread and go
       through undo and collaboration like typed edits. NULL = unsupported. */
    void (*edit_insert)(const char *text, size_t len, bool keep_cursor);
    void (*edit_delete_before)(int n);
    void (*edit_delete_around)(int before, int after);  /* characters, ≤ 64 each */
    void (*replace_selection)(const char *text, size_t len);
    void (*set_status_field)(const char *owner, const char *text);
    bool (*open_file)(const char *path, char *err, size_t err_cap); /* project only */
    void (*goto_pos)(int line, int col);                           /* 1-based */
    void (*render_widget)(const char *owner, const char *title,
                          const char (*lines)[PLUGIN_WIDGET_LINE], int count);
    /* "selection", "line", "word", "cursor", "language" or "text" */
    bool (*read_value)(const char *what, char *out, size_t cap, bool *truncated);
    bool allow_worker_read;    /* [plugins] allow_read: answer worker requests */
} EditorContext;

/* Set the editor context. Must be called before plugins fire events. */
void plugin_set_editor_context(EditorContext *ctx);
/* First restart delay after a worker crash (default 1000 ms; tests shorten it). */
void plugin_set_restart_delay_ms(int ms);

/* ── Loaded plugin info ─────────────────────────────────────── */

#define PLUGIN_MAX_LOADED  32
#define PLUGIN_MAX_CALLBACKS 16
#define PLUGIN_MAX_WORKERS 16
#define PLUGIN_WORKER_MAX_LINE 4096

typedef void (*plugin_save_cb)(const char *filepath);
typedef void (*plugin_open_cb)(const char *filepath);
typedef void (*plugin_close_cb)(const char *filepath);
typedef void (*plugin_keypress_cb)(int key, void *buf);

typedef struct {
    char   name[128];      /* plugin filename (e.g. "autopairs.so") */
    char   path[512];      /* full path to .so file */
    void  *handle;         /* dlopen handle */
    bool   loaded;
} LoadedPlugin;

typedef struct {
    char   name[128];
    char   path[512];
    pid_t  pid;
    int    input_fd;
    int    output_fd;
#ifdef _WIN32
    int    input_peek_fd;      /* our copy of the worker's stdin read end: how full it is */
#endif
    char   read_buffer[PLUGIN_WORKER_MAX_LINE];
    size_t read_len;
    bool   running;
    unsigned perms;            /* PLUGIN_PERM_* from its manifest; all for a loose worker */
    bool   managed;            /* started from an installed, enabled manifest */
    unsigned denied_notice;    /* permissions already reported to the user */
    /* Restart after a crash: after 1 s, 2 s, 4 s; a fourth crash within a
       minute of the first restart turns the worker off until it is reloaded. */
    int    exit_status;        /* waitpid status of the last exit, -1 if unknown */
    bool   crashed;            /* ended on its own: waiting to be restarted */
    bool   disabled;           /* crashed too often: not restarted */
    long long restart_due_ms;  /* monotonic time of the next restart */
    long long restarts_ms[3];  /* when the last restarts happened (0 = none) */
} PluginWorker;

/* ── Plugin host ────────────────────────────────────────────── */

typedef struct {
    bool initialized;

    /* Loaded .so plugins */
    LoadedPlugin  plugins[PLUGIN_MAX_LOADED];
    int           plugin_count;

    /* Versioned JSON-line workers; process isolation protects the editor
       from plugin crashes, but these processes still run as the user. */
    PluginWorker  workers[PLUGIN_MAX_WORKERS];
    int           worker_count;

    /* Registered callbacks from all plugins */
    plugin_save_cb      on_save_cbs[PLUGIN_MAX_CALLBACKS];
    int                 on_save_count;

    plugin_open_cb      on_open_cbs[PLUGIN_MAX_CALLBACKS];
    int                 on_open_count;

    plugin_close_cb     on_close_cbs[PLUGIN_MAX_CALLBACKS];
    int                 on_close_count;

    plugin_keypress_cb  on_keypress_cbs[PLUGIN_MAX_CALLBACKS];
    int                 on_keypress_count;

    /* Plugin search paths */
    char  search_paths[4][512];
    int   search_path_count;
    long  state_stamp[4][2];   /* plugins.toml mtime (s, ns) at the last reconcile */
} PluginHost;

/* ── Plugin host lifecycle ──────────────────────────────────── */

void plugin_host_init(PluginHost *ph);
void plugin_host_free(PluginHost *ph);

/* Scan a directory for .so plugins and load them */
int  plugin_host_load_dir(PluginHost *ph, const char *dir);
int  plugin_workers_load_dir(PluginHost *ph, const char *dir);
bool plugin_worker_sandbox_available(void);
void plugin_workers_stop_all(PluginHost *ph);
/* Make the running managed workers match plugins.toml for one plugin folder:
   stop the ones no longer enabled, start the newly enabled ones. Cheap when
   nothing changed (one stat). `slot` is the index of dir in search_paths.
   Returns how many workers were started or stopped. Loose workers are left
   alone. */
int  plugin_workers_reconcile(PluginHost *ph, const char *dir, int slot);
void plugin_workers_poll(PluginHost *ph);
/* Call once per key the editor handles. Events carry the counter as "seq";
   an edit action that names an older seq is dropped, because the user has
   typed or moved since the worker saw the event. */
void plugin_note_input(void);
unsigned long plugin_input_seq(void);
int  plugin_cli(int argc, char **argv);

/* Load a single plugin by path */
bool plugin_host_load(PluginHost *ph, const char *path);

/* Unload a plugin by name */
void plugin_host_unload(PluginHost *ph, const char *name);

/* ── Fire events to all plugins ─────────────────────────────── */

void plugin_on_save(PluginHost *ph, const char *filepath);
void plugin_on_open(PluginHost *ph, const char *filepath);
void plugin_on_close(PluginHost *ph, const char *filepath);
void plugin_on_keypress(PluginHost *ph, int key, void *buf);

/* ── Plugin API registration (called by plugins via forge_api) ── */

void plugin_register_on_save(plugin_save_cb cb);
void plugin_register_on_open(plugin_open_cb cb);
void plugin_register_on_close(plugin_close_cb cb);
void plugin_register_on_keypress(plugin_keypress_cb cb);

#endif

