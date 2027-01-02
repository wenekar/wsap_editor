#ifndef WSAP_UI_EDITOR_VIEW_H
#define WSAP_UI_EDITOR_VIEW_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <wui_tk/view.h>

#include "editor/annotations.h"
#include "editor/document.h"
#include "editor/multicursor.h"
#include "editor/syntax.h"
#include "editor/vim/vim.h"
#include "ide/rich_text.h"
#include "ide/search.h"
#include "ide/settings.h"
#include "ui/caret.h"
#include "ui/preview/change.h"
#include "ui/mono.h"
#include "ui/scrollbar.h"
#include "ui/theme/theme.h"

/* Operating mode of the inline editor popup overlay. */
enum wsap_popup_mode {
    WSAP_POPUP_TEXT = 0,
    WSAP_POPUP_COMPLETIONS = 1,
    WSAP_POPUP_CODE_ACTIONS = 2,
};

/* Boxes of a text popup. The diagnostics are next to the anchor, and the body with
 * the title and documentation is behind them. */
enum wsap_popup_card_id {
    WSAP_POPUP_CARD_DIAG = 0,
    WSAP_POPUP_CARD_BODY = 1,
    WSAP_POPUP_CARD_COUNT,
};

/* One box of a text popup, with its own range of wrapped rows and scroll offset.
 * Rectangles are widget-local. */
struct wsap_popup_card {
    size_t first_row;
    size_t row_count;
    float rows_w;        /* Width of the widest row. */
    wui_tk_rect2i rect;  /* Empty while the card is absent. */
    wui_tk_rect2i body;  /* Viewport of the rows. */
    int scroll_px;
    float scroll_remainder_px;
    int scroll_max;      /* 0 when every row fits. */
};

/* One selectable entry displayed in an interactive editor popup list. */
struct wsap_popup_item {
    const char *label, *detail, *filter_text;
    int32_t kind;
    int32_t user_index;
};

/* Invoked when the user accepts an item from an interactive editor popup. */
typedef void (*wsap_popup_accept_cb)(void *ud, enum wsap_popup_mode mode,
                                     const struct wsap_popup_item *item,
                                     bool replace_word);

/* Fills out with the changes that item would make. Runs while the popup paints,
 * so it must not change the view. An empty result shows no preview. */
typedef void (*wsap_popup_preview_cb)(void *ud, const struct wsap_popup_item *item,
                                      struct wsap_change_preview *out);

/* One wrapped line of an item preview. */
struct wsap_preview_line {
    uint32_t row; /* Index in changes.rows, or UINT32_MAX for the item title. */
    uint32_t start;
    uint32_t end;
};

/* The popup next to an item list. It shows what the selected item would change,
 * and the title of the item if the list has no room for all of it. */
struct wsap_item_preview {
    wsap_popup_preview_cb load; /* NULL turns the preview off. */
    void *ud;
    struct wsap_change_preview changes;
    size_t item; /* Index in popup_items of the loaded changes, or SIZE_MAX. */
    struct wsap_preview_line *lines;
    size_t line_count;
    size_t line_cap;
    /* Geometry that the current layout was made for. */
    wui_tk_rect2i list;
    wui_tk_vec2i space;
    int anchor_y;
    int line_h;
    wui_tk_rect2i rect; /* Widget-local. Empty while hidden. */
    int scroll_px;
    int scroll_max;
    float scroll_remainder_px;
};

/* Invoked when typing warrants requesting completion candidates. */
typedef void (*wsap_popup_trigger_cb)(void *ud, char trigger_char,
                                      bool explicit_req);

/* Invoked when the user clicks the gutter code-action lightbulb icon. */
typedef void (*wsap_code_action_click_cb)(void *ud);

/* One foldable line range reported by an LSP server or external analyzer. */
struct wsap_fold_candidate {
    uint32_t start_line; /* 0-based inclusive */
    uint32_t end_line;   /* 0-based inclusive */
};

/* One byte-offset document highlight range. kind follows LSP
 * DocumentHighlightKind: 1 text, 2 read, 3 write. */
struct wsap_doc_highlight {
    uint64_t start;
    uint64_t end;
    uint8_t kind;
};

struct wsap_vim_result;

/* A key press, or owned text if length is not 0. */
struct wsap_vim_input {
    wui_tk_key_event key;
    char *text;
    size_t length;
};

