#include <assert.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "editor/syntax.h"
#include "editor/vim/vim.h"
#include "editor/vim/text.h"

static void set_doc(struct editor_document *doc, struct wsap_cursor *sel, const char *text)
{
    assert(editor_document_open(doc, NULL));
    if (text[0] != '\0') {
        assert(editor_document_insert(doc, 0u, text, strlen(text)));
    }
    editor_document_break_undo(doc);
    *sel = (struct wsap_cursor){ 0 };
}

static char *dup_doc(const struct editor_document *doc)
{
    size_t len = 0u;
    char *s = editor_text_dup(editor_document_text(doc), &len);
    assert(s != NULL);
    return s;
}

static uint64_t offset_of(const struct editor_document *doc, const char *needle)
{
    char *s = dup_doc(doc);
    const char *p = strstr(s, needle);
    assert(p != NULL);
    uint64_t off = (uint64_t)(p - s);
    free(s);
    return off;
}

static struct wsap_vim_result send_key(struct wsap_vim_state *v,
                                       struct editor_document *doc,
                                       struct wsap_cursor *sel,
                                       uint32_t cp,
                                       enum wsap_vim_special_key special,
                                       bool ctrl)
{
    return wsap_vim_handle_key(v, doc, sel, cp, special, ctrl, false);
}

static struct wsap_vim_result send_str(struct wsap_vim_state *v,
                                       struct editor_document *doc,
                                       struct wsap_cursor *sel,
                                       const char *keys)
{
    struct wsap_vim_result last = { 0 };
    for (size_t i = 0u; keys[i] != '\0'; i++) {
        last = send_key(v, doc, sel, (unsigned char)keys[i], WSAP_VIM_KEY_NONE, false);
    }
    return last;
}

static void test_disabled_and_null_safety(void)
{
    struct wsap_vim_state v;
    wsap_vim_init(&v);
    assert(strcmp(wsap_vim_status_label(&v), "") == 0);
    struct editor_document *doc = editor_document_create();
    struct wsap_cursor sel = { 0 };
    assert(!send_key(&v, doc, &sel, 'j', WSAP_VIM_KEY_NONE, false).consumed);
    assert(!wsap_vim_handle_key(NULL, doc, &sel, 'j', WSAP_VIM_KEY_NONE, false, false).consumed);
    wsap_vim_set_enabled(&v, true);
    assert(strcmp(wsap_vim_status_label(&v), "NORMAL") == 0);
    wsap_vim_destroy(&v);
    editor_document_destroy(doc);
}

static void test_motions_and_counts(void)
{
    struct wsap_vim_state v;
    wsap_vim_init(&v);
    wsap_vim_set_enabled(&v, true);
    struct editor_document *doc = editor_document_create();
    struct wsap_cursor sel;
    set_doc(doc, &sel, "  alpha beta gamma\nsecond line\n\nlast (ok) line\n");

    send_str(&v, doc, &sel, "^");
    assert(sel.head == offset_of(doc, "alpha"));
    send_str(&v, doc, &sel, "w");
    assert(sel.head == offset_of(doc, "beta"));
    send_str(&v, doc, &sel, "e");
    assert(sel.head == offset_of(doc, "beta") + 3u);
    send_str(&v, doc, &sel, "b");
    assert(sel.head == offset_of(doc, "beta"));
    send_str(&v, doc, &sel, "0");
    assert(sel.head == 0u);
    send_str(&v, doc, &sel, "$");
    assert(sel.head == offset_of(doc, "gamma") + 4u);

    /* f/t/;/, on line 0: "  alpha beta gamma". */
    send_str(&v, doc, &sel, "0fa");
    assert(sel.head == 2u);
    send_str(&v, doc, &sel, ";");
    assert(sel.head == 6u);
    send_str(&v, doc, &sel, ";");
    assert(sel.head == 11u);
    send_str(&v, doc, &sel, ",");
    assert(sel.head == 6u);
    send_str(&v, doc, &sel, "0ta");
    assert(sel.head == 1u);

    /* Line jump motions: 2j, gg, 4G, G. */
    send_str(&v, doc, &sel, "02j");
    uint32_t ln = 0u;
    assert(editor_text_locate(editor_document_text(doc), sel.head, &ln, NULL) && ln == 2u);
    send_str(&v, doc, &sel, "gg");
    assert(editor_text_locate(editor_document_text(doc), sel.head, &ln, NULL) && ln == 0u);
    send_str(&v, doc, &sel, "4G");
    assert(editor_text_locate(editor_document_text(doc), sel.head, &ln, NULL) && ln == 3u);

    /* Bracket match % and paragraph motions. */
    send_str(&v, doc, &sel, "0%");
    assert(sel.head == offset_of(doc, ") line"));
    send_str(&v, doc, &sel, "%");
    assert(sel.head == offset_of(doc, "(ok)"));
    send_str(&v, doc, &sel, "{");
    assert(editor_text_locate(editor_document_text(doc), sel.head, &ln, NULL) && ln == 2u);
    send_str(&v, doc, &sel, "}");
    assert(editor_text_locate(editor_document_text(doc), sel.head, &ln, NULL) && ln == 4u);

    wsap_vim_destroy(&v);
    editor_document_destroy(doc);
}

static void test_operators_text_objects_and_undo(void)
{
    struct wsap_vim_state v;
    wsap_vim_init(&v);
    wsap_vim_set_enabled(&v, true);
    struct editor_document *doc = editor_document_create();
    struct wsap_cursor sel;

    set_doc(doc, &sel, "call(hello) \"world\" [1, 2]\n");
    send_str(&v, doc, &sel, "0f(ldiw");
    char *s = dup_doc(doc);
    assert(strcmp(s, "call() \"world\" [1, 2]\n") == 0);
    free(s);

    assert(send_str(&v, doc, &sel, "u").action == WSAP_VIM_ACT_UNDO);
    s = dup_doc(doc);
    assert(strcmp(s, "call(hello) \"world\" [1, 2]\n") == 0);
    free(s);

    assert(send_key(&v, doc, &sel, 'r', WSAP_VIM_KEY_NONE, true).action == WSAP_VIM_ACT_REDO);
    s = dup_doc(doc);
    assert(strcmp(s, "call() \"world\" [1, 2]\n") == 0);
    free(s);
    send_str(&v, doc, &sel, "u");

    /* Inner quotes, parens, and brackets. */
    send_str(&v, doc, &sel, "0f\"ldi\"");
    s = dup_doc(doc);
    assert(strcmp(s, "call(hello) \"\" [1, 2]\n") == 0);
    free(s);
    send_str(&v, doc, &sel, "u");

    send_str(&v, doc, &sel, "0f(di)");
    s = dup_doc(doc);
    assert(strcmp(s, "call() \"world\" [1, 2]\n") == 0);
    free(s);
    send_str(&v, doc, &sel, "u");

    send_str(&v, doc, &sel, "0f[da]");
    s = dup_doc(doc);
    assert(strcmp(s, "call(hello) \"world\" \n") == 0);
    free(s);
    send_str(&v, doc, &sel, "u");

    /* Operator + char find (df / dt). */
    send_str(&v, doc, &sel, "0dt(");
    s = dup_doc(doc);
    assert(strcmp(s, "(hello) \"world\" [1, 2]\n") == 0);
    free(s);
    send_str(&v, doc, &sel, "0df)");
    s = dup_doc(doc);
    assert(strcmp(s, " \"world\" [1, 2]\n") == 0);
    free(s);

    /* dd, yy, p, P, x, X, r, D, C, cw, cc. */
    set_doc(doc, &sel, "one\ntwo\nthree\n");
    send_str(&v, doc, &sel, "ddp");
    s = dup_doc(doc);
    assert(strcmp(s, "two\none\nthree\n") == 0);
    free(s);

    send_str(&v, doc, &sel, "yyP");
    s = dup_doc(doc);
    assert(strcmp(s, "two\none\none\nthree\n") == 0);
    free(s);

    send_str(&v, doc, &sel, "0rXx");
    s = dup_doc(doc);
    assert(strcmp(s, "two\nne\none\nthree\n") == 0);
    free(s);

    send_str(&v, doc, &sel, "D");
    s = dup_doc(doc);
    assert(strcmp(s, "two\n\none\nthree\n") == 0);
    free(s);

    send_str(&v, doc, &sel, "jcc");
    assert(v.mode == WSAP_VIM_INSERT);
    send_key(&v, doc, &sel, 0u, WSAP_VIM_KEY_ESC, false);
    s = dup_doc(doc);
    assert(strcmp(s, "two\n\n\nthree\n") == 0);
    free(s);

    wsap_vim_destroy(&v);
    editor_document_destroy(doc);
}

