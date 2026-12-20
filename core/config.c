#include "config.h"
#include "compat.h"
#include "input.h"
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>
#include <pwd.h>

/* ══════════════════════════════════════════════════════════════
   Defaults
   ══════════════════════════════════════════════════════════════ */

void config_default(ForgeConfig *cfg) {
    memset(cfg, 0, sizeof(*cfg));
    cfg->leader_timeout = 1000;

    /* [editor] */
    cfg->tab_width        = 4;
    cfg->use_spaces        = true;
    cfg->show_line_numbers = true;
    cfg->mouse_enabled     = true;
    cfg->modal_ignored     = false;
    cfg->scrolloff         = 8;
    strncpy(cfg->theme_name, "catppuccin", sizeof(cfg->theme_name) - 1);

    /* [lsp] */
    cfg->lsp_auto_detect  = true;
    cfg->lsp_show_hints   = true;
    cfg->lsp_completion   = true;
    cfg->lsp_diagnostics  = true;

    /* [git] */
    cfg->git_show_gutter  = true;
    cfg->git_show_blame   = false;
    cfg->git_timeline     = true;

    /* [guild] */
    strncpy(cfg->guild_handle, "anon", sizeof(cfg->guild_handle) - 1);
    strncpy(cfg->guild_name,   "",     sizeof(cfg->guild_name) - 1);
    strncpy(cfg->guild_color,  "cyan", sizeof(cfg->guild_color) - 1);
    cfg->guild_announce_lan = true;
    cfg->guild_away_after = 600;

    /* [lang.c] */
    /* Formatters the editor offered before [lang.*] became generic. */
    cfg->lang_count = 0;
    static const struct { const char *name, *fmt; } default_formatters[] = {
        {"c", "clang-format -i $FILE"}, {"cpp", "clang-format -i $FILE"},
        {"python", "black -q $FILE"}, {"rust", "rustfmt $FILE"},
        {"go", "gofmt -w $FILE"},
    };
    for (size_t i = 0; i < sizeof(default_formatters) / sizeof(default_formatters[0]); i++) {
        LangConfig *lc = &cfg->langs[cfg->lang_count++];
        snprintf(lc->name, sizeof(lc->name), "%s", default_formatters[i].name);
        lc->use_spaces = -1;
        lc->trim_trailing_whitespace = -1;
        lc->final_newline = -1;
        snprintf(lc->formatter, sizeof(lc->formatter), "%s", default_formatters[i].fmt);
    }
    cfg->trim_trailing_whitespace = false;
    cfg->final_newline = false;
    cfg->soft_wrap = false;
    cfg->restore_session = true;

    cfg->gutter_widget_count = 3;
    strcpy(cfg->gutter_widgets[0], "line_numbers");
    strcpy(cfg->gutter_widgets[1], "git_diff_gutter");
    strcpy(cfg->gutter_widgets[2], "diagnostics_gutter");

    cfg->statusbar_widget_count = 8;
    strcpy(cfg->statusbar_widgets[0], "mode_indicator");
    strcpy(cfg->statusbar_widgets[1], "filename");
    strcpy(cfg->statusbar_widgets[2], "git_branch");
    strcpy(cfg->statusbar_widgets[3], "lsp_status");
    strcpy(cfg->statusbar_widgets[4], "cursor_pos");
    strcpy(cfg->statusbar_widgets[5], "theme");
    strcpy(cfg->statusbar_widgets[6], "encoding");
    strcpy(cfg->statusbar_widgets[7], "line_count");

    cfg->slot_count = layout_preset("default", cfg->slots);
    snprintf(cfg->layout_name, sizeof(cfg->layout_name), "default");
    cfg->always_show_tabs = false;
    cfg->split_ratio = 50;
}

/* ══════════════════════════════════════════════════════════════
   TOML subset parser

   Supports:
     [section]
     [section.subsection]
     key = "string"
     key = 123
     key = true / false
     # comments
   ══════════════════════════════════════════════════════════════ */

