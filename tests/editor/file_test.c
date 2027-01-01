#define _GNU_SOURCE
#ifdef NDEBUG
#undef NDEBUG
#endif

#include <assert.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#ifdef __linux__
#include <sys/xattr.h>
#endif
#include <unistd.h>

#include "editor/file.h"
#include "../test_support.h"

#ifndef _WIN32
static mode_t file_mode(const char *path)
{
    struct stat st;
    assert(stat(path, &st) == 0);
    return st.st_mode & 07777;
}
#endif

static uint64_t file_inode(const char *path)
{
    struct stat st;
    assert(stat(path, &st) == 0);
    return st.st_ino;
}

static int directory_entries(const char *path)
{
    DIR *directory = opendir(path);
    assert(directory);
    int count = 0;
    struct dirent *entry;
    while ((entry = readdir(directory)) != NULL) {
        if (strcmp(entry->d_name, ".") && strcmp(entry->d_name, ".."))
            count++;
    }
    closedir(directory);
    return count;
}

static void test_read_and_save(const char *directory)
{
    char path[PATH_MAX];
    test_path_join(path, sizeof(path), directory, "note.txt");
    const char bytes[] = "hello\0world";
    struct editor_file_state state;
    assert(editor_file_save(path, bytes, sizeof(bytes) - 1, &state));
    assert(state.present);
    assert(state.size == sizeof(bytes) - 1);
    assert(editor_file_check(&state, path) == EDITOR_FILE_UNCHANGED);

    size_t length = 0;
    char *read = editor_file_read(path, &length);
    assert(read);
    assert(length == sizeof(bytes) - 1);
    assert(memcmp(read, bytes, length) == 0);
    assert(read[length] == '\0');
    struct editor_file_state after;
    assert(!editor_file_read_limited(path, length - 1, NULL, &after) && errno == EFBIG);
    char *exact = editor_file_read_limited(path, length, NULL, &after);
    assert(exact && !memcmp(exact, read, length + 1) && editor_file_state_equal(&state, &after));
    free(exact);
    free(read);
    unlink(path);
}

static void check_contents(const char *path, const char *expected, size_t size)
{
    size_t length;
    char *contents = editor_file_read(path, &length);
    assert(contents && length == size && !memcmp(contents, expected, size));
    free(contents);
}

static void test_incremental_save(const char *directory)
{
    char path[PATH_MAX];
    test_path_join(path, sizeof(path), directory, "large.txt");
    const size_t block = 65536, size = 3 * block + 17;
    char *bytes = malloc(size);
    assert(bytes);
    memset(bytes, 'a', size);
    test_write_file(path, bytes, size);
    uint64_t inode = file_inode(path);

    /* An unchanged save must not touch an existing file's mtime. */
    const struct timespec old[2] = {{1000000000, 0}, {1000000000, 0}};
    assert(test_set_times(path, old) == 0);
    struct editor_file_state before, after;
    assert(editor_file_state_get(path, &before));
    assert(editor_file_save(path, bytes, size, &after));
    assert(editor_file_state_equal(&before, &after));

    /* External edit in an otherwise unchanged block, even with identical
     * size and timestamps. Compare the actual contents of the opened file. */
    int fd = open(path, O_WRONLY);
    assert(fd >= 0 && pwrite(fd, "x", 1, 2 * block + 7) == 1);
    assert(close(fd) == 0);
    assert(test_set_times(path, old) == 0);
    bytes[block - 1] = 'b';
    bytes[block] = 'c';
    bytes[size - 1] = 'd';
    assert(editor_file_save(path, bytes, size, &after));
    check_contents(path, bytes, size);
    assert(editor_file_save(path, bytes, block + 1, &after));
    check_contents(path, bytes, block + 1);
    assert(editor_file_save(path, bytes, size, &after));
    check_contents(path, bytes, size);
    assert(editor_file_save(path, "", 0, &after));
    check_contents(path, "", 0);
    assert(file_inode(path) == inode);
    free(bytes);
    unlink(path);
}

#ifndef _WIN32
static void test_write_only_save(const char *directory)
{
    char path[PATH_MAX];
    test_path_join(path, sizeof(path), directory, "write-only.txt");
    test_write_string(path, "old contents");
    assert(chmod(path, 0200) == 0);
    assert(editor_file_save(path, "new", 3, NULL));
    assert(file_mode(path) == 0200);
    assert(chmod(path, 0600) == 0);
    check_contents(path, "new", 3);
    unlink(path);
}
#endif

