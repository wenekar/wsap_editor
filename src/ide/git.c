#ifdef __linux__
#define _GNU_SOURCE
#else
#define _POSIX_C_SOURCE 200809L
#define _DARWIN_C_SOURCE
#endif

#include "ide/git.h"
#include "ide/process/subprocess.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#ifdef WSAP_HAS_LIBGIT2
#include <git2.h>
#include "editor/encoding.h"
#include "editor/file.h"
#endif

struct wsap_git {
#ifdef WSAP_HAS_LIBGIT2
    git_repository *repo;
#endif
    char *workdir;
    char last_error[512];
};

/* Small growable NUL-terminated byte buffer used for patches and CLI output. */
#ifdef WSAP_HAS_LIBGIT2
typedef struct strbuf {
    char *data;
    size_t len;
    size_t cap;
} strbuf;

static void sb_free(strbuf *sb)
{
    free(sb->data);
    sb->data = NULL;
    sb->len = 0;
    sb->cap = 0;
}

static bool sb_reserve(strbuf *sb, size_t extra)
{
    if (sb->len >= SIZE_MAX - 1u || extra > SIZE_MAX - 1u - sb->len)
        return false;
    size_t needed = sb->len + extra + 1;
    if (needed <= sb->cap)
        return true;
    size_t cap = sb->cap ? sb->cap : 256;
    while (cap < needed) {
        if (cap > SIZE_MAX / 2) {
            cap = needed;
            break;
        }
        cap *= 2;
    }
    char *next = realloc(sb->data, cap);
    if (!next)
        return false;
    sb->data = next;
    sb->cap = cap;
    return true;
}

static bool sb_append_mem(strbuf *sb, const char *src, size_t len)
{
    if (!sb_reserve(sb, len))
        return false;
    if (len > 0)
        memcpy(sb->data + sb->len, src, len);
    sb->len += len;
    sb->data[sb->len] = '\0';
    return true;
}

static bool sb_append_str(strbuf *sb, const char *src)
{
    return sb_append_mem(sb, src, strlen(src));
}

#if defined(__GNUC__) || defined(__clang__)
__attribute__((format(printf, 2, 3)))
#endif
static bool sb_append_fmt(strbuf *sb, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (n < 0)
        return false;
    if (!sb_reserve(sb, (size_t)n))
        return false;
    va_start(ap, fmt);
    vsnprintf(sb->data + sb->len, (size_t)n + 1, fmt, ap);
    va_end(ap);
    sb->len += (size_t)n;
    return true;
}

static char *dup_str(const char *src)
{
    if (!src)
        return NULL;
    size_t len = strlen(src);
    char *out = malloc(len + 1);
    if (!out)
        return NULL;
    memcpy(out, src, len + 1);
    return out;
}
#endif

static void set_err(wsap_git *repo, const char *msg)
{
    if (!repo)
        return;
    if (!msg) {
        repo->last_error[0] = '\0';
        return;
    }
    snprintf(repo->last_error, sizeof(repo->last_error), "%s", msg);
}

static bool run_git_cli_workdir(const char *workdir,
                                const char *const *args, size_t arg_count,
                                const char *stdin_data, size_t stdin_len,
                                wsap_git_sync_result *out_result,
                                char *err_out, size_t err_cap)
{
    if (out_result)
        memset(out_result, 0, sizeof(*out_result));
    if (err_out && err_cap > 0)
        err_out[0] = '\0';

    size_t extra = (workdir && workdir[0]) ? 3 : 1;
    char **argv = calloc(arg_count + extra + 1, sizeof(*argv));
    if (!argv) {
        if (err_out && err_cap > 0) snprintf(err_out, err_cap, "Out of memory");
        return false;
    }
    size_t k = 0;
    argv[k++] = "git";
    if (workdir && workdir[0]) {
        argv[k++] = "-C";
        argv[k++] = (char *)workdir;
    }
    for (size_t i = 0; i < arg_count; i++)
        argv[k++] = (char *)args[i];
    argv[k] = NULL;

    const char *env[] = {"GIT_TERMINAL_PROMPT=0"};
    char *out = NULL, *err = NULL;
    int code;
    bool ok = wsap_capture_cmd((struct wsap_spawn){.argv = argv, .env = env, .env_count = 1},
                               stdin_data, stdin_len, SIZE_MAX, &out, NULL, &err, &code);
    free(argv);
    if (code != 0 && err_out && err_cap)
        snprintf(err_out, err_cap, "%s", !ok ? strerror(errno) :
                 (err && err[0]) ? err : "git command failed");
    if (out_result) {
        out_result->exit_code = code;
        out_result->stdout_text = out;
        out_result->stderr_text = err;
    } else {
        free(out);
        free(err);
    }
    return ok && code == 0;
}

static bool run_git_cli(wsap_git *repo, const char *const *args, size_t arg_count,
                        const char *stdin_data, size_t stdin_len,
                        wsap_git_sync_result *out_result)
{
    char err[512] = { 0 };
    bool ok = run_git_cli_workdir(repo ? repo->workdir : NULL, args, arg_count,
                                  stdin_data, stdin_len, out_result,
                                  err, sizeof(err));
    if (!ok)
        set_err(repo, err[0] ? err : "git command failed");
    else
        set_err(repo, NULL);
    return ok;
}

void wsap_git_sync_result_free(wsap_git_sync_result *result)
{
    if (!result)
        return;
    free(result->stdout_text);
    free(result->stderr_text);
    memset(result, 0, sizeof(*result));
}

static wsap_git_err run_sync_cmd(wsap_git *repo, const char *subcmd,
                                 const char *opt_flag, const char *remote,
                                 const char *branch,
                                 wsap_git_sync_result *out_result)
{
    if (!repo || !repo->workdir ||
        (remote && remote[0] == '-') ||
        (branch && branch[0] == '-'))
        return WSAP_GIT_ERR_INVALID;
    const char *args[4];
    size_t n = 0;
    args[n++] = subcmd;
    if (opt_flag)
        args[n++] = opt_flag;
    if (remote && remote[0])
        args[n++] = remote;
    if (branch && branch[0])
        args[n++] = branch;
    return run_git_cli(repo, args, n, NULL, 0, out_result)
        ? WSAP_GIT_OK
        : WSAP_GIT_ERR_IO;
}

wsap_git_err wsap_git_fetch(wsap_git *repo, const char *remote,
                            wsap_git_sync_result *out_result)
{
    return run_sync_cmd(repo, "fetch", NULL, remote, NULL, out_result);
}

wsap_git_err wsap_git_pull(wsap_git *repo, const char *remote,
                           const char *branch,
                           wsap_git_sync_result *out_result)
{
    return run_sync_cmd(repo, "pull", NULL, remote, branch, out_result);
}

wsap_git_err wsap_git_pull_rebase(wsap_git *repo, const char *remote,
                                  const char *branch,
                                  wsap_git_sync_result *out_result)
{
    return run_sync_cmd(repo, "pull", "--rebase", remote, branch, out_result);
}

wsap_git_err wsap_git_push(wsap_git *repo, const char *remote,
                           const char *branch,
                           wsap_git_sync_result *out_result)
{
    return run_sync_cmd(repo, "push", NULL, remote, branch, out_result);
}

wsap_git_err wsap_git_force_push(wsap_git *repo, const char *remote,
                                 const char *branch,
                                 wsap_git_sync_result *out_result)
{
    return run_sync_cmd(repo, "push", "--force", remote, branch, out_result);
}

#ifdef WSAP_HAS_LIBGIT2

struct wsap_git_async_job {
    pthread_t thread;
    bool thread_started;
    pthread_mutex_t mu;
    bool mu_ready;
    bool done;

    wsap_git_async_op op;
    char *workdir;
    char *remote;
    char *branch;

    wsap_git_async_result result;
};

static void git_async_free_inputs(wsap_git_async_job *job)
{
    free(job->workdir);
    free(job->remote);
    free(job->branch);
    job->workdir = NULL;
    job->remote = NULL;
    job->branch = NULL;
}

static void *git_async_worker(void *arg)
{
    wsap_git_async_job *job = arg;
    const char *subcmd = "fetch";
    const char *opt_flag = NULL;
    switch (job->op) {
    case WSAP_GIT_ASYNC_FETCH:       subcmd = "fetch"; break;
    case WSAP_GIT_ASYNC_PULL:        subcmd = "pull"; break;
    case WSAP_GIT_ASYNC_PULL_REBASE: subcmd = "pull"; opt_flag = "--rebase"; break;
    case WSAP_GIT_ASYNC_PUSH:        subcmd = "push"; break;
    case WSAP_GIT_ASYNC_FORCE_PUSH:  subcmd = "push"; opt_flag = "--force"; break;
    default: break;
    }
    const char *args[4];
    size_t n = 0;
    args[n++] = subcmd;
    if (opt_flag)
        args[n++] = opt_flag;
    if (job->remote && job->remote[0])
        args[n++] = job->remote;
    if (job->branch && job->branch[0] && job->op != WSAP_GIT_ASYNC_FETCH)
        args[n++] = job->branch;

    wsap_git_sync_result sync = { 0 };
    char err[256] = { 0 };
    bool ok = run_git_cli_workdir(job->workdir, args, n, NULL, 0, &sync,
                                  err, sizeof(err));

    pthread_mutex_lock(&job->mu);
    job->result.op = job->op;
    job->result.err = ok ? WSAP_GIT_OK : WSAP_GIT_ERR_IO;
    job->result.sync = sync;
    snprintf(job->result.error, sizeof(job->result.error), "%s", err);
    job->done = true;
    pthread_mutex_unlock(&job->mu);
    return NULL;
}

wsap_git_async_job *wsap_git_async_start(const wsap_git *repo,
                                         wsap_git_async_op op,
                                         const char *remote,
                                         const char *branch)
{
    if (!repo || !repo->workdir || !repo->workdir[0] ||
        (remote && remote[0] == '-') ||
        (branch && branch[0] == '-'))
        return NULL;
    wsap_git_async_job *job = calloc(1u, sizeof(*job));
    if (!job)
        return NULL;
    if (pthread_mutex_init(&job->mu, NULL) != 0) {
        free(job);
        return NULL;
    }
    job->mu_ready = true;
    job->op = op;
    job->workdir = dup_str(repo->workdir);
    job->remote = (remote && remote[0]) ? dup_str(remote) : NULL;
    job->branch = (branch && branch[0]) ? dup_str(branch) : NULL;
    if (!job->workdir || (remote && remote[0] && !job->remote) ||
        (branch && branch[0] && !job->branch)) {
        git_async_free_inputs(job);
        pthread_mutex_destroy(&job->mu);
        free(job);
        return NULL;
    }
    if (pthread_create(&job->thread, NULL, git_async_worker, job) != 0) {
        git_async_free_inputs(job);
        pthread_mutex_destroy(&job->mu);
        free(job);
        return NULL;
    }
    job->thread_started = true;
    return job;
}

bool wsap_git_async_is_done(const wsap_git_async_job *job)
{
    if (!job)
        return false;
    wsap_git_async_job *mj = (wsap_git_async_job *)job;
    pthread_mutex_lock(&mj->mu);
    bool done = mj->done;
    pthread_mutex_unlock(&mj->mu);
    return done;
}

wsap_git_async_op wsap_git_async_get_op(const wsap_git_async_job *job)
{
    return job ? job->op : WSAP_GIT_ASYNC_FETCH;
}

bool wsap_git_async_finish(wsap_git_async_job *job,
                           wsap_git_async_result *out_result)
{
    if (!job || !out_result)
        return false;
    memset(out_result, 0, sizeof(*out_result));
    if (job->thread_started) {
        (void)pthread_join(job->thread, NULL);
        job->thread_started = false;
    }
    *out_result = job->result;
    memset(&job->result, 0, sizeof(job->result));
    git_async_free_inputs(job);
    if (job->mu_ready)
        pthread_mutex_destroy(&job->mu);
    free(job);
    return true;
}

void wsap_git_async_destroy(wsap_git_async_job *job)
{
    if (!job)
        return;
    if (job->thread_started) {
        (void)pthread_join(job->thread, NULL);
        job->thread_started = false;
    }
    wsap_git_sync_result_free(&job->result.sync);
    git_async_free_inputs(job);
    if (job->mu_ready)
        pthread_mutex_destroy(&job->mu);
    free(job);
}

bool wsap_git_head_id(const wsap_git *repo, char out[65])
{
    if (!out) return false;
    out[0] = '\0';
    git_oid id;
    if (!repo || git_reference_name_to_id(&id, repo->repo, "HEAD") != 0)
        return false;
    git_oid_tostr(out, 65, &id);
    return true;
}

#endif /* WSAP_HAS_LIBGIT2 */

const char *wsap_git_workdir(const wsap_git *repo)
{
    return repo ? repo->workdir : NULL;
}

const char *wsap_git_last_error(const wsap_git *repo)
{
    return repo ? repo->last_error : "";
}

void wsap_git_changes_clear(struct wsap_git_changes *changes)
{
    if (!changes) return;
    for (size_t i = 0; i < changes->count; ++i) free(changes->paths[i]);
    free(changes->paths);
    *changes = (struct wsap_git_changes){0};
}

void wsap_git_status_free(wsap_git_status_entry *entries, size_t count)
{
    if (!entries)
        return;
    for (size_t i = 0; i < count; i++)
        free(entries[i].path);
    free(entries);
}

void wsap_git_diff_free(wsap_git_diff *diff)
{
    if (!diff)
        return;
    free(diff->patch);
    free(diff->hunks);
    memset(diff, 0, sizeof(*diff));
}

void wsap_git_blame_free(wsap_git_blame *blame)
{
    if (!blame)
        return;
    free(blame->author);
    free(blame->email);
    free(blame->summary);
    memset(blame, 0, sizeof(*blame));
}

void wsap_git_branches_free(wsap_git_branch *branches, size_t count)
{
    if (!branches)
        return;
    for (size_t i = 0; i < count; i++)
        free(branches[i].name);
    free(branches);
}

void wsap_git_commits_free(wsap_git_commit_info *commits, size_t count)
{
    if (!commits)
        return;
    for (size_t i = 0; i < count; i++) {
        free(commits[i].author);
        free(commits[i].summary);
        free(commits[i].body);
    }
    free(commits);
}

void wsap_git_stashes_free(wsap_git_stash *stashes, size_t count)
{
    if (!stashes)
        return;
    for (size_t i = 0; i < count; i++)
        free(stashes[i].message);
    free(stashes);
}

void wsap_git_worktrees_free(wsap_git_worktree *worktrees, size_t count)
{
    if (!worktrees)
        return;
    for (size_t i = 0; i < count; i++) {
        free(worktrees[i].name);
        free(worktrees[i].path);
    }
    free(worktrees);
}

