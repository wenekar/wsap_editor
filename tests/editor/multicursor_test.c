#define _GNU_SOURCE
#ifdef NDEBUG
#undef NDEBUG
#endif

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "editor/document.h"
#include "editor/multicursor.h"

static struct editor_document *doc_with(const char *text)
{
    struct editor_document *doc = editor_document_create();
    assert(doc != NULL);
    assert(editor_document_insert(doc, 0, text, strlen(text)));
    editor_document_break_undo(doc);
    return doc;
}

static void assert_doc_eq(const struct editor_document *doc, const char *expected)
{
    size_t len = 0;
    char *actual = editor_text_dup(editor_document_text(doc), &len);
    assert(actual != NULL);
    if (strcmp(actual, expected) != 0) {
        fprintf(stderr, "doc mismatch:\n  actual:   [%s]\n  expected: [%s]\n",
                actual, expected);
        free(actual);
        assert(false);
    }
    free(actual);
}

static void test_normalize_and_utf8(void)
{
    /* "aé\nb": 'a'=0, 'é'=1..2 (2 bytes), '\n'=3, 'b'=4 */
    struct editor_document *doc = doc_with("a\xC3\xA9\nb");
    struct wsap_cursors cs;
    assert(wsap_cursors_init(&cs));

    /* Offset 2 lands inside 'é' and must align downward to offset 1. */
    wsap_cursors_set(&cs, 2, 999);
    wsap_cursors_normalize(&cs, doc);
    assert(cs.count == 1);
    assert(cs.items[0].anchor == 1);
    assert(cs.items[0].head == 5);

    /* Overlapping ranges merge while adjacent non-empty ranges stay distinct. */
    wsap_cursors_set(&cs, 0, 3);
    assert(wsap_cursors_add(&cs, (struct wsap_cursor){1, 4, 0, false}, doc));
    assert(cs.count == 1);
    assert(wsap_cursor_start(cs.items[0]) == 0);
    assert(wsap_cursor_end(cs.items[0]) == 4);

    wsap_cursors_set(&cs, 0, 1);
    assert(wsap_cursors_add(&cs, (struct wsap_cursor){1, 3, 0, false}, doc));
    assert(cs.count == 2);

    /* Duplicate empty carets merge. */
    wsap_cursors_set(&cs, 1, 1);
    assert(wsap_cursors_add(&cs, (struct wsap_cursor){1, 1, 0, false}, doc));
    assert(cs.count == 1);

    /* Sorting and merging preserve the primary selection's direction and column. */
    cs.items[0] = (struct wsap_cursor){5, 5, 0, false};
    cs.items[1] = (struct wsap_cursor){3, 1, 0, false};
    cs.items[2] = (struct wsap_cursor){0, 4, 4, true};
    cs.items[3] = (struct wsap_cursor){3, 1, 11, true};
    cs.count = 4;
    cs.primary = 3;
    wsap_cursors_normalize(&cs, doc);
    assert(cs.count == 2 && cs.primary == 0);
    assert(cs.items[0].anchor == 4 && cs.items[0].head == 0);
    assert(cs.items[0].has_preferred_col && cs.items[0].preferred_col == 11);
    assert(cs.items[1].head == 5);

    /* Empty cursor count always stays >= 1. */
    cs.count = 0;
    wsap_cursors_normalize(&cs, doc);
    assert(cs.count == 1);

    /* Left/right step across multi-byte UTF-8 safely. */
    wsap_cursors_set(&cs, 3, 3);
    wsap_cursors_move_left(&cs, doc, false);
    assert(cs.items[0].head == 1);
    wsap_cursors_move_right(&cs, doc, true);
    assert(cs.items[0].anchor == 1 && cs.items[0].head == 3);

    editor_document_destroy(doc);

    /* The edit splits a four-byte character across three pieces. The final
     * byte is a stray continuation and must keep its own cursor position. */
    doc = editor_document_create_snapshot("\xF0\x9F_\x80\x80", 5);
    assert(doc && editor_document_replace(doc, 2, 1, "\x98", 1));
    wsap_cursors_set(&cs, 1, 3);
    wsap_cursors_normalize(&cs, doc);
    assert(cs.items[0].anchor == 0 && cs.items[0].head == 0);
    wsap_cursors_set(&cs, 4, UINT64_MAX);
    wsap_cursors_normalize(&cs, doc);
    assert(cs.items[0].anchor == 4 && cs.items[0].head == 5);

    wsap_cursors_free(&cs);
    editor_document_destroy(doc);
}

static void test_history_undo_redo(void)
{
    struct editor_document *doc = doc_with("hello world");
    struct wsap_cursors cs;
    assert(wsap_cursors_init(&cs));
    assert(!wsap_cursors_undo(&cs, doc));
    assert(!wsap_cursors_redo(&cs, doc));

    assert(wsap_cursors_snapshot_push(&cs));
    wsap_cursors_set(&cs, 2, 5);
    assert(wsap_cursors_snapshot_push(&cs));
    wsap_cursors_set(&cs, 6, 11);
    /* Undo from an unsaved live selection preserves it for redo. */
    assert(wsap_cursors_undo(&cs, doc));
    assert(cs.items[0].anchor == 2 && cs.items[0].head == 5);
    assert(wsap_cursors_undo(&cs, doc));
    assert(cs.items[0].anchor == 0 && cs.items[0].head == 0);
    assert(!wsap_cursors_undo(&cs, doc));

    assert(wsap_cursors_redo(&cs, doc));
    assert(cs.items[0].anchor == 2 && cs.items[0].head == 5);
    assert(wsap_cursors_redo(&cs, doc));
    assert(cs.items[0].anchor == 6 && cs.items[0].head == 11);
    assert(!wsap_cursors_redo(&cs, doc));

    wsap_cursors_free(&cs);
    editor_document_destroy(doc);
}

static void test_movement_and_subwords(void)
{
    struct editor_document *doc =
        doc_with("    hello\n\nhi\n    fooBarBaz\nHTTPServer_ok\n");
    struct wsap_cursors cs;
    assert(wsap_cursors_init(&cs));

    /* Smart line start toggles between first non-blank and column 0. */
    wsap_cursors_set(&cs, 9, 9);
    wsap_cursors_move_line_start(&cs, doc, false);
    assert(cs.items[0].head == 4);
    wsap_cursors_move_line_start(&cs, doc, false);
    assert(cs.items[0].head == 0);
    wsap_cursors_move_line_start(&cs, doc, false);
    assert(cs.items[0].head == 4);
    wsap_cursors_move_line_start_hard(&cs, doc, false);
    assert(cs.items[0].head == 0);
    wsap_cursors_move_line_end(&cs, doc, false);
    assert(cs.items[0].head == 9);

    /* Vertical preferred column survives shorter middle line. */
    wsap_cursors_set(&cs, 7, 7);
    wsap_cursors_move_down(&cs, doc, false); /* "\n" line 1 */
    assert(cs.items[0].head == 10);
    wsap_cursors_move_down(&cs, doc, false); /* "hi" line 2 */
    assert(cs.items[0].head == 13);
    wsap_cursors_move_down(&cs, doc, false); /* "    fooBarBaz" line 3 */
    assert(cs.items[0].head == 21); /* column 7 -> "    foo" */

    /* Page & paragraph movement. */
    wsap_cursors_move_doc_start(&cs, doc, false);
    assert(cs.items[0].head == 0);
    wsap_cursors_move_paragraph_next(&cs, doc, false);
    assert(cs.items[0].head == 11); /* start of "hi" */
    wsap_cursors_move_paragraph_prev(&cs, doc, false);
    assert(cs.items[0].head == 0);
    wsap_cursors_move_page_down(&cs, doc, 3, false);
    assert(cs.items[0].head == 14); /* start of line 3 */
    wsap_cursors_move_page_up(&cs, doc, 2, false);
    assert(cs.items[0].head == 10); /* line 1 */

    /* Subword navigation on camelCase and snake_case + acronym. */
    wsap_cursors_set(&cs, 18, 18); /* "fooBarBaz" */
    wsap_cursors_move_subword_next_start(&cs, doc, false);
    assert(cs.items[0].head == 21); /* "Bar" */
    wsap_cursors_move_subword_next_start(&cs, doc, false);
    assert(cs.items[0].head == 24); /* "Baz" */
    wsap_cursors_move_subword_prev_start(&cs, doc, false);
    assert(cs.items[0].head == 21); /* "Bar" */
    wsap_cursors_move_subword_prev_start(&cs, doc, false);
    assert(cs.items[0].head == 18); /* "foo" */
    wsap_cursors_move_subword_next_end(&cs, doc, false);
    assert(cs.items[0].head == 21);
    wsap_cursors_move_subword_next_end(&cs, doc, false);
    assert(cs.items[0].head == 24);
    wsap_cursors_move_subword_prev_end(&cs, doc, false);
    assert(cs.items[0].head == 21);

    /* "HTTPServer_ok" starts at offset 28. */
    wsap_cursors_set(&cs, 28, 28);
    wsap_cursors_move_subword_next_start(&cs, doc, false);
    assert(cs.items[0].head == 32); /* "Server" */
    wsap_cursors_move_subword_next_start(&cs, doc, false);
    assert(cs.items[0].head == 39); /* "ok" */
    wsap_cursors_move_subword_prev_start(&cs, doc, false);
    assert(cs.items[0].head == 32);

    wsap_cursors_move_doc_end(&cs, doc, false);
    assert(cs.items[0].head == editor_text_length(editor_document_text(doc)));

    wsap_cursors_free(&cs);
    editor_document_destroy(doc);
}

static void test_motion_across_pieces(void)
{
    struct wsap_cursors cs;
    assert(wsap_cursors_init(&cs));
    char bytes[2200];
    memset(bytes, 'A', 512);
    strcpy(bytes + 512, "Server_δ_42\r\n");
    struct editor_document *doc = doc_with(bytes);
    assert(editor_document_replace(doc, 512, 1, "S", 1));
    wsap_cursors_set(&cs, 0, 0);
    wsap_cursors_move_subword_next_start(&cs, doc, true);
    assert(cs.items[0].anchor == 0 && cs.items[0].head == 512);
    wsap_cursors_move_subword_next_end(&cs, doc, false);
    assert(cs.items[0].head == 518);
    wsap_cursors_move_subword_next_start(&cs, doc, false);
    assert(cs.items[0].head == 519);
    wsap_cursors_move_subword_next_start(&cs, doc, false);
    assert(cs.items[0].head == 522);
    wsap_cursors_move_word_prev_start(&cs, doc, false);
    assert(cs.items[0].head == 0);
    wsap_cursors_move_word_next_end(&cs, doc, false);
    assert(cs.items[0].head == 524);
    wsap_cursors_move_subword_prev_end(&cs, doc, false);
    assert(cs.items[0].head == 521);
    editor_document_destroy(doc);

    /* A four-byte character straddles both a block and a piece boundary. */
    memset(bytes, 'x', 1020);
    memcpy(bytes + 1020, "\xf0\x9f\x98\x80\tZ\n", 7);
    memset(bytes + 1027, 'y', 1036);
    bytes[2063] = 0;
    doc = doc_with(bytes);
    assert(editor_document_replace(doc, 1022, 1, "\x98", 1));
    wsap_cursors_set(&cs, 1025, 1025);
    wsap_cursors_move_down(&cs, doc, false);
    assert(cs.items[0].head == 1027 + 1024);
    wsap_cursors_move_up(&cs, doc, false);
    assert(cs.items[0].head == 1025);
    wsap_cursors_set(&cs, 1027 + 1023, 1027 + 1023);
    wsap_cursors_move_up(&cs, doc, false);
    assert(cs.items[0].head == 1024);
    editor_document_destroy(doc);

    memset(bytes, ' ', 513);
    strcpy(bytes + 513, "code\r\n");
    doc = doc_with(bytes);
    assert(editor_document_replace(doc, 300, 1, "\t", 1));
    bytes[300] = '\t';
    wsap_cursors_set(&cs, 516, 516);
    wsap_cursors_move_line_start(&cs, doc, false);
    assert(cs.items[0].head == 513);
    assert(wsap_edit_newline(&cs, doc, NULL, WSAP_NEWLINE_ABOVE));
    assert(cs.items[0].head == 513);
    memmove(bytes + 515, bytes, 520);
    memcpy(bytes + 513, "\r\n", 2);
    assert_doc_eq(doc, bytes);
    editor_document_destroy(doc);

    /* The selection spans two lines, and both ends cross piece boundaries. */
    doc = doc_with("  if (x) {  body\r\n  }\r\n");
    assert(editor_document_replace(doc, 6, 1, "y", 1));
    assert(editor_document_replace(doc, 18, 1, "\t", 1));
    wsap_cursors_set(&cs, 12, 18);
    struct editor_language language = { .indent = "  ", .comments.line = "//" };
    assert(wsap_edit_newline(&cs, doc, &language, WSAP_NEWLINE_HERE));
    assert_doc_eq(doc, "  if (y) {\r\n    \r\n  }\r\n");
    assert(cs.items[0].head == 16);
    editor_document_destroy(doc);
    wsap_cursors_free(&cs);
}

static void test_block_typing(void)
{
    struct editor_language language = { .indent = "    ", .comments.line = "#", .blocks = EDITOR_BLOCKS_PYTHON };
    struct wsap_block_move move = {0};
    struct wsap_cursors cs;
    assert(wsap_cursors_init(&cs));

    /* The keyword crosses a piece boundary and its colon is outside the prefix. */
    char code[4098] = "if a:\r\n    elif ";
    size_t prefix = strlen(code);
    memset(code + prefix, 'x', 4096 - prefix);
    code[4096] = 0;
    struct editor_document *doc = doc_with(code);
    assert(editor_document_replace(doc, 13, 1, "i", 1));
    wsap_cursors_set(&cs, 4096, 4096);
    assert(wsap_edit_type(&cs, doc, &language, ":", 1, &move));
    assert(cs.items[0].head == 4093 && move.length == 4);
    assert(editor_document_undo(doc, NULL));
    assert_doc_eq(doc, code);
    assert(editor_document_redo(doc, NULL));
    memmove(code + 7, code + 11, 4096 - 11);
    strcpy(code + 4092, ":");
    assert_doc_eq(doc, code);
    editor_document_destroy(doc);

    language.blocks = EDITOR_BLOCKS_SHELL;
    move = (struct wsap_block_move){0};
    doc = doc_with("if a; then\n\t  f");
    wsap_cursors_set(&cs, 15, 15);
    assert(wsap_edit_type(&cs, doc, &language, "i", 1, &move));
    assert_doc_eq(doc, "if a; then\nfi");
    assert(wsap_edit_type(&cs, doc, &language, "nd", 2, &move));
    assert_doc_eq(doc, "if a; then\n\t  find");
    assert(!move.length && cs.items[0].head == 18);
    assert(editor_document_undo(doc, NULL));
    assert_doc_eq(doc, "if a; then\nfi");
    editor_document_destroy(doc);

    /* Completions ask for indentation after inserting the word. */
    language.blocks = EDITOR_BLOCKS_LUA;
    move = (struct wsap_block_move){0};
    doc = doc_with("do\n  end)");
    wsap_cursors_set(&cs, 8, 8);
    assert(wsap_edit_type(&cs, doc, &language, NULL, 0, &move));
    assert_doc_eq(doc, "do\nend)");
    assert(cs.items[0].head == 6);
    editor_document_destroy(doc);
    wsap_cursors_free(&cs);
}

