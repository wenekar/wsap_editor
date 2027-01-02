#define _POSIX_C_SOURCE 200809L

#include "ui/panels.h"

#include <ctype.h>
#include <errno.h>
#ifdef _WIN32
#include "platform/win32/shell.h"
#else
#include <fnmatch.h>
#endif
#include <limits.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <wui_tk/custom.h>
#include <wui_tk/unicode.h>
#include "ui/icons/icons.h"

#include "editor/annotations.h"
#include "editor/document.h"
#include "editor/file.h"
#include "editor/multicursor.h"
#include "editor/position.h"
#include "editor/syntax.h"
#include "editor/text.h"
#include "ide/python/pytest.h"
#include "ui/preview/call.h"
#include "ui/debug.h"
#include "ui/dispatch.h"
#include "ui/dnd.h"
#include "ui/docking/docking.h"
#include "ui/font/picker.h"
#include "ui/git/history.h"
#include "ui/modals.h"
#include "ui/python/console.h"
#include "ui/python/python.h"
#include "ui/recording/controls.h"
#include "ui/scrollbar.h"
#include "ui/text_fit.h"

#define WSAP_MAX_SEARCH_HITS        5000u
#define WSAP_OUTLINE_MAX            256u
#define WSAP_KEYMAP_BATCH           256u
#define WSAP_MAX_DIAG_CARDS         256u
#define WSAP_MAX_DIAG_TAB_CARDS     512u
#define WSAP_MAX_GIT_SECTION_ROWS   256u
#define WSAP_MAX_GIT_HUNKS          64u
#define WSAP_MAX_DEBUG_ROWS         256u

/* --- Generic widget and navigation helpers --- */

static void copy_str(char *dst, size_t cap, const char *src)
{
    if (!dst || cap == 0u) {
        return;
    }
    if (!src) {
        dst[0] = '\0';
        return;
    }
    size_t n = strlen(src);
    if (n >= cap) {
        n = cap - 1u;
    }
    memcpy(dst, src, n);
    dst[n] = '\0';
}

static bool has_ext_ci(const char *path, const char *ext)
{
    if (!path || !ext) {
        return false;
    }
    size_t pl = strlen(path);
    size_t el = strlen(ext);
    if (pl < el) {
        return false;
    }
    return strcasecmp(path + pl - el, ext) == 0;
}

static const char *basename_of(const char *path)
{
    if (!path || !path[0]) {
        return "(unnamed)";
    }
    const char *s = strrchr(path, '/');
    return (s && s[1]) ? s + 1 : path;
}

static void join_abs_path(char *dst, size_t cap, const char *base, const char *rel)
{
    if (!dst || cap == 0u) {
        return;
    }
    dst[0] = '\0';
    if (!base || !base[0] || !rel || !rel[0]) {
        return;
    }
    size_t blen = strlen(base);
    while (blen > 1u && base[blen - 1u] == '/') {
        blen--;
    }
    while (*rel == '/') {
        rel++;
    }
    size_t rlen = strlen(rel);
    if (rlen == 0u) {
        return;
    }
    bool root_base = (blen == 1u && base[0] == '/');
    size_t prefix = root_base ? 1u : blen + 1u;
    if (prefix >= cap || rlen >= cap - prefix) {
        return;
    }
    if (root_base) {
        dst[0] = '/';
    } else {
        memcpy(dst, base, blen);
        dst[blen] = '/';
    }
    memcpy(dst + prefix, rel, rlen);
    dst[prefix + rlen] = '\0';
}

static void begin_panel_drag(wsap_ide *ide, wui_tk_widget *widget,
                             wsap_dnd_payload *payload, wui_tk_vec2i press)
{
    wui_tk_rect2i bounds = wui_tk_widget_bounds(widget);
    float scale = wui_tk_widget_scale(widget);
    payload->grab = (wui_tk_vec2f){ press.x / scale, press.y / scale };
    wui_tk_vec2i origin = wsap_dock_main_point(ide, widget, (wui_tk_vec2i){ bounds.x, bounds.y });
    bounds.x = origin.x;
    bounds.y = origin.y;
    wsap_dnd_begin_candidate(ide->dnd, payload, wsap_dock_main_point(ide, widget, press), bounds);
}

static bool begin_file_dnd_candidate(wsap_ide *ide, wui_tk_widget *widget,
                                     const char *path, const char *label,
                                     bool is_dir, bool is_expanded,
                                     wui_tk_vec2i press_pos)
{
    if (!ide || !ide->dnd || !widget || !path || !path[0]) {
        return false;
    }
    wsap_dnd_payload payload = { 0 };
    payload.kind = is_dir ? WSAP_DND_DIR : WSAP_DND_FILE;
    payload.is_dir = is_dir;
    copy_str(payload.path, sizeof(payload.path), path);
    copy_str(payload.label, sizeof(payload.label),
             (label && label[0]) ? label : basename_of(path));
    if (is_dir) {
        payload.icon_id = is_expanded ? WSAP_ICON_FOLDER_OPEN : WSAP_ICON_FOLDER;
    } else {
        wsap_icon_id ic = WSAP_ICON_FILE;
        wui_tk_color col = { 0 };
        wsap_icon_for_file(ide->theme, path, &ic, &col);
        payload.icon_id = ic;
    }
    begin_panel_drag(ide, widget, &payload, press_pos);
    return true;
}

static bool finish_dnd_candidate_event(wsap_ide *ide, wui_tk_widget *widget,
                                       const wui_tk_ui_event *ev,
                                       bool *pressed, bool *started_dnd,
                                       bool *out_clicked)
{
    *out_clicked = false;
    if (!ide || !widget || !ev || !pressed || !started_dnd) {
        return false;
    }
    if (ev->kind == WUI_TK_EVENT_CAPTURE_LOST) {
        *pressed = false;
        *started_dnd = false;
        if (ide->dnd && wsap_dnd_is_tracking(ide->dnd) && !wsap_dnd_is_active(ide->dnd)) {
            wsap_dnd_cancel(ide->dnd, ev->time_ms);
        }
        return false;
    }
    if (ev->kind != WUI_TK_EVENT_POINTER) {
        return false;
    }
    const wui_tk_pointer_event *p = &ev->data.pointer;
    /* Let motion bubble to ui_root so the workspace drag controller owns threshold promotion. */
    if (p->kind == WUI_TK_POINTER_MOTION) {
        return false;
    }
    if (p->kind == WUI_TK_POINTER_RELEASE && p->button == WUI_TK_POINTER_BUTTON_PRIMARY) {
        if (!*pressed) {
            return false;
        }
        bool had_dnd = *started_dnd;
        *pressed = false;
        *started_dnd = false;
        wui_tk_widget_release_pointer(widget);
        bool was_tracking = ide->dnd && wsap_dnd_is_tracking(ide->dnd);
        if (ide->dnd && wsap_dnd_pointer_release(ide->dnd, wsap_dock_main_point(ide, widget, p->pos), ev->time_ms)) {
            return true;
        }
        /* Suppress the click if Escape or another cancel cleared tracking before release. */
        if (had_dnd && !was_tracking) {
            return true;
        }
        *out_clicked = true;
        return true;
    }
    return false;
}

static bool is_descendant(const wui_tk_widget *ancestor, const wui_tk_widget *w)
{
    for (const wui_tk_widget *cur = w; cur != NULL; cur = cur->parent) {
        if (cur == ancestor) {
            return true;
        }
    }
    return false;
}

static void detach_dock_terms_in(wsap_ide *ide, const wui_tk_widget *scope)
{
    if (!ide || !scope) {
        return;
    }
    for (size_t i = 0u; i < ide->dock_term_count; i++) {
        wsap_terminal_view *v = ide->dock_terms[i].view;
        if (v && v->widget.parent && is_descendant(scope, &v->widget)) {
            wui_tk_widget_remove_child(v->widget.parent, &v->widget);
        }
        wsap_terminal_view *sv = ide->dock_terms[i].split_view;
        if (sv && sv->widget.parent && is_descendant(scope, &sv->widget)) {
            wui_tk_widget_remove_child(sv->widget.parent, &sv->widget);
        }
    }
    if (ide->dock_term_view && ide->dock_term_view->widget.parent &&
        is_descendant(scope, &ide->dock_term_view->widget)) {
        wui_tk_widget_remove_child(ide->dock_term_view->widget.parent,
                                   &ide->dock_term_view->widget);
    }
}

static void clear_stale_dock_refs(wsap_ide *ide, const wui_tk_widget *scope)
{
    if (!ide || !scope) {
        return;
    }
    if (ide->dock_left_list && is_descendant(scope, ide->dock_left_list)) {
        ide->dock_left_list = NULL;
    }
    if (ide->dock_search_input &&
        is_descendant(scope, wui_tk_input_widget(ide->dock_search_input))) {
        ide->dock_search_input = NULL;
    }
    if (ide->dock_commit_input &&
        is_descendant(scope, wui_tk_input_widget(ide->dock_commit_input))) {
        ide->dock_commit_input = NULL;
    }
    if (ide->dock_history_input &&
        is_descendant(scope, wui_tk_input_widget(ide->dock_history_input))) {
        ide->dock_history_input = NULL;
    }
    if (ide->dock_git_change && is_descendant(scope, ide->dock_git_change)) {
        ide->dock_git_change = NULL;
    }
    if (ide->dock_git_commit && is_descendant(scope, ide->dock_git_commit)) {
        ide->dock_git_commit = NULL;
    }
    if (ide->dock_test_input &&
        is_descendant(scope, wui_tk_input_widget(ide->dock_test_input))) {
        ide->dock_test_input = NULL;
    }
    if (ide->dock_watch_input &&
        is_descendant(scope, wui_tk_input_widget(ide->dock_watch_input))) {
        ide->dock_watch_input = NULL;
    }
    if (ide->dock_console_input &&
        is_descendant(scope, wui_tk_input_widget(ide->dock_console_input))) {
        ide->dock_console_input = NULL;
    }
}

void wsap_panels_rebuild_for(wsap_ide *ide, wsap_dock_panel_id panel_id)
{
    int dock = wsap_ide_dock_of_panel(ide, panel_id);
    if (dock >= 0 && ide->dock_active_panel[dock] == panel_id)
        wsap_panels_rebuild_slot(ide, dock);
}

static void assign_left_list(wsap_ide *ide, wui_tk_widget *list, wsap_dock_panel_id owner)
{
    if (!ide) {
        return;
    }
    if (owner == WSAP_PANEL_FILES) {
        ide->dock_left_list = list;
        return;
    }
    int fd = wsap_ide_dock_of_panel(ide, WSAP_PANEL_FILES);
    if (fd >= 0 && fd < WSAP_DOCK_CAP &&
        ide->dock_active_panel[fd] == WSAP_PANEL_FILES &&
        ide->dock_left_list != NULL) {
        return;
    }
    ide->dock_left_list = list;
}

static wui_tk_widget *find_scroll_list_in(wui_tk_widget *root)
{
    if (!root) {
        return NULL;
    }
    if (root->impl.style_class && strstr(root->impl.style_class, "ide-scroll-list")) {
        return root;
    }
    for (wui_tk_widget *c = root->first_child; c; c = c->next_sibling) {
        wui_tk_widget *hit = find_scroll_list_in(c);
        if (hit) {
            return hit;
        }
    }
    return NULL;
}

static float absf_val(float v)
{
    return v < 0.0f ? -v : v;
}

typedef struct dock_anim_slot {
    wsap_tab_strip_state tabs;
    uint64_t outline_tab_id;
    size_t active_idx;
    bool has_active;
    bool has_prev;
    int active_panel;
    int32_t last_x;
    int32_t last_w;
} dock_anim_slot;

#define WSAP_CALL_ITEMS_MAX 8u
#define WSAP_CALL_EDGES_MAX 128u
#define WSAP_CALL_RAW_MAX   4096u
#define WSAP_CALL_PATH_MAX  PATH_MAX

typedef struct call_hier_item {
    char name[96];
    char detail[128];
    char path[WSAP_CALL_PATH_MAX];
    uint32_t line_0;
    uint32_t col_utf16_0;
} call_hier_item;

typedef struct call_hier_root_item {
    call_hier_item item;
    char raw_json[WSAP_CALL_RAW_MAX];
} call_hier_root_item;

/* The active outline owns the symbols. Each tab retains only the user's choices. */
struct wsap_outline_state {
    uint64_t selected;
    uint64_t collapsed[WSAP_OUTLINE_MAX];
    size_t collapsed_count;
    wui_tk_vec2f scroll;
};

static struct wsap_outline_state *outline_state(wsap_tab *tab)
{
    if (!tab->outline) tab->outline = calloc(1, sizeof(*tab->outline));
    return tab->outline;
}

typedef struct outline_cache {
    uint64_t tab_id;
    char path[PATH_MAX];
    enum wsap_lang lang;
    wsap_lsp_doc_request request;
    bool from_lsp;
    size_t count;
    struct wsap_symbol entries[WSAP_OUTLINE_MAX];
    uint64_t keys[WSAP_OUTLINE_MAX];
    char *paths[WSAP_OUTLINE_MAX];
} outline_cache;

static void clear_outline(outline_cache *cache)
{
    for (size_t i = 0; i < cache->count; ++i) free(cache->paths[i]);
    *cache = (outline_cache){0};
}

typedef struct panel_async_ticker panel_async_ticker;

typedef enum settings_category {
    SETTINGS_APPEARANCE, SETTINGS_EDITOR, SETTINGS_LAYOUT, SETTINGS_LANGUAGE, SETTINGS_SECURITY,
    SETTINGS_COUNT
} settings_category;

typedef enum setting_switch {
    SET_DARK_MODE, SET_SOFT_TABS, SET_SOFT_WRAP, SET_HINTS, SET_FORMAT, SET_LSP, SET_TRUST,
    SET_LEFT_DOCK, SET_RIGHT_DOCK, SET_BOTTOM_DOCK, SET_FPS, SET_VIM, SET_MINIMAP, SET_SSD,
    SET_GUIDES, SET_SHORTCUTS, SET_VSYNC, SET_SWITCH_COUNT
} setting_switch;

typedef enum setting_step {
    STEP_UI_FONT, STEP_BUFFER_FONT, STEP_TERMINAL_FONT, STEP_TAB_SIZE,
    STEP_LEFT_DOCK, STEP_RIGHT_DOCK, STEP_BOTTOM_DOCK, STEP_GUIDE, STEP_ACTIVE_GUIDE,
    STEP_COUNT
} setting_step;

static const wsap_modal_kind font_kinds[] = {
    [STEP_UI_FONT] = WSAP_MODAL_UI_FONT,
    [STEP_BUFFER_FONT] = WSAP_MODAL_BUFFER_FONT,
    [STEP_TERMINAL_FONT] = WSAP_MODAL_TERMINAL_FONT,
};

/* One language server in the Settings tab. */
struct server_row {
    struct settings_view *view;
    const char *name;
    wui_tk_widget *entry; /* Holds the row, and the form below it. */
    wui_tk_label *status;
    wui_tk_button *restart, *configure;
};

/* The settings of one server. Closing hides the form, and opening it for
 * another server replaces it. */
struct server_form {
    wui_tk_widget *root;
    struct server_row *row;
    wui_tk_input *path, *args, *env;
    wui_tk_label *error;
    uint32_t revision;
    bool open;
};

enum { SERVER_ROW_MAX = 16 };

typedef struct settings_controls {
    struct server_row servers[SERVER_ROW_MAX];
    size_t server_count;
    struct server_form server_form;
    struct {
        wui_tk_toggle *toggle;
        bool *value;
    } switches[SET_SWITCH_COUNT];
    wui_tk_label *steps[STEP_COUNT];
    wui_tk_button *fonts[STEP_TERMINAL_FONT + 1], *font_sizes[STEP_TERMINAL_FONT + 1];
    wui_tk_button *theme, *icons;
    wui_tk_widget *line_numbers, *whitespaces, *guide_colors, *guide_background, *vim_style;
    wui_tk_widget *hinting, *antialiasing;
    wui_tk_label *venv, *fps_summary;
    wui_tk_button *fps_arrow;
    wui_tk_widget *list, *fps_options;
    wui_tk_widget *fps_presets;
    wui_tk_toggle *metrics[32];
    size_t metric_count;
} settings_controls;

typedef struct settings_view {
    struct settings_view *next;
    struct panel_extra_state *owner;
    wsap_ide *ide;
    wui_tk_widget *root, *nav, *items[SETTINGS_COUNT], *body;
    wui_tk_label *title, *subtitle;
    wui_tk_widget *last_focus;
    settings_category category;
    wui_tk_vec2f scroll[SETTINGS_COUNT];
    bool collapsed[SETTINGS_COUNT];
    bool fps_expanded;
    settings_controls controls;
} settings_view;

typedef struct keymap_row {
    struct keymap_row *next;
    struct keymap_view *view;
    wui_tk_widget *widget;
    wui_tk_label *keys, *action;
    size_t index;
} keymap_row;

typedef struct keymap_view {
    struct keymap_view *next;
    struct panel_extra_state *owner;
    wsap_ide *ide;
    wui_tk_widget *root, *list, *rows_box, *more, *conflicts, *last_focus;
    wui_tk_label *summary;
    wui_tk_input *filter;
    keymap_row *rows, *active;
    size_t selected, limit;
    bool conflicts_only;
} keymap_view;

enum dock_field {
    FIELD_QUERY, FIELD_REPLACE, FIELD_INCLUDE, FIELD_EXCLUDE, FIELD_COMMIT,
    FIELD_HISTORY, FIELD_WATCH, FIELD_EVALUATE, FIELD_PYTHON, FIELD_TESTS, FIELD_COUNT,
};

typedef struct git_draft {
    struct git_draft *next;
    char *workdir;
    wui_tk_input *input;
} git_draft;

typedef struct git_discard_target {
    char rel[PATH_MAX], path[PATH_MAX];
    uint64_t file_stamp, patch_hash;
    size_t hunk_idx;
    bool untracked, is_hunk, advance;
} git_discard_target;

typedef struct diagnostic_menu {
    wsap_ide *ide;
    uint32_t line, column;
    const char *path;
    char message[];
} diagnostic_menu;

/* The UI thread owns the batch once a search finishes. Views share the
 * immutable paths and previews, even while the sidebar starts a new query. */
typedef struct search_batch {
    wsap_project_search_hit *hits;
    size_t count, refs;
} search_batch;

typedef struct test_filter {
    size_t *rows;
    size_t count, capacity, scanned, position;
} test_filter;

typedef struct panel_extra_state {
    wsap_ide *ide;
    wsap_tab_strip_state terminal_tabs;
    wui_tk_widget *terminal_strip;
    size_t terminal_index;
    int32_t terminal_scroll;
    float terminal_remainder;
    panel_async_ticker *ticker;
    wui_tk_input *inputs[FIELD_COUNT];
    test_filter tests;
    wui_tk_widget *test_reveal;
    size_t last_revealed_test;
    char *project_menu_path;

    /* Only the submitted query owns results. Filter inputs narrow that set. */
    char *submitted_query;
    search_batch *batch;
    char *replace_fields[FIELD_EXCLUDE + 1];
    uint8_t search_group_collapsed[WSAP_MAX_SEARCH_HITS];
    wsap_search_job *search_job;
    uint64_t search_gen;
    bool search_running;
    bool open_results_on_finish;
    bool search_cancelling;
    bool search_cancelled;
    bool search_truncated;
    bool search_replace_open;
    bool marker_search;
    wsap_search_options before_markers;
    wui_tk_button *preserve_button;

    /* Git panel async remote job, collapsible sections, inline hunks, and pending discard payload. */
    wsap_git_async_job *git_job;
    bool git_sec_collapsed[3];
    size_t git_sec_display_limit[3];
    char git_selected_rel[PATH_MAX];
    size_t git_position, git_visible;
    int git_section;
    wsap_action_id git_move;
    char git_expanded_rel[PATH_MAX];
    bool git_expanded_staged;
    bool git_expanded_valid;
    git_discard_target discard;
    git_draft *drafts, *active_draft;
    char git_prompt_head[65];
    char *history_path;
    wui_tk_widget *history_rows, *history_copy;
    wui_tk_label *history_count;

    /* Diagnostics panel progressive display limit. */
    size_t diag_display_limit;
    char diag_limit_path[PATH_MAX];
    diagnostic_menu *diag_menu; /* Owned by the panel only without a native window. */

    /* Debug Console virtual log follow-tail state. */
    bool console_follow_bottom[2];

    outline_cache outline;
    uint64_t outline_due_ms;

    /* Call Hierarchy prepared items and fetched incoming/outgoing call edges. */
    bool ch_loading;
    bool ch_queried;
    char ch_error[192];
    call_hier_root_item ch_roots[WSAP_CALL_ITEMS_MAX];
    size_t ch_root_count;
    size_t ch_root_idx;
    call_hier_item ch_edges[WSAP_CALL_EDGES_MAX];
    size_t ch_edge_count;
    bool ch_edges_incoming;
    int64_t ch_req_id;
    uint64_t ch_session_id;

    /* Debug panel collapsible variables section and drill-down stack. */
    bool debug_vars_sec_collapsed;
    int64_t debug_parent_stack[8];
    size_t debug_parent_depth;

    /* Settings collapsible navigation categories and Performance Overlay accordion state. */
    settings_view *settings_views;
    keymap_view *keymap_views;
} panel_extra_state;

struct panel_async_ticker {
    wui_tk_widget widget;
    panel_extra_state *ps;
};

struct wsap_panel_state {
    panel_extra_state extra;
    dock_anim_slot dock_anim[WSAP_DOCK_CAP];
    dock_anim_slot dock_anim_fallback;
    int project_pitch;
    float project_scale;
};

static dock_anim_slot *dock_anim_slot_for(const wsap_ide *ide, int dock)
{
    if (!ide || !ide->panel_state) {
        return NULL;
    }
    if (dock >= 0 && dock < WSAP_DOCK_CAP) {
        return &ide->panel_state->dock_anim[dock];
    }
    return &ide->panel_state->dock_anim_fallback;
}

static panel_extra_state *panel_extra_for(const wsap_ide *ide)
{
    if (!ide || !ide->panel_state) {
        return NULL;
    }
    return &ide->panel_state->extra;
}

static wui_tk_input **dock_input_slot(panel_extra_state *ps, enum dock_field field)
{
    return field == FIELD_COMMIT && ps->active_draft ? &ps->active_draft->input : &ps->inputs[field];
}

static void forget_dock_input(wui_tk_widget *widget, void *ud)
{
    (void)widget;
    *(wui_tk_input **)ud = NULL;
}

void wsap_panels_sync_tab_strip(wsap_tab_strip_state *state, wui_tk_widget *active)
{
    if (!state || !active || !active->parent) return;
    wui_tk_widget *strip = active->parent;
    wui_tk_rect2i bar = wui_tk_widget_bounds(strip);
    wui_tk_rect2i chip = wui_tk_widget_bounds(active);
    if (bar.width <= 0 || chip.width <= 0) return;
    /* The content coordinate stays constant through manual scrolling. */
    int32_t end = wui_tk_sat_i32((int64_t)chip.x + chip.width - bar.x +
                                  wui_tk_widget_scroll_offset(strip).x);
    if (state->width != bar.width || state->active_end != end || state->reveal) {
        state->width = bar.width;
        state->active_end = end;
        state->reveal = false;
        wui_tk_widget_scroll_into_view(active);
    }
}

wui_tk_widget *wsap_panels_terminal_strip(const wsap_ide *ide)
{
    panel_extra_state *ps = panel_extra_for(ide);
    return ps ? ps->terminal_strip : NULL;
}

void wsap_panels_sync_dock_tab_bars(wsap_ide *ide)
{
    panel_extra_state *ps = panel_extra_for(ide);
    if (!ps) return;
    for (int dock = 0; dock < WSAP_DOCK_CAP; ++dock) {
        if (!wsap_dock_is_open(ide, dock)) continue;
        dock_anim_slot *slot = dock_anim_slot_for(ide, dock);
        wui_tk_widget *body = wsap_dock_body_for(ide, dock);
        if (!body || !wui_tk_widget_surface(body) || !slot || !slot->has_active) continue;
        wui_tk_widget *tab = wui_tk_widget_child_at(body->first_child, slot->active_idx);
        wsap_panels_sync_tab_strip(&slot->tabs, tab);
        if (slot->active_panel == WSAP_PANEL_TESTS && ps->test_reveal) {
            wui_tk_widget_scroll_into_view(ps->test_reveal);
            ps->test_reveal = NULL;
            ps->last_revealed_test = ide->test_selected;
        }
        if (slot->active_panel == WSAP_PANEL_TERMINAL && ps->terminal_strip) {
            tab = wui_tk_widget_child_at(ps->terminal_strip, ide->dock_term_active);
            wsap_panels_sync_tab_strip(&ps->terminal_tabs, tab);
        }
    }
}

static bool dock_focus_cb(wui_tk_widget *widget, const wui_tk_ui_event *event, void *ud)
{
    if (event->kind == WUI_TK_EVENT_FOCUS_IN) wsap_ide_record_dock_focus(ud, widget);
    return false;
}

wui_tk_widget *wsap_panels_focused_input(wsap_ide *ide, wui_tk_widget *body)
{
    panel_extra_state *ps = panel_extra_for(ide);
    if (!ps || !body) return NULL;
    wui_tk_widget *focused = wui_tk_surface_focused(wui_tk_widget_surface(body));
    if (!focused || !is_descendant(body, focused)) return NULL;
    for (int i = 0; i < FIELD_COUNT; ++i)
        if (wui_tk_input_widget(*dock_input_slot(ps, i)) == focused) return focused;
    return NULL;
}

/* Panel refreshes replace the result list. The input retains its selection,
 * draft, and undo history even when a panel moves to a different dock. */
static wui_tk_input *mount_dock_input(wsap_ide *ide, wui_tk_widget *row, enum dock_field id,
                                      const char *placeholder)
{
    panel_extra_state *ps = panel_extra_for(ide);
    if (!ps || !row) return NULL;
    wui_tk_input **input = dock_input_slot(ps, id);
    if (*input) {
        if (!wui_tk_widget_add_child(row, wui_tk_input_widget(*input))) return NULL;
    } else {
        *input = wui_tk_input_new(row, "");
        if (!*input) return NULL;
        wui_tk_input_set_placeholder(*input, placeholder);
        wui_tk_widget_set_event_handler(wui_tk_input_widget(*input), dock_focus_cb, ide);
        wui_tk_widget_set_destroy_observer(wui_tk_input_widget(*input), forget_dock_input, input);
    }
    return *input;
}

static wui_tk_widget *detach_dock_inputs(wsap_ide *ide, wui_tk_widget *body)
{
    panel_extra_state *ps = panel_extra_for(ide);
    if (!ps) return NULL;
    wui_tk_widget *focused = NULL;
    for (int i = 0; i < FIELD_COUNT; ++i) {
        wui_tk_widget *w = wui_tk_input_widget(*dock_input_slot(ps, i));
        if (!w || !is_descendant(body, w)) continue;
        if (wui_tk_widget_has_focus(w)) focused = w;
        wui_tk_widget_remove_child(w->parent, w);
    }
    return focused;
}

static void panel_extra_destroy_jobs(panel_extra_state *ps)
{
    if (!ps) {
        return;
    }
    if (ps->search_job) {
        wsap_search_job_destroy(ps->search_job);
        ps->search_job = NULL;
    }
    wsap_git_async_destroy(ps->git_job);
    ps->git_job = NULL;
    ps->search_running = false;
    ps->search_cancelling = false;
}

static void clear_pending_replace(panel_extra_state *ps)
{
    for (int i = FIELD_REPLACE; i <= FIELD_EXCLUDE; ++i) {
        free(ps->replace_fields[i]);
        ps->replace_fields[i] = NULL;
    }
}

static void release_search_batch(search_batch *batch)
{
    if (!batch || --batch->refs) return;
    wsap_search_project_hits_free(batch->hits, batch->count);
    free(batch);
}

static void clear_project_hits(panel_extra_state *ps)
{
    wsap_ide *ide = ps->ide;
    if (ps->batch) release_search_batch(ps->batch);
    else wsap_search_project_hits_free(ide->project_hits, ide->project_hit_count);
    ps->batch = NULL;
    ide->project_hits = NULL;
    ide->project_hit_count = 0;
}

static void panel_extra_release(panel_extra_state *ps)
{
    if (!ps) {
        return;
    }
    for (int i = 0; i < FIELD_COUNT; ++i) {
        if (ps->inputs[i]) wui_tk_widget_destroy(wui_tk_input_widget(ps->inputs[i]));
    }
    while (ps->drafts) {
        git_draft *draft = ps->drafts;
        ps->drafts = draft->next;
        if (draft->input) wui_tk_widget_destroy(wui_tk_input_widget(draft->input));
        free(draft->workdir);
        free(draft);
    }
    for (settings_view *view = ps->settings_views; view; view = view->next) view->owner = NULL;
    for (keymap_view *view = ps->keymap_views; view; view = view->next) view->owner = NULL;
    if (ps->ticker) {
        panel_async_ticker *t = ps->ticker;
        t->ps = NULL;
        ps->ticker = NULL;
        wui_tk_widget *tw = &t->widget;
        if (tw->impl.surface) {
            wui_tk_surface_remove_overlay(tw->impl.surface, tw);
        }
        wui_tk_widget_destroy(tw);
    }
    panel_extra_destroy_jobs(ps);
    free(ps->history_path);
    free(ps->diag_menu);
    free(ps->project_menu_path);
    free(ps->tests.rows);
    clear_outline(&ps->outline);
    free(ps->submitted_query);
    clear_project_hits(ps);
    clear_pending_replace(ps);
}

bool wsap_panels_init(wsap_ide *ide)
{
    if (!ide) {
        return false;
    }
    if (ide->panel_state) {
        return true;
    }
    struct wsap_panel_state *state = calloc(1u, sizeof(*state));
    if (!state) {
        return false;
    }
    state->extra.ide = ide;
    ide->project_search_expand_all = true;
    state->extra.console_follow_bottom[0] = state->extra.console_follow_bottom[1] = true;
    state->extra.diag_display_limit = WSAP_MAX_DIAG_CARDS;
    for (int i = 0; i < 3; i++) {
        state->extra.git_sec_display_limit[i] = WSAP_MAX_GIT_SECTION_ROWS;
    }
    ide->panel_state = state;
    return true;
}

void wsap_panels_cleanup(wsap_ide *ide)
{
    if (!ide || !ide->panel_state) {
        return;
    }
    struct wsap_panel_state *state = ide->panel_state;
    ide->panel_state = NULL;
    ide->dock_python_input = NULL;
    ide->dock_test_input = NULL;
    panel_extra_release(&state->extra);
    free(state);
}

static bool harvest_search_job(wsap_ide *ide, panel_extra_state *ps, bool rebuild)
{
    if (!ps || !ps->search_job || !wsap_search_job_is_done(ps->search_job)) {
        return false;
    }
    wsap_search_job_result res = { 0 };
    (void)wsap_search_job_finish(ps->search_job, &res);
    ps->search_job = NULL;
    ps->search_running = false;
    ps->search_cancelling = false;
    if (res.generation != ps->search_gen) {
        wsap_search_project_hits_free(res.hits, res.count);
        return false;
    }
    if (res.cancelled) {
        wsap_search_project_hits_free(res.hits, res.count);
        ps->open_results_on_finish = false;
        ps->search_cancelled = true;
        if (rebuild) {
            wsap_panels_rebuild_for(ide, WSAP_PANEL_SEARCH);
        }
        return true;
    }
    ps->search_cancelled = false;
    clear_project_hits(ps);
    ide->project_hits = res.hits;
    ide->project_hit_count = res.count;
    ps->search_truncated = res.truncated;
    uint8_t def_collapsed = ide->project_search_expand_all ? 0u : 1u;
    memset(ps->search_group_collapsed, def_collapsed, sizeof(ps->search_group_collapsed));
    if (!res.ok && res.error[0]) {
        ps->open_results_on_finish = false;
        wsap_ide_show_toast(ide, res.error, NULL);
    }
    if (rebuild) {
        wsap_panels_rebuild_for(ide, WSAP_PANEL_SEARCH);
    }
    return true;
}

static const char *git_async_op_label(wsap_git_async_op op)
{
    switch (op) {
    case WSAP_GIT_ASYNC_FETCH: return "Git fetch";
    case WSAP_GIT_ASYNC_PULL: return "Git pull";
    case WSAP_GIT_ASYNC_PULL_REBASE: return "Git pull --rebase";
    case WSAP_GIT_ASYNC_PUSH: return "Git push";
    case WSAP_GIT_ASYNC_FORCE_PUSH: return "Git force push";
    default: return "Git sync";
    }
}

static const char *git_async_op_busy(wsap_git_async_op op)
{
    switch (op) {
    case WSAP_GIT_ASYNC_FETCH: return "Fetching...";
    case WSAP_GIT_ASYNC_PULL: return "Pulling...";
    case WSAP_GIT_ASYNC_PULL_REBASE: return "Pulling (--rebase)...";
    case WSAP_GIT_ASYNC_PUSH: return "Pushing...";
    case WSAP_GIT_ASYNC_FORCE_PUSH: return "Force pushing...";
    default: return "Running Git command...";
    }
}

static void finish_git_job(wsap_ide *ide, panel_extra_state *ps)
{
    wsap_git_async_result result = { 0 };
    if (!wsap_git_async_finish(ps->git_job, &result)) return;
    ps->git_job = NULL;
    const char *label = git_async_op_label(result.op);
    char message[320];
    if (result.err == WSAP_GIT_OK && result.sync.exit_code == 0) {
        snprintf(message, sizeof(message), "%s succeeded", label);
    } else if (result.error[0]) {
        snprintf(message, sizeof(message), "%s failed: %s", label, result.error);
    } else {
        snprintf(message, sizeof(message), "%s failed (exit %d)", label, result.sync.exit_code);
    }
    wsap_git_sync_result_free(&result.sync);
    wsap_ide_show_toast(ide, message, NULL);
    wsap_panels_git_refresh(ide, WSAP_ACT_NONE);
}

static uint64_t panel_ticker_tick(wui_tk_widget *widget, uint64_t now_ms)
{
    panel_async_ticker *t = widget ? widget->userdata : NULL;
    if (!t || !t->ps || !t->ps->ide) {
        return 0u;
    }
    panel_extra_state *ps = t->ps;
    wsap_ide *ide = ps->ide;
    (void)harvest_search_job(ide, ps, true);
    if (ps->open_results_on_finish && !ps->search_running) {
        ps->open_results_on_finish = false;
        if (ide->modal_kind == WSAP_MODAL_NONE && ide->focus_part == WSAP_FOCUS_SEARCH_PANEL)
            wsap_panels_open_search_results(ide);
    }
    if (ps->git_job && wsap_git_async_is_done(ps->git_job)) finish_git_job(ide, ps);
    if (ps->outline_due_ms == UINT64_MAX) ps->outline_due_ms = now_ms + 150u;
    if (ps->outline_due_ms && ps->outline_due_ms <= now_ms) {
        ps->outline_due_ms = 0;
        wsap_panels_rebuild_for(ide, WSAP_PANEL_OUTLINE);
    }
    if (ps->search_job || ps->git_job) {
        if (!ps->outline_due_ms || now_ms + 30u < ps->outline_due_ms) return now_ms + 30u;
    }
    return ps->outline_due_ms;
}

static void panel_ticker_destroy(wui_tk_widget *widget)
{
    panel_async_ticker *t = widget ? widget->userdata : NULL;
    if (!t || !t->ps) {
        return;
    }
    panel_extra_state *ps = t->ps;
    panel_extra_destroy_jobs(ps);
    ps->ticker = NULL;
}

static wui_tk_vec2f panel_ticker_measure(const wui_tk_widget *widget, wui_tk_constraintsf c)
{
    (void)widget;
    (void)c;
    return (wui_tk_vec2f){ 0, 0 };
}

static const wui_tk_widget_ops WSAP_PANEL_TICKER_OPS = {
    .name = "wsap_panel_async_ticker",
    .measure = panel_ticker_measure,
    .tick = panel_ticker_tick,
    .destroy = panel_ticker_destroy,
};

static void wake_panel_async_ticker(wsap_ide *ide, panel_extra_state *ps)
{
    if (!ide || !ps) return;
    wui_tk_surface *surf = wui_tk_widget_surface(ide->ui_root);
    if (!surf) {
        return;
    }
    /* Mount the ticker as a surface overlay so dock rebuilds never destroy it mid-tick. */
    if (!ps->ticker) {
        panel_async_ticker *t = calloc(1u, sizeof(*t));
        if (!t) {
            return;
        }
        t->ps = ps;
        wui_tk_widget_init(&t->widget, &WSAP_PANEL_TICKER_OPS, t);
        t->widget.impl.owns_storage = true;
        wui_tk_widget_set_pointer_transparent(&t->widget, true);
        wui_tk_widget_set_fixed_size(&t->widget, (wui_tk_vec2i){ 0, 0 });
        if (!wui_tk_surface_add_overlay(surf, &t->widget)) {
            wui_tk_widget_destroy(&t->widget);
            return;
        }
        ps->ticker = t;
    }
    wui_tk_surface_request_frame(surf);
}

static const char *rel_path_from_roots(const wsap_ide *ide, const char *path)
{
    return wsap_project_relative_path(ide->project, path, basename_of(path));
}

/* Parse each field once per result set. A second NUL ends the list. */
static char *search_globs(const char *input)
{
    char *list = malloc(strlen(input) + 2);
    if (!list) return NULL;
    char *next = list;
    while (*input) {
        input += strspn(input, " \t,;");
        size_t length = strcspn(input, ",;");
        const char *start = input;
        input += length;
        while (length && (start[length - 1] == ' ' || start[length - 1] == '\t')) --length;
        if (length) {
            memcpy(next, start, length);
            next += length;
            *next++ = '\0';
        }
    }
    *next = '\0';
    return list;
}

static bool match_glob_list(const char *patterns, const wsap_ide *ide, const char *path)
{
    const char *rel = rel_path_from_roots(ide, path);
    const char *base = basename_of(path);
    for (const char *p = patterns; *p; p += strlen(p) + 1)
#ifdef _WIN32
        if (wsap_win_match(p, rel) || wsap_win_match(p, base) || wsap_win_match(p, path)) return true;
#else
        if (!fnmatch(p, rel, 0) || !fnmatch(p, base, 0) || !fnmatch(p, path, 0)) return true;
#endif

    return false;
}

static void open_file_utf16(wsap_ide *ide, const char *path,
                            uint32_t line_0, uint32_t col_utf16_0)
{
    if (!ide || !path || !path[0]) return;
    bool floating = wsap_is_float(ide->focused_dock);
    wsap_ide_open_lsp_location(ide, path, (wsap_lsp_position){ line_0, col_utf16_0 });
    if (floating) wsap_dock_raise(ide, -1);
}

static wsap_icon_id dock_panel_icon(wsap_dock_panel_id panel_id)
{
    switch (panel_id) {
    case WSAP_PANEL_FILES:          return WSAP_ICON_FOLDER;
    case WSAP_PANEL_SEARCH:         return WSAP_ICON_SEARCH;
    case WSAP_PANEL_GIT:            return WSAP_ICON_SOURCE_CONTROL;
    case WSAP_PANEL_OUTLINE:        return WSAP_ICON_OUTLINE;
    case WSAP_PANEL_ROOTS:          return WSAP_ICON_ROOTS;
    case WSAP_PANEL_PROBLEMS:       return WSAP_ICON_PROBLEMS;
    case WSAP_PANEL_TERMINAL:       return WSAP_ICON_FILE_TERMINAL;
    case WSAP_PANEL_DEBUG:          return WSAP_ICON_DEBUG;
    case WSAP_PANEL_TESTS:          return WSAP_ICON_BEAKER;
    case WSAP_PANEL_PYTHON:         return WSAP_ICON_FILE_PYTHON;
    case WSAP_PANEL_CONSOLE:        return WSAP_ICON_CONSOLE;
    case WSAP_PANEL_DIAGNOSTICS:    return WSAP_ICON_DIAGNOSTICS;
    case WSAP_PANEL_CALL_HIERARCHY: return WSAP_ICON_CALL_HIERARCHY;
    default:                        return WSAP_ICON_NONE;
    }
}

typedef struct dock_tab_indicator {
    wui_tk_widget widget;
    wsap_ide *ide;
    int dock;
    size_t active_idx;
    int32_t prev_x;
    int32_t prev_w;
    bool has_prev;
    bool anim_pending;
    bool anim_running;
    bool fade_pending;
    bool fade_running;
    wui_tk_scalar_anim x_anim;
    wui_tk_scalar_anim w_anim;
    wui_tk_scalar_anim fade_anim;
    uint32_t now_ms;
} dock_tab_indicator;

static wui_tk_vec2f dock_ind_measure(const wui_tk_widget *widget, wui_tk_constraintsf c)
{
    (void)widget;
    float w = c.max.x > 0 && isfinite(c.max.x) ? c.max.x : 0;
    return (wui_tk_vec2f){ w, 2 };
}

static void dock_ind_style_changed(wui_tk_widget *widget)
{
    if (!widget) {
        return;
    }
    widget->style.flex_shrink = 0.0f;
    widget->style.has_flags |= WUI_TK_CSS_HAS_FLEX_SHRINK;
}

static bool dock_ind_target_rect(const dock_tab_indicator *ind, int32_t *out_x, int32_t *out_w)
{
    if (!ind || !ind->widget.parent) {
        return false;
    }
    wui_tk_widget *hdr = ind->widget.parent->first_child;
    if (!hdr) {
        return false;
    }
    wui_tk_widget *tab = wui_tk_widget_child_at(hdr, ind->active_idx);
    if (!tab) {
        return false;
    }
    wui_tk_rect2i tb = wui_tk_widget_bounds(tab);
    wui_tk_rect2i ib = wui_tk_widget_bounds(&ind->widget);
    if (tb.width <= 0 || ib.width <= 0) {
        return false;
    }
    *out_x = tb.x - ib.x;
    *out_w = tb.width;
    return true;
}

static uint64_t dock_ind_tick(wui_tk_widget *widget, uint64_t now_ms)
{
    dock_tab_indicator *ind = widget ? widget->userdata : NULL;
    if (!ind) {
        return 0u;
    }
    for (const wui_tk_widget *p = widget; p; p = p->parent) {
        if (wui_tk_widget_is_hidden(p)) {
            /* Clear pending transitions while hidden so collapsed docks never spin idle ticks. */
            ind->anim_pending = false;
            ind->anim_running = false;
            wsap_dock_set_tab_fade(ind->ide, ind->dock, 0.0f);
            ind->fade_pending = false;
            ind->fade_running = false;
            return 0u;
        }
    }
    uint32_t t_ms = (uint32_t)now_ms;
    ind->now_ms = t_ms;
    dock_anim_slot *slot = dock_anim_slot_for(ind->ide, ind->dock);
    if (!slot) {
        return 0u;
    }

    if (ind->fade_pending) {
        wui_tk_scalar_anim_retarget(&ind->fade_anim, 0.25f, t_ms, 0u, WUI_TK_EASING_LINEAR);
        wui_tk_scalar_anim_retarget(&ind->fade_anim, 1.0f, t_ms, 140u, WUI_TK_EASING_OUT_EXPO);
        ind->fade_pending = false;
        ind->fade_running = true;
    }
    if (ind->fade_running) {
        float alpha = wui_tk_scalar_anim_sample(&ind->fade_anim, t_ms);
        ind->fade_running = wui_tk_scalar_anim_is_active(&ind->fade_anim, t_ms);
        wsap_dock_set_tab_fade(ind->ide, ind->dock, ind->fade_running ? 1.0f - alpha : 0.0f);
    }

    int32_t tx = 0;
    int32_t tw = 0;
    bool have_target = dock_ind_target_rect(ind, &tx, &tw);
    if (ind->anim_pending && have_target) {
        if (ind->has_prev && ind->prev_w > 0 &&
            (absf_val((float)(ind->prev_x - tx)) > 0.5f ||
             absf_val((float)(ind->prev_w - tw)) > 0.5f)) {
            wui_tk_scalar_anim_retarget(&ind->x_anim, (float)ind->prev_x, t_ms, 0u,
                                        WUI_TK_EASING_LINEAR);
            wui_tk_scalar_anim_retarget(&ind->x_anim, (float)tx, t_ms, 220u,
                                        WUI_TK_EASING_IN_OUT_CUBIC);
            wui_tk_scalar_anim_retarget(&ind->w_anim, (float)ind->prev_w, t_ms, 0u,
                                        WUI_TK_EASING_LINEAR);
            wui_tk_scalar_anim_retarget(&ind->w_anim, (float)tw, t_ms, 220u,
                                        WUI_TK_EASING_IN_OUT_CUBIC);
            ind->anim_running = true;
        } else {
            ind->anim_running = false;
            slot->last_x = tx;
            slot->last_w = tw;
            slot->has_prev = true;
        }
        ind->anim_pending = false;
        wui_tk_widget_invalidate_flags(&ind->widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
    } else if (!ind->anim_running && have_target) {
        slot->last_x = tx;
        slot->last_w = tw;
        slot->has_prev = true;
    }

    bool glide_active = false;
    if (ind->anim_running) {
        float cx = wui_tk_scalar_anim_sample(&ind->x_anim, t_ms);
        float cw = wui_tk_scalar_anim_sample(&ind->w_anim, t_ms);
        slot->last_x = (int32_t)(cx + (cx >= 0.0f ? 0.5f : -0.5f));
        slot->last_w = (int32_t)(cw + 0.5f);
        slot->has_prev = true;
        wui_tk_widget_invalidate_flags(&ind->widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
        if (wui_tk_scalar_anim_is_active(&ind->x_anim, t_ms) ||
            wui_tk_scalar_anim_is_active(&ind->w_anim, t_ms)) {
            glide_active = true;
        } else {
            if (have_target) {
                slot->last_x = tx;
                slot->last_w = tw;
            }
            ind->anim_running = false;
        }
    }

    if (glide_active || ind->fade_running || ind->anim_pending) {
        return now_ms;
    }
    return 0u;
}

static void dock_ind_paint(const wui_tk_widget *widget, wui_tk_paint_context *paint)
{
    const dock_tab_indicator *ind = widget ? widget->userdata : NULL;
    if (!ind || !paint) {
        return;
    }
    wui_tk_rect2i lb = wui_tk_paint_bounds(paint);
    if (lb.width <= 0 || lb.height <= 0) {
        return;
    }
    int32_t rx = 0;
    int32_t rw = 0;
    bool valid = false;
    if (ind->anim_running) {
        float cx = wui_tk_scalar_anim_sample(&ind->x_anim, ind->now_ms);
        float cw = wui_tk_scalar_anim_sample(&ind->w_anim, ind->now_ms);
        rx = (int32_t)(cx + (cx >= 0.0f ? 0.5f : -0.5f));
        rw = (int32_t)(cw + 0.5f);
        valid = rw > 0;
    } else if (ind->anim_pending && ind->has_prev && ind->prev_w > 0) {
        rx = ind->prev_x;
        rw = ind->prev_w;
        valid = true;
    } else if (dock_ind_target_rect(ind, &rx, &rw)) {
        dock_anim_slot *slot = dock_anim_slot_for(ind->ide, ind->dock);
        if (slot) {
            slot->last_x = rx;
            slot->last_w = rw;
            slot->has_prev = true;
        }
        valid = true;
    }
    if (!valid || rw <= 0) {
        return;
    }
    if (rx < 0) {
        rw += rx;
        rx = 0;
    }
    if (rx + rw > lb.width) {
        rw = lb.width - rx;
    }
    if (rw <= 0) {
        return;
    }
    wui_tk_color accent = (ind->ide && ind->ide->theme)
        ? ind->ide->theme->accent
        : wui_tk_rgb(97, 175, 239);
    wui_tk_paint_rect(paint, (wui_tk_rect2i){ rx, 0, rw, lb.height }, accent);
}

static const wui_tk_widget_ops WSAP_DOCK_INDICATOR_OPS = {
    .name = "wsap_dock_tab_indicator",
    .measure = dock_ind_measure,
    .style_changed = dock_ind_style_changed,
    .tick = dock_ind_tick,
    .paint_px = dock_ind_paint,
};

static dock_tab_indicator *add_dock_tab_indicator(wsap_ide *ide, wui_tk_widget *parent,
                                                  int dock, size_t active_idx,
                                                  const dock_anim_slot *slot,
                                                  bool active_changed,
                                                  bool should_fade)
{
    dock_tab_indicator *ind = calloc(1u, sizeof(*ind));
    if (!ind) {
        return NULL;
    }
    ind->ide = ide;
    ind->dock = dock;
    ind->active_idx = active_idx;
    ind->has_prev = slot->has_prev;
    ind->prev_x = slot->last_x;
    ind->prev_w = slot->last_w;
    ind->anim_pending = (slot->has_prev && active_changed);
    ind->fade_pending = should_fade;
    wui_tk_widget_init(&ind->widget, &WSAP_DOCK_INDICATOR_OPS, ind);
    /* Let wui_tk_widget_destroy() retire and free ind after dispatch completes. */
    ind->widget.impl.owns_storage = true;
    wui_tk_widget_set_pointer_transparent(&ind->widget, true);
    wui_tk_widget_set_fixed_size(&ind->widget, (wui_tk_vec2i){ 0, 2 });
    ind->widget.style.flex_shrink = 0.0f;
    ind->widget.style.has_flags |= WUI_TK_CSS_HAS_FLEX_SHRINK;
    if (!wui_tk_widget_add_child(parent, &ind->widget)) {
        wui_tk_widget_destroy(&ind->widget);
        return NULL;
    }
    return ind;
}

static wui_tk_button *add_btn(wui_tk_widget *parent, const char *text,
                              const char *cls, wui_tk_button_click_fn fn,
                              void *ud, uintptr_t tag)
{
    wui_tk_button *b = wui_tk_button_new(parent, text);
    if (!b) {
        return NULL;
    }
    wui_tk_widget *bw = wui_tk_button_widget(b);
    if (cls) {
        wui_tk_widget_set_class(bw, cls);
    }
    bw->userdata = (void *)tag;
    if (fn) {
        wui_tk_button_on_click(b, fn, ud);
    }
    return b;
}

static wui_tk_button *add_svg_btn(wsap_ide *ide, wui_tk_widget *parent, const char *label,
                                  wsap_icon_id icon, const char *cls,
                                  const char *tooltip, wui_tk_button_click_fn fn,
                                  void *ud, uintptr_t tag)
{
    wui_tk_button *b = add_btn(parent, label, cls ? cls : "ide-icon-btn",
                               fn, ud, tag);
    if (!b) {
        return NULL;
    }
    wsap_icon_set_button(ide->icon_cache, b, icon);
    if (tooltip && tooltip[0] && (!label || strcmp(tooltip, label))) {
        wui_tk_widget_set_tooltip(wui_tk_button_widget(b), tooltip);
    }
    return b;
}

static wui_tk_button *add_dock_tab_icon(wsap_ide *ide, wui_tk_widget *parent, wsap_icon_id icon,
                                        const char *label, bool active)
{
    const char *cls = active ? "ide-icon-btn ide-dock-tab-icon active"
                             : "ide-icon-btn ide-dock-tab-icon";
    wui_tk_button *b = add_svg_btn(ide, parent, label, icon, cls, NULL, NULL, NULL, 0u);
    if (b) wui_tk_widget_set_pointer_transparent(wui_tk_button_widget(b), true);
    return b;
}

static void add_empty_state(wui_tk_widget *parent, const char *msg)
{
    wui_tk_widget *box = wui_tk_column_new(parent);
    if (!box) {
        return;
    }
    wui_tk_widget_set_class(box, "ide-empty-state ide-empty-text");
    /* Stretch and center the label so opening a dock from zero width does not trap wrapping at 0 px. */
    wui_tk_label *lbl = wui_tk_label_new(box, msg);
    if (lbl) {
        wui_tk_label_set_align(lbl, WUI_TK_LABEL_CENTER);
        wui_tk_widget_set_class(wui_tk_label_widget(lbl), "label ide-empty-label");
    }
}

static void add_section_title(wui_tk_widget *parent, const char *title)
{
    wui_tk_label *lbl = wui_tk_label_new(parent, title);
    if (lbl) {
        wui_tk_widget_set_class(wui_tk_label_widget(lbl), "ide-section-title");
    }
}

static void dispatch_btn_cb(wui_tk_button *btn, void *ud)
{
    wsap_ide *ide = ud;
    wsap_action_id id = (wsap_action_id)(uintptr_t)wui_tk_button_widget(btn)->userdata;
    wsap_dispatch_action(ide, id, NULL);
}

/* --- Left dock tab switching and panels --- */

typedef struct dock_header_tab_ctx {
    wsap_ide *ide;
    wsap_dock_panel_id panel_id;
    int src_dock;
    float scroll_remainder;
    bool pressed;
    bool started_dnd;
} dock_header_tab_ctx;

typedef struct dock_close_ctx {
    wsap_ide *ide;
    int dock;
} dock_close_ctx;

static void free_ud_cb(wui_tk_widget *widget, void *ud)
{
    (void)widget;
    free(ud);
}

static bool dock_header_tab_event_cb(wui_tk_widget *widget, const wui_tk_ui_event *ev, void *ud)
{
    dock_header_tab_ctx *ctx = ud;
    if (!ctx || !ctx->ide || !ev) return false;
    wsap_ide *ide = ctx->ide;
    int dock = ctx->src_dock;
    bool group = ctx->panel_id == WSAP_PANEL_COUNT;
    if (group && wsap_tabbar_scroll_event(widget, ev, &ctx->scroll_remainder)) return true;
    wsap_dock_panel_id panel = group ? ide->dock_active_panel[dock] : ctx->panel_id;
    if (ev->kind == WUI_TK_EVENT_POINTER) {
        const wui_tk_pointer_event *p = &ev->data.pointer;
        if (p->kind == WUI_TK_POINTER_PRESS && p->button == WUI_TK_POINTER_BUTTON_PRIMARY) {
            if (p->clicks == 2) {
                wsap_ide_toggle_float(ide, panel, group);
                return true;
            }
            ctx->pressed = true;
            ctx->started_dnd = ide->dnd != NULL;
            if (ide->dnd) {
                wsap_dnd_payload payload = {
                    .kind = WSAP_DND_DOCK_PANEL,
                    .dock_panel_id = panel,
                    .src_dock = dock,
                    .whole_group = group,
                    .dock_area = wui_tk_widget_bounds(ide->body),
                    .suppress_snap = (p->mods & WUI_TK_UI_MOD_CTRL) != 0,
                    .icon_id = dock_panel_icon(panel),
                };
                if (group && ide->dock_panel_count[dock] > 1u) {
                    snprintf(payload.label, sizeof(payload.label), "%s + %zu",
                             wsap_dock_panel_title(panel), ide->dock_panel_count[dock] - 1u);
                } else {
                    copy_str(payload.label, sizeof(payload.label), wsap_dock_panel_title(panel));
                }
                begin_panel_drag(ide, widget, &payload, p->pos);
            }
            wui_tk_widget_capture_pointer(widget);
            return true;
        }
    }
    bool clicked = false;
    if (!finish_dnd_candidate_event(ide, widget, ev, &ctx->pressed, &ctx->started_dnd, &clicked)) {
        return false;
    }
    if (clicked && !group) wsap_ide_focus_dock_panel(ide, panel);
    return true;
}

void wsap_dock_bind_handle(wsap_ide *ide, wui_tk_widget *widget, int slot)
{
    dock_header_tab_ctx *ctx = calloc(1u, sizeof(*ctx));
    if (!ctx) return;
    ctx->ide = ide;
    ctx->src_dock = slot;
    ctx->panel_id = WSAP_PANEL_COUNT;
    wui_tk_widget_set_keeps_press_focus(widget, true);
    wui_tk_widget_set_event_handler(widget, dock_header_tab_event_cb, ctx);
    wui_tk_widget_set_destroy_observer(widget, free_ud_cb, ctx);
    wui_tk_widget_set_tooltip(widget, "Drag the group or double-click to toggle docking");
}

static void toggle_float_btn_cb(wui_tk_button *btn, void *ud)
{
    wsap_ide *ide = ud;
    int dock = (int)(uintptr_t)wui_tk_button_widget(btn)->userdata;
    wsap_ide_toggle_float(ide, ide->dock_active_panel[dock], true);
}

static void close_dock_btn_cb(wui_tk_button *btn, void *ud)
{
    (void)btn;
    dock_close_ctx *ctx = ud;
    if (!ctx || !ctx->ide) {
        return;
    }
    wsap_ide_close_dock(ctx->ide, ctx->dock);
}

/* Project panel callbacks */

typedef struct panel_action_ctx {
    wsap_ide *ide;
    void (*run)(wsap_ide *ide);
} panel_action_ctx;

static void panel_action_btn_cb(wui_tk_button *btn, void *ud)
{
    (void)btn;
    panel_action_ctx *ctx = ud;
    if (ctx && ctx->ide && ctx->run) {
        ctx->run(ctx->ide);
    }
}

static wui_tk_button *add_panel_action_btn(wui_tk_widget *parent, const char *label,
                                           wsap_icon_id icon, const char *cls,
                                           const char *tooltip, void (*run)(wsap_ide *ide),
                                           wsap_ide *ide)
{
    if (!run) {
        return NULL;
    }
    panel_action_ctx *ctx = calloc(1u, sizeof(*ctx));
    if (!ctx) {
        return NULL;
    }
    ctx->ide = ide;
    ctx->run = run;
    wui_tk_button *b = add_svg_btn(ide, parent, label, icon, cls, tooltip,
                                   panel_action_btn_cb, ctx, 0u);
    if (!b) {
        free(ctx);
        return NULL;
    }
    wui_tk_widget_set_destroy_observer(wui_tk_button_widget(b), free_ud_cb, ctx);
    return b;
}

static void project_refresh_action(wsap_ide *ide)
{
    if (ide->project) {
        wsap_project_refresh(ide->project);
    }
    wsap_panels_rebuild_for(ide, WSAP_PANEL_FILES);
}

static void project_collapse_all_action(wsap_ide *ide)
{
    if (ide->project) {
        wsap_project_collapse_all(ide->project);
    }
    wsap_panels_reset_project_scroll(ide);
    wsap_panels_rebuild_for(ide, WSAP_PANEL_FILES);
}

static void project_close_folder_action(wsap_ide *ide)
{
    const wsap_project_entry *entry = wsap_project_entry_get(ide->project, ide->project_selected);
    if (entry) wsap_ide_close_folder(ide, entry->root_index);
}

static void project_clear_marks_action(wsap_ide *ide)
{
    if (ide->project) {
        wsap_project_clear_marks(ide->project);
    }
    wsap_panels_rebuild_for(ide, WSAP_PANEL_FILES);
}

typedef struct project_row_ctx {
    wsap_ide *ide;
    size_t idx;
    bool pressed;
    bool started_dnd;
} project_row_ctx;

static void set_row_checked(wui_tk_widget *row, bool checked)
{
    unsigned flags = wui_tk_widget_style_pseudo(row);
    if (checked) flags |= WUI_TK_CSS_PSEUDO_CHECKED;
    else flags &= ~WUI_TK_CSS_PSEUDO_CHECKED;
    wui_tk_widget_set_style_pseudo(row, flags);
}

size_t wsap_panels_project_row_index(const wui_tk_widget *row)
{
    const project_row_ctx *ctx = row ? row->impl.event_userdata : NULL;
    return ctx ? ctx->idx : SIZE_MAX;
}

static wui_tk_widget *project_row_at(wui_tk_widget *tree, size_t index)
{
    if (!tree) return NULL;
    size_t first = wsap_panels_project_row_index(tree->first_child);
    return index < first ? NULL : wui_tk_widget_child_at(tree, index - first);
}

void wsap_panels_select_project_row(wsap_ide *ide, size_t index)
{
    if (!ide) return;
    wui_tk_widget *tree = wsap_panels_project_tree(ide);
    size_t previous = ide->project_selected;
    ide->project_selected = index;
    if (!tree || previous == index) return;
    wui_tk_widget *old = project_row_at(tree, previous);
    wui_tk_widget *row = project_row_at(tree, index);
    if (old) set_row_checked(old, false);
    if (row) set_row_checked(row, true);
}

static bool project_row_event_cb(wui_tk_widget *widget, const wui_tk_ui_event *ev, void *ud)
{
    project_row_ctx *ctx = ud;
    if (!ctx || !ctx->ide || !ev) {
        return false;
    }
    wsap_ide *ide = ctx->ide;
    size_t idx = ctx->idx;
    if (ev->kind == WUI_TK_EVENT_POINTER) {
        const wui_tk_pointer_event *p = &ev->data.pointer;
        if (p->kind == WUI_TK_POINTER_PRESS && p->button == WUI_TK_POINTER_BUTTON_SECONDARY) {
            wsap_panels_select_project_row(ide, idx);
            wsap_ide_refocus_dock(ide, wsap_ide_dock_of_panel(ide, WSAP_PANEL_FILES));
            wsap_panels_open_project_context_menu(ide, p->pos);
            return true;
        }
        if (p->kind == WUI_TK_POINTER_PRESS && p->button == WUI_TK_POINTER_BUTTON_PRIMARY) {
            if (!ide->project) return false;
            const wsap_project_entry *e = wsap_project_entry_get(ide->project, idx);
            if (!e) return false;
            ctx->pressed = true;
            ctx->started_dnd = begin_file_dnd_candidate(
                ide, widget, e->path, e->name, e->is_dir, e->is_expanded, p->pos);
            wui_tk_widget_capture_pointer(widget);
            return true;
        }
    }
    bool clicked = false;
    if (!finish_dnd_candidate_event(ide, widget, ev, &ctx->pressed, &ctx->started_dnd, &clicked)) {
        return false;
    }
    if (clicked && ide->project) {
        const wsap_project_entry *e = wsap_project_entry_get(ide->project, idx);
        if (!e) return true;
        wsap_panels_select_project_row(ide, idx);
        ide->focus_part = WSAP_FOCUS_PROJECT_PANEL;
        if (e->is_dir) {
            wsap_project_toggle_expanded(ide->project, idx);
            wsap_panels_rebuild_for(ide, WSAP_PANEL_FILES);
            wsap_ide_refocus_dock(ide, wsap_ide_dock_of_panel(ide, WSAP_PANEL_FILES));
        } else if (e->path) {
            wsap_ide_open_file(ide, e->path, 0u, 0u);
        }
    }
    return true;
}

static const wsap_theme *panel_theme(const wsap_ide *ide)
{
    return (ide && ide->theme) ? ide->theme : wsap_theme_at(0u);
}

static float panel_ui_font_size(const wsap_ide *ide)
{
    if (ide && ide->settings.ui_font_size >= WSAP_MIN_FONT_SIZE &&
        ide->settings.ui_font_size <= WSAP_MAX_UI_FONT_SIZE) {
        return ide->settings.ui_font_size;
    }
    return WSAP_DEFAULT_UI_FONT_SIZE;
}

static float panel_row_height(const wsap_ide *ide)
{
    float fs = panel_ui_font_size(ide);
    float h = ceilf(fs * 1.45f) + 5.0f;
    return h < 24.0f ? 24.0f : h;
}

static float panel_measure_text(const wui_tk_widget *widget, const char *s, size_t len,
                                wui_tk_font_role role, uint32_t weight, float size)
{
    if (!widget || !s || len == 0u) {
        return 0.0f;
    }
    wui_tk_text_spec spec = {
        .family = role == WUI_TK_FONT_MONO ? NULL : widget->style.font_family,
        .role = role, .weight = weight, .size = size,
    };
    return wui_tk_widget_measure_text(widget, spec, wui_tk_str_from(s, len)).x;
}

static void panel_draw_text(wui_tk_canvas *canvas, wui_tk_rect2f box,
                            const char *s, size_t len, wui_tk_font_role role,
                            uint32_t weight, float size, wui_tk_color color)
{
    if (!canvas || !s || len == 0u || box.width <= 0.0f || box.height <= 0.0f) {
        return;
    }
    const wui_tk_widget *widget = canvas->pixels->widget;
    wui_tk_text_spec spec = {
        .family = widget && role != WUI_TK_FONT_MONO ? widget->style.font_family : NULL,
        .role = role, .weight = weight, .size = size,
    };
    (void)wui_tk_canvas_text(canvas, box, wui_tk_str_from(s, len), color, spec);
}

static void panel_draw_icon(wui_tk_canvas *canvas, const wui_tk_widget *widget,
                            const wsap_ide *ide, wsap_icon_id fallback_id,
                            wui_tk_color fallback_col, const char *file_path_for_pack,
                            wui_tk_rect2f rect)
{
    if (!canvas || !widget || !ide || !ide->icon_cache ||
        rect.width <= 0.0f || rect.height <= 0.0f) {
        return;
    }
    float scale = wui_tk_widget_scale(widget);
    wui_tk_rect2i dst = wui_tk_rect_to_px(scale, rect);
    int32_t px = dst.width < dst.height ? dst.width : dst.height;
    if (px < 1) px = 1;
    if (px > 4096) px = 4096;
    uint32_t px_sz = (uint32_t)px;

    wui_tk_image_ref img = { 0 };
    bool ok = false;
    if (file_path_for_pack && file_path_for_pack[0] && ide->icon_pack) {
        const char *svg = wsap_icon_pack_resolve_file(ide->icon_pack, file_path_for_pack);
        if (svg && svg[0]) {
            const wsap_theme *th = panel_theme(ide);
            wui_tk_color tint = th ? th->fg : wui_tk_rgb(200, 206, 214);
            ok = wsap_icon_cache_get_path(ide->icon_cache, svg, tint, px_sz, &img);
        }
    }
    if (!ok) {
        ok = wsap_icon_cache_get(ide->icon_cache, fallback_id, fallback_col, px_sz, &img);
    }
    if (ok) {
        (void)wui_tk_canvas_image(canvas, rect, &img, 255u);
    }
}

static void panel_draw_centered_empty(wui_tk_canvas *canvas, const wui_tk_widget *widget,
                                      wui_tk_rect2f bounds, float fs,
                                      const char *msg, wui_tk_color color)
{
    if (!canvas || !widget || !msg || !msg[0] ||
        bounds.width <= 0.0f || bounds.height <= 0.0f) {
        return;
    }
    size_t len = strlen(msg);
    float tw = panel_measure_text(widget, msg, len, WUI_TK_FONT_REGULAR, 400u, fs);
    float lh = ceilf(fs * 1.4f);
    float x = bounds.x + (bounds.width - tw) * 0.5f;
    float y = bounds.y + (bounds.height - lh) * 0.5f;
    if (x < bounds.x + 12.0f) x = bounds.x + 12.0f;
    if (y < bounds.y + 8.0f) y = bounds.y + 8.0f;
    panel_draw_text(canvas,
                    (wui_tk_rect2f){ x, y, fmaxf(0.0f, bounds.width - (x - bounds.x) - 8.0f), lh },
                    msg, len, WUI_TK_FONT_REGULAR, 400u, fs, color);
}

static size_t sanitize_single_line(const char *src, char *dst, size_t cap)
{
    if (!dst || cap == 0u) {
        return 0u;
    }
    if (!src) {
        dst[0] = '\0';
        return 0u;
    }
    size_t out = 0u;
    for (const char *p = src; *p && *p != '\n' && *p != '\r' && out + 1u < cap; p++) {
        if (*p == '\t') {
            for (int s = 0; s < 4 && out + 1u < cap; s++) {
                dst[out++] = ' ';
            }
        } else {
            dst[out++] = *p;
        }
    }
    dst[out] = '\0';
    return out;
}

static bool panel_virtual_wheel_fallback(wui_tk_widget *widget,
                                         const wui_tk_custom_event *event,
                                         float row_h, float *remainder)
{
    /* When mounted in a surface, let wui_tk_scroll_wheel handle smooth wheel/trackpad
     * scrolling and emit WUI_TK_ACTION_SCROLL. Only handle direct widget dispatch here. */
    if (!widget || widget->impl.surface || !event || !event->raw ||
        event->raw->kind != WUI_TK_EVENT_POINTER ||
        event->raw->data.pointer.kind != WUI_TK_POINTER_SCROLL) {
        return false;
    }
    float step = 3.0f * row_h * wui_tk_widget_scale(widget);
    float dy = wui_tk_scroll_delta_px(&event->raw->data.pointer, wui_tk_vec2f_splat(step)).y;
    if (dy == 0.0f) return false;
    wui_tk_vec2i off = wui_tk_widget_scroll_offset(widget);
    int amount = wui_tk_scroll_accumulate(remainder, dy);
    int next_y = wui_tk_sat_i32((int64_t)off.y + amount);
    if (next_y < 0) next_y = 0;
    if (next_y == 0 && *remainder < 0.0f) *remainder = 0.0f;
    if (next_y != off.y) {
        (void)wui_tk_widget_set_scroll_offset(widget, (wui_tk_vec2i){ off.x, next_y });
    }
    return true;
}

/* Single lightweight widget replacing up to 10 indent-guide + chevron-spacer widgets per tree row. */
typedef struct tree_indent_widget {
    wui_tk_widget widget;
    const wsap_ide *ide;
    uint8_t guides;
    bool chev_spacer;
} tree_indent_widget;

static wui_tk_vec2f tree_indent_measure(const wui_tk_widget *widget, wui_tk_constraintsf c)
{
    (void)c;
    const tree_indent_widget *ti = WUI_TK_CONTAINER_OF(widget, tree_indent_widget, widget);
    float w = (float)((unsigned)ti->guides + (ti->chev_spacer ? 1u : 0u)) * 14.0f;
    return (wui_tk_vec2f){ w, 24.0f };
}

static void tree_indent_style_changed(wui_tk_widget *widget)
{
    if (!widget) {
        return;
    }
    widget->style.flex_shrink = 0.0f;
    widget->style.has_flags |= WUI_TK_CSS_HAS_FLEX_SHRINK;
}

static void tree_indent_paint(const wui_tk_widget *widget, wui_tk_canvas *canvas)
{
    const tree_indent_widget *ti = WUI_TK_CONTAINER_OF(widget, tree_indent_widget, widget);
    if (!canvas || ti->guides == 0u || canvas->bounds.height <= 0.0f) {
        return;
    }
    const wsap_theme *th = panel_theme(ti->ide);
    wui_tk_color col = th ? th->border : wui_tk_rgb(60, 66, 78);
    col.a = (th && !th->dark) ? 0x88u : 0x66u;
    for (uint8_t g = 0u; g < ti->guides; g++) {
        wui_tk_rect2f line = { (float)g * 14.0f, 0.0f, 1.0f, canvas->bounds.height };
        (void)wui_tk_canvas_rect(canvas, line, col);
    }
}

static const wui_tk_widget_ops WSAP_TREE_INDENT_OPS = {
    .name = "wsap_tree_indent",
    .measure = tree_indent_measure,
    .style_changed = tree_indent_style_changed,
    .paint = tree_indent_paint,
};

static void add_tree_indent(const wsap_ide *ide, wui_tk_widget *row,
                            uint32_t guides, bool chev_spacer)
{
    if (!row || (guides == 0u && !chev_spacer)) {
        return;
    }
    tree_indent_widget *ti = calloc(1u, sizeof(*ti));
    if (!ti) {
        return;
    }
    ti->ide = ide;
    ti->guides = (uint8_t)(guides <= 10u ? guides : 10u);
    ti->chev_spacer = chev_spacer;
    wui_tk_widget_init(&ti->widget, &WSAP_TREE_INDENT_OPS, ti);
    ti->widget.impl.owns_storage = true;
    wui_tk_widget_set_pointer_transparent(&ti->widget, true);
    ti->widget.style.flex_shrink = 0.0f;
    ti->widget.style.has_flags |= WUI_TK_CSS_HAS_FLEX_SHRINK;
    if (!wui_tk_widget_add_child(row, &ti->widget)) {
        wui_tk_widget_destroy(&ti->widget);
    }
}

/* O(G * depth + N) hash map indexing git status flags by relative path and ancestor directories. */
typedef struct git_flag_slot {
    const char *key;
    size_t len;
    uint64_t hash;
    uint32_t exact_flags;
    uint32_t child_flags;
    bool used;
    bool has_exact;
} git_flag_slot;

typedef struct git_flag_map {
    git_flag_slot *slots;
    size_t cap;
    size_t count;
    uint32_t root_flags;
} git_flag_map;

static void git_flag_map_free(git_flag_map *map)
{
    if (!map) {
        return;
    }
    free(map->slots);
    *map = (git_flag_map){ 0 };
}

static bool git_flag_map_reserve(git_flag_map *map, size_t min_cap)
{
    size_t ncap = map->cap ? map->cap : 64u;
    while (ncap < min_cap) {
        if (ncap > SIZE_MAX / 2u) {
            return false;
        }
        ncap *= 2u;
    }
    git_flag_slot *ns = calloc(ncap, sizeof(*ns));
    if (!ns) {
        return false;
    }
    size_t mask = ncap - 1u;
    for (size_t i = 0u; i < map->cap; i++) {
        if (!map->slots[i].used) {
            continue;
        }
        size_t pos = (size_t)map->slots[i].hash & mask;
        while (ns[pos].used) {
            pos = (pos + 1u) & mask;
        }
        ns[pos] = map->slots[i];
    }
    free(map->slots);
    map->slots = ns;
    map->cap = ncap;
    return true;
}

static void git_flag_map_insert(git_flag_map *map, const char *key, size_t len,
                                uint32_t flags, bool is_exact)
{
    if (!map || !key || len == 0u) {
        return;
    }
    if ((map->count + 1u) * 2u > map->cap) {
        if (!git_flag_map_reserve(map, map->cap ? map->cap * 2u : 64u)) {
            return;
        }
    }
    uint64_t h = editor_file_hash(key, len);
    size_t mask = map->cap - 1u;
    size_t pos = (size_t)h & mask;
    while (map->slots[pos].used) {
        git_flag_slot *s = &map->slots[pos];
        if (s->hash == h && s->len == len && memcmp(s->key, key, len) == 0) {
            if (is_exact) {
                if (!s->has_exact) {
                    s->exact_flags = flags;
                    s->has_exact = true;
                }
            } else {
                s->child_flags |= flags;
            }
            return;
        }
        pos = (pos + 1u) & mask;
    }
    git_flag_slot *dst = &map->slots[pos];
    dst->key = key;
    dst->len = len;
    dst->hash = h;
    dst->used = true;
    dst->has_exact = is_exact;
    dst->exact_flags = is_exact ? flags : 0u;
    dst->child_flags = is_exact ? 0u : flags;
    map->count++;
}

static void git_flag_map_build(git_flag_map *map,
                               const wsap_git_status_entry *entries, size_t count)
{
    memset(map, 0, sizeof(*map));
    if (!entries || count == 0u) {
        return;
    }
    size_t init_cap = 64u;
    while (init_cap < count * 4u && init_cap < (1u << 20)) {
        init_cap *= 2u;
    }
    if (!git_flag_map_reserve(map, init_cap)) {
        return;
    }
    for (size_t i = 0u; i < count; i++) {
        const char *gp = entries[i].path;
        if (!gp || !gp[0]) {
            continue;
        }
        uint32_t fl = entries[i].status_flags;
        map->root_flags |= fl;
        size_t plen = strlen(gp);
        git_flag_map_insert(map, gp, plen, fl, true);
        for (size_t k = 1u; k < plen; k++) {
            if (gp[k] == '/') {
                git_flag_map_insert(map, gp, k, fl, false);
            }
        }
    }
}

static uint32_t git_flag_map_lookup(const git_flag_map *map,
                                    const char *workdir, size_t wlen,
                                    const char *abs_path, bool is_dir)
{
    if (!map || !map->slots || map->cap == 0u || !workdir || !abs_path) {
        return 0u;
    }
    if (!wlen || strncmp(abs_path, workdir, wlen) != 0) {
        return 0u;
    }
    const char *rel = abs_path + wlen;
    if (*rel && *rel != '/' && workdir[wlen - 1] != '/') return 0u;
    while (*rel == '/') rel++;
    if (!*rel) return is_dir ? map->root_flags : 0u;
    size_t rlen = strlen(rel);
    uint64_t h = editor_file_hash(rel, rlen);
    size_t mask = map->cap - 1u;
    size_t pos = (size_t)h & mask;
    while (map->slots[pos].used) {
        const git_flag_slot *s = &map->slots[pos];
        if (s->hash == h && s->len == rlen && memcmp(s->key, rel, rlen) == 0) {
            if (s->has_exact) {
                return s->exact_flags;
            }
            return is_dir ? s->child_flags : 0u;
        }
        pos = (pos + 1u) & mask;
    }
    return 0u;
}

static const wui_tk_widget_ops PROJECT_ROWS_OPS;

wui_tk_widget *wsap_panels_project_tree(wsap_ide *ide)
{
    if (!ide) return NULL;
    wui_tk_widget *tree = ide->dock_left_list;
    return tree && tree->ops == &PROJECT_ROWS_OPS ? tree : NULL;
}

void wsap_panels_reset_project_scroll(wsap_ide *ide)
{
    if (!ide) return;
    ide->dock_scroll[WSAP_PANEL_FILES] = (wui_tk_vec2i){ 0 };
    wui_tk_widget *tree = wsap_panels_project_tree(ide);
    if (tree) (void)wui_tk_widget_set_scroll_offset(tree, (wui_tk_vec2i){ 0 });
}

static bool add_project_row(wsap_ide *ide, wui_tk_widget *list, wui_tk_widget *before,
                            size_t i, const wsap_project_entry *e, uint32_t gflags)
{
    wui_tk_widget *row = wui_tk_row_new(NULL);
    if (!row) return false;
    project_row_ctx *ctx = calloc(1, sizeof(*ctx));
    if (!ctx || !wui_tk_widget_insert_child(list, row, before)) {
        free(ctx);
        wui_tk_widget_destroy(row);
        return false;
    }
    ctx->ide = ide;
    ctx->idx = i;
    wui_tk_widget_set_event_handler(row, project_row_event_cb, ctx);
    wui_tk_widget_set_destroy_observer(row, free_ud_cb, ctx);
    wui_tk_widget_set_class(row, "ide-tree-row");
    if (i == ide->project_selected) set_row_checked(row, true);
    add_tree_indent(ide, row, e->depth, !e->is_dir);

    const char *lbl_cls = e->is_dir ? "ide-tree-dir" : "ide-tree-label";
    const char *badge_txt = NULL;
    const char *badge_cls = NULL;
    wui_tk_color dir_tint = ide->theme ? ide->theme->fg_muted : wui_tk_rgb(140, 148, 160);
    if (gflags & WSAP_GIT_STATUS_CONFLICTED) {
        lbl_cls = "ide-tree-git-del";
        badge_txt = "!";
        badge_cls = "ide-tree-badge-del ide-tree-status";
        if (ide->theme) dir_tint = ide->theme->git_deleted;
    } else if (e->is_dir) {
        /* Directories prefer modified over deleted so active work does not look like an error. */
        if (gflags & (WSAP_GIT_STATUS_UNSTAGED | WSAP_GIT_STATUS_STAGED)) {
            lbl_cls = "ide-tree-git-mod";
            if (ide->theme) dir_tint = ide->theme->git_modified;
        } else if (gflags & WSAP_GIT_STATUS_UNTRACKED) {
            lbl_cls = "ide-tree-git-add";
            if (ide->theme) dir_tint = ide->theme->git_added;
        } else if (gflags & WSAP_GIT_STATUS_DELETED) {
            lbl_cls = "ide-tree-git-del";
            if (ide->theme) dir_tint = ide->theme->git_deleted;
        }
    } else if (gflags & WSAP_GIT_STATUS_DELETED) {
        lbl_cls = "ide-tree-git-del";
        badge_txt = "D";
        badge_cls = "ide-tree-badge-del ide-tree-status";
    } else if (gflags & (WSAP_GIT_STATUS_UNSTAGED | WSAP_GIT_STATUS_STAGED)) {
        lbl_cls = "ide-tree-git-mod";
        badge_txt = (gflags & WSAP_GIT_STATUS_UNSTAGED) ? "M" : "S";
        badge_cls = "ide-tree-badge-mod ide-tree-status";
    } else if (gflags & WSAP_GIT_STATUS_UNTRACKED) {
        lbl_cls = "ide-tree-git-add";
        badge_txt = "U";
        badge_cls = "ide-tree-badge-add ide-tree-status";
    }

    if (e->is_dir) {
        wui_tk_color chev_col = ide->theme ? ide->theme->fg_muted : wui_tk_rgb(130, 136, 148);
        wsap_icon_add_widget(ide->icon_cache, row,
                             e->is_expanded ? WSAP_ICON_CHEVRON_DOWN_SMALL : WSAP_ICON_CHEVRON_RIGHT_SMALL,
                             chev_col, 12u, "ide-tree-chev");
        wsap_icon_add_folder(ide->icon_cache, ide->theme, row,
                             e->name, e->is_expanded, dir_tint,
                             14u, "ide-tree-icon-slot");
    } else {
        wsap_icon_add_file(ide->icon_cache, ide->theme, row, e->name,
                           14u, "ide-tree-icon-slot");
    }

    wui_tk_label *lbl = wui_tk_label_new(row, e->name ? e->name : "?");
    if (lbl) {
        wui_tk_widget_set_class(wui_tk_label_widget(lbl), lbl_cls);
        wui_tk_label_set_wrap(lbl, WUI_TK_LABEL_CLIP);
    }

    if (e->is_marked) {
        wui_tk_label *mk = wui_tk_label_new(row, "\xe2\x80\xa2");
        if (mk) {
            wui_tk_widget_set_class(wui_tk_label_widget(mk), "ide-tree-badge-mod");
            wui_tk_widget_set_tooltip(wui_tk_label_widget(mk), "Marked");
        }
    }
    if (badge_txt && !e->is_dir) {
        wui_tk_label *bg = wui_tk_label_new(row, badge_txt);
        if (bg) {
            wui_tk_widget_set_class(wui_tk_label_widget(bg), badge_cls);
            wui_tk_label_set_align(bg, WUI_TK_LABEL_CENTER);
        }
    }
    return true;
}

/* Keep a margin of rows above and below the viewport. A scroll inside the
 * margin moves existing widgets without allocating or measuring new ones. */
enum { PROJECT_ROW_BLOCK = 16, PROJECT_SMALL_TREE = 128 };
typedef struct project_rows {
    wui_tk_widget widget;
    wsap_ide *ide;
    size_t count, first, end;
    int pitch, width;
    int layout_x; /* The horizontal scroll offset at the last layout. */
    float scale;
    bool reveal_on_layout;
    uint8_t flags[];
} project_rows;

static bool add_visible_row(project_rows *rows, wui_tk_widget *before, size_t index)
{
    const wsap_project_entry *entry = wsap_project_entry_get(rows->ide->project, index);
    return entry && add_project_row(rows->ide, &rows->widget, before, index, entry, rows->flags[index]);
}

static void prepare_project_rows(wui_tk_widget *widget)
{
    project_rows *rows = WUI_TK_CONTAINER_OF(widget, project_rows, widget);
    /* A scroll moves all children, but the status stays at the edge of the panel. */
    if (wui_tk_widget_scroll_offset(widget).x != rows->layout_x)
        wui_tk_widget_invalidate_flags(widget, WUI_TK_WIDGET_INVALIDATE_LAYOUT);
    if (rows->count <= PROJECT_SMALL_TREE) return;
    wui_tk_surface *surface = wui_tk_widget_surface(widget);
    float scale = wui_tk_surface_scale(surface).dpi_scale;
    int minimum = wui_tk_max_i32(1, wui_tk_px(scale, 24));
    int previous = rows->pitch ? rows->pitch : minimum;
    int height = wui_tk_max_i32(0, wui_tk_surface_viewport(surface).y);
    int scroll_y = wui_tk_max_i32(0, wui_tk_widget_scroll_offset(widget).y);
    size_t visible = (size_t)(height / minimum) + 2;
    size_t top = (size_t)(scroll_y / previous);
    if (rows->reveal_on_layout) top = rows->ide->project_selected;
    size_t max_top = rows->count > visible ? rows->count - visible : 0;
    if (top > max_top) top = max_top;
    size_t block = top / PROJECT_ROW_BLOCK * PROJECT_ROW_BLOCK;
    size_t first = block > PROJECT_ROW_BLOCK ? block - PROJECT_ROW_BLOCK : 0;
    if (rows->reveal_on_layout && first + visible > rows->ide->project_selected) {
        size_t index = rows->ide->project_selected;
        first = index > visible ? index - visible : 0;
    }
    size_t end = block + visible + 2 * PROJECT_ROW_BLOCK;
    if (end > rows->count) end = rows->count;
    if (rows->first == first && rows->end == end) return;

    while (rows->first < rows->end && rows->first < first) {
        wui_tk_widget_destroy(widget->first_child);
        ++rows->first;
    }
    while (rows->end > rows->first && rows->end > end) {
        wui_tk_widget_destroy(widget->last_child);
        --rows->end;
    }
    if (rows->first == rows->end) rows->first = rows->end = first;
    while (rows->first > first && add_visible_row(rows, widget->first_child, rows->first - 1))
        --rows->first;
    while (rows->end < end && add_visible_row(rows, NULL, rows->end))
        ++rows->end;
}

static wui_tk_vec2i measure_project_rows(const wui_tk_widget *widget, wui_tk_constraints limits)
{
    (void)widget;
    return limits.min;
}

static int project_row_top(const wui_tk_widget *widget, size_t index, int pitch)
{
    return wui_tk_sat_i32((int64_t)index * pitch + wui_tk_widget_px(widget, 2));
}

static void reveal_project_row(wsap_ide *ide, wui_tk_widget *tree, int pitch, int height)
{
    wui_tk_vec2i offset = wui_tk_widget_scroll_offset(tree);
    size_t index = ide->project_selected;
    int top = project_row_top(tree, index, pitch);
    int usable = wui_tk_max_i32(pitch, height - wui_tk_widget_px(tree, WSAP_SCROLLBAR_LANE));
    if (top < offset.y) offset.y = top;
    else if (top - offset.y > usable - pitch) offset.y = top - (usable - pitch);
    if (offset.x > 0) {
        wui_tk_widget *row = project_row_at(tree, index);
        if (!row || offset.x >= row->measured_size.x) offset.x = 0;
    }
    ide->dock_scroll[WSAP_PANEL_FILES] = offset;
    if (!wui_tk_vec2i_eq(wui_tk_widget_scroll_offset(tree), offset))
        (void)wui_tk_widget_set_scroll_offset(tree, offset);
}

static wui_tk_vec2i project_rows_extent(const wui_tk_widget *widget)
{
    const project_rows *rows = WUI_TK_CONTAINER_OF(widget, project_rows, widget);
    int height = project_row_top(widget, rows->count, rows->pitch);
    return wui_tk_vec2i_make(rows->width, wui_tk_sat_i32((int64_t)height + wui_tk_widget_px(widget, 12)));
}

/* Puts the marks after the name at the visible end of the row, and ends the name there. */
static void pin_row_marks(wui_tk_widget *row, int right)
{
    wui_tk_widget *child = row->last_child;
    const wui_tk_css_style *style = wui_tk_widget_resolved_style(row);
    int x = right - (style ? wui_tk_css_ctx_insets(&row->style_scale, style->padding, 0).right : 0);
    for (; child && child->impl.style_class && strstr(child->impl.style_class, "ide-tree-badge");
         child = child->prev_sibling) {
        wui_tk_rect2i rect = child->bounds;
        x -= rect.width;
        rect.x = x;
        wui_tk_widget_place(child, rect);
    }
    if (!child || child == row->last_child) return;
    wui_tk_rect2i name = child->bounds;
    name.width = wui_tk_max_i32(0, x - name.x);
    wui_tk_widget_place(child, name);
}

static void layout_project_rows(wui_tk_widget *widget, wui_tk_rect2i bounds)
{
    project_rows *rows = WUI_TK_CONTAINER_OF(widget, project_rows, widget);
    float scale = wui_tk_widget_scale(widget);
    if (rows->scale != scale) rows->width = 0;
    int pitch = wui_tk_max_i32(1, wui_tk_widget_px(widget, 24));
    for (wui_tk_widget *row = widget->first_child; row; row = row->next_sibling) {
        wui_tk_vec2i size = wui_tk_widget_measure(row, wui_tk_constraints_unbounded());
        pitch = wui_tk_max_i32(pitch, size.y);
        rows->width = wui_tk_max_i32(rows->width, size.x);
    }
    if (rows->pitch && (rows->pitch != pitch || rows->scale != scale)) {
        wui_tk_vec2i offset = wui_tk_widget_scroll_offset(widget);
        if (offset.x || offset.y) {
            if (rows->scale > 0.0f) {
                offset.x = wui_tk_snap_px(scale, offset.x / rows->scale);
            }
            offset.y = wui_tk_sat_i32(((int64_t)offset.y * pitch + rows->pitch / 2) / rows->pitch);
            /* Defer clamping until the toolkit knows the new scroll range. */
            wui_tk_widget_invalidate_flags(widget, WUI_TK_WIDGET_INVALIDATE_LAYOUT);
            (void)wui_tk_widget_set_scroll_offset(widget, offset);
        }
    }
    rows->pitch = pitch;
    rows->scale = scale;
    size_t index = rows->first;
    int width = wui_tk_max_i32(bounds.width, rows->width);
    rows->layout_x = wui_tk_widget_scroll_offset(widget).x;
    /* The toolkit clamps the offset after this layout. */
    int right = bounds.x + bounds.width + wui_tk_min_i32(rows->layout_x, width - bounds.width);
    for (wui_tk_widget *row = widget->first_child; row; row = row->next_sibling, ++index) {
        int y = wui_tk_sat_i32((int64_t)bounds.y + project_row_top(widget, index, pitch));
        wui_tk_widget_place(row, wui_tk_rect2i_make(bounds.x, y, width, pitch));
        pin_row_marks(row, right);
    }
    if (rows->reveal_on_layout) {
        rows->reveal_on_layout = false;
        reveal_project_row(rows->ide, widget, pitch, bounds.height);
    }
}

static const wui_tk_widget_ops PROJECT_ROWS_OPS = {
    .name = "wsap_project_rows",
    .prepare = prepare_project_rows,
    .measure_px = measure_project_rows,
    .layout_px = layout_project_rows,
    .content_size_px = project_rows_extent,
};

void wsap_panels_reveal_project_selection(wsap_ide *ide)
{
    wui_tk_widget *tree = wsap_panels_project_tree(ide);
    if (!tree) return;
    int pitch = tree->first_child ? tree->first_child->bounds.height : 0;
    if (pitch <= 0) {
        /* Before layout the surface scale and font can still change. Load the
         * target row first, then reveal it using the measured height. */
        project_rows *rows = WUI_TK_CONTAINER_OF(tree, project_rows, widget);
        rows->reveal_on_layout = true;
        return;
    }
    reveal_project_row(ide, tree, pitch, tree->bounds.height);
}

static project_rows *new_project_rows(wsap_ide *ide, wui_tk_widget *parent, size_t count)
{
    if (count > SIZE_MAX - sizeof(project_rows)) return NULL;
    project_rows *rows = calloc(1, sizeof(*rows) + count);
    if (!rows) return NULL;
    rows->ide = ide;
    rows->count = count;
    rows->pitch = ide->panel_state->project_pitch;
    rows->scale = ide->panel_state->project_scale;
    wui_tk_widget_init(&rows->widget, &PROJECT_ROWS_OPS, rows);
    rows->widget.impl.owns_storage = true;
    if (!wui_tk_widget_add_child(parent, &rows->widget)) {
        wui_tk_widget_destroy(&rows->widget);
        return NULL;
    }
    return rows;
}

static void build_left_project(wsap_ide *ide, wui_tk_widget *parent)
{
    const char *root_title = (ide->project && wsap_project_root_count(ide->project) > 0u)
        ? basename_of(wsap_project_root_path(ide->project, 0u))
        : "Project";

    wui_tk_widget *hdr = wui_tk_row_new(parent);
    wui_tk_widget_set_class(hdr, "ide-tree-hdr");
    wui_tk_label *tl = wui_tk_label_new(hdr, root_title);
    if (tl) {
        wui_tk_widget_set_class(wui_tk_label_widget(tl), "ide-tree-title");
        wui_tk_label_set_wrap(tl, WUI_TK_LABEL_ELLIPSIS);
        wui_tk_widget_set_tooltip(wui_tk_label_widget(tl), root_title);
    }
    size_t marked_count = ide->project ? wsap_project_marked_count(ide->project) : 0u;
    if (marked_count > 0u) {
        char mbuf[32];
        snprintf(mbuf, sizeof(mbuf), "%zu marked", marked_count);
        wui_tk_label *ml = wui_tk_label_new(hdr, mbuf);
        if (ml) {
            wui_tk_widget_set_class(wui_tk_label_widget(ml), "ide-tree-badge-mod");
            wui_tk_label_set_wrap(ml, WUI_TK_LABEL_ELLIPSIS);
        }
        add_panel_action_btn(hdr, "Clear Marks", WSAP_ICON_CLOSE, "ide-icon-btn",
                             "Clear Marks", project_clear_marks_action, ide);
    }
    add_svg_btn(ide, hdr, "New File", WSAP_ICON_FILE_PLUS, "ide-icon-btn", "New File",
                dispatch_btn_cb, ide,
                (uintptr_t)WSAP_ACT_PROJECT_PANEL_NEW_FILE);
    add_svg_btn(ide, hdr, "New Directory", WSAP_ICON_FOLDER_PLUS, "ide-icon-btn",
                "New Directory", dispatch_btn_cb, ide,
                (uintptr_t)WSAP_ACT_PROJECT_PANEL_NEW_DIRECTORY);
    add_panel_action_btn(hdr, "Refresh", WSAP_ICON_REFRESH, "ide-icon-btn",
                         "Refresh Explorer", project_refresh_action, ide);
    add_panel_action_btn(hdr, "Collapse All", WSAP_ICON_COLLAPSE, "ide-icon-btn",
                         "Collapse Folders", project_collapse_all_action, ide);
    if (ide->project && wsap_project_root_count(ide->project) > 0u) {
        add_panel_action_btn(hdr, "Close Folder", WSAP_ICON_FOLDER_MINUS,
                             "ide-icon-btn", "Close Folder",
                             project_close_folder_action, ide);
    }

    size_t count = ide->project ? wsap_project_entry_count(ide->project) : 0u;
    if (count == 0u) {
        wui_tk_widget *list = wui_tk_column_new(parent);
        wui_tk_widget_set_class(list, "ide-scroll-list");
        ide->dock_left_list = list;
        wui_tk_widget *empty = wui_tk_column_new(list);
        if (empty) {
            wui_tk_widget_set_class(empty, "ide-empty-state");
            wui_tk_label_new(empty, "No folder open");
            add_btn(empty, "Open Folder", "ide-btn-accent", dispatch_btn_cb, ide,
                    (uintptr_t)WSAP_ACT_WORKSPACE_OPEN);
        }
        return;
    }

    project_rows *rows = new_project_rows(ide, parent, count);
    if (!rows) return;
    wui_tk_widget *list = &rows->widget;
    wui_tk_widget_set_class(list, "ide-scroll-list ide-wide-list ide-file-tree");
    wui_tk_widget_set_focusable(list, true);
    ide->dock_left_list = list;

    wsap_git_status_entry *git_entries = NULL;
    size_t git_count = 0u;
    const char *wd = NULL;
    size_t wd_len = 0u;
    git_flag_map git_map = { 0 };
    if (ide->git) {
        wd = wsap_git_workdir(ide->git);
        wd_len = wd ? strlen(wd) : 0u;
        (void)wsap_git_status(ide->git, &git_entries, &git_count);
        if (git_count > 0u) {
            git_flag_map_build(&git_map, git_entries, git_count);
        }
    }

    if (count <= PROJECT_SMALL_TREE || git_count) {
        for (size_t i = 0; i < count; ++i) {
            const wsap_project_entry *entry = wsap_project_entry_get(ide->project, i);
            if (!entry) continue;
            uint32_t flags = git_flag_map_lookup(&git_map, wd, wd_len, entry->path, entry->is_dir);
            if (count > PROJECT_SMALL_TREE) rows->flags[i] = (uint8_t)flags;
            else if (!add_project_row(ide, list, NULL, i, entry, flags)) break;
        }
    }
    git_flag_map_free(&git_map);
    if (git_entries) {
        wsap_git_status_free(git_entries, git_count);
    }
}

/* Search panel callbacks */

static const char marker_pattern[] = "TODO|FIXME";

static void clear_project_search(wsap_ide *ide, panel_extra_state *ps)
{
    /* The marker preset changes only these three flags. Restore the previous
     * search when the query changes, unless the user chose different flags. */
    if (ps->marker_search && strcmp(wui_tk_input_text(ps->inputs[FIELD_QUERY]), marker_pattern)) {
        wsap_search_options *opts = &ide->project_search_opts;
        if (opts->case_sensitive && opts->whole_word && opts->regex) {
            opts->case_sensitive = ps->before_markers.case_sensitive;
            opts->whole_word = ps->before_markers.whole_word;
            opts->regex = ps->before_markers.regex;
        }
        ps->marker_search = false;
    }

    /* Let the ticker collect a canceled worker without blocking input. */
    wsap_search_job_cancel(ps->search_job);
    ps->search_gen++;
    ps->open_results_on_finish = false;
    ps->search_running = false;
    ps->search_cancelling = false;
    ps->search_cancelled = false;
    free(ps->submitted_query);
    ps->submitted_query = NULL;
    clear_pending_replace(ps);
    ps->search_truncated = false;
    clear_project_hits(ps);
}

void wsap_panels_invalidate_search(wsap_ide *ide)
{
    panel_extra_state *ps = panel_extra_for(ide);
    if (!ps) return;
    if (ide->project_search_dir && !wsap_project_root_for_path(ide->project, ide->project_search_dir)) {
        free(ide->project_search_dir);
        ide->project_search_dir = NULL;
    } else if (!ps->submitted_query && !ide->project_hit_count && !ps->marker_search) {
        return;
    }
    clear_project_search(ide, ps);
    wsap_panels_rebuild_for(ide, WSAP_PANEL_SEARCH);
}

void wsap_panels_open_search(wsap_ide *ide, const char *directory)
{
    panel_extra_state *ps = panel_extra_for(ide);
    if (!ps) return;
    const char *old = ide->project_search_dir;
    if (directory != old && (!old || !directory || strcmp(directory, old))) {
        char *copy = directory ? strdup(directory) : NULL;
        if (directory && (!copy || !wsap_project_root_for_path(ide->project, directory))) {
            free(copy);
            wsap_ide_show_toast(ide, "Search folder is unavailable", NULL);
            return;
        }
        free(ide->project_search_dir);
        ide->project_search_dir = copy;
        clear_project_search(ide, ps);
        wsap_panels_rebuild_for(ide, WSAP_PANEL_SEARCH);
    }
    wsap_ide_focus_dock_panel(ide, WSAP_PANEL_SEARCH);
    if (ide->dock_search_input) wui_tk_input_select_all(ide->dock_search_input);
}

void wsap_panels_find_markers(wsap_ide *ide)
{
#ifdef WSAP_HAS_PCRE2
    panel_extra_state *ps = panel_extra_for(ide);
    if (!ps) return;
    wsap_panels_open_search(ide, ide->project_search_dir);
    if (!ide->dock_search_input ||
        wui_tk_input_set_text(ide->dock_search_input, marker_pattern) != WUI_TK_OK) return;
    if (!ps->marker_search) ps->before_markers = ide->project_search_opts;
    ps->marker_search = true;
    ide->project_search_opts.regex = true;
    ide->project_search_opts.case_sensitive = true;
    ide->project_search_opts.whole_word = true;
    wsap_panels_run_project_search(ide);
    wui_tk_input_select_all(ide->dock_search_input);
#else
    wsap_ide_show_toast(ide, "Finding TODO and FIXME requires PCRE2 support", NULL);
#endif
}

static void clear_search_directory(wui_tk_button *button, void *ud)
{
    (void)button;
    panel_extra_state *ps = panel_extra_for(ud);
    bool submitted = ps && ps->submitted_query;
    wsap_panels_open_search(ud, NULL);
    if (submitted) wsap_panels_run_project_search(ud);
}

void wsap_panels_run_project_search(wsap_ide *ide)
{
    panel_extra_state *ps = panel_extra_for(ide);
    if (!ps) return;
    clear_project_search(ide, ps);
    wsap_search_job_destroy(ps->search_job);
    ps->search_job = NULL;
    const char *query = wui_tk_input_text(ps->inputs[FIELD_QUERY]);
    if (!query[0]) {
        wsap_panels_rebuild_for(ide, WSAP_PANEL_SEARCH);
        return;
    }
    const char *scope = ide->project_search_dir;
    const char *root = scope ? wsap_project_root_for_path(ide->project, scope) : NULL;
    size_t root_count = scope ? (root != NULL) : wsap_project_root_count(ide->project);
    if (!root_count || !(ps->submitted_query = strdup(query))) {
        wsap_ide_show_toast(ide, root_count ? "Could not start search" : "Open a folder to search", NULL);
        wsap_panels_rebuild_for(ide, WSAP_PANEL_SEARCH);
        return;
    }
    wsap_search_history_push(&ide->search_history, query);

    size_t tab_count = 0;
    for (wsap_pane_node *n = wsap_pane_first_leaf(ide->pane_root); n; n = wsap_pane_next_leaf(n))
        tab_count += n->pane->tab_count;
    const struct editor_document **docs = calloc(tab_count, sizeof(*docs));
    const char **roots = calloc(root_count, sizeof(*roots));
    if (roots && (!tab_count || docs)) {
        size_t count = 0;
        for (wsap_pane_node *n = wsap_pane_first_leaf(ide->pane_root); n; n = wsap_pane_next_leaf(n)) {
            for (size_t i = 0; i < n->pane->tab_count; ++i) {
                wsap_editor_view *view = n->pane->tabs[i]->editor;
                if (view && view->doc) docs[count++] = view->doc;
            }
        }
        for (size_t r = 0; r < root_count; ++r)
            roots[r] = root ? root : wsap_project_root_path(ide->project, r);
        const char *within = root ? scope + strlen(root) : NULL;
        while (within && *within == '/') ++within;
        ps->search_job = wsap_search_job_start_with_documents(
            roots, root_count, query, &ide->project_search_opts, WSAP_MAX_SEARCH_HITS,
            ps->search_gen, docs, count, within);
    }
    free(roots);
    free(docs);
    if (ps->search_job) {
        ps->search_running = true;
        wake_panel_async_ticker(ide, ps);
    } else {
        clear_project_search(ide, ps);
        wsap_ide_show_toast(ide, "Could not start search", NULL);
    }
    wsap_panels_rebuild_for(ide, WSAP_PANEL_SEARCH);
}

typedef struct search_group_entry {
    uint32_t first_hit_idx; /* index into ide->project_hits for canonical file path */
    uint32_t first_ord;     /* start offset into ordered_hits */
    uint32_t hit_count;
} search_group_entry;

/* The list and Replace All must visit the same files in the same order. */
static search_group_entry *search_groups(const wsap_ide *ide, const panel_extra_state *ps,
                                         size_t *count, uint32_t *hit_group, size_t *visible)
{
    *count = 0;
    size_t hits = ide->project_hit_count;
    if (!hits || hits > WSAP_MAX_SEARCH_HITS) return NULL;
    size_t capacity = 2;
    while (capacity < hits * 2) capacity *= 2;
    uint32_t *buckets = calloc(capacity, sizeof(*buckets));
    search_group_entry *groups = calloc(hits, sizeof(*groups));
    char *include = search_globs(wui_tk_input_text(ps->inputs[FIELD_INCLUDE]));
    char *exclude = search_globs(wui_tk_input_text(ps->inputs[FIELD_EXCLUDE]));
    if (!buckets || !groups || !include || !exclude) {
        free(include);
        free(exclude);
        free(groups);
        free(buckets);
        return NULL;
    }
    const char *last = NULL;
    uint32_t group = UINT32_MAX;
    for (size_t i = 0; i < hits; ++i) {
        const char *path = ide->project_hits[i].path;
        if (!last || strcmp(path, last)) {
            last = path;
            size_t slot = editor_file_hash(path, strlen(path)) & (capacity - 1);
            while (buckets[slot] &&
                   strcmp(ide->project_hits[groups[buckets[slot] - 1].first_hit_idx].path, path))
                slot = (slot + 1) & (capacity - 1);
            group = UINT32_MAX;
            if (buckets[slot]) {
                group = buckets[slot] - 1;
            } else if ((!*include || match_glob_list(include, ide, path)) &&
                       (!*exclude || !match_glob_list(exclude, ide, path))) {
                group = (uint32_t)(*count)++;
                buckets[slot] = group + 1;
                groups[group].first_hit_idx = (uint32_t)i;
            }
        }
        if (hit_group) hit_group[i] = group;
        if (group != UINT32_MAX) {
            groups[group].hit_count++;
            if (visible) (*visible)++;
        }
    }
    free(buckets);
    free(include);
    free(exclude);
    return groups;
}

static void search_replace_or_filter_change_cb(wui_tk_input *in, void *ud)
{
    wsap_ide *ide = ud;
    panel_extra_state *ps = panel_extra_for(ide);
    if (!ps) return;
    clear_pending_replace(ps);
    if (in != ps->inputs[FIELD_REPLACE] && ide->project_hit_count) {
        wsap_panels_rebuild_for(ide, WSAP_PANEL_SEARCH);
    }
}

static void search_replace_all_confirmed_cb(void *ud)
{
    wsap_ide *ide = ud;
    panel_extra_state *ps = panel_extra_for(ide);
    if (!ps || !ps->submitted_query || !ps->replace_fields[FIELD_REPLACE]) return;
    bool current = !strcmp(ps->submitted_query, wui_tk_input_text(ps->inputs[FIELD_QUERY]));
    for (int i = FIELD_REPLACE; i <= FIELD_EXCLUDE; ++i)
        current &= !strcmp(ps->replace_fields[i], wui_tk_input_text(ps->inputs[i]));
    clear_pending_replace(ps);
    if (!current) return;
    const char *query = ps->submitted_query;
    const char *replacement = wui_tk_input_text(ps->inputs[FIELD_REPLACE]);
    size_t fcount = 0;
    search_group_entry *files = search_groups(ide, ps, &fcount, NULL, NULL);
    if (!files) {
        if (ide->project_hit_count > 0u) {
            wsap_ide_show_toast(ide, "Could not prepare replacements", NULL);
        }
        return;
    }
    size_t total_replaced = 0u;
    size_t files_changed = 0u;
    size_t files_failed = 0u;
    char err[160] = { 0 };

    for (size_t i = 0; i < fcount; ++i) {
        const wsap_project_search_hit *hit = &ide->project_hits[files[i].first_hit_idx];
        bool conflict = false;
        wsap_tab *tab = wsap_ide_find_editor_tab(ide, hit->path, &conflict);
        wsap_editor_view *ev = tab ? tab->editor : NULL;
        struct editor_file_state state;
        size_t len = 0;
        char *src = NULL;
        if (ev) {
            if (!conflict && !ev->read_only) src = editor_text_dup(editor_document_text(ev->doc), &len);
        } else {
            src = editor_file_read_limited(hit->path, WSAP_SEARCH_MAX_FILE_BYTES, &len, &state);
        }
        if (!src || editor_file_hash(src, len) != hit->content_hash) {
            free(src);
            files_failed++;
            continue;
        }
        size_t out_len = 0, out_count = 0;
        char *dst = wsap_search_replace_all(src, len, query, replacement, &ide->project_search_opts,
                                            &out_len, &out_count, err, sizeof(err));
        free(src);
        if (!dst) {
            files_failed++;
            if (err[0]) break;
            continue;
        }
        if (out_count) {
            bool saved;
            if (ev) {
                editor_document_break_undo(ev->doc);
                saved = editor_document_replace(ev->doc, 0, len, dst, out_len);
                if (saved) {
                    const struct wsap_cursor *cursor = wsap_cursors_primary_const(&ev->cursors);
                    uint64_t caret = cursor && cursor->head < out_len ? cursor->head : out_len;
                    wsap_cursors_set(&ev->cursors, caret, caret);
                    wsap_editor_view_reparse(ev, true);
                    wsap_editor_view_notify_change(ev);
                    wui_tk_widget_invalidate_flags(&ev->widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
                }
            } else {
                saved = editor_file_save_checked(hit->path, dst, out_len, &state, NULL);
            }
            if (saved) {
                total_replaced += out_count;
                files_changed++;
            } else {
                files_failed++;
            }
        }
        free(dst);
    }
    free(files);
    if (err[0]) {
        wsap_ide_show_toast(ide, err, NULL);
        return;
    }

    wsap_panels_run_project_search(ide);
    char msg[160];
    if (files_failed > 0u) {
        snprintf(msg, sizeof(msg), "Replaced %zu match%s in %zu file%s (%zu skipped)",
                 total_replaced, total_replaced == 1u ? "" : "es",
                 files_changed, files_changed == 1u ? "" : "s", files_failed);
    } else {
        snprintf(msg, sizeof(msg), "Replaced %zu match%s in %zu file%s",
                 total_replaced, total_replaced == 1u ? "" : "es",
                 files_changed, files_changed == 1u ? "" : "s");
    }
    wsap_ide_show_toast(ide, msg, NULL);
}

static void set_project_replace(wsap_ide *ide, panel_extra_state *ps, bool open)
{
    if (ps->search_replace_open != open) {
        ps->search_replace_open = open;
        wsap_panels_rebuild_for(ide, WSAP_PANEL_SEARCH);
    }
    wui_tk_widget_focus(wui_tk_input_widget(ps->inputs[open ? FIELD_REPLACE : FIELD_QUERY]));
}

bool wsap_panels_project_replace_focused(const wsap_ide *ide)
{
    const panel_extra_state *ps = panel_extra_for(ide);
    return ps && ps->search_replace_open &&
        wui_tk_widget_has_focus(wui_tk_input_widget(ps->inputs[FIELD_REPLACE]));
}

void wsap_panels_toggle_project_replace(wsap_ide *ide)
{
    panel_extra_state *ps = panel_extra_for(ide);
    if (!ps || !ide->dock_search_input) return;
    if (wsap_panels_project_replace_focused(ide))
        wui_tk_widget_focus(wui_tk_input_widget(ide->dock_search_input));
    else
        set_project_replace(ide, ps, true);
}

static void sync_preserve_button(wsap_ide *ide, panel_extra_state *ps)
{
    if (!ide->dock_search_input || !ps->search_replace_open || !ps->preserve_button) return;
    bool enabled = ide->project_search_opts.preserve_case && !ide->project_search_opts.regex;
    wui_tk_widget *button = wui_tk_button_widget(ps->preserve_button);
    wui_tk_widget_set_class(button, enabled ? "ide-search-opt active" : "ide-search-opt");
    wui_tk_widget_set_disabled(button, ide->project_search_opts.regex);
}

void wsap_panels_sync_project_replace(wsap_ide *ide)
{
    panel_extra_state *ps = panel_extra_for(ide);
    if (!ps) return;
    clear_pending_replace(ps);
    sync_preserve_button(ide, ps);
}

static void search_replace_toggle(wui_tk_button *button, void *ud)
{
    (void)button;
    panel_extra_state *ps = panel_extra_for(ud);
    if (ps) set_project_replace(ud, ps, !ps->search_replace_open);
}

void wsap_panels_replace_project_matches(wsap_ide *ide)
{
    panel_extra_state *ps = panel_extra_for(ide);
    if (!ps) return;
    clear_pending_replace(ps);
    if (!ps->submitted_query || ps->search_running ||
        strcmp(ps->submitted_query, wui_tk_input_text(ps->inputs[FIELD_QUERY]))) {
        wsap_ide_show_toast(ide, "Finish a project search before replacing matches", NULL);
        return;
    }
    size_t fcount = 0;
    search_group_entry *files = search_groups(ide, ps, &fcount, NULL, NULL);
    free(files);
    if (fcount == 0u) {
        wsap_ide_show_toast(ide, "No matching files to replace", NULL);
        return;
    }
    char msg[220];
    snprintf(msg, sizeof(msg), "Replace matches across %zu file%s?",
             fcount, fcount == 1u ? "" : "s");
    for (int i = FIELD_REPLACE; i <= FIELD_EXCLUDE; ++i) {
        ps->replace_fields[i] = strdup(wui_tk_input_text(ps->inputs[i]));
        if (!ps->replace_fields[i]) {
            clear_pending_replace(ps);
            wsap_ide_show_toast(ide, "Could not prepare replacements", NULL);
            return;
        }
    }
    wsap_modals_confirm_action(ide, "Replace in Files", msg, "Replace All",
                               search_replace_all_confirmed_cb, ide);
}

static void search_replace_all_btn_cb(wui_tk_button *btn, void *ud)
{
    (void)btn;
    wsap_panels_replace_project_matches(ud);
}

static void search_replace_submit_cb(wui_tk_input *in, void *ud)
{
    (void)in;
    wsap_panels_replace_project_matches(ud);
}

static void search_input_change_cb(wui_tk_input *in, void *ud)
{
    (void)in;
    wsap_panels_invalidate_search(ud);
}

static void search_input_submit_cb(wui_tk_input *in, void *ud)
{
    (void)in;
    wsap_panels_run_project_search((wsap_ide *)ud);
}

static void search_go_cb(wui_tk_button *btn, void *ud)
{
    (void)btn;
    wsap_panels_run_project_search((wsap_ide *)ud);
}

static void search_cancel_cb(wui_tk_button *btn, void *ud)
{
    (void)btn;
    wsap_ide *ide = ud;
    if (!ide) {
        return;
    }
    panel_extra_state *ps = panel_extra_for(ide);
    if (!ps || !ps->search_job || ps->search_cancelling) {
        return;
    }
    wsap_search_job_cancel(ps->search_job);
    ps->open_results_on_finish = false;
    ps->search_cancelling = true;
    wsap_panels_rebuild_for(ide, WSAP_PANEL_SEARCH);
}

void wsap_panels_toggle_search_results(wsap_ide *ide)
{
    panel_extra_state *ps = panel_extra_for(ide);
    if (!ps) return;
    ide->project_search_expand_all = !ide->project_search_expand_all;
    memset(ps->search_group_collapsed, ide->project_search_expand_all ? 0 : 1,
           sizeof(ps->search_group_collapsed));
    wsap_panels_rebuild_for(ide, WSAP_PANEL_SEARCH);
}

static void clear_search_clicked(wui_tk_button *button, void *ud)
{
    (void)button;
    wsap_ide *ide = ud;
    panel_extra_state *ps = panel_extra_for(ide);
    if (!ps) return;
    wui_tk_input_set_text(ps->inputs[FIELD_QUERY], "");
    clear_project_search(ide, ps);
    wsap_panels_rebuild_for(ide, WSAP_PANEL_SEARCH);
    wui_tk_widget_focus(wui_tk_input_widget(ide->dock_search_input));
}

static void search_action_clicked(wui_tk_button *button, void *ud)
{
    wsap_ide *ide = ud;
    /* The keyboard shortcut and button must target the same search, even
     * when the active editor had focus immediately before the click. */
    wsap_ide_record_dock_focus(ide, wui_tk_button_widget(button));
    bool replace = (uintptr_t)wui_tk_button_widget(button)->userdata == WSAP_ACT_SEARCH_TOGGLE_PRESERVE_CASE;
    dispatch_btn_cb(button, ide);
    wui_tk_input *target = replace ? panel_extra_for(ide)->inputs[FIELD_REPLACE] : ide->dock_search_input;
    wui_tk_widget_focus(wui_tk_input_widget(target));
}

static void add_search_action(wsap_ide *ide, wui_tk_widget *parent, const char *label,
                              wsap_icon_id icon, bool active, wsap_action_id action)
{
    const char *caption = icon == WSAP_ICON_CASE_SENSITIVE ? "Aa" :
                          icon == WSAP_ICON_WHOLE_WORD ? "ab" :
                          icon == WSAP_ICON_REGEX ? ".*" : label;
    wui_tk_button *button = add_svg_btn(ide, parent, caption, icon,
        active ? "ide-search-opt active" : "ide-search-opt", label, search_action_clicked, ide, (uintptr_t)action);
    if (!button) return;
    wui_tk_widget_set_accessible_name(wui_tk_button_widget(button), label);
#ifndef WSAP_HAS_PCRE2
    if (action == WSAP_ACT_SEARCH_TOGGLE_REGEX) {
        wui_tk_widget_set_disabled(wui_tk_button_widget(button), true);
        wui_tk_widget_set_tooltip(wui_tk_button_widget(button), "Regular expressions require PCRE2 support");
    }
#endif
}

/* Virtualized custom-painted search results list (O(N) grouping, O(visible) paint). */

typedef struct search_vis_row {
    uint32_t group_idx;
    uint32_t hit_idx; /* UINT32_MAX => group header row */
} search_vis_row;

/* Cache a viewport of fitted offsets, never a second copy of the text. */
enum { SEARCH_PREVIEW_ROWS = 64 };

static size_t search_preview_slots(size_t hits, size_t groups)
{
    return hits + groups < SEARCH_PREVIEW_ROWS ? hits + groups : SEARCH_PREVIEW_ROWS;
}

typedef struct search_preview_layout {
    const wsap_project_search_hit *hit;
    float available, before, width;
    uint16_t skip, keep;
    bool leading, trailing;
} search_preview_layout;

typedef struct search_results_view {
    wui_tk_widget widget;
    wsap_ide *ide;
    float scroll_remainder;
    search_batch *batch;
    uint8_t *collapsed;
    search_group_entry *groups;
    size_t group_count;
    uint32_t *ordered_hits;
    size_t total_hits;
    search_vis_row *rows;
    size_t row_count;
    size_t row_cap;
    size_t selected_row;
    bool snapshot;
    size_t hovered_row;
    size_t pressed_row;
    bool pressed;
    bool started_dnd;
    char tooltip_buf[512];
    uint64_t font_epoch;
    float font_scale, font_size;
    char family[sizeof(((wui_tk_css_style *)0)->font_family)];
    search_preview_layout previews[];
} search_results_view;

static bool search_view_hits_valid(const search_results_view *v)
{
    return v && v->ide && (v->snapshot || v->ide->project_hits == v->batch->hits);
}

static void search_view_rebuild_rows(search_results_view *v)
{
    if (!v || !v->ide) {
        return;
    }
    size_t needed = v->group_count;
    for (size_t g = 0u; g < v->group_count; g++) {
        bool collapsed = v->collapsed[v->groups[g].first_hit_idx];
        if (!collapsed) {
            needed += v->groups[g].hit_count;
        }
    }
    if (needed > v->row_cap) {
        search_vis_row *grown = realloc(v->rows, needed * sizeof(*grown));
        if (!grown) {
            v->row_count = 0u;
            return;
        }
        v->rows = grown;
        v->row_cap = needed;
    }
    size_t n = 0u;
    for (size_t g = 0u; g < v->group_count; g++) {
        v->rows[n++] = (search_vis_row){ (uint32_t)g, UINT32_MAX };
        bool collapsed = v->collapsed[v->groups[g].first_hit_idx];
        if (!collapsed) {
            uint32_t base = v->groups[g].first_ord;
            uint32_t cnt = v->groups[g].hit_count;
            for (uint32_t k = 0u; k < cnt; k++) {
                v->rows[n++] = (search_vis_row){ (uint32_t)g, v->ordered_hits[base + k] };
            }
        }
    }
    v->row_count = n;
    if (v->hovered_row >= v->row_count) {
        v->hovered_row = SIZE_MAX;
    }
    if (v->pressed_row >= v->row_count) {
        v->pressed_row = SIZE_MAX;
    }
}

static size_t search_view_row_at(const wui_tk_widget *widget, const search_results_view *v,
                                 wui_tk_vec2f pos)
{
    wui_tk_rect2f bounds = wui_tk_custom_bounds(widget);
    if (pos.x < 0.0f || pos.y < 0.0f || pos.x >= bounds.width || pos.y >= bounds.height) {
        return SIZE_MAX;
    }
    wui_tk_insets2f pad = wui_tk_custom_padding(widget);
    wui_tk_vec2f scroll = wui_tk_custom_scroll_offset(widget);
    float rh = panel_row_height(v->ide);
    float cy = pos.y + scroll.y - pad.top;
    if (cy < 0.0f || rh <= 0.0f) {
        return SIZE_MAX;
    }
    size_t idx = (size_t)floorf(cy / rh);
    return idx < v->row_count ? idx : SIZE_MAX;
}

static wui_tk_vec2f search_view_measure(const wui_tk_widget *widget, wui_tk_constraintsf c)
{
    (void)widget;
    (void)c;
    return (wui_tk_vec2f){ 0.0f, 0.0f };
}

static wui_tk_vec2f search_view_content_size(const wui_tk_widget *widget)
{
    const search_results_view *v = WUI_TK_CONTAINER_OF(widget, search_results_view, widget);
    if (!search_view_hits_valid(v) || v->row_count == 0u) {
        return (wui_tk_vec2f){ 0.0f, 0.0f };
    }
    wui_tk_insets2f pad = wui_tk_custom_padding(widget);
    float rh = panel_row_height(v->ide);
    return (wui_tk_vec2f){ 0.0f, pad.top + pad.bottom + (float)v->row_count * rh };
}

static void sync_search_previews(search_results_view *v, float fs)
{
    const wui_tk_widget *widget = &v->widget;
    float scale = wui_tk_widget_scale(widget);
    uint64_t epoch = 0;
    wui_tk_font_session *fonts = wui_tk_surface_fonts(wui_tk_widget_surface(widget));
    if (fonts) wui_tk_font_get_epoch(fonts, &epoch);
    if (v->font_epoch == epoch && v->font_scale == scale && v->font_size == fs &&
        !strcmp(v->family, widget->style.font_family)) return;
    v->font_epoch = epoch;
    v->font_scale = scale;
    v->font_size = fs;
    memcpy(v->family, widget->style.font_family, sizeof(v->family));
    size_t slots = search_preview_slots(v->total_hits, v->group_count);
    memset(v->previews, 0, slots * sizeof(*v->previews));
}

static const char search_dots[] = "…";
enum { DOT_BYTES = sizeof(search_dots) - 1 };

static void draw_search_preview(const wui_tk_widget *widget, wui_tk_canvas *canvas,
                                const wsap_project_search_hit *hit, search_preview_layout *layout,
                                wui_tk_rect2f box, float fs, wui_tk_color fg, wui_tk_color highlight)
{
    if (!hit->preview || box.width <= 4.0f) return;
    const char *p = hit->preview;
    size_t prefix = hit->preview_offset;
    while (prefix && (*p == ' ' || *p == '\t')) {
        p++;
        prefix--;
    }
    char buf[WSAP_SEARCH_PREVIEW_MAX + 2 * DOT_BYTES];
    char *line = buf + DOT_BYTES;
    size_t len = 0;
    /* One space per tab preserves the byte offsets of the match. */
    while (len < WSAP_SEARCH_PREVIEW_MAX && p[len] && p[len] != '\n' && p[len] != '\r') {
        line[len] = p[len] == '\t' ? ' ' : p[len];
        len++;
    }
    if (prefix > len || !wui_tk_canvas_push_clip(canvas, box)) return;
    wui_tk_text_spec spec = { .family = widget->style.font_family, .role = WUI_TK_FONT_REGULAR,
                              .weight = 400u, .size = fs };
    bool measure = layout->hit != hit || layout->available != box.width;
    if (measure) {
        *layout = (search_preview_layout){ .hit = hit, .available = box.width };
        size_t span = hit->len < len - prefix ? hit->len : len - prefix;
        wui_tk_str match = wui_tk_str_from(line + prefix, span);
        layout->width = fmaxf(2.0f, wui_tk_widget_measure_text(widget, spec, match).x);
        float before = wui_tk_widget_measure_text(widget, spec, wui_tk_str_from(line, prefix)).x;
        float dots = wui_tk_widget_measure_text(widget, spec, WUI_TK_LIT("…")).x;
        bool clipped = hit->col > hit->preview_offset + 1u;
        float excess = before + layout->width + (prefix + span < len ? dots : 0) - box.width;
        if (prefix && excess + (clipped ? dots : 0) > 0) {
            /* Drop complete graphemes on the left to keep the match visible. */
            wui_tk_str pre = wui_tk_str_from(line, prefix);
            size_t skip = wsap_fit_text(widget, spec, pre, excess + dots, NULL);
            if (skip < prefix) skip = wui_tk_utf8_next_grapheme(pre, skip);
            layout->skip = (uint16_t)skip;
            clipped = true;
        }
        layout->leading = clipped && box.width >= 3 * dots;
        layout->before = before;
    }
    line += layout->skip;
    len -= layout->skip;
    prefix -= layout->skip;
    if (layout->leading) {
        line -= DOT_BYTES;
        memcpy(line, search_dots, DOT_BYTES);
        len += DOT_BYTES;
        prefix += DOT_BYTES;
    }
    if (measure) {
        if (layout->leading || layout->skip)
            layout->before = wui_tk_widget_measure_text(widget, spec, wui_tk_str_from(line, prefix)).x;
        float advance = 0;
        layout->keep = (uint16_t)wsap_elide_text(widget, spec, wui_tk_str_from(line, len), box.width, &advance);
        layout->trailing = layout->keep < len;
        if (layout->trailing) layout->width = fminf(layout->width, advance - layout->before);
    }
    len = layout->keep;
    if (layout->trailing) {
        memcpy(line + len, search_dots, DOT_BYTES);
        len += DOT_BYTES;
    }
    if (layout->width > 0) {
        (void)wui_tk_canvas_rect(canvas, (wui_tk_rect2f){
            box.x + layout->before, box.y, layout->width, box.height
        }, highlight);
    }
    wui_tk_canvas_text(canvas, box, wui_tk_str_from(line, len), fg, spec);
    (void)wui_tk_canvas_pop_clip(canvas);
}

static void search_view_paint(const wui_tk_widget *widget, wui_tk_canvas *canvas)
{
    search_results_view *v = widget->userdata;
    if (!canvas || !search_view_hits_valid(v)) {
        return;
    }
    wui_tk_rect2f bounds = canvas->bounds;
    if (bounds.width <= 0.0f || bounds.height <= 0.0f) {
        return;
    }
    if (!wui_tk_canvas_push_clip(canvas, bounds)) {
        return;
    }

    const wsap_ide *ide = v->ide;
    const wsap_theme *th = panel_theme(ide);
    float fs = panel_ui_font_size(ide);
    float rh = panel_row_height(ide);
    float text_h = ceilf(fs * 1.3f);
    float text_off_y = (rh - text_h) * 0.5f;
    wui_tk_insets2f pad = wui_tk_custom_padding(widget);
    wui_tk_vec2f scroll = wui_tk_custom_scroll_offset(widget);
    sync_search_previews(v, fs);
    wui_tk_color chev_col = th ? th->fg_muted : wui_tk_rgb(130, 136, 148);
    wui_tk_color fg_col = th ? th->fg : wui_tk_rgb(220, 224, 232);
    wui_tk_color muted_col = th ? th->fg_muted : wui_tk_rgb(140, 148, 160);
    wui_tk_color guide_col = th ? th->border : wui_tk_rgb(60, 66, 78);
    guide_col.a = (th && !th->dark) ? 0x88u : 0x66u;

    float vis_top = scroll.y - pad.top;
    size_t first = vis_top > 0.0f ? (size_t)floorf(vis_top / rh) : 0u;
    float vis_bot = scroll.y + bounds.height - pad.top;
    size_t last = vis_bot > 0.0f ? (size_t)ceilf(vis_bot / rh) : 0u;
    if (last > v->row_count) {
        last = v->row_count;
    }

    for (size_t i = first; i < last; i++) {
        float y = pad.top + (float)i * rh - scroll.y;
        bool is_pressed = (v->pressed && i == v->pressed_row);
        bool is_hover = (i == v->hovered_row);
        if ((is_pressed || i == v->selected_row) && th) {
            (void)wui_tk_canvas_rect(canvas, (wui_tk_rect2f){ 0.0f, y, bounds.width, rh },
                                     th->active);
            if (i == v->selected_row)
                (void)wui_tk_canvas_rect(canvas, (wui_tk_rect2f){ 0.0f, y, 2.0f, rh }, th->accent);
        } else if (is_hover && th) {
            (void)wui_tk_canvas_rect(canvas, (wui_tk_rect2f){ 0.0f, y, bounds.width, rh },
                                     th->hover);
        }

        const search_vis_row r = v->rows[i];
        if (r.hit_idx == UINT32_MAX) {
            const search_group_entry *ge = &v->groups[r.group_idx];
            const char *gpath = v->batch->hits[ge->first_hit_idx].path;
            if (!gpath) {
                continue;
            }
            bool collapsed = v->collapsed[ge->first_hit_idx];
            float x = 8.0f;
            panel_draw_icon(canvas, widget, ide,
                            collapsed ? WSAP_ICON_CHEVRON_RIGHT_SMALL : WSAP_ICON_CHEVRON_DOWN_SMALL,
                            chev_col, NULL,
                            (wui_tk_rect2f){ x + 1.0f, y + (rh - 12.0f) * 0.5f, 12.0f, 12.0f });
            x += 16.0f;

            wsap_icon_id fid = WSAP_ICON_FILE;
            wui_tk_color fcol = muted_col;
            wsap_icon_for_file(th, gpath, &fid, &fcol);
            panel_draw_icon(canvas, widget, ide, fid, fcol, gpath,
                            (wui_tk_rect2f){ x, y + (rh - 16.0f) * 0.5f, 16.0f, 16.0f });
            x += 24.0f;

            char cnt_buf[24];
            int cn = snprintf(cnt_buf, sizeof(cnt_buf), "%u", ge->hit_count);
            size_t clen = cn > 0 ? (size_t)cn : 0u;
            float cnt_w = panel_measure_text(widget, cnt_buf, clen,
                                             WUI_TK_FONT_REGULAR, 400u, fs);
            float right_pad = 12.0f;
            float cnt_x = bounds.width - right_pad - cnt_w;
            if (cnt_x > x + 8.0f && clen > 0u) {
                panel_draw_text(canvas,
                                (wui_tk_rect2f){ cnt_x, y + text_off_y, cnt_w + 4.0f, text_h },
                                cnt_buf, clen, WUI_TK_FONT_REGULAR, 400u, fs, muted_col);
            }
            float name_max_w = cnt_x - x - 8.0f;
            if (name_max_w > 4.0f) {
                const char *base = basename_of(gpath);
                size_t blen = strlen(base);
                wui_tk_rect2f clip_r = { x, y, name_max_w, rh };
                if (wui_tk_canvas_push_clip(canvas, clip_r)) {
                    panel_draw_text(canvas,
                                    (wui_tk_rect2f){ x, y + text_off_y, name_max_w, text_h },
                                    base, blen, WUI_TK_FONT_REGULAR, 500u, fs, fg_col);
                    const char *rel = rel_path_from_roots(ide, gpath);
                    if (rel && rel != base && strlen(rel) > blen + 1u) {
                        float bw = panel_measure_text(widget, base, blen,
                                                      WUI_TK_FONT_REGULAR, 500u, fs);
                        float dir_x = x + bw + 9.0f;
                        float dir_w = (x + name_max_w) - dir_x;
                        if (dir_w > 24.0f) {
                            size_t dlen = strlen(rel) - blen;
                            if (dlen > 0u && rel[dlen - 1u] == '/') {
                                dlen--;
                            }
                            if (dlen > 0u) {
                                panel_draw_text(
                                    canvas,
                                    (wui_tk_rect2f){ dir_x, y + text_off_y, dir_w, text_h },
                                    rel, dlen, WUI_TK_FONT_REGULAR, 400u,
                                    fmaxf(9.0f, fs - 1.0f), muted_col);
                            }
                        }
                    }
                    (void)wui_tk_canvas_pop_clip(canvas);
                }
            }
        } else {
            const wsap_project_search_hit *h = &v->batch->hits[r.hit_idx];
            (void)wui_tk_canvas_rect(canvas, (wui_tk_rect2f){ 14.0f, y, 1.0f, rh }, guide_col);

            float x = 26.0f;
            float max_w = bounds.width - x - 12.0f;
            if (max_w > 4.0f) {
                char loc_buf[32];
                int ln = snprintf(loc_buf, sizeof(loc_buf), "%u:%u  ", h->line, h->col);
                size_t llen = ln > 0 ? (size_t)ln : 0u;
                float loc_w = panel_measure_text(widget, loc_buf, llen,
                                                 WUI_TK_FONT_MONO, 400u, fmaxf(9.0f, fs - 1.0f));
                wui_tk_rect2f clip_r = { x, y, max_w, rh };
                if (wui_tk_canvas_push_clip(canvas, clip_r)) {
                    if (llen > 0u) {
                        panel_draw_text(canvas,
                                        (wui_tk_rect2f){ x, y + text_off_y, loc_w + 4.0f, text_h },
                                        loc_buf, llen, WUI_TK_FONT_MONO, 400u,
                                        fmaxf(9.0f, fs - 1.0f), muted_col);
                    }
                    float prev_x = x + loc_w;
                    float prev_w = (x + max_w) - prev_x;
                    draw_search_preview(widget, canvas, h, &v->previews[i % SEARCH_PREVIEW_ROWS],
                        (wui_tk_rect2f){ prev_x, y + text_off_y, prev_w, text_h },
                        fs, fg_col, th ? th->find_match : wui_tk_rgba(230, 192, 120, 72));
                    (void)wui_tk_canvas_pop_clip(canvas);
                }
            }
        }
    }

    (void)wui_tk_canvas_pop_clip(canvas);
}

static void activate_search_row(search_results_view *view, size_t index)
{
    search_vis_row row = view->rows[index];
    if (view->snapshot) view->selected_row = index;
    if (row.hit_idx != UINT32_MAX) {
        wsap_ide_open_search_hit(view->ide, &view->batch->hits[row.hit_idx]);
        return;
    }
    view->collapsed[view->groups[row.group_idx].first_hit_idx] ^= 1;
    search_view_rebuild_rows(view);
    wui_tk_widget_invalidate_flags(&view->widget,
        WUI_TK_WIDGET_INVALIDATE_LAYOUT | WUI_TK_WIDGET_INVALIDATE_PAINT);
}

static bool search_view_key(search_results_view *view, const wui_tk_key_event *key)
{
    if (!view->snapshot || !key->pressed || key->mods || view->selected_row >= view->row_count)
        return false;
    wui_tk_widget *widget = &view->widget;
    float height = panel_row_height(view->ide);
    float viewport = wui_tk_custom_bounds(widget).height;
    size_t index = view->selected_row;
    size_t page = (size_t)fmaxf(1.0f, floorf(viewport / height) - 1.0f);
    switch (key->key) {
    case WUI_TK_UI_KEY_HOME: index = 0; break;
    case WUI_TK_UI_KEY_END: index = view->row_count - 1; break;
    case WUI_TK_UI_KEY_UP: if (index) --index; break;
    case WUI_TK_UI_KEY_DOWN: ++index; break;
    case WUI_TK_UI_KEY_PAGE_UP: index = index > page ? index - page : 0; break;
    case WUI_TK_UI_KEY_PAGE_DOWN: index += page; break;
    case WUI_TK_UI_KEY_ENTER:
        activate_search_row(view, index);
        return true;
    case WUI_TK_UI_KEY_LEFT:
    case WUI_TK_UI_KEY_RIGHT: {
        search_vis_row row = view->rows[index];
        bool left = key->key == WUI_TK_UI_KEY_LEFT;
        if (row.hit_idx != UINT32_MAX) {
            if (!left) return false;
            while (index && view->rows[index].hit_idx != UINT32_MAX) --index;
        } else if (view->collapsed[view->groups[row.group_idx].first_hit_idx] != left) {
            activate_search_row(view, index);
            return true;
        } else if (!left) ++index;
        break;
    }
    default: return false;
    }
    if (index >= view->row_count) index = view->row_count - 1;
    view->selected_row = index;
    float y = wui_tk_custom_padding(widget).top + (float)index * height;
    float scroll = wui_tk_custom_scroll_offset(widget).y;
    if (y < scroll || y + height > scroll + viewport) {
        float top = y < scroll ? y : y + height - viewport;
        wui_tk_widget_set_scroll_offset(widget, (wui_tk_vec2i){0, wui_tk_widget_px(widget, top)});
    }
    wui_tk_widget_invalidate_flags(widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
    return true;
}

static bool search_view_event(wui_tk_widget *widget, const wui_tk_custom_event *event)
{
    search_results_view *v = WUI_TK_CONTAINER_OF(widget, search_results_view, widget);
    if (!event || !event->raw || !search_view_hits_valid(v)) {
        return false;
    }
    wsap_ide *ide = v->ide;
    const wui_tk_ui_event *ev = event->raw;

    if (ev->kind == WUI_TK_EVENT_KEY) return search_view_key(v, &ev->data.key);
    if (v->snapshot && ev->kind == WUI_TK_EVENT_FOCUS_IN)
        wsap_ide_record_pane_focus(ide, widget);
    if (ev->kind == WUI_TK_EVENT_POINTER) {
        const wui_tk_pointer_event *p = &ev->data.pointer;
        if (p->kind == WUI_TK_POINTER_SCROLL) {
            return panel_virtual_wheel_fallback(widget, event, panel_row_height(ide),
                                                &v->scroll_remainder);
        }
        if (p->kind == WUI_TK_POINTER_MOTION) {
            size_t next = search_view_row_at(widget, v, event->pos);
            if (next != v->hovered_row) {
                v->hovered_row = next;
                wui_tk_widget_invalidate_flags(widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
            }
            return false;
        }
        if (p->kind == WUI_TK_POINTER_LEAVE) {
            if (v->hovered_row != SIZE_MAX) {
                v->hovered_row = SIZE_MAX;
                wui_tk_widget_invalidate_flags(widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
            }
            return false;
        }
        if (p->kind == WUI_TK_POINTER_PRESS && p->button == WUI_TK_POINTER_BUTTON_PRIMARY) {
            size_t ridx = search_view_row_at(widget, v, event->pos);
            if (ridx == SIZE_MAX) {
                return false;
            }
            const search_vis_row r = v->rows[ridx];
            const char *path = (r.hit_idx == UINT32_MAX)
                ? v->batch->hits[v->groups[r.group_idx].first_hit_idx].path
                : v->batch->hits[r.hit_idx].path;
            if (v->snapshot) wui_tk_widget_focus(widget);
            v->pressed = true;
            v->pressed_row = ridx;
            v->started_dnd = begin_file_dnd_candidate(
                ide, widget, path, basename_of(path), false, false, p->pos);
            wui_tk_widget_capture_pointer(widget);
            wui_tk_widget_invalidate_flags(widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
            return true;
        }
    }

    bool clicked = false;
    if (!finish_dnd_candidate_event(ide, widget, ev, &v->pressed, &v->started_dnd, &clicked)) {
        if (ev->kind == WUI_TK_EVENT_CAPTURE_LOST && v->pressed_row != SIZE_MAX) {
            v->pressed_row = SIZE_MAX;
            wui_tk_widget_invalidate_flags(widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
        }
        return false;
    }
    size_t ridx = v->pressed_row;
    v->pressed_row = SIZE_MAX;
    wui_tk_widget_invalidate_flags(widget, WUI_TK_WIDGET_INVALIDATE_PAINT);

    if (clicked && ridx < v->row_count && search_view_hits_valid(v) &&
        search_view_row_at(widget, v, event->pos) == ridx) {
        activate_search_row(v, ridx);
    }
    return true;
}

static wui_tk_cursor search_view_cursor(const wui_tk_widget *widget, wui_tk_vec2f pos)
{
    const search_results_view *v = WUI_TK_CONTAINER_OF(widget, search_results_view, widget);
    if (!search_view_hits_valid(v)) {
        return WUI_TK_CURSOR_AUTO;
    }
    return search_view_row_at(widget, v, pos) != SIZE_MAX
        ? WUI_TK_CURSOR_HAND : WUI_TK_CURSOR_AUTO;
}

static const char *search_view_tooltip(const wui_tk_widget *widget, wui_tk_vec2f pos)
{
    search_results_view *v = (search_results_view *)WUI_TK_CONTAINER_OF(
        widget, search_results_view, widget);
    if (!search_view_hits_valid(v)) {
        return NULL;
    }
    size_t ridx = search_view_row_at(widget, v, pos);
    if (ridx == SIZE_MAX) {
        return NULL;
    }
    const search_vis_row r = v->rows[ridx];
    if (r.hit_idx == UINT32_MAX) {
        const char *p = v->batch->hits[v->groups[r.group_idx].first_hit_idx].path;
        if (!p || !p[0]) {
            return NULL;
        }
        snprintf(v->tooltip_buf, sizeof(v->tooltip_buf), "%s",
                 rel_path_from_roots(v->ide, p));
        return v->tooltip_buf;
    }
    const wsap_project_search_hit *h = &v->batch->hits[r.hit_idx];
    if (!h->path || !h->path[0]) {
        return NULL;
    }
    snprintf(v->tooltip_buf, sizeof(v->tooltip_buf), "%s:%u:%u",
             rel_path_from_roots(v->ide, h->path), h->line, h->col);
    return v->tooltip_buf;
}

static void search_view_destroy(wui_tk_widget *widget)
{
    search_results_view *v = WUI_TK_CONTAINER_OF(widget, search_results_view, widget);
    release_search_batch(v->batch);
    free(v->groups);
    free(v->ordered_hits);
    free(v->rows);
    v->groups = NULL;
    v->ordered_hits = NULL;
    v->rows = NULL;
}

static const wui_tk_widget_ops WSAP_SEARCH_RESULTS_OPS = {
    .name = "wsap_search_results_view",
    .measure = search_view_measure,
    .content_size = search_view_content_size,
    .event = search_view_event,
    .paint = search_view_paint,
    .cursor = search_view_cursor,
    .tooltip = search_view_tooltip,
    .destroy = search_view_destroy,
};

static search_results_view *create_search_results_view(wsap_ide *ide, panel_extra_state *ps, bool snapshot)
{
    if (!ide || !ide->project_hits || ide->project_hit_count == 0u) {
        return NULL;
    }
    size_t hcount = ide->project_hit_count;
    if (!ps->batch) {
        ps->batch = malloc(sizeof(*ps->batch));
        if (!ps->batch) return NULL;
        *ps->batch = (search_batch){ .hits = ide->project_hits, .count = hcount, .refs = 1 };
    }
    uint32_t *hit_group = malloc(hcount * sizeof(*hit_group));
    if (!hit_group) {
        return NULL;
    }

    size_t total_vis = 0, gcount = 0;
    search_group_entry *groups = search_groups(ide, ps, &gcount, hit_group, &total_vis);
    if (total_vis == 0u || gcount == 0u) {
        free(groups);
        free(hit_group);
        return NULL;
    }

    /* Pass 2: O(N) counting-sort scatter of hit indices into contiguous per-group spans. */
    uint32_t *ordered = malloc(total_vis * sizeof(*ordered));
    uint32_t *cursors = malloc(gcount * sizeof(*cursors));
    size_t slots = search_preview_slots(total_vis, gcount);
    search_results_view *v = calloc(1u, sizeof(*v) + slots * sizeof(*v->previews) +
                                       (snapshot ? hcount : 0));
    if (!ordered || !cursors || !v) {
        free(ordered);
        free(cursors);
        free(v);
        free(groups);
        free(hit_group);
        return NULL;
    }
    uint32_t off = 0u;
    for (size_t g = 0u; g < gcount; g++) {
        groups[g].first_ord = off;
        cursors[g] = off;
        off += groups[g].hit_count;
    }
    for (size_t i = 0u; i < hcount; i++) {
        uint32_t g = hit_group[i];
        if (g < gcount) {
            ordered[cursors[g]++] = (uint32_t)i;
        }
    }
    free(cursors);
    free(hit_group);

    v->ide = ide;
    v->batch = ps->batch;
    ++v->batch->refs;
    v->snapshot = snapshot;
    v->collapsed = snapshot ? (uint8_t *)(v->previews + slots) : ps->search_group_collapsed;
    v->groups = groups;
    v->group_count = gcount;
    v->ordered_hits = ordered;
    v->total_hits = total_vis;
    v->hovered_row = SIZE_MAX;
    v->pressed_row = SIZE_MAX;
    wui_tk_widget_init(&v->widget, &WSAP_SEARCH_RESULTS_OPS, v);
    v->widget.impl.owns_storage = true;
    wui_tk_widget_set_class(&v->widget, "ide-scroll-list");
    search_view_rebuild_rows(v);
    if (!v->row_count) {
        wui_tk_widget_destroy(&v->widget);
        return NULL;
    }
    v->selected_row = snapshot ? 1u : SIZE_MAX;
    wui_tk_widget_set_focusable(&v->widget, snapshot);
    return v;
}

static bool mount_search_results(wui_tk_widget *parent, search_results_view *view, bool truncated)
{
    char summary[128];
    snprintf(summary, sizeof(summary), "%zu result%s in %zu file%s%s",
             view->total_hits, view->total_hits == 1u ? "" : "s",
             view->group_count, view->group_count == 1u ? "" : "s",
             truncated ? " (truncated)" : "");
    wui_tk_label *count = wui_tk_label_new(parent, summary);
    wui_tk_widget_set_class(wui_tk_label_widget(count), "ide-panel-summary");
    if (wui_tk_widget_add_child(parent, &view->widget)) return true;
    wui_tk_widget_destroy(&view->widget);
    return false;
}

wui_tk_widget *wsap_panels_build_search_results(wsap_ide *ide)
{
    panel_extra_state *ps = panel_extra_for(ide);
    if (!ps || !ps->submitted_query || !ide->project_hit_count) return NULL;
    wui_tk_widget *root = wui_tk_column_new(NULL);
    if (!root) return NULL;
    wui_tk_widget_set_class(root, "ide-pane-content");
    search_results_view *view = create_search_results_view(ide, ps, true);
    if (!view || !mount_search_results(root, view, ps->search_truncated)) {
        wui_tk_widget_destroy(root);
        return NULL;
    }
    return root;
}

void wsap_panels_open_search_results(wsap_ide *ide)
{
    panel_extra_state *ps = panel_extra_for(ide);
    if (!ps) return;
    if (!ps->inputs[FIELD_QUERY] || !*wui_tk_input_text(ps->inputs[FIELD_QUERY])) {
        wsap_panels_open_search(ide, ide->project_search_dir);
        return;
    }
    if (!ps->submitted_query || ps->search_cancelled ||
        strcmp(ps->submitted_query, wui_tk_input_text(ps->inputs[FIELD_QUERY]))) {
        wsap_panels_run_project_search(ide);
        if (!ps->submitted_query) return;
    }
    /* The ticker opens the tab only while Search still has focus. A command
     * from the editor can also finish the search as the panel opens. */
    if (ps->search_running && !ps->search_cancelling && ide->focus_part != WSAP_FOCUS_SEARCH_PANEL)
        wsap_ide_focus_dock_panel(ide, WSAP_PANEL_SEARCH);
    if (ps->search_running) {
        if (!ps->search_cancelling) ps->open_results_on_finish = true;
        return;
    }
    ps->open_results_on_finish = false;
    if (!ide->project_hit_count) {
        wsap_ide_show_toast(ide, "No matches to open", NULL);
        return;
    }
    if (!wsap_ide_open_special_tab(ide, WSAP_ITEM_SEARCH_RESULTS, ps->submitted_query, NULL))
        wsap_ide_show_toast(ide, "No results available for these filters", NULL);
}

static void build_left_search(wsap_ide *ide, wui_tk_widget *parent)
{
    panel_extra_state *ps = panel_extra_for(ide);
    if (!ps) {
        return;
    }
    (void)harvest_search_job(ide, ps, false);
    wui_tk_widget *toolbar = wui_tk_row_new(parent);
    wui_tk_widget_set_class(toolbar, "ide-panel-toolbar");
    wui_tk_label *title = wui_tk_label_new(toolbar, "Search");
    wui_tk_widget_set_class(wui_tk_label_widget(title), "ide-panel-heading");
    wui_tk_label_set_wrap(title, WUI_TK_LABEL_ELLIPSIS);
    if (ps->search_running) {
        wui_tk_button *cancel = add_svg_btn(ide, toolbar,
            ps->search_cancelling ? "Canceling Search" : "Cancel Search",
            WSAP_ICON_SEARCH_STOP, NULL, NULL, search_cancel_cb, ide, 0);
        wui_tk_widget_set_disabled(wui_tk_button_widget(cancel), ps->search_cancelling);
    } else {
        add_svg_btn(ide, toolbar, "Run Search", WSAP_ICON_REFRESH, NULL, NULL, search_go_cb, ide, 0);
    }
    add_svg_btn(ide, toolbar, "Clear Search Results", WSAP_ICON_CLEAR_ALL,
                NULL, NULL, clear_search_clicked, ide, 0);
    bool filtered = ide->project_search_opts.include_ignored ||
                    *wui_tk_input_text(ps->inputs[FIELD_INCLUDE]) ||
                    *wui_tk_input_text(ps->inputs[FIELD_EXCLUDE]);
    add_search_action(ide, toolbar, "Toggle Search Details", WSAP_ICON_FILTER,
                      ide->project_search_show_filters || filtered, WSAP_ACT_PROJECT_SEARCH_TOGGLE_FILTERS);
    add_search_action(ide, toolbar, ide->project_search_expand_all ? "Collapse All" : "Expand All",
                      ide->project_search_expand_all ? WSAP_ICON_COLLAPSE : WSAP_ICON_EXPAND,
                      false, WSAP_ACT_PROJECT_SEARCH_TOGGLE_ALL_SEARCH_RESULTS);

    wui_tk_widget *row = wui_tk_row_new(parent);
    wui_tk_widget_set_class(row, "ide-project-query");
    add_svg_btn(ide, row, ps->search_replace_open ? "Hide Replace" : "Show Replace",
                ps->search_replace_open ? WSAP_ICON_CHEVRON_DOWN : WSAP_ICON_CHEVRON_RIGHT,
                "ide-icon-btn ide-search-disclosure", NULL, search_replace_toggle, ide, 0);
    wui_tk_input *in = mount_dock_input(ide, row, FIELD_QUERY, "Search");
    wui_tk_input_on_change(in, search_input_change_cb, ide);
    wui_tk_input_on_submit(in, search_input_submit_cb, ide);
    ide->dock_search_input = in;
    add_search_action(ide, row, "Match Case", WSAP_ICON_CASE_SENSITIVE,
                      ide->project_search_opts.case_sensitive, WSAP_ACT_SEARCH_TOGGLE_CASE_SENSITIVE);
    add_search_action(ide, row, "Match Whole Word", WSAP_ICON_WHOLE_WORD,
                      ide->project_search_opts.whole_word, WSAP_ACT_SEARCH_TOGGLE_WHOLE_WORD);
    add_search_action(ide, row, "Use Regular Expression", WSAP_ICON_REGEX,
                      ide->project_search_opts.regex, WSAP_ACT_SEARCH_TOGGLE_REGEX);

    if (ps->search_replace_open) {
        wui_tk_widget *replace = wui_tk_row_new(parent);
        wui_tk_widget_set_class(replace, "ide-project-query inset");
        wui_tk_input *replacement = mount_dock_input(ide, replace, FIELD_REPLACE, "Replace");
        wui_tk_input_on_change(replacement, search_replace_or_filter_change_cb, ide);
        wui_tk_input_on_submit(replacement, search_replace_submit_cb, ide);
        ps->preserve_button = add_svg_btn(ide, replace, "AB", WSAP_ICON_PRESERVE_CASE,
            "ide-search-opt", "Preserve Case (ASCII literals)", search_action_clicked,
            ide, WSAP_ACT_SEARCH_TOGGLE_PRESERVE_CASE);
        sync_preserve_button(ide, ps);
        add_svg_btn(ide, replace, "Replace All", WSAP_ICON_REPLACE_ALL,
                    NULL, NULL, search_replace_all_btn_cb, ide, 0);
    }
    if (ide->project_search_dir) {
        const char *directory = ide->project_search_dir;
        const char *root = wsap_project_root_for_path(ide->project, directory);
        const char *name = root && wsap_project_root_count(ide->project) > 1
                         ? directory + (basename_of(root) - root)
                         : wsap_project_relative_path(ide->project, directory, directory);
        wui_tk_widget *scope = wui_tk_row_new(parent);
        wui_tk_widget_set_class(scope, "ide-search-scope");
        wui_tk_widget_set_tooltip(scope, directory);
        wsap_icon_add_widget(ide->icon_cache, scope, WSAP_ICON_FOLDER, ide->theme->fg_muted, 16, "ide-row-icon");
        wui_tk_label *path = wui_tk_label_new(scope, !strcmp(name, ".") ? basename_of(directory) : name);
        wui_tk_label_set_wrap(path, WUI_TK_LABEL_ELLIPSIS);
        wui_tk_widget_set_class(wui_tk_label_widget(path), "ide-panel-heading");
        add_svg_btn(ide, scope, "Search All Folders", WSAP_ICON_CLOSE, NULL, NULL,
                    clear_search_directory, ide, 0u);
    }
    if (ide->project_search_show_filters) {
        wui_tk_widget *include = wui_tk_row_new(parent);
        wui_tk_widget_set_class(include, "ide-project-query inset");
        wui_tk_input *iin = mount_dock_input(ide, include, FIELD_INCLUDE, "Files to include");
        wui_tk_widget_set_tooltip(wui_tk_input_widget(iin), "Include files matching globs such as *.c, *.h");
        wui_tk_input_on_change(iin, search_replace_or_filter_change_cb, ide);
        wui_tk_widget *exclude = wui_tk_row_new(parent);
        wui_tk_widget_set_class(exclude, "ide-project-query inset");
        wui_tk_input *ein = mount_dock_input(ide, exclude, FIELD_EXCLUDE, "Files to exclude");
        wui_tk_widget_set_tooltip(wui_tk_input_widget(ein), "Exclude files matching globs such as build/*, *.o");
        wui_tk_input_on_change(ein, search_replace_or_filter_change_cb, ide);
        add_search_action(ide, exclude, "Include Ignored Files", WSAP_ICON_EYE,
                          ide->project_search_opts.include_ignored, WSAP_ACT_SEARCH_TOGGLE_INCLUDE_IGNORED);
    }

    if (ps->search_running) {
        wui_tk_widget *list = wui_tk_column_new(parent);
        wui_tk_widget_set_class(list, "ide-scroll-list");
        assign_left_list(ide, list, WSAP_PANEL_SEARCH);
        wake_panel_async_ticker(ide, ps);
        add_empty_state(list, ps->search_cancelling
            ? "Canceling search..." : "Searching across project roots...");
        return;
    }

    if (ide->project_hit_count == 0u) {
        wui_tk_widget *list = wui_tk_column_new(parent);
        wui_tk_widget_set_class(list, "ide-scroll-list");
        assign_left_list(ide, list, WSAP_PANEL_SEARCH);
        add_empty_state(list, ps->search_cancelled
            ? "Search canceled"
            : (ps->submitted_query ? "No matches found" : "Enter a query and press Enter"));
        return;
    }

    search_results_view *view = create_search_results_view(ide, ps, false);
    if (!view) {
        wui_tk_widget *list = wui_tk_column_new(parent);
        wui_tk_widget_set_class(list, "ide-scroll-list");
        assign_left_list(ide, list, WSAP_PANEL_SEARCH);
        add_empty_state(list, "No results for these filters");
        return;
    }

    if (mount_search_results(parent, view, ps->search_truncated))
        assign_left_list(ide, &view->widget, WSAP_PANEL_SEARCH);
}

/* Git panel callbacks */

static const char *git_status_badge(uint32_t flags)
{
    if (flags & WSAP_GIT_STATUS_CONFLICTED) return "C";
    if (flags & WSAP_GIT_STATUS_DELETED) return "D";
    if (flags & WSAP_GIT_STATUS_RENAMED) return "R";
    /* Check untracked before new: libgit2 status sets both flags for untracked files. */
    if (flags & WSAP_GIT_STATUS_UNTRACKED) return "U";
    if (flags & WSAP_GIT_STATUS_NEW) return "A";
    if (flags & WSAP_GIT_STATUS_MODIFIED) return "M";
    if (flags & WSAP_GIT_STATUS_STAGED) return "S";
    return " ";
}

static git_draft *draft_for_workdir(panel_extra_state *ps, const char *workdir)
{
    if (!workdir) return NULL;
    for (git_draft *d = ps->drafts; d; d = d->next)
        if (!strcmp(d->workdir, workdir)) return d;
    git_draft *draft = calloc(1, sizeof(*draft));
    if (!draft) return NULL;
    draft->workdir = strdup(workdir);
    if (!draft->workdir) {
        free(draft);
        return NULL;
    }
    draft->next = ps->drafts;
    ps->drafts = draft;
    return draft;
}

void wsap_panels_git_repository_changed(wsap_ide *ide, bool moved)
{
    panel_extra_state *ps = panel_extra_for(ide);
    if (!ps) return;
    const char *wd = wsap_git_workdir(ide->git);
    git_draft *old = ps->active_draft;
    if (old && wd && !strcmp(old->workdir, wd)) return;
    if (old && wd && moved) {
        char *path = strdup(wd);
        if (path) {
            free(old->workdir);
            old->workdir = path;
        }
    }
    git_draft *next = draft_for_workdir(ps, wd);
    wui_tk_widget *input = wui_tk_input_widget(*dock_input_slot(ps, FIELD_COMMIT));
    bool focused = wui_tk_widget_has_focus(input);
    if (input && input->parent) wui_tk_widget_remove_child(input->parent, input);
    ide->dock_commit_input = NULL;
    ps->active_draft = next;
    if (ide->prompt_kind == WSAP_PROMPT_GIT_COMMIT || ide->prompt_kind == WSAP_PROMPT_GIT_AMEND ||
        ide->prompt_kind == WSAP_PROMPT_BRANCH_CREATE || ide->prompt_kind == WSAP_PROMPT_WORKTREE_ADD ||
        ide->modal_kind == WSAP_MODAL_BRANCHES)
        wsap_modals_close(ide);
    wsap_history_clear(ide);
    free(ps->history_path);
    ps->history_path = NULL;
    wui_tk_input_set_text(ps->inputs[FIELD_HISTORY], "");
    ide->git_history_selected[0] = '\0';
    ps->git_expanded_valid = false;
    ps->git_selected_rel[0] = '\0';
    ps->git_position = 0;
    ps->git_move = WSAP_ACT_NONE;
    wsap_panels_rebuild_for(ide, WSAP_PANEL_GIT);
    if (focused && ide->dock_commit_input)
        wui_tk_widget_focus(wui_tk_input_widget(ide->dock_commit_input));
}

void wsap_panels_git_clear_draft(wsap_ide *ide)
{
    panel_extra_state *ps = panel_extra_for(ide);
    if (ps) wui_tk_input_set_text(*dock_input_slot(ps, FIELD_COMMIT), "");
}

bool wsap_panels_git_commit(wsap_ide *ide, bool amend, const char *message)
{
    panel_extra_state *ps = panel_extra_for(ide);
    if (!ps) return false;
    if (!ide->git) {
        wsap_ide_show_toast(ide, "No Git repository open", NULL);
        return false;
    }
    const char *text = message ? message : wui_tk_input_text(*dock_input_slot(ps, FIELD_COMMIT));
    const char *title = amend ? "Amend Commit Message" : "Commit Message";
    wsap_prompt_kind prompt = amend ? WSAP_PROMPT_GIT_AMEND : WSAP_PROMPT_GIT_COMMIT;
    if (!*text) {
        wsap_git_head_id(ide->git, ps->git_prompt_head);
        wsap_modals_open_prompt(ide, prompt, title, "");
        return false;
    }
    if (message) {
        char head[65] = {0};
        wsap_git_head_id(ide->git, head);
        if (strcmp(head, ps->git_prompt_head)) {
            copy_str(ps->git_prompt_head, sizeof(ps->git_prompt_head), head);
            wsap_modals_open_prompt(ide, prompt, title, message);
            wsap_ide_show_toast(ide, "HEAD changed. Review the new commit before continuing.", NULL);
            return false;
        }
    }
    char hash[41] = {0};
    if (wsap_git_commit(ide->git, text, amend, hash) != WSAP_GIT_OK) {
        if (message) wsap_modals_open_prompt(ide, prompt, title, message);
        const char *err = wsap_git_last_error(ide->git);
        wsap_ide_show_toast(ide, err && *err ? err : "Commit failed", NULL);
        return false;
    }
    wsap_panels_git_clear_draft(ide);
    char msg[96];
    snprintf(msg, sizeof(msg), "%s %.10s", amend ? "Amended" : "Committed", hash);
    wsap_ide_show_toast(ide, msg, NULL);
    wsap_panels_git_refresh(ide, WSAP_ACT_NONE);
    return true;
}

void wsap_panels_git_sync(wsap_ide *ide, wsap_git_async_op op)
{
    panel_extra_state *ps = panel_extra_for(ide);
    if (!ps || !ide->git) {
        wsap_ide_show_toast(ide, "No Git repository open", NULL);
        return;
    }
    if (ps->git_job) {
        wsap_ide_show_toast(ide, "Git remote operation already running", NULL);
        return;
    }
    wake_panel_async_ticker(ide, ps);
    ps->git_job = wsap_git_async_start(ide->git, op, NULL, NULL);
    if (!ps->git_job) {
        wsap_ide_show_toast(ide, "Failed to start Git operation", NULL);
    } else if (!ps->ticker) {
        finish_git_job(ide, ps);
    } else {
        wsap_ide_show_toast(ide, git_async_op_busy(op), NULL);
        wsap_panels_rebuild_for(ide, WSAP_PANEL_GIT);
    }
}

static void git_more_actions(wui_tk_button *btn, void *ud);

static void git_commit_submit_cb(wui_tk_input *in, void *ud)
{
    (void)in;
    wsap_panels_git_commit(ud, false, NULL);
}

static void git_section_toggle(wui_tk_button *btn, void *ud)
{
    panel_extra_state *ps = panel_extra_for(ud);
    uintptr_t sec = (uintptr_t)wui_tk_button_widget(btn)->userdata;
    if (!ps || sec >= 3) return;
    ps->git_sec_collapsed[sec] = !ps->git_sec_collapsed[sec];
    wsap_panels_rebuild_for(ud, WSAP_PANEL_GIT);
}

typedef struct git_change_ctx {
    wsap_ide *ide;
    const char *rel_path;
    size_t position;
    uint64_t patch_hash;
    uint32_t hunk_idx;
    bool staged;
    bool untracked;
    bool deleted;
    bool pressed;
    bool started_dnd;
} git_change_ctx;

/* A row and its buttons share the same path, hunk index and patch version. */
static git_change_ctx *git_row_context(wui_tk_widget *row, wsap_ide *ide, const char *path,
                                       bool staged, bool untracked, uint32_t hunk, uint64_t hash)
{
    size_t len = strlen(path) + 1;
    git_change_ctx *ctx = calloc(1, sizeof(*ctx) + len);
    if (!ctx) return NULL;
    ctx->ide = ide;
    ctx->rel_path = memcpy(ctx + 1, path, len);
    ctx->staged = staged;
    ctx->untracked = untracked;
    ctx->hunk_idx = hunk;
    ctx->patch_hash = hash;
    wui_tk_widget_set_destroy_observer(row, free_ud_cb, ctx);
    return ctx;
}

static void git_remember_status(panel_extra_state *ps, const char *rel, int section)
{
    copy_str(ps->git_selected_rel, sizeof(ps->git_selected_rel), rel);
    ps->git_section = section;
}

static void git_expand_btn_cb(wui_tk_button *btn, void *ud)
{
    (void)btn;
    git_change_ctx *ctx = ud;
    if (!ctx || !ctx->ide || !ctx->rel_path) {
        return;
    }
    panel_extra_state *ps = panel_extra_for(ctx->ide);
    if (!ps) {
        return;
    }
    git_remember_status(ps, ctx->rel_path, ctx->staged ? 0 : ctx->untracked ? 2 : 1);
    bool same = ps->git_expanded_valid &&
                ps->git_expanded_staged == ctx->staged &&
                strcmp(ps->git_expanded_rel, ctx->rel_path) == 0;
    if (same) {
        ps->git_expanded_valid = false;
        ps->git_expanded_rel[0] = '\0';
    } else {
        ps->git_expanded_valid = true;
        ps->git_expanded_staged = ctx->staged;
        copy_str(ps->git_expanded_rel, sizeof(ps->git_expanded_rel), ctx->rel_path);
    }
    wsap_panels_rebuild_for(ctx->ide, WSAP_PANEL_GIT);
}

static bool git_row_key(wsap_ide *ide, const wui_tk_key_event *key)
{
    if (!key->pressed || key->mods & (WUI_TK_UI_MOD_CTRL | WUI_TK_UI_MOD_SUPER)) return false;
    /* The root shortcut capture leaves unmodified Space to the focused row. */
    if (!key->mods && (key->text == ' ' || (!key->text && key->keycode == ' ')))
        return wsap_ide_handle_key(ide, key);
    wsap_action_id action;
    switch (key->key) {
    case WUI_TK_UI_KEY_UP: action = WSAP_ACT_GIT_PANEL_PREVIOUS_ENTRY; break;
    case WUI_TK_UI_KEY_DOWN: action = WSAP_ACT_GIT_PANEL_NEXT_ENTRY; break;
    case WUI_TK_UI_KEY_HOME: action = WSAP_ACT_GIT_PANEL_FIRST_ENTRY; break;
    case WUI_TK_UI_KEY_END: action = WSAP_ACT_GIT_PANEL_LAST_ENTRY; break;
    case WUI_TK_UI_KEY_ESCAPE: action = WSAP_ACT_MENU_CANCEL; break;
    case WUI_TK_UI_KEY_ENTER:
    case WUI_TK_UI_KEY_KP_ENTER:
        action = key->mods & WUI_TK_UI_MOD_ALT ? WSAP_ACT_MENU_SECONDARY_CONFIRM : WSAP_ACT_MENU_CONFIRM;
        break;
    default: return false;
    }
    return wsap_panels_git_list_action(ide, action);
}

static bool git_row_event_cb(wui_tk_widget *widget, const wui_tk_ui_event *ev, void *ud)
{
    git_change_ctx *ctx = ud;
    if (!ctx || !ctx->ide || !ev) return false;
    wsap_ide *ide = ctx->ide;
    if (ev->kind == WUI_TK_EVENT_FOCUS_IN) wsap_ide_record_dock_focus(ide, widget);
    if (ev->kind == WUI_TK_EVENT_KEY) return git_row_key(ide, &ev->data.key);
    if (ev->kind == WUI_TK_EVENT_POINTER && ev->data.pointer.kind == WUI_TK_POINTER_PRESS &&
        ev->data.pointer.button == WUI_TK_POINTER_BUTTON_PRIMARY) {
        ctx->pressed = true;
        char path[PATH_MAX] = { 0 };
        if (!ctx->deleted)
            join_abs_path(path, sizeof(path), wsap_git_workdir(ide->git), ctx->rel_path);
        ctx->started_dnd = begin_file_dnd_candidate(
            ide, widget, path, basename_of(ctx->rel_path), false, false, ev->data.pointer.pos);
        wui_tk_widget_capture_pointer(widget);
        return true;
    }
    bool clicked = false;
    if (!finish_dnd_candidate_event(ide, widget, ev, &ctx->pressed, &ctx->started_dnd, &clicked))
        return false;
    if (clicked) {
        char rel[PATH_MAX];
        copy_str(rel, sizeof(rel), ctx->rel_path);
        git_remember_status(panel_extra_for(ide), rel, ctx->staged ? 0 : ctx->untracked ? 2 : 1);
        if (!wsap_ide_open_git_diff(ide, rel, ctx->staged)) wsap_panels_rebuild_for(ide, WSAP_PANEL_GIT);
    }
    return true;
}

static void git_stash_save_cb(wui_tk_button *btn, void *ud)
{
    (void)btn;
    wsap_ide *ide = ud;
    if (!ide || !ide->git) {
        return;
    }
    const char *msg = wui_tk_input_text(ide->dock_commit_input);
    wsap_git_err err = wsap_git_stash_save(ide->git, *msg ? msg : NULL, true);
    if (err == WSAP_GIT_OK) {
        wsap_panels_git_clear_draft(ide);
        wsap_ide_show_toast(ide, "Saved changes to stash", NULL);
    } else {
        wsap_ide_show_toast(ide, wsap_git_last_error(ide->git), NULL);
    }
    wsap_panels_git_refresh(ide, WSAP_ACT_NONE);
}

static bool git_in_section(uint32_t flags, int section)
{
    if (section == 0) return flags & WSAP_GIT_STATUS_STAGED;
    if (section == 2) return (flags & WSAP_GIT_STATUS_UNTRACKED) && !(flags & WSAP_GIT_STATUS_STAGED);
    return (flags & (WSAP_GIT_STATUS_UNSTAGED | WSAP_GIT_STATUS_CONFLICTED)) ||
           !(flags & (WSAP_GIT_STATUS_STAGED | WSAP_GIT_STATUS_UNTRACKED));
}

static bool git_path_status(wsap_ide *ide, const char *rel, uint32_t *flags)
{
    wsap_git_status_entry *entries = NULL;
    size_t count = 0;
    if (wsap_git_status(ide->git, &entries, &count) != WSAP_GIT_OK) return false;
    bool found = false;
    for (size_t i = 0; i < count; ++i) {
        if (entries[i].path && !strcmp(entries[i].path, rel)) {
            *flags = entries[i].status_flags;
            found = true;
            break;
        }
    }
    wsap_git_status_free(entries, count);
    return found;
}

static bool git_path_in_section(wsap_ide *ide, const char *rel, int section)
{
    uint32_t flags;
    return git_path_status(ide, rel, &flags) && git_in_section(flags, section);
}

static bool git_patch_version(wsap_ide *ide, const char *rel, bool staged, uint64_t *version)
{
    wsap_git_diff diff = {0};
    bool ok = wsap_git_diff_file(ide->git, rel, staged, &diff) == WSAP_GIT_OK &&
              diff.patch && *diff.patch;
    if (ok) *version = editor_file_hash(diff.patch, strlen(diff.patch));
    wsap_git_diff_free(&diff);
    return ok;
}

static bool git_discard_version(wsap_ide *ide, const git_discard_target *target,
                                uint64_t *stamp, uint64_t *version)
{
    char path[PATH_MAX];
    join_abs_path(path, sizeof(path), wsap_git_workdir(ide->git), target->rel);
    if (!*path || strcmp(path, target->path) ||
        !git_path_in_section(ide, target->rel, target->untracked ? 2 : 1)) return false;
    *stamp = 0;
    if (!editor_file_entry_stamp(path, true, stamp) && (target->untracked || errno != ENOENT))
        return false;
    return git_patch_version(ide, target->rel, false, version);
}

static void git_stale_target(wsap_ide *ide)
{
    wsap_ide_show_toast(ide, "The working tree or index changed. Review the diff again.", NULL);
    wsap_panels_git_refresh(ide, WSAP_ACT_NONE);
}

static void git_discard_confirmed_cb(void *ud)
{
    wsap_ide *ide = ud;
    panel_extra_state *ps = panel_extra_for(ide);
    if (!ps || !ps->discard.rel[0]) return;
    git_discard_target target = ps->discard;
    ps->discard = (git_discard_target){0};
    uint64_t stamp, version;
    /* The index can change the hunk at the same position without touching the file. */
    if (!ide->git || !git_discard_version(ide, &target, &stamp, &version) ||
        stamp != target.file_stamp || version != target.patch_hash) {
        git_stale_target(ide);
        return;
    }
    bool ok;
    if (target.untracked) {
        ok = ide->project && wsap_project_trash(ide->project, target.path);
        wsap_ide_show_toast(ide, ok ? "Moved untracked file to trash"
                                    : "Failed to trash untracked file", NULL);
    } else {
        wsap_git_err err = target.is_hunk ? wsap_git_discard_hunk(ide->git, target.rel, target.hunk_idx)
                                          : wsap_git_restore_file(ide->git, target.rel);
        ok = err == WSAP_GIT_OK;
        const char *success = target.is_hunk ? "Discarded hunk" : "Discarded file changes";
        wsap_ide_show_toast(ide, ok ? success : wsap_git_last_error(ide->git), NULL);
    }
    /* The watcher reloads every clean copy and flags conflicts in dirty copies. */
    if (ok) ide->watch_check_due_ms = 0;
    wsap_panels_git_refresh(ide, ok && target.advance ? WSAP_ACT_GIT_RESTORE_AND_NEXT : WSAP_ACT_NONE);
}

static void queue_git_discard_confirm(const git_change_ctx *ctx, bool is_hunk, bool advance)
{
    if (!ctx || !ctx->ide || !ctx->ide->git || !ctx->rel_path || !ctx->rel_path[0]) return;
    wsap_ide *ide = ctx->ide;
    const char *rel = ctx->rel_path;
    panel_extra_state *ps = panel_extra_for(ide);
    if (!ps) return;
    git_discard_target *target = &ps->discard;
    *target = (git_discard_target){
        .untracked = ctx->untracked, .is_hunk = is_hunk, .hunk_idx = ctx->hunk_idx, .advance = advance,
    };
    join_abs_path(target->path, sizeof(target->path), wsap_git_workdir(ide->git), rel);
    copy_str(target->rel, sizeof(target->rel), rel);
    if (!git_discard_version(ide, target, &target->file_stamp, &target->patch_hash) ||
        (is_hunk && target->patch_hash != ctx->patch_hash)) {
        *target = (git_discard_target){0};
        git_stale_target(ide);
        return;
    }
    char msg[260];
    if (ctx->untracked) {
        snprintf(msg, sizeof(msg), "Move untracked file \"%s\" to trash?",
                 basename_of(rel));
    } else if (is_hunk) {
        snprintf(msg, sizeof(msg),
                 "Discard hunk %u in \"%s\"? This cannot be undone.",
                 ctx->hunk_idx + 1u, basename_of(rel));
    } else {
        snprintf(msg, sizeof(msg),
                 "Discard changes in \"%s\"? This cannot be undone.",
                 basename_of(rel));
    }
    wsap_modals_confirm_action(ide,
                               ctx->untracked ? "Trash Untracked File"
                               : is_hunk ? "Discard Hunk" : "Discard Changes",
                               msg,
                               ctx->untracked ? "Trash" : "Discard",
                               git_discard_confirmed_cb, ide);
}

void wsap_panels_git_restore(wsap_ide *ide, const char *path, bool advance)
{
    if (!ide || !ide->git || !path) return;
    uint32_t flags;
    if (!git_path_status(ide, path, &flags) ||
        !(flags & (WSAP_GIT_STATUS_UNTRACKED | WSAP_GIT_STATUS_UNSTAGED))) {
        wsap_ide_show_toast(ide, "No unstaged changes to restore", NULL);
        return;
    }
    queue_git_discard_confirm(&(git_change_ctx){
        .ide = ide, .rel_path = path, .untracked = git_in_section(flags, 2),
    }, false, advance);
}

void wsap_panels_git_change(wsap_ide *ide, const char *path, bool staged, bool untracked,
                            uint32_t hunk, uint64_t patch_hash, bool discard)
{
    if (!ide || !ide->git || !path || !*path) return;
    bool whole = hunk == WSAP_DIFF_NONE;
    if (discard) {
        git_change_ctx ctx = {
            .ide = ide, .rel_path = path, .staged = staged, .untracked = untracked,
            .hunk_idx = whole ? 0u : hunk, .patch_hash = patch_hash,
        };
        queue_git_discard_confirm(&ctx, !whole, false);
        return;
    }
    wsap_git_err err;
    if (whole) {
        err = staged ? wsap_git_unstage_file(ide->git, path) : wsap_git_stage_file(ide->git, path);
    } else {
        uint64_t version;
        if (!git_patch_version(ide, path, staged, &version) || version != patch_hash) {
            git_stale_target(ide);
            return;
        }
        err = staged ? wsap_git_unstage_hunk(ide->git, path, hunk)
                     : wsap_git_stage_hunk(ide->git, path, hunk);
    }
    if (err != WSAP_GIT_OK) wsap_ide_show_toast(ide, wsap_git_last_error(ide->git), NULL);
    wsap_panels_git_refresh(ide, WSAP_ACT_NONE);
}

static void git_change_clicked(wui_tk_button *btn, void *ud)
{
    git_change_ctx *ctx = ud;
    wsap_panels_git_change(ctx->ide, ctx->rel_path, ctx->staged, ctx->untracked,
                           ctx->hunk_idx, ctx->patch_hash, wui_tk_button_widget(btn)->userdata != NULL);
}

static void git_open_file_clicked(wui_tk_button *button, void *ud)
{
    (void)button;
    git_change_ctx *ctx = ud;
    char path[PATH_MAX];
    join_abs_path(path, sizeof(path), wsap_git_workdir(ctx->ide->git), ctx->rel_path);
    if (path[0]) wsap_ide_open_file(ctx->ide, path, 0u, 0u);
}

static void git_change_buttons(wui_tk_widget *row, git_change_ctx *ctx)
{
    if (!ctx) return;
    bool file = ctx->hunk_idx == WSAP_DIFF_NONE;
    wsap_ide *ide = ctx->ide;
    if (file && !ctx->deleted)
        add_svg_btn(ide, row, "Open File", WSAP_ICON_OPEN_FILE, NULL, NULL, git_open_file_clicked, ctx, 0u);
    if (!ctx->staged) {
        const char *label = ctx->untracked ? "Move Untracked File to Trash"
                          : file ? "Discard Changes" : "Discard Hunk";
        add_svg_btn(ide, row, label, ctx->untracked ? WSAP_ICON_TRASH : WSAP_ICON_DISCARD,
                    NULL, NULL, git_change_clicked, ctx, 1u);
    }
    const char *stage = ctx->staged ? (file ? "Unstage File" : "Unstage Hunk")
                                    : (file ? "Stage File" : "Stage Hunk");
    add_svg_btn(ide, row, stage, ctx->staged ? WSAP_ICON_MINUS : WSAP_ICON_PLUS,
                NULL, NULL, git_change_clicked, ctx, 0u);
}

static void add_git_hunk_preview(wsap_ide *ide, wui_tk_widget *list,
                                 const char *rel_path, bool staged, bool untracked)
{
    wsap_git_diff diff = { 0 };
    wsap_git_err err = wsap_git_diff_file(ide->git, rel_path, staged, &diff);
    if (err != WSAP_GIT_OK || !diff.patch || !diff.patch[0]) {
        wsap_git_diff_free(&diff);
        wui_tk_label *el = wui_tk_label_new(list, "No inline diff available");
        if (el) {
            wui_tk_widget_set_class(wui_tk_label_widget(el), "ide-row ide-row-muted");
        }
        return;
    }

    const char *p = diff.patch;
    uint64_t patch_hash = editor_file_hash(p, strlen(p));
    size_t hidx = 0u;
    size_t omitted_hunks = 0u;
    while (*p) {
        const char *hdr_end = strchr(p, '\n');
        size_t hdr_len = hdr_end ? (size_t)(hdr_end - p) : strlen(p);
        if (hdr_len >= 3u && p[0] == '@' && p[1] == '@' && p[2] == ' ') {
            if (hidx >= WSAP_MAX_GIT_HUNKS) {
                omitted_hunks++;
                p = hdr_end ? hdr_end + 1 : p + hdr_len;
                continue;
            }
            size_t clean_len = hdr_len;
            if (clean_len > 0u && p[clean_len - 1u] == '\r') {
                clean_len--;
            }
            char full_hdr[192];
            size_t cp = clean_len < sizeof(full_hdr) - 1u ? clean_len : sizeof(full_hdr) - 1u;
            memcpy(full_hdr, p, cp);
            full_hdr[cp] = '\0';

            char short_hdr[64];
            const char *close_at = strstr(full_hdr + 3, " @@");
            size_t slen = close_at ? (size_t)((close_at + 3) - full_hdr) : cp;
            if (slen >= sizeof(short_hdr)) {
                slen = sizeof(short_hdr) - 1u;
            }
            memcpy(short_hdr, full_hdr, slen);
            short_hdr[slen] = '\0';

            wui_tk_widget *hrow = wui_tk_row_new(list);
            if (hrow) {
                wui_tk_widget_set_class(hrow, "ide-git-hunk");
                wui_tk_widget_set_tooltip(hrow, full_hdr);
                wui_tk_label *hl = wui_tk_label_new(hrow, short_hdr);
                wui_tk_label_set_wrap(hl, WUI_TK_LABEL_ELLIPSIS);
                wui_tk_widget_set_class(wui_tk_label_widget(hl), "ide-git-hunk-label");
                git_change_buttons(hrow, git_row_context(hrow, ide, rel_path, staged, untracked,
                                                         (uint32_t)hidx, patch_hash));
            }

            wui_tk_widget *code = wui_tk_column_new(list);
            if (code) {
                wui_tk_widget_set_class(code, "ide-diag-code");
            }
            p = hdr_end ? hdr_end + 1 : p + hdr_len;
            size_t shown = 0u;
            size_t omitted = 0u;
            while (*p) {
                if (strncmp(p, "@@ ", 3u) == 0 || strncmp(p, "diff --git ", 11u) == 0) {
                    break;
                }
                const char *lend = strchr(p, '\n');
                size_t llen = lend ? (size_t)(lend - p) : strlen(p);
                size_t lclean = llen;
                if (lclean > 0u && p[lclean - 1u] == '\r') {
                    lclean--;
                }
                if (code && shown < 24u) {
                    char lbuf[128];
                    size_t lcp = lclean < sizeof(lbuf) - 1u ? lclean : sizeof(lbuf) - 1u;
                    memcpy(lbuf, p, lcp);
                    lbuf[lcp] = '\0';
                    const char *lcls = (lcp > 0u && lbuf[0] == '+') ? "ide-tree-git-add"
                                     : (lcp > 0u && lbuf[0] == '-') ? "ide-tree-git-del"
                                     : "ide-row-muted";
                    wui_tk_label *ll = wui_tk_label_new(code, lbuf);
                    if (ll) {
                        wui_tk_widget_set_class(wui_tk_label_widget(ll), lcls);
                    }
                    shown++;
                } else {
                    omitted++;
                }
                p = lend ? lend + 1 : p + llen;
            }
            if (code && omitted > 0u) {
                char mbuf[48];
                snprintf(mbuf, sizeof(mbuf), "... %zu more lines", omitted);
                wui_tk_label *ml = wui_tk_label_new(code, mbuf);
                if (ml) {
                    wui_tk_widget_set_class(wui_tk_label_widget(ml), "ide-row-muted");
                }
            }
            hidx++;
            continue;
        }
        p = hdr_end ? hdr_end + 1 : p + hdr_len;
    }

    if (omitted_hunks > 0u) {
        char hbuf[96];
        snprintf(hbuf, sizeof(hbuf), "... %zu more hunk%s (click file to view full diff)",
                 omitted_hunks, omitted_hunks == 1u ? "" : "s");
        wui_tk_label *hl = wui_tk_label_new(list, hbuf);
        if (hl) {
            wui_tk_widget_set_class(wui_tk_label_widget(hl), "ide-row ide-row-muted");
        }
    }
    if (hidx == 0u) {
        wui_tk_label *el = wui_tk_label_new(list, "No inline hunks");
        if (el) {
            wui_tk_widget_set_class(wui_tk_label_widget(el), "ide-row ide-row-muted");
        }
    }
    wsap_git_diff_free(&diff);
}

static void git_sec_show_more_cb(wui_tk_button *btn, void *ud)
{
    wsap_ide *ide = ud;
    if (!ide || !btn) {
        return;
    }
    int sec = (int)(uintptr_t)wui_tk_button_widget(btn)->userdata;
    panel_extra_state *ps = panel_extra_for(ide);
    if (!ps || sec < 0 || sec >= 3) {
        return;
    }
    if (ps->git_sec_display_limit[sec] < SIZE_MAX - WSAP_MAX_GIT_SECTION_ROWS) {
        ps->git_sec_display_limit[sec] += WSAP_MAX_GIT_SECTION_ROWS;
    }
    wsap_panels_rebuild_for(ide, WSAP_PANEL_GIT);
}

static void mark_git_row(wui_tk_widget *row, bool selected)
{
    set_row_checked(row, selected);
    wui_tk_widget_set_focusable(row, selected);
}

static void add_git_status_row(wsap_ide *ide, wui_tk_widget *list,
                               const wsap_git_status_entry *ent,
                               int section, size_t position, bool reveal)
{
    bool staged = section == 0, untracked = section == 2;
    const char *path = ent->path ? ent->path : "";
    panel_extra_state *ps = panel_extra_for(ide);
    bool selected = ps && ps->git_position == position;
    bool expanded = ps && ps->git_expanded_valid &&
                    ps->git_expanded_staged == staged &&
                    path[0] && strcmp(ps->git_expanded_rel, path) == 0;
    wui_tk_widget *row = wui_tk_row_new(list);
    if (!row) {
        return;
    }
    wui_tk_widget_set_class(row, "ide-tree-row ide-git-file");
    wui_tk_widget_set_tooltip(row, path);
    git_change_ctx *ctx = git_row_context(row, ide, path, staged, untracked, WSAP_DIFF_NONE, 0u);
    if (ctx) {
        ctx->position = position;
        ctx->deleted = (ent->status_flags & WSAP_GIT_STATUS_DELETED) != 0u;
        if (selected) {
            ide->dock_git_change = row;
            mark_git_row(row, true);
        }
        wui_tk_widget_set_event_handler(row, git_row_event_cb, ctx);
        add_svg_btn(ide, row, expanded ? "Hide Hunks" : "Show Hunks",
                    expanded ? WSAP_ICON_CHEVRON_DOWN : WSAP_ICON_CHEVRON_RIGHT,
                    "ide-icon-btn ide-git-chevron", NULL, git_expand_btn_cb, ctx, 0u);
    }
    wsap_icon_add_file(ide->icon_cache, ide->theme, row, path, 16u, "ide-tree-icon-slot");
    wui_tk_label *lbl = wui_tk_label_new(row, basename_of(path));
    wui_tk_label_set_wrap(lbl, WUI_TK_LABEL_ELLIPSIS);
    wui_tk_widget_set_class(wui_tk_label_widget(lbl), "ide-git-filename");
    git_change_buttons(row, ctx);
    const char *status = git_status_badge(ent->status_flags);
    wui_tk_label *badge = wui_tk_label_new(row, status);
    const char *color = *status == 'C' || *status == 'D' ? "ide-tree-badge-del ide-tree-status"
                      : *status == 'A' || *status == 'U' ? "ide-tree-badge-add ide-tree-status"
                                                         : "ide-tree-badge-mod ide-tree-status";
    wui_tk_widget_set_class(wui_tk_label_widget(badge), color);
    if (expanded && path[0]) {
        add_git_hunk_preview(ide, list, path, staged, untracked);
    }
    if (selected && reveal) wui_tk_widget_scroll_into_view(row);
}

/* Keep one tab stop in History. The hash survives refreshes and new commits
 * arriving above the selection. Each row owns its copy of the full ID. */
typedef struct {
    wsap_ide *ide;
    char hash[41];
    wui_tk_label *deleted, *added;
    bool has_totals;
    char search[];
} git_commit_ctx;

static void set_commit_totals(wui_tk_widget *row, git_commit_ctx *ctx, wsap_git_shortstat totals)
{
    if (ctx->has_totals || !totals.available || !ctx->deleted || !ctx->added) return;
    ctx->has_totals = true;
    char removed[32], added[32];
    snprintf(removed, sizeof(removed), "-%zu", totals.deletions);
    snprintf(added, sizeof(added), "+%zu", totals.additions);
    wui_tk_label_set_text(ctx->deleted, removed);
    wui_tk_label_set_text(ctx->added, added);
    const char *title = wui_tk_widget_tooltip(row);
    if (title) {
        char tip[1100];
        snprintf(tip, sizeof(tip), "%s\n%s %s", title, removed, added);
        wui_tk_widget_set_tooltip(row, tip);
        wui_tk_widget_set_accessible_name(row, tip);
    }
}

void wsap_panels_git_set_shortstat(wsap_ide *ide, const char *hash, wsap_git_shortstat totals)
{
    panel_extra_state *ps = panel_extra_for(ide);
    if (!ps || !ide->dock_history_input || !ps->history_rows) return;
    wui_tk_widget *list = ps->history_rows;
    for (wui_tk_widget *row = list->first_child; row; row = row->next_sibling) {
        git_commit_ctx *ctx = row->impl.event_userdata;
        if (ctx && !strcmp(hash, ctx->hash)) {
            set_commit_totals(row, ctx, totals);
            return;
        }
    }
}

static const char *git_row_hash(const wui_tk_widget *row)
{
    /* The box owns widget->userdata. The row's event context carries its ID. */
    const git_commit_ctx *ctx = row ? row->impl.event_userdata : NULL;
    return ctx ? ctx->hash : "";
}

static void select_git_commit(wsap_ide *ide, wui_tk_widget *row)
{
    if (row == ide->dock_git_commit) return;
    if (ide->dock_git_commit) mark_git_row(ide->dock_git_commit, false);
    ide->dock_git_commit = row;
    if (!row) return;
    copy_str(ide->git_history_selected, sizeof(ide->git_history_selected), git_row_hash(row));
    mark_git_row(row, true);
}

void wsap_panels_git_reveal_commit(wsap_ide *ide, const char *hash)
{
    if (!ide || !hash || !*hash || !strcmp(hash, ide->git_history_selected)) return;
    if (!ide->dock_git_commit) {
        copy_str(ide->git_history_selected, sizeof(ide->git_history_selected), hash);
        return;
    }
    wui_tk_widget *list = ide->dock_git_commit->parent;
    if (!list) return;
    for (wui_tk_widget *row = list->first_child; row; row = row->next_sibling) {
        if (!wui_tk_widget_is_hidden(row) && !strcmp(hash, git_row_hash(row))) {
            select_git_commit(ide, row);
            wui_tk_widget_scroll_into_view(row);
            return;
        }
    }
}

bool wsap_panels_focus_git_list(wsap_ide *ide, int tab, const char *hash)
{
    if (!ide || !ide->git || wsap_ide_dock_of_panel(ide, WSAP_PANEL_GIT) < 0) return false;
    ide->git_tab = tab;
    wsap_ide_focus_dock_panel(ide, WSAP_PANEL_GIT);
    if (tab) wsap_panels_git_reveal_commit(ide, hash);
    wui_tk_widget *row = tab ? ide->dock_git_commit : ide->dock_git_change;
    if (row) wui_tk_widget_focus(row);
    return true;
}

bool wsap_panels_git_list_action(wsap_ide *ide, wsap_action_id action)
{
    bool changes = ide && wui_tk_widget_has_focus(ide->dock_git_change);
    if (!ide || (!changes && !wui_tk_widget_has_focus(ide->dock_git_commit))) return false;
    switch (action) {
    case WSAP_ACT_MENU_SELECT_FIRST: action = WSAP_ACT_GIT_PANEL_FIRST_ENTRY; break;
    case WSAP_ACT_MENU_SELECT_LAST: action = WSAP_ACT_GIT_PANEL_LAST_ENTRY; break;
    case WSAP_ACT_MENU_SELECT_NEXT: action = WSAP_ACT_GIT_PANEL_NEXT_ENTRY; break;
    case WSAP_ACT_MENU_SELECT_PREVIOUS: action = WSAP_ACT_GIT_PANEL_PREVIOUS_ENTRY; break;
    case WSAP_ACT_MENU_CANCEL:
        wui_tk_widget_focus(wui_tk_input_widget(changes ? ide->dock_commit_input : ide->dock_history_input));
        return true;
    default: break;
    }
    if (changes) {
        git_change_ctx *ctx = ide->dock_git_change->impl.event_userdata;
        switch (action) {
        case WSAP_ACT_GIT_PANEL_FIRST_ENTRY:
        case WSAP_ACT_GIT_PANEL_LAST_ENTRY:
        case WSAP_ACT_GIT_PANEL_NEXT_ENTRY:
        case WSAP_ACT_GIT_PANEL_PREVIOUS_ENTRY:
            wsap_panels_git_refresh(ide, action);
            return true;
        case WSAP_ACT_MENU_CONFIRM:
            wsap_ide_open_git_diff(ide, ctx->rel_path, ctx->staged);
            return true;
        case WSAP_ACT_MENU_SECONDARY_CONFIRM:
            if (ctx->deleted) wsap_ide_show_toast(ide, "The file was deleted", NULL);
            else git_open_file_clicked(NULL, ctx);
            return true;
        case WSAP_ACT_WORKSPACE_COPY_PATH:
        case WSAP_ACT_WORKSPACE_COPY_RELATIVE_PATH: {
            char path[PATH_MAX];
            join_abs_path(path, sizeof(path), wsap_git_workdir(ide->git), ctx->rel_path);
            wsap_dispatch_copy_path(ide, path, action == WSAP_ACT_WORKSPACE_COPY_RELATIVE_PATH);
            return true;
        }
        default: return false;
        }
    }
    wui_tk_widget *row = ide->dock_git_commit;
    bool reverse = false;
    switch (action) {
    case WSAP_ACT_GIT_PANEL_FIRST_ENTRY: row = row->parent->first_child; break;
    case WSAP_ACT_GIT_PANEL_LAST_ENTRY:
        row = row->parent->last_child;
        reverse = true;
        break;
    case WSAP_ACT_GIT_PANEL_NEXT_ENTRY: row = row->next_sibling; break;
    case WSAP_ACT_GIT_PANEL_PREVIOUS_ENTRY:
        row = row->prev_sibling;
        reverse = true;
        break;
    case WSAP_ACT_MENU_CONFIRM:
        wsap_ide_open_commit(ide, ide->git_history_selected);
        return true;
    default: return false;
    }
    while (row && wui_tk_widget_is_hidden(row))
        row = reverse ? row->prev_sibling : row->next_sibling;
    if (row) {
        select_git_commit(ide, row);
        wui_tk_widget_focus(row);
    }
    return true;
}

static bool git_commit_event(wui_tk_widget *row, const wui_tk_ui_event *ev, void *ud)
{
    git_commit_ctx *ctx = ud;
    wsap_ide *ide = ctx->ide;
    if (ev->kind == WUI_TK_EVENT_FOCUS_IN) {
        wsap_ide_record_dock_focus(ide, row);
    } else if (ev->kind == WUI_TK_EVENT_KEY) {
        return git_row_key(ide, &ev->data.key);
    } else if (ev->kind == WUI_TK_EVENT_POINTER) {
        const wui_tk_pointer_event *p = &ev->data.pointer;
        if (p->button != WUI_TK_POINTER_BUTTON_PRIMARY) return false;
        if (p->kind == WUI_TK_POINTER_PRESS) {
            select_git_commit(ide, row);
            wui_tk_widget_focus(row);
            wui_tk_widget_capture_pointer(row);
            return true;
        }
        if (p->kind == WUI_TK_POINTER_RELEASE && wui_tk_widget_is_captured(row)) {
            wui_tk_widget_release_pointer(row);
            if (wui_tk_rect2i_contains(row->bounds, p->pos))
                wsap_ide_open_commit(ide, ctx->hash);
            return true;
        }
    }
    return false;
}

static wui_tk_label *git_commit_label(wui_tk_widget *parent, const char *text, const char *cls)
{
    wui_tk_label *label = wui_tk_label_new(parent, text);
    if (!label) return NULL;
    wui_tk_label_set_wrap(label, WUI_TK_LABEL_ELLIPSIS);
    wui_tk_widget_set_class(wui_tk_label_widget(label), cls);
    wui_tk_widget_set_pointer_transparent(wui_tk_label_widget(label), true);
    return label;
}

static void fold_history_text(char *text)
{
    for (; *text; ++text)
        if (*text >= 'A' && *text <= 'Z') *text += 'a' - 'A';
}

static wui_tk_widget *add_git_commit_row(wsap_ide *ide, wui_tk_widget *list,
                                         const wsap_git_commit_info *commit)
{
    const char *author = commit->author ? commit->author : "";
    const char *subject = commit->summary && *commit->summary ? commit->summary : "(no message)";
    const char *body = commit->body ? commit->body : "";
    size_t bytes = strlen(commit->hash) + strlen(author) + strlen(subject) + strlen(body) + 4;
    git_commit_ctx *ctx = calloc(1, sizeof(*ctx) + bytes);
    if (!ctx) return NULL;
    snprintf(ctx->search, bytes, "%s\n%s\n%s\n%s", commit->hash, author, subject, body);
    fold_history_text(ctx->search);
    ctx->ide = ide;
    copy_str(ctx->hash, sizeof(ctx->hash), commit->hash);
    wui_tk_widget *row = wui_tk_column_new(list);
    if (!row) {
        free(ctx);
        return NULL;
    }
    wui_tk_widget_set_destroy_observer(row, free_ud_cb, ctx);
    wui_tk_widget_set_event_handler(row, git_commit_event, ctx);
    wui_tk_widget_set_class(row, "ide-git-commit");
    char date[24] = "";
    struct tm tm;
    time_t when = (time_t)commit->timestamp;
#ifdef _WIN32
    if (!localtime_s(&tm, &when))
#else
    if (localtime_r(&when, &tm))
#endif
        strftime(date, sizeof(date), "%Y-%m-%d", &tm);
    char tip[1024];
    snprintf(tip, sizeof(tip), "%s  ·  %s  ·  %s\n%s", commit->short_hash, author, date, subject);
    wui_tk_widget_set_tooltip(row, tip);
    wui_tk_widget_set_accessible_name(row, tip);
    wui_tk_widget *title = wui_tk_row_new(row);
    if (title) {
        wui_tk_widget_set_class(title, "ide-git-title");
        wui_tk_widget_set_pointer_transparent(title, true);
        git_commit_label(title, subject, "ide-git-subject");
        ctx->deleted = git_commit_label(title, "", "ide-git-deletions");
        ctx->added = git_commit_label(title, "", "ide-git-additions");
        set_commit_totals(row, ctx, commit->shortstat);
    }
    wui_tk_widget *meta = wui_tk_row_new(row);
    if (meta) {
        wui_tk_widget_set_class(meta, "ide-git-meta");
        wui_tk_widget_set_pointer_transparent(meta, true);
        git_commit_label(meta, commit->short_hash, "ide-git-hash");
        git_commit_label(meta, author, "ide-git-author");
        git_commit_label(meta, date, "ide-git-date");
    }
    return row;
}

static void filter_history(wui_tk_input *in, void *ud)
{
    wsap_ide *ide = ud;
    panel_extra_state *ps = panel_extra_for(ide);
    if (!ps || !in || ide->dock_history_input != in || !ps->history_rows) return;
    const char *query = wui_tk_input_text(in);
    char local[128];
    size_t bytes = strlen(query) + 1;
    char *folded = bytes <= sizeof(local) ? local : malloc(bytes);
    if (!folded) return;
    memcpy(folded, query, bytes);
    fold_history_text(folded);
    wui_tk_widget *first = NULL, *selected = NULL;
    size_t total = 0, matches = 0;
    for (wui_tk_widget *row = ps->history_rows->first_child; row; row = row->next_sibling) {
        const git_commit_ctx *ctx = row->impl.event_userdata;
        bool match = !*folded || strstr(ctx->search, folded);
        if (wui_tk_widget_is_hidden(row) == match) wui_tk_widget_set_hidden(row, !match);
        ++total;
        if (!match) continue;
        ++matches;
        if (!first) first = row;
        if (!strcmp(ide->git_history_selected, ctx->hash)) selected = row;
    }
    if (folded != local) free(folded);
    select_git_commit(ide, selected ? selected : first);
    wui_tk_widget_set_disabled(ps->history_copy, !matches);
    char count[80];
    if (*query)
        snprintf(count, sizeof(count), "%zu of %zu commits", matches, total);
    else if (total == WSAP_GRAPH_COMMIT_LIMIT)
        snprintf(count, sizeof(count), "Latest %zu commits", total);
    else
        snprintf(count, sizeof(count), "%zu commit%s", total, total == 1 ? "" : "s");
    wui_tk_label_set_text(ps->history_count, count);
}

static void history_submit(wui_tk_input *in, void *ud)
{
    wsap_ide *ide = ud;
    if (in == ide->dock_history_input && ide->dock_git_commit)
        wsap_ide_open_commit(ide, ide->git_history_selected);
}

static bool git_input_key(wui_tk_widget *w, const wui_tk_ui_event *ev, void *ud)
{
    wsap_ide *ide = ud;
    if (ev->kind != WUI_TK_EVENT_KEY || !ev->data.key.pressed || ev->data.key.mods) return false;
    bool history = w == wui_tk_input_widget(ide->dock_history_input);
    wui_tk_widget *row = history ? ide->dock_git_commit : ide->dock_git_change;
    if (ev->data.key.key == WUI_TK_UI_KEY_DOWN && row) {
        wui_tk_widget_focus(row);
        wui_tk_widget_scroll_into_view(row);
        return true;
    }
    if (history && ev->data.key.key == WUI_TK_UI_KEY_ESCAPE && *wui_tk_input_text(ide->dock_history_input)) {
        wui_tk_input_set_text(ide->dock_history_input, "");
        filter_history(ide->dock_history_input, ide);
        return true;
    }
    return false;
}

void wsap_panels_open_history(wsap_ide *ide, const char *path, const char *filter)
{
    panel_extra_state *ps = panel_extra_for(ide);
    if (!ps) return;
    if (!ide->git) {
        wsap_ide_show_toast(ide, "No Git repository open", NULL);
        return;
    }
    char *copy = path ? strdup(path) : NULL;
    if (path && !copy) return;
    free(ps->history_path);
    ps->history_path = copy;
    ide->git_tab = 1;
    wsap_ide_focus_dock_panel(ide, WSAP_PANEL_GIT);
    if (filter) {
        wui_tk_input_set_text(ide->dock_history_input, filter);
        filter_history(ide->dock_history_input, ide);
    }
    wui_tk_input_select_all(ide->dock_history_input);
}

void wsap_panels_open_file_history(wsap_ide *ide)
{
    if (!ide) return;
    const wsap_tab *diff = wsap_ide_active_diff(ide);
    const char *path = diff ? diff->diff.path :
        wsap_editor_git_path(wsap_ide_active_editor(ide), wsap_git_workdir(ide->git));
    if (!path) {
        wsap_ide_show_toast(ide, "Open a file in the current Git repository", NULL);
        return;
    }
    wsap_panels_open_history(ide, path, "");
}

static void all_history(wui_tk_button *button, void *ud)
{
    (void)button;
    wsap_panels_open_history(ud, NULL, NULL);
}

static void copy_commit_id(wui_tk_button *button, void *ud)
{
    (void)button;
    wsap_ide *ide = ud;
    if (ide->dock_git_commit) wsap_dispatch_copy_text(ide, ide->git_history_selected);
}

static void build_git_history(wsap_ide *ide, panel_extra_state *ps, wui_tk_widget *parent)
{
    wui_tk_widget *bar = wui_tk_row_new(parent);
    wui_tk_widget_set_class(bar, "ide-git-message ide-history-query");
    wui_tk_input *in = mount_dock_input(ide, bar, FIELD_HISTORY, "Filter commits");
    ide->dock_history_input = in;
    wui_tk_widget_set_tooltip(wui_tk_input_widget(in), "Filter by message, author, or commit ID");
    wui_tk_input_on_change(in, filter_history, ide);
    wui_tk_input_on_submit(in, history_submit, ide);
    wui_tk_widget_set_key_capture(wui_tk_input_widget(in), git_input_key, ide);
    add_panel_action_btn(bar, "Show File History", WSAP_ICON_HISTORY, "ide-icon-btn",
                         "Show File History", wsap_panels_open_file_history, ide);
    ps->history_copy = wui_tk_button_widget(add_svg_btn(ide, bar, "Copy Commit ID", WSAP_ICON_COPY,
                                                       NULL, NULL, copy_commit_id, ide, 0));
    wui_tk_widget_set_disabled(ps->history_copy, true);
    if (ps->history_path) {
        wui_tk_widget *scope = wui_tk_row_new(parent);
        wui_tk_widget_set_class(scope, "ide-search-scope");
        wui_tk_widget_set_tooltip(scope, ps->history_path);
        wsap_icon_add_widget(ide->icon_cache, scope, WSAP_ICON_FILE_TEXT, ide->theme->fg_muted,
                             16, "ide-row-icon");
        git_commit_label(scope, ps->history_path, "ide-panel-heading");
        add_svg_btn(ide, scope, "Show Repository History", WSAP_ICON_CLOSE, NULL, NULL,
                    all_history, ide, 0u);
    }
    const wsap_git_commit_info *commits = NULL;
    size_t count = 0;
    wsap_history_state state = wsap_history_list_request(ide, ps->history_path, &commits, &count);
    ps->history_rows = NULL;
    if (state != WSAP_HISTORY_READY || !count) {
        const char *msg = state == WSAP_HISTORY_LOADING ? "Loading history…"
                        : state == WSAP_HISTORY_ERROR ? "Could not read Git history"
                        : ps->history_path ? "No history for this file at HEAD" : "No commit history";
        add_empty_state(parent, msg);
        return;
    }
    ps->history_count = wui_tk_label_new(parent, "");
    wui_tk_widget_set_class(wui_tk_label_widget(ps->history_count), "ide-panel-summary");
    wui_tk_widget *list = wui_tk_column_new(parent);
    wui_tk_widget_set_class(list, "ide-scroll-list");
    assign_left_list(ide, list, WSAP_PANEL_GIT);
    ps->history_rows = list;
    for (size_t i = 0; i < count; ++i) add_git_commit_row(ide, list, &commits[i]);
    filter_history(in, ide);
}

static size_t git_moved_position(size_t position, size_t count, wsap_action_id move)
{
    if (!count) return 0;
    switch (move) {
    case WSAP_ACT_GIT_PANEL_FIRST_ENTRY: return 0;
    case WSAP_ACT_GIT_PANEL_LAST_ENTRY: return count - 1;
    case WSAP_ACT_GIT_PANEL_PREVIOUS_ENTRY: if (position) --position; break;
    case WSAP_ACT_GIT_PANEL_NEXT_ENTRY: ++position; break;
    default: break;
    }
    return position < count ? position : count - 1;
}

/* A partially staged path appears twice. Match its exact section first and
 * keep the same file selected when staging moves it to another section. */
static void git_resolve_selection(panel_extra_state *ps, const wsap_git_status_entry *entries,
                                  size_t count, size_t section_counts[3], wsap_action_id move)
{
    size_t visible = 0, exact = SIZE_MAX, same_file = SIZE_MAX;
    for (int section = 0; section < 3; ++section) {
        for (size_t i = 0; i < count; ++i) {
            if (!git_in_section(entries[i].status_flags, section)) continue;
            section_counts[section]++;
            if (ps->git_sec_collapsed[section]) continue;
            if (entries[i].path && !strcmp(entries[i].path, ps->git_selected_rel)) {
                same_file = visible;
                if (section == ps->git_section) exact = visible;
            }
            visible++;
        }
    }
    size_t position = exact != SIZE_MAX ? exact : same_file;
    if (position == SIZE_MAX) position = ps->git_position;
    if (move == WSAP_ACT_GIT_STAGE_AND_NEXT || move == WSAP_ACT_GIT_UNSTAGE_AND_NEXT ||
        move == WSAP_ACT_GIT_RESTORE_AND_NEXT)
        position = ps->git_position + (same_file <= ps->git_position);
    ps->git_visible = visible;
    ps->git_position = git_moved_position(position, visible, move);
    ps->git_selected_rel[0] = '\0';
}

static void git_refresh_cb(wui_tk_button *btn, void *ud)
{
    (void)btn;
    wsap_panels_git_refresh(ud, WSAP_ACT_NONE);
}

static void git_toolbar(wsap_ide *ide, wui_tk_widget *parent)
{
    wui_tk_widget *tabs = wui_tk_row_new(parent);
    wui_tk_widget_set_class(tabs, "ide-dock-header ide-git-tabs");
    add_btn(tabs, "Changes", ide->git_tab == 0 ? "ide-git-tab active" : "ide-git-tab",
            dispatch_btn_cb, ide, WSAP_ACT_GIT_PANEL_ACTIVATE_CHANGES_TAB);
    add_btn(tabs, "History", ide->git_tab == 1 ? "ide-git-tab active" : "ide-git-tab",
            dispatch_btn_cb, ide, WSAP_ACT_GIT_PANEL_ACTIVATE_HISTORY_TAB);
    wui_tk_widget_set_class(wui_tk_row_new(tabs), "ide-spacer");
    add_panel_action_btn(tabs, "Open Commit Graph", WSAP_ICON_OPEN_IN_TAB, "ide-icon-btn",
                         "Open Commit Graph in Tab", wsap_ide_open_git_graph, ide);
    add_svg_btn(ide, tabs, "Refresh Git", WSAP_ICON_REFRESH, NULL, NULL, git_refresh_cb, ide, 0u);
}

static void git_composer(wsap_ide *ide, panel_extra_state *ps, wui_tk_widget *parent)
{
    wui_tk_widget *tools = wui_tk_row_new(parent);
    wui_tk_widget_set_class(tools, "ide-git-tools");
    char name[256] = { 0 };
    if (wsap_git_current_branch(ide->git, name, sizeof(name)) != WSAP_GIT_OK || !name[0])
        copy_str(name, sizeof(name), "Branches");
    char tip[320];
    snprintf(tip, sizeof(tip), "Switch or Create Branch (%s)", name);
    wui_tk_widget *slot = wui_tk_stack_new(tools);
    wui_tk_widget_set_class(slot, "ide-git-branch-slot");
    wui_tk_label *caption;
    wui_tk_button *branch = wsap_icon_label_button(ide->icon_cache, slot, WSAP_ICON_FILE_GIT,
        ide->theme->fg_muted, tip, name, &caption);
    wui_tk_widget_set_class(wui_tk_label_widget(caption), "ide-git-branch");
    wui_tk_widget_set_class(wui_tk_button_widget(branch), "ide-status-item ide-status-action");
    wui_tk_button_set_action_id(branch, WSAP_ACT_GIT_PICKER_ACTIVATE_BRANCHES_TAB);

    if (ps->git_job) {
        wui_tk_label *progress = wui_tk_label_new(tools, git_async_op_busy(wsap_git_async_get_op(ps->git_job)));
        wui_tk_widget_set_class(wui_tk_label_widget(progress), "ide-git-branch");
    } else {
        add_svg_btn(ide, tools, "Fetch", WSAP_ICON_GIT_FETCH,
                    NULL, NULL, dispatch_btn_cb, ide, WSAP_ACT_GIT_FETCH);
        add_svg_btn(ide, tools, "Pull", WSAP_ICON_GIT_PULL,
                    NULL, NULL, dispatch_btn_cb, ide, WSAP_ACT_GIT_PULL);
        add_svg_btn(ide, tools, "Push", WSAP_ICON_GIT_PUSH,
                    NULL, NULL, dispatch_btn_cb, ide, WSAP_ACT_GIT_PUSH);
    }
    add_svg_btn(ide, tools, "Stash Changes", WSAP_ICON_GIT_STASH, NULL,
                "Stash Changes Including Untracked Files", git_stash_save_cb, ide, 0u);

    wui_tk_widget *msg = wui_tk_row_new(parent);
    wui_tk_widget_set_class(msg, "ide-git-message");
    if (!ps->active_draft) ps->active_draft = draft_for_workdir(ps, wsap_git_workdir(ide->git));
    ide->dock_commit_input = mount_dock_input(ide, msg, FIELD_COMMIT, "Commit message");
    wui_tk_input_on_submit(ide->dock_commit_input, git_commit_submit_cb, ide);
    wui_tk_widget_set_key_capture(wui_tk_input_widget(ide->dock_commit_input), git_input_key, ide);

    wui_tk_widget *actions = wui_tk_row_new(parent);
    wui_tk_widget_set_class(actions, "ide-git-actions");
    slot = wui_tk_stack_new(actions);
    wui_tk_widget_set_class(slot, "ide-git-primary");
    wui_tk_button *commit = wsap_icon_label_button(ide->icon_cache, slot, WSAP_ICON_CHECK,
        ide->theme->accent_fg, "Commit Staged Changes", "Commit", &caption);
    wui_tk_widget_set_class(wui_tk_label_widget(caption), "ide-git-primary-label");
    wui_tk_widget_set_class(wui_tk_button_widget(commit), "ide-btn-accent ide-git-commit-btn");
    wui_tk_button_set_action_id(commit, WSAP_ACT_GIT_COMMIT);
    add_svg_btn(ide, actions, "More Git Actions", WSAP_ICON_CHEVRON_DOWN,
                "ide-icon-btn ide-git-more", "More Git Actions", git_more_actions, ide, 0u);
    add_svg_btn(ide, actions, "Stage All", WSAP_ICON_PLUS, NULL, "Stage All Changes",
                dispatch_btn_cb, ide, WSAP_ACT_GIT_STAGE_ALL);
    add_svg_btn(ide, actions, "Unstage All", WSAP_ICON_MINUS, NULL, "Unstage All Changes",
                dispatch_btn_cb, ide, WSAP_ACT_GIT_UNSTAGE_ALL);
}

static void build_left_git(wsap_ide *ide, wui_tk_widget *parent)
{
    if (!ide->git) {
        add_empty_state(parent, "No Git repository open");
        return;
    }
    panel_extra_state *ps = panel_extra_for(ide);
    if (!ps) return;
    git_toolbar(ide, parent);
    if (ide->git_tab == 0) {
        git_composer(ide, ps, parent);
        wui_tk_widget *list = wui_tk_column_new(parent);
        wui_tk_widget_set_class(list, "ide-scroll-list ide-git-list");
        assign_left_list(ide, list, WSAP_PANEL_GIT);

        wsap_git_status_entry *entries = NULL;
        size_t count = 0u;
        wsap_action_id move = ps->git_move;
        ps->git_move = WSAP_ACT_NONE;
        if (wsap_git_status(ide->git, &entries, &count) != WSAP_GIT_OK || count == 0u) {
            wsap_git_status_free(entries, count);
            ps->git_selected_rel[0] = '\0';
            ps->git_position = 0;
            add_empty_state(list, "Working tree clean");
            return;
        }

        size_t sec_counts[3] = {0}, position = 0;
        git_resolve_selection(ps, entries, count, sec_counts, move);
        static const char *const sec_names[3] = { "Staged", "Changes", "Untracked" };

        for (int sec = 0; sec < 3; sec++) {
            if (sec_counts[sec] == 0u) {
                continue;
            }
            bool collapsed = ps->git_sec_collapsed[sec];
            wui_tk_widget *hdr = wui_tk_stack_new(list);
            wui_tk_widget_set_class(hdr, "ide-git-group");
            char hint[96];
            snprintf(hint, sizeof(hint), "%s %s", collapsed ? "Expand" : "Collapse", sec_names[sec]);
            wui_tk_label *caption;
            wui_tk_button *toggle = wsap_icon_label_button(ide->icon_cache, hdr,
                collapsed ? WSAP_ICON_CHEVRON_RIGHT : WSAP_ICON_CHEVRON_DOWN,
                ide->theme->fg_muted, hint, sec_names[sec], &caption);
            wui_tk_widget *button = wui_tk_button_widget(toggle);
            wui_tk_widget_set_class(button, "ide-git-toggle");
            button->userdata = (void *)(uintptr_t)sec;
            wui_tk_button_on_click(toggle, git_section_toggle, ide);
            wui_tk_widget *label = wui_tk_label_widget(caption);
            wui_tk_widget_set_class(label, "ide-git-group-name");
            char cbuf[24];
            snprintf(cbuf, sizeof(cbuf), "%zu", sec_counts[sec]);
            wui_tk_label *count_label = wui_tk_label_new(label->parent, cbuf);
            wui_tk_widget_set_class(wui_tk_label_widget(count_label), "ide-git-count");
            if (collapsed) {
                continue;
            }
            size_t sec_limit = ps->git_sec_display_limit[sec];
            if (sec_limit == 0u) {
                sec_limit = WSAP_MAX_GIT_SECTION_ROWS;
            }
            size_t shown_in_sec = 0u;
            size_t hidden_in_sec = 0u;
            for (size_t i = 0u; i < count; i++) {
                if (!git_in_section(entries[i].status_flags, sec)) continue;
                bool selected = position == ps->git_position;
                if (selected) git_remember_status(ps, entries[i].path, sec);
                if (shown_in_sec < sec_limit || selected) {
                    add_git_status_row(ide, list, &entries[i], sec, position, move != WSAP_ACT_NONE);
                    shown_in_sec++;
                } else {
                    hidden_in_sec++;
                }
                ++position;
            }
            if (hidden_in_sec > 0u) {
                char mbuf[80];
                snprintf(mbuf, sizeof(mbuf), "Show More (%zu remaining)", hidden_in_sec);
                add_btn(list, mbuf, "ide-row ide-row-muted",
                        git_sec_show_more_cb, ide, (uintptr_t)sec);
            }
        }
        wsap_git_status_free(entries, count);
    } else {
        build_git_history(ide, ps, parent);
    }
}

/* The sections can omit rows beyond Show More. Rebuild only when the
 * requested position has no widget. Skip hunk previews and group headers. */
static bool move_git_selection(panel_extra_state *ps, wsap_action_id action)
{
    wsap_ide *ide = ps->ide;
    wui_tk_widget *old = ide->dock_git_change;
    if (!old || !old->parent) return false;
    size_t target = git_moved_position(ps->git_position, ps->git_visible, action);
    if (target == ps->git_position) return true;

    bool reverse = target < ps->git_position;
    wui_tk_widget *row;
    if (target == 0) {
        row = old->parent->first_child;
        reverse = false;
    } else if (target == ps->git_visible - 1) {
        row = old->parent->last_child;
        reverse = true;
    } else {
        row = reverse ? old->prev_sibling : old->next_sibling;
    }
    while (row && row->impl.event_fn != git_row_event_cb)
        row = reverse ? row->prev_sibling : row->next_sibling;
    git_change_ctx *ctx = row ? row->impl.event_userdata : NULL;
    if (!ctx || ctx->position != target) return false;

    git_remember_status(ps, ctx->rel_path, ctx->staged ? 0 : ctx->untracked ? 2 : 1);
    ps->git_position = target;
    ide->dock_git_change = row;
    bool focused = wui_tk_widget_has_focus(old);
    mark_git_row(old, false);
    mark_git_row(row, true);
    if (focused) wui_tk_widget_focus(row);
    wui_tk_widget_scroll_into_view(row);
    return true;
}

void wsap_panels_git_refresh(wsap_ide *ide, wsap_action_id action)
{
    panel_extra_state *ps = panel_extra_for(ide);
    if (!ps) return;
    bool navigate = action == WSAP_ACT_GIT_PANEL_FIRST_ENTRY || action == WSAP_ACT_GIT_PANEL_LAST_ENTRY ||
                    action == WSAP_ACT_GIT_PANEL_PREVIOUS_ENTRY || action == WSAP_ACT_GIT_PANEL_NEXT_ENTRY;
    if (navigate && move_git_selection(ps, action)) return;
    bool advance = action == WSAP_ACT_GIT_STAGE_AND_NEXT || action == WSAP_ACT_GIT_UNSTAGE_AND_NEXT ||
                   action == WSAP_ACT_GIT_RESTORE_AND_NEXT;
    if (action == WSAP_ACT_GIT_RESTORE || action == WSAP_ACT_GIT_RESTORE_FILE ||
        action == WSAP_ACT_GIT_RESTORE_AND_NEXT || action == WSAP_ACT_GIT_RESTORE_TRACKED_FILES)
        ide->watch_check_due_ms = 0;
    if (!navigate) wsap_ide_refresh_git_views(ide, false);
    ps->git_move = navigate || advance ? action : WSAP_ACT_NONE;
    wsap_panels_rebuild_for(ide, WSAP_PANEL_GIT);
    ps->git_move = WSAP_ACT_NONE;
    if (!navigate) wsap_ide_update_statusbar(ide);
}

bool wsap_panels_git_selected_path(wsap_ide *ide, char *out, size_t cap, bool *out_staged)
{
    panel_extra_state *ps = panel_extra_for(ide);
    if (!ps || !ide->git || ide->git_tab != 0 || !out || !ps->git_selected_rel[0] ||
        strlen(ps->git_selected_rel) >= cap ||
        !git_path_in_section(ide, ps->git_selected_rel, ps->git_section)) return false;
    copy_str(out, cap, ps->git_selected_rel);
    if (out_staged) *out_staged = ps->git_section == 0;
    return true;
}

void wsap_panels_git_set_selected_expanded(wsap_ide *ide, bool expanded)
{
    if (!ide || !ide->git || ide->git_tab != 0) {
        return;
    }
    char path[PATH_MAX];
    bool staged = false;
    if (!wsap_panels_git_selected_path(ide, path, sizeof(path), &staged)) {
        return;
    }
    panel_extra_state *ps = panel_extra_for(ide);
    if (!ps) {
        return;
    }
    if (expanded) {
        ps->git_expanded_valid = true;
        ps->git_expanded_staged = staged;
        copy_str(ps->git_expanded_rel, sizeof(ps->git_expanded_rel), path);
    } else if (ps->git_expanded_valid &&
               ps->git_expanded_staged == staged &&
               strcmp(ps->git_expanded_rel, path) == 0) {
        ps->git_expanded_valid = false;
        ps->git_expanded_rel[0] = '\0';
    } else {
        return;
    }
    wsap_panels_rebuild_for(ide, WSAP_PANEL_GIT);
}

/* Outline panel callbacks */

void wsap_panels_outline_changed(wsap_ide *ide)
{
    panel_extra_state *ps = panel_extra_for(ide);
    if (!ps) return;
    int dock = wsap_ide_dock_of_panel(ide, WSAP_PANEL_OUTLINE);
    if (!wsap_dock_is_open(ide, dock) || ide->dock_active_panel[dock] != WSAP_PANEL_OUTLINE)
        return;
    /* Use the next surface tick as the origin of the delay, including in detached docks. */
    ps->outline_due_ms = UINT64_MAX;
    wake_panel_async_ticker(ide, ps);
}

static void copy_lsp_uri_path(char *dst, size_t cap, const char *uri)
{
    if (!dst || cap == 0u) {
        return;
    }
    dst[0] = '\0';
    if (!uri || !uri[0]) {
        return;
    }
    char *p = wsap_lsp_uri_to_path(uri);
    if (!p) {
        return;
    }
    if (strlen(p) < cap) copy_str(dst, cap, p);
    free(p);
}

/* Maps SymbolKind of the Language Server Protocol. */
static uint8_t lsp_sym_kind_to_wsap(int lsp_kind)
{
    switch (lsp_kind) {
    case 2:  /* Module */
    case 3:  /* Namespace */
    case 4:  return WSAP_SYM_MODULE;
    case 5:  return WSAP_SYM_CLASS;
    case 6:  /* Method */
    case 9:  return WSAP_SYM_METHOD; /* Constructor */
    case 8:  return WSAP_SYM_FIELD;
    case 7:  /* Property */
    case 15: /* String, and the other values of a JSON property */
    case 16:
    case 17:
    case 18:
    case 19:
    case 20:
    case 21: return WSAP_SYM_PROPERTY;
    case 10: return WSAP_SYM_ENUM;
    case 11: return WSAP_SYM_INTERFACE;
    case 12: return WSAP_SYM_FUNCTION;
    case 13: return WSAP_SYM_VARIABLE;
    case 14: return WSAP_SYM_CONSTANT;
    case 22: return WSAP_SYM_ENUM_MEMBER;
    case 23: return WSAP_SYM_STRUCT;
    case 26: return WSAP_SYM_TYPE;
    default: return WSAP_SYM_VARIABLE;
    }
}

static wsap_lsp_client *outline_client(const wsap_ide *ide)
{
    if (!ide->settings.lsp_enabled) return NULL;
    if (ide->lsp_initialized && wsap_lsp_is_alive(ide->lsp)) return ide->lsp;
    return ide->lsp_aux_initialized && wsap_lsp_is_alive(ide->lsp_aux) ? ide->lsp_aux : NULL;
}

static bool outline_current(const wsap_ide *ide, const wsap_tab *tab, const outline_cache *cache)
{
    if (!tab || !tab->editor || !tab->editor->doc || tab->id != cache->tab_id) return false;
    const struct editor_document *doc = tab->editor->doc;
    const char *path = editor_document_path(doc);
    return cache->request.revision == editor_document_revision(doc) &&
           cache->request.session_id == wsap_lsp_client_session_id(outline_client(ide)) &&
           cache->lang == wsap_syntax_lang(tab->editor->syntax) &&
           !strcmp(cache->path, path ? path : "");
}

/* A symbol can move when a line is inserted. Its name, kind, enclosing scope,
 * and order among same-name siblings distinguish it without line numbers. */
static void index_outline(wsap_ide *ide, const wsap_tab *tab, outline_cache *cache)
{
    uint64_t parents[12] = {0};
    ide->outline_selected = 0;
    for (size_t i = 0; i < cache->count; ++i) {
        struct wsap_symbol *s = &cache->entries[i];
        if (s->depth > 10) s->depth = 10;
        const uint64_t parts[] = { parents[s->depth], s->kind, editor_file_hash(s->name, strlen(s->name)) };
        uint64_t key = editor_file_hash((const char *)parts, sizeof(parts));
        for (size_t j = 0; j < i; ++j) {
            if (cache->keys[j] == key) ++key;
        }
        cache->keys[i] = key;
        parents[s->depth + 1] = key;
        if (tab->outline && tab->outline->selected == key) ide->outline_selected = i;
    }
}

static bool lsp_before(wsap_lsp_position a, wsap_lsp_position b)
{
    return a.line < b.line || (a.line == b.line && a.character < b.character);
}

static void outline_doc_sym_cb(const wsap_lsp_response *resp, void *ud)
{
    wsap_ide *ide = ud;
    panel_extra_state *ps = panel_extra_for(ide);
    if (!ps || !resp) return;
    outline_cache *cache = &ps->outline;
    wsap_tab *tab = wsap_ide_active_tab(ide);
    if (resp->id <= 0 || resp->id != cache->request.id ||
        resp->session_id != cache->request.session_id) return;
    cache->request.id = 0;
    if (!outline_current(ide, tab, cache)) {
        if (!tab || tab->id != cache->tab_id) cache->tab_id = 0;
        wsap_panels_outline_changed(ide);
        return;
    }
    if (!resp->has_error && resp->symbol_count) {
        wsap_lsp_position ends[WSAP_OUTLINE_MAX];
        size_t depth = 0;
        cache->from_lsp = true;
        cache->count = resp->symbol_count < WSAP_OUTLINE_MAX ? resp->symbol_count : WSAP_OUTLINE_MAX;
        for (size_t i = 0; i < cache->count; ++i) {
            const wsap_lsp_symbol *s = &resp->symbols[i];
            /* A parent contains the whole range. In int x, y both variables start at int. */
            while (depth && (!lsp_before(s->range.start, ends[depth - 1]) ||
                             lsp_before(ends[depth - 1], s->range.end))) --depth;
            struct wsap_symbol *dst = &cache->entries[i];
            *dst = (struct wsap_symbol){
                .kind = lsp_sym_kind_to_wsap(s->kind), .depth = (uint32_t)depth,
                .start_line = s->selection_range.start.line, .start_col = s->selection_range.start.character,
            };
            copy_str(dst->name, sizeof(dst->name), s->name ? s->name : "(symbol)");
            if (s->uri && s->uri[0]) cache->paths[i] = wsap_lsp_uri_to_path(s->uri);
            if (lsp_before(s->range.start, s->range.end)) ends[depth++] = s->range.end;
        }
        index_outline(ide, tab, cache);
    }
    wsap_panels_rebuild_for(ide, WSAP_PANEL_OUTLINE);
}

static outline_cache *active_outline(wsap_ide *ide)
{
    panel_extra_state *ps = panel_extra_for(ide);
    wsap_tab *tab = wsap_ide_active_tab(ide);
    if (!ps || !tab || !tab->editor || !tab->editor->doc) return NULL;
    outline_cache *cache = &ps->outline;
    if (outline_current(ide, tab, cache)) return cache;

    clear_outline(cache);
    wsap_editor_view *ev = tab->editor;
    const char *path = editor_document_path(ev->doc);
    cache->tab_id = tab->id;
    cache->lang = wsap_syntax_lang(ev->syntax);
    copy_str(cache->path, sizeof(cache->path), path);
    cache->request.revision = editor_document_revision(ev->doc);
    wsap_lsp_client *client = outline_client(ide);
    cache->request.session_id = wsap_lsp_client_session_id(client);
    if (client && path && *path) {
        char *uri = wsap_lsp_path_to_uri(path);
        if (uri) cache->request.id = wsap_lsp_document_symbol(client, uri, outline_doc_sym_cb, ide);
        free(uri);
    }
    wsap_editor_view_reparse(ev, false);
    size_t total = wsap_syntax_symbols(ev->syntax, cache->entries, WSAP_OUTLINE_MAX);
    cache->count = total < WSAP_OUTLINE_MAX ? total : WSAP_OUTLINE_MAX;
    index_outline(ide, tab, cache);
    return cache;
}

static size_t collapsed_index(const struct wsap_outline_state *state, uint64_t key)
{
    if (state) {
        for (size_t i = 0; i < state->collapsed_count; ++i)
            if (state->collapsed[i] == key) return i;
    }
    return SIZE_MAX;
}

static size_t outline_index(const outline_cache *cache, uint64_t key)
{
    for (size_t i = 0; i < cache->count; ++i)
        if (cache->keys[i] == key) return i;
    return SIZE_MAX;
}

enum outline_action { OUTLINE_OPEN, OUTLINE_TOGGLE, OUTLINE_COLLAPSE, OUTLINE_EXPAND };

static void outline_action(wsap_ide *ide, size_t idx, enum outline_action action)
{
    panel_extra_state *ps = panel_extra_for(ide);
    wsap_tab *tab = wsap_ide_active_tab(ide);
    if (!ps || !tab) return;

    /* Rows remain clickable until the next delayed refresh. Resolve the displayed
     * symbol again if an edit moved or removed it during that interval. */
    bool displayed = ps->outline.tab_id == tab->id && idx < ps->outline.count;
    uint64_t key = displayed ? ps->outline.keys[idx] : 0;
    const outline_cache *cache = active_outline(ide);
    if (!cache) return;
    if (displayed) idx = outline_index(cache, key);
    if (idx >= cache->count) {
        wsap_panels_rebuild_for(ide, WSAP_PANEL_OUTLINE);
        return;
    }
    const struct wsap_symbol *s = &cache->entries[idx];
    if (action != OUTLINE_OPEN &&
        (idx + 1 == cache->count || cache->entries[idx + 1].depth <= s->depth)) return;
    struct wsap_outline_state *state = outline_state(tab);
    if (state) state->selected = cache->keys[idx];
    ide->outline_selected = idx;
    if (action == OUTLINE_OPEN) {
        if (cache->from_lsp) {
            /* Opening a symbol can replace the active cache before the jump returns. */
            char path[PATH_MAX];
            const char *target = cache->paths[idx] ? cache->paths[idx] : cache->path;
            if (strlen(target) >= sizeof(path)) return;
            copy_str(path, sizeof(path), target);
            open_file_utf16(ide, path, s->start_line, s->start_col);
            return;
        }
        wsap_ide_jump_to(ide, s->start_line + 1, s->start_col + 1);
    } else if (state) {
        size_t at = collapsed_index(state, state->selected);
        if (action != OUTLINE_EXPAND && at == SIZE_MAX) {
            if (state->collapsed_count == WSAP_OUTLINE_MAX) {
                for (size_t i = 0; i < state->collapsed_count; ++i) {
                    if (outline_index(cache, state->collapsed[i]) == SIZE_MAX) {
                        state->collapsed[i] = state->collapsed[--state->collapsed_count];
                        break;
                    }
                }
            }
            if (state->collapsed_count < WSAP_OUTLINE_MAX)
                state->collapsed[state->collapsed_count++] = state->selected;
        } else if (action != OUTLINE_COLLAPSE && at != SIZE_MAX) {
            state->collapsed[at] = state->collapsed[--state->collapsed_count];
        }
    }
    wsap_panels_rebuild_for(ide, WSAP_PANEL_OUTLINE);
}

void wsap_panels_outline_set_selected_collapsed(wsap_ide *ide, bool collapsed)
{
    if (ide) outline_action(ide, ide->outline_selected, collapsed ? OUTLINE_COLLAPSE : OUTLINE_EXPAND);
}

static void outline_chev_btn_cb(wui_tk_button *btn, void *ud)
{
    outline_action(ud, (size_t)(uintptr_t)wui_tk_button_widget(btn)->userdata, OUTLINE_TOGGLE);
}

void wsap_panels_outline_open_selected(wsap_ide *ide)
{
    if (ide) outline_action(ide, ide->outline_selected, OUTLINE_OPEN);
}

static bool outline_row_event_cb(wui_tk_widget *widget, const wui_tk_ui_event *ev, void *ud)
{
    project_row_ctx *ctx = ud;
    if (!ctx || !ctx->ide || !ev) {
        return false;
    }
    wsap_ide *ide = ctx->ide;
    size_t idx = ctx->idx;
    if (ev->kind == WUI_TK_EVENT_POINTER) {
        const wui_tk_pointer_event *p = &ev->data.pointer;
        if (p->kind == WUI_TK_POINTER_PRESS && p->button == WUI_TK_POINTER_BUTTON_PRIMARY) {
            wsap_editor_view *aev = wsap_ide_active_editor(ide);
            const char *path = (aev && aev->doc) ? editor_document_path(aev->doc) : NULL;
            ctx->pressed = true;
            ctx->started_dnd = begin_file_dnd_candidate(
                ide, widget, path, basename_of(path), false, false, p->pos);
            wui_tk_widget_capture_pointer(widget);
            return true;
        }
    }
    bool clicked = false;
    if (!finish_dnd_candidate_event(ide, widget, ev, &ctx->pressed, &ctx->started_dnd, &clicked)) {
        return false;
    }
    if (clicked) {
        outline_action(ide, idx, OUTLINE_OPEN);
    }
    return true;
}

static void build_left_outline(wsap_ide *ide, wui_tk_widget *parent)
{
    wui_tk_widget *list = wui_tk_column_new(parent);
    wui_tk_widget_set_class(list, "ide-scroll-list");
    assign_left_list(ide, list, WSAP_PANEL_OUTLINE);

    panel_extra_state *ps = panel_extra_for(ide);
    if (!ps) return;
    ps->outline_due_ms = 0;
    const outline_cache *cache = active_outline(ide);
    if (!cache) {
        add_empty_state(list, "No active editor");
        return;
    }
    if (!cache->count) {
        add_empty_state(list, cache->request.id > 0 ? "Loading symbols..." : "No symbols found");
        return;
    }
    const struct wsap_outline_state *state = wsap_ide_active_tab(ide)->outline;
    const struct wsap_symbol *entries = cache->entries;
    size_t count = cache->count;
    uint32_t hidden_above_depth = UINT32_MAX;
    for (size_t i = 0u; i < count; i++) {
        if (hidden_above_depth != UINT32_MAX) {
            if (entries[i].depth > hidden_above_depth) {
                continue;
            }
            hidden_above_depth = UINT32_MAX;
        }
        bool has_children = (i + 1u < count && entries[i + 1u].depth > entries[i].depth);
        bool collapsed = has_children && collapsed_index(state, cache->keys[i]) != SIZE_MAX;
        if (collapsed) {
            hidden_above_depth = entries[i].depth;
        }

        const char *cls = (i == ide->outline_selected) ? "ide-tree-row active" : "ide-tree-row";
        wui_tk_widget *row = wui_tk_row_new(list);
        if (!row) {
            continue;
        }
        wui_tk_widget_set_class(row, cls);
        project_row_ctx *ctx = calloc(1u, sizeof(*ctx));
        if (ctx) {
            ctx->ide = ide;
            ctx->idx = i;
            wui_tk_widget_set_event_handler(row, outline_row_event_cb, ctx);
            wui_tk_widget_set_destroy_observer(row, free_ud_cb, ctx);
        }
        for (uint32_t g = 0u; g < entries[i].depth; g++) {
            wui_tk_widget *gw = wui_tk_row_new(row);
            if (gw) wui_tk_widget_set_class(gw, "ide-tree-guide");
        }
        if (has_children) {
            const char *label = collapsed ? "Expand" : "Collapse";
            add_svg_btn(ide, row, label,
                        collapsed ? WSAP_ICON_CHEVRON_RIGHT_SMALL : WSAP_ICON_CHEVRON_DOWN_SMALL,
                        "ide-icon-btn ide-tree-toggle", label, outline_chev_btn_cb, ide, (uintptr_t)i);
        } else {
            wui_tk_widget *sp = wui_tk_row_new(row);
            if (sp) wui_tk_widget_set_class(sp, "ide-tree-chev");
        }

        wsap_icon_id icon;
        wui_tk_color color;
        wsap_icon_for_symbol(ide->theme, entries[i].kind, &icon, &color);
        wsap_icon_add_widget(ide->icon_cache, row, icon, color, 14u, "ide-tree-icon-slot");
        char loc[24];
        snprintf(loc, sizeof(loc), ":%u", entries[i].start_line + 1u);
        wui_tk_label *lbl = wui_tk_label_new(row, entries[i].name);
        if (lbl) {
            wui_tk_widget_set_class(wui_tk_label_widget(lbl), "ide-tree-label");
        }
        wui_tk_label *ln = wui_tk_label_new(row, loc);
        if (ln) {
            wui_tk_widget_set_class(wui_tk_label_widget(ln), "ide-row-muted");
        }
    }
}

/* Workspaces panel callbacks */

static void ws_remove_root_cb(wui_tk_button *btn, void *ud)
{
    wsap_ide *ide = ud;
    size_t idx = (size_t)(uintptr_t)wui_tk_button_widget(btn)->userdata;
    wsap_ide_close_folder(ide, idx);
}

static void recent_project_cb(wui_tk_button *btn, void *ud)
{
    wsap_ide *ide = ud;
    size_t idx = (size_t)(uintptr_t)wui_tk_button_widget(btn)->userdata;
    if (idx >= ide->settings.recent_project_count) {
        return;
    }
    const char *path = ide->settings.recent_projects[idx];
    if (path && path[0]) {
        wsap_ide_open_folder(ide, path);
    }
}

static void build_left_workspaces(wsap_ide *ide, wui_tk_widget *parent)
{
    wui_tk_widget *bar = wui_tk_row_new(parent);
    wui_tk_widget_set_class(bar, "ide-dock-header");
    add_btn(bar, "Add Folder", "ide-btn-accent", dispatch_btn_cb, ide,
            (uintptr_t)WSAP_ACT_WORKSPACE_ADD_FOLDER_TO_PROJECT);

    wui_tk_widget *list = wui_tk_column_new(parent);
    wui_tk_widget_set_class(list, "ide-scroll-list");
    assign_left_list(ide, list, WSAP_PANEL_ROOTS);

    add_section_title(list, "Workspace Roots");
    size_t rc = ide->project ? wsap_project_root_count(ide->project) : 0u;
    if (rc == 0u) {
        add_empty_state(list, "No workspace folders");
    } else {
        for (size_t i = 0u; i < rc; i++) {
            const char *root = wsap_project_root_path(ide->project, i);
            wui_tk_widget *row = wui_tk_row_new(list);
            wui_tk_widget_set_class(row, "ide-row");
            wui_tk_label_new(row, root ? root : "");
            add_btn(row, "Remove", "ide-btn-compact", ws_remove_root_cb, ide, (uintptr_t)i);
        }
    }

    add_section_title(list, "Recent Projects");
    if (ide->settings.recent_project_count == 0u) {
        wui_tk_label *lbl = wui_tk_label_new(list, "No recent projects");
        if (lbl) {
            wui_tk_widget_set_class(wui_tk_label_widget(lbl), "ide-row ide-row-muted");
        }
        return;
    }
    for (size_t i = 0u; i < ide->settings.recent_project_count; i++) {
        const char *rp = ide->settings.recent_projects[i];
        if (!rp || !rp[0]) {
            continue;
        }
        add_btn(list, rp, "ide-row", recent_project_cb, ide, (uintptr_t)i);
    }
}

static const char *diag_sev_label(enum editor_severity sev)
{
    switch (sev) {
    case EDITOR_SEVERITY_ERROR:   return "ERR";
    case EDITOR_SEVERITY_WARNING: return "WRN";
    case EDITOR_SEVERITY_INFO:    return "INF";
    case EDITOR_SEVERITY_HINT:    return "HNT";
    default:                      return "LOG";
    }
}

static void call_hier_edges_cb(const wsap_lsp_response *resp, void *ud)
{
    wsap_ide *ide = ud;
    if (!ide || !resp) {
        return;
    }
    panel_extra_state *ps = panel_extra_for(ide);
    if (!ps || resp->id <= 0 || resp->id != ps->ch_req_id ||
        resp->session_id != ps->ch_session_id) {
        return;
    }
    ps->ch_req_id = 0;
    ps->ch_loading = false;
    ps->ch_queried = true;
    ps->ch_edge_count = 0u;
    ps->ch_error[0] = '\0';
    if (resp->has_error) {
        copy_str(ps->ch_error, sizeof(ps->ch_error),
                 resp->error_message ? resp->error_message : "Call hierarchy request failed");
        wsap_panels_rebuild_for(ide, WSAP_PANEL_CALL_HIERARCHY);
        return;
    }
    size_t n = resp->call_count < WSAP_CALL_EDGES_MAX ? resp->call_count : WSAP_CALL_EDGES_MAX;
    for (size_t i = 0u; i < n; i++) {
        const wsap_lsp_call_hierarchy_call *c = &resp->calls[i];
        call_hier_item *dst = &ps->ch_edges[ps->ch_edge_count++];
        memset(dst, 0, sizeof(*dst));
        copy_str(dst->name, sizeof(dst->name), c->item.name ? c->item.name : "(unknown)");
        copy_str(dst->detail, sizeof(dst->detail), c->item.detail ? c->item.detail : "");
        copy_lsp_uri_path(dst->path, sizeof(dst->path), c->item.uri);
        /* Both directions report fromRanges in the caller. For outgoing
         * edges the displayed path is the callee's, so jump to its symbol. */
        wsap_lsp_position pos = resp->kind == WSAP_LSP_REQ_CALL_HIERARCHY_INCOMING &&
                                c->from_range_count > 0u && c->from_ranges
            ? c->from_ranges[0].start
            : c->item.selection_range.start;
        dst->line_0 = pos.line;
        dst->col_utf16_0 = pos.character;
    }
    wsap_panels_rebuild_for(ide, WSAP_PANEL_CALL_HIERARCHY);
}

static void request_call_hierarchy_edges(wsap_ide *ide, size_t root_idx)
{
    if (!ide || !ide->lsp || !wsap_lsp_is_alive(ide->lsp)) {
        return;
    }
    panel_extra_state *ps = panel_extra_for(ide);
    if (!ps) {
        return;
    }
    if (root_idx >= ps->ch_root_count || !ps->ch_roots[root_idx].raw_json[0]) {
        ps->ch_loading = false;
        ps->ch_queried = true;
        wsap_panels_rebuild_for(ide, WSAP_PANEL_CALL_HIERARCHY);
        return;
    }
    ps->ch_root_idx = root_idx;
    ps->ch_loading = true;
    ps->ch_error[0] = '\0';
    ps->ch_edge_count = 0u;
    ps->ch_edges_incoming = ide->call_hier_incoming;
    ps->ch_session_id = wsap_lsp_client_session_id(ide->lsp);
    int64_t req = ide->call_hier_incoming
        ? wsap_lsp_call_hierarchy_incoming(ide->lsp, ps->ch_roots[root_idx].raw_json,
                                           call_hier_edges_cb, ide)
        : wsap_lsp_call_hierarchy_outgoing(ide->lsp, ps->ch_roots[root_idx].raw_json,
                                           call_hier_edges_cb, ide);
    ps->ch_req_id = req > 0 ? req : 0;
    if (req < 0) {
        ps->ch_loading = false;
        ps->ch_queried = true;
        copy_str(ps->ch_error, sizeof(ps->ch_error), "Failed to send call hierarchy request");
    }
    wsap_panels_rebuild_for(ide, WSAP_PANEL_CALL_HIERARCHY);
}

static void call_hier_prepare_cb(const wsap_lsp_response *resp, void *ud)
{
    wsap_ide *ide = ud;
    if (!ide || !resp) {
        return;
    }
    panel_extra_state *ps = panel_extra_for(ide);
    if (!ps || resp->id <= 0 || resp->id != ps->ch_req_id ||
        resp->session_id != ps->ch_session_id) {
        return;
    }
    ps->ch_req_id = 0;
    ps->ch_root_count = 0u;
    ps->ch_root_idx = 0u;
    ps->ch_edge_count = 0u;
    ps->ch_error[0] = '\0';
    if (resp->has_error) {
        ps->ch_loading = false;
        ps->ch_queried = true;
        copy_str(ps->ch_error, sizeof(ps->ch_error),
                 resp->error_message ? resp->error_message : "Call hierarchy failed");
        wsap_panels_rebuild_for(ide, WSAP_PANEL_CALL_HIERARCHY);
        return;
    }
    if (resp->call_item_count == 0u) {
        ps->ch_loading = false;
        ps->ch_queried = true;
        wsap_panels_rebuild_for(ide, WSAP_PANEL_CALL_HIERARCHY);
        return;
    }
    size_t max_n = resp->call_item_count < WSAP_CALL_ITEMS_MAX
        ? resp->call_item_count : WSAP_CALL_ITEMS_MAX;
    for (size_t i = 0u; i < max_n; i++) {
        const wsap_lsp_call_hierarchy_item *it = &resp->call_items[i];
        if (!it->raw_json || strlen(it->raw_json) >= WSAP_CALL_RAW_MAX) {
            continue;
        }
        call_hier_root_item *root = &ps->ch_roots[ps->ch_root_count++];
        call_hier_item *dst = &root->item;
        memset(dst, 0, sizeof(*dst));
        copy_str(dst->name, sizeof(dst->name), it->name ? it->name : "(symbol)");
        copy_str(dst->detail, sizeof(dst->detail), it->detail ? it->detail : "");
        copy_lsp_uri_path(dst->path, sizeof(dst->path), it->uri);
        copy_str(root->raw_json, sizeof(root->raw_json), it->raw_json);
        dst->line_0 = it->selection_range.start.line;
        dst->col_utf16_0 = it->selection_range.start.character;
    }
    if (ps->ch_root_count == 0u) {
        ps->ch_loading = false;
        ps->ch_queried = true;
        copy_str(ps->ch_error, sizeof(ps->ch_error), "Call hierarchy item payload too large");
        wsap_panels_rebuild_for(ide, WSAP_PANEL_CALL_HIERARCHY);
        return;
    }
    request_call_hierarchy_edges(ide, 0u);
}

static void request_call_hierarchy_ex(wsap_ide *ide, bool rebuild)
{
    if (!ide || !ide->lsp || !wsap_lsp_is_alive(ide->lsp)) {
        return;
    }
    panel_extra_state *ps = panel_extra_for(ide);
    if (!ps) {
        return;
    }
    wsap_editor_view *ev = wsap_ide_active_editor(ide);
    if (!ev || !ev->doc) {
        return;
    }
    const char *path = editor_document_path(ev->doc);
    if (!path || !path[0]) {
        return;
    }
    char *uri = wsap_lsp_path_to_uri(path);
    if (!uri) {
        return;
    }
    const struct wsap_cursor *pc = wsap_cursors_primary_const(&ev->cursors);
    struct editor_position ep = { 0u, 0u };
    if (!editor_text_position(editor_document_text(ev->doc),
                              pc ? pc->head : 0u, EDITOR_COLUMN_UTF16, &ep)) {
        free(uri);
        return;
    }
    ps->ch_loading = true;
    ps->ch_error[0] = '\0';
    ps->ch_edge_count = 0u;
    ps->ch_root_count = 0u;
    ps->ch_session_id = wsap_lsp_client_session_id(ide->lsp);
    wsap_lsp_position pos = { ep.line, ep.character };
    int64_t req = wsap_lsp_call_hierarchy_prepare(ide->lsp, uri, pos,
                                                  call_hier_prepare_cb, ide);
    free(uri);
    ps->ch_req_id = req > 0 ? req : 0;
    if (req < 0) {
        ps->ch_loading = false;
        ps->ch_queried = true;
        copy_str(ps->ch_error, sizeof(ps->ch_error), "Failed to send prepareCallHierarchy");
    }
    if (rebuild) {
        wsap_panels_rebuild_for(ide, WSAP_PANEL_CALL_HIERARCHY);
    }
}

static void request_call_hierarchy(wsap_ide *ide)
{
    request_call_hierarchy_ex(ide, true);
}

typedef struct call_hier_row_ctx {
    wsap_ide *ide;
    size_t idx;
    bool is_root;
    char *path;
    bool hovering;
    uint32_t line_0;
    uint32_t col_utf16_0;
    bool pressed;
    bool started_dnd;
    char title[];
} call_hier_row_ctx;

static void call_hier_row_free(wui_tk_widget *widget, void *ud)
{
    call_hier_row_ctx *ctx = ud;
    if (!ctx) {
        return;
    }
    wsap_call_preview_cancel(ctx->ide, widget);
    free(ctx->path);
    free(ctx);
}

static bool call_hier_row_event_cb(wui_tk_widget *widget, const wui_tk_ui_event *ev, void *ud)
{
    call_hier_row_ctx *ctx = ud;
    if (!ctx || !ctx->ide || !ev) {
        return false;
    }
    wsap_ide *ide = ctx->ide;
    if (ev->kind == WUI_TK_EVENT_POINTER) {
        const wui_tk_pointer_event *p = &ev->data.pointer;
        if (p->kind == WUI_TK_POINTER_MOTION && !ctx->pressed && !ctx->hovering) {
            ctx->hovering = true;
            wui_tk_widget_set_tooltip(widget, ctx->title);
            wsap_call_preview_start(ide, widget, ctx->path, ctx->line_0);
        } else if (p->kind == WUI_TK_POINTER_LEAVE || p->kind == WUI_TK_POINTER_PRESS) {
            ctx->hovering = false;
            wsap_call_preview_cancel(ide, widget);
        }
        if (p->kind == WUI_TK_POINTER_PRESS && p->button == WUI_TK_POINTER_BUTTON_PRIMARY) {
            ctx->pressed = true;
            ctx->started_dnd = begin_file_dnd_candidate(
                ide, widget, ctx->path, basename_of(ctx->path), false, false, p->pos);
            wui_tk_widget_capture_pointer(widget);
            return true;
        }
    }
    bool clicked = false;
    if (!finish_dnd_candidate_event(ide, widget, ev, &ctx->pressed, &ctx->started_dnd, &clicked)) {
        return false;
    }
    if (clicked) {
        bool is_root = ctx->is_root;
        size_t idx = ctx->idx;
        uint32_t line_0 = ctx->line_0;
        uint32_t col_utf16_0 = ctx->col_utf16_0;
        char path_copy[WSAP_CALL_PATH_MAX];
        copy_str(path_copy, sizeof(path_copy), ctx->path ? ctx->path : "");
        if (path_copy[0]) {
            open_file_utf16(ide, path_copy, line_0, col_utf16_0);
        }
        if (is_root) {
            request_call_hierarchy_edges(ide, idx);
        }
    }
    return true;
}

static void add_call_row(wsap_ide *ide, wui_tk_widget *list, const call_hier_item *item,
                         size_t idx, bool root, bool active)
{
    wui_tk_widget *row = wui_tk_row_new(list);
    if (!row) return;
    wui_tk_widget_set_class(row, active ? "ide-tree-row ide-call-row active" : "ide-tree-row ide-call-row");
    char loc[WSAP_CALL_PATH_MAX + 32] = "";
    if (item->path[0]) {
        snprintf(loc, sizeof(loc), "%s:%u:%u", item->path,
                 item->line_0 + 1u, item->col_utf16_0 + 1u);
    }
    char title[sizeof(loc) + sizeof(item->name) + sizeof(item->detail) + 8];
    bool detail = item->detail[0] && strcmp(item->detail, item->name);
    snprintf(title, sizeof(title), "%s%s%s%s%s", item->name,
             detail ? "  ·  " : "", detail ? item->detail : "", loc[0] ? "\n" : "", loc);
    wui_tk_widget_set_tooltip(row, title);
    size_t len = strlen(title) + 1;
    call_hier_row_ctx *ctx = calloc(1u, sizeof(*ctx) + len);
    if (ctx) {
        ctx->ide = ide;
        ctx->idx = idx;
        ctx->is_root = root;
        ctx->path = strdup(item->path);
        memcpy(ctx->title, title, len);
        ctx->line_0 = item->line_0;
        ctx->col_utf16_0 = item->col_utf16_0;
        wui_tk_widget_set_event_handler(row, call_hier_row_event_cb, ctx);
        wui_tk_widget_set_destroy_observer(row, call_hier_row_free, ctx);
    }
    if (!root) {
        wui_tk_widget *indent = wui_tk_row_new(row);
        if (indent) wui_tk_widget_set_class(indent, "ide-tree-guide");
    }
    wsap_icon_add_file(ide->icon_cache, ide->theme, row, item->path, 14u, "ide-row-icon");
    wui_tk_label *name = wui_tk_label_new(row, item->name);
    if (name) {
        wui_tk_widget_set_class(wui_tk_label_widget(name), root ? "ide-tree-dir" : "ide-tree-label");
        wui_tk_label_set_wrap(name, WUI_TK_LABEL_ELLIPSIS);
    }
    if (loc[0]) {
        wui_tk_label *location = wui_tk_label_new(row, basename_of(loc));
        if (location) {
            wui_tk_widget_set_class(wui_tk_label_widget(location), "ide-call-location");
            wui_tk_label_set_wrap(location, WUI_TK_LABEL_ELLIPSIS);
        }
    }
    for (wui_tk_widget *child = row->first_child; child; child = child->next_sibling)
        wui_tk_widget_set_pointer_transparent(child, true);
}

static void call_hier_toggle_cb(wui_tk_button *btn, void *ud)
{
    (void)btn;
    wsap_ide *ide = ud;
    if (!ide) {
        return;
    }
    ide->call_hier_incoming = !ide->call_hier_incoming;
    panel_extra_state *ps = panel_extra_for(ide);
    if (!ps) {
        return;
    }
    if (ps->ch_root_count > 0u && ps->ch_root_idx < ps->ch_root_count &&
        ide->lsp && wsap_lsp_is_alive(ide->lsp)) {
        request_call_hierarchy_edges(ide, ps->ch_root_idx);
        return;
    }
    request_call_hierarchy(ide);
}

static void call_hier_refresh_cb(wui_tk_button *btn, void *ud)
{
    (void)btn;
    wsap_ide *ide = ud;
    if (!ide->lsp || !wsap_lsp_is_alive(ide->lsp)) {
        wsap_ide_show_toast(ide, "No active language server", NULL);
        return;
    }
    request_call_hierarchy(ide);
}

static void diag_show_more_cb(wui_tk_button *btn, void *ud)
{
    (void)btn;
    wsap_ide *ide = ud;
    panel_extra_state *ps = panel_extra_for(ide);
    if (!ps) {
        return;
    }
    if (ps->diag_display_limit < SIZE_MAX - WSAP_MAX_DIAG_CARDS) {
        ps->diag_display_limit += WSAP_MAX_DIAG_CARDS;
    }
    wsap_panels_rebuild_for(ide, WSAP_PANEL_DIAGNOSTICS);
}

static bool open_diagnostic_menu(wsap_ide *ide, wui_tk_widget *widget, wui_tk_vec2i pos,
                                 const char *message, const char *path, uint32_t line, uint32_t column);

typedef struct diag_jump_ctx {
    wsap_ide *ide;
    wui_tk_label *message;
    uint32_t line, col;
    bool local, pressed, started_dnd, utf16;
    char path[];
} diag_jump_ctx;

static void open_problem(wsap_ide *ide, const char *path, uint32_t line, uint32_t column, bool utf16)
{
    /* Opening the document can rebuild the panel that owns path. */
    char *target = strdup(path);
    if (!target) return;
    if (utf16)
        wsap_ide_open_lsp_location(ide, target, (wsap_lsp_position){line - 1u, column - 1u});
    else
        wsap_ide_open_file(ide, target, line, column);
    free(target);
}

static bool diag_jump_event_cb(wui_tk_widget *widget, const wui_tk_ui_event *ev, void *ud)
{
    diag_jump_ctx *ctx = ud;
    if (!ctx || !ev) return false;
    wsap_ide *ide = ctx->ide;
    if (ev->kind == WUI_TK_EVENT_POINTER) {
        const wui_tk_pointer_event *p = &ev->data.pointer;
        if (p->kind == WUI_TK_POINTER_PRESS && p->button == WUI_TK_POINTER_BUTTON_SECONDARY) {
            const wsap_tab *tab = ctx->local ? wsap_ide_active_tab(ide) : NULL;
            return open_diagnostic_menu(ide, widget, p->pos, wui_tk_label_text(ctx->message),
                                        tab ? tab->path : ctx->path, ctx->line, ctx->col);
        }
        if (p->kind == WUI_TK_POINTER_PRESS && p->button == WUI_TK_POINTER_BUTTON_PRIMARY) {
            if (ctx->local) {
                wsap_ide_jump_to(ide, ctx->line, ctx->col);
                wsap_panels_rebuild_for(ide, WSAP_PANEL_DIAGNOSTICS);
                return true;
            }
            if (!ctx->path[0]) return false;
            ctx->pressed = true;
            ctx->started_dnd = begin_file_dnd_candidate(
                ide, widget, ctx->path, basename_of(ctx->path), false, false, p->pos);
            wui_tk_widget_capture_pointer(widget);
            return true;
        }
    }
    bool clicked = false;
    if (!finish_dnd_candidate_event(ide, widget, ev, &ctx->pressed, &ctx->started_dnd, &clicked)) {
        return false;
    }
    if (clicked && ctx->path[0]) open_problem(ide, ctx->path, ctx->line, ctx->col, ctx->utf16);
    return true;
}

static wui_tk_widget *add_diagnostic_card(wsap_ide *ide, wui_tk_widget *list,
                                          const struct editor_diagnostic *d,
                                          const char *location, const char *file,
                                          const char *path, uint32_t line, uint32_t col, bool utf16)
{
    static const struct {
        const char *card, *label, *name;
    } styles[] = {
        [EDITOR_SEVERITY_ERROR] = { "ide-diag-card ide-diag-err", "ide-diag-sev-err", "error" },
        [EDITOR_SEVERITY_WARNING] = { "ide-diag-card ide-diag-wrn", "ide-diag-sev-wrn", "warning" },
        [EDITOR_SEVERITY_INFO] = { "ide-diag-card ide-diag-info", "ide-diag-sev-info", "info" },
        [EDITOR_SEVERITY_HINT] = { "ide-diag-card ide-diag-hint", "ide-diag-sev-info", "hint" },
    };
    unsigned sev = (unsigned)d->severity;
    if (sev >= sizeof(styles) / sizeof(*styles)) sev = EDITOR_SEVERITY_HINT;
    wui_tk_widget *card = wui_tk_column_new(list);
    if (!card) return NULL;
    wui_tk_widget_set_class(card, styles[sev].card);
    wui_tk_widget *hdr = wui_tk_row_new(card);
    if (hdr) {
        wui_tk_widget_set_class(hdr, "ide-diag-hdr");
        if (file) wsap_icon_add_file(ide->icon_cache, ide->theme, hdr, file, 14u, "ide-row-icon");
        const char *name = file ? styles[sev].name : diag_sev_label(d->severity);
        wui_tk_label *label = wui_tk_label_new(hdr, name);
        if (label) wui_tk_widget_set_class(wui_tk_label_widget(label), styles[sev].label);
        wui_tk_label *loc = wui_tk_label_new(hdr, location);
        if (loc) wui_tk_widget_set_class(wui_tk_label_widget(loc), "ide-diag-loc");
        if (d->source && d->source[0]) {
            wui_tk_label *source = wui_tk_label_new(hdr, d->source);
            if (source) wui_tk_widget_set_class(wui_tk_label_widget(source), "ide-diag-src");
        }
    }
    wui_tk_label *message = wui_tk_label_new(card, d->message ? d->message : "");
    if (message) {
        wui_tk_widget_set_class(wui_tk_label_widget(message), "ide-diag-msg");
        wui_tk_label_set_wrap(message, WUI_TK_LABEL_WRAP_WORD);
        size_t len = path ? strlen(path) : 0;
        diag_jump_ctx *ctx = calloc(1, sizeof(*ctx) + len + 1);
        if (ctx) {
            ctx->ide = ide;
            ctx->message = message;
            ctx->line = line;
            ctx->col = col;
            ctx->local = !file;
            ctx->utf16 = utf16;
            if (len) memcpy(ctx->path, path, len);
            wui_tk_widget_set_event_handler(card, diag_jump_event_cb, ctx);
            wui_tk_widget_set_destroy_observer(card, free_ud_cb, ctx);
        }
    }
    return card;
}

static void build_panel_diagnostics(wsap_ide *ide, wui_tk_widget *parent)
{
    wui_tk_widget *list = wui_tk_column_new(parent);
    wui_tk_widget_set_class(list, "ide-scroll-list");

    wsap_editor_view *ev = wsap_ide_active_editor(ide);
    size_t count = (ev && ev->diagnostics) ? editor_diagnostics_count(ev->diagnostics) : 0u;
    if (count == 0u) {
        add_empty_state(list, "No diagnostics");
        return;
    }
    panel_extra_state *ps = panel_extra_for(ide);
    const char *cur_path = (ev && ev->doc) ? editor_document_path(ev->doc) : NULL;
    size_t limit = WSAP_MAX_DIAG_CARDS;
    if (ps) {
        const char *cmp = cur_path ? cur_path : "";
        if (strcmp(ps->diag_limit_path, cmp) != 0) {
            copy_str(ps->diag_limit_path, sizeof(ps->diag_limit_path), cmp);
            ps->diag_display_limit = WSAP_MAX_DIAG_CARDS;
        }
        if (ps->diag_display_limit > 0u) {
            limit = ps->diag_display_limit;
        }
    }
    size_t show_count = count < limit ? count : limit;
    const struct editor_text *text = editor_document_text(ev->doc);
    for (size_t i = 0u; i < show_count; i++) {
        struct editor_diagnostic d = { 0 };
        if (!editor_diagnostics_get(ev->diagnostics, i, &d)) {
            continue;
        }
        uint32_t line = 0u;
        uint64_t col = 0u;
        editor_text_locate(text, d.range.start, &line, &col);
        if (line == UINT32_MAX || col >= UINT32_MAX) {
            continue;
        }
        char loc[48];
        snprintf(loc, sizeof(loc), "%u:%llu", line + 1u, (unsigned long long)(col + 1u));
        add_diagnostic_card(ide, list, &d, loc, NULL, NULL, line + 1, (uint32_t)col + 1, false);
    }
    if (count > show_count) {
        char mbuf[96];
        snprintf(mbuf, sizeof(mbuf), "Show More (%zu of %zu shown)", show_count, count);
        add_btn(list, mbuf, "ide-row ide-row-muted", diag_show_more_cb, ide, 0u);
    }
}

static void build_panel_call_hierarchy(wsap_ide *ide, wui_tk_widget *parent)
{
    panel_extra_state *ps = panel_extra_for(ide);
    if (!ps) {
        return;
    }
    if (ide->call_hier_open) {
        ide->call_hier_open = false;
        if (ide->lsp && wsap_lsp_is_alive(ide->lsp) && !ps->ch_loading) {
            /* Skip recursive rebuild: caller still holds content and indicator pointers. */
            request_call_hierarchy_ex(ide, false);
        }
    }
    wui_tk_widget *bar = wui_tk_row_new(parent);
    wui_tk_widget_set_class(bar, "ide-dock-header");
    add_btn(bar, ide->call_hier_incoming ? "Direction: Incoming" : "Direction: Outgoing",
            "ide-btn-compact", call_hier_toggle_cb, ide, 0u);
    add_btn(bar, "Query", "ide-btn-accent", call_hier_refresh_cb, ide, 0u);

    wui_tk_widget *list = wui_tk_column_new(parent);
    wui_tk_widget_set_class(list, "ide-scroll-list");

    if (!ide->lsp || !wsap_lsp_is_alive(ide->lsp)) {
        add_empty_state(list, "Start a language server to inspect calls");
        return;
    }
    if (ps->ch_loading) {
        add_empty_state(list, "Loading call hierarchy...");
        return;
    }
    if (ps->ch_error[0]) {
        add_empty_state(list, ps->ch_error);
        return;
    }
    if (!ps->ch_queried && ps->ch_root_count == 0u) {
        add_empty_state(list, ide->call_hier_incoming
                                  ? "Click Query to load incoming calls"
                                  : "Click Query to load outgoing calls");
        return;
    }
    if (ps->ch_root_count == 0u) {
        add_empty_state(list, "No call hierarchy items at cursor");
        return;
    }

    add_section_title(list, "Symbol");
    for (size_t i = 0u; i < ps->ch_root_count; i++) {
        add_call_row(ide, list, &ps->ch_roots[i].item, i, true, i == ps->ch_root_idx);
    }

    char heading[64];
    snprintf(heading, sizeof(heading), "%zu %s call%s",
             ps->ch_edge_count,
             ps->ch_edges_incoming ? "incoming" : "outgoing",
             ps->ch_edge_count == 1u ? "" : "s");
    add_section_title(list, heading);

    if (ps->ch_edge_count == 0u) {
        add_empty_state(list, ps->ch_edges_incoming ? "No incoming calls" : "No outgoing calls");
        return;
    }
    for (size_t i = 0u; i < ps->ch_edge_count; i++) {
        add_call_row(ide, list, &ps->ch_edges[i], i, false, false);
    }
}

/* --- Bottom dock: Problems, Terminal, Debug & Console --- */

typedef struct dock_term_tab_ctx {
    wsap_ide *ide;
    size_t index;
    bool pressed;
    bool started_dnd;
} dock_term_tab_ctx;

static void count_all_diagnostics(const wsap_ide *ide, size_t *out_err,
                                  size_t *out_wrn, size_t *out_other)
{
    const size_t *counts = ide ? ide->problems.counts : NULL;
    size_t err_total = counts ? counts[EDITOR_SEVERITY_ERROR] : 0;
    size_t wrn_total = counts ? counts[EDITOR_SEVERITY_WARNING] : 0;
    size_t other_total = counts ? counts[EDITOR_SEVERITY_INFO] + counts[EDITOR_SEVERITY_HINT] : 0;
    for (wsap_pane_node *n = wsap_pane_first_leaf(ide ? ide->pane_root : NULL);
         n; n = wsap_pane_next_leaf(n)) {
        for (size_t ti = 0u; ti < n->pane->tab_count; ti++) {
            wsap_tab *t = n->pane->tabs[ti];
            if (!t || !t->editor || !t->editor->diagnostics) continue;
            err_total += editor_diagnostics_count_severity(t->editor->diagnostics, EDITOR_SEVERITY_ERROR);
            wrn_total += editor_diagnostics_count_severity(t->editor->diagnostics, EDITOR_SEVERITY_WARNING);
            other_total += editor_diagnostics_count_severity(t->editor->diagnostics, EDITOR_SEVERITY_INFO);
            other_total += editor_diagnostics_count_severity(t->editor->diagnostics, EDITOR_SEVERITY_HINT);
        }
    }
    if (out_err) *out_err = err_total;
    if (out_wrn) *out_wrn = wrn_total;
    if (out_other) *out_other = other_total;
}

static void new_dock_term_cb(wui_tk_button *btn, void *ud)
{
    (void)btn;
    wsap_ide *ide = ud;
    if (ide) {
        wsap_ide_new_dock_terminal(ide);
    }
}

static void popout_dock_term_cb(wui_tk_button *btn, void *ud)
{
    (void)btn;
    wsap_ide *ide = ud;
    if (ide) {
        wsap_ide_open_terminal_tab(ide, NULL, NULL);
    }
}

static void open_problems_tab_cb(wui_tk_button *btn, void *ud)
{
    (void)btn;
    wsap_ide *ide = ud;
    if (ide) {
        wsap_dispatch_action(ide, WSAP_ACT_DIAGNOSTICS_DEPLOY, NULL);
    }
}

static bool dock_term_tab_event_cb(wui_tk_widget *widget, const wui_tk_ui_event *ev, void *ud)
{
    dock_term_tab_ctx *ctx = ud;
    if (!ctx || !ctx->ide || !ev) return false;
    wsap_ide *ide = ctx->ide;
    size_t idx = ctx->index;
    if (ev->kind == WUI_TK_EVENT_POINTER) {
        const wui_tk_pointer_event *p = &ev->data.pointer;
        if (p->kind == WUI_TK_POINTER_PRESS && p->button == WUI_TK_POINTER_BUTTON_MIDDLE) {
            wsap_ide_close_dock_terminal(ide, idx);
            return true;
        }
        if (p->kind == WUI_TK_POINTER_PRESS && p->button == WUI_TK_POINTER_BUTTON_PRIMARY) {
            if (idx >= ide->dock_term_count) {
                return false;
            }
            ctx->pressed = true;
            ctx->started_dnd = false;
            if (ide->dnd) {
                const wsap_dock_terminal *dt = &ide->dock_terms[idx];
                wsap_dnd_payload payload = { 0 };
                payload.kind = WSAP_DND_DOCK_TERM;
                payload.dock_term_idx = idx;
                copy_str(payload.label, sizeof(payload.label),
                         dt->title[0] ? dt->title : "Terminal");
                payload.icon_id = WSAP_ICON_FILE_TERMINAL;
                begin_panel_drag(ide, widget, &payload, p->pos);
                ctx->started_dnd = true;
            }
            wui_tk_widget_capture_pointer(widget);
            return true;
        }
    }
    bool clicked = false;
    if (!finish_dnd_candidate_event(ide, widget, ev, &ctx->pressed, &ctx->started_dnd, &clicked)) {
        return false;
    }
    if (clicked) {
        wsap_ide_select_dock_terminal(ide, idx);
    }
    return true;
}

static void dock_term_tab_close_click(wui_tk_button *btn, void *ud)
{
    wsap_ide *ide = ud;
    size_t idx = (size_t)(uintptr_t)wui_tk_button_widget(btn)->userdata;
    wsap_ide_close_dock_terminal(ide, idx);
}

static void start_dock_term_cb(wui_tk_button *btn, void *ud)
{
    (void)btn;
    wsap_ide_new_dock_terminal((wsap_ide *)ud);
}

static void forget_terminal_strip(wui_tk_widget *widget, void *ud)
{
    panel_extra_state *ps = panel_extra_for(ud);
    if (ps && ps->terminal_strip == widget) ps->terminal_strip = NULL;
}

static void build_dock_term_tabs(wsap_ide *ide, wui_tk_widget *parent)
{
    panel_extra_state *ps = panel_extra_for(ide);
    if (!ps) return;
    wui_tk_widget *strip = wui_tk_row_new(parent);
    if (!strip) return;
    ps->terminal_strip = strip;
    if (ps->terminal_index != ide->dock_term_active) ps->terminal_tabs.reveal = true;
    ps->terminal_index = ide->dock_term_active;
    wui_tk_widget_set_class(strip, "ide-term-tabs");
    wui_tk_widget_set_scroll_offset(strip, (wui_tk_vec2i){ps->terminal_scroll, 0});
    wui_tk_widget_set_event_handler(strip, wsap_tabbar_scroll_event, &ps->terminal_remainder);
    wui_tk_widget_set_destroy_observer(strip, forget_terminal_strip, ide);

    for (size_t i = 0u; i < ide->dock_term_count; i++) {
        const wsap_dock_terminal *dt = &ide->dock_terms[i];
        bool active = (i == ide->dock_term_active);
        wui_tk_widget *chip = wui_tk_row_new(strip);
        if (!chip) {
            continue;
        }
        wui_tk_widget_set_class(chip, active ? "ide-term-tab active" : "ide-term-tab");
        dock_term_tab_ctx *ctx = calloc(1u, sizeof(*ctx));
        if (ctx) {
            ctx->ide = ide;
            ctx->index = i;
            wui_tk_widget_set_keeps_press_focus(chip, true);
            wui_tk_widget_set_event_handler(chip, dock_term_tab_event_cb, ctx);
            wui_tk_widget_set_destroy_observer(chip, free_ud_cb, ctx);
        }

        wui_tk_color ic_col = active && ide->theme
            ? ide->theme->accent
            : (ide->theme ? ide->theme->fg_muted : wui_tk_rgb(150, 158, 170));
        wsap_icon_add_widget(ide->icon_cache, chip, WSAP_ICON_FILE_TERMINAL,
                             ic_col, 16u, "ide-tab-icon");

        char label[96];
        snprintf(label, sizeof(label), "%s%s",
                 dt->title[0] ? dt->title : "Terminal",
                 (dt->term && dt->term->exited) ? " (exited)" : "");
        wui_tk_label_new(chip, label);

        add_svg_btn(ide, chip, "Close Terminal", WSAP_ICON_CLOSE,
                    "ide-term-tab-close", "Close Terminal",
                    dock_term_tab_close_click, ide, (uintptr_t)i);
    }

    add_svg_btn(ide, strip, "New Terminal", WSAP_ICON_PLUS, "ide-icon-btn",
                "New Terminal", new_dock_term_cb, ide, 0u);
}

/* Virtualized custom-painted Problems list (single string pool, O(visible) paint). */

typedef struct problem_row_item {
    uint32_t path_off;         /* offset in pool, UINT32_MAX when none */
    uint32_t display_path_off; /* offset in pool */
    uint32_t msg_off;          /* offset in pool */
    uint32_t line;
    uint32_t col;
    uint8_t severity;
    bool utf16;
} problem_row_item;

typedef struct problems_list_view {
    wui_tk_widget widget;
    wsap_ide *ide;
    float scroll_remainder;
    problem_row_item *items;
    size_t count;
    char *pool;
    size_t pool_len;
    size_t pool_cap;
    size_t hovered_row;
    size_t pressed_row;
    bool pressed;
    bool started_dnd;
    char tooltip_buf[512];
} problems_list_view;

static uint32_t problems_pool_push(problems_list_view *v, const char *s)
{
    if (!v || !s) {
        return UINT32_MAX;
    }
    size_t slen = strlen(s);
    if (slen >= UINT32_MAX || v->pool_len >= UINT32_MAX - slen) {
        return UINT32_MAX;
    }
    size_t need = v->pool_len + slen + 1u;
    if (need > v->pool_cap) {
        size_t ncap = v->pool_cap ? v->pool_cap * 2u : 1024u;
        while (ncap < need) {
            if (ncap > SIZE_MAX / 2u) {
                return UINT32_MAX;
            }
            ncap *= 2u;
        }
        char *grown = realloc(v->pool, ncap);
        if (!grown) {
            return UINT32_MAX;
        }
        v->pool = grown;
        v->pool_cap = ncap;
    }
    uint32_t off = (uint32_t)v->pool_len;
    memcpy(v->pool + v->pool_len, s, slen + 1u);
    v->pool_len += slen + 1u;
    return off;
}

static size_t problems_view_row_at(const wui_tk_widget *widget, const problems_list_view *v,
                                   wui_tk_vec2f pos)
{
    wui_tk_rect2f bounds = wui_tk_custom_bounds(widget);
    if (pos.x < 0.0f || pos.y < 0.0f || pos.x >= bounds.width || pos.y >= bounds.height) {
        return SIZE_MAX;
    }
    wui_tk_insets2f pad = wui_tk_custom_padding(widget);
    wui_tk_vec2f scroll = wui_tk_custom_scroll_offset(widget);
    float rh = panel_row_height(v->ide);
    float cy = pos.y + scroll.y - pad.top;
    if (cy < 0.0f || rh <= 0.0f) {
        return SIZE_MAX;
    }
    size_t idx = (size_t)floorf(cy / rh);
    return idx < v->count ? idx : SIZE_MAX;
}

static wui_tk_vec2f problems_view_measure(const wui_tk_widget *widget, wui_tk_constraintsf c)
{
    (void)widget;
    (void)c;
    return (wui_tk_vec2f){ 0.0f, 0.0f };
}

static wui_tk_vec2f problems_view_content_size(const wui_tk_widget *widget)
{
    const problems_list_view *v = WUI_TK_CONTAINER_OF(widget, problems_list_view, widget);
    if (!v || v->count == 0u) {
        return (wui_tk_vec2f){ 0.0f, 0.0f };
    }
    wui_tk_insets2f pad = wui_tk_custom_padding(widget);
    float rh = panel_row_height(v->ide);
    return (wui_tk_vec2f){ 0.0f, pad.top + pad.bottom + (float)v->count * rh };
}

static void problems_view_paint(const wui_tk_widget *widget, wui_tk_canvas *canvas)
{
    const problems_list_view *v = WUI_TK_CONTAINER_OF(widget, problems_list_view, widget);
    if (!canvas || !v || !v->ide) {
        return;
    }
    wui_tk_rect2f bounds = canvas->bounds;
    if (bounds.width <= 0.0f || bounds.height <= 0.0f) {
        return;
    }
    if (!wui_tk_canvas_push_clip(canvas, bounds)) {
        return;
    }

    const wsap_ide *ide = v->ide;
    const wsap_theme *th = panel_theme(ide);
    float fs = panel_ui_font_size(ide);
    float rh = panel_row_height(ide);
    float text_h = ceilf(fs * 1.3f);
    float text_off_y = (rh - text_h) * 0.5f;
    wui_tk_insets2f pad = wui_tk_custom_padding(widget);
    wui_tk_vec2f scroll = wui_tk_custom_scroll_offset(widget);
    wui_tk_color fg_col = th ? th->fg : wui_tk_rgb(220, 224, 232);
    wui_tk_color muted_col = th ? th->fg_muted : wui_tk_rgb(140, 148, 160);

    float vis_top = scroll.y - pad.top;
    size_t first = vis_top > 0.0f ? (size_t)floorf(vis_top / rh) : 0u;
    float vis_bot = scroll.y + bounds.height - pad.top;
    size_t last = vis_bot > 0.0f ? (size_t)ceilf(vis_bot / rh) : 0u;
    if (last > v->count) {
        last = v->count;
    }

    for (size_t i = first; i < last; i++) {
        float y = pad.top + (float)i * rh - scroll.y;
        bool is_pressed = (v->pressed && i == v->pressed_row);
        bool is_hover = (i == v->hovered_row);
        if (is_pressed && th) {
            (void)wui_tk_canvas_rect(canvas, (wui_tk_rect2f){ 0.0f, y, bounds.width, rh },
                                     th->active);
        } else if (is_hover && th) {
            (void)wui_tk_canvas_rect(canvas, (wui_tk_rect2f){ 0.0f, y, bounds.width, rh },
                                     th->hover);
        }

        const problem_row_item *it = &v->items[i];
        const char *fpath = (it->path_off != UINT32_MAX && v->pool) ? v->pool + it->path_off : NULL;
        const char *dpath = (it->display_path_off != UINT32_MAX && v->pool)
            ? v->pool + it->display_path_off : "Untitled";
        const char *msg = (it->msg_off != UINT32_MAX && v->pool) ? v->pool + it->msg_off : "";

        float x = 10.0f;
        const char *icon_name = (fpath && fpath[0]) ? fpath : dpath;
        wsap_icon_id fid = WSAP_ICON_FILE;
        wui_tk_color fcol = muted_col;
        wsap_icon_for_file(th, icon_name, &fid, &fcol);
        panel_draw_icon(canvas, widget, ide, fid, fcol, icon_name,
                        (wui_tk_rect2f){ x, y + (rh - 16.0f) * 0.5f, 16.0f, 16.0f });
        x += 24.0f;

        const char *sev_txt = diag_sev_label((enum editor_severity)it->severity);
        wui_tk_color sev_col = muted_col;
        if (th) {
            sev_col = it->severity == EDITOR_SEVERITY_ERROR ? th->error
                    : it->severity == EDITOR_SEVERITY_WARNING ? th->git_modified
                    : it->severity == EDITOR_SEVERITY_INFO ? th->accent
                    : th->hint;
        }
        size_t slen = strlen(sev_txt);
        float sev_w = panel_measure_text(widget, sev_txt, slen,
                                         WUI_TK_FONT_BOLD, 600u, fmaxf(9.0f, fs - 1.0f));
        panel_draw_text(canvas, (wui_tk_rect2f){ x, y + text_off_y, sev_w + 4.0f, text_h },
                        sev_txt, slen, WUI_TK_FONT_BOLD, 600u, fmaxf(9.0f, fs - 1.0f), sev_col);
        x += sev_w + 8.0f;

        float avail_w = bounds.width - x - 12.0f;
        if (avail_w > 4.0f && wui_tk_canvas_push_clip(canvas, (wui_tk_rect2f){ x, y, avail_w, rh })) {
            char loc[320];
            int ln = snprintf(loc, sizeof(loc), "%s:%u:%u", dpath, it->line, it->col);
            size_t llen = ln > 0 ? (size_t)ln : 0u;
            float loc_w = panel_measure_text(widget, loc, llen, WUI_TK_FONT_REGULAR, 400u, fs);
            if (llen > 0u) {
                panel_draw_text(canvas, (wui_tk_rect2f){ x, y + text_off_y, loc_w + 4.0f, text_h },
                                loc, llen, WUI_TK_FONT_REGULAR, 400u, fs, muted_col);
            }
            float msg_x = x + loc_w + 10.0f;
            float msg_w = (x + avail_w) - msg_x;
            if (msg_w > 4.0f && msg[0]) {
                char line_buf[320];
                size_t mlen = sanitize_single_line(msg, line_buf, sizeof(line_buf));
                if (mlen > 0u) {
                    panel_draw_text(canvas, (wui_tk_rect2f){ msg_x, y + text_off_y, msg_w, text_h },
                                    line_buf, mlen, WUI_TK_FONT_REGULAR, 400u, fs, fg_col);
                }
            }
            (void)wui_tk_canvas_pop_clip(canvas);
        }
    }

    (void)wui_tk_canvas_pop_clip(canvas);
}

static bool problems_view_event(wui_tk_widget *widget, const wui_tk_custom_event *event)
{
    problems_list_view *v = WUI_TK_CONTAINER_OF(widget, problems_list_view, widget);
    if (!event || !event->raw || !v || !v->ide) {
        return false;
    }
    wsap_ide *ide = v->ide;
    const wui_tk_ui_event *ev = event->raw;

    if (ev->kind == WUI_TK_EVENT_POINTER) {
        const wui_tk_pointer_event *p = &ev->data.pointer;
        if (p->kind == WUI_TK_POINTER_SCROLL) {
            return panel_virtual_wheel_fallback(widget, event, panel_row_height(ide),
                                                &v->scroll_remainder);
        }
        if (p->kind == WUI_TK_POINTER_MOTION) {
            size_t next = problems_view_row_at(widget, v, event->pos);
            if (next != v->hovered_row) {
                v->hovered_row = next;
                wui_tk_widget_invalidate_flags(widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
            }
            return false;
        }
        if (p->kind == WUI_TK_POINTER_LEAVE) {
            if (v->hovered_row != SIZE_MAX) {
                v->hovered_row = SIZE_MAX;
                wui_tk_widget_invalidate_flags(widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
            }
            return false;
        }
        if (p->kind == WUI_TK_POINTER_PRESS &&
            (p->button == WUI_TK_POINTER_BUTTON_PRIMARY || p->button == WUI_TK_POINTER_BUTTON_SECONDARY)) {
            size_t ridx = problems_view_row_at(widget, v, event->pos);
            if (ridx == SIZE_MAX) {
                return false;
            }
            const problem_row_item *it = &v->items[ridx];
            const char *fpath = (it->path_off != UINT32_MAX && v->pool) ? v->pool + it->path_off : NULL;
            if (p->button == WUI_TK_POINTER_BUTTON_SECONDARY) {
                const char *msg = (it->msg_off != UINT32_MAX && v->pool) ? v->pool + it->msg_off : "";
                return open_diagnostic_menu(ide, widget, p->pos, msg, fpath, it->line, it->col);
            }
            v->pressed = true;
            v->pressed_row = ridx;
            v->started_dnd = (fpath && fpath[0]) && begin_file_dnd_candidate(
                ide, widget, fpath, basename_of(fpath), false, false, p->pos);
            wui_tk_widget_capture_pointer(widget);
            wui_tk_widget_invalidate_flags(widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
            return true;
        }
    }

    bool clicked = false;
    if (!finish_dnd_candidate_event(ide, widget, ev, &v->pressed, &v->started_dnd, &clicked)) {
        if (ev->kind == WUI_TK_EVENT_CAPTURE_LOST && v->pressed_row != SIZE_MAX) {
            v->pressed_row = SIZE_MAX;
            wui_tk_widget_invalidate_flags(widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
        }
        return false;
    }
    size_t ridx = v->pressed_row;
    v->pressed_row = SIZE_MAX;
    wui_tk_widget_invalidate_flags(widget, WUI_TK_WIDGET_INVALIDATE_PAINT);

    if (clicked && ridx < v->count && problems_view_row_at(widget, v, event->pos) == ridx) {
        const problem_row_item *it = &v->items[ridx];
        const char *fpath = (it->path_off != UINT32_MAX && v->pool) ? v->pool + it->path_off : NULL;
        if (fpath && fpath[0]) {
            open_problem(ide, fpath, it->line, it->col, it->utf16);
        }
    }
    return true;
}

static wui_tk_cursor problems_view_cursor(const wui_tk_widget *widget, wui_tk_vec2f pos)
{
    const problems_list_view *v = WUI_TK_CONTAINER_OF(widget, problems_list_view, widget);
    return problems_view_row_at(widget, v, pos) != SIZE_MAX
        ? WUI_TK_CURSOR_HAND : WUI_TK_CURSOR_AUTO;
}

static const char *problems_view_tooltip(const wui_tk_widget *widget, wui_tk_vec2f pos)
{
    problems_list_view *v = (problems_list_view *)WUI_TK_CONTAINER_OF(
        widget, problems_list_view, widget);
    size_t ridx = problems_view_row_at(widget, v, pos);
    if (ridx == SIZE_MAX) {
        return NULL;
    }
    const problem_row_item *it = &v->items[ridx];
    const char *dpath = (it->display_path_off != UINT32_MAX && v->pool)
        ? v->pool + it->display_path_off : "Untitled";
    const char *msg = (it->msg_off != UINT32_MAX && v->pool) ? v->pool + it->msg_off : "";
    snprintf(v->tooltip_buf, sizeof(v->tooltip_buf), "%s:%u:%u — %.320s",
             dpath, it->line, it->col, msg);
    return v->tooltip_buf;
}

static void problems_view_destroy(wui_tk_widget *widget)
{
    problems_list_view *v = WUI_TK_CONTAINER_OF(widget, problems_list_view, widget);
    free(v->items);
    free(v->pool);
    v->items = NULL;
    v->pool = NULL;
}

static const wui_tk_widget_ops WSAP_PROBLEMS_LIST_OPS = {
    .name = "wsap_problems_list_view",
    .measure = problems_view_measure,
    .content_size = problems_view_content_size,
    .event = problems_view_event,
    .paint = problems_view_paint,
    .cursor = problems_view_cursor,
    .tooltip = problems_view_tooltip,
    .destroy = problems_view_destroy,
};

typedef struct problem_list_builder {
    wsap_ide *ide;
    problems_list_view *rows;
    wui_tk_widget *cards;
    size_t limit, count;
} problem_list_builder;

static void add_problem_file(problem_list_builder *b, const char *path, const char *title,
                             const struct editor_text *text, const struct editor_diagnostics *live,
                             const struct wsap_problem_report *disk)
{
    size_t count = disk ? disk->count : editor_diagnostics_count(live);
    if (!count) return;
    const char *display = path ? wsap_project_relative_path(b->ide->project, path, path)
                               : title ? title : "Untitled";
    problems_list_view *v = b->rows;
    uint32_t full_off = v && path ? problems_pool_push(v, path) : UINT32_MAX;
    uint32_t display_off = v ? problems_pool_push(v, display) : UINT32_MAX;
    for (size_t i = 0; i < count && b->count < b->limit; ++i) {
        struct editor_diagnostic d = {0};
        uint32_t line = 0, col = 0;
        if (disk) {
            const wsap_lsp_diagnostic *item = &disk->items[i];
            line = item->range.start.line;
            col = item->range.start.character;
            d.severity = wsap_problem_severity(item->severity);
            d.message = item->message;
            d.source = item->source;
        } else {
            uint64_t byte_col = 0;
            if (!editor_diagnostics_get(live, i, &d)) continue;
            editor_text_locate(text, d.range.start, &line, &byte_col);
            if (byte_col >= UINT32_MAX) continue;
            col = (uint32_t)byte_col;
        }
        if (line == UINT32_MAX || col == UINT32_MAX) continue;
        b->count++;
        if (v) {
            v->items[v->count++] = (problem_row_item){
                .path_off = full_off, .display_path_off = display_off,
                .msg_off = problems_pool_push(v, d.message ? d.message : ""),
                .line = line + 1, .col = col + 1, .severity = (uint8_t)d.severity,
                .utf16 = disk != NULL,
            };
            continue;
        }
        char loc[320];
        snprintf(loc, sizeof(loc), "%s:%u:%u", display, line + 1, col + 1);
        wui_tk_widget *card = add_diagnostic_card(b->ide, b->cards, &d, loc, path ? path : display,
                                                   path, line + 1, col + 1, disk != NULL);
        struct editor_line li;
        if (!card || !text || !editor_text_line(text, line, &li)) continue;
        size_t take = li.length < 240u ? (size_t)li.length : 240u;
        char snippet[272], line_buf[241];
        editor_text_copy(text, li.start, take, line_buf);
        line_buf[take] = '\0';
        snprintf(snippet, sizeof(snippet), "%4u | %s", line + 1u, line_buf);
        wui_tk_label *cl = wui_tk_label_new(card, snippet);
        if (cl) wui_tk_widget_set_class(wui_tk_label_widget(cl), "ide-diag-code");
    }
}

static bool add_closed_problems(const struct wsap_problem_report *report, void *data)
{
    problem_list_builder *b = data;
    add_problem_file(b, report->path, NULL, NULL, NULL, report);
    return b->count < b->limit;
}

static size_t build_problem_list(wsap_ide *ide, problems_list_view *rows,
                                 wui_tk_widget *cards, size_t limit)
{
    problem_list_builder b = {.ide = ide, .rows = rows, .cards = cards, .limit = limit};
    for (wsap_pane_node *n = wsap_pane_first_leaf(ide->pane_root);
         n && b.count < limit; n = wsap_pane_next_leaf(n)) {
        for (size_t i = 0; i < n->pane->tab_count && b.count < limit; ++i) {
            const wsap_tab *t = n->pane->tabs[i];
            const wsap_editor_view *ev = t ? t->editor : NULL;
            if (!ev || !ev->doc) continue;
            add_problem_file(&b, editor_document_path(ev->doc), t->title, editor_document_text(ev->doc),
                             ev->diagnostics, NULL);
        }
    }
    if (b.count < limit) wsap_problems_visit(&ide->problems, add_closed_problems, &b);
    return b.count;
}

static void build_bottom_problems(wsap_ide *ide, wui_tk_widget *parent)
{
    size_t err_n = 0u, wrn_n = 0u, other_n = 0u;
    count_all_diagnostics(ide, &err_n, &wrn_n, &other_n);
    size_t total = err_n + wrn_n + other_n;
    if (total == 0u) {
        wui_tk_widget *list = wui_tk_column_new(parent);
        if (!list) {
            return;
        }
        wui_tk_widget_set_class(list, "ide-scroll-list");
        add_empty_state(list, "No problems reported");
        return;
    }

    if (total > SIZE_MAX / sizeof(problem_row_item)) {
        return;
    }
    problems_list_view *v = calloc(1u, sizeof(*v));
    if (!v) {
        return;
    }
    v->items = malloc(total * sizeof(*v->items));
    if (!v->items) {
        free(v);
        return;
    }
    v->ide = ide;
    v->hovered_row = SIZE_MAX;
    v->pressed_row = SIZE_MAX;
    build_problem_list(ide, v, NULL, total);

    wui_tk_widget_init(&v->widget, &WSAP_PROBLEMS_LIST_OPS, v);
    v->widget.impl.owns_storage = true;
    wui_tk_widget_set_class(&v->widget, "ide-scroll-list");
    if (!wui_tk_widget_add_child(parent, &v->widget)) {
        wui_tk_widget_destroy(&v->widget);
    }
}

static void debug_thread_cb(wui_tk_button *btn, void *ud)
{
    wsap_ide *ide = ud;
    if (!ide->dap) {
        return;
    }
    size_t idx = (size_t)(uintptr_t)wui_tk_button_widget(btn)->userdata;
    size_t count = 0u;
    const wsap_dap_thread *threads = wsap_dap_threads(ide->dap, &count);
    if (idx < count) {
        wsap_dap_request_stack(ide->dap, threads[idx].id);
    }
}

static void debug_frame_cb(wui_tk_button *btn, void *ud)
{
    wsap_ide *ide = ud;
    if (!ide->dap) {
        return;
    }
    size_t idx = (size_t)(uintptr_t)wui_tk_button_widget(btn)->userdata;
    size_t count = 0u;
    const wsap_dap_frame *frames = wsap_dap_frames(ide->dap, &count);
    if (idx < count) {
        wsap_dap_request_scopes(ide->dap, frames[idx].id);
    }
}

void wsap_panels_debug_reset_frame(wsap_ide *ide)
{
    panel_extra_state *ps = panel_extra_for(ide);
    if (!ps) return;
    ps->debug_parent_depth = 0;
    ps->debug_vars_sec_collapsed = false;
    ide->var_selected = 0;
}

static void debug_scope_cb(wui_tk_button *btn, void *ud)
{
    wsap_ide *ide = ud;
    if (!ide->dap) {
        return;
    }
    size_t idx = (size_t)(uintptr_t)wui_tk_button_widget(btn)->userdata;
    size_t count = 0u;
    const wsap_dap_scope *scopes = wsap_dap_scopes(ide->dap, &count);
    if (idx < count && scopes[idx].variables_ref > 0) {
        panel_extra_state *ps = panel_extra_for(ide);
        if (!ps) {
            return;
        }
        wsap_panels_debug_reset_frame(ide);
        wsap_dap_request_variables(ide->dap, scopes[idx].variables_ref);
    }
}

static bool debug_vars_sec_event_cb(wui_tk_widget *widget, const wui_tk_ui_event *ev, void *ud)
{
    (void)widget;
    wsap_ide *ide = ud;
    if (!ide || !ev || ev->kind != WUI_TK_EVENT_POINTER) {
        return false;
    }
    const wui_tk_pointer_event *p = &ev->data.pointer;
    if (p->kind == WUI_TK_POINTER_PRESS && p->button == WUI_TK_POINTER_BUTTON_PRIMARY) {
        panel_extra_state *ps = panel_extra_for(ide);
        if (!ps) {
            return false;
        }
        ps->debug_vars_sec_collapsed = !ps->debug_vars_sec_collapsed;
        wsap_panels_rebuild_for(ide, WSAP_PANEL_DEBUG);
        return true;
    }
    return false;
}

static void debug_vars_up_cb(wui_tk_button *btn, void *ud)
{
    (void)btn;
    wsap_ide *ide = ud;
    if (!ide || !ide->dap) {
        return;
    }
    panel_extra_state *ps = panel_extra_for(ide);
    if (!ps || ps->debug_parent_depth == 0u) {
        return;
    }
    int64_t parent_ref = ps->debug_parent_stack[--ps->debug_parent_depth];
    ide->var_selected = 0;
    if (parent_ref > 0) {
        wsap_dap_request_variables(ide->dap, parent_ref);
    }
    wsap_panels_rebuild_for(ide, WSAP_PANEL_DEBUG);
}

void wsap_panels_debug_collapse_selected(wsap_ide *ide)
{
    if (!ide) {
        return;
    }
    panel_extra_state *ps = panel_extra_for(ide);
    if (!ps) {
        return;
    }
    if (ps->debug_parent_depth) {
        debug_vars_up_cb(NULL, ide);
        return;
    }
    ps->debug_vars_sec_collapsed = !ps->debug_vars_sec_collapsed;
    wsap_panels_rebuild_for(ide, WSAP_PANEL_DEBUG);
}

void wsap_panels_debug_expand_selected(wsap_ide *ide)
{
    if (!ide || !ide->dap) return;
    panel_extra_state *ps = panel_extra_for(ide);
    if (!ps) return;
    size_t count;
    const wsap_dap_variable *vars = wsap_dap_variables(ide->dap, &count);
    int64_t parent = wsap_dap_variables_ref(ide->dap);
    if (ps->debug_vars_sec_collapsed) {
        ps->debug_vars_sec_collapsed = false;
    } else if (parent && ide->var_selected < count && vars[ide->var_selected].variables_ref > 0 &&
               ps->debug_parent_depth < sizeof(ps->debug_parent_stack) / sizeof(ps->debug_parent_stack[0]) &&
               wsap_dap_request_variables(ide->dap, vars[ide->var_selected].variables_ref)) {
        ps->debug_parent_stack[ps->debug_parent_depth++] = parent;
        ide->var_selected = 0;
    }
    wsap_panels_rebuild_for(ide, WSAP_PANEL_DEBUG);
}

static bool debug_var_row_event_cb(wui_tk_widget *widget, const wui_tk_ui_event *ev, void *ud)
{
    (void)widget;
    project_row_ctx *ctx = ud;
    if (!ctx || !ctx->ide || !ctx->ide->dap || !ev || ev->kind != WUI_TK_EVENT_POINTER) {
        return false;
    }
    const wui_tk_pointer_event *p = &ev->data.pointer;
    if (p->kind != WUI_TK_POINTER_PRESS || p->button != WUI_TK_POINTER_BUTTON_PRIMARY) {
        return false;
    }
    wsap_ide *ide = ctx->ide;
    size_t idx = ctx->idx;
    ide->var_selected = idx;
    wsap_panels_debug_expand_selected(ide);
    return true;
}

static void watch_add(wsap_ide *ide)
{
    if (!ide || !ide->dap || !ide->dock_watch_input) {
        return;
    }
    const char *expr = wui_tk_input_text(ide->dock_watch_input);
    if (expr && expr[0]) {
        wsap_dap_add_watch(ide->dap, expr);
        wui_tk_input_set_text(ide->dock_watch_input, "");
        wsap_panels_rebuild_for(ide, WSAP_PANEL_DEBUG);
    }
}

static void watch_add_btn_cb(wui_tk_button *btn, void *ud)
{
    (void)btn;
    watch_add((wsap_ide *)ud);
}

static void watch_submit_cb(wui_tk_input *in, void *ud)
{
    (void)in;
    watch_add((wsap_ide *)ud);
}

static void watch_remove_cb(wui_tk_button *btn, void *ud)
{
    wsap_ide *ide = ud;
    if (!ide->dap) {
        return;
    }
    size_t idx = (size_t)(uintptr_t)wui_tk_button_widget(btn)->userdata;
    wsap_dap_remove_watch(ide->dap, idx);
    wsap_panels_rebuild_for(ide, WSAP_PANEL_DEBUG);
}

static void console_eval(wsap_ide *ide)
{
    if (!ide || !ide->dap || !ide->dock_console_input) {
        return;
    }
    const char *expr = wui_tk_input_text(ide->dock_console_input);
    if (!expr || !expr[0]) {
        return;
    }
    if (!wsap_dap_evaluate(ide->dap, expr, wsap_dap_frame_id(ide->dap)))
        wsap_ide_show_toast(ide, "Pause the debugger to evaluate an expression", NULL);
    wui_tk_input_set_text(ide->dock_console_input, "");
    panel_extra_state *ps = panel_extra_for(ide);
    if (ps) {
        ps->console_follow_bottom[0] = true;
    }
    wsap_panels_rebuild_for(ide, WSAP_PANEL_CONSOLE);
}

static void console_eval_btn_cb(wui_tk_button *btn, void *ud)
{
    (void)btn;
    console_eval((wsap_ide *)ud);
}

static void console_eval_submit_cb(wui_tk_input *in, void *ud)
{
    (void)in;
    console_eval((wsap_ide *)ud);
}

/* Writes text with the exit code of the debugged program, if the adapter reported it. */
static int exit_message(const wsap_ide *ide, const char *text, char *out, size_t size)
{
    int code = wsap_dap_exit_code(ide->dap);
    return code == WSAP_DAP_EXIT_UNKNOWN ? snprintf(out, size, "%s", text) : snprintf(out, size, "%s with code %d", text, code);
}

static const char *dap_state_label(wsap_dap_state st)
{
    switch (st) {
    case WSAP_DAP_IDLE:     return "Idle";
    case WSAP_DAP_STARTING: return "Starting";
    case WSAP_DAP_RUNNING:  return "Running";
    case WSAP_DAP_STOPPED:  return "Stopped";
    case WSAP_DAP_EXITED:   return "Exited";
    default:                return "Unknown";
    }
}

enum { TESTS_PER_PAGE = 48 };

static void select_test(wsap_ide *ide, size_t index, bool jump)
{
    struct wsap_pytest *run = ide->tests;
    if (!run || index >= run->count) return;
    ide->test_selected = index;
    if (jump) wsap_ide_open_file(ide, wsap_pytest_path(run, index), run->items[index].line, 1);
    wsap_panels_rebuild_for(ide, WSAP_PANEL_TESTS);
}

static void select_test_cb(wui_tk_button *btn, void *ud)
{
    select_test(ud, (uintptr_t)wui_tk_button_widget(btn)->userdata, true);
}

static void test_page_cb(wui_tk_button *btn, void *ud)
{
    select_test(ud, (uintptr_t)wui_tk_button_widget(btn)->userdata, false);
}

static void run_test_cb(wui_tk_button *btn, void *ud)
{
    wsap_python_test_case(ud, (uintptr_t)wui_tk_button_widget(btn)->userdata, false);
}

static void debug_test_cb(wui_tk_button *btn, void *ud)
{
    wsap_python_test_case(ud, (uintptr_t)wui_tk_button_widget(btn)->userdata, true);
}

static void clear_test_filter(test_filter *filter)
{
    free(filter->rows);
    *filter = (test_filter){0};
}

/* Collection appends rows. Running an individual case preserves its ID and
 * parameter previews, so only edits to the query need to rescan earlier rows. */
static bool update_test_filter(test_filter *filter, const struct wsap_pytest *run, const char *query,
                               bool *changed)
{
    if (changed) *changed = true;
    if (!run || !run->count || !query || !*query) {
        clear_test_filter(filter);
        return true;
    }
    bool same = filter->rows != NULL;
    if (run->count > filter->capacity) {
        size_t capacity = run->capacity > run->count ? run->capacity : run->count;
        if (capacity > SIZE_MAX / sizeof(*filter->rows)) return false;
        size_t *rows = realloc(filter->rows, capacity * sizeof(*rows));
        if (!rows) return false;
        filter->rows = rows;
        filter->capacity = capacity;
    }
    size_t n = filter->scanned ? filter->count : 0;
    for (size_t i = filter->scanned; i < run->count; ++i) {
        if (!wsap_pytest_matches(&run->items[i], query)) continue;
        if (n >= filter->count || filter->rows[n] != i) same = false;
        filter->rows[n++] = i;
    }
    if (changed) *changed = !same || n != filter->count;
    filter->count = n;
    filter->scanned = run->count;
    return true;
}

static void filter_tests(wui_tk_input *in, void *ud)
{
    wsap_ide *ide = ud;
    if (in != ide->dock_test_input) return;
    panel_extra_state *ps = panel_extra_for(ide);
    ps->tests.scanned = 0;
    bool changed;
    if (update_test_filter(&ps->tests, ide->tests, wui_tk_input_text(in), &changed) && !changed) return;
    ide->test_selected = SIZE_MAX;
    ps->last_revealed_test = SIZE_MAX;
    wsap_panels_rebuild_for(ide, WSAP_PANEL_TESTS);
}

static bool test_filter_key(wui_tk_widget *widget, const wui_tk_ui_event *event, void *ud)
{
    wsap_ide *ide = ud;
    if (event->kind != WUI_TK_EVENT_KEY || !event->data.key.pressed || !ide->tests ||
        widget != wui_tk_input_widget(ide->dock_test_input)) return false;
    const wui_tk_key_event *key = &event->data.key;
    const char *query = wui_tk_input_text(ide->dock_test_input);
    size_t index = ide->test_selected;
    if (key->key == WUI_TK_UI_KEY_ENTER || key->key == WUI_TK_UI_KEY_KP_ENTER) {
        if (!key->mods) select_test(ide, index, true);
        else if (key->mods == WUI_TK_UI_MOD_SHIFT) wsap_python_test_case(ide, index, true);
        else return false;
        return true;
    }
    if (key->mods) return false;
    if (key->key == WUI_TK_UI_KEY_ESCAPE && *query) {
        wui_tk_input_set_text(ide->dock_test_input, "");
        filter_tests(ide->dock_test_input, ide);
        return true;
    }
    bool down = key->key == WUI_TK_UI_KEY_DOWN;
    if (!down && key->key != WUI_TK_UI_KEY_UP) return false;
    const test_filter *filter = &panel_extra_for(ide)->tests;
    size_t pos = filter->rows ? filter->position : index;
    size_t count = filter->rows ? filter->count : ide->tests->count;
    if (index != SIZE_MAX && pos < count && (down ? pos + 1 < count : pos > 0)) {
        pos = down ? pos + 1 : pos - 1;
        select_test(ide, filter->rows ? filter->rows[pos] : pos, false);
    }
    return true;
}

static void copy_test_cb(wui_tk_button *btn, void *ud)
{
    wsap_ide *ide = ud;
    size_t index = (uintptr_t)wui_tk_button_widget(btn)->userdata;
    if (ide->tests && index < ide->tests->count)
        wsap_dispatch_copy_text(ide, ide->tests->items[index].message);
}

static void next_failure_cb(wui_tk_button *btn, void *ud)
{
    (void)btn;
    wsap_ide *ide = ud;
    const struct wsap_pytest *run = ide->tests;
    if (!run || !run->failed) return;
    size_t index = ide->test_selected < run->count ? ide->test_selected + 1 : 0;
    for (size_t i = 0; i < run->count; ++i, ++index) {
        if (index == run->count) index = 0;
        if (run->items[index].status == WSAP_TEST_FAILED &&
            wsap_pytest_matches(&run->items[index], wui_tk_input_text(ide->dock_test_input))) {
            select_test(ide, index, true);
            return;
        }
    }
}

static void test_message(wui_tk_widget *parent, const char *message)
{
    wui_tk_label *text = wui_tk_label_new(parent, message);
    wui_tk_widget_set_class(wui_tk_label_widget(text), "ide-test-message");
    wui_tk_label_set_wrap(text, WUI_TK_LABEL_WRAP_WORD);
}

static void test_parameters(wui_tk_widget *target, wui_tk_label *caption, const char *params)
{
    wui_tk_widget_set_accessible_description(target, params);
    char *preview = strdup(params);
    if (!preview) return;
    for (char *c = preview; *c; ++c)
        if (*c == '\n') *c = ' ';
    wui_tk_widget *name = wui_tk_label_widget(caption);
    wui_tk_widget_set_class(name, "ide-test-name with-params");
    wui_tk_label *label = wui_tk_label_new(name->parent, preview);
    wui_tk_widget_set_class(wui_tk_label_widget(label), "ide-test-params");
    wui_tk_label_set_wrap(label, WUI_TK_LABEL_ELLIPSIS);
    free(preview);
}

static void build_test_rows(wsap_ide *ide, wui_tk_widget *list, size_t selected,
                            const size_t *matches, size_t count)
{
    const struct wsap_pytest *run = ide->tests;
    size_t start = selected / TESTS_PER_PAGE * TESTS_PER_PAGE;
    size_t end = start + TESTS_PER_PAGE;
    if (end > count) end = count;
    if (count > TESTS_PER_PAGE) {
        wui_tk_widget *pages = wui_tk_row_new(list);
        wui_tk_widget_set_class(pages, "ide-dock-header tool-strip");
        if (start) {
            size_t prev = start - TESTS_PER_PAGE;
            add_svg_btn(ide, pages, "Previous", WSAP_ICON_ARROW_LEFT, NULL,
                        "Previous Test Page", test_page_cb, ide, matches ? matches[prev] : prev);
        }
        char label[96];
        snprintf(label, sizeof(label), "%zu–%zu of %zu", start + 1, end, count);
        add_section_title(pages, label);
        if (end < count)
            add_svg_btn(ide, pages, "Next", WSAP_ICON_ARROW_RIGHT, NULL,
                        "Next Test Page", test_page_cb, ide, matches ? matches[end] : end);
    }

    const char *group = NULL;
    size_t length = 0;
    for (size_t pos = start; pos < end; ++pos) {
        size_t i = matches ? matches[pos] : pos;
        const struct wsap_test_result *row = &run->items[i];
        const char *sep = strstr(row->id, "::");
        const char *name = sep ? sep + 2 : row->id;
        const char *method = strstr(name, "::");
        const char *args = strchr(name, '[');
        if (method && (!args || method < args)) {
            sep = method;
            name = method + 2;
        }
        size_t n = sep ? (size_t)(sep - row->id) : 0;
        if (n && (!group || n != length || memcmp(row->id, group, n))) {
            char *title = strndup(row->id, n);
            if (title) add_section_title(list, title);
            free(title);
            group = row->id;
            length = n;
        }
        wui_tk_widget *line = wui_tk_row_new(list);
        wui_tk_widget_set_class(line, "ide-test-row");
        wui_tk_widget *slot = wui_tk_stack_new(line);
        wui_tk_widget_set_class(slot, "ide-test-result");
        bool failed = row->status == WSAP_TEST_FAILED;
        bool passed = row->status == WSAP_TEST_PASSED;
        wsap_icon_id icon = failed ? WSAP_ICON_PROBLEMS : passed ? WSAP_ICON_PASS_FILLED :
                            row->status == WSAP_TEST_SKIPPED ? WSAP_ICON_SKIP : WSAP_ICON_BEAKER;
        wui_tk_color color = failed ? ide->theme->error : passed ? ide->theme->git_added : ide->theme->fg_muted;
        wui_tk_label *caption;
        wui_tk_button *button = wsap_icon_label_button(ide->icon_cache, slot, icon, color,
                                                       row->id, name, &caption);
        wui_tk_widget *target = wui_tk_button_widget(button);
        wui_tk_widget_set_class(target, pos == selected ? "ide-row active" : "ide-row");
        if (row->params) test_parameters(target, caption, row->params);
        else wui_tk_widget_set_class(wui_tk_label_widget(caption), "ide-test-name");
        target->userdata = (void *)(uintptr_t)i;
        wui_tk_button_on_click(button, select_test_cb, ide);
        if (pos == selected && i != panel_extra_for(ide)->last_revealed_test)
            panel_extra_for(ide)->test_reveal = line;
        if (!run->io && !row->collection) {
            add_svg_btn(ide, line, "Run", WSAP_ICON_PLAY, NULL, "Run Test Case", run_test_cb, ide, i);
            add_svg_btn(ide, line, "Debug", WSAP_ICON_DEBUG, NULL, "Debug Test Case", debug_test_cb, ide, i);
        }
    }
}

static void test_count(wui_tk_widget *bar, size_t count, const char *state, const char *cls)
{
    char text[48];
    snprintf(text, sizeof(text), "%zu %s", count, state);
    wui_tk_label *label = wui_tk_label_new(bar, text);
    wui_tk_widget_set_class(wui_tk_label_widget(label), count && cls ? cls : "ide-test-count");
}

static void build_bottom_tests(wsap_ide *ide, wui_tk_widget *parent)
{
    const struct wsap_pytest *run = ide->tests;
    panel_extra_state *ps = panel_extra_for(ide);
    ps->test_reveal = NULL;
    if (!run || ide->tests_reset_filter) {
        clear_test_filter(&ps->tests);
        ps->last_revealed_test = SIZE_MAX;
    }
    wui_tk_widget *bar = wui_tk_row_new(parent);
    wui_tk_widget_set_class(bar, "ide-dock-header tool-strip ide-test-bar");
    if (run && run->io) {
        add_svg_btn(ide, bar, "Stop", WSAP_ICON_STOP, NULL, "Stop Tests",
                    dispatch_btn_cb, ide, WSAP_ACT_PYTHON_STOP_TESTS);
    } else {
        add_svg_btn(ide, bar, "Discover", WSAP_ICON_REFRESH, NULL, "Discover Tests",
                    dispatch_btn_cb, ide, WSAP_ACT_PYTHON_DISCOVER_TESTS);
    }
    if (run) {
        wui_tk_input *in = mount_dock_input(ide, bar, FIELD_TESTS, "Filter tests or name=value");
        ide->dock_test_input = in;
        if (ide->tests_reset_filter) {
            wui_tk_input_set_text(in, "");
            ide->tests_reset_filter = false;
        }
        wui_tk_widget_set_tooltip(wui_tk_input_widget(in),
            "Filter by name or parameter (size=2). Enter opens the source. "
#ifdef __APPLE__
            "Cmd+Enter runs. "
#else
            "Ctrl+Enter runs. "
#endif
            "Shift+Enter debugs.");
        wui_tk_input_on_change(in, filter_tests, ide);
        wui_tk_widget_set_key_capture(wui_tk_input_widget(in), test_filter_key, ide);
    }
    size_t active = wsap_pytest_active_case(run);
    if (run && run->io) {
        add_section_title(bar, active != SIZE_MAX ? "Running case" :
                         run->discovery || !run->total ? "Collecting" : "Running");
    } else {
        add_svg_btn(ide, bar, "Run File", WSAP_ICON_BEAKER, NULL, "Run Tests in File",
                    dispatch_btn_cb, ide, WSAP_ACT_PYTHON_RUN_TESTS_IN_FILE);
        add_btn(bar, "Run at Cursor", "ide-btn-compact", dispatch_btn_cb, ide, WSAP_ACT_PYTHON_RUN_TEST_AT_CURSOR);
        add_svg_btn(ide, bar, "Debug", WSAP_ICON_DEBUG, NULL, "Debug Test at Cursor",
                    dispatch_btn_cb, ide, WSAP_ACT_PYTHON_DEBUG_TEST_AT_CURSOR);
        if (run && run->failed)
            add_btn(bar, "Rerun Failed", "ide-btn-compact", dispatch_btn_cb, ide, WSAP_ACT_PYTHON_RERUN_FAILED_TESTS);
    }
    if (!run) {
        add_empty_state(parent, "Open a Python test file or choose Discover Tests to collect cases in a trusted project.");
        add_btn(parent, "Discover Tests", "ide-btn-compact", dispatch_btn_cb, ide, WSAP_ACT_PYTHON_DISCOVER_TESTS);
        return;
    }
    char summary[128];
    const char *query = wui_tk_input_text(ide->dock_test_input);
    if (run->io && run->total && active == SIZE_MAX) {
        snprintf(summary, sizeof(summary), "%zu of %zu", run->count, run->total);
        add_section_title(bar, summary);
    } else if (run->discovery && (!query || !*query)) {
        test_count(bar, run->total, run->total == 1 ? "test" : "tests", NULL);
    }
    if (run->passed) test_count(bar, run->passed, "passed", "ide-test-count passed");
    if (run->failed) test_count(bar, run->failed, "failed", "ide-test-count failed");
    if (run->skipped) test_count(bar, run->skipped, "skipped", NULL);
    if (run->failed)
        add_svg_btn(ide, bar, "Next", WSAP_ICON_ARROW_DOWN, NULL, "Next Failure",
                    next_failure_cb, ide, 0);
    if (!run->count) {
        add_empty_state(parent, *run->message ? run->message :
                                run->io ? "Collecting tests…" : "No tests collected");
        return;
    }
    if (*run->message) test_message(parent, run->message);

    size_t selected = ide->test_selected < run->count ? ide->test_selected : 0;
    const size_t *matches = NULL;
    size_t count = run->count;
    if (query && *query) {
        test_filter *filter = &ps->tests;
        if (filter->scanned != count && !update_test_filter(filter, run, query, NULL)) {
            ide->test_selected = SIZE_MAX;
            add_empty_state(parent, "Could not allocate the test filter");
            return;
        }
        matches = filter->rows;
        count = filter->count;
        selected = 0;
        if (ide->test_selected != SIZE_MAX)
            while (selected < count && matches[selected] < ide->test_selected) ++selected;
        if (selected == count || matches[selected] != ide->test_selected) selected = 0;
        filter->position = selected;
        ide->test_selected = count ? matches[selected] : SIZE_MAX;
        test_count(bar, count, count == 1 ? "match" : "matches", NULL);
        if (!count) {
            add_empty_state(parent, "No tests match the filter");
            return;
        }
    } else if (!run->io) {
        ide->test_selected = selected;
    }
    int dock = wsap_ide_dock_of_panel(ide, WSAP_PANEL_TESTS);
    bool split = dock == WSAP_DOCK_BOTTOM || dock == WSAP_DOCK_TOP;
    wui_tk_widget *body = split ? wui_tk_row_new(parent) : parent;
    if (split) wui_tk_widget_set_class(body, "ide-debug-columns");
    wui_tk_widget *list = wui_tk_column_new(body);
    wui_tk_widget_set_class(list, "ide-scroll-list");
    build_test_rows(ide, list, selected, matches, count);
    if (matches) selected = matches[selected];

    wui_tk_widget *detail = wui_tk_column_new(body);
    wui_tk_widget_set_class(detail, "ide-scroll-list debug-column");
    wui_tk_widget *info = wui_tk_row_new(detail);
    wui_tk_widget_set_class(info, "ide-dock-header tool-strip");
    const struct wsap_test_result *item = &run->items[selected];
    char location[PATH_MAX + 32];
    snprintf(location, sizeof(location), "%s:%u", basename_of(wsap_pytest_path(run, selected)), item->line);
    add_btn(info, location, "ide-btn-compact", select_test_cb, ide, selected);
    if (active == selected) add_section_title(info, "Running");
    else if (item->status == WSAP_TEST_DISCOVERED) add_section_title(info, "Collected");
    else {
        const char *status = item->status == WSAP_TEST_FAILED ? "Failed" :
                             item->status == WSAP_TEST_PASSED ? "Passed" : "Skipped";
        snprintf(summary, sizeof(summary), "%s   %.2f ms", item->collection ? "Collection failed" : status, item->ms);
        add_section_title(info, summary);
    }
    if (item->message)
        add_svg_btn(ide, info, "Copy", WSAP_ICON_COPY, NULL, "Copy Test Output",
                    copy_test_cb, ide, selected);
    if (item->params) test_message(detail, item->params);
    test_message(detail, item->message ? item->message : item->id);
}

static void build_bottom_debug(wsap_ide *ide, wui_tk_widget *parent)
{
    wui_tk_widget *bar = wui_tk_row_new(parent);
    wui_tk_widget_set_class(bar, "ide-dock-header tool-strip");
    add_svg_btn(ide, bar, "Start", WSAP_ICON_PLAY, "ide-icon-btn", "Start Debugging",
                dispatch_btn_cb, ide, (uintptr_t)WSAP_ACT_DEBUGGER_START);
    add_svg_btn(ide, bar, "Continue", WSAP_ICON_CONTINUE, "ide-icon-btn", "Continue",
                dispatch_btn_cb, ide, (uintptr_t)WSAP_ACT_DEBUGGER_CONTINUE);
    add_svg_btn(ide, bar, "Pause", WSAP_ICON_PAUSE, "ide-icon-btn", "Pause",
                dispatch_btn_cb, ide, (uintptr_t)WSAP_ACT_DEBUGGER_PAUSE);
    add_svg_btn(ide, bar, "Step Over", WSAP_ICON_STEP_OVER, "ide-icon-btn", "Step Over",
                dispatch_btn_cb, ide, (uintptr_t)WSAP_ACT_DEBUGGER_STEP_OVER);
    add_svg_btn(ide, bar, "Step Into", WSAP_ICON_STEP_INTO, "ide-icon-btn", "Step Into",
                dispatch_btn_cb, ide, (uintptr_t)WSAP_ACT_DEBUGGER_STEP_INTO);
    add_svg_btn(ide, bar, "Step Out", WSAP_ICON_STEP_OUT, "ide-icon-btn", "Step Out",
                dispatch_btn_cb, ide, (uintptr_t)WSAP_ACT_DEBUGGER_STEP_OUT);
    add_svg_btn(ide, bar, "Stop", WSAP_ICON_STOP, "ide-icon-btn", "Stop",
                dispatch_btn_cb, ide, (uintptr_t)WSAP_ACT_DEBUGGER_STOP);
    add_svg_btn(ide, bar, "Rerun", WSAP_ICON_RESTART, "ide-icon-btn", "Rerun",
                dispatch_btn_cb, ide, (uintptr_t)WSAP_ACT_DEBUGGER_RERUN);

    if (!ide->dap) {
        add_empty_state(parent, "Debugger unavailable");
        return;
    }
    char status[128];
    wsap_dap_state st = wsap_dap_get_state(ide->dap);
    const char *reason = wsap_dap_stop_reason(ide->dap);
    if (wsap_debug_downloading(ide)) {
        snprintf(status, sizeof(status), "Downloading the JavaScript debugger...");
    } else if (st == WSAP_DAP_EXITED) {
        exit_message(ide, "Exited", status, sizeof(status));
    } else {
        snprintf(status, sizeof(status), "%s%s%.64s", dap_state_label(st), *reason ? "  ·  " : "", reason);
    }
    add_section_title(bar, status);

    int dock = wsap_ide_dock_of_panel(ide, WSAP_PANEL_DEBUG);
    bool split = st == WSAP_DAP_STOPPED && (dock == WSAP_DOCK_BOTTOM || dock == WSAP_DOCK_TOP);
    wui_tk_widget *body = split ? wui_tk_row_new(parent) : parent;
    if (split) wui_tk_widget_set_class(body, "ide-debug-columns");
    wui_tk_widget *list = wui_tk_column_new(body);
    wui_tk_widget_set_class(list, "ide-scroll-list");
    if (st == WSAP_DAP_EXITED && wsap_dap_exit_code(ide->dap) && wsap_dap_exit_code(ide->dap) != WSAP_DAP_EXIT_UNKNOWN) {
        size_t count = wsap_dap_console_count(ide->dap);
        if (count) add_empty_state(list, wsap_dap_console_get(ide->dap, count - 1));
    }

    size_t n = 0u;
    const wsap_dap_thread *threads = wsap_dap_threads(ide->dap, &n);
    if (n > 0u) {
        add_section_title(list, "Threads");
        size_t show = n < WSAP_MAX_DEBUG_ROWS ? n : WSAP_MAX_DEBUG_ROWS;
        for (size_t i = 0u; i < show; i++) {
            char text[160];
            snprintf(text, sizeof(text), "#%lld  %.120s",
                     (long long)threads[i].id, threads[i].name ? threads[i].name : "thread");
            add_btn(list, text, "ide-row", debug_thread_cb, ide, (uintptr_t)i);
        }
        if (n > show) {
            char mbuf[64];
            snprintf(mbuf, sizeof(mbuf), "... %zu more threads", n - show);
            wui_tk_label *ml = wui_tk_label_new(list, mbuf);
            if (ml) wui_tk_widget_set_class(wui_tk_label_widget(ml), "ide-row ide-row-muted");
        }
    }

    const wsap_dap_frame *frames = wsap_dap_frames(ide->dap, &n);
    if (n > 0u) {
        add_section_title(list, "Stack Frames");
        size_t show = n < WSAP_MAX_DEBUG_ROWS ? n : WSAP_MAX_DEBUG_ROWS;
        for (size_t i = 0u; i < show; i++) {
            char text[240];
            snprintf(text, sizeof(text), "%.100s  %.80s:%u",
                     frames[i].name ? frames[i].name : "frame",
                     basename_of(frames[i].source_path), frames[i].line);
            add_btn(list, text, frames[i].id == wsap_dap_frame_id(ide->dap) ? "ide-row active" : "ide-row",
                    debug_frame_cb, ide, (uintptr_t)i);
        }
        if (n > show) {
            char mbuf[64];
            snprintf(mbuf, sizeof(mbuf), "... %zu more frames", n - show);
            wui_tk_label *ml = wui_tk_label_new(list, mbuf);
            if (ml) wui_tk_widget_set_class(wui_tk_label_widget(ml), "ide-row ide-row-muted");
        }
    }

    const wsap_dap_scope *scopes = wsap_dap_scopes(ide->dap, &n);
    if (n > 0u) {
        add_section_title(list, "Scopes");
        for (size_t i = 0u; i < n; i++) {
            add_btn(list, scopes[i].name ? scopes[i].name : "Scope",
                    "ide-row", debug_scope_cb, ide, (uintptr_t)i);
        }
    }

    if (split) {
        list = wui_tk_column_new(body);
        wui_tk_widget_set_class(list, "ide-scroll-list debug-column");
    }
    const wsap_dap_variable *vars = wsap_dap_variables(ide->dap, &n);
    if (n > 0u) {
        panel_extra_state *ps = panel_extra_for(ide);
        bool vars_collapsed = ps && ps->debug_vars_sec_collapsed;
        bool has_parent = ps && ps->debug_parent_depth > 0u;
        wui_tk_color chev_col = ide->theme ? ide->theme->fg_muted : wui_tk_rgb(130, 136, 148);
        wui_tk_widget *vhdr = wui_tk_row_new(list);
        if (vhdr) {
            wui_tk_widget_set_class(vhdr, "ide-tree-row");
            wui_tk_widget_set_event_handler(vhdr, debug_vars_sec_event_cb, ide);
            wsap_icon_add_widget(ide->icon_cache, vhdr,
                                 vars_collapsed
                                     ? WSAP_ICON_CHEVRON_RIGHT_SMALL : WSAP_ICON_CHEVRON_DOWN_SMALL,
                                 chev_col, 12u, "ide-tree-chev");
            wui_tk_label *vl = wui_tk_label_new(vhdr, "Variables");
            if (vl) {
                wui_tk_widget_set_class(wui_tk_label_widget(vl), "ide-tree-dir");
            }
            if (has_parent) {
                add_svg_btn(ide, vhdr, "Up", WSAP_ICON_ARROW_UP, "ide-icon-btn",
                            "Up One Level", debug_vars_up_cb, ide, 0u);
            }
        }
        if (!vars_collapsed) {
            size_t shown = 0u;
            size_t hidden = 0u;
            for (size_t i = 0u; i < n; i++) {
                if (shown >= WSAP_MAX_DEBUG_ROWS && i != ide->var_selected) {
                    hidden++;
                    continue;
                }
                shown++;
                wui_tk_widget *vrow = wui_tk_row_new(list);
                if (!vrow) {
                    continue;
                }
                wui_tk_widget_set_class(vrow, i == ide->var_selected
                                            ? "ide-tree-row active" : "ide-tree-row");
                project_row_ctx *vctx = calloc(1u, sizeof(*vctx));
                if (vctx) {
                    vctx->ide = ide;
                    vctx->idx = i;
                    wui_tk_widget_set_event_handler(vrow, debug_var_row_event_cb, vctx);
                    wui_tk_widget_set_destroy_observer(vrow, free_ud_cb, vctx);
                }
                if (vars[i].variables_ref > 0) {
                    wsap_icon_add_widget(ide->icon_cache, vrow, WSAP_ICON_CHEVRON_RIGHT_SMALL,
                                         chev_col, 12u, "ide-tree-chev");
                } else {
                    wui_tk_widget *sp = wui_tk_row_new(vrow);
                    if (sp) wui_tk_widget_set_class(sp, "ide-tree-chev");
                }
                char text[320];
                snprintf(text, sizeof(text), "%.64s = %.180s%s%.40s%s",
                         vars[i].name ? vars[i].name : "?",
                         vars[i].value ? vars[i].value : "",
                         (vars[i].type && vars[i].type[0]) ? " (" : "",
                         vars[i].type ? vars[i].type : "",
                         (vars[i].type && vars[i].type[0]) ? ")" : "");
                wui_tk_label *vl = wui_tk_label_new(vrow, text);
                if (vl) {
                    wui_tk_widget_set_class(wui_tk_label_widget(vl), "ide-tree-label");
                }
            }
            if (hidden > 0u) {
                char mbuf[64];
                snprintf(mbuf, sizeof(mbuf), "... %zu more variables", hidden);
                wui_tk_label *ml = wui_tk_label_new(list, mbuf);
                if (ml) wui_tk_widget_set_class(wui_tk_label_widget(ml), "ide-row ide-row-muted");
            }
        }
    }

    if (split) {
        list = wui_tk_column_new(body);
        wui_tk_widget_set_class(list, "ide-scroll-list debug-column");
    }
    add_section_title(list, "Watches");
    wui_tk_widget *wrow = wui_tk_row_new(list);
    wui_tk_widget_set_class(wrow, "ide-search-bar");
    wui_tk_input *win = mount_dock_input(ide, wrow, FIELD_WATCH, "Add watch expression...");
    wui_tk_input_on_submit(win, watch_submit_cb, ide);
    ide->dock_watch_input = win;
    add_svg_btn(ide, wrow, "Add Watch", WSAP_ICON_PLUS, "ide-icon-btn",
                "Add Watch", watch_add_btn_cb, ide, 0u);

    size_t wc = wsap_dap_watch_count(ide->dap);
    for (size_t i = 0u; i < wc; i++) {
        wui_tk_widget *row = wui_tk_row_new(list);
        wui_tk_widget_set_class(row, "ide-row");
        const char *expr = wsap_dap_watch_get(ide->dap, i);
        const char *result = wsap_dap_watch_result(ide->dap, i);
        char text[320];
        snprintf(text, sizeof(text), "%.124s%s%.180s", expr ? expr : "",
                 result ? " = " : "", result ? result : "");
        wui_tk_label *label = wui_tk_label_new(row, text);
        if (label) wui_tk_widget_set_class(wui_tk_label_widget(label), "ide-tree-label");
        add_svg_btn(ide, row, "Remove Watch", WSAP_ICON_TRASH, "ide-icon-btn",
                    "Remove Watch", watch_remove_cb, ide, (uintptr_t)i);
    }
}

/* The debugger and Python console paint only visible rows. */

typedef struct console_log_view {
    wui_tk_widget widget;
    wsap_ide *ide;
    float scroll_remainder;
    size_t hovered_row;
    size_t last_count;
    const char *last_tail;
    bool python, last_exited;
    uint64_t generation;
    bool pending_scroll_bottom;
    char tooltip_buf[512];
} console_log_view;

static float console_row_height(const wsap_ide *ide)
{
    float fs = panel_ui_font_size(ide);
    float h = ceilf(fs * 1.45f) + 4.0f;
    return h < 20.0f ? 20.0f : h;
}

static const char *console_line(const console_log_view *view, size_t index, wui_tk_color *color)
{
    if (!view->python) return wsap_dap_console_get(view->ide->dap, index);
    const struct wsap_console_line *line = wsap_python_console_line(
        wsap_python_current_console(view->ide), index);
    if (!line) return NULL;
    const wsap_theme *theme = panel_theme(view->ide);
    if (color && theme) {
        if (line->kind == WSAP_CONSOLE_COMMAND) *color = theme->accent;
        if (line->kind == WSAP_CONSOLE_ERROR) *color = theme->error;
    }
    return line->text;
}

static size_t console_total_rows(const console_log_view *view, size_t *out_count,
                                 const char **out_tail, bool *out_exited)
{
    const wsap_ide *ide = view->ide;
    const struct wsap_python_console *console = view->python ? wsap_python_current_console(ide) : NULL;
    size_t count = view->python ? (console ? console->count : 0) : wsap_dap_console_count(ide->dap);
    bool exited = !view->python && wsap_dap_get_state(ide->dap) == WSAP_DAP_EXITED;
    if (out_count) *out_count = count;
    if (out_tail) *out_tail = count ? console_line(view, count - 1, NULL) : NULL;
    if (out_exited) *out_exited = exited;
    return count + (exited ? 1u : 0u);
}

static void console_log_prepare(wui_tk_widget *widget)
{
    console_log_view *v = WUI_TK_CONTAINER_OF(widget, console_log_view, widget);
    if (!v || !v->ide) {
        return;
    }
    size_t count = 0u;
    const char *tail = NULL;
    bool exited = false;
    (void)console_total_rows(v, &count, &tail, &exited);

    bool changed = (count != v->last_count || tail != v->last_tail || exited != v->last_exited);
    const struct wsap_python_console *console = v->python ? wsap_python_current_console(v->ide) : NULL;
    if (console && console->generation != v->generation) {
        changed = true;
        v->generation = console->generation;
    }
    if (changed) {
        v->last_count = count;
        v->last_tail = tail;
        v->last_exited = exited;
        wui_tk_widget_invalidate_flags(
            widget, WUI_TK_WIDGET_INVALIDATE_LAYOUT | WUI_TK_WIDGET_INVALIDATE_PAINT);
    }
    panel_extra_state *ps = panel_extra_for(v->ide);
    if (ps && ps->console_follow_bottom[v->python] && (changed || v->pending_scroll_bottom)) {
        v->pending_scroll_bottom = false;
        (void)wui_tk_widget_set_scroll_offset(widget, (wui_tk_vec2i){ 0, INT32_MAX });
    }
}

static wui_tk_vec2f console_log_measure(const wui_tk_widget *widget, wui_tk_constraintsf c)
{
    (void)widget;
    (void)c;
    return (wui_tk_vec2f){ 0.0f, 0.0f };
}

static wui_tk_vec2f console_log_content_size(const wui_tk_widget *widget)
{
    const console_log_view *v = WUI_TK_CONTAINER_OF(widget, console_log_view, widget);
    size_t total = console_total_rows(v, NULL, NULL, NULL);
    if (total == 0u) {
        return (wui_tk_vec2f){ 0.0f, 0.0f };
    }
    wui_tk_insets2f pad = wui_tk_custom_padding(widget);
    float rh = console_row_height(v->ide);
    return (wui_tk_vec2f){ 0.0f, pad.top + pad.bottom + (float)total * rh };
}

static void console_log_paint(const wui_tk_widget *widget, wui_tk_canvas *canvas)
{
    const console_log_view *v = WUI_TK_CONTAINER_OF(widget, console_log_view, widget);
    if (!canvas || !v || !v->ide) {
        return;
    }
    wui_tk_rect2f bounds = canvas->bounds;
    if (bounds.width <= 0.0f || bounds.height <= 0.0f) {
        return;
    }
    if (!wui_tk_canvas_push_clip(canvas, bounds)) {
        return;
    }

    const wsap_ide *ide = v->ide;
    const wsap_theme *th = panel_theme(ide);
    float fs = panel_ui_font_size(ide);
    float rh = console_row_height(ide);
    wui_tk_color fg_col = th ? th->fg : wui_tk_rgb(220, 224, 232);
    wui_tk_color muted_col = th ? th->fg_muted : wui_tk_rgb(140, 148, 160);

    size_t count = 0u;
    bool exited = false;
    size_t total = console_total_rows(v, &count, NULL, &exited);
    if (total == 0u) {
        panel_draw_centered_empty(canvas, widget, bounds, fs,
                                  v->python ? "Type a command or press Alt+Shift+E in a Python file"
                                            : "No console output yet", muted_col);
        (void)wui_tk_canvas_pop_clip(canvas);
        return;
    }

    wui_tk_insets2f pad = wui_tk_custom_padding(widget);
    wui_tk_vec2f scroll = wui_tk_custom_scroll_offset(widget);
    float text_h = ceilf(fs * 1.3f);
    float text_off_y = (rh - text_h) * 0.5f;
    float text_x = 12.0f;
    float text_w = fmaxf(0.0f, bounds.width - 24.0f);

    float vis_top = scroll.y - pad.top;
    size_t first = vis_top > 0.0f ? (size_t)floorf(vis_top / rh) : 0u;
    float vis_bot = scroll.y + bounds.height - pad.top;
    size_t last = vis_bot > 0.0f ? (size_t)ceilf(vis_bot / rh) : 0u;
    if (last > total) {
        last = total;
    }

    for (size_t i = first; i < last; i++) {
        float y = pad.top + (float)i * rh - scroll.y;
        if (i == v->hovered_row && th) {
            (void)wui_tk_canvas_rect(canvas, (wui_tk_rect2f){ 0.0f, y, bounds.width, rh },
                                     th->hover);
        }
        if (text_w <= 0.0f) {
            continue;
        }
        if (i < count) {
            wui_tk_color color = fg_col;
            const char *line = console_line(v, i, &color);
            if (!line || !line[0]) {
                continue;
            }
            char clean[512];
            size_t clen = sanitize_single_line(line, clean, sizeof(clean));
            if (clen > 0u) {
                panel_draw_text(canvas,
                                (wui_tk_rect2f){ text_x, y + text_off_y, text_w, text_h },
                                clean, clen, WUI_TK_FONT_MONO, 400u, fs, color);
            }
        } else if (exited) {
            char exit_msg[96];
            int en = exit_message(ide, "Process exited", exit_msg, sizeof(exit_msg));
            if (en > 0) {
                panel_draw_text(canvas,
                                (wui_tk_rect2f){ text_x, y + text_off_y, text_w, text_h },
                                exit_msg, (size_t)en, WUI_TK_FONT_MONO, 400u, fs, muted_col);
            }
        }
    }

    (void)wui_tk_canvas_pop_clip(canvas);
}

static void console_update_follow_state(const wui_tk_widget *widget, wsap_ide *ide,
                                        int32_t scroll_y_px)
{
    panel_extra_state *ps = panel_extra_for(ide);
    if (!ps || !widget) {
        return;
    }
    wui_tk_vec2f content = console_log_content_size(widget);
    int32_t content_h_px = wui_tk_widget_px(widget, content.y);
    int32_t view_h_px = wui_tk_widget_bounds(widget).height;
    int32_t max_y_px = content_h_px - view_h_px;
    int32_t tol_px = wui_tk_widget_px(widget, console_row_height(ide));
    const console_log_view *v = WUI_TK_CONTAINER_OF(widget, console_log_view, widget);
    ps->console_follow_bottom[v->python] = (max_y_px <= 0 || scroll_y_px >= max_y_px - tol_px);
}

static bool console_log_action_cb(wui_tk_widget *source, const wui_tk_action *action, void *ud)
{
    wsap_ide *ide = ud;
    if (source && ide && action && action->kind == WUI_TK_ACTION_SCROLL) {
        console_update_follow_state(source, ide, action->pos.y);
    }
    return false;
}

static bool console_log_event(wui_tk_widget *widget, const wui_tk_custom_event *event)
{
    console_log_view *v = WUI_TK_CONTAINER_OF(widget, console_log_view, widget);
    if (!event || !event->raw || !v || !v->ide) {
        return false;
    }
    wsap_ide *ide = v->ide;
    const wui_tk_ui_event *ev = event->raw;

    if (ev->kind == WUI_TK_EVENT_POINTER) {
        const wui_tk_pointer_event *p = &ev->data.pointer;
        if (p->kind == WUI_TK_POINTER_SCROLL) {
            if (panel_virtual_wheel_fallback(widget, event, console_row_height(ide),
                                             &v->scroll_remainder)) {
                console_update_follow_state(widget, ide, wui_tk_widget_scroll_offset(widget).y);
                return true;
            }
            return false;
        }
        if (p->kind == WUI_TK_POINTER_MOTION) {
            wui_tk_rect2f bounds = wui_tk_custom_bounds(widget);
            size_t total = console_total_rows(v, NULL, NULL, NULL);
            size_t next = SIZE_MAX;
            if (total > 0u && event->pos.x >= 0.0f && event->pos.y >= 0.0f &&
                event->pos.x < bounds.width && event->pos.y < bounds.height) {
                wui_tk_insets2f pad = wui_tk_custom_padding(widget);
                wui_tk_vec2f scroll = wui_tk_custom_scroll_offset(widget);
                float cy = event->pos.y + scroll.y - pad.top;
                float rh = console_row_height(ide);
                if (cy >= 0.0f && rh > 0.0f) {
                    size_t idx = (size_t)floorf(cy / rh);
                    if (idx < total) {
                        next = idx;
                    }
                }
            }
            if (next != v->hovered_row) {
                v->hovered_row = next;
                wui_tk_widget_invalidate_flags(widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
            }
            return false;
        }
        if (p->kind == WUI_TK_POINTER_LEAVE) {
            if (v->hovered_row != SIZE_MAX) {
                v->hovered_row = SIZE_MAX;
                wui_tk_widget_invalidate_flags(widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
            }
            return false;
        }
        if (p->kind == WUI_TK_POINTER_PRESS && p->button == WUI_TK_POINTER_BUTTON_PRIMARY) {
            wui_tk_widget_focus(widget);
            return true;
        }
    }

    if (ev->kind == WUI_TK_EVENT_KEY && ev->data.key.pressed) {
        panel_extra_state *ps = panel_extra_for(ide);
        if (ev->data.key.key == WUI_TK_UI_KEY_HOME) {
            if (ps) ps->console_follow_bottom[v->python] = false;
            (void)wui_tk_widget_set_scroll_offset(widget, (wui_tk_vec2i){ 0, 0 });
            return true;
        }
        if (ev->data.key.key == WUI_TK_UI_KEY_END) {
            if (ps) ps->console_follow_bottom[v->python] = true;
            (void)wui_tk_widget_set_scroll_offset(widget, (wui_tk_vec2i){ 0, INT32_MAX });
            return true;
        }
    }
    return false;
}

static const char *console_log_tooltip(const wui_tk_widget *widget, wui_tk_vec2f pos)
{
    console_log_view *v = (console_log_view *)WUI_TK_CONTAINER_OF(
        widget, console_log_view, widget);
    if (!v || !v->ide) {
        return NULL;
    }
    wui_tk_rect2f bounds = wui_tk_custom_bounds(widget);
    if (pos.x < 0.0f || pos.y < 0.0f || pos.x >= bounds.width || pos.y >= bounds.height) {
        return NULL;
    }
    size_t count = 0u;
    bool exited = false;
    size_t total = console_total_rows(v, &count, NULL, &exited);
    if (total == 0u) {
        return NULL;
    }
    wui_tk_insets2f pad = wui_tk_custom_padding(widget);
    wui_tk_vec2f scroll = wui_tk_custom_scroll_offset(widget);
    float cy = pos.y + scroll.y - pad.top;
    float rh = console_row_height(v->ide);
    if (cy < 0.0f || rh <= 0.0f) {
        return NULL;
    }
    size_t idx = (size_t)floorf(cy / rh);
    if (idx < count) {
        const char *line = console_line(v, idx, NULL);
        if (!line || !line[0]) {
            return NULL;
        }
        size_t len = sanitize_single_line(line, v->tooltip_buf, sizeof(v->tooltip_buf));
        return len > 0u ? v->tooltip_buf : NULL;
    }
    if (idx == count && exited) {
        exit_message(v->ide, "Process exited", v->tooltip_buf, sizeof(v->tooltip_buf));
        return v->tooltip_buf;
    }
    return NULL;
}

static const wui_tk_widget_ops WSAP_CONSOLE_LOG_VIEW_OPS = {
    .name = "wsap_console_log_view",
    .prepare = console_log_prepare,
    .measure = console_log_measure,
    .content_size = console_log_content_size,
    .event = console_log_event,
    .paint = console_log_paint,
    .tooltip = console_log_tooltip,
};

static void build_console_log(wsap_ide *ide, wui_tk_widget *parent, bool python)
{
    console_log_view *v = calloc(1u, sizeof(*v));
    if (v) {
        v->ide = ide;
        v->python = python;
        v->hovered_row = SIZE_MAX;
        (void)console_total_rows(v, &v->last_count, &v->last_tail, &v->last_exited);
        panel_extra_state *ps = panel_extra_for(ide);
        v->pending_scroll_bottom = (ps == NULL || ps->console_follow_bottom[v->python]);

        wui_tk_widget_init(&v->widget, &WSAP_CONSOLE_LOG_VIEW_OPS, v);
        v->widget.impl.owns_storage = true;
        wui_tk_widget_set_focusable(&v->widget, true);
        wui_tk_widget_set_class(&v->widget, "ide-scroll-list");
        wui_tk_widget_set_action_handler(&v->widget, console_log_action_cb, ide);
        if (v->pending_scroll_bottom) {
            (void)wui_tk_widget_set_scroll_offset(&v->widget, (wui_tk_vec2i){ 0, INT32_MAX });
        }
        if (!wui_tk_widget_add_child(parent, &v->widget)) {
            wui_tk_widget_destroy(&v->widget);
        }
    }
}

static void build_bottom_console(wsap_ide *ide, wui_tk_widget *parent)
{
    build_console_log(ide, parent, false);
    wui_tk_widget *eval_row = wui_tk_row_new(parent);
    wui_tk_widget_set_class(eval_row, "ide-search-bar");
    wui_tk_input *ein = mount_dock_input(ide, eval_row, FIELD_EVALUATE, "Evaluate expression...");
    wui_tk_input_on_submit(ein, console_eval_submit_cb, ide);
    ide->dock_console_input = ein;
    add_btn(eval_row, "Eval", "ide-btn-accent", console_eval_btn_cb, ide, 0u);
}

static bool python_input_key(wui_tk_widget *widget, const wui_tk_ui_event *event, void *ud)
{
    wsap_ide *ide = ud;
    if (event->kind != WUI_TK_EVENT_KEY || !event->data.key.pressed) return false;
    struct wsap_python_console *c = wsap_python_current_console(ide);
    if (!c || widget != wui_tk_input_widget(ide->dock_python_input)) return false;
    wui_tk_input *in = ide->dock_python_input;
    uint32_t key = event->data.key.key;
    if (event->data.key.mods == WUI_TK_UI_MOD_CTRL &&
        (event->data.key.edit_command == WUI_TK_EDIT_COPY || event->data.key.text == 'c') &&
        wsap_kernel_busy(c->kernel) && !wui_tk_input_selection(in, NULL, NULL)) {
        wsap_python_console_action(ide, WSAP_ACT_PYTHON_INTERRUPT_CONSOLE);
        return true;
    }
    if (event->data.key.mods || wsap_kernel_reading(c->kernel) ||
        (key != WUI_TK_UI_KEY_UP && key != WUI_TK_UI_KEY_DOWN)) return false;
    if (key == WUI_TK_UI_KEY_DOWN && !c->history.cursor) return false;
    if (!c->history.cursor) {
        free(c->pending);
        c->pending = strdup(wui_tk_input_text(in));
    }
    const char *command = key == WUI_TK_UI_KEY_UP ? wsap_search_history_prev(&c->history)
                                                  : wsap_search_history_next(&c->history);
    wui_tk_input_set_text(in, command ? command : c->pending ? c->pending : "");
    return true;
}

static void python_submit(wui_tk_input *in, void *ud)
{
    wsap_ide *ide = ud;
    panel_extra_state *ps = panel_extra_for(ide);
    if (!in || in != ide->dock_python_input) return;
    if (ps) ps->console_follow_bottom[1] = true;
    if (wsap_python_console_submit(ide, wui_tk_input_text(in))) {
        wui_tk_input_set_text(in, "");
        wui_tk_widget_focus(wui_tk_input_widget(in));
    }
}

static void python_submit_button(wui_tk_button *button, void *ud)
{
    (void)button;
    wsap_ide *ide = ud;
    python_submit(ide->dock_python_input, ide);
}

static void python_cycle(wui_tk_button *button, void *ud)
{
    wsap_python_cycle_console(ud, wui_tk_button_widget(button)->userdata ? 1 : -1);
}

static void build_python_console(wsap_ide *ide, wui_tk_widget *parent)
{
    struct wsap_python_console *c = wsap_python_current_console(ide);
    wui_tk_widget *bar = wui_tk_row_new(parent);
    wui_tk_widget_set_class(bar, "ide-search-bar ide-console-bar");
    if (!c) {
        add_btn(bar, "Start Console", "ide-btn-accent", dispatch_btn_cb, ide, WSAP_ACT_PYTHON_SHOW_CONSOLE);
        add_empty_state(parent, "Open a Python file and press Alt+Shift+E to run a selection or line.");
        return;
    }
    if (ide->console_count > 1) {
        add_svg_btn(ide, bar, "Previous Console", WSAP_ICON_ARROW_LEFT, NULL, NULL, python_cycle, ide, 0);
        add_svg_btn(ide, bar, "Next Console", WSAP_ICON_ARROW_RIGHT, NULL, NULL, python_cycle, ide, 1);
    }
    bool reading = wsap_kernel_reading(c->kernel);
    bool busy = wsap_kernel_busy(c->kernel);
    const char *status = !c->kernel ? "Stopped" : reading ? "Waiting for input" : busy ? "Running" : "Ready";
    wui_tk_label *label = wui_tk_label_new(bar, basename_of(c->root));
    wui_tk_widget_set_class(wui_tk_label_widget(label), "ide-console-project");
    wui_tk_widget_set_tooltip(wui_tk_label_widget(label), c->root);
    label = wui_tk_label_new(bar, c->interpreter);
    wui_tk_widget_set_class(wui_tk_label_widget(label), "ide-console-path");
    wui_tk_widget_set_tooltip(wui_tk_label_widget(label), c->interpreter);
    label = wui_tk_label_new(bar, status);
    wui_tk_widget_set_class(wui_tk_label_widget(label), !c->kernel ? "ide-console-state stopped" :
                            busy ? "ide-console-state" : "ide-console-state ready");
    if (busy) add_svg_btn(ide, bar, "Interrupt Python", WSAP_ICON_STOP, NULL, "Interrupt Python (Ctrl+C)",
                          dispatch_btn_cb, ide, WSAP_ACT_PYTHON_INTERRUPT_CONSOLE);
    add_svg_btn(ide, bar, "Clear Output", WSAP_ICON_CLEAR_ALL, NULL, NULL,
                dispatch_btn_cb, ide, WSAP_ACT_PYTHON_CLEAR_CONSOLE);
    add_svg_btn(ide, bar, "Close Console", WSAP_ICON_TRASH, NULL, "Stop Python and close this console",
                dispatch_btn_cb, ide, WSAP_ACT_PYTHON_CLOSE_CONSOLE);
    build_console_log(ide, parent, true);
    wui_tk_widget *row = wui_tk_row_new(parent);
    wui_tk_widget_set_class(row, "ide-search-bar ide-console-bar");
    if (!c->kernel) {
        add_btn(row, "Start Console", "ide-btn-accent", dispatch_btn_cb, ide, WSAP_ACT_PYTHON_SHOW_CONSOLE);
        return;
    }
    const char *hint = reading ? "Enter a response" : "Python command";
    wui_tk_input *in = mount_dock_input(ide, row, FIELD_PYTHON, hint);
    if (!in) return;
    wui_tk_input_set_placeholder(in, hint);
    ide->dock_python_input = in;
    wui_tk_input_on_submit(in, python_submit, ide);
    wui_tk_widget_set_key_capture(wui_tk_input_widget(in), python_input_key, ide);
    wui_tk_button *run = add_btn(row, reading ? "Send" : "Run", "ide-btn-accent",
                                  python_submit_button, ide, 0);
    if (run) wui_tk_widget_set_disabled(wui_tk_button_widget(run), busy && !reading);
}

static bool dock_term_side_event_cb(wui_tk_widget *widget, const wui_tk_ui_event *ev, void *ud)
{
    wsap_ide *ide = ud;
    /* The terminal consumes pointer presses before they can reach its parent. */
    if (ev->kind == WUI_TK_EVENT_FOCUS_IN && ide->dock_term_active < ide->dock_term_count) {
        wsap_dock_terminal *dt = &ide->dock_terms[ide->dock_term_active];
        bool split = dt->split_view && widget == &dt->split_view->widget;
        wsap_ide_focus_dock_terminal_side(ide, ide->dock_term_active, split);
    }
    return false;
}

static void dock_term_split_cb(wui_tk_button *btn, void *ud)
{
    (void)btn;
    wsap_ide *ide = ud;
    if (!ide || ide->dock_term_count == 0u) {
        return;
    }
    size_t active_idx = ide->dock_term_active < ide->dock_term_count
        ? ide->dock_term_active : 0u;
    if (ide->dock_terms[active_idx].split_view) {
        wsap_ide_close_dock_terminal_split(ide, active_idx);
    } else {
        (void)wsap_ide_split_dock_terminal(ide, active_idx);
    }
}

static void build_panel_terminal(wsap_ide *ide, wui_tk_widget *parent)
{
    if (ide->dock_term_count > 0u) {
        size_t active_idx = ide->dock_term_active < ide->dock_term_count
            ? ide->dock_term_active : 0u;
        wsap_dock_terminal *dt = &ide->dock_terms[active_idx];
        wsap_terminal_view *active_view = dt->view;
        wsap_terminal_view *split_view = dt->split_view;
        int dock = wsap_ide_dock_of_panel(ide, WSAP_PANEL_TERMINAL);
        const bool *inactive = wsap_is_float(dock)
            ? &ide->floating[dock - WSAP_DOCK_COUNT].inactive : &ide->window_inactive;
        if (active_view) active_view->caret.window_inactive = inactive;
        if (split_view) split_view->caret.window_inactive = inactive;
        build_dock_term_tabs(ide, parent);
        if (active_view) {
            wui_tk_widget_set_event_handler(&active_view->widget, dock_term_side_event_cb, ide);
        }
        if (active_view && split_view) {
            wui_tk_widget_set_event_handler(&split_view->widget, dock_term_side_event_cb, ide);
            bool vertical = dt->split_dir == WSAP_SPLIT_VERTICAL;
            wui_tk_widget *row = vertical ? wui_tk_column_new(parent) : wui_tk_row_new(parent);
            if (row) {
                wui_tk_widget_set_class(row, vertical ? "ide-pane-col" : "ide-pane-row");
                wui_tk_widget *left = wui_tk_column_new(row);
                if (left) {
                    wui_tk_widget_set_class(left, vertical ? "ide-pane ide-term-top" : "ide-pane");
                    wui_tk_widget_add_child(left, &active_view->widget);
                }
                wui_tk_widget *right = wui_tk_column_new(row);
                if (right) {
                    wui_tk_widget_set_class(right, "ide-pane-content");
                    wui_tk_widget_add_child(right, &split_view->widget);
                }
            }
        } else if (active_view) {
            wui_tk_widget *host = wui_tk_column_new(parent);
            wui_tk_widget_set_class(host, "ide-pane-content");
            wui_tk_widget_add_child(host, &active_view->widget);
        }
    } else {
        wui_tk_widget *empty = wui_tk_column_new(parent);
        wui_tk_widget_set_class(empty, "ide-empty-state");
        wui_tk_label_new(empty, "No active terminal session");
        add_btn(empty, "+ New Terminal", "ide-btn-accent", start_dock_term_cb, ide, 0u);
    }
}

static void build_dock_panel_content(wsap_ide *ide, wui_tk_widget *parent,
                                     wsap_dock_panel_id panel_id)
{
    switch (panel_id) {
    case WSAP_PANEL_FILES:          build_left_project(ide, parent); break;
    case WSAP_PANEL_SEARCH:         build_left_search(ide, parent); break;
    case WSAP_PANEL_GIT:            build_left_git(ide, parent); break;
    case WSAP_PANEL_OUTLINE:        build_left_outline(ide, parent); break;
    case WSAP_PANEL_ROOTS:          build_left_workspaces(ide, parent); break;
    case WSAP_PANEL_PROBLEMS:       build_bottom_problems(ide, parent); break;
    case WSAP_PANEL_TERMINAL:       build_panel_terminal(ide, parent); break;
    case WSAP_PANEL_DEBUG:          build_bottom_debug(ide, parent); break;
    case WSAP_PANEL_TESTS:          build_bottom_tests(ide, parent); break;
    case WSAP_PANEL_PYTHON:         build_python_console(ide, parent); break;
    case WSAP_PANEL_CONSOLE:        build_bottom_console(ide, parent); break;
    case WSAP_PANEL_DIAGNOSTICS:    build_panel_diagnostics(ide, parent); break;
    case WSAP_PANEL_CALL_HIERARCHY: build_panel_call_hierarchy(ide, parent); break;
    default: break;
    }
}

static void grip_paint(const wui_tk_widget *widget, wui_tk_paint_context *paint)
{
    wsap_ide *ide = widget->userdata;
    wui_tk_rect2i box = wui_tk_paint_bounds(paint);
    int unit = wui_tk_widget_px(widget, 1);
    int step = wui_tk_widget_px(widget, 4);
    int n = box.width >= 4 * step ? 2 : 1;
    wui_tk_color color = ide->theme->fg_muted;
    color.a = 135;
    for (int col = -n; col <= n; col++) {
        for (int row = -1; row <= 1; row += 2) {
            int x = box.width / 2 + col * step - unit;
            int y = box.height / 2 + row * step / 2 - unit;
            wui_tk_paint_rect(paint, (wui_tk_rect2i){x, y, 2*unit, 2*unit}, color);
        }
    }
}

static const wui_tk_widget_ops GRIP_OPS = { .name = "wsap_dock_grip", .paint_px = grip_paint };

static void set_problems_count(wui_tk_widget *tab, size_t count)
{
    char title[64];
    if (count) snprintf(title, sizeof(title), "Problems (%zu)", count);
    else snprintf(title, sizeof(title), "Problems");
    wui_tk_widget_set_tooltip(tab, title);
    if (tab->userdata) wui_tk_button_set_text(tab->userdata, title);
}

void wsap_panels_rebuild_slot(wsap_ide *ide, int dock)
{
    if (!ide || dock < 0 || dock >= WSAP_DOCK_CAP) {
        return;
    }
    wui_tk_widget *body = wsap_dock_body_for(ide, dock);
    if (!body) {
        return;
    }
    dock_anim_slot *slot = dock_anim_slot_for(ide, (int)dock);
    if (!slot) {
        return;
    }
    size_t count = ide->dock_panel_count[dock];
    if (count > WSAP_DOCK_PANEL_MAX) {
        count = WSAP_DOCK_PANEL_MAX;
    }

    if (slot->has_active && slot->active_panel >= 0 && slot->active_panel < WSAP_PANEL_COUNT) {
        wui_tk_widget *old_list = find_scroll_list_in(body);
        if (old_list && slot->active_panel == WSAP_PANEL_OUTLINE) {
            wsap_tab *tab = wsap_ide_tab_by_id(ide, slot->outline_tab_id, NULL, NULL);
            wui_tk_vec2f offset = wui_tk_custom_scroll_offset(old_list);
            if (tab && wui_tk_widget_bounds(old_list).height > 0 &&
                (tab->outline || offset.x > 0 || offset.y > 0)) {
                struct wsap_outline_state *state = outline_state(tab);
                if (state) state->scroll = offset;
            }
        } else if (old_list) {
            ide->dock_scroll[slot->active_panel] = wui_tk_widget_scroll_offset(old_list);
            if (old_list->ops == &PROJECT_ROWS_OPS) {
                project_rows *rows = WUI_TK_CONTAINER_OF(old_list, project_rows, widget);
                ide->panel_state->project_pitch = rows->pitch;
                ide->panel_state->project_scale = rows->scale;
            }
        }
    }

    wsap_dock_panel_id active_panel = WSAP_PANEL_COUNT;
    size_t active_idx = 0u;
    if (count > 0u) {
        active_panel = ide->dock_panels[dock][0];
        for (size_t i = 0u; i < count; i++) {
            if (ide->dock_panels[dock][i] == ide->dock_active_panel[dock]) {
                active_panel = ide->dock_panels[dock][i];
                active_idx = i;
                break;
            }
        }
    }

    bool dock_open = wsap_dock_is_open(ide, dock);
    if (dock_open && active_panel == WSAP_PANEL_TERMINAL &&
        (!wsap_is_float(dock) || !slot->has_active || slot->active_panel != WSAP_PANEL_TERMINAL))
        wsap_ide_ensure_dock_terminal(ide);

    /* Detach only views inside this dock so a Terminal moved elsewhere stays mounted. */
    bool refocus_content = slot->has_active && slot->active_panel == (int)active_panel &&
                           wui_tk_widget_has_focus(body->last_child);
    bool refocus_terminal = active_panel == WSAP_PANEL_TERMINAL && ide->dock_term_view &&
                            wui_tk_widget_has_focus(&ide->dock_term_view->widget);
    bool refocus_tree = active_panel == WSAP_PANEL_FILES &&
                        wui_tk_widget_has_focus(wsap_panels_project_tree(ide));
    bool refocus_git_row = active_panel == WSAP_PANEL_GIT &&
        (wui_tk_widget_has_focus(ide->dock_git_commit) || wui_tk_widget_has_focus(ide->dock_git_change));
    wui_tk_vec2i header_scroll = wui_tk_widget_scroll_offset(body->first_child);
    panel_extra_state *ps = panel_extra_for(ide);
    if (ps->test_reveal && is_descendant(body, ps->test_reveal)) ps->test_reveal = NULL;
    if (ps->terminal_strip && is_descendant(body, ps->terminal_strip)) {
        ps->terminal_scroll = wui_tk_widget_scroll_offset(ps->terminal_strip).x;
        if (active_panel != WSAP_PANEL_TERMINAL || !ide->dock_term_count)
            ps->terminal_tabs.reveal = true;
    }
    detach_dock_terms_in(ide, body);
    clear_stale_dock_refs(ide, body);
    wui_tk_widget *refocus_input = detach_dock_inputs(ide, body);
    wsap_ui_clear_children(body);

    if (count == 0u) {
        wsap_dock_set_tab_fade(ide, dock, 0.0f);
        slot->has_active = false;
        slot->has_prev = false;
        wsap_ide_update_statusbar(ide);
        return;
    }

    if (wsap_is_float(dock)) {
        wsap_floating_dock *f = &ide->floating[dock - WSAP_DOCK_COUNT];
        const char *title = wsap_dock_panel_title(active_panel);
        if (f->window) wui_tk_yasl_window_set_title(f->window, title);
        if (f->title) wui_tk_label_set_text(f->title, title);
    }
    size_t err_n = 0u, wrn_n = 0u, other_n = 0u;
    size_t prob_total = 0u;
    for (size_t i = 0u; i < count; i++) {
        if (ide->dock_panels[dock][i] == WSAP_PANEL_PROBLEMS) {
            count_all_diagnostics(ide, &err_n, &wrn_n, &other_n);
            prob_total = err_n + wrn_n + other_n;
            break;
        }
    }

    /* Keep ide-dock-header as first_child with tabs 0..count-1 matching dock_panels[dock]. */
    wui_tk_widget *hdr = wui_tk_row_new(body);
    wui_tk_widget_set_class(hdr, "ide-dock-header tool-strip");
    wui_tk_widget_set_scroll_offset(hdr, header_scroll);
    wsap_dock_bind_handle(ide, hdr, dock);
    for (size_t i = 0u; i < count; i++) {
        wsap_dock_panel_id pid = ide->dock_panels[dock][i];
        bool is_active = (i == active_idx);
        wui_tk_widget *tab = wui_tk_row_new(hdr);
        if (!tab) {
            continue;
        }
        wui_tk_widget_set_class(tab, is_active ? "ide-dock-tab active" : "ide-dock-tab");
        dock_header_tab_ctx *ctx = calloc(1u, sizeof(*ctx));
        if (ctx) {
            ctx->ide = ide;
            ctx->panel_id = pid;
            ctx->src_dock = (int)dock;
            wui_tk_widget_set_keeps_press_focus(tab, true);
            wui_tk_widget_set_event_handler(tab, dock_header_tab_event_cb, ctx);
            wui_tk_widget_set_destroy_observer(tab, free_ud_cb, ctx);
        }
        const char *title = wsap_dock_panel_title(pid);
        const char *shown_title = title ? title : "Panel";
        wui_tk_widget_set_tooltip(tab, shown_title);
        wsap_icon_id svg_icon = dock_panel_icon(pid);
        if (svg_icon != WSAP_ICON_NONE) {
            wui_tk_button *icon = add_dock_tab_icon(ide, tab, svg_icon, shown_title, is_active);
            if (pid == WSAP_PANEL_PROBLEMS) {
                tab->userdata = icon;
                set_problems_count(tab, prob_total);
            }
        } else {
            wui_tk_label_new(tab, shown_title);
        }
    }

    wui_tk_widget *grip = calloc(1, sizeof(*grip));
    if (grip) {
        wui_tk_widget_init(grip, &GRIP_OPS, ide);
        grip->impl.owns_storage = true;
        wui_tk_widget_set_class(grip, "ide-dock-grip");
        wui_tk_widget_set_pointer_transparent(grip, true);
        if (!wui_tk_widget_add_child(hdr, grip)) wui_tk_widget_destroy(grip);
    }
    if (active_panel == WSAP_PANEL_TERMINAL) {
        if (ide->dock_term_count > 0u) {
            size_t term_idx = ide->dock_term_active < ide->dock_term_count
                ? ide->dock_term_active : 0u;
            bool has_split = (ide->dock_terms[term_idx].split_view != NULL);
            add_svg_btn(ide, hdr, has_split ? "Close Split Terminal" : "Split Terminal",
                        WSAP_ICON_SPLIT,
                        has_split ? "ide-icon-btn active" : "ide-icon-btn",
                        has_split ? "Close Split Terminal"
                                  : "Split Terminal Side by Side",
                        dock_term_split_cb, ide, 0u);
        }
        add_svg_btn(ide, hdr, "New Terminal", WSAP_ICON_PLUS, "ide-icon-btn",
                    "New Terminal", new_dock_term_cb, ide, 0u);
        add_svg_btn(ide, hdr, "Open Terminal in Editor Tab", WSAP_ICON_OPEN_IN_TAB,
                    "ide-icon-btn", "Open Terminal in Editor Tab",
                    popout_dock_term_cb, ide, 0u);
    } else if (active_panel == WSAP_PANEL_SEARCH) {
        add_svg_btn(ide, hdr, "Open Search Results in Editor Tab", WSAP_ICON_OPEN_IN_TAB,
                    "ide-icon-btn", "Open Search Results in Editor Tab",
                    dispatch_btn_cb, ide, (uintptr_t)WSAP_ACT_PROJECT_SEARCH_SEARCH_IN_NEW);
    } else if (active_panel == WSAP_PANEL_PROBLEMS) {
        add_svg_btn(ide, hdr, "Check Workspace", WSAP_ICON_REFRESH, "ide-icon-btn",
                    "Check Workspace", dispatch_btn_cb, ide, (uintptr_t)WSAP_ACT_DIAGNOSTICS_CHECK_WORKSPACE);
        if (ide->workspace_checks || ide->checker)
            add_svg_btn(ide, hdr, "Stop Workspace Checks", WSAP_ICON_STOP, "ide-icon-btn",
                        "Stop Workspace Checks", dispatch_btn_cb, ide,
                        (uintptr_t)WSAP_ACT_DIAGNOSTICS_STOP_WORKSPACE_CHECKS);
        add_svg_btn(ide, hdr, "Open Problems in Editor Tab", WSAP_ICON_OPEN_IN_TAB,
                    "ide-icon-btn", "Open Problems in Editor Tab",
                    open_problems_tab_cb, ide, 0u);
    }
    bool floating = wsap_is_float(dock);
    add_svg_btn(ide, hdr, floating ? "Dock Group" : "Float Group",
                floating ? WSAP_ICON_PINNED : WSAP_ICON_RESTORE, "ide-icon-btn",
                floating ? "Dock Group in Previous Position" : "Float Group in a Window",
                toggle_float_btn_cb, ide, (uintptr_t)dock);
    if (!floating && (dock == WSAP_DOCK_BOTTOM || count <= 3u ||
        active_panel == WSAP_PANEL_TERMINAL || active_panel == WSAP_PANEL_PROBLEMS)) {
        dock_close_ctx *cctx = malloc(sizeof(*cctx));
        if (cctx) {
            cctx->ide = ide;
            cctx->dock = (int)dock;
            wui_tk_button *close_btn = add_svg_btn(ide,
                hdr, "Close Panel", WSAP_ICON_CLOSE, "ide-icon-btn",
                "Close Panel", close_dock_btn_cb, cctx, 0u);
            if (close_btn) {
                wui_tk_widget_set_destroy_observer(wui_tk_button_widget(close_btn),
                                                   free_ud_cb, cctx);
            } else {
                free(cctx);
            }
        }
    }

    bool active_changed = (!slot->has_active || slot->active_panel != (int)active_panel);
    bool should_fade = active_changed && (slot->has_active || floating);
    dock_tab_indicator *ind = add_dock_tab_indicator(
        ide, body, (int)dock, active_idx, slot, active_changed, should_fade);
    if (active_changed) slot->tabs.reveal = true;
    slot->active_idx = active_idx;
    slot->has_active = true;
    slot->active_panel = (int)active_panel;

    wui_tk_widget *content = wui_tk_column_new(body);
    if (content) {
        wui_tk_widget_set_class(content, "ide-pane-content");
        wui_tk_widget_set_event_handler(content, dock_focus_cb, ide);
        build_dock_panel_content(ide, content, active_panel);
        bool keep_console_tail = ps && ((active_panel == WSAP_PANEL_CONSOLE && ps->console_follow_bottom[0]) ||
                                        (active_panel == WSAP_PANEL_PYTHON && ps->console_follow_bottom[1]));
        wui_tk_vec2i offset = active_panel < WSAP_PANEL_COUNT
            ? ide->dock_scroll[active_panel] : (wui_tk_vec2i){ 0 };
        if (active_panel == WSAP_PANEL_OUTLINE) {
            wsap_tab *tab = wsap_ide_active_tab(ide);
            /* A loading placeholder has no scroll range to save. */
            slot->outline_tab_id = tab && tab->editor && ps && ps->outline.count ? tab->id : 0;
            if (tab && tab->outline) {
                /* The new list has no resolved style until layout. */
                float scale = wui_tk_surface_scale(wui_tk_widget_surface(body)).dpi_scale;
                offset.x = wui_tk_snap_px(scale, tab->outline->scroll.x);
                offset.y = wui_tk_snap_px(scale, tab->outline->scroll.y);
            }
        }
        if ((offset.x > 0 || offset.y > 0) && !keep_console_tail) {
            wui_tk_widget *new_list = find_scroll_list_in(content);
            if (new_list) {
                (void)wui_tk_widget_set_scroll_offset(new_list, offset);
            }
        }
    }
    wsap_dock_set_tab_fade(ide, dock, content && ind && ind->fade_pending ? 0.75f : 0.0f);

    if (refocus_input && is_descendant(body, refocus_input)) wui_tk_widget_focus(refocus_input);
    else if (refocus_input && !active_changed && dock_open) wsap_ide_refocus_dock(ide, dock);
    else if (refocus_terminal && ide->dock_term_view) wui_tk_widget_focus(&ide->dock_term_view->widget);
    else if (refocus_tree) wsap_ide_refocus_dock(ide, dock);
    else if (refocus_git_row) {
        wui_tk_widget *row = ide->git_tab ? ide->dock_git_commit : ide->dock_git_change;
        if (row) wui_tk_widget_focus(row);
        else wsap_ide_refocus_dock(ide, dock);
    }
    else if (refocus_content) wui_tk_widget_focus(content);
    if (dock == WSAP_DOCK_LEFT && ide->window && ide->modal_kind == WSAP_MODAL_NONE) {
        wui_tk_surface *surf = wui_tk_yasl_ui_surface(ide->window);
        if (surf && !wui_tk_surface_focused(surf)) {
            wsap_editor_view *ev = wsap_ide_active_editor(ide);
            wsap_terminal_view *tv = wsap_ide_active_term_view(ide);
            if (ev) {
                wui_tk_widget_focus(&ev->widget);
            } else if (tv) {
                wui_tk_widget_focus(&tv->widget);
            } else if (ide->ui_root) {
                wui_tk_widget_focus(ide->ui_root);
            }
        }
    }
    wsap_ide_update_statusbar(ide);
}

void wsap_panels_rebuild_left(wsap_ide *ide)
{
    wsap_panels_rebuild_slot(ide, WSAP_DOCK_LEFT);
}

void wsap_panels_rebuild_right(wsap_ide *ide)
{
    wsap_panels_rebuild_slot(ide, WSAP_DOCK_RIGHT);
}

void wsap_panels_rebuild_bottom(wsap_ide *ide)
{
    wsap_panels_rebuild_slot(ide, WSAP_DOCK_BOTTOM);
}

void wsap_panels_rebuild_all(wsap_ide *ide)
{
    if (!ide) {
        return;
    }
    for (int dock = 0; dock < WSAP_DOCK_CAP; dock++) wsap_panels_rebuild_slot(ide, dock);
}

/* --- Settings Editor view --- */

void wsap_panels_remember_focus(wsap_ide *ide, wui_tk_widget *focused)
{
    panel_extra_state *ps = panel_extra_for(ide);
    if (!ps || !focused) return;
    for (settings_view *view = ps->settings_views; view; view = view->next) {
        if (focused != view->root && is_descendant(view->root, focused)) {
            view->last_focus = focused;
            return;
        }
    }
    for (keymap_view *view = ps->keymap_views; view; view = view->next) {
        if (focused != view->root && is_descendant(view->root, focused)) {
            view->last_focus = focused;
            return;
        }
    }
}

static void select_settings_category(settings_view *view, settings_category cat, bool collapsed);
static void sync_settings_controls(settings_view *view);

static settings_view *active_settings_view(const wsap_ide *ide)
{
    const wsap_tab *tab = wsap_ide_active_tab(ide);
    if (!tab || tab->kind != WSAP_ITEM_SETTINGS) return NULL;
    panel_extra_state *ps = panel_extra_for(ide);
    for (settings_view *view = ps ? ps->settings_views : NULL; view; view = view->next)
        if (view->root == tab->custom_root) return view;
    return NULL;
}

bool wsap_panels_settings_nav_focused(const wsap_ide *ide)
{
    settings_view *view = active_settings_view(ide);
    return view && wui_tk_widget_has_focus(view->items[view->category]);
}

void wsap_panels_refresh_settings(wsap_ide *ide)
{
    panel_extra_state *ps = panel_extra_for(ide);
    for (settings_view *view = ps ? ps->settings_views : NULL; view; view = view->next)
        if (!view->collapsed[view->category]) sync_settings_controls(view);
}

void wsap_panels_refresh_layout_settings(wsap_ide *ide)
{
    panel_extra_state *ps = panel_extra_for(ide);
    for (settings_view *view = ps ? ps->settings_views : NULL; view; view = view->next)
        if (view->category == SETTINGS_LAYOUT && !view->collapsed[SETTINGS_LAYOUT])
            sync_settings_controls(view);
}

static void destroy_settings_view(wui_tk_widget *widget, void *ud)
{
    (void)widget;
    settings_view *view = ud;
    if (view->owner) {
        settings_view **link = &view->owner->settings_views;
        while (*link && *link != view) link = &(*link)->next;
        if (*link) *link = view->next;
    }
    free(view);
}

/* A button in another split can receive a pointer click before a key event
 * updates the active pane. Direct the command to the pane that owns the button. */
static wsap_ide *settings_activate(settings_view *view, wui_tk_widget *widget)
{
    view->last_focus = widget;
    wsap_ide_record_pane_focus(view->ide, view->root);
    return view->ide;
}

static bool settings_nav_event_cb(wui_tk_widget *widget, const wui_tk_ui_event *event, void *ud)
{
    settings_view *view = ud;
    if (!view->owner) return false;
    if (event->kind == WUI_TK_EVENT_FOCUS_OUT) {
        wui_tk_widget_set_class(view->nav, "ide-settings-nav");
        return false;
    }
    bool click = event->kind == WUI_TK_EVENT_POINTER &&
                 event->data.pointer.kind == WUI_TK_POINTER_PRESS &&
                 event->data.pointer.button == WUI_TK_POINTER_BUTTON_PRIMARY;
    bool enter = event->kind == WUI_TK_EVENT_KEY && event->data.key.action == WUI_TK_UI_KEY_PRESS &&
                 (event->data.key.key == WUI_TK_UI_KEY_ENTER ||
                  event->data.key.key == WUI_TK_UI_KEY_KP_ENTER);
    if (!click && !enter && event->kind != WUI_TK_EVENT_FOCUS_IN) return false;
    for (size_t i = 0; i < SETTINGS_COUNT; i++) {
        if (view->items[i] != widget) continue;
        settings_activate(view, widget);
        select_settings_category(view, (settings_category)i, !click && !enter && view->collapsed[i]);
        if (click || enter) wui_tk_widget_focus(enter ? view->body : widget);
        else wui_tk_widget_set_class(view->nav, "ide-settings-nav focused");
        return true;
    }
    return false;
}

static bool settings_root_event(wui_tk_widget *widget, const wui_tk_ui_event *event, void *ud)
{
    settings_view *view = ud;
    if (!view->owner) return false;
    if (event->kind == WUI_TK_EVENT_FOCUS_IN) {
        if (widget == view->root) wui_tk_widget_focus(view->last_focus ? view->last_focus : view->body);
        else settings_activate(view, widget);
        return true;
    }
    if (widget != view->root) return false;
    if (event->kind == WUI_TK_EVENT_POINTER &&
        event->data.pointer.kind == WUI_TK_POINTER_PRESS &&
        event->data.pointer.button == WUI_TK_POINTER_BUTTON_PRIMARY) {
        wui_tk_widget_focus(view->body);
        return true;
    }
    if (event->kind != WUI_TK_EVENT_KEY || !event->data.key.pressed) return false;
    const wui_tk_key_event *key = &event->data.key;
    if (key->mods & (WUI_TK_UI_MOD_CTRL | WUI_TK_UI_MOD_ALT | WUI_TK_UI_MOD_SUPER))
        return false;
    if (wui_tk_widget_has_focus(view->items[view->category]) ||
        key->key == WUI_TK_UI_KEY_LEFT || key->key == WUI_TK_UI_KEY_ESCAPE)
        return wsap_ide_handle_key(view->ide, key);
    return false;
}

static void settings_open_modal(wui_tk_button *btn, void *ud)
{
    wui_tk_widget *button = wui_tk_button_widget(btn);
    wsap_modals_open(settings_activate(ud, button), (wsap_modal_kind)(uintptr_t)button->userdata);
}

static void settings_edit_font_size(wui_tk_button *btn, void *ud)
{
    wui_tk_widget *button = wui_tk_button_widget(btn);
    wsap_modals_open_font_size(settings_activate(ud, button), (wsap_modal_kind)(uintptr_t)button->userdata);
}

static void settings_dispatch(wui_tk_button *btn, void *ud)
{
    dispatch_btn_cb(btn, settings_activate(ud, wui_tk_button_widget(btn)));
}

static void settings_choice_cb(wui_tk_button *btn, void *ud)
{
    settings_view *view = ud;
    wui_tk_widget *button = wui_tk_button_widget(btn);
    wsap_ide *ide = settings_activate(view, button);
    wui_tk_widget *group = button->parent;
    unsigned value = (unsigned)(uintptr_t)button->userdata;
    if (group == view->controls.line_numbers)
        ide->settings.line_numbers = (uint8_t)value;
    else if (group == view->controls.guide_colors)
        ide->settings.indent_guides.coloring = (enum wsap_guide_coloring)value;
    else if (group == view->controls.guide_background)
        ide->settings.indent_guides.background_coloring = (enum wsap_guide_coloring)value;
    else if (group == view->controls.whitespaces)
        ide->settings.show_whitespaces = (enum wsap_show_whitespaces)value;
    else if (group == view->controls.vim_style)
        ide->settings.vim_style = (enum wsap_vim_style)value;
    else if (group == view->controls.hinting)
        ide->settings.font_hinting = (enum wsap_font_hinting)value;
    else if (group == view->controls.antialiasing)
        ide->settings.font_antialiasing = (enum wsap_font_antialiasing)value;
    else return;
    wsap_ide_sync_settings(ide);
}

static void settings_toggle_cb(wui_tk_toggle *toggle, bool checked, void *ud)
{
    settings_view *view = ud;
    wsap_ide *ide = settings_activate(view, wui_tk_toggle_widget(toggle));
    setting_switch id = (setting_switch)(uintptr_t)wui_tk_toggle_widget(toggle)->userdata;
    bool *value = view->controls.switches[id].value;
    switch (id) {
    case SET_DARK_MODE: {
        if (ide->theme && ide->theme->dark != checked) {
            const wsap_theme *alt = wsap_theme_toggle_mode(ide->theme);
            if (alt) {
                wsap_ide_apply_theme(ide, alt->name);
                return;
            }
        }
        wsap_panels_refresh_settings(ide);
        return;
    }
    case SET_LSP:
        wsap_ide_set_lsp_enabled(ide, checked);
        return;
    case SET_TRUST:
        if (*value != checked)
            wsap_dispatch_action(ide, WSAP_ACT_WORKSPACE_TOGGLE_WORKTREE_SECURITY, NULL);
        return;
    case SET_LEFT_DOCK:
    case SET_RIGHT_DOCK:
    case SET_BOTTOM_DOCK:
        wsap_ide_set_dock_open(ide, id == SET_LEFT_DOCK ? WSAP_DOCK_LEFT :
                                  id == SET_RIGHT_DOCK ? WSAP_DOCK_RIGHT : WSAP_DOCK_BOTTOM, checked);
        return;
    case SET_FPS:
        *value = checked;
        wsap_ide_apply_fps_overlay_settings(ide);
        wsap_panels_refresh_settings(ide);
        return;
    default:
        *value = checked;
        wsap_ide_sync_settings(ide);
        return;
    }
}

static void settings_step_cb(wui_tk_button *btn, void *ud)
{
    wsap_ide *ide = settings_activate(ud, wui_tk_button_widget(btn));
    uintptr_t tag = (uintptr_t)wui_tk_button_widget(btn)->userdata;
    setting_step id = (setting_step)(tag / 2u);
    int delta = tag % 2u ? 1 : -1;
    switch (id) {
    case STEP_UI_FONT:
        wsap_settings_zoom_ui(&ide->settings, (float)delta);
        wsap_ide_refresh_style(ide);
        break;
    case STEP_BUFFER_FONT:
        wsap_settings_zoom_buffer(&ide->settings, (float)delta);
        break;
    case STEP_TERMINAL_FONT:
        wsap_settings_zoom_terminal(&ide->settings, (float)delta);
        break;
    case STEP_LEFT_DOCK:
    case STEP_RIGHT_DOCK:
    case STEP_BOTTOM_DOCK:
        wsap_ide_resize_dock(ide, id == STEP_LEFT_DOCK ? WSAP_DOCK_LEFT :
                                  id == STEP_RIGHT_DOCK ? WSAP_DOCK_RIGHT : WSAP_DOCK_BOTTOM,
                             delta * 20, false);
        return;
    case STEP_TAB_SIZE:
    case STEP_GUIDE:
    case STEP_ACTIVE_GUIDE: {
        wsap_indent_guides *guides = &ide->settings.indent_guides;
        uint32_t *value = id == STEP_TAB_SIZE ? &ide->settings.tab_size :
                          id == STEP_GUIDE ? &guides->line_width : &guides->active_line_width;
        uint32_t limit = id == STEP_TAB_SIZE ? 16u : WSAP_GUIDE_MAX_WIDTH;
        if (delta < 0 && *value > 1u) --*value;
        if (delta > 0 && *value < limit) ++*value;
        break;
    }
    default:
        return;
    }
    wsap_ide_sync_settings(ide);
}

static void settings_save_cb(wui_tk_button *btn, void *ud)
{
    wsap_ide *ide = settings_activate(ud, wui_tk_button_widget(btn));
    if (wsap_ide_save_settings(ide)) {
        wsap_ide_show_toast(ide, "Settings saved", NULL);
    } else {
        wsap_ide_show_toast(ide, "Failed to save settings", NULL);
    }
}

static void add_settings_section(wui_tk_widget *parent, const char *title)
{
    wui_tk_label *lbl = wui_tk_label_new(parent, title);
    if (lbl) {
        wui_tk_widget_set_class(wui_tk_label_widget(lbl), "ide-settings-section");
    }
}

static wui_tk_widget *make_settings_row(wui_tk_widget *parent, const char *label,
                                        const char *desc, wui_tk_label **desc_label)
{
    wui_tk_widget *row = wui_tk_row_new(parent);
    if (!row) {
        return NULL;
    }
    wui_tk_widget_set_class(row, "ide-settings-row");

    wui_tk_widget *info = wui_tk_column_new(row);
    if (info) {
        wui_tk_widget_set_class(info, "ide-settings-info");
        wui_tk_label *lbl = wui_tk_label_new(info, label);
        if (lbl) {
            wui_tk_widget_set_class(wui_tk_label_widget(lbl), "ide-settings-label");
        }
        if (desc && (desc[0] || desc_label)) {
            wui_tk_label *dl = wui_tk_label_new(info, desc);
            if (desc_label) *desc_label = dl;
            if (dl) {
                wui_tk_widget_set_class(wui_tk_label_widget(dl), "ide-settings-desc");
            }
        }
    }

    wui_tk_widget *ctrl = wui_tk_row_new(row);
    if (ctrl) {
        wui_tk_widget_set_class(ctrl, "ide-settings-ctrl");
    }
    return ctrl ? ctrl : row;
}

static wui_tk_widget *add_settings_row(wui_tk_widget *parent, const char *label, const char *desc)
{
    return make_settings_row(parent, label, desc, NULL);
}

static void add_settings_switch(settings_view *view, wui_tk_widget *ctrl, const char *label,
                                bool *value, setting_switch id)
{
    if (!ctrl) return;
    wui_tk_toggle *toggle = wui_tk_toggle_new(ctrl, WUI_TK_TOGGLE_SWITCH, "", *value);
    if (!toggle) return;
    view->controls.switches[id].toggle = toggle;
    view->controls.switches[id].value = value;
    wui_tk_widget *widget = wui_tk_toggle_widget(toggle);
    widget->userdata = (void *)(uintptr_t)id;
    wui_tk_widget_set_accessible_name(widget, label);
    wui_tk_checkbox_on_toggle(toggle, settings_toggle_cb, view);
}

static void add_settings_toggle(settings_view *view, const char *label,
                                const char *desc, bool *value, setting_switch id)
{
    add_settings_switch(view, add_settings_row(view->body, label, desc), label, value, id);
}

static void add_stepper_controls(settings_view *view, wui_tk_widget *ctrl, setting_step id)
{
    wui_tk_widget *grp = ctrl ? wui_tk_row_new(ctrl) : NULL;
    if (!grp) return;
    wui_tk_widget_set_class(grp, "ide-stepper");
    add_svg_btn(view->ide, grp, "Decrease", WSAP_ICON_MINUS, "ide-stepper-btn",
                "Decrease", settings_step_cb, view, 2u * id);
    if (id <= STEP_TERMINAL_FONT) {
        wui_tk_button *value = add_btn(grp, "", "ide-stepper-btn ide-font-value",
                                       settings_edit_font_size, view, (uintptr_t)font_kinds[id]);
        view->controls.font_sizes[id] = value;
        wui_tk_widget_set_tooltip(wui_tk_button_widget(value), "Edit font size");
    } else {
        wui_tk_widget *val_box = wui_tk_row_new(grp);
        if (val_box) {
            wui_tk_widget_set_class(val_box, "ide-stepper-val");
            view->controls.steps[id] = wui_tk_label_new(val_box, "");
        }
    }
    add_svg_btn(view->ide, grp, "Increase", WSAP_ICON_PLUS, "ide-stepper-btn",
                "Increase", settings_step_cb, view, 2u * id + 1u);
}

static void add_settings_stepper(settings_view *view, const char *label,
                                 const char *desc, setting_step id)
{
    add_stepper_controls(view, add_settings_row(view->body, label, desc), id);
}

static void add_font_row(settings_view *view, const char *title, const char *description, setting_step id)
{
    wui_tk_widget *ctrl = add_settings_row(view->body, title, description);
    if (!ctrl) return;
    wui_tk_widget_set_class(ctrl, "ide-settings-ctrl ide-font-controls");
    view->controls.fonts[id] = add_btn(ctrl, "", "ide-btn-compact ide-font-choice",
                                       settings_open_modal, view, (uintptr_t)font_kinds[id]);
    add_stepper_controls(view, ctrl, id);
}

struct settings_choice {
    const char *label;
    unsigned value;
};

static wui_tk_widget *add_settings_choice(settings_view *view, const char *label,
                                           const char *desc, const struct settings_choice *choices,
                                           size_t count)
{
    wui_tk_widget *ctrl = add_settings_row(view->body, label, desc);
    wui_tk_widget *seg = ctrl ? wui_tk_row_new(ctrl) : NULL;
    if (!seg) return NULL;
    wui_tk_widget_set_class(seg, "ide-seg-group");
    for (size_t i = 0u; i < count; i++)
        add_btn(seg, choices[i].label, "ide-seg-btn", settings_choice_cb, view, choices[i].value);
    return seg;
}

static void select_setting(wui_tk_widget *group, unsigned value)
{
    for (wui_tk_widget *b = group ? group->first_child : NULL; b; b = b->next_sibling) {
        bool active = (uintptr_t)b->userdata == value;
        wui_tk_widget_set_class(b, active ? "ide-seg-btn active" : "ide-seg-btn");
    }
}

/* Shows only the styles and modes that the font backend supports. The vertical
 * LCD modes are rare and would widen the page, so only settings.json has them. */
static void add_settings_rasterization(settings_view *view)
{
    static const struct settings_choice styles[] = {
        { "Auto", WSAP_FONT_HINTING_AUTO },
        { "None", WSAP_FONT_HINTING_NONE },
        { "Slight", WSAP_FONT_HINTING_SLIGHT },
        { "Full", WSAP_FONT_HINTING_FULL },
    };
    static const struct settings_choice modes[] = {
        { "Auto", WSAP_FONT_ANTIALIASING_AUTO },
        { "None", WSAP_FONT_ANTIALIASING_NONE },
        { "Grayscale", WSAP_FONT_ANTIALIASING_GRAYSCALE },
        { "RGB", WSAP_FONT_ANTIALIASING_RGB },
        { "BGR", WSAP_FONT_ANTIALIASING_BGR },
    };
    struct settings_choice shown[5];
    size_t count = 0;
    for (size_t i = 0; i < 4; i++) {
        if (!i || wsap_font_hint_style(styles[i].value) != WUI_TK_FONT_HINT_AUTO)
            shown[count++] = styles[i];
    }
#ifdef __APPLE__
    const char *description = "Align strokes to pixels on non-Retina displays";
#else
    const char *description = "Align letter strokes to the pixel grid";
#endif
    view->controls.hinting = add_settings_choice(view, "Font Hinting", description, shown, count);
    count = 0;
    for (size_t i = 0; i < 5; i++) {
        if (!i || wsap_font_aa_mode(modes[i].value) != WUI_TK_FONT_AA_AUTO)
            shown[count++] = modes[i];
    }
    view->controls.antialiasing = add_settings_choice(view, "Font Antialiasing",
                                                      "Smooth letter edges", shown, count);
}

static void add_settings_indent_guides(settings_view *view)
{
    static const struct settings_choice colorings[] = {
        { "Disabled", WSAP_GUIDE_COLORING_DISABLED },
        { "Fixed", WSAP_GUIDE_COLORING_FIXED },
        { "Indent Aware", WSAP_GUIDE_COLORING_INDENT_AWARE },
    };
    static const struct settings_choice backgrounds[] = {
        { "Disabled", WSAP_GUIDE_COLORING_DISABLED },
        { "Indent Aware", WSAP_GUIDE_COLORING_INDENT_AWARE },
    };
    add_settings_section(view->body, "Indent Guides");
    add_settings_toggle(view, "Enabled", "Display indent guides in the editor",
                        &view->ide->settings.indent_guides.enabled, SET_GUIDES);
    add_settings_stepper(view, "Line Width",
                         "Width of the indent guides in pixels, between 1 and 10", STEP_GUIDE);
    add_settings_stepper(view, "Active Line Width",
                         "Width of the active indent guide in pixels, between 1 and 10",
                         STEP_ACTIVE_GUIDE);
    view->controls.guide_colors = add_settings_choice(
        view, "Coloring", "Color style for indent guides", colorings, 3u);
    view->controls.guide_background = add_settings_choice(
        view, "Background Coloring", "Background shading style for indent guides",
        backgrounds, 2u);
}

static uint32_t fps_metric_count_bits(uint32_t mask)
{
    uint32_t v = mask & WSAP_FPS_METRIC_ALL;
    uint32_t n = 0u;
    while (v != 0u) {
        n += (v & 1u);
        v >>= 1u;
    }
    return n;
}

static void sync_settings_fps(settings_view *view);

static void settings_fps_expand(wui_tk_button *btn, void *ud)
{
    settings_view *view = ud;
    settings_activate(view, wui_tk_button_widget(btn));
    view->fps_expanded = !view->fps_expanded;
    sync_settings_fps(view);
}

static bool settings_fps_expand_cb(wui_tk_widget *widget, const wui_tk_ui_event *ev, void *ud)
{
    (void)widget;
    settings_view *view = ud;
    if (ev->kind != WUI_TK_EVENT_POINTER || ev->data.pointer.kind != WUI_TK_POINTER_PRESS ||
        ev->data.pointer.button != WUI_TK_POINTER_BUTTON_PRIMARY) return false;
    wui_tk_widget_focus(wui_tk_button_widget(view->controls.fps_arrow));
    settings_fps_expand(view->controls.fps_arrow, view);
    return true;
}

static void settings_fps_metric_cb(wui_tk_toggle *tog, bool checked, void *ud)
{
    wsap_ide *ide = settings_activate(ud, wui_tk_toggle_widget(tog));
    uint32_t bit = (uint32_t)(uintptr_t)wui_tk_toggle_widget(tog)->userdata;
    if (checked) {
        ide->settings.fps_overlay_flags |= bit;
    } else {
        ide->settings.fps_overlay_flags &= ~bit;
    }
    wsap_ide_apply_fps_overlay_settings(ide);
    wsap_panels_refresh_settings(ide);
}

static void settings_fps_preset_cb(wui_tk_button *btn, void *ud)
{
    wsap_ide *ide = settings_activate(ud, wui_tk_button_widget(btn));
    ide->settings.fps_overlay_flags =
        (uint32_t)(uintptr_t)wui_tk_button_widget(btn)->userdata;
    wsap_ide_apply_fps_overlay_settings(ide);
    wsap_panels_refresh_settings(ide);
}

static void settings_fps_reset_cb(wui_tk_button *btn, void *ud)
{
    wsap_ide *ide = settings_activate(ud, wui_tk_button_widget(btn));
    wsap_ide_reset_frame_stats(ide);
    wsap_ide_show_toast(ide, "Performance counters reset", NULL);
}

typedef struct fps_metric_item {
    const char *label;
    uint32_t bit;
} fps_metric_item;

static void add_fps_metric_group(settings_view *view, const char *title,
                                 const fps_metric_item *items, size_t count)
{
    wui_tk_widget *parent = view->controls.fps_options;
    add_settings_section(parent, title);
    wui_tk_widget *grid = wui_tk_row_new(parent);
    if (!grid) {
        return;
    }
    wui_tk_widget_set_class(grid, "ide-settings-metric-grid");
    wui_tk_widget *cols[2] = { wui_tk_column_new(grid), wui_tk_column_new(grid) };
    for (int c = 0; c < 2; c++) {
        if (cols[c]) {
            wui_tk_widget_set_class(cols[c], "ide-settings-info ide-settings-metric-column");
        }
    }
    size_t half = (count + 1u) / 2u;
    for (size_t i = 0u; i < count; i++) {
        wui_tk_widget *col = cols[i < half ? 0 : 1];
        if (!col) {
            continue;
        }
        wui_tk_widget *crow = wui_tk_row_new(col);
        if (!crow) {
            continue;
        }
        wui_tk_widget_set_class(crow, "ide-row");
        wui_tk_toggle *cb = wui_tk_toggle_new(crow, WUI_TK_TOGGLE_CHECKBOX, items[i].label, false);
        if (cb) {
            view->controls.metrics[view->controls.metric_count++] = cb;
            wui_tk_toggle_widget(cb)->userdata = (void *)(uintptr_t)items[i].bit;
            wui_tk_checkbox_on_toggle(cb, settings_fps_metric_cb, view);
        }
    }
}

static void add_settings_fps_overlay(settings_view *view)
{
    wui_tk_widget *row = wui_tk_row_new(view->body);
    if (!row) return;
    wui_tk_widget_set_class(row, "ide-settings-row");
    wui_tk_widget *left = wui_tk_column_new(row);
    if (left) {
        wui_tk_widget_set_class(left, "ide-settings-info");
        wui_tk_widget_set_event_handler(left, settings_fps_expand_cb, view);
        wui_tk_widget *head = wui_tk_row_new(left);
        if (head) {
            view->controls.fps_arrow = add_btn(head, "Toggle metrics", "ide-tree-chev",
                                               settings_fps_expand, view, 0u);
            wui_tk_label *lbl = wui_tk_label_new(head, "Performance Overlay");
            wui_tk_widget_set_class(wui_tk_label_widget(lbl), "ide-settings-label");
        }
        wui_tk_label *description = wui_tk_label_new(
            left, "Choose frame, pipeline, latency, and system metrics in the HUD");
        wui_tk_widget_set_class(wui_tk_label_widget(description), "ide-settings-desc");
    }

    wui_tk_widget *ctrl = wui_tk_row_new(row);
    if (ctrl) {
        wui_tk_widget_set_class(ctrl, "ide-settings-ctrl");
        view->controls.fps_summary = wui_tk_label_new(ctrl, "");
        wui_tk_widget_set_class(wui_tk_label_widget(view->controls.fps_summary), "ide-settings-desc");
        add_settings_switch(view, ctrl, "Performance Overlay", &view->ide->settings.show_fps_overlay, SET_FPS);
    }
}

/* Focus does not bubble. Register only on controls without their own
 * handler so keyboard navigation and pointer presses select the same pane. */
static void connect_control_focus(wui_tk_widget *parent, wui_tk_event_fn handler, void *view)
{
    for (wui_tk_widget *child = parent->first_child; child; child = child->next_sibling) {
        if (wui_tk_widget_is_focusable(child) && !child->impl.event_fn)
            wui_tk_widget_set_event_handler(child, handler, view);
        connect_control_focus(child, handler, view);
    }
}

static void add_settings_fps_options(settings_view *view)
{
    wui_tk_widget *inner = wui_tk_column_new(view->body);
    if (!inner) return;
    view->controls.fps_options = inner;
    wui_tk_widget_set_class(inner, "ide-settings-metrics");

    static const struct {
        const char *label;
        uint32_t mask;
    } k_presets[] = {
        { "Minimal", WSAP_FPS_METRIC_FPS },
        { "Default", WSAP_FPS_METRIC_DEFAULT },
        { "Latency",
          WSAP_FPS_METRIC_FPS | WSAP_FPS_METRIC_FRAME_TIME |
          WSAP_FPS_METRIC_CPU_TIME | WSAP_FPS_METRIC_GPU_TIME |
          WSAP_FPS_METRIC_DISPLAY_TIME | WSAP_FPS_METRIC_PRESENT_TIME |
          WSAP_FPS_METRIC_INPUT_PRESENT | WSAP_FPS_METRIC_INPUT_SCREEN |
          WSAP_FPS_METRIC_PACING_JITTER },
        { "All", WSAP_FPS_METRIC_ALL },
        { "None", 0u },
    };

    wui_tk_widget *bar = wui_tk_row_new(inner);
    if (bar) {
        wui_tk_widget_set_class(bar, "ide-settings-list-row ide-settings-presets");
        wui_tk_widget *presets = view->controls.fps_presets = wui_tk_row_new(bar);
        if (presets) {
            wui_tk_widget_set_class(presets, "ide-seg-group");
            for (size_t i = 0; i < sizeof(k_presets) / sizeof(k_presets[0]); i++)
                add_btn(presets, k_presets[i].label, "ide-seg-btn", settings_fps_preset_cb,
                        view, k_presets[i].mask);
        }
        add_btn(bar, "Reset Stats", "ide-btn-compact", settings_fps_reset_cb, view, 0u);
    }

    static const fps_metric_item k_frame_metrics[] = {
        { "FPS", WSAP_FPS_METRIC_FPS },
        { "Frame Interval", WSAP_FPS_METRIC_FRAME_TIME },
        { "1% Low FPS", WSAP_FPS_METRIC_ONE_PCT_LOW },
        { "Gaps Over 16.7 ms", WSAP_FPS_METRIC_SLOW_FRAMES },
        { "Pacing Jitter", WSAP_FPS_METRIC_PACING_JITTER },
        { "Frame Graph", WSAP_FPS_METRIC_GRAPH },
    };
    static const fps_metric_item k_pipe_metrics[] = {
        { "UI Frame Cost", WSAP_FPS_METRIC_CPU_TIME },
        { "GPU Time", WSAP_FPS_METRIC_GPU_TIME },
        { "Present to Screen", WSAP_FPS_METRIC_PRESENT_TIME },
        { "Refresh Interval", WSAP_FPS_METRIC_DISPLAY_TIME },
        { "Input to Present", WSAP_FPS_METRIC_INPUT_PRESENT },
        { "Input to Screen", WSAP_FPS_METRIC_INPUT_SCREEN },
    };
    static const fps_metric_item k_sys_metrics[] = {
        { "Frame Count", WSAP_FPS_METRIC_FRAME_COUNT },
        { "Uptime", WSAP_FPS_METRIC_UPTIME },
        { "Renderer & DPR", WSAP_FPS_METRIC_RENDERER },
        { "Scene Ops", WSAP_FPS_METRIC_SCENE_OPS },
        { "Memory (RSS)", WSAP_FPS_METRIC_MEMORY_RSS },
        { "LSP Status", WSAP_FPS_METRIC_LSP_STATS },
    };

    add_fps_metric_group(view, "Frame & Pacing", k_frame_metrics, 6u);
    add_fps_metric_group(view, "Pipeline & Latency", k_pipe_metrics, 6u);
    add_fps_metric_group(view, "System & Engine", k_sys_metrics, 6u);
    connect_control_focus(inner, settings_root_event, view);
}

static void fill_server_form(settings_view *view)
{
    struct server_form *form = &view->controls.server_form;
    const wsap_lsp_server_spec *spec = wsap_lsp_server_named(form->row->name, NULL);
    const struct wsap_lsp_config *config = wsap_lsp_config_find(&view->ide->settings.lsp, spec->command);
    bool own_args = config && config->has_args;
    char *args = own_args ? wsap_words_join(config->args, config->arg_count)
                          : wsap_words_join((char *const *)spec->args, spec->arg_count);
    char *env = config ? wsap_words_join(config->env, config->env_count) : NULL;
    wui_tk_input_set_text(form->path, config && config->path ? config->path : "");
    wui_tk_input_set_text(form->args, args ? args : "");
    wui_tk_input_set_text(form->env, env ? env : "");
    wui_tk_widget_set_hidden(wui_tk_label_widget(form->error), true);
    form->revision = view->ide->lsp_config_revision;
    free(args);
    free(env);
}

static void open_server_form(settings_view *view, bool open)
{
    struct server_form *form = &view->controls.server_form;
    form->open = open;
    wui_tk_widget_set_hidden(form->root, !open);
    for (size_t i = 0; i < view->controls.server_count; ++i) {
        struct server_row *row = &view->controls.servers[i];
        wui_tk_button_set_text(row->configure, open && row == form->row ? "Close" : "Configure");
    }
}

static void save_server_config(settings_view *view, struct wsap_lsp_config *config)
{
    struct server_form *form = &view->controls.server_form;
    wsap_ide *ide = view->ide;
    bool saved = wsap_ide_set_lsp_config(ide, config);
    char message[128];
    snprintf(message, sizeof(message), saved ? "Saved %s settings"
                                             : "%s changed, but settings could not be saved", form->row->name);
    wsap_ide_show_toast(ide, message, NULL);
    fill_server_form(view);
}

static void apply_server_form(settings_view *view)
{
    struct server_form *form = &view->controls.server_form;
    struct wsap_lsp_config config;
    char error[320];
    if (wsap_lsp_config_parse(wsap_lsp_server_named(form->row->name, NULL), wui_tk_input_text(form->path),
                              wui_tk_input_text(form->args), wui_tk_input_text(form->env), &config,
                              error, sizeof(error))) {
        save_server_config(view, &config);
        return;
    }
    wui_tk_label_set_text(form->error, error);
    wui_tk_widget_set_hidden(wui_tk_label_widget(form->error), false);
}

static void server_apply_cb(wui_tk_button *btn, void *ud)
{
    settings_activate(ud, wui_tk_button_widget(btn));
    apply_server_form(ud);
}

static void server_submit_cb(wui_tk_input *input, void *ud)
{
    settings_activate(ud, wui_tk_input_widget(input));
    apply_server_form(ud);
}

static void server_reset_cb(wui_tk_button *btn, void *ud)
{
    settings_view *view = ud;
    settings_activate(view, wui_tk_button_widget(btn));
    struct wsap_lsp_config config = { .name = strdup(view->controls.server_form.row->name) };
    if (config.name) save_server_config(view, &config);
}

static void server_restart_cb(wui_tk_button *btn, void *ud)
{
    struct server_row *row = ud;
    wsap_ide_restart_lsp_server(settings_activate(row->view, wui_tk_button_widget(btn)), row->name);
}

/* Keeps keys that a field does not use away from the Settings tab, where they
 * move to the navigation or close the tab. */
static bool server_form_event(wui_tk_widget *widget, const wui_tk_ui_event *event, void *ud)
{
    (void)widget;
    settings_view *view = ud;
    if (event->kind != WUI_TK_EVENT_KEY || !event->data.key.pressed) return false;
    if (event->data.key.key == WUI_TK_UI_KEY_ESCAPE) {
        struct server_row *row = view->controls.server_form.row;
        open_server_form(view, false);
        wui_tk_widget_focus(wui_tk_button_widget(row->configure));
        return true;
    }
    return event->data.key.key == WUI_TK_UI_KEY_LEFT;
}

static wui_tk_input *add_server_field(settings_view *view, const char *label, const char *placeholder)
{
    wui_tk_widget *form = view->controls.server_form.root;
    wui_tk_label *title = wui_tk_label_new(form, label);
    if (title) wui_tk_widget_set_class(wui_tk_label_widget(title), "ide-settings-desc");
    wui_tk_input *input = wui_tk_input_new(form, "");
    if (!input) return NULL;
    wui_tk_input_set_placeholder(input, placeholder);
    wui_tk_widget_set_accessible_name(wui_tk_input_widget(input), label);
    wui_tk_input_on_submit(input, server_submit_cb, view);
    return input;
}

static void server_configure_cb(wui_tk_button *btn, void *ud)
{
    struct server_row *row = ud;
    settings_view *view = row->view;
    struct server_form *form = &view->controls.server_form;
    settings_activate(view, wui_tk_button_widget(btn));
    if (form->row == row) {
        open_server_form(view, !form->open);
        if (form->open) fill_server_form(view);
    } else {
        wui_tk_widget_destroy(form->root);
        *form = (struct server_form){ .row = row, .root = wui_tk_column_new(row->entry) };
        if (!form->root) {
            form->row = NULL;
            return;
        }
        wui_tk_widget_set_class(form->root, "ide-settings-form");
        wui_tk_widget_set_event_handler(form->root, server_form_event, view);
        char placeholder[128];
        snprintf(placeholder, sizeof(placeholder), "%s, from PATH", row->name);
        form->path = add_server_field(view, "Binary path", placeholder);
        form->args = add_server_field(view, "Arguments", "None");
        form->env = add_server_field(view, "Environment variables", "NAME=value OTHER='two words'");
        form->error = wui_tk_label_new(form->root, "");
        wui_tk_widget *actions = wui_tk_row_new(form->root);
        if (!form->path || !form->args || !form->env || !form->error || !actions) {
            wui_tk_widget_destroy(form->root);
            *form = (struct server_form){0};
            return;
        }
        wui_tk_widget_set_class(wui_tk_label_widget(form->error), "ide-settings-failed");
        wui_tk_widget_set_class(actions, "ide-settings-form-actions");
        add_btn(actions, "Save and Restart", "ide-btn-accent", server_apply_cb, view, 0u);
        add_btn(actions, "Use Defaults", "ide-btn-compact", server_reset_cb, view, 0u);
        connect_control_focus(form->root, settings_root_event, view);
        fill_server_form(view);
        open_server_form(view, true);
    }
    if (form->open) wui_tk_widget_focus(wui_tk_input_widget(form->path));
}

static void sync_server_rows(settings_view *view)
{
    for (size_t i = 0; i < view->controls.server_count; ++i) {
        struct server_row *row = &view->controls.servers[i];
        char detail[400];
        enum wsap_lsp_state state = wsap_ide_lsp_state(view->ide, row->name, detail, sizeof(detail));
        wui_tk_label_set_textf(row->status, "%s%s%s", wsap_lsp_state_label(state), *detail ? " · " : "", detail);
        wui_tk_widget_set_class(wui_tk_label_widget(row->status),
                                state == WSAP_LSP_FAILED ? "ide-settings-failed" : "ide-settings-desc");
        wui_tk_widget_set_hidden(wui_tk_button_widget(row->restart), state < WSAP_LSP_STARTING);
    }
    const struct server_form *form = &view->controls.server_form;
    if (form->row && form->revision != view->ide->lsp_config_revision) fill_server_form(view);
}

static const char *server_language_label(const char *language)
{
    static const struct { const char *id, *label; } labels[] = {
        { "c", "C" }, { "cpp", "C++" }, { "rust", "Rust" }, { "python", "Python" }, { "go", "Go" },
        { "lua", "Lua" }, { "typescript", "TypeScript" }, { "javascript", "JavaScript" }, { "zig", "Zig" },
    };
    for (size_t i = 0; i < sizeof(labels) / sizeof(*labels); ++i)
        if (!strcmp(labels[i].id, language)) return labels[i].label;
    return language;
}

static void add_server_rows(settings_view *view)
{
    settings_controls *c = &view->controls;
    size_t count;
    const wsap_lsp_server_spec *servers = wsap_lsp_servers(&count);
    add_settings_section(view->body, "Language Servers");
    for (size_t i = 0; i < count && c->server_count < SERVER_ROW_MAX; ++i) {
        const char *name = servers[i].command;
        if (wsap_lsp_server_named(name, NULL) != &servers[i]) continue;
        char title[128];
        int used = snprintf(title, sizeof(title), "%s  ·  %s", name, server_language_label(servers[i].language));
        for (size_t j = i + 1; j < count; ++j)
            if (!strcmp(servers[j].command, name) && used > 0 && (size_t)used < sizeof(title))
                used += snprintf(title + used, sizeof(title) - (size_t)used, ", %s",
                                 server_language_label(servers[j].language));
        struct server_row *row = &c->servers[c->server_count];
        *row = (struct server_row){ .view = view, .name = name, .entry = wui_tk_column_new(view->body) };
        if (!row->entry) return;
        wui_tk_widget_set_class(row->entry, "ide-settings-info");
        /* A label that starts empty still gets its place below the title. */
        wui_tk_widget *controls = make_settings_row(row->entry, title, "", &row->status);
        row->restart = add_btn(controls, "Restart", "ide-btn-compact", server_restart_cb, row, 0u);
        row->configure = add_btn(controls, "Configure", "ide-btn-compact", server_configure_cb, row, 0u);
        if (!row->status || !row->restart || !row->configure) return;
        c->server_count++;
    }
}

static void build_settings_body(settings_view *view)
{
    wsap_ide *ide = view->ide;
    wsap_settings *s = &ide->settings;
    settings_controls *c = &view->controls;
    wui_tk_widget *body = view->body;
    if (view->collapsed[view->category]) {
        wui_tk_label *cl = wui_tk_label_new(
            body, "Entry collapsed. Expand it in the sidebar to view settings.");
        if (cl) wui_tk_widget_set_class(wui_tk_label_widget(cl), "ide-settings-desc");
        return;
    }

    switch (view->category) {
    case SETTINGS_COUNT:
        return;
    case SETTINGS_APPEARANCE: {
        wui_tk_widget *tctrl = add_settings_row(
            body, "Theme", "Active color palette for editor and workspace chrome");
        if (tctrl) c->theme = add_btn(tctrl, "", "ide-btn-compact", settings_dispatch, view,
                                       (uintptr_t)WSAP_ACT_THEME_SELECTOR_TOGGLE);
        wui_tk_widget *ictrl = add_settings_row(
            body, "Icon Pack", "File and folder icon theme displayed in tabs and sidebar");
        if (ictrl) c->icons = add_btn(ictrl, "", "ide-btn-compact", settings_open_modal, view, WSAP_MODAL_ICON_PACKS);
        add_settings_toggle(view, "Dark Mode",
                            "Switch between dark and light variants of the active theme",
                            &s->dark_mode, SET_DARK_MODE);
        add_settings_toggle(view, "VSync",
                            "Synchronize frames with the display refresh rate on next launch",
                            &s->vsync, SET_VSYNC);
        add_settings_toggle(view, "Server-side decorations",
                            "Use compositor-drawn window decorations on next launch",
                            &s->server_side_decorations, SET_SSD);
        add_settings_section(body, "Fonts");
        add_font_row(view, "UI Font", "Menus, tabs, panels, and dialogs",
                     STEP_UI_FONT);
        add_font_row(view, "Buffer Font", "Code editors and symbol search",
                     STEP_BUFFER_FONT);
        add_font_row(view, "Terminal Font",
                     "Terminal tabs and docked terminals", STEP_TERMINAL_FONT);
        add_settings_rasterization(view);
        add_settings_fps_overlay(view);
        break;
    }
    case SETTINGS_EDITOR: {
        add_settings_stepper(view, "Tab Size",
                             "Number of spaces representing one indentation level", STEP_TAB_SIZE);
        add_settings_toggle(view, "Soft Tabs",
                            "Insert spaces instead of literal tab characters", &s->soft_tabs, SET_SOFT_TABS);
        add_settings_toggle(view, "Soft Wrap", "Wrap long lines to fit inside the editor viewport",
                            &s->soft_wrap, SET_SOFT_WRAP);
        static const struct settings_choice numberings[] = {
            { "Off", 0u }, { "Absolute", 1u }, { "Relative", 2u },
        };
        c->line_numbers = add_settings_choice(view, "Line Numbers",
            "Gutter numbering style shown beside buffer lines", numberings, 3u);
        add_settings_toggle(view, "Inlay Hints",
                            "Show inline type and parameter annotations from LSP", &s->inlay_hints, SET_HINTS);
        add_settings_toggle(view, "Format on Save", "Run the active formatter whenever a file is saved",
                            &s->format_on_save, SET_FORMAT);
        add_settings_toggle(view, "Minimap",
                            "Show a scaled code overview along the right edge of wide editors",
                            &s->show_minimap, SET_MINIMAP);
        add_settings_toggle(view, "Vim Mode",
                            "Use modal editing, g d for definitions, and Ctrl+O / Ctrl+I for jump history",
                            &s->vim_mode, SET_VIM);
        static const struct settings_choice vim_styles[] = {
            { "Modern", WSAP_VIM_STYLE_MODERN },
            { "Traditional", WSAP_VIM_STYLE_TRADITIONAL },
        };
        c->vim_style = add_settings_choice(view, "Vim Style",
            "Use the system clipboard or a separate Vim register for y, d, c, x, and p",
            vim_styles, 2u);
        add_settings_toggle(view, "Zed Shortcuts",
                            "Use directional pane keys, Ctrl+Tab switching, and extra Vim text objects",
                            &s->zed_shortcuts, SET_SHORTCUTS);
        static const struct settings_choice whitespaces[] = {
            { "Selection", WSAP_SHOW_WHITESPACES_SELECTION },
            { "None", WSAP_SHOW_WHITESPACES_NONE },
            { "All", WSAP_SHOW_WHITESPACES_ALL },
            { "Boundary", WSAP_SHOW_WHITESPACES_BOUNDARY },
            { "Trailing", WSAP_SHOW_WHITESPACES_TRAILING },
        };
        c->whitespaces = add_settings_choice(view, "Show Whitespaces",
            "Display whitespace markers for tabs and spaces", whitespaces, 5u);
        add_settings_indent_guides(view);
        break;
    }
    case SETTINGS_LAYOUT:
        add_settings_toggle(view, "Left Dock Open", "Show the left sidebar",
                            &s->left_dock_open, SET_LEFT_DOCK);
        add_settings_stepper(view, "Left Dock Width",
                             "Preferred width of the left sidebar in pixels", STEP_LEFT_DOCK);
        add_settings_toggle(view, "Right Dock Open", "Show the right sidebar",
                            &s->right_dock_open, SET_RIGHT_DOCK);
        add_settings_stepper(view, "Right Dock Width",
                             "Preferred width of the right sidebar in pixels", STEP_RIGHT_DOCK);
        add_settings_toggle(view, "Bottom Dock Open", "Show the bottom panel",
                            &s->bottom_dock_open, SET_BOTTOM_DOCK);
        add_settings_stepper(view, "Bottom Dock Height",
                             "Preferred height of the bottom panel in pixels", STEP_BOTTOM_DOCK);
        break;
    case SETTINGS_LANGUAGE: {
        add_settings_toggle(view, "LSP Enabled",
                            "Start language servers for diagnostics, completion, and hover",
                            &s->lsp_enabled, SET_LSP);
        add_server_rows(view);
        add_settings_section(body, "Python");
        wui_tk_widget *vctrl = make_settings_row(body, "Python Environment", "", &c->venv);
        if (vctrl) add_btn(vctrl, "Select...", "ide-btn-compact", settings_open_modal, view, WSAP_MODAL_PYTHON_VENVS);
        add_settings_section(body, "Toolchains");
        c->list = wui_tk_column_new(body);
        wui_tk_widget_set_class(c->list, "ide-settings-info");
        wui_tk_widget *tctrl = add_settings_row(
            body, "Custom Toolchain",
            "Register an external compiler, runner, or language tool");
        if (tctrl) add_btn(tctrl, "+ Add Toolchain", "ide-btn-compact", settings_dispatch, view,
                           (uintptr_t)WSAP_ACT_TOOLCHAIN_ADD_TOOLCHAIN);
        break;
    }
    case SETTINGS_SECURITY:
        add_settings_toggle(view, "Trust All Worktrees",
                            "Allow running tasks and language servers without prompting",
                            &s->trust_all_worktrees, SET_TRUST);
        add_settings_section(body, "Trusted Paths");
        c->list = wui_tk_column_new(body);
        wui_tk_widget_set_class(c->list, "ide-settings-info");
        break;
    }
}

static void sync_settings_fps(settings_view *view)
{
    settings_controls *c = &view->controls;
    wsap_ide *ide = view->ide;
    bool expanded = view->fps_expanded;
    wsap_icon_set_button(ide->icon_cache, c->fps_arrow,
                         expanded ? WSAP_ICON_CHEVRON_DOWN_SMALL : WSAP_ICON_CHEVRON_RIGHT_SMALL);
    uint32_t flags = ide->settings.fps_overlay_flags & WSAP_FPS_METRIC_ALL;
    uint32_t selected = fps_metric_count_bits(flags);
    if (ide->settings.show_fps_overlay)
        wui_tk_label_set_textf(c->fps_summary, "%u/%u metrics", selected, fps_metric_count_bits(WSAP_FPS_METRIC_ALL));
    else
        wui_tk_label_set_textf(c->fps_summary, "Off (%u selected)", selected);
    if (expanded && !c->fps_options) add_settings_fps_options(view);
    wui_tk_widget_set_hidden(c->fps_options, !expanded);
    if (!expanded) return;
    select_setting(c->fps_presets, flags);
    for (size_t i = 0; i < c->metric_count; i++) {
        wui_tk_toggle *toggle = c->metrics[i];
        uint32_t bit = (uint32_t)(uintptr_t)wui_tk_toggle_widget(toggle)->userdata;
        wui_tk_toggle_set_checked(toggle, (flags & bit) != 0);
    }
}

static void refresh_settings_list(settings_view *view)
{
    wsap_ide *ide = view->ide;
    wui_tk_widget *body = view->controls.list;
    if (!body) return;
    wsap_ui_clear_children(body);
    if (view->category == SETTINGS_LANGUAGE) {
        const char *venv = wsap_settings_python_venv(&ide->settings, wsap_ide_python_root(ide));
        const char *active = wsap_ide_active_python_venv(ide);
        if (venv && venv[0]) wui_tk_label_set_text(view->controls.venv, venv);
        else wui_tk_label_set_textf(view->controls.venv, "Auto-detect (%s)",
                                     active && active[0] ? active : "system");
        for (size_t i = 0u; i < ide->toolchains.count; i++) {
            const wsap_toolchain *tc = &ide->toolchains.items[i];
            wui_tk_widget *lrow = wui_tk_row_new(body);
            if (!lrow) {
                continue;
            }
            wui_tk_widget_set_class(lrow, "ide-settings-list-row");
            wui_tk_widget *info = wui_tk_column_new(lrow);
            if (info) {
                wui_tk_widget_set_class(info, "ide-settings-info");
                char title_buf[128];
                snprintf(title_buf, sizeof(title_buf), "%.48s%s%.40s%s",
                         tc->name ? tc->name : "tool",
                         (tc->language && tc->language[0]) ? "  [" : "",
                         tc->language ? tc->language : "",
                         (tc->language && tc->language[0]) ? "]" : "");
                wui_tk_label *tl = wui_tk_label_new(info, title_buf);
                if (tl) {
                    wui_tk_widget_set_class(wui_tk_label_widget(tl), "ide-settings-label");
                }
                if (tc->path && tc->path[0]) {
                    wui_tk_label *pl = wui_tk_label_new(info, tc->path);
                    if (pl) {
                        wui_tk_widget_set_class(wui_tk_label_widget(pl), "ide-settings-desc");
                    }
                }
            }
        }
    } else {
        if (ide->settings.trusted_path_count == 0u) {
            wui_tk_label *el = wui_tk_label_new(body, "No trusted paths configured");
            if (el) {
                wui_tk_widget_set_class(wui_tk_label_widget(el), "ide-settings-desc");
            }
        } else {
            for (size_t i = 0u; i < ide->settings.trusted_path_count; i++) {
                wui_tk_widget *lrow = wui_tk_row_new(body);
                if (!lrow) {
                    continue;
                }
                wui_tk_widget_set_class(lrow, "ide-settings-list-row");
                wui_tk_label *lbl = wui_tk_label_new(lrow, ide->settings.trusted_paths[i]);
                if (lbl) {
                    wui_tk_widget_set_class(wui_tk_label_widget(lbl), "ide-settings-label");
                }
            }
        }
    }
}

static void sync_settings_controls(settings_view *view)
{
    settings_controls *c = &view->controls;
    wsap_ide *ide = view->ide;
    const wsap_settings *s = &ide->settings;
    for (size_t i = 0; i < SET_SWITCH_COUNT; i++) {
        if (c->switches[i].toggle)
            wui_tk_toggle_set_checked(c->switches[i].toggle, *c->switches[i].value);
    }
    switch (view->category) {
    case SETTINGS_COUNT:
        return;
    case SETTINGS_APPEARANCE: {
        const char *name = ide->icon_pack ? wsap_icon_pack_name(ide->icon_pack) : NULL;
        wui_tk_button_set_text(c->icons, name ? name : "Codicons (built-in)");
        wui_tk_button_set_text(c->theme, ide->theme ? ide->theme->name : "One Dark");
        for (size_t i = 0; i <= STEP_TERMINAL_FONT; ++i) {
            wsap_font_setting font = wsap_font_picker_setting(&ide->settings, font_kinds[i]);
            char value[32];
            wsap_font_size_format(value, sizeof(value), *font.size, *font.unit, true);
            wui_tk_button_set_text(c->fonts[i], wsap_font_family_label(font_kinds[i], *font.family));
            wui_tk_button_set_text(c->font_sizes[i], value);
        }
        select_setting(c->hinting, wsap_font_hint_style(s->font_hinting) == WUI_TK_FONT_HINT_AUTO ?
                                       WSAP_FONT_HINTING_AUTO : s->font_hinting);
        select_setting(c->antialiasing, wsap_font_aa_mode(s->font_antialiasing) == WUI_TK_FONT_AA_AUTO ?
                                            WSAP_FONT_ANTIALIASING_AUTO : s->font_antialiasing);
        sync_settings_fps(view);
        break;
    }
    case SETTINGS_EDITOR:
        wui_tk_label_set_textf(c->steps[STEP_TAB_SIZE], "%u", s->tab_size ? s->tab_size : 4u);
        wui_tk_label_set_textf(c->steps[STEP_GUIDE], "%u", s->indent_guides.line_width);
        wui_tk_label_set_textf(c->steps[STEP_ACTIVE_GUIDE], "%u", s->indent_guides.active_line_width);
        select_setting(c->line_numbers, s->line_numbers);
        select_setting(c->whitespaces, s->show_whitespaces);
        select_setting(c->vim_style, s->vim_style);
        select_setting(c->guide_colors, s->indent_guides.coloring);
        select_setting(c->guide_background, s->indent_guides.background_coloring);
        break;
    case SETTINGS_LAYOUT:
        wui_tk_label_set_textf(c->steps[STEP_LEFT_DOCK], "%.0f px", s->left_dock_width);
        wui_tk_label_set_textf(c->steps[STEP_RIGHT_DOCK], "%.0f px", s->right_dock_width);
        wui_tk_label_set_textf(c->steps[STEP_BOTTOM_DOCK], "%.0f px", s->bottom_dock_height);
        break;
    case SETTINGS_LANGUAGE:
        sync_server_rows(view);
        refresh_settings_list(view);
        break;
    case SETTINGS_SECURITY:
        refresh_settings_list(view);
        break;
    }
}

static const struct {
    const char *title;
    const char *description;
} settings_categories[SETTINGS_COUNT] = {
    { "Appearance", "Theme, icons, fonts, and display options" },
    { "Editor", "Indentation, wrapping, line numbers, and editing behavior" },
    { "Layout", "Visibility and dimensions for sidebar and bottom docks" },
    { "Language & Tools", "Language servers, Python environments, and custom toolchains" },
    { "Security", "Workspace trust permissions for tasks and local tools" },
};

static void select_settings_category(settings_view *view, settings_category cat, bool collapsed)
{
    if (view->category == cat && view->collapsed[cat] == collapsed) return;
    /* A collapsed category has no scroll range. Preserve the last expanded offset. */
    if (view->category < SETTINGS_COUNT && !view->collapsed[view->category])
        view->scroll[view->category] = wui_tk_custom_scroll_offset(view->body);
    view->category = cat;
    view->collapsed[cat] = collapsed;
    for (size_t i = 0; i < SETTINGS_COUNT; i++)
        wui_tk_widget_set_class(view->items[i], i == cat ? "ide-settings-nav-item active" :
                                                            "ide-settings-nav-item");
    wui_tk_label_set_text(view->title, settings_categories[cat].title);
    wui_tk_label_set_text(view->subtitle, settings_categories[cat].description);
    if (is_descendant(view->body, view->last_focus)) view->last_focus = view->body;
    wsap_ui_clear_children(view->body);
    view->controls = (settings_controls){0};
    build_settings_body(view);
    connect_control_focus(view->body, settings_root_event, view);
    if (!collapsed) sync_settings_controls(view);
    wui_tk_vec2i offset = {0};
    if (!collapsed) {
        float scale = wui_tk_surface_scale(wui_tk_widget_surface(view->body)).dpi_scale;
        offset = (wui_tk_vec2i){
            wui_tk_snap_px(scale, view->scroll[cat].x),
            wui_tk_snap_px(scale, view->scroll[cat].y),
        };
    }
    wui_tk_widget_set_scroll_offset(view->body, offset);
}

static bool build_settings_chrome(settings_view *view)
{
    wui_tk_widget *sidebar = wui_tk_row_new(view->root);
    if (!sidebar) return false;
    wui_tk_widget_set_class(sidebar, "ide-settings-sidebar");
    view->nav = wui_tk_column_new(sidebar);
    if (!view->nav) return false;
    wui_tk_widget_set_class(view->nav, "ide-settings-nav");
    wui_tk_label *title = wui_tk_label_new(view->nav, "Settings");
    wui_tk_widget_set_class(wui_tk_label_widget(title), "ide-settings-nav-title");
    for (size_t i = 0; i < SETTINGS_COUNT; i++) {
        wui_tk_widget *item = view->items[i] = wui_tk_row_new(view->nav);
        if (!item) return false;
        wui_tk_widget_set_tooltip(item, settings_categories[i].title);
        wui_tk_widget_set_focusable(item, true);
        wui_tk_widget_set_event_handler(item, settings_nav_event_cb, view);
        wui_tk_label_new(item, settings_categories[i].title);
    }

    /* The stack constrains wrapping to the space left after navigation. */
    wui_tk_widget *page = wui_tk_stack_new(view->root);
    if (!page) return false;
    wui_tk_widget_set_class(page, "ide-settings-page");
    wui_tk_widget *main_col = wui_tk_column_new(page);
    if (!main_col) return false;
    wui_tk_widget_set_class(main_col, "ide-settings-main");
    wui_tk_widget *hdr = wui_tk_row_new(main_col);
    if (!hdr) return false;
    wui_tk_widget_set_class(hdr, "ide-settings-hdr");
    wui_tk_widget *meta = wui_tk_column_new(hdr);
    if (!meta) return false;
    wui_tk_widget_set_class(meta, "ide-settings-hdr-meta");
    view->title = wui_tk_label_new(meta, "");
    view->subtitle = wui_tk_label_new(meta, "");
    wui_tk_widget_set_class(wui_tk_label_widget(view->title), "ide-settings-hdr-title");
    wui_tk_widget_set_class(wui_tk_label_widget(view->subtitle), "ide-settings-hdr-sub");
    wui_tk_widget *acts = wui_tk_row_new(hdr);
    if (!acts) return false;
    wui_tk_widget_set_class(acts, "ide-settings-hdr-actions");
    add_btn(acts, "Open settings.json", "ide-btn-compact", settings_dispatch, view,
            (uintptr_t)WSAP_ACT_ZED_OPEN_SETTINGS_FILE);
    add_btn(acts, "Save Settings", "ide-btn-accent", settings_save_cb, view, 0u);

    connect_control_focus(acts, settings_root_event, view);
    view->body = wui_tk_column_new(main_col);
    if (!view->body) return false;
    wui_tk_widget_set_class(view->body, "ide-settings-content");
    wui_tk_widget_set_focusable(view->body, true);
    wui_tk_widget_set_event_handler(view->body, settings_root_event, view);
    return true;
}

wui_tk_widget *wsap_panels_build_settings_view(wsap_ide *ide)
{
    panel_extra_state *ps = panel_extra_for(ide);
    if (!ps) return NULL;
    settings_view *view = calloc(1, sizeof(*view));
    if (!view) return NULL;
    view->ide = ide;
    view->category = SETTINGS_COUNT;
    view->root = wui_tk_row_new(NULL);
    if (!view->root || !build_settings_chrome(view)) {
        wui_tk_widget_destroy(view->root);
        free(view);
        return NULL;
    }
    view->owner = ps;
    view->next = ps->settings_views;
    ps->settings_views = view;
    wui_tk_widget_set_destroy_observer(view->root, destroy_settings_view, view);
    wui_tk_widget_set_event_handler(view->root, settings_root_event, view);
    wui_tk_widget_set_class(view->root, "ide-settings-root");
    select_settings_category(view, SETTINGS_APPEARANCE, false);
    return view->root;
}

void wsap_panels_show_lsp_settings(wsap_ide *ide)
{
    settings_view *view = active_settings_view(ide);
    if (view) select_settings_category(view, SETTINGS_LANGUAGE, false);
}

void wsap_panels_settings_action(wsap_ide *ide, wsap_action_id action)
{
    settings_view *view = active_settings_view(ide);
    if (!view) return;
    settings_category cat = view->category;
    switch (action) {
    case WSAP_ACT_SETTINGS_EDITOR_COLLAPSE_NAV_ENTRY:
    case WSAP_ACT_SETTINGS_EDITOR_EXPAND_NAV_ENTRY:
        select_settings_category(view, cat, action == WSAP_ACT_SETTINGS_EDITOR_COLLAPSE_NAV_ENTRY);
        wui_tk_widget_focus(view->items[cat]);
        return;
    case WSAP_ACT_SETTINGS_EDITOR_TOGGLE_FOCUS_NAV:
        wui_tk_widget_focus(wui_tk_widget_has_focus(view->items[cat]) ? view->body : view->items[cat]);
        return;
    case WSAP_ACT_SETTINGS_EDITOR_FOCUS_FIRST_NAV_ENTRY:
        cat = SETTINGS_APPEARANCE;
        break;
    case WSAP_ACT_SETTINGS_EDITOR_FOCUS_LAST_NAV_ENTRY:
        cat = SETTINGS_COUNT - 1;
        break;
    case WSAP_ACT_SETTINGS_EDITOR_FOCUS_NEXT_FILE:
    case WSAP_ACT_SETTINGS_EDITOR_FOCUS_NEXT_NAV_ENTRY:
    case WSAP_ACT_SETTINGS_EDITOR_FOCUS_NEXT_ROOT_NAV_ENTRY:
        cat = (settings_category)((cat + 1) % SETTINGS_COUNT);
        break;
    case WSAP_ACT_SETTINGS_EDITOR_FOCUS_PREVIOUS_FILE:
    case WSAP_ACT_SETTINGS_EDITOR_FOCUS_PREVIOUS_NAV_ENTRY:
    case WSAP_ACT_SETTINGS_EDITOR_FOCUS_PREVIOUS_ROOT_NAV_ENTRY:
        cat = (settings_category)((cat + SETTINGS_COUNT - 1) % SETTINGS_COUNT);
        break;
    default:
        return;
    }
    select_settings_category(view, cat, view->collapsed[cat]);
    wui_tk_widget_focus(view->items[cat]);
}

/* --- Keymap Editor view --- */

static keymap_view *active_keymap_view(const wsap_ide *ide)
{
    const wsap_tab *tab = wsap_ide_active_tab(ide);
    if (!tab || tab->kind != WSAP_ITEM_KEYMAP) return NULL;
    panel_extra_state *ps = panel_extra_for(ide);
    for (keymap_view *view = ps ? ps->keymap_views : NULL; view; view = view->next)
        if (view->root == tab->custom_root) return view;
    return NULL;
}

static void destroy_keymap_view(wui_tk_widget *widget, void *ud)
{
    (void)widget;
    keymap_view *view = ud;
    if (view->owner) {
        keymap_view **link = &view->owner->keymap_views;
        while (*link && *link != view) link = &(*link)->next;
        if (*link) *link = view->next;
    }
    free(view);
}

static void refresh_keymap_list(keymap_view *view);

static void select_keymap_row(keymap_row *row)
{
    keymap_view *view = row->view;
    wsap_ide_record_pane_focus(view->ide, view->root);
    if (view->selected == row->index) return;
    if (view->active) wui_tk_widget_set_class(view->active->widget, "ide-picker-row");
    view->selected = row->index;
    view->active = row;
    wui_tk_widget_set_class(row->widget, "ide-picker-row active");
}

static void keymap_edit_cb(wui_tk_button *btn, void *ud)
{
    keymap_row *row = ud;
    select_keymap_row(row);
    row->view->last_focus = wui_tk_button_widget(btn);
    wsap_modals_open_keybinding(row->view->ide, row->index);
}

static void keymap_delete_cb(wui_tk_button *btn, void *ud)
{
    (void)btn;
    keymap_row *row = ud;
    select_keymap_row(row);
    wsap_ide *ide = row->view->ide;
    size_t target;
    if (!wsap_keymap_update_user_binding(ide->keymap, row->index, NULL, NULL, NULL, &target)) {
        wsap_ide_show_toast(ide, "Could not remove binding", NULL);
        return;
    }
    wui_tk_widget_focus(row->view->list);
    wsap_panels_keymap_changed(ide, row->index, target);
    wsap_ide_show_toast(ide, "Removed binding", NULL);
}

static bool keymap_row_event_cb(wui_tk_widget *widget, const wui_tk_ui_event *ev, void *ud)
{
    keymap_row *row = ud;
    if (ev->kind == WUI_TK_EVENT_FOCUS_IN) {
        row->view->last_focus = widget;
        select_keymap_row(row);
        return true;
    }
    if (widget != row->widget || ev->kind != WUI_TK_EVENT_POINTER ||
        ev->data.pointer.kind != WUI_TK_POINTER_PRESS ||
        ev->data.pointer.button != WUI_TK_POINTER_BUTTON_PRIMARY) return false;
    select_keymap_row(row);
    wui_tk_widget_focus(widget);
    return true;
}

static keymap_row *add_keymap_row(keymap_view *view)
{
    keymap_row *row = calloc(1, sizeof(*row));
    if (!row) return NULL;
    row->widget = wui_tk_row_new(view->rows_box);
    if (!row->widget) {
        free(row);
        return NULL;
    }
    row->view = view;
    wui_tk_widget_set_event_handler(row->widget, keymap_row_event_cb, row);
    wui_tk_widget_set_destroy_observer(row->widget, free_ud_cb, row);
    row->keys = wui_tk_label_new(row->widget, "");
    row->action = wui_tk_label_new(row->widget, "");
    wui_tk_widget_set_class(wui_tk_label_widget(row->keys), "ide-km-key");
    wui_tk_widget_set_class(wui_tk_label_widget(row->action), "ide-km-action");
    add_svg_btn(view->ide, row->widget, "Edit Binding", WSAP_ICON_EDIT, "ide-icon-btn",
                "Edit Binding", keymap_edit_cb, row, 0);
    add_svg_btn(view->ide, row->widget, "Delete Binding", WSAP_ICON_TRASH, "ide-icon-btn",
                "Delete Binding", keymap_delete_cb, row, 0);
    connect_control_focus(row->widget, keymap_row_event_cb, row);
    return row;
}

static void refresh_keymap_list(keymap_view *view)
{
    if (is_descendant(view->rows_box, view->last_focus)) view->last_focus = view->list;
    const wsap_keymap *km = view->ide->keymap;
    size_t count = wsap_keymap_count(km);
    size_t *indices = count ? malloc(count * sizeof(*indices)) : NULL;
    if (count && !indices) {
        wui_tk_label_set_text(view->summary, "Could not list keybindings");
        wui_tk_widget_set_hidden(view->rows_box, true);
        wui_tk_widget_set_hidden(view->more, true);
        view->selected = SIZE_MAX;
        view->active = NULL;
        return;
    }
    size_t total = wsap_keymap_filter(km, wui_tk_input_text(view->filter), view->conflicts_only,
                                      indices, count);
    size_t pos = 0;
    while (pos < total && indices[pos] != view->selected) pos++;
    if (pos == total) pos = 0;
    view->selected = total ? indices[pos] : SIZE_MAX;
    if (pos >= view->limit) view->limit = (pos / WSAP_KEYMAP_BATCH + 1) * WSAP_KEYMAP_BATCH;
    size_t shown = total < view->limit ? total : view->limit;
    view->active = NULL;

    /* Row widgets are stable across typing, editing, and deletion. A row with a
     * new binding must not keep keyboard focus on the previous Delete button. */
    wui_tk_widget *focus = wui_tk_surface_focused(wui_tk_widget_surface(view->root));
    keymap_row **link = &view->rows;
    size_t i = 0;
    for (; i < shown; i++) {
        if (!*link) *link = add_keymap_row(view);
        keymap_row *row = *link;
        if (!row) break;
        if (row->index != indices[i] && is_descendant(row->widget, focus))
            wui_tk_widget_focus(view->list);
        row->index = indices[i];
        const wsap_keybinding *b = wsap_keymap_get(km, row->index);
        if (!b) {
            if (is_descendant(row->widget, focus)) wui_tk_widget_focus(view->list);
            wui_tk_widget_set_hidden(row->widget, true);
            continue;
        }
        char keys[256];
        wsap_binding_format_keys(b->strokes, b->stroke_count, keys, sizeof(keys));
        wui_tk_label_set_text(row->keys, keys);
        wui_tk_label_set_textf(row->action, "%s%s%s",
                               b->is_unbind ? "(unbind)" : (b->action_name ? b->action_name : ""),
                               b->context ? "  @ " : "", b->context ? b->context : "");
        if (i == pos) view->active = row;
        wui_tk_widget_set_class(row->widget, i == pos ? "ide-picker-row active" : "ide-picker-row");
        wui_tk_widget_set_hidden(row->widget, false);
        link = &row->next;
    }
    free(indices);
    for (keymap_row *row = *link; row; row = row->next) {
        if (is_descendant(row->widget, focus)) wui_tk_widget_focus(view->list);
        wui_tk_widget_set_hidden(row->widget, true);
    }
    if (i < shown) {
        view->selected = SIZE_MAX;
        view->active = NULL;
        wui_tk_label_set_text(view->summary, "Could not list keybindings");
    } else if (!total) {
        wui_tk_label_set_text(view->summary, km ? "No matching bindings" : "Keymap unavailable");
    } else if (shown < total) {
        wui_tk_label_set_textf(view->summary, "Showing %zu of %zu bindings", shown, total);
    } else {
        wui_tk_label_set_textf(view->summary, "%zu binding%s", total, total == 1u ? "" : "s");
    }
    wui_tk_widget_set_hidden(view->rows_box, i < shown || total == 0);
    wui_tk_widget_set_hidden(view->more, i < shown || shown >= total);
}

void wsap_panels_refresh_keymap(wsap_ide *ide)
{
    wsap_ide_cancel_chord(ide);
    panel_extra_state *ps = panel_extra_for(ide);
    if (!ps) return;
    wsap_modals_cancel_keymap_edit(ide);
    for (keymap_view *view = ps->keymap_views; view; view = view->next) {
        wui_tk_widget *focus = wui_tk_surface_focused(wui_tk_widget_surface(view->root));
        if (is_descendant(view->rows_box, focus)) wui_tk_widget_focus(view->list);
        view->selected = SIZE_MAX;
        refresh_keymap_list(view);
    }
}

void wsap_panels_keymap_changed(wsap_ide *ide, size_t previous, size_t target)
{
    wsap_ide_cancel_chord(ide);
    panel_extra_state *ps = panel_extra_for(ide);
    if (!ps) return;
    keymap_view *active = active_keymap_view(ide);
    for (keymap_view *view = ps->keymap_views; view; view = view->next) {
        bool selected = view == active || (previous != SIZE_MAX && view->selected == previous);
        if (selected) view->selected = target == SIZE_MAX ? previous : target;
        else if (target == SIZE_MAX && view->selected != SIZE_MAX && view->selected > previous)
            view->selected--;
        refresh_keymap_list(view);
        if (view == active && view->active && target != SIZE_MAX)
            wui_tk_widget_scroll_into_view(view->active->widget);
    }
}

size_t wsap_panels_keymap_selection(const wsap_ide *ide)
{
    const keymap_view *view = active_keymap_view(ide);
    return view ? view->selected : SIZE_MAX;
}

static void keymap_filter_change_cb(wui_tk_input *in, void *ud)
{
    (void)in;
    keymap_view *view = ud;
    wsap_ide_record_pane_focus(view->ide, view->root);
    view->selected = SIZE_MAX;
    view->limit = WSAP_KEYMAP_BATCH;
    refresh_keymap_list(view);
    wui_tk_widget_set_scroll_offset(view->list, (wui_tk_vec2i){0});
}

void wsap_panels_set_keymap_filter(wsap_ide *ide, const char *query)
{
    keymap_view *view = active_keymap_view(ide);
    if (!view || wui_tk_input_set_text(view->filter, query) != WUI_TK_OK) return;
    keymap_filter_change_cb(view->filter, view);
}

static void toggle_keymap_conflicts(keymap_view *view)
{
    view->conflicts_only = !view->conflicts_only;
    wui_tk_widget_set_class(view->conflicts, view->conflicts_only ? "ide-btn-accent" : "ide-btn-compact");
    keymap_filter_change_cb(view->filter, view);
}

void wsap_panels_keymap_action(wsap_ide *ide, wsap_action_id action)
{
    keymap_view *view = active_keymap_view(ide);
    if (!view) return;
    switch (action) {
    case WSAP_ACT_KEYMAP_EDITOR_TOGGLE_CONFLICT_FILTER:
        toggle_keymap_conflicts(view);
        break;
    case WSAP_ACT_KEYMAP_EDITOR_SHOW_MATCHING_KEYBINDS:
        wsap_modals_open_prompt(ide, WSAP_PROMPT_KEYBINDING_FILTER, "Filter Keybindings",
                                wui_tk_input_text(view->filter));
        break;
    case WSAP_ACT_KEYMAP_EDITOR_TOGGLE_KEYSTROKE_SEARCH:
        if (ide->modal_kind == WSAP_MODAL_KEYSTROKE) wsap_modals_close(ide);
        else wsap_modals_open(ide, WSAP_MODAL_KEYSTROKE);
        break;
    case WSAP_ACT_SEARCH_FOCUS_SEARCH:
        wui_tk_widget_focus(wui_tk_input_widget(view->filter));
        wui_tk_input_select_all(view->filter);
        break;
    default:
        break;
    }
}

static void keymap_more_cb(wui_tk_button *btn, void *ud)
{
    (void)btn;
    keymap_view *view = ud;
    wsap_ide_record_pane_focus(view->ide, view->root);
    wui_tk_widget_focus(view->list);
    view->limit += WSAP_KEYMAP_BATCH;
    refresh_keymap_list(view);
}

static void keymap_header_cb(wui_tk_button *btn, void *ud)
{
    keymap_view *view = ud;
    wsap_ide *ide = view->ide;
    wsap_ide_record_pane_focus(ide, view->root);
    wsap_action_id action = (wsap_action_id)(uintptr_t)wui_tk_button_widget(btn)->userdata;
    if (action == WSAP_ACT_KEYMAP_EDITOR_TOGGLE_CONFLICT_FILTER) toggle_keymap_conflicts(view);
    else if (action == WSAP_ACT_WORKSPACE_SAVE) {
        bool saved = wsap_ide_save_keymap(ide);
        wsap_ide_show_toast(ide, saved ? "Saved keymap.json" : "Failed to save keymap.json", NULL);
    } else wsap_dispatch_action(ide, action, NULL);
}

static bool keymap_root_event(wui_tk_widget *widget, const wui_tk_ui_event *ev, void *ud)
{
    keymap_view *view = ud;
    if (!view->owner) return false;
    if (ev->kind == WUI_TK_EVENT_FOCUS_IN) {
        wsap_ide_record_pane_focus(view->ide, view->root);
        if (widget == view->root) {
            wui_tk_widget *focus = view->last_focus;
            wui_tk_widget_focus(focus && !wui_tk_widget_is_hidden(focus) ? focus : view->list);
        } else view->last_focus = widget;
        return true;
    }
    if (widget != view->root && widget != view->list) return false;
    if (ev->kind == WUI_TK_EVENT_POINTER && ev->data.pointer.kind == WUI_TK_POINTER_PRESS &&
        ev->data.pointer.button == WUI_TK_POINTER_BUTTON_PRIMARY) {
        wui_tk_widget_focus(view->list);
        return true;
    }
    if (ev->kind != WUI_TK_EVENT_KEY || !ev->data.key.pressed ||
        ev->data.key.mods || widget != view->root) return false;
    if (ev->data.key.key == WUI_TK_UI_KEY_ENTER)
        return wsap_dispatch_action(view->ide, WSAP_ACT_KEYMAP_EDITOR_EDIT_BINDING, NULL);
    if (ev->data.key.key != WUI_TK_UI_KEY_UP && ev->data.key.key != WUI_TK_UI_KEY_DOWN)
        return false;
    keymap_row *prev = NULL;
    for (keymap_row *row = view->rows; row; row = row->next) {
        if (row == view->active) {
            keymap_row *to = ev->data.key.key == WUI_TK_UI_KEY_UP ? prev : row->next;
            if (to && !wui_tk_widget_is_hidden(to->widget)) {
                select_keymap_row(to);
                wui_tk_widget_focus(to->widget);
            }
            break;
        }
        prev = row;
    }
    return true;
}

wui_tk_widget *wsap_panels_build_keymap_view(wsap_ide *ide)
{
    panel_extra_state *ps = panel_extra_for(ide);
    if (!ps) return NULL;
    keymap_view *view = calloc(1, sizeof(*view));
    if (!view) return NULL;
    view->ide = ide;
    view->root = wui_tk_column_new(NULL);
    if (!view->root) {
        free(view);
        return NULL;
    }
    wui_tk_widget_set_destroy_observer(view->root, destroy_keymap_view, view);
    wui_tk_widget_set_event_handler(view->root, keymap_root_event, view);
    wui_tk_widget_set_class(view->root, "ide-center");
    wui_tk_widget *hdr = wui_tk_row_new(view->root);
    if (!hdr) goto failed;
    wui_tk_widget_set_class(hdr, "ide-search-bar ide-keymap-header");
    view->filter = wui_tk_input_new(hdr, "");
    if (!view->filter) goto failed;
    wui_tk_input_set_placeholder(view->filter, "Filter by key, action, or context...");
    wui_tk_input_on_change(view->filter, keymap_filter_change_cb, view);
    wui_tk_button *conflicts = add_btn(hdr, "Conflicts Only", "ide-btn-compact",
                                       keymap_header_cb, view, WSAP_ACT_KEYMAP_EDITOR_TOGGLE_CONFLICT_FILTER);
    view->conflicts = wui_tk_button_widget(conflicts);
    add_btn(hdr, "+ New Binding", "ide-btn-compact", keymap_header_cb, view,
            WSAP_ACT_KEYMAP_EDITOR_OPEN_CREATE_KEYBINDING_MODAL);
    add_btn(hdr, "Save keymap.json", "ide-btn-accent", keymap_header_cb, view, WSAP_ACT_WORKSPACE_SAVE);

    connect_control_focus(hdr, keymap_root_event, view);
    view->list = wui_tk_column_new(view->root);
    if (!view->list) goto failed;
    wui_tk_widget_set_class(view->list, "ide-scroll-list");
    wui_tk_widget_set_event_handler(view->list, keymap_root_event, view);
    wui_tk_widget_set_focusable(view->list, true);
    view->summary = wui_tk_label_new(view->list, "");
    wui_tk_widget_set_class(wui_tk_label_widget(view->summary), "ide-section-title");
    view->rows_box = wui_tk_column_new(view->list);
    if (!view->rows_box) goto failed;
    wui_tk_widget_set_class(view->rows_box, "ide-keymap-rows");
    view->more = wui_tk_button_widget(add_btn(view->list, "Show More Bindings", "ide-btn-compact",
                                             keymap_more_cb, view, 0));
    if (!view->summary || !view->more || !view->conflicts) goto failed;
    wui_tk_widget_set_event_handler(view->more, keymap_root_event, view);
    view->owner = ps;
    view->next = ps->keymap_views;
    ps->keymap_views = view;
    view->limit = WSAP_KEYMAP_BATCH;
    view->selected = SIZE_MAX;
    refresh_keymap_list(view);
    return view->root;
failed:
    wui_tk_widget_destroy(view->root);
    return NULL;
}

static void diag_tab_refresh_cb(wui_tk_button *btn, void *ud)
{
    wsap_ide_record_pane_focus(ud, wui_tk_button_widget(btn));
    wsap_ide_check_workspace(ud);
}

typedef struct diagnostics_tab {
    wsap_ide *ide;
    wui_tk_label *title;
} diagnostics_tab;

static bool diag_tab_event_cb(wui_tk_widget *widget, const wui_tk_ui_event *ev, void *ud)
{
    const diagnostics_tab *tab = ud;
    if (ev->kind == WUI_TK_EVENT_FOCUS_IN) wsap_ide_record_pane_focus(tab->ide, widget);
    return false;
}

static void refresh_diagnostics_tab(wsap_ide *ide, wui_tk_widget *root,
                                    size_t err_total, size_t wrn_total, size_t other_total)
{
    /* Keep the scroll container and header alive during asynchronous updates. */
    const diagnostics_tab *tab = root->impl.event_userdata;
    wui_tk_widget *list = root->last_child;
    wsap_ui_clear_children(list);
    wui_tk_label_set_textf(tab->title, "Project Diagnostics  —  %zu error%s, %zu warning%s%s",
                           err_total, err_total == 1u ? "" : "s",
                           wrn_total, wrn_total == 1u ? "" : "s",
                           ide->diag_refresh_paused ? "  —  Paused" : "");

    if (err_total + wrn_total + other_total == 0u) {
        add_empty_state(list, "No problems reported");
        return;
    }

    size_t total_all = err_total + wrn_total + other_total;
    size_t emitted = build_problem_list(ide, NULL, list, WSAP_MAX_DIAG_TAB_CARDS);
    if (total_all > emitted) {
        char trunc_msg[96];
        snprintf(trunc_msg, sizeof(trunc_msg),
                 "Showing first %zu of %zu diagnostics", emitted, total_all);
        wui_tk_label *tl = wui_tk_label_new(list, trunc_msg);
        if (tl) wui_tk_widget_set_class(wui_tk_label_widget(tl), "ide-row ide-row-muted");
    }
}

wui_tk_widget *wsap_panels_build_diagnostics_view(wsap_ide *ide)
{
    if (!ide) return NULL;
    wui_tk_widget *root = wui_tk_column_new(NULL);
    if (!root) return NULL;
    wui_tk_widget *hdr = wui_tk_row_new(root);
    wui_tk_label *title = hdr ? wui_tk_label_new(hdr, "") : NULL;
    wui_tk_widget *list = wui_tk_column_new(root);
    diagnostics_tab *tab = title && list ? malloc(sizeof(*tab)) : NULL;
    if (!tab) {
        wui_tk_widget_destroy(root);
        return NULL;
    }
    *tab = (diagnostics_tab){ .ide = ide, .title = title };
    wui_tk_widget_set_class(root, "ide-center");
    wui_tk_widget_set_focusable(root, true);
    wui_tk_widget_set_event_handler(root, diag_tab_event_cb, tab);
    wui_tk_widget_set_destroy_observer(root, free_ud_cb, tab);
    wui_tk_widget_set_class(hdr, "ide-search-bar");
    wui_tk_widget_set_class(wui_tk_label_widget(title), "ide-tree-title");
    add_svg_btn(ide, hdr, "Check Workspace", WSAP_ICON_REFRESH, "ide-icon-btn",
                "Check Workspace", diag_tab_refresh_cb, ide, 0u);
    wui_tk_widget_set_class(list, "ide-scroll-list");
    size_t errors, warnings, other;
    count_all_diagnostics(ide, &errors, &warnings, &other);
    refresh_diagnostics_tab(ide, root, errors, warnings, other);
    return root;
}

void wsap_panels_refresh_diagnostics(wsap_ide *ide)
{
    if (!ide) return;
    size_t errors, warnings, other;
    count_all_diagnostics(ide, &errors, &warnings, &other);
    for (wsap_pane_node *n = wsap_pane_first_leaf(ide->pane_root); n; n = wsap_pane_next_leaf(n)) {
        for (size_t i = 0; i < n->pane->tab_count; ++i) {
            wsap_tab *tab = n->pane->tabs[i];
            if (tab->kind == WSAP_ITEM_DIAGNOSTICS && tab->custom_root) {
                refresh_diagnostics_tab(ide, tab->custom_root, errors, warnings, other);
            }
        }
    }
    int dock = wsap_ide_dock_of_panel(ide, WSAP_PANEL_PROBLEMS);
    if (dock < 0) return;
    if (ide->dock_active_panel[dock] == WSAP_PANEL_PROBLEMS) {
        wsap_panels_rebuild_slot(ide, dock);
        return;
    }
    /* Refreshing a background Problems badge must leave the active panel alone. */
    wui_tk_widget *body = wsap_dock_body_for(ide, dock);
    wui_tk_widget *hdr = body ? body->first_child : NULL;
    wui_tk_widget *tab = hdr ? hdr->first_child : NULL;
    for (size_t i = 0; tab && i < ide->dock_panel_count[dock]; ++i, tab = tab->next_sibling) {
        if (ide->dock_panels[dock][i] == WSAP_PANEL_PROBLEMS) {
            set_problems_count(tab, errors + warnings + other);
            return;
        }
    }
}

/* --- Welcome view --- */

wui_tk_widget *wsap_panels_build_welcome_view(wsap_ide *ide)
{
    if (!ide) {
        return NULL;
    }
    wui_tk_widget *root = wui_tk_column_new(NULL);
    if (!root) {
        return NULL;
    }
    wui_tk_widget_set_class(root, "ide-empty-state ide-welcome");
    wui_tk_label *title = wui_tk_label_new(root, "wsap_editor");
    wui_tk_widget_set_class(wui_tk_label_widget(title), "ide-welcome-title");
    wui_tk_widget *actions = wui_tk_column_new(root);
    wui_tk_widget_set_class(actions, "ide-welcome-actions");
    add_btn(actions, "Open File", "ide-btn-accent", dispatch_btn_cb, ide,
            (uintptr_t)WSAP_ACT_WORKSPACE_OPEN_FILES);
    add_btn(actions, "Open Folder", "ide-btn-compact", dispatch_btn_cb, ide,
            (uintptr_t)WSAP_ACT_WORKSPACE_OPEN);
    add_btn(actions, "New File", "ide-btn-compact", dispatch_btn_cb, ide,
            (uintptr_t)WSAP_ACT_WORKSPACE_NEW_FILE);
    add_btn(actions, "Command Palette", "ide-btn-compact", dispatch_btn_cb, ide,
            (uintptr_t)WSAP_ACT_COMMAND_PALETTE_TOGGLE);
    add_btn(actions, "Settings", "ide-btn-compact", dispatch_btn_cb, ide,
            (uintptr_t)WSAP_ACT_ZED_OPEN_SETTINGS);
    add_btn(actions, "Keymap", "ide-btn-compact", dispatch_btn_cb, ide,
            (uintptr_t)WSAP_ACT_ZED_OPEN_KEYMAP);

    if (ide->settings.recent_project_count > 0u) {
        add_section_title(root, "Recent Projects");
        size_t limit = ide->settings.recent_project_count < 8u
            ? ide->settings.recent_project_count : 8u;
        for (size_t i = 0u; i < limit; i++) {
            const char *rp = ide->settings.recent_projects[i];
            if (!rp || !rp[0]) {
                continue;
            }
            add_btn(root, rp, "ide-row", recent_project_cb, ide, (uintptr_t)i);
        }
    }
    return root;
}

/* --- Context menus and application menu bar popups --- */

enum {
    WSAP_MENU_CLOSE_FOLDER = -100,
    WSAP_MENU_CLOSE_ALL_FOLDERS = -101,
    WSAP_MENU_ICON_PACKS = -111,
    WSAP_MENU_TERM_COPY = -300,
    WSAP_MENU_TERM_PASTE = -301,
    WSAP_MENU_TERM_SELECT_ALL = -302,
    WSAP_MENU_TERM_CLEAR = -303,
    WSAP_MENU_TERM_VI_MODE = -304,
    WSAP_MENU_PROJECT_TOGGLE_MARK = -400,
    WSAP_MENU_PROJECT_CLEAR_MARKS = -401,
};

static wsap_terminal_view *resolve_ctx_term_view(wsap_ide *ide)
{
    if (!ide || !ide->ctx_term_view) return NULL;
    for (size_t i = 0u; i < ide->dock_term_count; i++) {
        if (ide->dock_terms[i].view == ide->ctx_term_view ||
            ide->dock_terms[i].split_view == ide->ctx_term_view) {
            return ide->ctx_term_view;
        }
    }
    if (ide->dock_term_view == ide->ctx_term_view) return ide->dock_term_view;
    for (wsap_pane_node *n = wsap_pane_first_leaf(ide->pane_root);
         n; n = wsap_pane_next_leaf(n)) {
        for (size_t ti = 0u; ti < n->pane->tab_count; ti++) {
            if (n->pane->tabs[ti] && n->pane->tabs[ti]->term_view == ide->ctx_term_view) {
                return ide->ctx_term_view;
            }
        }
    }
    ide->ctx_term_view = NULL;
    return NULL;
}

static bool menu_action_cb(wui_tk_widget *source, const wui_tk_action *action, void *ud)
{
    (void)source;
    wsap_ide *ide = ud;
    if (!ide || !action) {
        return false;
    }
    if (action->kind == WUI_TK_ACTION_CLOSE) {
        ide->app_menu_active = false;
        return false;
    }
    if (action->kind != WUI_TK_ACTION_ACTIVATE) {
        return false;
    }
    if (action->id == WSAP_MENU_CLOSE_FOLDER) {
        size_t ridx = 0u;
        const wsap_project_entry *sel = ide->project
            ? wsap_project_entry_get(ide->project, ide->project_selected) : NULL;
        if (sel && sel->depth == 0u) ridx = sel->root_index;
        wsap_ide_close_folder(ide, ridx);
        return true;
    }
    if (action->id == WSAP_MENU_CLOSE_ALL_FOLDERS) {
        wsap_ide_close_all_folders(ide);
        return true;
    }
    if (action->id == WSAP_MENU_ICON_PACKS) {
        wsap_modals_open(ide, WSAP_MODAL_ICON_PACKS);
        return true;
    }
    if (action->id == WSAP_MENU_PROJECT_TOGGLE_MARK) {
        if (ide->project && wsap_project_toggle_mark(ide->project, ide->project_selected)) {
            wsap_panels_rebuild_for(ide, WSAP_PANEL_FILES);
        }
        return true;
    }
    if (action->id == WSAP_MENU_PROJECT_CLEAR_MARKS) {
        if (ide->project) {
            wsap_project_clear_marks(ide->project);
            wsap_panels_rebuild_for(ide, WSAP_PANEL_FILES);
        }
        return true;
    }
    if (action->id <= WSAP_MENU_TERM_COPY && action->id >= WSAP_MENU_TERM_VI_MODE) {
        wsap_terminal_view *tv = resolve_ctx_term_view(ide);
        if (!tv || !tv->term) return false;
        switch (action->id) {
        case WSAP_MENU_TERM_COPY:
            (void)wsap_terminal_view_copy(tv);
            return true;
        case WSAP_MENU_TERM_PASTE:
            wsap_terminal_view_request_paste(tv, false);
            return true;
        case WSAP_MENU_TERM_SELECT_ALL:
            wsap_term_select_all(tv->term);
            wui_tk_widget_invalidate_flags(&tv->widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
            return true;
        case WSAP_MENU_TERM_CLEAR:
            wsap_term_clear(tv->term);
            wui_tk_widget_invalidate_flags(&tv->widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
            return true;
        case WSAP_MENU_TERM_VI_MODE:
            wsap_term_toggle_vi_mode(tv->term);
            wui_tk_widget_invalidate_flags(&tv->widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
            return true;
        default:
            return false;
        }
    }
    if (action->id > 0 && action->id < (int32_t)WSAP_ACT_COUNT) {
        return wsap_dispatch_action(ide, (wsap_action_id)action->id, NULL);
    }
    return false;
}

bool wsap_panels_invoke_tab_menu(wsap_ide *ide, wsap_action_id id)
{
    if (!ide) return false;
    wsap_pane *pane;
    size_t idx;
    wsap_tab *tab = wsap_ide_tab_by_id(ide, ide->tab_ctx_id, &pane, &idx);
    ide->tab_ctx_id = 0;
    if (!tab) return false;
    switch (id) {
    case WSAP_ACT_PANE_CLOSE_ACTIVE_ITEM:
        wsap_ide_close_tab(ide, pane, idx, false);
        break;
    case WSAP_ACT_PANE_CLOSE_CLEAN_ITEMS:
    case WSAP_ACT_PANE_CLOSE_ALL_ITEMS:
        wsap_ide_close_items(ide, pane, id, false);
        break;
    case WSAP_ACT_PANE_MOVE_TAB_TO_PREVIOUS_SPLIT:
    case WSAP_ACT_PANE_MOVE_TAB_TO_NEXT_SPLIT:
        return wsap_ide_move_tab_to_split(ide, pane, idx, id == WSAP_ACT_PANE_MOVE_TAB_TO_PREVIOUS_SPLIT);
    case WSAP_ACT_PANE_TOGGLE_PIN_TAB:
        wsap_ide_toggle_tab_pin(ide, tab);
        break;
    case WSAP_ACT_GIT_SHOW_FILE_HISTORY: {
        const char *path = wsap_editor_git_path(tab->editor, wsap_git_workdir(ide->git));
        if (path) wsap_panels_open_history(ide, path, "");
        break;
    }
    case WSAP_ACT_WORKSPACE_COPY_FILE_LOCATION:
        wsap_dispatch_copy_file_location(ide, tab);
        break;
    case WSAP_ACT_WORKSPACE_COPY_PATH:
    case WSAP_ACT_WORKSPACE_COPY_RELATIVE_PATH:
        wsap_dispatch_copy_path(ide, tab->path, id == WSAP_ACT_WORKSPACE_COPY_RELATIVE_PATH);
        break;
    case WSAP_ACT_PROJECT_PANEL_REVEAL_IN_FILE_MANAGER:
        if (tab->path && !ide->headless) wsap_project_reveal_in_file_manager(tab->path);
        break;
    default:
        if (tab != wsap_ide_active_tab(ide) || ide->focused_dock >= 0)
            wsap_ide_activate_tab(ide, pane, idx);
        return wsap_dispatch_action(ide, id, NULL);
    }
    return true;
}

static bool tab_menu_cb(wui_tk_widget *widget, const wui_tk_action *action, void *ud)
{
    (void)widget;
    wsap_ide *ide = ud;
    if (action->kind == WUI_TK_ACTION_CLOSE) ide->tab_ctx_id = 0;
    return action->kind == WUI_TK_ACTION_ACTIVATE &&
           wsap_panels_invoke_tab_menu(ide, (wsap_action_id)action->id);
}

bool wsap_panels_invoke_project_menu(wsap_ide *ide, int32_t id)
{
    panel_extra_state *ps = panel_extra_for(ide);
    if (!ps || !ps->project_menu_path) return false;
    ptrdiff_t row = wsap_project_find_entry(ide->project, ps->project_menu_path);
    free(ps->project_menu_path);
    ps->project_menu_path = NULL;
    if (row < 0) return false;
    wsap_panels_select_project_row(ide, (size_t)row);
    if (id == WSAP_ACT_WORKSPACE_COPY_RELATIVE_PATH) {
        const wsap_project_entry *entry = wsap_project_entry_get(ide->project, ide->project_selected);
        wsap_dispatch_copy_path(ide, entry->path, true);
        return true;
    }
    return wsap_panels_invoke_menu(ide, id);
}

static bool project_menu_cb(wui_tk_widget *widget, const wui_tk_action *action, void *ud)
{
    (void)widget;
    return action->kind == WUI_TK_ACTION_ACTIVATE &&
           wsap_panels_invoke_project_menu(ud, action->id);
}

#define MENU_ITEM(lbl, act) { (lbl), NULL, (int32_t)(act), 0u, NULL }
#define MENU_SEP()          { NULL, NULL, 0, WUI_TK_LIST_ITEM_SEPARATOR, NULL }

static bool diagnostic_menu_cb(wui_tk_widget *widget, const wui_tk_action *action, void *ud)
{
    (void)widget;
    diagnostic_menu *menu = ud;
    if (action->kind == WUI_TK_ACTION_CLOSE) free(menu);
    if (action->kind != WUI_TK_ACTION_ACTIVATE) return false;
    wsap_dispatch_copy_diagnostic(menu->ide, action->id == WSAP_ACT_EDITOR_COPY_DIAGNOSTIC_LOCATION,
                                 menu->message, menu->path, menu->line, menu->column);
    return true;
}

static bool open_diagnostic_menu(wsap_ide *ide, wui_tk_widget *widget, wui_tk_vec2i pos,
                                 const char *message, const char *path, uint32_t line, uint32_t column)
{
    panel_extra_state *ps = panel_extra_for(ide);
    if (!ps) return false;
    wui_tk_menu_item items[2];
    int count = 0;
    if (message && *message)
        items[count++] = (wui_tk_menu_item)MENU_ITEM("Copy Message", WSAP_ACT_EDITOR_COPY_DIAGNOSTIC_MESSAGE);
    if (path && *path)
        items[count++] = (wui_tk_menu_item)MENU_ITEM("Copy Location", WSAP_ACT_EDITOR_COPY_DIAGNOSTIC_LOCATION);
    if (!count) return false;

    /* A diagnostic update can destroy the source row before menu activation. */
    size_t mlen = message ? strlen(message) : 0;
    size_t plen = path ? strlen(path) : 0;
    diagnostic_menu *menu = calloc(1, sizeof(*menu) + mlen + plen + 2);
    if (!menu) return false;
    menu->ide = ide;
    menu->line = line;
    menu->column = column;
    if (mlen) memcpy(menu->message, message, mlen);
    char *target = menu->message + mlen + 1;
    if (plen) memcpy(target, path, plen);
    menu->path = target;
    wui_tk_yasl_window *window = wsap_widget_window(ide, widget);
    ide->app_menu_active = false;
    if (!window) {
        free(ps->diag_menu);
        ps->diag_menu = menu;
        return true;
    }
    if (wui_tk_yasl_menu_open(window, items, count, pos, diagnostic_menu_cb, NULL, menu)) return true;
    free(menu);
    return false;
}

static void git_more_actions(wui_tk_button *btn, void *ud)
{
    wsap_ide *ide = ud;
    wui_tk_widget *anchor = wui_tk_button_widget(btn);
    wui_tk_yasl_window *window = wsap_widget_window(ide, anchor);
    if (!window) return;
    static const wui_tk_menu_item actions[] = {
        MENU_ITEM("Commit Staged Changes", WSAP_ACT_GIT_COMMIT),
        MENU_ITEM("Amend Last Commit", WSAP_ACT_GIT_AMEND),
        MENU_SEP(),
        MENU_ITEM("Switch or Create Branch", WSAP_ACT_GIT_PICKER_ACTIVATE_BRANCHES_TAB),
        MENU_ITEM("View Stashes", WSAP_ACT_GIT_PICKER_ACTIVATE_STASH_TAB),
        MENU_ITEM("Pull with Rebase", WSAP_ACT_GIT_PULL_REBASE),
    };
    wui_tk_rect2i bounds = wui_tk_widget_bounds(anchor);
    wui_tk_vec2i pos = { bounds.x, bounds.y + bounds.height };
    wui_tk_yasl_menu_open(window, actions, sizeof(actions) / sizeof(*actions), pos, menu_action_cb, NULL, ide);
}

void wsap_panels_open_editor_context_menu(wsap_ide *ide, wui_tk_vec2i pos)
{
    if (!ide || !ide->window) {
        return;
    }
    wui_tk_menu_item items[22] = {
        MENU_ITEM("Cut", WSAP_ACT_EDITOR_CUT),
        MENU_ITEM("Copy", WSAP_ACT_EDITOR_COPY),
        MENU_ITEM("Paste", WSAP_ACT_EDITOR_PASTE),
        MENU_ITEM("Select All", WSAP_ACT_EDITOR_SELECT_ALL),
        MENU_SEP(),
        MENU_ITEM("Go to Definition", WSAP_ACT_EDITOR_GO_TO_DEFINITION),
        MENU_ITEM("References", WSAP_ACT_EDITOR_FIND_ALL_REFERENCES),
        MENU_ITEM("Rename", WSAP_ACT_EDITOR_RENAME),
        MENU_ITEM("Code Actions", WSAP_ACT_EDITOR_TOGGLE_CODE_ACTIONS),
        MENU_SEP(),
        MENU_ITEM("Format Document", WSAP_ACT_EDITOR_FORMAT),
        MENU_ITEM("Toggle Comment", WSAP_ACT_EDITOR_TOGGLE_COMMENTS),
        MENU_ITEM("Toggle Breakpoint", WSAP_ACT_EDITOR_TOGGLE_BREAKPOINT),
        MENU_ITEM("Edit Breakpoint Condition", WSAP_ACT_EDITOR_EDIT_BREAKPOINT_CONDITION),
        MENU_ITEM("Edit Log Breakpoint", WSAP_ACT_EDITOR_EDIT_LOG_BREAKPOINT),
        MENU_ITEM("Toggle Fold", WSAP_ACT_EDITOR_TOGGLE_FOLD),
        MENU_ITEM("Toggle Inline Blame", WSAP_ACT_EDITOR_BLAME_HOVER),
    };
    int count = 17;
    wsap_tab *tab = wsap_ide_active_tab(ide);
    if (tab && tab->path) {
        if (wsap_editor_git_path(tab->editor, wsap_git_workdir(ide->git))) {
            items[count++] = (wui_tk_menu_item)MENU_ITEM("Open Line Commit", WSAP_ACT_GIT_OPEN_LINE_COMMIT);
            items[count++] = (wui_tk_menu_item)MENU_ITEM("Show File History", WSAP_ACT_GIT_SHOW_FILE_HISTORY);
        }
        if (tab->editor)
            items[count++] = (wui_tk_menu_item)MENU_ITEM("Copy File Location", WSAP_ACT_WORKSPACE_COPY_FILE_LOCATION);
        if (has_ext_ci(tab->path, ".md") || has_ext_ci(tab->path, ".markdown")) {
            items[count++] = (wui_tk_menu_item)MENU_SEP();
            items[count++] = (wui_tk_menu_item)MENU_ITEM("Open Preview", WSAP_ACT_MARKDOWN_OPEN_PREVIEW);
        } else if (has_ext_ci(tab->path, ".svg")) {
            items[count++] = (wui_tk_menu_item)MENU_SEP();
            items[count++] = (wui_tk_menu_item)MENU_ITEM("Open Preview", WSAP_ACT_SVG_OPEN_PREVIEW);
        }
    }
    ide->app_menu_active = false;
    if (wui_tk_yasl_menu_open(ide->window, items, count, pos, tab_menu_cb, NULL, ide))
        ide->tab_ctx_id = tab ? tab->id : 0;
}

void wsap_panels_open_project_context_menu(wsap_ide *ide, wui_tk_vec2i pos)
{
    panel_extra_state *ps = panel_extra_for(ide);
    if (!ps) return;
    const wsap_project_entry *sel = wsap_project_entry_get(ide->project, ide->project_selected);
    free(ps->project_menu_path);
    ps->project_menu_path = sel ? strdup(sel->path) : NULL;
    if (!ps->project_menu_path || !ide->window) return;
    size_t marked_count = ide->project ? wsap_project_marked_count(ide->project) : 0u;
    wui_tk_menu_item items[28] = {
        MENU_ITEM("Open", WSAP_ACT_PROJECT_PANEL_OPEN),
        MENU_SEP(),
        MENU_ITEM("New File", WSAP_ACT_PROJECT_PANEL_NEW_FILE),
        MENU_ITEM("New Directory", WSAP_ACT_PROJECT_PANEL_NEW_DIRECTORY),
        MENU_SEP(),
        MENU_ITEM("Rename", WSAP_ACT_PROJECT_PANEL_RENAME),
        MENU_ITEM("Duplicate", WSAP_ACT_PROJECT_PANEL_DUPLICATE),
        MENU_SEP(),
        MENU_ITEM("Cut", WSAP_ACT_PROJECT_PANEL_CUT),
        MENU_ITEM("Copy", WSAP_ACT_PROJECT_PANEL_COPY),
        MENU_ITEM("Paste", WSAP_ACT_PROJECT_PANEL_PASTE),
        MENU_SEP(),
        MENU_ITEM("Copy Path", WSAP_ACT_PROJECT_PANEL_COPY_PATH),
        MENU_ITEM("Copy Relative Path", WSAP_ACT_WORKSPACE_COPY_RELATIVE_PATH),
        MENU_ITEM("Reveal in File Manager", WSAP_ACT_PROJECT_PANEL_REVEAL_IN_FILE_MANAGER),
        MENU_ITEM("Search in Directory", WSAP_ACT_PROJECT_PANEL_NEW_SEARCH_IN_DIRECTORY),
        MENU_SEP(),
        MENU_ITEM((sel && sel->is_marked) ? "Unmark" : "Mark", WSAP_MENU_PROJECT_TOGGLE_MARK),
    };
    int count = 18;
    if (marked_count == 2u) {
        items[count++] = (wui_tk_menu_item)MENU_ITEM(
            "Compare Marked Files", WSAP_ACT_PROJECT_PANEL_COMPARE_MARKED_FILES);
    }
    if (marked_count > 0u) {
        items[count++] = (wui_tk_menu_item)MENU_ITEM(
            "Clear Marks", WSAP_MENU_PROJECT_CLEAR_MARKS);
    }
    items[count++] = (wui_tk_menu_item)MENU_SEP();
    items[count++] = (wui_tk_menu_item)MENU_ITEM("Trash", WSAP_ACT_PROJECT_PANEL_TRASH);
    items[count++] = (wui_tk_menu_item)MENU_ITEM("Delete", WSAP_ACT_PROJECT_PANEL_DELETE);
    if (sel && sel->depth == 0u) {
        items[count++] = (wui_tk_menu_item)MENU_SEP();
        items[count++] = (wui_tk_menu_item)MENU_ITEM("Close Folder", WSAP_MENU_CLOSE_FOLDER);
    }
    ide->app_menu_active = false;
    wui_tk_yasl_menu_open(wsap_widget_window(ide, ide->dock_left_list), items, count,
                          pos, project_menu_cb, NULL, ide);
}

void wsap_panels_open_tab_context_menu(wsap_ide *ide, size_t pane_idx,
                                       size_t tab_idx, wui_tk_vec2i pos)
{
    if (!ide) return;
    ide->tab_ctx_id = 0;
    wsap_pane *p = wsap_ide_pane_at(ide, pane_idx);
    if (!p || tab_idx >= p->tab_count) return;
    wsap_tab *t = p->tabs[tab_idx];
    wui_tk_menu_item items[18] = {
        MENU_ITEM("Close", WSAP_ACT_PANE_CLOSE_ACTIVE_ITEM),
        MENU_ITEM("Close Others", WSAP_ACT_PANE_CLOSE_OTHER_ITEMS),
        MENU_ITEM("Close to the Left", WSAP_ACT_PANE_CLOSE_ITEMS_TO_THE_LEFT),
        MENU_ITEM("Close to the Right", WSAP_ACT_PANE_CLOSE_ITEMS_TO_THE_RIGHT),
        MENU_ITEM("Close Clean", WSAP_ACT_PANE_CLOSE_CLEAN_ITEMS),
        MENU_ITEM("Close All", WSAP_ACT_PANE_CLOSE_ALL_ITEMS),
        MENU_SEP(),
        MENU_ITEM(t->pinned ? "Unpin Tab" : "Pin Tab", WSAP_ACT_PANE_TOGGLE_PIN_TAB),
        MENU_ITEM("Split Right", WSAP_ACT_PANE_SPLIT_RIGHT),
    };
    int count = 9;
    if (wsap_ide_pane_at(ide, 1)) {
        items[count++] = (wui_tk_menu_item)MENU_ITEM("Move Tab to Previous Split",
                                                     WSAP_ACT_PANE_MOVE_TAB_TO_PREVIOUS_SPLIT);
        items[count++] = (wui_tk_menu_item)MENU_ITEM("Move Tab to Next Split",
                                                     WSAP_ACT_PANE_MOVE_TAB_TO_NEXT_SPLIT);
    }
    if (t->path && t->path[0]) {
        items[count++] = (wui_tk_menu_item)MENU_SEP();
        if (wsap_editor_git_path(t->editor, wsap_git_workdir(ide->git)))
            items[count++] = (wui_tk_menu_item)MENU_ITEM("Show File History", WSAP_ACT_GIT_SHOW_FILE_HISTORY);
        if (t->editor)
            items[count++] = (wui_tk_menu_item)MENU_ITEM("Copy File Location", WSAP_ACT_WORKSPACE_COPY_FILE_LOCATION);
        items[count++] = (wui_tk_menu_item)MENU_ITEM("Copy Path", WSAP_ACT_WORKSPACE_COPY_PATH);
        items[count++] = (wui_tk_menu_item)MENU_ITEM("Copy Relative Path", WSAP_ACT_WORKSPACE_COPY_RELATIVE_PATH);
        items[count++] = (wui_tk_menu_item)MENU_ITEM("Reveal in File Manager", WSAP_ACT_PROJECT_PANEL_REVEAL_IN_FILE_MANAGER);
    }
    ide->app_menu_active = false;
    if (!ide->window || wui_tk_yasl_menu_open(ide->window, items, count, pos, tab_menu_cb, NULL, ide))
        ide->tab_ctx_id = t->id;
}

static void menu_bar_escape_cb(wui_tk_menu *menu, int32_t direction, void *ud)
{
    (void)menu;
    wsap_ide *ide = ud;
    if (!ide) {
        return;
    }
    int next = (ide->app_menu_index + (direction < 0 ? -1 : 1) + 8) % 8;
    wsap_panels_open_app_menu(ide, next);
}

void wsap_panels_open_terminal_context_menu(wsap_ide *ide,
                                            wsap_terminal_view *tv,
                                            wui_tk_vec2i pos)
{
    if (!ide || !ide->window || !tv) return;
    ide->ctx_term_view = tv;
    wui_tk_menu_item items[12] = {
        MENU_ITEM("Copy", WSAP_MENU_TERM_COPY),
        MENU_ITEM("Paste", WSAP_MENU_TERM_PASTE),
        MENU_ITEM("Select All", WSAP_MENU_TERM_SELECT_ALL),
        MENU_SEP(),
        MENU_ITEM("Clear Terminal", WSAP_MENU_TERM_CLEAR),
        MENU_ITEM((tv->term && wsap_term_is_vi_mode(tv->term))
                      ? "Exit Vi Mode" : "Toggle Vi Mode", WSAP_MENU_TERM_VI_MODE),
        MENU_SEP(),
        MENU_ITEM("New Terminal Tab", WSAP_ACT_WORKSPACE_NEW_TERMINAL),
        MENU_ITEM("Split Right", WSAP_ACT_PANE_SPLIT_RIGHT),
    };
    ide->app_menu_active = false;
    wui_tk_yasl_menu_open(wsap_widget_window(ide, &tv->widget), items, 9, pos,
                          menu_action_cb, NULL, ide);
}

static bool widget_hidden_in_tree(const wui_tk_widget *widget)
{
    for (const wui_tk_widget *cur = widget; cur; cur = cur->parent) {
        if (wui_tk_widget_is_hidden(cur)) {
            return true;
        }
    }
    return false;
}

static wui_tk_widget *app_menu_anchor(const wsap_ide *ide, int menu_index)
{
    if (menu_index >= 0 && menu_index < 8) {
        wui_tk_widget *btn = ide->menu_btns[menu_index];
        if (btn && !widget_hidden_in_tree(btn)) {
            return btn;
        }
    }
    if (ide->menu_toggle && !widget_hidden_in_tree(ide->menu_toggle)) {
        return ide->menu_toggle;
    }
    return NULL;
}

bool wsap_panels_invoke_menu(wsap_ide *ide, int32_t action_id)
{
    wui_tk_action action = { .kind = WUI_TK_ACTION_ACTIVATE, .id = action_id };
    panel_extra_state *ps = panel_extra_for(ide);
    if (ps && ps->diag_menu && (action_id == WSAP_ACT_EDITOR_COPY_DIAGNOSTIC_MESSAGE ||
                                action_id == WSAP_ACT_EDITOR_COPY_DIAGNOSTIC_LOCATION)) {
        diagnostic_menu *menu = ps->diag_menu;
        ps->diag_menu = NULL;
        bool copied = diagnostic_menu_cb(NULL, &action, menu);
        free(menu);
        return copied;
    }
    return menu_action_cb(NULL, &action, ide);
}

void wsap_panels_build_app_menu(wsap_ide *ide, int menu_index, wsap_app_menu *menu)
{
    menu->count = 0;
    size_t rc = ide->project ? wsap_project_root_count(ide->project) : 0u;
    wui_tk_menu_item *file_items = menu->items;
    int fc = 0;
    file_items[fc++] = (wui_tk_menu_item)MENU_ITEM("New File", WSAP_ACT_WORKSPACE_NEW_FILE);
    file_items[fc++] = (wui_tk_menu_item)MENU_ITEM("New Window", WSAP_ACT_WORKSPACE_NEW_WINDOW);
    file_items[fc++] = (wui_tk_menu_item)MENU_ITEM("Open File", WSAP_ACT_WORKSPACE_OPEN_FILES);
    file_items[fc++] = (wui_tk_menu_item)MENU_ITEM("Open Folder", WSAP_ACT_WORKSPACE_OPEN);
    file_items[fc++] = (wui_tk_menu_item)MENU_ITEM("Add Folder to Project", WSAP_ACT_WORKSPACE_ADD_FOLDER_TO_PROJECT);
    file_items[fc++] = (wui_tk_menu_item)MENU_ITEM("Open Recent Files", WSAP_ACT_WORKSPACE_OPEN_RECENT_FILES);
    file_items[fc++] = (wui_tk_menu_item)MENU_ITEM("Open Recent Projects", WSAP_ACT_PROJECTS_OPEN_RECENT);
    if (rc > 0u) {
        file_items[fc++] = (wui_tk_menu_item)MENU_ITEM("Close Folder", WSAP_MENU_CLOSE_FOLDER);
        if (rc > 1u) {
            file_items[fc++] = (wui_tk_menu_item)MENU_ITEM("Close All Folders", WSAP_MENU_CLOSE_ALL_FOLDERS);
        }
    }
    file_items[fc++] = (wui_tk_menu_item)MENU_SEP();
    file_items[fc++] = (wui_tk_menu_item)MENU_ITEM("Save", WSAP_ACT_WORKSPACE_SAVE);
    file_items[fc++] = (wui_tk_menu_item)MENU_ITEM("Save As", WSAP_ACT_WORKSPACE_SAVE_AS);
    file_items[fc++] = (wui_tk_menu_item)MENU_ITEM("Save Without Format", WSAP_ACT_WORKSPACE_SAVE_WITHOUT_FORMAT);
    file_items[fc++] = (wui_tk_menu_item)MENU_ITEM("Save All", WSAP_ACT_WORKSPACE_SAVE_ALL);
    file_items[fc++] = (wui_tk_menu_item)MENU_SEP();
    file_items[fc++] = (wui_tk_menu_item)MENU_ITEM("Close Tab", WSAP_ACT_PANE_CLOSE_ACTIVE_ITEM);
    file_items[fc++] = (wui_tk_menu_item)MENU_ITEM("Close Window", WSAP_ACT_WORKSPACE_CLOSE_WINDOW);
    file_items[fc++] = (wui_tk_menu_item)MENU_ITEM("Quit", WSAP_ACT_ZED_QUIT);
    static const wui_tk_menu_item edit_items[] = {
        MENU_ITEM("Undo", WSAP_ACT_EDITOR_UNDO),
        MENU_ITEM("Redo", WSAP_ACT_EDITOR_REDO),
        MENU_SEP(),
        MENU_ITEM("Cut", WSAP_ACT_EDITOR_CUT),
        MENU_ITEM("Copy", WSAP_ACT_EDITOR_COPY),
        MENU_ITEM("Paste", WSAP_ACT_EDITOR_PASTE),
        MENU_SEP(),
        MENU_ITEM("Find", WSAP_ACT_BUFFER_SEARCH_DEPLOY),
        MENU_ITEM("Replace", WSAP_ACT_BUFFER_SEARCH_DEPLOY_REPLACE),
        MENU_ITEM("Find in Project", WSAP_ACT_PANE_DEPLOY_SEARCH),
        MENU_ITEM("Open Search Results in Editor Tab", WSAP_ACT_PROJECT_SEARCH_SEARCH_IN_NEW),
#ifdef WSAP_HAS_PCRE2
        MENU_ITEM("Find TODO and FIXME", WSAP_ACT_PROJECT_SEARCH_FIND_TODO_AND_FIXME),
#endif
        MENU_SEP(),
        MENU_ITEM("Toggle Comment", WSAP_ACT_EDITOR_TOGGLE_COMMENTS),
        MENU_ITEM("Toggle Block Comment", WSAP_ACT_EDITOR_TOGGLE_BLOCK_COMMENTS),
        MENU_ITEM("Format Document", WSAP_ACT_EDITOR_FORMAT),
    };
    static const wui_tk_menu_item sel_items[] = {
        MENU_ITEM("Select All", WSAP_ACT_EDITOR_SELECT_ALL),
        MENU_ITEM("Select Line", WSAP_ACT_EDITOR_SELECT_LINE),
        MENU_ITEM("Expand Selection", WSAP_ACT_EDITOR_SELECT_LARGER_SYNTAX_NODE),
        MENU_ITEM("Shrink Selection", WSAP_ACT_EDITOR_SELECT_SMALLER_SYNTAX_NODE),
        MENU_SEP(),
        MENU_ITEM("Add Cursor Above", WSAP_ACT_EDITOR_ADD_SELECTION_ABOVE),
        MENU_ITEM("Add Cursor Below", WSAP_ACT_EDITOR_ADD_SELECTION_BELOW),
        MENU_ITEM("Select Next Match", WSAP_ACT_EDITOR_SELECT_NEXT),
        MENU_ITEM("Select All Matches", WSAP_ACT_EDITOR_SELECT_ALL_MATCHES),
        MENU_SEP(),
        MENU_ITEM("Move Line Up", WSAP_ACT_EDITOR_MOVE_LINE_UP),
        MENU_ITEM("Move Line Down", WSAP_ACT_EDITOR_MOVE_LINE_DOWN),
        MENU_ITEM("Duplicate Line Down", WSAP_ACT_EDITOR_DUPLICATE_LINE_DOWN),
        MENU_ITEM("Join Lines", WSAP_ACT_EDITOR_JOIN_LINES),
        MENU_ITEM("Sort Lines Ascending", WSAP_ACT_EDITOR_SORT_LINES_ASCENDING),
        MENU_ITEM("Sort Lines Descending", WSAP_ACT_EDITOR_SORT_LINES_DESCENDING),
        MENU_ITEM("Remove Duplicate Lines", WSAP_ACT_EDITOR_REMOVE_DUPLICATE_LINES),
    };
    static const wui_tk_menu_item view_items[] = {
        MENU_ITEM("Command Palette", WSAP_ACT_COMMAND_PALETTE_TOGGLE),
        MENU_SEP(),
        MENU_ITEM("Toggle Left Dock", WSAP_ACT_WORKSPACE_TOGGLE_LEFT_DOCK),
        MENU_ITEM("Toggle Right Dock", WSAP_ACT_WORKSPACE_TOGGLE_RIGHT_DOCK),
        MENU_ITEM("Toggle Bottom Dock", WSAP_ACT_WORKSPACE_TOGGLE_BOTTOM_DOCK),
        MENU_ITEM("Toggle Zoom", WSAP_ACT_WORKSPACE_TOGGLE_ZOOM),
        MENU_SEP(),
        MENU_ITEM("Split Right", WSAP_ACT_PANE_SPLIT_RIGHT),
        MENU_ITEM("Split Down", WSAP_ACT_PANE_SPLIT_DOWN),
        MENU_ITEM("Move Tab to Previous Split", WSAP_ACT_PANE_MOVE_TAB_TO_PREVIOUS_SPLIT),
        MENU_ITEM("Move Tab to Next Split", WSAP_ACT_PANE_MOVE_TAB_TO_NEXT_SPLIT),
        MENU_SEP(),
        MENU_ITEM("Toggle Soft Wrap", WSAP_ACT_EDITOR_TOGGLE_SOFT_WRAP),
        MENU_ITEM("Toggle Line Numbers", WSAP_ACT_EDITOR_TOGGLE_LINE_NUMBERS),
        MENU_ITEM("Toggle Inlay Hints", WSAP_ACT_EDITOR_TOGGLE_INLAY_HINTS),
        MENU_SEP(),
        MENU_ITEM("Zoom In", WSAP_ACT_ZED_INCREASE_BUFFER_FONT_SIZE),
        MENU_ITEM("Zoom Out", WSAP_ACT_ZED_DECREASE_BUFFER_FONT_SIZE),
        MENU_ITEM("Reset Zoom", WSAP_ACT_ZED_RESET_BUFFER_FONT_SIZE),
        MENU_SEP(),
        MENU_ITEM("Toggle Light / Dark", WSAP_ACT_THEME_TOGGLE_MODE),
        MENU_ITEM("Theme Selector", WSAP_ACT_THEME_SELECTOR_TOGGLE),
        MENU_ITEM("Icon Pack...", WSAP_MENU_ICON_PACKS),
        MENU_ITEM("Toggle Full Screen", WSAP_ACT_ZED_TOGGLE_FULL_SCREEN),
    };
    static const wui_tk_menu_item go_items[] = {
        MENU_ITEM("Back", WSAP_ACT_PANE_GO_BACK),
        MENU_ITEM("Forward", WSAP_ACT_PANE_GO_FORWARD),
        MENU_ITEM("Previous Tab", WSAP_ACT_PANE_ACTIVATE_PREVIOUS_ITEM),
        MENU_ITEM("Next Tab", WSAP_ACT_PANE_ACTIVATE_NEXT_ITEM),
        MENU_SEP(),
        MENU_ITEM("Go to File", WSAP_ACT_FILE_FINDER_TOGGLE),
        MENU_ITEM("Go to Line", WSAP_ACT_GO_TO_LINE_TOGGLE),
        MENU_ITEM("Go to Symbol", WSAP_ACT_OUTLINE_TOGGLE),
        MENU_ITEM("Project Symbols", WSAP_ACT_PROJECT_SYMBOLS_TOGGLE),
        MENU_SEP(),
        MENU_ITEM("Go to Definition", WSAP_ACT_EDITOR_GO_TO_DEFINITION),
        MENU_ITEM("Go to Declaration", WSAP_ACT_EDITOR_GO_TO_DECLARATION),
        MENU_ITEM("Go to Type Definition", WSAP_ACT_EDITOR_GO_TO_TYPE_DEFINITION),
        MENU_ITEM("Go to Implementation", WSAP_ACT_EDITOR_GO_TO_IMPLEMENTATION),
        MENU_ITEM("Find References", WSAP_ACT_EDITOR_FIND_ALL_REFERENCES),
        MENU_SEP(),
        MENU_ITEM("Next Diagnostic", WSAP_ACT_EDITOR_GO_TO_DIAGNOSTIC),
        MENU_ITEM("Previous Diagnostic", WSAP_ACT_EDITOR_GO_TO_PREVIOUS_DIAGNOSTIC),
        MENU_ITEM("Next Change", WSAP_ACT_EDITOR_GO_TO_NEXT_CHANGE),
        MENU_ITEM("Previous Change", WSAP_ACT_EDITOR_GO_TO_PREVIOUS_CHANGE),
    };
    static const wui_tk_menu_item debug_items[] = {
        MENU_ITEM("Start Debugging", WSAP_ACT_DEBUGGER_START),
        MENU_ITEM("Choose Program or Test...", WSAP_ACT_NEW_PROCESS_MODAL_ACTIVATE_DEBUG_TAB),
        MENU_ITEM("Continue", WSAP_ACT_DEBUGGER_CONTINUE),
        MENU_ITEM("Pause", WSAP_ACT_DEBUGGER_PAUSE),
        MENU_ITEM("Step Over", WSAP_ACT_DEBUGGER_STEP_OVER),
        MENU_ITEM("Step Into", WSAP_ACT_DEBUGGER_STEP_INTO),
        MENU_ITEM("Step Out", WSAP_ACT_DEBUGGER_STEP_OUT),
        MENU_ITEM("Restart", WSAP_ACT_DEBUGGER_RERUN),
        MENU_ITEM("Stop", WSAP_ACT_DEBUGGER_STOP),
        MENU_SEP(),
        MENU_ITEM("Toggle Breakpoint", WSAP_ACT_EDITOR_TOGGLE_BREAKPOINT),
        MENU_ITEM("Edit Breakpoint Condition", WSAP_ACT_EDITOR_EDIT_BREAKPOINT_CONDITION),
        MENU_ITEM("Edit Log Breakpoint", WSAP_ACT_EDITOR_EDIT_LOG_BREAKPOINT),
        MENU_ITEM("Toggle Debug Panel", WSAP_ACT_DEBUG_PANEL_TOGGLE_FOCUS),
        MENU_ITEM("Add Watch", WSAP_ACT_VARIABLE_LIST_ADD_WATCH),
        MENU_ITEM("Switch Thread", WSAP_ACT_DEBUGGER_TOGGLE_THREAD_PICKER),
        MENU_ITEM("Switch Session", WSAP_ACT_DEBUGGER_TOGGLE_SESSION_PICKER),
        MENU_SEP(),
        MENU_ITEM("Run Python File", WSAP_ACT_PYTHON_RUN_FILE),
        MENU_ITEM("Run Selection or Line in Python Console", WSAP_ACT_PYTHON_RUN_SELECTION),
        MENU_ITEM("Show Python Console", WSAP_ACT_PYTHON_SHOW_CONSOLE),
        MENU_ITEM("Debug Python File", WSAP_ACT_PYTHON_DEBUG_FILE),
        MENU_ITEM("Select Python Interpreter", WSAP_ACT_PYTHON_SELECT_INTERPRETER),
        MENU_SEP(),
        MENU_ITEM("Show Tests", WSAP_ACT_PYTHON_SHOW_TESTS),
        MENU_ITEM("Discover Tests", WSAP_ACT_PYTHON_DISCOVER_TESTS),
        MENU_ITEM("Run Tests in File", WSAP_ACT_PYTHON_RUN_TESTS_IN_FILE),
        MENU_ITEM("Run Test at Cursor", WSAP_ACT_PYTHON_RUN_TEST_AT_CURSOR),
        MENU_ITEM("Debug Test at Cursor", WSAP_ACT_PYTHON_DEBUG_TEST_AT_CURSOR),
        MENU_ITEM("Rerun Failed Tests", WSAP_ACT_PYTHON_RERUN_FAILED_TESTS),
        MENU_ITEM("Stop Tests", WSAP_ACT_PYTHON_STOP_TESTS),
    };
    static const wui_tk_menu_item term_items[] = {
        MENU_ITEM("Toggle Terminal Panel", WSAP_ACT_TERMINAL_PANEL_TOGGLE),
        MENU_ITEM("New Terminal Tab", WSAP_ACT_WORKSPACE_NEW_TERMINAL),
        MENU_ITEM("Clear Terminal", WSAP_ACT_TERMINAL_CLEAR),
        MENU_ITEM("Toggle Vi Mode", WSAP_ACT_TERMINAL_TOGGLE_VI_MODE),
        MENU_SEP(),
        MENU_ITEM("Run Task", WSAP_ACT_TASK_SPAWN),
        MENU_ITEM("Rerun Last Task", WSAP_ACT_TASK_RERUN),
    };
    static const wui_tk_menu_item help_items[] = {
        MENU_ITEM("Command Palette", WSAP_ACT_COMMAND_PALETTE_TOGGLE),
        MENU_ITEM("Open Settings", WSAP_ACT_ZED_OPEN_SETTINGS),
        MENU_ITEM("Open settings.json", WSAP_ACT_ZED_OPEN_SETTINGS_FILE),
        MENU_ITEM("Open Keymap", WSAP_ACT_ZED_OPEN_KEYMAP),
        MENU_ITEM("Open keymap.json", WSAP_ACT_ZED_OPEN_KEYMAP_FILE),
        MENU_SEP(),
        MENU_ITEM("Toggle FPS Overlay", WSAP_ACT_DEV_TOGGLE_FPS_OVERLAY),
        MENU_ITEM("Toggle Inspector", WSAP_ACT_DEV_TOGGLE_INSPECTOR),
        MENU_SEP(),
        MENU_ITEM("Start Performance Recording", WSAP_ACT_DEV_START_PERFORMANCE_RECORDING),
        MENU_ITEM("Stop and Save Performance Recording...", WSAP_ACT_DEV_STOP_AND_SAVE_PERFORMANCE_RECORDING),
        MENU_ITEM("Discard Performance Recording...", WSAP_ACT_DEV_DISCARD_PERFORMANCE_RECORDING),
    };

    const wui_tk_menu_item *items = NULL;
    int count = 0;
    switch (menu_index) {
    case 0: items = file_items;  count = fc; break;
    case 1: items = edit_items;  count = (int)(sizeof(edit_items) / sizeof(edit_items[0])); break;
    case 2: items = sel_items;   count = (int)(sizeof(sel_items) / sizeof(sel_items[0])); break;
    case 3: items = view_items;  count = (int)(sizeof(view_items) / sizeof(view_items[0])); break;
    case 4: items = go_items;    count = (int)(sizeof(go_items) / sizeof(go_items[0])); break;
    case 5: items = debug_items; count = (int)(sizeof(debug_items) / sizeof(debug_items[0])); break;
    case 6: items = term_items;  count = (int)(sizeof(term_items) / sizeof(term_items[0])); break;
    case 7: items = help_items;  count = (int)(sizeof(help_items) / sizeof(help_items[0])); break;
    default: return;
    }

    if ((size_t)count > sizeof(menu->items) / sizeof(menu->items[0])) return;
    if (items != menu->items) memcpy(menu->items, items, (size_t)count * sizeof(*items));
    if (items == help_items) {
        for (int i = 0; i < count; ++i) {
            wui_tk_menu_item *entry = &menu->items[i];
            if (!wsap_recording_action_enabled(ide, (wsap_action_id)entry->action))
                entry->flags |= WUI_TK_LIST_ITEM_DISABLED;
        }
    }
    menu->count = count;
}

void wsap_panels_open_app_menu(wsap_ide *ide, int menu_index)
{
    if (!ide || !ide->window || menu_index < 0 || menu_index >= WSAP_APP_MENU_COUNT) return;
    ide->app_menu_index = menu_index;
#ifdef __APPLE__
    if (ide->native_menu) {
        wsap_macos_menu_open(ide, menu_index);
        return;
    }
#endif
    wsap_app_menu menu;
    wsap_panels_build_app_menu(ide, menu_index, &menu);
    wui_tk_vec2i pos = { 12 + menu_index * 52, 32 };
    wui_tk_widget *anchor = app_menu_anchor(ide, menu_index);
    if (anchor) {
        wui_tk_rect2i b = wui_tk_widget_bounds(anchor);
        if (b.width > 0 && b.height > 0) {
            pos = (wui_tk_vec2i){ b.x, b.y + b.height };
        }
    }
    if (wui_tk_yasl_menu_open(ide->window, menu.items, menu.count, pos, menu_action_cb, NULL, ide)) {
        ide->app_menu_active = true;
        wui_tk_yasl_menu_set_escape(ide->window, menu_bar_escape_cb, ide);
    }
}

#undef MENU_ITEM
#undef MENU_SEP
