#ifndef FORGE_PLUGINMGR_H
#define FORGE_PLUGINMGR_H

/* Plugin management: manifests, install / enable / disable / remove, and the
   permission set a sandboxed worker is held to.

   A managed plugin is a folder in <config>/plugins/<name>/ holding
   forge-plugin.toml and its worker executable. Whether it is enabled is kept
   in <config>/plugins.toml. Loose *.forge-plugin files (no manifest) keep
   working as before, with every action allowed. */

#include <stdbool.h>
#include <stddef.h>

#define PLUGIN_PERM_EDIT    1u   /* insert, replace_selection, delete, goto */
#define PLUGIN_PERM_READ    2u   /* request: read selection, line, text ...  */
#define PLUGIN_PERM_OPEN    4u   /* open_file                                */
#define PLUGIN_PERM_STATUS  8u   /* notify, set_status                       */
#define PLUGIN_PERM_PANEL   16u  /* render_widget                            */
#define PLUGIN_PERM_ALL     31u

typedef struct {
    char     name[64];
    char     version[32];
    char     description[160];
    char     kind[16];          /* "worker" */
    char     entry[128];        /* executable inside the plugin folder */
    char     min_forge[16];
    unsigned perms;
    bool     managed;           /* has a manifest */
    bool     enabled;
    char     dir[1100];
    char     entry_path[1300];
    char     legacy_kind[16];   /* unmanaged: "worker" (.forge-plugin) or "native" (.so) */
} PluginInfo;

/* Parse the text of a forge-plugin.toml. False with a message in err. */
bool plugin_manifest_parse(const char *text, PluginInfo *out, char *err, size_t err_cap);
bool plugin_name_valid(const char *name);
/* The permission an action needs; 0 for an unknown action. */
unsigned plugin_perm_for_action(const char *action);
const char *plugin_perm_name(unsigned bit);
void plugin_perm_names(unsigned perms, char *out, size_t cap);   /* "edit, status" */
bool plugin_version_at_least(const char *have, const char *need);

/* Directory-based API (plugins_dir is <config>/plugins; plugins.toml sits
   next to it). */
int  pluginmgr_scan(const char *plugins_dir, PluginInfo *out, int max);
int  pluginmgr_enabled_workers(const char *plugins_dir, PluginInfo *out, int max);
bool pluginmgr_install(const char *plugins_dir, const char *src_dir, char *msg, size_t cap);
bool pluginmgr_remove(const char *plugins_dir, const char *name, char *msg, size_t cap);
bool pluginmgr_set_enabled(const char *plugins_dir, const char *name, bool on,
                           char *msg, size_t cap);

void pluginmgr_set_forge_version(const char *v);

/* forge plugin list|install|enable|disable|remove|info ... */
int  pluginmgr_cli(int argc, char **argv);

#endif