static void test_word_and_enclosing_bracket(void)
{
    struct editor_document *doc = doc_with("alpha beta(\"(\") { x[0] }");
    struct wsap_cursors cs;
    assert(wsap_cursors_init(&cs));

    wsap_cursors_move_word_next_start(&cs, doc, false);
    assert(cs.items[0].head == 6); /* "beta" */
    wsap_cursors_move_word_next_end(&cs, doc, false);
    assert(cs.items[0].head == 10);
    wsap_cursors_move_word_prev_start(&cs, doc, false);
    assert(cs.items[0].head == 6);
    wsap_cursors_move_word_prev_end(&cs, doc, false);
    assert(cs.items[0].head == 5);

    /* Inside "{ x[0] }", enclosing bracket jumps to '{' (offset 16), then '}'. */
    wsap_cursors_set(&cs, 18, 18);
    wsap_cursors_move_enclosing_bracket(&cs, doc, false);
    assert(cs.items[0].head == 16);
    wsap_cursors_move_enclosing_bracket(&cs, doc, false);
    assert(cs.items[0].head == 23);

    /* Brackets inside strings do not confuse matching. */
    wsap_cursors_set(&cs, 10, 10); /* '(' */
    wsap_cursors_move_enclosing_bracket(&cs, doc, false);
    assert(cs.items[0].head == 14); /* ')' */

    wsap_cursors_free(&cs);
    editor_document_destroy(doc);
}

static void test_skip_match(void)
{
    struct editor_document *doc = doc_with("one ONE one one");
    struct wsap_cursors cs;
    assert(wsap_cursors_init(&cs));
    assert(wsap_cursors_skip_match(&cs, doc, true, false));
    assert(cs.count == 1 && cs.items[0].anchor == 0 && cs.items[0].head == 3);
    wsap_cursors_set(&cs, 7, 4);
    assert(!wsap_cursors_skip_match(&cs, doc, true, true));
    assert(cs.count == 1 && cs.items[0].anchor == 7 && cs.items[0].head == 4);
    assert(wsap_cursors_skip_match(&cs, doc, true, false));
    assert(cs.count == 1 && cs.items[0].anchor == 11 && cs.items[0].head == 8);

    /* The newest selection can precede an older one in document order. */
    wsap_cursors_set(&cs, 8, 11);
    assert(wsap_cursors_add(&cs, (struct wsap_cursor){0, 3, 0, false}, doc));
    assert(wsap_cursors_skip_match(&cs, doc, true, false));
    assert(cs.count == 2 && cs.primary == 0 && cs.items[0].anchor == 4);
    assert(cs.items[1].anchor == 8 && cs.items[1].head == 11);
    assert(wsap_cursors_skip_match(&cs, doc, false, false));
    assert(wsap_cursors_skip_match(&cs, doc, false, false));
    assert(cs.count == 2 && cs.primary == 1 && cs.items[1].anchor == 12);
    assert(cs.items[0].anchor == 8 && cs.items[0].head == 11);
    assert(wsap_cursors_skip_match(&cs, doc, true, true));
    assert(cs.count == 2 && cs.primary == 0 && cs.items[0].anchor == 0);
    assert(wsap_cursors_select_prev_match(&cs, doc, true));
    assert(!wsap_cursors_skip_match(&cs, doc, false, true));
    assert(cs.count == 3 && cs.primary == 2 && cs.items[2].anchor == 12);
    editor_document_destroy(doc);

    doc = doc_with("aaaaaa");
    wsap_cursors_set(&cs, 1, 2);
    assert(wsap_cursors_add(&cs, (struct wsap_cursor){2, 4, 0, false}, doc));
    assert(wsap_cursors_skip_match(&cs, doc, false, true));
    assert(cs.count == 2 && cs.items[1].anchor == 4 && cs.items[1].head == 6);
    assert(wsap_cursors_skip_match(&cs, doc, true, true));
    assert(cs.count == 2 && cs.items[1].anchor == 2 && cs.items[1].head == 4);
    assert(cs.items[0].anchor == 1 && cs.items[0].head == 2);
    assert(wsap_cursors_add(&cs, (struct wsap_cursor){0}, doc));
    assert(!wsap_cursors_skip_match(&cs, doc, true, true));
    assert(cs.count == 3 && cs.primary == 0 && cs.items[0].head == 0);
    wsap_cursors_free(&cs);
    editor_document_destroy(doc);
}

static void test_multicursor_select_and_edit(void)
{
    struct editor_document *doc = doc_with("foo a\nFoo b\nfoo c\n");
    struct wsap_cursors cs;
    assert(wsap_cursors_init(&cs));

    /* Case-insensitive next match selects word first, then adds matches. */
    assert(wsap_cursors_select_next_match(&cs, doc, false));
    assert(cs.count == 1 && cs.items[0].anchor == 0 && cs.items[0].head == 3);
    assert(wsap_cursors_select_next_match(&cs, doc, false));
    assert(cs.count == 2);
    assert(wsap_cursors_select_next_match(&cs, doc, false));
    assert(cs.count == 3);
    assert(!wsap_cursors_select_next_match(&cs, doc, false));

    /* Multi-cursor replace inserts in descending order keeping sync. */
    assert(wsap_edit_insert(&cs, doc, "barbaz", 6));
    assert_doc_eq(doc, "barbaz a\nbarbaz b\nbarbaz c\n");
    assert(cs.count == 3);
    assert(cs.items[0].head == 6);
    assert(cs.items[1].head == 15);
    assert(cs.items[2].head == 24);

    /* Collapse to primary keeps only one cursor. */
    wsap_cursors_collapse_to_primary(&cs);
    assert(cs.count == 1);

    /* Select all matches case-sensitive, collapse right, then backspace/delete. */
    wsap_cursors_set(&cs, 0, 0);
    assert(wsap_cursors_select_all_matches(&cs, doc, true) == 3);
    wsap_cursors_move_right(&cs, doc, false);
    assert(wsap_edit_backspace(&cs, doc));
    assert_doc_eq(doc, "barba a\nbarba b\nbarba c\n");
    assert(wsap_edit_delete(&cs, doc));
    assert_doc_eq(doc, "barbaa\nbarbab\nbarbac\n");

    /* Add below & add above. */
    wsap_cursors_set(&cs, 0, 0);
    assert(wsap_cursors_add_below(&cs, doc));
    assert(wsap_cursors_add_below(&cs, doc));
    assert(cs.count == 3);
    assert(wsap_edit_insert(&cs, doc, "> ", 2));
    assert_doc_eq(doc, "> barbaa\n> barbab\n> barbac\n");

    wsap_cursors_set(&cs, 12, 12);
    assert(wsap_cursors_add_above(&cs, doc));
    assert(cs.count == 2);

    wsap_cursors_select_all(&cs, doc);
    assert(cs.count == 1 && cs.items[0].anchor == 0);
    assert(cs.items[0].head == editor_text_length(editor_document_text(doc)));

    wsap_cursors_free(&cs);
    editor_document_destroy(doc);
}

static void test_rejected_insert_preserves_cursors(void)
{
    struct wsap_cursors cs;
    assert(wsap_cursors_init(&cs));
    struct editor_document *doc = doc_with("a\xe4\xb8\xad" "b");
    wsap_cursors_set(&cs, UINT64_MAX, 2);
    cs.items[0].preferred_col = 7;
    cs.items[0].has_preferred_col = true;
    uint64_t rev = editor_document_revision(doc);
    /* Rejection must leave both endpoints intact, even when both need clamping. */
    assert(!wsap_edit_insert(&cs, doc, "x", SIZE_MAX));
    assert(cs.count == 1 && cs.primary == 0);
    assert(cs.items[0].anchor == UINT64_MAX && cs.items[0].head == 2);
    assert(cs.items[0].has_preferred_col && cs.items[0].preferred_col == 7);
    assert(editor_document_revision(doc) == rev);
    assert_doc_eq(doc, "a\xe4\xb8\xad" "b");
    assert(wsap_edit_insert(&cs, doc, "x", 1));
    assert_doc_eq(doc, "ax");
    assert(cs.items[0].anchor == 2 && cs.items[0].head == 2 && !cs.items[0].has_preferred_col);
    assert(editor_document_undo(doc, NULL));
    assert_doc_eq(doc, "a\xe4\xb8\xad" "b");
    editor_document_destroy(doc);

    doc = doc_with("abc");
    cs.items[0] = (struct wsap_cursor){2, 2, 7, true};
    cs.items[1] = (struct wsap_cursor){0, 0, 8, true};
    cs.items[2] = (struct wsap_cursor){2, 2, 9, true};
    cs.count = 3;
    cs.primary = 2;
    rev = editor_document_revision(doc);
    /* This length cannot fit in the undo record, even before copying bytes. */
    assert(!wsap_edit_insert(&cs, doc, "x", SIZE_MAX));
    assert_doc_eq(doc, "abc");
    assert(editor_document_revision(doc) == rev);
    assert(cs.count == 3 && cs.primary == 2);
    assert(cs.items[0].head == 2 && cs.items[0].preferred_col == 7);
    assert(cs.items[1].head == 0 && cs.items[1].preferred_col == 8);
    assert(cs.items[2].head == 2 && cs.items[2].preferred_col == 9);
    assert(wsap_edit_insert(&cs, doc, "x", 1));
    assert_doc_eq(doc, "xabxc");
    assert(cs.count == 2 && cs.primary == 1);
    wsap_cursors_free(&cs);
    editor_document_destroy(doc);
}

