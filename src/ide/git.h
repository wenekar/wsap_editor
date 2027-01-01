#ifndef WSAP_IDE_GIT_H
#define WSAP_IDE_GIT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ide/diff.h"

/* Status codes returned by repository operations. */
typedef enum wsap_git_err {
    WSAP_GIT_OK = 0,
    WSAP_GIT_ERR_INVALID = -1,
    WSAP_GIT_ERR_UNSUPPORTED = -2,
    WSAP_GIT_ERR_NOT_FOUND = -3,
    WSAP_GIT_ERR_GIT = -4,
    WSAP_GIT_ERR_IO = -5,
    WSAP_GIT_ERR_NOMEM = -6,
} wsap_git_err;

/* Bit flags describing the index and working tree state of a path. */
enum wsap_git_status_flags {
    WSAP_GIT_STATUS_STAGED = 1u << 0,
    WSAP_GIT_STATUS_UNSTAGED = 1u << 1,
    WSAP_GIT_STATUS_UNTRACKED = 1u << 2,
    WSAP_GIT_STATUS_CONFLICTED = 1u << 3,
    WSAP_GIT_STATUS_DELETED = 1u << 4,
    WSAP_GIT_STATUS_RENAMED = 1u << 5,
    WSAP_GIT_STATUS_NEW = 1u << 6,
    WSAP_GIT_STATUS_MODIFIED = 1u << 7,
};

/* Change classification for one structured diff hunk. */
typedef enum wsap_git_hunk_kind {
    WSAP_GIT_HUNK_MODIFIED = 0,
    WSAP_GIT_HUNK_ADDED,
    WSAP_GIT_HUNK_DELETED,
} wsap_git_hunk_kind;

/* Opaque handle for an open Git repository. */
typedef struct wsap_git wsap_git;

/* Status entry for one repository-relative path. */
typedef struct wsap_git_status_entry {
    char *path;
    uint32_t status_flags;
} wsap_git_status_entry;

/* Line range and kind for one hunk in a unified file diff. */
typedef struct wsap_git_diff_hunk {
    uint32_t start_line;
    uint32_t line_count;
    wsap_git_hunk_kind kind;
} wsap_git_diff_hunk;

/* Unified patch text and parsed hunk summary for a single file diff. */
typedef struct wsap_git_diff {
    char *patch;
    wsap_git_diff_hunk *hunks;
    size_t hunk_count;
} wsap_git_diff;

/* Attribution metadata for one blamed line of a tracked file. */
typedef struct wsap_git_blame {
    char hash[41];
    char short_hash[12];
    char *author;
    char *email;
    char *summary;
    int64_t timestamp;
    size_t line;
} wsap_git_blame;

/* Metadata for one local or remote-tracking branch. */
typedef struct wsap_git_branch {
    char *name;
    bool is_head;
    bool is_remote;
} wsap_git_branch;

/* Line totals exclude binary changes. Zero totals are valid for empty commits. */
typedef struct wsap_git_shortstat {
    size_t deletions;
    size_t additions;
    bool available;
} wsap_git_shortstat;

/* Metadata for one commit returned from history traversal. */
typedef struct wsap_git_commit_info {
    char hash[41];
    char short_hash[12];
    char *author;
    char *summary;
    int64_t timestamp;
    uint8_t parent_count;
    char parent_hashes[4][41];
    char *body; /* Optional search text omitted from the graph. */
    wsap_git_shortstat shortstat;
} wsap_git_commit_info;

/* Metadata for one stash entry. */
typedef struct wsap_git_stash {
    size_t index;
    char hash[41];
    char *message;
} wsap_git_stash;

/* Metadata for one linked worktree. */
typedef struct wsap_git_worktree {
    char *name;
    char *path;
    bool locked;
} wsap_git_worktree;

/* Captured process output from a Git CLI remote sync operation. */
typedef struct wsap_git_sync_result {
    int exit_code;
    char *stdout_text;
    char *stderr_text;
} wsap_git_sync_result;

/* Initializes global libgit2 state. Returns WSAP_GIT_OK when libgit2 is
 * enabled and initialized, or WSAP_GIT_ERR_UNSUPPORTED when built without
 * libgit2. Pair each successful call with wsap_git_shutdown. */
wsap_git_err wsap_git_init(void);

/* Releases one reference to global libgit2 state acquired by wsap_git_init. */
void wsap_git_shutdown(void);

