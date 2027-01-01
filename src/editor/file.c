#define _GNU_SOURCE

#include "platform/fd_io.h"
#include "platform/file_time.h"
#include "editor/file.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#ifndef O_DIRECTORY
#define O_DIRECTORY 0
#endif

#define EDITOR_PATH_MAX 4096

uint64_t editor_file_hash(const char *bytes, size_t length)
{
    return editor_file_hash_extend(UINT64_C(0xCBF29CE484222325), bytes, length);
}

uint64_t editor_file_hash_extend(uint64_t hash, const char *bytes, size_t length)
{
    for (size_t i = 0; i < length; i++) {
        hash ^= (unsigned char)bytes[i];
        hash *= 0x100000001B3ull;
    }
    return hash;
}

bool editor_file_entry_stamp(const char *path, uint64_t *stamp)
{
    struct stat st;
    if (!path || !stamp) {
        errno = EINVAL;
        return false;
    }
    if (lstat(path, &st) != 0) return false;
    if (!S_ISREG(st.st_mode) && !S_ISLNK(st.st_mode)) {
        errno = EINVAL;
        return false;
    }
    const uint64_t fields[] = {
        (uint64_t)st.st_dev, (uint64_t)st.st_ino, (uint64_t)st.st_mode,
        (uint64_t)st.st_size, (uint64_t)wsap_stat_mtime_ns(&st), (uint64_t)wsap_stat_ctime_ns(&st),
    };
    *stamp = editor_file_hash((const char *)fields, sizeof(fields));
    return true;
}

static struct editor_file_state file_state(const struct stat *st)
{
    return (struct editor_file_state){
        .present = true,
        .device = (uint64_t)st->st_dev,
        .inode = (uint64_t)st->st_ino,
        .size = (uint64_t)st->st_size,
        .mtime_ns = wsap_stat_mtime_ns(st),
    };
}

bool editor_file_state_get(const char *path, struct editor_file_state *state)
{
    if (!path || !state)
        return false;
    struct stat st;
    if (stat(path, &st) < 0)
        return false;
    if (!S_ISREG(st.st_mode)) {
        errno = EINVAL;
        return false;
    }
    *state = file_state(&st);
    return true;
}

bool editor_file_state_equal(const struct editor_file_state *a,
                             const struct editor_file_state *b)
{
    if (!a || !b)
        return false;
    if (a->present != b->present)
        return false;
    if (!a->present)
        return true;
    return a->device == b->device && a->inode == b->inode && a->size == b->size &&
           a->mtime_ns == b->mtime_ns;
}

enum editor_file_result editor_file_check(const struct editor_file_state *state,
                                          const char *path)
{
    if (!state || !path)
        return EDITOR_FILE_MISSING;
    struct editor_file_state current;
    if (!editor_file_state_get(path, &current)) {
        if (state->present)
            return EDITOR_FILE_MISSING;
        return EDITOR_FILE_UNCHANGED;
    }
    return editor_file_state_equal(state, &current) ? EDITOR_FILE_UNCHANGED
                                                    : EDITOR_FILE_CHANGED;
}

char *editor_file_read(const char *path, size_t *length)
{
    return editor_file_read_state(path, length, NULL);
}

char *editor_file_read_state(const char *path, size_t *length, struct editor_file_state *state)
{
    return editor_file_read_limited(path, SIZE_MAX, length, state);
}

char *editor_file_read_limited(const char *path, size_t limit, size_t *length,
                               struct editor_file_state *state)
{
    if (!path)
        return NULL;
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return NULL;
    struct stat st;
    if (fstat(fd, &st) < 0) {
        int error = errno ? errno : EINVAL;
        close(fd);
        errno = error;
        return NULL;
    }
    if (!S_ISREG(st.st_mode) || st.st_size < 0) {
        close(fd);
        errno = EINVAL;
        return NULL;
    }
    uint64_t size = (uint64_t)st.st_size;
    if (size >= SIZE_MAX || size > limit) {
        close(fd);
        errno = EFBIG;
        return NULL;
    }
    char *bytes = malloc((size_t)size + 1);
    if (!bytes) {
        close(fd);
        return NULL;
    }
    size_t done = 0;
    while (done < (size_t)size) {
        size_t remaining = (size_t)size - done;
        ssize_t got = wsap_fd_read(fd, bytes + done, remaining);
        if (got < 0) {
            if (errno == EINTR)
                continue;
            int error = errno;
            free(bytes);
            close(fd);
            errno = error;
            return NULL;
        }
        if (got == 0) {
            free(bytes);
            close(fd);
            errno = EAGAIN;
            return NULL;
        }
        done += (size_t)got;
    }
    if (state) {
        *state = file_state(&st);
        /* Never associate bytes read from one inode with the state of a
         * replacement that arrived while the file was being read. */
        struct editor_file_state after;
        bool stable = fstat(fd, &st) == 0;
        if (stable) {
            after = file_state(&st);
            stable = editor_file_state_equal(state, &after);
        }
        if (!stable) {
            free(bytes);
            close(fd);
            errno = EAGAIN;
            return NULL;
        }
    }
    close(fd);
    bytes[done] = '\0';
    if (length)
        *length = done;
    return bytes;
}

