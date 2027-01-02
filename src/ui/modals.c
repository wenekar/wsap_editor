#define _POSIX_C_SOURCE 200809L

#include "ui/modals.h"
#include "ui/debug.h"
#include "ui/font/picker.h"
#include "platform/path.h"
#include "ui/scrollbar.h"

#ifdef _WIN32
#include "ide/watcher.h"
#include "platform/win32/utf.h"
#include <unistd.h>
#endif
#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include "platform/clock.h"
#include <yyjson.h>

#include <wui_tk/color.h>
#include <wui_tk/custom.h>
#include <wui_tk/widget_text.h>

#include "editor/annotations.h"
#include "editor/document.h"
#include "editor/encoding.h"
#include "editor/multicursor.h"
#include "editor/syntax.h"
#include "editor/text.h"
#include "ide/actions.h"
#include "ide/debug/dap.h"
#include "ide/git.h"
#include "ide/debug/js.h"
#include "ide/keymap.h"
#include "ide/python/python.h"
#include "ide/lsp/lsp.h"
#include "ide/project.h"
#include "ide/search.h"
#include "ide/settings.h"
#include "ide/snippets.h"
#include "ide/symbol_index.h"
#include "ide/task/tasks.h"
#include "ui/dispatch.h"
#include "ui/docking/docking.h"
#include "ui/panels.h"
#include "ui/recording/controls.h"
#include "ui/review.h"
#include "ui/symbol_picker.h"
#include "ui/theme/theme.h"
#include "ui/theme/catalog.h"

#define THEME_SEARCH_COMMAND "__search_web_themes__"
#define THEME_SEARCH_LABEL "Search Themes on Web..."
#define TOOL_COMMAND "__toggle_tool__"
#define GROUP_COMMAND "__toggle_group__"
#define TOP_DOCK_COMMAND "__toggle_top_dock__"
#define RESET_DOCKS_COMMAND "__reset_docks__"

#define WSAP_MODAL_MAX_FILES 16384u
#define WSAP_MODAL_MAX_OUTLINE_SYMBOLS 32768u
#define WSAP_FILE_CACHE_TTL_MS 5000u
#define WSAP_PICKER_HL_CACHE_SIZE 64u

static void picker_clear(wsap_ide *ide);
static void picker_mark_items_changed(wsap_ide *ide);
static void cancel_symbol_scan_if_active(wsap_ide *ide);
static void file_cache_invalidate(wsap_ide *ide);

typedef struct wsap_picker_mask {
    uint64_t label;
    uint64_t detail;
} wsap_picker_mask;

typedef struct wsap_picker_hl_slot {
    const char *label_ptr;
    uint64_t query_gen;
    uint32_t match_pos[64];
    uint8_t match_count;
    bool valid;
} wsap_picker_hl_slot;

typedef struct wsap_picker_list {
    wui_tk_widget widget;
    wsap_ide *ide;
    float scroll_y;
    wsap_scrollbar scrollbar;
    ptrdiff_t hovered;
    bool follow_selection;
    uint32_t hl_replace_toggle;
    wsap_picker_hl_slot hl_cache[WSAP_PICKER_HL_CACHE_SIZE];
} wsap_picker_list;

typedef enum wsap_km_form_mode {
    WSAP_KM_MODE_NONE = 0,
    WSAP_KM_MODE_CREATE,
    WSAP_KM_MODE_EDIT,
} wsap_km_form_mode;

typedef struct wsap_modal_extra {
    wsap_ide *ide;

    /* Per-modal-session mode state (cleared on close/open). */
    bool confirm_active;
    struct wsap_review *review;
    bool confirm_is_dirty;
    char confirm_title[128];
    char confirm_msg[PATH_MAX + 128];
    char confirm_label[64];
    wsap_dirty_cb dirty_cb;
    void *dirty_ud;
    void (*action_cb)(void *ud);
    void *action_ud;
    struct wsap_removal *removal;
    bool return_git_row;
    char *branch_query;
    size_t branch_selection;
    char *project_path;
    uint64_t project_device;
    uint64_t project_inode;
    bool project_bound;
    char *long_prompt;

    wsap_km_form_mode km_mode;
    size_t km_edit_index;
    char km_keys_draft[256];
    char km_action_draft[128];
    char km_context_draft[256];

    bool text_prompt_active;
    char text_prompt_placeholder[128];
    wsap_prompt_text_cb text_prompt_cb;
    void *text_prompt_ud;

    bool char_palette_active;
    bool force_char_target_term;
    uint64_t target_tab_id;
    uint64_t target_revision;
    wsap_terminal_view *char_target_tv;

    bool snippet_picker_active;
    wsap_snippet_list snippet_items;

    wsap_theme_job *theme_job;
    const wsap_theme_response *theme_response;
    bool extensions_active;

    char lsp_args_payload[64];

    /* Retained widget handles inside ide->modal_list (cleared only when modal_list is cleared). */
    wui_tk_widget *confirm_primary_btn;
    wui_tk_widget *confirm_discard_btn;
    wui_tk_widget *confirm_cancel_btn;
    wui_tk_input *km_keys_in;
    wui_tk_input *km_action_in;
    wui_tk_input *km_context_in;
    wui_tk_label *km_conflict_lbl;
    wui_tk_widget *km_cancel_btn;
    wui_tk_widget *km_save_btn;
    wui_tk_widget *ext_switch_btn;
    wui_tk_widget *ext_snippets_btn;
    wui_tk_widget *ext_install_vsix_btn;
    wui_tk_widget *ext_close_btn;

    bool picker_ui_mounted;
    wsap_modal_kind picker_ui_kind;
    wui_tk_label *picker_status_lbl;
    wui_tk_label *lsp_focus_hint;
    wui_tk_widget *lsp_args_row;
    wui_tk_input *lsp_args_input;
    wui_tk_widget *np_tabs_row;
    wui_tk_button *np_tab_btns[4];
    wsap_picker_list *picker_list;
    wsap_font_picker *font_picker;
    wui_tk_widget *symbol_preview;
    wui_tk_button *preview_button;
    wui_tk_button *split_button, *edit_button, *apply_font;

    /* Persistent incremental scoring & bitmask state (survives across refreshes). */
    uint64_t items_gen;
    uint64_t scored_items_gen;
    uint64_t query_gen;
    char scored_query[256];
    size_t matched_count;
    bool items_order_dirty;
    /* The File Finder list ends with a "Create File" row. While it is hidden, it
     * lies outside the matches of scored_query. */
    bool create_row, create_row_hidden;
    /* Project Symbols keeps the rows of shown_symbol_query until the worker
     * has rows for the current query. */
    char shown_symbol_query[256];
    bool symbols_stale;
    uint64_t symbols_stale_ns;
    bool symbols_answered;
    bool confirm_symbol; /* Enter was pressed while the rows were stale. */
    wsap_picker_mask *item_masks;
    size_t item_masks_count;
    size_t item_masks_cap;
    wsap_picker_entry *tracked_items_ptr;
    size_t tracked_items_count;

    /* Persistent File Finder (Cmd+P) walked file list cache. */
    char **cached_files;
    size_t cached_file_count;
    uint64_t cached_root_sig;
    bool cached_include_ignored;
    uint64_t cached_time_ms;
    bool cached_files_valid;
} wsap_modal_extra;

static wsap_modal_extra *modal_extra_get(const wsap_ide *ide)
{
    return ide ? ide->modal_state : NULL;
}

static wsap_modal_extra *modal_extra_ensure(wsap_ide *ide)
{
    if (!ide) return NULL;
    if (!ide->modal_state) {
        ide->modal_state = calloc(1u, sizeof(*ide->modal_state));
        if (ide->modal_state) ide->modal_state->ide = ide;
    }
    return ide->modal_state;
}

static void modal_extra_clear_widgets(wsap_modal_extra *ex)
{
    if (!ex) return;
    ex->confirm_primary_btn = NULL;
    ex->confirm_discard_btn = NULL;
    ex->confirm_cancel_btn = NULL;
    ex->km_keys_in = NULL;
    ex->km_action_in = NULL;
    ex->km_context_in = NULL;
    ex->km_conflict_lbl = NULL;
    ex->km_cancel_btn = NULL;
    ex->km_save_btn = NULL;
    ex->ext_switch_btn = NULL;
    ex->ext_snippets_btn = NULL;
    ex->ext_install_vsix_btn = NULL;
    ex->ext_close_btn = NULL;
    ex->picker_ui_mounted = false;
    ex->picker_ui_kind = WSAP_MODAL_NONE;
    ex->picker_status_lbl = NULL;
    ex->lsp_focus_hint = NULL;
    ex->lsp_args_row = NULL;
    ex->lsp_args_input = NULL;
    ex->np_tabs_row = NULL;
    for (size_t i = 0u; i < 4u; i++) ex->np_tab_btns[i] = NULL;
    ex->picker_list = NULL;
    ex->symbol_preview = NULL;
    ex->font_picker = NULL;
    ex->preview_button = NULL;
    ex->split_button = ex->edit_button = ex->apply_font = NULL;
}

static void modal_extra_reset_state(wsap_modal_extra *ex)
{
    if (!ex) return;
    wsap_ide *ide = ex->ide;
    /* A picker reopened before the closing animation ends needs a fresh draft. */
    if (ex->font_picker) ex->picker_ui_mounted = false;
    wsap_theme_job_release(ex->theme_job);
    ex->theme_job = NULL;
    ex->theme_response = NULL;
    wsap_snippet_list_free(&ex->snippet_items);
    wsap_review_finish(ex->review, false);
    ex->review = NULL;
    ex->confirm_active = false;
    ex->confirm_is_dirty = false;
    ex->confirm_title[0] = '\0';
    ex->confirm_msg[0] = '\0';
    ex->confirm_label[0] = '\0';
    ex->dirty_cb = NULL;
    ex->dirty_ud = NULL;
    ex->action_cb = NULL;
    ex->action_ud = NULL;
    wsap_removal_destroy(ex->removal);
    ex->removal = NULL;
    ex->return_git_row = false;
    free(ex->branch_query);
    ex->branch_query = NULL;
    free(ex->project_path);
    ex->project_path = NULL;
    ex->project_bound = false;
    free(ex->long_prompt);
    ex->long_prompt = NULL;
    ex->km_mode = WSAP_KM_MODE_NONE;
    ex->km_edit_index = 0u;
    ex->km_keys_draft[0] = '\0';
    ex->km_action_draft[0] = '\0';
    ex->km_context_draft[0] = '\0';
    ex->text_prompt_active = false;
    ex->text_prompt_placeholder[0] = '\0';
    ex->text_prompt_cb = NULL;
    ex->text_prompt_ud = NULL;
    ex->char_palette_active = false;
    ex->force_char_target_term = false;
    ex->target_tab_id = ex->target_revision = 0;
    ex->char_target_tv = NULL;
    ex->snippet_picker_active = false;
    ex->extensions_active = false;
    ex->shown_symbol_query[0] = '\0';
    ex->symbols_stale = ex->symbols_answered = ex->confirm_symbol = false;
    ex->lsp_args_payload[0] = '\0';
    if (ide) {
        ide->lsp_args_focused = false;
        ide->lsp_args_query[0] = '\0';
    }
}

static void modal_prepare_open(wsap_ide *ide, wsap_modal_extra *ex)
{
    /* A replacement dialog dismisses an unresolved save or close prompt. */
    if (ide->prompt_kind == WSAP_PROMPT_SAVE_AS ||
        ide->prompt_kind == WSAP_PROMPT_SAVE_RECORDING ||
        (ex && ex->confirm_active && ex->dirty_cb))
        wsap_modals_close(ide);
    else
        modal_extra_reset_state(ex);
    wsap_tab *tab = wsap_ide_active_tab(ide);
    if (ex && tab) {
        ex->target_tab_id = tab->id;
        if (tab->editor) ex->target_revision = editor_document_revision(tab->editor->doc);
    }
}

static void modal_extra_destroy(wsap_modal_extra *ex)
{
    if (!ex) return;
    modal_extra_reset_state(ex);
    modal_extra_clear_widgets(ex);
    free(ex->item_masks);
    ex->item_masks = NULL;
    ex->item_masks_count = 0u;
    ex->item_masks_cap = 0u;
    if (ex->cached_files) {
        wsap_project_free_file_list(ex->cached_files, ex->cached_file_count);
        ex->cached_files = NULL;
        ex->cached_file_count = 0u;
    }
    ex->cached_files_valid = false;
    free(ex);
}

static void set_modal_input_hidden(wsap_ide *ide, bool hidden)
{
    if (ide && ide->modal_input) {
        wui_tk_widget_set_hidden(wui_tk_input_widget(ide->modal_input), hidden);
    }
}

static void trim_inplace(char *s)
{
    if (!s) return;
    size_t len = strlen(s);
    size_t start = 0u;
    while (start < len && isspace((unsigned char)s[start])) start++;
    while (len > start && isspace((unsigned char)s[len - 1u])) len--;
    if (start > 0u) memmove(s, s + start, len - start);
    s[len - start] = '\0';
}

static bool keymap_has_conflict_for(const wsap_keymap *km,
                                    const char *keys,
                                    const char *context,
                                    bool has_ignore,
                                    size_t ignore_idx,
                                    char *out_action,
                                    size_t out_cap)
{
    if (out_action && out_cap > 0u) out_action[0] = '\0';
    if (!km || !keys || !keys[0]) return false;
    wsap_keystroke strokes[WSAP_KEYMAP_MAX_CHORD];
    size_t scount = 0u;
    if (!wsap_chord_parse(keys, strokes, &scount) || scount == 0u) return false;
    const char *ctx = context ? context : "";
    size_t total = wsap_keymap_count(km);
    for (size_t i = 0u; i < total; i++) {
        if (has_ignore && i == ignore_idx) continue;
        const wsap_keybinding *kb = wsap_keymap_get(km, i);
        if (!kb || !kb->is_user || kb->is_unbind || kb->stroke_count != scount) continue;
        const char *kb_ctx = kb->context ? kb->context : "";
        if (strcmp(kb_ctx, ctx) != 0) continue;
        bool same = true;
        for (size_t j = 0u; j < scount; j++) {
            if (!wsap_keystroke_equal(&kb->strokes[j], &strokes[j])) {
                same = false;
                break;
            }
        }
        if (same) {
            if (out_action && out_cap > 0u) {
                snprintf(out_action, out_cap, "%s",
                         kb->action_name ? kb->action_name : "(unbind)");
            }
            return true;
        }
    }
    return false;
}

static void km_update_conflict_label(wsap_ide *ide)
{
    wsap_modal_extra *ex = modal_extra_get(ide);
    if (!ex || !ex->km_conflict_lbl) return;
    char keys[sizeof(ex->km_keys_draft)];
    char ctx[sizeof(ex->km_context_draft)];
    snprintf(keys, sizeof(keys), "%s", ex->km_keys_draft);
    snprintf(ctx, sizeof(ctx), "%s", ex->km_context_draft);
    trim_inplace(keys);
    trim_inplace(ctx);

    if (!keys[0]) {
        wui_tk_label_set_text(ex->km_conflict_lbl, "Enter a chord such as ctrl-shift-k or ctrl-k ctrl-s");
        return;
    }
    wsap_keystroke parsed[WSAP_KEYMAP_MAX_CHORD];
    size_t scount = 0u;
    if (!wsap_chord_parse(keys, parsed, &scount) || scount == 0u) {
        wui_tk_label_set_text(ex->km_conflict_lbl, "Unrecognized key chord");
        return;
    }
    char existing_act[128];
    if (keymap_has_conflict_for(ide->keymap, keys, ctx,
                                ex->km_mode == WSAP_KM_MODE_EDIT,
                                ex->km_edit_index,
                                existing_act, sizeof(existing_act))) {
        char msg[224];
        snprintf(msg, sizeof(msg), "Conflict: already bound to %s", existing_act);
        wui_tk_label_set_text(ex->km_conflict_lbl, msg);
        return;
    }
    wui_tk_label_set_text(ex->km_conflict_lbl, "No conflicts in this context");
}

static bool km_form_submit(wsap_ide *ide)
{
    wsap_modal_extra *ex = modal_extra_get(ide);
    if (!ex || ex->km_mode == WSAP_KM_MODE_NONE || !ide->keymap) return false;
    if ((ex->km_keys_in && strlen(wui_tk_input_text(ex->km_keys_in)) >= sizeof(ex->km_keys_draft)) ||
        (ex->km_action_in && strlen(wui_tk_input_text(ex->km_action_in)) >= sizeof(ex->km_action_draft)) ||
        (ex->km_context_in && strlen(wui_tk_input_text(ex->km_context_in)) >= sizeof(ex->km_context_draft))) {
        if (ex->km_conflict_lbl) {
            wui_tk_label_set_text(ex->km_conflict_lbl, "A binding field is too long");
        }
        return false;
    }

    if (ex->km_keys_in) {
        const char *t = wui_tk_input_text(ex->km_keys_in);
        snprintf(ex->km_keys_draft, sizeof(ex->km_keys_draft), "%s", t ? t : "");
    }
    if (ex->km_action_in) {
        const char *t = wui_tk_input_text(ex->km_action_in);
        snprintf(ex->km_action_draft, sizeof(ex->km_action_draft), "%s", t ? t : "");
    }
    if (ex->km_context_in) {
        const char *t = wui_tk_input_text(ex->km_context_in);
        snprintf(ex->km_context_draft, sizeof(ex->km_context_draft), "%s", t ? t : "");
    }

    char keys[sizeof(ex->km_keys_draft)];
    char action[sizeof(ex->km_action_draft)];
    char ctx[sizeof(ex->km_context_draft)];
    snprintf(keys, sizeof(keys), "%s", ex->km_keys_draft);
    snprintf(action, sizeof(action), "%s", ex->km_action_draft);
    snprintf(ctx, sizeof(ctx), "%s", ex->km_context_draft);
    trim_inplace(keys);
    trim_inplace(action);
    trim_inplace(ctx);

    const char *act_arg = (action[0] && strcmp(action, "(unbind)") != 0) ? action : NULL;
    const char *ctx_arg = ctx[0] ? ctx : NULL;
    if (act_arg && wsap_action_find(act_arg) == WSAP_ACT_NONE) {
        if (ex->km_conflict_lbl) {
            wui_tk_label_set_text(ex->km_conflict_lbl, "Unknown action name");
        }
        return false;
    }
    bool is_create = (ex->km_mode == WSAP_KM_MODE_CREATE);
    size_t target_idx = ex->km_edit_index;
    bool ok = false;
    if (is_create) {
        ok = wsap_keymap_add_binding(ide->keymap, ctx_arg, keys, act_arg, NULL, true, &target_idx);
    } else {
        ok = wsap_keymap_update_user_binding(ide->keymap, ex->km_edit_index, ctx_arg,
                                             keys, act_arg, &target_idx);
    }
    if (!ok) {
        if (ex->km_conflict_lbl) {
            wui_tk_label_set_text(ex->km_conflict_lbl, "Invalid key chord or context expression");
        } else {
            wsap_ide_show_toast(ide, "Invalid key chord or context expression", NULL);
        }
        return false;
    }

    size_t previous = is_create ? SIZE_MAX : ex->km_edit_index;
    bool has_conflict = act_arg && keymap_has_conflict_for(ide->keymap, keys, ctx, true,
                                                           target_idx, NULL, 0);
    wsap_modals_close(ide);
    wsap_panels_keymap_changed(ide, previous, target_idx);
    if (has_conflict) {
        wsap_ide_show_toast(ide,
                            is_create ? "Created keybinding (conflict detected)"
                                      : "Updated keybinding (conflict detected)",
                            NULL);
    } else {
        wsap_ide_show_toast(ide,
                            is_create ? "Created keybinding" : "Updated keybinding",
                            NULL);
    }
    return true;
}

static bool cycle_focus_list(wui_tk_widget *const *items, size_t count, bool backward)
{
    if (!items || count == 0u) return false;
    size_t cur = count;
    for (size_t i = 0u; i < count; i++) {
        if (items[i] && wui_tk_widget_has_focus(items[i])) {
            cur = i;
            break;
        }
    }
    size_t next;
    if (cur == count) {
        next = backward ? (count - 1u) : 0u;
    } else {
        next = backward ? ((cur + count - 1u) % count) : ((cur + 1u) % count);
    }
    if (items[next]) {
        wui_tk_widget_focus(items[next]);
        return true;
    }
    return false;
}

static bool km_cycle_focus(wsap_modal_extra *ex, bool backward)
{
    if (!ex) return false;
    wui_tk_widget *ring[5];
    size_t n = 0u;
    if (ex->km_keys_in) ring[n++] = wui_tk_input_widget(ex->km_keys_in);
    if (ex->km_action_in) ring[n++] = wui_tk_input_widget(ex->km_action_in);
    if (ex->km_context_in) ring[n++] = wui_tk_input_widget(ex->km_context_in);
    if (ex->km_cancel_btn) ring[n++] = ex->km_cancel_btn;
    if (ex->km_save_btn) ring[n++] = ex->km_save_btn;
    return cycle_focus_list(ring, n, backward);
}

static bool confirm_cycle_focus(wsap_modal_extra *ex, bool backward)
{
    if (!ex) return false;
    wui_tk_widget *ring[3];
    size_t n = 0u;
    if (ex->confirm_cancel_btn) ring[n++] = ex->confirm_cancel_btn;
    if (ex->confirm_discard_btn) ring[n++] = ex->confirm_discard_btn;
    if (ex->confirm_primary_btn) ring[n++] = ex->confirm_primary_btn;
    return cycle_focus_list(ring, n, backward);
}

static bool km_input_key_capture(wui_tk_widget *w, const wui_tk_ui_event *ev, void *ud)
{
    wsap_ide *ide = ud;
    if (!ide || !ev || ev->kind != WUI_TK_EVENT_KEY || !ev->data.key.pressed) return false;
    wsap_modal_extra *ex = modal_extra_get(ide);
    if (!ex || ex->km_mode == WSAP_KM_MODE_NONE) return false;
    wui_tk_ui_key key = (wui_tk_ui_key)ev->data.key.key;
    if (key == WUI_TK_UI_KEY_ESCAPE) {
        wsap_modals_close(ide);
        return true;
    }
    if (key == WUI_TK_UI_KEY_TAB) {
        bool back = (ev->data.key.mods & WUI_TK_UI_MOD_SHIFT) != 0u;
        return km_cycle_focus(ex, back);
    }
    if ((key == WUI_TK_UI_KEY_ENTER || key == WUI_TK_UI_KEY_KP_ENTER) &&
        !ev->data.key.repeat && w == ex->km_cancel_btn) {
        wsap_modals_close(ide);
        return true;
    }
    if ((key == WUI_TK_UI_KEY_ENTER || key == WUI_TK_UI_KEY_KP_ENTER) &&
        !ev->data.key.repeat && w == ex->km_save_btn) {
        km_form_submit(ide);
        return true;
    }
    return false;
}

static void km_keys_changed(wui_tk_input *in, void *ud)
{
    wsap_ide *ide = ud;
    wsap_modal_extra *ex = modal_extra_get(ide);
    if (!ex) return;
    const char *text = in ? wui_tk_input_text(in) : NULL;
    snprintf(ex->km_keys_draft, sizeof(ex->km_keys_draft), "%s", text ? text : "");
    km_update_conflict_label(ide);
}

static void km_action_changed(wui_tk_input *in, void *ud)
{
    wsap_ide *ide = ud;
    wsap_modal_extra *ex = modal_extra_get(ide);
    if (!ex) return;
    const char *text = in ? wui_tk_input_text(in) : NULL;
    snprintf(ex->km_action_draft, sizeof(ex->km_action_draft), "%s", text ? text : "");
    km_update_conflict_label(ide);
}

static void km_context_changed(wui_tk_input *in, void *ud)
{
    wsap_ide *ide = ud;
    wsap_modal_extra *ex = modal_extra_get(ide);
    if (!ex) return;
    const char *text = in ? wui_tk_input_text(in) : NULL;
    snprintf(ex->km_context_draft, sizeof(ex->km_context_draft), "%s", text ? text : "");
    km_update_conflict_label(ide);
}

static void km_input_submitted(wui_tk_input *in, void *ud)
{
    (void)in;
    km_form_submit(ud);
}

static void km_save_click(wui_tk_button *btn, void *ud)
{
    (void)btn;
    km_form_submit(ud);
}

static void close_modal_click(wui_tk_button *btn, void *ud)
{
    (void)btn;
    wsap_modals_close(ud);
}

void wsap_modals_cancel_keymap_edit(wsap_ide *ide)
{
    wsap_modal_extra *ex = modal_extra_get(ide);
    if (ex && ex->km_mode == WSAP_KM_MODE_EDIT) wsap_modals_close(ide);
}

void wsap_modals_open_keybinding(wsap_ide *ide, size_t edit_idx)
{
    if (!ide) return;
    wsap_modal_extra *ex = modal_extra_ensure(ide);
    if (!ex) return;
    wsap_km_form_mode mode = edit_idx == SIZE_MAX ? WSAP_KM_MODE_CREATE : WSAP_KM_MODE_EDIT;
    const wsap_keybinding *kb = wsap_keymap_get(ide->keymap, edit_idx);
    if (!kb && mode == WSAP_KM_MODE_EDIT) return;
    const char *action = kb ? (kb->is_unbind ? "(unbind)" : (kb->action_name ? kb->action_name : "")) : "";
    const char *context = kb ? (kb->context ? kb->context : "") : "Editor";
    if (strlen(action) >= sizeof(ex->km_action_draft) || strlen(context) >= sizeof(ex->km_context_draft)) {
        wsap_ide_show_toast(ide, "Edit this long binding in keymap.json", NULL);
        return;
    }
    cancel_symbol_scan_if_active(ide);
    picker_clear(ide);
    modal_prepare_open(ide, ex);
    ex->km_mode = mode;
    ex->km_edit_index = edit_idx;
    if (kb) wsap_binding_format_keys(kb->strokes, kb->stroke_count,
                                     ex->km_keys_draft, sizeof(ex->km_keys_draft));
    else ex->km_keys_draft[0] = '\0';
    snprintf(ex->km_action_draft, sizeof(ex->km_action_draft), "%s", action);
    snprintf(ex->km_context_draft, sizeof(ex->km_context_draft), "%s", context);
    ide->modal_kind = WSAP_MODAL_PROMPT;
    ide->prompt_kind = WSAP_PROMPT_NONE;
    ide->keystroke_recording = false;
    ide->modal_query[0] = '\0';
    snprintf(ide->modal_title, sizeof(ide->modal_title), "%s",
             mode == WSAP_KM_MODE_CREATE ? "Create Keybinding" : "Edit Keybinding");
    ide->focus_part = WSAP_FOCUS_MODAL;
    set_modal_input_hidden(ide, true);
    wsap_modals_refresh(ide);
    if (ex->km_keys_in) {
        if (mode == WSAP_KM_MODE_EDIT) wui_tk_input_select_all(ex->km_keys_in);
        wui_tk_widget_focus(wui_tk_input_widget(ex->km_keys_in));
    }
}

static void confirm_resolve(wsap_ide *ide, enum wsap_dirty_choice choice)
{
    wsap_modal_extra *ex = modal_extra_get(ide);
    if (!ex || !ex->confirm_active) return;
    if (!ex->confirm_is_dirty && choice == WSAP_DIRTY_DISCARD)
        choice = WSAP_DIRTY_CANCEL;
    wsap_dirty_cb dcb = ex->dirty_cb;
    void *dud = ex->dirty_ud;
    void (*acb)(void *) = ex->action_cb;
    void *aud = ex->action_ud;
    struct wsap_review *review = ex->review;
    wsap_review_detach(review);
    ex->review = NULL;

    /* Closing releases pending resources and cancels unresolved dirty
     * prompts. Transfer the result first so callbacks can open another modal. */
    struct wsap_removal *removal = ex->removal;
    ex->removal = NULL;
    ex->dirty_cb = NULL;
    wsap_modals_close(ide);

    if (removal) {
        if (choice == WSAP_DIRTY_SAVE) {
            if (!wsap_removal_apply(ide->project, removal))
                wsap_ide_show_toast(ide, "Removal failed or the files changed. Review the selection.", NULL);
            ide->watch_check_due_ms = 0;
            wsap_panels_rebuild_for(ide, WSAP_PANEL_FILES);
        }
        wsap_removal_destroy(removal);
    } else if (review) {
        wsap_review_finish(review, choice == WSAP_DIRTY_SAVE);
    } else if (dcb) {
        dcb(choice, dud);
    } else if (choice == WSAP_DIRTY_SAVE && acb) {
        acb(aud);
    }
}

static void confirm_save_click(wui_tk_button *btn, void *ud)
{
    (void)btn;
    confirm_resolve(ud, WSAP_DIRTY_SAVE);
}

static void confirm_discard_click(wui_tk_button *btn, void *ud)
{
    (void)btn;
    confirm_resolve(ud, WSAP_DIRTY_DISCARD);
}

static void confirm_cancel_click(wui_tk_button *btn, void *ud)
{
    (void)btn;
    confirm_resolve(ud, WSAP_DIRTY_CANCEL);
}

static bool review_key(wsap_modal_extra *ex, wui_tk_ui_key key)
{
    if (!ex->review) return false;
    switch (key) {
    case WUI_TK_UI_KEY_UP:       wsap_review_move(ex->review, -1, 0); break;
    case WUI_TK_UI_KEY_DOWN:     wsap_review_move(ex->review, 1, 0); break;
    case WUI_TK_UI_KEY_PAGE_UP:  wsap_review_move(ex->review, -10, 0); break;
    case WUI_TK_UI_KEY_PAGE_DOWN:wsap_review_move(ex->review, 10, 0); break;
    case WUI_TK_UI_KEY_HOME:     wsap_review_move(ex->review, 0, -1); break;
    case WUI_TK_UI_KEY_END:      wsap_review_move(ex->review, 0, 1); break;
    default: return false;
    }
    return true;
}

static bool confirm_button_key_capture(wui_tk_widget *w, const wui_tk_ui_event *ev, void *ud)
{
    wsap_ide *ide = ud;
    if (!ide || !ev || ev->kind != WUI_TK_EVENT_KEY || !ev->data.key.pressed) return false;
    wsap_modal_extra *ex = modal_extra_get(ide);
    if (!ex || !ex->confirm_active) return false;
    wui_tk_ui_key key = (wui_tk_ui_key)ev->data.key.key;
    if (review_key(ex, key)) return true;
    if (key == WUI_TK_UI_KEY_ESCAPE) {
        confirm_resolve(ide, WSAP_DIRTY_CANCEL);
        return true;
    }
    if (key == WUI_TK_UI_KEY_TAB) {
        bool back = (ev->data.key.mods & WUI_TK_UI_MOD_SHIFT) != 0u;
        return confirm_cycle_focus(ex, back);
    }
    if ((key == WUI_TK_UI_KEY_ENTER || key == WUI_TK_UI_KEY_KP_ENTER) &&
        !ev->data.key.repeat) {
        if (w == ex->confirm_cancel_btn) {
            confirm_resolve(ide, WSAP_DIRTY_CANCEL);
        } else if (w == ex->confirm_discard_btn) {
            confirm_resolve(ide, WSAP_DIRTY_DISCARD);
        } else {
            confirm_resolve(ide, WSAP_DIRTY_SAVE);
        }
        return true;
    }
    return false;
}

static bool contains_ci(const char *haystack, const char *needle)
{
    if (!haystack || !needle || !needle[0]) return false;
    for (const char *h = haystack; *h; h++) {
        const char *a = h;
        const char *b = needle;
        while (*a && *b &&
               tolower((unsigned char)*a) == tolower((unsigned char)*b)) {
            a++;
            b++;
        }
        if (!*b) return true;
    }
    return false;
}

static bool label_is_destructive(const char *label)
{
    if (!label) return false;
    return contains_ci(label, "discard") ||
           contains_ci(label, "overwrite") ||
           contains_ci(label, "delete") ||
           contains_ci(label, "restore") ||
           contains_ci(label, "remove") ||
           contains_ci(label, "reset");
}

static void ext_switch_icon_pack_click(wui_tk_button *btn, void *ud)
{
    (void)btn;
    wsap_ide *ide = ud;
    if (!ide) return;
    wsap_modals_open(ide, WSAP_MODAL_ICON_PACKS);
}

static void ext_open_snippets_click(wui_tk_button *btn, void *ud)
{
    (void)btn;
    wsap_modals_open_snippets(ud);
}

static void ext_vsix_prompt_submit(const char *text, void *ud)
{
    wsap_ide *ide = ud;
    if (!ide) return;
    wsap_vsix_report report;
    char trimmed[1024];
    snprintf(trimmed, sizeof(trimmed), "%s", text ? text : "");
    char *start = trimmed;
    while (*start && isspace((unsigned char)*start)) start++;
    size_t len = strlen(start);
    while (len > 0u && isspace((unsigned char)start[len - 1u])) len--;
    start[len] = '\0';

    bool ok = wsap_vsix_install_local(start, NULL, &report);
    char status[384];
    if (report.summary[0]) {
        snprintf(status, sizeof(status), "%s", report.summary);
        if (report.diagnostic_count > 0u &&
            strcmp(report.diagnostics[0], report.summary) != 0) {
            size_t used = strlen(status);
            if (used + 4u < sizeof(status)) {
                snprintf(status + used, sizeof(status) - used, " — %.200s",
                         report.diagnostics[0]);
            }
        }
    } else {
        snprintf(status, sizeof(status), "%s", ok ? "VSIX installed" : "VSIX install failed");
    }
    snprintf(ide->vsix_status, sizeof(ide->vsix_status), "%s", status);
    wsap_ide_show_toast(ide, status, NULL);
    wsap_modals_open_extensions(ide);
}

static void ext_install_vsix_click(wui_tk_button *btn, void *ud)
{
    (void)btn;
    wsap_ide *ide = ud;
    if (!ide) return;
    wsap_modals_prompt_text(ide, "Install Local VSIX", "Path to local .vsix archive...",
                            "", ext_vsix_prompt_submit, ide);
}

static bool ext_button_key_capture(wui_tk_widget *w, const wui_tk_ui_event *ev, void *ud)
{
    wsap_ide *ide = ud;
    if (!ide || !ev || ev->kind != WUI_TK_EVENT_KEY || !ev->data.key.pressed) return false;
    wsap_modal_extra *ex = modal_extra_get(ide);
    if (!ex || !ex->extensions_active) return false;
    wui_tk_ui_key key = (wui_tk_ui_key)ev->data.key.key;
    if (key == WUI_TK_UI_KEY_ESCAPE) {
        wsap_modals_close(ide);
        return true;
    }
    if (key == WUI_TK_UI_KEY_TAB) {
        wui_tk_widget *ring[4];
        size_t n = 0u;
        if (ex->ext_switch_btn) ring[n++] = ex->ext_switch_btn;
        if (ex->ext_snippets_btn) ring[n++] = ex->ext_snippets_btn;
        if (ex->ext_install_vsix_btn) ring[n++] = ex->ext_install_vsix_btn;
        if (ex->ext_close_btn) ring[n++] = ex->ext_close_btn;
        return cycle_focus_list(ring, n, (ev->data.key.mods & WUI_TK_UI_MOD_SHIFT) != 0u);
    }
    if ((key == WUI_TK_UI_KEY_ENTER || key == WUI_TK_UI_KEY_KP_ENTER) &&
        !ev->data.key.repeat) {
        if (w == ex->ext_switch_btn) {
            wsap_modals_open(ide, WSAP_MODAL_ICON_PACKS);
        } else if (w == ex->ext_snippets_btn) {
            wsap_modals_open_snippets(ide);
        } else if (w == ex->ext_install_vsix_btn) {
            ext_install_vsix_click(NULL, ide);
        } else {
            wsap_modals_close(ide);
        }
        return true;
    }
    return false;
}

typedef struct wsap_char_entry {
    const char *glyph;
    const char *name;
    const char *category;
    const char *codepoint;
} wsap_char_entry;

