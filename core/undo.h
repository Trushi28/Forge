#ifndef FORGE_UNDO_H
#define FORGE_UNDO_H

#include <stdbool.h>
#include <stddef.h>
#include <time.h>

/* ── Undo entry types ───────────────────────────────────────── */

typedef enum {
    UNDO_INSERT,     /* text was inserted — undo = delete it */
    UNDO_DELETE,     /* text was deleted  — undo = re-insert it */
    UNDO_REPLACE     /* text was replaced — stores old and replacement text */
} UndoType;

/* ── Single undo entry ──────────────────────────────────────── */

typedef struct UndoEntry UndoEntry;

struct UndoEntry {
    UndoType          type;
    size_t            pos;       /* byte position in document */
    char             *text;      /* the text that was inserted or deleted */
    size_t            len;       /* length of text */
    char             *replacement;
    size_t            replacement_len;
    int               cx, cy;    /* cursor position before the operation */
    unsigned long     seq;       /* creation order; the root is 0 */
    time_t            time;      /* when the change was made (or last merged) */
    struct UndoEntry **children; /* every branch is kept */
    int               child_count;
    int               child_cap;
    struct UndoEntry *parent;
    struct UndoEntry *most_recent_child; /* the branch Redo follows */
};

/* ── Undo stack (represented as undo tree) ──────────────────── */

typedef struct {
    UndoEntry *root;
    UndoEntry *current;     /* the state the buffer is in */
    UndoEntry *saved;       /* the state last written to disk */
    unsigned long next_seq;
    unsigned long barrier;  /* entries older than this can't be replayed */
    size_t     count;       /* entries, not counting the root */
} UndoStack;

/* ── Public API ─────────────────────────────────────────────── */

void undo_init(UndoStack *u);
/* Someone else changed the text: entries made so far no longer line up
   with it, so undo and redo stop at them. */
void undo_block_before(UndoStack *u);
void undo_free(UndoStack *u);

/* Record an edit operation.
   For INSERT: record the inserted text (so undo can delete it).
   For DELETE: record the deleted text (so undo can re-insert it).
   Calling this after an undo discards the redo history. */
void undo_record(UndoStack *u, UndoType type, size_t pos,
                 const char *text, size_t len, int cx, int cy);
void undo_record_replace(UndoStack *u, size_t pos,
                         const char *old_text, size_t old_len,
                         const char *new_text, size_t new_len,
                         int cx, int cy);

/* Try to merge with the previous entry (e.g. consecutive single-char inserts).
   Returns true if merged, false if a new entry was needed. */
bool undo_try_merge(UndoStack *u, UndoType type, size_t pos,
                    const char *text, size_t len, int cx, int cy);

/* Undo the most recent operation.
   Returns the entry that was undone, or NULL if nothing to undo.
   The caller must apply the reverse operation to the buffer. */
UndoEntry *undo_pop(UndoStack *u);

/* Redo the most recently undone operation.
   Returns the entry to redo, or NULL if nothing to redo.
   The caller must re-apply the operation to the buffer. */
UndoEntry *undo_redo(UndoStack *u);

/* Check if undo/redo is available */
bool undo_can_undo(UndoStack *u);
bool undo_can_redo(UndoStack *u);

/* ── Undo tree navigation ───────────────────────────────────── */

/* One step on the way from the current state to target: returns the entry to
   apply and sets *forward (true = redo it, false = undo it), or NULL when the
   buffer is at target. Call repeatedly; each call moves u->current. */
UndoEntry *undo_step_toward(UndoStack *u, UndoEntry *target, bool *forward);

/* Is the entry part of the current state (an ancestor of current or current)? */
bool undo_is_applied(const UndoStack *u, const UndoEntry *e);

/* All entries, newest first (the root last). Returns the count written. */
size_t undo_list(const UndoStack *u, UndoEntry **out, size_t cap);

/* Saved-state tracking: the buffer is unmodified when current == saved. */
void undo_mark_saved(UndoStack *u);
bool undo_at_saved(const UndoStack *u);

/* A one-line description such as: insert "foo" */
void undo_describe(const UndoEntry *e, char *out, size_t cap);

#endif
