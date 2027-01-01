#ifndef WSAP_UI_PANELS_H
#define WSAP_UI_PANELS_H

#include "ui/workspace.h"

/* Reveals the active tab when selection or geometry changes. Call after layout.
 * Manual scrolling is preserved while the tab and strip geometry stay unchanged. */
void wsap_panels_sync_tab_strip(wsap_tab_strip_state *state, wui_tk_widget *active);

/* Returns the mounted terminal tab strip or NULL if the panel shows no tabs. */
wui_tk_widget *wsap_panels_terminal_strip(const wsap_ide *ide);

/* Updates the selected tabs of the edge and floating docks after layout. */
void wsap_panels_sync_dock_tab_bars(wsap_ide *ide);

/* Rebuilds the left dock with its current tools and active panel. */
void wsap_panels_rebuild_left(wsap_ide *ide);

/* Rebuilds the right dock with its current tools and active panel. */
void wsap_panels_rebuild_right(wsap_ide *ide);

/* Rebuilds the bottom dock with its current tools and active panel. */
void wsap_panels_rebuild_bottom(wsap_ide *ide);

/* Rebuilds the panel only when its dock displays it. */
void wsap_panels_rebuild_for(wsap_ide *ide, wsap_dock_panel_id panel_id);

/* Cancels an obsolete search and drops results after a query or project change. */
void wsap_panels_invalidate_search(wsap_ide *ide);

/* Focuses project search and selects its query. Copies directory when
 * supplied, or clears a previous directory restriction when passed NULL. */
void wsap_panels_open_search(wsap_ide *ide, const char *directory);

/* Searches for whole-word TODO and FIXME text in the current project scope.
 * Uses the project search worker and reports when PCRE2 is unavailable. */
void wsap_panels_find_markers(wsap_ide *ide);

/* Searches the selected directory or every project root with the current options. */
void wsap_panels_run_project_search(wsap_ide *ide);

/* Opens the current filtered results in a tab. If the query has not run,
 * requests the tab when the worker finishes while Search still has focus. */
void wsap_panels_open_search_results(wsap_ide *ide);

/* Returns a new column containing a summary and focusable results list.
 * The caller owns the tree. Returns NULL when there are no visible matches. */
wui_tk_widget *wsap_panels_build_search_results(wsap_ide *ide);

/* Collapses or expands every group, including groups hidden by filters. */
void wsap_panels_toggle_search_results(wsap_ide *ide);

/* Reports whether the project replacement field owns keyboard focus. */
bool wsap_panels_project_replace_focused(const wsap_ide *ide);

/* Switches focus between the project query and its replacement field. */
void wsap_panels_toggle_project_replace(wsap_ide *ide);

/* Updates the replacement option and invalidates pending confirmation without
 * discarding current search results or starting another search. */
void wsap_panels_sync_project_replace(wsap_ide *ide);

/* Requests confirmation to replace matches in the filtered project results. */
void wsap_panels_replace_project_matches(wsap_ide *ide);
/* Resets the saved and visible Files scroll offsets. */
void wsap_panels_reset_project_scroll(wsap_ide *ide);
/* Returns the borrowed Files list, or NULL when no tree is mounted. */
wui_tk_widget *wsap_panels_project_tree(wsap_ide *ide);
/* Returns a rendered file row's project index, or SIZE_MAX for NULL. */
size_t wsap_panels_project_row_index(const wui_tk_widget *row);
/* Moves the Files highlight to the project entry at index. */
void wsap_panels_select_project_row(wsap_ide *ide, size_t index);
/* Scrolls the Files list to the selected entry, deferring until layout if needed. */
void wsap_panels_reveal_project_selection(wsap_ide *ide);
/* Rebuilds the contents of a dock and restores its panel's scroll position. */
void wsap_panels_rebuild_slot(wsap_ide *ide, int dock);

/* Returns the focused retained input under body while moving a dock panel. */
wui_tk_widget *wsap_panels_focused_input(wsap_ide *ide, wui_tk_widget *body);

/* Rebuilds all edge and floating groups. */
void wsap_panels_rebuild_all(wsap_ide *ide);

/* Clears the variable navigation stack when the active frame changes. */
void wsap_panels_debug_reset_frame(wsap_ide *ide);

/* Opens the selected variable's children, preserving the parent reference. */
void wsap_panels_debug_expand_selected(wsap_ide *ide);

/* Goes up one variable level or toggles the Variables section at the root. */
void wsap_panels_debug_collapse_selected(wsap_ide *ide);

