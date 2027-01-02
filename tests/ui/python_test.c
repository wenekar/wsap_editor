#define _XOPEN_SOURCE 700
#ifdef NDEBUG
#undef NDEBUG
#endif

#include "ide/python/python.h"
#include "ide/python/pytest.h"
#include "ui/dispatch.h"
#include "ui/modals.h"
#include "ui/panels.h"
#include "ui/python/python.h"
#include "ui/workspace.h"
#include "../test_support.h"
#include "../test_tool.h"

#include <assert.h>
#include <time.h>

static void prompt(wsap_ide *ide, wsap_action_id action, const char *text)
{
    assert(wsap_dispatch_action(ide, action, NULL));
    assert(ide->modal_kind == WSAP_MODAL_PROMPT);
    if (ide->modal_input) wui_tk_input_set_text(ide->modal_input, text);
    else snprintf(ide->modal_query, sizeof(ide->modal_query), "%s", text);
    assert(wsap_modals_confirm(ide, false));
}

static void tick(wsap_ide *ide, unsigned i)
{
    if (i > 8000) {
        for (size_t j = 0; j < wsap_dap_console_count(ide->dap); j++)
            fprintf(stderr, "%s\n", wsap_dap_console_get(ide->dap, j));
        size_t count;
        const wsap_dap_frame *frames = wsap_dap_frames(ide->dap, &count);
        if (count) fprintf(stderr, "Stopped in %s at line %u\n", frames[0].name, frames[0].line);
        assert(0 && "Python process timed out");
    }
    wsap_ide_poll_io(ide);
    nanosleep(&(struct timespec){0, 1000000L}, NULL);
}

static size_t find_variable(wsap_ide *ide, const char *name)
{
    size_t count;
    const wsap_dap_variable *vars = wsap_dap_variables(ide->dap, &count);
    for (size_t i = 0; i < count; ++i)
        if (vars[i].name && !strcmp(vars[i].name, name)) return i;
    return SIZE_MAX;
}

static void check_test_descriptor(wsap_ide *ide, bool debugging)
{
    int fds[WSAP_IDE_POLL_FD_MAX], children[WSAP_DAP_CHILD_FD_MAX];
    size_t count = wsap_ide_poll_fds(ide, fds);
    assert(count <= WSAP_IDE_POLL_FD_MAX);
    bool worker = false;
    size_t child_count = wsap_dap_child_fds(ide->dap, children);
    if (debugging) assert(child_count);
    size_t present = 0;
    for (size_t i = 0; i < count; ++i) {
        if (fds[i] == wsap_pytest_fd(ide->tests)) worker = true;
        for (size_t j = 0; j < child_count; ++j)
            if (fds[i] == children[j]) ++present;
    }
    assert(worker && present == child_count);
}

