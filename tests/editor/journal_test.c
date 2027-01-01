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

#include "editor/file.h"
#include "editor/journal.h"
#include "editor/text.h"
#include "../test_support.h"

static void expect_text(const struct editor_recovery *recovery, const char *expected)
{
    size_t length = strlen(expected);
    assert(recovery->length == length);
    assert(memcmp(recovery->text, expected, length) == 0);
    assert(recovery->text[length] == '\0');
}

static void test_untitled(const char *directory)
{
    char path[PATH_MAX];
    test_path_join(path, sizeof(path), directory, "untitled.journal");
    struct editor_session session = { .base_hash = editor_file_hash("", 0) };
    struct editor_journal *journal = editor_journal_create(path, &session);
    assert(journal);
    assert(editor_journal_edit(journal, 0, 0, "hello", 5));
    assert(editor_journal_edit(journal, 5, 0, " world", 6));
    assert(editor_journal_cursor(journal, 11, 3));
    assert(editor_journal_sync(journal));
    editor_journal_destroy(journal, false);

    struct editor_recovery recovery = {0};
    assert(editor_journal_replay(path, &recovery) == EDITOR_JOURNAL_OK);
    assert(recovery.path == NULL);
    expect_text(&recovery, "hello world");
    assert(recovery.caret == 11 && recovery.anchor == 3);
    assert(recovery.edits == 2);
    assert(!recovery.truncated);
    assert(!recovery.base.present);
    editor_recovery_destroy(&recovery);
    unlink(path);
}

static void test_base_file(const char *directory)
{
    char file[PATH_MAX];
    char journal_path[PATH_MAX];
    test_path_join(file, sizeof(file), directory, "base.txt");
    test_path_join(journal_path, sizeof(journal_path), directory, "base.journal");
    test_write_file(file, "one\ntwo\n", 8);

    struct editor_session session = { .path = file };
    assert(editor_file_state_get(file, &session.base));
    session.base_hash = editor_file_hash("one\ntwo\n", 8);
    struct editor_journal *journal = editor_journal_create(journal_path, &session);
    assert(journal);
    assert(editor_journal_edit(journal, 0, 0, "> ", 2));
    assert(editor_journal_edit(journal, 9, 1, "", 0));
    editor_journal_destroy(journal, false);

    struct editor_recovery recovery = {0};
    assert(editor_journal_replay(journal_path, &recovery) == EDITOR_JOURNAL_OK);
    assert(recovery.path && strcmp(recovery.path, file) == 0);
    expect_text(&recovery, "> one\ntwo");
    assert(recovery.base.present);
    assert(recovery.edits == 2);
    assert(!recovery.truncated);
    editor_recovery_destroy(&recovery);
    unlink(journal_path);
    unlink(file);
}

static void test_crash_replay(const char *directory)
{
    char file[PATH_MAX];
    char journal_path[PATH_MAX];
    test_path_join(file, sizeof(file), directory, "crash.txt");
    test_path_join(journal_path, sizeof(journal_path), directory, "crash.journal");
    test_write_file(file, "base\n", 5);

    struct editor_session session = { .path = file };
    assert(editor_file_state_get(file, &session.base));
    session.base_hash = editor_file_hash("base\n", 5);
    struct editor_journal *journal = editor_journal_create(journal_path, &session);
    assert(journal);
    assert(editor_journal_edit(journal, 0, 0, "abc", 3));
    struct stat st;
    assert(stat(journal_path, &st) == 0);
    int64_t after_first = st.st_size;
    assert(editor_journal_edit(journal, 3, 0, "def", 3));
    /* A crash closes the descriptor and keeps the records. */
    editor_journal_destroy(journal, false);

    struct editor_recovery recovery = {0};
    assert(editor_journal_replay(journal_path, &recovery) == EDITOR_JOURNAL_OK);
    expect_text(&recovery, "abcdefbase\n");
    assert(recovery.edits == 2);
    editor_recovery_destroy(&recovery);

    /* A write that a crash stopped part way gives the records before it. */
    assert(truncate(journal_path, after_first + 1) == 0);
    memset(&recovery, 0, sizeof(recovery));
    assert(editor_journal_replay(journal_path, &recovery) == EDITOR_JOURNAL_OK);
    expect_text(&recovery, "abcbase\n");
    assert(recovery.edits == 1);
    assert(recovery.truncated);
    editor_recovery_destroy(&recovery);
    unlink(journal_path);
    unlink(file);
}

