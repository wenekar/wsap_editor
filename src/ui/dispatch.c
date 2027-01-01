#define _POSIX_C_SOURCE 200809L

#include "ui/dispatch.h"
#include "ui/git/discard.h"
#include "ui/lsp/edits.h"
#include "ui/debug.h"
#include "ui/python/python.h"
#include "ui/buffer_search.h"
#include "ide/config_file.h"
#include "platform/path.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#ifdef _WIN32
#include "platform/win32/child.h"
#else
#include <sys/wait.h>
#endif
#include <unistd.h>
#include <wui_tk/platform.h>
#include <yyjson.h>

#ifndef _WIN32
extern char **environ;
#endif

#include "editor/annotations.h"
#include "editor/document.h"
#include "editor/multicursor.h"
#include "editor/position.h"
#include "editor/syntax.h"
#include "editor/text.h"
#include "ide/debug/dap.h"
#include "ide/git.h"
#include "ide/keymap.h"
#include "ide/lsp/lsp.h"
#include "ide/project.h"
#include "ide/search.h"
#include "ide/settings.h"
#include "ide/task/tasks.h"
#include "ide/viewers.h"
#include "terminal/terminal.h"
#include "ui/docking/docking.h"
#include "ui/editor/view.h"
#include "ui/editor/vim.h"
#include "ui/git/blame.h"
#include "ui/modals.h"
#include "ui/panels.h"
#include "ui/recording/controls.h"
#include "ui/terminal/view.h"
#include "ui/theme/theme.h"
#include "ui/viewer_widgets.h"

#ifdef WUI_TK_ENABLE_YASL
#include <yasl/yasl.h>
#endif

/* --- JSON argument helpers --- */

static yyjson_doc *parse_arg_doc(const char *arg_json)
{
    if (!arg_json || !arg_json[0]) {
        return NULL;
    }
    return yyjson_read(arg_json, strlen(arg_json), 0);
}

static bool arg_bool(const char *arg_json, const char *key, bool fallback)
{
    yyjson_doc *doc = parse_arg_doc(arg_json);
    if (!doc) {
        return fallback;
    }
    yyjson_val *root = yyjson_doc_get_root(doc);
    yyjson_val *val = key && yyjson_is_obj(root) ? yyjson_obj_get(root, key) : root;
    bool result = fallback;
    if (val && yyjson_is_bool(val)) {
        result = yyjson_get_bool(val);
    }
    yyjson_doc_free(doc);
    return result;
}

static int64_t arg_int(const char *arg_json, const char *key, int64_t fallback)
{
    yyjson_doc *doc = parse_arg_doc(arg_json);
    if (!doc) {
        return fallback;
    }
    yyjson_val *root = yyjson_doc_get_root(doc);
    yyjson_val *val = key && yyjson_is_obj(root) ? yyjson_obj_get(root, key) : root;
    int64_t result = fallback;
    if (val && yyjson_is_sint(val)) {
        result = yyjson_get_sint(val);
    } else if (val && yyjson_is_uint(val)) {
        uint64_t u = yyjson_get_uint(val);
        if (u <= (uint64_t)INT64_MAX) {
            result = (int64_t)u;
        }
    } else if (val && yyjson_is_real(val)) {
        double d = yyjson_get_real(val);
        if (isfinite(d) && d >= -9223372036854775808.0 && d < 9223372036854775808.0) {
            result = (int64_t)d;
        }
    }
    yyjson_doc_free(doc);
    return result;
}

static bool arg_str(const char *arg_json, const char *key, char *out, size_t cap)
{
    if (!out || cap == 0u) {
        return false;
    }
    out[0] = '\0';
    yyjson_doc *doc = parse_arg_doc(arg_json);
    if (!doc) {
        return false;
    }
    yyjson_val *root = yyjson_doc_get_root(doc);
    yyjson_val *val = key && yyjson_is_obj(root) ? yyjson_obj_get(root, key) : root;
    bool ok = false;
    if (val && yyjson_is_str(val)) {
        const char *s = yyjson_get_str(val);
        size_t len = yyjson_get_len(val);
        if (len >= cap) {
            len = cap - 1u;
        }
        memcpy(out, s, len);
        out[len] = '\0';
        ok = true;
    }
    yyjson_doc_free(doc);
    return ok;
}

static enum editor_severity parse_severity_name(const char *name)
{
    if (!name) {
        return EDITOR_SEVERITY_HINT;
    }
    if (strcasecmp(name, "error") == 0) {
        return EDITOR_SEVERITY_ERROR;
    }
    if (strcasecmp(name, "warning") == 0) {
        return EDITOR_SEVERITY_WARNING;
    }
    if (strcasecmp(name, "info") == 0 || strcasecmp(name, "information") == 0) {
        return EDITOR_SEVERITY_INFO;
    }
    return EDITOR_SEVERITY_HINT;
}

/* Parses Zed's diagnostic severity filter; smaller enum values are more severe. */
static enum editor_severity arg_max_severity_rank(const char *arg_json)
{
    yyjson_doc *doc = parse_arg_doc(arg_json);
    if (!doc) {
        return EDITOR_SEVERITY_HINT;
    }
    enum editor_severity result = EDITOR_SEVERITY_HINT;
    yyjson_val *root = yyjson_doc_get_root(doc);
    yyjson_val *sev = yyjson_is_obj(root) ? yyjson_obj_get(root, "severity") : NULL;
    if (sev && yyjson_is_str(sev)) {
        result = parse_severity_name(yyjson_get_str(sev));
    } else if (sev && yyjson_is_obj(sev)) {
        yyjson_val *min_v = yyjson_obj_get(sev, "min");
        if (min_v && yyjson_is_str(min_v)) {
            result = parse_severity_name(yyjson_get_str(min_v));
        }
    }
    yyjson_doc_free(doc);
    return result;
}

/* --- Small UI, clipboard, and path helpers --- */

static void invalidate_widget(wui_tk_widget *w)
{
    if (w) {
        wui_tk_widget_invalidate_flags(w, WUI_TK_WIDGET_INVALIDATE_PAINT);
    }
}

static void refresh_caret(wsap_ide *ide, wsap_editor_view *ev, bool edited)
{
    wsap_editor_vim_follow(ev, edited);
    wsap_caret_reset(&ev->caret);
    wsap_editor_view_scroll_to_caret(ev);
    invalidate_widget(&ev->widget);
    if (ide) {
        wsap_ide_update_editor_status(ide);
    }
}

static void refresh_editor(wsap_ide *ide, wsap_editor_view *ev)
{
    if (ev) refresh_caret(ide, ev, false);
}

void wsap_dispatch_refresh_edit(wsap_ide *ide, wsap_editor_view *ev)
{
    if (!ev) {
        return;
    }
    wsap_editor_view_reparse(ev, false);
    bool notified = wsap_editor_view_notify_change(ev);
    refresh_caret(notified ? NULL : ide, ev, true);
}

static void copy_text_to_clipboard(wsap_ide *ide, const char *text)
{
    if (!ide || !text || !text[0]) {
        return;
    }
#ifdef WUI_TK_ENABLE_YASL
    if (ide->window) {
        wui_tk_yasl_window_copy(ide->window, WUI_TK_YASL_CLIPBOARD, text);
    }
#endif
}

void wsap_dispatch_copy_text(void *ud, const char *text)
{
    copy_text_to_clipboard(ud, text);
}

static const char *active_file_path(const wsap_ide *ide)
{
    const wsap_tab *tab = wsap_ide_active_tab(ide);
    if (tab && tab->path && tab->path[0]) {
        return tab->path;
    }
    const wsap_editor_view *ev = wsap_ide_active_editor(ide);
    if (ev && ev->doc) {
        const char *p = editor_document_path(ev->doc);
        if (p && p[0]) {
            return p;
        }
    }
    return NULL;
}

static const char *primary_root_path(const wsap_ide *ide)
{
    if (!ide || !ide->project || wsap_project_root_count(ide->project) == 0u) {
        return NULL;
    }
    return wsap_project_root_path(ide->project, 0u);
}

static const char *path_relative_to(const char *path, const char *base)
{
    if (!path || !base || !base[0]) {
        return path;
    }
    size_t blen = strlen(base);
    while (blen > 1 && base[blen - 1] == '/') --blen;
    if (strncmp(path, base, blen) == 0) {
        const char *rel = path + blen;
        if (*rel == '\0') {
            return ".";
        }
        if (*rel == '/' || (blen == 1 && *base == '/')) {
            while (*rel == '/') {
                rel++;
            }
            return rel;
        }
    }
    return path;
}

static const char *relative_file_path(const wsap_ide *ide, const char *path)
{
    const char *rel = wsap_project_relative_path(ide->project, path, NULL);
    return rel ? rel : path_relative_to(path, ide->git ? wsap_git_workdir(ide->git) : NULL);
}

void wsap_dispatch_copy_path(wsap_ide *ide, const char *path, bool relative)
{
    if (!ide || !path || !*path) return;
    if (relative) path = relative_file_path(ide, path);
    copy_text_to_clipboard(ide, path);
    wsap_ide_show_toast(ide, path, NULL);
}

static void copy_location(wsap_ide *ide, const char *path, uint32_t first,
                          uint32_t last, uint32_t column)
{
    path = relative_file_path(ide, path);
    size_t cap = strlen(path) + 24;
    char *location = malloc(cap);
    if (!location) return;
    if (column) snprintf(location, cap, "%s:%u:%u", path, first, column);
    else if (first != last) snprintf(location, cap, "%s:%u-%u", path, first, last);
    else snprintf(location, cap, "%s:%u", path, first);
    wsap_dispatch_copy_path(ide, location, false);
    free(location);
}

void wsap_dispatch_copy_diagnostic(wsap_ide *ide, bool location, const char *message,
                                   const char *path, uint32_t line, uint32_t column)
{
    if (!ide) return;
    if (location) {
        if (path && *path) copy_location(ide, path, line, line, column);
        else wsap_ide_show_toast(ide, "Save the file to copy its location", NULL);
    } else if (message && *message) {
        copy_text_to_clipboard(ide, message);
        wsap_ide_show_toast(ide, message, NULL);
    } else {
        wsap_ide_show_toast(ide, "The diagnostic has no message", NULL);
    }
}

void wsap_dispatch_copy_file_location(wsap_ide *ide, const wsap_tab *tab)
{
    if (!ide || !tab || !tab->editor || !tab->editor->doc || !tab->path || !*tab->path) {
        wsap_ide_show_toast(ide, "Open a saved file to copy its location", NULL);
        return;
    }
    const struct wsap_cursor *cursor = wsap_cursors_primary_const(&tab->editor->cursors);
    const struct editor_text *text = editor_document_text(tab->editor->doc);
    uint32_t first, last;
    if (!cursor || !wsap_cursor_line_range(text, *cursor, &first, &last)) return;
    copy_location(ide, tab->path, first + 1, last + 1, 0);
}

static void parent_dir_of(const char *path, char *out, size_t cap)
{
    if (!out || cap == 0u) {
        return;
    }
    out[0] = '\0';
    if (!path || !path[0]) {
        return;
    }
    const char *slash = wsap_last_path_sep(path);
    if (!slash) {
        snprintf(out, cap, ".");
        return;
    }
    size_t len = (size_t)(slash - path);
    if (len == 0u) {
        snprintf(out, cap, "%c", *slash);
        return;
    }
    if (wsap_drive_path(path) && len == 2u) {
        len = 3u;
    }
    if (len >= cap) {
        len = cap - 1u;
    }
    memcpy(out, path, len);
    out[len] = '\0';
}

static void jump_editor_to_line(wsap_ide *ide, wsap_editor_view *ev, uint32_t line)
{
    if (!ev || !ev->doc) {
        return;
    }
    struct editor_line li;
    if (editor_text_line(editor_document_text(ev->doc), line, &li)) {
        wsap_cursors_snapshot_push(&ev->cursors);
        wsap_cursors_set(&ev->cursors, li.start, li.start);
        refresh_editor(ide, ev);
    }
}

static int dock_step(const char *arg_json)
{
    int64_t px = arg_int(arg_json, "px", 40);
    return px > 0 ? wui_tk_sat_i32(px) : 40;
}

static void zoom_font(wsap_ide *ide, wsap_action_id id, bool persist)
{
    float delta = 0;
    switch (id) {
    case WSAP_ACT_ZED_DECREASE_BUFFER_FONT_SIZE:
    case WSAP_ACT_ZED_DECREASE_UI_FONT_SIZE: delta = -1; break;
    case WSAP_ACT_ZED_INCREASE_BUFFER_FONT_SIZE:
    case WSAP_ACT_ZED_INCREASE_UI_FONT_SIZE: delta = 1; break;
    default: break;
    }
    if (id == WSAP_ACT_ZED_DECREASE_UI_FONT_SIZE || id == WSAP_ACT_ZED_INCREASE_UI_FONT_SIZE ||
        id == WSAP_ACT_ZED_RESET_UI_FONT_SIZE) {
        wsap_settings_zoom_ui(&ide->settings, delta);
        wsap_ide_refresh_style(ide);
    } else {
        if (ide->focus_part == WSAP_FOCUS_TERMINAL)
            wsap_settings_zoom_terminal(&ide->settings, delta);
        else
            wsap_settings_zoom_buffer(&ide->settings, delta);
        wsap_ide_sync_fonts(ide);
    }
    wsap_panels_refresh_settings(ide);
    if (persist && !ide->headless && !wsap_ide_save_settings(ide))
        wsap_ide_show_toast(ide, "Could not save the font size", NULL);
}

static void apply_syntax_selection(wsap_ide *ide, wsap_editor_view *ev,
                                   uint32_t s, uint32_t e)
{
    wsap_cursors_snapshot_push(&ev->cursors);
    wsap_cursors_set(&ev->cursors, s, e);
    refresh_editor(ide, ev);
}

/* --- Folding helpers --- */

static void unfold_matching_lines(wsap_editor_view *ev, uint32_t lo, uint32_t hi,
                                  bool contained_only)
{
    if (ev && editor_folds_remove(ev->folds, lo, hi, contained_only))
        invalidate_widget(&ev->widget);
}

static bool find_enclosing_syntax_fold(struct wsap_syntax *syn, uint32_t line,
                                       struct wsap_syntax_fold *out)
{
    uint32_t end = line < UINT32_MAX ? line + 1u : line;
    struct wsap_syntax_outline outline = wsap_syntax_outline_for_lines(syn, line, end);
    const struct wsap_syntax_fold *sfolds = outline.folds;
    bool found = false;
    uint32_t best_span = UINT32_MAX;
    for (size_t i = 0u; i < outline.fold_count; i++) {
        if (sfolds[i].start_line <= line && sfolds[i].end_line >= line &&
            sfolds[i].end_line > sfolds[i].start_line) {
            uint32_t span = sfolds[i].end_line - sfolds[i].start_line;
            if (span < best_span) {
                best_span = span;
                *out = sfolds[i];
                found = true;
            }
        }
    }
    return found;
}

static void fold_recursive_at_caret(wsap_editor_view *ev)
{
    if (!ev || !ev->folds || !ev->syntax) {
        return;
    }
    struct wsap_syntax_fold enc;
    if (!find_enclosing_syntax_fold(ev->syntax, wsap_editor_view_cursor_line(ev), &enc)) {
        return;
    }
    uint32_t end = enc.end_line < UINT32_MAX ? enc.end_line + 1u : enc.end_line;
    struct wsap_syntax_outline outline =
        wsap_syntax_outline_for_lines(ev->syntax, enc.start_line, end);
    const struct wsap_syntax_fold *sfolds = outline.folds;
    for (size_t i = 0u; i < outline.fold_count; i++) {
        if (sfolds[i].start_line >= enc.start_line &&
            sfolds[i].end_line <= enc.end_line &&
            sfolds[i].end_line > sfolds[i].start_line) {
            editor_folds_add(ev->folds, sfolds[i].start_line, sfolds[i].end_line, NULL);
        }
    }
    wsap_editor_view_folded(ev);
}

static void unfold_recursive_at_caret(wsap_editor_view *ev)
{
    if (!ev || !ev->folds || !ev->syntax) {
        return;
    }
    struct wsap_syntax_fold enc;
    if (find_enclosing_syntax_fold(ev->syntax, wsap_editor_view_cursor_line(ev), &enc)) {
        unfold_matching_lines(ev, enc.start_line, enc.end_line, true);
    } else {
        uint32_t ln = wsap_editor_view_cursor_line(ev);
        unfold_matching_lines(ev, ln, ln, false);
    }
}

/* --- LSP completion, code action, and signature caches --- */

typedef struct command_origin {
    uint64_t tab_id, revision, head, anchor, session_id;
    int64_t request_id;
} command_origin;

typedef struct dispatch_state {
    wsap_ide *ide;
    command_origin completion, lookup, signature, rename, code_actions, breakpoint;
    bool comp_explicit;
    wsap_lsp_workspace_edit *ca_edits;
    size_t ca_count;
    struct {
        uint64_t session_id;
        int64_t id;
    } ca_pending[2];
    char **sig_labels, **sig_docs;
    size_t sig_count, sig_active;
    uint32_t bp_line;
    bool bp_condition;
} dispatch_state;

static command_origin capture_origin(const wsap_ide *ide, int64_t request_id)
{
    wsap_tab *tab = wsap_ide_active_tab(ide);
    if (!tab || !tab->editor) return (command_origin){0};
    const struct wsap_cursor *cursor = wsap_cursors_primary_const(&tab->editor->cursors);
    return (command_origin){
        .tab_id = tab->id,
        .revision = editor_document_revision(tab->editor->doc),
        .head = cursor ? cursor->head : 0,
        .anchor = cursor ? cursor->anchor : 0,
        .session_id = wsap_lsp_client_session_id(ide->lsp),
        .request_id = request_id,
    };
}

static bool origin_current(const wsap_ide *ide, command_origin origin)
{
    command_origin active = capture_origin(ide, 0);
    bool current_session = origin.session_id == active.session_id ||
        (origin.session_id && origin.session_id == wsap_lsp_client_session_id(ide->lsp_aux));
    return origin.tab_id && origin.tab_id == active.tab_id && origin.revision == active.revision &&
           current_session && origin.head == active.head && origin.anchor == active.anchor;
}

static bool take_reply(wsap_ide *ide, command_origin *origin, const wsap_lsp_response *resp)
{
    if (!resp || origin->request_id <= 0 || origin->request_id != resp->id ||
        origin->session_id != resp->session_id) return false;
    origin->request_id = 0;
    return ide->modal_kind == WSAP_MODAL_NONE && ide->focus_part == WSAP_FOCUS_EDITOR &&
           origin_current(ide, *origin);
}

static bool clone_workspace_edit(const wsap_lsp_workspace_edit *src,
                                 wsap_lsp_workspace_edit *dst)
{
    memset(dst, 0, sizeof(*dst));
    if (!src || src->entry_count == 0u || !src->entries) {
        return true;
    }
    dst->entries = calloc(src->entry_count, sizeof(*dst->entries));
    if (!dst->entries) {
        return false;
    }
    dst->entry_count = src->entry_count;
    for (size_t i = 0u; i < src->entry_count; i++) {
        const wsap_lsp_workspace_edit_entry *se = &src->entries[i];
        wsap_lsp_workspace_edit_entry *de = &dst->entries[i];
        de->uri = se->uri ? strdup(se->uri) : NULL;
        if (se->uri && !de->uri) {
            wsap_lsp_workspace_edit_clear(dst);
            return false;
        }
        if (se->edit_count > 0u && se->edits) {
            de->edits = calloc(se->edit_count, sizeof(*de->edits));
            if (!de->edits) {
                wsap_lsp_workspace_edit_clear(dst);
                return false;
            }
            de->edit_count = se->edit_count;
            for (size_t j = 0u; j < se->edit_count; j++) {
                de->edits[j].range = se->edits[j].range;
                if (se->edits[j].new_text) {
                    de->edits[j].new_text = strdup(se->edits[j].new_text);
                    if (!de->edits[j].new_text) {
                        wsap_lsp_workspace_edit_clear(dst);
                        return false;
                    }
                }
            }
        }
    }
    return true;
}

static void clear_code_action_cache(dispatch_state *slot)
{
    if (!slot) {
        return;
    }
    for (size_t i = 0u; i < slot->ca_count; i++) {
        wsap_lsp_workspace_edit_clear(&slot->ca_edits[i]);
    }
    free(slot->ca_edits);
    slot->ca_edits = NULL;
    slot->ca_count = 0u;
    slot->code_actions = (command_origin){0};
    memset(slot->ca_pending, 0, sizeof(slot->ca_pending));
}

static void clear_signature_cache(dispatch_state *slot)
{
    if (!slot) {
        return;
    }
    for (size_t i = 0u; i < slot->sig_count; i++) {
        free(slot->sig_labels[i]);
        free(slot->sig_docs[i]);
    }
    free(slot->sig_labels);
    free(slot->sig_docs);
    slot->sig_labels = NULL;
    slot->sig_docs = NULL;
    slot->sig_count = 0u;
    slot->sig_active = 0u;
    slot->signature = (command_origin){0};
}

void wsap_dispatch_cleanup_ide(wsap_ide *ide)
{
    if (!ide || !ide->dispatch) return;
    dispatch_state *slot = ide->dispatch;
    ide->dispatch = NULL;
    clear_code_action_cache(slot);
    clear_signature_cache(slot);
    free(slot);
}

static dispatch_state *dispatch_cache_for(wsap_ide *ide)
{
    if (!ide) return NULL;
    if (!ide->dispatch) {
        ide->dispatch = calloc(1, sizeof(*ide->dispatch));
        if (ide->dispatch) ide->dispatch->ide = ide;
    }
    return ide->dispatch;
}

void wsap_dispatch_cancel_lookups(wsap_ide *ide)
{
    dispatch_state *state = ide ? ide->dispatch : NULL;
    if (!state) return;
    state->completion = state->lookup = (command_origin){0};
    memset(state->ca_pending, 0, sizeof(state->ca_pending));
}

void wsap_dispatch_invalidate_tab(wsap_ide *ide, const wsap_tab *tab)
{
    dispatch_state *state = ide ? ide->dispatch : NULL;
    if (!state || !tab) return;
    if (state->lookup.tab_id == tab->id) state->lookup = (command_origin){0};
    if (state->completion.tab_id == tab->id) state->completion = (command_origin){0};
    if (state->rename.tab_id == tab->id) state->rename = (command_origin){0};
    if (state->breakpoint.tab_id == tab->id) state->breakpoint = (command_origin){0};
    if (state->signature.tab_id == tab->id) clear_signature_cache(state);
    if (state->code_actions.tab_id == tab->id) clear_code_action_cache(state);
}

static bool is_ident_byte(unsigned char c)
{
    return isalnum(c) || c == '_';
}

static void completion_span(wsap_editor_view *ev, bool replace, uint64_t *start, uint64_t *end)
{
    const struct editor_text *text = editor_document_text(ev->doc);
    const struct wsap_cursor *cursor = wsap_cursors_primary_const(&ev->cursors);
    uint64_t head = cursor ? cursor->head : 0;
    *start = *end = head;
    char ch;
    while (*start && editor_text_copy(text, *start - 1, 1, &ch) == 1 &&
           is_ident_byte((unsigned char)ch)) --*start;
    while (replace && *end < editor_text_length(text) &&
           editor_text_copy(text, *end, 1, &ch) == 1 && is_ident_byte((unsigned char)ch)) ++*end;
}

static void popup_accept_cb(void *ud, enum wsap_popup_mode mode,
                            const struct wsap_popup_item *item, bool replace_word)
{
    wsap_ide *ide = ud;
    wsap_editor_view *ev = wsap_ide_active_editor(ide);
    if (!ev || !ev->doc || ev->read_only || !item) return;
    if (mode == WSAP_POPUP_COMPLETIONS) {
        if (!item->label) return;
        uint64_t start, end;
        completion_span(ev, replace_word, &start, &end);
        struct editor_replacement edit = {start, end - start, item->label, strlen(item->label)};
        if (editor_document_replace_many(ev->doc, &edit, 1)) {
            wsap_cursors_set(&ev->cursors, start + edit.length, start + edit.length);
            wsap_dispatch_refresh_edit(ide, ev);
        }
        return;
    }
    if (mode == WSAP_POPUP_CODE_ACTIONS) {
        dispatch_state *slot = dispatch_cache_for(ide);
        if (!slot || item->user_index < 0 ||
            (size_t)item->user_index >= slot->ca_count) {
            return;
        }
        if (ev != wsap_ide_active_editor(ide) || !origin_current(ide, slot->code_actions)) {
            clear_code_action_cache(slot);
            wsap_ide_show_toast(ide, "Code action is stale; reopen to refresh", NULL);
            return;
        }
        wsap_lsp_workspace_edit edit = slot->ca_edits[item->user_index];
        memset(&slot->ca_edits[item->user_index], 0, sizeof(edit));
        if (edit.entry_count > 0u) {
            wsap_apply_code_action(ide, &edit);
        } else {
            wsap_ide_show_toast(ide, "Code action has no workspace edit", NULL);
        }
        wsap_lsp_workspace_edit_clear(&edit);
        clear_code_action_cache(slot);
    }
}

/* --- Word completion helper (no LSP fallback) --- */

static void show_word_completions(wsap_ide *ide, wsap_editor_view *ev)
{
    if (!ev || !ev->doc) {
        return;
    }
    size_t len = 0u;
    char *text = editor_text_dup(editor_document_text(ev->doc), &len);
    if (!text) {
        return;
    }
    const struct wsap_cursor *pc = wsap_cursors_primary_const(&ev->cursors);
    size_t head = pc ? (size_t)pc->head : 0u;
    if (head > len) {
        head = len;
    }
    size_t pstart = head;
    while (pstart > 0u && is_ident_byte((unsigned char)text[pstart - 1u])) {
        pstart--;
    }
    size_t plen = head - pstart;
    struct wsap_popup_item items[32];
    char words[32][64];
    size_t seen = 0u;
    size_t i = 0u;
    while (i < len && seen < 32u) {
        while (i < len && !is_ident_byte((unsigned char)text[i])) {
            i++;
        }
        size_t ws = i;
        while (i < len && is_ident_byte((unsigned char)text[i])) {
            i++;
        }
        size_t wlen = i - ws;
        if (wlen <= plen || wlen == 0u || wlen > 63u) {
            continue;
        }
        if (plen > 0u && memcmp(text + ws, text + pstart, plen) != 0) {
            continue;
        }
        if (ws == pstart) {
            continue;
        }
        char *word = words[seen];
        memcpy(word, text + ws, wlen);
        word[wlen] = '\0';
        bool dup = false;
        for (size_t j = 0u; j < seen; j++) {
            if (strcmp(items[j].label, word) == 0) {
                dup = true;
                break;
            }
        }
        if (dup) {
            continue;
        }
        items[seen] = (struct wsap_popup_item){.label = word, .detail = "word", .user_index = (int32_t)seen};
        seen++;
    }
    free(text);
    if (seen > 0u) {
        wsap_editor_view_show_items(ev, WSAP_POPUP_COMPLETIONS, items, seen,
                                    popup_accept_cb, ide);
    } else {
        wsap_ide_show_toast(ide, "No word completions found", NULL);
    }
}

/* --- LSP helpers and response callbacks --- */

static const char *active_lang_name(const wsap_editor_view *ev)
{
    if (!ev || !ev->syntax) {
        return "Plain Text";
    }
    return wsap_lang_name(wsap_syntax_lang(ev->syntax));
}

static bool lsp_ready_or_toast(wsap_ide *ide, const wsap_editor_view *ev)
{
    if (ide->lsp && wsap_lsp_is_alive(ide->lsp)) {
        return true;
    }
    char msg[160];
    snprintf(msg, sizeof(msg), "No active language server for %s", active_lang_name(ev));
    wsap_ide_show_toast(ide, msg, NULL);
    return false;
}

static bool active_lsp_pos(const wsap_editor_view *ev, char **out_uri,
                           wsap_lsp_position *out_pos)
{
    if (!ev || !ev->doc) {
        return false;
    }
    const char *path = editor_document_path(ev->doc);
    if (!path || !path[0]) {
        return false;
    }
    char *uri = wsap_lsp_path_to_uri(path);
    if (!uri) {
        return false;
    }
    const struct wsap_cursor *pc = wsap_cursors_primary_const(&ev->cursors);
    struct editor_position ep = { 0 };
    if (!editor_text_position(editor_document_text(ev->doc),
                              pc ? pc->head : 0u, EDITOR_COLUMN_UTF16, &ep)) {
        free(uri);
        return false;
    }
    *out_uri = uri;
    out_pos->line = ep.line;
    out_pos->character = ep.character;
    return true;
}

static bool active_lsp_range(const wsap_editor_view *ev, char **out_uri,
                             wsap_lsp_range *out_range)
{
    if (!ev || !ev->doc) {
        return false;
    }
    const char *path = editor_document_path(ev->doc);
    if (!path || !path[0]) {
        return false;
    }
    char *uri = wsap_lsp_path_to_uri(path);
    if (!uri) {
        return false;
    }
    const struct wsap_cursor *pc = wsap_cursors_primary_const(&ev->cursors);
    uint64_t s = pc ? wsap_cursor_start(*pc) : 0u;
    uint64_t e = pc ? wsap_cursor_end(*pc) : 0u;
    if (s == e) {
        struct editor_line li;
        uint32_t ln = wsap_editor_view_cursor_line(ev);
        if (editor_text_line(editor_document_text(ev->doc), ln, &li)) {
            s = li.start;
            e = li.start + li.length;
        }
    }
    struct editor_position ps = { 0 }, pe = { 0 };
    editor_text_position(editor_document_text(ev->doc), s, EDITOR_COLUMN_UTF16, &ps);
    editor_text_position(editor_document_text(ev->doc), e, EDITOR_COLUMN_UTF16, &pe);
    *out_uri = uri;
    out_range->start = (wsap_lsp_position){ ps.line, ps.character };
    out_range->end = (wsap_lsp_position){ pe.line, pe.character };
    return true;
}

static void preview_code_action_cb(void *ud, const struct wsap_popup_item *item,
                                   struct wsap_change_preview *out)
{
    wsap_ide *ide = ud;
    dispatch_state *slot = dispatch_cache_for(ide);
    const wsap_editor_view *ev = wsap_ide_active_editor(ide);
    if (!slot || !ev || item->user_index < 0 || (size_t)item->user_index >= slot->ca_count) return;
    const wsap_lsp_workspace_edit *edit = &slot->ca_edits[item->user_index];
    wsap_preview_code_action(ide, ev, edit, out);
}

struct completion_popup {
    wsap_ide *ide;
    command_origin origin;
    wsap_lsp_completions *list;
    uint64_t text_revision;
};

static void close_completions(void *data)
{
    struct completion_popup *popup = data;
    wsap_lsp_completions_release(popup->list);
    free(popup);
}

