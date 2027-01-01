#define _GNU_SOURCE
#ifdef NDEBUG
#undef NDEBUG
#endif

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "editor/text.h"
#include "editor/largefile.h"

static void expect_text(const struct editor_text *text, const char *expected)
{
    size_t length = strlen(expected);
    assert(editor_text_length(text) == length);
    char *copy = malloc(length + 1);
    assert(copy);
    assert(editor_text_copy(text, 0, length, copy) == length);
    assert(memcmp(copy, expected, length) == 0);
    free(copy);
}

static void test_insert_and_delete(void)
{
    struct editor_text *text = editor_text_create();
    assert(text);
    struct editor_line line;
    assert(editor_text_length(text) == 0);
    assert(editor_text_line_count(text) == 1);
    assert(editor_text_line(text, 0, &line));
    assert(line.start == 0 && line.length == 0 && line.end == 0);
    assert(!editor_text_line(text, 1, &line));

    assert(editor_text_insert(text, 0, "hello", 5));
    expect_text(text, "hello");
    assert(!editor_text_insert(text, 6, "x", 1));
    expect_text(text, "hello");

    assert(editor_text_insert(text, 5, " world", 6));
    expect_text(text, "hello world");
    assert(editor_text_insert(text, 0, ">> ", 3));
    expect_text(text, ">> hello world");
    assert(editor_text_delete(text, 3, 2));
    expect_text(text, ">> llo world");
    assert(editor_text_delete(text, 0, 3));
    expect_text(text, "llo world");
    assert(!editor_text_delete(text, 5, 100));
    expect_text(text, "llo world");
    assert(editor_text_replace(text, 0, 3, "HELLO", 5));
    expect_text(text, "HELLO world");
    assert(editor_text_replace(text, 5, 6, "", 0));
    expect_text(text, "HELLO");

    assert(editor_text_set(text, "fresh", 5));
    expect_text(text, "fresh");
    assert(editor_text_set(text, "", 0));
    expect_text(text, "");
    assert(editor_text_line_count(text) == 1);
    editor_text_destroy(text);
}

static void test_line_index(void)
{
    struct editor_text *text = editor_text_create();
    struct editor_line line;
    uint32_t index;
    uint64_t column;

    assert(editor_text_set(text, "one\ntwo\nthree", 13));
    assert(editor_text_newline_count(text) == 2);
    assert(editor_text_line_count(text) == 3);
    assert(editor_text_line_ending(text) == EDITOR_LINE_LF);
    assert(editor_text_line(text, 0, &line));
    assert(line.start == 0 && line.length == 3 && line.end == 4);
    assert(editor_text_line(text, 1, &line));
    assert(line.start == 4 && line.length == 3 && line.end == 8);
    assert(editor_text_line(text, 2, &line));
    assert(line.start == 8 && line.length == 5 && line.end == 13);
    assert(!editor_text_line(text, 3, &line));

    assert(editor_text_locate(text, 0, &index, &column));
    assert(index == 0 && column == 0);
    assert(editor_text_locate(text, 3, &index, &column));
    assert(index == 0 && column == 3);
    assert(editor_text_locate(text, 4, &index, &column));
    assert(index == 1 && column == 0);
    assert(editor_text_locate(text, 6, &index, &column));
    assert(index == 1 && column == 2);
    assert(editor_text_locate(text, 13, &index, &column));
    assert(index == 2 && column == 5);
    assert(!editor_text_locate(text, 14, &index, &column));

    assert(editor_text_set(text, "a\n", 2));
    assert(editor_text_line_count(text) == 2);
    assert(editor_text_line(text, 0, &line));
    assert(line.start == 0 && line.length == 1 && line.end == 2);
    assert(editor_text_line(text, 1, &line));
    assert(line.start == 2 && line.length == 0 && line.end == 2);
    editor_text_destroy(text);
}

