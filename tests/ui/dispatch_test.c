#define _POSIX_C_SOURCE 200809L

#include <assert.h>
#include <wui_tk/input.h>
#include "../terminal/capture.h"
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "editor/document.h"
#include "editor/text.h"
#include "ide/actions.h"
#include "ui/dispatch.h"
#include "ui/dnd.h"
#include "ui/modals.h"
#include "ui/workspace.h"
#include "../test_support.h"

static const char SAMPLE_SOURCE[] =
    "int add(int a, int b) {\n"
    "    int sum = a + b;\n"
    "    return sum;\n"
    "}\n"
    "\n"
    "int main(void) {\n"
    "    return add(1, 2);\n"
    "}\n";

#ifdef __APPLE__
static const uint32_t TEST_ACCEL = WUI_TK_UI_MOD_SUPER;
#else
static const uint32_t TEST_ACCEL = WUI_TK_UI_MOD_CTRL;
#endif

static wui_tk_ui_event make_key_press(wui_tk_ui_key key, uint32_t text, uint32_t mods)
{
    return wui_tk_ui_event_key((wui_tk_key_event){
        .key = key, .text = text, .mods = mods, .pressed = true,
    }, 0);
}

static void press_key(wsap_editor_view *view, wui_tk_ui_key key, uint32_t text, uint32_t mods)
{
    wui_tk_ui_event event = make_key_press(key, text, mods);
    assert(wui_tk_widget_event(&view->widget, &event));
}

static void test_default_shortcuts(const char *root)
{
    char path[PATH_MAX];
    test_path_join(path, sizeof(path), root, "keys.txt");
    test_write_string(path, "abc\ndef\n");

    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    assert(wsap_ide_open_file(&ide, path, 1u, 1u));
    wsap_editor_view *view = wsap_ide_active_editor(&ide);
    assert(view);
    press_key(view, WUI_TK_UI_KEY_RIGHT, 0, 0);
    assert(wsap_cursors_primary_const(&view->cursors)->head == 1);
    press_key(view, WUI_TK_UI_KEY_DOWN, 0, 0);
    assert(wsap_cursors_primary_const(&view->cursors)->head == 5);
    press_key(view, WUI_TK_UI_KEY_LEFT, 0, 0);
    assert(wsap_cursors_primary_const(&view->cursors)->head == 4);
    press_key(view, WUI_TK_UI_KEY_UP, 0, 0);
    assert(wsap_cursors_primary_const(&view->cursors)->head == 0);

    bool open = ide.settings.bottom_dock_open;
    press_key(view, WUI_TK_UI_KEY_CHAR, 'j', TEST_ACCEL);
    assert(ide.settings.bottom_dock_open == !open);
    press_key(view, WUI_TK_UI_KEY_CHAR, 'p', TEST_ACCEL);
    assert(ide.modal_kind == WSAP_MODAL_FILE_FINDER);
    wsap_ide_destroy(&ide);
}

static void check_selection(const wsap_editor_view *view, const char *expected,
                            uint64_t anchor, uint64_t head)
{
    char *text = editor_text_dup(editor_document_text(view->doc), NULL);
    assert(text && strcmp(text, expected) == 0);
    free(text);
    const struct wsap_cursor *cursor = wsap_cursors_primary_const(&view->cursors);
    assert(cursor && cursor->head == head && cursor->anchor == anchor);
}

static void check_editor(const wsap_editor_view *view, const char *expected, uint64_t caret)
{
    check_selection(view, expected, caret, caret);
}

static void test_skip_match(void)
{
    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    wsap_editor_view *view = wsap_ide_open_new_file(&ide)->editor;
    const char *text = "cat cat cat";
    assert(editor_document_insert(view->doc, 0, text, strlen(text)));
    wsap_cursors_set(&view->cursors, 0, 0);
    press_key(view, WUI_TK_UI_KEY_CHAR, 'd', TEST_ACCEL);
    press_key(view, WUI_TK_UI_KEY_CHAR, 'd', TEST_ACCEL);
    check_selection(view, text, 4, 7);
    assert(view->cursors.count == 2);

    press_key(view, WUI_TK_UI_KEY_CHAR, 'k', TEST_ACCEL);
    press_key(view, WUI_TK_UI_KEY_CHAR, 'd', TEST_ACCEL);
    check_selection(view, text, 8, 11);
    assert(view->cursors.count == 2 && view->cursors.items[0].anchor == 0);
    assert(wsap_dispatch_action(&ide, WSAP_ACT_EDITOR_UNDO_SELECTION, NULL));
    check_selection(view, text, 4, 7);
    assert(wsap_dispatch_action(&ide, WSAP_ACT_EDITOR_REDO_SELECTION, NULL));
    check_selection(view, text, 8, 11);

    assert(wsap_dispatch_action(&ide, WSAP_ACT_EDITOR_SELECT_PREVIOUS, "{\"replace_newest\":true}"));
    check_selection(view, text, 4, 7);
    assert(view->cursors.count == 2 && view->cursors.items[0].anchor == 0);
    wsap_ide_destroy(&ide);
}

static void test_line_commands(void)
{
    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    wsap_editor_view *view = wsap_ide_open_new_file(&ide)->editor;
    assert(editor_document_insert(view->doc, 0, "b\na\na\n", 6));
    wsap_cursors_set(&view->cursors, 0, 0);
    view->read_only = true;
    assert(wsap_dispatch_action(&ide, WSAP_ACT_EDITOR_SORT_LINES_ASCENDING, NULL));
    check_editor(view, "b\na\na\n", 0);
    view->read_only = false;
    assert(wsap_dispatch_action(&ide, WSAP_ACT_EDITOR_SORT_LINES_ASCENDING, NULL));
    check_editor(view, "a\na\nb\n", 0);
    assert(wsap_dispatch_action(&ide, WSAP_ACT_EDITOR_SORT_LINES_DESCENDING, NULL));
    check_editor(view, "b\na\na\n", 0);
    assert(wsap_dispatch_action(&ide, WSAP_ACT_EDITOR_REMOVE_DUPLICATE_LINES, NULL));
    check_editor(view, "b\na\n", 0);
    wsap_ide_destroy(&ide);
}

static void type_keys(wsap_editor_view *view, const char *keys)
{
    wui_tk_ui_event text = wui_tk_ui_event_text(keys, strlen(keys), 0);
    assert(wui_tk_widget_event(&view->widget, &text));
}

static wsap_action_id binding(wsap_ide *ide, const char *keys)
{
    wsap_ctx_kv kv[8];
    wsap_context_env env;
    wsap_ide_fill_context(ide, NULL, NULL, kv, 8, NULL, &env);
    wsap_keystroke stroke;
    assert(wsap_keystroke_parse(keys, &stroke));
    wsap_key_match match = { 0 };
    wsap_keymap_resolve(ide->keymap, NULL, 0, &stroke, &env, &match, NULL, 0, NULL);
    return match.action_id;
}

static void test_shifted_shortcuts(void)
{
    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    wsap_ide_build_ui(&ide);
    assert(wsap_ide_open_new_file(&ide));
    wsap_keymap_destroy(ide.keymap);
    ide.keymap = wsap_keymap_create();
    assert(wsap_keymap_add_binding(ide.keymap, NULL, "ctrl-shift-`", "workspace::NewFile", NULL, true, NULL));
    wui_tk_input_key_event native = { .codepoint = '"', .shifted = 0xE9, .base = '`' };
    wui_tk_key_event ev = { .pressed = true, .key = WUI_TK_UI_KEY_CHAR, .text = native.shifted,
                            .mods = WUI_TK_UI_MOD_CTRL | WUI_TK_UI_MOD_SHIFT, .native = &native };
    size_t count = ide.active_pane->tab_count;
    assert(wsap_ide_handle_key(&ide, &ev) && ide.active_pane->tab_count == count + 1);
    native.consumed_mods = WUI_TK_INPUT_MOD_ALT | WUI_TK_INPUT_MOD_CTRL;
    assert(!wsap_ide_handle_key(&ide, &ev));
    native.consumed_mods = 0;
    native.codepoint = '`';
    native.base = 'x';
    ev.text = native.shifted = '~';
    assert(wsap_ide_handle_key(&ide, &ev) && ide.active_pane->tab_count == count + 2);
    assert(wsap_keymap_add_binding(ide.keymap, NULL, "ctrl-shift-~", NULL, NULL, true, NULL));
    assert(!wsap_ide_handle_key(&ide, &ev) && ide.active_pane->tab_count == count + 2);
    wsap_ide_destroy(&ide);
}

static void test_vim_shortcuts(const char *root)
{
    char first[PATH_MAX], second[PATH_MAX];
    test_path_join(first, sizeof(first), root, "first.txt");
    test_path_join(second, sizeof(second), root, "second.txt");
    const char *sample = "one one_extra éone One one\ntwo one";
    test_write_string(first, sample);
    test_write_string(second, "test\nnext");
    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    ide.settings.lsp_enabled = false;
    assert(wsap_ide_open_file(&ide, first, 1, 2));
    wsap_editor_view *ev = wsap_ide_active_editor(&ide);
    assert(binding(&ide, "ctrl-o") != WSAP_ACT_PANE_GO_BACK);
    assert(binding(&ide, "cmd-shift-h") != WSAP_ACT_WORKSPACE_ACTIVATE_PANE_LEFT);
    ide.settings.vim_mode = true;
    wsap_ide_sync_editor_vim(&ide, ev);
    assert(binding(&ide, "ctrl-o") == WSAP_ACT_PANE_GO_BACK);
    type_keys(ev, "*");
    check_editor(ev, sample, strstr(sample, "one\n") - sample);
    assert(ev->search_match_count == 3 && ev->search_active_index == 1);
    type_keys(ev, "n");
    assert(ev->search_active_index == 2);
    press_key(ev, WUI_TK_UI_KEY_CHAR, 'o', WUI_TK_UI_MOD_CTRL);
    check_editor(ev, sample, strstr(sample, "one\n") - sample);
    press_key(ev, WUI_TK_UI_KEY_CHAR, 'o', WUI_TK_UI_MOD_CTRL);
    check_editor(ev, sample, 1);
    type_keys(ev, "G");
    check_editor(ev, sample, strstr(sample, "two") - sample);
    assert(ide.nav_pos == ide.nav_count && ide.nav_count == 2);
    press_key(ev, WUI_TK_UI_KEY_CHAR, 'i', WUI_TK_UI_MOD_CTRL);
    check_editor(ev, sample, strstr(sample, "two") - sample);
    type_keys(ev, "l");
    assert(wsap_ide_open_file(&ide, second, 2, 3));
    wsap_ide_close_tab(&ide, ide.active_pane, 0, false);
    press_key(wsap_ide_active_editor(&ide), WUI_TK_UI_KEY_CHAR, 'o', WUI_TK_UI_MOD_CTRL);
    ev = wsap_ide_active_editor(&ide);
    check_editor(ev, sample, strstr(sample, "two") - sample + 1);
    press_key(ev, WUI_TK_UI_KEY_CHAR, 'i', WUI_TK_UI_MOD_CTRL);
    ev = wsap_ide_active_editor(&ide);
    check_editor(ev, "test\nnext", 7);
    assert(ide.nav_count == 3);

    ide.settings.zed_shortcuts = true;
    wsap_ide_sync_editor_vim(&ide, ev);
    assert(ev->vim->any_delimiters);
    assert(ev->vim->on_yank == wsap_dispatch_copy_text && ev->vim->yank_ud == &ide);
    assert(ev->vim->system_clipboard && ev->vim->shared == ide.vim_register);
    /* No native window in this test. P still has the full register. */
    type_keys(ev, "yiwP");
    check_editor(ev, "test\nnextnext", 8);
    type_keys(ev, "i");
    assert(binding(&ide, "ctrl-o") != WSAP_ACT_PANE_GO_BACK);
    assert(binding(&ide, "alt-escape") == WSAP_ACT_EDITOR_SHOW_COMPLETIONS);
    type_keys(ev, "gd*");
    check_editor(ev, "test\nnexgd*tnext", 11);
    press_key(ev, WUI_TK_UI_KEY_ESCAPE, 0, 0);
    assert(binding(&ide, "alt-escape") != WSAP_ACT_EDITOR_SHOW_COMPLETIONS);
    assert(binding(&ide, "cmd-shift-f") == WSAP_ACT_PANE_DEPLOY_SEARCH);
    press_key(ev, WUI_TK_UI_KEY_TAB, 0, WUI_TK_UI_MOD_CTRL);
    assert(wsap_ide_active_editor(&ide) != ev);
    press_key(wsap_ide_active_editor(&ide), WUI_TK_UI_KEY_TAB, 0,
              WUI_TK_UI_MOD_CTRL | WUI_TK_UI_MOD_SHIFT);
    assert(wsap_ide_active_editor(&ide) == ev);
    wsap_pane *left = ide.active_pane;
    wsap_ide_split_pane(&ide, WSAP_SPLIT_HORIZONTAL, false);
    wsap_pane *upper = ide.active_pane;
    wsap_ide_split_pane(&ide, WSAP_SPLIT_VERTICAL, false);
    wsap_pane *lower = ide.active_pane;
    const uint32_t mods = WUI_TK_UI_MOD_SUPER | WUI_TK_UI_MOD_SHIFT;
    press_key(wsap_ide_active_editor(&ide), WUI_TK_UI_KEY_CHAR, 'h', mods);
    assert(ide.active_pane == left);
    press_key(wsap_ide_active_editor(&ide), WUI_TK_UI_KEY_CHAR, 'j', mods);
    assert(ide.active_pane == left);
    press_key(wsap_ide_active_editor(&ide), WUI_TK_UI_KEY_CHAR, 'l', mods);
    assert(ide.active_pane == upper);
    press_key(wsap_ide_active_editor(&ide), WUI_TK_UI_KEY_CHAR, 'j', mods);
    assert(ide.active_pane == lower);
    press_key(wsap_ide_active_editor(&ide), WUI_TK_UI_KEY_CHAR, 'k', mods);
    assert(ide.active_pane == upper);
    wsap_ide_swap_pane_dir(&ide, 1, 0);
    assert(ide.pane_root->second->first->pane == upper);
    wsap_ide_swap_pane_dir(&ide, 0, 1);
    assert(ide.pane_root->second->second->pane == upper && ide.active_pane == upper);
    wsap_ide_swap_pane_dir(&ide, -1, 0);
    assert(ide.pane_root->first->pane == upper);
    assert(ide.pane_root->second->first->pane == lower);
    assert(ide.pane_root->second->second->pane == left);
    wsap_ide_destroy(&ide);
}

