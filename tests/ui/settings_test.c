#define _POSIX_C_SOURCE 200809L
#ifdef NDEBUG
#undef NDEBUG
#endif

#include "ui/dispatch.h"
#include "ui/modals.h"
#include "ui/panels.h"
#include "../test_support.h"

#ifdef __APPLE__
static const unsigned accel = WUI_TK_UI_MOD_SUPER;
#else
static const unsigned accel = WUI_TK_UI_MOD_CTRL;
#endif

static void send_shortcut(wui_tk_surface *surface, char ch)
{
    wui_tk_ui_event event = wui_tk_ui_event_key((wui_tk_key_event){
        .key = WUI_TK_UI_KEY_CHAR, .text = ch, .mods = accel, .pressed = true,
        .action = WUI_TK_UI_KEY_PRESS
    }, 1);
    assert(wui_tk_surface_dispatch(surface, &event));
}

static void test_editor_commands(void)
{
    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    wsap_editor_view *first = wsap_ide_open_new_file(&ide)->editor;
    wsap_editor_view *second = wsap_ide_open_new_file(&ide)->editor;
    wsap_ide_split_pane(&ide, WSAP_SPLIT_HORIZONTAL, false);
    wsap_editor_view *third = wsap_ide_active_editor(&ide);
    assert(third && third != second);
    assert(wsap_dispatch_action(&ide, WSAP_ACT_EDITOR_TOGGLE_SOFT_WRAP, NULL));
    assert(wsap_dispatch_action(&ide, WSAP_ACT_EDITOR_TOGGLE_LINE_NUMBERS, NULL));
    assert(wsap_dispatch_action(&ide, WSAP_ACT_EDITOR_TOGGLE_INLAY_HINTS, NULL));
    wsap_editor_view *views[] = { first, second, third, wsap_ide_open_new_file(&ide)->editor };
    for (size_t i = 0; i < sizeof(views) / sizeof(*views); i++) {
        assert(views[i]->soft_wrap == ide.settings.soft_wrap);
        assert(views[i]->line_numbers == ide.settings.line_numbers);
        assert(views[i]->show_inlay_hints == ide.settings.inlay_hints);
    }
    wsap_ide_destroy(&ide);
}

static void test_settings_shortcuts(void)
{
    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    wsap_ide_build_ui(&ide);
    wui_tk_surface surface;
    wui_tk_surface_init(&surface, NULL, NULL);
    assert(wui_tk_surface_set_root(&surface, ide.ui_root));
    wui_tk_surface_resize(&surface, (wui_tk_vec2i){1280, 800});
    wsap_tab *file = wsap_ide_open_new_file(&ide);
    for (int i = 0; i < 2; ++i) {
        assert(wsap_dispatch_action(&ide, WSAP_ACT_ZED_OPEN_SETTINGS, NULL));
        wsap_tab *settings = wsap_ide_active_tab(&ide);
        assert(settings && settings->kind == WSAP_ITEM_SETTINGS);
        assert(ide.focus_part == WSAP_FOCUS_SETTINGS && ide.focused_dock < 0);
        wui_tk_widget *root = settings->custom_root;
        wsap_ide_activate_tab(&ide, ide.active_pane, 0);
        assert(wsap_dispatch_action(&ide, WSAP_ACT_ZED_OPEN_SETTINGS, NULL));
        assert(wsap_ide_active_tab(&ide) == settings && ide.active_pane->tab_count == 2);
        if (!wsap_panels_settings_nav_focused(&ide))
            assert(wsap_dispatch_action(&ide, WSAP_ACT_SETTINGS_EDITOR_TOGGLE_FOCUS_NAV, NULL));
        wui_tk_key_event end = { .key = WUI_TK_UI_KEY_END, .pressed = true };
        assert(wsap_ide_handle_key(&ide, &end));
        wui_tk_widget *focused = wui_tk_surface_focused(&surface);
        assert(focused && wui_tk_widget_tooltip(focused) &&
               !strcmp(wui_tk_widget_tooltip(focused), "Security"));
        assert(settings->custom_root == root);
        assert(wsap_dispatch_action(&ide, WSAP_ACT_EDITOR_TOGGLE_SOFT_WRAP, NULL));
        assert(file->editor->soft_wrap == ide.settings.soft_wrap);
        wui_tk_key_event close = { .key = WUI_TK_UI_KEY_CHAR, .text = 'w', .mods = accel,
                                   .pressed = true };
        if (i) close = (wui_tk_key_event){ .key = WUI_TK_UI_KEY_ESCAPE, .pressed = true };
        assert(wsap_ide_handle_key(&ide, &close));
        assert(!ide.quit_requested && wsap_ide_active_tab(&ide) == file);
        assert(ide.focus_part == WSAP_FOCUS_EDITOR);
    }
    assert(wui_tk_surface_finish(&surface));
    wsap_ide_destroy(&ide);
}

