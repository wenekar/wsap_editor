#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE
#ifdef NDEBUG
#undef NDEBUG
#endif

#include <assert.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#ifdef WSAP_HAS_LIBGIT2
#include <git2.h>
#endif

#include <wui_tk/font.h>
#include "editor/document.h"
#include "editor/largefile.h"
#include "editor/syntax.h"
#include "ui/dispatch.h"
#include "ui/dnd.h"
#include "ui/git/blame.h"
#include "ui/modals.h"
#include "ui/workspace.h"
#include "../test_support.h"
#include "../test_frame.h"

static void set_modal_query(wsap_ide *ide, const char *text)
{
    if (ide->modal_input) wui_tk_input_set_text(ide->modal_input, text);
    size_t cap = sizeof(ide->modal_query);
    size_t len = strlen(text);
    if (len >= cap) len = cap - 1u;
    memcpy(ide->modal_query, text, len);
    ide->modal_query[len] = '\0';
}

static char *read_text(const char *path)
{
    FILE *fp = fopen(path, "rb");
    assert(fp != NULL);
    assert(fseek(fp, 0, SEEK_END) == 0);
    long len = ftell(fp);
    assert(len >= 0);
    assert(fseek(fp, 0, SEEK_SET) == 0);
    char *buf = calloc(1u, (size_t)len + 1u);
    assert(buf != NULL);
    if (len > 0) assert(fread(buf, 1u, (size_t)len, fp) == (size_t)len);
    fclose(fp);
    return buf;
}

static void edit_append(wsap_tab *tab, const char *text)
{
    assert(tab && tab->editor && tab->editor->doc);
    const struct editor_text *doc_text = editor_document_text(tab->editor->doc);
    uint64_t len = editor_text_length(doc_text);
    assert(editor_document_insert(tab->editor->doc, len, text, strlen(text)));
}

#ifdef WSAP_HAS_LIBGIT2
static void poll_blame(wsap_ide *ide)
{
    wsap_tab *tab = wsap_ide_active_tab(ide);
    assert(ide->blame_job || wsap_tab_blame_pending(tab));
    assert(wsap_ide_poll_delay_ms(ide, 1) == WSAP_IDE_POLL_MS);
    for (int i = 0; i < 2000 && (ide->blame_job || wsap_tab_blame_pending(tab)); i++) {
        wsap_ide_poll_io(ide);
        nanosleep(&(struct timespec){0, 1000000}, NULL);
    }
    assert(!ide->blame_job && !wsap_tab_blame_pending(tab));
}

static void check_blame(const wsap_editor_view *ev, uint32_t line, const char *summary)
{
    const struct wsap_blame_line *bl = wsap_blame_get(&ev->blame, line);
    if (!summary) assert(!bl);
    else assert(bl && !strcmp(bl->summary, summary) && !strcmp(bl->author, "Test User"));
}

static void test_background_blame(const char *root)
{
    char repo[PATH_MAX], a[PATH_MAX], b[PATH_MAX], large[PATH_MAX];
    test_path_join(repo, sizeof(repo), root, "repo");
    test_path_join(a, sizeof(a), repo, "first.c");
    test_path_join(b, sizeof(b), repo, "second.c");
    test_path_join(large, sizeof(large), repo, "large.txt");
    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    ide.settings.lsp_enabled = false;
    git_repository *native = NULL;
    git_config *config = NULL;
    assert(git_repository_init(&native, repo, 0) == 0);
    assert(git_repository_config(&config, native) == 0);
    assert(git_config_set_string(config, "user.name", "Test User") == 0);
    assert(git_config_set_string(config, "user.email", "test@example.com") == 0);
    git_config_free(config);
    git_repository_free(native);
    assert(wsap_git_open(repo, &ide.git) == WSAP_GIT_OK);
    test_write_string(a, "first\nother line\n");
    test_write_string(b, "second\n");
    FILE *fp = fopen(large, "wb");
    assert(fp);
    for (int i = 0; i < 2000; ++i) fprintf(fp, "original line %d\n", i);
    assert(fclose(fp) == 0);
    assert(wsap_git_stage_all(ide.git) == WSAP_GIT_OK);
    assert(wsap_git_commit(ide.git, "initial", false, NULL) == WSAP_GIT_OK);

    /* A late result for a closed tab must never be applied to another file. */
    assert(wsap_ide_open_file(&ide, a, 0, 0));
    assert(ide.blame_job);
    wsap_tab *tab = wsap_ide_open_file(&ide, b, 0, 0);
    wsap_ide_close_tab(&ide, ide.active_pane, 0, true);
    assert(tab && wsap_ide_active_tab(&ide) == tab);
    poll_blame(&ide);
    assert(tab->blame_cache && tab->editor->blame.count == 1);
    assert(!strcmp(tab->editor->blame.items[0].summary, "initial"));

    /* Saving a worktree edit keeps the same HEAD. A new commit invalidates it. */
    edit_append(tab, "addition\n");
    assert(wsap_ide_save_tab(&ide, tab, true));
    assert(!ide.blame_job && tab->editor->blame.count == 1);
    assert(wsap_git_stage_file(ide.git, "second.c") == WSAP_GIT_OK);
    assert(wsap_git_commit(ide.git, "updated", false, NULL) == WSAP_GIT_OK);
    tab->editor->inline_blame_enabled = false;
    wsap_ide_refresh_git_for_active(&ide);
    assert(!ide.blame_job && !tab->editor->blame.count);
    tab->editor->inline_blame_enabled = true;
    wsap_ide_refresh_git_for_active(&ide);
    /* Move HEAD again before polling the outstanding result. */
    assert(ide.blame_job);
    edit_append(tab, "third\n");
    assert(wsap_ide_save_tab(&ide, tab, true));
    assert(wsap_git_stage_file(ide.git, "second.c") == WSAP_GIT_OK);
    assert(wsap_git_commit(ide.git, "latest", false, NULL) == WSAP_GIT_OK);
    poll_blame(&ide);
    assert(tab->editor->blame.count == 3);
    assert(!strcmp(tab->editor->blame.items[1].summary, "updated"));
    assert(!strcmp(tab->editor->blame.items[2].summary, "latest"));

    /* Editing a line immediately removes its label, hover and click target. */
    wsap_editor_view *ev = tab->editor;
    ev->blame_inline_valid = ev->blame_hover_pending = true;
    ev->blame_popup_active = ev->popup_is_hover = ev->popup_visible = true;
    strcpy(ev->blame_popup_hash, ev->blame.items[1].hash);
    editor_document_break_undo(ev->doc);
    assert(editor_document_replace(ev->doc, 7, 8, "MOD", 3));
    assert(wsap_editor_view_notify_change(ev));
    assert(!ide.blame_job && ev->blame.count == 2);
    assert(!ev->blame_inline_valid && !ev->blame_hover_pending);
    assert(!ev->blame_popup_active && !ev->popup_visible && !ev->blame_popup_hash[0]);
    check_blame(ev, 0, "initial");
    check_blame(ev, 1, NULL);
    check_blame(ev, 2, "latest");

    /* Explicit Blame must honor unsaved edits too, even with inline blame off. */
    wsap_cursors_set(&ev->cursors, 7, 7);
    ev->inline_blame_enabled = false;
    wsap_git_blame bl;
    assert(wsap_ide_blame_current_line(&ide, &bl) == WSAP_GIT_ERR_NOT_FOUND);
    ide.toast_text[0] = '\0';
    assert(wsap_dispatch_action(&ide, WSAP_ACT_GIT_BLAME, NULL));
    assert(!ide.toast_text[0] && !wsap_blame_get(&ev->blame, 1));
    assert(wsap_dispatch_action(&ide, WSAP_ACT_GIT_OPEN_LINE_COMMIT, NULL));
    assert(wsap_ide_active_tab(&ide) == tab && strstr(ide.toast_text, "No commit"));
    ev->inline_blame_enabled = true;

    assert(editor_document_undo(ev->doc, NULL));
    assert(wsap_editor_view_notify_change(ev));
    check_blame(ev, 1, "updated");
    assert(editor_document_redo(ev->doc, NULL));
    assert(wsap_editor_view_notify_change(ev));
    check_blame(ev, 1, NULL);
    assert(editor_document_insert(ev->doc, 0, "new\n", 4));
    assert(wsap_editor_view_notify_change(ev));
    check_blame(ev, 0, NULL);
    check_blame(ev, 1, "initial");
    check_blame(ev, 2, NULL);
    check_blame(ev, 3, "latest");
    wsap_cursors_set(&ev->cursors, 4, 4);
    assert(wsap_dispatch_action(&ide, WSAP_ACT_GIT_BLAME, NULL));
    assert(strstr(ide.toast_text, "initial"));
    ev->on_caret_line_changed(&ide, ev, 2);
    assert(!ide.toast_text[0] && !ide.last_status_msg[0]);
    assert(wsap_dispatch_action(&ide, WSAP_ACT_GIT_BLAME, NULL));
    assert(ide.blame_status_line == 2);
    assert(editor_document_delete(ev->doc, 4, 7));
    assert(wsap_editor_view_notify_change(ev));
    assert(!ide.toast_text[0] && !ide.last_status_msg[0]);
    assert(wsap_ide_save_tab(&ide, tab, true));
    assert(wsap_git_stage_file(ide.git, "second.c") == WSAP_GIT_OK);
    wsap_ide_refresh_git_for_active(&ide);
    assert(!ide.blame_job && ev->blame.count == 1);
    check_blame(ev, 0, NULL);
    check_blame(ev, 1, NULL);
    check_blame(ev, 2, "latest");

    /* Reopen the staged file, then edit it before the worker returns. */
    wsap_ide_close_tab(&ide, ide.active_pane, 0, true);
    tab = wsap_ide_open_file(&ide, b, 0, 0);
    assert(tab && ide.blame_job);
    ev = tab->editor;
    assert(editor_document_insert(ev->doc, 0, "unsaved\n", 8));
    assert(wsap_editor_view_notify_change(ev));
    poll_blame(&ide);
    assert(ev->blame.count == 1);
    check_blame(ev, 2, NULL);
    check_blame(ev, 3, "latest");
    assert(editor_document_delete(ev->doc, 0, editor_text_length(editor_document_text(ev->doc))));
    assert(wsap_editor_view_notify_change(ev));
    assert(!ev->blame.count && !ide.blame_job);

    /* Two edits while a large diff is outstanding can only publish the last revision. */
    tab = wsap_ide_open_file(&ide, large, 0, 0);
    assert(tab);
    ev = tab->editor;
    poll_blame(&ide);
    assert(ev->blame.count == 2000);
    assert(editor_document_insert(ev->doc, 0, "new\n", 4));
    assert(wsap_editor_view_notify_change(ev));
    assert(!ev->blame.count && wsap_tab_blame_pending(tab) && !ide.blame_job);
    assert(editor_document_insert(ev->doc, 4, "!", 1));
    assert(wsap_editor_view_notify_change(ev));
    poll_blame(&ide);
    assert(ev->blame_revision == editor_document_revision(ev->doc));
    assert(ev->blame.count == 1999);
    check_blame(ev, 0, NULL);
    check_blame(ev, 1, NULL);
    check_blame(ev, 2, "initial");
    check_blame(ev, 2000, "initial");
    assert(editor_document_delete(ev->doc, 0, 5));
    wsap_tab_refresh_blame(tab, 500);
    assert(!ev->blame.count && wsap_tab_blame_pending(tab));
    poll_blame(&ide);
    assert(ev->blame.count == 2000);
    /* Closing the workspace must not free a running worker's snapshot. */
    edit_append(tab, "pending");
    assert(wsap_editor_view_notify_change(ev));
    assert(wsap_tab_blame_pending(tab));
    wsap_ide_destroy(&ide);
}
#endif

