#ifndef WSAP_UI_WORKSPACE_H
#define WSAP_UI_WORKSPACE_H

#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <wui_tk/anim.h>
#include <wui_tk/css.h>
#include <wui_tk/font.h>
#include <wui_tk/host_yasl.h>
#include <wui_tk/session.h>
#include <wui_tk/view.h>
#include <wui_tk/widgets.h>

#include "editor/file.h"
#include "ide/actions.h"
#include "ide/debug/dap.h"
#include "ide/git.h"
#include "ide/icon_pack.h"
#include "ide/keymap.h"
#include "ide/lsp/lsp.h"
#include "ide/project.h"
#include "ide/problems.h"
#include "ide/search.h"
#include "ide/settings.h"
#include "ide/symbol_index.h"
#include "ide/task/tasks.h"
#include "terminal/terminal.h"
#include "ui/diff_view.h"
#include "ui/editor/view.h"
#include "ui/icons/icons.h"
#include "ui/terminal/view.h"
#include "ui/theme/theme.h"
#include "ui/viewer_widgets.h"

/* Tab content discriminant hosted inside a workspace pane. */
typedef enum wsap_item_kind {
    /* Session files reserve 0 for the former Welcome tab. */
    WSAP_ITEM_EDITOR = 1,
    WSAP_ITEM_TERMINAL,
    WSAP_ITEM_MARKDOWN,
    WSAP_ITEM_IMAGE,
    WSAP_ITEM_SVG,
    WSAP_ITEM_TABLE,
    WSAP_ITEM_NOTEBOOK,
    WSAP_ITEM_DIFF,
    WSAP_ITEM_SETTINGS,
    WSAP_ITEM_KEYMAP,
    WSAP_ITEM_GIT_GRAPH,
    WSAP_ITEM_DIAGNOSTICS,
    WSAP_ITEM_SEARCH_RESULTS,
} wsap_item_kind;

/* Fixed edge slots precede the slots reserved for floating groups. */
typedef enum wsap_dock_slot {
    WSAP_DOCK_LEFT = 0,
    WSAP_DOCK_RIGHT = 1,
    WSAP_DOCK_BOTTOM = 2,
    WSAP_DOCK_TOP = 3,
    WSAP_DOCK_COUNT = 4,
} wsap_dock_slot;

/* Panel IDs stay stable when tools move between groups. */
typedef enum wsap_dock_panel_id {
    WSAP_PANEL_FILES = 0,
    WSAP_PANEL_SEARCH,
    WSAP_PANEL_GIT,
    WSAP_PANEL_OUTLINE,
    WSAP_PANEL_ROOTS,
    WSAP_PANEL_PROBLEMS,
    WSAP_PANEL_TERMINAL,
    WSAP_PANEL_DEBUG,
    WSAP_PANEL_CONSOLE,
    WSAP_PANEL_DIAGNOSTICS,
    WSAP_PANEL_CALL_HIERARCHY,
    WSAP_PANEL_TESTS,
    WSAP_PANEL_PYTHON,
    WSAP_PANEL_COUNT,
} wsap_dock_panel_id;

#define WSAP_DOCK_PANEL_MAX WSAP_PANEL_COUNT
/* One potential floating group per tool. Dock IDs stay stable during a drag. */
#define WSAP_DOCK_CAP (WSAP_DOCK_COUNT + WSAP_PANEL_COUNT)

typedef struct wsap_floating_dock {
    int home;
    size_t home_index;
    wui_tk_vec2i size, position; /* Logical desktop units. */
    bool has_position;
    wui_tk_widget *root, *body, *anim_host;
    wui_tk_yasl_window *window;
    bool close_requested;
    bool inactive;
    bool moving, targeted;
    bool behind_modal;
    wui_tk_label *title;
} wsap_floating_dock;

/* Active fuzzy picker/modal mode. */
typedef enum wsap_modal_kind {
    WSAP_MODAL_NONE = 0,
    WSAP_MODAL_COMMAND_PALETTE,
    WSAP_MODAL_FILE_FINDER,
    WSAP_MODAL_PROJECT_SYMBOLS,
    WSAP_MODAL_OUTLINE,
    WSAP_MODAL_TAB_SWITCHER,
    WSAP_MODAL_RECENT_PROJECTS,
    WSAP_MODAL_RECENT_FILES,
    WSAP_MODAL_BRANCHES,
    WSAP_MODAL_BRANCH_FILTER,
    WSAP_MODAL_STASHES,
    WSAP_MODAL_WORKTREES,
    WSAP_MODAL_THEMES,
    WSAP_MODAL_WEB_THEMES,
    WSAP_MODAL_UI_FONT,
    WSAP_MODAL_BUFFER_FONT,
    WSAP_MODAL_TERMINAL_FONT,
    WSAP_MODAL_LANGUAGES,
    WSAP_MODAL_PYTHON_VENVS,
    WSAP_MODAL_ICON_PACKS,
    WSAP_MODAL_ENCODINGS,
    WSAP_MODAL_PROFILES,
    WSAP_MODAL_TASKS,
    WSAP_MODAL_LSP_COMMANDS,
    WSAP_MODAL_DEBUG_SESSIONS,
    WSAP_MODAL_DEBUG_THREADS,
    WSAP_MODAL_GO_TO_LINE,
    WSAP_MODAL_PROMPT,
    WSAP_MODAL_NEW_PROCESS,
    WSAP_MODAL_KEYSTROKE,
    WSAP_MODAL_DIAGNOSTICS,
    WSAP_MODAL_REFERENCES,
} wsap_modal_kind;

/* Identifies pickers whose rows contain a file path and can preview its source. */
static inline bool wsap_modal_lists_files(wsap_modal_kind kind)
{
    return kind == WSAP_MODAL_FILE_FINDER || kind == WSAP_MODAL_RECENT_FILES;
}

/* Split orientation for internal pane tree nodes. */
typedef enum wsap_split_dir {
    WSAP_SPLIT_NONE = 0,
    WSAP_SPLIT_HORIZONTAL,
    WSAP_SPLIT_VERTICAL,
} wsap_split_dir;

/* Focusable high-level IDE part for context evaluation and navigation. */
typedef enum wsap_focus_part {
    WSAP_FOCUS_EDITOR = 0,
    WSAP_FOCUS_TERMINAL,
    WSAP_FOCUS_PROJECT_PANEL,
    WSAP_FOCUS_SEARCH_PANEL,
    WSAP_FOCUS_SEARCH_RESULTS,
    WSAP_FOCUS_GIT_PANEL,
    WSAP_FOCUS_OUTLINE_PANEL,
    WSAP_FOCUS_DEBUG_PANEL,
    WSAP_FOCUS_VARIABLES,
    WSAP_FOCUS_DIAGNOSTICS,
    WSAP_FOCUS_CALL_HIERARCHY,
    WSAP_FOCUS_SETTINGS,
    WSAP_FOCUS_KEYMAP,
    WSAP_FOCUS_MODAL,
    WSAP_FOCUS_BUFFER_SEARCH,
    WSAP_FOCUS_GIT_GRAPH,
    WSAP_FOCUS_MARKDOWN,
    WSAP_FOCUS_IMAGE,
    WSAP_FOCUS_TABLE,
    WSAP_FOCUS_NOTEBOOK,
} wsap_focus_part;

/* History entry used by pane::GoBack and pane::GoForward. An entry is a
 * position in a tab, or the Git panel and its state. */
typedef struct wsap_nav_entry {
    uint64_t tab_id;
    char *path;
    uint32_t line;
    uint32_t col;
    bool git_panel;
    int git_tab; /* Same values as wsap_ide.git_tab. */
    char commit[41]; /* Selected History row. */
} wsap_nav_entry;

/* Selection and viewport in document coordinates and logical pixels. */
typedef struct wsap_editor_position {
    uint64_t caret, anchor;
    int32_t line, subrow;
    double fractional_row, scroll_x;
} wsap_editor_position;

