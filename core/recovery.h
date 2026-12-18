#ifndef FORGE_RECOVERY_H
#define FORGE_RECOVERY_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

/* ── On-disk change detection ───────────────────────────────── */

typedef struct {
    bool     valid;      /* file existed when stamped */
    int64_t  mtime_sec;
    long     mtime_nsec;
    off_t    size;
    ino_t    ino;
} FileStamp;

/* Fill *st for path. Returns false (and st->valid=false) if it cannot stat. */
bool file_stamp(const char *path, FileStamp *st);
/* True when the file now differs from the stamp (changed, replaced or
   deleted). A stamp that was never valid only "changes" when it appears. */
bool file_stamp_changed(const FileStamp *before, const FileStamp *now);

/* ── Swap files (crash recovery) ───────────────────────────────
   Unsaved buffer contents are written periodically to
   $XDG_CACHE_HOME/forge/swap (default ~/.cache/forge/swap), one file per
   edited path, mode 0600, replaced atomically. A swap is removed when its
   buffer is saved, discarded or closed cleanly. */

/* Directory override for tests (NULL restores the default). */
void recovery_set_dir(const char *dir);

bool  swap_path_for(const char *filepath, char *out, size_t cap);
int   swap_write(const char *filepath, const char *text, size_t len);
/* Returns malloc'd contents (NUL-terminated) or NULL. */
char *swap_read(const char *filepath, size_t *len);
bool  swap_exists(const char *filepath);
void  swap_remove(const char *filepath);

/* Short human summary of how `swap` differs from `disk`:
   "12 lines changed, +3/-1 lines". */
void  recovery_diff_summary(const char *disk, size_t disk_len,
                            const char *swap, size_t swap_len,
                            char *out, size_t cap);

#endif