static void test_crlf(void)
{
    struct editor_text *text = editor_text_create();
    struct editor_line line;

    assert(editor_text_set(text, "a\r\nb\r\n", 6));
    assert(editor_text_crlf_count(text) == 2);
    assert(editor_text_newline_count(text) == 2);
    assert(editor_text_line_ending(text) == EDITOR_LINE_CRLF);
    assert(editor_text_line_count(text) == 3);
    assert(editor_text_line(text, 0, &line));
    assert(line.start == 0 && line.length == 1 && line.end == 3);
    assert(editor_text_line(text, 1, &line));
    assert(line.start == 3 && line.length == 1 && line.end == 6);
    assert(editor_text_line(text, 2, &line));
    assert(line.start == 6 && line.length == 0 && line.end == 6);

    /* The CRLF pair of a piece boundary still counts. */
    assert(editor_text_delete(text, 1, 1));
    expect_text(text, "a\nb\r\n");
    assert(editor_text_crlf_count(text) == 1);
    assert(editor_text_insert(text, 1, "\r", 1));
    expect_text(text, "a\r\nb\r\n");
    assert(editor_text_crlf_count(text) == 2);
    assert(editor_text_newline_count(text) == 2);
    assert(editor_text_insert(text, 3, "\r", 1));
    expect_text(text, "a\r\n\rb\r\n");
    assert(editor_text_crlf_count(text) == 2);
    assert(editor_text_delete(text, 3, 1));
    assert(editor_text_crlf_count(text) == 2);

    /* A lone CR is not a line break. */
    assert(editor_text_set(text, "x\ry", 3));
    assert(editor_text_crlf_count(text) == 0);
    assert(editor_text_newline_count(text) == 0);
    assert(editor_text_line_count(text) == 1);
    assert(editor_text_line_ending(text) == EDITOR_LINE_LF);
    editor_text_destroy(text);
}

static void test_many_pieces(void)
{
    struct editor_text *text = editor_text_create();
    size_t length = 0;
    char *bytes = malloc(20000);
    assert(bytes);
    for (int i = 0; i < 1000; i++)
        length += (size_t)snprintf(bytes + length, 20000 - length, "line %d\n", i);
    assert(editor_text_set(text, bytes, length));
    assert(editor_text_line_count(text) == 1001);
    struct editor_line line;
    for (uint32_t i = 0; i < 1000; i++) {
        assert(editor_text_line(text, i, &line));
        char expected[32];
        int size = snprintf(expected, sizeof(expected), "line %d", i);
        assert(line.length == (uint64_t)size);
        char copy[32];
        assert(editor_text_copy(text, line.start, line.length, copy) == line.length);
        assert(memcmp(copy, expected, (size_t)size) == 0);
    }
    free(bytes);
    editor_text_destroy(text);
}

struct model {
    char *bytes;
    size_t length;
    size_t capacity;
};

static void model_insert(struct model *model, size_t offset, const char *bytes,
                         size_t length)
{
    if (model->length + length > model->capacity) {
        size_t capacity = model->capacity ? model->capacity : 16;
        while (capacity < model->length + length)
            capacity *= 2;
        char *grown = realloc(model->bytes, capacity);
        assert(grown);
        model->bytes = grown;
        model->capacity = capacity;
    }
    memmove(model->bytes + offset + length, model->bytes + offset,
            model->length - offset);
    memcpy(model->bytes + offset, bytes, length);
    model->length += length;
}

static void model_delete(struct model *model, size_t offset, size_t length)
{
    memmove(model->bytes + offset, model->bytes + offset + length,
            model->length - offset - length);
    model->length -= length;
}

static uint64_t model_crlf(const struct model *model)
{
    uint64_t count = 0;
    for (size_t i = 1; i < model->length; i++) {
        if (model->bytes[i - 1] == '\r' && model->bytes[i] == '\n')
            count++;
    }
    return count;
}

static uint64_t model_newlines(const struct model *model)
{
    uint64_t count = 0;
    for (size_t i = 0; i < model->length; i++) {
        if (model->bytes[i] == '\n')
            count++;
    }
    return count;
}

static void model_line(const struct model *model, uint32_t index, uint64_t *start,
                       uint64_t *length)
{
    uint64_t offset = 0;
    for (uint32_t line = 0; line < index; line++) {
        while (offset < model->length && model->bytes[offset] != '\n')
            offset++;
        offset++;
    }
    uint64_t end = offset;
    while (end < model->length && model->bytes[end] != '\n')
        end++;
    *start = offset;
    *length = end - offset;
    if (end < model->length && end > offset && model->bytes[end - 1] == '\r')
        (*length)--;
}

static void model_locate(const struct model *model, uint64_t offset,
                         uint32_t *line, uint64_t *column)
{
    uint64_t start = 0;
    uint32_t index = 0;
    for (uint64_t i = 0; i < offset; i++) {
        if (model->bytes[i] == '\n') {
            index++;
            start = i + 1;
        }
    }
    *line = index;
    *column = offset - start;
}