static void test_settings_split_focus(void)
{
    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    wsap_ide_build_ui(&ide);
    wui_tk_surface surface;
    wui_tk_surface_init(&surface, NULL, NULL);
    assert(wui_tk_surface_set_root(&surface, ide.ui_root));
    wui_tk_surface_resize(&surface, (wui_tk_vec2i){1280, 800});
    wsap_pane *left = ide.active_pane;
    wsap_tab *file = wsap_ide_open_new_file(&ide);
    wsap_ide_pane_set_search_open(&ide, left, true, true, true);
    assert(ide.focus_part == WSAP_FOCUS_BUFFER_SEARCH);
    assert(wsap_dispatch_action(&ide, WSAP_ACT_ZED_OPEN_SETTINGS, NULL));
    wsap_tab *settings = wsap_ide_active_tab(&ide);
    assert(settings && settings->kind == WSAP_ITEM_SETTINGS);
    assert(ide.focus_part == WSAP_FOCUS_SETTINGS);
    assert(!left->search_bar || wui_tk_widget_is_hidden(left->search_bar));
    wsap_ide_split_pane(&ide, WSAP_SPLIT_HORIZONTAL, false);
    wsap_pane *right = ide.active_pane;
    assert(right != left && right->tab_count == 1);
    wui_tk_widget_focus(settings->custom_root);
    assert(wui_tk_surface_focused(&surface) != settings->custom_root);
    send_shortcut(&surface, 'w');
    assert(ide.active_pane == left && wsap_ide_active_tab(&ide) == file);
    assert(right->tab_count == 1 && left->tab_count == 1);
    assert(!wui_tk_widget_is_hidden(left->search_bar));
    assert(wui_tk_surface_finish(&surface));
    wsap_ide_destroy(&ide);
}

static void test_settings_save(void)
{
    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    wsap_ide_build_ui(&ide);
    wui_tk_surface surface;
    wui_tk_surface_init(&surface, NULL, NULL);
    assert(wui_tk_surface_set_root(&surface, ide.ui_root));
    wui_tk_surface_resize(&surface, (wui_tk_vec2i){1280, 800});
    char *path = wsap_settings_config_path();
    assert(path && wsap_ide_save_settings(&ide));
    wsap_tab *config = wsap_ide_open_file(&ide, path, 0, 0);
    assert(config && config->editor);
    struct editor_document *doc = config->editor->doc;
    assert(wsap_dispatch_action(&ide, WSAP_ACT_ZED_OPEN_SETTINGS, NULL));
    ide.settings.tab_size = 7;
    send_shortcut(&surface, 's');
    wsap_settings saved;
    wsap_settings_init_defaults(&saved);
    assert(wsap_settings_load(&saved) && saved.tab_size == 7);
    assert(!editor_document_disk_changed(doc));
    char *before = editor_text_dup(editor_document_text(doc), NULL);
    assert(before && strstr(before, "tab_size"));
    assert(editor_document_insert(doc, 0, " ", 1));
    ide.settings.tab_size = 8;
    assert(!wsap_ide_save_settings(&ide));
    assert(wsap_settings_load(&saved) && saved.tab_size == 7);
    char *after = editor_text_dup(editor_document_text(doc), NULL);
    assert(after && after[0] == ' ' && !strcmp(after + 1, before));
    free(before);
    free(after);
    wsap_ide_activate_tab(&ide, ide.active_pane, 0);
    const char *manual = "{ \"dark_mode\": false, \"tab_size\": 3, \"soft_wrap\": true, "
                         "\"left_dock_open\": false, \"show_fps_overlay\": true, "
                         "\"lsp_enabled\": false, \"buffer_font_size\": 19 }";
    assert(editor_document_replace(doc, 0, editor_text_length(editor_document_text(doc)),
                                   manual, strlen(manual)));
    send_shortcut(&surface, 's');
    assert(ide.settings.tab_size == 3 && config->editor->tab_size == 3);
    assert(config->editor->soft_wrap && config->editor->font_size_px == 19);
    assert(!ide.theme->dark && ide.show_fps && !ide.settings.lsp_enabled);
    assert(!ide.settings.left_dock_open && wui_tk_widget_is_hidden(ide.dock_left));
    assert(editor_document_replace(doc, 0, strlen(manual), "{", 1));
    send_shortcut(&surface, 's');
    assert(!editor_document_modified(doc) && ide.settings.tab_size == 3);
    assert(!wsap_ide_save_settings(&ide));
    assert(editor_document_replace(doc, 0, 1, manual, strlen(manual)));
    send_shortcut(&surface, 's');
    assert(wsap_ide_save_settings(&ide));
    wsap_settings_clear(&saved);
    free(path);
    assert(wui_tk_surface_finish(&surface));
    wsap_ide_destroy(&ide);
}