static const wsap_char_entry WSAP_CHAR_PALETTE_ITEMS[] = {
    /* Common */
    { "•", "Bullet", "Common", "U+2022" },
    { "·", "Middle dot", "Common", "U+00B7" },
    { "…", "Horizontal ellipsis", "Common", "U+2026" },
    { "—", "Em dash", "Common", "U+2014" },
    { "–", "En dash", "Common", "U+2013" },
    { "§", "Section sign", "Common", "U+00A7" },
    { "¶", "Pilcrow paragraph sign", "Common", "U+00B6" },
    { "†", "Dagger", "Common", "U+2020" },
    { "‡", "Double dagger", "Common", "U+2021" },
    { "©", "Copyright sign", "Common", "U+00A9" },
    { "®", "Registered sign", "Common", "U+00AE" },
    { "™", "Trade mark sign", "Common", "U+2122" },
    { "°", "Degree sign", "Common", "U+00B0" },
    { "№", "Numero sign", "Common", "U+2116" },
    { "✓", "Check mark", "Common", "U+2713" },
    { "✔", "Heavy check mark", "Common", "U+2714" },
    { "✗", "Ballot X", "Common", "U+2717" },
    { "✕", "Multiplication X", "Common", "U+2715" },
    { "★", "Black star", "Common", "U+2605" },
    { "☆", "White star", "Common", "U+2606" },
    { "◆", "Black diamond", "Common", "U+25C6" },
    { "◇", "White diamond", "Common", "U+25C7" },
    { "■", "Black square", "Common", "U+25A0" },
    { "□", "White square", "Common", "U+25A1" },
    { "▲", "Up triangle", "Common", "U+25B2" },
    { "▼", "Down triangle", "Common", "U+25BC" },
    { "◀", "Left triangle", "Common", "U+25C0" },
    { "▶", "Right triangle", "Common", "U+25B6" },
    /* Arrows */
    { "←", "Leftwards arrow", "Arrows", "U+2190" },
    { "→", "Rightwards arrow", "Arrows", "U+2192" },
    { "↑", "Upwards arrow", "Arrows", "U+2191" },
    { "↓", "Downwards arrow", "Arrows", "U+2193" },
    { "↔", "Left right arrow", "Arrows", "U+2194" },
    { "↕", "Up down arrow", "Arrows", "U+2195" },
    { "↖", "North west arrow", "Arrows", "U+2196" },
    { "↗", "North east arrow", "Arrows", "U+2197" },
    { "↘", "South east arrow", "Arrows", "U+2198" },
    { "↙", "South west arrow", "Arrows", "U+2199" },
    { "⇐", "Double left arrow", "Arrows", "U+21D0" },
    { "⇒", "Double right arrow", "Arrows", "U+21D2" },
    { "⇑", "Double up arrow", "Arrows", "U+21D1" },
    { "⇓", "Double down arrow", "Arrows", "U+21D3" },
    { "⇔", "Double left right arrow", "Arrows", "U+21D4" },
    { "↩", "Leftwards arrow with hook", "Arrows", "U+21A9" },
    { "↪", "Rightwards arrow with hook", "Arrows", "U+21AA" },
    { "↺", "Anticlockwise open circle arrow", "Arrows", "U+21BA" },
    { "↻", "Clockwise open circle arrow", "Arrows", "U+21BB" },
    { "➜", "Heavy round-tipped right arrow", "Arrows", "U+279C" },
    /* Math */
    { "±", "Plus-minus sign", "Math", "U+00B1" },
    { "×", "Multiplication sign", "Math", "U+00D7" },
    { "÷", "Division sign", "Math", "U+00F7" },
    { "≠", "Not equal to", "Math", "U+2260" },
    { "≈", "Almost equal to", "Math", "U+2248" },
    { "≡", "Identical to", "Math", "U+2261" },
    { "≤", "Less-than or equal to", "Math", "U+2264" },
    { "≥", "Greater-than or equal to", "Math", "U+2265" },
    { "∞", "Infinity", "Math", "U+221E" },
    { "∑", "Summation", "Math", "U+2211" },
    { "∏", "Product", "Math", "U+220F" },
    { "√", "Square root", "Math", "U+221A" },
    { "∫", "Integral", "Math", "U+222B" },
    { "∂", "Partial differential", "Math", "U+2202" },
    { "∇", "Nabla gradient", "Math", "U+2207" },
    { "∈", "Element of", "Math", "U+2208" },
    { "∉", "Not an element of", "Math", "U+2209" },
    { "⊂", "Subset of", "Math", "U+2282" },
    { "⊃", "Superset of", "Math", "U+2283" },
    { "∩", "Intersection", "Math", "U+2229" },
    { "∪", "Union", "Math", "U+222A" },
    { "∀", "For all", "Math", "U+2200" },
    { "∃", "There exists", "Math", "U+2203" },
    { "∅", "Empty set", "Math", "U+2205" },
    { "¬", "Logical not", "Math", "U+00AC" },
    { "∧", "Logical and", "Math", "U+2227" },
    { "∨", "Logical or", "Math", "U+2228" },
    { "⊕", "Circled plus xor", "Math", "U+2295" },
    /* Box */
    { "─", "Light horizontal line", "Box", "U+2500" },
    { "│", "Light vertical line", "Box", "U+2502" },
    { "┌", "Down and right corner", "Box", "U+250C" },
    { "┐", "Down and left corner", "Box", "U+2510" },
    { "└", "Up and right corner", "Box", "U+2514" },
    { "┘", "Up and left corner", "Box", "U+2518" },
    { "├", "Vertical and right tee", "Box", "U+251C" },
    { "┤", "Vertical and left tee", "Box", "U+2524" },
    { "┬", "Down and horizontal tee", "Box", "U+252C" },
    { "┴", "Up and horizontal tee", "Box", "U+2534" },
    { "┼", "Cross junction", "Box", "U+253C" },
    { "═", "Double horizontal line", "Box", "U+2550" },
    { "║", "Double vertical line", "Box", "U+2551" },
    { "╔", "Double down and right corner", "Box", "U+2554" },
    { "╗", "Double down and left corner", "Box", "U+2557" },
    { "╚", "Double up and right corner", "Box", "U+255A" },
    { "╝", "Double up and left corner", "Box", "U+255D" },
    { "╭", "Arc down and right corner", "Box", "U+256D" },
    { "╮", "Arc down and left corner", "Box", "U+256E" },
    { "╰", "Arc up and right corner", "Box", "U+2570" },
    { "╯", "Arc up and left corner", "Box", "U+256F" },
    { "█", "Full block", "Box", "U+2588" },
    { "▓", "Dark shade", "Box", "U+2593" },
    { "▒", "Medium shade", "Box", "U+2592" },
    { "░", "Light shade", "Box", "U+2591" },
    /* Currency */
    { "$", "Dollar sign", "Currency", "U+0024" },
    { "€", "Euro sign", "Currency", "U+20AC" },
    { "£", "Pound sign", "Currency", "U+00A3" },
    { "¥", "Yen sign", "Currency", "U+00A5" },
    { "₺", "Turkish lira sign", "Currency", "U+20BA" },
    { "₹", "Indian rupee sign", "Currency", "U+20B9" },
    { "₩", "Won sign", "Currency", "U+20A9" },
    { "₽", "Ruble sign", "Currency", "U+20BD" },
    { "¢", "Cent sign", "Currency", "U+00A2" },
    { "₿", "Bitcoin sign", "Currency", "U+20BF" },
    { "¤", "Currency sign", "Currency", "U+00A4" },
    /* Greek */
    { "α", "Greek small alpha", "Greek", "U+03B1" },
    { "β", "Greek small beta", "Greek", "U+03B2" },
    { "γ", "Greek small gamma", "Greek", "U+03B3" },
    { "δ", "Greek small delta", "Greek", "U+03B4" },
    { "ε", "Greek small epsilon", "Greek", "U+03B5" },
    { "ζ", "Greek small zeta", "Greek", "U+03B6" },
    { "η", "Greek small eta", "Greek", "U+03B7" },
    { "θ", "Greek small theta", "Greek", "U+03B8" },
    { "λ", "Greek small lambda", "Greek", "U+03BB" },
    { "μ", "Greek small mu micro", "Greek", "U+03BC" },
    { "π", "Greek small pi", "Greek", "U+03C0" },
    { "ρ", "Greek small rho", "Greek", "U+03C1" },
    { "σ", "Greek small sigma", "Greek", "U+03C3" },
    { "τ", "Greek small tau", "Greek", "U+03C4" },
    { "φ", "Greek small phi", "Greek", "U+03C6" },
    { "χ", "Greek small chi", "Greek", "U+03C7" },
    { "ψ", "Greek small psi", "Greek", "U+03C8" },
    { "ω", "Greek small omega", "Greek", "U+03C9" },
    { "Γ", "Greek capital gamma", "Greek", "U+0393" },
    { "Δ", "Greek capital delta", "Greek", "U+0394" },
    { "Θ", "Greek capital theta", "Greek", "U+0398" },
    { "Λ", "Greek capital lambda", "Greek", "U+039B" },
    { "Π", "Greek capital pi", "Greek", "U+03A0" },
    { "Σ", "Greek capital sigma", "Greek", "U+03A3" },
    { "Φ", "Greek capital phi", "Greek", "U+03A6" },
    { "Ψ", "Greek capital psi", "Greek", "U+03A8" },
    { "Ω", "Greek capital omega ohm", "Greek", "U+03A9" },
    /* Emoji */
    { "😀", "Grinning face smile", "Emoji", "U+1F600" },
    { "😄", "Smiling face happy", "Emoji", "U+1F604" },
    { "🎉", "Party popper tada", "Emoji", "U+1F389" },
    { "🚀", "Rocket launch ship", "Emoji", "U+1F680" },
    { "🔥", "Fire flame hot", "Emoji", "U+1F525" },
    { "✨", "Sparkles shine", "Emoji", "U+2728" },
    { "💡", "Light bulb idea", "Emoji", "U+1F4A1" },
    { "✅", "Check mark button done", "Emoji", "U+2705" },
    { "⚠️", "Warning caution", "Emoji", "U+26A0" },
    { "❌", "Cross mark error", "Emoji", "U+274C" },
    { "🐛", "Bug issue", "Emoji", "U+1F41B" },
    { "🔧", "Wrench tool fix", "Emoji", "U+1F527" },
    { "📦", "Package box", "Emoji", "U+1F4E6" },
    { "📝", "Memo note", "Emoji", "U+1F4DD" },
    { "🔍", "Magnifying glass search", "Emoji", "U+1F50D" },
    { "🔒", "Locked security", "Emoji", "U+1F512" },
    { "⭐", "Star favorite", "Emoji", "U+2B50" },
    { "❤️", "Red heart love", "Emoji", "U+2764" },
    { "👍", "Thumbs up ok", "Emoji", "U+1F44D" },
    { "👀", "Eyes look", "Emoji", "U+1F440" },
    { "🎯", "Direct hit target", "Emoji", "U+1F3AF" },
    { "⚡", "High voltage lightning fast", "Emoji", "U+26A1" },
};

static bool open_confirm_dialog(wsap_ide *ide, bool is_dirty,
                                const char *title, const char *message,
                                const char *confirm_label,
                                wsap_dirty_cb dirty_cb, void *dirty_ud,
                                void (*action_cb)(void *ud), void *action_ud,
                                struct wsap_review *review)
{
    wsap_modal_extra *ex = modal_extra_ensure(ide);
    if (!ex) {
        if (dirty_cb) dirty_cb(WSAP_DIRTY_CANCEL, dirty_ud);
        wsap_review_finish(review, false);
        return false;
    }
    cancel_symbol_scan_if_active(ide);
    picker_clear(ide);
    modal_prepare_open(ide, ex);
    ex->confirm_active = true;
    ex->return_git_row = wui_tk_widget_has_focus(ide->dock_git_change);
    ex->review = review;
    ex->confirm_is_dirty = is_dirty;
    snprintf(ex->confirm_title, sizeof(ex->confirm_title), "%s",
             (title && title[0]) ? title : (is_dirty ? "Unsaved Changes" : "Confirm"));
    snprintf(ex->confirm_msg, sizeof(ex->confirm_msg), "%s", message ? message : "");
    snprintf(ex->confirm_label, sizeof(ex->confirm_label), "%s",
             (confirm_label && confirm_label[0]) ? confirm_label : "Confirm");
    ex->dirty_cb = dirty_cb;
    ex->dirty_ud = dirty_ud;
    ex->action_cb = action_cb;
    ex->action_ud = action_ud;
    ide->modal_kind = WSAP_MODAL_PROMPT;
    ide->prompt_kind = WSAP_PROMPT_NONE;
    ide->keystroke_recording = false;
    ide->modal_query[0] = '\0';
    snprintf(ide->modal_title, sizeof(ide->modal_title), "%s", ex->confirm_title);
    ide->focus_part = WSAP_FOCUS_MODAL;
    set_modal_input_hidden(ide, true);
    wsap_modals_refresh(ide);
    if (ex->confirm_primary_btn) {
        wui_tk_widget_focus(ex->confirm_primary_btn);
    }
    return true;
}

bool wsap_modals_open_review(wsap_ide *ide, const char *title, const char *message,
                             const char *accept, struct wsap_review *review)
{
    return open_confirm_dialog(ide, false, title, message, accept, NULL, NULL, NULL, NULL, review);
}

typedef struct wsap_encoding_item {
    enum editor_encoding encoding;
    bool bom;
    const char *label;
    const char *detail;
} wsap_encoding_item;

static const wsap_encoding_item WSAP_ENCODING_ITEMS[] = {
    { EDITOR_ENCODING_UTF8, false, "UTF-8", "Unicode (UTF-8)" },
    { EDITOR_ENCODING_UTF16_LE, true, "UTF-16 LE", "Unicode (UTF-16 Little Endian, BOM)" },
    { EDITOR_ENCODING_UTF16_BE, true, "UTF-16 BE", "Unicode (UTF-16 Big Endian, BOM)" },
    { EDITOR_ENCODING_LATIN1, false, "Latin-1 / ISO-8859-1", "Western European (ISO-8859-1)" },
    { EDITOR_ENCODING_WINDOWS_1252, false, "Windows-1252", "Western European (CP1252)" },
    { EDITOR_ENCODING_UTF8, true, "UTF-8 with BOM", "Unicode (UTF-8, BOM)" },
    { EDITOR_ENCODING_UTF16_LE, false, "UTF-16 LE without BOM", "Unicode (UTF-16 Little Endian)" },
    { EDITOR_ENCODING_UTF16_BE, false, "UTF-16 BE without BOM", "Unicode (UTF-16 Big Endian)" },
};

typedef struct wsap_lsp_cmd_item {
    const char *label;
    const char *detail;
    const char *payload;
    bool takes_args;
    const char *args_placeholder;
} wsap_lsp_cmd_item;

static const wsap_lsp_cmd_item WSAP_LSP_CMD_ITEMS[] = {
    { "Format", "editor::Format", "editor::Format", false, NULL },
    { "Organize Imports", "editor::OrganizeImports", "editor::OrganizeImports", false, NULL },
    { "Rename", "editor::Rename", "editor::Rename", true, "New symbol name..." },
    { "Workspace Symbols", "project_symbols::Toggle", "project_symbols::Toggle", true,
      "Symbol query..." },
    { "Code Actions", "editor::ToggleCodeActions", "editor::ToggleCodeActions", false, NULL },
    { "Go to Definition", "editor::GoToDefinition", "editor::GoToDefinition", false, NULL },
    { "References", "editor::FindAllReferences", "editor::FindAllReferences", false, NULL },
    { "Hover", "editor::Hover", "editor::Hover", false, NULL },
    { "Signature Help", "editor::ShowSignatureHelp", "editor::ShowSignatureHelp", false, NULL },
    { "Inlay Hints", "editor::ToggleInlayHints", "editor::ToggleInlayHints", false, NULL },
    { "Restart Language Server", "editor::RestartLanguageServer", "editor::RestartLanguageServer", false, NULL },
    { "Configure Language Servers", "language_servers::Configure", "language_servers::Configure", false, NULL },
};

static const char *basename_of(const char *path)
{
    if (!path || !path[0]) return "Untitled";
    const char *slash = strrchr(path, '/');
    return (slash && slash[1]) ? slash + 1 : path;
}

static const char *relative_to_root(const wsap_ide *ide, const char *path)
{
    return wsap_project_relative_path(ide->project, path, path ? path : "");
}

/* Writes the path shown for a file of the project. With several roots, it
 * starts with the folder name of the root. */
static void display_path(const wsap_ide *ide, const char *path, char *out, size_t cap)
{
    const char *rel = relative_to_root(ide, path);
    const char *root = wsap_project_root_count(ide->project) > 1
        ? wsap_project_root_for_path(ide->project, path) : NULL;
    if (root) snprintf(out, cap, "%s/%s", basename_of(root), rel);
    else snprintf(out, cap, "%s", rel);
}

static const char *symbol_kind_name(uint8_t kind)
{
    switch ((enum wsap_symbol_kind)kind) {
    case WSAP_SYM_FUNCTION: return "fn";
    case WSAP_SYM_METHOD: return "method";
    case WSAP_SYM_STRUCT: return "struct";
    case WSAP_SYM_ENUM: return "enum";
    case WSAP_SYM_TYPE: return "type";
    case WSAP_SYM_CLASS: return "class";
    case WSAP_SYM_INTERFACE: return "iface";
    case WSAP_SYM_MODULE: return "mod";
    case WSAP_SYM_CONSTANT: return "const";
    case WSAP_SYM_VARIABLE: return "var";
    case WSAP_SYM_HEADING: return "heading";
    case WSAP_SYM_SECTION: return "section";
    case WSAP_SYM_FIELD: return "field";
    case WSAP_SYM_PROPERTY: return "property";
    case WSAP_SYM_ENUM_MEMBER: return "enum member";
    default: return "sym";
    }
}

static const char *severity_name(enum editor_severity sev)
{
    switch (sev) {
    case EDITOR_SEVERITY_ERROR: return "error";
    case EDITOR_SEVERITY_WARNING: return "warning";
    case EDITOR_SEVERITY_INFO: return "info";
    case EDITOR_SEVERITY_HINT: return "hint";
    default: return "info";
    }
}

static bool modal_is_free_text(wsap_modal_kind kind)
{
    return kind == WSAP_MODAL_PROMPT ||
           kind == WSAP_MODAL_GO_TO_LINE ||
           kind == WSAP_MODAL_KEYSTROKE;
}

static bool modal_is_picker(wsap_modal_kind kind)
{
    return kind != WSAP_MODAL_NONE && !modal_is_free_text(kind);
}

static bool modal_uses_fuzzy_filter(const wsap_ide *ide)
{
    if (!ide) return false;
    const wsap_modal_extra *ex = modal_extra_get(ide);
    if (ex && (ex->char_palette_active || ex->snippet_picker_active)) {
        return true;
    }
    if (ide->modal_kind == WSAP_MODAL_NEW_PROCESS) {
        return ide->new_process_tab == 2 || ide->new_process_tab == 3;
    }
    if (ide->modal_kind == WSAP_MODAL_WEB_THEMES) {
        return ex && ex->theme_response && ex->theme_response->variants;
    }
    return modal_is_picker(ide->modal_kind);
}

static bool modal_uses_picker_view(const wsap_ide *ide)
{
    if (!ide || ide->modal_kind == WSAP_MODAL_NONE) return false;
    const wsap_modal_extra *ex = modal_extra_get(ide);
    if (ex && (ex->confirm_active || ex->km_mode != WSAP_KM_MODE_NONE ||
               ex->extensions_active || ex->text_prompt_active)) {
        return false;
    }
    if (ex && (ex->char_palette_active || ex->snippet_picker_active)) {
        return true;
    }
    return modal_is_picker(ide->modal_kind);
}

static uint64_t ascii_mask_for_str(const char *s)
{
    if (!s) return 0u;
    static uint64_t lut[256];
    static bool lut_inited = false;
    if (!lut_inited) {
        for (unsigned c = 0u; c < 256u; c++) {
            unsigned lc = (c >= 'A' && c <= 'Z') ? (c + ('a' - 'A')) : c;
            if (lc >= 'a' && lc <= 'z') {
                lut[c] = 1ULL << (lc - 'a');
            } else if (lc >= '0' && lc <= '9') {
                lut[c] = 1ULL << (26u + (lc - '0'));
            } else if (lc == '/') {
                lut[c] = 1ULL << 36u;
            } else if (lc == '.') {
                lut[c] = 1ULL << 37u;
            } else if (lc == '_') {
                lut[c] = 1ULL << 38u;
            } else if (lc == '-') {
                lut[c] = 1ULL << 39u;
            } else if (lc == ':') {
                lut[c] = 1ULL << 40u;
            } else if (lc == ' ') {
                lut[c] = 1ULL << 41u;
            } else if (lc < 0x80u) {
                lut[c] = 1ULL << (42u + (lc % 21u));
            } else {
                lut[c] = 1ULL << 63u;
            }
        }
        lut_inited = true;
    }
    uint64_t m = 0u;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        m |= lut[*p];
    }
    return m;
}

static inline bool is_subseq_ci(const char *query, const char *cand)
{
    if (!query || !cand) return false;
    const unsigned char *q = (const unsigned char *)query;
    const unsigned char *c = (const unsigned char *)cand;
    while (*q) {
        unsigned char qc = *q;
        if (qc >= 'A' && qc <= 'Z') qc = (unsigned char)(qc + ('a' - 'A'));
        while (*c) {
            unsigned char cc = *c++;
            if (cc >= 'A' && cc <= 'Z') cc = (unsigned char)(cc + ('a' - 'A'));
            if (cc == qc) goto matched_char;
        }
        return false;
    matched_char:
        q++;
    }
    return true;
}

static void picker_mark_items_changed(wsap_ide *ide)
{
    if (!ide) return;
    wsap_modal_extra *ex = modal_extra_ensure(ide);
    if (!ex) return;
    ex->items_gen++;
    if (ex->items_gen == 0u) ex->items_gen = 1u;
    ex->query_gen++;
    if (ex->query_gen == 0u) ex->query_gen = 1u;
    ex->scored_items_gen = 0u;
    ex->scored_query[0] = '\0';
    ex->items_order_dirty = false;
    ex->create_row = false;
    ex->tracked_items_ptr = ide->picker_items;
    ex->tracked_items_count = ide->picker_count;
    ex->matched_count = ide->picker_count;

    size_t n = ide->picker_count;
    if (n == 0u) {
        ex->item_masks_count = 0u;
        return;
    }
    if (n > ex->item_masks_cap) {
        size_t ncap = ex->item_masks_cap ? ex->item_masks_cap : 64u;
        while (ncap < n) {
            if (ncap > SIZE_MAX / 2u) {
                ncap = n;
                break;
            }
            ncap *= 2u;
        }
        wsap_picker_mask *grown = realloc(ex->item_masks, ncap * sizeof(*grown));
        if (!grown) {
            ex->item_masks_count = 0u;
            return;
        }
        ex->item_masks = grown;
        ex->item_masks_cap = ncap;
    }
    for (size_t i = 0u; i < n; i++) {
        const wsap_picker_entry *e = &ide->picker_items[i];
        ex->item_masks[i].label = ascii_mask_for_str(e->label);
        ex->item_masks[i].detail = ascii_mask_for_str(e->detail);
    }
    ex->item_masks_count = n;
}

static uint64_t fnv1a_u64(uint64_t h, uint64_t v)
{
    for (int i = 0; i < 8; i++) {
        h ^= (v >> (i * 8)) & 0xFFu;
        h *= 1099511628211ULL;
    }
    return h;
}

static uint64_t fnv1a_str(uint64_t h, const char *s)
{
    if (!s) return fnv1a_u64(h, 0u);
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        h ^= *p;
        h *= 1099511628211ULL;
    }
    h ^= 0xFFu;
    h *= 1099511628211ULL;
    return h;
}

#ifndef _WIN32
static uint64_t fnv1a_stat_dir(uint64_t h, const char *path)
{
    struct stat st;
    if (!path || stat(path, &st) != 0) {
        return fnv1a_u64(h, 0xBAD0ULL);
    }
#if defined(__APPLE__)
#  if !defined(_POSIX_C_SOURCE) || defined(_DARWIN_C_SOURCE)
    uint64_t mtime_ns = (uint64_t)st.st_mtimespec.tv_sec * 1000000000ULL +
                        (uint64_t)st.st_mtimespec.tv_nsec;
    uint64_t ctime_ns = (uint64_t)st.st_ctimespec.tv_sec * 1000000000ULL +
                        (uint64_t)st.st_ctimespec.tv_nsec;
#  else
    uint64_t mtime_ns = (uint64_t)st.st_mtime * 1000000000ULL +
                        (uint64_t)st.st_mtimensec;
    uint64_t ctime_ns = (uint64_t)st.st_ctime * 1000000000ULL +
                        (uint64_t)st.st_ctimensec;
#  endif
#elif defined(_POSIX_C_SOURCE) && _POSIX_C_SOURCE >= 200809L
    uint64_t mtime_ns = (uint64_t)st.st_mtim.tv_sec * 1000000000ULL +
                        (uint64_t)st.st_mtim.tv_nsec;
    uint64_t ctime_ns = (uint64_t)st.st_ctim.tv_sec * 1000000000ULL +
                        (uint64_t)st.st_ctim.tv_nsec;
#else
    uint64_t mtime_ns = (uint64_t)st.st_mtime * 1000000000ULL;
    uint64_t ctime_ns = (uint64_t)st.st_ctime * 1000000000ULL;
#endif
    h = fnv1a_u64(h, (uint64_t)st.st_ino);
    h = fnv1a_u64(h, (uint64_t)st.st_nlink);
    h = fnv1a_u64(h, (uint64_t)st.st_size);
    h = fnv1a_u64(h, mtime_ns);
    h = fnv1a_u64(h, ctime_ns);
    return h;
}

#endif

static int compare_file_paths(const void *a, const void *b)
{
    return strcmp(*(char *const *)a, *(char *const *)b);
}

static uint64_t file_cache_compute_sig(const wsap_ide *ide, bool *clean)
{
    const wsap_project *proj = ide->project;
    *clean = true;
    uint64_t h = 14695981039346656037ULL;
    if (!proj) return h;
    size_t rc = wsap_project_root_count(proj);
    size_t ec = wsap_project_entry_count(proj);
    h = fnv1a_u64(h, (uint64_t)rc);
    h = fnv1a_u64(h, (uint64_t)ec);
    for (size_t i = 0u; i < rc; i++) {
        const char *rp = wsap_project_root_path(proj, i);
        h = fnv1a_str(h, rp);
#ifdef _WIN32
        if (!wsap_watcher_root_clean(ide->watcher, rp)) *clean = false;
#else
        h = fnv1a_stat_dir(h, rp);
#endif
    }
#ifndef _WIN32
    /* Also stat expanded project subdirectories (capped) to catch changes immediately. */
    size_t stat_dirs = 0u;
    for (size_t i = 0u; i < ec && stat_dirs < 64u; i++) {
        const wsap_project_entry *ent = wsap_project_entry_get(proj, i);
        if (ent && ent->is_dir && ent->is_expanded && ent->depth > 0u && ent->path) {
            h = fnv1a_stat_dir(h, ent->path);
            stat_dirs++;
        }
    }
#endif
    return h;
}

static void file_cache_invalidate(wsap_ide *ide)
{
    wsap_modal_extra *ex = modal_extra_get(ide);
    if (!ex) return;
    ex->cached_files_valid = false;
}

void wsap_modals_invalidate_file_cache(wsap_ide *ide)
{
    file_cache_invalidate(ide);
}

static void picker_clear(wsap_ide *ide)
{
    if (!ide) return;
    for (size_t i = 0u; i < ide->picker_count; i++) {
        free(ide->picker_items[i].label);
        free(ide->picker_items[i].detail);
        free(ide->picker_items[i].payload);
    }
    free(ide->picker_items);
    ide->picker_items = NULL;
    ide->picker_count = 0u;
    ide->picker_selected = 0u;
    wsap_modal_extra *ex = modal_extra_get(ide);
    if (ex) {
        ex->items_gen++;
        if (ex->items_gen == 0u) ex->items_gen = 1u;
        ex->query_gen++;
        if (ex->query_gen == 0u) ex->query_gen = 1u;
        ex->scored_items_gen = 0u;
        ex->scored_query[0] = '\0';
        ex->items_order_dirty = false;
        ex->create_row = false;
        ex->item_masks_count = 0u;
        ex->tracked_items_ptr = NULL;
        ex->tracked_items_count = 0u;
        ex->matched_count = 0u;
    }
}

static bool picker_push(wsap_picker_entry **items, size_t *count, size_t *cap,
                        const char *label, const char *detail,
                        const char *payload, int index)
{
    if (*count == *cap) {
        size_t ncap = *cap ? *cap * 2u : 32u;
        wsap_picker_entry *grown = realloc(*items, ncap * sizeof(*grown));
        if (!grown) return false;
        *items = grown;
        *cap = ncap;
    }
    char *lcopy = strdup(label ? label : "");
    char *dcopy = detail ? strdup(detail) : NULL;
    char *pcopy = payload ? strdup(payload) : NULL;
    if (!lcopy || (detail && !dcopy) || (payload && !pcopy)) {
        free(lcopy);
        free(dcopy);
        free(pcopy);
        return false;
    }
    wsap_picker_entry *e = &(*items)[(*count)++];
    *e = (wsap_picker_entry){
        .label = lcopy, .detail = dcopy, .payload = pcopy, .index = index,
    };
    return true;
}

#define RESTART_SERVER_COMMAND "restart_server:"

/* Offers a restart of every server that runs or failed, with its state. */
static void add_server_commands(const wsap_ide *ide, wsap_picker_entry **items, size_t *count, size_t *cap)
{
    size_t total;
    const wsap_lsp_server_spec *servers = wsap_lsp_servers(&total);
    for (size_t i = 0; i < total; ++i) {
        const char *name = servers[i].command;
        char title[96], detail[400], text[480], payload[96];
        /* A server for several languages has one entry for each of them. */
        if (wsap_lsp_server_named(name, NULL) != &servers[i]) continue;
        enum wsap_lsp_state state = wsap_ide_lsp_state(ide, name, detail, sizeof(detail));
        if (state < WSAP_LSP_STARTING) continue;
        snprintf(title, sizeof(title), "Restart Language Server: %s", name);
        snprintf(text, sizeof(text), "%s · %s", wsap_lsp_state_label(state), detail);
        snprintf(payload, sizeof(payload), RESTART_SERVER_COMMAND "%s", name);
        picker_push(items, count, cap, title, text, payload, (int)*count);
    }
}

static void restart_server_from_picker(wsap_ide *ide, const char *payload)
{
    char message[128];
    const char *name = payload + strlen(RESTART_SERVER_COMMAND);
    snprintf(message, sizeof(message), "Restarting %s", name);
    wsap_ide_restart_lsp_server(ide, name);
    wsap_ide_show_toast(ide, message, NULL);
}

static void add_dock_commands(wsap_ide *ide, wsap_picker_entry **items, size_t *count, size_t *cap)
{
    static const char *edges[WSAP_DOCK_COUNT] = {
        [WSAP_DOCK_LEFT] = "Left", [WSAP_DOCK_RIGHT] = "Right",
        [WSAP_DOCK_BOTTOM] = "Bottom", [WSAP_DOCK_TOP] = "Top",
    };
    bool has_top = ide->dock_panel_count[WSAP_DOCK_TOP] != 0;
    for (int d = 0; d < WSAP_DOCK_CAP; ++d) {
        if (!ide->dock_panel_count[d]) continue;
        bool floating = wsap_is_float(d);
        if (floating && ide->floating[d - WSAP_DOCK_COUNT].home == WSAP_DOCK_TOP)
            has_top = true;
        char title[96], payload[48];
        for (size_t i = 0; i < ide->dock_panel_count[d]; ++i) {
            wsap_dock_panel_id panel = ide->dock_panels[d][i];
            snprintf(title, sizeof(title), "%s %s", floating ? "Dock" : "Float",
                     wsap_dock_panel_title(panel));
            snprintf(payload, sizeof(payload), TOOL_COMMAND "%d", (int)panel);
            picker_push(items, count, cap, title, floating ? "Return to its previous dock"
                        : "Detach this tool into its own window", payload, (int)*count);
        }
        if (ide->dock_panel_count[d] > 1) {
            wsap_dock_panel_id panel = ide->dock_active_panel[d];
            if (floating)
                snprintf(title, sizeof(title), "Dock %s Group", wsap_dock_panel_title(panel));
            else
                snprintf(title, sizeof(title), "Float %s Dock", edges[d]);
            snprintf(payload, sizeof(payload), GROUP_COMMAND "%d", (int)panel);
            picker_push(items, count, cap, title, "Move all tabs together", payload, (int)*count);
        }
    }
    if (has_top) picker_push(items, count, cap, "Toggle Top Dock", NULL,
                             TOP_DOCK_COMMAND, (int)*count);
    picker_push(items, count, cap, "Reset Dock Layout", "Return all tools to their default positions",
                RESET_DOCKS_COMMAND, (int)*count);
}

static bool parse_size_arg(const char *text, size_t *out)
{
    if (!text || !isdigit((unsigned char)text[0]) || !out) return false;
    errno = 0;
    char *end = NULL;
    unsigned long long v = strtoull(text, &end, 10);
    if (errno != 0 || end == text || *end != '\0' || v > SIZE_MAX) return false;
    *out = (size_t)v;
    return true;
}

static bool parse_int64_arg(const char *text, int64_t *out)
{
    if (!text || !text[0] || !out) return false;
    errno = 0;
    char *end = NULL;
    long long v = strtoll(text, &end, 10);
    if (errno != 0 || end == text || *end != '\0') return false;
    *out = (int64_t)v;
    return true;
}

static bool resolve_path(const wsap_ide *ide, const char *input, const char *base_dir,
                         char *out, size_t cap)
{
    if (!input || !input[0] || !out || cap == 0u) return false;
    if (wsap_path_absolute(input)) {
        int n = snprintf(out, cap, "%s", input);
        return n > 0 && (size_t)n < cap;
    }
    const char *root = base_dir;
    if ((!root || !root[0]) && ide && ide->project && wsap_project_root_count(ide->project) > 0u) {
        root = wsap_project_root_path(ide->project, 0u);
    }
    if (!root || !root[0]) {
        int n = snprintf(out, cap, "%s", input);
        return n > 0 && (size_t)n < cap;
    }
    size_t rlen = strlen(root);
    bool has_slash = rlen > 0u && root[rlen - 1u] == '/';
    int n = snprintf(out, cap, has_slash ? "%s%s" : "%s/%s", root, input);
    return n > 0 && (size_t)n < cap;
}

static void parent_dir_of(const char *path, char *out, size_t cap)
{
    if (!out || cap == 0u) return;
    out[0] = '\0';
    if (!path || !path[0]) return;
    const char *slash = strrchr(path, '/');
    if (!slash) return;
    if (slash == path) {
        snprintf(out, cap, "/");
        return;
    }
    size_t len = (size_t)(slash - path);
    if (len >= cap) len = cap - 1u;
    memcpy(out, path, len);
    out[len] = '\0';
}

static size_t modal_visible_count(const wsap_ide *ide)
{
    if (!ide || ide->picker_count == 0u) return 0u;
    if (!modal_uses_fuzzy_filter(ide) || !ide->modal_query[0]) {
        return ide->picker_count;
    }
    if (ide->modal_kind == WSAP_MODAL_PROJECT_SYMBOLS) {
        return ide->picker_count;
    }
    const wsap_modal_extra *ex = modal_extra_get(ide);
    if (ex &&
        ex->tracked_items_ptr == ide->picker_items &&
        ex->tracked_items_count == ide->picker_count &&
        ex->scored_items_gen == ex->items_gen &&
        strcmp(ex->scored_query, ide->modal_query) == 0) {
        return ex->matched_count;
    }
    size_t n = 0u;
    for (size_t i = 0u; i < ide->picker_count; i++) {
        if (ide->picker_items[i].score >= 0) n++;
    }
    return n;
}

static int picker_entry_cmp(const void *a, const void *b)
{
    const wsap_picker_entry *ea = a;
    const wsap_picker_entry *eb = b;
    if (ea->score != eb->score) {
        return (ea->score > eb->score) ? -1 : 1;
    }
    if (ea->index != eb->index) {
        return (ea->index < eb->index) ? -1 : 1;
    }
    return 0;
}

static inline bool picker_entry_less(const wsap_picker_entry *a, const wsap_picker_entry *b)
{
    if (a->score != b->score) return a->score > b->score;
    return a->index < b->index;
}

static inline void picker_swap(wsap_picker_entry *items, wsap_picker_mask *masks,
                               size_t a, size_t b)
{
    if (a == b) return;
    wsap_picker_entry te = items[a];
    items[a] = items[b];
    items[b] = te;
    if (masks) {
        wsap_picker_mask tm = masks[a];
        masks[a] = masks[b];
        masks[b] = tm;
    }
}

static void picker_insertion_sort(wsap_picker_entry *items, wsap_picker_mask *masks,
                                  size_t lo, size_t hi)
{
    for (size_t i = lo + 1u; i < hi; i++) {
        wsap_picker_entry key = items[i];
        wsap_picker_mask km = masks ? masks[i] : (wsap_picker_mask){ 0u, 0u };
        size_t j = i;
        while (j > lo && picker_entry_less(&key, &items[j - 1u])) {
            items[j] = items[j - 1u];
            if (masks) masks[j] = masks[j - 1u];
            j--;
        }
        items[j] = key;
        if (masks) masks[j] = km;
    }
}

static void picker_sift_down(wsap_picker_entry *items, wsap_picker_mask *masks,
                             size_t base, size_t root, size_t len)
{
    for (;;) {
        size_t left = root * 2u + 1u;
        if (left >= len) break;
        size_t largest = root;
        if (picker_entry_less(&items[base + largest], &items[base + left])) {
            largest = left;
        }
        size_t right = left + 1u;
        if (right < len && picker_entry_less(&items[base + largest], &items[base + right])) {
            largest = right;
        }
        if (largest == root) break;
        picker_swap(items, masks, base + root, base + largest);
        root = largest;
    }
}

static void picker_heapsort(wsap_picker_entry *items, wsap_picker_mask *masks,
                            size_t lo, size_t hi)
{
    size_t len = hi - lo;
    if (len < 2u) return;
    for (size_t i = len / 2u; i > 0u; i--) {
        picker_sift_down(items, masks, lo, i - 1u, len);
    }
    for (size_t end = len - 1u; end > 0u; end--) {
        picker_swap(items, masks, lo, lo + end);
        picker_sift_down(items, masks, lo, 0u, end);
    }
}

static void picker_introsort_rec(wsap_picker_entry *items, wsap_picker_mask *masks,
                                 size_t lo, size_t hi, int depth_limit)
{
    while (hi - lo > 16u) {
        if (depth_limit <= 0) {
            picker_heapsort(items, masks, lo, hi);
            return;
        }
        depth_limit--;
        size_t mid = lo + (hi - lo) / 2u;
        size_t last = hi - 1u;
        if (picker_entry_less(&items[mid], &items[lo])) picker_swap(items, masks, lo, mid);
        if (picker_entry_less(&items[last], &items[lo])) picker_swap(items, masks, lo, last);
        if (picker_entry_less(&items[last], &items[mid])) picker_swap(items, masks, mid, last);
        wsap_picker_entry pivot = items[mid];
        size_t i = lo;
        size_t j = last;
        for (;;) {
            while (picker_entry_less(&items[i], &pivot)) i++;
            while (picker_entry_less(&pivot, &items[j])) j--;
            if (i >= j) break;
            picker_swap(items, masks, i, j);
            i++;
            j--;
        }
        size_t split = j + 1u;
        if (split - lo < hi - split) {
            picker_introsort_rec(items, masks, lo, split, depth_limit);
            lo = split;
        } else {
            picker_introsort_rec(items, masks, split, hi, depth_limit);
            hi = split;
        }
    }
    picker_insertion_sort(items, masks, lo, hi);
}

static void picker_sort_paired(wsap_picker_entry *items, wsap_picker_mask *masks, size_t n)
{
    if (!items || n < 2u) return;
    int depth_limit = 0;
    for (size_t k = n; k > 1u; k >>= 1u) depth_limit += 2;
    picker_introsort_rec(items, masks, 0u, n, depth_limit);
}

static bool query_is_ci_extension(const char *prev, const char *next)
{
    if (!prev || !prev[0] || !next) return false;
    size_t plen = strlen(prev);
    return strncasecmp(next, prev, plen) == 0;
}

/* Returns the path that a file row is matched against. The label repeats its
 * last part, which starts at *name. */
static const char *file_row_path(const wsap_picker_entry *entry, size_t *name)
{
    const char *path = entry->detail && *entry->detail ? entry->detail : entry->label;
    *name = (size_t)(basename_of(path) - path);
    return path;
}

/* The row is the last one with the highest index, so it follows every match. */
static bool has_create_row(const wsap_ide *ide)
{
    const wsap_modal_extra *ex = modal_extra_get(ide);
    return ex && ide->modal_kind == WSAP_MODAL_FILE_FINDER && ex->create_row &&
           ex->tracked_items_ptr == ide->picker_items && ex->tracked_items_count == ide->picker_count;
}

/* Writes the file that the query names relative to a project root. Returns
 * false for a query that cannot name a file in the project. */
static bool query_file_name(const char *query, char *out, size_t cap)
{
    query += strspn(query, " \t");
    size_t len = wsap_split_location(query, NULL, NULL);
    if (!len || len >= cap || query[len - 1] == '/') return false;
    memcpy(out, query, len);
    out[len] = '\0';
    if (wsap_path_absolute(out)) return false;
    for (const char *part = out; part; part = strchr(part, '/')) {
        part += *part == '/';
        size_t n = strcspn(part, "/");
        if (!n || (n <= 2 && !strncmp(part, "..", n))) return false;
    }
    return true;
}

/* Copies the query of a file list without the line number at its end. */
static void file_query(const wsap_ide *ide, char out[sizeof(ide->modal_query)])
{
    size_t len = wsap_split_location(ide->modal_query, NULL, NULL);
    memcpy(out, ide->modal_query, len);
    out[len] = '\0';
}

/* Writes the path of the file that the query names. A new file belongs to the
 * project root of the active tab, or to the first root. */
static bool create_file_path(const wsap_ide *ide, char *out, size_t cap)
{
    char name[sizeof(ide->modal_query)];
    const wsap_tab *tab = wsap_ide_active_tab(ide);
    const char *root = tab && tab->path ? wsap_project_root_for_path(ide->project, tab->path) : NULL;
    return query_file_name(ide->modal_query, name, sizeof(name)) && resolve_path(ide, name, root, out, cap);
}

/* Sorts behind every match: no score is lower, and no index is higher. */
static void update_create_row(const wsap_ide *ide, wsap_picker_entry *entry, const char *path)
{
    char label[PATH_MAX + 32], shown[PATH_MAX];
    display_path(ide, path, shown, sizeof(shown));
    snprintf(label, sizeof(label), "Create File: %s", shown);
    char *copy = strdup(label);
    if (copy) {
        free(entry->label);
        entry->label = copy;
    }
    entry->score = 0;
}

/* Keeps one row at the end of the list that offers to create the file named by
 * the query. Adding or removing it leaves the other rows and masks in place. */