static void test_caret_navigation(const char *root)
{
    char path[PATH_MAX];
    test_path_join(path, sizeof(path), root, "caret.txt");
    test_write_string(path, "foo bar\nbaz\nend\n");
    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    ide.settings.lsp_enabled = false;
    ide.settings.vim_mode = true;
    wsap_tab *tab = wsap_ide_open_file(&ide, path, 1, 2);
    wsap_editor_view *ev = tab->editor;
    const struct wsap_cursor *pc = wsap_cursors_primary_const(&ev->cursors);
    assert(wsap_dispatch_action(&ide, WSAP_ACT_EDITOR_MOVE_TO_END_OF_LINE, NULL));
    assert(pc->head == 6 && pc->anchor == 6);
    press_key(ev, WUI_TK_UI_KEY_RIGHT, 0, 0);
    assert(pc->head == 6);
    type_keys(ev, "a");
    assert(ev->vim->mode == WSAP_VIM_INSERT && pc->head == 7);
    press_key(ev, WUI_TK_UI_KEY_ESCAPE, 0, 0);
    assert(pc->head == 6 && pc->anchor == 6);
    press_key(ev, WUI_TK_UI_KEY_DOWN, 0, 0);
    assert(pc->head == 10 && pc->anchor == 10);
    press_key(ev, WUI_TK_UI_KEY_UP, 0, 0);
    assert(pc->head == 6 && pc->anchor == 6);
    type_keys(ev, "0l");
    type_keys(ev, "V");
    assert(ev->vim->mode == WSAP_VIM_VISUAL_LINE && pc->anchor == 0 && pc->head == 8);
    assert(wsap_editor_view_caret_offset(ev) == 1);
    press_key(ev, WUI_TK_UI_KEY_DOWN, 0, 0);
    assert(ev->vim->mode == WSAP_VIM_VISUAL_LINE && pc->anchor == 0 && pc->head == 12);
    assert(wsap_editor_view_caret_offset(ev) == 9);
    press_key(ev, WUI_TK_UI_KEY_RIGHT, 0, 0);
    assert(pc->anchor == 0 && pc->head == 12);
    assert(wsap_editor_view_caret_offset(ev) == 10);
    press_key(ev, WUI_TK_UI_KEY_DOWN, 0, 0);
    assert(pc->anchor == 0 && pc->head == 16);
    press_key(ev, WUI_TK_UI_KEY_UP, 0, 0);
    assert(pc->anchor == 0 && pc->head == 12);
    press_key(ev, WUI_TK_UI_KEY_ESCAPE, 0, 0);
    assert(pc->anchor == 10 && pc->head == 10);
    type_keys(ev, "V");
    press_key(ev, WUI_TK_UI_KEY_UP, 0, 0);
    assert(pc->anchor == 12 && pc->head == 0);
    type_keys(ev, "y");
    assert(!strcmp(ev->vim->shared->bytes, "foo bar\nbaz\n"));
    type_keys(ev, "v");
    assert(pc->anchor == 0 && pc->head == 1 && wsap_editor_view_caret_offset(ev) == 0);
    press_key(ev, WUI_TK_UI_KEY_RIGHT, 0, 0);
    assert(ev->vim->mode == WSAP_VIM_VISUAL && pc->anchor == 0 && pc->head == 2);
    assert(wsap_editor_view_caret_offset(ev) == 1);
    press_key(ev, WUI_TK_UI_KEY_ESCAPE, 0, 0);
    type_keys(ev, "i");

    const struct wsap_popup_item matches[] = {
        {.label = "conflict"}, {.label = "first"}, {.label = "left"}, {.label = "right"},
        {.label = "second", .filter_text = "f2"}, {.label = "after"}, {.label = "flag"},
    };
    wsap_editor_view_show_items(ev, WSAP_POPUP_COMPLETIONS, matches, 7, NULL, NULL);
    const size_t order[] = {1, 4, 6, 0, 2, 5};
    assert(ev->popup_filtered_count == 6);
    assert(!memcmp(order, ev->popup_filtered, sizeof(order)));
    const struct wsap_popup_item items[] = { { .label = "foobar" }, { .label = "foos" } };
    wsap_editor_view_show_items(ev, WSAP_POPUP_COMPLETIONS, items, 2, NULL, NULL);
    press_key(ev, WUI_TK_UI_KEY_DOWN, 0, 0);
    assert(ev->popup_selected == 1 && pc->head == 1);
    press_key(ev, WUI_TK_UI_KEY_RIGHT, 0, 0);
    assert(ev->popup_visible && pc->head == 2);
    press_key(ev, WUI_TK_UI_KEY_RIGHT, 0, 0);
    assert(ev->popup_visible && pc->head == 3);
    press_key(ev, WUI_TK_UI_KEY_RIGHT, 0, 0);
    assert(!ev->popup_visible && pc->head == 4);
    wsap_cursors_set(&ev->cursors, 7, 7);
    wsap_editor_view_show_items(ev, WSAP_POPUP_COMPLETIONS, items, 2, NULL, NULL);
    assert(ev->popup_visible);
    press_key(ev, WUI_TK_UI_KEY_RIGHT, 0, 0);
    assert(!ev->popup_visible && pc->head == 8);
    wsap_editor_view_show_items(ev, WSAP_POPUP_COMPLETIONS, items, 2, NULL, NULL);
    press_key(ev, WUI_TK_UI_KEY_LEFT, 0, 0);
    assert(!ev->popup_visible && pc->head == 7);
    wsap_editor_view_show_items(ev, WSAP_POPUP_COMPLETIONS, items, 2, NULL, NULL);
    assert(wsap_dispatch_action(&ide, WSAP_ACT_EDITOR_MOVE_DOWN, NULL));
    assert(!ev->popup_visible);

    /* A forward mouse selection keeps its exclusive end for edits. Escape
     * and Normal commands use the visible block on the final selected 'o'. */
    press_key(ev, WUI_TK_UI_KEY_ESCAPE, 0, 0);
    wsap_cursors_set(&ev->cursors, 0, 3);
    assert(wsap_editor_view_caret_offset(ev) == 2 && pc->head == 3);
    press_key(ev, WUI_TK_UI_KEY_ESCAPE, 0, 0);
    assert(pc->head == 2 && pc->anchor == 2);
    wsap_cursors_set(&ev->cursors, 0, 3);
    type_keys(ev, "l");
    assert(pc->head == 3 && pc->anchor == 3);
    wsap_cursors_set(&ev->cursors, 0, 3);
    type_keys(ev, "a");
    assert(ev->vim->mode == WSAP_VIM_INSERT && pc->head == 3 && pc->anchor == 3);
    wsap_cursors_set(&ev->cursors, 0, 3);
    assert(wsap_editor_view_caret_offset(ev) == 3);
    wsap_ide_destroy(&ide);
}

static void test_selection_wrapping(const char *root)
{
    char path[PATH_MAX];
    test_path_join(path, sizeof(path), root, "wrap.txt");
    const char *sample = "X é\nβ Y";
    test_write_string(path, sample);
    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    ide.settings.lsp_enabled = false;
    ide.settings.vim_mode = false;
    wsap_editor_view *ev = wsap_ide_open_file(&ide, path, 1, 1)->editor;
    const char *pairs[] = {"()", "[]", "{}", "<>", "''", "\"\"", "``"};
    for (size_t i = 0; i < sizeof(pairs) / sizeof(pairs[0]); ++i) {
        char expected[32];
        snprintf(expected, sizeof(expected), "X %cé\nβ%c Y", pairs[i][0], pairs[i][1]);
        for (int side = 0; side < 2; ++side) {
            wsap_cursors_set(&ev->cursors, 7, 2);
            type_keys(ev, (char[]){pairs[i][side], 0});
            check_selection(ev, expected, 8, 3);
            assert(wsap_dispatch_action(&ide, WSAP_ACT_EDITOR_UNDO, NULL));
            check_editor(ev, sample, 7);
            assert(!editor_document_modified(ev->doc));
        }
    }
    wsap_cursors_set(&ev->cursors, 2, 4);
    assert(wsap_cursors_add(&ev->cursors, (struct wsap_cursor){.anchor = 7, .head = 5}, ev->doc));
    type_keys(ev, "]");
    check_selection(ev, "X [é]\n[β] Y", 10, 8);
    assert(ev->cursors.count == 2 && ev->cursors.primary == 1);
    assert(ev->cursors.items[0].anchor == 3 && ev->cursors.items[0].head == 5);
    assert(wsap_dispatch_action(&ide, WSAP_ACT_EDITOR_UNDO, NULL));
    check_editor(ev, sample, 7);
    assert(wsap_dispatch_action(&ide, WSAP_ACT_EDITOR_REDO, NULL));
    check_editor(ev, "X [é]\n[β] Y", 11);
    assert(wsap_dispatch_action(&ide, WSAP_ACT_EDITOR_UNDO, NULL));

    /* Pasting a delimiter still replaces text. Read-only buffers ignore typing. */
    wsap_cursors_set(&ev->cursors, 2, 4);
    ev->read_only = true;
    wui_tk_ui_event input = wui_tk_ui_event_text("(", 1, 0);
    wui_tk_widget_event(&ev->widget, &input);
    check_selection(ev, sample, 2, 4);
    ev->read_only = false;
    input = wui_tk_ui_event_paste("(", 1, 0);
    assert(wui_tk_widget_event(&ev->widget, &input));
    check_editor(ev, "X (\nβ Y", 3);
    assert(wsap_dispatch_action(&ide, WSAP_ACT_EDITOR_UNDO, NULL));
    wsap_cursors_set(&ev->cursors, 9, 9);
    type_keys(ev, "(");
    check_editor(ev, "X é\nβ Y()", 10);
    type_keys(ev, ")");
    check_editor(ev, "X é\nβ Y()", 11);
    assert(wsap_dispatch_action(&ide, WSAP_ACT_EDITOR_UNDO, NULL));
    check_editor(ev, sample, 9);

    ide.settings.vim_mode = true;
    wsap_ide_sync_editor_vim(&ide, ev);
    /* Keep a second, empty caret inside its own pair in Normal mode. */
    wsap_cursors_set(&ev->cursors, 2, 4);
    assert(wsap_cursors_add(&ev->cursors, (struct wsap_cursor){.anchor = 8, .head = 8}, ev->doc));
    type_keys(ev, "]");
    check_editor(ev, "X [é]\nβ []Y", 11);
    assert(ev->cursors.count == 2 && ev->cursors.items[0].head == 5);
    type_keys(ev, "u");
    check_editor(ev, sample, 2);
    wsap_cursors_set(&ev->cursors, 2, 4);
    type_keys(ev, "}");
    check_selection(ev, "X {é}\nβ Y", 3, 5);
    assert(wsap_vim_is_normal(ev->vim));
    type_keys(ev, "u");
    check_editor(ev, sample, 2);
    type_keys(ev, "i");
    press_key(ev, WUI_TK_UI_KEY_RIGHT, 0, WUI_TK_UI_MOD_SHIFT);
    type_keys(ev, "(");
    check_selection(ev, "X (é)\nβ Y", 3, 5);
    assert(ev->vim->mode == WSAP_VIM_INSERT);
    press_key(ev, WUI_TK_UI_KEY_ESCAPE, 0, 0);
    type_keys(ev, "u");
    check_editor(ev, sample, 2);
    type_keys(ev, "v");
    press_key(ev, WUI_TK_UI_KEY_CHAR, ')', WUI_TK_UI_MOD_SHIFT);
    check_selection(ev, "X (é)\nβ Y", 3, 5);
    assert(wsap_editor_view_caret_offset(ev) == 3);
    assert(wsap_dispatch_action(&ide, WSAP_ACT_EDITOR_UNDO, NULL));
    assert(wsap_vim_is_normal(ev->vim));
    check_editor(ev, sample, 2);
    wsap_ide_destroy(&ide);
}

static void test_vim_key_delivery(const char *root)
{
    char path[PATH_MAX];
    test_path_join(path, sizeof(path), root, "key-delivery.txt");
    test_write_string(path, "one\ntwo\n");
    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    ide.settings.lsp_enabled = false;
    ide.settings.vim_mode = true;
    wsap_editor_view *ev = wsap_ide_open_file(&ide, path, 1, 1)->editor;

    /* A key with no accompanying text commit acts immediately. */
    press_key(ev, WUI_TK_UI_KEY_CHAR, 'V', WUI_TK_UI_MOD_SHIFT);
    assert(ev->vim->mode == WSAP_VIM_VISUAL_LINE);
    press_key(ev, WUI_TK_UI_KEY_CHAR, 'y', 0);
    assert(ev->vim->mode == WSAP_VIM_NORMAL && !strcmp(ev->vim->shared->bytes, "one\n"));
    press_key(ev, WUI_TK_UI_KEY_CHAR, 'p', 0);
    check_editor(ev, "one\none\ntwo\n", 4);

    /* The native text path delivers both events for the same keystroke. */
    const char *keys = "jVp";
    for (size_t i = 0; keys[i]; ++i) {
        char text[] = {keys[i], 0};
        wui_tk_ui_event key = make_key_press(WUI_TK_UI_KEY_CHAR, keys[i], 0);
        key.data.key.text_deferred = true;
        assert(!wui_tk_widget_event(&ev->widget, &key));
        type_keys(ev, text);
    }
    assert(ev->vim->mode == WSAP_VIM_NORMAL);
    check_editor(ev, "one\none\none\n", 8);
    press_key(ev, WUI_TK_UI_KEY_CHAR, 'v', 0);
    press_key(ev, WUI_TK_UI_KEY_RIGHT, 0, 0);
    press_key(ev, WUI_TK_UI_KEY_CHAR, 'y', 0);
    assert(ev->vim->mode == WSAP_VIM_NORMAL && !strcmp(ev->vim->shared->bytes, "on"));
    press_key(ev, WUI_TK_UI_KEY_CHAR, 'p', 0);
    check_editor(ev, "one\none\noonne\n", 10);
    wsap_ide_destroy(&ide);
}

