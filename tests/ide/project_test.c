#define _POSIX_C_SOURCE 200809L

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "ide/config_file.h"
#include "ide/project.h"
#include "ide/settings.h"
#include "../test_support.h"
#include <yyjson.h>

static bool exists(const char *path)
{
    struct stat st;
    return lstat(path, &st) == 0;
}

static void test_font_units(const char *root)
{
    wsap_settings s;
    wsap_settings_init_defaults(&s);
    char path[PATH_MAX];
    test_path_join(path, sizeof(path), root, "font-units.json");
    test_write_string(path, "{\"ui_font_size\":\"10 pt\",\"buffer_font_size\":\"10.25px\","
                            "\"terminal_font_size\":\"10,5 PT\","
                            "\"profiles\":[{\"name\":\"Reading\",\"buffer_font_size\":\"12pt\"}]}");
    assert(wsap_settings_load_file(&s, path));
    assert(s.ui_font_size == 40.0f / 3.0f);
    assert(s.buffer_font_size == 10.25f && s.terminal_font_size == 14);
    assert(s.ui_font_unit == WSAP_FONT_PT && s.buffer_font_unit == WSAP_FONT_PX &&
           s.terminal_font_unit == WSAP_FONT_PT);
    assert(s.profile_count == 1 && s.profiles[0].buffer_font_size == 16);
    assert(s.profiles[0].ui_font_unit == WSAP_FONT_PT && s.profiles[0].buffer_font_unit == WSAP_FONT_PT);
    for (int i = 0; i < 3; ++i) {
        wsap_settings_zoom_ui(&s, 1);
        assert(s.ui_font_size == 44.0f / 3.0f);
        wsap_settings_zoom_ui(&s, -1);
        assert(s.ui_font_size == 40.0f / 3.0f);
    }
    wsap_settings_zoom_ui(&s, -1);
    wsap_settings_zoom_buffer(&s, 1);
    wsap_settings_zoom_terminal(&s, 3);
    assert(s.ui_font_size == 12 && s.buffer_font_size == 11.25f && s.terminal_font_size == 18);
    assert(wsap_settings_save_file(&s, path));
    wsap_settings_clear(&s);
    wsap_settings_init_defaults(&s);
    assert(wsap_settings_load_file(&s, path));
    assert(s.ui_font_size == 12 && s.buffer_font_size == 11.25f && s.terminal_font_size == 18);
    assert(s.ui_font_unit == WSAP_FONT_PT && s.buffer_font_unit == WSAP_FONT_PX &&
           s.terminal_font_unit == WSAP_FONT_PT);
    assert(wsap_settings_cycle_profile(&s));
    assert(s.ui_font_size == 40.0f / 3.0f && s.buffer_font_size == 16);
    wsap_settings_zoom_buffer(&s, 3);
    assert(s.buffer_font_size == 20);
    test_write_string(path, "{\"ui_font_size\":10,\"buffer_font_size\":\"9 pt\"}");
    assert(wsap_settings_load_file(&s, path));
    assert(s.ui_font_size == 10 && s.buffer_font_size == 12 && s.terminal_font_size == 12);
    wsap_settings_zoom_ui(&s, 1);
    wsap_settings_zoom_terminal(&s, 3);
    assert(s.ui_font_size == 11 && s.terminal_font_size == 16);
    test_write_string(path, "{\"ui_font_size\":\"28pt\",\"buffer_font_size\":\"10em\","
                            "\"terminal_font_size\":\"10pt\\u0000px\"}");
    assert(wsap_settings_load_file(&s, path));
    assert(s.ui_font_size == 11 && s.buffer_font_size == 12 && s.terminal_font_size == 16);
    assert(s.ui_font_unit == WSAP_FONT_PX && s.buffer_font_unit == WSAP_FONT_PT);
    wsap_settings_zoom_buffer(&s, 0);
    assert(s.buffer_font_size == WSAP_DEFAULT_BUFFER_FONT_SIZE && s.buffer_font_unit == WSAP_FONT_PT);

    /* The rounded text in a picker can have fewer digits than a snapped size. */
    s.buffer_font_size = 18 / 1.75f;
    for (int i = 0; i < 3; ++i) {
        assert(wsap_settings_save_file(&s, path));
        s.buffer_font_size = 8;
        assert(wsap_settings_load_file(&s, path));
        assert(s.buffer_font_size == 18 / 1.75f && s.buffer_font_unit == WSAP_FONT_PT);
    }
    wsap_settings_clear(&s);
}

