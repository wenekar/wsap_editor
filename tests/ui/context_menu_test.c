#define _POSIX_C_SOURCE 200809L
#ifdef NDEBUG
#undef NDEBUG
#endif

#include <wui_tk/font.h>
#include <wui_tk/host_yasl.h>
#include <wui_tk/scene.h>
#include <wui_tk/view.h>
#include <yasl/yasl.h>

#include "ui/panels.h"
#include "ui/workspace.h"
#include "../test_support.h"
#include "../test_tool.h"

int main(void)
{
    const char *live = getenv("WSAP_TEST_LIVE_WINDOW");
    const char *wl = getenv("WAYLAND_DISPLAY");
    if (!live || strcmp(live, "1") || !wl || !*wl) {
        puts("SKIP: inline menu needs Wayland and WSAP_TEST_LIVE_WINDOW=1");
        return 77;
    }

    char root[PATH_MAX], repo[PATH_MAX], md_path[PATH_MAX];
    test_temp_dir_create(root, sizeof(root), "inline-menu");
    test_env_isolate(root);
    test_path_join(repo, sizeof(repo), root, "ctx_repo");
    test_mkdir_p(repo);
    test_path_join(md_path, sizeof(md_path), repo, "notes.md");
    test_write_string(md_path, "# Title\n\nBody text.\n");
#ifdef WSAP_HAS_LIBGIT2
    test_git_init(repo);
    test_run_tool(repo, (const char *const[]){ "git", "add", "notes.md", NULL });
    test_run_tool(repo, (const char *const[]){ "git", "commit", "-m", "initial", NULL });
#endif

    yasl_loop *loop = yasl_loop_create();
    assert(loop != NULL);
    wui_tk_font_session *fonts = NULL;
    assert(wui_tk_font_new_session(&fonts) == WUI_TK_OK);
    wui_tk_yasl_config cfg = { .size = { 960, 640 }, .font_size = 12 };
    wui_tk_yasl_host host;
    wui_tk_yasl_host_init(&host, loop, &cfg, NULL);
    wui_tk_yasl_host_set_fonts(&host, fonts);

    wsap_ide ide;
    assert(wsap_ide_init(&ide, false));
    ide.loop = loop;
    ide.host = &host;
    ide.fonts = fonts;
    ide.settings.lsp_enabled = false;
    wsap_ide_build_ui(&ide);

    wui_tk_yasl_window *win = wui_tk_yasl_window_open(&host, &(wui_tk_yasl_open_spec){
        .title = "ctx-menu-test",
        .size = { 960, 640 },
        .windowed = true,
        .client_decorations = true,
    });
    assert(win != NULL);
    ide.window = win;
    assert(wui_tk_yasl_ui_mount(win, &(wui_tk_yasl_ui_spec){
        .name = "wsap_editor_ctx_test",
        .root = ide.ui_root,
        .content = &ide,
        .ui_font_size = 12,
    }));
    wsap_ide_apply_theme(&ide, ide.settings.theme_name);
    wsap_ide_open_folder(&ide, repo);
    assert(wsap_ide_open_file(&ide, md_path, 1, 1) != NULL);

    wui_tk_surface *surf = wui_tk_yasl_ui_surface(win);
    assert(surf != NULL);
    wui_tk_surface_resize(surf, (wui_tk_vec2i){ 960, 640 });
    wui_tk_surface_prepare(surf);
    wsap_panels_open_editor_context_menu(&ide, (wui_tk_vec2i){ 120, 120 });
    /* Without an input serial the client must keep the menu on the main surface. */
    assert(wui_tk_yasl_menu_is_open(win));
    assert(!wui_tk_yasl_window_has_popup(win));
    assert(wui_tk_yasl_ui_key_surface(win) == surf);
    wui_tk_surface_prepare(surf);

    wui_tk_scene scene = {0};
    assert(wui_tk_surface_build_scene(surf, &scene) == WUI_TK_OK);
    static const char *const expected[] = {
        "Cut", "Copy", "Paste", "Select All",
        "Go to Definition", "References", "Rename", "Code Actions",
        "Format Document", "Toggle Comment", "Toggle Breakpoint",
        "Edit Breakpoint Condition", "Edit Log Breakpoint",
        "Toggle Fold", "Toggle Inline Blame",
#ifdef WSAP_HAS_LIBGIT2
        "Open Line Commit", "Show File History",
#endif
        "Copy File Location",
        "Open Preview",
    };
    const size_t n_expected = sizeof(expected) / sizeof(expected[0]);
    size_t matched = 0u;
    for (uint32_t i = 0u; i < scene.op_count && matched < n_expected; i++) {
        const wui_tk_scene_op *op = &scene.ops[i];
        if (op->kind != WUI_TK_OP_TEXT_RUN) continue;
        wui_tk_str txt = wui_tk_scene_op_text(&scene, op);
        const char *want = expected[matched];
        if (txt.data && txt.len == strlen(want) && memcmp(txt.data, want, txt.len) == 0) {
            matched++;
        }
    }
    wui_tk_scene_destroy(&scene);
    assert(matched == n_expected);
    wui_tk_yasl_menu_close(win);

    wui_tk_yasl_host_destroy(&host);
    ide.window = NULL;
    wsap_ide_destroy(&ide);
    wui_tk_font_done_session(fonts);
    yasl_loop_destroy(loop);
    test_temp_dir_remove(root);
    puts("ui_context_menu_test: PASS (inline menu labels)");
    return 0;
}