/* Closed tab record for pane::ReopenClosedItem. */
typedef struct wsap_closed_tab {
    char *path;
    wsap_item_kind kind;
    wsap_editor_position position;
    uint64_t last_visit;
} wsap_closed_tab;

/* An LSP response belongs to the requesting server session and document revision. */
typedef struct wsap_lsp_doc_request {
    uint64_t session_id;
    int64_t id;
    uint64_t revision;
} wsap_lsp_doc_request;

/* One open tab item inside a workspace pane. */
typedef struct wsap_tab {
    uint64_t id; /* Stable within this window, including across pane moves. */
    uint64_t last_visible, last_visit;
    size_t project_row; /* Check the path before reuse after a tree refresh. */
    uint64_t preview_source_id, preview_revision;
    size_t preview_count; /* Live previews connected to this editor. */
    struct wsap_outline_state *outline;
    wsap_item_kind kind;
    char *title;
    char *path;
    char *untitled_root; /* Project folder associated with a new buffer until its first save. */
    char commit_hash[41]; /* Full object ID for a commit view. Empty for other tabs. */
    bool pinned;
    /* A close request follows its original tabs through reorders and splits.
     * Discard approval applies only to the revision shown in the dialog. */
    bool close_requested, discard_requested;
    uint64_t close_revision;
    wsap_editor_view *editor; /* In a diff tab, the borrowed editor with the caret. */
    struct wsap_diff_view *diff_view;
    struct {
        char *root; /* Working directory that path belongs to. */
        char *path; /* Repository-relative. NULL for a commit. */
        bool staged;
        uint64_t stamp;
    } diff;
    struct wsap_blame_job *blame_cache;
    struct wsap_term *term;
    wsap_terminal_view *term_view;
    wsap_md_view *md_view;
    wsap_img_view *img_view;
    wsap_table_view *table_view;
    wsap_notebook_view *nb_view;
    wsap_git_graph_view *graph_view;
    wui_tk_widget *custom_root;
    wui_tk_button *close_button;
    bool shown_dirty;
    bool disk_conflict;
    bool recovered; /* Wait for an explicit save before resuming autosave. */
    bool recovery_failed;
    uint64_t lsp_features_due_ms;
    wsap_lsp_doc_request inlay_request;
    uint32_t inlay_first_line, inlay_last_line; /* Inclusive prefetched interval. */
    wsap_lsp_doc_request fold_request;
    wsap_lsp_doc_request edit_request;
    char *diagnostic_alias; /* Resolved path when the tab follows a symlink. */
    struct wsap_pending_diagnostics *pending_diagnostics; /* One paused report per server. */
} wsap_tab;

/* Tracks changes that require revealing the active tab after layout. */
typedef struct wsap_tab_strip_state {
    int32_t width, active_end;
    bool reveal;
} wsap_tab_strip_state;

/* Leaf pane owning an ordered array of tabs and its UI containers. */
typedef struct wsap_pane {
    wsap_tab **tabs;
    size_t tab_count;
    size_t tab_cap;
    size_t active_index;
    char *buffer_search_query;
    char *buffer_replace_query;
    wsap_search_options search_opts;
    wsap_search_match search_scope;
    uint64_t search_scope_revision;
    wsap_editor_view *search_editor;
    bool buffer_search_open;
    bool buffer_replace_open;
    wui_tk_widget *root;
    wui_tk_widget *tabbar;
    wui_tk_widget *active_chip;
    wsap_tab_strip_state tab_strip;
    float tabbar_scroll_remainder;
    wui_tk_widget *search_bar;
    wui_tk_input *search_input;
    wui_tk_widget *replace_row;
    wui_tk_input *replace_input;
    wui_tk_label *search_count_lbl;
    wui_tk_button *search_replace_toggle_btn;
    wui_tk_button *search_case_btn;
    wui_tk_button *search_word_btn;
    wui_tk_button *search_regex_btn;
    wui_tk_button *search_preserve_btn;
    wui_tk_widget *content_host;
} wsap_pane;

/* Binary split tree node holding either a leaf pane or two child subtrees. */
typedef struct wsap_pane_node {
    wsap_split_dir dir;
    float ratio;
    wsap_pane *pane;
    struct wsap_pane_node *first;
    struct wsap_pane_node *second;
    struct wsap_pane_node *parent;
} wsap_pane_node;

/* One entry in a fuzzy picker modal. */
typedef struct wsap_picker_entry {
    char *label;
    char *detail;
    char *payload;
    int score;
    int index;
    /* Symbol and reference rows store one-based coordinates separately from the file path. */
    uint32_t line, col;
    uint8_t symbol_kind, symbol_lang;
    uint64_t tab_id;
    bool pinned; /* Tab switcher marker, separate from the searchable title. */
    bool recent; /* File Finder: visited in this window. */
    bool create; /* File Finder: creates the file named by the query. */
} wsap_picker_entry;

/* Pending text-prompt action callback kind. */
typedef enum wsap_prompt_kind {
    WSAP_PROMPT_NONE = 0,
    WSAP_PROMPT_SAVE_AS,
    WSAP_PROMPT_SAVE_RECORDING,
    WSAP_PROMPT_NEW_FILE,
    WSAP_PROMPT_NEW_DIR,
    WSAP_PROMPT_RENAME_FILE,
    WSAP_PROMPT_GIT_COMMIT,
    WSAP_PROMPT_GIT_AMEND,
    WSAP_PROMPT_ADD_WATCH,
    WSAP_PROMPT_EDIT_VAR,
    WSAP_PROMPT_ADD_TOOLCHAIN,
    WSAP_PROMPT_RENAME_SYMBOL,
    WSAP_PROMPT_OPEN_FOLDER,
    WSAP_PROMPT_BRANCH_CREATE,
    WSAP_PROMPT_WORKTREE_ADD,
    WSAP_PROMPT_KEYBINDING_FILTER,
    WSAP_PROMPT_OPEN_FILE,
    WSAP_PROMPT_PYTHON_VENV,
    WSAP_PROMPT_INSTALL_ICON_PACK,
} wsap_prompt_kind;

/* Integrated terminal session hosted inside the bottom dock. */
typedef struct wsap_dock_terminal {
    struct wsap_term *term;
    wsap_terminal_view *view;
    char title[64];
    uint64_t run_source_tab; /* Nonzero for a file run in this terminal. */
    bool debug_build;        /* Ran the build step of a debug configuration. */
    struct wsap_term *split_term;
    wsap_terminal_view *split_view;
    wsap_split_dir split_dir;
    uint8_t active_side; /* 0=primary, 1=split */
} wsap_dock_terminal;

/* Maximum number of independent Python consoles in one window. */
#define WSAP_CONSOLE_MAX 8u
#define WSAP_LSP_POOL_MAX 4u

/* One warm language-server slot managed by wsap_ide's concurrent LSP pool. */
typedef struct wsap_lsp_pool_slot {
    wsap_lsp_client *primary;
    char *lang;
    char *name;
    char *root;
    char *python_venv;
    bool initialized;
    bool no_inlay;
    bool no_folding;
    wsap_lsp_client *aux;
    char *aux_name;
    bool aux_initialized;
    bool aux_no_inlay;
    bool aux_no_folding;
    uint64_t last_used_seq;
} wsap_lsp_pool_slot;

/* Why a server does not run. */
struct wsap_lsp_failure {
    char *name;
    char *message;
};

enum wsap_lsp_state {
    WSAP_LSP_MISSING, /* Its program does not exist. */
    WSAP_LSP_IDLE,
    WSAP_LSP_STARTING,
    WSAP_LSP_RUNNING,
    WSAP_LSP_FAILED,
};

/* Stable callback context binding one LSP pool slot endpoint to its wsap_ide. */
typedef struct wsap_lsp_slot_cb_ctx {
    struct wsap_ide *ide;
    size_t slot_idx;
    bool is_aux;
} wsap_lsp_slot_cb_ctx;

/* Drag-and-drop overlay controller owned by wsap_ide. */
struct wsap_dnd;