/* Opens the Git repository containing path, walking parent directories as
 * needed. On success, stores an owned handle in *out_repo; release it with
 * wsap_git_close. Returns WSAP_GIT_ERR_INVALID for NULL arguments,
 * WSAP_GIT_ERR_UNSUPPORTED when built without libgit2, WSAP_GIT_ERR_NOT_FOUND
 * when no repository contains path, or WSAP_GIT_ERR_GIT on libgit2 failure. */
wsap_git_err wsap_git_open(const char *path, wsap_git **out_repo);

/* Closes repo and releases its resources. Safe to call with NULL. */
void wsap_git_close(wsap_git *repo);

/* Returns the borrowed working directory path of repo, or NULL when repo is
 * NULL or bare. Valid until wsap_git_close. */
const char *wsap_git_workdir(const wsap_git *repo);

/* Returns the full object ID of HEAD, or false for an unborn or missing HEAD. */
bool wsap_git_head_id(const wsap_git *repo, char out[65]);

/* Returns the borrowed error message from the most recent failed call on repo,
 * or an empty string if none is recorded. Valid until the next call on repo or
 * wsap_git_close. */
const char *wsap_git_last_error(const wsap_git *repo);

/* Queries working tree and index status entries, including untracked files.
 * Release *out_entries with wsap_git_status_free. Returns WSAP_GIT_OK on
 * success or a negative wsap_git_err code on failure. */
wsap_git_err wsap_git_status(wsap_git *repo,
                             wsap_git_status_entry **out_entries,
                             size_t *out_count);

/* Releases an array of status entries returned by wsap_git_status. */
void wsap_git_status_free(wsap_git_status_entry *entries, size_t count);

/* Computes the unified diff and structured hunks for path. When staged is true,
 * diffs the index against HEAD (or an empty tree on an unborn branch); when
 * false, diffs the working tree against the index. Release *out_diff with
 * wsap_git_diff_free. Returns WSAP_GIT_OK on success or a negative error code. */
wsap_git_err wsap_git_diff_file(wsap_git *repo, const char *path, bool staged,
                                wsap_git_diff *out_diff);

/* Releases buffers owned by diff and zeros diff. Safe to call with NULL. */
void wsap_git_diff_free(wsap_git_diff *diff);

/* Loads both versions of path with their changes, choosing the sides as
 * wsap_git_diff_file does. Hunk numbers match wsap_git_stage_hunk,
 * wsap_git_unstage_hunk, and wsap_git_discard_hunk while patch_hash still
 * matches the current patch. A path without changes gives an empty diff.
 * Release *out with wsap_diff_clear. */
wsap_git_err wsap_git_load_file_diff(wsap_git *repo, const char *path, bool staged,
                                     struct wsap_diff *out);

/* Compares both sides of file as Git does and adds a block for each change.
 * Replaces the blocks of file. Needs no repository. */
wsap_git_err wsap_git_compare_text(struct wsap_diff_file *file);

/* Returns a value that differs after the file at path, the index, or HEAD
 * changes. Reads file metadata only, so callers can poll it. */
uint64_t wsap_git_change_stamp(wsap_git *repo, const char *path);

/* Stages changes for repository-relative path into the index, recording
 * deletions when path no longer exists on disk. */
wsap_git_err wsap_git_stage_file(wsap_git *repo, const char *path);

/* Unstages repository-relative path in the index without modifying the working
 * tree. On an unborn branch, removes path from the index. */
wsap_git_err wsap_git_unstage_file(wsap_git *repo, const char *path);

/* Stages all modified, deleted, and untracked working tree entries. */
wsap_git_err wsap_git_stage_all(wsap_git *repo);

/* Resets all staged index entries back to HEAD, or clears the index on an
 * unborn branch, without modifying the working tree. */
wsap_git_err wsap_git_unstage_all(wsap_git *repo);

/* Stages the selected changes, or unstages them when staged is true.
 * Rejects a stale snapshot from wsap_git_load_file_diff without changing the
 * index. Never writes to the working tree. */
wsap_git_err wsap_git_apply_lines(wsap_git *repo, const struct wsap_diff_file *shown, bool staged,
                                  const struct wsap_diff_lines *lines);

/* Stages changes overlapping an inclusive one-based editor line range.
 * Returns WSAP_GIT_ERR_NOT_FOUND when the range contains no changes. */
wsap_git_err wsap_git_stage_range(wsap_git *repo, const char *path,
                                  uint32_t start_line, uint32_t end_line);

/* Applies a unified diff patch to the index (when cached is true) or the
 * working tree (when cached is false), optionally reversed. Runs `git apply`
 * via fork and execvp without invoking a shell. */
wsap_git_err wsap_git_apply_hunk(wsap_git *repo, const char *patch,
                                 bool cached, bool reverse);

