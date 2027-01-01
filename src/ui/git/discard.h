#ifndef WSAP_UI_GIT_DISCARD_H
#define WSAP_UI_GIT_DISCARD_H

#include "ui/workspace.h"

/* Reviews the current untracked files for Trash or unstaged changes for
 * restore. Rechecks the entire set before applying the confirmed operation. */
void wsap_git_review_discard(wsap_ide *ide, bool untracked);

#endif