static void test_insert_visual_and_ex_commands(void)
{
    struct wsap_vim_state v;
    wsap_vim_init(&v);
    wsap_vim_set_enabled(&v, true);
    struct editor_document *doc = editor_document_create();
    struct wsap_cursor sel;
    set_doc(doc, &sel, "foo bar\nbaz qux\n");

    send_str(&v, doc, &sel, "i");
    assert(v.mode == WSAP_VIM_INSERT);
    assert(strcmp(wsap_vim_status_label(&v), "INSERT") == 0);
    /* Re-enabling an already-enabled state must preserve Insert mode. */
    wsap_vim_set_enabled(&v, true);
    assert(v.mode == WSAP_VIM_INSERT);
    assert(!send_key(&v, doc, &sel, 'z', WSAP_VIM_KEY_NONE, false).consumed);
    assert(send_key(&v, doc, &sel, 0u, WSAP_VIM_KEY_ESC, false).consumed);
    assert(v.mode == WSAP_VIM_NORMAL);

    /* Open line below/above (o/O). */
    send_str(&v, doc, &sel, "o");
    assert(v.mode == WSAP_VIM_INSERT);
    send_key(&v, doc, &sel, 0u, WSAP_VIM_KEY_ESC, false);
    char *s = dup_doc(doc);
    assert(strcmp(s, "foo bar\n\nbaz qux\n") == 0);
    free(s);
    send_str(&v, doc, &sel, "dd");

    /* Visual character delete includes the space under the block. */
    send_str(&v, doc, &sel, "gg0v3l");
    assert(v.mode == WSAP_VIM_VISUAL);
    assert(strcmp(wsap_vim_status_label(&v), "VISUAL") == 0);
    send_str(&v, doc, &sel, "d");
    assert(v.mode == WSAP_VIM_NORMAL);
    s = dup_doc(doc);
    assert(strcmp(s, "bar\nbaz qux\n") == 0);
    free(s);

    /* Visual line indent V> and 2<<. */
    send_str(&v, doc, &sel, "Vj>");
    s = dup_doc(doc);
    assert(strcmp(s, "    bar\n    baz qux\n") == 0);
    free(s);
    send_str(&v, doc, &sel, "2<<");
    s = dup_doc(doc);
    assert(strcmp(s, "bar\nbaz qux\n") == 0);
    free(s);

    /* Ex commands and search (/ ? n N). */
    send_str(&v, doc, &sel, ":w");
    assert(strcmp(wsap_vim_status_label(&v), ":w") == 0);
    assert(send_key(&v, doc, &sel, 0u, WSAP_VIM_KEY_ENTER, false).action == WSAP_VIM_ACT_WRITE);

    send_str(&v, doc, &sel, ":q");
    assert(send_key(&v, doc, &sel, 0u, WSAP_VIM_KEY_ENTER, false).action == WSAP_VIM_ACT_QUIT);

    send_str(&v, doc, &sel, ":wq");
    assert(send_key(&v, doc, &sel, 0u, WSAP_VIM_KEY_ENTER, false).action ==
           WSAP_VIM_ACT_WRITE_QUIT);

    send_str(&v, doc, &sel, ":q!");
    assert(send_key(&v, doc, &sel, 0u, WSAP_VIM_KEY_ENTER, false).action ==
           WSAP_VIM_ACT_FORCE_QUIT);

    assert(send_str(&v, doc, &sel, "ZZ").action == WSAP_VIM_ACT_WRITE_QUIT);
    assert(send_str(&v, doc, &sel, "ZQ").action == WSAP_VIM_ACT_FORCE_QUIT);

    send_str(&v, doc, &sel, ":2");
    struct wsap_vim_result g = send_key(&v, doc, &sel, 0u, WSAP_VIM_KEY_ENTER, false);
    assert(g.action == WSAP_VIM_ACT_GOTO_LINE && g.arg == 2u);
    uint32_t ln = 0u;
    assert(editor_text_locate(editor_document_text(doc), sel.head, &ln, NULL) && ln == 1u);

    send_str(&v, doc, &sel, "/qux");
    struct wsap_vim_result sr = send_key(&v, doc, &sel, 0u, WSAP_VIM_KEY_ENTER, false);
    assert(sr.action == WSAP_VIM_ACT_SEARCH && sr.arg == 1u && strcmp(sr.text, "qux") == 0);
    assert(sel.head == offset_of(doc, "qux"));

    send_str(&v, doc, &sel, "?ar");
    sr = send_key(&v, doc, &sel, 0u, WSAP_VIM_KEY_ENTER, false);
    assert(sr.action == WSAP_VIM_ACT_SEARCH && sr.arg == (uint32_t)-1 &&
           strcmp(sr.text, "ar") == 0);
    assert(sel.head == offset_of(doc, "ar"));

    send_str(&v, doc, &sel, "n");
    assert(sel.head == offset_of(doc, "ar")); /* wraps to sole match */

    /* Backspace past ':' exits command mode cleanly. */
    send_str(&v, doc, &sel, ":");
    assert(v.mode == WSAP_VIM_COMMAND);
    send_key(&v, doc, &sel, 0u, WSAP_VIM_KEY_BACKSPACE, false);
    assert(v.mode == WSAP_VIM_NORMAL);

    wsap_vim_destroy(&v);
    editor_document_destroy(doc);
}

static void test_pending_arguments(void)
{
    struct wsap_vim_state v;
    wsap_vim_init(&v);
    wsap_vim_set_enabled(&v, true);
    struct editor_document *doc = editor_document_create();
    struct wsap_cursor sel;
    set_doc(doc, &sel, "top\nabc2def\nend");
    send_str(&v, doc, &sel, "jvf2y");
    assert(!strcmp(v.own.bytes, "abc2") && sel.head == 4);
    send_str(&v, doc, &sel, "yt2");
    assert(!strcmp(v.own.bytes, "abc") && sel.head == 4);
    send_str(&v, doc, &sel, "dg");
    assert(v.pending_op == 'd' && v.pending_argument == 'g');
    send_str(&v, doc, &sel, "g");
    assert(!v.pending_op && !v.pending_argument);
    char *s = dup_doc(doc);
    assert(!strcmp(s, "end"));
    free(s);
    /* A replacement count can exceed the temporary UTF-8 buffer. */
    char line[301];
    memset(line, 'a', sizeof(line) - 1u);
    line[300] = 0;
    set_doc(doc, &sel, line);
    send_str(&v, doc, &sel, "300r");
    send_key(&v, doc, &sel, 0xe9, WSAP_VIM_KEY_NONE, false);
    s = dup_doc(doc);
    assert(strlen(s) == 600 && sel.head == 598 && !strcmp(s + sel.head, "é"));
    free(s);
    wsap_vim_destroy(&v);
    editor_document_destroy(doc);
}

static void expect_command(struct wsap_vim_state *v, struct editor_document *doc,
                           struct wsap_cursor *sel, const char *keys, const char *action)
{
    struct wsap_vim_result res = send_str(v, doc, sel, keys);
    assert(res.action == WSAP_VIM_ACT_COMMAND && !strcmp(res.text, action));
    assert(!v->pending_op && !v->pending_argument && !v->pending_count);
}

static void test_navigation_and_pairs(void)
{
    struct wsap_vim_state v;
    wsap_vim_init(&v);
    wsap_vim_set_enabled(&v, true);
    struct editor_document *doc = editor_document_create();
    struct wsap_cursor sel;
    set_doc(doc, &sel, "fn([abc])\nnext");
    expect_command(&v, doc, &sel, "gd", "editor::GoToDefinition");
    expect_command(&v, doc, &sel, "gD", "editor::GoToDeclaration");
    expect_command(&v, doc, &sel, "gI", "editor::GoToImplementation");
    expect_command(&v, doc, &sel, "gy", "editor::GoToTypeDefinition");
    expect_command(&v, doc, &sel, "grr", "editor::FindAllReferences");
    expect_command(&v, doc, &sel, "gA", "editor::FindAllReferences");
    expect_command(&v, doc, &sel, "g.", "editor::ToggleCodeActions");
    expect_command(&v, doc, &sel, "gra", "editor::ToggleCodeActions");
    expect_command(&v, doc, &sel, "cd", "editor::Rename");
    expect_command(&v, doc, &sel, "K", "editor::Hover");
    assert(send_str(&v, doc, &sel, "gQ").action == WSAP_VIM_ACT_NONE);
    assert(send_str(&v, doc, &sel, "G").action == WSAP_VIM_ACT_JUMP);
    assert(send_str(&v, doc, &sel, "gg").action == WSAP_VIM_ACT_JUMP && sel.head == 0);
    send_str(&v, doc, &sel, "g");
    send_key(&v, doc, &sel, 0, WSAP_VIM_KEY_ESC, false);
    assert(send_str(&v, doc, &sel, "d").action == WSAP_VIM_ACT_NONE && v.pending_op == 'd');
    send_key(&v, doc, &sel, 0, WSAP_VIM_KEY_ESC, false);
    send_str(&v, doc, &sel, "4ldib");
    char *s = dup_doc(doc);
    assert(!strcmp(s, "fn()\nnext"));
    free(s);

    v.any_delimiters = true;
    set_doc(doc, &sel, "fn([abc])");
    send_str(&v, doc, &sel, "4lcsb}");
    s = dup_doc(doc);
    assert(!strcmp(s, "fn({abc})"));
    free(s);
    send_str(&v, doc, &sel, "dib");
    s = dup_doc(doc);
    assert(!strcmp(s, "fn({})"));
    free(s);
    set_doc(doc, &sel, "x 'word' \"rest\"");
    send_str(&v, doc, &sel, "3lcsq\"");
    s = dup_doc(doc);
    assert(!strcmp(s, "x \"word\" \"rest\""));
    free(s);
    send_str(&v, doc, &sel, "daq");
    s = dup_doc(doc);
    assert(!strcmp(s, "x  \"rest\""));
    free(s);
    wsap_vim_destroy(&v);
    editor_document_destroy(doc);
}

static void capture_yank(void *ud, const char *text)
{
    char **copy = ud;
    free(*copy);
    *copy = malloc(strlen(text) + 1u);
    assert(*copy);
    strcpy(*copy, text);
}