#ifdef WSAP_HAS_LIBGIT2

static wsap_git_err git2_err(wsap_git *repo, int rc)
{
    const git_error *err = git_error_last();
    if (err && err->message)
        set_err(repo, err->message);
    else
        set_err(repo, "libgit2 operation failed");
    if (rc == GIT_ENOTFOUND)
        return WSAP_GIT_ERR_NOT_FOUND;
    return WSAP_GIT_ERR_GIT;
}

static bool is_safe_relpath(const char *path)
{
    if (!path || path[0] == '\0' || path[0] == '/')
        return false;
    const char *p = path;
    while (*p) {
        while (*p == '/')
            p++;
        const char *seg = p;
        while (*p && *p != '/')
            p++;
        size_t len = (size_t)(p - seg);
        if ((len == 1 && seg[0] == '.') ||
            (len == 2 && seg[0] == '.' && seg[1] == '.'))
            return false;
    }
    return strchr(path, '\\') == NULL;
}

static char *commit_summary_dup(const git_commit *commit)
{
    const char *msg = git_commit_message(commit);
    if (!msg)
        return dup_str("");
    const char *nl = strchr(msg, '\n');
    size_t len = nl ? (size_t)(nl - msg) : strlen(msg);
    while (len > 0 && msg[len - 1] == '\r')
        len--;
    char *out = malloc(len + 1);
    if (!out)
        return NULL;
    memcpy(out, msg, len);
    out[len] = '\0';
    return out;
}

static bool get_head_tree(git_repository *repo, git_tree **out_tree)
{
    *out_tree = NULL;
    git_object *obj = NULL;
    int rc = git_revparse_single(&obj, repo, "HEAD^{tree}");
    if (rc != 0)
        return false;
    *out_tree = (git_tree *)obj;
    return true;
}

wsap_git_err wsap_git_init(void)
{
    return git_libgit2_init() >= 0 ? WSAP_GIT_OK : WSAP_GIT_ERR_GIT;
}

void wsap_git_shutdown(void)
{
    (void)git_libgit2_shutdown();
}

wsap_git_err wsap_git_open(const char *path, wsap_git **out_repo)
{
    if (!path || !out_repo)
        return WSAP_GIT_ERR_INVALID;
    *out_repo = NULL;
    git_repository *native = NULL;
    int rc = git_repository_open_ext(&native, path, 0, NULL);
    if (rc != 0)
        return rc == GIT_ENOTFOUND ? WSAP_GIT_ERR_NOT_FOUND : WSAP_GIT_ERR_GIT;

    wsap_git *repo = calloc(1, sizeof(*repo));
    if (!repo) {
        git_repository_free(native);
        return WSAP_GIT_ERR_NOMEM;
    }
    repo->repo = native;
    const char *wd = git_repository_workdir(native);
    if (wd) {
        repo->workdir = dup_str(wd);
        if (!repo->workdir) {
            git_repository_free(native);
            free(repo);
            return WSAP_GIT_ERR_NOMEM;
        }
        size_t len = strlen(repo->workdir);
        while (len > 1 && repo->workdir[len - 1] == '/')
            repo->workdir[--len] = '\0';
    }
    *out_repo = repo;
    return WSAP_GIT_OK;
}

void wsap_git_close(wsap_git *repo)
{
    if (!repo)
        return;
    git_repository_free(repo->repo);
    free(repo->workdir);
    free(repo);
}

wsap_git_err wsap_git_status(wsap_git *repo,
                             wsap_git_status_entry **out_entries,
                             size_t *out_count)
{
    if (!repo || !out_entries || !out_count)
        return WSAP_GIT_ERR_INVALID;
    *out_entries = NULL;
    *out_count = 0;

    git_status_options opts;
    (void)git_status_options_init(&opts, GIT_STATUS_OPTIONS_VERSION);
    opts.show = GIT_STATUS_SHOW_INDEX_AND_WORKDIR;
    opts.flags = GIT_STATUS_OPT_INCLUDE_UNTRACKED |
                 GIT_STATUS_OPT_RECURSE_UNTRACKED_DIRS |
                 GIT_STATUS_OPT_RENAMES_HEAD_TO_INDEX |
                 GIT_STATUS_OPT_RENAMES_INDEX_TO_WORKDIR;

    git_status_list *list = NULL;
    int rc = git_status_list_new(&list, repo->repo, &opts);
    if (rc != 0)
        return git2_err(repo, rc);

    size_t n = git_status_list_entrycount(list);
    wsap_git_status_entry *entries = NULL;
    if (n > 0) {
        entries = calloc(n, sizeof(*entries));
        if (!entries) {
            git_status_list_free(list);
            set_err(repo, "Out of memory");
            return WSAP_GIT_ERR_NOMEM;
        }
    }

    size_t out_n = 0;
    for (size_t i = 0; i < n; i++) {
        const git_status_entry *se = git_status_byindex(list, i);
        if (!se || se->status == GIT_STATUS_CURRENT)
            continue;
        unsigned int st = se->status;
        uint32_t flags = 0;
        if (st & (GIT_STATUS_INDEX_NEW | GIT_STATUS_INDEX_MODIFIED |
                  GIT_STATUS_INDEX_DELETED | GIT_STATUS_INDEX_RENAMED |
                  GIT_STATUS_INDEX_TYPECHANGE)) {
            flags |= WSAP_GIT_STATUS_STAGED;
        }
        if (st & (GIT_STATUS_WT_MODIFIED | GIT_STATUS_WT_DELETED |
                  GIT_STATUS_WT_RENAMED | GIT_STATUS_WT_TYPECHANGE)) {
            flags |= WSAP_GIT_STATUS_UNSTAGED;
        }
        if (st & GIT_STATUS_WT_NEW)
            flags |= WSAP_GIT_STATUS_UNTRACKED | WSAP_GIT_STATUS_NEW;
        if (st & GIT_STATUS_INDEX_NEW)
            flags |= WSAP_GIT_STATUS_NEW;
        if (st & (GIT_STATUS_INDEX_MODIFIED | GIT_STATUS_WT_MODIFIED |
                  GIT_STATUS_INDEX_TYPECHANGE | GIT_STATUS_WT_TYPECHANGE)) {
            flags |= WSAP_GIT_STATUS_MODIFIED;
        }
        if (st & (GIT_STATUS_INDEX_DELETED | GIT_STATUS_WT_DELETED))
            flags |= WSAP_GIT_STATUS_DELETED;
        if (st & (GIT_STATUS_INDEX_RENAMED | GIT_STATUS_WT_RENAMED))
            flags |= WSAP_GIT_STATUS_RENAMED;
        if (st & GIT_STATUS_CONFLICTED)
            flags |= WSAP_GIT_STATUS_CONFLICTED;

        const char *rel = NULL;
        if (se->head_to_index && se->head_to_index->new_file.path)
            rel = se->head_to_index->new_file.path;
        else if (se->index_to_workdir && se->index_to_workdir->new_file.path)
            rel = se->index_to_workdir->new_file.path;
        else if (se->head_to_index && se->head_to_index->old_file.path)
            rel = se->head_to_index->old_file.path;
        else if (se->index_to_workdir && se->index_to_workdir->old_file.path)
            rel = se->index_to_workdir->old_file.path;
        if (!rel)
            continue;

        entries[out_n].path = dup_str(rel);
        if (!entries[out_n].path) {
            wsap_git_status_free(entries, out_n);
            git_status_list_free(list);
            set_err(repo, "Out of memory");
            return WSAP_GIT_ERR_NOMEM;
        }
        entries[out_n].status_flags = flags;
        out_n++;
    }

    git_status_list_free(list);
    *out_entries = entries;
    *out_count = out_n;
    set_err(repo, NULL);
    return WSAP_GIT_OK;
}

/* Enough context to put a whole file into one hunk. */
#define DIFF_WHOLE_FILE (1u << 28)
/* Larger files are listed without their text. */
#define DIFF_FILE_LIMIT (8 * 1024 * 1024)
/* Later files of a commit are only counted. */
#define DIFF_TOTAL_LIMIT (32u * 1024u * 1024u)
#define DIFF_FILE_COUNT_LIMIT 2000u

static wsap_git_err open_file_diff(wsap_git *repo, const char *path, bool staged,
                                   uint32_t context, git_diff **out_diff)
{
    *out_diff = NULL;
    char *path_copy = dup_str(path);
    if (!path_copy)
        return WSAP_GIT_ERR_NOMEM;
    char *paths[] = { path_copy };

    git_diff_options opts;
    (void)git_diff_options_init(&opts, GIT_DIFF_OPTIONS_VERSION);
    opts.pathspec.strings = paths;
    opts.pathspec.count = 1;
    opts.context_lines = context;
    if (context == DIFF_WHOLE_FILE) opts.max_size = DIFF_FILE_LIMIT;
    opts.flags = GIT_DIFF_DISABLE_PATHSPEC_MATCH;
    if (!staged) {
        opts.flags |= GIT_DIFF_INCLUDE_UNTRACKED |
                      GIT_DIFF_SHOW_UNTRACKED_CONTENT;
    }

    git_diff *diff = NULL;
    int rc = 0;
    if (staged) {
        git_tree *head_tree = NULL;
        (void)get_head_tree(repo->repo, &head_tree);
        /* Passing NULL lets libgit2 refresh an externally changed index. */
        rc = git_diff_tree_to_index(&diff, repo->repo, head_tree, NULL, &opts);
        git_tree_free(head_tree);
    } else {
        rc = git_diff_index_to_workdir(&diff, repo->repo, NULL, &opts);
    }
    free(path_copy);
    if (rc != 0)
        return git2_err(repo, rc);
    *out_diff = diff;
    return WSAP_GIT_OK;
}

wsap_git_err wsap_git_diff_file(wsap_git *repo, const char *path, bool staged,
                                wsap_git_diff *out_diff)
{
    if (!repo || !path || !out_diff)
        return WSAP_GIT_ERR_INVALID;
    memset(out_diff, 0, sizeof(*out_diff));

    git_diff *diff = NULL;
    wsap_git_err derr = open_file_diff(repo, path, staged, WSAP_DIFF_CONTEXT, &diff);
    if (derr != WSAP_GIT_OK)
        return derr;

    strbuf patch_sb = { 0 };
    wsap_git_diff_hunk *hunks = NULL;
    size_t hunk_count = 0;
    size_t hunk_cap = 0;

    size_t delta_count = git_diff_num_deltas(diff);
    for (size_t di = 0; di < delta_count; di++) {
        git_patch *patch = NULL;
        if (git_patch_from_diff(&patch, diff, di) != 0 || !patch)
            continue;
        git_buf buf = GIT_BUF_INIT;
        bool append_ok = true;
        if (git_patch_to_buf(&buf, patch) == 0 && buf.ptr)
            append_ok = sb_append_mem(&patch_sb, buf.ptr, buf.size);
        git_buf_dispose(&buf);
        if (!append_ok) {
            git_patch_free(patch);
            git_diff_free(diff);
            free(hunks);
            sb_free(&patch_sb);
            return WSAP_GIT_ERR_NOMEM;
        }

        size_t nh = git_patch_num_hunks(patch);
        for (size_t hi = 0; hi < nh; hi++) {
            const git_diff_hunk *gh = NULL;
            size_t nlines = 0;
            if (git_patch_get_hunk(&gh, &nlines, patch, hi) != 0 || !gh)
                continue;
            /* Derive structured hunks from actual +/- runs so context lines are not marked dirty. */
            bool run_active = false;
            bool run_has_add = false;
            bool run_has_del = false;
            uint32_t run_start = 0;
            uint32_t run_add_count = 0;
            uint32_t cur_new_line = gh->new_start > 0 ? (uint32_t)gh->new_start : 0;

            for (size_t li = 0; li <= nlines; li++) {
                const git_diff_line *gl = NULL;
                char origin = GIT_DIFF_LINE_CONTEXT;
                if (li < nlines) {
                    if (git_patch_get_line_in_hunk(&gl, patch, hi, li) != 0 || !gl)
                        continue;
                    origin = gl->origin;
                }
                if (origin == GIT_DIFF_LINE_ADDITION) {
                    if (!run_active) {
                        run_active = true;
                        run_has_add = false;
                        run_has_del = false;
                        run_start = gl->new_lineno > 0 ? (uint32_t)gl->new_lineno : cur_new_line;
                        run_add_count = 0;
                    }
                    run_has_add = true;
                    run_add_count++;
                    if (gl->new_lineno > 0)
                        cur_new_line = (uint32_t)gl->new_lineno + 1u;
                } else if (origin == GIT_DIFF_LINE_DELETION) {
                    if (!run_active) {
                        run_active = true;
                        run_has_add = false;
                        run_has_del = false;
                        run_start = cur_new_line > 0 ? cur_new_line : 1u;
                        run_add_count = 0;
                    }
                    run_has_del = true;
                } else if (origin == GIT_DIFF_LINE_CONTEXT) {
                    if (run_active) {
                        if (hunk_count == hunk_cap) {
                            size_t next_cap = hunk_cap ? hunk_cap * 2 : 8;
                            wsap_git_diff_hunk *next = realloc(hunks, next_cap * sizeof(*next));
                            if (!next) {
                                git_patch_free(patch);
                                git_diff_free(diff);
                                free(hunks);
                                sb_free(&patch_sb);
                                return WSAP_GIT_ERR_NOMEM;
                            }
                            hunks = next;
                            hunk_cap = next_cap;
                        }
                        wsap_git_diff_hunk *h = &hunks[hunk_count++];
                        h->start_line = run_start;
                        if (run_has_add && run_has_del) {
                            h->kind = WSAP_GIT_HUNK_MODIFIED;
                            h->line_count = run_add_count;
                        } else if (run_has_add) {
                            h->kind = WSAP_GIT_HUNK_ADDED;
                            h->line_count = run_add_count;
                        } else {
                            h->kind = WSAP_GIT_HUNK_DELETED;
                            h->line_count = 1u;
                        }
                        run_active = false;
                    }
                    if (li < nlines && gl && gl->new_lineno > 0)
                        cur_new_line = (uint32_t)gl->new_lineno + 1u;
                }
            }
        }
        git_patch_free(patch);
    }

    git_diff_free(diff);
    out_diff->patch = patch_sb.data ? patch_sb.data : dup_str("");
    if (!out_diff->patch) {
        free(hunks);
        return WSAP_GIT_ERR_NOMEM;
    }
    out_diff->hunks = hunks;
    out_diff->hunk_count = hunk_count;
    set_err(repo, NULL);
    return WSAP_GIT_OK;
}