static void test_settings_roundtrip(const char *root)
{
    wsap_settings s;
    wsap_settings_init_defaults(&s);
    assert(s.dark_mode);
    assert(s.vsync);
    s.vsync = false;
    assert(!s.zed_shortcuts && !s.vim_mode);
    s.zed_shortcuts = true;
    assert(s.vim_style == WSAP_VIM_STYLE_MODERN);
    s.vim_style = WSAP_VIM_STYLE_TRADITIONAL;
    assert(s.tab_size == 4u);
    assert(s.ui_font_size == 16 && s.buffer_font_size == 15 && s.terminal_font_size == 14);
    wsap_settings_zoom_ui(&s, -2);
    assert(s.ui_font_size == 14 && s.buffer_font_size == 15);
    wsap_settings_zoom_ui(&s, 0);
    assert(s.ui_font_size == 16);
    wsap_settings_zoom_buffer(&s, 2.0f);
    assert(s.buffer_font_size == 17.0f);
    wsap_settings_zoom_buffer(&s, 0.0f);
    assert(s.buffer_font_size == 15.0f && s.terminal_font_size == 14.0f);
    wsap_settings_zoom_terminal(&s, 100.0f);
    assert(s.terminal_font_size == 48 && s.buffer_font_size == 15);
    wsap_settings_zoom_terminal(&s, 0);
    wsap_settings_zoom_terminal(&s, 3);
    free(s.terminal_font_family);
    s.terminal_font_family = strdup("Terminal Mono");
    free(s.buffer_font_family);
    s.buffer_font_family = strdup("Buffer Mono");
    free(s.ui_font_family);
    s.ui_font_family = strdup("My Sans");
    wsap_settings_toggle_mode(&s);
    assert(!s.dark_mode);
    assert(wsap_settings_add_recent_project(&s, "/work/a"));
    assert(wsap_settings_add_recent_project(&s, "/work/b"));
    assert(wsap_settings_add_recent_project(&s, "/work/a"));
    assert(s.recent_project_count == 2u && strcmp(s.recent_projects[0], "/work/a") == 0);
    assert(wsap_settings_add_trusted_path(&s, "/work/a"));
    assert(wsap_settings_is_path_trusted(&s, "/work/a/sub"));
    assert(!wsap_settings_is_path_trusted(&s, "/work/ab"));

    assert(s.font_hinting == WSAP_FONT_HINTING_AUTO);
    s.font_hinting = WSAP_FONT_HINTING_SLIGHT;
    assert(s.font_antialiasing == WSAP_FONT_ANTIALIASING_AUTO);
    s.font_antialiasing = WSAP_FONT_ANTIALIASING_VBGR;
    assert(s.show_whitespaces == WSAP_SHOW_WHITESPACES_SELECTION);
    assert(s.indent_guides.enabled && s.indent_guides.line_width == 1u);
    s.show_whitespaces = WSAP_SHOW_WHITESPACES_TRAILING;
    s.indent_guides = (wsap_indent_guides){
        .line_width = 3u, .active_line_width = 10u, .coloring = WSAP_GUIDE_COLORING_FIXED,
        .background_coloring = WSAP_GUIDE_COLORING_INDENT_AWARE,
    };

    char expected_cfg[PATH_MAX];
    test_path_join(expected_cfg, sizeof(expected_cfg), root,
                   "config/wsap_editor/settings.json");
    char *cfg = wsap_settings_config_path();
    assert(cfg && strstr(cfg, expected_cfg) != NULL);
    assert(wsap_settings_save(&s));
    char sibling[PATH_MAX];
    test_path_join(sibling, sizeof(sibling), root, "config/wsap_editor/settings.json.tmp");
    test_write_string(sibling, "untouched");
    assert(wsap_settings_save(&s));
    FILE *tmp = fopen(sibling, "rb");
    char contents[16] = {0};
    assert(tmp && fread(contents, 1, sizeof(contents), tmp) == 9);
    assert(!strcmp(contents, "untouched"));
    assert(fclose(tmp) == 0);

    char alias[PATH_MAX];
    test_path_join(alias, sizeof(alias), root, "settings-link.json");
#ifndef _WIN32
    assert(chmod(cfg, 0640) == 0);
#endif
    assert(symlink("config/wsap_editor/settings.json", alias) == 0);
    s.tab_size = 6;
    assert(wsap_settings_save_file(&s, alias));
    struct stat st;
    assert(lstat(alias, &st) == 0 && S_ISLNK(st.st_mode));
#ifdef _WIN32
    assert(stat(cfg, &st) == 0 && (st.st_mode & _S_IWRITE));
#else
    assert(stat(cfg, &st) == 0 && (st.st_mode & 0777) == 0640);
#endif
    assert(unlink(alias) == 0);
    assert(symlink("missing.json", alias) == 0);
    assert(!wsap_settings_save_file(&s, alias));
    assert(lstat(alias, &st) == 0 && S_ISLNK(st.st_mode));
    assert(unlink(alias) == 0);
    assert(link(cfg, alias) == 0);
    s.tab_size = 7;
    assert(wsap_settings_save_file(&s, alias));
    assert(stat(alias, &st) == 0 && st.st_nlink == 2);
    assert(unlink(alias) == 0);

    wsap_settings s2;
    wsap_settings_init_defaults(&s2);
    assert(wsap_settings_load(&s2));
    assert(s2.tab_size == 7);
    assert(!s2.dark_mode && !strcmp(s2.theme_name, "One Light"));
    assert(!s2.vsync);
    assert(s2.zed_shortcuts && !s2.vim_mode && s2.vim_style == WSAP_VIM_STYLE_TRADITIONAL);
    assert(!strcmp(s2.ui_font_family, "My Sans"));
    assert(!strcmp(s2.buffer_font_family, "Buffer Mono"));
    assert(!strcmp(s2.terminal_font_family, "Terminal Mono"));
    assert(s2.terminal_font_size == 17 && s2.buffer_font_size == 15 && s2.ui_font_size == 16);
    assert(s2.recent_project_count == 2u);
    assert(wsap_settings_remove_recent_project(&s2, s2.recent_projects[0]));
    assert(s2.recent_project_count == 1 && !strcmp(s2.recent_projects[0], "/work/b"));
    assert(wsap_settings_is_path_trusted(&s2, "/work/a"));
    assert(s2.font_hinting == WSAP_FONT_HINTING_SLIGHT);
    assert(s2.font_antialiasing == WSAP_FONT_ANTIALIASING_VBGR);
    assert(s2.show_whitespaces == WSAP_SHOW_WHITESPACES_TRAILING);
    assert(!s2.indent_guides.enabled && s2.indent_guides.line_width == 3u);
    assert(s2.indent_guides.active_line_width == 10u);
    assert(s2.indent_guides.coloring == WSAP_GUIDE_COLORING_FIXED);
    assert(s2.indent_guides.background_coloring == WSAP_GUIDE_COLORING_INDENT_AWARE);

    /* Values that are out of range or unknown leave a usable setting. */
    char odd[PATH_MAX];
    test_path_join(odd, sizeof(odd), root, "odd.json");
    test_write_string(odd, "{\"ui_font_size\":14,\"buffer_font_size\":14,\"terminal_font_size\":17}");
    assert(wsap_settings_load_file(&s2, odd));
    assert(s2.ui_font_size == 14 && s2.buffer_font_size == 14 && s2.terminal_font_size == 17);
    test_write_string(odd, "{ \"buffer_font_size\": 18 }");
    assert(wsap_settings_load_file(&s2, odd));
    assert(s2.terminal_font_size == 18);
    wsap_settings_zoom_buffer(&s2, 1);
    assert(s2.buffer_font_size == 19 && s2.terminal_font_size == 18);
    test_write_string(odd, "{ \"show_whitespaces\": \"some\", \"font_hinting\": 3, \"font_antialiasing\": \"lcd\", \"indent_guides\": {"
                           "\"enabled\": true, \"line_width\": 99, \"active_line_width\": 0,"
                           "\"coloring\": 7, \"background_coloring\": \"fixed\" } }");
    assert(wsap_settings_load_file(&s2, odd));
    assert(s2.show_whitespaces == WSAP_SHOW_WHITESPACES_TRAILING);
    assert(s2.font_hinting == WSAP_FONT_HINTING_SLIGHT);
    assert(s2.font_antialiasing == WSAP_FONT_ANTIALIASING_VBGR);
    assert(s2.indent_guides.enabled && s2.indent_guides.line_width == 10u);
    assert(s2.indent_guides.active_line_width == 1u);
    assert(s2.indent_guides.coloring == WSAP_GUIDE_COLORING_FIXED);
    assert(s2.indent_guides.background_coloring == WSAP_GUIDE_COLORING_INDENT_AWARE);

    /* Huge float/64-bit integer JSON fields must clamp cleanly without overflow or truncation. */
    test_write_string(odd, "{ \"bottom_dock_height\": 1e30, \"indent_guides\": { \"line_width\": 4294967296 } }");
    assert(wsap_settings_load_file(&s2, odd));
    assert(s2.bottom_dock_height <= 16384.0f && s2.bottom_dock_height >= 80.0f);
    assert(s2.indent_guides.line_width == 10u);

    wsap_settings_clear(&s);
    wsap_settings_clear(&s2);
    free(cfg);
}