static bool normalize_line_endings(wsap_lsp_text_edit *edits, size_t count, bool crlf)
{
    for (size_t i = 0; i < count; ++i) {
        char *s = edits[i].new_text;
        if (!s) continue;
        if (!crlf) {
            size_t r = 0, w = 0;
            for (; s[r]; ++r) {
                if (s[r] == '\r' && s[r + 1] == '\n') continue;
                s[w++] = s[r];
            }
            s[w] = '\0';
            continue;
        }
        size_t extra = 0;
        for (size_t j = 0; s[j]; ++j)
            if (s[j] == '\n' && (!j || s[j - 1] != '\r')) ++extra;
        if (!extra) continue;
        size_t length = strlen(s);
        if (extra >= SIZE_MAX - length) return false;
        char *converted = malloc(length + extra + 1);
        if (!converted) return false;
        size_t n = 0;
        for (size_t j = 0; j < length; ++j) {
            if (s[j] == '\n' && (!j || s[j - 1] != '\r')) converted[n++] = '\r';
            converted[n++] = s[j];
        }
        converted[n] = '\0';
        free(edits[i].new_text);
        edits[i].new_text = converted;
    }
    return true;
}

/* A filtered candidate can outlive its request while the user types the rest
 * of the same ASCII name. Other edits require a new response. */
static bool completion_current(const struct completion_popup *popup, const struct editor_text *text,
                               uint64_t start, uint32_t *added)
{
    command_origin old = popup->origin;
    if (origin_current(popup->ide, old)) return true;
    command_origin now = capture_origin(popup->ide, 0);
    struct editor_text_change change;
    if (old.tab_id != now.tab_id || old.session_id != now.session_id ||
        old.anchor != old.head || now.anchor != now.head || now.head <= old.head ||
        start > old.head || now.head - old.head > INT32_MAX ||
        !editor_text_change_since(text, popup->text_revision, &change) ||
        change.start != old.head || change.old_end != old.head || change.new_end != now.head)
        return false;
    *added = (uint32_t)(now.head - old.head);
    return true;
}

static void accept_completion(void *data, enum wsap_popup_mode mode,
                              const struct wsap_popup_item *item, bool replace)
{
    struct completion_popup *popup = data;
    wsap_ide *ide = popup->ide;
    wsap_editor_view *ev = wsap_ide_active_editor(ide);
    if (mode != WSAP_POPUP_COMPLETIONS || !ev || !ev->doc || ev->read_only || !item) return;
    const struct editor_text *text = editor_document_text(ev->doc);
    uint64_t start, end;
    completion_span(ev, replace, &start, &end);
    uint32_t added = 0;
    if (!completion_current(popup, text, start, &added)) {
        wsap_ide_show_toast(ide, "The completion is out of date", NULL);
        return;
    }
    struct editor_position first, last;
    if (!editor_text_position(text, start, EDITOR_COLUMN_UTF16, &first) ||
        !editor_text_position(text, end, EDITOR_COLUMN_UTF16, &last)) return;
    if (added > last.character) return;
    wsap_lsp_range fallback = {{first.line, first.character}, {last.line, last.character - added}};
    size_t count = 0, used = 0;
    uint64_t caret = popup->origin.head + added;
    wsap_lsp_text_edit *edits = wsap_lsp_completion_edits(popup->list, item->user_index,
                                                          fallback, replace, &count);
    if (added && edits) {
        uint32_t column = first.character + (uint32_t)(popup->origin.head - start);
        for (size_t i = 0; i < count; ++i) {
            wsap_lsp_range *r = &edits[i].range;
            if (i + 1 == count) {
                if (r->end.line == first.line && r->end.character >= column) r->end.character += added;
            } else if (r->start.line == first.line && r->start.character >= column) {
                r->start.character += added;
                if (r->end.line == first.line) r->end.character += added;
            }
        }
    }
    struct editor_replacement *items = NULL;
    if (edits && normalize_line_endings(edits, count, editor_text_line_ending(text) == EDITOR_LINE_CRLF))
        items = wsap_lsp_plan_edits(text, edits, count, &used, &caret);
    if (items && (!used || editor_document_replace_many(ev->doc, items, used))) {
        wsap_cursors_set(&ev->cursors, caret, caret);
        wsap_dispatch_refresh_edit(ide, ev);
    } else {
        wsap_ide_show_toast(ide, "Cannot apply this completion to the current text", NULL);
    }
    free(items);
    wsap_lsp_text_edits_free(edits, count);
}

static void lsp_completion_cb(const wsap_lsp_response *resp, void *ud)
{
    wsap_ide *ide = ud;
    dispatch_state *slot = dispatch_cache_for(ide);
    if (!slot || !take_reply(ide, &slot->completion, resp)) return;
    wsap_editor_view *ev = wsap_ide_active_editor(ide);
    size_t count = resp->has_error ? 0 : resp->completion_count;
    struct wsap_popup_item *items = count ? calloc(count, sizeof(*items)) : NULL;
    size_t shown = 0;
    for (size_t i = 0; items && i < count; ++i) {
        wsap_lsp_completion_item entry;
        if (!wsap_lsp_completion_at(resp->completions, i, &entry)) continue;
        const char *detail = entry.detail;
        if (detail) detail += strspn(detail, " \t");
        if ((!detail || !*detail) && entry.has_additional_edits) detail = "Additional edits";
        items[shown++] = (struct wsap_popup_item){
            .label = entry.label, .detail = detail, .filter_text = entry.filter_text,
            .kind = entry.kind, .user_index = (int32_t)i,
        };
    }
    struct completion_popup *popup = shown ? malloc(sizeof(*popup)) : NULL;
    if (!popup) {
        free(items);
        wsap_editor_view_popup_dismiss(ev);
        if (slot->comp_explicit)
            wsap_ide_show_toast(ide, resp->has_error ? "Completion error" : "No completions", NULL);
        return;
    }
    *popup = (struct completion_popup){
        .ide = ide, .origin = slot->completion,
        .list = wsap_lsp_completions_retain(resp->completions),
        .text_revision = editor_text_revision(editor_document_text(ev->doc)),
    };
    wsap_editor_view_take_items(ev, WSAP_POPUP_COMPLETIONS, items, shown,
                                accept_completion, popup, close_completions);
}

void wsap_dispatch_trigger_completion(struct wsap_ide *ide, char trigger_char,
                                      bool explicit_req)
{
    (void)trigger_char;
    if (!ide) {
        return;
    }
    wsap_editor_view *ev = wsap_ide_active_editor(ide);
    if (!ev || !ev->doc || ev->read_only) {
        return;
    }
    if (explicit_req) {
        if (!lsp_ready_or_toast(ide, ev)) {
            return;
        }
    } else if (!ide->lsp || !ide->lsp_initialized || !wsap_lsp_is_alive(ide->lsp)) {
        return;
    }
    dispatch_state *slot = dispatch_cache_for(ide);
    if (!slot) {
        return;
    }
    if (!explicit_req && slot->completion.request_id > 0 &&
        origin_current(ide, slot->completion)) return;
    char *uri = NULL;
    wsap_lsp_position pos = { 0 };
    if (!active_lsp_pos(ev, &uri, &pos)) {
        return;
    }
    if (explicit_req) wsap_dispatch_cancel_lookups(ide);
    int64_t req_id = wsap_lsp_completion(ide->lsp, uri, pos, lsp_completion_cb, ide);
    free(uri);
    slot->completion = capture_origin(ide, req_id);
    slot->comp_explicit = explicit_req;
}

static void lsp_hover_cb(const wsap_lsp_response *resp, void *ud)
{
    wsap_ide *ide = ud;
    wsap_editor_view *ev = wsap_ide_active_editor(ide);
    if (!ide || !ide->dispatch || !take_reply(ide, &ide->dispatch->lookup, resp)) return;
    if (resp->has_error || !resp->hover.markdown || !resp->hover.markdown[0]) {
        wsap_ide_show_toast(ide, "No hover information", NULL);
        return;
    }
    wsap_editor_view_set_popup(ev, "Hover", NULL, resp->hover.markdown, true);
}

static void show_cached_signature(dispatch_state *slot)
{
    if (!slot || !slot->sig_count || !origin_current(slot->ide, slot->signature)) {
        return;
    }
    if (slot->sig_active >= slot->sig_count) {
        slot->sig_active = 0u;
    }
    char title[64];
    if (slot->sig_count > 1u) {
        snprintf(title, sizeof(title), "Signature Help (%zu/%zu)",
                 slot->sig_active + 1u, slot->sig_count);
    } else {
        snprintf(title, sizeof(title), "Signature Help");
    }
    const char *label = slot->sig_labels[slot->sig_active]
        ? slot->sig_labels[slot->sig_active] : "";
    wsap_editor_view_set_popup(wsap_ide_active_editor(slot->ide), title, label,
                               slot->sig_docs[slot->sig_active], true);
}

static void lsp_signature_cb(const wsap_lsp_response *resp, void *ud)
{
    wsap_ide *ide = ud;
    dispatch_state *slot = ide ? ide->dispatch : NULL;
    if (!slot || !take_reply(ide, &slot->lookup, resp)) return;
    if (resp->has_error || resp->signature_help.signature_count == 0u) {
        clear_signature_cache(slot);
        wsap_ide_show_toast(ide, "No signature help", NULL);
        return;
    }
    clear_signature_cache(slot);
    size_t count = resp->signature_help.signature_count;
    slot->sig_labels = calloc(count, sizeof(*slot->sig_labels));
    slot->sig_docs = calloc(count, sizeof(*slot->sig_docs));
    if (!slot->sig_labels || !slot->sig_docs) {
        clear_signature_cache(slot);
        return;
    }
    slot->sig_count = count;
    for (size_t i = 0u; i < count; i++) {
        const wsap_lsp_signature_info *sig = &resp->signature_help.signatures[i];
        slot->sig_labels[i] = strdup(sig->label ? sig->label : "");
        slot->sig_docs[i] = (sig->documentation && sig->documentation[0])
            ? strdup(sig->documentation) : NULL;
    }
    int idx = resp->signature_help.active_signature;
    slot->sig_active = (idx >= 0 && (size_t)idx < count) ? (size_t)idx : 0u;
    slot->signature = capture_origin(ide, 0);
    show_cached_signature(slot);
}

static void lsp_location_cb_impl(const wsap_lsp_response *resp, wsap_ide *ide, bool split)
{
    if (!ide || !ide->dispatch || !take_reply(ide, &ide->dispatch->lookup, resp)) return;
    if (resp->has_error || resp->location_count == 0u) {
        wsap_ide_show_toast(ide, resp->has_error ? "LSP navigation failed" : "No locations found", NULL);
        return;
    }
    char *path = wsap_lsp_uri_to_path(resp->locations[0].uri);
    if (path) {
        if (split) wsap_ide_open_file_beside(ide, path, &resp->locations[0].range.start);
        else wsap_ide_open_lsp_location(ide, path, resp->locations[0].range.start);
        free(path);
    }
    if (resp->location_count > 1u) {
        char msg[96];
        snprintf(msg, sizeof(msg), "%zu locations found (jumped to first)",
                 resp->location_count);
        wsap_ide_show_toast(ide, msg, NULL);
    }
}

static void lsp_location_cb(const wsap_lsp_response *resp, void *ud)
{
    lsp_location_cb_impl(resp, (wsap_ide *)ud, false);
}

static void lsp_location_split_cb(const wsap_lsp_response *resp, void *ud)
{
    lsp_location_cb_impl(resp, (wsap_ide *)ud, true);
}

static void lsp_references_cb(const wsap_lsp_response *resp, void *ud)
{
    wsap_ide *ide = ud;
    if (!ide || !ide->dispatch || !take_reply(ide, &ide->dispatch->lookup, resp)) return;
    if (resp->has_error) {
        wsap_ide_show_toast(ide, "LSP references request failed", NULL);
        return;
    }
    if (resp->location_count == 0u || !resp->locations) {
        wsap_ide_show_toast(ide, "No references found", NULL);
        return;
    }
    wsap_modals_open_references(ide, resp->locations, resp->location_count);
}

void wsap_dispatch_definition_at(wsap_ide *ide, wsap_lsp_client *client, const char *uri,
                                  wsap_lsp_position pos)
{
    dispatch_state *state = dispatch_cache_for(ide);
    if (!state || !client || !uri) return;
    wsap_dispatch_cancel_lookups(ide);
    int64_t id = wsap_lsp_definition(client, uri, pos, lsp_location_cb, ide);
    state->lookup = capture_origin(ide, id);
    state->lookup.session_id = wsap_lsp_client_session_id(client);
}

static void request_lookup(wsap_ide *ide, wsap_action_id action)
{
    wsap_editor_view *ev = wsap_ide_active_editor(ide);
    dispatch_state *state = dispatch_cache_for(ide);
    char *uri = NULL;
    wsap_lsp_position pos;
    if (!ev || !state || !lsp_ready_or_toast(ide, ev) || !active_lsp_pos(ev, &uri, &pos)) return;
    wsap_dispatch_cancel_lookups(ide);
    bool split = action == WSAP_ACT_EDITOR_GO_TO_DEFINITION_SPLIT ||
                 action == WSAP_ACT_EDITOR_GO_TO_DECLARATION_SPLIT ||
                 action == WSAP_ACT_EDITOR_GO_TO_TYPE_DEFINITION_SPLIT;
    wsap_lsp_response_cb location = split ? lsp_location_split_cb : lsp_location_cb;
    int64_t id = 0;
    switch (action) {
    case WSAP_ACT_EDITOR_HOVER:
        id = wsap_lsp_hover(ide->lsp, uri, pos, lsp_hover_cb, ide);
        break;
    case WSAP_ACT_EDITOR_SHOW_SIGNATURE_HELP:
        id = wsap_lsp_signature_help(ide->lsp, uri, pos, lsp_signature_cb, ide);
        break;
    case WSAP_ACT_EDITOR_GO_TO_DEFINITION:
    case WSAP_ACT_EDITOR_GO_TO_DEFINITION_SPLIT:
        id = wsap_lsp_definition(ide->lsp, uri, pos, location, ide);
        break;
    case WSAP_ACT_EDITOR_GO_TO_DECLARATION:
    case WSAP_ACT_EDITOR_GO_TO_DECLARATION_SPLIT:
        id = wsap_lsp_declaration(ide->lsp, uri, pos, location, ide);
        break;
    case WSAP_ACT_EDITOR_GO_TO_TYPE_DEFINITION:
    case WSAP_ACT_EDITOR_GO_TO_TYPE_DEFINITION_SPLIT:
        id = wsap_lsp_type_definition(ide->lsp, uri, pos, location, ide);
        break;
    case WSAP_ACT_EDITOR_GO_TO_IMPLEMENTATION:
        id = wsap_lsp_implementation(ide->lsp, uri, pos, location, ide);
        break;
    case WSAP_ACT_EDITOR_FIND_ALL_REFERENCES:
        id = wsap_lsp_references(ide->lsp, uri, pos, true, lsp_references_cb, ide);
        break;
    default: break;
    }
    state->lookup = capture_origin(ide, id);
    free(uri);
}

static void track_edit_request(wsap_ide *ide, int64_t id)
{
    wsap_tab *tab = wsap_ide_active_tab(ide);
    if (!tab || !tab->editor || tab->editor->read_only || id <= 0) return;
    tab->edit_request = (wsap_lsp_doc_request){
        .session_id = wsap_lsp_client_session_id(ide->lsp),
        .id = id,
        .revision = editor_document_revision(tab->editor->doc),
    };
}

/* The tab can move or lose focus before the server sends its edits. */
static wsap_editor_view *take_edit_target(wsap_ide *ide, const wsap_lsp_response *resp)
{
    if (!ide || !resp || resp->id <= 0 || !resp->session_id) return NULL;
    for (wsap_pane_node *n = wsap_pane_first_leaf(ide->pane_root); n; n = wsap_pane_next_leaf(n)) {
        for (size_t i = 0; i < n->pane->tab_count; ++i) {
            wsap_tab *tab = n->pane->tabs[i];
            wsap_lsp_doc_request pending = tab->edit_request;
            if (pending.id != resp->id || pending.session_id != resp->session_id) continue;
            tab->edit_request = (wsap_lsp_doc_request){0};
            wsap_editor_view *ev = tab->editor;
            if (!ev || ev->read_only || ide->pending_close_kind ||
                editor_document_revision(ev->doc) != pending.revision) return NULL;
            return ev;
        }
    }
    return NULL;
}

static void lsp_format_cb(const wsap_lsp_response *resp, void *ud)
{
    wsap_ide *ide = ud;
    wsap_editor_view *ev = take_edit_target(ide, resp);
    if (!ev) return;
    if (resp->has_error) {
        wsap_ide_show_toast(ide, "Formatting failed", NULL);
        return;
    }
    if (resp->edit_count && !wsap_dispatch_apply_lsp_edits(ide, ev, resp->edits, resp->edit_count)) {
        wsap_ide_show_toast(ide, "Could not apply formatting edits", NULL);
        return;
    }
    wsap_ide_show_toast(ide, resp->edit_count ? "Formatted buffer" : "Already formatted", NULL);
}

/* Adds the actions of one response to the menu, below those of the server that
 * answered first, and keeps the user's selection. */
static void append_code_actions(wsap_ide *ide, dispatch_state *slot, wsap_editor_view *ev,
                                const wsap_lsp_response *resp)
{
    size_t old = slot->ca_count;
    if (resp->code_action_count > SIZE_MAX - old) return;
    size_t count = old + resp->code_action_count;
    if (count > SIZE_MAX / sizeof(*slot->ca_edits)) return;
    if (old > 0u && (!ev->popup_items || ev->popup_item_count < old)) return;
    size_t selected = old > 0u ? ev->popup_selected : 0u;
    size_t scroll = old > 0u ? ev->popup_scroll : 0u;
    struct wsap_popup_item *items = calloc(count, sizeof(*items));
    wsap_lsp_workspace_edit *edits = realloc(slot->ca_edits, count * sizeof(*edits));
    if (edits) slot->ca_edits = edits;
    if (!items || !edits) {
        free(items);
        return;
    }
    if (old > 0u) memcpy(items, ev->popup_items, old * sizeof(*items));
    memset(edits + old, 0, (count - old) * sizeof(*edits));
    for (size_t i = old; i < count; i++) {
        const wsap_lsp_code_action_info *ca = &resp->code_actions[i - old];
        items[i].label = (ca->title && ca->title[0]) ? ca->title : "Action";
        items[i].user_index = (int32_t)i;
        clone_workspace_edit(&ca->edit, &edits[i]);
    }
    slot->ca_count = count;
    wsap_editor_view_show_items(ev, WSAP_POPUP_CODE_ACTIONS, items, count, popup_accept_cb, ide);
    wsap_editor_view_set_item_preview(ev, preview_code_action_cb, ide);
    ev->popup_selected = selected;
    ev->popup_scroll = scroll;
    free(items);
}

static void lsp_code_action_cb(const wsap_lsp_response *resp, void *ud)
{
    wsap_ide *ide = ud;
    dispatch_state *slot = dispatch_cache_for(ide);
    if (!resp || !slot) {
        return;
    }
    bool expected = false, waiting = false;
    for (size_t i = 0u; i < 2u; i++) {
        if (slot->ca_pending[i].id > 0 && slot->ca_pending[i].id == resp->id &&
            slot->ca_pending[i].session_id == resp->session_id) {
            slot->ca_pending[i].id = 0;
            expected = true;
        }
        waiting = waiting || slot->ca_pending[i].id > 0;
    }
    if (!expected) {
        return;
    }
    wsap_editor_view *ev = wsap_ide_active_editor(ide);
    bool dismissed = slot->ca_count > 0u && ev &&
                     (!ev->popup_visible || ev->popup_mode != WSAP_POPUP_CODE_ACTIONS ||
                      ev->popup_item_count != slot->ca_count);
    if (!ev || dismissed || ide->modal_kind != WSAP_MODAL_NONE || ide->focus_part != WSAP_FOCUS_EDITOR ||
        !origin_current(ide, slot->code_actions)) {
        clear_code_action_cache(slot);
        return;
    }
    if (!resp->has_error && resp->code_action_count > 0u) {
        append_code_actions(ide, slot, ev, resp);
    } else if (!waiting && slot->ca_count == 0u) {
        clear_code_action_cache(slot);
        wsap_ide_show_toast(ide, "No code actions available", NULL);
    }
}

/* Asks every running server for the actions at the primary selection. */
static void request_code_actions(wsap_ide *ide, wsap_editor_view *ev)
{
    wsap_lsp_client *aux = ide->lsp_aux_initialized && wsap_lsp_is_alive(ide->lsp_aux)
        ? ide->lsp_aux : NULL;
    dispatch_state *slot = dispatch_cache_for(ide);
    char *uri = NULL;
    wsap_lsp_range range = { 0 };
    if (!slot || (!aux && !lsp_ready_or_toast(ide, ev)) || !active_lsp_range(ev, &uri, &range)) {
        return;
    }
    clear_code_action_cache(slot);
    wsap_dispatch_cancel_lookups(ide);
    slot->code_actions = capture_origin(ide, 0);
    wsap_lsp_client *clients[2] = { wsap_lsp_is_alive(ide->lsp) ? ide->lsp : NULL, aux };
    for (size_t i = 0u; i < 2u; i++) {
        if (clients[i]) {
            slot->ca_pending[i].session_id = wsap_lsp_client_session_id(clients[i]);
            slot->ca_pending[i].id =
                wsap_lsp_code_action(clients[i], uri, range, lsp_code_action_cb, ide);
        }
    }
    free(uri);
}

static void open_rename_prompt(wsap_ide *ide, const char *seed)
{
    dispatch_state *state = dispatch_cache_for(ide);
    if (!state) return;
    state->rename = capture_origin(ide, 0);
    wsap_modals_open_prompt(ide, WSAP_PROMPT_RENAME_SYMBOL, "Rename Symbol", seed);
}

static void open_rename_prompt_with_selection(wsap_ide *ide, wsap_editor_view *ev)
{
    char *sel = wsap_editor_view_copy_selection(ev);
    if (sel && sel[0]) {
        open_rename_prompt(ide, sel);
        free(sel);
        return;
    }
    free(sel);
    char seed[128] = { 0 };
    if (ev && ev->doc) {
        const struct editor_text *txt = editor_document_text(ev->doc);
        const struct wsap_cursor *pc = wsap_cursors_primary_const(&ev->cursors);
        uint64_t tlen = editor_text_length(txt);
        uint64_t head = (pc && pc->head <= tlen) ? pc->head : tlen;
        uint64_t s = head;
        uint64_t e = head;
        uint64_t min_s = head > 127u ? head - 127u : 0u;
        uint64_t max_e = (tlen - head > 127u) ? head + 127u : tlen;
        char ch = 0;
        while (s > min_s && editor_text_copy(txt, s - 1u, 1u, &ch) == 1u &&
               is_ident_byte((unsigned char)ch)) {
            s--;
        }
        while (e < max_e && editor_text_copy(txt, e, 1u, &ch) == 1u &&
               is_ident_byte((unsigned char)ch)) {
            e++;
        }
        if (e > s) {
            uint64_t want = (e - s < sizeof(seed)) ? (e - s) : (sizeof(seed) - 1u);
            uint64_t got = editor_text_copy(txt, s, want, seed);
            seed[got] = '\0';
        }
    }
    open_rename_prompt(ide, seed);
}

static void lsp_prepare_rename_cb(const wsap_lsp_response *resp, void *ud)
{
    wsap_ide *ide = ud;
    dispatch_state *slot = dispatch_cache_for(ide);
    if (!slot || !take_reply(ide, &slot->lookup, resp)) return;
    wsap_editor_view *ev = wsap_ide_active_editor(ide);
    if (resp->has_error) {
        if (resp->error_code == -32601 || resp->error_code == -32602) {
            open_rename_prompt_with_selection(ide, ev);
        } else {
            wsap_ide_show_toast(ide,
                                (resp->error_message && resp->error_message[0])
                                    ? resp->error_message : "Cannot rename this symbol",
                                NULL);
        }
        return;
    }
    if (!resp->has_prepare_rename_range) {
        wsap_ide_show_toast(ide, "Cannot rename this symbol", NULL);
        return;
    }
    if (resp->prepare_rename_placeholder && resp->prepare_rename_placeholder[0]) {
        open_rename_prompt(ide, resp->prepare_rename_placeholder);
        return;
    }
    const struct editor_text *txt = editor_document_text(ev->doc);
    uint64_t s = wsap_lsp_byte_offset(txt, resp->prepare_rename_range.start);
    uint64_t e = wsap_lsp_byte_offset(txt, resp->prepare_rename_range.end);
    char seed[128] = { 0 };
    if (e > s) {
        uint64_t want = e - s;
        if (want >= sizeof(seed)) {
            want = sizeof(seed) - 1u;
        }
        uint64_t got = editor_text_copy(txt, s, want, seed);
        seed[got] = '\0';
    }
    open_rename_prompt(ide, seed);
}

static void lsp_workspace_edit_cb(const wsap_lsp_response *resp, void *ud)
{
    wsap_ide *ide = ud;
    wsap_editor_view *ev = take_edit_target(ide, resp);
    if (!ev) return;
    if (resp->has_error) {
        wsap_ide_show_toast(ide, resp->error_message ? resp->error_message : "LSP edit failed", NULL);
    } else if (resp->kind == WSAP_LSP_REQ_RENAME) {
        wsap_review_rename(ide, ev, &resp->workspace_edit);
    } else {
        for (size_t i = 0; i < resp->code_action_count; ++i) {
            const wsap_lsp_code_action_info *action = &resp->code_actions[i];
            if (action->edit.entry_count && (!action->kind || !strcmp(action->kind, "source.organizeImports"))) {
                wsap_apply_code_action(ide, &action->edit);
                return;
            }
        }
        wsap_ide_show_toast(ide, "No import edits available", NULL);
    }
}

/* --- Git helpers --- */

static bool git_target_rel_path(wsap_ide *ide, char *out, size_t cap, bool *staged)
{
    if (staged) *staged = false;
    if (!ide || !ide->git) return false;
    const wsap_tab *diff = ide->focus_part == WSAP_FOCUS_GIT_PANEL ? NULL : wsap_ide_active_diff(ide);
    if (diff) {
        if (strlen(diff->diff.path) >= cap) return false;
        memcpy(out, diff->diff.path, strlen(diff->diff.path) + 1);
        if (staged) *staged = diff->diff.staged;
        return true;
    }
    const char *path = active_file_path(ide);
    if (ide->focus_part == WSAP_FOCUS_GIT_PANEL || !path || !*path)
        return wsap_panels_git_selected_path(ide, out, cap, staged);
    const char *rel = path_relative_to(path, wsap_git_workdir(ide->git));
    if (!rel || *rel == '/' || !*rel || strlen(rel) >= cap) return false;
    memcpy(out, rel, strlen(rel) + 1);
    if (staged) {
        wsap_git_status_entry *entries = NULL;
        size_t count = 0;
        if (wsap_git_status(ide->git, &entries, &count) != WSAP_GIT_OK) return false;
        for (size_t i = 0; i < count; ++i) {
            if (!entries[i].path || strcmp(entries[i].path, rel)) continue;
            uint32_t flags = entries[i].status_flags;
            *staged = (flags & WSAP_GIT_STATUS_STAGED) && !(flags & WSAP_GIT_STATUS_UNSTAGED);
            break;
        }
        wsap_git_status_free(entries, count);
    }
    return true;
}

static bool step_diff(wsap_ide *ide, int direction)
{
    const wsap_tab *tab = wsap_ide_active_tab(ide);
    if (!tab || !tab->diff_view) return false;
    if (!wsap_diff_view_step(tab->diff_view, direction)) wsap_ide_show_toast(ide, "No changes", NULL);
    return true;
}

/* Runs a Git command on the change at the caret of a diff tab. Commands that
 * name a file act on the whole file. Returns false outside a diff tab. */
static bool run_diff_action(wsap_ide *ide, wsap_action_id action)
{
    wsap_tab *tab = ide->focus_part == WSAP_FOCUS_GIT_PANEL ? NULL : wsap_ide_active_diff(ide);
    if (!tab) return false;
    bool whole = action == WSAP_ACT_GIT_STAGE_FILE || action == WSAP_ACT_GIT_UNSTAGE_FILE ||
                 action == WSAP_ACT_GIT_RESTORE_FILE;
    bool stages = action == WSAP_ACT_GIT_STAGE_FILE || action == WSAP_ACT_GIT_STAGE_AND_NEXT ||
                  action == WSAP_ACT_GIT_STAGE_RANGE;
    bool unstages = action == WSAP_ACT_GIT_UNSTAGE_FILE || action == WSAP_ACT_GIT_UNSTAGE_AND_NEXT ||
                    action == WSAP_ACT_GIT_UNSTAGE_RANGE;
    if ((stages && tab->diff.staged) || (unstages && !tab->diff.staged)) {
        wsap_ide_show_toast(ide, stages ? "This change is already staged" : "This change is not staged", NULL);
        return true;
    }
    bool discard = !stages && !unstages && action != WSAP_ACT_GIT_TOGGLE_STAGED;
    const struct wsap_cursor *c = wsap_cursors_primary_const(&tab->editor->cursors);
    bool lines = action == WSAP_ACT_GIT_STAGE_RANGE || action == WSAP_ACT_GIT_UNSTAGE_RANGE ||
                 (action == WSAP_ACT_GIT_TOGGLE_STAGED && c && c->head != c->anchor);
    enum wsap_diff_command command = discard ? WSAP_DIFF_COMMAND_DISCARD :
        lines ? WSAP_DIFF_COMMAND_LINES : WSAP_DIFF_COMMAND_STAGE;
    wsap_ide_run_diff_command(ide, tab, command, whole);
    return true;
}

static void git_toast_err(wsap_ide *ide, const char *prefix, wsap_git_err err)
{
    char msg[256];
    const char *detail = ide && ide->git ? wsap_git_last_error(ide->git) : "";
    if (err == WSAP_GIT_ERR_UNSUPPORTED) {
        snprintf(msg, sizeof(msg), "%s: Git support disabled", prefix);
    } else if (detail && detail[0]) {
        snprintf(msg, sizeof(msg), "%s: %s", prefix, detail);
    } else {
        snprintf(msg, sizeof(msg), "%s (error %d)", prefix, (int)err);
    }
    wsap_ide_show_toast(ide, msg, NULL);
}

static void git_show_blame(wsap_ide *ide, bool open_commit)
{
    if (!ide || !ide->git || !wsap_ide_active_editor(ide)) {
        wsap_ide_show_toast(ide, "No active Git repository or file", NULL);
        return;
    }
    wsap_git_blame bl;
    wsap_git_err err = wsap_ide_blame_current_line(ide, &bl);
    if (err == WSAP_GIT_ERR_NOT_FOUND) {
        if (open_commit) wsap_ide_show_toast(ide, "No commit for this line", NULL);
        else if (ide->blame_status_line) wsap_ide_show_toast(ide, NULL, NULL);
        return;
    }
    if (err) {
        git_toast_err(ide, "Git blame failed", err);
        return;
    }
    if (open_commit) {
        wsap_ide_open_commit(ide, bl.hash);
    } else {
        char body[512];
        snprintf(body, sizeof(body), "%s  %s\n%s", bl.short_hash, bl.author, bl.summary);
        wsap_ide_show_toast(ide, body, NULL);
        ide->blame_status_line = bl.line;
    }
    wsap_git_blame_free(&bl);
}

