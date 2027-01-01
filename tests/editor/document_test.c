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
#include <time.h>
#include <unistd.h>

#include "editor/document.h"
#include "editor/file.h"
#include "../test_support.h"

static void expect_file(const char *path, const char *expected)
{
    size_t length = 0;
    char *bytes = editor_file_read(path, &length);
    assert(bytes);
    assert(length == strlen(expected));
    assert(memcmp(bytes, expected, length) == 0);
    free(bytes);
}

/* Compares the file bytes with a range, so a NUL byte is no problem. */
static void expect_file_bytes(const char *path, const char *expected,
                              size_t expected_length)
{
    size_t length = 0;
    char *bytes = editor_file_read(path, &length);
    assert(bytes);
    assert(length == expected_length);
    assert(memcmp(bytes, expected, length) == 0);
    free(bytes);
}

static void expect_document(const struct editor_document *document,
                            const char *expected)
{
    const struct editor_text *text = editor_document_text(document);
    size_t length = strlen(expected);
    assert(editor_text_length(text) == length);
    char *copy = malloc(length + 1);
    assert(copy);
    assert(editor_text_copy(text, 0, length, copy) == length);
    assert(memcmp(copy, expected, length) == 0);
    free(copy);
}

static void test_snapshot(void)
{
    assert(!editor_document_create_snapshot(NULL, 1));
    struct editor_document *doc = editor_document_create_snapshot(NULL, 0);
    assert(doc && !editor_document_modified(doc));
    expect_document(doc, "");
    editor_document_destroy(doc);

    char content[] = "commit details\n+hello\n";
    doc = editor_document_create_snapshot(content, strlen(content));
    content[0] = 'X';
    assert(doc && !editor_document_path(doc));
    expect_document(doc, "commit details\n+hello\n");
    assert(!editor_document_modified(doc));
    assert(!editor_document_can_undo(doc) && !editor_document_can_redo(doc));
    assert(editor_document_insert(doc, 0, "a", 1));
    assert(editor_document_modified(doc));
    assert(editor_document_undo(doc, NULL));
    assert(!editor_document_modified(doc));
    expect_document(doc, "commit details\n+hello\n");
    editor_document_destroy(doc);
}

static void test_save_and_reload(const char *directory)
{
    char path[PATH_MAX];
    test_path_join(path, sizeof(path), directory, "save.txt");
    struct editor_document *document = editor_document_create();
    assert(document);
    assert(editor_document_open(document, path));
    assert(editor_document_path(document));
    assert(strcmp(editor_document_path(document), path) == 0);
    assert(!editor_document_modified(document));
    assert(!editor_document_disk_changed(document));

    assert(editor_document_insert(document, 0, "one\ntwo\n", 8));
    assert(editor_document_modified(document));
    assert(editor_document_save(document));
    assert(!editor_document_modified(document));
    assert(!editor_document_disk_changed(document));
    expect_file(path, "one\ntwo\n");
    editor_document_destroy(document);

    document = editor_document_create();
    assert(editor_document_open(document, path));
    expect_document(document, "one\ntwo\n");
    assert(editor_text_line_count(editor_document_text(document)) == 3);
    assert(!editor_document_modified(document));
    assert(editor_document_reload(document));
    expect_document(document, "one\ntwo\n");
    editor_document_destroy(document);
    unlink(path);
}

static void test_crlf_round_trip(const char *directory)
{
    char path[PATH_MAX];
    test_path_join(path, sizeof(path), directory, "crlf.txt");
    test_write_file(path, "a\r\nb\r\n", 6);
    struct editor_document *document = editor_document_create();
    assert(document);
    assert(editor_document_open(document, path));
    const struct editor_text *text = editor_document_text(document);
    assert(editor_text_line_ending(text) == EDITOR_LINE_CRLF);
    assert(editor_text_crlf_count(text) == 2);
    assert(editor_text_line_count(text) == 3);
    assert(editor_document_save(document));
    expect_file(path, "a\r\nb\r\n");

    assert(editor_document_insert(document, 6, "x\n", 2));
    assert(editor_document_save(document));
    expect_file(path, "a\r\nb\r\nx\n");
    assert(editor_document_insert(document, 0, "\r\n", 2));
    assert(editor_document_save(document));
    expect_file(path, "\r\na\r\nb\r\nx\n");
    editor_document_destroy(document);
    unlink(path);
}

static void test_undo_groups(const char *directory)
{
    char path[PATH_MAX];
    test_path_join(path, sizeof(path), directory, "undo.txt");
    struct editor_document *document = editor_document_create();
    assert(document);
    assert(editor_document_open(document, path));
    assert(editor_document_insert(document, 0, "a", 1));
    assert(editor_document_insert(document, 1, "b", 1));
    assert(editor_document_insert(document, 2, "c", 1));
    expect_document(document, "abc");
    assert(editor_document_undo(document, NULL));
    expect_document(document, "");
    assert(editor_document_redo(document, NULL));
    expect_document(document, "abc");

    editor_document_break_undo(document);
    assert(editor_document_insert(document, 3, "d", 1));
    editor_document_break_undo(document);
    assert(editor_document_insert(document, 4, "e", 1));
    expect_document(document, "abcde");
    assert(editor_document_undo(document, NULL));
    expect_document(document, "abcd");
    assert(editor_document_undo(document, NULL));
    expect_document(document, "abc");
    assert(editor_document_undo(document, NULL));
    expect_document(document, "");
    assert(!editor_document_undo(document, NULL));
    editor_document_destroy(document);
    unlink(path);
}