/* Stages the 0-based unified diff hunk at hunk_index from path's unstaged diff
 * into the index. Returns WSAP_GIT_ERR_NOT_FOUND if hunk_index is out of range. */
wsap_git_err wsap_git_stage_hunk(wsap_git *repo, const char *path,
                                 size_t hunk_index);

/* Unstages the 0-based unified diff hunk at hunk_index from path's staged diff
 * out of the index without modifying the working tree. Returns
 * WSAP_GIT_ERR_NOT_FOUND if hunk_index is out of range. */
wsap_git_err wsap_git_unstage_hunk(wsap_git *repo, const char *path,
                                   size_t hunk_index);

/* Discards the 0-based unified diff hunk at hunk_index from path's unstaged
 * diff in the working tree via a reversed `git apply`. Returns
 * WSAP_GIT_ERR_NOT_FOUND if hunk_index is out of range. */
wsap_git_err wsap_git_discard_hunk(wsap_git *repo, const char *path,
                                   size_t hunk_index);

/* Restores repository-relative path in the working tree from the index. */
wsap_git_err wsap_git_restore_file(wsap_git *repo, const char *path);

/* Paths relative to one working tree and a version for reviewing the set.
 * The caller releases the list with wsap_git_changes_clear. */
struct wsap_git_changes {
    char **paths;
    size_t count;
    uint64_t version;
};

/* Lists untracked files or unstaged tracked changes, without collapsing
 * renames. Excludes ignored entries, submodules and unresolved conflicts.
 * Initializes out even on failure. */
wsap_git_err wsap_git_list_changes(wsap_git *repo, bool untracked, struct wsap_git_changes *out);

/* Releases the paths and zeroes changes. Accepts NULL. */
void wsap_git_changes_clear(struct wsap_git_changes *changes);

/* Restores the specified literal paths from the index. Refuses an empty set.
 * The caller must verify that the user still approves these changes. */
wsap_git_err wsap_git_restore_files(wsap_git *repo, char **paths, size_t count);

/* Creates a commit from the current index using message. When amend is true,
 * amends HEAD instead of creating a child commit. If out_hash is non-NULL,
 * writes the 40-character hexadecimal commit hash and NUL terminator into it. */
wsap_git_err wsap_git_commit(wsap_git *repo, const char *message, bool amend,
                             char out_hash[41]);

/* Borrowed attribution metadata for one contiguous blamed hunk. */
typedef struct wsap_git_blame_hunk_info {
    char short_hash[12];
    const char *hash;
    const char *author;
    const char *email;
    const char *summary;
    int64_t timestamp;
    size_t start_line; /* 1-based */
    size_t line_count;
} wsap_git_blame_hunk_info;

/* Callback invoked once per blame hunk by wsap_git_blame_iter. */
typedef void (*wsap_git_blame_hunk_cb)(const wsap_git_blame_hunk_info *hunk,
                                       void *ud);

/* Immutable committed text and attribution. Loading walks history once.
 * The snapshot can outlive the repository handle. Pass a full commit ID or
 * NULL for HEAD. */
typedef struct wsap_git_blame_source wsap_git_blame_source;
wsap_git_err wsap_git_blame_load(wsap_git *repo, const char *path, const char *revision,
                                 wsap_git_blame_source **out);
size_t wsap_git_blame_source_size(const wsap_git_blame_source *source);
void wsap_git_blame_source_free(wsap_git_blame_source *source);

/* Emit only unchanged lines, using 1-based positions in a decoded UTF-8 buffer.
 * The single-line lookup returns WSAP_GIT_ERR_NOT_FOUND for uncommitted lines. */
wsap_git_err wsap_git_blame_buffer_iter(const wsap_git_blame_source *source,
                                        const char *text, size_t length,
                                        wsap_git_blame_hunk_cb cb, void *ud);
wsap_git_err wsap_git_blame_buffer(const wsap_git_blame_source *source,
                                   const char *text, size_t length, size_t line,
                                   wsap_git_blame *out_blame);

/* Resolves blame for a 1-based working tree line. Uncommitted and missing
 * lines return WSAP_GIT_ERR_NOT_FOUND. Free results with wsap_git_blame_free. */
wsap_git_err wsap_git_blame_file(wsap_git *repo, const char *path, size_t line,
                                 wsap_git_blame *out_blame);

/* Streams committed hunks at their working tree positions. Strings passed
 * to cb are borrowed for the call. */
wsap_git_err wsap_git_blame_iter(wsap_git *repo, const char *path,
                                 wsap_git_blame_hunk_cb cb, void *ud);