static void test_project_tree_and_ops(const char *root)
{
    char root_dir[PATH_MAX];
    char root2_dir[PATH_MAX];
    char path[PATH_MAX];
    test_path_join(root_dir, sizeof(root_dir), root, "ws");
    test_path_join(root2_dir, sizeof(root2_dir), root, "ws2");
    test_path_join(path, sizeof(path), root_dir, "sub");
    test_mkdir_p(path);
    test_path_join(path, sizeof(path), root_dir, ".git");
    test_mkdir_p(path);
    test_mkdir_p(root2_dir);

    test_path_join(path, sizeof(path), root_dir, ".gitignore");
    test_write_string(path, "*.tmp\n");

    wsap_project *p = wsap_project_create();
    assert(p != NULL);
    assert(wsap_project_add_root(p, root_dir));
    assert(wsap_project_add_root(p, root2_dir));
    assert(wsap_project_root_count(p) == 2u);

    assert(!strcmp(wsap_project_relative_path(p, root2_dir, NULL), "."));
    assert(!wsap_project_relative_path(p, root, NULL));
    test_path_join(path, sizeof(path), root2_dir, "nested/file");
    assert(!strcmp(wsap_project_relative_path(p, path, NULL), "nested/file"));
    char child[PATH_MAX];
    test_path_join(child, sizeof(child), root_dir, "sub");
    assert(wsap_project_add_root(p, child));
    test_path_join(path, sizeof(path), child, "test");
    assert(!strcmp(wsap_project_relative_path(p, path, NULL), "test"));
    assert(wsap_project_remove_root(p, 2));
    assert(!strcmp(wsap_project_relative_path(p, path, NULL), "sub/test"));

    char f1[PATH_MAX];
    char f2[PATH_MAX];
    char f_ign[PATH_MAX];
    char f_ren[PATH_MAX];
    char sub_dir[PATH_MAX];
    char missing[PATH_MAX];
    test_path_join(f1, sizeof(f1), root_dir, "alpha.txt");
    test_path_join(f2, sizeof(f2), root_dir, "beta.txt");
    test_path_join(f_ign, sizeof(f_ign), root_dir, "skip.tmp");
    test_path_join(f_ren, sizeof(f_ren), root_dir, "alpha_renamed.txt");
    test_path_join(sub_dir, sizeof(sub_dir), root_dir, "sub");
    test_path_join(missing, sizeof(missing), root_dir, "does_not_exist");
    assert(wsap_project_new_file(p, f1));
    assert(wsap_project_new_file(p, f2));
    assert(wsap_project_new_file(p, f_ign));
    assert(exists(f1) && exists(f2));

    assert(wsap_project_expand_all(p));
    ptrdiff_t idx1 = wsap_project_find_entry(p, f1);
    ptrdiff_t idx2 = wsap_project_find_entry(p, f2);
    assert(idx1 >= 0 && idx2 >= 0);
    assert(wsap_project_toggle_mark(p, (size_t)idx1));
    assert(wsap_project_toggle_mark(p, (size_t)idx2));
    const char *cp1 = NULL;
    const char *cp2 = NULL;
    assert(wsap_project_get_compare_pair(p, &cp1, &cp2));
    assert(strcmp(cp1, f1) == 0 && strcmp(cp2, f2) == 0);

    assert(wsap_project_rename(p, f1, f_ren));
    assert(!exists(f1) && exists(f_ren));
    assert(wsap_project_can_undo(p));
    assert(wsap_project_undo(p));
    assert(exists(f1) && !exists(f_ren));
    assert(wsap_project_redo(p));
    assert(!exists(f1) && exists(f_ren));

    char *dup = NULL;
    assert(wsap_project_duplicate(p, f_ren, &dup));
    assert(dup && exists(dup));
    assert(wsap_project_undo(p));
    assert(!exists(dup));
    assert(wsap_project_redo(p));
    assert(exists(dup));

    assert(wsap_project_clipboard_cut(p, dup));
    char *moved = NULL;
    assert(wsap_project_clipboard_paste(p, sub_dir, &moved));
    assert(moved && exists(moved) && !exists(dup));
    assert(wsap_project_undo(p));
    assert(exists(dup) && !exists(moved));
    free(moved);

    /* Pasting a directory into itself or a descendant must fail instead of recursing infinitely. */
    char sub_child[PATH_MAX];
    test_path_join(sub_child, sizeof(sub_child), sub_dir, "nested");
    test_mkdir_p(sub_child);
    assert(wsap_project_clipboard_copy(p, sub_dir));
    char *self_out = NULL;
    assert(!wsap_project_clipboard_paste(p, sub_dir, &self_out));
    assert(self_out == NULL);
    assert(!wsap_project_clipboard_paste(p, sub_child, &self_out));
    assert(self_out == NULL);

    assert(wsap_project_trash(p, dup));
    assert(!exists(dup));
    free(dup);

    char **files = NULL;
    size_t fcount = 0u;
    assert(wsap_project_list_files(p, false, 0u, &files, &fcount));
    bool saw_ign = false;
    for (size_t i = 0u; i < fcount; i++) {
        if (strstr(files[i], "skip.tmp")) {
            saw_ign = true;
        }
    }
    assert(!saw_ign);
    wsap_project_free_file_list(files, fcount);

    assert(wsap_project_delete_permanent(p, f_ign));
    assert(!exists(f_ign));

    assert(wsap_project_collapse_all(p));
    assert(wsap_project_entry_count(p) == 2u);
    assert(wsap_project_remove_root(p, 1u));
    assert(wsap_project_root_count(p) == 1u);
    assert(!wsap_project_open_with_system(missing));
    assert(!wsap_project_open_url(NULL) && !wsap_project_open_url("mailto:a"));
    assert(!wsap_project_open_url("-a Calculator") && !wsap_project_open_url("javascript:1"));
    assert(!wsap_project_reveal_in_file_manager(missing));

    wsap_project_destroy(p);
}