static void breakpoint_changed(wsap_editor_view *ev, uint32_t line)
{
    if (ev->on_breakpoint_toggle) ev->on_breakpoint_toggle(ev->cb_ud, ev, line);
    invalidate_widget(&ev->widget);
}

static void breakpoint_submit_cb(const char *text, void *ud)
{
    dispatch_state *slot = ud;
    if (!slot || !slot->ide) return;
    wsap_ide *ide = slot->ide;
    wsap_editor_view *ev = wsap_ide_active_editor(ide);
    uint32_t line = slot->bp_line;
    bool valid = ev && origin_current(ide, slot->breakpoint);
    slot->breakpoint = (command_origin){0};
    if (!valid || !text) return;
    if (strlen(text) >= sizeof(ev->breakpoints.items->condition)) {
        wsap_ide_show_toast(ide, "Breakpoint text exceeds 255 bytes", NULL);
        return;
    }
    if (!wsap_breakpoints_find(&ev->breakpoints, line) &&
        (!*text || !wsap_breakpoints_toggle(&ev->breakpoints, line))) return;
    if (slot->bp_condition) wsap_breakpoints_set_condition(&ev->breakpoints, line, text);
    else wsap_breakpoints_set_log(&ev->breakpoints, line, text);
    breakpoint_changed(ev, line);
    wsap_ide_show_toast(ide, slot->bp_condition ? "Breakpoint condition updated" : "Log breakpoint updated", NULL);
}

/* --- Diagnostics navigation helper --- */

static void goto_diagnostic(wsap_ide *ide, wsap_editor_view *ev, int dir,
                            const char *arg_json)
{
    if (!ev || !ev->diagnostics || !ev->doc) {
        return;
    }
    size_t count = editor_diagnostics_count(ev->diagnostics);
    if (count == 0u) {
        wsap_ide_show_toast(ide, "No diagnostics in buffer", NULL);
        return;
    }
    enum editor_severity max_rank = arg_max_severity_rank(arg_json);
    const struct wsap_cursor *pc = wsap_cursors_primary_const(&ev->cursors);
    uint64_t head = pc ? pc->head : 0u;
    bool found = false;
    struct editor_diagnostic best = { 0 };
    uint64_t best_off = 0u;

    for (size_t i = 0u; i < count; i++) {
        struct editor_diagnostic d;
        if (!editor_diagnostics_get(ev->diagnostics, i, &d)) {
            continue;
        }
        if (d.severity > max_rank) {
            continue;
        }
        uint64_t off = d.range.start;
        if (dir >= 0) {
            if (off > head && (!found || off < best_off)) {
                best = d;
                best_off = off;
                found = true;
            }
        } else {
            if (off < head && (!found || off > best_off)) {
                best = d;
                best_off = off;
                found = true;
            }
        }
    }
    if (!found) {
        /* Wrap around to the first or last matching diagnostic. */
        for (size_t i = 0u; i < count; i++) {
            struct editor_diagnostic d;
            if (!editor_diagnostics_get(ev->diagnostics, i, &d) || d.severity > max_rank) {
                continue;
            }
            uint64_t off = d.range.start;
            if (!found || (dir >= 0 ? off < best_off : off > best_off)) {
                best = d;
                best_off = off;
                found = true;
            }
        }
    }
    if (found) {
        wsap_cursors_snapshot_push(&ev->cursors);
        wsap_cursors_set(&ev->cursors, best_off, best_off);
        refresh_editor(ide, ev);
        if (best.message) {
            wsap_ide_show_toast(ide, best.message, NULL);
        }
    } else {
        wsap_ide_show_toast(ide, "No matching diagnostics", NULL);
    }
}

/* --- Tabular data direction helper --- */

static void move_table_focus(wsap_table_view *v, const char *arg_json, bool extend)
{
    char dir[32];
    char unit[32];
    if (!arg_str(arg_json, "direction", dir, sizeof(dir))) return;
    int64_t rows = 1, cols = 1;
    if (arg_str(arg_json, "unit", unit, sizeof(unit))) {
        if (strcmp(unit, "page") == 0) {
            wui_tk_vec2i page = wsap_table_view_page(v);
            rows = page.y;
            cols = page.x;
        } else if (strcmp(unit, "edge") == 0) {
            rows = cols = INT64_MAX;
        }
    }
    if (strcmp(dir, "up") == 0) wsap_table_view_move(v, -rows, 0, extend);
    else if (strcmp(dir, "down") == 0) wsap_table_view_move(v, rows, 0, extend);
    else if (strcmp(dir, "left") == 0) wsap_table_view_move(v, 0, -cols, extend);
    else if (strcmp(dir, "right") == 0) wsap_table_view_move(v, 0, cols, extend);
}

static void toggle_editor_breakpoint(wsap_ide *ide, wsap_editor_view *ev)
{
    if (!ev) {
        return;
    }
    uint32_t ln = wsap_editor_view_cursor_line(ev);
    bool present = wsap_breakpoints_toggle(&ev->breakpoints, ln);
    breakpoint_changed(ev, ln);
    wsap_ide_show_toast(ide, present ? "Breakpoint set" : "Breakpoint removed", NULL);
}

/* --- Buffer search helper --- */

static void deploy_buffer_search(wsap_ide *ide, bool with_replace,
                                 bool use_selection)
{
    if (!ide || !ide->active_pane) {
        return;
    }
    if (use_selection) {
        wsap_editor_view *ev = wsap_ide_active_editor(ide);
        if (ev) {
            char *sel = wsap_editor_view_copy_selection(ev);
            if (sel && sel[0]) {
                wsap_ide_set_buffer_query(ide, sel);
            }
            free(sel);
        }
    }
    wsap_ide_pane_set_search_open(ide, ide->active_pane, true, with_replace, false);
}

#ifndef _WIN32
static char **build_no_session_env(void)
{
    static char no_session[] = "WSAP_NO_SESSION=1";
    size_t count = 0u;
    if (environ) {
        while (environ[count]) {
            count++;
        }
    }
    char **envp = malloc((count + 2u) * sizeof(*envp));
    if (!envp) {
        return NULL;
    }
    size_t out = 0u;
    bool replaced = false;
    for (size_t i = 0u; i < count; i++) {
        if (strncmp(environ[i], "WSAP_NO_SESSION=", 16u) == 0) {
            if (!replaced) {
                envp[out++] = no_session;
                replaced = true;
            }
        } else {
            envp[out++] = environ[i];
        }
    }
    if (!replaced) {
        envp[out++] = no_session;
    }
    envp[out] = NULL;
    return envp;
}
#endif
static bool launch_new_window(void)
{
    char exe[PATH_MAX];
    if (wui_tk_platform_exe_path(exe, sizeof(exe)) != 0 || !exe[0]) {
        return false;
    }
#ifdef _WIN32
    char *argv[] = {exe, NULL};
    const char *env[] = {"WSAP_NO_SESSION=1"};
    return wsap_win_detach(argv, NULL, env, 1);
#else
    char **child_env = build_no_session_env();
    if (!child_env) {
        return false;
    }
    /* Compute the descriptor upper bound before fork so the child runs only
     * async-signal-safe calls between fork and execve. */
    long open_max = sysconf(_SC_OPEN_MAX);
    int max_fd = (open_max > 3L && open_max <= 65536L) ? (int)open_max : 4096;

    pid_t pid = fork();
    if (pid < 0) {
        free(child_env);
        return false;
    }
    if (pid == 0) {
        if (setsid() < 0) {
            _exit(127);
        }
        pid_t grand = fork();
        if (grand < 0) {
            _exit(127);
        }
        if (grand > 0) {
            _exit(0);
        }
        int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            (void)dup2(devnull, STDIN_FILENO);
            (void)dup2(devnull, STDOUT_FILENO);
            (void)dup2(devnull, STDERR_FILENO);
            if (devnull > STDERR_FILENO) {
                close(devnull);
            }
        }
        for (int fd = 3; fd < max_fd; fd++) {
            close(fd);
        }
        char *const argv[] = { exe, NULL };
        execve(exe, argv, child_env);
        _exit(127);
    }
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    free(child_env);
    return WIFEXITED(status) && WEXITSTATUS(status) == 0;
#endif

}

/* --- Project panel directory helper --- */

static bool selected_project_dir(wsap_ide *ide, char *out, size_t cap, bool trailing_slash)
{
    const wsap_project_entry *entry = wsap_project_entry_get(ide->project, ide->project_selected);
    const char *path = entry ? entry->path : primary_root_path(ide);
    if (!path) {
        out[0] = '\0';
        return true;
    }
    if (strlen(path) < cap) {
        if (entry && !entry->is_dir) parent_dir_of(path, out, cap);
        else strcpy(out, path);
        size_t len = strlen(out);
        if (!trailing_slash || !len || out[len - 1] == '/') return true;
        if (len + 1 < cap) {
            out[len] = '/';
            out[len + 1] = '\0';
            return true;
        }
    }
    wsap_ide_show_toast(ide, "Selected project path is too long", NULL);
    return false;
}

/* --- Multibuffer excerpt helper --- */

static void open_selections_in_new_tab(wsap_ide *ide, bool beside)
{
    wsap_editor_view *ev = wsap_ide_active_editor(ide);
    if (!ev || !ev->doc) {
        return;
    }
    char *sel = wsap_editor_view_copy_selection(ev);
    if (!sel || !sel[0]) {
        free(sel);
        wsap_ide_show_toast(ide, "No selection to extract", NULL);
        return;
    }
    wsap_tab *tab = beside ? wsap_ide_split_pane(ide, WSAP_SPLIT_HORIZONTAL, false)
                            : wsap_ide_open_new_file(ide);
    if (tab && tab->editor) wsap_editor_view_insert_text(tab->editor, sel, strlen(sel));
    free(sel);
}

static void focus_workspace_editor(wsap_ide *ide)
{
    wsap_dock_raise(ide, -1);
    wsap_ide_focus_active_content(ide);
}

static void toggle_tool(wsap_ide *ide, wsap_dock_panel_id panel, wsap_focus_part focus)
{
    int slot = wsap_ide_dock_of_panel(ide, panel);
    if (slot < 0) return;
    if (wsap_dock_is_open(ide, slot) && ide->dock_active_panel[slot] == panel &&
        ide->focused_dock == slot && ide->focus_part == focus) {
        if (wsap_is_float(slot)) focus_workspace_editor(ide);
        else wsap_ide_close_dock(ide, slot);
    } else {
        wsap_ide_focus_dock_panel(ide, panel);
    }
}

static void focus_cycle_part(wsap_ide *ide, int step)
{
    /* Walk the currently populated groups in edge order, then floating windows.
     * The editor sits between the last and first groups. */
    int ring[WSAP_DOCK_CAP + 1] = { -1 };
    int count = 1, current = 0;
    for (int d = 0; d < WSAP_DOCK_CAP; ++d) {
        if (!ide->dock_panel_count[d] || !wsap_dock_is_open(ide, d)) continue;
        if (ide->focused_dock == d) current = count;
        ring[count++] = d;
    }
    int next = ring[(current + count + step) % count];
    if (next < 0) focus_workspace_editor(ide);
    else wsap_ide_focus_dock_panel(ide, ide->dock_active_panel[next]);
}

/* Commands operate on the strip owning keyboard focus. The selected editor
 * stays available behind a dock and is never a fallback for an empty tool. */
static int focused_dock(const wsap_ide *ide)
{
    return wsap_dock_is_open(ide, ide->focused_dock) ? ide->focused_dock : -1;
}

static int active_dock(const wsap_ide *ide)
{
    if (wsap_dock_is_open(ide, ide->active_dock)) return ide->active_dock;
    int focused = focused_dock(ide);
    if (focused >= 0) return focused;
    for (int d = 0; d < WSAP_DOCK_COUNT; ++d)
        if (wsap_dock_is_open(ide, d)) return d;
    return -1;
}

size_t wsap_focused_tab_count(const wsap_ide *ide)
{
    if (!ide) return 0;
    int dock = focused_dock(ide);
    if (dock < 0) return ide->active_pane ? ide->active_pane->tab_count : 0;
    return ide->dock_active_panel[dock] == WSAP_PANEL_TERMINAL
        ? ide->dock_term_count : ide->dock_panel_count[dock];
}

static size_t focused_tab(const wsap_ide *ide, int dock)
{
    if (dock < 0) return ide->active_pane ? ide->active_pane->active_index : 0;
    if (ide->dock_active_panel[dock] == WSAP_PANEL_TERMINAL) return ide->dock_term_active;
    for (size_t i = 0; i < ide->dock_panel_count[dock]; ++i)
        if (ide->dock_panels[dock][i] == ide->dock_active_panel[dock]) return i;
    return 0;
}

static void activate_focused_item(wsap_ide *ide, size_t index)
{
    if (index >= wsap_focused_tab_count(ide)) return;
    int dock = focused_dock(ide);
    if (dock < 0) wsap_ide_visit_tab(ide, ide->active_pane, index);
    else if (ide->dock_active_panel[dock] == WSAP_PANEL_TERMINAL)
        wsap_ide_select_dock_terminal(ide, index);
    else wsap_ide_focus_dock_panel(ide, ide->dock_panels[dock][index]);
}

static void cycle_focused_item(wsap_ide *ide, bool previous)
{
    size_t count = wsap_focused_tab_count(ide);
    if (count < 2u) return;
    size_t index = focused_tab(ide, focused_dock(ide));
    activate_focused_item(ide, (index + (previous ? count - 1u : 1u)) % count);
}

static void swap_focused_item(wsap_ide *ide, bool left)
{
    int dock = focused_dock(ide);
    if (dock < 0) {
        wsap_ide_swap_tab(ide, ide->active_pane, left ? -1 : 1);
        return;
    }
    size_t index = focused_tab(ide, dock);
    if (left ? !index : index + 1 >= wsap_focused_tab_count(ide)) return;
    size_t insert = left ? index - 1 : index + 2;
    wsap_dock_panel_id panel = ide->dock_active_panel[dock];
    if (panel == WSAP_PANEL_TERMINAL) wsap_ide_move_dock_terminal(ide, index, insert);
    else wsap_ide_move_dock_panel(ide, panel, dock, insert);
}

static void close_focused_items(wsap_ide *ide, wsap_action_id id, bool include_pinned)
{
    int dock = focused_dock(ide);
    if (dock < 0) {
        wsap_ide_close_items(ide, ide->active_pane, id, include_pinned);
        return;
    }
    if (ide->dock_active_panel[dock] != WSAP_PANEL_TERMINAL || !ide->dock_term_count) {
        if (id == WSAP_ACT_PANE_CLOSE_ACTIVE_ITEM || id == WSAP_ACT_PANE_CLOSE_ALL_ITEMS)
            wsap_ide_close_dock(ide, dock);
        return;
    }
    if (id == WSAP_ACT_PANE_CLOSE_ACTIVE_ITEM) {
        wsap_ide_close_focused_terminal(ide);
        return;
    }
    size_t active = ide->dock_term_active;
    for (size_t i = ide->dock_term_count; i-- > 0;) {
        const wsap_dock_terminal *dt = &ide->dock_terms[i];
        bool exited = dt->term && dt->term->exited && (!dt->split_term || dt->split_term->exited);
        if (id == WSAP_ACT_PANE_CLOSE_ALL_ITEMS ||
            (id == WSAP_ACT_PANE_CLOSE_CLEAN_ITEMS && exited) ||
            (id == WSAP_ACT_PANE_CLOSE_OTHER_ITEMS && i != active) ||
            (id == WSAP_ACT_PANE_CLOSE_ITEMS_TO_THE_LEFT && i < active) ||
            (id == WSAP_ACT_PANE_CLOSE_ITEMS_TO_THE_RIGHT && i > active))
            wsap_ide_close_dock_terminal(ide, i);
    }
}

bool wsap_action_enabled_for_focus(const wsap_ide *ide, wsap_action_id id)
{
    const wsap_action_info *info = wsap_action_get(id);
    if (!ide || !info || !wsap_recording_action_enabled(ide, id)) return false;
    bool terminal = ide->focus_part == WSAP_FOCUS_TERMINAL;
    if (!terminal && focused_dock(ide) < 0) return true;
    if (id == WSAP_ACT_EDITOR_CANCEL && ide->modal_kind != WSAP_MODAL_NONE) return true;
    const wsap_terminal_view *tv = terminal ? wsap_ide_active_term_view(ide) : NULL;
    switch (id) {
    case WSAP_ACT_EDITOR_CUT:
        return tv && tv->search_open && tv->search_selected;
    case WSAP_ACT_EDITOR_SELECT_ALL:
    case WSAP_ACT_EDITOR_COPY:
    case WSAP_ACT_EDITOR_PASTE:
    case WSAP_ACT_BUFFER_SEARCH_DEPLOY:
    case WSAP_ACT_BUFFER_SEARCH_USE_SELECTION_FOR_FIND:
    case WSAP_ACT_BUFFER_SEARCH_FOCUS_EDITOR:
    case WSAP_ACT_BUFFER_SEARCH_DISMISS:
    case WSAP_ACT_TEXT_FINDER_TOGGLE:
        return tv != NULL;
    case WSAP_ACT_SEARCH_FOCUS_SEARCH:
    case WSAP_ACT_SEARCH_SELECT_NEXT_MATCH:
    case WSAP_ACT_SEARCH_SELECT_PREVIOUS_MATCH:
        return !terminal || tv;
    case WSAP_ACT_TERMINAL_SEND_KEYSTROKE:
    case WSAP_ACT_TERMINAL_SEND_TEXT:
        return !terminal || (tv && !tv->search_open);
    case WSAP_ACT_BUFFER_SEARCH_DEPLOY_REPLACE:
    case WSAP_ACT_WORKSPACE_SAVE:
    case WSAP_ACT_WORKSPACE_SAVE_AS:
    case WSAP_ACT_WORKSPACE_SAVE_WITHOUT_FORMAT:
    case WSAP_ACT_PANE_REVEAL_IN_PROJECT_PANEL:
    case WSAP_ACT_GO_TO_LINE_TOGGLE:
    case WSAP_ACT_OUTLINE_TOGGLE:
        return false;
    case WSAP_ACT_PANE_GO_BACK:
    case WSAP_ACT_PANE_GO_FORWARD:
        return ide->focus_part == WSAP_FOCUS_GIT_PANEL;
    case WSAP_ACT_PANE_REOPEN_CLOSED_ITEM:
        return terminal || focused_dock(ide) < 0;
    case WSAP_ACT_PANE_TOGGLE_PIN_TAB:
        return focused_dock(ide) < 0;
    default:
        return strcmp(info->ns, "editor") && (!terminal || strcmp(info->ns, "search")) &&
               (!terminal || tv || strcmp(info->ns, "terminal"));
    }
}

/* Editing and search use the terminal's own selection, scrollback, and
 * clipboard surface, whether invoked by a menu, keymap or command palette. */
static bool terminal_action(wsap_ide *ide, wsap_action_id id)
{
    wsap_terminal_view *tv = wsap_ide_active_term_view(ide);
    if (!tv) return false;
    switch (id) {
    case WSAP_ACT_EDITOR_CUT:
        wsap_terminal_view_cut_query(tv);
        return true;
    case WSAP_ACT_EDITOR_SELECT_ALL:
        if (tv->search_open) tv->search_selected = tv->search_query_len > 0;
        else wsap_term_select_all(tv->term);
        invalidate_widget(&tv->widget);
        return true;
    case WSAP_ACT_BUFFER_SEARCH_DEPLOY:
    case WSAP_ACT_SEARCH_FOCUS_SEARCH:
    case WSAP_ACT_TEXT_FINDER_TOGGLE:
        wsap_terminal_view_set_search_open(tv, id != WSAP_ACT_TEXT_FINDER_TOGGLE || !tv->search_open);
        return true;
    case WSAP_ACT_BUFFER_SEARCH_USE_SELECTION_FOR_FIND: {
        char *selection = wsap_term_copy_selection(tv->term);
        wsap_terminal_view_set_search_open(tv, true);
        if (selection) wsap_terminal_view_paste(tv, selection, strlen(selection));
        free(selection);
        return true;
    }
    case WSAP_ACT_BUFFER_SEARCH_DISMISS:
    case WSAP_ACT_BUFFER_SEARCH_FOCUS_EDITOR:
        wsap_terminal_view_set_search_open(tv, false);
        return true;
    case WSAP_ACT_SEARCH_SELECT_NEXT_MATCH:
    case WSAP_ACT_SEARCH_SELECT_PREVIOUS_MATCH:
        if (!tv->search_open) wsap_terminal_view_set_search_open(tv, true);
        wsap_terminal_view_search_step(tv, id == WSAP_ACT_SEARCH_SELECT_NEXT_MATCH ? 1 : -1);
        return true;
    default:
        return false;
    }
}

static const char *editor_line_comment(const wsap_editor_view *ev)
{
    const char *prefix = ev && ev->syntax
        ? wsap_lang_comment_line(wsap_syntax_lang(ev->syntax)) : NULL;
    return (prefix && prefix[0]) ? prefix : "//";
}

static bool editor_block_comment(const wsap_editor_view *ev,
                                 const char **open, const char **close)
{
    if (ev && ev->syntax &&
        wsap_lang_comment_block(wsap_syntax_lang(ev->syntax), open, close)) {
        return true;
    }
    *open = "/*";
    *close = "*/";
    return true;
}

static void toggle_branch_filter(wsap_ide *ide)
{
    ide->branch_filter = (ide->branch_filter + 1) % 3;
    const char *label = ide->branch_filter == 0 ? "Branches: All"
                      : ide->branch_filter == 1 ? "Branches: Local"
                      : "Branches: Remote";
    if (ide->modal_kind == WSAP_MODAL_BRANCHES) {
        wsap_modals_refresh(ide);
    }
    wsap_ide_show_toast(ide, label, NULL);
}

static const wsap_picker_entry *selected_visible_picker_entry(const wsap_ide *ide)
{
    if (!ide || ide->picker_selected >= ide->picker_count) {
        return NULL;
    }
    const wsap_picker_entry *entry = &ide->picker_items[ide->picker_selected];
    return entry->score >= 0 ? entry : NULL;
}

static bool resolve_stash_index(const wsap_ide *ide, size_t *out_idx)
{
    if (!ide || !out_idx) {
        return false;
    }
    if (ide->modal_kind != WSAP_MODAL_STASHES) {
        *out_idx = 0u;
        return true;
    }
    const wsap_picker_entry *entry = selected_visible_picker_entry(ide);
    if (!entry || !entry->payload || !isdigit((unsigned char)entry->payload[0])) {
        return false;
    }
    errno = 0;
    char *end = NULL;
    unsigned long long parsed = strtoull(entry->payload, &end, 10);
    if (errno != 0 || end == entry->payload || *end != '\0' || parsed > SIZE_MAX) {
        return false;
    }
    *out_idx = (size_t)parsed;
    return true;
}

static void delete_selected_branch(wsap_ide *ide, bool force)
{
    if (!ide->git) {
        wsap_ide_show_toast(ide, "No Git repository open", NULL);
        return;
    }
    const wsap_picker_entry *entry = ide->modal_kind == WSAP_MODAL_BRANCHES
        ? selected_visible_picker_entry(ide) : NULL;
    if (entry && entry->payload && entry->payload[0]) {
        const char *name = entry->payload;
        wsap_git_err err = wsap_git_delete_branch(ide->git, name, force);
        if (err == WSAP_GIT_OK) {
            wsap_ide_show_toast(ide, "Deleted branch", NULL);
            wsap_modals_open(ide, WSAP_MODAL_BRANCHES);
        } else {
            git_toast_err(ide, "Delete branch failed", err);
        }
    } else {
        wsap_modals_open(ide, WSAP_MODAL_BRANCHES);
    }
}

static void delete_selected_worktree(wsap_ide *ide, bool force)
{
    if (!ide->git) {
        wsap_ide_show_toast(ide, "No Git repository open", NULL);
        return;
    }
    const wsap_picker_entry *entry = ide->modal_kind == WSAP_MODAL_WORKTREES
        ? selected_visible_picker_entry(ide) : NULL;
    /* Worktree entries store the worktree name in label and its path in payload. */
    if (entry && entry->label && entry->label[0]) {
        const char *name = entry->label;
        wsap_git_err err = wsap_git_remove_worktree(ide->git, name, force);
        if (err == WSAP_GIT_OK) {
            wsap_ide_show_toast(ide, "Removed worktree", NULL);
            wsap_modals_open(ide, WSAP_MODAL_WORKTREES);
        } else {
            git_toast_err(ide, "Remove worktree failed", err);
        }
    } else {
        wsap_modals_open(ide, WSAP_MODAL_WORKTREES);
    }
}

static void open_preferences(wsap_ide *ide, wsap_item_kind kind, const char *title)
{
    wsap_pane *pane = ide->active_pane;
    for (size_t i = 0; pane && i < pane->tab_count; ++i) {
        if (pane->tabs[i]->kind == kind) {
            wsap_ide_activate_tab(ide, pane, i);
            return;
        }
    }
    wsap_ide_open_special_tab(ide, kind, title, NULL);
}

static void open_config_file(wsap_ide *ide, int64_t index)
{
    char *path;
    switch (index) {
    case 0: path = wsap_settings_config_path(); break;
    case 1: path = wsap_settings_keymap_path(); break;
    case 2: path = wsap_settings_tasks_path(); break;
    default: return;
    }
    if (!wsap_config_prepare_path(path) || !wsap_ide_open_file(ide, path, 0u, 0u))
        wsap_ide_show_toast(ide, "Cannot open the configuration file", NULL);
    free(path);
}

static void activate_menu_item_at(wsap_ide *ide, int delta)
{
    ide->app_menu_index = (ide->app_menu_index + WSAP_APP_MENU_COUNT + delta) % WSAP_APP_MENU_COUNT;
    if (!ide->headless) {
        wsap_panels_open_app_menu(ide, ide->app_menu_index);
    }
}

static void toggle_search_option(wsap_ide *ide, bool *opt, const char *label)
{
    *opt = !*opt;
    wsap_ide_show_toast(ide, label, NULL);
    if (ide->focus_part == WSAP_FOCUS_SEARCH_PANEL) {
        wsap_panels_run_project_search(ide);
    } else {
        wsap_ide_pane_update_search(ide, ide->active_pane);
    }
}

static void rerun_last_task(wsap_ide *ide)
{
    size_t idx = wsap_tasks_last_index(&ide->tasks);
    if (idx != SIZE_MAX) {
        wsap_ide_run_task(ide, idx);
        return;
    }
    if (ide->last_task_cmd) {
        if (!ide->headless) {
            wsap_ide_open_terminal_tab(ide, ide->last_task_cmd, "Task");
        } else {
            wsap_ide_show_toast(ide, "Reran last task", NULL);
        }
        return;
    }
    wsap_ide_show_toast(ide, "No previous task to rerun", NULL);
}

static void send_text_to_terminal(wsap_ide *ide, const char *arg_json)
{
    char text[512];
    if (!arg_str(arg_json, NULL, text, sizeof(text)) &&
        !arg_str(arg_json, "text", text, sizeof(text))) {
        return;
    }
    struct wsap_term *term = wsap_ide_active_term(ide);
    if (!term) {
        wsap_ide_show_toast(ide, "No active terminal", NULL);
        return;
    }
    wsap_term_send_text(term, text, strlen(text));
}

static void send_keystroke_to_terminal(wsap_ide *ide, const char *arg_json)
{
    char spec[128];
    if (!arg_str(arg_json, NULL, spec, sizeof(spec)) &&
        !arg_str(arg_json, "keystroke", spec, sizeof(spec))) {
        return;
    }
    struct wsap_term *term = wsap_ide_active_term(ide);
    if (!term) {
        wsap_ide_show_toast(ide, "No active terminal", NULL);
        return;
    }
    if (!wsap_term_send_keystroke_spec(term, spec)) {
        wsap_ide_show_toast(ide, "Invalid terminal keystroke", NULL);
    }
}

static void notebook_run_selected(wsap_ide *ide, bool advance, bool run_all)
{
    wsap_tab *tab = wsap_ide_active_tab(ide);
    if (!tab || !tab->nb_view) {
        wsap_ide_show_toast(ide, "No active notebook", NULL);
        return;
    }
    wsap_notebook *nb = &tab->nb_view->nb;
    if (nb->cell_count == 0u) {
        wsap_ide_show_toast(ide, "Notebook has no cells", NULL);
        return;
    }
    if (ide->headless) {
        wsap_ide_show_toast(ide, "Notebook run skipped in headless mode", NULL);
        return;
    }
    if (run_all) {
        for (size_t i = 0u; i < nb->cell_count; i++) {
            if (nb->cells[i].kind == WSAP_CELL_CODE) {
                wsap_notebook_run_cell(nb, i, NULL);
            }
        }
    } else {
        wsap_notebook_run_cell(nb, nb->active_cell, NULL);
        if (advance && nb->active_cell + 1u < nb->cell_count) {
            nb->active_cell++;
        }
    }
    invalidate_widget(&tab->nb_view->widget);
}

static void open_debug_picker(wsap_ide *ide)
{
    ide->new_process_tab = 2;
    wsap_modals_open(ide, WSAP_MODAL_NEW_PROCESS);
}

