#if defined(__APPLE__)
#define _DARWIN_C_SOURCE
#elif defined(__linux__)
#define _GNU_SOURCE
#else
#define _XOPEN_SOURCE 700
#endif

#include "platform/fd_io.h"
#include "platform/file_time.h"
#include "ide/project.h"
#include "ide/glob_internal.h"
#include "platform/path.h"
#ifdef __APPLE__
#include "platform/macos/trash.h"
#endif
#ifdef _WIN32
#include "platform/win32/shell.h"
#else
#include "ide/process/internal.h"
#include <sys/wait.h>
#endif

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define WSAP_PROJECT_DEFAULT_MAX_FILES 100000u

typedef enum undo_op_kind {
    UNDO_CREATE_FILE = 0,
    UNDO_CREATE_DIR,
    UNDO_RENAME,
    UNDO_COPY,
} undo_op_kind;

typedef struct file_identity {
    uint64_t device;
    uint64_t inode;
    mode_t type;
} file_identity;

typedef struct copied_file {
    char *path;
    file_identity id;
    int64_t mtime;
    uint64_t version;
    int64_t size;
    size_t children;
} copied_file;

typedef struct copy_list {
    copied_file *items;
    size_t count, cap;
    bool review;
} copy_list;

typedef struct undo_record {
    undo_op_kind kind;
    char *src;
    char *dst;
    bool is_dir;
    file_identity id;
    copy_list copied;
} undo_record;

typedef struct undo_stack {
    undo_record *items;
    size_t count, cap;
} undo_stack;

typedef struct str_set {
    char **items;
    size_t count;
    size_t cap;
} str_set;

struct wsap_project {
    char **roots;
    size_t root_count;
    size_t root_cap;

    wsap_project_entry *entries;
    size_t entry_count;
    size_t entry_cap;
    size_t *selected;

    str_set expanded;
    str_set marked;

    char *clipboard_path;
    file_identity clipboard_id;
    bool clipboard_is_cut;
    wsap_project_move_cb on_move;
    void *move_user;

    undo_stack undo, redo;
};

static char *dup_str_n(const char *s, size_t n)
{
    char *out = malloc(n + 1u);
    if (!out) {
        return NULL;
    }
    if (n > 0u) {
        memcpy(out, s, n);
    }
    out[n] = '\0';
    return out;
}

static char *dup_str(const char *s)
{
    return s ? dup_str_n(s, strlen(s)) : NULL;
}

static const char *path_basename(const char *path)
{
    const char *slash = strrchr(path, '/');
    return slash && slash[1] ? slash + 1 : path;
}

static char *path_dirname(const char *path)
{
    const char *slash = strrchr(path, '/');
    if (!slash) {
        return dup_str(".");
    }
    if (wsap_drive_path(path) && slash == path + 2) return dup_str_n(path, 3);
    if (slash == path) {
        return dup_str("/");
    }
    return dup_str_n(path, (size_t)(slash - path));
}

static char *path_join(const char *dir, const char *name)
{
    size_t dlen = strlen(dir);
    while (dlen > 1u && dir[dlen - 1u] == '/') {
        dlen--;
    }
    size_t nlen = strlen(name);
    bool need_slash = !(dlen == 1u && dir[0] == '/');
    char *out = malloc(dlen + (need_slash ? 1u : 0u) + nlen + 1u);
    if (!out) {
        return NULL;
    }
    memcpy(out, dir, dlen);
    size_t pos = dlen;
    if (need_slash) {
        out[pos++] = '/';
    }
    memcpy(out + pos, name, nlen);
    out[pos + nlen] = '\0';
    return out;
}

char *wsap_project_resolve_path(const char *root, const char *path)
{
    if (!path || !*path) return dup_str(root ? root : path);
    return root && *root && !wsap_path_absolute(path) ? path_join(root, path) : dup_str(path);
}

static char *strip_trailing_slashes(const char *path)
{
    char *copy = dup_str(path);
    if (!copy) {
        return NULL;
    }
    size_t len = strlen(copy);
    while (len > (wsap_drive_path(copy) ? 3u : 1u) && copy[len - 1u] == '/') {
        copy[--len] = '\0';
    }
    return copy;
}

static bool path_exists(const char *path)
{
    struct stat st;
    return lstat(path, &st) == 0;
}

