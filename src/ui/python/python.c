#define _XOPEN_SOURCE 700

#include "ui/python/python.h"
#include "ui/python/console.h"
#include "ide/python/python.h"
#include "ide/python/pytest.h"
#include "platform/clock.h"
#include "platform/path.h"
#include "ui/debug.h"
#include "ui/modals.h"
#include "ui/panels.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

bool wsap_python_source(const wsap_tab *tab)
{
    return tab && tab->kind == WSAP_ITEM_EDITOR && tab->path && *tab->path && tab->editor &&
           tab->editor->syntax && wsap_syntax_lang(tab->editor->syntax) == WSAP_LANG_PYTHON;
}

char *wsap_ide_source_root(const wsap_ide *ide, const char *path)
{
    const char *root = wsap_project_root_for_path(ide->project, path);
    if (root) return strdup(root);
    char *dir = realpath(path, NULL);
    const char *slash = dir ? wsap_last_path_sep(dir) : NULL;
    if (!slash) {
        free(dir);
        return NULL;
    }
    size_t cut = (size_t)(slash - dir);
    if (cut == 0u || (wsap_drive_path(dir) && cut == 2u)) ++cut;
    dir[cut] = '\0';
    return dir;
}

struct trust_request {
    wsap_ide *ide;
    uint64_t tab, revision;
    wsap_action_id action;
    char *root;
    struct wsap_cursor selection;
};

static bool request_matches(const struct trust_request *request)
{
    wsap_ide *ide = request->ide;
    if (request->action == WSAP_ACT_PYTHON_DISCOVER_TESTS) {
        const char *project = wsap_ide_python_root(ide);
        if (!request->tab) return project && !strcmp(project, request->root);
        if (project) return false;
    }
    wsap_tab *tab = wsap_ide_active_tab(ide);
    if (!wsap_python_source(tab) || request->tab != tab->id ||
        request->revision != editor_document_revision(tab->editor->doc)) return false;
    if (request->action == WSAP_ACT_PYTHON_RUN_SELECTION ||
        request->action == WSAP_ACT_PYTHON_DEBUG_TEST_AT_CURSOR ||
        request->action == WSAP_ACT_PYTHON_RUN_TEST_AT_CURSOR) {
        const struct wsap_cursor *cursor = wsap_cursors_primary_const(&tab->editor->cursors);
        if (!cursor || cursor->anchor != request->selection.anchor ||
            cursor->head != request->selection.head) return false;
    }
    char *root = wsap_ide_source_root(ide, tab->path);
    bool matches = root && !strcmp(root, request->root);
    free(root);
    return matches;
}

static void confirm_python(enum wsap_dirty_choice choice, void *data)
{
    struct trust_request *request = data;
    wsap_ide *ide = request->ide;
    if (choice == WSAP_DIRTY_SAVE) {
        if (!request_matches(request)) {
            wsap_ide_show_toast(ide, "Source changed. Run the command again.", NULL);
        } else if (wsap_settings_add_trusted_path(&ide->settings, request->root)) {
            wsap_ide_reload_project_configs(ide);
            if (!wsap_ide_save_settings(ide))
                wsap_ide_show_toast(ide, "This folder is trusted for the current session", NULL);
            wsap_python_action(ide, request->action);
        }
    }
    free(request->root);
    free(request);
}

bool wsap_ide_save_source(wsap_ide *ide, wsap_tab *tab)
{
    if (tab->disk_conflict) {
        wsap_ide_show_toast(ide, "Resolve the file conflict before running the file", NULL);
        return false;
    }
    return !editor_document_modified(tab->editor->doc) || wsap_ide_save_tab(ide, tab, false);
}

