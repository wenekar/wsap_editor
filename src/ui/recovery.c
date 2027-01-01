#define _POSIX_C_SOURCE 200809L

#include "ui/recovery.h"

#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "editor/document.h"
#include "ide/config_file.h"
#include "ide/settings.h"
#include "platform/path.h"

#define DRAFT_PREFIX "draft-"
#define DRAFT_PATTERN DRAFT_PREFIX "XXXXXX"

static char *draft_path(const char *dir, const char *name)
{
    size_t n = strlen(dir);
    if (n > SIZE_MAX - sizeof(DRAFT_PATTERN) - 1) return NULL;
    char *path = malloc(n + 1 + sizeof(DRAFT_PATTERN));
    if (path) {
        memcpy(path, dir, n);
        path[n] = '/';
        memcpy(path + n + 1, name, sizeof(DRAFT_PATTERN));
    }
    return path;
}

static bool begin_draft(struct editor_document *doc)
{
    char *dir = wsap_settings_recovery_dir();
    bool ready = dir && wsap_config_prepare_path(dir) &&
                 (mkdir(dir, 0700) == 0 || errno == EEXIST);
    struct stat st;
    if (ready) ready = lstat(dir, &st) == 0 && S_ISDIR(st.st_mode);
    char *pattern = ready ? draft_path(dir, DRAFT_PATTERN) : NULL;
    free(dir);
    bool ok = pattern && editor_document_start_draft(doc, pattern);
    free(pattern);
    return ok;
}

void wsap_recovery_capture(wsap_ide *ide, wsap_tab *tab, bool retry)
{
    if (!ide || ide->headless || ide->session_disabled || !tab ||
        tab->kind != WSAP_ITEM_EDITOR || !tab->editor) return;
    wsap_editor_view *view = tab->editor;
    struct editor_document *doc = view->doc;
    if (!editor_document_modified(doc)) {
        if (editor_document_has_draft(doc)) editor_document_journal_commit(doc);
        tab->recovered = tab->recovery_failed = false;
        return;
    }
    if (view->read_only || (tab->recovery_failed && !retry)) return;
    bool ok = (editor_document_has_draft(doc) && editor_document_journal_ok(doc)) ||
              begin_draft(doc);
    const struct wsap_cursor *cursor = wsap_cursors_primary_const(&view->cursors);
    if (ok && cursor)
        ok = editor_document_journal_cursor(doc, cursor->head, cursor->anchor);
    if (!ok && !tab->recovery_failed)
        wsap_ide_show_toast(ide, "Could not write a recovery draft. Save your changes.", NULL);
    tab->recovery_failed = !ok;
}

static void set_copy_title(wsap_tab *tab, const char *path)
{
    const char *sep = wsap_last_path_sep(path);
    const char *name = sep ? sep + 1 : path;
    if (!name || !*name) return;
    size_t size = strlen(name) + sizeof("Recovered ");
    char *title = malloc(size);
    if (!title) return;
    snprintf(title, size, "Recovered %s", name);
    free(tab->title);
    tab->title = title;
}

static wsap_tab *restore_draft(wsap_ide *ide, struct editor_recovery *r, wsap_tab *tab)
{
    if (r->path && !r->detached) {
        if (!tab) tab = wsap_ide_open_file(ide, r->path, 0, 0);
        /* Another window can have a different draft of the same file. */
        if (!tab || tab->kind != WSAP_ITEM_EDITOR || !tab->editor || tab->editor->read_only ||
            editor_document_modified(tab->editor->doc) || !tab->path || strcmp(tab->path, r->path))
            r->detached = true;
    }
    if (!r->path || r->detached) {
        tab = wsap_ide_open_new_file(ide);
        if (tab && r->detached) set_copy_title(tab, r->path);
    }
    if (!tab || !tab->editor) return NULL;
    wsap_editor_view *view = tab->editor;
    if (!editor_document_take_recovery(view->doc, r)) return NULL;
    tab->recovered = editor_document_modified(view->doc);
    wsap_cursors_set(&view->cursors, r->anchor < r->length ? r->anchor : r->length,
                     r->caret < r->length ? r->caret : r->length);
    wsap_editor_view_reparse(view, true);
    wsap_editor_view_notify_change(view);
    wsap_editor_view_scroll_to_caret(view);
    wui_tk_widget_invalidate_flags(&view->widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
    return tab;
}

bool wsap_recovery_restore(wsap_ide *ide, bool explicit_targets)
{
    if (!ide || ide->headless || ide->session_disabled) return false;
    char *dir = wsap_settings_recovery_dir();
    DIR *entries = dir ? opendir(dir) : NULL;
    if (!entries) {
        free(dir);
        return false;
    }
    bool restored = false, failed = false, partial = false, detached = false;
    struct dirent *entry;
    while ((entry = readdir(entries))) {
        if (strncmp(entry->d_name, DRAFT_PREFIX, sizeof(DRAFT_PREFIX) - 1) ||
            strlen(entry->d_name) != sizeof(DRAFT_PATTERN) - 1) continue;
        char *path = draft_path(dir, entry->d_name);
        struct editor_journal *claim = editor_journal_claim(path);
        if (!claim) {
            free(path);
            continue;
        }
        struct editor_recovery r = {0};
        bool remove = false;
        if (editor_journal_replay(path, &r) == EDITOR_JOURNAL_OK && r.checkpoint) {
            wsap_tab *tab = wsap_ide_find_editor_tab(ide, r.path, NULL);
            if (!explicit_targets || tab || (r.path && wsap_project_root_for_path(ide->project, r.path))) {
                tab = restore_draft(ide, &r, tab);
                restored |= tab != NULL;
                partial |= r.truncated;
                detached |= r.detached;
                /* Keep the old copy until its replacement is writable. */
                remove = tab && (!editor_document_modified(tab->editor->doc) ||
                                 (editor_document_has_draft(tab->editor->doc) && !tab->recovery_failed));
                failed |= !remove;
            }
        } else {
            failed = true;
        }
        editor_recovery_destroy(&r);
        editor_journal_destroy(claim, remove);
        free(path);
    }
    closedir(entries);
    free(dir);
    if (restored) {
        wsap_ide_rebuild_panes(ide);
        wsap_ide_update_title(ide);
        wsap_ide_update_statusbar(ide);
    }
    if (failed) wsap_ide_show_toast(ide, "Recovery incomplete. Original drafts kept.", NULL);
    else if (partial) wsap_ide_show_toast(ide, "Recovered up to the last complete edit.", NULL);
    else if (detached) wsap_ide_show_toast(ide, "Recovered a separate copy. Use Save As to keep it.", NULL);
    else if (restored) wsap_ide_show_toast(ide, "Recovered unsaved changes. Review and save to keep them.", NULL);
    return restored;
}