static void test_keymap_save(void)
{
    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    ide.settings.lsp_enabled = false;
    wsap_ide_build_ui(&ide);
    wui_tk_surface surface;
    wui_tk_surface_init(&surface, NULL, NULL);
    assert(wui_tk_surface_set_root(&surface, ide.ui_root));
    wui_tk_surface_resize(&surface, (wui_tk_vec2i){1280, 800});
    assert(wsap_dispatch_action(&ide, WSAP_ACT_ZED_OPEN_KEYMAP, NULL));
    wsap_tab *keymap = wsap_ide_active_tab(&ide);
    assert(keymap && keymap->kind == WSAP_ITEM_KEYMAP);
    send_shortcut(&surface, 's');
    char *path = wsap_settings_keymap_path();
    assert(path && access(path, F_OK) == 0);
    size_t defaults = wsap_keymap_count(ide.keymap);
    assert(wsap_dispatch_action(&ide, WSAP_ACT_ZED_OPEN_KEYMAP_FILE, NULL));
    wsap_tab *config = wsap_ide_active_tab(&ide);
    assert(config && config->editor);
    struct editor_document *doc = config->editor->doc;
    const char *json = "[{\"bindings\":{\"ctrl-alt-3\":\"editor::ToggleSoftWrap\"}}]";
    assert(editor_document_replace(doc, 0, editor_text_length(editor_document_text(doc)),
                                   json, strlen(json)));
    assert(!wsap_ide_save_keymap(&ide));
    send_shortcut(&surface, 's');
    assert(wsap_keymap_count(ide.keymap) == defaults + 1);
    bool wrap = ide.settings.soft_wrap;
    wui_tk_ui_event event = wui_tk_ui_event_key((wui_tk_key_event){
        .key = WUI_TK_UI_KEY_CHAR, .text = '3', .mods = WUI_TK_UI_MOD_CTRL | WUI_TK_UI_MOD_ALT,
        .pressed = true, .action = WUI_TK_UI_KEY_PRESS
    }, 3);
    assert(wui_tk_surface_dispatch(&surface, &event));
    assert(ide.settings.soft_wrap != wrap);
    assert(editor_document_replace(doc, 0, strlen(json), "[", 1));
    send_shortcut(&surface, 's');
    assert(wsap_keymap_count(ide.keymap) == defaults + 1);
    assert(!wsap_ide_save_keymap(&ide));
    assert(editor_document_replace(doc, 0, 1, "[]", 2));
    send_shortcut(&surface, 's');
    assert(wsap_keymap_count(ide.keymap) == defaults);
    assert(wsap_ide_save_keymap(&ide));
    assert(!editor_document_disk_changed(doc));
    free(path);
    assert(wui_tk_surface_finish(&surface));
    wsap_ide_destroy(&ide);
}

static void poll_config(wsap_ide *ide)
{
    ide->watch_check_due_ms = 0;
    assert(wsap_ide_poll_io(ide));
}