/* Allocates and attaches the private panel state for ide, including per-dock
 * animation and scroll state. Returns true without changing existing state
 * when ide->panel_state is non-NULL, and false when ide is NULL or allocation
 * fails, leaving ide->panel_state NULL. Call after clearing the wsap_ide
 * storage and before any other panel function. */
bool wsap_panels_init(wsap_ide *ide);

/* Releases panel-owned async jobs, overlay tickers, and the private panel state
 * attached to ide, and clears ide->panel_state. Does nothing when ide or its
 * panel state is NULL. Call from wsap_ide_destroy() before the wsap_ide storage
 * is freed or reused. */
void wsap_panels_cleanup(wsap_ide *ide);

/* Refreshes Git controls after a repository switch. When moved is true,
 * the current worktree moved to a new path and retains its draft. */
void wsap_panels_git_repository_changed(wsap_ide *ide, bool moved);

/* Clears the commit draft for the current repository. */
void wsap_panels_git_clear_draft(wsap_ide *ide);

/* Commits or amends using message, or the retained draft when message is NULL.
 * Returns false when the commit fails or the editor prompts for a message. */
bool wsap_panels_git_commit(wsap_ide *ide, bool amend, const char *message);

/* Stages one hunk of path, or unstages it if staged is true. Discards it after
 * confirmation if discard is true. Does nothing but refresh when the patch no
 * longer has patch_hash. WSAP_DIFF_NONE selects the whole file. */
void wsap_panels_git_change(wsap_ide *ide, const char *path, bool staged, bool untracked,
                            uint32_t hunk, uint64_t patch_hash, bool discard);

/* Confirms restoration of a tracked file or moving an untracked file to
 * Trash. Advances the selection only after a successful operation. */
void wsap_panels_git_restore(wsap_ide *ide, const char *path, bool advance);

/* Starts a remote Git operation. The panel and command dispatcher share one
 * job. A mounted UI collects the result on a later frame. Without a surface
 * this call waits for completion. */
void wsap_panels_git_sync(wsap_ide *ide, wsap_git_async_op op);

/* Refreshes the Git panel after an action. Navigation actions move the selection
 * in visible section order. WSAP_ACT_NONE preserves the current selection. */
void wsap_panels_git_refresh(wsap_ide *ide, wsap_action_id action);

/* Copies the selected repository-relative path into out and optionally reports
 * its staged state. Returns false when the row disappeared or out is too small. */
bool wsap_panels_git_selected_path(wsap_ide *ide, char *out, size_t cap, bool *out_staged);

/* Expands or collapses the selected Git status entry's inline hunks and
 * rebuilds the dock hosting the Git panel. Does nothing when the Changes tab
 * is inactive or the selected path no longer appears in that section. */
void wsap_panels_git_set_selected_expanded(wsap_ide *ide, bool expanded);

/* Shows repository history, or the history of one repository-relative file.
 * A NULL filter keeps the current query. The input receives focus. */
void wsap_panels_open_history(wsap_ide *ide, const char *path, const char *filter);
/* Shows the active file's history and reports documents outside the repository. */
void wsap_panels_open_file_history(wsap_ide *ide);
/* Executes a Git list action on the focused change or commit. Returns
 * false for unrelated commands and when focus is outside both lists. */
bool wsap_panels_git_list_action(wsap_ide *ide, wsap_action_id action);
/* Opens a Git panel tab and focuses its selected row, or its input if there are
 * no rows. History selects hash if that row is visible. Returns false without a
 * repository or a Git panel. */
bool wsap_panels_focus_git_list(wsap_ide *ide, int tab, const char *hash);
/* Highlight the corresponding History row without taking editor focus. */
void wsap_panels_git_reveal_commit(wsap_ide *ide, const char *hash);
/* Updates the visible change totals for one commit without rebuilding rows. */
void wsap_panels_git_set_shortstat(wsap_ide *ide, const char *hash, wsap_git_shortstat totals);

/* Schedules a refresh of the visible Outline after edits or a server change. */
void wsap_panels_outline_changed(wsap_ide *ide);

/* Jumps to the selected symbol using the same coordinates as the Outline row. */
void wsap_panels_outline_open_selected(wsap_ide *ide);

/* Collapses or expands the selected outline symbol when it has visible child
 * symbols and rebuilds the dock hosting the Outline panel. Does nothing when
 * no outline symbol is selected or the selected symbol has no children. */
void wsap_panels_outline_set_selected_collapsed(wsap_ide *ide, bool collapsed);

/* Remembers the focused Settings or Keymap control before the pane wrappers
 * detach their tabs. Ignores NULL and controls outside those views. */
