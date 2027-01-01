#define _POSIX_C_SOURCE 200809L
#ifdef NDEBUG
#undef NDEBUG
#endif

#include "ide/git.h"
#include "ide/project.h"
#include "platform/path.h"

#include <assert.h>
#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include "../test_tool.h"
#include <unistd.h>

#include "../test_support.h"

#ifdef WSAP_HAS_LIBGIT2
static void check_blame_buffer(const wsap_git_blame_source *source, const char *text,
                               const char *expected, const char *first, const char *second)
{
    /* Each character denotes the expected commit, or '-' for no attribution. */
    for (size_t i = 0; expected[i]; ++i) {
        wsap_git_blame bl;
        wsap_git_err err = wsap_git_blame_buffer(source, text, strlen(text), i + 1, &bl);
        if (expected[i] == '-') {
            assert(err == WSAP_GIT_ERR_NOT_FOUND);
            assert(!bl.hash[0] && !bl.author && !bl.summary);
        } else {
            assert(err == WSAP_GIT_OK && bl.line == i + 1);
            assert(!strcmp(bl.hash, expected[i] == '1' ? first : second));
            assert(!strncmp(bl.short_hash, bl.hash, 7));
            assert(!strcmp(bl.author, "Test User") && !strcmp(bl.email, "test@example.com"));
            assert(!strcmp(bl.summary, expected[i] == '1' ? "Initial commit" : "Second commit"));
            wsap_git_blame_free(&bl);
        }
    }
}

static char *read_file(const char *path)
{
    FILE *fp = fopen(path, "rb");
    assert(fp != NULL);
    assert(fseek(fp, 0, SEEK_END) == 0);
    long sz = ftell(fp);
    assert(sz >= 0 && fseek(fp, 0, SEEK_SET) == 0);
    char *buf = malloc((size_t)sz + 1);
    assert(buf != NULL);
    size_t n = sz > 0 ? fread(buf, 1, (size_t)sz, fp) : 0;
    assert(n == (size_t)sz);
    buf[n] = '\0';
    fclose(fp);
    return buf;
}

static bool has_status_path(const wsap_git_status_entry *entries, size_t count,
                            const char *path, uint32_t must_have_flags)
{
    for (size_t i = 0; i < count; i++) {
        if (strcmp(entries[i].path, path) == 0 &&
            (entries[i].status_flags & must_have_flags) == must_have_flags) {
            return true;
        }
    }
    return false;
}

/* Counts the hunks Git writes, to compare with the numbers of the model. */
static size_t count_patch_hunks(wsap_git *repo, const char *path, bool staged)
{
    wsap_git_diff patch;
    assert(wsap_git_diff_file(repo, path, staged, &patch) == WSAP_GIT_OK);
    size_t count = 0;
    for (const char *p = patch.patch; (p = strstr(p, "\n@@ ")); ++p) ++count;
    wsap_git_diff_free(&patch);
    return count;
}

static bool cancel_after_first(void *data)
{
    unsigned *calls = data;
    return ++*calls > 1;
}

static void test_file_history(const char *root)
{
    char dir[PATH_MAX], file[PATH_MAX], other[PATH_MAX], old_head[41];
    test_path_join(dir, sizeof(dir), root, "file-history");
    test_path_join(file, sizeof(file), dir, "old.c");
    test_path_join(other, sizeof(other), dir, "other.c");
    test_mkdir_p(dir);
    test_git_init(dir);
    wsap_git *repo = NULL;
    assert(wsap_git_open(dir, &repo) == WSAP_GIT_OK);
    test_write_string(other, "original\n");
    assert(wsap_git_stage_all(repo) == WSAP_GIT_OK);
    assert(wsap_git_commit(repo, "Unrelated", false, NULL) == WSAP_GIT_OK);
    test_write_string(file, "original\n");
    assert(wsap_git_stage_all(repo) == WSAP_GIT_OK);
    assert(wsap_git_commit(repo, "Create\n\nBody with café", false, old_head) == WSAP_GIT_OK);
    test_run_tool(dir, (const char *const[]){ "git", "mv", "old.c", "new.c", NULL });
    assert(wsap_git_commit(repo, "Rename", false, NULL) == WSAP_GIT_OK);
    test_path_join(file, sizeof(file), dir, "new.c");
    test_write_string(file, "updated\n");
    assert(wsap_git_stage_all(repo) == WSAP_GIT_OK);
    assert(wsap_git_commit(repo, "Edit", false, NULL) == WSAP_GIT_OK);
    test_write_string(other, "unrelated\n");
    assert(wsap_git_stage_all(repo) == WSAP_GIT_OK);
    assert(wsap_git_commit(repo, "Other edit", false, NULL) == WSAP_GIT_OK);

    wsap_git_history_query query = {.path = "new.c"};
    wsap_git_commit_info *rows = NULL;
    size_t count = 0;
    assert(wsap_git_read_history(repo, &query, 10, &rows, &count) == WSAP_GIT_OK);
    assert(count == 3 && !strcmp(rows[0].summary, "Edit"));
    assert(!strcmp(rows[1].summary, "Rename") && !strcmp(rows[2].hash, old_head));
    assert(!strcmp(rows[2].author, "Test User") && !strcmp(rows[2].body, "Body with café"));
    wsap_git_commits_free(rows, count);

    assert(wsap_git_read_history(repo, &query, 1, &rows, &count) == WSAP_GIT_OK);
    assert(count == 1 && !strcmp(rows[0].summary, "Edit"));
    wsap_git_commits_free(rows, count);
    query.path = "old.c";
    assert(wsap_git_read_history(repo, &query, 10, &rows, &count) == WSAP_GIT_OK);
    assert(!count && !rows);
    query.head = old_head;
    assert(wsap_git_read_history(repo, &query, 10, &rows, &count) == WSAP_GIT_OK);
    assert(count == 1 && !strcmp(rows[0].hash, old_head));
    wsap_git_commits_free(rows, count);
    query.path = "../outside";
    assert(wsap_git_read_history(repo, &query, 10, &rows, &count) == WSAP_GIT_ERR_INVALID);
    query.path = NULL;
    query.head = "main";
    assert(wsap_git_read_history(repo, &query, 10, &rows, &count) == WSAP_GIT_ERR_INVALID);
    unsigned calls = 0;
    query = (wsap_git_history_query){.cancelled = cancel_after_first, .data = &calls};
    assert(wsap_git_read_history(repo, &query, 10, &rows, &count) == WSAP_GIT_OK);
    assert(calls == 2 && count == 1 && !strcmp(rows[0].summary, "Other edit"));
    wsap_git_commits_free(rows, count);
    wsap_git_close(repo);
}

