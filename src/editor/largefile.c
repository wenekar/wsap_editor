#define _GNU_SOURCE

#include "editor/largefile.h"

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef __linux__
#include <linux/fs.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#endif

#include "editor/encoding.h"
#include "editor/file.h"

#define LARGEFILE_DEFAULT_SCAN 8192

struct editor_largefile {
    void *mapping;
    size_t size;
    bool mapped;
};

struct editor_largefile *editor_largefile_take(char *bytes, size_t length)
{
    if (!bytes && length) return NULL;
    struct editor_largefile *file = malloc(sizeof(*file));
    if (file) *file = (struct editor_largefile){ .mapping = bytes, .size = length };
    return file;
}

#if defined(__linux__) && defined(O_TMPFILE) && defined(FICLONE)
/* MAP_PRIVATE on the source can still raise SIGBUS after external truncation.
 * A reflink shares the data extents but owns its size. O_EXCL prevents linking
 * the unnamed snapshot into the directory. */
static bool map_clone(struct editor_largefile *file, const char *path,
                      struct editor_file_state *state)
{
    if (!editor_file_state_get(path, state) || state->size <= EDITOR_LARGEFILE_THRESHOLD ||
        state->size >= SIZE_MAX) return false;
    int src = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
    if (src < 0) return false;
    const char *slash = strrchr(path, '/');
    char *dir = slash ? strndup(path, slash == path ? 1 : (size_t)(slash - path)) : strdup(".");
    int dst = dir ? open(dir, O_TMPFILE | O_EXCL | O_RDWR | O_CLOEXEC, 0600) : -1;
    free(dir);
    struct stat st;
    bool cloned = dst >= 0 && fstat(src, &st) == 0 && S_ISREG(st.st_mode) &&
                  (uint64_t)st.st_dev == state->device && (uint64_t)st.st_ino == state->inode &&
                  ioctl(dst, FICLONE, src) == 0 && fstat(dst, &st) == 0 &&
                  (uint64_t)st.st_size == state->size &&
                  editor_file_check(state, path) == EDITOR_FILE_UNCHANGED;
    close(src);
    if (dst < 0) return false;
    void *mapping = cloned ? mmap(NULL, state->size, PROT_READ, MAP_PRIVATE, dst, 0) : MAP_FAILED;
    close(dst);
    if (mapping == MAP_FAILED) return false;
    *file = (struct editor_largefile){ .mapping = mapping, .size = state->size, .mapped = true };
    return true;
}
#endif

struct editor_largefile *editor_largefile_open_state(const char *path, struct editor_file_state *state)
{
    if (!path || !state) {
        errno = EINVAL;
        return NULL;
    }
    struct editor_largefile *file = calloc(1, sizeof(*file));
    if (!file) return NULL;
#if defined(__linux__) && defined(O_TMPFILE) && defined(FICLONE)
    if (map_clone(file, path, state)) return file;
#endif
    file->mapping = editor_file_read_state(path, &file->size, state);
    if (!file->mapping) {
        int error = errno;
        free(file);
        errno = error;
        return NULL;
    }
    return file;
}

struct editor_largefile *editor_largefile_open(const char *path)
{
    struct editor_file_state state;
    return editor_largefile_open_state(path, &state);
}

void editor_largefile_release_pages(struct editor_largefile *file, size_t offset, size_t length)
{
#ifdef __linux__
    if (file && file->mapped && offset < file->size && length <= file->size - offset)
        (void)madvise((char *)file->mapping + offset, length, MADV_DONTNEED);
#else
    (void)file;
    (void)offset;
    (void)length;
#endif
}

void editor_largefile_close(struct editor_largefile *file)
{
    if (!file) return;
#ifdef __linux__
    if (file->mapped) munmap(file->mapping, file->size);
    else
#endif
        free(file->mapping);
    free(file);
}

const char *editor_largefile_bytes(const struct editor_largefile *file)
{
    if (!file || !file->mapping)
        return "";
    return file->mapping;
}

uint64_t editor_largefile_size(const struct editor_largefile *file)
{
    return file ? file->size : 0;
}