static int fake_lsp_server(int argc, char **argv)
{
    const char *mode = argc > 2 ? argv[2] : "format";
    char *body = NULL;
    while (read_frame(stdin, &body, NULL)) {
        const char *id_pos = strstr(body, "\"id\":");
        long long id = id_pos ? strtoll(id_pos + 5, NULL, 10) : -1;
        if (strstr(body, "\"method\":\"initialize\"")) {
            char reply[256];
            snprintf(reply, sizeof(reply),
                     "{\"jsonrpc\":\"2.0\",\"id\":%lld,\"result\":{\"capabilities\":{}}}",
                     id);
            write_frame(stdout, reply);
        } else if ((strstr(body, "\"method\":\"textDocument/formatting\"") ||
                    strstr(body, "\"method\":\"textDocument/rangeFormatting\"")) &&
                   strcmp(mode, "silent") != 0) {
            char reply[512];
            snprintf(reply, sizeof(reply),
                     "{\"jsonrpc\":\"2.0\",\"id\":%lld,\"result\":["
                     "{\"range\":{\"start\":{\"line\":0,\"character\":0},"
                     "\"end\":{\"line\":0,\"character\":0}},\"newText\":\"F\"}]}",
                     id);
            write_frame(stdout, reply);
        } else if (strstr(body, "\"method\":\"shutdown\"")) {
            char reply[160];
            snprintf(reply, sizeof(reply),
                     "{\"jsonrpc\":\"2.0\",\"id\":%lld,\"result\":null}", id);
            write_frame(stdout, reply);
        } else if (strstr(body, "\"method\":\"exit\"")) {
            free(body);
            return 0;
        }
        free(body);
        body = NULL;
    }
    return 0;
}

static void on_init_response(const wsap_lsp_response *resp, void *ud)
{
    assert(resp && !resp->has_error);
    assert(resp->kind == WSAP_LSP_REQ_INITIALIZE);
    (*(int *)ud)++;
}

static wsap_lsp_client *start_fake_lsp(const char *self_exe, const char *mode,
                                       const char *root)
{
    wsap_lsp_client *client = NULL;
    const char *args[2] = { "--fake-lsp", mode };
    assert(wsap_lsp_start(self_exe, args, 2u, root, NULL, &client));
    assert(client != NULL);
    int init_calls = 0;
    assert(wsap_lsp_initialize(client, on_init_response, &init_calls) > 0);
    for (int i = 0; i < 400 && init_calls == 0; i++) {
        if (wsap_lsp_poll(client) < 0) break;
        struct timespec ts = { 0, 5000000L };
        nanosleep(&ts, NULL);
    }
    assert(init_calls == 1);
    assert(wsap_lsp_initialized(client));
    return client;
}

static void attach_lsp_slot(wsap_lsp_pool_slot *slot, wsap_lsp_client *client, const char *lang)
{
    assert(slot->primary == NULL);
    slot->primary = client;
    slot->lang = strdup(lang);
    slot->name = strdup("save-test-lsp");
    slot->initialized = true;
}

static void check_versions(wsap_tab *tab, const char *buffer, const char *disk)
{
    struct editor_document *doc = tab->editor->doc;
    char *text = editor_text_dup(editor_document_text(doc), NULL);
    char *bytes = read_text(editor_document_path(doc));
    assert(text && !strcmp(text, buffer));
    assert(!strcmp(bytes, disk));
    free(bytes);
    free(text);
}

#if defined(__APPLE__) || defined(__linux__) || defined(_WIN32)
static void wait_for_watch(wsap_ide *ide, wsap_tab *tab, uint64_t revision)
{
    /* Only a filesystem event may trigger this check, even on slow hosts. */
    for (int i = 0; i < 300; ++i) {
        ide->watch_check_due_ms = UINT64_MAX;
        wsap_ide_poll_io(ide);
        if (editor_document_revision(tab->editor->doc) > revision || tab->disk_conflict)
            return;
        nanosleep(&(struct timespec){0, 10000000}, NULL);
    }
    assert(0 && "missing filesystem event");
}

static void test_large_file_tab(const char *root)
{
    char dir[PATH_MAX], path[PATH_MAX];
    test_path_join(dir, sizeof(dir), root, "size");
    test_mkdir_p(dir);
    test_path_join(path, sizeof(path), dir, "many.c");
    FILE *fp = fopen(path, "wb");
    assert(fp);
    char block[8192];
    memset(block, 'a', sizeof(block));
    for (size_t i = 128; i <= sizeof(block); i += 128) {
        block[i - 2] = '\r';
        block[i - 1] = '\n';
    }
    for (uint64_t i = 0; i < EDITOR_LARGEFILE_THRESHOLD; i += sizeof(block))
        assert(fwrite(block, 1, sizeof(block), fp) == sizeof(block));
    assert(fputc('Z', fp) == 'Z');
    assert(fclose(fp) == 0);

    wsap_ide ide;
    assert(wsap_ide_init(&ide, false));
    ide.settings.lsp_enabled = false;
    ide.settings.soft_wrap = true;
    ide.settings.show_minimap = true;
    wsap_ide_build_ui(&ide);
    wsap_ide_open_folder(&ide, dir);
    uint32_t last = (uint32_t)(EDITOR_LARGEFILE_THRESHOLD / 128);
    wsap_tab *tab = wsap_ide_open_file(&ide, path, last + 1, 1);
    assert(tab && tab->editor);
    wsap_editor_view *view = tab->editor;
    struct editor_document *doc = view->doc;
    const struct editor_text *text = editor_document_text(doc);
    assert(view->read_only && editor_document_read_only(doc));
    assert(!view->soft_wrap && !view->show_minimap);
    assert(!ide.blame_job && wsap_syntax_lang(view->syntax) == WSAP_LANG_PLAIN);
    assert(!editor_text_original(text, NULL));
    assert(editor_text_length(text) == EDITOR_LARGEFILE_THRESHOLD + 1);
    assert(editor_text_line_count(text) == last + 1);
    assert(editor_text_crlf_count(text) == last);
    assert(wsap_cursors_primary_const(&view->cursors)->head == EDITOR_LARGEFILE_THRESHOLD);
    struct editor_line row;
    assert(editor_text_line(text, last, &row) && row.length == 1);
    assert(row.start == EDITOR_LARGEFILE_THRESHOLD && row.end == row.start + 1);
    assert(editor_text_line(text, last - 1, &row) && row.length == 126);
    assert(row.end == EDITOR_LARGEFILE_THRESHOLD);
    uint32_t line;
    uint64_t col;
    assert(editor_text_locate(text, row.end - 1, &line, &col) && line == last - 1 && col == 127);
    wsap_ide_sync_settings(&ide);
    assert(!view->soft_wrap && !view->show_minimap);
    wsap_editor_view_insert_text(view, "Oops", 4);
    assert(!editor_document_insert(doc, 0, "X", 1) && !editor_document_modified(doc));
    assert(!editor_document_save(doc));

    uint64_t rev = editor_document_revision(doc);
    assert(truncate(path, (off_t)EDITOR_LARGEFILE_THRESHOLD) == 0);
    char end;
    assert(editor_text_copy(text, EDITOR_LARGEFILE_THRESHOLD, 1, &end) == 1 && end == 'Z');
    wait_for_watch(&ide, tab, rev);
    assert(!tab->disk_conflict && editor_text_length(text) == EDITOR_LARGEFILE_THRESHOLD);
    assert(!view->read_only && !editor_document_read_only(doc));
    assert(view->soft_wrap && view->show_minimap);
    assert(wsap_syntax_lang(view->syntax) == WSAP_LANG_C);
    assert(editor_text_original(text, NULL));

    rev = editor_document_revision(doc);
    fp = fopen(path, "ab");
    assert(fp && fputc('Y', fp) == 'Y' && fclose(fp) == 0);
    wait_for_watch(&ide, tab, rev);
    assert(view->read_only && !view->soft_wrap && !view->show_minimap);
    assert(editor_text_copy(text, EDITOR_LARGEFILE_THRESHOLD, 1, &end) == 1 && end == 'Y');
    assert(wsap_dispatch_action(&ide, WSAP_ACT_EDITOR_TOGGLE_SOFT_WRAP, NULL));
    assert(ide.settings.soft_wrap && !view->soft_wrap);
    assert(wsap_dispatch_action(&ide, WSAP_ACT_EDITOR_ENABLE_LARGE_FILE_EDITING, NULL));
    assert(ide.modal_kind != WSAP_MODAL_NONE && view->read_only);
    wsap_modals_close(&ide);
    wui_tk_font_session *fonts = NULL;
    assert(wui_tk_font_new_session(&fonts) == WUI_TK_OK);
    wui_tk_surface surface;
    wui_tk_surface_init(&surface, NULL, NULL);
    wui_tk_surface_set_fonts(&surface, fonts);
    assert(wui_tk_surface_set_root(&surface, ide.ui_root));
    wsap_ide_sync_chrome(&ide, 0, 1440, true);
    wui_tk_surface_resize(&surface, (wui_tk_vec2i){1440, 900});
    for (unsigned attempt = 0; attempt < 2; ++attempt) {
        wui_tk_surface_prepare(&surface);
        wui_tk_rect2i bounds = wui_tk_widget_bounds(ide.status_wrap_btn);
        assert(bounds.width && bounds.height);
        wui_tk_ui_event click = wui_tk_ui_event_pointer((wui_tk_pointer_event){
            .kind = WUI_TK_POINTER_PRESS, .button = WUI_TK_POINTER_BUTTON_PRIMARY,
            .pos = {bounds.x + bounds.width / 2, bounds.y + bounds.height / 2},
        }, 1);
        assert(wui_tk_surface_dispatch(&surface, &click));
        click.data.pointer.kind = WUI_TK_POINTER_RELEASE;
        (void)wui_tk_surface_dispatch(&surface, &click);
        assert(ide.modal_kind != WSAP_MODAL_NONE && view->read_only);
        if (!attempt) wsap_modals_close(&ide);
    }
    assert(wsap_modals_confirm(&ide, false));
    assert(!view->read_only && !editor_document_read_only(doc) && !editor_document_modified(doc));
    assert(view->soft_wrap && view->show_minimap && wsap_syntax_lang(view->syntax) == WSAP_LANG_C);
    assert(editor_text_copy(text, EDITOR_LARGEFILE_THRESHOLD, 1, &end) == 1 && end == 'Y');
    assert(editor_document_insert(doc, 0, "X", 1));
    assert(wui_tk_surface_finish(&surface));
    wsap_ide_destroy(&ide);
    wui_tk_font_done_session(fonts);
}