/* Recursive filesystem watcher owned by wsap_ide. */
struct wsap_watcher;

/* Private panel state owned by ui/panels.c. */
struct wsap_panel_state;

/* The last configuration file version observed by a window. Invalid files
 * leave the last working configuration active until the user corrects them. */
typedef struct wsap_config_source {
    char *path;
    struct editor_file_state disk;
    bool invalid;
} wsap_config_source;

/* Central IDE state owned by one application window. */
typedef struct wsap_ide {
    struct yasl_loop *loop;
    wui_tk_yasl_host *host;
    wui_tk_yasl_window *window;
    void *app_ctx;
    wui_tk_yasl_window *(*open_window)(struct wsap_ide *, wui_tk_yasl_open_spec *);
    void (*release_window)(struct wsap_ide *, wui_tk_yasl_window *);
    bool window_inactive;
    wui_tk_font_session *fonts;
    wui_tk_css_sheet css_sheet;
    bool has_css_sheet;
    bool headless;
    bool quit_requested;
    bool fullscreen;
    bool show_fps;
    bool show_inspector;

    const wsap_theme *theme;
    wsap_theme desktop_theme;
    struct wui_tk_fs_watch *desktop_watch;
    struct wsap_theme_entry *installed_themes;
    wsap_icon_cache *icon_cache;
    wsap_icon_pack *icon_pack;
    wsap_icon_install_job *icon_install_job;
    wsap_settings settings;
    wsap_config_source settings_file;
    wsap_config_source keymap_file;
    wsap_keymap *keymap;
    wsap_project *project;
    wsap_symbol_index *sym_index;
    uint64_t sym_seq;
    size_t sym_total_matched;
    bool sym_scanning;
    bool sym_partial;
    wsap_git *git;
    struct wsap_blame_job *blame_job;
    struct wsap_history_job *history_job;
    struct wsap_history_list *history_list;
    struct wsap_call_preview *call_preview;
    struct dispatch_state *dispatch;
    wsap_lsp_client *lsp;
    char *lsp_lang;
    char *lsp_name;
    char *lsp_root;
    bool lsp_initialized;
    wsap_lsp_client *lsp_aux;
    char *lsp_aux_lang;
    char *lsp_aux_name;
    bool lsp_aux_initialized;
    bool lsp_no_inlay;
    bool lsp_no_folding;
    bool lsp_aux_no_inlay;
    bool lsp_aux_no_folding;
    wsap_lsp_pool_slot lsp_pool[WSAP_LSP_POOL_MAX];
    wsap_lsp_slot_cb_ctx lsp_pool_cb_ctx[WSAP_LSP_POOL_MAX][2];
    size_t lsp_pool_active;
    struct wsap_lsp_failure *lsp_failures; /* One for each name. */
    size_t lsp_failure_count;
    uint32_t lsp_config_revision; /* Changes with settings.lsp. */
    uint64_t lsp_use_seq;
    uint64_t lsp_features_due_ms; /* Earliest pending per-tab deadline. */
    uint64_t preview_due_ms;
    struct wsap_watcher *watcher;
    bool watch_refresh_pending;
    bool watch_refresh_git;
    /* The watcher holds more events than one poll took. */
    bool watch_more;
    uint64_t watch_refresh_due_ms;
    uint64_t watch_check_due_ms;
    wsap_tab *overwrite_target;
    char *overwrite_path;
    bool overwrite_from_save_all;
    struct editor_file_state overwrite_state;
    uint64_t overwrite_revision;
    bool session_disabled;
    bool session_save_disabled;
    bool session_dirty;
    uint64_t session_save_due_ms;
    char *python_venv_active;
    struct wsap_vim_register *vim_register; /* Shared by all editors. */
    wsap_dap_client *dap;
    wsap_dap_config *debug_suggestions;
    size_t debug_suggestion_count;
    struct wsap_pending_launch *pending_launch; /* Waits for a download or a build step, or NULL. */
    wsap_task_list tasks;
    struct wsap_checker *checker;
    struct wsap_pytest *tests;
    size_t test_selected;
    uint64_t tests_last_refresh_ms;
    uint64_t test_debug_tab, test_debug_revision;
    wui_tk_input *dock_test_input;
    bool tests_dirty, tests_reset_filter;
    struct wsap_python_console *consoles[WSAP_CONSOLE_MAX];
    size_t console_count, console_index;
    uint64_t checker_batch;
    wsap_toolchain_registry toolchains;

    /* Workspace layout and panes. */
    uint64_t next_tab_id, pane_generation;
    wsap_pane_node *pane_root;
    wsap_pane *active_pane;
    bool zoomed;
    wsap_focus_part focus_part;
    int active_dock;  /* Most recent dock for resize and close commands. */
    int focused_dock; /* Keyboard target, or -1 when a pane has focus. */
    bool top_dock_open;
    float top_dock_height;
    wui_tk_widget *dock_top, *dock_top_body;
    wsap_floating_dock floating[WSAP_PANEL_COUNT];
    wsap_dock_panel_id dock_panels[WSAP_DOCK_CAP][WSAP_DOCK_PANEL_MAX];
    size_t dock_panel_count[WSAP_DOCK_CAP];
    wsap_dock_panel_id dock_active_panel[WSAP_DOCK_CAP];
    wui_tk_scalar_anim dock_anim[WSAP_DOCK_COUNT];
    float dock_anim_progress[WSAP_DOCK_COUNT];
    bool dock_open_target[WSAP_DOCK_COUNT];
    bool dock_anim_active[WSAP_DOCK_COUNT];
    bool dock_anim_inited;
    wui_tk_widget *dock_anim_host;
    wui_tk_widget *dev_overlay_host;
    bool dev_renderer_gpu;
    float fps_samples[240];
    size_t fps_sample_count;
    size_t fps_sample_idx;
    uint64_t fps_last_frame_ns;
    uint64_t fps_reset_ns;
    uint64_t fps_total_frames;
    uint64_t fps_intervals;
    uint64_t fps_long_gaps;
    float fps_cur;
    float fps_avg_ms;
    float fps_max_ms;
    float fps_p99_ms;
    float fps_one_pct_low;
    float fps_jitter_ms;
    uint64_t fps_gpu_ns;
    uint32_t fps_scene_ops;
    uint32_t fps_damage_rects;
    int32_t fps_viewport_w;
    int32_t fps_viewport_h;
    float fps_rss_mib;
    uint64_t fps_rss_last_ns;
    bool dev_overlay_prev_visible;
    bool inspector_has_target;
    char inspector_class[96];
    char inspector_tag[64];
    wui_tk_rect2i inspector_bounds;
    uint16_t inspector_pseudo;
    uint8_t inspector_inval;
    bool inspector_focusable;
    bool inspector_hidden;
    bool inspector_disabled;
    wui_tk_vec2i inspector_ptr;

    /* Navigation and closed tab history. */
    wsap_nav_entry *nav_hist;
    size_t nav_count;
    size_t nav_capacity;
    size_t nav_pos;
    wsap_closed_tab *closed_tabs;
    size_t closed_count;
    size_t closed_capacity;
    uint64_t file_visit;

    /* Search state. */
    wsap_search_options project_search_opts;
    char *project_search_dir;
    wsap_search_history search_history;
    wsap_project_search_hit *project_hits;
    size_t project_hit_count;
    bool project_search_expand_all;
    bool project_search_show_filters;

    /* Dock selection indices. */
    size_t project_selected;
    int git_tab; /* 0=changes, 1=history */
    char git_history_selected[41];
    bool git_commit_expanded;
    size_t outline_selected;
    bool dirty_prompt_active;
    int pending_close_kind;
    wsap_tab *pending_close_tab;
    char *pending_close_root;
    bool pending_close_pinned;
    bool fmt_save_pending;
    wsap_tab *fmt_save_tab;
    uint64_t fmt_save_doc_rev;
    uint64_t fmt_save_deadline_ms;
    int64_t fmt_save_req_id;
    uint64_t fmt_save_session_id;
    bool fmt_save_from_save_all;
    bool save_all_active;
    wsap_tab *save_as_target;
    bool save_as_target_lost;
    bool save_as_from_save_all;
    uint64_t autosave_last_ms;
    struct wsap_problems problems;
    bool diag_refresh_paused;
    bool collecting_diagnostics, diagnostics_changed;
    bool workspace_checks;
    uint64_t workspace_check_due_ms;
    uint64_t dap_source_tab_id;
    bool dap_hover_pending;
    wsap_editor_view *dap_hover_ev;
    char dap_hover_expr[128];
    bool call_hier_incoming;
    size_t var_selected;
    bool call_hier_open;

    /* Bottom dock integrated terminals. dock_term and dock_term_view mirror the
     * active entry in dock_terms (or NULL when dock_term_count is 0). */
    wsap_dock_terminal *dock_terms;
    size_t dock_term_count;
    size_t dock_term_cap;
    size_t dock_term_active;
    size_t dock_term_seq;
    struct wsap_term *dock_term;
    wsap_terminal_view *dock_term_view;

    int branch_filter; /* 0=all, 1=local, 2=remote */
    int git_picker_tab; /* 0=branches, 1=stash */
    int new_process_tab; /* 0=launch, 1=attach, 2=debug, 3=task */
    bool keystroke_recording;

    /* Pending chord state and which-key hints. */
    wsap_keystroke pending_strokes[WSAP_KEYMAP_MAX_CHORD];
    size_t pending_count;
    wsap_key_hint pending_hints[32];
    size_t pending_hint_count;
    bool which_key_visible;

    /* Active modal/overlay state. */
    wsap_modal_kind modal_kind;
    wsap_prompt_kind prompt_kind;
    uint64_t large_file_edit_id;
    char modal_query[256];
    char modal_title[128];
    wsap_picker_entry *picker_items;
    size_t picker_count;
    size_t picker_selected;
    wsap_modal_kind last_picker_kind;
    char toast_text[256];
    char toast_action_name[64];
    uint64_t toast_until_ms;
    size_t blame_status_line; /* 1-based while the status message is from Git Blame. */
    /* Smooth open/close overlay animation state. */
    wui_tk_scalar_anim modal_anim;
    float modal_progress;
    bool modal_closing;
    bool modal_open_visual;
    wui_tk_scalar_anim which_key_anim;
    float which_key_progress;
    bool which_key_closing;
    bool which_key_open_visual;
    wui_tk_scalar_anim toast_anim;
    float toast_progress;
    bool toast_closing;
    bool toast_open_visual;
    int app_menu_index;
    void *native_menu; /* Retained AppKit controller when installed. */
    bool app_menu_active;
    char last_status_msg[256];
    char *last_task_cmd; /* Owned manual launch command. Configured tasks use tasks.last_index. */
    bool lsp_args_focused;
    char lsp_args_query[256];
    size_t skill_dummy;
    /* Only the most recent automatic hover can replace the active popup. */
    wsap_lsp_doc_request hover_request;
    const wsap_editor_view *hover_req_ev;
    uint32_t hover_req_line;
    uint32_t hover_req_col;
    uint64_t hover_req_ws;
    uint64_t hover_req_we;

    /* Retained widget tree handles. */
    wui_tk_widget *ui_root;
    wui_tk_widget *titlebar;
    wui_tk_widget *body;
    wui_tk_widget *dock_left;
    wui_tk_widget *dock_right;
    wui_tk_widget *dock_bottom;
    wui_tk_widget *center_area;
    wui_tk_widget *panes_host;
    wui_tk_widget *statusbar;
    wui_tk_widget *modal_backdrop;
    wui_tk_widget *modal_overlay;
    wui_tk_widget *which_key_host;
    wui_tk_widget *which_key_overlay;
    wui_tk_widget *toast_host;
    wui_tk_widget *toast_overlay;
    wui_tk_widget *dock_left_body;
    wui_tk_widget *dock_left_list;
    wui_tk_vec2i dock_scroll[WSAP_PANEL_COUNT];
    wui_tk_widget *menu_btns[8];
    wui_tk_widget *sash_left;
    wui_tk_widget *sash_right;
    wui_tk_widget *sash_bottom;
    struct wsap_dnd *dnd;
    char dnd_src_path_cache[PATH_MAX];
    char dnd_src_real_cache[PATH_MAX];
    char dnd_dst_path_cache[PATH_MAX];
    char dnd_dst_real_cache[PATH_MAX];
    struct wsap_panel_state *panel_state;
    struct wsap_modal_extra *modal_state;
    char vsix_status[384];
    wui_tk_vec2i last_os_drag_pos;
    bool has_os_drag_pos;
    uint64_t tab_ctx_id;
    wsap_terminal_view *ctx_term_view;
    wui_tk_widget *dock_right_body;
    wui_tk_widget *dock_bottom_body;
    wui_tk_label *title_label;
    bool title_compact;
    wui_tk_widget *menu_strip;
    wui_tk_widget *menu_toggle;
    wui_tk_widget *window_controls;
    wui_tk_button *maximize_btn;
    wui_tk_widget *title_drag[2];
    wui_tk_widget *title_search;
    wui_tk_widget *title_tools;
    wui_tk_widget *title_back;
    wui_tk_widget *title_forward;
    wui_tk_button *title_docks[3];
    bool controls_on_left;
    wui_tk_widget *status_left;
    wui_tk_widget *status_branch_btn;
    wui_tk_label *status_branch;
    wui_tk_label *status_errors;
    wui_tk_label *status_warnings;
    wui_tk_label *status_message;
    wui_tk_widget *status_term_btn;
    wui_tk_session *timing_session; /* Borrowed from the application through wsap_ide_destroy. */
    wui_tk_button *status_recording;
    struct wsap_recording_export *recording_export;
    bool quit_after_recording_save;
    wui_tk_widget *status_pos_btn;
    wui_tk_label *status_pos_lbl;
    wui_tk_widget *status_cursors_btn;
    wui_tk_label *status_cursors_lbl;
    wui_tk_widget *status_indent_btn;
    wui_tk_label *status_indent_lbl;
    wui_tk_widget *status_enc_btn;
    wui_tk_label *status_enc_lbl;
    wui_tk_widget *status_eol_btn;
    wui_tk_label *status_eol_lbl;
    wui_tk_widget *status_lsp_btn;
    wui_tk_label *status_lsp_lbl;
    wui_tk_widget *status_lang_btn;
    wui_tk_label *status_lang_lbl;
    wui_tk_widget *status_wrap_btn;
    wui_tk_label *status_wrap_lbl;
    wui_tk_widget *status_vim_btn;
    wui_tk_label *status_vim_lbl;
    char vim_status_cached[64];
    wui_tk_widget *status_theme_btn;
    wui_tk_label *status_right;
    bool status_has_editor;
    bool status_has_lsp;
    wui_tk_label *toast_label;
    wui_tk_input *modal_input;
    wui_tk_widget *modal_list;
    wui_tk_input *dock_search_input;
    wui_tk_input *dock_commit_input;
    wui_tk_input *dock_history_input;
    wui_tk_widget *dock_git_change; /* Selected Changes row, owned by its dock. */
    wui_tk_widget *dock_git_commit; /* Selected History row, owned by its dock. */
    wui_tk_input *dock_watch_input;
    wui_tk_input *dock_console_input, *dock_python_input;
    /* Cached chrome inputs for wsap_ide_sync_chrome() early-return. */
    bool chrome_cache_valid;
    unsigned chrome_state;
    int chrome_width;
    bool chrome_transparent;
    unsigned chrome_docks;
    bool chrome_back;
    bool chrome_forward;
    float chrome_ui_font_size;
    int chrome_overlay_h;
    int chrome_overlay_ctrl_r;
    bool chrome_rounded;
    bool chrome_controls_hidden;
    bool chrome_maximized;
    bool chrome_compact;
    /* Coalesced wakeup descriptor signaled by terminal reader threads. */
    int term_wake_rd;
    int term_wake_wr;
    int term_wake_watch;
    bool term_wake_ready;
    _Atomic int term_wake_pending;
} wsap_ide;

