#include "undo.h"
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <stdio.h>

/* Undo history is a tree: undoing and then editing starts a new branch,
   and the old branch stays reachable through the Undo History panel. */

static void free_node(UndoEntry *e) {
    if (!e) return;
    /* iterative over children to keep the stack shallow for long histories */
    while (e) {
        UndoEntry *next = NULL;
        for (int i = 0; i < e->child_count; i++) {
            if (!next) next = e->children[i];   /* continue down one branch */
            else free_node(e->children[i]);
        }
        free(e->children);
        free(e->text);
        free(e->replacement);
        free(e);
        e = next;
    }
}

static bool is_child(const UndoEntry *parent, const UndoEntry *child) {
    if (!parent || !child) return false;
    for (int i = 0; i < parent->child_count; i++)
        if (parent->children[i] == child) return true;
    return false;
}

void undo_init(UndoStack *u) {
    if (!u) return;
    memset(u, 0, sizeof(*u));
    u->root = calloc(1, sizeof(UndoEntry));
    if (u->root) u->root->time = time(NULL);
    u->current = u->root;
    u->saved = u->root;
    u->next_seq = 1;
}

void undo_block_before(UndoStack *u) {
    if (u) u->barrier = u->next_seq;
}

void undo_free(UndoStack *u) {
    if (!u) return;
    free_node(u->root);
    u->root = NULL;
    u->current = NULL;
    u->saved = NULL;
    u->count = 0;
}

void undo_record(UndoStack *u, UndoType type, size_t pos,
                 const char *text, size_t len, int cx, int cy) {
    if (!u || !u->current || (!text && len)) return;
    UndoEntry *parent = u->current;
    if (parent->child_count == parent->child_cap) {
        int cap = parent->child_cap ? parent->child_cap * 2 : 2;
        UndoEntry **grown = realloc(parent->children, (size_t)cap * sizeof(*grown));
        if (!grown) return;
        parent->children = grown;
        parent->child_cap = cap;
    }
    UndoEntry *e = calloc(1, sizeof(UndoEntry));
    if (!e) return;
    e->text = malloc(len + 1);
    if (!e->text) { free(e); return; }
    if (len) memcpy(e->text, text, len);
    e->text[len] = '\0';
    e->type = type;
    e->pos  = pos;
    e->len  = len;
    e->cx   = cx;
    e->cy   = cy;
    e->seq  = u->next_seq++;
    e->time = time(NULL);
    e->parent = parent;

    parent->children[parent->child_count++] = e;
    parent->most_recent_child = e;
    u->current = e;
    u->count++;
}

void undo_record_replace(UndoStack *u, size_t pos,
                         const char *old_text, size_t old_len,
                         const char *new_text, size_t new_len,
                         int cx, int cy) {
    if (!u || !u->current || (!old_text && old_len) || (!new_text && new_len))
        return;
    char *replacement = malloc(new_len + 1);
    if (!replacement) return;
    if (new_len) memcpy(replacement, new_text, new_len);
    replacement[new_len] = '\0';
    UndoEntry *before = u->current;
    undo_record(u, UNDO_REPLACE, pos, old_text ? old_text : "", old_len, cx, cy);
    if (u->current == before) { free(replacement); return; }
    UndoEntry *entry = u->current;
    entry->replacement = replacement;
    entry->replacement_len = new_len;
}

bool undo_try_merge(UndoStack *u, UndoType type, size_t pos,
                    const char *text, size_t len, int cx, int cy) {
    if (!u || u->current == u->root || len != 1) return false;

    UndoEntry *prev = u->current;
    if (prev->type != type || prev->len == 0) return false;
    /* Never grow an entry that is the saved state or has branches below it. */
    if (prev == u->saved || prev->child_count > 0) return false;
    /* nor one a collaborator's edit has made stale */
    if (prev->seq < u->barrier) return false;

    char new_char = text[0];
    char prev_last = prev->text[prev->len - 1];

    if (new_char == '\n' || prev_last == '\n') return false;

    bool new_ws  = (new_char == ' ' || new_char == '\t');
    bool prev_ws = (prev_last == ' ' || prev_last == '\t');
    if (new_ws != prev_ws) return false;

    if (type == UNDO_INSERT) {
        if (pos != prev->pos + prev->len) return false;
        char *grown = realloc(prev->text, prev->len + 2);
        if (!grown) return false;
        prev->text = grown;
        prev->text[prev->len] = new_char;
        prev->len++;
        prev->text[prev->len] = '\0';
        prev->time = time(NULL);
        return true;
    }

    if (type == UNDO_DELETE) {
        if (prev->pos > 0 && pos == prev->pos - 1) {
            char *grown = realloc(prev->text, prev->len + 2);
            if (!grown) return false;
            prev->text = grown;
            memmove(prev->text + 1, prev->text, prev->len + 1);
            prev->text[0] = new_char;
            prev->len++;
            prev->pos = pos;
            prev->cx  = cx;
            prev->cy  = cy;
            prev->time = time(NULL);
            return true;
        }
        if (pos == prev->pos) {
            char *grown = realloc(prev->text, prev->len + 2);
            if (!grown) return false;
            prev->text = grown;
            prev->text[prev->len] = new_char;
            prev->len++;
            prev->text[prev->len] = '\0';
            prev->time = time(NULL);
            return true;
        }
    }

    return false;
}

UndoEntry *undo_pop(UndoStack *u) {
    if (!u || !u->current || u->current == u->root) return NULL;
    UndoEntry *undone = u->current;
    undone->parent->most_recent_child = undone;
    u->current = undone->parent;
    return undone;
}