static void test_insert_batches_and_read_only(void)
{
    struct editor_document *doc;
    struct wsap_cursors cs;
    assert(wsap_cursors_init(&cs));

    /* Mixed empty carets and selections replace or delete only selected text. */
    doc = doc_with("abcdef");
    wsap_cursors_set(&cs, 1, 1);
    assert(wsap_cursors_add(&cs, (struct wsap_cursor){2, 4, 0, false}, doc));
    assert(cs.count == 2);
    assert(wsap_edit_insert(&cs, doc, "XY", 2));
    assert_doc_eq(doc, "aXYbXYef");
    assert(cs.count == 2);
    assert(cs.items[0].anchor == 3 && cs.items[0].head == 3);
    assert(cs.items[1].anchor == 6 && cs.items[1].head == 6);
    editor_document_destroy(doc);

    doc = doc_with("abcdef");
    wsap_cursors_set(&cs, 1, 1);
    assert(wsap_cursors_add(&cs, (struct wsap_cursor){2, 4, 0, false}, doc));
    assert(wsap_cursors_add(&cs, (struct wsap_cursor){4, 4, 0, false}, doc));
    assert(wsap_cursors_add(&cs, (struct wsap_cursor){5, 5, 0, false}, doc));
    assert(cs.count == 4);
    assert(wsap_edit_insert(&cs, doc, NULL, 0));
    assert_doc_eq(doc, "abef");
    assert(cs.count == 3);
    assert(cs.items[0].head == 1 && cs.items[1].head == 2 && cs.items[2].head == 3);
    editor_document_destroy(doc);

    /* An all-empty no-op keeps the typing undo group and revision intact. */
    doc = editor_document_create();
    assert(doc && editor_document_insert(doc, 0, "ab", 2));
    uint64_t rev = editor_document_revision(doc);
    wsap_cursors_set(&cs, 0, 0);
    assert(wsap_cursors_add(&cs, (struct wsap_cursor){2, 2, 0, false}, doc));
    cs.items[0].preferred_col = 3;
    cs.items[0].has_preferred_col = true;
    assert(wsap_edit_insert(&cs, doc, "", 0));
    assert(editor_document_revision(doc) == rev);
    assert(!cs.items[0].has_preferred_col);
    assert(editor_document_insert(doc, 2, "cd", 2));
    assert(editor_document_undo(doc, NULL));
    assert_doc_eq(doc, "");
    editor_document_destroy(doc);

    /* Duplicate, unsorted, and inverted cursors normalize before inserting. */
    doc = doc_with("abc");
    wsap_cursors_set(&cs, 2, 2);
    cs.items[1] = (struct wsap_cursor){0, 0, 0, false};
    cs.items[2] = (struct wsap_cursor){2, 2, 0, false};
    cs.count = 3;
    cs.primary = 0;
    assert(wsap_edit_insert(&cs, doc, "X", 1));
    assert_doc_eq(doc, "XabXc");
    assert(cs.count == 2 && cs.primary == 1);
    assert(cs.items[0].head == 1 && cs.items[1].head == 4);
    editor_document_destroy(doc);

    doc = doc_with("abcd");
    wsap_cursors_set(&cs, 3, 1);
    cs.items[1] = (struct wsap_cursor){0, 0, 0, false};
    cs.items[2] = (struct wsap_cursor){4, 4, 0, false};
    cs.count = 3;
    cs.primary = 0;
    assert(wsap_edit_insert(&cs, doc, "Z", 1));
    assert_doc_eq(doc, "ZaZdZ");
    assert(cs.count == 3);
    assert(cs.items[0].head == 1 && cs.items[1].head == 3 && cs.items[2].head == 5);
    editor_document_destroy(doc);

    /* Single-cursor typing still coalesces into one undo step. */
    doc = doc_with("");
    wsap_cursors_set(&cs, 0, 0);
    assert(wsap_edit_insert(&cs, doc, "a", 1));
    assert(wsap_edit_insert(&cs, doc, "b", 1));
    assert(wsap_edit_insert(&cs, doc, "c", 1));
    assert_doc_eq(doc, "abc");
    assert(editor_document_undo(doc, NULL));
    assert_doc_eq(doc, "");
    assert(!editor_document_undo(doc, NULL));
    assert(editor_document_redo(doc, NULL));
    assert_doc_eq(doc, "abc");
    editor_document_destroy(doc);

    /* A single-cursor insert inside a UTF-8 sequence aligns down and still
     * coalesces consecutive keystrokes into one undo step. */
    doc = doc_with("\xE4\xB8\xAD");
    wsap_cursors_set(&cs, 2, 2);
    assert(wsap_edit_insert(&cs, doc, "x", 1));
    assert_doc_eq(doc, "x\xE4\xB8\xAD");
    assert(cs.count == 1 && cs.items[0].anchor == 1 && cs.items[0].head == 1);
    assert(wsap_edit_insert(&cs, doc, "y", 1));
    assert_doc_eq(doc, "xy\xE4\xB8\xAD");
    assert(editor_document_undo(doc, NULL));
    assert_doc_eq(doc, "\xE4\xB8\xAD");
    assert(editor_document_redo(doc, NULL));
    assert_doc_eq(doc, "xy\xE4\xB8\xAD");
    editor_document_destroy(doc);

    /* More than eight cursors use the heap batch path with one undo step. */
    enum { BATCH = 1000 };
    char *original = malloc(2 * BATCH + 1);
    char *expected = malloc(4 * BATCH + 1);
    assert(original && expected);
    for (size_t i = 0; i < BATCH; ++i) {
        original[2 * i] = 'a';
        original[2 * i + 1] = '\n';
        memcpy(expected + 4 * i, "aXY\n", 4);
    }
    original[2 * BATCH] = '\0';
    expected[4 * BATCH] = '\0';
    doc = doc_with(original);
    assert(wsap_cursors_set_line_ends(&cs, doc, 0, 2 * BATCH - 1));
    cs.items[0].preferred_col = 7;
    cs.items[0].has_preferred_col = true;
    rev = editor_document_revision(doc);
    assert(wsap_edit_insert(&cs, doc, "XY", 2));
    assert(editor_document_revision(doc) == rev + 1);
    assert_doc_eq(doc, expected);
    assert(cs.count == BATCH);
    for (size_t i = 0; i < BATCH; ++i) {
        assert(cs.items[i].anchor == 4 * i + 3 && cs.items[i].head == 4 * i + 3);
        assert(!cs.items[i].has_preferred_col);
    }
    assert(editor_document_undo(doc, NULL));
    assert_doc_eq(doc, original);
    assert(editor_document_redo(doc, NULL));
    assert_doc_eq(doc, expected);
    editor_document_destroy(doc);
    free(original);
    free(expected);

    /* Read-only documents reject multi-cursor inserts without touching state. */
    doc = doc_with("abcd");
    editor_document_set_read_only(doc, true);
    wsap_cursors_set(&cs, 3, 1);
    cs.items[0].preferred_col = 4;
    cs.items[0].has_preferred_col = true;
    cs.items[1] = (struct wsap_cursor){0, 0, 6, true};
    cs.count = 2;
    cs.primary = 0;
    rev = editor_document_revision(doc);
    assert(!wsap_edit_insert(&cs, doc, "x", 1));
    assert(!wsap_edit_insert(&cs, doc, "", 0));
    assert(editor_document_revision(doc) == rev);
    assert_doc_eq(doc, "abcd");
    assert(cs.count == 2 && cs.primary == 0);
    assert(cs.items[0].anchor == 3 && cs.items[0].head == 1);
    assert(cs.items[0].preferred_col == 4 && cs.items[0].has_preferred_col);
    assert(cs.items[1].anchor == 0 && cs.items[1].head == 0);
    assert(cs.items[1].preferred_col == 6 && cs.items[1].has_preferred_col);
    editor_document_destroy(doc);

    /* Multi-byte UTF-8 and CRLF text inserts at every cursor. */
    doc = doc_with("a\xC3\xA9\r\nb");
    wsap_cursors_set(&cs, 3, 3);
    assert(wsap_cursors_add(&cs, (struct wsap_cursor){1, 3, 0, false}, doc));
    assert(cs.count == 2);
    assert(wsap_edit_insert(&cs, doc, "\xC3\xA9\r\n", 4));
    assert_doc_eq(doc, "a\xC3\xA9\r\n\xC3\xA9\r\n\r\nb");
    assert(cs.count == 2);
    assert(cs.items[0].head == 5 && cs.items[1].head == 9);
    editor_document_destroy(doc);

    /* Mid-UTF-8 carets align down before inserting at every cursor. */
    doc = doc_with("\xC3\xA9x");
    wsap_cursors_set(&cs, 1, 1);
    cs.items[1] = (struct wsap_cursor){3, 3, 0, false};
    cs.count = 2;
    cs.primary = 0;
    assert(wsap_edit_insert(&cs, doc, "\xC3\xA9", 2));
    assert_doc_eq(doc, "\xC3\xA9\xC3\xA9x\xC3\xA9");
    assert(cs.count == 2);
    assert(cs.items[0].head == 2 && cs.items[1].head == 7);
    editor_document_destroy(doc);

    wsap_cursors_free(&cs);
}

static void test_line_edits_comments_and_kill_ring(void)
{
    struct editor_document *doc = doc_with("    one\n    two\nthree\n");
    struct wsap_cursors cs;
    assert(wsap_cursors_init(&cs));

    /* Indent and outdent. */
    wsap_cursors_set(&cs, 4, 10);
    assert(wsap_edit_indent(&cs, doc, 2, true));
    assert_doc_eq(doc, "      one\n      two\nthree\n");
    assert(wsap_edit_outdent(&cs, doc, 2, true));
    assert_doc_eq(doc, "    one\n    two\nthree\n");

    /* Line comment toggle on two indented lines. */
    assert(wsap_edit_toggle_line_comment(&cs, doc, "//"));
    assert_doc_eq(doc, "    // one\n    // two\nthree\n");
    assert(wsap_edit_toggle_line_comment(&cs, doc, "//"));
    assert_doc_eq(doc, "    one\n    two\nthree\n");

    /* Block comment toggle. */
    wsap_cursors_set(&cs, 4, 7); /* "one" */
    assert(wsap_edit_toggle_block_comment(&cs, doc, "/*", "*/"));
    assert_doc_eq(doc, "    /* one */\n    two\nthree\n");
    assert(wsap_edit_toggle_block_comment(&cs, doc, "/*", "*/"));
    assert_doc_eq(doc, "    one\n    two\nthree\n");

    /* Move line down/up and duplicate line. */
    wsap_cursors_set(&cs, 4, 4);
    assert(wsap_edit_move_line_down(&cs, doc));
    assert_doc_eq(doc, "    two\n    one\nthree\n");
    assert(wsap_edit_move_line_up(&cs, doc));
    assert_doc_eq(doc, "    one\n    two\nthree\n");
    assert(wsap_edit_duplicate_line_down(&cs, doc));
    assert_doc_eq(doc, "    one\n    one\n    two\nthree\n");
    assert(wsap_edit_delete_line(&cs, doc));
    assert_doc_eq(doc, "    one\n    two\nthree\n");

    /* Join lines. */
    wsap_cursors_set(&cs, 4, 4);
    assert(wsap_edit_join_lines(&cs, doc));
    assert_doc_eq(doc, "    one two\nthree\n");

    /* Transpose. */
    wsap_cursors_set(&cs, 5, 5); /* between 'o' and 'n' */
    assert(wsap_edit_transpose(&cs, doc));
    assert_doc_eq(doc, "    noe two\nthree\n");

    /* Auto-indented newline, newline_above, newline_below. */
    wsap_cursors_set(&cs, 11, 11);
    assert(wsap_edit_newline(&cs, doc, NULL, WSAP_NEWLINE_HERE));
    assert_doc_eq(doc, "    noe two\n    \nthree\n");
    assert(wsap_edit_delete_line(&cs, doc));
    assert_doc_eq(doc, "    noe two\nthree\n");
    wsap_cursors_set(&cs, 4, 4);
    assert(wsap_edit_newline(&cs, doc, NULL, WSAP_NEWLINE_BELOW));
    assert_doc_eq(doc, "    noe two\n    \nthree\n");
    assert(wsap_edit_delete_line(&cs, doc));
    assert_doc_eq(doc, "    noe two\nthree\n");
    wsap_cursors_set(&cs, 4, 4);
    assert(wsap_edit_newline(&cs, doc, NULL, WSAP_NEWLINE_ABOVE));
    assert_doc_eq(doc, "    \n    noe two\nthree\n");
    assert(wsap_edit_delete_line(&cs, doc));
    assert_doc_eq(doc, "    noe two\nthree\n");

    /* Tab & backtab. */
    wsap_cursors_set(&cs, 0, 0);
    assert(wsap_edit_tab(&cs, doc, 4, true));
    assert_doc_eq(doc, "        noe two\nthree\n");
    assert(wsap_edit_backtab(&cs, doc, 4, true));
    assert_doc_eq(doc, "    noe two\nthree\n");

    /* Kill ring cut & yank. */
    struct wsap_kill_ring ring;
    wsap_kill_ring_init(&ring);
    wsap_cursors_set(&cs, 4, 4);
    assert(wsap_edit_cut_to_line_end(&cs, doc, &ring));
    assert_doc_eq(doc, "    \nthree\n");
    size_t klen = 0;
    const char *top = wsap_kill_ring_top(&ring, &klen);
    assert(top != NULL && klen == 7 && memcmp(top, "noe two", 7) == 0);
    assert(wsap_kill_ring_count(&ring) == 1);
    assert(wsap_edit_yank(&cs, doc, &ring));
    assert_doc_eq(doc, "    noe two\nthree\n");
    for (int i = 0; i < WSAP_KILL_RING_CAP + 3; ++i) {
        char item[16];
        int n = snprintf(item, sizeof(item), "k%d", i);
        assert(wsap_kill_ring_push(&ring, item, (size_t)n));
    }
    assert(wsap_kill_ring_count(&ring) == WSAP_KILL_RING_CAP);
    const char *newest = wsap_kill_ring_get(&ring, 0, &klen);
    assert(newest && !strcmp(newest, "k34"));
    const char *oldest = wsap_kill_ring_get(&ring, WSAP_KILL_RING_CAP - 1, &klen);
    assert(oldest && !strcmp(oldest, "k3"));
    assert(wsap_kill_ring_get(&ring, WSAP_KILL_RING_CAP, &klen) == NULL && klen == 0);
    wsap_kill_ring_free(&ring);

    /* Rewrap comment paragraph. */
    struct editor_document *pdoc =
        doc_with("// alpha beta gamma delta epsilon zeta\n");
    wsap_cursors_set(&cs, 5, 5);
    assert(wsap_edit_rewrap(&cs, pdoc, 20));
    assert_doc_eq(pdoc, "// alpha beta gamma\n// delta epsilon\n// zeta\n");
    editor_document_destroy(pdoc);

    /* Delete subword / word / to line start / end. */
    struct editor_document *wdoc = doc_with("fooBarBaz qux\n");
    wsap_cursors_set(&cs, 0, 0);
    assert(wsap_edit_delete_subword_next(&cs, wdoc));
    assert_doc_eq(wdoc, "BarBaz qux\n");
    wsap_cursors_set(&cs, 6, 6);
    assert(wsap_edit_delete_subword_prev(&cs, wdoc));
    assert_doc_eq(wdoc, "Bar qux\n");
    assert(wsap_edit_delete_word_next(&cs, wdoc));
    assert_doc_eq(wdoc, "Bar\n");
    wsap_cursors_set(&cs, 3, 3);
    assert(wsap_edit_delete_word_prev(&cs, wdoc));
    assert_doc_eq(wdoc, "\n");
    editor_document_destroy(wdoc);

    wsap_cursors_free(&cs);
    editor_document_destroy(doc);
}