static enum wsap_diff_status diff_status(git_delta_t status)
{
    switch (status) {
    case GIT_DELTA_ADDED:
    case GIT_DELTA_UNTRACKED: return WSAP_DIFF_FILE_ADDED;
    case GIT_DELTA_DELETED: return WSAP_DIFF_FILE_DELETED;
    case GIT_DELTA_RENAMED: return WSAP_DIFF_FILE_RENAMED;
    case GIT_DELTA_COPIED: return WSAP_DIFF_FILE_COPIED;
    case GIT_DELTA_CONFLICTED: return WSAP_DIFF_FILE_CONFLICTED;
    default: return WSAP_DIFF_FILE_MODIFIED;
    }
}

/* Decodes one side as the editor does, so a line reads the same in both. */
static bool set_diff_side(struct wsap_diff_side *side, const strbuf *bytes)
{
    if (!bytes->len) return true;
    size_t length = 0;
    bool lossy = false;
    char *text = editor_encoding_decode(bytes->data, bytes->len,
                                        editor_encoding_detect(bytes->data, bytes->len),
                                        &length, &lossy);
    return text && wsap_diff_side_set(side, text, length);
}

enum patch_kind { PATCH_COMMIT, PATCH_DISPLAY, PATCH_RAW };

/* Rebuilds both versions of a file from a patch that holds every line. */
static wsap_git_err read_whole_patch(wsap_git *repo, git_patch *patch, struct wsap_diff_file *file,
                                     enum patch_kind kind)
{
    const git_diff_delta *delta = git_patch_get_delta(patch);
    const git_diff_file *versions[2] = { &delta->old_file, &delta->new_file };
    file->status = diff_status(delta->status);
    file->untracked = delta->status == GIT_DELTA_UNTRACKED;
    for (int side = 0; side < 2; ++side) {
        const char *path = versions[side]->path ? versions[side]->path : versions[!side]->path;
        file->paths[side] = dup_str(path ? path : "");
        file->modes[side] = versions[side]->mode;
        if (!file->paths[side]) return WSAP_GIT_ERR_NOMEM;
        if (versions[side]->size > DIFF_FILE_LIMIT) file->omission = WSAP_DIFF_TOO_LARGE;
    }
    if (delta->flags & GIT_DIFF_FLAG_BINARY) {
        if (file->omission == WSAP_DIFF_SHOWN) file->omission = WSAP_DIFF_BINARY;
        return WSAP_GIT_OK;
    }
    file->omission = WSAP_DIFF_SHOWN;
    if (!git_patch_num_hunks(patch)) return WSAP_GIT_OK;

    strbuf text[2] = {0};
    wsap_git_err err = WSAP_GIT_OK;
    int lines = git_patch_num_lines_in_hunk(patch, 0);
    if (lines < 0) return git2_err(repo, lines);
    uint32_t at[2] = {0}, start[2] = {0};
    for (int i = 0; i <= lines && err == WSAP_GIT_OK; ++i) {
        const git_diff_line *line = NULL;
        char origin = GIT_DIFF_LINE_CONTEXT;
        if (i < lines) {
            int rc = git_patch_get_line_in_hunk(&line, patch, 0, (size_t)i);
            if (rc) {
                err = git2_err(repo, rc);
                break;
            }
            origin = line->origin;
            /* The text itself records whether its last line ends in a newline. */
            if (origin != GIT_DIFF_LINE_CONTEXT && origin != GIT_DIFF_LINE_ADDITION &&
                origin != GIT_DIFF_LINE_DELETION) continue;
        }
        if (origin == GIT_DIFF_LINE_CONTEXT) {
            if ((at[0] > start[0] || at[1] > start[1]) &&
                !wsap_diff_file_add_block(file, start[0], at[0] - start[0], start[1], at[1] - start[1]))
                err = WSAP_GIT_ERR_NOMEM;
        }
        for (int side = 0; line && side < 2 && err == WSAP_GIT_OK; ++side) {
            if (origin == (side ? GIT_DIFF_LINE_DELETION : GIT_DIFF_LINE_ADDITION)) continue;
            if (!sb_append_mem(&text[side], line->content, line->content_len)) err = WSAP_GIT_ERR_NOMEM;
            ++at[side];
            if (origin == GIT_DIFF_LINE_CONTEXT) start[side] = at[side];
        }
    }
    for (int side = 0; side < 2; ++side) {
        strbuf *bytes = &text[side];
        if (!err && kind != PATCH_COMMIT)
            file->content_hash[side] = editor_file_hash(bytes->data, bytes->len);
        if (!err && kind == PATCH_RAW) {
            if (!wsap_diff_side_set(&file->sides[side], bytes->data, bytes->len))
                err = WSAP_GIT_ERR_NOMEM;
            bytes->data = NULL;
        } else if (!err && !set_diff_side(&file->sides[side], bytes)) {
            err = WSAP_GIT_ERR_NOMEM;
        }
        sb_free(bytes);
    }
    wsap_diff_file_finish(file);
    return err;
}

static wsap_git_err read_diff_files(wsap_git *repo, git_diff *diff, struct wsap_diff *out)
{
    size_t deltas = git_diff_num_deltas(diff), total = 0;
    size_t shown = deltas < DIFF_FILE_COUNT_LIMIT ? deltas : DIFF_FILE_COUNT_LIMIT;
    out->files = shown ? calloc(shown, sizeof(*out->files)) : NULL;
    if (shown && !out->files) return WSAP_GIT_ERR_NOMEM;
    for (size_t i = 0; i < shown && total < DIFF_TOTAL_LIMIT; ++i) {
        git_patch *patch = NULL;
        int rc = git_patch_from_diff(&patch, diff, i);
        if (rc) return git2_err(repo, rc);
        struct wsap_diff_file *file = &out->files[out->file_count++];
        enum patch_kind kind = out->commit ? PATCH_COMMIT : PATCH_DISPLAY;
        wsap_git_err err = patch ? read_whole_patch(repo, patch, file, kind) : WSAP_GIT_OK;
        git_patch_free(patch);
        if (err != WSAP_GIT_OK) return err;
        total += file->sides[0].length + file->sides[1].length;
        out->deletions += file->deletions;
        out->additions += file->additions;
    }
    out->omitted_files = deltas - out->file_count;
    return WSAP_GIT_OK;
}

wsap_git_err wsap_git_load_file_diff(wsap_git *repo, const char *path, bool staged,
                                     struct wsap_diff *out)
{
    if (!out) return WSAP_GIT_ERR_INVALID;
    *out = (struct wsap_diff){0};
    if (!repo || !path) return WSAP_GIT_ERR_INVALID;
    for (int attempt = 0; attempt < 3; ++attempt) {
        wsap_git_diff patch;
        wsap_git_err err = wsap_git_diff_file(repo, path, staged, &patch);
        if (err != WSAP_GIT_OK) return err;
        out->patch_hash = editor_file_hash(patch.patch, strlen(patch.patch));
        size_t expected = patch.hunk_count;
        wsap_git_diff_free(&patch);

        git_diff *diff = NULL;
        err = open_file_diff(repo, path, staged, DIFF_WHOLE_FILE, &diff);
        if (err == WSAP_GIT_OK) err = read_diff_files(repo, diff, out);
        git_diff_free(diff);
        if (err != WSAP_GIT_OK) {
            wsap_diff_clear(out);
            return err;
        }
        size_t blocks = 0;
        bool omitted = false;
        for (size_t i = 0; i < out->file_count; ++i) {
            blocks += out->files[i].block_count;
            omitted |= out->files[i].omission != WSAP_DIFF_SHOWN;
        }
        if (blocks == expected || omitted) {
            set_err(repo, NULL);
            return WSAP_GIT_OK;
        }
        /* The file changed between the two reads. Hunk numbers from one
         * version must not select changes in the other. */
        wsap_diff_clear(out);
    }
    set_err(repo, "The file is changing. Try again.");
    return WSAP_GIT_ERR_IO;
}

static int add_text_block(const git_diff_delta *delta, const git_diff_hunk *hunk, void *data)
{
    (void)delta;
    if (hunk->old_start < 0 || hunk->new_start < 0 ||
        hunk->old_lines < 0 || hunk->new_lines < 0 ||
        (hunk->old_lines > 0 && hunk->old_start == 0) ||
        (hunk->new_lines > 0 && hunk->new_start == 0))
        return GIT_ERROR;
    /* An empty range names the line before it, and any other its first line. */
    uint32_t old_start = (uint32_t)hunk->old_start - (hunk->old_lines ? 1u : 0u);
    uint32_t new_start = (uint32_t)hunk->new_start - (hunk->new_lines ? 1u : 0u);
    return wsap_diff_file_add_block(data, old_start, (uint32_t)hunk->old_lines,
                                    new_start, (uint32_t)hunk->new_lines) ? 0 : GIT_EUSER;
}

wsap_git_err wsap_git_compare_text(struct wsap_diff_file *file)
{
    if (!file) return WSAP_GIT_ERR_INVALID;
    wsap_diff_file_reset(file);
    git_diff_options opts;
    (void)git_diff_options_init(&opts, GIT_DIFF_OPTIONS_VERSION);
    /* Without context, each hunk is one run of changed lines. */
    opts.context_lines = 0;
    opts.flags = GIT_DIFF_FORCE_TEXT;
    const struct wsap_diff_side *old = &file->sides[0], *new = &file->sides[1];
    int rc = git_diff_buffers(old->text ? old->text : "", old->length, NULL,
                              new->text ? new->text : "", new->length, NULL,
                              &opts, NULL, NULL, add_text_block, NULL, file);
    if (rc) {
        wsap_diff_file_reset(file);
        return rc == GIT_EUSER ? WSAP_GIT_ERR_NOMEM : WSAP_GIT_ERR_IO;
    }
    wsap_diff_file_finish(file);
    return WSAP_GIT_OK;
}

static bool hash_file_state(uint64_t *hash, const char *dir, const char *name,
                            bool missing_ok, bool review)
{
    strbuf path = {0};
    uint64_t stamp = 0;
    bool ok = sb_append_str(&path, dir) && sb_append_str(&path, "/") &&
              sb_append_str(&path, name) &&
              (editor_file_entry_stamp(path.data, review, &stamp) || (missing_ok && errno == ENOENT));
    *hash = (*hash ^ stamp) * UINT64_C(1099511628211);
    sb_free(&path);
    return ok;
}

uint64_t wsap_git_change_stamp(wsap_git *repo, const char *path)
{
    if (!repo || !repo->workdir || !path) return 0;
    char head[65] = {0};
    wsap_git_head_id(repo, head);
    uint64_t hash = editor_file_hash(head, sizeof(head));
    hash_file_state(&hash, repo->workdir, path, true, false);
    hash_file_state(&hash, git_repository_path(repo->repo), "index", true, false);
    return hash;
}

/* Another client can replace .git/index while the repository is open.
 * Start writes and commits from its current contents, never a cached copy. */
static int open_current_index(wsap_git *repo, git_index **out)
{
    int rc = git_repository_index(out, repo->repo);
    if (rc) return rc;
    rc = git_index_read(*out, 1);
    if (rc) {
        git_index_free(*out);
        *out = NULL;
    }
    return rc;
}

wsap_git_err wsap_git_stage_file(wsap_git *repo, const char *path)
{
    if (!repo || !path || !repo->workdir)
        return WSAP_GIT_ERR_INVALID;
    git_index *index = NULL;
    int rc = open_current_index(repo, &index);
    if (rc != 0)
        return git2_err(repo, rc);

    size_t full_len = strlen(repo->workdir) + 1 + strlen(path) + 1;
    char *full = malloc(full_len);
    if (!full) {
        git_index_free(index);
        return WSAP_GIT_ERR_NOMEM;
    }
    snprintf(full, full_len, "%s/%s", repo->workdir, path);
    struct stat st;
    if (lstat(full, &st) == 0)
        rc = git_index_add_bypath(index, path);
    else
        rc = git_index_remove_bypath(index, path);
    free(full);

    if (rc == 0)
        rc = git_index_write(index);
    git_index_free(index);
    if (rc != 0)
        return git2_err(repo, rc);
    set_err(repo, NULL);
    return WSAP_GIT_OK;
}

wsap_git_err wsap_git_unstage_file(wsap_git *repo, const char *path)
{
    if (!repo || !path)
        return WSAP_GIT_ERR_INVALID;

    git_index *index = NULL;
    int rc = open_current_index(repo, &index);
    if (rc != 0)
        return git2_err(repo, rc);

    git_object *head = NULL;
    rc = git_revparse_single(&head, repo->repo, "HEAD");
    if (rc == 0) {
        /* git_reset_default uses the repository's shared index. */
        git_index_free(index);
        char *path_copy = dup_str(path);
        if (!path_copy) {
            git_object_free(head);
            return WSAP_GIT_ERR_NOMEM;
        }
        char *paths[] = { path_copy };
        git_strarray ps = { .strings = paths, .count = 1 };
        rc = git_reset_default(repo->repo, head, &ps);
        free(path_copy);
        git_object_free(head);
        if (rc != 0)
            return git2_err(repo, rc);
        set_err(repo, NULL);
        return WSAP_GIT_OK;
    }

    /* Unborn branch: remove the entry directly from the index. */
    rc = git_index_remove_bypath(index, path);
    if (rc == 0)
        rc = git_index_write(index);
    git_index_free(index);
    if (rc != 0)
        return git2_err(repo, rc);
    set_err(repo, NULL);
    return WSAP_GIT_OK;
}

wsap_git_err wsap_git_stage_all(wsap_git *repo)
{
    if (!repo)
        return WSAP_GIT_ERR_INVALID;
    git_index *index = NULL;
    int rc = open_current_index(repo, &index);
    if (rc != 0)
        return git2_err(repo, rc);
    char dot[] = ".";
    char *paths[] = { dot };
    git_strarray ps = { .strings = paths, .count = 1 };
    rc = git_index_add_all(index, &ps, GIT_INDEX_ADD_DEFAULT, NULL, NULL);
    if (rc == 0)
        rc = git_index_update_all(index, &ps, NULL, NULL);
    if (rc == 0)
        rc = git_index_write(index);
    git_index_free(index);
    if (rc != 0)
        return git2_err(repo, rc);
    set_err(repo, NULL);
    return WSAP_GIT_OK;
}