static void expect_doc(const struct editor_document *doc, const char *expected)
{
    char *s = dup_doc(doc);
    assert(!strcmp(s, expected));
    free(s);
}

static void test_visual_wrap(void)
{
    struct wsap_vim_state v;
    wsap_vim_init(&v);
    wsap_vim_set_enabled(&v, true);
    struct editor_document *doc = editor_document_create();
    struct wsap_cursor sel;
    set_doc(doc, &sel, "éλ next");
    send_str(&v, doc, &sel, "yiwlvh)");
    expect_doc(doc, "(éλ) next");
    assert(v.mode == WSAP_VIM_VISUAL && sel.anchor == 5 && sel.head == 1);
    assert(v.visual_anchor == 3 && v.visual_head == 1);
    assert(!strcmp(v.own.bytes, "éλ"));
    send_str(&v, doc, &sel, "o[");
    expect_doc(doc, "([éλ]) next");
    assert(sel.anchor == 2 && sel.head == 6);
    assert(v.visual_anchor == 2 && v.visual_head == 4);
    send_key(&v, doc, &sel, 0, WSAP_VIM_KEY_ESC, false);
    send_str(&v, doc, &sel, "u");
    expect_doc(doc, "(éλ) next");
    assert(v.mode == WSAP_VIM_NORMAL && sel.head == 1 && sel.anchor == 1);
    send_key(&v, doc, &sel, 'r', WSAP_VIM_KEY_NONE, true);
    expect_doc(doc, "([éλ]) next");

    set_doc(doc, &sel, "one\r\ntwo\r\nthree");
    send_str(&v, doc, &sel, "jVk}");
    expect_doc(doc, "{one\r\ntwo}\r\nthree");
    assert(v.mode == WSAP_VIM_VISUAL && sel.anchor == 9 && sel.head == 1);
    send_str(&v, doc, &sel, "y");
    assert(!v.own.linewise && !strcmp(v.own.bytes, "one\r\ntwo"));
    set_doc(doc, &sel, "\r\ntwo");
    send_str(&v, doc, &sel, "V(");
    expect_doc(doc, "()\r\ntwo");
    assert(v.mode == WSAP_VIM_NORMAL && sel.anchor == 1 && sel.head == 1);

    /* Motions and text objects get first claim on their delimiter. */
    set_doc(doc, &sel, "(abc)");
    send_str(&v, doc, &sel, "lvi(");
    expect_doc(doc, "(abc)");
    assert(sel.anchor == 1 && sel.head == 4);
    send_str(&v, doc, &sel, "f)");
    expect_doc(doc, "(abc)");
    assert(v.visual_head == 4);
    send_str(&v, doc, &sel, "`");
    expect_doc(doc, "(`abc)`");
    wsap_vim_destroy(&v);
    editor_document_destroy(doc);
}

static void test_visual_yank_and_put(void)
{
    struct wsap_vim_state v;
    wsap_vim_init(&v);
    wsap_vim_set_enabled(&v, true);
    struct editor_document *doc = editor_document_create();
    struct wsap_cursor sel;
    char *copy = NULL;
    v.on_yank = capture_yank;
    v.yank_ud = &copy;
    set_doc(doc, &sel, "éab\nxzy\n");
    send_str(&v, doc, &sel, "vy");
    assert(v.mode == WSAP_VIM_NORMAL && !strcmp(v.own.bytes, "é"));
    send_str(&v, doc, &sel, "lvhy");
    assert(!strcmp(v.own.bytes, "éa") && sel.head == 0 && !v.pending_op);
    send_str(&v, doc, &sel, "jvlp");
    assert(v.mode == WSAP_VIM_NORMAL && !strcmp(v.own.bytes, "xz"));
    char *s = dup_doc(doc);
    assert(!strcmp(s, "éab\néay\n"));
    free(s);
    send_str(&v, doc, &sel, "u");
    s = dup_doc(doc);
    assert(!strcmp(s, "éab\nxzy\n"));
    free(s);
    send_str(&v, doc, &sel, "ggviwy");
    assert(!strcmp(v.own.bytes, "éab"));
    send_str(&v, doc, &sel, "jVP");
    s = dup_doc(doc);
    assert(!strcmp(s, "éab\néab\n") && !strcmp(v.own.bytes, "éab"));
    free(s);
    set_doc(doc, &sel, "first\r\nsecond\r\nthird");
    send_str(&v, doc, &sel, "GVYggVp");
    s = dup_doc(doc);
    assert(!strcmp(s, "third\r\nsecond\r\nthird"));
    assert(v.mode == WSAP_VIM_NORMAL && !strcmp(v.own.bytes, "first\r\n"));
    free(s);
    set_doc(doc, &sel, "first\r\nlast");
    send_str(&v, doc, &sel, "VyGp");
    s = dup_doc(doc);
    assert(!strcmp(s, "first\r\nlast\r\nfirst") && sel.head == 13);
    free(s);
    send_str(&v, doc, &sel, "u");
    s = dup_doc(doc);
    assert(!strcmp(s, "first\r\nlast"));
    free(s);
    send_str(&v, doc, &sel, "GVyp");
    s = dup_doc(doc);
    assert(!strcmp(s, "first\r\nlast\r\nlast") && sel.head == 13);
    free(s);
    send_str(&v, doc, &sel, "ggVyGVp");
    s = dup_doc(doc);
    assert(!strcmp(s, "first\r\nlast\r\nfirst") && !strcmp(v.own.bytes, "last"));
    free(s);
    /* The host did not ask for the system clipboard. */
    assert(!copy);
    wsap_vim_destroy(&v);
    editor_document_destroy(doc);
}

static void test_yank_clipboard(void)
{
    struct wsap_vim_state v;
    wsap_vim_init(&v);
    wsap_vim_set_enabled(&v, true);
    struct editor_document *doc = editor_document_create();
    struct wsap_cursor sel;
    char *copy = NULL;
    v.on_yank = capture_yank;
    v.yank_ud = &copy;
    v.system_clipboard = true;
    set_doc(doc, &sel, "a café_name!\nsecond");
    send_str(&v, doc, &sel, "4lyiw");
    assert(copy && !strcmp(copy, "café_name") && !strcmp(copy, v.own.bytes));
    assert(v.yanked_count == 1 && v.yanked[0].offset == 2 && v.yanked[0].length == strlen("café_name"));
    send_str(&v, doc, &sel, "h");
    assert(!v.yanked_count);
    send_str(&v, doc, &sel, "dd");
    assert(!strcmp(copy, "a café_name!\n") && !v.yanked_count);
    send_str(&v, doc, &sel, "viwy");
    assert(!strcmp(copy, "second"));
    char large[9001];
    memset(large, 'x', sizeof(large) - 1u);
    large[sizeof(large) - 1u] = 0;
    set_doc(doc, &sel, large);
    send_str(&v, doc, &sel, "yy");
    assert(!strcmp(copy, large) && !strcmp(v.own.bytes, large));

    /* p keeps the clipboard, and every other edit that removes text writes it. */
    set_doc(doc, &sel, "one two six ten");
    send_str(&v, doc, &sel, "yiwwviwpwviwp");
    expect_doc(doc, "one one one ten");
    assert(!strcmp(copy, "one") && !strcmp(v.own.bytes, "one"));
    send_str(&v, doc, &sel, "x");
    assert(!strcmp(copy, "e"));
    send_str(&v, doc, &sel, "wcw");
    send_key(&v, doc, &sel, 0, WSAP_VIM_KEY_ESC, false);
    assert(!strcmp(copy, "ten"));

    /* Text from elsewhere replaces the register. The same text does not, so a
     * yanked last line stays a whole line. */
    set_doc(doc, &sel, "one\ntwo");
    send_str(&v, doc, &sel, "Gyy");
    wsap_vim_set_register(&v, "two", 3);
    assert(v.own.linewise);
    wsap_vim_set_register(&v, "", 0);
    wsap_vim_set_register(&v, "six", 3);
    assert(!v.own.linewise && v.own.length == 3);
    send_str(&v, doc, &sel, "viwp");
    expect_doc(doc, "one\nsix");
    wsap_vim_set_register(&v, "ten\n", 4);
    send_str(&v, doc, &sel, "ggp");
    expect_doc(doc, "one\nten\nsix");

    /* Two editors can share one register. */
    struct wsap_vim_register shared = {0};
    v.shared = &shared;
    send_str(&v, doc, &sel, "yiw");
    struct wsap_vim_state other;
    wsap_vim_init(&other);
    wsap_vim_set_enabled(&other, true);
    other.shared = &shared;
    set_doc(doc, &sel, "new");
    send_str(&other, doc, &sel, "viwp");
    expect_doc(doc, "ten");
    assert(!strcmp(shared.bytes, "new"));
    wsap_vim_destroy(&other);
    wsap_vim_register_clear(&shared);

    static const struct { const char *keys; bool p, dot; } READS[] = {
        {"", true, false}, {"v", true, false}, {"V", true, false}, {"3", true, false},
        {"d", false, false}, {"f", false, false}, {"vi", false, false}, {"i", false, false},
        {":", false, false}, {"P", true, true}, {"viwp", true, true}, {"gRiw", true, true},
        {"x", true, false},
    };
    for (size_t i = 0; i < sizeof(READS) / sizeof(*READS); ++i) {
        wsap_vim_init(&other);
        wsap_vim_set_enabled(&other, true);
        wsap_vim_set_register(&other, "a", 1);
        set_doc(doc, &sel, "one two");
        send_str(&other, doc, &sel, READS[i].keys);
        assert(wsap_vim_reads_register(&other, 'p') == READS[i].p);
        assert(wsap_vim_reads_register(&other, '.') == READS[i].dot);
        assert(!wsap_vim_reads_register(&other, 'x') && !wsap_vim_reads_register(&other, 'R'));
        wsap_vim_destroy(&other);
    }
    free(copy);
    wsap_vim_destroy(&v);
    editor_document_destroy(doc);
}