static void model_check(const struct editor_text *text, const struct model *model)
{
    assert(editor_text_length(text) == model->length);
    char *copy = malloc(model->length + 1);
    assert(copy);
    assert(editor_text_copy(text, 0, model->length, copy) == model->length);
    assert(memcmp(copy, model->bytes, model->length) == 0);
    free(copy);
    for (size_t at = 0; at < model->length;) {
        size_t n;
        const char *span = editor_text_span(text, at, &n);
        assert(span && n && n <= model->length - at);
        assert(!memcmp(span, model->bytes + at, n));
        at += n;
    }
    uint64_t start;
    size_t n;
    for (uint64_t end = model->length; end;) {
        const char *chunk = editor_text_chunk(text, end - 1, &start, &n);
        assert(chunk && start < end && n >= end - start && n <= model->length - start);
        assert(!memcmp(chunk, model->bytes + start, n));
        end = start;
    }
    assert(!editor_text_chunk(text, model->length, &start, &n) && !n && start == model->length);
    assert(!editor_text_chunk(text, UINT64_MAX, &start, &n) && !n && start == UINT64_MAX);
    char local[32], *heap;
    assert(!editor_text_span(text, model->length, &n) && !n);
    assert(!editor_text_read(text, model->length, 1, local, sizeof(local), &heap) && !heap);
    const char *bytes = editor_text_read(text, 0, model->length, local, sizeof(local), &heap);
    assert(bytes && !memcmp(bytes, model->bytes, model->length));
    free(heap);
    assert(editor_text_newline_count(text) == model_newlines(model));
    assert(editor_text_crlf_count(text) == model_crlf(model));
    assert(editor_text_line_count(text) == model_newlines(model) + 1);
    uint64_t count = model_newlines(model) + 1;
    uint64_t step = count > 64 ? count / 64 : 1;
    for (uint64_t i = 0; i < count; i += step) {
        struct editor_line line;
        uint64_t start;
        uint64_t length;
        assert(editor_text_line(text, (uint32_t)i, &line));
        model_line(model, (uint32_t)i, &start, &length);
        assert(line.start == start);
        assert(line.length == length);
    }
    step = model->length > 128 ? model->length / 128 : 1;
    for (uint64_t offset = 0; offset <= model->length; offset += step) {
        uint32_t index;
        uint64_t column;
        uint32_t expected_line;
        uint64_t expected_column;
        assert(editor_text_locate(text, offset, &index, &column));
        model_locate(model, offset, &expected_line, &expected_column);
        assert(index == expected_line);
        assert(column == expected_column);
    }
}

static void test_piece_boundaries(void)
{
    struct editor_text *text = editor_text_create();
    struct model model = {0};
    const size_t boundary = 8192;
    char *owned = malloc(boundary + 301);
    assert(text && owned);
    memset(owned, 'a', boundary - 1);
    for (unsigned i = 0; i < 150; ++i)
        memcpy(owned + boundary - 1 + i * 2, "\r\n", 2);
    memcpy(owned + boundary + 299, "ab", 2);
    model_insert(&model, 0, owned, boundary + 301);
    assert(editor_text_take(text, owned, model.length));
    assert(editor_text_original(text, NULL) == owned);
    model_check(text, &model);

    /* Split the first CRLF, cross several line-index boundaries in the
     * insertion, then backspace through the added and original bytes. */
    size_t at = boundary;
    static const char chars[] = "x\r\n\n";
    for (int i = 0; i < 400; ++i) {
        const char *ch = &chars[i % 4];
        assert(editor_text_insert(text, at, ch, 1));
        model_insert(&model, at++, ch, 1);
    }
    model_check(text, &model);
    for (int i = 0; i < 401; ++i) {
        assert(editor_text_delete(text, --at, 1));
        model_delete(&model, at, 1);
        if (i == 150 || i == 399)
            model_check(text, &model);
    }
    model_check(text, &model);
    char *copy = editor_text_dup(text, NULL);
    assert(copy);
    editor_text_rebase(text, copy);
    model_check(text, &model);
    free(model.bytes);
    editor_text_destroy(text);
}

static void test_fragmented_storage(void)
{
    enum { length = 1200000 };
    struct editor_text *text = editor_text_create();
    char *bytes = malloc(length);
    assert(text && bytes && editor_text_set(text, "abc", 3));
    memset(bytes, 'x', length);
    assert(editor_text_insert(text, 1, bytes, length));
    assert(editor_text_insert(text, length + 2, "later", 5));
    assert(editor_text_insert(text, 0, "first", 5));
    /* The oldest insertion becomes unreachable while both newer runs
     * remain live on opposite sides of the original bytes. */
    assert(editor_text_delete(text, 6, length));
    expect_text(text, "firstablaterc");
    assert(editor_text_insert(text, 5, "!", 1));
    assert(editor_text_replace(text, 8, 5, "then", 4));
    expect_text(text, "first!abthenc");
    assert(!memcmp(editor_text_original(text, NULL), "abc", 3));
    free(bytes);
    editor_text_destroy(text);
}

