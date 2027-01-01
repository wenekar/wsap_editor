#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE
#ifdef NDEBUG
#undef NDEBUG
#endif

#include <assert.h>
#include <dirent.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#ifdef _WIN32
#include <process.h>
#endif

#include "editor/document.h"
#include "ui/modals.h"
#include "ui/recovery.h"
#include "ui/workspace.h"
#include "../test_support.h"
#include "../test_tool.h"

static void start(wsap_ide *ide)
{
    assert(wsap_ide_init(ide, false));
    ide->settings.lsp_enabled = false;
    ide->settings.autosave_ms = 0;
    wsap_ide_build_ui(ide);
}

static void check_text(wsap_tab *tab, const char *expected)
{
    assert(tab && tab->kind == WSAP_ITEM_EDITOR && tab->editor);
    size_t size = 0;
    char *text = editor_text_dup(editor_document_text(tab->editor->doc), &size);
    assert(text && size == strlen(expected) && !memcmp(text, expected, size));
    free(text);
}

static void check_disk(const char *path, const char *expected)
{
    size_t size = 0;
    char *text = editor_file_read(path, &size);
    assert(text && size == strlen(expected) && !memcmp(text, expected, size));
    free(text);
}

static void insert(wsap_tab *tab, const char *bytes)
{
    assert(tab && tab->editor);
    wsap_editor_view_insert_text(tab->editor, bytes, strlen(bytes));
    assert(editor_document_modified(tab->editor->doc));
}

static void crash(const char *mode, const char *path)
{
    wsap_ide ide;
    start(&ide);
    if (!strcmp(mode, "large")) {
        wsap_tab *tab = wsap_ide_open_file(&ide, path, 1, 1);
        insert(tab, "n");
        insert(tab, "ew ");
        char *dir = wsap_settings_recovery_dir();
        DIR *entries = opendir(dir);
        assert(entries);
        struct dirent *entry;
        size_t logs = 0;
        while ((entry = readdir(entries))) {
            if (strncmp(entry->d_name, "draft-", 6) || strchr(entry->d_name, '.')) continue;
            char file[PATH_MAX];
            test_path_join(file, sizeof(file), dir, entry->d_name);
            struct editor_file_state state;
            assert(editor_file_state_get(file, &state) && state.size < 1024);
            ++logs;
        }
        closedir(entries);
        free(dir);
        assert(logs == 1);
    } else if (!strcmp(mode, "resume")) {
        assert(wsap_ide_restore_session(&ide));
        wsap_tab *tab = wsap_ide_active_tab(&ide);
        check_text(tab, "new text\n");
        insert(tab, "again ");
    } else if (!strcmp(mode, "untitled")) {
        insert(wsap_ide_open_new_file(&ide), "draft");
    } else {
        wsap_tab *tab = wsap_ide_open_file(&ide, path, 1, 1);
        check_text(tab, "text\n");
        insert(tab, "n");
        insert(tab, "ew ");
        check_text(tab, "new text\n");
        if (!strcmp(mode, "layout")) {
            wsap_cursors_set(&tab->editor->cursors, 1, 4);
            assert(wsap_ide_save_session(&ide));
        }
    }
    /* A real exit releases kernel locks without running the IDE shutdown code. */
    _exit(0);
}

static void run_child(const char *self, const char *root, const char *mode, const char *path)
{
    test_run_tool(root, (const char *const[]){ self, mode, path, NULL });
}

static void discard(wsap_ide *ide)
{
    wsap_ide_request_quit(ide);
    assert(ide->pending_close_tab && wsap_modals_confirm(ide, true));
    assert(ide->quit_requested && !wsap_ide_has_dirty_tabs(ide));
    wsap_ide_destroy(ide);
}

static void check_clean_start(void)
{
    wsap_ide ide;
    start(&ide);
    (void)wsap_ide_restore_session(&ide);
    assert(!wsap_ide_has_dirty_tabs(&ide));
    wsap_ide_destroy(&ide);
}

static void test_restart(const char *self, const char *root, const char *path)
{
    run_child(self, root, "layout", path);
    check_disk(path, "text\n");
    wsap_ide ide;
    start(&ide);
    assert(wsap_ide_restore_session(&ide));
    wsap_tab *tab = wsap_ide_active_tab(&ide);
    check_text(tab, "new text\n");
    assert(ide.active_pane->tab_count == 1);
    assert(!strcmp(editor_document_path(tab->editor->doc), path));
    assert(editor_document_modified(tab->editor->doc));
    const struct wsap_cursor *cursor = wsap_cursors_primary_const(&tab->editor->cursors);
    assert(cursor && cursor->anchor == 1 && cursor->head == 4);
    ide.settings.autosave_ms = 1;
    ide.autosave_last_ms = 1;
    wsap_ide_poll_io(&ide);
    check_disk(path, "text\n");
    assert(wsap_ide_save_tab(&ide, tab, false));
    check_disk(path, "new text\n");
    wsap_ide_destroy(&ide);
    check_clean_start();
}

static void test_without_layout(const char *self, const char *root, const char *path)
{
    run_child(self, root, "edit", path);
    run_child(self, root, "resume", path);
    wsap_ide ide;
    start(&ide);
    assert(wsap_ide_restore_session(&ide));
    wsap_tab *tab = wsap_ide_active_tab(&ide);
    check_text(tab, "new again text\n");
    assert(ide.active_pane->tab_count == 1);
    /* A different running instance must leave this window's journal alone. */
    check_clean_start();
    discard(&ide);
    check_clean_start();
    check_disk(path, "text\n");

    run_child(self, root, "untitled", path);
    start(&ide);
    assert(wsap_ide_restore_session(&ide));
    tab = wsap_ide_active_tab(&ide);
    check_text(tab, "draft");
    assert(!editor_document_path(tab->editor->doc));
    discard(&ide);
    check_clean_start();
}