void wsap_panels_remember_focus(wsap_ide *ide, wui_tk_widget *focused);

/* Executes a navigation command in the active Settings tab. Ignores other
 * commands and does nothing when the active tab has no Settings view. */
void wsap_panels_settings_action(wsap_ide *ide, wsap_action_id action);

/* Shows the language servers in the active Settings tab. */
void wsap_panels_show_lsp_settings(wsap_ide *ide);

/* Reports whether the active Settings tab has keyboard focus in its sidebar. */
bool wsap_panels_settings_nav_focused(const wsap_ide *ide);

/* Creates a detached Settings tab that follows changes to ide. Destroy the
 * returned widget before releasing ide. Returns NULL on allocation failure. */
wui_tk_widget *wsap_panels_build_settings_view(wsap_ide *ide);

/* Updates every Settings tab, preserving each category's scroll position and
 * the focused control when the category stays open. Accepts NULL. */
void wsap_panels_refresh_settings(wsap_ide *ide);

/* Updates dock dimensions and visibility in open Layout pages. Accepts NULL. */
void wsap_panels_refresh_layout_settings(wsap_ide *ide);

/* Builds the interactive Keymap Editor tab root widget. */
wui_tk_widget *wsap_panels_build_keymap_view(wsap_ide *ide);

/* Refreshes every Keymap tab after replacing the map. Discards pending chords
 * and stale row indices, and closes an edit form targeting the old keymap. */
void wsap_panels_refresh_keymap(wsap_ide *ide);

/* Discards the pending chord and synchronizes Keymap tabs after a binding
 * change. Use SIZE_MAX for previous after insertion or for target after
 * removing a user binding. */
void wsap_panels_keymap_changed(wsap_ide *ide, size_t previous, size_t target);

/* Returns the selected binding index in the active Keymap tab, or SIZE_MAX. */
size_t wsap_panels_keymap_selection(const wsap_ide *ide);

/* Copies query into the active Keymap tab and refreshes its matching rows. */
void wsap_panels_set_keymap_filter(wsap_ide *ide, const char *query);

/* Executes a filter or search action in the active Keymap tab. */
void wsap_panels_keymap_action(wsap_ide *ide, wsap_action_id action);

/* Builds the Zed-style Project Diagnostics center tab root widget. */
wui_tk_widget *wsap_panels_build_diagnostics_view(wsap_ide *ide);
/* Updates open project Diagnostics tabs and the Problems panel or its badge. */
void wsap_panels_refresh_diagnostics(wsap_ide *ide);

/* Builds the clean minimalist Welcome tab root widget. */
wui_tk_widget *wsap_panels_build_welcome_view(wsap_ide *ide);

/* Invokes a tab menu action on its original tab. Returns false if the tab closed. */
bool wsap_panels_invoke_tab_menu(wsap_ide *ide, wsap_action_id id);

/* Invokes a project menu action on its original entry if it is still visible. */
bool wsap_panels_invoke_project_menu(wsap_ide *ide, int32_t action_id);

/* Opens the editor menu at pos and remembers which tab owns the editor. */
void wsap_panels_open_editor_context_menu(wsap_ide *ide, wui_tk_vec2i pos);
/* Opens the project menu for the selected path at pos. */
void wsap_panels_open_project_context_menu(wsap_ide *ide, wui_tk_vec2i pos);
/* Opens the menu for the specified tab at pos, leaving focus unchanged. */
void wsap_panels_open_tab_context_menu(wsap_ide *ide, size_t pane_idx,
                                       size_t tab_idx, wui_tk_vec2i pos);
void wsap_panels_open_terminal_context_menu(wsap_ide *ide,
                                            wsap_terminal_view *tv,
                                            wui_tk_vec2i pos);
enum { WSAP_APP_MENU_COUNT = 8 };
extern const char *const wsap_app_menu_names[WSAP_APP_MENU_COUNT];
typedef struct wsap_app_menu {
    wui_tk_menu_item items[32];
    int count;
} wsap_app_menu;

void wsap_panels_build_app_menu(wsap_ide *ide, int menu_index, wsap_app_menu *menu);
bool wsap_panels_invoke_menu(wsap_ide *ide, int32_t action_id);
#ifdef __APPLE__
void wsap_macos_menu_install(wsap_ide *ide);
void wsap_macos_menu_remove(wsap_ide *ide);
void wsap_macos_menu_open(wsap_ide *ide, int index);
#endif
void wsap_panels_open_app_menu(wsap_ide *ide, int menu_index);

#endif /* WSAP_UI_PANELS_H */