static void test_debugger(wsap_ide *ide, const char *root)
{
    char program[PATH_MAX], module[PATH_MAX];
    test_path_join(program, sizeof(program), root, "program.py");
    test_path_join(module, sizeof(module), root, "values.py");
#ifdef _WIN32
    test_write_string(program, "import values\nvalues.calculate()\n");
#else
    test_write_string(program, "import subprocess, sys\n"
        "subprocess.run([sys.executable, '-c', 'import values; values.calculate()'], check=True)\n");
#endif
    test_write_string(module, "def calculate():\n    items = [10, 20]\n"
                              "    for n in items:\n        print(n)\n"
                              "def test_points(): assert 2 + 2 == 4\n");
    wsap_tab *source = wsap_ide_open_file(ide, module, 4, 1);
    assert(source && source->editor->on_breakpoint_toggle);
    prompt(ide, WSAP_ACT_EDITOR_EDIT_BREAKPOINT_CONDITION, "n == 20");
    prompt(ide, WSAP_ACT_EDITOR_EDIT_LOG_BREAKPOINT, "n={n}");
    struct wsap_breakpoints *points = &source->editor->breakpoints;
    assert(points->count == 1 && points->items[0].line == 3);
    assert(!strcmp(points->items[0].condition, "n == 20"));
    assert(!strcmp(points->items[0].log_message, "n={n}"));
    prompt(ide, WSAP_ACT_EDITOR_EDIT_LOG_BREAKPOINT, "");
    assert(!points->items[0].log_message[0]);
    assert(wsap_dispatch_action(ide, WSAP_ACT_DEBUGGER_TOGGLE_ENABLE_BREAKPOINT, NULL));
    assert(!points->items[0].enabled);
    assert(wsap_dispatch_action(ide, WSAP_ACT_DEBUGGER_TOGGLE_ENABLE_BREAKPOINT, NULL));
    assert(points->items[0].enabled);
    assert(wsap_ide_open_file(ide, program, 1, 1));
    const char *python = getenv("WSAP_TEST_PYTHON");
    assert(!wsap_settings_is_path_trusted(&ide->settings, root));
    assert(wsap_dispatch_action(ide, WSAP_ACT_PYTHON_DEBUG_FILE, NULL));
    assert(ide->modal_kind == WSAP_MODAL_PROMPT);
    wsap_modals_close(ide);
    assert(wsap_dap_get_state(ide->dap) == WSAP_DAP_IDLE);
    assert(!wsap_settings_is_path_trusted(&ide->settings, root));
    assert(wsap_dispatch_action(ide, WSAP_ACT_PYTHON_RUN_TESTS_IN_FILE, NULL));
    assert(ide->modal_kind == WSAP_MODAL_PROMPT && !ide->tests);
    wsap_modals_close(ide);
    assert(wsap_dispatch_action(ide, WSAP_ACT_PYTHON_SHOW_TESTS, NULL));
    assert(ide->modal_kind == WSAP_MODAL_NONE && !ide->tests);
    assert(wsap_dispatch_action(ide, WSAP_ACT_PYTHON_DISCOVER_TESTS, NULL));
    assert(ide->modal_kind == WSAP_MODAL_PROMPT && !ide->tests);
    wsap_modals_close(ide);
    assert(wsap_dispatch_action(ide, WSAP_ACT_PYTHON_DEBUG_TEST_AT_CURSOR, NULL));
    assert(ide->modal_kind == WSAP_MODAL_PROMPT && !ide->tests);
    wsap_modals_close(ide);
    if (!python || !*python) return;
    char *venv = wsap_python_normalize_venv(python);
    if (venv) wsap_ide_set_python_venv(ide, venv);
    free(venv);
    assert(wsap_dap_add_watch(ide->dap, "n + 2"));
    assert(wsap_dispatch_action(ide, WSAP_ACT_DEBUGGER_START, NULL));
    assert(ide->modal_kind == WSAP_MODAL_PROMPT && wsap_modals_confirm(ide, false));
    assert(wsap_settings_is_path_trusted(&ide->settings, root));
    assert(wsap_dap_get_state(ide->dap) == WSAP_DAP_STARTING);
    assert(!strcmp(wsap_dap_direct_launch(ide->dap)->cwd, root));
    for (unsigned i = 0; find_variable(ide, "items") == SIZE_MAX || !wsap_dap_watch_result(ide->dap, 0); ++i)
        tick(ide, i);
    assert(!strcmp(wsap_dap_watch_result(ide->dap, 0), "22"));
    wsap_context_env env;
    wsap_ctx_kv kv[8];
    wsap_ide_fill_context(ide, NULL, NULL, kv, 8, NULL, &env);
    wsap_key_match match;
    assert(wsap_keymap_resolve(ide->keymap, NULL, 0, &(wsap_keystroke){.key_kind = WSAP_KEY_F5},
                               &env, &match, NULL, 0, NULL) == WSAP_KEY_MATCH);
    assert(match.action_id == WSAP_ACT_DEBUGGER_CONTINUE);
    assert(wsap_ide_active_tab(ide) == source && source->editor->debug_line == 4);
#ifndef _WIN32
    assert(wsap_dispatch_action(ide, WSAP_ACT_PYTHON_RUN_TESTS_IN_FILE, NULL));
    assert(ide->tests && ide->tests->io);
    check_test_descriptor(ide, true);
    for (unsigned i = 0; ide->tests->io; ++i) tick(ide, i);
    assert(ide->tests->passed == 1 && wsap_dap_get_state(ide->dap) == WSAP_DAP_STOPPED);
    wsap_python_clear_tests(ide);
#endif
    int64_t parent = wsap_dap_variables_ref(ide->dap);
    ide->var_selected = find_variable(ide, "items");
    assert(wsap_dispatch_action(ide, WSAP_ACT_VARIABLE_LIST_EXPAND_SELECTED_ENTRY, NULL));
    assert(wsap_dap_variables_ref(ide->dap) != parent);
    for (unsigned i = 0; find_variable(ide, "0") == SIZE_MAX; ++i) tick(ide, i);
    assert(wsap_dispatch_action(ide, WSAP_ACT_VARIABLE_LIST_COLLAPSE_SELECTED_ENTRY, NULL));
    assert(wsap_dap_variables_ref(ide->dap) == parent);
    for (unsigned i = 0; find_variable(ide, "items") == SIZE_MAX; ++i) tick(ide, i);
    assert(wsap_dispatch_action(ide, WSAP_ACT_DEBUGGER_CONTINUE, NULL));
    for (unsigned i = 0; wsap_dap_get_state(ide->dap) != WSAP_DAP_EXITED; ++i) tick(ide, i);
    assert(!source->editor->debug_line && !wsap_dap_exit_code(ide->dap));
}