static void test_word_search(void)
{
    struct wsap_vim_state v;
    wsap_vim_init(&v);
    wsap_vim_set_enabled(&v, true);
    struct editor_document *doc = editor_document_create();
    struct wsap_cursor sel;
    set_doc(doc, &sel, "name name_tag surname Name éname name! name?");
    struct wsap_vim_result result = send_str(&v, doc, &sel, "ll*");
    assert(result.action == WSAP_VIM_ACT_WORD_SEARCH && !strcmp(result.text, "name"));
    assert(sel.head == offset_of(doc, "name!"));
    send_str(&v, doc, &sel, "n");
    assert(sel.head == offset_of(doc, "name?"));
    send_str(&v, doc, &sel, "n");
    assert(sel.head == 0);
    send_str(&v, doc, &sel, "ll#");
    assert(sel.head == offset_of(doc, "name?"));
    send_str(&v, doc, &sel, "n");
    assert(sel.head == offset_of(doc, "name!"));
    send_str(&v, doc, &sel, "N");
    assert(sel.head == offset_of(doc, "name?"));
    send_str(&v, doc, &sel, "5*");
    assert(sel.head == offset_of(doc, "name!"));
    send_str(&v, doc, &sel, "0g*");
    assert(sel.head == offset_of(doc, "name_tag"));
    send_str(&v, doc, &sel, "g#");
    assert(sel.head == offset_of(doc, "name_tag")); /* Only one name_tag. */
    send_str(&v, doc, &sel, "0*/name");
    send_key(&v, doc, &sel, 0, WSAP_VIM_KEY_ENTER, false);
    assert(!v.last_search_whole_word);
    /* Identifier searches aren't limited to the Ex command input length. */
    char long_words[602];
    memset(long_words, 'x', sizeof(long_words));
    long_words[300] = ' ';
    long_words[601] = 0;
    set_doc(doc, &sel, long_words);
    result = send_str(&v, doc, &sel, "*");
    assert(sel.head == 301 && strlen(result.text) == 300);
    /* Matches spanning a search block must see both sides of the word. */
    char large[8300];
    memset(large, ' ', sizeof(large));
    memcpy(large, "word", 4);
    strcpy(large + 8191, "word word_other");
    set_doc(doc, &sel, large);
    send_str(&v, doc, &sel, "*");
    assert(sel.head == 8191);
    send_str(&v, doc, &sel, "n");
    assert(sel.head == 0);
    send_str(&v, doc, &sel, "#");
    assert(sel.head == 8191);
    wsap_vim_destroy(&v);
    editor_document_destroy(doc);
}

/* A read-only document moves, searches, and yanks, and every edit is refused. */
static void test_read_only(void)
{
    static const char content[] = "one two\nthree four\nfive";
    struct editor_document *doc = editor_document_create_snapshot(content, strlen(content));
    struct wsap_vim_state v;
    struct wsap_cursor sel = { 0 };
    assert(doc);
    wsap_vim_init(&v);
    wsap_vim_set_enabled(&v, true);
    editor_document_set_read_only(doc, true);
    assert(editor_document_read_only(doc));
    static const char *const edits[] = {
        "ix", "ax", "Ax", "Ix", "ox", "Ox", "cwx", "ccx", "sx", "Cx", "vcx", "Vd", "x", "dd", "dw", "D",
        "J", ">>", "<<", "yyp", "yyP", "rz", "~", "u", "vS)", "GA", "Gox", "Gp", "Gdd",
    };
    for (size_t i = 0; i < sizeof(edits) / sizeof(edits[0]); ++i) {
        sel = (struct wsap_cursor){ 0 };
        send_str(&v, doc, &sel, edits[i]);
        send_key(&v, doc, &sel, 0, WSAP_VIM_KEY_ESC, false);
        size_t length = 0;
        char *text = editor_text_dup(editor_document_text(doc), &length);
        assert(text && length == strlen(content) && !strcmp(text, content));
        assert(v.mode == WSAP_VIM_NORMAL && sel.head < length && sel.anchor == sel.head);
        free(text);
    }
    assert(!editor_document_modified(doc) && !editor_document_can_undo(doc));
    sel = (struct wsap_cursor){ 0 };
    send_str(&v, doc, &sel, "jw");
    assert(sel.head == 14);
    send_str(&v, doc, &sel, "yiw");
    assert(v.own.length == 4 && !memcmp(v.own.bytes, "four", 4));
    editor_document_set_read_only(doc, false);
    send_str(&v, doc, &sel, "x");
    assert(editor_document_modified(doc));
    wsap_vim_destroy(&v);
    editor_document_destroy(doc);
}

/* Places one cursor at each | of text, and removes these marks. */
static void load_marked(struct editor_document *doc, struct wsap_cursors *cursors, const char *text)
{
    size_t total = (size_t)editor_text_length(editor_document_text(doc)), used = 0, carets = 0;
    char *plain = malloc(strlen(text) + 1u);
    uint64_t at[16];
    assert(plain);
    for (const char *c = text; *c; ++c) {
        if (*c != '|') plain[used++] = *c;
        else at[carets++] = used;
    }
    assert(carets);
    assert(editor_document_replace(doc, 0, total, plain, used));
    editor_document_break_undo(doc);
    free(plain);
    wsap_cursors_set(cursors, at[0], at[0]);
    for (size_t i = 1; i < carets; ++i)
        assert(wsap_cursors_add(cursors, (struct wsap_cursor){.anchor = at[i], .head = at[i]}, doc));
}

/* Sends keys as a view does. Control characters stand for Ctrl and a letter. */
static void type_keys(struct wsap_vim_state *v, struct editor_document *doc, struct wsap_cursors *cursors,
                      const char *keys)
{
    for (; *keys; ++keys) {
        unsigned char c = (unsigned char)*keys;
        if (v->mode == WSAP_VIM_INSERT && c != 0x1b) {
            assert(wsap_edit_insert(cursors, doc, keys, 1));
            continue;
        }
        bool ctrl = c < 0x20 && c != '\n' && c != 0x1b;
        struct wsap_vim_result res = wsap_vim_handle_keys(
            v, doc, cursors->items, cursors->count, cursors->primary, ctrl ? c + 'a' - 1u : c < 0x20 ? 0 : c,
            c == 0x1b ? WSAP_VIM_KEY_ESC : c == '\n' ? WSAP_VIM_KEY_ENTER : WSAP_VIM_KEY_NONE, ctrl, false);
        assert(res.consumed);
        if (res.collapse) wsap_cursors_collapse_to_primary(cursors);
        else wsap_cursors_normalize(cursors, doc);
    }
}

struct edit_case {
    const char *before, *keys, *after;
};

static bool matches(const struct editor_document *doc, const struct wsap_cursors *cursors,
                    const struct edit_case *c)
{
    char *text = dup_doc(doc), *marked = malloc(strlen(text) + cursors->count + 1u);
    assert(marked);
    size_t used = 0, next = 0;
    for (size_t i = 0;; ++i) {
        if (next < cursors->count && cursors->items[next].head == i) {
            marked[used++] = '|';
            next++;
        }
        if (!(marked[used++] = text[i])) break;
    }
    bool ok = !strcmp(marked, c->after);
    if (!ok) fprintf(stderr, "%s\n--- keys %s gave\n%s\n--- instead of\n%s\n", c->before, c->keys, marked, c->after);
    free(marked);
    free(text);
    return ok;
}

static bool failed;

static void run_cases(const struct edit_case *cases, size_t count, struct wsap_syntax *syntax)
{
    bool ok = true;
    for (size_t i = 0; i < count; ++i) {
        struct wsap_vim_state v;
        struct wsap_cursors cursors;
        struct editor_document *doc = editor_document_create();
        wsap_vim_init(&v);
        wsap_vim_set_enabled(&v, true);
        assert(doc && wsap_cursors_init(&cursors));
        load_marked(doc, &cursors, cases[i].before);
        if (syntax) {
            char *text = dup_doc(doc);
            assert(wsap_syntax_parse(syntax, text, strlen(text)));
            v.syntax = syntax;
            free(text);
        }
        type_keys(&v, doc, &cursors, cases[i].keys);
        ok &= matches(doc, &cursors, &cases[i]);
        wsap_vim_destroy(&v);
        wsap_cursors_free(&cursors);
        editor_document_destroy(doc);
    }
    failed |= !ok;
}
#define RUN_CASES(cases, syntax) run_cases(cases, sizeof(cases) / sizeof(*(cases)), syntax)