static void test_watch_reload(const char *root)
{
    char dir[PATH_MAX], path[PATH_MAX], temp[PATH_MAX];
    test_path_join(dir, sizeof(dir), root, "watched");
    test_mkdir_p(dir);
    test_path_join(path, sizeof(path), dir, "sample.txt");
    test_path_join(temp, sizeof(temp), dir, "temp.txt");
    test_write_string(path, "original");
    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    ide.settings.lsp_enabled = false;
    wsap_ide_open_folder(&ide, dir);
    wsap_tab *tab = wsap_ide_open_file(&ide, path, 0, 0);
    assert(tab && tab->editor);
    struct editor_document *doc = tab->editor->doc;
    wsap_cursors_set(&tab->editor->cursors, 3, 7);
    tab->editor->scroll_x_px = 17;
    wsap_tab *front = wsap_ide_open_new_file(&ide);
    assert(front);

    uint64_t rev = editor_document_revision(doc);
    test_write_string(path, "updated in place");
    wait_for_watch(&ide, tab, rev);
    check_versions(tab, "updated in place", "updated in place");
    assert(!editor_document_modified(doc) && wsap_ide_active_tab(&ide) == front);
    const struct wsap_cursor *cursor = wsap_cursors_primary_const(&tab->editor->cursors);
    assert(cursor->anchor == 3 && cursor->head == 7 && tab->editor->scroll_x_px == 17);

    rev = editor_document_revision(doc);
    test_write_string(temp, "new");
    assert(rename(temp, path) == 0);
    wait_for_watch(&ide, tab, rev);
    check_versions(tab, "new", "new");
    cursor = wsap_cursors_primary_const(&tab->editor->cursors);
    assert(cursor->head == 3 && cursor->anchor == 3);

    rev = editor_document_revision(doc);
    assert(unlink(path) == 0);
    wait_for_watch(&ide, tab, rev);
    assert(tab->disk_conflict && editor_document_revision(doc) == rev);
    assert(editor_text_length(editor_document_text(doc)) == 3);
    test_write_string(path, "back");
    tab->disk_conflict = false;
    wait_for_watch(&ide, tab, rev);
    check_versions(tab, "back", "back");

    edit_append(tab, " local");
    rev = editor_document_revision(doc);
    test_write_string(path, "agent");
    wait_for_watch(&ide, tab, rev);
    assert(tab->disk_conflict && strstr(ide.toast_text, "preserved"));
    assert(editor_document_revision(doc) == rev && editor_document_modified(doc));
    check_versions(tab, "back local", "agent");
    wsap_ide_destroy(&ide);
}
#endif

static void test_external_save_conflict(const char *root)
{
    char path[PATH_MAX];
    test_path_join(path, sizeof(path), root, "standalone.txt");
    test_write_string(path, "original");
    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    ide.settings.lsp_enabled = false;
    wsap_modals_build_overlays(&ide);
    wsap_tab *tab = wsap_ide_open_file(&ide, path, 0, 0);
    assert(tab && tab->editor);

    /* A standalone tab has no watched project root. */
    test_write_string(path, "external");
    wsap_ide_poll_io(&ide);
    check_versions(tab, "external", "external");
    edit_append(tab, " local");
    test_write_string(path, "agent");

    /* A manual save can beat the next notification. Cancellation keeps both
     * versions. An automatic or bulk save must never grant approval. */
    assert(!wsap_ide_save_tab(&ide, tab, false));
    assert(ide.modal_kind == WSAP_MODAL_PROMPT);
    wsap_modals_close(&ide);
    check_versions(tab, "external local", "agent");
    assert(!wsap_ide_save_all(&ide) && !ide.save_all_active);
    assert(ide.modal_kind == WSAP_MODAL_NONE);
    ide.settings.autosave_ms = 1;
    ide.autosave_last_ms = 1;
    wsap_ide_poll_io(&ide);
    assert(ide.autosave_last_ms != 1 && ide.modal_kind == WSAP_MODAL_NONE);
    check_versions(tab, "external local", "agent");

    /* An earlier approval cannot overwrite a second external edit. */
    assert(!wsap_ide_save_tab(&ide, tab, false));
    test_write_string(path, "newer version");
    assert(wsap_modals_confirm(&ide, false));
    check_versions(tab, "external local", "newer version");
    assert(ide.modal_kind == WSAP_MODAL_PROMPT);
    assert(wsap_modals_confirm(&ide, false));
    check_versions(tab, "external local", "external local");
    assert(!tab->disk_conflict && !editor_document_modified(tab->editor->doc));

    /* A delayed notification for our own save leaves undo history intact. */
    uint64_t rev = editor_document_revision(tab->editor->doc);
    ide.watch_check_due_ms = 0;
    wsap_ide_poll_io(&ide);
    assert(editor_document_revision(tab->editor->doc) == rev);
    assert(editor_document_can_undo(tab->editor->doc));
    wsap_ide_destroy(&ide);
}

static void test_save_as_alias(const char *root)
{
    char path[PATH_MAX], alias[PATH_MAX];
    test_path_join(path, sizeof(path), root, "opened.txt");
    test_path_join(alias, sizeof(alias), root, "alias.txt");
    test_write_string(path, "original");
    assert(link(path, alias) == 0);
    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    ide.settings.lsp_enabled = false;
    wsap_tab *opened = wsap_ide_open_file(&ide, path, 0, 0);
    edit_append(opened, " local");
    wsap_tab *draft = wsap_ide_open_new_file(&ide);
    edit_append(draft, "other");
    assert(!wsap_ide_save_tab(&ide, draft, false));
    set_modal_query(&ide, alias);
    assert(!wsap_modals_confirm(&ide, false));
    assert(!ide.overwrite_target && ide.modal_kind == WSAP_MODAL_NONE);
    assert(!draft->path && editor_document_modified(draft->editor->doc));
    check_versions(opened, "original local", "original");
    wsap_ide_destroy(&ide);
}

static void test_encoding_picker(const char *root)
{
    char path[PATH_MAX];
    test_path_join(path, sizeof(path), root, "encode.txt");
    test_write_string(path, "abc");
    wsap_ide ide;
    assert(wsap_ide_init(&ide, false));
    ide.settings.lsp_enabled = false;
    wsap_ide_build_ui(&ide);
    wsap_tab *tab = wsap_ide_open_file(&ide, path, 0, 0);
    assert(tab && !tab->shown_dirty);
    wsap_modals_open(&ide, WSAP_MODAL_ENCODINGS);
    size_t utf16 = 0;
    while (utf16 < ide.picker_count && strcmp(ide.picker_items[utf16].label, "UTF-16 LE")) utf16++;
    assert(utf16 < ide.picker_count);
    ide.picker_selected = utf16;
    assert(wsap_modals_confirm(&ide, false));
    assert(tab->shown_dirty && wsap_ide_has_dirty_tabs(&ide));
    assert(wsap_ide_save_all(&ide));
    assert(!tab->shown_dirty && !wsap_ide_has_dirty_tabs(&ide));
    size_t length = 0;
    char *bytes = editor_file_read(path, &length);
    assert(bytes && length == 8 && !memcmp(bytes, "\xff\xfe" "a\0b\0c\0", 8));
    free(bytes);
    wsap_modals_open(&ide, WSAP_MODAL_ENCODINGS);
    wsap_tab *other = wsap_ide_open_new_file(&ide);
    ide.picker_selected = utf16;
    assert(!wsap_modals_confirm(&ide, false));
    assert(editor_document_encoding(other->editor->doc).encoding == EDITOR_ENCODING_UTF8);
    assert(!wsap_ide_has_dirty_tabs(&ide));
    wsap_ide_destroy(&ide);
}

static void test_save_all_named_and_clean_external(const char *root)
{
    char a_path[PATH_MAX], b_path[PATH_MAX], clean_path[PATH_MAX];
    test_path_join(a_path, sizeof(a_path), root, "a.c");
    test_path_join(b_path, sizeof(b_path), root, "b.c");
    test_path_join(clean_path, sizeof(clean_path), root, "clean.c");
    test_write_string(a_path, "a\n");
    test_write_string(b_path, "b\n");
    test_write_string(clean_path, "orig\n");

    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    ide.settings.lsp_enabled = false;
    wsap_tab *a = wsap_ide_open_file(&ide, a_path, 0u, 0u);
    wsap_tab *b = wsap_ide_open_file(&ide, b_path, 0u, 0u);
    wsap_tab *clean = wsap_ide_open_file(&ide, clean_path, 0u, 0u);
    assert(a && b && clean);
    edit_append(a, "A");
    edit_append(b, "B");
    test_write_string(clean_path, "external\n");
    assert(!editor_document_modified(clean->editor->doc));
    assert(editor_document_disk_changed(clean->editor->doc));

    assert(wsap_ide_save_all(&ide));
    assert(strcmp(ide.toast_text, "Saved all files") == 0);
    assert(!editor_document_modified(a->editor->doc));
    assert(!editor_document_modified(b->editor->doc));
    char *a_text = read_text(a_path);
    char *b_text = read_text(b_path);
    char *clean_text = read_text(clean_path);
    assert(strcmp(a_text, "a\nA") == 0);
    assert(strcmp(b_text, "b\nB") == 0);
    assert(strcmp(clean_text, "external\n") == 0);
    free(a_text);
    free(b_text);
    free(clean_text);
    wsap_ide_destroy(&ide);
}