static void test_encoded(const char *self, const char *root, const char *path)
{
    const size_t chars = 65536;
    char *data = malloc(2 * chars + 2);
    assert(data);
    memcpy(data, "\xff\xfe", 2);
    for (size_t i = 0; i < chars; ++i) memcpy(data + 2 + 2 * i, "a\0", 2);
    test_write_file(path, data, 2 * chars + 2);
    run_child(self, root, "large", path);
    wsap_ide ide;
    start(&ide);
    assert(wsap_ide_restore_session(&ide));
    wsap_tab *tab = wsap_ide_active_tab(&ide);
    assert(tab && tab->editor && editor_document_modified(tab->editor->doc));
    struct editor_encoding_info encoding = editor_document_encoding(tab->editor->doc);
    assert(encoding.encoding == EDITOR_ENCODING_UTF16_LE && encoding.bom);
    assert(wsap_ide_save_tab(&ide, tab, false));
    size_t length;
    char *saved = editor_file_read(path, &length);
    assert(saved && length == 2 * chars + 10);
    assert(!memcmp(saved, "\xff\xfe" "n\0e\0w\0 \0", 10));
    assert(!memcmp(saved + 10, data + 2, 2 * chars));
    free(saved);
    free(data);
    wsap_ide_destroy(&ide);
    check_clean_start();
}

static void test_explicit_target(const char *self, const char *root, const char *path)
{
    char other[PATH_MAX];
    test_path_join(other, sizeof(other), root, "other.txt");
    test_write_string(other, "text\n");
    run_child(self, root, "edit", path);
    run_child(self, root, "edit", other);
    wsap_ide ide;
    start(&ide);
    ide.session_save_disabled = true;
    wsap_tab *tab = wsap_ide_open_file(&ide, path, 1, 1);
    assert(wsap_recovery_restore(&ide, true));
    assert(ide.active_pane->tab_count == 1 && tab == wsap_ide_active_tab(&ide));
    check_text(tab, "new text\n");
    discard(&ide);
    start(&ide);
    assert(wsap_ide_restore_session(&ide));
    tab = wsap_ide_active_tab(&ide);
    assert(ide.active_pane->tab_count == 1 && !strcmp(tab->path, other));
    check_text(tab, "new text\n");
    discard(&ide);
    check_clean_start();
}

static void test_canceled_quit(void)
{
    wsap_ide ide;
    start(&ide);
    wsap_tab *a = wsap_ide_open_new_file(&ide);
    insert(a, "one");
    wsap_tab *b = wsap_ide_open_new_file(&ide);
    insert(b, "two");
    wsap_ide_request_quit(&ide);
    assert(ide.pending_close_tab == a && wsap_modals_confirm(&ide, true));
    assert(ide.pending_close_tab == b);
    wsap_modals_close(&ide);
    assert(!ide.quit_requested);
    assert(editor_document_has_draft(a->editor->doc) && editor_document_has_draft(b->editor->doc));
    wsap_ide_request_quit(&ide);
    assert(ide.pending_close_tab == a && wsap_modals_confirm(&ide, true));
    assert(ide.pending_close_tab == b && wsap_modals_confirm(&ide, true));
    assert(ide.quit_requested);
    wsap_ide_destroy(&ide);
    check_clean_start();
}

static void test_external_change(const char *self, const char *root, const char *path, bool deleted)
{
    test_write_string(path, "text\n");
    run_child(self, root, "edit", path);
    if (deleted) assert(unlink(path) == 0);
    else test_write_string(path, "disk\n");
    wsap_ide ide;
    start(&ide);
    assert(wsap_ide_restore_session(&ide));
    wsap_tab *tab = wsap_ide_active_tab(&ide);
    check_text(tab, "new text\n");
    assert(!editor_document_path(tab->editor->doc));
    assert(strstr(tab->title, "file.txt"));
    discard(&ide);
    if (deleted) assert(access(path, F_OK) != 0);
    else check_disk(path, "disk\n");
    check_clean_start();
}

int main(int argc, char **argv)
{
    if (argc == 3) crash(argv[1], argv[2]);
    char root[PATH_MAX], self[PATH_MAX], path[PATH_MAX];
    assert(realpath(argv[0], self));
    test_temp_dir_create(root, sizeof(root), "recovery");
    test_env_isolate(root);
    assert(!unsetenv("WSAP_NO_SESSION"));
    test_path_join(path, sizeof(path), root, "file.txt");
    test_write_string(path, "text\n");
    test_without_layout(self, root, path);
    test_explicit_target(self, root, path);
    test_canceled_quit();
    test_encoded(self, root, path);
    test_external_change(self, root, path, true);
    test_external_change(self, root, path, false);
    test_write_string(path, "text\n");
    assert(!setenv("WSAP_NO_SESSION", "1", 1));
    run_child(self, root, "edit", path);
    assert(!unsetenv("WSAP_NO_SESSION"));
    check_clean_start();
    test_restart(self, root, path);
    test_temp_dir_remove(root);
    puts("ui_recovery_test: PASS");
    return 0;
}