static void test_motions(void)
{
    static const struct edit_case CASES[] = {
        {"|foo.bar baz", "W", "foo.bar |baz"},
        {"foo.bar |baz", "B", "|foo.bar baz"},
        {"|foo.bar baz", "E", "foo.ba|r baz"},
        {"foo bar b|az", "ge", "foo ba|r baz"},
        {"foo b.r b|az", "2gE", "fo|o b.r baz"},
        {"|a b  \nc d\n", "g_", "a |b  \nc d\n"},
        {"one\n  t|wo\n  three\n", "+", "one\n  two\n  |three\n"},
        {"one\n  t|wo\n  three\n", "-", "|one\n  two\n  three\n"},
        {"one\n  tw|o\n  three\n", "_", "one\n  |two\n  three\n"},
        {"one\n|two\n  three\n", "\n", "one\ntwo\n  |three\n"},
        {"abc|def", "3|", "ab|cdef"},
        {"on|e\ntwo", "2 ", "one\nt|wo"},
        {"|abcdef", "gM", "abc|def"},
        {"a\nb\n|c\nd", "50%", "a\n|b\nc\nd"},
        {"|One two. Three four.\n\nFive.", ")", "One two. |Three four.\n\nFive."},
        {"One two. Three four.\n\nF|ive.", "2(", "One two. Three four.\n|\nFive."},
        {"f(a, {b, |c}, d)", "[(", "f|(a, {b, c}, d)"},
        {"f(a, {b, |c}, d)", "]}", "f(a, {b, c|}, d)"},
        {"a:\n  b:\n    |c\n  d\ne", "[-", "a:\n  |b:\n    c\n  d\ne"},
        {"a:\n  |b:\n    c\n  d\ne", "]=", "a:\n  b:\n    c\n  |d\ne"},
        {"a:\n  |b:\n    c\n  d\ne", "]+", "a:\n  b:\n    |c\n  d\ne"},
        {"|foo food foo", "]r", "foo food |foo"},
        {"|a,b,c,d", "t,;", "a,|b,c,d"},
        {"|a1b2c3", "2fb", "|a1b2c3"},
        {"|one\ntwo\nthree\nfour\nfive\n", "d2d", "|three\nfour\nfive\n"},
        /* Counts before and after an operator multiply. */
        {"|a b c d e f g h", "2d3w", "|g h"},
    };
    RUN_CASES(CASES, NULL);
}

static void test_operators(void)
{
    static const struct edit_case CASES[] = {
        {"foo |bar\n  baz", "dw", "foo| \n  baz"},
        {"foo |bar baz", "cwx\x1b", "foo |x baz"},
        {"|a\nb\n\nc", "d}", "|\nc"},
        {"one\ntw|o", "dd", "|one"},
        {"  o|ne\ntwo", "ccx\x1b", "  |x\ntwo"},
        {"|one two", "guiwgUiw", "|ONE two"},
        {"o|ne two", "g~~", "|ONE TWO"},
        {"|one two", "gUgU", "|ONE TWO"},
        {"|çağ ŞIK", "gUe", "|ÇAĞ ŞIK"},
        {"|abc", "3~", "AB|C"},
        {"|abc def", "sx\x1b", "|xbc def"},
        {"a|bc\ndef", "Sx\x1b", "|x\ndef"},
        {"|a\n  b\n  c", "J", "a| b\n  c"},
        {"|a\n  b\n  c", "3J", "a b| c"},
        {"|a\n  b", "gJ", "a|  b"},
        {"f(|a\n  )", "J", "f(a|)"},
        {"|one two", "yiwwgRiw", "one |one"},
        {"|one\ntwo", "yyjgRR", "one\n|one"},
        {"|one two", "cxiwwcxiw", "two |one"},
        {"|a\nb\nc\n", "yy2p", "a\n|a\na\nb\nc\n"},
        {"|ab", "x3p", "baa|a"},
        {"a|b", "3ix\x1b", "axx|xb"},
        {"a\n|b", "] ", "a\n|b\n"},
        {"a\n|b", "2[ ", "a\n\n\n|b"},
        {"|one one one", "*cgnx\x1b..", "|x x x"},
        {"a = |-7;", "10\x01", "a = |3;"},
        {"x|0ff 0x0f", "\x01", "x|1ff 0x0f"},
        {"|0x0f", "\x01", "0x1|0"},
        {"id-|9", "\x01", "id-1|0"},
        {"a-|9", "\x18", "a-|8"},
        {"|one  two", "wea!\x1bgixx\x1b", "one  two!x|x"},
        {"|ab", "rx.", "|xb"},
        {"a|bc", "r\n", "a\n|c"},
    };
    RUN_CASES(CASES, NULL);
}

static void test_objects_and_surround(void)
{
    static const struct edit_case CASES[] = {
        {"f(a, |b, c)", "daa", "f(a, |c)"},
        {"f(a, b, |c)", "daa", "f(a, b|)"},
        {"f(a, |[1, 2], c)", "cia0\x1b", "f(a, |0, c)"},
        {"f|(a, b)", "dia", "f(|, b)"},
        {"<p>a <b>b|c</b></p>", "dit", "<p>a <b>|</b></p>"},
        {"<p>a <b>b|c</b></p>", "2dat", "|"},
        {"a\n  b\n  |c\nd", "dii", "a\n|d"},
        {"a:\n  b\n  |c\nd", "dai", "|d"},
        {"a {\n  b\n  |c\n}\nd", "daI", "|d"},
        {"One. T|wo. Three.", "das", "One. |Three."},
        {"One. T|wo. Three.", "cisx\x1b", "One. |x Three."},
        {"a\n\nb|b\nb\n\nc", "dap", "a\n\n|c"},
        {"x |one", "daw", "|x"},
        {"[a, |b]", "dir", "[|]"},
        {"f(a, 'b|c')", "diq", "f(a, '|')"},
        {"|all\nof it", "die", "|"},
        {"|word next", "ysiw)", "|(word) next"},
        {"|word next", "ysiw(", "|( word ) next"},
        {"  w|ord\nnext", "yss\"", "  |\"word\"\nnext"},
        {"(w|ord)", "ds)", "w|ord"},
        {"( w|ord )", "ds(", "w|ord"},
        {"(w|ord)", "cs)]", "[w|ord]"},
        {"(w|ord)", "cs){", "{ w|ord }"},
        {"<a>w|ord</a>", "dst", "w|ord"},
        {"\"w|ord\"", "cs\"'", "'w|ord'"},
        {"|a b", "ysiw)fb.", "(a) |(b)"},
    };
    RUN_CASES(CASES, NULL);
}

static void test_visual_keys(void)
{
    static const struct edit_case CASES[] = {
        {"|one two", "vwU", "|ONE Two"},
        {"|One", "viw~", "|oNE"},
        {"|one\ntwo\nthree", "vjX", "|three"},
        {"|one\ntwo\nthree", "vjSx\x1b", "|x\nthree"},
        {"|one\ntwo\nthree", "VjJ", "one| two\nthree"},
        {"|one two", "viwr-", "|--- two"},
        {"o|ne two", "viwIx\x1b", "|xone two"},
        {"o|ne two", "viwAx\x1b", "one|x two"},
        {"|one two", "viw\x1bwgvd", "| two"},
        {"|a b c d", "vawawd", "|c d"},
        {"f(g(|xy))", "vibibd", "f(|)"},
        {"f(g(|x))", "vibd", "f(g(|))"},
        {"|x 1\nx 1\nx 1\n", "Vjjg\x01", "|x 2\nx 3\nx 4\n"},
        {"|x 1\nx 1\nx 1\n", "Vj2\x01", "|x 3\nx 3\nx 1\n"},
        {"|a\nb\nc\nd", "Vj>jj.", "    a\n    b\n    |c\n    d"},
        {"|a\nb", "V2>", "        |a\nb"},
        {"|one two six", "yiwwviwPwviwP", "one one on|e"},
    };
    RUN_CASES(CASES, NULL);
}

static void test_repeat_and_history(void)
{
    static const struct edit_case CASES[] = {
        {"|a b c", "xx.", "| c"},
        {"|a b c d", "dw2.", "|d"},
        {"|a\nb\nc", "A;\x1bj.j.", "a;\nb;\nc|;"},
        {"|a\nb", "ox\x1b.", "a\nx\n|x\nb"},
        {"|(a) (b)", "ci(x\x1b" "f(.", "(x) (|x)"},
        /* Each command is one undo step, with the text typed after it. */
        {"|one two", "cwfoo\x1b" "u", "|one two"},
        {"|a\nb\nc", "Vjj>u", "|a\nb\nc"},
        {"|a\nb", "ox\x1bu", "|a\nb"},
        {"|a b c", "dw..uu", "|b c"},
        {"|one", "xu\x12", "|ne"},
        {"|a\nb\nc\nd\ne", "xjjxggg;", "\nb\n|\nd\ne"},
        {"|a\nb\nc\nd\ne", "xjjxggg;g;", "|\nb\n\nd\ne"},
        {"|a\nb\nc\nd\ne", "xjjxggg;g;g,", "\nb\n|\nd\ne"},
    };
    RUN_CASES(CASES, NULL);
}

static void test_many_cursors(void)
{
    static const struct edit_case CASES[] = {
        {"|one two\n|one two", "dw", "|two\n|two"},
        {"|one two\n|one two", "cwx\x1b", "|x two\n|x two"},
        {"|one two\n|six ten", "yiwwviwp", "one on|e\nsix si|x"},
        {"|a|b\nc", "dd", "|c"},
        {"|a b\n|c d", "ysiw)", "|(a) b\n|(c) d"},
        {"|a b\n|c d", "xx.", "|\n|"},
        {"|a b\n|c d", "A;\x1b", "a b|;\nc d|;"},
        {"|a b\n|c d", "ved", "|\n|"},
        {"|a b\n|c d", "\x1b", "a b\n|c d"},
        {"|a\n|b\nc", "dwu", "|a\nb\nc"},
        {"|a 1\n|a 1", "\x01", "a |2\na |2"},
    };
    RUN_CASES(CASES, NULL);
}