static void sync_create_row(wsap_ide *ide, wsap_modal_extra *ex)
{
    char name[sizeof(ide->modal_query)];
    bool wanted = ide->modal_kind == WSAP_MODAL_FILE_FINDER && ide->project &&
                  wsap_project_root_count(ide->project) &&
                  query_file_name(ide->modal_query, name, sizeof(name));
    if (!wanted || ex->create_row) return;
    wsap_picker_entry *items = realloc(ide->picker_items, (ide->picker_count + 1) * sizeof(*items));
    if (!items) return;
    ide->picker_items = items;
    ex->tracked_items_ptr = items;
    char *label = strdup("");
    if (!label) return;
    size_t n = ide->picker_count;
    if (ex->item_masks_count == n && n == ex->item_masks_cap) {
        wsap_picker_mask *masks = realloc(ex->item_masks, (n + 1) * sizeof(*masks));
        if (masks) {
            ex->item_masks = masks;
            ex->item_masks_cap = n + 1;
        }
    }
    if (ex->item_masks_count == n && n < ex->item_masks_cap)
        ex->item_masks[ex->item_masks_count++] = (wsap_picker_mask){ 0 };
    items[n] = (wsap_picker_entry){ .label = label, .index = INT_MAX, .create = true };
    ex->tracked_items_count = ide->picker_count = n + 1;
    ex->create_row = ex->create_row_hidden = true;
}

/* Drops the row from a list that is sorted by index. */
static void remove_create_row(wsap_ide *ide, wsap_modal_extra *ex)
{
    if (!ide->picker_count) return;
    size_t last = ide->picker_count - 1;
    if (!has_create_row(ide) || !ide->picker_items[last].create) return;
    free(ide->picker_items[last].label);
    ex->tracked_items_count = ide->picker_count = last;
    if (ex->item_masks_count > last) ex->item_masks_count = last;
    ex->create_row = false;
}

/* Raises a file visited in this window above files that match about as well. */
enum { RECENT_FILE_BONUS = 15 };

static void score_and_sort_items(wsap_ide *ide)
{
    if (!ide) return;
    wsap_modal_extra *ex = modal_extra_ensure(ide);
    if (!ex) return;

    if (ex->tracked_items_ptr != ide->picker_items ||
        ex->tracked_items_count != ide->picker_count) {
        picker_mark_items_changed(ide);
    }
    sync_create_row(ide, ex);

    if (ide->picker_count == 0u) {
        ex->matched_count = 0u;
        ex->scored_items_gen = ex->items_gen;
        snprintf(ex->scored_query, sizeof(ex->scored_query), "%s", ide->modal_query);
        return;
    }

    /* Project Symbols are pre-scored and sorted by the background symbol worker. */
    if (ide->modal_kind == WSAP_MODAL_PROJECT_SYMBOLS) {
        if (ex->scored_items_gen != ex->items_gen ||
            strcmp(ex->scored_query, ide->modal_query) != 0) {
            ex->query_gen++;
            if (ex->query_gen == 0u) ex->query_gen = 1u;
            ex->scored_items_gen = ex->items_gen;
            snprintf(ex->scored_query, sizeof(ex->scored_query), "%s", ide->modal_query);
        }
        ex->matched_count = ide->picker_count;
        return;
    }

    if (!modal_uses_fuzzy_filter(ide) || !ide->modal_query[0]) {
        if (ex->scored_items_gen == ex->items_gen &&
            ex->scored_query[0] == '\0' && !ex->items_order_dirty) {
            return;
        }
        size_t n = ide->picker_count;
        bool sorted = true;
        for (size_t i = 0u; i < n; i++) {
            ide->picker_items[i].score = 0;
            if (i > 0u && ide->picker_items[i - 1u].index > ide->picker_items[i].index) {
                sorted = false;
            }
        }
        wsap_picker_mask *masks = (ex->item_masks_count == n) ? ex->item_masks : NULL;
        if (!sorted) {
            picker_sort_paired(ide->picker_items, masks, n);
        }
        remove_create_row(ide, ex);
        ex->matched_count = ide->picker_count;
        ex->scored_items_gen = ex->items_gen;
        ex->scored_query[0] = '\0';
        ex->items_order_dirty = false;
        ex->query_gen++;
        if (ex->query_gen == 0u) ex->query_gen = 1u;
        return;
    }

    if (ex->scored_items_gen == ex->items_gen &&
        strcmp(ex->scored_query, ide->modal_query) == 0) {
        return;
    }

    size_t n = ide->picker_count;
    size_t scan_n = n;
    if (ex->scored_items_gen == ex->items_gen &&
        query_is_ci_extension(ex->scored_query, ide->modal_query) &&
        ex->matched_count <= n && !ex->create_row_hidden) {
        scan_n = ex->matched_count;
    }

    wsap_picker_mask *masks = (ex->item_masks_count == n) ? ex->item_masks : NULL;
    const char *query = ide->modal_query;
    uint64_t q_mask = ascii_mask_for_str(query);
    bool files = wsap_modal_lists_files(ide->modal_kind);
    char path_query[sizeof(ide->modal_query)], new_path[PATH_MAX];
    bool create = false;
    if (files) {
        file_query(ide, path_query);
        query = path_query;
        q_mask = ascii_mask_for_str(query) & ~ascii_mask_for_str(" \t");
        create = ex->create_row && create_file_path(ide, new_path, sizeof(new_path));
    }
    size_t matched = 0u;

    for (size_t i = 0u; i < scan_n; i++) {
        wsap_picker_entry *e = &ide->picker_items[i];
        if (e->create) {
            update_create_row(ide, e, create ? new_path : "");
            picker_swap(ide->picker_items, masks, matched++, i);
            continue;
        }
        int best = -1;
        bool may_match_label = true;
        bool may_match_detail = (e->detail && e->detail[0]);
        bool web_search = ide->modal_kind == WSAP_MODAL_THEMES && e->payload &&
                          !strcmp(e->payload, THEME_SEARCH_COMMAND);
        if (masks && !web_search) {
            wsap_picker_mask m = masks[i];
            if ((q_mask & ~(m.label | m.detail)) != 0u) {
                e->score = -1;
                continue;
            }
            may_match_label = ((q_mask & ~m.label) == 0u);
            may_match_detail = may_match_detail && ((q_mask & ~m.detail) == 0u);
        }
        if (files) {
            size_t name;
            const char *path = file_row_path(e, &name);
            best = wsap_file_match_score(query, path, name, NULL, 0, NULL);
            if (best >= 0 && e->recent) best += RECENT_FILE_BONUS;
            if (create && e->payload && !strcmp(e->payload, new_path)) create = false;
            may_match_label = may_match_detail = false;
        }
        if (may_match_label && e->label && e->label[0] && is_subseq_ci(query, e->label)) {
            best = wsap_fuzzy_score(query, e->label, NULL, 0u, NULL);
        }
        if (may_match_detail && is_subseq_ci(query, e->detail)) {
            int s2 = wsap_fuzzy_score(query, e->detail, NULL, 0u, NULL);
            if (s2 > best) best = s2;
        }
        /* Keep the explicit web action available when no local name matches. */
        if (web_search && best < 0) best = 0;
        e->score = best;
        if (best >= 0) {
            if (i != matched) {
                picker_swap(ide->picker_items, masks, matched, i);
            }
            matched++;
        }
    }

    if (matched > 1u) {
        picker_sort_paired(ide->picker_items, masks, matched);
    }
    ex->create_row_hidden = ex->create_row && !create;
    if (ex->create_row_hidden && matched > 0u) ide->picker_items[--matched].score = -1;

    ex->matched_count = matched;
    ex->scored_items_gen = ex->items_gen;
    snprintf(ex->scored_query, sizeof(ex->scored_query), "%s", ide->modal_query);
    ex->items_order_dirty = true;
    ex->query_gen++;
    if (ex->query_gen == 0u) ex->query_gen = 1u;
}

static const wsap_lsp_cmd_item *lsp_cmd_for_payload(const char *payload)
{
    if (!payload) return NULL;
    size_t count = sizeof(WSAP_LSP_CMD_ITEMS) / sizeof(WSAP_LSP_CMD_ITEMS[0]);
    for (size_t i = 0u; i < count; i++) {
        if (WSAP_LSP_CMD_ITEMS[i].payload &&
            strcmp(WSAP_LSP_CMD_ITEMS[i].payload, payload) == 0) {
            return &WSAP_LSP_CMD_ITEMS[i];
        }
    }
    return NULL;
}

static const wsap_lsp_cmd_item *lsp_selected_cmd(const wsap_ide *ide)
{
    if (!ide || ide->modal_kind != WSAP_MODAL_LSP_COMMANDS || !ide->picker_items) {
        return NULL;
    }
    size_t visible = modal_visible_count(ide);
    if (visible == 0u || ide->picker_selected >= visible) return NULL;
    const wsap_picker_entry *entry = &ide->picker_items[ide->picker_selected];
    return lsp_cmd_for_payload(entry->payload);
}

static void lsp_selector_sync_selection(wsap_ide *ide)
{
    if (!ide || ide->modal_kind != WSAP_MODAL_LSP_COMMANDS) return;
    wsap_modal_extra *ex = modal_extra_ensure(ide);
    const wsap_lsp_cmd_item *cmd = lsp_selected_cmd(ide);
    const char *payload = cmd ? cmd->payload : "";
    if (ex && strcmp(ex->lsp_args_payload, payload) != 0) {
        snprintf(ex->lsp_args_payload, sizeof(ex->lsp_args_payload), "%s", payload);
        ide->lsp_args_query[0] = '\0';
    }
    if (!cmd || !cmd->takes_args) {
        ide->lsp_args_query[0] = '\0';
        ide->lsp_args_focused = false;
    }
}

static void lsp_selector_update_focus_hint(wsap_ide *ide)
{
    wsap_modal_extra *ex = modal_extra_get(ide);
    if (!ex || !ex->lsp_focus_hint || ide->modal_kind != WSAP_MODAL_LSP_COMMANDS) return;
    const wsap_lsp_cmd_item *cmd = lsp_selected_cmd(ide);
    bool args_available = cmd && cmd->takes_args;
    bool args_focused = args_available && ide->lsp_args_focused;
    char text[192];
    if (modal_visible_count(ide) == 0u) {
        snprintf(text, sizeof(text), "No matching commands");
    } else if (args_focused) {
        snprintf(text, sizeof(text),
                 "Editing %s arguments · Tab to filter commands", cmd->label);
    } else if (args_available) {
        snprintf(text, sizeof(text),
                 "Tab to edit %s arguments", cmd->label);
    } else {
        snprintf(text, sizeof(text),
                 "This command takes no arguments");
    }
    wui_tk_label_set_text(ex->lsp_focus_hint, text);
}

static void lsp_selector_focus_active_field(wsap_ide *ide)
{
    if (!ide || ide->modal_kind != WSAP_MODAL_LSP_COMMANDS) return;
    wsap_modal_extra *ex = modal_extra_get(ide);
    if (ide->lsp_args_focused && ex && ex->lsp_args_input) {
        wui_tk_widget_focus(wui_tk_input_widget(ex->lsp_args_input));
    } else if (ide->modal_input) {
        wui_tk_widget_focus(wui_tk_input_widget(ide->modal_input));
    }
}

static void lsp_selector_sync_chrome(wsap_ide *ide)
{
    if (!ide || ide->modal_kind != WSAP_MODAL_LSP_COMMANDS) return;
    wsap_modal_extra *ex = modal_extra_get(ide);
    if (!ex) return;
    lsp_selector_update_focus_hint(ide);
    const wsap_lsp_cmd_item *cmd = lsp_selected_cmd(ide);
    bool takes_args = (cmd && cmd->takes_args);
    if (ex->lsp_args_row) {
        wui_tk_widget_set_hidden(ex->lsp_args_row, !takes_args);
    }
    if (ex->lsp_args_input && takes_args) {
        wui_tk_input_set_placeholder(
            ex->lsp_args_input,
            cmd->args_placeholder ? cmd->args_placeholder : "Arguments...");
        const char *cur = wui_tk_input_text(ex->lsp_args_input);
        if (!cur || strcmp(cur, ide->lsp_args_query) != 0) {
            wui_tk_input_set_text(ex->lsp_args_input, ide->lsp_args_query);
        }
        if (ide->lsp_args_focused) {
            wui_tk_widget_focus(wui_tk_input_widget(ex->lsp_args_input));
        }
    } else if (!takes_args && ide->modal_input &&
               ex->lsp_args_input &&
               wui_tk_widget_has_focus(wui_tk_input_widget(ex->lsp_args_input))) {
        wui_tk_widget_focus(wui_tk_input_widget(ide->modal_input));
    }
}

bool wsap_modals_toggle_lsp_arguments_focus(wsap_ide *ide)
{
    if (!ide || ide->modal_kind != WSAP_MODAL_LSP_COMMANDS) return false;
    const wsap_lsp_cmd_item *cmd = lsp_selected_cmd(ide);
    if (!cmd || !cmd->takes_args) {
        if (ide->lsp_args_focused) {
            ide->lsp_args_focused = false;
            lsp_selector_sync_chrome(ide);
            lsp_selector_focus_active_field(ide);
        }
        return false;
    }
    ide->lsp_args_focused = !ide->lsp_args_focused;
    lsp_selector_sync_chrome(ide);
    lsp_selector_focus_active_field(ide);
    return true;
}

static void lsp_args_changed(wui_tk_input *in, void *ud)
{
    wsap_ide *ide = ud;
    if (!ide || !in || ide->modal_kind != WSAP_MODAL_LSP_COMMANDS) return;
    const char *text = wui_tk_input_text(in);
    snprintf(ide->lsp_args_query, sizeof(ide->lsp_args_query), "%s", text ? text : "");
    ide->lsp_args_focused = true;
    lsp_selector_update_focus_hint(ide);
}

static void lsp_args_submitted(wui_tk_input *in, void *ud)
{
    wsap_ide *ide = ud;
    if (!ide || !in || ide->modal_kind != WSAP_MODAL_LSP_COMMANDS) return;
    const char *text = wui_tk_input_text(in);
    snprintf(ide->lsp_args_query, sizeof(ide->lsp_args_query), "%s", text ? text : "");
    wsap_modals_confirm(ide, false);
}

static bool lsp_args_key_capture(wui_tk_widget *widget, const wui_tk_ui_event *event, void *ud)
{
    (void)widget;
    wsap_ide *ide = ud;
    if (!ide || !event || event->kind != WUI_TK_EVENT_KEY || !event->data.key.pressed) {
        return false;
    }
    if (ide->modal_kind != WSAP_MODAL_LSP_COMMANDS) return false;
    const wui_tk_key_event *ke = &event->data.key;
    switch ((wui_tk_ui_key)ke->key) {
    case WUI_TK_UI_KEY_ESCAPE:
        wsap_modals_close(ide);
        return true;
    case WUI_TK_UI_KEY_TAB:
        (void)wsap_modals_toggle_lsp_arguments_focus(ide);
        return true;
    case WUI_TK_UI_KEY_ENTER:
    case WUI_TK_UI_KEY_KP_ENTER:
        if (!ke->repeat) {
            wsap_modal_extra *ex = modal_extra_get(ide);
            if (ex && ex->lsp_args_input) {
                const char *text = wui_tk_input_text(ex->lsp_args_input);
                snprintf(ide->lsp_args_query, sizeof(ide->lsp_args_query), "%s",
                         text ? text : "");
            }
            bool secondary = (ke->mods & (WUI_TK_UI_MOD_SHIFT | WUI_TK_UI_MOD_ALT |
                                          WUI_TK_UI_MOD_CTRL)) != 0u;
            wsap_modals_confirm(ide, secondary);
        }
        return true;
    default:
        break;
    }
    return false;
}

static bool lsp_json_encode_string(const char *text, char *out, size_t cap)
{
    if (!out || cap == 0u) return false;
    out[0] = '\0';
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) return false;
    yyjson_mut_val *val = yyjson_mut_strcpy(doc, text ? text : "");
    if (!val) {
        yyjson_mut_doc_free(doc);
        return false;
    }
    yyjson_mut_doc_set_root(doc, val);
    char *json = yyjson_mut_val_write(val, 0, NULL);
    yyjson_mut_doc_free(doc);
    if (!json) return false;
    size_t len = strlen(json);
    bool ok = len + 1u <= cap;
    if (ok) memcpy(out, json, len + 1u);
    free(json);
    return ok;
}

static void build_key_hint_index(const wsap_keymap *km, const wsap_keybinding **out_hints)
{
    memset(out_hints, 0, (size_t)WSAP_ACT_COUNT * sizeof(*out_hints));
    if (!km) return;
    size_t count = wsap_keymap_count(km);
    /* Walk forward so later override bindings replace earlier defaults. */
    for (size_t i = 0u; i < count; i++) {
        const wsap_keybinding *kb = wsap_keymap_get(km, i);
        if (!kb || kb->is_unbind) continue;
        if (kb->action_id > WSAP_ACT_NONE && kb->action_id < WSAP_ACT_COUNT) {
            out_hints[kb->action_id] = kb;
        }
    }
}

static void append_outline_symbols(struct wsap_syntax *syn, const char *path, size_t max_add,
                                   wsap_picker_entry **items, size_t *count, size_t *cap)
{
    if (!syn || max_add == 0u) return;
    size_t total = wsap_syntax_symbols(syn, NULL, 0u);
    if (total == 0u) return;
    if (total > max_add) total = max_add;
    struct wsap_symbol *syms = calloc(total, sizeof(*syms));
    if (!syms) return;
    size_t got = wsap_syntax_symbols(syn, syms, total);
    if (got > total) got = total;
    for (size_t i = 0u; i < got; i++) {
        char detail[320];
        snprintf(detail, sizeof(detail), "%s  ·  %s:%u", symbol_kind_name(syms[i].kind),
                 basename_of(path), syms[i].start_line + 1u);
        if (picker_push(items, count, cap, syms[i].name, detail, path ? path : "", (int)*count)) {
            wsap_picker_entry *entry = &(*items)[*count - 1];
            entry->line = syms[i].start_line + 1;
            entry->col = syms[i].start_col + 1;
            entry->symbol_kind = syms[i].kind;
            entry->symbol_lang = wsap_syntax_lang(syn);
        }
    }
    free(syms);
}

static void populate_dap_configs(wsap_ide *ide, wsap_picker_entry **items,
                                 size_t *count, size_t *cap)
{
    if (!ide || !ide->dap) return;
    wsap_debug_refresh_suggestions(ide);
    const wsap_dap_config *cfg;
    for (size_t i = 0u; (cfg = wsap_debug_item(ide, i)); i++) {
        const char *label = (cfg->label && cfg->label[0])
            ? cfg->label
            : (cfg->program && cfg->program[0] ? cfg->program : "Debug Session");
        char payload[32];
        snprintf(payload, sizeof(payload), "%zu", i);
        picker_push(items, count, cap, label, cfg->source ? cfg->source : "", payload, (int)i);
    }
}

static void populate_tasks(const wsap_ide *ide, wsap_picker_entry **items,
                           size_t *count, size_t *cap)
{
    if (!ide) return;
    for (size_t i = 0u; i < ide->tasks.count; i++) {
        const wsap_task *t = &ide->tasks.items[i];
        char cmd[512];
        if (!wsap_tasks_build_cmdline(t, cmd, sizeof(cmd))) {
            snprintf(cmd, sizeof(cmd), "%s", t->command ? t->command : "");
        }
        char payload[32];
        snprintf(payload, sizeof(payload), "%zu", i);
        picker_push(items, count, cap, t->label ? t->label : cmd, cmd, payload, (int)i);
    }
}

static void modal_placeholder_for(const wsap_ide *ide, char *out, size_t cap)
{
    const wsap_modal_extra *ex = modal_extra_get(ide);
    if (ex && ex->char_palette_active) {
        snprintf(out, cap, "Search symbol, category, or U+code...");
        return;
    }
    if (ex && ex->snippet_picker_active) {
        snprintf(out, cap, "Search installed VSIX snippets...");
        return;
    }
    switch (ide->modal_kind) {
    case WSAP_MODAL_COMMAND_PALETTE: snprintf(out, cap, "Run a command..."); break;
    case WSAP_MODAL_FILE_FINDER: snprintf(out, cap, "Search files..."); break;
    case WSAP_MODAL_PROJECT_SYMBOLS: snprintf(out, cap, "Search project symbols..."); break;
    case WSAP_MODAL_OUTLINE: snprintf(out, cap, "Filter symbols in active file..."); break;
    case WSAP_MODAL_TAB_SWITCHER: snprintf(out, cap, "Switch tab (Shift+Del to close)..."); break;
    case WSAP_MODAL_RECENT_FILES: snprintf(out, cap, "Search recent files..."); break;
    case WSAP_MODAL_RECENT_PROJECTS: snprintf(out, cap, "Open recent project (Shift+Del to remove)..."); break;
    case WSAP_MODAL_BRANCHES: snprintf(out, cap, "Checkout branch..."); break;
    case WSAP_MODAL_BRANCH_FILTER: snprintf(out, cap, "Filter branches..."); break;
    case WSAP_MODAL_STASHES: snprintf(out, cap, "Apply stash (Shift+Enter to pop)..."); break;
    case WSAP_MODAL_WORKTREES: snprintf(out, cap, "Open worktree..."); break;
    case WSAP_MODAL_UI_FONT: snprintf(out, cap, "Search installed fonts..."); break;
    case WSAP_MODAL_BUFFER_FONT:
    case WSAP_MODAL_TERMINAL_FONT:
        snprintf(out, cap, "Search fonts... Monospace keeps columns aligned.");
        break;
    case WSAP_MODAL_THEMES: snprintf(out, cap, "Select theme..."); break;
    case WSAP_MODAL_WEB_THEMES:
        snprintf(out, cap, "%s", ex && ex->theme_response && ex->theme_response->variants
                 ? "Filter variants..." : "Search Zed and Open VSX...");
        break;
    case WSAP_MODAL_LANGUAGES: snprintf(out, cap, "Select language..."); break;
    case WSAP_MODAL_PYTHON_VENVS: snprintf(out, cap, "Select Python environment..."); break;
    case WSAP_MODAL_ICON_PACKS: snprintf(out, cap, "Select or install icon pack..."); break;
    case WSAP_MODAL_ENCODINGS: snprintf(out, cap, "Select file encoding..."); break;
    case WSAP_MODAL_PROFILES: snprintf(out, cap, "Select settings profile..."); break;
    case WSAP_MODAL_TASKS: snprintf(out, cap, "Run task..."); break;
    case WSAP_MODAL_LSP_COMMANDS: snprintf(out, cap, "Select LSP command..."); break;
    case WSAP_MODAL_DEBUG_SESSIONS: snprintf(out, cap, "Start debug configuration..."); break;
    case WSAP_MODAL_DEBUG_THREADS: snprintf(out, cap, "Select debug thread..."); break;
    case WSAP_MODAL_DIAGNOSTICS: snprintf(out, cap, "Filter diagnostics..."); break;
    case WSAP_MODAL_REFERENCES: snprintf(out, cap, "Filter references..."); break;
    case WSAP_MODAL_GO_TO_LINE: snprintf(out, cap, "line or line:col"); break;
    case WSAP_MODAL_KEYSTROKE: snprintf(out, cap, "Press keys (Enter to confirm, Esc to cancel)..."); break;
    case WSAP_MODAL_NEW_PROCESS:
        if (ide->new_process_tab == 0) snprintf(out, cap, "Command to launch...");
        else if (ide->new_process_tab == 1) snprintf(out, cap, "Process ID (PID) to attach...");
        else if (ide->new_process_tab == 2) snprintf(out, cap, "Find a program, test, or debug configuration...");
        else snprintf(out, cap, "Filter tasks...");
        break;
    case WSAP_MODAL_PROMPT:
        snprintf(out, cap, "%s", ide->modal_title[0] ? ide->modal_title : "Enter value...");
        break;
    default:
        out[0] = '\0';
        break;
    }
}