static bool path_is_dir(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

/* ---------- String set helpers ---------- */

static void set_clear(str_set *set)
{
    for (size_t i = 0u; i < set->count; i++) {
        free(set->items[i]);
    }
    free(set->items);
    memset(set, 0, sizeof(*set));
}

static bool set_contains(const str_set *set, const char *s)
{
    for (size_t i = 0u; i < set->count; i++) {
        if (strcmp(set->items[i], s) == 0) {
            return true;
        }
    }
    return false;
}

static bool set_add(str_set *set, const char *s)
{
    if (set_contains(set, s)) {
        return true;
    }
    if (set->count == set->cap) {
        size_t ncap = set->cap ? set->cap * 2u : 16u;
        char **ni = realloc(set->items, ncap * sizeof(*ni));
        if (!ni) {
            return false;
        }
        set->items = ni;
        set->cap = ncap;
    }
    char *copy = dup_str(s);
    if (!copy) {
        return false;
    }
    set->items[set->count++] = copy;
    return true;
}

static void set_remove(str_set *set, const char *s)
{
    for (size_t i = 0u; i < set->count; i++) {
        if (strcmp(set->items[i], s) == 0) {
            free(set->items[i]);
            if (i + 1u < set->count) {
                memmove(&set->items[i], &set->items[i + 1u],
                        (set->count - i - 1u) * sizeof(char *));
            }
            set->count--;
            return;
        }
    }
}

void wsap_project_set_move_callback(wsap_project *proj, wsap_project_move_cb cb, void *user)
{
    if (!proj) return;
    proj->on_move = cb;
    proj->move_user = user;
}

char *wsap_project_moved_path(const char *path, const char *old_path,
                              const char *new_path, bool directory)
{
    if (!path || !old_path || !*old_path || !new_path || !*new_path) return NULL;
    size_t len = strlen(old_path);
    while (len > 1 && old_path[len - 1] == '/') len--;
    if (strncmp(path, old_path, len) || (path[len] && (!directory || path[len] != '/'))) return NULL;
    if (!path[len]) return dup_str(new_path);
    return path_join(new_path, path + len + 1);
}

static bool update_paths(char **paths, size_t count, const char *src, const char *dst, bool dir)
{
    bool changed = false;
    for (size_t i = 0; i < count; i++) {
        char *path = wsap_project_moved_path(paths[i], src, dst, dir);
        if (!path) continue;
        free(paths[i]);
        paths[i] = path;
        changed = true;
    }
    return changed;
}

static bool finish_move(wsap_project *proj, const char *src, const char *dst, bool dir)
{
    update_paths(proj->expanded.items, proj->expanded.count, src, dst, dir);
    update_paths(proj->marked.items, proj->marked.count, src, dst, dir);
    update_paths(&proj->clipboard_path, 1, src, dst, dir);
    bool roots_changed = update_paths(proj->roots, proj->root_count, src, dst, dir);
    bool ok = wsap_project_refresh(proj);
    if (proj->on_move) proj->on_move(proj->move_user, src, dst, dir, roots_changed);
    return ok;
}

static file_identity file_id(const struct stat *st)
{
    return (file_identity){ st->st_dev, st->st_ino, st->st_mode & S_IFMT };
}

static bool same_file(file_identity a, file_identity b)
{
    return a.device == b.device && a.inode == b.inode && a.type == b.type;
}

static bool path_matches(const char *path, file_identity id)
{
    struct stat st;
    return lstat(path, &st) == 0 && same_file(id, file_id(&st));
}

static void clear_copies(copy_list *list)
{
    for (size_t i = 0; i < list->count; ++i) free(list->items[i].path);
    free(list->items);
    *list = (copy_list){0};
}

static void free_record(undo_record *rec)
{
    free(rec->src);
    free(rec->dst);
    clear_copies(&rec->copied);
}

static void clear_history(undo_stack *stack)
{
    for (size_t i = 0; i < stack->count; ++i) free_record(&stack->items[i]);
    free(stack->items);
    *stack = (undo_stack){0};
}

static bool reserve_history(undo_stack *stack)
{
    if (stack->count < stack->cap) return true;
    size_t cap = stack->cap ? stack->cap * 2 : 16;
    undo_record *items = realloc(stack->items, cap * sizeof(*items));
    if (!items) return false;
    stack->items = items;
    stack->cap = cap;
    return true;
}

static void record_undo(wsap_project *proj, undo_op_kind kind,
                        const char *src, const char *dst, bool is_dir, copy_list *copied)
{
    clear_history(&proj->redo);
    struct stat st;
    char *from = dup_str(src);
    char *to = dup_str(dst);
    if (!to || (src && !from) || !reserve_history(&proj->undo) ||
        lstat(kind == UNDO_COPY ? src : dst, &st) != 0) {
        free(from);
        free(to);
        if (copied) clear_copies(copied);
        return;
    }
    proj->undo.items[proj->undo.count++] = (undo_record){
        .kind = kind, .src = from, .dst = to, .is_dir = is_dir, .id = file_id(&st),
        .copied = copied ? *copied : (copy_list){0},
    };
}

static bool remember_copy(copy_list *list, const char *path, size_t children)
{
    if (list->count == list->cap) {
        size_t cap = list->cap ? list->cap * 2 : 8;
        copied_file *items = realloc(list->items, cap * sizeof(*items));
        if (!items) return false;
        list->items = items;
        list->cap = cap;
    }
    struct stat st;
    uint64_t version = 0;
    if (lstat(path, &st) != 0 ||
        (list->review && !wsap_file_review_stamp(path, &st, &version))) return false;
    char *name = dup_str(path);
    if (!name) return false;
    list->items[list->count++] = (copied_file){
        .path = name, .id = file_id(&st),
        .mtime = wsap_stat_mtime_ns(&st), .version = version,
        .size = st.st_size, .children = children,
    };
    return true;
}

static bool copy_unchanged(const copied_file *file, bool review)
{
    struct stat st;
    if (lstat(file->path, &st) != 0 || !same_file(file->id, file_id(&st))) return false;
    /* A copy can move before Undo. A pending removal cannot change at all. */
    uint64_t version;
    if (review && (!wsap_file_review_stamp(file->path, &st, &version) || version != file->version))
        return false;
    if (!S_ISDIR(st.st_mode))
        return st.st_size == file->size && wsap_stat_mtime_ns(&st) == file->mtime;
    /* Undoing a later operation can change the directory timestamp while
     * restoring its original children. Each recorded child has its own check. */
    DIR *dir = opendir(file->path);
    if (!dir) return false;
    size_t count = 0;
    errno = 0;
    struct dirent *entry;
    while ((entry = readdir(dir))) {
        if (strcmp(entry->d_name, ".") && strcmp(entry->d_name, "..")) ++count;
    }
    bool ok = !errno && count == file->children;
    closedir(dir);
    return ok;
}

static bool tree_unchanged(const copy_list *tree)
{
    for (size_t i = tree->count; i-- > 0;)
        if (!copy_unchanged(&tree->items[i], tree->review)) return false;
    return tree->count > 0;
}

static bool remove_copy(const copy_list *copied, bool incomplete)
{
    /* Check the entire tree before removing any entry. The list contains
     * children before their parents and excludes files added after copying. */
    if (!incomplete && !tree_unchanged(copied)) return false;
    for (size_t i = 0; i < copied->count; ++i) {
        const copied_file *item = &copied->items[i];
        if (S_ISDIR(item->id.type)) {
            if (!path_matches(item->path, item->id) || rmdir(item->path) != 0) return false;
        } else if (!copy_unchanged(item, false) || unlink(item->path) != 0) {
            return false;
        }
    }
    return copied->count != 0;
}

/* ---------- Recursive filesystem helpers ---------- */

static bool mkdir_p(const char *path)
{
    char *copy = strip_trailing_slashes(path);
    if (!copy) {
        return false;
    }
    for (char *p = copy + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(copy, 0755) != 0 && errno != EEXIST) {
                free(copy);
                return false;
            }
            *p = '/';
        }
    }
    bool ok = (mkdir(copy, 0755) == 0 || errno == EEXIST);
    free(copy);
    return ok;
}

bool wsap_project_remove_tree(const char *path)
{
    struct stat st;
    if (lstat(path, &st) != 0) {
        return false;
    }
    if (!S_ISDIR(st.st_mode)) {
        return unlink(path) == 0;
    }
    DIR *dir = opendir(path);
    if (!dir) {
        return false;
    }
    bool ok = true;
    struct dirent *ent = NULL;
    while ((ent = readdir(dir)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) {
            continue;
        }
        char *child = path_join(path, ent->d_name);
        if (!child || !wsap_project_remove_tree(child)) {
            ok = false;
        }
        free(child);
    }
    closedir(dir);
    if (rmdir(path) != 0) {
        ok = false;
    }
    return ok;
}

static bool copy_file_raw(const char *src, const char *dst, mode_t mode)
{
    int in_fd = open(src, O_RDONLY | O_CLOEXEC);
    if (in_fd < 0) {
        return false;
    }
    int out_fd = open(dst, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, mode & 0777u);
    if (out_fd < 0) {
        close(in_fd);
        return false;
    }
    bool ok = wsap_fd_copy(in_fd, out_fd);
    if (close(out_fd) != 0) {
        ok = false;
    }
    close(in_fd);
    if (!ok) {
        unlink(dst);
    }
    return ok;
}

#define WSAP_PROJECT_MAX_COPY_DEPTH 64

/* A NULL destination records the source tree for a confirmation. Copy and
 * removal use the same postorder snapshot and never traverse a symlink. */
static bool collect_tree(const char *src, const char *dst, int depth, copy_list *copied)
{
    if (depth > WSAP_PROJECT_MAX_COPY_DEPTH) {
        return false;
    }
    struct stat st;
    if (lstat(src, &st) != 0) {
        return false;
    }
    if (!dst && !S_ISDIR(st.st_mode)) return remember_copy(copied, src, 0);
    if (S_ISREG(st.st_mode)) {
        return copy_file_raw(src, dst, st.st_mode) && remember_copy(copied, dst, 0);
    }
    if (S_ISLNK(st.st_mode)) {
        char target[4096];
        ssize_t n = readlink(src, target, sizeof(target));
        if (n < 0 || (size_t)n == sizeof(target)) {
            return false;
        }
        target[n] = '\0';
        return symlink(target, dst) == 0 && remember_copy(copied, dst, 0);
    }
    if (!S_ISDIR(st.st_mode)) {
        return false;
    }
    if (dst && mkdir(dst, st.st_mode & 0777u) != 0) {
        return false;
    }
    DIR *dir = opendir(src);
    if (!dir) {
        if (dst) rmdir(dst);
        return false;
    }
    bool ok = true;
    size_t children = 0;
    while (ok) {
        errno = 0;
        struct dirent *ent = readdir(dir);
        if (!ent) {
            ok = errno == 0;
            break;
        }
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) {
            continue;
        }
        char *sc = path_join(src, ent->d_name);
        char *dc = dst ? path_join(dst, ent->d_name) : NULL;
        ++children;
        if (!sc || (dst && !dc) || !collect_tree(sc, dc, depth + 1, copied)) {
            ok = false;
        }
        free(sc);
        free(dc);
    }
    closedir(dir);
    return remember_copy(copied, dst ? dst : src, children) && ok;
}

