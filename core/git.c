#include "git.h"
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef HAS_LIBGIT2
/* ══════════════════════════════════════════════════════════════
   Full libgit2 implementation
   ══════════════════════════════════════════════════════════════ */

#include <git2.h>

#ifndef GIT_REPOSITORY_OPEN_SEARCH
#define GIT_REPOSITORY_OPEN_SEARCH 0
#endif

/* ── Init / Free ───────────────────────────────────────────── */

bool git_state_init(GitState *gs, const char *workdir) {
    memset(gs, 0, sizeof(*gs));
    git_libgit2_init();

    git_repository *repo = NULL;
    int err = git_repository_open_ext(&repo, workdir, GIT_REPOSITORY_OPEN_SEARCH, NULL);
    if (err != 0) {
        gs->repo_open = false;
        git_libgit2_shutdown();   /* balance the init above */
        return false;
    }

    gs->repo_handle = repo;
    gs->repo_open = true;
    gs->timeline_selected = 0;
    gs->timeline_visible = false;
    gs->timeline_viewing = false;
    gs->blame_visible = false;

    git_refresh_branch(gs);
    return true;
}

void git_state_free(GitState *gs) {
    /* Only shut libgit2 down if a successful init is outstanding.  git_reopen()
       calls this on a zeroed state first, which used to shut down without init. */
    if (gs->repo_handle) {
        git_repository_free((git_repository *)gs->repo_handle);
        git_libgit2_shutdown();
    }
    gs->repo_handle = NULL;
    gs->repo_open = false;
}

/* ── Branch ────────────────────────────────────────────────── */

void git_refresh_branch(GitState *gs) {
    gs->branch[0] = '\0';
    if (!gs->repo_open) return;

    git_repository *repo = (git_repository *)gs->repo_handle;
    git_reference *head = NULL;

    if (git_repository_head(&head, repo) == 0) {
        const char *name = git_reference_shorthand(head);
        if (name)
            snprintf(gs->branch, sizeof(gs->branch), "%s", name);
        git_reference_free(head);
    } else {
        snprintf(gs->branch, sizeof(gs->branch), "(no branch)");
    }
}

/* ── Paths ─────────────────────────────────────────────────── */

/* filepath relative to the work tree ("src/a.c"); false when outside it.
   Works for files that no longer exist, through their folder. */
bool git_relpath(GitState *gs, const char *filepath, char *out, size_t cap) {
    if (!gs->repo_open || !filepath || !filepath[0] || cap == 0) return false;
    const char *wd = git_repository_workdir((git_repository *)gs->repo_handle);
    char real_wd[PATH_MAX], real[PATH_MAX];
    if (!wd || !realpath(wd, real_wd)) return false;
    if (!realpath(filepath, real)) {
        char dir[PATH_MAX];
        snprintf(dir, sizeof dir, "%s", filepath);
        char *slash = strrchr(dir, '/');
        const char *base = slash ? slash + 1 : filepath;
        if (slash) *slash = '\0'; else snprintf(dir, sizeof dir, ".");
        char real_dir[PATH_MAX];
        if (!realpath(slash && dir[0] ? dir : (slash ? "/" : "."), real_dir)) return false;
        if (snprintf(real, sizeof real, "%s/%s", real_dir, base) >= (int)sizeof real) return false;
    }
    size_t n = strlen(real_wd);
    if (strncmp(real, real_wd, n) != 0 || real[n] != '/') return false;
    return snprintf(out, cap, "%s", real + n + 1) < (int)cap;
}

/* ── Gutter markers ────────────────────────────────────────── */

/* One hunk (zero context) becomes markers on the new side: changed lines
   are MODIFIED, new lines ADDED, and a removal is marked on the line above. */
static void mark_hunk(GitState *gs, const git_diff_hunk *h) {
    int start = h->new_start - 1;
    if (h->new_lines == 0) {
        if (gs->diff_count < GIT_MAX_DIFF_LINES) {
            gs->diff[gs->diff_count].line = h->new_start > 0 ? h->new_start - 1 : 0;
            gs->diff[gs->diff_count].status = GIT_DIFF_DELETED;
            gs->diff_count++;
        }
        return;
    }
    GitDiffStatus st = h->old_lines > 0 ? GIT_DIFF_MODIFIED : GIT_DIFF_ADDED;
    for (int k = 0; k < h->new_lines && gs->diff_count < GIT_MAX_DIFF_LINES; k++) {
        gs->diff[gs->diff_count].line = start + k;
        gs->diff[gs->diff_count].status = st;
        gs->diff_count++;
    }
}

static int gutter_hunk_cb(const git_diff_delta *delta, const git_diff_hunk *hunk,
                          void *payload) {
    (void)delta;
    mark_hunk((GitState *)payload, hunk);
    return 0;
}