/* A save closes the undo group. The next edit is a new change, so the
 * document reports that its text differs from the file. */
static void test_save_breaks_undo_group(const char *directory)
{
    char path[PATH_MAX];
    test_path_join(path, sizeof(path), directory, "save-group.txt");
    struct editor_document *document = editor_document_create();
    assert(document);
    assert(editor_document_open(document, path));
    assert(editor_document_insert(document, 0, "a", 1));
    assert(editor_document_save(document));
    assert(!editor_document_modified(document));

    /* The typing run continues at the end of the saved group. */
    assert(editor_document_insert(document, 1, "b", 1));
    expect_document(document, "ab");
    assert(editor_document_modified(document));
    assert(editor_document_save(document));
    editor_document_destroy(document);

    document = editor_document_create();
    assert(document);
    assert(editor_document_open(document, path));
    expect_document(document, "ab");
    editor_document_destroy(document);
    unlink(path);
}

static void test_encoding_changes(const char *directory)
{
    char path[PATH_MAX];
    test_path_join(path, sizeof(path), directory, "encoding-dirty.txt");
    test_write_string(path, "\xef\xbb\xbf" "A");
    struct editor_document *doc = editor_document_create();
    assert(doc && editor_document_open(doc, path));
    const struct editor_encoding_info original = editor_document_encoding(doc);
    const struct editor_encoding_info plain = {EDITOR_ENCODING_UTF8, false};
    const struct editor_encoding_info utf16 = {EDITOR_ENCODING_UTF16_LE, true};
    assert(original.encoding == plain.encoding && original.bom);
    editor_document_set_encoding(doc, plain);
    assert(editor_document_modified(doc));
    editor_document_set_encoding(doc, original);
    assert(!editor_document_modified(doc));
    editor_document_set_encoding(doc, utf16);
    assert(editor_document_insert(doc, 1, "b", 1));
    assert(editor_document_undo(doc, NULL));
    assert(editor_document_modified(doc));
    assert(editor_document_save(doc));
    assert(!editor_document_modified(doc));
    expect_file_bytes(path, "\xff\xfe" "A\0", 4);
    editor_document_set_encoding(doc, plain);
    assert(editor_document_modified(doc));
    test_write_string(path, "newer");
    assert(!editor_document_save(doc) && errno == ESTALE);
    assert(editor_document_modified(doc));
    assert(editor_document_reload(doc));
    assert(!editor_document_modified(doc));
    editor_document_set_encoding(doc, utf16);
    assert(editor_document_open(doc, NULL) && !editor_document_modified(doc));
    editor_document_destroy(doc);
    unlink(path);
}

static void test_external_change(const char *directory)
{
    char path[PATH_MAX];
    test_path_join(path, sizeof(path), directory, "external.txt");
    test_write_file(path, "one", 3);
    struct editor_document *document = editor_document_create();
    assert(document);
    assert(editor_document_open(document, path));
    assert(!editor_document_disk_changed(document));

    test_write_file(path, "one two", 7);
    assert(editor_document_disk_changed(document));
    assert(editor_document_reload(document));
    expect_document(document, "one two");
    assert(!editor_document_disk_changed(document));

    struct timespec times[2] = {
        { .tv_sec = time(NULL) + 10, .tv_nsec = 0 },
        { .tv_sec = time(NULL) + 10, .tv_nsec = 0 },
    };
    test_write_file(path, "other!!", 7);
    assert(test_set_times(path, times) == 0);
    assert(editor_document_disk_changed(document));
    assert(!editor_document_save(document) && errno == ESTALE);
    expect_file(path, "other!!");
    assert(unlink(path) == 0);
    assert(!editor_document_reload(document));
    expect_document(document, "one two");
    assert(!editor_document_save(document) && errno == ESTALE);
    assert(access(path, F_OK) != 0);
    /* A replacement created after a Recreate prompt must survive. */
    struct editor_file_state missing = {0};
    test_write_file(path, "new", 3);
    assert(!editor_document_save_confirmed(document, &missing) && errno == ESTALE);
    expect_file(path, "new");
    assert(unlink(path) == 0);
    assert(editor_document_save_confirmed(document, &missing));
    expect_file(path, "one two");
    editor_document_destroy(document);
    unlink(path);
}

#ifndef _WIN32
static void test_permissions(const char *directory)
{
    char path[PATH_MAX];
    test_path_join(path, sizeof(path), directory, "mode.txt");
    test_write_file(path, "x", 1);
    assert(chmod(path, 0640) == 0);
    struct editor_document *document = editor_document_create();
    assert(document);
    assert(editor_document_open(document, path));
    assert(editor_document_insert(document, 0, "y", 1));
    assert(editor_document_save(document));
    struct stat st;
    assert(stat(path, &st) == 0);
    assert((st.st_mode & 07777) == 0640);
    editor_document_destroy(document);
    unlink(path);
}
#endif