static bool write_all_at(int fd, const char *bytes, size_t length, size_t offset)
{
    size_t done = 0;
    while (done < length) {
        ssize_t wrote = pwrite(fd, bytes + done, length - done, (off_t)(offset + done));
        if (wrote < 0) {
            if (errno == EINTR)
                continue;
            return false;
        }
        if (wrote == 0) {
            errno = EIO;
            return false;
        }
        done += (size_t)wrote;
    }
    return true;
}

/* Compare against the opened inode, including changes made outside the editor.
 * Trim equal ends of each changed block. A short read or an unreadable range
 * falls back to writing the remainder, so no stale bytes are assumed equal. */
static bool write_changes(int fd, const char *bytes, size_t length, uint64_t old_size)
{
    char block[64 * 1024];
    size_t offset = 0;
    while (offset < length && offset < old_size) {
        size_t n = length - offset;
        if (n > sizeof(block)) n = sizeof(block);
        if (n > old_size - offset) n = (size_t)(old_size - offset);
        const char *next = bytes + offset;
        ssize_t got;
        do {
            got = pread(fd, block, n, (off_t)offset);
        } while (got < 0 && errno == EINTR);
        if (got != (ssize_t)n)
            return write_all_at(fd, next, length - offset, offset);
        if (memcmp(block, next, n) != 0) {
            size_t first = 0, end = n;
            while (first < n && block[first] == next[first]) first++;
            while (end > first && block[end - 1] == next[end - 1]) end--;
            if (!write_all_at(fd, next + first, end - first, offset + first))
                return false;
        }
        offset += n;
    }
    return write_all_at(fd, bytes + offset, length - offset, offset);
}

#ifndef _WIN32
/* Copies the name of the directory that holds `path` into `out`. */
static bool directory_of(const char *path, char *out, size_t size)
{
    const char *slash = strrchr(path, '/');
    if (!slash) {
        snprintf(out, size, ".");
        return true;
    }
    size_t length = (size_t)(slash - path);
    if (length == 0)
        length = 1;
    if (length >= size)
        return false;
    memcpy(out, path, length);
    out[length] = '\0';
    return true;
}

/* Flushes a new directory entry to disk. A file system that cannot
 * flush a directory keeps the entry in its cache. */
static void sync_directory(const char *path)
{
    char directory[EDITOR_PATH_MAX];
    if (!directory_of(path, directory, sizeof(directory)))
        return;
    int fd = open(directory, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0)
        return;
    fsync(fd);
    close(fd);
}

#endif

bool editor_file_save(const char *path, const char *bytes, size_t length,
                      struct editor_file_state *state)
{
    return editor_file_save_checked(path, bytes, length, NULL, state);
}

bool editor_file_save_checked(const char *path, const char *bytes, size_t length,
                              const struct editor_file_state *expected,
                              struct editor_file_state *state)
{
    if (!path || !bytes)
        return false;
    /* Open the path itself. The call follows a symbolic link, and it keeps the
     * inode of an existing file. Hard links, the owner, the mode, the ACLs, and
     * the extended attributes then stay. A save writes in place, so a crash
     * during the write can leave a partial file. */
    bool exclusive = expected && !expected->present;
    int fd = exclusive ? -1 : open(path, O_RDWR | O_CLOEXEC);
    bool can_compare = fd >= 0;
    if (!can_compare) {
        int create = !expected ? O_CREAT : exclusive ? O_CREAT | O_EXCL : 0;
        fd = open(path, O_WRONLY | create | O_CLOEXEC, 0666);
    }
    if (fd < 0) {
        if (expected && (exclusive ? errno == EEXIST : errno == ENOENT))
            errno = ESTALE;
        return false;
    }
    struct stat st;
    if (fstat(fd, &st) < 0) {
        int error = errno ? errno : EINVAL;
        close(fd);
        errno = error;
        return false;
    }
    if (!S_ISREG(st.st_mode) || st.st_size < 0) {
        close(fd);
        errno = EINVAL;
        return false;
    }
    /* A watcher event may still be in flight when the user presses Save. */
    struct editor_file_state opened = file_state(&st);
    if (expected && expected->present && !editor_file_state_equal(expected, &opened)) {
        close(fd);
        errno = ESTALE;
        return false;
    }
    uint64_t old_size = (uint64_t)st.st_size;
    if (!write_changes(fd, bytes, length, can_compare ? old_size : 0) ||
        (old_size > length && ftruncate(fd, (off_t)length) < 0) ||
        fsync(fd) < 0) {
        int error = errno ? errno : EIO;
        close(fd);
        errno = error;
        return false;
    }
    if (state && fstat(fd, &st) < 0) {
        int error = errno ? errno : EIO;
        close(fd);
        errno = error;
        return false;
    }
    if (close(fd) < 0)
        return false;
#ifndef _WIN32
    if (!can_compare) sync_directory(path);
#endif
    if (state)
        *state = file_state(&st);
    return true;
}
