#include "panes.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int new_node(PaneTree *t) {
    for (int i = 0; i < PANES_NODES; i++)
        if (!t->node[i].used) {
            memset(&t->node[i], 0, sizeof(PaneNode));
            t->node[i].used = true;
            t->node[i].parent = t->node[i].a = t->node[i].b = -1;
            t->node[i].ratio = 50;
            return i;
        }
    return -1;
}

void panes_init(PaneTree *t) {
    memset(t, 0, sizeof(*t));
    int n = new_node(t);
    t->node[n].leaf = 0;
    t->root = n;
    t->leaf_count = 1;
}

static int find_leaf(const PaneTree *t, int leaf) {
    for (int i = 0; i < PANES_NODES; i++)
        if (t->node[i].used && t->node[i].a < 0 && t->node[i].leaf == leaf) return i;
    return -1;
}

bool panes_has(const PaneTree *t, int leaf) { return find_leaf(t, leaf) >= 0; }

int panes_split(PaneTree *t, int leaf, PaneSplit how) {
    int n = find_leaf(t, leaf);
    if (n < 0 || t->leaf_count >= PANES_MAX) return -1;
    int new_id = -1;
    for (int id = 0; id < PANES_MAX && new_id < 0; id++)
        if (find_leaf(t, id) < 0) new_id = id;
    int first = new_node(t), second = new_node(t);
    if (new_id < 0 || first < 0 || second < 0) {
        if (first >= 0) t->node[first].used = false;
        if (second >= 0) t->node[second].used = false;
        return -1;
    }
    /* node n becomes the split; its old content moves to `first` */
    t->node[first].leaf = leaf;
    t->node[first].parent = n;
    t->node[second].leaf = new_id;
    t->node[second].parent = n;
    t->node[n].a = first;
    t->node[n].b = second;
    t->node[n].split = how;
    t->node[n].ratio = 50;
    t->node[n].leaf = -1;
    t->leaf_count++;
    return new_id;
}

bool panes_close(PaneTree *t, int leaf) {
    int n = find_leaf(t, leaf);
    if (n < 0 || t->leaf_count <= 1) return false;
    int p = t->node[n].parent;
    int sib = t->node[p].a == n ? t->node[p].b : t->node[p].a;
    int gp = t->node[p].parent;
    t->node[sib].parent = gp;
    if (gp < 0) t->root = sib;
    else if (t->node[gp].a == p) t->node[gp].a = sib;
    else t->node[gp].b = sib;
    t->node[n].used = false;
    t->node[p].used = false;
    t->leaf_count--;
    return true;
}

static bool layout_node(const PaneTree *t, int n, Rect r, PaneRect out[PANES_MAX],
                        PaneDivider divs[PANES_MAX], int *ndiv) {
    const PaneNode *nd = &t->node[n];
    if (nd->a < 0) {
        if (r.w < PANES_MIN_W || r.h < PANES_MIN_H) return false;
        out[nd->leaf].present = true;
        out[nd->leaf].rect = r;
        return true;
    }
    Rect ra = r, rb = r;
    if (nd->split == PANE_SIDE) {
        int avail = r.w - 1;                       /* one column for the divider */
        if (avail < 2 * PANES_MIN_W) return false;
        int wa = avail * nd->ratio / 100;
        if (wa < PANES_MIN_W) wa = PANES_MIN_W;
        if (wa > avail - PANES_MIN_W) wa = avail - PANES_MIN_W;
        ra.w = wa;
        rb.col = r.col + wa + 1;
        rb.w = avail - wa;
        if (divs && *ndiv < PANES_MAX) {
            divs[*ndiv].row = r.row;
            divs[*ndiv].col = r.col + wa;
            divs[*ndiv].len = r.h;
            divs[*ndiv].node = n;
            divs[*ndiv].area = r;
            (*ndiv)++;
        }
    } else {
        if (r.h < 2 * PANES_MIN_H) return false;
        int ha = r.h * nd->ratio / 100;
        if (ha < PANES_MIN_H) ha = PANES_MIN_H;
        if (ha > r.h - PANES_MIN_H) ha = r.h - PANES_MIN_H;
        ra.h = ha;
        rb.row = r.row + ha;
        rb.h = r.h - ha;
    }
    return layout_node(t, nd->a, ra, out, divs, ndiv) &&
           layout_node(t, nd->b, rb, out, divs, ndiv);
}