/* A Vim command that waits for the system clipboard, and the input after it. */
struct wsap_vim_wait {
    uint32_t cp; /* The key of the command, or 0. */
    uint64_t since_ms; /* 0 until the first tick. */
    struct wsap_vim_input *inputs;
    size_t count;
    size_t capacity;
};

/* Receives host commands and the caret offset before the command ran. */
typedef void (*wsap_vim_cmd_cb)(void *ud, const struct wsap_vim_result *result, uint64_t origin);

struct wsap_editor_paint_cache;
struct wsap_editor_view;
struct wsap_diff_file;
struct wsap_inline_changes;

/* One line of a view of changes. Copying a selection of several rows leaves
 * out the kinds from WSAP_ROW_FILLER on. */
struct wsap_row_info {
    enum wsap_row_kind kind;
    uint32_t numbers[2]; /* Line number per column, or 0 for none. */
    bool selected;       /* Part of the change that commands act on. */
    bool collapsed;      /* Direction of the arrow of a gap or header. */
};

/* The input that activated a decorated row. */
enum wsap_row_input {
    WSAP_ROW_CLICK = 0,
    WSAP_ROW_CLICK_GUTTER,
    WSAP_ROW_OPEN, /* Click with Command or Control. */
    WSAP_ROW_ENTER,
};

/* Describes the document lines of a view that shows more than one file or
 * version. Replaces syntax colors, line numbers, folds, and breakpoints. The
 * owner keeps it valid until it detaches it or destroys the view. */
struct wsap_row_decor {
    void *ud;
    uint32_t columns;    /* Line number columns, 1 or 2. */
    uint32_t max_number; /* Greatest line number, for the column width. */
    uint64_t generation; /* Changes with any row description. */
    void (*row)(void *ud, const struct wsap_editor_view *view, uint32_t line,
                struct wsap_row_info *out);
    /* Stores up to max changed ranges of a line and returns their count. */
    size_t (*spans)(void *ud, const struct wsap_editor_view *view, uint32_t line,
                    struct wsap_row_span *out, size_t max);
    /* Stores up to max sorted tokens of a line and returns their count. */
    size_t (*tokens)(void *ud, const struct wsap_editor_view *view, uint32_t line,
                     const char *bytes, uint32_t length, struct wsap_tok *out, size_t max);
    /* Returns the header that stays above line while scrolling, or UINT32_MAX. */
    uint32_t (*sticky)(void *ud, const struct wsap_editor_view *view, uint32_t line);
    /* Returns true if it handled the input. It can replace the document. */
    bool (*activate)(void *ud, struct wsap_editor_view *view, uint32_t line,
                     enum wsap_row_input input);
    void (*focused)(void *ud, struct wsap_editor_view *view);
    void (*moved)(void *ud, struct wsap_editor_view *view); /* The caret changed lines. */
};

/* Retained wui_tk code editor viewport backed by editor_document, multi-cursor
 * state, incremental syntax highlighting, folding, and IDE annotations. */
