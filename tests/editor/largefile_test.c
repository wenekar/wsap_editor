#define _GNU_SOURCE
#ifdef NDEBUG
#undef NDEBUG
#endif

#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "platform/fd_io.h"
#include "editor/largefile.h"
#include "../test_support.h"

static char *make_directory(void)
{
    static char path[PATH_MAX];
    return test_temp_dir_create(path, sizeof(path), "editor-largefile");
}

/* A small file must not select large-file mode. The threshold is the contract,
 * not the actual size of the test file. */
static void test_threshold(const char *directory)
{
    char path[PATH_MAX];
    test_path_join(path, sizeof(path), directory, "small.txt");
    test_write_file(path, "one\ntwo\n", 8);
    struct editor_largefile *file = editor_largefile_open(path);
    assert(file);
    assert(editor_largefile_size(file) == 8);
    assert(!editor_largefile_mode(file));
    assert(!editor_largefile_exceeds(file, EDITOR_LARGEFILE_THRESHOLD));
    assert(editor_largefile_exceeds(file, 7));
    /* An 8-byte file exceeds a threshold of 8 only when it is larger. */
    assert(!editor_largefile_exceeds(file, 8));
    editor_largefile_close(file);
}

/* A file above the threshold opens without a line index. `editor_largefile_mode`
 * is the flag that turns off word wrap and the parse work. */
static void test_large_file_mode(const char *directory)
{
    char path[PATH_MAX];
    test_path_join(path, sizeof(path), directory, "large.txt");
    uint64_t size = EDITOR_LARGEFILE_THRESHOLD + 1;
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    assert(fd >= 0);
    char block[4096];
    memset(block, 'a', sizeof(block));
    block[sizeof(block) - 1] = '\n';
    uint64_t done = 0;
    while (done < size) {
        uint64_t take = size - done < sizeof(block) ? size - done : sizeof(block);
        assert(wsap_fd_write_all(fd, block, (size_t)take));
        done += take;
    }
    assert(close(fd) == 0);

    struct editor_largefile *file = editor_largefile_open(path);
    assert(file);
    assert(editor_largefile_size(file) == size);
    assert(editor_largefile_mode(file));
    assert(editor_largefile_bytes(file) != NULL);
    /* The mapping holds the same bytes as the file. */
    assert(editor_largefile_bytes(file)[0] == 'a');
    assert(editor_largefile_count_lines(file, 0, size) == 12801);

    /* A locate uses no index. It scans to the line boundaries only. */
    struct editor_largefile_line line;
    assert(editor_largefile_locate(file, size - 1, &line));
    assert(line.start == size - 1);
    assert(line.length == 1);
    /* Truncation must succeed and leave the open snapshot readable. */
    assert(truncate(path, 1) == 0);
    struct stat current;
    assert(stat(path, &current) == 0 && current.st_size == 1);
    assert(editor_largefile_bytes(file)[size - 1] == 'a');
    editor_largefile_close(file);
    assert(unlink(path) == 0);
}

/* A NUL byte marks a binary file. */
static void test_binary_nul(const char *directory)
{
    char path[PATH_MAX];
    test_path_join(path, sizeof(path), directory, "nul.bin");
    const char bytes[] = "ELF\0\1\2";
    test_write_file(path, bytes, sizeof(bytes) - 1);
    struct editor_largefile *file = editor_largefile_open(path);
    assert(file);
    assert(editor_largefile_binary(file, 0));
    editor_largefile_close(file);
}

/* A byte that is not valid UTF-8 marks a binary file. */
static void test_binary_invalid_utf8(const char *directory)
{
    char path[PATH_MAX];
    test_path_join(path, sizeof(path), directory, "broken.bin");
    const char bytes[] = "text\xFFmore";
    test_write_file(path, bytes, sizeof(bytes) - 1);
    struct editor_largefile *file = editor_largefile_open(path);
    assert(file);
    assert(editor_largefile_binary(file, 0));
    editor_largefile_close(file);
}

static void test_text_is_not_binary(const char *directory)
{
    char path[PATH_MAX];
    test_path_join(path, sizeof(path), directory, "text.txt");
    const char bytes[] = "caf\xC3\xA9\n";
    test_write_file(path, bytes, sizeof(bytes) - 1);
    struct editor_largefile *file = editor_largefile_open(path);
    assert(file);
    assert(!editor_largefile_binary(file, 0));
    editor_largefile_close(file);
}