bool panes_layout(const PaneTree *t, Rect area, PaneRect out[PANES_MAX],
                  PaneDivider divs[PANES_MAX], int *ndiv) {
    memset(out, 0, sizeof(PaneRect) * PANES_MAX);
    int dummy = 0;
    if (!ndiv) ndiv = &dummy;
    *ndiv = 0;
    return layout_node(t, t->root, area, out, divs, ndiv);
}

int panes_neighbor(const PaneRect rects[PANES_MAX], int leaf, PaneDir dir, int anchor) {
    if (leaf < 0 || leaf >= PANES_MAX || !rects[leaf].present) return -1;
    Rect me = rects[leaf].rect;
    int best = -1, best_score = -1;
    for (int i = 0; i < PANES_MAX; i++) {
        if (i == leaf || !rects[i].present) continue;
        Rect o = rects[i].rect;
        bool adjacent;
        int lo, hi;                                  /* overlap along the other axis */
        if (dir == PANE_LEFT || dir == PANE_RIGHT) {
            adjacent = dir == PANE_LEFT ? o.col + o.w + 1 == me.col
                                        : me.col + me.w + 1 == o.col;
            lo = me.row > o.row ? me.row : o.row;
            hi = (me.row + me.h < o.row + o.h ? me.row + me.h : o.row + o.h);
        } else {
            adjacent = dir == PANE_UP ? o.row + o.h == me.row : me.row + me.h == o.row;
            lo = me.col > o.col ? me.col : o.col;
            hi = (me.col + me.w < o.col + o.w ? me.col + me.w : o.col + o.w);
        }
        if (!adjacent || hi <= lo) continue;
        int score = hi - lo;
        bool horiz = dir == PANE_LEFT || dir == PANE_RIGHT;
        int a0 = horiz ? o.row : o.col, a1 = a0 + (horiz ? o.h : o.w);
        if (anchor >= a0 && anchor < a1) score += 10000;   /* the one the cursor faces */
        if (score > best_score) { best_score = score; best = i; }
    }
    return best;
}

bool panes_swap(PaneTree *t, int a, int b) {
    int na = find_leaf(t, a), nb = find_leaf(t, b);
    if (na < 0 || nb < 0 || na == nb) return false;
    t->node[na].leaf = b;
    t->node[nb].leaf = a;
    return true;
}

bool panes_resize(PaneTree *t, int leaf, PaneDir dir, int percent) {
    PaneSplit want = (dir == PANE_LEFT || dir == PANE_RIGHT) ? PANE_SIDE : PANE_STACK;
    int n = find_leaf(t, leaf);
    if (n < 0) return false;
    for (int child = n, p = t->node[n].parent; p >= 0; child = p, p = t->node[p].parent) {
        PaneNode *pn = &t->node[p];
        if (pn->split != want) continue;
        /* Moving the divider right/down grows child a. */
        bool in_a = pn->a == child;
        int delta = (dir == PANE_RIGHT || dir == PANE_DOWN) ? percent : -percent;
        (void)in_a;
        int r = pn->ratio + delta;
        if (r < 10) r = 10;
        if (r > 90) r = 90;
        if (r == pn->ratio) return false;
        pn->ratio = r;
        return true;
    }
    return false;
}

bool panes_grow(PaneTree *t, int leaf, PaneSplit axis, int percent) {
    int n = find_leaf(t, leaf);
    if (n < 0) return false;
    for (int child = n, p = t->node[n].parent; p >= 0; child = p, p = t->node[p].parent) {
        PaneNode *pn = &t->node[p];
        if (pn->split != axis) continue;
        int r = pn->ratio + (pn->a == child ? percent : -percent);
        if (r < 10) r = 10;
        if (r > 90) r = 90;
        if (r == pn->ratio) return false;
        pn->ratio = r;
        return true;
    }
    return false;
}