static void test_new_file_save_location(const char *root)
{
    char cwd[PATH_MAX], project[PATH_MAX], second[PATH_MAX], sub[PATH_MAX], expected[PATH_MAX];
    assert(getcwd(cwd, sizeof(cwd)));
    assert(chdir(root) == 0);
    test_write_string("test.py", "launch directory\n");
    test_path_join(project, sizeof(project), root, "my project");
    test_path_join(second, sizeof(second), root, "second");
    test_path_join(sub, sizeof(sub), second, "src");
    assert(mkdir(project, 0755) == 0 && mkdir(second, 0755) == 0 && mkdir(sub, 0755) == 0);

    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    ide.settings.lsp_enabled = false;
    assert(wsap_project_add_root(ide.project, project));
    assert(wsap_dispatch_action(&ide, WSAP_ACT_WORKSPACE_NEW_FILE, NULL));
    wsap_tab *draft = wsap_ide_active_tab(&ide);
    edit_append(draft, "print(42)\n");
    assert(wsap_dispatch_action(&ide, WSAP_ACT_WORKSPACE_SAVE, NULL));
    assert(ide.save_as_target == draft && strstr(ide.modal_title, "my project"));
    set_modal_query(&ide, "test.py");
    assert(wsap_modals_confirm(&ide, false));
    test_path_join(expected, sizeof(expected), project, "test.py");
    assert(!strcmp(draft->path, expected));
    assert(!strcmp(editor_document_path(draft->editor->doc), expected));
    assert(wsap_project_find_entry(ide.project, expected) >= 0);
    edit_append(draft, "# saved twice\n");
    assert(wsap_ide_save_tab(&ide, draft, false));
    char *contents = read_text(expected);
    assert(!strcmp(contents, "print(42)\n# saved twice\n"));
    free(contents);
    contents = read_text("test.py");
    assert(!strcmp(contents, "launch directory\n"));
    free(contents);

    /* Save All uses the draft's original root even after changing folders. */
    assert(wsap_project_add_root(ide.project, second));
    assert(wsap_ide_reveal_path_in_tree(&ide, sub, false));
    draft = wsap_ide_open_new_file(&ide);
    edit_append(draft, "nested\n");
    assert(wsap_ide_reveal_path_in_tree(&ide, project, false));
    assert(!wsap_ide_save_all(&ide) && ide.save_as_target == draft);
    set_modal_query(&ide, "src/nested.txt");
    assert(wsap_modals_confirm(&ide, false));
    test_path_join(expected, sizeof(expected), sub, "nested.txt");
    assert(!strcmp(draft->path, expected) && access(expected, F_OK) == 0);

    draft = wsap_ide_open_new_file(&ide);
    edit_append(draft, "explicit\n");
    assert(wsap_dispatch_action(&ide, WSAP_ACT_WORKSPACE_SAVE_AS, NULL));
    assert(ide.save_as_target == draft);
    test_path_join(expected, sizeof(expected), root, "outside.txt");
    set_modal_query(&ide, expected);
    assert(wsap_modals_confirm(&ide, false));
    assert(!strcmp(draft->path, expected) && access(expected, F_OK) == 0);
    wsap_ide_destroy(&ide);

    assert(wsap_ide_init(&ide, true));
    draft = wsap_ide_open_new_file(&ide);
    edit_append(draft, "no folder\n");
    assert(!wsap_ide_save_tab(&ide, draft, false));
    set_modal_query(&ide, "local.txt");
    assert(wsap_modals_confirm(&ide, false) && access("local.txt", F_OK) == 0);
    wsap_ide_destroy(&ide);
    assert(chdir(cwd) == 0);
}

static void test_save_all_untitled_prompt_target_and_cancel(const char *root)
{
    char anchor_path[PATH_MAX], out0[PATH_MAX], out1[PATH_MAX];
    test_path_join(anchor_path, sizeof(anchor_path), root, "anchor.c");
    test_path_join(out0, sizeof(out0), root, "untitled0.c");
    test_path_join(out1, sizeof(out1), root, "untitled1.c");
    test_write_string(anchor_path, "anchor\n");

    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    ide.settings.lsp_enabled = false;
    wsap_tab *t0 = wsap_ide_open_new_file(&ide);
    edit_append(t0, "draft0");
    wsap_tab *t1 = wsap_ide_open_new_file(&ide);
    edit_append(t1, "draft1");
    wsap_tab *anchor = wsap_ide_open_file(&ide, anchor_path, 0u, 0u);
    assert(t0 && t1 && anchor);
    assert(wsap_ide_active_tab(&ide) == anchor);

    assert(!wsap_ide_save_all(&ide));
    assert(ide.modal_kind == WSAP_MODAL_PROMPT);
    assert(ide.prompt_kind == WSAP_PROMPT_SAVE_AS);
    assert(ide.save_as_target == t0);

    /* Switching the active tab must not redirect the captured Save As target. */
    wsap_pane *pane = ide.active_pane;
    size_t t1_idx = 0u;
    for (size_t i = 0u; i < pane->tab_count; i++) {
        if (pane->tabs[i] == t1) t1_idx = i;
    }
    wsap_ide_activate_tab(&ide, pane, t1_idx);
    assert(wsap_ide_active_tab(&ide) == t1);
    set_modal_query(&ide, out0);
    assert(wsap_modals_confirm(&ide, false));

    /* First untitled tab saved; Save All advances to the next dirty untitled tab. */
    assert(!editor_document_modified(t0->editor->doc));
    assert(t0->path && strcmp(t0->path, out0) == 0);
    char *out0_text = read_text(out0);
    assert(strcmp(out0_text, "draft0") == 0);
    free(out0_text);
    assert(ide.modal_kind == WSAP_MODAL_PROMPT);
    assert(ide.prompt_kind == WSAP_PROMPT_SAVE_AS);
    assert(ide.save_as_target == t1);
    assert(editor_document_modified(t1->editor->doc));

    /* Escape cancels the sequence without prompting further or claiming success. */
    wsap_modals_close(&ide);
    assert(ide.modal_kind == WSAP_MODAL_NONE);
    assert(!ide.save_all_active);
    assert(editor_document_modified(t1->editor->doc));
    assert(strcmp(ide.toast_text, "Saved all files") != 0);
    assert(strcmp(ide.toast_text, "Save All canceled") == 0);
    assert(access(out1, F_OK) != 0);

    assert(!wsap_ide_save_all(&ide));
    assert(ide.modal_kind == WSAP_MODAL_PROMPT);
    assert(ide.save_as_target == t1);
    set_modal_query(&ide, out1);
    assert(wsap_modals_confirm(&ide, false));
    assert(!editor_document_modified(t1->editor->doc));
    assert(ide.modal_kind == WSAP_MODAL_NONE);
    assert(strcmp(ide.toast_text, "Saved all files") == 0);
    char *out1_text = read_text(out1);
    assert(strcmp(out1_text, "draft1") == 0);
    free(out1_text);
    wsap_ide_destroy(&ide);
}

static void test_save_all_failures(const char *root)
{
    char sub[PATH_MAX], fail_path[PATH_MAX], bad_out[PATH_MAX];
    test_path_join(sub, sizeof(sub), root, "gone");
    assert(mkdir(sub, 0755) == 0);
    test_path_join(fail_path, sizeof(fail_path), sub, "fail.c");
    test_path_join(bad_out, sizeof(bad_out), root, "no-such-dir/out.c");
    test_write_string(fail_path, "fail\n");

    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    ide.settings.lsp_enabled = false;
    wsap_tab *failed = wsap_ide_open_file(&ide, fail_path, 0u, 0u);
    assert(failed);
    edit_append(failed, "X");
    assert(unlink(fail_path) == 0);
    assert(rmdir(sub) == 0);

    assert(!wsap_ide_save_all(&ide));
    assert(strcmp(ide.toast_text, "Saved all files") != 0);
    assert(strcmp(ide.toast_text, "Some files failed to save") == 0);
    assert(editor_document_modified(failed->editor->doc));
    wsap_ide_close_tab(&ide, ide.active_pane, 0u, true);

    /* A failed Save As aborts the sequence and leaves the untitled tab dirty. */
    wsap_tab *draft = wsap_ide_open_new_file(&ide);
    assert(draft);
    edit_append(draft, "draft");
    assert(!wsap_ide_save_all(&ide));
    assert(ide.modal_kind == WSAP_MODAL_PROMPT);
    assert(ide.prompt_kind == WSAP_PROMPT_SAVE_AS);
    assert(ide.save_as_target == draft);
    set_modal_query(&ide, bad_out);
    assert(!wsap_modals_confirm(&ide, false));
    assert(ide.modal_kind == WSAP_MODAL_NONE);
    assert(!ide.save_all_active);
    assert(editor_document_modified(draft->editor->doc));
    assert(strcmp(ide.toast_text, "Saved all files") != 0);
    assert(strcmp(ide.toast_text, "Save As failed") == 0);
    wsap_ide_destroy(&ide);
}