static void test_runner(wsap_ide *ide, const char *root, const char *other)
{
    char path[PATH_MAX];
    test_path_join(path, sizeof(path), root, "test_boxes.py");
    test_write_string(path, "import pytest\n"
        "@pytest.mark.parametrize('n', [1, 2])\n"
        "def test_boxes(n):\n"
        "    assert n == 2\n"
        "def test_other(): pass\n");
    wsap_tab *tab = wsap_ide_open_file(ide, path, 4, 1);
    assert(tab && wsap_editor_view_cursor_line(tab->editor) == 3);
    tab->disk_conflict = true;
    assert(wsap_dispatch_action(ide, WSAP_ACT_PYTHON_RUN_TEST_AT_CURSOR, NULL));
    assert(!ide->tests);
    tab->disk_conflict = false;
    assert(wsap_dispatch_action(ide, WSAP_ACT_PYTHON_RUN_TEST_AT_CURSOR, NULL));
    struct wsap_pytest *run = ide->tests;
    assert(run && run->io && !strcmp(run->root, root));
    assert(ide->dock_active_panel[WSAP_DOCK_BOTTOM] == WSAP_PANEL_TESTS);
    check_test_descriptor(ide, false);
    assert(wsap_dispatch_action(ide, WSAP_ACT_PYTHON_RUN_TESTS_IN_FILE, NULL));
    assert(ide->tests == run);
    for (unsigned j = 0; run->io; ++j) tick(ide, j);
    assert(run->failed == 1 && run->passed == 1 && !run->message[0]);
    assert(ide->test_selected == 0 && !ide->tests_dirty);
    assert(wsap_dispatch_action(ide, WSAP_ACT_PYTHON_RUN_TESTS_IN_FILE, NULL));
    for (unsigned j = 0; ide->tests->io; ++j) tick(ide, j);
    assert(ide->tests->count == 3 && ide->tests->failed == 1);

    assert(wsap_ide_open_file(ide, other, 1, 1));
    assert(wsap_dispatch_action(ide, WSAP_ACT_PYTHON_RERUN_FAILED_TESTS, NULL));
    assert(ide->tests->io && !strcmp(ide->tests->path, path));
    for (unsigned j = 0; ide->tests->io; ++j) tick(ide, j);
    assert(ide->tests->count == 1 && ide->tests->failed == 1);
    assert(strstr(ide->tests->items[0].id, "[1]"));
    assert(wsap_dispatch_action(ide, WSAP_ACT_PYTHON_RERUN_FAILED_TESTS, NULL));
    assert(wsap_dispatch_action(ide, WSAP_ACT_PYTHON_STOP_TESTS, NULL));
    assert(!ide->tests->io && ide->tests->canceled && !ide->tests_dirty);
}

static void wait_tests(wsap_ide *ide)
{
    assert(ide->tests && ide->tests->io);
    for (unsigned j = 0; ide->tests->io; ++j) tick(ide, j);
}