/* Returns the first leaf in reading order, or NULL for an empty tree. */
wsap_pane_node *wsap_pane_first_leaf(wsap_pane_node *root);

/* Advances to the next leaf in the whole tree, or NULL after the last. Do
 * not change the split tree during traversal. */
wsap_pane_node *wsap_pane_next_leaf(wsap_pane_node *node);

/* Returns the pane at the zero-based index used by tab bars and drag targets,
 * or NULL if the index is out of range. */
wsap_pane *wsap_ide_pane_at(const wsap_ide *ide, size_t index);

/* Destroys every child of parent without destroying parent. Accepts NULL. */
void wsap_ui_clear_children(wui_tk_widget *parent);

/* Lifecycle and layout management for wsap_ide. */
bool wsap_ide_init(wsap_ide *ide, bool headless);
void wsap_ide_destroy(wsap_ide *ide);
void wsap_ide_build_ui(wsap_ide *ide);
/* Collapses empty splits and updates the workspace. A pane pointer becomes
 * invalid when its last tab closes, unless it is the only pane. */
void wsap_ide_rebuild_panes(wsap_ide *ide);

/* Reveals selected tabs after a pane or tab changes size. Call after layout
 * on the main surface. Unchanged tab strips retain the user's scroll offset. */
void wsap_ide_sync_tab_bars(wsap_ide *ide);
/* Applies a desktop, installed or built-in theme to every window and open tab.
 * Falls back to One Dark when theme_name is unknown. */