static void test_vim_yank_flash(void)
{
    wsap_editor_view view;
    assert(wsap_editor_view_init(&view, NULL, false, wsap_theme_at(0), NULL, 14));
    wui_tk_surface surface;
    wui_tk_surface_init(&surface, NULL, NULL);
    assert(wui_tk_surface_set_root(&surface, &view.widget));
    wui_tk_surface_resize(&surface, wui_tk_vec2i_make(400, 200));
    wsap_editor_view_insert_text(&view, "one two\n\nthree", 14);
    wsap_cursors_set(&view.cursors, 5, 5);
    wsap_editor_view_set_vim_enabled(&view, true);

    type_keys(&view, "yiw");
    assert(view.flash_count == 1 && view.flashes[0].offset == 4 && view.flashes[0].length == 3);
    wui_tk_surface_tick(&surface, 1000);
    wui_tk_scene scene = { 0 };
    assert(wui_tk_surface_build_scene(&surface, &scene) == WUI_TK_OK);
    /* A motion keeps the highlight, which ends by itself. */
    type_keys(&view, "h");
    wui_tk_surface_tick(&surface, 1199);
    assert(view.flash_count == 1);
    wui_tk_surface_tick(&surface, 1200);
    assert(!view.flash_count);

    type_keys(&view, "Vjy");
    assert(view.flash_count == 1 && !view.flashes[0].offset && view.flashes[0].length == 9);
    type_keys(&view, "x");
    wui_tk_surface_tick(&surface, 1300);
    assert(!view.flash_count);
    type_keys(&view, "dw");
    assert(!view.flash_count);

    wui_tk_scene_destroy(&scene);
    wui_tk_surface_destroy(&surface);
    wsap_editor_view_destroy(&view);
}

static void test_vim_append_to_lines(const char *root)
{
    char path[PATH_MAX];
    test_path_join(path, sizeof(path), root, "append-lines.txt");
    test_write_string(path, "é\r\n\r\nabc\r\nend");
    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    ide.settings.lsp_enabled = false;
    ide.settings.vim_mode = true;
    wsap_editor_view *ev = wsap_ide_open_file(&ide, path, 1, 1)->editor;
    type_keys(ev, "V2jg");
    press_key(ev, WUI_TK_UI_KEY_CHAR, 'A', WUI_TK_UI_MOD_SHIFT);
    assert(ev->vim->mode == WSAP_VIM_INSERT && ev->cursors.count == 3);
    assert(ev->cursors.primary == 2 && ev->cursors.items[0].head == 2 &&
           ev->cursors.items[1].head == 4 && ev->cursors.items[2].head == 9);
    type_keys(ev, "!");
    press_key(ev, WUI_TK_UI_KEY_ESCAPE, 0, 0);
    check_editor(ev, "é!\r\n!\r\nabc!\r\nend", 11);
    /* A reversed character selection uses the same inclusive line span.
     * The first inserted character can arrive in the command's commit. */
    type_keys(ev, "GvkgA?");
    assert(ev->vim->mode == WSAP_VIM_INSERT && ev->cursors.count == 2);
    assert(ev->cursors.primary == 0);
    press_key(ev, WUI_TK_UI_KEY_ESCAPE, 0, 0);
    check_editor(ev, "é!\r\n!\r\nabc!?\r\nend?", 12);
    wsap_ide_destroy(&ide);
}

/* Sends Ctrl and a letter through the keymap, as the window does. */
static bool press_control(wsap_ide *ide, char letter)
{
    wui_tk_ui_event event = make_key_press(WUI_TK_UI_KEY_CHAR, (uint32_t)letter, WUI_TK_UI_MOD_CTRL);
    return wsap_ide_handle_key(ide, &event.data.key);
}

static void test_vim_keymap(const char *root)
{
    for (size_t i = 0; wsap_vim_command_name(i); ++i) {
        const char *name = wsap_vim_command_name(i);
        while (*name) {
            char one[96];
            size_t length = strcspn(name, " ");
            snprintf(one, sizeof(one), "%.*s", (int)length, name);
            if (wsap_action_find(one) == WSAP_ACT_NONE) fprintf(stderr, "no action %s\n", one);
            assert(wsap_action_find(one) != WSAP_ACT_NONE);
            name += length + (name[length] == ' ');
        }
    }

    char path[PATH_MAX], other[PATH_MAX], text[4096] = "see other.txt:3 here\n";
    test_path_join(path, sizeof(path), root, "vim-keys.txt");
    test_path_join(other, sizeof(other), root, "other.txt");
    size_t used = strlen(text);
    for (int i = 1; i < 200; ++i) used += (size_t)snprintf(text + used, sizeof(text) - used, "line %d\n", i);
    test_write_string(path, text);
    test_write_string(other, "a\nb\nc\nd\n");
    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    ide.settings.lsp_enabled = false;
    ide.settings.vim_mode = true;
    ide.session_disabled = true;
    wsap_ide_build_ui(&ide);
    wui_tk_surface surface;
    wui_tk_scene scene = { 0 };
    wui_tk_surface_init(&surface, NULL, NULL);
    assert(wui_tk_surface_set_root(&surface, ide.ui_root));
    wui_tk_surface_resize(&surface, wui_tk_vec2i_make(1000, 700));
    wsap_editor_view *ev = wsap_ide_open_file(&ide, path, 1, 1)->editor;
    assert(wui_tk_surface_build_scene(&surface, &scene) == WUI_TK_OK);
    ide.focus_part = WSAP_FOCUS_EDITOR;

    /* Ctrl keys go through the keymap, where the user can rebind them. */
    assert(press_control(&ide, 'd'));
    uint64_t half = wsap_editor_view_caret_offset(ev);
    assert(half && ev->scroll_y_lines);
    assert(press_control(&ide, 'u') && !wsap_editor_view_caret_offset(ev) && !ev->scroll_y_lines);
    assert(press_control(&ide, 'f') && wsap_editor_view_caret_offset(ev) > half);
    assert(press_control(&ide, 'b'));
    type_keys(ev, "gg");
    assert(press_control(&ide, 'e') && ev->scroll_y_lines == 1 && wsap_editor_view_caret_offset(ev) == 21);
    assert(press_control(&ide, 'a'));
    size_t length = 0;
    char *now = editor_text_dup(editor_document_text(ev->doc), &length);
    assert(now && !strncmp(now + 21, "line 2\nline 2\n", 14));
    free(now);
    type_keys(ev, "u");
    assert(press_control(&ide, 'r') && editor_document_modified(ev->doc));
    type_keys(ev, "u");
    assert(!editor_document_modified(ev->doc));

    /* The same keys edit in Insert mode. */
    type_keys(ev, "Gione two");
    assert(press_control(&ide, 'w'));
    now = editor_text_dup(editor_document_text(ev->doc), &length);
    assert(now && !strcmp(now + length - 4, "one "));
    free(now);
    press_key(ev, WUI_TK_UI_KEY_ESCAPE, 0, 0);
    type_keys(ev, "u");
    assert(!editor_document_modified(ev->doc) && ev->vim->mode == WSAP_VIM_NORMAL);

    /* gf opens the file that the text names, at its line. */
    type_keys(ev, "gg");
    type_keys(ev, "wgf");
    wsap_tab *tab = wsap_ide_active_tab(&ide);
    assert(tab && tab->path && !strcmp(tab->path, other) && wsap_editor_view_caret_offset(tab->editor) == 4);
    /* gt and gT change tabs, and a count selects one. */
    type_keys(tab->editor, "gT");
    assert(wsap_ide_active_tab(&ide)->editor == ev);
    type_keys(ev, "2gt");
    assert(wsap_ide_active_tab(&ide) == tab);
    type_keys(tab->editor, "1gt");
    assert(wsap_ide_active_tab(&ide)->editor == ev);

    /* Ctrl-w starts a chord for panes. */
    assert(press_control(&ide, 'w') && ide.pending_count == 1);
    wui_tk_ui_event split = make_key_press(WUI_TK_UI_KEY_CHAR, 'v', 0);
    wsap_pane *pane = ide.active_pane;
    assert(wsap_ide_handle_key(&ide, &split.data.key) && ide.active_pane != pane);

    wui_tk_scene_destroy(&scene);
    assert(wui_tk_surface_finish(&surface));
    wsap_ide_destroy(&ide);
}

static void test_search_shortcuts(const char *root)
{
    char path[PATH_MAX];
    test_path_join(path, sizeof(path), root, "search.txt");
    test_write_string(path, "word word2 word Word word");
    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    ide.settings.lsp_enabled = false;
    ide.settings.vim_mode = true;
    wsap_ide_build_ui(&ide);
    wui_tk_surface surface;
    wui_tk_surface_init(&surface, NULL, NULL);
    assert(wui_tk_surface_set_root(&surface, ide.ui_root));
    wui_tk_surface_resize(&surface, wui_tk_vec2i_make(1280, 720));
    wsap_tab *tab = wsap_ide_open_file(&ide, path, 1, 1);
    wsap_pane *pane = ide.active_pane;
    assert(tab && pane->search_input && !pane->buffer_search_open);
    ide.active_pane->search_opts.regex = true;
    wui_tk_ui_event star = wui_tk_ui_event_text("*", 1, 1);
    assert(wui_tk_surface_dispatch(&surface, &star));
    assert(pane->buffer_search_open && !wui_tk_widget_is_hidden(pane->search_bar));
    assert(!strcmp(wui_tk_input_text(pane->search_input), "word"));
    assert(!strcmp(wui_tk_label_text(pane->search_count_lbl), "2 of 3"));
    assert(ide.active_pane->search_opts.case_sensitive && ide.active_pane->search_opts.whole_word && !ide.active_pane->search_opts.regex);
    assert(wui_tk_widget_has_focus(&tab->editor->widget));
    wui_tk_ui_event next = wui_tk_ui_event_text("n", 1, 2);
    assert(wui_tk_surface_dispatch(&surface, &next));
    assert(!strcmp(wui_tk_label_text(pane->search_count_lbl), "3 of 3"));
    wui_tk_ui_event esc = make_key_press(WUI_TK_UI_KEY_ESCAPE, 0, 0);
    assert(wui_tk_surface_dispatch(&surface, &esc));
    assert(!pane->buffer_search_open && !tab->editor->search_match_count);
    assert(wui_tk_surface_dispatch(&surface, &next));
    assert(tab->editor->search_match_count == 3);
    assert(wui_tk_surface_dispatch(&surface, &esc));
    assert(!tab->editor->search_match_count);
    assert(wui_tk_surface_dispatch(&surface, &star));
    wui_tk_ui_event find = make_key_press(WUI_TK_UI_KEY_CHAR, 'f', TEST_ACCEL);
    assert(wui_tk_surface_dispatch(&surface, &find));
#ifndef __APPLE__
    /* Ctrl+F scrolls by a page while Vim mode has the editor. */
    assert(wui_tk_widget_has_focus(&tab->editor->widget));
    assert(wsap_dispatch_action(&ide, WSAP_ACT_BUFFER_SEARCH_DEPLOY, NULL));
#endif
    assert(wui_tk_widget_has_focus(wui_tk_input_widget(pane->search_input)));
    assert(!strcmp(wui_tk_input_text(pane->search_input), "word"));

    wui_tk_ui_event project = make_key_press(WUI_TK_UI_KEY_CHAR, 'f',
                                              WUI_TK_UI_MOD_SUPER | WUI_TK_UI_MOD_SHIFT);
    ide.settings.left_dock_open = false;
    ide.zoomed = true;
    assert(wui_tk_surface_dispatch(&surface, &project));
    assert(ide.settings.left_dock_open && !ide.zoomed && !wui_tk_widget_is_hidden(ide.dock_left));
    assert(ide.dock_active_panel[WSAP_DOCK_LEFT] == WSAP_PANEL_SEARCH);
    assert(wui_tk_widget_has_focus(wui_tk_input_widget(ide.dock_search_input)));
    assert(!ide.project_search_opts.whole_word && !ide.project_search_opts.case_sensitive);
    wui_tk_ui_event query = wui_tk_ui_event_text("abc", 3, 3);
    assert(wui_tk_surface_dispatch(&surface, &query));
    assert(!strcmp(wui_tk_input_text(ide.dock_search_input), "abc"));
    ide.settings.zed_shortcuts = true;
    wsap_ide_move_dock_panel(&ide, WSAP_PANEL_SEARCH, WSAP_DOCK_RIGHT, 0u);
    assert(wui_tk_surface_dispatch(&surface, &project));
    /* Project search keeps the position the user chose. */
    assert(ide.dock_active_panel[WSAP_DOCK_RIGHT] == WSAP_PANEL_SEARCH);
    assert(wsap_ide_dock_of_panel(&ide, WSAP_PANEL_SEARCH) == WSAP_DOCK_RIGHT);
    assert(wui_tk_widget_has_focus(wui_tk_input_widget(ide.dock_search_input)));
    assert(!strcmp(wui_tk_input_text(ide.dock_search_input), "abc"));

    wsap_tab *scratch = wsap_ide_open_new_file(&ide);
    char word[301];
    memset(word, 'x', sizeof(word) - 1);
    word[300] = 0;
    assert(editor_document_insert(scratch->editor->doc, 0, word, 300));
    assert(wui_tk_surface_dispatch(&surface, &star));
    assert(!strcmp(wui_tk_input_text(pane->search_input), word));
    assert(!strcmp(ide.active_pane->buffer_search_query, word));
    assert(wui_tk_surface_finish(&surface));
    wsap_ide_destroy(&ide);
}

static void test_position_counter(const char *root)
{
    char path[PATH_MAX], row[121];
    test_path_join(path, sizeof(path), root, "position.txt");
    memset(row, 'x', sizeof(row) - 1);
    row[sizeof(row) - 1] = 0;
    test_write_string(path, row);
    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    wsap_ide_build_ui(&ide);
    wui_tk_css_sheet sheet = {0};
    assert(wsap_theme_build_css(ide.theme, "sans-serif", 14, &sheet));
    wui_tk_surface surface;
    wui_tk_surface_init(&surface, NULL, NULL);
    wui_tk_surface_set_sheet(&surface, &sheet);
    wui_tk_surface_set_scale(&surface, (wui_tk_css_scale_ctx){
        .dpi_scale = 2, .cell_w = 16, .cell_h = 32,
    });
    assert(wui_tk_surface_set_root(&surface, ide.ui_root));
    wui_tk_surface_resize(&surface, wui_tk_vec2i_make(5120, 2880));
    wsap_tab *tab = wsap_ide_open_file(&ide, path, 1, 99);
    assert(tab);
    wui_tk_scene scene = {0};
    assert(wui_tk_surface_build_scene(&surface, &scene) == WUI_TK_OK);
    wui_tk_rect2i bounds = wui_tk_widget_bounds(ide.status_pos_btn);
    assert(bounds.width > 0);
    for (int i = 0; i < 4; i++) {
        int offset = 99 - (i & 1);
        wsap_cursors_set(&tab->editor->cursors, offset, offset);
        wsap_ide_update_editor_status(&ide);
        const char *expected = offset == 99 ? "Ln 1, Col 100" : "Ln 1, Col 99";
        assert(!strcmp(wui_tk_label_text(ide.status_pos_lbl), expected));
        assert(!wui_tk_widget_needs_layout(ide.ui_root));
        assert(wui_tk_surface_build_scene(&surface, &scene) == WUI_TK_OK);
        assert(wui_tk_rect2i_eq(bounds, wui_tk_widget_bounds(ide.status_pos_btn)));
    }
    wui_tk_scene_destroy(&scene);
    assert(wui_tk_surface_finish(&surface));
    wsap_ide_destroy(&ide);
    wui_tk_css_sheet_clear(&sheet);
}