static void test_external_config(void)
{
    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    wsap_ide_build_ui(&ide);
    wui_tk_surface surface;
    wui_tk_surface_init(&surface, NULL, NULL);
    assert(wui_tk_surface_set_root(&surface, ide.ui_root));
    wui_tk_surface_resize(&surface, (wui_tk_vec2i){1280, 800});
    wsap_tab *file = wsap_ide_open_new_file(&ide);
    const char *path = ide.settings_file.path;
    assert(file && path);
    test_write_string(path, "{\"soft_wrap\":true,\"trust_all_worktrees\":true,"
                            "\"tab_size\":5,\"lsp_enabled\":false}");
    assert(!wsap_ide_save_settings(&ide));
    assert(wsap_ide_poll_io(&ide));
    assert(file->editor->soft_wrap && file->editor->tab_size == 5);
    assert(ide.settings.trust_all_worktrees);
    wsap_tab *config = wsap_ide_open_file(&ide, path, 0, 0);
    assert(config && config->editor);
    wsap_ide_focus_dock_panel(&ide, WSAP_PANEL_SEARCH);
    assert(ide.dock_search_input && wui_tk_widget_has_focus(wui_tk_input_widget(ide.dock_search_input)));
    test_write_string(path, "{\"theme_name\":\"One Light\",\"lsp_enabled\":false}");
    poll_config(&ide);
    assert(!file->editor->soft_wrap && file->editor->tab_size == 4);
    assert(!ide.settings.trust_all_worktrees && !ide.theme->dark);
    assert(!editor_document_disk_changed(config->editor->doc));
    assert(ide.dock_search_input && wui_tk_widget_has_focus(wui_tk_input_widget(ide.dock_search_input)));
    test_write_string(path, "{");
    poll_config(&ide);
    assert(!ide.theme->dark && !wsap_ide_save_settings(&ide));
    test_write_string(path, "{\"lsp_enabled\":false}");
    poll_config(&ide);
    assert(ide.theme->dark && wsap_ide_save_settings(&ide));

    const char *keys = ide.keymap_file.path;
    size_t defaults = wsap_keymap_count(ide.keymap);
    test_write_string(keys, "[{\"bindings\":{\"ctrl-alt-3\":\"editor::ToggleSoftWrap\"}}]");
    assert(!wsap_ide_save_keymap(&ide));
    poll_config(&ide);
    assert(wsap_keymap_count(ide.keymap) == defaults + 1);
    const char *invalid[] = {
        "[{\"bindings\":{\"ctrl-b\":\"editor::Typo\"}}]",
        "[{\"context\":1,\"bindings\":{\"ctrl-b\":\"editor::Copy\"}}]",
        "[{\"binding\":{\"ctrl-b\":\"editor::Copy\"}}]",
        "[{\"bindings\":{\"ctrl-b\":\"\"}}]",
        "[{\"bindings\":{\"ctrl-b\\u0000 a\":\"editor::Copy\"}}]",
        "[{\"bindings\":{\"ctrl-b\":\"editor::Copy\\u0000more\"}}]",
        "[{\"bindings\":{\"ctrl-b\":[\"editor::Copy\\u0000more\",1]}}]",
        "[{\"bindings\":{\"ctrl-b\":[\"editor::Copy\",1,2]}}]",
        "[{\"context\":\"\\u0000Editor\",\"bindings\":{\"ctrl-b\":\"editor::Copy\"}}]",
    };
    for (size_t i = 0; i < sizeof(invalid) / sizeof(*invalid); i++) {
        test_write_string(keys, invalid[i]);
        poll_config(&ide);
        assert(wsap_keymap_count(ide.keymap) == defaults + 1);
        assert(!wsap_ide_save_keymap(&ide));
    }
    test_write_string(keys, "[]");
    poll_config(&ide);
    assert(wsap_keymap_count(ide.keymap) == defaults && wsap_ide_save_keymap(&ide));
    assert(wui_tk_surface_finish(&surface));
    wsap_ide_destroy(&ide);
}

static void test_profiles(void)
{
    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    char *path = wsap_settings_config_path();
    assert(path && wsap_ide_save_settings(&ide));
    test_write_string(path, "{\"profiles\":[{\"name\":\"Light\",\"theme_name\":\"One Light\","
                            "\"vim_mode\":true,\"soft_wrap\":true,\"line_numbers\":2,"
                            "\"ui_font_size\":21,\"buffer_font_size\":24}]}");
    assert(wsap_settings_load(&ide.settings));
    wsap_editor_view *first = wsap_ide_open_new_file(&ide)->editor;
    wsap_editor_view *second = wsap_ide_open_new_file(&ide)->editor;
    wsap_modals_open(&ide, WSAP_MODAL_PROFILES);
    assert(ide.picker_count == 2);
    ide.picker_selected = 1;
    assert(wsap_modals_confirm(&ide, false));
    assert(!ide.theme->dark && !ide.settings.dark_mode && !strcmp(ide.settings.profile_name, "Light"));
    assert(first->soft_wrap && second->soft_wrap);
    assert(first->line_numbers == 2 && second->line_numbers == 2);
    assert(first->font_size_px == 24 && second->font_size_px == 24);
    assert(first->vim && first->vim->enabled && second->vim && second->vim->enabled);
    ide.settings.tab_size = 8;
    wsap_modals_open(&ide, WSAP_MODAL_PROFILES);
    ide.picker_selected = 0;
    assert(wsap_modals_confirm(&ide, false));
    assert(ide.theme->dark && ide.settings.dark_mode && !strcmp(ide.settings.profile_name, "Default"));
    assert(!first->soft_wrap && !second->soft_wrap);
    assert(!first->vim->enabled && !second->vim->enabled);
    assert(first->line_numbers == 1 && second->line_numbers == 1);
    assert(first->font_size_px == WSAP_DEFAULT_BUFFER_FONT_SIZE);
    assert(ide.settings.tab_size == 8 && first->tab_size == 8);
    free(path);
    wsap_ide_destroy(&ide);
}