static void trim(char *s) {
    /* Trim trailing whitespace/newline */
    size_t len = strlen(s);
    while (len > 0 && (s[len - 1] == '\n' || s[len - 1] == '\r' ||
                       s[len - 1] == ' '  || s[len - 1] == '\t'))
        s[--len] = '\0';

    /* Trim leading whitespace */
    char *start = s;
    while (*start == ' ' || *start == '\t') start++;
    if (start != s)
        memmove(s, start, strlen(start) + 1);
}

static void strip_quotes(char *val) {
    size_t len = strlen(val);
    if (len >= 2 && val[0] == '"' && val[len - 1] == '"') {
        memmove(val, val + 1, len - 2);
        val[len - 2] = '\0';
    }
}

static void set_string(char *dst, size_t dstsz, const char *src) {
    size_t slen = strlen(src);
    size_t copy = slen < dstsz - 1 ? slen : dstsz - 1;
    memcpy(dst, src, copy);
    dst[copy] = '\0';
}

static bool parse_bool(const char *val) {
    return (strcmp(val, "true") == 0 || strcmp(val, "1") == 0 ||
            strcmp(val, "yes") == 0);
}

static int parse_string_array(const char *val, char out[][64], int max_sz) {
    int count = 0;
    const char *p = val;
    while (*p && count < max_sz) {
        while (*p && *p != '"' && *p != '\'') p++;
        if (!*p) break;
        char quote = *p;
        p++;
        int len = 0;
        while (*p && *p != quote && len < 63) {
            out[count][len++] = *p++;
        }
        out[count][len] = '\0';
        count++;
        if (*p == quote) p++;
    }
    return count;
}

static LangConfig *lang_slot(ForgeConfig *cfg, const char *name) {
    for (int i = 0; i < cfg->lang_count; i++)
        if (strcmp(cfg->langs[i].name, name) == 0) return &cfg->langs[i];
    if (cfg->lang_count >= FORGE_MAX_LANGS || strlen(name) >= sizeof(cfg->langs[0].name))
        return NULL;
    LangConfig *lc = &cfg->langs[cfg->lang_count++];
    memset(lc, 0, sizeof(*lc));
    snprintf(lc->name, sizeof(lc->name), "%s", name);
    lc->use_spaces = -1;
    lc->trim_trailing_whitespace = -1;
    lc->final_newline = -1;
    return lc;
}

const LangConfig *config_lang(const ForgeConfig *cfg, const char *lang_id) {
    if (!cfg || !lang_id) return NULL;
    for (int i = 0; i < cfg->lang_count; i++)
        if (strcmp(cfg->langs[i].name, lang_id) == 0) return &cfg->langs[i];
    return NULL;
}

int config_indent_width(const ForgeConfig *cfg, const char *lang_id) {
    const LangConfig *lc = config_lang(cfg, lang_id);
    int w = lc && lc->indent > 0 ? lc->indent : cfg->tab_width;
    return w >= 1 && w <= 16 ? w : 4;
}

bool config_use_spaces(const ForgeConfig *cfg, const char *lang_id) {
    if (lang_id && strcmp(lang_id, "make") == 0) return false; /* recipes need tabs */
    const LangConfig *lc = config_lang(cfg, lang_id);
    if (lc && lc->use_spaces >= 0) return lc->use_spaces == 1;
    return cfg->use_spaces;
}

bool config_trim_whitespace(const ForgeConfig *cfg, const char *lang_id) {
    const LangConfig *lc = config_lang(cfg, lang_id);
    if (lc && lc->trim_trailing_whitespace >= 0) return lc->trim_trailing_whitespace == 1;
    return cfg->trim_trailing_whitespace;
}

bool config_final_newline(const ForgeConfig *cfg, const char *lang_id) {
    const LangConfig *lc = config_lang(cfg, lang_id);
    if (lc && lc->final_newline >= 0) return lc->final_newline == 1;
    return cfg->final_newline;
}

/* Old configs used these slot names and widget ids. */
static const char *canonical_slot(const char *name, bool *legacy) {
    *legacy = true;
    if (!strcmp(name, "topbar")) return "top";
    if (!strcmp(name, "bottombar")) return "bottom";
    if (!strcmp(name, "right_panel")) return "right";
    if (!strcmp(name, "sidebar")) return "left";
    *legacy = false;
    return name;
}