static void test_splice_borrowed_span(void)
{
    struct editor_text *text = editor_text_create();
    char bytes[256];
    for (size_t i = 0; i < sizeof(bytes); ++i) bytes[i] = (char)('a' + i % 26);
    assert(editor_text_insert(text, 0, bytes, sizeof(bytes)));
    size_t n;
    const char *span = editor_text_span(text, 0, &n);
    assert(n == sizeof(bytes));
    assert(editor_text_insert(text, n, span, n));
    span = editor_text_span(text, 296, &n);
    assert(n >= 128);
    assert(editor_text_replace(text, 256, 256, span, 128));
    char copy[384];
    assert(editor_text_copy(text, 0, sizeof(copy), copy) == sizeof(copy));
    assert(!memcmp(copy, bytes, sizeof(bytes)));
    assert(!memcmp(copy + sizeof(bytes), bytes + 40, 128));
    assert(!editor_text_replace(text, 1, 1, NULL, 3));
    assert(editor_text_length(text) == sizeof(copy));
    editor_text_destroy(text);
}

static void test_reuse_after_delete(void)
{
    struct editor_text *text = editor_text_create();
    assert(text && editor_text_set(text, "ab", 2));
    char bytes[36000];
    memset(bytes, 'q', sizeof(bytes));
    for (size_t i = 0; i < sizeof(bytes); i += 71) bytes[i] = '\n';
    assert(editor_text_insert(text, 1, "123", 3));
    for (size_t i = 0; i < 12; ++i) {
        assert(editor_text_insert(text, 2, bytes, sizeof(bytes)));
        assert(editor_text_delete(text, sizeof(bytes) + 1, 1));
        assert(editor_text_delete(text, 2, sizeof(bytes) - 1));
        assert(editor_text_insert(text, 3, "xyz", 3));
        expect_text(text, "a12xyz3b");
        assert(editor_text_delete(text, 3, 3));
        expect_text(text, "a123b");
    }
    char local[8], *heap;
    const char *borrowed = editor_text_read(text, 0, 1, local, sizeof(local), &heap);
    assert(borrowed == editor_text_original(text, NULL) && !heap);
    assert(editor_text_read(text, 0, 5, local, sizeof(local), &heap) == local && !heap);
    const char *copy = editor_text_read(text, 0, 5, NULL, 0, &heap);
    assert(copy && heap == copy && !memcmp(heap, "a123b", 5));
    free(heap);
    uint64_t revision = editor_text_revision(text);
    struct editor_text_change change;
    assert(editor_text_set(text, "x", 1));
    assert(!editor_text_change_since(text, revision, &change));
    editor_text_destroy(text);
}

static void test_random_edits(void)
{
    static const char alphabet[] = "ab\t\r\n";
    struct editor_text *text = editor_text_create();
    struct model model = {0};
    uint32_t state = 12345;
    assert(text);
    for (int step = 0; step < 800; step++) {
        state = state * 1664525u + 1013904223u;
        size_t offset = model.length ? (state >> 8) % (model.length + 1) : 0;
        uint64_t revision = editor_text_revision(text);
        struct editor_text_change change;
        if ((state & 7) < 5) {
            state = state * 1664525u + 1013904223u;
            size_t length = 1 + (state >> 8) % 6;
            char bytes[8];
            for (size_t i = 0; i < length; i++) {
                state = state * 1664525u + 1013904223u;
                bytes[i] = alphabet[(state >> 8) % (sizeof(alphabet) - 1)];
            }
            assert(editor_text_insert(text, offset, bytes, length));
            assert(editor_text_change_since(text, revision, &change));
            assert(change.start == offset && change.old_end == offset);
            assert(change.new_end == offset + length && change.removed_tail == 0);
            model_insert(&model, offset, bytes, length);
        } else {
            size_t length = model.length ? 1 + (state >> 12) % model.length : 0;
            if (length > model.length - offset)
                length = model.length - offset;
            assert(editor_text_delete(text, offset, length));
            if (length) {
                assert(editor_text_change_since(text, revision, &change));
                assert(change.start == offset && change.new_end == offset);
                size_t tail = 0;
                while (tail < length && model.bytes[offset + length - 1 - tail] != '\n')
                    ++tail;
                assert(change.old_end == offset + length && change.removed_tail == tail);
            } else {
                assert(editor_text_revision(text) == revision);
            }
            model_delete(&model, offset, length);
        }
        if (step % 23 == 0) {
            char *copy = editor_text_dup(text, NULL);
            assert(copy);
            editor_text_rebase(text, copy);
            size_t length;
            assert(editor_text_original(text, &length) == copy);
            assert(length == model.length);
        }
        model_check(text, &model);
    }
    free(model.bytes);
    editor_text_destroy(text);
}

