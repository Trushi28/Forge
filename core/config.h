#ifndef FORGE_CONFIG_H
#define FORGE_CONFIG_H

#include <stdbool.h>
#include <stddef.h>
#include <time.h>
#include <stdio.h>
#include "layout.h"

#define FORGE_MAX_PATH 512

/* ── Per-language overrides ([lang.<id>]) ───────────────────── */

#define FORGE_MAX_LANGS 24

typedef struct {
    char name[32];        /* language id, e.g. "python"                  */
    int  indent;          /* 0 = use [editor].tab_width                   */
    int  use_spaces;      /* -1 = unset, 0 = tabs, 1 = spaces             */
    char formatter[256];  /* shell command, $FILE is replaced (quoted)   */
    char lsp[128];        /* server command; "off" disables, "" = auto   */
    int  trim_trailing_whitespace; /* -1 unset                            */
    int  final_newline;            /* -1 unset                            */
} LangConfig;

/* ── User-configurable settings ─────────────────────────────── */

typedef struct {
    /* [editor] */
    int   tab_width;
    bool  use_spaces;
    bool  show_line_numbers;
    bool  mouse_enabled;
    bool  modal_ignored;        /* old [editor] modal = true: no longer supported */
    int   scrolloff;
    char  theme_name[64];

    /* [keys]: user key bindings, checked before the built-in keys */
#define FORGE_MAX_KEYBINDS 64
    struct { int key; char name[32]; char command[96]; } keys[FORGE_MAX_KEYBINDS];
    int   key_count;
    /* [keys] leader = "Alt+Space", then "leader+f" = "<command>": the leader
       key, then one more key within leader_timeout ms. */
    int   leader_key;
    int   leader_timeout;
    struct { int key; char name[40]; char command[96]; } leader_keys[FORGE_MAX_KEYBINDS];
    int   leader_count;
    char  load_warning[200];    /* first problem found in the files, shown once */

    /* [lsp] */
    bool  lsp_auto_detect;
    bool  lsp_show_hints;
    bool  lsp_completion;
    bool  lsp_diagnostics;

    /* [git] */
    bool  git_show_gutter;
    bool  git_show_blame;
    bool  git_timeline;

    /* [guild] */
    char  guild_handle[64];
    char  guild_name[128];
    char  guild_color[32];
    bool  guild_announce_lan;
    int   guild_away_after;     /* seconds without a key before "away"; 0 = never */

    /* [hooks] */
    char  hook_on_save[256];
    char  hook_on_open[256];
    char  hook_on_close[256];
    char  hook_on_git_commit[256];

    /* [lang.<id>] — per-language overrides (see lang.h for ids) */
    LangConfig langs[FORGE_MAX_LANGS];
    int   lang_count;

    /* [editor] save-time cleanup (per-language values override these) */
    bool  trim_trailing_whitespace;
    bool  final_newline;
    bool  soft_wrap;
    bool  restore_session;      /* [ui] restore_session: reopen last files and panes */

    /* Slot-based UI widgets config */
    char  gutter_widgets[8][64];
    int   gutter_widget_count;
    
#define STATUSBAR_MAX_FIELDS 12
    char  statusbar_widgets[STATUSBAR_MAX_FIELDS][64];
    int   statusbar_widget_count;
    
    /* Dock slots around the editor ([ui.slots.<name>], [ui] layout) */
    SlotSpec slots[LAYOUT_MAX_SLOTS];
    int   slot_count;
    char  layout_name[32];      /* preset the slots started from */
    bool  always_show_tabs;     /* [ui] tabs = "always" */
    int   split_ratio;          /* percentage allocated to the left split pane */
    char  pane_layout[96];      /* [ui] panes = "s50(p,t60(p,p))": shape of the editor panes */

    /* [plugins] and [scripts] */
    bool  allow_plugin_workers;
    bool  allow_legacy_native_plugins;
    bool  allow_plugin_read;        /* workers may read selection/line/text */
    bool  scripts_allow_shell;
    bool  scripts_allow_project;    /* load <project>/scripts/user/ (.fs) */

    /* Internal */
    char  filepath[FORGE_MAX_PATH];
    time_t last_mtime;
    time_t layout_mtime;        /* layout.toml next to config.toml */
} ForgeConfig;

/* Load config from path; returns 0 on success, -1 if file missing */
int  config_load(ForgeConfig *cfg, const char *path);

/* Fill with sensible defaults */
void config_default(ForgeConfig *cfg);

/* Check if file changed and reload; returns true if reloaded */
/* layout.toml beside the config file (written by "Save Layout"). */
const char *config_layout_path(const ForgeConfig *cfg);

bool config_poll_reload(ForgeConfig *cfg);

/* Per-language settings for a language id, or NULL when not configured. */
const LangConfig *config_lang(const ForgeConfig *cfg, const char *lang_id);

/* Effective indentation for a language: width and spaces-vs-tabs. */
int  config_indent_width(const ForgeConfig *cfg, const char *lang_id);
bool config_use_spaces(const ForgeConfig *cfg, const char *lang_id);
bool config_trim_whitespace(const ForgeConfig *cfg, const char *lang_id);
bool config_final_newline(const ForgeConfig *cfg, const char *lang_id);

/* Load config from a string (used by tests). */
void config_load_string(ForgeConfig *cfg, const char *text);

/* Get the default config path: $XDG_CONFIG_HOME/forge/config.toml when
   XDG_CONFIG_HOME is absolute, else ~/.config/forge/config.toml */
const char *config_default_path(void);

#endif