void git_refresh_diff(GitState *gs, const char *filepath) {
    gs->diff_count = 0;
    if (!gs->repo_open || !filepath) return;
    char rel[1024];
    if (!git_relpath(gs, filepath, rel, sizeof rel)) return;

    git_repository *repo = (git_repository *)gs->repo_handle;
    git_diff *diff = NULL;
    git_diff_options opts = GIT_DIFF_OPTIONS_INIT;
    opts.context_lines = 0;
    char *paths[] = {rel};
    opts.pathspec.strings = paths;
    opts.pathspec.count = 1;
    opts.flags = GIT_DIFF_DISABLE_PATHSPEC_MATCH;
    if (git_diff_index_to_workdir(&diff, repo, NULL, &opts) != 0) return;
    git_diff_foreach(diff, NULL, NULL, gutter_hunk_cb, NULL, gs);
    git_diff_free(diff);
}

void git_diff_texts(GitState *gs, const char *old_text, size_t old_len,
                    const char *new_text, size_t new_len) {
    gs->diff_count = 0;
    git_diff_options opts = GIT_DIFF_OPTIONS_INIT;
    opts.context_lines = 0;
    git_diff_buffers(old_text ? old_text : "", old_text ? old_len : 0, "a",
                     new_text ? new_text : "", new_text ? new_len : 0, "b",
                     &opts, NULL, NULL, gutter_hunk_cb, NULL, gs);
}

typedef struct { int line; GitHunk *out; bool found; } TextHunkFind;

static int text_hunk_cb(const git_diff_delta *d, const git_diff_hunk *h, void *payload) {
    (void)d;
    TextHunkFind *f = payload;
    if (f->found) return 0;
    int old0 = h->old_lines ? h->old_start - 1 : h->old_start;
    int new0 = h->new_lines ? h->new_start - 1 : h->new_start;
    /* a removal is found from the line above it, like its gutter marker */
    bool hit = h->new_lines > 0 ? (f->line >= new0 && f->line < new0 + h->new_lines)
                                : (f->line == (new0 > 0 ? new0 - 1 : 0));
    if (!hit) return 0;
    f->out->old_start = old0;
    f->out->old_lines = h->old_lines;
    f->out->new_start = new0;
    f->out->new_lines = h->new_lines;
    f->found = true;
    return 0;
}

bool git_text_hunk_at(const char *old_text, size_t old_len, const char *new_text,
                      size_t new_len, int line, GitHunk *out) {
    TextHunkFind f = {.line = line, .out = out};
    git_diff_options opts = GIT_DIFF_OPTIONS_INIT;
    opts.context_lines = 0;
    git_diff_buffers(old_text ? old_text : "", old_text ? old_len : 0, "a",
                     new_text ? new_text : "", new_text ? new_len : 0, "b",
                     &opts, NULL, NULL, text_hunk_cb, NULL, &f);
    return f.found;
}

/* ── File contents at HEAD / in the index ──────────────────── */

static char *blob_copy(git_repository *repo, const git_oid *id, size_t *len) {
    git_blob *blob = NULL;
    if (git_blob_lookup(&blob, repo, id) != 0) return NULL;
    size_t n = (size_t)git_blob_rawsize(blob);
    char *out = malloc(n + 1);
    if (out) {
        memcpy(out, git_blob_rawcontent(blob), n);
        out[n] = '\0';
        if (len) *len = n;
    }
    git_blob_free(blob);
    return out;
}

char *git_head_content(GitState *gs, const char *filepath, size_t *len) {
    char rel[1024];
    if (!gs->repo_open || !git_relpath(gs, filepath, rel, sizeof rel)) return NULL;
    git_repository *repo = (git_repository *)gs->repo_handle;
    git_object *obj = NULL;
    char spec[1100];
    snprintf(spec, sizeof spec, "HEAD:%s", rel);
    if (git_revparse_single(&obj, repo, spec) != 0) return NULL;
    char *out = git_object_type(obj) == GIT_OBJECT_BLOB
                    ? blob_copy(repo, git_object_id(obj), len) : NULL;
    git_object_free(obj);
    return out;
}

char *git_index_content(GitState *gs, const char *filepath, size_t *len) {
    char rel[1024];
    if (!gs->repo_open || !git_relpath(gs, filepath, rel, sizeof rel)) return NULL;
    git_repository *repo = (git_repository *)gs->repo_handle;
    git_index *index = NULL;
    if (git_repository_index(&index, repo) != 0) return NULL;
    git_index_read(index, false);
    const git_index_entry *e = git_index_get_bypath(index, rel, 0);
    char *out = e ? blob_copy(repo, &e->id, len) : NULL;
    git_index_free(index);
    return out;
}

/* ── Staging ───────────────────────────────────────────────── */

static void set_err(char *err, size_t cap, const char *what) {
    const git_error *e = git_error_last();
    if (err && cap) snprintf(err, cap, "%s%s%s", what, e && e->message ? ": " : "",
                             e && e->message ? e->message : "");
}

typedef struct {
    int line;      /* 1-based line to look for */
    bool new_side; /* match on the hunk's new range (else old) */
    int matched;
} HunkPick;

static int pick_hunk_cb(const git_diff_hunk *h, void *payload) {
    HunkPick *p = payload;
    if (p->matched) return 1;
    int start = p->new_side ? h->new_start : h->old_start;
    int count = p->new_side ? h->new_lines : h->old_lines;
    /* a pure removal has no lines on one side; take the spot it sits at */
    bool hit = count > 0 ? (p->line >= start && p->line < start + count)
                         : (p->line == start || p->line == start + 1);
    if (!hit) return 1;          /* skip this hunk */
    p->matched++;
    return 0;                    /* apply it */
}

