#ifndef FORGE_GIT_H
#define FORGE_GIT_H

#include <stdbool.h>
#include <stddef.h>
#include <time.h>

/* ── Diff line info ─────────────────────────────────────────── */

#define GIT_MAX_DIFF_LINES   8192
#define GIT_MAX_COMMITS      512
#define GIT_MAX_BLAME_LINES  8192

typedef enum {
    GIT_DIFF_NONE,       /* unchanged */
    GIT_DIFF_ADDED,      /* new line */
    GIT_DIFF_DELETED,    /* deleted (shown in gutter only) */
    GIT_DIFF_MODIFIED    /* changed line */
} GitDiffStatus;

typedef struct {
    int            line;     /* 0-indexed line in current file */
    GitDiffStatus  status;
} GitDiffLine;

/* ── Commit info ────────────────────────────────────────────── */

typedef struct {
    char   sha[41];          /* hex SHA-1 */
    char   short_sha[8];     /* first 7 chars */
    char   message[256];     /* first line of commit message */
    char   author[128];
    time_t date;
} GitCommit;

/* ── Blame line info ────────────────────────────────────────── */

typedef struct {
    char   author[128];
    time_t date;
    char   sha[41];
    char   summary[256];
} GitBlameLine;

/* ── Git state ──────────────────────────────────────────────── */

typedef struct {
    bool  repo_open;            /* is a git repo available? */
    char  branch[128];          /* current branch name */

    /* Working-tree diff vs HEAD */
    GitDiffLine  diff[GIT_MAX_DIFF_LINES];
    int          diff_count;

    /* Commit history for current file */
    GitCommit    commits[GIT_MAX_COMMITS];
    int          commit_count;

    /* Timeline state */
    bool  timeline_visible;
    int   timeline_selected;    /* index into commits[] */
    bool  timeline_viewing;     /* viewing file at a past commit? */
    char  timeline_file_content[1]; /* placeholder; actually allocated */

    /* Blame data for current file */
    GitBlameLine blame[GIT_MAX_BLAME_LINES];
    int          blame_count;
    bool         blame_visible;

    /* Diff overlay active (for timeline diff view) */
    bool  diff_overlay_active;

    /* Internal: libgit2 repo handle (opaque here to avoid header dep) */
    void *repo_handle;
} GitState;

/* ── Public API ─────────────────────────────────────────────── */

/* Open the repo at the given working directory. Returns true on success. */
bool git_state_init(GitState *gs, const char *workdir);

/* Close the repo handle and free resources */
void git_state_free(GitState *gs);

/* Refresh the diff for a given file (relative to repo root).
   Populates gs->diff[] and gs->diff_count. */
void git_refresh_diff(GitState *gs, const char *filepath);

/* Get the commit log for a given file.
   Populates gs->commits[] and gs->commit_count. */
void git_refresh_log(GitState *gs, const char *filepath);

/* Get file contents at a specific commit SHA.
   Returns malloc'd string (caller frees), or NULL on failure. */
char *git_file_at_commit(GitState *gs, const char *filepath,
                         const char *sha);

/* Get blame data for a file.
   Populates gs->blame[] and gs->blame_count. */
void git_refresh_blame(GitState *gs, const char *filepath);

/* Get current branch name. Populates gs->branch. */
void git_refresh_branch(GitState *gs);

/* ── Working tree status (explorer colors, staging) ────────── */

#define GFS_MODIFIED   0x01   /* changed in the work tree        */
#define GFS_UNTRACKED  0x02
#define GFS_DELETED    0x04
#define GFS_STAGED     0x08   /* has changes in the index         */
#define GFS_CONFLICT   0x10
#define GFS_IGNORED    0x20
#define GFS_RENAMED    0x40

typedef struct {
    char     path[1024];      /* relative to the work tree root  */
    unsigned flags;
} GitFileStatus;

/* Status of every changed path (untracked included, ignored excluded).
   Returns the count and a malloc'd array in *out (caller frees), or -1. */
int  git_status_scan(GitState *gs, GitFileStatus **out);

/* Absolute work tree root (with trailing '/'), or NULL. */
const char *git_workdir(GitState *gs);

/* filepath relative to the work tree ("src/a.c"); false when outside it */
bool git_relpath(GitState *gs, const char *filepath, char *out, size_t cap);

/* Gutter markers in gs->diff for the change from old_text to new_text;
   line numbers index new_text (the text on screen). */
void git_diff_texts(GitState *gs, const char *old_text, size_t old_len,
                    const char *new_text, size_t new_len);

/* A changed block between two texts, 0-based line ranges. */
typedef struct { int old_start, old_lines, new_start, new_lines; } GitHunk;
/* The hunk at a line of new_text (a removal is found from the line above it). */
bool git_text_hunk_at(const char *old_text, size_t old_len, const char *new_text,
                      size_t new_len, int line, GitHunk *out);

/* The file as committed at HEAD / as staged; malloc'd, NULL if absent. */
char *git_head_content(GitState *gs, const char *filepath, size_t *len);
char *git_index_content(GitState *gs, const char *filepath, size_t *len);

/* Stage / unstage the hunk around a 0-based line of the file on disk.
   Returns 1 done, 0 no change there, -1 error (message in err). An
   untracked file is staged whole. */
int  git_stage_hunk(GitState *gs, const char *filepath, int line, char *err, size_t cap);
int  git_unstage_hunk(GitState *gs, const char *filepath, int line, char *err, size_t cap);
bool git_stage_file(GitState *gs, const char *filepath, char *err, size_t cap);
bool git_unstage_file(GitState *gs, const char *filepath, char *err, size_t cap);
int  git_staged_count(GitState *gs);   /* files with staged changes */

/* Commit the index on the current branch (no hooks, no signing). */
bool git_commit_index(GitState *gs, const char *message, char short_sha[8],
                char *err, size_t cap);

int  git_list_branches(GitState *gs, char (*names)[128], int cap);
/* Refused while tracked files have changes; untracked files are kept. */
bool git_switch_branch(GitState *gs, const char *name, char *err, size_t cap);
/* Create a branch at HEAD and switch to it. */
bool git_create_branch(GitState *gs, const char *name, char *err, size_t cap);

/* Get diff status for a specific line (0-indexed). */
GitDiffStatus git_line_diff_status(GitState *gs, int line);

#endif