static void expect_index(const char *dir, const char *entry, const char *expected)
{
    char *args[] = {"git", "show", (char *)entry, NULL};
    struct wsap_spawn spec = {.cwd = dir, .argv = args};
    char *out = NULL;
    size_t n;
    int code;
    assert(wsap_capture_cmd(spec, NULL, 0, 65536, &out, &n, NULL, &code));
    if (expected && (!out || strcmp(out, expected)))
        fprintf(stderr, "Expected %s [%s], got [%s]\n", entry, expected, out ? out : "(missing)");
    if (expected) assert(code == 0 && n == strlen(expected) && !memcmp(out, expected, n));
    else assert(code != 0);
    free(out);
}

static void select_lines(wsap_git *repo, bool staged, struct wsap_diff_lines lines)
{
    struct wsap_diff diff;
    assert(wsap_git_load_file_diff(repo, "file name.txt", staged, &diff) == WSAP_GIT_OK);
    assert(diff.file_count == 1 && wsap_diff_file_can_stage_lines(diff.files));
    wsap_git_err err = wsap_git_apply_lines(repo, diff.files, staged, &lines);
    if (err) fprintf(stderr, "Apply lines failed %d (%s)\n", err, wsap_git_last_error(repo));
    assert(!err);
    wsap_diff_clear(&diff);
}

static void test_restore_literal_paths(const char *root)
{
    char dir[PATH_MAX], literal[PATH_MAX], similar[PATH_MAX];
    test_path_join(dir, sizeof(dir), root, "literal-restore");
    test_mkdir_p(dir);
    test_git_init(dir);
    test_path_join(literal, sizeof(literal), dir, "[a].txt");
    test_path_join(similar, sizeof(similar), dir, "a.txt");
    test_write_string(literal, "tracked\n");
    test_write_string(similar, "similar\n");
    wsap_git *repo = NULL;
    assert(wsap_git_open(dir, &repo) == WSAP_GIT_OK);
    assert(wsap_git_stage_all(repo) == WSAP_GIT_OK);
    test_write_string(literal, "change\n");
    test_write_string(similar, "keep me\n");
    assert(wsap_git_restore_file(repo, "[a].txt") == WSAP_GIT_OK);
    char *a = read_file(literal), *b = read_file(similar);
    assert(!strcmp(a, "tracked\n") && !strcmp(b, "keep me\n"));
    free(a);
    free(b);
    assert(unlink(literal) == 0);
    test_mkdir_p(literal);
    assert(wsap_git_restore_file(repo, "[a].txt") != WSAP_GIT_OK);
    struct stat st;
    assert(stat(literal, &st) == 0 && S_ISDIR(st.st_mode));
    wsap_git_close(repo);
}

static void test_line_staging(const char *root)
{
    char dir[PATH_MAX], file[PATH_MAX], other[PATH_MAX];
    test_path_join(dir, sizeof(dir), root, "line selection");
    test_path_join(file, sizeof(file), dir, "file name.txt");
    test_path_join(other, sizeof(other), dir, "extra");
    test_mkdir_p(dir);
    test_git_init(dir);
    wsap_git *repo = NULL;
    assert(wsap_git_open(dir, &repo) == WSAP_GIT_OK);
    const char *entry = ":file name.txt";
    const char *base = "start\r\nA\r\nB\r\nC\r\nend";
    const char *edited = "start\r\nX\r\nY\r\nZ\r\nend";
    test_write_string(file, base);
    select_lines(repo, false, (struct wsap_diff_lines){.start = {0, 1}, .count = {0, 2}});
    expect_index(dir, entry, "A\r\nB\r\n");
    select_lines(repo, true, (struct wsap_diff_lines){.count = {0, 1}});
    expect_index(dir, entry, "B\r\n");
    select_lines(repo, true, (struct wsap_diff_lines){.count = {0, 1}});
    expect_index(dir, entry, NULL);

    assert(wsap_git_stage_file(repo, "file name.txt") == WSAP_GIT_OK);
    test_run_tool(dir, (const char *const[]){"git", "commit", "-qm", "Initial", NULL});
    assert(wsap_git_stage_range(repo, "file name.txt", 1, 3) == WSAP_GIT_ERR_NOT_FOUND);
    test_write_string(file, edited);
    test_write_string(other, "keep me");
    test_run_tool(dir, (const char *const[]){"git", "add", "extra", NULL});
    struct wsap_diff_lines middle = {.start = {2, 2}, .count = {1, 1}, .paired = true};
    select_lines(repo, false, middle);
    expect_index(dir, entry, "start\r\nA\r\nY\r\nC\r\nend");
    select_lines(repo, true, middle);
    expect_index(dir, entry, base);
    assert(wsap_git_stage_range(repo, "file name.txt", 3, 3) == WSAP_GIT_OK);
    expect_index(dir, entry, "start\r\nA\r\nY\r\nC\r\nend");
    select_lines(repo, true, middle);
    select_lines(repo, false, (struct wsap_diff_lines){.start = {2, 0}, .count = {1, 0}});
    expect_index(dir, entry, "start\r\nA\r\nC\r\nend");
    select_lines(repo, true, (struct wsap_diff_lines){.start = {2, 0}, .count = {1, 0}});
    expect_index(dir, entry, base);
    select_lines(repo, false, (struct wsap_diff_lines){.start = {0, 2}, .count = {0, 1}});
    expect_index(dir, entry, "start\r\nA\r\nB\r\nC\r\nY\r\nend");
    select_lines(repo, true, (struct wsap_diff_lines){.start = {0, 4}, .count = {0, 1}});
    expect_index(dir, entry, base);
    expect_index(dir, ":extra", "keep me");
    char *disk = read_file(file);
    assert(!strcmp(disk, edited));
    free(disk);

    struct wsap_diff diff;
    assert(wsap_git_load_file_diff(repo, "file name.txt", false, &diff) == WSAP_GIT_OK && diff.file_count == 1);
    struct wsap_diff_lines context = {.count = {1, 1}};
    assert(wsap_git_apply_lines(repo, diff.files, false, &context) == WSAP_GIT_ERR_NOT_FOUND);
    test_write_string(file, "start\r\nX\r\nW\r\nZ\r\nend");
    assert(wsap_git_apply_lines(repo, diff.files, false, &middle) == WSAP_GIT_ERR_INVALID);
    expect_index(dir, entry, base);
    test_run_tool(dir, (const char *const[]){"git", "add", "file name.txt", NULL});
    test_write_string(file, edited);
    assert(wsap_git_apply_lines(repo, diff.files, false, &middle) == WSAP_GIT_ERR_INVALID);
    expect_index(dir, entry, "start\r\nX\r\nW\r\nZ\r\nend");
    wsap_diff_clear(&diff);
    assert(wsap_git_unstage_file(repo, "file name.txt") == WSAP_GIT_OK);

    /* Preserve original bytes even when the displayed text requires decoding. */
    test_write_string(file, "start\r\nA\r\ncaf\xe9\r\nC\r\nlast");
    select_lines(repo, false, middle);
    expect_index(dir, entry, "start\r\nA\r\ncaf\xe9\r\nC\r\nend");
    select_lines(repo, false, (struct wsap_diff_lines){.start = {4, 4}, .count = {1, 1}, .paired = true});
    expect_index(dir, entry, "start\r\nA\r\ncaf\xe9\r\nC\r\nlast");
    assert(wsap_git_unstage_file(repo, "file name.txt") == WSAP_GIT_OK);
    assert(!unlink(file));
    select_lines(repo, false, (struct wsap_diff_lines){.start = {1, 0}, .count = {2, 0}});
    expect_index(dir, entry, "start\r\nC\r\nend");
    select_lines(repo, false, (struct wsap_diff_lines){.count = {3, 0}});
    expect_index(dir, entry, NULL);
    select_lines(repo, true, (struct wsap_diff_lines){.start = {2, 0}, .count = {2, 0}});
    expect_index(dir, entry, "B\r\nC\r\n");
    assert(access(file, F_OK) < 0);
    wsap_git_close(repo);
}