wsap_git_err wsap_git_unstage_all(wsap_git *repo)
{
    if (!repo)
        return WSAP_GIT_ERR_INVALID;
    git_tree *head_tree = NULL;
    git_index *index = NULL;
    int rc = open_current_index(repo, &index);
    if (rc != 0)
        return git2_err(repo, rc);

    if (get_head_tree(repo->repo, &head_tree)) {
        rc = git_index_read_tree(index, head_tree);
        git_tree_free(head_tree);
    } else {
        rc = git_index_clear(index);
    }
    if (rc == 0)
        rc = git_index_write(index);
    git_index_free(index);
    if (rc != 0)
        return git2_err(repo, rc);
    set_err(repo, NULL);
    return WSAP_GIT_OK;
}

static void refresh_repo_index(wsap_git *repo)
{
    git_index *index = NULL;
    if (repo && repo->repo && open_current_index(repo, &index) == 0) {
        git_index_free(index);
    }
}

static bool same_diff_file(const struct wsap_diff_file *a, const struct wsap_diff_file *b)
{
    if (a->status != b->status || a->untracked != b->untracked ||
        a->block_count != b->block_count || a->omission != b->omission) return false;
    for (int i = 0; i < 2; ++i)
        if (a->modes[i] != b->modes[i] || a->content_hash[i] != b->content_hash[i] ||
            a->sides[i].line_count != b->sides[i].line_count ||
            !a->paths[i] || strcmp(a->paths[i], b->paths[i])) return false;
    return true;
}

static wsap_git_err stale_diff(wsap_git *repo)
{
    set_err(repo, "The working tree or index changed. Review the diff again.");
    return WSAP_GIT_ERR_INVALID;
}

static wsap_git_err append_lines(wsap_git *repo, strbuf *out, const struct wsap_diff_side *side,
                                  uint32_t start, uint32_t count)
{
    if (!count) return WSAP_GIT_OK;
    if (out->len && out->data[out->len - 1] != '\n') {
        set_err(repo, "Select both sides of the change to the final newline.");
        return WSAP_GIT_ERR_INVALID;
    }
    size_t at = side->starts[start];
    return sb_append_mem(out, side->text + at, side->starts[start + count] - at)
        ? WSAP_GIT_OK : WSAP_GIT_ERR_NOMEM;
}

static bool selected_line(const struct wsap_diff_lines *lines, int side, uint32_t line)
{
    return line >= lines->start[side] && line - lines->start[side] < lines->count[side];
}

/* Split rows match replacements by position. In a unified diff the user
 * can independently select any '-' or '+' line, in the order Git shows it. */
static wsap_git_err selected_bytes(wsap_git *repo, const struct wsap_diff_file *file, int index_side,
                                    const struct wsap_diff_lines *lines, bool editor, strbuf *out)
{
    const struct wsap_diff_side *base = &file->sides[index_side];
    uint32_t at = 0;
    bool changed = false;
    for (size_t i = 0; i < file->block_count; ++i) {
        const struct wsap_diff_block *b = &file->blocks[i];
        wsap_git_err err = append_lines(repo, out, base, at, b->start[index_side] - at);
        if (err) return err;
        at = b->start[index_side] + b->count[index_side];
        if (lines->paired) {
            uint32_t rows = b->count[0] > b->count[1] ? b->count[0] : b->count[1];
            for (uint32_t j = 0; j < rows; ++j) {
                bool picked;
                if (editor) {
                    /* Lines removed past a replacement belong to its last new line.
                     * A pure removal belongs to the line immediately after it. */
                    uint32_t last = b->count[1] ? b->count[1] - 1 : 0;
                    picked = selected_line(lines, 1, b->start[1] + (j < last ? j : last));
                } else {
                    picked = (j < b->count[0] && selected_line(lines, 0, b->start[0] + j)) ||
                             (j < b->count[1] && selected_line(lines, 1, b->start[1] + j));
                }
                changed |= picked;
                int side = picked ? !index_side : index_side;
                if (j < b->count[side]) {
                    err = append_lines(repo, out, &file->sides[side], b->start[side] + j, 1);
                    if (err) return err;
                }
            }
        } else {
            for (int side = 0; side < 2; ++side) {
                for (uint32_t j = 0; j < b->count[side]; ++j) {
                    uint32_t line = b->start[side] + j;
                    bool picked = selected_line(lines, side, line);
                    changed |= picked;
                    bool keep = side == index_side ? !picked : picked;
                    if (!keep) continue;
                    err = append_lines(repo, out, &file->sides[side], line, 1);
                    if (err) return err;
                }
            }
        }
    }
    if (!changed) {
        set_err(repo, "Select at least one changed line.");
        return WSAP_GIT_ERR_NOT_FOUND;
    }
    return append_lines(repo, out, base, at, base->line_count - at);
}

static wsap_git_err write_selected_index(wsap_git *repo, const struct wsap_diff_file *file,
                                         int side, const strbuf *bytes)
{
    const char *path = file->paths[side];
    const struct wsap_diff_side *base = &file->sides[side];
    git_index *index = NULL;
    int rc = open_current_index(repo, &index);
    if (rc) return git2_err(repo, rc);

    const git_index_entry *old = git_index_get_bypath(index, path, 0);
    bool absent = file->status == (side ? WSAP_DIFF_FILE_DELETED : WSAP_DIFF_FILE_ADDED);
    bool remove = file->status == (side ? WSAP_DIFF_FILE_ADDED : WSAP_DIFF_FILE_DELETED) && !bytes->len;
    bool matches = absent == !old && !git_index_get_bypath(index, path, 1) &&
        !git_index_get_bypath(index, path, 2) && !git_index_get_bypath(index, path, 3);
    if (matches && old) {
        git_blob *blob = NULL;
        rc = git_blob_lookup(&blob, repo->repo, &old->id);
        matches = !rc && old->mode == file->modes[side] && git_blob_rawsize(blob) == base->length &&
                  (!base->length || !memcmp(git_blob_rawcontent(blob), base->text, base->length));
        git_blob_free(blob);
    }
    if (!matches) {
        git_index_free(index);
        return rc ? git2_err(repo, rc) : stale_diff(repo);
    }
    if (remove) rc = git_index_remove_bypath(index, path);
    else {
        /* The index bytes can differ from the worktree even at the same size.
         * A stat cache copied from the old entry could hide the remaining diff. */
        git_index_entry entry = {.path = path, .mode = old ? old->mode : file->modes[!side]};
        if (old) {
            entry.flags = old->flags;
            entry.flags_extended = old->flags_extended;
        }
        rc = git_index_add_from_buffer(index, &entry, bytes->data ? bytes->data : "", bytes->len);
    }
    if (!rc) rc = git_index_write(index);
    git_index_free(index);
    if (rc) {
        wsap_git_err err = git2_err(repo, rc);
        refresh_repo_index(repo);
        return err;
    }
    set_err(repo, NULL);
    return WSAP_GIT_OK;
}

static wsap_git_err apply_lines(wsap_git *repo, const char *path, bool staged,
                                const struct wsap_diff_file *shown, const struct wsap_diff_lines *lines)
{
    git_diff *diff = NULL;
    wsap_git_err err = open_file_diff(repo, path, staged, DIFF_WHOLE_FILE, &diff);
    if (err) return err;
    git_patch *patch = NULL;
    struct wsap_diff_file file = {0};
    if (git_diff_num_deltas(diff) != 1) {
        if (shown) err = stale_diff(repo);
        else {
            set_err(repo, "No unstaged changes in this file.");
            err = WSAP_GIT_ERR_NOT_FOUND;
        }
    }
    if (!err) {
        int rc = git_patch_from_diff(&patch, diff, 0);
        if (rc) err = git2_err(repo, rc);
        else if (!patch) err = stale_diff(repo);
        else err = read_whole_patch(repo, patch, &file, PATCH_RAW);
    }
    git_patch_free(patch);
    git_diff_free(diff);
    if (!err && (strcmp(file.paths[0], path) || strcmp(file.paths[1], path) ||
                 (shown && !same_diff_file(shown, &file)))) err = stale_diff(repo);
    if (!err && !wsap_diff_file_can_stage_lines(&file)) {
        set_err(repo, "Line staging requires a regular text file with changes.");
        err = WSAP_GIT_ERR_UNSUPPORTED;
    }
    strbuf bytes = {0};
    if (!err) err = selected_bytes(repo, &file, staged, lines, !shown, &bytes);
    if (!err) err = write_selected_index(repo, &file, staged, &bytes);
    sb_free(&bytes);
    wsap_diff_file_clear(&file);
    return err;
}

wsap_git_err wsap_git_apply_lines(wsap_git *repo, const struct wsap_diff_file *shown, bool staged,
                                  const struct wsap_diff_lines *lines)
{
    if (!repo || !shown || !shown->paths[1] || !lines) return WSAP_GIT_ERR_INVALID;
    return apply_lines(repo, shown->paths[1], staged, shown, lines);
}

wsap_git_err wsap_git_stage_range(wsap_git *repo, const char *path,
                                  uint32_t start_line, uint32_t end_line)
{
    if (!repo || !path || !start_line || end_line < start_line) return WSAP_GIT_ERR_INVALID;
    struct wsap_diff_lines lines = {
        .start = {0, start_line - 1}, .count = {0, end_line - start_line + 1}, .paired = true,
    };
    return apply_lines(repo, path, false, NULL, &lines);
}

static wsap_git_err build_single_hunk_patch(wsap_git *repo, const char *path,
                                            bool staged, size_t hunk_index,
                                            strbuf *out_patch)
{
    memset(out_patch, 0, sizeof(*out_patch));
    git_diff *diff = NULL;
    wsap_git_err err = open_file_diff(repo, path, staged, WSAP_DIFF_CONTEXT, &diff);
    if (err != WSAP_GIT_OK)
        return err;
    if (git_diff_num_deltas(diff) == 0) {
        git_diff_free(diff);
        return WSAP_GIT_ERR_NOT_FOUND;
    }

    git_patch *patch = NULL;
    int rc = git_patch_from_diff(&patch, diff, 0);
    if (rc != 0 || !patch) {
        git_diff_free(diff);
        return rc != 0 ? git2_err(repo, rc) : WSAP_GIT_ERR_NOT_FOUND;
    }

    size_t nh = git_patch_num_hunks(patch);
    if (hunk_index >= nh) {
        git_patch_free(patch);
        git_diff_free(diff);
        return WSAP_GIT_ERR_NOT_FOUND;
    }

    const git_diff_hunk *gh = NULL;
    size_t nlines = 0;
    if (git_patch_get_hunk(&gh, &nlines, patch, hunk_index) != 0 || !gh) {
        git_patch_free(patch);
        git_diff_free(diff);
        return WSAP_GIT_ERR_NOT_FOUND;
    }

    const git_diff_delta *delta = git_patch_get_delta(patch);
    bool is_new = (delta && (delta->status == GIT_DELTA_ADDED ||
                             delta->status == GIT_DELTA_UNTRACKED));
    bool is_deleted = (delta && delta->status == GIT_DELTA_DELETED);
    const char *old_path = (delta && delta->old_file.path) ? delta->old_file.path : path;
    const char *new_path = (delta && delta->new_file.path) ? delta->new_file.path : path;

    bool ok = sb_append_fmt(out_patch, "diff --git a/%s b/%s\n", old_path, new_path);
    if (ok && is_new) {
        uint32_t mode = (delta && delta->new_file.mode) ? delta->new_file.mode : 0100644u;
        ok = sb_append_fmt(out_patch, "new file mode %06o\n", (unsigned)mode) &&
             sb_append_str(out_patch, "--- /dev/null\n");
    } else if (ok) {
        if (is_deleted) {
            uint32_t mode = (delta && delta->old_file.mode) ? delta->old_file.mode : 0100644u;
            ok = sb_append_fmt(out_patch, "deleted file mode %06o\n", (unsigned)mode);
        }
        if (ok)
            ok = sb_append_fmt(out_patch, "--- a/%s\n", old_path);
    }
    if (ok) {
        if (is_deleted)
            ok = sb_append_str(out_patch, "+++ /dev/null\n");
        else
            ok = sb_append_fmt(out_patch, "+++ b/%s\n", new_path);
    }

    if (ok)
        ok = sb_append_mem(out_patch, gh->header, gh->header_len);
    if (ok && (gh->header_len == 0 || gh->header[gh->header_len - 1] != '\n'))
        ok = sb_append_mem(out_patch, "\n", 1);

    for (size_t li = 0; ok && li < nlines; li++) {
        const git_diff_line *gl = NULL;
        if (git_patch_get_line_in_hunk(&gl, patch, hunk_index, li) != 0 || !gl)
            continue;
        char origin = gl->origin;
        if (origin == GIT_DIFF_LINE_CONTEXT ||
            origin == GIT_DIFF_LINE_ADDITION ||
            origin == GIT_DIFF_LINE_DELETION) {
            ok = sb_append_mem(out_patch, &origin, 1) &&
                 sb_append_mem(out_patch, gl->content, gl->content_len);
        } else if (origin == GIT_DIFF_LINE_CONTEXT_EOFNL ||
                   origin == GIT_DIFF_LINE_ADD_EOFNL ||
                   origin == GIT_DIFF_LINE_DEL_EOFNL) {
            ok = sb_append_mem(out_patch, gl->content, gl->content_len);
        }
    }

    git_patch_free(patch);
    git_diff_free(diff);
    if (!ok || !out_patch->data) {
        sb_free(out_patch);
        return WSAP_GIT_ERR_NOMEM;
    }
    return WSAP_GIT_OK;
}

wsap_git_err wsap_git_apply_hunk(wsap_git *repo, const char *patch,
                                 bool cached, bool reverse)
{
    if (!repo || !patch || !patch[0])
        return WSAP_GIT_ERR_INVALID;
    const char *cli_args[4];
    size_t n = 0;
    cli_args[n++] = "apply";
    if (cached)
        cli_args[n++] = "--cached";
    if (reverse)
        cli_args[n++] = "--reverse";
    cli_args[n++] = "-";
    if (!run_git_cli(repo, cli_args, n, patch, strlen(patch), NULL))
        return WSAP_GIT_ERR_GIT;
    if (cached)
        refresh_repo_index(repo);
    return WSAP_GIT_OK;
}

static wsap_git_err apply_indexed_hunk(wsap_git *repo, const char *path,
                                       bool staged, size_t hunk_index,
                                       bool cached, bool reverse)
{
    if (!repo || !path || !path[0])
        return WSAP_GIT_ERR_INVALID;
    strbuf patch_sb = { 0 };
    wsap_git_err err = build_single_hunk_patch(repo, path, staged, hunk_index, &patch_sb);
    if (err != WSAP_GIT_OK) {
        sb_free(&patch_sb);
        return err;
    }
    err = wsap_git_apply_hunk(repo, patch_sb.data, cached, reverse);
    sb_free(&patch_sb);
    return err;
}