static void test_journal_grouped_insertions(const char *directory)
{
    char path[PATH_MAX], journal[PATH_MAX];
    test_path_join(path, sizeof(path), directory, "pairs.txt");
    test_path_join(journal, sizeof(journal), directory, "pairs.journal");
    test_write_string(path, "aa bb\n");
    struct editor_document *doc = editor_document_create();
    assert(doc && editor_document_open(doc, path));
    assert(editor_document_journal_attach(doc, journal));
    uint64_t revision = editor_document_revision(doc);
    const struct editor_replacement edits[] = {
        {0, 0, "[", 1}, {2, 0, "]", 1}, {3, 0, "[", 1}, {5, 0, "]", 1},
    };
    assert(editor_document_replace_many(doc, edits, 4));
    assert(editor_document_revision(doc) == revision + 1);
    assert(editor_document_modified(doc) && editor_document_journal_ok(doc));
    expect_document(doc, "[aa] [bb]\n");
    const struct editor_replacement mixed[] = {{1, 2, "first", 5}, {6, 2, NULL, 0}};
    assert(editor_document_replace_many(doc, mixed, 2));
    assert(editor_document_revision(doc) == revision + 2 && editor_document_journal_ok(doc));
    expect_document(doc, "[first] []\n");
    editor_document_destroy(doc);
    expect_file(path, "aa bb\n");
    doc = editor_document_create();
    assert(editor_document_restore(doc, journal, NULL, NULL) == EDITOR_JOURNAL_OK);
    expect_document(doc, "[first] []\n");
    assert(editor_document_save(doc));
    expect_file(path, "[first] []\n");
    editor_document_destroy(doc);
    unlink(journal);
    unlink(path);
}

static void test_journal_restore(const char *directory)
{
    char path[PATH_MAX];
    char journal[PATH_MAX];
    test_path_join(path, sizeof(path), directory, "restore.txt");
    test_path_join(journal, sizeof(journal), directory, "restore.journal");
    test_write_file(path, "base\n", 5);

    struct editor_document *document = editor_document_create();
    assert(document);
    assert(editor_document_open(document, path));
    assert(editor_document_journal_attach(document, journal));
    assert(editor_document_journal_ok(document));
    assert(editor_document_insert(document, 0, "typed", 5));
    assert(editor_document_journal_cursor(document, 5, 2));
    expect_document(document, "typedbase\n");
    /* A crash keeps the journal and leaves the file alone. */
    editor_document_destroy(document);
    expect_file(path, "base\n");

    document = editor_document_create();
    uint64_t caret = 0;
    uint64_t anchor = 0;
    assert(editor_document_restore(document, journal, &caret, &anchor) ==
           EDITOR_JOURNAL_OK);
    assert(editor_document_path(document));
    assert(strcmp(editor_document_path(document), path) == 0);
    expect_document(document, "typedbase\n");
    assert(editor_document_modified(document));
    assert(caret == 5 && anchor == 2);
    assert(editor_document_save(document));
    expect_file(path, "typedbase\n");
    assert(!editor_document_modified(document));
    editor_document_destroy(document);
    assert(access(journal, F_OK) == 0);
    unlink(journal);
    unlink(path);
}

/* A delete keeps the journal on. A recovery after typing, a Backspace run,
 * a Delete run, and a range delete gives the live text. */
static void test_journal_restore_deletes(const char *directory)
{
    char path[PATH_MAX];
    char journal[PATH_MAX];
    test_path_join(path, sizeof(path), directory, "deletes.txt");
    test_path_join(journal, sizeof(journal), directory, "deletes.journal");
    test_write_file(path, "base\n", 5);

    struct editor_document *document = editor_document_create();
    assert(document);
    assert(editor_document_open(document, path));
    assert(editor_document_journal_attach(document, journal));
    assert(editor_document_insert(document, 0, "a", 1));
    assert(editor_document_insert(document, 1, "b", 1));
    assert(editor_document_insert(document, 2, "c", 1));
    assert(editor_document_insert(document, 3, "d", 1));
    expect_document(document, "abcdbase\n");
    /* A Backspace run at offset 4: d, then c. */
    assert(editor_document_delete(document, 3, 1));
    assert(editor_document_delete(document, 2, 1));
    /* A Delete run at offset 1: b, then a. */
    editor_document_break_undo(document);
    assert(editor_document_delete(document, 0, 1));
    assert(editor_document_delete(document, 0, 1));
    /* A range delete, as a cut of a selection does. */
    assert(editor_document_replace(document, 0, 2, NULL, 0));
    expect_document(document, "se\n");
    assert(editor_document_journal_ok(document));

    size_t live_length = 0;
    char *live = editor_text_dup(editor_document_text(document), &live_length);
    assert(live);
    editor_document_destroy(document);

    document = editor_document_create();
    assert(editor_document_restore(document, journal, NULL, NULL) ==
           EDITOR_JOURNAL_OK);
    const struct editor_text *text = editor_document_text(document);
    assert(editor_text_length(text) == live_length);
    char *restored = editor_text_dup(text, NULL);
    assert(restored);
    assert(memcmp(restored, live, live_length) == 0);
    free(restored);
    free(live);
    editor_document_destroy(document);
    expect_file(path, "base\n");
    unlink(journal);
    unlink(path);
}

/* A recovery decodes the base file as a load does. The recorded offsets are
 * document offsets, so a byte order mark must not move them. */
static void test_journal_restore_bom(const char *directory)
{
    char path[PATH_MAX];
    char journal[PATH_MAX];
    test_path_join(path, sizeof(path), directory, "bom.txt");
    test_path_join(journal, sizeof(journal), directory, "bom.journal");
    test_write_file(path, "\xEF\xBB\xBF" "abc\n", 7);

    struct editor_document *document = editor_document_create();
    assert(document);
    assert(editor_document_open(document, path));
    assert(editor_document_journal_attach(document, journal));
    /* The load removes the mark, so offset 0 is the first character. */
    assert(editor_document_insert(document, 0, "x", 1));
    expect_document(document, "xabc\n");
    editor_document_destroy(document);
    expect_file(path, "\xEF\xBB\xBF" "abc\n");

    document = editor_document_create();
    uint64_t caret = 0;
    uint64_t anchor = 0;
    assert(editor_document_restore(document, journal, &caret, &anchor) ==
           EDITOR_JOURNAL_OK);
    expect_document(document, "xabc\n");
    editor_document_destroy(document);
    unlink(journal);
    unlink(path);
}