static bool run_file(wsap_ide *ide, const char *root, const char *python,
                     const char *path, const char *venv)
{
    const char *name = wsap_last_path_sep(path);
    char title[64];
    snprintf(title, sizeof(title), "Run  %.56s", name ? name + 1 : path);
    char *env[3];
    if (!wsap_python_environment(venv, env)) return false;
    const char *args[] = {python, "-u", path, NULL};
    struct wsap_term *term = wsap_ide_start_program(ide, root, title, args, (const char *const *)env);
    free(env[0]);
    free(env[1]);
    if (!term) return false;
    wsap_tab *active = wsap_ide_active_tab(ide);
    uint64_t tab = active ? active->id : 0;
    if (ide->dock_term_active < ide->dock_term_count) {
        ide->dock_terms[ide->dock_term_active].run_source_tab = tab;
    }
    for (size_t i = 0; tab && i < ide->dock_term_count; ++i) {
        wsap_dock_terminal *old = &ide->dock_terms[i];
        if (old->term != term && old->run_source_tab == tab && !old->split_term &&
            old->term && old->term->exited) {
            wsap_ide_close_dock_terminal(ide, i);
            break;
        }
    }
    return true;
}

static void refresh_tests(wsap_ide *ide)
{
    ide->tests_dirty = false;
    wsap_panels_rebuild_for(ide, WSAP_PANEL_TESTS);
}

void wsap_python_clear_tests(wsap_ide *ide)
{
    if (!ide->tests) return;
    wsap_pytest_free(ide->tests);
    ide->tests = NULL;
    ide->test_debug_tab = 0;
    ide->test_selected = SIZE_MAX;
    refresh_tests(ide);
}

static void install_tests(wsap_ide *ide, struct wsap_pytest *run, const wsap_tab *debug_tab)
{
    if (!run) {
        wsap_ide_show_toast(ide, "Could not start pytest with the selected interpreter", NULL);
        return;
    }
    wsap_pytest_free(ide->tests);
    ide->tests = run;
    ide->test_selected = SIZE_MAX;
    ide->test_debug_tab = debug_tab ? debug_tab->id : 0;
    ide->test_debug_revision = debug_tab ? editor_document_revision(debug_tab->editor->doc) : 0;
    ide->tests_dirty = false;
    ide->tests_last_refresh_ms = 0;
    ide->tests_reset_filter = true;
}

static void finish_test_selection(wsap_ide *ide)
{
    struct wsap_pytest *run = ide->tests;
    uint64_t tab_id = ide->test_debug_tab;
    ide->test_debug_tab = 0;
    if (ide->test_selected == SIZE_MAX && run->count) ide->test_selected = 0;
    if (!tab_id || run->canceled || run->failed || *run->message || run->count != 1) return;
    wsap_tab *tab = wsap_ide_active_tab(ide);
    if (!wsap_python_source(tab) || tab->id != tab_id || strcmp(tab->path, run->path) ||
        editor_document_revision(tab->editor->doc) != ide->test_debug_revision ||
        ide->modal_kind != WSAP_MODAL_NONE) {
        wsap_ide_show_toast(ide, "Source changed. Select a test to debug.", NULL);
        return;
    }
    wsap_python_test_case(ide, 0, true);
}

bool wsap_python_poll_tests(wsap_ide *ide)
{
    struct wsap_pytest *run = ide->tests;
    if (!run || !run->io) return false;
    size_t previous = run->count;
    if (wsap_pytest_poll(run)) {
        ide->tests_dirty = true;
        if (ide->test_selected == SIZE_MAX && run->failed) {
            for (size_t i = previous; i < run->count; ++i)
                if (run->items[i].status == WSAP_TEST_FAILED) {
                    ide->test_selected = i;
                    break;
                }
        }
        if (!run->io) finish_test_selection(ide);
    }
    if (!ide->tests_dirty) return false;
    /* Batch progress while a fast test suite writes many small reports. */
    uint64_t now = wsap_clock_ns() / 1000000u;
    if (run->io && now - ide->tests_last_refresh_ms < 50) return false;
    ide->tests_last_refresh_ms = now;
    refresh_tests(ide);
    return true;
}