void wsap_ide_apply_theme(wsap_ide *ide, const char *theme_name);
/* Rebuilds the style sheet for the current theme and font settings. */
void wsap_ide_refresh_style(wsap_ide *ide);
/* Changes the active editor language, retires stale document results, and
 * selects the server for the new language and project root. */
void wsap_ide_set_active_language(wsap_ide *ide, enum wsap_lang lang);
/* Offers to load the active snapshot as an editable buffer. Canceling or
 * switching tabs leaves the snapshot unchanged. */
void wsap_ide_offer_large_file_editing(wsap_ide *ide);

/* Applies font families and sizes to editors, previews, and terminals. */
void wsap_ide_sync_fonts(wsap_ide *ide);
/* Applies editor options and fonts across all panes and refreshes the
 * Settings controls and status bar. Preserves each view's editing mode. */
void wsap_ide_sync_settings(wsap_ide *ide);
/* Stops language servers and clears their results when disabled. When
 * enabled, starts the server for the active document if available. */
void wsap_ide_set_lsp_enabled(wsap_ide *ide, bool enabled);
/* Requests diagnostics from supporting servers across the project roots.
 * Repeats after file notifications or an explicit server refresh. */
void wsap_ide_check_workspace(wsap_ide *ide);
/* Cancels outstanding workspace checks and drops their cached reports.
 * Direct publications from language servers remain available. */
void wsap_ide_stop_workspace_checks(wsap_ide *ide);
/* Receives diagnostics from the primary or auxiliary server identified by a
 * wsap_lsp_slot_cb_ctx. Paused updates replace that server's pending report. */
void wsap_ide_lsp_diagnostics_cb(const char *uri, const wsap_lsp_diagnostic *diags,
                                 size_t count, void *ud);
/* Refreshes the Diagnostics dock and picker for the active document. */
void wsap_ide_refresh_active_diagnostics(wsap_ide *ide);
/* Applies deferred reports after resume and updates all Diagnostics and
 * Problems views, badges, and status counts without changing the active tab. */
void wsap_ide_refresh_diagnostics(wsap_ide *ide);
/* Writes settings.json and reloads clean views of the file. Returns false
 * on invalid JSON, an external change, unsaved edits, or a write error. */
bool wsap_ide_save_settings(wsap_ide *ide);

/* Writes user key bindings and reloads clean keymap.json tabs. Returns false
 * on a write error, an invalid file, or conflicting edits. */
bool wsap_ide_save_keymap(wsap_ide *ide);
/* Applies Vim mode and the optional text objects without resetting an active mode. */
void wsap_ide_sync_editor_vim(const wsap_ide *ide, wsap_editor_view *ev);
/* Refreshes workspace and active tab information in the status bar. */
void wsap_ide_update_statusbar(wsap_ide *ide);
/* Updates the position, cursor count, line ending, and Vim status after
 * an edit or cursor movement in the active editor. */
void wsap_ide_update_editor_status(wsap_ide *ide);
/* Updates the statusbar Vim mode badge when the active editor's mode changes. */
void wsap_ide_sync_vim_statusbar(wsap_ide *ide);
void wsap_ide_show_toast(wsap_ide *ide, const char *msg, const char *action_name);

/* Active item and pane helpers. */
/* Returns the active tab in pane, or NULL when it contains no tabs. */
wsap_tab *wsap_pane_active_tab(const wsap_pane *pane);
/* Returns the active tab in the selected pane, or NULL when empty. */
wsap_tab *wsap_ide_active_tab(const wsap_ide *ide);

/* Locates a live tab after reordering or a move. Both outputs are optional. */
wsap_tab *wsap_ide_tab_by_id(const wsap_ide *ide, uint64_t id,
                             wsap_pane **out_pane, size_t *out_idx);

/* Matches an editor document by name or by its current file identity. */
bool wsap_tab_edits_file(const wsap_tab *tab, const char *path);
/* Prefers an unsaved buffer, then the active tab. Sets the optional conflict
 * flag if multiple modified documents refer to the same file. */
wsap_tab *wsap_ide_find_editor_tab(const wsap_ide *ide, const char *path, bool *conflict);
/* Returns WSAP_ICON_NONE for tabs whose icon comes from the file pack. */
wsap_icon_id wsap_special_tab_icon(const wsap_theme *theme, wsap_item_kind kind, wui_tk_color *tint);
wsap_editor_view *wsap_ide_active_editor(const wsap_ide *ide);
/* A file in a batch edit. A zero tab ID requires a closed file. The callback
 * borrows tab after the editor resolves every path. */
struct wsap_edit_buffer {
    const char *path;
    uint64_t tab_id;
    wsap_tab *tab;
};

/* Calls commit once with writable buffers for every path. Attach new tabs in
 * the background only on success. The callback must leave existing buffers
 * unchanged on failure and must not change the pane tree. */
bool wsap_ide_edit_buffers(wsap_ide *ide, struct wsap_edit_buffer *files, size_t count,
                            bool (*commit)(void *data), void *data);

/* Borrows the open buffer selected by wsap_ide_find_editor_tab. */
const struct editor_document *wsap_ide_find_open_document(const wsap_ide *ide, const char *path);
struct wsap_term *wsap_ide_active_term(const wsap_ide *ide);
wsap_terminal_view *wsap_ide_active_term_view(const wsap_ide *ide);
/* Moves keyboard focus into the active tab, or the pane host when empty. */
void wsap_ide_focus_active_content(wsap_ide *ide);
/* Updates the active pane and shortcut context for widget without rebuilding
 * views or moving keyboard focus. Returns false outside pane content and search. */
bool wsap_ide_record_pane_focus(wsap_ide *ide, wui_tk_widget *widget);

/* Updates shortcut routing when a dock control gains focus. Returns false outside docks. */
bool wsap_ide_record_dock_focus(wsap_ide *ide, wui_tk_widget *widget);

/* Opens a path relative to the process working directory or an absolute
 * path. Line and byte column are one-based. Zero preserves the location. */
wsap_tab *wsap_ide_open_file(wsap_ide *ide, const char *path, uint32_t line, uint32_t col);

/* Visits an open buffer or disk file and selects the recorded byte range
 * when the match is current. A stale match opens at its original location. */
void wsap_ide_open_search_hit(wsap_ide *ide, const wsap_project_search_hit *hit);
/* Opens a path in a new adjacent pane, optionally at a UTF-16 location.
 * Leaves the split tree unchanged if the file cannot be opened. */