/* A recovery rewrites no text, so the document is not modified. A byte order
 * mark changes the file bytes but not the text, so the mark must not show as
 * an edit. */
static void test_journal_restore_bom_clean(const char *directory)
{
    char path[PATH_MAX];
    char journal[PATH_MAX];
    test_path_join(path, sizeof(path), directory, "bom-clean.txt");
    test_path_join(journal, sizeof(journal), directory, "bom-clean.journal");
    test_write_file(path, "\xEF\xBB\xBF" "abc\n", 7);

    struct editor_document *document = editor_document_create();
    assert(document);
    assert(editor_document_open(document, path));
    assert(editor_document_journal_attach(document, journal));
    assert(!editor_document_modified(document));
    /* A crash keeps the journal and leaves the file alone. */
    editor_document_destroy(document);

    document = editor_document_create();
    uint64_t caret = 0;
    uint64_t anchor = 0;
    assert(editor_document_restore(document, journal, &caret, &anchor) ==
           EDITOR_JOURNAL_OK);
    expect_document(document, "abc\n");
    assert(!editor_document_modified(document));
    editor_document_destroy(document);
    unlink(journal);
    unlink(path);
}

/* A Latin-1 file becomes UTF-8 text. A record at a document offset must apply
 * to that text, not to the file bytes. */
static void test_journal_restore_latin1(const char *directory)
{
    char path[PATH_MAX];
    char journal[PATH_MAX];
    test_path_join(path, sizeof(path), directory, "latin1.txt");
    test_path_join(journal, sizeof(journal), directory, "latin1.journal");
    test_write_file(path, "caf\xE9\n", 5);

    struct editor_document *document = editor_document_create();
    assert(document);
    assert(editor_document_open(document, path));
    assert(editor_document_journal_attach(document, journal));
    assert(editor_document_insert(document, 5, "x", 1));
    expect_document(document, "caf\xC3\xA9x\n");
    editor_document_destroy(document);

    document = editor_document_create();
    uint64_t caret = 0;
    uint64_t anchor = 0;
    assert(editor_document_restore(document, journal, &caret, &anchor) ==
           EDITOR_JOURNAL_OK);
    expect_document(document, "caf\xC3\xA9x\n");
    editor_document_destroy(document);
    unlink(journal);
    unlink(path);
}

static void test_late_journal(const char *directory)
{
    char path[PATH_MAX], journal[PATH_MAX];
    test_path_join(path, sizeof(path), directory, "late.txt");
    test_path_join(journal, sizeof(journal), directory, "late.journal");
    test_write_file(path, "old\n", 4);
    struct editor_document *doc = editor_document_create();
    assert(doc && editor_document_open(doc, path));
    assert(editor_document_replace(doc, 0, 3, "new", 3));
    assert(editor_document_save(doc));
    assert(editor_document_undo(doc, NULL));
    expect_document(doc, "old\n");
    assert(editor_document_redo(doc, NULL));
    assert(editor_document_insert(doc, 3, "!", 1));

    /* The disk and the live buffer both differ from the last saved bytes. */
    test_write_file(path, "bad\n", 4);
    assert(editor_document_journal_attach(doc, journal));
    struct editor_recovery recovery = {0};
    assert(editor_journal_replay(journal, &recovery) == EDITOR_JOURNAL_BASE_CHANGED);
    editor_recovery_destroy(&recovery);
    test_write_file(path, "new\n", 4);
    assert(editor_journal_replay(journal, &recovery) == EDITOR_JOURNAL_OK);
    assert(recovery.length == 5 && !memcmp(recovery.text, "new!\n", 5));
    editor_recovery_destroy(&recovery);
    editor_document_journal_commit(doc);
    editor_document_destroy(doc);
    unlink(path);
}

static void test_save_utf8_boundaries(const char *directory)
{
    char path[PATH_MAX];
    test_path_join(path, sizeof(path), directory, "boundaries.txt");
    const char original[] = "\xC3\xA9 and \xC3\xA9";
    test_write_file(path, original, sizeof(original) - 1);
    struct editor_document *doc = editor_document_create();
    assert(doc && editor_document_open(doc, path));

    /* Deleting either half of a character leaves an invalid byte in the
     * unchanged prefix or suffix. Encoding replaces it on disk. */
    assert(editor_document_delete(doc, 0, 1));
    assert(editor_document_save(doc));
    expect_file(path, "\xEF\xBF\xBD and \xC3\xA9");
    assert(editor_document_undo(doc, NULL));
    assert(editor_document_save(doc));
    expect_file(path, original);
    assert(editor_document_delete(doc, sizeof(original) - 2, 1));
    assert(editor_document_save(doc));
    expect_file(path, "\xC3\xA9 and \xEF\xBF\xBD");
    assert(editor_document_insert(doc, sizeof(original) - 2, "\xA9", 1));
    assert(editor_document_replace(doc, 1, 1, "\xA8", 1));
    assert(editor_document_save(doc));
    expect_file(path, "\xC3\xA8 and \xC3\xA9");
    assert(editor_document_insert(doc, 4, "\xFF", 1));
    assert(editor_document_insert(doc, 0, "!", 1));
    assert(editor_document_save(doc));
    expect_file(path, "!\xC3\xA8 a\xEF\xBF\xBDnd \xC3\xA9");
    editor_document_destroy(doc);
    unlink(path);
}

