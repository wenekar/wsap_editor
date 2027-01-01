#ifndef WSAP_UI_MODALS_H
#define WSAP_UI_MODALS_H

#include "ui/workspace.h"

/* Creates the floating modal backdrop, which-key, and toast overlay trees. */
void wsap_modals_build_overlays(wsap_ide *ide);

/* Detaches and destroys all floating overlay trees owned by ide. */
void wsap_modals_destroy_overlays(wsap_ide *ide);

struct wsap_lsp_location;

/* Opens a fuzzy picker or modal dialog overlay inside ide. */
void wsap_modals_open(wsap_ide *ide, wsap_modal_kind kind);

/* Opens the branch filter choices or returns to the previous branch query.
 * The selected filter changes only on confirmation. */
void wsap_modals_toggle_branch_filter(wsap_ide *ide);

/* Advances the branch scope and refreshes an open branch picker. */
void wsap_modals_cycle_branch_filter(wsap_ide *ide);

/* Opens the UI, buffer, or terminal font picker with its size selected for editing. */
void wsap_modals_open_font_size(wsap_ide *ide, wsap_modal_kind kind);

/* Returns the active font picker's last valid size in logical pixels, or zero
 * when the list has no font samples. */
float wsap_modals_font_sample_size(const wsap_ide *ide);

/* Opens the form for editing binding index. Pass SIZE_MAX to create a binding. */
void wsap_modals_open_keybinding(wsap_ide *ide, size_t index);

/* Closes the binding editor when a keymap reload invalidates its target. */
void wsap_modals_cancel_keymap_edit(wsap_ide *ide);

/* Starts, pauses, or clears the open key recorder. Ignores other actions and
 * does nothing if the recorder is closed. */
void wsap_modals_keystroke_action(wsap_ide *ide, wsap_action_id action);

/* Opens the References picker for count LSP locations in locs without moving the
 * active editor caret. Borrows locs for the duration of the call. Displays a
 * "No references found" toast instead of opening an empty modal when locs is
 * NULL, count is zero, or no URI converts to a local file path. */
void wsap_modals_open_references(wsap_ide *ide,
                                 const struct wsap_lsp_location *locs,
                                 size_t count);

/* User decision returned by wsap_modals_confirm_dirty(). */
enum wsap_dirty_choice {
    WSAP_DIRTY_CANCEL = 0,
    WSAP_DIRTY_DISCARD = 1,
    WSAP_DIRTY_SAVE = 2,
};

/* Callback invoked once when a dirty-file confirmation dialog resolves. */
typedef void (*wsap_dirty_cb)(enum wsap_dirty_choice choice, void *ud);

/* Callback invoked when wsap_modals_prompt_text() is confirmed with Enter. */
typedef void (*wsap_prompt_text_cb)(const char *text, void *ud);

/* Opens a text prompt modal bound to prompt_kind with optional initial text. */
void wsap_modals_open_prompt(wsap_ide *ide, wsap_prompt_kind prompt_kind,
                             const char *title, const char *initial_text);

/* Opens a generic single-line text prompt modal with title, optional
 * placeholder, and optional initial_text. Pressing Enter closes the modal and
 * invokes on_submit(text, ud); Escape or clicking the backdrop closes without
 * invoking on_submit. No-op when ide is NULL. */
void wsap_modals_prompt_text(struct wsap_ide *ide,
                             const char *title,
                             const char *placeholder,
                             const char *initial_text,
                             wsap_prompt_text_cb on_submit,
                             void *ud);

/* Opens the searchable Unicode character, symbol, and emoji palette. Confirming
 * an entry inserts its UTF-8 glyph into whichever editor or terminal was
 * focused when the palette opened. No-op when ide is NULL. */
void wsap_modals_open_char_palette(struct wsap_ide *ide);

/* Opens the Extensions & Tooling modal displaying built-in language grammars,
 * live LSP server status, the active icon pack with a button to switch icon
 * packs, and local VSIX snippet installation and snippet picker buttons.
 * No-op when ide is NULL. */
void wsap_modals_open_extensions(struct wsap_ide *ide);