static void test_save_all_format_background_lsp(const char *root, const char *self_exe)
{
    char bg_path[PATH_MAX], front_path[PATH_MAX];
    test_path_join(bg_path, sizeof(bg_path), root, "bg.c");
    test_path_join(front_path, sizeof(front_path), root, "front.c");
    test_write_string(bg_path, "bg\n");
    test_write_string(front_path, "fg\n");

    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    ide.settings.lsp_enabled = false;
    wsap_tab *bg = wsap_ide_open_file(&ide, bg_path, 0u, 0u);
    wsap_tab *front = wsap_ide_open_file(&ide, front_path, 0u, 0u);
    assert(bg && front);
    edit_append(bg, "X");
    edit_append(front, "X");
    assert(wsap_ide_active_tab(&ide) == front);
    ide.settings.format_on_save = true;
    wsap_lsp_client *client = start_fake_lsp(self_exe, "format", root);
    attach_lsp_slot(&ide.lsp_pool[0], client, "c");

    assert(wsap_ide_save_all(&ide));
    assert(ide.fmt_save_pending);
    assert(ide.fmt_save_tab == bg);
    for (int i = 0; i < 400 && (editor_document_modified(bg->editor->doc) ||
                                editor_document_modified(front->editor->doc) ||
                                ide.fmt_save_pending); i++) {
        wsap_ide_poll_io(&ide);
        struct timespec ts = { 0, 5000000L };
        nanosleep(&ts, NULL);
    }
    assert(!ide.fmt_save_pending);
    assert(!ide.save_all_active);
    assert(!editor_document_modified(bg->editor->doc));
    assert(!editor_document_modified(front->editor->doc));
    char *bg_text = read_text(bg_path);
    char *front_text = read_text(front_path);
    assert(strcmp(bg_text, "Fbg\nX") == 0);
    assert(strcmp(front_text, "Ffg\nX") == 0);
    assert(strcmp(ide.toast_text, "Saved all files") == 0);
    free(bg_text);
    free(front_text);
    wsap_ide_destroy(&ide);
}

static void wait_for_reply(wsap_lsp_client *client)
{
    for (int i = 0; i < 400; ++i) {
        int count = wsap_lsp_poll(client);
        assert(count >= 0);
        if (count > 0) return;
        nanosleep(&(struct timespec){0, 5000000L}, NULL);
    }
    assert(0 && "missing format response");
}

static void test_save_all_stops_formatter(const char *root, const char *self_exe)
{
    char path[PATH_MAX], config_path[PATH_MAX];
    test_path_join(path, sizeof(path), root, "format-and-disable.c");
    test_path_join(config_path, sizeof(config_path), root, "settings.json");
    test_write_string(path, "code");
    test_write_string(config_path, "");
    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    ide.settings.lsp_enabled = false;
    free(ide.settings_file.path);
    ide.settings_file.path = strdup(config_path);
    assert(editor_file_state_get(config_path, &ide.settings_file.disk));
    wsap_tab *tab = wsap_ide_open_file(&ide, path, 0, 0);
    wsap_tab *config = wsap_ide_open_file(&ide, config_path, 0, 0);
    edit_append(tab, " local");
    edit_append(config, "{\"lsp_enabled\":false}");
    ide.settings.lsp_enabled = true;
    ide.settings.format_on_save = true;
    wsap_lsp_client *client = start_fake_lsp(self_exe, "format", root);
    attach_lsp_slot(&ide.lsp_pool[0], client, "c");
    assert(wsap_ide_save_all(&ide) && ide.fmt_save_pending);
    /* The response saves the C file, then settings.json disables the
     * server that is still dispatching the response. */
    wait_for_reply(client);
    assert(!ide.settings.lsp_enabled && !ide.lsp_pool[0].primary);
    assert(!ide.fmt_save_pending && !ide.save_all_active && !wsap_ide_has_dirty_tabs(&ide));
    check_versions(tab, "Fcode local", "Fcode local");
    wsap_ide_destroy(&ide);
}

static void test_disable_pending_formatter(const char *root, const char *self_exe)
{
    char path[PATH_MAX];
    test_path_join(path, sizeof(path), root, "disabled.c");
    test_write_string(path, "code");
    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    ide.settings.lsp_enabled = false;
    wsap_tab *tab = wsap_ide_open_file(&ide, path, 0, 0);
    edit_append(tab, " local");
    ide.settings.lsp_enabled = true;
    ide.settings.format_on_save = true;
    wsap_lsp_client *client = start_fake_lsp(self_exe, "format", root);
    attach_lsp_slot(&ide.lsp_pool[0], client, "c");
    assert(wsap_ide_save_all(&ide) && ide.fmt_save_pending);
    wsap_ide_set_lsp_enabled(&ide, false);
    wsap_ide_poll_io(&ide);
    assert(!ide.fmt_save_pending && !ide.save_all_active);
    check_versions(tab, "code local", "code local");
    wsap_ide_destroy(&ide);
}

static void test_late_format_from_another_session(const char *root, const char *self_exe)
{
    char first[PATH_MAX], second[PATH_MAX];
    test_path_join(first, sizeof(first), root, "first.c");
    test_path_join(second, sizeof(second), root, "second.cpp");
    test_write_string(first, "a");
    test_write_string(second, "b");
    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    ide.settings.lsp_enabled = false;
    ide.settings.format_on_save = true;
    wsap_tab *a = wsap_ide_open_file(&ide, first, 0u, 0u);
    wsap_tab *b = wsap_ide_open_file(&ide, second, 0u, 0u);
    edit_append(a, "1");
    edit_append(b, "2");
    wsap_lsp_client *c = start_fake_lsp(self_exe, "format", root);
    wsap_lsp_client *cpp = start_fake_lsp(self_exe, "silent", root);
    attach_lsp_slot(&ide.lsp_pool[0], c, "c");
    attach_lsp_slot(&ide.lsp_pool[1], cpp, "cpp");
    assert(wsap_ide_save_tab(&ide, a, true) && ide.fmt_save_pending);
    int64_t id = ide.fmt_save_req_id;
    wsap_ide_close_tab(&ide, ide.active_pane, 0u, true);
    assert(!ide.fmt_save_pending);
    assert(wsap_ide_save_tab(&ide, b, true) && ide.fmt_save_pending);
    assert(ide.fmt_save_req_id == id && ide.fmt_save_session_id == wsap_lsp_client_session_id(cpp));

    /* Deliver the closed C tab's reply while the C++ server owns the same ID. */
    wait_for_reply(c);
    assert(ide.fmt_save_pending && ide.fmt_save_tab == b);
    assert(editor_document_modified(b->editor->doc));
    ide.fmt_save_deadline_ms = 1u;
    wsap_ide_poll_io(&ide);
    char *text = read_text(second);
    assert(strcmp(text, "b2") == 0);
    free(text);
    wsap_ide_destroy(&ide);
}

static void test_format_command_target(const char *root, const char *self_exe)
{
    char first[PATH_MAX], second[PATH_MAX];
    test_path_join(first, sizeof(first), root, "target.c");
    test_path_join(second, sizeof(second), root, "unrelated.c");
    test_write_string(first, "first");
    test_write_string(second, "second");
    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    ide.settings.lsp_enabled = false;
    wsap_tab *target = wsap_ide_open_file(&ide, first, 0, 0);
    wsap_tab *other = wsap_ide_open_file(&ide, second, 0, 0);
    assert(target && other);
    wsap_lsp_client *client = start_fake_lsp(self_exe, "format", root);
    attach_lsp_slot(&ide.lsp_pool[0], client, "c");
    ide.lsp_pool_active = 0;
    ide.lsp = client;
    ide.lsp_initialized = true;

    wsap_ide_activate_tab(&ide, ide.active_pane, 0);
    assert(wsap_dispatch_action(&ide, WSAP_ACT_EDITOR_FORMAT, NULL));
    wsap_ide_activate_tab(&ide, ide.active_pane, 1);
    wait_for_reply(client);
    check_versions(target, "Ffirst", "first");
    check_versions(other, "second", "second");
    wsap_cursors_set(&other->editor->cursors, 0, 3);
    assert(wsap_dispatch_action(&ide, WSAP_ACT_EDITOR_FORMAT_SELECTIONS, NULL));
    edit_append(other, "+edit");
    wait_for_reply(client);
    check_versions(other, "second+edit", "second");
    assert(wsap_dispatch_action(&ide, WSAP_ACT_EDITOR_FORMAT, NULL));
    wait_for_reply(client);
    check_versions(other, "Fsecond+edit", "second");
    wsap_ide_destroy(&ide);
}

static void test_superseded_format_save(const char *root, const char *self_exe)
{
    char original[PATH_MAX], copy[PATH_MAX];
    test_path_join(original, sizeof(original), root, "pending.c");
    test_path_join(copy, sizeof(copy), root, "saved-as.txt");
    test_write_string(original, "original");
    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    ide.settings.lsp_enabled = false;
    ide.settings.format_on_save = true;
    wsap_tab *tab = wsap_ide_open_file(&ide, original, 0, 0);
    wsap_lsp_client *client = start_fake_lsp(self_exe, "format", root);
    attach_lsp_slot(&ide.lsp_pool[0], client, "c");

    edit_append(tab, "+manual");
    assert(wsap_ide_save_tab(&ide, tab, true) && ide.fmt_save_pending);
    assert(wsap_dispatch_action(&ide, WSAP_ACT_WORKSPACE_SAVE_WITHOUT_FORMAT, NULL));
    assert(!ide.fmt_save_pending);
    wait_for_reply(client);
    check_versions(tab, "original+manual", "original+manual");
    assert(wsap_ide_save_tab(&ide, tab, true) && ide.fmt_save_pending);
    int64_t earlier = ide.fmt_save_req_id;
    edit_append(tab, "+latest");
    assert(wsap_ide_save_tab(&ide, tab, true) && ide.fmt_save_pending);
    assert(ide.fmt_save_req_id != earlier);
    wait_for_reply(client);
    if (ide.fmt_save_pending) wait_for_reply(client);
    assert(!ide.fmt_save_pending);
    check_versions(tab, "Foriginal+manual+latest", "Foriginal+manual+latest");
    edit_append(tab, "+copy");
    assert(wsap_ide_save_tab(&ide, tab, true) && ide.fmt_save_pending);
    assert(wsap_ide_confirm_save_as(&ide, copy));
    assert(!ide.fmt_save_pending);
    wait_for_reply(client);
    check_versions(tab, "Foriginal+manual+latest+copy", "Foriginal+manual+latest+copy");
    wsap_ide_destroy(&ide);
}