static void test_delete_word_overlaps(void)
{
    struct wsap_cursors cs;
    assert(wsap_cursors_init(&cs));

    /* Overlapping forward word deletions remove the union once. */
    struct editor_document *doc = doc_with("abcd efgh");
    wsap_cursors_set(&cs, 0, 0);
    assert(wsap_cursors_add(&cs, (struct wsap_cursor){2, 2, 0, false}, doc));
    assert(wsap_edit_delete_word_next(&cs, doc));
    assert_doc_eq(doc, " efgh");
    assert(cs.count == 1 && cs.items[0].anchor == 0 && cs.items[0].head == 0);
    editor_document_destroy(doc);

    doc = doc_with("abcd efgh ijkl");
    wsap_cursors_set(&cs, 0, 0);
    assert(wsap_cursors_add(&cs, (struct wsap_cursor){2, 2, 0, false}, doc));
    assert(wsap_edit_delete_word_next(&cs, doc));
    assert_doc_eq(doc, " efgh ijkl");
    assert(cs.count == 1 && cs.items[0].anchor == 0 && cs.items[0].head == 0);
    editor_document_destroy(doc);

    /* Targets covering a whole word succeed instead of returning false. */
    doc = doc_with("abcd");
    wsap_cursors_set(&cs, 0, 0);
    assert(wsap_cursors_add(&cs, (struct wsap_cursor){2, 2, 0, false}, doc));
    assert(wsap_edit_delete_word_next(&cs, doc));
    assert_doc_eq(doc, "");
    assert(cs.count == 1 && cs.items[0].anchor == 0 && cs.items[0].head == 0);
    editor_document_destroy(doc);

    /* Unsorted backward cursors overlap at the same word boundary. */
    doc = doc_with("efgh abcd");
    wsap_cursors_set(&cs, 9, 9);
    cs.items[1] = (struct wsap_cursor){7, 7, 0, false};
    cs.count = 2;
    cs.primary = 0;
    assert(wsap_edit_delete_word_prev(&cs, doc));
    assert_doc_eq(doc, "efgh ");
    assert(cs.count == 1 && cs.items[0].anchor == 5 && cs.items[0].head == 5);
    editor_document_destroy(doc);

    /* Duplicate carets merge during normalization and delete their shared
     * word target once. */
    doc = doc_with("abcd");
    wsap_cursors_set(&cs, 0, 0);
    cs.items[1] = cs.items[0];
    cs.count = 2;
    cs.primary = 0;
    assert(wsap_edit_delete_word_next(&cs, doc));
    assert_doc_eq(doc, "");
    assert(cs.count == 1 && cs.items[0].anchor == 0 && cs.items[0].head == 0);
    editor_document_destroy(doc);

    /* Overlapping subword targets behave the same way. */
    doc = doc_with("camelCaseWord");
    wsap_cursors_set(&cs, 0, 0);
    assert(wsap_cursors_add(&cs, (struct wsap_cursor){2, 2, 0, false}, doc));
    assert(wsap_edit_delete_subword_next(&cs, doc));
    assert_doc_eq(doc, "CaseWord");
    assert(cs.count == 1 && cs.items[0].anchor == 0 && cs.items[0].head == 0);
    editor_document_destroy(doc);

    doc = doc_with("camelCaseWord");
    wsap_cursors_set(&cs, 2, 2);
    assert(wsap_cursors_add(&cs, (struct wsap_cursor){4, 4, 0, false}, doc));
    assert(wsap_edit_delete_subword_prev(&cs, doc));
    assert_doc_eq(doc, "lCaseWord");
    assert(cs.count == 1 && cs.items[0].anchor == 0 && cs.items[0].head == 0);
    editor_document_destroy(doc);

    /* An empty cursor's target merges with an overlapping selection. */
    doc = doc_with("abcd efgh");
    wsap_cursors_set(&cs, 2, 5);
    assert(wsap_cursors_add(&cs, (struct wsap_cursor){0, 0, 0, false}, doc));
    assert(wsap_edit_delete_word_next(&cs, doc));
    assert_doc_eq(doc, "efgh");
    assert(cs.count == 1 && cs.items[0].anchor == 0 && cs.items[0].head == 0);
    editor_document_destroy(doc);

    doc = doc_with("abcd efgh");
    wsap_cursors_set(&cs, 5, 2);
    assert(wsap_cursors_add(&cs, (struct wsap_cursor){0, 0, 0, false}, doc));
    assert(wsap_edit_delete_word_next(&cs, doc));
    assert_doc_eq(doc, "efgh");
    assert(cs.count == 1 && cs.items[0].anchor == 0 && cs.items[0].head == 0);
    editor_document_destroy(doc);

    doc = doc_with("efgh abcd");
    wsap_cursors_set(&cs, 7, 4);
    assert(wsap_cursors_add(&cs, (struct wsap_cursor){9, 9, 0, false}, doc));
    assert(wsap_edit_delete_word_prev(&cs, doc));
    assert_doc_eq(doc, "efgh");
    assert(cs.count == 1 && cs.items[0].anchor == 4 && cs.items[0].head == 4);
    editor_document_destroy(doc);

    /* A nested selection inside a larger word target preserves the full outer range. */
    doc = doc_with("abcd efgh");
    wsap_cursors_set(&cs, 0, 0);
    assert(wsap_cursors_add(&cs, (struct wsap_cursor){2, 3, 0, false}, doc));
    assert(wsap_edit_delete_word_next(&cs, doc));
    assert_doc_eq(doc, " efgh");
    assert(cs.count == 1 && cs.items[0].anchor == 0 && cs.items[0].head == 0);
    editor_document_destroy(doc);

    doc = doc_with("abcd efgh");
    wsap_cursors_set(&cs, 6, 7);
    assert(wsap_cursors_add(&cs, (struct wsap_cursor){9, 9, 0, false}, doc));
    assert(wsap_edit_delete_word_prev(&cs, doc));
    assert_doc_eq(doc, "abcd ");
    assert(cs.count == 1 && cs.items[0].anchor == 5 && cs.items[0].head == 5);
    editor_document_destroy(doc);

    /* Adjacent touching ranges merge into one contiguous deletion. */
    doc = doc_with("fooBar");
    wsap_cursors_set(&cs, 3, 3);
    assert(wsap_cursors_add(&cs, (struct wsap_cursor){6, 6, 0, false}, doc));
    assert(wsap_edit_delete_subword_prev(&cs, doc));
    assert_doc_eq(doc, "");
    assert(cs.count == 1 && cs.items[0].anchor == 0 && cs.items[0].head == 0);
    editor_document_destroy(doc);

    doc = doc_with("abcd efgh");
    wsap_cursors_set(&cs, 0, 4);
    assert(wsap_cursors_add(&cs, (struct wsap_cursor){4, 9, 0, false}, doc));
    assert(wsap_edit_delete_word_next(&cs, doc));
    assert_doc_eq(doc, "");
    assert(cs.count == 1 && cs.items[0].anchor == 0 && cs.items[0].head == 0);
    editor_document_destroy(doc);

    doc = doc_with("abcd");
    wsap_cursors_set(&cs, 0, 0);
    assert(wsap_cursors_add(&cs, (struct wsap_cursor){4, 4, 0, false}, doc));
    assert(wsap_edit_delete_word_next(&cs, doc));
    assert_doc_eq(doc, "");
    assert(cs.count == 1 && cs.items[0].anchor == 0 && cs.items[0].head == 0);
    editor_document_destroy(doc);

    doc = doc_with("abcd");
    wsap_cursors_set(&cs, 0, 0);
    assert(wsap_cursors_add(&cs, (struct wsap_cursor){0, 4, 0, false}, doc));
    assert(wsap_edit_delete_word_prev(&cs, doc));
    assert_doc_eq(doc, "");
    assert(cs.count == 1 && cs.items[0].anchor == 0 && cs.items[0].head == 0);
    editor_document_destroy(doc);

    /* Primary cursor identity survives merging and shifting, and preferred_col clears. */
    doc = doc_with("abcd efgh ijkl");
    wsap_cursors_set(&cs, 0, 0);
    cs.items[0].preferred_col = 2;
    cs.items[0].has_preferred_col = true;
    assert(wsap_cursors_add(&cs, (struct wsap_cursor){10, 10, 8, true}, doc));
    assert(wsap_cursors_add(&cs, (struct wsap_cursor){2, 2, 5, true}, doc));
    assert(cs.primary == 1);
    assert(wsap_edit_delete_word_next(&cs, doc));
    assert_doc_eq(doc, " efgh ");
    assert(cs.count == 2 && cs.primary == 0);
    assert(cs.items[0].anchor == 0 && cs.items[0].head == 0 && !cs.items[0].has_preferred_col);
    assert(cs.items[1].anchor == 6 && cs.items[1].head == 6 && !cs.items[1].has_preferred_col);
    editor_document_destroy(doc);

    doc = doc_with("abcd efgh ijkl");
    wsap_cursors_set(&cs, 0, 0);
    assert(wsap_cursors_add(&cs, (struct wsap_cursor){2, 2, 0, false}, doc));
    assert(wsap_cursors_add(&cs, (struct wsap_cursor){10, 10, 0, false}, doc));
    assert(cs.primary == 2);
    assert(wsap_edit_delete_word_next(&cs, doc));
    assert_doc_eq(doc, " efgh ");
    assert(cs.count == 2 && cs.primary == 1);
    assert(cs.items[0].anchor == 0 && cs.items[0].head == 0);
    assert(cs.items[1].anchor == 6 && cs.items[1].head == 6);
    editor_document_destroy(doc);

    doc = doc_with("abcd efgh ijkl");
    wsap_cursors_set(&cs, 10, 10);
    cs.items[1] = (struct wsap_cursor){2, 2, 0, false};
    cs.items[2] = (struct wsap_cursor){0, 0, 0, false};
    cs.count = 3;
    cs.primary = 0;
    assert(wsap_edit_delete_word_next(&cs, doc));
    assert_doc_eq(doc, " efgh ");
    assert(cs.count == 2 && cs.primary == 1);
    assert(cs.items[0].anchor == 0 && cs.items[0].head == 0);
    assert(cs.items[1].anchor == 6 && cs.items[1].head == 6);
    editor_document_destroy(doc);

    /* No-op EOF and offset-0 targets coexist with real deletions. */
    doc = doc_with("abcd efgh");
    wsap_cursors_set(&cs, 0, 0);
    assert(wsap_cursors_add(&cs, (struct wsap_cursor){9, 9, 0, false}, doc));
    assert(wsap_edit_delete_word_next(&cs, doc));
    assert_doc_eq(doc, " efgh");
    assert(cs.count == 2);
    assert(cs.items[0].anchor == 0 && cs.items[0].head == 0);
    assert(cs.items[1].anchor == 5 && cs.items[1].head == 5);
    editor_document_destroy(doc);

    doc = doc_with("abcd efgh");
    wsap_cursors_set(&cs, 0, 0);
    assert(wsap_cursors_add(&cs, (struct wsap_cursor){9, 9, 0, false}, doc));
    assert(wsap_edit_delete_word_prev(&cs, doc));
    assert_doc_eq(doc, "abcd ");
    assert(cs.count == 2);
    assert(cs.items[0].anchor == 0 && cs.items[0].head == 0);
    assert(cs.items[1].anchor == 5 && cs.items[1].head == 5);
    editor_document_destroy(doc);

    doc = doc_with("abcd");
    wsap_cursors_set(&cs, 4, 4);
    assert(wsap_edit_delete_word_next(&cs, doc));
    assert_doc_eq(doc, "abcd");
    assert(cs.count == 1 && cs.items[0].head == 4);
    wsap_cursors_set(&cs, 0, 0);
    assert(wsap_edit_delete_word_prev(&cs, doc));
    assert_doc_eq(doc, "abcd");
    assert(cs.count == 1 && cs.items[0].head == 0);
    editor_document_destroy(doc);

    /* Empty documents and NULL arguments behave safely. */
    doc = doc_with("");
    wsap_cursors_set(&cs, 0, 0);
    assert(wsap_edit_delete_word_next(&cs, doc));
    assert(wsap_edit_delete_word_prev(&cs, doc));
    assert_doc_eq(doc, "");
    assert(cs.count == 1 && cs.items[0].head == 0);
    assert(!wsap_edit_delete_word_next(NULL, doc));
    assert(!wsap_edit_delete_word_next(&cs, NULL));
    assert(!wsap_edit_delete_word_prev(NULL, doc));
    assert(!wsap_edit_delete_word_prev(&cs, NULL));
    editor_document_destroy(doc);

    /* A no-op word deletion does not break an active typing undo group or bump revision. */
    doc = editor_document_create();
    assert(doc != NULL);
    assert(editor_document_insert(doc, 0, "ab", 2));
    wsap_cursors_set(&cs, 2, 2);
    cs.items[0].preferred_col = 2;
    cs.items[0].has_preferred_col = true;
    uint64_t rev = editor_document_revision(doc);
    assert(wsap_edit_delete_word_next(&cs, doc));
    assert(editor_document_revision(doc) == rev);
    assert(!cs.items[0].has_preferred_col);
    assert(editor_document_insert(doc, 2, "cd", 2));
    assert(editor_document_undo(doc, NULL));
    assert_doc_eq(doc, "");
    editor_document_destroy(doc);

    /* An empty cursor set normalizes without editing. */
    doc = doc_with("abcd");
    cs.count = 0;
    assert(wsap_edit_delete_word_next(&cs, doc));
    assert_doc_eq(doc, "abcd");
    assert(cs.count == 1 && cs.items[0].head == 0);
    editor_document_destroy(doc);

    /* A past-EOF caret clamps to the end while a real deletion succeeds. */
    doc = doc_with("abcd efgh");
    wsap_cursors_set(&cs, 0, 0);
    cs.items[1] = (struct wsap_cursor){99, 99, 0, false};
    cs.count = 2;
    cs.primary = 1;
    assert(wsap_edit_delete_word_next(&cs, doc));
    assert_doc_eq(doc, " efgh");
    assert(cs.count == 2 && cs.primary == 1);
    assert(cs.items[0].anchor == 0 && cs.items[0].head == 0);
    assert(cs.items[1].anchor == 5 && cs.items[1].head == 5);
    editor_document_destroy(doc);

    /* Mid-UTF-8 carets align before single- and multi-cursor deletions. */
    doc = doc_with("a\xC3\xA9" "bc def");
    wsap_cursors_set(&cs, 2, 2);
    assert(wsap_edit_delete_word_next(&cs, doc));
    assert_doc_eq(doc, "a def");
    assert(cs.count == 1 && cs.items[0].anchor == 1 && cs.items[0].head == 1);
    editor_document_destroy(doc);

    doc = doc_with("a\xC3\xA9" "bc def");
    wsap_cursors_set(&cs, 0, 0);
    assert(wsap_cursors_add(&cs, (struct wsap_cursor){2, 2, 0, false}, doc));
    assert(wsap_edit_delete_word_next(&cs, doc));
    assert_doc_eq(doc, " def");
    assert(cs.count == 1 && cs.items[0].anchor == 0 && cs.items[0].head == 0);
    editor_document_destroy(doc);

    doc = doc_with("def a\xC3\xA9" "bc");
    wsap_cursors_set(&cs, 6, 6);
    assert(wsap_cursors_add(&cs, (struct wsap_cursor){9, 9, 0, false}, doc));
    assert(wsap_edit_delete_word_prev(&cs, doc));
    assert_doc_eq(doc, "def ");
    assert(cs.count == 1 && cs.items[0].anchor == 4 && cs.items[0].head == 4);
    editor_document_destroy(doc);

    /* Cross-line CRLF overlapping targets merge cleanly. */
    doc = doc_with("foo\r\nbar");
    wsap_cursors_set(&cs, 1, 1);
    assert(wsap_cursors_add(&cs, (struct wsap_cursor){5, 5, 0, false}, doc));
    assert(wsap_edit_delete_word_prev(&cs, doc));
    assert_doc_eq(doc, "bar");
    assert(cs.count == 1 && cs.items[0].anchor == 0 && cs.items[0].head == 0);
    editor_document_destroy(doc);

    doc = doc_with("foo\r\nbar");
    wsap_cursors_set(&cs, 0, 0);
    assert(wsap_cursors_add(&cs, (struct wsap_cursor){3, 3, 0, false}, doc));
    assert(wsap_edit_delete_word_next(&cs, doc));
    assert_doc_eq(doc, "");
    assert(cs.count == 1 && cs.items[0].anchor == 0 && cs.items[0].head == 0);
    editor_document_destroy(doc);

    /* More than eight cursors exercise the heap-allocated range path. */
    doc = doc_with("aa bb cc dd ee ff");
    static const uint64_t starts[] = {0, 1, 3, 4, 6, 7, 9, 10, 12, 13, 15, 16};
    wsap_cursors_set(&cs, starts[0], starts[0]);
    for (size_t i = 1; i < sizeof(starts) / sizeof(*starts); ++i) {
        assert(wsap_cursors_add(&cs,
                                (struct wsap_cursor){starts[i], starts[i], 0, false},
                                doc));
    }
    assert(wsap_edit_delete_word_next(&cs, doc));
    assert_doc_eq(doc, "     ");
    assert(cs.count == 6);
    for (size_t i = 0; i < 6; ++i) {
        assert(cs.items[i].anchor == i && cs.items[i].head == i);
    }
    editor_document_destroy(doc);

    /* A failed deletion on a read-only document leaves text and cursors untouched,
     * including when a no-op EOF/offset-0 caret or unsorted cursor is present. */
    doc = doc_with("efgh abcd");
    editor_document_set_read_only(doc, true);
    wsap_cursors_set(&cs, 9, 9);
    cs.items[0].preferred_col = 3;
    cs.items[0].has_preferred_col = true;
    assert(!wsap_edit_delete_word_prev(&cs, doc));
    assert_doc_eq(doc, "efgh abcd");
    assert(cs.count == 1 && cs.items[0].anchor == 9 && cs.items[0].head == 9);
    assert(cs.items[0].preferred_col == 3 && cs.items[0].has_preferred_col);

    wsap_cursors_set(&cs, 7, 2);
    cs.items[0].preferred_col = 4;
    cs.items[0].has_preferred_col = true;
    assert(!wsap_edit_delete_word_next(&cs, doc));
    assert_doc_eq(doc, "efgh abcd");
    assert(cs.count == 1 && cs.items[0].anchor == 7 && cs.items[0].head == 2);
    assert(cs.items[0].preferred_col == 4 && cs.items[0].has_preferred_col);

    /* A trailing EOF caret paired with a real deletion stays untouched on failure. */
    wsap_cursors_set(&cs, 0, 0);
    cs.items[0].preferred_col = 2;
    cs.items[0].has_preferred_col = true;
    assert(wsap_cursors_add(&cs, (struct wsap_cursor){9, 9, 7, true}, doc));
    assert(!wsap_edit_delete_word_next(&cs, doc));
    assert_doc_eq(doc, "efgh abcd");
    assert(cs.count == 2 && cs.primary == 1);
    assert(cs.items[0].anchor == 0 && cs.items[0].head == 0 &&
           cs.items[0].preferred_col == 2 && cs.items[0].has_preferred_col);
    assert(cs.items[1].anchor == 9 && cs.items[1].head == 9 &&
           cs.items[1].preferred_col == 7 && cs.items[1].has_preferred_col);

    /* No-op carets, unsorted cursors, and empty sets stay untouched on read-only documents. */
    wsap_cursors_set(&cs, 9, 9);
    cs.items[0].preferred_col = 5;
    cs.items[0].has_preferred_col = true;
    assert(!wsap_edit_delete_word_next(&cs, doc));
    assert(cs.items[0].preferred_col == 5 && cs.items[0].has_preferred_col);

    wsap_cursors_set(&cs, 0, 0);
    cs.items[0].preferred_col = 6;
    cs.items[0].has_preferred_col = true;
    assert(!wsap_edit_delete_word_prev(&cs, doc));
    assert(cs.items[0].preferred_col == 6 && cs.items[0].has_preferred_col);

    wsap_cursors_set(&cs, 9, 9);
    cs.items[1] = (struct wsap_cursor){0, 0, 1, true};
    cs.count = 2;
    cs.primary = 0;
    assert(!wsap_edit_delete_word_next(&cs, doc));
    assert(cs.count == 2 && cs.primary == 0);
    assert(cs.items[0].head == 9 && cs.items[1].head == 0 && cs.items[1].has_preferred_col);

    cs.count = 0;
    assert(!wsap_edit_delete_word_next(&cs, doc));
    assert(cs.count == 0);
    editor_document_destroy(doc);

    /* All merged deletions undo as one step and bump revision once. */
    doc = doc_with("abcd efgh ijkl");
    wsap_cursors_set(&cs, 0, 0);
    assert(wsap_cursors_add(&cs, (struct wsap_cursor){2, 2, 0, false}, doc));
    rev = editor_document_revision(doc);
    assert(wsap_edit_delete_word_next(&cs, doc));
    assert(editor_document_revision(doc) == rev + 1);
    assert_doc_eq(doc, " efgh ijkl");
    assert(editor_document_undo(doc, NULL));
    assert_doc_eq(doc, "abcd efgh ijkl");
    assert(editor_document_redo(doc, NULL));
    assert_doc_eq(doc, " efgh ijkl");
    editor_document_destroy(doc);

    doc = doc_with("abcd efgh ijkl mnop");
    wsap_cursors_set(&cs, 0, 0);
    assert(wsap_cursors_add(&cs, (struct wsap_cursor){10, 10, 0, false}, doc));
    rev = editor_document_revision(doc);
    assert(wsap_edit_delete_word_next(&cs, doc));
    assert(editor_document_revision(doc) == rev + 1);
    assert_doc_eq(doc, " efgh  mnop");
    assert(cs.count == 2);
    assert(cs.items[0].head == 0 && cs.items[1].head == 6);
    assert(editor_document_undo(doc, NULL));
    assert_doc_eq(doc, "abcd efgh ijkl mnop");
    editor_document_destroy(doc);

    /* Consecutive word deletions remain separate undo steps. */
    doc = doc_with("abcd efgh");
    wsap_cursors_set(&cs, 0, 0);
    assert(wsap_edit_delete_word_next(&cs, doc));
    assert_doc_eq(doc, " efgh");
    assert(wsap_edit_delete_word_next(&cs, doc));
    assert_doc_eq(doc, "");
    assert(editor_document_undo(doc, NULL));
    assert_doc_eq(doc, " efgh");
    assert(editor_document_undo(doc, NULL));
    assert_doc_eq(doc, "abcd efgh");
    editor_document_destroy(doc);

    wsap_cursors_free(&cs);
}