static void test_removed_root(const char *root)
{
    char outer[PATH_MAX], inner[PATH_MAX], second[PATH_MAX];
    char standalone[PATH_MAX], a[PATH_MAX], b[PATH_MAX], c[PATH_MAX];
    test_path_join(outer, sizeof(outer), root, "outer");
    test_path_join(inner, sizeof(inner), outer, "inner");
    test_path_join(second, sizeof(second), root, "outer-other");
    test_mkdir_p(inner);
    test_mkdir_p(second);
    test_path_join(standalone, sizeof(standalone), root, "standalone");
    test_path_join(a, sizeof(a), outer, "a");
    test_path_join(b, sizeof(b), inner, "b");
    test_path_join(c, sizeof(c), second, "c");
    wsap_project *p = wsap_project_create();
    assert(p && !wsap_project_root_for_path(p, standalone));
    assert(wsap_project_new_file(p, standalone));
    assert(wsap_project_undo(p) && wsap_project_redo(p));
    assert(wsap_project_add_root(p, outer));
    assert(!wsap_project_root_for_path(p, second));
    assert(wsap_project_add_root(p, inner) && wsap_project_add_root(p, second));
    assert(!strcmp(wsap_project_root_for_path(p, inner), inner));
    assert(!strcmp(wsap_project_root_for_path(p, b), inner));
    assert(wsap_project_new_file(p, a) && wsap_project_new_file(p, b));
    assert(wsap_project_new_file(p, c) && wsap_project_undo(p));
    assert(wsap_project_toggle_mark(p, (size_t)wsap_project_find_entry(p, a)));
    assert(wsap_project_toggle_mark(p, (size_t)wsap_project_find_entry(p, b)));
    size_t copies = 0;
    for (size_t i = 0; i < wsap_project_entry_count(p); ++i) {
        const wsap_project_entry *entry = wsap_project_entry_get(p, i);
        if (!strcmp(entry->path, b)) {
            assert(entry->is_marked);
            ++copies;
        }
    }
    assert(copies == 2 && wsap_project_get_compare_pair(p, NULL, NULL));
    assert(wsap_project_clipboard_cut(p, a));
    assert(wsap_project_remove_root(p, 0));
    assert(!wsap_project_get_compare_pair(p, NULL, NULL));
    assert(!wsap_project_clipboard_paste(p, second, NULL));
    assert(wsap_project_undo(p) && !exists(b) && exists(a));
    assert(wsap_project_undo(p) && !exists(standalone) && exists(a));
    assert(wsap_project_redo(p) && wsap_project_redo(p) && exists(b));
    assert(wsap_project_can_redo(p) && wsap_project_remove_root(p, 1));
    assert(!wsap_project_can_redo(p) && !exists(c));
    assert(wsap_project_remove_root(p, 0) && wsap_project_undo(p));
    assert(exists(a) && exists(b) && !exists(standalone));
    wsap_project_destroy(p);
}