static bool copy_recursive(const char *src, const char *dst, copy_list *copied)
{
    copy_list list = {0};
    bool ok = collect_tree(src, dst, 0, &list);
    if (!ok) remove_copy(&list, true);
    if (ok && copied) *copied = list;
    else clear_copies(&list);
    return ok;
}

/* Across volumes the copy can take long enough for another program to
 * change the source. Only remove the entries captured before copying. */
static bool move_entry(const char *src, const char *dst, const copy_list *reviewed,
                       bool *copy_complete)
{
    if (rename(src, dst) == 0) return true;
    if (errno != EXDEV) return false;
    copy_list snapshot = { .review = true };
    bool copied = (reviewed || collect_tree(src, NULL, 0, &snapshot)) &&
                  copy_recursive(src, dst, NULL);
    if (copy_complete) *copy_complete = copied;
    bool ok = copied && remove_copy(reviewed ? reviewed : &snapshot, false);
    clear_copies(&snapshot);
    return ok;
}

static bool path_is_same_or_descendant(const char *cand, const char *ancestor)
{
    char *cand_real = realpath(cand, NULL);
    char *anc_real = realpath(ancestor, NULL);
    if (!cand_real || !anc_real) {
        free(cand_real);
        free(anc_real);
        return false;
    }
    size_t alen = strlen(anc_real);
    bool inside = false;
    if (alen == 1u && anc_real[0] == '/') {
        inside = cand_real[0] == '/';
    } else if (strncmp(cand_real, anc_real, alen) == 0 &&
               (cand_real[alen] == '\0' || cand_real[alen] == '/')) {
        inside = true;
    }
    free(cand_real);
    free(anc_real);
    return inside;
}

static char *unique_copy_path(const char *src_path, const char *dest_dir)
{
    const char *base = path_basename(src_path);
    char *direct = path_join(dest_dir, base);
    if (!direct) {
        return NULL;
    }
    if (!path_exists(direct)) {
        return direct;
    }
    free(direct);

    bool is_dir = path_is_dir(src_path);
    const char *dot = is_dir ? NULL : strrchr(base, '.');
    size_t stem_len = (dot && dot != base) ? (size_t)(dot - base) : strlen(base);
    if (stem_len > (size_t)INT_MAX) {
        return NULL;
    }
    const char *ext = (dot && dot != base) ? dot : "";

    for (unsigned n = 1u; n < 10000u; n++) {
        int need = (n == 1u)
            ? snprintf(NULL, 0, "%.*s copy%s", (int)stem_len, base, ext)
            : snprintf(NULL, 0, "%.*s copy %u%s", (int)stem_len, base, n, ext);
        if (need < 0) {
            return NULL;
        }
        size_t cap = (size_t)need + 1u;
        char *candidate_name = malloc(cap);
        if (!candidate_name) {
            return NULL;
        }
        if (n == 1u) {
            snprintf(candidate_name, cap, "%.*s copy%s", (int)stem_len, base, ext);
        } else {
            snprintf(candidate_name, cap, "%.*s copy %u%s", (int)stem_len, base, n, ext);
        }
        char *full = path_join(dest_dir, candidate_name);
        free(candidate_name);
        if (!full) {
            return NULL;
        }
        if (!path_exists(full)) {
            return full;
        }
        free(full);
    }
    return NULL;
}

/* ---------- Tree building ---------- */

static void free_entries(wsap_project *proj)
{
    for (size_t i = 0u; i < proj->entry_count; i++) {
        free(proj->entries[i].path);
        free(proj->entries[i].name);
    }
    free(proj->entries);
    proj->entries = NULL;
    proj->entry_count = 0u;
    proj->entry_cap = 0u;
}

static bool push_entry(wsap_project *proj, const char *path, const char *name,
                       uint32_t depth, bool is_dir, bool is_expanded,
                       size_t root_index)
{
    if (proj->entry_count == proj->entry_cap) {
        size_t ncap = proj->entry_cap ? proj->entry_cap * 2u : 64u;
        wsap_project_entry *ne = realloc(proj->entries, ncap * sizeof(*ne));
        if (!ne) {
            return false;
        }
        proj->entries = ne;
        proj->entry_cap = ncap;
    }
    wsap_project_entry *e = &proj->entries[proj->entry_count];
    e->path = dup_str(path);
    e->name = dup_str(name);
    if (!e->path || !e->name) {
        free(e->path);
        free(e->name);
        return false;
    }
    e->depth = depth;
    e->is_dir = is_dir;
    e->is_expanded = is_expanded;
    e->is_marked = set_contains(&proj->marked, path);
    e->root_index = root_index;
    proj->entry_count++;
    return true;
}

typedef struct dir_item {
    char *name;
    char *path;
    bool is_dir;
} dir_item;

static int cmp_dir_item(const void *a, const void *b)
{
    const dir_item *da = (const dir_item *)a;
    const dir_item *db = (const dir_item *)b;
    if (da->is_dir != db->is_dir) {
        return da->is_dir ? -1 : 1;
    }
    const char *sa = da->name;
    const char *sb = db->name;
    while (*sa && *sb) {
        int ca = tolower((unsigned char)*sa);
        int cb = tolower((unsigned char)*sb);
        if (ca != cb) {
            return ca - cb;
        }
        sa++;
        sb++;
    }
    if (*sa || *sb) {
        return *sa ? 1 : -1;
    }
    return strcmp(da->name, db->name);
}

static bool build_dir_rows(wsap_project *proj, const char *dir_path,
                           uint32_t depth, size_t root_index)
{
    DIR *dir = opendir(dir_path);
    if (!dir) {
        return true;
    }
    dir_item *items = NULL;
    size_t count = 0u;
    size_t cap = 0u;
    struct dirent *ent = NULL;
    while ((ent = readdir(dir)) != NULL) {
        const char *name = ent->d_name;
        if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0 ||
            strcmp(name, ".git") == 0) {
            continue;
        }
        char *full = path_join(dir_path, name);
        if (!full) {
            continue;
        }
        struct stat st;
        if (lstat(full, &st) != 0) {
            free(full);
            continue;
        }
        if (count == cap) {
            size_t ncap = cap ? cap * 2u : 32u;
            dir_item *ni = realloc(items, ncap * sizeof(*ni));
            if (!ni) {
                free(full);
                break;
            }
            items = ni;
            cap = ncap;
        }
        items[count].name = dup_str(name);
        items[count].path = full;
        items[count].is_dir = S_ISDIR(st.st_mode);
        if (!items[count].name) {
            free(full);
            break;
        }
        count++;
    }
    closedir(dir);

    if (count > 1u) {
        qsort(items, count, sizeof(*items), cmp_dir_item);
    }

    bool ok = true;
    for (size_t i = 0u; i < count; i++) {
        bool exp = items[i].is_dir && set_contains(&proj->expanded, items[i].path);
        if (!push_entry(proj, items[i].path, items[i].name, depth,
                        items[i].is_dir, exp, root_index)) {
            ok = false;
            break;
        }
        if (exp && !build_dir_rows(proj, items[i].path, depth + 1u, root_index)) {
            ok = false;
            break;
        }
    }

    for (size_t i = 0u; i < count; i++) {
        free(items[i].name);
        free(items[i].path);
    }
    free(items);
    return ok;
}

