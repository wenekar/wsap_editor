#ifndef WSAP_UI_DISPATCH_H
#define WSAP_UI_DISPATCH_H

#include <stdbool.h>

#include "ide/actions.h"
#include "ui/workspace.h"

/* Keep keyboard dispatch and native menu validation on the same target. */
size_t wsap_focused_tab_count(const wsap_ide *ide);
bool wsap_action_enabled_for_focus(const wsap_ide *ide, wsap_action_id id);

/* Executes a registered IDE action on ide. arg_json can be NULL
 * or a borrowed JSON string matching the binding argument from keymap.c.
 * Returns true when dispatch consumes the action, including when the current
 * focus disables it. The return value does not indicate operation success. */
bool wsap_dispatch_action(wsap_ide *ide, wsap_action_id id, const char *arg_json);

/* Copies the tab's project-relative path and the primary selection's
 * one-based line range. Leaves the active tab and clipboard unchanged if
 * the target has no file or editor. */
void wsap_dispatch_copy_file_location(wsap_ide *ide, const wsap_tab *tab);

/* Copies the full diagnostic message or its project-relative location.
 * Coordinates are one-based. Missing data leaves the clipboard unchanged. */
void wsap_dispatch_copy_diagnostic(wsap_ide *ide, bool location, const char *message,
                                   const char *path, uint32_t line, uint32_t column);

/* Copies and displays path, optionally relative to the containing project or Git root. */
void wsap_dispatch_copy_path(wsap_ide *ide, const char *path, bool relative);

/* Copy callback shared by explicit Vim yanks and the standard Copy command. */
void wsap_dispatch_copy_text(void *ud, const char *text);

/* Requests LSP completions at the active editor caret and displays them in the
 * interactive completion popup when the response matches the current document
 * revision and caret offset. Pass trigger_char = 0 for manual or identifier
 * invocations. Suppresses errors and empty-result toasts when explicit_req is
 * false. Safe to call with NULL ide or when no language server is active. */
void wsap_dispatch_trigger_completion(struct wsap_ide *ide, char trigger_char,
                                      bool explicit_req);

/* Reparses an edit, notifies the document listeners, and refreshes the caret. */
void wsap_dispatch_refresh_edit(wsap_ide *ide, wsap_editor_view *ev);

/* Applies a complete UTF-16 edit list as one undo step and maps all selections
 * through the changes. Returns false for invalid ranges or a read-only view. */
bool wsap_dispatch_apply_lsp_edits(wsap_ide *ide, wsap_editor_view *ev,
                                   const wsap_lsp_text_edit *edits, size_t count);

/* Releases any dispatch-owned async jobs, overlay tickers, and LSP caches
 * associated with ide. Safe to call with NULL. */
void wsap_dispatch_cleanup_ide(wsap_ide *ide);

/* Requests a definition for a clicked symbol. The caller retains uri. */
void wsap_dispatch_definition_at(wsap_ide *ide, wsap_lsp_client *client, const char *uri,
                                  wsap_lsp_position pos);

/* Cancels pending popups and navigation without dropping edits for open documents. */
void wsap_dispatch_cancel_lookups(wsap_ide *ide);

/* Forgets command results associated with a tab before it closes or changes paths. */
void wsap_dispatch_invalidate_tab(wsap_ide *ide, const wsap_tab *tab);

#endif /* WSAP_UI_DISPATCH_H */