static void test_changed_history_targets(const char *root)
{
    wsap_project *p = wsap_project_create();
    char file[PATH_MAX], moved[PATH_MAX], spare[PATH_MAX], folder[PATH_MAX], child[PATH_MAX];
    test_path_join(file, sizeof(file), root, "created.txt");
    test_path_join(moved, sizeof(moved), root, "moved.txt");
    test_path_join(spare, sizeof(spare), root, "original.txt");
    test_path_join(folder, sizeof(folder), root, "created");
    test_path_join(child, sizeof(child), folder, "new-child.txt");
    assert(p && wsap_project_add_root(p, root));

    assert(wsap_project_new_file(p, file));
    assert(wsap_project_rename(p, file, moved));
    assert(wsap_project_undo(p) && wsap_project_undo(p));
    assert(!exists(file) && !exists(moved));
    assert(wsap_project_redo(p) && wsap_project_redo(p));
    assert(exists(moved));
    test_write_string(moved, "changed after rename");
    assert(wsap_project_undo(p));
    assert(exists(file) && !exists(moved));
    assert(!wsap_project_undo(p) && exists(file));

    assert(rename(file, spare) == 0);
    test_write_string(file, "replacement");
    assert(!wsap_project_redo(p) && exists(file) && !exists(moved));
    assert(unlink(file) == 0 && rename(spare, file) == 0);
    assert(wsap_project_redo(p));
    assert(rename(moved, spare) == 0);
    test_write_string(moved, "replacement");
    assert(!wsap_project_undo(p) && exists(moved) && !exists(file));

    assert(wsap_project_new_dir(p, folder));
    test_write_string(child, "preserve this");
    assert(!wsap_project_undo(p) && exists(child));
    assert(unlink(child) == 0 && wsap_project_undo(p) && !exists(folder));
    assert(wsap_project_redo(p));
    assert(wsap_project_clipboard_cut(p, moved));
    assert(rename(moved, file) == 0);
    test_write_string(moved, "replacement");
    assert(!wsap_project_clipboard_paste(p, folder, NULL) && exists(moved));
    wsap_project_destroy(p);
}