static void test_base_changed(const char *directory)
{
    char file[PATH_MAX];
    char journal_path[PATH_MAX];
    test_path_join(file, sizeof(file), directory, "changed.txt");
    test_path_join(journal_path, sizeof(journal_path), directory, "changed.journal");
    test_write_file(file, "one", 3);

    struct editor_session session = { .path = file };
    assert(editor_file_state_get(file, &session.base));
    session.base_hash = editor_file_hash("one", 3);
    struct editor_journal *journal = editor_journal_create(journal_path, &session);
    assert(journal);
    assert(editor_journal_edit(journal, 0, 0, "x", 1));
    assert(editor_journal_cursor(journal, 4, 4));
    editor_journal_destroy(journal, false);

    test_write_file(file, "two", 3);
    struct editor_recovery recovery = {0};
    assert(editor_journal_replay(journal_path, &recovery) == EDITOR_JOURNAL_BASE_CHANGED);
    assert(recovery.path && strcmp(recovery.path, file) == 0);
    assert(recovery.caret == 4 && recovery.anchor == 4);
    assert(recovery.text == NULL);
    editor_recovery_destroy(&recovery);

    unlink(file);
    memset(&recovery, 0, sizeof(recovery));
    assert(editor_journal_replay(journal_path, &recovery) == EDITOR_JOURNAL_BASE_MISSING);
    assert(recovery.path && strcmp(recovery.path, file) == 0);
    editor_recovery_destroy(&recovery);
    unlink(journal_path);
}

static void test_none(const char *directory)
{
    char path[PATH_MAX];
    test_path_join(path, sizeof(path), directory, "absent.journal");
    struct editor_recovery recovery = {0};
    assert(editor_journal_replay(path, &recovery) == EDITOR_JOURNAL_NONE);
    assert(recovery.text == NULL);

    test_write_file(path, "", 0);
    assert(editor_journal_replay(path, &recovery) == EDITOR_JOURNAL_NONE);
    test_write_file(path, "not a journal", 13);
    assert(editor_journal_replay(path, &recovery) == EDITOR_JOURNAL_NONE);
    editor_recovery_destroy(&recovery);
    unlink(path);
}

static void test_commit(const char *directory)
{
    char path[PATH_MAX];
    test_path_join(path, sizeof(path), directory, "commit.journal");
    struct editor_session session = { .base_hash = editor_file_hash("", 0) };
    struct editor_journal *journal = editor_journal_create(path, &session);
    assert(journal);
    assert(editor_journal_edit(journal, 0, 0, "x", 1));
    editor_journal_destroy(journal, true);
    assert(access(path, F_OK) != 0);
    struct editor_recovery recovery = {0};
    assert(editor_journal_replay(path, &recovery) == EDITOR_JOURNAL_NONE);
    editor_recovery_destroy(&recovery);
}

static void test_corrupt_and_invalid(const char *directory)
{
    char path[PATH_MAX];
    test_path_join(path, sizeof(path), directory, "corrupt.journal");
    struct editor_session session = { .base_hash = editor_file_hash("", 0) };
    assert(!editor_journal_create(NULL, &session));
    assert(!editor_journal_create(path, NULL));
    struct editor_journal *journal = editor_journal_create(path, &session);
    assert(journal);
    assert(!editor_journal_edit(journal, 0, 0, NULL, 1));
    assert(editor_journal_edit(journal, 0, 0, "abc", 3));
    editor_journal_destroy(journal, false);

    /* Corrupting the final byte invalidates the CRC and flags truncation. */
    size_t len = 0;
    char *bytes = editor_file_read(path, &len);
    assert(bytes && len > 0);
    bytes[len - 1] ^= 0x55;
    test_write_file(path, bytes, len);
    free(bytes);
    struct editor_recovery recovery = {0};
    assert(editor_journal_replay(path, &recovery) == EDITOR_JOURNAL_OK);
    assert(recovery.truncated && recovery.edits == 0);
    editor_recovery_destroy(&recovery);

    /* An out-of-range edit stops replay cleanly as truncated. */
    journal = editor_journal_create(path, &session);
    assert(journal);
    assert(editor_journal_edit(journal, 100, 0, "x", 1));
    editor_journal_destroy(journal, false);
    assert(editor_journal_replay(path, &recovery) == EDITOR_JOURNAL_OK);
    assert(recovery.truncated && recovery.edits == 0);
    editor_recovery_destroy(&recovery);
    unlink(path);
}

