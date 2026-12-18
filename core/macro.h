#ifndef FORGE_MACRO_H
#define FORGE_MACRO_H

/* Keyboard macros. Keys are recorded as they are read and replayed by
   feeding them back through the editor's normal key dispatch, so a macro
   can use every command. A replayed key is never recorded and cannot start
   another replay, so macros cannot recurse. */

#include <stdbool.h>

#define MACRO_MAX_KEYS   4096      /* keys in one recording        */
#define MACRO_MAX_REPLAY 1000000   /* keys queued by one play call */

typedef struct {
    bool recording;
    bool overflow;                 /* last recording hit the cap   */
    int  rec[MACRO_MAX_KEYS];
    int  rec_len;
    int  keys[MACRO_MAX_KEYS];     /* the last finished macro       */
    int  len;

    /* Replay queue: `times` copies of keys[0..len) */
    long queue_left;               /* keys still to deliver         */
    int  queue_pos;
} Macro;

void macro_start(Macro *m);
/* Stop recording; returns the number of keys kept (0 keeps the previous
   macro). */
int  macro_stop(Macro *m);
/* Record one key while recording. Returns false (and stops) on overflow. */
bool macro_record(Macro *m, int key);
/* Queue `times` replays. Returns false if there is nothing to play or a
   replay is already running. */
bool macro_play(Macro *m, int times);
bool macro_playing(const Macro *m);
/* Next replayed key, or 0 when the queue is empty. */
int  macro_next(Macro *m);
void macro_cancel(Macro *m);

#endif