/* Count matching hunks first so "no change here" is reported, not applied. */
static int count_hunk_cb(const git_diff_delta *d, const git_diff_hunk *h, void *payload) {
    (void)d;
    HunkPick *p = payload;
    int start = p->new_side ? h->new_start : h->old_start;
    int count = p->new_side ? h->new_lines : h->old_lines;
    bool hit = count > 0 ? (p->line >= start && p->line < start + count)
                         : (p->line == start || p->line == start + 1);
    if (hit) p->matched++;
    return 0;
}

/* Zero-context hunks say whether the line really changed; the first changed
   line found there is what picks the hunk (with context) that gets applied. */
typedef struct { int line; bool new_side; int target; } ExactPick;

static int exact_hunk_cb(const git_diff_delta *d, const git_diff_hunk *h, void *payload) {
    (void)d;
    ExactPick *p = payload;
    if (p->target) return 0;
    int start = p->new_side ? h->new_start : h->old_start;
    int count = p->new_side ? h->new_lines : h->old_lines;
    if (count > 0 ? (p->line >= start && p->line < start + count) : p->line == (start > 0 ? start : 1))
        p->target = count > 0 ? p->line : (start > 0 ? start : 1);
    return 0;
}

static int apply_one_hunk(git_repository *repo, git_diff *exact, git_diff *diff, int line,
                          bool new_side, char *err, size_t cap) {
    ExactPick ex = {.line = line, .new_side = new_side};
    git_diff_foreach(exact, NULL, NULL, exact_hunk_cb, NULL, &ex);
    if (!ex.target) return 0;
    line = ex.target;
    HunkPick probe = {.line = line, .new_side = new_side};
    git_diff_foreach(diff, NULL, NULL, count_hunk_cb, NULL, &probe);
    if (!probe.matched) return 0;
    HunkPick pick = {.line = line, .new_side = new_side};
    git_apply_options ao = GIT_APPLY_OPTIONS_INIT;
    ao.hunk_cb = pick_hunk_cb;
    ao.payload = &pick;
    if (git_apply(repo, diff, GIT_APPLY_LOCATION_INDEX, &ao) != 0) {
        set_err(err, cap, "could not update the index");
        return -1;
    }
    return 1;
}

int git_stage_hunk(GitState *gs, const char *filepath, int line, char *err, size_t cap) {
    char rel[1024];
    if (!gs->repo_open || !git_relpath(gs, filepath, rel, sizeof rel)) {
        snprintf(err, cap, "not in a git work tree");
        return -1;
    }
    git_repository *repo = (git_repository *)gs->repo_handle;
    /* An untracked file has no hunks yet: stage it whole. */
    git_index *index = NULL;
    if (git_repository_index(&index, repo) != 0) { set_err(err, cap, "index"); return -1; }
    git_index_read(index, false);
    bool tracked = git_index_get_bypath(index, rel, 0) != NULL;
    git_index_free(index);
    if (!tracked) return git_stage_file(gs, filepath, err, cap) ? 1 : -1;

    git_diff_options opts = GIT_DIFF_OPTIONS_INIT;
    char *paths[] = {rel};
    opts.pathspec.strings = paths;
    opts.pathspec.count = 1;
    opts.flags = GIT_DIFF_DISABLE_PATHSPEC_MATCH;
    git_diff *diff = NULL, *exact = NULL;
    if (git_diff_index_to_workdir(&diff, repo, NULL, &opts) != 0) {
        set_err(err, cap, "diff failed");
        return -1;
    }
    opts.context_lines = 0;
    if (git_diff_index_to_workdir(&exact, repo, NULL, &opts) != 0) {
        git_diff_free(diff);
        set_err(err, cap, "diff failed");
        return -1;
    }
    int r = apply_one_hunk(repo, exact, diff, line + 1, true, err, cap);
    git_diff_free(exact);
    git_diff_free(diff);
    return r;
}

/* Map a work-tree line (0-based) to the index version of the file, using
   the zero-context hunks between them. */
static int workdir_line_to_index(git_repository *repo, const char *rel, int line) {
    git_diff_options opts = GIT_DIFF_OPTIONS_INIT;
    opts.context_lines = 0;
    char *paths[] = {(char *)rel};
    opts.pathspec.strings = paths;
    opts.pathspec.count = 1;
    opts.flags = GIT_DIFF_DISABLE_PATHSPEC_MATCH;
    git_diff *diff = NULL;
    if (git_diff_index_to_workdir(&diff, repo, NULL, &opts) != 0) return line;
    int mapped = line;
    git_patch *patch = NULL;
    if (git_diff_num_deltas(diff) > 0 && git_patch_from_diff(&patch, diff, 0) == 0 && patch) {
        int shift = 0;
        for (size_t h = 0; h < git_patch_num_hunks(patch); h++) {
            const git_diff_hunk *hk = NULL;
            size_t lines;
            if (git_patch_get_hunk(&hk, &lines, patch, h) != 0) continue;
            /* 0-based first line of each side (an empty side names the line
               it follows, so its first line is that number) */
            int old0 = hk->old_lines ? hk->old_start - 1 : hk->old_start;
            int new0 = hk->new_lines ? hk->new_start - 1 : hk->new_start;
            if (hk->new_lines > 0 && line >= new0 && line < new0 + hk->new_lines) {
                int off = line - new0;
                if (off >= hk->old_lines) off = hk->old_lines > 0 ? hk->old_lines - 1 : 0;
                shift = old0 + off - line;
                break;
            }
            if (line < new0 + hk->new_lines) break;
            shift = (old0 + hk->old_lines) - (new0 + hk->new_lines);
        }
        mapped = line + shift;
        git_patch_free(patch);
    }
    git_diff_free(diff);
    return mapped < 0 ? 0 : mapped;
}