typedef struct wsap_editor_view {
    wui_tk_widget widget;
    struct editor_document *doc;
    struct wsap_cursors cursors;
    struct wsap_block_move block_move; /* For wsap_edit_type(). */
    struct wsap_syntax *syntax;
    struct editor_folds *folds;
    struct editor_diagnostics *diagnostics;
    struct wsap_breakpoints breakpoints;
    uint32_t debug_line; /* One-based. Zero hides the stop marker. */
    struct wsap_inlay_hints inlay_hints;
    struct wsap_diff_hunks diff_hunks;
    /* Changes shown between the lines. NULL while all of them are closed. */
    struct wsap_inline_changes *changes;
    struct wsap_blame_info blame;
    uint64_t blame_revision;
    struct wsap_snippets snippets;
    struct wsap_kill_ring kill_ring;
    struct wsap_search_match *search_matches;
    size_t search_match_count;
    size_t search_active_index;
    bool search_matches_sorted;
    uint64_t search_max_match_len;
    bool owns_doc;

    uint64_t notified_revision;
    uint64_t parsed_revision;
    /* An edit left the shown folds and sticky scopes out of date. The view
     * refreshes them at structure_due_ms, 150 ms after the last edit. */
    bool structure_deferred;
    uint64_t structure_due_ms;
    uint64_t search_gen;
    uint64_t search_revision;
    uint64_t doc_hl_gen;
    uint64_t fold_cand_gen;
    const wsap_theme *theme;
    struct wsap_icon_cache *icon_cache; /* Borrowed from the workspace. */
    wui_tk_font_session *fonts;
    float font_size_px; /* Logical pixels, independent of the display scale. */
    wsap_mono_metrics mono;
    /* Cached monospace advance metrics for O(1) printable-ASCII measurement. */
    float space_w_px;
    float mono_ascii_adv_px[4];
    bool mono_ascii_uniform[4];
    bool mono_all_styles_uniform;
    /* Shared device pixel metrics for layout, painting, and hit testing. */
    int cell_w;
    int line_h;
    int gutter_w;
    int pad_y;
    int scrollbar_lane;
    int minimap_pitch;
    int popup_pad;
    int popup_rule_h;
    int scroll_x_px;
    int scroll_y_lines;
    int scroll_y_subrow;
    int scroll_y_px; /* Device pixels scrolled into the top visual row. */
    wui_tk_vec2f scroll_remainder_px;
    uint32_t tab_size;
    bool soft_tabs;
    bool soft_wrap;
    uint8_t line_numbers; /* 0=off, 1=absolute, 2=relative */
    bool show_inlay_hints;
    bool read_only;
    wsap_caret caret;
    uint32_t last_caret_line;
    bool last_caret_line_valid;
    bool dragging;
    uint8_t drag_mode; /* 0=char, 1=word, 2=line */
    uint64_t drag_anchor_start;
    uint64_t drag_anchor_end;
    wui_tk_vec2i drag_last_pos;
    uint64_t drag_autoscroll_due_ms;
    uint64_t click_at_ms;
    int click_count;
    wui_tk_vec2i last_click_pos;
    char hover_tooltip[512];

    /* Inline popup overlays (completion, hover, diagnostics, and rename). */
    char popup_title[128];
    uint8_t popup_diag_severity;
    struct wsap_rich_text popup_text; /* Diagnostics, then the body on a new line. */
    size_t popup_diag_end;
    struct wsap_popup_row *popup_rows; /* popup_text wrapped to popup_wrap_w. */
    size_t popup_row_count;
    size_t popup_row_cap;
    float popup_wrap_w;
    bool popup_rows_valid;
    struct wsap_popup_card popup_cards[WSAP_POPUP_CARD_COUNT];
    bool popup_visible;
    bool popup_is_hover;
    uint32_t popup_anchor_line;
    uint64_t popup_anchor_off;
    uint64_t popup_hl_start;
    uint64_t popup_hl_end;
    bool popup_has_anchor;
    bool blaming_hover;

    /* Cached popup geometry (widget-local) and text selection state. */
    wui_tk_rect2i popup_rect;
    wui_tk_rect2i popup_anchor_rect;
    bool popup_rect_valid;
    bool popup_has_sel;
    wui_tk_text_select popup_sel;
    enum wsap_popup_card_id popup_sel_card; /* Card in which the last press started. */

    /* Interactive completion and code-action popup list state. */
    enum wsap_popup_mode popup_mode;
    struct wsap_popup_item *popup_items;
    size_t popup_item_count;
    size_t *popup_filtered;
    size_t popup_filtered_count;
    size_t popup_selected;
    size_t popup_scroll;
    size_t popup_list_rows;
    float popup_scroll_remainder_px;
    size_t popup_hover_idx;
    bool popup_hover_valid;
    uint64_t popup_filter_anchor;
    uint64_t popup_filter_caret;
    bool popup_filter_anchor_valid;
    wsap_popup_accept_cb popup_on_accept;
    void *popup_accept_ud;
    void (*popup_release)(void *ud);
    struct wsap_item_preview item_preview;
    wsap_popup_trigger_cb on_completion_trigger;
    void *completion_trigger_ud;

    /* Semantic document highlights and latest request tracking. */
    struct wsap_doc_highlight *doc_highlights;
    size_t doc_highlight_count;
    uint64_t doc_highlights_rev;
    int64_t doc_highlight_req_id;
    uint64_t doc_highlight_req_rev;
    uint64_t doc_highlight_req_off;
    uint64_t doc_highlight_client_id;
    uint64_t doc_highlight_seen_off;
    uint64_t doc_highlight_seen_rev;
    /* The word at doc_highlight_seen_off, or an empty range there. */
    uint64_t doc_highlight_word_start;
    uint64_t doc_highlight_word_end;
    uint64_t doc_highlight_due_ms;
    bool doc_highlight_seen_valid;
    bool doc_highlight_due_valid;

    /* Pointer hover dwell tracking. */
    bool hover_pending;
    uint64_t hover_due_ms;
    uint32_t hover_line;
    uint32_t hover_col;
    uint64_t hover_off;
    uint64_t hover_word_start;
    uint64_t hover_word_end;
    wui_tk_vec2i hover_pos;
    bool hover_has_sent;

    /* Ctrl/Super+Click go-to-definition link target. */
    bool ctrl_link_active;
    uint32_t ctrl_link_line;
    uint64_t ctrl_link_start;
    uint64_t ctrl_link_end;

    /* Inline end-of-line git blame state and interactive hover card tracking. */
    bool inline_blame_enabled;
    wui_tk_rect2i blame_inline_rect;
    uint32_t blame_inline_line;
    bool blame_inline_valid;
    bool blame_hover_pending;
    uint64_t blame_hover_due_ms;
    uint32_t blame_hover_line;
    bool blame_popup_active;
    char blame_popup_hash[64];
    wui_tk_rect2i blame_popup_link_rect;
    wui_tk_rect2i blame_popup_hash_rect;
    bool blame_popup_link_hover;

    /* Cached overlay scrollbar metrics, geometry (widget-local), and drag state. */
    int cached_max_line_w;
    uint64_t cached_max_line_rev;
    uint64_t cached_max_line_layout;
    int cached_wrap_w_px;
    uint32_t cached_wrap_total_rows;
    bool cached_wrap_rows_valid;
    int cached_scroll_x_max;
    wsap_scrollbar vbar, hbar;

    /* Code-action lightbulb indicator state. */
    bool has_code_actions;
    wui_tk_rect2i lightbulb_rect;
    bool lightbulb_visible;
    bool lightbulb_hover;
    int gutter_hover_line;
    bool gutter_hover_change; /* The pointer is on the change bar of that line. */
    wsap_code_action_click_cb on_code_action_click;
    void *code_action_ud;

    /* Sticky-scroll enclosing scope header state (widget-local). */
    uint32_t sticky_lines[3];
    size_t sticky_count;
    int sticky_height_px;
    int sticky_hover_idx;

    /* LSP fold range candidates merged with brace folds. */
    struct wsap_fold_candidate *fold_candidates;
    size_t fold_candidate_count;

    /* Code minimap visibility, cached premultiplied ARGB32 bitmap, and drag state. */
    bool show_minimap;
    bool minimap_visible;
    bool minimap_hover;
    bool minimap_dragging;
    wui_tk_rect2i minimap_rect;
    uint32_t minimap_start_line;
    uint32_t minimap_lines_shown;
    uint32_t *minimap_pixels;
    size_t minimap_pixel_cap;
    int minimap_tex_w;
    int minimap_tex_h;
    uint64_t minimap_tex_gen;
    uint64_t minimap_cache_rev;
    const wsap_theme *minimap_cache_theme;
    uint32_t minimap_cache_start;
    uint32_t minimap_cache_lines;
    int minimap_cache_pitch;
    int minimap_cache_band_h;
    float minimap_cache_scale;
    uint32_t minimap_cache_tab_sz;

    /* The owner sets both fields. A change needs a repaint. */
    wsap_indent_guides indent_guides;
    enum wsap_show_whitespaces show_whitespaces;

    /* Cached leading whitespace space-dot strip bitmap (premultiplied ARGB32). */
    uint32_t *ws_dot_pixels;
    int ws_dot_tex_w;
    int ws_dot_tex_h;
    int ws_dot_max_cols;
    float ws_dot_space_w;
    uint32_t ws_dot_argb;
    uint64_t ws_dot_tex_gen;

    /* Lazily allocated per-view paint caches and reusable deferred draw batches. */
    struct wsap_editor_paint_cache *paint_cache;

    /* Optional Vim modal state and host command callback. */
    struct wsap_vim_state *vim;
    wsap_vim_cmd_cb on_vim_cmd;
    void *vim_cmd_ud;
    struct wsap_vim_wait vim_wait;

    /* Text that is highlighted for a moment. */
    struct editor_edit_range *flashes;
    size_t flash_count;
    uint64_t flash_revision; /* Document revision of the ranges. */
    uint64_t flash_end_ms;   /* Zero until the first tick starts the time. */
    uint64_t flash_gen;

    /* Interactive debugger hover tree state inside the unified hover popup. */
    bool debug_hover_active;
    bool debug_hover_expandable;
    bool debug_hover_expanded;
    int debug_hover_selected;
    int debug_hover_first;
    char debug_hover_expr[128];
    char debug_hover_value[1024];

    /* Borrowed row descriptions for a view of changes. NULL for a file. */
    const struct wsap_row_decor *decor;
    /* Borrowed view with the same rows that scrolls together with this one.
     * Neither view may wrap lines or hide rows. */
    struct wsap_editor_view *scroll_peer;

    /* A key or Vim command can close the tab that is dispatching it. */
    wui_tk_retired_storage retired;

    /* Callbacks routed into the workspace controller. */
    bool (*on_key)(void *ud, struct wsap_editor_view *ev, const wui_tk_key_event *key);
    void (*on_change)(void *ud, struct wsap_editor_view *ev);
    void (*on_context_menu)(void *ud, struct wsap_editor_view *ev, wui_tk_vec2i pos);
    void (*on_breakpoint_toggle)(void *ud, struct wsap_editor_view *ev, uint32_t line);
    /* Runs when the user clicks the change bar beside line. */
    void (*on_change_click)(void *ud, struct wsap_editor_view *ev, uint32_t line);
    void (*on_hover_request)(void *ud, struct wsap_editor_view *ev,
                             uint32_t line, uint32_t col, uint64_t off,
                             uint64_t word_start, uint64_t word_end);
    void (*on_goto_def)(void *ud, struct wsap_editor_view *ev,
                        uint32_t line, uint32_t col, uint64_t off);
    void (*on_caret_line_changed)(void *ud, struct wsap_editor_view *ev,
                                  uint32_t line);
    void (*on_open_commit_diff)(void *ud, struct wsap_editor_view *ev,
                                const char *hash);
    /* Runs when the user clicks a popup link. url is valid until the callback
     * returns or changes the popup. */
    void (*on_open_url)(void *ud, struct wsap_editor_view *ev, const char *url);
    void *cb_ud;
} wsap_editor_view;