static void test_tab_focus(const char *root)
{
    char path[PATH_MAX];
    test_path_join(path, sizeof(path), root, "left.txt");
    test_write_string(path, "abc");

    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    wsap_ide_build_ui(&ide);
    wui_tk_css_sheet sheet = { 0 };
    assert(wsap_theme_build_css(ide.theme, "sans-serif", 14, &sheet));
    wui_tk_surface surface;
    wui_tk_surface_init(&surface, NULL, NULL);
    wui_tk_surface_set_sheet(&surface, &sheet);
    assert(wui_tk_surface_set_root(&surface, ide.ui_root));
    wui_tk_surface_resize(&surface, wui_tk_vec2i_make(1280, 720));

    /* Closing a background tab must not move focus to the next document. */
    assert(wsap_ide_open_new_file(&ide));
    wsap_tab *middle = wsap_ide_open_file(&ide, path, 1u, 1u);
    assert(middle && middle->editor);
    assert(wsap_ide_open_new_file(&ide));
    wsap_ide_activate_tab(&ide, ide.active_pane, 1u);
    wsap_ide_close_tab(&ide, ide.active_pane, 0u, false);
    assert(wsap_ide_active_tab(&ide) == middle);
    wsap_editor_view *left = middle->editor;
    assert(wui_tk_widget_has_focus(&left->widget));

    wsap_ide_split_pane(&ide, WSAP_SPLIT_HORIZONTAL, false);
    wsap_editor_view *right = wsap_ide_active_editor(&ide);
    assert(right && left != right);
    wui_tk_surface_tick(&surface, 500);
    assert(wui_tk_widget_has_focus(&right->widget));
    wui_tk_ui_event event = wui_tk_ui_event_text("xyz", 3, 0);
    assert(wui_tk_surface_dispatch(&surface, &event));

    /* Click past the end of the first line, not on the tab header. */
    wui_tk_rect2i bounds = wui_tk_widget_bounds(&left->widget);
    wui_tk_pointer_event click = {
        .kind = WUI_TK_POINTER_PRESS, .button = WUI_TK_POINTER_BUTTON_PRIMARY,
        .pos = { bounds.x + bounds.width / 2, bounds.y + left->line_h / 2 },
    };
    event = wui_tk_ui_event_pointer(click, 1000);
    assert(wui_tk_surface_dispatch(&surface, &event));
    click.kind = WUI_TK_POINTER_RELEASE;
    event = wui_tk_ui_event_pointer(click, 1001);
    wui_tk_surface_dispatch(&surface, &event);
    assert(wui_tk_widget_has_focus(&left->widget));
    assert(wsap_ide_active_editor(&ide) == left);
    assert(strcmp(wui_tk_label_text(ide.title_label), "left.txt") == 0);
    assert(strcmp(wui_tk_label_text(ide.status_pos_lbl), "Ln 1, Col 4") == 0);

    event = wui_tk_ui_event_text("q", 1, 1002);
    assert(wui_tk_surface_dispatch(&surface, &event));
    check_editor(left, "abcq", 4);
    event = make_key_press(WUI_TK_UI_KEY_LEFT, 0, 0);
    assert(wui_tk_surface_dispatch(&surface, &event));
    check_editor(left, "abcq", 3);
    event = make_key_press(WUI_TK_UI_KEY_BACKSPACE, 0, 0);
    assert(wui_tk_surface_dispatch(&surface, &event));
    check_editor(left, "abq", 2);
    check_editor(right, "xyz", 3);

    /* A pane selected while the window is inactive must stay idle, even
     * though the old keyboard target received the deactivation event. */
    event = wui_tk_ui_event_window_focus(false, 1003);
    wui_tk_surface_deliver_window_focus(&surface, ide.ui_root, &event);
    wui_tk_widget_focus(&right->widget);
    wui_tk_surface_tick(&surface, 1004);
    assert(!left->caret.next_ms && !right->caret.next_ms);
    event = wui_tk_ui_event_window_focus(true, 1005);
    wui_tk_surface_deliver_window_focus(&surface, ide.ui_root, &event);
    wui_tk_surface_tick(&surface, 1005);
    assert(!left->caret.next_ms && right->caret.next_ms == 1535u);

    /* Modified shortcuts run at the root before the editor sees the key. */
    event = make_key_press(WUI_TK_UI_KEY_CHAR, 'a', TEST_ACCEL);
    assert(wui_tk_surface_dispatch(&surface, &event));
    event = wui_tk_ui_event_text("r", 1, 1400);
    assert(wui_tk_surface_dispatch(&surface, &event));
    wui_tk_surface_tick(&surface, 1400);
    assert(!right->caret.off && right->caret.next_ms == 1930u);
    check_editor(right, "r", 1);
    check_editor(left, "abq", 2);

    /* A modifier restarts a hidden caret without editing the document. */
    wui_tk_surface_tick(&surface, 1930u);
    assert(right->caret.off);
    (void)wui_tk_surface_take_frame_request(&surface);
    event = make_key_press(WUI_TK_UI_KEY_NONE, 0, WUI_TK_UI_MOD_SHIFT);
    (void)wui_tk_widget_event(&right->widget, &event);
    assert(!right->caret.off && wui_tk_surface_take_frame_request(&surface));
    (void)wui_tk_widget_event(&right->widget, &event);
    assert(!wui_tk_surface_frame_pending(&surface));
    assert(wui_tk_surface_finish(&surface));
    wui_tk_css_sheet_destroy(&sheet);
    wsap_ide_destroy(&ide);
}

static void test_empty_splits(void)
{
    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    wsap_ide_build_ui(&ide);
    wui_tk_surface surface;
    wui_tk_surface_init(&surface, NULL, NULL);
    assert(wui_tk_surface_set_root(&surface, ide.ui_root));
    wui_tk_surface_resize(&surface, wui_tk_vec2i_make(1280, 720));

    wsap_tab *left = wsap_ide_open_new_file(&ide);
    assert(left);
    wsap_pane *original = ide.active_pane;
    wsap_ide_split_pane(&ide, WSAP_SPLIT_HORIZONTAL, false);
    assert(ide.active_pane != original);
    wui_tk_ui_event close = make_key_press(WUI_TK_UI_KEY_CHAR, 'w', TEST_ACCEL);
    assert(wui_tk_surface_dispatch(&surface, &close));
    assert(ide.pane_root->pane == original && ide.active_pane == original);
    assert(wui_tk_widget_has_focus(&left->editor->widget));
    wui_tk_ui_event text = wui_tk_ui_event_text("x", 1, 1);
    assert(wui_tk_surface_dispatch(&surface, &text));
    check_editor(left->editor, "x", 1);

    /* Removing a background leaf keeps the active nested split intact. */
    wsap_ide_split_pane(&ide, WSAP_SPLIT_HORIZONTAL, true);
    wsap_pane *upper = ide.active_pane;
    wsap_ide_split_pane(&ide, WSAP_SPLIT_VERTICAL, false);
    wsap_pane *lower = ide.active_pane;
    wsap_ide_close_tab(&ide, original, 0, true);
    assert(ide.pane_root->dir == WSAP_SPLIT_VERTICAL && ide.active_pane == lower);
    assert(ide.pane_root->first->pane == upper && ide.pane_root->second->pane == lower);

    wsap_tab *pinned = wsap_ide_active_tab(&ide);
    pinned->pinned = true;
    wsap_ide_close_clean_tabs(&ide, lower);
    assert(wsap_ide_active_tab(&ide) == pinned);
    pinned->pinned = false;
    wsap_ide_close_clean_tabs(&ide, lower);
    assert(ide.pane_root->pane == upper && ide.active_pane == upper);

    wsap_ide_split_pane(&ide, WSAP_SPLIT_HORIZONTAL, false);
    assert(wsap_ide_open_new_file(&ide));
    wsap_ide_close_all_tabs(&ide, ide.active_pane);
    assert(ide.pane_root->pane == upper && ide.active_pane == upper);
    assert(wui_tk_surface_finish(&surface));
    wsap_ide_destroy(&ide);
}

static wsap_terminal_view *test_terminal_view(struct wsap_term **term)
{
    *term = calloc(1, sizeof(**term));
    wsap_terminal_view *view = calloc(1, sizeof(*view));
    assert(*term && view);
    (*term)->pty.master_fd = -1;
    (*term)->pty.pid = -1;
    (*term)->core = wsap_vtcore_new(&(struct wsap_vtcore_options){ .size = {80, 20} });
    assert((*term)->core);
    wsap_terminal_view_init(view, *term, NULL, NULL, 14);
    return view;
}

static void test_move_split_terminal(void)
{
    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    wsap_ide_build_ui(&ide);
    wui_tk_surface surface;
    wui_tk_surface_init(&surface, NULL, NULL);
    assert(wui_tk_surface_set_root(&surface, ide.ui_root));
    wui_tk_surface_resize(&surface, (wui_tk_vec2i){1280, 720});
    wsap_tab *file = wsap_ide_open_new_file(&ide);
    wsap_dock_terminal *session = calloc(1, sizeof(*session));
    assert(session);
    ide.dock_terms = session;
    ide.dock_term_count = ide.dock_term_cap = 1;
    wsap_terminal_view *a = session->view = test_terminal_view(&session->term);
    wsap_terminal_view *b = session->split_view = test_terminal_view(&session->split_term);
    session->active_side = 1;
    session->split_dir = WSAP_SPLIT_HORIZONTAL;
    wsap_ide_select_dock_terminal(&ide, 0);
    assert(ide.dock_term_view == b && wui_tk_widget_has_focus(&b->widget));

    wsap_dnd_payload drag = { .kind = WSAP_DND_DOCK_TERM, .dock_term_idx = 0 };
    wsap_dnd_target drop = { .kind = WSAP_DND_TARGET_TAB_BAR, .insert_idx = 0 };
    ide.dnd->cb.on_drop(&ide, &drag, &drop);
    wsap_pane *pane = ide.active_pane;
    assert(pane->tab_count == 3 && pane->tabs[2] == file);
    assert(pane->tabs[0]->term_view == a && pane->tabs[1]->term_view == b);
    assert(!a->has_split_state && !b->has_split_state);
    assert(!ide.dock_term_count && !ide.dock_term_view && !ide.settings.bottom_dock_open);
    assert(wsap_ide_active_term_view(&ide) == b && wui_tk_widget_has_focus(&b->widget));

    drag = (wsap_dnd_payload){ .kind = WSAP_DND_TAB, .src_tab_idx = 1 };
    drop = (wsap_dnd_target){ .kind = WSAP_DND_TARGET_BOTTOM_TERM_DOCK };
    ide.dnd->cb.on_drop(&ide, &drag, &drop);
    assert(ide.dock_term_count == 1 && ide.dock_term_view == b && !b->has_split_state);
    assert(ide.dock_terms[0].split_dir == WSAP_SPLIT_NONE && wui_tk_widget_has_focus(&b->widget));
    assert(pane->tab_count == 2 && pane->tabs[0]->term_view == a);
    wsap_ide_activate_tab(&ide, pane, 0);
    ide.ctx_term_view = a;
    wsap_ide_close_tab(&ide, pane, 0, true);
    assert(!ide.ctx_term_view && wsap_ide_active_tab(&ide) == file);
    assert(wui_tk_surface_finish(&surface));
    wsap_ide_destroy(&ide);
}

static void test_bottom_dock_focus(void)
{
    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    wsap_ide_build_ui(&ide);
    wui_tk_css_sheet sheet = { 0 };
    assert(wsap_theme_build_css(ide.theme, "sans-serif", 14, &sheet));
    wui_tk_surface surface;
    wui_tk_surface_init(&surface, NULL, NULL);
    wui_tk_surface_set_sheet(&surface, &sheet);
    assert(wui_tk_surface_set_root(&surface, ide.ui_root));
    wui_tk_surface_resize(&surface, wui_tk_vec2i_make(1280, 720));
    assert(wsap_ide_open_new_file(&ide));
    wsap_editor_view *editor = wsap_ide_active_editor(&ide);

    /* Capture terminal input without launching a shell in the test environment. */
    wsap_dock_terminal *session = calloc(1, sizeof(*session));
    assert(session);
    ide.dock_terms = session;
    ide.dock_term_count = ide.dock_term_cap = 1;
    session->view = test_terminal_view(&session->term);
    session->split_view = test_terminal_view(&session->split_term);
    int shell = test_terminal_capture(&session->split_term->pty);
    wsap_ide_select_dock_terminal(&ide, 0);
    wui_tk_widget_focus(&session->split_view->widget);

    wui_tk_ui_event toggle = make_key_press(WUI_TK_UI_KEY_CHAR, 'j', TEST_ACCEL);
    assert(wui_tk_surface_dispatch(&surface, &toggle));
    assert(wui_tk_widget_has_focus(&editor->widget));
    assert(wui_tk_surface_dispatch(&surface, &toggle));
    assert(wui_tk_widget_has_focus(&session->split_view->widget));
    wui_tk_ui_event text = wui_tk_ui_event_text("abc", 3, 10);
    assert(wui_tk_surface_dispatch(&surface, &text));
    char bytes[8];
    assert(test_terminal_read(shell, bytes, sizeof(bytes)) == 3 && !memcmp(bytes, "abc", 3));
    wui_tk_ui_event back_word = make_key_press(WUI_TK_UI_KEY_CHAR, 'b', WUI_TK_UI_MOD_ALT);
    assert(wui_tk_surface_dispatch(&surface, &back_word));
    assert(test_terminal_read(shell, bytes, sizeof(bytes)) == 2 && !memcmp(bytes, "\033b", 2));
    /* The pane binds Alt+Enter to a search command that a terminal cannot run. */
    wui_tk_ui_event alt_enter = make_key_press(WUI_TK_UI_KEY_ENTER, 0, WUI_TK_UI_MOD_ALT);
    assert(wui_tk_surface_dispatch(&surface, &alt_enter));
    assert(test_terminal_read(shell, bytes, sizeof(bytes)) == 2 && !memcmp(bytes, "\033\r", 2));
    check_editor(editor, "", 0);
    ide.settings.zed_shortcuts = true;
    ide.focus_part = WSAP_FOCUS_TERMINAL;
    wui_tk_ui_event send = make_key_press(WUI_TK_UI_KEY_ENTER, 0, WUI_TK_UI_MOD_SHIFT);
    assert(wsap_ide_handle_key(&ide, &send.data.key));
    assert(test_terminal_read(shell, bytes, sizeof(bytes)) == 2 && !memcmp(bytes, "\033\r", 2));

    assert(wui_tk_surface_dispatch(&surface, &toggle));
    assert(wui_tk_surface_dispatch(&surface, &text));
    check_editor(editor, "abc", 3);

    /* The workspace shortcut reopens the selected panel; Ctrl+` selects Terminal. */
    wsap_ide_activate_dock_panel(&ide, WSAP_PANEL_CONSOLE);
    assert(wui_tk_surface_dispatch(&surface, &toggle));
    assert(wui_tk_surface_dispatch(&surface, &toggle));
    assert(wui_tk_surface_dispatch(&surface, &text));
    assert(ide.dock_console_input && !strcmp(wui_tk_input_text(ide.dock_console_input), "abc"));
    wui_tk_ui_event terminal = make_key_press(WUI_TK_UI_KEY_CHAR, '`', WUI_TK_UI_MOD_CTRL);
    assert(wui_tk_surface_dispatch(&surface, &terminal));
    assert(wui_tk_widget_has_focus(&session->split_view->widget));
    assert(wui_tk_surface_dispatch(&surface, &terminal));
    assert(wui_tk_widget_has_focus(&editor->widget));
    assert(wui_tk_surface_finish(&surface));
    wui_tk_css_sheet_destroy(&sheet);
    wsap_ide_destroy(&ide);
    close(shell);
}