int git_unstage_hunk(GitState *gs, const char *filepath, int line, char *err, size_t cap) {
    char rel[1024];
    if (!gs->repo_open || !git_relpath(gs, filepath, rel, sizeof rel)) {
        snprintf(err, cap, "not in a git work tree");
        return -1;
    }
    git_repository *repo = (git_repository *)gs->repo_handle;
    git_object *head = NULL;
    git_tree *tree = NULL;
    if (git_revparse_single(&head, repo, "HEAD^{tree}") == 0) tree = (git_tree *)head;
    if (!tree) {   /* nothing committed yet: unstaging means removing the file */
        return git_unstage_file(gs, filepath, err, cap) ? 1 : -1;
    }
    git_diff_options opts = GIT_DIFF_OPTIONS_INIT;
    char *paths[] = {rel};
    opts.pathspec.strings = paths;
    opts.pathspec.count = 1;
    opts.flags = GIT_DIFF_DISABLE_PATHSPEC_MATCH | GIT_DIFF_REVERSE;
    git_diff *diff = NULL;
    /* reversed HEAD→index is index→HEAD; applying a hunk of it to the index
       takes that change back out. Its old side is the index. */
    if (git_diff_tree_to_index(&diff, repo, tree, NULL, &opts) != 0) {
        git_object_free(head);
        set_err(err, cap, "diff failed");
        return -1;
    }
    git_diff *exact = NULL;
    opts.context_lines = 0;
    if (git_diff_tree_to_index(&exact, repo, tree, NULL, &opts) != 0) {
        git_diff_free(diff);
        git_object_free(head);
        set_err(err, cap, "diff failed");
        return -1;
    }
    int index_line = workdir_line_to_index(repo, rel, line);
    int r = apply_one_hunk(repo, exact, diff, index_line + 1, false, err, cap);
    git_diff_free(exact);
    git_diff_free(diff);
    git_object_free(head);
    return r;
}

bool git_stage_file(GitState *gs, const char *filepath, char *err, size_t cap) {
    char rel[1024];
    if (!gs->repo_open || !git_relpath(gs, filepath, rel, sizeof rel)) {
        snprintf(err, cap, "not in a git work tree");
        return false;
    }
    git_repository *repo = (git_repository *)gs->repo_handle;
    git_index *index = NULL;
    if (git_repository_index(&index, repo) != 0) { set_err(err, cap, "index"); return false; }
    git_index_read(index, false);
    char full[PATH_MAX];
    snprintf(full, sizeof full, "%s%s", git_repository_workdir(repo), rel);
    FILE *f = fopen(full, "r");
    int rc = f ? git_index_add_bypath(index, rel) : git_index_remove_bypath(index, rel);
    if (f) fclose(f);
    bool ok = rc == 0 && git_index_write(index) == 0;
    if (!ok) set_err(err, cap, "could not stage");
    git_index_free(index);
    return ok;
}

bool git_unstage_file(GitState *gs, const char *filepath, char *err, size_t cap) {
    char rel[1024];
    if (!gs->repo_open || !git_relpath(gs, filepath, rel, sizeof rel)) {
        snprintf(err, cap, "not in a git work tree");
        return false;
    }
    git_repository *repo = (git_repository *)gs->repo_handle;
    git_object *head = NULL;
    char *paths[] = {rel};
    git_strarray spec = {paths, 1};
    int rc;
    if (git_revparse_single(&head, repo, "HEAD") == 0) {
        rc = git_reset_default(repo, head, &spec);
        git_object_free(head);
    } else {
        git_index *index = NULL;
        rc = git_repository_index(&index, repo);
        if (rc == 0) {
            rc = git_index_remove_bypath(index, rel);
            if (rc == 0) rc = git_index_write(index);
            git_index_free(index);
        }
    }
    if (rc != 0) set_err(err, cap, "could not unstage");
    return rc == 0;
}

int git_staged_count(GitState *gs) {
    if (!gs->repo_open) return 0;
    git_status_options opts = GIT_STATUS_OPTIONS_INIT;
    opts.show = GIT_STATUS_SHOW_INDEX_ONLY;
    git_status_list *list = NULL;
    if (git_status_list_new(&list, (git_repository *)gs->repo_handle, &opts) != 0) return 0;
    int n = (int)git_status_list_entrycount(list);
    git_status_list_free(list);
    return n;
}