static const char *canonical_widget(const char *id) {
    if (!strcmp(id, "git_timeline")) return "timeline";
    if (!strcmp(id, "guild_panel")) return "guild";
    if (!strcmp(id, "tab_bar")) return "tabs";
    return id;
}

static SlotSpec *slot_for(ForgeConfig *cfg, const char *name) {
    int i = layout_slot_index(cfg->slots, cfg->slot_count, name);
    if (i >= 0) return &cfg->slots[i];
    if (cfg->slot_count >= LAYOUT_MAX_SLOTS || strlen(name) >= LAYOUT_ID_LEN) return NULL;
    SlotSpec *sp = &cfg->slots[cfg->slot_count++];
    memset(sp, 0, sizeof(*sp));
    set_string(sp->name, sizeof(sp->name), name);
    if (!layout_parse_side(name, &sp->side)) sp->side = DOCK_BOTTOM;
    sp->visible = true;
    return sp;
}

static void apply_slot_setting(ForgeConfig *cfg, const char *raw_name,
                               const char *key, const char *val) {
    /* gutter and statusbar are fields inside each editor pane */
    if (!strcmp(raw_name, "gutter")) {
        if (!strcmp(key, "widgets"))
            cfg->gutter_widget_count = parse_string_array(val, cfg->gutter_widgets, 8);
        return;
    }
    if (!strcmp(raw_name, "statusbar")) {
        if (!strcmp(key, "widgets"))
            cfg->statusbar_widget_count = parse_string_array(val, cfg->statusbar_widgets, STATUSBAR_MAX_FIELDS);
        return;
    }
    bool legacy = false;
    const char *name = canonical_slot(raw_name, &legacy);
    SlotSpec *sp = slot_for(cfg, name);
    if (!sp) return;
    if (!strcmp(key, "side")) {
        Dock d;
        if (layout_parse_side(val, &d)) sp->side = d;
    } else if (!strcmp(key, "size") || !strcmp(key, "width") || !strcmp(key, "height")) {
        int v = atoi(val);
        if (v >= 0 && v <= 500) sp->size = v;
    } else if (!strcmp(key, "visible")) {
        sp->visible = parse_bool(val);
    } else if (!strcmp(key, "widgets")) {
        char ids[LAYOUT_SLOT_WIDGETS][64];
        int n = parse_string_array(val, ids, LAYOUT_SLOT_WIDGETS);
        if (!legacy) sp->widget_count = 0;
        for (int i = 0; i < n; i++) {
            const char *id = canonical_widget(ids[i]);
            if (strlen(id) >= LAYOUT_ID_LEN) continue;
            /* A widget lives in one slot: take it out of the others. */
            for (int s = 0; s < cfg->slot_count; s++) {
                SlotSpec *o = &cfg->slots[s];
                for (int w = 0; w < o->widget_count; w++) {
                    if (strcmp(o->widgets[w], id) != 0) continue;
                    if (o == sp && legacy) goto next_id; /* keep, no duplicate */
                    memmove(&o->widgets[w], &o->widgets[w + 1],
                            (size_t)(o->widget_count - w - 1) * sizeof(o->widgets[0]));
                    o->widget_count--;
                    break;
                }
            }
            if (sp->widget_count < LAYOUT_SLOT_WIDGETS)
                set_string(sp->widgets[sp->widget_count++], LAYOUT_ID_LEN, id);
        next_id:;
        }
    }
}