static bool deliver_paste(wui_tk_surface *surface, const char *text)
{
    wui_tk_ui_event event = wui_tk_ui_event_paste(text, strlen(text), 0);
    return wui_tk_surface_dispatch(surface, &event);
}

struct clipboard_probe {
    unsigned requests;
    bool copied;
};

static void request_paste(void *ud)
{
    ((struct clipboard_probe *)ud)->requests++;
}

static void test_paste_target(void)
{
    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    wsap_ide_build_ui(&ide);
    wui_tk_surface surface;
    struct clipboard_probe clipboard = {0};
    wui_tk_surface_init(&surface, &(wui_tk_surface_host){ .paste_text = request_paste }, &clipboard);
    assert(wui_tk_surface_set_root(&surface, ide.ui_root));
    wui_tk_surface_resize(&surface, wui_tk_vec2i_make(1280, 720));
    wsap_tab *first = wsap_ide_open_new_file(&ide);
    wsap_tab *second = wsap_ide_open_new_file(&ide);
    assert(first && second);
    assert(wsap_dispatch_action(&ide, WSAP_ACT_EDITOR_PASTE, NULL) && clipboard.requests == 1);
    assert(deliver_paste(&surface, "second"));
    check_editor(second->editor, "second", 6);

#ifdef WUI_TK_HAS_CANCEL_PASTE
    assert(wsap_dispatch_action(&ide, WSAP_ACT_EDITOR_PASTE, NULL) && clipboard.requests == 2);
    wsap_ide_activate_tab(&ide, ide.active_pane, 0);
    assert(!deliver_paste(&surface, "stale"));
    check_editor(first->editor, "", 0);
    check_editor(second->editor, "second", 6);
    wsap_ide_focus_dock_panel(&ide, WSAP_PANEL_SEARCH);
    assert(wui_tk_surface_paste_text(&surface));
    wsap_ide_focus_active_content(&ide);
    assert(deliver_paste(&surface, "query"));
    assert(!strcmp(wui_tk_input_text(ide.dock_search_input), "query"));
    check_editor(first->editor, "", 0);
#endif
    assert(wui_tk_surface_finish(&surface));
    wsap_ide_destroy(&ide);
}

/* p asks for the clipboard, and the keys after it wait for the answer. */
static void test_vim_clipboard(void)
{
    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    ide.settings.vim_mode = true;
    wsap_ide_build_ui(&ide);
    wui_tk_surface surface;
    struct clipboard_probe clipboard = {0};
    wui_tk_surface_init(&surface, &(wui_tk_surface_host){ .paste_text = request_paste }, &clipboard);
    assert(wui_tk_surface_set_root(&surface, ide.ui_root));
    wui_tk_surface_resize(&surface, wui_tk_vec2i_make(1280, 720));
    wsap_editor_view *first = wsap_ide_open_new_file(&ide)->editor;
    assert(editor_document_insert(first->doc, 0, "one two", 7));
    wsap_editor_view *ev = wsap_ide_open_new_file(&ide)->editor;
    assert(editor_document_insert(ev->doc, 0, "six ten", 7));
    wsap_editor_view_set_caret(ev, 0, 0);

    /* The word came from another application, or from another tab. */
    type_keys(ev, "viwp");
    assert(clipboard.requests == 1);
    check_selection(ev, "six ten", 0, 3);
    assert(deliver_paste(&surface, "red"));
    check_editor(ev, "red ten", 2);
    /* The replaced word does not take its place. */
    type_keys(ev, "wviwp");
    assert(clipboard.requests == 2 && deliver_paste(&surface, "red"));
    check_editor(ev, "red red", 6);
    type_keys(ev, "u.");
    assert(clipboard.requests == 3 && deliver_paste(&surface, "blue"));
    check_editor(ev, "red blue", 7);

    /* Everything typed before the answer runs after it, in order. */
    type_keys(ev, "0viwpA!");
    press_key(ev, WUI_TK_UI_KEY_ESCAPE, 0, 0);
    type_keys(ev, "0Px");
    assert(clipboard.requests == 4);
    check_selection(ev, "red blue", 0, 3);
    assert(deliver_paste(&surface, "one"));
    check_editor(ev, "one blue!", 0);
    assert(clipboard.requests == 5 && deliver_paste(&surface, "ab"));
    check_editor(ev, "aone blue!", 1);
    assert(!strcmp(ide.vim_register->bytes, "b"));

    /* A transfer that fails pastes nothing and does not keep the input. */
    type_keys(ev, "pi");
    assert(!deliver_paste(&surface, "") && ev->vim->mode == WSAP_VIM_NORMAL);
    type_keys(ev, "-");
    check_editor(ev, "a-one blue!", 2);
    press_key(ev, WUI_TK_UI_KEY_ESCAPE, 0, 0);
    uint64_t now = 10000;
    type_keys(ev, "px");
    wui_tk_surface_tick(&surface, now);
    wui_tk_surface_tick(&surface, now + 900);
    check_editor(ev, "a-one blue!", 1);
    wui_tk_surface_tick(&surface, now + 1100);
    check_editor(ev, "aone blue!", 1);
    assert(!deliver_paste(&surface, "late"));
    check_editor(ev, "aone blue!", 1);
    /* An ordinary paste still works. */
    assert(wui_tk_surface_paste_text(&surface) && deliver_paste(&surface, "+"));
    check_editor(ev, "a+one blue!", 2);

    /* The traditional register belongs to the editor, for all of its tabs. */
    unsigned requests = clipboard.requests;
    ide.settings.vim_style = WSAP_VIM_STYLE_TRADITIONAL;
    wsap_ide_sync_editor_vim(&ide, ev);
    wsap_ide_sync_editor_vim(&ide, first);
    type_keys(ev, "wyiw");
    wsap_ide_activate_tab(&ide, ide.active_pane, 0);
    wsap_editor_view_set_caret(first, 0, 0);
    type_keys(first, "viwp");
    check_editor(first, "blue two", 3);
    type_keys(first, "wviwp");
    check_editor(first, "blue one", 7);
    assert(clipboard.requests == requests);
    assert(wui_tk_surface_finish(&surface));
    wsap_ide_destroy(&ide);
}

static void test_focused_tab_shortcuts(void)
{
    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    ide.settings.vim_mode = true;
    ide.settings.zed_shortcuts = true;
    wsap_ide_build_ui(&ide);
    wui_tk_surface main, tool;
    wui_tk_surface_init(&main, NULL, NULL);
    assert(wui_tk_surface_set_root(&main, ide.ui_root));
    wui_tk_surface_resize(&main, wui_tk_vec2i_make(1280, 720));
    wui_tk_ui_event next = make_key_press(WUI_TK_UI_KEY_TAB, 0, WUI_TK_UI_MOD_CTRL);
    wui_tk_ui_event prev = make_key_press(WUI_TK_UI_KEY_TAB, 0,
                                          WUI_TK_UI_MOD_CTRL | WUI_TK_UI_MOD_SHIFT);

    wsap_pane *left = ide.active_pane;
    assert(wsap_ide_open_new_file(&ide));
    wsap_tab *second = wsap_ide_open_new_file(&ide);
    assert(second);
    wsap_ide_split_pane(&ide, WSAP_SPLIT_HORIZONTAL, false);
    wsap_pane *right = ide.active_pane;
    assert(right != left && wsap_ide_open_new_file(&ide));
    wui_tk_widget_focus(&second->editor->widget);
    assert(wui_tk_surface_dispatch(&main, &next));
    assert(ide.active_pane == left && left->active_index == 0 && right->active_index == 1);
    assert(wui_tk_surface_dispatch(&main, &prev));
    assert(wsap_ide_active_tab(&ide) == second);

    /* Never launch a shell in a headless test. Preserve the selected split
     * of the first terminal across forward and reverse wraparound. */
    wsap_dock_terminal *sessions = calloc(3, sizeof(*sessions));
    assert(sessions);
    ide.dock_terms = sessions;
    ide.dock_term_count = ide.dock_term_cap = 3;
    for (size_t i = 0; i < 3; ++i)
        sessions[i].view = test_terminal_view(&sessions[i].term);
    sessions[0].split_view = test_terminal_view(&sessions[0].split_term);
    sessions[0].active_side = 1;
    wsap_ide_select_dock_terminal(&ide, 0);
#ifdef __APPLE__
    assert(binding(&ide, "cmd-n") == WSAP_ACT_WORKSPACE_NEW_TERMINAL);
#endif
    assert(wui_tk_surface_dispatch(&main, &prev));
    assert(wui_tk_widget_has_focus(&sessions[2].view->widget));
    assert(wui_tk_surface_dispatch(&main, &next));
    assert(wui_tk_widget_has_focus(&sessions[0].split_view->widget));
    assert(wsap_ide_active_tab(&ide) == second);

    /* Dock switching is local even without the optional editor preset. */
    ide.settings.zed_shortcuts = false;
    wsap_ide_move_dock_panel(&ide, WSAP_PANEL_TERMINAL, WSAP_DOCK_RIGHT, 0);
    assert(wui_tk_surface_dispatch(&main, &next));
    assert(wui_tk_widget_has_focus(&sessions[1].view->widget));
    assert(ide.modal_kind == WSAP_MODAL_NONE && left->active_index == 1);
    assert(wsap_ide_toggle_float(&ide, WSAP_PANEL_TERMINAL, false));
    int slot = wsap_ide_dock_of_panel(&ide, WSAP_PANEL_TERMINAL);
    assert(slot >= WSAP_DOCK_COUNT);
    wui_tk_widget *root = ide.floating[slot - WSAP_DOCK_COUNT].root;
    wui_tk_surface_init(&tool, NULL, NULL);
    assert(wui_tk_surface_set_root(&tool, root));
    wsap_ide_select_dock_terminal(&ide, 1);
    wui_tk_widget_focus(&second->editor->widget);
    assert(binding(&ide, "ctrl-tab") == WSAP_ACT_TAB_SWITCHER_TOGGLE);
    assert(wui_tk_surface_dispatch(&tool, &prev));
    assert(wui_tk_widget_has_focus(&sessions[0].split_view->widget));
    assert(wui_tk_widget_has_focus(&second->editor->widget));
    assert(ide.focused_dock == slot);

    /* The main surface retains its own focus while the tool is active. */
    wui_tk_ui_event create = make_key_press(WUI_TK_UI_KEY_CHAR, 'n', TEST_ACCEL);
    assert(wui_tk_surface_dispatch(&main, &create));
    assert(ide.active_pane == left && left->tab_count == 3 && right->tab_count == 2);
    assert(wsap_ide_active_editor(&ide) && ide.focused_dock < 0);
    assert(wui_tk_surface_dispatch(&tool, &next));
    assert(ide.dock_term_active == 1 && ide.focused_dock == slot);

    /* A reactivated window may still have the same focused input. */
    wsap_ide_pane_set_search_open(&ide, left, true, false, false);
    wui_tk_ui_event activate = wui_tk_ui_event_window_focus(true, 100);
    wui_tk_surface_deliver_window_focus(&tool, root, &activate);
    assert(ide.focus_part == WSAP_FOCUS_TERMINAL && ide.focused_dock == slot);
    wui_tk_surface_deliver_window_focus(&main, ide.ui_root, &activate);
    assert(ide.focus_part == WSAP_FOCUS_BUFFER_SEARCH && ide.focused_dock < 0);
    wsap_ide_pane_set_search_open(&ide, left, false, false, false);

    wsap_ide_focus_dock_panel(&ide, WSAP_PANEL_FILES);
    assert(wui_tk_surface_dispatch(&main, &next));
    assert(ide.focus_part == WSAP_FOCUS_SEARCH_PANEL && ide.dock_search_input);
    assert(wui_tk_widget_has_focus(wui_tk_input_widget(ide.dock_search_input)));
    assert(wui_tk_surface_dispatch(&main, &prev));
    assert(ide.dock_active_panel[WSAP_DOCK_LEFT] == WSAP_PANEL_FILES);
    assert(left->active_index == 2 && right->active_index == 1);

    /* Terminal tabs dragged into a pane use its strip, even while another
     * terminal retains focus in the floating window. */
    wsap_dnd_payload drag = { .kind = WSAP_DND_DOCK_TERM, .dock_term_idx = 1 };
    wsap_dnd_target drop = { .kind = WSAP_DND_TARGET_PANE_CENTER, .pane_idx = 1 };
    ide.dnd->cb.on_drop(&ide, &drag, &drop);
    ide.dnd->cb.on_drop(&ide, &drag, &drop);
    assert(ide.active_pane == right && right->active_index == 3 && ide.dock_term_count == 1);
    assert(wsap_ide_active_term_view(&ide) == right->tabs[3]->term_view);
#ifdef __APPLE__
    assert(binding(&ide, "cmd-n") == WSAP_ACT_WORKSPACE_NEW_TERMINAL);
#endif
    assert(wui_tk_surface_dispatch(&main, &prev));
    assert(right->active_index == 2 && wsap_ide_active_term_view(&ide) == right->tabs[2]->term_view);
    assert(wui_tk_surface_dispatch(&main, &next));
    assert(right->active_index == 3 && left->active_index == 2);
    assert(wui_tk_surface_dispatch(&tool, &next));
    assert(wsap_ide_active_term_view(&ide) == ide.dock_term_view && right->active_index == 3);
    /* An empty floating Terminal must not borrow the background pane's shell. */
    wsap_ide_close_dock_terminal(&ide, 0);
    assert(ide.focused_dock == slot && !wsap_ide_active_term_view(&ide));
    assert(wsap_dispatch_action(&ide, WSAP_ACT_BUFFER_SEARCH_DEPLOY, NULL));
    assert(!right->tabs[3]->term_view->search_open && !right->buffer_search_open);
    assert(wui_tk_surface_dispatch(&main, &next));
    assert(right->active_index == 0 && binding(&ide, "ctrl-tab") == WSAP_ACT_TAB_SWITCHER_TOGGLE);
    wsap_ide_refocus_dock(&ide, slot);
    (void)deliver_paste(&tool, "must not land in the editor");
    check_editor(wsap_ide_active_editor(&ide), "", 0);
    assert(wui_tk_surface_finish(&tool));
    assert(wui_tk_surface_finish(&main));
    wsap_ide_destroy(&ide);
}