/* Initializes caller-owned storage for an editor view. When doc is NULL, the
 * view allocates an empty document and owns it. Otherwise it borrows doc unless
 * take_ownership is true. */
bool wsap_editor_view_init(wsap_editor_view *view,
                           struct editor_document *doc,
                           bool take_ownership,
                           const wsap_theme *theme,
                           wui_tk_font_session *fonts,
                           float font_size_px);

/* Releases widget state and owned editor resources without freeing view. */
void wsap_editor_view_destroy(wsap_editor_view *view);

/* Replaces the document and discards everything derived from the old one,
 * including selections, folds, matches, and the scroll position. Keeps display
 * options, callbacks, and Vim mode. The view owns doc if take_ownership is
 * true, and borrows it otherwise. */
void wsap_editor_view_set_document(wsap_editor_view *view, struct editor_document *doc,
                                   bool take_ownership);

/* Moves the caret to a zero-based line and byte column, both clamped to the
 * document, without scrolling. */
void wsap_editor_view_set_caret(wsap_editor_view *view, uint32_t line, uint64_t column);

/* Places the top of line offset_px device pixels below the top of the text
 * area, as far as the scroll range allows. */
void wsap_editor_view_scroll_line_to(wsap_editor_view *view, uint32_t line, int offset_px);