static void test_journal_after_save(const char *directory)
{
    char path[PATH_MAX];
    char journal[PATH_MAX];
    test_path_join(path, sizeof(path), directory, "saved.txt");
    test_path_join(journal, sizeof(journal), directory, "saved.journal");

    struct editor_document *document = editor_document_create();
    assert(document);
    assert(editor_document_open(document, path));
    assert(editor_document_journal_attach(document, journal));
    assert(editor_document_insert(document, 0, "x", 1));
    assert(editor_document_save(document));
    /* The journal now starts from the saved file, with no edit record. */
    struct editor_recovery recovery = {0};
    assert(editor_journal_replay(journal, &recovery) == EDITOR_JOURNAL_OK);
    assert(recovery.length == 1);
    assert(memcmp(recovery.text, "x", 1) == 0);
    assert(recovery.edits == 0);
    editor_recovery_destroy(&recovery);

    assert(editor_document_insert(document, 1, "y", 1));
    expect_document(document, "xy");
    editor_document_destroy(document);
    memset(&recovery, 0, sizeof(recovery));
    assert(editor_journal_replay(journal, &recovery) == EDITOR_JOURNAL_OK);
    assert(recovery.length == 2);
    assert(memcmp(recovery.text, "xy", 2) == 0);
    assert(recovery.edits == 1);
    editor_recovery_destroy(&recovery);
    expect_file(path, "x");
    unlink(journal);
    unlink(path);
}

/* A recovery must replay the text that the user sees, including an undo and
 * a redo. */
static void test_journal_sparse_undo(const char *directory)
{
    char path[PATH_MAX], journal[PATH_MAX], bytes[65536];
    test_path_join(path, sizeof(path), directory, "sparse.txt");
    test_path_join(journal, sizeof(journal), directory, "sparse.journal");
    memset(bytes, 'x', sizeof(bytes));
    test_write_file(path, bytes, sizeof(bytes));
    struct editor_document *doc = editor_document_create();
    assert(doc && editor_document_open(doc, path) && editor_document_journal_attach(doc, journal));
    const struct editor_replacement edits[] = {
        {1, 1, "first", 5}, {sizeof(bytes) - 2, 1, "last", 4}
    };
    assert(editor_document_replace_many(doc, edits, 2));
    assert(editor_document_undo(doc, NULL));
    struct editor_recovery r = {0};
    assert(editor_journal_replay(journal, &r) == EDITOR_JOURNAL_OK);
    assert(r.length == sizeof(bytes) && !memcmp(r.text, bytes, r.length));
    editor_recovery_destroy(&r);
    assert(editor_document_redo(doc, NULL));
    assert(editor_journal_replay(journal, &r) == EDITOR_JOURNAL_OK);
    assert(r.length == sizeof(bytes) + 7 && !memcmp(r.text, "xfirst", 6));
    assert(!memcmp(r.text + r.length - 5, "lastx", 5));
    editor_recovery_destroy(&r);
    struct editor_file_state st;
    assert(editor_file_state_get(journal, &st) && st.size < sizeof(bytes));
    editor_document_journal_commit(doc);
    editor_document_destroy(doc);
    unlink(path);
}

static void test_journal_after_undo(const char *directory)
{
    char path[PATH_MAX];
    char journal[PATH_MAX];
    test_path_join(path, sizeof(path), directory, "undo-journal.txt");
    test_path_join(journal, sizeof(journal), directory, "undo-journal.journal");
    test_write_file(path, "base\n", 5);

    struct editor_document *document = editor_document_create();
    assert(document);
    assert(editor_document_open(document, path));
    assert(editor_document_journal_attach(document, journal));
    assert(editor_document_insert(document, 0, "ab", 2));
    expect_document(document, "abbase\n");
    assert(editor_document_undo(document, NULL));
    expect_document(document, "base\n");

    struct editor_recovery recovery = {0};
    assert(editor_journal_replay(journal, &recovery) == EDITOR_JOURNAL_OK);
    assert(recovery.length == 5);
    assert(memcmp(recovery.text, "base\n", 5) == 0);
    editor_recovery_destroy(&recovery);

    assert(editor_document_redo(document, NULL));
    expect_document(document, "abbase\n");
    editor_document_destroy(document);
    memset(&recovery, 0, sizeof(recovery));
    assert(editor_journal_replay(journal, &recovery) == EDITOR_JOURNAL_OK);
    assert(recovery.length == 7);
    assert(memcmp(recovery.text, "abbase\n", 7) == 0);
    editor_recovery_destroy(&recovery);
    unlink(journal);
    unlink(path);
}

/* A recovery keeps the file encoding. A UTF-16LE file with a byte order mark
 * and a Latin-1 file must save in their own encoding, not in UTF-8. */