static void test_removed_entries(const char *root)
{
    char target[PATH_MAX], link[PATH_MAX], entry[PATH_MAX], info[PATH_MAX], path[PATH_MAX];
    test_path_join(target, sizeof(target), root, "target");
    test_path_join(link, sizeof(link), root, "link");
    test_path_join(info, sizeof(info), root, "data/Trash/info");
    test_mkdir_p(info);
    test_path_join(path, sizeof(path), info, "link.trashinfo");
    test_write_string(path, "earlier");
    test_path_join(entry, sizeof(entry), root, "data/Trash/files/link.2");
    wsap_project *p = wsap_project_create();
    assert(p && wsap_project_new_file(p, target));
    assert(symlink(target, link) == 0 && wsap_project_trash(p, link));
    /* Explorer owns the layout of the Windows Recycle Bin. */
#ifndef _WIN32
    struct stat st;
    assert(lstat(entry, &st) == 0 && S_ISLNK(st.st_mode));
    assert(stat(path, &st) == 0 && st.st_size == 7);
#endif
    assert(exists(target) && !exists(link));
    assert(symlink("missing", link) == 0 && wsap_project_trash(p, link));
    assert(!exists(link));
    assert(symlink(target, link) == 0 && wsap_project_delete_permanent(p, link));
    assert(exists(target) && !exists(link));
    assert(wsap_project_trash(p, target));
    assert(!wsap_project_can_undo(p));
    wsap_project_destroy(p);
}

static void test_changed_copies(const char *root)
{
    wsap_project *p = wsap_project_create();
    char source[PATH_MAX], folder[PATH_MAX], path[PATH_MAX], added[PATH_MAX], moved[PATH_MAX];
    test_path_join(source, sizeof(source), root, "source");
    test_path_join(folder, sizeof(folder), source, "inner");
    test_mkdir_p(folder);
    test_path_join(path, sizeof(path), folder, "sample.txt");
    test_write_string(path, "original");
    test_path_join(path, sizeof(path), source, "sibling.txt");
    test_write_string(path, "sibling");
    assert(p && wsap_project_add_root(p, root));
    char *copy = NULL;
    test_path_join(path, sizeof(path), folder, "unsupported");
    test_path_join(added, sizeof(added), root, "source copy");
#ifndef _WIN32
    assert(mkfifo(path, 0600) == 0);
    assert(!wsap_project_duplicate(p, source, &copy));
    assert(!copy && !exists(added) && !wsap_project_can_undo(p));
    assert(unlink(path) == 0);
#endif
    assert(wsap_project_duplicate(p, source, &copy));
    assert(!strcmp(copy, added));
    test_path_join(path, sizeof(path), copy, "inner/sample.txt");
    test_path_join(added, sizeof(added), copy, "inner/addition");
    test_path_join(moved, sizeof(moved), copy, "inner/renamed");
    test_write_string(added, "other");
    assert(!wsap_project_undo(p) && exists(added) && exists(path));
    assert(unlink(added) == 0);
    assert(wsap_project_rename(p, path, moved));
    assert(wsap_project_undo(p) && exists(path));
    assert(wsap_project_undo(p) && !exists(copy));
    assert(wsap_project_redo(p) && exists(path));
    assert(wsap_project_redo(p) && exists(moved));
    assert(wsap_project_undo(p));
    test_write_string(path, "changed copy");
    assert(!wsap_project_undo(p) && exists(path));
    test_path_join(path, sizeof(path), copy, "sibling.txt");
    assert(exists(path));
    free(copy);
    wsap_project_destroy(p);
}

struct move_note {
    int calls;
    bool directory;
    bool roots_changed;
};

static void on_move(void *user, const char *old_path, const char *new_path,
                    bool directory, bool roots_changed)
{
    (void)old_path;
    (void)new_path;
    struct move_note *note = user;
    note->calls++;
    note->directory = directory;
    note->roots_changed = roots_changed;
}