static void test_symbols(void)
{
#define C_TEXT "// one\n// two\nint a(void)\n{\n    return 1;\n}\n\nint b(void)\n{\n    return %s2;\n}\n"
    static const struct edit_case CASES[] = {
        {"|int a(void)\n{\n    return 1;\n}\n\nint b(void)\n{\n    return 2;\n}\n", "]m",
         "int a(void)\n{\n    return 1;\n}\n\n|int b(void)\n{\n    return 2;\n}\n"},
        {"int a(void)\n{\n    return 1;\n}\n\nint b(void)\n{\n    ret|urn 2;\n}\n", "dif",
         "int a(void)\n{\n    return 1;\n}\n\nint b(void)\n{\n|}\n"},
        {"int a(void)\n{\n    ret|urn 1;\n}\n\nint b(void)\n{\n    return 2;\n}\n", "daf",
         "|\nint b(void)\n{\n    return 2;\n}\n"},
        {"int a(void)\n{\n    ret|urn 1;\n}\n", "]M", "int a(void)\n{\n    return 1;\n|}\n"},
        {"int |a;\n// one\n// two\nint b;\n", "]/", "int a;\n|// one\n// two\nint b;\n"},
        {"int a;\n// one\n// |two\nint b;\n", "dgc", "int a;\n|int b;\n"},
        {"int |a;\nint b;\n", "gcc", "// int |a;\nint b;\n"},
        {"// int |a;\nint b;\n", "gcc", "int |a;\nint b;\n"},
        {"|int a;\nint b;\n", "gcj", "// |int a;\n// int b;\n"},
        {"|int a;\nint b;\n", "Vjgc", "|// int a;\n// int b;\n"},
        {"int |a;\n", "gbiw", "int |/* a */;\n"},
    };
    struct wsap_syntax *syntax = wsap_syntax_create(WSAP_LANG_C);
    assert(syntax);
    RUN_CASES(CASES, syntax);
    wsap_syntax_destroy(syntax);
}

static void test_bound_comments(void)
{
    struct editor_text *text = editor_text_create();
    struct wsap_syntax *syntax = wsap_syntax_create(WSAP_LANG_C);
    const char source[] = "x;\n  // a\n\t// b\ny; // c\n";
    assert(text && syntax && editor_text_set(text, source, sizeof(source) - 1));
    wsap_syntax_bind(syntax, text);
    uint64_t at;
    assert(vim_comment(text, syntax, 0, true, &at) && at == 5);
    assert(vim_comment(text, syntax, at, true, &at) && at == 19);
    assert(vim_comment(text, syntax, at, false, &at) && at == 5);
    struct vim_range range;
    assert(vim_object(text, syntax, 12, 'C', false, 1, &range));
    assert(range.linewise && range.start == 3 && range.end == 16);

    /* The next motion must see the edit without an explicit parse. */
    assert(editor_text_replace(text, 5, 4, "z;", 2));
    assert(vim_comment(text, syntax, 0, true, &at) && at == 9);
    assert(vim_object(text, syntax, at, 'C', false, 1, &range));
    assert(range.linewise && range.start == 8 && range.end == 14);
    wsap_syntax_clear_cache(syntax);
    assert(vim_comment(text, syntax, at, true, &at) && at == 17);
    assert(vim_object(text, syntax, at, 'C', false, 1, &range));
    assert(!range.linewise && range.start == 17 && range.end == 21);
    wsap_syntax_destroy(syntax);
    editor_text_destroy(text);
}

static void test_host_requests(void)
{
    struct wsap_vim_state v;
    wsap_vim_init(&v);
    wsap_vim_set_enabled(&v, true);
    struct editor_document *doc = editor_document_create();
    struct wsap_cursor sel;
    set_doc(doc, &sel, "one\ntwo\nthree\nfour\nfive\nsix");
    struct wsap_vim_result res = send_str(&v, doc, &sel, "3]d");
    assert(res.action == WSAP_VIM_ACT_COMMAND && res.arg == 3 && !strcmp(res.text, "editor::GoToDiagnostic"));
    res = send_str(&v, doc, &sel, "3gt");
    assert(res.action == WSAP_VIM_ACT_TAB && res.arg == 3);
    expect_command(&v, doc, &sel, "gt", "pane::ActivateNextItem");
    expect_command(&v, doc, &sel, "zc", "editor::Fold");
    for (const char *key = "oOpuU"; *key; ++key) {
        send_str(&v, doc, &sel, "d");
        res = send_key(&v, doc, &sel, (uint32_t)*key, WSAP_VIM_KEY_NONE, false);
        assert(res.action == WSAP_VIM_ACT_HUNK && res.arg == (uint32_t)*key && !v.pending_op);
    }
    assert(send_str(&v, doc, &sel, "gx").action == WSAP_VIM_ACT_OPEN_URL);
    assert(send_str(&v, doc, &sel, "gf").action == WSAP_VIM_ACT_OPEN_FILE);
    send_str(&v, doc, &sel, ":wqa");
    res = send_key(&v, doc, &sel, 0, WSAP_VIM_KEY_ENTER, false);
    assert(res.action == WSAP_VIM_ACT_COMMAND && !strcmp(res.text, "workspace::SaveAll zed::Quit"));
    send_str(&v, doc, &sel, ":frob");
    res = send_key(&v, doc, &sel, 0, WSAP_VIM_KEY_ENTER, false);
    assert(res.action == WSAP_VIM_ACT_UNKNOWN && !strcmp(res.text, "frob"));

    /* The view shows lines 1 to 4 of 6. */
    v.view_first = 1;
    v.view_last = 4;
    send_str(&v, doc, &sel, "H");
    assert(sel.head == offset_of(doc, "two"));
    send_str(&v, doc, &sel, "L");
    assert(sel.head == offset_of(doc, "five"));
    send_str(&v, doc, &sel, "M");
    assert(sel.head == offset_of(doc, "three"));
    res = send_key(&v, doc, &sel, 'd', WSAP_VIM_KEY_NONE, true);
    assert(res.action == WSAP_VIM_ACT_SCROLL && res.delta == 1 && sel.head == offset_of(doc, "five"));
    res = send_key(&v, doc, &sel, 'y', WSAP_VIM_KEY_NONE, true);
    assert(res.action == WSAP_VIM_ACT_SCROLL && res.delta == -1 && sel.head == offset_of(doc, "four"));
    assert(send_str(&v, doc, &sel, "zz").action == WSAP_VIM_ACT_SCROLL_CARET);
    assert(!send_key(&v, doc, &sel, 'q', WSAP_VIM_KEY_NONE, true).consumed);

    /* A selection from the host turns on Visual mode. */
    sel = (struct wsap_cursor){.anchor = 4, .head = 7};
    struct wsap_cursors cursors = {.items = &sel, .count = 1, .capacity = 1};
    wsap_vim_follow_selections(&v, editor_document_text(doc), &cursors, false);
    assert(v.mode == WSAP_VIM_VISUAL && v.visual_anchor == 4 && v.visual_head == 6);
    send_str(&v, doc, &sel, "d");
    expect_doc(doc, "one\n\nthree\nfour\nfive\nsix");
    wsap_vim_destroy(&v);
    editor_document_destroy(doc);
}