static void ensure_sym_index_roots(wsap_ide *ide)
{
    if (!ide) return;
    if (!ide->sym_index) {
        ide->sym_index = wsap_symbol_index_create();
        ide->sym_seq = 0u;
    }
    if (!ide->sym_index) return;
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

static void push_project_symbol(wsap_picker_entry **items, size_t *count, size_t *cap,
                                const char *name, const char *rel, const char *path,
                                uint32_t line, uint32_t col, uint8_t kind,
                                enum wsap_lang lang, int score)
{
    if (!picker_push(items, count, cap, name, rel && *rel ? rel : "Untitled",
                     path ? path : "", (int)*count)) return;
    wsap_picker_entry *e = &(*items)[*count - 1u];
    e->score = score;
    e->symbol_kind = kind;
    e->symbol_lang = (uint8_t)lang;
    e->line = line;
    e->col = col;
}

static void merge_active_editor_symbols(const wsap_ide *ide,
                                        const char *query,
                                        wsap_picker_entry **items,
                                        size_t *count,
                                        size_t *cap,
                                        size_t *out_matched)
{
    wsap_editor_view *ev = wsap_ide_active_editor(ide);
    if (!ev || !ev->syntax) return;
    wsap_editor_view_reparse(ev, false);
    const char *path = ev->doc ? editor_document_path(ev->doc) : "";
    const char *rel = (path && path[0]) ? relative_to_root(ide, path) : "";
    size_t total = wsap_syntax_symbols(ev->syntax, NULL, 0u);
    if (total == 0u) return;
    struct wsap_symbol *syms = calloc(total, sizeof(*syms));
    if (!syms) return;
    size_t got = wsap_syntax_symbols(ev->syntax, syms, total);
    size_t qlen = query ? strlen(query) : 0u;
    for (size_t i = 0u; i < got; i++) {
        int score = 0;
        if (qlen > 0u) {
            score = wsap_fuzzy_score(query, syms[i].name, NULL, 0u, NULL);
            if (score < 0) continue;
        } else if (*count >= WSAP_SYMBOL_INDEX_PREVIEW_LIMIT) {
            break;
        }
        if (out_matched) (*out_matched)++;
        push_project_symbol(items, count, cap, syms[i].name, rel, path,
                            syms[i].start_line + 1u, syms[i].start_col + 1u,
                            syms[i].kind, wsap_syntax_lang(ev->syntax), score);
    }
    free(syms);
}

/* Names of symbols have no spaces, so words of a query match in sequence. */
static void symbol_query(const wsap_ide *ide, char out[sizeof(ide->modal_query)])
{
    size_t n = 0;
    for (const char *c = ide->modal_query; *c; ++c)
        if (*c != ' ' && *c != '\t') out[n++] = *c;
    out[n] = '\0';
}

/* Replaces the rows by the matches in the active editor and in the optional
 * snapshot. Adds the number of matches in the editor to *matched. */
static void show_symbols(wsap_ide *ide, const char *query, wsap_symbol_snapshot *snap, size_t *matched)
{
    wsap_picker_entry *items = NULL;
    size_t count = 0, cap = 0;
    merge_active_editor_symbols(ide, query, &items, &count, &cap, matched);
    for (size_t i = 0; snap && i < snap->count; ++i) {
        const wsap_symbol_hit *h = &snap->hits[i];
        if (!*query && count >= WSAP_SYMBOL_INDEX_PREVIEW_LIMIT) {
            snap->partial = true;
            break;
        }
        push_project_symbol(&items, &count, &cap, h->name, h->rel_path, h->path,
                            h->line, h->col, h->kind, h->lang, h->score);
    }
    if (count > 1 && (*query || !snap)) qsort(items, count, sizeof(*items), picker_entry_cmp);

    /* Keep the selected declaration when new results sort ahead of it.
     * While the user is still on the first row, follow the best match. */
    size_t selected = 0;
    if (ide->picker_selected && ide->picker_selected < ide->picker_count) {
        const wsap_picker_entry *prev = &ide->picker_items[ide->picker_selected];
        for (size_t i = 0; i < count; i++) {
            if (items[i].line == prev->line && items[i].col == prev->col &&
                !strcmp(items[i].payload, prev->payload) && !strcmp(items[i].label, prev->label)) {
                selected = i;
                break;
            }
        }
    }
    picker_clear(ide);
    ide->picker_items = items;
    ide->picker_count = count;
    ide->picker_selected = selected;
    picker_mark_items_changed(ide);
    wsap_modal_extra *ex = modal_extra_get(ide);
    if (!ex) return;
    snprintf(ex->shown_symbol_query, sizeof(ex->shown_symbol_query), "%s", query);
    ex->symbols_stale = false;
}

static void dispatch_project_symbol_query(wsap_ide *ide)
{
    if (!ide) return;
    const char *active_path = NULL;
    wsap_editor_view *ev = wsap_ide_active_editor(ide);
    if (ev && ev->doc) {
        active_path = editor_document_path(ev->doc);
    }

    char query[sizeof(ide->modal_query)];
    symbol_query(ide, query);
    wsap_modal_extra *ex = modal_extra_ensure(ide);
    bool search = ide->sym_index && ide->project && wsap_project_root_count(ide->project) > 0;
    if (ex && search && ide->picker_count) {
        /* The worker needs a few milliseconds. Clearing the list until then
         * would make it flash on every key. */
        if (!ex->symbols_stale) ex->symbols_stale_ns = wsap_clock_ns();
        ex->symbols_stale = true;
    } else {
        size_t matched = 0;
        show_symbols(ide, query, NULL, &matched);
        ide->sym_total_matched = matched;
        ide->sym_partial = false;
    }
    if (ex) ex->confirm_symbol = false;
    ide->sym_scanning = search;
    if (search) (void)wsap_symbol_index_query(ide->sym_index, query, active_path);
}

static void activate_modal_input(wsap_ide *ide);

bool wsap_modals_theme_pending(const wsap_ide *ide)
{
    const wsap_modal_extra *ex = modal_extra_get(ide);
    return ex && ide->modal_kind == WSAP_MODAL_WEB_THEMES && ex->theme_job && !ex->theme_response;
}

static void select_theme(wsap_ide *ide, const char *key, bool installed)
{
    wsap_ide_apply_theme(ide, key);
    if (!wsap_ide_save_settings(ide)) {
        wsap_ide_show_toast(ide, "Theme applied, but settings could not be saved", NULL);
    } else if (installed) {
        char message[192];
        snprintf(message, sizeof(message), "Installed %s", ide->theme->name);
        wsap_ide_show_toast(ide, message, NULL);
    }
}

static void install_variant(wsap_ide *ide, const wsap_theme_entry *entry)
{
    if (!wsap_theme_install(&ide->installed_themes, entry)) {
        wsap_modals_close(ide);
        wsap_ide_show_toast(ide, "Could not save the theme library", NULL);
        return;
    }
    /* Closing the picker releases the download and its variants. */
    char key[sizeof(entry->key)];
    snprintf(key, sizeof(key), "%s", entry->key);
    wsap_modals_close(ide);
    select_theme(ide, key, true);
}

static bool poll_theme_picker(wsap_ide *ide)
{
    wsap_modal_extra *ex = modal_extra_get(ide);
    if (!ex) return false;
    const wsap_theme_response *response = wsap_theme_job_poll(ex->theme_job);
    if (!response) return false;
    ex->theme_response = response;
    picker_clear(ide);
    snprintf(ide->modal_title, sizeof(ide->modal_title), "%s", response->status);
    size_t cap = 0;
    if (response->variants) {
        if (!response->variants->next) {
            install_variant(ide, response->variants);
            return true;
        }
        for (const wsap_theme_entry *v = response->variants; v; v = v->next) {
            picker_push(&ide->picker_items, &ide->picker_count, &cap, v->name,
                        v->theme.dark ? "dark" : "light", v->key, (int)ide->picker_count);
        }
        picker_mark_items_changed(ide);
        ide->modal_query[0] = 0;
        activate_modal_input(ide);
    } else {
        for (size_t i = 0; i < response->count; i++) {
            const wsap_theme_result *r = &response->results[i];
            picker_push(&ide->picker_items, &ide->picker_count, &cap,
                        r->label, r->source, "", (int)i);
        }
        picker_mark_items_changed(ide);
        wsap_modals_refresh(ide);
    }
    return true;
}

static bool confirm_web_theme(wsap_ide *ide)
{
    wsap_modal_extra *ex = modal_extra_ensure(ide);
    if (!ex || wsap_modals_theme_pending(ide)) return false;
    const wsap_theme_response *response = ex->theme_response;
    const wsap_picker_entry *item = ide->picker_selected < modal_visible_count(ide)
        ? &ide->picker_items[ide->picker_selected] : NULL;
    if (response && response->variants) {
        if (!item) return false;
        for (const wsap_theme_entry *v = response->variants; v; v = v->next) {
            if (!strcmp(item->payload, v->key)) {
                install_variant(ide, v);
                return true;
            }
        }
        return false;
    }

    wsap_theme_job *job;
    if (response && item && item->index >= 0 && (size_t)item->index < response->count) {
        job = wsap_theme_download_async(&response->results[item->index]);
    } else {
        if (!ide->modal_query[strspn(ide->modal_query, " \t")]) return false;
        job = wsap_theme_search_async(ide->modal_query);
    }
    if (!job) {
        wsap_ide_show_toast(ide, "Could not start the theme request", NULL);
        return false;
    }
    snprintf(ide->modal_title, sizeof(ide->modal_title), "%s",
             item ? "Downloading theme..." : "Searching Zed and Open VSX...");
    wsap_theme_job_release(ex->theme_job);
    ex->theme_job = job;
    ex->theme_response = NULL;
    picker_clear(ide);
    wsap_modals_refresh(ide);
    return true;
}

#define STALE_SYMBOLS_NS (200 * UINT64_C(1000000))

bool wsap_modals_poll_async(wsap_ide *ide)
{
    if (wsap_modals_theme_pending(ide)) return poll_theme_picker(ide);
    if (!ide || ide->modal_kind != WSAP_MODAL_PROJECT_SYMBOLS || !ide->sym_index) {
        return false;
    }
    wsap_symbol_snapshot snap = { 0 };
    if (!wsap_symbol_index_poll(ide->sym_index, &ide->sym_seq, &snap)) {
        return false;
    }

    /* Old rows stay while the worker has nothing to show for the new query, but
     * not for the whole first scan of a large project. */
    wsap_modal_extra *ex = modal_extra_get(ide);
    if (ex && !snap.scanning) ex->symbols_answered = true;
    if (ex && ex->symbols_stale && snap.scanning && !snap.count &&
        wsap_clock_ns() - ex->symbols_stale_ns < STALE_SYMBOLS_NS) {
        wsap_symbol_snapshot_free(&snap);
        return false;
    }

    char query[sizeof(ide->modal_query)];
    symbol_query(ide, query);
    size_t active_matched = 0;
    show_symbols(ide, query, &snap, &active_matched);
    ide->sym_total_matched = active_matched + snap.total_matched;
    ide->sym_scanning = snap.scanning;
    ide->sym_partial = snap.partial;

    wsap_symbol_snapshot_free(&snap);
    wsap_modals_refresh(ide);
    if (ex && ex->confirm_symbol) {
        ex->confirm_symbol = false;
        wsap_modals_confirm(ide, false);
    }
    return true;
}

static bool ci_contains(const char *hay, const char *needle)
{
    if (!hay || !needle || !needle[0]) return false;
    size_t nlen = strlen(needle);
    for (const char *p = hay; *p; p++) {
        size_t k = 0u;
        while (k < nlen && p[k] &&
               tolower((unsigned char)p[k]) == tolower((unsigned char)needle[k])) {
            k++;
        }
        if (k == nlen) return true;
    }
    return false;
}

float wsap_modals_font_sample_size(const wsap_ide *ide)
{
    wsap_modal_extra *ex = modal_extra_get(ide);
    return ex && ex->font_picker && ex->picker_ui_kind == ide->modal_kind ? ex->font_picker->size : 0;
}

/* Rank common coding families first without opening every font on the UI thread.
 * Keep the entire installed list available, including proportional faces. */
static bool prefer_for_code(const char *name)
{
    if (ci_contains(name, "Propo")) return false;
    return ci_contains(name, "mono") || strstr(name, "Code") || ci_contains(name, "courier") ||
           !strcasecmp(name, "Menlo") || !strcasecmp(name, "Monaco") ||
           !strcasecmp(name, "Inconsolata") || !strcasecmp(name, "Consolas");
}

static void populate_fonts(wsap_ide *ide, wsap_modal_kind kind, wsap_picker_entry **items,
                           size_t *count, size_t *cap)
{
    const char *title = kind == WSAP_MODAL_UI_FONT ? "UI Font" :
                        kind == WSAP_MODAL_BUFFER_FONT ? "Buffer Font" : "Terminal Font";
    const char *fallback = kind == WSAP_MODAL_UI_FONT ? "sans-serif" : "monospace";
    const char *current = *wsap_font_picker_setting(&ide->settings, kind).family;
    if (!wsap_font_family_valid(current)) current = fallback;
    snprintf(ide->modal_title, sizeof(ide->modal_title), "%s", title);
    picker_push(items, count, cap, wsap_font_family_label(kind, current), NULL, current, 0);
    if (strcasecmp(current, fallback))
        picker_push(items, count, cap, wsap_font_family_label(kind, fallback), NULL, fallback, 1);

    wui_tk_font_family_list *families = NULL;
    if (!ide->fonts || wui_tk_font_new_family_list(ide->fonts, &families) != WUI_TK_OK) return;
    int groups = kind == WSAP_MODAL_UI_FONT ? 1 : 2;
    for (int group = 0; group < groups; group++) {
        for (size_t i = 0; i < families->count; i++) {
            const char *name = families->names[i];
            if (!wsap_font_family_valid(name) || !strcasecmp(name, current) ||
                !strcasecmp(name, fallback)) continue;
            if (groups == 2 && prefer_for_code(name) != (group == 0)) continue;
            picker_push(items, count, cap, name, NULL, name, (int)*count);
        }
    }
    wui_tk_font_done_family_list(families);
}

static bool push_project_file(const wsap_ide *ide, const char *path, bool recent,
                              wsap_picker_entry **items, size_t *count, size_t *cap)
{
    char shown[PATH_MAX];
    display_path(ide, path, shown, sizeof(shown));
    if (!picker_push(items, count, cap, basename_of(path), shown, path, (int)*count)) return false;
    (*items)[*count - 1].recent = recent;
    return true;
}

/* Lists the files visited in this window first, the latest on top. The active
 * file stays in path order, so that Enter returns to the file before it. The
 * paths are sorted. */
static void add_project_files(const wsap_ide *ide, char **paths, size_t n,
                              wsap_picker_entry **items, size_t *count, size_t *cap)
{
    wsap_recent_file recent[64];
    bool *listed = calloc(n, sizeof(*listed)), *visited = calloc(n, sizeof(*visited));
    size_t total = listed && visited
        ? wsap_ide_recent_files(ide, recent, sizeof(recent) / sizeof(recent[0])) : 0;
    const wsap_tab *active = wsap_ide_active_tab(ide);
    bool ok = true;
    for (size_t i = 0; i < total && ok; ++i) {
        char *const *found = bsearch(&recent[i].path, paths, n, sizeof(*paths), compare_file_paths);
        if (!found) continue;
        size_t at = (size_t)(found - paths);
        visited[at] = true;
        if (active && active->path && !strcmp(active->path, *found)) continue;
        listed[at] = true;
        ok = push_project_file(ide, *found, true, items, count, cap);
    }
    for (size_t i = 0; i < n && ok; ++i) {
        if (listed && listed[i]) continue;
        ok = push_project_file(ide, paths[i], visited && visited[i], items, count, cap);
    }
    free(listed);
    free(visited);
}

static void populate_picker(wsap_ide *ide, wsap_modal_kind kind)
{
    picker_clear(ide);
    wsap_picker_entry *items = NULL;
    size_t count = 0u;
    size_t cap = 0u;

    switch (kind) {
    case WSAP_MODAL_COMMAND_PALETTE: {
        snprintf(ide->modal_title, sizeof(ide->modal_title), "Command Palette");
        const wsap_keybinding *hints[WSAP_ACT_COUNT];
        build_key_hint_index(ide->keymap, hints);
        const wsap_action_info *all = wsap_action_all();
        size_t total = wsap_action_count();
        for (size_t i = 0u; i < total; i++) {
            const wsap_action_info *info = &all[i];
            if (!wsap_recording_action_enabled(ide, info->id)) continue;
            char key_buf[96] = { 0 };
            char detail[256];
            if (info->id > WSAP_ACT_NONE && info->id < WSAP_ACT_COUNT && hints[info->id]) {
                wsap_binding_format_keys(hints[info->id]->strokes,
                                         hints[info->id]->stroke_count,
                                         key_buf, sizeof(key_buf));
                snprintf(detail, sizeof(detail), "%s  [%s]", info->name, key_buf);
            } else {
                snprintf(detail, sizeof(detail), "%s", info->name);
            }
            const char *label = (info->label && info->label[0]) ? info->label : info->name;
            picker_push(&items, &count, &cap, label, detail, info->name, (int)i);
        }
        picker_push(&items, &count, &cap, "Snippets: Insert Snippet...",
                    "Installed local VSIX snippets for the active language",
                    "__snippets__", (int)total);
        picker_push(&items, &count, &cap, THEME_SEARCH_LABEL, "Zed and Open VSX (VS Code)",
                    THEME_SEARCH_COMMAND, (int)total + 1);
        add_dock_commands(ide, &items, &count, &cap);
        add_server_commands(ide, &items, &count, &cap);
        break;
    }

    case WSAP_MODAL_FILE_FINDER: {
        snprintf(ide->modal_title, sizeof(ide->modal_title), "File Finder");
        if (ide->project && wsap_project_root_count(ide->project) > 0u) {
            wsap_modal_extra *ex = modal_extra_ensure(ide);
            bool clean;
            uint64_t sig = file_cache_compute_sig(ide, &clean);
            uint64_t now_ms = wsap_clock_ns() / 1000000u;
            bool inc_ign = ide->project_search_opts.include_ignored;
            bool cache_hit = ex && clean && ex->cached_files_valid &&
                             ex->cached_include_ignored == inc_ign &&
                             ex->cached_root_sig == sig &&
                             now_ms >= ex->cached_time_ms &&
                             (now_ms - ex->cached_time_ms) < WSAP_FILE_CACHE_TTL_MS;
            char **paths = NULL;
            size_t nfiles = 0u;
            if (cache_hit) {
                paths = ex->cached_files;
                nfiles = ex->cached_file_count;
            } else if (wsap_project_list_files(ide->project, inc_ign,
                                               WSAP_MODAL_MAX_FILES, &paths, &nfiles)) {
                /* The initial index breaks fuzzy-score ties. Directory order
                 * differs across filesystems, so assign it once per scan. */
                if (nfiles > 1) qsort(paths, nfiles, sizeof(*paths), compare_file_paths);
                if (ex) {
                    wsap_project_free_file_list(ex->cached_files, ex->cached_file_count);
                    ex->cached_files = paths;
                    ex->cached_file_count = nfiles;
                    ex->cached_root_sig = sig;
                    ex->cached_include_ignored = inc_ign;
                    ex->cached_time_ms = now_ms;
                    ex->cached_files_valid = true;
                }
            }
            if (nfiles) {
                /* Leave room for the "Create File" row. */
                items = malloc((nfiles + 1) * sizeof(*items));
                if (items) cap = nfiles + 1;
                add_project_files(ide, paths, nfiles, &items, &count, &cap);
            }
            if (!ex) wsap_project_free_file_list(paths, nfiles);
        } else if (ide->active_pane) {
            for (size_t i = 0u; i < ide->active_pane->tab_count; i++) {
                const wsap_tab *t = ide->active_pane->tabs[i];
                if (!t || !t->path) continue;
                picker_push(&items, &count, &cap,
                            t->title ? t->title : basename_of(t->path),
                            t->path, t->path, (int)i);
            }
        }
        break;
    }

    case WSAP_MODAL_OUTLINE: {
        snprintf(ide->modal_title, sizeof(ide->modal_title), "Outline Symbols");
        wsap_editor_view *ev = wsap_ide_active_editor(ide);
        if (ev && ev->syntax) {
            wsap_editor_view_reparse(ev, false);
            const char *path = ev->doc ? editor_document_path(ev->doc) : "";
            append_outline_symbols(ev->syntax, path, WSAP_MODAL_MAX_OUTLINE_SYMBOLS,
                                   &items, &count, &cap);
        }
        break;
    }

    case WSAP_MODAL_PROJECT_SYMBOLS: {
        snprintf(ide->modal_title, sizeof(ide->modal_title), "Project Symbols");
        ensure_sym_index_roots(ide);
        dispatch_project_symbol_query(ide);
        return;
    }

    case WSAP_MODAL_TAB_SWITCHER: {
        snprintf(ide->modal_title, sizeof(ide->modal_title), "Tab Switcher");
        if (ide->active_pane) {
            for (size_t i = 0u; i < ide->active_pane->tab_count; i++) {
                const wsap_tab *t = ide->active_pane->tabs[i];
                if (!t) continue;
                bool dirty = t->editor && t->editor->doc && editor_document_modified(t->editor->doc);
                char label[160];
                snprintf(label, sizeof(label), "%s%s", t->title ? t->title : "Untitled",
                         dirty ? " *" : "");
                const char *detail = t->path ? relative_to_root(ide, t->path) :
                                     (i == ide->active_pane->active_index ? "active" : "");
                if (picker_push(&items, &count, &cap, label, detail, "", (int)i)) {
                    items[count - 1u].pinned = t->pinned;
                    items[count - 1u].tab_id = t->id;
                }
            }
        }
        break;
    }

    case WSAP_MODAL_RECENT_FILES: {
        snprintf(ide->modal_title, sizeof(ide->modal_title), "Recent Files");
        wsap_recent_file recent[64];
        size_t n = wsap_ide_recent_files(ide, recent, sizeof(recent) / sizeof(recent[0]));
        for (size_t i = 0; i < n; ++i) {
            const char *path = recent[i].path;
            const wsap_tab *tab = recent[i].tab;
            struct stat st;
            if (!tab && (stat(path, &st) != 0 || !S_ISREG(st.st_mode))) continue;
            bool dirty = tab && tab->editor && editor_document_modified(tab->editor->doc);
            char label[512];
            snprintf(label, sizeof(label), "%s%s", basename_of(path), dirty ? " *" : "");
            const char *detail = wsap_project_root_count(ide->project) > 1
                ? path : relative_to_root(ide, path);
            if (picker_push(&items, &count, &cap, label, detail, path, (int)i) && tab) {
                wsap_picker_entry *row = &items[count - 1];
                row->tab_id = tab->id;
                row->pinned = tab->pinned;
                if (tab->editor && editor_text_locate(editor_document_text(tab->editor->doc),
                        wsap_editor_view_caret_offset(tab->editor), &row->line, NULL))
                    ++row->line;
            }
        }
        break;
    }

    case WSAP_MODAL_RECENT_PROJECTS: {
        snprintf(ide->modal_title, sizeof(ide->modal_title), "Recent Projects");
        for (size_t i = 0u; i < ide->settings.recent_project_count; i++) {
            const char *p = ide->settings.recent_projects[i];
            if (!p || !p[0]) continue;
            picker_push(&items, &count, &cap, basename_of(p), p, p, (int)i);
        }
        break;
    }

    case WSAP_MODAL_BRANCH_FILTER: {
        static const char *const labels[] = { "All branches", "Local branches", "Remote branches" };
        snprintf(ide->modal_title, sizeof(ide->modal_title), "Filter Branches");
        for (int i = 0; i < 3; ++i)
            picker_push(&items, &count, &cap, labels[i],
                        i == ide->branch_filter ? "Current filter" : NULL, labels[i], i);
        break;
    }

    case WSAP_MODAL_BRANCHES: {
        if (ide->branch_filter == 1) snprintf(ide->modal_title, sizeof(ide->modal_title), "Branches (Local)");
        else if (ide->branch_filter == 2) snprintf(ide->modal_title, sizeof(ide->modal_title), "Branches (Remote)");
        else snprintf(ide->modal_title, sizeof(ide->modal_title), "Branches");
        if (ide->git) {
            wsap_git_branch *branches = NULL;
            size_t nb = 0u;
            if (wsap_git_list_branches(ide->git, &branches, &nb) == WSAP_GIT_OK) {
                for (size_t i = 0u; i < nb; i++) {
                    if (ide->branch_filter == 1 && branches[i].is_remote) continue;
                    if (ide->branch_filter == 2 && !branches[i].is_remote) continue;
                    const char *detail = branches[i].is_head ? "current"
                                       : branches[i].is_remote ? "remote" : "local";
                    picker_push(&items, &count, &cap, branches[i].name, detail,
                                branches[i].name, (int)count);
                }
                wsap_git_branches_free(branches, nb);
            }
        }
        break;
    }

    case WSAP_MODAL_STASHES: {
        snprintf(ide->modal_title, sizeof(ide->modal_title), "Git Stashes");
        if (ide->git) {
            wsap_git_stash *stashes = NULL;
            size_t ns = 0u;
            if (wsap_git_list_stashes(ide->git, &stashes, &ns) == WSAP_GIT_OK) {
                for (size_t i = 0u; i < ns; i++) {
                    char short_hash[12];
                    snprintf(short_hash, sizeof(short_hash), "%.7s", stashes[i].hash);
                    char detail[64];
                    snprintf(detail, sizeof(detail), "stash@{%zu}  %s",
                             stashes[i].index, short_hash);
                    char payload[32];
                    snprintf(payload, sizeof(payload), "%zu", stashes[i].index);
                    const char *msg = (stashes[i].message && stashes[i].message[0])
                        ? stashes[i].message : "WIP stash";
                    picker_push(&items, &count, &cap, msg, detail, payload, (int)i);
                }
                wsap_git_stashes_free(stashes, ns);
            }
        }
        break;
    }

    case WSAP_MODAL_WORKTREES: {
        snprintf(ide->modal_title, sizeof(ide->modal_title), "Git Worktrees");
        if (ide->git) {
            wsap_git_worktree *wts = NULL;
            size_t nw = 0u;
            if (wsap_git_list_worktrees(ide->git, &wts, &nw) == WSAP_GIT_OK) {
                for (size_t i = 0u; i < nw; i++) {
                    char detail[1088];
                    snprintf(detail, sizeof(detail), "%s%s",
                             wts[i].path ? wts[i].path : "",
                             wts[i].locked ? " (locked)" : "");
                    picker_push(&items, &count, &cap,
                                wts[i].name ? wts[i].name : "worktree",
                                detail, wts[i].path, (int)i);
                }
                wsap_git_worktrees_free(wts, nw);
            }
        }
        break;
    }

    case WSAP_MODAL_UI_FONT:
    case WSAP_MODAL_BUFFER_FONT:
    case WSAP_MODAL_TERMINAL_FONT:
        populate_fonts(ide, kind, &items, &count, &cap);
        break;

    case WSAP_MODAL_THEMES: {
        snprintf(ide->modal_title, sizeof(ide->modal_title), "Themes");
#ifdef __linux__
        picker_push(&items, &count, &cap, "Follow Desktop",
                    ide->theme == &ide->desktop_theme ? "active · system colors" : "system colors",
                    WSAP_DESKTOP_THEME, (int)count);
#endif
        size_t nt = wsap_theme_count();
        for (size_t i = 0u; i < nt; i++) {
            const wsap_theme *t = wsap_theme_at(i);
            if (!t) continue;
            const char *detail = (ide->theme == t)
                ? (t->dark ? "active · dark" : "active · light")
                : (t->dark ? "dark" : "light");
            picker_push(&items, &count, &cap, t->name, detail, t->name, (int)count);
        }
        picker_push(&items, &count, &cap, THEME_SEARCH_LABEL, "Zed and Open VSX (VS Code)",
                    THEME_SEARCH_COMMAND, (int)count);
        for (const wsap_theme_entry *e = ide->installed_themes; e; e = e->next) {
            char detail[256];
            snprintf(detail, sizeof(detail), "%s%s · %s", ide->theme == &e->theme ? "active · " : "",
                     e->theme.dark ? "dark" : "light", e->source);
            picker_push(&items, &count, &cap, e->name, detail, e->key, (int)count);
        }
        break;
    }

    case WSAP_MODAL_WEB_THEMES:
        snprintf(ide->modal_title, sizeof(ide->modal_title), "Search Themes on Web");
        break;

    case WSAP_MODAL_LANGUAGES: {
        snprintf(ide->modal_title, sizeof(ide->modal_title), "Languages");
        wsap_editor_view *ev = wsap_ide_active_editor(ide);
        enum wsap_lang cur = (ev && ev->syntax) ? wsap_syntax_lang(ev->syntax) : WSAP_LANG_PLAIN;
        for (int i = 0; i < (int)WSAP_LANG_COUNT; i++) {
            enum wsap_lang lang = (enum wsap_lang)i;
            char payload[16];
            snprintf(payload, sizeof(payload), "%d", i);
            picker_push(&items, &count, &cap, wsap_lang_name(lang),
                        (ev && cur == lang) ? "current" : "", payload, i);
        }
        break;
    }

    case WSAP_MODAL_PYTHON_VENVS: {
        const char *root = wsap_ide_python_root(ide);
        const char *cur = wsap_settings_python_venv(&ide->settings, root);
        snprintf(ide->modal_title, sizeof(ide->modal_title), "Python Environment%s%.96s",
                 root ? "  ·  " : "", root ? basename_of(root) : "");
        const wsap_tab *tab = wsap_ide_active_tab(ide);
        const char *fpath = (tab && tab->path) ? tab->path : NULL;
        char *auto_v = wsap_python_detect_venv(root, fpath, NULL);
        char auto_det[320];
        snprintf(auto_det, sizeof(auto_det), "%s%s",
                 auto_v ? auto_v : "system Python",
                 (!cur || !*cur) ? "  (active)" : "");
        picker_push(&items, &count, &cap, "Auto-detect", auto_det, "__auto__", 0);
        free(auto_v);

        char **venvs = NULL;
        size_t nv = wsap_python_list_venvs(root, fpath, &venvs);
        bool selected = false;
        for (size_t i = 0u; i < nv; i++) {
            char det[384];
            bool active = (cur && strcmp(cur, venvs[i]) == 0);
            selected |= active;
            snprintf(det, sizeof(det), "%s%s", venvs[i], active ? "  (selected)" : "");
            picker_push(&items, &count, &cap, basename_of(venvs[i]), det, venvs[i], (int)(i + 1u));
        }
        if (cur && *cur && !selected)
            picker_push(&items, &count, &cap, "Selected environment", cur, cur, (int)(nv + 1u));
        wsap_python_free_venvs(venvs, nv);

        picker_push(&items, &count, &cap, "Custom path...",
                    "Enter venv directory or bin/python path", "__custom__", (int)(nv + 1u));
        break;
    }

    case WSAP_MODAL_ICON_PACKS: {
        snprintf(ide->modal_title, sizeof(ide->modal_title), "Icon Packs");
        bool is_builtin = (!ide->settings.icon_pack || !ide->settings.icon_pack[0]);
        picker_push(&items, &count, &cap, "Codicons (built-in)",
                    is_builtin ? "File and folder icons  (active)" : "File and folder icons",
                    "__builtin__", 0);

        wsap_icon_pack_info *packs = NULL;
        size_t np = wsap_icon_pack_discover(&packs);
        for (size_t i = 0u; i < np; i++) {
            bool active = (ide->settings.icon_pack && packs[i].theme_json_path &&
                           strcmp(ide->settings.icon_pack, packs[i].theme_json_path) == 0);
            char detail[192];
            snprintf(detail, sizeof(detail), "%s · %s%s",
                     packs[i].is_zed ? "Zed" : "VS Code",
                     packs[i].source ? packs[i].source : "Local",
                     active ? "  (active)" : "");
            picker_push(&items, &count, &cap,
                        packs[i].name ? packs[i].name : (packs[i].id ? packs[i].id : "Icon Pack"),
                        detail,
                        packs[i].theme_json_path ? packs[i].theme_json_path : "",
                        (int)(i + 1u));
        }

        static const struct {
            const char *title;
            const char *spec;
            const char *match;
        } k_presets[] = {
            { "Install Catppuccin Icons", "Catppuccin.catppuccin-vsc-icons", "catppuccin" },
            { "Install Material Icon Theme", "PKief.material-icon-theme", "material" },
            { "Install Symbols", "miguelsolorio.symbols", "symbols" },
            { "Install VSCode Icons", "vscode-icons-team.vscode-icons", "vscode-icons" },
        };
        int next_idx = (int)(np + 1u);
        for (size_t k = 0u; k < sizeof(k_presets) / sizeof(k_presets[0]); k++) {
            bool found = false;
            for (size_t i = 0u; i < np; i++) {
                if ((packs[i].id && ci_contains(packs[i].id, k_presets[k].match)) ||
                    (packs[i].name && ci_contains(packs[i].name, k_presets[k].match))) {
                    found = true;
                    break;
                }
            }
            if (!found) {
                char payload[160];
                char detail[160];
                snprintf(payload, sizeof(payload), "__install__:%s", k_presets[k].spec);
                snprintf(detail, sizeof(detail), "Open VSX · %s", k_presets[k].spec);
                picker_push(&items, &count, &cap, k_presets[k].title, detail, payload, next_idx++);
            }
        }
        wsap_icon_pack_info_free(packs, np);

        picker_push(&items, &count, &cap, "Install from VS Code / GitHub / Path...",
                    "publisher.extension, owner/repo, https://..., or local path",
                    "__custom__", next_idx);
        break;
    }

    case WSAP_MODAL_ENCODINGS: {
        snprintf(ide->modal_title, sizeof(ide->modal_title), "Encodings");
        wsap_editor_view *ev = wsap_ide_active_editor(ide);
        struct editor_encoding_info cur = { .encoding = EDITOR_ENCODING_UTF8, .bom = false };
        if (ev && ev->doc) cur = editor_document_encoding(ev->doc);
        size_t ne = sizeof(WSAP_ENCODING_ITEMS) / sizeof(WSAP_ENCODING_ITEMS[0]);
        for (size_t i = 0u; i < ne; i++) {
            const wsap_encoding_item *it = &WSAP_ENCODING_ITEMS[i];
            char detail[96];
            if (ev && cur.encoding == it->encoding && cur.bom == it->bom) {
                snprintf(detail, sizeof(detail), "%s · current", it->detail);
            } else {
                snprintf(detail, sizeof(detail), "%s", it->detail);
            }
            char payload[16];
            snprintf(payload, sizeof(payload), "%zu", i);
            picker_push(&items, &count, &cap, it->label, detail, payload, (int)i);
        }
        break;
    }

    case WSAP_MODAL_PROFILES: {
        snprintf(ide->modal_title, sizeof(ide->modal_title), "Settings Profiles");
        const char *cur = ide->settings.profile_name;
        bool is_default = (!cur || !cur[0] || strcasecmp(cur, "Default") == 0);
        picker_push(&items, &count, &cap, "Default",
                    is_default ? "active · built-in" : "built-in", "", 0);
        for (size_t i = 0u; i < ide->settings.profile_count; i++) {
            const wsap_settings_profile *p = &ide->settings.profiles[i];
            if (!p->name || !p->name[0]) continue;
            bool active = cur && strcmp(cur, p->name) == 0;
            char detail[128];
            snprintf(detail, sizeof(detail), "%s%s",
                     active ? "active · " : "",
                     p->theme_name ? p->theme_name : (p->dark_mode ? "dark" : "light"));
            picker_push(&items, &count, &cap, p->name, detail, p->name, (int)(i + 1u));
        }
        break;
    }

    case WSAP_MODAL_TASKS: {
        snprintf(ide->modal_title, sizeof(ide->modal_title), "Tasks");
        populate_tasks(ide, &items, &count, &cap);
        break;
    }

    case WSAP_MODAL_LSP_COMMANDS: {
        snprintf(ide->modal_title, sizeof(ide->modal_title), "LSP Commands");
        size_t nc = sizeof(WSAP_LSP_CMD_ITEMS) / sizeof(WSAP_LSP_CMD_ITEMS[0]);
        for (size_t i = 0u; i < nc; i++) {
            picker_push(&items, &count, &cap,
                        WSAP_LSP_CMD_ITEMS[i].label,
                        WSAP_LSP_CMD_ITEMS[i].detail,
                        WSAP_LSP_CMD_ITEMS[i].payload, (int)i);
        }
        add_server_commands(ide, &items, &count, &cap);
        break;
    }

    case WSAP_MODAL_DEBUG_SESSIONS: {
        snprintf(ide->modal_title, sizeof(ide->modal_title), "Debug Sessions");
        populate_dap_configs(ide, &items, &count, &cap);
        break;
    }

    case WSAP_MODAL_DEBUG_THREADS: {
        snprintf(ide->modal_title, sizeof(ide->modal_title), "Debug Threads");
        if (ide->dap) {
            size_t nt = 0u;
            const wsap_dap_thread *threads = wsap_dap_threads(ide->dap, &nt);
            int64_t stopped_id = wsap_dap_stopped_thread_id(ide->dap);
            for (size_t i = 0u; i < nt; i++) {
                char detail[96];
                snprintf(detail, sizeof(detail), "id %lld%s",
                         (long long)threads[i].id,
                         (threads[i].id == stopped_id) ? " · stopped" : "");
                char payload[32];
                snprintf(payload, sizeof(payload), "%lld", (long long)threads[i].id);
                picker_push(&items, &count, &cap,
                            (threads[i].name && threads[i].name[0]) ? threads[i].name : "Thread",
                            detail, payload, (int)i);
            }
        }
        break;
    }

    case WSAP_MODAL_DIAGNOSTICS: {
        snprintf(ide->modal_title, sizeof(ide->modal_title), "Diagnostics");
        wsap_editor_view *ev = wsap_ide_active_editor(ide);
        if (ev && ev->diagnostics && ev->doc) {
            const struct editor_text *text = editor_document_text(ev->doc);
            size_t nd = editor_diagnostics_count(ev->diagnostics);
            for (size_t i = 0u; i < nd; i++) {
                struct editor_diagnostic d;
                if (!editor_diagnostics_get(ev->diagnostics, i, &d)) continue;
                uint32_t line = 0u;
                uint64_t col = 0u;
                editor_text_locate(text, d.range.start, &line, &col);
                char detail[160];
                snprintf(detail, sizeof(detail), "%s  %s  Ln %u, Col %llu",
                         severity_name(d.severity),
                         d.source ? d.source : "",
                         line + 1u,
                         (unsigned long long)(col + 1u));
                char payload[32];
                snprintf(payload, sizeof(payload), "%llu", (unsigned long long)d.range.start);
                picker_push(&items, &count, &cap,
                            d.message ? d.message : "(no message)",
                            detail, payload, (int)i);
            }
        }
        break;
    }

    case WSAP_MODAL_REFERENCES:
        snprintf(ide->modal_title, sizeof(ide->modal_title), "References");
        break;

    case WSAP_MODAL_GO_TO_LINE:
        snprintf(ide->modal_title, sizeof(ide->modal_title), "Go to Line");
        break;

    case WSAP_MODAL_KEYSTROKE:
        snprintf(ide->modal_title, sizeof(ide->modal_title), "Record Keystroke");
        ide->keystroke_recording = true;
        break;

    case WSAP_MODAL_NEW_PROCESS: {
        if (ide->new_process_tab == 0) {
            snprintf(ide->modal_title, sizeof(ide->modal_title), "New Process — Launch");
            picker_push(&items, &count, &cap, "Enter command line above and press Enter",
                        "Runs inside a new terminal tab", "", 0);
        } else if (ide->new_process_tab == 1) {
            snprintf(ide->modal_title, sizeof(ide->modal_title), "New Process — Attach");
            picker_push(&items, &count, &cap, "Enter process ID (PID) above and press Enter",
                        "Attaches debugger via DAP", "", 0);
        } else if (ide->new_process_tab == 2) {
            snprintf(ide->modal_title, sizeof(ide->modal_title), "New Process — Debug");
            populate_dap_configs(ide, &items, &count, &cap);
        } else {
            snprintf(ide->modal_title, sizeof(ide->modal_title), "New Process — Task");
            populate_tasks(ide, &items, &count, &cap);
        }
        break;
    }

    case WSAP_MODAL_PROMPT:
    case WSAP_MODAL_NONE:
    default:
        break;
    }

    ide->picker_items = items;
    ide->picker_count = count;
    ide->picker_selected = 0u;
    picker_mark_items_changed(ide);
}

void wsap_modals_reload_picker(wsap_ide *ide, wsap_modal_kind kind)
{
    if (!ide || ide->modal_kind != kind) return;
    if (kind == WSAP_MODAL_DIAGNOSTICS || kind == WSAP_MODAL_OUTLINE) {
        wsap_tab *tab = wsap_ide_active_tab(ide);
        wsap_modal_extra *ex = modal_extra_get(ide);
        if (!ex || !tab || !tab->editor || tab->id != ex->target_tab_id) return;
        ex->target_revision = editor_document_revision(tab->editor->doc);
    }
    size_t selected = ide->picker_selected;
    char *label = NULL, *payload = NULL;
    if (selected < ide->picker_count) {
        wsap_picker_entry *entry = &ide->picker_items[selected];
        label = entry->label;
        payload = entry->payload;
        entry->label = entry->payload = NULL;
    }
    populate_picker(ide, kind);
    if (label) {
        score_and_sort_items(ide);
        size_t visible = modal_visible_count(ide);
        for (size_t i = 0; i < visible; ++i) {
            const wsap_picker_entry *entry = &ide->picker_items[i];
            if (strcmp(entry->label ? entry->label : "", label) ||
                strcmp(entry->payload ? entry->payload : "", payload ? payload : "")) continue;
            ide->picker_selected = i;
            if (i >= selected) break;
        }
    }
    free(label);
    free(payload);
    wsap_modals_refresh(ide);
}

static void new_process_tab_click(wui_tk_button *btn, void *ud)
{
    wsap_ide *ide = ud;
    if (!ide || !btn) return;
    int tab = (int)(intptr_t)wui_tk_button_widget(btn)->userdata;
    ide->new_process_tab = tab;
    ide->modal_query[0] = '\0';
    if (ide->modal_input) {
        char ph[128];
        modal_placeholder_for(ide, ph, sizeof(ph));
        wui_tk_input_set_placeholder(ide->modal_input, ph);
        wui_tk_input_set_text(ide->modal_input, "");
    }
    populate_picker(ide, WSAP_MODAL_NEW_PROCESS);
    wsap_modals_refresh(ide);
}

static void modal_input_changed(wui_tk_input *in, void *ud)
{
    wsap_ide *ide = ud;
    if (!ide || !in || ide->modal_kind == WSAP_MODAL_NONE) return;
    if (ide->modal_kind == WSAP_MODAL_KEYSTROKE && ide->keystroke_recording) {
        wui_tk_input_set_text(in, ide->modal_query);
        return;
    }
    const char *text = wui_tk_input_text(in);
    snprintf(ide->modal_query, sizeof(ide->modal_query), "%s", text ? text : "");
    ide->picker_selected = 0u;
    if (ide->modal_kind == WSAP_MODAL_PROJECT_SYMBOLS) {
        dispatch_project_symbol_query(ide);
    } else if (ide->modal_kind == WSAP_MODAL_WEB_THEMES && !modal_uses_fuzzy_filter(ide)) {
        wsap_modal_extra *ex = modal_extra_get(ide);
        if (ex && ex->theme_job) {
            wsap_theme_job_release(ex->theme_job);
            ex->theme_job = NULL;
            ex->theme_response = NULL;
            populate_picker(ide, WSAP_MODAL_WEB_THEMES);
        }
    }
    wsap_modals_refresh(ide);
}

static void modal_input_submitted(wui_tk_input *in, void *ud)
{
    wsap_ide *ide = ud;
    if (!ide || !in || ide->modal_kind == WSAP_MODAL_NONE) return;
    if (ide->modal_kind != WSAP_MODAL_KEYSTROKE) {
        const char *text = wui_tk_input_text(in);
        snprintf(ide->modal_query, sizeof(ide->modal_query), "%s", text ? text : "");
    }
    wsap_modals_confirm(ide, false);
}

void wsap_modals_keystroke_action(wsap_ide *ide, wsap_action_id action)
{
    if (!ide || ide->modal_kind != WSAP_MODAL_KEYSTROKE) return;
    switch (action) {
    case WSAP_ACT_KEYSTROKE_INPUT_CLEAR_KEYSTROKES:
        ide->modal_query[0] = '\0';
        if (ide->modal_input) wui_tk_input_set_text(ide->modal_input, "");
        break;
    case WSAP_ACT_KEYSTROKE_INPUT_START_RECORDING:
        ide->keystroke_recording = true;
        break;
    case WSAP_ACT_KEYSTROKE_INPUT_STOP_RECORDING:
        ide->keystroke_recording = false;
        break;
    default:
        return;
    }
    wsap_modals_refresh(ide);
}

#ifdef __APPLE__
#define PICKER_PREVIEW_KEY "Cmd+Option+P"
#define PICKER_SPLIT_KEY "Cmd+Enter"
#define PICKER_PREVIEW_MODS (WUI_TK_UI_MOD_SUPER | WUI_TK_UI_MOD_ALT)
#else
#define PICKER_PREVIEW_KEY "Ctrl+Alt+P"
#define PICKER_SPLIT_KEY "Ctrl+Enter"
#define PICKER_PREVIEW_MODS (WUI_TK_UI_MOD_CTRL | WUI_TK_UI_MOD_ALT)
#endif

static bool picker_has_preview(wsap_modal_kind kind)
{
    return kind == WSAP_MODAL_PROJECT_SYMBOLS || wsap_modal_lists_files(kind) ||
           kind == WSAP_MODAL_OUTLINE || kind == WSAP_MODAL_REFERENCES;
}

static void update_picker_preview(wsap_ide *ide, wsap_modal_extra *ex, size_t visible)
{
    if (ex && ex->font_picker) {
        const char *family = ide->picker_selected < visible ? ide->picker_items[ide->picker_selected].payload : NULL;
        wsap_font_picker_select(ex->font_picker, family);
        return;
    }
    if (!ex || !ide->settings.finder_preview || !ex->symbol_preview) return;
    if (ide->picker_selected >= visible || ide->picker_items[ide->picker_selected].create) {
        wsap_symbol_preview_update(ex->symbol_preview, NULL);
        return;
    }
    wsap_picker_entry entry = ide->picker_items[ide->picker_selected];
    uint32_t line = 0;
    if (wsap_modal_lists_files(ide->modal_kind)) wsap_split_location(ide->modal_query, &line, NULL);
    if (line) entry.line = line;
    wsap_symbol_preview_update(ex->symbol_preview, &entry);
}

static void toggle_picker_preview(wui_tk_button *button, void *ud)
{
    (void)button;
    wsap_ide *ide = ud;
    wsap_modal_extra *ex = modal_extra_get(ide);
    if (!ex || !picker_has_preview(ide->modal_kind) || !ex->symbol_preview) return;
    ide->settings.finder_preview = !ide->settings.finder_preview;
    wsap_modals_refresh(ide);
    wui_tk_widget_focus(wui_tk_input_widget(ide->modal_input));
    if (!ide->headless && !wsap_ide_save_settings(ide))
        wsap_ide_show_toast(ide, "Could not save the preview setting", NULL);
}

static bool modal_input_key_capture(wui_tk_widget *widget, const wui_tk_ui_event *event, void *ud)
{
    wsap_ide *ide = ud;
    if (!ide || !event || event->kind != WUI_TK_EVENT_KEY || !event->data.key.pressed) {
        return false;
    }
    if (ide->modal_kind == WSAP_MODAL_NONE) return false;

    const wui_tk_key_event *ke = &event->data.key;
    if (ide->modal_kind == WSAP_MODAL_BRANCHES || ide->modal_kind == WSAP_MODAL_BRANCH_FILTER) {
        if (ide->modal_kind == WSAP_MODAL_BRANCH_FILTER && ke->key == WUI_TK_UI_KEY_ESCAPE) {
            wsap_modals_toggle_branch_filter(ide);
            return true;
        }
        wsap_keystroke stroke;
        if (ke->mods && wsap_ide_key_to_stroke(ke, &stroke)) {
            wsap_ctx_kv pairs[8];
            wsap_context_env env;
            wsap_key_match match = {0};
            wsap_ide_fill_context(ide, NULL, NULL, pairs, 8, NULL, &env);
            if (wsap_keymap_resolve(ide->keymap, NULL, 0, &stroke, &env, &match, NULL, 0, NULL)
                    == WSAP_KEY_MATCH &&
                (match.action_id == WSAP_ACT_BRANCH_PICKER_TOGGLE_FILTER_MENU ||
                 (ide->modal_kind == WSAP_MODAL_BRANCHES &&
                  match.action_id == WSAP_ACT_BRANCH_PICKER_CYCLE_BRANCH_FILTER))) {
                if (!ke->repeat) wsap_dispatch_action(ide, match.action_id, NULL);
                return true;
            }
        }
    }
    if (ke->key == WUI_TK_UI_KEY_ESCAPE) {
        wsap_modals_close(ide);
        return true;
    }

    uint32_t mods = ke->mods & (WUI_TK_UI_MOD_CTRL | WUI_TK_UI_MOD_SUPER |
                                WUI_TK_UI_MOD_ALT | WUI_TK_UI_MOD_SHIFT);
    if (wsap_modal_lists_files(ide->modal_kind) &&
        (ke->key == WUI_TK_UI_KEY_ENTER || ke->key == WUI_TK_UI_KEY_KP_ENTER) &&
        (mods == WUI_TK_UI_MOD_CTRL || mods == WUI_TK_UI_MOD_SUPER)) {
        if (!ke->repeat) wsap_modals_confirm(ide, true);
        return true;
    }
    if (picker_has_preview(ide->modal_kind) && mods == PICKER_PREVIEW_MODS &&
        (ke->text == 'p' || ke->text == 'P' || ke->keycode == 'p' || ke->keycode == 'P')) {
        if (!ke->repeat) toggle_picker_preview(NULL, ide);
        return true;
    }

    if (ide->modal_kind == WSAP_MODAL_KEYSTROKE && ide->keystroke_recording) {
        if (!mods && ke->key == WUI_TK_UI_KEY_DELETE) {
            wsap_modals_keystroke_action(ide, WSAP_ACT_KEYSTROKE_INPUT_CLEAR_KEYSTROKES);
            return true;
        }
        if (!mods && (ke->key == WUI_TK_UI_KEY_ENTER || ke->key == WUI_TK_UI_KEY_KP_ENTER)) {
            wsap_modals_confirm(ide, false);
            return true;
        }
        wsap_keystroke ks;
        if (wsap_ide_key_to_stroke(ke, &ks)) {
            if (wsap_keystroke_format(&ks, ide->modal_query, sizeof(ide->modal_query)) > 0u) {
                if (ide->modal_input) wui_tk_input_set_text(ide->modal_input, ide->modal_query);
                wsap_modals_refresh(ide);
            }
            return true;
        }
        return false;
    }

    switch ((wui_tk_ui_key)ke->key) {
    case WUI_TK_UI_KEY_TAB:
        if (!mods && widget == wui_tk_input_widget(ide->modal_input) &&
            ide->modal_state && ide->modal_state->font_picker) {
            wsap_font_picker_focus(ide->modal_state->font_picker);
            return true;
        }
        if (ide->modal_kind == WSAP_MODAL_LSP_COMMANDS) {
            (void)wsap_modals_toggle_lsp_arguments_focus(ide);
            return true;
        }
        break;
    case WUI_TK_UI_KEY_UP:
        wsap_modals_move_selection(ide, -1, 0);
        return true;
    case WUI_TK_UI_KEY_DOWN:
        wsap_modals_move_selection(ide, 1, 0);
        return true;
    case WUI_TK_UI_KEY_PAGE_UP:
        wsap_modals_move_selection(ide, -10, 0);
        return true;
    case WUI_TK_UI_KEY_PAGE_DOWN:
        wsap_modals_move_selection(ide, 10, 0);
        return true;
    case WUI_TK_UI_KEY_HOME:
        if (ke->mods & WUI_TK_UI_MOD_CTRL) {
            wsap_modals_move_selection(ide, 0, -1);
            return true;
        }
        break;
    case WUI_TK_UI_KEY_END:
        if (ke->mods & WUI_TK_UI_MOD_CTRL) {
            wsap_modals_move_selection(ide, 0, 1);
            return true;
        }
        break;
    case WUI_TK_UI_KEY_DELETE:
        if (ke->mods & WUI_TK_UI_MOD_SHIFT) {
            wsap_modals_remove_selected(ide);
            return true;
        }
        break;
    case WUI_TK_UI_KEY_ENTER:
    case WUI_TK_UI_KEY_KP_ENTER:
        if (!ke->repeat) {
            if (ide->modal_input) {
                const char *text = wui_tk_input_text(ide->modal_input);
                snprintf(ide->modal_query, sizeof(ide->modal_query), "%s", text ? text : "");
            }
            bool secondary = (ke->mods & (WUI_TK_UI_MOD_SHIFT | WUI_TK_UI_MOD_ALT |
                                          WUI_TK_UI_MOD_CTRL)) != 0u;
            wsap_modals_confirm(ide, secondary);
            return true;
        }
        return true;
    default:
        if ((ke->mods & WUI_TK_UI_MOD_CTRL) != 0u &&
            (ke->mods & (WUI_TK_UI_MOD_ALT | WUI_TK_UI_MOD_SUPER)) == 0u) {
            if (ke->text == 'n' || ke->text == 'N') {
                wsap_modals_move_selection(ide, 1, 0);
                return true;
            }
            if (ke->text == 'p' || ke->text == 'P') {
                wsap_modals_move_selection(ide, -1, 0);
                return true;
            }
        }
        break;
    }
    return false;
}

static void bind_modal_input(wsap_ide *ide)
{
    if (!ide || !ide->modal_input) return;
    wui_tk_input_on_change(ide->modal_input, modal_input_changed, ide);
    wui_tk_input_on_submit(ide->modal_input, modal_input_submitted, ide);
    wui_tk_widget_set_key_capture(wui_tk_input_widget(ide->modal_input),
                                  modal_input_key_capture, ide);
}

static void toast_action_click(wui_tk_button *btn, void *ud)
{
    (void)btn;
    wsap_ide *ide = ud;
    if (!ide || !ide->toast_action_name[0]) return;
    char action_name[64];
    snprintf(action_name, sizeof(action_name), "%s", ide->toast_action_name);
    ide->toast_text[0] = '\0';
    ide->toast_action_name[0] = '\0';
    ide->toast_until_ms = 0u;
    wsap_modals_refresh_toast(ide);
    wsap_action_id id = wsap_action_find(action_name);
    if (id != WSAP_ACT_NONE) {
        wsap_dispatch_action(ide, id, NULL);
    }
}

static void activate_modal_input(wsap_ide *ide)
{
    ide->focus_part = WSAP_FOCUS_MODAL;
    if (wsap_is_float(ide->focused_dock)) wsap_dock_raise(ide, -1);
    if (ide->modal_input) {
        bind_modal_input(ide);
        char ph[128];
        modal_placeholder_for(ide, ph, sizeof(ph));
        wui_tk_input_set_placeholder(ide->modal_input, ph);
        wui_tk_input_set_text(ide->modal_input, ide->modal_query);
    }
    wsap_modals_refresh(ide);
    if (ide->modal_input) {
        wui_tk_widget_focus(wui_tk_input_widget(ide->modal_input));
    }
}

static void cancel_symbol_scan_if_active(wsap_ide *ide)
{
    if (ide->modal_kind == WSAP_MODAL_PROJECT_SYMBOLS && ide->sym_index) {
        wsap_symbol_index_cancel(ide->sym_index);
        wsap_symbol_index_invalidate_files(ide->sym_index);
    }
    ide->sym_scanning = false;
    ide->sym_partial = false;
    ide->sym_total_matched = 0u;
}

typedef struct ref_item {
    char *path;
    uint32_t line;
    uint32_t col;
    size_t orig_index;
} ref_item;

static int ref_item_cmp(const void *a, const void *b)
{
    const ref_item *ra = a;
    const ref_item *rb = b;
    int pcmp = strcmp(ra->path, rb->path);
    if (pcmp != 0) return pcmp;
    if (ra->line != rb->line) return (ra->line < rb->line) ? -1 : 1;
    if (ra->col != rb->col) return (ra->col < rb->col) ? -1 : 1;
    if (ra->orig_index != rb->orig_index) {
        return (ra->orig_index < rb->orig_index) ? -1 : 1;
    }
    return 0;
}

static void format_snippet(const char *raw, size_t raw_len, char *out, size_t out_cap)
{
    if (!out || out_cap == 0u) return;
    out[0] = '\0';
    if (!raw || raw_len == 0u) return;

    size_t start = 0u;
    while (start < raw_len && (raw[start] == ' ' || raw[start] == '\t' ||
                               raw[start] == '\r' || raw[start] == '\n')) {
        start++;
    }
    size_t end = raw_len;
    while (end > start && (raw[end - 1u] == ' ' || raw[end - 1u] == '\t' ||
                           raw[end - 1u] == '\r' || raw[end - 1u] == '\n')) {
        end--;
    }
    if (start >= end) return;

    size_t src_len = end - start;
    const size_t max_content = (out_cap > 4u) ? (out_cap - 4u) : (out_cap - 1u);
    bool truncated = false;
    size_t copy_len = src_len;
    if (copy_len > max_content) {
        copy_len = max_content;
        truncated = true;
        /* Back up across trailing UTF-8 continuation bytes so truncation keeps codepoints intact. */
        while (copy_len > 0u && ((unsigned char)raw[start + copy_len] & 0xC0u) == 0x80u) {
            copy_len--;
        }
    }
    for (size_t i = 0u; i < copy_len; i++) {
        unsigned char c = (unsigned char)raw[start + i];
        out[i] = (c < 0x20u || c == 0x7Fu) ? ' ' : (char)c;
    }
    if (truncated && copy_len + 3u < out_cap) {
        memcpy(out + copy_len, "...", 3u);
        copy_len += 3u;
    }
    out[copy_len] = '\0';
}

typedef struct ref_snippet_reader {
    FILE *fp;
    char path[PATH_MAX];
    uint32_t next_line;
    bool failed;
} ref_snippet_reader;

static void ref_snippet_reader_close(ref_snippet_reader *r)
{
    if (r->fp) {
        fclose(r->fp);
        r->fp = NULL;
    }
    r->path[0] = '\0';
    r->next_line = 0u;
    r->failed = false;
}

static void ref_snippet_read_file(ref_snippet_reader *r, const char *path,
                                  uint32_t line_0based, char *out, size_t out_cap)
{
    if (!out || out_cap == 0u) return;
    out[0] = '\0';
    if (!path || !path[0]) return;

    if (strcmp(r->path, path) != 0 || line_0based < r->next_line) {
        ref_snippet_reader_close(r);
        snprintf(r->path, sizeof(r->path), "%s", path);
        r->fp = fopen(path, "rb");
        r->failed = (r->fp == NULL);
    }
    if (r->failed || !r->fp) return;

    while (r->next_line < line_0based) {
        int ch = fgetc(r->fp);
        if (ch == EOF) {
            r->failed = true;
            return;
        }
        if (ch == '\n') r->next_line++;
    }

    char buf[512];
    size_t len = 0u;
    int ch;
    while ((ch = fgetc(r->fp)) != EOF && ch != '\n') {
        if (len + 1u < sizeof(buf)) {
            buf[len++] = (char)ch;
        }
    }
    if (ch == '\n') {
        r->next_line++;
    } else {
        r->failed = true;
    }
    format_snippet(buf, len, out, out_cap);
}

static void read_ref_snippet(const wsap_ide *ide, ref_snippet_reader *r,
                             const char *path, uint32_t line_0based,
                             char *out, size_t out_cap)
{
    out[0] = '\0';
    const struct editor_document *doc = wsap_ide_find_open_document(ide, path);
    if (doc) {
        const struct editor_text *text = editor_document_text(doc);
        struct editor_line li;
        if (editor_text_line(text, line_0based, &li)) {
            char buf[512];
            uint64_t want = li.length < sizeof(buf) ? li.length : sizeof(buf);
            uint64_t got = editor_text_copy(text, li.start, want, buf);
            format_snippet(buf, (size_t)got, out, out_cap);
        }
        return;
    }
    ref_snippet_read_file(r, path, line_0based, out, out_cap);
}

static void open_modal(wsap_ide *ide, wsap_modal_kind kind, bool keep_query)
{
    if (!ide) return;
    if (kind == WSAP_MODAL_NONE) {
        wsap_modals_close(ide);
        return;
    }
    if (kind == WSAP_MODAL_PROMPT) {
        wsap_modals_open_prompt(ide, ide->prompt_kind, ide->modal_title, ide->modal_query);
        return;
    }
    wsap_modal_extra *ex = modal_extra_ensure(ide);
    if (!ex) return;
    cancel_symbol_scan_if_active(ide);
    modal_prepare_open(ide, ex);
    if (kind == WSAP_MODAL_LSP_COMMANDS) {
        ex->lsp_args_payload[0] = '\0';
        ide->lsp_args_focused = false;
        ide->lsp_args_query[0] = '\0';
    }
    set_modal_input_hidden(ide, false);
    ide->prompt_kind = WSAP_PROMPT_NONE;
    ide->keystroke_recording = false;
    ide->modal_kind = kind;
    if (!keep_query) ide->modal_query[0] = '\0';
    if (modal_is_picker(kind) && kind != WSAP_MODAL_NEW_PROCESS &&
        kind != WSAP_MODAL_REFERENCES && kind != WSAP_MODAL_BRANCH_FILTER) {
        ide->last_picker_kind = kind;
    }
    populate_picker(ide, kind);
    activate_modal_input(ide);
}

void wsap_modals_open(wsap_ide *ide, wsap_modal_kind kind)
{
    if (kind == WSAP_MODAL_DEBUG_SESSIONS || kind == WSAP_MODAL_NEW_PROCESS)
        (void)wsap_ide_reload_debug_configs(ide);
    open_modal(ide, kind, false);
}

static void set_branch_filter(wsap_ide *ide, int filter)
{
    const char *label = filter == 0 ? "Branches: All" :
                        filter == 1 ? "Branches: Local" : "Branches: Remote";
    ide->branch_filter = filter;
    wsap_ide_show_toast(ide, label, NULL);
}

void wsap_modals_cycle_branch_filter(wsap_ide *ide)
{
    if (!ide) return;
    set_branch_filter(ide, (ide->branch_filter + 1) % 3);
    wsap_modals_reload_picker(ide, WSAP_MODAL_BRANCHES);
}

static void finish_branch_filter(wsap_ide *ide, int filter)
{
    wsap_modal_extra *ex = modal_extra_get(ide);
    if (!ex || (!ex->branch_query && filter < 0)) {
        wsap_modals_close(ide);
        return;
    }
    snprintf(ide->modal_query, sizeof(ide->modal_query), "%s", ex->branch_query ? ex->branch_query : "");
    size_t row = ex->branch_selection;
    bool keep_row = filter < 0 || filter == ide->branch_filter;
    if (filter >= 0) set_branch_filter(ide, filter);
    open_modal(ide, WSAP_MODAL_BRANCHES, true);
    if (keep_row && row < modal_visible_count(ide)) {
        ide->picker_selected = row;
        wsap_modals_refresh(ide);
    }
}

void wsap_modals_toggle_branch_filter(wsap_ide *ide)
{
    if (!ide) return;
    if (ide->modal_kind == WSAP_MODAL_BRANCH_FILTER) {
        finish_branch_filter(ide, -1);
        return;
    }
    wsap_modal_extra *ex = modal_extra_ensure(ide);
    if (!ex) return;
    bool from_branches = ide->modal_kind == WSAP_MODAL_BRANCHES;
    char *query = from_branches ? strdup(ide->modal_query) : NULL;
    if (from_branches && !query) return;
    size_t row = from_branches ? ide->picker_selected : 0;
    open_modal(ide, WSAP_MODAL_BRANCH_FILTER, false);
    ex->branch_query = query;
    ex->branch_selection = row;
    ide->picker_selected = (size_t)ide->branch_filter;
    wsap_modals_refresh(ide);
}

void wsap_modals_open_font_size(wsap_ide *ide, wsap_modal_kind kind)
{
    if (!ide || !wsap_font_picker_setting(&ide->settings, kind).size) return;
    open_modal(ide, kind, false);
    wsap_modal_extra *ex = modal_extra_get(ide);
    if (ex) wsap_font_picker_focus(ex->font_picker);
}

void wsap_modals_open_references(wsap_ide *ide,
                                 const wsap_lsp_location *locs,
                                 size_t count)
{
    if (!ide) return;
    if (!locs || count == 0u) {
        wsap_ide_show_toast(ide, "No references found", NULL);
        return;
    }

    ref_item *refs = calloc(count, sizeof(*refs));
    if (!refs) {
        wsap_ide_show_toast(ide, "No references found", NULL);
        return;
    }
    size_t rcount = 0u;
    for (size_t i = 0u; i < count; i++) {
        char *path = wsap_lsp_uri_to_path(locs[i].uri);
        if (!path || !path[0]) {
            free(path);
            continue;
        }
        refs[rcount].path = path;
        refs[rcount].line = locs[i].range.start.line;
        refs[rcount].col = locs[i].range.start.character;
        refs[rcount].orig_index = i;
        rcount++;
    }
    if (rcount == 0u) {
        free(refs);
        wsap_ide_show_toast(ide, "No references found", NULL);
        return;
    }

    qsort(refs, rcount, sizeof(*refs), ref_item_cmp);

    wsap_picker_entry *items = NULL;
    size_t pcount = 0u;
    size_t pcap = 0u;
    ref_snippet_reader reader = { 0 };
    for (size_t i = 0u; i < rcount; i++) {
        uint32_t ln1 = refs[i].line < UINT32_MAX ? refs[i].line + 1u : UINT32_MAX;
        uint32_t col1 = refs[i].col < UINT32_MAX ? refs[i].col + 1u : UINT32_MAX;
        const char *rel = relative_to_root(ide, refs[i].path);
        char label[1088];
        snprintf(label, sizeof(label), "%s:%u:%u", rel, ln1, col1);
        char snippet[128];
        read_ref_snippet(ide, &reader, refs[i].path, refs[i].line,
                         snippet, sizeof(snippet));
        if (picker_push(&items, &pcount, &pcap, label,
                        snippet[0] ? snippet : NULL, refs[i].path, (int)i)) {
            items[pcount - 1].line = ln1;
            items[pcount - 1].col = col1;
        }
        free(refs[i].path);
    }
    ref_snippet_reader_close(&reader);
    free(refs);

    if (pcount == 0u) {
        free(items);
        wsap_ide_show_toast(ide, "No references found", NULL);
        return;
    }

    cancel_symbol_scan_if_active(ide);
    picker_clear(ide);
    wsap_modal_extra *ex = modal_extra_get(ide);
    modal_prepare_open(ide, ex);
    set_modal_input_hidden(ide, false);
    ide->prompt_kind = WSAP_PROMPT_NONE;
    ide->keystroke_recording = false;
    ide->modal_kind = WSAP_MODAL_REFERENCES;
    ide->modal_query[0] = '\0';
    snprintf(ide->modal_title, sizeof(ide->modal_title), "References");
    ide->picker_items = items;
    ide->picker_count = pcount;
    ide->picker_selected = 0u;
    picker_mark_items_changed(ide);
    /* Do not update last_picker_kind: reopening an empty References modal is meaningless. */
    activate_modal_input(ide);
}

static const char *prompt_placeholder_for(wsap_prompt_kind kind)
{
    switch (kind) {
    case WSAP_PROMPT_SAVE_RECORDING:
    case WSAP_PROMPT_SAVE_AS: return "File path...";
    case WSAP_PROMPT_NEW_FILE: return "New file name...";
    case WSAP_PROMPT_NEW_DIR: return "New folder name...";
    case WSAP_PROMPT_RENAME_FILE: return "New file or folder name...";
    case WSAP_PROMPT_RENAME_SYMBOL: return "New symbol name...";
    case WSAP_PROMPT_GIT_AMEND:
    case WSAP_PROMPT_GIT_COMMIT: return "Commit message...";
    case WSAP_PROMPT_ADD_WATCH: return "Watch expression...";
    case WSAP_PROMPT_EDIT_VAR: return "New value...";
    case WSAP_PROMPT_ADD_TOOLCHAIN: return "name=/path/to/bin:lang";
    case WSAP_PROMPT_OPEN_FOLDER: return "Folder path...";
    case WSAP_PROMPT_BRANCH_CREATE: return "New branch name...";
    case WSAP_PROMPT_WORKTREE_ADD: return "branch [path]";
    case WSAP_PROMPT_KEYBINDING_FILTER: return "Filter keybindings...";
    case WSAP_PROMPT_OPEN_FILE: return "File path...";
    case WSAP_PROMPT_PYTHON_VENV: return "Path to virtualenv or python...";
    case WSAP_PROMPT_INSTALL_ICON_PACK: return "Extension ID, GitHub URL, or path...";
    case WSAP_PROMPT_NONE:
    default: return "Enter value...";
    }
}

static bool is_ident_byte(unsigned char c)
{
    return (c >= 'A' && c <= 'Z') ||
           (c >= 'a' && c <= 'z') ||
           (c >= '0' && c <= '9') ||
           c == '_';
}

static void read_word_at_caret(const wsap_ide *ide, char *out, size_t out_cap)
{
    if (!out || out_cap == 0u) return;
    out[0] = '\0';
    wsap_editor_view *ev = wsap_ide_active_editor(ide);
    if (!ev || !ev->doc) return;
    const struct wsap_cursor *pc = wsap_cursors_primary_const(&ev->cursors);
    if (!pc) return;
    const struct editor_text *txt = editor_document_text(ev->doc);
    uint32_t line_idx = 0u;
    uint64_t col = 0u;
    editor_text_locate(txt, pc->head, &line_idx, &col);
    struct editor_line li;
    if (!editor_text_line(txt, line_idx, &li) || li.length == 0u) return;

    char line_buf[4096];
    uint64_t copy_len = li.length < sizeof(line_buf) ? li.length : sizeof(line_buf);
    uint64_t got = editor_text_copy(txt, li.start, copy_len, line_buf);
    if (got == 0u) return;
    size_t pos = col < got ? (size_t)col : (size_t)got;
    if (pos == got && pos > 0u) {
        pos--;
    } else if (pos > 0u && !is_ident_byte((unsigned char)line_buf[pos]) &&
               is_ident_byte((unsigned char)line_buf[pos - 1u])) {
        pos--;
    }
    if (!is_ident_byte((unsigned char)line_buf[pos])) return;
    size_t start = pos;
    while (start > 0u && is_ident_byte((unsigned char)line_buf[start - 1u])) start--;
    size_t end = pos + 1u;
    while (end < (size_t)got && is_ident_byte((unsigned char)line_buf[end])) end++;
    size_t n = end - start;
    if (n >= out_cap) n = out_cap - 1u;
    memcpy(out, line_buf + start, n);
    out[n] = '\0';
}

static void activate_prompt(wsap_ide *ide, const char *placeholder, const char *initial)
{
    if (!initial) initial = "";
    if (initial != ide->modal_query) {
        snprintf(ide->modal_query, sizeof(ide->modal_query), "%s", initial);
    }
    ide->focus_part = WSAP_FOCUS_MODAL;
    if (ide->modal_input) {
        bind_modal_input(ide);
        wui_tk_input_set_placeholder(ide->modal_input, placeholder);
        wui_tk_input_set_text(ide->modal_input, initial);
        wui_tk_input_select_all(ide->modal_input);
    } else if (strlen(initial) >= sizeof(ide->modal_query)) {
        /* A headless prompt has no input widget to retain a long initial path. */
        wsap_modal_extra *ex = modal_extra_get(ide);
        if (!ex || !(ex->long_prompt = strdup(initial))) ide->modal_query[0] = '\0';
    }
    wsap_modals_refresh(ide);
    if (ide->modal_input) wui_tk_widget_focus(wui_tk_input_widget(ide->modal_input));
}

static char *copy_prompt_text(wsap_ide *ide)
{
    const char *text = ide->modal_query;
    wsap_modal_extra *ex = modal_extra_get(ide);
    if (ide->modal_input) {
        text = wui_tk_input_text(ide->modal_input);
    } else if (ex && ex->long_prompt &&
               !strncmp(text, ex->long_prompt, sizeof(ide->modal_query) - 1)) {
        text = ex->long_prompt;
    }
    return strdup(text ? text : "");
}

static bool project_path_prompt(wsap_prompt_kind kind)
{
    return kind == WSAP_PROMPT_RENAME_FILE || kind == WSAP_PROMPT_NEW_FILE ||
           kind == WSAP_PROMPT_NEW_DIR;
}

void wsap_modals_open_prompt(wsap_ide *ide, wsap_prompt_kind prompt_kind,
                             const char *title, const char *initial_text)
{
    if (!ide) return;
    picker_clear(ide);
    wsap_modal_extra *ex = modal_extra_ensure(ide);
    modal_prepare_open(ide, ex);
    set_modal_input_hidden(ide, false);
    ide->keystroke_recording = false;
    ide->modal_kind = WSAP_MODAL_PROMPT;
    ide->prompt_kind = prompt_kind;
    if (prompt_kind == WSAP_PROMPT_SAVE_AS) {
        ide->save_as_target = wsap_ide_active_tab(ide);
        ide->save_as_target_lost = !ide->save_as_target;
        ide->save_as_from_save_all = false;
    } else if (ex && project_path_prompt(prompt_kind)) {
        const char *path = NULL;
        if (prompt_kind == WSAP_PROMPT_RENAME_FILE) {
            const wsap_project_entry *entry = wsap_project_entry_get(ide->project, ide->project_selected);
            const wsap_tab *tab = wsap_ide_active_tab(ide);
            path = entry ? entry->path : tab ? tab->path : NULL;
        } else if (initial_text && *initial_text && initial_text[strlen(initial_text) - 1] == '/') {
            path = initial_text;
        }
        struct stat st;
        ex->project_bound = path && wsap_project_root_for_path(ide->project, path);
        if (path && lstat(path, &st) == 0) {
            ex->project_path = strdup(path);
            ex->project_device = st.st_dev;
            ex->project_inode = st.st_ino;
        }
    }
    if (title != ide->modal_title)
        snprintf(ide->modal_title, sizeof(ide->modal_title), "%s",
                 (title && title[0]) ? title : "Prompt");
    if ((!initial_text || !initial_text[0]) && prompt_kind == WSAP_PROMPT_RENAME_SYMBOL) {
        read_word_at_caret(ide, ide->modal_query, sizeof(ide->modal_query));
        initial_text = ide->modal_query;
    }
    activate_prompt(ide, prompt_placeholder_for(prompt_kind), initial_text);
}

void wsap_modals_remove_project_entry(wsap_ide *ide, bool permanent)
{
    const wsap_project_entry *entry = wsap_project_entry_get(ide->project, ide->project_selected);
    if (!entry || !entry->path) return;
    struct wsap_removal *removal = wsap_removal_prepare(entry->path, permanent);
    if (!removal) {
        wsap_ide_show_toast(ide, "Could not inspect the selected files", NULL);
        return;
    }
    const char *kind = entry->is_dir ? "folder and its contents" : "file";
    char message[PATH_MAX + 128];
    snprintf(message, sizeof(message), permanent
             ? "Permanently delete this %s? This cannot be undone.\n%s"
             : "Move this %s to Trash?\n%s", kind, entry->path);
    if (!open_confirm_dialog(ide, false, permanent ? "Delete Permanently" : "Move to Trash",
                             message, permanent ? "Delete" : "Move to Trash",
                             NULL, NULL, NULL, NULL, NULL)) {
        wsap_removal_destroy(removal);
        return;
    }
    modal_extra_get(ide)->removal = removal;
}

void wsap_modals_confirm_dirty(wsap_ide *ide, const char *title,
                               const char *message, wsap_dirty_cb cb, void *ud)
{
    if (!ide || !cb) return;
    open_confirm_dialog(ide, true, title, message, "Save", cb, ud, NULL, NULL, NULL);
}

void wsap_modals_confirm_overwrite(wsap_ide *ide, const char *title,
                                   const char *message, const char *confirm_label,
                                   wsap_dirty_cb cb, void *ud)
{
    if (!ide || !cb) return;
    open_confirm_dialog(ide, false, title, message, confirm_label, cb, ud, NULL, NULL, NULL);
}

void wsap_modals_confirm_action(wsap_ide *ide, const char *title,
                                const char *message, const char *confirm_label,
                                void (*on_confirm)(void *ud), void *ud)
{
    if (!ide) return;
    open_confirm_dialog(ide, false, title, message, confirm_label, NULL, NULL, on_confirm, ud, NULL);
}

void wsap_modals_prompt_text(wsap_ide *ide,
                             const char *title,
                             const char *placeholder,
                             const char *initial_text,
                             wsap_prompt_text_cb on_submit,
                             void *ud)
{
    if (!ide) return;
    wsap_modal_extra *ex = modal_extra_ensure(ide);
    if (!ex) return;
    cancel_symbol_scan_if_active(ide);
    picker_clear(ide);
    modal_prepare_open(ide, ex);
    ex->text_prompt_active = true;
    snprintf(ex->text_prompt_placeholder, sizeof(ex->text_prompt_placeholder), "%s",
             (placeholder && placeholder[0]) ? placeholder
             : ((title && title[0]) ? title : "Enter text"));
    ex->text_prompt_cb = on_submit;
    ex->text_prompt_ud = ud;
    set_modal_input_hidden(ide, false);
    ide->keystroke_recording = false;
    ide->modal_kind = WSAP_MODAL_PROMPT;
    ide->prompt_kind = WSAP_PROMPT_NONE;
    snprintf(ide->modal_title, sizeof(ide->modal_title), "%s",
             (title && title[0]) ? title : "Prompt");
    activate_prompt(ide, ex->text_prompt_placeholder, initial_text);
}

void wsap_modals_open_char_palette(wsap_ide *ide)
{
    if (!ide) return;
    wsap_modal_extra *ex = modal_extra_ensure(ide);
    if (!ex) return;
    bool terminal = ex->force_char_target_term || ide->focus_part == WSAP_FOCUS_TERMINAL;
    wsap_terminal_view *tv = terminal ? wsap_ide_active_term_view(ide) : NULL;
    wsap_tab *tab = wsap_ide_active_tab(ide);
    if ((terminal && !tv) || (!terminal && (!tab || !tab->editor || tab->editor->read_only))) {
        wsap_ide_show_toast(ide, terminal ? "No active terminal" : "No editable buffer", NULL);
        return;
    }
    uint64_t target = tab && (!tv || tab->term_view == tv) ? tab->id : 0;

    cancel_symbol_scan_if_active(ide);
    picker_clear(ide);
    modal_prepare_open(ide, ex);
    ex->char_palette_active = true;
    ex->target_tab_id = target;
    ex->char_target_tv = tv;

    size_t n = sizeof(WSAP_CHAR_PALETTE_ITEMS) / sizeof(WSAP_CHAR_PALETTE_ITEMS[0]);
    wsap_picker_entry *items = NULL;
    size_t pcount = 0u;
    size_t pcap = 0u;
    for (size_t i = 0u; i < n; i++) {
        const wsap_char_entry *ce = &WSAP_CHAR_PALETTE_ITEMS[i];
        char label[128];
        char detail[96];
        snprintf(label, sizeof(label), "%s  %s", ce->glyph, ce->name);
        snprintf(detail, sizeof(detail), "%s · %s", ce->category, ce->codepoint);
        picker_push(&items, &pcount, &pcap, label, detail, ce->glyph, (int)i);
    }

    set_modal_input_hidden(ide, false);
    ide->prompt_kind = WSAP_PROMPT_NONE;
    ide->keystroke_recording = false;
    ide->modal_kind = WSAP_MODAL_PROMPT;
    ide->modal_query[0] = '\0';
    snprintf(ide->modal_title, sizeof(ide->modal_title), "Character Palette");
    ide->picker_items = items;
    ide->picker_count = pcount;
    ide->picker_selected = 0u;
    picker_mark_items_changed(ide);
    activate_modal_input(ide);
}

void wsap_modals_open_snippets(wsap_ide *ide)
{
    if (!ide) return;
    wsap_modal_extra *ex = modal_extra_ensure(ide);
    if (!ex) return;
    wsap_tab *target = wsap_ide_active_tab(ide);
    wsap_editor_view *ev = target ? target->editor : NULL;
    if (!ev) {
        wsap_ide_show_toast(ide, "No active editor", NULL);
        return;
    }
    uint64_t target_id = target->id;
    char err[128] = { 0 };
    wsap_snippet_list list;
    if (!wsap_snippets_load(&list, err, sizeof(err))) {
        wsap_ide_show_toast(ide, err[0] ? err : "Failed to load snippets", NULL);
        return;
    }
    if (list.count == 0u) {
        wsap_snippet_list_free(&list);
        wsap_ide_show_toast(ide,
                            "No VSIX snippets installed; install a local VSIX in Extensions",
                            NULL);
        return;
    }
    enum wsap_lang lang = ev->syntax ? wsap_syntax_lang(ev->syntax) : WSAP_LANG_PLAIN;
    wsap_picker_entry *items = NULL;
    size_t count = 0u;
    size_t cap = 0u;
    for (size_t i = 0u; i < list.count; i++) {
        const wsap_snippet *sn = &list.items[i];
        if (!wsap_snippet_matches_language(sn, lang)) continue;
        char label[320];
        char detail[384];
        char payload[32];
        const char *prefix = (sn->prefix && sn->prefix[0]) ? sn->prefix : "";
        const char *name = (sn->name && sn->name[0]) ? sn->name : "Snippet";
        if (prefix[0] && strcmp(prefix, name) != 0) {
            snprintf(label, sizeof(label), "%s  ·  %s", prefix, name);
        } else {
            snprintf(label, sizeof(label), "%s", prefix[0] ? prefix : name);
        }
        const char *desc = (sn->description && sn->description[0]) ? sn->description : NULL;
        snprintf(detail, sizeof(detail), "%s · %s%s%s",
                 (sn->language && sn->language[0]) ? sn->language : "all",
                 (sn->extension_name && sn->extension_name[0]) ? sn->extension_name : "VSIX",
                 desc ? " · " : "", desc ? desc : "");
        snprintf(payload, sizeof(payload), "%zu", i);
        picker_push(&items, &count, &cap, label, detail, payload, (int)i);
    }
    if (count == 0u) {
        free(items);
        wsap_snippet_list_free(&list);
        char msg[160];
        snprintf(msg, sizeof(msg), "No snippets for %s", wsap_lang_name(lang));
        wsap_ide_show_toast(ide, msg, NULL);
        return;
    }

    cancel_symbol_scan_if_active(ide);
    picker_clear(ide);
    modal_prepare_open(ide, ex);
    ex->snippet_picker_active = true;
    ex->target_tab_id = target_id;
    ex->snippet_items = list;

    set_modal_input_hidden(ide, false);
    ide->prompt_kind = WSAP_PROMPT_NONE;
    ide->keystroke_recording = false;
    ide->modal_kind = WSAP_MODAL_PROMPT;
    ide->modal_query[0] = '\0';
    if (lang == WSAP_LANG_PLAIN) {
        snprintf(ide->modal_title, sizeof(ide->modal_title), "Snippets");
    } else {
        snprintf(ide->modal_title, sizeof(ide->modal_title), "Snippets — %s",
                 wsap_lang_name(lang));
    }
    ide->picker_items = items;
    ide->picker_count = count;
    ide->picker_selected = 0u;
    picker_mark_items_changed(ide);
    activate_modal_input(ide);
}

void wsap_modals_open_extensions(wsap_ide *ide)
{
    if (!ide) return;
    wsap_modal_extra *ex = modal_extra_ensure(ide);
    if (!ex) return;
    cancel_symbol_scan_if_active(ide);
    picker_clear(ide);
    modal_prepare_open(ide, ex);
    ex->extensions_active = true;

    set_modal_input_hidden(ide, true);
    ide->prompt_kind = WSAP_PROMPT_NONE;
    ide->keystroke_recording = false;
    ide->modal_kind = WSAP_MODAL_PROMPT;
    ide->modal_query[0] = '\0';
    snprintf(ide->modal_title, sizeof(ide->modal_title), "Extensions & Tooling");
    ide->focus_part = WSAP_FOCUS_MODAL;
    wsap_modals_refresh(ide);
    if (ex->ext_close_btn) {
        wui_tk_widget_focus(ex->ext_close_btn);
    }
}

static uint32_t overlay_now_ms(const wsap_ide *ide)
{
    return (ide && ide->window) ? (uint32_t)wui_tk_yasl_window_frame_time_ms(ide->window) : 0u;
}

static int32_t round_px(float v)
{
    return (int32_t)(v + (v >= 0.0f ? 0.5f : -0.5f));
}

static void apply_subtree_opacity(wui_tk_widget *w, float alpha)
{
    if (!w || w->impl.destroyed) return;
    if (alpha < 0.0f) alpha = 0.0f;
    if (alpha > 1.0f) alpha = 1.0f;
    w->style.opacity = alpha;
    w->style.has_flags |= WUI_TK_CSS_HAS_OPACITY;
    /* Keep any active CSS color-transition opacity in sync so fade curves never double-ease. */
    if (w->impl.style_anim.valid) {
        w->impl.style_anim.opacity_from = alpha;
        w->impl.style_anim.opacity_to = alpha;
        w->impl.style_anim.opacity_current = alpha;
    }
    for (wui_tk_widget *c = w->first_child; c; c = c->next_sibling) {
        apply_subtree_opacity(c, alpha);
    }
}

typedef enum wsap_overlay_role {
    WSAP_OVERLAY_ROLE_MODAL = 0,
    WSAP_OVERLAY_ROLE_WHICH_KEY,
    WSAP_OVERLAY_ROLE_TOAST,
} wsap_overlay_role;

typedef struct wsap_overlay_host {
    wui_tk_widget widget;
    wsap_ide *ide;
    wui_tk_widget *child;
    wsap_overlay_role role;
    float y_fraction;
    float slide_in_px;
    float slide_out_px;
    uint16_t dur_in_ms;
    uint16_t dur_out_ms;
} wsap_overlay_host;

static void overlay_host_refs(wsap_ide *ide, wsap_overlay_role role,
                              wui_tk_scalar_anim **anim,
                              float **progress,
                              bool **closing,
                              bool **open_visual)
{
    switch (role) {
    case WSAP_OVERLAY_ROLE_MODAL:
        *anim = &ide->modal_anim;
        *progress = &ide->modal_progress;
        *closing = &ide->modal_closing;
        *open_visual = &ide->modal_open_visual;
        break;
    case WSAP_OVERLAY_ROLE_WHICH_KEY:
        *anim = &ide->which_key_anim;
        *progress = &ide->which_key_progress;
        *closing = &ide->which_key_closing;
        *open_visual = &ide->which_key_open_visual;
        break;
    case WSAP_OVERLAY_ROLE_TOAST:
    default:
        *anim = &ide->toast_anim;
        *progress = &ide->toast_progress;
        *closing = &ide->toast_closing;
        *open_visual = &ide->toast_open_visual;
        break;
    }
}

static void clear_toast_actions(wsap_ide *ide)
{
    if (!ide || !ide->toast_overlay) return;
    wui_tk_widget *keep = ide->toast_label ? wui_tk_label_widget(ide->toast_label) : NULL;
    wui_tk_widget *child = ide->toast_overlay->first_child;
    while (child) {
        wui_tk_widget *next = child->next_sibling;
        if (child != keep) {
            wui_tk_widget_remove_child(ide->toast_overlay, child);
            wui_tk_widget_destroy(child);
        }
        child = next;
    }
}

static void finish_toast_clear(wsap_ide *ide)
{
    clear_toast_actions(ide);
    if (ide && ide->toast_label) {
        wui_tk_label_set_text(ide->toast_label, "");
    }
}

static void overlay_host_finish_close(wsap_overlay_host *h)
{
    wsap_ide *ide = h->ide;
    if (!ide) return;
    wui_tk_scalar_anim *anim = NULL;
    float *progress = NULL;
    bool *closing = NULL;
    bool *open_visual = NULL;
    overlay_host_refs(ide, h->role, &anim, &progress, &closing, &open_visual);
    *closing = false;
    *open_visual = false;
    *progress = 0.0f;
    if (h->child) {
        wui_tk_widget_set_hidden(h->child, true);
    }
    wui_tk_widget_set_hidden(&h->widget, true);
    switch (h->role) {
    case WSAP_OVERLAY_ROLE_MODAL:
        if (ide->modal_kind == WSAP_MODAL_NONE) {
            wsap_modal_extra *ex = modal_extra_get(ide);
            if (ex) modal_extra_clear_widgets(ex);
            set_modal_input_hidden(ide, false);
            if (ide->modal_input) wui_tk_input_set_text(ide->modal_input, "");
            wsap_ui_clear_children(ide->modal_list);
        }
        break;
    case WSAP_OVERLAY_ROLE_WHICH_KEY:
        if (!ide->which_key_visible) {
            wsap_ui_clear_children(ide->which_key_overlay);
        }
        break;
    case WSAP_OVERLAY_ROLE_TOAST:
        if (!ide->toast_text[0]) {
            finish_toast_clear(ide);
        }
        break;
    }
}

static void overlay_host_start_open(wsap_ide *ide, wsap_overlay_role role,
                                    wui_tk_widget *host_w, wui_tk_widget *child)
{
    if (!ide || !host_w || !child) return;
    wsap_overlay_host *h = WUI_TK_CONTAINER_OF(host_w, wsap_overlay_host, widget);
    wui_tk_scalar_anim *anim = NULL;
    float *progress = NULL;
    bool *closing = NULL;
    bool *open_visual = NULL;
    overlay_host_refs(ide, role, &anim, &progress, &closing, &open_visual);

    if (role == WSAP_OVERLAY_ROLE_MODAL) {
        wui_tk_widget_set_pointer_transparent(host_w, false);
    }
    wui_tk_widget_set_hidden(child, false);
    wui_tk_widget_set_hidden(host_w, false);
    if (role == WSAP_OVERLAY_ROLE_MODAL) {
        wui_tk_widget_set_modal(host_w, true);
    }

    if (!ide->window) {
        *closing = false;
        *open_visual = true;
        *progress = 1.0f;
        wui_tk_scalar_anim_retarget(anim, 1.0f, 0u, 0u, WUI_TK_EASING_LINEAR);
        apply_subtree_opacity(child, 1.0f);
        return;
    }

    uint32_t now_ms = overlay_now_ms(ide);
    if (!*open_visual || *closing) {
        if (!*open_visual && !*closing) {
            wui_tk_scalar_anim_retarget(anim, 0.0f, now_ms, 0u, WUI_TK_EASING_LINEAR);
        }
        *closing = false;
        *open_visual = true;
        wui_tk_scalar_anim_retarget(anim, 1.0f, now_ms, h->dur_in_ms,
                                    WUI_TK_EASING_OUT_EXPO);
        *progress = wui_tk_scalar_anim_sample(anim, now_ms);
        if (*progress < 0.0f) *progress = 0.0f;
        if (*progress > 1.0f) *progress = 1.0f;
    }
    apply_subtree_opacity(child, *progress);
    wui_tk_widget_invalidate_flags(host_w, WUI_TK_WIDGET_INVALIDATE_LAYOUT);
    wui_tk_yasl_window_redraw(ide->window);
}

static void overlay_host_start_close(wsap_ide *ide, wsap_overlay_role role,
                                     wui_tk_widget *host_w, wui_tk_widget *child)
{
    if (!ide || !host_w || !child) return;
    wsap_overlay_host *h = WUI_TK_CONTAINER_OF(host_w, wsap_overlay_host, widget);
    wui_tk_scalar_anim *anim = NULL;
    float *progress = NULL;
    bool *closing = NULL;
    bool *open_visual = NULL;
    overlay_host_refs(ide, role, &anim, &progress, &closing, &open_visual);

    if (role == WSAP_OVERLAY_ROLE_MODAL) {
        /* Release modal input blocking immediately so clicks/keys reach the editor during exit. */
        wui_tk_widget_set_pointer_transparent(host_w, true);
        wui_tk_widget_set_modal(host_w, false);
    }

    if (!ide->window || (!*open_visual && !*closing)) {
        overlay_host_finish_close(h);
        return;
    }

    uint32_t now_ms = overlay_now_ms(ide);
    if (!*closing) {
        *closing = true;
        wui_tk_scalar_anim_retarget(anim, 0.0f, now_ms, h->dur_out_ms,
                                    WUI_TK_EASING_EASE_OUT_CUBIC);
    }
    *progress = wui_tk_scalar_anim_sample(anim, now_ms);
    if (*progress < 0.0f) *progress = 0.0f;
    if (*progress > 1.0f) *progress = 1.0f;
    apply_subtree_opacity(child, *progress);
    wui_tk_widget_invalidate_flags(host_w, WUI_TK_WIDGET_INVALIDATE_LAYOUT);
    wui_tk_yasl_window_redraw(ide->window);
}

static wui_tk_vec2f overlay_host_measure(const wui_tk_widget *widget,
                                         wui_tk_constraintsf constraints)
{
    (void)widget;
    return constraints.max;
}

static void overlay_host_layout(wui_tk_widget *widget, wui_tk_rect2f bounds)
{
    wsap_overlay_host *h = WUI_TK_CONTAINER_OF(widget, wsap_overlay_host, widget);
    if (!h->ide || !h->child || h->child->impl.hidden) {
        return;
    }
    wui_tk_scalar_anim *anim = NULL;
    float *progress = NULL;
    bool *closing = NULL;
    bool *open_visual = NULL;
    overlay_host_refs(h->ide, h->role, &anim, &progress, &closing, &open_visual);

    wui_tk_vec2f size = wui_tk_custom_measure_child(h->child,
        (wui_tk_constraintsf){ .max = wui_tk_rect2f_size(bounds) });
    const wsap_modal_extra *extra = modal_extra_get(h->ide);
    if (h->role == WSAP_OVERLAY_ROLE_MODAL && (modal_uses_picker_view(h->ide) || (extra && extra->review))) {
        size.x = fminf(size.x, fmaxf(0, bounds.width - 16));
        size.y = fminf(size.y, fmaxf(0, bounds.height - 16));
    }
    float free_h = wui_tk_max_f(0.0f, bounds.height - size.y);
    if (h->role == WSAP_OVERLAY_ROLE_MODAL && h->ide->modal_kind == WSAP_MODAL_BRANCH_FILTER) {
        float chrome = 37 + 35 + 8 + 2; /* input, footer, padding, border */
        size.y = fminf(size.y, chrome + 3 * wsap_picker_row_height(h->ide));
    }
    if (h->role == WSAP_OVERLAY_ROLE_MODAL && wsap_modal_lists_files(h->ide->modal_kind)) {
        /* Anchor the input to the full-height picker. Filtering a long list
         * must not move the input or resize the preview on every keystroke. */
        if (!h->ide->settings.finder_preview) {
            /* The "Create File" row comes and goes with the query. */
            float rows = (float)(h->ide->picker_count - has_create_row(h->ide));
            float chrome = 37 + 32 + 35 + 8 + 2; /* input, modes, footer, padding, border */
            size.y = fminf(size.y, chrome + fmaxf(4, rows) * wsap_picker_row_height(h->ide));
        }
    }
    float slide = *closing ? h->slide_out_px : h->slide_in_px;
    float y = free_h * h->y_fraction + (1.0f - *progress) * slide;
    wui_tk_custom_place_child(h->child, wui_tk_rect2f_make(
        (bounds.width - size.x) / 2.0f, wui_tk_clamp_f(y, 0, free_h), size.x, size.y));
}

static void overlay_host_paint(const wui_tk_widget *widget, wui_tk_canvas *canvas)
{
    const wsap_overlay_host *h = WUI_TK_CONTAINER_OF((wui_tk_widget *)widget,
                                                     wsap_overlay_host, widget);
    if (!h->ide) return;
    float p = h->ide->modal_progress;
    if (p < 0.0f) p = 0.0f;
    if (p > 1.0f) p = 1.0f;
    float max_alpha = (h->ide->theme && !h->ide->theme->dark) ? 88.0f : 148.0f;
    uint8_t a = (uint8_t)round_px(p * max_alpha);
    if (a > 0u) {
        wui_tk_canvas_rect(canvas, canvas->bounds, wui_tk_rgba(0, 0, 0, a));
    }
}

static uint64_t overlay_host_tick(wui_tk_widget *widget, uint64_t now_ms)
{
    wsap_overlay_host *h = WUI_TK_CONTAINER_OF(widget, wsap_overlay_host, widget);
    if (!h->ide || !h->child) return 0u;
    wui_tk_scalar_anim *anim = NULL;
    float *progress = NULL;
    bool *closing = NULL;
    bool *open_visual = NULL;
    overlay_host_refs(h->ide, h->role, &anim, &progress, &closing, &open_visual);

    uint32_t t = (uint32_t)now_ms;
    float prev = *progress;
    float p = wui_tk_scalar_anim_sample(anim, t);
    if (p < 0.0f) p = 0.0f;
    if (p > 1.0f) p = 1.0f;
    bool active = wui_tk_scalar_anim_is_active(anim, t);
    *progress = p;

    if (*closing && !active) {
        overlay_host_finish_close(h);
        return 0u;
    }
    if (active || p != prev) {
        apply_subtree_opacity(h->child, p);
        wui_tk_widget_invalidate_flags(widget, WUI_TK_WIDGET_INVALIDATE_LAYOUT);
    }
    return active ? now_ms : 0u;
}

static bool modal_backdrop_event(wui_tk_widget *widget, const wui_tk_ui_event *event)
{
    wsap_overlay_host *h = WUI_TK_CONTAINER_OF(widget, wsap_overlay_host, widget);
    wsap_ide *ide = h->ide;
    if (!ide || !event || ide->modal_closing || ide->modal_kind == WSAP_MODAL_NONE) {
        return false;
    }
    if (event->kind == WUI_TK_EVENT_POINTER) {
        const wui_tk_pointer_event *pe = &event->data.pointer;
        if (pe->kind == WUI_TK_POINTER_PRESS) {
            if (!ide->modal_overlay ||
                !wui_tk_rect2i_contains(ide->modal_overlay->bounds, pe->pos)) {
                wsap_modals_close(ide);
            }
            return true;
        }
        if (pe->kind == WUI_TK_POINTER_SCROLL) {
            /* Let wheel events inside the modal card bubble into wui_tk's
             * modal-bounded scroll_wheel() handler, while blocking background panes. */
            if (ide->modal_overlay &&
                wui_tk_rect2i_contains(ide->modal_overlay->bounds, pe->pos)) {
                return false;
            }
            return true;
        }
        /* Keep remaining pointer moves/releases off background panes while open. */
        return true;
    }
    if (event->kind == WUI_TK_EVENT_KEY && event->data.key.pressed) {
        wui_tk_ui_key key = (wui_tk_ui_key)event->data.key.key;
        if (key == WUI_TK_UI_KEY_ESCAPE) {
            wsap_modals_close(ide);
            return true;
        }
        wsap_modal_extra *ex = modal_extra_get(ide);
        if (ex && ex->confirm_active) {
            if (review_key(ex, key)) return true;
            if (key == WUI_TK_UI_KEY_TAB) {
                bool back = (event->data.key.mods & WUI_TK_UI_MOD_SHIFT) != 0u;
                return confirm_cycle_focus(ex, back);
            }
            if (!event->data.key.repeat &&
                (key == WUI_TK_UI_KEY_ENTER || key == WUI_TK_UI_KEY_KP_ENTER)) {
                if (ex->confirm_cancel_btn && wui_tk_widget_has_focus(ex->confirm_cancel_btn)) {
                    confirm_resolve(ide, WSAP_DIRTY_CANCEL);
                } else if (ex->confirm_discard_btn && wui_tk_widget_has_focus(ex->confirm_discard_btn)) {
                    confirm_resolve(ide, WSAP_DIRTY_DISCARD);
                } else {
                    confirm_resolve(ide, WSAP_DIRTY_SAVE);
                }
                return true;
            }
        }
        if (ex && ex->km_mode != WSAP_KM_MODE_NONE && key == WUI_TK_UI_KEY_TAB) {
            bool back = (event->data.key.mods & WUI_TK_UI_MOD_SHIFT) != 0u;
            return km_cycle_focus(ex, back);
        }
        if (ex && ex->extensions_active) {
            if (key == WUI_TK_UI_KEY_TAB) {
                wui_tk_widget *ring[4];
                size_t n = 0u;
                if (ex->ext_switch_btn) ring[n++] = ex->ext_switch_btn;
                if (ex->ext_snippets_btn) ring[n++] = ex->ext_snippets_btn;
                if (ex->ext_install_vsix_btn) ring[n++] = ex->ext_install_vsix_btn;
                if (ex->ext_close_btn) ring[n++] = ex->ext_close_btn;
                return cycle_focus_list(ring, n,
                                        (event->data.key.mods & WUI_TK_UI_MOD_SHIFT) != 0u);
            }
            if (!event->data.key.repeat &&
                (key == WUI_TK_UI_KEY_ENTER || key == WUI_TK_UI_KEY_KP_ENTER)) {
                if (ex->ext_switch_btn && wui_tk_widget_has_focus(ex->ext_switch_btn)) {
                    wsap_modals_open(ide, WSAP_MODAL_ICON_PACKS);
                } else if (ex->ext_snippets_btn && wui_tk_widget_has_focus(ex->ext_snippets_btn)) {
                    wsap_modals_open_snippets(ide);
                } else if (ex->ext_install_vsix_btn &&
                           wui_tk_widget_has_focus(ex->ext_install_vsix_btn)) {
                    wsap_modals_prompt_text(ide, "Install Local VSIX",
                                            "Path to local .vsix archive...", "",
                                            ext_vsix_prompt_submit, ide);
                } else {
                    wsap_modals_close(ide);
                }
                return true;
            }
        }
        if (ide->modal_kind == WSAP_MODAL_LSP_COMMANDS && key == WUI_TK_UI_KEY_TAB) {
            (void)wsap_modals_toggle_lsp_arguments_focus(ide);
            return true;
        }
    }
    return false;
}

static const wui_tk_widget_ops WSAP_OVERLAY_MODAL_OPS = {
    .name = "wsap_modal_backdrop",
    .measure = overlay_host_measure,
    .layout = overlay_host_layout,
    .event_px = modal_backdrop_event,
    .tick = overlay_host_tick,
    .paint = overlay_host_paint,
};

static const wui_tk_widget_ops WSAP_OVERLAY_PASSIVE_OPS = {
    .name = "wsap_overlay_host",
    .measure = overlay_host_measure,
    .layout = overlay_host_layout,
    .tick = overlay_host_tick,
};

static wsap_overlay_host *overlay_host_new(wsap_ide *ide, wsap_overlay_role role,
                                           wui_tk_widget *child, const char *cls,
                                           bool is_modal,
                                           float y_fraction,
                                           float slide_in_px, float slide_out_px,
                                           uint16_t dur_in_ms, uint16_t dur_out_ms)
{
    wsap_overlay_host *h = calloc(1u, sizeof(*h));
    if (!h) return NULL;
    h->ide = ide;
    h->child = child;
    h->role = role;
    h->y_fraction = y_fraction;
    h->slide_in_px = slide_in_px;
    h->slide_out_px = slide_out_px;
    h->dur_in_ms = dur_in_ms;
    h->dur_out_ms = dur_out_ms;
    wui_tk_widget_init(&h->widget,
                       is_modal ? &WSAP_OVERLAY_MODAL_OPS : &WSAP_OVERLAY_PASSIVE_OPS, h);
    /* Let wui_tk_widget_destroy() retire and free h after dispatch finishes. */
    h->widget.impl.owns_storage = true;
    wui_tk_widget_set_class(&h->widget, cls);
    wui_tk_widget_set_placement(&h->widget, (wui_tk_placement){
        .kind = WUI_TK_PLACE_FILL,
    });
    if (is_modal) {
        wui_tk_widget_set_modal(&h->widget, true);
    }
    wui_tk_widget_set_hidden(&h->widget, true);
    if (child && !wui_tk_widget_add_child(&h->widget, child)) {
        wui_tk_widget_destroy(&h->widget);
        return NULL;
    }
    return h;
}

void wsap_modals_build_overlays(wsap_ide *ide)
{
    if (!ide) return;
    ide->modal_overlay = wui_tk_column_new(NULL);
    wui_tk_widget_set_class(ide->modal_overlay, "ide-overlay");
    wui_tk_widget_set_hidden(ide->modal_overlay, true);
    ide->modal_input = wui_tk_input_new(ide->modal_overlay, "");
    ide->modal_list = wui_tk_column_new(ide->modal_overlay);
    wui_tk_widget_set_class(ide->modal_list, "ide-scroll-list");
    wsap_overlay_host *mh = overlay_host_new(
        ide, WSAP_OVERLAY_ROLE_MODAL, ide->modal_overlay,
        "ide-modal-backdrop", true, 0.14f, -24.0f, -14.0f, 210u, 150u);
    ide->modal_backdrop = mh ? &mh->widget : NULL;

    ide->which_key_overlay = wui_tk_column_new(NULL);
    wui_tk_widget_set_class(ide->which_key_overlay, "ide-which-key");
    wui_tk_widget_set_hidden(ide->which_key_overlay, true);
    wsap_overlay_host *wh = overlay_host_new(
        ide, WSAP_OVERLAY_ROLE_WHICH_KEY, ide->which_key_overlay,
        "ide-overlay-host", false, 0.72f, 16.0f, 10.0f, 180u, 130u);
    ide->which_key_host = wh ? &wh->widget : NULL;

    ide->toast_overlay = wui_tk_row_new(NULL);
    wui_tk_widget_set_class(ide->toast_overlay, "ide-toast");
    wui_tk_widget_set_hidden(ide->toast_overlay, true);
    ide->toast_label = wui_tk_label_new(ide->toast_overlay, "");
    wsap_overlay_host *th = overlay_host_new(
        ide, WSAP_OVERLAY_ROLE_TOAST, ide->toast_overlay,
        "ide-overlay-host", false, 0.90f, 18.0f, 12.0f, 220u, 180u);
    ide->toast_host = th ? &th->widget : NULL;
}

void wsap_modals_destroy_overlays(wsap_ide *ide)
{
    if (!ide) return;
    wsap_modal_extra *ex = modal_extra_get(ide);
    if (ex) wsap_review_detach(ex->review);
    if (ide->window) {
        wui_tk_surface *surf = wui_tk_yasl_ui_surface(ide->window);
        if (surf) {
            if (ide->modal_backdrop) wui_tk_surface_remove_overlay(surf, ide->modal_backdrop);
            if (ide->which_key_host) wui_tk_surface_remove_overlay(surf, ide->which_key_host);
            if (ide->toast_host) wui_tk_surface_remove_overlay(surf, ide->toast_host);
        }
    }
    if (ide->modal_backdrop) {
        wui_tk_widget_destroy(ide->modal_backdrop);
    } else if (ide->modal_overlay) {
        wui_tk_widget_destroy(ide->modal_overlay);
    }
    if (ide->which_key_host) {
        wui_tk_widget_destroy(ide->which_key_host);
    } else if (ide->which_key_overlay) {
        wui_tk_widget_destroy(ide->which_key_overlay);
    }
    if (ide->toast_host) {
        wui_tk_widget_destroy(ide->toast_host);
    } else if (ide->toast_overlay) {
        wui_tk_widget_destroy(ide->toast_overlay);
    }
    ide->modal_backdrop = NULL;
    ide->modal_overlay = NULL;
    ide->modal_input = NULL;
    ide->modal_list = NULL;
    ide->which_key_host = NULL;
    ide->which_key_overlay = NULL;
    ide->toast_host = NULL;
    ide->toast_overlay = NULL;
    ide->toast_label = NULL;
    modal_extra_destroy(ide->modal_state);
    ide->modal_state = NULL;
}

void wsap_modals_close(wsap_ide *ide)
{
    if (!ide) return;
    if (ide->prompt_kind == WSAP_PROMPT_SAVE_RECORDING)
        ide->quit_after_recording_save = false;
    bool save_as_prompt = ide->prompt_kind == WSAP_PROMPT_SAVE_AS;
    wsap_modal_extra *ex = modal_extra_get(ide);
    int origin = (modal_is_picker(ide->modal_kind) || (ex && ex->confirm_active))
        ? ide->focused_dock : -1;
    bool git_row = ex && ex->return_git_row;
    wsap_dirty_cb cancel_cb = NULL;
    void *cancel_ud = NULL;
    if (ex) {
        if (ex->confirm_active && ex->dirty_cb) {
            cancel_cb = ex->dirty_cb;
            cancel_ud = ex->dirty_ud;
        }
        modal_extra_reset_state(ex);
    }
    cancel_symbol_scan_if_active(ide);
    picker_clear(ide);
    ide->modal_kind = WSAP_MODAL_NONE;
    ide->prompt_kind = WSAP_PROMPT_NONE;
    ide->keystroke_recording = false;
    ide->modal_query[0] = '\0';
    ide->modal_title[0] = '\0';
    ide->lsp_args_focused = false;
    ide->lsp_args_query[0] = '\0';
    if (ide->modal_backdrop && ide->modal_overlay) {
        overlay_host_start_close(ide, WSAP_OVERLAY_ROLE_MODAL,
                                 ide->modal_backdrop, ide->modal_overlay);
    } else {
        if (ex) modal_extra_clear_widgets(ex);
        set_modal_input_hidden(ide, false);
        if (ide->modal_input) wui_tk_input_set_text(ide->modal_input, "");
        wsap_ui_clear_children(ide->modal_list);
        if (ide->modal_overlay) wui_tk_widget_set_hidden(ide->modal_overlay, true);
    }
    if (wsap_dock_is_open(ide, origin)) {
        wsap_ide_refocus_dock(ide, origin);
        if (git_row && ide->dock_git_change && ide->dock_active_panel[origin] == WSAP_PANEL_GIT)
            wui_tk_widget_focus(ide->dock_git_change);
    } else {
        wsap_ide_focus_active_content(ide);
    }
    if (cancel_cb) {
        cancel_cb(WSAP_DIRTY_CANCEL, cancel_ud);
    }
    if (save_as_prompt) wsap_ide_cancel_save_as(ide);
}

void wsap_modals_move_selection(wsap_ide *ide, int delta, int edge)
{
    if (!ide) return;
    wsap_modal_extra *extra = modal_extra_get(ide);
    if (extra && extra->review) {
        wsap_review_move(extra->review, delta, edge);
        return;
    }
    size_t visible = modal_visible_count(ide);
    if (visible == 0u) {
        ide->picker_selected = 0u;
        return;
    }
    size_t prev = ide->picker_selected;
    if (edge < 0) {
        ide->picker_selected = 0u;
    } else if (edge > 0) {
        ide->picker_selected = visible - 1u;
    } else if (delta != 0) {
        long long count = (long long)visible;
        long long next = (long long)ide->picker_selected + (long long)delta;
        next %= count;
        if (next < 0) next += count;
        ide->picker_selected = (size_t)next;
    }
    if (ide->modal_kind == WSAP_MODAL_LSP_COMMANDS) {
        lsp_selector_sync_selection(ide);
        lsp_selector_sync_chrome(ide);
    }
    wsap_modal_extra *ex = modal_extra_get(ide);
    if (ide->picker_selected != prev) update_picker_preview(ide, ex, visible);
    if (ex && ex->picker_list) {
        if (ide->picker_selected != prev || delta != 0 || edge != 0) {
            ex->picker_list->follow_selection = true;
            wui_tk_widget_invalidate_flags(&ex->picker_list->widget,
                                           WUI_TK_WIDGET_INVALIDATE_PAINT);
            if (ide->window) wui_tk_yasl_window_redraw(ide->window);
        }
    }
}

static bool confirm_go_to_line(wsap_ide *ide)
{
    const char *p = ide->modal_query;
    while (*p && isspace((unsigned char)*p)) p++;
    if (!*p) {
        wsap_modals_close(ide);
        return false;
    }
    if (!isdigit((unsigned char)*p)) {
        wsap_ide_show_toast(ide, "Invalid line number", NULL);
        return false;
    }
    errno = 0;
    char *end = NULL;
    unsigned long line = strtoul(p, &end, 10);
    if (errno != 0 || end == p || line == 0u || line > UINT32_MAX) {
        wsap_ide_show_toast(ide, "Invalid line number", NULL);
        return false;
    }
    unsigned long col = 1u;
    while (*end && isspace((unsigned char)*end)) end++;
    if (*end == ':') {
        end++;
        while (*end && isspace((unsigned char)*end)) end++;
        errno = 0;
        col = isdigit((unsigned char)*end) ? strtoul(end, &end, 10) : 0;
        if (errno || !col || col > UINT32_MAX) {
            wsap_ide_show_toast(ide, "Invalid column number", NULL);
            return false;
        }
        while (*end && isspace((unsigned char)*end)) end++;
    }
    if (*end) {
        wsap_ide_show_toast(ide, "Enter a line or line:column", NULL);
        return false;
    }
    wsap_modals_close(ide);
    return wsap_ide_jump_to(ide, (uint32_t)line, (uint32_t)col);
}

static bool normalize_path_input(char **value)
{
    char *buf = *value;
    size_t len = strlen(buf);
    size_t start = 0u;
    while (start < len && isspace((unsigned char)buf[start])) start++;
    while (len > start && isspace((unsigned char)buf[len - 1u])) len--;
    if (len >= start + 2u &&
        ((buf[start] == '"' && buf[len - 1u] == '"') ||
         (buf[start] == '\'' && buf[len - 1u] == '\''))) {
        start++;
        len--;
    }
    if (start > 0u) memmove(buf, buf + start, len - start);
    buf[len - start] = '\0';
    if (buf[0] == '~' && (buf[1] == '/' || buf[1] == '\0')) {
        const char *home = getenv("HOME");
        if (home && home[0]) {
            size_t size = strlen(home) + strlen(buf);
            char *expanded = malloc(size);
            if (!expanded) return false;
            snprintf(expanded, size, "%s%s", home, buf + 1);
            free(buf);
            *value = expanded;
        }
    }
    return true;
}

static bool confirm_project_prompt(wsap_ide *ide, wsap_prompt_kind prompt, const char *name)
{
    wsap_modal_extra *ex = modal_extra_get(ide);
    char *original = ex ? ex->project_path : NULL;
    if (ex) ex->project_path = NULL;
    const char *root = wsap_project_root_for_path(ide->project, original);
    struct stat st;
    bool renaming = prompt == WSAP_PROMPT_RENAME_FILE;
    bool valid = name[0] && ex && (!renaming || original) && (!ex->project_bound || root) &&
                 (!original || (lstat(original, &st) == 0 &&
                   st.st_dev == ex->project_device && st.st_ino == ex->project_inode));
    char parent[PATH_MAX], full[PATH_MAX];
    const char *base = original;
    if (valid && renaming) {
        parent_dir_of(original, parent, sizeof(parent));
        base = root && strchr(name, '/') ? root : parent;
    }
    valid = valid && resolve_path(ide, name, base, full, sizeof(full));
    wsap_modals_close(ide);
    if (renaming) {
        bool ok = valid && wsap_project_rename(ide->project, original, full);
        free(original);
        wsap_ide_show_toast(ide, ok ? "Renamed file" : "Rename failed", NULL);
        return ok;
    }
    free(original);
    bool folder = prompt == WSAP_PROMPT_NEW_DIR;
    if (!valid || !(folder ? wsap_project_new_dir(ide->project, full) :
                             wsap_project_new_file(ide->project, full))) {
        wsap_ide_show_toast(ide, folder ? "Failed to create directory" : "Failed to create file", NULL);
        return false;
    }
    file_cache_invalidate(ide);
    wsap_panels_rebuild_for(ide, WSAP_PANEL_FILES);
    if (!folder) wsap_ide_open_file(ide, full, 0u, 0u);
    wsap_ide_show_toast(ide, folder ? "Created directory" : "Created file", NULL);
    return true;
}

/* Creates the file named by the query with its missing folders and opens it. */
static bool create_queried_file(wsap_ide *ide)
{
    char path[PATH_MAX];
    uint32_t line = 0, col = 0;
    struct stat st;
    if (!create_file_path(ide, path, sizeof(path))) return false;
    wsap_split_location(ide->modal_query, &line, &col);
    ide->focused_dock = -1;
    wsap_modals_close(ide);
    /* The list omits ignored files. Open one of them instead of failing. */
    if (stat(path, &st) == 0 && S_ISREG(st.st_mode))
        return wsap_ide_open_file(ide, path, line, col) != NULL;
    if (!wsap_project_new_file(ide->project, path)) {
        wsap_ide_show_toast(ide, "Failed to create file", NULL);
        return false;
    }
    file_cache_invalidate(ide);
    wsap_panels_rebuild_for(ide, WSAP_PANEL_FILES);
    wsap_ide_show_toast(ide, "Created file", NULL);
    return wsap_ide_open_file(ide, path, 0, 0) != NULL;
}

static bool confirm_prompt(wsap_ide *ide, char *val)
{
    wsap_prompt_kind prompt = ide->prompt_kind;
    if (project_path_prompt(prompt))
        return confirm_project_prompt(ide, prompt, val);
    if (prompt == WSAP_PROMPT_RENAME_SYMBOL) {
        if (!val[0]) {
            wsap_modals_close(ide);
            return false;
        }
        if (ide->modal_input) {
            bool ok = wsap_dispatch_action(ide, WSAP_ACT_EDITOR_CONFIRM_RENAME, NULL);
            if (ide->modal_kind != WSAP_MODAL_NONE) {
                wsap_modals_close(ide);
            }
            return ok;
        }
        wsap_modals_close(ide);
        wsap_ide_show_toast(ide, "No active LSP for rename", NULL);
        return false;
    }
    /* Confirmation clears prompt_kind first so close does not treat the
     * resolved prompt as a cancellation. */
    ide->prompt_kind = WSAP_PROMPT_NONE;
    wsap_modals_close(ide);

    switch (prompt) {
    case WSAP_PROMPT_SAVE_AS:
        return wsap_ide_confirm_save_as(ide, val);
    case WSAP_PROMPT_SAVE_RECORDING:
        return wsap_recording_save(ide, val);

    case WSAP_PROMPT_GIT_COMMIT:
    case WSAP_PROMPT_GIT_AMEND:
        return wsap_panels_git_commit(ide, prompt == WSAP_PROMPT_GIT_AMEND, val);

    case WSAP_PROMPT_ADD_WATCH: {
        if (!ide->dap || !val[0]) return false;
        if (wsap_dap_add_watch(ide->dap, val)) {
            wsap_panels_rebuild_for(ide, WSAP_PANEL_DEBUG);
            wsap_ide_show_toast(ide, "Watch added", NULL);
            return true;
        }
        return false;
    }

    case WSAP_PROMPT_EDIT_VAR: {
        if (!ide->dap || !val[0]) return false;
        size_t vc = 0u;
        const wsap_dap_variable *vars = wsap_dap_variables(ide->dap, &vc);
        if (ide->var_selected >= vc || !vars[ide->var_selected].name) return false;
        int64_t ref = wsap_dap_variables_ref(ide->dap);
        if (wsap_dap_set_variable(ide->dap, ref, vars[ide->var_selected].name, val)) {
            wsap_panels_rebuild_for(ide, WSAP_PANEL_DEBUG);
            wsap_ide_show_toast(ide, "Variable update requested", NULL);
            return true;
        }
        wsap_ide_show_toast(ide, "Failed to edit variable", NULL);
        return false;
    }

    case WSAP_PROMPT_ADD_TOOLCHAIN: {
        if (!val[0]) return false;
        const char *name = basename_of(val);
        char *path = val;
        char *lang = NULL;
        char *eq = strchr(val, '=');
        if (eq) {
            *eq = '\0';
            name = val;
            path = eq + 1;
            char *colon = strchr(path + (wsap_drive_path(path) ? 2 : 0), ':');
            if (colon) {
                *colon = '\0';
                if (colon[1]) lang = colon + 1;
            }
        }
        if (wsap_toolchains_add(&ide->toolchains, name, path, lang)) {
            wsap_panels_refresh_settings(ide);
            wsap_ide_show_toast(ide, "Toolchain added", NULL);
            return true;
        }
        wsap_ide_show_toast(ide, "Failed to add toolchain", NULL);
        return false;
    }

    case WSAP_PROMPT_RENAME_SYMBOL:
        /* Handled before wsap_modals_close() via WSAP_ACT_EDITOR_CONFIRM_RENAME. */
        return false;

    case WSAP_PROMPT_OPEN_FOLDER: {
        if (!val[0]) return false;
        struct stat st;
        if (stat(val, &st) == 0 && S_ISREG(st.st_mode)) {
            return wsap_ide_open_file(ide, val, 0u, 0u) != NULL;
        }
        wsap_ide_open_folder(ide, val);
        file_cache_invalidate(ide);
        return true;
    }

    case WSAP_PROMPT_BRANCH_CREATE: {
        if (!ide->git || !val[0]) return false;
        if (wsap_git_create_branch(ide->git, val, true) == WSAP_GIT_OK) {
            file_cache_invalidate(ide);
            wsap_ide_refresh_git_for_active(ide);
            wsap_ide_update_statusbar(ide);
            wsap_panels_rebuild_for(ide, WSAP_PANEL_GIT);
            wsap_ide_show_toast(ide, "Created branch", NULL);
            return true;
        }
        const char *err = wsap_git_last_error(ide->git);
        wsap_ide_show_toast(ide, (err && err[0]) ? err : "Failed to create branch", NULL);
        return false;
    }

    case WSAP_PROMPT_WORKTREE_ADD: {
        if (!ide->git || !val[0]) return false;
        const char *name = val;
        char fallback[PATH_MAX];
        const char *wt_path = name;
        char *space = strchr(val, ' ');
        if (space) {
            *space++ = '\0';
            while (*space == ' ') space++;
            if (*space) wt_path = space;
        }
        if (wt_path == name) {
            const char *wd = wsap_git_workdir(ide->git);
            if (wd && wd[0]) {
                size_t clen = strlen(wd);
                while (clen > 1u && wd[clen - 1u] == '/') --clen;
                int wn = snprintf(fallback, sizeof(fallback), "%.*s-%s", (int)clen, wd, name);
                if (wn < 0 || (size_t)wn >= sizeof(fallback)) {
                    wsap_ide_show_toast(ide, "Worktree path too long", NULL);
                    return false;
                }
                wt_path = fallback;
            }
        }
        if (wsap_git_add_worktree(ide->git, name, wt_path, NULL) == WSAP_GIT_OK) {
            wsap_ide_show_toast(ide, "Added worktree", NULL);
            return true;
        }
        const char *err = wsap_git_last_error(ide->git);
        wsap_ide_show_toast(ide, (err && err[0]) ? err : "Failed to add worktree", NULL);
        return false;
    }

    case WSAP_PROMPT_KEYBINDING_FILTER:
        wsap_panels_set_keymap_filter(ide, val);
        return true;

    case WSAP_PROMPT_OPEN_FILE: {
        if (!val[0]) return false;
        char full[PATH_MAX];
        if (!resolve_path(ide, val, NULL, full, sizeof(full))) return false;
        struct stat st;
        if (stat(full, &st) == 0 && S_ISDIR(st.st_mode)) {
            wsap_ide_open_folder(ide, full);
            return true;
        }
        return wsap_ide_open_file(ide, full, 0u, 0u) != NULL;
    }

    case WSAP_PROMPT_PYTHON_VENV: {
        if (!val[0]) {
            wsap_ide_set_python_venv(ide, NULL);
            return true;
        }
        char full[PATH_MAX];
        if (!resolve_path(ide, val, NULL, full, sizeof(full))) return false;
        char *norm = wsap_python_normalize_venv(full);
        if (!norm) {
            wsap_ide_show_toast(ide, "Not a valid Python environment (expected pyvenv.cfg or conda-meta)", NULL);
            return false;
        }
        wsap_ide_set_python_venv(ide, norm);
        free(norm);
        return true;
    }

    case WSAP_PROMPT_INSTALL_ICON_PACK: {
        if (!val[0]) return false;
        wsap_ide_install_icon_pack(ide, val);
        return true;
    }

    case WSAP_PROMPT_NONE:
    default:
        return false;
    }
}

static bool apply_settings_profile(wsap_ide *ide, const char *name)
{
    const wsap_settings_profile *profile = NULL;
    if (name && *name) {
        for (size_t i = 0; i < ide->settings.profile_count; ++i) {
            const wsap_settings_profile *p = &ide->settings.profiles[i];
            if (p->name && !strcmp(p->name, name)) {
                profile = p;
                break;
            }
        }
        if (!profile) return false;
    }
    if (!wsap_settings_apply_profile(&ide->settings, profile)) return false;
    wsap_ide_apply_theme(ide, ide->settings.theme_name);
    wsap_ide_sync_settings(ide);
    char msg[128];
    snprintf(msg, sizeof(msg), "Profile: %s", ide->settings.profile_name);
    wsap_ide_show_toast(ide, msg, NULL);
    return true;
}

static bool confirm_snippet_selection(wsap_ide *ide, wsap_modal_extra *ex)
{
    size_t visible = modal_visible_count(ide);
    if (visible == 0u || ide->picker_selected >= visible) return false;
    const wsap_picker_entry *sel = &ide->picker_items[ide->picker_selected];
    size_t idx = 0u;
    if (!sel->payload || !parse_size_arg(sel->payload, &idx) ||
        idx >= ex->snippet_items.count) {
        return false;
    }
    wsap_tab *tab = wsap_ide_active_tab(ide);
    wsap_editor_view *ev = tab ? tab->editor : NULL;
    if (!ev || !ev->doc || tab->id != ex->target_tab_id) {
        wsap_ide_show_toast(ide, "The original editor is no longer active", NULL);
        return false;
    }
    if (ev->read_only) {
        wsap_ide_show_toast(ide, "Active editor is read-only", NULL);
        return false;
    }
    const wsap_snippet *sn = &ex->snippet_items.items[idx];
    const struct editor_text *txt = editor_document_text(ev->doc);
    const struct wsap_cursor *pc = wsap_cursors_primary_const(&ev->cursors);
    uint64_t base = 0u;
    uint32_t line_idx = 0u;
    uint64_t col = 0u;
    if (pc) {
        base = wsap_cursor_start(*pc);
        editor_text_locate(txt, base, &line_idx, &col);
    }
    char line_buf[1024] = { 0 };
    struct editor_line li = { 0 };
    if (editor_text_line(txt, line_idx, &li) && li.length > 0u) {
        uint64_t want = li.length < sizeof(line_buf) - 1u
            ? li.length : sizeof(line_buf) - 1u;
        editor_text_copy(txt, li.start, want, line_buf);
        line_buf[want] = '\0';
    }
    char indent[33] = { 0 };
    size_t ind_len = 0u;
    while (ind_len < 32u && (line_buf[ind_len] == ' ' || line_buf[ind_len] == '\t')) {
        indent[ind_len] = line_buf[ind_len];
        ind_len++;
    }
    indent[ind_len] = '\0';

    char filename[256] = { 0 };
    char dirname[1024] = { 0 };
    const char *path = editor_document_path(ev->doc);
    if (path && path[0]) {
        const char *slash = strrchr(path, '/');
        snprintf(filename, sizeof(filename), "%s", slash ? slash + 1 : path);
        if (!slash) {
            snprintf(dirname, sizeof(dirname), ".");
        } else if (slash == path) {
            snprintf(dirname, sizeof(dirname), "/");
        } else {
            size_t n = (size_t)(slash - path);
            if (n >= sizeof(dirname)) n = sizeof(dirname) - 1u;
            memcpy(dirname, path, n);
            dirname[n] = '\0';
        }
    }
    char selected[1024] = { 0 };
    if (pc) {
        uint64_t s = wsap_cursor_start(*pc);
        uint64_t e = wsap_cursor_end(*pc);
        if (e > s) {
            uint64_t len = e - s;
            if (len >= sizeof(selected)) len = sizeof(selected) - 1u;
            editor_text_copy(txt, s, len, selected);
        }
    }
    wsap_snippet_context ctx = {
        .filename = filename,
        .filepath = (path && path[0]) ? path : "",
        .directory = dirname,
        .current_line = line_buf,
        .selected_text = selected,
        .line_number = line_idx + 1u,
        .column_index = (uint32_t)col,
    };
    wsap_snippet_expansion exp;
    char exp_err[128] = { 0 };
    if (!wsap_snippet_expand(sn->body, indent, &ctx, &exp,
                             exp_err, sizeof(exp_err))) {
        wsap_ide_show_toast(ide, exp_err[0] ? exp_err : "Snippet expansion failed", NULL);
        return false;
    }
    wsap_modals_close(ide);
    wsap_editor_view_insert_text(ev, exp.text ? exp.text : "", exp.length);
    if (exp.stop_count > 0u) {
        struct wsap_tabstop *stops = calloc(exp.stop_count, sizeof(*stops));
        if (stops) {
            for (size_t i = 0u; i < exp.stop_count; i++) {
                stops[i] = exp.stops[i];
                stops[i].start += base;
                stops[i].end += base;
            }
            if (wsap_snippets_start(&ev->snippets, stops, exp.stop_count,
                                    &ev->cursors)) {
                wsap_editor_view_scroll_to_caret(ev);
            }
            free(stops);
        }
    }
    wsap_snippet_expansion_free(&exp);
    wui_tk_widget_invalidate_flags(&ev->widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
    wsap_ide_update_statusbar(ide);
    return true;
}

static bool modal_target_current(const wsap_ide *ide, const wsap_modal_extra *ex)
{
    wsap_modal_kind kind = ide->modal_kind;
    bool positions = kind == WSAP_MODAL_DIAGNOSTICS || kind == WSAP_MODAL_OUTLINE;
    if (!positions && kind != WSAP_MODAL_GO_TO_LINE && kind != WSAP_MODAL_LANGUAGES &&
        kind != WSAP_MODAL_ENCODINGS && kind != WSAP_MODAL_LSP_COMMANDS &&
        kind != WSAP_MODAL_KEYSTROKE && ide->prompt_kind != WSAP_PROMPT_KEYBINDING_FILTER)
        return true;
    const wsap_tab *tab = wsap_ide_active_tab(ide);
    return ex && ex->target_tab_id == (tab ? tab->id : 0) &&
           (!positions || (tab && tab->editor &&
                           ex->target_revision == editor_document_revision(tab->editor->doc)));
}

bool wsap_modals_confirm(wsap_ide *ide, bool secondary)
{
    if (!ide || ide->modal_kind == WSAP_MODAL_NONE) return false;

    wsap_modal_extra *ex = modal_extra_get(ide);
    if (!modal_target_current(ide, ex)) {
        wsap_modals_close(ide);
        wsap_ide_show_toast(ide, "The original tab changed. Reopen the dialog.", NULL);
        return false;
    }
    if (ide->modal_kind == WSAP_MODAL_BRANCH_FILTER) {
        if (ide->picker_selected >= modal_visible_count(ide)) return false;
        finish_branch_filter(ide, ide->picker_items[ide->picker_selected].index);
        return true;
    }
    if (ex && ex->confirm_active) {
        confirm_resolve(ide, secondary ? WSAP_DIRTY_DISCARD : WSAP_DIRTY_SAVE);
        return true;
    }
    if (ex && ex->km_mode != WSAP_KM_MODE_NONE) {
        return km_form_submit(ide);
    }
    if (ex && ex->extensions_active) {
        wsap_modals_close(ide);
        return true;
    }
    if (ex && ex->char_palette_active) {
        size_t visible = modal_visible_count(ide);
        if (visible == 0u || ide->picker_selected >= visible) {
            return false;
        }
        const wsap_picker_entry *sel = &ide->picker_items[ide->picker_selected];
        const char *glyph_src = sel->payload ? sel->payload : "";
        char glyph[32];
        snprintf(glyph, sizeof(glyph), "%s", glyph_src);
        uint64_t target = ex->target_tab_id;
        wsap_terminal_view *target_tv = ex->char_target_tv;
        wsap_modals_close(ide);
        if (!glyph[0]) return false;
        wsap_tab *tab = wsap_ide_active_tab(ide);
        bool current = tab && tab->id == target;
        wsap_terminal_view *tv = target ? NULL : ide->dock_term_view;
        if (current) tv = tab->term_view;
        if (target_tv && target_tv == tv) {
            wsap_terminal_view_send_text(target_tv, glyph, strlen(glyph));
            if (!target) wsap_ide_refocus_dock(ide, wsap_ide_dock_of_panel(ide, WSAP_PANEL_TERMINAL));
            return true;
        }
        if (!target_tv && current && tab->editor && !tab->editor->read_only) {
            wsap_editor_view_insert_text(tab->editor, glyph, strlen(glyph));
            return true;
        }
        wsap_ide_show_toast(ide, "The original destination is no longer active", NULL);
        return false;
    }
    if (ex && ex->snippet_picker_active) {
        return confirm_snippet_selection(ide, ex);
    }
    if (ex && ex->text_prompt_active) {
        char *val = copy_prompt_text(ide);
        if (!val) return false;
        wsap_prompt_text_cb cb = ex->text_prompt_cb;
        void *ud = ex->text_prompt_ud;
        modal_extra_reset_state(ex);
        wsap_modals_close(ide);
        if (cb) cb(val, ud);
        free(val);
        return true;
    }

    if (ide->modal_kind == WSAP_MODAL_WEB_THEMES) {
        return confirm_web_theme(ide);
    }
    if (ide->modal_kind == WSAP_MODAL_GO_TO_LINE) {
        return confirm_go_to_line(ide);
    }
    if (ide->modal_kind == WSAP_MODAL_KEYSTROKE) {
        char rec[sizeof(ide->modal_query)];
        snprintf(rec, sizeof(rec), "%s", ide->modal_query);
        wsap_modals_close(ide);
        if (!rec[0]) return false;
        wsap_panels_set_keymap_filter(ide, rec);
        char msg[192];
        snprintf(msg, sizeof(msg), "Recorded: %.176s", rec);
        wsap_ide_show_toast(ide, msg, NULL);
        return true;
    }
    if (ide->modal_kind == WSAP_MODAL_PROMPT) {
        char *val = copy_prompt_text(ide);
        if (!val) return false;
        bool normalize = ide->prompt_kind == WSAP_PROMPT_OPEN_FILE ||
                         ide->prompt_kind == WSAP_PROMPT_SAVE_RECORDING ||
                         ide->prompt_kind == WSAP_PROMPT_OPEN_FOLDER ||
                         ide->prompt_kind == WSAP_PROMPT_PYTHON_VENV;
#ifdef _WIN32
        if (normalize || project_path_prompt(ide->prompt_kind) || ide->prompt_kind == WSAP_PROMPT_SAVE_AS)
            wsap_forward_slashes(val);
#endif
        if (normalize && !normalize_path_input(&val)) {
            free(val);
            wsap_ide_show_toast(ide, "Out of memory", NULL);
            return false;
        }
        bool ok = confirm_prompt(ide, val);
        free(val);
        return ok;
    }
    if (ide->modal_kind == WSAP_MODAL_NEW_PROCESS) {
        if (ide->new_process_tab == 0) {
            char *cmd = copy_prompt_text(ide);
            if (!cmd) return false;
            wsap_modals_close(ide);
            if (!cmd[0] || !wsap_ide_open_terminal_tab(ide, cmd, cmd)) {
                free(cmd);
                return false;
            }
            ide->tasks.last_index = SIZE_MAX;
            free(ide->last_task_cmd);
            ide->last_task_cmd = cmd;
            return true;
        }
        if (ide->new_process_tab == 1) {
            char *text = copy_prompt_text(ide);
            if (!text) return false;
            int64_t pid = 0;
            bool ok = parse_int64_arg(text, &pid) && pid > 0 && pid <= INT_MAX;
            free(text);
            wsap_modals_close(ide);
            if (!ok || !ide->dap) {
                wsap_ide_show_toast(ide, "Invalid PID", NULL);
                return false;
            }
            /* js-debug looks for source maps in this folder. */
            const wsap_tab *tab = wsap_ide_active_tab(ide);
            const char *root = tab && tab->path ? wsap_project_root_for_path(ide->project, tab->path) : NULL;
            if (!root && wsap_project_root_count(ide->project)) root = wsap_project_root_path(ide->project, 0);
            bool node = wsap_node_process((int)pid);
            return wsap_debug_start(ide, &(wsap_dap_config){
                .adapter = node ? "JavaScript" : "CodeLLDB", .request = "attach", .attach_pid = (int)pid,
                .cwd = node ? (char *)root : NULL,
            });
        }
    }

    size_t visible = modal_visible_count(ide);
    if (visible == 0u || ide->picker_selected >= visible) {
        return false;
    }
    if (ide->modal_kind == WSAP_MODAL_PROJECT_SYMBOLS && ex && ex->symbols_stale) {
        ex->confirm_symbol = true;
        return true;
    }
    const wsap_picker_entry *sel = &ide->picker_items[ide->picker_selected];
    wsap_modal_kind kind = ide->modal_kind;
    float font_size = 0;
    wsap_font_unit font_unit = WSAP_FONT_PX;
    if (ex && ex->font_picker) {
        if (!ex->font_picker->valid) {
            wsap_font_picker_focus(ex->font_picker);
            return false;
        }
        font_size = ex->font_picker->size;
        font_unit = ex->font_picker->unit;
    }
    if (sel->create) return create_queried_file(ide);
    if ((kind == WSAP_MODAL_THEMES || kind == WSAP_MODAL_COMMAND_PALETTE) &&
        sel->payload && !strcmp(sel->payload, THEME_SEARCH_COMMAND)) {
#ifdef WSAP_HAS_LIBARCHIVE
        char query[sizeof(ide->modal_query)] = { 0 };
        if (kind == WSAP_MODAL_THEMES && ide->modal_query[0] &&
            !is_subseq_ci(ide->modal_query, THEME_SEARCH_LABEL)) {
            snprintf(query, sizeof(query), "%s", ide->modal_query);
        }
        wsap_modals_open(ide, WSAP_MODAL_WEB_THEMES);
        if (query[0]) {
            snprintf(ide->modal_query, sizeof(ide->modal_query), "%s", query);
            if (ide->modal_input) wui_tk_input_set_text(ide->modal_input, query);
            return confirm_web_theme(ide);
        }
#else
        wsap_modals_close(ide);
        wsap_ide_show_toast(ide, "Theme downloads require a build with libarchive", NULL);
#endif
        return true;
    }
    if (secondary && wsap_modal_lists_files(kind)) {
        const struct editor_document *doc = wsap_ide_find_open_document(ide, sel->payload);
        if (doc && editor_document_modified(doc)) {
            wsap_ide_show_toast(ide, "Save unsaved changes before opening this file side by side", NULL);
            return false;
        }
    }
    int np_tab = ide->new_process_tab;
    char lsp_args[sizeof(ide->lsp_args_query)] = { 0 };
    if (kind == WSAP_MODAL_LSP_COMMANDS) {
        wsap_modal_extra *lex = modal_extra_get(ide);
        const char *args = (lex && lex->lsp_args_input)
            ? wui_tk_input_text(lex->lsp_args_input)
            : ide->lsp_args_query;
        snprintf(lsp_args, sizeof(lsp_args), "%s", args ? args : "");
    }
    uint64_t tab_id = sel->tab_id;
    uint32_t symbol_line = sel->line, symbol_col = sel->col;
    if (wsap_modal_lists_files(kind)) wsap_split_location(ide->modal_query, &symbol_line, &symbol_col);
    char *payload = sel->payload ? strdup(sel->payload) : strdup("");
    if (!payload) return false;

    /* Navigation moves to the main pane. A command runs back at its source,
     * including a detached tool that opened the palette in the main window. */
    if (wsap_modal_lists_files(kind) || kind == WSAP_MODAL_PROJECT_SYMBOLS ||
        kind == WSAP_MODAL_OUTLINE || kind == WSAP_MODAL_REFERENCES ||
        kind == WSAP_MODAL_TAB_SWITCHER || kind == WSAP_MODAL_RECENT_PROJECTS)
        ide->focused_dock = -1;
    wsap_modals_close(ide);

    bool ok = false;
    switch (kind) {
    case WSAP_MODAL_COMMAND_PALETTE: {
        if (!strcmp(payload, RESET_DOCKS_COMMAND)) {
            wsap_ide_reset_dock_layout(ide);
            ok = true;
            break;
        }
        if (!strcmp(payload, TOP_DOCK_COMMAND)) {
            wsap_ide_toggle_dock(ide, WSAP_DOCK_TOP);
            ok = true;
            break;
        }
        if (!strncmp(payload, RESTART_SERVER_COMMAND, strlen(RESTART_SERVER_COMMAND))) {
            restart_server_from_picker(ide, payload);
            ok = true;
            break;
        }
        bool group = !strncmp(payload, GROUP_COMMAND, strlen(GROUP_COMMAND));
        if (group || !strncmp(payload, TOOL_COMMAND, strlen(TOOL_COMMAND))) {
            size_t panel;
            const char *id = payload + strlen(group ? GROUP_COMMAND : TOOL_COMMAND);
            if (parse_size_arg(id, &panel) && panel < WSAP_PANEL_COUNT)
                ok = wsap_ide_toggle_float(ide, (wsap_dock_panel_id)panel, group);
            break;
        }
        if (strcmp(payload, "__snippets__") == 0) {
            wsap_modals_open_snippets(ide);
            free(payload);
            return true;
        }
        wsap_action_id id = wsap_action_find(payload);
        wsap_modal_extra *cmd_ex = (id == WSAP_ACT_TERMINAL_SHOW_CHARACTER_PALETTE)
            ? modal_extra_ensure(ide)
            : NULL;
        /* An explicit Terminal command can also be selected from an editor. */
        if (cmd_ex) {
            cmd_ex->force_char_target_term = true;
        }
        ok = (id != WSAP_ACT_NONE) && wsap_dispatch_action(ide, id, NULL);
        wsap_modal_extra *after_ex = modal_extra_get(ide);
        if (after_ex && id == WSAP_ACT_TERMINAL_SHOW_CHARACTER_PALETTE) {
            after_ex->force_char_target_term = false;
        }
        break;
    }

    case WSAP_MODAL_FILE_FINDER:
        ok = secondary ? wsap_ide_open_file_beside(ide, payload, NULL) != NULL
                       : wsap_ide_open_recent_file(ide, payload);
        break;

    case WSAP_MODAL_PROJECT_SYMBOLS:
    case WSAP_MODAL_OUTLINE:
    case WSAP_MODAL_REFERENCES:
        ok = *payload ? wsap_ide_open_file(ide, payload, symbol_line, symbol_col) != NULL
                      : wsap_ide_jump_to(ide, symbol_line, symbol_col);
        break;

    case WSAP_MODAL_RECENT_FILES:
    case WSAP_MODAL_TAB_SWITCHER: {
        wsap_pane *pane;
        size_t idx;
        if (kind == WSAP_MODAL_RECENT_FILES && secondary) {
            ok = wsap_ide_open_file_beside(ide, payload, NULL) != NULL;
        } else if (wsap_ide_tab_by_id(ide, tab_id, &pane, &idx)) {
            wsap_ide_visit_tab(ide, pane, idx);
            ok = true;
        } else if (kind == WSAP_MODAL_RECENT_FILES) {
            ok = wsap_ide_open_recent_file(ide, payload);
        }
        break;
    }

    case WSAP_MODAL_RECENT_PROJECTS:
    case WSAP_MODAL_WORKTREES:
        wsap_ide_open_folder(ide, payload);
        file_cache_invalidate(ide);
        ok = true;
        break;

    case WSAP_MODAL_BRANCHES: {
        if (ide->git && payload[0]) {
            if (wsap_git_checkout_branch(ide->git, payload) == WSAP_GIT_OK) {
                file_cache_invalidate(ide);
                wsap_ide_refresh_git_for_active(ide);
                wsap_ide_update_statusbar(ide);
                wsap_panels_rebuild_for(ide, WSAP_PANEL_GIT);
                char msg[192];
                snprintf(msg, sizeof(msg), "Switched to %s", payload);
                wsap_ide_show_toast(ide, msg, NULL);
                ok = true;
            } else {
                const char *err = wsap_git_last_error(ide->git);
                wsap_ide_show_toast(ide, (err && err[0]) ? err : "Checkout failed", NULL);
            }
        }
        break;
    }

    case WSAP_MODAL_STASHES: {
        size_t idx = 0u;
        if (ide->git && parse_size_arg(payload, &idx)) {
            wsap_git_err err = secondary
                ? wsap_git_stash_pop(ide->git, idx)
                : wsap_git_stash_apply(ide->git, idx);
            if (err == WSAP_GIT_OK) {
                file_cache_invalidate(ide);
                wsap_ide_refresh_git_for_active(ide);
                wsap_panels_rebuild_for(ide, WSAP_PANEL_GIT);
                wsap_ide_show_toast(ide, secondary ? "Popped stash" : "Applied stash", NULL);
                ok = true;
            } else {
                const char *msg = wsap_git_last_error(ide->git);
                wsap_ide_show_toast(ide, (msg && msg[0]) ? msg : "Stash operation failed", NULL);
            }
        }
        break;
    }

    case WSAP_MODAL_UI_FONT:
    case WSAP_MODAL_BUFFER_FONT:
    case WSAP_MODAL_TERMINAL_FONT: {
        wsap_font_setting setting = wsap_font_picker_setting(&ide->settings, kind);
        bool changed = !*setting.family || strcmp(*setting.family, payload);
        if (changed) {
            free(*setting.family);
            *setting.family = payload;
            payload = NULL;
        }
        if (font_size > 0) {
            changed |= *setting.size != font_size;
            *setting.size = font_size;
            *setting.unit = font_unit;
        }
        if (changed) {
            if (kind != WSAP_MODAL_TERMINAL_FONT) wsap_ide_refresh_style(ide);
            wsap_ide_sync_fonts(ide);
        }
        wsap_panels_refresh_settings(ide);
        ok = true;
        break;
    }

    case WSAP_MODAL_THEMES:
        select_theme(ide, payload, false);
        ok = true;
        break;

    case WSAP_MODAL_LANGUAGES: {
        size_t lv = 0u;
        wsap_editor_view *ev = wsap_ide_active_editor(ide);
        if (ev && parse_size_arg(payload, &lv) && lv < (size_t)WSAP_LANG_COUNT) {
            wsap_ide_set_active_language(ide, (enum wsap_lang)lv);
            char msg[96];
            snprintf(msg, sizeof(msg), "Language: %s", wsap_lang_name((enum wsap_lang)lv));
            wsap_ide_show_toast(ide, msg, NULL);
            ok = true;
        }
        break;
    }

    case WSAP_MODAL_PYTHON_VENVS: {
        if (strcmp(payload, "__auto__") == 0) {
            wsap_ide_set_python_venv(ide, NULL);
            ok = true;
        } else if (strcmp(payload, "__custom__") == 0) {
            wsap_modals_open_prompt(ide, WSAP_PROMPT_PYTHON_VENV,
                                    "Python Venv or Interpreter Path",
                                    wsap_settings_python_venv(&ide->settings, wsap_ide_python_root(ide)));
            free(payload);
            return true;
        } else if (payload[0]) {
            wsap_ide_set_python_venv(ide, payload);
            ok = true;
        }
        break;
    }

    case WSAP_MODAL_ICON_PACKS: {
        if (strcmp(payload, "__builtin__") == 0) {
            wsap_ide_set_icon_pack(ide, NULL);
            ok = true;
        } else if (strcmp(payload, "__custom__") == 0) {
            wsap_modals_open_prompt(ide, WSAP_PROMPT_INSTALL_ICON_PACK,
                                    "Install Icon Pack (VS Code / GitHub / Path)", "");
            free(payload);
            return true;
        } else if (strncmp(payload, "__install__:", 12) == 0) {
            wsap_ide_install_icon_pack(ide, payload + 12);
            ok = true;
        } else if (payload[0]) {
            wsap_ide_set_icon_pack(ide, payload);
            ok = true;
        }
        break;
    }

    case WSAP_MODAL_ENCODINGS: {
        size_t ev_idx = 0u;
        wsap_editor_view *ev = wsap_ide_active_editor(ide);
        size_t count = sizeof(WSAP_ENCODING_ITEMS) / sizeof(WSAP_ENCODING_ITEMS[0]);
        if (ev && ev->doc && !ev->read_only && parse_size_arg(payload, &ev_idx) && ev_idx < count) {
            const wsap_encoding_item *item = &WSAP_ENCODING_ITEMS[ev_idx];
            editor_document_set_encoding(ev->doc, (struct editor_encoding_info){item->encoding, item->bom});
            wsap_editor_view_notify_change(ev);
            char msg[96];
            snprintf(msg, sizeof(msg), "Encoding: %s", item->label);
            wsap_ide_show_toast(ide, msg, NULL);
            ok = true;
        }
        break;
    }

    case WSAP_MODAL_PROFILES:
        ok = apply_settings_profile(ide, payload);
        break;

    case WSAP_MODAL_TASKS: {
        size_t idx = 0u;
        if (parse_size_arg(payload, &idx)) {
            ok = wsap_ide_run_task(ide, idx);
        }
        break;
    }

    case WSAP_MODAL_LSP_COMMANDS: {
        if (!strncmp(payload, RESTART_SERVER_COMMAND, strlen(RESTART_SERVER_COMMAND))) {
            restart_server_from_picker(ide, payload);
            ok = true;
        } else if (strcmp(payload, "project_symbols::Toggle") == 0 && lsp_args[0]) {
            wsap_modals_open(ide, WSAP_MODAL_PROJECT_SYMBOLS);
            snprintf(ide->modal_query, sizeof(ide->modal_query), "%s", lsp_args);
            if (ide->modal_input) wui_tk_input_set_text(ide->modal_input, lsp_args);
            dispatch_project_symbol_query(ide);
            wsap_modals_refresh(ide);
            ok = true;
        } else {
            wsap_action_id id = wsap_action_find(payload);
            char arg_json[2048];
            const char *action_arg = NULL;
            if (id == WSAP_ACT_EDITOR_RENAME && lsp_args[0] &&
                lsp_json_encode_string(lsp_args, arg_json, sizeof(arg_json))) {
                action_arg = arg_json;
            }
            ok = (id != WSAP_ACT_NONE) && wsap_dispatch_action(ide, id, action_arg);
        }
        break;
    }

    case WSAP_MODAL_DEBUG_SESSIONS: {
        size_t idx = 0u;
        if (parse_size_arg(payload, &idx)) {
            ok = secondary ? wsap_debug_edit_item(ide, idx) : wsap_debug_start_item(ide, idx);
        }
        break;
    }

    case WSAP_MODAL_DEBUG_THREADS: {
        int64_t tid = 0;
        if (ide->dap && parse_int64_arg(payload, &tid)) {
            ok = wsap_dap_request_stack(ide->dap, tid);
            wsap_ide_activate_dock_panel(ide, WSAP_PANEL_DEBUG);
        }
        break;
    }

    case WSAP_MODAL_DIAGNOSTICS: {
        size_t off = 0u;
        wsap_editor_view *ev = wsap_ide_active_editor(ide);
        if (ev && ev->doc && parse_size_arg(payload, &off)) {
            uint64_t len = editor_text_length(editor_document_text(ev->doc));
            if (off > len) off = (size_t)len;
            wsap_cursors_set(&ev->cursors, (uint64_t)off, (uint64_t)off);
            wsap_editor_view_scroll_to_caret(ev);
            wui_tk_widget_invalidate_flags(&ev->widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
            wsap_ide_update_statusbar(ide);
            ok = true;
        }
        break;
    }

    case WSAP_MODAL_NEW_PROCESS: {
        size_t idx = 0u;
        if (parse_size_arg(payload, &idx)) {
            if (np_tab == 2) ok = secondary ? wsap_debug_edit_item(ide, idx) : wsap_debug_start_item(ide, idx);
            else if (np_tab == 3) ok = wsap_ide_run_task(ide, idx);
        }
        break;
    }

    default:
        break;
    }

    if (ok && wsap_modal_lists_files(kind) && symbol_line)
        wsap_ide_jump_to(ide, symbol_line, symbol_col);
    free(payload);
    return ok;
}

void wsap_modals_remove_selected(wsap_ide *ide)
{
    if (!ide) return;
    size_t visible = modal_visible_count(ide);
    if (visible == 0u || ide->picker_selected >= visible) return;
    size_t saved_sel = ide->picker_selected;
    const wsap_picker_entry *sel = &ide->picker_items[saved_sel];

    if (ide->modal_kind == WSAP_MODAL_RECENT_PROJECTS) {
        if (!sel->payload || !sel->payload[0]) return;
        wsap_ide_forget_project(ide, sel->payload);
        populate_picker(ide, WSAP_MODAL_RECENT_PROJECTS);
        if (saved_sel >= ide->picker_count && ide->picker_count > 0u) {
            ide->picker_selected = ide->picker_count - 1u;
        } else {
            ide->picker_selected = saved_sel;
        }
        wsap_modals_refresh(ide);
        return;
    }

    if (ide->modal_kind == WSAP_MODAL_TAB_SWITCHER) {
        wsap_pane *pane;
        size_t tab_idx;
        if (wsap_ide_tab_by_id(ide, sel->tab_id, &pane, &tab_idx))
            wsap_ide_close_tab(ide, pane, tab_idx, false);
        if (ide->modal_kind != WSAP_MODAL_TAB_SWITCHER) return;
        populate_picker(ide, WSAP_MODAL_TAB_SWITCHER);
        if (saved_sel >= ide->picker_count && ide->picker_count > 0u) {
            ide->picker_selected = ide->picker_count - 1u;
        } else {
            ide->picker_selected = saved_sel;
        }
        wsap_modals_refresh(ide);
    }
}

static void picker_list_sync_scroll(wsap_picker_list *pl, wui_tk_rect2f bounds,
                                    size_t visible, float row_h)
{
    float content_h = (float)visible * row_h;
    if (pl->follow_selection && bounds.height > 0) {
        float top = (float)pl->ide->picker_selected * row_h;
        /* A scale change can resize the preview between input events.
         * Keep the name visible even when a sample is taller than the list. */
        float height = fminf(row_h, bounds.height);
        pl->scroll_y = wui_tk_clamp_f(pl->scroll_y, top - (bounds.height - height), top);
    }
    if (bounds.height > 0 || !visible)
        pl->scroll_y = wui_tk_clamp_f(pl->scroll_y, 0, fmaxf(0, content_h - bounds.height));
    wsap_scrollbar_layout_vertical(&pl->scrollbar, &pl->widget, bounds, content_h, pl->scroll_y);
}

static void picker_list_layout(wui_tk_widget *widget, wui_tk_rect2f bounds)
{
    wsap_picker_list *pl = WUI_TK_CONTAINER_OF(widget, wsap_picker_list, widget);
    if (!pl->ide) return;
    picker_list_sync_scroll(pl, bounds, modal_visible_count(pl->ide), wsap_picker_row_height(pl->ide));
}

static ptrdiff_t picker_list_row_at(const wsap_picker_list *pl, wui_tk_vec2f pos)
{
    if (!pl || !pl->ide || pl->ide->modal_kind == WSAP_MODAL_NONE) return -1;
    wui_tk_rect2f bounds = wui_tk_custom_bounds(&pl->widget);
    if (pos.x < 0.0f || pos.x >= bounds.width || pos.y < 0.0f || pos.y >= bounds.height) {
        return -1;
    }
    size_t visible = modal_visible_count(pl->ide);
    if (visible == 0u) return -1;
    float row_h = wsap_picker_row_height(pl->ide);
    if (row_h <= 0.0f || !isfinite(row_h)) return -1;
    float sy = wui_tk_clamp_f(pl->scroll_y, 0, fmaxf(0, visible * row_h - bounds.height));
    float doc_y = pos.y + sy;
    if (doc_y < 0.0f || !isfinite(doc_y)) return -1;
    size_t idx = (size_t)floorf(doc_y / row_h);
    float next_ry = (float)(idx + 1u) * row_h - sy;
    if (wui_tk_widget_px(&pl->widget, pos.y) >= wui_tk_widget_px(&pl->widget, next_ry)) {
        idx++;
    }
    return idx < visible ? (ptrdiff_t)idx : -1;
}

/* A label is a path for a file row, with its file name at offset name, and
 * plain text when name is SIZE_MAX. */
static const wsap_picker_hl_slot *picker_list_get_hl(wsap_picker_list *pl,
                                                     const char *label, size_t name,
                                                     const char *query,
                                                     uint64_t query_gen)
{
    if (!pl || !label || !label[0] || !query || !query[0]) return NULL;
    size_t h = (size_t)(((uintptr_t)label >> 4) ^ ((uintptr_t)label >> 12));
    size_t set = (h & 31u) * 2u; /* 32 sets x 2 ways = 64 slots */
    for (size_t w = 0u; w < 2u; w++) {
        wsap_picker_hl_slot *s = &pl->hl_cache[set + w];
        if (s->valid && s->label_ptr == label && s->query_gen == query_gen) {
            return s;
        }
    }
    size_t victim = set;
    if (pl->hl_cache[set].valid && pl->hl_cache[set].query_gen == query_gen) {
        victim = set + 1u;
        if (pl->hl_cache[victim].valid && pl->hl_cache[victim].query_gen == query_gen) {
            victim = set + (pl->hl_replace_toggle++ & 1u);
        }
    }
    wsap_picker_hl_slot *dst = &pl->hl_cache[victim];
    size_t pos_count = 0u;
    int score = -1;
    if (name != SIZE_MAX)
        score = wsap_file_match_score(query, label, name, dst->match_pos, 64u, &pos_count);
    else if (is_subseq_ci(query, label))
        score = wsap_fuzzy_score(query, label, dst->match_pos, 64u, &pos_count);
    dst->label_ptr = label;
    dst->query_gen = query_gen;
    dst->match_count = (score >= 0 && pos_count > 0u)
        ? (uint8_t)(pos_count > 64u ? 64u : pos_count)
        : 0u;
    dst->valid = true;
    return dst;
}

static bool picker_resolve_file_icon(const wsap_ide *ide,
                                     const char *name_or_path,
                                     uint32_t icon_px,
                                     wui_tk_image_ref *out_ref)
{
    if (!ide || !ide->icon_cache || !out_ref) return false;
    const wsap_theme *th = ide->theme ? ide->theme : wsap_theme_at(0);
    if (ide->icon_pack && name_or_path && name_or_path[0]) {
        const char *svg = wsap_icon_pack_resolve_file(ide->icon_pack, name_or_path);
        if (svg && wsap_icon_cache_get_path(ide->icon_cache, svg, th->fg_muted,
                                            icon_px, out_ref)) {
            return true;
        }
    }
    wsap_icon_id icon_id = WSAP_ICON_FILE;
    wui_tk_color icon_col = th->fg_muted;
    wsap_icon_for_file(th, name_or_path, &icon_id, &icon_col);
    return wsap_icon_cache_get(ide->icon_cache, icon_id, icon_col, icon_px, out_ref);
}

static bool picker_resolve_row_icon(const wsap_ide *ide,
                                    const wsap_picker_entry *e,
                                    uint32_t icon_px,
                                    wui_tk_image_ref *out_ref)
{
    if (!ide || !ide->icon_cache || !e || !out_ref) return false;
    const wsap_theme *th = ide->theme ? ide->theme : wsap_theme_at(0);
    if (e->create)
        return wsap_icon_cache_get(ide->icon_cache, WSAP_ICON_PLUS, th->fg_muted, icon_px, out_ref);
    if (wsap_modal_lists_files(ide->modal_kind) || ide->modal_kind == WSAP_MODAL_REFERENCES) {
        const char *path = (e->payload && e->payload[0]) ? e->payload : e->label;
        return picker_resolve_file_icon(ide, path, icon_px, out_ref);
    }
    if (ide->modal_kind == WSAP_MODAL_TAB_SWITCHER &&
        ide->active_pane && e->index >= 0 &&
        (size_t)e->index < ide->active_pane->tab_count) {
        const wsap_tab *t = ide->active_pane->tabs[e->index];
        if (!t) return false;
        wui_tk_color tint;
        wsap_icon_id id = wsap_special_tab_icon(th, t->kind, &tint);
        if (id != WSAP_ICON_NONE) {
            return wsap_icon_cache_get(ide->icon_cache, id, tint, icon_px, out_ref);
        }
        return picker_resolve_file_icon(ide, t->path ? t->path : t->title, icon_px, out_ref);
    }
    return false;
}

static wui_tk_vec2f picker_list_measure(const wui_tk_widget *widget,
                                        wui_tk_constraintsf limits)
{
    /* The results row shares its available space between the list and preview. */
    (void)widget;
    return limits.min;
}

static void picker_file_status(const wsap_ide *ide, const wui_tk_widget *widget, wui_tk_canvas *canvas,
                               const wsap_theme *th, const wsap_picker_entry *entry, wui_tk_rect2f *row,
                               float opacity)
{
    if (row->width < 180 || !wsap_modal_lists_files(ide->modal_kind)) return;
    const wsap_tab *tab = wsap_ide_last_file_tab(ide, entry->payload, NULL, NULL);
    if (!tab) {
        wui_tk_image_ref icon;
        float scale = wui_tk_widget_scale(widget);
        uint32_t px = (uint32_t)wui_tk_max_i32(1, wui_tk_snap_px(scale, 14));
        if (!entry->recent || !ide->icon_cache ||
            !wsap_icon_cache_get(ide->icon_cache, WSAP_ICON_HISTORY, th->fg_muted, px, &icon)) return;
        float y = (float)wui_tk_snap_px(scale, row->y + (row->height - 14) / 2) / scale;
        wui_tk_canvas_image(canvas, (wui_tk_rect2f){row->x + row->width - 18, y, 14, 14}, &icon,
                            (uint8_t)round_px(opacity * 255.0f));
        row->width -= 26;
        return;
    }
    bool dirty = tab->editor && editor_document_modified(tab->editor->doc);
    const char *text = dirty ? "Modified" : tab == wsap_ide_active_tab(ide) ? "Active" : "Open";
    wui_tk_text_spec font = { .role = WUI_TK_FONT_REGULAR, .size = 11, .weight = 500 };
    wui_tk_str label = wui_tk_str_from(text, strlen(text));
    float width = ceilf(wui_tk_widget_measure_text(widget, font, label).x) + 16;
    wui_tk_rect2f badge = {row->x + row->width - width, row->y + (row->height - 18) / 2, width, 18};
    wui_tk_color color = dirty ? th->accent :
        wui_tk_color_lerp(th->fg_muted, th->fg, 0.55f);
    wui_tk_canvas_rounded_rect(canvas, badge, 5, wui_tk_color_opacity(color, opacity * 0.13f));
    badge.x += 8;
    wui_tk_canvas_text(canvas, badge, label, wui_tk_color_opacity(color, opacity), font);
    row->width -= width + 12;
}

static void picker_list_paint(const wui_tk_widget *widget, wui_tk_canvas *canvas)
{
    wsap_picker_list *pl = WUI_TK_CONTAINER_OF((wui_tk_widget *)widget, wsap_picker_list, widget);
    const wsap_ide *ide = pl->ide;
    if (!ide) return;
    wui_tk_rect2f bounds = canvas->bounds;
    if (bounds.width <= 0.0f || bounds.height <= 0.0f) return;
    float opacity = wui_tk_css_effective_opacity(&widget->style);
    if (opacity <= 0.0f) return;

    if (!wui_tk_canvas_push_clip(canvas, bounds)) return;
    if (ide->modal_kind == WSAP_MODAL_NONE) {
        wui_tk_canvas_pop_clip(canvas);
        return;
    }

    const wsap_theme *th = ide->theme ? ide->theme : wsap_theme_at(0);
    float row_h = wsap_picker_row_height(ide);
    if (row_h <= 0.0f || !isfinite(row_h)) {
        wui_tk_canvas_pop_clip(canvas);
        return;
    }
    size_t visible = modal_visible_count(ide);

    const wsap_modal_extra *ex = modal_extra_get(ide);
    picker_list_sync_scroll(pl, bounds, visible, row_h);
    if (visible == 0u) {
        const char *msg = "No matching items";
        if (ide->modal_kind == WSAP_MODAL_PROJECT_SYMBOLS)
            msg = ide->sym_scanning && !(ex && ex->symbols_answered)
                ? "Searching project symbols..." : "No matching symbols";
        if (ide->modal_kind == WSAP_MODAL_WEB_THEMES && !modal_uses_fuzzy_filter(ide)) {
            msg = wsap_modals_theme_pending(ide) ? "Press Escape to cancel"
                                               : "Enter a theme name and press Enter to search";
        }
        wui_tk_text_spec empty_spec = wsap_picker_font(ide);
        wui_tk_rect2f er = { 6, 0, fmaxf(0, bounds.width - 12), row_h };
        wui_tk_canvas_text(canvas, er, wui_tk_str_from(msg, strlen(msg)),
                           wui_tk_color_opacity(th->fg_muted, opacity), empty_spec);
        wui_tk_canvas_pop_clip(canvas);
        return;
    }

    float content_h = (float)visible * row_h;
    float sy = pl->scroll_y;
    double first_d = floor((double)sy / (double)row_h);
    size_t first_row = (isfinite(first_d) && first_d > 0.0)
        ? (first_d > (double)visible ? visible : (size_t)first_d) : 0u;
    double vis_d = ceil((double)bounds.height / (double)row_h) + 1.0;
    size_t vis_rows = (isfinite(vis_d) && vis_d > 0.0)
        ? (vis_d > (double)visible ? visible : (size_t)vis_d) : 0u;
    size_t end_row = (first_row < visible && vis_rows < visible - first_row)
        ? first_row + vis_rows : visible;

    bool scrollable = content_h > bounds.height + 0.5f;

    bool has_icons = ide->icon_cache != NULL &&
                     (wsap_modal_lists_files(ide->modal_kind) ||
                      ide->modal_kind == WSAP_MODAL_TAB_SWITCHER ||
                      ide->modal_kind == WSAP_MODAL_REFERENCES);
    float scale = wui_tk_widget_scale(widget);
    uint32_t icon_px = (uint32_t)wui_tk_max_i32(1, wui_tk_min_i32(wui_tk_snap_px(scale, 16.0f), 4096));
    uint8_t img_alpha = (uint8_t)round_px(opacity * 255.0f);

    uint64_t query_gen = ex ? ex->query_gen : 0u;
    bool files = wsap_modal_lists_files(ide->modal_kind);
    char path_query[sizeof(ide->modal_query)];
    const char *query = ide->modal_query;
    if (files) {
        file_query(ide, path_query);
        query = path_query;
    } else if (ide->modal_kind == WSAP_MODAL_PROJECT_SYMBOLS && ex) {
        query = ex->shown_symbol_query;
    }
    bool do_hl = query[0] &&
        (modal_uses_fuzzy_filter(ide) || ide->modal_kind == WSAP_MODAL_WEB_THEMES);

    for (size_t i = first_row; i < end_row; i++) {
        const wsap_picker_entry *e = &ide->picker_items[i];
        float ry = (float)i * row_h - sy;
        wui_tk_rect2f row = {0, ry, bounds.width, row_h};
        bool selected = i == ide->picker_selected;
        if (selected || (pl->hovered >= 0 && (size_t)pl->hovered == i)) {
            wui_tk_canvas_rounded_rect(canvas, row, 4,
                wui_tk_color_opacity(selected ? th->active : th->hover, opacity));
        }

        float x = 6;
        float icon_y = (float)wui_tk_snap_px(scale, ry + (row_h - 16) / 2) / scale;
        if (has_icons) {
            wui_tk_image_ref icon;
            if (picker_resolve_row_icon(ide, e, icon_px, &icon)) {
                wui_tk_canvas_image(canvas, (wui_tk_rect2f){x, icon_y, 16, 16}, &icon, img_alpha);
            }
            x += 24;
        }
        if (e->pinned) {
            wui_tk_image_ref pin;
            wui_tk_rect2f ir = {x, icon_y, 16, 16};
            if (ide->icon_cache && wsap_icon_cache_get(ide->icon_cache, WSAP_ICON_PINNED, th->fg_muted, icon_px, &pin))
                wui_tk_canvas_image(canvas, ir, &pin, img_alpha);
            else
                wui_tk_canvas_text(canvas, ir, WUI_TK_LIT("P"),
                                   wui_tk_color_opacity(th->fg_muted, opacity), wsap_picker_font(ide));
            x += 24;
        }

        row.x = (float)wui_tk_snap_px(scale, x) / scale;
        /* File badges keep their place when the scrollbar comes and goes. */
        row.width -= row.x + (scrollable || files ? 12 : 6);
        picker_file_status(ide, widget, canvas, th, e, &row, opacity);
        if (row.width <= 0 || !wui_tk_canvas_push_clip(canvas, row)) continue;
        const wsap_picker_hl_slot *hl = NULL;
        bool detail_match = false;
        if (files && !e->create) {
            size_t name;
            const char *path = file_row_path(e, &name);
            if (do_hl) hl = picker_list_get_hl(pl, path, name, query, query_gen);
            wsap_picker_file_text(ide, widget, canvas, row, e->label, path, name,
                                  hl ? hl->match_pos : NULL, hl ? hl->match_count : 0);
            wui_tk_canvas_pop_clip(canvas);
            continue;
        }
        if (do_hl && !e->create) {
            hl = picker_list_get_hl(pl, e->label, SIZE_MAX, query, query_gen);
            if ((!hl || !hl->match_count) && e->detail && *e->detail) {
                hl = picker_list_get_hl(pl, e->detail, SIZE_MAX, query, query_gen);
                detail_match = true;
            }
        }
        wsap_picker_row_text(ide, widget, canvas, row, e, detail_match,
                             hl ? hl->match_pos : NULL, hl ? hl->match_count : 0);
        wui_tk_canvas_pop_clip(canvas);
    }

    wsap_scrollbar_paint_thumb(&pl->scrollbar, canvas->pixels, th);
    wui_tk_canvas_pop_clip(canvas);
}

static bool picker_list_event(wui_tk_widget *widget, const wui_tk_custom_event *event)
{
    wsap_picker_list *pl = WUI_TK_CONTAINER_OF(widget, wsap_picker_list, widget);
    wsap_ide *ide = pl->ide;
    const wui_tk_ui_event *ev = event ? event->raw : NULL;
    if (!ide || !ev || ide->modal_kind == WSAP_MODAL_NONE) return false;
    double offset = pl->scroll_y;
    if (wsap_scrollbar_event(&pl->scrollbar, widget, ev, &offset)) {
        pl->scroll_y = (float)offset;
        pl->hovered = -1;
        if (ev->data.pointer.kind == WUI_TK_POINTER_PRESS) pl->follow_selection = false;
        return true;
    }
    if (ev->kind != WUI_TK_EVENT_POINTER) return false;

    const wui_tk_pointer_event *p = &ev->data.pointer;
    if (p->kind == WUI_TK_POINTER_SCROLL) {
        size_t visible = modal_visible_count(ide);
        wui_tk_rect2f bounds = wui_tk_custom_bounds(widget);
        float row_h = wsap_picker_row_height(ide);
        float content_h = (float)visible * row_h;
        float max_scroll = (content_h > bounds.height && bounds.height > 0.0f)
            ? (content_h - bounds.height) : 0.0f;
        float step = p->notches ? row_h * 3.0f : row_h;
        float dy = wui_tk_scroll_delta(event, wui_tk_vec2f_splat(step)).y;
        if (dy == 0.0f) return false;
        if (max_scroll > 0.0f) {
            float next = wui_tk_clamp_f(pl->scroll_y + dy, 0, max_scroll);
            pl->follow_selection = false;
            if (next != pl->scroll_y) {
                pl->scroll_y = next;
                pl->hovered = picker_list_row_at(pl, event->pos);
                wui_tk_widget_invalidate_flags(widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
            }
        }
        return true;
    }

    if (p->kind == WUI_TK_POINTER_MOTION) {
        ptrdiff_t row = picker_list_row_at(pl, event->pos);
        if (row != pl->hovered) {
            pl->hovered = row;
            wui_tk_widget_invalidate_flags(widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
        }
        return true;
    }

    if (p->kind == WUI_TK_POINTER_LEAVE) {
        if (pl->hovered != -1) {
            pl->hovered = -1;
            wui_tk_widget_invalidate_flags(widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
        }
        return false;
    }

    if (p->kind == WUI_TK_POINTER_PRESS && p->button == WUI_TK_POINTER_BUTTON_PRIMARY) {
        ptrdiff_t row = picker_list_row_at(pl, event->pos);
        if (row >= 0) {
            ide->picker_selected = (size_t)row;
            wsap_modals_confirm(ide, (p->mods & WUI_TK_UI_MOD_SHIFT) != 0u);
            return true;
        }
    }
    return false;
}

static wui_tk_cursor picker_list_cursor(const wui_tk_widget *widget, wui_tk_vec2f pos)
{
    const wsap_picker_list *pl = WUI_TK_CONTAINER_OF(widget, const wsap_picker_list, widget);
    if (pl->scrollbar.hover || pl->scrollbar.dragging) return WUI_TK_CURSOR_AUTO;
    return picker_list_row_at(pl, pos) >= 0 ? WUI_TK_CURSOR_HAND : WUI_TK_CURSOR_AUTO;
}

static void picker_list_destroy(wui_tk_widget *widget)
{
    wsap_picker_list *pl = WUI_TK_CONTAINER_OF(widget, wsap_picker_list, widget);
    wsap_modal_extra *ex = modal_extra_get(pl->ide);
    if (ex && ex->picker_list == pl) {
        ex->picker_list = NULL;
    }
}

static const wui_tk_widget_ops WSAP_PICKER_LIST_OPS = {
    .name = "wsap_picker_list",
    .measure = picker_list_measure,
    .layout = picker_list_layout,
    .paint = picker_list_paint,
    .event = picker_list_event,
    .cursor = picker_list_cursor,
    .destroy = picker_list_destroy,
};

static wsap_picker_list *wsap_picker_list_new(wui_tk_widget *parent, wsap_ide *ide)
{
    if (!parent || !ide) return NULL;
    wsap_picker_list *pl = calloc(1u, sizeof(*pl));
    if (!pl) return NULL;
    pl->ide = ide;
    pl->hovered = -1;
    pl->follow_selection = true;
    wui_tk_widget_init(&pl->widget, &WSAP_PICKER_LIST_OPS, pl);
    pl->widget.impl.owns_storage = true;
    wui_tk_widget_set_class(&pl->widget, "ide-pane-col");
    if (!wui_tk_widget_add_child(parent, &pl->widget)) {
        wui_tk_widget_destroy(&pl->widget);
        return NULL;
    }
    return pl;
}

static void modal_format_status(const wsap_ide *ide, size_t visible, char *out, size_t cap)
{
    if (!out || cap == 0u) return;
    if (!ide || !ide->modal_title[0]) {
        out[0] = '\0';
        return;
    }
    if (modal_uses_fuzzy_filter(ide) && ide->picker_count > 0u) {
        const wsap_modal_extra *ex = modal_extra_get(ide);
        if (visible && has_create_row(ide) && !ex->create_row_hidden) --visible;
        snprintf(out, cap, "%s  (%zu)", ide->modal_title, visible);
    } else {
        snprintf(out, cap, "%s", ide->modal_title);
    }
}

static void np_tabs_sync_chrome(wsap_ide *ide)
{
    wsap_modal_extra *ex = modal_extra_get(ide);
    if (!ex || ide->modal_kind != WSAP_MODAL_NEW_PROCESS) return;
    for (int i = 0; i < 4; i++) {
        if (ex->np_tab_btns[i]) {
            wui_tk_widget_set_class(
                wui_tk_button_widget(ex->np_tab_btns[i]),
                i == ide->new_process_tab ? "ide-dock-tab active" : "ide-dock-tab");
        }
    }
}

static const struct {
    const char *label;
    wsap_modal_kind picker;
    wsap_dock_panel_id panel;
} search_modes[] = {
    { "Files", WSAP_MODAL_FILE_FINDER, WSAP_PANEL_FILES },
    { "Recent", WSAP_MODAL_RECENT_FILES, WSAP_PANEL_FILES },
    { "Find in Files", WSAP_MODAL_NONE, WSAP_PANEL_SEARCH },
    { "Symbols", WSAP_MODAL_PROJECT_SYMBOLS, WSAP_PANEL_FILES },
    { "Commands", WSAP_MODAL_COMMAND_PALETTE, WSAP_PANEL_FILES },
    { "Commits", WSAP_MODAL_NONE, WSAP_PANEL_GIT },
};

static void select_search_mode(wui_tk_button *button, void *ud)
{
    wsap_ide *ide = ud;
    size_t i = (size_t)(uintptr_t)wui_tk_button_widget(button)->userdata;
    wsap_modal_kind kind = search_modes[i].picker;
    if (kind == ide->modal_kind) {
        wui_tk_widget_focus(wui_tk_input_widget(ide->modal_input));
    } else if (kind != WSAP_MODAL_NONE) {
        open_modal(ide, kind, true);
    } else {
        char query[sizeof(ide->modal_query)];
        snprintf(query, sizeof(query), "%s", ide->modal_query);
        wsap_modals_close(ide);
        if (search_modes[i].panel == WSAP_PANEL_GIT) {
            wsap_panels_open_history(ide, NULL, query);
            return;
        }
        wsap_panels_open_search(ide, NULL);
        if (!ide->dock_search_input) return;
        if (*query && wui_tk_input_set_text(ide->dock_search_input, query) == WUI_TK_OK)
            wsap_panels_run_project_search(ide);
        wui_tk_input_select_all(ide->dock_search_input);
    }
}

static void add_search_modes(wsap_ide *ide)
{
    wui_tk_widget *row = wui_tk_row_new(ide->modal_list);
    if (!row) return;
    wui_tk_widget_set_class(row, "ide-search-modes");
    for (size_t i = 0; i < sizeof(search_modes) / sizeof(search_modes[0]); ++i) {
        if (search_modes[i].panel == WSAP_PANEL_GIT && !ide->git) continue;
        wui_tk_button *button = wui_tk_button_new(row, search_modes[i].label);
        if (!button) continue;
        wui_tk_widget *widget = wui_tk_button_widget(button);
        wui_tk_widget_set_class(widget, ide->modal_kind == search_modes[i].picker
            ? "ide-search-mode active" : "ide-search-mode");
        widget->userdata = (void *)(uintptr_t)i;
        wui_tk_button_on_click(button, select_search_mode, ide);
    }
}

static void confirm_picker(wui_tk_button *button, void *data)
{
    (void)button;
    wsap_modals_confirm(data, false);
}

static void confirm_picker_secondary(wui_tk_button *button, void *data)
{
    (void)button;
    wsap_modals_confirm(data, true);
}

static wui_tk_button *picker_action(wsap_ide *ide, wui_tk_widget *footer, wsap_icon_id icon,
                                     const char *name, const char *text, const char *key)
{
    wui_tk_widget *stack = wui_tk_stack_new(footer);
    if (!stack) return NULL;
    wui_tk_widget_set_class(stack, "ide-picker-action");
    wui_tk_label *caption = NULL;
    wui_tk_button *button = wsap_icon_label_button(ide->icon_cache, stack, icon,
        ide->theme->fg_muted, name, text, &caption);
    if (!button) return NULL;
    if (caption) {
        wui_tk_label *shortcut = wui_tk_label_new(wui_tk_label_widget(caption)->parent, key);
        if (shortcut) wui_tk_widget_set_class(wui_tk_label_widget(shortcut), "ide-picker-key");
    }
    wui_tk_widget_set_class(wui_tk_button_widget(button), "ide-picker-toggle");
    return button;
}

static void filter_branches(wui_tk_button *button, void *data)
{
    (void)button;
    wsap_modals_toggle_branch_filter(data);
}

static void ensure_picker_ui(wsap_ide *ide)
{
    wsap_modal_extra *ex = modal_extra_ensure(ide);
    if (!ex || !ide->modal_list) return;
    if (ex->picker_ui_mounted &&
        ex->picker_ui_kind == ide->modal_kind &&
        ex->picker_list != NULL &&
        ide->modal_list->first_child != NULL) {
        return;
    }

    modal_extra_clear_widgets(ex);
    wsap_ui_clear_children(ide->modal_list);
    wsap_font_setting setting = wsap_font_picker_setting(&ide->settings, ide->modal_kind);
    wui_tk_widget_set_class(ide->modal_list, setting.size ? "ide-pane-col ide-font-options" : "ide-pane-col");
    wui_tk_widget_set_scroll_offset(ide->modal_list, wui_tk_vec2i_make(0, 0));

    if (setting.size) {
        ex->font_picker = wsap_font_picker_new(ide->modal_list, ide, *setting.size, *setting.unit);
        if (ex->font_picker)
            wui_tk_widget_set_key_capture(wui_tk_input_widget(ex->font_picker->input),
                                          modal_input_key_capture, ide);
    }

    if (wsap_modal_lists_files(ide->modal_kind) ||
        ide->modal_kind == WSAP_MODAL_PROJECT_SYMBOLS ||
        ide->modal_kind == WSAP_MODAL_COMMAND_PALETTE)
        add_search_modes(ide);

    if (ide->modal_kind == WSAP_MODAL_LSP_COMMANDS) {
        wui_tk_label *hint = wui_tk_label_new(ide->modal_list, "");
        if (hint) {
            wui_tk_widget_set_class(wui_tk_label_widget(hint), "ide-picker-hint");
            ex->lsp_focus_hint = hint;
        }
        wui_tk_widget *args_row = wui_tk_row_new(ide->modal_list);
        if (args_row) {
            wui_tk_widget_set_class(args_row, "ide-picker-arguments");
            wui_tk_label *args_lbl = wui_tk_label_new(args_row, "Arguments");
            if (args_lbl) {
                wui_tk_widget_set_class(wui_tk_label_widget(args_lbl), "ide-picker-detail");
            }
            wui_tk_input *args_in = wui_tk_input_new(args_row, ide->lsp_args_query);
            if (args_in) {
                wui_tk_input_set_placeholder(args_in, "Arguments...");
                wui_tk_input_on_change(args_in, lsp_args_changed, ide);
                wui_tk_input_on_submit(args_in, lsp_args_submitted, ide);
                wui_tk_widget_set_key_capture(wui_tk_input_widget(args_in),
                                              lsp_args_key_capture, ide);
                ex->lsp_args_input = args_in;
            }
            ex->lsp_args_row = args_row;
        }
    }

    if (ide->modal_kind == WSAP_MODAL_NEW_PROCESS) {
        static const char *const TAB_NAMES[4] = { "Launch", "Attach", "Debug", "Task" };
        wui_tk_widget *tabs = wui_tk_row_new(ide->modal_list);
        if (tabs) {
            wui_tk_widget_set_class(tabs, "ide-dock-header");
            ex->np_tabs_row = tabs;
            for (int i = 0; i < 4; i++) {
                wui_tk_button *tb = wui_tk_button_new(tabs, TAB_NAMES[i]);
                if (tb) {
                    wui_tk_widget_set_class(
                        wui_tk_button_widget(tb),
                        i == ide->new_process_tab ? "ide-dock-tab active" : "ide-dock-tab");
                    wui_tk_button_widget(tb)->userdata = (void *)(intptr_t)i;
                    wui_tk_button_on_click(tb, new_process_tab_click, ide);
                    ex->np_tab_btns[i] = tb;
                }
            }
        }
    }

    wui_tk_widget *results = wui_tk_row_new(ide->modal_list);
    if (!results) return;
    wui_tk_widget_set_class(results, "ide-picker-results");
    ex->picker_list = wsap_picker_list_new(results, ide);
    if (picker_has_preview(ide->modal_kind))
        ex->symbol_preview = wsap_symbol_preview_new(results, ide);

    wui_tk_widget *footer = wui_tk_row_new(ide->modal_list);
    if (footer) {
        wui_tk_widget_set_class(footer, "ide-picker-footer");
        if (ide->modal_kind == WSAP_MODAL_BRANCHES) {
#ifdef __APPLE__
            const char *key = "Cmd+K";
#else
            const char *key = "Ctrl+K";
#endif
            wui_tk_button *filter = picker_action(ide, footer, WSAP_ICON_FILTER,
                                                  "Filter Branches", "Filter", key);
            if (filter) wui_tk_button_on_click(filter, filter_branches, ide);
        }
        if (ex->symbol_preview) {
            ex->preview_button = picker_action(ide, footer, WSAP_ICON_EYE, "Toggle Preview  " PICKER_PREVIEW_KEY,
                                               "Preview", PICKER_PREVIEW_KEY);
            if (ex->preview_button) wui_tk_button_on_click(ex->preview_button, toggle_picker_preview, ide);
        }
        if (ide->modal_kind == WSAP_MODAL_NEW_PROCESS || ide->modal_kind == WSAP_MODAL_DEBUG_SESSIONS) {
            ex->edit_button = picker_action(ide, footer, WSAP_ICON_EDIT, "Edit in debug.json  " PICKER_SPLIT_KEY,
                                            "Edit in debug.json", PICKER_SPLIT_KEY);
            if (ex->edit_button) wui_tk_button_on_click(ex->edit_button, confirm_picker_secondary, ide);
        }
        if (wsap_modal_lists_files(ide->modal_kind)) {
            ex->split_button = picker_action(ide, footer, WSAP_ICON_SPLIT, "Open to Side  " PICKER_SPLIT_KEY,
                                             "Open to Side", PICKER_SPLIT_KEY);
            if (ex->split_button) wui_tk_button_on_click(ex->split_button, confirm_picker_secondary, ide);
        }
        if (ide->modal_kind != WSAP_MODAL_PROJECT_SYMBOLS) {
            if (ex->preview_button) {
                wui_tk_widget *space = wui_tk_row_new(footer);
                if (space) wui_tk_widget_set_class(space, "ide-status-spacer");
            }
            ex->picker_status_lbl = wui_tk_label_new(footer, "");
            if (ex->picker_status_lbl)
                wui_tk_widget_set_class(wui_tk_label_widget(ex->picker_status_lbl), "ide-picker-status");
        }
        if (ex->font_picker) {
            wui_tk_widget *space = wui_tk_row_new(footer);
            if (space) wui_tk_widget_set_class(space, "ide-status-spacer");
            wui_tk_button *cancel = wui_tk_button_new(footer, "Cancel");
            wui_tk_widget_set_class(wui_tk_button_widget(cancel), "ide-search-mode");
            wui_tk_button_on_click(cancel, close_modal_click, ide);
            ex->apply_font = wui_tk_button_new(footer, "Apply");
            wui_tk_widget_set_class(wui_tk_button_widget(ex->apply_font), "ide-btn-accent ide-font-apply");
            wui_tk_button_on_click(ex->apply_font, confirm_picker, ide);
        }
    }
    ex->picker_ui_mounted = (ex->picker_list != NULL);
    ex->picker_ui_kind = ide->modal_kind;
}

static void modal_show_overlay(wsap_ide *ide)
{
    if (!ide || !ide->modal_overlay) return;
    wsap_ide_cancel_chord(ide);
    if (ide->modal_backdrop) {
        if (ide->modal_open_visual && !ide->modal_closing &&
            ide->modal_progress >= 1.0f &&
            !ide->modal_backdrop->impl.hidden &&
            !ide->modal_overlay->impl.hidden) {
            if (ide->window) wui_tk_yasl_window_redraw(ide->window);
            return;
        }
        overlay_host_start_open(ide, WSAP_OVERLAY_ROLE_MODAL,
                                ide->modal_backdrop, ide->modal_overlay);
    } else {
        wui_tk_widget_set_hidden(ide->modal_overlay, false);
    }
}

void wsap_modals_refresh(wsap_ide *ide)
{
    if (!ide) return;
    if (ide->modal_kind == WSAP_MODAL_NONE) {
        if (ide->modal_backdrop && ide->modal_overlay) {
            overlay_host_start_close(ide, WSAP_OVERLAY_ROLE_MODAL,
                                     ide->modal_backdrop, ide->modal_overlay);
        } else if (ide->modal_overlay) {
            wui_tk_widget_set_hidden(ide->modal_overlay, true);
        }
        return;
    }

    score_and_sort_items(ide);
    size_t visible = modal_visible_count(ide);
    if (visible == 0u) {
        ide->picker_selected = 0u;
    } else if (ide->picker_selected >= visible) {
        ide->picker_selected = visible - 1u;
    }
    lsp_selector_sync_selection(ide);

    if (!ide->modal_overlay || !ide->modal_list) return;

    wsap_modal_extra *ex = modal_extra_get(ide);
    bool picker = modal_uses_picker_view(ide);
    bool preview = picker && picker_has_preview(ide->modal_kind) && ide->settings.finder_preview;
    const char *style = ex && ex->review ? "ide-overlay ide-review" : "ide-overlay";
    if (picker) {
        if (preview) style = "ide-overlay ide-search-picker preview";
        else if (visible <= 1 && !modal_uses_fuzzy_filter(ide))
            style = "ide-overlay ide-search-picker compact";
        else style = "ide-overlay ide-search-picker";
    }
    wui_tk_widget_set_class(ide->modal_overlay, style);

    if (picker) {
        set_modal_input_hidden(ide, false);
        ensure_picker_ui(ide);
        ex = modal_extra_get(ide);
        if (ex && ex->symbol_preview) {
            wui_tk_widget_set_hidden(ex->symbol_preview, !preview);
            if (ex->preview_button)
                wui_tk_widget_set_class(wui_tk_button_widget(ex->preview_button),
                                        preview ? "ide-picker-toggle active" : "ide-picker-toggle");
        }
        update_picker_preview(ide, ex, visible);
        if (ex && ex->edit_button) {
            wui_tk_widget *action = wui_tk_button_widget(ex->edit_button);
            wui_tk_widget_set_disabled(action, !visible);
            wui_tk_widget_set_hidden(action->parent, ide->modal_kind == WSAP_MODAL_NEW_PROCESS &&
                                                     ide->new_process_tab != 2);
        }
        if (ex && ex->apply_font)
            wui_tk_widget_set_disabled(wui_tk_button_widget(ex->apply_font), !visible || !ex->font_picker->valid);
        if (ex && ex->split_button)
            wui_tk_widget_set_disabled(wui_tk_button_widget(ex->split_button), !visible);
        if (ex && ex->picker_status_lbl) {
            if (ide->modal_title[0]) {
                char hdr[256];
                modal_format_status(ide, visible, hdr, sizeof(hdr));
                wui_tk_widget_set_hidden(wui_tk_label_widget(ex->picker_status_lbl), false);
                const char *cur = wui_tk_label_text(ex->picker_status_lbl);
                if (!cur || strcmp(cur, hdr) != 0) {
                    wui_tk_label_set_text(ex->picker_status_lbl, hdr);
                }
            } else {
                wui_tk_widget_set_hidden(wui_tk_label_widget(ex->picker_status_lbl), true);
            }
        }
        if (ide->modal_kind == WSAP_MODAL_LSP_COMMANDS) {
            lsp_selector_sync_chrome(ide);
        } else if (ide->modal_kind == WSAP_MODAL_NEW_PROCESS) {
            np_tabs_sync_chrome(ide);
        }
        if (ex && ex->picker_list) {
            wsap_picker_list *pl = ex->picker_list;
            pl->hovered = -1;
            /* The preview can resize the list before the next paint. */
            pl->follow_selection = true;
            wui_tk_widget_invalidate_flags(&pl->widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
        }
        modal_show_overlay(ide);
        return;
    }

    if (ex) {
        wsap_review_detach(ex->review);
        modal_extra_clear_widgets(ex);
    }
    wsap_ui_clear_children(ide->modal_list);
    wui_tk_widget_set_class(ide->modal_list, ex && ex->review ? "ide-review-dialog" : "ide-scroll-list");

    if (ex && ex->confirm_active) {
        set_modal_input_hidden(ide, true);
        wui_tk_label *title = wui_tk_label_new(ide->modal_list, ex->confirm_title);
        if (title) wui_tk_widget_set_class(wui_tk_label_widget(title), "ide-section-title");
        if (ex->confirm_msg[0]) {
            wui_tk_label *msg = wui_tk_label_new(ide->modal_list, ex->confirm_msg);
            if (msg) wui_tk_widget_set_class(wui_tk_label_widget(msg), "ide-picker-label");
        }
        if (ex->review) wsap_review_mount(ex->review, ide->modal_list);
        wui_tk_widget *actions = wui_tk_row_new(ide->modal_list);
        if (actions) {
            wui_tk_widget_set_class(actions, "ide-confirm-actions");
            wui_tk_widget *spacer = wui_tk_row_new(actions);
            if (spacer) wui_tk_widget_set_class(spacer, "ide-status-spacer");

            wui_tk_button *cancel_btn = wui_tk_button_new(actions, "Cancel");
            if (cancel_btn) {
                wui_tk_widget *cw = wui_tk_button_widget(cancel_btn);
                wui_tk_widget_set_class(cw, "ide-btn-compact");
                wui_tk_button_on_click(cancel_btn, confirm_cancel_click, ide);
                wui_tk_widget_set_key_capture(cw, confirm_button_key_capture, ide);
                ex->confirm_cancel_btn = cw;
            }
            if (ex->confirm_is_dirty) {
                wui_tk_button *disc_btn = wui_tk_button_new(actions, "Don't Save");
                if (disc_btn) {
                    wui_tk_widget *dw = wui_tk_button_widget(disc_btn);
                    wui_tk_widget_set_class(dw, "ide-btn-compact ide-btn-danger");
                    wui_tk_button_on_click(disc_btn, confirm_discard_click, ide);
                    wui_tk_widget_set_key_capture(dw, confirm_button_key_capture, ide);
                    ex->confirm_discard_btn = dw;
                }
            }
            wui_tk_button *ok_btn = wui_tk_button_new(actions, ex->confirm_label);
            if (ok_btn) {
                wui_tk_widget *ow = wui_tk_button_widget(ok_btn);
                bool destructive = !ex->confirm_is_dirty && label_is_destructive(ex->confirm_label);
                wui_tk_widget_set_class(ow, destructive ? "ide-btn-compact ide-btn-danger"
                                                        : "ide-btn-accent");
                wui_tk_button_on_click(ok_btn, confirm_save_click, ide);
                wui_tk_widget_set_key_capture(ow, confirm_button_key_capture, ide);
                ex->confirm_primary_btn = ow;
            }
        }
        modal_show_overlay(ide);
        return;
    }

    if (ex && ex->km_mode != WSAP_KM_MODE_NONE) {
        set_modal_input_hidden(ide, true);
        wui_tk_label *title = wui_tk_label_new(ide->modal_list, ide->modal_title);
        if (title) wui_tk_widget_set_class(wui_tk_label_widget(title), "ide-section-title");

        wui_tk_label *kl = wui_tk_label_new(ide->modal_list, "Keys (e.g. ctrl-shift-k)");
        if (kl) wui_tk_widget_set_class(wui_tk_label_widget(kl), "ide-row-muted");
        ex->km_keys_in = wui_tk_input_new(ide->modal_list, ex->km_keys_draft);
        if (ex->km_keys_in) {
            wui_tk_input_set_placeholder(ex->km_keys_in, "ctrl-shift-k");
            wui_tk_input_on_change(ex->km_keys_in, km_keys_changed, ide);
            wui_tk_input_on_submit(ex->km_keys_in, km_input_submitted, ide);
            wui_tk_widget_set_key_capture(wui_tk_input_widget(ex->km_keys_in),
                                          km_input_key_capture, ide);
        }

        wui_tk_label *al = wui_tk_label_new(ide->modal_list, "Action (leave empty or (unbind) to unbind)");
        if (al) wui_tk_widget_set_class(wui_tk_label_widget(al), "ide-row-muted");
        ex->km_action_in = wui_tk_input_new(ide->modal_list, ex->km_action_draft);
        if (ex->km_action_in) {
            wui_tk_input_set_placeholder(ex->km_action_in, "editor::Format");
            wui_tk_input_on_change(ex->km_action_in, km_action_changed, ide);
            wui_tk_input_on_submit(ex->km_action_in, km_input_submitted, ide);
            wui_tk_widget_set_key_capture(wui_tk_input_widget(ex->km_action_in),
                                          km_input_key_capture, ide);
        }

        wui_tk_label *cl = wui_tk_label_new(ide->modal_list, "Context (optional)");
        if (cl) wui_tk_widget_set_class(wui_tk_label_widget(cl), "ide-row-muted");
        ex->km_context_in = wui_tk_input_new(ide->modal_list, ex->km_context_draft);
        if (ex->km_context_in) {
            wui_tk_input_set_placeholder(ex->km_context_in, "Editor");
            wui_tk_input_on_change(ex->km_context_in, km_context_changed, ide);
            wui_tk_input_on_submit(ex->km_context_in, km_input_submitted, ide);
            wui_tk_widget_set_key_capture(wui_tk_input_widget(ex->km_context_in),
                                          km_input_key_capture, ide);
        }

        ex->km_conflict_lbl = wui_tk_label_new(ide->modal_list, "");
        if (ex->km_conflict_lbl) {
            wui_tk_widget_set_class(wui_tk_label_widget(ex->km_conflict_lbl), "ide-row-muted");
        }
        km_update_conflict_label(ide);

        wui_tk_widget *actions = wui_tk_row_new(ide->modal_list);
        if (actions) {
            wui_tk_widget_set_class(actions, "ide-confirm-actions");
            wui_tk_widget *spacer = wui_tk_row_new(actions);
            if (spacer) wui_tk_widget_set_class(spacer, "ide-status-spacer");
            wui_tk_button *cbtn = wui_tk_button_new(actions, "Cancel");
            if (cbtn) {
                wui_tk_widget *cw = wui_tk_button_widget(cbtn);
                wui_tk_widget_set_class(cw, "ide-btn-compact");
                wui_tk_button_on_click(cbtn, close_modal_click, ide);
                wui_tk_widget_set_key_capture(cw, km_input_key_capture, ide);
                ex->km_cancel_btn = cw;
            }
            wui_tk_button *sbtn = wui_tk_button_new(
                actions, ex->km_mode == WSAP_KM_MODE_CREATE ? "Create Binding" : "Save Binding");
            if (sbtn) {
                wui_tk_widget *sw = wui_tk_button_widget(sbtn);
                wui_tk_widget_set_class(sw, "ide-btn-accent");
                wui_tk_button_on_click(sbtn, km_save_click, ide);
                wui_tk_widget_set_key_capture(sw, km_input_key_capture, ide);
                ex->km_save_btn = sw;
            }
        }
        modal_show_overlay(ide);
        return;
    }

    if (ex && ex->extensions_active) {
        set_modal_input_hidden(ide, true);
        wui_tk_label *title = wui_tk_label_new(ide->modal_list, "Extensions & Tooling");
        if (title) wui_tk_widget_set_class(wui_tk_label_widget(title), "ide-section-title");

        wui_tk_label *ic_sec = wui_tk_label_new(ide->modal_list, "Icon Theme");
        if (ic_sec) wui_tk_widget_set_class(wui_tk_label_widget(ic_sec), "ide-section-title");
        wui_tk_widget *ic_row = wui_tk_row_new(ide->modal_list);
        if (ic_row) {
            wui_tk_widget_set_class(ic_row, "ide-picker-row");
            const char *pname = ide->icon_pack ? wsap_icon_pack_name(ide->icon_pack) : NULL;
            wui_tk_label *pl = wui_tk_label_new(
                ic_row, (pname && pname[0]) ? pname : "Codicons (built-in)");
            if (pl) wui_tk_widget_set_class(wui_tk_label_widget(pl), "ide-picker-label");
            wui_tk_button *sbtn = wui_tk_button_new(ic_row, "Switch Icon Pack...");
            if (sbtn) {
                wui_tk_widget *sw = wui_tk_button_widget(sbtn);
                wui_tk_widget_set_class(sw, "ide-btn-accent");
                wui_tk_button_on_click(sbtn, ext_switch_icon_pack_click, ide);
                wui_tk_widget_set_key_capture(sw, ext_button_key_capture, ide);
                ex->ext_switch_btn = sw;
            }
        }

        wui_tk_label *sn_sec = wui_tk_label_new(ide->modal_list, "Snippets");
        if (sn_sec) wui_tk_widget_set_class(wui_tk_label_widget(sn_sec), "ide-section-title");
        wsap_snippet_list slist;
        char serr[128] = { 0 };
        bool sloaded = wsap_snippets_load(&slist, serr, sizeof(serr));
        if (!sloaded) memset(&slist, 0, sizeof(slist));
        size_t ext_sources = 0u;
        for (size_t si = 0u; si < slist.count; si++) {
            bool seen = false;
            const char *eid = slist.items[si].extension_id ? slist.items[si].extension_id : "";
            for (size_t sj = 0u; sj < si; sj++) {
                const char *prev = slist.items[sj].extension_id ? slist.items[sj].extension_id : "";
                if (strcmp(eid, prev) == 0) {
                    seen = true;
                    break;
                }
            }
            if (!seen) ext_sources++;
        }
        char sn_summary[160];
        if (!sloaded && serr[0]) {
            snprintf(sn_summary, sizeof(sn_summary), "Snippet store error: %.110s", serr);
        } else if (slist.count > 0u) {
            snprintf(sn_summary, sizeof(sn_summary), "%zu snippet%s from %zu extension%s",
                     slist.count, slist.count == 1u ? "" : "s",
                     ext_sources, ext_sources == 1u ? "" : "s");
        } else {
            snprintf(sn_summary, sizeof(sn_summary), "No VSIX snippets installed");
        }
        wsap_snippet_list_free(&slist);
        wui_tk_widget *sn_row = wui_tk_row_new(ide->modal_list);
        if (sn_row) {
            wui_tk_widget_set_class(sn_row, "ide-picker-row");
            wui_tk_label *sl_lbl = wui_tk_label_new(sn_row, sn_summary);
            if (sl_lbl) wui_tk_widget_set_class(wui_tk_label_widget(sl_lbl), "ide-picker-label");
            wui_tk_button *ibtn = wui_tk_button_new(sn_row, "Insert Snippet...");
            if (ibtn) {
                wui_tk_widget *iw = wui_tk_button_widget(ibtn);
                wui_tk_widget_set_class(iw, "ide-btn-accent");
                wui_tk_button_on_click(ibtn, ext_open_snippets_click, ide);
                wui_tk_widget_set_key_capture(iw, ext_button_key_capture, ide);
                ex->ext_snippets_btn = iw;
            }
        }
        wui_tk_widget *vsix_row = wui_tk_row_new(ide->modal_list);
        if (vsix_row) {
            wui_tk_widget_set_class(vsix_row, "ide-picker-row");
            wui_tk_label *vl_lbl = wui_tk_label_new(
                vsix_row, "Install local .vsix (declarative snippets only)");
            if (vl_lbl) wui_tk_widget_set_class(wui_tk_label_widget(vl_lbl), "ide-picker-label");
            wui_tk_button *vbtn = wui_tk_button_new(vsix_row, "Install VSIX...");
            if (vbtn) {
                wui_tk_widget *vw = wui_tk_button_widget(vbtn);
                wui_tk_widget_set_class(vw, "ide-btn-accent");
                wui_tk_button_on_click(vbtn, ext_install_vsix_click, ide);
                wui_tk_widget_set_key_capture(vw, ext_button_key_capture, ide);
                ex->ext_install_vsix_btn = vw;
            }
        }
        if (ide->vsix_status[0]) {
            wui_tk_label *st_lbl = wui_tk_label_new(ide->modal_list, ide->vsix_status);
            if (st_lbl) wui_tk_widget_set_class(wui_tk_label_widget(st_lbl), "ide-row-muted");
        }

        size_t lsp_count = 0u;
        const wsap_lsp_server_spec *specs = wsap_lsp_servers(&lsp_count);
        char lsp_hdr[64];
        snprintf(lsp_hdr, sizeof(lsp_hdr), "Language Servers (%zu)", lsp_count);
        wui_tk_label *lsec = wui_tk_label_new(ide->modal_list, lsp_hdr);
        if (lsec) wui_tk_widget_set_class(wui_tk_label_widget(lsec), "ide-section-title");
        for (size_t i = 0u; i < lsp_count; i++) {
            const wsap_lsp_server_spec *sp = &specs[i];
            wui_tk_widget *row = wui_tk_row_new(ide->modal_list);
            if (!row) continue;
            wui_tk_widget_set_class(row, "ide-picker-row");
            char left[160];
            snprintf(left, sizeof(left), "%s  ·  %s",
                     sp->language ? sp->language : "?",
                     sp->command ? sp->command : "?");
            wui_tk_label *ll = wui_tk_label_new(row, left);
            if (ll) wui_tk_widget_set_class(wui_tk_label_widget(ll), "ide-picker-label");
            char detail[256];
            const char *st = wsap_lsp_state_label(wsap_ide_lsp_state(ide, sp->command, detail, sizeof(detail)));
            wui_tk_label *sl = wui_tk_label_new(row, st);
            if (sl) wui_tk_widget_set_class(wui_tk_label_widget(sl), "ide-picker-detail");
        }

        size_t grammar_count = (size_t)(WSAP_LANG_COUNT - 1);
        char gram_hdr[64];
        snprintf(gram_hdr, sizeof(gram_hdr), "Built-in Language Grammars (%zu)", grammar_count);
        wui_tk_label *gsec = wui_tk_label_new(ide->modal_list, gram_hdr);
        if (gsec) wui_tk_widget_set_class(wui_tk_label_widget(gsec), "ide-section-title");
        char gram_buf[512];
        size_t off = 0u;
        gram_buf[0] = '\0';
        for (int g = (int)WSAP_LANG_C; g < (int)WSAP_LANG_COUNT; g++) {
            const char *gn = wsap_lang_name((enum wsap_lang)g);
            if (!gn || !gn[0]) continue;
            int w = snprintf(gram_buf + off, sizeof(gram_buf) - off,
                             "%s%s", off > 0u ? ", " : "", gn);
            if (w <= 0 || (size_t)w >= sizeof(gram_buf) - off) break;
            off += (size_t)w;
        }
        wui_tk_label *gl = wui_tk_label_new(ide->modal_list, gram_buf);
        if (gl) wui_tk_widget_set_class(wui_tk_label_widget(gl), "ide-row-muted");

        wui_tk_widget *actions = wui_tk_row_new(ide->modal_list);
        if (actions) {
            wui_tk_widget_set_class(actions, "ide-confirm-actions");
            wui_tk_widget *spacer = wui_tk_row_new(actions);
            if (spacer) wui_tk_widget_set_class(spacer, "ide-status-spacer");
            wui_tk_button *cbtn = wui_tk_button_new(actions, "Close");
            if (cbtn) {
                wui_tk_widget *cw = wui_tk_button_widget(cbtn);
                wui_tk_widget_set_class(cw, "ide-btn-compact");
                wui_tk_button_on_click(cbtn, close_modal_click, ide);
                wui_tk_widget_set_key_capture(cw, ext_button_key_capture, ide);
                ex->ext_close_btn = cw;
            }
        }
        modal_show_overlay(ide);
        return;
    }

    set_modal_input_hidden(ide, false);

    if (ide->modal_title[0]) {
        wui_tk_label *title = wui_tk_label_new(ide->modal_list, ide->modal_title);
        if (title) wui_tk_widget_set_class(wui_tk_label_widget(title), "ide-section-title");
    }

    if (ide->modal_kind == WSAP_MODAL_KEYSTROKE) {
        char info[192];
        if (!ide->keystroke_recording) {
            snprintf(info, sizeof(info), "Enter a shortcut (Enter to confirm, Esc to cancel)");
        } else if (ide->modal_query[0]) {
            snprintf(info, sizeof(info), "Captured: %.128s  (Enter to confirm, Del to clear, Esc to cancel)",
                     ide->modal_query);
        } else {
            snprintf(info, sizeof(info), "Press any key combination (Esc to cancel)");
        }
        wui_tk_label *hint = wui_tk_label_new(ide->modal_list, info);
        if (hint) wui_tk_widget_set_class(wui_tk_label_widget(hint), "ide-row-muted");
        modal_show_overlay(ide);
        return;
    }

    if (ide->modal_kind == WSAP_MODAL_PROMPT || ide->modal_kind == WSAP_MODAL_GO_TO_LINE) {
        wui_tk_label *hint = wui_tk_label_new(
            ide->modal_list,
            ide->modal_kind == WSAP_MODAL_GO_TO_LINE
                ? "Enter line or line:column, then press Enter (Esc to cancel)"
                : "Press Enter to confirm or Esc to cancel");
        if (hint) wui_tk_widget_set_class(wui_tk_label_widget(hint), "ide-row-muted");
        modal_show_overlay(ide);
        return;
    }

    modal_show_overlay(ide);
}

void wsap_modals_refresh_which_key(wsap_ide *ide)
{
    if (!ide || !ide->which_key_overlay) return;
    if (!ide->which_key_visible || ide->pending_hint_count == 0u) {
        if (ide->which_key_host) {
            overlay_host_start_close(ide, WSAP_OVERLAY_ROLE_WHICH_KEY,
                                     ide->which_key_host, ide->which_key_overlay);
        } else {
            wsap_ui_clear_children(ide->which_key_overlay);
            wui_tk_widget_set_hidden(ide->which_key_overlay, true);
        }
        return;
    }
    wsap_ui_clear_children(ide->which_key_overlay);

    char prefix[128] = { 0 };
    if (ide->pending_count > 0u) {
        wsap_binding_format_keys(ide->pending_strokes, ide->pending_count,
                                 prefix, sizeof(prefix));
    }
    char header[192];
    snprintf(header, sizeof(header), "Which Key  %s", prefix);
    wui_tk_label *hl = wui_tk_label_new(ide->which_key_overlay, header);
    if (hl) wui_tk_widget_set_class(wui_tk_label_widget(hl), "ide-section-title");

    wui_tk_widget *list = wui_tk_column_new(ide->which_key_overlay);
    wui_tk_widget_set_class(list, "ide-scroll-list");

    size_t count = ide->pending_hint_count;
    if (count > 24u) count = 24u;
    for (size_t i = 0u; i < count; i++) {
        const wsap_key_hint *h = &ide->pending_hints[i];
        char key_buf[64] = { 0 };
        wsap_keystroke_format(&h->next_stroke, key_buf, sizeof(key_buf));
        const char *desc = h->is_prefix ? "+prefix"
                         : (h->label && h->label[0]) ? h->label
                         : (h->action_name ? h->action_name : "");
        wui_tk_widget *row = wui_tk_row_new(list ? list : ide->which_key_overlay);
        if (!row) continue;
        wui_tk_widget_set_class(row, "ide-picker-row");
        wui_tk_label *kl = wui_tk_label_new(row, key_buf);
        if (kl) wui_tk_widget_set_class(wui_tk_label_widget(kl), "ide-wk-key");
        wui_tk_label *dl = wui_tk_label_new(row, desc);
        if (dl) wui_tk_widget_set_class(wui_tk_label_widget(dl), "ide-wk-desc");
    }

    if (ide->which_key_host) {
        overlay_host_start_open(ide, WSAP_OVERLAY_ROLE_WHICH_KEY,
                                ide->which_key_host, ide->which_key_overlay);
    } else {
        wui_tk_widget_set_hidden(ide->which_key_overlay, false);
    }
}

void wsap_modals_refresh_toast(wsap_ide *ide)
{
    if (!ide || !ide->toast_overlay) return;
    if (!ide->toast_text[0]) {
        if (ide->toast_host) {
            overlay_host_start_close(ide, WSAP_OVERLAY_ROLE_TOAST,
                                     ide->toast_host, ide->toast_overlay);
        } else {
            finish_toast_clear(ide);
            wui_tk_widget_set_hidden(ide->toast_overlay, true);
        }
        return;
    }

    /* Preserve ide->toast_label while removing any previous action button. */
    clear_toast_actions(ide);

    if (ide->toast_label) {
        wui_tk_label_set_text(ide->toast_label, ide->toast_text);
    }
    if (ide->toast_action_name[0]) {
        wsap_action_id id = wsap_action_find(ide->toast_action_name);
        const wsap_action_info *info = wsap_action_get(id);
        const char *label = (info && info->label && info->label[0])
            ? info->label
            : ide->toast_action_name;
        wui_tk_button *btn = wui_tk_button_new(ide->toast_overlay, label);
        if (btn) {
            wui_tk_widget_set_class(wui_tk_button_widget(btn), "ide-btn-compact");
            wui_tk_button_on_click(btn, toast_action_click, ide);
        }
    }
    if (ide->toast_host) {
        overlay_host_start_open(ide, WSAP_OVERLAY_ROLE_TOAST,
                                ide->toast_host, ide->toast_overlay);
    } else {
        wui_tk_widget_set_hidden(ide->toast_overlay, false);
    }
}

void wsap_modals_reopen_last_picker(wsap_ide *ide)
{
    if (!ide) return;
    wsap_modal_kind kind = modal_is_picker(ide->last_picker_kind)
        ? ide->last_picker_kind
        : WSAP_MODAL_COMMAND_PALETTE;
    wsap_modals_open(ide, kind);
}