/* Releases strings owned by blame and zeros blame. Safe to call with NULL. */
void wsap_git_blame_free(wsap_git_blame *blame);

/* Lists local and remote-tracking branches. Release *out_branches with
 * wsap_git_branches_free. */
wsap_git_err wsap_git_list_branches(wsap_git *repo,
                                    wsap_git_branch **out_branches,
                                    size_t *out_count);

/* Releases an array of branches returned by wsap_git_list_branches. */
void wsap_git_branches_free(wsap_git_branch *branches, size_t count);

/* Writes the short name of the currently checked-out local branch into out_name
 * (capacity cap bytes). Returns WSAP_GIT_ERR_NOT_FOUND when HEAD is detached or
 * unborn, and WSAP_GIT_ERR_INVALID when out_name is NULL or too small. */
wsap_git_err wsap_git_current_branch(wsap_git *repo, char *out_name, size_t cap);

/* Checks out the local branch named name using a safe working tree checkout. */
wsap_git_err wsap_git_checkout_branch(wsap_git *repo, const char *name);

/* Creates a local branch named name at HEAD. When checkout is true, checks out
 * the new branch after creating it. */
wsap_git_err wsap_git_create_branch(wsap_git *repo, const char *name,
                                    bool checkout);

/* Deletes the local branch named name. When force is false, rejects deleting a
 * branch that is not merged into HEAD. */
wsap_git_err wsap_git_delete_branch(wsap_git *repo, const char *name,
                                    bool force);

/* Walks commit history from HEAD in topological and time order, collecting at
 * most max_count commits (up to 4 parents recorded per commit). Release
 * *out_commits with wsap_git_commits_free. */
wsap_git_err wsap_git_list_commits(wsap_git *repo, size_t max_count,
                                   wsap_git_commit_info **out_commits,
                                   size_t *out_count);

/* Optional history constraints. All inputs are borrowed for the walk. A NULL
 * head selects HEAD. A non-NULL head is a full commit ID. A non-NULL path
 * selects the first-parent history of that file, following detected renames. */
typedef struct wsap_git_history_query {
    const char *head;
    const char *path;
    bool (*cancelled)(void *data);
    void *data;
} wsap_git_history_query;

/* Returns up to max_count commits and includes message bodies when query is
 * supplied. Cancellation returns the completed prefix. A path missing from
 * the starting tree yields no rows. Free the array with wsap_git_commits_free. */
wsap_git_err wsap_git_read_history(wsap_git *repo, const wsap_git_history_query *query,
                                   size_t max_count, wsap_git_commit_info **out_commits,
                                   size_t *out_count);

/* Releases an array from wsap_git_list_commits or wsap_git_read_history. */
void wsap_git_commits_free(wsap_git_commit_info *commits, size_t count);

/* Count changed lines against the first parent, or the empty tree for a root.
 * This reads blob contents, so the metadata walk leaves shortstat unset. */
wsap_git_err wsap_git_commit_shortstat(wsap_git *repo, const char *full_hash,
                                        wsap_git_shortstat *out);

/* Resolve a full or unambiguous abbreviated commit ID to its full hex form. */
wsap_git_err wsap_git_resolve_commit(wsap_git *repo, const char *hash, char full[41]);

/* Loads the metadata of a commit and its changed files against the first
 * parent, or the empty tree for a root. Release *out with wsap_diff_clear. */
wsap_git_err wsap_git_load_commit_diff(wsap_git *repo, const char *full_hash,
                                       struct wsap_diff *out);

/* Lists all stash entries in newest-first order. Release *out_stashes with
 * wsap_git_stashes_free. */
wsap_git_err wsap_git_list_stashes(wsap_git *repo,
                                   wsap_git_stash **out_stashes,
                                   size_t *out_count);

/* Releases an array of stashes returned by wsap_git_list_stashes. */
void wsap_git_stashes_free(wsap_git_stash *stashes, size_t count);

/* Saves working tree and index changes to a new stash entry using message
 * (optional). Includes untracked files when include_untracked is true. */
wsap_git_err wsap_git_stash_save(wsap_git *repo, const char *message,
                                 bool include_untracked);

/* Applies the stash entry at zero-based index without dropping it. */
wsap_git_err wsap_git_stash_apply(wsap_git *repo, size_t index);

/* Applies and drops the stash entry at zero-based index. */
wsap_git_err wsap_git_stash_pop(wsap_git *repo, size_t index);

/* Drops the stash entry at zero-based index. */
wsap_git_err wsap_git_stash_drop(wsap_git *repo, size_t index);