/* [keys]  "Alt+M" = "Command Title"   ("none" frees a built-in key). */
static void add_keybinding(ForgeConfig *cfg, const char *raw_key, const char *command) {
    char name[64];
    size_t n = 0;
    const char *p = raw_key;
    if (*p == '"') p++;
    for (; *p && n + 1 < sizeof(name); p++) {
        if (*p == '"' && !p[1]) break;
        if (*p == '\\' && p[1]) p++;
        name[n++] = *p;
    }
    name[n] = '\0';
    char err[160];
    if (!strcasecmp(name, "leader_timeout")) {
        int ms = atoi(command);
        if (ms >= 200 && ms <= 10000) cfg->leader_timeout = ms;
        else if (!cfg->load_warning[0])
            snprintf(cfg->load_warning, sizeof(cfg->load_warning),
                     "[keys] leader_timeout: use 200 to 10000 (milliseconds)");
        return;
    }
    if (!strcasecmp(name, "leader")) {
        int lk = input_parse_key_name(command, err, sizeof(err));
        if (lk) cfg->leader_key = lk;
        else if (!cfg->load_warning[0])
            snprintf(cfg->load_warning, sizeof(cfg->load_warning), "[keys] leader: %s", err);
        return;
    }
    if (!strncasecmp(name, "leader+", 7)) {
        /* After the leader any key counts, plain letters included. */
        const char *rest = name + 7;
        int ck = 0;
        if (rest[0] && !rest[1] && (unsigned char)rest[0] >= 33 && (unsigned char)rest[0] <= 126)
            ck = (unsigned char)rest[0];
        else
            ck = input_parse_key_name(rest, err, sizeof(err));
        if (!ck) {
            if (!cfg->load_warning[0])
                snprintf(cfg->load_warning, sizeof(cfg->load_warning), "[keys] %s", err);
            return;
        }
        int ls = -1;
        for (int i = 0; i < cfg->leader_count; i++)
            if (cfg->leader_keys[i].key == ck) ls = i;
        if (ls < 0) {
            if (cfg->leader_count >= FORGE_MAX_KEYBINDS) return;
            ls = cfg->leader_count++;
        }
        cfg->leader_keys[ls].key = ck;
        set_string(cfg->leader_keys[ls].name, sizeof(cfg->leader_keys[ls].name), name);
        set_string(cfg->leader_keys[ls].command, sizeof(cfg->leader_keys[ls].command), command);
        return;
    }
    int key = input_parse_key_name(name, err, sizeof(err));
    if (!key) {
        if (!cfg->load_warning[0])
            snprintf(cfg->load_warning, sizeof(cfg->load_warning), "[keys] %s", err);
        return;
    }
    int slot = -1;
    for (int i = 0; i < cfg->key_count; i++)
        if (cfg->keys[i].key == key) slot = i;
    if (slot < 0) {
        if (cfg->key_count >= FORGE_MAX_KEYBINDS) {
            if (!cfg->load_warning[0])
                snprintf(cfg->load_warning, sizeof(cfg->load_warning),
                         "[keys] at most %d bindings", FORGE_MAX_KEYBINDS);
            return;
        }
        slot = cfg->key_count++;
    }
    cfg->keys[slot].key = key;
    set_string(cfg->keys[slot].name, sizeof(cfg->keys[slot].name), name);
    set_string(cfg->keys[slot].command, sizeof(cfg->keys[slot].command), command);
}