wsap_git_err wsap_git_stage_hunk(wsap_git *repo, const char *path,
                                 size_t hunk_index)
{
    return apply_indexed_hunk(repo, path, false, hunk_index, true, false);
}

wsap_git_err wsap_git_unstage_hunk(wsap_git *repo, const char *path,
                                   size_t hunk_index)
{
    return apply_indexed_hunk(repo, path, true, hunk_index, true, true);
}

wsap_git_err wsap_git_discard_hunk(wsap_git *repo, const char *path,
                                   size_t hunk_index)
{
    return apply_indexed_hunk(repo, path, false, hunk_index, false, true);
}

wsap_git_err wsap_git_list_changes(wsap_git *repo, bool untracked, struct wsap_git_changes *out)
{
    if (!out) return WSAP_GIT_ERR_INVALID;
    *out = (struct wsap_git_changes){0};
    if (!repo || !repo->workdir) return WSAP_GIT_ERR_INVALID;
    git_diff_options opts;
    (void)git_diff_options_init(&opts, GIT_DIFF_OPTIONS_VERSION);
    opts.flags = GIT_DIFF_INCLUDE_TYPECHANGE | GIT_DIFF_IGNORE_SUBMODULES;
    if (untracked)
        opts.flags |= GIT_DIFF_INCLUDE_UNTRACKED | GIT_DIFF_RECURSE_UNTRACKED_DIRS;
    git_index *index = NULL;
    git_diff *diff = NULL;
    int rc = open_current_index(repo, &index);
    if (rc == 0) rc = git_diff_index_to_workdir(&diff, repo->repo, index, &opts);
    git_index_free(index);
    if (rc != 0) return git2_err(repo, rc);
    size_t total = git_diff_num_deltas(diff);
    wsap_git_err err = WSAP_GIT_OK;
    if (total && !(out->paths = calloc(total, sizeof(*out->paths)))) err = WSAP_GIT_ERR_NOMEM;
    out->version = editor_file_hash(repo->workdir, strlen(repo->workdir));
    for (size_t i = 0; err == WSAP_GIT_OK && i < total; ++i) {
        const git_diff_delta *delta = git_diff_get_delta(diff, i);
        if (untracked ? delta->status != GIT_DELTA_UNTRACKED
                      : (delta->status != GIT_DELTA_MODIFIED && delta->status != GIT_DELTA_DELETED &&
                         delta->status != GIT_DELTA_TYPECHANGE)) continue;
        const char *rel = delta->new_file.path;
        if (!is_safe_relpath(rel)) {
            err = WSAP_GIT_ERR_INVALID;
            break;
        }
        /* A nested repository can appear as one untracked directory. Never
         * expand it into a recursive operation on unreviewed files. */
        if (rel[strlen(rel) - 1] == '/' || delta->new_file.mode == GIT_FILEMODE_COMMIT ||
            delta->old_file.mode == GIT_FILEMODE_COMMIT) continue;
        if (!(out->paths[out->count] = dup_str(rel))) {
            err = WSAP_GIT_ERR_NOMEM;
            break;
        }
        ++out->count;
        out->version ^= editor_file_hash((const char *)delta->old_file.id.id,
                                         sizeof(delta->old_file.id.id));
        out->version ^= ((uint64_t)delta->old_file.mode << 32) | delta->new_file.mode;
        if (!hash_file_state(&out->version, repo->workdir, rel,
                             delta->status == GIT_DELTA_DELETED, true)) {
            err = WSAP_GIT_ERR_IO;
            break;
        }
    }
    git_diff_free(diff);
    if (err != WSAP_GIT_OK) wsap_git_changes_clear(out);
    return err;
}

wsap_git_err wsap_git_restore_files(wsap_git *repo, char **paths, size_t count)
{
    if (!repo || !repo->workdir || !paths || !count) return WSAP_GIT_ERR_INVALID;
    git_index *index = NULL;
    int rc = open_current_index(repo, &index);
    if (rc != 0) return git2_err(repo, rc);
    for (size_t i = 0; i < count; ++i) {
        strbuf target = {0};
        struct stat st;
        bool valid = is_safe_relpath(paths[i]) && git_index_get_bypath(index, paths[i], 0) &&
                     sb_append_str(&target, repo->workdir) && sb_append_str(&target, "/") &&
                     sb_append_str(&target, paths[i]) &&
                     (lstat(target.data, &st) == 0 ? S_ISREG(st.st_mode) || S_ISLNK(st.st_mode)
                                                   : errno == ENOENT);
        sb_free(&target);
        if (!valid) {
            set_err(repo, "A reviewed path no longer names a tracked file");
            git_index_free(index);
            return WSAP_GIT_ERR_NOT_FOUND;
        }
    }
    git_checkout_options opts;
    (void)git_checkout_options_init(&opts, GIT_CHECKOUT_OPTIONS_VERSION);
    /* A zero-length pathspec means every file. A filename can contain Git
     * pattern syntax, so each entry must be an exact path. */
    opts.checkout_strategy = GIT_CHECKOUT_FORCE | GIT_CHECKOUT_DISABLE_PATHSPEC_MATCH;
    opts.paths.strings = paths;
    opts.paths.count = count;
    rc = git_checkout_index(repo->repo, index, &opts);
    git_index_free(index);
    if (rc != 0) return git2_err(repo, rc);
    set_err(repo, NULL);
    return WSAP_GIT_OK;
}

wsap_git_err wsap_git_restore_file(wsap_git *repo, const char *path)
{
    if (!path) return WSAP_GIT_ERR_INVALID;
    char *copy = dup_str(path);
    if (!copy) return WSAP_GIT_ERR_NOMEM;
    wsap_git_err result = wsap_git_restore_files(repo, &copy, 1);
    free(copy);
    return result;
}

wsap_git_err wsap_git_commit(wsap_git *repo, const char *message, bool amend,
                             char out_hash[41])
{
    if (!repo || !message || message[0] == '\0')
        return WSAP_GIT_ERR_INVALID;

    git_signature *sig = NULL;
    int rc = git_signature_default(&sig, repo->repo);
    if (rc != 0)
        return git2_err(repo, rc);

    git_index *index = NULL;
    rc = open_current_index(repo, &index);
    if (rc != 0) {
        git_signature_free(sig);
        return git2_err(repo, rc);
    }

    git_oid tree_oid;
    rc = git_index_write_tree(&tree_oid, index);
    git_index_free(index);
    if (rc != 0) {
        git_signature_free(sig);
        return git2_err(repo, rc);
    }

    git_tree *tree = NULL;
    rc = git_tree_lookup(&tree, repo->repo, &tree_oid);
    if (rc != 0) {
        git_signature_free(sig);
        return git2_err(repo, rc);
    }

    git_oid commit_oid;
    git_commit *parent = NULL;
    git_oid head_oid;
    bool has_head = (git_reference_name_to_id(&head_oid, repo->repo, "HEAD") == 0);
    if (has_head)
        rc = git_commit_lookup(&parent, repo->repo, &head_oid);

    if (rc == 0) {
        if (amend) {
            if (!parent) {
                git_tree_free(tree);
                git_signature_free(sig);
                set_err(repo, "Cannot amend without an existing HEAD commit");
                return WSAP_GIT_ERR_NOT_FOUND;
            }
            rc = git_commit_amend(&commit_oid, parent, "HEAD",
                                  NULL, sig, NULL, message, tree);
        } else if (parent) {
            rc = git_commit_create_v(&commit_oid, repo->repo, "HEAD",
                                     sig, sig, NULL, message, tree, 1, parent);
        } else {
            rc = git_commit_create_v(&commit_oid, repo->repo, "HEAD",
                                     sig, sig, NULL, message, tree, 0);
        }
    }

    git_commit_free(parent);
    git_tree_free(tree);
    git_signature_free(sig);
    if (rc != 0)
        return git2_err(repo, rc);

    if (out_hash)
        git_oid_tostr(out_hash, 41, &commit_oid);
    set_err(repo, NULL);
    return WSAP_GIT_OK;
}

/* A background history walk owns all libgit2 objects. Keep only the committed
 * bytes and attributed ranges so later edits need no repository access. */
struct blame_span {
    wsap_git_blame credit;
    size_t end; /* Exclusive, using zero-based line indices. */
};

struct wsap_git_blame_source {
    char *text;
    size_t length;
    struct blame_span *spans;
    size_t count;
};

size_t wsap_git_blame_source_size(const wsap_git_blame_source *source)
{
    return source ? source->length : 0;
}

void wsap_git_blame_source_free(wsap_git_blame_source *source)
{
    if (!source) return;
    for (size_t i = 0; i < source->count; ++i)
        wsap_git_blame_free(&source->spans[i].credit);
    free(source->spans);
    free(source->text);
    free(source);
}

static wsap_git_err blame_text(const char *bytes, size_t length, char **out, size_t *out_length)
{
    /* Compare the same decoded bytes the editor presents, including its
     * handling of a UTF-8 byte order mark. */
    struct editor_encoding_info encoding = editor_encoding_detect(bytes, length);
    bool lossy = false;
    *out = editor_encoding_decode(bytes, length, encoding, out_length, &lossy);
    if (!*out) return WSAP_GIT_ERR_NOMEM;
    if (lossy) {
        free(*out);
        *out = NULL;
        return WSAP_GIT_ERR_IO;
    }
    return WSAP_GIT_OK;
}

wsap_git_err wsap_git_blame_load(wsap_git *repo, const char *path, const char *revision,
                                 wsap_git_blame_source **out)
{
    if (!out) return WSAP_GIT_ERR_INVALID;
    *out = NULL;
    if (!repo || !is_safe_relpath(path)) return WSAP_GIT_ERR_INVALID;
    git_blame_options opts;
    (void)git_blame_options_init(&opts, GIT_BLAME_OPTIONS_VERSION);
    /* Pin both the history and the file to the same commit, even if HEAD
     * moves between the two lookups. */
    if (revision && (strlen(revision) != 40 || git_oid_fromstr(&opts.newest_commit, revision)))
        return WSAP_GIT_ERR_INVALID;
    int rc = revision ? 0 : git_reference_name_to_id(&opts.newest_commit, repo->repo, "HEAD");
    git_object *commit = NULL, *blob = NULL;
    if (!rc) rc = git_object_lookup(&commit, repo->repo, &opts.newest_commit, GIT_OBJECT_COMMIT);
    if (!rc) rc = git_object_lookup_bypath(&blob, commit, path, GIT_OBJECT_BLOB);
    git_object_free(commit);
    if (rc) return git2_err(repo, rc);

    wsap_git_blame_source *source = calloc(1, sizeof(*source));
    wsap_git_err err = WSAP_GIT_ERR_NOMEM;
    if (source) {
        const char *raw = git_blob_rawcontent((git_blob *)blob);
        git_object_size_t raw_size = git_blob_rawsize((git_blob *)blob);
        if (raw_size <= (git_object_size_t)SIZE_MAX)
            err = blame_text(raw ? raw : "", (size_t)raw_size, &source->text, &source->length);
    }
    git_object_free(blob);
    if (err) {
        wsap_git_blame_source_free(source);
        return err;
    }

    git_blame *blame = NULL;
    if (source->length) rc = git_blame_file(&blame, repo->repo, path, &opts);
    if (rc) {
        wsap_git_blame_source_free(source);
        return git2_err(repo, rc);
    }
    uint32_t count = blame ? git_blame_get_hunk_count(blame) : 0;
    if (count) source->spans = calloc(count, sizeof(*source->spans));
    if (count && !source->spans) {
        git_blame_free(blame);
        wsap_git_blame_source_free(source);
        return WSAP_GIT_ERR_NOMEM;
    }

    /* Reuse recent summaries across disjoint hunks from the same commit. */
    const wsap_git_blame *recent[16] = {0};
    size_t next = 0;
    for (uint32_t i = 0; i < count; ++i) {
        const git_blame_hunk *hunk = git_blame_get_hunk_byindex(blame, i);
        if (!hunk || !hunk->final_start_line_number || !hunk->lines_in_hunk ||
            git_oid_is_zero(&hunk->final_commit_id)) continue;
        struct blame_span *span = &source->spans[source->count++];
        wsap_git_blame *credit = &span->credit;
        credit->line = hunk->final_start_line_number;
        span->end = credit->line - 1 + hunk->lines_in_hunk;
        git_oid_tostr(credit->hash, sizeof(credit->hash), &hunk->final_commit_id);
        git_oid_tostr(credit->short_hash, 8, &hunk->final_commit_id);
        const git_signature *sig = hunk->final_signature;
        credit->author = dup_str(sig && sig->name ? sig->name : "");
        credit->email = dup_str(sig && sig->email ? sig->email : "");
        credit->timestamp = sig ? sig->when.time : 0;
        for (size_t j = 0; j < 16 && recent[j]; ++j) {
            if (!strcmp(recent[j]->hash, credit->hash)) {
                credit->summary = dup_str(recent[j]->summary);
                break;
            }
        }
        if (!credit->summary) {
            git_commit *origin = NULL;
            if (!git_commit_lookup(&origin, repo->repo, &hunk->final_commit_id)) {
                credit->summary = commit_summary_dup(origin);
                git_commit_free(origin);
            } else {
                credit->summary = dup_str("");
            }
            recent[next++ % 16] = credit;
        }
        if (!credit->author || !credit->email || !credit->summary) {
            git_blame_free(blame);
            wsap_git_blame_source_free(source);
            return WSAP_GIT_ERR_NOMEM;
        }
    }
    git_blame_free(blame);
    *out = source;
    set_err(repo, NULL);
    return WSAP_GIT_OK;
}

struct blame_walk {
    const wsap_git_blame_source *source;
    wsap_git_blame_hunk_cb cb;
    void *ud;
    size_t span, old_line, new_line;
};

/* Intersect an unchanged run of lines with the original blame ranges. */
static void blame_unchanged(struct blame_walk *walk, size_t end)
{
    while (walk->span < walk->source->count && walk->old_line < end) {
        const struct blame_span *span = &walk->source->spans[walk->span];
        const wsap_git_blame *credit = &span->credit;
        size_t first = credit->line - 1;
        if (first >= end) break;
        if (first < walk->old_line) first = walk->old_line;
        size_t last = span->end < end ? span->end : end;
        if (first < last) {
            wsap_git_blame_hunk_info info = {
                .start_line = walk->new_line + (first - walk->old_line) + 1,
                .line_count = last - first, .hash = credit->hash,
                .author = credit->author, .email = credit->email,
                .timestamp = credit->timestamp, .summary = credit->summary,
            };
            memcpy(info.short_hash, credit->short_hash, sizeof(info.short_hash));
            walk->cb(&info, walk->ud);
        }
        if (span->end > end) break;
        ++walk->span;
    }
}