/* Lists linked worktrees of repo. Release *out_worktrees with
 * wsap_git_worktrees_free. */
wsap_git_err wsap_git_list_worktrees(wsap_git *repo,
                                     wsap_git_worktree **out_worktrees,
                                     size_t *out_count);

/* Releases an array of worktrees returned by wsap_git_list_worktrees. */
void wsap_git_worktrees_free(wsap_git_worktree *worktrees, size_t count);

/* Adds a linked worktree named name at path. When branch is non-NULL, attaches
 * that existing local branch; otherwise creates a branch named name at HEAD. */
wsap_git_err wsap_git_add_worktree(wsap_git *repo, const char *name,
                                   const char *path, const char *branch);

/* Prunes the linked worktree named name. When force is true, removes its
 * working tree directory and prunes even if locked. */
wsap_git_err wsap_git_remove_worktree(wsap_git *repo, const char *name,
                                      bool force);

/* Releases strings owned by result and zeros result. Safe to call with NULL. */
void wsap_git_sync_result_free(wsap_git_sync_result *result);

/* Runs `git fetch` via a child process with GIT_TERMINAL_PROMPT=0. When remote
 * is NULL or empty, fetches the default remote. Release *out_result with
 * wsap_git_sync_result_free when non-NULL. */
wsap_git_err wsap_git_fetch(wsap_git *repo, const char *remote,
                            wsap_git_sync_result *out_result);

/* Runs `git pull` via a child process. Pass NULL for remote or branch to use
 * Git defaults. Release *out_result with wsap_git_sync_result_free. */
wsap_git_err wsap_git_pull(wsap_git *repo, const char *remote,
                           const char *branch,
                           wsap_git_sync_result *out_result);

/* Runs `git pull --rebase` via a child process. Pass NULL for remote or branch
 * to use Git defaults. Release *out_result with wsap_git_sync_result_free. */
wsap_git_err wsap_git_pull_rebase(wsap_git *repo, const char *remote,
                                  const char *branch,
                                  wsap_git_sync_result *out_result);

/* Runs `git push` via a child process. Pass NULL for remote or branch to use
 * Git defaults. Release *out_result with wsap_git_sync_result_free. */
wsap_git_err wsap_git_push(wsap_git *repo, const char *remote,
                           const char *branch,
                           wsap_git_sync_result *out_result);

/* Runs `git push --force` via a child process. Pass NULL for remote or branch
 * to use Git defaults. Release *out_result with wsap_git_sync_result_free. */
wsap_git_err wsap_git_force_push(wsap_git *repo, const char *remote,
                                 const char *branch,
                                 wsap_git_sync_result *out_result);

/* Asynchronous Git remote operation kind. */
typedef enum wsap_git_async_op {
    WSAP_GIT_ASYNC_FETCH = 0,
    WSAP_GIT_ASYNC_PULL,
    WSAP_GIT_ASYNC_PULL_REBASE,
    WSAP_GIT_ASYNC_PUSH,
    WSAP_GIT_ASYNC_FORCE_PUSH,
} wsap_git_async_op;

/* Opaque handle for a background Git CLI remote operation. */
typedef struct wsap_git_async_job wsap_git_async_job;

/* Result captured by a finished asynchronous Git remote operation. Release
 * sync strings with wsap_git_sync_result_free(). */
typedef struct wsap_git_async_result {
    wsap_git_async_op op;
    wsap_git_err err;
    wsap_git_sync_result sync;
    char error[256];
} wsap_git_async_result;

/* Starts a background worker executing op against repo's working directory
 * (copies workdir, remote, and branch so repo is never accessed off-thread).
 * Returns NULL when repo is NULL, has no workdir, or spawn fails. */
wsap_git_async_job *wsap_git_async_start(const wsap_git *repo,
                                         wsap_git_async_op op,
                                         const char *remote,
                                         const char *branch);

/* Returns true once the background Git command has finished. Safe with NULL. */
bool wsap_git_async_is_done(const wsap_git_async_job *job);

/* Returns the operation kind assigned to job, or WSAP_GIT_ASYNC_FETCH for NULL. */
wsap_git_async_op wsap_git_async_get_op(const wsap_git_async_job *job);

/* Joins job, moves captured output into *out_result, and frees job. Returns
 * false when job or out_result is NULL. */
bool wsap_git_async_finish(wsap_git_async_job *job,
                           wsap_git_async_result *out_result);

/* Joins job and releases any captured output without returning it. Safe with NULL. */
void wsap_git_async_destroy(wsap_git_async_job *job);

#endif /* WSAP_IDE_GIT_H */