static void test_line_transforms(void)
{
    struct wsap_cursors cs;
    assert(wsap_cursors_init(&cs));
    struct editor_document *doc = doc_with("blue\r\nred\nblue\r\ngreen");
    wsap_cursors_set(&cs, 2, 2);
    assert(wsap_edit_transform_lines(&cs, doc, WSAP_LINES_ASCENDING));
    assert_doc_eq(doc, "blue\r\nblue\ngreen\r\nred");
    assert(cs.items[0].anchor == 2 && cs.items[0].head == 2);
    uint64_t revision = editor_document_revision(doc);
    assert(wsap_edit_transform_lines(&cs, doc, WSAP_LINES_ASCENDING));
    assert(editor_document_revision(doc) == revision);
    assert(editor_document_undo(doc, NULL));
    assert(wsap_edit_transform_lines(&cs, doc, WSAP_LINES_UNIQUE));
    assert_doc_eq(doc, "blue\r\nred\ngreen");
    assert(editor_document_undo(doc, NULL));
    assert_doc_eq(doc, "blue\r\nred\nblue\r\ngreen");
    editor_document_set_read_only(doc, true);
    assert(!wsap_edit_transform_lines(&cs, doc, WSAP_LINES_DESCENDING));
    assert_doc_eq(doc, "blue\r\nred\nblue\r\ngreen");
    editor_document_destroy(doc);

    doc = doc_with("b\na\nx\nc\nunchanged\n");
    wsap_cursors_set(&cs, 4, 0);
    assert(wsap_cursors_add(&cs, (struct wsap_cursor){.anchor = 4, .head = 8}, doc));
    assert(wsap_edit_transform_lines(&cs, doc, WSAP_LINES_ASCENDING));
    assert_doc_eq(doc, "a\nb\nc\nx\nunchanged\n");
    assert(cs.count == 2 && cs.items[0].head == 0 && cs.items[0].anchor == 4);
    assert(cs.items[1].anchor == 4 && cs.items[1].head == 8);
    assert(editor_document_undo(doc, NULL));
    assert_doc_eq(doc, "b\na\nx\nc\nunchanged\n");
    assert(editor_document_redo(doc, NULL));
    assert_doc_eq(doc, "a\nb\nc\nx\nunchanged\n");
    editor_document_destroy(doc);

    doc = doc_with("x\nx\nkeep\ny\ny\n");
    wsap_cursors_set(&cs, 0, 4);
    assert(wsap_cursors_add(&cs, (struct wsap_cursor){.anchor = 13, .head = 9}, doc));
    assert(wsap_edit_transform_lines(&cs, doc, WSAP_LINES_UNIQUE));
    assert_doc_eq(doc, "x\nkeep\ny\n");
    assert(cs.count == 2 && cs.items[0].anchor == 0 && cs.items[0].head == 2);
    assert(cs.items[1].anchor == 9 && cs.items[1].head == 7);
    assert(editor_document_undo(doc, NULL));
    assert_doc_eq(doc, "x\nx\nkeep\ny\ny\n");
    editor_document_destroy(doc);

    doc = doc_with("\nB\nb\n\nB\né\n");
    wsap_cursors_set(&cs, 0, 0);
    assert(wsap_edit_transform_lines(&cs, doc, WSAP_LINES_UNIQUE));
    assert_doc_eq(doc, "\nB\nb\né\n");
    assert(wsap_edit_transform_lines(&cs, doc, WSAP_LINES_DESCENDING));
    assert_doc_eq(doc, "é\nb\nB\n\n");
    editor_document_destroy(doc);
    wsap_cursors_free(&cs);
}

static void test_ide_stores_and_wrap(void)
{
    /* Breakpoints. */
    struct wsap_breakpoints bp;
    wsap_breakpoints_init(&bp);
    assert(wsap_breakpoints_toggle(&bp, 20));
    assert(wsap_breakpoints_toggle(&bp, 5));
    assert(wsap_breakpoints_set_log(&bp, 5, "hit x"));
    assert(wsap_breakpoints_set_condition(&bp, 5, "x > 0"));
    assert(strcmp(wsap_breakpoints_find(&bp, 5)->condition, "x > 0") == 0);
    char too_long[300];
    memset(too_long, 'a', sizeof(too_long) - 1);
    too_long[sizeof(too_long) - 1] = '\0';
    assert(!wsap_breakpoints_set_condition(&bp, 5, too_long));
    assert(wsap_breakpoints_set_condition(&bp, 5, NULL));
    assert(wsap_breakpoints_find(&bp, 5)->condition[0] == '\0');
    assert(!wsap_breakpoints_set_condition(&bp, 99, "true"));
    assert(wsap_breakpoints_set_enabled(&bp, 20, false));
    assert(strcmp(wsap_breakpoints_find(&bp, 5)->log_message, "hit x") == 0);
    assert(!wsap_breakpoints_find(&bp, 20)->enabled);
    uint32_t line = 0;
    assert(wsap_breakpoints_next(&bp, 5, &line) && line == 20);
    assert(wsap_breakpoints_next(&bp, 20, &line) && line == 5);
    assert(wsap_breakpoints_prev(&bp, 5, &line) && line == 20);
    assert(!wsap_breakpoints_toggle(&bp, 5));
    wsap_breakpoints_clear(&bp);
    assert(!wsap_breakpoints_next(&bp, 0, &line));
    wsap_breakpoints_free(&bp);

    /* Inlay hints. */
    struct wsap_inlay_hints hints;
    wsap_inlay_hints_init(&hints);
    assert(wsap_inlay_hints_add(&hints, 3, 12, "int", WSAP_INLAY_TYPE));
    assert(wsap_inlay_hints_add(&hints, 3, 4, "count:", WSAP_INLAY_PARAMETER));
    struct wsap_inlay_hint out[4];
    assert(wsap_inlay_hints_for_line(&hints, 3, out, 4) == 2);
    assert(out[0].byte_col == 4 && out[1].byte_col == 12);
    wsap_inlay_hints_clear(&hints);
    assert(wsap_inlay_hints_for_line(&hints, 3, out, 4) == 0);
    wsap_inlay_hints_free(&hints);

    /* Diff hunks. */
    struct wsap_diff_hunks hunks;
    wsap_diff_hunks_init(&hunks);
    assert(wsap_diff_hunks_add(&hunks, 10, 3, WSAP_DIFF_MODIFIED));
    assert(wsap_diff_hunks_add(&hunks, 2, 1, WSAP_DIFF_ADDED));
    uint8_t dk = 0;
    assert(wsap_diff_hunks_kind_for_line(&hunks, 11, &dk) && dk == WSAP_DIFF_MODIFIED);
    assert(!wsap_diff_hunks_kind_for_line(&hunks, 5, &dk));
    assert(wsap_diff_hunks_next(&hunks, 2, &line) && line == 10);
    assert(wsap_diff_hunks_prev(&hunks, 2, &line) && line == 10);
    wsap_diff_hunks_clear(&hunks);
    assert(!wsap_diff_hunks_next(&hunks, 0, &line));
    wsap_diff_hunks_free(&hunks);

    /* Blame cache. */
    struct wsap_blame_info blame;
    wsap_blame_init(&blame);
    struct wsap_blame_line entry = {
        .line = 7,
        .author = "Ada",
        .hash = "deadbeef",
        .summary = "Fix loop",
        .timestamp = 1700000000,
    };
    assert(wsap_blame_set(&blame, &entry));
    const struct wsap_blame_line *got = wsap_blame_get(&blame, 7);
    assert(got != NULL && strcmp(got->author, "Ada") == 0);
    strcpy(entry.author, "Grace");
    assert(wsap_blame_set(&blame, &entry));
    assert(strcmp(wsap_blame_get(&blame, 7)->author, "Grace") == 0);
    assert(wsap_blame_get(&blame, 8) == NULL);
    wsap_blame_clear(&blame);
    assert(wsap_blame_get(&blame, 7) == NULL);
    wsap_blame_free(&blame);

    /* Snippets. */
    struct wsap_snippets snips;
    struct wsap_cursors cs;
    wsap_snippets_init(&snips);
    assert(wsap_cursors_init(&cs));
    struct wsap_tabstop stops[3] = {
        {10, 12, 0},
        {0, 3, 1},
        {5, 8, 2},
    };
    assert(wsap_snippets_start(&snips, stops, 3, &cs));
    assert(cs.items[0].anchor == 0 && cs.items[0].head == 3);
    wsap_snippets_adjust_edit(&snips, 0, 3, 5);
    assert(wsap_snippets_next(&snips, &cs));
    assert(cs.items[0].anchor == 7 && cs.items[0].head == 10);
    assert(wsap_snippets_prev(&snips, &cs));
    assert(cs.items[0].anchor == 0 && cs.items[0].head == 5);
    assert(wsap_snippets_next(&snips, &cs));
    assert(wsap_snippets_next(&snips, &cs));
    assert(cs.items[0].anchor == 12 && cs.items[0].head == 14);
    assert(!wsap_snippets_next(&snips, &cs));
    assert(!snips.active);
    wsap_cursors_free(&cs);
    wsap_snippets_free(&snips);

    /* Soft-wrap helper. */
    const char *sample = "hello world foo\xC3\xA9" "bar";
    struct wsap_wrap_seg segs[8];
    size_t n = wsap_wrap_line(sample, strlen(sample), 10, 4, segs, 8);
    assert(n >= 2);
    assert(segs[0].byte_start == 0);
    assert(segs[n - 1].byte_start + segs[n - 1].byte_len == strlen(sample));
    assert(wsap_wrap_line("", 0, 10, 4, segs, 8) == 1);
    assert(wsap_wrap_line("abcdef", 6, 0, 4, segs, 8) == 1);
}