static void test_journal_restore_encoding(const char *directory)
{
    char path[PATH_MAX];
    char journal[PATH_MAX];
    /* "ab\n" in UTF-16LE with a byte order mark: FF FE 61 00 62 00 0A 00. */
    test_path_join(path, sizeof(path), directory, "utf16.txt");
    test_path_join(journal, sizeof(journal), directory, "utf16.journal");
    test_write_file(path, "\xFF\xFE" "a\0b\0\n\0", 8);

    struct editor_document *document = editor_document_create();
    assert(document);
    assert(editor_document_open(document, path));
    assert(editor_document_encoding(document).encoding ==
           EDITOR_ENCODING_UTF16_LE);
    assert(editor_document_encoding(document).bom);
    assert(editor_document_journal_attach(document, journal));
    assert(editor_document_insert(document, 2, "x", 1));
    editor_document_destroy(document);

    document = editor_document_create();
    uint64_t caret = 0;
    uint64_t anchor = 0;
    assert(editor_document_restore(document, journal, &caret, &anchor) ==
           EDITOR_JOURNAL_OK);
    expect_document(document, "abx\n");
    assert(editor_document_encoding(document).encoding ==
           EDITOR_ENCODING_UTF16_LE);
    assert(editor_document_encoding(document).bom);
    assert(editor_document_save(document));
    expect_file_bytes(path, "\xFF\xFE" "a\0b\0x\0\n\0", 10);
    editor_document_destroy(document);
    unlink(journal);
    unlink(path);

    test_path_join(path, sizeof(path), directory, "latin1-enc.txt");
    test_path_join(journal, sizeof(journal), directory, "latin1-enc.journal");
    test_write_file(path, "caf\xE9\n", 5);
    document = editor_document_create();
    assert(document);
    assert(editor_document_open(document, path));
    assert(editor_document_encoding(document).encoding == EDITOR_ENCODING_LATIN1);
    assert(editor_document_journal_attach(document, journal));
    /* The text is "caf\xC3\xA9\n": the insert goes after the e acute. */
    assert(editor_document_insert(document, 5, "!", 1));
    editor_document_destroy(document);

    document = editor_document_create();
    assert(editor_document_restore(document, journal, &caret, &anchor) ==
           EDITOR_JOURNAL_OK);
    expect_document(document, "caf\xC3\xA9!\n");
    assert(editor_document_encoding(document).encoding == EDITOR_ENCODING_LATIN1);
    assert(editor_document_save(document));
    expect_file(path, "caf\xE9!\n");
    editor_document_destroy(document);
    unlink(journal);
    unlink(path);
}

/* A UTF-8 mark that is followed by bytes that are not UTF-8 does not make
 * the file UTF-8. A save with no edit writes every byte back. */
static void test_bad_bom_keeps_bytes(const char *directory)
{
    static const char bytes[] = "\xEF\xBB\xBF" "a\xE9\n";
    char path[PATH_MAX];
    test_path_join(path, sizeof(path), directory, "bad-bom.txt");
    test_write_file(path, bytes, sizeof(bytes) - 1);

    struct editor_document *document = editor_document_create();
    assert(document);
    assert(editor_document_open(document, path));
    assert(!editor_document_lossy(document));
    assert(editor_document_save(document));
    expect_file_bytes(path, bytes, sizeof(bytes) - 1);
    editor_document_destroy(document);
    unlink(path);
}

/* A UTF-16 surrogate without a pair cannot come back from the text. A save
 * fails and writes nothing until the caller accepts the loss. Then the save
 * writes U+FFFD in its place. */
static void test_lossy_load_refuses_save(const char *directory)
{
    static const char bytes[] = "\xFF\xFE" "a\0\0\xD8\n\0";
    static const char replaced[] = "\xFF\xFE" "a\0\xFD\xFF\n\0";
    char path[PATH_MAX];
    test_path_join(path, sizeof(path), directory, "lone-surrogate.txt");
    test_write_file(path, bytes, sizeof(bytes) - 1);

    struct editor_document *document = editor_document_create();
    assert(document);
    assert(editor_document_open(document, path));
    assert(editor_document_lossy(document));
    errno = 0;
    assert(!editor_document_save(document));
    assert(errno == EILSEQ);
    expect_file_bytes(path, bytes, sizeof(bytes) - 1);

    editor_document_accept_loss(document);
    assert(editor_document_save(document));
    expect_file_bytes(path, replaced, sizeof(replaced) - 1);
    assert(!editor_document_lossy(document));
    editor_document_destroy(document);
    unlink(path);
}

static void test_save_as_moved_and_detach(const char *directory)
{
    char src[PATH_MAX], dst[PATH_MAX], moved[PATH_MAX], journal[PATH_MAX];
    test_path_join(src, sizeof(src), directory, "orig.txt");
    test_path_join(dst, sizeof(dst), directory, "copy.txt");
    test_path_join(moved, sizeof(moved), directory, "moved.txt");
    test_path_join(journal, sizeof(journal), directory, "detach.journal");
    test_write_string(src, "alpha");
    struct editor_document *doc = editor_document_create();
    assert(doc && editor_document_open(doc, src));
    assert(editor_document_journal_attach(doc, journal));
    assert(editor_document_insert(doc, 5, "!", 1));
    assert(editor_document_save_as(doc, dst));
    assert(!strcmp(editor_document_path(doc), dst));
    expect_file(dst, "alpha!");
    assert(!editor_document_modified(doc));

    /* Save As Checked rejects NULL expected and stale versions without switching path. */
    errno = 0;
    assert(!editor_document_save_as_checked(doc, src, NULL) && errno == EINVAL);
    struct editor_file_state absent = {0};
    errno = 0;
    assert(!editor_document_save_as_checked(doc, src, &absent) && errno == ESTALE);
    assert(!strcmp(editor_document_path(doc), dst));
    struct editor_file_state current;
    assert(editor_file_state_get(src, &current));
    assert(editor_document_save_as_checked(doc, src, &current));
    assert(!strcmp(editor_document_path(doc), src));
    expect_file(src, "alpha!");

    assert(rename(src, moved) == 0);
    assert(editor_document_moved(doc, moved));
    assert(!strcmp(editor_document_path(doc), moved));
    assert(editor_document_save(doc));

    /* Detaching and opening a NULL document drops the journal path so a later
     * open does not recreate the old journal file. */
    editor_document_journal_detach(doc);
    assert(unlink(journal) == 0);
    assert(editor_document_open(doc, NULL));
    assert(editor_document_open(doc, dst));
    assert(access(journal, F_OK) != 0);

    /* Ignored UTF-8 BOM reports true for invalid bytes after the mark. */
    test_write_file(dst, "\xEF\xBB\xBF\xE9", 4);
    assert(editor_document_open(doc, dst));
    assert(editor_document_mark_ignored(doc));

    editor_document_destroy(doc);
    unlink(dst);
    unlink(moved);
}