static void test_file_diff(const char *root)
{
    char dir[PATH_MAX], file[PATH_MAX];
    test_path_join(dir, sizeof(dir), root, "file-diff");
    test_path_join(file, sizeof(file), dir, "code.c");
    test_mkdir_p(dir);
    test_git_init(dir);
    wsap_git *repo = NULL;
    assert(wsap_git_open(dir, &repo) == WSAP_GIT_OK);

    /* An untracked file is one addition. */
    test_write_string(file, "a\nb\n");
    struct wsap_diff diff;
    assert(wsap_git_load_file_diff(repo, "code.c", false, &diff) == WSAP_GIT_OK);
    assert(diff.file_count == 1 && diff.files[0].untracked && diff.files[0].hunk_count == 1);
    assert(diff.files[0].status == WSAP_DIFF_FILE_ADDED && diff.additions == 2);
    wsap_diff_clear(&diff);

    char base[1024] = "", edited[1024] = "";
    for (int i = 1; i <= 40; ++i) {
        char line[32];
        snprintf(line, sizeof(line), "line %d\n", i);
        strcat(base, line);
        /* Lines 5 and 12 have six lines between them, so Git keeps one hunk.
         * Lines 12 and 20 have seven, which starts another. */
        if (i == 5 || i == 12 || i == 20) snprintf(line, sizeof(line), "changed %d\n", i);
        if (i == 30) continue;
        strcat(edited, line);
    }
    test_write_string(file, base);
    assert(wsap_git_stage_file(repo, "code.c") == WSAP_GIT_OK);
    assert(wsap_git_commit(repo, "Base", false, NULL) == WSAP_GIT_OK);
    assert(wsap_git_load_file_diff(repo, "code.c", false, &diff) == WSAP_GIT_OK);
    assert(!diff.file_count && !diff.commit);
    wsap_diff_clear(&diff);

    uint64_t stamp = wsap_git_change_stamp(repo, "code.c");
    assert(stamp && wsap_git_change_stamp(repo, "code.c") == stamp);
    test_write_string(file, edited);
    assert(wsap_git_change_stamp(repo, "code.c") != stamp);
    stamp = wsap_git_change_stamp(repo, "code.c");
    assert(wsap_git_load_file_diff(repo, "code.c", false, &diff) == WSAP_GIT_OK);
    const struct wsap_diff_file *f = &diff.files[0];
    assert(diff.file_count == 1 && f->block_count == 4 && f->hunk_count == 3);
    assert(f->hunk_count == count_patch_hunks(repo, "code.c", false));
    assert(f->blocks[0].hunk == 0 && f->blocks[1].hunk == 0 && f->blocks[2].hunk == 1 && f->blocks[3].hunk == 2);
    assert(!strcmp(f->sides[0].text, base) && !strcmp(f->sides[1].text, edited));
    assert(f->sides[0].line_count == 40 && f->sides[1].line_count == 39);
    assert(f->blocks[3].count[0] == 1 && f->blocks[3].count[1] == 0 && f->blocks[3].start[1] == 29);
    assert(diff.additions == 3 && diff.deletions == 4);
    uint64_t before = diff.patch_hash;
    wsap_diff_clear(&diff);

    /* Staging by the model's number moves exactly that change. */
    assert(wsap_git_stage_hunk(repo, "code.c", 1) == WSAP_GIT_OK);
    assert(wsap_git_change_stamp(repo, "code.c") != stamp);
    assert(wsap_git_load_file_diff(repo, "code.c", true, &diff) == WSAP_GIT_OK);
    size_t length;
    const char *line = wsap_diff_side_line(&diff.files[0].sides[1], 19, &length);
    assert(diff.file_count == 1 && diff.files[0].block_count == 1);
    assert(length == 10 && !strncmp(line, "changed 20", length));
    wsap_diff_clear(&diff);
    assert(wsap_git_load_file_diff(repo, "code.c", false, &diff) == WSAP_GIT_OK);
    assert(diff.files[0].block_count == 3 && diff.files[0].hunk_count == 2 && diff.patch_hash != before);
    wsap_diff_clear(&diff);
    assert(wsap_git_unstage_hunk(repo, "code.c", 0) == WSAP_GIT_OK);
    assert(wsap_git_load_file_diff(repo, "code.c", false, &diff) == WSAP_GIT_OK);
    assert(diff.files[0].block_count == 4 && diff.patch_hash == before);
    wsap_diff_clear(&diff);

    /* A missing final newline is a change, and bytes outside UTF-8 decode. */
    test_write_string(file, base);
    base[strlen(base) - 1] = 0;
    strcat(base, " caf\xe9");
    test_write_string(file, base);
    assert(wsap_git_load_file_diff(repo, "code.c", false, &diff) == WSAP_GIT_OK);
    assert(!wsap_diff_side_unterminated(&diff.files[0].sides[0]));
    assert(wsap_diff_side_unterminated(&diff.files[0].sides[1]));
    line = wsap_diff_side_line(&diff.files[0].sides[1], 39, &length);
    assert(!strncmp(line, "line 40 café", length) && length == strlen("line 40 café"));
    wsap_diff_clear(&diff);

    FILE *binary = fopen(file, "wb");
    assert(binary && fwrite("\0\1\2binary\0", 1, 10, binary) == 10 && !fclose(binary));
    assert(wsap_git_load_file_diff(repo, "code.c", false, &diff) == WSAP_GIT_OK);
    assert(diff.file_count == 1 && diff.files[0].omission == WSAP_DIFF_BINARY && !diff.files[0].block_count);
    wsap_diff_clear(&diff);

    assert(unlink(file) == 0);
    assert(wsap_git_load_file_diff(repo, "code.c", false, &diff) == WSAP_GIT_OK);
    assert(diff.files[0].status == WSAP_DIFF_FILE_DELETED && diff.deletions == 40 && !diff.additions);
    wsap_diff_clear(&diff);
    wsap_git_close(repo);
}