/* Returns the distance in device pixels from the top of the text area to the
 * top of line. Negative above the viewport. */
int wsap_editor_view_line_offset(wsap_editor_view *view, uint32_t line);

/* Applies theme colors and schedules a repaint. */
void wsap_editor_view_set_theme(wsap_editor_view *view, const wsap_theme *theme);

/* Copies the family and applies the logical pixel size to the view. */
void wsap_editor_view_set_font(wsap_editor_view *view, const char *family, float size_px);

/* Updates the editor font size in logical pixels and recalculates metrics. */
void wsap_editor_view_set_font_size(wsap_editor_view *view, float font_size_px);

/* Detects the current language from the path and first line. Large-file
 * snapshots always use plain text. */
enum wsap_lang wsap_editor_view_detect_lang(const wsap_editor_view *view);

/* Updates the syntax language from lang and reparses the document. */
void wsap_editor_view_set_lang(wsap_editor_view *view, enum wsap_lang lang);

/* Invalidate attribution and any hover or click target derived from it. */
void wsap_editor_view_clear_blame(wsap_editor_view *view);

/* Call after a batch of edits. Dismisses stale hover text and calls on_change
 * once per changed revision. Returns true if the callback ran. */
bool wsap_editor_view_notify_change(wsap_editor_view *view);