static void test_config_and_settings_edges(const char *root)
{
    /* Exact 64-bit integer comparison and embedded-NUL rejection in config_file.c. */
    const char *j1 = "{\"a\":9007199254740992,\"b\":1,\"c\":-1,\"s\":\"ok\\u0000bad\"}";
    const char *j2 = "{\"a\":9007199254740993,\"b\":1.0,\"c\":18446744073709551615,\"d\":2}";
    yyjson_doc *d1 = yyjson_read(j1, strlen(j1), 0);
    yyjson_doc *d2 = yyjson_read(j2, strlen(j2), 0);
    assert(d1 && d2);
    yyjson_val *r1 = yyjson_doc_get_root(d1);
    yyjson_val *r2 = yyjson_doc_get_root(d2);
    assert(wsap_config_key_changed(r1, r2, "a"));
    assert(!wsap_config_key_changed(r1, r2, "b"));
    assert(wsap_config_key_changed(r1, r2, "c"));
    assert(wsap_config_key_changed(r1, r2, "d"));
    assert(wsap_config_key_changed(r1, r2, "s"));
    assert(wsap_config_string(yyjson_obj_get(r1, "s")) == NULL);
    yyjson_doc_free(d1);
    yyjson_doc_free(d2);

    /* Config path helpers. */
    char *p1 = wsap_settings_config_path();
    char *p2 = wsap_settings_session_path();
    char *p3 = wsap_settings_keymap_path();
    char *p4 = wsap_settings_tasks_path();
    assert(p1 && strstr(p1, "settings.json"));
    assert(p2 && strstr(p2, "session.json"));
    assert(p3 && strstr(p3, "keymap.json"));
    assert(p4 && strstr(p4, "tasks.json"));
    free(p1);
    free(p2);
    free(p3);
    free(p4);

    /* Profiles, LSP round-trip, Python overrides, embedded-NUL rejection, and recent cap. */
    char cfg[PATH_MAX];
    test_path_join(cfg, sizeof(cfg), root, "edge-settings.json");
    test_write_string(
        cfg,
        "{\n"
        "  \"show_whitespaces\": \"all\\u0000x\",\n"
        "  \"left_dock_panel\": \"bad\\u0000panel\",\n"
        "  \"profile_name\": \"Focus\",\n"
        "  \"profiles\": [\n"
        "    {\"name\": \"Focus\", \"theme_name\": \"Nord\", \"dark_mode\": false, \"ui_font_size\": 18, \"vim_mode\": true, \"soft_wrap\": true, \"line_numbers\": 2},\n"
        "    {\"name\": \"Reading\", \"buffer_font_size\": 20}\n"
        "  ],\n"
        "  \"tab_size\": 2,\n"
        "  \"lsp\": {\n"
        "    \"python\": {\"binary\": {\"path\": \"/usr/bin/py\", \"arguments\": [\"--stdio\"], \"env\": {\"GOOD\": \"1\", \"BAD=NAME\": \"2\"}}},\n"
        "    \"broken\": 42\n"
        "  },\n"
        "  \"python_venv\": \"/global/venv\",\n"
        "  \"python_environments\": {\n"
        "    \"/proj/a\": \"/proj/a/.venv\",\n"
        "    \"/proj/b\": \"\"\n"
        "  }\n"
        "}\n");
    wsap_settings s;
    wsap_settings_init_defaults(&s);
    assert(wsap_settings_load_file(&s, cfg));
    assert(strcmp(s.theme_name, "Nord") == 0);
    assert(strcmp(s.left_dock_panel, "project") == 0);
    assert(s.show_whitespaces == WSAP_SHOW_WHITESPACES_SELECTION);
    assert(s.profile_count == 2u);
    assert(strcmp(wsap_settings_python_venv(&s, "/proj/a"), "/proj/a/.venv") == 0);
    assert(wsap_settings_python_venv(&s, "/proj/b") == NULL ||
           wsap_settings_python_venv(&s, "/proj/b")[0] == '\0');
    assert(strcmp(wsap_settings_python_venv(&s, "/proj/other"), "/global/venv") == 0);
    /* Setting a project venv to NULL keeps an explicit auto-detect override over global. */
    assert(wsap_settings_set_python_venv(&s, "/proj/a", NULL));
    assert(wsap_settings_python_venv(&s, "/proj/a") == NULL);
    /* Clearing the global venv then removing the project override cleans up the entry. */
    assert(wsap_settings_set_python_venv(&s, NULL, NULL));
    assert(wsap_settings_set_python_venv(&s, "/proj/a", NULL));
    assert(wsap_settings_python_venv(&s, "/proj/a") == NULL);
    assert(!wsap_settings_set_python_venv(NULL, "/x", "/y"));
    assert(!wsap_settings_apply_profile(&s, &(wsap_settings_profile){ .name = "" }));
    assert(wsap_settings_cycle_profile(&s));
    assert(strcmp(s.profile_name, "Reading") == 0);
    assert(wsap_settings_apply_profile(&s, NULL));

    for (int i = 0; i < 25; i++) {
        char proj[64];
        snprintf(proj, sizeof(proj), "/work/p%d", i);
        assert(wsap_settings_add_recent_project(&s, proj));
    }
    assert(s.recent_project_count == 20u);
    assert(strcmp(s.recent_projects[0], "/work/p24") == 0);
    assert(wsap_settings_remove_recent_project(&s, "/work/p24"));
    assert(!wsap_settings_remove_recent_project(&s, "/work/missing"));

    char saved[PATH_MAX];
    test_path_join(saved, sizeof(saved), root, "edge-saved.json");
    assert(wsap_settings_save_file(&s, saved));
    wsap_settings s2;
    wsap_settings_init_defaults(&s2);
    assert(wsap_settings_load_file(&s2, saved));
    assert(s2.profile_count == 2u);
    assert(!wsap_settings_merge_session(&s2, &s));
    wsap_settings_clear(&s2);
    wsap_settings_clear(&s);

    /* Duplicate/reserved profile names, embedded-NUL theme_name, invalid JSON, and array root fail cleanly. */
    char bad[PATH_MAX];
    test_path_join(bad, sizeof(bad), root, "bad-settings.json");
    wsap_settings_init_defaults(&s);
    const char *bad_payloads[] = {
        "[1, 2, 3]",
        "{broken",
        "{\"theme_name\":\"bad\\u0000name\"}",
        "{\"profiles\":[{\"name\":\"Default\"}]}",
        "{\"profiles\":[{\"name\":\"Dup\"},{\"name\":\"Dup\"}]}",
        "{\"profiles\":[\"not-an-object\"]}",
    };
    for (size_t i = 0u; i < sizeof(bad_payloads) / sizeof(bad_payloads[0]); i++) {
        test_write_string(bad, bad_payloads[i]);
        assert(!wsap_settings_load_file(&s, bad));
    }
    wsap_settings_clear(&s);
}