bool editor_largefile_exceeds(const struct editor_largefile *file, uint64_t threshold)
{
    return editor_largefile_size(file) > threshold;
}

bool editor_largefile_mode(const struct editor_largefile *file)
{
    return editor_largefile_exceeds(file, EDITOR_LARGEFILE_THRESHOLD);
}

struct editor_encoding_info editor_largefile_encoding(struct editor_largefile *file)
{
    const char *bytes = editor_largefile_bytes(file);
    size_t length = (size_t)editor_largefile_size(file);
    size_t start = 0;
    const size_t window = 2u * 1024u * 1024u;
    for (size_t offset = 0; offset < length;) {
        size_t count = length - offset < window ? length - offset : window;
        size_t end = offset + count;
        /* A UTF-8 character may cross a window boundary. */
        while (end < length && end > start && ((unsigned char)bytes[end] & 0xc0) == 0x80)
            --end;
        if (end == start || memchr(bytes + start, 0, end - start) ||
            !editor_encoding_utf8_valid(bytes + start, end - start))
            return editor_encoding_detect(bytes, length);
        start = end;
        editor_largefile_release_pages(file, offset, count);
        offset += count;
    }
    return (struct editor_encoding_info){
        .encoding = EDITOR_ENCODING_UTF8,
        .bom = length >= 3 && !memcmp(bytes, "\xEF\xBB\xBF", 3),
    };
}

bool editor_largefile_binary(const struct editor_largefile *file, size_t scan)
{
    if (!file)
        return false;
    if (scan == 0)
        scan = LARGEFILE_DEFAULT_SCAN;
    if (scan > file->size)
        scan = (size_t)file->size;
    const char *bytes = editor_largefile_bytes(file);
    size_t extra = 0;
    while (scan < file->size && extra < 3 && ((unsigned char)bytes[scan] & 0xc0) == 0x80) {
        ++scan;
        ++extra;
    }
    if (memchr(bytes, '\0', scan))
        return true;
    return !editor_encoding_utf8_valid(bytes, scan);
}

/* True when the byte at `offset` ends a line. */
static bool is_break(char byte)
{
    return byte == '\n' || byte == '\r';
}

bool editor_largefile_locate(const struct editor_largefile *file, uint64_t offset,
                             struct editor_largefile_line *line)
{
    if (!file || offset >= file->size)
        return false;
    const char *bytes = editor_largefile_bytes(file);
    uint64_t start = offset;
    while (start > 0 && bytes[start - 1] != '\n')
        start--;
    uint64_t end = offset;
    while (end < file->size && bytes[end] != '\n')
        end++;
    while (end > start && is_break(bytes[end - 1]))
        end--;
    if (line)
        *line = (struct editor_largefile_line){.start = start, .length = end - start};
    return true;
}

uint64_t editor_largefile_count_lines(const struct editor_largefile *file,
                                      uint64_t offset, uint64_t length)
{
    if (!file || offset >= file->size)
        return 0;
    if (length > file->size - offset)
        length = file->size - offset;
    const char *bytes = editor_largefile_bytes(file);
    uint64_t count = 1;
    for (uint64_t i = 0; i < length; i++) {
        if (bytes[offset + i] == '\n')
            count++;
    }
    return count;
}

uint64_t editor_largefile_slice_line(const struct editor_largefile *file,
                                     const struct editor_largefile_line *line,
                                     uint64_t column, uint64_t width,
                                     struct editor_largefile_line *slices,
                                     size_t capacity, size_t *count)
{
    if (count)
        *count = 0;
    if (!file || !line || width == 0)
        return column;
    if (column > line->length)
        column = line->length;
    if (line->start > UINT64_MAX - column)
        return column;
    uint64_t remaining = line->length - column;
    uint64_t next = line->start + column;
    size_t used = 0;
    while (remaining > 0) {
        uint64_t take = remaining < width ? remaining : width;
        if (slices && used < capacity) {
            slices[used] = (struct editor_largefile_line){.start = next, .length = take};
            used++;
        }
        next += take;
        remaining -= take;
        /* One more slice needs room in the window. */
        if (slices && used == capacity && remaining > 0)
            break;
    }
    if (count)
        *count = used;
    return next - line->start;
}