static size_t read_gaps(const void *data, uint32_t line, struct wsap_line_gap out[WSAP_LINE_GAPS_MAX])
{
    const struct wsap_line_gap *gaps = data;
    size_t count = 0;
    while (!line && count < 4 && gaps[count].columns > 0.0f) {
        out[count] = gaps[count];
        count++;
    }
    return count;
}

static void check_gaps(const char *line, const struct wsap_line_gap gaps[4])
{
    char text[256];
    snprintf(text, sizeof(text), "%s\n%080d\n", line, 0);
    struct editor_document *doc = doc_with(text);
    const struct editor_text *source = editor_document_text(doc);
    const struct wsap_line_gaps reader = { read_gaps, gaps };
    uint64_t end = strlen(line), last = wsap_visible_column(&reader, source, end);
    struct wsap_cursors cs;
    assert(wsap_cursors_init(&cs));
    cs.gaps = reader;
    for (uint64_t column = 0; column < last + 5; column++) {
        uint64_t at = wsap_offset_at_visible_column(&reader, source, 0, column);
        uint64_t seen = wsap_visible_column(&reader, source, at);
        uint64_t distance = seen > column ? seen - column : column - seen;
        assert(at <= end && ((unsigned char)line[at] & 0xC0) != 0x80);
        for (uint64_t other = 0; other <= end; other++) {
            if (((unsigned char)line[other] & 0xC0) == 0x80) continue;
            uint64_t x = wsap_visible_column(&reader, source, other);
            assert((x > column ? x - column : column - x) >= distance);
        }
        /* Moving away and back returns to the same place. */
        wsap_cursors_set(&cs, end + 1 + column, end + 1 + column);
        wsap_cursors_move_up(&cs, doc, false);
        assert(cs.items[0].head == at);
        wsap_cursors_move_down(&cs, doc, false);
        assert(cs.items[0].head == end + 1 + column);
    }
    wsap_cursors_free(&cs);
    editor_document_destroy(doc);
}

static void test_line_gaps(void)
{
    check_gaps("ids = list(x)", (struct wsap_line_gap[4]){ { 3, 11.4f, false } });
    check_gaps("run(x, y)", (struct wsap_line_gap[4]){ { 4, 6.3f, true }, { 7, 6.3f, true } });
    check_gaps("a\xC3\xA9 = f(\xC3\xA9, 1)", (struct wsap_line_gap[4]){ { 3, 7.7f, false }, { 8, 4.5f, true } });
    check_gaps("ab", (struct wsap_line_gap[4]){ { 0, 5.0f, true }, { 1, 3.0f, false }, { 1, 4.0f, true }, { 2, 9.0f, false } });
    check_gaps("ab", (struct wsap_line_gap[4]){ { 0, 5.0f, false }, { 1, 0.4f, false }, { 2, 0.4f, false } });
    check_gaps("", (struct wsap_line_gap[4]){ { 0, 8.0f, false } });
}

/* Marks a selection in the text: '[' at its anchor and '|' at its head. */
static void check_state(const struct editor_document *doc, const struct wsap_cursors *cs, const char *expected)
{
    size_t length = 0;
    char *text = editor_text_dup(editor_document_text(doc), &length), marked[256];
    assert(text && length + 2 < sizeof(marked) && cs->count == 1);
    size_t n = 0;
    for (size_t i = 0; i <= length; ++i) {
        if (i == cs->items[0].anchor && !wsap_cursor_empty(cs->items[0])) marked[n++] = '[';
        if (i == cs->items[0].head) marked[n++] = '|';
        if (i < length) marked[n++] = text[i];
    }
    marked[n] = '\0';
    if (strcmp(marked, expected)) fprintf(stderr, "got      [%s]\nexpected [%s]\n", marked, expected);
    assert(!strcmp(marked, expected));
    free(text);
}

static struct editor_document *marked_doc(struct wsap_cursors *cs, const char *marked)
{
    char text[256];
    size_t n = 0, anchor = SIZE_MAX, head = 0;
    for (; *marked; ++marked) {
        if (*marked == '[') anchor = n;
        else if (*marked == '|') head = n;
        else text[n++] = *marked;
    }
    text[n] = '\0';
    wsap_cursors_set(cs, anchor == SIZE_MAX ? head : anchor, head);
    return doc_with(text);
}

static void test_move_lines(void)
{
    static const struct {
        const char *before, *up, *down;
    } cases[] = {
        /* Whole lines, as Visual line mode and Shift+Down select them. */
        {"a\nb\n[c\nd\n|e\nf\n", "a\n[c\nd\n|b\ne\nf\n", "a\nb\ne\n[c\nd\n|f\n"},
        {"a\nb\n|c\nd\n[e\nf\n", "a\n|c\nd\n[b\ne\nf\n", "a\nb\ne\n|c\nd\n[f\n"},
        {"a\nb[b\nc|c\nd\n", "b[b\nc|c\na\nd\n", "a\nd\nb[b\nc|c\n"},
        {"a\nb|b\nc\n", "b|b\na\nc\n", "a\nc\nb|b\n"},
        /* The last line has no line break. */
        {"a\n[b\n|c", "[b\n|a\nc", "a\nc\n[b|"},
        {"a\n[b|", "[b|\na", "a\n[b|"},
        {"[a\n|b\r\nc", "[a\n|b\r\nc", "b\n[a\r\n|c"},
        {"\n[a\n|\n", "[a\n|\n\n", "\n\n[a\n|"},
    };
    struct wsap_cursors cs;
    assert(wsap_cursors_init(&cs));
    for (size_t i = 0; i < sizeof(cases) / sizeof(*cases); ++i) {
        for (int down = 0; down < 2; ++down) {
            struct editor_document *doc = marked_doc(&cs, cases[i].before);
            char *text = editor_text_dup(editor_document_text(doc), NULL);
            const char *expected = down ? cases[i].down : cases[i].up;
            assert(down ? wsap_edit_move_line_down(&cs, doc) : wsap_edit_move_line_up(&cs, doc));
            check_state(doc, &cs, expected);
            if (strcmp(expected, cases[i].before)) {
                assert(editor_document_undo(doc, NULL));
                assert_doc_eq(doc, text);
            }
            free(text);
            editor_document_destroy(doc);
        }
    }
    /* Copies of whole lines select one copy. */
    struct editor_document *doc = marked_doc(&cs, "a\n[b\nc\n|d\n");
    assert(wsap_edit_duplicate_line_up(&cs, doc));
    check_state(doc, &cs, "a\n[b\nc\n|b\nc\nd\n");
    assert(wsap_edit_duplicate_line_down(&cs, doc));
    check_state(doc, &cs, "a\nb\nc\n[b\nc\n|b\nc\nd\n");
    editor_document_destroy(doc);
    wsap_cursors_free(&cs);
}

/* One command is one undo step, whatever number of lines or cursors it has. */
static void test_undo_steps(void)
{
    struct wsap_cursors cs;
    assert(wsap_cursors_init(&cs));
    for (int i = 0; i < 6; ++i) {
        struct editor_document *doc = doc_with("a b\nc d\ne f\n");
        wsap_cursors_set(&cs, 0, 9);
        if (i > 2) {
            wsap_cursors_set(&cs, 1, 1);
            assert(wsap_cursors_add(&cs, (struct wsap_cursor){5, 5, 0, false}, doc));
            assert(wsap_cursors_add(&cs, (struct wsap_cursor){9, 9, 0, false}, doc));
        }
        assert(i == 0 ? wsap_edit_indent(&cs, doc, 4, true)
               : i == 1 ? wsap_edit_toggle_line_comment(&cs, doc, "//")
               : i == 2 ? wsap_edit_join_lines(&cs, doc)
               : i == 3 ? wsap_edit_insert(&cs, doc, "x", 1)
               : i == 4 ? wsap_edit_backspace(&cs, doc)
                        : wsap_edit_delete_to_line_end(&cs, doc));
        assert(editor_document_undo(doc, NULL));
        assert_doc_eq(doc, "a b\nc d\ne f\n");
        assert(editor_document_redo(doc, NULL) && editor_document_undo(doc, NULL));
        assert_doc_eq(doc, "a b\nc d\ne f\n");
        editor_document_destroy(doc);
    }
    wsap_cursors_free(&cs);
}

static struct editor_document *folded_doc(struct wsap_cursors *cs, const char *marked,
                                          uint32_t start, uint32_t end)
{
    struct editor_document *doc = marked_doc(cs, marked);
    editor_folds_track(cs->folds, doc);
    editor_folds_remove(cs->folds, 0, UINT32_MAX, false);
    assert(editor_folds_add(cs->folds, start, end, NULL));
    return doc;
}

static void test_collapsed_sections(void)
{
    static const struct {
        void (*move)(struct wsap_cursors *, const struct editor_document *, bool);
        const char *before, *after;
    } moves[] = {
        {wsap_cursors_move_down, "aa\nb|b {\n  c\n}\ndd\n", "aa\nbb {\n  c\n}\nd|d\n"},
        {wsap_cursors_move_up, "aa\nbb {\n  c\n}\nd|d\n", "aa\nb|b {\n  c\n}\ndd\n"},
        {wsap_cursors_move_right, "aa\nbb {|\n  c\n}\ndd\n", "aa\nbb {\n  c\n}\n|dd\n"},
        {wsap_cursors_move_left, "aa\nbb {\n  c\n}\n|dd\n", "aa\nbb {|\n  c\n}\ndd\n"},
        {wsap_cursors_move_word_next_end, "aa\nbb {|\n  c\n}\ndd\n", "aa\nbb {\n  c\n}\ndd|\n"},
        {wsap_cursors_move_word_prev_start, "aa\nbb {\n  c\n}\n|dd\n", "aa\nbb |{\n  c\n}\ndd\n"},
        /* Nothing is visible after the section, or before it. */
        {wsap_cursors_move_right, "aa\nbb {|\n  c\n}", "aa\nbb {|\n  c\n}"},
        {wsap_cursors_move_down, "aa\nbb| {\n  c\n}", "aa\nbb| {\n  c\n}"},
        {wsap_cursors_move_doc_end, "a|a\nbb {\n  c\n}", "aa\nbb {|\n  c\n}"},
        {wsap_cursors_move_doc_end, "a|a\nbb {\n  c\n}\n", "aa\nbb {\n  c\n}\n|"},
    };
    struct wsap_cursors cs;
    assert(wsap_cursors_init(&cs));
    cs.folds = editor_folds_create();
    for (size_t i = 0; i < sizeof(moves) / sizeof(*moves); ++i) {
        struct editor_document *doc = folded_doc(&cs, moves[i].before, 1, 3);
        moves[i].move(&cs, doc, false);
        check_state(doc, &cs, moves[i].after);
        editor_document_destroy(doc);
    }

    /* The header line moves with all of its section, and a neighbor section is
     * one step. The fold goes along, and stays at its text on undo. */
    struct editor_document *doc = folded_doc(&cs, "a\nb|{\nc\n}\nd\ne\n", 1, 3);
    assert(wsap_edit_move_line_down(&cs, doc));
    check_state(doc, &cs, "a\nd\nb|{\nc\n}\ne\n");
    assert(editor_folds_count(cs.folds) == 1 && editor_folds_starting(cs.folds, 2, NULL));
    assert(wsap_edit_move_line_up(&cs, doc) && wsap_edit_move_line_up(&cs, doc));
    check_state(doc, &cs, "b|{\nc\n}\na\nd\ne\n");
    uint32_t end = 0;
    assert(editor_folds_starting(cs.folds, 0, &end) && end == 2);
    assert(editor_document_undo(doc, NULL));
    assert_doc_eq(doc, "a\nb{\nc\n}\nd\ne\n");
    assert(editor_folds_starting(cs.folds, 1, &end) && end == 3);
    wsap_cursors_set(&cs, 0, 0);
    assert(wsap_edit_move_line_down(&cs, doc));
    check_state(doc, &cs, "b{\nc\n}\n|a\nd\ne\n");
    assert(editor_folds_starting(cs.folds, 0, &end) && end == 2);
    assert(wsap_edit_move_line_up(&cs, doc));
    check_state(doc, &cs, "|a\nb{\nc\n}\nd\ne\n");
    assert(editor_folds_starting(cs.folds, 1, &end) && end == 3);
    /* Whole lines include the hidden ones. */
    wsap_cursors_set(&cs, 3, 3);
    assert(wsap_edit_duplicate_line_down(&cs, doc));
    assert_doc_eq(doc, "a\nb{\nc\n}\nb{\nc\n}\nd\ne\n");
    wsap_cursors_set(&cs, 3, 3);
    assert(wsap_edit_delete_line(&cs, doc));
    check_state(doc, &cs, "a\n|b{\nc\n}\nd\ne\n");
    assert(!editor_folds_count(cs.folds));
    editor_document_destroy(doc);
    editor_folds_destroy(cs.folds);
    wsap_cursors_free(&cs);
}