static void test_project_edges(const char *root)
{
    char dir[PATH_MAX], real_dir[PATH_MAX], target_file[PATH_MAX];
    char link_dir[PATH_MAX], moved_link[PATH_MAX], gi[PATH_MAX], keep[PATH_MAX], skip[PATH_MAX];
    test_path_join(dir, sizeof(dir), root, "proj_edges");
    test_path_join(real_dir, sizeof(real_dir), dir, "real_dir");
    test_path_join(target_file, sizeof(target_file), real_dir, "keep.txt");
    test_path_join(link_dir, sizeof(link_dir), dir, "link_dir");
    test_path_join(moved_link, sizeof(moved_link), dir, "moved_link");
    test_path_join(gi, sizeof(gi), dir, ".gitignore");
    test_path_join(keep, sizeof(keep), dir, "keep.log");
    test_path_join(skip, sizeof(skip), dir, "skip.log");
    test_mkdir_p(real_dir);
    test_write_string(target_file, "inside");
    test_write_string(keep, "keep");
    test_write_string(skip, "skip");

    /* Overlong .gitignore line ending in '*' must be discarded rather than ignoring all files. */
    char long_gi[1400];
    memset(long_gi, 'x', 1250u);
    memcpy(long_gi + 1250u, "\n*.log\n!keep.log\n", 18u);
    test_write_string(gi, long_gi);

    wsap_project *p = wsap_project_create();
    assert(p && wsap_project_add_root(p, dir));
    struct move_note note = {0};
    wsap_project_set_move_callback(p, on_move, &note);
    size_t sel = 0;
    wsap_project_track_selection(p, &sel);

#ifndef _WIN32
    assert(symlink(real_dir, link_dir) == 0);
    assert(wsap_project_refresh(p));
    assert(wsap_project_rename(p, link_dir, moved_link));
    assert(note.calls == 1 && !note.directory);
    assert(exists(target_file));
#endif

    char *abs_new = wsap_project_absolute_entry_path(keep);
    assert(abs_new && strstr(abs_new, "keep.log"));
    free(abs_new);
    char *resolved = wsap_project_resolve_path(dir, "sub/file.c");
    assert(resolved && strstr(resolved, "sub/file.c"));
    free(resolved);
    assert(wsap_project_resolve_path(NULL, NULL) == NULL);

    /* Duplicate collision produces "copy" and "copy 2". */
    char *c1 = NULL, *c2 = NULL;
    assert(wsap_project_duplicate(p, keep, &c1));
    assert(wsap_project_duplicate(p, keep, &c2));
    assert(c1 && strstr(c1, "keep copy.log"));
    assert(c2 && strstr(c2, "keep copy 2.log"));
    free(c1);
    free(c2);

    /* Nested .gitignore negation and max_files limit. */
    char **files = NULL;
    size_t fcount = 0;
    assert(wsap_project_list_files(p, false, 0u, &files, &fcount));
    bool saw_keep = false, saw_skip = false;
    for (size_t i = 0; i < fcount; i++) {
        if (strstr(files[i], "keep.log")) saw_keep = true;
        if (strstr(files[i], "skip.log")) saw_skip = true;
    }
    assert(saw_keep && !saw_skip);
    wsap_project_free_file_list(files, fcount);
    assert(wsap_project_list_files(p, true, 1u, &files, &fcount));
    assert(fcount == 1u);
    wsap_project_free_file_list(files, fcount);

    assert(wsap_project_set_expanded(p, 0, true));
    assert(wsap_project_toggle_expanded(p, 0));
    assert(wsap_project_toggle_mark(p, 0));
    wsap_project_clear_marks(p);
    assert(wsap_project_marked_count(p) == 0u);
    wsap_project_track_selection(p, NULL);
    wsap_project_set_move_callback(p, NULL, NULL);
    wsap_project_destroy(p);
}

int main(void)
{
    char root[PATH_MAX];
    test_temp_dir_create(root, sizeof(root), "project");
    test_env_isolate(root);
    test_settings_roundtrip(root);
    test_font_units(root);
    test_config_and_settings_edges(root);
    test_project_tree_and_ops(root);
    test_project_edges(root);
    test_removed_root(root);
    test_changed_history_targets(root);
    test_removed_entries(root);
    test_changed_copies(root);
    test_temp_dir_remove(root);
    printf("project_test: PASS\n");
    return 0;
}