static void test_marks(void)
{
    struct editor_document *document = editor_document_create();
    assert(document && editor_document_insert(document, 0, "one two three", 13));
    uint64_t at[] = {4, 0, 4, 6, 13}, other[] = {13};
    struct editor_marks marks = {.offsets = at, .count = 5, .stay = 1};
    struct editor_marks more = {.offsets = other, .count = 1};
    editor_document_track(document, &marks);
    editor_document_track(document, &more);
    editor_document_break_undo(document);
    assert(editor_document_replace(document, 4, 3, "2", 1));
    assert(at[1] == 0 && at[2] == 4 && at[3] == 4 && at[4] == 11 && other[0] == 11);
    editor_document_break_undo(document);
    assert(editor_document_insert(document, 4, "xx", 2));
    assert(at[0] == 4 && at[2] == 6 && at[4] == 13);
    assert(editor_document_undo(document, NULL) && at[0] == 4 && at[2] == 4);
    assert(editor_document_undo(document, NULL) && at[2] == 4 && at[4] == 13);
    assert(editor_document_redo(document, NULL) && at[4] == 11);
    editor_document_track(NULL, &marks);
    assert(editor_document_delete(document, 0, 11) && at[4] == 11 && other[0] == 0);
    editor_document_destroy(document);
    assert(!more.document && !more.next);
}

/* Compare the batch with edits replayed one at a time. Undo reverses the
 * order and swaps the inserted and removed lengths. */
static void check_mark_replay(const struct editor_replacement *items, size_t count,
                              const struct editor_marks *marks, uint64_t *expected,
                              bool undo)
{
    for (size_t i = 0; i < count; ++i) {
        const struct editor_replacement *item = &items[undo ? i : count - 1 - i];
        uint64_t remove = undo ? item->length : item->remove;
        uint64_t insert = undo ? item->remove : item->length;
        for (size_t m = 0; m < marks->count; ++m) {
            uint64_t *mark = &expected[m];
            if (!remove && *mark == item->offset && m < marks->stay) continue;
            if (*mark >= item->offset + remove)
                *mark = *mark - remove + insert;
            else if (*mark > item->offset)
                *mark = item->offset;
        }
    }
    for (size_t i = 0; i < marks->count; ++i)
        assert(marks->offsets[i] == expected[i]);
}

static void check_mark_batch(struct editor_document *doc,
                             const struct editor_replacement *edits, size_t count,
                             uint64_t *offsets, size_t mark_count, size_t stay)
{
    uint64_t *expected = malloc(mark_count * sizeof(*expected));
    assert(expected);
    memcpy(expected, offsets, mark_count * sizeof(*expected));
    uint64_t other_offsets[] = {1, 7, 16}, other_expected[] = {1, 7, 16};
    struct editor_marks marks = {.offsets = offsets, .count = mark_count, .stay = stay};
    struct editor_marks other = {.offsets = other_offsets, .count = 3, .stay = 2};
    editor_document_track(doc, &marks);
    editor_document_track(doc, &other);
    assert(editor_document_replace_many(doc, edits, count));
    check_mark_replay(edits, count, &marks, expected, false);
    check_mark_replay(edits, count, &other, other_expected, false);
    editor_document_track(NULL, &other);
    assert(!other.document && !other.next);
    assert(editor_document_undo(doc, NULL));
    check_mark_replay(edits, count, &marks, expected, true);
    assert(editor_document_redo(doc, NULL));
    check_mark_replay(edits, count, &marks, expected, false);
    assert(!memcmp(other_offsets, other_expected, sizeof(other_offsets)));
    editor_document_destroy(doc);
    assert(!marks.document && !marks.next);
    free(expected);
}

static void test_replace_many_marks(void)
{
    static const struct editor_replacement edits[] = {
        {1, 0, "AA", 2},
        {1, 0, "B", 1},
        {2, 3, "Z", 1},
        {5, 2, NULL, 0},
        {7, 0, "C", 1},
        {8, 0, "DD", 2},
        {12, 4, "END", 3},
    };
    static const uint64_t initial[] = {0, 1, 2, 5, 7, 8, 12, 16, 20};
    const size_t marks_count = sizeof(initial) / sizeof(initial[0]);
    for (size_t stay = 0; stay <= marks_count; ++stay) {
        struct editor_document *doc =
            editor_document_create_snapshot("abcdefghijklmnop", 16);
        assert(doc);
        uint64_t actual[sizeof(initial) / sizeof(initial[0])];
        memcpy(actual, initial, sizeof(initial));
        check_mark_batch(doc, edits, sizeof(edits) / sizeof(edits[0]), actual, marks_count, stay);
    }
}