static void apply_setting(ForgeConfig *cfg, const char *section,
                           const char *key, char *val) {
    strip_quotes(val);
    trim(val);

    if (strcmp(section, "keys") == 0) {
        add_keybinding(cfg, key, val);
        return;
    }

    /* [ui] */
    if (strcmp(section, "ui") == 0) {
        if (strcmp(key, "panes") == 0) {
            set_string(cfg->pane_layout, sizeof(cfg->pane_layout), val);
        } else if (strcmp(key, "restore_session") == 0) {
            cfg->restore_session = parse_bool(val);
        } else if (strcmp(key, "layout") == 0) {
            SlotSpec tmp[LAYOUT_MAX_SLOTS];
            int n = layout_preset(val, tmp);
            if (n >= 0) {
                memcpy(cfg->slots, tmp, sizeof(tmp));
                cfg->slot_count = n;
                set_string(cfg->layout_name, sizeof(cfg->layout_name), val);
            }
        } else if (strcmp(key, "tabs") == 0) {
            cfg->always_show_tabs = strcmp(val, "always") == 0 || parse_bool(val);
        } else if (strcmp(key, "split_ratio") == 0) {
            int ratio = atoi(val);
            if (ratio < 25) ratio = 25;
            if (ratio > 75) ratio = 75;
            cfg->split_ratio = ratio;
        }
    }
    /* [editor] */
    else if (strcmp(section, "editor") == 0) {
        if (strcmp(key, "tab_width") == 0)
            cfg->tab_width = atoi(val);
        else if (strcmp(key, "use_spaces") == 0)
            cfg->use_spaces = parse_bool(val);
        else if (strcmp(key, "line_numbers") == 0)
            cfg->show_line_numbers = parse_bool(val);
        else if (strcmp(key, "mouse") == 0)
            cfg->mouse_enabled = parse_bool(val);
        else if (strcmp(key, "modal") == 0) {
            /* Vim-style modal editing was removed; key bindings are in [keys]. */
            if (parse_bool(val)) cfg->modal_ignored = true;
        }
        else if (strcmp(key, "scrolloff") == 0)
            cfg->scrolloff = atoi(val);
        else if (strcmp(key, "theme") == 0)
            set_string(cfg->theme_name, sizeof(cfg->theme_name), val);
        else if (strcmp(key, "trim_trailing_whitespace") == 0)
            cfg->trim_trailing_whitespace = parse_bool(val);
        else if (strcmp(key, "final_newline") == 0)
            cfg->final_newline = parse_bool(val);
        else if (strcmp(key, "wrap") == 0)
            cfg->soft_wrap = parse_bool(val);
    }
    /* [lsp] */
    else if (strcmp(section, "lsp") == 0) {
        if (strcmp(key, "auto_detect") == 0)
            cfg->lsp_auto_detect = parse_bool(val);
        else if (strcmp(key, "show_hints") == 0)
            cfg->lsp_show_hints = parse_bool(val);
        else if (strcmp(key, "completion") == 0)
            cfg->lsp_completion = parse_bool(val);
        else if (strcmp(key, "diagnostics") == 0)
            cfg->lsp_diagnostics = parse_bool(val);
    }
    /* [git] */
    else if (strcmp(section, "git") == 0) {
        if (strcmp(key, "show_gutter") == 0)
            cfg->git_show_gutter = parse_bool(val);
        else if (strcmp(key, "show_blame") == 0)
            cfg->git_show_blame = parse_bool(val);
        else if (strcmp(key, "timeline") == 0)
            cfg->git_timeline = parse_bool(val);
    }
    /* [guild] */
    else if (strcmp(section, "guild") == 0) {
        if (strcmp(key, "handle") == 0)
            set_string(cfg->guild_handle, sizeof(cfg->guild_handle), val);
        else if (strcmp(key, "name") == 0)
            set_string(cfg->guild_name, sizeof(cfg->guild_name), val);
        else if (strcmp(key, "color") == 0)
            set_string(cfg->guild_color, sizeof(cfg->guild_color), val);
        else if (strcmp(key, "announce_lan") == 0)
            cfg->guild_announce_lan = parse_bool(val);
        else if (strcmp(key, "away_after") == 0) {
            int secs = atoi(val);
            if (secs >= 0 && secs <= 7 * 24 * 3600) cfg->guild_away_after = secs;
        }
    }
    else if (strcmp(section, "plugins") == 0) {
        if (strcmp(key, "allow_workers") == 0)
            cfg->allow_plugin_workers = parse_bool(val);
        else if (strcmp(key, "allow_legacy_native") == 0)
            cfg->allow_legacy_native_plugins = parse_bool(val);
        else if (strcmp(key, "allow_read") == 0)
            cfg->allow_plugin_read = parse_bool(val);
    }
    else if (strcmp(section, "scripts") == 0) {
        if (strcmp(key, "allow_shell") == 0)
            cfg->scripts_allow_shell = parse_bool(val);
        else if (strcmp(key, "allow_project") == 0)
            cfg->scripts_allow_project = parse_bool(val);
    }
    /* [hooks] */
    else if (strcmp(section, "hooks") == 0) {
        if (strcmp(key, "on_save") == 0)
            set_string(cfg->hook_on_save, sizeof(cfg->hook_on_save), val);
        else if (strcmp(key, "on_open") == 0)
            set_string(cfg->hook_on_open, sizeof(cfg->hook_on_open), val);
        else if (strcmp(key, "on_close") == 0)
            set_string(cfg->hook_on_close, sizeof(cfg->hook_on_close), val);
        else if (strcmp(key, "on_git_commit") == 0)
            set_string(cfg->hook_on_git_commit, sizeof(cfg->hook_on_git_commit), val);
    }
    /* [lang.<id>] — any language id from lang.c */
    else if (strncmp(section, "lang.", 5) == 0 && section[5]) {
        LangConfig *lc = lang_slot(cfg, section + 5);
        if (!lc) return;
        if (strcmp(key, "indent") == 0) {
            int n = atoi(val);
            lc->indent = n >= 1 && n <= 16 ? n : 0;
        } else if (strcmp(key, "use_spaces") == 0)
            lc->use_spaces = parse_bool(val) ? 1 : 0;
        else if (strcmp(key, "formatter") == 0)
            set_string(lc->formatter, sizeof(lc->formatter), val);
        else if (strcmp(key, "lsp") == 0)
            set_string(lc->lsp, sizeof(lc->lsp), val);
        else if (strcmp(key, "trim_trailing_whitespace") == 0)
            lc->trim_trailing_whitespace = parse_bool(val) ? 1 : 0;
        else if (strcmp(key, "final_newline") == 0)
            lc->final_newline = parse_bool(val) ? 1 : 0;
    }
    /* [ui.slots.gutter] */
    else if (strcmp(section, "ui.slots.gutter") == 0) {
        if (strcmp(key, "widgets") == 0)
            cfg->gutter_widget_count = parse_string_array(val, cfg->gutter_widgets, 8);
    }
    /* [ui.slots.statusbar] */
    else if (strcmp(section, "ui.slots.statusbar") == 0) {
        if (strcmp(key, "widgets") == 0)
            cfg->statusbar_widget_count = parse_string_array(val, cfg->statusbar_widgets, STATUSBAR_MAX_FIELDS);
    }
    /* [ui.slots.<name>]: a dock slot (see layout.h) */
    else if (strncmp(section, "ui.slots.", 9) == 0 && section[9]) {
        apply_slot_setting(cfg, section + 9, key, val);
    }
}

