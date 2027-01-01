#ifndef WSAP_UI_RECOVERY_H
#define WSAP_UI_RECOVERY_H

#include "ui/workspace.h"

/* Checkpoints the first unsaved edit, records the selection on later edits
 * and retires a draft on undo to the saved version. Retry a failed write on
 * a session save to avoid repeated filesystem errors on every keystroke. */
void wsap_recovery_capture(wsap_ide *ide, wsap_tab *tab, bool retry);

/* Restores abandoned drafts. With explicit targets, consider only files
 * already open or under an open project folder. Returns true if any opened. */
bool wsap_recovery_restore(wsap_ide *ide, bool explicit_targets);

#endif