UndoEntry *undo_redo(UndoStack *u) {
    if (!u || !u->current || u->current->child_count == 0) return NULL;
    UndoEntry *redo_node = u->current->most_recent_child;
    if (!redo_node || !is_child(u->current, redo_node))
        redo_node = u->current->children[u->current->child_count - 1];
    u->current = redo_node;
    return redo_node;
}

bool undo_can_undo(UndoStack *u) {
    return u && u->current && u->current != u->root;
}

bool undo_can_redo(UndoStack *u) {
    return u && u->current && u->current->child_count > 0;
}

static int depth_of(const UndoEntry *e) {
    int d = 0;
    while (e && e->parent) { d++; e = e->parent; }
    return d;
}

bool undo_is_applied(const UndoStack *u, const UndoEntry *e) {
    if (!u || !e) return false;
    for (const UndoEntry *p = u->current; p; p = p->parent)
        if (p == e) return true;
    return false;
}

UndoEntry *undo_step_toward(UndoStack *u, UndoEntry *target, bool *forward) {
    if (!u || !u->current || !target || u->current == target) return NULL;
    /* If target lies below current, redo the child on the way to it;
       otherwise undo current (moving toward the common ancestor). */
    int dc = depth_of(u->current), dt = depth_of(target);
    if (dt > dc) {
        const UndoEntry *step = target;
        for (int d = dt; d > dc + 1; d--) step = step->parent;
        if (step->parent == u->current) {
            UndoEntry *child = (UndoEntry *)step;
            u->current->most_recent_child = child;
            u->current = child;
            if (forward) *forward = true;
            return child;
        }
    }
    if (forward) *forward = false;
    return undo_pop(u);
}

static int cmp_newest_first(const void *a, const void *b) {
    const UndoEntry *x = *(UndoEntry *const *)a, *y = *(UndoEntry *const *)b;
    return x->seq < y->seq ? 1 : x->seq > y->seq ? -1 : 0;
}

size_t undo_list(const UndoStack *u, UndoEntry **out, size_t cap) {
    if (!u || !u->root || !out || cap == 0) return 0;
    /* depth-first walk with an explicit stack */
    size_t n = 0, sp = 0, scap = 64;
    UndoEntry **stack = malloc(scap * sizeof(*stack));
    if (!stack) return 0;
    stack[sp++] = u->root;
    while (sp > 0) {
        UndoEntry *e = stack[--sp];
        if (n < cap) out[n++] = e;
        for (int i = 0; i < e->child_count; i++) {
            if (sp == scap) {
                UndoEntry **grown = realloc(stack, scap * 2 * sizeof(*stack));
                if (!grown) { free(stack); qsort(out, n, sizeof(*out), cmp_newest_first); return n; }
                stack = grown;
                scap *= 2;
            }
            stack[sp++] = e->children[i];
        }
    }
    free(stack);
    qsort(out, n, sizeof(*out), cmp_newest_first);
    return n;
}

void undo_mark_saved(UndoStack *u) {
    if (u) u->saved = u->current;
}

bool undo_at_saved(const UndoStack *u) {
    return u && u->current == u->saved;
}

/* Up to max display characters of text, newlines shown as ⏎. */
static void preview(const char *text, size_t len, char *out, size_t cap, int max) {
    size_t o = 0;
    int shown = 0;
    for (size_t i = 0; i < len && shown < max && o + 4 < cap; i++) {
        unsigned char c = (unsigned char)text[i];
        if (c == '\n') { memcpy(out + o, "\xe2\x8f\x8e", 3); o += 3; shown++; continue; }
        if (c == '\t') c = ' ';
        if (c < 0x20 || c == 0x7f) continue;
        out[o++] = (char)c;
        if ((c & 0xC0) != 0x80) shown++;
    }
    /* never end inside a UTF-8 sequence */
    while (o > 0 && ((unsigned char)out[o - 1] & 0x80)) {
        size_t start = o - 1;
        while (start > 0 && ((unsigned char)out[start] & 0xC0) == 0x80) start--;
        unsigned char lead = (unsigned char)out[start];
        size_t need = lead >= 0xF0 ? 4 : lead >= 0xE0 ? 3 : lead >= 0xC0 ? 2 : 1;
        if (o - start == need) break;
        o = start;
    }
    out[o] = '\0';
    if (shown >= max && o + 4 < cap) { memcpy(out + o, "\xe2\x80\xa6", 4); }
}

void undo_describe(const UndoEntry *e, char *out, size_t cap) {
    if (!e || !out || cap == 0) return;
    if (!e->parent) { snprintf(out, cap, "original"); return; }
    char a[96], b[96];
    switch (e->type) {
        case UNDO_INSERT:
            preview(e->text, e->len, a, sizeof a, 24);
            snprintf(out, cap, "insert \"%s\"", a);
            break;
        case UNDO_DELETE:
            preview(e->text, e->len, a, sizeof a, 24);
            snprintf(out, cap, "delete \"%s\"", a);
            break;
        default:
            if (e->len == 0 || e->replacement_len == 0) {   /* a plain insert or delete */
                bool ins = e->len == 0;
                preview(ins ? e->replacement : e->text, ins ? e->replacement_len : e->len,
                        a, sizeof a, 24);
                snprintf(out, cap, "%s \"%s\"", ins ? "insert" : "delete", a);
                break;
            }
            preview(e->text, e->len, a, sizeof a, 12);
            preview(e->replacement, e->replacement_len, b, sizeof b, 12);
            snprintf(out, cap, "\"%s\" \xe2\x86\x92 \"%s\"", a, b);
            break;
    }
}
