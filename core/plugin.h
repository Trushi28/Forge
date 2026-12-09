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

/* ── Editor context — exposes editor state to plugin API ───── */

typedef struct {
    struct Buffer      *buf;       /* active buffer */
    int                *cx;        /* pointer to cursor column */
    int                *cy;        /* pointer to cursor row */
    struct RenderState *render;    /* for forge_notify → status bar */
    const char        **filepath;  /* pointer to current filepath */
    void (*worker_insert)(const char *text, size_t len); /* main-thread edit */
} EditorContext;

/* Set the editor context. Must be called before plugins fire events. */
void plugin_set_editor_context(EditorContext *ctx);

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
    char   read_buffer[PLUGIN_WORKER_MAX_LINE];
    size_t read_len;
    bool   running;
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
} PluginHost;

/* ── Plugin host lifecycle ──────────────────────────────────── */

void plugin_host_init(PluginHost *ph);
void plugin_host_free(PluginHost *ph);

/* Scan a directory for .so plugins and load them */
int  plugin_host_load_dir(PluginHost *ph, const char *dir);
int  plugin_workers_load_dir(PluginHost *ph, const char *dir);
bool plugin_worker_sandbox_available(void);
void plugin_workers_stop_all(PluginHost *ph);
void plugin_workers_poll(PluginHost *ph);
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