static void apply_editor_move_or_select(wsap_ide *ide, wsap_action_id id,
                                        const char *arg_json)
{
    wsap_editor_view *ev = wsap_ide_active_editor(ide);
    if (!ev || !ev->doc) {
        return;
    }
    uint32_t page = wsap_editor_view_page_lines(ev);
    bool stop_indent = arg_bool(arg_json, "stop_at_indent", true);
    bool center = arg_bool(arg_json, "center_cursor", false);
    /* Every move extends a Visual selection. */
    bool past = id == WSAP_ACT_EDITOR_MOVE_TO_NEXT_WORD_END || id == WSAP_ACT_EDITOR_SELECT_TO_NEXT_WORD_END ||
                id == WSAP_ACT_EDITOR_MOVE_TO_NEXT_SUBWORD_END ||
                id == WSAP_ACT_EDITOR_SELECT_TO_NEXT_SUBWORD_END;
    bool visual = wsap_editor_vim_open(ev, past);
    bool extend = visual || arg_bool(arg_json, "extend", false);

    if (id == WSAP_ACT_EDITOR_MOVE_LEFT) {
        wsap_cursors_move_left(&ev->cursors, ev->doc, extend);
    } else if (id == WSAP_ACT_EDITOR_MOVE_RIGHT) {
        wsap_cursors_move_right(&ev->cursors, ev->doc, extend);
    } else if (id == WSAP_ACT_EDITOR_MOVE_UP) {
        wsap_cursors_move_up(&ev->cursors, ev->doc, extend);
    } else if (id == WSAP_ACT_EDITOR_MOVE_DOWN) {
        wsap_cursors_move_down(&ev->cursors, ev->doc, extend);
    } else if (id == WSAP_ACT_EDITOR_MOVE_PAGE_UP) {
        wsap_cursors_move_page_up(&ev->cursors, ev->doc, page, extend);
        if (center) wsap_editor_view_center_caret(ev);
    } else if (id == WSAP_ACT_EDITOR_MOVE_PAGE_DOWN) {
        wsap_cursors_move_page_down(&ev->cursors, ev->doc, page, extend);
        if (center) wsap_editor_view_center_caret(ev);
    } else if (id == WSAP_ACT_EDITOR_MOVE_TO_BEGINNING) {
        wsap_cursors_move_doc_start(&ev->cursors, ev->doc, extend);
    } else if (id == WSAP_ACT_EDITOR_MOVE_TO_END) {
        wsap_cursors_move_doc_end(&ev->cursors, ev->doc, extend);
    } else if (id == WSAP_ACT_EDITOR_MOVE_TO_BEGINNING_OF_LINE ||
               id == WSAP_ACT_EDITOR_MOVE_TO_START_OF_EXCERPT) {
        if (stop_indent) wsap_cursors_move_line_start(&ev->cursors, ev->doc, extend);
        else wsap_cursors_move_line_start_hard(&ev->cursors, ev->doc, extend);
    } else if (id == WSAP_ACT_EDITOR_MOVE_TO_END_OF_LINE) {
        wsap_cursors_move_line_end(&ev->cursors, ev->doc, extend);
    } else if (id == WSAP_ACT_EDITOR_MOVE_TO_START_OF_PARAGRAPH) {
        wsap_cursors_move_paragraph_prev(&ev->cursors, ev->doc, extend);
    } else if (id == WSAP_ACT_EDITOR_MOVE_TO_END_OF_PARAGRAPH ||
               id == WSAP_ACT_EDITOR_MOVE_TO_START_OF_NEXT_EXCERPT) {
        wsap_cursors_move_paragraph_next(&ev->cursors, ev->doc, extend);
    } else if (id == WSAP_ACT_EDITOR_MOVE_TO_PREVIOUS_WORD_START) {
        wsap_cursors_move_word_prev_start(&ev->cursors, ev->doc, extend);
    } else if (id == WSAP_ACT_EDITOR_MOVE_TO_NEXT_WORD_END) {
        wsap_cursors_move_word_next_end(&ev->cursors, ev->doc, extend);
    } else if (id == WSAP_ACT_EDITOR_MOVE_TO_PREVIOUS_SUBWORD_START) {
        wsap_cursors_move_subword_prev_start(&ev->cursors, ev->doc, extend);
    } else if (id == WSAP_ACT_EDITOR_MOVE_TO_NEXT_SUBWORD_END) {
        wsap_cursors_move_subword_next_end(&ev->cursors, ev->doc, extend);
    } else if (id == WSAP_ACT_EDITOR_MOVE_TO_ENCLOSING_BRACKET) {
        wsap_cursors_move_enclosing_bracket(&ev->cursors, ev->doc, extend);
    } else if (id == WSAP_ACT_EDITOR_SELECT_LEFT) {
        wsap_cursors_move_left(&ev->cursors, ev->doc, true);
    } else if (id == WSAP_ACT_EDITOR_SELECT_RIGHT) {
        wsap_cursors_move_right(&ev->cursors, ev->doc, true);
    } else if (id == WSAP_ACT_EDITOR_SELECT_UP) {
        wsap_cursors_move_up(&ev->cursors, ev->doc, true);
    } else if (id == WSAP_ACT_EDITOR_SELECT_DOWN) {
        wsap_cursors_move_down(&ev->cursors, ev->doc, true);
    } else if (id == WSAP_ACT_EDITOR_SELECT_PAGE_UP) {
        wsap_cursors_move_page_up(&ev->cursors, ev->doc, page, true);
    } else if (id == WSAP_ACT_EDITOR_SELECT_PAGE_DOWN) {
        wsap_cursors_move_page_down(&ev->cursors, ev->doc, page, true);
    } else if (id == WSAP_ACT_EDITOR_SELECT_TO_BEGINNING) {
        wsap_cursors_move_doc_start(&ev->cursors, ev->doc, true);
    } else if (id == WSAP_ACT_EDITOR_SELECT_TO_END) {
        wsap_cursors_move_doc_end(&ev->cursors, ev->doc, true);
    } else if (id == WSAP_ACT_EDITOR_SELECT_TO_BEGINNING_OF_LINE ||
               id == WSAP_ACT_EDITOR_SELECT_TO_START_OF_EXCERPT) {
        if (stop_indent) wsap_cursors_move_line_start(&ev->cursors, ev->doc, true);
        else wsap_cursors_move_line_start_hard(&ev->cursors, ev->doc, true);
    } else if (id == WSAP_ACT_EDITOR_SELECT_TO_END_OF_LINE) {
        wsap_cursors_move_line_end(&ev->cursors, ev->doc, true);
    } else if (id == WSAP_ACT_EDITOR_SELECT_TO_START_OF_PARAGRAPH) {
        wsap_cursors_move_paragraph_prev(&ev->cursors, ev->doc, true);
    } else if (id == WSAP_ACT_EDITOR_SELECT_TO_END_OF_PARAGRAPH ||
               id == WSAP_ACT_EDITOR_SELECT_TO_START_OF_NEXT_EXCERPT) {
        wsap_cursors_move_paragraph_next(&ev->cursors, ev->doc, true);
    } else if (id == WSAP_ACT_EDITOR_SELECT_TO_PREVIOUS_WORD_START) {
        wsap_cursors_move_word_prev_start(&ev->cursors, ev->doc, true);
    } else if (id == WSAP_ACT_EDITOR_SELECT_TO_NEXT_WORD_END) {
        wsap_cursors_move_word_next_end(&ev->cursors, ev->doc, true);
    } else if (id == WSAP_ACT_EDITOR_SELECT_TO_PREVIOUS_SUBWORD_START) {
        wsap_cursors_move_subword_prev_start(&ev->cursors, ev->doc, true);
    } else if (id == WSAP_ACT_EDITOR_SELECT_TO_NEXT_SUBWORD_END) {
        wsap_cursors_move_subword_next_end(&ev->cursors, ev->doc, true);
    }
    if (visual) wsap_editor_vim_close(ev, past);
    refresh_editor(ide, ev);
}

static void toggle_fold_at_caret(wsap_editor_view *ev)
{
    if (!ev || !ev->doc) {
        return;
    }
    uint32_t ln = wsap_editor_view_cursor_line(ev);
    if (!wsap_editor_view_toggle_fold(ev, ln)) {
        struct wsap_syntax_fold enc;
        if (find_enclosing_syntax_fold(ev->syntax, ln, &enc)) {
            wsap_editor_view_toggle_fold(ev, enc.start_line);
        }
    }
    invalidate_widget(&ev->widget);
}

static void toggle_fold_recursive_at_caret(wsap_editor_view *ev)
{
    struct wsap_syntax_fold enclosing;
    if (!ev || !ev->folds || !ev->syntax ||
        !find_enclosing_syntax_fold(ev->syntax, wsap_editor_view_cursor_line(ev), &enclosing)) return;
    if (editor_folds_hidden(ev->folds, enclosing.start_line + 1u)) unfold_recursive_at_caret(ev);
    else fold_recursive_at_caret(ev);
    invalidate_widget(&ev->widget);
}