static void test_profile_identity(const char *root)
{
    char path[PATH_MAX];
    test_path_join(path, sizeof(path), root, "profiles.json");
    wsap_settings s;
    wsap_settings_init_defaults(&s);
    test_write_string(path, "{\"profile_name\":\"Removed\",\"ui_font_size\":17,\"profiles\":["
                            "{\"name\":\"Work\",\"dark_mode\":false},"
                            "{\"name\":\"Home\",\"ui_font_size\":20}]}");
    assert(wsap_settings_load_file(&s, path));
    assert(!strcmp(s.profile_name, "Default") && s.ui_font_size == 17);
    assert(wsap_settings_cycle_profile(&s));
    assert(!strcmp(s.profile_name, "Work") && s.ui_font_size == 17);
    assert(!s.dark_mode && !strcmp(s.theme_name, "One Light"));
    assert(!s.finder_preview);
    s.finder_preview = true;
    assert(wsap_settings_save_file(&s, path));
    wsap_settings_clear(&s);
    wsap_settings_init_defaults(&s);
    assert(wsap_settings_load_file(&s, path) && !strcmp(s.profile_name, "Work"));
    assert(s.finder_preview);
    assert(wsap_settings_cycle_profile(&s));
    assert(!strcmp(s.profile_name, "Home") && s.ui_font_size == 20 && s.dark_mode);
    const char *invalid[] = {
        "{\"ui_font_size\":27,\"profiles\":[{\"name\":\"A\"},{\"name\":\"B\"},{\"name\":\"A\"}]}",
        "{\"profiles\":[{\"name\":\"dEfAuLt\"}]}",
        "{\"profiles\":[{\"name\":\"\"}]}",
        "{\"profiles\":[{\"name\":\"Ab\\u0000cd\"}]}",
        "{\"profiles\":[{}]}",
        "{\"profiles\":{}}",
    };
    for (size_t i = 0; i < sizeof(invalid) / sizeof(*invalid); ++i) {
        test_write_string(path, invalid[i]);
        assert(!wsap_settings_load_file(&s, path));
        assert(!strcmp(s.profile_name, "Home") && s.ui_font_size == 20 && s.profile_count == 2);
    }
    assert(wsap_settings_cycle_profile(&s));
    assert(!strcmp(s.profile_name, "Work") && !s.dark_mode);
    test_write_string(path, "{\"tab_size\":8}");
    assert(wsap_settings_load_file(&s, path) && s.tab_size == 8);
    assert(!strcmp(s.profile_name, "Work") && s.profile_count == 2);
    test_write_string(path, "{\"profiles\":[]}");
    assert(wsap_settings_load_file(&s, path) && !s.profile_count);
    assert(!strcmp(s.profile_name, "Default") && !wsap_settings_cycle_profile(&s));
    wsap_settings_clear(&s);
}

static void test_profile_theme(const char *root)
{
    char path[PATH_MAX];
    test_path_join(path, sizeof(path), root, "theme-profile.json");
    wsap_settings s;
    wsap_settings_init_defaults(&s);
    assert(!strcmp(s.theme_name, WSAP_DEFAULT_THEME));
    test_write_string(path, "{\"profiles\":[{\"name\":\"Work\"},{\"name\":\"Dark\",\"dark_mode\":true}]}");
    assert(wsap_settings_load_file(&s, path));
    assert(!strcmp(s.profiles[0].theme_name, WSAP_DEFAULT_THEME));
    assert(!strcmp(s.profiles[1].theme_name, "One Dark"));
    test_write_string(path, "{\"theme_name\":\"Nord\",\"profiles\":[{\"name\":\"Work\",\"dark_mode\":true}]}");
    assert(wsap_settings_load_file(&s, path));
    assert(!strcmp(s.profiles[0].theme_name, "Nord"));
    wsap_settings_clear(&s);
}