static void test_snapshot(void)
{
    const size_t n = 13 * 4096;
    char *bytes = malloc(n + 3);
    assert(bytes);
    memcpy(bytes, "\xef\xbb\xbf", 3);
    char *source = bytes + 3;
    memset(source, 'x', n);
    memset(source, '\n', 4088);
    memcpy(source + 4095, "\r\n", 2);
    memcpy(source + 5 * 4096 - 1, "\xe2\x82\xac", 3);
    source[8 * 4096] = '\t';
    source[n - 1] = '\n';
    struct editor_text *plain = editor_text_create(), *view = editor_text_create();
    assert(plain && view && editor_text_set(plain, source, n));
    struct editor_largefile *file = editor_largefile_take(bytes, n + 3);
    assert(file && editor_text_take_snapshot(view, file, 3));
    assert(editor_text_is_snapshot(view) && !editor_text_is_snapshot(plain));
    assert(!editor_text_insert(view, 0, "x", 1) && !editor_text_delete(view, 2, 3));
    assert(editor_text_line_count(plain) == editor_text_line_count(view));
    assert(editor_text_crlf_count(view) == 1);
    for (uint32_t i = 0; i < editor_text_line_count(plain); ++i) {
        struct editor_line a, b;
        assert(editor_text_line(plain, i, &a) && editor_text_line(view, i, &b));
        assert(a.start == b.start && a.end == b.end && a.length == b.length);
    }
    for (size_t i = 0; i <= n; i++) {
        if (i % 113 && i % 4096 > 1 && i % 4096 != 4095) continue;
        uint32_t ai, bi;
        uint64_t ac, bc;
        assert(editor_text_locate(plain, i, &ai, &ac) && editor_text_locate(view, i, &bi, &bc));
        assert(ai == bi && ac == bc);
    }
    assert(!editor_text_locate(view, n + 1, NULL, NULL));
    assert(!editor_text_line(view, editor_text_line_count(view), NULL));
    assert(editor_text_printable_ascii(view, source + 4097, 4 * 4096 - 2));
    assert(!editor_text_printable_ascii(view, source + 4097, 4 * 4096 - 1));
    assert(!editor_text_printable_ascii(view, source + 6 * 4096, 5 * 4096));
    assert(editor_text_printable_ascii(view, source + 8 * 4096 + 1, 5 * 4096 - 2));
    assert(!editor_text_printable_ascii(view, source + 8 * 4096 + 1, 5 * 4096 - 1));
    size_t length;
    uint64_t start;
    assert(editor_text_chunk(view, n - 1, &start, &length) == source && !start && length == n);
    char *copy = editor_text_dup(view, NULL);
    assert(copy && !memcmp(source, copy, n));
    assert(editor_text_take(view, copy, n) && !editor_text_is_snapshot(view));
    assert(editor_text_delete(view, 2, 3));
    editor_text_destroy(view);
    editor_text_destroy(plain);
}

static void test_retained_original(void)
{
    struct editor_text *text = editor_text_create();
    assert(text && !editor_text_retain_original(text));
    assert(editor_text_set(text, "original", 8));
    const char *bytes = editor_text_original(text, NULL);
    struct editor_text_storage *first = editor_text_retain_original(text);
    struct editor_text_storage *second = editor_text_retain_original(text);
    uint64_t prefix, suffix;
    assert(first && second && editor_text_unchanged_ends(text, &prefix, &suffix));
    assert(prefix == 8 && !suffix);
    assert(editor_text_replace(text, 2, 1, "XX", 2));
    assert(editor_text_unchanged_ends(text, &prefix, &suffix) && prefix == 2 && suffix == 5);
    editor_text_rebase(text, editor_text_dup(text, NULL));
    editor_text_release_original(first);
    editor_text_destroy(text);
    assert(!memcmp(bytes, "original", 8));
    editor_text_release_original(second);
}

int main(void)
{
    test_retained_original();
    test_snapshot();
    test_insert_and_delete();
    test_line_index();
    test_crlf();
    test_many_pieces();
    test_piece_boundaries();
    test_fragmented_storage();
    test_splice_borrowed_span();
    test_reuse_after_delete();
    test_random_edits();
    printf("PASS: editor text tests\n");
    return 0;
}