static void test_delete_overlaps_and_read_only(void)
{
    struct wsap_cursors cs;
    assert(wsap_cursors_init(&cs));

    /* Backspace with an empty caret touching the end of an earlier selection. */
    struct editor_document *doc = doc_with("ab");
    wsap_cursors_set(&cs, 0, 1);
    assert(wsap_cursors_add(&cs, (struct wsap_cursor){1, 1, 0, false}, doc));
    assert(wsap_edit_backspace(&cs, doc));
    assert_doc_eq(doc, "b");
    assert(cs.count == 1 && cs.items[0].anchor == 0 && cs.items[0].head == 0);
    editor_document_destroy(doc);

    /* Forward delete with an empty caret touching the start of a later selection. */
    doc = doc_with("abc");
    wsap_cursors_set(&cs, 1, 1);
    assert(wsap_cursors_add(&cs, (struct wsap_cursor){1, 2, 0, false}, doc));
    assert(wsap_edit_delete(&cs, doc));
    assert_doc_eq(doc, "ac");
    assert(cs.count == 1 && cs.items[0].anchor == 1 && cs.items[0].head == 1);
    editor_document_destroy(doc);

    /* Delete to line start with a touching selection and empty caret. */
    doc = doc_with("abcd");
    wsap_cursors_set(&cs, 0, 2);
    assert(wsap_cursors_add(&cs, (struct wsap_cursor){2, 2, 0, false}, doc));
    assert(wsap_edit_delete_to_line_start(&cs, doc));
    assert_doc_eq(doc, "cd");
    assert(cs.count == 1 && cs.items[0].anchor == 0 && cs.items[0].head == 0);
    editor_document_destroy(doc);

    /* Two empty carets on the same line merge instead of failing past EOF. */
    doc = doc_with("abcd");
    wsap_cursors_set(&cs, 2, 2);
    assert(wsap_cursors_add(&cs, (struct wsap_cursor){4, 4, 0, false}, doc));
    assert(wsap_edit_delete_to_line_start(&cs, doc));
    assert_doc_eq(doc, "");
    assert(cs.count == 1 && cs.items[0].anchor == 0 && cs.items[0].head == 0);
    editor_document_destroy(doc);

    /* Delete to line end with touching selection and empty caret. */
    doc = doc_with("abcdef");
    wsap_cursors_set(&cs, 1, 1);
    assert(wsap_cursors_add(&cs, (struct wsap_cursor){1, 4, 0, false}, doc));
    assert(wsap_edit_delete_to_line_end(&cs, doc));
    assert_doc_eq(doc, "a");
    assert(cs.count == 1 && cs.items[0].anchor == 1 && cs.items[0].head == 1);
    editor_document_destroy(doc);

    /* Delete/cut to line end across a line break touching an earlier caret. */
    doc = doc_with("abc\ndef");
    wsap_cursors_set(&cs, 2, 2);
    assert(wsap_cursors_add(&cs, (struct wsap_cursor){2, 4, 0, false}, doc));
    struct wsap_kill_ring ring;
    wsap_kill_ring_init(&ring);
    assert(wsap_edit_cut_to_line_end(&cs, doc, &ring));
    assert_doc_eq(doc, "abdef");
    size_t klen = 0;
    const char *killed = wsap_kill_ring_top(&ring, &klen);
    assert(killed && klen == 2 && memcmp(killed, "c\n", 2) == 0);
    assert(cs.count == 1 && cs.items[0].anchor == 2 && cs.items[0].head == 2);
    editor_document_destroy(doc);

    /* No-op edits must not split an active typing undo group or bump revision. */
    doc = editor_document_create();
    assert(doc && editor_document_insert(doc, 0, "ab", 2));
    uint64_t rev = editor_document_revision(doc);
    wsap_cursors_set(&cs, 0, 0);
    assert(wsap_edit_backspace(&cs, doc));
    assert(wsap_edit_delete_to_line_start(&cs, doc));
    assert(wsap_edit_insert(&cs, doc, "", 0));
    wsap_cursors_set(&cs, 2, 2);
    assert(wsap_edit_delete(&cs, doc));
    assert(wsap_edit_delete_to_line_end(&cs, doc));
    assert(editor_document_revision(doc) == rev);
    assert(editor_document_insert(doc, 2, "cd", 2));
    assert(editor_document_undo(doc, NULL));
    assert_doc_eq(doc, "");
    editor_document_destroy(doc);

    /* Read-only documents reject all delete and line edits before mutating cursors or undo. */
    doc = editor_document_create();
    assert(doc && editor_document_insert(doc, 0, "ab", 2));
    editor_document_set_read_only(doc, true);
    wsap_cursors_set(&cs, 1, 1);
    cs.items[0].preferred_col = 3;
    cs.items[0].has_preferred_col = true;
    assert(!wsap_edit_backspace(&cs, doc));
    assert(!wsap_edit_delete(&cs, doc));
    assert(!wsap_edit_delete_to_line_start(&cs, doc));
    assert(!wsap_edit_cut_to_line_end(&cs, doc, &ring));
    assert(!wsap_edit_insert(&cs, doc, "x", 1));
    assert(!wsap_edit_delete_line(&cs, doc));
    assert(!wsap_edit_newline(&cs, doc, NULL, WSAP_NEWLINE_HERE));
    struct wsap_block_move move = {.length = 2, .revision = 99};
    assert(!wsap_edit_type(&cs, doc, NULL, "x", 1, &move));
    assert(move.length == 2 && move.revision == 99);
    assert(!wsap_edit_indent(&cs, doc, 4, true));
    assert(!wsap_edit_outdent(&cs, doc, 4, true));
    assert(!wsap_edit_tab(&cs, doc, 4, true));
    assert(!wsap_edit_move_line_up(&cs, doc));
    assert(!wsap_edit_move_line_down(&cs, doc));
    assert(!wsap_edit_duplicate_line_up(&cs, doc));
    assert(!wsap_edit_duplicate_line_down(&cs, doc));
    assert(!wsap_edit_join_lines(&cs, doc));
    assert(!wsap_edit_rewrap(&cs, doc, 20));
    assert(!wsap_edit_transpose(&cs, doc));
    assert(!wsap_edit_toggle_line_comment(&cs, doc, "//"));
    assert(!wsap_edit_toggle_block_comment(&cs, doc, "/*", "*/"));
    assert(cs.items[0].preferred_col == 3 && cs.items[0].has_preferred_col);
    assert(wsap_kill_ring_count(&ring) == 1);
    editor_document_set_read_only(doc, false);
    assert(editor_document_insert(doc, 2, "cd", 2));
    assert(editor_document_undo(doc, NULL));
    assert_doc_eq(doc, "");
    editor_document_destroy(doc);

    /* Try wrap and set line ends. */
    doc = doc_with("aa\nbb\ncc");
    assert(wsap_cursors_set_line_ends(&cs, doc, 1, 7));
    assert(cs.count == 3 && cs.primary == 2);
    assert(cs.items[0].head == 2 && cs.items[1].head == 5 && cs.items[2].head == 8);
    wsap_cursors_set(&cs, 0, 2);
    assert(wsap_edit_try_wrap(&cs, doc, '('));
    assert_doc_eq(doc, "(aa)\nbb\ncc");
    editor_document_destroy(doc);

    wsap_kill_ring_free(&ring);
    wsap_cursors_free(&cs);
}

static void test_batched_edits(void)
{
    struct wsap_cursors cs;
    assert(wsap_cursors_init(&cs));
    struct editor_document *doc;
    uint64_t rev;

    /* Multi-cursor newline: exact text, carets, one revision, one undo step. */
    doc = doc_with("  a\n  b\n");
    wsap_cursors_set(&cs, 3, 3);
    assert(wsap_cursors_add(&cs, (struct wsap_cursor){7, 7, 0, false}, doc));
    assert(cs.count == 2);
    rev = editor_document_revision(doc);
    assert(wsap_edit_newline(&cs, doc, NULL, WSAP_NEWLINE_HERE));
    assert(editor_document_revision(doc) == rev + 1);
    assert_doc_eq(doc, "  a\n  \n  b\n  \n");
    assert(cs.count == 2);
    assert(cs.items[0].anchor == 6 && cs.items[0].head == 6);
    assert(cs.items[1].anchor == 13 && cs.items[1].head == 13);
    assert(editor_document_undo(doc, NULL));
    assert_doc_eq(doc, "  a\n  b\n");
    assert(editor_document_redo(doc, NULL));
    assert_doc_eq(doc, "  a\n  \n  b\n  \n");
    editor_document_destroy(doc);

    /* Multi-cursor soft tab. */
    doc = doc_with("a\nb\n");
    wsap_cursors_set(&cs, 0, 0);
    assert(wsap_cursors_add(&cs, (struct wsap_cursor){2, 2, 0, false}, doc));
    rev = editor_document_revision(doc);
    assert(wsap_edit_tab(&cs, doc, 4, true));
    assert(editor_document_revision(doc) == rev + 1);
    assert_doc_eq(doc, "    a\n    b\n");
    assert(cs.count == 2);
    assert(cs.items[0].anchor == 4 && cs.items[0].head == 4);
    assert(cs.items[1].anchor == 10 && cs.items[1].head == 10);
    assert(editor_document_undo(doc, NULL));
    assert_doc_eq(doc, "a\nb\n");
    assert(editor_document_redo(doc, NULL));
    assert_doc_eq(doc, "    a\n    b\n");
    editor_document_destroy(doc);

    /* Multi-cursor transpose. */
    doc = doc_with("abcd\nefgh\n");
    wsap_cursors_set(&cs, 2, 2);
    assert(wsap_cursors_add(&cs, (struct wsap_cursor){7, 7, 0, false}, doc));
    rev = editor_document_revision(doc);
    assert(wsap_edit_transpose(&cs, doc));
    assert(editor_document_revision(doc) == rev + 1);
    assert_doc_eq(doc, "acbd\negfh\n");
    assert(cs.items[0].anchor == 3 && cs.items[0].head == 3);
    assert(cs.items[1].anchor == 8 && cs.items[1].head == 8);
    assert(editor_document_undo(doc, NULL));
    assert_doc_eq(doc, "abcd\nefgh\n");
    assert(editor_document_redo(doc, NULL));
    assert_doc_eq(doc, "acbd\negfh\n");
    editor_document_destroy(doc);

    /* Multi-cursor block comment wrap, exact forward selections. */
    doc = doc_with("alpha\nbeta\n");
    wsap_cursors_set(&cs, 5, 0);
    assert(wsap_cursors_add(&cs, (struct wsap_cursor){6, 10, 0, false}, doc));
    rev = editor_document_revision(doc);
    assert(wsap_edit_toggle_block_comment(&cs, doc, "/*", "*/"));
    assert(editor_document_revision(doc) == rev + 1);
    assert_doc_eq(doc, "/* alpha */\n/* beta */\n");
    assert(cs.count == 2);
    assert(cs.items[0].anchor == 0 && cs.items[0].head == 11);
    assert(cs.items[1].anchor == 12 && cs.items[1].head == 22);
    assert(editor_document_undo(doc, NULL));
    assert_doc_eq(doc, "alpha\nbeta\n");
    assert(editor_document_redo(doc, NULL));
    assert_doc_eq(doc, "/* alpha */\n/* beta */\n");
    editor_document_destroy(doc);

    /* Read-only documents leave every cursor field and revision untouched. */
    for (int op = 0; op < 4; ++op) {
        doc = doc_with("abc\ndef\n");
        editor_document_set_read_only(doc, true);
        wsap_cursors_set(&cs, 7, 1);
        cs.items[0].preferred_col = 9;
        cs.items[0].has_preferred_col = true;
        cs.items[1] = (struct wsap_cursor){4, 4, 8, true};
        cs.count = 2;
        cs.primary = 1;
        rev = editor_document_revision(doc);
        bool ok = op == 0 ? wsap_edit_newline(&cs, doc, NULL, WSAP_NEWLINE_HERE)
                : op == 1 ? wsap_edit_tab(&cs, doc, 4, true)
                : op == 2 ? wsap_edit_transpose(&cs, doc)
                          : wsap_edit_toggle_block_comment(&cs, doc, "/*", "*/");
        assert(!ok);
        assert(editor_document_revision(doc) == rev);
        assert_doc_eq(doc, "abc\ndef\n");
        assert(cs.count == 2 && cs.primary == 1);
        assert(cs.items[0].anchor == 7 && cs.items[0].head == 1);
        assert(cs.items[0].preferred_col == 9 && cs.items[0].has_preferred_col);
        assert(cs.items[1].anchor == 4 && cs.items[1].head == 4);
        assert(cs.items[1].preferred_col == 8 && cs.items[1].has_preferred_col);
        editor_document_destroy(doc);
    }

    /* More than eight cursors use the heap batch path for every operation. */
    enum { MANY = 12 };
    char original[6 * MANY + 1];
    char expected[12 * MANY + 1];
    for (int op = 0; op < 4; ++op) {
        const char *in_line = op == 0 || op == 1 ? "abc\n" : op == 2 ? "abcd\n" : "alpha\n";
        const char *out_line = op == 0 ? "\nabc\n"
                              : op == 1 ? "    abc\n"
                              : op == 2 ? "acbd\n"
                                        : "/* alpha */\n";
        size_t in_unit = strlen(in_line), out_unit = strlen(out_line);
        for (size_t i = 0; i < MANY; ++i) {
            memcpy(original + i * in_unit, in_line, in_unit);
            memcpy(expected + i * out_unit, out_line, out_unit);
        }
        original[in_unit * MANY] = '\0';
        expected[out_unit * MANY] = '\0';
        doc = doc_with(original);
        size_t offset = op == 2 ? 2u : 0u;
        wsap_cursors_set(&cs, offset, offset);
        for (size_t i = 1; i < MANY; ++i) {
            uint64_t at = in_unit * i + offset;
            assert(wsap_cursors_add(&cs, (struct wsap_cursor){at, at, 0, false}, doc));
        }
        if (op == 3) {
            for (size_t i = 0; i < MANY; ++i) {
                struct wsap_cursor cur = {in_unit * i + 5, in_unit * i, 0, false};
                if (i == 0) wsap_cursors_set(&cs, cur.anchor, cur.head);
                else assert(wsap_cursors_add(&cs, cur, doc));
            }
        }
        assert(cs.count == MANY);
        rev = editor_document_revision(doc);
        bool ok = op == 0 ? wsap_edit_newline(&cs, doc, NULL, WSAP_NEWLINE_HERE)
                  : op == 1 ? wsap_edit_tab(&cs, doc, 4, true)
                  : op == 2 ? wsap_edit_transpose(&cs, doc)
                            : wsap_edit_toggle_block_comment(&cs, doc, "/*", "*/");
        assert(ok);
        assert(editor_document_revision(doc) == rev + 1);
        assert_doc_eq(doc, expected);
        assert(cs.count == MANY);
        for (size_t i = 0; i < MANY; ++i) {
            uint64_t anchor = op == 0 ? 5 * i + 1
                            : op == 1 ? 8 * i + 4
                            : op == 2 ? 5 * i + 3
                                      : 12 * i;
            uint64_t head = op == 3 ? anchor + 11 : anchor;
            assert(cs.items[i].anchor == anchor && cs.items[i].head == head);
        }
        assert(editor_document_undo(doc, NULL));
        assert_doc_eq(doc, original);
        assert(editor_document_redo(doc, NULL));
        assert_doc_eq(doc, expected);
        editor_document_destroy(doc);
    }
    wsap_cursors_free(&cs);
}