/* ---------- Public project API ---------- */

wsap_project *wsap_project_create(void)
{
    return calloc(1u, sizeof(wsap_project));
}

void wsap_project_destroy(wsap_project *proj)
{
    if (!proj) {
        return;
    }
    for (size_t i = 0u; i < proj->root_count; i++) {
        free(proj->roots[i]);
    }
    free(proj->roots);
    free_entries(proj);
    set_clear(&proj->expanded);
    set_clear(&proj->marked);
    free(proj->clipboard_path);
    clear_history(&proj->undo);
    clear_history(&proj->redo);
    free(proj);
}

void wsap_project_track_selection(wsap_project *proj, size_t *index)
{
    if (proj) proj->selected = index;
}

static size_t visible_ancestor(const wsap_project *proj, const char *path)
{
    size_t best = 0, selected = 0;
    for (size_t i = 0; i < proj->entry_count; ++i) {
        const wsap_project_entry *entry = &proj->entries[i];
        if (!strcmp(entry->path, path)) return i;
        if (!entry->is_dir) continue;
        size_t n = strlen(entry->path);
        if (n > best && !strncmp(entry->path, path, n) && (path[n] == '/' || n == 1)) {
            selected = i;
            best = n;
        }
    }
    return selected;
}

bool wsap_project_refresh(wsap_project *proj)
{
    if (!proj) return false;
    /* Keep the previous rows available until the new tree is complete. */
    wsap_project next = *proj;
    next.entries = NULL;
    next.entry_count = next.entry_cap = 0;
    for (size_t r = 0; r < proj->root_count; ++r) {
        const char *rp = proj->roots[r];
        bool expanded = set_contains(&proj->expanded, rp);
        if (!push_entry(&next, rp, path_basename(rp), 0, true, expanded, r) ||
            (expanded && !build_dir_rows(&next, rp, 1, r))) {
            free_entries(&next);
            return false;
        }
    }
    if (proj->selected) {
        const wsap_project_entry *entry = wsap_project_entry_get(proj, *proj->selected);
        *proj->selected = entry ? visible_ancestor(&next, entry->path) : 0;
    }
    free_entries(proj);
    proj->entries = next.entries;
    proj->entry_count = next.entry_count;
    proj->entry_cap = next.entry_cap;
    return true;
}

bool wsap_project_add_root(wsap_project *proj, const char *path)
{
    if (!proj || !path || !path[0]) {
        return false;
    }
    char *norm = realpath(path, NULL);
    if (!norm || !path_is_dir(norm)) {
        free(norm);
        return false;
    }
    for (size_t i = 0u; i < proj->root_count; i++) {
        if (strcmp(proj->roots[i], norm) == 0) {
            free(norm);
            return true;
        }
    }
    if (proj->root_count == proj->root_cap) {
        size_t ncap = proj->root_cap ? proj->root_cap * 2u : 4u;
        char **nr = realloc(proj->roots, ncap * sizeof(*nr));
        if (!nr) {
            free(norm);
            return false;
        }
        proj->roots = nr;
        proj->root_cap = ncap;
    }
    proj->roots[proj->root_count++] = norm;
    set_add(&proj->expanded, norm);
    return wsap_project_refresh(proj);
}

static bool root_contains(const char *root, const char *path)
{
    if (!path || !*path) return false;
    size_t len = strlen(root);
    return !strncmp(root, path, len) &&
           (!path[len] || path[len] == '/' || (len == 1 && root[0] == '/'));
}

static bool left_project(const wsap_project *proj, const char *removed, const char *path)
{
    return root_contains(removed, path) && !wsap_project_root_for_path(proj, path);
}

static void prune_paths(const wsap_project *proj, const char *removed, str_set *set)
{
    size_t count = 0;
    for (size_t i = 0; i < set->count; ++i) {
        char *path = set->items[i];
        if (left_project(proj, removed, path)) free(path);
        else set->items[count++] = path;
    }
    set->count = count;
}

static void prune_history(const wsap_project *proj, const char *removed, undo_stack *stack)
{
    size_t count = 0;
    for (size_t i = 0; i < stack->count; ++i) {
        undo_record *rec = &stack->items[i];
        if (left_project(proj, removed, rec->src) || left_project(proj, removed, rec->dst))
            free_record(rec);
        else
            stack->items[count++] = *rec;
    }
    stack->count = count;
}

static void forget_paths(wsap_project *proj, const char *removed, bool closing_root)
{
    const wsap_project *remaining = closing_root ? proj : NULL;
    prune_paths(remaining, removed, &proj->expanded);
    prune_paths(remaining, removed, &proj->marked);
    prune_history(remaining, removed, &proj->undo);
    prune_history(remaining, removed, &proj->redo);
    if (left_project(remaining, removed, proj->clipboard_path)) {
        free(proj->clipboard_path);
        proj->clipboard_path = NULL;
        proj->clipboard_is_cut = false;
    }
}

bool wsap_project_remove_root(wsap_project *proj, size_t root_index)
{
    if (!proj || root_index >= proj->root_count) {
        return false;
    }
    char *removed = proj->roots[root_index];
    if (root_index + 1u < proj->root_count) {
        memmove(&proj->roots[root_index], &proj->roots[root_index + 1u],
                (proj->root_count - root_index - 1u) * sizeof(char *));
    }
    proj->root_count--;
    forget_paths(proj, removed, true);
    free(removed);
    return wsap_project_refresh(proj);
}

size_t wsap_project_root_count(const wsap_project *proj)
{
    return proj ? proj->root_count : 0u;
}

const char *wsap_project_root_path(const wsap_project *proj, size_t root_index)
{
    if (!proj || root_index >= proj->root_count) {
        return NULL;
    }
    return proj->roots[root_index];
}

const char *wsap_project_root_for_path(const wsap_project *proj, const char *path)
{
    const char *best = NULL;
    for (size_t i = 0; i < wsap_project_root_count(proj); ++i) {
        const char *root = proj->roots[i];
        if ((!best || strlen(root) > strlen(best)) && root_contains(root, path)) best = root;
    }
    return best;
}

const char *wsap_project_relative_path(const wsap_project *proj, const char *path,
                                       const char *fallback)
{
    const char *root = wsap_project_root_for_path(proj, path);
    if (!root) return fallback;
    path += strlen(root);
    while (*path == '/') ++path;
    return *path ? path : ".";
}

size_t wsap_project_entry_count(const wsap_project *proj)
{
    return proj ? proj->entry_count : 0u;
}

const wsap_project_entry *wsap_project_entry_get(const wsap_project *proj,
                                                 size_t index)
{
    if (!proj || index >= proj->entry_count) {
        return NULL;
    }
    return &proj->entries[index];
}

ptrdiff_t wsap_project_find_entry(const wsap_project *proj, const char *path)
{
    if (!proj || !path) {
        return -1;
    }
    for (size_t i = 0u; i < proj->entry_count; i++) {
        if (strcmp(proj->entries[i].path, path) == 0) {
            return (ptrdiff_t)i;
        }
    }
    return -1;
}

bool wsap_project_set_expanded(wsap_project *proj,
                               size_t entry_index,
                               bool expanded)
{
    if (!proj || entry_index >= proj->entry_count || !proj->entries[entry_index].is_dir) {
        return false;
    }
    if (expanded) {
        set_add(&proj->expanded, proj->entries[entry_index].path);
    } else {
        set_remove(&proj->expanded, proj->entries[entry_index].path);
    }
    return wsap_project_refresh(proj);
}