static void test_selected_profile(const char *root)
{
    char path[PATH_MAX];
    test_path_join(path, sizeof(path), root, "selected-profile.json");
    test_write_string(path, "{\"profile_name\":\"Read\",\"ui_font_size\":20,\"profiles\":["
                            "{\"name\":\"Read\",\"ui_font_size\":18,\"soft_wrap\":true,"
                            "\"dark_mode\":false,\"line_numbers\":2,\"buffer_font_size\":23}]}");
    wsap_settings s;
    wsap_settings_init_defaults(&s);
    assert(wsap_settings_load_file(&s, path));
    assert(!strcmp(s.profile_name, "Read") && s.ui_font_size == 20);
    assert(s.soft_wrap && s.line_numbers == 2 && s.buffer_font_size == 23);
    assert(!s.dark_mode && !strcmp(s.theme_name, "One Light"));
    s.soft_wrap = false;
    assert(wsap_settings_save_file(&s, path));
    wsap_settings_clear(&s);
    wsap_settings_init_defaults(&s);
    assert(wsap_settings_load_file(&s, path));
    assert(!s.soft_wrap && s.ui_font_size == 20 && s.line_numbers == 2);
    assert(s.profile_count == 1 && s.profiles[0].soft_wrap && s.profiles[0].ui_font_size == 18);
    wsap_settings_clear(&s);
}

static void test_live_preferences(void)
{
    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    wsap_ide_build_ui(&ide);
    wui_tk_surface surface;
    wui_tk_surface_init(&surface, NULL, NULL);
    assert(wui_tk_surface_set_root(&surface, ide.ui_root));
    assert(wui_tk_surface_add_overlay(&surface, ide.modal_backdrop));
    assert(wui_tk_surface_add_overlay(&surface, ide.which_key_host));
    wui_tk_surface_resize(&surface, (wui_tk_vec2i){1280, 800});
    wsap_tab *file = wsap_ide_open_new_file(&ide);
    const char *config = ide.settings_file.path;
    const char *keys = ide.keymap_file.path;
    size_t defaults = wsap_keymap_count(ide.keymap);
    test_write_string(config, "{\"tab_size\":7,\"soft_wrap\":true,\"theme_name\":\"One Light\","
                              "\"profiles\":[{\"name\":\"Blue old\"}]}");
    test_write_string(keys, "[{\"bindings\":{\"ctrl-alt-y k\":\"editor::ToggleSoftWrap\"}}]");
    poll_config(&ide);
    assert(file && file->editor->tab_size == 7 && !ide.theme->dark && file->editor->soft_wrap);
    assert(wsap_keymap_count(ide.keymap) == defaults + 1);

    wui_tk_ui_event prefix = wui_tk_ui_event_key((wui_tk_key_event){
        .key = WUI_TK_UI_KEY_CHAR, .keycode = 'y', .text = 'y',
        .mods = WUI_TK_UI_MOD_CTRL | WUI_TK_UI_MOD_ALT, .pressed = true, .action = WUI_TK_UI_KEY_PRESS
    }, 1);
    assert(wui_tk_surface_dispatch(&surface, &prefix));
    assert(ide.pending_count && ide.pending_hint_count && ide.which_key_visible);
    assert(wsap_dispatch_action(&ide, WSAP_ACT_ZED_OPEN_SETTINGS, NULL));
    assert(!ide.pending_count && !ide.pending_hint_count && !ide.which_key_visible);

    wsap_modals_open(&ide, WSAP_MODAL_PROFILES);
    wui_tk_ui_event text = wui_tk_ui_event_text("Blue", 4, 2);
    assert(wui_tk_surface_dispatch(&surface, &text));
    assert(!strcmp(ide.modal_query, "Blue") && !strcmp(ide.picker_items[0].label, "Blue old"));
    test_write_string(config, "{\"tab_size\":6,\"soft_wrap\":true,\"theme_name\":\"One Light\","
                              "\"profiles\":[{\"name\":\"Blue newer\",\"ui_font_size\":19}]}");
    poll_config(&ide);
    assert(ide.modal_kind == WSAP_MODAL_PROFILES && !strcmp(ide.modal_query, "Blue"));
    assert(wui_tk_widget_has_focus(wui_tk_input_widget(ide.modal_input)));
    assert(!strcmp(ide.picker_items[0].label, "Blue newer"));
    assert(wsap_modals_confirm(&ide, false));
    assert(!strcmp(ide.settings.profile_name, "Blue newer") && ide.settings.ui_font_size == 19);

    assert(unlink(config) == 0 && unlink(keys) == 0);
    poll_config(&ide);
    assert(!ide.settings.profile_count && !strcmp(ide.settings.profile_name, "Default"));
    assert(ide.theme->dark && file->editor->tab_size == 4 && !file->editor->soft_wrap);
    assert(wsap_keymap_count(ide.keymap) == defaults);
    assert(wui_tk_surface_finish(&surface));
    wsap_ide_destroy(&ide);
}