/* ── Commit ────────────────────────────────────────────────── */

bool git_commit_index(GitState *gs, const char *message, char short_sha[8], char *err, size_t cap) {
    if (!gs->repo_open) { snprintf(err, cap, "not in a git repository"); return false; }
    if (!message || !message[0]) { snprintf(err, cap, "empty commit message"); return false; }
    git_repository *repo = (git_repository *)gs->repo_handle;
    git_index *index = NULL;
    git_oid tree_id, commit_id;
    git_tree *tree = NULL;
    git_commit *parent = NULL;
    git_signature *sig = NULL;
    git_object *head = NULL;
    bool ok = false;
    if (git_repository_index(&index, repo) != 0) { set_err(err, cap, "index"); return false; }
    git_index_read(index, false);
    if (git_index_has_conflicts(index)) {
        snprintf(err, cap, "resolve the merge conflicts first");
        goto out;
    }
    if (git_index_write_tree(&tree_id, index) != 0) { set_err(err, cap, "write tree"); goto out; }
    if (git_revparse_single(&head, repo, "HEAD^{commit}") == 0) parent = (git_commit *)head;
    if (parent && git_oid_equal(&tree_id, git_commit_tree_id(parent))) {
        snprintf(err, cap, "nothing staged");
        goto out;
    }
    if (git_signature_default(&sig, repo) != 0) {
        snprintf(err, cap, "set user.name and user.email (git config) first");
        goto out;
    }
    if (git_tree_lookup(&tree, repo, &tree_id) != 0) { set_err(err, cap, "tree"); goto out; }
    /* Git stores messages with a trailing newline */
    char msg[4096];
    snprintf(msg, sizeof msg, "%s%s", message, message[strlen(message) - 1] == '\n' ? "" : "\n");
    const git_commit *parents[1] = {parent};
    if (git_commit_create(&commit_id, repo, "HEAD", sig, sig, NULL, msg, tree,
                          parent ? 1 : 0, parents) != 0) {
        set_err(err, cap, "commit failed");
        goto out;
    }
    if (short_sha) {
        char hex[41];
        git_oid_tostr(hex, sizeof hex, &commit_id);
        memcpy(short_sha, hex, 7);
        short_sha[7] = '\0';
    }
    ok = true;
out:
    git_signature_free(sig);
    git_tree_free(tree);
    git_object_free(head);
    git_index_free(index);
    return ok;
}

/* ── Branches ──────────────────────────────────────────────── */

int git_list_branches(GitState *gs, char (*names)[128], int cap) {
    if (!gs->repo_open) return 0;
    git_branch_iterator *it = NULL;
    if (git_branch_iterator_new(&it, (git_repository *)gs->repo_handle, GIT_BRANCH_LOCAL) != 0)
        return 0;
    int n = 0;
    git_reference *ref = NULL;
    git_branch_t type;
    while (n < cap && git_branch_next(&ref, &type, it) == 0) {
        const char *name = NULL;
        if (git_branch_name(&name, ref) == 0 && name)
            snprintf(names[n++], 128, "%s", name);
        git_reference_free(ref);
    }
    git_branch_iterator_free(it);
    return n;
}

/* Tracked or staged changes that a checkout could overwrite. */
static int dirty_count(git_repository *repo) {
    git_status_options opts = GIT_STATUS_OPTIONS_INIT;
    opts.show = GIT_STATUS_SHOW_INDEX_AND_WORKDIR;
    opts.flags = 0;   /* untracked files are not counted */
    git_status_list *list = NULL;
    if (git_status_list_new(&list, repo, &opts) != 0) return -1;
    int n = (int)git_status_list_entrycount(list);
    git_status_list_free(list);
    return n;
}

static bool checkout_ref(git_repository *repo, const char *refname, char *err, size_t cap) {
    git_object *target = NULL;
    if (git_revparse_single(&target, repo, refname) != 0) {
        set_err(err, cap, "no such branch");
        return false;
    }
    git_checkout_options co = GIT_CHECKOUT_OPTIONS_INIT;
    co.checkout_strategy = GIT_CHECKOUT_SAFE;
    bool ok = git_checkout_tree(repo, target, &co) == 0 &&
              git_repository_set_head(repo, refname) == 0;
    if (!ok) set_err(err, cap, "checkout failed");
    git_object_free(target);
    return ok;
}

bool git_switch_branch(GitState *gs, const char *name, char *err, size_t cap) {
    if (!gs->repo_open || !name || !name[0]) { snprintf(err, cap, "no branch"); return false; }
    git_repository *repo = (git_repository *)gs->repo_handle;
    int dirty = dirty_count(repo);
    if (dirty != 0) {
        snprintf(err, cap, dirty < 0 ? "could not read the status"
                                     : "commit or discard your %d changed file%s first",
                 dirty, dirty == 1 ? "" : "s");
        return false;
    }
    char ref[300];
    snprintf(ref, sizeof ref, "refs/heads/%s", name);
    if (!checkout_ref(repo, ref, err, cap)) return false;
    git_refresh_branch(gs);
    return true;
}