/* One line of 1000 bytes shows in three slices of 400 bytes. */
static void test_slice_long_line(const char *directory)
{
    char path[PATH_MAX];
    test_path_join(path, sizeof(path), directory, "longline.txt");
    char *bytes = malloc(1001);
    assert(bytes);
    memset(bytes, 'x', 1000);
    bytes[1000] = '\n';
    test_write_file(path, bytes, 1001);
    free(bytes);

    struct editor_largefile *file = editor_largefile_open(path);
    assert(file);
    struct editor_largefile_line line;
    assert(editor_largefile_locate(file, 0, &line));
    assert(line.start == 0);
    assert(line.length == 1000);

    struct editor_largefile_line slices[3];
    size_t count = 0;
    uint64_t next = editor_largefile_slice_line(file, &line, 0, 400, slices, 3, &count);
    assert(count == 3);
    assert(slices[0].start == 0 && slices[0].length == 400);
    assert(slices[1].start == 400 && slices[1].length == 400);
    assert(slices[2].start == 800 && slices[2].length == 200);
    assert(next == 1000);

    /* A later window starts at the requested byte column. */
    next = editor_largefile_slice_line(file, &line, 500, 400, slices, 3, &count);
    assert(count == 2);
    assert(slices[0].start == 500 && slices[0].length == 400);
    assert(slices[1].start == 900 && slices[1].length == 100);
    assert(next == 1000);

    /* A column past the line gives an empty window. */
    next = editor_largefile_slice_line(file, &line, 2000, 400, slices, 3, &count);
    assert(count == 0);
    assert(next == 1000);

    /* Nonzero line start still returns a byte column, not a file offset. */
    struct editor_largefile_line offset_line = {.start = 100, .length = 900};
    next = editor_largefile_slice_line(file, &offset_line, 0, 400, slices, 1, &count);
    assert(count == 1 && slices[0].start == 100 && slices[0].length == 400);
    assert(next == 400);
    assert(editor_largefile_slice_line(file, &offset_line, 0, 0, slices, 1, &count) == 0);
    assert(count == 0);
    assert(editor_largefile_slice_line(file, &offset_line, 100, 400, NULL, 0, &count) == 900);
    assert(count == 0);
    editor_largefile_close(file);
}

static void test_open_errors(const char *directory)
{
    assert(editor_largefile_open(NULL) == NULL);
    editor_largefile_close(NULL);
    assert(editor_largefile_size(NULL) == 0);
    assert(!editor_largefile_binary(NULL, 0));
    assert(strcmp(editor_largefile_bytes(NULL), "") == 0);
    errno = ENOENT;
    assert(editor_largefile_open(directory) == NULL);
    assert(errno == EINVAL);
}

/* A CRLF pair is one line break. */
static void test_crlf_lines(const char *directory)
{
    char path[PATH_MAX];
    test_path_join(path, sizeof(path), directory, "crlf.txt");
    const char bytes[] = "a\r\nb\r\nc";
    test_write_file(path, bytes, sizeof(bytes) - 1);
    struct editor_largefile *file = editor_largefile_open(path);
    assert(file);
    assert(editor_largefile_count_lines(file, 0, sizeof(bytes) - 1) == 3);
    struct editor_largefile_line line;
    assert(editor_largefile_locate(file, 0, &line));
    assert(line.length == 1);
    assert(editor_largefile_locate(file, 3, &line));
    assert(line.start == 3 && line.length == 1);
    assert(!editor_largefile_locate(file, sizeof(bytes) - 1, &line));
    editor_largefile_close(file);
}

static void test_empty_file(const char *directory)
{
    char path[PATH_MAX];
    test_path_join(path, sizeof(path), directory, "empty.txt");
    test_write_file(path, "", 0);
    struct editor_largefile *file = editor_largefile_open(path);
    assert(file);
    assert(editor_largefile_size(file) == 0);
    assert(!editor_largefile_binary(file, 0));
    assert(strcmp(editor_largefile_bytes(file), "") == 0);
    editor_largefile_close(file);
}

static void test_split_codepoint(const char *directory)
{
    char path[PATH_MAX];
    test_path_join(path, sizeof(path), directory, "utf8.txt");
    test_write_string(path, "0123\xe2\x82\xac");
    struct editor_largefile *file = editor_largefile_open(path);
    assert(file && !editor_largefile_binary(file, 5));
    assert(!editor_largefile_binary(file, 6));
    editor_largefile_close(file);
    test_write_string(path, "0123\xe2");
    file = editor_largefile_open(path);
    assert(file && editor_largefile_binary(file, 5));
    editor_largefile_close(file);
}

int main(void)
{
    char *directory = make_directory();
    test_threshold(directory);
    test_large_file_mode(directory);
    test_binary_nul(directory);
    test_binary_invalid_utf8(directory);
    test_text_is_not_binary(directory);
    test_slice_long_line(directory);
    test_crlf_lines(directory);
    test_empty_file(directory);
    test_split_codepoint(directory);
    test_open_errors(directory);
    test_temp_dir_remove(directory);
    printf("editor largefile tests passed\n");
    return 0;
}