static void test_keymap_filter_target(void)
{
    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    wsap_ide_build_ui(&ide);
    wsap_tab *first = wsap_ide_open_special_tab(&ide, WSAP_ITEM_KEYMAP, "First", NULL);
    wsap_tab *second = wsap_ide_open_special_tab(&ide, WSAP_ITEM_KEYMAP, "Second", NULL);
    assert(first && second && first != second);
    wsap_panels_set_keymap_filter(&ide, "editor::Copy");
    wui_tk_input *filter = wui_tk_input_of(second->custom_root->first_child->first_child);
    assert(filter);
    const wsap_action_id actions[] = {
        WSAP_ACT_KEYMAP_EDITOR_SHOW_MATCHING_KEYBINDS,
        WSAP_ACT_KEYMAP_EDITOR_TOGGLE_KEYSTROKE_SEARCH,
    };
    for (size_t i = 0; i < sizeof(actions) / sizeof(*actions); ++i) {
        wsap_ide_activate_tab(&ide, ide.active_pane, 0);
        assert(wsap_dispatch_action(&ide, actions[i], NULL));
        assert(ide.modal_kind != WSAP_MODAL_NONE);
        assert(wui_tk_input_set_text(ide.modal_input, "ctrl-y") == WUI_TK_OK);
        snprintf(ide.modal_query, sizeof(ide.modal_query), "ctrl-y");
        wsap_ide_activate_tab(&ide, ide.active_pane, 1);
        assert(!wsap_modals_confirm(&ide, false));
        assert(ide.modal_kind == WSAP_MODAL_NONE);
        assert(!strcmp(wui_tk_input_text(filter), "editor::Copy"));
    }
    wsap_ide_destroy(&ide);
}

static void test_layout_reload(void)
{
    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    wsap_ide_build_ui(&ide);
    const char *path = ide.settings_file.path;
    test_write_string(path, "{\"tab_size\":3,\"left_dock_width\":300,\"right_dock_open\":false}");
    poll_config(&ide);
    assert(ide.settings.left_dock_width == 300);
    wsap_ide_resize_dock(&ide, WSAP_DOCK_LEFT, 100, false);
    wsap_ide_resize_dock(&ide, WSAP_DOCK_RIGHT, 40, false);
    wsap_ide_set_dock_open(&ide, WSAP_DOCK_RIGHT, true);
    wsap_ide_set_dock_open(&ide, WSAP_DOCK_LEFT, false);
    assert(wsap_settings_add_recent_project(&ide.settings, "local project"));
    test_write_string(path, "{\"tab_size\":5,\"left_dock_width\":300,\"right_dock_open\":false}");
    poll_config(&ide);
    assert(ide.settings.tab_size == 5);
    assert(ide.settings.left_dock_width == 400 && !ide.settings.left_dock_open);
    assert(ide.settings.right_dock_width == WSAP_RIGHT_DOCK_DEFAULT_WIDTH + 40);
    assert(ide.settings.right_dock_open);
    assert(ide.settings.recent_project_count == 1);
    assert(!strcmp(ide.settings.recent_projects[0], "local project"));

    /* Adding an explicit default and removing an existing key both reset
     * an override. A malformed intermediate write must not change the baseline. */
    test_write_string(path, "{");
    poll_config(&ide);
    test_write_string(path, "{\"left_dock_open\":true,\"right_dock_width\":300,"
                            "\"recent_projects\":[\"configured project\"]}");
    poll_config(&ide);
    assert(ide.settings.left_dock_width == WSAP_LEFT_DOCK_DEFAULT_WIDTH && ide.settings.left_dock_open);
    assert(ide.settings.right_dock_width == 300 && !ide.settings.right_dock_open);
    assert(ide.settings.recent_project_count == 1);
    assert(!strcmp(ide.settings.recent_projects[0], "configured project"));
    assert(wsap_ide_save_settings(&ide));
    wsap_ide_resize_dock(&ide, WSAP_DOCK_RIGHT, 80, false);
    test_write_string(path, "{\"right_dock_width\":300, \"tab_size\":9}");
    poll_config(&ide);
    assert(ide.settings.tab_size == 9 && ide.settings.right_dock_width == 380);
    assert(!ide.settings.recent_project_count);
    wsap_ide_destroy(&ide);
}

