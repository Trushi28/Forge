#ifndef FORGE_PANES_H
#define FORGE_PANES_H

/* Editor panes as a binary split tree.

   Every leaf is one pane with a stable id (0 .. PANES_MAX-1). An inner node
   splits its rectangle in two: PANE_SIDE side by side (a vertical divider, one
   column wide) or PANE_STACK one above the other (no divider row: each pane
   draws its own status bar). `ratio` is the percentage given to the first
   child. This module is pure: no terminal, no buffers. */

#include <stdbool.h>
#include "layout.h"   /* Rect */

#define PANES_MAX        6
#define PANES_MIN_W      20   /* columns a pane needs (gutter + a few cells) */
#define PANES_MIN_H      4    /* rows a pane needs (text + status bar)       */
#define PANES_NODES      (2 * PANES_MAX)

typedef enum { PANE_SIDE = 0, PANE_STACK = 1 } PaneSplit;
typedef enum { PANE_LEFT = 0, PANE_RIGHT, PANE_UP, PANE_DOWN } PaneDir;

typedef struct {
    bool used;
    int  parent;            /* node index, -1 for the root          */
    int  a, b;              /* children, -1 for a leaf              */
    PaneSplit split;        /* inner nodes                          */
    int  ratio;             /* percent for child a, 10..90          */
    int  leaf;              /* pane id for a leaf                   */
} PaneNode;

typedef struct {
    PaneNode node[PANES_NODES];
    int root;
    int leaf_count;
} PaneTree;

typedef struct {
    bool present;
    Rect rect;              /* 1-based like Layout rects            */
} PaneRect;

typedef struct {
    int row, col, len;      /* a vertical divider: column `col`, rows row..row+len-1 */
    int node;               /* the split node it belongs to         */
    Rect area;              /* the whole rectangle that split divides */
} PaneDivider;

void panes_init(PaneTree *t);                     /* one pane, id 0   */
bool panes_has(const PaneTree *t, int leaf);

/* Split `leaf`; the new pane is the second child. Returns its id, or -1 when
   the tree is full. */
int  panes_split(PaneTree *t, int leaf, PaneSplit how);
/* Remove a pane; its sibling takes its place. False for the last pane. */
bool panes_close(PaneTree *t, int leaf);

/* Place every pane inside `area`. Returns false when some pane would be
   smaller than PANES_MIN_W x PANES_MIN_H; `out` is then incomplete. */
bool panes_layout(const PaneTree *t, Rect area, PaneRect out[PANES_MAX],
                  PaneDivider divs[PANES_MAX], int *ndiv);

/* The pane next to `leaf` in a direction, or -1. Uses the rectangles from
   panes_layout; `anchor` is the row (up/down: column) used to pick among
   several neighbours. */
int  panes_neighbor(const PaneRect rects[PANES_MAX], int leaf, PaneDir dir, int anchor);

/* Exchange the positions of two panes (their ids stay with their content). */
bool panes_swap(PaneTree *t, int a, int b);
/* Move the nearest divider around `leaf` in `dir` by `percent` points. */
bool panes_resize(PaneTree *t, int leaf, PaneDir dir, int percent);
/* Give `leaf` more (percent > 0) or less room along an axis by moving the
   nearest divider of that kind around it. False when nothing can move. */
bool panes_grow(PaneTree *t, int leaf, PaneSplit axis, int percent);
/* Set the share of the first child of split `node` (clamped to 10..90). */
bool panes_set_ratio(PaneTree *t, int node, int percent);
/* Next / previous pane id in tree order (for cycling focus). */
int  panes_cycle(const PaneTree *t, int leaf, int step);

/* Pane ids in tree order (first child before second), the order panes_from_string
   numbers them in. Returns how many. */
int  panes_leaf_order(const PaneTree *t, int out[PANES_MAX]);

/* "p" is a pane; "s50(a,b)" side by side, "t60(a,b)" stacked. */
int  panes_to_string(const PaneTree *t, char *out, int cap);
bool panes_from_string(PaneTree *t, const char *s);

#endif