static void run_dock_command(wsap_ide *ide, const char *label);

static void copy_query(void *ud, wui_tk_str text)
{
    assert(text.len == 5 && !memcmp(text.data, "alpha", 5));
    ((struct clipboard_probe *)ud)->copied = true;
}

static void test_terminal_commands(const char *root)
{
    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    wsap_ide_build_ui(&ide);
    wui_tk_surface main;
    struct clipboard_probe clipboard = {0};
    wui_tk_surface_init(&main, &(wui_tk_surface_host){
        .copy_text = copy_query, .paste_text = request_paste, .paste_primary = request_paste,
    }, &clipboard);
    assert(wui_tk_surface_set_root(&main, ide.ui_root));
    wui_tk_surface_resize(&main, wui_tk_vec2i_make(1280, 720));
    wsap_tab *doc = wsap_ide_open_new_file(&ide);
    assert(doc);
    wsap_editor_view_insert_text(doc->editor, "unsaved", 7);
    char path[PATH_MAX];
    test_path_join(path, sizeof(path), root, "reopen.txt");
    test_write_string(path, "closed file");
    assert(wsap_ide_open_file(&ide, path, 1, 1));
    wsap_ide_close_tab(&ide, ide.active_pane, 1, false);
    assert(ide.closed_count == 1 && wsap_ide_active_tab(&ide) == doc);

    wsap_dock_terminal *tabs = calloc(3, sizeof(*tabs));
    assert(tabs);
    ide.dock_terms = tabs;
    ide.dock_term_count = ide.dock_term_cap = 3;
    for (size_t i = 0; i < 3; ++i)
        tabs[i].view = test_terminal_view(&tabs[i].term);
    wsap_terminal_view *side = tabs[1].split_view = test_terminal_view(&tabs[1].split_term);
    int shell = test_terminal_capture(&tabs[1].split_term->pty);
    tabs[1].active_side = 1;
    tabs[1].split_dir = WSAP_SPLIT_HORIZONTAL;
    side->term->cols = 80;
    side->term->rows = 20;
    side->term->initial_cwd = strdup(root);
    assert(wsap_vtcore_feed(side->term->core, "alpha alpha", 11, 0));
    wsap_ide_select_dock_terminal(&ide, 1);
    assert(wsap_ide_active_term_view(&ide) == side);
    assert(binding(&ide, "secondary-n") == WSAP_ACT_WORKSPACE_NEW_TERMINAL);
#ifdef __APPLE__
    wui_tk_ui_event prev = make_key_press(WUI_TK_UI_KEY_CHAR, '[', TEST_ACCEL | WUI_TK_UI_MOD_SHIFT);
    wui_tk_ui_event next = make_key_press(WUI_TK_UI_KEY_CHAR, '}', TEST_ACCEL | WUI_TK_UI_MOD_SHIFT);
    assert(wui_tk_surface_dispatch(&main, &prev) && ide.dock_term_active == 0);
    assert(wui_tk_surface_dispatch(&main, &next) && ide.dock_term_view == side);
#endif
    wsap_modals_open(&ide, WSAP_MODAL_FILE_FINDER);
    wsap_modals_close(&ide);
    assert(ide.focus_part == WSAP_FOCUS_TERMINAL && wui_tk_widget_has_focus(&side->widget));
    assert(wsap_dispatch_action(&ide, WSAP_ACT_EDITOR_SELECT_ALL, NULL));
    assert(side->term->has_selection && !tabs[1].term->has_selection);
    wsap_term_clear_selection(side->term);
    assert(wsap_dispatch_action(&ide, WSAP_ACT_WORKSPACE_SAVE, NULL));
    assert(wsap_dispatch_action(&ide, WSAP_ACT_EDITOR_CUT, NULL));
    assert(wsap_dispatch_action(&ide, WSAP_ACT_EDITOR_UNDO, NULL));
    assert(wsap_dispatch_action(&ide, WSAP_ACT_BUFFER_SEARCH_DEPLOY_REPLACE, NULL));
    assert(ide.modal_kind == WSAP_MODAL_NONE && !ide.active_pane->buffer_search_open);
    check_editor(doc->editor, "unsaved", 7);

    /* A focused terminal's Find field consumes the edit, including native
     * clipboard commands and terminal bindings that would write to the PTY. */
    assert(wsap_dispatch_action(&ide, WSAP_ACT_BUFFER_SEARCH_DEPLOY, NULL));
    assert(side->search_open && !tabs[1].view->search_open);
    assert(wsap_dispatch_action(&ide, WSAP_ACT_EDITOR_PASTE, NULL) && clipboard.requests == 1);
    assert(deliver_paste(&main, "alpha"));
    assert(!strcmp(side->search_query, "alpha") && side->search_match_count == 2);
    size_t match = side->search_current;
    assert(wsap_dispatch_action(&ide, WSAP_ACT_SEARCH_SELECT_NEXT_MATCH, NULL));
    assert(match != side->search_current);
    assert(wsap_dispatch_action(&ide, WSAP_ACT_SEARCH_SELECT_PREVIOUS_MATCH, NULL));
    assert(match == side->search_current);
    assert(wsap_dispatch_action(&ide, WSAP_ACT_EDITOR_SELECT_ALL, NULL));
    assert(side->search_selected && !side->term->has_selection);
    assert(wsap_dispatch_action(&ide, WSAP_ACT_EDITOR_COPY, NULL) && clipboard.copied);
    clipboard.copied = false;
    wui_tk_ui_event cut = make_key_press(WUI_TK_UI_KEY_CHAR, 'x', TEST_ACCEL);
    assert(wui_tk_surface_dispatch(&main, &cut));
    assert(clipboard.copied && !side->search_selected && !side->search_query_len);
    assert(wsap_dispatch_action(&ide, WSAP_ACT_EDITOR_PASTE, NULL) && clipboard.requests == 2);
    assert(deliver_paste(&main, "alpha"));
    assert(wsap_dispatch_action(&ide, WSAP_ACT_EDITOR_SELECT_ALL, NULL));
    assert(wsap_dispatch_action(&ide, WSAP_ACT_TERMINAL_PASTE_TEXT, "\"beta\""));
    assert(!strcmp(side->search_query, "beta"));
#ifdef __APPLE__
    wui_tk_ui_event erase = make_key_press(WUI_TK_UI_KEY_BACKSPACE, 0, TEST_ACCEL);
    assert(wui_tk_surface_dispatch(&main, &erase) && !side->search_query_len);
#endif
    char bytes[8];
    assert(test_terminal_read(shell, bytes, sizeof(bytes)) < 0);
    assert(wsap_dispatch_action(&ide, WSAP_ACT_BUFFER_SEARCH_DISMISS, NULL));
    assert(!side->search_open);
#ifdef WUI_TK_HAS_CANCEL_PASTE
    assert(wsap_terminal_view_request_paste(side, true));
    wsap_terminal_view_set_search_open(side, true);
    assert(!deliver_paste(&main, "shell text"));
    assert(strcmp(side->search_query, "shell text"));
    assert(wsap_dispatch_action(&ide, WSAP_ACT_TERMINAL_PASTE, NULL));
    wsap_terminal_view_set_search_open(side, false);
    assert(!deliver_paste(&main, "find text"));
    assert(test_terminal_read(shell, bytes, sizeof(bytes)) < 0);
#endif
    assert(wsap_dispatch_action(&ide, WSAP_ACT_TERMINAL_PASTE, NULL));
    assert(deliver_paste(&main, "hi"));
    assert(test_terminal_read(shell, bytes, sizeof(bytes)) == 2 && !memcmp(bytes, "hi", 2));

    /* A tab swap must preserve the active side. Swapping panes moves the
     * active shell within that tab. Closing the primary keeps the other alive. */
    assert(wsap_dispatch_action(&ide, WSAP_ACT_PANE_SWAP_ITEM_LEFT, NULL));
    assert(ide.dock_term_active == 0 && ide.dock_term_view == side);
    assert(wsap_dispatch_action(&ide, WSAP_ACT_WORKSPACE_SWAP_PANE_LEFT, NULL));
    assert(tabs[0].view == side && ide.dock_term_view == side);
    assert(wsap_dispatch_action(&ide, WSAP_ACT_WORKSPACE_SWAP_PANE_RIGHT, NULL));
    assert(tabs[0].split_view == side && ide.dock_term_view == side);
    assert(wsap_dispatch_action(&ide, WSAP_ACT_WORKSPACE_ACTIVATE_PANE_LEFT, NULL));
    assert(tabs[0].view == ide.dock_term_view);
    uint32_t close_mod = TEST_ACCEL;
#ifndef __APPLE__
    close_mod |= WUI_TK_UI_MOD_SHIFT;
#endif
    wui_tk_ui_event close_tab = make_key_press(WUI_TK_UI_KEY_CHAR, 'w', close_mod);
    assert(wui_tk_surface_dispatch(&main, &close_tab));
    assert(ide.dock_term_count == 3 && tabs[0].view == side && !tabs[0].split_view);
    assert(wui_tk_widget_has_focus(&side->widget));
    assert(wsap_dispatch_action(&ide, WSAP_ACT_PANE_ACTIVATE_LAST_ITEM, NULL));
    assert(ide.dock_term_active == 2);
    assert(wsap_dispatch_action(&ide, WSAP_ACT_PANE_ACTIVATE_ITEM, "0"));
    assert(ide.dock_term_active == 0);
    run_dock_command(&ide, "Pane: Close Other Items");
    assert(ide.dock_term_count == 1 && ide.dock_term_view == side);
    assert(wsap_dispatch_action(&ide, WSAP_ACT_PANE_CLOSE_ALL_ITEMS, NULL));
    assert(!ide.dock_term_count && wui_tk_widget_has_focus(&doc->editor->widget));
    wsap_ide_focus_dock_panel(&ide, WSAP_PANEL_FILES);
    assert(wsap_dispatch_action(&ide, WSAP_ACT_PANE_CLOSE_ACTIVE_ITEM, NULL));
    assert(!ide.settings.left_dock_open && wsap_ide_active_tab(&ide) == doc);
    check_editor(doc->editor, "unsaved", 7);
    assert(ide.modal_kind == WSAP_MODAL_NONE);
    assert(ide.closed_count == 2);
    assert(wsap_dispatch_action(&ide, WSAP_ACT_PANE_REOPEN_CLOSED_ITEM, NULL));
    assert(wsap_ide_active_tab(&ide)->path && !strcmp(wsap_ide_active_tab(&ide)->path, path));
    assert(ide.closed_count == 1 && ide.closed_tabs[0].kind == WSAP_ITEM_TERMINAL);
    assert(!strcmp(ide.closed_tabs[0].path, root));
    assert(wui_tk_surface_finish(&main));
    wsap_ide_destroy(&ide);
    close(shell);
}

static void run_dock_command(wsap_ide *ide, const char *label)
{
    wsap_modals_open(ide, WSAP_MODAL_COMMAND_PALETTE);
    for (size_t i = 0; i < ide->picker_count; ++i) {
        if (strcmp(ide->picker_items[i].label, label)) continue;
        ide->picker_selected = i;
        assert(wsap_modals_confirm(ide, false));
        assert(ide->modal_kind == WSAP_MODAL_NONE);
        return;
    }
    assert(!"Dock command missing");
}

static void test_floating_commands(void)
{
    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    wsap_ide_build_ui(&ide);
    run_dock_command(&ide, "Float Search");
    int slot = wsap_ide_dock_of_panel(&ide, WSAP_PANEL_SEARCH);
    assert(slot >= WSAP_DOCK_COUNT && ide.dock_panel_count[slot] == 1);
    assert(wsap_dispatch_action(&ide, WSAP_ACT_PROJECT_SEARCH_OPEN_TEXT_FINDER, NULL));
    assert(wsap_ide_dock_of_panel(&ide, WSAP_PANEL_SEARCH) == slot);
    assert(ide.active_dock == slot && ide.dock_search_input);
    int width = ide.floating[slot - WSAP_DOCK_COUNT].size.x;
    float bottom = ide.settings.bottom_dock_height;
    assert(wsap_dispatch_action(&ide, WSAP_ACT_WORKSPACE_INCREASE_ACTIVE_DOCK_SIZE, "{\"px\":15}"));
    assert(ide.floating[slot - WSAP_DOCK_COUNT].size.x == width + 15);
    assert(ide.settings.bottom_dock_height == bottom);
    run_dock_command(&ide, "Dock Search");
    assert(ide.dock_panels[WSAP_DOCK_LEFT][1] == WSAP_PANEL_SEARCH);
    run_dock_command(&ide, "Float Left Dock");
    slot = wsap_ide_dock_of_panel(&ide, WSAP_PANEL_FILES);
    assert(slot >= WSAP_DOCK_COUNT && ide.dock_panel_count[slot] == 5);
    assert(wsap_dispatch_action(&ide, WSAP_ACT_GIT_PANEL_FOCUS_CHANGES, NULL));
    assert(ide.active_dock == slot && ide.dock_active_panel[slot] == WSAP_PANEL_GIT);
    run_dock_command(&ide, "Dock Git Group");
    assert(ide.dock_panel_count[WSAP_DOCK_LEFT] == 5);
    wsap_ide_move_dock_panel(&ide, WSAP_PANEL_OUTLINE, WSAP_DOCK_TOP, 0);
    run_dock_command(&ide, "Toggle Top Dock");
    assert(!ide.top_dock_open);
    run_dock_command(&ide, "Toggle Top Dock");
    assert(ide.top_dock_open);
    run_dock_command(&ide, "Float Bottom Dock");
    run_dock_command(&ide, "Reset Dock Layout");
    assert(wsap_ide_dock_of_panel(&ide, WSAP_PANEL_TERMINAL) == WSAP_DOCK_BOTTOM);
    assert(wsap_ide_dock_of_panel(&ide, WSAP_PANEL_OUTLINE) == WSAP_DOCK_LEFT);
    assert(!ide.top_dock_open && ide.settings.left_dock_open);
    wsap_ide_destroy(&ide);
}