static void test_batch_buffers_and_utf8(void)
{
    struct wsap_cursors cs;
    assert(wsap_cursors_init(&cs));

    /* Both edits borrow different prefixes of the same padding. */
    struct editor_document *doc = doc_with("x\nabc");
    wsap_cursors_set(&cs, 0, 0);
    assert(wsap_cursors_add(&cs, (struct wsap_cursor){5, 5, 0, false}, doc));
    assert(wsap_edit_tab(&cs, doc, 80, true));
    char expected[80 + 5 + 77 + 1];
    memset(expected, ' ', sizeof(expected) - 1);
    memcpy(expected + 80, "x\nabc", 5);
    expected[sizeof(expected) - 1] = '\0';
    assert_doc_eq(doc, expected);
    assert(cs.items[0].head == 80 && cs.items[1].head == 162);
    assert(editor_document_undo(doc, NULL));
    assert_doc_eq(doc, "x\nabc");
    editor_document_destroy(doc);

    /* An end-of-line transpose may need all eight bytes. Skip the selection. */
    const char *text = "a\xC3\xA9\nbc\n\xF0\x9F\x99\x82\xF0\x9F\x99\x83";
    doc = doc_with(text);
    wsap_cursors_set(&cs, 1, 1);
    assert(wsap_cursors_add(&cs, (struct wsap_cursor){4, 6, 0, false}, doc));
    assert(wsap_cursors_add(&cs, (struct wsap_cursor){15, 15, 0, false}, doc));
    assert(wsap_edit_transpose(&cs, doc));
    assert_doc_eq(doc, "\xC3\xA9" "a\nbc\n\xF0\x9F\x99\x83\xF0\x9F\x99\x82");
    assert(cs.count == 3 && cs.items[0].head == 3 && cs.items[2].head == 15);
    assert(cs.items[1].anchor == 4 && cs.items[1].head == 6);
    assert(editor_document_undo(doc, NULL));
    assert_doc_eq(doc, text);
    editor_document_destroy(doc);

    /* The long line uses heap storage while the short line stays inline. */
    memset(expected, 'x', 80);
    memcpy(expected + 80, "\ny", 3);
    doc = doc_with(expected);
    wsap_cursors_set(&cs, 0, 0);
    assert(wsap_cursors_add(&cs, (struct wsap_cursor){81, 81, 0, false}, doc));
    assert(wsap_edit_toggle_block_comment(&cs, doc, "/*", "*/"));
    assert(cs.items[0].head == 86 && cs.items[1].head == 94);
    assert(wsap_edit_toggle_block_comment(&cs, doc, "/*", "*/"));
    assert_doc_eq(doc, expected);
    assert(cs.items[0].head == 80 && cs.items[1].head == 82);
    editor_document_destroy(doc);
    wsap_cursors_free(&cs);
}

static struct editor_document *many_line_doc(void)
{
    char text[50 * 5 + 1];
    for (int i = 0; i < 50; ++i) memcpy(text + i * 5, "line\n", 5);
    text[250] = '\0';
    return doc_with(text);
}

static void test_batch_preserves_folds_and_marks(void)
{
    struct wsap_cursors cs;
    assert(wsap_cursors_init(&cs));
    struct editor_document *doc;
    struct editor_folds *folds = editor_folds_create();
    assert(folds);
    cs.folds = folds;
    uint64_t mark_offsets[4];
    struct editor_marks marks = {.offsets = mark_offsets, .count = 4, .stay = 0};
    static const uint64_t initial_marks[4] = {50, 75, 100, 175};

    /* Fast newline batch: two carets on line 0 and one on line 40. */
    doc = many_line_doc();
    editor_document_track(doc, &marks);
    editor_folds_track(folds, doc);
    assert(editor_folds_add(folds, 10, 20, NULL));
    memcpy(mark_offsets, initial_marks, sizeof(mark_offsets));
    wsap_cursors_set(&cs, 0, 0);
    assert(wsap_cursors_add(&cs, (struct wsap_cursor){1, 1, 0, false}, doc));
    assert(wsap_cursors_add(&cs, (struct wsap_cursor){200, 200, 0, false}, doc));
    assert(wsap_edit_newline(&cs, doc, NULL, WSAP_NEWLINE_HERE));
    assert(editor_folds_count(folds) == 1);
    struct editor_fold_range range;
    assert(editor_folds_get(folds, 0, &range));
    assert(range.start_line == 12 && range.end_line == 22);
    for (size_t i = 0; i < 4; ++i) assert(mark_offsets[i] == initial_marks[i] + 2);
    editor_document_track(NULL, &marks);
    editor_document_destroy(doc);

    /* Fallback newline batch: touching selection and caret on line 0. */
    doc = many_line_doc();
    editor_document_track(doc, &marks);
    editor_folds_track(folds, doc);
    editor_folds_clear(folds);
    assert(editor_folds_add(folds, 10, 20, NULL));
    memcpy(mark_offsets, initial_marks, sizeof(mark_offsets));
    wsap_cursors_set(&cs, 0, 2);
    assert(wsap_cursors_add(&cs, (struct wsap_cursor){2, 2, 0, false}, doc));
    assert(wsap_cursors_add(&cs, (struct wsap_cursor){200, 200, 0, false}, doc));
    assert(wsap_edit_newline(&cs, doc, NULL, WSAP_NEWLINE_HERE));
    assert(editor_folds_count(folds) == 1);
    assert(editor_folds_get(folds, 0, &range));
    assert(range.start_line == 12 && range.end_line == 22);
    for (size_t i = 0; i < 4; ++i) assert(mark_offsets[i] == initial_marks[i]);
    editor_document_track(NULL, &marks);
    editor_document_destroy(doc);

    /* Fast block comment batch on distinct lines. */
    doc = many_line_doc();
    editor_document_track(doc, &marks);
    editor_folds_track(folds, doc);
    editor_folds_clear(folds);
    assert(editor_folds_add(folds, 10, 20, NULL));
    memcpy(mark_offsets, initial_marks, sizeof(mark_offsets));
    wsap_cursors_set(&cs, 0, 4);
    assert(wsap_cursors_add(&cs, (struct wsap_cursor){200, 204, 0, false}, doc));
    assert(wsap_edit_toggle_block_comment(&cs, doc, "/*", "*/"));
    assert(editor_folds_count(folds) == 1);
    assert(editor_folds_get(folds, 0, &range));
    assert(range.start_line == 10 && range.end_line == 20);
    for (size_t i = 0; i < 4; ++i) assert(mark_offsets[i] == initial_marks[i] + 6);
    editor_document_track(NULL, &marks);
    editor_document_destroy(doc);

    /* Fallback block comment batch with touching selections on line 0. */
    doc = many_line_doc();
    editor_document_track(doc, &marks);
    editor_folds_track(folds, doc);
    editor_folds_clear(folds);
    assert(editor_folds_add(folds, 10, 20, NULL));
    memcpy(mark_offsets, initial_marks, sizeof(mark_offsets));
    wsap_cursors_set(&cs, 0, 2);
    assert(wsap_cursors_add(&cs, (struct wsap_cursor){2, 4, 0, false}, doc));
    assert(wsap_cursors_add(&cs, (struct wsap_cursor){200, 204, 0, false}, doc));
    assert(wsap_edit_toggle_block_comment(&cs, doc, "/*", "*/"));
    char expected[400];
    size_t used = 0;
    static const char first_line[] = "/* li *//* ne */\n";
    memcpy(expected + used, first_line, sizeof(first_line) - 1);
    used += sizeof(first_line) - 1;
    for (int i = 1; i < 50; ++i) {
        const char *line_text = i == 40 ? "/* line */\n" : "line\n";
        size_t line_len = strlen(line_text);
        memcpy(expected + used, line_text, line_len);
        used += line_len;
    }
    expected[used] = '\0';
    assert_doc_eq(doc, expected);
    assert(editor_folds_count(folds) == 1);
    assert(editor_folds_get(folds, 0, &range));
    assert(range.start_line == 10 && range.end_line == 20);
    for (size_t i = 0; i < 4; ++i) assert(mark_offsets[i] == initial_marks[i] + 12);
    editor_document_track(NULL, &marks);
    editor_document_destroy(doc);

    /* A selection touching a caret at its end matches the sequential path. */
    doc = doc_with("f{a\nb}");
    wsap_cursors_set(&cs, 2, 5);
    assert(wsap_cursors_add(&cs, (struct wsap_cursor){5, 5, 0, false}, doc));
    struct editor_language language = {.indent = "    "};
    assert(wsap_edit_newline(&cs, doc, &language, WSAP_NEWLINE_HERE));
    assert_doc_eq(doc, "f{\n    \n}");
    editor_document_destroy(doc);

    wsap_cursors_free(&cs);
    editor_folds_destroy(folds);
}

static void expect_hint(struct wsap_inlay_hints *hints, uint32_t line, uint32_t byte_col, const char *label)
{
    wsap_inlay_hints_follow(hints);
    struct wsap_inlay_hint out[8];
    size_t count = wsap_inlay_hints_for_line(hints, line, out, 8);
    for (size_t i = 0; i < count; i++)
        if (out[i].byte_col == byte_col && !strcmp(out[i].label, label)) return;
    fprintf(stderr, "no hint \"%s\" at %u:%u\n", label, line, byte_col);
    abort();
}

/* Hints stay at their words between an edit and the next answer of the server. */
static void test_inlay_hints_follow_edits(void)
{
    static const char source[] = "total = add(left, 2)\nname = total\nlast = 1\n";
    enum { ARG = 12, LINE2 = 21, LINE3 = 34 };
    struct editor_document *doc = editor_document_create();
    assert(doc && editor_document_insert(doc, 0, source, sizeof(source) - 1));
    struct wsap_inlay_hints hints;
    wsap_inlay_hints_init(&hints);
    wsap_inlay_hints_track(&hints, doc);
    assert(wsap_inlay_hints_add(&hints, 0, 5, ": int", WSAP_INLAY_TYPE));
    assert(wsap_inlay_hints_add(&hints, 0, ARG, "a=", WSAP_INLAY_PARAMETER));
    assert(wsap_inlay_hints_add(&hints, 0, 18, ".b=", WSAP_INLAY_OTHER));
    assert(wsap_inlay_hints_add(&hints, 1, 4, ": str", WSAP_INLAY_TYPE));
    assert(wsap_inlay_hints_add(&hints, 2, 4, ": bool", WSAP_INLAY_TYPE));
    assert(!wsap_inlay_hints_add(&hints, 0, 99, "outside", WSAP_INLAY_TYPE));

    /* Letters typed at the end of a name extend it, and other text does not. */
    assert(editor_document_insert(doc, 5, "s", 1));
    expect_hint(&hints, 0, 6, ": int");
    expect_hint(&hints, 0, ARG + 1, "a=");
    assert(editor_document_insert(doc, 6, " ", 1));
    expect_hint(&hints, 0, 6, ": int");
    assert(editor_document_delete(doc, 5, 2));
    expect_hint(&hints, 0, 5, ": int");

    /* Text typed in front of an argument belongs to the argument. */
    assert(editor_document_insert(doc, ARG, "x", 1));
    expect_hint(&hints, 0, ARG, "a=");
    expect_hint(&hints, 0, 19, ".b=");
    assert(editor_document_insert(doc, 19, "1", 1));
    expect_hint(&hints, 0, 19, ".b=");
    assert(editor_document_undo(doc, NULL));

    /* An edit on one line leaves the generation of the painted lines below. */
    uint64_t generation = hints.generation;
    size_t count = hints.count;
    assert(editor_document_insert(doc, editor_text_length(editor_document_text(doc)), "#", 1));
    wsap_inlay_hints_follow(&hints);
    assert(hints.generation == generation && hints.count == count);
    assert(editor_document_undo(doc, NULL));
    wsap_inlay_hints_follow(&hints);

    /* Line breaks, also right after the hint, move the lines below. */
    while (editor_document_can_undo(doc) && editor_text_length(editor_document_text(doc)) != sizeof(source) - 1)
        assert(editor_document_undo(doc, NULL));
    expect_hint(&hints, 1, 4, ": str");
    assert(editor_document_insert(doc, LINE2 + 4, "\n", 1));
    expect_hint(&hints, 1, 4, ": str");
    expect_hint(&hints, 3, 4, ": bool");
    assert(editor_document_delete(doc, LINE2 + 4, 1));
    expect_hint(&hints, 2, 4, ": bool");

    /* Two carets edit two names at once. */
    const struct editor_replacement both[] = {{LINE2 + 4, 0, "s", 1}, {LINE3 + 4, 0, "s", 1}};
    assert(editor_document_replace_many(doc, both, 2));
    expect_hint(&hints, 0, 5, ": int");
    expect_hint(&hints, 1, 5, ": str");
    expect_hint(&hints, 2, 5, ": bool");
    assert(editor_document_undo(doc, NULL));
    expect_hint(&hints, 2, 4, ": bool");

    /* A hint goes away with its word, and not with half of it. */
    assert(editor_document_delete(doc, LINE3 + 2, 2));
    expect_hint(&hints, 2, 2, ": bool");
    count = hints.count;
    assert(editor_document_delete(doc, LINE2, LINE3 - LINE2));
    wsap_inlay_hints_follow(&hints);
    assert(hints.count == count - 1);
    expect_hint(&hints, 1, 2, ": bool");
    assert(editor_document_delete(doc, 0, editor_text_length(editor_document_text(doc))));
    wsap_inlay_hints_follow(&hints);
    assert(!hints.count);

    /* The document can go away first. */
    assert(editor_document_insert(doc, 0, "x", 1));
    assert(wsap_inlay_hints_add(&hints, 0, 1, ": int", WSAP_INLAY_TYPE));
    editor_document_destroy(doc);
    wsap_inlay_hints_follow(&hints);
    wsap_inlay_hints_free(&hints);
}

int main(void)
{
    test_line_gaps();
    test_normalize_and_utf8();
    test_history_undo_redo();
    test_movement_and_subwords();
    test_motion_across_pieces();
    test_block_typing();
    test_word_and_enclosing_bracket();
    test_skip_match();
    test_multicursor_select_and_edit();
    test_rejected_insert_preserves_cursors();
    test_insert_batches_and_read_only();
    test_line_edits_comments_and_kill_ring();
    test_delete_word_overlaps();
    test_delete_overlaps_and_read_only();
    test_line_transforms();
    test_batched_edits();
    test_batch_buffers_and_utf8();
    test_batch_preserves_folds_and_marks();
    test_ide_stores_and_wrap();
    test_inlay_hints_follow_edits();
    test_move_lines();
    test_undo_steps();
    test_collapsed_sections();
    printf("editor multicursor tests passed\n");
    return 0;
}