/* ══════════════════════════════════════════════════════════════
   Load
   ══════════════════════════════════════════════════════════════ */

/* Remove a trailing "# comment" that is not inside a quoted string. */
static void strip_inline_comment(char *s) {
    char quote = 0;
    for (char *p = s; *p; p++) {
        if (quote) {
            if (*p == '\\' && p[1]) { p++; continue; }
            if (*p == quote) quote = 0;
        } else if (*p == '"' || *p == '\'') {
            quote = *p;
        } else if (*p == '#') {
            *p = '\0';
            return;
        }
    }
}

static void parse_config_line(ForgeConfig *cfg, char *section, size_t section_sz,
                              char *line) {
    trim(line);
    /* Skip empty lines and comments */
    if (line[0] == '\0' || line[0] == '#') return;

    /* Section header: [section] or [section.subsection] */
    if (line[0] == '[') {
        char *end = strchr(line, ']');
        if (end) {
            *end = '\0';
            set_string(section, section_sz, line + 1);
            trim(section);
        }
        return;
    }

    strip_inline_comment(line);
    /* Key = value */
    char *eq = NULL;
    if (line[0] == '"') {            /* quoted key: "Alt+=" = "..." */
        char *q = line + 1;
        while (*q && *q != '"') q += (*q == '\\' && q[1]) ? 2 : 1;
        if (*q == '"') eq = strchr(q, '=');
    } else {
        eq = strchr(line, '=');
    }
    if (!eq) return;

    *eq = '\0';
    char *key = line;
    char *val = eq + 1;
    trim(key);
    trim(val);

    if (key[0] && val[0])
        apply_setting(cfg, section, key, val);
}