wsap_tab *wsap_ide_open_file_beside(wsap_ide *ide, const char *path, const wsap_lsp_position *pos);
/* Converts a UTF-16 LSP position to a byte offset. Out-of-range positions
 * clamp to the line or file end and split surrogate pairs to the code point start. */
uint64_t wsap_lsp_byte_offset(const struct editor_text *text, wsap_lsp_position pos);
/* Opens a path at a zero-based LSP line and UTF-16 column. */
void wsap_ide_open_lsp_location(wsap_ide *ide, const char *path, wsap_lsp_position pos);
/* Adds a new untitled buffer to the active pane. */
wsap_tab *wsap_ide_open_new_file(wsap_ide *ide);
/* Opens a terminal tab and returns NULL if creation fails. */
wsap_tab *wsap_ide_open_terminal_tab(wsap_ide *ide, const char *cmd, const char *title);

/* Spawns and focuses a new shell in the Terminal panel, wherever it's docked.
 * Returns NULL if ide is NULL, allocation fails, or PTY creation fails. */
wsap_terminal_view *wsap_ide_new_dock_terminal(wsap_ide *ide);

/* Shows a new dock terminal running a program with literal arguments and
 * optional environment overrides. Returns the borrowed terminal or NULL. */
struct wsap_term *wsap_ide_start_program(wsap_ide *ide, const char *cwd, const char *title,
                                         const char *const *args, const char *const *env);

/* Starts a shell for an empty Terminal panel without changing keyboard focus
 * or rebuilding its widgets. Skips automatic startup in headless mode. */
void wsap_ide_ensure_dock_terminal(wsap_ide *ide);

/* Terminates and removes the dock terminal at index, keeping dock_term and
 * dock_term_view synchronized with the remaining active session. Closes a
 * fixed dock and restores pane focus when the last session exits. No-op when
 * ide is NULL or index is out of range. */
void wsap_ide_close_dock_terminal(wsap_ide *ide, size_t index);

/* Activates the dock terminal at index and focuses its selected split.
 * No-op when ide is NULL or index is out of range. */
void wsap_ide_select_dock_terminal(wsap_ide *ide, size_t index);

/* A dock session can hold two independent shells, side by side or stacked. */
wsap_terminal_view *wsap_ide_split_dock_terminal(wsap_ide *ide, size_t index);
wsap_terminal_view *wsap_ide_split_dock_terminal_at(wsap_ide *ide, size_t index,
                                                    wsap_split_dir dir, bool before);
void wsap_ide_close_focused_terminal(wsap_ide *ide);
void wsap_ide_move_dock_terminal(wsap_ide *ide, size_t src, size_t insert);

/* Closes the secondary split terminal on index, keeping the
 * primary session alive and focused. No-op when index has no split. */
void wsap_ide_close_dock_terminal_split(wsap_ide *ide, size_t index);

/* Focuses side (0=primary, 1=split) of the dock terminal at index and updates
 * active visual styling on both views. */
void wsap_ide_focus_dock_terminal_side(wsap_ide *ide, size_t index, uint8_t side);

/* Toggles the Terminal panel in its current dock. */
void wsap_ide_toggle_bottom_terminal(wsap_ide *ide);
/* Opens a viewer or a built-in workspace page in the active pane. */
wsap_tab *wsap_ide_open_special_tab(wsap_ide *ide, wsap_item_kind kind, const char *title, const char *path);
/* Opens or focuses a Markdown, SVG, or table preview of the active buffer.
 * When beside is true, the preview occupies a separate pane. */
void wsap_ide_open_preview(wsap_ide *ide, wsap_item_kind kind, bool beside);
/* Closes an unpinned preview and returns to its source tab if still open. */
void wsap_ide_close_preview(wsap_ide *ide);
/* Returns the document's borrowed path within root, or NULL if it has none. */
const char *wsap_editor_git_path(const wsap_editor_view *ev, const char *root);
/* Opens or focuses the diff of a repository-relative path. The tab follows later
 * changes to the file and the index. */
wsap_tab *wsap_ide_open_git_diff(wsap_ide *ide, const char *rel_path, bool staged);
/* Open or focus the details and patch for a commit in the current repository. */
wsap_tab *wsap_ide_open_commit(wsap_ide *ide, const char *hash);
/* Returns the active diff tab if it shows changes of the open repository that
 * can be staged. NULL for a commit, a saved patch, and any other tab. */
wsap_tab *wsap_ide_active_diff(const wsap_ide *ide);
/* Runs a command on the current change of a tab from wsap_ide_active_diff(), or
 * on its whole file. Discarding asks for confirmation. */
void wsap_ide_run_diff_command(wsap_ide *ide, wsap_tab *tab, enum wsap_diff_command command,
                               bool whole_file);
/* Show the current repository's graph, refreshing an existing graph in this pane. */
void wsap_ide_open_git_graph(wsap_ide *ide);
/* Writes Settings, the Keymap, or an editor document. Queues formatting through
 * an existing LSP client when format_first and format_on_save are enabled.
 * Prompts for a path for untitled tabs. Returns true for a successful write
 * or a queued formatting request. */
bool wsap_ide_save_tab(wsap_ide *ide, wsap_tab *tab, bool format_first);
/* Saves every dirty editable tab, prompting for each untitled tab, formatting
 * named tabs with an existing LSP client when format_on_save is enabled, and
 * skipping clean tabs. Returns false when any save fails, an untitled prompt is
 * waiting for confirmation, or the sequence was cancelled. */
bool wsap_ide_save_all(wsap_ide *ide);
/* Completes the pending Save As prompt for its captured target tab, or for the
 * active tab when no target was captured. A new buffer resolves relative paths
 * in its project folder when available. Returns false for an invalid target,
 * a failed write, or an existing destination awaiting overwrite approval. */
bool wsap_ide_confirm_save_as(wsap_ide *ide, const char *path);
/* Cancels the pending Save As prompt target and stops any active Save All
 * sequence without saving further tabs. */
void wsap_ide_cancel_save_as(wsap_ide *ide);
/* Closes the specified tab. Force skips both pins and unsaved changes. */
void wsap_ide_close_tab(wsap_ide *ide, wsap_pane *pane, size_t index, bool force);
/* Closes the tabs selected by a pane or workspace action. Including pinned
 * tabs never suppresses the unsaved changes dialog. */
void wsap_ide_close_items(wsap_ide *ide, wsap_pane *pane, wsap_action_id action, bool include_pinned);
/* Closes all unpinned tabs except the active one in pane. */
void wsap_ide_close_other_tabs(wsap_ide *ide, wsap_pane *pane);
/* Closes unpinned tabs to the right or left of the active tab in pane. */
void wsap_ide_close_side_tabs(wsap_ide *ide, wsap_pane *pane, bool right_side);
/* Closes unpinned tabs without unsaved changes in pane. */
void wsap_ide_close_clean_tabs(wsap_ide *ide, wsap_pane *pane);
/* Closes all unpinned tabs in pane after resolving unsaved changes. */
void wsap_ide_close_all_tabs(wsap_ide *ide, wsap_pane *pane);
/* Reopens the latest closed item for the focused editor or terminal. */
void wsap_ide_reopen_closed_tab(wsap_ide *ide);

/* A file from this window's history. The tab is NULL for a closed file.
 * Both pointers are borrowed until the next change to the tab list or paths. */
typedef struct wsap_recent_file {
    const char *path;
    const wsap_tab *tab;
    uint64_t last_visit;
} wsap_recent_file;

/* Fills up to capacity unique paths in most-recently-used order. A live tab
 * takes precedence over an older closed copy. Returns the number written. */
size_t wsap_ide_recent_files(const wsap_ide *ide, wsap_recent_file *out, size_t capacity);
/* Borrows the most recently visited tab with exactly this path. Does no file I/O.
 * When a match exists, writes its pane and index to the optional outputs. */