static void test_save_all_format_timeout(const char *root, const char *self_exe)
{
    char path[PATH_MAX];
    test_path_join(path, sizeof(path), root, "slow.c");
    test_write_string(path, "slow\n");

    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    ide.settings.lsp_enabled = false;
    wsap_tab *tab = wsap_ide_open_file(&ide, path, 0u, 0u);
    assert(tab);
    edit_append(tab, "X");
    ide.settings.format_on_save = true;
    wsap_lsp_client *client = start_fake_lsp(self_exe, "silent", root);
    attach_lsp_slot(&ide.lsp_pool[0], client, "c");

    assert(wsap_ide_save_all(&ide));
    assert(ide.fmt_save_pending);
    assert(editor_document_modified(tab->editor->doc));
    ide.fmt_save_deadline_ms = 1u;
    wsap_ide_poll_io(&ide);
    assert(!ide.fmt_save_pending);
    assert(!ide.save_all_active);
    assert(!editor_document_modified(tab->editor->doc));
    char *text = read_text(path);
    assert(strcmp(text, "slow\nX") == 0);
    assert(strcmp(ide.toast_text, "Saved all files") == 0);
    free(text);
    wsap_ide_destroy(&ide);
}

static void test_autosave_during_quit(const char *root)
{
    char first[PATH_MAX], second[PATH_MAX];
    test_path_join(first, sizeof(first), root, "discard.txt");
    test_path_join(second, sizeof(second), root, "cancel.txt");
    test_write_string(first, "first");
    test_write_string(second, "second");
    wsap_ide ide;
    assert(wsap_ide_init(&ide, false));
    ide.settings.lsp_enabled = false;
    wsap_ide_build_ui(&ide);
    wsap_tab *a = wsap_ide_open_file(&ide, first, 0, 0);
    wsap_tab *b = wsap_ide_open_file(&ide, second, 0, 0);
    edit_append(a, "+discard");
    edit_append(b, "+cancel");
    wsap_ide_request_quit(&ide);
    assert(ide.pending_close_tab == a && wsap_modals_confirm(&ide, true));
    assert(ide.pending_close_tab == b);
    ide.settings.autosave_ms = 5;
    ide.autosave_last_ms = 1;
    wsap_ide_poll_io(&ide);
    check_versions(a, "first+discard", "first");
    check_versions(b, "second+cancel", "second");
    wsap_modals_close(&ide);
    assert(!ide.quit_requested && !ide.pending_close_tab);
    ide.autosave_last_ms = 1;
    wsap_ide_poll_io(&ide);
    check_versions(a, "first+discard", "first+discard");
    check_versions(b, "second+cancel", "second+cancel");
    wsap_ide_destroy(&ide);
}

static const char *native_input(char input[PATH_MAX], const char *path)
{
    assert(strlen(path) < PATH_MAX);
    strcpy(input, path);
#ifdef _WIN32
    for (char *p = input; *p; ++p) if (*p == '/') *p = '\\';
#endif
    return input;
}

static void test_long_prompt_paths(const char *root)
{
    char parent[PATH_MAX], folder[PATH_MAX], file[PATH_MAX], renamed[PATH_MAX], other[PATH_MAX];
    char component[133], input[PATH_MAX];
    memset(component, 'a', sizeof(component) - 1);
    component[sizeof(component) - 1] = '\0';
    test_path_join(parent, sizeof(parent), root, component);
    test_path_join(folder, sizeof(folder), parent, component);
    test_mkdir_p(folder);
    test_path_join(file, sizeof(file), folder, "draft.txt");
    test_path_join(renamed, sizeof(renamed), folder, "renamed.txt");
    test_path_join(other, sizeof(other), folder, "created.txt");

    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    ide.settings.lsp_enabled = false;
    wsap_ide_build_ui(&ide);
    wsap_tab *tab = wsap_ide_open_new_file(&ide);
    edit_append(tab, "preserve");
    assert(!wsap_ide_save_tab(&ide, tab, false));
    set_modal_query(&ide, native_input(input, file));
    assert(wsap_modals_confirm(&ide, false));
    assert(!strcmp(file, tab->path));
    check_versions(tab, "preserve", "preserve");
    assert(wsap_dispatch_action(&ide, WSAP_ACT_WORKSPACE_SAVE_AS, NULL));
    assert(!strcmp(wui_tk_input_text(ide.modal_input), file));
    wsap_modals_close(&ide);
    wsap_modals_open_prompt(&ide, WSAP_PROMPT_RENAME_FILE, "Rename", file);
    set_modal_query(&ide, native_input(input, renamed));
    assert(wsap_modals_confirm(&ide, false));
    assert(!strcmp(renamed, tab->path) && access(file, F_OK) != 0);
    check_versions(tab, "preserve", "preserve");
    wsap_modals_open_prompt(&ide, WSAP_PROMPT_NEW_FILE, "New File", native_input(input, other));
    assert(wsap_modals_confirm(&ide, false));
    assert(!strcmp(wsap_ide_active_tab(&ide)->path, other));
    wsap_ide_destroy(&ide);

    assert(wsap_ide_init(&ide, true));
    ide.settings.lsp_enabled = false;
    wsap_modals_open_prompt(&ide, WSAP_PROMPT_OPEN_FILE, "Open", native_input(input, renamed));
    assert(wsap_modals_confirm(&ide, false));
    tab = wsap_ide_active_tab(&ide);
    assert(tab && !strcmp(tab->path, renamed) && !strcmp(tab->title, "renamed.txt"));
    assert(wsap_ide_open_file(&ide, renamed, 0u, 0u) == tab);
    wsap_ide_destroy(&ide);
}

#if defined(__APPLE__) || defined(__linux__) || defined(_WIN32)
static void test_long_manual_launch(void)
{
    wsap_ide ide;
    assert(wsap_ide_init(&ide, false));
    wsap_ide_build_ui(&ide);
    char cmd[768] = "echo ";
    memset(cmd + 5, 'a', sizeof(cmd) - 6);
    wsap_modals_open(&ide, WSAP_MODAL_NEW_PROCESS);
    set_modal_query(&ide, cmd);
    assert(wsap_modals_confirm(&ide, false));
    wsap_tab *initial = wsap_ide_active_tab(&ide);
    assert(initial && initial->term && !strcmp(initial->term->last_command, cmd));
    assert(ide.last_task_cmd && !strcmp(ide.last_task_cmd, cmd));
    wsap_modals_open(&ide, WSAP_MODAL_NEW_PROCESS);
    set_modal_query(&ide, "");
    assert(!wsap_modals_confirm(&ide, false));
    assert(wsap_dispatch_action(&ide, WSAP_ACT_TASK_RERUN, NULL));
    wsap_tab *rerun = wsap_ide_active_tab(&ide);
    assert(rerun && rerun != initial && rerun->term && !strcmp(rerun->term->last_command, cmd));
    wsap_ide_destroy(&ide);
}
#endif

static void test_character_palette_target(void)
{
    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    ide.settings.lsp_enabled = false;
    wsap_ide_build_ui(&ide);
    wsap_tab *first = wsap_ide_open_new_file(&ide);
    assert(first);
    wsap_modals_open_char_palette(&ide);
    wsap_tab *second = wsap_ide_open_new_file(&ide);
    assert(second && !wsap_modals_confirm(&ide, false));
    assert(!editor_document_modified(first->editor->doc));
    assert(!editor_document_modified(second->editor->doc));
    wsap_modals_open_char_palette(&ide);
    wsap_ide_close_tab(&ide, ide.active_pane, 1, true);
    assert(!wsap_modals_confirm(&ide, false));
    assert(!editor_document_modified(first->editor->doc));
    wsap_modals_open_char_palette(&ide);
    assert(wsap_modals_confirm(&ide, false));
    assert(editor_document_modified(first->editor->doc));
    wsap_ide_destroy(&ide);
}

static void test_recent_project_reload(const char *root)
{
    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    char first[PATH_MAX], second[PATH_MAX], third[PATH_MAX];
    test_path_join(first, sizeof(first), root, "first/recent");
    test_path_join(second, sizeof(second), root, "second/recent");
    test_path_join(third, sizeof(third), root, "third/recent");
    assert(wsap_settings_add_recent_project(&ide.settings, first));
    assert(wsap_settings_add_recent_project(&ide.settings, second));
    wsap_modals_open(&ide, WSAP_MODAL_RECENT_PROJECTS);
    set_modal_query(&ide, "recent");
    wsap_modals_refresh(&ide);
    assert(ide.picker_count >= 2 && !strcmp(ide.picker_items[1].payload, first));
    ide.picker_selected = 1;
    assert(wsap_settings_add_recent_project(&ide.settings, third));
    wsap_modals_reload_picker(&ide, WSAP_MODAL_RECENT_PROJECTS);
    assert(!strcmp(ide.modal_query, "recent"));
    assert(!strcmp(ide.picker_items[ide.picker_selected].payload, first));
    assert(wsap_settings_remove_recent_project(&ide.settings, first));
    wsap_modals_reload_picker(&ide, WSAP_MODAL_RECENT_PROJECTS);
    assert(ide.picker_selected == 0 && !strcmp(ide.picker_items[0].payload, third));
    wsap_ide_destroy(&ide);
}

static void test_project_prompt_targets(const char *root)
{
    char first[PATH_MAX], second[PATH_MAX], sub[PATH_MAX], moved[PATH_MAX], path[PATH_MAX];
    test_path_join(first, sizeof(first), root, "prompt-first");
    test_path_join(second, sizeof(second), root, "prompt-second");
    test_path_join(sub, sizeof(sub), second, "src");
    test_path_join(moved, sizeof(moved), second, "renamed");
    test_mkdir_p(first);
    test_mkdir_p(sub);
    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    ide.settings.lsp_enabled = false;
    wsap_ide_build_ui(&ide);
    assert(wsap_project_add_root(ide.project, first));
    assert(wsap_project_add_root(ide.project, second));
    assert(wsap_ide_reveal_path_in_tree(&ide, sub, false));
    assert(wsap_dispatch_action(&ide, WSAP_ACT_PROJECT_PANEL_NEW_FILE, NULL));
    assert(wsap_ide_reveal_path_in_tree(&ide, first, false));
    set_modal_query(&ide, "created.c");
    assert(wsap_modals_confirm(&ide, false));
    test_path_join(path, sizeof(path), sub, "created.c");
    wsap_tab *tab = wsap_ide_active_tab(&ide);
    assert(tab && !strcmp(tab->path, path));
    assert(wsap_ide_reveal_path_in_tree(&ide, path, false));
    assert(wsap_dispatch_action(&ide, WSAP_ACT_PROJECT_PANEL_RENAME, NULL));
    set_modal_query(&ide, "src/renamed.c");
    assert(wsap_modals_confirm(&ide, false));
    test_path_join(path, sizeof(path), sub, "renamed.c");
    assert(!strcmp(tab->path, path));
    assert(wsap_ide_reveal_path_in_tree(&ide, sub, false));
    assert(wsap_dispatch_action(&ide, WSAP_ACT_PROJECT_PANEL_NEW_DIRECTORY, NULL));
    assert(rename(sub, moved) == 0 && mkdir(sub, 0755) == 0);
    set_modal_query(&ide, "nested");
    assert(!wsap_modals_confirm(&ide, false));
    test_path_join(path, sizeof(path), sub, "nested");
    assert(access(path, F_OK) != 0);
    wsap_ide_destroy(&ide);
}