/* A collapsed section counts as one line. '|' marks the caret. */
static void test_collapsed_sections(void)
{
    static const struct {
        const char *before, *keys, *after;
    } cases[] = {
        {"a|a\nbb{\n  c\n}\ndd\nee", "jj", "aa\nbb{\n  c\n}\nd|d\nee"},
        {"aa\nbb{\n  c\n}\nd|d\nee", "k", "aa\nb|b{\n  c\n}\ndd\nee"},
        {"a|a\nbb{\n  c\n}\ndd\nee", "3j", "aa\nbb{\n  c\n}\ndd\ne|e"},
        {"a|a\nbb{\n  c\n}\ndd\nee", "+", "aa\n|bb{\n  c\n}\ndd\nee"},
        {"aa\nbb{\n  c\n}\nd|d\nee", "-", "aa\n|bb{\n  c\n}\ndd\nee"},
        {"a|a\nbb{\n  c\n}\ndd\nee", "3$", "aa\nbb{\n  c\n}\nd|d\nee"},
        {"|aa\nbb{\n  c\n}\ndd\nee", "wwww", "aa\nbb{\n  c\n}\ndd\n|ee"},
        {"aa\nbb{\n  c\n}\n|dd\nee", "b", "aa\nbb|{\n  c\n}\ndd\nee"},
        {"aa\nbb|{\n  c\n}\ndd\nee", "e", "aa\nbb{\n  c\n}\nd|d\nee"},
        {"aa\nb|b{\n  c\n}\ndd\nee", "dd", "aa\n|dd\nee"},
        {"a|a\nbb{\n  c\n}\ndd\nee", "2dd", "|dd\nee"},
        {"a|a\nbb{\n  c\n}\ndd\nee", "dj", "|dd\nee"},
        {"aa\nb|b{\n  c\n}\ndd\nee", "yyjp", "aa\nbb{\n  c\n}\ndd\n|bb{\n  c\n}\nee"},
        {"a|a\nbb{\n  c\n}\ndd\nee", "yyjp", "aa\nbb{\n  c\n}\n|aa\ndd\nee"},
        {"a|a\nbb{\n  c\n}\ndd\nee", "yyjP", "aa\n|aa\nbb{\n  c\n}\ndd\nee"},
        {"a|a\nbb{\n  c\n}\ndd\nee", "jVd", "aa\n|dd\nee"},
        {"a|a\nbb{\n  c\n}\ndd\nee", "Vjd", "|dd\nee"},
        {"aa\nbb{\n  c\n}\nd|d\nee", "Vkd", "aa\n|ee"},
        {"aa\nb|b{\n  c\n}\ndd\nee", "o", "aa\nbb{\n  c\n}\n|\ndd\nee"},
        {"aa\nb|b{\n  c\n}\ndd\nee", "O", "aa\n|\nbb{\n  c\n}\ndd\nee"},
        /* An operator takes the text as it is. */
        {"aa\n|bb{\n  c\n}\ndd\nee", "d2w", "aa\n|\n  c\n}\ndd\nee"},
        /* Nothing is visible after the section. */
        {"aa\nb|b{\n  c\n}", "j", "aa\nb|b{\n  c\n}"},
        {"a|a\nbb{\n  c\n}", "G", "aa\n|bb{\n  c\n}"},
        {"aa\n|bb{\n  c\n}", "wwww", "aa\nbb|{\n  c\n}"},
    };
    struct wsap_vim_state v;
    wsap_vim_init(&v);
    wsap_vim_set_enabled(&v, true);
    struct editor_document *doc = editor_document_create();
    struct editor_folds *folds = editor_folds_create();
    editor_folds_track(folds, doc);
    v.folds = folds;
    struct wsap_cursor sel;
    for (size_t i = 0u; i < sizeof(cases) / sizeof(*cases); ++i) {
        char text[128];
        size_t caret = strcspn(cases[i].before, "|");
        snprintf(text, sizeof(text), "%.*s%s", (int)caret, cases[i].before, cases[i].before + caret + 1u);
        send_key(&v, doc, &sel, 0, WSAP_VIM_KEY_ESC, false);
        set_doc(doc, &sel, text);
        editor_folds_remove(folds, 0, UINT32_MAX, false);
        assert(editor_folds_add(folds, 1, 3, NULL));
        sel.anchor = sel.head = caret;
        send_str(&v, doc, &sel, cases[i].keys);
        char *after = dup_doc(doc), marked[160];
        snprintf(marked, sizeof(marked), "%.*s|%s", (int)sel.head, after, after + sel.head);
        if (strcmp(marked, cases[i].after))
            fprintf(stderr, "%s: got [%s], expected [%s]\n", cases[i].keys, marked, cases[i].after);
        assert(!strcmp(marked, cases[i].after));
        free(after);
    }
    /* H, M, L, and Ctrl+D count visible lines. */
    send_key(&v, doc, &sel, 0, WSAP_VIM_KEY_ESC, false);
    set_doc(doc, &sel, "0\n1\n2\n3\n4\n5\n6\n7\n8\n9");
    editor_folds_remove(folds, 0, UINT32_MAX, false);
    assert(editor_folds_add(folds, 1, 4, NULL));
    v.view_first = 0;
    v.view_last = 6;
    send_str(&v, doc, &sel, "M");
    assert(sel.head == offset_of(doc, "1"));
    send_str(&v, doc, &sel, "2L");
    assert(sel.head == offset_of(doc, "5"));
    send_str(&v, doc, &sel, "gg");
    struct wsap_vim_result res = send_key(&v, doc, &sel, 'd', WSAP_VIM_KEY_NONE, true);
    assert(res.action == WSAP_VIM_ACT_SCROLL && res.delta == 2 && sel.head == offset_of(doc, "5"));
    wsap_vim_destroy(&v);
    editor_folds_destroy(folds);
    editor_document_destroy(doc);
}

static void follow(struct wsap_vim_state *v, struct editor_document *doc, struct wsap_cursors *cursors,
                   uint64_t anchor, uint64_t head, bool edited)
{
    wsap_cursors_set(cursors, anchor, head);
    wsap_vim_follow_selections(v, editor_document_text(doc), cursors, edited);
}

/* The mode follows selections of the host, and y and d act on them. */
static void test_host_selections(void)
{
    struct wsap_vim_state v;
    wsap_vim_init(&v);
    wsap_vim_set_enabled(&v, true);
    struct wsap_vim_register shared = {0};
    v.shared = &shared;
    struct editor_document *doc = editor_document_create();
    struct wsap_cursor first;
    set_doc(doc, &first, "one two\nthr\xC3\xA9" "e\nfour\n");
    const struct editor_text *text = editor_document_text(doc);
    struct wsap_cursors cursors;
    assert(wsap_cursors_init(&cursors));

    follow(&v, doc, &cursors, 4, 7, false);
    assert(v.mode == WSAP_VIM_VISUAL && v.visual_anchor == 4 && v.visual_head == 6);
    follow(&v, doc, &cursors, 13, 8, false);
    assert(v.mode == WSAP_VIM_VISUAL && v.visual_anchor == 11 && v.visual_head == 8);
    follow(&v, doc, &cursors, 9, 9, false);
    assert(v.mode == WSAP_VIM_NORMAL);
    send_str(&v, doc, &cursors.items[0], "i");
    follow(&v, doc, &cursors, 0, 3, false);
    assert(v.mode == WSAP_VIM_INSERT);
    send_key(&v, doc, &cursors.items[0], 0, WSAP_VIM_KEY_ESC, false);

    /* A move of the host extends the selection from its first character. */
    wsap_cursors_set(&cursors, 0, 0);
    send_str(&v, doc, &cursors.items[0], "v");
    wsap_vim_open_selections(&v, text, &cursors, false);
    assert(cursors.items[0].anchor == 0 && cursors.items[0].head == 0);
    wsap_cursors_move_line_end(&cursors, doc, true);
    wsap_vim_close_selections(&v, text, &cursors, false);
    assert(cursors.items[0].head == 7 && v.visual_head == 6);
    wsap_vim_open_selections(&v, text, &cursors, true);
    assert(cursors.items[0].head == 7);
    wsap_cursors_move_word_next_end(&cursors, doc, true);
    wsap_vim_close_selections(&v, text, &cursors, true);
    assert(cursors.items[0].head == 14 && v.visual_head == 13);
    send_str(&v, doc, &cursors.items[0], "y");
    assert(v.mode == WSAP_VIM_NORMAL && !strcmp(shared.bytes, "one two\nthr\xC3\xA9" "e"));

    /* Visual line mode keeps whole lines, and its caret, as the host moves it. */
    wsap_cursors_set(&cursors, 1, 1);
    send_str(&v, doc, &cursors.items[0], "V");
    wsap_vim_open_selections(&v, text, &cursors, false);
    assert(cursors.items[0].head == 1);
    wsap_cursors_move_down(&cursors, doc, true);
    wsap_vim_close_selections(&v, text, &cursors, false);
    assert(v.mode == WSAP_VIM_VISUAL_LINE && cursors.items[0].anchor == 0 && cursors.items[0].head == 15);
    assert(v.visual_anchor == 1 && v.visual_head == 9);
    /* An edit keeps it too, but another selection does not. */
    assert(editor_document_insert(doc, 0, "  ", 2));
    follow(&v, doc, &cursors, 2, 17, true);
    assert(v.mode == WSAP_VIM_VISUAL_LINE && cursors.items[0].anchor == 0 && cursors.items[0].head == 17);
    follow(&v, doc, &cursors, 2, 5, false);
    assert(v.mode == WSAP_VIM_VISUAL && cursors.items[0].anchor == 2 && cursors.items[0].head == 5);

    /* Each of several selections keeps its own ends. */
    wsap_cursors_set(&cursors, 2, 5);
    assert(wsap_cursors_add(&cursors, (struct wsap_cursor){.anchor = 10, .head = 13}, doc));
    wsap_vim_follow_selections(&v, text, &cursors, false);
    wsap_vim_open_selections(&v, text, &cursors, false);
    assert(cursors.items[0].head == 4 && cursors.items[1].head == 12);
    wsap_cursors_move_right(&cursors, doc, true);
    wsap_vim_close_selections(&v, text, &cursors, false);
    assert(cursors.count == 2 && cursors.items[0].anchor == 2 && cursors.items[0].head == 6);
    assert(cursors.items[1].anchor == 10 && cursors.items[1].head == 15);
    wsap_cursors_free(&cursors);
    wsap_vim_destroy(&v);
    wsap_vim_register_clear(&shared);
    editor_document_destroy(doc);
}