bool wsap_project_toggle_expanded(wsap_project *proj, size_t entry_index)
{
    if (!proj || entry_index >= proj->entry_count || !proj->entries[entry_index].is_dir) {
        return false;
    }
    return wsap_project_set_expanded(proj, entry_index,
                                     !proj->entries[entry_index].is_expanded);
}

#define WSAP_PROJECT_MAX_WALK_DEPTH 128

static void expand_recursive(wsap_project *proj, const char *dir_path, int depth)
{
    if (depth > WSAP_PROJECT_MAX_WALK_DEPTH) {
        return;
    }
    set_add(&proj->expanded, dir_path);
    DIR *dir = opendir(dir_path);
    if (!dir) {
        return;
    }
    struct dirent *ent = NULL;
    while ((ent = readdir(dir)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0 ||
            strcmp(ent->d_name, ".git") == 0) {
            continue;
        }
        char *child = path_join(dir_path, ent->d_name);
        if (!child) {
            continue;
        }
        struct stat st;
        if (lstat(child, &st) == 0 && S_ISDIR(st.st_mode)) {
            expand_recursive(proj, child, depth + 1);
        }
        free(child);
    }
    closedir(dir);
}

bool wsap_project_expand_all(wsap_project *proj)
{
    if (!proj) {
        return false;
    }
    for (size_t i = 0u; i < proj->root_count; i++) {
        expand_recursive(proj, proj->roots[i], 0);
    }
    return wsap_project_refresh(proj);
}

bool wsap_project_collapse_all(wsap_project *proj)
{
    if (!proj) {
        return false;
    }
    set_clear(&proj->expanded);
    return wsap_project_refresh(proj);
}

bool wsap_project_toggle_mark(wsap_project *proj, size_t entry_index)
{
    if (!proj || entry_index >= proj->entry_count) {
        return false;
    }
    const char *p = proj->entries[entry_index].path;
    bool marked = !set_contains(&proj->marked, p);
    if (marked && !set_add(&proj->marked, p)) return false;
    if (!marked) set_remove(&proj->marked, p);
    /* Overlapping roots can show the same file more than once. */
    for (size_t i = 0; i < proj->entry_count; ++i)
        if (!strcmp(proj->entries[i].path, p)) proj->entries[i].is_marked = marked;
    return true;
}

void wsap_project_clear_marks(wsap_project *proj)
{
    if (!proj) {
        return;
    }
    set_clear(&proj->marked);
    for (size_t i = 0u; i < proj->entry_count; i++) {
        proj->entries[i].is_marked = false;
    }
}

size_t wsap_project_marked_count(const wsap_project *proj)
{
    return proj ? proj->marked.count : 0u;
}

bool wsap_project_get_compare_pair(const wsap_project *proj,
                                   const char **out_first,
                                   const char **out_second)
{
    if (!proj || proj->marked.count != 2u) {
        return false;
    }
    if (out_first) {
        *out_first = proj->marked.items[0];
    }
    if (out_second) {
        *out_second = proj->marked.items[1];
    }
    return true;
}

/* ---------- Filesystem operations & undo/redo ---------- */

bool wsap_project_new_file(wsap_project *proj, const char *path)
{
    if (!proj || !path || !path[0]) {
        return false;
    }
    int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
    if (fd < 0 && errno == ENOENT) {
        char *folder = dup_str(path);
        char *slash = folder ? strrchr(folder, '/') : NULL;
        if (slash && slash != folder) {
            *slash = '\0';
            if (mkdir_p(folder)) fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
        }
        free(folder);
    }
    if (fd < 0) {
        return false;
    }
    close(fd);
    record_undo(proj, UNDO_CREATE_FILE, NULL, path, false, NULL);
    return wsap_project_refresh(proj);
}

bool wsap_project_new_dir(wsap_project *proj, const char *path)
{
    if (!proj || !path || !path[0]) {
        return false;
    }
    if (mkdir(path, 0755) != 0) {
        return false;
    }
    record_undo(proj, UNDO_CREATE_DIR, NULL, path, true, NULL);
    return wsap_project_refresh(proj);
}

bool wsap_project_rename(wsap_project *proj,
                         const char *old_path,
                         const char *new_path)
{
    if (!proj || !old_path || !new_path || !old_path[0] || !new_path[0]) {
        return false;
    }
    if (path_exists(new_path)) {
        return false;
    }
    /* Either argument can point into the project rows that a move replaces. */
    char *src = dup_str(old_path);
    char *dst = dup_str(new_path);
    struct stat st;
    bool is_dir = lstat(old_path, &st) == 0 && S_ISDIR(st.st_mode);
    if (!src || !dst || rename(src, dst) != 0) {
        free(src);
        free(dst);
        return false;
    }
    record_undo(proj, UNDO_RENAME, src, dst, is_dir, NULL);
    bool ok = finish_move(proj, src, dst, is_dir);
    free(src);
    free(dst);
    return ok;
}

bool wsap_project_duplicate(wsap_project *proj,
                            const char *src_path,
                            char **out_dst_path)
{
    if (!proj || !src_path || !path_exists(src_path)) {
        return false;
    }
    char *dir = path_dirname(src_path);
    if (!dir) {
        return false;
    }
    char *dst = unique_copy_path(src_path, dir);
    free(dir);
    if (!dst) {
        return false;
    }
    struct stat st;
    bool is_dir = lstat(src_path, &st) == 0 && S_ISDIR(st.st_mode);
    copy_list copied = {0};
    if (!copy_recursive(src_path, dst, &copied)) {
        free(dst);
        return false;
    }
    record_undo(proj, UNDO_COPY, src_path, dst, is_dir, &copied);
    bool ok = wsap_project_refresh(proj);
    if (out_dst_path) {
        *out_dst_path = dst;
    } else {
        free(dst);
    }
    return ok;
}

char *wsap_project_absolute_entry_path(const char *path)
{
    if (!path || !*path) return NULL;
    char *clean = strip_trailing_slashes(path);
    if (!clean) return NULL;
    const char *name = path_basename(clean);
    char *entry = NULL;
    if (!wsap_drive_path(name) && strcmp(name, ".") && strcmp(name, "..") && strcmp(name, "/")) {
        /* Resolve the parent alone so removing a link never removes its target. */
        char *dir = path_dirname(clean);
        char *parent = dir ? realpath(dir, NULL) : NULL;
        if (parent) entry = path_join(parent, name);
        free(parent);
        free(dir);
    }
    free(clean);
    return entry;
}

struct wsap_removal {
    copy_list tree;
    bool permanent;
};

void wsap_removal_destroy(struct wsap_removal *removal)
{
    if (!removal) return;
    clear_copies(&removal->tree);
    free(removal);
}

struct wsap_removal *wsap_removal_prepare(const char *path, bool permanent)
{
    char *entry = wsap_project_absolute_entry_path(path);
    if (!entry) return NULL;
    struct wsap_removal *removal = calloc(1, sizeof(*removal));
    if (removal) {
        removal->permanent = permanent;
        removal->tree.review = true;
        if (!collect_tree(entry, NULL, 0, &removal->tree)) {
            wsap_removal_destroy(removal);
            removal = NULL;
        }
    }
    free(entry);
    return removal;
}

static bool trash_entry(wsap_project *proj, const char *path, const copy_list *reviewed);

bool wsap_removal_apply(wsap_project *proj, const struct wsap_removal *removal)
{
    if (!proj || !removal || !removal->tree.count) return false;
    const copy_list *tree = &removal->tree;
    const char *path = tree->items[tree->count - 1].path;
    if (wsap_project_find_entry(proj, path) < 0) return false;
    if (!removal->permanent) return trash_entry(proj, path, tree) && wsap_project_refresh(proj);
    if (!remove_copy(tree, false)) return false;
    forget_paths(proj, path, false);
    return wsap_project_refresh(proj);
}

