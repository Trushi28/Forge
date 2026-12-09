#ifndef FORGE_UNDO_H
#define FORGE_UNDO_H

#include <stdbool.h>
#include <stddef.h>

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
    struct UndoEntry *children[8];
    int               child_count;
    struct UndoEntry *parent;
    struct UndoEntry *most_recent_child; /* internal helper to track redo path */
};

/* ── Undo stack (represented as undo tree) ──────────────────── */

typedef struct {
    UndoEntry *root;
    UndoEntry *current;
    UndoEntry *last_branch;
} UndoStack;

/* ── Public API ─────────────────────────────────────────────── */

void undo_init(UndoStack *u);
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

/* Get the root of the last discarded branch */
UndoEntry* undo_get_last_branch(UndoStack *u);

#endif