static void test_discovery(wsap_ide *ide, const char *root, const char *other)
{
    char config[PATH_MAX], suite[PATH_MAX], path[PATH_MAX], marker[PATH_MAX];
    test_path_join(config, sizeof(config), root, "pytest.ini");
    test_path_join(suite, sizeof(suite), root, "generated");
    test_mkdir_p(suite);
    test_path_join(path, sizeof(path), suite, "test_rates.py");
    test_path_join(marker, sizeof(marker), root, "checked-rate");
    test_write_string(config, "[pytest]\ntestpaths = generated\n");
    test_write_string(path,
        "from pathlib import Path\n"
        "import pytest\n"
        "@pytest.mark.parametrize('n', [1, 2], ids=['first', 'two :: words'])\n"
        "def test_rate(n):\n"
        "    with Path('checked-rate').open('a') as log:\n"
        "        print(n, file=log)\n"
        "    assert n == 2\n"
        "def test_single():\n"
        "    Path('checked-rate').write_text('single')\n");
    wsap_python_clear_tests(ide);
    /* Python can stop twice on a with statement as the context manager exits. */
    wsap_tab *tab = wsap_ide_open_file(ide, path, 6, 1);
    assert(tab && wsap_dispatch_action(ide, WSAP_ACT_EDITOR_TOGGLE_BREAKPOINT, NULL));
    assert(wsap_dispatch_action(ide, WSAP_ACT_PYTHON_SHOW_TESTS, NULL));
    wait_tests(ide);
    struct wsap_pytest *run = ide->tests;
    assert(run->discovery && run->count == 3 && !run->path && !strcmp(wsap_pytest_path(run, 1), path));
    assert(!run->failed && !run->passed && access(marker, F_OK) != 0);
    assert(wsap_dispatch_action(ide, WSAP_ACT_PYTHON_SHOW_TESTS, NULL) && ide->tests == run && !run->io);
    ide->test_selected = 1;
    tab->disk_conflict = true;
    assert(wsap_dispatch_action(ide, WSAP_ACT_PYTHON_RUN_SELECTED_TEST, NULL));
    assert(wsap_dispatch_action(ide, WSAP_ACT_PYTHON_DEBUG_SELECTED_TEST, NULL));
    assert(!run->io && wsap_dap_get_state(ide->dap) == WSAP_DAP_EXITED);
    tab->disk_conflict = false;
    assert(wsap_ide_open_file(ide, other, 1, 1));
    assert(wsap_dispatch_action(ide, WSAP_ACT_PYTHON_RUN_SELECTED_TEST, NULL));
    wait_tests(ide);
    assert(ide->tests == run && run->count == 3 && run->passed == 1 && !run->failed);
    assert(run->items[1].status == WSAP_TEST_PASSED && run->items[0].status == WSAP_TEST_DISCOVERED);
    assert(remove(marker) == 0);
    assert(wsap_dispatch_action(ide, WSAP_ACT_PYTHON_DEBUG_SELECTED_TEST, NULL));
    assert(wsap_dap_get_state(ide->dap) == WSAP_DAP_STARTING);
    const wsap_dap_config *launch = wsap_dap_direct_launch(ide->dap);
    assert(launch && !strcmp(launch->cwd, root) && !strcmp(launch->label, run->items[1].id));
    assert(!strcmp(launch->program, path) && strstr(launch->label, "[two :: words]"));
    for (unsigned i = 0; find_variable(ide, "n") == SIZE_MAX; ++i) tick(ide, i);
    size_t count;
    const wsap_dap_variable *vars = wsap_dap_variables(ide->dap, &count);
    assert(!strcmp(vars[find_variable(ide, "n")].value, "2"));
    assert(wsap_ide_active_tab(ide) == tab && tab->editor->debug_line == 6);
    assert(wsap_dispatch_action(ide, WSAP_ACT_PYTHON_DEBUG_SELECTED_TEST, NULL));
    assert(wsap_dap_get_state(ide->dap) == WSAP_DAP_STOPPED);
    assert(wsap_dispatch_action(ide, WSAP_ACT_DEBUGGER_CONTINUE, NULL));
    for (unsigned i = 0; wsap_dap_get_state(ide->dap) != WSAP_DAP_EXITED; ++i) tick(ide, i);
    assert(wsap_dap_exit_code(ide->dap) == 0);
    FILE *log = fopen(marker, "r");
    char text[64];
    assert(log && fgets(text, sizeof(text), log) && !strcmp(text, "2\n") && fgetc(log) == EOF);
    fclose(log);
    assert(remove(marker) == 0);

    assert(wsap_ide_open_file(ide, path, 3, 1));
    assert(wsap_dispatch_action(ide, WSAP_ACT_PYTHON_DEBUG_TEST_AT_CURSOR, NULL));
    wait_tests(ide);
    assert(ide->tests->discovery && ide->tests->count == 2 && ide->test_selected == 0);
    assert(!strcmp(ide->tests->items[1].params, "n=2"));
    assert(wsap_dap_get_state(ide->dap) == WSAP_DAP_EXITED && access(marker, F_OK) != 0);

    assert(wsap_ide_open_file(ide, path, 9, 1));
    assert(wsap_dispatch_action(ide, WSAP_ACT_PYTHON_DEBUG_TEST_AT_CURSOR, NULL));
    assert(wsap_ide_open_file(ide, other, 1, 1));
    wait_tests(ide);
    assert(ide->tests->count == 1 && wsap_dap_get_state(ide->dap) == WSAP_DAP_EXITED);
    assert(access(marker, F_OK) != 0);
    assert(wsap_ide_open_file(ide, path, 9, 1));
    assert(wsap_dispatch_action(ide, WSAP_ACT_PYTHON_DEBUG_TEST_AT_CURSOR, NULL));
    wait_tests(ide);
    assert(wsap_dap_get_state(ide->dap) == WSAP_DAP_STARTING);
    for (unsigned i = 0; wsap_dap_get_state(ide->dap) != WSAP_DAP_EXITED; ++i) tick(ide, i);
    assert(!wsap_dap_exit_code(ide->dap) && remove(marker) == 0);
    assert(wsap_dispatch_action(ide, WSAP_ACT_PYTHON_DISCOVER_TESTS, NULL));
    wait_tests(ide);
    assert(ide->tests->count == 3 && !ide->tests->path && access(marker, F_OK) != 0);
}

