#define _XOPEN_SOURCE 700
#include "ui/workspace.h"
#include "ui/debug.h"
#include "ui/python/python.h"
#include "ui/python/console.h"
#include "ui/buffer_search.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include "platform/clock.h"
#include "platform/path.h"
#include "ide/debug/config.h"
#include "ide/python/python.h"
#include "ide/python/pytest.h"
#include "ide/lsp/lsp.h"
#include "ide/task/launch.h"
#ifdef _WIN32
#include "platform/win32/runtime.h"
#include "platform/win32/utf.h"
#endif
#include <unistd.h>
#include <yyjson.h>

#include "editor/annotations.h"
#include "editor/document.h"
#include "editor/position.h"
#include "editor/text.h"
#include "editor/vim/vim.h"
#include "ide/config_file.h"
#include "ide/checker.h"
#include "ide/project.h"
#include "ide/watcher.h"
#include <wui_tk/custom.h>
#include <wui_tk/input.h>
#include <wui_tk/file_dialog.h>
#include <wui_tk/platform.h>
#include <poll.h>
#include <yasl/yasl.h>
#include "ui/dispatch.h"
#include "ui/dnd.h"
#include "ui/docking/docking.h"
#include "ui/font/picker.h"
#include "ui/git/blame.h"
#include "ui/preview/call.h"
#include "ui/git/history.h"
#include "ui/modals.h"
#include "ui/panels.h"
#include "ui/recording/controls.h"
#include "ui/recovery.h"
#include "ui/terminal/links.h"
#include "ui/theme/import.h"

static bool is_dir_path(const char *path)
{
    struct stat st;
    return path && stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

static bool has_ext_ci(const char *path, const char *ext)
{
    if (!path || !ext) return false;
    size_t pl = strlen(path);
    size_t el = strlen(ext);
    if (pl < el) return false;
    return strcasecmp(path + pl - el, ext) == 0;
}

static const char *basename_of(const char *path)
{
    if (!path) return "Untitled";
    const char *s = strrchr(path, '/');
    return s ? s + 1 : path;
}

static wsap_pane *pane_create(void)
{
    return calloc(1u, sizeof(wsap_pane));
}

static void release_editor(wui_tk_retired_storage *storage)
{
    wsap_editor_view *view = WUI_TK_CONTAINER_OF(storage, wsap_editor_view, retired);
    wsap_editor_view_destroy(view);
    free(view);
}

typedef struct wsap_pending_diagnostics {
    struct wsap_pending_diagnostics *next;
    struct editor_diagnostics *report;
    uint64_t session_id, revision;
} wsap_pending_diagnostics;

static void discard_pending_diagnostics(wsap_tab *tab, uint64_t session)
{
    wsap_pending_diagnostics **link = &tab->pending_diagnostics;
    while (*link) {
        wsap_pending_diagnostics *pending = *link;
        if (session && pending->session_id != session) {
            link = &pending->next;
            continue;
        }
        *link = pending->next;
        editor_diagnostics_destroy(pending->report);
        free(pending);
    }
}

/* Discards what the servers reported for the text before an edit. The inlay
 * hints move with the text and stay until the next answer. Their request keeps
 * its session, so that they go away with the server. */
static void expire_lsp_doc_features(wsap_tab *tab)
{
    tab->inlay_request.id = 0;
    tab->fold_request = (wsap_lsp_doc_request){0};
    tab->edit_request = (wsap_lsp_doc_request){0};
    if (!tab->editor) return;
    if (tab->editor->fold_candidate_count) {
        wsap_editor_view_set_fold_candidates(tab->editor, NULL, 0);
    }
    wsap_editor_view_clear_doc_highlights(tab->editor);
}

static void clear_lsp_doc_features(wsap_tab *tab)
{
    tab->lsp_features_due_ms = 0;
    expire_lsp_doc_features(tab);
    tab->inlay_request = (wsap_lsp_doc_request){0};
    if (tab->editor) wsap_inlay_hints_clear(&tab->editor->inlay_hints);
}

static wsap_tab *new_tab(wsap_ide *ide)
{
    wsap_tab *tab = calloc(1, sizeof(*tab));
    if (tab) tab->id = ++ide->next_tab_id;
    return tab;
}

static void tab_destroy(wsap_tab *tab)
{
    if (!tab) return;
    free(tab->outline);
    free(tab->diagnostic_alias);
    discard_pending_diagnostics(tab, 0);
    wsap_blame_job_release(tab->blame_cache);
    if (tab->diff_view) {
        wsap_diff_view_destroy(tab->diff_view);
        tab->editor = NULL;
    }
    free(tab->diff.root);
    free(tab->diff.path);
    if (tab->editor) {
        wui_tk_widget_destroy(&tab->editor->widget);
        tab->editor->retired.release = release_editor;
        wui_tk_widget_storage_retire(&tab->editor->retired);
    }
    if (tab->term_view) {
        wsap_terminal_view_destroy(tab->term_view);
        free(tab->term_view);
    }
    if (tab->term) {
        wsap_term_destroy(tab->term);
    }
    if (tab->md_view) {
        wsap_md_view_destroy(tab->md_view);
        free(tab->md_view);
    }
    if (tab->img_view) {
        wsap_img_view_destroy(tab->img_view);
        free(tab->img_view);
    }
    if (tab->table_view) {
        wsap_table_view_destroy(tab->table_view);
        free(tab->table_view);
    }
    if (tab->nb_view) {
        wsap_notebook_view_destroy(tab->nb_view);
        free(tab->nb_view);
    }
    if (tab->graph_view) {
        wsap_git_graph_view_destroy(tab->graph_view);
        free(tab->graph_view);
    }
    if (tab->custom_root) {
        wui_tk_widget_destroy(tab->custom_root);
    }
    free(tab->title);
    free(tab->path);
    free(tab->untitled_root);
    free(tab);
}

static void clear_pane_controls(wsap_pane *pane)
{
    if (pane->tabbar) wui_tk_widget_destroy(pane->tabbar);
    wsap_buffer_search_dispose(pane);
}

static void pane_destroy(wsap_pane *p)
{
    if (!p) return;
    for (size_t i = 0u; i < p->tab_count; i++) {
        tab_destroy(p->tabs[i]);
    }
    clear_pane_controls(p);
    free(p->tabs);
    free(p);
}

static void pane_node_destroy(wsap_pane_node *node)
{
    if (!node) return;
    pane_node_destroy(node->first);
    pane_node_destroy(node->second);
    pane_destroy(node->pane);
    free(node);
}

static void rebuild_panes(wsap_ide *ide, bool activate);

static bool ide_dnd_hit_test(void *ud, wui_tk_vec2i pos,
                             const wsap_dnd_payload *payload,
                             wsap_dnd_target *out_target);
static void ide_dnd_on_drop(void *ud,
                            const wsap_dnd_payload *payload,
                            const wsap_dnd_target *target);

static bool pane_reserve(wsap_pane *p, size_t extra)
{
    if (!p || extra > SIZE_MAX / sizeof(*p->tabs) - p->tab_count) return false;
    size_t needed = p->tab_count + extra;
    if (needed <= p->tab_cap) return true;
    size_t ncap = p->tab_cap ? p->tab_cap * 2u : 8u;
    if (ncap < needed || ncap > SIZE_MAX / sizeof(*p->tabs)) ncap = needed;
    wsap_tab **nt = realloc(p->tabs, ncap * sizeof(*nt));
    if (!nt) return false;
    p->tabs = nt;
    p->tab_cap = ncap;
    return true;
}

static bool pane_insert_tab(wsap_pane *p, wsap_tab *tab, size_t insert_idx)
{
    if (!p || !tab || !pane_reserve(p, 1)) return false;
    if (insert_idx > p->tab_count) insert_idx = p->tab_count;
    if (insert_idx < p->tab_count) {
        memmove(&p->tabs[insert_idx + 1u], &p->tabs[insert_idx],
                (p->tab_count - insert_idx) * sizeof(*p->tabs));
    }
    p->tabs[insert_idx] = tab;
    p->tab_count++;
    p->active_index = insert_idx;
    p->tab_strip.reveal = true;
    return true;
}

static bool pane_add_tab(wsap_pane *p, wsap_tab *tab)
{
    if (!p || !tab) return false;
    return pane_insert_tab(p, tab, p->tab_count);
}

static wsap_tab *pane_remove_tab_ptr(wsap_pane *p, size_t idx)
{
    if (!p || idx >= p->tab_count) return NULL;
    wsap_tab *tab = p->tabs[idx];
    if (idx == p->active_index) p->tab_strip.reveal = true;
    wsap_buffer_search_forget(p, tab->editor);
    if (idx + 1u < p->tab_count) {
        memmove(&p->tabs[idx], &p->tabs[idx + 1u],
                (p->tab_count - idx - 1u) * sizeof(*p->tabs));
    }
    p->tabs[--p->tab_count] = NULL;
    if (p->tab_count == 0u) {
        /* The tab strip and search controls go away with the last tab. */
        clear_pane_controls(p);
        *p = (wsap_pane){ .tabs = p->tabs, .tab_cap = p->tab_cap };
    } else if (p->active_index >= p->tab_count) {
        p->active_index = p->tab_count - 1u;
    } else if (idx < p->active_index) {
        p->active_index--;
    }
    return tab;
}

static wui_tk_widget *tab_widget(wsap_tab *tab)
{
    if (!tab) return NULL;
    if (tab->diff_view) return wsap_diff_view_widget(tab->diff_view);
    if (tab->editor) return &tab->editor->widget;
    if (tab->term_view) return &tab->term_view->widget;
    if (tab->md_view) return &tab->md_view->widget;
    if (tab->img_view) return &tab->img_view->widget;
    if (tab->table_view) return &tab->table_view->widget;
    if (tab->nb_view) return &tab->nb_view->widget;
    if (tab->graph_view) return &tab->graph_view->widget;
    return tab->custom_root;
}

static void detach_tab_widget(wsap_tab *tab)
{
    wui_tk_widget *w = tab_widget(tab);
    if (w && w->parent) wui_tk_widget_remove_child(w->parent, w);
}

wsap_pane_node *wsap_pane_first_leaf(wsap_pane_node *node)
{
    while (node && !node->pane) node = node->first;
    return node;
}

wsap_pane_node *wsap_pane_next_leaf(wsap_pane_node *node)
{
    if (!node) return NULL;
    while (node->parent && node == node->parent->second) node = node->parent;
    return node->parent ? wsap_pane_first_leaf(node->parent->second) : NULL;
}

/* A split is meaningful only if both sides have tabs. Prune bottom-up so
 * restored sessions with whole subtrees of missing files collapse in one pass. */
static wsap_pane_node *prune_empty_splits(wsap_ide *ide, wsap_pane_node *node)
{
    if (!node || node->pane) return node;
    node->first = prune_empty_splits(ide, node->first);
    node->second = prune_empty_splits(ide, node->second);
    wsap_pane_node *empty;
    if (node->first->pane && !node->first->pane->tab_count) {
        empty = node->first;
    } else if (node->second->pane && !node->second->pane->tab_count) {
        empty = node->second;
    } else {
        return node;
    }

    wsap_pane_node *keep = empty == node->first ? node->second : node->first;
    keep->parent = node->parent;
    if (ide->active_pane == empty->pane) ide->active_pane = wsap_pane_first_leaf(keep)->pane;
    pane_node_destroy(empty);
    free(node);
    return keep;
}

static void detach_pane_widgets(wsap_pane_node *root)
{
    /* Layout wrappers own their children, but tabs must outlive the wrappers. */
    for (wsap_pane_node *n = wsap_pane_first_leaf(root); n; n = wsap_pane_next_leaf(n)) {
        wui_tk_widget *bars[] = { n->pane->tabbar, n->pane->search_bar };
        for (size_t i = 0; i < 2; ++i) {
            if (bars[i] && bars[i]->parent) wui_tk_widget_remove_child(bars[i]->parent, bars[i]);
        }
        for (size_t i = 0; i < n->pane->tab_count; i++) {
            wsap_tab *tab = n->pane->tabs[i];
            tab->close_button = NULL;
            detach_tab_widget(tab);
        }
    }
}

static void lsp_pool_sync_mirrors(wsap_ide *ide)
{
    if (!ide) return;
    if (ide->lsp_pool_active < WSAP_LSP_POOL_MAX) {
        wsap_lsp_pool_slot *s = &ide->lsp_pool[ide->lsp_pool_active];
        if (s->primary || s->aux) {
            ide->lsp = s->primary;
            ide->lsp_lang = s->lang;
            ide->lsp_name = s->name;
            ide->lsp_root = s->root;
            ide->lsp_initialized = s->initialized;
            ide->lsp_no_inlay = s->no_inlay;
            ide->lsp_no_folding = s->no_folding;
            ide->lsp_aux = s->aux;
            ide->lsp_aux_lang = s->aux ? s->lang : NULL;
            ide->lsp_aux_name = s->aux_name;
            ide->lsp_aux_initialized = s->aux_initialized;
            ide->lsp_aux_no_inlay = s->aux_no_inlay;
            ide->lsp_aux_no_folding = s->aux_no_folding;
            return;
        }
    }
    ide->lsp = NULL;
    ide->lsp_lang = NULL;
    ide->lsp_name = NULL;
    ide->lsp_root = NULL;
    ide->lsp_initialized = false;
    ide->lsp_no_inlay = false;
    ide->lsp_no_folding = false;
    ide->lsp_aux = NULL;
    ide->lsp_aux_lang = NULL;
    ide->lsp_aux_name = NULL;
    ide->lsp_aux_initialized = false;
    ide->lsp_aux_no_inlay = false;
    ide->lsp_aux_no_folding = false;
}

static void disconnect_lsp_client(wsap_ide *ide, wsap_lsp_pool_slot *slot, bool aux)
{
    wsap_lsp_client *client = aux ? slot->aux : slot->primary;
    if (!client) return;
    uint64_t session = wsap_lsp_client_session_id(client);
    bool initialized = aux ? slot->aux_initialized : slot->initialized;
    /* A pending save must resume after teardown. Writing settings during
     * teardown could reenter the same server pool. */
    if (ide->fmt_save_session_id == session) {
        ide->fmt_save_session_id = 0;
        ide->fmt_save_deadline_ms = 0;
    }
    if (aux) {
        slot->aux = NULL;
        slot->aux_initialized = false;
    } else {
        slot->primary = NULL;
        slot->initialized = false;
    }
    lsp_pool_sync_mirrors(ide);
    if (ide->lsp_pool_active < WSAP_LSP_POOL_MAX && slot == &ide->lsp_pool[ide->lsp_pool_active])
        wsap_panels_outline_changed(ide);
    if (ide->hover_request.session_id == session) {
        ide->hover_req_ev = NULL;
        ide->hover_request = (wsap_lsp_doc_request){0};
    }
    bool reports_changed = wsap_problems_finish(&ide->problems, session, 0, false);
    for (wsap_pane_node *leaf = wsap_pane_first_leaf(ide->pane_root); leaf; leaf = wsap_pane_next_leaf(leaf)) {
        for (size_t i = 0; i < leaf->pane->tab_count; i++) {
            wsap_tab *tab = leaf->pane->tabs[i];
            wsap_editor_view *ev = tab->editor;
            if (!ev) continue;
            discard_pending_diagnostics(tab, session);
            size_t previous = editor_diagnostics_count(ev->diagnostics);
            if (previous && editor_diagnostics_replace_provider(ev->diagnostics, session, NULL) &&
                editor_diagnostics_count(ev->diagnostics) != previous) {
                reports_changed = true;
                wui_tk_widget_invalidate_flags(&ev->widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
            }
            if (tab->edit_request.session_id == session) tab->edit_request = (wsap_lsp_doc_request){0};
            if (tab->inlay_request.session_id == session) {
                tab->inlay_request = (wsap_lsp_doc_request){0};
                wsap_inlay_hints_clear(&ev->inlay_hints);
                wui_tk_widget_invalidate_flags(&ev->widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
            }
            if (tab->fold_request.session_id == session) {
                tab->fold_request = (wsap_lsp_doc_request){0};
                wsap_editor_view_set_fold_candidates(ev, NULL, 0);
            }
            if (ev->doc_highlight_client_id == session) wsap_editor_view_clear_doc_highlights(ev);
        }
    }
    /* Shutdown flushes the request. Polling would dispatch stale replies. */
    if (initialized && wsap_lsp_is_alive(client))
        (void)wsap_lsp_shutdown(client, NULL, NULL);
    wsap_lsp_destroy(client);
    if (reports_changed && ide->settings.lsp_enabled) wsap_ide_refresh_diagnostics(ide);
}

static const char *lsp_failure(const wsap_ide *ide, const char *name)
{
    for (size_t i = 0; i < ide->lsp_failure_count; ++i)
        if (!strcmp(ide->lsp_failures[i].name, name)) return ide->lsp_failures[i].message;
    return NULL;
}

/* Remembers why a server does not run. NULL forgets it. */
static void set_lsp_failure(wsap_ide *ide, const char *name, const char *message)
{
    for (size_t i = 0; i < ide->lsp_failure_count; ++i) {
        struct wsap_lsp_failure *failure = &ide->lsp_failures[i];
        if (strcmp(failure->name, name)) continue;
        free(failure->name);
        free(failure->message);
        *failure = ide->lsp_failures[--ide->lsp_failure_count];
        break;
    }
    if (!message) return;
    struct wsap_lsp_failure *next = realloc(ide->lsp_failures, (ide->lsp_failure_count + 1) * sizeof(*next));
    if (!next) return;
    ide->lsp_failures = next;
    struct wsap_lsp_failure added = { strdup(name), strdup(message) };
    if (added.name && added.message) {
        next[ide->lsp_failure_count++] = added;
    } else {
        free(added.name);
        free(added.message);
    }
}

static void clear_lsp_failures(wsap_ide *ide)
{
    for (size_t i = 0; i < ide->lsp_failure_count; ++i) {
        free(ide->lsp_failures[i].name);
        free(ide->lsp_failures[i].message);
    }
    free(ide->lsp_failures);
    ide->lsp_failures = NULL;
    ide->lsp_failure_count = 0;
}

static void lsp_status_changed(wsap_ide *ide)
{
    wsap_panels_refresh_settings(ide);
    wsap_ide_update_statusbar(ide);
}

static void lsp_pool_stop_slot(wsap_ide *ide, size_t idx)
{
    if (!ide || idx >= WSAP_LSP_POOL_MAX) return;
    wsap_lsp_pool_slot *s = &ide->lsp_pool[idx];
    disconnect_lsp_client(ide, s, false);
    disconnect_lsp_client(ide, s, true);
    free(s->lang);
    free(s->name);
    free(s->root);
    free(s->python_venv);
    free(s->aux_name);
    memset(s, 0, sizeof(*s));
    if (idx == ide->lsp_pool_active) {
        ide->lsp_pool_active = WSAP_LSP_POOL_MAX;
        lsp_pool_sync_mirrors(ide);
    }
}

static void lsp_pool_stop_all(wsap_ide *ide)
{
    if (!ide) return;
    for (size_t i = 0u; i < WSAP_LSP_POOL_MAX; i++) {
        if (ide->lsp_pool[i].primary || ide->lsp_pool[i].aux || ide->lsp_pool[i].lang) {
            lsp_pool_stop_slot(ide, i);
        }
    }
    ide->lsp_pool_active = WSAP_LSP_POOL_MAX;
    lsp_pool_sync_mirrors(ide);
}

static const char *language_server_root(const wsap_ide *ide, const char *path)
{
    const char *root = wsap_project_root_for_path(ide->project, path);
    return root ? root : wsap_project_root_path(ide->project, 0);
}

static wsap_lsp_pool_slot *lsp_slot_for_file(wsap_ide *ide, const char *lang, const char *path)
{
    if (!ide || !lang || !lang[0]) return NULL;
    const char *root = language_server_root(ide, path);
    wsap_lsp_pool_slot *match = NULL;
    for (size_t i = 0; i < WSAP_LSP_POOL_MAX; ++i) {
        wsap_lsp_pool_slot *slot = &ide->lsp_pool[i];
        if (!slot->lang || strcmp(slot->lang, lang) || (!slot->primary && !slot->aux)) continue;
        if (root && (!slot->root || strcmp(slot->root, root))) continue;
        if (i == ide->lsp_pool_active) return slot;
        if (!match || slot->last_used_seq > match->last_used_seq) match = slot;
    }
    return match;
}

static const char *lsp_lang_id(enum wsap_lang lang)
{
    switch (lang) {
    case WSAP_LANG_C: return "c";
    case WSAP_LANG_CPP: return "cpp";
    case WSAP_LANG_RUST: return "rust";
    case WSAP_LANG_PYTHON: return "python";
    case WSAP_LANG_GO: return "go";
    case WSAP_LANG_LUA: return "lua";
    case WSAP_LANG_JS: return "javascript";
    case WSAP_LANG_TS: return "typescript";
    case WSAP_LANG_ZIG: return "zig";
    default: return NULL;
    }
}

void wsap_ui_clear_children(wui_tk_widget *parent)
{
    while (parent && parent->first_child) {
        wui_tk_widget_destroy(parent->first_child);
    }
}

static void dap_on_evaluate_cb(const char *expr, const char *result,
                               bool failed, void *ud);

static void editor_breakpoints_changed(void *ud, wsap_editor_view *view, uint32_t line)
{
    (void)line;
    wsap_ide *ide = ud;
    if (view->doc) wsap_dap_set_breakpoints(ide->dap, editor_document_path(view->doc),
                                            &view->breakpoints);
}

static void configure_breakpoints(void *ud)
{
    wsap_ide *ide = ud;
    for (wsap_pane_node *leaf = wsap_pane_first_leaf(ide->pane_root); leaf; leaf = wsap_pane_next_leaf(leaf)) {
        for (size_t i = 0; i < leaf->pane->tab_count; ++i) {
            wsap_editor_view *view = leaf->pane->tabs[i]->editor;
            if (view && view->breakpoints.count) editor_breakpoints_changed(ide, view, 0);
        }
    }
}

static void reset_debug_location(wsap_ide *ide)
{
    if (ide->dap_source_tab_id) {
        wsap_tab *tab = wsap_ide_tab_by_id(ide, ide->dap_source_tab_id, NULL, NULL);
        if (tab && tab->editor) {
            tab->editor->debug_line = 0;
            wui_tk_widget_invalidate_flags(&tab->editor->widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
        }
        ide->dap_source_tab_id = 0;
    }
    ide->dap_hover_pending = false;
    ide->dap_hover_ev = NULL;
    ide->var_selected = 0;
}

static void debug_state_changed(wsap_dap_state state, void *ud)
{
    wsap_ide *ide = ud;
    reset_debug_location(ide);
    if (state == WSAP_DAP_EXITED && wsap_dap_exit_code(ide->dap) == -1) {
        size_t n = wsap_dap_console_count(ide->dap);
        if (n) wsap_ide_show_toast(ide, wsap_dap_console_get(ide->dap, n - 1), NULL);
    }
}

static void debug_frame_selected(const wsap_dap_frame *frame, void *ud)
{
    wsap_ide *ide = ud;
    reset_debug_location(ide);
    wsap_panels_debug_reset_frame(ide);
    struct stat st;
    if (!frame->source_path || stat(frame->source_path, &st) || !S_ISREG(st.st_mode)) return;
    wsap_tab *tab = wsap_ide_open_file(ide, frame->source_path, frame->line, frame->column);
    if (!tab || !tab->editor) return;
    ide->dap_source_tab_id = tab->id;
    tab->editor->debug_line = frame->line;
    wui_tk_widget_invalidate_flags(&tab->editor->widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
}

static const wsap_dock_slot default_dock[WSAP_PANEL_COUNT] = {
    [WSAP_PANEL_FILES] = WSAP_DOCK_LEFT,
    [WSAP_PANEL_SEARCH] = WSAP_DOCK_LEFT,
    [WSAP_PANEL_GIT] = WSAP_DOCK_LEFT,
    [WSAP_PANEL_OUTLINE] = WSAP_DOCK_LEFT,
    [WSAP_PANEL_ROOTS] = WSAP_DOCK_LEFT,
    [WSAP_PANEL_PROBLEMS] = WSAP_DOCK_BOTTOM,
    [WSAP_PANEL_TERMINAL] = WSAP_DOCK_BOTTOM,
    [WSAP_PANEL_DEBUG] = WSAP_DOCK_BOTTOM,
    [WSAP_PANEL_TESTS] = WSAP_DOCK_BOTTOM,
    [WSAP_PANEL_PYTHON] = WSAP_DOCK_BOTTOM,
    [WSAP_PANEL_CONSOLE] = WSAP_DOCK_BOTTOM,
    [WSAP_PANEL_DIAGNOSTICS] = WSAP_DOCK_RIGHT,
    [WSAP_PANEL_CALL_HIERARCHY] = WSAP_DOCK_RIGHT,
};

static bool select_configured_left_panel(wsap_ide *ide)
{
    const char *name = ide->settings.left_dock_panel;
    if (!name) return false;
    if (!strcasecmp(name, "project")) name = "Files";
    if (!strcasecmp(name, "workspaces")) name = "Roots";
    for (size_t i = 0; i < ide->dock_panel_count[WSAP_DOCK_LEFT]; ++i) {
        wsap_dock_panel_id panel = ide->dock_panels[WSAP_DOCK_LEFT][i];
        if (strcasecmp(name, wsap_dock_panel_title(panel))) continue;
        if (ide->dock_active_panel[WSAP_DOCK_LEFT] == panel) break;
        ide->dock_active_panel[WSAP_DOCK_LEFT] = panel;
        return true;
    }
    return false;
}

static void init_dock_layout(wsap_ide *ide)
{
    memset(ide->dock_panel_count, 0, sizeof(ide->dock_panel_count));
    for (int id = 0; id < WSAP_PANEL_COUNT; ++id) {
        int d = default_dock[id];
        ide->dock_panels[d][ide->dock_panel_count[d]++] = (wsap_dock_panel_id)id;
    }
    ide->top_dock_open = false;
    ide->top_dock_height = WSAP_BOTTOM_DOCK_DEFAULT_HEIGHT;
    ide->dock_active_panel[WSAP_DOCK_LEFT] = WSAP_PANEL_FILES;
    ide->dock_active_panel[WSAP_DOCK_RIGHT] = WSAP_PANEL_DIAGNOSTICS;
    ide->dock_active_panel[WSAP_DOCK_BOTTOM] = WSAP_PANEL_TERMINAL;
    ide->active_dock = WSAP_DOCK_LEFT;
    ide->focused_dock = -1;
}

static void project_path_moved(void *user, const char *src, const char *dst,
                               bool directory, bool roots_changed);

static wsap_keymap *load_keymap(const char *path)
{
    wsap_keymap *map = wsap_keymap_create();
    if (!map) return NULL;
    char error[256];
    bool ok = wsap_keymap_load_defaults(map, error, sizeof(error));
    if (ok && path) {
        size_t errors = wsap_keymap_parse_errors(map);
        size_t unknown = wsap_keymap_unknown_count(map);
        size_t excluded = wsap_keymap_skipped_excluded_count(map);
        ok = wsap_keymap_load_file(map, path, true, error, sizeof(error)) &&
             wsap_keymap_parse_errors(map) == errors &&
             wsap_keymap_unknown_count(map) == unknown &&
             wsap_keymap_skipped_excluded_count(map) == excluded;
    }
    if (ok) return map;
    wsap_keymap_destroy(map);
    return NULL;
}

static void stop_desktop_watch(wsap_ide *ide)
{
    if (ide->desktop_watch) {
        wui_tk_fs_watch_remove(ide->desktop_watch);
        ide->desktop_watch = NULL;
    }
}

static void refresh_theme(wsap_ide *ide, bool reload_icons);

#ifdef __linux__
static bool read_desktop_colors(wsap_ide *ide)
{
    wui_tk_desktop_theme desktop;
    wui_tk_status status = wui_tk_desktop_theme_load(&desktop);
    if (status == WUI_TK_OK) {
        wsap_theme_from_desktop(&desktop, &ide->desktop_theme);
    } else if (status == WUI_TK_ERR_NOT_FOUND || ide->theme != &ide->desktop_theme) {
        ide->desktop_theme = *wsap_theme_find("One Dark");
        ide->desktop_theme.name = WSAP_DESKTOP_THEME;
    } else {
        return false;
    }
    return true;
}

static void desktop_changed(void *context, const char *path, unsigned events)
{
    (void)path;
    (void)events;
    wsap_ide *ide = context;
    if (ide->theme == &ide->desktop_theme && read_desktop_colors(ide))
        refresh_theme(ide, ide->settings.dark_mode != ide->theme->dark);
}
#endif

static const wsap_theme *resolve_theme(wsap_ide *ide, const char *name)
{
#ifdef __linux__
    if (name && !strcasecmp(name, WSAP_DESKTOP_THEME)) {
        if (ide->loop && !ide->desktop_watch) {
            ide->desktop_watch = wui_tk_yasl_watch_desktop_theme(ide->loop, desktop_changed, ide);
        }
        read_desktop_colors(ide);
        return &ide->desktop_theme;
    }
#endif
    stop_desktop_watch(ide);
    return wsap_theme_resolve(ide->installed_themes, name);
}

bool wsap_ide_init(wsap_ide *ide, bool headless)
{
    if (!ide) return false;
    memset(ide, 0, sizeof(*ide));
    ide->headless = headless;
    ide->session_disabled = wsap_ide_session_env_disabled();
    ide->term_wake_rd = -1;
    ide->term_wake_wr = -1;
    if (!wsap_panels_init(ide)) return false;
    wsap_git_init();
    wsap_settings_init_defaults(&ide->settings);
    ide->settings_file.path = wsap_settings_config_path();
    if (editor_file_state_get(ide->settings_file.path, &ide->settings_file.disk))
        ide->settings_file.invalid = !wsap_settings_load_file(&ide->settings, ide->settings_file.path);
    ide->show_fps = ide->settings.show_fps_overlay;
    ide->installed_themes = wsap_theme_library_load();
    ide->theme = resolve_theme(ide, ide->settings.theme_name);
    ide->settings.dark_mode = ide->theme->dark;
    ide->keymap_file.path = wsap_settings_keymap_path();
    if (editor_file_state_get(ide->keymap_file.path, &ide->keymap_file.disk)) {
        ide->keymap = load_keymap(ide->keymap_file.path);
        ide->keymap_file.invalid = !ide->keymap;
    }
    if (!ide->keymap) ide->keymap = load_keymap(NULL);
    ide->vim_register = calloc(1u, sizeof(*ide->vim_register));
    ide->project = wsap_project_create();
    wsap_project_set_move_callback(ide->project, project_path_moved, ide);
    wsap_project_track_selection(ide->project, &ide->project_selected);
    ide->watcher = wsap_watcher_create();
    ide->icon_cache = wsap_icon_cache_create();
    if (ide->settings.icon_pack && ide->settings.icon_pack[0]) {
        ide->icon_pack = wsap_icon_pack_load(ide->settings.icon_pack, ide->settings.dark_mode);
        if (ide->icon_pack && ide->icon_cache) {
            wsap_icon_cache_set_pack(ide->icon_cache, ide->icon_pack);
        }
    }
    wsap_search_history_init(&ide->search_history);
    wsap_tasks_init(&ide->tasks);
    wsap_toolchains_init(&ide->toolchains);
    wsap_toolchains_detect(&ide->toolchains);
    wsap_dap_callbacks dap_cbs = {
        .on_configure = configure_breakpoints,
        .on_frame = debug_frame_selected,
        .on_state_change = debug_state_changed,
        .on_evaluate = dap_on_evaluate_cb,
        .user_data = ide,
    };
    ide->dap = wsap_dap_create(&dap_cbs);
    wsap_ide_reload_project_configs(ide);

    ide->pane_root = calloc(1u, sizeof(*ide->pane_root));
    if (!ide->pane_root) {
        wsap_ide_destroy(ide);
        return false;
    }
    ide->pane_root->pane = pane_create();
    if (!ide->pane_root->pane) {
        wsap_ide_destroy(ide);
        return false;
    }
    ide->active_pane = ide->pane_root->pane;
    init_dock_layout(ide);
    select_configured_left_panel(ide);
    ide->focus_part = WSAP_FOCUS_EDITOR;
    ide->lsp_pool_active = WSAP_LSP_POOL_MAX;
    for (size_t i = 0u; i < WSAP_LSP_POOL_MAX; i++) {
        ide->lsp_pool_cb_ctx[i][0] = (wsap_lsp_slot_cb_ctx){ ide, i, false };
        ide->lsp_pool_cb_ctx[i][1] = (wsap_lsp_slot_cb_ctx){ ide, i, true };
    }
    ide->dnd = calloc(1u, sizeof(*ide->dnd));
    if (ide->dnd) {
        wsap_dnd_callbacks cbs = {
            .ud = ide,
            .hit_test = ide_dnd_hit_test,
            .on_drop = ide_dnd_on_drop,
        };
        wsap_dnd_init(ide->dnd, &cbs);
        wsap_dnd_set_theme(ide->dnd, ide->theme, ide->fonts);
        wsap_dnd_set_icon_cache(ide->dnd, ide->icon_cache);
    }
    return true;
}

static void fmt_save_clear_pending(wsap_ide *ide);

static void destroy_terminal_side(wsap_ide *ide, wsap_terminal_view **view, struct wsap_term **term)
{
    if (*view) {
        if (ide->ctx_term_view == *view) ide->ctx_term_view = NULL;
        wui_tk_widget *w = &(*view)->widget;
        if (w->parent) wui_tk_widget_remove_child(w->parent, w);
        wsap_terminal_view_destroy(*view);
        free(*view);
        *view = NULL;
    }
    if (*term) {
        wsap_term_destroy(*term);
        *term = NULL;
    }
}

static void destroy_dock_terminal(wsap_ide *ide, wsap_dock_terminal *dt)
{
    destroy_terminal_side(ide, &dt->view, &dt->term);
    destroy_terminal_side(ide, &dt->split_view, &dt->split_term);
}

void wsap_ide_destroy(wsap_ide *ide)
{
    if (!ide) return;
    stop_desktop_watch(ide);
    wsap_recording_join(ide);
    /* Pending callbacks can run while the language servers shut down. */
    fmt_save_clear_pending(ide);
    ide->save_all_active = false;
    wsap_ide_cancel_save_as(ide);
    clear_lsp_failures(ide);
    free(ide->overwrite_path);
    free(ide->pending_close_root);
    ide->settings.lsp_enabled = false;
    lsp_pool_stop_all(ide);
    wsap_pytest_free(ide->tests);
    wsap_python_close_consoles(ide, NULL, false);
    wsap_checker_free(ide->checker);
    wsap_problems_clear(&ide->problems);
    wsap_dispatch_cleanup_ide(ide);
    wsap_panels_cleanup(ide);
    if (ide->dnd) {
        wsap_dnd_destroy(ide->dnd);
        free(ide->dnd);
        ide->dnd = NULL;
    }
    wsap_dock_anim_destroy(ide->dock_anim_host);
    ide->dock_anim_host = NULL;
    if (ide->dev_overlay_host) {
        if (ide->dev_overlay_host->impl.surface) {
            wui_tk_surface_remove_overlay(ide->dev_overlay_host->impl.surface, ide->dev_overlay_host);
        }
        wui_tk_widget_destroy(ide->dev_overlay_host);
        ide->dev_overlay_host = NULL;
    }
    for (size_t i = 0u; i < ide->dock_term_count; i++) {
        destroy_dock_terminal(ide, &ide->dock_terms[i]);
    }
    free(ide->dock_terms);
    ide->dock_terms = NULL;
    ide->dock_term_count = 0u;
    ide->dock_term_cap = 0u;
    ide->dock_term_active = 0u;
    ide->dock_term = NULL;
    ide->dock_term_view = NULL;
    if (ide->panes_host) detach_pane_widgets(ide->pane_root);
    wsap_modals_destroy_overlays(ide);
    for (int i = 0; i < WSAP_PANEL_COUNT; i++) {
        wsap_dock_anim_destroy(ide->floating[i].anim_host);
        if (ide->floating[i].root) wui_tk_widget_destroy(ide->floating[i].root);
    }
    if (ide->ui_root) {
        wui_tk_widget_destroy(ide->ui_root);
        ide->ui_root = NULL;
    }
    pane_node_destroy(ide->pane_root);
    ide->pane_root = NULL;
    ide->active_pane = NULL;
    /* All terminal worker threads were joined above; detach and close wakeup fd now. */
    if (ide->term_wake_watch > 0 && ide->loop) {
        yasl_loop_del_fd(ide->loop, ide->term_wake_watch);
        ide->term_wake_watch = 0;
    }
    if (ide->term_wake_ready) {
        wui_tk_proc_eventfd_close(ide->term_wake_rd, ide->term_wake_wr);
        ide->term_wake_rd = -1;
        ide->term_wake_wr = -1;
        ide->term_wake_ready = false;
    }

    for (size_t i = 0u; i < ide->nav_count; i++) free(ide->nav_hist[i].path);
    free(ide->nav_hist);
    for (size_t i = 0u; i < ide->closed_count; i++) free(ide->closed_tabs[i].path);
    free(ide->closed_tabs);
    free(ide->project_search_dir);
    wsap_search_history_clear(&ide->search_history);
    for (size_t i = 0u; i < ide->picker_count; i++) {
        free(ide->picker_items[i].label);
        free(ide->picker_items[i].detail);
        free(ide->picker_items[i].payload);
    }
    free(ide->picker_items);
    free(ide->python_venv_active);
    if (ide->dap) wsap_dap_destroy(ide->dap);
    wsap_debug_free(ide);
    wsap_blame_job_release(ide->blame_job);
    wsap_history_clear(ide);
    wsap_call_preview_cancel(ide, NULL);
    if (ide->git) wsap_git_close(ide->git);
    free(ide->last_task_cmd);
    wsap_tasks_free(&ide->tasks);
    wsap_toolchains_free(&ide->toolchains);
    wsap_symbol_index_destroy(ide->sym_index);
    ide->sym_index = NULL;
    wsap_watcher_destroy(ide->watcher);
    ide->watcher = NULL;
    wsap_project_destroy(ide->project);
    wsap_vim_register_clear(ide->vim_register);
    free(ide->vim_register);
    wsap_keymap_destroy(ide->keymap);
    wsap_settings_clear(&ide->settings);
    free(ide->settings_file.path);
    free(ide->keymap_file.path);
    wsap_theme_entries_free(ide->installed_themes);
    ide->installed_themes = NULL;
    wsap_icon_install_job *ijob = ide->icon_install_job;
    ide->icon_install_job = NULL;
    if (ijob) wsap_icon_pack_install_destroy(ijob);
    wsap_icon_cache_set_pack(ide->icon_cache, NULL);
    wsap_icon_pack_destroy(ide->icon_pack);
    ide->icon_pack = NULL;
    wsap_icon_cache_destroy(ide->icon_cache);
    ide->icon_cache = NULL;
    if (ide->has_css_sheet) {
        wui_tk_css_sheet_destroy(&ide->css_sheet);
        ide->has_css_sheet = false;
    }
    wsap_git_shutdown();
}

wsap_tab *wsap_pane_active_tab(const wsap_pane *pane)
{
    if (!pane || pane->tab_count == 0u) return NULL;
    return pane->tabs[pane->active_index < pane->tab_count ? pane->active_index : 0u];
}

wsap_tab *wsap_ide_active_tab(const wsap_ide *ide)
{
    return ide ? wsap_pane_active_tab(ide->active_pane) : NULL;
}

static wsap_focus_part tab_focus_part(const wsap_tab *tab)
{
    if (!tab) return WSAP_FOCUS_EDITOR;
    switch (tab->kind) {
    case WSAP_ITEM_TERMINAL: return WSAP_FOCUS_TERMINAL;
    case WSAP_ITEM_MARKDOWN: return WSAP_FOCUS_MARKDOWN;
    case WSAP_ITEM_IMAGE:
    case WSAP_ITEM_SVG: return WSAP_FOCUS_IMAGE;
    case WSAP_ITEM_TABLE: return WSAP_FOCUS_TABLE;
    case WSAP_ITEM_NOTEBOOK: return WSAP_FOCUS_NOTEBOOK;
    case WSAP_ITEM_GIT_GRAPH: return WSAP_FOCUS_GIT_GRAPH;
    case WSAP_ITEM_SETTINGS: return WSAP_FOCUS_SETTINGS;
    case WSAP_ITEM_KEYMAP: return WSAP_FOCUS_KEYMAP;
    case WSAP_ITEM_DIAGNOSTICS: return WSAP_FOCUS_DIAGNOSTICS;
    case WSAP_ITEM_SEARCH_RESULTS: return WSAP_FOCUS_SEARCH_RESULTS;
    default: return WSAP_FOCUS_EDITOR;
    }
}

void wsap_ide_focus_active_content(wsap_ide *ide)
{
    if (!ide) return;
    wsap_tab *tab = wsap_ide_active_tab(ide);
    if (ide->focused_dock >= 0 || ide->focus_part != tab_focus_part(tab)) wsap_ide_cancel_chord(ide);
    ide->focused_dock = -1;
    ide->focus_part = tab_focus_part(tab);
    wui_tk_widget *target = !tab ? ide->panes_host : tab->diff_view ? &tab->editor->widget : tab_widget(tab);
    if (tab && tab->kind == WSAP_ITEM_SEARCH_RESULTS) target = target->last_child;
    wui_tk_widget_focus(target);
}

wsap_editor_view *wsap_ide_active_editor(const wsap_ide *ide)
{
    wsap_tab *t = wsap_ide_active_tab(ide);
    return (t && (t->kind == WSAP_ITEM_EDITOR || t->kind == WSAP_ITEM_DIFF)) ? t->editor : NULL;
}

const struct editor_document *wsap_ide_find_open_document(const wsap_ide *ide, const char *path)
{
    wsap_tab *tab = wsap_ide_find_editor_tab(ide, path, NULL);
    return tab ? tab->editor->doc : NULL;
}

struct wsap_term *wsap_ide_active_term(const wsap_ide *ide)
{
    wsap_terminal_view *view = wsap_ide_active_term_view(ide);
    return view ? view->term : NULL;
}

wsap_terminal_view *wsap_ide_active_term_view(const wsap_ide *ide)
{
    if (ide && wsap_dock_is_open(ide, ide->focused_dock) &&
        ide->dock_active_panel[ide->focused_dock] == WSAP_PANEL_TERMINAL) {
        return ide->dock_term_view;
    }
    wsap_tab *t = wsap_ide_active_tab(ide);
    if (t && t->kind == WSAP_ITEM_TERMINAL && t->term_view) return t->term_view;
    return ide ? ide->dock_term_view : NULL;
}

void wsap_ide_show_toast(wsap_ide *ide, const char *msg, const char *action_name)
{
    if (!ide) return;
    ide->blame_status_line = 0;
    snprintf(ide->toast_text, sizeof(ide->toast_text), "%s", msg ? msg : "");
    snprintf(ide->toast_action_name, sizeof(ide->toast_action_name), "%s",
             action_name ? action_name : "");
    snprintf(ide->last_status_msg, sizeof(ide->last_status_msg), "%s", msg ? msg : "");
    ide->toast_until_ms = !ide->toast_text[0] ? 0u :
        ide->window ? wui_tk_yasl_window_frame_time_ms(ide->window) + 4000u : 1u;
    if (ide->toast_overlay) {
        wsap_modals_refresh_toast(ide);
    }
    wsap_ide_update_statusbar(ide);
}

static void sync_active_dock_term(wsap_ide *ide)
{
    if (!ide) return;
    if (!ide->dock_terms || ide->dock_term_count == 0u) {
        ide->dock_term_active = 0u;
        ide->dock_term = NULL;
        ide->dock_term_view = NULL;
        return;
    }
    if (ide->dock_term_active >= ide->dock_term_count) {
        ide->dock_term_active = ide->dock_term_count - 1u;
    }
    wsap_dock_terminal *dt = &ide->dock_terms[ide->dock_term_active];
    bool split = dt->split_term && dt->split_view;
    bool second = split && dt->active_side == 1;
    dt->active_side = second;
    ide->dock_term = second ? dt->split_term : dt->term;
    ide->dock_term_view = second ? dt->split_view : dt->view;
    if (split) {
        wsap_terminal_view_set_active(dt->view, !second);
        wsap_terminal_view_set_active(dt->split_view, second);
    } else {
        wsap_terminal_view_clear_split(dt->view);
    }
}

static wui_tk_widget *dock_widget_for(const wsap_ide *ide, int dock)
{
    if (!ide) return NULL;
    switch (dock) {
    case WSAP_DOCK_LEFT: return ide->dock_left;
    case WSAP_DOCK_RIGHT: return ide->dock_right;
    case WSAP_DOCK_BOTTOM: return ide->dock_bottom;
    case WSAP_DOCK_TOP: return ide->dock_top;
    default: return wsap_is_float(dock) ? ide->floating[dock - WSAP_DOCK_COUNT].root : NULL;
    }
}

wui_tk_widget *wsap_dock_body_for(const wsap_ide *ide, int dock)
{
    if (!ide) return NULL;
    switch (dock) {
    case WSAP_DOCK_LEFT: return ide->dock_left_body;
    case WSAP_DOCK_RIGHT: return ide->dock_right_body;
    case WSAP_DOCK_BOTTOM: return ide->dock_bottom_body;
    case WSAP_DOCK_TOP: return ide->dock_top_body;
    default: return wsap_is_float(dock) ? ide->floating[dock - WSAP_DOCK_COUNT].body : NULL;
    }
}

static bool *dock_open_flag(wsap_ide *ide, int dock)
{
    if (!ide) return NULL;
    switch (dock) {
    case WSAP_DOCK_LEFT: return &ide->settings.left_dock_open;
    case WSAP_DOCK_RIGHT: return &ide->settings.right_dock_open;
    case WSAP_DOCK_BOTTOM: return &ide->settings.bottom_dock_open;
    case WSAP_DOCK_TOP: return &ide->top_dock_open;
    default: return NULL;
    }
}

bool wsap_dock_is_open(const wsap_ide *ide, int dock)
{
    if (!ide) return false;
    if (wsap_is_float(dock)) return ide->dock_panel_count[dock] > 0u;
    if (ide->zoomed) return false;
    switch (dock) {
    case WSAP_DOCK_LEFT: return ide->settings.left_dock_open;
    case WSAP_DOCK_RIGHT: return ide->settings.right_dock_open;
    case WSAP_DOCK_BOTTOM: return ide->settings.bottom_dock_open;
    case WSAP_DOCK_TOP: return ide->top_dock_open;
    default: return false;
    }
}

const char *wsap_dock_panel_title(wsap_dock_panel_id panel_id)
{
    switch (panel_id) {
    case WSAP_PANEL_FILES: return "Files";
    case WSAP_PANEL_SEARCH: return "Search";
    case WSAP_PANEL_GIT: return "Git";
    case WSAP_PANEL_OUTLINE: return "Outline";
    case WSAP_PANEL_ROOTS: return "Roots";
    case WSAP_PANEL_PROBLEMS: return "Problems";
    case WSAP_PANEL_TERMINAL: return "Terminal";
    case WSAP_PANEL_DEBUG: return "Debug";
    case WSAP_PANEL_TESTS: return "Tests";
    case WSAP_PANEL_PYTHON: return "Python";
    case WSAP_PANEL_CONSOLE: return "Console";
    case WSAP_PANEL_DIAGNOSTICS: return "Diagnostics";
    case WSAP_PANEL_CALL_HIERARCHY: return "Call Hierarchy";
    default: return "Panel";
    }
}

static bool find_dock_panel(const wsap_ide *ide, wsap_dock_panel_id panel_id,
                            int *out_dock, size_t *out_idx)
{
    if (!ide) return false;
    for (int d = 0; d < WSAP_DOCK_CAP; d++) {
        for (size_t i = 0u; i < ide->dock_panel_count[d]; i++) {
            if (ide->dock_panels[d][i] == panel_id) {
                if (out_dock) *out_dock = d;
                if (out_idx) *out_idx = i;
                return true;
            }
        }
    }
    return false;
}

int wsap_ide_dock_of_panel(const wsap_ide *ide, wsap_dock_panel_id panel_id)
{
    int dock;
    return find_dock_panel(ide, panel_id, &dock, NULL) ? dock : -1;
}

static void settle_dock(wsap_ide *ide, int slot)
{
    bool open = wsap_dock_is_open(ide, slot);
    wui_tk_widget *dock = dock_widget_for(ide, slot);
    if (dock && ide->dock_anim_active[slot])
        wui_tk_widget_invalidate_flags(dock->parent, WUI_TK_WIDGET_INVALIDATE_LAYOUT);
    ide->dock_open_target[slot] = open;
    ide->dock_anim_progress[slot] = open ? 1.0f : 0.0f;
    ide->dock_anim_active[slot] = false;
    wui_tk_scalar_anim_retarget(&ide->dock_anim[slot], ide->dock_anim_progress[slot],
                                0u, 0u, WUI_TK_EASING_OUT_EXPO);
    wui_tk_widget_set_pointer_transparent(dock, false);
    wui_tk_widget_set_hidden(dock, !open);
}

uint64_t wsap_ide_tick_dock_anims(wsap_ide *ide, uint64_t now_ms)
{
    if (!ide) return 0u;
    uint32_t t = (uint32_t)now_ms;
    bool any_active = false, relayout = false;
    for (int d = 0; d < WSAP_DOCK_COUNT; d++) {
        if (!ide->dock_anim_inited) {
            settle_dock(ide, d);
            continue;
        }
        bool want = wsap_dock_is_open(ide, d);
        bool retarget = want != ide->dock_open_target[d];
        if (retarget) {
            ide->dock_open_target[d] = want;
            wui_tk_scalar_anim_retarget(&ide->dock_anim[d], want ? 1.0f : 0.0f,
                                        t, want ? 200u : 160u, WUI_TK_EASING_OUT_EXPO);
        } else if (!ide->dock_anim_active[d]) {
            continue;
        }
        float p = wui_tk_scalar_anim_sample(&ide->dock_anim[d], t);
        bool active = wui_tk_scalar_anim_is_active(&ide->dock_anim[d], t);
        wui_tk_widget *dock = dock_widget_for(ide, d);
        /* A closing dock can still paint, but it must not receive clicks. */
        wui_tk_widget_set_pointer_transparent(dock, !want && active);
        wui_tk_widget_set_hidden(dock, !want && !active);
        if (retarget || !active || ide->dock_anim_progress[d] != p) {
            if (dock) wui_tk_widget_invalidate_flags(dock->parent, WUI_TK_WIDGET_INVALIDATE_LAYOUT);
            relayout = true;
        }
        ide->dock_anim_progress[d] = p;
        ide->dock_anim_active[d] = active;
        any_active |= active;
    }
    if (relayout && ide->dock_anim_host)
        wui_tk_widget_invalidate_flags(ide->dock_anim_host, WUI_TK_WIDGET_INVALIDATE_PAINT);
    ide->dock_anim_inited = true;
    return any_active ? now_ms : 0u;
}

typedef struct dock_anim_widget {
    wui_tk_widget widget;
    wsap_ide *ide;
    int slot; /* The main window shares one overlay across all four edges. */
    float tab_fade[WSAP_DOCK_COUNT];
} dock_anim_widget;

static wui_tk_vec2f dock_anim_measure(const wui_tk_widget *w, wui_tk_constraintsf c)
{
    (void)w;
    return c.max;
}

/* Fade the composed dock in one pass so child styles, including independent
 * hover and press transitions, survive the entire slide. */
static void paint_dock_fade(const wui_tk_widget *host, wui_tk_paint_context *paint,
                            wui_tk_widget *target, wui_tk_color color, float fade)
{
    if (!target || wui_tk_widget_is_hidden(target) || fade <= 0) return;
    wui_tk_rect2i bounds = wui_tk_widget_bounds(target);
    bounds.x -= host->bounds.x;
    bounds.y -= host->bounds.y;
    color.a = (uint8_t)lroundf(255.0f * fminf(1.0f, fade));
    if (color.a) wui_tk_paint_rect(paint, bounds, color);
}

static void dock_anim_paint(const wui_tk_widget *w, wui_tk_paint_context *paint)
{
    const dock_anim_widget *dw = (const dock_anim_widget *)w;
    wsap_ide *ide = dw->ide;
    if (!ide || !ide->theme) return;
    bool floating = wsap_is_float(dw->slot);
    int count = floating ? 1 : WSAP_DOCK_COUNT;
    for (int i = 0; i < count; ++i) {
        int d = floating ? dw->slot : i;
        bool sliding = !floating && ide->dock_anim_active[d];
        if (!sliding && dw->tab_fade[i] <= 0.0f) continue;
        wui_tk_widget *dock = dock_widget_for(ide, d);
        if (!dock || wui_tk_widget_is_hidden(dock)) continue;
        if (sliding) {
            paint_dock_fade(w, paint, dock, ide->theme->bg, 1.0f - ide->dock_anim_progress[d]);
        } else {
            wui_tk_widget *body = wsap_dock_body_for(ide, d);
            if (body) paint_dock_fade(w, paint, body->last_child, ide->theme->panel, dw->tab_fade[i]);
        }
    }
}

static bool never_hit_test(const wui_tk_widget *w, wui_tk_vec2f p)
{
    (void)w;
    (void)p;
    return false;
}

static uint64_t dock_anim_tick(wui_tk_widget *w, uint64_t now_ms)
{
    dock_anim_widget *dw = (dock_anim_widget *)w;
    return wsap_is_float(dw->slot) ? 0u : wsap_ide_tick_dock_anims(dw->ide, now_ms);
}

static const wui_tk_widget_ops DOCK_ANIM_OPS = {
    .name = "wsap_dock_anim_host",
    .measure = dock_anim_measure,
    .paint_px = dock_anim_paint,
    .hit_test = never_hit_test,
    .tick = dock_anim_tick,
};

wui_tk_widget *wsap_dock_anim_create(wsap_ide *ide, int slot)
{
    dock_anim_widget *dw = calloc(1, sizeof(*dw));
    if (!dw) return NULL;
    wui_tk_widget_init(&dw->widget, &DOCK_ANIM_OPS, NULL);
    dw->widget.impl.owns_storage = true;
    wui_tk_widget_set_pointer_transparent(&dw->widget, true);
    wui_tk_widget_set_accessibility_ignored(&dw->widget, true);
    dw->ide = ide;
    dw->slot = slot;
    return &dw->widget;
}

void wsap_dock_anim_destroy(wui_tk_widget *host)
{
    if (!host) return;
    if (host->impl.surface) wui_tk_surface_remove_overlay(host->impl.surface, host);
    wui_tk_widget_destroy(host);
}

void wsap_dock_set_tab_fade(wsap_ide *ide, int slot, float fade)
{
    if (slot < 0 || slot >= WSAP_DOCK_CAP) return;
    bool floating = wsap_is_float(slot);
    wui_tk_widget *host = floating ? ide->floating[slot - WSAP_DOCK_COUNT].anim_host
                                  : ide->dock_anim_host;
    if (!host) return;
    dock_anim_widget *dw = (dock_anim_widget *)host;
    float *current = &dw->tab_fade[floating ? 0 : slot];
    if (*current == fade) return;
    *current = fade;
    wui_tk_widget_invalidate_flags(host, WUI_TK_WIDGET_INVALIDATE_PAINT);
}

typedef struct dev_overlay_widget {
    wui_tk_widget widget;
    wsap_ide *ide;
} dev_overlay_widget;

static wui_tk_vec2f dev_overlay_measure(const wui_tk_widget *w, wui_tk_constraintsf c)
{
    (void)w;
    return c.max;
}

static void dev_overlay_draw_line(wui_tk_canvas *canvas, wui_tk_rect2f box,
                                  const char *text, wui_tk_color color, uint32_t weight)
{
    wui_tk_text_spec font = { .role = WUI_TK_FONT_MONO, .weight = weight, .size = 10.5f };
    wui_tk_canvas_text(canvas, box, wui_tk_cstr(text), color, font);
}

static void dev_overlay_draw_card(const wsap_ide *ide, wui_tk_canvas *canvas, wui_tk_rect2f card)
{
    const wsap_theme *th = ide->theme;
    bool dark = !th || th->dark;
    wui_tk_rect2f shadow = card;
    shadow.y += 3;
    wui_tk_canvas_shadow(canvas, shadow, 6, 10, wui_tk_rgba(0, 0, 0, dark ? 110u : 56u));
    wui_tk_color bg = th ? th->surface : wui_tk_rgb(33, 37, 43);
    bg.a = 242u;
    wui_tk_color border = th ? th->border : wui_tk_rgb(62, 68, 81);
    wui_tk_canvas_rounded_rect(canvas, card, 6, bg);
    wui_tk_canvas_stroke(canvas, card, 6, 1, border);
}

static float sample_proc_rss_mib(void)
{
#ifdef _WIN32
    return wsap_working_set_mib();
#else
    FILE *fp = fopen("/proc/self/statm", "r");
    if (!fp) return 0.0f;
    unsigned long size_pages = 0ul, rss_pages = 0ul;
    int got = fscanf(fp, "%lu %lu", &size_pages, &rss_pages);
    fclose(fp);
    (void)size_pages;
    if (got != 2) return 0.0f;
    long page_sz = sysconf(_SC_PAGESIZE);
    if (page_sz <= 0) page_sz = 4096;
    return (float)((double)rss_pages * (double)page_sz / (1024.0 * 1024.0));
#endif
}

static const uint32_t timing_metrics =
    WSAP_FPS_METRIC_CPU_TIME | WSAP_FPS_METRIC_DISPLAY_TIME | WSAP_FPS_METRIC_PRESENT_TIME |
    WSAP_FPS_METRIC_INPUT_PRESENT | WSAP_FPS_METRIC_INPUT_SCREEN;

static void refresh_fps_overlay(wsap_ide *ide)
{
    bool live = ide->show_fps && (ide->settings.fps_overlay_flags & timing_metrics);
    wui_tk_session_set_live(ide->timing_session, live);
    if (!ide->show_fps) ide->fps_last_frame_ns = 0;
    if (!ide->show_fps || !(ide->settings.fps_overlay_flags & WSAP_FPS_METRIC_GPU_TIME)) {
        ide->fps_gpu_ns = 0;
    }
    if (ide->dev_overlay_host) {
        wui_tk_widget_invalidate_flags(ide->dev_overlay_host,
                                       WUI_TK_WIDGET_INVALIDATE_PAINT);
        if (ide->dev_overlay_host->impl.surface) {
            wui_tk_surface_request_frame(ide->dev_overlay_host->impl.surface);
        }
    }
}

void wsap_ide_reset_frame_stats(wsap_ide *ide)
{
    if (!ide) return;
    memset(ide->fps_samples, 0, sizeof(ide->fps_samples));
    ide->fps_sample_count = 0u;
    ide->fps_sample_idx = 0u;
    ide->fps_last_frame_ns = 0u;
    ide->fps_reset_ns = wsap_clock_ns();
    ide->fps_total_frames = 0u;
    ide->fps_intervals = 0u;
    ide->fps_long_gaps = 0u;
    ide->fps_cur = 0.0f;
    ide->fps_avg_ms = 0.0f;
    ide->fps_max_ms = 0.0f;
    ide->fps_p99_ms = 0.0f;
    ide->fps_one_pct_low = 0.0f;
    ide->fps_jitter_ms = 0.0f;
    ide->fps_gpu_ns = 0u;
    wui_tk_session_set_live(ide->timing_session, false);
    refresh_fps_overlay(ide);
}

void wsap_ide_apply_fps_overlay_settings(wsap_ide *ide)
{
    if (!ide) return;
    ide->show_fps = ide->settings.show_fps_overlay;
    ide->dev_overlay_prev_visible = ide->show_fps || ide->show_inspector;
    if (ide->show_fps && ide->fps_reset_ns == 0u) {
        ide->fps_reset_ns = wsap_clock_ns();
    }
    refresh_fps_overlay(ide);
}

static void dev_overlay_draw_sparkline(const wsap_ide *ide, wui_tk_canvas *canvas,
                                       wui_tk_rect2f box)
{
    const wsap_theme *th = ide->theme;
    wui_tk_color track_bg = th ? th->panel : wui_tk_rgb(24, 27, 32);
    wui_tk_color border = th ? th->border : wui_tk_rgb(62, 68, 81);
    wui_tk_color col_ok = th ? th->git_added : wui_tk_rgb(102, 194, 124);
    wui_tk_color col_warn = th ? th->warning : wui_tk_rgb(229, 192, 123);
    wui_tk_color col_bad = th ? th->error : wui_tk_rgb(224, 108, 117);
    wui_tk_canvas_rounded_rect(canvas, box, 2, track_bg);
    wui_tk_canvas_stroke(canvas, box, 2, 1, border);

    const float scale_max_ms = 50.0f;
    float ref_y = box.y + box.height - (16.7f / scale_max_ms) * (box.height - 2) - 1;
    border.a = 180u;
    wui_tk_canvas_rect(canvas, (wui_tk_rect2f){ box.x + 1, ref_y, box.width - 2, 1 }, border);
    if (ide->fps_sample_count == 0u) return;

    wui_tk_rect2f inner = wui_tk_rect2f_inset(box, 2);
    if (inner.width < 2 || inner.height < 2) return;
    size_t max_bars = (size_t)(inner.width / 2);
    if (max_bars > 96u) max_bars = 96u;
    size_t n = ide->fps_sample_count < max_bars ? ide->fps_sample_count : max_bars;
    size_t cap = sizeof(ide->fps_samples) / sizeof(ide->fps_samples[0]);
    size_t start = (ide->fps_sample_idx + cap - n) % cap;
    float bar_w = inner.width / (float)max_bars;
    float x0 = inner.x + inner.width - (float)n * bar_w;
    for (size_t i = 0u; i < n; i++) {
        float ms = ide->fps_samples[(start + i) % cap];
        float bh = wui_tk_clamp_f(ms / scale_max_ms * inner.height, 2, inner.height);
        wui_tk_color c = ms <= 16.7f ? col_ok : (ms <= 33.3f ? col_warn : col_bad);
        wui_tk_canvas_rect(canvas, (wui_tk_rect2f){
            x0 + (float)i * bar_w, inner.y + inner.height - bh, bar_w, bh }, c);
    }
}

static void dev_overlay_paint(const wui_tk_widget *w, wui_tk_canvas *canvas)
{
    const wsap_ide *ide = ((const dev_overlay_widget *)w)->ide;
    if (!ide || (!ide->show_fps && !ide->show_inspector)) return;
    float sw = canvas->bounds.width;
    if (sw <= 0) return;

    float dpr = wui_tk_widget_scale(w);
    const float margin = 12, pad_x = 10, pad_y = 7, line_h = 15;
    float cur_y = 40;
    const wsap_theme *th = ide->theme;
    wui_tk_color fg = th ? th->fg : wui_tk_rgb(220, 224, 232);
    wui_tk_color muted = th ? th->fg_muted : wui_tk_rgb(140, 148, 160);
    wui_tk_color accent = th ? th->accent : wui_tk_rgb(97, 175, 239);

    if (ide->show_fps) {
        uint32_t flags = ide->settings.fps_overlay_flags;
        typedef struct hud_line {
            char text[96];
            wui_tk_color col;
            uint32_t weight;
        } hud_line;
        hud_line lines[18];
        size_t nlines = 0u;
        bool want_graph = (flags & WSAP_FPS_METRIC_GRAPH) != 0u;

        if ((flags & WSAP_FPS_METRIC_FPS) != 0u) {
            snprintf(lines[nlines].text, sizeof(lines[nlines].text),
                     "FPS  %.1f", (double)ide->fps_cur);
            lines[nlines].col = accent;
            lines[nlines].weight = 600u;
            nlines++;
        }
        if ((flags & WSAP_FPS_METRIC_ONE_PCT_LOW) != 0u) {
            snprintf(lines[nlines].text, sizeof(lines[nlines].text),
                     "1%% low  %.1f fps", (double)ide->fps_one_pct_low);
            lines[nlines].col = fg;
            lines[nlines].weight = 400u;
            nlines++;
        }
        if ((flags & WSAP_FPS_METRIC_FRAME_TIME) != 0u) {
            snprintf(lines[nlines].text, sizeof(lines[nlines].text),
                     "gap ms  avg %.2f  p99 %.2f  max %.2f",
                     (double)ide->fps_avg_ms, (double)ide->fps_p99_ms, (double)ide->fps_max_ms);
            lines[nlines].col = fg;
            lines[nlines].weight = 400u;
            nlines++;
        }
        if ((flags & WSAP_FPS_METRIC_PACING_JITTER) != 0u) {
            snprintf(lines[nlines].text, sizeof(lines[nlines].text),
                     "jitter  %.2f ms", (double)ide->fps_jitter_ms);
            lines[nlines].col = muted;
            lines[nlines].weight = 400u;
            nlines++;
        }
        if (flags & (timing_metrics | WSAP_FPS_METRIC_GPU_TIME)) {
            wui_tk_session_timing timing = wui_tk_session_get_timing(ide->timing_session);
            bool elapsed = !timing.frame_cpu_ns && timing.frame_elapsed_ns;
            const struct {
                uint32_t metric;
                const char *label;
                uint64_t ns;
                bool valid;
                bool estimated;
            } samples[] = {
                { WSAP_FPS_METRIC_CPU_TIME, elapsed ? "Frame elapsed" : "UI thread CPU",
                  elapsed ? timing.frame_elapsed_ns : timing.frame_cpu_ns,
                  timing.frame_cpu_ns || elapsed, false },
                { WSAP_FPS_METRIC_GPU_TIME, "GPU time", ide->fps_gpu_ns,
                  ide->fps_gpu_ns != 0, false },
                { WSAP_FPS_METRIC_DISPLAY_TIME, "refresh", timing.refresh_ns,
                  timing.refresh_ns != 0, false },
                { WSAP_FPS_METRIC_PRESENT_TIME, "present->screen", timing.present_to_screen_ns,
                  timing.has_present_screen, timing.present_screen_estimated },
                { WSAP_FPS_METRIC_INPUT_PRESENT, "input->present", timing.input_to_present_ns,
                  timing.has_input_present, false },
                { WSAP_FPS_METRIC_INPUT_SCREEN, "input->screen", timing.input_to_screen_ns,
                  timing.has_input_screen, timing.input_screen_estimated },
            };
            for (size_t i = 0; i < sizeof(samples) / sizeof(samples[0]); ++i) {
                if (!(flags & samples[i].metric)) continue;
                hud_line *line = &lines[nlines++];
                if (samples[i].valid) {
                    snprintf(line->text, sizeof(line->text), "%s  %s%.2f ms",
                             samples[i].label, samples[i].estimated ? "~" : "",
                             (double)samples[i].ns / 1000000.0);
                } else {
                    snprintf(line->text, sizeof(line->text), "%s  n/a", samples[i].label);
                }
                line->col = samples[i].valid ? fg : muted;
                line->weight = 400u;
            }
        }
        if ((flags & WSAP_FPS_METRIC_FRAME_COUNT) != 0u) {
            snprintf(lines[nlines].text, sizeof(lines[nlines].text),
                     "frames  %llu", (unsigned long long)ide->fps_total_frames);
            lines[nlines].col = muted;
            lines[nlines].weight = 400u;
            nlines++;
        }
        if ((flags & WSAP_FPS_METRIC_SLOW_FRAMES) != 0u) {
            double pct = ide->fps_intervals > 0u
                ? (100.0 * (double)ide->fps_long_gaps / (double)ide->fps_intervals)
                : 0.0;
            snprintf(lines[nlines].text, sizeof(lines[nlines].text),
                     "gaps >16.7 ms  %llu (%.1f%%)",
                     (unsigned long long)ide->fps_long_gaps, pct);
            lines[nlines].col = ide->fps_long_gaps > 0u && th ? th->warning : muted;
            lines[nlines].weight = 400u;
            nlines++;
        }
        if ((flags & WSAP_FPS_METRIC_UPTIME) != 0u) {
            uint64_t now_ns = wsap_clock_ns();
            uint64_t el_ds = (ide->fps_reset_ns > 0u && now_ns >= ide->fps_reset_ns)
                ? (now_ns - ide->fps_reset_ns) / 100000000ULL : 0u;
            unsigned tenths = (unsigned)(el_ds % 10u);
            unsigned secs = (unsigned)((el_ds / 10u) % 60u);
            unsigned mins = (unsigned)((el_ds / 600u) % 60u);
            unsigned hrs = (unsigned)(el_ds / 36000u);
            if (hrs > 0u) {
                snprintf(lines[nlines].text, sizeof(lines[nlines].text),
                         "uptime  %u:%02u:%02u", hrs, mins, secs);
            } else {
                snprintf(lines[nlines].text, sizeof(lines[nlines].text),
                         "uptime  %02u:%02u.%u", mins, secs, tenths);
            }
            lines[nlines].col = muted;
            lines[nlines].weight = 400u;
            nlines++;
        }
        if ((flags & WSAP_FPS_METRIC_RENDERER) != 0u) {
            bool vsync_on = (ide->host && ide->host->config)
                ? !ide->host->config->tearing
                : ide->settings.vsync;
            snprintf(lines[nlines].text, sizeof(lines[nlines].text),
                     "%s  %dx%d  %.1fx  %s",
                     ide->dev_renderer_gpu ? "gpu" : "cpu",
                     ide->fps_viewport_w, ide->fps_viewport_h, (double)dpr,
                     vsync_on ? "vsync" : "uncapped");
            lines[nlines].col = muted;
            lines[nlines].weight = 400u;
            nlines++;
        }
        if ((flags & WSAP_FPS_METRIC_SCENE_OPS) != 0u) {
            snprintf(lines[nlines].text, sizeof(lines[nlines].text),
                     "scene  %u ops  %u dmg",
                     ide->fps_scene_ops, ide->fps_damage_rects);
            lines[nlines].col = muted;
            lines[nlines].weight = 400u;
            nlines++;
        }
        if ((flags & WSAP_FPS_METRIC_MEMORY_RSS) != 0u) {
            snprintf(lines[nlines].text, sizeof(lines[nlines].text),
                     "RSS  %.1f MiB", (double)ide->fps_rss_mib);
            lines[nlines].col = muted;
            lines[nlines].weight = 400u;
            nlines++;
        }
        if ((flags & WSAP_FPS_METRIC_LSP_STATS) != 0u) {
            size_t warm = 0u;
            for (size_t i = 0u; i < WSAP_LSP_POOL_MAX; i++) {
                if (ide->lsp_pool[i].primary || ide->lsp_pool[i].aux) warm++;
            }
            unsigned pend = (ide->lsp_features_due_ms > 0u ? 1u : 0u) +
                            (ide->fmt_save_pending ? 1u : 0u);
            snprintf(lines[nlines].text, sizeof(lines[nlines].text),
                     "LSP  %zu/%u warm  pend:%u",
                     warm, (unsigned)WSAP_LSP_POOL_MAX, pend);
            lines[nlines].col = muted;
            lines[nlines].weight = 400u;
            nlines++;
        }
        if (nlines == 0u && !want_graph) {
            snprintf(lines[nlines].text, sizeof(lines[nlines].text), "FPS HUD  (no metrics)");
            lines[nlines].col = muted;
            lines[nlines].weight = 400u;
            nlines++;
        }

        float cw = 258;
        float graph_h = want_graph ? 34.0f : 0.0f;
        float graph_gap = (want_graph && nlines > 0u) ? 6.0f : 0.0f;
        float ch = pad_y * 2 + (float)nlines * line_h + graph_gap + graph_h;
        wui_tk_rect2f card = { sw - margin - cw, cur_y, cw, ch };
        dev_overlay_draw_card(ide, canvas, card);

        float tw = cw - pad_x * 2;
        float ly = card.y + pad_y;
        for (size_t i = 0u; i < nlines; i++) {
            dev_overlay_draw_line(canvas, (wui_tk_rect2f){ card.x + pad_x, ly, tw, line_h },
                                  lines[i].text, lines[i].col, lines[i].weight);
            ly += line_h;
        }
        if (want_graph) {
            ly += graph_gap;
            dev_overlay_draw_sparkline(ide, canvas,
                                       (wui_tk_rect2f){ card.x + pad_x, ly, tw, graph_h });
        }
        cur_y += ch + 8;
    }

    if (ide->show_inspector) {
        float cw = 290;
        float ch = pad_y * 2 + line_h * 4;
        wui_tk_rect2f card = { sw - margin - cw, cur_y, cw, ch };
        dev_overlay_draw_card(ide, canvas, card);

        char l1[128], l2[96], l3[96], l4[96];
        if (ide->inspector_has_target) {
            wui_tk_rect2f r = wui_tk_rect_from_px(dpr, ide->inspector_bounds);
            snprintf(l1, sizeof(l1), "INSPECT  %s", ide->inspector_class[0] ? ide->inspector_class : "(widget)");
            snprintf(l2, sizeof(l2), "tag: %.48s", ide->inspector_tag[0] ? ide->inspector_tag : "-");
            snprintf(l3, sizeof(l3), "bounds: %.0f,%.0f  %.0fx%.0f",
                     (double)r.x, (double)r.y, (double)r.width, (double)r.height);
            snprintf(l4, sizeof(l4), "pseudo:0x%02x inv:%u %s%s%s",
                     (unsigned)ide->inspector_pseudo,
                     (unsigned)ide->inspector_inval,
                     ide->inspector_focusable ? "F" : "-",
                     ide->inspector_hidden ? "H" : "-",
                     ide->inspector_disabled ? "D" : "-");
        } else {
            snprintf(l1, sizeof(l1), "INSPECT");
            snprintf(l2, sizeof(l2), "Move pointer over UI");
            l3[0] = '\0';
            l4[0] = '\0';
        }
        float tw = cw - pad_x * 2;
        dev_overlay_draw_line(canvas, (wui_tk_rect2f){ card.x + pad_x, card.y + pad_y, tw, line_h },
                              l1, accent, 600u);
        dev_overlay_draw_line(canvas, (wui_tk_rect2f){ card.x + pad_x, card.y + pad_y + line_h, tw, line_h },
                              l2, fg, 400u);
        if (l3[0]) {
            dev_overlay_draw_line(canvas, (wui_tk_rect2f){ card.x + pad_x, card.y + pad_y + line_h * 2, tw, line_h },
                                  l3, muted, 400u);
        }
        if (l4[0]) {
            dev_overlay_draw_line(canvas, (wui_tk_rect2f){ card.x + pad_x, card.y + pad_y + line_h * 3, tw, line_h },
                                  l4, muted, 400u);
        }
    }
}

static const wui_tk_widget_ops DEV_OVERLAY_OPS = {
    .name = "wsap_dev_overlay",
    .measure = dev_overlay_measure,
    .hit_test = never_hit_test,
    .paint = dev_overlay_paint,
};

static void record_interval(wsap_ide *ide, float ms)
{
    enum { CAP = sizeof(ide->fps_samples) / sizeof(ide->fps_samples[0]) };
    ide->fps_intervals++;
    if (ms > 16.7f) ide->fps_long_gaps++;
    ide->fps_samples[ide->fps_sample_idx] = ms;
    ide->fps_sample_idx = (ide->fps_sample_idx + 1u) % CAP;
    if (ide->fps_sample_count < CAP) ide->fps_sample_count++;

    /* The sample at floor(0.99 * (n - 1)) is ceil((n - 1) / 100)
     * positions below the maximum. Keep at most four of 240 intervals. */
    size_t n = ide->fps_sample_count;
    size_t last = (n + 98u) / 100u;
    float largest[1 + (CAP + 98) / 100] = {0};
    float sum = 0, jitter = 0;
    size_t index = n == CAP ? ide->fps_sample_idx : 0;
    float previous = ide->fps_samples[index];
    for (size_t i = 0; i < n; ++i) {
        float v = ide->fps_samples[index];
        if (++index == CAP) index = 0;
        sum += v;
        jitter += fabsf(v - previous);
        previous = v;
        if (v > largest[last]) {
            size_t j = last;
            while (j && v > largest[j - 1]) {
                largest[j] = largest[j - 1];
                --j;
            }
            largest[j] = v;
        }
    }
    ide->fps_avg_ms = sum / (float)n;
    ide->fps_max_ms = largest[0];
    ide->fps_cur = 1000.0f / ide->fps_avg_ms;
    ide->fps_jitter_ms = n > 1u ? jitter / (float)(n - 1u) : 0.0f;
    ide->fps_p99_ms = largest[last];
    ide->fps_one_pct_low = 1000.0f / largest[last];
}

void wsap_ide_record_frame_time(wsap_ide *ide, uint64_t now_ns, bool gpu, uint64_t gpu_ns)
{
    if (!ide || !ide->show_fps) return;
    ide->dev_renderer_gpu = gpu;
    ide->fps_gpu_ns = gpu ? gpu_ns : 0;
    if (ide->fps_reset_ns == 0u) {
        ide->fps_reset_ns = now_ns;
    }
    ide->fps_total_frames++;
    if (ide->fps_last_frame_ns && now_ns > ide->fps_last_frame_ns) {
        uint64_t gap = now_ns - ide->fps_last_frame_ns;
        /* Long idle periods affect cadence only. Input latency is uncapped. */
        if (gap < WUI_TK_MS_TO_NS(2000)) record_interval(ide, (float)gap / 1000000.0f);
    }
    if ((ide->settings.fps_overlay_flags & WSAP_FPS_METRIC_MEMORY_RSS) != 0u &&
        (ide->fps_rss_last_ns == 0u || now_ns - ide->fps_rss_last_ns >= 500000000ULL)) {
        ide->fps_rss_mib = sample_proc_rss_mib();
        ide->fps_rss_last_ns = now_ns;
    }
    ide->fps_last_frame_ns = now_ns;
}

static const struct {
    const char *open_key, *size_key;
    const char *open_setting, *size_setting;
    int opposite;
    float initial, minimum, maximum;
} dock_specs[WSAP_DOCK_COUNT] = {
    [WSAP_DOCK_LEFT] = { "left_open", "left_width", "left_dock_open", "left_dock_width", WSAP_DOCK_RIGHT,
        WSAP_LEFT_DOCK_DEFAULT_WIDTH, WSAP_SIDE_DOCK_MIN_WIDTH, WSAP_SIDE_DOCK_MAX_WIDTH },
    [WSAP_DOCK_RIGHT] = { "right_open", "right_width", "right_dock_open", "right_dock_width", WSAP_DOCK_LEFT,
        WSAP_RIGHT_DOCK_DEFAULT_WIDTH, WSAP_SIDE_DOCK_MIN_WIDTH, WSAP_SIDE_DOCK_MAX_WIDTH },
    [WSAP_DOCK_TOP] = { "top_open", "top_height", NULL, NULL, WSAP_DOCK_BOTTOM,
        WSAP_BOTTOM_DOCK_DEFAULT_HEIGHT, WSAP_BOTTOM_DOCK_MIN_HEIGHT, WSAP_BOTTOM_DOCK_MAX_HEIGHT },
    [WSAP_DOCK_BOTTOM] = { "bottom_open", "bottom_height", "bottom_dock_open", "bottom_dock_height", WSAP_DOCK_TOP,
        WSAP_BOTTOM_DOCK_DEFAULT_HEIGHT, WSAP_BOTTOM_DOCK_MIN_HEIGHT, WSAP_BOTTOM_DOCK_MAX_HEIGHT },
};

static bool dock_is_vertical(int slot)
{
    return slot == WSAP_DOCK_TOP || slot == WSAP_DOCK_BOTTOM;
}

static float *dock_size(wsap_ide *ide, int slot)
{
    switch (slot) {
    case WSAP_DOCK_LEFT: return &ide->settings.left_dock_width;
    case WSAP_DOCK_RIGHT: return &ide->settings.right_dock_width;
    case WSAP_DOCK_TOP: return &ide->top_dock_height;
    case WSAP_DOCK_BOTTOM: return &ide->settings.bottom_dock_height;
    default: return NULL;
    }
}

static float dock_limit(int slot, float span, float opposite)
{
    /* Reserve space for the editor between sidebars, even if the window
     * cannot fit three minimum widths. A terminal can use the full height. */
    if (!dock_is_vertical(slot))
        span -= fminf(WSAP_SIDE_DOCK_MIN_WIDTH, span / 3.0f);
    /* A smaller opposite dock releases the unused part of its share. */
    float share = slot == WSAP_DOCK_TOP ? 0.4f : slot == WSAP_DOCK_BOTTOM ? 0.6f : 0.5f;
    return span - fminf(opposite, share * span);
}

static float visible_dock_size(wsap_ide *ide, int slot)
{
    if (wui_tk_widget_is_hidden(dock_widget_for(ide, slot))) return 0;
    float progress = ide->dock_anim_active[slot] ? ide->dock_anim_progress[slot] : 1.0f;
    return *dock_size(ide, slot) * progress;
}

static wui_tk_rect2f segment(wui_tk_rect2f bounds, bool vertical, float start, float end)
{
    float size = fmaxf(0, end - start);
    return vertical ? wui_tk_rect2f_make(bounds.x, bounds.y + start, bounds.width, size)
                    : wui_tk_rect2f_make(bounds.x + start, bounds.y, size, bounds.height);
}

static wui_tk_rect2f fit_dock_pair(wui_tk_rect2f bounds, bool vertical, float a, float b,
                                   wui_tk_rect2f *before, wui_tk_rect2f *after)
{
    float span = vertical ? bounds.height : bounds.width;
    float start = fminf(a, dock_limit(vertical ? WSAP_DOCK_TOP : WSAP_DOCK_LEFT, span, b));
    float end = span - fminf(b, dock_limit(vertical ? WSAP_DOCK_BOTTOM : WSAP_DOCK_RIGHT, span, a));
    /* Use one boundary for touching docks so both sides snap to the same pixel. */
    if (vertical && a + b >= span) end = start;
    *before = segment(bounds, vertical, 0, start);
    *after = segment(bounds, vertical, end, span);
    return segment(bounds, vertical, start, end);
}

static void dock_layout(wui_tk_widget *widget, wui_tk_rect2f bounds)
{
    wsap_ide *ide = widget->userdata;
    bool vertical = widget == ide->center_area;
    int first = vertical ? WSAP_DOCK_TOP : WSAP_DOCK_LEFT;
    int last = vertical ? WSAP_DOCK_BOTTOM : WSAP_DOCK_RIGHT;
    wui_tk_rect2f before, after;
    wui_tk_rect2f center = fit_dock_pair(bounds, vertical, visible_dock_size(ide, first),
                                         visible_dock_size(ide, last), &before, &after);
    wui_tk_custom_place_child(dock_widget_for(ide, first), before);
    wui_tk_custom_place_child(vertical ? ide->panes_host : ide->center_area, center);
    wui_tk_custom_place_child(dock_widget_for(ide, last), after);
    if (!vertical && wsap_dnd_is_tracking(ide->dnd)) {
        wsap_dnd *dnd = ide->dnd;
        if (dnd->payload.kind == WSAP_DND_DOCK_PANEL) dnd->payload.dock_area = widget->bounds;
        if (wsap_dnd_is_active(dnd))
            wsap_dnd_pointer_move(dnd, dnd->pointer_pos, dnd->last_tick_ms);
    }
}

static void paint_styled_box(const wui_tk_widget *widget, wui_tk_paint_context *paint)
{
    wui_tk_paint_box_style style = wui_tk_paint_box_style_of(&widget->style, &widget->style_scale);
    (void)wui_tk_paint_box(paint, wui_tk_paint_bounds(paint), &style, NULL);
}

static const wui_tk_widget_ops DOCK_LAYOUT_OPS = {
    .name = "wsap_workspace_docks",
    .paint_px = paint_styled_box,
    .layout = dock_layout,
};

static wui_tk_widget *attach_layout_widget(wui_tk_widget *parent, wui_tk_widget *widget,
                                           const wui_tk_widget_ops *ops, void *userdata,
                                           const char *cls)
{
    if (!widget) return NULL;
    wui_tk_widget_init(widget, ops, userdata);
    widget->impl.owns_storage = true;
    wui_tk_widget_set_class(widget, cls);
    if (parent && !wui_tk_widget_add_child(parent, widget)) {
        wui_tk_widget_destroy(widget);
        return NULL;
    }
    return widget;
}

static wui_tk_widget *layout_widget(wui_tk_widget *parent, const wui_tk_widget_ops *ops,
                                    void *userdata, const char *cls)
{
    return attach_layout_widget(parent, calloc(1, sizeof(wui_tk_widget)), ops, userdata, cls);
}

static void finish_dock_drag(wsap_ide *ide);

static void sync_dock_size(wsap_ide *ide, int slot)
{
    wui_tk_widget *dock = dock_widget_for(ide, slot);
    if (!dock) return;
    int size = wui_tk_css_float_to_int(*dock_size(ide, slot), true);
    wui_tk_widget_set_fixed_size(dock, dock_is_vertical(slot)
                                ? (wui_tk_vec2i){0, size} : (wui_tk_vec2i){size, 0});
    /* Fractional changes can move the sash without changing its rounded measure. */
    wui_tk_widget_invalidate_flags(dock->parent, WUI_TK_WIDGET_INVALIDATE_LAYOUT);
}

void wsap_ide_sync_dock_sizes(wsap_ide *ide)
{
    if (!ide) return;
    finish_dock_drag(ide);
    for (int d = 0; d < WSAP_DOCK_COUNT; ++d) sync_dock_size(ide, d);
}

static float dock_resize_limit(wsap_ide *ide, int slot)
{
    bool vertical = dock_is_vertical(slot);
    float limit = dock_specs[slot].maximum;
    float span = vertical ? wui_tk_custom_bounds(ide->center_area).height
                          : wui_tk_custom_bounds(ide->body).width;
    if (span <= 0 || !wsap_dock_is_open(ide, slot)) return limit;
    int other = dock_specs[slot].opposite;
    float opposite = wsap_dock_is_open(ide, other) ? *dock_size(ide, other) : 0;
    return fminf(limit, dock_limit(slot, span, opposite));
}

static bool set_dock_size(wsap_ide *ide, int slot, float value, float limit)
{
    float *size = dock_size(ide, slot);
    float min = dock_specs[slot].minimum;
    /* Moving farther outward at a fitted edge must preserve a larger preference. */
    if (limit <= min || (value >= limit && *size >= limit)) return false;
    value = fmaxf(min, fminf(value, limit));
    if (value == *size) return false;
    *size = value;
    if (wsap_dock_is_open(ide, slot)) settle_dock(ide, slot);
    sync_dock_size(ide, slot);
    wsap_ide_mark_session_dirty(ide);
    return true;
}

static void resize_edges(wsap_ide *ide, int slot, int delta, bool reset)
{
    finish_dock_drag(ide);
    /* Both sides of a constrained pair must use the same starting geometry. */
    float limits[WSAP_DOCK_COUNT] = {0};
    for (int d = 0; d < WSAP_DOCK_COUNT; ++d) {
        if (d == slot || (slot < 0 && wsap_dock_is_open(ide, d)))
            limits[d] = reset ? INFINITY : dock_resize_limit(ide, d);
    }
    bool changed = false;
    for (int d = 0; d < WSAP_DOCK_COUNT; ++d) {
        if (!limits[d]) continue;
        float value = reset ? dock_specs[d].initial : fminf(*dock_size(ide, d), limits[d]) + delta;
        changed |= set_dock_size(ide, d, value, limits[d]);
    }
    if (changed) {
        wsap_panels_refresh_layout_settings(ide);
        if (ide->window) wui_tk_yasl_ui_relayout(ide->window);
    }
}

void wsap_ide_resize_dock(wsap_ide *ide, int slot, int delta, bool reset)
{
    if (!ide || slot < 0 || slot >= WSAP_DOCK_CAP) return;
    if (!wsap_is_float(slot)) {
        resize_edges(ide, slot, delta, reset);
        return;
    }
    if (!ide->dock_panel_count[slot]) return;
    wsap_floating_dock *f = &ide->floating[slot - WSAP_DOCK_COUNT];
    wui_tk_vec2i size = reset ? (wui_tk_vec2i){480, 360} : f->size;
    if (!reset) {
        size.x = (int)fmaxf(252, fminf(16384, (float)size.x + delta));
        size.y = (int)fmaxf(160, fminf(16384, (float)size.y + delta));
    }
    if (wui_tk_vec2i_eq(f->size, size)) return;
    if (f->window && yasl_surface_request_size(wui_tk_yasl_window_surface(f->window),
                                               size.x, size.y) != 0) return;
    f->size = size;
    wsap_ide_mark_session_dirty(ide);
}

void wsap_ide_resize_open_docks(wsap_ide *ide, int delta, bool reset)
{
    if (!ide) return;
    resize_edges(ide, -1, delta, reset);
    for (int d = WSAP_DOCK_COUNT; d < WSAP_DOCK_CAP; ++d)
        if (wsap_dock_is_open(ide, d)) wsap_ide_resize_dock(ide, d, delta, reset);
}

static void sync_terminal_button(wsap_ide *ide)
{
    if (!ide) return;
    int term_dock = wsap_ide_dock_of_panel(ide, WSAP_PANEL_TERMINAL);
    bool term_active = term_dock >= 0 && wsap_dock_is_open(ide, term_dock) &&
                       ide->dock_active_panel[term_dock] == WSAP_PANEL_TERMINAL;
    const char *cls = term_active ? "ide-icon-btn active" : "ide-icon-btn";
    wui_tk_widget_set_class(ide->status_term_btn, cls);
}

static bool tab_is_dirty(const wsap_tab *t);
static void schedule_lsp_doc_features(wsap_ide *ide, wsap_tab *tab, uint32_t delay_ms);
static bool lsp_pos_from_offset(const struct editor_text *text, uint64_t off,
                                wsap_lsp_position *out);
static wsap_tab *find_tab_for_editor(const wsap_ide *ide, const wsap_editor_view *ev);

static void show_tab_modified(const wsap_ide *ide, wsap_tab *tab, bool modified)
{
    tab->shown_dirty = modified;
    if (!tab->close_button) return;
    wsap_icon_set_tab_close(ide->icon_cache, tab->close_button,
                            modified ? &ide->theme->accent : NULL);
    wui_tk_widget *button = wui_tk_button_widget(tab->close_button);
    wui_tk_widget_set_accessible_description(button, modified ? "Unsaved changes" : NULL);
    wui_tk_widget_set_tooltip(button, modified ? "Close Tab (unsaved changes)" : "Close Tab");
}

static void sync_tab_modified(const wsap_ide *ide, wsap_tab *tab)
{
    bool modified = tab_is_dirty(tab);
    if (tab->shown_dirty != modified) show_tab_modified(ide, tab, modified);
}

void wsap_ide_sync_editor_vim(const wsap_ide *ide, wsap_editor_view *ev)
{
    wsap_editor_view_set_vim_enabled(ev, ide->settings.vim_mode);
    if (ev->vim) {
        ev->vim->any_delimiters = ide->settings.zed_shortcuts;
        ev->vim->shared = ide->vim_register;
        ev->vim->system_clipboard = ide->settings.vim_style == WSAP_VIM_STYLE_MODERN;
        ev->vim->on_yank = wsap_dispatch_copy_text;
        ev->vim->yank_ud = ev->cb_ud;
    }
}

void wsap_ide_sync_vim_statusbar(wsap_ide *ide)
{
    if (!ide || !ide->status_vim_lbl) return;
    wsap_editor_view *ev = wsap_ide_active_editor(ide);
    const char *want = "Vim";
    if (ev && ev->doc) {
        const char *vs = wsap_editor_view_vim_status(ev);
        if (ide->settings.vim_mode && vs && vs[0]) {
            want = vs;
        }
    }
    if (strcmp(ide->vim_status_cached, want) != 0) {
        size_t n = strnlen(want, sizeof(ide->vim_status_cached) - 1u);
        memcpy(ide->vim_status_cached, want, n);
        ide->vim_status_cached[n] = '\0';
        wui_tk_label_set_text(ide->status_vim_lbl, ide->vim_status_cached);
    }
}

/* Keep separators and counts readable on builds without SVG support. */
static void add_inline_icon(wsap_ide *ide, wui_tk_widget *parent, wsap_icon_id id,
                            wui_tk_color color, uint32_t size, const char *cls,
                            const char *fallback)
{
    wui_tk_image_ref image;
    if (wsap_icon_cache_get(ide->icon_cache, id, color, size, &image)) {
        wsap_icon_add_widget(ide->icon_cache, parent, id, color, size, cls);
    } else if (fallback) {
        wui_tk_label *marker = wui_tk_label_new(parent, fallback);
        wui_tk_widget_set_class(wui_tk_label_widget(marker), "ide-inline-icon-fallback");
        wui_tk_label_set_wrap(marker, WUI_TK_LABEL_CLIP);
    }
}

static void build_status_left(wsap_ide *ide)
{
    wui_tk_widget *row = ide->status_left;
    if (!row) return;
    wsap_ui_clear_children(row);
    wui_tk_color color = ide->theme->fg_muted;
    wui_tk_widget *slot = wui_tk_stack_new(row);
    wui_tk_widget_set_class(slot, "ide-status-branch-slot");
    wui_tk_button *branch = wsap_icon_label_button(ide->icon_cache, slot, WSAP_ICON_FILE_GIT,
        color, "Switch Branch", "", &ide->status_branch);
    wui_tk_button_set_action_id(branch, WSAP_ACT_GIT_PICKER_ACTIVATE_BRANCHES_TAB);
    ide->status_branch_btn = wui_tk_button_widget(branch);
    wui_tk_widget_set_class(ide->status_branch_btn, "ide-status-item ide-status-action");
    add_inline_icon(ide, row, WSAP_ICON_PROBLEMS, color, 16, "ide-status-icon", "E:");
    ide->status_errors = wui_tk_label_new(row, "");
    add_inline_icon(ide, row, WSAP_ICON_DIAGNOSTICS, color, 16, "ide-status-icon", "W:");
    ide->status_warnings = wui_tk_label_new(row, "");
    ide->status_message = wui_tk_label_new(row, "");
    wui_tk_widget_set_class(wui_tk_label_widget(ide->status_branch), "ide-status-branch");
    wui_tk_widget_set_class(wui_tk_label_widget(ide->status_errors), "ide-status-count");
    wui_tk_widget_set_class(wui_tk_label_widget(ide->status_warnings), "ide-status-count");
    wui_tk_widget_set_class(wui_tk_label_widget(ide->status_message), "ide-status-message");
    wui_tk_label_set_wrap(ide->status_errors, WUI_TK_LABEL_CLIP);
    wui_tk_label_set_wrap(ide->status_warnings, WUI_TK_LABEL_CLIP);
    wui_tk_label_set_wrap(ide->status_message, WUI_TK_LABEL_ELLIPSIS);
}

static void update_position(wsap_ide *ide, const wsap_editor_view *ev, uint32_t line, uint64_t col)
{
    char pos_buf[64];
    snprintf(pos_buf, sizeof(pos_buf), "Ln %u, Col %llu",
             line + 1u, (unsigned long long)(col + 1u));
    if (ide->status_pos_lbl) wui_tk_label_set_text(ide->status_pos_lbl, pos_buf);
    if (ide->status_pos_btn) wui_tk_widget_set_hidden(ide->status_pos_btn, false);
    if (ide->status_cursors_btn && ide->status_cursors_lbl) {
        bool multi = ev->cursors.count > 1u;
        wui_tk_widget_set_hidden(ide->status_cursors_btn, !multi);
        if (multi) {
            char cur_buf[48];
            snprintf(cur_buf, sizeof(cur_buf), "%zu cursors", ev->cursors.count);
            wui_tk_label_set_text(ide->status_cursors_lbl, cur_buf);
        }
    }
    const char *eol = editor_text_line_ending(editor_document_text(ev->doc)) == EDITOR_LINE_CRLF
        ? "CRLF" : "LF";
    if (ide->status_eol_lbl) wui_tk_label_set_text(ide->status_eol_lbl, eol);
}

/* Repository and diagnostic changes have their own notifications. A diff
 * can change languages as the caret crosses a file boundary. */
void wsap_ide_update_editor_status(wsap_ide *ide)
{
    if (!ide || !ide->status_right) return;
    wsap_tab *tab = wsap_ide_active_tab(ide);
    wsap_editor_view *ev = wsap_ide_active_editor(ide);
    if (!ev || !ev->doc || tab->diff_view) {
        wsap_ide_update_statusbar(ide);
        return;
    }
    uint32_t line = 0;
    uint64_t col = 0;
    editor_text_locate(editor_document_text(ev->doc), wsap_editor_view_caret_offset(ev), &line, &col);
    update_position(ide, ev, line, col);
    if (ide->settings.vim_mode) wsap_ide_sync_vim_statusbar(ide);
}

static enum wsap_lsp_state live_lsp_state(const wsap_ide *ide, const char *name, char *detail, size_t size);

/* Shows the servers of the active file. */
static void update_status_lsp(wsap_ide *ide, const wsap_editor_view *ev)
{
    const char *lang = ide->settings.lsp_enabled && ev && ev->syntax ? lsp_lang_id(wsap_syntax_lang(ev->syntax)) : NULL;
    size_t count, used = 0, tip_used = 0;
    const wsap_lsp_server_spec *servers = wsap_lsp_servers(&count);
    char text[160] = "", tip[1024] = "";
    bool failed = false;
    for (size_t i = 0; lang && i < count; ++i) {
        char detail[400];
        const char *name = servers[i].command;
        if (strcmp(servers[i].language, lang)) continue;
        enum wsap_lsp_state state = live_lsp_state(ide, name, detail, sizeof(detail));
        if (state < WSAP_LSP_STARTING) continue;
        failed |= state == WSAP_LSP_FAILED;
        int wrote = snprintf(text + used, sizeof(text) - used, "%s%s%s", used ? ", " : "", name,
                             state == WSAP_LSP_FAILED ? " failed" : state == WSAP_LSP_STARTING ? "…" : "");
        if (wrote > 0 && used + (size_t)wrote < sizeof(text)) used += (size_t)wrote;
        wrote = snprintf(tip + tip_used, sizeof(tip) - tip_used, "%s: %s · %s\n", name,
                         wsap_lsp_state_label(state), detail);
        if (wrote > 0 && tip_used + (size_t)wrote < sizeof(tip)) tip_used += (size_t)wrote;
    }
    ide->status_has_lsp = used > 0u;
    wui_tk_widget_set_hidden(ide->status_lsp_btn, !used);
    if (!used) return;
    snprintf(tip + tip_used, sizeof(tip) - tip_used, "Configure Language Servers");
    wui_tk_label_set_text(ide->status_lsp_lbl, text);
    wui_tk_widget_set_tooltip(ide->status_lsp_btn, tip);
    wui_tk_widget_set_class(ide->status_lsp_btn, failed ? "ide-status-item failed" : "ide-status-item");
}

void wsap_ide_update_statusbar(wsap_ide *ide)
{
    if (!ide) return;
    sync_terminal_button(ide);
    if (!ide->status_left || !ide->status_right) return;
    char branch[256] = { 0 };
    if (ide->git && wsap_git_current_branch(ide->git, branch, sizeof(branch)) != WSAP_GIT_OK)
        snprintf(branch, sizeof(branch), "Switch Branch");
    wui_tk_widget_set_hidden(ide->status_branch_btn->parent, !ide->git);
    size_t errs = ide->problems.counts[EDITOR_SEVERITY_ERROR];
    size_t warns = ide->problems.counts[EDITOR_SEVERITY_WARNING];
    for (wsap_pane_node *leaf = wsap_pane_first_leaf(ide->pane_root); leaf; leaf = wsap_pane_next_leaf(leaf)) {
        for (size_t ti = 0u; ti < leaf->pane->tab_count; ti++) {
            wsap_tab *t = leaf->pane->tabs[ti];
            if (!t) continue;
            sync_tab_modified(ide, t);
            if (!t->editor || !t->editor->diagnostics) continue;
            errs += editor_diagnostics_count_severity(t->editor->diagnostics, EDITOR_SEVERITY_ERROR);
            warns += editor_diagnostics_count_severity(t->editor->diagnostics, EDITOR_SEVERITY_WARNING);
        }
    }
    wsap_editor_view *ev = wsap_ide_active_editor(ide);
    update_status_lsp(ide, ev);
    wui_tk_label_set_text(ide->status_branch, branch);
    wui_tk_label_set_textf(ide->status_errors, "%zu", errs);
    wui_tk_label_set_textf(ide->status_warnings, "%zu", warns);
    wui_tk_label_set_text(ide->status_message, ide->last_status_msg);
    wui_tk_widget_set_hidden(wui_tk_label_widget(ide->status_message), !ide->last_status_msg[0]);
    char left_tip[512];
    if (ide->git) {
        snprintf(left_tip, sizeof(left_tip), "Switch Branch (%s)", branch);
        wui_tk_widget_set_tooltip(ide->status_branch_btn, left_tip);
        wui_tk_widget_set_accessible_name(ide->status_branch_btn, left_tip);
    }
    snprintf(left_tip, sizeof(left_tip), "Errors: %zu • Warnings: %zu — Open Diagnostics%s%s",
             errs, warns, ide->last_status_msg[0] ? "\n" : "", ide->last_status_msg);
    wui_tk_widget_set_tooltip(ide->status_left, left_tip);
    wui_tk_widget_set_accessible_name(ide->status_left, left_tip);

    if (ev && ev->doc) {
        ide->status_has_editor = true;
        uint32_t line = 0u;
        uint64_t col = 0u;
        editor_text_locate(editor_document_text(ev->doc), wsap_editor_view_caret_offset(ev), &line, &col);
        const char *lang = wsap_lang_name(wsap_syntax_lang(ev->syntax));
        const wsap_tab *shown = wsap_ide_active_tab(ide);
        if (shown->diff_view) {
            const struct wsap_diff_file *file = wsap_diff_view_position(shown->diff_view, &line);
            lang = wsap_lang_name(file ? wsap_lang_detect(file->paths[1], NULL) : WSAP_LANG_PLAIN);
            /* Zero marks a row that is not a line of a file. */
            line = line ? line - 1u : 0u;
        }
        char lang_buf[128];
        if (strcmp(lang, "Python") == 0) {
            const char *venv = wsap_ide_active_python_venv(ide);
            if (venv && venv[0]) {
                const char *slash = strrchr(venv, '/');
                const char *vname = (slash && slash[1]) ? slash + 1 : venv;
                snprintf(lang_buf, sizeof(lang_buf), "Python (%s)", vname);
            } else {
                snprintf(lang_buf, sizeof(lang_buf), "Python (system)");
            }
            lang = lang_buf;
        }
        const char *enc = editor_encoding_name(editor_document_encoding(ev->doc).encoding);
        uint32_t tab_sz = ev->tab_size ? ev->tab_size : (ide->settings.tab_size ? ide->settings.tab_size : 4u);

        update_position(ide, ev, line, col);
        if (ide->status_indent_lbl) {
            char ind_buf[32];
            snprintf(ind_buf, sizeof(ind_buf), "%s: %u",
                     ev->soft_tabs ? "Spaces" : "Tabs", tab_sz);
            wui_tk_label_set_text(ide->status_indent_lbl, ind_buf);
        }
        if (ide->status_indent_btn) wui_tk_widget_set_hidden(ide->status_indent_btn, false);
        if (ide->status_enc_lbl) wui_tk_label_set_text(ide->status_enc_lbl, enc ? enc : "UTF-8");
        if (ide->status_enc_btn) wui_tk_widget_set_hidden(ide->status_enc_btn, false);
        if (ide->status_lang_lbl) wui_tk_label_set_text(ide->status_lang_lbl, lang);
        if (ide->status_lang_btn) wui_tk_widget_set_hidden(ide->status_lang_btn, false);
        bool large = editor_document_large_file(ev->doc);
        if (ide->status_wrap_lbl) {
            wui_tk_label_set_text(ide->status_wrap_lbl, large ? "Large file (read-only)" :
                                  ev->soft_wrap ? "Wrap" : "NoWrap");
        }
        if (ide->status_wrap_btn) {
            wui_tk_widget_set_tooltip(ide->status_wrap_btn, large ? "Enable editing" : "Toggle Soft Wrap");
            wui_tk_widget_set_class(ide->status_wrap_btn,
                                    ev->soft_wrap ? "ide-status-item active" : "ide-status-item");
            wui_tk_widget_set_hidden(ide->status_wrap_btn, false);
        }
        if (ide->status_vim_btn) {
            wsap_ide_sync_vim_statusbar(ide);
            wui_tk_widget_set_class(ide->status_vim_btn,
                                    ide->settings.vim_mode ? "ide-status-item active" : "ide-status-item");
            wui_tk_widget_set_hidden(ide->status_vim_btn, false);
        }
        if (ide->status_theme_btn) wui_tk_widget_set_hidden(ide->status_theme_btn, true);
    } else {
        ide->status_has_editor = false;
        if (ide->status_pos_btn) wui_tk_widget_set_hidden(ide->status_pos_btn, true);
        if (ide->status_cursors_btn) wui_tk_widget_set_hidden(ide->status_cursors_btn, true);
        if (ide->status_indent_btn) wui_tk_widget_set_hidden(ide->status_indent_btn, true);
        if (ide->status_enc_btn) wui_tk_widget_set_hidden(ide->status_enc_btn, true);
        if (ide->status_eol_btn) wui_tk_widget_set_hidden(ide->status_eol_btn, true);
        if (ide->status_lang_btn) wui_tk_widget_set_hidden(ide->status_lang_btn, true);
        if (ide->status_wrap_btn) wui_tk_widget_set_hidden(ide->status_wrap_btn, true);
        if (ide->status_vim_btn) {
            wui_tk_widget_set_class(ide->status_vim_btn,
                                    ide->settings.vim_mode ? "ide-status-item active" : "ide-status-item");
            wui_tk_widget_set_hidden(ide->status_vim_btn, !ide->settings.vim_mode);
        }
        if (ide->status_theme_btn) wui_tk_widget_set_hidden(ide->status_theme_btn, false);
    }
    wsap_ide_sync_statusbar_width(ide, ide->chrome_width);
    wui_tk_label_set_text(ide->status_right, ide->theme ? ide->theme->name : "One Dark");
}

static bool editor_on_key_cb(void *ud, wsap_editor_view *ev, const wui_tk_key_event *key)
{
    (void)ev;
    wsap_ide *ide = ud;
    ide->focus_part = WSAP_FOCUS_EDITOR;
    return wsap_ide_handle_key(ide, key);
}

static void editor_on_change_cb(void *ud, wsap_editor_view *ev)
{
    wsap_ide *ide = ud;
    if (ide->blame_status_line && ev == wsap_ide_active_editor(ide))
        wsap_ide_show_toast(ide, NULL, NULL);
    if (ide->hover_req_ev == ev) ide->hover_req_ev = NULL;
    if (ide->dap_hover_ev == ev) {
        ide->dap_hover_ev = NULL;
        ide->dap_hover_pending = false;
    }
    if (ev->doc && editor_document_path(ev->doc)) {
        const char *lid = ev->syntax ? lsp_lang_id(wsap_syntax_lang(ev->syntax)) : NULL;
        wsap_lsp_pool_slot *slot = lsp_slot_for_file(ide, lid, editor_document_path(ev->doc));
        bool send_primary = slot && slot->primary && slot->initialized;
        bool send_aux = slot && slot->aux && slot->aux_initialized;
        if (send_primary || send_aux) {
            char *uri = wsap_lsp_path_to_uri(editor_document_path(ev->doc));
            if (uri) {
                const struct editor_text *text = editor_document_text(ev->doc);
                if (send_primary) wsap_lsp_did_change_text(slot->primary, uri, text);
                if (send_aux) wsap_lsp_did_change_text(slot->aux, uri, text);
                free(uri);
            }
        }
    }
    wsap_tab *tab = find_tab_for_editor(ide, ev);
    if (tab) {
        wsap_recovery_capture(ide, tab, false);
        discard_pending_diagnostics(tab, 0);
        expire_lsp_doc_features(tab);
        if (tab->preview_count && !ide->preview_due_ms)
            ide->preview_due_ms = (ide->window ? wui_tk_yasl_window_frame_time_ms(ide->window) : 0) + 150u;
        wsap_tab_refresh_blame(tab, ide->window ? wui_tk_yasl_window_frame_time_ms(ide->window) : 0);
        sync_tab_modified(ide, tab);
        schedule_lsp_doc_features(ide, tab, 250u);
    }
    wsap_buffer_search_changed(ide, ev);
    if (ev == wsap_ide_active_editor(ide)) {
        wsap_panels_outline_changed(ide);
        wsap_ide_update_editor_status(ide);
    }
}

static void editor_on_ctx_cb(void *ud, wsap_editor_view *ev, wui_tk_vec2i pos)
{
    (void)ev;
    wsap_panels_open_editor_context_menu((wsap_ide *)ud, pos);
}

static bool term_on_key_cb(void *ud, const wui_tk_key_event *key)
{
    wsap_ide *ide = ud;
    ide->focus_part = WSAP_FOCUS_TERMINAL;
    if ((key->mods & (WUI_TK_UI_MOD_CTRL | WUI_TK_UI_MOD_SUPER)) != 0u ||
        (key->mods == WUI_TK_UI_MOD_SHIFT && key->key == WUI_TK_UI_KEY_ENTER)) {
        return wsap_ide_handle_key(ide, key);
    }
    return false;
}

static wsap_lsp_client *lsp_client_for_editor(wsap_ide *ide, const wsap_editor_view *ev)
{
    if (!ide || !ev || !ev->syntax) return NULL;
    const char *lid = lsp_lang_id(wsap_syntax_lang(ev->syntax));
    wsap_lsp_pool_slot *slot = lsp_slot_for_file(ide, lid, editor_document_path(ev->doc));
    if (!slot) return NULL;
    if (slot->primary && slot->initialized) return slot->primary;
    if (slot->aux && slot->aux_initialized) return slot->aux;
    return NULL;
}

static wsap_lsp_doc_request lsp_doc_request(wsap_lsp_client *client,
                                             const wsap_editor_view *ev, int64_t id)
{
    if (id <= 0) return (wsap_lsp_doc_request){0};
    return (wsap_lsp_doc_request){
        .session_id = wsap_lsp_client_session_id(client),
        .id = id,
        .revision = editor_document_revision(ev->doc),
    };
}

static bool lsp_request_matches(const wsap_lsp_doc_request *request, const wsap_lsp_response *resp)
{
    return resp && resp->id > 0 && resp->session_id != 0 &&
           request->id == resp->id && request->session_id == resp->session_id;
}

static bool lsp_request_current(wsap_ide *ide, const wsap_editor_view *ev,
                                const wsap_lsp_doc_request *request)
{
    return ide->settings.lsp_enabled && ev && ev->doc && request->session_id &&
           request->revision == editor_document_revision(ev->doc) &&
           request->session_id == wsap_lsp_client_session_id(lsp_client_for_editor(ide, ev));
}

static bool is_uninformative_hover(const char *md)
{
    if (!md) return true;
    const char *p = md;
    const char *only_line = NULL;
    size_t only_len = 0u;
    size_t content_lines = 0u;

    while (*p) {
        const char *ls = p;
        while (*p && *p != '\n' && *p != '\r') p++;
        const char *le = p;
        if (*p == '\r') p++;
        if (*p == '\n') p++;

        while (ls < le && (*ls == ' ' || *ls == '\t')) ls++;
        while (le > ls && (le[-1] == ' ' || le[-1] == '\t')) le--;
        size_t len = (size_t)(le - ls);
        if (len == 0u || (len >= 3u && ls[0] == '`' && ls[1] == '`' && ls[2] == '`')) {
            continue;
        }
        content_lines++;
        if (content_lines > 1u) return false;
        only_line = ls;
        only_len = len;
    }
    if (content_lines == 0u) return true;
    return only_len == 7u && memcmp(only_line, "Unknown", 7u) == 0;
}

static void ide_auto_hover_cb(const wsap_lsp_response *resp, void *ud)
{
    wsap_ide *ide = ud;
    wsap_editor_view *ev = wsap_ide_active_editor(ide);
    if (!lsp_request_matches(&ide->hover_request, resp)) return;
    bool current = ev && ev == ide->hover_req_ev && ev->hover_has_sent &&
                   lsp_request_current(ide, ev, &ide->hover_request);
    ide->hover_req_ev = NULL;
    ide->hover_request = (wsap_lsp_doc_request){0};
    if (!current || resp->has_error || is_uninformative_hover(resp->hover.markdown)) {
        return;
    }
    if (ev->hover_word_start != ide->hover_req_ws ||
        ev->hover_word_end != ide->hover_req_we) {
        return;
    }
    wsap_editor_view_set_hover_popup(ev, NULL, resp->hover.markdown,
                                     ide->hover_req_line, ide->hover_req_col,
                                     ide->hover_req_ws, ide->hover_req_we, true);
}

static void dap_on_evaluate_cb(const char *expr, const char *result,
                               bool failed, void *ud)
{
    wsap_ide *ide = ud;
    if (!ide || !ide->dap_hover_pending || !expr) return;
    if (strcmp(expr, ide->dap_hover_expr) != 0) return;
    ide->dap_hover_pending = false;
    wsap_editor_view *ev = ide->dap_hover_ev;
    ide->dap_hover_ev = NULL;
    if (!ev || ev != wsap_ide_active_editor(ide) || !ev->hover_has_sent) return;
    bool expandable = false;
    if (!failed && ide->dap) {
        size_t vc = 0u;
        const wsap_dap_variable *vars = wsap_dap_variables(ide->dap, &vc);
        for (size_t i = 0u; i < vc; i++) {
            if (vars[i].name && strcmp(vars[i].name, expr) == 0 &&
                vars[i].variables_ref > 0) {
                expandable = true;
                break;
            }
        }
    }
    wsap_editor_view_show_debug_hover(ev, expr,
                                       failed ? "(unavailable)" : (result ? result : ""),
                                       expandable);
}

static void editor_on_hover_request_cb(void *ud, wsap_editor_view *ev,
                                       uint32_t line, uint32_t col, uint64_t off,
                                       uint64_t word_start, uint64_t word_end)
{
    wsap_ide *ide = ud;
    if (!ide || !ev || !ev->doc) return;
    ide->hover_req_ev = NULL;
    ide->hover_request = (wsap_lsp_doc_request){0};
    if (ide->dap && wsap_dap_get_state(ide->dap) == WSAP_DAP_STOPPED &&
        word_end > word_start && word_end - word_start < sizeof(ide->dap_hover_expr)) {
        char expr[sizeof(ide->dap_hover_expr)];
        uint64_t n = editor_text_copy(editor_document_text(ev->doc),
                                      word_start, word_end - word_start, expr);
        expr[n] = '\0';
        if (n > 0u) {
            int64_t frame_id = wsap_dap_frame_id(ide->dap);
            ide->dap_hover_pending = true;
            ide->dap_hover_ev = ev;
            memcpy(ide->dap_hover_expr, expr, (size_t)n + 1u);
            if (wsap_dap_evaluate(ide->dap, expr, frame_id)) {
                return;
            }
            ide->dap_hover_pending = false;
            ide->dap_hover_ev = NULL;
        }
    }
    if (!ide->settings.lsp_enabled) return;
    wsap_lsp_client *client = lsp_client_for_editor(ide, ev);
    const char *path = editor_document_path(ev->doc);
    if (!client || !path) return;
    char *uri = wsap_lsp_path_to_uri(path);
    if (!uri) return;
    wsap_lsp_position pos = { 0 };
    if (!lsp_pos_from_offset(editor_document_text(ev->doc), off, &pos)) {
        free(uri);
        return;
    }
    ide->hover_req_ev = ev;
    ide->hover_req_line = line;
    ide->hover_req_col = col;
    ide->hover_req_ws = word_start;
    ide->hover_req_we = word_end;
    int64_t id = wsap_lsp_hover(client, uri, pos, ide_auto_hover_cb, ide);
    ide->hover_request = lsp_doc_request(client, ev, id);
    free(uri);
}

static void editor_on_goto_def_cb(void *ud, wsap_editor_view *ev,
                                  uint32_t line, uint32_t col, uint64_t off)
{
    (void)line;
    (void)col;
    wsap_ide *ide = ud;
    if (!ide || !ev || !ev->doc) return;
    wsap_lsp_client *client = lsp_client_for_editor(ide, ev);
    const char *path = editor_document_path(ev->doc);
    if (!client || !path) return;
    char *uri = wsap_lsp_path_to_uri(path);
    if (!uri) return;
    wsap_lsp_position pos = { 0 };
    if (!lsp_pos_from_offset(editor_document_text(ev->doc), off, &pos)) {
        free(uri);
        return;
    }
    if (ev == wsap_ide_active_editor(ide))
        wsap_dispatch_definition_at(ide, client, uri, pos);
    free(uri);
}

static void editor_on_caret_line_cb(void *ud, wsap_editor_view *ev, uint32_t line)
{
    wsap_ide *ide = ud;
    if (ide->blame_status_line && ide->blame_status_line != (size_t)line + 1 &&
        ev == wsap_ide_active_editor(ide))
        wsap_ide_show_toast(ide, NULL, NULL);
    else if (ev == wsap_ide_active_editor(ide))
        wsap_ide_update_editor_status(ide);
}

static void editor_on_open_url_cb(void *ud, wsap_editor_view *ev, const char *url)
{
    (void)ev;
    wsap_ide *ide = ud;
    if (ide && !wsap_project_open_url(url)) {
        wsap_ide_show_toast(ide, "Could not open the link", NULL);
    }
}

static void editor_on_open_commit_diff_cb(void *ud, wsap_editor_view *ev, const char *hash)
{
    (void)ev;
    wsap_ide_open_commit(ud, hash);
}

static void graph_on_open_commit_cb(void *ud, const char *hash)
{
    wsap_ide_open_commit(ud, hash);
}

static void editor_on_completion_trigger_cb(void *ud, char trigger_char, bool explicit_req)
{
    wsap_dispatch_trigger_completion((wsap_ide *)ud, trigger_char, explicit_req);
}

static void editor_on_code_action_click_cb(void *ud)
{
    wsap_ide *ide = ud;
    if (!ide) return;
    wsap_dispatch_action(ide, WSAP_ACT_EDITOR_TOGGLE_CODE_ACTIONS, NULL);
}

static void write_and_close(wsap_ide *ide, wsap_tab *tab);
static bool prepare_inline_changes(wsap_ide *ide, wsap_editor_view *ev);

static void *grow_history(void *entries, size_t *capacity, size_t stride)
{
    if (*capacity > SIZE_MAX / (2 * stride)) return NULL;
    size_t cap = *capacity ? *capacity * 2 : 8;
    void *next = realloc(entries, cap * stride);
    if (next) *capacity = cap;
    return next;
}

/* Takes ownership of the entry's path and drops the forward history. */
static void nav_append(wsap_ide *ide, wsap_nav_entry entry)
{
    if (ide->nav_pos == ide->nav_capacity) {
        wsap_nav_entry *entries = grow_history(ide->nav_hist, &ide->nav_capacity, sizeof(*entries));
        if (!entries) {
            free(entry.path);
            return;
        }
        ide->nav_hist = entries;
    }
    for (size_t i = ide->nav_pos; i < ide->nav_count; ++i) free(ide->nav_hist[i].path);
    ide->nav_hist[ide->nav_pos++] = entry;
    ide->nav_count = ide->nav_pos;
}

static void nav_push(wsap_ide *ide, uint64_t tab_id, const char *path, uint32_t line, uint32_t col)
{
    if (ide->nav_pos) {
        const wsap_nav_entry *prev = &ide->nav_hist[ide->nav_pos - 1];
        if (prev->line == line && prev->col == col && prev->tab_id == tab_id &&
            (tab_id || (prev->path && !strcmp(prev->path, path)))) return;
    }
    char *copy = path ? strdup(path) : NULL;
    if (path && !copy) return;
    nav_append(ide, (wsap_nav_entry){ .tab_id = tab_id, .path = copy, .line = line, .col = col });
}

static bool nav_matches(const wsap_nav_entry *entry, const wsap_tab *tab)
{
    return entry->tab_id ? entry->tab_id == tab->id
                         : entry->path && tab->path && !strcmp(entry->path, tab->path);
}

/* Views without a file that Back and Forward can return to while they are open. */
static bool is_view_stop(wsap_item_kind kind)
{
    return kind == WSAP_ITEM_SEARCH_RESULTS || kind == WSAP_ITEM_GIT_GRAPH || kind == WSAP_ITEM_DIFF;
}

/* A history entry holds a one-based line and byte column. Movement within
 * a buffer updates its departure point without adding a stop per keystroke. */
static void nav_record(wsap_ide *ide, const wsap_tab *tab, uint64_t offset, bool departing)
{
    if (!tab || (!is_view_stop(tab->kind) && (!tab->path || !*tab->path) &&
                 (!tab->editor || !editor_document_modified(tab->editor->doc)))) return;
    uint32_t line = 0;
    uint64_t col = 0;
    if (tab->editor && tab->editor->doc) {
        if (!editor_text_locate(editor_document_text(tab->editor->doc), offset, &line, &col))
            return;
        line++;
        col++;
    }
    if (col > UINT32_MAX) col = UINT32_MAX;
    if (departing && ide->nav_pos) {
        wsap_nav_entry *current = &ide->nav_hist[ide->nav_pos - 1];
        if (nav_matches(current, tab)) {
            current->line = line;
            current->col = (uint32_t)col;
            return;
        }
    }
    nav_push(ide, tab->id, tab->path, line, (uint32_t)col);
}

static uint64_t tab_caret(const wsap_tab *tab)
{
    if (!tab || !tab->editor) return 0;
    const struct wsap_cursor *pc = wsap_cursors_primary_const(&tab->editor->cursors);
    return pc ? pc->head : 0;
}


/* Finds the change that covers a line of side, or whose removed lines are next
 * to it. Moves line to the other side if there is none. */
static const struct wsap_diff_block *change_at(const struct wsap_diff *diff, int side, uint32_t *line)
{
    const struct wsap_diff_file *file = diff->file_count ? diff->files : NULL;
    int64_t shift = 0;
    for (size_t i = 0; file && i < file->block_count; ++i) {
        const struct wsap_diff_block *block = &file->blocks[i];
        uint32_t start = block->start[side], count = block->count[side];
        if (count ? *line >= start && *line - start < count : *line == start || *line + 1u == start)
            return block;
        if (start < *line) shift += (int64_t)block->count[!side] - count;
    }
    int64_t mapped = (int64_t)*line + shift;
    if (mapped < 0) mapped = 0;
    else if (mapped > UINT32_MAX) mapped = UINT32_MAX;
    *line = (uint32_t)mapped;
    return NULL;
}

/* Runs do, dO, dp, du, or dU. The actions of the Git menu would change the
 * whole file outside a diff view, but these keys mean one change. */
static void change_hunk_at_caret(wsap_ide *ide, wsap_editor_view *ev, uint32_t key)
{
    wsap_tab *shown = wsap_ide_active_tab(ide);
    if (key == 'o' || (shown && shown->diff_view)) {
        wsap_dispatch_action(ide, key == 'o' ? WSAP_ACT_EDITOR_TOGGLE_SELECTED_DIFF_HUNKS
                                  : key == 'O' ? WSAP_ACT_GIT_TOGGLE_STAGED
                                  : key == 'p' ? WSAP_ACT_GIT_RESTORE
                                  : key == 'u' ? WSAP_ACT_GIT_STAGE_AND_NEXT
                                               : WSAP_ACT_GIT_UNSTAGE_AND_NEXT, NULL);
        return;
    }
    if (!ev || !ev->doc) return;
    uint32_t line = 0;
    editor_text_locate(editor_document_text(ev->doc), wsap_editor_view_caret_offset(ev), &line, NULL);
    if (key == 'p') {
        if (!prepare_inline_changes(ide, ev)) return;
        if (!wsap_editor_view_restore_change(ev, line))
            wsap_ide_show_toast(ide, "No change to restore on this line", NULL);
        return;
    }
    const char *path = wsap_editor_git_path(ev, wsap_git_workdir(ide->git));
    if (!path || editor_document_modified(ev->doc)) {
        wsap_ide_show_toast(ide, path ? "Save the file before you stage a change" : "No Git file to stage", NULL);
        return;
    }
    struct wsap_diff unstaged = {0}, staged = {0};
    wsap_git_err err = wsap_git_load_file_diff(ide->git, path, false, &unstaged);
    if (err == WSAP_GIT_OK) err = wsap_git_load_file_diff(ide->git, path, true, &staged);
    const char *message = NULL;
    /* The lines of the index differ from the lines of the file by the changes
     * that are not staged. */
    const struct wsap_diff_block *change = err == WSAP_GIT_OK ? change_at(&unstaged, 1, &line) : NULL;
    bool stage = key == 'u' || (key == 'O' && change);
    if (err == WSAP_GIT_OK && !stage) change = change ? NULL : change_at(&staged, 1, &line);
    if (err == WSAP_GIT_OK && !change) {
        message = stage ? "No unstaged change on this line" : "No staged change on this line";
    } else if (change) {
        err = stage && unstaged.files[0].untracked ? wsap_git_stage_file(ide->git, path)
            : stage ? wsap_git_stage_hunk(ide->git, path, change->hunk)
                    : wsap_git_unstage_hunk(ide->git, path, change->hunk);
    }
    if (err != WSAP_GIT_OK) {
        const char *detail = wsap_git_last_error(ide->git);
        message = detail && *detail ? detail : "Git could not change the index";
    }
    if (message) wsap_ide_show_toast(ide, message, NULL);
    wsap_diff_clear(&unstaged);
    wsap_diff_clear(&staged);
    if (message) return;
    wsap_panels_git_refresh(ide, WSAP_ACT_NONE);
    uint32_t next;
    editor_text_locate(editor_document_text(ev->doc), wsap_editor_view_caret_offset(ev), &line, NULL);
    if (key != 'O' && wsap_diff_hunks_next(&ev->diff_hunks, line, &next))
        wsap_dispatch_action(ide, WSAP_ACT_EDITOR_GO_TO_HUNK, NULL);
}

/* Opens the link or file at the caret, or the next one on its line. */
static void open_link_at_caret(wsap_ide *ide, wsap_editor_view *ev, bool url)
{
    const struct editor_text *text = editor_document_text(ev->doc);
    uint32_t row = 0;
    uint64_t column = 0;
    struct editor_line line;
    char bytes[8192];
    editor_text_locate(text, wsap_editor_view_caret_offset(ev), &row, &column);
    if (!editor_text_line(text, row, &line) || line.length >= sizeof(bytes)) return;
    bytes[editor_text_copy(text, line.start, line.length, bytes)] = '\0';
    char directory[PATH_MAX] = "";
    const char *path = editor_document_path(ev->doc);
    const char *slash = path ? strrchr(path, '/') : NULL;
    if (slash && (size_t)(slash - path) < sizeof(directory)) {
        memcpy(directory, path, (size_t)(slash - path));
        directory[slash - path] = '\0';
    }
    wsap_terminal_link link;
    for (size_t at = column; at < line.length; ++at) {
        if (!wsap_editor_link_parse(ide->project, *directory ? directory : NULL, bytes, at, &link)) continue;
        if (link.is_url != url) {
            at = link.end > at ? link.end - 1 : at;
            continue;
        }
        if (url) editor_on_open_url_cb(ide, ev, link.target);
        else if (!wsap_ide_open_file(ide, link.target, link.line, link.col))
            wsap_ide_show_toast(ide, "Could not open the file", NULL);
        return;
    }
    wsap_ide_show_toast(ide, url ? "No link at the cursor" : "No file with this name", NULL);
}

/* Runs the actions that a key or a command names. */
static void run_vim_command(wsap_ide *ide, const struct wsap_vim_result *result)
{
    char name[96];
    const char *at = result->text;
    while (at && *at) {
        size_t length = strcspn(at, " ");
        if (length < sizeof(name)) {
            memcpy(name, at, length);
            name[length] = '\0';
            wsap_action_id action = wsap_action_find(name);
            for (uint32_t i = 0; action != WSAP_ACT_NONE && i < result->arg && i < 1000u; ++i)
                wsap_dispatch_action(ide, action, result->args);
        }
        at += length + (at[length] == ' ');
    }
}

static void editor_on_vim_cmd_cb(void *ud, const struct wsap_vim_result *result, uint64_t origin)
{
    wsap_ide *ide = ud;
    enum wsap_vim_action_kind action = result->action;
    wsap_tab *tab = wsap_ide_active_tab(ide);
    if (!tab) return;
    size_t idx = ide->active_pane->active_index;
    if (tab->diff_view) {
        /* There is nothing to save, and Save As would write the rows of the view. */
        if (action == WSAP_VIM_ACT_WRITE) return;
        if (action == WSAP_VIM_ACT_WRITE_QUIT) action = WSAP_VIM_ACT_QUIT;
    }
    switch (action) {
    case WSAP_VIM_ACT_WRITE:
        (void)wsap_ide_save_tab(ide, tab, true);
        break;
    case WSAP_VIM_ACT_QUIT:
        wsap_ide_close_tab(ide, ide->active_pane, idx, false);
        break;
    case WSAP_VIM_ACT_WRITE_QUIT:
        write_and_close(ide, tab);
        break;
    case WSAP_VIM_ACT_FORCE_QUIT:
        wsap_ide_close_tab(ide, ide->active_pane, idx, true);
        break;
    case WSAP_VIM_ACT_ESCAPE:
        if (ide->active_pane->buffer_search_open)
            wsap_ide_pane_set_search_open(ide, ide->active_pane, false, false, false);
        else if (tab->editor && tab->editor->search_match_count)
            wsap_editor_view_set_matches(tab->editor, NULL, 0, 0);
        break;
    case WSAP_VIM_ACT_WORD_SEARCH:
    case WSAP_VIM_ACT_REPEAT_SEARCH:
    case WSAP_VIM_ACT_SEARCH:
        wsap_buffer_search_sync_vim(ide, action);
        /* fall through */
    case WSAP_VIM_ACT_GOTO_LINE:
    case WSAP_VIM_ACT_JUMP:
        if (tab_caret(tab) != origin) {
            nav_record(ide, tab, origin, true);
            nav_record(ide, tab, tab_caret(tab), false);
        }
        break;
    case WSAP_VIM_ACT_COMMAND: run_vim_command(ide, result); break;
    case WSAP_VIM_ACT_UNKNOWN: {
        char message[192];
        snprintf(message, sizeof(message), "Not an editor command: %s", result->text);
        wsap_ide_show_toast(ide, message, NULL);
        break;
    }
    case WSAP_VIM_ACT_TAB: {
        char index[16];
        snprintf(index, sizeof(index), "%u", result->arg - 1u);
        wsap_dispatch_action(ide, WSAP_ACT_PANE_ACTIVATE_ITEM, index);
        break;
    }
    case WSAP_VIM_ACT_HUNK: change_hunk_at_caret(ide, tab->editor, result->arg); break;
    case WSAP_VIM_ACT_OPEN_URL:
    case WSAP_VIM_ACT_OPEN_FILE:
        if (tab->editor) open_link_at_caret(ide, tab->editor, action == WSAP_VIM_ACT_OPEN_URL);
        break;
    default: break;
    }
}

static void sync_editor_settings(const wsap_ide *ide, wsap_editor_view *ev)
{
    const wsap_settings *s = &ide->settings;
    wsap_ide_sync_editor_vim(ide, ev);
    ev->tab_size = s->tab_size ? s->tab_size : 4u;
    ev->soft_tabs = s->soft_tabs;
    bool large = editor_document_large_file(ev->doc);
    ev->soft_wrap = s->soft_wrap && !large;
    ev->line_numbers = s->line_numbers;
    ev->show_inlay_hints = s->inlay_hints && !large;
    ev->show_whitespaces = s->show_whitespaces;
    ev->indent_guides = s->indent_guides;
    wsap_editor_view_set_show_minimap(ev, s->show_minimap);
    wui_tk_widget_invalidate_flags(&ev->widget, WUI_TK_WIDGET_INVALIDATE_LAYOUT |
                                               WUI_TK_WIDGET_INVALIDATE_PAINT);
}

static void editor_on_change_click_cb(void *ud, wsap_editor_view *ev, uint32_t line)
{
    wsap_ide_toggle_inline_change(ud, ev, line);
}

static void attach_editor_callbacks(wsap_ide *ide, wsap_editor_view *ev)
{
    wsap_editor_view_set_font(ev, ide->settings.buffer_font_family, ide->settings.buffer_font_size);
    ev->icon_cache = ide->icon_cache;
    ev->on_key = editor_on_key_cb;
    ev->on_change = editor_on_change_cb;
    ev->on_context_menu = editor_on_ctx_cb;
    ev->on_breakpoint_toggle = editor_breakpoints_changed;
    ev->on_hover_request = editor_on_hover_request_cb;
    ev->on_goto_def = editor_on_goto_def_cb;
    ev->on_open_commit_diff = editor_on_open_commit_diff_cb;
    ev->on_open_url = editor_on_open_url_cb;
    ev->on_caret_line_changed = editor_on_caret_line_cb;
    ev->on_change_click = editor_on_change_click_cb;
    ev->cb_ud = ide;
    ev->caret.window_inactive = &ide->window_inactive;
    wsap_editor_view_set_completion_trigger_cb(ev, editor_on_completion_trigger_cb, ide);
    wsap_editor_view_set_code_action_cb(ev, editor_on_code_action_click_cb, ide);
    wsap_editor_view_set_vim_cmd_cb(ev, editor_on_vim_cmd_cb, ide);
    sync_editor_settings(ide, ev);
}

static void sync_diff_settings(const wsap_ide *ide, struct wsap_diff_view *view)
{
    for (int side = 0; side < 2; ++side) sync_editor_settings(ide, wsap_diff_view_side(view, side));
    wsap_diff_view_sync(view, ide->settings.soft_wrap);
}

static bool is_file_tab(wsap_item_kind kind)
{
    return kind == WSAP_ITEM_EDITOR || kind == WSAP_ITEM_IMAGE || kind == WSAP_ITEM_NOTEBOOK;
}

/* Session restore builds a detached pane tree. Only an interactive open changes focus. */
static void set_diagnostic_alias(wsap_tab *tab)
{
    free(tab->diagnostic_alias);
    tab->diagnostic_alias = NULL;
    if (!tab->path) return;
    char *resolved = realpath(tab->path, NULL);
    if (resolved && strcmp(tab->path, resolved)) tab->diagnostic_alias = resolved;
    else free(resolved);
}

static const char *diagnostic_path(const wsap_tab *tab)
{
    return tab->diagnostic_alias ? tab->diagnostic_alias : tab->path;
}

static bool restore_file_report(const struct wsap_problem_report *report, void *data);

static wsap_tab *create_file_tab(wsap_ide *ide, const char *path)
{
    wsap_tab *tab = new_tab(ide);
    if (!tab) return NULL;
    tab->title = strdup(basename_of(path));
    tab->path = strdup(path);
    if (!tab->title || !tab->path) {
        tab_destroy(tab);
        return NULL;
    }

    if (has_ext_ci(path, ".png") || has_ext_ci(path, ".jpg") || has_ext_ci(path, ".jpeg") ||
        has_ext_ci(path, ".webp") || has_ext_ci(path, ".bmp") || has_ext_ci(path, ".ppm")) {
        tab->kind = WSAP_ITEM_IMAGE;
        tab->img_view = calloc(1u, sizeof(*tab->img_view));
        if (tab->img_view) {
            wsap_img_view_init(tab->img_view, path, false, ide->theme, ide->fonts);
        }
    } else if (has_ext_ci(path, ".ipynb")) {
        tab->kind = WSAP_ITEM_NOTEBOOK;
        tab->nb_view = calloc(1u, sizeof(*tab->nb_view));
        if (tab->nb_view) {
            wsap_notebook_view_init(tab->nb_view, path, ide->theme, ide->fonts,
                                    ide->settings.buffer_font_size);
        }
    } else {
        tab->kind = WSAP_ITEM_EDITOR;
        struct editor_document *doc = editor_document_create();
        if (!doc) {
            tab_destroy(tab);
            return NULL;
        }
        if (!editor_document_open(doc, path)) {
            editor_document_destroy(doc);
            tab_destroy(tab);
            return NULL;
        }
        wsap_editor_view *view = calloc(1u, sizeof(*view));
        if (!view || !wsap_editor_view_init(view, doc, true, ide->theme,
                                            ide->fonts, ide->settings.buffer_font_size)) {
            if (!view) editor_document_destroy(doc);
            free(view);
            tab_destroy(tab);
            return NULL;
        }
        tab->editor = view;
        set_diagnostic_alias(tab);
        attach_editor_callbacks(ide, tab->editor);
    }

    if (!tab_widget(tab)) {
        tab_destroy(tab);
        return NULL;
    }
    return tab;
}

static void refresh_git_panel(wsap_ide *ide)
{
    int dock = wsap_ide_dock_of_panel(ide, WSAP_PANEL_GIT);
    if (!wsap_dock_is_open(ide, dock) || ide->dock_active_panel[dock] != WSAP_PANEL_GIT) return;
    if (ide->dock_history_input && wsap_history_list_current(ide)) return;
    wsap_panels_rebuild_slot(ide, dock);
}

/* Pointer focus can change the active pane without rebuilding the pane tree. */
static void sync_active_tab(wsap_ide *ide)
{
    wsap_tab *tab = wsap_ide_active_tab(ide);
    if (tab && is_file_tab(tab->kind) && tab->path) tab->last_visit = ++ide->file_visit;
    if (tab && tab->commit_hash[0]) wsap_panels_git_reveal_commit(ide, tab->commit_hash);
    if (tab && tab->path && tab->path[0]) wsap_ide_reveal_path_in_tree(ide, tab->path, false);
    wsap_ide_refresh_git_for_active(ide);
    wsap_ide_ensure_lsp_for_active(ide);
    wsap_panels_rebuild_for(ide, WSAP_PANEL_OUTLINE);
    refresh_git_panel(ide);
    wsap_ide_refresh_active_diagnostics(ide);
    wsap_ide_update_title(ide);
    wsap_ide_update_statusbar(ide);
    wsap_ide_mark_session_dirty(ide);
}

static bool is_preview(wsap_item_kind kind)
{
    return kind == WSAP_ITEM_MARKDOWN || kind == WSAP_ITEM_SVG || kind == WSAP_ITEM_TABLE;
}

static void set_preview_text(wsap_tab *tab, const char *text, size_t len)
{
    if (tab->md_view) wsap_md_view_set_source(tab->md_view, text, len);
    if (tab->table_view) wsap_table_view_set_source(tab->table_view, text, len);
    if (tab->img_view) wsap_img_view_set_svg(tab->img_view, text, len);
}

static char *preview_text(wsap_ide *ide, const wsap_tab *source, size_t *len)
{
    const struct editor_text *text = editor_document_text(source->editor->doc);
    if (editor_text_length(text) > WSAP_VIEWER_MAX_BYTES) {
        wsap_ide_show_toast(ide, "This document is too large to preview.", NULL);
        return NULL;
    }
    return editor_text_dup(text, len);
}

static bool refresh_preview(wsap_ide *ide, wsap_tab *tab, wsap_tab *source)
{
    if (!source || !source->editor || !source->editor->doc) return false;
    uint64_t revision = editor_document_revision(source->editor->doc);
    if (tab->preview_source_id && revision == tab->preview_revision) return false;
    size_t len = 0;
    char *text = preview_text(ide, source, &len);
    set_preview_text(tab, text, len);
    free(text);
    if (!tab->preview_source_id) {
        tab->preview_source_id = source->id;
        source->preview_count++;
    }
    tab->preview_revision = revision;
    return true;
}

/* Session restore and Reopen Closed Tab can create the source and preview in
 * either order. Once connected, each preview follows its specific buffer. */
static void connect_previews(wsap_ide *ide, wsap_tab *added)
{
    if (!added->path || added->preview_source_id) return;
    bool editor = added->kind == WSAP_ITEM_EDITOR;
    if (!editor && !is_preview(added->kind)) return;
    for (wsap_pane_node *n = wsap_pane_first_leaf(ide->pane_root); n; n = wsap_pane_next_leaf(n)) {
        for (size_t i = 0; i < n->pane->tab_count; ++i) {
            wsap_tab *other = n->pane->tabs[i];
            wsap_tab *source = editor ? added : other;
            wsap_tab *preview = editor ? other : added;
            if (!is_preview(preview->kind) || preview->preview_source_id || !preview->path ||
                source->kind != WSAP_ITEM_EDITOR || !source->path || strcmp(source->path, preview->path))
                continue;
            refresh_preview(ide, preview, source);
            if (!editor) return;
        }
    }
}

static void disconnect_previews(wsap_ide *ide, wsap_tab *tab)
{
    if (tab->preview_source_id) {
        wsap_tab *source = wsap_ide_tab_by_id(ide, tab->preview_source_id, NULL, NULL);
        if (source && source->preview_count > 0u) source->preview_count--;
    }
    if (!tab->preview_count) return;
    size_t len = 0;
    char *text = tab->path ? editor_file_read_limited(tab->path, WSAP_VIEWER_MAX_BYTES, &len, NULL) : NULL;
    for (wsap_pane_node *n = wsap_pane_first_leaf(ide->pane_root); n; n = wsap_pane_next_leaf(n)) {
        for (size_t i = 0; i < n->pane->tab_count; ++i) {
            wsap_tab *preview = n->pane->tabs[i];
            if (preview->preview_source_id != tab->id) continue;
            preview->preview_source_id = 0;
            set_preview_text(preview, text, len);
        }
    }
    free(text);
}

static wsap_tab *show_new_tab(wsap_ide *ide, wsap_tab *tab)
{
    if (!tab || !pane_add_tab(ide->active_pane, tab)) {
        tab_destroy(tab);
        return NULL;
    }
    connect_previews(ide, tab);
    if (tab->kind == WSAP_ITEM_EDITOR &&
        wsap_problems_set_open(&ide->problems, diagnostic_path(tab), true, restore_file_report, tab))
        wsap_ide_refresh_diagnostics(ide);
    wsap_ide_activate_tab(ide, ide->active_pane, ide->active_pane->active_index);
    return tab;
}

static wsap_tab *open_file_tab(wsap_ide *ide, const char *path)
{
    if (!ide || !path || !path[0] || !ide->active_pane) return NULL;
    if (is_dir_path(path)) {
        wsap_ide_open_folder(ide, path);
        return NULL;
    }

    for (size_t i = 0u; i < ide->active_pane->tab_count; i++) {
        wsap_tab *existing = ide->active_pane->tabs[i];
        if (is_file_tab(existing->kind) && existing->path && !strcmp(existing->path, path)) {
            wsap_ide_activate_tab(ide, ide->active_pane, i);
            return existing;
        }
    }

    return show_new_tab(ide, create_file_tab(ide, path));
}

/* A relative launch argument and a subsequent project or LSP jump must
 * identify the same file. Resolve only the parent to preserve symlinks. */
static wsap_tab *file_tab_for_path(wsap_ide *ide, const char *path, bool detached)
{
    char *entry = wsap_path_absolute(path) ? NULL : wsap_project_absolute_entry_path(path);
    if (entry) path = entry;
    wsap_tab *tab = detached ? create_file_tab(ide, path) : open_file_tab(ide, path);
    free(entry);
    return tab;
}

static void record_jump(wsap_ide *ide, const wsap_tab *source, uint64_t origin, const wsap_tab *target)
{
    uint64_t end = tab_caret(target);
    if (!target || (source == target && origin == end)) return;
    nav_record(ide, source, origin, true);
    nav_record(ide, target, end, false);
}

/* The place a command opens a view from. */
struct view_origin {
    const wsap_tab *tab;
    uint64_t caret;
    bool git_panel;
};

static struct view_origin view_origin(const wsap_ide *ide)
{
    const wsap_tab *tab = wsap_ide_active_tab(ide);
    return (struct view_origin){ tab, tab_caret(tab), ide->focus_part == WSAP_FOCUS_GIT_PANEL };
}

/* Back from a view opened in the Git panel returns to the panel, and then to
 * the tab that was active before it. */
static void record_view(wsap_ide *ide, struct view_origin from, const wsap_tab *view)
{
    if (!view) return;
    if (!from.git_panel) {
        record_jump(ide, from.tab, from.caret, view);
        return;
    }
    wsap_nav_entry panel = { .git_panel = true, .git_tab = ide->git_tab };
    memcpy(panel.commit, ide->git_history_selected, sizeof(panel.commit));
    if (ide->nav_pos && ide->nav_hist[ide->nav_pos - 1].git_panel) {
        ide->nav_hist[ide->nav_pos - 1] = panel;
    } else {
        nav_record(ide, from.tab, from.caret, true);
        nav_append(ide, panel);
    }
    nav_record(ide, view, tab_caret(view), false);
}

static void reveal_editor_range(wsap_ide *ide, wsap_editor_view *ev, uint64_t start, uint64_t end)
{
    wsap_cursors_set(&ev->cursors, start, end);
    wsap_editor_view_normalize_carets(ev);
    wsap_editor_view_scroll_to_caret(ev);
    wui_tk_widget_invalidate_flags(&ev->widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
    wsap_ide_update_statusbar(ide);
}

static bool move_editor_caret(wsap_ide *ide, wsap_tab *tab, uint32_t line, uint32_t col,
                               const wsap_lsp_position *lsp_pos)
{
    wsap_editor_view *ev = tab ? tab->editor : NULL;
    if (!ev || !ev->doc || (!line && !lsp_pos)) return false;
    const struct editor_text *text = editor_document_text(ev->doc);
    uint64_t off;
    if (lsp_pos) {
        off = wsap_lsp_byte_offset(text, *lsp_pos);
    } else {
        uint32_t count = editor_text_line_count(text);
        struct editor_line li;
        if (!count || !editor_text_line(text, (line > count ? count : line) - 1, &li)) return false;
        uint32_t byte = col ? col - 1 : 0;
        off = li.start + (byte < li.length ? byte : li.length);
    }
    reveal_editor_range(ide, ev, off, off);
    return true;
}

bool wsap_ide_jump_to(wsap_ide *ide, uint32_t line, uint32_t col)
{
    wsap_tab *tab = wsap_ide_active_tab(ide);
    uint64_t origin = tab_caret(tab);
    if (!move_editor_caret(ide, tab, line, col, NULL)) return false;
    record_jump(ide, tab, origin, tab);
    wsap_ide_focus_active_content(ide);
    return true;
}

static wsap_tab *open_file_at(wsap_ide *ide, const char *path, uint32_t line, uint32_t col,
                              const wsap_lsp_position *lsp_pos, bool record)
{
    wsap_tab *source = wsap_ide_active_tab(ide);
    uint64_t origin = tab_caret(source);
    wsap_tab *target = file_tab_for_path(ide, path, false);
    if (!target) return NULL;
    move_editor_caret(ide, target, line, col, lsp_pos);
    if (record) record_jump(ide, source, origin, target);
    return target;
}

wsap_tab *wsap_ide_open_file(wsap_ide *ide, const char *path, uint32_t line, uint32_t col)
{
    return open_file_at(ide, path, line, col, NULL, true);
}

static bool search_hit_current(const struct editor_text *text, const wsap_project_search_hit *hit)
{
    uint64_t size = editor_text_length(text);
    struct editor_line line;
    if (hit->offset > size || hit->len > size - hit->offset || !hit->line || !hit->col ||
        !editor_text_line(text, hit->line - 1, &line) ||
        line.start + hit->col - 1 != hit->offset || hit->offset < hit->preview_offset) return false;
    size_t length = hit->preview ? strlen(hit->preview) : 0;
    /* A multiline or clipped match can extend beyond the saved line. */
    bool in_preview = length && hit->preview_offset <= length && hit->len <= length - hit->preview_offset;
    if (!in_preview && size > WSAP_SEARCH_MAX_FILE_BYTES) return false;
    char local[WSAP_SEARCH_PREVIEW_MAX], *heap;
    const char *bytes = editor_text_read(text, in_preview ? hit->offset - hit->preview_offset : 0,
                                         in_preview ? length : size, local, sizeof(local), &heap);
    bool current = bytes && (in_preview ? !memcmp(bytes, hit->preview, length)
                                        : editor_file_hash(bytes, (size_t)size) == hit->content_hash);
    free(heap);
    return current;
}

void wsap_ide_open_search_hit(wsap_ide *ide, const wsap_project_search_hit *hit)
{
    if (!ide || !hit || !hit->path) return;
    wsap_tab *source = wsap_ide_active_tab(ide);
    uint64_t origin = tab_caret(source);
    wsap_tab *tab = wsap_ide_find_editor_tab(ide, hit->path, NULL);
    if (tab) {
        wsap_pane *pane;
        size_t index;
        if (!wsap_ide_tab_by_id(ide, tab->id, &pane, &index)) return;
        wsap_ide_activate_tab(ide, pane, index);
    } else if (!is_dir_path(hit->path)) {
        tab = file_tab_for_path(ide, hit->path, false);
    }
    if (!tab) {
        wsap_ide_show_toast(ide, "Could not open the file for this match", NULL);
        return;
    }
    wsap_editor_view *ev = tab->editor;
    if (ev && search_hit_current(editor_document_text(ev->doc), hit)) {
        reveal_editor_range(ide, ev, hit->offset, hit->offset + hit->len);
    } else if (ev) {
        move_editor_caret(ide, tab, hit->line, hit->col, NULL);
        wsap_ide_show_toast(ide, "This match changed. Run the search again.", NULL);
    }
    record_jump(ide, source, origin, tab);
}

void wsap_ide_open_lsp_location(wsap_ide *ide, const char *path, wsap_lsp_position pos)
{
    open_file_at(ide, path, 0, 0, &pos, true);
}

static const char *selected_project_root(const wsap_ide *ide)
{
    const wsap_project_entry *entry = wsap_project_entry_get(ide->project, ide->project_selected);
    return wsap_project_root_path(ide->project, entry ? entry->root_index : 0u);
}

wsap_tab *wsap_ide_open_new_file(wsap_ide *ide)
{
    if (!ide || !ide->active_pane) return NULL;
    wsap_tab *tab = new_tab(ide);
    if (!tab) return NULL;
    tab->kind = WSAP_ITEM_EDITOR;
    tab->title = strdup("Untitled");
    /* Save All can prompt long after the user has switched projects. */
    const char *root = selected_project_root(ide);
    if (root) tab->untitled_root = strdup(root);
    wsap_editor_view *view = calloc(1u, sizeof(*view));
    if (!view || !wsap_editor_view_init(view, NULL, true, ide->theme,
                                        ide->fonts, ide->settings.buffer_font_size)) {
        free(view);
        tab_destroy(tab);
        return NULL;
    }
    tab->editor = view;
    attach_editor_callbacks(ide, tab->editor);
    return show_new_tab(ide, tab);
}

static void term_on_context_menu_cb(void *ud, wsap_terminal_view *tv, wui_tk_vec2i pos)
{
    wsap_ide *ide = ud;
    if (!ide || !tv) return;
    ide->focus_part = WSAP_FOCUS_TERMINAL;
    wsap_panels_open_terminal_context_menu(ide, tv, pos);
}

static void term_on_open_file_cb(void *ud, const char *path, uint32_t line, uint32_t col)
{
    wsap_ide *ide = ud;
    bool floating = wsap_is_float(ide->focused_dock);
    if (!wsap_ide_open_file(ide, path, line, col))
        wsap_ide_show_toast(ide, "Could not open the file", NULL);
    else if (floating)
        wsap_dock_raise(ide, -1);
}

static void term_on_open_url_cb(void *ud, const char *url)
{
    editor_on_open_url_cb(ud, NULL, url);
}

static void ide_term_wake_cb(void *ud)
{
    wsap_ide *ide = ud;
    if (!ide || !ide->term_wake_ready || ide->term_wake_wr < 0) return;
    if (atomic_exchange_explicit(&ide->term_wake_pending, 1, memory_order_seq_cst) == 0) {
#ifdef _WIN32
        SetEvent(LongToHandle(ide->term_wake_wr));
#else
        uint64_t one = 1u;
        ssize_t n;
        do {
            n = write(ide->term_wake_wr, &one, sizeof(one));
        } while (n < 0 && errno == EINTR);
        (void)n;
#endif
    }
}

static void attach_term_wake(wsap_ide *ide, struct wsap_term *term)
{
    if (ide && ide->term_wake_ready && term) {
        wsap_term_set_wake_cb(term, ide_term_wake_cb, ide);
    }
}

static void on_ide_term_wake(void *ud, int fd, short revents)
{
    (void)revents;
    wsap_ide *ide = ud;
#ifdef _WIN32
    ResetEvent(LongToHandle(fd));
#else
    char drain[64];
    for (;;) {
        ssize_t n = read(fd, drain, sizeof(drain));
        if (n > 0) continue;
        if (n < 0 && errno == EINTR) continue;
        break;
    }
#endif
    (void)atomic_exchange_explicit(&ide->term_wake_pending, 0, memory_order_seq_cst);
    if (wsap_ide_poll_terminals(ide) && ide->window) {
        wui_tk_yasl_window_redraw(ide->window);
    }
}

bool wsap_ide_attach_term_wake(wsap_ide *ide, struct yasl_loop *loop)
{
    if (!ide || !loop) return false;
    if (ide->term_wake_ready) return true;
    int wr = -1;
    int rd = wui_tk_platform_eventfd(&wr);
    if (rd < 0) return false;
    int watch = yasl_loop_add_fd(loop, rd, POLLIN, on_ide_term_wake, ide);
    if (watch <= 0) {
        wui_tk_proc_eventfd_close(rd, wr);
        return false;
    }
    ide->loop = loop;
    ide->term_wake_rd = rd;
    ide->term_wake_wr = wr;
    ide->term_wake_watch = watch;
    ide->term_wake_ready = true;
    atomic_store_explicit(&ide->term_wake_pending, 0, memory_order_seq_cst);

    for (size_t i = 0u; i < ide->dock_term_count; i++) {
        attach_term_wake(ide, ide->dock_terms[i].term);
        attach_term_wake(ide, ide->dock_terms[i].split_term);
    }
    for (wsap_pane_node *leaf = wsap_pane_first_leaf(ide->pane_root); leaf; leaf = wsap_pane_next_leaf(leaf)) {
        for (size_t ti = 0u; ti < leaf->pane->tab_count; ti++) {
            attach_term_wake(ide, leaf->pane->tabs[ti]->term);
        }
    }
    return true;
}

/* The font session holds the hinting and antialiasing of all text and the family
 * of the terminal grid. Scene text uses per-view styles and keeps its own family. */
static void sync_font_session(wsap_ide *ide)
{
    wui_tk_font_settings cfg;
    if (!ide->fonts || wui_tk_font_get_settings(ide->fonts, &cfg) != WUI_TK_OK) return;
    const char *name = ide->settings.terminal_font_family;
    cfg.cell_family = name && *name && strcmp(name, "monospace") ? name : NULL;
    wui_tk_font_hint_style hinting = cfg.hinting;
    wui_tk_font_aa_mode antialias = cfg.antialias;
    cfg.hinting = wsap_font_hint_style(ide->settings.font_hinting);
    cfg.antialias = wsap_font_aa_mode(ide->settings.font_antialiasing);
    if (wui_tk_font_set_settings(ide->fonts, &cfg) != WUI_TK_OK) {
        wsap_ide_show_toast(ide, "Could not change the terminal font", NULL);
        return;
    }
    if (cfg.hinting == hinting && cfg.antialias == antialias) return;
    /* A window redraws only where its scene differs. These settings change the
     * glyphs but can leave the scene equal. */
    for (int i = -1; i < WSAP_PANEL_COUNT; i++) {
        wui_tk_yasl_window *window = i < 0 ? ide->window : ide->floating[i].window;
        wui_tk_yasl_window_repaint_all(window);
        wui_tk_yasl_window_redraw(window);
    }
}

static void sync_pane_fonts(wsap_pane_node *node, const wsap_settings *settings)
{
    for (size_t i = 0; i < node->pane->tab_count; i++) {
        wsap_tab *tab = node->pane->tabs[i];
        wsap_editor_view_set_font(tab->editor, settings->buffer_font_family,
                                  settings->buffer_font_size);
        for (int side = 0; tab->diff_view && side < 2; ++side)
            wsap_editor_view_set_font(wsap_diff_view_side(tab->diff_view, side),
                                      settings->buffer_font_family, settings->buffer_font_size);
        wsap_terminal_view_set_font(tab->term_view, settings->terminal_font_family,
                                    settings->terminal_font_size);
        /* These previews also take their text size from the buffer setting. */
        float *preview_size = NULL;
        if (tab->md_view) preview_size = &tab->md_view->font_size_px;
        else if (tab->table_view) preview_size = &tab->table_view->font_size_px;
        else if (tab->nb_view) preview_size = &tab->nb_view->font_size_px;
        else if (tab->graph_view) preview_size = &tab->graph_view->font_size_px;
        if (preview_size && *preview_size != settings->buffer_font_size) {
            *preview_size = settings->buffer_font_size;
            wui_tk_widget_invalidate_flags(tab_widget(tab), WUI_TK_WIDGET_INVALIDATE_LAYOUT |
                                                            WUI_TK_WIDGET_INVALIDATE_PAINT);
        }
    }
}

void wsap_ide_sync_fonts(wsap_ide *ide)
{
    if (!ide) return;
    sync_font_session(ide);
    for (wsap_pane_node *n = wsap_pane_first_leaf(ide->pane_root); n; n = wsap_pane_next_leaf(n))
        sync_pane_fonts(n, &ide->settings);
    for (size_t i = 0; i < ide->dock_term_count; i++) {
        wsap_terminal_view_set_font(ide->dock_terms[i].view, ide->settings.terminal_font_family,
                                    ide->settings.terminal_font_size);
        wsap_terminal_view_set_font(ide->dock_terms[i].split_view, ide->settings.terminal_font_family,
                                    ide->settings.terminal_font_size);
    }
    if (ide->window) wui_tk_yasl_window_redraw(ide->window);
}

void wsap_ide_sync_settings(wsap_ide *ide)
{
    if (!ide) return;
    for (wsap_pane_node *n = wsap_pane_first_leaf(ide->pane_root); n; n = wsap_pane_next_leaf(n)) {
        for (size_t i = 0; i < n->pane->tab_count; i++) {
            wsap_tab *tab = n->pane->tabs[i];
            wsap_editor_view *ev = tab->editor;
            if (!ev) continue;
            if (tab->diff_view) {
                sync_diff_settings(ide, tab->diff_view);
                continue;
            }
            if (!ide->settings.inlay_hints) {
                tab->inlay_request = (wsap_lsp_doc_request){0};
                wsap_inlay_hints_clear(&ev->inlay_hints);
            } else if (!ev->show_inlay_hints) {
                schedule_lsp_doc_features(ide, tab, 0);
            }
            sync_editor_settings(ide, ev);
        }
    }
    wsap_ide_sync_fonts(ide);
    wsap_panels_refresh_settings(ide);
    wsap_ide_update_statusbar(ide);
}

static void init_terminal_view(wsap_ide *ide, wsap_terminal_view *view, struct wsap_term *term)
{
    sync_font_session(ide);
    float size = ide->settings.terminal_font_size;
    wsap_terminal_view_init(view, term, ide->theme, ide->fonts, size);
    view->icon_cache = ide->icon_cache;
    wsap_terminal_view_set_font(view, ide->settings.terminal_font_family, size);
    view->on_key = term_on_key_cb;
    view->on_context_menu = term_on_context_menu_cb;
    view->cb_ud = ide;
    view->project = ide->project;
    view->on_open_url = term_on_open_url_cb;
    wsap_terminal_view_set_open_file_cb(view, term_on_open_file_cb, ide);
    view->caret.window_inactive = &ide->window_inactive;
}

static wsap_tab *open_terminal_tab_spec(wsap_ide *ide, const char *cmd,
                                        const char *const *argv,
                                        const char *const *env,
                                        const char *title, const char *cwd)
{
    if (!ide || !ide->active_pane) return NULL;
    wsap_tab *tab = new_tab(ide);
    if (!tab) return NULL;
    tab->kind = WSAP_ITEM_TERMINAL;
    tab->title = strdup(title && title[0] ? title : "Terminal");
    if ((!cwd || !cwd[0]) && ide->project && wsap_project_root_count(ide->project))
        cwd = wsap_project_root_path(ide->project, 0u);
    if (argv)
        tab->term = wsap_term_create_program(100, 28, cwd, tab->title, argv, env);
    else
        tab->term = wsap_term_create_shell(100, 28, cwd, cmd, tab->title, env);
    if (!tab->term) {
        tab_destroy(tab);
        return NULL;
    }
    wsap_terminal_view *tv = calloc(1u, sizeof(*tv));
    if (!tv) {
        tab_destroy(tab);
        return NULL;
    }
    attach_term_wake(ide, tab->term);
    init_terminal_view(ide, tv, tab->term);
    tab->term_view = tv;
    return show_new_tab(ide, tab);
}

static wsap_tab *open_terminal_tab_at(wsap_ide *ide, const char *cmd, const char *title,
                                      const char *cwd)
{
    return open_terminal_tab_spec(ide, cmd, NULL, NULL, title, cwd);
}

wsap_tab *wsap_ide_open_terminal_tab(wsap_ide *ide, const char *cmd, const char *title)
{
    return open_terminal_tab_at(ide, cmd, title, NULL);
}

static bool dock_has_focus(const wsap_ide *ide, int dock)
{
    if (wsap_is_float(ide->focused_dock)) return ide->focused_dock == dock;
    const wui_tk_widget *root = dock_widget_for(ide, dock);
    const wui_tk_widget *focus = wui_tk_surface_focused(wui_tk_widget_surface(root));
    if (!focus) return ide->focused_dock == dock;
    for (const wui_tk_widget *w = focus; w; w = w->parent) {
        if (w == root) return true;
    }
    return false;
}

static void apply_dock_layout(wsap_ide *ide, bool rebuild_all, bool select_left_panel)
{
    bool changed_panel = select_left_panel && select_configured_left_panel(ide);
    for (int d = 0; d < WSAP_DOCK_COUNT; ++d) {
        if (!ide->dock_panel_count[d]) *dock_open_flag(ide, d) = false;
        bool open = wsap_dock_is_open(ide, d);
        bool focused = dock_has_focus(ide, d);
        bool rebuild = (d == WSAP_DOCK_LEFT && changed_panel) ||
                       (open && wui_tk_widget_is_hidden(dock_widget_for(ide, d)));
        if (!open && focused) wsap_ide_focus_active_content(ide);
        settle_dock(ide, d);
        if (rebuild && !rebuild_all) {
            wsap_panels_rebuild_slot(ide, d);
            if (open && focused) wsap_ide_refocus_dock(ide, d);
        }
    }
    wsap_ide_sync_dock_sizes(ide);
    if (rebuild_all) wsap_panels_rebuild_all(ide);
    wsap_panels_refresh_layout_settings(ide);
    sync_terminal_button(ide);
}

void wsap_ide_sync_dock_settings(wsap_ide *ide, bool select_left_panel)
{
    if (!ide) return;
    apply_dock_layout(ide, false, select_left_panel);
    wsap_ide_mark_session_dirty(ide);
    if (ide->window) wui_tk_yasl_ui_relayout(ide->window);
}

void wsap_ide_set_zoom(wsap_ide *ide, bool zoomed)
{
    if (!ide || ide->zoomed == zoomed) return;
    if (zoomed) {
        for (int d = 0; d < WSAP_DOCK_COUNT; ++d) {
            if (dock_has_focus(ide, d)) {
                wsap_ide_focus_active_content(ide);
                break;
            }
        }
    }
    ide->zoomed = zoomed;
    for (int d = 0; d < WSAP_DOCK_COUNT; ++d) {
        bool open = wsap_dock_is_open(ide, d);
        wui_tk_widget_set_hidden(dock_widget_for(ide, d), !open);
        if (open && ide->dock_active_panel[d] == WSAP_PANEL_TERMINAL && !ide->dock_term_count)
            wsap_panels_rebuild_slot(ide, d);
    }
    sync_terminal_button(ide);
    if (ide->window) wui_tk_yasl_ui_relayout(ide->window);
}

void wsap_ide_close_dock(wsap_ide *ide, int dock)
{
    if (ide && wsap_is_float(dock) && ide->dock_panel_count[dock]) {
        wsap_ide_toggle_float(ide, ide->dock_active_panel[dock], true);
        return;
    }
    bool *open = dock_open_flag(ide, dock);
    if (!open || !*open) return;
    bool focused = dock_has_focus(ide, dock);
    *open = false;
    wui_tk_widget_set_hidden(dock_widget_for(ide, dock), true);
    if (focused) wsap_ide_focus_active_content(ide);
    wsap_panels_refresh_layout_settings(ide);
    wsap_ide_update_statusbar(ide);
    wsap_ide_mark_session_dirty(ide);
}

void wsap_ide_set_dock_open(wsap_ide *ide, int dock, bool open)
{
    if (!dock_open_flag(ide, dock)) return;
    if (!open) {
        wsap_ide_close_dock(ide, dock);
    } else if (ide->dock_panel_count[dock]) {
        if (!wsap_dock_is_open(ide, dock))
            wsap_ide_activate_dock_panel(ide, ide->dock_active_panel[dock]);
    } else {
        for (int d = WSAP_DOCK_COUNT; d < WSAP_DOCK_CAP; d++) {
            if (ide->dock_panel_count[d] && ide->floating[d - WSAP_DOCK_COUNT].home == dock) {
                if (wsap_ide_toggle_float(ide, ide->dock_active_panel[d], true)) return;
                break;
            }
        }
        /* A dock whose tools all moved to other edges cannot reopen empty. */
        wsap_panels_refresh_layout_settings(ide);
    }
}

void wsap_ide_toggle_dock(wsap_ide *ide, int dock)
{
    wsap_ide_set_dock_open(ide, dock, !wsap_dock_is_open(ide, dock));
}

void wsap_ide_activate_dock_panel(wsap_ide *ide, wsap_dock_panel_id panel_id)
{
    if (!ide) return;
    int dock = -1;
    if (!find_dock_panel(ide, panel_id, &dock, NULL)) return;
    bool switching = ide->dock_active_panel[dock] != panel_id;
    bool refocus = switching && ide->modal_kind == WSAP_MODAL_NONE && dock_has_focus(ide, dock);
    if (refocus) wsap_ide_cancel_chord(ide);
    ide->dock_active_panel[dock] = panel_id;
    bool *open = dock_open_flag(ide, dock);
    bool opening = open && !*open;
    if (open) {
        *open = true;
        wsap_ide_set_zoom(ide, false);
    }
    ide->active_dock = dock;
    wui_tk_widget_set_hidden(dock_widget_for(ide, dock), false);
    wsap_panels_rebuild_slot(ide, dock);
    if (refocus) wsap_ide_refocus_dock(ide, dock);
    if (opening) wsap_panels_refresh_layout_settings(ide);
    sync_terminal_button(ide);
    wsap_ide_mark_session_dirty(ide);
}

static void set_dock_focus(wsap_ide *ide, int dock)
{
    if (ide->focused_dock != dock) wsap_ide_cancel_chord(ide);
    ide->focused_dock = ide->active_dock = dock;
    switch (ide->dock_active_panel[dock]) {
    case WSAP_PANEL_TERMINAL: ide->focus_part = WSAP_FOCUS_TERMINAL; break;
    case WSAP_PANEL_TESTS:
    case WSAP_PANEL_PYTHON:
    case WSAP_PANEL_DEBUG:
    case WSAP_PANEL_CONSOLE: ide->focus_part = WSAP_FOCUS_DEBUG_PANEL; break;
    case WSAP_PANEL_SEARCH: ide->focus_part = WSAP_FOCUS_SEARCH_PANEL; break;
    case WSAP_PANEL_GIT: ide->focus_part = WSAP_FOCUS_GIT_PANEL; break;
    case WSAP_PANEL_PROBLEMS:
    case WSAP_PANEL_DIAGNOSTICS: ide->focus_part = WSAP_FOCUS_DIAGNOSTICS; break;
    case WSAP_PANEL_CALL_HIERARCHY: ide->focus_part = WSAP_FOCUS_CALL_HIERARCHY; break;
    case WSAP_PANEL_OUTLINE: ide->focus_part = WSAP_FOCUS_OUTLINE_PANEL; break;
    default: ide->focus_part = WSAP_FOCUS_PROJECT_PANEL; break;
    }
}

bool wsap_ide_record_dock_focus(wsap_ide *ide, wui_tk_widget *widget)
{
    if (!ide || ide->modal_kind != WSAP_MODAL_NONE) return false;
    for (wui_tk_widget *w = widget; w && w != ide->ui_root; w = w->parent) {
        for (int dock = 0; dock < WSAP_DOCK_CAP; ++dock) {
            if (w == dock_widget_for(ide, dock) && wsap_dock_is_open(ide, dock)) {
                set_dock_focus(ide, dock);
                return true;
            }
        }
    }
    return false;
}

void wsap_ide_focus_dock_panel(wsap_ide *ide, wsap_dock_panel_id panel_id)
{
    int dock = wsap_ide_dock_of_panel(ide, panel_id);
    if (dock < 0) return;
    if (panel_id == WSAP_PANEL_TESTS && !ide->tests) wsap_python_find_tests(ide);
    wsap_ide_activate_dock_panel(ide, panel_id);
    wsap_ide_refocus_dock(ide, dock);
}

void wsap_ide_refocus_dock(wsap_ide *ide, int dock)
{
    if (!wsap_dock_is_open(ide, dock)) return;
    wsap_dock_raise(ide, dock);
    set_dock_focus(ide, dock);

    wui_tk_widget *body = wsap_dock_body_for(ide, dock);
    wui_tk_widget *target = body ? body->last_child : NULL;
    switch (ide->dock_active_panel[dock]) {
    case WSAP_PANEL_FILES: {
        wui_tk_widget *tree = wsap_panels_project_tree(ide);
        if (tree) target = tree;
        break;
    }
    case WSAP_PANEL_TERMINAL:
        if (ide->dock_term_view) target = &ide->dock_term_view->widget;
        break;
    case WSAP_PANEL_DEBUG:
        if (ide->dock_watch_input) target = wui_tk_input_widget(ide->dock_watch_input);
        break;
    case WSAP_PANEL_TESTS:
        if (ide->dock_test_input) target = wui_tk_input_widget(ide->dock_test_input);
        break;
    case WSAP_PANEL_PYTHON:
        if (ide->console_count && ide->dock_python_input && wui_tk_input_widget(ide->dock_python_input)->parent)
            target = wui_tk_input_widget(ide->dock_python_input);
        break;
    case WSAP_PANEL_CONSOLE:
        if (ide->dock_console_input) target = wui_tk_input_widget(ide->dock_console_input);
        break;
    case WSAP_PANEL_SEARCH:
        if (ide->dock_search_input) target = wui_tk_input_widget(ide->dock_search_input);
        break;
    case WSAP_PANEL_GIT:
        if (ide->dock_commit_input) target = wui_tk_input_widget(ide->dock_commit_input);
        else if (ide->dock_history_input) target = wui_tk_input_widget(ide->dock_history_input);
        break;
    default: break;
    }
    wui_tk_widget_focus(target);
}

/* Transfer a contiguous group in one pass. Rebuild the source first so borrowed
 * terminal views and input references are detached before the destination mounts. */
void wsap_dock_transfer(wsap_ide *ide, wsap_dock_panel_id panel, bool group,
                        int dst, size_t index)
{
    int src;
    size_t first;
    if (!ide || dst < 0 || dst >= WSAP_DOCK_CAP ||
        (wsap_is_float(dst) && !wsap_dock_body_for(ide, dst)) ||
        !find_dock_panel(ide, panel, &src, &first)) return;
    size_t n = group ? ide->dock_panel_count[src] : 1u;
    bool move_focus = ide->focused_dock == dst ||
                      (ide->focused_dock == src && (group || ide->dock_active_panel[src] == panel));
    wui_tk_widget *field = move_focus && ide->dock_active_panel[src] == panel
        ? wsap_panels_focused_input(ide, wsap_dock_body_for(ide, src)) : NULL;
    if (group) first = 0u;
    if (src == dst && group) return;
    if (src != dst && ide->dock_panel_count[dst] + n > WSAP_DOCK_PANEL_MAX) return;
    wsap_dock_panel_id moved[WSAP_DOCK_PANEL_MAX];
    wsap_dock_panel_id *from = ide->dock_panels[src], *to = ide->dock_panels[dst];
    memcpy(moved, from + first, n * sizeof(*from));
    ide->dock_panel_count[src] -= n;
    size_t remain = ide->dock_panel_count[src];
    memmove(from + first, from + first + n, (remain - first) * sizeof(*from));
    if (src == dst && index > first) index--;
    size_t count = ide->dock_panel_count[dst];
    if (index > count) index = count;
    memmove(to + index + n, to + index, (count - index) * sizeof(*to));
    memcpy(to + index, moved, n * sizeof(*to));
    ide->dock_panel_count[dst] += n;
    if (src != dst) {
        if (!remain) {
            bool *open = dock_open_flag(ide, src);
            if (open) {
                *open = false;
                wui_tk_widget_set_hidden(dock_widget_for(ide, src), true);
                wsap_panels_refresh_layout_settings(ide);
            }
        } else if (ide->dock_active_panel[src] == panel) {
            ide->dock_active_panel[src] = from[first < remain ? first : remain - 1u];
        }
        wsap_panels_rebuild_slot(ide, src);
    }
    if (wsap_is_float(dst) || move_focus)
        wsap_ide_focus_dock_panel(ide, panel);
    else wsap_ide_activate_dock_panel(ide, panel);
    if (field && wui_tk_widget_surface(field)) wui_tk_widget_focus(field);
    if (ide->window) wui_tk_yasl_window_redraw(ide->window);
}

void wsap_ide_move_dock_panel(wsap_ide *ide, wsap_dock_panel_id panel,
                              int dst, size_t index)
{
    wsap_dock_transfer(ide, panel, false, dst, index);
}

static bool reserve_dock_terminal(wsap_ide *ide)
{
    if (ide->dock_term_count < ide->dock_term_cap) return true;
    if (ide->dock_term_cap > SIZE_MAX / 2u / sizeof(*ide->dock_terms)) return false;
    size_t cap = ide->dock_term_cap ? ide->dock_term_cap * 2u : 4u;
    wsap_dock_terminal *grown = realloc(ide->dock_terms, cap * sizeof(*grown));
    if (!grown) return false;
    ide->dock_terms = grown;
    ide->dock_term_cap = cap;
    return true;
}

static wsap_terminal_view *add_dock_terminal(wsap_ide *ide, const char *cwd, bool focus,
                                              const char *title, const char *const *args,
                                              const char *const *env)
{
    if (!ide || !reserve_dock_terminal(ide)) return NULL;
    char label[64];
    if (!title) {
        snprintf(label, sizeof(label), "Terminal %zu", ide->dock_term_seq + 1u);
        title = label;
    }
    if (!cwd && ide->project && wsap_project_root_count(ide->project))
        cwd = wsap_project_root_path(ide->project, 0u);
    struct wsap_term *term = args ? wsap_term_create_program(100, 14, cwd, title, args, env)
                                  : wsap_term_create(100, 14, cwd, NULL, title);
    if (!term) return NULL;

    wsap_terminal_view *view = calloc(1u, sizeof(*view));
    if (!view) {
        wsap_term_destroy(term);
        return NULL;
    }
    attach_term_wake(ide, term);
    init_terminal_view(ide, view, term);

    ide->dock_term_seq++;
    wsap_dock_terminal *slot = &ide->dock_terms[ide->dock_term_count];
    *slot = (wsap_dock_terminal){ .term = term, .view = view };
    snprintf(slot->title, sizeof(slot->title), "%s", title);
    ide->dock_term_active = ide->dock_term_count;
    ide->dock_term_count++;
    sync_active_dock_term(ide);

    if (focus) wsap_ide_focus_dock_panel(ide, WSAP_PANEL_TERMINAL);
    return view;
}

static wsap_terminal_view *new_dock_terminal_at(wsap_ide *ide, const char *cwd, bool focus)
{
    return add_dock_terminal(ide, cwd, focus, NULL, NULL, NULL);
}

struct wsap_term *wsap_ide_start_program(wsap_ide *ide, const char *cwd, const char *title,
                                         const char *const *args, const char *const *env)
{
    if (!args || !add_dock_terminal(ide, cwd, false, title, args, env)) return NULL;
    wsap_ide_activate_dock_panel(ide, WSAP_PANEL_TERMINAL);
    wsap_panels_rebuild_for(ide, WSAP_PANEL_TERMINAL);
    return ide->dock_term_active < ide->dock_term_count
        ? ide->dock_terms[ide->dock_term_active].term : NULL;
}

wsap_terminal_view *wsap_ide_new_dock_terminal(wsap_ide *ide)
{
    return new_dock_terminal_at(ide, NULL, true);
}

void wsap_ide_ensure_dock_terminal(wsap_ide *ide)
{
    if (ide && !ide->headless && !ide->dock_term_count)
        new_dock_terminal_at(ide, NULL, false);
}

static wsap_editor_position editor_position(const wsap_editor_view *view)
{
    const struct wsap_cursor *pc = wsap_cursors_primary_const(&view->cursors);
    return (wsap_editor_position){
        .caret = pc ? pc->head : 0,
        .anchor = pc ? pc->anchor : 0,
        .line = view->scroll_y_lines,
        .subrow = view->scroll_y_subrow,
        .fractional_row = (double)view->scroll_y_px / wui_tk_max_i32(1, view->line_h),
        .scroll_x = view->scroll_x_px / (double)wui_tk_widget_scale(&view->widget),
    };
}

static void restore_editor_position(wsap_editor_view *ev, wsap_editor_position pos)
{
    uint64_t length = editor_text_length(editor_document_text(ev->doc));
    wsap_cursors_set(&ev->cursors, pos.anchor < length ? pos.anchor : length,
                     pos.caret < length ? pos.caret : length);
    wsap_editor_view_normalize_carets(ev);
    ev->scroll_y_lines = wui_tk_max_i32(0, pos.line);
    ev->scroll_y_subrow = wui_tk_max_i32(0, pos.subrow);
    int height = wui_tk_max_i32(1, ev->line_h);
    ev->scroll_y_px = pos.fractional_row > 0 && pos.fractional_row < 1
        ? wui_tk_min_i32(height - 1, (int)(pos.fractional_row * height + 0.5)) : 0;
    if (pos.scroll_x >= 0 && pos.scroll_x <= INT32_MAX)
        ev->scroll_x_px = wui_tk_snap_px(wui_tk_widget_scale(&ev->widget), (float)pos.scroll_x);
    wui_tk_widget_invalidate_flags(&ev->widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
}

/* Reopening a terminal starts a fresh shell. Never record or replay a command. */
static void remember_closed_item(wsap_ide *ide, wsap_item_kind kind, char *path,
                                 const wsap_tab *tab)
{
    if (!path) return;
    if (ide->closed_count == ide->closed_capacity) {
        wsap_closed_tab *items = grow_history(ide->closed_tabs, &ide->closed_capacity, sizeof(*items));
        if (!items) {
            free(path);
            return;
        }
        ide->closed_tabs = items;
    }
    wsap_closed_tab *closed = &ide->closed_tabs[ide->closed_count++];
    *closed = (wsap_closed_tab){ .path = path, .kind = kind };
    if (tab) {
        closed->last_visit = tab->last_visit;
        if (tab->editor) closed->position = editor_position(tab->editor);
    }
}

static void release_drag_capture(wui_tk_widget *root)
{
    wui_tk_surface *surface = wui_tk_widget_surface(root);
    if (!surface || wui_tk_surface_captured(surface) != root) return;
    wui_tk_widget_release_pointer(root);
    wui_tk_surface_request_frame(surface);
}

static void cancel_drag(wsap_ide *ide, uint64_t time_ms)
{
    if (!wsap_dnd_is_tracking(ide->dnd)) return;
    wsap_dnd_cancel(ide->dnd, time_ms);
    /* A drag can start on a detached tool and transfer capture to its root. */
    release_drag_capture(ide->ui_root);
    for (int i = 0; i < WSAP_PANEL_COUNT; ++i) release_drag_capture(ide->floating[i].root);
}

static void refresh_dock_terminals(wsap_ide *ide)
{
    if (wsap_dnd_is_tracking(ide->dnd) && ide->dnd->payload.kind == WSAP_DND_DOCK_TERM)
        cancel_drag(ide, ide->dnd->last_tick_ms);
    sync_active_dock_term(ide);
    int dock = wsap_ide_dock_of_panel(ide, WSAP_PANEL_TERMINAL);
    if (dock < 0 || ide->dock_active_panel[dock] != WSAP_PANEL_TERMINAL) return;
    if (!ide->dock_term_count && !wsap_is_float(dock)) {
        wsap_ide_close_dock(ide, dock);
    } else {
        wsap_panels_rebuild_slot(ide, dock);
        if (ide->focused_dock == dock && ide->modal_kind == WSAP_MODAL_NONE &&
            wsap_dock_is_open(ide, dock) && ide->dock_term_view)
            wui_tk_widget_focus(&ide->dock_term_view->widget);
    }
    sync_terminal_button(ide);
}

static void remove_dock_terminal(wsap_ide *ide, size_t index)
{
    size_t tail = --ide->dock_term_count - index;
    memmove(&ide->dock_terms[index], &ide->dock_terms[index + 1], tail * sizeof(*ide->dock_terms));
    ide->dock_terms[ide->dock_term_count] = (wsap_dock_terminal){0};
    if (index < ide->dock_term_active) ide->dock_term_active--;
    refresh_dock_terminals(ide);
}

void wsap_ide_close_dock_terminal(wsap_ide *ide, size_t index)
{
    if (!ide || index >= ide->dock_term_count) return;
    wsap_dock_terminal *dt = &ide->dock_terms[index];
    remember_closed_item(ide, WSAP_ITEM_TERMINAL,
                         wsap_term_cwd(dt->active_side && dt->split_term ? dt->split_term : dt->term), NULL);
    destroy_dock_terminal(ide, dt);
    remove_dock_terminal(ide, index);
}

void wsap_ide_select_dock_terminal(wsap_ide *ide, size_t index)
{
    if (!ide || index >= ide->dock_term_count) return;
    ide->dock_term_active = index;
    sync_active_dock_term(ide);
    wsap_ide_focus_dock_panel(ide, WSAP_PANEL_TERMINAL);
}

wsap_terminal_view *wsap_ide_split_dock_terminal(wsap_ide *ide, size_t index)
{
    return wsap_ide_split_dock_terminal_at(ide, index, WSAP_SPLIT_HORIZONTAL, false);
}

static void exchange_terminal_sides(wsap_dock_terminal *dt)
{
    wsap_terminal_view *view = dt->view;
    struct wsap_term *term = dt->term;
    dt->view = dt->split_view;
    dt->term = dt->split_term;
    dt->split_view = view;
    dt->split_term = term;
}

wsap_terminal_view *wsap_ide_split_dock_terminal_at(wsap_ide *ide, size_t index,
                                                    wsap_split_dir dir, bool before)
{
    if (!ide || index >= ide->dock_term_count) return NULL;
    wsap_dock_terminal *dt = &ide->dock_terms[index];
    if (dt->split_term && dt->split_view) {
        wsap_ide_focus_dock_terminal_side(ide, index, before ? 0u : 1u);
        return before ? dt->view : dt->split_view;
    }
    const char *cwd = (ide->project && wsap_project_root_count(ide->project) > 0u)
        ? wsap_project_root_path(ide->project, 0u) : NULL;
    struct wsap_term *term = wsap_term_create(60, 14, cwd, NULL, dt->title[0] ? dt->title : "Terminal");
    if (!term) return NULL;
    wsap_terminal_view *view = calloc(1u, sizeof(*view));
    if (!view) {
        wsap_term_destroy(term);
        return NULL;
    }
    attach_term_wake(ide, term);
    init_terminal_view(ide, view, term);

    dt->split_term = term;
    dt->split_view = view;
    dt->split_dir = dir;
    if (before) exchange_terminal_sides(dt);
    dt->active_side = before ? 0u : 1u;
    ide->dock_term_active = index;
    sync_active_dock_term(ide);

    wsap_ide_focus_dock_panel(ide, WSAP_PANEL_TERMINAL);
    return view;
}

void wsap_ide_close_focused_terminal(wsap_ide *ide)
{
    if (!ide || ide->dock_term_active >= ide->dock_term_count) return;
    size_t index = ide->dock_term_active;
    wsap_dock_terminal *dt = &ide->dock_terms[index];
    if (dt->split_view) {
        /* Promote the other side without restarting its process or scrollback. */
        if (!dt->active_side) exchange_terminal_sides(dt);
        wsap_ide_close_dock_terminal_split(ide, index);
    } else {
        wsap_ide_close_dock_terminal(ide, index);
    }
}

void wsap_ide_close_dock_terminal_split(wsap_ide *ide, size_t index)
{
    if (!ide || index >= ide->dock_term_count) return;
    wsap_dock_terminal *dt = &ide->dock_terms[index];
    if (!dt->split_view && !dt->split_term) return;
    remember_closed_item(ide, WSAP_ITEM_TERMINAL, wsap_term_cwd(dt->split_term), NULL);
    destroy_terminal_side(ide, &dt->split_view, &dt->split_term);
    dt->split_dir = WSAP_SPLIT_NONE;
    dt->active_side = 0u;
    wsap_terminal_view_clear_split(dt->view);
    refresh_dock_terminals(ide);
}

void wsap_ide_focus_dock_terminal_side(wsap_ide *ide, size_t index, uint8_t side)
{
    if (!ide || index >= ide->dock_term_count) return;
    wsap_dock_terminal *dt = &ide->dock_terms[index];
    dt->active_side = (side == 1u && dt->split_term && dt->split_view) ? 1u : 0u;
    if (index != ide->dock_term_active) {
        wsap_ide_select_dock_terminal(ide, index);
        return;
    }
    sync_active_dock_term(ide);
    ide->focus_part = WSAP_FOCUS_TERMINAL;
    ide->active_dock = wsap_ide_dock_of_panel(ide, WSAP_PANEL_TERMINAL);
    ide->focused_dock = ide->active_dock;
    if (ide->dock_term_view && wsap_dock_is_open(ide, ide->focused_dock) &&
        !wui_tk_widget_has_focus(&ide->dock_term_view->widget)) {
        wui_tk_widget_focus(&ide->dock_term_view->widget);
    }
}

void wsap_ide_toggle_bottom_terminal(wsap_ide *ide)
{
    if (!ide) return;
    int term_dock = wsap_ide_dock_of_panel(ide, WSAP_PANEL_TERMINAL);
    if (term_dock < 0) term_dock = WSAP_DOCK_BOTTOM;
    if (!wsap_dock_is_open(ide, term_dock) ||
        ide->dock_active_panel[term_dock] != WSAP_PANEL_TERMINAL) {
        wsap_ide_focus_dock_panel(ide, WSAP_PANEL_TERMINAL);
    } else {
        wsap_ide_close_dock(ide, term_dock);
    }
}

static void refresh_git_graph(wsap_ide *ide, wsap_git_graph_view *graph)
{
    wsap_git_commit_info *commits = NULL;
    size_t count = 0;
    if (ide->git) wsap_git_list_commits(ide->git, WSAP_GRAPH_COMMIT_LIMIT, &commits, &count);
    wsap_history_request(ide, commits, count);
    wsap_git_graph_view_set_commits(graph, commits, count);
    wsap_git_commits_free(commits, count);
    for (size_t i = 0; i < graph->commit_count; ++i) {
        if (!strcmp(graph->commits[i].hash, ide->git_history_selected)) {
            graph->selected = i;
            graph->scroll_row = i > 2 ? (int)i - 2 : 0;
            break;
        }
    }
}

void wsap_ide_open_git_graph(wsap_ide *ide)
{
    if (!ide || !ide->active_pane) return;
    struct view_origin from = view_origin(ide);
    wsap_pane *pane = ide->active_pane;
    for (size_t i = 0; i < pane->tab_count; i++) {
        wsap_tab *tab = pane->tabs[i];
        if (tab->graph_view) {
            refresh_git_graph(ide, tab->graph_view);
            ide->focus_part = WSAP_FOCUS_GIT_GRAPH;
            wsap_ide_activate_tab(ide, pane, i);
            record_view(ide, from, tab);
            return;
        }
    }
    record_view(ide, from, wsap_ide_open_special_tab(ide, WSAP_ITEM_GIT_GRAPH, "Git History", NULL));
}

static wsap_tab *create_special_tab(wsap_ide *ide, wsap_item_kind kind, const char *title,
                                    const char *path, const char *src, size_t len)
{
    wsap_tab *tab = new_tab(ide);
    if (!tab) return NULL;
    tab->kind = kind;
    tab->title = strdup(title ? title : "View");
    tab->path = path ? strdup(path) : NULL;
    if (!tab->title || (path && !tab->path)) {
        tab_destroy(tab);
        return NULL;
    }

    switch (kind) {
    case WSAP_ITEM_MARKDOWN:
        tab->md_view = calloc(1u, sizeof(*tab->md_view));
        if (tab->md_view) {
            wsap_md_view_init(tab->md_view, path, src ? src : "", len,
                              ide->theme, ide->fonts, ide->settings.buffer_font_size);
        }
        break;
    case WSAP_ITEM_SVG:
        tab->img_view = calloc(1u, sizeof(*tab->img_view));
        if (tab->img_view) {
            wsap_img_view_init(tab->img_view, src ? NULL : path, true, ide->theme, ide->fonts);
            if (src) {
                if (path) tab->img_view->source_path = strdup(path);
                wsap_img_view_set_svg(tab->img_view, src, len);
            }
        }
        break;
    case WSAP_ITEM_TABLE:
        tab->table_view = calloc(1u, sizeof(*tab->table_view));
        if (tab->table_view) {
            wsap_table_view_init(tab->table_view, path, src ? src : "", len,
                                 ide->theme, ide->fonts, ide->settings.buffer_font_size);
        }
        break;
    case WSAP_ITEM_GIT_GRAPH:
        tab->graph_view = calloc(1u, sizeof(*tab->graph_view));
        if (!tab->graph_view) {
            tab_destroy(tab);
            return NULL;
        }
        wsap_git_graph_view_init(tab->graph_view, ide->theme, ide->fonts,
                                 ide->settings.buffer_font_size);
        tab->graph_view->on_open_commit = graph_on_open_commit_cb;
        tab->graph_view->open_commit_ud = ide;
        wui_tk_widget_set_tooltip(&tab->graph_view->widget,
                                  "Click a commit or press Enter to open its details");
        refresh_git_graph(ide, tab->graph_view);
        break;
    case WSAP_ITEM_DIFF: {
        wsap_editor_view *view = calloc(1u, sizeof(*view));
        struct editor_document *doc = view ? editor_document_create_snapshot(src, len) : NULL;
        if (!doc || !wsap_editor_view_init(view, doc, true, ide->theme, ide->fonts,
                                            ide->settings.buffer_font_size)) {
            free(view);
            tab_destroy(tab);
            return NULL;
        }
        tab->editor = view;
        view->read_only = true;
        view->icon_cache = ide->icon_cache;
        view->caret.window_inactive = &ide->window_inactive;
        wsap_editor_view_set_font(view, ide->settings.buffer_font_family,
                                  ide->settings.buffer_font_size);
        sync_editor_settings(ide, view);
        wsap_editor_view_set_lang(view, WSAP_LANG_DIFF);
        break;
    }
    case WSAP_ITEM_SETTINGS:
        tab->custom_root = wsap_panels_build_settings_view(ide);
        break;
    case WSAP_ITEM_KEYMAP:
        tab->custom_root = wsap_panels_build_keymap_view(ide);
        break;
    case WSAP_ITEM_DIAGNOSTICS:
        tab->custom_root = wsap_panels_build_diagnostics_view(ide);
        break;
    case WSAP_ITEM_SEARCH_RESULTS:
        tab->custom_root = wsap_panels_build_search_results(ide);
        break;
    default:
        tab_destroy(tab);
        return NULL;
    }
    if (!tab_widget(tab)) {
        tab_destroy(tab);
        return NULL;
    }
    return tab;
}

static wsap_tab *create_view_tab(wsap_ide *ide, wsap_item_kind kind,
                                 const char *title, const char *path)
{
    size_t len = 0;
    char *src = NULL;
    if (path && (kind == WSAP_ITEM_MARKDOWN || kind == WSAP_ITEM_TABLE || kind == WSAP_ITEM_DIFF)) {
        src = editor_file_read_limited(path, WSAP_VIEWER_MAX_BYTES, &len, NULL);
        if (!src) return NULL;
    }
    wsap_tab *tab = create_special_tab(ide, kind, title, path, src, len);
    free(src);
    return tab;
}

wsap_tab *wsap_ide_open_special_tab(wsap_ide *ide, wsap_item_kind kind,
                                    const char *title, const char *path)
{
    if (!ide || !ide->active_pane) return NULL;
    wsap_tab *source = wsap_ide_active_tab(ide);
    wsap_tab *tab = show_new_tab(ide, create_view_tab(ide, kind, title, path));
    if (kind == WSAP_ITEM_SEARCH_RESULTS) record_jump(ide, source, tab_caret(source), tab);
    return tab;
}

static bool path_join_name(const char *dir, const char *name, char *out, size_t cap);

/* A diff tab belongs to the repository it was opened from, which the workspace
 * can switch away from. */
static bool diff_repository_is_open(const wsap_ide *ide, const wsap_tab *tab)
{
    const char *root = ide->git ? wsap_git_workdir(ide->git) : NULL;
    return root && tab->diff.root && !strcmp(root, tab->diff.root);
}

static wsap_tab *diff_tab_of(const wsap_ide *ide, const struct wsap_diff_view *view)
{
    for (wsap_pane_node *n = wsap_pane_first_leaf(ide->pane_root); n; n = wsap_pane_next_leaf(n))
        for (size_t i = 0; i < n->pane->tab_count; ++i)
            if (n->pane->tabs[i]->diff_view == view) return n->pane->tabs[i];
    return NULL;
}

static void diff_editor_changed_cb(void *ud, struct wsap_diff_view *view)
{
    wsap_ide *ide = ud;
    wsap_tab *tab = diff_tab_of(ide, view);
    if (!tab) return;
    tab->editor = wsap_diff_view_editor(view);
    for (wsap_pane_node *n = wsap_pane_first_leaf(ide->pane_root); n; n = wsap_pane_next_leaf(n))
        if (wsap_pane_active_tab(n->pane) == tab) wsap_buffer_search_attach(ide, n->pane, NULL);
}

static void diff_moved_cb(void *ud, struct wsap_diff_view *view)
{
    wsap_ide *ide = ud;
    wsap_tab *tab = wsap_ide_active_tab(ide);
    if (tab && tab->diff_view == view) wsap_ide_update_statusbar(ide);
}

static void diff_command_cb(void *ud, struct wsap_diff_view *view, enum wsap_diff_command command)
{
    wsap_ide *ide = ud;
    wsap_tab *tab = diff_tab_of(ide, view);
    if (tab) wsap_ide_run_diff_command(ide, tab, command, false);
}

static void diff_open_file_cb(void *ud, const char *path, uint32_t line)
{
    wsap_ide *ide = ud;
    wsap_tab *tab = wsap_ide_active_tab(ide);
    char full[PATH_MAX];
    if (!tab || !tab->diff.root || !path_join_name(tab->diff.root, path, full, sizeof(full))) return;
    struct stat st;
    if (stat(full, &st) != 0 || !S_ISREG(st.st_mode)) {
        wsap_ide_show_toast(ide, "This file no longer exists in the working tree", NULL);
        return;
    }
    wsap_ide_open_file(ide, full, line, 1u);
}

static void diff_layout_cb(void *ud, bool split)
{
    wsap_ide *ide = ud;
    ide->settings.diff_split = split;
    /* Like the theme, the last choice applies to every later window. */
    if (!ide->headless) (void)wsap_ide_save_settings(ide);
}

/* Creates a diff tab and takes the contents of diff. A path is NULL for a commit. */
static wsap_tab *create_diff_tab(wsap_ide *ide, const char *title, const char *path,
                                 enum wsap_diff_origin origin, struct wsap_diff *diff)
{
    const struct wsap_diff_view_host host = {
        .ud = ide, .editor_changed = diff_editor_changed_cb, .moved = diff_moved_cb,
        .command = diff_command_cb, .open_file = diff_open_file_cb, .layout_changed = diff_layout_cb,
    };
    wsap_tab *tab = new_tab(ide);
    if (!tab) return NULL;
    tab->kind = WSAP_ITEM_DIFF;
    tab->title = strdup(title);
    tab->diff.root = strdup(wsap_git_workdir(ide->git));
    tab->diff.path = path ? strdup(path) : NULL;
    tab->diff.staged = origin == WSAP_DIFF_FROM_INDEX;
    tab->diff_view = wsap_diff_view_create(origin, ide->settings.diff_split, &host, ide->theme, ide->fonts,
                                           ide->icon_cache, ide->settings.buffer_font_size);
    if (!tab->title || !tab->diff.root || (path && !tab->diff.path) || !tab->diff_view) {
        tab_destroy(tab);
        return NULL;
    }
    for (int side = 0; side < 2; ++side) {
        wsap_editor_view *editor = wsap_diff_view_side(tab->diff_view, side);
        editor->on_key = editor_on_key_cb;
        editor->cb_ud = ide;
        editor->caret.window_inactive = &ide->window_inactive;
        wsap_editor_view_set_vim_cmd_cb(editor, editor_on_vim_cmd_cb, ide);
        wsap_editor_view_set_font(editor, ide->settings.buffer_font_family, ide->settings.buffer_font_size);
    }
    tab->editor = wsap_diff_view_editor(tab->diff_view);
    sync_diff_settings(ide, tab->diff_view);
    if (!wsap_diff_view_set_diff(tab->diff_view, diff)) {
        tab_destroy(tab);
        return NULL;
    }
    return tab;
}

/* Loads the changes again if they may be different. Without force, checks only
 * the file and index metadata first. Returns true if the view changed. */
static bool refresh_diff_tab(wsap_ide *ide, wsap_tab *tab, bool force)
{
    if (!tab->diff.path || !diff_repository_is_open(ide, tab)) return false;
    uint64_t stamp = wsap_git_change_stamp(ide->git, tab->diff.path);
    if (!force && stamp == tab->diff.stamp) return false;
    struct wsap_diff diff = { 0 };
    /* The file can be in the middle of a save. The next check tries again. */
    if (wsap_git_load_file_diff(ide->git, tab->diff.path, tab->diff.staged, &diff) != WSAP_GIT_OK) {
        wsap_diff_clear(&diff);
        return false;
    }
    tab->diff.stamp = stamp;
    bool changed = diff.patch_hash != wsap_diff_view_diff(tab->diff_view)->patch_hash &&
                   wsap_diff_view_set_diff(tab->diff_view, &diff);
    wsap_diff_clear(&diff);
    if (!changed) return false;
    /* Find highlights belong to the text that was replaced. */
    for (wsap_pane_node *n = wsap_pane_first_leaf(ide->pane_root); n; n = wsap_pane_next_leaf(n))
        if (wsap_pane_active_tab(n->pane) == tab) wsap_buffer_search_attach(ide, n->pane, NULL);
    return true;
}

wsap_tab *wsap_ide_active_diff(const wsap_ide *ide)
{
    wsap_tab *tab = wsap_ide_active_tab(ide);
    return tab && tab->diff_view && tab->diff.path && diff_repository_is_open(ide, tab) ? tab : NULL;
}

void wsap_ide_run_diff_command(wsap_ide *ide, wsap_tab *tab, enum wsap_diff_command command,
                               bool whole_file)
{
    if (!tab->diff.path) return;
    if (!diff_repository_is_open(ide, tab)) {
        wsap_ide_show_toast(ide, "This diff belongs to another repository", NULL);
        return;
    }
    uint32_t hunk;
    const struct wsap_diff_file *file = wsap_diff_view_current(tab->diff_view, &hunk);
    bool discard = command == WSAP_DIFF_COMMAND_DISCARD;
    if (!file || (discard && tab->diff.staged)) {
        wsap_ide_show_toast(ide, file ? "Unstage the change before you discard it" : "No changes left", NULL);
        return;
    }
    if (command == WSAP_DIFF_COMMAND_LINES) {
        struct wsap_diff_lines lines;
        if (!wsap_diff_view_selected_lines(tab->diff_view, &lines)) {
            wsap_ide_show_toast(ide, "Select a range containing changed lines", NULL);
            return;
        }
        wsap_git_err err = wsap_git_apply_lines(ide->git, file, tab->diff.staged, &lines);
        wsap_ide_show_toast(ide, err ? wsap_git_last_error(ide->git)
                                  : tab->diff.staged ? "Unstaged selected lines" : "Staged selected lines", NULL);
        wsap_panels_git_refresh(ide, WSAP_ACT_NONE);
        return;
    }
    wsap_panels_git_change(ide, tab->diff.path, tab->diff.staged, file->untracked,
                           whole_file ? WSAP_DIFF_NONE : hunk,
                           wsap_diff_view_diff(tab->diff_view)->patch_hash, discard);
}

wsap_tab *wsap_ide_open_git_diff(wsap_ide *ide, const char *rel_path, bool staged)
{
    if (!ide || !ide->git || !rel_path || !*rel_path) return NULL;
    struct view_origin from = view_origin(ide);
    for (wsap_pane_node *leaf = wsap_pane_first_leaf(ide->pane_root); leaf; leaf = wsap_pane_next_leaf(leaf)) {
        for (size_t ti = 0; ti < leaf->pane->tab_count; ++ti) {
            wsap_tab *tab = leaf->pane->tabs[ti];
            if (!tab->diff.path || strcmp(tab->diff.path, rel_path) || tab->diff.staged != staged ||
                !diff_repository_is_open(ide, tab)) continue;
            ide->focus_part = WSAP_FOCUS_EDITOR;
            wsap_ide_activate_tab(ide, leaf->pane, ti);
            record_view(ide, from, tab);
            return tab;
        }
    }

    uint64_t stamp = wsap_git_change_stamp(ide->git, rel_path);
    struct wsap_diff diff = { 0 };
    wsap_tab *tab = NULL;
    if (wsap_git_load_file_diff(ide->git, rel_path, staged, &diff) != WSAP_GIT_OK) {
        const char *detail = wsap_git_last_error(ide->git);
        wsap_ide_show_toast(ide, detail && *detail ? detail : "Git diff failed", NULL);
    } else if (!diff.file_count) {
        wsap_ide_show_toast(ide, "No changes to show", NULL);
    } else {
        char title[160];
        snprintf(title, sizeof(title), "%s: %s", staged ? "Staged" : "Diff", basename_of(rel_path));
        tab = create_diff_tab(ide, title, rel_path, staged ? WSAP_DIFF_FROM_INDEX : WSAP_DIFF_FROM_WORKTREE,
                              &diff);
        if (tab) tab->diff.stamp = stamp;
        tab = show_new_tab(ide, tab);
        if (!tab) wsap_ide_show_toast(ide, "Could not open Git diff", NULL);
        record_view(ide, from, tab);
    }
    wsap_diff_clear(&diff);
    return tab;
}

wsap_tab *wsap_ide_open_commit(wsap_ide *ide, const char *hash)
{
    if (!ide) return NULL;
    if (!ide->git) {
        wsap_ide_show_toast(ide, "No Git repository open", NULL);
        return NULL;
    }
    char full[41];
    wsap_git_err err = wsap_git_resolve_commit(ide->git, hash, full);
    if (err != WSAP_GIT_OK) {
        wsap_ide_show_toast(ide, err == WSAP_GIT_ERR_INVALID
            ? "No commit diff for uncommitted changes" : "Could not find this commit", NULL);
        return NULL;
    }

    struct view_origin from = view_origin(ide);
    /* A tab's shortened title is only for display. Blame and History may
     * supply different prefix lengths for the same commit. */
    for (wsap_pane_node *leaf = wsap_pane_first_leaf(ide->pane_root); leaf; leaf = wsap_pane_next_leaf(leaf)) {
        for (size_t ti = 0; ti < leaf->pane->tab_count; ++ti) {
            wsap_tab *tab = leaf->pane->tabs[ti];
            if (tab && tab->kind == WSAP_ITEM_DIFF && !strcmp(tab->commit_hash, full)) {
                ide->focus_part = WSAP_FOCUS_EDITOR;
                wsap_ide_activate_tab(ide, leaf->pane, ti);
                record_view(ide, from, tab);
                return tab;
            }
        }
    }

    struct wsap_diff diff = { 0 };
    if (wsap_git_load_commit_diff(ide->git, full, &diff) != WSAP_GIT_OK) {
        wsap_diff_clear(&diff);
        wsap_ide_show_toast(ide, "Could not load commit details", NULL);
        return NULL;
    }
    char title[32];
    snprintf(title, sizeof(title), "commit %.8s", full);
    wsap_tab *tab = create_diff_tab(ide, title, NULL, WSAP_DIFF_FROM_COMMIT, &diff);
    wsap_diff_clear(&diff);
    if (tab) memcpy(tab->commit_hash, full, sizeof(full));
    tab = show_new_tab(ide, tab);
    if (!tab) wsap_ide_show_toast(ide, "Could not open commit details", NULL);
    record_view(ide, from, tab);
    return tab;
}

typedef enum wsap_close_op_kind {
    WSAP_CLOSE_NONE = 0,
    WSAP_CLOSE_TABS,
    WSAP_CLOSE_FOLDER,
    WSAP_CLOSE_ALL_FOLDERS,
    WSAP_CLOSE_QUIT,
} wsap_close_op_kind;

static bool tab_is_dirty(const wsap_tab *t)
{
    return t && t->editor && t->editor->doc && editor_document_modified(t->editor->doc);
}

static wsap_tab *locate_tab(const wsap_ide *ide, const wsap_tab *target, uint64_t id,
                            wsap_pane **out_pane, size_t *out_idx)
{
    if (!ide || (!target && !id)) return NULL;
    for (wsap_pane_node *n = wsap_pane_first_leaf(ide->pane_root); n; n = wsap_pane_next_leaf(n)) {
        for (size_t i = 0; i < n->pane->tab_count; ++i) {
            wsap_tab *tab = n->pane->tabs[i];
            if (target ? tab != target : tab->id != id) continue;
            if (out_pane) *out_pane = n->pane;
            if (out_idx) *out_idx = i;
            return tab;
        }
    }
    return NULL;
}

wsap_tab *wsap_ide_tab_by_id(const wsap_ide *ide, uint64_t id,
                             wsap_pane **out_pane, size_t *out_idx)
{
    return locate_tab(ide, NULL, id, out_pane, out_idx);
}

static bool lsp_uri_in_use(const wsap_ide *ide, const wsap_tab *skip, const char *path)
{
    if (!ide || !path || !path[0] || !ide->pane_root) return false;
    for (wsap_pane_node *leaf = wsap_pane_first_leaf(ide->pane_root); leaf; leaf = wsap_pane_next_leaf(leaf)) {
        for (size_t ti = 0u; ti < leaf->pane->tab_count; ti++) {
            const wsap_tab *t = leaf->pane->tabs[ti];
            if (t == skip || !t || !t->editor || !t->editor->doc ||
                wsap_syntax_lang(t->editor->syntax) != wsap_syntax_lang(skip->editor->syntax))
                continue;
            const char *tp = editor_document_path(t->editor->doc);
            if (tp && strcmp(tp, path) == 0) return true;
        }
    }
    return false;
}

static void lsp_send_did_open_for_client(wsap_lsp_client *client,
                                         const char *client_lang, wsap_tab *tab)
{
    if (!client || !client_lang || !tab || !tab->editor || !tab->editor->doc) {
        return;
    }
    const char *path = editor_document_path(tab->editor->doc);
    const char *lid = tab->editor->syntax ? lsp_lang_id(wsap_syntax_lang(tab->editor->syntax)) : NULL;
    if (!path || !lid || strcmp(lid, client_lang) != 0) {
        return;
    }
    char *uri = wsap_lsp_path_to_uri(path);
    if (!uri) return;
    wsap_lsp_did_open_text(client, uri, lid, editor_document_text(tab->editor->doc));
    free(uri);
}

static void schedule_workspace_check(wsap_ide *ide);

static void lsp_send_did_close_for_tab(wsap_ide *ide, const wsap_tab *tab, const char *path)
{
    if (!ide || !tab || !tab->editor || !tab->editor->doc) return;
    if (!path || !path[0] || lsp_uri_in_use(ide, tab, path)) return;
    const char *lid = tab->editor->syntax ? lsp_lang_id(wsap_syntax_lang(tab->editor->syntax)) : NULL;
    wsap_lsp_pool_slot *slot = lsp_slot_for_file(ide, lid, path);
    bool send_primary = slot && slot->primary && slot->initialized;
    bool send_aux = slot && slot->aux && slot->aux_initialized;
    if (!send_primary && !send_aux) return;
    char *uri = wsap_lsp_path_to_uri(path);
    if (!uri) return;
    if (send_primary) (void)wsap_lsp_did_close(slot->primary, uri);
    if (send_aux) (void)wsap_lsp_did_close(slot->aux, uri);
    if (wsap_lsp_supports_workspace_diagnostics(slot->primary) ||
        wsap_lsp_supports_workspace_diagnostics(slot->aux)) schedule_workspace_check(ide);
    free(uri);
}

static void lsp_send_did_save_for_tab(wsap_ide *ide, wsap_tab *tab, const char *path)
{
    if (!ide || !tab || !tab->editor || !path || !path[0]) return;
    const char *lid = tab->editor->syntax ? lsp_lang_id(wsap_syntax_lang(tab->editor->syntax)) : NULL;
    wsap_lsp_pool_slot *slot = lsp_slot_for_file(ide, lid, path);
    bool send_primary = slot && slot->primary && slot->initialized;
    bool send_aux = slot && slot->aux && slot->aux_initialized;
    if (!send_primary && !send_aux) return;
    char *uri = wsap_lsp_path_to_uri(path);
    if (!uri) return;
    if (send_primary) wsap_lsp_did_save(slot->primary, uri, NULL);
    if (send_aux) wsap_lsp_did_save(slot->aux, uri, NULL);
    free(uri);
}

static const char *untitled_save_root(const wsap_ide *ide, const wsap_tab *tab)
{
    if (tab->untitled_root) {
        for (size_t i = 0; i < wsap_project_root_count(ide->project); ++i) {
            const char *root = wsap_project_root_path(ide->project, i);
            if (!strcmp(root, tab->untitled_root)) return root;
        }
    }
    return selected_project_root(ide);
}

static void open_save_as_prompt_for(wsap_ide *ide, wsap_tab *tab, bool from_save_all)
{
    if (!ide) return;
    const char *root = untitled_save_root(ide, tab);
    char title[sizeof(ide->modal_title)] = "Save As";
    if (root) snprintf(title, sizeof(title), "Save As — %s", basename_of(root));
    wsap_modals_open_prompt(ide, WSAP_PROMPT_SAVE_AS, title, "");
    ide->save_as_target = tab;
    ide->save_as_target_lost = false;
    ide->save_as_from_save_all = from_save_all;
}

static bool unbind_language_server(wsap_ide *ide, wsap_tab *target);
static void clear_editor_git_state(wsap_tab *tab);

static void sync_large_file_mode(wsap_ide *ide, wsap_tab *tab)
{
    wsap_editor_view *view = tab->editor;
    bool reports = unbind_language_server(ide, tab);
    clear_editor_git_state(tab);
    view->read_only = editor_document_read_only(view->doc);
    sync_editor_settings(ide, view);
    wsap_editor_view_set_lang(view, wsap_editor_view_detect_lang(view));
    if (view->changes) wsap_editor_view_set_change_base(view, NULL);
    if (tab == wsap_ide_active_tab(ide)) {
        wsap_ide_ensure_lsp_for_active(ide);
        wsap_panels_outline_changed(ide);
        wsap_ide_update_statusbar(ide);
    }
    if (reports) wsap_ide_refresh_diagnostics(ide);
}

static bool reload_external_tab(wsap_ide *ide, wsap_tab *tab)
{
    wsap_editor_view *view = tab->editor;
    const struct wsap_cursor *pc = wsap_cursors_primary_const(&view->cursors);
    uint64_t caret = pc ? pc->head : 0;
    uint64_t anchor = pc ? pc->anchor : caret;
    /* Reload replaces only the document. The view keeps its scroll offsets. */
    bool large = editor_document_large_file(view->doc);
    if (!editor_document_reload(view->doc)) return false;
    /* The marks of the hints do not survive a load. */
    wsap_inlay_hints_clear(&view->inlay_hints);
    uint64_t length = editor_text_length(editor_document_text(view->doc));
    wsap_cursors_set(&view->cursors, anchor < length ? anchor : length,
                     caret < length ? caret : length);
    tab->disk_conflict = false;
    if (large != editor_document_large_file(view->doc)) sync_large_file_mode(ide, tab);
    else wsap_editor_view_reparse(view, true);
    wsap_editor_view_notify_change(view);
    wui_tk_widget_invalidate_flags(&view->widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
    if (ide->sym_index)
        wsap_symbol_index_invalidate_path(ide->sym_index, editor_document_path(view->doc));
    ide->watch_refresh_git = true;
    return true;
}

bool wsap_tab_edits_file(const wsap_tab *tab, const char *path)
{
    const char *name = tab && tab->editor ? editor_document_path(tab->editor->doc) : NULL;
    if (!name || !path) return false;
    if (!strcmp(name, path)) return true;
    struct stat a, b;
    return stat(name, &a) == 0 && stat(path, &b) == 0 &&
           a.st_dev == b.st_dev && a.st_ino == b.st_ino;
}

static wsap_tab *find_editor_tab(const wsap_ide *ide, const char *path,
                                 const wsap_tab *skip, bool *conflict)
{
    if (conflict) *conflict = false;
    if (!ide || !path || !*path) return NULL;
    wsap_tab *match = NULL;
    for (wsap_pane_node *n = wsap_pane_first_leaf(ide->pane_root); n; n = wsap_pane_next_leaf(n)) {
        for (size_t i = 0; i < n->pane->tab_count; ++i) {
            wsap_tab *t = n->pane->tabs[i];
            if (t == skip || !wsap_tab_edits_file(t, path)) continue;
            if (match && editor_document_modified(match->editor->doc)) {
                if (conflict && editor_document_modified(t->editor->doc)) *conflict = true;
                continue;
            }
            if (!match || editor_document_modified(t->editor->doc) || t == wsap_ide_active_tab(ide))
                match = t;
        }
    }
    return match;
}

wsap_tab *wsap_ide_find_editor_tab(const wsap_ide *ide, const char *path, bool *conflict)
{
    return find_editor_tab(ide, path, NULL, conflict);
}

bool wsap_ide_edit_buffers(wsap_ide *ide, struct wsap_edit_buffer *files, size_t count,
                            bool (*commit)(void *data), void *data)
{
    wsap_pane *pane = ide ? ide->active_pane : NULL;
    if (!pane || !files || !count || !commit || ide->pending_close_kind) return false;
    size_t prepared = 0, opening = 0;
    while (prepared < count) {
        struct wsap_edit_buffer *file = &files[prepared];
        bool conflict;
        wsap_tab *tab = wsap_ide_find_editor_tab(ide, file->path, &conflict);
        if (conflict || (tab ? tab->id : 0) != file->tab_id) goto fail;
        if (!tab) {
            tab = create_file_tab(ide, file->path);
            if (!tab) goto fail;
            ++opening;
        }
        file->tab = tab;
        ++prepared;
        if (!tab->editor || tab->editor->read_only || tab->disk_conflict ||
            editor_document_read_only(tab->editor->doc) || editor_document_lossy(tab->editor->doc) ||
            editor_document_disk_changed(tab->editor->doc)) goto fail;
    }
    if (!pane_reserve(pane, opening) || !commit(data)) goto fail;

    /* No pane activation or navigation entry for files opened by a refactor. */
    bool diagnostics = false;
    for (size_t i = 0; i < count; ++i) {
        if (files[i].tab_id) continue;
        wsap_tab *tab = files[i].tab;
        pane->tabs[pane->tab_count++] = tab;
        connect_previews(ide, tab);
        diagnostics |= wsap_problems_set_open(&ide->problems, diagnostic_path(tab), true,
                                               restore_file_report, tab);
        /* didOpen already carries the edited text. A second full didChange
         * would resend the same bytes and advance the server version. */
        tab->editor->notified_revision = editor_document_revision(tab->editor->doc);
        wsap_recovery_capture(ide, tab, false);
        sync_tab_modified(ide, tab);
        const char *lang = tab->editor->syntax ? lsp_lang_id(wsap_syntax_lang(tab->editor->syntax)) : NULL;
        wsap_lsp_pool_slot *slot = lsp_slot_for_file(ide, lang, tab->path);
        if (slot && slot->initialized) lsp_send_did_open_for_client(slot->primary, lang, tab);
        if (slot && slot->aux_initialized) lsp_send_did_open_for_client(slot->aux, lang, tab);
    }
    if (opening) {
        if (diagnostics) wsap_ide_refresh_diagnostics(ide);
        wsap_ide_rebuild_panes(ide);
        wsap_ide_mark_session_dirty(ide);
    }
    return true;

fail:
    for (size_t i = 0; i < prepared; ++i) {
        if (!files[i].tab_id) tab_destroy(files[i].tab);
        files[i].tab = NULL;
    }
    return false;
}

static void refresh_config_tabs(wsap_ide *ide, const char *path, const wsap_tab *source)
{
    for (wsap_pane_node *n = wsap_pane_first_leaf(ide->pane_root); n; n = wsap_pane_next_leaf(n)) {
        for (size_t i = 0; i < n->pane->tab_count; i++) {
            wsap_tab *tab = n->pane->tabs[i];
            if (tab != source && wsap_tab_edits_file(tab, path) && !tab_is_dirty(tab))
                reload_external_tab(ide, tab);
        }
    }
}

static bool config_tabs_clean(wsap_ide *ide, const char *path)
{
    for (wsap_pane_node *n = wsap_pane_first_leaf(ide->pane_root); n; n = wsap_pane_next_leaf(n)) {
        for (size_t i = 0; i < n->pane->tab_count; i++) {
            wsap_tab *tab = n->pane->tabs[i];
            if (wsap_tab_edits_file(tab, path) &&
                (tab_is_dirty(tab) || editor_document_disk_changed(tab->editor->doc)))
                return false;
        }
    }
    return true;
}

static bool save_config(wsap_ide *ide, wsap_config_source *file)
{
    if (!file->path || file->invalid ||
        editor_file_check(&file->disk, file->path) != EDITOR_FILE_UNCHANGED ||
        !config_tabs_clean(ide, file->path)) return false;

    bool saved = file == &ide->settings_file ? wsap_settings_save_file(&ide->settings, file->path)
                                            : wsap_keymap_save_user(ide->keymap, file->path);
    if (!saved || !editor_file_state_get(file->path, &file->disk)) return false;
    refresh_config_tabs(ide, file->path, NULL);
    return true;
}

bool wsap_ide_save_settings(wsap_ide *ide)
{
    return ide && save_config(ide, &ide->settings_file);
}

bool wsap_ide_save_keymap(wsap_ide *ide)
{
    return ide && ide->keymap && save_config(ide, &ide->keymap_file);
}

static void reload_lsp_languages(wsap_ide *ide, const char *name);

static void reset_python_servers(wsap_ide *ide, const char *root)
{
    for (size_t i = 0; i < WSAP_LSP_POOL_MAX; ++i) {
        wsap_lsp_pool_slot *slot = &ide->lsp_pool[i];
        if (slot->lang && !strcmp(slot->lang, "python") &&
            (!root || (slot->root && !strcmp(slot->root, root)))) lsp_pool_stop_slot(ide, i);
    }
    wsap_ide_ensure_lsp_for_active(ide);
}

static bool apply_settings_file(wsap_ide *ide, const char *path)
{
    /* Removing an option from a complete file restores its startup default. */
    wsap_settings next;
    wsap_settings_init_defaults(&next);
    if (path && !wsap_settings_load_file(&next, path)) {
        wsap_settings_clear(&next);
        return false;
    }
    wsap_settings *s = &ide->settings;
    bool had_lsp = s->lsp_enabled;
    bool select_panel = wsap_settings_merge_session(&next, s);
    bool reset_venv = strcmp(s->python_venv ? s->python_venv : "",
                             next.python_venv ? next.python_venv : "") != 0;
    bool trust_changed = false;
    for (size_t i = 0; i < wsap_project_root_count(ide->project); ++i) {
        const char *root = wsap_project_root_path(ide->project, i);
        const char *a = wsap_settings_python_venv(s, root);
        const char *b = wsap_settings_python_venv(&next, root);
        if (strcmp(a ? a : "", b ? b : "")) reset_venv = true;
        if (wsap_settings_is_path_trusted(s, root) != wsap_settings_is_path_trusted(&next, root))
            trust_changed = true;
    }
    size_t server_count;
    const wsap_lsp_server_spec *servers = wsap_lsp_servers(&server_count);
    uint64_t changed_servers = 0;
    for (size_t i = 0; i < server_count; ++i) {
        const char *name = servers[i].command;
        if (!wsap_lsp_config_equal(wsap_lsp_config_find(&s->lsp, name), wsap_lsp_config_find(&next.lsp, name)))
            changed_servers |= UINT64_C(1) << i;
    }
    if (changed_servers) ide->lsp_config_revision++;
    wsap_settings_clear(s);
    *s = next;
    if (trust_changed) wsap_ide_reload_project_configs(ide);
    if (had_lsp != s->lsp_enabled) {
        s->lsp_enabled = had_lsp;
        wsap_ide_set_lsp_enabled(ide, !had_lsp);
    } else if (s->lsp_enabled) {
        for (size_t i = 0; i < server_count; ++i)
            if (changed_servers >> i & 1) reload_lsp_languages(ide, servers[i].command);
        if (reset_venv) reset_python_servers(ide, NULL);
        else if (changed_servers) wsap_ide_ensure_lsp_for_active(ide);
    } else if (reset_venv) {
        wsap_ide_ensure_lsp_for_active(ide);
    }
    wsap_ide_apply_fps_overlay_settings(ide);
    wsap_ide_sync_dock_settings(ide, select_panel);
    wsap_ide_apply_theme(ide, s->theme_name);
    wsap_ide_sync_settings(ide);
    switch (ide->modal_kind) {
    case WSAP_MODAL_PROFILES:
    case WSAP_MODAL_THEMES:
    case WSAP_MODAL_RECENT_PROJECTS:
    case WSAP_MODAL_PYTHON_VENVS:
    case WSAP_MODAL_ICON_PACKS:
        wsap_modals_reload_picker(ide, ide->modal_kind);
        break;
    default: break;
    }
    return true;
}

static bool apply_keymap_file(wsap_ide *ide, const char *path)
{
    wsap_keymap *next = load_keymap(path);
    if (!next) return false;
    wsap_keymap *old = ide->keymap;
    ide->keymap = next;
    wsap_panels_refresh_keymap(ide);
    wsap_modals_reload_picker(ide, WSAP_MODAL_COMMAND_PALETTE);
    wsap_keymap_destroy(old);
    return true;
}

static const char *reload_config(wsap_ide *ide, wsap_config_source *file, const wsap_tab *source)
{
    const char *path = file->path;
    if (editor_file_state_get(path, &file->disk)) {
        refresh_config_tabs(ide, path, source);
    } else {
        if (errno != ENOENT) {
            file->invalid = true;
            return "Could not read the configuration file.";
        }
        file->disk = (struct editor_file_state){0};
        path = NULL;
    }
    bool settings = file == &ide->settings_file;
    file->invalid = settings ? !apply_settings_file(ide, path) : !apply_keymap_file(ide, path);
    if (!file->invalid) return NULL;
    return settings ? "Fix settings.json to apply the settings."
                    : "Fix keymap.json to apply the bindings.";
}

static const char *apply_saved_config(wsap_ide *ide, wsap_tab *tab)
{
    if (wsap_tab_edits_file(tab, ide->settings_file.path)) return reload_config(ide, &ide->settings_file, tab);
    if (wsap_tab_edits_file(tab, ide->keymap_file.path)) return reload_config(ide, &ide->keymap_file, tab);
    return NULL;
}

static bool poll_config(wsap_ide *ide, wsap_config_source *file)
{
    if (!file->path || editor_file_check(&file->disk, file->path) == EDITOR_FILE_UNCHANGED) return false;
    const char *error = reload_config(ide, file, NULL);
    if (error) wsap_ide_show_toast(ide, error, NULL);
    return true;
}

static bool warn_external_change(wsap_ide *ide, wsap_tab *tab)
{
    if (tab->disk_conflict) return false;
    tab->disk_conflict = true;
    char msg[256];
    snprintf(msg, sizeof(msg), "%.160s changed or was removed on disk. Unsaved changes preserved.",
             basename_of(editor_document_path(tab->editor->doc)));
    wsap_ide_show_toast(ide, msg, NULL);
    return true;
}

static void confirm_external_overwrite(enum wsap_dirty_choice choice, void *ud);
static void cancel_pending_close(wsap_ide *ide);
static void finish_close_save(wsap_ide *ide, wsap_tab *target, bool saved);
static bool close_in_progress(const wsap_ide *ide);

static bool request_overwrite(wsap_ide *ide, wsap_tab *tab, const char *save_as,
                              bool from_save_all)
{
    const char *path = save_as ? save_as : editor_document_path(tab->editor->doc);
    struct editor_file_state state = {0};
    if (!editor_file_state_get(path, &state) && (errno != ENOENT || save_as)) return false;
    if (save_as && !(ide->overwrite_path = strdup(save_as))) return false;
    char msg[512];
    snprintf(msg, sizeof(msg), save_as ? "Replace the existing file %.400s?" : state.present
        ? "Overwrite the changes to %.180s? Use Save As to keep both versions."
        : "Recreate %.180s with your current edits?",
        save_as ? path : basename_of(path));
    ide->overwrite_target = tab;
    ide->overwrite_state = state;
    ide->overwrite_from_save_all = from_save_all;
    ide->overwrite_revision = editor_document_revision(tab->editor->doc);
    wsap_modals_confirm_overwrite(ide, save_as ? "File Already Exists" :
                                  state.present ? "File Changed on Disk" : "File Removed",
                                  msg, state.present ? "Overwrite" : "Recreate",
                                  confirm_external_overwrite, ide);
    return true;
}

static void handle_save_conflict(wsap_ide *ide, wsap_tab *tab, bool interactive)
{
    if (!tab_is_dirty(tab) && reload_external_tab(ide, tab)) {
        wsap_ide_show_toast(ide, "Reloaded changes from disk", NULL);
        return;
    }
    if (!interactive || ide->modal_kind != WSAP_MODAL_NONE) {
        warn_external_change(ide, tab);
        return;
    }
    tab->disk_conflict = true;
    if (!request_overwrite(ide, tab, NULL, false))
        wsap_ide_show_toast(ide, "Cannot check the file on disk. Use Save As to keep your edits.", NULL);
}

static bool save_tab_write_version(wsap_ide *ide, wsap_tab *tab, bool notify_user,
                                   const struct editor_file_state *confirmed)
{
    if (!ide || !tab || !tab->editor || !tab->editor->doc) return false;
    const char *path = editor_document_path(tab->editor->doc);
    if (!path || !path[0]) {
        if (notify_user) {
            open_save_as_prompt_for(ide, tab, false);
        }
        return false;
    }
    bool ok = confirmed ? editor_document_save_confirmed(tab->editor->doc, confirmed)
                        : editor_document_save(tab->editor->doc);
    if (!ok && errno == ESTALE) {
        handle_save_conflict(ide, tab, notify_user && !ide->save_all_active);
        return false;
    }
    if (ok) {
        tab->recovered = tab->recovery_failed = false;
        tab->disk_conflict = false;
        if (ide->sym_index) {
            char norm[PATH_MAX];
            wsap_symbol_index_invalidate_path(ide->sym_index,
                                              realpath(path, norm) ? norm : path);
        }
        lsp_send_did_save_for_tab(ide, tab, path);
        if (tab == wsap_ide_active_tab(ide)) wsap_ide_refresh_git_for_active(ide);
        const char *error = apply_saved_config(ide, tab);
        if (notify_user) wsap_ide_rebuild_panes(ide);
        wsap_ide_update_title(ide);
        wsap_ide_update_statusbar(ide);
        if (error || notify_user) wsap_ide_show_toast(ide, error ? error : "Saved file", NULL);
    } else if (notify_user) {
        wsap_ide_show_toast(ide, "Save failed", NULL);
    }
    return ok;
}

static bool save_tab_write_now(wsap_ide *ide, wsap_tab *tab, bool notify_user)
{
    return save_tab_write_version(ide, tab, notify_user, NULL);
}

static uint64_t workspace_now_ms(const wsap_ide *ide)
{
    uint64_t now = (ide && ide->window)
        ? wui_tk_yasl_window_frame_time_ms(ide->window) : 0u;
    if (now == 0u) now = wsap_clock_ns() / 1000000u;
    return now;
}

static void fmt_save_clear_pending(wsap_ide *ide)
{
    if (!ide) return;
    ide->fmt_save_pending = false;
    ide->fmt_save_tab = NULL;
    ide->fmt_save_doc_rev = 0u;
    ide->fmt_save_deadline_ms = 0u;
    ide->fmt_save_req_id = 0;
    ide->fmt_save_session_id = 0u;
    ide->fmt_save_from_save_all = false;
}

static void save_all_report(wsap_ide *ide, bool ok, bool cancelled)
{
    if (!ide) return;
    ide->save_all_active = false;
    if (ide->save_as_from_save_all) {
        ide->save_as_target = NULL;
        ide->save_as_target_lost = false;
        ide->save_as_from_save_all = false;
    }
    if (ok) {
        wsap_ide_show_toast(ide, "Saved all files", NULL);
    } else if (cancelled) {
        wsap_ide_show_toast(ide, "Save All canceled", NULL);
    } else {
        wsap_ide_show_toast(ide, "Some files failed to save", NULL);
    }
    wsap_ide_rebuild_panes(ide);
}

static void cancel_format_save(wsap_ide *ide, const wsap_tab *tab)
{
    if (!tab || ide->fmt_save_tab != tab) return;
    bool batch = ide->fmt_save_from_save_all && ide->save_all_active;
    fmt_save_clear_pending(ide);
    if (batch) save_all_report(ide, false, true);
}

static bool save_all_continue(wsap_ide *ide);

static void finish_format_save(wsap_ide *ide, const wsap_lsp_response *resp)
{
    wsap_tab *tab = ide->fmt_save_tab;
    uint64_t expected_rev = ide->fmt_save_doc_rev;
    bool from_save_all = ide->fmt_save_from_save_all && ide->save_all_active;
    fmt_save_clear_pending(ide);

    if (!locate_tab(ide, tab, 0, NULL, NULL) || !tab->editor || !tab->editor->doc) {
        if (from_save_all) (void)save_all_continue(ide);
        return;
    }
    if (resp && !resp->has_error && resp->edit_count > 0u &&
        editor_document_revision(tab->editor->doc) == expected_rev &&
        !tab->editor->read_only && !editor_document_disk_changed(tab->editor->doc)) {
        wsap_dispatch_apply_lsp_edits(ide, tab->editor, resp->edits, resp->edit_count);
    }
    bool ok = save_tab_write_now(ide, tab, !from_save_all);
    if (from_save_all && ide->save_all_active) {
        if (!ok) save_all_report(ide, false, false);
        else (void)save_all_continue(ide);
    }
}

static void fmt_save_lsp_cb(const wsap_lsp_response *resp, void *ud)
{
    wsap_ide *ide = ud;
    if (!ide || !ide->fmt_save_pending || !resp ||
        resp->session_id != ide->fmt_save_session_id || resp->id != ide->fmt_save_req_id) return;
    finish_format_save(ide, workspace_now_ms(ide) < ide->fmt_save_deadline_ms ? resp : NULL);
}

static bool fmt_save_begin(wsap_ide *ide, wsap_tab *tab, bool from_save_all)
{
    if (!ide || !tab || !tab->editor || !tab->editor->doc ||
        ide->fmt_save_pending || tab->editor->read_only ||
        editor_document_disk_changed(tab->editor->doc)) {
        return false;
    }
    const char *path = editor_document_path(tab->editor->doc);
    if (!path || !path[0]) return false;
    wsap_lsp_client *client = lsp_client_for_editor(ide, tab->editor);
    if (!client) return false;
    char *uri = wsap_lsp_path_to_uri(path);
    if (!uri) return false;
    ide->fmt_save_pending = true;
    ide->fmt_save_tab = tab;
    ide->fmt_save_doc_rev = editor_document_revision(tab->editor->doc);
    ide->fmt_save_deadline_ms = workspace_now_ms(ide) + 400u;
    ide->fmt_save_session_id = wsap_lsp_client_session_id(client);
    ide->fmt_save_from_save_all = from_save_all;
    int64_t rid = wsap_lsp_formatting(
        client, uri,
        tab->editor->tab_size ? tab->editor->tab_size : 4u,
        tab->editor->soft_tabs, fmt_save_lsp_cb, ide);
    free(uri);
    if (rid > 0) {
        ide->fmt_save_req_id = rid;
        return true;
    }
    fmt_save_clear_pending(ide);
    return false;
}

bool wsap_ide_save_tab(wsap_ide *ide, wsap_tab *tab, bool format_first)
{
    if (!ide || !tab || close_in_progress(ide)) return false;
    if (tab->editor && editor_document_large_file(tab->editor->doc)) {
        wsap_ide_show_toast(ide, "File is read-only. Run Editor: Enable Large File Editing first.", NULL);
        return false;
    }
    if (tab->kind == WSAP_ITEM_KEYMAP) {
        bool saved = wsap_ide_save_keymap(ide);
        wsap_ide_show_toast(ide, saved ? "Saved keymap.json" : "Failed to save keymap.json", NULL);
        return saved;
    }
    if (tab->kind == WSAP_ITEM_SETTINGS) {
        bool saved = wsap_ide_save_settings(ide);
        wsap_ide_show_toast(ide, saved ? "Settings saved" : "Failed to save settings", NULL);
        return saved;
    }
    if (!tab->editor || !tab->editor->doc || tab->diff_view) return false;
    const char *path = editor_document_path(tab->editor->doc);
    if (!path || !path[0]) {
        open_save_as_prompt_for(ide, tab, false);
        return false;
    }
    cancel_format_save(ide, tab);
    if (format_first && ide->settings.format_on_save && !tab->editor->read_only &&
        !ide->fmt_save_pending && fmt_save_begin(ide, tab, false)) {
        return true;
    }
    return save_tab_write_now(ide, tab, true);
}

static bool save_all_continue(wsap_ide *ide)
{
    if (!ide || !ide->pane_root) return false;
    for (wsap_pane_node *leaf = wsap_pane_first_leaf(ide->pane_root); leaf; leaf = wsap_pane_next_leaf(leaf)) {
        for (size_t ti = 0u; ti < leaf->pane->tab_count; ti++) {
            wsap_tab *t = leaf->pane->tabs[ti];
            if (!t || !t->editor || !t->editor->doc || !tab_is_dirty(t)) continue;
            if (t->editor->read_only) continue;
            const char *path = editor_document_path(t->editor->doc);
            if (!path || !path[0]) {
                open_save_as_prompt_for(ide, t, true);
                return false;
            }
            if (ide->settings.format_on_save && !ide->fmt_save_pending &&
                fmt_save_begin(ide, t, true)) {
                return true;
            }
            if (!save_tab_write_now(ide, t, false)) {
                save_all_report(ide, false, false);
                return false;
            }
        }
    }
    save_all_report(ide, true, false);
    return true;
}

bool wsap_ide_save_all(wsap_ide *ide)
{
    if (!ide || !ide->pane_root) return false;
    if (ide->save_all_active || close_in_progress(ide)) return false;
    ide->save_all_active = true;
    if (ide->fmt_save_pending) {
        ide->fmt_save_from_save_all = true;
        return true;
    }
    return save_all_continue(ide);
}

static bool restore_closed_reports(wsap_ide *ide, const wsap_tab *tab)
{
    const char *path = diagnostic_path(tab);
    if (!ide->problems.size || !path || find_editor_tab(ide, path, tab, NULL)) return false;
    return wsap_problems_set_open(&ide->problems, path, false, NULL, NULL);
}

static bool unbind_language_server(wsap_ide *ide, wsap_tab *target)
{
    cancel_format_save(ide, target);
    lsp_send_did_close_for_tab(ide, target, target->path);
    wsap_dispatch_invalidate_tab(ide, target);
    discard_pending_diagnostics(target, 0);
    clear_lsp_doc_features(target);
    if (ide->hover_req_ev == target->editor) ide->hover_req_ev = NULL;
    wsap_editor_view_dismiss_hover(target->editor);
    wsap_editor_view_popup_dismiss(target->editor);
    bool had_reports = editor_diagnostics_count(target->editor->diagnostics) != 0;
    editor_diagnostics_clear(target->editor->diagnostics);
    return had_reports;
}

void wsap_ide_set_active_language(wsap_ide *ide, enum wsap_lang lang)
{
    wsap_tab *tab = wsap_ide_active_tab(ide);
    if (!tab || !tab->editor || !tab->editor->syntax || wsap_syntax_lang(tab->editor->syntax) == lang)
        return;
    bool reports = unbind_language_server(ide, tab);
    wsap_editor_view_set_lang(tab->editor, lang);
    wsap_ide_ensure_lsp_for_active(ide);
    wsap_panels_outline_changed(ide);
    if (reports) wsap_ide_refresh_diagnostics(ide);
    wsap_ide_update_statusbar(ide);
}

static void clear_editor_git_state(wsap_tab *tab)
{
    wsap_blame_job_release(tab->blame_cache);
    tab->blame_cache = NULL;
    wsap_diff_hunks_clear(&tab->editor->diff_hunks);
    wsap_editor_view_clear_blame(tab->editor);
}

/* The document already owns its new path. Refresh path-dependent services
 * without replacing the buffer, undo history, selection, or viewport. */
static bool bind_editor_path(wsap_ide *ide, wsap_tab *target, char *new_path, char *new_title)
{
    bool had_reports = unbind_language_server(ide, target);
    had_reports |= restore_closed_reports(ide, target);
    clear_editor_git_state(target);
    wsap_editor_view_set_change_base(target->editor, NULL);
    target->disk_conflict = editor_document_disk_changed(target->editor->doc);
    free(target->untitled_root);
    target->untitled_root = NULL;
    free(target->path);
    free(target->title);
    target->path = new_path;
    set_diagnostic_alias(target);
    had_reports |= wsap_problems_set_open(&ide->problems, diagnostic_path(target), true, NULL, NULL);
    target->title = new_title;
    if (target->preview_count) {
        for (wsap_pane_node *n = wsap_pane_first_leaf(ide->pane_root); n; n = wsap_pane_next_leaf(n)) {
            for (size_t i = 0; i < n->pane->tab_count; ++i) {
                wsap_tab *tab = n->pane->tabs[i];
                if (tab->preview_source_id != target->id) continue;
                char **path = tab->md_view ? &tab->md_view->source_path :
                              tab->img_view ? &tab->img_view->source_path : &tab->table_view->source_path;
                free(*path);
                free(tab->path);
                free(tab->title);
                *path = strdup(new_path);
                tab->path = strdup(new_path);
                tab->title = strdup(new_title);
                refresh_preview(ide, tab, target);
            }
        }
    }
    if (wsap_ide_active_tab(ide) == target) target->last_visit = ++ide->file_visit;
    for (size_t i = 0; i < ide->nav_count; ++i) {
        wsap_nav_entry *entry = &ide->nav_hist[i];
        if (entry->tab_id != target->id) continue;
        free(entry->path);
        entry->path = strdup(new_path);
    }
    wsap_editor_view_set_lang(target->editor, wsap_editor_view_detect_lang(target->editor));
    const char *lang = lsp_lang_id(wsap_syntax_lang(target->editor->syntax));
    wsap_lsp_pool_slot *slot = lsp_slot_for_file(ide, lang, new_path);
    if (slot) {
        if (slot->initialized) lsp_send_did_open_for_client(slot->primary, lang, target);
        if (slot->aux_initialized) lsp_send_did_open_for_client(slot->aux, lang, target);
        schedule_lsp_doc_features(ide, target, 150u);
    }
    return had_reports;
}

static bool save_as_version(wsap_ide *ide, wsap_tab *target, const char *path,
                            bool from_save_all, const struct editor_file_state *expected)
{
    cancel_format_save(ide, target);
    const char *current = editor_document_path(target->editor->doc);
    bool untitled = !current || !*current;
    char resolved[PATH_MAX];
    if (untitled && !wsap_path_absolute(path)) {
        const char *root = untitled_save_root(ide, target);
        if (root) {
            if (!path_join_name(root, path, resolved, sizeof(resolved))) {
                wsap_ide_show_toast(ide, "Save path is too long", NULL);
                if (from_save_all) save_all_report(ide, false, false);
                return false;
            }
            path = resolved;
        }
    }
    if (current && !strcmp(current, path)) {
        bool saved = save_tab_write_now(ide, target, !from_save_all);
        if (from_save_all) {
            if (!saved) save_all_report(ide, false, false);
            else (void)save_all_continue(ide);
        }
        return saved;
    }
    if (find_editor_tab(ide, path, target, NULL)) {
        if (from_save_all) save_all_report(ide, false, false);
        wsap_ide_show_toast(ide, "That file is already open in another tab", NULL);
        return false;
    }
    /* Allocate both labels before the write commits the new document path. */
    char *new_path = strdup(path);
    char *new_title = strdup(basename_of(path));
    if (!new_path || !new_title || !editor_document_save_as_checked(target->editor->doc, path, expected)) {
        bool conflict = new_path && new_title && errno == ESTALE;
        free(new_path);
        free(new_title);
        if (conflict && request_overwrite(ide, target, path, from_save_all)) return false;
        if (from_save_all) save_all_report(ide, false, false);
        wsap_ide_show_toast(ide, "Save As failed", NULL);
        return false;
    }
    target->recovered = target->recovery_failed = false;
    bool had_reports = bind_editor_path(ide, target, new_path, new_title);
    path = target->path;
    wsap_modals_invalidate_file_cache(ide);
    if (wsap_project_root_for_path(ide->project, path) && wsap_project_refresh(ide->project)) {
        if (target == wsap_ide_active_tab(ide)) wsap_ide_reveal_path_in_tree(ide, path, false);
        int dock = wsap_ide_dock_of_panel(ide, WSAP_PANEL_FILES);
        if (dock >= 0 && ide->dock_active_panel[dock] == WSAP_PANEL_FILES)
            wsap_panels_rebuild_slot(ide, dock);
    }
    if (ide->sym_index) {
        char norm[PATH_MAX];
        wsap_symbol_index_invalidate_path(ide->sym_index,
                                          realpath(path, norm) ? norm : path);
    }
    lsp_send_did_save_for_tab(ide, target, path);
    if (target == wsap_ide_active_tab(ide)) {
        wsap_ide_refresh_git_for_active(ide);
        wsap_ide_ensure_lsp_for_active(ide);
    }
    const char *error = apply_saved_config(ide, target);
    if (had_reports) wsap_ide_refresh_diagnostics(ide);
    wsap_ide_mark_session_dirty(ide);
    wsap_ide_rebuild_panes(ide);
    wsap_ide_update_title(ide);
    wsap_ide_update_statusbar(ide);
    if (from_save_all && ide->save_all_active) {
        (void)save_all_continue(ide);
    } else {
        wsap_ide_show_toast(ide, error ? error : "Saved file", NULL);
    }
    return true;
}

static void confirm_external_overwrite(enum wsap_dirty_choice choice, void *ud)
{
    wsap_ide *ide = ud;
    wsap_tab *tab = ide->overwrite_target;
    char *path = ide->overwrite_path;
    bool from_save_all = ide->overwrite_from_save_all && ide->save_all_active;
    struct editor_file_state expected = ide->overwrite_state;
    ide->overwrite_target = NULL;
    ide->overwrite_path = NULL;
    ide->overwrite_from_save_all = false;
    bool saved = false;
    if (choice != WSAP_DIRTY_SAVE) {
        if (from_save_all) save_all_report(ide, false, true);
    } else if (!locate_tab(ide, tab, 0, NULL, NULL) || (!path && !tab->disk_conflict) ||
               !tab->editor || !tab->editor->doc ||
               editor_document_revision(tab->editor->doc) != ide->overwrite_revision) {
        if (from_save_all) save_all_report(ide, false, true);
        wsap_ide_show_toast(ide, "File changed or closed. Save canceled.", NULL);
    } else if (path) {
        saved = save_as_version(ide, tab, path, from_save_all, &expected);
    } else {
        saved = save_tab_write_version(ide, tab, true, &expected);
    }
    free(path);
    finish_close_save(ide, tab, saved);
}

static wsap_tab *take_save_as_target(wsap_ide *ide, bool *from_save_all)
{
    wsap_tab *target = ide->save_as_target;
    if (!target && !ide->save_as_target_lost) target = wsap_ide_active_tab(ide);
    *from_save_all = ide->save_as_from_save_all && ide->save_all_active;
    ide->save_as_target = NULL;
    ide->save_as_target_lost = false;
    ide->save_as_from_save_all = false;
    return target;
}

bool wsap_ide_confirm_save_as(wsap_ide *ide, const char *path)
{
    if (!ide || ide->overwrite_target) return false;
    bool from_save_all;
    wsap_tab *target = take_save_as_target(ide, &from_save_all);
    bool saved = false;
    if (!path || !*path || !locate_tab(ide, target, 0, NULL, NULL) ||
        !target->editor || !target->editor->doc) {
        if (from_save_all) save_all_report(ide, false, true);
        else if (path && *path) wsap_ide_show_toast(ide, "Save As failed", NULL);
    } else {
        struct editor_file_state absent = {0};
        saved = save_as_version(ide, target, path, from_save_all, &absent);
    }
    finish_close_save(ide, target, saved);
    return saved;
}

void wsap_ide_cancel_save_as(wsap_ide *ide)
{
    if (!ide) return;
    if (ide->save_as_target && ide->save_as_target == ide->pending_close_tab)
        cancel_pending_close(ide);
    bool from_save_all;
    take_save_as_target(ide, &from_save_all);
    if (from_save_all) save_all_report(ide, false, true);
}

bool wsap_ide_has_dirty_tabs(const wsap_ide *ide)
{
    if (!ide || !ide->pane_root) return false;
    for (wsap_pane_node *leaf = wsap_pane_first_leaf(ide->pane_root); leaf; leaf = wsap_pane_next_leaf(leaf)) {
        for (size_t ti = 0u; ti < leaf->pane->tab_count; ti++) {
            if (tab_is_dirty(leaf->pane->tabs[ti])) return true;
        }
    }
    return false;
}

static void cancel_pending_close(wsap_ide *ide)
{
    if (!ide || ide->pending_close_kind == WSAP_CLOSE_NONE) return;
    for (wsap_pane_node *leaf = wsap_pane_first_leaf(ide->pane_root); leaf; leaf = wsap_pane_next_leaf(leaf)) {
        for (size_t i = 0; i < leaf->pane->tab_count; i++) {
            wsap_tab *tab = leaf->pane->tabs[i];
            tab->close_requested = tab->discard_requested = false;
        }
    }
    ide->pending_close_kind = WSAP_CLOSE_NONE;
    ide->pending_close_tab = NULL;
    ide->dirty_prompt_active = false;
    ide->pending_close_pinned = false;
    free(ide->pending_close_root);
    ide->pending_close_root = NULL;
}

typedef struct close_changes {
    bool tabs, active, diagnostics, cancel_save_all;
} close_changes;

static void remove_tab(wsap_ide *ide, wsap_pane *pane, size_t index, close_changes *changes)
{
    wsap_tab *t = pane->tabs[index];
    changes->tabs = true;
    changes->active |= t == wsap_ide_active_tab(ide);
    if (t->editor && editor_diagnostics_count(t->editor->diagnostics))
        changes->diagnostics = true;
    if (ide->fmt_save_tab == t) {
        changes->cancel_save_all = ide->fmt_save_from_save_all && ide->save_all_active;
        fmt_save_clear_pending(ide);
    }
    if (ide->save_as_target == t) {
        ide->save_as_target = NULL;
        ide->save_as_target_lost = true;
    }
    wsap_dispatch_invalidate_tab(ide, t);
    disconnect_previews(ide, t);
    if (t->editor) {
        lsp_send_did_close_for_tab(ide, t, editor_document_path(t->editor->doc));
        changes->diagnostics |= restore_closed_reports(ide, t);
    }
    if (t->kind == WSAP_ITEM_TERMINAL)
        remember_closed_item(ide, t->kind, wsap_term_cwd(t->term), NULL);
    else if (t->path)
        remember_closed_item(ide, t->kind, strdup(t->path), t);
    if (ide->ctx_term_view == t->term_view) ide->ctx_term_view = NULL;
    if (ide->hover_req_ev == t->editor) ide->hover_req_ev = NULL;
    if (t->editor && ide->dap_hover_ev == t->editor) {
        ide->dap_hover_ev = NULL;
        ide->dap_hover_pending = false;
    }
    /* A later Cancel in a multi-tab prompt must keep earlier drafts. */
    if (t->editor && editor_document_has_draft(t->editor->doc))
        editor_document_journal_commit(t->editor->doc);
    detach_tab_widget(t);
    tab_destroy(pane_remove_tab_ptr(pane, index));
}

static void refresh_after_close(wsap_ide *ide, const close_changes *changes)
{
    if (!changes->tabs) return;
    /* Rebuilding prunes empty panes. Finish every removal before pruning. */
    wsap_ide_rebuild_panes(ide);
    if (changes->active) sync_active_tab(ide);
    else {
        wsap_ide_update_title(ide);
        wsap_ide_update_statusbar(ide);
        wsap_ide_mark_session_dirty(ide);
    }
    if (changes->diagnostics) wsap_ide_refresh_diagnostics(ide);
    wsap_panels_rebuild_for(ide, WSAP_PANEL_FILES);
    if (changes->cancel_save_all && ide->save_all_active) save_all_report(ide, false, true);
}

static wsap_pane_node *find_pane_node(wsap_pane_node *root, const wsap_pane *target);
static bool path_is_same_or_descendant(const char *parent, const char *candidate);
static void close_folder_immediate(wsap_ide *ide, size_t root_index);
static void close_all_folders_immediate(wsap_ide *ide);

static bool tab_under_root(const wsap_tab *tab, const char *root_path)
{
    const char *path = tab->path ? tab->path : tab->untitled_root;
    return path && root_path && path_is_same_or_descendant(root_path, path);
}

static bool close_targets_tab(const wsap_ide *ide, const wsap_tab *tab)
{
    switch (ide->pending_close_kind) {
    case WSAP_CLOSE_TABS:
        return tab->close_requested && (!tab->pinned || ide->pending_close_pinned);
    case WSAP_CLOSE_FOLDER:
        return tab_under_root(tab, ide->pending_close_root);
    case WSAP_CLOSE_ALL_FOLDERS:
        for (size_t i = 0; i < wsap_project_root_count(ide->project); i++)
            if (tab_under_root(tab, wsap_project_root_path(ide->project, i))) return true;
        return false;
    case WSAP_CLOSE_QUIT:
        return true;
    default:
        return false;
    }
}

static void continue_pending_close(wsap_ide *ide);

static void finish_close_save(wsap_ide *ide, wsap_tab *target, bool saved)
{
    if (!target || ide->pending_close_tab != target) return;
    if (!saved) {
        if (ide->save_as_target != target && ide->overwrite_target != target)
            cancel_pending_close(ide);
        return;
    }
    ide->pending_close_tab = NULL;
    continue_pending_close(ide);
}

static void on_dirty_choice_cb(enum wsap_dirty_choice choice, void *ud)
{
    wsap_ide *ide = ud;
    if (!ide || !ide->dirty_prompt_active) return;
    ide->dirty_prompt_active = false;
    wsap_tab *tab = ide->pending_close_tab;
    if (choice == WSAP_DIRTY_CANCEL || !locate_tab(ide, tab, 0, NULL, NULL)) {
        cancel_pending_close(ide);
        return;
    }
    if (close_targets_tab(ide, tab) && tab_is_dirty(tab) &&
        tab->close_revision == editor_document_revision(tab->editor->doc)) {
        if (choice == WSAP_DIRTY_SAVE) {
            finish_close_save(ide, tab, save_tab_write_now(ide, tab, true));
            return;
        }
        tab->discard_requested = true;
    }
    ide->pending_close_tab = NULL;
    continue_pending_close(ide);
}

static void continue_pending_close(wsap_ide *ide)
{
    wsap_close_op_kind kind = (wsap_close_op_kind)ide->pending_close_kind;
    if (kind == WSAP_CLOSE_NONE) return;
    if (ide->fmt_save_tab && (ide->save_all_active || close_targets_tab(ide, ide->fmt_save_tab)))
        cancel_format_save(ide, ide->fmt_save_tab);
    size_t root_idx = 0;
    if (kind == WSAP_CLOSE_FOLDER) {
        size_t count = wsap_project_root_count(ide->project);
        while (root_idx < count &&
               strcmp(ide->pending_close_root, wsap_project_root_path(ide->project, root_idx)))
            root_idx++;
        if (root_idx == count) {
            cancel_pending_close(ide);
            return;
        }
    }
    if (!ide->headless && ide->modal_overlay) {
        for (wsap_pane_node *leaf = wsap_pane_first_leaf(ide->pane_root); leaf; leaf = wsap_pane_next_leaf(leaf)) {
            for (size_t i = 0; i < leaf->pane->tab_count; i++) {
                wsap_tab *tab = leaf->pane->tabs[i];
                if (!tab_is_dirty(tab) || !close_targets_tab(ide, tab)) continue;
                uint64_t revision = editor_document_revision(tab->editor->doc);
                if (tab->discard_requested && tab->close_revision == revision) continue;
                tab->close_revision = revision;
                tab->discard_requested = false;
                ide->pending_close_tab = tab;
                ide->dirty_prompt_active = true;
                const char *name = tab->title && tab->title[0] ? tab->title : "Untitled";
                const char *verb = kind == WSAP_CLOSE_QUIT ? "quitting" :
                                   kind == WSAP_CLOSE_TABS ? "closing" : "closing the folder";
                char msg[256];
                snprintf(msg, sizeof(msg), "Save changes to '%s' before %s?", name, verb);
                wsap_modals_confirm_dirty(ide, "Unsaved Changes", msg, on_dirty_choice_cb, ide);
                return;
            }
        }
    }

    /* A later Cancel must keep even the tabs marked for discard so far. */
    close_changes changes = {0};
    for (wsap_pane_node *leaf = wsap_pane_first_leaf(ide->pane_root); leaf; leaf = wsap_pane_next_leaf(leaf)) {
        wsap_pane *pane = leaf->pane;
        for (size_t i = pane->tab_count; i-- > 0;) {
            wsap_tab *tab = pane->tabs[i];
            if ((kind == WSAP_CLOSE_TABS || (tab->discard_requested && tab_is_dirty(tab))) &&
                close_targets_tab(ide, tab))
                remove_tab(ide, pane, i, &changes);
        }
    }
    cancel_pending_close(ide);
    refresh_after_close(ide, &changes);
    if (kind == WSAP_CLOSE_FOLDER) close_folder_immediate(ide, root_idx);
    else if (kind == WSAP_CLOSE_ALL_FOLDERS) close_all_folders_immediate(ide);
    else if (kind == WSAP_CLOSE_QUIT) ide->quit_requested = true;
}

static bool close_in_progress(const wsap_ide *ide)
{
    return ide->pending_close_kind != WSAP_CLOSE_NONE || ide->overwrite_target ||
           ide->prompt_kind == WSAP_PROMPT_SAVE_AS ||
           ide->prompt_kind == WSAP_PROMPT_SAVE_RECORDING;
}

static void begin_quit(wsap_ide *ide)
{
    ide->pending_close_kind = WSAP_CLOSE_QUIT;
    continue_pending_close(ide);
}

static void quit_recording_choice(enum wsap_dirty_choice choice, void *ud)
{
    wsap_ide *ide = ud;
    /* Keep the recording until shutdown in case a later tab prompt cancels the quit. */
    if (choice == WSAP_DIRTY_DISCARD) begin_quit(ide);
    if (choice == WSAP_DIRTY_SAVE) wsap_recording_request_save(ide, true);
}

void wsap_ide_request_quit(wsap_ide *ide)
{
    if (!ide || close_in_progress(ide)) return;
    if (ide->recording_export) {
        ide->quit_after_recording_save = true;
    } else if (wsap_recording_pending(ide)) {
        wsap_modals_confirm_dirty(ide, "Performance Recording",
                                  "Save the performance recording before quitting?",
                                  quit_recording_choice, ide);
    } else {
        begin_quit(ide);
    }
}

static void write_and_close(wsap_ide *ide, wsap_tab *tab)
{
    if (close_in_progress(ide)) return;
    cancel_format_save(ide, tab);
    ide->pending_close_kind = WSAP_CLOSE_TABS;
    ide->pending_close_pinned = true;
    ide->pending_close_tab = tab;
    tab->close_requested = true;
    finish_close_save(ide, tab, save_tab_write_now(ide, tab, true));
}

void wsap_ide_close_tab(wsap_ide *ide, wsap_pane *pane, size_t index, bool force)
{
    if (!ide || !pane || index >= pane->tab_count) return;
    wsap_tab *tab = pane->tabs[index];
    if (force) {
        if (ide->overwrite_target == tab || (ide->pending_close_tab == tab && ide->dirty_prompt_active))
            wsap_modals_close(ide);
        if (ide->pending_close_tab == tab) cancel_pending_close(ide);
        close_changes changes = {0};
        remove_tab(ide, pane, index, &changes);
        refresh_after_close(ide, &changes);
        return;
    }
    if (close_in_progress(ide)) return;
    if (tab->pinned) {
        wsap_ide_show_toast(ide, "Tab is pinned", NULL);
        return;
    }
    ide->pending_close_kind = WSAP_CLOSE_TABS;
    tab->close_requested = true;
    continue_pending_close(ide);
}

void wsap_ide_close_items(wsap_ide *ide, wsap_pane *pane, wsap_action_id action, bool include_pinned)
{
    if (!ide || !pane || close_in_progress(ide)) return;
    bool workspace = action == WSAP_ACT_WORKSPACE_CLOSE_ALL_ITEMS_AND_PANES ||
                     action == WSAP_ACT_WORKSPACE_CLOSE_INACTIVE_TABS_AND_PANES;
    ide->pending_close_kind = WSAP_CLOSE_TABS;
    ide->pending_close_pinned = include_pinned;
    for (wsap_pane_node *leaf = wsap_pane_first_leaf(ide->pane_root); leaf; leaf = wsap_pane_next_leaf(leaf)) {
        wsap_pane *p = leaf->pane;
        if (!workspace && p != pane) continue;
        for (size_t i = 0; i < p->tab_count; i++) {
            wsap_tab *tab = p->tabs[i];
            if (!include_pinned && tab->pinned) {
                if (action == WSAP_ACT_PANE_CLOSE_ACTIVE_ITEM && i == p->active_index)
                    wsap_ide_show_toast(ide, "Tab is pinned", NULL);
                continue;
            }
            bool active = p == pane && i == p->active_index;
            tab->close_requested =
                action == WSAP_ACT_WORKSPACE_CLOSE_ALL_ITEMS_AND_PANES ||
                action == WSAP_ACT_PANE_CLOSE_ALL_ITEMS ||
                (action == WSAP_ACT_PANE_CLOSE_ACTIVE_ITEM && active) ||
                (action == WSAP_ACT_PANE_CLOSE_CLEAN_ITEMS && !tab_is_dirty(tab)) ||
                (action == WSAP_ACT_PANE_CLOSE_ITEMS_TO_THE_LEFT && i < p->active_index) ||
                (action == WSAP_ACT_PANE_CLOSE_ITEMS_TO_THE_RIGHT && i > p->active_index) ||
                (action == WSAP_ACT_PANE_CLOSE_OTHER_ITEMS && !active) ||
                (action == WSAP_ACT_WORKSPACE_CLOSE_INACTIVE_TABS_AND_PANES && !active);
        }
    }
    continue_pending_close(ide);
}

void wsap_ide_close_other_tabs(wsap_ide *ide, wsap_pane *pane)
{
    wsap_ide_close_items(ide, pane, WSAP_ACT_PANE_CLOSE_OTHER_ITEMS, false);
}

void wsap_ide_close_side_tabs(wsap_ide *ide, wsap_pane *pane, bool right_side)
{
    wsap_ide_close_items(ide, pane, right_side ? WSAP_ACT_PANE_CLOSE_ITEMS_TO_THE_RIGHT
                                             : WSAP_ACT_PANE_CLOSE_ITEMS_TO_THE_LEFT, false);
}

void wsap_ide_close_clean_tabs(wsap_ide *ide, wsap_pane *pane)
{
    wsap_ide_close_items(ide, pane, WSAP_ACT_PANE_CLOSE_CLEAN_ITEMS, false);
}

void wsap_ide_close_all_tabs(wsap_ide *ide, wsap_pane *pane)
{
    wsap_ide_close_items(ide, pane, WSAP_ACT_PANE_CLOSE_ALL_ITEMS, false);
}

/* Tab activation updates one counter. Only the picker pays for collecting
 * paths. The existing tab records already follow file and directory renames. */
static void add_recent_file(wsap_recent_file *out, size_t *count, size_t capacity,
                            wsap_recent_file item)
{
    size_t n = *count;
    if (n == capacity && item.last_visit <= out[n - 1].last_visit) return;
    size_t insert = 0;
    while (insert < n && out[insert].last_visit >= item.last_visit) ++insert;
    size_t end = 0;
    while (end < n && strcmp(out[end].path, item.path)) ++end;
    if (end < n) {
        if (end < insert || (out[end].tab && !item.tab)) return;
    } else if (n < capacity) {
        ++*count;
    } else {
        --end;
    }
    if (end > insert) memmove(out + insert + 1, out + insert, (end - insert) * sizeof(*out));
    out[insert] = item;
}

size_t wsap_ide_recent_files(const wsap_ide *ide, wsap_recent_file *out, size_t capacity)
{
    if (!ide || !out || !capacity) return 0;
    size_t n = 0;
    for (wsap_pane_node *node = wsap_pane_first_leaf(ide->pane_root); node; node = wsap_pane_next_leaf(node)) {
        const wsap_pane *pane = node->pane;
        for (size_t i = 0; i < pane->tab_count; ++i) {
            const wsap_tab *tab = pane->tabs[i];
            if (is_file_tab(tab->kind) && tab->path && *tab->path)
                add_recent_file(out, &n, capacity, (wsap_recent_file){tab->path, tab, tab->last_visit});
        }
    }
    for (size_t i = ide->closed_count; i; --i) {
        const wsap_closed_tab *tab = &ide->closed_tabs[i - 1];
        if (is_file_tab(tab->kind) && tab->path && *tab->path)
            add_recent_file(out, &n, capacity, (wsap_recent_file){tab->path, NULL, tab->last_visit});
    }
    return n;
}

static bool restore_file(wsap_ide *ide, const char *path, wsap_editor_position position)
{
    wsap_tab *tab = wsap_ide_open_file(ide, path, 0, 0);
    if (tab && tab->editor) {
        restore_editor_position(tab->editor, position);
        nav_record(ide, tab, tab_caret(tab), true);
        wsap_ide_update_statusbar(ide);
    }
    return tab != NULL;
}

static wsap_closed_tab take_closed_tab(wsap_ide *ide, size_t index)
{
    wsap_closed_tab *item = &ide->closed_tabs[index];
    wsap_closed_tab closed = *item;
    --ide->closed_count;
    if (index < ide->closed_count)
        memmove(item, item + 1, (ide->closed_count - index) * sizeof(*item));
    return closed;
}

const wsap_tab *wsap_ide_last_file_tab(const wsap_ide *ide, const char *path,
                                       wsap_pane **out, size_t *idx)
{
    if (!ide || !path || !*path) return NULL;
    wsap_pane *found = NULL;
    size_t index = 0;
    for (wsap_pane_node *node = wsap_pane_first_leaf(ide->pane_root); node; node = wsap_pane_next_leaf(node)) {
        wsap_pane *pane = node->pane;
        for (size_t i = 0; i < pane->tab_count; ++i) {
            const wsap_tab *tab = pane->tabs[i];
            if (is_file_tab(tab->kind) && tab->path && !strcmp(tab->path, path) &&
                (!found || found->tabs[index]->last_visit < tab->last_visit)) {
                found = pane;
                index = i;
            }
        }
    }
    if (!found) return NULL;
    if (out) *out = found;
    if (idx) *idx = index;
    return found->tabs[index];
}

bool wsap_ide_open_recent_file(wsap_ide *ide, const char *path)
{
    if (!ide || !path || !*path) return false;
    wsap_pane *found;
    size_t index;
    if (wsap_ide_last_file_tab(ide, path, &found, &index)) {
        wsap_ide_visit_tab(ide, found, index);
        return true;
    }
    struct stat st;
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) {
        wsap_ide_show_toast(ide, "Recent file is no longer available", NULL);
        return false;
    }
    size_t latest = SIZE_MAX;
    for (size_t i = ide->closed_count; i; --i) {
        const wsap_closed_tab *closed = &ide->closed_tabs[i - 1];
        if (latest != SIZE_MAX && closed->last_visit <= ide->closed_tabs[latest].last_visit) continue;
        if (is_file_tab(closed->kind) && !strcmp(closed->path, path)) latest = i - 1;
    }
    if (latest == SIZE_MAX) return wsap_ide_open_file(ide, path, 0, 0) != NULL;
    if (!restore_file(ide, path, ide->closed_tabs[latest].position)) return false;
    free(take_closed_tab(ide, latest).path);
    return true;
}

void wsap_ide_reopen_closed_tab(wsap_ide *ide)
{
    if (!ide || ide->closed_count == 0u) return;
    bool terminal = ide->focus_part == WSAP_FOCUS_TERMINAL;
    if (terminal && ide->headless) return;
    size_t i = ide->closed_count;
    while (i && (ide->closed_tabs[i - 1u].kind == WSAP_ITEM_TERMINAL) != terminal) --i;
    if (!i) return;
    wsap_closed_tab ct = take_closed_tab(ide, i - 1);
    if (terminal) {
        const char *cwd = is_dir_path(ct.path) ? ct.path : NULL;
        bool dock = wsap_dock_is_open(ide, ide->focused_dock) &&
                    ide->dock_active_panel[ide->focused_dock] == WSAP_PANEL_TERMINAL;
        if (dock ? !new_dock_terminal_at(ide, cwd, true) : !open_terminal_tab_at(ide, NULL, NULL, cwd)) {
            wsap_ide_show_toast(ide, "Could not reopen terminal", NULL);
            remember_closed_item(ide, ct.kind, ct.path, NULL);
            return;
        }
    } else if (is_file_tab(ct.kind)) {
        restore_file(ide, ct.path, ct.position);
    } else {
        wsap_ide_open_special_tab(ide, ct.kind, basename_of(ct.path), ct.path);
    }
    free(ct.path);
}

void wsap_ide_toggle_tab_pin(wsap_ide *ide, wsap_tab *tab)
{
    if (!ide || !tab) return;
    tab->pinned = !tab->pinned;
    wsap_ide_rebuild_panes(ide);
    wsap_ide_mark_session_dirty(ide);
}

void wsap_ide_activate_tab(wsap_ide *ide, wsap_pane *pane, size_t index)
{
    if (!ide || !pane || index >= pane->tab_count) return;
    wsap_ide_cancel_chord(ide);
    if (wsap_ide_active_tab(ide) != pane->tabs[index]) wsap_dispatch_cancel_lookups(ide);
    ide->active_pane = pane;
    pane->active_index = index;
    wsap_tab *tab = pane->tabs[index];
    if (tab->preview_source_id)
        refresh_preview(ide, tab, wsap_ide_tab_by_id(ide, tab->preview_source_id, NULL, NULL));
    pane->tab_strip.reveal = true;
    rebuild_panes(ide, true);
    sync_active_tab(ide);
}

void wsap_ide_visit_tab(wsap_ide *ide, wsap_pane *pane, size_t index)
{
    if (!ide || !pane || index >= pane->tab_count) return;
    wsap_tab *source = wsap_ide_active_tab(ide);
    wsap_tab *target = pane->tabs[index];
    if (source != target && (target->editor || is_view_stop(target->kind)))
        record_jump(ide, source, tab_caret(source), target);
    wsap_ide_activate_tab(ide, pane, index);
}

void wsap_ide_swap_tab(wsap_ide *ide, wsap_pane *pane, int delta)
{
    if (!ide || !pane || pane->tab_count < 2u) return;
    size_t cur = pane->active_index;
    int target = (int)cur + delta;
    if (target < 0 || (size_t)target >= pane->tab_count) return;
    wsap_tab *tmp = pane->tabs[cur];
    pane->tabs[cur] = pane->tabs[target];
    pane->tabs[target] = tmp;
    pane->active_index = (size_t)target;
    pane->tab_strip.reveal = true;
    wsap_ide_rebuild_panes(ide);
    wsap_ide_mark_session_dirty(ide);
}

static bool transfer_tab(wsap_ide *ide, wsap_pane *from, size_t index, wsap_pane *to, size_t insert)
{
    if (!from || !to || index >= from->tab_count) return false;
    if (from == to) {
        if (insert > index) --insert;
        if (insert == index || from->tab_count == 1) {
            wsap_ide_activate_tab(ide, to, index);
            return true;
        }
    } else if (!pane_reserve(to, 1)) {
        return false;
    }

    /* Reserve before detaching. Removing a tab from the same pane already
     * guarantees a free slot, and activation prunes any empty source pane. */
    wsap_tab *tab = pane_remove_tab_ptr(from, index);
    detach_tab_widget(tab);
    (void)pane_insert_tab(to, tab, insert);
    wsap_ide_activate_tab(ide, to, to->active_index);
    return true;
}

bool wsap_ide_move_tab_to_split(wsap_ide *ide, wsap_pane *source, size_t index, bool previous)
{
    if (!ide || !source || index >= source->tab_count) return false;
    wsap_pane_node *first = wsap_pane_first_leaf(ide->pane_root);
    if (!first || !first->parent) return false;
    for (wsap_pane_node *node = first; node;) {
        wsap_pane_node *next = wsap_pane_next_leaf(node);
        wsap_pane_node *neighbor = next ? next : first;
        if ((previous ? neighbor : node)->pane == source) {
            wsap_pane *dest = (previous ? node : neighbor)->pane;
            return transfer_tab(ide, source, index, dest, dest->tab_count);
        }
        node = next;
    }
    return false;
}

static wsap_pane_node *find_pane_node(wsap_pane_node *root, const wsap_pane *target)
{
    if (!root || !target) return NULL;
    if (root->pane == target) return root;
    wsap_pane_node *n = find_pane_node(root->first, target);
    return n ? n : find_pane_node(root->second, target);
}

wsap_pane *wsap_ide_pane_at(const wsap_ide *ide, size_t index)
{
    if (!ide) return NULL;
    wsap_pane_node *node = wsap_pane_first_leaf(ide->pane_root);
    while (node && index > 0) {
        node = wsap_pane_next_leaf(node);
        --index;
    }
    return node ? node->pane : NULL;
}

static wsap_pane *split_leaf(wsap_ide *ide, wsap_pane *target_pane,
                              wsap_split_dir dir, bool insert_before)
{
    wsap_pane_node *node = find_pane_node(ide->pane_root, target_pane);
    if (!node) return NULL;
    wsap_pane_node *a = calloc(1u, sizeof(*a));
    wsap_pane_node *b = calloc(1u, sizeof(*b));
    wsap_pane *np = pane_create();
    if (!a || !b || !np) {
        free(a);
        free(b);
        pane_destroy(np);
        return NULL;
    }
    a->parent = node;
    b->parent = node;
    if (insert_before) {
        a->pane = np;
        b->pane = node->pane;
    } else {
        a->pane = node->pane;
        b->pane = np;
    }
    node->pane = NULL;
    node->dir = dir;
    node->ratio = 0.5f;
    node->first = a;
    node->second = b;
    return np;
}

static wsap_tab *show_beside(wsap_ide *ide, wsap_tab *tab)
{
    if (!tab) return NULL;
    wsap_pane *origin = ide->active_pane;
    wsap_pane *pane = split_leaf(ide, origin, WSAP_SPLIT_HORIZONTAL, false);
    if (!pane) {
        tab_destroy(tab);
        return NULL;
    }
    ide->active_pane = pane;
    if (show_new_tab(ide, tab)) return tab;
    ide->active_pane = origin;
    wsap_ide_rebuild_panes(ide);
    return NULL;
}

wsap_tab *wsap_ide_open_file_beside(wsap_ide *ide, const char *path, const wsap_lsp_position *pos)
{
    if (!ide || !ide->active_pane || !path || !path[0] || is_dir_path(path)) return NULL;
    wsap_tab *source = wsap_ide_active_tab(ide);
    uint64_t origin = tab_caret(source);
    wsap_tab *target = show_beside(ide, file_tab_for_path(ide, path, true));
    if (!target) return NULL;
    if (pos) move_editor_caret(ide, target, 0, 0, pos);
    record_jump(ide, source, origin, target);
    return target;
}

void wsap_ide_open_preview(wsap_ide *ide, wsap_item_kind kind, bool beside)
{
    wsap_tab *source = wsap_ide_active_tab(ide);
    if (!source || source->kind != WSAP_ITEM_EDITOR || !is_preview(kind)) return;
    for (wsap_pane_node *n = wsap_pane_first_leaf(ide->pane_root); n; n = wsap_pane_next_leaf(n)) {
        if ((n->pane != ide->active_pane) != beside) continue;
        for (size_t i = 0; i < n->pane->tab_count; ++i) {
            wsap_tab *tab = n->pane->tabs[i];
            if (tab->kind != kind || tab->preview_source_id != source->id) continue;
            wsap_ide_activate_tab(ide, n->pane, i);
            return;
        }
    }
    size_t len = 0;
    char *text = preview_text(ide, source, &len);
    if (!text) return;
    wsap_tab *preview = create_special_tab(ide, kind, source->title, source->path, text, len);
    free(text);
    if (!preview) return;
    preview->preview_source_id = source->id;
    preview->preview_revision = editor_document_revision(source->editor->doc);
    source->preview_count++;
    if (!(beside ? show_beside(ide, preview) : show_new_tab(ide, preview)))
        source->preview_count--;
}

void wsap_ide_close_preview(wsap_ide *ide)
{
    wsap_tab *tab = wsap_ide_active_tab(ide);
    if (!tab || !is_preview(tab->kind)) return;
    uint64_t source_id = tab->preview_source_id, preview_id = tab->id;
    wsap_ide_close_tab(ide, ide->active_pane, ide->active_pane->active_index, false);
    if (wsap_ide_tab_by_id(ide, preview_id, NULL, NULL)) return;
    wsap_pane *pane;
    size_t index;
    if (source_id && wsap_ide_tab_by_id(ide, source_id, &pane, &index))
        wsap_ide_activate_tab(ide, pane, index);
}

wsap_tab *wsap_ide_split_pane(wsap_ide *ide, wsap_split_dir dir, bool insert_before)
{
    if (!ide || !ide->active_pane || dir == WSAP_SPLIT_NONE) return NULL;
    bool terminal = ide->focus_part == WSAP_FOCUS_TERMINAL &&
        ide->focused_dock < 0 && wsap_ide_active_tab(ide) && wsap_ide_active_tab(ide)->term;
    if (!ide->active_pane->tab_count) return wsap_ide_open_new_file(ide);
    wsap_pane *np = split_leaf(ide, ide->active_pane, dir, insert_before);
    if (!np) return NULL;
    wsap_tab *origin = wsap_ide_active_tab(ide);
    nav_record(ide, origin, tab_caret(origin), true);
    ide->active_pane = np;
    wsap_tab *new_tab = terminal ? wsap_ide_open_terminal_tab(ide, NULL, "Terminal")
                                 : wsap_ide_open_new_file(ide);
    if (!new_tab) wsap_ide_rebuild_panes(ide);
    wsap_ide_mark_session_dirty(ide);
    return new_tab;
}

static bool navigate_dock_split(wsap_ide *ide, int dx, int dy, bool swap)
{
    if (!wsap_dock_is_open(ide, ide->focused_dock)) return false;
    if (ide->dock_active_panel[ide->focused_dock] != WSAP_PANEL_TERMINAL ||
        ide->dock_term_active >= ide->dock_term_count) return true;
    wsap_dock_terminal *dt = &ide->dock_terms[ide->dock_term_active];
    wsap_split_dir dir = dx ? WSAP_SPLIT_HORIZONTAL : WSAP_SPLIT_VERTICAL;
    uint8_t side = dx > 0 || dy > 0;
    if (!dt->split_view || dt->split_dir != dir || dt->active_side == side) return true;
    if (swap) {
        exchange_terminal_sides(dt);
        dt->active_side = side;
        wsap_ide_select_dock_terminal(ide, ide->dock_term_active);
    } else {
        wsap_ide_focus_dock_terminal_side(ide, ide->dock_term_active, side);
    }
    return true;
}

static wsap_pane_node *neighbor_pane(wsap_pane_node *node, int dx, int dy)
{
    if (!node) return NULL;
    wsap_split_dir axis = dx ? WSAP_SPLIT_HORIZONTAL : WSAP_SPLIT_VERTICAL;
    bool forward = dx > 0 || dy > 0;
    /* Trace a line from the center of the current pane. Translate its
     * perpendicular coordinate at each split along the way. */
    float center = 0.5f;
    for (;;) {
        wsap_pane_node *parent = node->parent;
        if (!parent) return NULL;
        bool first = parent->first == node;
        if (parent->dir == axis) {
            if (forward == first) {
                node = first ? parent->second : parent->first;
                break;
            }
        } else {
            float ratio = parent->ratio;
            center = first ? center * ratio : ratio + center * (1.0f - ratio);
        }
        node = parent;
    }
    while (node && !node->pane) {
        if (node->dir == axis) {
            node = forward ? node->first : node->second;
        } else if (center <= node->ratio) {
            center /= node->ratio;
            node = node->first;
        } else {
            center = (center - node->ratio) / (1.0f - node->ratio);
            node = node->second;
        }
    }
    return node;
}

void wsap_ide_activate_pane_dir(wsap_ide *ide, int dx, int dy)
{
    if (!ide || (!dx && !dy) || navigate_dock_split(ide, dx, dy, false)) return;
    wsap_pane_node *current = find_pane_node(ide->pane_root, ide->active_pane);
    wsap_pane_node *node = neighbor_pane(current, dx, dy);
    if (node) wsap_ide_activate_tab(ide, node->pane, node->pane->active_index);
}

void wsap_ide_swap_pane_dir(wsap_ide *ide, int dx, int dy)
{
    if (!ide || (!dx && !dy) || navigate_dock_split(ide, dx, dy, true)) return;
    wsap_pane_node *current = find_pane_node(ide->pane_root, ide->active_pane);
    wsap_pane_node *target = neighbor_pane(current, dx, dy);
    if (!target) return;
    current->pane = target->pane;
    target->pane = ide->active_pane;
    wsap_ide_rebuild_panes(ide);
    wsap_ide_mark_session_dirty(ide);
}

void wsap_ide_nav_push(wsap_ide *ide, const char *path, uint32_t line, uint32_t col)
{
    if (ide && path && *path) nav_push(ide, 0, path, line, col);
}

void wsap_ide_nav_step(wsap_ide *ide, int delta)
{
    if (!ide || !ide->nav_pos || !delta) return;
    int64_t target = (int64_t)ide->nav_pos - 1 + delta;
    /* A Git list that was not entered by a jump comes after the current stop. */
    if (delta < 0 && !ide->nav_hist[ide->nav_pos - 1].git_panel &&
        (wui_tk_widget_has_focus(ide->dock_git_commit) || wui_tk_widget_has_focus(ide->dock_git_change)))
        ++target;
    wsap_tab *source = wsap_ide_active_tab(ide);
    if (source && nav_matches(&ide->nav_hist[ide->nav_pos - 1], source))
        nav_record(ide, source, tab_caret(source), true);
    for (; target >= 0 && (size_t)target < ide->nav_count; target += delta < 0 ? -1 : 1) {
        wsap_nav_entry *entry = &ide->nav_hist[target];
        wsap_pane *pane;
        size_t index;
        wsap_tab *tab = wsap_ide_tab_by_id(ide, entry->tab_id, &pane, &index);
        if (entry->git_panel) {
            if (!wsap_panels_focus_git_list(ide, entry->git_tab, entry->commit)) continue;
        } else if (tab) {
            if (tab != source) wsap_ide_activate_tab(ide, pane, index);
            move_editor_caret(ide, tab, entry->line, entry->col, NULL);
            wsap_ide_focus_active_content(ide);
        } else {
            /* A closed tab can be reopened without replacing forward history. */
            if (!entry->path || access(entry->path, F_OK) != 0) continue;
            tab = open_file_at(ide, entry->path, entry->line, entry->col, NULL, false);
            if (!tab) continue;
            entry->tab_id = tab->id;
        }
        ide->nav_pos = (size_t)target + 1;
        return;
    }
}

void wsap_ide_fill_context(const wsap_ide *ide, const char *const **out_flags,
                           size_t *out_flag_count, wsap_ctx_kv *kv_buf,
                           size_t kv_cap, size_t *out_kv_count,
                           wsap_context_env *env)
{
    static const char *flags_buf[24];
    bool settings_nav = ide && ide->focus_part == WSAP_FOCUS_SETTINGS &&
                        wsap_panels_settings_nav_focused(ide);
    size_t nf = 0u;
    size_t nk = 0u;
    if (ide) {
        if (ide->modal_kind != WSAP_MODAL_NONE) {
            flags_buf[nf++] = "menu";
            flags_buf[nf++] = "Picker";
            if (ide->modal_kind == WSAP_MODAL_BRANCHES || ide->modal_kind == WSAP_MODAL_BRANCH_FILTER)
                flags_buf[nf++] = "GitBranchSelector";
        }
        if (ide->modal_kind == WSAP_MODAL_NONE &&
            (ide->focused_dock < 0 || ide->focus_part == WSAP_FOCUS_TERMINAL))
            flags_buf[nf++] = "Pane";
        /* The lists that Back and Forward can return to share the jump keys
         * of the editor. Text fields and other panels do not. */
        bool vim_keys = ide->settings.vim_mode &&
            (ide->focus_part == WSAP_FOCUS_EDITOR || ide->focus_part == WSAP_FOCUS_GIT_PANEL ||
             ide->focus_part == WSAP_FOCUS_GIT_GRAPH || ide->focus_part == WSAP_FOCUS_SEARCH_RESULTS);
        switch (ide->focus_part) {
        case WSAP_FOCUS_EDITOR:
            flags_buf[nf++] = "Editor";
            break;
        case WSAP_FOCUS_TERMINAL: {
            flags_buf[nf++] = "Terminal";
            const wsap_terminal_view *tv = wsap_ide_active_term_view(ide);
            if (tv && tv->search_open) flags_buf[nf++] = "TerminalSearchBar";
            break;
        }
        case WSAP_FOCUS_PROJECT_PANEL:
            flags_buf[nf++] = "ProjectPanel";
            flags_buf[nf++] = "not_editing";
            break;
        case WSAP_FOCUS_GIT_PANEL:
            flags_buf[nf++] = "GitPanel";
            if (wui_tk_widget_has_focus(ide->dock_git_commit)) flags_buf[nf++] = "HistoryList";
            else if (wui_tk_widget_has_focus(ide->dock_git_change)) flags_buf[nf++] = "ChangesList";
            else vim_keys = false;
            break;
        case WSAP_FOCUS_OUTLINE_PANEL:
            flags_buf[nf++] = "OutlinePanel";
            break;
        case WSAP_FOCUS_SETTINGS:
            flags_buf[nf++] = "SettingsWindow";
            if (settings_nav) flags_buf[nf++] = "NavigationMenu";
            break;
        case WSAP_FOCUS_KEYMAP:
            flags_buf[nf++] = "KeymapEditor";
            break;
        case WSAP_FOCUS_DEBUG_PANEL:
            flags_buf[nf++] = "DebugPanel";
            if (ide->dock_test_input && wui_tk_widget_has_focus(wui_tk_input_widget(ide->dock_test_input)))
                flags_buf[nf++] = "TestFilter";
            break;
        case WSAP_FOCUS_VARIABLES:
            flags_buf[nf++] = "VariableList";
            break;
        case WSAP_FOCUS_DIAGNOSTICS:
            flags_buf[nf++] = "Diagnostics";
            break;
        case WSAP_FOCUS_BUFFER_SEARCH:
            flags_buf[nf++] = "BufferSearchBar";
            break;
        case WSAP_FOCUS_SEARCH_PANEL:
            flags_buf[nf++] = "ProjectSearchBar";
            if (wsap_panels_project_replace_focused(ide)) flags_buf[nf++] = "in_replace";
            break;
        case WSAP_FOCUS_SEARCH_RESULTS:
            flags_buf[nf++] = "ProjectSearchResults";
            break;
        case WSAP_FOCUS_MARKDOWN:
            flags_buf[nf++] = "MarkdownPreview";
            break;
        case WSAP_FOCUS_IMAGE:
            flags_buf[nf++] = "ImageView";
            break;
        case WSAP_FOCUS_TABLE:
            flags_buf[nf++] = "TabularData";
            break;
        case WSAP_FOCUS_NOTEBOOK:
            flags_buf[nf++] = "Notebook";
            break;
        case WSAP_FOCUS_GIT_GRAPH:
            flags_buf[nf++] = "GitGraph";
            break;
        default:
            break;
        }
        if (vim_keys) flags_buf[nf++] = "vim_mode";
        flags_buf[nf++] = "Workspace";
        wsap_dap_state debug = wsap_dap_get_state(ide->dap);
        if (debug == WSAP_DAP_RUNNING || debug == WSAP_DAP_STOPPED || debug == WSAP_DAP_STARTING) {
            flags_buf[nf++] = "debugger_session";
            flags_buf[nf++] = debug == WSAP_DAP_STOPPED ? "debugger_stopped" : "debugger_running";
        }
        if (ide->modal_kind == WSAP_MODAL_NONE && wsap_dock_is_open(ide, ide->focused_dock))
            flags_buf[nf++] = "Dock";
        if (ide->settings.zed_shortcuts) flags_buf[nf++] = "zed_shortcuts";
        wsap_editor_view *ev = ide->focus_part == WSAP_FOCUS_EDITOR ? wsap_ide_active_editor(ide) : NULL;
        if (ide->focus_part == WSAP_FOCUS_EDITOR && ide->settings.vim_mode &&
            ev && ev->vim && ev->vim->enabled && nk < kv_cap) {
            static const char *const modes[] = { "normal", "insert", "visual", "visual_line", "command" };
            kv_buf[nk++] = (wsap_ctx_kv){ "vim_mode", modes[ev->vim->mode] };
        }
        if (ev && ev->syntax && wsap_syntax_lang(ev->syntax) == WSAP_LANG_PYTHON) flags_buf[nf++] = "python";
        if (ev && wsap_editor_view_popup_is_interactive(ev)) flags_buf[nf++] = "showing_menu";
        if (ev && ev->snippets.active) {
            flags_buf[nf++] = "in_snippet";
            if (ev->snippets.current + 1u < ev->snippets.count) {
                flags_buf[nf++] = "has_next_tabstop";
            }
            if (ev->snippets.current > 0u) {
                flags_buf[nf++] = "has_previous_tabstop";
            }
        }
        if (nk < kv_cap) {
            kv_buf[nk++] = (wsap_ctx_kv){ "mode", "full" };
        }
        if (ev && ev->doc && nk < kv_cap) {
            static char ext_buf[32];
            ext_buf[0] = '\0';
            const char *path = editor_document_path(ev->doc);
            if (path) {
                const char *base = strrchr(path, '/');
                base = base ? base + 1 : path;
                const char *dot = strrchr(base, '.');
                if (dot && dot[1]) {
                    size_t el = 0u;
                    for (const char *s = dot + 1; *s && el + 1u < sizeof(ext_buf); s++) {
                        ext_buf[el++] = (char)tolower((unsigned char)*s);
                    }
                    ext_buf[el] = '\0';
                }
            }
            if (ext_buf[0]) {
                kv_buf[nk++] = (wsap_ctx_kv){ "extension", ext_buf };
            } else if (ev->syntax) {
                kv_buf[nk++] = (wsap_ctx_kv){ "extension", wsap_lang_name(wsap_syntax_lang(ev->syntax)) };
            }
        }
    }
    if (out_flags) *out_flags = flags_buf;
    if (out_flag_count) *out_flag_count = nf;
    if (out_kv_count) *out_kv_count = nk;
    if (env) {
        memset(env, 0, sizeof(*env));
        env->flags = flags_buf;
        env->flag_count = nf;
        env->kv = kv_buf;
        env->kv_count = nk;
        env->enclosing_flag = "Pane";
        if (settings_nav) {
            static const char *const flags[] = { "SettingsWindow" };
            static const wsap_context_env settings = { .flags = flags, .flag_count = 1 };
            env->parent = &settings;
        }
    }
}

bool wsap_ide_key_to_stroke(const wui_tk_key_event *ev, wsap_keystroke *out)
{
    if (!ev || !out) return false;
    memset(out, 0, sizeof(*out));
    if (ev->mods & WUI_TK_UI_MOD_SHIFT) out->mods |= WSAP_MOD_SHIFT;
    if (ev->mods & WUI_TK_UI_MOD_CTRL) out->mods |= WSAP_MOD_CTRL;
    if (ev->mods & WUI_TK_UI_MOD_ALT) out->mods |= WSAP_MOD_ALT;
    if (ev->mods & WUI_TK_UI_MOD_SUPER) out->mods |= WSAP_MOD_SUPER;

    switch ((wui_tk_ui_key)ev->key) {
    case WUI_TK_UI_KEY_ENTER:
    case WUI_TK_UI_KEY_KP_ENTER: out->key_kind = WSAP_KEY_ENTER; return true;
    case WUI_TK_UI_KEY_ESCAPE: out->key_kind = WSAP_KEY_ESCAPE; return true;
    case WUI_TK_UI_KEY_TAB: out->key_kind = WSAP_KEY_TAB; return true;
    case WUI_TK_UI_KEY_BACKSPACE: out->key_kind = WSAP_KEY_BACKSPACE; return true;
    case WUI_TK_UI_KEY_DELETE: out->key_kind = WSAP_KEY_DELETE; return true;
    case WUI_TK_UI_KEY_INSERT: out->key_kind = WSAP_KEY_INSERT; return true;
    case WUI_TK_UI_KEY_UP: out->key_kind = WSAP_KEY_UP; return true;
    case WUI_TK_UI_KEY_DOWN: out->key_kind = WSAP_KEY_DOWN; return true;
    case WUI_TK_UI_KEY_LEFT: out->key_kind = WSAP_KEY_LEFT; return true;
    case WUI_TK_UI_KEY_RIGHT: out->key_kind = WSAP_KEY_RIGHT; return true;
    case WUI_TK_UI_KEY_HOME: out->key_kind = WSAP_KEY_HOME; return true;
    case WUI_TK_UI_KEY_END: out->key_kind = WSAP_KEY_END; return true;
    case WUI_TK_UI_KEY_PAGE_UP: out->key_kind = WSAP_KEY_PAGE_UP; return true;
    case WUI_TK_UI_KEY_PAGE_DOWN: out->key_kind = WSAP_KEY_PAGE_DOWN; return true;
    case WUI_TK_UI_KEY_F1: out->key_kind = WSAP_KEY_F1; return true;
    case WUI_TK_UI_KEY_F2: out->key_kind = WSAP_KEY_F2; return true;
    case WUI_TK_UI_KEY_F3: out->key_kind = WSAP_KEY_F3; return true;
    case WUI_TK_UI_KEY_F4: out->key_kind = WSAP_KEY_F4; return true;
    case WUI_TK_UI_KEY_F5: out->key_kind = WSAP_KEY_F5; return true;
    case WUI_TK_UI_KEY_F6: out->key_kind = WSAP_KEY_F6; return true;
    case WUI_TK_UI_KEY_F7: out->key_kind = WSAP_KEY_F7; return true;
    case WUI_TK_UI_KEY_F8: out->key_kind = WSAP_KEY_F8; return true;
    case WUI_TK_UI_KEY_F9: out->key_kind = WSAP_KEY_F9; return true;
    case WUI_TK_UI_KEY_F10: out->key_kind = WSAP_KEY_F10; return true;
    case WUI_TK_UI_KEY_F11: out->key_kind = WSAP_KEY_F11; return true;
    case WUI_TK_UI_KEY_F12: out->key_kind = WSAP_KEY_F12; return true;
    default: {
        uint32_t cp = ev->text;
        if (cp < 0x20u && ev->keycode >= 0x20u && ev->keycode <= 0x10FFFFu) {
            cp = ev->keycode;
        }
        if ((out->mods & WSAP_MOD_CTRL) && cp >= 1 && cp <= 26)
            cp = 'a' + cp - 1;
        if (cp == ' ') {
            out->key_kind = WSAP_KEY_SPACE;
            out->codepoint = ' ';
            return true;
        }
        if (cp >= 0x21u && cp <= 0x10FFFFu) {
            out->key_kind = WSAP_KEY_CHAR;
            out->codepoint = (cp < 0x80u) ? (uint32_t)tolower((int)cp) : cp;
            return true;
        }
        return false;
    }
    }
}

void wsap_ide_cancel_chord(wsap_ide *ide)
{
    if (!ide || (!ide->pending_count && !ide->pending_hint_count && !ide->which_key_visible)) return;
    ide->pending_count = 0;
    ide->pending_hint_count = 0;
    ide->which_key_visible = false;
    wsap_modals_refresh_which_key(ide);
}

static wsap_key_match_result resolve_stroke(wsap_ide *ide, const wsap_keystroke *ks,
                                             const wsap_context_env *env, wsap_key_match *match,
                                             size_t *hint_count)
{
    return wsap_keymap_resolve(
        ide->keymap, ide->pending_strokes, ide->pending_count, ks, env,
        match, ide->pending_hints, sizeof(ide->pending_hints) / sizeof(ide->pending_hints[0]),
        hint_count);
}

bool wsap_ide_handle_key(wsap_ide *ide, const wui_tk_key_event *ev)
{
    if (!ide || !ev || !ev->pressed || !ide->keymap) return false;
    wsap_keystroke ks;
    if (!wsap_ide_key_to_stroke(ev, &ks)) return false;

    /* Printable unmodified characters go straight to text input unless a chord is pending. */
    if (ide->pending_count == 0u && ks.key_kind == WSAP_KEY_CHAR &&
        (ks.mods & (WSAP_MOD_CTRL | WSAP_MOD_ALT | WSAP_MOD_SUPER)) == 0u) {
        return false;
    }

    wsap_ctx_kv kv[8];
    wsap_context_env env;
    wsap_ide_fill_context(ide, NULL, NULL, kv, 8u, NULL, &env);

    wsap_key_match match = { 0 };
    size_t hint_count = 0u;
    wsap_key_match_result res = resolve_stroke(ide, &ks, &env, &match, &hint_count);
    if (res == WSAP_KEY_NONE && !match.unbound && ev->native && ks.key_kind == WSAP_KEY_CHAR &&
        (ks.mods & WSAP_MOD_SHIFT) && (ks.mods & (WSAP_MOD_CTRL | WSAP_MOD_ALT | WSAP_MOD_SUPER))) {
        /* YASL supplies the layout's key label and its US position. A literal
         * shortcut or explicit unbinding wins over either fallback. */
        const wui_tk_input_key_event *key = ev->native;
        if (!key->ime_handled && !(key->consumed_mods & (WUI_TK_INPUT_MOD_CTRL | WUI_TK_INPUT_MOD_ALT))) {
            const uint32_t labels[] = { key->codepoint, key->base };
            uint32_t literal = ks.codepoint;
            for (size_t i = 0; i < sizeof(labels) / sizeof(labels[0]); ++i) {
                uint32_t cp = labels[i];
                if (cp < 0x80u) cp = (uint32_t)tolower((int)cp);
                if (cp < 0x21u || cp == literal || cp == ks.codepoint) continue;
                ks.codepoint = cp;
                res = resolve_stroke(ide, &ks, &env, &match, &hint_count);
                if (res != WSAP_KEY_NONE || match.unbound) break;
            }
        }
    }

    if (res == WSAP_KEY_PENDING) {
        if (ide->pending_count < WSAP_KEYMAP_MAX_CHORD) {
            ide->pending_strokes[ide->pending_count++] = ks;
        }
        ide->pending_hint_count = hint_count;
        ide->which_key_visible = true;
        wsap_modals_refresh_which_key(ide);
        return true;
    }
    wsap_ide_cancel_chord(ide);

    if (res == WSAP_KEY_MATCH && match.action_id != WSAP_ACT_NONE) {
        /* Let the search field process editing keys like Cmd+Backspace
         * before their terminal bindings can write to the running shell. */
        if (ide->focus_part == WSAP_FOCUS_TERMINAL &&
            (match.action_id == WSAP_ACT_TERMINAL_SEND_KEYSTROKE ||
             match.action_id == WSAP_ACT_TERMINAL_SEND_TEXT)) {
            wsap_terminal_view *tv = wsap_ide_active_term_view(ide);
            if (tv && tv->search_open) return false;
        }
        return wsap_dispatch_action(ide, match.action_id, match.arg_json);
    }
    return false;
}

static void refresh_editor_diff(wsap_ide *ide, wsap_editor_view *ev);

const char *wsap_editor_git_path(const wsap_editor_view *ev, const char *root)
{
    if (!root || !*root || !ev || !ev->doc || editor_document_large_file(ev->doc)) return NULL;
    const char *path = editor_document_path(ev->doc);
    if (!path || !*path) return NULL;
    if (!wsap_path_absolute(path)) return path;
    if (!path_is_same_or_descendant(root, path)) return NULL;
    size_t n = strlen(root);
    while (n > 1 && root[n - 1] == '/') --n;
    path += n;
    while (*path == '/') ++path;
    return *path ? path : NULL;
}

/* Gives the editor the Git version of its file, for the changes that it shows
 * between its lines. Stores why it cannot in reason. */
static bool load_inline_changes(wsap_ide *ide, wsap_editor_view *ev, const char **reason)
{
    const char *path = wsap_editor_git_path(ev, wsap_git_workdir(ide->git));
    struct wsap_diff diff = {0};
    *reason = "No changes in this file";
    if (!path) return false;
    if (wsap_git_load_file_diff(ide->git, path, false, &diff) != WSAP_GIT_OK) {
        *reason = "Could not read changes for this file";
        return false;
    }
    bool ok = false;
    if (diff.file_count && diff.files[0].omission != WSAP_DIFF_SHOWN)
        *reason = diff.files[0].omission == WSAP_DIFF_BINARY ? "Git treats this file as binary"
                                                             : "This file is too large to compare";
    else if (diff.file_count) ok = wsap_editor_view_set_change_base(ev, &diff.files[0]);
    wsap_diff_clear(&diff);
    return ok;
}

static bool prepare_inline_changes(wsap_ide *ide, wsap_editor_view *ev)
{
    const char *reason;
    if (ev->changes || load_inline_changes(ide, ev, &reason)) return true;
    refresh_editor_diff(ide, ev);
    wsap_ide_show_toast(ide, reason, NULL);
    return false;
}

void wsap_ide_toggle_inline_change(wsap_ide *ide, wsap_editor_view *ev, uint32_t line)
{
    if (!ide || !ev || !ev->doc || !prepare_inline_changes(ide, ev)) return;
    if (!wsap_editor_view_toggle_change(ev, line)) wsap_ide_show_toast(ide, "No change on this line", NULL);
}

void wsap_ide_toggle_all_inline_changes(wsap_ide *ide, wsap_editor_view *ev)
{
    if (!ide || !ev || !ev->doc || !prepare_inline_changes(ide, ev)) return;
    if (!wsap_editor_view_toggle_all_changes(ev)) wsap_ide_show_toast(ide, "No changes in this file", NULL);
}

static void refresh_editor_diff(wsap_ide *ide, wsap_editor_view *ev)
{
    if (!ev || !ev->doc) return;
    const char *rel = wsap_editor_git_path(ev, wsap_git_workdir(ide->git));
    const char *reason;
    if (ev->changes && load_inline_changes(ide, ev, &reason)) return;
    if (ev->changes) wsap_editor_view_set_change_base(ev, NULL);
    if (!rel) {
        if (ev->diff_hunks.count) {
            wsap_diff_hunks_clear(&ev->diff_hunks);
            wui_tk_widget_invalidate_flags(&ev->widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
        }
        return;
    }
    wsap_diff_hunks_clear(&ev->diff_hunks);
    wsap_git_diff diff = { 0 };
    if (wsap_git_diff_file(ide->git, rel, false, &diff) == WSAP_GIT_OK) {
        for (size_t i = 0u; i < diff.hunk_count; i++) {
            uint32_t sl = diff.hunks[i].start_line > 0u ? diff.hunks[i].start_line - 1u : 0u;
            enum wsap_diff_kind k = diff.hunks[i].kind == WSAP_GIT_HUNK_ADDED ? WSAP_DIFF_ADDED
                                  : diff.hunks[i].kind == WSAP_GIT_HUNK_DELETED ? WSAP_DIFF_DELETED
                                  : WSAP_DIFF_MODIFIED;
            wsap_diff_hunks_add(&ev->diff_hunks, sl, diff.hunks[i].line_count, k);
        }
        wsap_git_diff_free(&diff);
    }
    wui_tk_widget_invalidate_flags(&ev->widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
}

void wsap_ide_refresh_git_for_active(wsap_ide *ide)
{
    if (!ide) return;
    wsap_ide_request_blame(ide);
    wsap_tab *tab = wsap_ide_active_tab(ide);
    if (tab && tab->diff_view) refresh_diff_tab(ide, tab, true);
    else refresh_editor_diff(ide, wsap_ide_active_editor(ide));
}

void wsap_ide_refresh_git_views(wsap_ide *ide, bool repository_changed)
{
    if (!ide) return;
    for (wsap_pane_node *n = wsap_pane_first_leaf(ide->pane_root); n; n = wsap_pane_next_leaf(n)) {
        wsap_pane *pane = n->pane;
        for (size_t i = 0; i < pane->tab_count; ++i) {
            wsap_tab *tab = pane->tabs[i];
            wsap_git_graph_view *graph = tab->graph_view;
            if (graph) {
                char head[65] = {0};
                wsap_git_head_id(ide->git, head);
                const char *shown = graph->commit_count ? graph->commits[0].hash : "";
                if (repository_changed || strcmp(head, shown)) refresh_git_graph(ide, graph);
            }
            if (!tab->editor) continue;
            if (tab->diff_view) {
                if (i == pane->active_index) refresh_diff_tab(ide, tab, true);
                continue;
            }
            if (repository_changed) clear_editor_git_state(tab);
            if (i == pane->active_index) refresh_editor_diff(ide, tab->editor);
        }
    }
    wsap_ide_request_blame(ide);
}

static bool lsp_pos_from_offset(const struct editor_text *text, uint64_t off,
                                wsap_lsp_position *out)
{
    if (!text || !out) return false;
    struct editor_position ep = { 0u, 0u };
    if (!editor_text_position(text, off, EDITOR_COLUMN_UTF16, &ep)) return false;
    *out = (wsap_lsp_position){ ep.line, ep.character };
    return true;
}

uint64_t wsap_lsp_byte_offset(const struct editor_text *text, wsap_lsp_position pos)
{
    if (!text) return 0u;
    uint64_t off = 0u;
    struct editor_position ep = { pos.line, pos.character };
    if (editor_text_offset_at(text, ep, EDITOR_COLUMN_UTF16, &off)) {
        return off;
    }
    uint32_t lines = editor_text_line_count(text);
    if (lines == 0u) return 0u;
    uint32_t ln = pos.line < lines ? pos.line : lines - 1u;
    struct editor_line li;
    if (!editor_text_line(text, ln, &li)) return 0u;
    if (pos.line >= lines) return li.start + li.length;
    char *bytes = malloc(li.length > 0u ? (size_t)li.length : 1u);
    if (!bytes) return li.start + li.length;
    if (li.length > 0u) editor_text_copy(text, li.start, li.length, bytes);
    uint64_t total = editor_column_units(bytes, li.length, EDITOR_COLUMN_UTF16);
    free(bytes);
    if ((uint64_t)pos.character >= total) return li.start + li.length;
    /* A UTF-16 column inside a surrogate pair clamps to the code point start. */
    if (pos.character > 0u) {
        ep.character = pos.character - 1u;
        if (editor_text_offset_at(text, ep, EDITOR_COLUMN_UTF16, &off)) return off;
    }
    return li.start;
}

static void lsp_handle_init(wsap_ide *ide, wsap_lsp_client *client,
                            const char *client_lang, bool *initialized_flag,
                            const wsap_lsp_response *resp)
{
    if (!ide || !ide->settings.lsp_enabled || !client || !resp || resp->has_error ||
        resp->session_id != wsap_lsp_client_session_id(client)) return;
    wsap_lsp_initialized(client);
    *initialized_flag = true;
    for (wsap_pane_node *leaf = wsap_pane_first_leaf(ide->pane_root); leaf; leaf = wsap_pane_next_leaf(leaf)) {
        for (size_t ti = 0u; ti < leaf->pane->tab_count; ti++) {
            wsap_tab *tab = leaf->pane->tabs[ti];
            wsap_lsp_pool_slot *owner = lsp_slot_for_file(ide, client_lang, tab->path);
            if (owner && (owner->primary == client || owner->aux == client))
                lsp_send_did_open_for_client(client, client_lang, tab);
        }
        wsap_tab *active = wsap_pane_active_tab(leaf->pane);
        if (active && lsp_client_for_editor(ide, active->editor) == client) {
            schedule_lsp_doc_features(ide, active, 150u);
        }
    }
}

static void schedule_workspace_check(wsap_ide *ide)
{
    if (ide->workspace_checks)
        ide->workspace_check_due_ms = workspace_now_ms(ide) + 350u;
}

static void workspace_refresh_cb(void *data)
{
    wsap_lsp_slot_cb_ctx *ctx = data;
    schedule_workspace_check(ctx->ide);
}

static void lsp_slot_init_cb(const wsap_lsp_response *resp, void *ud)
{
    wsap_lsp_slot_cb_ctx *ctx = ud;
    if (!ctx || !ctx->ide || ctx->slot_idx >= WSAP_LSP_POOL_MAX) return;
    wsap_ide *ide = ctx->ide;
    wsap_lsp_pool_slot *s = &ide->lsp_pool[ctx->slot_idx];
    wsap_lsp_client *client = ctx->is_aux ? s->aux : s->primary;
    bool *flag = ctx->is_aux ? &s->aux_initialized : &s->initialized;
    const char *name = ctx->is_aux ? s->aux_name : s->name;
    if (client && name && resp->has_error && resp->session_id == wsap_lsp_client_session_id(client))
        set_lsp_failure(ide, name, resp->error_message ? resp->error_message : "Did not initialize");
    lsp_handle_init(ide, client, s->lang, flag, resp);
    if (*flag && wsap_lsp_supports_workspace_diagnostics(client)) schedule_workspace_check(ide);
    if (ctx->slot_idx == ide->lsp_pool_active) {
        lsp_pool_sync_mirrors(ide);
        wsap_panels_outline_changed(ide);
    }
    lsp_status_changed(ide);
}

static struct editor_diagnostics *diagnostic_report(const struct editor_text *text,
                                                      const char *tag,
                                                      const wsap_lsp_diagnostic *diags,
                                                      size_t count)
{
    struct editor_diagnostics *report = editor_diagnostics_create();
    if (!report) return NULL;
    for (size_t i = 0u; i < count; i++) {
        uint64_t start = wsap_lsp_byte_offset(text, diags[i].range.start);
        uint64_t end = wsap_lsp_byte_offset(text, diags[i].range.end);
        if (end < start) end = start;
        struct editor_diagnostic d = {
            .range = { start, end - start },
            .severity = wsap_problem_severity(diags[i].severity),
            .source = (diags[i].source && diags[i].source[0]) ? diags[i].source : tag,
            .message = diags[i].message,
            .code = diags[i].code,
            .code_url = diags[i].code_url,
        };
        if (!editor_diagnostics_add(report, &d)) {
            editor_diagnostics_destroy(report);
            return NULL;
        }
    }
    return report;
}

static bool apply_diagnostics(wsap_editor_view *ev, uint64_t session,
                              struct editor_diagnostics *report)
{
    if (!editor_diagnostics_replace_provider(ev->diagnostics, session, report)) return false;
    wui_tk_widget_invalidate_flags(&ev->widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
    return true;
}

static bool deliver_diagnostics(wsap_tab *tab, uint64_t session, const char *source,
                                const wsap_lsp_diagnostic *items, size_t count, bool paused)
{
    struct editor_diagnostics *report =
        diagnostic_report(editor_document_text(tab->editor->doc), source, items, count);
    if (!report) return false;
    if (paused) {
        wsap_pending_diagnostics *pending = malloc(sizeof(*pending));
        if (pending) {
            discard_pending_diagnostics(tab, session);
            *pending = (wsap_pending_diagnostics){
                .next = tab->pending_diagnostics, .report = report,
                .session_id = session, .revision = editor_document_revision(tab->editor->doc),
            };
            tab->pending_diagnostics = pending;
            return false;
        }
    }
    bool updated = !paused && apply_diagnostics(tab->editor, session, report);
    editor_diagnostics_destroy(report);
    return updated;
}

static bool restore_file_report(const struct wsap_problem_report *r, void *data)
{
    deliver_diagnostics(data, r->provider, NULL, r->items, r->count, r->pending);
    return true;
}

void wsap_ide_refresh_active_diagnostics(wsap_ide *ide)
{
    if (!ide) return;
    int dock = wsap_ide_dock_of_panel(ide, WSAP_PANEL_DIAGNOSTICS);
    if (dock >= 0 && (ide->zoomed || wsap_dock_is_open(ide, dock)) &&
        ide->dock_active_panel[dock] == WSAP_PANEL_DIAGNOSTICS)
        wsap_panels_rebuild_slot(ide, dock);
    wsap_modals_reload_picker(ide, WSAP_MODAL_DIAGNOSTICS);
}

void wsap_ide_refresh_diagnostics(wsap_ide *ide)
{
    if (!ide) return;
    if (ide->collecting_diagnostics) {
        ide->diagnostics_changed = true;
        return;
    }
    ide->diagnostics_changed = false;
    if (!ide->diag_refresh_paused) {
        wsap_problems_resume(&ide->problems);
        for (wsap_pane_node *n = wsap_pane_first_leaf(ide->pane_root); n; n = wsap_pane_next_leaf(n)) {
            for (size_t i = 0; i < n->pane->tab_count; ++i) {
                wsap_tab *tab = n->pane->tabs[i];
                if (!tab->pending_diagnostics) continue;
                for (wsap_pending_diagnostics *p = tab->pending_diagnostics; p; p = p->next) {
                    if (p->revision == editor_document_revision(tab->editor->doc))
                        apply_diagnostics(tab->editor, p->session_id, p->report);
                }
                discard_pending_diagnostics(tab, 0);
            }
        }
    }
    wsap_panels_refresh_diagnostics(ide);
    wsap_ide_refresh_active_diagnostics(ide);
    wsap_ide_update_statusbar(ide);
}

void wsap_ide_lsp_diagnostics_cb(const char *uri, const wsap_lsp_diagnostic *diags,
                                 size_t count, void *ud)
{
    wsap_lsp_slot_cb_ctx *ctx = ud;
    if (!ctx || !ctx->ide || ctx->slot_idx >= WSAP_LSP_POOL_MAX || !uri || (!diags && count)) return;
    wsap_ide *ide = ctx->ide;
    const wsap_lsp_pool_slot *slot = &ide->lsp_pool[ctx->slot_idx];
    wsap_lsp_client *client = ctx->is_aux ? slot->aux : slot->primary;
    if (!ide->settings.lsp_enabled || !client) return;
    uint64_t session = wsap_lsp_client_session_id(client);
    const char *tag = ctx->is_aux ? slot->aux_name : slot->name;
    if (!tag || !tag[0]) tag = slot->lang ? slot->lang : "lsp";
    char *path = wsap_lsp_uri_to_path(uri);
    if (!path) return;
    char *norm = realpath(path, NULL);
    const char *match = norm ? norm : path;
    const char *root = language_server_root(ide, match);
    if (root && slot->root && strcmp(root, slot->root)) {
        free(norm);
        free(path);
        return;
    }
    bool updated = false, open = false, dirty = false;
    for (wsap_pane_node *n = wsap_pane_first_leaf(ide->pane_root); n; n = wsap_pane_next_leaf(n)) {
        for (size_t i = 0; i < n->pane->tab_count; ++i) {
            wsap_tab *tab = n->pane->tabs[i];
            wsap_editor_view *ev = tab->editor;
            if (!ev || !ev->doc || !ev->diagnostics || !diagnostic_path(tab) ||
                strcmp(diagnostic_path(tab), match)) continue;
            open = true;
            dirty |= tab_is_dirty(tab);
            const char *language = ev->syntax ? lsp_lang_id(wsap_syntax_lang(ev->syntax)) : NULL;
            if (slot->lang && (!language || strcmp(language, slot->lang))) continue;
            updated |= deliver_diagnostics(tab, session, tag, diags, count, ide->diag_refresh_paused);
        }
    }
    const char *owner = wsap_project_root_for_path(ide->project, match);
    if (owner && slot->root && !strcmp(owner, slot->root)) {
        /* A document publication replaces any project snapshot. A dependency
         * can change after didClose without changing the file's fingerprint. */
        uint64_t batch = wsap_lsp_diagnostic_batch(client);
        size_t keep = !dirty && (!open || batch) ? count : 0;
        if (keep || ide->problems.size)
            updated |= wsap_problems_publish(&ide->problems, match, session, tag, diags, keep,
                                              open, ide->diag_refresh_paused, batch);
    }
    free(norm);
    free(path);
    if (updated) wsap_ide_refresh_diagnostics(ide);
}

static void lsp_on_message_cb(int type, const char *msg, void *ud)
{
    wsap_lsp_slot_cb_ctx *ctx = ud;
    if (!ctx || !ctx->ide || !msg || !msg[0] || type > 2) return;
    wsap_ide_show_toast(ctx->ide, msg, NULL);
}

const char *wsap_ide_active_python_venv(const wsap_ide *ide)
{
    return ide ? ide->python_venv_active : NULL;
}

const char *wsap_ide_python_root(const wsap_ide *ide)
{
    const wsap_tab *tab = wsap_ide_active_tab(ide);
    return tab && tab->path && *tab->path ? wsap_project_root_for_path(ide->project, tab->path)
                                         : wsap_project_root_path(ide->project, 0);
}

static char *resolve_python_venv(const wsap_ide *ide, const char *path)
{
    const char *root = wsap_project_root_for_path(ide->project, path);
    return wsap_python_detect_venv(root, path, wsap_settings_python_venv(&ide->settings, root));
}

void wsap_ide_set_python_venv(wsap_ide *ide, const char *venv_path)
{
    if (!ide) return;
    const char *root = wsap_ide_python_root(ide);
    if (!wsap_settings_set_python_venv(&ide->settings, root, venv_path)) {
        wsap_ide_show_toast(ide, "Could not set the Python environment", NULL);
        return;
    }
    bool saved = wsap_ide_save_settings(ide);
    reset_python_servers(ide, root);
    wsap_panels_refresh_settings(ide);
    wsap_ide_update_statusbar(ide);
    const char *resolved = ide->python_venv_active;
    if (!resolved) resolved = wsap_settings_python_venv(&ide->settings, root);
    if (!saved) {
        wsap_ide_show_toast(ide, "Python environment changed, but settings could not be saved", NULL);
    } else if (resolved && *resolved) {
        char msg[320];
        snprintf(msg, sizeof(msg), "Python environment: %.260s", resolved);
        wsap_ide_show_toast(ide, msg, NULL);
    } else {
        wsap_ide_show_toast(ide, "Python environment: system", NULL);
    }
}

void wsap_ide_set_lsp_enabled(wsap_ide *ide, bool enabled)
{
    if (!ide || ide->settings.lsp_enabled == enabled) return;
    ide->settings.lsp_enabled = enabled;
    clear_lsp_failures(ide);
    if (enabled) {
        wsap_ide_ensure_lsp_for_active(ide);
    } else {
        ide->lsp_features_due_ms = 0;
        ide->workspace_checks = false;
        ide->workspace_check_due_ms = 0;
        ide->hover_req_ev = NULL;
        lsp_pool_stop_all(ide);
        for (wsap_pane_node *n = wsap_pane_first_leaf(ide->pane_root); n; n = wsap_pane_next_leaf(n)) {
            for (size_t i = 0; i < n->pane->tab_count; i++) {
                wsap_tab *tab = n->pane->tabs[i];
                if (!tab->editor) continue;
                /* Disconnecting each server already removed its reports. */
                clear_lsp_doc_features(tab);
                if (!tab->editor->debug_hover_active && !tab->editor->blame_popup_active) {
                    wsap_editor_view_dismiss_hover(tab->editor);
                }
                wsap_editor_view_popup_dismiss(tab->editor);
                wui_tk_widget_invalidate_flags(&tab->editor->widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
            }
        }
        wsap_ide_refresh_diagnostics(ide);
    }
    wsap_panels_refresh_settings(ide);
    wsap_ide_update_statusbar(ide);
}

/* Starts a server in a slot that has none in its place. */
static bool lsp_slot_start(wsap_ide *ide, size_t idx, bool aux, const wsap_lsp_server_spec *spec)
{
    wsap_lsp_pool_slot *slot = &ide->lsp_pool[idx];
    char **name = aux ? &slot->aux_name : &slot->name;
    if (!*name || strcmp(*name, spec->command)) {
        free(*name);
        *name = strdup(spec->command);
    }
    set_lsp_failure(ide, spec->command, NULL);
    wsap_lsp_slot_cb_ctx *ctx = &ide->lsp_pool_cb_ctx[idx][aux];
    wsap_lsp_callbacks callbacks = {
        .on_diagnostics = wsap_ide_lsp_diagnostics_cb, .on_message = lsp_on_message_cb,
        .on_workspace_refresh = workspace_refresh_cb, .user_data = ctx,
    };
    wsap_lsp_client **client = aux ? &slot->aux : &slot->primary;
    if (!wsap_lsp_start_server(spec, wsap_lsp_config_find(&ide->settings.lsp, spec->command), slot->root,
                               slot->python_venv, &callbacks, client)) {
        set_lsp_failure(ide, spec->command, "Could not start a process");
        return false;
    }
    if (aux) slot->aux_initialized = slot->aux_no_inlay = slot->aux_no_folding = false;
    else slot->initialized = slot->no_inlay = slot->no_folding = false;
    wsap_lsp_initialize(*client, lsp_slot_init_cb, ctx);
    return true;
}

/* Returns the slot with the servers for a file, and starts them if needed. If
 * the pool is full, evict drops the slot that was unused for the longest time.
 * Returns WSAP_LSP_POOL_MAX if there is no server. */
static size_t lsp_pool_acquire(wsap_ide *ide, const char *lang, const char *path, bool evict)
{
    const char *root = language_server_root(ide, path);
    if (!root) root = ".";
    char *venv = NULL;
    if (!strcmp(lang, "python")) {
        wsap_editor_view *view = wsap_ide_active_editor(ide);
        if (view && view->doc && path == editor_document_path(view->doc))
            venv = ide->python_venv_active ? strdup(ide->python_venv_active) : NULL;
        else venv = resolve_python_venv(ide, path);
    }
    const wsap_lsp_server_spec *spec = NULL;
    size_t chosen = WSAP_LSP_POOL_MAX;
    uint64_t oldest = UINT64_MAX;
    for (size_t i = 0; i < WSAP_LSP_POOL_MAX; ++i) {
        wsap_lsp_pool_slot *slot = &ide->lsp_pool[i];
        if (slot->lang && !strcmp(slot->lang, lang) && slot->root && !strcmp(slot->root, root) &&
            !strcmp(slot->python_venv ? slot->python_venv : "", venv ? venv : "")) {
            free(venv);
            /* The second server can outlive the first one. */
            spec = slot->primary ? NULL : wsap_lsp_server_named(slot->name, lang);
            if (spec) lsp_slot_start(ide, i, false, spec);
            return i;
        }
        /* An empty slot has never been used. */
        uint64_t used = slot->primary || slot->aux ? slot->last_used_seq + 1 : 0;
        if (used < oldest && (!used || evict)) {
            oldest = used;
            chosen = i;
        }
    }
    if (chosen < WSAP_LSP_POOL_MAX) spec = wsap_lsp_find_server(lang, &ide->settings.lsp);
    if (!spec) {
        free(venv);
        return WSAP_LSP_POOL_MAX;
    }
    lsp_pool_stop_slot(ide, chosen);
    wsap_lsp_pool_slot *slot = &ide->lsp_pool[chosen];
    slot->last_used_seq = ++ide->lsp_use_seq;
    slot->lang = strdup(lang);
    slot->root = strdup(root);
    slot->python_venv = venv;
    if (!slot->lang || !slot->root || !lsp_slot_start(ide, chosen, false, spec)) {
        lsp_pool_stop_slot(ide, chosen);
        return WSAP_LSP_POOL_MAX;
    }
    spec = wsap_lsp_find_secondary_server(lang, spec->command, &ide->settings.lsp);
    if (spec) lsp_slot_start(ide, chosen, true, spec);
    return chosen;
}

static void workspace_check_done(const wsap_lsp_response *resp, void *data)
{
    wsap_lsp_slot_cb_ctx *ctx = data;
    wsap_ide *ide = ctx->ide;
    const wsap_lsp_pool_slot *slot = &ide->lsp_pool[ctx->slot_idx];
    wsap_lsp_client *client = ctx->is_aux ? slot->aux : slot->primary;
    if (!ide->workspace_checks || resp->session_id != wsap_lsp_client_session_id(client)) return;
    if (resp->has_error) {
        wsap_ide_show_toast(ide, resp->error_message ? resp->error_message : "Workspace check failed", NULL);
        return;
    }
    if (wsap_problems_finish(&ide->problems, resp->session_id, (uint64_t)resp->id, ide->diag_refresh_paused))
        wsap_ide_refresh_diagnostics(ide);
}

static bool request_workspace_checks(wsap_ide *ide)
{
    ide->workspace_check_due_ms = 0;
    bool pending = false;
    for (size_t i = 0; i < WSAP_LSP_POOL_MAX; ++i) {
        const wsap_lsp_pool_slot *s = &ide->lsp_pool[i];
        if (!s->root || !wsap_project_root_for_path(ide->project, s->root)) continue;
        for (size_t j = 0; j < 2; ++j) {
            wsap_lsp_client *client = j ? s->aux : s->primary;
            if (!client) continue;
            if (!(j ? s->aux_initialized : s->initialized)) {
                pending = true;
                continue;
            }
            if (!wsap_lsp_supports_workspace_diagnostics(client)) continue;
            wsap_lsp_cancel_workspace(client);
            if (wsap_lsp_check_workspace(client, workspace_check_done, &ide->lsp_pool_cb_ctx[i][j]) > 0)
                pending = true;
        }
    }
    return pending;
}

static void start_project_python(wsap_ide *ide)
{
    /* Reuse the Files tree. A project check must not walk the disk on the UI thread. */
    size_t last_root = SIZE_MAX;
    for (size_t i = 0; i < wsap_project_entry_count(ide->project); ++i) {
        const wsap_project_entry *entry = wsap_project_entry_get(ide->project, i);
        if (entry->is_dir || entry->root_index == last_root) continue;
        if (has_ext_ci(entry->name, ".py") || has_ext_ci(entry->name, ".pyi") ||
            !strcmp(entry->name, "pyproject.toml") || !strcmp(entry->name, "ty.toml")) {
            lsp_pool_acquire(ide, "python", entry->path, false);
            last_root = entry->root_index;
        }
    }
}

static void show_workspace_problems(wsap_ide *ide)
{
    const wsap_tab *tab = wsap_ide_active_tab(ide);
    int dock = wsap_ide_dock_of_panel(ide, WSAP_PANEL_PROBLEMS);
    if ((!tab || tab->kind != WSAP_ITEM_DIAGNOSTICS) && dock >= 0 &&
        (!wsap_dock_is_open(ide, dock) || ide->dock_active_panel[dock] != WSAP_PANEL_PROBLEMS))
        wsap_ide_activate_dock_panel(ide, WSAP_PANEL_PROBLEMS);
}

void wsap_ide_check_workspace(wsap_ide *ide)
{
    if (!ide) return;
    if (!ide->settings.lsp_enabled || !wsap_project_root_count(ide->project)) {
        wsap_ide_show_toast(ide, ide->settings.lsp_enabled ? "Open a project folder first"
                                                            : "Language servers are off", NULL);
        return;
    }
    start_project_python(ide);
    ide->workspace_checks = true;
    bool pending = request_workspace_checks(ide);
    if (!pending) ide->workspace_checks = false;
    if (pending) show_workspace_problems(ide);
    wsap_ide_refresh_diagnostics(ide);
    wsap_ide_show_toast(ide, pending ? "Checking workspace" :
                        "No active server supports workspace checks. Published problems remain visible.", NULL);
}

/* The most recent checker task owns one provider independent of LSP sessions. */
#define CHECKER_PROVIDER UINT64_MAX

struct checker_target {
    wsap_tab *tab;
    bool received;
};

static bool restore_checker(const struct wsap_problem_report *r, void *data)
{
    struct checker_target *target = data;
    if (r->provider == CHECKER_PROVIDER && !tab_is_dirty(target->tab)) {
        target->received = true;
        restore_file_report(r, target->tab);
    }
    return true;
}

static void sync_checker_documents(wsap_ide *ide)
{
    for (wsap_pane_node *node = wsap_pane_first_leaf(ide->pane_root); node; node = wsap_pane_next_leaf(node)) {
        for (size_t i = 0; i < node->pane->tab_count; ++i) {
            wsap_tab *tab = node->pane->tabs[i];
            if (tab->kind != WSAP_ITEM_EDITOR) continue;
            struct checker_target target = {.tab = tab};
            discard_pending_diagnostics(tab, CHECKER_PROVIDER);
            if (ide->checker_batch)
                wsap_problems_set_open(&ide->problems, diagnostic_path(tab), true, restore_checker, &target);
            if (!target.received && editor_diagnostics_count(tab->editor->diagnostics))
                apply_diagnostics(tab->editor, CHECKER_PROVIDER, NULL);
        }
    }
}

static void stop_checker(wsap_ide *ide)
{
    wsap_checker_free(ide->checker);
    ide->checker = NULL;
    if (!ide->checker_batch) return;
    ide->checker_batch = 0;
    wsap_problems_finish(&ide->problems, CHECKER_PROVIDER, 0, false);
    sync_checker_documents(ide);
}

static bool collect_checker_report(const struct wsap_problem_report *r, void *data)
{
    wsap_ide *ide = data;
    if (wsap_project_root_for_path(ide->project, r->path))
        wsap_problems_publish(&ide->problems, r->path, CHECKER_PROVIDER, NULL, r->items,
                              r->count, false, ide->diag_refresh_paused, ide->checker_batch);
    return true;
}

static bool poll_checker(wsap_ide *ide)
{
    if (!ide->checker) return false;
    int status = wsap_checker_poll(ide->checker);
    if (!status) return false;
    const char *label = wsap_checker_message(ide->checker);
    if (status > 0) {
        ++ide->checker_batch;
        wsap_checker_visit(ide->checker, collect_checker_report, ide);
        wsap_problems_finish(&ide->problems, CHECKER_PROVIDER, ide->checker_batch, ide->diag_refresh_paused);
        sync_checker_documents(ide);
        char text[192];
        snprintf(text, sizeof(text), "%.158s finished", label);
        wsap_ide_show_toast(ide, text, NULL);
    } else {
        wsap_ide_show_toast(ide, label, NULL);
    }
    wsap_checker_free(ide->checker);
    ide->checker = NULL;
    wsap_ide_refresh_diagnostics(ide);
    return true;
}

void wsap_ide_stop_workspace_checks(wsap_ide *ide)
{
    if (!ide) return;
    stop_checker(ide);
    ide->workspace_checks = false;
    ide->workspace_check_due_ms = 0;
    for (size_t i = 0; i < WSAP_LSP_POOL_MAX; ++i) {
        wsap_lsp_pool_slot *slot = &ide->lsp_pool[i];
        for (size_t j = 0; j < 2; ++j) {
            wsap_lsp_client *client = j ? slot->aux : slot->primary;
            if (!client) continue;
            wsap_lsp_cancel_workspace(client);
            /* Valid request IDs are positive signed integers. */
            wsap_problems_finish(&ide->problems, wsap_lsp_client_session_id(client), UINT64_MAX, false);
        }
    }
    wsap_ide_refresh_diagnostics(ide);
    wsap_ide_show_toast(ide, "Workspace checks stopped", NULL);
}

void wsap_ide_ensure_lsp_for_active(wsap_ide *ide)
{
    if (!ide) return;
    wsap_editor_view *ev = wsap_ide_active_editor(ide);
    const char *lang = ev && ev->syntax ? lsp_lang_id(wsap_syntax_lang(ev->syntax)) : NULL;
    free(ide->python_venv_active);
    ide->python_venv_active = lang && !strcmp(lang, "python")
        ? resolve_python_venv(ide, editor_document_path(ev->doc)) : NULL;
    if (!ide->settings.lsp_enabled) return;
    /* Keep idle servers warm, but never route a command to the previous tab's server. */
    ide->lsp_pool_active = WSAP_LSP_POOL_MAX;
    lsp_pool_sync_mirrors(ide);
    if (!lang) return;
    size_t idx = lsp_pool_acquire(ide, lang, editor_document_path(ev->doc), true);
    if (idx < WSAP_LSP_POOL_MAX) {
        wsap_lsp_pool_slot *slot = &ide->lsp_pool[idx];
        wsap_tab *tab = wsap_ide_active_tab(ide);
        slot->last_used_seq = ++ide->lsp_use_seq;
        ide->lsp_pool_active = idx;
        lsp_pool_sync_mirrors(ide);
        if (slot->initialized) lsp_send_did_open_for_client(slot->primary, slot->lang, tab);
        if (slot->aux_initialized) lsp_send_did_open_for_client(slot->aux, slot->lang, tab);
        if (slot->initialized || slot->aux_initialized) schedule_lsp_doc_features(ide, tab, 150u);
    }
    wsap_ide_update_statusbar(ide);
}

/* Starts the servers of name's languages again, for all open files. */
static void reload_lsp_languages(wsap_ide *ide, const char *name)
{
    set_lsp_failure(ide, name, NULL);
    for (size_t i = 0; i < WSAP_LSP_POOL_MAX; ++i)
        if (ide->lsp_pool[i].lang && wsap_lsp_server_named(name, ide->lsp_pool[i].lang)) lsp_pool_stop_slot(ide, i);
    for (wsap_pane_node *n = wsap_pane_first_leaf(ide->pane_root); n; n = wsap_pane_next_leaf(n)) {
        for (size_t i = 0; i < n->pane->tab_count; ++i) {
            const wsap_editor_view *ev = n->pane->tabs[i]->editor;
            const char *lang = ev && ev->syntax ? lsp_lang_id(wsap_syntax_lang(ev->syntax)) : NULL;
            if (lang && wsap_lsp_server_named(name, lang))
                lsp_pool_acquire(ide, lang, editor_document_path(ev->doc), false);
        }
    }
}

static bool restart_slot_server(wsap_ide *ide, size_t idx, bool aux)
{
    wsap_lsp_pool_slot *slot = &ide->lsp_pool[idx];
    const char *name = aux ? slot->aux_name : slot->name;
    const wsap_lsp_server_spec *spec = name ? wsap_lsp_server_named(name, slot->lang) : NULL;
    disconnect_lsp_client(ide, slot, aux);
    bool ok = false;
    if (spec && !wsap_lsp_installed(spec, wsap_lsp_config_find(&ide->settings.lsp, spec->command)))
        set_lsp_failure(ide, spec->command, "The program does not exist");
    else if (spec) ok = lsp_slot_start(ide, idx, aux, spec);
    if (!slot->primary && !slot->aux) lsp_pool_stop_slot(ide, idx);
    if (idx == ide->lsp_pool_active) lsp_pool_sync_mirrors(ide);
    return ok;
}

size_t wsap_ide_restart_lsp(wsap_ide *ide)
{
    if (!ide) return 0;
    size_t started = 0, active = ide->lsp_pool_active;
    for (size_t i = 0; ide->settings.lsp_enabled && i < WSAP_LSP_POOL_MAX; ++i) {
        if (active < WSAP_LSP_POOL_MAX ? i != active : wsap_ide_active_editor(ide) != NULL) continue;
        if (ide->lsp_pool[i].name) started += restart_slot_server(ide, i, false);
        if (ide->lsp_pool[i].aux_name) started += restart_slot_server(ide, i, true);
    }
    if (!started) {
        if (active < WSAP_LSP_POOL_MAX) lsp_pool_stop_slot(ide, active);
        wsap_ide_ensure_lsp_for_active(ide);
        started = (ide->lsp != NULL) + (ide->lsp_aux != NULL);
    }
    lsp_status_changed(ide);
    return started;
}

void wsap_ide_restart_lsp_server(wsap_ide *ide, const char *name)
{
    if (!ide || !name || !ide->settings.lsp_enabled) return;
    bool found = false;
    for (size_t i = 0; i < WSAP_LSP_POOL_MAX; ++i) {
        const wsap_lsp_pool_slot *slot = &ide->lsp_pool[i];
        bool aux = slot->aux_name && !strcmp(slot->aux_name, name);
        if (!aux && (!slot->name || strcmp(slot->name, name))) continue;
        restart_slot_server(ide, i, aux);
        found = true;
    }
    if (!found) reload_lsp_languages(ide, name);
    wsap_ide_ensure_lsp_for_active(ide);
    lsp_status_changed(ide);
}

bool wsap_ide_set_lsp_config(wsap_ide *ide, struct wsap_lsp_config *config)
{
    char *name = strdup(config->name);
    if (!name || !wsap_lsp_configs_put(&ide->settings.lsp, config)) {
        free(name);
        wsap_lsp_config_clear(config);
        return false;
    }
    ide->lsp_config_revision++;
    bool saved = wsap_ide_save_settings(ide);
    if (ide->settings.lsp_enabled) {
        reload_lsp_languages(ide, name);
        wsap_ide_ensure_lsp_for_active(ide);
    }
    free(name);
    lsp_status_changed(ide);
    return saved;
}

const char *wsap_lsp_state_label(enum wsap_lsp_state state)
{
    static const char *const labels[] = {
        [WSAP_LSP_MISSING] = "Not installed", [WSAP_LSP_IDLE] = "Not running",
        [WSAP_LSP_STARTING] = "Starting", [WSAP_LSP_RUNNING] = "Running", [WSAP_LSP_FAILED] = "Failed",
    };
    return labels[state];
}

/* Like wsap_ide_lsp_state(), but does not look for the program on disk. */
static enum wsap_lsp_state live_lsp_state(const wsap_ide *ide, const char *name, char *detail, size_t size)
{
    enum wsap_lsp_state state = WSAP_LSP_IDLE;
    size_t used = 0;
    *detail = '\0';
    for (size_t i = 0; i < 2 * WSAP_LSP_POOL_MAX; ++i) {
        const wsap_lsp_pool_slot *slot = &ide->lsp_pool[i / 2];
        bool aux = i % 2, ready = aux ? slot->aux_initialized : slot->initialized;
        const wsap_lsp_client *client = aux ? slot->aux : slot->primary;
        const char *own = aux ? slot->aux_name : slot->name;
        if (!client || !own || strcmp(own, name)) continue;
        if (state != WSAP_LSP_RUNNING) state = ready ? WSAP_LSP_RUNNING : WSAP_LSP_STARTING;
        const char *version = used ? NULL : wsap_lsp_server_version(client);
        const char *slash = slot->root ? strrchr(slot->root, '/') : NULL;
        const char *folder = slash && slash[1] ? slash + 1 : slot->root ? slot->root : "";
        int wrote = snprintf(detail + used, size - used, "%s%s%s%s", used ? ", " : "", version ? version : "",
                             version ? " · " : "", folder);
        used = wrote < 0 || used + (size_t)wrote >= size ? size - 1 : used + (size_t)wrote;
    }
    const char *failure = state == WSAP_LSP_RUNNING ? NULL : lsp_failure(ide, name);
    if (!failure) return state;
    snprintf(detail, size, "%s", failure);
    return WSAP_LSP_FAILED;
}

enum wsap_lsp_state wsap_ide_lsp_state(const wsap_ide *ide, const char *name, char *detail, size_t size)
{
    enum wsap_lsp_state state = live_lsp_state(ide, name, detail, size);
    if (state != WSAP_LSP_IDLE) return state;
    const wsap_lsp_server_spec *spec = wsap_lsp_server_named(name, NULL);
    const struct wsap_lsp_configs *configs = &ide->settings.lsp;
    const struct wsap_lsp_config *config = wsap_lsp_config_find(configs, name);
    if (!spec || !wsap_lsp_installed(spec, config)) {
        if (config && config->path) snprintf(detail, size, "%s is not a program", config->path);
        else snprintf(detail, size, "%s is not in PATH", name);
        return WSAP_LSP_MISSING;
    }
    const wsap_lsp_server_spec *first = wsap_lsp_find_server(spec->language, configs);
    const wsap_lsp_server_spec *second = first ? wsap_lsp_find_secondary_server(spec->language, first->command, configs)
                                               : NULL;
    if (!ide->settings.lsp_enabled) snprintf(detail, size, "Language servers are off");
    else if (spec == first || spec == second) snprintf(detail, size, "Starts when you open a file");
    else if (second) snprintf(detail, size, "%s and %s run in its place", first->command, second->command);
    return state;
}

typedef struct open_dialog_post {
    wsap_ide *ide;
    yasl_loop *loop;
    bool folder;
    char **paths;
    size_t count;
    wui_tk_status status;
} open_dialog_post;

static void open_dialog_free(open_dialog_post *p)
{
    for (size_t i = 0; i < p->count; ++i) free(p->paths[i]);
    free(p->paths);
    free(p);
}

static void open_dialog_apply(void *ud)
{
    open_dialog_post *p = ud;
    if (!p) return;
    wsap_ide *ide = p->ide;
    if (ide && p->status == WUI_TK_OK && p->count > 0u) {
        for (size_t i = 0u; i < p->count; i++) {
            if (!p->paths[i] || !p->paths[i][0]) continue;
            if (p->folder || is_dir_path(p->paths[i])) {
                wsap_ide_open_folder(ide, p->paths[i]);
            } else {
                wsap_ide_open_file(ide, p->paths[i], 0u, 0u);
            }
        }
    } else if (ide && p->status != WUI_TK_OK && p->status != WUI_TK_ERR_NOT_FOUND) {
        wsap_modals_open_prompt(ide, p->folder ? WSAP_PROMPT_OPEN_FOLDER : WSAP_PROMPT_OPEN_FILE,
                                p->folder ? "Open Folder or File" : "Open File", "");
    }
    open_dialog_free(p);
}

static void open_dialog_done(void *ud, const wui_tk_file_dialog_result *result)
{
    open_dialog_post *post = ud;
    post->status = result ? result->status : WUI_TK_ERR_IO;
    if (post->status == WUI_TK_OK && result->count && result->paths) {
        post->paths = calloc(result->count, sizeof(*post->paths));
        if (!post->paths) post->status = WUI_TK_ERR_OUT_OF_MEMORY;
        for (size_t i = 0; post->paths && i < result->count; ++i) {
            if (!result->paths[i]) continue;
            char *path = strdup(result->paths[i]);
            if (!path) {
                post->status = WUI_TK_ERR_OUT_OF_MEMORY;
                break;
            }
#ifdef _WIN32
            wsap_forward_slashes(path);
#endif
            post->paths[post->count++] = path;
        }
    }
    if (yasl_loop_post(post->loop, open_dialog_apply, post) != 0) open_dialog_free(post);
}

void wsap_ide_request_open_dialog(wsap_ide *ide, bool folder)
{
    if (!ide) return;
    if (!ide->headless && ide->loop) {
        open_dialog_post *ctx = calloc(1u, sizeof(*ctx));
        if (ctx) {
            ctx->ide = ide;
            ctx->loop = ide->loop;
            ctx->folder = folder;
            const char *default_dir = (ide->project && wsap_project_root_count(ide->project) > 0u)
                ? wsap_project_root_path(ide->project, 0u) : NULL;
            wui_tk_file_dialog_request req = {
                .kind = folder ? WUI_TK_FILE_DIALOG_OPEN_FOLDER : WUI_TK_FILE_DIALOG_OPEN,
                .flags = folder ? 0u : WUI_TK_FILE_DIALOG_MULTIPLE,
                .title = folder ? "Open Folder" : "Open File",
                .default_dir = default_dir,
                .done = open_dialog_done,
                .userdata = ctx,
            };
            wui_tk_status st = wui_tk_file_dialog_show(&req);
            if (st == WUI_TK_OK) {
                return;
            }
            free(ctx);
        }
    }
    wsap_modals_open_prompt(ide, folder ? WSAP_PROMPT_OPEN_FOLDER : WSAP_PROMPT_OPEN_FILE,
                            folder ? "Open Folder or File" : "Open File", "");
}

void wsap_ide_update_title(wsap_ide *ide)
{
    if (!ide || !ide->title_label) return;
    const char *root_name = NULL;
    if (ide->project && wsap_project_root_count(ide->project) > 0u) {
        root_name = basename_of(wsap_project_root_path(ide->project, 0u));
    }
    wsap_tab *tab = wsap_ide_active_tab(ide);
    const char *tab_name = (tab && tab->title) ? tab->title : NULL;
    char title[256];
    if (root_name && tab_name) {
        snprintf(title, sizeof(title), "%s — %s", root_name, tab_name);
    } else if (root_name) {
        snprintf(title, sizeof(title), "%s", root_name);
    } else if (tab_name) {
        snprintf(title, sizeof(title), "%s", tab_name);
    } else {
        snprintf(title, sizeof(title), "wsap_editor");
    }
    wui_tk_label_set_text(ide->title_label, ide->title_compact ? "" : title);
    if (!ide->window) return;
    const char *current = wui_tk_yasl_window_title(ide->window);
    if (!current || strcmp(current, title) != 0) {
        wui_tk_yasl_window_set_title(ide->window, title);
    }
}

static void sync_sym_index_roots(wsap_ide *ide)
{
    if (!ide || !ide->sym_index) return;
    size_t rc = ide->project ? wsap_project_root_count(ide->project) : 0u;
    const char **roots = rc > 0u ? calloc(rc, sizeof(*roots)) : NULL;
    if (roots) {
        for (size_t i = 0u; i < rc; i++) {
            roots[i] = wsap_project_root_path(ide->project, i);
        }
        wsap_symbol_index_set_roots(ide->sym_index, roots, rc);
        free(roots);
    } else {
        wsap_symbol_index_set_roots(ide->sym_index, NULL, 0u);
    }
}

bool wsap_ide_run_task(wsap_ide *ide, size_t index)
{
    if (!ide || index >= ide->tasks.count) return false;
    const wsap_task *task = &ide->tasks.items[index];
    const char *title = task->label ? task->label : "Task";
    if (task->report_problems) {
        const wsap_tab *tab = wsap_ide_active_tab(ide);
        const char *root = tab && tab->path ? wsap_project_root_for_path(ide->project, tab->path) : NULL;
        if (!root) root = wsap_project_root_path(ide->project, 0);
        if (!root) {
            wsap_ide_show_toast(ide, "Open a project before running a checker", NULL);
            return false;
        }
        struct wsap_checker *job = wsap_checker_start(task, root);
        if (!job) {
            wsap_ide_show_toast(ide, "Could not start the checker", NULL);
            return false;
        }
        wsap_checker_free(ide->checker);
        ide->checker = job;
        show_workspace_problems(ide);
        wsap_ide_refresh_diagnostics(ide);
        wsap_ide_show_toast(ide, title, NULL);
    } else {
        const char *command = task->command;
        if (!wsap_task_command_valid(command)) {
            wsap_ide_show_toast(ide, "Could not start the task", NULL);
            return false;
        }
        const char *cwd = task->cwd;
        if ((!cwd || !cwd[0]) && ide->project && wsap_project_root_count(ide->project))
            cwd = wsap_project_root_path(ide->project, 0u);
        char **env = NULL;
        const char *bad_key = NULL;
        wsap_task_env_status env_status = wsap_task_build_env(task, &env, &bad_key);
        if (env_status != WSAP_TASK_ENV_OK) {
            if (env_status == WSAP_TASK_ENV_INVALID) {
                char message[256];
                if (bad_key) {
                    snprintf(message, sizeof(message),
                             "Invalid task environment variable \"%.120s\"", bad_key);
                } else {
                    snprintf(message, sizeof(message),
                             "Invalid task environment variable name");
                }
                wsap_ide_show_toast(ide, message, NULL);
            } else {
                wsap_ide_show_toast(ide, "Could not start the task", NULL);
            }
            return false;
        }
        if (ide->headless) {
            wsap_task_free_env(env);
            wsap_ide_show_toast(ide, title, NULL);
        } else {
            /* Reject a missing working directory before launching so Windows
             * shell tasks do not silently fall back to the editor directory. */
            if (cwd && cwd[0] && !is_dir_path(cwd)) {
                wsap_ide_show_toast(ide, "Could not start the task", NULL);
                wsap_task_free_env(env);
                return false;
            }
            char *program = NULL;
            bool shell = false;
            bool builtin = false;
            if (!wsap_task_resolve_program(command, cwd, env, &program,
                                           &shell, &builtin)) {
                char message[256];
                snprintf(message, sizeof(message), "Task program \"%.160s\" not found", command);
                wsap_ide_show_toast(ide, message, NULL);
                wsap_task_free_env(env);
                return false;
            }
#ifdef _WIN32
            if (shell) {
                char *cmdline = wsap_task_win_build_cmd_line(program, builtin, task,
                                                             wsap_task_win_cmd_max_units());
                free(program);
                if (!cmdline) {
                    wsap_ide_show_toast(ide, "Could not start the task", NULL);
                    wsap_task_free_env(env);
                    return false;
                }
                wsap_tab *opened = open_terminal_tab_spec(ide, cmdline, NULL,
                                                          (const char *const *)env,
                                                          title, cwd);
                free(cmdline);
                wsap_task_free_env(env);
                if (!opened) {
                    wsap_ide_show_toast(ide, "Could not start the task", NULL);
                    return false;
                }
            } else
#endif
            {
                (void)shell;
                (void)builtin;
                const char **argv = wsap_task_build_argv(task, program);
                if (!argv ||
                    !open_terminal_tab_spec(ide, NULL, argv,
                                            (const char *const *)env, title, cwd)) {
                    wsap_ide_show_toast(ide, "Could not start the task", NULL);
                    free(argv);
                    free(program);
                    wsap_task_free_env(env);
                    return false;
                }
                free(argv);
                free(program);
                wsap_task_free_env(env);
            }
        }
    }
    free(ide->last_task_cmd);
    ide->last_task_cmd = NULL;
    return wsap_tasks_set_last_index(&ide->tasks, index);
}

static bool same_task(const wsap_task *a, const wsap_task *b)
{
    if (a->arg_count != b->arg_count || a->env_count != b->env_count ||
        a->report_problems != b->report_problems ||
        strcmp(a->label, b->label) || strcmp(a->command, b->command) ||
        strcmp(a->cwd ? a->cwd : "", b->cwd ? b->cwd : "")) return false;
    for (size_t i = 0; i < a->arg_count; ++i)
        if (strcmp(a->args[i], b->args[i])) return false;
    for (size_t i = 0; i < a->env_count; ++i)
        if (strcmp(a->env[i].key, b->env[i].key) ||
            strcmp(a->env[i].value, b->env[i].value)) return false;
    return true;
}

bool wsap_ide_reload_debug_configs(wsap_ide *ide)
{
    if (!ide || !ide->dap) return false;
    /* A picker payload names a position in the previous list. */
    if (ide->modal_kind == WSAP_MODAL_DEBUG_SESSIONS ||
        (ide->modal_kind == WSAP_MODAL_NEW_PROCESS && ide->new_process_tab == 2))
        wsap_modals_close(ide);
    wsap_dap_clear_configs(ide->dap);
    bool ok = true;
    const wsap_tab *tab = wsap_ide_active_tab(ide);
    size_t roots = wsap_project_root_count(ide->project);
    for (size_t i = 0; i < roots; ++i) {
        const char *root = wsap_project_root_path(ide->project, i);
        if (!wsap_settings_is_path_trusted(&ide->settings, root)) continue;
        wsap_dap_config *configs = NULL;
        size_t count = 0;
        char error[sizeof(ide->toast_text)];
        const char *file = tab ? tab->path : NULL;
        if (!wsap_dap_load_configs(root, file, &configs, &count, error, sizeof(error))) {
            if (ok) wsap_ide_show_toast(ide, error, NULL);
            ok = false;
        }
        const char *owner = file ? wsap_project_root_for_path(ide->project, file) : NULL;
        bool inside = owner && !strcmp(owner, root);
        char *python = count ? wsap_ide_python_interpreter(ide, root, inside ? file : root, NULL) : NULL;
        for (size_t j = 0; j < count; ++j)
            if (wsap_debug_resolve(&configs[j], python)) wsap_dap_add_config(ide->dap, &configs[j]);
        free(python);
        wsap_dap_configs_free(configs, count);
    }
    return ok;
}

void wsap_ide_reload_project_configs(wsap_ide *ide)
{
    if (!ide) return;
    if (ide->checker || ide->checker_batch) {
        stop_checker(ide);
        wsap_ide_refresh_diagnostics(ide);
    }
    if (ide->modal_kind == WSAP_MODAL_TASKS ||
        (ide->modal_kind == WSAP_MODAL_NEW_PROCESS && ide->new_process_tab == 3))
        wsap_modals_close(ide);
    (void)wsap_ide_reload_debug_configs(ide);

    wsap_task_list tasks;
    wsap_tasks_init(&tasks);
    size_t roots = wsap_project_root_count(ide->project);
    for (size_t i = 0; i < roots; ++i) {
        const char *root = wsap_project_root_path(ide->project, i);
        if (wsap_settings_is_path_trusted(&ide->settings, root)) wsap_tasks_load_root(&tasks, root);
    }
    wsap_tasks_load_workspace(&tasks, NULL);
    size_t last = wsap_tasks_last_index(&ide->tasks);
    if (last < ide->tasks.count) {
        for (size_t i = 0; i < tasks.count; ++i) {
            if (same_task(&ide->tasks.items[last], &tasks.items[i])) {
                wsap_tasks_set_last_index(&tasks, i);
                break;
            }
        }
    }
    wsap_tasks_free(&ide->tasks);
    ide->tasks = tasks;
}

static bool workspace_has_untrusted_configs(const char *root)
{
    if (!root || !root[0]) return false;
    char path[PATH_MAX];
    struct stat st;
    static const char *const configs[] = { ".zed/tasks.json", ".zed/debug.json", ".wsap/debug.json" };
    for (size_t i = 0; i < sizeof(configs) / sizeof(configs[0]); ++i) {
        int n = snprintf(path, sizeof(path), "%s/%s", root, configs[i]);
        if (n > 0 && (size_t)n < sizeof(path) && stat(path, &st) == 0 && S_ISREG(st.st_mode))
            return true;
    }
    return false;
}

static void refresh_empty_workspace(wsap_ide *ide)
{
    if (ide->pane_root->pane && !ide->pane_root->pane->tab_count) {
        wsap_ide_rebuild_panes(ide);
    }
}

void wsap_ide_forget_project(wsap_ide *ide, const char *path)
{
    if (!ide || !wsap_settings_remove_recent_project(&ide->settings, path)) return;
    refresh_empty_workspace(ide);
    wsap_panels_rebuild_for(ide, WSAP_PANEL_ROOTS);
    wsap_ide_mark_session_dirty(ide);
}

static void switch_git_repository(wsap_ide *ide, const char *path, bool moved)
{
    wsap_git *repo = NULL;
    if (path) wsap_git_open(path, &repo);
    const char *before = wsap_git_workdir(ide->git);
    const char *after = wsap_git_workdir(repo);
    if ((!ide->git && !repo) || (before && after && !strcmp(before, after))) {
        wsap_git_close(repo);
        return;
    }
    wsap_git_close(ide->git);
    ide->git = repo;
    wsap_panels_git_repository_changed(ide, moved);
    wsap_ide_refresh_git_views(ide, true);
}

static void open_folder(wsap_ide *ide, const char *path, bool remember)
{
    if (!ide || !path || !path[0]) return;
    if (!wsap_project_add_root(ide->project, path)) {
        wsap_ide_show_toast(ide, "Folder not found", NULL);
        return;
    }
    wsap_panels_invalidate_search(ide);
    if (ide->watcher) {
        (void)wsap_watcher_add_root(ide->watcher, path);
    }
    sync_sym_index_roots(ide);
    wsap_modals_invalidate_file_cache(ide);
    switch_git_repository(ide, path, false);
    wsap_ide_reload_project_configs(ide);
    if (!wsap_settings_is_path_trusted(&ide->settings, path) && workspace_has_untrusted_configs(path))
        wsap_ide_show_toast(ide, "Untrusted worktree: project tasks/debug configs skipped", NULL);
    /* Opening from Welcome can pass a path owned by the recent-project list. */
    if (remember) wsap_settings_add_recent_project(&ide->settings, path);
    wsap_panels_reset_project_scroll(ide);
    refresh_empty_workspace(ide);
    wsap_panels_rebuild_for(ide, WSAP_PANEL_FILES);
    wsap_panels_rebuild_for(ide, WSAP_PANEL_ROOTS);
    wsap_ide_ensure_lsp_for_active(ide);
    wsap_ide_update_title(ide);
    wsap_ide_update_statusbar(ide);
    wsap_ide_mark_session_dirty(ide);
}

void wsap_ide_open_folder(wsap_ide *ide, const char *path)
{
    open_folder(ide, path, true);
}

static ptrdiff_t reveal_project_entry(wsap_ide *ide, const char *target, bool *expanded)
{
    const char *matched_root = wsap_project_root_for_path(ide->project, target);
    if (!matched_root) return -1;
    size_t root_len = strlen(matched_root);

    char prefix[PATH_MAX];
    snprintf(prefix, sizeof(prefix), "%s", matched_root);
    ptrdiff_t ridx = wsap_project_find_entry(ide->project, prefix);
    if (ridx >= 0) {
        const wsap_project_entry *re = wsap_project_entry_get(ide->project, (size_t)ridx);
        if (re && re->is_dir && !re->is_expanded && target[root_len]) {
            if (wsap_project_set_expanded(ide->project, (size_t)ridx, true)) {
                *expanded = true;
            }
        }
    }

    const char *cur = target + root_len;
    while (*cur == '/') cur++;
    while (*cur) {
        const char *slash = strchr(cur, '/');
        if (!slash) {
            break; /* stop before final component */
        }
        size_t plen = (size_t)(slash - target);
        if (plen >= sizeof(prefix)) break;
        memcpy(prefix, target, plen);
        prefix[plen] = '\0';
        ptrdiff_t didx = wsap_project_find_entry(ide->project, prefix);
        if (didx < 0) {
            break;
        }
        const wsap_project_entry *de = wsap_project_entry_get(ide->project, (size_t)didx);
        if (de && de->is_dir && !de->is_expanded) {
            if (wsap_project_set_expanded(ide->project, (size_t)didx, true)) {
                *expanded = true;
            }
        }
        cur = slash + 1;
        while (*cur == '/') cur++;
    }

    return wsap_project_find_entry(ide->project, target);
}

bool wsap_ide_reveal_path_in_tree(wsap_ide *ide, const char *path, bool ensure_panel_visible)
{
    if (!ide || !path || !*path || !wsap_project_root_count(ide->project)) return false;
    char real_buf[PATH_MAX];
    const char *target = realpath(path, real_buf) ? real_buf : path;
    bool expanded_any = false;
    wsap_tab *tab = wsap_ide_active_tab(ide);
    bool active = tab && path == tab->path;
    const wsap_project_entry *hint = active ? wsap_project_entry_get(ide->project, tab->project_row) : NULL;
    ptrdiff_t fidx = hint && !strcmp(hint->path, target) ? (ptrdiff_t)tab->project_row
        : reveal_project_entry(ide, target, &expanded_any);
    if (fidx < 0) {
        if (expanded_any) wsap_panels_rebuild_for(ide, WSAP_PANEL_FILES);
        return false;
    }

    if (active) tab->project_row = (size_t)fidx;
    wsap_panels_select_project_row(ide, (size_t)fidx);
    if (ensure_panel_visible) wsap_ide_activate_dock_panel(ide, WSAP_PANEL_FILES);
    int dock = wsap_ide_dock_of_panel(ide, WSAP_PANEL_FILES);
    if (dock >= 0 && ide->dock_active_panel[dock] == WSAP_PANEL_FILES) {
        if (!ensure_panel_visible && (expanded_any || !wsap_panels_project_tree(ide)))
            wsap_panels_rebuild_slot(ide, dock);
        wsap_panels_reveal_project_selection(ide);
    }
    return true;
}

static void close_folder_immediate(wsap_ide *ide, size_t root_index)
{
    if (!ide || !ide->project) return;
    size_t rc = wsap_project_root_count(ide->project);
    if (rc == 0u || root_index >= rc) return;

    const char *removed = wsap_project_root_path(ide->project, root_index);
    char removed_copy[PATH_MAX] = { 0 };
    if (removed && removed[0]) {
        snprintf(removed_copy, sizeof(removed_copy), "%s", removed);
    }
    bool had_git_here = false;
    if (ide->git && removed_copy[0]) {
        const char *wd = wsap_git_workdir(ide->git);
        if (wd && (path_is_same_or_descendant(removed_copy, wd) ||
                   path_is_same_or_descendant(wd, removed_copy))) {
            had_git_here = true;
        }
    }
    if (!wsap_project_remove_root(ide->project, root_index)) return;
    wsap_python_close_consoles(ide, removed_copy, true);
    if (ide->tests && !strcmp(ide->tests->root, removed_copy))
        wsap_python_clear_tests(ide);
    for (size_t i = 0; i < WSAP_LSP_POOL_MAX; ++i)
        if (ide->lsp_pool[i].root && !strcmp(ide->lsp_pool[i].root, removed_copy))
            lsp_pool_stop_slot(ide, i);
    wsap_ide_ensure_lsp_for_active(ide);
    wsap_ide_reload_project_configs(ide);
    if (ide->watcher && removed_copy[0]) {
        wsap_watcher_remove_root(ide->watcher, removed_copy);
    }

    wsap_panels_reset_project_scroll(ide);
    wsap_panels_invalidate_search(ide);
    sync_sym_index_roots(ide);
    wsap_modals_invalidate_file_cache(ide);

    size_t rem = wsap_project_root_count(ide->project);
    if (rem == 0u) {
        refresh_empty_workspace(ide);
        switch_git_repository(ide, NULL, false);
    } else if (had_git_here || !ide->git) {
        switch_git_repository(ide, wsap_project_root_path(ide->project, 0u), false);
    }

    wsap_panels_rebuild_for(ide, WSAP_PANEL_FILES);
    wsap_panels_rebuild_for(ide, WSAP_PANEL_ROOTS);
    wsap_ide_update_title(ide);
    wsap_ide_update_statusbar(ide);
    wsap_ide_show_toast(ide, rem == 0u ? "Closed folder" : "Removed folder from project", NULL);
    wsap_ide_mark_session_dirty(ide);
}

void wsap_ide_close_folder(wsap_ide *ide, size_t root_index)
{
    if (!ide || !ide->project || close_in_progress(ide)) return;
    const char *root = wsap_project_root_path(ide->project, root_index);
    if (!root || !(ide->pending_close_root = strdup(root))) return;
    ide->pending_close_kind = WSAP_CLOSE_FOLDER;
    continue_pending_close(ide);
}

static void close_all_folders_immediate(wsap_ide *ide)
{
    if (!ide || !ide->project) return;
    wsap_python_clear_tests(ide);
    wsap_python_close_consoles(ide, NULL, true);
    while (wsap_project_root_count(ide->project) > 0u) {
        wsap_project_remove_root(ide->project, 0u);
    }
    lsp_pool_stop_all(ide);
    wsap_ide_ensure_lsp_for_active(ide);
    wsap_ide_reload_project_configs(ide);
    if (ide->watcher) {
        wsap_watcher_clear(ide->watcher);
    }
    ide->project_selected = 0u;
    wsap_panels_reset_project_scroll(ide);
    wsap_panels_invalidate_search(ide);
    sync_sym_index_roots(ide);
    wsap_modals_invalidate_file_cache(ide);
    switch_git_repository(ide, NULL, false);
    refresh_empty_workspace(ide);
    wsap_panels_rebuild_for(ide, WSAP_PANEL_FILES);
    wsap_panels_rebuild_for(ide, WSAP_PANEL_ROOTS);
    wsap_ide_update_title(ide);
    wsap_ide_update_statusbar(ide);
    wsap_ide_show_toast(ide, "Closed all folders", NULL);
    wsap_ide_mark_session_dirty(ide);
}

void wsap_ide_close_all_folders(wsap_ide *ide)
{
    if (!ide || !ide->project || close_in_progress(ide)) return;
    ide->pending_close_kind = WSAP_CLOSE_ALL_FOLDERS;
    continue_pending_close(ide);
}

void wsap_ide_set_icon_pack(wsap_ide *ide, const char *theme_json_path)
{
    if (!ide) return;
    wsap_icon_pack *next = NULL;
    if (theme_json_path && theme_json_path[0]) {
        next = wsap_icon_pack_load(theme_json_path, ide->settings.dark_mode);
        if (!next) {
            wsap_ide_show_toast(ide, "Failed to load icon pack", NULL);
            return;
        }
    }
    char *copy = next ? strdup(theme_json_path) : NULL;
    if (next && !copy) {
        wsap_icon_pack_destroy(next);
        return;
    }
    free(ide->settings.icon_pack);
    ide->settings.icon_pack = copy;
    bool saved = wsap_ide_save_settings(ide);

    wsap_icon_cache_set_pack(ide->icon_cache, next);
    wsap_icon_pack_destroy(ide->icon_pack);
    ide->icon_pack = next;

    wsap_panels_refresh_settings(ide);
    wsap_ide_rebuild_panes(ide);
    wsap_panels_rebuild_for(ide, WSAP_PANEL_FILES);

    char msg[192];
    if (!saved) {
        snprintf(msg, sizeof(msg), "Icon pack changed, but settings could not be saved");
    } else if (next && wsap_icon_pack_name(next)) {
        snprintf(msg, sizeof(msg), "Icon pack: %.160s", wsap_icon_pack_name(next));
    } else {
        snprintf(msg, sizeof(msg), "Icon pack: Built-in");
    }
    wsap_ide_show_toast(ide, msg, NULL);
}

void wsap_ide_install_icon_pack(wsap_ide *ide, const char *spec)
{
    if (!ide || !spec || !spec[0]) return;
    if (ide->icon_install_job) {
        wsap_ide_show_toast(ide, "An icon pack install is already running", NULL);
        return;
    }
    wsap_icon_install_job *job = wsap_icon_pack_install_async(spec, NULL);
    if (!job) {
        wsap_ide_show_toast(ide, "Failed to start icon pack install", NULL);
        return;
    }
    ide->icon_install_job = job;
    char msg[256];
    snprintf(msg, sizeof(msg), "Installing icon pack: %.200s...", spec);
    wsap_ide_show_toast(ide, msg, NULL);
}

void wsap_ide_refresh_style(wsap_ide *ide)
{
    if (!ide) return;
    wui_tk_css_sheet next = { 0 };
    if (wsap_theme_build_css_with_fonts(ide->theme, ide->settings.ui_font_family,
                                        ide->settings.ui_font_size,
                                        ide->settings.buffer_font_family, &next)) {
        if (ide->has_css_sheet) wui_tk_css_sheet_destroy(&ide->css_sheet);
        ide->css_sheet = next;
        ide->has_css_sheet = true;
        if (ide->window) {
            /* The Cocoa window is opaque. Keep imported alpha on painted
             * layers, with an opaque base underneath. Wayland needs a clear
             * background outside the rounded window corners. */
            enum yasl_backend backend = yasl_get_backend();
            uint32_t clear = wui_tk_color_to_argb32(ide->theme->bg);
            if (backend == YASL_BACKEND_COCOA) clear |= 0xff000000u;
            if (backend == YASL_BACKEND_WAYLAND) clear = 0u;
            wui_tk_yasl_ui_set_style(ide->window, &ide->css_sheet, NULL, clear);
            for (int i = 0; i < WSAP_PANEL_COUNT; i++) {
                if (ide->floating[i].window)
                    wui_tk_yasl_ui_set_style(ide->floating[i].window, &ide->css_sheet, NULL,
                                             clear | 0xff000000u);
            }
        } else if (ide->ui_root && wui_tk_widget_surface(ide->ui_root)) {
            wui_tk_surface_set_sheet(wui_tk_widget_surface(ide->ui_root), &ide->css_sheet);
        }
    }
}

void wsap_ide_apply_theme(wsap_ide *ide, const char *theme_name)
{
    if (!ide) return;
    ide->theme = resolve_theme(ide, theme_name);
    const char *key = ide->theme->key ? ide->theme->key : ide->theme->name;
    if (!ide->settings.theme_name || strcmp(ide->settings.theme_name, key)) {
        char *copy = strdup(key);
        if (copy) {
            free(ide->settings.theme_name);
            ide->settings.theme_name = copy;
        }
    }
    refresh_theme(ide, true);
}

static void refresh_theme(wsap_ide *ide, bool reload_icons)
{
    ide->settings.dark_mode = ide->theme->dark;
    if (reload_icons && (ide->icon_pack || ide->settings.icon_pack)) {
        wsap_icon_pack *next = ide->settings.icon_pack ?
            wsap_icon_pack_load(ide->settings.icon_pack, ide->settings.dark_mode) : NULL;
        wsap_icon_cache_set_pack(ide->icon_cache, next);
        wsap_icon_pack_destroy(ide->icon_pack);
        ide->icon_pack = next;
    }

    wsap_ide_refresh_style(ide);

    build_status_left(ide);
    for (size_t i = 0u; i < ide->dock_term_count; i++) {
        if (ide->dock_terms[i].view) {
            wsap_terminal_view_set_theme(ide->dock_terms[i].view, ide->theme);
        }
        if (ide->dock_terms[i].split_view) {
            wsap_terminal_view_set_theme(ide->dock_terms[i].split_view, ide->theme);
        }
    }
    for (wsap_pane_node *n = wsap_pane_first_leaf(ide->pane_root); n; n = wsap_pane_next_leaf(n)) {
        for (size_t ti = 0; ti < n->pane->tab_count; ti++) {
            wsap_tab *t = n->pane->tabs[ti];
            if (t->diff_view) wsap_diff_view_set_theme(t->diff_view, ide->theme);
            else if (t->editor) wsap_editor_view_set_theme(t->editor, ide->theme);
            if (t->term_view) wsap_terminal_view_set_theme(t->term_view, ide->theme);
            if (t->md_view) wsap_md_view_set_theme(t->md_view, ide->theme);
            if (t->img_view) wsap_img_view_set_theme(t->img_view, ide->theme);
            if (t->table_view) wsap_table_view_set_theme(t->table_view, ide->theme);
            if (t->nb_view) wsap_notebook_view_set_theme(t->nb_view, ide->theme);
            if (t->graph_view) wsap_git_graph_view_set_theme(t->graph_view, ide->theme);
        }
    }
    wsap_panels_refresh_settings(ide);
    wsap_ide_rebuild_panes(ide);
    wsap_panels_rebuild_all(ide);
    if (ide->dnd) {
        wsap_dnd_set_theme(ide->dnd, ide->theme, ide->fonts);
        wsap_dnd_set_icon_cache(ide->dnd, ide->icon_cache);
    }
    wsap_ide_update_title(ide);
    wsap_ide_update_statusbar(ide);
}

static wsap_tab *find_tab_for_editor(const wsap_ide *ide, const wsap_editor_view *ev)
{
    if (!ide || !ev || !ide->pane_root) return NULL;
    for (wsap_pane_node *leaf = wsap_pane_first_leaf(ide->pane_root); leaf; leaf = wsap_pane_next_leaf(leaf)) {
        for (size_t ti = 0u; ti < leaf->pane->tab_count; ti++) {
            if (leaf->pane->tabs[ti] && leaf->pane->tabs[ti]->editor == ev) {
                return leaf->pane->tabs[ti];
            }
        }
    }
    return NULL;
}

static wsap_lsp_pool_slot *lsp_slot_owning_client(wsap_ide *ide,
                                                   const wsap_lsp_client *client,
                                                   bool *out_is_aux)
{
    if (!ide || !client) return NULL;
    for (size_t i = 0u; i < WSAP_LSP_POOL_MAX; i++) {
        wsap_lsp_pool_slot *s = &ide->lsp_pool[i];
        if (s->primary == client) {
            if (out_is_aux) *out_is_aux = false;
            return s;
        }
        if (s->aux == client) {
            if (out_is_aux) *out_is_aux = true;
            return s;
        }
    }
    return NULL;
}

static void update_lsp_deadline(wsap_ide *ide, uint64_t due)
{
    if (!ide->lsp_features_due_ms || due < ide->lsp_features_due_ms) ide->lsp_features_due_ms = due;
}

static void schedule_lsp_doc_features(wsap_ide *ide, wsap_tab *tab, uint32_t delay_ms)
{
    if (!ide || !ide->settings.lsp_enabled || !tab || !tab->editor || !tab->editor->doc ||
        !editor_document_path(tab->editor->doc)) return;
    tab->lsp_features_due_ms = workspace_now_ms(ide) + delay_ms;
    update_lsp_deadline(ide, tab->lsp_features_due_ms);
}

/* Look up the owner among live tabs. A request ID can be reused by another
 * server or a restarted session, even at the same document revision. */
static wsap_tab *take_lsp_feature_response(wsap_ide *ide, const wsap_lsp_response *resp)
{
    if (!ide || !resp || !ide->settings.lsp_enabled) return NULL;
    bool inlay = resp->kind == WSAP_LSP_REQ_INLAY_HINT;
    if (inlay && !ide->settings.inlay_hints) return NULL;
    for (wsap_pane_node *n = wsap_pane_first_leaf(ide->pane_root); n; n = wsap_pane_next_leaf(n)) {
        for (size_t i = 0; i < n->pane->tab_count; i++) {
            wsap_tab *tab = n->pane->tabs[i];
            wsap_lsp_doc_request *request = inlay ? &tab->inlay_request : &tab->fold_request;
            if (!lsp_request_matches(request, resp)) continue;
            request->id = 0;
            if (!lsp_request_current(ide, tab->editor, request)) {
                *request = (wsap_lsp_doc_request){0};
                return NULL;
            }
            if (!resp->has_error) return tab;
            *request = (wsap_lsp_doc_request){0};
            if (resp->error_code == -32601) {
                bool aux = false;
                wsap_lsp_client *client = lsp_client_for_editor(ide, tab->editor);
                wsap_lsp_pool_slot *slot = lsp_slot_owning_client(ide, client, &aux);
                if (slot) {
                    if (inlay) {
                        if (aux) slot->aux_no_inlay = true;
                        else slot->no_inlay = true;
                    } else {
                        if (aux) slot->aux_no_folding = true;
                        else slot->no_folding = true;
                    }
                    lsp_pool_sync_mirrors(ide);
                }
            }
            return NULL;
        }
    }
    return NULL;
}

static void lsp_inlay_hint_cb(const wsap_lsp_response *resp, void *ud)
{
    wsap_tab *tab = take_lsp_feature_response(ud, resp);
    if (!tab) return;
    wsap_inlay_hints_clear(&tab->editor->inlay_hints);
    const struct editor_text *txt = editor_document_text(tab->editor->doc);
    for (size_t i = 0u; i < resp->inlay_hint_count; i++) {
        const wsap_lsp_inlay_hint_info *h = &resp->inlay_hints[i];
        if (!h->label || !h->label[0]) continue;
        struct editor_line li;
        if (!editor_text_line(txt, h->position.line, &li)) continue;
        uint64_t off = li.start;
        struct editor_position ep = { h->position.line, h->position.character };
        (void)editor_text_offset_at(txt, ep, EDITOR_COLUMN_UTF16, &off);
        uint32_t byte_col = off >= li.start ? (uint32_t)(off - li.start) : 0u;
        enum wsap_inlay_kind kind = h->kind == 1 ? WSAP_INLAY_TYPE
                                  : h->kind == 2 ? WSAP_INLAY_PARAMETER
                                  : WSAP_INLAY_OTHER;
        char lbl[128];
        snprintf(lbl, sizeof(lbl), "%s%s%s",
                 h->padding_left ? " " : "",
                 h->label,
                 h->padding_right ? " " : "");
        (void)wsap_inlay_hints_add(&tab->editor->inlay_hints,
                                   h->position.line, byte_col, lbl, kind);
    }
    wui_tk_widget_invalidate_flags(&tab->editor->widget,
                                   WUI_TK_WIDGET_INVALIDATE_PAINT);
}

static void lsp_folding_range_cb(const wsap_lsp_response *resp, void *ud)
{
    wsap_tab *tab = take_lsp_feature_response(ud, resp);
    if (!tab) return;
    size_t count = resp->folding_range_count;
    struct wsap_fold_candidate *cands = count ? calloc(count, sizeof(*cands)) : NULL;
    if (count && !cands) {
        tab->fold_request = (wsap_lsp_doc_request){0};
        return;
    }
    for (size_t i = 0; i < count; i++) {
        cands[i].start_line = resp->folding_ranges[i].start_line;
        cands[i].end_line = resp->folding_ranges[i].end_line;
    }
    wsap_editor_view_set_fold_candidates(tab->editor, cands, count);
    free(cands);
}

static wsap_editor_view *find_doc_highlight_requester(wsap_ide *ide,
                                                       uint64_t client_id,
                                                       int64_t req_id)
{
    if (!ide || !ide->pane_root || client_id == 0u || req_id <= 0) return NULL;
    for (wsap_pane_node *leaf = wsap_pane_first_leaf(ide->pane_root); leaf; leaf = wsap_pane_next_leaf(leaf)) {
        for (size_t ti = 0u; ti < leaf->pane->tab_count; ti++) {
            wsap_tab *tab = leaf->pane->tabs[ti];
            wsap_editor_view *ev = tab ? tab->editor : NULL;
            if (ev && ev->doc_highlight_req_id == req_id &&
                ev->doc_highlight_client_id == client_id) {
                return ev;
            }
        }
    }
    return NULL;
}

static void lsp_doc_highlight_cb(const wsap_lsp_response *resp, void *ud)
{
    wsap_ide *ide = ud;
    if (!resp) return;
    uint64_t client_id = resp->session_id;
    wsap_editor_view *ev = find_doc_highlight_requester(ide, client_id, resp->id);
    if (!ev || !ev->doc) return;
    uint64_t rev = editor_document_revision(ev->doc);
    const struct wsap_cursor *pc = wsap_cursors_primary_const(&ev->cursors);
    wsap_lsp_client *current = lsp_client_for_editor(ide, ev);
    bool current_ok = ev == wsap_ide_active_editor(ide) &&
                      wsap_lsp_client_session_id(current) == client_id &&
                      ev->doc_highlight_req_rev == rev &&
                      pc && pc->anchor == pc->head &&
                      pc->head == ev->doc_highlight_req_off;
    if (!current_ok) {
        wsap_editor_view_clear_doc_highlights(ev);
        ev->doc_highlight_client_id = client_id;
        return;
    }
    ev->doc_highlight_req_id = 0;
    if (resp->has_error || resp->highlight_count == 0u) {
        wsap_editor_view_set_doc_highlights(ev, NULL, 0u, rev);
        return;
    }
    const struct editor_text *txt = editor_document_text(ev->doc);
    struct wsap_doc_highlight *hl = calloc(resp->highlight_count, sizeof(*hl));
    if (!hl) return;
    size_t n = 0u;
    for (size_t i = 0u; i < resp->highlight_count; i++) {
        const wsap_lsp_document_highlight_info *src = &resp->highlights[i];
        uint64_t start = wsap_lsp_byte_offset(txt, src->range.start);
        uint64_t end = wsap_lsp_byte_offset(txt, src->range.end);
        if (end <= start) continue;
        int kind = (src->kind >= 1 && src->kind <= 3) ? src->kind : 1;
        hl[n++] = (struct wsap_doc_highlight){
            .start = start,
            .end = end,
            .kind = (uint8_t)kind,
        };
    }
    wsap_editor_view_set_doc_highlights(ev, hl, n, rev);
    free(hl);
    /* For an unknown type name, clangd answers with the name declared after it. */
    if (!wsap_editor_view_in_doc_highlight(ev, pc->head))
        wsap_editor_view_set_doc_highlights(ev, NULL, 0u, rev);
}

static void poll_lsp_doc_highlight(wsap_ide *ide, uint64_t now_ms)
{
    if (!ide || now_ms == 0u) return;
    wsap_editor_view *ev = wsap_ide_active_editor(ide);
    if (!ev || !ev->doc) return;
    const struct wsap_cursor *pc = wsap_cursors_primary_const(&ev->cursors);
    bool collapsed = pc && pc->anchor == pc->head;
    wsap_lsp_client *client = ide->settings.lsp_enabled
        ? lsp_client_for_editor(ide, ev) : NULL;
    uint64_t client_id = wsap_lsp_client_session_id(client);
    const char *path = editor_document_path(ev->doc);
    if (!collapsed || !client || !wsap_lsp_is_alive(client) ||
        !wsap_lsp_supports_document_highlight(client) || !path || !path[0]) {
        if (ev->doc_highlights || ev->doc_highlight_req_id != 0 ||
            ev->doc_highlight_client_id != 0u || ev->doc_highlight_seen_valid ||
            ev->doc_highlight_due_valid) {
            wsap_editor_view_clear_doc_highlights(ev);
        }
        return;
    }
    uint64_t off = pc->head;
    uint64_t rev = editor_document_revision(ev->doc);
    bool same_text = ev->doc_highlight_seen_valid && ev->doc_highlight_seen_rev == rev &&
                     ev->doc_highlight_client_id == client_id;
    if (!same_text || ev->doc_highlight_seen_off != off) {
        uint64_t start, end;
        wsap_editor_view_caret_word(ev, &start, &end);
        if (same_text && !ev->doc_highlight_due_valid && !ev->doc_highlight_req_id && start < end &&
            start == ev->doc_highlight_word_start && end == ev->doc_highlight_word_end) {
            /* The answer is the same in the whole word. */
            ev->doc_highlight_seen_off = off;
            return;
        }
        /* On another occurrence of the symbol, keep the highlights until the next answer. */
        if (!same_text || !wsap_editor_view_in_doc_highlight(ev, off))
            wsap_editor_view_clear_doc_highlights(ev);
        ev->doc_highlight_req_id = 0;
        ev->doc_highlight_word_start = start;
        ev->doc_highlight_word_end = end;
        ev->doc_highlight_seen_valid = true;
        ev->doc_highlight_seen_off = off;
        ev->doc_highlight_seen_rev = rev;
        ev->doc_highlight_client_id = client_id;
        ev->doc_highlight_due_valid = true;
        ev->doc_highlight_due_ms = now_ms + 60u;
        return;
    }
    if (!ev->doc_highlight_due_valid || now_ms < ev->doc_highlight_due_ms) return;
    ev->doc_highlight_due_valid = false;
    wsap_lsp_position pos = { 0 };
    char *uri = wsap_lsp_path_to_uri(path);
    int64_t req_id = uri && lsp_pos_from_offset(editor_document_text(ev->doc), off, &pos) ?
        wsap_lsp_document_highlight(client, uri, pos, lsp_doc_highlight_cb, ide) : 0;
    free(uri);
    if (req_id <= 0) {
        wsap_editor_view_set_doc_highlights(ev, NULL, 0u, rev);
    } else {
        ev->doc_highlight_req_id = req_id;
        ev->doc_highlight_req_rev = rev;
        ev->doc_highlight_req_off = off;
    }
}

static bool inlay_covers_viewport(const wsap_tab *tab)
{
    const wsap_editor_view *ev = tab->editor;
    uint32_t first = ev->scroll_y_lines > 0 ? (uint32_t)ev->scroll_y_lines : 0;
    return first >= tab->inlay_first_line &&
           wsap_editor_view_last_visible_line(ev) <= tab->inlay_last_line;
}

static void request_lsp_doc_features(wsap_ide *ide, wsap_tab *tab)
{
    wsap_editor_view *ev = tab->editor;
    wsap_lsp_client *client = lsp_client_for_editor(ide, ev);
    bool aux = false;
    wsap_lsp_pool_slot *slot = lsp_slot_owning_client(ide, client, &aux);
    if (!slot || !ev->doc) return;
    bool inlay = ide->settings.inlay_hints && !(aux ? slot->aux_no_inlay : slot->no_inlay) &&
                 !(lsp_request_current(ide, ev, &tab->inlay_request) && inlay_covers_viewport(tab));
    bool fold = !(aux ? slot->aux_no_folding : slot->no_folding) &&
                !lsp_request_current(ide, ev, &tab->fold_request);
    const char *path = editor_document_path(ev->doc);
    if (!path || (!inlay && !fold)) return;
    char *uri = wsap_lsp_path_to_uri(path);
    if (!uri) return;
    const struct editor_text *text = editor_document_text(ev->doc);
    uint32_t total = editor_text_line_count(text);
    if (inlay && total) {
        /* Leave room in both directions so small scrolls need no round trip. */
        uint32_t first = ev->scroll_y_lines > 0 ? (uint32_t)ev->scroll_y_lines : 0;
        if (first >= total) first = total - 1;
        uint32_t last = wsap_editor_view_last_visible_line(ev);
        tab->inlay_first_line = first > 40 ? first - 40 : 0;
        tab->inlay_last_line = total - last > 40 ? last + 40 : total - 1;
        wsap_lsp_range range = { .start = { tab->inlay_first_line, 0 } };
        if (tab->inlay_last_line == total - 1) {
            lsp_pos_from_offset(text, editor_text_length(text), &range.end);
        } else {
            range.end.line = tab->inlay_last_line + 1;
        }
        int64_t id = wsap_lsp_inlay_hint(client, uri, range, lsp_inlay_hint_cb, ide);
        tab->inlay_request = lsp_doc_request(client, ev, id);
    }
    if (fold) {
        int64_t id = wsap_lsp_folding_range(client, uri, lsp_folding_range_cb, ide);
        tab->fold_request = lsp_doc_request(client, ev, id);
    }
    free(uri);
}

static void poll_lsp_doc_features(wsap_ide *ide, uint64_t now_ms)
{
    if (!ide || !now_ms) return;
    poll_lsp_doc_highlight(ide, now_ms);
    if (!ide->settings.lsp_enabled) return;
    if (ide->settings.inlay_hints) {
        for (wsap_pane_node *n = wsap_pane_first_leaf(ide->pane_root); n; n = wsap_pane_next_leaf(n)) {
            wsap_tab *tab = wsap_pane_active_tab(n->pane);
            if (tab && tab->inlay_request.session_id && !tab->lsp_features_due_ms &&
                !inlay_covers_viewport(tab)) {
                schedule_lsp_doc_features(ide, tab, 100);
            }
        }
    }
    if (!ide->lsp_features_due_ms || now_ms < ide->lsp_features_due_ms) return;
    ide->lsp_features_due_ms = 0;
    for (wsap_pane_node *n = wsap_pane_first_leaf(ide->pane_root); n; n = wsap_pane_next_leaf(n)) {
        for (size_t i = 0; i < n->pane->tab_count; i++) {
            wsap_tab *tab = n->pane->tabs[i];
            if (!tab->lsp_features_due_ms) continue;
            if (now_ms < tab->lsp_features_due_ms) {
                update_lsp_deadline(ide, tab->lsp_features_due_ms);
            } else {
                tab->lsp_features_due_ms = 0;
                request_lsp_doc_features(ide, tab);
            }
        }
    }
}

/* Tells the language servers what changed on disk. They keep their own copy of
 * every file they read, and a server that is not told never reads it again. */
static void report_files_to_servers(wsap_ide *ide, const struct wsap_watch_event *events, size_t count)
{
    wsap_lsp_file_event changes[64];
    size_t n = 0;
    for (size_t i = 0; i < count && n < 64u; ++i) {
        const struct wsap_watch_event *event = &events[i];
        if (event->kind & WSAP_WATCH_RESCAN) {
            /* The lost events have no paths. A server that watches everything
             * rescans a folder that it hears about again. */
            for (size_t r = 0; r < wsap_project_root_count(ide->project) && n < 64u; ++r)
                changes[n++] = (wsap_lsp_file_event){
                    wsap_project_root_path(ide->project, r), WSAP_LSP_FILE_CREATED };
            continue;
        }
        /* Saving by rename arrives as a move, and one event can cover several
         * changes. The file as it is now decides which of them still holds. */
        struct stat st;
        bool added = event->kind & (WSAP_WATCH_CREATED | WSAP_WATCH_MOVED);
        changes[n++] = (wsap_lsp_file_event){ event->path,
            stat(event->path, &st) != 0 ? WSAP_LSP_FILE_DELETED
            : added ? WSAP_LSP_FILE_CREATED : WSAP_LSP_FILE_CHANGED };
    }
    for (size_t i = 0; n && i < WSAP_LSP_POOL_MAX; ++i) {
        const wsap_lsp_pool_slot *slot = &ide->lsp_pool[i];
        for (size_t j = 0; j < 2; ++j) {
            wsap_lsp_client *client = j ? slot->aux : slot->primary;
            if (!(j ? slot->aux_initialized : slot->initialized) || !client) continue;
            if (wsap_lsp_did_change_files(client, changes, n) && ide->workspace_checks &&
                wsap_lsp_supports_workspace_diagnostics(client)) {
                wsap_lsp_cancel_workspace(client);
                schedule_workspace_check(ide);
            }
        }
    }
}

static bool poll_watcher(wsap_ide *ide, uint64_t now_ms)
{
    bool changed = false;
    bool structural = false;
    struct wsap_watch_event evs[64];
    size_t n = wsap_watcher_poll(ide->watcher, evs, 64u);
    ide->watch_more = n == 64u;
    if (n) report_files_to_servers(ide, evs, n);
    bool reports_changed = false;
    for (size_t i = 0; i < n; i++) {
        const struct wsap_watch_event *ev = &evs[i];
        if (ide->problems.size)
            reports_changed |= wsap_problems_recheck(&ide->problems,
                ev->kind & WSAP_WATCH_RESCAN ? NULL : ev->path);
        if (ev->kind & (WSAP_WATCH_CREATED | WSAP_WATCH_DELETED |
                        WSAP_WATCH_MOVED | WSAP_WATCH_RESCAN)) {
            structural = true;
        } else if (!structural && (ev->kind & WSAP_WATCH_MODIFIED) && ide->sym_index) {
            wsap_symbol_index_invalidate_path(ide->sym_index, ev->path);
        }
    }
    if (reports_changed) wsap_ide_refresh_diagnostics(ide);
    if (structural) {
        wsap_modals_invalidate_file_cache(ide);
        if (ide->sym_index) wsap_symbol_index_invalidate_files(ide->sym_index);
        ide->watch_refresh_pending = true;
        ide->watch_refresh_git = true;
        ide->watch_refresh_due_ms = now_ms ? now_ms + 250u : 0;
    }

    /* Check each open file once per batch. This covers replacement by rename,
     * hard links, and coalesced events that carry only a directory path.
     * The idle check also covers standalone tabs and unavailable watches. */
    uint64_t clock_ms = wsap_clock_ns() / 1000000u;
    if (n || clock_ms >= ide->watch_check_due_ms) {
        ide->watch_check_due_ms = clock_ms + 750u;
        if (poll_config(ide, &ide->settings_file)) changed = true;
        if (poll_config(ide, &ide->keymap_file)) changed = true;
        for (wsap_pane_node *leaf = wsap_pane_first_leaf(ide->pane_root); leaf; leaf = wsap_pane_next_leaf(leaf)) {
            for (size_t ti = 0; ti < leaf->pane->tab_count; ti++) {
                wsap_tab *tab = leaf->pane->tabs[ti];
                if (tab && tab->diff_view && ti == leaf->pane->active_index &&
                    refresh_diff_tab(ide, tab, false)) changed = true;
                if (!tab || tab->kind != WSAP_ITEM_EDITOR || !tab->editor || !tab->editor->doc)
                    continue;
                if (!editor_document_disk_changed(tab->editor->doc)) {
                    tab->disk_conflict = false;
                    continue;
                }
                if (!tab_is_dirty(tab) && reload_external_tab(ide, tab)) {
                    changed = true;
                } else if (warn_external_change(ide, tab)) {
                    changed = true;
                }
            }
        }
    }
    if ((ide->watch_refresh_pending || ide->watch_refresh_git) &&
        (!now_ms || now_ms >= ide->watch_refresh_due_ms)) {
        if (ide->watch_refresh_pending) {
            ide->watch_refresh_pending = false;
            if (ide->project) (void)wsap_project_refresh(ide->project);
            int files = wsap_ide_dock_of_panel(ide, WSAP_PANEL_FILES);
            if (files >= 0 && wsap_dock_is_open(ide, files) &&
                ide->dock_active_panel[files] == WSAP_PANEL_FILES)
                wsap_panels_rebuild_slot(ide, files);
        }
        if (ide->watch_refresh_git) {
            ide->watch_refresh_git = false;
            wsap_ide_refresh_git_for_active(ide);
            refresh_git_panel(ide);
        }
        changed = true;
    }
    return changed;
}

bool wsap_ide_session_env_disabled(void)
{
    const char *env = getenv("WSAP_NO_SESSION");
    return env && (strcmp(env, "1") == 0 ||
                   strcasecmp(env, "true") == 0 ||
                   strcasecmp(env, "on") == 0);
}

bool wsap_ide_has_saved_session(void)
{
    char *path = wsap_settings_session_path();
    if (!path) return false;
    struct stat st;
    bool exists = (stat(path, &st) == 0 && S_ISREG(st.st_mode));
    free(path);
    return exists;
}

void wsap_ide_mark_session_dirty(wsap_ide *ide)
{
    if (!ide || ide->headless || ide->session_disabled || ide->session_save_disabled) {
        return;
    }
    ide->session_dirty = true;
    if (ide->window) {
        ide->session_save_due_ms = wui_tk_yasl_window_frame_time_ms(ide->window) + 500u;
    }
}

static yyjson_mut_val *serialize_pane_node(yyjson_mut_doc *mdoc, const wsap_ide *ide,
                                           const wsap_pane_node *node)
{
    if (!node) return NULL;
    yyjson_mut_val *obj = yyjson_mut_obj(mdoc);
    if (!node->pane) {
        const char *dir = node->dir == WSAP_SPLIT_HORIZONTAL ? "horizontal"
                        : node->dir == WSAP_SPLIT_VERTICAL ? "vertical" : "none";
        yyjson_mut_obj_add_strcpy(mdoc, obj, "dir", dir);
        yyjson_mut_obj_add_real(mdoc, obj, "ratio", (double)node->ratio);
        yyjson_mut_val *f = serialize_pane_node(mdoc, ide, node->first);
        yyjson_mut_val *s = serialize_pane_node(mdoc, ide, node->second);
        if (f) yyjson_mut_obj_add_val(mdoc, obj, "first", f);
        if (s) yyjson_mut_obj_add_val(mdoc, obj, "second", s);
        return obj;
    }
    const wsap_pane *p = node->pane;
    yyjson_mut_obj_add_strcpy(mdoc, obj, "dir", "none");
    yyjson_mut_obj_add_bool(mdoc, obj, "active_pane", p == ide->active_pane);
    yyjson_mut_val *tabs = yyjson_mut_arr(mdoc);
    size_t saved_active = 0u;
    size_t saved_count = 0u;
    for (size_t i = 0u; i < p->tab_count; i++) {
        const wsap_tab *t = p->tabs[i];
        if (!t) continue;
        if (t->kind == WSAP_ITEM_TERMINAL || t->kind == WSAP_ITEM_SEARCH_RESULTS) continue;
        if ((is_file_tab(t->kind) || is_preview(t->kind) || t->kind == WSAP_ITEM_DIFF) &&
            (!t->path || !t->path[0])) continue;
        /* If the active tab is transient, select its closest saved predecessor. */
        if (i <= p->active_index) saved_active = saved_count;
        yyjson_mut_val *to = yyjson_mut_obj(mdoc);
        yyjson_mut_obj_add_uint(mdoc, to, "kind", (uint64_t)t->kind);
        if (t->path && t->path[0]) {
            yyjson_mut_obj_add_strcpy(mdoc, to, "path", t->path);
        }
        if (t->title && t->title[0]) {
            yyjson_mut_obj_add_strcpy(mdoc, to, "title", t->title);
        }
        yyjson_mut_obj_add_bool(mdoc, to, "pinned", t->pinned);
        if (t->editor) {
            wsap_editor_position pos = editor_position(t->editor);
            yyjson_mut_obj_add_uint(mdoc, to, "caret", pos.caret);
            yyjson_mut_obj_add_uint(mdoc, to, "anchor", pos.anchor);
            yyjson_mut_obj_add_sint(mdoc, to, "scroll_y_lines", pos.line);
            yyjson_mut_obj_add_sint(mdoc, to, "scroll_y_subrow", pos.subrow);
            yyjson_mut_obj_add_real(mdoc, to, "scroll_y_fraction", pos.fractional_row);
            yyjson_mut_obj_add_real(mdoc, to, "scroll_x", pos.scroll_x);
        }
        yyjson_mut_arr_append(tabs, to);
        saved_count++;
    }
    yyjson_mut_obj_add_uint(mdoc, obj, "active_index", saved_active);
    yyjson_mut_obj_add_val(mdoc, obj, "tabs", tabs);
    return obj;
}

static yyjson_mut_val *serialize_dock_panels(yyjson_mut_doc *doc, const wsap_ide *ide, int slot)
{
    yyjson_mut_val *items = yyjson_mut_arr(doc);
    for (size_t i = 0; i < ide->dock_panel_count[slot]; ++i)
        yyjson_mut_arr_add_uint(doc, items, ide->dock_panels[slot][i]);
    return items;
}

static bool serialize_session_preferences(yyjson_mut_doc *doc, const wsap_settings *settings)
{
    yyjson_mut_val *root = yyjson_mut_doc_get_root(doc);
    yyjson_mut_val *recent = yyjson_mut_obj_add_arr(doc, root, "recent_projects");
    yyjson_mut_val *baseline = yyjson_mut_obj_add_obj(doc, root, "settings");
    if (!recent || !baseline) return false;
    for (size_t i = 0; i < settings->recent_project_count; ++i)
        if (!yyjson_mut_arr_add_str(doc, recent, settings->recent_projects[i])) return false;

    /* A settings edit while the editor is closed takes precedence over the
     * corresponding session value. Compare only preferences the session overrides. */
    const yyjson_val *source = yyjson_doc_get_root(settings->source);
    const char *keys[2 * WSAP_DOCK_COUNT + 2] = { "left_dock_panel", "recent_projects" };
    size_t count = 2;
    for (int d = 0; d < WSAP_DOCK_COUNT; ++d) {
        if (dock_specs[d].size_setting) keys[count++] = dock_specs[d].size_setting;
        if (dock_specs[d].open_setting) keys[count++] = dock_specs[d].open_setting;
    }
    for (size_t i = 0; i < count; ++i) {
        yyjson_val *v = yyjson_obj_get(source, keys[i]);
        if (v && !yyjson_mut_obj_add_val(doc, baseline, keys[i], yyjson_val_mut_copy(doc, v)))
            return false;
    }
    return true;
}

bool wsap_ide_save_session(wsap_ide *ide)
{
    if (!ide || ide->headless || ide->session_disabled) return false;
    for (wsap_pane_node *n = wsap_pane_first_leaf(ide->pane_root); n; n = wsap_pane_next_leaf(n))
        for (size_t i = 0; i < n->pane->tab_count; ++i)
            wsap_recovery_capture(ide, n->pane->tabs[i], true);
    if (ide->session_save_disabled) return false;
    char *path = wsap_settings_session_path();
    if (!path) return false;
    yyjson_mut_doc *mdoc = yyjson_mut_doc_new(NULL);
    if (!mdoc) {
        free(path);
        return false;
    }
    yyjson_mut_val *root = yyjson_mut_obj(mdoc);
    yyjson_mut_doc_set_root(mdoc, root);

    yyjson_mut_val *roots = yyjson_mut_arr(mdoc);
    size_t rc = ide->project ? wsap_project_root_count(ide->project) : 0u;
    for (size_t i = 0u; i < rc; i++) {
        const char *rp = wsap_project_root_path(ide->project, i);
        if (rp && rp[0]) yyjson_mut_arr_add_strcpy(mdoc, roots, rp);
    }
    yyjson_mut_obj_add_val(mdoc, root, "roots", roots);

    yyjson_mut_val *docks = yyjson_mut_obj(mdoc);
    yyjson_mut_val *panels = yyjson_mut_arr(mdoc);
    yyjson_mut_val *active = yyjson_mut_arr(mdoc);
    for (int d = 0; d < WSAP_DOCK_COUNT; d++) {
        yyjson_mut_obj_add_bool(mdoc, docks, dock_specs[d].open_key, *dock_open_flag(ide, d));
        yyjson_mut_obj_add_real(mdoc, docks, dock_specs[d].size_key, *dock_size(ide, d));
        yyjson_mut_arr_append(panels, serialize_dock_panels(mdoc, ide, d));
        yyjson_mut_arr_add_uint(mdoc, active, (uint64_t)ide->dock_active_panel[d]);
    }
    yyjson_mut_obj_add_val(mdoc, docks, "panels", panels);
    yyjson_mut_obj_add_val(mdoc, docks, "active_panel", active);
    yyjson_mut_val *floating = yyjson_mut_arr(mdoc);
    for (int d = WSAP_DOCK_COUNT; d < WSAP_DOCK_CAP; ++d) {
        if (!ide->dock_panel_count[d]) continue;
        const wsap_floating_dock *f = &ide->floating[d - WSAP_DOCK_COUNT];
        yyjson_mut_val *group = yyjson_mut_arr_add_obj(mdoc, floating);
        yyjson_mut_obj_add_val(mdoc, group, "panels", serialize_dock_panels(mdoc, ide, d));
        yyjson_mut_obj_add_uint(mdoc, group, "active_panel", ide->dock_active_panel[d]);
        yyjson_mut_obj_add_int(mdoc, group, "home", f->home);
        yyjson_mut_obj_add_uint(mdoc, group, "home_index", f->home_index);
        yyjson_mut_obj_add_int(mdoc, group, "width", f->size.x);
        yyjson_mut_obj_add_int(mdoc, group, "height", f->size.y);
        if (f->has_position) {
            yyjson_mut_obj_add_int(mdoc, group, "x", f->position.x);
            yyjson_mut_obj_add_int(mdoc, group, "y", f->position.y);
        }
    }
    yyjson_mut_obj_add_val(mdoc, docks, "floating", floating);
    yyjson_mut_obj_add_val(mdoc, root, "docks", docks);

    yyjson_mut_val *pt = serialize_pane_node(mdoc, ide, ide->pane_root);
    if (pt) yyjson_mut_obj_add_val(mdoc, root, "pane_tree", pt);

    bool saved = serialize_session_preferences(mdoc, &ide->settings) && wsap_config_write_json(path, mdoc);
    yyjson_mut_doc_free(mdoc);
    free(path);
    if (!saved) return false;
    ide->session_dirty = false;
    ide->session_save_due_ms = 0u;
    return true;
}

static float split_ratio(double ratio)
{
    return (float)fmax(0.15, fmin(0.85, ratio));
}

static wsap_pane_node *restore_pane_node(wsap_ide *ide, yyjson_val *obj,
                                         wsap_pane_node *parent,
                                         wsap_pane **out_active_pane,
                                         size_t *out_restored_tabs)
{
    if (!obj || !yyjson_is_obj(obj)) return NULL;
    yyjson_val *dir_v = yyjson_obj_get(obj, "dir");
    const char *dir_s = (dir_v && yyjson_is_str(dir_v)) ? yyjson_get_str(dir_v) : "none";
    wsap_pane_node *node = calloc(1u, sizeof(*node));
    if (!node) return NULL;
    node->parent = parent;
    if (strcmp(dir_s, "horizontal") == 0 || strcmp(dir_s, "vertical") == 0) {
        node->dir = strcmp(dir_s, "horizontal") == 0 ? WSAP_SPLIT_HORIZONTAL : WSAP_SPLIT_VERTICAL;
        yyjson_val *rv = yyjson_obj_get(obj, "ratio");
        node->ratio = yyjson_is_num(rv) ? split_ratio(yyjson_get_num(rv)) : 0.5f;
        node->first = restore_pane_node(ide, yyjson_obj_get(obj, "first"),
                                        node, out_active_pane, out_restored_tabs);
        node->second = restore_pane_node(ide, yyjson_obj_get(obj, "second"),
                                         node, out_active_pane, out_restored_tabs);
        if (!node->first && !node->second) {
            free(node);
            return NULL;
        }
        if (!node->first) {
            wsap_pane_node *only = node->second;
            only->parent = parent;
            free(node);
            return only;
        }
        if (!node->second) {
            wsap_pane_node *only = node->first;
            only->parent = parent;
            free(node);
            return only;
        }
        return node;
    }

    wsap_pane *pane = pane_create();
    if (!pane) {
        free(node);
        return NULL;
    }
    node->pane = pane;

    yyjson_val *tabs = yyjson_obj_get(obj, "tabs");
    size_t target_active = 0u, selected = 0u;
    yyjson_val *ai = yyjson_obj_get(obj, "active_index");
    if (ai && yyjson_is_int(ai) && yyjson_get_sint(ai) >= 0) {
        target_active = (size_t)yyjson_get_sint(ai);
    }
    if (tabs && yyjson_is_arr(tabs)) {
        size_t idx = 0u, max = 0u;
        yyjson_val *tv = NULL;
        yyjson_arr_foreach(tabs, idx, max, tv) {
            if (!yyjson_is_obj(tv)) continue;
            yyjson_val *kv = yyjson_obj_get(tv, "kind");
            if (!kv || !yyjson_is_int(kv)) continue;
            int kind_i = (int)yyjson_get_sint(kv);
            if (kind_i < WSAP_ITEM_EDITOR || kind_i > WSAP_ITEM_DIAGNOSTICS) continue;
            wsap_item_kind kind = (wsap_item_kind)kind_i;
            yyjson_val *pv = yyjson_obj_get(tv, "path");
            const char *path = (pv && yyjson_is_str(pv)) ? yyjson_get_str(pv) : NULL;
            yyjson_val *tlv = yyjson_obj_get(tv, "title");
            const char *title = (tlv && yyjson_is_str(tlv)) ? yyjson_get_str(tlv) : NULL;
            if (kind == WSAP_ITEM_TERMINAL) continue;
            if ((is_file_tab(kind) || is_preview(kind) || kind == WSAP_ITEM_DIFF) &&
                (!path || !path[0])) continue;
            if (path) {
                struct stat st;
                if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) continue;
            }
            wsap_tab *opened = is_file_tab(kind) ? file_tab_for_path(ide, path, true)
                                                 : create_view_tab(ide, kind, title, path);
            if (!pane_add_tab(pane, opened)) {
                tab_destroy(opened);
                continue;
            }
            yyjson_val *pin = yyjson_obj_get(tv, "pinned");
            if (pin && yyjson_is_bool(pin)) opened->pinned = yyjson_get_bool(pin);
            if (opened->editor && opened->editor->doc) {
                yyjson_val *caret = yyjson_obj_get(tv, "caret");
                yyjson_val *anchor = yyjson_obj_get(tv, "anchor");
                yyjson_val *x = yyjson_obj_get(tv, "scroll_x");
                uint64_t head = yyjson_get_uint(caret);
                wsap_editor_position pos = {
                    .caret = head,
                    .anchor = yyjson_is_uint(anchor) ? yyjson_get_uint(anchor) : head,
                    .line = wui_tk_sat_i32(yyjson_get_sint(yyjson_obj_get(tv, "scroll_y_lines"))),
                    .subrow = wui_tk_sat_i32(yyjson_get_sint(yyjson_obj_get(tv, "scroll_y_subrow"))),
                    .fractional_row = yyjson_get_num(yyjson_obj_get(tv, "scroll_y_fraction")),
                    .scroll_x = yyjson_is_num(x) ? yyjson_get_num(x)
                        : yyjson_get_num(yyjson_obj_get(tv, "scroll_x_px")) /
                          wui_tk_widget_scale(&opened->editor->widget),
                };
                restore_editor_position(opened->editor, pos);
            }
            if (idx <= target_active) selected = pane->active_index;
            if (out_restored_tabs) (*out_restored_tabs)++;
        }
    }
    pane->active_index = selected;
    yyjson_val *ap = yyjson_obj_get(obj, "active_pane");
    if (ap && yyjson_is_bool(ap) && yyjson_get_bool(ap) && out_active_pane) {
        *out_active_pane = pane;
    }
    return node;
}

static void clear_dock_layout(wsap_ide *ide)
{
    /* Release borrowed views before another slot mounts them, regardless of
     * the order of the old and new slots. Keep floating windows for reuse. */
    memset(ide->dock_panel_count, 0, sizeof(ide->dock_panel_count));
    wsap_panels_rebuild_all(ide);
}

void wsap_ide_reset_dock_layout(wsap_ide *ide)
{
    if (!ide) return;
    bool return_focus = ide->focused_dock >= 0;
    clear_dock_layout(ide);
    init_dock_layout(ide);
    ide->zoomed = false;
    ide->settings.left_dock_open = true;
    ide->settings.right_dock_open = false;
    ide->settings.bottom_dock_open = false;
    for (int d = 0; d < WSAP_DOCK_COUNT; ++d)
        *dock_size(ide, d) = dock_specs[d].initial;
    apply_dock_layout(ide, true, false);
    if (return_focus) wsap_ide_focus_active_content(ide);
    wsap_ide_service_floats(ide);
    wsap_ide_mark_session_dirty(ide);
}

static int session_int(yyjson_val *value, int min, int max, int fallback)
{
    if (!yyjson_is_int(value)) return fallback;
    if (yyjson_is_uint(value) && yyjson_get_uint(value) > INT32_MAX) return fallback;
    int64_t n = yyjson_get_sint(value);
    return n >= min && n <= max ? (int)n : fallback;
}

static void restore_dock_panels(wsap_ide *ide, int slot, yyjson_val *panels,
                                yyjson_val *active, bool seen[WSAP_PANEL_COUNT])
{
    if (!yyjson_is_arr(panels)) return;
    int selected = session_int(active, 0, WSAP_PANEL_COUNT - 1, -1);
    size_t idx, max;
    yyjson_val *item;
    yyjson_arr_foreach(panels, idx, max, item) {
        int id = session_int(item, 0, WSAP_PANEL_COUNT - 1, -1);
        if (id < 0 || seen[id]) continue;
        seen[id] = true;
        if (!ide->dock_panel_count[slot] || selected == id)
            ide->dock_active_panel[slot] = (wsap_dock_panel_id)id;
        ide->dock_panels[slot][ide->dock_panel_count[slot]++] = (wsap_dock_panel_id)id;
    }
}

static void restore_dock_layout(wsap_ide *ide, yyjson_val *docks)
{
    yyjson_val *panels = yyjson_obj_get(docks, "panels");
    yyjson_val *active = yyjson_obj_get(docks, "active_panel");
    /* Sessions written before top docking have just left, right and bottom. */
    if (!yyjson_is_arr(panels) || yyjson_arr_size(panels) < 3u) return;
    bool seen[WSAP_PANEL_COUNT] = {0};
    clear_dock_layout(ide);
    for (int d = 0; d < WSAP_DOCK_COUNT; ++d)
        restore_dock_panels(ide, d, yyjson_arr_get(panels, d), yyjson_arr_get(active, d), seen);

    /* Persist group membership rather than runtime window IDs. Ignore empty
     * groups and duplicates, so every tool has exactly one live parent. */
    yyjson_val *floats = yyjson_obj_get(docks, "floating");
    size_t count = 0u;
    if (yyjson_is_arr(floats)) {
        size_t idx, max;
        yyjson_val *group;
        yyjson_arr_foreach(floats, idx, max, group) {
            if (count == WSAP_PANEL_COUNT) break;
            if (!yyjson_is_obj(group)) continue;
            int slot = WSAP_DOCK_COUNT + (int)count;
            restore_dock_panels(ide, slot, yyjson_obj_get(group, "panels"),
                                yyjson_obj_get(group, "active_panel"), seen);
            if (!ide->dock_panel_count[slot]) continue;
            wsap_floating_dock *f = &ide->floating[count++];
            f->home = session_int(yyjson_obj_get(group, "home"), 0, WSAP_DOCK_COUNT - 1, WSAP_DOCK_LEFT);
            f->home_index = (size_t)session_int(yyjson_obj_get(group, "home_index"), 0, WSAP_PANEL_COUNT, 0);
            f->size.x = session_int(yyjson_obj_get(group, "width"), 252, 16384, 480);
            f->size.y = session_int(yyjson_obj_get(group, "height"), 160, 16384, 360);
            /* Displays to the left or above the primary screen have negative coordinates. */
            f->position.x = session_int(yyjson_obj_get(group, "x"), -1048576, 1048576, INT32_MIN);
            f->position.y = session_int(yyjson_obj_get(group, "y"), -1048576, 1048576, INT32_MIN);
            f->has_position = f->position.x != INT32_MIN && f->position.y != INT32_MIN;
            if (!f->has_position) f->position = (wui_tk_vec2i){0};
        }
    }
    /* Fill in tools added after the session was written, or missing in a
     * partially saved layout. */
    for (int id = 0; id < WSAP_PANEL_COUNT; ++id) {
        if (seen[id]) continue;
        int d = default_dock[id];
        if (!ide->dock_panel_count[d]) ide->dock_active_panel[d] = (wsap_dock_panel_id)id;
        ide->dock_panels[d][ide->dock_panel_count[d]++] = (wsap_dock_panel_id)id;
    }
    if (!yyjson_is_int(yyjson_arr_get(active, WSAP_DOCK_LEFT)))
        select_configured_left_panel(ide);
    for (int d = WSAP_DOCK_COUNT; d < WSAP_DOCK_CAP; ++d)
        wsap_ide_restore_float(ide, d);
}

static bool restore_layout(wsap_ide *ide)
{
    char *path = wsap_settings_session_path();
    if (!path) return false;
    size_t len = 0u;
    char *raw = editor_file_read_limited(path, 64u * 1024u * 1024u, &len, NULL);
    free(path);
    if (!raw) return false;
    yyjson_doc *doc = yyjson_read(raw, len, YYJSON_READ_ALLOW_COMMENTS | YYJSON_READ_ALLOW_TRAILING_COMMAS);
    free(raw);
    if (!doc) return false;
    yyjson_val *root = yyjson_doc_get_root(doc);
    if (!yyjson_is_obj(root)) {
        yyjson_doc_free(doc);
        return false;
    }

    bool prev_save_disabled = ide->session_save_disabled;
    ide->session_save_disabled = true;

    const yyjson_val *baseline = yyjson_obj_get(root, "settings");
    if (!yyjson_is_obj(baseline) || ide->settings_file.invalid) baseline = NULL;
    const yyjson_val *settings = yyjson_doc_get_root(ide->settings.source);
    bool has_recent = yyjson_is_arr(yyjson_obj_get(root, "recent_projects"));
    if (has_recent && (!baseline || !wsap_config_key_changed(baseline, settings, "recent_projects")))
        wsap_settings_load_recent_projects(&ide->settings, root);

    yyjson_val *roots = yyjson_obj_get(root, "roots");
    if (roots && yyjson_is_arr(roots)) {
        size_t idx = 0u, max = 0u;
        yyjson_val *rv = NULL;
        yyjson_arr_foreach(roots, idx, max, rv) {
            if (yyjson_is_str(rv) && is_dir_path(yyjson_get_str(rv))) {
                open_folder(ide, yyjson_get_str(rv), !has_recent);
            }
        }
    }

    yyjson_val *docks = yyjson_obj_get(root, "docks");
    if (docks && yyjson_is_obj(docks)) {
        for (int d = 0; d < WSAP_DOCK_COUNT; ++d) {
            yyjson_val *open = yyjson_obj_get(docks, dock_specs[d].open_key);
            if (yyjson_is_bool(open) && (!baseline || !dock_specs[d].open_setting ||
                !wsap_config_key_changed(baseline, settings, dock_specs[d].open_setting)))
                *dock_open_flag(ide, d) = yyjson_get_bool(open);
            yyjson_val *size = yyjson_obj_get(docks, dock_specs[d].size_key);
            if (yyjson_is_num(size) && (!baseline || !dock_specs[d].size_setting ||
                !wsap_config_key_changed(baseline, settings, dock_specs[d].size_setting))) {
                double value = yyjson_get_num(size);
                if (value >= dock_specs[d].minimum && value <= dock_specs[d].maximum)
                    *dock_size(ide, d) = (float)value;
            }
        }
        restore_dock_layout(ide, docks);
        bool select_panel = baseline && wsap_config_key_changed(baseline, settings, "left_dock_panel");
        apply_dock_layout(ide, true, select_panel);
    }

    size_t restored_tabs = 0u;
    yyjson_val *pt = yyjson_obj_get(root, "pane_tree");
    if (pt && yyjson_is_obj(pt)) {
        wsap_pane *saved_active_pane = NULL;
        wsap_pane_node *old_root = ide->pane_root;
        wsap_pane_node *new_root = restore_pane_node(ide, pt, NULL, &saved_active_pane, &restored_tabs);
        if (new_root && restored_tabs) {
            if (wsap_dnd_is_tracking(ide->dnd)) cancel_drag(ide, ide->dnd->last_tick_ms);
            lsp_pool_stop_all(ide);
            if (ide->panes_host) detach_pane_widgets(old_root);
            ide->ctx_term_view = NULL;
            ide->tab_ctx_id = 0;
            /* Clear cached tab/pane pointers that refer into old_root before freeing it. */
            ide->hover_req_ev = NULL;
            ide->dap_hover_ev = NULL;
            ide->dap_hover_pending = false;
            fmt_save_clear_pending(ide);
            ide->save_all_active = false;
            if (close_in_progress(ide)) wsap_modals_close(ide);
            wsap_ide_cancel_save_as(ide);
            cancel_pending_close(ide);
            ide->overwrite_target = NULL;
            ide->pane_root = new_root;
            ide->active_pane = saved_active_pane ? saved_active_pane : wsap_pane_first_leaf(new_root)->pane;
            pane_node_destroy(old_root);
        } else {
            pane_node_destroy(new_root);
        }
    }

    yyjson_doc_free(doc);
    if (restored_tabs) {
        ide->pane_root = prune_empty_splits(ide, ide->pane_root);
        ide->preview_due_ms = 0;
        for (wsap_pane_node *n = wsap_pane_first_leaf(ide->pane_root); n; n = wsap_pane_next_leaf(n)) {
            for (size_t i = 0; i < n->pane->tab_count; ++i)
                if (is_preview(n->pane->tabs[i]->kind)) connect_previews(ide, n->pane->tabs[i]);
        }
        wsap_ide_activate_tab(ide, ide->active_pane, ide->active_pane->active_index);
        wsap_ide_refresh_diagnostics(ide);
    } else {
        wsap_ide_rebuild_panes(ide);
        wsap_ide_update_title(ide);
        wsap_ide_update_statusbar(ide);
    }
    ide->session_save_disabled = prev_save_disabled;
    ide->session_dirty = false;
    ide->session_save_due_ms = 0u;
    return restored_tabs > 0u;
}

bool wsap_ide_restore_session(wsap_ide *ide)
{
    if (!ide || ide->session_disabled || wsap_ide_has_dirty_tabs(ide)) return false;
    bool restored = restore_layout(ide);
    return wsap_recovery_restore(ide, false) || restored;
}

static uint64_t mix_sig64(uint64_t h, uint64_t v)
{
    h ^= v + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
    return h;
}

static uint64_t mix_term_view_sig(uint64_t h, const wsap_terminal_view *tv)
{
    if (!tv) return h;
    h = mix_sig64(h, (uint64_t)(uintptr_t)tv);
    h = mix_sig64(h, (uint64_t)(uint32_t)tv->widget.bounds.x |
                     ((uint64_t)(uint32_t)tv->widget.bounds.y << 32));
    h = mix_sig64(h, (uint64_t)(uint32_t)tv->widget.bounds.width |
                     ((uint64_t)(uint32_t)tv->widget.bounds.height << 32));
    h = mix_sig64(h, (uint64_t)tv->grid_slot |
                     ((uint64_t)(tv->grid_enabled ? 1u : 0u) << 32) |
                     ((uint64_t)(wui_tk_widget_is_hidden(&tv->widget) ? 2u : 0u) << 32));
    return h ? h : 1u;
}

uint64_t wsap_ide_term_layout_sig(const wsap_ide *ide)
{
    if (!ide) return 0u;
    uint64_t h = 0u;
    for (size_t i = 0u; i < ide->dock_term_count; i++) {
        const wsap_dock_terminal *dt = &ide->dock_terms[i];
        h = mix_term_view_sig(h, dt->view);
        h = mix_term_view_sig(h, dt->split_view);
    }
    for (wsap_pane_node *leaf = wsap_pane_first_leaf(ide->pane_root); leaf; leaf = wsap_pane_next_leaf(leaf)) {
        const wsap_tab *active = wsap_pane_active_tab(leaf->pane);
        if (active && active->term_view) {
            h = mix_term_view_sig(h, active->term_view);
        }
    }
    return h;
}

static bool term_view_needs_scene_inval(const wsap_terminal_view *tv,
                                        bool exit_changed)
{
    if (!tv || !tv->term) return false;
    if (exit_changed || !tv->grid_enabled || tv->grid_slot == WSAP_TERM_GRID_SLOT_NONE) {
        return true;
    }
    /* Grid-slot mode renders live cells and the focused cursor without
     * rebuilding the UI scene unless overlays or an unfocused cursor change. */
    if (tv->term->exited || tv->term->vi_mode ||
        tv->search_open || tv->search_closing || tv->search_match_count > 0u ||
        tv->hover_link_valid || !wsap_caret_active(&tv->caret, &tv->widget)) {
        return true;
    }
    return false;
}

bool wsap_ide_poll_terminals(wsap_ide *ide)
{
    if (!ide) return false;
    bool visible_changed = false;
    bool dock_exit_changed = false;
    int term_dock = wsap_ide_dock_of_panel(ide, WSAP_PANEL_TERMINAL);
    bool dock_visible = term_dock >= 0 && wsap_dock_is_open(ide, term_dock) &&
                        ide->dock_active_panel[term_dock] == WSAP_PANEL_TERMINAL;
    for (size_t i = 0u; i < ide->dock_term_count; i++) {
        wsap_dock_terminal *dt = &ide->dock_terms[i];
        bool is_vis = dock_visible && i == ide->dock_term_active;
        if (dt->term) {
            bool was_exited = dt->term->exited;
            if (wsap_term_poll_events(dt->term)) {
                bool exit_changed = !was_exited && dt->term->exited;
                if (dt->view && term_view_needs_scene_inval(dt->view, exit_changed)) {
                    wui_tk_widget_invalidate_flags(&dt->view->widget,
                                                   WUI_TK_WIDGET_INVALIDATE_PAINT);
                }
                if (exit_changed) {
                    dock_exit_changed = true;
                }
                if (is_vis) visible_changed = true;
            }
        }
        if (dt->split_term) {
            bool was_exited = dt->split_term->exited;
            if (wsap_term_poll_events(dt->split_term)) {
                bool exit_changed = !was_exited && dt->split_term->exited;
                if (dt->split_view && term_view_needs_scene_inval(dt->split_view, exit_changed)) {
                    wui_tk_widget_invalidate_flags(&dt->split_view->widget,
                                                   WUI_TK_WIDGET_INVALIDATE_PAINT);
                }
                if (exit_changed) {
                    dock_exit_changed = true;
                }
                if (is_vis) visible_changed = true;
            }
        }
    }
    if (dock_exit_changed && dock_visible) {
        wsap_panels_rebuild_slot(ide, term_dock);
        visible_changed = true;
    }
    if (visible_changed && wsap_is_float(term_dock)) {
        wui_tk_yasl_window_redraw(ide->floating[term_dock - WSAP_DOCK_COUNT].window);
    }
    for (wsap_pane_node *leaf = wsap_pane_first_leaf(ide->pane_root); leaf; leaf = wsap_pane_next_leaf(leaf)) {
        wsap_tab *active = wsap_pane_active_tab(leaf->pane);
        for (size_t ti = 0u; ti < leaf->pane->tab_count; ti++) {
            wsap_tab *t = leaf->pane->tabs[ti];
            if (t->term) {
                bool was_exited = t->term->exited;
                if (wsap_term_poll_events(t->term)) {
                    bool exit_changed = !was_exited && t->term->exited;
                    if (t->term_view && term_view_needs_scene_inval(t->term_view, exit_changed)) {
                        wui_tk_widget_invalidate_flags(&t->term_view->widget,
                                                       WUI_TK_WIDGET_INVALIDATE_PAINT);
                    }
                    if (t == active) visible_changed = true;
                }
            }
        }
    }
    return visible_changed;
}

/* Drops a server that ended by itself and keeps the reason. */
static void lsp_client_ended(wsap_ide *ide, wsap_lsp_pool_slot *slot, bool aux)
{
    const char *name = aux ? slot->aux_name : slot->name;
    char reason[512];
    wsap_lsp_describe_exit(aux ? slot->aux : slot->primary, reason, sizeof(reason));
    if (name) set_lsp_failure(ide, name, reason);
    disconnect_lsp_client(ide, slot, aux);
}

static bool session_save_pending(const wsap_ide *ide)
{
    return !ide->headless && !ide->session_disabled && !ide->session_save_disabled &&
           ide->session_dirty;
}

static bool autosave_enabled(const wsap_ide *ide)
{
    /* A pending close can include tabs already approved for discard. */
    return ide->settings.autosave_ms && !ide->fmt_save_pending &&
           !ide->quit_requested && !close_in_progress(ide);
}

bool wsap_ide_poll_io(wsap_ide *ide)
{
    if (!ide) return false;
    bool changed = wsap_ide_poll_terminals(ide), server_ended = false;
    if (ide->recording_export && wsap_recording_poll(ide)) changed = true;
    if (wsap_ide_poll_blame(ide)) changed = true;
    if (wsap_history_poll(ide)) changed = true;
    if (ide->tests && ide->tests->io && wsap_python_poll_tests(ide)) changed = true;
    if (ide->console_count && wsap_python_poll_consoles(ide)) changed = true;
    ide->collecting_diagnostics = true;
    if (ide->call_preview && wsap_call_preview_poll(ide, wsap_clock_ns() / 1000000u))
        changed = true;
    for (size_t i = 0; i < 2 * WSAP_LSP_POOL_MAX; ++i) {
        wsap_lsp_pool_slot *slot = &ide->lsp_pool[i / 2];
        bool aux = i % 2;
        wsap_lsp_client *client = aux ? slot->aux : slot->primary;
        if (!client) continue;
        int count = wsap_lsp_poll(client);
        if (count > 0 && !changed) {
            /* LSP callbacks invalidate the widgets they change. An empty
             * completion or a stale reply can leave the surface untouched. */
            wui_tk_surface *surface = wui_tk_widget_surface(ide->ui_root);
            changed = !surface || wui_tk_surface_frame_pending(surface);
        }
        if (count >= 0) continue;
        lsp_client_ended(ide, slot, aux);
        changed = true;
        server_ended = true;
        if (!slot->primary && !slot->aux) lsp_pool_stop_slot(ide, i / 2);
        else if (i / 2 == ide->lsp_pool_active) schedule_lsp_doc_features(ide, wsap_ide_active_tab(ide), 0);
    }
    if (server_ended) lsp_status_changed(ide);
    if (wsap_debug_poll_launch(ide)) changed = true;
    if (wsap_dap_poll_fd(ide->dap) >= 0) {
        if (wsap_dap_poll(ide->dap) != 0) changed = true;
        if (wsap_dap_take_inspector_change(ide->dap)) {
            wsap_panels_rebuild_for(ide, WSAP_PANEL_DEBUG);
            changed = true;
        }
    }
    uint64_t now_ms = ide->window ? wui_tk_yasl_window_frame_time_ms(ide->window) : 0u;
    if (poll_watcher(ide, now_ms)) changed = true;
    if (poll_checker(ide)) changed = true;
    if (ide->workspace_check_due_ms && workspace_now_ms(ide) >= ide->workspace_check_due_ms)
        request_workspace_checks(ide);
    ide->collecting_diagnostics = false;
    if (ide->diagnostics_changed) {
        wsap_ide_refresh_diagnostics(ide);
        changed = true;
    }
    if (ide->preview_due_ms && (!now_ms || now_ms >= ide->preview_due_ms)) {
        ide->preview_due_ms = 0;
        for (wsap_pane_node *n = wsap_pane_first_leaf(ide->pane_root); n; n = wsap_pane_next_leaf(n)) {
            for (size_t i = 0; i < n->pane->tab_count; ++i) {
                wsap_tab *tab = n->pane->tabs[i];
                if (tab->preview_source_id)
                    changed |= refresh_preview(ide, tab, wsap_ide_tab_by_id(ide, tab->preview_source_id, NULL, NULL));
            }
        }
    }
    poll_lsp_doc_features(ide, now_ms ? now_ms : workspace_now_ms(ide));
    if (session_save_pending(ide) && now_ms > 0u && now_ms >= ide->session_save_due_ms) {
        if (!wsap_ide_save_session(ide)) ide->session_save_due_ms = now_ms + 5000u;
    }
    if (ide->fmt_save_pending && workspace_now_ms(ide) >= ide->fmt_save_deadline_ms) {
        finish_format_save(ide, NULL);
        changed = true;
    }
    if (autosave_enabled(ide)) {
        uint64_t save_ms = now_ms ? now_ms : workspace_now_ms(ide);
        if (ide->autosave_last_ms == 0u) {
            ide->autosave_last_ms = save_ms;
        } else if (save_ms - ide->autosave_last_ms >= (uint64_t)ide->settings.autosave_ms) {
            bool saved_any = false;
            for (wsap_pane_node *leaf = wsap_pane_first_leaf(ide->pane_root); leaf; leaf = wsap_pane_next_leaf(leaf)) {
                for (size_t ti = 0u; ti < leaf->pane->tab_count; ti++) {
                    wsap_tab *t = leaf->pane->tabs[ti];
                    if (tab_is_dirty(t) && !t->recovered && !t->disk_conflict && t->editor && !t->editor->read_only &&
                        editor_document_path(t->editor->doc)) {
                        if (save_tab_write_now(ide, t, false)) {
                            saved_any = true;
                        }
                    }
                }
            }
            ide->autosave_last_ms = save_ms;
            if (saved_any) changed = true;
        }
    }
    if (ide->icon_install_job) {
        bool done = false;
        bool ok = false;
        char msg[256] = { 0 };
        char theme_json[1024] = { 0 };
        if (wsap_icon_pack_install_poll(ide->icon_install_job, &done, &ok,
                                        msg, sizeof(msg),
                                        theme_json, sizeof(theme_json)) && done) {
            wsap_icon_pack_install_destroy(ide->icon_install_job);
            ide->icon_install_job = NULL;
            if (ok && theme_json[0]) {
                wsap_ide_set_icon_pack(ide, theme_json);
            } else {
                wsap_ide_show_toast(ide, msg[0] ? msg : "Icon pack install failed", NULL);
            }
            if (ide->modal_kind == WSAP_MODAL_ICON_PACKS) {
                wsap_modals_open(ide, WSAP_MODAL_ICON_PACKS);
            }
            changed = true;
        }
    }
    if (wsap_modals_poll_async(ide)) changed = true;
    return changed;
}

size_t wsap_ide_poll_fds(const wsap_ide *ide, int fds[WSAP_IDE_POLL_FD_MAX])
{
    int all[WSAP_IDE_POLL_FD_MAX];
    size_t n = 0u;
    for (size_t i = 0u; i < WSAP_LSP_POOL_MAX; i++) {
        all[n++] = wsap_lsp_poll_fd(ide->lsp_pool[i].primary);
        all[n++] = wsap_lsp_poll_fd(ide->lsp_pool[i].aux);
        all[n++] = wsap_lsp_error_fd(ide->lsp_pool[i].primary);
        all[n++] = wsap_lsp_error_fd(ide->lsp_pool[i].aux);
    }
    all[n++] = wsap_dap_poll_fd(ide->dap);
    all[n++] = wsap_dap_error_fd(ide->dap);
    n += wsap_dap_child_fds(ide->dap, all + n);
    all[n++] = wsap_checker_fd(ide->checker);
    all[n++] = wsap_pytest_fd(ide->tests);
    for (size_t i = 0; i < ide->console_count; ++i)
        all[n++] = wsap_kernel_fd(ide->consoles[i]->kernel);
    all[n++] = wsap_watcher_fd(ide->watcher);
    size_t count = 0u;
    for (size_t i = 0u; i < n; i++) {
        if (all[i] >= 0) fds[count++] = all[i];
    }
    return count;
}

static bool lsp_needs_poll(const wsap_lsp_client *client)
{
    return client && (!wsap_lsp_is_alive(client) || wsap_lsp_has_queued_output(client));
}

uint32_t wsap_ide_poll_delay_ms(const wsap_ide *ide, uint64_t now_ms)
{
    for (size_t i = 0; i < ide->console_count; ++i)
        if (wsap_kernel_needs_poll(ide->consoles[i]->kernel)) return WSAP_IDE_POLL_MS;
    if (now_ms == 0u || (ide->checker && wsap_checker_fd(ide->checker) < 0) ||
        (ide->tests && (ide->tests_dirty || wsap_pytest_needs_poll(ide->tests))) ||
        ide->icon_install_job || ide->recording_export || ide->watch_more || ide->blame_job ||
        ide->call_preview || wsap_history_pending(ide) || wsap_modals_theme_pending(ide) ||
        (ide->modal_kind == WSAP_MODAL_PROJECT_SYMBOLS && ide->sym_index) ||
        wsap_dap_needs_poll(ide->dap) || wsap_debug_needs_poll(ide)) {
        return WSAP_IDE_POLL_MS;
    }
    for (size_t i = 0u; i < WSAP_LSP_POOL_MAX; i++) {
        if (lsp_needs_poll(ide->lsp_pool[i].primary) || lsp_needs_poll(ide->lsp_pool[i].aux)) {
            return WSAP_IDE_POLL_MS;
        }
    }

    uint32_t delay = 1000u;
    for (size_t i = 0u; i < ide->dock_term_count; i++) {
        uint32_t main_ms = wsap_term_poll_delay_ms(ide->dock_terms[i].term);
        uint32_t split_ms = wsap_term_poll_delay_ms(ide->dock_terms[i].split_term);
        if (main_ms < delay) delay = main_ms;
        if (split_ms < delay) delay = split_ms;
    }
    for (wsap_pane_node *leaf = wsap_pane_first_leaf(ide->pane_root); leaf; leaf = wsap_pane_next_leaf(leaf)) {
        for (size_t ti = 0u; ti < leaf->pane->tab_count; ti++) {
            if (wsap_tab_blame_pending(leaf->pane->tabs[ti])) return WSAP_IDE_POLL_MS;
            uint32_t ms = wsap_term_poll_delay_ms(leaf->pane->tabs[ti]->term);
            if (ms < delay) delay = ms;
        }
    }

    const wsap_editor_view *ev = wsap_ide_active_editor(ide);
    const struct {
        bool pending;
        uint64_t due_ms;
    } deadlines[] = {
        { ide->settings.lsp_enabled && ide->lsp_features_due_ms > 0u, ide->lsp_features_due_ms },
        { ide->watch_refresh_pending || ide->watch_refresh_git, ide->watch_refresh_due_ms },
        { ide->workspace_check_due_ms > 0, ide->workspace_check_due_ms },
        { session_save_pending(ide), ide->session_save_due_ms },
        { ide->fmt_save_pending, ide->fmt_save_deadline_ms },
        { ide->preview_due_ms != 0, ide->preview_due_ms },
        { autosave_enabled(ide), ide->autosave_last_ms + (uint64_t)ide->settings.autosave_ms },
        { ide->toast_until_ms > 0u, ide->toast_until_ms },
        { ev && ev->doc_highlight_due_valid, ev ? ev->doc_highlight_due_ms : 0u },
    };
    for (size_t i = 0u; i < sizeof(deadlines) / sizeof(deadlines[0]); i++) {
        if (!deadlines[i].pending) continue;
        /* Work that stays due after a poll is retried at the poll interval. */
        if (deadlines[i].due_ms <= now_ms) return WSAP_IDE_POLL_MS;
        uint64_t ms = deadlines[i].due_ms - now_ms;
        if (ms < delay) delay = (uint32_t)ms;
    }
    return delay;
}

typedef struct pane_tab_ctx {
    wsap_ide *ide;
    size_t p_idx;
    size_t t_idx;
} pane_tab_ctx;

static bool rect_contains_pt(wui_tk_rect2i r, wui_tk_vec2i pt)
{
    return r.width > 0 && r.height > 0 &&
           pt.x >= r.x && pt.x < r.x + r.width &&
           pt.y >= r.y && pt.y < r.y + r.height;
}

static bool path_is_same_or_descendant(const char *parent, const char *candidate)
{
    if (!parent || !parent[0] || !candidate || !candidate[0]) return false;
    size_t plen = strlen(parent);
    while (plen > 1u && parent[plen - 1u] == '/') plen--;
    if (plen == 1u && parent[0] == '/') return candidate[0] == '/';
    return strncmp(candidate, parent, plen) == 0 &&
           (candidate[plen] == '\0' || candidate[plen] == '/');
}

static bool path_is_direct_parent(const char *dir, const char *path)
{
    if (!dir || !dir[0] || !path || !path[0]) return false;
    size_t dlen = strlen(dir);
    while (dlen > 1u && dir[dlen - 1u] == '/') dlen--;
    const char *slash = strrchr(path, '/');
    if (!slash) return false;
    size_t plen = (slash == path) ? 1u : (size_t)(slash - path);
    return plen == dlen && strncmp(dir, path, dlen) == 0;
}

static bool path_join_name(const char *dir, const char *name, char *out, size_t cap)
{
    if (!dir || !dir[0] || !name || !name[0] || !out || cap == 0u) return false;
    size_t dlen = strlen(dir);
    while (dlen > 1u && dir[dlen - 1u] == '/') dlen--;
    int n = (dlen == 1u && dir[0] == '/')
        ? snprintf(out, cap, "/%s", name)
        : snprintf(out, cap, "%.*s/%s", (int)dlen, dir, name);
    return n > 0 && (size_t)n < cap;
}

static wsap_pane *split_pane_for_zone(wsap_ide *ide, wsap_pane *target_pane,
                                      wsap_dnd_target_kind zone)
{
    if (!ide || !target_pane) return NULL;
    wsap_split_dir dir = WSAP_SPLIT_NONE;
    bool insert_before = false;
    switch (zone) {
    case WSAP_DND_TARGET_PANE_LEFT:   dir = WSAP_SPLIT_HORIZONTAL; insert_before = true;  break;
    case WSAP_DND_TARGET_PANE_RIGHT:  dir = WSAP_SPLIT_HORIZONTAL; insert_before = false; break;
    case WSAP_DND_TARGET_PANE_TOP:    dir = WSAP_SPLIT_VERTICAL;   insert_before = true;  break;
    case WSAP_DND_TARGET_PANE_BOTTOM: dir = WSAP_SPLIT_VERTICAL;   insert_before = false; break;
    default: return NULL;
    }
    return split_leaf(ide, target_pane, dir, insert_before);
}

/* Overlay geometry belongs to the main surface. Detached groups can use
 * a different pixel scale, so translate the endpoints independently. */
static wui_tk_rect2i drag_bounds(const wsap_ide *ide, wui_tk_widget *source)
{
    wui_tk_rect2i bounds = wui_tk_widget_bounds(source);
    wui_tk_vec2i a = wsap_dock_main_point(ide, source, (wui_tk_vec2i){bounds.x, bounds.y});
    wui_tk_vec2i b = wsap_dock_main_point(ide, source, (wui_tk_vec2i){
        bounds.x + bounds.width, bounds.y + bounds.height});
    return (wui_tk_rect2i){a.x, a.y, b.x - a.x, b.y - a.y};
}

static void bar_drop_target(const wsap_ide *ide, wui_tk_widget *bar, size_t item_count,
                            wui_tk_vec2i pos, int pad_x, wsap_dnd_target *target)
{
    wui_tk_rect2i bb = wui_tk_widget_bounds(bar);
    float scale = wui_tk_widget_scale(bar);
    int32_t line_x = bb.x + wui_tk_snap_px(scale, (float)pad_x);
    size_t index = 0;
    for (wui_tk_widget *ch = bar->first_child; ch && index < item_count; ch = ch->next_sibling) {
        wui_tk_rect2i cb = wui_tk_widget_bounds(ch);
        if (pos.x < cb.x + cb.width / 2) {
            line_x = index ? cb.x - 1 : cb.x;
            break;
        }
        ++index;
        line_x = cb.x + cb.width + 1;
    }
    line_x = wui_tk_max_i32(bb.x, wui_tk_min_i32(line_x, bb.x + bb.width - 1));
    int inset = wui_tk_snap_px(scale, 4);
    if (2 * inset >= bb.height) inset = 0;
    wui_tk_vec2i start = wsap_dock_main_point(ide, bar, (wui_tk_vec2i){line_x, bb.y + inset});
    wui_tk_vec2i end = wsap_dock_main_point(ide, bar, (wui_tk_vec2i){line_x, bb.y + bb.height - inset});
    target->preview_rect = drag_bounds(ide, bar);
    target->insert_idx = index;
    target->line_x = start.x;
    target->line_y = start.y;
    target->line_h = end.y - start.y;
}

static bool is_split_zone(wsap_dnd_target_kind kind)
{
    return kind == WSAP_DND_TARGET_PANE_LEFT ||
           kind == WSAP_DND_TARGET_PANE_RIGHT ||
           kind == WSAP_DND_TARGET_PANE_TOP ||
           kind == WSAP_DND_TARGET_PANE_BOTTOM;
}

static wui_tk_rect2i dock_drop_bounds(wsap_ide *ide, int dst, int closing)
{
    float sizes[WSAP_DOCK_COUNT] = {0};
    for (int d = 0; d < WSAP_DOCK_COUNT; ++d) {
        if (d == dst || (d != closing && wsap_dock_is_open(ide, d)))
            sizes[d] = *dock_size(ide, d);
    }
    wui_tk_rect2f rects[WSAP_DOCK_COUNT];
    wui_tk_rect2f center = fit_dock_pair(wui_tk_custom_bounds(ide->body), false,
        sizes[WSAP_DOCK_LEFT], sizes[WSAP_DOCK_RIGHT], &rects[WSAP_DOCK_LEFT], &rects[WSAP_DOCK_RIGHT]);
    fit_dock_pair(center, true, sizes[WSAP_DOCK_TOP], sizes[WSAP_DOCK_BOTTOM],
                  &rects[WSAP_DOCK_TOP], &rects[WSAP_DOCK_BOTTOM]);
    wui_tk_rect2i local = wui_tk_rect_to_px(wui_tk_widget_scale(ide->body), rects[dst]);
    return wui_tk_widget_rect_to_surface(ide->body, local);
}

static bool ide_dnd_hit_test(void *ud, wui_tk_vec2i pos,
                             const wsap_dnd_payload *payload,
                             wsap_dnd_target *out_target)
{
    wsap_ide *ide = ud;
    if (!ide || !payload || !out_target || ide->modal_kind != WSAP_MODAL_NONE) {
        return false;
    }
    memset(out_target, 0, sizeof(*out_target));
    float dpr = wui_tk_widget_scale(ide->ui_root);

    if (payload->kind == WSAP_DND_DOCK_PANEL) {
        out_target->kind = WSAP_DND_TARGET_FLOAT;
        if (payload->suppress_snap || ide->zoomed || !ide->body) return true;
        wui_tk_rect2i br = wui_tk_widget_bounds(ide->body);
        wui_tk_rect2i cr = wui_tk_widget_bounds(ide->center_area);
        int edge = wui_tk_px(dpr, 36);
        int dst = -1;
        for (int d = 0; d < WSAP_DOCK_COUNT; d++) {
            if (rect_contains_pt(wsap_dnd_guide_rect(br, d, false, dpr), pos) ||
                rect_contains_pt(wsap_dnd_guide_rect(br, d, true, dpr), pos)) {
                dst = d;
                break;
            }
        }
        /* Dragging a tab over a tool window merges into its group. The
         * window being carried is transparent to its own docking targets. */
        for (int d = WSAP_DOCK_CAP - 1; d >= WSAP_DOCK_COUNT && dst < 0; --d) {
            if (!ide->dock_panel_count[d] ||
                (d == payload->src_dock && (payload->whole_group || ide->dock_panel_count[d] == 1)))
                continue;
            wui_tk_vec2i point;
            wui_tk_widget *body = wsap_dock_body_for(ide, d);
            if (!body || !wsap_dock_local_point(ide, d, pos, &point) ||
                !rect_contains_pt(wui_tk_widget_bounds(body), point)) continue;
            wui_tk_widget *hdr = body->first_child;
            if (hdr && rect_contains_pt(wui_tk_widget_bounds(hdr), point)) {
                bar_drop_target(ide, hdr, ide->dock_panel_count[d], point, 6, out_target);
            } else if (d != payload->src_dock) {
                out_target->insert_idx = ide->dock_panel_count[d];
            } else continue;
            out_target->kind = WSAP_DND_TARGET_DOCK_HEADER;
            out_target->dst_dock = d;
            return true;
        }
        if (dst < 0 && rect_contains_pt(br, pos)) {
            for (int d = 0; d < WSAP_DOCK_COUNT; d++) {
                wui_tk_widget *dw = dock_widget_for(ide, d);
                if (!dw || !wsap_dock_is_open(ide, d) ||
                    !rect_contains_pt(wui_tk_widget_bounds(dw), pos)) continue;
                wui_tk_widget *body = wsap_dock_body_for(ide, d);
                wui_tk_widget *hdr = body ? body->first_child : NULL;
                if (hdr && rect_contains_pt(wui_tk_widget_bounds(hdr), pos)) {
                    out_target->kind = WSAP_DND_TARGET_DOCK_HEADER;
                    out_target->dst_dock = d;
                    bar_drop_target(ide, hdr, ide->dock_panel_count[d], pos, 6, out_target);
                    return true;
                }
                if (d != payload->src_dock) dst = d;
                break;
            }
            if (dst < 0 && pos.x < br.x + edge) dst = WSAP_DOCK_LEFT;
            if (dst < 0 && pos.x >= br.x + br.width - edge) dst = WSAP_DOCK_RIGHT;
            if (dst < 0 && rect_contains_pt(cr, pos)) {
                if (pos.y < cr.y + edge) dst = WSAP_DOCK_TOP;
                else if (pos.y >= cr.y + cr.height - edge) dst = WSAP_DOCK_BOTTOM;
            }
        }
        if (dst < 0) return true;
        out_target->kind = WSAP_DND_TARGET_DOCK_HEADER;
        out_target->dst_dock = dst;
        out_target->insert_idx = ide->dock_panel_count[dst];
        int src = payload->src_dock;
        bool empty = src >= 0 && src < WSAP_DOCK_COUNT &&
                     (payload->whole_group || ide->dock_panel_count[src] == 1);
        out_target->preview_rect = dock_drop_bounds(ide, dst, empty ? src : -1);
        return true;
    }

    /* Project tree directory drop targets follow WSAP_PANEL_FILES across docks. */
    int files_dock = wsap_ide_dock_of_panel(ide, WSAP_PANEL_FILES);
    int term_dock = wsap_ide_dock_of_panel(ide, WSAP_PANEL_TERMINAL);
    wui_tk_vec2i file_pos;
    if (files_dock >= 0 && wsap_dock_is_open(ide, files_dock) &&
        ide->dock_active_panel[files_dock] == WSAP_PANEL_FILES &&
        wsap_dock_local_point(ide, files_dock, pos, &file_pos) &&
        (payload->kind == WSAP_DND_FILE || payload->kind == WSAP_DND_DIR) &&
        payload->path[0] && ide->dock_left_list && ide->project &&
        rect_contains_pt(wui_tk_widget_bounds(ide->dock_left_list), file_pos)) {
        if (strcmp(ide->dnd_src_path_cache, payload->path) != 0) {
            snprintf(ide->dnd_src_path_cache, sizeof(ide->dnd_src_path_cache), "%s", payload->path);
            if (!realpath(payload->path, ide->dnd_src_real_cache)) {
                snprintf(ide->dnd_src_real_cache, sizeof(ide->dnd_src_real_cache), "%s", payload->path);
            }
        }
        const char *src_cmp = ide->dnd_src_real_cache;
        for (wui_tk_widget *ch = ide->dock_left_list->first_child; ch; ch = ch->next_sibling) {
            wui_tk_rect2i rb = wui_tk_rect2i_intersect(
                wui_tk_widget_bounds(ch), wui_tk_widget_bounds(ide->dock_left_list));
            if (!rect_contains_pt(rb, file_pos)) continue;
            size_t index = wsap_panels_project_row_index(ch);
            const wsap_project_entry *e = wsap_project_entry_get(ide->project, index);
            if (!e || !e->is_dir || !e->path || !e->path[0]) return false;
            if (strcmp(ide->dnd_dst_path_cache, e->path) != 0) {
                snprintf(ide->dnd_dst_path_cache, sizeof(ide->dnd_dst_path_cache), "%s", e->path);
                if (!realpath(e->path, ide->dnd_dst_real_cache)) {
                    snprintf(ide->dnd_dst_real_cache, sizeof(ide->dnd_dst_real_cache), "%s", e->path);
                }
            }
            const char *dst_cmp = ide->dnd_dst_real_cache;
            if (payload->kind == WSAP_DND_DIR && path_is_same_or_descendant(src_cmp, dst_cmp)) {
                return false;
            }
            if (path_is_direct_parent(dst_cmp, src_cmp)) {
                return false;
            }
            out_target->kind = WSAP_DND_TARGET_TREE_DIR;
            snprintf(out_target->target_path, sizeof(out_target->target_path), "%s", e->path);
            rb = drag_bounds(ide, ch);
            out_target->row_rect = rb;
            out_target->preview_rect = rb;
            return true;
        }
    }

    bool tab_is_terminal = false;
    if (payload->kind == WSAP_DND_TAB) {
        wsap_pane *sp = wsap_ide_pane_at(ide, payload->src_pane_idx);
        if (sp && payload->src_tab_idx < sp->tab_count && sp->tabs[payload->src_tab_idx]) {
            tab_is_terminal = (sp->tabs[payload->src_tab_idx]->kind == WSAP_ITEM_TERMINAL &&
                               sp->tabs[payload->src_tab_idx]->term != NULL &&
                               sp->tabs[payload->src_tab_idx]->term_view != NULL);
        }
    }

    /* Terminal dock drop targets follow WSAP_PANEL_TERMINAL across docks. */
    if (term_dock >= 0 && wsap_dock_is_open(ide, term_dock)) {
        wui_tk_widget *tw = dock_widget_for(ide, term_dock);
        wui_tk_widget *tb = wsap_dock_body_for(ide, term_dock);
        wui_tk_vec2i term_pos;
        if (tw && !wui_tk_widget_is_hidden(tw) &&
            wsap_dock_local_point(ide, term_dock, pos, &term_pos) &&
            rect_contains_pt(wui_tk_widget_bounds(tw), term_pos) &&
            (payload->kind == WSAP_DND_DOCK_TERM || tab_is_terminal)) {
            wui_tk_widget *strip = wsap_panels_terminal_strip(ide);
            if (strip && rect_contains_pt(wui_tk_widget_bounds(strip), term_pos)) {
                out_target->kind = WSAP_DND_TARGET_BOTTOM_TERM_BAR;
                bar_drop_target(ide, strip, ide->dock_term_count, term_pos, 6, out_target);
                return true;
            }
            if (tab_is_terminal) {
                out_target->kind = WSAP_DND_TARGET_BOTTOM_TERM_DOCK;
                out_target->insert_idx = ide->dock_term_count;
                out_target->preview_rect = drag_bounds(ide, tb ? tb : tw);
                return true;
            }
            return false;
        }
    }

    /* Ignore drops falling over non-matching open dock panels so editor panes do not steal them. */
    for (int d = 0; d < WSAP_DOCK_COUNT; d++) {
        wui_tk_widget *dw = dock_widget_for(ide, d);
        if (dw && wsap_dock_is_open(ide, d) && !wui_tk_widget_is_hidden(dw) &&
            rect_contains_pt(wui_tk_widget_bounds(dw), pos)) {
            return false;
        }
    }

    /* A collapsed Terminal accepts drops at its current edge. */
    if (tab_is_terminal && term_dock >= 0 && term_dock < WSAP_DOCK_COUNT &&
        !wsap_dock_is_open(ide, term_dock) && !ide->zoomed && ide->body) {
        bool vertical = dock_is_vertical(term_dock);
        wui_tk_rect2i area = wui_tk_widget_bounds(vertical ? ide->center_area : ide->body);
        int span = vertical ? area.height : area.width;
        int zone = wui_tk_min_i32(wui_tk_px(dpr, 48), span / 2);
        int offset = vertical ? pos.y - area.y : pos.x - area.x;
        bool first = term_dock == WSAP_DOCK_TOP || term_dock == WSAP_DOCK_LEFT;
        if (rect_contains_pt(area, pos) && (first ? offset < zone : offset >= span - zone)) {
            out_target->kind = WSAP_DND_TARGET_BOTTOM_TERM_DOCK;
            out_target->insert_idx = ide->dock_term_count;
            out_target->preview_rect = dock_drop_bounds(ide, term_dock, -1);
            return true;
        }
    }

    /* Editor pane tab bars and center/edge split zones. */
    size_t pi = 0;
    for (wsap_pane_node *leaf = wsap_pane_first_leaf(ide->pane_root); leaf;
         leaf = wsap_pane_next_leaf(leaf), ++pi) {
        wsap_pane *p = leaf->pane;
        if (!p->root) continue;
        wui_tk_rect2i pr = wui_tk_widget_bounds(p->root);
        if (!rect_contains_pt(pr, pos)) continue;

        if (p->tabbar && rect_contains_pt(wui_tk_widget_bounds(p->tabbar), pos)) {
            if (payload->kind == WSAP_DND_DIR) return false;
            out_target->kind = WSAP_DND_TARGET_TAB_BAR;
            out_target->pane_idx = pi;
            bar_drop_target(ide, p->tabbar, p->tab_count, pos, 4, out_target);
            return true;
        }

        wui_tk_rect2i body = pr;
        if (p->tabbar) {
            wui_tk_rect2i tb = wui_tk_widget_bounds(p->tabbar);
            int32_t top = tb.y + tb.height;
            if (top > body.y && top < body.y + body.height) {
                body.height = (body.y + body.height) - top;
                body.y = top;
            }
        }
        if (!p->tab_count || payload->kind == WSAP_DND_DIR) {
            out_target->kind = WSAP_DND_TARGET_PANE_CENTER;
            out_target->pane_idx = pi;
            out_target->preview_rect = body;
            return true;
        }
        if (payload->kind == WSAP_DND_TAB && payload->src_pane_idx == pi && p->tab_count <= 1u) {
            return false;
        }
        wui_tk_rect2i preview = { 0 };
        wsap_dnd_target_kind zone = wsap_dnd_compute_pane_zone(body, pos, &preview);
        if (zone == WSAP_DND_TARGET_NONE) return false;
        out_target->kind = zone;
        out_target->pane_idx = pi;
        out_target->preview_rect = preview;
        return true;
    }
    return false;
}

static bool move_owned_path(char **path, const char *src, const char *dst, bool directory)
{
    char *next = wsap_project_moved_path(*path, src, dst, directory);
    if (!next) return false;
    free(*path);
    *path = next;
    return true;
}

static void move_project_roots(wsap_ide *ide, const char *src, const char *dst)
{
    lsp_pool_stop_all(ide);
    if (ide->watcher) {
        wsap_watcher_clear(ide->watcher);
        for (size_t i = 0; i < wsap_project_root_count(ide->project); ++i)
            wsap_watcher_add_root(ide->watcher, wsap_project_root_path(ide->project, i));
    }
    if (ide->git) {
        char *root = wsap_project_moved_path(wsap_git_workdir(ide->git), src, dst, true);
        if (root) {
            switch_git_repository(ide, root, true);
            free(root);
        }
    }
    for (size_t i = 0; i < ide->settings.recent_project_count; ++i)
        move_owned_path(&ide->settings.recent_projects[i], src, dst, true);
    sync_sym_index_roots(ide);
    wsap_ide_reload_project_configs(ide);
    wsap_panels_rebuild_for(ide, WSAP_PANEL_ROOTS);
}

static void project_path_moved(void *user, const char *src, const char *dst,
                               bool directory, bool roots_changed)
{
    wsap_ide *ide = user;
    bool reports = wsap_problems_recheck(&ide->problems, src);
    if (roots_changed) move_project_roots(ide, src, dst);
    for (wsap_pane_node *n = wsap_pane_first_leaf(ide->pane_root); n; n = wsap_pane_next_leaf(n)) {
        for (size_t i = 0; i < n->pane->tab_count; i++) {
            wsap_tab *tab = n->pane->tabs[i];
            bool draft_moved = move_owned_path(&tab->untitled_root, src, dst, directory);
            char *path = wsap_project_moved_path(tab->path, src, dst, directory);
            if (!draft_moved && !path) continue;

            /* A prompt or a formatter response refers to the previous file. */
            if (ide->pending_close_tab == tab || ide->overwrite_target == tab ||
                ide->save_as_target == tab) wsap_modals_close(ide);
            cancel_format_save(ide, tab);
            tab->discard_requested = false;
            if (!path) continue;
            char *title = strdup(basename_of(path));
            if (!title || (tab->editor && !editor_document_moved(tab->editor->doc, path))) {
                free(title);
                free(path);
                wsap_ide_show_toast(ide, "Could not update the tab path. Use Save As.", NULL);
                continue;
            }
            if (tab->editor) {
                reports |= bind_editor_path(ide, tab, path, title);
            } else {
                free(tab->path);
                free(tab->title);
                tab->path = path;
                tab->title = title;
                if (tab->md_view) move_owned_path(&tab->md_view->source_path, src, dst, directory);
                if (tab->img_view) move_owned_path(&tab->img_view->source_path, src, dst, directory);
                if (tab->table_view) move_owned_path(&tab->table_view->source_path, src, dst, directory);
                if (tab->nb_view) move_owned_path(&tab->nb_view->source_path, src, dst, directory);
            }
        }
    }
    for (size_t i = 0; i < ide->nav_count; ++i)
        move_owned_path(&ide->nav_hist[i].path, src, dst, directory);
    for (size_t i = 0; i < ide->closed_count; ++i)
        move_owned_path(&ide->closed_tabs[i].path, src, dst, directory);
    wsap_modals_invalidate_file_cache(ide);
    if (ide->sym_index) wsap_symbol_index_invalidate_files(ide->sym_index);
    bool scope_moved = move_owned_path(&ide->project_search_dir, src, dst, directory);
    if (scope_moved && !ide->project_hits) wsap_panels_rebuild_for(ide, WSAP_PANEL_SEARCH);
    wsap_panels_invalidate_search(ide);
    wsap_ide_rebuild_panes(ide);
    sync_active_tab(ide);
    if (reports) wsap_ide_refresh_diagnostics(ide);
    if (!wsap_ide_reveal_path_in_tree(ide, dst, false))
        wsap_panels_rebuild_for(ide, WSAP_PANEL_FILES);
}

static void move_project_path(wsap_ide *ide, const char *src_path, const char *dest_dir)
{
    if (!ide || !ide->project || !src_path || !src_path[0] || !dest_dir || !dest_dir[0]) {
        return;
    }
    char src_real[PATH_MAX];
    char dst_real[PATH_MAX];
    const char *src_cmp = realpath(src_path, src_real) ? src_real : src_path;
    const char *dst_cmp = realpath(dest_dir, dst_real) ? dst_real : dest_dir;
    bool src_is_dir = is_dir_path(src_cmp);
    if (src_is_dir && path_is_same_or_descendant(src_cmp, dst_cmp)) {
        wsap_ide_show_toast(ide, "Cannot move a folder into itself", NULL);
        return;
    }
    const char *name = basename_of(src_path);
    char new_path[PATH_MAX];
    if (!path_join_name(dest_dir, name, new_path, sizeof(new_path))) {
        wsap_ide_show_toast(ide, "Move failed: path too long", NULL);
        return;
    }
    if (strcmp(src_cmp, new_path) == 0 || path_is_direct_parent(dst_cmp, src_cmp)) {
        return;
    }
    if (!wsap_project_rename(ide->project, src_path, new_path)) {
        wsap_ide_show_toast(ide, "Move failed", NULL);
        return;
    }
    char msg[192];
    snprintf(msg, sizeof(msg), "Moved %.180s", basename_of(new_path));
    wsap_ide_show_toast(ide, msg, NULL);
}

void wsap_ide_move_dock_terminal(wsap_ide *ide, size_t src_idx, size_t insert_idx)
{
    if (!ide || src_idx >= ide->dock_term_count || ide->dock_term_count < 2u) return;
    if (insert_idx > ide->dock_term_count) insert_idx = ide->dock_term_count;
    size_t dst_idx = insert_idx > src_idx ? insert_idx - 1u : insert_idx;
    if (dst_idx == src_idx) return;

    struct wsap_term *act_term = ide->dock_term;
    wsap_dock_terminal moved = ide->dock_terms[src_idx];
    if (dst_idx > src_idx) {
        memmove(&ide->dock_terms[src_idx], &ide->dock_terms[src_idx + 1u],
                (dst_idx - src_idx) * sizeof(*ide->dock_terms));
    } else {
        memmove(&ide->dock_terms[dst_idx + 1u], &ide->dock_terms[dst_idx],
                (src_idx - dst_idx) * sizeof(*ide->dock_terms));
    }
    ide->dock_terms[dst_idx] = moved;
    for (size_t i = 0u; i < ide->dock_term_count; i++) {
        if (ide->dock_terms[i].term == act_term || ide->dock_terms[i].split_term == act_term) {
            ide->dock_term_active = i;
            break;
        }
    }
    refresh_dock_terminals(ide);
}

static void move_dock_term_to_pane(wsap_ide *ide, size_t dt_idx, wsap_pane *dst_pane,
                                   size_t insert_idx, wsap_dnd_target_kind zone)
{
    if (!ide || !dst_pane || dt_idx >= ide->dock_term_count) return;
    wsap_dock_terminal dt = ide->dock_terms[dt_idx];
    if (!dt.term || !dt.view) return;

    /* A dock tab owns both shells. Reserve space for the whole group before
     * detaching either view so a failed move preserves both processes. */
    if ((dt.split_term != NULL) != (dt.split_view != NULL)) return;
    size_t count = dt.split_view ? 2 : 1;
    wsap_tab *tabs[2] = {0};
    for (size_t i = 0; i < count; i++) {
        tabs[i] = new_tab(ide);
        if (!tabs[i]) goto fail;
        tabs[i]->kind = WSAP_ITEM_TERMINAL;
        tabs[i]->title = strdup(dt.title[0] ? dt.title : "Terminal");
        if (!tabs[i]->title) goto fail;
    }
    if (is_split_zone(zone)) {
        dst_pane = split_pane_for_zone(ide, dst_pane, zone);
        if (!dst_pane) goto fail;
    }
    if (!pane_reserve(dst_pane, count)) {
        if (is_split_zone(zone)) wsap_ide_rebuild_panes(ide);
        goto fail;
    }
    if (zone != WSAP_DND_TARGET_TAB_BAR || insert_idx > dst_pane->tab_count)
        insert_idx = dst_pane->tab_count;
    for (size_t i = 0; i < count; i++) {
        wsap_tab *tab = tabs[i];
        tab->term = i ? dt.split_term : dt.term;
        tab->term_view = i ? dt.split_view : dt.view;
        detach_tab_widget(tab);
        tab->term_view->caret.window_inactive = &ide->window_inactive;
        wsap_terminal_view_clear_split(tab->term_view);
        pane_insert_tab(dst_pane, tab, insert_idx + i);
    }
    remove_dock_terminal(ide, dt_idx);
    wsap_ide_activate_tab(ide, dst_pane, insert_idx + (count == 2 && dt.active_side == 1));
    return;

fail:
    for (size_t i = 0; i < count; i++) tab_destroy(tabs[i]);
}

static void dock_editor_term_tab(wsap_ide *ide, wsap_pane *src_pane,
                                 size_t src_tab_idx, size_t insert_idx)
{
    if (!ide || !src_pane || src_tab_idx >= src_pane->tab_count) return;
    wsap_tab *t = src_pane->tabs[src_tab_idx];
    if (!t || t->kind != WSAP_ITEM_TERMINAL || !t->term || !t->term_view) return;

    if (!reserve_dock_terminal(ide)) return;
    if (insert_idx > ide->dock_term_count) insert_idx = ide->dock_term_count;

    detach_tab_widget(t);
    (void)pane_remove_tab_ptr(src_pane, src_tab_idx);

    if (insert_idx < ide->dock_term_count) {
        memmove(&ide->dock_terms[insert_idx + 1u], &ide->dock_terms[insert_idx],
                (ide->dock_term_count - insert_idx) * sizeof(*ide->dock_terms));
    }
    wsap_dock_terminal *slot = &ide->dock_terms[insert_idx];
    *slot = (wsap_dock_terminal){ .term = t->term, .view = t->term_view };
    snprintf(slot->title, sizeof(slot->title), "%s",
             (t->title && t->title[0]) ? t->title : "Terminal");
    t->term = NULL;
    t->term_view = NULL;
    tab_destroy(t);

    ide->dock_term_count++;
    ide->dock_term_active = insert_idx;
    sync_active_dock_term(ide);

    wsap_ide_rebuild_panes(ide);
    wsap_ide_focus_dock_panel(ide, WSAP_PANEL_TERMINAL);
    wsap_ide_update_title(ide);
    wsap_ide_update_statusbar(ide);
    wsap_ide_mark_session_dirty(ide);
}

static void open_file_in_pane(wsap_ide *ide, const char *path, wsap_pane *dst_pane,
                              size_t insert_idx, wsap_dnd_target_kind zone)
{
    if (!ide || !path || !path[0] || !dst_pane) return;
    if (is_dir_path(path)) {
        wsap_ide_open_folder(ide, path);
        return;
    }
    wsap_pane *prev_active = ide->active_pane;
    bool did_split = false;
    if (is_split_zone(zone)) {
        wsap_pane *np = split_pane_for_zone(ide, dst_pane, zone);
        if (!np) return;
        dst_pane = np;
        insert_idx = 0u;
        did_split = true;
    }
    ide->active_pane = dst_pane;
    wsap_tab *tab = wsap_ide_open_file(ide, path, 0u, 0u);
    if (!tab) {
        ide->active_pane = prev_active;
        if (did_split) wsap_ide_rebuild_panes(ide);
        return;
    }
    if (zone == WSAP_DND_TARGET_TAB_BAR && dst_pane->tab_count > 1u) {
        size_t cur = dst_pane->tab_count;
        for (size_t i = 0u; i < dst_pane->tab_count; i++) {
            if (dst_pane->tabs[i] == tab) {
                cur = i;
                break;
            }
        }
        if (cur < dst_pane->tab_count) {
            size_t want = insert_idx > cur ? insert_idx - 1u : insert_idx;
            if (want >= dst_pane->tab_count) want = dst_pane->tab_count - 1u;
            if (want != cur) {
                (void)pane_remove_tab_ptr(dst_pane, cur);
                pane_insert_tab(dst_pane, tab, want);
                wsap_ide_rebuild_panes(ide);
            }
        }
    }
}

static void ide_dnd_on_drop(void *ud,
                            const wsap_dnd_payload *payload,
                            const wsap_dnd_target *target)
{
    wsap_ide *ide = ud;
    if (!ide || !payload || !target || target->kind == WSAP_DND_TARGET_NONE) return;

    if (target->kind == WSAP_DND_TARGET_DOCK_HEADER &&
        payload->kind == WSAP_DND_DOCK_PANEL) {
        wsap_dock_transfer(ide, payload->dock_panel_id, payload->whole_group,
                           target->dst_dock, target->insert_idx);
        return;
    }
    if (target->kind == WSAP_DND_TARGET_FLOAT && payload->kind == WSAP_DND_DOCK_PANEL) {
        wsap_dock_float_at(ide, payload, ide->dnd->pointer_pos);
        return;
    }

    if (target->kind == WSAP_DND_TARGET_TREE_DIR) {
        if (payload->kind == WSAP_DND_FILE || payload->kind == WSAP_DND_DIR) {
            move_project_path(ide, payload->path, target->target_path);
        }
        return;
    }

    if (target->kind == WSAP_DND_TARGET_BOTTOM_TERM_BAR &&
        payload->kind == WSAP_DND_DOCK_TERM) {
        wsap_ide_move_dock_terminal(ide, payload->dock_term_idx, target->insert_idx);
        return;
    }

    if ((target->kind == WSAP_DND_TARGET_BOTTOM_TERM_BAR ||
         target->kind == WSAP_DND_TARGET_BOTTOM_TERM_DOCK) &&
        payload->kind == WSAP_DND_TAB) {
        size_t ins = target->kind == WSAP_DND_TARGET_BOTTOM_TERM_BAR
            ? target->insert_idx : ide->dock_term_count;
        dock_editor_term_tab(ide, wsap_ide_pane_at(ide, payload->src_pane_idx),
                             payload->src_tab_idx, ins);
        return;
    }

    wsap_pane *dst_pane = wsap_ide_pane_at(ide, target->pane_idx);
    if (!dst_pane) return;

    switch (payload->kind) {
    case WSAP_DND_DIR:
        wsap_ide_open_folder(ide, payload->path);
        break;
    case WSAP_DND_FILE:
        open_file_in_pane(ide, payload->path, dst_pane, target->insert_idx, target->kind);
        break;
    case WSAP_DND_DOCK_TERM:
        move_dock_term_to_pane(ide, payload->dock_term_idx, dst_pane,
                               target->insert_idx, target->kind);
        break;
    case WSAP_DND_TAB: {
        wsap_pane *src_pane = wsap_ide_pane_at(ide, payload->src_pane_idx);
        if (!src_pane) break;
        if (payload->src_tab_idx >= src_pane->tab_count) break;
        if (src_pane == dst_pane && src_pane->tab_count <= 1u) break;

        if (target->kind == WSAP_DND_TARGET_TAB_BAR) {
            transfer_tab(ide, src_pane, payload->src_tab_idx, dst_pane, target->insert_idx);
        } else if (target->kind == WSAP_DND_TARGET_PANE_CENTER) {
            if (src_pane != dst_pane)
                transfer_tab(ide, src_pane, payload->src_tab_idx, dst_pane, dst_pane->tab_count);
        } else if (is_split_zone(target->kind)) {
            wsap_pane *np = split_pane_for_zone(ide, dst_pane, target->kind);
            if (np && !transfer_tab(ide, src_pane, payload->src_tab_idx, np, 0))
                wsap_ide_rebuild_panes(ide);
        }
        break;
    }
    default:
        break;
    }
}

static void free_widget_context(wui_tk_widget *widget, void *ud)
{
    (void)widget;
    free(ud);
}

static bool pane_tab_event_cb(wui_tk_widget *widget, const wui_tk_ui_event *ev, void *ud)
{
    pane_tab_ctx *ctx = ud;
    if (!ctx || !ctx->ide || !ev) return false;
    wsap_ide *ide = ctx->ide;
    if (ev->kind == WUI_TK_EVENT_CAPTURE_LOST) {
        if (ide->dnd && wsap_dnd_is_tracking(ide->dnd) && !wsap_dnd_is_active(ide->dnd)) {
            wsap_dnd_cancel(ide->dnd, ev->time_ms);
        }
        return false;
    }
    if (ev->kind != WUI_TK_EVENT_POINTER) return false;
    const wui_tk_pointer_event *p = &ev->data.pointer;

    wsap_pane *pane = wsap_ide_pane_at(ide, ctx->p_idx);
    if (!pane || ctx->t_idx >= pane->tab_count) return false;

    if (p->kind == WUI_TK_POINTER_PRESS) {
        if (p->button == WUI_TK_POINTER_BUTTON_MIDDLE) {
            wsap_ide_close_tab(ide, pane, ctx->t_idx, false);
            return true;
        }
        if (p->button == WUI_TK_POINTER_BUTTON_SECONDARY) {
            wsap_panels_open_tab_context_menu(ide, ctx->p_idx, ctx->t_idx, p->pos);
            return true;
        }
        if (p->button == WUI_TK_POINTER_BUTTON_PRIMARY) {
            if (!ide->dnd) {
                wsap_ide_visit_tab(ide, pane, ctx->t_idx);
                return true;
            }
            wsap_tab *t = pane->tabs[ctx->t_idx];
            wsap_dnd_payload pl;
            memset(&pl, 0, sizeof(pl));
            pl.kind = WSAP_DND_TAB;
            snprintf(pl.label, sizeof(pl.label), "%s",
                     (t && t->title && t->title[0]) ? t->title : "Untitled");
            if (t && t->path) {
                snprintf(pl.path, sizeof(pl.path), "%s", t->path);
            }
            pl.src_pane_idx = ctx->p_idx;
            pl.src_tab_idx = ctx->t_idx;
            if (t) pl.icon_id = wsap_special_tab_icon(ide->theme, t->kind, NULL);
            pl.origin_rect = wui_tk_widget_bounds(widget);
            wsap_dnd_begin_candidate(ide->dnd, &pl, p->pos, pl.origin_rect);
            wui_tk_widget_capture_pointer(widget);
            return true;
        }
        return false;
    }

    if (p->kind == WUI_TK_POINTER_RELEASE && p->button == WUI_TK_POINTER_BUTTON_PRIMARY &&
        wui_tk_widget_is_captured(widget)) {
        bool tracking = wsap_dnd_is_tracking(ide->dnd);
        wui_tk_widget_release_pointer(widget);
        if (tracking && !wsap_dnd_pointer_release(ide->dnd, p->pos, ev->time_ms))
            wsap_ide_visit_tab(ide, pane, ctx->t_idx);
        return true;
    }
    return false;
}

typedef struct crumb_ctx {
    wsap_ide *ide;
    char *path;
} crumb_ctx;

static void crumb_ctx_free(wui_tk_widget *widget, void *ud)
{
    (void)widget;
    crumb_ctx *ctx = ud;
    if (!ctx) return;
    free(ctx->path);
    free(ctx);
}

static bool crumb_event_cb(wui_tk_widget *widget, const wui_tk_ui_event *ev, void *ud)
{
    (void)widget;
    crumb_ctx *ctx = ud;
    if (!ctx || !ctx->ide || !ctx->path || !ev || ev->kind != WUI_TK_EVENT_POINTER) {
        return false;
    }
    const wui_tk_pointer_event *p = &ev->data.pointer;
    if (p->kind == WUI_TK_POINTER_PRESS && p->button == WUI_TK_POINTER_BUTTON_PRIMARY) {
        wsap_ide_reveal_path_in_tree(ctx->ide, ctx->path, true);
        return true;
    }
    return false;
}

static void add_crumb_segment(wsap_ide *ide, wui_tk_widget *bar,
                              const char *label, const char *full_path,
                              bool is_file, bool first)
{
    if (!first) {
        add_inline_icon(ide, bar, WSAP_ICON_CHEVRON_RIGHT_SMALL,
                        wui_tk_color_scale_alpha(ide->theme->fg_muted, 0.65f),
                        12u, "ide-crumb-sep", "›");
    }
    wui_tk_widget *seg = wui_tk_row_new(bar);
    if (!seg) return;
    wui_tk_widget_set_class(seg, is_file ? "ide-crumb active" : "ide-crumb");
    if (full_path && full_path[0]) {
        wui_tk_widget_set_tooltip(seg, full_path);
        crumb_ctx *ctx = malloc(sizeof(*ctx));
        if (ctx) {
            ctx->ide = ide;
            ctx->path = strdup(full_path);
            wui_tk_widget_set_event_handler(seg, crumb_event_cb, ctx);
            wui_tk_widget_set_destroy_observer(seg, crumb_ctx_free, ctx);
        }
    }
    if (is_file) {
        wsap_icon_add_file(ide->icon_cache, ide->theme, seg,
                           full_path && full_path[0] ? full_path : label,
                           16u, "ide-tab-icon");
    }
    wui_tk_label_new(seg, label);
}

static void source_action(wui_tk_button *button, void *ud)
{
    wsap_pane *pane = ud;
    wsap_tab *tab = wsap_pane_active_tab(pane);
    if (!wsap_python_source(tab)) return;
    wsap_ide *ide = tab->editor->cb_ud;
    wsap_action_id id = (wsap_action_id)(uintptr_t)wui_tk_button_widget(button)->userdata;
    if (ide->active_pane != pane) wsap_ide_visit_tab(ide, pane, pane->active_index);
    wsap_dispatch_action(ide, id, NULL);
}

static void source_button(wsap_ide *ide, wsap_pane *pane, wui_tk_widget *parent,
                          wsap_icon_id icon, const char *name, wsap_action_id action)
{
    wui_tk_button *button = wui_tk_button_new(parent, name);
    if (!button) return;
    wsap_icon_set_button(ide->icon_cache, button, icon);
    wui_tk_widget *widget = wui_tk_button_widget(button);
    wui_tk_widget_set_class(widget, "ide-icon-btn");
    wui_tk_widget_set_tooltip(widget, name);
    widget->userdata = (void *)(uintptr_t)action;
    wui_tk_button_on_click(button, source_action, pane);
}

static void build_pane_breadcrumbs(wsap_ide *ide, wui_tk_widget *parent, const char *path)
{
    if (!ide || !parent || !path || !path[0]) return;
    wui_tk_widget *bar = wui_tk_row_new(parent);
    if (!bar) return;
    wui_tk_widget_set_class(bar, "ide-breadcrumbs");
    wui_tk_widget_set_tooltip(bar, path);

    const char *root = wsap_project_root_for_path(ide->project, path);
    const char *rel = root ? path + strlen(root) : path;
    while (*rel == '/') rel++;
    bool first = true;
    if (root && wsap_project_root_count(ide->project) > 1) {
        add_crumb_segment(ide, bar, basename_of(root), root, false, first);
        first = false;
    }

    struct {
        char label[128];
        char full[PATH_MAX];
    } segs[16];
    size_t seg_count = 0u;
    bool truncated = false;

    const char *cur = rel;
    while (*cur) {
        const char *slash = strchr(cur, '/');
        const char *end = slash ? slash : cur + strlen(cur);
        size_t slen = (size_t)(end - cur);
        if (slen > 0u) {
            if (seg_count == 16u) {
                memmove(&segs[0], &segs[1], 15u * sizeof(segs[0]));
                seg_count = 15u;
                truncated = true;
            }
            size_t cpy = slen < sizeof(segs[0].label) - 1u ? slen : sizeof(segs[0].label) - 1u;
            memcpy(segs[seg_count].label, cur, cpy);
            segs[seg_count].label[cpy] = '\0';
            size_t flen = (size_t)(end - path);
            if (flen >= sizeof(segs[0].full)) flen = sizeof(segs[0].full) - 1u;
            memcpy(segs[seg_count].full, path, flen);
            segs[seg_count].full[flen] = '\0';
            seg_count++;
        }
        if (!slash) break;
        cur = slash + 1;
        while (*cur == '/') cur++;
    }

    if (truncated) {
        add_crumb_segment(ide, bar, "\xe2\x80\xa6", root ? root : "/", false, first);
        first = false;
    }
    for (size_t i = 0u; i < seg_count; i++) {
        add_crumb_segment(ide, bar, segs[i].label, segs[i].full,
                          i + 1u == seg_count, first);
        first = false;
    }
}

bool wsap_tabbar_scroll_event(wui_tk_widget *widget, const wui_tk_ui_event *ev, void *ud)
{
    float *remainder = ud;
    if (!widget || !remainder || !ev || ev->kind != WUI_TK_EVENT_POINTER) return false;
    const wui_tk_pointer_event *p = &ev->data.pointer;
    if (p->kind != WUI_TK_POINTER_SCROLL) return false;
    float step = 40.0f * wui_tk_widget_scale(widget);
    wui_tk_vec2f delta = wui_tk_scroll_delta_px(p, wui_tk_vec2f_splat(step));
    /* A vertical wheel can still move the strip. Native horizontal motion takes priority. */
    float dx = delta.x != 0.0f ? delta.x : delta.y;
    if (dx == 0.0f) return false;
    wui_tk_vec2i off = wui_tk_widget_scroll_offset(widget);
    int amount = wui_tk_scroll_accumulate(remainder, dx);
    int nx = wui_tk_sat_i32((int64_t)off.x + amount);
    if (nx < 0) nx = 0;
    if (nx != off.x) {
        (void)wui_tk_widget_set_scroll_offset(widget, (wui_tk_vec2i){ nx, off.y });
    }
    if ((nx == 0 && *remainder < 0.0f) ||
        wui_tk_widget_scroll_offset(widget).x != nx) {
        *remainder = 0.0f;
    }
    return true;
}

static void split_layout(wui_tk_widget *widget, wui_tk_rect2f bounds)
{
    const wsap_pane_node *node = widget->userdata;
    wui_tk_widget *first = widget->first_child, *last = widget->last_child;
    if (!first) return;
    if (first == last) {
        wui_tk_custom_place_child(first, bounds);
        return;
    }
    bool vertical = node->dir == WSAP_SPLIT_VERTICAL;
    float span = vertical ? bounds.height : bounds.width;
    wui_tk_widget *sash = first->next_sibling;
    float gap = 0;
    if (sash != last) {
        wui_tk_vec2f size = wui_tk_custom_measure_child(sash,
            (wui_tk_constraintsf){ .max = {bounds.width, bounds.height} });
        gap = fminf(vertical ? size.y : size.x, span);
    }
    float boundary = (span - gap) * node->ratio;
    wui_tk_custom_place_child(first, segment(bounds, vertical, 0, boundary));
    if (sash != last)
        wui_tk_custom_place_child(sash, segment(bounds, vertical, boundary, boundary + gap));
    wui_tk_custom_place_child(last, segment(bounds, vertical, boundary + gap, span));
}

static const wui_tk_widget_ops SPLIT_LAYOUT_OPS = {
    .name = "wsap_pane_split",
    .paint_px = paint_styled_box,
    .layout = split_layout,
};

typedef struct sash_ctx {
    wui_tk_widget widget;
    wsap_ide *ide;
    int slot;
    int32_t last_pos;
    int64_t grab_offset;
    float initial_size;
    int initial_dock;
    bool changed;
} sash_ctx;

static void set_split_ratio(wsap_ide *ide, wui_tk_widget *parent, float ratio)
{
    wsap_pane_node *node = parent->userdata;
    if (ratio == node->ratio) return;
    node->ratio = ratio;
    wui_tk_widget_invalidate_flags(parent, WUI_TK_WIDGET_INVALIDATE_LAYOUT);
    wsap_ide_mark_session_dirty(ide);
}

static bool sash_event(wui_tk_widget *widget, const wui_tk_ui_event *ev)
{
    sash_ctx *ctx = widget->userdata;
    wsap_ide *ide = ctx->ide;
    bool dock = ctx->slot >= 0;
    if (ev->kind == WUI_TK_EVENT_CAPTURE_LOST) {
        if (dock && ctx->changed && ide->panel_state) wsap_panels_refresh_layout_settings(ide);
        ctx->changed = false;
        return false;
    }
    if (ev->kind != WUI_TK_EVENT_POINTER || !widget->parent) return false;
    const wui_tk_pointer_event *p = &ev->data.pointer;
    wsap_pane_node *node = dock ? NULL : widget->parent->userdata;
    bool vertical = dock ? dock_is_vertical(ctx->slot) : node->dir == WSAP_SPLIT_VERTICAL;
    bool reverse = ctx->slot == WSAP_DOCK_RIGHT || ctx->slot == WSAP_DOCK_BOTTOM;
    int32_t pos = vertical ? p->pos.y : p->pos.x;
    wui_tk_rect2i sash = wui_tk_widget_bounds(widget);
    int32_t gap = vertical ? sash.height : sash.width;
    if (p->kind == WUI_TK_POINTER_PRESS && p->button == WUI_TK_POINTER_BUTTON_PRIMARY) {
        if (dock && !wsap_dock_is_open(ide, ctx->slot)) return false;
        ctx->initial_size = dock ? *dock_size(ide, ctx->slot) : node->ratio;
        ctx->initial_dock = ide->active_dock;
        ctx->last_pos = pos;
        ctx->grab_offset = (int64_t)pos - (vertical ? sash.y : sash.x);
        if (dock && !reverse) ctx->grab_offset -= gap;
        ctx->changed = false;
        wui_tk_widget_capture_pointer(widget);
        return true;
    }
    bool release = p->kind == WUI_TK_POINTER_RELEASE && p->button == WUI_TK_POINTER_BUTTON_PRIMARY;
    if ((!release && p->kind != WUI_TK_POINTER_MOTION) || !wui_tk_widget_is_captured(widget))
        return false;
    if (pos != ctx->last_pos) {
        /* Resizing the window or a parent split can move the origin during a drag. */
        wui_tk_widget *parent = dock ? widget->parent->parent : widget->parent;
        wui_tk_rect2i bounds = wui_tk_widget_bounds(parent);
        int32_t span = vertical ? bounds.height : bounds.width;
        int64_t offset = (int64_t)pos - ctx->grab_offset - (vertical ? bounds.y : bounds.x);
        ctx->last_pos = pos;
        if (dock) {
            float pixels = (float)(reverse ? span - offset : offset);
            float scale = wui_tk_widget_scale(widget);
            /* Keep a whole logical size when rounding preserves the requested
             * device pixel. Half-pixel ties depend on the edge being dragged. */
            float size = roundf(pixels / scale);
            if (fabsf(size * scale - pixels) >= 0.5f) size = pixels / scale;
            if (set_dock_size(ide, ctx->slot, size, dock_resize_limit(ide, ctx->slot))) {
                ide->active_dock = ctx->slot;
                ctx->changed = true;
            }
        } else if (span > gap) {
            set_split_ratio(ide, parent, split_ratio((double)offset / (span - gap)));
        }
    }
    if (release) {
        wui_tk_widget_release_pointer(widget);
        if (ctx->changed) wsap_panels_refresh_layout_settings(ide);
        ctx->changed = false;
    }
    return true;
}

static const wui_tk_widget_ops SASH_OPS = {
    .name = "wsap_sash",
    .paint_px = paint_styled_box,
    .event_px = sash_event,
};

static sash_ctx *captured_sash(wui_tk_surface *surface)
{
    wui_tk_widget *widget = wui_tk_surface_captured(surface);
    return widget && widget->ops == &SASH_OPS ? widget->userdata : NULL;
}

static void finish_dock_drag(wsap_ide *ide)
{
    /* A settings reload or keyboard command supersedes the pointer gesture. */
    wui_tk_surface *surface = wui_tk_widget_surface(ide->ui_root);
    sash_ctx *ctx = captured_sash(surface);
    if (ctx && ctx->slot >= 0) wui_tk_surface_cancel_capture(surface);
}

static bool cancel_sash_drag(wui_tk_surface *surface)
{
    sash_ctx *ctx = captured_sash(surface);
    if (!ctx) return false;
    wsap_ide *ide = ctx->ide;
    if (ctx->slot < 0) {
        set_split_ratio(ide, ctx->widget.parent, ctx->initial_size);
    } else if (ctx->changed) {
        /* A narrow window can temporarily fit less than the preferred size. */
        set_dock_size(ide, ctx->slot, ctx->initial_size, INFINITY);
        if (ide->active_dock == ctx->slot) ide->active_dock = ctx->initial_dock;
    }
    wui_tk_surface_cancel_capture(surface);
    return true;
}

static wui_tk_widget *make_sash(wsap_ide *ide, wui_tk_widget *parent, const char *cls, int slot)
{
    sash_ctx *ctx = calloc(1u, sizeof(*ctx));
    if (!ctx) return NULL;
    ctx->ide = ide;
    ctx->slot = slot;
    wui_tk_widget *sash = attach_layout_widget(parent, &ctx->widget, &SASH_OPS, ctx, cls);
    if (sash) wui_tk_widget_set_keeps_press_focus(sash, true);
    return sash;
}

static void pane_tab_close_click(wui_tk_button *btn, void *ud)
{
    (void)btn;
    const pane_tab_ctx *ctx = ud;
    wsap_pane *pane = wsap_ide_pane_at(ctx->ide, ctx->p_idx);
    if (pane) wsap_ide_close_tab(ctx->ide, pane, ctx->t_idx, false);
}

wsap_icon_id wsap_special_tab_icon(const wsap_theme *theme, wsap_item_kind kind,
                                    wui_tk_color *tint)
{
    const wsap_theme *th = theme ? theme : wsap_theme_at(0);
    wui_tk_color color = th->fg_muted;
    wsap_icon_id icon;
    switch (kind) {
    case WSAP_ITEM_TERMINAL:    icon = WSAP_ICON_FILE_TERMINAL; color = th->git_added; break;
    case WSAP_ITEM_SETTINGS:    icon = WSAP_ICON_FILE_GEAR; break;
    case WSAP_ITEM_KEYMAP:      icon = WSAP_ICON_KEYMAP; break;
    case WSAP_ITEM_DIAGNOSTICS: icon = WSAP_ICON_DIAGNOSTICS; color = th->warning; break;
    case WSAP_ITEM_SEARCH_RESULTS: icon = WSAP_ICON_SEARCH; break;
    case WSAP_ITEM_GIT_GRAPH:   icon = WSAP_ICON_FILE_GIT; color = th->tok[5]; break;
    case WSAP_ITEM_DIFF:        icon = WSAP_ICON_DIFF; color = th->accent; break;
    default:                    return WSAP_ICON_NONE;
    }
    if (tint) *tint = color;
    return icon;
}

static void record_pane_focus(wsap_ide *ide, wsap_pane *pane, bool search)
{
    wsap_focus_part part = search ? WSAP_FOCUS_BUFFER_SEARCH : tab_focus_part(wsap_pane_active_tab(pane));
    if (ide->active_pane != pane || ide->focus_part != part || ide->focused_dock >= 0) {
        wsap_ide_cancel_chord(ide);
        wsap_dispatch_cancel_lookups(ide);
    }
    ide->focused_dock = -1;
    ide->focus_part = part;
    if (ide->active_pane == pane) return;
    ide->active_pane = pane;
    sync_active_tab(ide);
}

bool wsap_ide_record_pane_focus(wsap_ide *ide, wui_tk_widget *widget)
{
    if (!ide || !widget) return false;
    /* Avoid a tree walk for key presses in the active editor. */
    wsap_pane *active = ide->active_pane;
    for (wui_tk_widget *w = widget; w && w != ide->panes_host; w = w->parent) {
        if (active && (w == active->content_host || w == active->search_bar)) {
            record_pane_focus(ide, active, w == active->search_bar);
            return true;
        }
        if (w->parent != ide->panes_host && w->parent != ide->ui_root) continue;
        if (w->parent != ide->panes_host) break;
        for (wsap_pane_node *n = wsap_pane_first_leaf(ide->pane_root); n; n = wsap_pane_next_leaf(n)) {
            wsap_pane *pane = n->pane;
            for (wui_tk_widget *child = widget; child != w; child = child->parent) {
                if (child == pane->content_host || child == pane->search_bar) {
                    record_pane_focus(ide, pane, child == pane->search_bar);
                    return true;
                }
            }
        }
        break;
    }
    return false;
}

static bool pane_content_event_cb(wui_tk_widget *widget, const wui_tk_ui_event *event, void *ud)
{
    if (event->kind == WUI_TK_EVENT_FOCUS_IN) wsap_ide_record_pane_focus(ud, widget);
    return false;
}

static wui_tk_widget *build_pane_tree(wsap_ide *ide, wsap_pane_node *node,
                                      size_t *pane_counter)
{
    if (!node) return NULL;
    if (!node->pane) {
        bool vert = (node->dir == WSAP_SPLIT_VERTICAL);
        wui_tk_widget *split = layout_widget(NULL, &SPLIT_LAYOUT_OPS, node,
                                              vert ? "ide-pane-col" : "ide-pane-row");
        if (!split) return NULL;
        wui_tk_widget *c1 = build_pane_tree(ide, node->first, pane_counter);
        wui_tk_widget *c2 = build_pane_tree(ide, node->second, pane_counter);
        if (c1) wui_tk_widget_add_child(split, c1);
        if (c1 && c2) make_sash(ide, split, vert ? "ide-split-sash-v" : "ide-split-sash-h", -1);
        if (c2) wui_tk_widget_add_child(split, c2);
        return split;
    }

    wsap_pane *p = node->pane;
    if (!p->tab_count) {
        /* The last leaf is only an insertion and drop target, not a visible pane. */
        p->root = ide->panes_host;
        return wsap_project_root_count(ide->project) ? NULL : wsap_panels_build_welcome_view(ide);
    }
    size_t p_idx = (*pane_counter)++;
    wui_tk_widget *col = wui_tk_column_new(NULL);
    wui_tk_widget_set_class(col, "ide-pane");
    p->root = col;

    wui_tk_widget *tabbar = p->tabbar;
    if (tabbar) {
        wsap_ui_clear_children(tabbar);
        wui_tk_widget_add_child(col, tabbar);
    } else {
        p->tabbar = tabbar = wui_tk_row_new(col);
        wui_tk_widget_set_class(tabbar, "ide-pane-tabs");
        wui_tk_widget_set_event_handler(tabbar, wsap_tabbar_scroll_event, &p->tabbar_scroll_remainder);
    }
    p->active_chip = NULL;
    for (size_t ti = 0u; ti < p->tab_count; ti++) {
        wsap_tab *t = p->tabs[ti];
        wui_tk_widget *chip = wui_tk_row_new(tabbar);
        if (ti == p->active_index) p->active_chip = chip;
        wui_tk_widget_set_class(chip, ti == p->active_index ? "ide-tab active" : "ide-tab");
        if (t->path && t->path[0]) {
            wui_tk_widget_set_tooltip(chip, t->path);
        }
        pane_tab_ctx *ctx = malloc(sizeof(*ctx));
        if (ctx) {
            ctx->ide = ide;
            ctx->p_idx = p_idx;
            ctx->t_idx = ti;
            wui_tk_widget_set_keeps_press_focus(chip, true);
            wui_tk_widget_set_event_handler(chip, pane_tab_event_cb, ctx);
            wui_tk_widget_set_destroy_observer(chip, free_widget_context, ctx);
        }
        wui_tk_color tcol;
        wsap_icon_id tid = wsap_special_tab_icon(ide->theme, t->kind, &tcol);
        if (tid != WSAP_ICON_NONE) {
            wsap_icon_add_widget(ide->icon_cache, chip, tid, tcol, 16u, "ide-tab-icon");
        } else {
            wsap_icon_add_file(ide->icon_cache, ide->theme, chip,
                               t->path ? t->path : (t->title ? t->title : ""),
                               16u, "ide-tab-icon");
        }
        if (t->pinned) {
            add_inline_icon(ide, chip, WSAP_ICON_PINNED, ide->theme->fg_muted,
                            16u, "ide-tab-icon", "[P]");
            wui_tk_widget_set_accessible_description(chip, "Pinned tab");
        }
        wui_tk_label_new(chip, t->title ? t->title : "Untitled");

        wui_tk_button *cb = ctx ? wui_tk_button_new(chip, "Close Tab") : NULL;
        t->close_button = cb;
        show_tab_modified(ide, t, tab_is_dirty(t));
        if (!cb) continue;
        wui_tk_widget_set_class(wui_tk_button_widget(cb), "ide-tab-close");
        /* The parent owns ctx and receives unhandled middle and secondary presses. */
        wui_tk_button_on_click(cb, pane_tab_close_click, ctx);
    }

    if (p->tab_count > 0u) {
        size_t idx = p->active_index < p->tab_count ? p->active_index : 0u;
        wsap_tab *act = p->tabs[idx];
        if (act && act->path && act->path[0]) {
            if (wsap_python_source(act)) {
                wui_tk_widget *row = wui_tk_row_new(col);
                wui_tk_widget_set_class(row, "ide-source-actions");
                build_pane_breadcrumbs(ide, row, act->path);
                source_button(ide, p, row, WSAP_ICON_PLAY, "Run Python File", WSAP_ACT_PYTHON_RUN_FILE);
                source_button(ide, p, row, WSAP_ICON_DEBUG, "Debug Python File", WSAP_ACT_PYTHON_DEBUG_FILE);
                source_button(ide, p, row, WSAP_ICON_FILE_PYTHON, "Run Selection or Line in Python Console",
                              WSAP_ACT_PYTHON_RUN_SELECTION);
                source_button(ide, p, row, WSAP_ICON_BEAKER, "Run Tests in File", WSAP_ACT_PYTHON_RUN_TESTS_IN_FILE);
            } else {
                build_pane_breadcrumbs(ide, col, act->path);
            }
        }
    }

    wsap_buffer_search_attach(ide, p, col);

    wui_tk_widget *host = wui_tk_column_new(col);
    wui_tk_widget_set_class(host, "ide-pane-content");
    p->content_host = host;

    wsap_tab *tab = wsap_pane_active_tab(p);
    wui_tk_widget *w = tab_widget(tab);
    if (w) {
        if (w->parent) wui_tk_widget_remove_child(w->parent, w);
        if (!tab->custom_root) {
            wui_tk_widget_set_event_handler(w, pane_content_event_cb, ide);
        }
        wui_tk_widget_add_child(host, w);
    }
    return col;
}

void wsap_ide_sync_tab_bars(wsap_ide *ide)
{
    if (!ide) return;
    for (wsap_pane_node *n = wsap_pane_first_leaf(ide->pane_root); n; n = wsap_pane_next_leaf(n))
        wsap_panels_sync_tab_strip(&n->pane->tab_strip, n->pane->active_chip);
    wsap_panels_sync_dock_tab_bars(ide);
}

void wsap_ide_rebuild_panes(wsap_ide *ide)
{
    rebuild_panes(ide, false);
}

struct hidden_cache {
    wsap_tab *oldest;
    uint64_t bytes;
    size_t count;
};

static void count_cache(struct hidden_cache *cache, wsap_tab *tab, uint64_t bytes)
{
    if (!bytes) return;
    if (!cache->oldest || tab->last_visible < cache->oldest->last_visible)
        cache->oldest = tab;
    cache->bytes += bytes;
    ++cache->count;
}

/* Each 5K window at scale 2 can keep two full-height minimaps in 3 MiB.
 * Exclude visible panes and keep the previous editor warm even when its
 * syntax tree alone exceeds the budget. */
static void trim_hidden_editors(wsap_ide *ide)
{
    uint64_t now = ++ide->pane_generation;
    for (;;) {
        struct hidden_cache syntax = {0}, bitmaps = {0};
        for (wsap_pane_node *n = wsap_pane_first_leaf(ide->pane_root); n; n = wsap_pane_next_leaf(n)) {
            wsap_pane *pane = n->pane;
            for (size_t i = 0; i < pane->tab_count; ++i) {
                wsap_tab *tab = pane->tabs[i];
                if (!tab || tab->kind != WSAP_ITEM_EDITOR || !tab->editor) continue;
                if (i == pane->active_index) {
                    tab->last_visible = now;
                    continue;
                }
                wsap_editor_view *view = tab->editor;
                count_cache(&syntax, tab, wsap_syntax_cache_size(view->syntax));
                count_cache(&bitmaps, tab, view->minimap_pixel_cap * sizeof(*view->minimap_pixels));
            }
        }
        bool drop_tree = syntax.bytes > 16 * 1024 * 1024 && syntax.count > 1;
        bool drop_pixels = bitmaps.bytes > 3 * 1024 * 1024 && bitmaps.count > 1;
        if (!drop_tree && !drop_pixels) return;
        if (drop_tree) wsap_syntax_clear_cache(syntax.oldest->editor->syntax);
        if (drop_pixels) wsap_editor_view_drop_minimap_bitmap(bitmaps.oldest->editor);
    }
}

static void rebuild_panes(wsap_ide *ide, bool activate)
{
    if (!ide) return;
    /* Captured tab drags refer to the old strip and pane order. */
    if (wsap_dnd_is_tracking(ide->dnd) && ide->dnd->payload.kind == WSAP_DND_TAB)
        cancel_drag(ide, ide->dnd->last_tick_ms);
    ide->pane_root = prune_empty_splits(ide, ide->pane_root);
    trim_hidden_editors(ide);
    if (!ide->panes_host) {
        for (wsap_pane_node *n = wsap_pane_first_leaf(ide->pane_root); n; n = wsap_pane_next_leaf(n))
            wsap_buffer_search_attach(ide, n->pane, NULL);
        if (ide->modal_kind == WSAP_MODAL_NONE) wsap_ide_focus_active_content(ide);
        return;
    }
    wui_tk_widget *focused = wui_tk_surface_focused(wui_tk_widget_surface(ide->panes_host));
    wsap_panels_remember_focus(ide, focused);
    wsap_pane *pane = ide->active_pane;
    bool replace_focused = pane && pane->replace_input && pane->buffer_replace_open &&
        focused == wui_tk_input_widget(pane->replace_input);
    detach_pane_widgets(ide->pane_root);
    wsap_ui_clear_children(ide->panes_host);
    size_t counter = 0u;
    wui_tk_widget *tree = build_pane_tree(ide, ide->pane_root, &counter);
    if (tree) wui_tk_widget_add_child(ide->panes_host, tree);
    /* Focus after attaching to panes_host so the widget already belongs to the surface. */
    wui_tk_widget *remaining = wui_tk_surface_focused(wui_tk_widget_surface(ide->panes_host));
    if (ide->modal_kind == WSAP_MODAL_NONE && (activate || !remaining)) {
        if (ide->focus_part == WSAP_FOCUS_BUFFER_SEARCH &&
            wsap_ide_active_editor(ide) && ide->active_pane->buffer_search_open &&
            ide->active_pane->search_input) {
            wui_tk_widget_focus(wui_tk_input_widget(replace_focused ? pane->replace_input : pane->search_input));
        } else {
            wsap_tab *active = wsap_ide_active_tab(ide);
            if (tab_widget(active)) {
                wsap_ide_focus_active_content(ide);
            } else if (!active && !wui_tk_surface_focused(wui_tk_widget_surface(ide->ui_root))) {
                ide->focused_dock = -1;
                ide->focus_part = WSAP_FOCUS_EDITOR;
                wui_tk_widget_focus(ide->ui_root);
            }
        }
    }
    if (pane && pane->tab_strip.reveal && pane->active_chip)
        wui_tk_widget_scroll_into_view(pane->active_chip);
}

static bool root_action_cb(wui_tk_widget *source, const wui_tk_action *action, void *ud)
{
    (void)source;
    wsap_ide *ide = ud;
    if (!action || action->kind != WUI_TK_ACTION_ACTIVATE) return false;
    if (action->id >= 1 && action->id < (int32_t)WSAP_ACT_COUNT) {
        return wsap_dispatch_action(ide, (wsap_action_id)action->id, NULL);
    }
    return false;
}

/* Each window retains a focused widget while inactive. Restore the context of
 * the receiving surface even when switching windows didn't send FOCUS_IN. */
static void sync_shortcut_focus(wsap_ide *ide, wui_tk_widget *root)
{
    if (root != ide->ui_root) {
        for (int dock = WSAP_DOCK_COUNT; dock < WSAP_DOCK_CAP; ++dock) {
            if (dock_widget_for(ide, dock) == root && wsap_dock_is_open(ide, dock)) {
                set_dock_focus(ide, dock);
                return;
            }
        }
        return;
    }
    wui_tk_widget *focus = wui_tk_surface_focused(wui_tk_widget_surface(root));
    if (wsap_ide_record_pane_focus(ide, focus) || wsap_ide_record_dock_focus(ide, focus)) return;
    if (ide->focused_dock >= 0) {
        ide->focused_dock = -1;
        ide->focus_part = tab_focus_part(wsap_ide_active_tab(ide));
    }
}

static bool root_key_capture_cb(wui_tk_widget *widget, const wui_tk_ui_event *ev, void *ud)
{
    wsap_ide *ide = ud;
    if (!ide || !ev || ev->kind != WUI_TK_EVENT_KEY || !ev->data.key.pressed) {
        return false;
    }
    const wui_tk_key_event *k = &ev->data.key;
    if (k->key == WUI_TK_UI_KEY_ESCAPE && cancel_sash_drag(wui_tk_widget_surface(widget)))
        return true;
    if (wsap_dnd_is_tracking(ide->dnd) && k->key == WUI_TK_UI_KEY_ESCAPE) {
        cancel_drag(ide, ev->time_ms);
        return true;
    }
    if (ide->modal_kind != WSAP_MODAL_NONE) {
        return false;
    }
    sync_shortcut_focus(ide, widget);
    if (k->key == WUI_TK_UI_KEY_ESCAPE) wsap_dispatch_cancel_lookups(ide);
    /* A focused text field owns editing keys. Shifted shortcuts such as
     * Copy Context in Keymap share the unshifted command from the host. */
    if (!ide->pending_count && k->edit_command != WUI_TK_EDIT_NONE &&
        (!(k->mods & WUI_TK_UI_MOD_SHIFT) || k->edit_command == WUI_TK_EDIT_REDO) &&
        wui_tk_input_of(wui_tk_surface_focused(wui_tk_widget_surface(widget))))
        return false;
    if (ide->focus_part == WSAP_FOCUS_TERMINAL && ide->pending_count == 0u &&
        (k->mods & WUI_TK_UI_MOD_CTRL) != 0u &&
        (k->mods & (WUI_TK_UI_MOD_ALT | WUI_TK_UI_MOD_SUPER)) == 0u) {
        uint32_t cp = k->text;
        if (cp < 0x20u && k->keycode >= 0x20u && k->keycode <= 0x10FFFFu) {
            cp = k->keycode;
        }
        bool is_f = (cp == 'f' || cp == 'F');
        bool is_shift = (k->mods & WUI_TK_UI_MOD_SHIFT) != 0u;
        wsap_terminal_view *tv = wsap_ide_active_term_view(ide);
        if (tv && is_f && (is_shift || tv->search_open)) {
            return false;
        }
    }
    if (k->key == WUI_TK_UI_KEY_DELETE || k->key == WUI_TK_UI_KEY_BACKSPACE) {
        wui_tk_widget *focus = wui_tk_surface_focused(wui_tk_widget_surface(widget));
        if (focus && (focus == wsap_panels_project_tree(ide) || focus == ide->dock_git_change))
            return wsap_ide_handle_key(ide, k);
    }
    bool is_fn = (k->key >= WUI_TK_UI_KEY_F1 && k->key <= WUI_TK_UI_KEY_F12);
    /* Route modified shortcuts, function keys, or pending chord continuations through the keymap engine. */
    if (ide->pending_count > 0u || is_fn ||
        (k->mods & (WUI_TK_UI_MOD_CTRL | WUI_TK_UI_MOD_ALT | WUI_TK_UI_MOD_SUPER)) != 0u) {
        return wsap_ide_handle_key(ide, k);
    }
    return false;
}

static bool decode_drop_path_line(const char *line, size_t len, char *out, size_t cap)
{
    if (!line || !out || cap == 0u) return false;
    while (len > 0u && (line[len - 1u] == '\r' || line[len - 1u] == ' ' || line[len - 1u] == '\t')) {
        len--;
    }
    while (len > 0u && (*line == ' ' || *line == '\t')) {
        line++;
        len--;
    }
    if (len == 0u || line[0] == '#') return false;

    if (len >= 7 && !strncasecmp(line, "file://", 7)) {
        char *uri = strndup(line, len);
        char *path = wsap_lsp_uri_to_path(uri);
        free(uri);
        if (!path) return false;
        size_t n = strlen(path);
        if (n < cap) memcpy(out, path, n + 1);
        free(path);
        return n < cap;
    }
    if (len >= cap) return false;
    memcpy(out, line, len);
    out[len] = '\0';
    return wsap_path_absolute(out);
}

static void handle_os_drop_files(wsap_ide *ide, wui_tk_str payload, wui_tk_vec2i pos)
{
    if (!ide || !payload.data || payload.len == 0u) return;

    wsap_pane *target_pane = ide->active_pane;
    wsap_dnd_target_kind target_zone = WSAP_DND_TARGET_PANE_CENTER;
    for (wsap_pane_node *leaf = wsap_pane_first_leaf(ide->pane_root); leaf; leaf = wsap_pane_next_leaf(leaf)) {
        wsap_pane *p = leaf->pane;
        if (!p->root) continue;
        wui_tk_rect2i pr = wui_tk_widget_bounds(p->root);
        if (!rect_contains_pt(pr, pos)) continue;
        target_pane = p;
        if (!p->tab_count || (p->tabbar && rect_contains_pt(wui_tk_widget_bounds(p->tabbar), pos))) {
            target_zone = WSAP_DND_TARGET_PANE_CENTER;
        } else {
            wui_tk_rect2i body = pr;
            if (p->tabbar) {
                wui_tk_rect2i tb = wui_tk_widget_bounds(p->tabbar);
                int32_t top = tb.y + tb.height;
                if (top > body.y && top < body.y + body.height) {
                    body.height = (body.y + body.height) - top;
                    body.y = top;
                }
            }
            wsap_dnd_target_kind z = wsap_dnd_compute_pane_zone(body, pos, NULL);
            if (z != WSAP_DND_TARGET_NONE) target_zone = z;
        }
        break;
    }

    bool first_file = true;
    const char *cur = payload.data;
    const char *end = payload.data + payload.len;
    while (cur < end) {
        const char *nl = memchr(cur, '\n', (size_t)(end - cur));
        size_t llen = nl ? (size_t)(nl - cur) : (size_t)(end - cur);
        char path[PATH_MAX];
        if (decode_drop_path_line(cur, llen, path, sizeof(path))) {
            if (is_dir_path(path)) {
                wsap_ide_open_folder(ide, path);
            } else if (target_pane) {
                wsap_dnd_target_kind zone = first_file ? target_zone : WSAP_DND_TARGET_PANE_CENTER;
                open_file_in_pane(ide, path, target_pane, target_pane->tab_count, zone);
                target_pane = ide->active_pane;
                first_file = false;
            } else {
                wsap_ide_open_file(ide, path, 0u, 0u);
            }
        }
        if (!nl) break;
        cur = nl + 1;
    }
}

static bool root_event_cb(wui_tk_widget *widget, const wui_tk_ui_event *ev, void *ud)
{
    wsap_ide *ide = ud;
    if (!ide || !ev) return false;
    if (ev->kind == WUI_TK_EVENT_POINTER) {
        const wui_tk_pointer_event *p = &ev->data.pointer;
        if (p->kind == WUI_TK_POINTER_PRESS &&
            (p->button == WUI_TK_POINTER_BUTTON_EXTRA_1 || p->button == WUI_TK_POINTER_BUTTON_EXTRA_2) &&
            ide->modal_kind == WSAP_MODAL_NONE && !ide->app_menu_active &&
            !wui_tk_surface_captured(widget->impl.surface) &&
            !(ide->dnd && wsap_dnd_is_tracking(ide->dnd))) {
            wsap_ide_nav_step(ide, p->button == WUI_TK_POINTER_BUTTON_EXTRA_1 ? -1 : 1);
            return true;
        }
    }

    if (ev->kind == WUI_TK_EVENT_POINTER && ide->show_inspector &&
        ev->data.pointer.kind == WUI_TK_POINTER_MOTION && widget->impl.surface) {
        wui_tk_vec2i pos = ev->data.pointer.pos;
        wui_tk_widget *hit = wui_tk_surface_hit_test(widget->impl.surface, pos);
        if (hit) {
            const char *cls = hit->impl.style_class
                ? hit->impl.style_class
                : (hit->ops && hit->ops->name ? hit->ops->name : "widget");
            const char *tag = hit->impl.style_tag ? hit->impl.style_tag : "";
            bool diff = !ide->inspector_has_target ||
                        strcmp(ide->inspector_class, cls) != 0 ||
                        strcmp(ide->inspector_tag, tag) != 0 ||
                        ide->inspector_bounds.x != hit->bounds.x ||
                        ide->inspector_bounds.y != hit->bounds.y ||
                        ide->inspector_bounds.width != hit->bounds.width ||
                        ide->inspector_bounds.height != hit->bounds.height ||
                        ide->inspector_pseudo != hit->impl.style_pseudo;
            if (diff) {
                ide->inspector_has_target = true;
                size_t clen = strnlen(cls, sizeof(ide->inspector_class) - 1u);
                memcpy(ide->inspector_class, cls, clen);
                ide->inspector_class[clen] = '\0';
                size_t tlen = strnlen(tag, sizeof(ide->inspector_tag) - 1u);
                memcpy(ide->inspector_tag, tag, tlen);
                ide->inspector_tag[tlen] = '\0';
                ide->inspector_bounds = hit->bounds;
                ide->inspector_pseudo = hit->impl.style_pseudo;
                ide->inspector_inval = hit->impl.invalidation;
                ide->inspector_focusable = hit->impl.focusable;
                ide->inspector_hidden = hit->impl.hidden;
                ide->inspector_disabled = hit->impl.disabled;
                ide->inspector_ptr = pos;
                if (ide->dev_overlay_host) {
                    wui_tk_widget_invalidate_flags(ide->dev_overlay_host,
                                                   WUI_TK_WIDGET_INVALIDATE_PAINT);
                }
                wui_tk_surface_request_frame(widget->impl.surface);
            }
        }
    }

    if (ev->kind == WUI_TK_EVENT_CAPTURE_LOST) {
        if (ide->dnd && wsap_dnd_is_tracking(ide->dnd)) {
            wsap_dnd_cancel(ide->dnd, ev->time_ms);
            if (widget->impl.surface) {
                wui_tk_surface_request_frame(widget->impl.surface);
            }
            return true;
        }
        return false;
    }

    if (ev->kind == WUI_TK_EVENT_WINDOW_FOCUS) {
        if (widget == ide->ui_root) ide->window_inactive = !ev->data.window_focused;
        for (int i = 0; i < WSAP_PANEL_COUNT; i++) {
            if (ide->floating[i].root == widget) {
                ide->floating[i].inactive = !ev->data.window_focused;
            }
        }
        if (ev->data.window_focused) {
            if (ide->modal_kind == WSAP_MODAL_NONE) sync_shortcut_focus(ide, widget);
            return false;
        }
        wsap_ide_cancel_chord(ide);
        cancel_drag(ide, ev->time_ms);
        return false;
    }

    if (ev->kind == WUI_TK_EVENT_POINTER && ide->dnd && wsap_dnd_is_tracking(ide->dnd)) {
        const wui_tk_pointer_event *p = &ev->data.pointer;
        wui_tk_vec2i pos = wsap_dock_main_point(ide, widget, p->pos);
        ide->dnd->payload.suppress_snap = (p->mods & WUI_TK_UI_MOD_CTRL) != 0;
        if (p->kind == WUI_TK_POINTER_MOTION) {
            bool was_active = wsap_dnd_is_active(ide->dnd);
            bool active = wsap_dnd_pointer_move(ide->dnd, pos, ev->time_ms);
            if (active) {
                if (!was_active && widget) {
                    /* Reassign capture to the persistent root so mid-drag rebuilds cannot drop it. */
                    wui_tk_widget_capture_pointer(widget);
                }
                if (widget != ide->ui_root && ide->window) wui_tk_yasl_window_redraw(ide->window);
                if (widget->impl.surface) {
                    wui_tk_surface_request_frame(widget->impl.surface);
                }
                return true;
            }
            return false;
        }
        if (p->kind == WUI_TK_POINTER_RELEASE && p->button == WUI_TK_POINTER_BUTTON_PRIMARY) {
            bool consumed = wsap_dnd_pointer_release(ide->dnd, pos, ev->time_ms);
            if (consumed) {
                if (widget) wui_tk_widget_release_pointer(widget);
                if (widget != ide->ui_root && ide->window) wui_tk_yasl_window_redraw(ide->window);
                if (widget->impl.surface) {
                    wui_tk_surface_request_frame(widget->impl.surface);
                }
                return true;
            }
            return false;
        }
    }

    if (ev->kind == WUI_TK_EVENT_DRAG_ENTER || ev->kind == WUI_TK_EVENT_DRAG_OVER) {
        ide->last_os_drag_pos = ev->data.drag.pos;
        ide->has_os_drag_pos = true;
        return true;
    }
    if (ev->kind == WUI_TK_EVENT_DRAG_LEAVE) {
        ide->has_os_drag_pos = false;
        return false;
    }
    if (ev->kind == WUI_TK_EVENT_DROP_FILES) {
        wui_tk_vec2i pos = ide->has_os_drag_pos
            ? ide->last_os_drag_pos
            : (ide->window ? wui_tk_yasl_window_pointer(ide->window).pos : (wui_tk_vec2i){ 0, 0 });
        ide->has_os_drag_pos = false;
        handle_os_drop_files(ide, ev->data.text, pos);
        return true;
    }
    return false;
}

static bool status_pos_event_cb(wui_tk_widget *widget, const wui_tk_ui_event *ev, void *ud)
{
    (void)widget;
    wsap_ide *ide = ud;
    if (!ide || !ev || ev->kind != WUI_TK_EVENT_POINTER) return false;
    const wui_tk_pointer_event *p = &ev->data.pointer;
    if (p->kind == WUI_TK_POINTER_PRESS && p->button == WUI_TK_POINTER_BUTTON_PRIMARY) {
        wsap_dispatch_action(ide, WSAP_ACT_GO_TO_LINE_TOGGLE, NULL);
        return true;
    }
    return false;
}

static bool status_indent_menu_cb(wui_tk_widget *src, const wui_tk_action *action, void *ud)
{
    (void)src;
    wsap_ide *ide = ud;
    if (!ide || !action || action->kind != WUI_TK_ACTION_ACTIVATE) return false;
    switch (action->id) {
    case 1: ide->settings.soft_tabs = true; break;
    case 2: ide->settings.soft_tabs = false; break;
    case 3: ide->settings.tab_size = 2u; break;
    case 4: ide->settings.tab_size = 4u; break;
    case 5: ide->settings.tab_size = 8u; break;
    default: return false;
    }
    wsap_ide_sync_settings(ide);
    return true;
}

static bool status_indent_event_cb(wui_tk_widget *widget, const wui_tk_ui_event *ev, void *ud)
{
    wsap_ide *ide = ud;
    if (!ide || !ev || ev->kind != WUI_TK_EVENT_POINTER) return false;
    const wui_tk_pointer_event *p = &ev->data.pointer;
    if (p->kind != WUI_TK_POINTER_PRESS || p->button != WUI_TK_POINTER_BUTTON_PRIMARY) {
        return false;
    }
    wsap_editor_view *aev = wsap_ide_active_editor(ide);
    bool soft = aev ? aev->soft_tabs : ide->settings.soft_tabs;
    uint32_t sz = aev && aev->tab_size ? aev->tab_size : (ide->settings.tab_size ? ide->settings.tab_size : 4u);
    if (ide->window) {
        wui_tk_menu_item items[] = {
            { "Indent Using Spaces", NULL, 1, soft ? WUI_TK_LIST_ITEM_CHECKED : 0u, "spaces" },
            { "Indent Using Tabs",   NULL, 2, !soft ? WUI_TK_LIST_ITEM_CHECKED : 0u, "tabs" },
            { NULL,                  NULL, 0, WUI_TK_LIST_ITEM_SEPARATOR, NULL },
            { "Tab Size: 2",         NULL, 3, sz == 2u ? WUI_TK_LIST_ITEM_CHECKED : 0u, "sz2" },
            { "Tab Size: 4",         NULL, 4, sz == 4u ? WUI_TK_LIST_ITEM_CHECKED : 0u, "sz4" },
            { "Tab Size: 8",         NULL, 5, sz == 8u ? WUI_TK_LIST_ITEM_CHECKED : 0u, "sz8" },
        };
        wui_tk_rect2i b = wui_tk_widget_bounds(widget);
        wui_tk_yasl_menu_open(ide->window, items, 6, (wui_tk_vec2i){ b.x, b.y },
                              status_indent_menu_cb, NULL, ide);
        return true;
    }
    uint32_t next_sz = (sz == 2u) ? 4u : (sz == 4u ? 8u : 2u);
    ide->settings.tab_size = next_sz;
    wsap_ide_sync_settings(ide);
    return true;
}

static bool status_enc_event_cb(wui_tk_widget *widget, const wui_tk_ui_event *ev, void *ud)
{
    (void)widget;
    wsap_ide *ide = ud;
    if (!ide || !ev || ev->kind != WUI_TK_EVENT_POINTER) return false;
    const wui_tk_pointer_event *p = &ev->data.pointer;
    if (p->kind == WUI_TK_POINTER_PRESS && p->button == WUI_TK_POINTER_BUTTON_PRIMARY) {
        wsap_dispatch_action(ide, WSAP_ACT_ENCODING_SELECTOR_TOGGLE, NULL);
        return true;
    }
    return false;
}

static bool status_eol_event_cb(wui_tk_widget *widget, const wui_tk_ui_event *ev, void *ud)
{
    (void)widget;
    wsap_ide *ide = ud;
    if (!ide || !ev || ev->kind != WUI_TK_EVENT_POINTER) return false;
    const wui_tk_pointer_event *p = &ev->data.pointer;
    if (p->kind != WUI_TK_POINTER_PRESS || p->button != WUI_TK_POINTER_BUTTON_PRIMARY) {
        return false;
    }
    wsap_editor_view *aev = wsap_ide_active_editor(ide);
    if (!aev || !aev->doc) return false;
    if (aev->read_only) {
        wsap_ide_show_toast(ide, "Buffer is read-only", NULL);
        return true;
    }
    const struct editor_text *text = editor_document_text(aev->doc);
    bool to_crlf = (editor_text_line_ending(text) != EDITOR_LINE_CRLF);
    size_t len = 0u;
    char *all = editor_text_dup(text, &len);
    if (!all) return true;
    if (len == 0u) {
        free(all);
        return true;
    }
    if (len > (SIZE_MAX - 1u) / 2u) {
        free(all);
        return true;
    }
    char *conv = malloc(len * 2u + 1u);
    if (!conv) {
        free(all);
        return true;
    }
    size_t out_len = 0u;
    bool changed = false;
    for (size_t i = 0u; i < len; i++) {
        if (all[i] == '\r' && i + 1u < len && all[i + 1u] == '\n') {
            if (to_crlf) {
                conv[out_len++] = '\r';
                conv[out_len++] = '\n';
            } else {
                conv[out_len++] = '\n';
                changed = true;
            }
            i++;
        } else if (all[i] == '\n') {
            if (to_crlf) {
                conv[out_len++] = '\r';
                conv[out_len++] = '\n';
                changed = true;
            } else {
                conv[out_len++] = '\n';
            }
        } else {
            conv[out_len++] = all[i];
        }
    }
    free(all);
    if (changed) {
        editor_document_break_undo(aev->doc);
        editor_document_replace(aev->doc, 0u, (uint64_t)len, conv, out_len);
        wsap_editor_view_notify_change(aev);
        wui_tk_widget_invalidate_flags(&aev->widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
    }
    free(conv);
    wsap_ide_show_toast(ide, to_crlf ? "Line endings: CRLF" : "Line endings: LF", NULL);
    return true;
}

static bool status_lang_event_cb(wui_tk_widget *widget, const wui_tk_ui_event *ev, void *ud)
{
    (void)widget;
    wsap_ide *ide = ud;
    if (!ide || !ev || ev->kind != WUI_TK_EVENT_POINTER) return false;
    const wui_tk_pointer_event *p = &ev->data.pointer;
    if (p->kind == WUI_TK_POINTER_PRESS && p->button == WUI_TK_POINTER_BUTTON_PRIMARY) {
        wsap_editor_view *aev = wsap_ide_active_editor(ide);
        if (aev && aev->syntax && wsap_syntax_lang(aev->syntax) == WSAP_LANG_PYTHON) {
            wsap_modals_open(ide, WSAP_MODAL_PYTHON_VENVS);
        } else {
            wsap_dispatch_action(ide, WSAP_ACT_LANGUAGE_SELECTOR_TOGGLE, NULL);
        }
        return true;
    }
    return false;
}

static bool status_lsp_event_cb(wui_tk_widget *widget, const wui_tk_ui_event *ev, void *ud)
{
    (void)widget;
    if (ev->kind != WUI_TK_EVENT_POINTER || ev->data.pointer.kind != WUI_TK_POINTER_PRESS ||
        ev->data.pointer.button != WUI_TK_POINTER_BUTTON_PRIMARY) return false;
    wsap_dispatch_action(ud, WSAP_ACT_LANGUAGE_SERVERS_CONFIGURE, NULL);
    return true;
}

static void enable_large_file_editing(void *data)
{
    wsap_ide *ide = data;
    wsap_tab *tab = wsap_ide_active_tab(ide);
    if (!tab || tab->id != ide->large_file_edit_id || !tab->editor ||
        !editor_document_large_file(tab->editor->doc)) return;
    if (!editor_document_enable_editing(tab->editor->doc)) {
        wsap_ide_show_toast(ide, "Could not create an editable buffer. The snapshot is still open.", NULL);
        return;
    }
    sync_large_file_mode(ide, tab);
    wsap_editor_view_notify_change(tab->editor);
    wsap_ide_refresh_git_for_active(ide);
}

void wsap_ide_offer_large_file_editing(wsap_ide *ide)
{
    wsap_tab *tab = wsap_ide_active_tab(ide);
    if (!tab || !tab->editor || !editor_document_large_file(tab->editor->doc)) return;
    ide->large_file_edit_id = tab->id;
    wsap_modals_confirm_action(ide, "Enable editing?",
        "Loading the full file for editing can take time and use more memory.",
        "Enable Editing", enable_large_file_editing, ide);
}

static bool status_wrap_event_cb(wui_tk_widget *widget, const wui_tk_ui_event *ev, void *ud)
{
    (void)widget;
    wsap_ide *ide = ud;
    if (!ide || !ev || ev->kind != WUI_TK_EVENT_POINTER) return false;
    const wui_tk_pointer_event *p = &ev->data.pointer;
    if (p->kind == WUI_TK_POINTER_PRESS && p->button == WUI_TK_POINTER_BUTTON_PRIMARY) {
        wsap_editor_view *view = wsap_ide_active_editor(ide);
        bool large = view && editor_document_large_file(view->doc);
        wsap_dispatch_action(ide, large ? WSAP_ACT_EDITOR_ENABLE_LARGE_FILE_EDITING :
                                          WSAP_ACT_EDITOR_TOGGLE_SOFT_WRAP, NULL);
        return true;
    }
    return false;
}

static bool status_vim_event_cb(wui_tk_widget *widget, const wui_tk_ui_event *ev, void *ud)
{
    (void)widget;
    wsap_ide *ide = ud;
    if (!ide || !ev || ev->kind != WUI_TK_EVENT_POINTER) return false;
    const wui_tk_pointer_event *p = &ev->data.pointer;
    if (p->kind == WUI_TK_POINTER_PRESS && p->button == WUI_TK_POINTER_BUTTON_PRIMARY) {
        ide->settings.vim_mode = !ide->settings.vim_mode;
        wsap_ide_sync_settings(ide);
        wsap_ide_show_toast(ide, ide->settings.vim_mode ? "Vim mode enabled" : "Vim mode disabled", NULL);
        return true;
    }
    return false;
}

static bool status_theme_event_cb(wui_tk_widget *widget, const wui_tk_ui_event *ev, void *ud)
{
    (void)widget;
    wsap_ide *ide = ud;
    if (!ide || !ev || ev->kind != WUI_TK_EVENT_POINTER) return false;
    const wui_tk_pointer_event *p = &ev->data.pointer;
    if (p->kind == WUI_TK_POINTER_PRESS && p->button == WUI_TK_POINTER_BUTTON_PRIMARY) {
        wsap_modals_open(ide, WSAP_MODAL_THEMES);
        return true;
    }
    return false;
}

static wui_tk_widget *add_status_item(wui_tk_widget *bar, const char *text,
                                      const char *tooltip, wui_tk_event_fn cb,
                                      wsap_ide *ide, wui_tk_label **out_lbl)
{
    wui_tk_widget *item = wui_tk_row_new(bar);
    if (!item) return NULL;
    wui_tk_widget_set_class(item, "ide-status-item");
    if (tooltip && tooltip[0]) wui_tk_widget_set_tooltip(item, tooltip);
    if (cb) wui_tk_widget_set_event_handler(item, cb, ide);
    wui_tk_label *lbl = wui_tk_label_new(item, text);
    if (out_lbl) *out_lbl = lbl;
    return item;
}

static bool status_left_event_cb(wui_tk_widget *widget, const wui_tk_ui_event *ev, void *ud)
{
    (void)widget;
    wsap_ide *ide = ud;
    if (!ide || !ev || ev->kind != WUI_TK_EVENT_POINTER) return false;
    const wui_tk_pointer_event *p = &ev->data.pointer;
    if (p->kind == WUI_TK_POINTER_PRESS && p->button == WUI_TK_POINTER_BUTTON_PRIMARY) {
        wsap_dispatch_action(ide, WSAP_ACT_DIAGNOSTICS_DEPLOY, NULL);
        return true;
    }
    return false;
}

void wsap_dock_bind_root(wsap_ide *ide, wui_tk_widget *root)
{
    wui_tk_widget_set_action_handler(root, root_action_cb, ide);
    wui_tk_widget_set_event_handler(root, root_event_cb, ide);
    wui_tk_widget_set_key_capture(root, root_key_capture_cb, ide);
}

void wsap_ide_build_ui(wsap_ide *ide)
{
    if (!ide) return;
    sync_font_session(ide);
    wui_tk_widget *root = wui_tk_column_new(NULL);
    wui_tk_widget_set_class(root, "ide-root");
    wsap_dock_bind_root(ide, root);
    ide->ui_root = root;

    wsap_ide_build_titlebar(ide);

    ide->body = layout_widget(root, &DOCK_LAYOUT_OPS, ide, "ide-body");
    if (!ide->body) return;

    ide->dock_left = wui_tk_row_new(ide->body);
    wui_tk_widget_set_class(ide->dock_left, "ide-dock-left");
    ide->dock_left_body = wui_tk_column_new(ide->dock_left);
    wui_tk_widget_set_class(ide->dock_left_body, "ide-pane-content");
    ide->sash_left = make_sash(ide, ide->dock_left, "ide-sash-left", WSAP_DOCK_LEFT);

    ide->center_area = layout_widget(ide->body, &DOCK_LAYOUT_OPS, ide, "ide-center");
    if (!ide->center_area) return;

    ide->dock_top = wui_tk_column_new(ide->center_area);
    wui_tk_widget_set_class(ide->dock_top, "ide-dock-bottom");
    ide->dock_top_body = wui_tk_column_new(ide->dock_top);
    wui_tk_widget_set_class(ide->dock_top_body, "ide-pane-content");
    make_sash(ide, ide->dock_top, "ide-sash-top", WSAP_DOCK_TOP);

    ide->panes_host = wui_tk_row_new(ide->center_area);
    wui_tk_widget_set_class(ide->panes_host, "ide-panes");

    ide->dock_bottom = wui_tk_column_new(ide->center_area);
    wui_tk_widget_set_class(ide->dock_bottom, "ide-dock-bottom");
    ide->sash_bottom = make_sash(ide, ide->dock_bottom, "ide-sash-bottom", WSAP_DOCK_BOTTOM);
    ide->dock_bottom_body = wui_tk_column_new(ide->dock_bottom);
    wui_tk_widget_set_class(ide->dock_bottom_body, "ide-pane-content");

    ide->dock_right = wui_tk_row_new(ide->body);
    wui_tk_widget_set_class(ide->dock_right, "ide-dock-right");
    ide->sash_right = make_sash(ide, ide->dock_right, "ide-sash-right", WSAP_DOCK_RIGHT);
    ide->dock_right_body = wui_tk_column_new(ide->dock_right);
    wui_tk_widget_set_class(ide->dock_right_body, "ide-pane-content");

    /* Compact single-row status bar. */
    ide->statusbar = wui_tk_row_new(root);
    wui_tk_widget_set_class(ide->statusbar, "ide-statusbar");
    wsap_recording_build_status(ide);
    ide->status_left = wui_tk_row_new(ide->statusbar);
    wui_tk_widget_set_class(ide->status_left, "ide-status-left");
    wui_tk_widget_set_event_handler(ide->status_left, status_left_event_cb, ide);
    build_status_left(ide);
    wui_tk_button *term = wui_tk_button_new(ide->statusbar, "Toggle Terminal Panel");
    wsap_icon_set_button(ide->icon_cache, term, WSAP_ICON_FILE_TERMINAL);
    wui_tk_button_set_action_id(term, WSAP_ACT_TERMINAL_PANEL_TOGGLE);
    ide->status_term_btn = wui_tk_button_widget(term);
    wui_tk_widget *sp = wui_tk_row_new(ide->statusbar);
    wui_tk_widget_set_class(sp, "ide-status-spacer");
    ide->status_pos_btn = add_status_item(ide->statusbar, "Ln 1, Col 1",
                                          "Go to Line/Column", status_pos_event_cb,
                                          ide, &ide->status_pos_lbl);
    wui_tk_widget_set_class(wui_tk_label_widget(ide->status_pos_lbl), "ide-status-position");
    wui_tk_label_set_align(ide->status_pos_lbl, WUI_TK_LABEL_RIGHT);
    ide->status_cursors_btn = add_status_item(ide->statusbar, "",
                                              "Active Cursors", NULL,
                                              ide, &ide->status_cursors_lbl);
    ide->status_indent_btn = add_status_item(ide->statusbar, "Spaces: 4",
                                             "Change Indentation", status_indent_event_cb,
                                             ide, &ide->status_indent_lbl);
    ide->status_enc_btn = add_status_item(ide->statusbar, "UTF-8",
                                          "Select Encoding", status_enc_event_cb,
                                          ide, &ide->status_enc_lbl);
    ide->status_eol_btn = add_status_item(ide->statusbar, "LF",
                                          "Toggle Line Ending (LF/CRLF)", status_eol_event_cb,
                                          ide, &ide->status_eol_lbl);
    ide->status_lsp_btn = add_status_item(ide->statusbar, "", "", status_lsp_event_cb, ide, &ide->status_lsp_lbl);
    ide->status_lang_btn = add_status_item(ide->statusbar, "Plain Text",
                                           "Select Language / Python Environment",
                                           status_lang_event_cb, ide, &ide->status_lang_lbl);
    ide->status_wrap_btn = add_status_item(ide->statusbar, "NoWrap",
                                           "Toggle Soft Wrap", status_wrap_event_cb,
                                           ide, &ide->status_wrap_lbl);
    ide->status_vim_btn = add_status_item(ide->statusbar, "Vim",
                                          "Toggle Vim Mode", status_vim_event_cb,
                                          ide, &ide->status_vim_lbl);
    ide->status_theme_btn = add_status_item(ide->statusbar, "One Dark",
                                            "Select Theme", status_theme_event_cb,
                                            ide, &ide->status_right);

    /* Floating overlays are mounted via wui_tk_surface_add_overlay() so they never reflow ide-root. */
    wsap_modals_build_overlays(ide);

    ide->dock_anim_host = wsap_dock_anim_create(ide, -1);

    dev_overlay_widget *dov = calloc(1u, sizeof(*dov));
    if (dov) {
        wui_tk_widget_init(&dov->widget, &DEV_OVERLAY_OPS, NULL);
        dov->widget.impl.owns_storage = true;
        wui_tk_widget_set_pointer_transparent(&dov->widget, true);
        wui_tk_widget_set_accessibility_ignored(&dov->widget, true);
        dov->ide = ide;
        ide->dev_overlay_host = &dov->widget;
    }

    wsap_ide_rebuild_panes(ide);
    apply_dock_layout(ide, true, false);
    wsap_ide_update_title(ide);
    wsap_ide_update_statusbar(ide);
}
