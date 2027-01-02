#ifndef WSAP_UI_PYTHON_H
#define WSAP_UI_PYTHON_H

#include "ui/workspace.h"

/* Returns true for a Python source tab with an on-disk path. */
bool wsap_python_source(const wsap_tab *tab);

/* Runs a Python action for the active source file. Asks for project trust
 * before saving the active file or launching any project code. */
void wsap_python_action(wsap_ide *ide, wsap_action_id action);

/* Collects tests when the user first opens an empty Tests panel in a trusted
 * project or standalone Python file. Leaves unsaved edits in memory. */
void wsap_python_find_tests(wsap_ide *ide);

/* Runs or debugs the case at index after checking its original folder and
 * saving its source. Rejects a busy worker or an invalid selection. */
void wsap_python_test_case(wsap_ide *ide, size_t index, bool debug);

/* Reads one batch of pytest results. Returns true when the dock refreshed. */
bool wsap_python_poll_tests(wsap_ide *ide);

/* Drops results and cancels the worker when its project closes. */
void wsap_python_clear_tests(wsap_ide *ide);

/* Returns an owned copy of the project root for path, or the folder of the file outside of
 * the open projects. Returns NULL for a missing file. */
char *wsap_ide_source_root(const wsap_ide *ide, const char *path);

/* Returns the owned path of the interpreter that the user selected for path, or of the closest
 * environment. Returns NULL if there is none. Sets *venv to its owned environment, or NULL for
 * the system interpreter, unless venv is NULL. */
char *wsap_ide_python_interpreter(const wsap_ide *ide, const char *root, const char *path, char **venv);

/* Saves a modified file before it runs. Returns false after a failure or a disk conflict. */
bool wsap_ide_save_source(wsap_ide *ide, wsap_tab *tab);

#endif