static int blame_change(const git_diff_delta *delta, const git_diff_hunk *hunk, void *payload)
{
    (void)delta;
    struct blame_walk *walk = payload;
    if (hunk->old_start < 0 || hunk->new_start < 0 ||
        hunk->old_lines < 0 || hunk->new_lines < 0 ||
        (hunk->old_lines > 0 && hunk->old_start == 0) ||
        (hunk->new_lines > 0 && hunk->new_start == 0)) {
        return -1;
    }
    /* A zero-length side of a unified diff names the line before the gap. */
    size_t old = (size_t)hunk->old_start - (size_t)(hunk->old_lines > 0);
    size_t now = (size_t)hunk->new_start - (size_t)(hunk->new_lines > 0);
    if (old < walk->old_line || now < walk->new_line ||
        old - walk->old_line != now - walk->new_line) return -1;
    blame_unchanged(walk, old);
    walk->old_line = old + (size_t)hunk->old_lines;
    walk->new_line = now + (size_t)hunk->new_lines;
    return 0;
}

wsap_git_err wsap_git_blame_buffer_iter(const wsap_git_blame_source *source,
                                        const char *text, size_t length,
                                        wsap_git_blame_hunk_cb cb, void *ud)
{
    if (!source || (!text && length) || !cb) return WSAP_GIT_ERR_INVALID;
    if (!length || !source->count) return WSAP_GIT_OK;
    struct blame_walk walk = { .source = source, .cb = cb, .ud = ud };
    if (source->length != length || memcmp(source->text, text, length)) {
        git_diff_options opts;
        (void)git_diff_options_init(&opts, GIT_DIFF_OPTIONS_VERSION);
        opts.flags = GIT_DIFF_FORCE_TEXT;
        opts.context_lines = 0;
        if (git_diff_buffers(source->text, source->length, NULL, text, length, NULL,
                             &opts, NULL, NULL, blame_change, NULL, &walk))
            return WSAP_GIT_ERR_GIT;
    }
    blame_unchanged(&walk, source->spans[source->count - 1].end);
    return WSAP_GIT_OK;
}

static void blame_pick_line(const wsap_git_blame_hunk_info *info, void *ud)
{
    wsap_git_blame *out = ud;
    if (out->hash[0] || out->line < info->start_line || out->line - info->start_line >= info->line_count) return;
    snprintf(out->hash, sizeof(out->hash), "%s", info->hash);
    memcpy(out->short_hash, info->short_hash, sizeof(out->short_hash));
    out->author = dup_str(info->author);
    out->email = dup_str(info->email);
    out->summary = dup_str(info->summary);
    out->timestamp = info->timestamp;
}

static wsap_git_err blame_line_result(wsap_git_err err, wsap_git_blame *out_blame)
{
    if (!err && !out_blame->hash[0]) err = WSAP_GIT_ERR_NOT_FOUND;
    if (!err && (!out_blame->author || !out_blame->email || !out_blame->summary))
        err = WSAP_GIT_ERR_NOMEM;
    if (err) wsap_git_blame_free(out_blame);
    return err;
}

wsap_git_err wsap_git_blame_buffer(const wsap_git_blame_source *source,
                                   const char *text, size_t length, size_t line,
                                   wsap_git_blame *out_blame)
{
    if (!out_blame || !line) return WSAP_GIT_ERR_INVALID;
    *out_blame = (wsap_git_blame){ .line = line };
    wsap_git_err err = wsap_git_blame_buffer_iter(source, text, length, blame_pick_line, out_blame);
    return blame_line_result(err, out_blame);
}

wsap_git_err wsap_git_blame_iter(wsap_git *repo, const char *path,
                                 wsap_git_blame_hunk_cb cb, void *ud)
{
    if (!repo || !repo->workdir || !cb) return WSAP_GIT_ERR_INVALID;
    wsap_git_blame_source *source = NULL;
    wsap_git_err err = wsap_git_blame_load(repo, path, NULL, &source);
    if (err) return err;
    size_t path_len = strlen(repo->workdir) + strlen(path) + 2;
    char *full = malloc(path_len);
    if (full) snprintf(full, path_len, "%s/%s", repo->workdir, path);
    size_t len = 0;
    char *raw = full ? editor_file_read(full, &len) : NULL;
    if (!raw) {
        err = !full ? WSAP_GIT_ERR_NOMEM : errno == ENOENT ? WSAP_GIT_ERR_NOT_FOUND : WSAP_GIT_ERR_IO;
    } else {
        char *text = NULL;
        err = blame_text(raw, len, &text, &len);
        if (!err) err = wsap_git_blame_buffer_iter(source, text, len, cb, ud);
        free(text);
    }
    free(raw);
    free(full);
    wsap_git_blame_source_free(source);
    return err;
}

wsap_git_err wsap_git_blame_file(wsap_git *repo, const char *path, size_t line,
                                 wsap_git_blame *out_blame)
{
    if (!out_blame || !line) return WSAP_GIT_ERR_INVALID;
    *out_blame = (wsap_git_blame){ .line = line };
    wsap_git_err err = wsap_git_blame_iter(repo, path, blame_pick_line, out_blame);
    return blame_line_result(err, out_blame);
}

wsap_git_err wsap_git_list_branches(wsap_git *repo,
                                    wsap_git_branch **out_branches,
                                    size_t *out_count)
{
    if (!repo || !out_branches || !out_count)
        return WSAP_GIT_ERR_INVALID;
    *out_branches = NULL;
    *out_count = 0;

    git_branch_iterator *it = NULL;
    int rc = git_branch_iterator_new(&it, repo->repo, GIT_BRANCH_ALL);
    if (rc != 0)
        return git2_err(repo, rc);

    wsap_git_branch *arr = NULL;
    size_t count = 0;
    size_t cap = 0;
    git_reference *ref = NULL;
    git_branch_t type;

    while ((rc = git_branch_next(&ref, &type, it)) == 0) {
        const char *name = NULL;
        if (git_branch_name(&name, ref) == 0 && name) {
            if (count == cap) {
                size_t next_cap = cap ? cap * 2 : 8;
                wsap_git_branch *next = realloc(arr, next_cap * sizeof(*next));
                if (!next) {
                    git_reference_free(ref);
                    git_branch_iterator_free(it);
                    wsap_git_branches_free(arr, count);
                    return WSAP_GIT_ERR_NOMEM;
                }
                arr = next;
                cap = next_cap;
            }
            arr[count].name = dup_str(name);
            arr[count].is_remote = (type == GIT_BRANCH_REMOTE);
            arr[count].is_head = (type == GIT_BRANCH_LOCAL) && (git_branch_is_head(ref) == 1);
            if (!arr[count].name) {
                git_reference_free(ref);
                git_branch_iterator_free(it);
                wsap_git_branches_free(arr, count);
                return WSAP_GIT_ERR_NOMEM;
            }
            count++;
        }
        git_reference_free(ref);
    }

    git_branch_iterator_free(it);
    if (rc != GIT_ITEROVER) {
        wsap_git_branches_free(arr, count);
        return git2_err(repo, rc);
    }
    *out_branches = arr;
    *out_count = count;
    set_err(repo, NULL);
    return WSAP_GIT_OK;
}

wsap_git_err wsap_git_current_branch(wsap_git *repo, char *out_name, size_t cap)
{
    if (!repo || !out_name || cap == 0)
        return WSAP_GIT_ERR_INVALID;
    out_name[0] = '\0';

    git_reference *head = NULL;
    int rc = git_repository_head(&head, repo->repo);
    if (rc != 0)
        return rc == GIT_EUNBORNBRANCH || rc == GIT_ENOTFOUND
            ? WSAP_GIT_ERR_NOT_FOUND
            : git2_err(repo, rc);

    if (!git_reference_is_branch(head)) {
        git_reference_free(head);
        return WSAP_GIT_ERR_NOT_FOUND;
    }
    const char *shorthand = git_reference_shorthand(head);
    if (!shorthand) {
        git_reference_free(head);
        return WSAP_GIT_ERR_NOT_FOUND;
    }
    size_t len = strlen(shorthand);
    if (len + 1 > cap) {
        git_reference_free(head);
        return WSAP_GIT_ERR_INVALID;
    }
    memcpy(out_name, shorthand, len + 1);
    git_reference_free(head);
    set_err(repo, NULL);
    return WSAP_GIT_OK;
}

wsap_git_err wsap_git_checkout_branch(wsap_git *repo, const char *name)
{
    if (!repo || !name || name[0] == '\0')
        return WSAP_GIT_ERR_INVALID;

    git_reference *ref = NULL;
    int rc = git_branch_lookup(&ref, repo->repo, name, GIT_BRANCH_LOCAL);
    if (rc != 0)
        return git2_err(repo, rc);

    git_object *target = NULL;
    rc = git_reference_peel(&target, ref, GIT_OBJECT_TREE);
    if (rc != 0) {
        git_reference_free(ref);
        return git2_err(repo, rc);
    }

    git_checkout_options opts;
    (void)git_checkout_options_init(&opts, GIT_CHECKOUT_OPTIONS_VERSION);
    opts.checkout_strategy = GIT_CHECKOUT_SAFE;
    rc = git_checkout_tree(repo->repo, target, &opts);
    git_object_free(target);
    if (rc == 0)
        rc = git_repository_set_head(repo->repo, git_reference_name(ref));
    git_reference_free(ref);
    if (rc != 0)
        return git2_err(repo, rc);
    set_err(repo, NULL);
    return WSAP_GIT_OK;
}

wsap_git_err wsap_git_create_branch(wsap_git *repo, const char *name,
                                    bool checkout)
{
    if (!repo || !name || name[0] == '\0')
        return WSAP_GIT_ERR_INVALID;

    git_oid head_oid;
    int rc = git_reference_name_to_id(&head_oid, repo->repo, "HEAD");
    if (rc != 0)
        return git2_err(repo, rc);

    git_commit *commit = NULL;
    rc = git_commit_lookup(&commit, repo->repo, &head_oid);
    if (rc != 0)
        return git2_err(repo, rc);

    git_reference *branch = NULL;
    rc = git_branch_create(&branch, repo->repo, name, commit, 0);
    git_commit_free(commit);
    git_reference_free(branch);
    if (rc != 0)
        return git2_err(repo, rc);

    if (checkout)
        return wsap_git_checkout_branch(repo, name);
    set_err(repo, NULL);
    return WSAP_GIT_OK;
}

wsap_git_err wsap_git_delete_branch(wsap_git *repo, const char *name,
                                    bool force)
{
    if (!repo || !name || name[0] == '\0')
        return WSAP_GIT_ERR_INVALID;

    git_reference *branch = NULL;
    int rc = git_branch_lookup(&branch, repo->repo, name, GIT_BRANCH_LOCAL);
    if (rc != 0)
        return git2_err(repo, rc);

    if (git_branch_is_head(branch) == 1) {
        git_reference_free(branch);
        set_err(repo, "Cannot delete the currently checked-out branch");
        return WSAP_GIT_ERR_INVALID;
    }

    if (!force) {
        git_oid head_oid;
        git_oid branch_oid;
        if (git_reference_name_to_id(&head_oid, repo->repo, "HEAD") == 0 &&
            git_reference_target(branch)) {
            branch_oid = *git_reference_target(branch);
            git_oid base_oid;
            if (git_merge_base(&base_oid, repo->repo, &head_oid, &branch_oid) != 0 ||
                !git_oid_equal(&base_oid, &branch_oid)) {
                git_reference_free(branch);
                set_err(repo, "Branch is not fully merged into HEAD");
                return WSAP_GIT_ERR_GIT;
            }
        }
    }

    rc = git_branch_delete(branch);
    git_reference_free(branch);
    if (rc != 0)
        return git2_err(repo, rc);
    set_err(repo, NULL);
    return WSAP_GIT_OK;
}

static bool read_commit_info(wsap_git_commit_info *info, git_commit *commit, bool searchable)
{
    *info = (wsap_git_commit_info){0};
    const git_oid *id = git_commit_id(commit);
    git_oid_tostr(info->hash, sizeof(info->hash), id);
    git_oid_tostr(info->short_hash, 8, id);
    const git_signature *author = git_commit_author(commit);
    info->author = dup_str(author && author->name ? author->name : "");
    info->summary = commit_summary_dup(commit);
    const char *body = searchable ? git_commit_body(commit) : NULL;
    if (body && *body) info->body = dup_str(body);
    info->timestamp = git_commit_time(commit);
    unsigned parents = git_commit_parentcount(commit);
    info->parent_count = (uint8_t)(parents < 4 ? parents : 4);
    for (unsigned i = 0; i < info->parent_count; i++)
        git_oid_tostr(info->parent_hashes[i], sizeof(info->parent_hashes[i]),
                      git_commit_parent_id(commit, i));
    return info->author && info->summary && (!body || !*body || info->body);
}

/* A missing entry in the parent can be an addition or a rename. Only that
 * boundary needs a tree diff and similarity detection. */
static int follow_rename(git_repository *repo, git_tree *base, git_tree *tree,
                         char **path, bool *stop)
{
    git_diff *diff = NULL;
    int rc = git_diff_tree_to_tree(&diff, repo, base, tree, NULL);
    git_diff_find_options options;
    if (!rc) rc = git_diff_find_options_init(&options, GIT_DIFF_FIND_OPTIONS_VERSION);
    if (!rc) {
        options.flags = GIT_DIFF_FIND_RENAMES;
        rc = git_diff_find_similar(diff, &options);
    }
    *stop = true;
    for (size_t i = 0; !rc && i < git_diff_num_deltas(diff); ++i) {
        const git_diff_delta *d = git_diff_get_delta(diff, i);
        if (d->status != GIT_DELTA_RENAMED || !d->new_file.path || !d->old_file.path ||
            strcmp(d->new_file.path, *path)) continue;
        char *old_path = dup_str(d->old_file.path);
        if (!old_path) {
            rc = GIT_ERROR;
            break;
        }
        free(*path);
        *path = old_path;
        *stop = false;
        break;
    }
    git_diff_free(diff);
    return rc;
}