static void test_replace_many_marks_touching_chain(void)
{
    static const struct editor_replacement edits[] = {
        {0, 0, "a", 1}, {0, 2, NULL, 0},
        {2, 0, "b", 1}, {2, 2, NULL, 0},
        {4, 0, "c", 1}, {4, 2, NULL, 0},
    };
    static const uint64_t initial[] = {0, 1, 2, 3, 4, 5, 6, 10};
    const size_t marks_count = sizeof(initial) / sizeof(initial[0]);
    for (size_t stay = 0; stay <= marks_count; ++stay) {
        struct editor_document *doc = editor_document_create_snapshot("abcdef", 6);
        assert(doc);
        uint64_t actual[sizeof(initial) / sizeof(initial[0])];
        memcpy(actual, initial, sizeof(initial));
        check_mark_batch(doc, edits, sizeof(edits) / sizeof(edits[0]), actual, marks_count, stay);
    }
}

static void test_replace_many_marks_differential(void)
{
    static const char text[] = "0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ";
    uint32_t seed = 0x5eed1234u;
    for (size_t round = 0; round < 1000; ++round) {
        uint64_t total = (seed = seed * 1103515245u + 12345u) >> 16;
        total %= sizeof(text) - 1u;
        struct editor_replacement items[20];
        size_t count = 0;
        uint64_t pos = 0;
        while (count < sizeof(items) / sizeof(items[0])) {
            seed = seed * 1103515245u + 12345u;
            uint64_t gap = (seed >> 16) % 4u;
            if (gap <= total - pos) pos += gap;
            seed = seed * 1103515245u + 12345u;
            unsigned kind = (seed >> 16) % 4u;
            if (pos >= total && kind != 0) break;
            uint64_t room = total - pos;
            uint64_t remove = 0;
            if (kind >= 2) {
                seed = seed * 1103515245u + 12345u;
                remove = 1u + (seed >> 16) % (room < 3u ? room : 3u);
            }
            seed = seed * 1103515245u + 12345u;
            size_t length = (seed >> 16) % 4u;
            if (!remove && !length) length = 1;
            const char *bytes = length ? text + count : NULL;
            items[count++] = (struct editor_replacement){
                .offset = pos,
                .remove = remove,
                .bytes = bytes,
                .length = length,
            };
            pos += remove;
            if (kind && (seed & 1u)) break;
        }
        if (!count) {
            items[0] = (struct editor_replacement){0, 0, text, 1};
            count = 1;
        }
        uint64_t offsets[24];
        size_t marks_count = 1u + (seed >> 16) % 24u;
        for (size_t m = 0; m < marks_count; ++m) {
            seed = seed * 1103515245u + 12345u;
            offsets[m] = (seed >> 16) % (total + 6u);
        }
        size_t stay = (seed >> 8) % (marks_count + 1u);
        struct editor_document *doc = editor_document_create_snapshot(text, total);
        assert(doc);
        check_mark_batch(doc, items, count, offsets, marks_count, stay);
    }
}

static void test_replace_many_marks_large(void)
{
    enum { edit_count = 500, marks_count = 1000, text_length = 5000 };
    struct editor_replacement items[edit_count];
    static char payload[] = "xyz";
    for (size_t i = 0; i < edit_count; ++i) {
        size_t length = i % 4u;
        items[i] = (struct editor_replacement){
            .offset = i * 10u,
            .remove = 5u,
            .bytes = length ? payload : NULL,
            .length = length,
        };
    }
    uint64_t offsets[marks_count];
    for (size_t m = 0; m < marks_count; ++m)
        offsets[m] = (m * 2707u) % (text_length + 7u);
    char *text = malloc(text_length);
    assert(text);
    memset(text, 'a', text_length);
    struct editor_document *doc = editor_document_create_snapshot(text, text_length);
    free(text);
    assert(doc);
    check_mark_batch(doc, items, edit_count, offsets, marks_count, 400u);
}

int main(void)
{
    char directory[PATH_MAX];
    test_temp_dir_create(directory, sizeof(directory), "editor-document");
    test_marks();
    test_replace_many_marks();
    test_replace_many_marks_touching_chain();
    test_replace_many_marks_differential();
    test_replace_many_marks_large();
    test_snapshot();
    test_save_and_reload(directory);
    test_crlf_round_trip(directory);
    test_save_breaks_undo_group(directory);
    test_encoding_changes(directory);
    test_undo_groups(directory);
    test_external_change(directory);
#ifndef _WIN32
    test_permissions(directory);
#endif
    test_journal_restore(directory);
    test_journal_grouped_insertions(directory);
    test_journal_restore_deletes(directory);
    test_journal_restore_bom(directory);
    test_journal_restore_bom_clean(directory);
    test_journal_restore_latin1(directory);
    test_journal_restore_encoding(directory);
    test_late_journal(directory);
    test_save_utf8_boundaries(directory);
    test_journal_after_save(directory);
    test_journal_sparse_undo(directory);
    test_journal_after_undo(directory);
    test_bad_bom_keeps_bytes(directory);
    test_lossy_load_refuses_save(directory);
    test_save_as_moved_and_detach(directory);
    test_temp_dir_remove(directory);
    printf("PASS: editor document tests\n");
    return 0;
}