bool panes_set_ratio(PaneTree *t, int node, int percent) {
    if (node < 0 || node >= PANES_NODES || !t->node[node].used || t->node[node].a < 0) return false;
    if (percent < 10) percent = 10;
    if (percent > 90) percent = 90;
    if (t->node[node].ratio == percent) return false;
    t->node[node].ratio = percent;
    return true;
}

static void collect(const PaneTree *t, int n, int *order, int *count) {
    if (t->node[n].a < 0) { order[(*count)++] = t->node[n].leaf; return; }
    collect(t, t->node[n].a, order, count);
    collect(t, t->node[n].b, order, count);
}

int panes_cycle(const PaneTree *t, int leaf, int step) {
    int order[PANES_MAX], count = 0;
    collect(t, t->root, order, &count);
    for (int i = 0; i < count; i++)
        if (order[i] == leaf) return order[((i + step) % count + count) % count];
    return order[0];
}

static int write_node(const PaneTree *t, int n, char *out, int cap, int len) {
    const PaneNode *nd = &t->node[n];
    if (nd->a < 0) {
        if (len + 1 < cap) out[len] = 'p';
        return len + 1;
    }
    char head[16];
    int h = snprintf(head, sizeof(head), "%c%d(", nd->split == PANE_SIDE ? 's' : 't', nd->ratio);
    for (int i = 0; i < h; i++) if (len + i + 1 < cap) out[len + i] = head[i];
    len += h;
    len = write_node(t, nd->a, out, cap, len);
    if (len + 1 < cap) out[len] = ',';
    len++;
    len = write_node(t, nd->b, out, cap, len);
    if (len + 1 < cap) out[len] = ')';
    return len + 1;
}

int panes_to_string(const PaneTree *t, char *out, int cap) {
    int n = write_node(t, t->root, out, cap, 0);
    if (cap > 0) out[n < cap ? n : cap - 1] = '\0';
    return n;
}

/* Parse into a fresh tree; leaves get ids in reading order. */
static int parse_node(PaneTree *t, const char **s, int parent, int *next_leaf, int depth) {
    if (depth > PANES_MAX) return -1;
    int n = new_node(t);
    if (n < 0) return -1;
    t->node[n].parent = parent;
    if (**s == 'p') {
        (*s)++;
        if (*next_leaf >= PANES_MAX) return -1;
        t->node[n].leaf = (*next_leaf)++;
        return n;
    }
    if (**s != 's' && **s != 't') return -1;
    t->node[n].split = **s == 's' ? PANE_SIDE : PANE_STACK;
    (*s)++;
    char *end;
    long ratio = strtol(*s, &end, 10);
    if (end == *s || *end != '(' || ratio < 10 || ratio > 90) return -1;
    t->node[n].ratio = (int)ratio;
    *s = end + 1;
    t->node[n].leaf = -1;
    int a = parse_node(t, s, n, next_leaf, depth + 1);
    if (a < 0 || **s != ',') return -1;
    (*s)++;
    int b = parse_node(t, s, n, next_leaf, depth + 1);
    if (b < 0 || **s != ')') return -1;
    (*s)++;
    t->node[n].a = a;
    t->node[n].b = b;
    return n;
}

bool panes_from_string(PaneTree *t, const char *s) {
    PaneTree tmp;
    memset(&tmp, 0, sizeof(tmp));
    int next_leaf = 0;
    const char *p = s;
    int root = parse_node(&tmp, &p, -1, &next_leaf, 0);
    if (root < 0 || *p != '\0') return false;
    tmp.root = root;
    tmp.leaf_count = next_leaf;
    *t = tmp;
    return true;
}

static void leaf_walk(const PaneTree *t, int n, int out[PANES_MAX], int *count) {
    if (n < 0 || n >= PANES_NODES || !t->node[n].used || *count >= PANES_MAX) return;
    const PaneNode *nd = &t->node[n];
    if (nd->a < 0) { out[(*count)++] = nd->leaf; return; }
    leaf_walk(t, nd->a, out, count);
    leaf_walk(t, nd->b, out, count);
}

int panes_leaf_order(const PaneTree *t, int out[PANES_MAX]) {
    int count = 0;
    leaf_walk(t, t->root, out, &count);
    return count;
}