/* Fills out with the view's editing rules. The indent field borrows the
 * caller's 17-byte buffer. */
void wsap_editor_view_language(const wsap_editor_view *view, struct editor_language *out, char indent[17]);

/* Starts an indented line at each cursor. See wsap_edit_newline(). Returns
 * false if the view is read-only or the edit fails. */
bool wsap_editor_view_newline(wsap_editor_view *view, enum wsap_newline where);

/* Inserts text at each cursor and adjusts block indentation. The caller
 * notifies the view of the change. Returns false if the view is read-only
 * or the edit fails. */
bool wsap_editor_view_type(wsap_editor_view *view, const char *text, size_t len);

/* Binds the current text for on-demand syntax queries. Invalidates cached
 * paint data when the document revision changes or force is true. */
void wsap_editor_view_reparse(wsap_editor_view *view, bool force);

/* Takes ownership of sorted matches from wsap_search_text(). Pass the
 * query's byte length for a literal search or zero for a regular expression. */
void wsap_editor_view_take_matches(wsap_editor_view *view, struct wsap_search_match *matches,
                                   size_t count, size_t literal_length);

/* Replaces active find-match highlight ranges with copies of matches. */
void wsap_editor_view_set_matches(wsap_editor_view *view,
                                  const struct wsap_search_match *matches,
                                  size_t count,
                                  size_t active_index);

/* Replaces semantic document highlight ranges with copies of ranges for
 * document revision revision, discarding ranges whose end does not exceed
 * their start. Passing NULL or count 0 clears the semantic ranges. No-op if
 * view is NULL. */
void wsap_editor_view_set_doc_highlights(wsap_editor_view *view,
                                         const struct wsap_doc_highlight *ranges,
                                         size_t count, uint64_t revision);

/* Clears semantic document highlight ranges and resets request tracking so a
 * late response is ignored and the next poll requests highlights again. No-op
 * if view is NULL. */
void wsap_editor_view_clear_doc_highlights(wsap_editor_view *view);

/* Returns true if offset is in a semantic document highlight or at its end. */
bool wsap_editor_view_in_doc_highlight(const wsap_editor_view *view, uint64_t offset);

/* Sets start and end to the word at the primary caret. Without a word, or for one of
 * 128 bytes or more, sets both to the caret. */
void wsap_editor_view_caret_word(const wsap_editor_view *view, uint64_t *start, uint64_t *end);

/* Highlights copies of ranges for a moment, in place of an earlier highlight.
 * An edit ends the highlight. Count 0 only removes the earlier highlight. */
void wsap_editor_view_flash(wsap_editor_view *view, const struct editor_edit_range *ranges,
                            size_t count);
/* Apply Vim's normal-mode bounds after restoring insertion positions. */
void wsap_editor_view_normalize_carets(wsap_editor_view *view);

/* The primary caret can be inside a Vim selection. */
uint64_t wsap_editor_view_caret_offset(const wsap_editor_view *view);

/* Reveal the primary caret, notify the host and repaint after an edit or motion. */
void wsap_editor_view_refresh_caret(wsap_editor_view *view);

/* Scrolls the viewport minimally so the primary caret stays visible. */
void wsap_editor_view_scroll_to_caret(wsap_editor_view *view);

/* Centers the visual row containing the primary caret. */
void wsap_editor_view_center_caret(wsap_editor_view *view);

/* Scrolls by visible rows, including wrapped subrows and skipping folded lines.
 * Positive values move down. */
void wsap_editor_view_scroll_rows(wsap_editor_view *view, int delta);

/* Scrolls right by columns, or by half views if half is true. Negative values
 * move left. Does nothing while lines wrap. */
void wsap_editor_view_scroll_columns(wsap_editor_view *view, int count, bool half);

/* Returns the primary caret's zero-based line or zero without a document. */
uint32_t wsap_editor_view_cursor_line(const wsap_editor_view *ev);

/* Returns the visible row count fitting inside the current widget bounds. */
uint32_t wsap_editor_view_page_lines(const wsap_editor_view *view);

/* Returns the last visible document line, estimating one page before layout. */
uint32_t wsap_editor_view_last_visible_line(const wsap_editor_view *view);

/* Toggles folding on line, returning true if a fold changed. */
bool wsap_editor_view_toggle_fold(wsap_editor_view *view, uint32_t line);

/* Folds all syntax regions (or only regions at depth >= min_depth). */
void wsap_editor_view_fold_at_level(wsap_editor_view *view, uint32_t min_depth);