bool wsap_project_delete_permanent(wsap_project *proj, const char *path)
{
    if (!proj) return false;
    char *entry = wsap_project_absolute_entry_path(path);
    bool ok = entry && wsap_project_remove_tree(entry);
    if (ok) forget_paths(proj, entry, false);
    free(entry);
    return ok && wsap_project_refresh(proj);
}

#ifndef _WIN32
static char *xdg_trash_root(void)
{
    const char *xdg = getenv("XDG_DATA_HOME");
    if (xdg && xdg[0]) {
        char *clean = strip_trailing_slashes(xdg);
        if (!clean) {
            return NULL;
        }
        char *out = path_join(clean, "Trash");
        free(clean);
        return out;
    }
    const char *home = getenv("HOME");
    if (!home || !home[0]) {
        return NULL;
    }
    char *clean = strip_trailing_slashes(home);
    if (!clean) {
        return NULL;
    }
    size_t len = strlen(clean) + sizeof("/.local/share/Trash");
    char *out = malloc(len);
    if (out) {
        snprintf(out, len, "%s/.local/share/Trash", clean);
    }
    free(clean);
    return out;
}

static char *percent_encode_path(const char *path)
{
    size_t len = strlen(path);
    if (len > (SIZE_MAX - 1u) / 3u) {
        return NULL;
    }
    char *out = malloc(len * 3u + 1u);
    if (!out) {
        return NULL;
    }
    static const char HEX[] = "0123456789ABCDEF";
    size_t pos = 0u;
    for (size_t i = 0u; i < len; i++) {
        unsigned char c = (unsigned char)path[i];
        if (isalnum(c) || c == '/' || c == '-' || c == '_' || c == '.' || c == '~') {
            out[pos++] = (char)c;
        } else {
            out[pos++] = '%';
            out[pos++] = HEX[c >> 4];
            out[pos++] = HEX[c & 0x0Fu];
        }
    }
    out[pos] = '\0';
    return out;
}

