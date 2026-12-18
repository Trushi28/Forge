#include "layout.h"
#include <stdio.h>
#include <string.h>

#define MIN_SIDE_COLS 12   /* narrowest left/right panel worth drawing */
#define MIN_STACK_ROWS 3   /* smallest share for a stacked widget      */
#define MIN_ROW_COLS 16    /* smallest share for a side-by-side widget */

static Rect rect_make(int row, int col, int w, int h) {
    Rect r = {row, col, w < 0 ? 0 : w, h < 0 ? 0 : h};
    return r;
}

void layout_compute(int term_w, int term_h, const SlotSpec *slots, int slot_count,
                    LayoutActiveFn active, void *ud, Layout *out) {
    memset(out, 0, sizeof(*out));
    if (term_w < 0) term_w = 0;
    if (term_h < 0) term_h = 0;
    Rect rem = rect_make(1, 1, term_w, term_h);

    for (int s = 0; s < slot_count && s < LAYOUT_MAX_SLOTS; s++) {
        const SlotSpec *sp = &slots[s];
        if (!sp->visible) continue;

        /* Which widgets in this slot have something to show? */
        int ids[LAYOUT_SLOT_WIDGETS];
        int n = 0, pref_max = 0;
        bool all_fixed = true;
        for (int w = 0; w < sp->widget_count && w < LAYOUT_SLOT_WIDGETS; w++) {
            int pref = 0;
            if (active && !active(sp->widgets[w], sp->side, &pref, ud)) continue;
            ids[n++] = w;
            if (pref >= 0) all_fixed = false;
            if (pref < 0) pref = -pref;
            if (pref > pref_max) pref_max = pref;
        }
        if (n == 0) continue;

        bool horizontal = sp->side == DOCK_TOP || sp->side == DOCK_BOTTOM;
        int thick = sp->size > 0 ? sp->size : pref_max;
        /* Fixed-size widgets (tab bar, timeline) never stretch. */
        if (all_fixed && pref_max > 0 && thick > pref_max) thick = pref_max;
        if (thick <= 0) thick = horizontal ? 8 : 30;
        int room = horizontal ? rem.h - LAYOUT_MIN_H : rem.w - LAYOUT_MIN_W - 1;
        if (thick > room) thick = room;
        if (thick < (horizontal ? 1 : MIN_SIDE_COLS)) continue;

        Rect slot;
        switch (sp->side) {
        case DOCK_TOP:
            slot = rect_make(rem.row, rem.col, rem.w, thick);
            rem.row += thick; rem.h -= thick;
            break;
        case DOCK_BOTTOM:
            slot = rect_make(rem.row + rem.h - thick, rem.col, rem.w, thick);
            rem.h -= thick;
            break;
        case DOCK_LEFT:
            slot = rect_make(rem.row, rem.col, thick, rem.h);
            rem.col += thick; rem.w -= thick;
            break;
        default:
            slot = rect_make(rem.row, rem.col + rem.w - thick, thick, rem.h);
            rem.w -= thick;
            break;
        }

        /* Share the slot's length between its widgets; drop the ones that
           would get too small. */
        int length = horizontal ? slot.w : slot.h;
        int min_share = horizontal ? MIN_ROW_COLS : MIN_STACK_ROWS;
        while (n > 1 && length / n < min_share) n--;
        if (length < 1) continue;
        int pos = 0;
        for (int k = 0; k < n && out->count < LAYOUT_MAX_PLACED; k++) {
            int share = length / n + (k < length % n ? 1 : 0);
            PlacedWidget *pw = &out->placed[out->count++];
            snprintf(pw->id, sizeof(pw->id), "%s", sp->widgets[ids[k]]);
            pw->slot = s;
            pw->side = sp->side;
            pw->rect = horizontal ? rect_make(slot.row, slot.col + pos, share, slot.h)
                                  : rect_make(slot.row + pos, slot.col, slot.w, share);
            pos += share;
        }
    }
    out->content = rem;
}

const PlacedWidget *layout_find(const Layout *l, const char *id) {
    for (int i = 0; i < l->count; i++)
        if (strcmp(l->placed[i].id, id) == 0) return &l->placed[i];
    return NULL;
}

bool layout_parse_side(const char *s, Dock *out) {
    if (!s) return false;
    if (!strcmp(s, "left") || !strcmp(s, "sidebar")) *out = DOCK_LEFT;
    else if (!strcmp(s, "right") || !strcmp(s, "right_panel")) *out = DOCK_RIGHT;
    else if (!strcmp(s, "top") || !strcmp(s, "topbar")) *out = DOCK_TOP;
    else if (!strcmp(s, "bottom") || !strcmp(s, "bottombar") || !strcmp(s, "panel")) *out = DOCK_BOTTOM;
    else return false;
    return true;
}

const char *layout_side_name(Dock d) {
    switch (d) {
    case DOCK_TOP: return "top";
    case DOCK_BOTTOM: return "bottom";
    case DOCK_LEFT: return "left";
    default: return "right";
    }
}

int layout_slot_index(const SlotSpec *slots, int count, const char *name) {
    for (int i = 0; i < count; i++)
        if (strcmp(slots[i].name, name) == 0) return i;
    return -1;
}

