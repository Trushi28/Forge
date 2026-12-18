#ifndef FORGE_LAYOUT_H
#define FORGE_LAYOUT_H

/* Dock layout: splits the terminal into panel slots around the editor.

   Slots are carved from the remaining area in the order they are listed:
   a top/bottom slot takes rows across the remaining width, a left/right
   slot takes columns across the remaining height. Widgets in a left/right
   slot are stacked vertically; widgets in a top/bottom slot sit side by
   side. The editor always keeps at least LAYOUT_MIN_W x LAYOUT_MIN_H; a
   slot or widget that does not fit is left out (not drawn, no keys). */

#include <stdbool.h>

#define LAYOUT_MAX_SLOTS      8
#define LAYOUT_SLOT_WIDGETS   8
#define LAYOUT_ID_LEN         32
#define LAYOUT_MAX_PLACED     (LAYOUT_MAX_SLOTS * LAYOUT_SLOT_WIDGETS)
#define LAYOUT_MIN_W          20   /* editor columns              */
#define LAYOUT_MIN_H          4    /* editor rows incl. status bar */

typedef enum { DOCK_TOP = 0, DOCK_BOTTOM, DOCK_LEFT, DOCK_RIGHT } Dock;

typedef struct {
    int row, col;   /* 1-based top-left */
    int w, h;
} Rect;

typedef struct {
    char name[LAYOUT_ID_LEN];
    Dock side;
    int  size;      /* rows (top/bottom) or columns (left/right); 0 = widgets' preferred */
    bool visible;
    char widgets[LAYOUT_SLOT_WIDGETS][LAYOUT_ID_LEN];
    int  widget_count;
} SlotSpec;

typedef struct {
    char id[LAYOUT_ID_LEN];
    int  slot;      /* index into the SlotSpec array */
    Dock side;
    Rect rect;
} PlacedWidget;

typedef struct {
    Rect content;
    PlacedWidget placed[LAYOUT_MAX_PLACED];
    int  count;
} Layout;

/* Asks whether widget `id` has something to show; *pref receives its
   preferred thickness (rows for top/bottom, columns for left/right). A
   negative value means exactly -pref: a slot holding only such widgets is
   never made thicker than they need, whatever its configured size. */
typedef bool (*LayoutActiveFn)(const char *id, Dock side, int *pref, void *ud);

void layout_compute(int term_w, int term_h, const SlotSpec *slots, int slot_count,
                    LayoutActiveFn active, void *ud, Layout *out);

/* The placed widget with this id, or NULL. */
const PlacedWidget *layout_find(const Layout *l, const char *id);

/* "left" / "right" / "top" / "bottom" (also topbar, bottombar, sidebar,
   right_panel). Returns false for anything else. */
bool layout_parse_side(const char *s, Dock *out);
const char *layout_side_name(Dock d);

/* Find a slot by name; -1 if missing. */
int  layout_slot_index(const SlotSpec *slots, int count, const char *name);
/* Which slot lists widget `id`; -1 if none. */
int  layout_slot_of(const SlotSpec *slots, int count, const char *id);
/* Move widget `id` to the first slot on `side` (created if needed). */
bool layout_move_widget(SlotSpec *slots, int *count, const char *id, Dock side);

/* Built-in presets: "default", "minimal", "ide". Returns the slot count,
   or -1 for an unknown name. */
int  layout_preset(const char *name, SlotSpec *slots);

/* Write slots as [ui.slots.<name>] TOML tables. Returns bytes written
   (like snprintf). */
int  layout_to_toml(const SlotSpec *slots, int count, char *out, int cap);

#endif