static int reserve_trash_entry(const char *base, char **dest, char **info)
{
    char *trash = xdg_trash_root();
    if (!trash) return -1;
    char *files = path_join(trash, "files");
    char *meta = path_join(trash, "info");
    free(trash);
    int fd = -1;
    size_t length = strlen(base) + sizeof(".9999.trashinfo");
    char *name = malloc(length);
    if (name && files && meta && mkdir_p(files) && mkdir_p(meta)) {
        for (unsigned i = 1; i < 10000; ++i) {
            if (i == 1) strcpy(name, base);
            else snprintf(name, length, "%s.%u", base, i);
            char *file = path_join(files, name);
            if (!file) break;
            if (path_exists(file)) {
                free(file);
                continue;
            }
            strcat(name, ".trashinfo");
            char *record = path_join(meta, name);
            if (record) fd = open(record, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
            if (fd >= 0) {
                *dest = file;
                *info = record;
                break;
            }
            int error = errno;
            free(record);
            free(file);
            if (error != EEXIST) break;
        }
    }
    free(name);
    free(files);
    free(meta);
    return fd;
}

static bool trash_xdg(const char *entry, const copy_list *reviewed)
{
    char *dest = NULL, *info = NULL;
    int fd = reserve_trash_entry(path_basename(entry), &dest, &info);
    if (fd < 0) return false;
    char *enc = percent_encode_path(entry);
    time_t now = time(NULL);
    struct tm tm_buf;
    char ts[32] = "1970-01-01T00:00:00";
    if (localtime_r(&now, &tm_buf))
        strftime(ts, sizeof(ts), "%Y-%m-%dT%H:%M:%S", &tm_buf);
    bool written = enc && dprintf(fd, "[Trash Info]\nPath=%s\nDeletionDate=%s\n", enc, ts) > 0;
    if (close(fd) != 0) written = false;
    free(enc);
    bool copied = false;
    bool moved = written && move_entry(entry, dest, reviewed, &copied);
    /* A partial source removal can leave the complete copy only in Trash. */
    if (!moved && !copied) unlink(info);
    free(info);
    free(dest);
    return moved;
}
#endif

static bool trash_entry(wsap_project *proj, const char *path, const copy_list *reviewed)
{
    if (!proj || (reviewed && !tree_unchanged(reviewed))) return false;
    char *entry = wsap_project_absolute_entry_path(path);
    if (!entry || !path_exists(entry)) {
        free(entry);
        return false;
    }
#ifdef _WIN32
    bool moved = wsap_win_recycle(entry);
#elif defined(__APPLE__)
    const char *xdg = getenv("XDG_DATA_HOME");
    bool moved = xdg && *xdg ? trash_xdg(entry, reviewed) : wsap_macos_trash(entry);
#else
    bool moved = trash_xdg(entry, reviewed);
#endif
    if (moved) forget_paths(proj, entry, false);
    free(entry);
    return moved;
}

bool wsap_project_trash(wsap_project *proj, const char *path)
{
    return trash_entry(proj, path, NULL) && wsap_project_refresh(proj);
}

size_t wsap_project_trash_files(wsap_project *proj, const char *root, char *const *paths, size_t count)
{
    if (!proj || !root || !paths) return 0;
    size_t done = 0;
    while (done < count) {
        char *path = path_join(root, paths[done]);
        struct stat st;
        bool moved = path && lstat(path, &st) == 0 && (S_ISREG(st.st_mode) || S_ISLNK(st.st_mode)) &&
                     trash_entry(proj, path, NULL);
        free(path);
        if (!moved) break;
        ++done;
    }
    if (done) wsap_project_refresh(proj);
    return done;
}

static bool set_clipboard(wsap_project *proj, const char *path, bool cut)
{
    struct stat st;
    if (!proj || !path || lstat(path, &st) != 0) return false;
    char *copy = dup_str(path);
    if (!copy) return false;
    free(proj->clipboard_path);
    proj->clipboard_path = copy;
    proj->clipboard_id = file_id(&st);
    proj->clipboard_is_cut = cut;
    return true;
}

bool wsap_project_clipboard_cut(wsap_project *proj, const char *path)
{
    return set_clipboard(proj, path, true);
}

bool wsap_project_clipboard_copy(wsap_project *proj, const char *path)
{
    return set_clipboard(proj, path, false);
}

bool wsap_project_clipboard_paste(wsap_project *proj,
                                  const char *dest_dir,
                                  char **out_dst_path)
{
    if (!proj || !proj->clipboard_path || !dest_dir || !path_is_dir(dest_dir)) {
        return false;
    }
    char *src = proj->clipboard_path;
    if (!path_matches(src, proj->clipboard_id)) {
        return false;
    }
    bool is_dir = path_is_dir(src);
    if (is_dir && path_is_same_or_descendant(dest_dir, src)) {
        return false;
    }
    char *dst = NULL;
    bool ok;
    if (proj->clipboard_is_cut) {
        dst = path_join(dest_dir, path_basename(src));
        if (!dst || path_exists(dst)) {
            free(dst);
            return false;
        }
        if (!move_entry(src, dst, NULL, NULL)) {
            free(dst);
            return false;
        }
        record_undo(proj, UNDO_RENAME, src, dst, is_dir, NULL);
        proj->clipboard_path = NULL;
        proj->clipboard_is_cut = false;
        ok = finish_move(proj, src, dst, is_dir);
        free(src);
    } else {
        dst = unique_copy_path(src, dest_dir);
        copy_list copied = {0};
        if (!dst || !copy_recursive(src, dst, &copied)) {
            free(dst);
            return false;
        }
        record_undo(proj, UNDO_COPY, src, dst, is_dir, &copied);
        ok = wsap_project_refresh(proj);
    }

    if (out_dst_path) {
        *out_dst_path = dst;
    } else {
        free(dst);
    }
    return ok;
}

bool wsap_project_can_undo(const wsap_project *proj)
{
    return proj && proj->undo.count > 0;
}

bool wsap_project_can_redo(const wsap_project *proj)
{
    return proj && proj->redo.count > 0;
}

static bool move_recorded_path(const char *src, const char *dst, file_identity id)
{
    /* Saving the moved document in place can change its size and timestamp. */
    struct stat st;
    return path_matches(src, id) && lstat(dst, &st) != 0 && errno == ENOENT &&
           rename(src, dst) == 0;
}

bool wsap_project_undo(wsap_project *proj)
{
    if (!wsap_project_can_undo(proj) || !reserve_history(&proj->redo)) return false;
    undo_record rec = proj->undo.items[proj->undo.count - 1];
    bool ok = false;
    struct stat st;
    switch (rec.kind) {
    case UNDO_CREATE_FILE:
        ok = lstat(rec.dst, &st) == 0 && same_file(rec.id, file_id(&st)) &&
             S_ISREG(st.st_mode) && st.st_size == 0 && unlink(rec.dst) == 0;
        break;
    case UNDO_CREATE_DIR:
        ok = path_matches(rec.dst, rec.id) && rmdir(rec.dst) == 0;
        break;
    case UNDO_COPY:
        ok = remove_copy(&rec.copied, false);
        break;
    case UNDO_RENAME:
        ok = move_recorded_path(rec.dst, rec.src, rec.id);
        break;
    }
    if (!ok) return false;
    --proj->undo.count;
    proj->redo.items[proj->redo.count++] = rec;
    if (rec.kind == UNDO_RENAME) return finish_move(proj, rec.dst, rec.src, rec.is_dir);
    prune_paths(NULL, rec.dst, &proj->expanded);
    prune_paths(NULL, rec.dst, &proj->marked);
    return wsap_project_refresh(proj);
}

static void rebind_redo(undo_stack *redo, file_identity old, file_identity current)
{
    /* Redoing a creation gives later moves of the same file a new inode. */
    for (size_t i = 0; i + 1 < redo->count; ++i) {
        undo_record *next = &redo->items[i];
        if (next->src && same_file(next->id, old)) next->id = current;
    }
}

bool wsap_project_redo(wsap_project *proj)
{
    if (!wsap_project_can_redo(proj) || !reserve_history(&proj->undo)) return false;
    undo_record rec = proj->redo.items[proj->redo.count - 1];
    switch (rec.kind) {
    case UNDO_CREATE_FILE:
    case UNDO_CREATE_DIR: {
        if (rec.kind == UNDO_CREATE_FILE) {
            int fd = open(rec.dst, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
            if (fd < 0) return false;
            close(fd);
        } else if (mkdir(rec.dst, 0755) != 0) {
            return false;
        }
        struct stat st;
        if (lstat(rec.dst, &st) != 0) return false;
        rebind_redo(&proj->redo, rec.id, file_id(&st));
        rec.id = file_id(&st);
        break;
    }
    case UNDO_COPY: {
        copy_list copied = {0};
        if (!path_matches(rec.src, rec.id) || path_exists(rec.dst) ||
            !copy_recursive(rec.src, rec.dst, &copied)) return false;
        if (proj->redo.count > 1) {
            for (size_t i = 0; i < rec.copied.count; ++i) {
                const copied_file *old = &rec.copied.items[i];
                struct stat st;
                if (lstat(old->path, &st) == 0) rebind_redo(&proj->redo, old->id, file_id(&st));
            }
        }
        clear_copies(&rec.copied);
        rec.copied = copied;
        break;
    }
    case UNDO_RENAME:
        if (!move_recorded_path(rec.src, rec.dst, rec.id)) return false;
        break;
    }
    --proj->redo.count;
    proj->undo.items[proj->undo.count++] = rec;
    return rec.kind == UNDO_RENAME ? finish_move(proj, rec.src, rec.dst, rec.is_dir)
                                   : wsap_project_refresh(proj);
}

/* ---------- Recursive file listing with .gitignore ---------- */

typedef struct gi_rule {
    char *pattern;
    size_t base_len;
    bool negated;
    bool dir_only;
    bool anchored;
} gi_rule;

typedef struct gi_list {
    gi_rule *rules;
    size_t count;
    size_t cap;
} gi_list;

static bool gi_glob(const char *pat, const char *str)
{
    return wsap_ide_gitignore_glob(pat, str);
}

static void gi_load(gi_list *list, const char *dir_path, size_t root_len)
{
    char *p = path_join(dir_path, ".gitignore");
    if (!p) {
        return;
    }
    FILE *fp = fopen(p, "rb");
    free(p);
    if (!fp) {
        return;
    }
    size_t dlen = strlen(dir_path);
    size_t base_len = dlen > root_len ? dlen - root_len : 0u;
    char line[1024];
    while (fgets(line, sizeof(line), fp)) {
        size_t len = strlen(line);
        if (len == sizeof(line) - 1u && line[len - 1u] != '\n') {
            int ch;
            while ((ch = fgetc(fp)) != EOF && ch != '\n') {
            }
            continue;
        }
        while (len > 0u && (line[len - 1u] == '\n' || line[len - 1u] == '\r')) {
            line[--len] = '\0';
        }
        if (len == 0u || line[0] == '#') {
            continue;
        }
        char *pat = line;
        bool negated = false;
        bool dir_only = false;
        bool anchored = false;
        if (pat[0] == '!') {
            negated = true;
            pat++;
            len--;
        }
        if (len == 0u) {
            continue;
        }
        if (pat[len - 1u] == '/') {
            dir_only = true;
            pat[--len] = '\0';
        }
        if (len == 0u) {
            continue;
        }
        if (pat[0] == '/') {
            anchored = true;
            pat++;
        } else if (strchr(pat, '/')) {
            anchored = true;
        }
        if (list->count == list->cap) {
            size_t ncap = list->cap ? list->cap * 2u : 16u;
            gi_rule *nr = realloc(list->rules, ncap * sizeof(*nr));
            if (!nr) {
                break;
            }
            list->rules = nr;
            list->cap = ncap;
        }
        gi_rule *r = &list->rules[list->count];
        r->pattern = dup_str(pat);
        if (!r->pattern) {
            break;
        }
        r->base_len = base_len;
        r->negated = negated;
        r->dir_only = dir_only;
        r->anchored = anchored;
        list->count++;
    }
    fclose(fp);
}

static bool gi_ignored(const gi_list *list, const char *rel, const char *name, bool is_dir)
{
    bool ignored = false;
    for (size_t i = 0u; i < list->count; i++) {
        const gi_rule *r = &list->rules[i];
        if (r->dir_only && !is_dir) {
            continue;
        }
        const char *sub = rel;
        if (r->base_len > 0u) {
            if (strlen(rel) <= r->base_len) {
                continue;
            }
            sub = rel + r->base_len;
            if (*sub == '/') {
                sub++;
            }
        }
        bool hit = r->anchored ? gi_glob(r->pattern, sub)
                               : (gi_glob(r->pattern, name) || gi_glob(r->pattern, sub));
        if (hit) {
            ignored = !r->negated;
        }
    }
    return ignored;
}

typedef struct list_ctx {
    size_t root_len;
    bool include_ignored;
    size_t max_files;
    gi_list gi;
    char **paths;
    size_t count;
    size_t cap;
} list_ctx;

static void list_walk(list_ctx *ctx, const char *dir_path, int depth)
{
    if (ctx->count >= ctx->max_files || depth > WSAP_PROJECT_MAX_WALK_DEPTH) {
        return;
    }
    size_t saved = ctx->gi.count;
    if (!ctx->include_ignored) {
        gi_load(&ctx->gi, dir_path, ctx->root_len);
    }
    DIR *dir = opendir(dir_path);
    if (!dir) {
        while (ctx->gi.count > saved) {
            free(ctx->gi.rules[--ctx->gi.count].pattern);
        }
        return;
    }
    struct dirent *ent = NULL;
    while ((ent = readdir(dir)) != NULL && ctx->count < ctx->max_files) {
        const char *name = ent->d_name;
        if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0 ||
            strcmp(name, ".git") == 0) {
            continue;
        }
        char *full = path_join(dir_path, name);
        if (!full) {
            break;
        }
        struct stat st;
        if (lstat(full, &st) != 0) {
            free(full);
            continue;
        }
        bool is_dir = S_ISDIR(st.st_mode);
        bool is_reg = S_ISREG(st.st_mode);
        if (!is_dir && !is_reg) {
            free(full);
            continue;
        }
        const char *rel = full + ctx->root_len;
        if (*rel == '/') {
            rel++;
        }
        if (!ctx->include_ignored && gi_ignored(&ctx->gi, rel, name, is_dir)) {
            free(full);
            continue;
        }
        if (is_dir) {
            list_walk(ctx, full, depth + 1);
            free(full);
        } else {
            if (ctx->count == ctx->cap) {
                size_t ncap = ctx->cap ? ctx->cap * 2u : 64u;
                char **np = realloc(ctx->paths, ncap * sizeof(*np));
                if (!np) {
                    free(full);
                    break;
                }
                ctx->paths = np;
                ctx->cap = ncap;
            }
            ctx->paths[ctx->count++] = full;
        }
    }
    closedir(dir);
    while (ctx->gi.count > saved) {
        free(ctx->gi.rules[--ctx->gi.count].pattern);
    }
}

bool wsap_project_list_files(const wsap_project *proj,
                             bool include_ignored,
                             size_t max_files,
                             char ***out_paths,
                             size_t *out_count)
{
    if (!proj || !out_paths || !out_count) {
        return false;
    }
    *out_paths = NULL;
    *out_count = 0u;
    list_ctx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.include_ignored = include_ignored;
    ctx.max_files = max_files == 0u ? WSAP_PROJECT_DEFAULT_MAX_FILES : max_files;

    for (size_t i = 0u; i < proj->root_count && ctx.count < ctx.max_files; i++) {
        ctx.root_len = strlen(proj->roots[i]);
        list_walk(&ctx, proj->roots[i], 0);
        for (size_t g = 0u; g < ctx.gi.count; g++) {
            free(ctx.gi.rules[g].pattern);
        }
        free(ctx.gi.rules);
        ctx.gi.rules = NULL;
        ctx.gi.count = 0u;
        ctx.gi.cap = 0u;
    }

    *out_paths = ctx.paths;
    *out_count = ctx.count;
    return true;
}

void wsap_project_free_file_list(char **paths, size_t count)
{
    if (!paths) {
        return;
    }
    for (size_t i = 0u; i < count; i++) {
        free(paths[i]);
    }
    free(paths);
}

/* ---------- Safe external open helpers (no shell) ---------- */

#ifndef _WIN32
static bool spawn_detached_exec(char *const argv[])
{
    int err_pipe[2] = { -1, -1 };
    if (!wsap_ide_pipe_cloexec(err_pipe)) {
        return false;
    }

    pid_t pid = fork();
    if (pid < 0) {
        close(err_pipe[0]);
        close(err_pipe[1]);
        return false;
    }
    if (pid == 0) {
        close(err_pipe[0]);
        if (!wsap_ide_move_fd_above_stdio(&err_pipe[1])) {
            _exit(127);
        }
        pid_t grand = fork();
        if (grand < 0) {
            int err = errno;
            ssize_t ignored = write(err_pipe[1], &err, sizeof(err));
            (void)ignored;
            _exit(127);
        }
        if (grand > 0) {
            _exit(0);
        }
        /* The new process must outlive the terminal that started the editor. */
        (void)setsid();
        int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            if (devnull != STDIN_FILENO) {
                (void)wsap_ide_dup2_retry(devnull, STDIN_FILENO);
            }
            if (devnull != STDOUT_FILENO) {
                (void)wsap_ide_dup2_retry(devnull, STDOUT_FILENO);
            }
            if (devnull != STDERR_FILENO) {
                (void)wsap_ide_dup2_retry(devnull, STDERR_FILENO);
            }
            if (devnull > STDERR_FILENO) {
                close(devnull);
            }
        }
        execvp(argv[0], argv);
        int err = errno;
        ssize_t ignored = write(err_pipe[1], &err, sizeof(err));
        (void)ignored;
        _exit(127);
    }

    close(err_pipe[1]);
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
    }
    int child_err = 0;
    ssize_t n;
    do {
        n = read(err_pipe[0], &child_err, sizeof(child_err));
    } while (n < 0 && errno == EINTR);
    close(err_pipe[0]);
    return n == 0;
}
#endif
static bool open_with_system(const char *target)
{
#ifdef _WIN32
    return wsap_win_open(target);
#else
    char *prefixed = NULL;
    const char *safe = target;
    if (target[0] == '-') {
        prefixed = path_join(".", target);
        if (!prefixed) {
            return false;
        }
        safe = prefixed;
    }
#if defined(__APPLE__)
    char *argv[] = { "open", (char *)(uintptr_t)safe, NULL };
#else
    char *argv[] = { "xdg-open", (char *)(uintptr_t)safe, NULL };
#endif
    bool ok = spawn_detached_exec(argv);
    free(prefixed);
    return ok;
#endif

}