const wsap_tab *wsap_ide_last_file_tab(const wsap_ide *ide, const char *path,
                                       wsap_pane **pane, size_t *index);
/* Focuses a live file in its pane or restores a closed file's selection and
 * viewport. Returns false for missing files without creating an empty tab. */
bool wsap_ide_open_recent_file(wsap_ide *ide, const char *path);
/* Toggles the pin on an open tab and schedules a session save. */
void wsap_ide_toggle_tab_pin(wsap_ide *ide, wsap_tab *tab);
/* Activates a tab without recording a navigation stop. */
void wsap_ide_activate_tab(wsap_ide *ide, wsap_pane *pane, size_t index);
/* Visits a tab selected by the user and records the cursor positions for Back and Forward. */
void wsap_ide_visit_tab(wsap_ide *ide, wsap_pane *pane, size_t index);
/* Swaps the active tab with an in-bounds neighbor in the same pane. */
void wsap_ide_swap_tab(wsap_ide *ide, wsap_pane *pane, int delta);
/* Moves an existing tab to the next or previous split in layout order,
 * wrapping at either end. A single pane or invalid index leaves it in place. */
bool wsap_ide_move_tab_to_split(wsap_ide *ide, wsap_pane *source, size_t index, bool previous);
/* Splits the active pane and returns its new tab, or NULL on failure. */
wsap_tab *wsap_ide_split_pane(wsap_ide *ide, wsap_split_dir dir, bool insert_before);
void wsap_ide_activate_pane_dir(wsap_ide *ide, int dx, int dy);
void wsap_ide_swap_pane_dir(wsap_ide *ide, int dx, int dy);
/* Jumps to a one-based line and byte column, recording both stops in navigation history. */
bool wsap_ide_jump_to(wsap_ide *ide, uint32_t line, uint32_t col);

/* Records a named file position for Back and Forward. */
void wsap_ide_nav_push(wsap_ide *ide, const char *path, uint32_t line, uint32_t col);
/* Moves through the history without adding stops, skipping unavailable files. */
void wsap_ide_nav_step(wsap_ide *ide, int delta);

/* Context builder for keymap matching. */
void wsap_ide_fill_context(const wsap_ide *ide, const char *const **out_flags,
                           size_t *out_flag_count, wsap_ctx_kv *kv_buf,
                           size_t kv_cap, size_t *out_kv_count,
                           wsap_context_env *env);

/* Converts a toolkit key event to the stroke used by the keymap and recorder.
 * Returns false for NULL arguments or a key that has no stroke. */
bool wsap_ide_key_to_stroke(const wui_tk_key_event *ev, wsap_keystroke *out);

/* Discards the current chord and dismisses its shortcut suggestions. Accepts NULL. */
void wsap_ide_cancel_chord(wsap_ide *ide);

/* Keyboard routing into keymap engine and chord state machine. */
bool wsap_ide_handle_key(wsap_ide *ide, const wui_tk_key_event *ev);

/* Refreshes diff hunks and blame on the active editor. */
void wsap_ide_refresh_git_for_active(wsap_ide *ide);

/* Refreshes visible editors and open commit graphs after Git changes. Set
 * repository_changed to clear cached annotations on hidden tabs as well. */
void wsap_ide_refresh_git_views(wsap_ide *ide, bool repository_changed);

/* Shows the removed lines of the change at a zero-based line of ev above its
 * new lines, or hides them again. Shows a message if there is no change. */
void wsap_ide_toggle_inline_change(wsap_ide *ide, wsap_editor_view *ev, uint32_t line);

/* Does the same for every change of ev. Hides them only if all are open. */
void wsap_ide_toggle_all_inline_changes(wsap_ide *ide, wsap_editor_view *ev);

/* Opens or closes the inline Find and Replace bar for pane (active pane when NULL). */
void wsap_ide_pane_set_search_open(struct wsap_ide *ide, struct wsap_pane *pane,
                                   bool open, bool show_replace,
                                   bool focus_replace);

/* Copies the active pane's query, updates the Find field, and refreshes visible matches.
 * Returns false if the pane or query is missing or the copy fails. */
bool wsap_ide_set_buffer_query(wsap_ide *ide, const char *query);

/* Re-runs buffer search for pane's active editor and updates highlights and match counter. */
void wsap_ide_pane_update_search(struct wsap_ide *ide, struct wsap_pane *pane);

/* Steps the active match in pane's Find bar by delta (+1 next, -1 previous). */
void wsap_ide_pane_search_step(struct wsap_ide *ide, struct wsap_pane *pane,
                               int delta);

/* Returns true when any open tab across all panes contains unsaved modifications. */
bool wsap_ide_has_dirty_tabs(const struct wsap_ide *ide);

/* Requests application exit, prompting for a pending recording and unsaved tabs. */
void wsap_ide_request_quit(struct wsap_ide *ide);

/* Spawns or fetches the LSP client matching the active editor's language. */
void wsap_ide_ensure_lsp_for_active(wsap_ide *ide);

/* Restarts the servers of the active file, or all of them if no file is
 * active. Returns the number of servers that started. */
size_t wsap_ide_restart_lsp(wsap_ide *ide);

/* Restarts a server by its command, for every folder it runs in. Starts it
 * for the open files if it does not run. */
void wsap_ide_restart_lsp_server(wsap_ide *ide, const char *name);

/* Takes the contents of config, saves it, and restarts the servers of its
 * languages. Returns false if the settings file could not be saved. */
bool wsap_ide_set_lsp_config(wsap_ide *ide, struct wsap_lsp_config *config);

/* Returns the state of a server by its command, and writes details, such as
 * its version and folders, or the reason of a failure. */
enum wsap_lsp_state wsap_ide_lsp_state(const wsap_ide *ide, const char *name, char *detail, size_t size);
const char *wsap_lsp_state_label(enum wsap_lsp_state state);

/* Returns the borrowed root containing the current file. When no file is
 * active, falls back to the first root. A standalone file has no root. */
const char *wsap_ide_python_root(const wsap_ide *ide);

/* Selects the current project's Python environment (NULL for auto-detect),
 * persists it in settings.json, and restarts Python LSP servers if active. */
void wsap_ide_set_python_venv(wsap_ide *ide, const char *venv_path);

/* Returns the currently active Python virtualenv path (or NULL for system). */
const char *wsap_ide_active_python_venv(const wsap_ide *ide);

/* Loads and activates the icon pack at theme_json_path (NULL for built-in),
 * persists it in settings.json, and refreshes open tabs and panels. */
void wsap_ide_set_icon_pack(wsap_ide *ide, const char *theme_json_path);

/* Starts an async install of an icon pack from Open VSX, GitHub, URL,
 * or local path/archive. Results are applied automatically on poll. */
void wsap_ide_install_icon_pack(wsap_ide *ide, const char *spec);

/* Reloads the debug configurations of trusted roots. Closes a picker that lists the
 * previous ones. If a file is invalid, shows the reason and returns false. */
bool wsap_ide_reload_debug_configs(wsap_ide *ide);

/* Reloads tasks and debug configurations from trusted roots and appends user
 * tasks once. Revalidates reruns and picker targets after a trust or root change. */
void wsap_ide_reload_project_configs(wsap_ide *ide);

/* Runs a task from the current list and records a successful launch for reruns.
 * Returns false for an invalid index or a command that could not start. */
bool wsap_ide_run_task(wsap_ide *ide, size_t index);

/* Opens or closes project folders, refreshing Git, tasks, DAP, and symbol roots. */
void wsap_ide_open_folder(wsap_ide *ide, const char *path);
/* Removes path from the session's recent projects and refreshes the Welcome
 * and Roots views. The caller can pass a path borrowed from recent_projects. */