static void test_mode_and_inode(const char *directory)
{
    char path[PATH_MAX];
    test_path_join(path, sizeof(path), directory, "mode.txt");
    test_write_file(path, "old", 3);
#ifndef _WIN32
    assert(chmod(path, 0640) == 0);
#endif
    struct stat before;
    assert(stat(path, &before) == 0);

    struct editor_file_state state;
    assert(editor_file_save(path, "new text", 8, &state));
#ifndef _WIN32
    assert(file_mode(path) == 0640);
#endif
    /* A save keeps the inode, so hard links and metadata stay. */
    assert(file_inode(path) == before.st_ino);
    struct stat after;
    assert(stat(path, &after) == 0);
#ifndef _WIN32
    assert(after.st_uid == before.st_uid);
#endif
    assert(editor_file_check(&state, path) == EDITOR_FILE_UNCHANGED);

    size_t length = 0;
    char *read = editor_file_read(path, &length);
    assert(read);
    assert(length == 8);
    assert(memcmp(read, "new text", 8) == 0);
    free(read);
    /* No temporary file stays behind. */
    assert(directory_entries(directory) == 1);
    unlink(path);
}

/* A save through a symbolic link writes the target and keeps the link. */
static void test_symlink_save(const char *directory)
{
    char target[PATH_MAX];
    char link[PATH_MAX];
    test_path_join(target, sizeof(target), directory, "target.txt");
    test_path_join(link, sizeof(link), directory, "link.txt");
    test_write_file(target, "old", 3);
    int created = symlink("target.txt", link);
#ifdef _WIN32
    if (created && errno == EACCES) {
        puts("Creating symlinks requires Windows Developer Mode or the symlink privilege.");
        unlink(target);
        return;
    }
#endif
    assert(created == 0);

    struct editor_file_state state;
    assert(editor_file_save(link, "new", 3, &state));
    struct stat st;
    assert(lstat(link, &st) == 0);
    assert(S_ISLNK(st.st_mode));
    char resolved[PATH_MAX];
    ssize_t count = readlink(link, resolved, sizeof(resolved) - 1);
    assert(count > 0);
    resolved[count] = '\0';
    assert(strcmp(resolved, "target.txt") == 0);
    size_t length = 0;
    char *read = editor_file_read(target, &length);
    assert(read);
    assert(length == 3);
    assert(memcmp(read, "new", 3) == 0);
    free(read);
    unlink(link);
    unlink(target);
}

/* A save keeps every hard link to the inode. */
static void test_hard_link_save(const char *directory)
{
    char first[PATH_MAX];
    char second[PATH_MAX];
    test_path_join(first, sizeof(first), directory, "first.txt");
    test_path_join(second, sizeof(second), directory, "second.txt");
    test_write_file(first, "old", 3);
    assert(link(first, second) == 0);
    uint64_t inode = file_inode(first);

    struct editor_file_state state;
    assert(editor_file_save(first, "new text", 8, &state));
    assert(file_inode(first) == inode);
    assert(file_inode(second) == inode);
    size_t length = 0;
    char *read = editor_file_read(second, &length);
    assert(read);
    assert(length == 8);
    assert(memcmp(read, "new text", 8) == 0);
    free(read);
    unlink(first);
    unlink(second);
}

/* A save keeps an extended attribute. */
static void test_xattr_save(const char *directory)
{
#ifdef __linux__
    char path[PATH_MAX];
    test_path_join(path, sizeof(path), directory, "xattr.txt");
    test_write_file(path, "old", 3);
    assert(setxattr(path, "user.editor", "keep", 4, 0) == 0);
    struct editor_file_state state;
    assert(editor_file_save(path, "new", 3, &state));
    char value[8] = {0};
    ssize_t got = getxattr(path, "user.editor", value, sizeof(value));
    assert(got == 4);
    assert(memcmp(value, "keep", 4) == 0);
    unlink(path);
#else
    (void)directory;
#endif
}

#ifndef _WIN32
static void test_new_file_mode(const char *directory)
{
    char path[PATH_MAX];
    test_path_join(path, sizeof(path), directory, "new.txt");
    mode_t mask = umask(0022);
    struct editor_file_state state;
    assert(editor_file_save(path, "x", 1, &state));
    umask(mask);
    assert(file_mode(path) == 0644);
    unlink(path);
}
#endif