static void test_close_during_dispatch(void)
{
    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    wsap_tab *keep = wsap_ide_open_new_file(&ide);
    assert(keep);

    wsap_tab *tab = wsap_ide_open_new_file(&ide);
    assert(tab);
    wsap_editor_view_set_vim_enabled(tab->editor, true);
    wui_tk_ui_event text = wui_tk_ui_event_text(":q!", 3u, 0u);
    assert(wui_tk_widget_event(&tab->editor->widget, &text));
    press_key(tab->editor, WUI_TK_UI_KEY_ENTER, 0, 0);
    assert(wsap_ide_active_tab(&ide) == keep);

    /* A text event can contain more than one command. Stop at the first close. */
    tab = wsap_ide_open_new_file(&ide);
    assert(tab);
    wsap_editor_view_set_vim_enabled(tab->editor, true);
    text = wui_tk_ui_event_text("ZQZQ", 4u, 0u);
    assert(wui_tk_widget_event(&tab->editor->widget, &text));
    assert(wsap_ide_active_tab(&ide) == keep);

    tab = wsap_ide_open_new_file(&ide);
    assert(tab);
    press_key(tab->editor, WUI_TK_UI_KEY_CHAR, 'w', TEST_ACCEL);
    assert(wsap_ide_active_tab(&ide) == keep);
    wsap_ide_destroy(&ide);
}

static void test_fold_commands(const char *root)
{
    char path[PATH_MAX];
    test_path_join(path, sizeof(path), root, "folds.c");
    test_write_string(path, SAMPLE_SOURCE);
    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    assert(wsap_ide_open_file(&ide, path, 2, 1));
    wsap_editor_view *ev = wsap_ide_active_editor(&ide);
    assert(ev && wsap_dispatch_action(&ide, WSAP_ACT_EDITOR_FOLD_RECURSIVE, NULL));
    assert(editor_folds_hidden(ev->folds, 2));
    assert(editor_folds_add(ev->folds, 5, 7, "main"));
    assert(wsap_dispatch_action(&ide, WSAP_ACT_EDITOR_UNFOLD_RECURSIVE, NULL));
    assert(!editor_folds_hidden(ev->folds, 2) && editor_folds_hidden(ev->folds, 6));
    assert(wsap_dispatch_action(&ide, WSAP_ACT_EDITOR_FOLD, NULL));
    assert(editor_folds_hidden(ev->folds, 2));
    assert(wsap_dispatch_action(&ide, WSAP_ACT_EDITOR_UNFOLD_LINES, NULL));
    assert(!editor_folds_hidden(ev->folds, 2) && editor_folds_hidden(ev->folds, 6));
    wsap_ide_destroy(&ide);
}

static void check_text(const wsap_editor_view *view, const char *expected)
{
    char *text = editor_text_dup(editor_document_text(view->doc), NULL);
    if (strcmp(text, expected)) fprintf(stderr, "got [%s], expected [%s]\n", text, expected);
    assert(!strcmp(text, expected));
    free(text);
}

static void click_text(wui_tk_surface *surface, const wsap_editor_view *view, wui_tk_pointer_kind kind,
                       uint32_t line, float column, uint64_t time_ms)
{
    wui_tk_rect2i bounds = wui_tk_widget_bounds(&view->widget);
    wui_tk_pointer_event pointer = {
        .kind = kind, .button = WUI_TK_POINTER_BUTTON_PRIMARY,
        .pos = {bounds.x + view->gutter_w + (int)(column * view->mono.advance),
                bounds.y + view->pad_y + (int)line * view->line_h + view->line_h / 2},
    };
    wui_tk_ui_event event = wui_tk_ui_event_pointer(pointer, time_ms);
    wui_tk_surface_dispatch(surface, &event);
}

/* y and d act on a selection, whatever made it. */
static void test_vim_selections(const char *root)
{
    const uint32_t shift = WUI_TK_UI_MOD_SHIFT, alt = WUI_TK_UI_MOD_ALT;
    static const char text[] = "word two\nabc\n";
    char path[PATH_MAX];
    test_path_join(path, sizeof(path), root, "selections.txt");
    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    ide.settings.lsp_enabled = false;
    ide.settings.vim_mode = true;
    ide.settings.zed_shortcuts = true;
    wsap_ide_build_ui(&ide);
    wui_tk_surface surface;
    wui_tk_surface_init(&surface, &(wui_tk_surface_host){0}, NULL);
    wui_tk_css_sheet sheet = {0};
    assert(wsap_theme_build_css(ide.theme, "sans-serif", 14, &sheet));
    wui_tk_surface_set_sheet(&surface, &sheet);
    assert(wui_tk_surface_set_root(&surface, ide.ui_root));
    wui_tk_surface_resize(&surface, wui_tk_vec2i_make(1280, 720));
    test_write_string(path, text);
    wsap_editor_view *ev = wsap_ide_open_file(&ide, path, 1, 1)->editor;
    wui_tk_surface_tick(&surface, 500);
    wui_tk_scene scene = {0};
    assert(wui_tk_surface_build_scene(&surface, &scene) == WUI_TK_OK);
    uint64_t now = 1000;
    for (int way = 0; way < 11; ++way) {
        const char *selected = way == 2 || way == 6 || way > 7 ? "word two" : way == 7 ? "wo" : "word";
        for (int cut = 0; cut < 2; ++cut) {
            press_key(ev, WUI_TK_UI_KEY_ESCAPE, 0, 0);
            wsap_editor_view_set_caret(ev, 0, 0);
            if (way < 4) type_keys(ev, "v");
            switch (way) {
            case 0: type_keys(ev, "lll"); break;
            case 1: assert(wsap_dispatch_action(&ide, WSAP_ACT_EDITOR_MOVE_TO_NEXT_WORD_END, NULL)); break;
            case 2: press_key(ev, WUI_TK_UI_KEY_END, 0, 0); break;
            case 3:
                assert(wsap_dispatch_action(&ide, WSAP_ACT_EDITOR_SELECT_TO_NEXT_WORD_END, NULL));
                break;
            case 4: assert(wsap_dispatch_action(&ide, WSAP_ACT_EDITOR_SELECT_NEXT, NULL)); break;
            case 5:
            case 6:
                click_text(&surface, ev, WUI_TK_POINTER_PRESS, 0, 0.3f, now += 1000);
                if (way == 6) {
                    click_text(&surface, ev, WUI_TK_POINTER_MOTION, 0, 20.0f, now += 20);
                } else {
                    click_text(&surface, ev, WUI_TK_POINTER_RELEASE, 0, 0.3f, now += 20);
                    click_text(&surface, ev, WUI_TK_POINTER_PRESS, 0, 0.3f, now += 20);
                }
                click_text(&surface, ev, WUI_TK_POINTER_RELEASE, 0, way == 6 ? 20.0f : 0.3f, now += 20);
                break;
            case 7:
                press_key(ev, WUI_TK_UI_KEY_RIGHT, 0, shift);
                press_key(ev, WUI_TK_UI_KEY_RIGHT, 0, shift);
                break;
            case 8: press_key(ev, WUI_TK_UI_KEY_END, 0, shift); break;
            case 9: assert(wsap_dispatch_action(&ide, WSAP_ACT_EDITOR_SELECT_TO_END_OF_LINE, NULL)); break;
            case 10:
                type_keys(ev, "$");
                press_key(ev, WUI_TK_UI_KEY_HOME, 0, shift);
                selected = "word tw";
                break;
            }
            assert(ev->vim->mode == WSAP_VIM_VISUAL);
            type_keys(ev, cut ? "d" : "y");
            assert(ev->vim->mode == WSAP_VIM_NORMAL && !strcmp(ev->vim->shared->bytes, selected));
            if (cut) check_text(ev, text + strlen(selected));
            else check_text(ev, text);
        }
        assert(editor_document_undo(ev->doc, NULL));
        check_text(ev, text);
    }
    /* A click ends Visual mode. */
    type_keys(ev, "v");
    click_text(&surface, ev, WUI_TK_POINTER_PRESS, 1, 1.3f, now += 1000);
    click_text(&surface, ev, WUI_TK_POINTER_RELEASE, 1, 1.3f, now += 20);
    assert(ev->vim->mode == WSAP_VIM_NORMAL && wsap_editor_view_caret_offset(ev) == 10);

    /* Option and an arrow move the selected lines, and keep them selected. */
    wsap_editor_view_set_caret(ev, 0, 0);
    editor_document_replace(ev->doc, 0, editor_text_length(editor_document_text(ev->doc)),
                            "1\n2\n33\n4\n5\n6\n", 13);
    wsap_editor_view_notify_change(ev);
    type_keys(ev, "jjlVj");
    assert(wsap_editor_view_caret_offset(ev) == 7);
    const struct wsap_cursor *pc = wsap_cursors_primary_const(&ev->cursors);
    press_key(ev, WUI_TK_UI_KEY_DOWN, 0, alt);
    check_text(ev, "1\n2\n5\n33\n4\n6\n");
    assert(ev->vim->mode == WSAP_VIM_VISUAL_LINE && pc->anchor == 6 && pc->head == 11);
    assert(wsap_editor_view_caret_offset(ev) == 9);
    for (int i = 0; i < 3; ++i) press_key(ev, WUI_TK_UI_KEY_UP, 0, alt);
    check_text(ev, "33\n4\n1\n2\n5\n6\n");
    assert(ev->vim->mode == WSAP_VIM_VISUAL_LINE && pc->anchor == 0 && pc->head == 5);
    type_keys(ev, "d");
    assert(!strcmp(ev->vim->shared->bytes, "33\n4\n"));
    check_text(ev, "1\n2\n5\n6\n");
    wui_tk_scene_destroy(&scene);
    wui_tk_surface_set_root(&surface, NULL);
    wsap_ide_destroy(&ide);
    wui_tk_surface_destroy(&surface);
    wui_tk_css_sheet_destroy(&sheet);
}

/* Carets pass over a collapsed section, and a jump into one opens it. */
static void test_fold_navigation(const char *root)
{
    char path[PATH_MAX];
    test_path_join(path, sizeof(path), root, "fold-moves.c");
    test_write_string(path, SAMPLE_SOURCE);
    for (int vim = 0; vim < 2; ++vim) {
        wsap_ide ide;
        assert(wsap_ide_init(&ide, true));
        ide.settings.lsp_enabled = false;
        ide.settings.vim_mode = vim;
        wsap_editor_view *ev = wsap_ide_open_file(&ide, path, 1, 1)->editor;
        const struct editor_text *text = editor_document_text(ev->doc);
        uint32_t start = 0, end = 0;
        for (; !end; ++start) {
            assert(start < editor_text_line_count(text));
            if (wsap_editor_view_toggle_fold(ev, start)) assert(editor_folds_starting(ev->folds, start, &end));
        }
        --start;
        assert(end > start + 1);
        wsap_editor_view_set_caret(ev, start, 0);
        press_key(ev, WUI_TK_UI_KEY_DOWN, 0, 0);
        assert(wsap_editor_view_cursor_line(ev) == end + 1 && editor_folds_count(ev->folds) == 1);
        press_key(ev, WUI_TK_UI_KEY_UP, 0, 0);
        assert(wsap_editor_view_cursor_line(ev) == start && editor_folds_count(ev->folds) == 1);
        assert(wsap_dispatch_action(&ide, WSAP_ACT_EDITOR_MOVE_TO_END_OF_LINE, NULL));
        if (!vim) {
            press_key(ev, WUI_TK_UI_KEY_RIGHT, 0, 0);
            assert(wsap_editor_view_cursor_line(ev) == end + 1);
            press_key(ev, WUI_TK_UI_KEY_LEFT, 0, 0);
            assert(wsap_editor_view_cursor_line(ev) == start && editor_folds_count(ev->folds) == 1);
        }
        /* A jump opens the section. Closing it takes the caret to its header. */
        assert(wsap_ide_open_file(&ide, path, start + 2, 1)->editor == ev);
        assert(!editor_folds_count(ev->folds) && wsap_editor_view_cursor_line(ev) == start + 1);
        assert(wsap_dispatch_action(&ide, WSAP_ACT_EDITOR_FOLD, NULL));
        assert(editor_folds_count(ev->folds) == 1 && wsap_editor_view_cursor_line(ev) == start);
        wsap_ide_destroy(&ide);
    }
}