bool git_create_branch(GitState *gs, const char *name, char *err, size_t cap) {
    if (!gs->repo_open || !name || !name[0]) { snprintf(err, cap, "no name"); return false; }
    git_repository *repo = (git_repository *)gs->repo_handle;
    char ref[300];
    snprintf(ref, sizeof ref, "refs/heads/%s", name);
    int valid = 0;
    if (git_reference_name_is_valid(&valid, ref) != 0 || !valid) {
        snprintf(err, cap, "'%s' is not a valid branch name", name);
        return false;
    }
    git_object *head = NULL;
    if (git_revparse_single(&head, repo, "HEAD^{commit}") != 0) {
        snprintf(err, cap, "make a first commit before branching");
        return false;
    }
    git_reference *branch = NULL;
    int rc = git_branch_create(&branch, repo, name, (git_commit *)head, 0);
    git_object_free(head);
    if (rc != 0) { set_err(err, cap, "could not create the branch"); return false; }
    git_reference_free(branch);
    /* same commit, so switching never touches files */
    rc = git_repository_set_head(repo, ref);
    if (rc != 0) { set_err(err, cap, "could not switch"); return false; }
    git_refresh_branch(gs);
    return true;
}

/* ── Log — commit history ──────────────────────────────────── */

/* Blob id of rel in a commit's tree; false when absent. */
static bool entry_id_at(git_commit *commit, const char *rel, git_oid *out) {
    git_tree *tree = NULL;
    git_tree_entry *entry = NULL;
    bool found = false;
    if (git_commit_tree(&tree, commit) == 0 &&
        git_tree_entry_bypath(&entry, tree, rel) == 0) {
        git_oid_cpy(out, git_tree_entry_id(entry));
        found = true;
    }
    git_tree_entry_free(entry);
    git_tree_free(tree);
    return found;
}

/* Did this commit change rel compared with its first parent? */
static bool commit_touches(git_commit *commit, const char *rel) {
    git_oid mine, theirs;
    bool have_mine = entry_id_at(commit, rel, &mine);
    git_commit *parent = NULL;
    if (git_commit_parentcount(commit) == 0 || git_commit_parent(&parent, commit, 0) != 0)
        return have_mine;
    bool have_theirs = entry_id_at(parent, rel, &theirs);
    git_commit_free(parent);
    if (have_mine != have_theirs) return true;
    return have_mine && !git_oid_equal(&mine, &theirs);
}

void git_refresh_log(GitState *gs, const char *filepath) {
    gs->commit_count = 0;
    if (!gs->repo_open) return;
    /* With a file, list only the commits that changed it. */
    char rel[1024];
    bool filter = filepath && git_relpath(gs, filepath, rel, sizeof rel);
    int scanned = 0;

    git_repository *repo = (git_repository *)gs->repo_handle;
    git_revwalk *walker = NULL;

    if (git_revwalk_new(&walker, repo) != 0) return;

    git_revwalk_sorting(walker, GIT_SORT_TOPOLOGICAL | GIT_SORT_TIME);
    git_revwalk_push_head(walker);

    git_oid oid;
    while (git_revwalk_next(&oid, walker) == 0 &&
           gs->commit_count < GIT_MAX_COMMITS) {
        git_commit *commit = NULL;
        if (git_commit_lookup(&commit, repo, &oid) != 0) continue;
        if (filter && (++scanned > 20000 || !commit_touches(commit, rel))) {
            git_commit_free(commit);
            if (scanned > 20000) break;
            continue;
        }

        GitCommit *gc = &gs->commits[gs->commit_count];

        git_oid_tostr(gc->sha, sizeof(gc->sha), &oid);
        memcpy(gc->short_sha, gc->sha, 7);
        gc->short_sha[7] = '\0';

        const char *msg = git_commit_message(commit);
        if (msg) {
            const char *nl = strchr(msg, '\n');
            int mlen = nl ? (int)(nl - msg) : (int)strlen(msg);
            if (mlen >= (int)sizeof(gc->message))
                mlen = (int)sizeof(gc->message) - 1;
            memcpy(gc->message, msg, mlen);
            gc->message[mlen] = '\0';
        }

        const git_signature *sig = git_commit_author(commit);
        if (sig && sig->name)
            snprintf(gc->author, sizeof(gc->author), "%s", sig->name);

        gc->date = (sig) ? sig->when.time : 0;

        gs->commit_count++;
        git_commit_free(commit);
    }

    git_revwalk_free(walker);
}

/* ── File at commit ────────────────────────────────────────── */