static int touches_file(git_repository *repo, git_commit *commit, char **path,
                        bool *changed, bool *stop)
{
    git_tree *tree = NULL, *base = NULL;
    git_tree_entry *now = NULL, *before = NULL;
    git_commit *parent = NULL;
    int rc = git_commit_tree(&tree, commit);
    if (!rc) rc = git_tree_entry_bypath(&now, tree, *path);
    if (rc == GIT_ENOTFOUND) {
        *changed = false;
        *stop = true;
        rc = 0;
    } else if (!rc && git_commit_parentcount(commit)) {
        rc = git_commit_parent(&parent, commit, 0);
        if (!rc) rc = git_commit_tree(&base, parent);
        if (!rc) {
            rc = git_tree_entry_bypath(&before, base, *path);
            if (!rc) {
                *changed = !git_oid_equal(git_tree_entry_id(now), git_tree_entry_id(before)) ||
                           git_tree_entry_filemode(now) != git_tree_entry_filemode(before);
            } else if (rc == GIT_ENOTFOUND) {
                rc = follow_rename(repo, base, tree, path, stop);
            }
        }
    }
    git_tree_entry_free(before);
    git_tree_entry_free(now);
    git_commit_free(parent);
    git_tree_free(base);
    git_tree_free(tree);
    return rc;
}

wsap_git_err wsap_git_read_history(wsap_git *repo, const wsap_git_history_query *query,
                                   size_t max_count, wsap_git_commit_info **out_commits,
                                   size_t *out_count)
{
    if (!repo || !out_commits || !out_count) return WSAP_GIT_ERR_INVALID;
    *out_commits = NULL;
    *out_count = 0;
    if (!max_count) return WSAP_GIT_OK;
    if (max_count > SIZE_MAX / sizeof(wsap_git_commit_info)) return WSAP_GIT_ERR_INVALID;
    const char *file = query ? query->path : NULL;
    git_oid oid;
    if ((file && !is_safe_relpath(file)) || (query && query->head &&
        (strlen(query->head) != 40 || git_oid_fromstr(&oid, query->head)))) return WSAP_GIT_ERR_INVALID;

    char *path = file ? dup_str(file) : NULL;
    if (file && !path) return WSAP_GIT_ERR_NOMEM;
    git_revwalk *walk = NULL;
    int rc = git_revwalk_new(&walk, repo->repo);
    if (!rc) rc = path ? git_revwalk_simplify_first_parent(walk)
                       : git_revwalk_sorting(walk, GIT_SORT_TOPOLOGICAL | GIT_SORT_TIME);
    if (!rc) rc = query && query->head ? git_revwalk_push(walk, &oid) : git_revwalk_push_head(walk);
    wsap_git_commit_info *arr = NULL;
    size_t count = 0, cap = 0;
    wsap_git_err error = WSAP_GIT_OK;
    bool stop = false;
    while (!rc && !stop && count < max_count) {
        if (query && query->cancelled && query->cancelled(query->data)) break;
        rc = git_revwalk_next(&oid, walk);
        if (rc) break;
        git_commit *commit = NULL;
        rc = git_commit_lookup(&commit, repo->repo, &oid);
        bool changed = true;
        if (!rc && path) rc = touches_file(repo->repo, commit, &path, &changed, &stop);
        if (rc || !changed) {
            git_commit_free(commit);
            continue;
        }
        if (count == cap) {
            size_t next = cap ? cap * 2 : 16;
            if (next > max_count) next = max_count;
            wsap_git_commit_info *grown = realloc(arr, next * sizeof(*arr));
            if (!grown) {
                git_commit_free(commit);
                error = WSAP_GIT_ERR_NOMEM;
                break;
            }
            arr = grown;
            cap = next;
        }
        bool ok = read_commit_info(&arr[count++], commit, query != NULL);
        git_commit_free(commit);
        if (!ok) {
            error = WSAP_GIT_ERR_NOMEM;
            break;
        }
    }
    if (rc && rc != GIT_ITEROVER) error = git2_err(repo, rc);
    git_revwalk_free(walk);
    free(path);
    if (error != WSAP_GIT_OK) {
        wsap_git_commits_free(arr, count);
        return error;
    }
    *out_commits = arr;
    *out_count = count;
    set_err(repo, NULL);
    return WSAP_GIT_OK;
}

wsap_git_err wsap_git_list_commits(wsap_git *repo, size_t max_count,
                                   wsap_git_commit_info **out_commits,
                                   size_t *out_count)
{
    return wsap_git_read_history(repo, NULL, max_count, out_commits, out_count);
}

wsap_git_err wsap_git_resolve_commit(wsap_git *repo, const char *hash, char full[41])
{
    if (!repo || !hash || !full)
        return WSAP_GIT_ERR_INVALID;
    size_t n = strlen(hash);
    git_oid id;
    if (n < 4 || n > 40 || git_oid_fromstrn(&id, hash, n) || git_oid_is_zero(&id))
        return WSAP_GIT_ERR_INVALID;
    git_commit *commit = NULL;
    int rc = git_commit_lookup_prefix(&commit, repo->repo, &id, n);
    if (rc) return git2_err(repo, rc);
    git_oid_tostr(full, 41, git_commit_id(commit));
    git_commit_free(commit);
    set_err(repo, NULL);
    return WSAP_GIT_OK;
}

/* Longer messages are cut at a line boundary. */
#define COMMIT_MESSAGE_LIMIT (64u * 1024u)

static struct wsap_diff_commit *read_commit(const git_commit *commit, const char *hash)
{
    struct wsap_diff_commit *info = calloc(1, sizeof(*info));
    if (!info) return NULL;
    memcpy(info->hash, hash, sizeof(info->hash));
    strbuf author = {0}, date = {0}, parents = {0}, message = {0};
    bool ok = sb_append_str(&author, "") && sb_append_str(&date, "") && sb_append_str(&message, "");
    const git_signature *signature = git_commit_author(commit);
    if (signature) {
        int offset = signature->when.offset;
        if (offset < -24 * 60 || offset > 24 * 60) offset = 0;
        struct tm tm;
        char local_date[48] = "unknown";
        int64_t stamp = signature->when.time;
        if (stamp > INT64_MIN + 86400 && stamp < INT64_MAX - 86400) {
            time_t local = (time_t)(stamp + (int64_t)offset * 60);
#ifdef _WIN32
            if (!gmtime_s(&tm, &local))
#else
            if (gmtime_r(&local, &tm))
#endif
                strftime(local_date, sizeof(local_date), "%Y-%m-%d %H:%M:%S", &tm);
        }
        ok = ok && sb_append_fmt(&author, "%s <%s>", signature->name ? signature->name : "",
                                 signature->email ? signature->email : "") &&
             sb_append_fmt(&date, "%s %c%02d%02d", local_date, offset < 0 ? '-' : '+',
                           abs(offset) / 60, abs(offset) % 60);
    }
    unsigned count = git_commit_parentcount(commit);
    for (unsigned i = 0; count > 1 && i < count; ++i) {
        char parent[13];
        git_oid_tostr(parent, sizeof(parent), git_commit_parent_id(commit, i));
        ok = ok && sb_append_fmt(&parents, "%s%s", i ? " " : "", parent);
    }
    const char *text = git_commit_message(commit);
    size_t length = text ? strlen(text) : 0;
    if (length > COMMIT_MESSAGE_LIMIT) {
        length = COMMIT_MESSAGE_LIMIT;
        while (length && text[length - 1] != '\n') --length;
    }
    while (length && (text[length - 1] == '\n' || text[length - 1] == ' ')) --length;
    ok = ok && sb_append_mem(&message, text ? text : "", length);
    info->author = author.data;
    info->date = date.data;
    info->parents = parents.data;
    info->message = message.data;
    if (!ok) {
        wsap_diff_clear(&(struct wsap_diff){ .commit = info });
        return NULL;
    }
    return info;
}

/* Use the same base tree and rename detection in the graph, History and patch. */
static int commit_diff(wsap_git *repo, git_commit *commit, const git_diff_options *options,
                       git_diff **out)
{
    git_commit *parent = NULL;
    git_tree *tree = NULL, *base = NULL;
    int rc = 0;
    *out = NULL;
    if (git_commit_parentcount(commit)) {
        rc = git_commit_parent(&parent, commit, 0);
        if (!rc) rc = git_commit_tree(&base, parent);
    }
    if (!rc) rc = git_commit_tree(&tree, commit);
    if (!rc) rc = git_diff_tree_to_tree(out, repo->repo, base, tree, options);
    if (!rc) rc = git_diff_find_similar(*out, NULL);
    git_tree_free(base);
    git_tree_free(tree);
    git_commit_free(parent);
    return rc;
}

wsap_git_err wsap_git_commit_shortstat(wsap_git *repo, const char *full_hash,
                                        wsap_git_shortstat *out)
{
    if (!out) return WSAP_GIT_ERR_INVALID;
    *out = (wsap_git_shortstat){0};
    git_oid id;
    if (!repo || !full_hash || strlen(full_hash) != 40 || git_oid_fromstr(&id, full_hash))
        return WSAP_GIT_ERR_INVALID;
    git_commit *commit = NULL;
    git_diff *diff = NULL;
    git_diff_stats *stats = NULL;
    int rc = git_commit_lookup(&commit, repo->repo, &id);
    if (!rc) rc = commit_diff(repo, commit, NULL, &diff);
    if (!rc) rc = git_diff_get_stats(&stats, diff);
    if (!rc) {
        out->deletions = git_diff_stats_deletions(stats);
        out->additions = git_diff_stats_insertions(stats);
        out->available = true;
        set_err(repo, NULL);
    }
    wsap_git_err err = rc ? git2_err(repo, rc) : WSAP_GIT_OK;
    git_diff_stats_free(stats);
    git_diff_free(diff);
    git_commit_free(commit);
    return err;
}

wsap_git_err wsap_git_load_commit_diff(wsap_git *repo, const char *full_hash, struct wsap_diff *out)
{
    if (!out) return WSAP_GIT_ERR_INVALID;
    *out = (struct wsap_diff){0};
    git_oid id;
    if (!repo || !full_hash || strlen(full_hash) != 40 || git_oid_fromstr(&id, full_hash))
        return WSAP_GIT_ERR_INVALID;

    git_commit *commit = NULL;
    git_diff *diff = NULL;
    git_diff_options options;
    (void)git_diff_options_init(&options, GIT_DIFF_OPTIONS_VERSION);
    options.context_lines = DIFF_WHOLE_FILE;
    options.max_size = DIFF_FILE_LIMIT;
    wsap_git_err err = WSAP_GIT_OK;
    int rc = git_commit_lookup(&commit, repo->repo, &id);
    if (!rc) {
        out->commit = read_commit(commit, full_hash);
        if (!out->commit) err = WSAP_GIT_ERR_NOMEM;
        else rc = commit_diff(repo, commit, &options, &diff);
    }
    if (rc == GIT_ENOTFOUND && out->commit && git_commit_parentcount(commit)) {
        /* A shallow clone has the commit but not its parent. */
        out->base_missing = true;
    } else if (rc) {
        err = git2_err(repo, rc);
    } else if (err == WSAP_GIT_OK) {
        err = read_diff_files(repo, diff, out);
    }
    git_diff_free(diff);
    git_commit_free(commit);
    if (err != WSAP_GIT_OK) wsap_diff_clear(out);
    else set_err(repo, NULL);
    return err;
}

typedef struct stash_collect_ctx {
    wsap_git_stash *items;
    size_t count;
    size_t cap;
    bool oom;
} stash_collect_ctx;

static int stash_foreach_cb(size_t index, const char *message,
                            const git_oid *stash_id, void *payload)
{
    stash_collect_ctx *ctx = payload;
    if (ctx->count == ctx->cap) {
        size_t next_cap = ctx->cap ? ctx->cap * 2 : 8;
        wsap_git_stash *next = realloc(ctx->items, next_cap * sizeof(*next));
        if (!next) {
            ctx->oom = true;
            return -1;
        }
        ctx->items = next;
        ctx->cap = next_cap;
    }
    wsap_git_stash *s = &ctx->items[ctx->count];
    s->index = index;
    git_oid_tostr(s->hash, sizeof(s->hash), stash_id);
    s->message = dup_str(message ? message : "");
    if (!s->message) {
        ctx->oom = true;
        return -1;
    }
    ctx->count++;
    return 0;
}

wsap_git_err wsap_git_list_stashes(wsap_git *repo,
                                   wsap_git_stash **out_stashes,
                                   size_t *out_count)
{
    if (!repo || !out_stashes || !out_count)
        return WSAP_GIT_ERR_INVALID;
    *out_stashes = NULL;
    *out_count = 0;

    stash_collect_ctx ctx = { 0 };
    int rc = git_stash_foreach(repo->repo, stash_foreach_cb, &ctx);
    if (ctx.oom) {
        wsap_git_stashes_free(ctx.items, ctx.count);
        return WSAP_GIT_ERR_NOMEM;
    }
    if (rc != 0) {
        wsap_git_stashes_free(ctx.items, ctx.count);
        return git2_err(repo, rc);
    }
    *out_stashes = ctx.items;
    *out_count = ctx.count;
    set_err(repo, NULL);
    return WSAP_GIT_OK;
}

wsap_git_err wsap_git_stash_save(wsap_git *repo, const char *message,
                                 bool include_untracked)
{
    if (!repo)
        return WSAP_GIT_ERR_INVALID;
    git_signature *sig = NULL;
    int rc = git_signature_default(&sig, repo->repo);
    if (rc != 0)
        return git2_err(repo, rc);

    git_oid oid;
    uint32_t flags = include_untracked ? GIT_STASH_INCLUDE_UNTRACKED : GIT_STASH_DEFAULT;
    rc = git_stash_save(&oid, repo->repo, sig, message, flags);
    git_signature_free(sig);
    if (rc != 0)
        return git2_err(repo, rc);
    set_err(repo, NULL);
    return WSAP_GIT_OK;
}

wsap_git_err wsap_git_stash_apply(wsap_git *repo, size_t index)
{
    if (!repo)
        return WSAP_GIT_ERR_INVALID;
    git_stash_apply_options opts;
    (void)git_stash_apply_options_init(&opts, GIT_STASH_APPLY_OPTIONS_VERSION);
    int rc = git_stash_apply(repo->repo, index, &opts);
    if (rc != 0)
        return git2_err(repo, rc);
    set_err(repo, NULL);
    return WSAP_GIT_OK;
}

wsap_git_err wsap_git_stash_pop(wsap_git *repo, size_t index)
{
    if (!repo)
        return WSAP_GIT_ERR_INVALID;
    git_stash_apply_options opts;
    (void)git_stash_apply_options_init(&opts, GIT_STASH_APPLY_OPTIONS_VERSION);
    int rc = git_stash_pop(repo->repo, index, &opts);
    if (rc != 0)
        return git2_err(repo, rc);
    set_err(repo, NULL);
    return WSAP_GIT_OK;
}

wsap_git_err wsap_git_stash_drop(wsap_git *repo, size_t index)
{
    if (!repo)
        return WSAP_GIT_ERR_INVALID;
    int rc = git_stash_drop(repo->repo, index);
    if (rc != 0)
        return git2_err(repo, rc);
    set_err(repo, NULL);
    return WSAP_GIT_OK;
}

