#define _POSIX_C_SOURCE 200809L
#ifdef NDEBUG
#undef NDEBUG
#endif

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>

#include "ide/actions.h"
#include "ide/keymap.h"
#include "../test_support.h"

static wsap_action_id vim_binding(const wsap_keymap *km, const char *focus, const char *mode, const char *keys)
{
    const char *flags[] = { "Workspace", "Pane", focus, mode };
    wsap_context_env env = { .flags = flags, .flag_count = mode ? 4 : 3, .enclosing_flag = "Pane" };
    wsap_keystroke stroke;
    wsap_key_match match;
    assert(wsap_keystroke_parse(keys, &stroke));
    wsap_key_match_result result = wsap_keymap_resolve(km, NULL, 0, &stroke, &env, &match, NULL, 0, NULL);
    assert(result != WSAP_KEY_PENDING);
    return result == WSAP_KEY_MATCH ? match.action_id : WSAP_ACT_NONE;
}

static wsap_action_id pane_binding(const wsap_keymap *km, const char *focus, const char *keys)
{
    return vim_binding(km, focus, NULL, keys);
}

int main(void)
{
    char root[PATH_MAX];
    test_temp_dir_create(root, sizeof(root), "action-coverage");
    test_env_isolate(root);

    size_t act_count = wsap_action_count();
    assert(act_count == 561u);
    assert(wsap_action_find("python::DiscoverTests") == WSAP_ACT_PYTHON_DISCOVER_TESTS);
    assert(wsap_action_find("python::DebugTestAtCursor") == WSAP_ACT_PYTHON_DEBUG_TEST_AT_CURSOR);
    assert(wsap_action_find("python::RunSelectedTest") == WSAP_ACT_PYTHON_RUN_SELECTED_TEST);
    assert(wsap_action_find("python::DebugSelectedTest") == WSAP_ACT_PYTHON_DEBUG_SELECTED_TEST);
    const wsap_action_info *all = wsap_action_all();
    for (size_t i = 0u; i < act_count; i++) {
        assert(all[i].id > WSAP_ACT_NONE && all[i].id < WSAP_ACT_COUNT);
        assert(all[i].name && all[i].name[0]);
        assert(all[i].label && all[i].label[0]);
        assert(all[i].ns && all[i].ns[0]);
        assert(wsap_action_find(all[i].name) == all[i].id);
        assert(wsap_action_get(all[i].id) == &all[i]);
    }

    size_t excl_count = wsap_action_excluded_count();
    assert(excl_count == 93u);
    const char *const *excl = wsap_action_excluded_names();
    for (size_t i = 0u; i < excl_count; i++) {
        assert(excl[i] && excl[i][0]);
        assert(wsap_action_is_excluded(excl[i]));
        assert(wsap_action_find(excl[i]) == WSAP_ACT_NONE);
    }

    enum { LINUX_KEYS, MAC_KEYS, WINDOWS_KEYS };
    static const char *const FILES[] = {
        [LINUX_KEYS] = WSAP_EDITOR_DEV_ASSETS_DIR "/keymaps/default-linux.json",
        [MAC_KEYS] = WSAP_EDITOR_DEV_ASSETS_DIR "/keymaps/default-macos.json",
        [WINDOWS_KEYS] = WSAP_EDITOR_DEV_ASSETS_DIR "/keymaps/default-windows.json",
    };

    for (size_t i = 0u; i < sizeof(FILES) / sizeof(FILES[0]); i++) {
        wsap_keymap *km = wsap_keymap_create();
        assert(km != NULL);
        char err[256] = { 0 };
        bool loaded = wsap_keymap_load_file(km, FILES[i], false, err, sizeof(err));
        if (!loaded) {
            fprintf(stderr, "Failed to load %s: %s\n", FILES[i], err);
        }
        assert(loaded);
        if (wsap_keymap_parse_errors(km) != 0u) {
            fprintf(stderr, "%s had %zu parse errors (last: %s)\n",
                    FILES[i], wsap_keymap_parse_errors(km), err);
        }
        assert(wsap_keymap_parse_errors(km) == 0u);
        size_t unk = wsap_keymap_unknown_count(km);
        for (size_t u = 0u; u < unk; u++) {
            fprintf(stderr, "%s unknown action: %s\n", FILES[i], wsap_keymap_unknown_name(km, u));
        }
        assert(unk == 0u);
        assert(pane_binding(km, "Editor", i == MAC_KEYS ? "ctrl--" : "alt-left") == WSAP_ACT_PANE_GO_BACK);
        assert(pane_binding(km, "Editor", i == MAC_KEYS ? "ctrl-_" : "alt-right") == WSAP_ACT_PANE_GO_FORWARD);
        if (i == LINUX_KEYS) {
            assert(pane_binding(km, "Editor", "ctrl-alt--") == WSAP_ACT_WORKSPACE_DECREASE_ACTIVE_DOCK_SIZE);
            assert(pane_binding(km, "Editor", "ctrl-alt-_") == WSAP_ACT_WORKSPACE_DECREASE_OPEN_DOCKS_SIZE);
            assert(pane_binding(km, "Terminal", "alt-left") == WSAP_ACT_NONE);
            assert(pane_binding(km, "Terminal", "alt-right") == WSAP_ACT_NONE);
        }
        assert(wsap_keymap_load_file(km, WSAP_EDITOR_DEV_ASSETS_DIR "/keymaps/editor-shortcuts.json",
                                     false, err, sizeof(err)));
        assert(pane_binding(km, "TestFilter", "secondary-enter") == WSAP_ACT_PYTHON_RUN_SELECTED_TEST);
        assert(pane_binding(km, "DebugPanel", "secondary-enter") != WSAP_ACT_PYTHON_RUN_SELECTED_TEST);
        static const char *const lists[] = { "HistoryList", "ChangesList", "GitGraph", "ProjectSearchResults" };
        for (size_t list = 0; list < sizeof(lists) / sizeof(lists[0]); ++list) {
            assert(vim_binding(km, lists[list], "vim_mode", "ctrl-o") == WSAP_ACT_PANE_GO_BACK);
            assert(vim_binding(km, lists[list], "vim_mode", "ctrl-i") == WSAP_ACT_PANE_GO_FORWARD);
            assert(pane_binding(km, lists[list], "ctrl-o") != WSAP_ACT_PANE_GO_BACK);
        }
        printf("%s: bindings=%zu skipped_excluded=%zu\n",
               FILES[i], wsap_keymap_count(km), wsap_keymap_skipped_excluded_count(km));
        wsap_keymap_destroy(km);
    }

    test_temp_dir_remove(root);
    printf("action_coverage_test: PASS (actions=%zu, excluded=%zu)\n", act_count, excl_count);
    return 0;
}