/* Call after adding folds. Moves carets that are now hidden to the first line of
 * their section. */
void wsap_editor_view_folded(wsap_editor_view *view);

/* Clears all active fold ranges. */
void wsap_editor_view_unfold_all(wsap_editor_view *view);

/* Copies the primary cursor selection (or all cursors joined by '\n') into a
 * newly allocated UTF-8 string. Caller frees with free(). Returns NULL if empty. */
char *wsap_editor_view_copy_selection(const wsap_editor_view *view);

/* Passes the selected text to take and removes it from the document when take returns true.
 * The text is valid only during the call. Returns false and leaves the document unchanged when
 * nothing is selected, the view is read-only, or take refuses the text. */
bool wsap_editor_view_cut_selection(wsap_editor_view *view,
                                    bool (*take)(void *ud, const char *text), void *ud);

/* Shows or hides an inline popup anchored near the primary caret. Shows text as
 * written, followed by rendered markdown. Any string can be NULL. Clears any
 * hover anchor and symbol highlight, and cancels pending hover requests. No-op if
 * view is NULL. */
void wsap_editor_view_set_popup(wsap_editor_view *view,
                                const char *title,
                                const char *text,
                                const char *markdown,
                                bool visible);

/* Shows or hides a hover popup anchored at (line, col) with a soft highlight
 * covering [word_start, word_end). When visible is false or both title and markdown
 * are empty, dismisses any active hover popup without disturbing non-hover
 * popups. Cancels pending hover requests. No-op if view is NULL. */
void wsap_editor_view_set_hover_popup(wsap_editor_view *view,
                                      const char *title,
                                      const char *markdown,
                                      uint32_t line,
                                      uint32_t col,
                                      uint64_t word_start,
                                      uint64_t word_end,
                                      bool visible);

/* Cancels any pending hover request and hides the popup only when it was opened
 * by wsap_editor_view_set_hover_popup(). No-op if view is NULL. */
void wsap_editor_view_dismiss_hover(wsap_editor_view *view);

/* Displays a selectable list of completion or code-action items anchored at the
 * primary caret. Copies items internally. Passing mode WSAP_POPUP_TEXT, NULL
 * items, or count 0 dismisses any active interactive popup. No-op if ev is NULL. */
void wsap_editor_view_show_items(struct wsap_editor_view *ev,
                                 enum wsap_popup_mode mode,
                                 const struct wsap_popup_item *items,
                                 size_t count,
                                 wsap_popup_accept_cb on_accept, void *ud);

/* Takes ownership of the heap array, including on failure. Strings must
 * remain valid until release(ud) runs on dismissal or after acceptance. */
void wsap_editor_view_take_items(wsap_editor_view *ev, enum wsap_popup_mode mode,
                                 struct wsap_popup_item *items, size_t count,
                                 wsap_popup_accept_cb on_accept, void *ud,
                                 void (*release)(void *ud));

/* Shows a preview of the selected item next to the open item list. The list
 * drops load and ud when it closes or is replaced. No-op without an open list. */
void wsap_editor_view_set_item_preview(struct wsap_editor_view *ev,
                                       wsap_popup_preview_cb load, void *ud);

/* Returns true when an interactive completion or code-action popup is visible
 * with at least one matching entry. */
bool wsap_editor_view_popup_is_interactive(const struct wsap_editor_view *ev);

/* Moves the active interactive popup selection. Passing INT_MIN selects the
 * first item, INT_MAX selects the last item, and any other value moves
 * relatively clamped to [0, count - 1]. No-op when no interactive popup is open. */
void wsap_editor_view_popup_move(struct wsap_editor_view *ev, int delta);

/* Accepts the selected item of the active interactive popup, dismissing the
 * popup before invoking on_accept. Returns true if an item was accepted. */
bool wsap_editor_view_popup_accept(struct wsap_editor_view *ev,
                                   bool replace_word);

/* Dismisses any active interactive popup and releases its temporary selection
 * state. No-op if ev is NULL. */
void wsap_editor_view_popup_dismiss(struct wsap_editor_view *ev);

/* Registers or clears the callback invoked when typing warrants requesting
 * completion candidates. No-op if ev is NULL. */
void wsap_editor_view_set_completion_trigger_cb(struct wsap_editor_view *ev,
                                                wsap_popup_trigger_cb cb,
                                                void *ud);