char *wsap_ide_python_interpreter(const wsap_ide *ide, const char *root, const char *path, char **venv)
{
    const char *project = wsap_project_root_for_path(ide->project, path);
    const char *preference = wsap_settings_python_venv(&ide->settings, project);
    bool selected = preference && *preference;
    char *found = selected ? wsap_python_normalize_venv(preference) : wsap_python_detect_venv(root, path, NULL);
    char *python = selected && !found ? NULL : wsap_python_interpreter(found);
    if (venv) *venv = found;
    else free(found);
    return python;
}

void wsap_python_find_tests(wsap_ide *ide)
{
    if (ide->tests) return;
    const char *root = wsap_ide_python_root(ide);
    wsap_tab *tab = wsap_ide_active_tab(ide);
    const char *path = !root && wsap_python_source(tab) ? tab->path : NULL;
    char *folder = path ? wsap_ide_source_root(ide, path) : NULL;
    if (!root) root = folder;
    if (root && wsap_settings_is_path_trusted(&ide->settings, root)) {
        char *venv, *python = wsap_ide_python_interpreter(ide, root, path ? path : root, &venv);
        if (python) install_tests(ide, wsap_pytest_discover(root, path, python, venv, 0), NULL);
        else wsap_ide_show_toast(ide, "Python not found. Select a Python interpreter.", NULL);
        free(python);
        free(venv);
    }
    free(folder);
}

static bool test_source_ready(wsap_ide *ide, const char *source)
{
    const char *root = ide->tests->root;
    char *path = realpath(source, NULL);
    char *current = path ? wsap_ide_source_root(ide, path) : NULL;
    bool trusted = current && !strcmp(current, root) && wsap_settings_is_path_trusted(&ide->settings, root);
    free(current);
    if (!trusted) {
        wsap_ide_show_toast(ide, "Open the test file in its trusted folder and discover tests again", NULL);
        free(path);
        return false;
    }
    wsap_pane *pane;
    size_t index;
    wsap_tab *tab = wsap_ide_last_file_tab(ide, path, &pane, &index) ? pane->tabs[index] : NULL;
    free(path);
    if (!tab) return true;
    if (wsap_python_source(tab)) return wsap_ide_save_source(ide, tab);
    wsap_ide_show_toast(ide, "Open the test as a Python file first", NULL);
    return false;
}

static bool debugger_available(wsap_ide *ide)
{
    wsap_dap_state state = wsap_dap_get_state(ide->dap);
    if (!ide->pending_launch && (state == WSAP_DAP_IDLE || state == WSAP_DAP_EXITED)) return true;
    wsap_ide_show_toast(ide, "Stop the current debug session first", NULL);
    return false;
}

void wsap_python_test_case(wsap_ide *ide, size_t index, bool debug)
{
    struct wsap_pytest *run = ide->tests;
    const char *path = wsap_pytest_path(run, index);
    if (!path || run->items[index].collection) {
        wsap_ide_show_toast(ide, "Select a test case in the Tests panel", NULL);
        return;
    }
    if (run->io) {
        wsap_ide_show_toast(ide, "Stop the current test run first", NULL);
        return;
    }
    if ((debug && !debugger_available(ide)) || !test_source_ready(ide, path)) return;
    char *venv, *python = wsap_ide_python_interpreter(ide, run->root, run->path ? path : run->root, &venv);
    if (!python) {
        wsap_ide_show_toast(ide, "Python not found. Select a Python interpreter.", NULL);
    } else if (debug) {
        wsap_dap_config config;
        if (wsap_pytest_debug_config(run, index, python, &config)) {
            ide->test_selected = index;
            wsap_debug_start(ide, &config);
            wsap_dap_config_clear(&config);
        } else {
            wsap_ide_show_toast(ide, "Could not prepare the pytest debugger", NULL);
        }
    } else if (wsap_pytest_run_case(run, index, python, venv)) {
        ide->test_selected = index;
        ide->tests_last_refresh_ms = 0;
        wsap_ide_activate_dock_panel(ide, WSAP_PANEL_TESTS);
    } else {
        wsap_ide_show_toast(ide, "Could not run the selected test", NULL);
    }
    free(python);
    free(venv);
}