/* Opens the VSIX snippet picker filtered to the active editor language.
 * Confirming an entry expands the snippet and inserts it into the active
 * editor with its tabstops active. Shows a toast and opens no modal when the
 * active editor is missing or no snippets are installed. No-op when ide is
 * NULL. */
void wsap_modals_open_snippets(struct wsap_ide *ide);

/* Opens an unsaved-changes confirmation dialog with Save, Don't Save, and
 * Cancel actions. Pressing Enter selects Save; Escape or clicking the backdrop
 * selects Cancel. Invokes cb(choice, ud) once after closing the dialog. No-op
 * when ide or cb is NULL. */
void wsap_modals_confirm_dirty(struct wsap_ide *ide, const char *title,
                               const char *message, wsap_dirty_cb cb, void *ud);

/* Confirms a disk overwrite. Calls cb with SAVE on approval and CANCEL
 * on dismissal, including when another dialog replaces this one. */
void wsap_modals_confirm_overwrite(struct wsap_ide *ide, const char *title,
                                   const char *message, const char *confirm_label,
                                   wsap_dirty_cb cb, void *ud);

/* Confirms removal of the selected Files entry. Captures the original path
 * and refuses to apply the operation after a change to the snapshot. */
void wsap_modals_remove_project_entry(wsap_ide *ide, bool permanent);

/* Opens a confirmation dialog with confirm_label (defaults to "Confirm") and
 * Cancel actions. Pressing Enter invokes on_confirm(ud) after closing the
 * dialog; Escape or clicking the backdrop closes without invoking on_confirm.
 * No-op when ide is NULL. */
void wsap_modals_confirm_action(struct wsap_ide *ide, const char *title,
                                const char *message, const char *confirm_label,
                                void (*on_confirm)(void *ud), void *ud);

/* Closes the active modal overlay and returns focus to the active pane. */
void wsap_modals_close(wsap_ide *ide);

struct wsap_review;

/* Takes ownership of review and mounts it in a confirmation dialog. Returns
 * false if the modal state cannot be allocated. */
bool wsap_modals_open_review(wsap_ide *ide, const char *title, const char *message,
                             const char *accept, struct wsap_review *review);

/* Moves modal list selection by delta (or jumps to first/last when edge != 0). */
void wsap_modals_move_selection(wsap_ide *ide, int delta, int edge);

/* Confirms the currently highlighted modal item or prompt value. */
bool wsap_modals_confirm(wsap_ide *ide, bool secondary);

/* Removes the currently selected entry from removable modals (command palette / recent). */
void wsap_modals_remove_selected(wsap_ide *ide);

/* Refreshes the visible modal list rows after query or filter changes. */
void wsap_modals_refresh(wsap_ide *ide);
/* Reloads a picker if it is open, keeping its query and selection. */
void wsap_modals_reload_picker(wsap_ide *ide, wsap_modal_kind kind);

/* Toggles focus between the command filter and arguments field in the open
 * LSP command selector. Returns false when ide is NULL, the selector is closed,
 * or the selected command takes no arguments; focus then remains on the command
 * filter. */
bool wsap_modals_toggle_lsp_arguments_focus(wsap_ide *ide);

/* Updates the floating which-key chord popup from ide->pending_hints. */
void wsap_modals_refresh_which_key(wsap_ide *ide);

/* Updates the floating toast overlay visibility and text. */
void wsap_modals_refresh_toast(wsap_ide *ide);

/* Re-opens the most recently used fuzzy picker. */
void wsap_modals_reopen_last_picker(wsap_ide *ide);

/* Returns true while the theme picker is waiting for a network job. */
bool wsap_modals_theme_pending(const wsap_ide *ide);

/* Polls asynchronous modal results and refreshes the picker on completion. */
bool wsap_modals_poll_async(wsap_ide *ide);

/* Invalidates the cached File Finder (Cmd+P) file list so the next open
 * re-walks project roots. Safe to call with NULL. */
void wsap_modals_invalidate_file_cache(wsap_ide *ide);

#endif /* WSAP_UI_MODALS_H */