static bool create_nonrepo_dir(const char *root, char *out, size_t cap)
{
    char cur[PATH_MAX];
    char outer[PATH_MAX] = {0};
    int n = snprintf(cur, sizeof(cur), "%s", root);
    assert(n > 0 && (size_t)n < sizeof(cur));
    bool enclosed = false;
    for (;;) {
        char marker[PATH_MAX];
        test_path_join(marker, sizeof(marker), cur, ".git");
        struct stat st;
        if (stat(marker, &st) == 0) {
            n = snprintf(outer, sizeof(outer), "%s", cur);
            assert(n > 0 && (size_t)n < sizeof(outer));
            enclosed = true;
        }
        const char *slash = wsap_last_path_sep(cur);
        if (!slash) break;
        size_t cut = (size_t)(slash - cur);
        if (cut == 0u || (wsap_drive_path(cur) && cut == 2u)) {
            if (cur[cut + 1u] == '\0') break;
            cur[cut + 1u] = '\0';
            continue;
        }
        cur[cut] = '\0';
    }
    if (!enclosed) {
        test_path_join(out, cap, root, "not-a-repo");
        test_mkdir_p(out);
        return true;
    }
    /* When TMPDIR is unset and cwd sits inside the checkout, place the
     * non-repo probe above the outermost enclosing .git entry so libgit2's
     * upward discovery returns WSAP_GIT_ERR_NOT_FOUND. */
    const char *slash = wsap_last_path_sep(outer);
    if (!slash) return false;
    size_t cut = (size_t)(slash - outer);
    if (cut == 0u || (wsap_drive_path(outer) && cut == 2u)) {
        outer[cut + 1u] = '\0';
    } else {
        outer[cut] = '\0';
    }
    size_t len = strlen(outer);
    const char *sep = (len > 0u && wsap_is_path_sep(outer[len - 1u])) ? "" : "/";
    n = snprintf(out, cap, "%s%swsap-nonrepo-XXXXXX", outer, sep);
    assert(n > 0 && (size_t)n < cap);
    return mkdtemp(out) != NULL;
}