static void test_chunk_boundaries(void)
{
    struct editor_text *text = editor_text_create();
    assert(text);
    /* Empty buffer and EOF. */
    assert(vim_byte(text, 0u) == 0u);
    assert(vim_byte(text, 1000u) == 0u);
    assert(vim_next(text, 0u, 0u) == 0u);
    assert(vim_prev(text, 0u) == 0u);
    assert(vim_word_forward(text, 0u, false) == 0u);
    assert(vim_word_forward(text, 5u, false) == 5u);
    assert(vim_word_back(text, 0u, false) == 0u);
    assert(vim_word_end(text, 0u, false) == 0u);
    assert(vim_word_end_back(text, 0u, false) == 0u);

    /* Scan long runs of whitespace in both directions. */
    char spaces[604];
    memset(spaces, ' ', 600);
    memcpy(spaces + 600, "word", 4);
    assert(editor_text_set(text, spaces, sizeof(spaces)));
    assert(vim_byte(text, 0u) == ' ' && vim_byte(text, 255u) == ' ' &&
           vim_byte(text, 256u) == ' ' && vim_byte(text, 511u) == ' ' &&
           vim_byte(text, 512u) == ' ');
    assert(vim_byte(text, 603u) == 'd' && vim_byte(text, 604u) == 0u &&
           vim_byte(text, 10000u) == 0u);
    assert(vim_next(text, 603u, 604u) == 604u && vim_next(text, 604u, 604u) == 604u);
    assert(vim_prev(text, 604u) == 603u && vim_prev(text, 0u) == 0u);
    assert(vim_word_forward(text, 0u, false) == 600u);
    assert(vim_word_forward(text, 255u, false) == 600u);
    assert(vim_word_forward(text, 512u, false) == 600u);
    assert(vim_word_forward(text, 600u, false) == 604u);
    assert(vim_word_end(text, 0u, false) == 603u);
    assert(vim_word_end(text, 255u, false) == 603u);
    assert(vim_word_back(text, 600u, false) == 0u);
    assert(vim_word_back(text, 604u, false) == 600u);
    assert(vim_word_end_back(text, 600u, false) == 0u);
    assert(vim_word_end_back(text, 604u, false) == 603u);

    /* Split the bytes of é and € across the original and inserted text. */
    spaces[255] = (char)0xC3;
    spaces[511] = (char)0xE2;
    spaces[513] = (char)0xAC;
    assert(editor_text_set(text, spaces, sizeof(spaces)));
    assert(editor_text_replace(text, 256, 1, "\xA9", 1));
    assert(editor_text_replace(text, 512, 1, "\x82", 1));
    assert(vim_byte(text, 255u) == 0xC3u && vim_byte(text, 256u) == 0xA9u);
    assert(vim_byte(text, 511u) == 0xE2u && vim_byte(text, 512u) == 0x82u &&
           vim_byte(text, 513u) == 0xACu && vim_byte(text, 604u) == 0u);
    assert(vim_next(text, 254u, 604u) == 255u);
    assert(vim_next(text, 255u, 604u) == 257u);
    assert(vim_next(text, 256u, 604u) == 257u);
    assert(vim_next(text, 510u, 604u) == 511u);
    assert(vim_next(text, 511u, 604u) == 514u);
    assert(vim_next(text, 603u, 604u) == 604u);
    assert(vim_next(text, 604u, 604u) == 604u);
    assert(vim_next(text, 5u, 3u) == 3u);
    assert(vim_prev(text, 514u) == 511u);
    assert(vim_prev(text, 513u) == 511u);
    assert(vim_prev(text, 512u) == 511u);
    assert(vim_prev(text, 511u) == 510u);
    assert(vim_prev(text, 257u) == 255u);
    assert(vim_prev(text, 0u) == 0u);
    assert(vim_word_forward(text, 0u, false) == 255u);
    assert(vim_word_forward(text, 255u, false) == 511u);
    assert(vim_word_forward(text, 511u, false) == 600u);
    assert(vim_word_forward(text, 600u, false) == 604u);
    assert(vim_word_back(text, 600u, false) == 511u);
    assert(vim_word_back(text, 511u, false) == 255u);
    assert(vim_word_back(text, 255u, false) == 0u);
    assert(vim_word_end(text, 0u, false) == 255u);
    assert(vim_word_end(text, 255u, false) == 511u);
    assert(vim_word_end(text, 511u, false) == 603u);
    assert(vim_word_end_back(text, 600u, false) == 511u);
    assert(vim_word_end_back(text, 511u, false) == 255u);
    editor_text_destroy(text);
}

static void test_fragmented_motions(void)
{
    static const char line[] = "First.  Next\r\n\r\n\"ab\\\"c\" z";
    struct editor_text *text = editor_text_create();
    assert(text);
    for (size_t i = sizeof(line) - 1; i; --i)
        assert(editor_text_insert(text, 0, line + i - 1, 1));

    assert(vim_sentence(text, 0, true) == 8);
    assert(vim_sentence(text, 8, true) == 14);
    assert(vim_sentence(text, 16, false) == 14);
    struct vim_range range;
    assert(vim_object(text, NULL, 2, 's', false, 1, &range));
    assert(range.start == 0 && range.end == 6);
    assert(vim_object(text, NULL, 20, '"', false, 1, &range));
    assert(range.start == 17 && range.end == 22);
    uint64_t hit;
    assert(vim_find_char(text, 16, '"', true, false, 2, &hit) && hit == 22);
    assert(vim_find_char(text, 24, '"', false, true, 2, &hit) && hit == 21);
    assert(!vim_find_char(text, 8, '"', true, false, 1, &hit));
    editor_text_destroy(text);
}

static void test_copy_window_bounds(void)
{
    struct editor_text *text = editor_text_create();
    assert(text && editor_text_set(text, "()", 2));
    struct vim_range range;
    uint64_t match = 0;
    const uint64_t offsets[] = {4u, UINT64_MAX};
    for (size_t i = 0u; i < sizeof(offsets) / sizeof(offsets[0]); ++i) {
        uint64_t off = offsets[i];
        assert(!vim_object(text, NULL, off, 'b', false, 1, &range));
        assert(!vim_object(text, NULL, off, 'b', true, 1, &range));
        assert(!vim_object(text, NULL, off, 'a', false, 1, &range));
        assert(!vim_object(text, NULL, off, 't', false, 1, &range));
        assert(!vim_unmatched(text, off, '(', 1, &match));
        assert(!vim_unmatched(text, off, ')', 1, &match));
        assert(!vim_match_bracket(text, off, &match));
    }
    assert(vim_object(text, NULL, 0u, 'b', true, 1, &range));
    assert(range.start == 0u && range.end == 2u);
    assert(vim_match_bracket(text, 0u, &match) && match == 1u);
    editor_text_destroy(text);

    /* Stale visual endpoints clamp when the document shrinks. */
    const char *keys[] = {"vib", "vi(", "va("};
    for (size_t i = 0u; i < sizeof(keys) / sizeof(keys[0]); ++i) {
        struct wsap_vim_state v;
        wsap_vim_init(&v);
        wsap_vim_set_enabled(&v, true);
        struct editor_document *doc = editor_document_create();
        struct wsap_cursor sel;
        set_doc(doc, &sel, "abc (def) ghi");
        send_str(&v, doc, &sel, "v$");
        assert(v.mode == WSAP_VIM_VISUAL && v.visual_head > 2u);
        assert(editor_document_replace(doc, 0u, editor_text_length(editor_document_text(doc)), "()", 2u));
        send_str(&v, doc, &sel, keys[i]);
        uint64_t total = editor_text_length(editor_document_text(doc));
        assert(sel.anchor <= total && sel.head <= total);
        assert(v.visual_anchor <= total && v.visual_head <= total);
        wsap_vim_destroy(&v);
        editor_document_destroy(doc);
    }
}

static void test_edge_cases(void)
{
    /* Invalid UTF-8 lead byte must not swallow the following ASCII byte. */
    size_t out_len = 0;
    char *cased = vim_change_case("\xC3" "A", 2, 'u', &out_len);
    assert(cased && out_len == 2 && (unsigned char)cased[0] == 0xC3 && cased[1] == 'a');
    free(cased);
    cased = vim_change_case("\xF0\x9F\x98\x80" "a", 5, 'U', &out_len);
    assert(cased && out_len == 5 && memcmp(cased, "\xF0\x9F\x98\x80" "A", 5) == 0);
    free(cased);

    /* Decimal overflow returns false instead of signed UB; embedded NUL does not start 0b. */
    struct editor_text *text = editor_text_create();
    assert(text && editor_text_set(text, "999999999999999999", 18));
    struct vim_range range = {0};
    char out[80];
    assert(!vim_add_to_number(text, 0, INT64_MAX, &range, out));
    assert(editor_text_set(text, "0b\0" "5", 4));
    assert(vim_add_to_number(text, 0, 1, &range, out) && strcmp(out, "1") == 0);
    assert(range.start == 0 && range.end == 1);
    uint64_t match = 0;
    assert(!vim_unmatched(text, 0, '(', 0, &match));
    assert(!vim_match_bracket(text, 100, &match));
    editor_text_destroy(text);

    /* Embedded NUL bytes must not count as indentation in linewise change. */
    struct wsap_vim_state v;
    wsap_vim_init(&v);
    wsap_vim_set_enabled(&v, true);
    struct editor_document *doc = editor_document_create();
    assert(doc && editor_document_insert(doc, 0, "\0abc\n", 5));
    struct wsap_cursor sel = {0};
    send_str(&v, doc, &sel, "cc");
    assert(sel.head == 0 && editor_text_length(editor_document_text(doc)) == 1);
    wsap_vim_destroy(&v);
    editor_document_destroy(doc);
}

int main(void)
{
    test_yank_clipboard();
    test_collapsed_sections();
    test_host_selections();
    test_visual_yank_and_put();
    test_visual_wrap();
    test_word_search();
    test_navigation_and_pairs();
    test_disabled_and_null_safety();
    test_motions_and_counts();
    test_operators_text_objects_and_undo();
    test_pending_arguments();
    test_insert_visual_and_ex_commands();
    test_read_only();
    test_motions();
    test_operators();
    test_objects_and_surround();
    test_visual_keys();
    test_repeat_and_history();
    test_many_cursors();
    test_symbols();
    test_bound_comments();
    test_host_requests();
    test_chunk_boundaries();
    test_fragmented_motions();
    test_copy_window_bounds();
    test_edge_cases();
    assert(!failed);
    printf("PASS: vim tests\n");
    return 0;
}