static void test_missing_file(const char *directory)
{
    char path[PATH_MAX];
    test_path_join(path, sizeof(path), directory, "absent.txt");
    errno = 0;
    assert(editor_file_read(path, NULL) == NULL);
    assert(errno == ENOENT);

    struct editor_file_state state = {0};
    assert(editor_file_check(&state, path) == EDITOR_FILE_UNCHANGED);
    test_write_file(path, "x", 1);
    assert(editor_file_check(&state, path) == EDITOR_FILE_CHANGED);

    struct editor_file_state present;
    assert(editor_file_state_get(path, &present));
    unlink(path);
    assert(editor_file_check(&present, path) == EDITOR_FILE_MISSING);

    char missing[PATH_MAX];
    test_path_join(missing, sizeof(missing), directory, "no/such/dir/file");
    assert(!editor_file_save(missing, "x", 1, NULL));

    /* A directory must not preserve a stale errno from before the call. */
    errno = ENOENT;
    assert(!editor_file_state_get(directory, &present));
    assert(errno == EINVAL);
    errno = ENOENT;
    assert(editor_file_read_limited(directory, 1024, NULL, NULL) == NULL);
    assert(errno == EINVAL);
    errno = ENOENT;
    assert(!editor_file_save_checked(directory, "x", 1, NULL, NULL));
    assert(errno == EISDIR);
    assert(!editor_file_state_equal(NULL, &present));
    assert(!editor_file_state_equal(&present, NULL));

    /* Checked saves reject both unexpected creation and missing targets. */
    test_path_join(path, sizeof(path), directory, "checked.txt");
    struct editor_file_state absent = {0};
    assert(editor_file_save_checked(path, "new", 3, &absent, &present));
    errno = 0;
    assert(!editor_file_save_checked(path, "bad", 3, &absent, NULL));
    assert(errno == ESTALE);
    unlink(path);
    errno = 0;
    assert(!editor_file_save_checked(path, "bad", 3, &present, NULL));
    assert(errno == ESTALE);
}

static void test_external_change(const char *directory)
{
    char path[PATH_MAX];
    test_path_join(path, sizeof(path), directory, "external.txt");
    struct editor_file_state state;
    assert(editor_file_save(path, "first", 5, &state));
    assert(editor_file_check(&state, path) == EDITOR_FILE_UNCHANGED);

    test_write_file(path, "second", 6);
    assert(editor_file_check(&state, path) == EDITOR_FILE_CHANGED);

    assert(editor_file_save(path, "third", 5, &state));
    assert(editor_file_check(&state, path) == EDITOR_FILE_UNCHANGED);
    /* A same-size change with a later timestamp is a change too. */
    test_write_file(path, "other", 5);
    struct timespec times[2] = {
        { .tv_sec = state.mtime_ns / 1000000000 + 5, .tv_nsec = 0 },
        { .tv_sec = state.mtime_ns / 1000000000 + 5, .tv_nsec = 0 },
    };
    assert(test_set_times(path, times) == 0);
    assert(editor_file_check(&state, path) == EDITOR_FILE_CHANGED);
    unlink(path);
}

static void test_review_stamp(const char *directory)
{
    char path[PATH_MAX];
    test_path_join(path, sizeof(path), directory, "review.bin");
    static char data[65537];
    uint64_t previous = 0;
    for (int i = 0; i < 2; ++i) {
        data[sizeof(data) - 1] = (char)i;
        test_write_file(path, data, sizeof(data));
#ifdef _WIN32
        /* Reproduce a same-tick overwrite independently of machine speed. */
        int fd = open(path, O_WRONLY);
        FILE_BASIC_INFO times = {0};
        times.LastWriteTime.QuadPart = times.ChangeTime.QuadPart = INT64_C(132444736000000000);
        assert(fd >= 0 && SetFileInformationByHandle((HANDLE)_get_osfhandle(fd), FileBasicInfo,
                                                     &times, sizeof(times)));
        assert(close(fd) == 0);
#else
        const struct timespec times[2] = {{1600000000, 0}, {1600000000, 0}};
        assert(test_set_times(path, times) == 0);
#endif
        uint64_t stamp, repeat;
        assert(editor_file_entry_stamp(path, true, &stamp));
        assert(editor_file_entry_stamp(path, true, &repeat) && repeat == stamp);
        assert(!i || stamp != previous);
        previous = stamp;
    }
    assert(unlink(path) == 0);
    assert(!editor_file_entry_stamp(path, true, &previous) && errno == ENOENT);
}

static void test_hash(void)
{
    assert(editor_file_hash("", 0) == editor_file_hash(NULL, 0));
    assert(editor_file_hash("abc", 3) != editor_file_hash("abd", 3));
    assert(editor_file_hash("abc", 3) == editor_file_hash("abc", 3));
    assert(editor_file_hash("abc", 2) != editor_file_hash("abc", 3));
}

int main(void)
{
    char directory[PATH_MAX];
    test_temp_dir_create(directory, sizeof(directory), "editor-file");
    test_read_and_save(directory);
    test_incremental_save(directory);
#ifndef _WIN32
    test_write_only_save(directory);
#endif
    test_mode_and_inode(directory);
    test_symlink_save(directory);
    test_hard_link_save(directory);
    test_xattr_save(directory);
#ifndef _WIN32
    test_new_file_mode(directory);
#endif
    test_missing_file(directory);
    test_external_change(directory);
    test_review_stamp(directory);
    test_hash();
    test_temp_dir_remove(directory);
    printf("PASS: editor file tests\n");
    return 0;
}