static void test_audit_edges(const char *root, wsap_git *repo)
{
    /* Leading '-' arguments must be rejected to prevent Git option injection. */
    assert(wsap_git_fetch(repo, "--upload-pack=true", NULL) == WSAP_GIT_ERR_INVALID);
    assert(wsap_git_pull(repo, "-v", NULL, NULL) == WSAP_GIT_ERR_INVALID);
    assert(wsap_git_pull_rebase(repo, NULL, "--help", NULL) == WSAP_GIT_ERR_INVALID);
    assert(wsap_git_push(repo, "--exec=true", NULL, NULL) == WSAP_GIT_ERR_INVALID);
    assert(wsap_git_force_push(repo, "origin", "--all", NULL) == WSAP_GIT_ERR_INVALID);
    assert(wsap_git_async_start(repo, WSAP_GIT_ASYNC_FETCH, "-v", NULL) == NULL);
    assert(wsap_git_async_start(repo, WSAP_GIT_ASYNC_PUSH, "origin", "--mirror") == NULL);

    /* Async job lifecycle using a nonexistent local remote (no network). */
    assert(!wsap_git_async_is_done(NULL));
    assert(wsap_git_async_get_op(NULL) == WSAP_GIT_ASYNC_FETCH);
    assert(!wsap_git_async_finish(NULL, NULL));
    wsap_git_async_destroy(NULL);
    wsap_git_async_job *job = wsap_git_async_start(repo, WSAP_GIT_ASYNC_FETCH,
                                                   "missing-remote-for-test", NULL);
    assert(job != NULL);
    assert(wsap_git_async_get_op(job) == WSAP_GIT_ASYNC_FETCH);
    wsap_git_async_result res = {0};
    assert(wsap_git_async_finish(job, &res));
    assert(res.op == WSAP_GIT_ASYNC_FETCH);
    assert(res.err == WSAP_GIT_ERR_IO);
    wsap_git_sync_result_free(&res.sync);

    /* Non-repo open, NULL guards, and unsafe blame paths (including '.' and '\'). */
    char nonrepo[PATH_MAX];
    assert(create_nonrepo_dir(root, nonrepo, sizeof(nonrepo)));
    wsap_git *none = NULL;
    assert(wsap_git_open(nonrepo, &none) == WSAP_GIT_ERR_NOT_FOUND && !none);
    test_temp_dir_remove(nonrepo);
    assert(wsap_git_last_error(NULL)[0] == '\0');
    char head[65] = {0};
    assert(!wsap_git_head_id(NULL, head));
    assert(wsap_git_head_id(repo, head) && strlen(head) == 40);

    wsap_git_blame_source *src = NULL;
    assert(wsap_git_blame_load(repo, "../outside", NULL, &src) == WSAP_GIT_ERR_INVALID);
    assert(wsap_git_blame_load(repo, "./scratch.tmp", NULL, &src) == WSAP_GIT_ERR_INVALID);
    assert(wsap_git_blame_load(repo, "a\\b", NULL, &src) == WSAP_GIT_ERR_INVALID);
    assert(wsap_git_blame_load(repo, "scratch.tmp", "not-a-hex-rev", &src) == WSAP_GIT_ERR_INVALID);

    /* Compare text without a repository. */
    struct wsap_diff_file df = {0};
    char *s0 = strdup("one\ntwo\n");
    char *s1 = strdup("one\nTHREE\n");
    assert(s0 && s1);
    assert(wsap_diff_side_set(&df.sides[0], s0, strlen(s0)));
    assert(wsap_diff_side_set(&df.sides[1], s1, strlen(s1)));
    assert(wsap_git_compare_text(&df) == WSAP_GIT_OK);
    assert(df.block_count == 1u && df.additions == 1u && df.deletions == 1u);
    wsap_diff_file_clear(&df);

    /* Out-of-bounds hunk actions, stash apply/drop, and worktree add/remove. */
    assert(wsap_git_stage_hunk(repo, "scratch.tmp", 99u) == WSAP_GIT_ERR_NOT_FOUND);
    assert(wsap_git_unstage_hunk(repo, "scratch.tmp", 99u) == WSAP_GIT_ERR_NOT_FOUND);
    assert(wsap_git_discard_hunk(repo, "scratch.tmp", 99u) == WSAP_GIT_ERR_NOT_FOUND);

    char f[PATH_MAX];
    test_path_join(f, sizeof(f), wsap_git_workdir(repo), "stash-edge.txt");
    test_write_string(f, "dirty\n");
    assert(wsap_git_stash_save(repo, "edge", true) == WSAP_GIT_OK);
    assert(wsap_git_stash_apply(repo, 0u) == WSAP_GIT_OK);
    assert(wsap_git_stash_drop(repo, 0u) == WSAP_GIT_OK);
    (void)unlink(f);

    char saved_branch[128] = {0};
    assert(wsap_git_current_branch(repo, saved_branch, sizeof(saved_branch)) == WSAP_GIT_OK);
    char wt_dir[PATH_MAX];
    test_path_join(wt_dir, sizeof(wt_dir), root, "edge-wt");
    assert(wsap_git_add_worktree(repo, "edge-wt", wt_dir, NULL) == WSAP_GIT_OK);
    assert(wsap_git_remove_worktree(repo, "edge-wt", true) == WSAP_GIT_OK);
}
#endif