bool wsap_project_open_with_system(const char *path)
{
    return path && path[0] && path_exists(path) && open_with_system(path);
}

bool wsap_project_open_url(const char *url)
{
    if (!url) {
        return false;
    }
    bool allowed = strncmp(url, "http://", 7) == 0 || strncmp(url, "https://", 8) == 0;
#if !defined(__APPLE__) && !defined(_WIN32)
    /* Shell file associations can launch an executable supplied by a link. */
    allowed = allowed || strncmp(url, "file://", 7) == 0;
#endif
    return allowed && open_with_system(url);
}

bool wsap_project_reveal_in_file_manager(const char *path)
{
    if (!path || !path[0] || !path_exists(path)) {
        return false;
    }
#if defined(_WIN32)
    return wsap_win_reveal(path);
#elif defined(__APPLE__)
    char *prefixed = path[0] == '-' ? path_join(".", path) : NULL;
    if (path[0] == '-' && !prefixed) {
        return false;
    }
    const char *safe = prefixed ? prefixed : path;
    char *argv[] = { "open", "-R", (char *)(uintptr_t)safe, NULL };
    bool ok = spawn_detached_exec(argv);
    free(prefixed);
    return ok;
#else
    char *target = path_is_dir(path) ? dup_str(path) : path_dirname(path);
    if (!target) {
        return false;
    }
    char *prefixed = target[0] == '-' ? path_join(".", target) : NULL;
    if (target[0] == '-' && !prefixed) {
        free(target);
        return false;
    }
    const char *safe = prefixed ? prefixed : target;
    char *argv[] = { "xdg-open", (char *)(uintptr_t)safe, NULL };
    bool ok = spawn_detached_exec(argv);
    free(prefixed);
    free(target);
    return ok;
#endif
}