static void run_script(wsap_ide *ide, const char *root)
{
    char path[PATH_MAX];
    test_path_join(path, sizeof(path), root, "output & %TERM%.py");
    test_write_string(path,
        "import os, sys\n"
        "from pathlib import Path\n"
        "root = Path.cwd()\n"
        "assert Path(__file__).parent == root\n"
        "assert Path(sys.prefix) == Path(os.environ['VIRTUAL_ENV'])\n"
        "assert Path(sys.executable).parent.parent == Path(sys.prefix)\n"
        "(root/'checked').write_text('ok')\n");
    wsap_tab *tab = wsap_ide_open_file(ide, path, 1, 1);
    assert(tab && wsap_settings_is_path_trusted(&ide->settings, root));
    assert(wsap_ide_active_python_venv(ide) && !ide->lsp);
    size_t previous = ide->dock_term_count;
    for (int run = 0; run < 2; ++run) {
        assert(wsap_dispatch_action(ide, WSAP_ACT_PYTHON_RUN_FILE, NULL));
        assert(ide->dock_term_count == previous + 1);
        wsap_dock_terminal *slot = &ide->dock_terms[ide->dock_term_active];
        assert(slot->term && slot->run_source_tab == tab->id);
        for (unsigned i = 0; !slot->term->exited; ++i) {
            wsap_term_pump(slot->term);
            tick(ide, i);
        }
        assert(!slot->term->exit_status);
        test_path_join(path, sizeof(path), root, "checked");
        assert(remove(path) == 0);
    }
}

int main(void)
{
    char root[PATH_MAX];
    test_temp_dir_create(root, sizeof(root), "python");
    test_env_isolate(root);
    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    ide.settings.lsp_enabled = false;
    char a[PATH_MAX], b[PATH_MAX], path[PATH_MAX];
    test_path_join(a, sizeof(a), root, "First Project");
    test_path_join(b, sizeof(b), root, "Second Project");
    test_mkdir_p(a);
    test_mkdir_p(b);
    wsap_ide_open_folder(&ide, a);
    wsap_ide_open_folder(&ide, b);
    test_debugger(&ide, a);
    const char *python = getenv("WSAP_TEST_PYTHON");
    if (python && *python) {
        char *venv = wsap_python_normalize_venv(python);
        if (venv) {
            wsap_ide_set_python_venv(&ide, venv);
            assert(!strcmp(wsap_ide_active_python_venv(&ide), venv));
            assert(!strcmp(wsap_ide_python_root(&ide), a));
            test_path_join(path, sizeof(path), b, "other.py");
            test_write_string(path, "x = 1\\n");
            assert(wsap_ide_open_file(&ide, path, 1, 1));
            assert(!strcmp(wsap_ide_python_root(&ide), b));
            assert(!wsap_settings_python_venv(&ide.settings, b));
            assert(!strcmp(wsap_settings_python_venv(&ide.settings, a), venv));
            assert(!ide.lsp);
            test_runner(&ide, a, path);
            test_discovery(&ide, a, path);
            run_script(&ide, a);
            test_run_tool(b, (const char *const[]){python, "-m", "venv", "--without-pip", ".venv", NULL});
            assert(wsap_settings_add_trusted_path(&ide.settings, b));
            run_script(&ide, b);
            assert(strstr(wsap_ide_active_python_venv(&ide), "Second Project/.venv"));
            free(venv);
        }
    }
    wsap_ide_destroy(&ide);
    test_temp_dir_remove(root);
    return 0;
}