int layout_slot_of(const SlotSpec *slots, int count, const char *id) {
    for (int i = 0; i < count; i++)
        for (int w = 0; w < slots[i].widget_count; w++)
            if (strcmp(slots[i].widgets[w], id) == 0) return i;
    return -1;
}

static void slot_remove(SlotSpec *sp, const char *id) {
    for (int w = 0; w < sp->widget_count; w++) {
        if (strcmp(sp->widgets[w], id) != 0) continue;
        memmove(&sp->widgets[w], &sp->widgets[w + 1],
                (size_t)(sp->widget_count - w - 1) * sizeof(sp->widgets[0]));
        sp->widget_count--;
        return;
    }
}

bool layout_move_widget(SlotSpec *slots, int *count, const char *id, Dock side) {
    int target = -1;
    for (int i = 0; i < *count; i++)
        if (slots[i].side == side) { target = i; break; }
    if (target < 0) {
        if (*count >= LAYOUT_MAX_SLOTS) return false;
        target = (*count)++;
        memset(&slots[target], 0, sizeof(slots[target]));
        snprintf(slots[target].name, sizeof(slots[target].name), "%s", layout_side_name(side));
        slots[target].side = side;
        slots[target].visible = true;
    }
    if (layout_slot_of(&slots[target], 1, id) == 0) return true; /* already there */
    if (slots[target].widget_count >= LAYOUT_SLOT_WIDGETS) return false;
    for (int i = 0; i < *count; i++) slot_remove(&slots[i], id);
    SlotSpec *t = &slots[target];
    snprintf(t->widgets[t->widget_count++], LAYOUT_ID_LEN, "%s", id);
    t->visible = true;
    return true;
}

static void add_slot(SlotSpec *slots, int *n, const char *name, Dock side, int size,
                     const char *const *widgets) {
    SlotSpec *sp = &slots[(*n)++];
    memset(sp, 0, sizeof(*sp));
    snprintf(sp->name, sizeof(sp->name), "%s", name);
    sp->side = side;
    sp->size = size;
    sp->visible = true;
    for (int i = 0; widgets[i] && i < LAYOUT_SLOT_WIDGETS; i++)
        snprintf(sp->widgets[sp->widget_count++], LAYOUT_ID_LEN, "%s", widgets[i]);
}

int layout_preset(const char *name, SlotSpec *slots) {
    int n = 0;
    static const char *const tabs[] = {"tabs", NULL};
    static const char *const left[] = {"explorer", "outline", NULL};
    static const char *const right[] = {"guild", "undo_history", "plugin", NULL};
    static const char *const bottom[] = {"results", "references", "diagnostics",
                                         "timeline", NULL};
    if (!name || !strcmp(name, "default")) {
        /* Panels appear when they have content or are toggled on. */
        add_slot(slots, &n, "top", DOCK_TOP, 1, tabs);
        add_slot(slots, &n, "left", DOCK_LEFT, 30, left);
        add_slot(slots, &n, "right", DOCK_RIGHT, 36, right);
        add_slot(slots, &n, "bottom", DOCK_BOTTOM, 10, bottom);
        return n;
    }
    if (!strcmp(name, "minimal")) {
        /* Only transient panels, at the bottom; no tab bar. */
        static const char *const transient[] = {"results", "references", "diagnostics", NULL};
        add_slot(slots, &n, "bottom", DOCK_BOTTOM, 8, transient);
        return n;
    }
    if (!strcmp(name, "ide")) {
        /* Sidebar spans the full height, tool panels under the editor. */
        static const char *const ide_left[] = {"explorer", "outline", NULL};
        static const char *const ide_right[] = {"guild", "undo_history", "timeline", "plugin", NULL};
        add_slot(slots, &n, "left", DOCK_LEFT, 32, ide_left);
        add_slot(slots, &n, "top", DOCK_TOP, 1, tabs);
        add_slot(slots, &n, "right", DOCK_RIGHT, 34, ide_right);
        static const char *const ide_bottom[] = {"results", "references", "diagnostics", NULL};
        add_slot(slots, &n, "bottom", DOCK_BOTTOM, 12, ide_bottom);
        return n;
    }
    return -1;
}

int layout_to_toml(const SlotSpec *slots, int count, char *out, int cap) {
    int len = 0;
#define EMIT(...) do { \
        int _n = snprintf(out + (len < cap ? len : cap), \
                          (size_t)(len < cap ? cap - len : 0), __VA_ARGS__); \
        if (_n > 0) len += _n; } while (0)
    if (cap > 0) out[0] = '\0';
    EMIT("# Forge layout (written by \"Save Layout\"). Loaded after config.toml.\n");
    for (int i = 0; i < count; i++) {
        const SlotSpec *sp = &slots[i];
        EMIT("\n[ui.slots.%s]\nside = \"%s\"\nsize = %d\nvisible = %s\nwidgets = [",
             sp->name, layout_side_name(sp->side), sp->size, sp->visible ? "true" : "false");
        for (int w = 0; w < sp->widget_count; w++)
            EMIT("%s\"%s\"", w ? ", " : "", sp->widgets[w]);
        EMIT("]\n");
    }
#undef EMIT
    return len;
}