bool wsap_dispatch_action(wsap_ide *ide, wsap_action_id id, const char *arg_json)
{
    if (!ide) {
        return false;
    }

    if (id <= WSAP_ACT_NONE || id >= WSAP_ACT_COUNT) return false;
    if (!wsap_action_enabled_for_focus(ide, id)) return true;
    if (ide->focus_part == WSAP_FOCUS_TERMINAL) {
        if (id == WSAP_ACT_EDITOR_COPY) id = WSAP_ACT_TERMINAL_COPY;
        else if (id == WSAP_ACT_EDITOR_PASTE) id = WSAP_ACT_TERMINAL_PASTE;
        else if (terminal_action(ide, id)) return true;
    }

    if (ide->focus_part == WSAP_FOCUS_GIT_PANEL && ide->modal_kind == WSAP_MODAL_NONE &&
        wsap_panels_git_list_action(ide, id)) {
        return true;
    }

    wsap_search_options *options = ide->focus_part == WSAP_FOCUS_SEARCH_PANEL || !ide->active_pane
        ? &ide->project_search_opts : &ide->active_pane->search_opts;
    switch (id) {
    case WSAP_ACT_NONE:
    case WSAP_ACT_COUNT:
        return false;

    /* --- App menu --- */
    case WSAP_ACT_APP_MENU_ACTIVATE_MENU_LEFT:
        activate_menu_item_at(ide, -1);
        return true;
    case WSAP_ACT_APP_MENU_ACTIVATE_MENU_RIGHT:
        activate_menu_item_at(ide, 1);
        return true;
    case WSAP_ACT_APP_MENU_OPEN_APPLICATION_MENU: {
        char name[64];
        int idx = 0;
        if (arg_str(arg_json, NULL, name, sizeof(name))) {
            for (int i = 0; i < WSAP_APP_MENU_COUNT; i++) {
                if (!strcasecmp(name, wsap_app_menu_names[i])) {
                    idx = i;
                    break;
                }
            }
        }
        ide->app_menu_index = idx;
        if (!ide->headless) {
            wsap_panels_open_app_menu(ide, idx);
        }
        return true;
    }

    /* --- Branch picker & branches --- */
    case WSAP_ACT_BRANCH_PICKER_CYCLE_BRANCH_FILTER:
        toggle_branch_filter(ide);
        return true;
    case WSAP_ACT_BRANCH_PICKER_DELETE_BRANCH:
        delete_selected_branch(ide, false);
        return true;
    case WSAP_ACT_BRANCH_PICKER_FORCE_DELETE_BRANCH:
        delete_selected_branch(ide, true);
        return true;
    case WSAP_ACT_BRANCH_PICKER_TOGGLE_FILTER_MENU:
        toggle_branch_filter(ide);
        return true;
    case WSAP_ACT_BRANCHES_OPEN_RECENT:
        wsap_modals_open(ide, WSAP_MODAL_BRANCHES);
        return true;

    /* --- Buffer search --- */
    case WSAP_ACT_BUFFER_SEARCH_DEPLOY:
        deploy_buffer_search(ide, false, arg_bool(arg_json, "selection_search_enabled", false));
        return true;
    case WSAP_ACT_BUFFER_SEARCH_DEPLOY_REPLACE:
        deploy_buffer_search(ide, true, false);
        return true;
    case WSAP_ACT_BUFFER_SEARCH_DISMISS:
        if (ide->active_pane) {
            wsap_ide_pane_set_search_open(ide, ide->active_pane, false, false, false);
        }
        return true;
    case WSAP_ACT_BUFFER_SEARCH_FOCUS_EDITOR:
        focus_workspace_editor(ide);
        return true;
    case WSAP_ACT_BUFFER_SEARCH_USE_SELECTION_FOR_FIND:
        deploy_buffer_search(ide, false, true);
        return true;

    /* --- Call hierarchy --- */
    case WSAP_ACT_CALL_HIERARCHY_SHOW_INCOMING_CALLS:
        ide->call_hier_incoming = true;
        ide->call_hier_open = true;
        ide->focus_part = WSAP_FOCUS_CALL_HIERARCHY;
        wsap_ide_activate_dock_panel(ide, WSAP_PANEL_CALL_HIERARCHY);
        return true;
    case WSAP_ACT_CALL_HIERARCHY_TOGGLE_DIRECTION:
        ide->call_hier_incoming = !ide->call_hier_incoming;
        ide->call_hier_open = true;
        wsap_ide_activate_dock_panel(ide, WSAP_PANEL_CALL_HIERARCHY);
        wsap_ide_show_toast(ide, ide->call_hier_incoming ? "Showing incoming calls" : "Showing outgoing calls", NULL);
        return true;

    /* --- Command palette --- */
    case WSAP_ACT_COMMAND_PALETTE_REMOVE_SELECTED:
        wsap_modals_remove_selected(ide);
        return true;
    case WSAP_ACT_COMMAND_PALETTE_TOGGLE:
        if (ide->modal_kind == WSAP_MODAL_COMMAND_PALETTE) {
            wsap_modals_close(ide);
        } else {
            wsap_modals_open(ide, WSAP_MODAL_COMMAND_PALETTE);
        }
        return true;

    case WSAP_ACT_PYTHON_SELECT_INTERPRETER:
        wsap_modals_open(ide, WSAP_MODAL_PYTHON_VENVS);
        return true;
    case WSAP_ACT_PYTHON_RUN_SELECTION:
    case WSAP_ACT_PYTHON_SHOW_CONSOLE:
    case WSAP_ACT_PYTHON_CLOSE_CONSOLE:
    case WSAP_ACT_PYTHON_CLEAR_CONSOLE:
    case WSAP_ACT_PYTHON_INTERRUPT_CONSOLE:
    case WSAP_ACT_PYTHON_RUN_TEST_AT_CURSOR:
    case WSAP_ACT_PYTHON_RUN_TESTS_IN_FILE:
    case WSAP_ACT_PYTHON_RERUN_FAILED_TESTS:
    case WSAP_ACT_PYTHON_STOP_TESTS:
    case WSAP_ACT_PYTHON_SHOW_TESTS:
    case WSAP_ACT_PYTHON_RUN_FILE:
    case WSAP_ACT_PYTHON_DEBUG_FILE:
        wsap_python_action(ide, id);
        return true;

    /* --- Console & debugger --- */
    case WSAP_ACT_CONSOLE_WATCH_EXPRESSION:
        wsap_ide_activate_dock_panel(ide, WSAP_PANEL_CONSOLE);
        wsap_modals_open_prompt(ide, WSAP_PROMPT_ADD_WATCH, "Add Watch Expression", "");
        return true;
    case WSAP_ACT_DEBUG_PANEL_TOGGLE_FOCUS:
        toggle_tool(ide, WSAP_PANEL_DEBUG, WSAP_FOCUS_DEBUG_PANEL);
        return true;
    case WSAP_ACT_DEBUGGER_CONTINUE:
        if (ide->dap && wsap_dap_continue(ide->dap)) {
            wsap_ide_show_toast(ide, "Debugger continued", NULL);
        } else {
            wsap_ide_show_toast(ide, "No active debug session", NULL);
        }
        return true;
    case WSAP_ACT_DEBUGGER_PAUSE:
        if (ide->dap && wsap_dap_pause(ide->dap)) {
            wsap_ide_show_toast(ide, "Debugger paused", NULL);
        } else {
            wsap_ide_show_toast(ide, "No active debug session", NULL);
        }
        return true;
    case WSAP_ACT_DEBUGGER_STEP_OVER:
        if (!ide->dap || !wsap_dap_step_over(ide->dap)) {
            wsap_ide_show_toast(ide, "No active debug session", NULL);
        }
        return true;
    case WSAP_ACT_DEBUGGER_STEP_INTO:
        if (!ide->dap || !wsap_dap_step_into(ide->dap)) {
            wsap_ide_show_toast(ide, "No active debug session", NULL);
        }
        return true;
    case WSAP_ACT_DEBUGGER_STEP_OUT:
        if (!ide->dap || !wsap_dap_step_out(ide->dap)) {
            wsap_ide_show_toast(ide, "No active debug session", NULL);
        }
        return true;
    case WSAP_ACT_DEBUGGER_STOP: {
        bool downloading = wsap_debug_downloading(ide);
        if (wsap_debug_cancel_launch(ide)) {
            wsap_ide_show_toast(ide, downloading ? "Download canceled" : "Build canceled", NULL);
        } else if (ide->dap && wsap_dap_stop(ide->dap)) {
            wsap_panels_rebuild_for(ide, WSAP_PANEL_DEBUG);
            wsap_ide_show_toast(ide, "Debug session stopped", NULL);
        } else {
            wsap_ide_show_toast(ide, "No active debug session", NULL);
        }
        return true;
    }
    case WSAP_ACT_DEBUGGER_RERUN:
    case WSAP_ACT_DEBUGGER_RERUN_SESSION:
        if (!wsap_dap_direct_launch(ide->dap) && !wsap_ide_reload_debug_configs(ide)) return true;
        if (!wsap_dap_rerun_config(ide->dap)) {
            if (!wsap_dap_config_count(ide->dap) && wsap_python_source(wsap_ide_active_tab(ide)))
                wsap_python_action(ide, WSAP_ACT_PYTHON_DEBUG_FILE);
            else open_debug_picker(ide);
        } else if (wsap_debug_rerun(ide) && !ide->pending_launch) {
            wsap_ide_show_toast(ide, "Restarted debug session", NULL);
        }
        return true;
    case WSAP_ACT_DEBUGGER_START:
        if (!wsap_ide_reload_debug_configs(ide)) return true;
        if (!wsap_dap_config_count(ide->dap) && wsap_python_source(wsap_ide_active_tab(ide))) {
            wsap_python_action(ide, WSAP_ACT_PYTHON_DEBUG_FILE);
        } else if (ide->headless || !wsap_dap_config_count(ide->dap)) {
            open_debug_picker(ide);
        } else {
            wsap_debug_start(ide, wsap_dap_config_get(ide->dap, 0u));
        }
        return true;
    case WSAP_ACT_DEBUGGER_NEXT_BREAKPOINT_PROPERTY:
        ide->var_selected++;
        wsap_panels_rebuild_for(ide, WSAP_PANEL_DEBUG);
        return true;
    case WSAP_ACT_DEBUGGER_PREVIOUS_BREAKPOINT_PROPERTY:
        if (ide->var_selected > 0u) ide->var_selected--;
        wsap_panels_rebuild_for(ide, WSAP_PANEL_DEBUG);
        return true;
    case WSAP_ACT_DEBUGGER_TOGGLE_ENABLE_BREAKPOINT: {
        wsap_editor_view *ev = wsap_ide_active_editor(ide);
        if (ev) {
            uint32_t ln = wsap_editor_view_cursor_line(ev);
            const struct wsap_breakpoint *bp = wsap_breakpoints_find(&ev->breakpoints, ln);
            if (bp) {
                wsap_breakpoints_set_enabled(&ev->breakpoints, ln, !bp->enabled);
                breakpoint_changed(ev, ln);
            } else {
                toggle_editor_breakpoint(ide, ev);
            }
        }
        return true;
    }
    case WSAP_ACT_DEBUGGER_TOGGLE_EXPAND_ITEM:
    case WSAP_ACT_VARIABLE_LIST_EXPAND_SELECTED_ENTRY:
        wsap_panels_debug_expand_selected(ide);
        return true;
    case WSAP_ACT_DEBUGGER_TOGGLE_SESSION_PICKER:
        wsap_modals_open(ide, WSAP_MODAL_DEBUG_SESSIONS);
        return true;
    case WSAP_ACT_DEBUGGER_TOGGLE_THREAD_PICKER:
        if (ide->dap) wsap_dap_request_threads(ide->dap);
        wsap_modals_open(ide, WSAP_MODAL_DEBUG_THREADS);
        return true;
    case WSAP_ACT_DEBUGGER_UNSET_BREAKPOINT: {
        wsap_editor_view *ev = wsap_ide_active_editor(ide);
        if (ev) {
            uint32_t ln = wsap_editor_view_cursor_line(ev);
            if (wsap_breakpoints_find(&ev->breakpoints, ln)) {
                wsap_breakpoints_toggle(&ev->breakpoints, ln);
                breakpoint_changed(ev, ln);
            }
        }
        return true;
    }

    case WSAP_ACT_DEV_START_PERFORMANCE_RECORDING:
        wsap_recording_start(ide);
        return true;
    case WSAP_ACT_DEV_STOP_AND_SAVE_PERFORMANCE_RECORDING:
        wsap_recording_request_save(ide, false);
        return true;
    case WSAP_ACT_DEV_DISCARD_PERFORMANCE_RECORDING:
        wsap_recording_request_discard(ide);
        return true;

    /* --- Developer overlays --- */
    case WSAP_ACT_DEV_RESET_FRAME_OVERLAY_STATS:
        wsap_ide_reset_frame_stats(ide);
        wsap_ide_show_toast(ide, "Frame overlay stats reset", NULL);
        return true;
    case WSAP_ACT_DEV_TOGGLE_FPS_OVERLAY:
        ide->settings.show_fps_overlay = !ide->settings.show_fps_overlay;
        wsap_ide_apply_fps_overlay_settings(ide);
        wsap_panels_refresh_settings(ide);
        wsap_ide_show_toast(ide, ide->show_fps ? "FPS overlay enabled" : "FPS overlay hidden", NULL);
        return true;
    case WSAP_ACT_DEV_TOGGLE_INSPECTOR:
        ide->show_inspector = !ide->show_inspector;
        wsap_ide_show_toast(ide, ide->show_inspector ? "Inspector enabled" : "Inspector hidden", NULL);
        return true;

    /* --- Diagnostics (center pane tab, matching Zed) --- */
    case WSAP_ACT_DIAGNOSTICS_CHECK_WORKSPACE:
        wsap_ide_check_workspace(ide);
        return true;
    case WSAP_ACT_DIAGNOSTICS_STOP_WORKSPACE_CHECKS:
        wsap_ide_stop_workspace_checks(ide);
        return true;
    case WSAP_ACT_DIAGNOSTICS_DEPLOY: {
        wsap_pane *pane = ide->active_pane;
        for (size_t i = 0; pane && i < pane->tab_count; ++i) {
            if (pane->tabs[i]->kind != WSAP_ITEM_DIAGNOSTICS) continue;
            if (pane->active_index != i) wsap_ide_activate_tab(ide, pane, i);
            else if (ide->focus_part != WSAP_FOCUS_DIAGNOSTICS || ide->focused_dock >= 0)
                wsap_ide_focus_active_content(ide);
            wsap_ide_refresh_diagnostics(ide);
            return true;
        }
        wsap_ide_open_special_tab(ide, WSAP_ITEM_DIAGNOSTICS, "Diagnostics", NULL);
        return true;
    }
    case WSAP_ACT_DIAGNOSTICS_TOGGLE_DIAGNOSTICS_REFRESH:
        ide->diag_refresh_paused = !ide->diag_refresh_paused;
        wsap_ide_refresh_diagnostics(ide);
        wsap_ide_show_toast(ide, ide->diag_refresh_paused ? "Diagnostics refresh paused" : "Diagnostics refresh resumed", NULL);
        return true;

    /* --- Editor movement and selection --- */
    case WSAP_ACT_EDITOR_MOVE_LEFT:
    case WSAP_ACT_EDITOR_MOVE_RIGHT:
    case WSAP_ACT_EDITOR_MOVE_UP:
    case WSAP_ACT_EDITOR_MOVE_DOWN:
    case WSAP_ACT_EDITOR_MOVE_PAGE_UP:
    case WSAP_ACT_EDITOR_MOVE_PAGE_DOWN:
    case WSAP_ACT_EDITOR_MOVE_TO_BEGINNING:
    case WSAP_ACT_EDITOR_MOVE_TO_END:
    case WSAP_ACT_EDITOR_MOVE_TO_BEGINNING_OF_LINE:
    case WSAP_ACT_EDITOR_MOVE_TO_END_OF_LINE:
    case WSAP_ACT_EDITOR_MOVE_TO_START_OF_PARAGRAPH:
    case WSAP_ACT_EDITOR_MOVE_TO_END_OF_PARAGRAPH:
    case WSAP_ACT_EDITOR_MOVE_TO_PREVIOUS_WORD_START:
    case WSAP_ACT_EDITOR_MOVE_TO_NEXT_WORD_END:
    case WSAP_ACT_EDITOR_MOVE_TO_PREVIOUS_SUBWORD_START:
    case WSAP_ACT_EDITOR_MOVE_TO_NEXT_SUBWORD_END:
    case WSAP_ACT_EDITOR_MOVE_TO_START_OF_EXCERPT:
    case WSAP_ACT_EDITOR_MOVE_TO_START_OF_NEXT_EXCERPT:
    case WSAP_ACT_EDITOR_MOVE_TO_ENCLOSING_BRACKET:
    case WSAP_ACT_EDITOR_SELECT_LEFT:
    case WSAP_ACT_EDITOR_SELECT_RIGHT:
    case WSAP_ACT_EDITOR_SELECT_UP:
    case WSAP_ACT_EDITOR_SELECT_DOWN:
    case WSAP_ACT_EDITOR_SELECT_PAGE_UP:
    case WSAP_ACT_EDITOR_SELECT_PAGE_DOWN:
    case WSAP_ACT_EDITOR_SELECT_TO_BEGINNING:
    case WSAP_ACT_EDITOR_SELECT_TO_END:
    case WSAP_ACT_EDITOR_SELECT_TO_BEGINNING_OF_LINE:
    case WSAP_ACT_EDITOR_SELECT_TO_END_OF_LINE:
    case WSAP_ACT_EDITOR_SELECT_TO_START_OF_PARAGRAPH:
    case WSAP_ACT_EDITOR_SELECT_TO_END_OF_PARAGRAPH:
    case WSAP_ACT_EDITOR_SELECT_TO_PREVIOUS_WORD_START:
    case WSAP_ACT_EDITOR_SELECT_TO_NEXT_WORD_END:
    case WSAP_ACT_EDITOR_SELECT_TO_PREVIOUS_SUBWORD_START:
    case WSAP_ACT_EDITOR_SELECT_TO_NEXT_SUBWORD_END:
    case WSAP_ACT_EDITOR_SELECT_TO_START_OF_EXCERPT:
    case WSAP_ACT_EDITOR_SELECT_TO_START_OF_NEXT_EXCERPT:
        apply_editor_move_or_select(ide, id, arg_json);
        return true;

    case WSAP_ACT_EDITOR_LINE_UP:
        wsap_editor_view_scroll_rows(wsap_ide_active_editor(ide), -1);
        return true;
    case WSAP_ACT_EDITOR_LINE_DOWN:
        wsap_editor_view_scroll_rows(wsap_ide_active_editor(ide), 1);
        return true;
    case WSAP_ACT_EDITOR_PAGE_UP: {
        wsap_editor_view *ev = wsap_ide_active_editor(ide);
        if (ev) wsap_editor_view_scroll_rows(ev, -(int)wsap_editor_view_page_lines(ev));
        return true;
    }
    case WSAP_ACT_EDITOR_PAGE_DOWN: {
        wsap_editor_view *ev = wsap_ide_active_editor(ide);
        if (ev) wsap_editor_view_scroll_rows(ev, (int)wsap_editor_view_page_lines(ev));
        return true;
    }
    case WSAP_ACT_EDITOR_SCROLL_CURSOR_CENTER:
        wsap_editor_view_center_caret(wsap_ide_active_editor(ide));
        return true;

    /* --- Editor multi-cursor & selection --- */
    case WSAP_ACT_EDITOR_ADD_SELECTION_ABOVE: {
        wsap_editor_view *ev = wsap_ide_active_editor(ide);
        if (ev && ev->doc) {
            wsap_cursors_snapshot_push(&ev->cursors);
            wsap_cursors_add_above(&ev->cursors, ev->doc);
            refresh_editor(ide, ev);
        }
        return true;
    }
    case WSAP_ACT_EDITOR_ADD_SELECTION_BELOW: {
        wsap_editor_view *ev = wsap_ide_active_editor(ide);
        if (ev && ev->doc) {
            wsap_cursors_snapshot_push(&ev->cursors);
            wsap_cursors_add_below(&ev->cursors, ev->doc);
            refresh_editor(ide, ev);
        }
        return true;
    }
    case WSAP_ACT_EDITOR_SELECT_NEXT:
    case WSAP_ACT_EDITOR_SELECT_PREVIOUS: {
        wsap_editor_view *ev = wsap_ide_active_editor(ide);
        if (ev && ev->doc) {
            bool forward = id == WSAP_ACT_EDITOR_SELECT_NEXT;
            bool sensitive = ide->active_pane && ide->active_pane->search_opts.case_sensitive;
            bool changed;
            wsap_cursors_snapshot_push(&ev->cursors);
            if (arg_bool(arg_json, "replace_newest", false)) {
                changed = wsap_cursors_skip_match(&ev->cursors, ev->doc, forward, sensitive);
            } else if (forward) {
                changed = wsap_cursors_select_next_match(&ev->cursors, ev->doc, sensitive);
            } else {
                changed = wsap_cursors_select_prev_match(&ev->cursors, ev->doc, sensitive);
            }
            if (changed) refresh_editor(ide, ev);
        }
        return true;
    }
    case WSAP_ACT_EDITOR_SELECT_ALL_MATCHES: {
        wsap_editor_view *ev = wsap_ide_active_editor(ide);
        if (ev && ev->doc) {
            bool sensitive = ide->active_pane && ide->active_pane->search_opts.case_sensitive;
            wsap_cursors_snapshot_push(&ev->cursors);
            wsap_cursors_select_all_matches(&ev->cursors, ev->doc, sensitive);
            refresh_editor(ide, ev);
        }
        return true;
    }
    case WSAP_ACT_EDITOR_SELECT_LINE: {
        wsap_editor_view *ev = wsap_ide_active_editor(ide);
        if (ev && ev->doc) {
            wsap_cursors_snapshot_push(&ev->cursors);
            wsap_cursors_select_line(&ev->cursors, ev->doc);
            refresh_editor(ide, ev);
        }
        return true;
    }
    case WSAP_ACT_EDITOR_SELECT_ALL: {
        wsap_editor_view *ev = wsap_ide_active_editor(ide);
        if (ev && ev->doc) {
            wsap_cursors_snapshot_push(&ev->cursors);
            wsap_cursors_select_all(&ev->cursors, ev->doc);
            refresh_editor(ide, ev);
        }
        return true;
    }
    case WSAP_ACT_EDITOR_UNDO_SELECTION: {
        wsap_editor_view *ev = wsap_ide_active_editor(ide);
        if (ev && ev->doc) {
            wsap_cursors_undo(&ev->cursors, ev->doc);
            refresh_editor(ide, ev);
        }
        return true;
    }
    case WSAP_ACT_EDITOR_REDO_SELECTION: {
        wsap_editor_view *ev = wsap_ide_active_editor(ide);
        if (ev && ev->doc) {
            wsap_cursors_redo(&ev->cursors, ev->doc);
            refresh_editor(ide, ev);
        }
        return true;
    }

    /* --- Editor editing --- */
    case WSAP_ACT_EDITOR_BACKSPACE: {
        wsap_editor_view *ev = wsap_ide_active_editor(ide);
        if (ev && ev->doc && !ev->read_only) {
            wsap_edit_backspace(&ev->cursors, ev->doc);
            wsap_dispatch_refresh_edit(ide, ev);
        }
        return true;
    }
    case WSAP_ACT_EDITOR_DELETE: {
        wsap_editor_view *ev = wsap_ide_active_editor(ide);
        if (ev && ev->doc && !ev->read_only) {
            wsap_edit_delete(&ev->cursors, ev->doc);
            wsap_dispatch_refresh_edit(ide, ev);
        }
        return true;
    }
    case WSAP_ACT_EDITOR_DELETE_LINE: {
        wsap_editor_view *ev = wsap_ide_active_editor(ide);
        if (ev && ev->doc && !ev->read_only) {
            editor_document_break_undo(ev->doc);
            wsap_edit_delete_line(&ev->cursors, ev->doc);
            wsap_dispatch_refresh_edit(ide, ev);
        }
        return true;
    }
    case WSAP_ACT_EDITOR_DELETE_TO_BEGINNING_OF_LINE: {
        wsap_editor_view *ev = wsap_ide_active_editor(ide);
        if (ev && ev->doc && !ev->read_only) {
            editor_document_break_undo(ev->doc);
            wsap_edit_delete_to_line_start(&ev->cursors, ev->doc);
            wsap_dispatch_refresh_edit(ide, ev);
        }
        return true;
    }
    case WSAP_ACT_EDITOR_DELETE_TO_END_OF_LINE: {
        wsap_editor_view *ev = wsap_ide_active_editor(ide);
        if (ev && ev->doc && !ev->read_only) {
            editor_document_break_undo(ev->doc);
            wsap_edit_delete_to_line_end(&ev->cursors, ev->doc);
            wsap_dispatch_refresh_edit(ide, ev);
        }
        return true;
    }
    case WSAP_ACT_EDITOR_DELETE_TO_NEXT_WORD_END: {
        wsap_editor_view *ev = wsap_ide_active_editor(ide);
        if (ev && ev->doc && !ev->read_only) {
            wsap_edit_delete_word_next(&ev->cursors, ev->doc);
            wsap_dispatch_refresh_edit(ide, ev);
        }
        return true;
    }
    case WSAP_ACT_EDITOR_DELETE_TO_PREVIOUS_WORD_START: {
        wsap_editor_view *ev = wsap_ide_active_editor(ide);
        if (ev && ev->doc && !ev->read_only) {
            wsap_edit_delete_word_prev(&ev->cursors, ev->doc);
            wsap_dispatch_refresh_edit(ide, ev);
        }
        return true;
    }
    case WSAP_ACT_EDITOR_DELETE_TO_NEXT_SUBWORD_END: {
        wsap_editor_view *ev = wsap_ide_active_editor(ide);
        if (ev && ev->doc && !ev->read_only) {
            wsap_edit_delete_subword_next(&ev->cursors, ev->doc);
            wsap_dispatch_refresh_edit(ide, ev);
        }
        return true;
    }
    case WSAP_ACT_EDITOR_DELETE_TO_PREVIOUS_SUBWORD_START: {
        wsap_editor_view *ev = wsap_ide_active_editor(ide);
        if (ev && ev->doc && !ev->read_only) {
            wsap_edit_delete_subword_prev(&ev->cursors, ev->doc);
            wsap_dispatch_refresh_edit(ide, ev);
        }
        return true;
    }
    case WSAP_ACT_EDITOR_NEWLINE:
    case WSAP_ACT_EDITOR_NEWLINE_ABOVE:
    case WSAP_ACT_EDITOR_NEWLINE_BELOW: {
        wsap_editor_view *ev = wsap_ide_active_editor(ide);
        enum wsap_newline where = id == WSAP_ACT_EDITOR_NEWLINE         ? WSAP_NEWLINE_HERE
                                  : id == WSAP_ACT_EDITOR_NEWLINE_ABOVE ? WSAP_NEWLINE_ABOVE
                                                                        : WSAP_NEWLINE_BELOW;
        if (wsap_editor_view_newline(ev, where)) wsap_dispatch_refresh_edit(ide, ev);
        return true;
    }
    case WSAP_ACT_EDITOR_TAB: {
        wsap_editor_view *ev = wsap_ide_active_editor(ide);
        if (ev && ev->doc && !ev->read_only) {
            editor_document_break_undo(ev->doc);
            wsap_edit_tab(&ev->cursors, ev->doc, ev->tab_size, ev->soft_tabs);
            wsap_dispatch_refresh_edit(ide, ev);
        }
        return true;
    }
    case WSAP_ACT_EDITOR_BACKTAB: {
        wsap_editor_view *ev = wsap_ide_active_editor(ide);
        if (ev && ev->doc && !ev->read_only) {
            editor_document_break_undo(ev->doc);
            wsap_edit_backtab(&ev->cursors, ev->doc, ev->tab_size, ev->soft_tabs);
            wsap_dispatch_refresh_edit(ide, ev);
        }
        return true;
    }
    case WSAP_ACT_EDITOR_INDENT: {
        wsap_editor_view *ev = wsap_ide_active_editor(ide);
        if (ev && ev->doc && !ev->read_only) {
            editor_document_break_undo(ev->doc);
            wsap_edit_indent(&ev->cursors, ev->doc, ev->tab_size, ev->soft_tabs);
            wsap_dispatch_refresh_edit(ide, ev);
        }
        return true;
    }
    case WSAP_ACT_EDITOR_OUTDENT: {
        wsap_editor_view *ev = wsap_ide_active_editor(ide);
        if (ev && ev->doc && !ev->read_only) {
            editor_document_break_undo(ev->doc);
            wsap_edit_outdent(&ev->cursors, ev->doc, ev->tab_size, ev->soft_tabs);
            wsap_dispatch_refresh_edit(ide, ev);
        }
        return true;
    }
    case WSAP_ACT_EDITOR_MOVE_LINE_UP: {
        wsap_editor_view *ev = wsap_ide_active_editor(ide);
        if (ev && ev->doc && !ev->read_only && ev->cursors.count > 0u) {
            uint64_t from = wsap_cursor_start(*wsap_cursors_primary(&ev->cursors));
            wsap_edit_move_line_up(&ev->cursors, ev->doc);
            wsap_editor_vim_moved(ev, from);
            wsap_dispatch_refresh_edit(ide, ev);
        }
        return true;
    }
    case WSAP_ACT_EDITOR_MOVE_LINE_DOWN: {
        wsap_editor_view *ev = wsap_ide_active_editor(ide);
        if (ev && ev->doc && !ev->read_only && ev->cursors.count > 0u) {
            uint64_t from = wsap_cursor_start(*wsap_cursors_primary(&ev->cursors));
            wsap_edit_move_line_down(&ev->cursors, ev->doc);
            wsap_editor_vim_moved(ev, from);
            wsap_dispatch_refresh_edit(ide, ev);
        }
        return true;
    }
    case WSAP_ACT_EDITOR_DUPLICATE_LINE_UP: {
        wsap_editor_view *ev = wsap_ide_active_editor(ide);
        if (ev && ev->doc && !ev->read_only) {
            editor_document_break_undo(ev->doc);
            wsap_edit_duplicate_line_up(&ev->cursors, ev->doc);
            wsap_dispatch_refresh_edit(ide, ev);
        }
        return true;
    }
    case WSAP_ACT_EDITOR_DUPLICATE_LINE_DOWN: {
        wsap_editor_view *ev = wsap_ide_active_editor(ide);
        if (ev && ev->doc && !ev->read_only) {
            editor_document_break_undo(ev->doc);
            wsap_edit_duplicate_line_down(&ev->cursors, ev->doc);
            wsap_dispatch_refresh_edit(ide, ev);
        }
        return true;
    }
    case WSAP_ACT_EDITOR_SORT_LINES_ASCENDING:
    case WSAP_ACT_EDITOR_SORT_LINES_DESCENDING:
    case WSAP_ACT_EDITOR_REMOVE_DUPLICATE_LINES: {
        wsap_editor_view *ev = wsap_ide_active_editor(ide);
        if (!ev || !ev->doc || ev->read_only) return true;
        enum wsap_line_operation op = id == WSAP_ACT_EDITOR_REMOVE_DUPLICATE_LINES ? WSAP_LINES_UNIQUE
            : id == WSAP_ACT_EDITOR_SORT_LINES_DESCENDING ? WSAP_LINES_DESCENDING : WSAP_LINES_ASCENDING;
        uint64_t revision = editor_document_revision(ev->doc);
        if (!wsap_edit_transform_lines(&ev->cursors, ev->doc, op))
            wsap_ide_show_toast(ide, "Could not update the selected lines", NULL);
        else if (revision != editor_document_revision(ev->doc))
            wsap_dispatch_refresh_edit(ide, ev);
        return true;
    }
    case WSAP_ACT_EDITOR_JOIN_LINES: {
        wsap_editor_view *ev = wsap_ide_active_editor(ide);
        if (ev && ev->doc && !ev->read_only) {
            editor_document_break_undo(ev->doc);
            wsap_edit_join_lines(&ev->cursors, ev->doc);
            wsap_dispatch_refresh_edit(ide, ev);
        }
        return true;
    }
    case WSAP_ACT_EDITOR_REWRAP: {
        wsap_editor_view *ev = wsap_ide_active_editor(ide);
        if (ev && ev->doc && !ev->read_only) {
            int64_t width = arg_int(arg_json, "width", 0);
            if (width <= 0) {
                width = arg_int(arg_json, "column", 0);
            }
            if (width <= 0) {
                width = arg_int(arg_json, "preferred_line_length", 0);
            }
            if (width <= 0 && ev->soft_wrap && ev->cell_w > 0 &&
                ev->widget.bounds.width > ev->gutter_w + 16) {
                width = (int64_t)((ev->widget.bounds.width - ev->gutter_w - 16) / ev->cell_w);
                if (width > 240) {
                    width = 240;
                }
            }
            if (width <= 0) {
                width = 80;
            } else if (width < 20) {
                width = 20;
            } else if (width > 500) {
                width = 500;
            }
            editor_document_break_undo(ev->doc);
            wsap_edit_rewrap(&ev->cursors, ev->doc, (uint32_t)width);
            wsap_dispatch_refresh_edit(ide, ev);
        }
        return true;
    }
    case WSAP_ACT_EDITOR_TRANSPOSE: {
        wsap_editor_view *ev = wsap_ide_active_editor(ide);
        if (ev && ev->doc && !ev->read_only) {
            editor_document_break_undo(ev->doc);
            wsap_edit_transpose(&ev->cursors, ev->doc);
            wsap_dispatch_refresh_edit(ide, ev);
        }
        return true;
    }
    case WSAP_ACT_EDITOR_TOGGLE_COMMENTS: {
        wsap_editor_view *ev = wsap_ide_active_editor(ide);
        if (ev && ev->doc && !ev->read_only) {
            editor_document_break_undo(ev->doc);
            wsap_edit_toggle_line_comment(&ev->cursors, ev->doc, editor_line_comment(ev));
            if (arg_bool(arg_json, "advance_downwards", false)) {
                wsap_cursors_move_down(&ev->cursors, ev->doc, false);
            }
            wsap_dispatch_refresh_edit(ide, ev);
        }
        return true;
    }
    case WSAP_ACT_EDITOR_TOGGLE_BLOCK_COMMENTS: {
        wsap_editor_view *ev = wsap_ide_active_editor(ide);
        if (ev && ev->doc && !ev->read_only) {
            const char *open = NULL, *close = NULL;
            if (editor_block_comment(ev, &open, &close)) {
                editor_document_break_undo(ev->doc);
                wsap_edit_toggle_block_comment(&ev->cursors, ev->doc, open, close);
                wsap_dispatch_refresh_edit(ide, ev);
            }
        }
        return true;
    }
    case WSAP_ACT_EDITOR_KILL_RING_CUT: {
        wsap_editor_view *ev = wsap_ide_active_editor(ide);
        if (ev && ev->doc && !ev->read_only) {
            editor_document_break_undo(ev->doc);
            wsap_edit_cut_to_line_end(&ev->cursors, ev->doc, &ev->kill_ring);
            wsap_dispatch_refresh_edit(ide, ev);
        }
        return true;
    }
    case WSAP_ACT_EDITOR_KILL_RING_YANK: {
        wsap_editor_view *ev = wsap_ide_active_editor(ide);
        if (ev && ev->doc && !ev->read_only) {
            editor_document_break_undo(ev->doc);
            wsap_edit_yank(&ev->cursors, ev->doc, &ev->kill_ring);
            wsap_dispatch_refresh_edit(ide, ev);
        }
        return true;
    }

    /* --- Editor clipboard & undo/redo --- */
    case WSAP_ACT_EDITOR_COPY: {
        wsap_editor_view *ev = wsap_ide_active_editor(ide);
        if (ev) {
            char *text = wsap_editor_view_copy_selection(ev);
            if (text) {
                copy_text_to_clipboard(ide, text);
                wsap_ide_show_toast(ide, "Copied selection", NULL);
                free(text);
            }
        }
        return true;
    }
    case WSAP_ACT_EDITOR_CUT: {
        wsap_editor_view *ev = wsap_ide_active_editor(ide);
        if (ev && !ev->read_only) {
            char *text = wsap_editor_view_cut_selection(ev);
            if (text) {
                copy_text_to_clipboard(ide, text);
                free(text);
                wsap_dispatch_refresh_edit(ide, ev);
            }
        }
        return true;
    }
    case WSAP_ACT_EDITOR_PASTE:
        wui_tk_surface_paste_text(wui_tk_widget_surface(ide->ui_root));
        return true;
    case WSAP_ACT_EDITOR_COPY_PATH: {
        const char *path = active_file_path(ide);
        if (path) {
            wsap_dispatch_copy_path(ide, path, false);
        } else {
            wsap_ide_show_toast(ide, "No active file path", NULL);
        }
        return true;
    }
    case WSAP_ACT_VIM_SCROLL_DOWN:
    case WSAP_ACT_VIM_SCROLL_UP:
    case WSAP_ACT_VIM_PAGE_DOWN:
    case WSAP_ACT_VIM_PAGE_UP:
    case WSAP_ACT_VIM_LINE_DOWN:
    case WSAP_ACT_VIM_LINE_UP:
    case WSAP_ACT_VIM_INCREMENT:
    case WSAP_ACT_VIM_DECREMENT:
    case WSAP_ACT_VIM_REDO: {
        static const char KEYS[] = {
            [WSAP_ACT_VIM_SCROLL_DOWN - WSAP_ACT_VIM_DECREMENT] = 'd',
            [WSAP_ACT_VIM_SCROLL_UP - WSAP_ACT_VIM_DECREMENT] = 'u',
            [WSAP_ACT_VIM_PAGE_DOWN - WSAP_ACT_VIM_DECREMENT] = 'f',
            [WSAP_ACT_VIM_PAGE_UP - WSAP_ACT_VIM_DECREMENT] = 'b',
            [WSAP_ACT_VIM_LINE_DOWN - WSAP_ACT_VIM_DECREMENT] = 'e',
            [WSAP_ACT_VIM_LINE_UP - WSAP_ACT_VIM_DECREMENT] = 'y',
            [WSAP_ACT_VIM_INCREMENT - WSAP_ACT_VIM_DECREMENT] = 'a',
            [WSAP_ACT_VIM_DECREMENT - WSAP_ACT_VIM_DECREMENT] = 'x',
            [WSAP_ACT_VIM_REDO - WSAP_ACT_VIM_DECREMENT] = 'r',
        };
        wsap_editor_view *ev = wsap_ide_active_editor(ide);
        if (ev) wsap_editor_vim_control(ev, (uint32_t)KEYS[id - WSAP_ACT_VIM_DECREMENT]);
        return true;
    }
    case WSAP_ACT_EDITOR_UNDO: {
        wsap_editor_view *ev = wsap_ide_active_editor(ide);
        if (ev && ev->doc && !ev->read_only) {
            struct editor_edit_range range = { 0 };
            if (editor_document_undo(ev->doc, &range)) {
                wsap_editor_vim_cancel_visual(ev);
                uint64_t off = range.offset + range.length;
                wsap_cursors_set(&ev->cursors, off, off);
                wsap_cursors_normalize(&ev->cursors, ev->doc);
                wsap_dispatch_refresh_edit(ide, ev);
            }
        }
        return true;
    }
    case WSAP_ACT_EDITOR_REDO: {
        wsap_editor_view *ev = wsap_ide_active_editor(ide);
        if (ev && ev->doc && !ev->read_only) {
            struct editor_edit_range range = { 0 };
            if (editor_document_redo(ev->doc, &range)) {
                wsap_editor_vim_cancel_visual(ev);
                uint64_t off = range.offset + range.length;
                wsap_cursors_set(&ev->cursors, off, off);
                wsap_cursors_normalize(&ev->cursors, ev->doc);
                wsap_dispatch_refresh_edit(ide, ev);
            }
        }
        return true;
    }

    /* --- Editor folding --- */
    case WSAP_ACT_EDITOR_FOLD: {
        wsap_editor_view *ev = wsap_ide_active_editor(ide);
        if (ev && ev->folds) {
            struct wsap_syntax_fold enc;
            if (find_enclosing_syntax_fold(ev->syntax, wsap_editor_view_cursor_line(ev), &enc)) {
                editor_folds_add(ev->folds, enc.start_line, enc.end_line, NULL);
                wsap_editor_view_folded(ev);
            }
        }
        return true;
    }
    case WSAP_ACT_EDITOR_UNFOLD_LINES: {
        wsap_editor_view *ev = wsap_ide_active_editor(ide);
        if (ev) {
            uint32_t ln = wsap_editor_view_cursor_line(ev);
            unfold_matching_lines(ev, ln, ln, false);
        }
        return true;
    }
    case WSAP_ACT_EDITOR_TOGGLE_FOLD:
        toggle_fold_at_caret(wsap_ide_active_editor(ide));
        return true;
    case WSAP_ACT_EDITOR_FOLD_ALL: {
        wsap_editor_view *ev = wsap_ide_active_editor(ide);
        if (ev) wsap_editor_view_fold_at_level(ev, 0u);
        return true;
    }
    case WSAP_ACT_EDITOR_UNFOLD_ALL: {
        wsap_editor_view *ev = wsap_ide_active_editor(ide);
        if (ev) wsap_editor_view_unfold_all(ev);
        return true;
    }
    case WSAP_ACT_EDITOR_TOGGLE_FOLD_ALL: {
        wsap_editor_view *ev = wsap_ide_active_editor(ide);
        if (ev && ev->folds) {
            if (editor_folds_count(ev->folds) > 0u) wsap_editor_view_unfold_all(ev);
            else wsap_editor_view_fold_at_level(ev, 0u);
        }
        return true;
    }
    case WSAP_ACT_EDITOR_FOLD_RECURSIVE:
        fold_recursive_at_caret(wsap_ide_active_editor(ide));
        return true;
    case WSAP_ACT_EDITOR_TOGGLE_FOLD_RECURSIVE:
        toggle_fold_recursive_at_caret(wsap_ide_active_editor(ide));
        return true;
    case WSAP_ACT_EDITOR_UNFOLD_RECURSIVE:
        unfold_recursive_at_caret(wsap_ide_active_editor(ide));
        return true;
    case WSAP_ACT_EDITOR_FOLD_AT_LEVEL_1:
        if (wsap_ide_active_editor(ide)) wsap_editor_view_fold_at_level(wsap_ide_active_editor(ide), 0u);
        return true;
    case WSAP_ACT_EDITOR_FOLD_AT_LEVEL_2:
        if (wsap_ide_active_editor(ide)) wsap_editor_view_fold_at_level(wsap_ide_active_editor(ide), 1u);
        return true;
    case WSAP_ACT_EDITOR_FOLD_AT_LEVEL_3:
        if (wsap_ide_active_editor(ide)) wsap_editor_view_fold_at_level(wsap_ide_active_editor(ide), 2u);
        return true;
    case WSAP_ACT_EDITOR_FOLD_AT_LEVEL_4:
        if (wsap_ide_active_editor(ide)) wsap_editor_view_fold_at_level(wsap_ide_active_editor(ide), 3u);
        return true;
    case WSAP_ACT_EDITOR_FOLD_AT_LEVEL_5:
        if (wsap_ide_active_editor(ide)) wsap_editor_view_fold_at_level(wsap_ide_active_editor(ide), 4u);
        return true;
    case WSAP_ACT_EDITOR_FOLD_AT_LEVEL_6:
        if (wsap_ide_active_editor(ide)) wsap_editor_view_fold_at_level(wsap_ide_active_editor(ide), 5u);
        return true;
    case WSAP_ACT_EDITOR_FOLD_AT_LEVEL_7:
        if (wsap_ide_active_editor(ide)) wsap_editor_view_fold_at_level(wsap_ide_active_editor(ide), 6u);
        return true;
    case WSAP_ACT_EDITOR_FOLD_AT_LEVEL_8:
        if (wsap_ide_active_editor(ide)) wsap_editor_view_fold_at_level(wsap_ide_active_editor(ide), 7u);
        return true;
    case WSAP_ACT_EDITOR_FOLD_AT_LEVEL_9:
        if (wsap_ide_active_editor(ide)) wsap_editor_view_fold_at_level(wsap_ide_active_editor(ide), 8u);
        return true;

    /* --- Editor toggles & annotations --- */
    case WSAP_ACT_EDITOR_TOGGLE_LINE_NUMBERS: {
        ide->settings.line_numbers = (uint8_t)((ide->settings.line_numbers + 1u) % 3u);
        wsap_ide_sync_settings(ide);
        const char *mode = ide->settings.line_numbers == 0u ? "Line numbers: off"
                         : ide->settings.line_numbers == 1u ? "Line numbers: absolute"
                         : "Line numbers: relative";
        wsap_ide_show_toast(ide, mode, NULL);
        return true;
    }
    case WSAP_ACT_EDITOR_TOGGLE_SOFT_WRAP: {
        ide->settings.soft_wrap = !ide->settings.soft_wrap;
        wsap_ide_sync_settings(ide);
        wsap_ide_show_toast(ide, ide->settings.soft_wrap ? "Soft wrap enabled" : "Soft wrap disabled", NULL);
        return true;
    }
    case WSAP_ACT_EDITOR_TOGGLE_INLAY_HINTS: {
        ide->settings.inlay_hints = !ide->settings.inlay_hints;
        wsap_ide_sync_settings(ide);
        wsap_ide_show_toast(ide, ide->settings.inlay_hints ? "Inlay hints enabled" : "Inlay hints hidden", NULL);
        return true;
    }
    case WSAP_ACT_EDITOR_TOGGLE_BREAKPOINT:
        toggle_editor_breakpoint(ide, wsap_ide_active_editor(ide));
        return true;
    case WSAP_ACT_EDITOR_EDIT_BREAKPOINT_CONDITION:
    case WSAP_ACT_EDITOR_EDIT_LOG_BREAKPOINT: {
        wsap_editor_view *ev = wsap_ide_active_editor(ide);
        dispatch_state *slot = dispatch_cache_for(ide);
        if (ev && ev->doc && slot) {
            bool condition = id == WSAP_ACT_EDITOR_EDIT_BREAKPOINT_CONDITION;
            uint32_t ln = wsap_editor_view_cursor_line(ev);
            const struct wsap_breakpoint *bp = wsap_breakpoints_find(&ev->breakpoints, ln);
            const char *init = bp ? (condition ? bp->condition : bp->log_message) : "";
            slot->breakpoint = capture_origin(ide, 0);
            slot->bp_line = ln;
            slot->bp_condition = condition;
            wsap_modals_prompt_text(ide, condition ? "Breakpoint Condition" : "Log Breakpoint",
                                    condition ? "Stop when true (leave empty to clear)" :
                                                "Log message (leave empty to clear)",
                                    init, breakpoint_submit_cb, slot);
        }
        return true;
    }
    case WSAP_ACT_EDITOR_GO_TO_NEXT_CHANGE:
    case WSAP_ACT_EDITOR_GO_TO_HUNK: {
        if (step_diff(ide, 1)) return true;
        wsap_editor_view *ev = wsap_ide_active_editor(ide);
        uint32_t next = 0u;
        if (ev && wsap_diff_hunks_next(&ev->diff_hunks, wsap_editor_view_cursor_line(ev), &next)) {
            jump_editor_to_line(ide, ev, next);
        } else {
            wsap_ide_show_toast(ide, "No next change hunk", NULL);
        }
        return true;
    }
    case WSAP_ACT_EDITOR_GO_TO_PREVIOUS_CHANGE:
    case WSAP_ACT_EDITOR_GO_TO_PREVIOUS_HUNK: {
        if (step_diff(ide, -1)) return true;
        wsap_editor_view *ev = wsap_ide_active_editor(ide);
        uint32_t prev = 0u;
        if (ev && wsap_diff_hunks_prev(&ev->diff_hunks, wsap_editor_view_cursor_line(ev), &prev)) {
            jump_editor_to_line(ide, ev, prev);
        } else {
            wsap_ide_show_toast(ide, "No previous change hunk", NULL);
        }
        return true;
    }
    case WSAP_ACT_EDITOR_TOGGLE_SELECTED_DIFF_HUNKS: {
        const wsap_tab *shown = wsap_ide_active_tab(ide);
        wsap_editor_view *ev = wsap_ide_active_editor(ide);
        if (ev && !(shown && shown->diff_view)) wsap_ide_toggle_inline_change(ide, ev, wsap_editor_view_cursor_line(ev));
        return true;
    }
    case WSAP_ACT_EDITOR_EXPAND_ALL_DIFF_HUNKS: {
        const wsap_tab *shown = wsap_ide_active_tab(ide);
        if (shown && shown->diff_view) {
            wsap_diff_view_toggle_unchanged(shown->diff_view);
            return true;
        }
        wsap_editor_view *ev = wsap_ide_active_editor(ide);
        if (ev) wsap_ide_toggle_all_inline_changes(ide, ev);
        return true;
    }
    case WSAP_ACT_EDITOR_BLAME_HOVER: {
        wsap_editor_view *ev = wsap_ide_active_editor(ide);
        if (ev) {
            ev->inline_blame_enabled = !ev->inline_blame_enabled;
            ev->blaming_hover = ev->inline_blame_enabled;
            if (ev->inline_blame_enabled) {
                wsap_ide_request_blame(ide);
                ev->last_caret_line_valid = false;
                if (ev->on_caret_line_changed && ev->doc) {
                    ev->on_caret_line_changed(ev->cb_ud, ev, wsap_editor_view_cursor_line(ev));
                }
                wsap_ide_show_toast(ide, "Inline git blame enabled", NULL);
            } else {
                wsap_editor_view_set_popup(ev, NULL, NULL, NULL, false);
                wsap_ide_show_toast(ide, "Inline git blame hidden", NULL);
            }
            wui_tk_widget_invalidate_flags(&ev->widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
        }
        return true;
    }
    case WSAP_ACT_EDITOR_COPY_DIAGNOSTIC_MESSAGE:
    case WSAP_ACT_EDITOR_COPY_DIAGNOSTIC_LOCATION: {
        wsap_editor_view *ev = wsap_ide_active_editor(ide);
        const struct wsap_cursor *cursor = ev ? wsap_cursors_primary_const(&ev->cursors) : NULL;
        struct editor_diagnostic d;
        uint32_t line;
        uint64_t column;
        if (!cursor || !ev->doc || !editor_diagnostics_at(ev->diagnostics, cursor->head, &d) ||
            !editor_text_locate(editor_document_text(ev->doc), d.range.start, &line, &column)) {
            wsap_ide_show_toast(ide, "No diagnostic at the cursor", NULL);
            return true;
        }
        wsap_dispatch_copy_diagnostic(ide, id == WSAP_ACT_EDITOR_COPY_DIAGNOSTIC_LOCATION,
                                     d.message, editor_document_path(ev->doc), line + 1,
                                     (uint32_t)column + 1);
        return true;
    }
    case WSAP_ACT_EDITOR_GO_TO_DIAGNOSTIC:
        goto_diagnostic(ide, wsap_ide_active_editor(ide), 1, arg_json);
        return true;
    case WSAP_ACT_EDITOR_GO_TO_PREVIOUS_DIAGNOSTIC:
        goto_diagnostic(ide, wsap_ide_active_editor(ide), -1, arg_json);
        return true;
    case WSAP_ACT_EDITOR_OPEN_CONTEXT_MENU: {
        wsap_editor_view *ev = wsap_ide_active_editor(ide);
        wui_tk_vec2i pos = { 80, 80 };
        if (ev) {
            pos = (wui_tk_vec2i){ ev->widget.bounds.x + ev->gutter_w + 16,
                                  ev->widget.bounds.y + 32 };
        }
        if (!ide->headless) {
            wsap_panels_open_editor_context_menu(ide, pos);
        }
        return true;
    }
    case WSAP_ACT_EDITOR_CONTEXT_MENU_FIRST: {
        wsap_editor_view *ev = wsap_ide_active_editor(ide);
        if (ide->modal_kind == WSAP_MODAL_NONE && ev &&
            wsap_editor_view_popup_is_interactive(ev)) {
            wsap_editor_view_popup_move(ev, INT_MIN);
        } else {
            wsap_modals_move_selection(ide, 0, -1);
        }
        return true;
    }
    case WSAP_ACT_EDITOR_CONTEXT_MENU_LAST: {
        wsap_editor_view *ev = wsap_ide_active_editor(ide);
        if (ide->modal_kind == WSAP_MODAL_NONE && ev &&
            wsap_editor_view_popup_is_interactive(ev)) {
            wsap_editor_view_popup_move(ev, INT_MAX);
        } else {
            wsap_modals_move_selection(ide, 0, 1);
        }
        return true;
    }
    case WSAP_ACT_EDITOR_CONTEXT_MENU_NEXT: {
        wsap_editor_view *ev = wsap_ide_active_editor(ide);
        if (ide->modal_kind == WSAP_MODAL_NONE && ev &&
            wsap_editor_view_popup_is_interactive(ev)) {
            wsap_editor_view_popup_move(ev, 1);
        } else {
            wsap_modals_move_selection(ide, 1, 0);
        }
        return true;
    }
    case WSAP_ACT_EDITOR_CONTEXT_MENU_PREVIOUS: {
        wsap_editor_view *ev = wsap_ide_active_editor(ide);
        if (ide->modal_kind == WSAP_MODAL_NONE && ev &&
            wsap_editor_view_popup_is_interactive(ev)) {
            wsap_editor_view_popup_move(ev, -1);
        } else {
            wsap_modals_move_selection(ide, -1, 0);
        }
        return true;
    }
    case WSAP_ACT_EDITOR_DEBUGGER_HOVER_COLLAPSE_SELECTED: {
        wsap_editor_view *ev = wsap_ide_active_editor(ide);
        if (ev && ev->popup_visible && ev->debug_hover_active) {
            wsap_editor_view_debug_hover_expand(ev, false);
        } else {
            wsap_panels_rebuild_for(ide, WSAP_PANEL_DEBUG);
        }
        return true;
    }
    case WSAP_ACT_EDITOR_DEBUGGER_HOVER_EXPAND_SELECTED: {
        wsap_editor_view *ev = wsap_ide_active_editor(ide);
        if (ev && ev->popup_visible && ev->debug_hover_active) {
            wsap_editor_view_debug_hover_expand(ev, true);
        } else {
            wsap_panels_rebuild_for(ide, WSAP_PANEL_DEBUG);
        }
        return true;
    }
    case WSAP_ACT_EDITOR_DEBUGGER_HOVER_SELECT_NEXT: {
        wsap_editor_view *ev = wsap_ide_active_editor(ide);
        if (ev && ev->popup_visible && ev->debug_hover_active) {
            wsap_editor_view_debug_hover_move(ev, 1);
        } else {
            ide->var_selected++;
            wsap_panels_rebuild_for(ide, WSAP_PANEL_DEBUG);
        }
        return true;
    }
    case WSAP_ACT_EDITOR_DEBUGGER_HOVER_SELECT_PREVIOUS: {
        wsap_editor_view *ev = wsap_ide_active_editor(ide);
        if (ev && ev->popup_visible && ev->debug_hover_active) {
            wsap_editor_view_debug_hover_move(ev, -1);
        } else {
            if (ide->var_selected > 0u) ide->var_selected--;
            wsap_panels_rebuild_for(ide, WSAP_PANEL_DEBUG);
        }
        return true;
    }
    case WSAP_ACT_EDITOR_REVEAL_IN_FILE_MANAGER: {
        const char *path = active_file_path(ide);
        if (!path) {
            wsap_ide_show_toast(ide, "No saved file to reveal", NULL);
        } else if (!ide->headless) {
            wsap_project_reveal_in_file_manager(path);
        } else {
            wsap_ide_show_toast(ide, "Reveal skipped in headless mode", NULL);
        }
        return true;
    }
    case WSAP_ACT_EDITOR_SHOW_CHARACTER_PALETTE:
        wsap_modals_open_char_palette(ide);
        return true;

    /* --- Editor snippets & syntax-tree selection --- */
    case WSAP_ACT_EDITOR_NEXT_SNIPPET_TABSTOP: {
        wsap_editor_view *ev = wsap_ide_active_editor(ide);
        if (ev && wsap_snippets_next(&ev->snippets, &ev->cursors)) {
            refresh_editor(ide, ev);
        }
        return true;
    }
    case WSAP_ACT_EDITOR_PREVIOUS_SNIPPET_TABSTOP: {
        wsap_editor_view *ev = wsap_ide_active_editor(ide);
        if (ev && wsap_snippets_prev(&ev->snippets, &ev->cursors)) {
            refresh_editor(ide, ev);
        }
        return true;
    }
    case WSAP_ACT_EDITOR_SELECT_LARGER_SYNTAX_NODE: {
        wsap_editor_view *ev = wsap_ide_active_editor(ide);
        if (ev && ev->syntax && ev->cursors.count > 0u) {
            const struct wsap_cursor *pc = wsap_cursors_primary_const(&ev->cursors);
            uint32_t s = 0u, e = 0u;
            if (wsap_syntax_select_larger(ev->syntax,
                                          (uint32_t)wsap_cursor_start(*pc),
                                          (uint32_t)wsap_cursor_end(*pc), &s, &e)) {
                apply_syntax_selection(ide, ev, s, e);
            }
        }
        return true;
    }
    case WSAP_ACT_EDITOR_SELECT_SMALLER_SYNTAX_NODE: {
        wsap_editor_view *ev = wsap_ide_active_editor(ide);
        if (ev && ev->syntax && ev->cursors.count > 0u) {
            const struct wsap_cursor *pc = wsap_cursors_primary_const(&ev->cursors);
            uint32_t s = 0u, e = 0u;
            if (wsap_syntax_select_smaller(ev->syntax,
                                           (uint32_t)wsap_cursor_start(*pc),
                                           (uint32_t)wsap_cursor_end(*pc), &s, &e)) {
                apply_syntax_selection(ide, ev, s, e);
            }
        }
        return true;
    }
    case WSAP_ACT_EDITOR_SELECT_NEXT_SYNTAX_NODE: {
        wsap_editor_view *ev = wsap_ide_active_editor(ide);
        if (ev && ev->syntax && ev->cursors.count > 0u) {
            const struct wsap_cursor *pc = wsap_cursors_primary_const(&ev->cursors);
            uint32_t s = 0u, e = 0u;
            if (wsap_syntax_select_next(ev->syntax,
                                        (uint32_t)wsap_cursor_start(*pc),
                                        (uint32_t)wsap_cursor_end(*pc), &s, &e)) {
                apply_syntax_selection(ide, ev, s, e);
            }
        }
        return true;
    }
    case WSAP_ACT_EDITOR_SELECT_PREVIOUS_SYNTAX_NODE: {
        wsap_editor_view *ev = wsap_ide_active_editor(ide);
        if (ev && ev->syntax && ev->cursors.count > 0u) {
            const struct wsap_cursor *pc = wsap_cursors_primary_const(&ev->cursors);
            uint32_t s = 0u, e = 0u;
            if (wsap_syntax_select_prev(ev->syntax,
                                        (uint32_t)wsap_cursor_start(*pc),
                                        (uint32_t)wsap_cursor_end(*pc), &s, &e)) {
                apply_syntax_selection(ide, ev, s, e);
            }
        }
        return true;
    }
    case WSAP_ACT_EDITOR_SELECT_ENCLOSING_SYMBOL: {
        wsap_editor_view *ev = wsap_ide_active_editor(ide);
        if (ev && ev->syntax && ev->cursors.count > 0u) {
            const struct wsap_cursor *pc = wsap_cursors_primary_const(&ev->cursors);
            uint32_t s = 0u, e = 0u;
            if (wsap_syntax_select_enclosing_symbol(ev->syntax, (uint32_t)pc->head, &s, &e)) {
                apply_syntax_selection(ide, ev, s, e);
            }
        }
        return true;
    }
    case WSAP_ACT_EDITOR_EXPAND_EXCERPTS:
        wsap_ide_refresh_git_for_active(ide);
        return true;
    case WSAP_ACT_EDITOR_OPEN_SELECTIONS_IN_MULTIBUFFER:
    case WSAP_ACT_EDITOR_OPEN_EXCERPTS:
    case WSAP_ACT_EDITOR_OPEN_EXCERPTS_SPLIT:
        open_selections_in_new_tab(ide, id == WSAP_ACT_EDITOR_OPEN_EXCERPTS_SPLIT);
        return true;

    /* --- Editor LSP & completions --- */
    case WSAP_ACT_EDITOR_SHOW_COMPLETIONS:
        wsap_dispatch_trigger_completion(ide, 0, true);
        return true;
    case WSAP_ACT_EDITOR_SHOW_WORD_COMPLETIONS:
        show_word_completions(ide, wsap_ide_active_editor(ide));
        return true;
    case WSAP_ACT_EDITOR_COMPOSE_COMPLETION:
    case WSAP_ACT_EDITOR_CONFIRM_COMPLETION: {
        wsap_editor_view *ev = wsap_ide_active_editor(ide);
        if (ev) {
            if (wsap_editor_view_popup_is_interactive(ev)) {
                wsap_editor_view_popup_accept(ev, false);
            } else if (ev->popup_visible) {
                wsap_editor_view_popup_dismiss(ev);
            }
        }
        return true;
    }
    case WSAP_ACT_EDITOR_CONFIRM_COMPLETION_REPLACE: {
        wsap_editor_view *ev = wsap_ide_active_editor(ide);
        if (ev) {
            if (wsap_editor_view_popup_is_interactive(ev)) {
                wsap_editor_view_popup_accept(ev, true);
            } else if (ev->popup_visible) {
                wsap_editor_view_popup_dismiss(ev);
            }
        }
        return true;
    }
    case WSAP_ACT_EDITOR_HOVER:
    case WSAP_ACT_EDITOR_SHOW_SIGNATURE_HELP:
    case WSAP_ACT_EDITOR_GO_TO_DEFINITION:
    case WSAP_ACT_EDITOR_GO_TO_DEFINITION_SPLIT:
    case WSAP_ACT_EDITOR_GO_TO_DECLARATION:
    case WSAP_ACT_EDITOR_GO_TO_DECLARATION_SPLIT:
    case WSAP_ACT_EDITOR_GO_TO_TYPE_DEFINITION:
    case WSAP_ACT_EDITOR_GO_TO_TYPE_DEFINITION_SPLIT:
    case WSAP_ACT_EDITOR_GO_TO_IMPLEMENTATION:
    case WSAP_ACT_EDITOR_FIND_ALL_REFERENCES:
        request_lookup(ide, id);
        return true;
    case WSAP_ACT_EDITOR_SIGNATURE_HELP_NEXT:
    case WSAP_ACT_EDITOR_SIGNATURE_HELP_PREVIOUS: {
        wsap_editor_view *ev = wsap_ide_active_editor(ide);
        dispatch_state *slot = dispatch_cache_for(ide);
        if (ev && ev->doc && slot && slot->sig_count > 0u &&
            origin_current(ide, slot->signature)) {
            if (id == WSAP_ACT_EDITOR_SIGNATURE_HELP_NEXT) {
                slot->sig_active = (slot->sig_active + 1u) % slot->sig_count;
            } else {
                slot->sig_active = (slot->sig_active + slot->sig_count - 1u) % slot->sig_count;
            }
            show_cached_signature(slot);
            return true;
        }
        request_lookup(ide, WSAP_ACT_EDITOR_SHOW_SIGNATURE_HELP);
        return true;
    }
    case WSAP_ACT_EDITOR_RENAME: {
        wsap_editor_view *ev = wsap_ide_active_editor(ide);
        char new_name[sizeof(ide->lsp_args_query)] = { 0 };
        if (!arg_str(arg_json, "name", new_name, sizeof(new_name))) {
            (void)arg_str(arg_json, NULL, new_name, sizeof(new_name));
        }
        if (ev && lsp_ready_or_toast(ide, ev)) {
            if (new_name[0]) {
                char *uri = NULL;
                wsap_lsp_position pos = { 0 };
                if (active_lsp_pos(ev, &uri, &pos)) {
                    track_edit_request(ide, wsap_lsp_rename(ide->lsp, uri, pos, new_name,
                                    lsp_workspace_edit_cb, ide));
                    free(uri);
                }
                return true;
            }
            if (wsap_lsp_supports_prepare_rename(ide->lsp)) {
                dispatch_state *slot = dispatch_cache_for(ide);
                char *uri = NULL;
                wsap_lsp_position pos = { 0 };
                if (slot && active_lsp_pos(ev, &uri, &pos)) {
                    wsap_dispatch_cancel_lookups(ide);
                    int64_t req_id = wsap_lsp_prepare_rename(ide->lsp, uri, pos,
                                                             lsp_prepare_rename_cb, ide);
                    free(uri);
                    if (req_id > 0) {
                        slot->lookup = capture_origin(ide, req_id);
                        return true;
                    }
                } else {
                    free(uri);
                }
            }
            open_rename_prompt_with_selection(ide, ev);
        }
        return true;
    }
    case WSAP_ACT_EDITOR_CONFIRM_RENAME: {
        wsap_editor_view *ev = wsap_ide_active_editor(ide);
        if (ev && ide->modal_kind == WSAP_MODAL_PROMPT &&
            ide->prompt_kind == WSAP_PROMPT_RENAME_SYMBOL && ide->modal_input) {
            const char *new_name = wui_tk_input_text(ide->modal_input);
            if (new_name && new_name[0] && ide->dispatch &&
                origin_current(ide, ide->dispatch->rename) && lsp_ready_or_toast(ide, ev)) {
                char *uri = NULL;
                wsap_lsp_position pos = { 0 };
                if (active_lsp_pos(ev, &uri, &pos)) {
                    track_edit_request(ide, wsap_lsp_rename(ide->lsp, uri, pos, new_name,
                                    lsp_workspace_edit_cb, ide));
                    free(uri);
                }
            }
            wsap_modals_close(ide);
        }
        return true;
    }
    case WSAP_ACT_EDITOR_TOGGLE_CODE_ACTIONS: {
        wsap_editor_view *ev = wsap_ide_active_editor(ide);
        if (ev) {
            request_code_actions(ide, ev);
        }
        return true;
    }
    case WSAP_ACT_EDITOR_CONFIRM_CODE_ACTION:
        if (ide->modal_kind != WSAP_MODAL_NONE) {
            wsap_modals_confirm(ide, false);
        } else {
            wsap_editor_view *ev = wsap_ide_active_editor(ide);
            if (ev) {
                if (wsap_editor_view_popup_is_interactive(ev)) {
                    wsap_editor_view_popup_accept(ev, false);
                } else {
                    wsap_editor_view_set_popup(ev, NULL, NULL, NULL, false);
                }
            }
        }
        return true;
    case WSAP_ACT_EDITOR_FORMAT: {
        wsap_editor_view *ev = wsap_ide_active_editor(ide);
        if (ev && lsp_ready_or_toast(ide, ev)) {
            char *uri = NULL;
            wsap_lsp_position pos = { 0 };
            if (active_lsp_pos(ev, &uri, &pos)) {
                track_edit_request(ide, wsap_lsp_formatting(ide->lsp, uri, ev->tab_size ? ev->tab_size : 4u,
                                    ev->soft_tabs, lsp_format_cb, ide));
                free(uri);
            }
        }
        return true;
    }
    case WSAP_ACT_EDITOR_FORMAT_SELECTIONS: {
        wsap_editor_view *ev = wsap_ide_active_editor(ide);
        if (ev && lsp_ready_or_toast(ide, ev)) {
            char *uri = NULL;
            wsap_lsp_range range = { 0 };
            if (active_lsp_range(ev, &uri, &range)) {
                track_edit_request(ide, wsap_lsp_range_formatting(ide->lsp, uri, range,
                                          ev->tab_size ? ev->tab_size : 4u,
                                          ev->soft_tabs, lsp_format_cb, ide));
                free(uri);
            }
        }
        return true;
    }
    case WSAP_ACT_EDITOR_ORGANIZE_IMPORTS: {
        wsap_editor_view *ev = wsap_ide_active_editor(ide);
        if (ev && lsp_ready_or_toast(ide, ev)) {
            char *uri = NULL;
            wsap_lsp_range range = { 0 };
            if (active_lsp_range(ev, &uri, &range)) {
                track_edit_request(ide, wsap_lsp_organize_imports(ide->lsp, uri, range, lsp_workspace_edit_cb, ide));
                free(uri);
            }
        }
        return true;
    }
    case WSAP_ACT_EDITOR_CANCEL: {
        wsap_dispatch_cancel_lookups(ide);
        if (ide->modal_kind != WSAP_MODAL_NONE) {
            wsap_modals_close(ide);
            return true;
        }
        if (ide->active_pane && ide->active_pane->buffer_search_open) {
            wsap_ide_pane_set_search_open(ide, ide->active_pane, false, false, false);
            return true;
        }
        wsap_editor_view *ev = wsap_ide_active_editor(ide);
        if (ev) {
            if (ev->popup_visible || ev->blaming_hover) {
                ev->blaming_hover = false;
                wsap_editor_view_set_popup(ev, NULL, NULL, NULL, false);
            } else if (ev->snippets.active) {
                wsap_snippets_clear(&ev->snippets);
            } else if (ev->cursors.count > 1u) {
                wsap_cursors_collapse_to_primary(&ev->cursors);
                invalidate_widget(&ev->widget);
            } else {
                const struct wsap_cursor *pc = wsap_cursors_primary_const(&ev->cursors);
                if (pc && !wsap_cursor_empty(*pc)) {
                    wsap_cursors_set(&ev->cursors, pc->head, pc->head);
                    refresh_editor(ide, ev);
                }
            }
        }
        return true;
    }

    /* --- Selectors & finders --- */
    case WSAP_ACT_ENCODING_SELECTOR_TOGGLE:
        wsap_modals_open(ide, WSAP_MODAL_ENCODINGS);
        return true;
    case WSAP_ACT_FILE_FINDER_TOGGLE:
        if (ide->modal_kind == WSAP_MODAL_FILE_FINDER) wsap_modals_close(ide);
        else wsap_modals_open(ide, WSAP_MODAL_FILE_FINDER);
        return true;
    case WSAP_ACT_GO_TO_LINE_TOGGLE:
        if (ide->modal_kind == WSAP_MODAL_GO_TO_LINE) wsap_modals_close(ide);
        else wsap_modals_open(ide, WSAP_MODAL_GO_TO_LINE);
        return true;
    case WSAP_ACT_LANGUAGE_SELECTOR_TOGGLE:
        wsap_modals_open(ide, WSAP_MODAL_LANGUAGES);
        return true;
    case WSAP_ACT_LSP_COMMAND_SELECTOR_TOGGLE_ARGUMENTS_FOCUS:
        (void)wsap_modals_toggle_lsp_arguments_focus(ide);
        return true;
    case WSAP_ACT_LSP_TOOL_TOGGLE_MENU:
        wsap_modals_open(ide, WSAP_MODAL_LSP_COMMANDS);
        return true;

    /* --- Git actions --- */
    case WSAP_ACT_GIT_AMEND:
    case WSAP_ACT_GIT_COMMIT:
        wsap_panels_git_commit(ide, id == WSAP_ACT_GIT_AMEND, NULL);
        return true;
    case WSAP_ACT_GIT_CANCEL:
        if (ide->modal_kind != WSAP_MODAL_NONE) wsap_modals_close(ide);
        wsap_panels_git_clear_draft(ide);
        wsap_ide_focus_active_content(ide);
        return true;
    case WSAP_ACT_GIT_EXPAND_COMMIT_EDITOR:
    case WSAP_ACT_GIT_TOGGLE_FILL_COMMIT_EDITOR:
        ide->git_commit_expanded = !ide->git_commit_expanded;
        wsap_ide_focus_dock_panel(ide, WSAP_PANEL_GIT);
        return true;
    case WSAP_ACT_GIT_SEARCH_COMMITS:
        wsap_panels_open_history(ide, NULL, "");
        return true;
    case WSAP_ACT_GIT_SHOW_FILE_HISTORY:
        wsap_panels_open_file_history(ide);
        return true;
    case WSAP_ACT_GIT_OPEN_LINE_COMMIT:
    case WSAP_ACT_GIT_BLAME:
        git_show_blame(ide, id == WSAP_ACT_GIT_OPEN_LINE_COMMIT);
        return true;
    case WSAP_ACT_GIT_DIFF:
    case WSAP_ACT_GIT_REVIEW_DIFF: {
        char rel[PATH_MAX];
        bool staged;
        if (git_target_rel_path(ide, rel, sizeof(rel), &staged)) {
            wsap_ide_open_git_diff(ide, rel, staged);
        } else {
            wsap_ide_show_toast(ide, "No Git diff target", NULL);
        }
        return true;
    }
    case WSAP_ACT_GIT_STAGE_ALL:
        if (!ide->git) {
            wsap_ide_show_toast(ide, "No Git repository open", NULL);
        } else {
            wsap_git_err err = wsap_git_stage_all(ide->git);
            if (err == WSAP_GIT_OK) {
                wsap_ide_show_toast(ide, "Staged all changes", NULL);
                wsap_panels_git_refresh(ide, WSAP_ACT_NONE);
            } else {
                git_toast_err(ide, "Stage all failed", err);
            }
        }
        return true;
    case WSAP_ACT_GIT_UNSTAGE_ALL:
        if (!ide->git) {
            wsap_ide_show_toast(ide, "No Git repository open", NULL);
        } else {
            wsap_git_err err = wsap_git_unstage_all(ide->git);
            if (err == WSAP_GIT_OK) {
                wsap_ide_show_toast(ide, "Unstaged all changes", NULL);
                wsap_panels_git_refresh(ide, WSAP_ACT_NONE);
            } else {
                git_toast_err(ide, "Unstage all failed", err);
            }
        }
        return true;
    case WSAP_ACT_GIT_STAGE_FILE:
    case WSAP_ACT_GIT_STAGE_AND_NEXT: {
        if (run_diff_action(ide, id)) return true;
        char rel[PATH_MAX];
        if (git_target_rel_path(ide, rel, sizeof(rel), NULL)) {
            wsap_git_err err = wsap_git_stage_file(ide->git, rel);
            if (err == WSAP_GIT_OK) {
                wsap_panels_git_refresh(ide, id);
            } else {
                git_toast_err(ide, "Stage file failed", err);
            }
        } else {
            wsap_ide_show_toast(ide, "No file to stage", NULL);
        }
        return true;
    }
    case WSAP_ACT_GIT_UNSTAGE_FILE:
    case WSAP_ACT_GIT_UNSTAGE_AND_NEXT: {
        if (run_diff_action(ide, id)) return true;
        char rel[PATH_MAX];
        if (git_target_rel_path(ide, rel, sizeof(rel), NULL)) {
            wsap_git_err err = wsap_git_unstage_file(ide->git, rel);
            if (err == WSAP_GIT_OK) {
                wsap_panels_git_refresh(ide, id);
            } else {
                git_toast_err(ide, "Unstage file failed", err);
            }
        } else {
            wsap_ide_show_toast(ide, "No file to unstage", NULL);
        }
        return true;
    }
    case WSAP_ACT_GIT_TOGGLE_STAGED: {
        if (run_diff_action(ide, id)) return true;
        char rel[PATH_MAX];
        bool staged;
        if (git_target_rel_path(ide, rel, sizeof(rel), &staged)) {
            wsap_git_err err = staged
                ? wsap_git_unstage_file(ide->git, rel)
                : wsap_git_stage_file(ide->git, rel);
            if (err == WSAP_GIT_OK) wsap_panels_git_refresh(ide, WSAP_ACT_NONE);
            else git_toast_err(ide, "Toggle staged failed", err);
        } else {
            wsap_ide_show_toast(ide, "No Git file selected", NULL);
        }
        return true;
    }
    case WSAP_ACT_GIT_UNSTAGE_RANGE:
    case WSAP_ACT_GIT_STAGE_RANGE: {
        if (run_diff_action(ide, id)) return true;
        const wsap_tab *tab = wsap_ide_active_tab(ide);
        if (id == WSAP_ACT_GIT_UNSTAGE_RANGE || (tab && tab->diff_view)) {
            wsap_ide_show_toast(ide, id == WSAP_ACT_GIT_UNSTAGE_RANGE ?
                                "Open a staged diff first" : "Open an unstaged diff first", NULL);
            return true;
        }
        wsap_editor_view *ev = wsap_ide_active_editor(ide);
        if (ev && ev->doc && (editor_document_modified(ev->doc) || editor_document_disk_changed(ev->doc))) {
            wsap_ide_show_toast(ide, "Save or reload the file before staging lines", NULL);
            return true;
        }
        char rel[PATH_MAX];
        if (ev && ev->doc && git_target_rel_path(ide, rel, sizeof(rel), NULL)) {
            const struct wsap_cursor *pc = wsap_cursors_primary_const(&ev->cursors);
            uint32_t sl, el;
            if (!pc || !wsap_cursor_line_range(editor_document_text(ev->doc), *pc, &sl, &el))
                return true;
            wsap_git_err err = wsap_git_stage_range(ide->git, rel, sl + 1u, el + 1u);
            if (err == WSAP_GIT_OK) {
                wsap_ide_show_toast(ide, "Staged selected range", NULL);
                wsap_panels_git_refresh(ide, WSAP_ACT_NONE);
            } else {
                git_toast_err(ide, "Stage range failed", err);
            }
        } else {
            wsap_ide_show_toast(ide, "Open a Git diff or tracked file to stage lines", NULL);
        }
        return true;
    }
    case WSAP_ACT_GIT_RESTORE:
    case WSAP_ACT_GIT_RESTORE_FILE:
    case WSAP_ACT_GIT_RESTORE_AND_NEXT: {
        if (run_diff_action(ide, id)) return true;
        char rel[PATH_MAX];
        if (git_target_rel_path(ide, rel, sizeof(rel), NULL)) {
            wsap_git_err err = wsap_git_restore_file(ide->git, rel);
            if (err == WSAP_GIT_OK) {
                wsap_panels_git_refresh(ide, id);
            } else {
                git_toast_err(ide, "Restore failed", err);
            }
        } else {
            wsap_ide_show_toast(ide, "No Git file to restore", NULL);
        }
        return true;
    }
    case WSAP_ACT_GIT_RESTORE_TRACKED_FILES:
    case WSAP_ACT_GIT_TRASH_UNTRACKED_FILES:
        wsap_git_review_discard(ide, id == WSAP_ACT_GIT_TRASH_UNTRACKED_FILES);
        return true;
    case WSAP_ACT_GIT_OPEN_MODIFIED_FILES:
        if (!ide->git) {
            wsap_ide_show_toast(ide, "No Git repository open", NULL);
        } else {
            wsap_git_status_entry *entries = NULL;
            size_t count = 0u;
            if (wsap_git_status(ide->git, &entries, &count) == WSAP_GIT_OK) {
                const char *wd = wsap_git_workdir(ide->git);
                size_t opened = 0u;
                for (size_t i = 0u; i < count && opened < 16u; i++) {
                    if (!entries[i].path || !wd) continue;
                    char full[PATH_MAX];
                    int fn = snprintf(full, sizeof(full), "%s/%s", wd, entries[i].path);
                    if (fn < 0 || (size_t)fn >= sizeof(full)) continue;
                    wsap_ide_open_file(ide, full, 0u, 0u);
                    opened++;
                }
                wsap_git_status_free(entries, count);
            }
        }
        return true;
    case WSAP_ACT_GIT_FETCH:
        wsap_panels_git_sync(ide, WSAP_GIT_ASYNC_FETCH);
        return true;
    case WSAP_ACT_GIT_PULL:
        wsap_panels_git_sync(ide, WSAP_GIT_ASYNC_PULL);
        return true;
    case WSAP_ACT_GIT_PULL_REBASE:
        wsap_panels_git_sync(ide, WSAP_GIT_ASYNC_PULL_REBASE);
        return true;
    case WSAP_ACT_GIT_PUSH:
        wsap_panels_git_sync(ide, WSAP_GIT_ASYNC_PUSH);
        return true;
    case WSAP_ACT_GIT_FORCE_PUSH:
        wsap_panels_git_sync(ide, WSAP_GIT_ASYNC_FORCE_PUSH);
        return true;
    case WSAP_ACT_GIT_APPLY_CURRENT_STASH:
        if (ide->git) {
            size_t idx = 0u;
            if (!resolve_stash_index(ide, &idx)) {
                return true;
            }
            wsap_git_err err = wsap_git_stash_apply(ide->git, idx);
            if (err == WSAP_GIT_OK) wsap_panels_git_refresh(ide, WSAP_ACT_NONE);
            else git_toast_err(ide, "Apply stash failed", err);
        }
        return true;
    case WSAP_ACT_GIT_POP_CURRENT_STASH:
        if (ide->git) {
            size_t idx = 0u;
            if (!resolve_stash_index(ide, &idx)) {
                return true;
            }
            bool reopen = ide->modal_kind == WSAP_MODAL_STASHES;
            wsap_git_err err = wsap_git_stash_pop(ide->git, idx);
            if (err == WSAP_GIT_OK) {
                wsap_panels_git_refresh(ide, WSAP_ACT_NONE);
                if (reopen) wsap_modals_open(ide, WSAP_MODAL_STASHES);
            } else {
                git_toast_err(ide, "Pop stash failed", err);
            }
        }
        return true;
    case WSAP_ACT_GIT_DROP_CURRENT_STASH:
        if (ide->git) {
            size_t idx = 0u;
            if (!resolve_stash_index(ide, &idx)) {
                return true;
            }
            bool reopen = ide->modal_kind == WSAP_MODAL_STASHES;
            wsap_git_err err = wsap_git_stash_drop(ide->git, idx);
            if (err == WSAP_GIT_OK) {
                wsap_panels_git_refresh(ide, WSAP_ACT_NONE);
                if (reopen) wsap_modals_open(ide, WSAP_MODAL_STASHES);
            } else {
                git_toast_err(ide, "Drop stash failed", err);
            }
        }
        return true;
    case WSAP_ACT_GIT_WORKTREE:
        wsap_modals_open(ide, WSAP_MODAL_WORKTREES);
        return true;

    /* --- Git graph & git panel --- */
    case WSAP_ACT_GIT_GRAPH_FOCUS_NEXT_TAB_STOP: {
        wsap_tab *tab = wsap_ide_active_tab(ide);
        if (tab && tab->graph_view && tab->graph_view->commit_count > 0u) {
            tab->graph_view->selected = (tab->graph_view->selected + 1u) % tab->graph_view->commit_count;
            invalidate_widget(&tab->graph_view->widget);
        }
        return true;
    }
    case WSAP_ACT_GIT_GRAPH_FOCUS_PREVIOUS_TAB_STOP: {
        wsap_tab *tab = wsap_ide_active_tab(ide);
        if (tab && tab->graph_view && tab->graph_view->commit_count > 0u) {
            tab->graph_view->selected =
                (tab->graph_view->selected + tab->graph_view->commit_count - 1u) %
                tab->graph_view->commit_count;
            invalidate_widget(&tab->graph_view->widget);
        }
        return true;
    }
    case WSAP_ACT_GIT_OPEN_COMMIT_GRAPH:
        wsap_ide_open_git_graph(ide);
        return true;
    case WSAP_ACT_GIT_PANEL_FOCUS_CHANGES:
    case WSAP_ACT_GIT_PANEL_ACTIVATE_CHANGES_TAB:
    case WSAP_ACT_GIT_PANEL_ACTIVATE_HISTORY_TAB:
        ide->git_tab = id == WSAP_ACT_GIT_PANEL_ACTIVATE_HISTORY_TAB;
        wsap_ide_focus_dock_panel(ide, WSAP_PANEL_GIT);
        if (id == WSAP_ACT_GIT_PANEL_FOCUS_CHANGES && ide->dock_git_change)
            wui_tk_widget_focus(ide->dock_git_change);
        return true;
    case WSAP_ACT_GIT_PANEL_COLLAPSE_SELECTED_ENTRY:
        wsap_panels_git_set_selected_expanded(ide, false);
        return true;
    case WSAP_ACT_GIT_PANEL_EXPAND_SELECTED_ENTRY:
        wsap_panels_git_set_selected_expanded(ide, true);
        return true;
    case WSAP_ACT_GIT_PANEL_FIRST_ENTRY:
    case WSAP_ACT_GIT_PANEL_LAST_ENTRY:
    case WSAP_ACT_GIT_PANEL_NEXT_ENTRY:
    case WSAP_ACT_GIT_PANEL_PREVIOUS_ENTRY:
        wsap_panels_git_refresh(ide, id);
        return true;
    case WSAP_ACT_GIT_PANEL_FOCUS_EDITOR:
        focus_workspace_editor(ide);
        return true;
    case WSAP_ACT_GIT_PANEL_TOGGLE_FOCUS:
        toggle_tool(ide, WSAP_PANEL_GIT, WSAP_FOCUS_GIT_PANEL);
        return true;
    case WSAP_ACT_GIT_PICKER_ACTIVATE_BRANCHES_TAB:
        ide->git_picker_tab = 0;
        wsap_modals_open(ide, WSAP_MODAL_BRANCHES);
        return true;
    case WSAP_ACT_GIT_PICKER_ACTIVATE_STASH_TAB:
        ide->git_picker_tab = 1;
        wsap_modals_open(ide, WSAP_MODAL_STASHES);
        return true;

    /* --- Image viewer --- */
    case WSAP_ACT_IMAGE_VIEWER_FIT_TO_VIEW:
    case WSAP_ACT_IMAGE_VIEWER_RESET_ZOOM:
    case WSAP_ACT_IMAGE_VIEWER_ZOOM_IN:
    case WSAP_ACT_IMAGE_VIEWER_ZOOM_OUT:
    case WSAP_ACT_IMAGE_VIEWER_ZOOM_TO_ACTUAL_SIZE: {
        wsap_tab *tab = wsap_ide_active_tab(ide);
        if (tab && tab->img_view) wsap_img_view_apply_action(tab->img_view, id);
        return true;
    }

    /* --- Keymap editor & keystroke input --- */
    case WSAP_ACT_KEYMAP_EDITOR_COPY_ACTION: {
        const wsap_keybinding *kb = wsap_keymap_get(ide->keymap, wsap_panels_keymap_selection(ide));
        if (kb && kb->action_name) {
            copy_text_to_clipboard(ide, kb->action_name);
            wsap_ide_show_toast(ide, kb->action_name, NULL);
        }
        return true;
    }
    case WSAP_ACT_KEYMAP_EDITOR_COPY_CONTEXT: {
        const wsap_keybinding *kb = wsap_keymap_get(ide->keymap, wsap_panels_keymap_selection(ide));
        if (kb && kb->context) {
            copy_text_to_clipboard(ide, kb->context);
            wsap_ide_show_toast(ide, kb->context, NULL);
        }
        return true;
    }
    case WSAP_ACT_KEYMAP_EDITOR_CREATE_BINDING:
    case WSAP_ACT_KEYMAP_EDITOR_OPEN_CREATE_KEYBINDING_MODAL:
        wsap_modals_open_keybinding(ide, SIZE_MAX);
        return true;
    case WSAP_ACT_KEYMAP_EDITOR_EDIT_BINDING: {
        size_t index = wsap_panels_keymap_selection(ide);
        if (index != SIZE_MAX) wsap_modals_open_keybinding(ide, index);
        return true;
    }
    case WSAP_ACT_KEYMAP_EDITOR_SHOW_MATCHING_KEYBINDS:
    case WSAP_ACT_KEYMAP_EDITOR_TOGGLE_CONFLICT_FILTER:
    case WSAP_ACT_KEYMAP_EDITOR_TOGGLE_KEYSTROKE_SEARCH:
        wsap_panels_keymap_action(ide, id);
        return true;
    case WSAP_ACT_KEYSTROKE_INPUT_CLEAR_KEYSTROKES:
    case WSAP_ACT_KEYSTROKE_INPUT_START_RECORDING:
    case WSAP_ACT_KEYSTROKE_INPUT_STOP_RECORDING:
        wsap_modals_keystroke_action(ide, id);
        return true;

    /* --- Markdown preview --- */
    case WSAP_ACT_MARKDOWN_OPEN_PREVIEW:
    case WSAP_ACT_MARKDOWN_OPEN_PREVIEW_TO_THE_SIDE:
        wsap_ide_open_preview(ide, WSAP_ITEM_MARKDOWN, id == WSAP_ACT_MARKDOWN_OPEN_PREVIEW_TO_THE_SIDE);
        return true;
    case WSAP_ACT_MARKDOWN_CLOSE_AND_RETURN_TO_EDITOR:
        wsap_ide_close_preview(ide);
        return true;
    case WSAP_ACT_MARKDOWN_COPY: {
        wsap_editor_view *ev = wsap_ide_active_editor(ide);
        if (ev) {
            char *sel = wsap_editor_view_copy_selection(ev);
            if (sel) {
                copy_text_to_clipboard(ide, sel);
                free(sel);
            }
        }
        return true;
    }
    case WSAP_ACT_MARKDOWN_SCROLL_DOWN:
    case WSAP_ACT_MARKDOWN_SCROLL_DOWN_BY_ITEM: {
        wsap_tab *tab = wsap_ide_active_tab(ide);
        if (tab && tab->md_view) wsap_md_view_scroll(tab->md_view, 48);
        return true;
    }
    case WSAP_ACT_MARKDOWN_SCROLL_UP:
    case WSAP_ACT_MARKDOWN_SCROLL_UP_BY_ITEM: {
        wsap_tab *tab = wsap_ide_active_tab(ide);
        if (tab && tab->md_view) wsap_md_view_scroll(tab->md_view, -48);
        return true;
    }
    case WSAP_ACT_MARKDOWN_SCROLL_PAGE_DOWN:
    case WSAP_ACT_MARKDOWN_SCROLL_PAGE_UP: {
        wsap_tab *tab = wsap_ide_active_tab(ide);
        if (tab && tab->md_view) {
            wsap_md_view_scroll_page(tab->md_view, id == WSAP_ACT_MARKDOWN_SCROLL_PAGE_DOWN);
        }
        return true;
    }
    case WSAP_ACT_MARKDOWN_SCROLL_TO_BOTTOM: {
        wsap_tab *tab = wsap_ide_active_tab(ide);
        if (tab && tab->md_view) wsap_md_view_scroll_edge(tab->md_view, true);
        return true;
    }
    case WSAP_ACT_MARKDOWN_SCROLL_TO_TOP: {
        wsap_tab *tab = wsap_ide_active_tab(ide);
        if (tab && tab->md_view) wsap_md_view_scroll_edge(tab->md_view, false);
        return true;
    }

    /* --- Menu & picker navigation --- */
    case WSAP_ACT_MENU_CANCEL:
        wsap_modals_close(ide);
        return true;
    case WSAP_ACT_MENU_CONFIRM:
        wsap_modals_confirm(ide, false);
        return true;
    case WSAP_ACT_MENU_SECONDARY_CONFIRM:
        wsap_modals_confirm(ide, true);
        return true;
    case WSAP_ACT_MENU_RESTART:
        ide->modal_query[0] = '\0';
        if (ide->modal_input) wui_tk_input_set_text(ide->modal_input, "");
        wsap_modals_refresh(ide);
        return true;
    case WSAP_ACT_MENU_SELECT_FIRST:
        wsap_modals_move_selection(ide, 0, -1);
        return true;
    case WSAP_ACT_MENU_SELECT_LAST:
        wsap_modals_move_selection(ide, 0, 1);
        return true;
    case WSAP_ACT_MENU_SELECT_NEXT:
    case WSAP_ACT_MENU_SELECT_CHILD:
        wsap_modals_move_selection(ide, 1, 0);
        return true;
    case WSAP_ACT_MENU_SELECT_PREVIOUS:
    case WSAP_ACT_MENU_SELECT_PARENT:
        wsap_modals_move_selection(ide, -1, 0);
        return true;
    case WSAP_ACT_PICKER_CONFIRM_COMPLETION:
    case WSAP_ACT_PICKER_CONFIRM_INPUT:
        wsap_modals_confirm(ide, arg_bool(arg_json, "secondary", false));
        return true;

    /* --- Multi-workspace sidebar --- */
    case WSAP_ACT_MULTI_WORKSPACE_FOCUS_WORKSPACE_SIDEBAR:
        wsap_ide_focus_dock_panel(ide, WSAP_PANEL_ROOTS);
        return true;
    case WSAP_ACT_MULTI_WORKSPACE_TOGGLE_WORKSPACE_SIDEBAR:
        toggle_tool(ide, WSAP_PANEL_ROOTS, WSAP_FOCUS_PROJECT_PANEL);
        return true;

    /* --- New process modal --- */
    case WSAP_ACT_NEW_PROCESS_MODAL_ACTIVATE_LAUNCH_TAB:
        ide->new_process_tab = 0;
        wsap_modals_open(ide, WSAP_MODAL_NEW_PROCESS);
        return true;
    case WSAP_ACT_NEW_PROCESS_MODAL_ACTIVATE_ATTACH_TAB:
        ide->new_process_tab = 1;
        wsap_modals_open(ide, WSAP_MODAL_NEW_PROCESS);
        return true;
    case WSAP_ACT_NEW_PROCESS_MODAL_ACTIVATE_DEBUG_TAB:
        open_debug_picker(ide);
        return true;
    case WSAP_ACT_NEW_PROCESS_MODAL_ACTIVATE_TASK_TAB:
        ide->new_process_tab = 3;
        wsap_modals_open(ide, WSAP_MODAL_NEW_PROCESS);
        return true;

    /* --- Notebooks --- */
    case WSAP_ACT_NOTEBOOK_ADD_CODE_BLOCK: {
        wsap_tab *tab = wsap_ide_active_tab(ide);
        if (tab && tab->nb_view) {
            wsap_notebook_add_cell(&tab->nb_view->nb, WSAP_CELL_CODE,
                                   tab->nb_view->nb.active_cell + 1u, "");
            invalidate_widget(&tab->nb_view->widget);
        }
        return true;
    }
    case WSAP_ACT_NOTEBOOK_ADD_MARKDOWN_BLOCK: {
        wsap_tab *tab = wsap_ide_active_tab(ide);
        if (tab && tab->nb_view) {
            wsap_notebook_add_cell(&tab->nb_view->nb, WSAP_CELL_MARKDOWN,
                                   tab->nb_view->nb.active_cell + 1u, "");
            invalidate_widget(&tab->nb_view->widget);
        }
        return true;
    }
    case WSAP_ACT_NOTEBOOK_DELETE_CELL: {
        wsap_tab *tab = wsap_ide_active_tab(ide);
        if (tab && tab->nb_view) {
            wsap_notebook_delete_cell(&tab->nb_view->nb, tab->nb_view->nb.active_cell);
            invalidate_widget(&tab->nb_view->widget);
        }
        return true;
    }
    case WSAP_ACT_NOTEBOOK_ENTER_COMMAND_MODE: {
        wsap_tab *tab = wsap_ide_active_tab(ide);
        if (tab && tab->nb_view) {
            wsap_notebook_set_command_mode(&tab->nb_view->nb, true);
            invalidate_widget(&tab->nb_view->widget);
        }
        return true;
    }
    case WSAP_ACT_NOTEBOOK_ENTER_EDIT_MODE: {
        wsap_tab *tab = wsap_ide_active_tab(ide);
        if (tab && tab->nb_view) {
            wsap_notebook_set_command_mode(&tab->nb_view->nb, false);
            invalidate_widget(&tab->nb_view->widget);
        }
        return true;
    }
    case WSAP_ACT_NOTEBOOK_INTERRUPT_KERNEL: {
        wsap_tab *tab = wsap_ide_active_tab(ide);
        if (tab && tab->nb_view) {
            if (wsap_notebook_kernel_interrupt(&tab->nb_view->nb)) {
                wsap_ide_show_toast(ide, "Interrupted notebook kernel", NULL);
            } else {
                wsap_ide_show_toast(ide, "Notebook kernel is not running", NULL);
            }
            invalidate_widget(&tab->nb_view->widget);
        } else {
            wsap_ide_show_toast(ide, "No active notebook", NULL);
        }
        return true;
    }
    case WSAP_ACT_NOTEBOOK_MOVE_CELL_DOWN: {
        wsap_tab *tab = wsap_ide_active_tab(ide);
        if (tab && tab->nb_view) {
            wsap_notebook_move_cell_down(&tab->nb_view->nb, tab->nb_view->nb.active_cell);
            invalidate_widget(&tab->nb_view->widget);
        }
        return true;
    }
    case WSAP_ACT_NOTEBOOK_MOVE_CELL_UP: {
        wsap_tab *tab = wsap_ide_active_tab(ide);
        if (tab && tab->nb_view) {
            wsap_notebook_move_cell_up(&tab->nb_view->nb, tab->nb_view->nb.active_cell);
            invalidate_widget(&tab->nb_view->widget);
        }
        return true;
    }
    case WSAP_ACT_NOTEBOOK_RESTART_KERNEL: {
        wsap_tab *tab = wsap_ide_active_tab(ide);
        if (tab && tab->nb_view) {
            bool ok = wsap_notebook_kernel_restart(&tab->nb_view->nb);
            wsap_notebook_clear_outputs(&tab->nb_view->nb);
            tab->nb_view->nb.next_exec_count = 1;
            invalidate_widget(&tab->nb_view->widget);
            wsap_ide_show_toast(ide, ok ? "Notebook kernel restarted" : "Notebook kernel state cleared", NULL);
        }
        return true;
    }
    case WSAP_ACT_NOTEBOOK_RUN:
        notebook_run_selected(ide, false, false);
        return true;
    case WSAP_ACT_NOTEBOOK_RUN_ALL:
        notebook_run_selected(ide, false, true);
        return true;
    case WSAP_ACT_NOTEBOOK_RUN_AND_ADVANCE:
        notebook_run_selected(ide, true, false);
        return true;

    /* --- Outline & outline panel --- */
    case WSAP_ACT_OUTLINE_TOGGLE:
        if (ide->modal_kind == WSAP_MODAL_OUTLINE) wsap_modals_close(ide);
        else wsap_modals_open(ide, WSAP_MODAL_OUTLINE);
        return true;
    case WSAP_ACT_OUTLINE_PANEL_COLLAPSE_SELECTED_ENTRY:
        wsap_panels_outline_set_selected_collapsed(ide, true);
        return true;
    case WSAP_ACT_OUTLINE_PANEL_EXPAND_SELECTED_ENTRY:
        wsap_panels_outline_set_selected_collapsed(ide, false);
        return true;
    case WSAP_ACT_OUTLINE_PANEL_COPY_PATH: {
        const char *path = active_file_path(ide);
        if (path) {
            wsap_dispatch_copy_path(ide, path, false);
        }
        return true;
    }
    case WSAP_ACT_OUTLINE_PANEL_OPEN_SELECTED_ENTRY:
        wsap_panels_outline_open_selected(ide);
        return true;
    case WSAP_ACT_OUTLINE_PANEL_REVEAL_IN_FILE_MANAGER: {
        const char *path = active_file_path(ide);
        if (path && !ide->headless) {
            wsap_project_reveal_in_file_manager(path);
        }
        return true;
    }
    case WSAP_ACT_OUTLINE_PANEL_TOGGLE_FOCUS:
        toggle_tool(ide, WSAP_PANEL_OUTLINE, WSAP_FOCUS_OUTLINE_PANEL);
        return true;

    /* --- Pane operations --- */
    case WSAP_ACT_PANE_ACTIVATE_ITEM:
        activate_focused_item(ide, (size_t)arg_int(arg_json, NULL, 0));
        return true;
    case WSAP_ACT_PANE_ACTIVATE_LAST_ITEM: {
        size_t count = wsap_focused_tab_count(ide);
        if (count) activate_focused_item(ide, count - 1);
        return true;
    }
    case WSAP_ACT_PANE_MOVE_TAB_TO_PREVIOUS_SPLIT:
    case WSAP_ACT_PANE_MOVE_TAB_TO_NEXT_SPLIT:
        if (ide->active_pane && !wsap_ide_move_tab_to_split(ide, ide->active_pane,
                ide->active_pane->active_index, id == WSAP_ACT_PANE_MOVE_TAB_TO_PREVIOUS_SPLIT))
            wsap_ide_show_toast(ide, "Open another split to move a tab", NULL);
        return true;
    case WSAP_ACT_PANE_ACTIVATE_NEXT_ITEM:
    case WSAP_ACT_PANE_ACTIVATE_PREVIOUS_ITEM:
        cycle_focused_item(ide, id == WSAP_ACT_PANE_ACTIVATE_PREVIOUS_ITEM);
        return true;
    case WSAP_ACT_PANE_CLOSE_ACTIVE_ITEM:
    case WSAP_ACT_PANE_CLOSE_ALL_ITEMS:
    case WSAP_ACT_PANE_CLOSE_CLEAN_ITEMS:
    case WSAP_ACT_PANE_CLOSE_ITEMS_TO_THE_LEFT:
    case WSAP_ACT_PANE_CLOSE_ITEMS_TO_THE_RIGHT:
    case WSAP_ACT_PANE_CLOSE_OTHER_ITEMS:
        close_focused_items(ide, id, arg_bool(arg_json, "close_pinned", false));
        return true;
    case WSAP_ACT_PANE_GO_BACK:
        wsap_ide_nav_step(ide, -1);
        return true;
    case WSAP_ACT_PANE_GO_FORWARD:
        wsap_ide_nav_step(ide, 1);
        return true;
    case WSAP_ACT_PANE_REOPEN_CLOSED_ITEM:
        wsap_ide_reopen_closed_tab(ide);
        return true;
    case WSAP_ACT_PANE_REVEAL_IN_PROJECT_PANEL: {
        const char *path = active_file_path(ide);
        if (path) wsap_ide_reveal_path_in_tree(ide, path, true);
        wsap_ide_focus_dock_panel(ide, WSAP_PANEL_FILES);
        return true;
    }
    case WSAP_ACT_PANE_SPLIT_UP:
    case WSAP_ACT_PANE_SPLIT_DOWN:
    case WSAP_ACT_PANE_SPLIT_LEFT:
    case WSAP_ACT_PANE_SPLIT_RIGHT: {
        bool before = id == WSAP_ACT_PANE_SPLIT_UP || id == WSAP_ACT_PANE_SPLIT_LEFT;
        wsap_split_dir dir = id == WSAP_ACT_PANE_SPLIT_UP || id == WSAP_ACT_PANE_SPLIT_DOWN
            ? WSAP_SPLIT_VERTICAL : WSAP_SPLIT_HORIZONTAL;
        int dock = focused_dock(ide);
        if (dock < 0) wsap_ide_split_pane(ide, dir, before);
        else if (ide->dock_active_panel[dock] == WSAP_PANEL_TERMINAL)
            wsap_ide_split_dock_terminal_at(ide, ide->dock_term_active, dir, before);
        return true;
    }
    case WSAP_ACT_PANE_SWAP_ITEM_LEFT:
    case WSAP_ACT_PANE_SWAP_ITEM_RIGHT:
        swap_focused_item(ide, id == WSAP_ACT_PANE_SWAP_ITEM_LEFT);
        return true;
    case WSAP_ACT_PANE_TOGGLE_PIN_TAB:
        wsap_ide_toggle_tab_pin(ide, wsap_ide_active_tab(ide));
        return true;

    /* --- Project panel --- */
    case WSAP_ACT_PROJECT_PANEL_COLLAPSE_ALL_ENTRIES:
        if (ide->project) wsap_project_collapse_all(ide->project);
        wsap_panels_rebuild_for(ide, WSAP_PANEL_FILES);
        return true;
    case WSAP_ACT_PROJECT_PANEL_COLLAPSE_SELECTED_ENTRY:
        if (ide->project) wsap_project_set_expanded(ide->project, ide->project_selected, false);
        wsap_panels_rebuild_for(ide, WSAP_PANEL_FILES);
        return true;
    case WSAP_ACT_PROJECT_PANEL_EXPAND_ALL_ENTRIES:
        if (ide->project) wsap_project_expand_all(ide->project);
        wsap_panels_rebuild_for(ide, WSAP_PANEL_FILES);
        return true;
    case WSAP_ACT_PROJECT_PANEL_EXPAND_SELECTED_ENTRY:
        if (ide->project) wsap_project_set_expanded(ide->project, ide->project_selected, true);
        wsap_panels_rebuild_for(ide, WSAP_PANEL_FILES);
        return true;
    case WSAP_ACT_PROJECT_PANEL_NEW_FILE:
    case WSAP_ACT_PROJECT_PANEL_NEW_DIRECTORY: {
        char seed[PATH_MAX];
        if (!selected_project_dir(ide, seed, sizeof(seed), true)) return true;
        bool folder = id == WSAP_ACT_PROJECT_PANEL_NEW_DIRECTORY;
        wsap_modals_open_prompt(ide, folder ? WSAP_PROMPT_NEW_DIR : WSAP_PROMPT_NEW_FILE,
                                folder ? "New Directory" : "New File", seed);
        return true;
    }
    case WSAP_ACT_PROJECT_PANEL_RENAME: {
        const wsap_project_entry *ent = wsap_project_entry_get(ide->project, ide->project_selected);
        wsap_modals_open_prompt(ide, WSAP_PROMPT_RENAME_FILE, "Rename",
                                ent && ent->path ? ent->path : "");
        return true;
    }
    case WSAP_ACT_PROJECT_PANEL_DUPLICATE: {
        const wsap_project_entry *ent = wsap_project_entry_get(ide->project, ide->project_selected);
        if (ent && ent->path) {
            char *dst = NULL;
            if (wsap_project_duplicate(ide->project, ent->path, &dst)) {
                wsap_panels_rebuild_for(ide, WSAP_PANEL_FILES);
                wsap_ide_show_toast(ide, dst ? dst : "Duplicated entry", NULL);
                free(dst);
            }
        }
        return true;
    }
    case WSAP_ACT_PROJECT_PANEL_CUT: {
        const wsap_project_entry *ent = wsap_project_entry_get(ide->project, ide->project_selected);
        if (ent && ent->path && wsap_project_clipboard_cut(ide->project, ent->path)) {
            wsap_ide_show_toast(ide, "Cut entry", NULL);
        }
        return true;
    }
    case WSAP_ACT_PROJECT_PANEL_COPY: {
        const wsap_project_entry *ent = wsap_project_entry_get(ide->project, ide->project_selected);
        if (ent && ent->path && wsap_project_clipboard_copy(ide->project, ent->path)) {
            wsap_ide_show_toast(ide, "Copied entry", NULL);
        }
        return true;
    }
    case WSAP_ACT_PROJECT_PANEL_COPY_PATH: {
        const wsap_project_entry *ent = wsap_project_entry_get(ide->project, ide->project_selected);
        if (ent) wsap_dispatch_copy_path(ide, ent->path, false);
        return true;
    }
    case WSAP_ACT_PROJECT_PANEL_PASTE: {
        char dir[PATH_MAX];
        if (!selected_project_dir(ide, dir, sizeof(dir), false)) return true;
        char *dst = NULL;
        if (dir[0] && wsap_project_clipboard_paste(ide->project, dir, &dst)) {
            wsap_panels_rebuild_for(ide, WSAP_PANEL_FILES);
            free(dst);
        }
        return true;
    }
    case WSAP_ACT_PROJECT_PANEL_UNDO:
    case WSAP_ACT_PROJECT_PANEL_REDO: {
        bool undo = id == WSAP_ACT_PROJECT_PANEL_UNDO;
        if (undo ? wsap_project_can_undo(ide->project) : wsap_project_can_redo(ide->project)) {
            if (undo ? wsap_project_undo(ide->project) : wsap_project_redo(ide->project))
                wsap_panels_rebuild_for(ide, WSAP_PANEL_FILES);
            else
                wsap_ide_show_toast(ide, undo ? "Cannot undo this file operation." :
                                                "Cannot redo this file operation.", NULL);
        }
        return true;
    }
    case WSAP_ACT_PROJECT_PANEL_DELETE: {
        const wsap_project_entry *ent = wsap_project_entry_get(ide->project, ide->project_selected);
        if (ent && ent->path && !ide->headless) {
            wsap_project_delete_permanent(ide->project, ent->path);
            wsap_panels_rebuild_for(ide, WSAP_PANEL_FILES);
        }
        return true;
    }
    case WSAP_ACT_PROJECT_PANEL_TRASH: {
        const wsap_project_entry *ent = wsap_project_entry_get(ide->project, ide->project_selected);
        if (ent && ent->path && !ide->headless) {
            wsap_project_trash(ide->project, ent->path);
            wsap_panels_rebuild_for(ide, WSAP_PANEL_FILES);
        }
        return true;
    }
    case WSAP_ACT_PROJECT_PANEL_COMPARE_MARKED_FILES: {
        const char *a = NULL, *b = NULL;
        if (ide->project && wsap_project_get_compare_pair(ide->project, &a, &b)) {
            if (wsap_ide_open_file(ide, a, 0u, 0u)) wsap_ide_open_file_beside(ide, b, NULL);
        } else {
            wsap_ide_show_toast(ide, "Mark exactly two files to compare", NULL);
        }
        return true;
    }
    case WSAP_ACT_PROJECT_PANEL_OPEN:
    case WSAP_ACT_PROJECT_PANEL_QUICK_LOOK: {
        const wsap_project_entry *ent = wsap_project_entry_get(ide->project, ide->project_selected);
        if (ent && ent->path) {
            if (ent->is_dir) {
                wsap_project_toggle_expanded(ide->project, ide->project_selected);
                wsap_panels_rebuild_for(ide, WSAP_PANEL_FILES);
            } else {
                wsap_ide_open_file(ide, ent->path, 0u, 0u);
            }
        }
        return true;
    }
    case WSAP_ACT_PROJECT_PANEL_OPEN_CONTEXT_MENU: {
        if (!ide->headless) {
            wsap_panels_open_project_context_menu(ide, (wui_tk_vec2i){ 60, 100 });
        }
        return true;
    }
    case WSAP_ACT_PROJECT_PANEL_OPEN_WITH_SYSTEM: {
        const wsap_project_entry *ent = wsap_project_entry_get(ide->project, ide->project_selected);
        if (ent && ent->path && !ide->headless) {
            wsap_project_open_with_system(ent->path);
        }
        return true;
    }
    case WSAP_ACT_PROJECT_PANEL_REVEAL_IN_FILE_MANAGER: {
        const wsap_project_entry *ent = wsap_project_entry_get(ide->project, ide->project_selected);
        if (ent && ent->path && !ide->headless) {
            wsap_project_reveal_in_file_manager(ent->path);
        }
        return true;
    }
    case WSAP_ACT_PROJECT_PANEL_TOGGLE_FOCUS:
        toggle_tool(ide, WSAP_PANEL_FILES, WSAP_FOCUS_PROJECT_PANEL);
        return true;

    /* --- Project search & symbols --- */
    case WSAP_ACT_PROJECT_PANEL_NEW_SEARCH_IN_DIRECTORY: {
        char dir[PATH_MAX];
        if (selected_project_dir(ide, dir, sizeof(dir), false) && *dir)
            wsap_panels_open_search(ide, dir);
        return true;
    }
    case WSAP_ACT_PANE_DEPLOY_SEARCH:
    case WSAP_ACT_PROJECT_SEARCH_OPEN_TEXT_FINDER:
        wsap_panels_open_search(ide, NULL);
        if (arg_bool(arg_json, "replace_enabled", false))
            wsap_panels_toggle_project_replace(ide);
        return true;
    case WSAP_ACT_PROJECT_SEARCH_FIND_TODO_AND_FIXME:
        wsap_panels_find_markers(ide);
        return true;
    case WSAP_ACT_PROJECT_SEARCH_SEARCH_IN_NEW:
        wsap_panels_open_search_results(ide);
        return true;
    case WSAP_ACT_PROJECT_SEARCH_TOGGLE_ALL_SEARCH_RESULTS:
        wsap_panels_toggle_search_results(ide);
        return true;
    case WSAP_ACT_PROJECT_SEARCH_TOGGLE_FILTERS:
        ide->project_search_show_filters = !ide->project_search_show_filters;
        wsap_panels_rebuild_for(ide, WSAP_PANEL_SEARCH);
        return true;
    case WSAP_ACT_PROJECT_SEARCH_TOGGLE_FOCUS:
        toggle_tool(ide, WSAP_PANEL_SEARCH, WSAP_FOCUS_SEARCH_PANEL);
        return true;
    case WSAP_ACT_PROJECT_SYMBOLS_TOGGLE:
        if (ide->modal_kind == WSAP_MODAL_PROJECT_SYMBOLS) wsap_modals_close(ide);
        else wsap_modals_open(ide, WSAP_MODAL_PROJECT_SYMBOLS);
        return true;
    case WSAP_ACT_WORKSPACE_OPEN_RECENT_FILES:
        wsap_modals_open(ide, WSAP_MODAL_RECENT_FILES);
        return true;
    case WSAP_ACT_PROJECTS_OPEN_RECENT:
        wsap_modals_open(ide, WSAP_MODAL_RECENT_PROJECTS);
        return true;
    case WSAP_ACT_RECENT_PROJECTS_ADD_TO_WORKSPACE: {
        const wsap_picker_entry *entry = ide->modal_kind == WSAP_MODAL_RECENT_PROJECTS
            ? selected_visible_picker_entry(ide) : NULL;
        if (entry && entry->payload && entry->payload[0]) {
            wsap_ide_open_folder(ide, entry->payload);
        } else {
            wsap_modals_open(ide, WSAP_MODAL_RECENT_PROJECTS);
        }
        return true;
    }
    case WSAP_ACT_RECENT_PROJECTS_REMOVE_SELECTED:
        wsap_modals_remove_selected(ide);
        return true;
    case WSAP_ACT_RECENT_PROJECTS_TOGGLE_ACTIONS_MENU:
        wsap_modals_open(ide, WSAP_MODAL_RECENT_PROJECTS);
        return true;

    /* --- REPL --- */
    case WSAP_ACT_REPL_RUN:
    case WSAP_ACT_REPL_RUN_IN_PLACE: {
        if (wsap_python_source(wsap_ide_active_tab(ide))) {
            wsap_python_action(ide, WSAP_ACT_PYTHON_RUN_SELECTION);
            return true;
        }
        wsap_editor_view *ev = wsap_ide_active_editor(ide);
        if (ev) {
            char *sel = wsap_editor_view_copy_selection(ev);
            struct wsap_term *term = wsap_ide_active_term(ide);
            if (sel && sel[0] && term && !ide->headless) {
                wsap_term_run_command(term, sel);
            } else {
                wsap_ide_show_toast(ide, "No active REPL selection or terminal", NULL);
            }
            free(sel);
        }
        return true;
    }

    /* --- Search --- */
    case WSAP_ACT_SEARCH_FOCUS_SEARCH:
        if (ide->focus_part == WSAP_FOCUS_KEYMAP) {
            wsap_panels_keymap_action(ide, id);
        } else if (ide->focus_part == WSAP_FOCUS_SEARCH_PANEL && ide->dock_search_input) {
            wui_tk_widget_focus(wui_tk_input_widget(ide->dock_search_input));
        } else {
            deploy_buffer_search(ide, false, false);
        }
        return true;
    case WSAP_ACT_SEARCH_NEXT_HISTORY_QUERY:
    case WSAP_ACT_SEARCH_PREVIOUS_HISTORY_QUERY: {
        const char *q = id == WSAP_ACT_SEARCH_NEXT_HISTORY_QUERY
            ? wsap_search_history_next(&ide->search_history)
            : wsap_search_history_prev(&ide->search_history);
        if (!q) return true;
        if (ide->focus_part == WSAP_FOCUS_SEARCH_PANEL) {
            if (ide->dock_search_input) {
                wui_tk_input_set_text(ide->dock_search_input, q);
                wsap_panels_invalidate_search(ide);
            }
        } else {
            wsap_ide_set_buffer_query(ide, q);
        }
        return true;
    }
    case WSAP_ACT_SEARCH_REPLACE_ALL:
        if (ide->focus_part == WSAP_FOCUS_SEARCH_PANEL) wsap_panels_replace_project_matches(ide);
        else wsap_buffer_search_replace(ide, ide->active_pane, true);
        return true;
    case WSAP_ACT_SEARCH_REPLACE_NEXT:
        if (ide->focus_part != WSAP_FOCUS_SEARCH_PANEL)
            wsap_buffer_search_replace(ide, ide->active_pane, false);
        return true;
    case WSAP_ACT_SEARCH_SELECT_ALL_MATCHES: {
        if (ide->focus_part == WSAP_FOCUS_SEARCH_PANEL) return true;
        wsap_ide_pane_update_search(ide, ide->active_pane);
        wsap_editor_view *ev = wsap_ide_active_editor(ide);
        if (ev && ev->search_matches && ev->search_match_count > 0u) {
            wsap_cursors_snapshot_push(&ev->cursors);
            wsap_cursors_set(&ev->cursors, ev->search_matches[0].start,
                             ev->search_matches[0].end);
            for (size_t i = 1u; i < ev->search_match_count; i++) {
                struct wsap_cursor c = { ev->search_matches[i].start,
                                         ev->search_matches[i].end, 0u, false };
                wsap_cursors_add(&ev->cursors, c, ev->doc);
            }
            refresh_editor(ide, ev);
        }
        return true;
    }
    case WSAP_ACT_SEARCH_SELECT_NEXT_MATCH:
    case WSAP_ACT_SEARCH_SELECT_PREVIOUS_MATCH:
        if (ide->focus_part != WSAP_FOCUS_SEARCH_PANEL)
            wsap_ide_pane_search_step(ide, ide->active_pane,
                                      id == WSAP_ACT_SEARCH_SELECT_NEXT_MATCH ? 1 : -1);
        return true;
    case WSAP_ACT_SEARCH_TOGGLE_CASE_SENSITIVE:
        toggle_search_option(ide, &options->case_sensitive,
                             options->case_sensitive ? "Case sensitive: off" : "Case sensitive: on");
        return true;
    case WSAP_ACT_SEARCH_TOGGLE_INCLUDE_IGNORED:
        toggle_search_option(ide, &options->include_ignored,
                             options->include_ignored ? "Include ignored: off" : "Include ignored: on");
        return true;
    case WSAP_ACT_SEARCH_TOGGLE_PRESERVE_CASE:
        if (options->regex) {
            wsap_ide_show_toast(ide, "Preserve Case requires a literal search", NULL);
            return true;
        }
        options->preserve_case = !options->preserve_case;
        if (options == &ide->project_search_opts)
            wsap_panels_sync_project_replace(ide);
        else
            wsap_buffer_search_attach(ide, ide->active_pane, NULL);
        return true;
    case WSAP_ACT_SEARCH_TOGGLE_REGEX:
#ifdef WSAP_HAS_PCRE2
        toggle_search_option(ide, &options->regex,
                             options->regex ? "Regex search: off" : "Regex search: on");
#else
        wsap_ide_show_toast(ide, "Regular expressions require PCRE2 support", NULL);
#endif
        return true;
    case WSAP_ACT_SEARCH_TOGGLE_REPLACE:
        if (ide->focus_part == WSAP_FOCUS_SEARCH_PANEL) {
            wsap_panels_toggle_project_replace(ide);
        } else if (ide->active_pane) {
            bool show_rep = !(ide->active_pane->buffer_search_open &&
                              ide->active_pane->buffer_replace_open);
            wsap_ide_pane_set_search_open(ide, ide->active_pane, true,
                                          show_rep, show_rep);
        }
        return true;
    case WSAP_ACT_SEARCH_TOGGLE_SELECTION:
        if (ide->focus_part != WSAP_FOCUS_SEARCH_PANEL)
            wsap_buffer_search_toggle_selection(ide);
        return true;
    case WSAP_ACT_SEARCH_TOGGLE_WHOLE_WORD:
        toggle_search_option(ide, &options->whole_word,
                             options->whole_word ? "Whole word: off" : "Whole word: on");
        return true;

    /* --- Settings editor & profile selector --- */
    case WSAP_ACT_SETTINGS_EDITOR_FOCUS_FILE:
        open_config_file(ide, arg_int(arg_json, NULL, 0));
        return true;
    case WSAP_ACT_SETTINGS_EDITOR_COLLAPSE_NAV_ENTRY:
    case WSAP_ACT_SETTINGS_EDITOR_EXPAND_NAV_ENTRY:
    case WSAP_ACT_SETTINGS_EDITOR_FOCUS_FIRST_NAV_ENTRY:
    case WSAP_ACT_SETTINGS_EDITOR_FOCUS_LAST_NAV_ENTRY:
    case WSAP_ACT_SETTINGS_EDITOR_FOCUS_NEXT_FILE:
    case WSAP_ACT_SETTINGS_EDITOR_FOCUS_NEXT_NAV_ENTRY:
    case WSAP_ACT_SETTINGS_EDITOR_FOCUS_NEXT_ROOT_NAV_ENTRY:
    case WSAP_ACT_SETTINGS_EDITOR_FOCUS_PREVIOUS_FILE:
    case WSAP_ACT_SETTINGS_EDITOR_FOCUS_PREVIOUS_NAV_ENTRY:
    case WSAP_ACT_SETTINGS_EDITOR_FOCUS_PREVIOUS_ROOT_NAV_ENTRY:
    case WSAP_ACT_SETTINGS_EDITOR_TOGGLE_FOCUS_NAV:
        wsap_panels_settings_action(ide, id);
        return true;
    case WSAP_ACT_SETTINGS_EDITOR_MINIMIZE: {
        wsap_tab *tab = wsap_ide_active_tab(ide);
        if (tab && tab->kind == WSAP_ITEM_SETTINGS && ide->active_pane) {
            wsap_ide_close_tab(ide, ide->active_pane, ide->active_pane->active_index, false);
        }
        return true;
    }
    case WSAP_ACT_SETTINGS_EDITOR_OPEN_CURRENT_FILE:
        open_config_file(ide, 0);
        return true;
    case WSAP_ACT_SETTINGS_PROFILE_SELECTOR_TOGGLE:
        wsap_modals_open(ide, WSAP_MODAL_PROFILES);
        return true;

    /* --- Stash picker --- */
    case WSAP_ACT_STASH_PICKER_DROP_STASH_ITEM:
        if (ide->git) {
            size_t idx = 0u;
            if (!resolve_stash_index(ide, &idx)) {
                return true;
            }
            bool reopen = ide->modal_kind == WSAP_MODAL_STASHES;
            wsap_git_err err = wsap_git_stash_drop(ide->git, idx);
            if (err == WSAP_GIT_OK) {
                wsap_panels_git_refresh(ide, WSAP_ACT_NONE);
                if (reopen) wsap_modals_open(ide, WSAP_MODAL_STASHES);
            } else {
                git_toast_err(ide, "Drop stash failed", err);
            }
        }
        return true;
    case WSAP_ACT_STASH_PICKER_SHOW_STASH_ITEM:
        wsap_modals_open(ide, WSAP_MODAL_STASHES);
        return true;

    /* --- SVG preview --- */
    case WSAP_ACT_SVG_OPEN_PREVIEW:
    case WSAP_ACT_SVG_OPEN_PREVIEW_TO_THE_SIDE:
        wsap_ide_open_preview(ide, WSAP_ITEM_SVG, id == WSAP_ACT_SVG_OPEN_PREVIEW_TO_THE_SIDE);
        return true;

    /* --- Tab switcher --- */
    case WSAP_ACT_TAB_SWITCHER_CLOSE_SELECTED_ITEM:
        wsap_modals_remove_selected(ide);
        return true;
    case WSAP_ACT_TAB_SWITCHER_TOGGLE:
        if (ide->modal_kind == WSAP_MODAL_TAB_SWITCHER) {
            wsap_modals_close(ide);
        } else {
            wsap_modals_open(ide, WSAP_MODAL_TAB_SWITCHER);
            if (arg_bool(arg_json, "select_last", false)) {
                wsap_modals_move_selection(ide, 0, 1);
            }
        }
        return true;

    /* --- Tabular data --- */
    case WSAP_ACT_TABULAR_DATA_CLEAR_SELECTION: {
        wsap_tab *tab = wsap_ide_active_tab(ide);
        if (tab && tab->table_view) {
            wsap_table_clear_selection(&tab->table_view->doc);
            invalidate_widget(&tab->table_view->widget);
        }
        return true;
    }
    case WSAP_ACT_TABULAR_DATA_EXTEND_SELECTION:
    case WSAP_ACT_TABULAR_DATA_MOVE_FOCUSED_CELL: {
        wsap_tab *tab = wsap_ide_active_tab(ide);
        if (tab && tab->table_view) {
            move_table_focus(tab->table_view, arg_json, id == WSAP_ACT_TABULAR_DATA_EXTEND_SELECTION);
        }
        return true;
    }
    case WSAP_ACT_TABULAR_DATA_OPEN_PREVIEW:
    case WSAP_ACT_TABULAR_DATA_OPEN_PREVIEW_TO_THE_SIDE:
        wsap_ide_open_preview(ide, WSAP_ITEM_TABLE, id == WSAP_ACT_TABULAR_DATA_OPEN_PREVIEW_TO_THE_SIDE);
        return true;

    /* --- Tasks --- */
    case WSAP_ACT_TASK_RERUN:
        rerun_last_task(ide);
        return true;
    case WSAP_ACT_TASK_SPAWN:
        wsap_modals_open(ide, WSAP_MODAL_TASKS);
        return true;

    /* --- Terminal & terminal panel --- */
    case WSAP_ACT_TERMINAL_CLEAR: {
        struct wsap_term *term = wsap_ide_active_term(ide);
        wsap_term_clear(term);
        if (wsap_ide_active_term_view(ide)) {
            invalidate_widget(&wsap_ide_active_term_view(ide)->widget);
        }
        return true;
    }
    case WSAP_ACT_TERMINAL_COPY: {
        wsap_terminal_view_copy(wsap_ide_active_term_view(ide));
        return true;
    }
    case WSAP_ACT_TERMINAL_PASTE:
    case WSAP_ACT_TERMINAL_PASTE_TEXT: {
        wsap_terminal_view *view = wsap_ide_active_term_view(ide);
        char text[512];
        if (id == WSAP_ACT_TERMINAL_PASTE_TEXT && arg_json &&
            (arg_str(arg_json, NULL, text, sizeof(text)) || arg_str(arg_json, "text", text, sizeof(text))))
            wsap_terminal_view_paste(view, text, strlen(text));
        else
            wsap_terminal_view_request_paste(view, false);
        return true;
    }
    case WSAP_ACT_TERMINAL_RERUN_TASK:
        rerun_last_task(ide);
        return true;
    case WSAP_ACT_TERMINAL_SCROLL_LINE_DOWN:
        wsap_term_scroll_lines(wsap_ide_active_term(ide), -1);
        if (wsap_ide_active_term_view(ide)) {
            invalidate_widget(&wsap_ide_active_term_view(ide)->widget);
        }
        return true;
    case WSAP_ACT_TERMINAL_SCROLL_LINE_UP:
        wsap_term_scroll_lines(wsap_ide_active_term(ide), 1);
        if (wsap_ide_active_term_view(ide)) {
            invalidate_widget(&wsap_ide_active_term_view(ide)->widget);
        }
        return true;
    case WSAP_ACT_TERMINAL_SCROLL_PAGE_DOWN:
        wsap_term_scroll_page(wsap_ide_active_term(ide), -1);
        if (wsap_ide_active_term_view(ide)) {
            invalidate_widget(&wsap_ide_active_term_view(ide)->widget);
        }
        return true;
    case WSAP_ACT_TERMINAL_SCROLL_PAGE_UP:
        wsap_term_scroll_page(wsap_ide_active_term(ide), 1);
        if (wsap_ide_active_term_view(ide)) {
            invalidate_widget(&wsap_ide_active_term_view(ide)->widget);
        }
        return true;
    case WSAP_ACT_TERMINAL_SCROLL_TO_BOTTOM:
        wsap_term_scroll_to_bottom(wsap_ide_active_term(ide));
        if (wsap_ide_active_term_view(ide)) {
            invalidate_widget(&wsap_ide_active_term_view(ide)->widget);
        }
        return true;
    case WSAP_ACT_TERMINAL_SCROLL_TO_TOP:
        wsap_term_scroll_to_top(wsap_ide_active_term(ide));
        if (wsap_ide_active_term_view(ide)) {
            invalidate_widget(&wsap_ide_active_term_view(ide)->widget);
        }
        return true;
    case WSAP_ACT_TERMINAL_SEND_KEYSTROKE:
        send_keystroke_to_terminal(ide, arg_json);
        return true;
    case WSAP_ACT_TERMINAL_SEND_TEXT:
        send_text_to_terminal(ide, arg_json);
        return true;
    case WSAP_ACT_TERMINAL_SHOW_CHARACTER_PALETTE:
        wsap_modals_open_char_palette(ide);
        return true;
    case WSAP_ACT_TERMINAL_TOGGLE_VI_MODE: {
        struct wsap_term *term = wsap_ide_active_term(ide);
        wsap_terminal_view *tv = wsap_ide_active_term_view(ide);
        wsap_term_toggle_vi_mode(term);
        if (tv) {
            ide->focus_part = WSAP_FOCUS_TERMINAL;
            wui_tk_widget_focus(&tv->widget);
            invalidate_widget(&tv->widget);
        }
        wsap_ide_show_toast(ide, wsap_term_is_vi_mode(term) ? "Terminal vi mode enabled" : "Terminal vi mode disabled", NULL);
        return true;
    }
    case WSAP_ACT_TERMINAL_PANEL_TOGGLE:
        wsap_ide_toggle_bottom_terminal(ide);
        return true;

    /* --- Text finder, theme, toast, toolchain --- */
    case WSAP_ACT_TEXT_FINDER_TOGGLE:
        if (ide->active_pane && ide->active_pane->buffer_search_open) {
            wsap_ide_pane_set_search_open(ide, ide->active_pane, false, false, false);
        } else {
            deploy_buffer_search(ide, false, false);
        }
        return true;
    case WSAP_ACT_THEME_TOGGLE_MODE: {
        const wsap_theme *next = wsap_theme_toggle_mode(ide->theme);
        if (next) {
            wsap_ide_apply_theme(ide, next->name);
            wsap_ide_show_toast(ide, next->name, NULL);
        }
        return true;
    }
    case WSAP_ACT_THEME_SELECTOR_TOGGLE:
        wsap_modals_open(ide, WSAP_MODAL_THEMES);
        return true;
    case WSAP_ACT_TOAST_RUN_ACTION:
        if (ide->toast_action_name[0]) {
            wsap_action_id target = wsap_action_find(ide->toast_action_name);
            ide->toast_action_name[0] = '\0';
            if (target != WSAP_ACT_NONE && target != WSAP_ACT_TOAST_RUN_ACTION) {
                wsap_dispatch_action(ide, target, NULL);
            }
        }
        return true;
    case WSAP_ACT_TOOLCHAIN_ADD_TOOLCHAIN:
        wsap_modals_open_prompt(ide, WSAP_PROMPT_ADD_TOOLCHAIN, "Add Toolchain Path", "");
        return true;

    /* --- Variable list --- */
    case WSAP_ACT_VARIABLE_LIST_ADD_WATCH:
        wsap_modals_open_prompt(ide, WSAP_PROMPT_ADD_WATCH, "Add Watch Expression", "");
        return true;
    case WSAP_ACT_VARIABLE_LIST_COLLAPSE_SELECTED_ENTRY:
        wsap_panels_debug_collapse_selected(ide);
        return true;
    case WSAP_ACT_VARIABLE_LIST_COPY_VARIABLE_NAME:
        if (ide->dap) {
            size_t vc = 0u;
            const wsap_dap_variable *vars = wsap_dap_variables(ide->dap, &vc);
            if (vars && ide->var_selected < vc && vars[ide->var_selected].name) {
                copy_text_to_clipboard(ide, vars[ide->var_selected].name);
            }
        }
        return true;
    case WSAP_ACT_VARIABLE_LIST_COPY_VARIABLE_VALUE:
        if (ide->dap) {
            size_t vc = 0u;
            const wsap_dap_variable *vars = wsap_dap_variables(ide->dap, &vc);
            if (vars && ide->var_selected < vc && vars[ide->var_selected].value) {
                copy_text_to_clipboard(ide, vars[ide->var_selected].value);
            }
        }
        return true;
    case WSAP_ACT_VARIABLE_LIST_EDIT_VARIABLE:
        wsap_modals_open_prompt(ide, WSAP_PROMPT_EDIT_VAR, "Edit Variable Value", "");
        return true;
    case WSAP_ACT_VARIABLE_LIST_REMOVE_WATCH:
        if (ide->dap && ide->var_selected < wsap_dap_watch_count(ide->dap)) {
            wsap_dap_remove_watch(ide->dap, ide->var_selected);
            wsap_panels_rebuild_for(ide, WSAP_PANEL_DEBUG);
        }
        return true;

    /* --- Welcome & which-key --- */
    case WSAP_ACT_WELCOME_OPEN_RECENT_PROJECT: {
        int64_t idx = arg_int(arg_json, NULL, 0);
        if (idx >= 0 && (size_t)idx < ide->settings.recent_project_count) {
            wsap_ide_open_folder(ide, ide->settings.recent_project_count > 0u
                                 ? ide->settings.recent_projects[idx] : NULL);
        } else {
            wsap_modals_open(ide, WSAP_MODAL_RECENT_PROJECTS);
        }
        return true;
    }
    case WSAP_ACT_WHICH_KEY_SHOW_PENDING_BINDINGS:
        ide->which_key_visible = ide->pending_hint_count && !ide->which_key_visible;
        wsap_modals_refresh_which_key(ide);
        return true;

    /* --- Workspace --- */
    case WSAP_ACT_WORKSPACE_ACTIVATE_PANE: {
        int64_t idx = arg_int(arg_json, NULL, 0);
        if (ide->focus_part == WSAP_FOCUS_TERMINAL) {
            activate_focused_item(ide, (size_t)idx);
            return true;
        }
        if (idx >= 0 && idx < WSAP_DOCK_CAP && ide->dock_panel_count[idx])
            wsap_ide_focus_dock_panel(ide, ide->dock_active_panel[idx]);
        else focus_workspace_editor(ide);
        return true;
    }
    case WSAP_ACT_WORKSPACE_ACTIVATE_PANE_UP:
        wsap_ide_activate_pane_dir(ide, 0, -1);
        return true;
    case WSAP_ACT_WORKSPACE_ACTIVATE_PANE_DOWN:
        wsap_ide_activate_pane_dir(ide, 0, 1);
        return true;
    case WSAP_ACT_WORKSPACE_ACTIVATE_PANE_LEFT:
        wsap_ide_activate_pane_dir(ide, -1, 0);
        return true;
    case WSAP_ACT_WORKSPACE_ACTIVATE_PANE_RIGHT:
        wsap_ide_activate_pane_dir(ide, 1, 0);
        return true;
    case WSAP_ACT_WORKSPACE_SWAP_PANE_UP:
        wsap_ide_swap_pane_dir(ide, 0, -1);
        return true;
    case WSAP_ACT_WORKSPACE_SWAP_PANE_DOWN:
        wsap_ide_swap_pane_dir(ide, 0, 1);
        return true;
    case WSAP_ACT_WORKSPACE_SWAP_PANE_LEFT:
        wsap_ide_swap_pane_dir(ide, -1, 0);
        return true;
    case WSAP_ACT_WORKSPACE_SWAP_PANE_RIGHT:
        wsap_ide_swap_pane_dir(ide, 1, 0);
        return true;
    case WSAP_ACT_WORKSPACE_ADD_FOLDER_TO_PROJECT:
        wsap_modals_open_prompt(ide, WSAP_PROMPT_OPEN_FOLDER, "Add Folder to Project", "");
        return true;
    case WSAP_ACT_WORKSPACE_CLOSE_ACTIVE_DOCK:
        wsap_ide_close_dock(ide, active_dock(ide));
        return true;
    case WSAP_ACT_WORKSPACE_CLOSE_ALL_ITEMS_AND_PANES:
    case WSAP_ACT_WORKSPACE_CLOSE_INACTIVE_TABS_AND_PANES:
        wsap_ide_close_items(ide, ide->active_pane, id, arg_bool(arg_json, "close_pinned", false));
        return true;
    case WSAP_ACT_WORKSPACE_CLOSE_WINDOW:
        if (wsap_is_float(focused_dock(ide))) wsap_ide_close_dock(ide, ide->focused_dock);
        else wsap_ide_request_quit(ide);
        return true;
    case WSAP_ACT_WORKSPACE_COPY_FILE_LOCATION:
        wsap_dispatch_copy_file_location(ide, wsap_ide_active_tab(ide));
        return true;
    case WSAP_ACT_WORKSPACE_COPY_PATH:
    case WSAP_ACT_WORKSPACE_COPY_RELATIVE_PATH: {
        bool terminal = ide->focus_part == WSAP_FOCUS_TERMINAL;
        char *cwd = terminal ? wsap_term_cwd(wsap_ide_active_term(ide)) : NULL;
        const char *path = terminal ? cwd : active_file_path(ide);
        wsap_dispatch_copy_path(ide, path, id == WSAP_ACT_WORKSPACE_COPY_RELATIVE_PATH);
        free(cwd);
        return true;
    }
    case WSAP_ACT_WORKSPACE_DECREASE_ACTIVE_DOCK_SIZE:
        wsap_ide_resize_dock(ide, active_dock(ide), -dock_step(arg_json), false);
        return true;
    case WSAP_ACT_WORKSPACE_INCREASE_ACTIVE_DOCK_SIZE:
        wsap_ide_resize_dock(ide, active_dock(ide), dock_step(arg_json), false);
        return true;
    case WSAP_ACT_WORKSPACE_RESET_ACTIVE_DOCK_SIZE:
        wsap_ide_resize_dock(ide, active_dock(ide), 0, true);
        return true;
    case WSAP_ACT_WORKSPACE_DECREASE_OPEN_DOCKS_SIZE:
        wsap_ide_resize_open_docks(ide, -dock_step(arg_json), false);
        return true;
    case WSAP_ACT_WORKSPACE_INCREASE_OPEN_DOCKS_SIZE:
        wsap_ide_resize_open_docks(ide, dock_step(arg_json), false);
        return true;
    case WSAP_ACT_WORKSPACE_RESET_OPEN_DOCKS_SIZE:
        wsap_ide_resize_open_docks(ide, 0, true);
        return true;
    case WSAP_ACT_WORKSPACE_FOCUS_NEXT_PART:
        focus_cycle_part(ide, 1);
        return true;
    case WSAP_ACT_WORKSPACE_FOCUS_PREVIOUS_PART:
        focus_cycle_part(ide, -1);
        return true;
    case WSAP_ACT_WORKSPACE_NEW_FILE:
        wsap_ide_open_new_file(ide);
        return true;
    case WSAP_ACT_WORKSPACE_NEW_TERMINAL:
        if (ide->headless) {
            wsap_ide_focus_dock_panel(ide, WSAP_PANEL_TERMINAL);
        } else if (wsap_dock_is_open(ide, ide->focused_dock) &&
                   ide->dock_active_panel[ide->focused_dock] == WSAP_PANEL_TERMINAL) {
            if (!wsap_ide_new_dock_terminal(ide))
                wsap_ide_show_toast(ide, "Could not start a new terminal", NULL);
        } else {
            wsap_ide_open_terminal_tab(ide, NULL, "Terminal");
        }
        return true;
    case WSAP_ACT_WORKSPACE_NEW_WINDOW:
        if (ide->headless) {
            wsap_ide_show_toast(ide, "New window skipped in headless mode", NULL);
        } else if (!launch_new_window()) {
            wsap_ide_show_toast(ide, "Failed to launch new window", NULL);
        }
        return true;
    case WSAP_ACT_WORKSPACE_OPEN:
        wsap_ide_request_open_dialog(ide, true);
        return true;
    case WSAP_ACT_WORKSPACE_OPEN_FILES:
        wsap_ide_request_open_dialog(ide, false);
        return true;
    case WSAP_ACT_WORKSPACE_OPEN_WITH_SYSTEM: {
        const char *path = active_file_path(ide);
        if (path && !ide->headless) {
            wsap_project_open_with_system(path);
        }
        return true;
    }
    case WSAP_ACT_WORKSPACE_REOPEN_LAST_PICKER:
        wsap_modals_reopen_last_picker(ide);
        return true;
    case WSAP_ACT_WORKSPACE_SAVE: {
        wsap_tab *tab = wsap_ide_active_tab(ide);
        if (tab) wsap_ide_save_tab(ide, tab, ide->settings.format_on_save);
        return true;
    }
    case WSAP_ACT_WORKSPACE_SAVE_ALL:
        wsap_ide_save_all(ide);
        return true;
    case WSAP_ACT_WORKSPACE_SAVE_AS: {
        const char *path = active_file_path(ide);
        if (!path) wsap_ide_save_tab(ide, wsap_ide_active_tab(ide), false);
        else wsap_modals_open_prompt(ide, WSAP_PROMPT_SAVE_AS, "Save As", path);
        return true;
    }
    case WSAP_ACT_WORKSPACE_SAVE_WITHOUT_FORMAT: {
        wsap_tab *tab = wsap_ide_active_tab(ide);
        if (tab) wsap_ide_save_tab(ide, tab, false);
        return true;
    }
    case WSAP_ACT_WORKSPACE_TOGGLE_ALL_DOCKS: {
        bool any = false;
        for (int d = 0; d < WSAP_DOCK_COUNT; ++d)
            if (wsap_dock_is_open(ide, d)) any = true;
        for (int d = 0; d < WSAP_DOCK_COUNT; ++d) {
            if (ide->dock_panel_count[d]) wsap_ide_set_dock_open(ide, d, !any);
        }
        return true;
    }
    case WSAP_ACT_WORKSPACE_TOGGLE_BOTTOM_DOCK:
        if (!wsap_dock_is_open(ide, WSAP_DOCK_BOTTOM) && ide->dock_panel_count[WSAP_DOCK_BOTTOM])
            wsap_ide_focus_dock_panel(ide, ide->dock_active_panel[WSAP_DOCK_BOTTOM]);
        else wsap_ide_toggle_dock(ide, WSAP_DOCK_BOTTOM);
        return true;
    case WSAP_ACT_WORKSPACE_TOGGLE_LEFT_DOCK:
        wsap_ide_toggle_dock(ide, WSAP_DOCK_LEFT);
        return true;
    case WSAP_ACT_WORKSPACE_TOGGLE_RIGHT_DOCK:
        wsap_ide_toggle_dock(ide, WSAP_DOCK_RIGHT);
        return true;
    case WSAP_ACT_WORKSPACE_TOGGLE_WORKTREE_SECURITY:
        ide->settings.trust_all_worktrees = !ide->settings.trust_all_worktrees;
        wsap_ide_reload_project_configs(ide);
        wsap_panels_refresh_settings(ide);
        wsap_ide_show_toast(ide, ide->settings.trust_all_worktrees
                            ? "All worktrees trusted" : "Worktree trust restricted", NULL);
        return true;
    case WSAP_ACT_WORKSPACE_TOGGLE_ZOOM:
        wsap_ide_set_zoom(ide, !ide->zoomed);
        return true;

    /* --- Worktree picker --- */
    case WSAP_ACT_WORKTREE_PICKER_DELETE_WORKTREE:
        delete_selected_worktree(ide, false);
        return true;
    case WSAP_ACT_WORKTREE_PICKER_FORCE_DELETE_WORKTREE:
        delete_selected_worktree(ide, true);
        return true;

    /* --- Application (zed::*) --- */
    case WSAP_ACT_ZED_DECREASE_BUFFER_FONT_SIZE:
    case WSAP_ACT_ZED_INCREASE_BUFFER_FONT_SIZE:
    case WSAP_ACT_ZED_RESET_BUFFER_FONT_SIZE:
    case WSAP_ACT_ZED_DECREASE_UI_FONT_SIZE:
    case WSAP_ACT_ZED_INCREASE_UI_FONT_SIZE:
    case WSAP_ACT_ZED_RESET_UI_FONT_SIZE:
        zoom_font(ide, id, arg_bool(arg_json, "persist", false));
        return true;
    case WSAP_ACT_ZED_OPEN_SETTINGS:
        open_preferences(ide, WSAP_ITEM_SETTINGS, "Settings");
        return true;
    case WSAP_ACT_LANGUAGE_SERVERS_CONFIGURE:
        open_preferences(ide, WSAP_ITEM_SETTINGS, "Settings");
        wsap_panels_show_lsp_settings(ide);
        return true;
    case WSAP_ACT_EDITOR_RESTART_LANGUAGE_SERVER: {
        size_t started = wsap_ide_restart_lsp(ide);
        wsap_ide_show_toast(ide, !ide->settings.lsp_enabled ? "Language servers are off"
                                 : started ? "Restarting the language server"
                                           : "No language server for this file", NULL);
        return true;
    }
    case WSAP_ACT_ZED_OPEN_SETTINGS_FILE:
        open_config_file(ide, 0);
        return true;
    case WSAP_ACT_ZED_OPEN_KEYMAP:
        open_preferences(ide, WSAP_ITEM_KEYMAP, "Keymap");
        return true;
    case WSAP_ACT_ZED_OPEN_KEYMAP_FILE:
        open_config_file(ide, 1);
        return true;
    case WSAP_ACT_ZED_OPEN_WORKTREE_SETUP_TASKS:
        open_config_file(ide, 2);
        return true;
    case WSAP_ACT_ZED_EXTENSIONS:
        wsap_modals_open_extensions(ide);
        return true;
    case WSAP_ACT_ZED_QUIT:
        wsap_ide_request_quit(ide);
        return true;
    case WSAP_ACT_ZED_TOGGLE_FULL_SCREEN:
        ide->fullscreen = !ide->fullscreen;
#ifdef WUI_TK_ENABLE_YASL
        if (ide->window && wui_tk_yasl_window_surface(ide->window)) {
            yasl_surface_request(wui_tk_yasl_window_surface(ide->window),
                                 ide->fullscreen ? YASL_REQUEST_FULLSCREEN : YASL_REQUEST_RESTORE);
        }
#endif
        return true;
    case WSAP_ACT_ZED_HIDE:
    case WSAP_ACT_ZED_HIDE_OTHERS:
    case WSAP_ACT_ZED_MINIMIZE:
#ifdef WUI_TK_ENABLE_YASL
        if (ide->window && wui_tk_yasl_window_surface(ide->window)) {
            yasl_surface_request(wui_tk_yasl_window_surface(ide->window),
                                 YASL_REQUEST_MINIMIZE);
        }
#endif
        return true;
    }

    return false;
}