static void test_action_routing(const char *root)
{
    char sample_path[PATH_MAX];
    test_path_join(sample_path, sizeof(sample_path), root, "sample.c");
    test_write_string(sample_path, SAMPLE_SOURCE);

    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    assert(wsap_ide_open_file(&ide, sample_path, 1u, 1u) != NULL);

    /* Invalid IDs must return false. */
    assert(!wsap_dispatch_action(&ide, WSAP_ACT_NONE, NULL));
    assert(!wsap_dispatch_action(&ide, WSAP_ACT_COUNT, NULL));
    assert(!wsap_dispatch_action(NULL, WSAP_ACT_EDITOR_MOVE_RIGHT, NULL));

    /* The dispatcher consumes a disabled shortcut without editing the tab.
     * The routing sweep below therefore cannot establish command behavior. */
    wsap_editor_view *editor = wsap_ide_active_editor(&ide);
    assert(editor);
    uint64_t revision = editor_document_revision(editor->doc);
    wsap_focus_part previous = ide.focus_part;
    ide.focus_part = WSAP_FOCUS_TERMINAL;
    assert(!wsap_action_enabled_for_focus(&ide, WSAP_ACT_EDITOR_DELETE_LINE));
    assert(wsap_dispatch_action(&ide, WSAP_ACT_EDITOR_DELETE_LINE, NULL));
    assert(editor_document_revision(editor->doc) == revision);
    ide.focus_part = previous;

    /* Exercise every registered action with NULL arguments. */
    size_t total = wsap_action_count();
    assert(total == (size_t)(WSAP_ACT_COUNT - 1));
    for (int id = (int)WSAP_ACT_NONE + 1; id < (int)WSAP_ACT_COUNT; id++) {
        wsap_action_id act = (wsap_action_id)id;
        if (act == WSAP_ACT_ZED_QUIT || act == WSAP_ACT_WORKSPACE_CLOSE_WINDOW) {
            ide.quit_requested = false;
            assert(wsap_dispatch_action(&ide, act, NULL));
            assert(ide.quit_requested);
            ide.quit_requested = false;
            continue;
        }
        bool handled = wsap_dispatch_action(&ide, act, NULL);
        if (!handled) {
            const wsap_action_info *info = wsap_action_get(act);
            fprintf(stderr, "Unhandled action %d (%s)\n", id, info ? info->name : "?");
        }
        assert(handled);
    }

    wsap_ide_destroy(&ide);
}

static void test_targeted_behavior(const char *root)
{
    char sample_path[PATH_MAX];
    test_path_join(sample_path, sizeof(sample_path), root, "behavior.c");
    test_write_string(sample_path, SAMPLE_SOURCE);

    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    wsap_tab *t1 = wsap_ide_open_file(&ide, sample_path, 1u, 1u);
    assert(t1 != NULL);
    wsap_editor_view *ev = wsap_ide_active_editor(&ide);
    assert(ev != NULL);

    /* Selection and multi-cursor collapse on Cancel. */
    assert(wsap_dispatch_action(&ide, WSAP_ACT_EDITOR_SELECT_ALL, NULL));
    const struct wsap_cursor *pc = wsap_cursors_primary_const(&ev->cursors);
    assert(wsap_cursor_end(*pc) == editor_text_length(editor_document_text(ev->doc)));

    assert(wsap_dispatch_action(&ide, WSAP_ACT_EDITOR_CANCEL, NULL));
    pc = wsap_cursors_primary_const(&ev->cursors);
    assert(wsap_cursor_empty(*pc));

    assert(wsap_dispatch_action(&ide, WSAP_ACT_EDITOR_MOVE_TO_BEGINNING, NULL));
    assert(wsap_dispatch_action(&ide, WSAP_ACT_EDITOR_ADD_SELECTION_BELOW, NULL));
    assert(ev->cursors.count >= 2u);
    assert(wsap_dispatch_action(&ide, WSAP_ACT_EDITOR_CANCEL, NULL));
    assert(ev->cursors.count == 1u);

    /* Toggles update IDE settings and active view. */
    bool orig_wrap = ide.settings.soft_wrap;
    assert(wsap_dispatch_action(&ide, WSAP_ACT_EDITOR_TOGGLE_SOFT_WRAP, NULL));
    assert(ide.settings.soft_wrap == !orig_wrap);
    assert(ev->soft_wrap == !orig_wrap);

    bool orig_inlay = ide.settings.inlay_hints;
    assert(wsap_dispatch_action(&ide, WSAP_ACT_EDITOR_TOGGLE_INLAY_HINTS, NULL));
    assert(ide.settings.inlay_hints == !orig_inlay);

    uint8_t orig_ln = ide.settings.line_numbers;
    assert(wsap_dispatch_action(&ide, WSAP_ACT_EDITOR_TOGGLE_LINE_NUMBERS, NULL));
    assert(ide.settings.line_numbers == (uint8_t)((orig_ln + 1u) % 3u));

    /* Breakpoint toggle and unset. */
    assert(wsap_dispatch_action(&ide, WSAP_ACT_EDITOR_MOVE_TO_BEGINNING, NULL));
    assert(wsap_dispatch_action(&ide, WSAP_ACT_EDITOR_TOGGLE_BREAKPOINT, NULL));
    assert(wsap_breakpoints_find(&ev->breakpoints, 0u) != NULL);
    assert(wsap_dispatch_action(&ide, WSAP_ACT_DEBUGGER_UNSET_BREAKPOINT, NULL));
    assert(wsap_breakpoints_find(&ev->breakpoints, 0u) == NULL);

    /* Modal open and Cancel close. */
    assert(wsap_dispatch_action(&ide, WSAP_ACT_COMMAND_PALETTE_TOGGLE, NULL));
    assert(ide.modal_kind == WSAP_MODAL_COMMAND_PALETTE);
    assert(wsap_dispatch_action(&ide, WSAP_ACT_EDITOR_CANCEL, NULL));
    assert(ide.modal_kind == WSAP_MODAL_NONE);

    /* Dock toggles and size args. */
    bool orig_left = ide.settings.left_dock_open;
    assert(wsap_dispatch_action(&ide, WSAP_ACT_WORKSPACE_TOGGLE_LEFT_DOCK, NULL));
    assert(ide.settings.left_dock_open == !orig_left);
    ide.active_dock = 0;
    float w0 = ide.settings.left_dock_width;
    assert(wsap_dispatch_action(&ide, WSAP_ACT_WORKSPACE_INCREASE_ACTIVE_DOCK_SIZE, "{\"px\": 25}"));
    assert(ide.settings.left_dock_width >= w0);

    /* Font zoom and reset. */
    float f0 = ide.settings.buffer_font_size;
    assert(wsap_dispatch_action(&ide, WSAP_ACT_ZED_INCREASE_BUFFER_FONT_SIZE, "{\"persist\": false}"));
    assert(ide.settings.buffer_font_size > f0);
    assert(wsap_dispatch_action(&ide, WSAP_ACT_ZED_RESET_BUFFER_FONT_SIZE, "{\"persist\": false}"));
    assert(ide.settings.buffer_font_size == WSAP_DEFAULT_BUFFER_FONT_SIZE);

    /* Tab creation and numeric pane::ActivateItem. */
    assert(wsap_dispatch_action(&ide, WSAP_ACT_WORKSPACE_NEW_FILE, NULL));
    assert(ide.active_pane->tab_count == 2u);
    assert(ide.active_pane->active_index == 1u);
    assert(wsap_dispatch_action(&ide, WSAP_ACT_PANE_ACTIVATE_ITEM, "0"));
    assert(ide.active_pane->active_index == 0u);
    assert(wsap_dispatch_action(&ide, WSAP_ACT_PANE_ACTIVATE_ITEM, "1"));
    assert(ide.active_pane->active_index == 1u);

    /* Search toggles. */
    bool orig_case = ide.active_pane->search_opts.case_sensitive;
    assert(wsap_dispatch_action(&ide, WSAP_ACT_SEARCH_TOGGLE_CASE_SENSITIVE, NULL));
    assert(ide.active_pane->search_opts.case_sensitive == !orig_case);

    /* Theme toggle. */
    bool orig_dark = ide.theme->dark;
    assert(wsap_dispatch_action(&ide, WSAP_ACT_THEME_TOGGLE_MODE, NULL));
    assert(ide.theme->dark == !orig_dark);

    wsap_ide_destroy(&ide);
}

static void test_ub_and_shell_regressions(const char *root)
{
    char p1[PATH_MAX], p2[PATH_MAX], p3[PATH_MAX], p4[PATH_MAX];
    test_path_join(p1, sizeof(p1), root, "tab1.txt");
    test_path_join(p2, sizeof(p2), root, "tab2.txt");
    test_path_join(p3, sizeof(p3), root, "tab3.txt");
    test_path_join(p4, sizeof(p4), root, "tab4.txt");
    test_write_string(p1, "one\n");
    test_write_string(p2, "two\n");
    test_write_string(p3, "three\n");
    test_write_string(p4, "four\n");

    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    ide.settings.lsp_enabled = false;
    assert(wsap_ide_open_file(&ide, p1, 1u, 1u));
    assert(wsap_ide_open_file(&ide, p2, 1u, 1u));
    assert(wsap_ide_open_file(&ide, p3, 1u, 1u));
    assert(wsap_ide_open_file(&ide, p4, 1u, 1u));
    assert(ide.active_pane->tab_count == 4u);

    /* Out-of-range float and uint64 JSON arguments must not trigger UB in arg_int(). */
    assert(wsap_dispatch_action(&ide, WSAP_ACT_PANE_ACTIVATE_ITEM, "1e30"));
    assert(wsap_dispatch_action(&ide, WSAP_ACT_PANE_ACTIVATE_ITEM, "-1e30"));
    assert(wsap_dispatch_action(&ide, WSAP_ACT_PANE_ACTIVATE_ITEM, "18446744073709551615"));
    assert(wsap_dispatch_action(&ide, WSAP_ACT_WORKSPACE_INCREASE_ACTIVE_DOCK_SIZE, "{\"px\": 1e30}"));

    /* Closing right-side tabs must skip pinned tabs instead of stopping at the first pinned tab. */
    ide.active_pane->tabs[1]->pinned = true;
    ide.active_pane->tabs[3]->pinned = true;
    wsap_ide_activate_tab(&ide, ide.active_pane, 0u);
    wsap_ide_close_side_tabs(&ide, ide.active_pane, true);
    assert(ide.active_pane->tab_count == 3u);
    assert(strcmp(ide.active_pane->tabs[0]->path, p1) == 0);
    assert(strcmp(ide.active_pane->tabs[1]->path, p2) == 0);
    assert(strcmp(ide.active_pane->tabs[2]->path, p4) == 0);

    /* Closing left-side tabs must also skip pinned tabs and close unpinned tabs past them. */
    ide.active_pane->tabs[0]->pinned = false;
    ide.active_pane->tabs[1]->pinned = true;
    wsap_ide_activate_tab(&ide, ide.active_pane, 2u);
    wsap_ide_close_side_tabs(&ide, ide.active_pane, false);
    assert(ide.active_pane->tab_count == 2u);
    assert(strcmp(ide.active_pane->tabs[0]->path, p2) == 0);
    assert(strcmp(ide.active_pane->tabs[1]->path, p4) == 0);

    wsap_ide_destroy(&ide);

    /* Repeated create/destroy cycles past WSAP_DISPATCH_CACHE_SLOTS must clean up cleanly. */
    for (int i = 0; i < 6; i++) {
        wsap_ide tmp;
        assert(wsap_ide_init(&tmp, true));
        tmp.settings.lsp_enabled = false;
        assert(wsap_ide_open_file(&tmp, p1, 1u, 1u));
        assert(wsap_dispatch_action(&tmp, WSAP_ACT_EDITOR_SHOW_SIGNATURE_HELP, NULL));
        wsap_ide_destroy(&tmp);
    }

    /* Search history dispatch with a missing dock search input must be a safe no-op. */
    {
        wsap_ide tmp;
        assert(wsap_ide_init(&tmp, true));
        tmp.settings.lsp_enabled = false;
        wsap_search_history_push(&tmp.search_history, "needle");
        tmp.focus_part = WSAP_FOCUS_SEARCH_PANEL;
        tmp.dock_search_input = NULL;
        assert(wsap_dispatch_action(&tmp, WSAP_ACT_SEARCH_PREVIOUS_HISTORY_QUERY, NULL));
        assert(wsap_dispatch_action(&tmp, WSAP_ACT_SEARCH_NEXT_HISTORY_QUERY, NULL));

        /* Empty cursor list must not dereference items[0] in line-move or syntax-select actions. */
        wsap_editor_view *ev = wsap_ide_open_file(&tmp, p1, 1u, 1u)->editor;
        assert(ev);
        ev->cursors.count = 0u;
        assert(wsap_dispatch_action(&tmp, WSAP_ACT_EDITOR_MOVE_LINE_UP, NULL));
        assert(wsap_dispatch_action(&tmp, WSAP_ACT_EDITOR_MOVE_LINE_DOWN, NULL));
        assert(wsap_dispatch_action(&tmp, WSAP_ACT_EDITOR_SELECT_LARGER_SYNTAX_NODE, NULL));
        assert(wsap_dispatch_action(&tmp, WSAP_ACT_EDITOR_SELECT_SMALLER_SYNTAX_NODE, NULL));
        assert(wsap_dispatch_action(&tmp, WSAP_ACT_EDITOR_SELECT_NEXT_SYNTAX_NODE, NULL));
        assert(wsap_dispatch_action(&tmp, WSAP_ACT_EDITOR_SELECT_PREVIOUS_SYNTAX_NODE, NULL));
        assert(wsap_dispatch_action(&tmp, WSAP_ACT_EDITOR_SELECT_ENCLOSING_SYMBOL, NULL));
        ev->cursors.count = 1u;

        /* Missing match array with stale nonzero count must not dereference NULL. */
        ev->search_matches = NULL;
        ev->search_match_count = 1u;
        assert(wsap_dispatch_action(&tmp, WSAP_ACT_SEARCH_SELECT_ALL_MATCHES, NULL));
        ev->search_match_count = 0u;

        wsap_ide_destroy(&tmp);
    }
}

int main(void)
{
    char root[PATH_MAX];
    test_temp_dir_create(root, sizeof(root), "dispatch");
    test_env_isolate(root);
    test_default_shortcuts(root);
    test_skip_match();
    test_line_commands();
    test_shifted_shortcuts();
    test_vim_shortcuts(root);
    test_search_shortcuts(root);
    test_caret_navigation(root);
    test_vim_key_delivery(root);
    test_selection_wrapping(root);
    test_vim_yank_flash();
    test_vim_append_to_lines(root);
    test_vim_keymap(root);
    test_tab_focus(root);
    test_position_counter(root);
    test_fold_commands(root);
    test_fold_navigation(root);
    test_vim_selections(root);
    test_empty_splits();
    test_move_split_terminal();
    test_bottom_dock_focus();
    test_paste_target();
    test_vim_clipboard();
    test_focused_tab_shortcuts();
    test_terminal_commands(root);
    test_floating_commands();
    test_close_during_dispatch();
    test_action_routing(root);
    test_targeted_behavior(root);
    test_ub_and_shell_regressions(root);
    test_temp_dir_remove(root);
    printf("dispatch_test: PASS (%zu action IDs accepted, including disabled shortcuts)\n", wsap_action_count());
    return 0;
}