static bool has_label(wui_tk_widget *widget, const char *label)
{
    if (!widget) return false;
    wui_tk_str text = wui_tk_widget_text(widget);
    if (text.len == strlen(label) && text.data && !memcmp(text.data, label, text.len)) return true;
    for (wui_tk_widget *child = widget->first_child; child; child = child->next_sibling)
        if (has_label(child, label)) return true;
    return false;
}

static void test_session_preferences(const char *root)
{
    char a[PATH_MAX], b[PATH_MAX];
    test_path_join(a, sizeof(a), root, "folder-a");
    test_path_join(b, sizeof(b), root, "folder-b");
    test_mkdir_p(a);
    test_mkdir_p(b);
    char *path = wsap_settings_config_path();
    assert(path);
    test_write_string(path, "{\"left_dock_width\":330,\"right_dock_width\":450,\"tab_size\":5}");
    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    wsap_ide_build_ui(&ide);
    wsap_ide_open_folder(&ide, b);
    wsap_ide_open_folder(&ide, a);
    wsap_ide_close_all_folders(&ide);
    wsap_ide_focus_dock_panel(&ide, WSAP_PANEL_ROOTS);
    assert(has_label(ide.panes_host, a) && has_label(ide.dock_left, a));
    assert(has_label(ide.panes_host, b) && has_label(ide.dock_left, b));
    wsap_modals_open(&ide, WSAP_MODAL_RECENT_PROJECTS);
    assert(ide.picker_count == 2 && !strcmp(ide.picker_items[0].payload, a));
    ide.headless = false;
    wsap_modals_remove_selected(&ide);
    wsap_modals_close(&ide);
    assert(ide.session_dirty);
    assert(!has_label(ide.panes_host, a) && !has_label(ide.dock_left, a));
    assert(has_label(ide.panes_host, b) && has_label(ide.dock_left, b));
    wsap_ide_resize_dock(&ide, WSAP_DOCK_LEFT, 40, false);
    wsap_ide_resize_dock(&ide, WSAP_DOCK_RIGHT, -30, false);
    wsap_ide_set_dock_open(&ide, WSAP_DOCK_LEFT, false);
    ide.settings.tab_size = 11;
    assert(wsap_ide_save_session(&ide));
    wsap_ide_destroy(&ide);
    assert(wsap_ide_init(&ide, true));
    wsap_ide_build_ui(&ide);
    (void)wsap_ide_restore_session(&ide);
    assert(ide.settings.tab_size == 5 && ide.settings.recent_project_count == 1);
    assert(!strcmp(ide.settings.recent_projects[0], b) && has_label(ide.panes_host, b));
    assert(ide.settings.left_dock_width == 370 && ide.settings.right_dock_width == 420);
    assert(!ide.settings.left_dock_open && ide.dock_active_panel[WSAP_DOCK_LEFT] == WSAP_PANEL_ROOTS);
    wsap_ide_destroy(&ide);

    /* Preferences edited while the app was closed take precedence over the
     * corresponding values in the older session. */
    test_write_string(path, "{\"left_dock_width\":360,\"right_dock_width\":450,"
                            "\"left_dock_open\":true,\"left_dock_panel\":\"project\","
                            "\"recent_projects\":[]}");
    assert(wsap_ide_init(&ide, true));
    wsap_ide_build_ui(&ide);
    (void)wsap_ide_restore_session(&ide);
    assert(ide.settings.left_dock_width == 360 && ide.settings.right_dock_width == 420);
    assert(ide.settings.left_dock_open && ide.dock_active_panel[WSAP_DOCK_LEFT] == WSAP_PANEL_FILES);
    assert(!ide.settings.recent_project_count && !has_label(ide.panes_host, b));
    wsap_ide_destroy(&ide);
    free(path);
}

int main(void)
{
    char root[PATH_MAX];
    test_temp_dir_create(root, sizeof(root), "settings");
    test_env_isolate(root);
    test_editor_commands();
    test_settings_shortcuts();
    test_settings_split_focus();
    test_settings_save();
    test_keymap_save();
    test_external_config();
    test_profiles();
    test_profile_identity(root);
    test_profile_theme(root);
    test_selected_profile(root);
    test_live_preferences();
    test_keymap_filter_target();
    test_layout_reload();
    test_session_preferences(root);
    test_temp_dir_remove(root);
    return 0;
}