static void execute(wsap_ide *ide, wsap_action_id action, wsap_tab *tab,
                    const char *root, const char *path)
{
    char *venv, *python = wsap_ide_python_interpreter(ide, root, path ? path : root, &venv);
    if (!python) {
        wsap_ide_show_toast(ide, "Python not found. Select a Python interpreter.", NULL);
    } else if (action == WSAP_ACT_PYTHON_RUN_SELECTION || action == WSAP_ACT_PYTHON_SHOW_CONSOLE) {
        wsap_python_open_console(ide, root, python, venv, action == WSAP_ACT_PYTHON_RUN_SELECTION ? tab : NULL);
    } else if (action == WSAP_ACT_PYTHON_DISCOVER_TESTS || !tab || wsap_ide_save_source(ide, tab)) {
        switch (action) {
        case WSAP_ACT_PYTHON_DEBUG_FILE:
            if (wsap_dap_start_python(ide->dap, python, path, root)) {
                wsap_ide_activate_dock_panel(ide, WSAP_PANEL_DEBUG);
                wsap_panels_rebuild_for(ide, WSAP_PANEL_DEBUG);
            } else {
                wsap_ide_show_toast(ide, "Could not start debugpy with the selected interpreter", NULL);
            }
            break;
        case WSAP_ACT_PYTHON_RUN_FILE:
            if (!run_file(ide, root, python, path, venv))
                wsap_ide_show_toast(ide, "Could not run the Python file", NULL);
            break;
        case WSAP_ACT_PYTHON_DISCOVER_TESTS:
        case WSAP_ACT_PYTHON_DEBUG_TEST_AT_CURSOR:
        case WSAP_ACT_PYTHON_RUN_TEST_AT_CURSOR:
        case WSAP_ACT_PYTHON_RUN_TESTS_IN_FILE:
        case WSAP_ACT_PYTHON_RERUN_FAILED_TESTS: {
            bool debug = action == WSAP_ACT_PYTHON_DEBUG_TEST_AT_CURSOR;
            bool discover = action == WSAP_ACT_PYTHON_DISCOVER_TESTS;
            bool rerun = action == WSAP_ACT_PYTHON_RERUN_FAILED_TESTS;
            uint32_t line = (debug || action == WSAP_ACT_PYTHON_RUN_TEST_AT_CURSOR)
                          ? wsap_editor_view_cursor_line(tab->editor) + 1 : 0;
            struct wsap_pytest *run = discover || debug
                ? wsap_pytest_discover(root, path, python, venv, line)
                : wsap_pytest_start(root, path, python, venv, line, rerun ? ide->tests : NULL);
            install_tests(ide, run, debug ? tab : NULL);
            if (run) {
                if (discover || debug) wsap_ide_focus_dock_panel(ide, WSAP_PANEL_TESTS);
                else wsap_ide_activate_dock_panel(ide, WSAP_PANEL_TESTS);
            }
            break;
        }
        default: break;
        }
    }
    free(python);
    free(venv);
}

static void rerun_failures(wsap_ide *ide)
{
    const struct wsap_pytest *run = ide->tests;
    if (!run || !run->failed) {
        wsap_ide_show_toast(ide, "No failed tests to rerun", NULL);
        return;
    }
    if (run->path) {
        if (!test_source_ready(ide, run->path)) return;
    } else {
        const char *root = wsap_project_root_for_path(ide->project, run->root);
        if (!root || strcmp(root, run->root) || !wsap_settings_is_path_trusted(&ide->settings, root)) {
            wsap_ide_show_toast(ide, "Discover tests again in a trusted project", NULL);
            return;
        }
        for (size_t i = 0; i < run->count; ++i) {
            if (run->items[i].status == WSAP_TEST_FAILED && !run->items[i].collection &&
                !test_source_ready(ide, run->items[i].path)) return;
        }
    }
    execute(ide, WSAP_ACT_PYTHON_RERUN_FAILED_TESTS, NULL, run->root, run->path);
}