static void test_close_with_save_as(const char *root)
{
    char out[PATH_MAX], missing[PATH_MAX];
    test_path_join(out, sizeof(out), root, "closed.txt");
    test_path_join(missing, sizeof(missing), root, "missing/closed.txt");
    wsap_ide ide;
    assert(wsap_ide_init(&ide, false));
    ide.settings.lsp_enabled = false;
    wsap_ide_build_ui(&ide);
    wsap_tab *draft = wsap_ide_open_new_file(&ide);
    edit_append(draft, "first draft");
    wsap_tab *other = wsap_ide_open_new_file(&ide);
    assert(other);
    wsap_pane *pane = ide.active_pane;

    wsap_ide_close_tab(&ide, pane, 0, false);
    assert(wsap_modals_confirm(&ide, false) && ide.save_as_target == draft);
    wsap_modals_close(&ide);
    assert(!ide.pending_close_tab && !ide.save_as_target && pane->tab_count == 2);
    wsap_ide_close_tab(&ide, pane, 0, false);
    assert(wsap_modals_confirm(&ide, false));
    set_modal_query(&ide, missing);
    assert(!wsap_modals_confirm(&ide, false));
    assert(!ide.pending_close_tab && pane->tab_count == 2 && !draft->path);

    wsap_ide_close_tab(&ide, pane, 0, false);
    assert(wsap_modals_confirm(&ide, false));
    assert(ide.save_as_target == draft);
    wsap_ide_request_quit(&ide);
    assert(ide.save_as_target == draft && ide.prompt_kind == WSAP_PROMPT_SAVE_AS);
    set_modal_query(&ide, out);
    assert(wsap_modals_confirm(&ide, false));
    assert(!ide.pending_close_tab && !ide.quit_requested);
    assert(pane->tab_count == 1 && wsap_ide_active_tab(&ide) == other);
    char *saved = read_text(out);
    assert(!strcmp(saved, "first draft"));
    free(saved);
    wsap_ide_destroy(&ide);
}

static void test_close_group_decisions(const char *root)
{
    wsap_ide ide;
    assert(wsap_ide_init(&ide, false));
    ide.settings.lsp_enabled = false;
    wsap_ide_build_ui(&ide);
    wsap_tab *one = wsap_ide_open_new_file(&ide);
    wsap_tab *two = wsap_ide_open_new_file(&ide);
    wsap_tab *three = wsap_ide_open_new_file(&ide);
    wsap_pane *pane = ide.active_pane;
    edit_append(two, "two");
    edit_append(three, "three");
    wsap_ide_activate_tab(&ide, pane, 0);
    wsap_ide_close_side_tabs(&ide, pane, true);
    assert(ide.dirty_prompt_active);
    wsap_ide_activate_tab(&ide, pane, 1);
    edit_append(two, " changed");
    assert(wsap_modals_confirm(&ide, true));
    assert(ide.pending_close_tab == two && pane->tab_count == 3);
    assert(wsap_modals_confirm(&ide, true));
    assert(ide.pending_close_tab == three && pane->tab_count == 3);
    wsap_modals_close(&ide);
    assert(!ide.pending_close_tab && pane->tab_count == 3);
    assert(editor_document_modified(two->editor->doc));

    wsap_ide_activate_tab(&ide, pane, 0);
    wsap_ide_close_side_tabs(&ide, pane, true);
    wsap_ide_activate_tab(&ide, pane, 2);
    assert(wsap_modals_confirm(&ide, true) && ide.pending_close_tab == three);
    edit_append(two, " again");
    assert(wsap_modals_confirm(&ide, true) && ide.pending_close_tab == two);
    assert(wsap_modals_confirm(&ide, true));
    assert(pane->tab_count == 1 && wsap_ide_active_tab(&ide) == one);

    edit_append(one, "pinned");
    one->pinned = true;
    wsap_ide_close_all_tabs(&ide, pane);
    assert(!ide.dirty_prompt_active && pane->tab_count == 1);
    assert(wsap_dispatch_action(&ide, WSAP_ACT_PANE_CLOSE_ACTIVE_ITEM, "{\"close_pinned\":true}"));
    assert(ide.dirty_prompt_active && pane->tab_count == 1);
    wsap_modals_close(&ide);

    wsap_ide_split_pane(&ide, WSAP_SPLIT_HORIZONTAL, false);
    wsap_tab *right = wsap_ide_active_tab(&ide);
    edit_append(right, "quit");
    assert(wsap_dispatch_action(&ide, WSAP_ACT_WORKSPACE_CLOSE_INACTIVE_TABS_AND_PANES,
                                "{\"close_pinned\":true}"));
    assert(ide.pending_close_tab == one && wsap_modals_confirm(&ide, true));
    assert(ide.pane_root->pane == ide.active_pane && wsap_ide_active_tab(&ide) == right);
    char out[PATH_MAX];
    test_path_join(out, sizeof(out), root, "quit.txt");
    wsap_ide_request_quit(&ide);
    assert(wsap_modals_confirm(&ide, false) && ide.save_as_target == right);
    set_modal_query(&ide, out);
    assert(wsap_modals_confirm(&ide, false));
    assert(ide.quit_requested && !ide.pending_close_tab && !wsap_ide_has_dirty_tabs(&ide));
    wsap_ide_destroy(&ide);
}

static void test_close_overwrite(const char *root)
{
    char path[PATH_MAX];
    test_path_join(path, sizeof(path), root, "overwrite.txt");
    test_write_string(path, "version 1");
    wsap_ide ide;
    assert(wsap_ide_init(&ide, false));
    ide.settings.lsp_enabled = false;
    wsap_ide_build_ui(&ide);
    wsap_tab *tab = wsap_ide_open_file(&ide, path, 0, 0);
    edit_append(tab, " edited");
    test_write_string(path, "second version");
    wsap_ide_close_tab(&ide, ide.active_pane, 0, false);
    assert(wsap_modals_confirm(&ide, false) && ide.overwrite_target == tab);
    wsap_modals_close(&ide);
    assert(!ide.pending_close_tab && !ide.overwrite_target);
    check_versions(tab, "version 1 edited", "second version");
    wsap_ide_close_tab(&ide, ide.active_pane, 0, false);
    assert(wsap_modals_confirm(&ide, false) && ide.overwrite_target == tab);
    test_write_string(path, "third");
    assert(wsap_modals_confirm(&ide, false) && ide.overwrite_target == tab);
    check_versions(tab, "version 1 edited", "third");
    assert(wsap_modals_confirm(&ide, false));
    assert(!ide.pending_close_tab && !ide.overwrite_target && !ide.active_pane->tab_count);
    char *saved = read_text(path);
    assert(!strcmp(saved, "version 1 edited"));
    free(saved);
    wsap_ide_destroy(&ide);
}

static void test_save_as_overwrite(const char *root)
{
    char original[PATH_MAX], out[PATH_MAX];
    test_path_join(original, sizeof(original), root, "source.txt");
    test_path_join(out, sizeof(out), root, "existing.txt");
    test_write_string(original, "source");
    test_write_string(out, "external");
    wsap_ide ide;
    assert(wsap_ide_init(&ide, false));
    ide.settings.lsp_enabled = false;
    wsap_ide_build_ui(&ide);
    wsap_tab *other = wsap_ide_open_new_file(&ide);
    wsap_tab *source = wsap_ide_open_file(&ide, original, 0, 0);
    edit_append(source, " edited");
    assert(wsap_dispatch_action(&ide, WSAP_ACT_WORKSPACE_SAVE_AS, NULL));
    wsap_ide_activate_tab(&ide, ide.active_pane, 0);
    assert(ide.save_as_target == source);
    set_modal_query(&ide, out);
    assert(!wsap_modals_confirm(&ide, false) && ide.overwrite_target == source);
    assert(!strcmp(source->path, original) && !other->path);
    test_write_string(out, "new");
    assert(wsap_modals_confirm(&ide, false) && ide.overwrite_target == source);
    char *saved = read_text(out);
    assert(!strcmp(saved, "new"));
    free(saved);
    assert(wsap_modals_confirm(&ide, false));
    assert(!strcmp(source->path, out) && !other->path);
    assert(wsap_ide_active_tab(&ide) == other);
    check_versions(source, "source edited", "source edited");

    edit_append(other, "draft");
    assert(!wsap_ide_save_all(&ide));
    set_modal_query(&ide, out);
    assert(!wsap_modals_confirm(&ide, false) && !ide.save_all_active);
    assert(!ide.overwrite_target && !other->path);
    assert(!wsap_ide_save_all(&ide));
    set_modal_query(&ide, original);
    assert(!wsap_modals_confirm(&ide, false) && ide.overwrite_target == other);
    wsap_modals_close(&ide);
    assert(!ide.save_all_active && !ide.overwrite_target && !other->path);
    assert(!wsap_ide_save_all(&ide));
    set_modal_query(&ide, original);
    assert(!wsap_modals_confirm(&ide, false) && ide.overwrite_target == other);
    assert(wsap_modals_confirm(&ide, false));
    assert(!ide.save_all_active && !strcmp(other->path, original));
    check_versions(other, "draft", "draft");
    wsap_ide_destroy(&ide);
}