void wsap_ide_forget_project(wsap_ide *ide, const char *path);
bool wsap_ide_reveal_path_in_tree(wsap_ide *ide, const char *path, bool ensure_panel_visible);
void wsap_ide_close_folder(wsap_ide *ide, size_t root_index);
void wsap_ide_close_all_folders(wsap_ide *ide);
void wsap_ide_request_open_dialog(wsap_ide *ide, bool folder);
/* Updates the window title and the file name in the search button. */
void wsap_ide_update_title(wsap_ide *ide);
/* Builds the title bar in ui_root before the body is appended. */
void wsap_ide_build_titlebar(wsap_ide *ide);
/* Applies the negotiated YASL window state before layout. Pass the logical
 * window width and whether the compositor supports transparent corners. */
void wsap_ide_sync_chrome(wsap_ide *ide, unsigned state, int width, bool transparent);
/* Updates responsive status bar item visibility for the given logical window width. */
void wsap_ide_sync_statusbar_width(wsap_ide *ide, int width);

/* Returns the static tab title for panel_id, or "Panel" for unrecognized IDs. */
const char *wsap_dock_panel_title(wsap_dock_panel_id panel_id);

/* Restores a floating window, reusing an existing one. Closes empty slots and
 * returns tools to their home on failure. Returns true for a usable window. */
bool wsap_ide_restore_float(wsap_ide *ide, int slot);
void wsap_ide_close_float(wsap_ide *ide, wui_tk_yasl_window *window);
void wsap_ide_service_floats(wsap_ide *ide);
/* Hides fixed docks while zoomed and restores their open states on exit.
 * Returns focus to the active pane if zoom hides the focused dock. */
void wsap_ide_set_zoom(wsap_ide *ide, bool zoomed);
/* Opens or closes a fixed dock. Opening exits zoom and returns detached
 * tools to an empty edge when available. Ignores invalid slots. */
void wsap_ide_set_dock_open(wsap_ide *ide, int dock, bool open);
/* Toggles a fixed dock based on its visibility, including while zoomed. */
void wsap_ide_toggle_dock(wsap_ide *ide, int dock);
/* Returns tools to their initial edges and restores default sizes and visibility. */
void wsap_ide_reset_dock_layout(wsap_ide *ide);
bool wsap_ide_toggle_float(wsap_ide *ide, wsap_dock_panel_id panel, bool whole_group);

/* Returns the dock slot (fixed edge or floating group)
 * currently hosting panel_id, or -1 if ide is NULL or panel_id is absent. */
int wsap_ide_dock_of_panel(const wsap_ide *ide, wsap_dock_panel_id panel_id);

/* Activates panel_id inside its current dock, opens it if hidden, and rebuilds
 * the dock UI. Keeps focus inside a dock that already has it. */
void wsap_ide_activate_dock_panel(wsap_ide *ide, wsap_dock_panel_id panel_id);

/* Opens a panel in its current dock and focuses its content after attachment. */
void wsap_ide_focus_dock_panel(wsap_ide *ide, wsap_dock_panel_id panel_id);

/* Restores keyboard focus without rebuilding an already mounted panel. */
void wsap_ide_refocus_dock(wsap_ide *ide, int dock);

/* Hides a fixed dock or returns a floating group to its home edge.
 * Closing a focused fixed dock returns keyboard focus to the active pane. */
void wsap_ide_close_dock(wsap_ide *ide, int dock);

/* Moves or reorders panel_id into dst_dock at insert_idx. Opens the destination,
 * selects the moved panel, and closes the source dock when empty. */
void wsap_ide_move_dock_panel(wsap_ide *ide, wsap_dock_panel_id panel_id,
                              int dst_dock, size_t insert_idx);

/* Ends any dock resize gesture and applies the preferred sizes in logical pixels. */
void wsap_ide_sync_dock_sizes(wsap_ide *ide);

/* Applies validated dock settings without moving tools between groups. Pass
 * select_left_panel when the user edited left_dock_panel. Otherwise the
 * session's active panel takes precedence. Preserves zoom and pane focus. */
void wsap_ide_sync_dock_settings(wsap_ide *ide, bool select_left_panel);

/* Adjusts a fixed dock by delta logical pixels from its fitted size or its
 * preferred size when hidden. Adjusts both dimensions of a floating group.
 * A reset restores the default size. Ignores invalid slots. */
void wsap_ide_resize_dock(wsap_ide *ide, int slot, int delta, bool reset);

/* Adjusts all visible docks by delta logical pixels from their initial
 * fitted sizes. A reset restores each dock's default size. */
void wsap_ide_resize_open_docks(wsap_ide *ide, int delta, bool reset);

/* Synchronizes and advances the edge dock transitions
 * at now_ms. Returns now_ms while animating (requesting the next display
 * refresh), or 0 when all docks are settled. */
uint64_t wsap_ide_tick_dock_anims(wsap_ide *ide, uint64_t now_ms);

/* Registers a coalesced wakeup fd on loop for integrated terminal reader
 * threads and attaches existing terminals to it. Returns false if ide or loop
 * is NULL or creating the wakeup descriptor/watch fails. */
bool wsap_ide_attach_term_wake(wsap_ide *ide, struct yasl_loop *loop);

/* Polls integrated terminal events without forcing immediate snapshot rebuilds.
 * Returns true if any visible terminal view needs a redraw. */
bool wsap_ide_poll_terminals(wsap_ide *ide);

/* Returns zero when the docks and active tabs contain no terminal views.
 * Otherwise, returns a nonzero signature of their identities, bounds, visibility,
 * and grid slots so a scene build can detect deferred layout changes. */
uint64_t wsap_ide_term_layout_sig(const wsap_ide *ide);

/* Polls nonblocking terminal, checker, LSP and DAP streams. Returns true if UI changed. */
bool wsap_ide_poll_io(wsap_ide *ide);

/* Interval of wsap_ide_poll_io() calls while work is pending that signals no
 * descriptor. */
#define WSAP_IDE_POLL_MS 20u

/* Largest number of descriptors that wsap_ide_poll_fds() reports. */
#define WSAP_IDE_POLL_FD_MAX (4u * WSAP_LSP_POOL_MAX + 5u + WSAP_DAP_CHILD_FD_MAX + WSAP_CONSOLE_MAX)

/* Writes the descriptors whose input wsap_ide_poll_io() reads to fds and returns
 * their number. The set can change with each event and each poll. */
size_t wsap_ide_poll_fds(const wsap_ide *ide, int fds[WSAP_IDE_POLL_FD_MAX]);

/* Returns the time in milliseconds from now_ms until the next wsap_ide_poll_io()
 * call when no event and no descriptor of wsap_ide_poll_fds() asks for one
 * earlier: WSAP_IDE_POLL_MS while work is pending, and up to one second. */
uint32_t wsap_ide_poll_delay_ms(const wsap_ide *ide, uint64_t now_ms);

/* Records an accepted main frame at its monotonic submission time for the
 * visible overlay. Pass zero for unavailable GPU execution time. */
void wsap_ide_record_frame_time(wsap_ide *ide, uint64_t now_ns, bool gpu, uint64_t gpu_ns);

/* Clears accumulated frame counters, latency probes, and pacing ring buffer. */
void wsap_ide_reset_frame_stats(struct wsap_ide *ide);

/* Synchronizes ide->show_fps and overlay invalidation after fps_overlay_flags
 * or show_fps_overlay changes. */
void wsap_ide_apply_fps_overlay_settings(struct wsap_ide *ide);

/* Reports whether WSAP_NO_SESSION disables layout and recovery persistence. */
bool wsap_ide_session_env_disabled(void);

/* Returns true when a session.json file already exists on disk. */
bool wsap_ide_has_saved_session(void);

/* Schedules a debounced write of session.json on structural layout changes. */
void wsap_ide_mark_session_dirty(wsap_ide *ide);

/* Atomically writes open roots, panes, tabs, dock state, and cursor/scroll state
 * to session.json. Returns false when disabled or when persistence fails. */
bool wsap_ide_save_session(wsap_ide *ide);

/* Restores workspace layout and abandoned drafts, including when session.json
 * is missing. Refuses to replace unsaved edits. Returns true if a tab was restored. */
bool wsap_ide_restore_session(wsap_ide *ide);

#endif /* WSAP_UI_WORKSPACE_H */