void config_load_string(ForgeConfig *cfg, const char *text) {
    char section[128] = "";
    char line[1024];
    const char *p = text;
    while (p && *p) {
        const char *nl = strchr(p, '\n');
        size_t n = nl ? (size_t)(nl - p) : strlen(p);
        if (n >= sizeof(line)) n = sizeof(line) - 1;
        memcpy(line, p, n);
        line[n] = '\0';
        parse_config_line(cfg, section, sizeof(section), line);
        p = nl ? nl + 1 : NULL;
    }
}

const char *config_layout_path(const ForgeConfig *cfg) {
    static char path[FORGE_MAX_PATH];
    const char *base = cfg->filepath[0] ? cfg->filepath : config_default_path();
    const char *slash = strrchr(base, '/');
    if (!slash) snprintf(path, sizeof(path), "layout.toml");
    else snprintf(path, sizeof(path), "%.*s/layout.toml", (int)(slash - base), base);
    return path;
}

static void load_layout_file(ForgeConfig *cfg) {
    const char *lp = config_layout_path(cfg);
    struct stat st;
    cfg->layout_mtime = stat(lp, &st) == 0 ? st.st_mtime : 0;
    FILE *f = fopen(lp, "r");
    if (!f) return;
    /* A saved layout replaces the slots entirely. */
    cfg->slot_count = 0;
    char section[128] = "";
    char line[1024];
    while (fgets(line, sizeof(line), f))
        parse_config_line(cfg, section, sizeof(section), line);
    fclose(f);
}

int config_load(ForgeConfig *cfg, const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) {
        set_string(cfg->filepath, sizeof(cfg->filepath), path);
        load_layout_file(cfg);
        return -1;
    }

    /* Record path and mtime for live-reload polling */
    set_string(cfg->filepath, sizeof(cfg->filepath), path);
    struct stat st;
    if (stat(path, &st) == 0)
        cfg->last_mtime = st.st_mtime;

    char section[128] = "";
    char line[1024];
    while (fgets(line, sizeof(line), f))
        parse_config_line(cfg, section, sizeof(section), line);

    fclose(f);
    load_layout_file(cfg);
    return 0;
}

/* ══════════════════════════════════════════════════════════════
   Live-reload polling
   ══════════════════════════════════════════════════════════════ */

bool config_poll_reload(ForgeConfig *cfg) {
    if (cfg->filepath[0] == '\0') return false;

    struct stat st, lst;
    time_t layout_now = stat(config_layout_path(cfg), &lst) == 0 ? lst.st_mtime : 0;
    if (stat(cfg->filepath, &st) != 0) st.st_mtime = cfg->last_mtime;
    if (st.st_mtime == cfg->last_mtime && layout_now == cfg->layout_mtime) return false;

    /* File changed — reload.
       Save filepath/mtime first: config_default() zeros the struct. */
    char saved_path[FORGE_MAX_PATH];
    memcpy(saved_path, cfg->filepath, sizeof(saved_path));
    time_t saved_mtime = st.st_mtime;

    config_default(cfg);
    config_load(cfg, saved_path);
    cfg->last_mtime = saved_mtime;
    return true;
}

/* ══════════════════════════════════════════════════════════════
   Default path
   ══════════════════════════════════════════════════════════════ */

const char *config_default_path(void) {
    static char path[FORGE_MAX_PATH];
    /* Same rule as the profile, plugins and forge-net: an absolute
       $XDG_CONFIG_HOME wins, otherwise ~/.config. */
    const char *xdg = getenv("XDG_CONFIG_HOME");
    /* On Windows win_env_defaults() points it at %APPDATA% (C:/...). */
    if (xdg && forge_path_is_abs(xdg)) {
        snprintf(path, sizeof(path), "%s/forge/config.toml", xdg);
        return path;
    }
    const char *home = getenv("HOME");
    if (!home) {
        struct passwd *pw = getpwuid(getuid());
        home = pw ? pw->pw_dir : "/tmp";
    }
    snprintf(path, sizeof(path), "%s/.config/forge/config.toml", home);
    return path;
}