int main(void)
{
#ifndef WSAP_HAS_LIBGIT2
    assert(wsap_git_init() == WSAP_GIT_ERR_UNSUPPORTED);
    assert(wsap_git_apply_lines(NULL, NULL, false, NULL) == WSAP_GIT_ERR_UNSUPPORTED);
    assert(wsap_git_read_history(NULL, NULL, 1, NULL, NULL) == WSAP_GIT_ERR_UNSUPPORTED);
    printf("PASS: git stub test (libgit2 disabled)\n");
    return 0;
#else
    char root[PATH_MAX];
    test_temp_dir_create(root, sizeof(root), "git");
    test_env_isolate(root);

    char workdir[PATH_MAX];
    char bare_dir[PATH_MAX];
    char wt_dir[PATH_MAX];
    test_path_join(workdir, sizeof(workdir), root, "repo");
    test_path_join(bare_dir, sizeof(bare_dir), root, "bare");
    test_path_join(wt_dir, sizeof(wt_dir), root, "wt");
    test_mkdir_p(workdir);
    test_mkdir_p(bare_dir);

    assert(wsap_git_init() == WSAP_GIT_OK);

    test_git_init(workdir);

    const char *bare_init[] = { "git", "init", "--bare", "-b", "main", NULL };
    test_run_tool(bare_dir, bare_init);

    char sub_dir[PATH_MAX];
    test_path_join(sub_dir, sizeof(sub_dir), workdir, "sub");
    test_mkdir_p(sub_dir);

    /* Open from a nested directory inside the worktree. */
    wsap_git *repo = NULL;
    assert(wsap_git_open(sub_dir, &repo) == WSAP_GIT_OK);
    assert(repo != NULL);
    assert(wsap_git_workdir(repo) != NULL);
    assert(strcmp(wsap_git_workdir(repo), workdir) == 0);

    char f1[PATH_MAX];
    char f2[PATH_MAX];
    test_path_join(f1, sizeof(f1), workdir, "hello.txt");
    test_path_join(f2, sizeof(f2), workdir, "scratch.tmp");
    test_write_string(f1, "line1\nline2\nline3\n");

    wsap_git_status_entry *entries = NULL;
    size_t scount = 0;
    assert(wsap_git_status(repo, &entries, &scount) == WSAP_GIT_OK);
    assert(has_status_path(entries, scount, "hello.txt", WSAP_GIT_STATUS_UNTRACKED));
    wsap_git_status_free(entries, scount);

    assert(wsap_git_stage_file(repo, "hello.txt") == WSAP_GIT_OK);
    assert(wsap_git_status(repo, &entries, &scount) == WSAP_GIT_OK);
    assert(has_status_path(entries, scount, "hello.txt", WSAP_GIT_STATUS_STAGED | WSAP_GIT_STATUS_NEW));
    wsap_git_status_free(entries, scount);

    char h1[41] = { 0 };
    assert(wsap_git_commit(repo, "Initial commit", false, h1) == WSAP_GIT_OK);
    assert(strlen(h1) == 40);

    /* Modify and inspect diff + hunks. */
    test_write_string(f1, "line1\nline2_mod\nline3\nline4_add\n");
    /* Blame uses a short ID. A root commit has no parent and its patch must
     * come from the committed tree even with local modifications present. */
    char full[41], prefix[8];
    snprintf(prefix, sizeof(prefix), "%.7s", h1);
    assert(wsap_git_resolve_commit(repo, prefix, full) == WSAP_GIT_OK);
    assert(!strcmp(full, h1));
    wsap_git_shortstat totals;
    assert(wsap_git_commit_shortstat(repo, full, &totals) == WSAP_GIT_OK);
    assert(totals.available && totals.deletions == 0 && totals.additions == 3);
    assert(wsap_git_commit_shortstat(repo, prefix, &totals) == WSAP_GIT_ERR_INVALID);
    assert(!totals.available);
    struct wsap_diff change;
    assert(wsap_git_load_commit_diff(repo, full, &change) == WSAP_GIT_OK);
    assert(change.commit && !strcmp(change.commit->hash, h1) && !change.commit->parents);
    assert(!strcmp(change.commit->author, "Test User <test@example.com>"));
    assert(change.commit->date[0] && !strcmp(change.commit->message, "Initial commit"));
    assert(change.file_count == 1 && change.additions == 3 && change.deletions == 0);
    assert(change.files[0].status == WSAP_DIFF_FILE_ADDED && !strcmp(change.files[0].paths[1], "hello.txt"));
    assert(!strcmp(change.files[0].sides[1].text, "line1\nline2\nline3\n"));
    assert(!change.files[0].sides[0].line_count);
    wsap_diff_clear(&change);
    assert(wsap_git_resolve_commit(repo, "0000000", full) == WSAP_GIT_ERR_INVALID);
    assert(wsap_git_resolve_commit(repo, "bad!", full) == WSAP_GIT_ERR_INVALID);
    assert(wsap_git_resolve_commit(repo, "HEAD", full) == WSAP_GIT_ERR_INVALID);
    assert(wsap_git_load_commit_diff(repo, prefix, &change) == WSAP_GIT_ERR_INVALID);
    assert(!change.commit && !change.file_count);

    wsap_git_diff diff = { 0 };
    assert(wsap_git_diff_file(repo, "hello.txt", false, &diff) == WSAP_GIT_OK);
    assert(diff.patch && strstr(diff.patch, "+line2_mod") != NULL);
    assert(diff.hunk_count >= 1);
    wsap_git_diff_free(&diff);

    /* Stage only line 2 (not line 4). */
    assert(wsap_git_stage_range(repo, "hello.txt", 2, 2) == WSAP_GIT_OK);
    assert(wsap_git_diff_file(repo, "hello.txt", true, &diff) == WSAP_GIT_OK);
    assert(strstr(diff.patch, "+line2_mod") != NULL);
    assert(strstr(diff.patch, "+line4_add") == NULL);
    wsap_git_diff_free(&diff);

    assert(wsap_git_diff_file(repo, "hello.txt", false, &diff) == WSAP_GIT_OK);
    assert(strstr(diff.patch, "+line4_add") != NULL);
    assert(strstr(diff.patch, "+line2_mod") == NULL);
    wsap_git_diff_free(&diff);

    /* Changes in both the index and the working file are still uncommitted. */
    wsap_git_blame blame;
    assert(wsap_git_blame_file(repo, "hello.txt", 2, &blame) == WSAP_GIT_ERR_NOT_FOUND);
    assert(wsap_git_blame_file(repo, "hello.txt", 4, &blame) == WSAP_GIT_ERR_NOT_FOUND);
    assert(wsap_git_blame_file(repo, "hello.txt", 3, &blame) == WSAP_GIT_OK);
    assert(!strcmp(blame.hash, h1));
    wsap_git_blame_free(&blame);

    /* Restore and move only the untracked files listed for review. */
    assert(wsap_git_unstage_file(repo, "hello.txt") == WSAP_GIT_OK);
    test_write_string(f2, "temp\n");
    assert(wsap_git_blame_file(repo, "scratch.tmp", 1, &blame) == WSAP_GIT_ERR_NOT_FOUND);
    assert(wsap_git_stage_all(repo) == WSAP_GIT_OK);
    assert(wsap_git_unstage_all(repo) == WSAP_GIT_OK);
    assert(wsap_git_restore_file(repo, "hello.txt") == WSAP_GIT_OK);
    char *restored = read_file(f1);
    assert(strcmp(restored, "line1\nline2\nline3\n") == 0);
    free(restored);
    struct wsap_git_changes changes;
#ifndef _WIN32
    /* Broken symlinks can point to different missing targets. The review
     * follows the identity of the link itself. */
    char alias[PATH_MAX];
    test_path_join(alias, sizeof(alias), workdir, "draft-link");
    assert(symlink("missing", alias) == 0);
    assert(wsap_git_list_changes(repo, true, &changes) == WSAP_GIT_OK && changes.count == 2);
    uint64_t before = changes.version;
    wsap_git_changes_clear(&changes);
    assert(!unlink(alias) && !symlink("also-missing", alias));
    assert(wsap_git_list_changes(repo, true, &changes) == WSAP_GIT_OK && changes.count == 2);
    assert(changes.version != before);
    wsap_git_changes_clear(&changes);
    assert(unlink(alias) == 0);
#endif
    assert(wsap_git_list_changes(repo, true, &changes) == WSAP_GIT_OK);
    assert(changes.count == 1 && !strcmp(changes.paths[0], "scratch.tmp"));
    wsap_project *project = wsap_project_create();
    assert(project && wsap_project_add_root(project, workdir));
    assert(wsap_project_trash_files(project, workdir, changes.paths, changes.count) == changes.count);
    wsap_project_destroy(project);
    wsap_git_changes_clear(&changes);
    assert(access(f2, F_OK) != 0);

    /* Second commit + amend + blame + log. */
    test_write_string(f1, "line1\nline2_v2\nline3\n");
    assert(wsap_git_stage_file(repo, "hello.txt") == WSAP_GIT_OK);
    char h2[41] = { 0 };
    assert(wsap_git_commit(repo, "Second draft", false, h2) == WSAP_GIT_OK);
    char h2_amend[41] = { 0 };
    assert(wsap_git_commit(repo, "Second commit\n\nMore detail — café", true, h2_amend) == WSAP_GIT_OK);
    assert(strcmp(h2, h2_amend) != 0);
    assert(wsap_git_commit_shortstat(repo, h2_amend, &totals) == WSAP_GIT_OK);
    assert(totals.available && totals.deletions == 1 && totals.additions == 1);
    assert(wsap_git_load_commit_diff(repo, h2_amend, &change) == WSAP_GIT_OK);
    assert(!strcmp(change.commit->message, "Second commit\n\nMore detail — café"));
    assert(change.file_count == 1 && change.files[0].block_count == 1);
    assert(!strcmp(change.files[0].sides[0].text, "line1\nline2\nline3\n"));
    assert(!strcmp(change.files[0].sides[1].text, "line1\nline2_v2\nline3\n"));
    assert(change.files[0].blocks[0].start[0] == 1 && change.files[0].blocks[0].count[0] == 1);
    assert(change.files[0].blocks[0].start[1] == 1 && change.files[0].blocks[0].count[1] == 1);
    wsap_diff_clear(&change);

    wsap_git_commit_info *commits = NULL;
    size_t ccount = 0;
    assert(wsap_git_list_commits(repo, 10, &commits, &ccount) == WSAP_GIT_OK);
    assert(ccount == 2);
    assert(strcmp(commits[0].summary, "Second commit") == 0);
    assert(!commits[0].body);
    assert(commits[0].parent_count == 1);
    assert(strcmp(commits[0].parent_hashes[0], h1) == 0);
    assert(strcmp(commits[1].summary, "Initial commit") == 0);
    assert(commits[1].parent_count == 0);
    wsap_git_commits_free(commits, ccount);

    assert(wsap_git_blame_file(repo, "hello.txt", 2, &blame) == WSAP_GIT_OK);
    assert(strcmp(blame.hash, h2_amend) == 0);
    assert(strcmp(blame.author, "Test User") == 0);
    assert(strcmp(blame.summary, "Second commit") == 0);
    wsap_git_blame_free(&blame);

    wsap_git_blame_source *source = NULL;
    assert(wsap_git_blame_load(repo, "hello.txt", NULL, &source) == WSAP_GIT_OK);
    check_blame_buffer(source, "line1\nline2_v2\nline3\n", "121-", h1, h2_amend);
    check_blame_buffer(source, "new\nline1\nline2_v2\nline3\n", "-121", h1, h2_amend);
    check_blame_buffer(source, "line1\n \nline2_v2\nline3 \nnew\n", "1-2--", h1, h2_amend);
    check_blame_buffer(source, "line2_v2\nline3\n", "21-", h1, h2_amend);
    check_blame_buffer(source, "line1\nline3\n", "11-", h1, h2_amend);
    check_blame_buffer(source, "line1\nline2_v2\nline3", "12-", h1, h2_amend);
    check_blame_buffer(source, "", "-", h1, h2_amend);
    wsap_git_blame_source_free(source);
    /* Splitting one old hunk must preserve the author on both sides. */
    assert(wsap_git_blame_load(repo, "hello.txt", h1, &source) == WSAP_GIT_OK);
    check_blame_buffer(source, "line1\nnew\nline2\nline3\n", "1-11", h1, h2_amend);
    wsap_git_blame_source_free(source);

    /* Branches. */
    char cur[128] = { 0 };
    assert(wsap_git_current_branch(repo, cur, sizeof(cur)) == WSAP_GIT_OK);
    assert(strcmp(cur, "main") == 0);
    assert(wsap_git_create_branch(repo, "feature", true) == WSAP_GIT_OK);
    assert(wsap_git_current_branch(repo, cur, sizeof(cur)) == WSAP_GIT_OK);
    assert(strcmp(cur, "feature") == 0);
    test_write_string(f1, "line1\nfeature_change\nline3\n");
    assert(wsap_git_stage_file(repo, "hello.txt") == WSAP_GIT_OK);
    assert(wsap_git_commit(repo, "Feature work", false, NULL) == WSAP_GIT_OK);

    wsap_git_branch *branches = NULL;
    size_t bcount = 0;
    assert(wsap_git_list_branches(repo, &branches, &bcount) == WSAP_GIT_OK);
    assert(bcount >= 2);
    wsap_git_branches_free(branches, bcount);

    assert(wsap_git_checkout_branch(repo, "main") == WSAP_GIT_OK);
    assert(wsap_git_delete_branch(repo, "feature", false) != WSAP_GIT_OK);
    assert(wsap_git_delete_branch(repo, "feature", true) == WSAP_GIT_OK);

    /* Stashes. */
    test_write_string(f1, "line1\nstashed\nline3\n");
    assert(wsap_git_stash_save(repo, "wip", false) == WSAP_GIT_OK);
    char *after_stash = read_file(f1);
    assert(strcmp(after_stash, "line1\nline2_v2\nline3\n") == 0);
    free(after_stash);

    wsap_git_stash *stashes = NULL;
    size_t stcount = 0;
    assert(wsap_git_list_stashes(repo, &stashes, &stcount) == WSAP_GIT_OK);
    assert(stcount == 1);
    assert(strstr(stashes[0].message, "wip") != NULL);
    wsap_git_stashes_free(stashes, stcount);

    assert(wsap_git_stash_pop(repo, 0) == WSAP_GIT_OK);
    char *after_pop = read_file(f1);
    assert(strcmp(after_pop, "line1\nstashed\nline3\n") == 0);
    free(after_pop);
    assert(wsap_git_list_changes(repo, false, &changes) == WSAP_GIT_OK && changes.count > 0);
    assert(wsap_git_restore_files(repo, changes.paths, 0) == WSAP_GIT_ERR_INVALID);
    assert(wsap_git_restore_files(repo, changes.paths, changes.count) == WSAP_GIT_OK);
    wsap_git_changes_clear(&changes);

    /* Worktrees. */
    assert(wsap_git_add_worktree(repo, "wt1", wt_dir, NULL) == WSAP_GIT_OK);
    wsap_git_worktree *wts = NULL;
    size_t wcount = 0;
    assert(wsap_git_list_worktrees(repo, &wts, &wcount) == WSAP_GIT_OK);
    assert(wcount == 1 && strcmp(wts[0].name, "wt1") == 0);
    wsap_git_worktrees_free(wts, wcount);
    assert(wsap_git_remove_worktree(repo, "wt1", true) == WSAP_GIT_OK);

    /* Remote sync via safe git CLI subprocess against local bare remote. */
    const char *add_remote[] = { "git", "remote", "add", "origin", bare_dir, NULL };
    test_run_tool(workdir, add_remote);
    wsap_git_sync_result sres = { 0 };
    assert(wsap_git_push(repo, "origin", "main", &sres) == WSAP_GIT_OK);
    assert(sres.exit_code == 0);
    wsap_git_sync_result_free(&sres);
    assert(wsap_git_fetch(repo, "origin", &sres) == WSAP_GIT_OK);
    wsap_git_sync_result_free(&sres);
    assert(wsap_git_pull(repo, "origin", "main", &sres) == WSAP_GIT_OK);
    wsap_git_sync_result_free(&sres);
    assert(wsap_git_pull_rebase(repo, "origin", "main", &sres) == WSAP_GIT_OK);
    wsap_git_sync_result_free(&sres);
    assert(wsap_git_force_push(repo, "origin", "main", &sres) == WSAP_GIT_OK);
    wsap_git_sync_result_free(&sres);

    assert(wsap_git_create_branch(repo, "to-merge", true) == WSAP_GIT_OK);
    test_write_string(f2, "from feature\n");
    assert(wsap_git_stage_file(repo, "scratch.tmp") == WSAP_GIT_OK);
    assert(wsap_git_commit(repo, "Feature", false, full) == WSAP_GIT_OK);
    assert(wsap_git_checkout_branch(repo, "main") == WSAP_GIT_OK);
    test_run_tool(workdir, (const char *const[]){ "git", "merge", "--no-ff", "to-merge",
                                             "-m", "Merge feature", NULL });
    assert(wsap_git_list_commits(repo, 1, &commits, &ccount) == WSAP_GIT_OK && ccount == 1);
    assert(commits[0].parent_count == 2);
    assert(wsap_git_commit_shortstat(repo, commits[0].hash, &totals) == WSAP_GIT_OK);
    assert(totals.available && totals.deletions == 0 && totals.additions == 1);
    assert(wsap_git_load_commit_diff(repo, commits[0].hash, &change) == WSAP_GIT_OK);
    assert(change.commit->parents && strlen(change.commit->parents) == 25);
    assert(!strncmp(change.commit->parents, commits[0].parent_hashes[0], 12));
    assert(change.file_count == 1 && !strcmp(change.files[0].sides[1].text, "from feature\n"));
    wsap_diff_clear(&change);
    wsap_git_commits_free(commits, ccount);

    /* The merge and rename replaced the on-disk index outside the editor. */
    test_run_tool(workdir, (const char *const[]){ "git", "mv", "hello.txt", "renamed.txt", NULL });
    assert(wsap_git_commit(repo, "Rename a file", false, full) == WSAP_GIT_OK);
    assert(wsap_git_commit_shortstat(repo, full, &totals) == WSAP_GIT_OK);
    assert(totals.available && totals.deletions == 0 && totals.additions == 0);
    assert(wsap_git_load_commit_diff(repo, full, &change) == WSAP_GIT_OK);
    assert(change.file_count == 1 && change.files[0].status == WSAP_DIFF_FILE_RENAMED);
    assert(!strcmp(change.files[0].paths[0], "hello.txt") && !strcmp(change.files[0].paths[1], "renamed.txt"));
    assert(!change.files[0].block_count && !change.files[0].hunk_count);
    wsap_diff_clear(&change);

    test_write_string(f2, "external addition\n");
    test_run_tool(workdir, (const char *const[]){ "git", "add", "scratch.tmp", NULL });
    assert(wsap_git_diff_file(repo, "scratch.tmp", true, &diff) == WSAP_GIT_OK);
    assert(diff.patch && strstr(diff.patch, "+external addition"));
    wsap_git_diff_free(&diff);

    test_write_string(f2, "another external addition\n");
    test_run_tool(workdir, (const char *const[]){ "git", "add", "scratch.tmp", NULL });
    test_write_string(f1, "new file\n");
    assert(wsap_git_stage_file(repo, "hello.txt") == WSAP_GIT_OK);
    assert(wsap_git_diff_file(repo, "scratch.tmp", true, &diff) == WSAP_GIT_OK);
    assert(diff.patch && strstr(diff.patch, "+another external addition"));
    wsap_git_diff_free(&diff);

    test_write_string(f2, "keep this staged\n");
    test_run_tool(workdir, (const char *const[]){ "git", "add", "scratch.tmp", NULL });
    assert(wsap_git_unstage_file(repo, "hello.txt") == WSAP_GIT_OK);
    assert(wsap_git_diff_file(repo, "scratch.tmp", true, &diff) == WSAP_GIT_OK);
    assert(diff.patch && strstr(diff.patch, "+keep this staged"));
    wsap_git_diff_free(&diff);

    /* An oversize file stays in the list without its text. */
    size_t limit = 8u * 1024u * 1024u + 1u;
    char *large = malloc(limit + 1);
    assert(large);
    memset(large, 'x', limit);
    large[limit] = '\0';
    test_write_string(f2, large);
    assert(wsap_git_stage_file(repo, "scratch.tmp") == WSAP_GIT_OK);
    assert(wsap_git_load_file_diff(repo, "scratch.tmp", true, &change) == WSAP_GIT_OK);
    assert(change.file_count == 1 && change.files[0].omission == WSAP_DIFF_TOO_LARGE);
    wsap_diff_clear(&change);
    memcpy(large, "Long message\n\n", 14);
    assert(wsap_git_commit(repo, large, false, full) == WSAP_GIT_OK);
    free(large);
    assert(wsap_git_load_commit_diff(repo, full, &change) == WSAP_GIT_OK);
    assert(!strcmp(change.commit->message, "Long message"));
    assert(change.file_count == 1 && change.files[0].omission == WSAP_DIFF_TOO_LARGE);
    assert(!change.files[0].sides[1].length && !change.omitted_files);
    wsap_diff_clear(&change);

    test_file_history(root);
    test_file_diff(root);
    test_line_staging(root);
    test_restore_literal_paths(root);
    test_audit_edges(root, repo);

    wsap_git_close(repo);
    wsap_git_shutdown();

    test_temp_dir_remove(root);
    printf("PASS: git tests\n");
    return 0;
#endif
}