wsap_git_err wsap_git_list_worktrees(wsap_git *repo,
                                     wsap_git_worktree **out_worktrees,
                                     size_t *out_count)
{
    if (!repo || !out_worktrees || !out_count)
        return WSAP_GIT_ERR_INVALID;
    *out_worktrees = NULL;
    *out_count = 0;

    git_strarray names = { 0 };
    int rc = git_worktree_list(&names, repo->repo);
    if (rc != 0)
        return git2_err(repo, rc);

    wsap_git_worktree *arr = NULL;
    if (names.count > 0) {
        arr = calloc(names.count, sizeof(*arr));
        if (!arr) {
            git_strarray_dispose(&names);
            return WSAP_GIT_ERR_NOMEM;
        }
    }

    size_t count = 0;
    for (size_t i = 0; i < names.count; i++) {
        git_worktree *wt = NULL;
        if (git_worktree_lookup(&wt, repo->repo, names.strings[i]) != 0 || !wt)
            continue;
        arr[count].name = dup_str(names.strings[i]);
        const char *wt_path = git_worktree_path(wt);
        arr[count].path = dup_str(wt_path ? wt_path : "");
        arr[count].locked = (git_worktree_is_locked(NULL, wt) > 0);
        git_worktree_free(wt);
        if (!arr[count].name || !arr[count].path) {
            git_strarray_dispose(&names);
            wsap_git_worktrees_free(arr, count + 1);
            return WSAP_GIT_ERR_NOMEM;
        }
        count++;
    }

    git_strarray_dispose(&names);
    *out_worktrees = arr;
    *out_count = count;
    set_err(repo, NULL);
    return WSAP_GIT_OK;
}

wsap_git_err wsap_git_add_worktree(wsap_git *repo, const char *name,
                                   const char *path, const char *branch)
{
    if (!repo || !name || !path)
        return WSAP_GIT_ERR_INVALID;

    git_worktree_add_options opts;
    (void)git_worktree_add_options_init(&opts, GIT_WORKTREE_ADD_OPTIONS_VERSION);
    git_reference *ref = NULL;
    if (branch && branch[0]) {
        int rc = git_branch_lookup(&ref, repo->repo, branch, GIT_BRANCH_LOCAL);
        if (rc != 0)
            return git2_err(repo, rc);
        opts.ref = ref;
    }

    git_worktree *wt = NULL;
    int rc = git_worktree_add(&wt, repo->repo, name, path, &opts);
    git_reference_free(ref);
    git_worktree_free(wt);
    if (rc != 0)
        return git2_err(repo, rc);
    set_err(repo, NULL);
    return WSAP_GIT_OK;
}

wsap_git_err wsap_git_remove_worktree(wsap_git *repo, const char *name,
                                      bool force)
{
    if (!repo || !name)
        return WSAP_GIT_ERR_INVALID;

    git_worktree *wt = NULL;
    int rc = git_worktree_lookup(&wt, repo->repo, name);
    if (rc != 0)
        return git2_err(repo, rc);

    if (!force && git_worktree_is_locked(NULL, wt) > 0) {
        git_worktree_free(wt);
        set_err(repo, "Worktree is locked");
        return WSAP_GIT_ERR_INVALID;
    }

    git_worktree_prune_options opts;
    (void)git_worktree_prune_options_init(&opts, GIT_WORKTREE_PRUNE_OPTIONS_VERSION);
    opts.flags = GIT_WORKTREE_PRUNE_VALID;
    if (force)
        opts.flags |= GIT_WORKTREE_PRUNE_LOCKED | GIT_WORKTREE_PRUNE_WORKING_TREE;

    rc = git_worktree_prune(wt, &opts);
    git_worktree_free(wt);
    if (rc != 0)
        return git2_err(repo, rc);
    set_err(repo, NULL);
    return WSAP_GIT_OK;
}

#else /* !WSAP_HAS_LIBGIT2 */

wsap_git_err wsap_git_init(void) { return WSAP_GIT_ERR_UNSUPPORTED; }
void wsap_git_shutdown(void) {}
wsap_git_err wsap_git_open(const char *path, wsap_git **out_repo)
{ (void)path; if (out_repo) *out_repo = NULL; return WSAP_GIT_ERR_UNSUPPORTED; }
void wsap_git_close(wsap_git *repo) { free(repo); }
bool wsap_git_head_id(const wsap_git *r, char out[65])
{ (void)r; if (out) out[0] = '\0'; return false; }
wsap_git_err wsap_git_status(wsap_git *r, wsap_git_status_entry **e, size_t *c)
{ (void)r; if (e) *e = NULL; if (c) *c = 0; return WSAP_GIT_ERR_UNSUPPORTED; }
wsap_git_err wsap_git_diff_file(wsap_git *r, const char *p, bool s, wsap_git_diff *d)
{ (void)r; (void)p; (void)s; if (d) memset(d, 0, sizeof(*d)); return WSAP_GIT_ERR_UNSUPPORTED; }
wsap_git_err wsap_git_stage_file(wsap_git *r, const char *p)
{ (void)r; (void)p; return WSAP_GIT_ERR_UNSUPPORTED; }
wsap_git_err wsap_git_unstage_file(wsap_git *r, const char *p)
{ (void)r; (void)p; return WSAP_GIT_ERR_UNSUPPORTED; }
wsap_git_err wsap_git_stage_all(wsap_git *r)
{ (void)r; return WSAP_GIT_ERR_UNSUPPORTED; }
wsap_git_err wsap_git_unstage_all(wsap_git *r)
{ (void)r; return WSAP_GIT_ERR_UNSUPPORTED; }
wsap_git_err wsap_git_apply_lines(wsap_git *r, const struct wsap_diff_file *f, bool s,
                                  const struct wsap_diff_lines *l)
{ (void)r; (void)f; (void)s; (void)l; return WSAP_GIT_ERR_UNSUPPORTED; }
wsap_git_err wsap_git_stage_range(wsap_git *r, const char *p, uint32_t a, uint32_t b)
{ (void)r; (void)p; (void)a; (void)b; return WSAP_GIT_ERR_UNSUPPORTED; }
wsap_git_err wsap_git_apply_hunk(wsap_git *r, const char *p, bool c, bool rev)
{ (void)r; (void)p; (void)c; (void)rev; return WSAP_GIT_ERR_UNSUPPORTED; }
wsap_git_err wsap_git_stage_hunk(wsap_git *r, const char *p, size_t i)
{ (void)r; (void)p; (void)i; return WSAP_GIT_ERR_UNSUPPORTED; }
wsap_git_err wsap_git_unstage_hunk(wsap_git *r, const char *p, size_t i)
{ (void)r; (void)p; (void)i; return WSAP_GIT_ERR_UNSUPPORTED; }
wsap_git_err wsap_git_discard_hunk(wsap_git *r, const char *p, size_t i)
{ (void)r; (void)p; (void)i; return WSAP_GIT_ERR_UNSUPPORTED; }
wsap_git_err wsap_git_restore_file(wsap_git *r, const char *p)
{ (void)r; (void)p; return WSAP_GIT_ERR_UNSUPPORTED; }
wsap_git_err wsap_git_list_changes(wsap_git *r, bool u, struct wsap_git_changes *out)
{ (void)r; (void)u; if (out) *out = (struct wsap_git_changes){0}; return WSAP_GIT_ERR_UNSUPPORTED; }
wsap_git_err wsap_git_restore_files(wsap_git *r, char **p, size_t n)
{ (void)r; (void)p; (void)n; return WSAP_GIT_ERR_UNSUPPORTED; }
wsap_git_err wsap_git_commit(wsap_git *r, const char *m, bool a, char h[41])
{ (void)r; (void)m; (void)a; if (h) h[0] = '\0'; return WSAP_GIT_ERR_UNSUPPORTED; }
wsap_git_err wsap_git_blame_load(wsap_git *r, const char *p, const char *rev, wsap_git_blame_source **s)
{ (void)r; (void)p; (void)rev; if (s) *s = NULL; return WSAP_GIT_ERR_UNSUPPORTED; }
size_t wsap_git_blame_source_size(const wsap_git_blame_source *s) { (void)s; return 0; }
void wsap_git_blame_source_free(wsap_git_blame_source *s) { (void)s; }
wsap_git_err wsap_git_blame_buffer_iter(const wsap_git_blame_source *s, const char *t, size_t n,
                                        wsap_git_blame_hunk_cb cb, void *ud)
{ (void)s; (void)t; (void)n; (void)cb; (void)ud; return WSAP_GIT_ERR_UNSUPPORTED; }
wsap_git_err wsap_git_blame_buffer(const wsap_git_blame_source *s, const char *t, size_t n,
                                   size_t l, wsap_git_blame *b)
{ (void)s; (void)t; (void)n; (void)l; if (b) memset(b, 0, sizeof(*b)); return WSAP_GIT_ERR_UNSUPPORTED; }
wsap_git_err wsap_git_blame_file(wsap_git *r, const char *p, size_t l, wsap_git_blame *b)
{ (void)r; (void)p; (void)l; if (b) memset(b, 0, sizeof(*b)); return WSAP_GIT_ERR_UNSUPPORTED; }
wsap_git_err wsap_git_blame_iter(wsap_git *r, const char *p, wsap_git_blame_hunk_cb cb, void *ud)
{ (void)r; (void)p; (void)cb; (void)ud; return WSAP_GIT_ERR_UNSUPPORTED; }
wsap_git_err wsap_git_list_branches(wsap_git *r, wsap_git_branch **b, size_t *c)
{ (void)r; if (b) *b = NULL; if (c) *c = 0; return WSAP_GIT_ERR_UNSUPPORTED; }
wsap_git_err wsap_git_current_branch(wsap_git *r, char *n, size_t c)
{ (void)r; if (n && c) n[0] = '\0'; return WSAP_GIT_ERR_UNSUPPORTED; }
wsap_git_err wsap_git_checkout_branch(wsap_git *r, const char *n)
{ (void)r; (void)n; return WSAP_GIT_ERR_UNSUPPORTED; }
wsap_git_err wsap_git_create_branch(wsap_git *r, const char *n, bool co)
{ (void)r; (void)n; (void)co; return WSAP_GIT_ERR_UNSUPPORTED; }
wsap_git_err wsap_git_delete_branch(wsap_git *r, const char *n, bool f)
{ (void)r; (void)n; (void)f; return WSAP_GIT_ERR_UNSUPPORTED; }
wsap_git_err wsap_git_list_commits(wsap_git *r, size_t m, wsap_git_commit_info **o, size_t *c)
{ (void)r; (void)m; if (o) *o = NULL; if (c) *c = 0; return WSAP_GIT_ERR_UNSUPPORTED; }
wsap_git_err wsap_git_read_history(wsap_git *r, const wsap_git_history_query *q, size_t m,
                                   wsap_git_commit_info **o, size_t *c)
{ (void)q; return wsap_git_list_commits(r, m, o, c); }
wsap_git_err wsap_git_commit_shortstat(wsap_git *r, const char *h, wsap_git_shortstat *s)
{ (void)r; (void)h; if (s) *s = (wsap_git_shortstat){0}; return WSAP_GIT_ERR_UNSUPPORTED; }
wsap_git_err wsap_git_resolve_commit(wsap_git *r, const char *h, char f[41])
{ (void)r; (void)h; if (f) f[0] = 0; return WSAP_GIT_ERR_UNSUPPORTED; }
wsap_git_err wsap_git_load_file_diff(wsap_git *r, const char *p, bool s, struct wsap_diff *d)
{ (void)r; (void)p; (void)s; if (d) *d = (struct wsap_diff){0}; return WSAP_GIT_ERR_UNSUPPORTED; }
wsap_git_err wsap_git_load_commit_diff(wsap_git *r, const char *h, struct wsap_diff *d)
{ (void)r; (void)h; if (d) *d = (struct wsap_diff){0}; return WSAP_GIT_ERR_UNSUPPORTED; }
wsap_git_err wsap_git_compare_text(struct wsap_diff_file *f)
{ (void)f; return WSAP_GIT_ERR_UNSUPPORTED; }
uint64_t wsap_git_change_stamp(wsap_git *r, const char *p)
{ (void)r; (void)p; return 0; }
wsap_git_err wsap_git_list_stashes(wsap_git *r, wsap_git_stash **s, size_t *c)
{ (void)r; if (s) *s = NULL; if (c) *c = 0; return WSAP_GIT_ERR_UNSUPPORTED; }
wsap_git_err wsap_git_stash_save(wsap_git *r, const char *m, bool u)
{ (void)r; (void)m; (void)u; return WSAP_GIT_ERR_UNSUPPORTED; }
wsap_git_err wsap_git_stash_apply(wsap_git *r, size_t i)
{ (void)r; (void)i; return WSAP_GIT_ERR_UNSUPPORTED; }
wsap_git_err wsap_git_stash_pop(wsap_git *r, size_t i)
{ (void)r; (void)i; return WSAP_GIT_ERR_UNSUPPORTED; }
wsap_git_err wsap_git_stash_drop(wsap_git *r, size_t i)
{ (void)r; (void)i; return WSAP_GIT_ERR_UNSUPPORTED; }
wsap_git_err wsap_git_list_worktrees(wsap_git *r, wsap_git_worktree **w, size_t *c)
{ (void)r; if (w) *w = NULL; if (c) *c = 0; return WSAP_GIT_ERR_UNSUPPORTED; }
wsap_git_err wsap_git_add_worktree(wsap_git *r, const char *n, const char *p, const char *b)
{ (void)r; (void)n; (void)p; (void)b; return WSAP_GIT_ERR_UNSUPPORTED; }
wsap_git_err wsap_git_remove_worktree(wsap_git *r, const char *n, bool f)
{ (void)r; (void)n; (void)f; return WSAP_GIT_ERR_UNSUPPORTED; }
wsap_git_async_job *wsap_git_async_start(const wsap_git *r, wsap_git_async_op o,
                                         const char *rem, const char *br)
{ (void)r; (void)o; (void)rem; (void)br; return NULL; }
bool wsap_git_async_is_done(const wsap_git_async_job *j) { (void)j; return false; }
wsap_git_async_op wsap_git_async_get_op(const wsap_git_async_job *j)
{ (void)j; return WSAP_GIT_ASYNC_FETCH; }
bool wsap_git_async_finish(wsap_git_async_job *j, wsap_git_async_result *out)
{ (void)j; if (out) memset(out, 0, sizeof(*out)); return false; }
void wsap_git_async_destroy(wsap_git_async_job *j) { (void)j; }

#endif /* WSAP_HAS_LIBGIT2 */