char *git_file_at_commit(GitState *gs, const char *filepath,
                         const char *sha) {
    if (!gs->repo_open || !filepath || !sha) return NULL;

    git_repository *repo = (git_repository *)gs->repo_handle;
    git_oid oid;
    if (git_oid_fromstr(&oid, sha) != 0) return NULL;

    git_commit *commit = NULL;
    if (git_commit_lookup(&commit, repo, &oid) != 0) return NULL;

    git_tree *tree = NULL;
    if (git_commit_tree(&tree, commit) != 0) {
        git_commit_free(commit);
        return NULL;
    }

    git_tree_entry *entry = NULL;
    char rel[1024];
    if (!git_relpath(gs, filepath, rel, sizeof rel) ||
        git_tree_entry_bypath(&entry, tree, rel) != 0) {
        git_tree_free(tree);
        git_commit_free(commit);
        return NULL;
    }

    git_blob *blob = NULL;
    if (git_blob_lookup(&blob, repo, git_tree_entry_id(entry)) != 0) {
        git_tree_entry_free(entry);
        git_tree_free(tree);
        git_commit_free(commit);
        return NULL;
    }

    size_t content_size = git_blob_rawsize(blob);
    const char *content = (const char *)git_blob_rawcontent(blob);

    char *result = malloc(content_size + 1);
    if (result) {
        memcpy(result, content, content_size);
        result[content_size] = '\0';
    }

    git_blob_free(blob);
    git_tree_entry_free(entry);
    git_tree_free(tree);
    git_commit_free(commit);

    return result;
}

/* ── Blame ─────────────────────────────────────────────────── */

void git_refresh_blame(GitState *gs, const char *filepath) {
    gs->blame_count = 0;
    if (!gs->repo_open || !filepath) return;

    git_repository *repo = (git_repository *)gs->repo_handle;
    git_blame *blame = NULL;

    git_blame_options opts = GIT_BLAME_OPTIONS_INIT;

    char rel[1024];
    if (!git_relpath(gs, filepath, rel, sizeof rel) ||
        git_blame_file(&blame, repo, rel, &opts) != 0)
        return;

    uint32_t hunk_count = git_blame_get_hunk_count(blame);

    for (uint32_t i = 0; i < hunk_count && gs->blame_count < GIT_MAX_BLAME_LINES; i++) {
        const git_blame_hunk *hunk = git_blame_get_hunk_byindex(blame, i);
        if (!hunk) continue;

        for (size_t line = hunk->final_start_line_number;
             line < hunk->final_start_line_number + hunk->lines_in_hunk &&
             gs->blame_count < GIT_MAX_BLAME_LINES;
             line++) {

            GitBlameLine *bl = &gs->blame[gs->blame_count];

            git_oid_tostr(bl->sha, sizeof(bl->sha), &hunk->final_commit_id);

            if (hunk->final_signature && hunk->final_signature->name)
                snprintf(bl->author, sizeof(bl->author), "%s",
                         hunk->final_signature->name);
            else
                snprintf(bl->author, sizeof(bl->author), "unknown");

            bl->date = hunk->final_signature ? hunk->final_signature->when.time : 0;

            git_commit *commit = NULL;
            if (git_commit_lookup(&commit, repo, &hunk->final_commit_id) == 0) {
                const char *msg = git_commit_message(commit);
                if (msg) {
                    const char *nl = strchr(msg, '\n');
                    int mlen = nl ? (int)(nl - msg) : (int)strlen(msg);
                    if (mlen >= (int)sizeof(bl->summary))
                        mlen = (int)sizeof(bl->summary) - 1;
                    memcpy(bl->summary, msg, mlen);
                    bl->summary[mlen] = '\0';
                }
                git_commit_free(commit);
            }

            gs->blame_count++;
        }
    }

    git_blame_free(blame);
}

const char *git_workdir(GitState *gs) {
    if (!gs->repo_open || !gs->repo_handle) return NULL;
    return git_repository_workdir((git_repository *)gs->repo_handle);
}

int git_status_scan(GitState *gs, GitFileStatus **out) {
    *out = NULL;
    if (!gs->repo_open || !gs->repo_handle) return -1;
    git_repository *repo = (git_repository *)gs->repo_handle;
    git_status_options opts = GIT_STATUS_OPTIONS_INIT;
    opts.show = GIT_STATUS_SHOW_INDEX_AND_WORKDIR;
    opts.flags = GIT_STATUS_OPT_INCLUDE_UNTRACKED | GIT_STATUS_OPT_RECURSE_UNTRACKED_DIRS |
                 GIT_STATUS_OPT_RENAMES_HEAD_TO_INDEX;
    git_status_list *list = NULL;
    if (git_status_list_new(&list, repo, &opts) != 0) return -1;
    size_t n = git_status_list_entrycount(list);
    GitFileStatus *arr = n ? calloc(n, sizeof(GitFileStatus)) : NULL;
    if (n && !arr) {
        git_status_list_free(list);
        return -1;
    }
    int count = 0;
    for (size_t i = 0; i < n; i++) {
        const git_status_entry *e = git_status_byindex(list, i);
        if (!e) continue;
        const git_diff_delta *d = e->index_to_workdir ? e->index_to_workdir : e->head_to_index;
        if (!d) continue;
        const char *path = d->new_file.path ? d->new_file.path : d->old_file.path;
        if (!path) continue;
        unsigned f = 0, st = e->status;
        if (st & (GIT_STATUS_WT_MODIFIED | GIT_STATUS_WT_TYPECHANGE)) f |= GFS_MODIFIED;
        if (st & GIT_STATUS_WT_NEW) f |= GFS_UNTRACKED;
        if (st & (GIT_STATUS_WT_DELETED | GIT_STATUS_INDEX_DELETED)) f |= GFS_DELETED;
        if (st & (GIT_STATUS_INDEX_NEW | GIT_STATUS_INDEX_MODIFIED | GIT_STATUS_INDEX_DELETED |
                  GIT_STATUS_INDEX_RENAMED | GIT_STATUS_INDEX_TYPECHANGE)) f |= GFS_STAGED;
        if (st & (GIT_STATUS_INDEX_RENAMED | GIT_STATUS_WT_RENAMED)) f |= GFS_RENAMED;
        if (st & GIT_STATUS_CONFLICTED) f |= GFS_CONFLICT;
        if (st & GIT_STATUS_IGNORED) f |= GFS_IGNORED;
        snprintf(arr[count].path, sizeof(arr[count].path), "%s", path);
        arr[count].flags = f;
        count++;
    }
    git_status_list_free(list);
    *out = arr;
    return count;
}