static void test_move_and_save(const char *root)
{
    char dir[PATH_MAX], moved[PATH_MAX], source[PATH_MAX], other[PATH_MAX], renamed[PATH_MAX];
    char nested[PATH_MAX], pasted[PATH_MAX];
    test_path_join(dir, sizeof(dir), root, "moves");
    test_path_join(moved, sizeof(moved), root, "renamed");
    test_path_join(source, sizeof(source), dir, "first.txt");
    test_path_join(other, sizeof(other), dir, "second.txt");
    test_path_join(renamed, sizeof(renamed), dir, "first.c");
    test_path_join(nested, sizeof(nested), dir, "subfolder");
    test_path_join(pasted, sizeof(pasted), nested, "first.c");
    test_mkdir_p(nested);
    test_write_string(source, "original");
    test_write_string(other, "other");
    wsap_ide ide;
    assert(wsap_ide_init(&ide, false));
    ide.settings.lsp_enabled = false;
    wsap_ide_build_ui(&ide);
    wsap_ide_open_folder(&ide, dir);
    wsap_tab *tab = wsap_ide_open_file(&ide, source, 0, 0);
    edit_append(tab, " changed");
    struct editor_document *doc = tab->editor->doc;
    uint64_t revision = editor_document_revision(doc);
    assert(wsap_project_expand_all(ide.project));
    ide.project_selected = (size_t)wsap_project_find_entry(ide.project, source);
    assert(ide.project_selected != SIZE_MAX);
    assert(wsap_dispatch_action(&ide, WSAP_ACT_PROJECT_PANEL_RENAME, NULL));
    ide.project_selected = (size_t)wsap_project_find_entry(ide.project, other);
    set_modal_query(&ide, "first.c");
    assert(wsap_modals_confirm(&ide, false));
    assert(!strcmp(tab->path, renamed) && !strcmp(editor_document_path(doc), renamed));
    assert(access(other, F_OK) == 0 && access(source, F_OK) != 0);
    assert(editor_document_modified(doc) && editor_document_revision(doc) == revision);
    check_versions(tab, "original changed", "original");
    assert(wsap_ide_save_tab(&ide, tab, false));
    assert(wsap_dispatch_action(&ide, WSAP_ACT_PROJECT_PANEL_UNDO, NULL));
    assert(!strcmp(tab->path, source) && !strcmp(editor_document_path(doc), source));
    assert(editor_document_can_undo(doc) && editor_document_revision(doc) == revision);
    assert(wsap_dispatch_action(&ide, WSAP_ACT_PROJECT_PANEL_REDO, NULL));
    assert(!strcmp(tab->path, renamed) && !strcmp(editor_document_path(doc), renamed));

    edit_append(tab, " again");
    wsap_ide_request_quit(&ide);
    assert(ide.dirty_prompt_active);
    assert(wsap_project_clipboard_cut(ide.project, renamed));
    assert(wsap_project_clipboard_paste(ide.project, nested, NULL));
    assert(ide.modal_kind == WSAP_MODAL_NONE && !ide.pending_close_tab && !ide.quit_requested);
    assert(!strcmp(editor_document_path(doc), pasted));
    test_write_string(pasted, "external");
    assert(!wsap_ide_save_tab(&ide, tab, false) && ide.overwrite_target == tab);
    assert(wsap_project_undo(ide.project));
    assert(!ide.overwrite_target && ide.modal_kind == WSAP_MODAL_NONE);
    assert(!strcmp(editor_document_path(doc), renamed));
    check_versions(tab, "original changed again", "external");
    assert(editor_document_disk_changed(doc));
    assert(!wsap_ide_save_tab(&ide, tab, false) && ide.overwrite_target == tab);
    assert(wsap_modals_confirm(&ide, false));

    wsap_dnd_payload payload = { .kind = WSAP_DND_FILE };
    wsap_dnd_target target = { .kind = WSAP_DND_TARGET_TREE_DIR };
    snprintf(payload.path, sizeof(payload.path), "%s", renamed);
    snprintf(target.target_path, sizeof(target.target_path), "%s", nested);
    ide.dnd->cb.on_drop(ide.dnd->cb.ud, &payload, &target);
    assert(!strcmp(tab->path, pasted) && !strcmp(editor_document_path(doc), pasted));
    assert(!editor_document_disk_changed(doc));
    check_versions(tab, "original changed again", "original changed again");
    assert(wsap_project_undo(ide.project));
    assert(!strcmp(tab->path, renamed) && !strcmp(editor_document_path(doc), renamed));

    wsap_tab *draft = wsap_ide_open_new_file(&ide);
    edit_append(draft, "draft");
    assert(wsap_project_rename(ide.project, dir, moved));
    assert(!strcmp(wsap_project_root_path(ide.project, 0), moved));
    assert(!strcmp(draft->untitled_root, moved));
    test_path_join(renamed, sizeof(renamed), moved, "first.c");
    assert(!strcmp(tab->path, renamed) && !strcmp(editor_document_path(doc), renamed));
    wsap_ide_close_folder(&ide, 0);
    assert(ide.pending_close_tab == draft && wsap_modals_confirm(&ide, false));
    set_modal_query(&ide, "draft.txt");
    assert(wsap_modals_confirm(&ide, false));
    assert(!ide.pending_close_tab && !ide.pending_close_root);
    assert(!wsap_project_root_count(ide.project));
    test_path_join(source, sizeof(source), moved, "draft.txt");
    assert(!strcmp(draft->path, source));
    check_versions(draft, "draft", "draft");
    wsap_ide_destroy(&ide);
}

static void test_dirty_split_close(void)
{
    wsap_ide ide;
    assert(wsap_ide_init(&ide, false));
    wsap_ide_build_ui(&ide);
    wsap_tab *left = wsap_ide_open_new_file(&ide);
    assert(left);
    wsap_ide_split_pane(&ide, WSAP_SPLIT_HORIZONTAL, false);
    wsap_tab *right = wsap_ide_active_tab(&ide);
    assert(right && right != left);
    edit_append(right, "unsaved");

    wsap_ide_close_tab(&ide, ide.active_pane, 0, false);
    assert(ide.dirty_prompt_active);
    wsap_modals_close(&ide);
    assert(!ide.dirty_prompt_active && wsap_ide_active_tab(&ide) == right);
    assert(ide.pane_root->second->pane == ide.active_pane);

    wsap_ide_close_all_tabs(&ide, ide.active_pane);
    assert(ide.dirty_prompt_active);
    assert(wsap_modals_confirm(&ide, true)); /* Discard. */
    assert(!ide.dirty_prompt_active && !ide.pending_close_tab);
    assert(ide.pane_root->pane == ide.active_pane && wsap_ide_active_tab(&ide) == left);
    wsap_ide_destroy(&ide);
}

static void test_save_as_target_closed_lifetime(const char *root)
{
    char out[PATH_MAX];
    test_path_join(out, sizeof(out), root, "lost.c");

    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    ide.settings.lsp_enabled = false;
    wsap_tab *draft = wsap_ide_open_new_file(&ide);
    assert(draft);
    edit_append(draft, "lost");
    assert(!wsap_ide_save_all(&ide));
    assert(ide.modal_kind == WSAP_MODAL_PROMPT);
    assert(ide.save_as_target == draft);
    wsap_ide_close_tab(&ide, ide.active_pane, 0u, true);
    assert(ide.save_as_target == NULL);
    set_modal_query(&ide, out);
    assert(!wsap_modals_confirm(&ide, false));
    assert(ide.modal_kind == WSAP_MODAL_NONE);
    assert(!ide.save_all_active);
    assert(access(out, F_OK) != 0);
    assert(strcmp(ide.toast_text, "Saved all files") != 0);
    wsap_ide_destroy(&ide);
}

static void test_save_many_panes(const char *root)
{
    char path[PATH_MAX];
    test_path_join(path, sizeof(path), root, "last-pane.txt");
    test_write_string(path, "");
    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    ide.settings.lsp_enabled = false;
    assert(wsap_ide_open_new_file(&ide));
    for (int i = 0; i < 33; i++) wsap_ide_split_pane(&ide, WSAP_SPLIT_HORIZONTAL, false);
    wsap_tab *last = wsap_ide_open_file(&ide, path, 0, 0);
    assert(last && last->editor);
    edit_append(last, "keep this");
    assert(wsap_ide_has_dirty_tabs(&ide));
    assert(wsap_ide_save_all(&ide));
    assert(!editor_document_modified(last->editor->doc));
    assert(!wsap_ide_has_dirty_tabs(&ide));
    size_t length;
    char *text = editor_file_read(path, &length);
    assert(text && length == 9 && !memcmp(text, "keep this", length));
    free(text);
    wsap_ide_destroy(&ide);
}

int main(int argc, char **argv)
{
#ifdef _WIN32
    _setmode(_fileno(stdin), _O_BINARY);
    _setmode(_fileno(stdout), _O_BINARY);
#endif
    if (argc >= 2 && strcmp(argv[1], "--fake-lsp") == 0) {
        return fake_lsp_server(argc, argv);
    }
    char root[PATH_MAX], self_exe[PATH_MAX];
    test_temp_dir_create(root, sizeof(root), "save");
    test_env_isolate(root);
    assert(realpath(argv[0], self_exe) != NULL);
    test_save_all_stops_formatter(root, self_exe);
    test_disable_pending_formatter(root, self_exe);

#if defined(__APPLE__) || defined(__linux__) || defined(_WIN32)
    test_large_file_tab(root);
    test_watch_reload(root);
    test_long_manual_launch();
#endif
    test_save_as_alias(root);
    test_encoding_picker(root);
    test_external_save_conflict(root);
    test_save_all_named_and_clean_external(root);
    test_new_file_save_location(root);
    test_save_all_untitled_prompt_target_and_cancel(root);
    test_save_all_failures(root);
    test_save_all_format_background_lsp(root, self_exe);
    test_late_format_from_another_session(root, self_exe);
    test_format_command_target(root, self_exe);
    test_superseded_format_save(root, self_exe);
    test_save_all_format_timeout(root, self_exe);
    test_autosave_during_quit(root);
    test_long_prompt_paths(root);
    test_character_palette_target();
    test_recent_project_reload(root);
    test_project_prompt_targets(root);
    test_save_as_target_closed_lifetime(root);
    test_close_with_save_as(root);
    test_close_group_decisions(root);
    test_close_overwrite(root);
    test_save_as_overwrite(root);
    test_move_and_save(root);
    test_dirty_split_close();
    test_save_many_panes(root);
#ifdef WSAP_HAS_LIBGIT2
    test_background_blame(root);
#endif

    test_temp_dir_remove(root);
    printf("ui_save_test: PASS\n");
    return 0;
}