void wsap_python_action(wsap_ide *ide, wsap_action_id action)
{
    if (action == WSAP_ACT_PYTHON_CLEAR_CONSOLE || action == WSAP_ACT_PYTHON_CLOSE_CONSOLE ||
        action == WSAP_ACT_PYTHON_INTERRUPT_CONSOLE) {
        wsap_python_console_action(ide, action);
        return;
    }
    if (action == WSAP_ACT_PYTHON_SHOW_TESTS) {
        wsap_ide_focus_dock_panel(ide, WSAP_PANEL_TESTS);
        return;
    }
    if (action == WSAP_ACT_PYTHON_STOP_TESTS) {
        if (ide->tests && ide->tests->io) {
            ide->test_debug_tab = 0;
            wsap_pytest_cancel(ide->tests);
            refresh_tests(ide);
        }
        return;
    }
    if (action == WSAP_ACT_PYTHON_RUN_SELECTED_TEST || action == WSAP_ACT_PYTHON_DEBUG_SELECTED_TEST) {
        wsap_python_test_case(ide, ide->test_selected, action == WSAP_ACT_PYTHON_DEBUG_SELECTED_TEST);
        return;
    }
    if (ide->tests && ide->tests->io && (action == WSAP_ACT_PYTHON_RUN_TEST_AT_CURSOR ||
        action == WSAP_ACT_PYTHON_DISCOVER_TESTS || action == WSAP_ACT_PYTHON_DEBUG_TEST_AT_CURSOR ||
        action == WSAP_ACT_PYTHON_RUN_TESTS_IN_FILE || action == WSAP_ACT_PYTHON_RERUN_FAILED_TESTS)) {
        wsap_ide_show_toast(ide, "Stop the current test run first", NULL);
        return;
    }
    if (action == WSAP_ACT_PYTHON_RERUN_FAILED_TESTS) {
        rerun_failures(ide);
        return;
    }
    if (action == WSAP_ACT_PYTHON_DEBUG_TEST_AT_CURSOR && !debugger_available(ide)) return;
    const char *project = action == WSAP_ACT_PYTHON_DISCOVER_TESTS ? wsap_ide_python_root(ide) : NULL;
    wsap_tab *tab = project ? NULL : wsap_ide_active_tab(ide);
    if (!project && !wsap_python_source(tab)) {
        if (action == WSAP_ACT_PYTHON_SHOW_CONSOLE && ide->console_count) {
            wsap_ide_focus_dock_panel(ide, WSAP_PANEL_PYTHON);
            return;
        }
        wsap_ide_show_toast(ide, "Open a saved Python source file first", NULL);
        return;
    }
    char *root = project ? strdup(project) : wsap_ide_source_root(ide, tab->path);
    if (!root) {
        wsap_ide_show_toast(ide, "Could not locate the Python project", NULL);
        return;
    }
    if (!wsap_settings_is_path_trusted(&ide->settings, root)) {
        struct trust_request *request = malloc(sizeof(*request));
        if (!request) {
            free(root);
            return;
        }
        *request = (struct trust_request){
            .ide = ide, .tab = tab ? tab->id : 0,
            .revision = tab ? editor_document_revision(tab->editor->doc) : 0,
            .action = action, .root = root,
        };
        const struct wsap_cursor *cursor = tab ? wsap_cursors_primary_const(&tab->editor->cursors) : NULL;
        if (cursor) request->selection = *cursor;
        char message[PATH_MAX + 128];
        snprintf(message, sizeof(message), "Allow code execution, tasks, and debug configurations in %s?", root);
        wsap_modals_confirm_overwrite(ide, "Trust this folder?", message, "Trust and Run",
                                      confirm_python, request);
        return;
    }

    execute(ide, action, tab, root, tab ? tab->path : NULL);
    free(root);
}