static void test_delta_draft(const char *directory)
{
    char file[PATH_MAX], pattern[PATH_MAX], sidecar[PATH_MAX];
    test_path_join(file, sizeof(file), directory, "large.txt");
    test_path_join(pattern, sizeof(pattern), directory, "draft-XXXXXX");
    const size_t length = 1024 * 1024;
    char *source = malloc(length);
    assert(source);
    memset(source, 'a', length);
    test_write_file(file, source, length);
    struct editor_session session = { .path = file };
    assert(editor_file_state_get(file, &session.base));
    struct editor_text *text = editor_text_create();
    assert(text && editor_text_take(text, source, length));
    assert(editor_text_replace(text, 43, 2, "word", 4));
    struct editor_journal *draft = editor_journal_delta_draft(
        pattern, &session, text, (struct editor_encoding_info){0}, true);
    assert(draft && !editor_journal_backup_failed(draft));
    assert(editor_journal_edit(draft, 0, 0, ">", 1));
    /* The background reader can finish after a reload or tab destruction. */
    assert(editor_text_set(text, "reloaded", 8));
    editor_text_destroy(text);
    editor_journal_destroy(draft, false);
    struct editor_file_state st;
    assert(editor_file_state_get(pattern, &st) && st.size < 1024);
    draft = editor_journal_claim(pattern);
    assert(draft);
    int n = snprintf(sidecar, sizeof(sidecar), "%s.base", pattern);
    assert(n > 0 && (size_t)n < sizeof(sidecar));
    size_t size = 0;
    char *backup = editor_file_read(sidecar, &size);
    assert(backup && size == length + 8);
    struct editor_recovery r = {0};
    for (int complete = 0; complete < 2; ++complete) {
        test_write_file(sidecar, backup, complete ? size : 1024);
        assert(editor_journal_replay(pattern, &r) == EDITOR_JOURNAL_OK);
        assert(r.checkpoint && !r.detached && !r.truncated && r.edits == 2);
        assert(r.length == length + 3 && r.text[0] == '>' && !memcmp(r.text + 44, "word", 4));
        assert(r.text[r.length - 1] == 'a' && r.base_text_hash == editor_file_hash(backup, length));
        editor_recovery_destroy(&r);
    }

    test_write_string(file, "new disk contents");
    assert(editor_journal_replay(pattern, &r) == EDITOR_JOURNAL_OK);
    assert(r.detached && r.length == length + 3 && r.text[0] == '>');
    editor_recovery_destroy(&r);
    backup[0] ^= 1;
    test_write_file(sidecar, backup, size);
    free(backup);
    assert(editor_journal_replay(pattern, &r) == EDITOR_JOURNAL_BASE_CHANGED);
    assert(!r.text);
    editor_recovery_destroy(&r);
    editor_journal_destroy(draft, true);
    assert(access(sidecar, F_OK) != 0 && access(pattern, F_OK) != 0);
    unlink(file);
}

static void test_draft(const char *directory)
{
    char file[PATH_MAX], pattern[PATH_MAX];
    test_path_join(file, sizeof(file), directory, "resume.txt");
    test_path_join(pattern, sizeof(pattern), directory, "draft-XXXXXX");
    test_write_string(file, "base");
    struct editor_session session = { .path = file, .base_hash = editor_file_hash("base", 4) };
    assert(editor_file_state_get(file, &session.base));
    struct editor_encoding_info encoding = { .encoding = EDITOR_ENCODING_UTF8 };
    char first[4096];
    memset(first, 'F', sizeof(first));
    struct editor_journal *draft = editor_journal_draft(pattern, &session, first, sizeof(first), encoding);
    assert(draft && !editor_journal_claim(pattern));
#ifndef _WIN32
    struct stat st;
    assert(stat(pattern, &st) == 0 && !(st.st_mode & 0077));
#endif
    assert(editor_journal_edit(draft, 0, sizeof(first), "edited", 6));
    assert(editor_journal_cursor(draft, 2, 5));
    encoding.encoding = EDITOR_ENCODING_UTF16_LE;
    encoding.bom = true;
    assert(editor_journal_encoding(draft, encoding));
    editor_journal_destroy(draft, false);
    draft = editor_journal_claim(pattern);
    assert(draft && !editor_journal_claim(pattern));
    struct editor_recovery r = {0};
    assert(editor_journal_replay(pattern, &r) == EDITOR_JOURNAL_OK);
    assert(r.checkpoint && !r.detached && !r.truncated && r.edits == 1);
    assert(r.saved_encoding.encoding == EDITOR_ENCODING_UTF8);
    assert(r.encoding.encoding == EDITOR_ENCODING_UTF16_LE && r.encoding.bom);
    expect_text(&r, "edited");
    editor_recovery_destroy(&r);

    test_write_string(file, "disk");
    size_t length;
    char *data = editor_file_read(pattern, &length);
    assert(data && length > sizeof(first));
    test_write_file(pattern, data, length - 1);
    assert(editor_journal_replay(pattern, &r) == EDITOR_JOURNAL_OK);
    assert(r.detached && r.truncated && r.caret == 2 && r.anchor == 5);
    assert(r.encoding.encoding == EDITOR_ENCODING_UTF8 && !r.encoding.bom);
    expect_text(&r, "edited");
    editor_recovery_destroy(&r);

    /* A partial checkpoint cannot be recovered as an empty buffer. */
    test_write_file(pattern, data, length / 2);
    free(data);
    assert(editor_journal_replay(pattern, &r) == EDITOR_JOURNAL_NONE);
    assert(!r.text);
    editor_recovery_destroy(&r);
    editor_journal_destroy(draft, true);
    assert(access(pattern, F_OK) != 0 && !editor_journal_claim(pattern));
    unlink(file);
}

int main(void)
{
    char directory[PATH_MAX];
    test_temp_dir_create(directory, sizeof(directory), "editor-journal");
    test_delta_draft(directory);
    test_draft(directory);
    test_untitled(directory);
    test_base_file(directory);
    test_crash_replay(directory);
    test_base_changed(directory);
    test_none(directory);
    test_commit(directory);
    test_corrupt_and_invalid(directory);
    test_temp_dir_remove(directory);
    printf("PASS: editor journal tests\n");
    return 0;
}