/* Registers or clears the callback invoked when the user clicks the gutter
 * code-action lightbulb. No-op if ev is NULL. */
void wsap_editor_view_set_code_action_cb(struct wsap_editor_view *ev,
                                         wsap_code_action_click_cb cb, void *ud);

/* Controls whether the caret line shows the gutter code-action lightbulb even
 * when no diagnostic exists on that line. No-op if ev is NULL. */
void wsap_editor_view_set_has_code_actions(struct wsap_editor_view *ev,
                                           bool has_actions);

/* Sets the Git version behind the changes that the view can show between its
 * lines, and keeps open changes open. Takes the contents of file and leaves it
 * empty. NULL closes every change and leaves the change bars as they are.
 * Returns false on allocation failure. */
bool wsap_editor_view_set_change_base(struct wsap_editor_view *ev, struct wsap_diff_file *file);

/* Opens the change at a zero-based line, or closes it if it is open. Needs a
 * base, which it releases with the last open change. Returns false if the line
 * has no change. */
bool wsap_editor_view_toggle_change(struct wsap_editor_view *ev, uint32_t line);

/* Puts the Git version of the change at a zero-based line back into the text,
 * as one undo step. Keeps the line endings of the text. Needs a base. Returns
 * false if the line has no change. */
bool wsap_editor_view_restore_change(struct wsap_editor_view *ev, uint32_t line);

/* Opens every change, or closes them if all are open. Returns the number of
 * changes. Needs a base, as wsap_editor_view_toggle_change does. */
size_t wsap_editor_view_toggle_all_changes(struct wsap_editor_view *ev);

/* Replaces LSP-supplied expandable fold range candidates with copies of cands,
 * discarding entries where end_line <= start_line. Passing NULL or count 0
 * clears candidates. No-op if ev is NULL. */
void wsap_editor_view_set_fold_candidates(struct wsap_editor_view *ev,
                                          const struct wsap_fold_candidate *cands,
                                          size_t count);

/* Releases a hidden view's bitmap. The next paint restores it from the
 * cached syntax bands. The view must have finished its previous paint. */
void wsap_editor_view_drop_minimap_bitmap(wsap_editor_view *view);

/* Shows or hides the right-edge code minimap when the viewport is wide enough.
 * No-op if ev is NULL. */
void wsap_editor_view_set_show_minimap(struct wsap_editor_view *ev, bool show);

/* Returns true when the code minimap preference is enabled on ev. */
bool wsap_editor_view_show_minimap(const struct wsap_editor_view *ev);

/* Enables or disables Vim modal key handling on ev. No-op if ev is NULL. */
void wsap_editor_view_set_vim_enabled(struct wsap_editor_view *ev, bool enabled);

/* Registers or clears the host callback for Vim commands and jumps. */
void wsap_editor_view_set_vim_cmd_cb(struct wsap_editor_view *ev,
                                     wsap_vim_cmd_cb cb, void *ud);

/* Returns a borrowed status string describing the active Vim mode (or an empty
 * string when Vim mode is disabled or ev is NULL). */
const char *wsap_editor_view_vim_status(const struct wsap_editor_view *ev);

/* Inserts UTF-8 text at the active cursor(s) inside a fresh undo boundary,
 * scrolls the primary caret into view, and notifies on_change when the document
 * revision changes. No-op if ev is NULL, read-only, utf8 is NULL, or len is 0. */
void wsap_editor_view_insert_text(struct wsap_editor_view *ev,
                                  const char *utf8, size_t len);

/* Displays an interactive debugger evaluation readout inside the unified sticky
 * hover popup, anchored at the pending hover word (or the primary caret when
 * no hover anchor is set). No-op if ev is NULL. */
void wsap_editor_view_show_debug_hover(struct wsap_editor_view *ev,
                                       const char *expr, const char *value,
                                       bool expandable);

/* Moves the selected row inside an active debug hover popup by delta (clamped
 * to valid row indices). Passing INT_MIN selects the root row and INT_MAX
 * selects the last visible row. No-op when debug hover is not visible. */
void wsap_editor_view_debug_hover_move(struct wsap_editor_view *ev, int delta);

/* Expands or collapses the root node of an active expandable debug hover popup.
 * Collapsing resets selection to the root row. No-op when debug hover is not
 * visible or not expandable. */
void wsap_editor_view_debug_hover_expand(struct wsap_editor_view *ev,
                                         bool expand);

#endif /* WSAP_UI_EDITOR_VIEW_H */
