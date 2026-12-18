/* libgit2 integration test: needs -DHAS_LIBGIT2 -lgit2 */
#include "../core/git.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void sh(const char *cmd) { int rc = system(cmd); assert(rc == 0); }

int main(void) {
#ifndef HAS_LIBGIT2
    puts("git test skipped (built without libgit2)"); return 0;
#else
    char dir[] = "/tmp/forge_git_XXXXXX"; assert(mkdtemp(dir));
    char cmd[1024];
    snprintf(cmd, sizeof cmd,
        "cd %s && git init -q -b main . && git config user.email t@t && git config user.name T && "
        "printf 'one\\ntwo\\n' > a.c && git add a.c && git commit -qm first && "
        "printf 'one\\ntwo\\nthree\\n' > a.c && git commit -qam second", dir);
    sh(cmd);

    GitState gs;
    memset(&gs, 0, sizeof gs);
    git_state_free(&gs);                       /* zeroed free must not unbalance libgit2 */
    assert(!git_state_init(&gs, "/tmp"));      /* not a repo: false, balanced */
    git_state_free(&gs);

    assert(git_state_init(&gs, dir) && gs.repo_open);
    assert(strcmp(gs.branch, "main") == 0);

    char path[512]; snprintf(path, sizeof path, "%s/a.c", dir);
    git_refresh_log(&gs, path);
    assert(gs.commit_count == 2 && strcmp(gs.commits[0].message, "second") == 0);

    char *old = git_file_at_commit(&gs, path, gs.commits[1].sha);
    assert(old && strcmp(old, "one\ntwo\n") == 0); free(old);

    /* A file that did not exist at a commit yields NULL (timeline restore
       reports it instead of blanking the buffer). */
    char missing[512]; snprintf(missing, sizeof missing, "%s/not-there.c", dir);
    assert(git_file_at_commit(&gs, missing, gs.commits[1].sha) == NULL);

    git_refresh_blame(&gs, path);
    assert(gs.blame_count == 3);

    snprintf(cmd, sizeof cmd, "printf 'one\\nTWO\\nthree\\nfour\\n' > %s", path); sh(cmd);
    git_refresh_diff(&gs, path);
    assert(gs.diff_count > 0);
    assert(git_line_diff_status(&gs, 3) == GIT_DIFF_ADDED);
    assert(git_line_diff_status(&gs, 1) == GIT_DIFF_MODIFIED);   /* two → TWO */
    assert(git_line_diff_status(&gs, 0) == GIT_DIFF_NONE);

    /* relative paths, including a missing file in a real folder */
    char rel[256];
    assert(git_relpath(&gs, path, rel, sizeof rel) && strcmp(rel, "a.c") == 0);
    assert(git_relpath(&gs, missing, rel, sizeof rel) && strcmp(rel, "not-there.c") == 0);
    assert(!git_relpath(&gs, "/etc/passwd", rel, sizeof rel));

    /* buffer diffs: line numbers index the new text */
    git_diff_texts(&gs, "a\nb\nc\n", 6, "a\nc\nd\n", 6);
    assert(git_line_diff_status(&gs, 0) == GIT_DIFF_DELETED);   /* b removed after a */
    assert(git_line_diff_status(&gs, 2) == GIT_DIFF_ADDED);

    /* ── hunk staging on a file with two separate changes ── */
    char big[512]; snprintf(big, sizeof big, "%s/b.txt", dir);
    snprintf(cmd, sizeof cmd, "cd %s && seq 1 30 > b.txt && git add b.txt && git commit -qm nums && "
             "sed -i -e 's/^3$/THREE/' -e 's/^27$/TWENTY-SEVEN/' b.txt", dir);
    sh(cmd);
    char err[256];
    assert(git_stage_hunk(&gs, big, 15, err, sizeof err) == 0);  /* nothing changed there */
    assert(git_stage_hunk(&gs, big, 4, err, sizeof err) == 0);   /* context of a change, not a change */
    assert(git_stage_hunk(&gs, big, 26, err, sizeof err) == 1);  /* line 27 */
    size_t len = 0;
    char *idx = git_index_content(&gs, big, &len);
    assert(idx && strstr(idx, "TWENTY-SEVEN") && !strstr(idx, "THREE"));
    free(idx);
    char *head = git_head_content(&gs, big, &len);
    assert(head && strstr(head, "\n27\n")); free(head);
    snprintf(cmd, sizeof cmd, "grep -q THREE %s && grep -q TWENTY-SEVEN %s", big, big);
    sh(cmd);                                                       /* work tree untouched */
    assert(git_staged_count(&gs) == 1);
    /* stage the other one too, then take the first back out */
    assert(git_stage_hunk(&gs, big, 2, err, sizeof err) == 1);
    assert(git_unstage_hunk(&gs, big, 26, err, sizeof err) == 1);
    idx = git_index_content(&gs, big, &len);
    assert(idx && strstr(idx, "THREE") && !strstr(idx, "TWENTY-SEVEN"));
    free(idx);
    assert(git_unstage_hunk(&gs, big, 2, err, sizeof err) == 1);
    assert(git_staged_count(&gs) == 0);

    /* ── commit ── */
    assert(!git_commit_index(&gs, "nothing", NULL, err, sizeof err));
    assert(strcmp(err, "nothing staged") == 0);
    assert(git_stage_file(&gs, big, err, sizeof err));
    char sha[8];
    assert(git_commit_index(&gs, "update numbers", sha, err, sizeof err));
    assert(strlen(sha) == 7);
    git_refresh_log(&gs, big);                 /* only commits that touched b.txt */
    assert(gs.commit_count == 2 && strcmp(gs.commits[0].message, "update numbers") == 0);
    git_refresh_log(&gs, path);
    assert(gs.commit_count == 2 && strcmp(gs.commits[0].message, "second") == 0);

    /* ── branches ── */
    assert(git_create_branch(&gs, "feature", err, sizeof err));
    assert(strcmp(gs.branch, "feature") == 0);
    assert(!git_create_branch(&gs, "bad..name", err, sizeof err));
    snprintf(cmd, sizeof cmd, "cd %s && echo extra >> b.txt && git commit -qam extra", dir); sh(cmd);
    char names[8][128];
    assert(git_list_branches(&gs, names, 8) == 2);
    snprintf(cmd, sizeof cmd, "echo dirty >> %s", path); sh(cmd);
    assert(!git_switch_branch(&gs, "main", err, sizeof err));   /* tracked change */
    assert(strstr(err, "1 changed file"));
    snprintf(cmd, sizeof cmd, "cd %s && git checkout -q a.c && touch untracked.txt", dir); sh(cmd);
    assert(git_switch_branch(&gs, "main", err, sizeof err));    /* untracked is fine */
    assert(strcmp(gs.branch, "main") == 0);
    snprintf(cmd, sizeof cmd, "! grep -q extra %s", big); sh(cmd);

    git_state_free(&gs);
    assert(git_state_init(&gs, dir));          /* re-open after free works */
    git_state_free(&gs);
    snprintf(cmd, sizeof cmd, "rm -rf %s", dir); sh(cmd);
    puts("git ok"); return 0;
#endif
}