#else /* !HAS_LIBGIT2 */
/* ══════════════════════════════════════════════════════════════
   No-op stubs when libgit2 is not available.
   The editor works fine without git features — no diff gutter,
   no blame, no timeline, no branch display.
   ══════════════════════════════════════════════════════════════ */

bool git_state_init(GitState *gs, const char *workdir) {
    (void)workdir;
    memset(gs, 0, sizeof(*gs));
    gs->repo_open = false;
    return false;
}

void git_state_free(GitState *gs) {
    gs->repo_open = false;
}

void git_refresh_branch(GitState *gs) {
    gs->branch[0] = '\0';
}

void git_refresh_diff(GitState *gs, const char *filepath) {
    (void)filepath;
    gs->diff_count = 0;
}

void git_refresh_log(GitState *gs, const char *filepath) {
    (void)filepath;
    gs->commit_count = 0;
}

char *git_file_at_commit(GitState *gs, const char *filepath,
                         const char *sha) {
    (void)gs; (void)filepath; (void)sha;
    return NULL;
}

void git_refresh_blame(GitState *gs, const char *filepath) {
    (void)filepath;
    gs->blame_count = 0;
}

const char *git_workdir(GitState *gs) {
    (void)gs;
    return NULL;
}

int git_status_scan(GitState *gs, GitFileStatus **out) {
    (void)gs;
    *out = NULL;
    return -1;
}

#define NO_GIT(err, cap) do { if ((err) && (cap)) snprintf((err), (cap), "built without git support"); } while (0)

bool git_relpath(GitState *gs, const char *filepath, char *out, size_t cap) {
    (void)gs; (void)filepath; (void)out; (void)cap;
    return false;
}
void git_diff_texts(GitState *gs, const char *a, size_t al, const char *b, size_t bl) {
    (void)a; (void)al; (void)b; (void)bl;
    gs->diff_count = 0;
}
char *git_head_content(GitState *gs, const char *f, size_t *len) { (void)gs; (void)f; (void)len; return NULL; }
char *git_index_content(GitState *gs, const char *f, size_t *len) { (void)gs; (void)f; (void)len; return NULL; }
int git_stage_hunk(GitState *gs, const char *f, int line, char *err, size_t cap) {
    (void)gs; (void)f; (void)line; NO_GIT(err, cap); return -1;
}
int git_unstage_hunk(GitState *gs, const char *f, int line, char *err, size_t cap) {
    (void)gs; (void)f; (void)line; NO_GIT(err, cap); return -1;
}
bool git_stage_file(GitState *gs, const char *f, char *err, size_t cap) {
    (void)gs; (void)f; NO_GIT(err, cap); return false;
}
bool git_unstage_file(GitState *gs, const char *f, char *err, size_t cap) {
    (void)gs; (void)f; NO_GIT(err, cap); return false;
}
int git_staged_count(GitState *gs) { (void)gs; return 0; }
bool git_text_hunk_at(const char *a, size_t al, const char *b, size_t bl, int line, GitHunk *out) {
    (void)a; (void)al; (void)b; (void)bl; (void)line; (void)out;
    return false;
}
bool git_commit_index(GitState *gs, const char *m, char sha[8], char *err, size_t cap) {
    (void)gs; (void)m; (void)sha; NO_GIT(err, cap); return false;
}
int git_list_branches(GitState *gs, char (*names)[128], int cap) {
    (void)gs; (void)names; (void)cap; return 0;
}
bool git_switch_branch(GitState *gs, const char *n, char *err, size_t cap) {
    (void)gs; (void)n; NO_GIT(err, cap); return false;
}
bool git_create_branch(GitState *gs, const char *n, char *err, size_t cap) {
    (void)gs; (void)n; NO_GIT(err, cap); return false;
}

#endif /* HAS_LIBGIT2 */

/* ══════════════════════════════════════════════════════════════
   Query — works regardless of libgit2 presence
   ══════════════════════════════════════════════════════════════ */

GitDiffStatus git_line_diff_status(GitState *gs, int line) {
    for (int i = 0; i < gs->diff_count; i++) {
        if (gs->diff[i].line == line)
            return gs->diff[i].status;
    }
    return GIT_DIFF_NONE;
}
