#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE
#ifdef NDEBUG
#undef NDEBUG
#endif

#include <assert.h>
#include <fcntl.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include "../test_tool.h"
#include <unistd.h>

#include <wui_tk/dpi.h>
#include <wui_tk/font.h>
#include <wui_tk/scene.h>
#include <wui_tk/view.h>
#include <wui_tk/widgets.h>

#include "editor/annotations.h"
#include "editor/syntax.h"
#include "ide/python/pytest.h"
#include "ide/python/python.h"
#include "ui/dispatch.h"
#include "ui/dnd.h"
#include "ui/docking/docking.h"
#include "ui/font/picker.h"
#include "ui/git/history.h"
#include "ui/modals.h"
#include "ui/panels.h"
#include "ui/scrollbar.h"
#include "ui/workspace.h"
#include "../test_support.h"

static bool widget_text_contains(const wui_tk_widget *widget, const char *needle)
{
    wui_tk_str text = wui_tk_widget_text(widget);
    if (!text.data || !needle || !needle[0]) {
        return false;
    }
    size_t nlen = strlen(needle);
    if (nlen > text.len) {
        return false;
    }
    for (size_t i = 0u; i + nlen <= text.len; i++) {
        if (memcmp(text.data + i, needle, nlen) == 0) {
            return true;
        }
    }
    return false;
}

static wui_tk_widget *find_widget_containing(wui_tk_widget *root, const char *needle)
{
    if (!root) {
        return NULL;
    }
    if (widget_text_contains(root, needle)) {
        return root;
    }
    for (wui_tk_widget *child = root->first_child; child; child = child->next_sibling) {
        wui_tk_widget *hit = find_widget_containing(child, needle);
        if (hit) {
            return hit;
        }
    }
    return NULL;
}

static wui_tk_widget *find_widget_with_tooltip(wui_tk_widget *root, const char *tooltip)
{
    if (!root) {
        return NULL;
    }
    const char *text = wui_tk_widget_tooltip(root);
    if (text && strcmp(text, tooltip) == 0) {
        return root;
    }
    for (wui_tk_widget *child = root->first_child; child; child = child->next_sibling) {
        wui_tk_widget *hit = find_widget_with_tooltip(child, tooltip);
        if (hit) {
            return hit;
        }
    }
    return NULL;
}

static wui_tk_widget *find_toggle_by_id(wui_tk_widget *root, const char *builtin_class,
                                        uintptr_t id)
{
    if (!root) {
        return NULL;
    }
    if (root->ops && root->ops->name && strcmp(root->ops->name, "toggle") == 0 &&
        root->impl.builtin_class && strcmp(root->impl.builtin_class, builtin_class) == 0 &&
        (uintptr_t)root->userdata == id) {
        return root;
    }
    for (wui_tk_widget *child = root->first_child; child; child = child->next_sibling) {
        wui_tk_widget *hit = find_toggle_by_id(child, builtin_class, id);
        if (hit) {
            return hit;
        }
    }
    return NULL;
}

static wui_tk_widget *make_left_dock(wsap_ide *ide, wsap_dock_panel_id panel)
{
    ide->dock_left_body = wui_tk_column_new(NULL);
    assert(ide->dock_left_body != NULL);
    wui_tk_widget_set_class(ide->dock_left_body, "ide-pane-content");
    ide->settings.left_dock_open = true;
    ide->dock_active_panel[WSAP_DOCK_LEFT] = panel;
    wsap_panels_rebuild_left(ide);
    return ide->dock_left_body;
}

static void destroy_ide(wsap_ide *ide, wui_tk_widget *fake_dock)
{
    if (fake_dock) {
        wui_tk_widget_destroy(fake_dock);
        ide->dock_left_body = NULL;
        ide->dock_left_list = NULL;
    }
    wsap_panels_cleanup(ide);
    wsap_ide_destroy(ide);
}

static void test_diagnostic_copy(const char *root)
{
    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    char path[1024];
    test_path_join(path, sizeof(path), root, "report.txt");
    test_write_string(path, "Line\n  error\n");
    wsap_ide_open_folder(&ide, root);
    wsap_tab *tab = wsap_ide_open_file(&ide, path, 2, 4);
    assert(tab && tab->editor);
    const struct editor_diagnostic d = {
        .range = { 7, 5 }, .message = "Unexpected value\n  expected an integer",
        .source = "fixture", .code = "123",
    };
    assert(editor_diagnostics_add(tab->editor->diagnostics, &d));
    assert(wsap_dispatch_action(&ide, WSAP_ACT_EDITOR_COPY_DIAGNOSTIC_MESSAGE, NULL));
    assert(!strcmp(ide.toast_text, d.message));
    assert(wsap_dispatch_action(&ide, WSAP_ACT_EDITOR_COPY_DIAGNOSTIC_LOCATION, NULL));
    assert(!strcmp(ide.toast_text, "report.txt:2:3"));
    assert(wsap_ide_jump_to(&ide, 1, 1));
    assert(wsap_dispatch_action(&ide, WSAP_ACT_EDITOR_COPY_DIAGNOSTIC_MESSAGE, NULL));
    assert(!strcmp(ide.toast_text, "No diagnostic at the cursor"));

    editor_diagnostics_clear(tab->editor->diagnostics);
    const struct editor_diagnostic earlier = { .range = { 0, 1 }, .message = "Earlier problem" };
    for (size_t i = 0; i < 18; ++i)
        assert(editor_diagnostics_add(tab->editor->diagnostics, &earlier));
    assert(editor_diagnostics_add(tab->editor->diagnostics, &d));
    ide.dock_panel_count[WSAP_DOCK_LEFT] = 2;
    ide.dock_panels[WSAP_DOCK_LEFT][0] = WSAP_PANEL_PROBLEMS;
    ide.dock_panels[WSAP_DOCK_LEFT][1] = WSAP_PANEL_DIAGNOSTICS;
    wui_tk_widget *body = make_left_dock(&ide, WSAP_PANEL_PROBLEMS);
    wui_tk_widget *list = body->last_child->first_child;
    assert(list && !strcmp(list->ops->name, "wsap_problems_list_view"));
    wui_tk_css_sheet sheet = { 0 };
    assert(wsap_theme_build_css(ide.theme, "sans-serif", 16, &sheet));
    wui_tk_surface surface;
    wui_tk_surface_init(&surface, NULL, NULL);
    wui_tk_surface_set_sheet(&surface, &sheet);
    assert(wui_tk_surface_set_root(&surface, body));
    wui_tk_ui_event press = wui_tk_ui_event_pointer((wui_tk_pointer_event){
        .kind = WUI_TK_POINTER_PRESS, .button = WUI_TK_POINTER_BUTTON_SECONDARY,
    }, 1);
    for (int scale = 1; scale <= 2; ++scale) {
        wui_tk_surface_set_scale(&surface, (wui_tk_css_scale_ctx){ .dpi_scale = (float)scale });
        wui_tk_surface_resize(&surface, wui_tk_vec2i_make(300 * scale, 200 * scale));
        wui_tk_surface_prepare(&surface);
        assert(list->bounds.width == body->bounds.width);
        assert(wui_tk_widget_set_scroll_offset(list, (wui_tk_vec2i){ 0, INT32_MAX }) == WUI_TK_OK);
        assert(wui_tk_widget_scroll_offset(list).y > list->bounds.height);
        press.data.pointer.pos = wui_tk_vec2i_make(list->bounds.x + 10 * scale,
                                                    wui_tk_rect2i_end(list->bounds).y);
        assert(!wui_tk_widget_event(list, &press));
        assert(!strcmp(ide.toast_text, scale == 1 ? "No diagnostic at the cursor" : "report.txt:2:3"));
        press.data.pointer.pos.y -= 12 * scale;
        assert(wui_tk_surface_dispatch(&surface, &press));
        if (scale == 1) {
            assert(wsap_panels_invoke_menu(&ide, WSAP_ACT_EDITOR_COPY_DIAGNOSTIC_LOCATION));
            assert(!strcmp(ide.toast_text, "report.txt:2:3"));
        }
    }
    assert(wui_tk_surface_set_root(&surface, NULL));
    editor_diagnostics_clear(tab->editor->diagnostics);
    wsap_panels_rebuild_left(&ide);
    assert(wsap_panels_invoke_menu(&ide, WSAP_ACT_EDITOR_COPY_DIAGNOSTIC_MESSAGE));
    assert(!strcmp(ide.toast_text, d.message));

    assert(editor_diagnostics_add(tab->editor->diagnostics, &d));
    ide.dock_active_panel[WSAP_DOCK_LEFT] = WSAP_PANEL_DIAGNOSTICS;
    wsap_panels_rebuild_left(&ide);
    wui_tk_widget *card = find_widget_containing(body, "Unexpected value")->parent;
    card->bounds = wui_tk_rect2i_make(0, 0, 240, 100);
    press.data.pointer.pos = wui_tk_vec2i_make(5, 5);
    assert(wui_tk_widget_event(card, &press));
    assert(wsap_panels_invoke_menu(&ide, WSAP_ACT_EDITOR_COPY_DIAGNOSTIC_LOCATION));
    assert(!strcmp(ide.toast_text, "report.txt:2:3"));

    wui_tk_widget *view = wsap_panels_build_diagnostics_view(&ide);
    card = find_widget_containing(view, "Unexpected value")->parent;
    assert(wui_tk_surface_set_root(&surface, view));
    for (int scale = 1; scale <= 2; ++scale) {
        wui_tk_surface_set_scale(&surface, (wui_tk_css_scale_ctx){ .dpi_scale = (float)scale });
        wui_tk_surface_resize(&surface, wui_tk_vec2i_make(640 * scale, 400 * scale));
        wui_tk_rect2i header = view->first_child->bounds;
        assert(header.width == view->bounds.width);
        assert(wui_tk_rect2i_end(header).y <= card->bounds.y);
        assert(card->bounds.width == header.width && card->bounds.height > 0);
    }
    press.data.pointer.pos = wui_tk_vec2i_make(card->bounds.x + 5, card->bounds.y + 5);
    assert(wui_tk_widget_event(card, &press));
    assert(wui_tk_surface_set_root(&surface, NULL));
    assert(wui_tk_surface_finish(&surface));
    wui_tk_css_sheet_destroy(&sheet);
    wui_tk_widget_destroy(view);
    assert(wsap_panels_invoke_menu(&ide, WSAP_ACT_EDITOR_COPY_DIAGNOSTIC_MESSAGE));
    assert(!strcmp(ide.toast_text, d.message));
    assert(wsap_editor_view_caret_offset(tab->editor) == 0);
    destroy_ide(&ide, body);
}

static void test_search_list_direct_scroll(void)
{
    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    ide.project_hits = calloc(1, sizeof(*ide.project_hits));
    assert(ide.project_hits);
    ide.project_hits[0].path = strdup("file.c");
    ide.project_hit_count = 1;
    wui_tk_widget *body = make_left_dock(&ide, WSAP_PANEL_SEARCH);
    wui_tk_widget *list = ide.dock_left_list;
    assert(list);
    list->bounds = wui_tk_rect2i_make(0, 0, 160, 60);
    wui_tk_ui_event ev = wui_tk_ui_event_pointer((wui_tk_pointer_event){
        .kind = WUI_TK_POINTER_SCROLL, .pos = {5, 5}, .scroll_y = -0.5f,
    }, 1);
    assert(wui_tk_widget_event(list, &ev));
    assert(wui_tk_widget_scroll_offset(list).y == 0);
    assert(wui_tk_widget_event(list, &ev));
    assert(wui_tk_widget_scroll_offset(list).y == 1);
    ev.data.pointer.mods = WUI_TK_UI_MOD_SHIFT;
    ev.data.pointer.scroll_y = -4;
    assert(!wui_tk_widget_event(list, &ev));
    assert(wui_tk_widget_scroll_offset(list).y == 1);
    destroy_ide(&ide, body);
}

#ifdef WSAP_HAS_LIBGIT2
static void init_git_repo(const char *repo)
{
    test_mkdir_p(repo);
    test_git_init(repo);
}
#endif

static void test_floating_tools(void)
{
    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    wsap_ide_build_ui(&ide);
    int home[WSAP_PANEL_COUNT];
    for (int p = 0; p < WSAP_PANEL_COUNT; p++) {
        home[p] = wsap_ide_dock_of_panel(&ide, p);
        assert(wsap_ide_toggle_float(&ide, p, false));
        int slot = wsap_ide_dock_of_panel(&ide, p);
        assert(wsap_is_float(slot) && ide.dock_panel_count[slot] == 1);
        wsap_floating_dock *f = &ide.floating[slot - WSAP_DOCK_COUNT];
        assert(f->home == home[p] && f->root && f->body && f->body->first_child);
        assert(find_widget_with_tooltip(f->body, "Dock Group in Previous Position"));
    }
    assert(!ide.settings.left_dock_open && !ide.settings.right_dock_open &&
           !ide.settings.bottom_dock_open && !ide.top_dock_open);
    for (int p = WSAP_PANEL_COUNT - 1; p >= 0; p--) {
        int slot = wsap_ide_dock_of_panel(&ide, p);
        assert(wsap_is_float(slot));
        /* The native close callback queues the return for the host service step. */
        ide.floating[slot - WSAP_DOCK_COUNT].close_requested = true;
        wsap_ide_service_floats(&ide);
        assert(wsap_ide_dock_of_panel(&ide, p) == home[p]);
        assert(!ide.floating[slot - WSAP_DOCK_COUNT].root);
    }
    assert(ide.dock_panels[WSAP_DOCK_LEFT][0] == WSAP_PANEL_FILES);
    assert(ide.dock_panels[WSAP_DOCK_BOTTOM][1] == WSAP_PANEL_TERMINAL);
    assert(ide.dock_panels[WSAP_DOCK_RIGHT][0] == WSAP_PANEL_DIAGNOSTICS);
    wsap_ide_destroy(&ide);
}

static void test_dock_tab_fade(void)
{
    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    wsap_ide_build_ui(&ide);
    wsap_ide_activate_dock_panel(&ide, WSAP_PANEL_SEARCH);
    wui_tk_widget *body = ide.dock_left_body;
    wui_tk_widget *indicator = wui_tk_widget_child_at(body, 1);
    wui_tk_widget *content = body->last_child;
    assert(indicator && indicator->ops->tick && content != indicator);
    content->bounds = (wui_tk_rect2i){0, 62, 280, 670};
    content->style.opacity = 0.7f;
    content->style.has_flags |= WUI_TK_CSS_HAS_OPACITY;
    assert(indicator->ops->tick(indicator, 20));
    assert(indicator->ops->tick(indicator, 49));
    wui_tk_widget *host = ide.dock_anim_host;
    wui_tk_scene scene = {0};
    wui_tk_paint_context paint = { .scene = &scene, .size = {1200, 732} };
    host->ops->paint_px(host, &paint);
    assert(scene.op_count == 1);
    assert(scene.ops[0].color0.a > 0 && scene.ops[0].color0.a < 192);
    assert(wui_tk_rect2i_eq(scene.ops[0].bounds_px, content->bounds));
    assert(content->style.opacity == 0.7f);
    indicator->ops->tick(indicator, 300);
    host->ops->paint_px(host, &paint);
    assert(scene.op_count == 1 && content->style.opacity == 0.7f);
    wui_tk_scene_destroy(&scene);
    wsap_ide_destroy(&ide);
}

static void test_group_drag_and_guides(void)
{
    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    wsap_ide_build_ui(&ide);
    ide.body->bounds = (wui_tk_rect2i){0, 32, 1200, 700};
    ide.center_area->bounds = (wui_tk_rect2i){280, 32, 920, 700};
    ide.dock_left->bounds = (wui_tk_rect2i){0, 32, 280, 700};
    ide.settings.left_dock_open = true;
    wui_tk_widget_set_hidden(ide.dock_left, false);
    wsap_ide_tick_dock_anims(&ide, 1);
    wui_tk_pointer_event press = {
        .pos = {225, 44}, .kind = WUI_TK_POINTER_PRESS, .button = WUI_TK_POINTER_BUTTON_PRIMARY,
    };
    wui_tk_widget *header = ide.dock_left_body->first_child;
    header->bounds = (wui_tk_rect2i){0, 32, 280, 28};
    wui_tk_ui_event event = wui_tk_ui_event_pointer(press, 10);
    assert(wui_tk_widget_event(header, &event));
    assert(wsap_dnd_active_payload(ide.dnd)->whole_group);
    for (int d = 0; d < WSAP_DOCK_COUNT; d++) {
        for (int outer = 0; outer <= 1; outer++) {
            wui_tk_rect2i tile = wsap_dnd_guide_rect(ide.body->bounds, d, outer, 1);
            wui_tk_vec2i point = {tile.x + tile.width/2, tile.y + tile.height/2};
            assert(wsap_dnd_pointer_move(ide.dnd, point, 20 + 2*d + outer));
            const wsap_dnd_target *target = wsap_dnd_active_target(ide.dnd);
            assert(target && target->kind == WSAP_DND_TARGET_DOCK_HEADER);
            assert(target->dst_dock == d && target->preview_rect.width > 0);
            assert(target->preview_rect.height > 0);
        }
    }
    wsap_dnd_cancel(ide.dnd, 30);
    assert(ide.dock_panel_count[WSAP_DOCK_LEFT] == 5);
    assert(wui_tk_widget_event(header, &event));
    wui_tk_vec2i outside = {1260, 310};
    assert(wsap_dnd_pointer_move(ide.dnd, outside, 50));
    assert(wsap_dnd_active_target(ide.dnd)->kind == WSAP_DND_TARGET_FLOAT);
    assert(wsap_dnd_pointer_release(ide.dnd, outside, 51));
    int slot = wsap_ide_dock_of_panel(&ide, WSAP_PANEL_FILES);
    assert(wsap_is_float(slot) && ide.dock_panel_count[slot] == 5);
    assert(!ide.settings.left_dock_open);
    ide.dock_left_body->style.opacity = 0.65f;
    ide.dock_left_body->style.has_flags |= WUI_TK_CSS_HAS_OPACITY;
    assert(wsap_ide_tick_dock_anims(&ide, 51));
    assert(wsap_ide_tick_dock_anims(&ide, 95));
    assert(ide.dock_anim_progress[WSAP_DOCK_LEFT] > 0 && ide.dock_anim_progress[WSAP_DOCK_LEFT] < 1);
    assert(ide.dock_left_body->style.opacity == 0.65f);
    wui_tk_scene fade = {0};
    wui_tk_paint_context paint = { .scene = &fade, .size = { 1200, 732 } };
    ide.dock_anim_host->ops->paint_px(ide.dock_anim_host, &paint);
    assert(fade.op_count == 1);
    assert(fade.ops[0].color0.a > 0 && fade.ops[0].color0.a < 255);
    assert(wui_tk_rect2i_eq(fade.ops[0].bounds_px, ide.dock_left->bounds));
    wui_tk_scene_destroy(&fade);
    assert(!wsap_ide_tick_dock_anims(&ide, 300));
    assert(ide.dock_left_body->style.opacity == 0.65f);
    assert(wui_tk_widget_is_hidden(ide.dock_left));
    header = wsap_dock_body_for(&ide, slot)->first_child;
    header->bounds = (wui_tk_rect2i){0, 32, 280, 28};
    assert(wui_tk_widget_event(header, &event));
    wui_tk_vec2i top = {620, 45};
    assert(wsap_dnd_pointer_move(ide.dnd, top, 320));
    assert(wsap_dnd_pointer_release(ide.dnd, top, 321));
    wsap_ide_service_floats(&ide);
    assert(ide.top_dock_open && ide.dock_panel_count[WSAP_DOCK_TOP] == 5);
    assert(wsap_ide_tick_dock_anims(&ide, 321));
    assert(wsap_ide_tick_dock_anims(&ide, 373));
    assert(ide.dock_anim_progress[WSAP_DOCK_TOP] > 0 && ide.dock_anim_progress[WSAP_DOCK_TOP] < 1);
    assert(!wsap_ide_tick_dock_anims(&ide, 540));
    assert(!wui_tk_widget_is_hidden(ide.dock_top));

    /* A double click on a tab tears off only that tool. Ctrl suppresses snapping. */
    press.clicks = 2;
    press.mods = WUI_TK_UI_MOD_CTRL;
    event = wui_tk_ui_event_pointer(press, 550);
    ide.dock_top_body->first_child->first_child->bounds = (wui_tk_rect2i){0, 32, 280, 28};
    assert(wui_tk_widget_event(ide.dock_top_body->first_child->first_child, &event));
    slot = wsap_ide_dock_of_panel(&ide, WSAP_PANEL_FILES);
    assert(wsap_is_float(slot) && ide.dock_panel_count[slot] == 1);
    wsap_dock_body_for(&ide, slot)->first_child->bounds = (wui_tk_rect2i){0, 32, 280, 28};
    assert(wui_tk_widget_event(wsap_dock_body_for(&ide, slot)->first_child, &event));
    assert(ide.dock_panel_count[WSAP_DOCK_TOP] == 5);
    press.clicks = 1;
    event = wui_tk_ui_event_pointer(press, 570);
    ide.dock_top_body->first_child->first_child->bounds = (wui_tk_rect2i){0, 32, 280, 28};
    assert(wui_tk_widget_event(ide.dock_top_body->first_child->first_child, &event));
    assert(wsap_dnd_pointer_move(ide.dnd, (wui_tk_vec2i){1195, 420}, 580));
    assert(wsap_dnd_active_target(ide.dnd)->kind == WSAP_DND_TARGET_FLOAT);
    wsap_dnd_cancel(ide.dnd, 590);
    wsap_ide_destroy(&ide);
}

static void test_dock_tabs_svg_icons_tooltips_and_dnd(void)
{
    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    wui_tk_widget *body = make_left_dock(&ide, WSAP_PANEL_FILES);
    wui_tk_widget *hdr = wui_tk_widget_child_at(body, 0u);
    assert(hdr != NULL);
    assert(ide.dock_panel_count[WSAP_DOCK_LEFT] == 5u);

    for (size_t i = 0u; i < ide.dock_panel_count[WSAP_DOCK_LEFT]; i++) {
        wsap_dock_panel_id panel = ide.dock_panels[WSAP_DOCK_LEFT][i];
        const char *title = wsap_dock_panel_title(panel);
        wui_tk_widget *tab = wui_tk_widget_child_at(hdr, i);
        assert(tab != NULL);
        assert(wui_tk_widget_tooltip(tab) != NULL);
        assert(strcmp(wui_tk_widget_tooltip(tab), title) == 0);
        assert(strstr(tab->impl.style_class, "ide-dock-tab") != NULL);
        assert((strstr(tab->impl.style_class, "active") != NULL) == (i == 0u));

        assert(wui_tk_widget_child_count(tab) == 1u);
        wui_tk_widget *icon = wui_tk_widget_child_at(tab, 0u);
        assert(icon != NULL);
        assert(icon->ops && icon->ops->name && strcmp(icon->ops->name, "button") == 0);
        assert(icon->impl.pointer_transparent);
        assert(icon->impl.style_class != NULL);
        assert(strstr(icon->impl.style_class, "ide-dock-tab-icon") != NULL);
        assert((strstr(icon->impl.style_class, "active") != NULL) == (i == 0u));
        assert(wui_tk_widget_text(icon).data != NULL);
        assert(strcmp(wui_tk_widget_text(icon).data, title) == 0);
        assert(wui_tk_widget_tooltip(icon) != NULL);
        assert(strcmp(wui_tk_widget_tooltip(icon), title) == 0);
    }

    wui_tk_widget *bottom = wui_tk_column_new(NULL);
    assert(bottom != NULL);
    ide.dock_bottom_body = bottom;
    ide.settings.bottom_dock_open = true;
    ide.dock_active_panel[WSAP_DOCK_BOTTOM] = WSAP_PANEL_TERMINAL;
    wsap_panels_rebuild_bottom(&ide);
    wui_tk_widget *bottom_hdr = wui_tk_widget_child_at(bottom, 0u);
    assert(bottom_hdr != NULL);
    assert(ide.dock_panel_count[WSAP_DOCK_BOTTOM] == 6u);
    assert(ide.dock_panels[WSAP_DOCK_BOTTOM][5] == WSAP_PANEL_PYTHON);
    assert(ide.dock_panels[WSAP_DOCK_BOTTOM][4] == WSAP_PANEL_TESTS);
    wui_tk_widget *debug_tab = wui_tk_widget_child_at(bottom_hdr, 2u);
    assert(debug_tab != NULL);
    assert(strcmp(wui_tk_widget_tooltip(debug_tab), "Debug") == 0);
    assert(wui_tk_widget_child_count(debug_tab) == 1u);
    wui_tk_widget *debug_icon = wui_tk_widget_child_at(debug_tab, 0u);
    assert(debug_icon != NULL && debug_icon->impl.pointer_transparent);
    assert(strstr(debug_icon->impl.style_class, "ide-dock-tab-icon") != NULL);
    assert(strstr(debug_icon->impl.style_class, "active") == NULL);
    wui_tk_widget *term_tab = wui_tk_widget_child_at(bottom_hdr, 1u);
    assert(term_tab != NULL && strstr(term_tab->impl.style_class, "active") != NULL);
    wui_tk_widget *term_icon = wui_tk_widget_child_at(term_tab, 0u);
    assert(term_icon != NULL && strstr(term_icon->impl.style_class, "active") != NULL);
    wui_tk_widget_destroy(bottom);
    ide.dock_bottom_body = NULL;

    wui_tk_widget *git_tab = wui_tk_widget_child_at(hdr, 2u);
    assert(git_tab != NULL);
    git_tab->bounds = wui_tk_rect2i_make(0, 0, 80, 27);
    wui_tk_pointer_event press = {
        .pos = wui_tk_vec2i_make(10, 10),
        .kind = WUI_TK_POINTER_PRESS,
        .button = WUI_TK_POINTER_BUTTON_PRIMARY,
    };
    wui_tk_ui_event ev = wui_tk_ui_event_pointer(press, 1u);
    assert(wui_tk_widget_event(git_tab, &ev));
    const wsap_dnd_payload *payload = wsap_dnd_active_payload(ide.dnd);
    assert(payload != NULL);
    assert(payload->kind == WSAP_DND_DOCK_PANEL);
    assert(payload->dock_panel_id == (int)WSAP_PANEL_GIT);
    assert(payload->src_dock == (int)WSAP_DOCK_LEFT);
    assert(strcmp(payload->label, "Git") == 0);

    press.kind = WUI_TK_POINTER_RELEASE;
    ev = wui_tk_ui_event_pointer(press, 2u);
    assert(wui_tk_widget_event(git_tab, &ev));
    assert(ide.dock_active_panel[WSAP_DOCK_LEFT] == WSAP_PANEL_GIT);
    assert(ide.focused_dock == WSAP_DOCK_LEFT && ide.focus_part == WSAP_FOCUS_GIT_PANEL);

    destroy_ide(&ide, body);
}

#ifdef WSAP_HAS_LIBGIT2
static void check_modified_project_tree(wsap_ide *ide, const char *repo)
{
    assert(wsap_project_add_root(ide->project, repo));
    assert(wsap_project_expand_all(ide->project));
    ide->dock_active_panel[WSAP_DOCK_LEFT] = WSAP_PANEL_FILES;
    wsap_panels_rebuild_left(ide);
    wui_tk_widget *list = ide->dock_left_list;
    wui_tk_widget *root = find_widget_containing(list, "git-repo");
    wui_tk_widget *dir = find_widget_containing(list, "services");
    wui_tk_widget *file = find_widget_containing(list, "sample.txt");
    wui_tk_widget *badge = find_widget_containing(list, "M");
    assert(root && dir && file && badge && file->parent == badge->parent);

    wui_tk_font_session *fonts = NULL;
    assert(wui_tk_font_new_session(&fonts) == WUI_TK_OK);
    wui_tk_css_sheet sheet = { 0 };
    assert(wsap_theme_build_css(ide->theme, "sans-serif", 14, &sheet));
    wui_tk_surface surface;
    wui_tk_surface_init(&surface, NULL, NULL);
    wui_tk_surface_set_fonts(&surface, fonts);
    wui_tk_surface_set_sheet(&surface, &sheet);
    wui_tk_widget_set_class(ide->dock_left_body, "ide-root");
    assert(wui_tk_surface_set_root(&surface, ide->dock_left_body));
    for (int scale = 1; scale <= 2; scale++) {
        wui_tk_font_begin_frame(fonts, (float)scale);
        wui_tk_surface_set_scale(&surface, (wui_tk_css_scale_ctx){ .dpi_scale = (float)scale });
        wui_tk_surface_resize(&surface, wui_tk_vec2i_make(268 * scale, 256 * scale));
        const wui_tk_widget *labels[] = { root, dir, file, badge };
        for (size_t i = 0; i < sizeof(labels) / sizeof(*labels); i++) {
            const wui_tk_css_style *style = wui_tk_widget_resolved_style(labels[i]);
            assert(style && wui_tk_color_eq(style->text_color, ide->theme->git_modified));
        }
        assert(wui_tk_widget_resolved_style(badge)->font_weight ==
               wui_tk_widget_resolved_style(file)->font_weight);
        assert(badge->bounds.width >= 14 * scale);
        assert(wui_tk_rect2i_end(file->bounds).x <= badge->bounds.x);
    }
    assert(wui_tk_surface_set_root(&surface, NULL));
    assert(wui_tk_surface_finish(&surface));
    wui_tk_css_sheet_destroy(&sheet);
    wui_tk_font_done_session(fonts);
}
#endif

static void test_git_panel_selected_entry_expand_collapse(const char *root)
{
#ifdef WSAP_HAS_LIBGIT2
    char repo[PATH_MAX];
    test_path_join(repo, sizeof(repo), root, "git-repo");
    init_git_repo(repo);
    char dir[PATH_MAX], file[PATH_MAX];
    test_path_join(dir, sizeof(dir), repo, "services");
    test_mkdir_p(dir);
    test_path_join(file, sizeof(file), dir, "sample.txt");
    test_write_string(file, "one\n");
    test_run_tool(repo, (const char *const[]){ "git", "add", "services/sample.txt", NULL });
    test_run_tool(repo, (const char *const[]){ "git", "commit", "-m", "initial", NULL });
    test_write_string(file, "one\ntwo\n");

    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    assert(wsap_git_open(repo, &ide.git) == WSAP_GIT_OK);
    ide.git_tab = 0;
    wui_tk_widget *body = make_left_dock(&ide, WSAP_PANEL_GIT);
    assert(find_widget_containing(body, "Show Hunks") != NULL);
    assert(find_widget_containing(body, "Hide Hunks") == NULL);

    assert(wsap_dispatch_action(&ide, WSAP_ACT_GIT_PANEL_EXPAND_SELECTED_ENTRY, NULL));
    assert(find_widget_containing(body, "Hide Hunks") != NULL);
    assert(find_widget_containing(body, "Show Hunks") == NULL);

    assert(wsap_dispatch_action(&ide, WSAP_ACT_GIT_PANEL_COLLAPSE_SELECTED_ENTRY, NULL));
    assert(find_widget_containing(body, "Show Hunks") != NULL);
    assert(find_widget_containing(body, "Hide Hunks") == NULL);

    check_modified_project_tree(&ide, repo);
    destroy_ide(&ide, body);
#else
    (void)root;
    printf("panels_test: Git panel parity skipped (libgit2 disabled)\n");
#endif
}

/* Only hunk code scrolls past the edge. Long names leave room for each file
 * action and expose the full repository-relative path on hover. */
static void test_git_panel_scrolls_wide_rows(const char *root)
{
#ifdef WSAP_HAS_LIBGIT2
    char repo[PATH_MAX], file[PATH_MAX];
    test_path_join(repo, sizeof(repo), root, "git-wide");
    init_git_repo(repo);
    test_path_join(file, sizeof(file), repo, "a_module_with_a_name_that_no_narrow_dock_can_show.py");
    test_write_string(file, "one\n");
    test_run_tool(repo, (const char *const[]){ "git", "add", "-A", NULL });
    test_run_tool(repo, (const char *const[]){ "git", "commit", "-m", "initial", NULL });
    test_write_string(file, "one\ndef a_function_with_a_name_that_no_narrow_dock_can_show(first_argument, second):\n");
    test_path_join(file, sizeof(file), repo, "b.py");
    test_write_string(file, "new\n");

    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    assert(wsap_git_open(repo, &ide.git) == WSAP_GIT_OK);
    ide.git_tab = 0;
    wui_tk_widget *body = make_left_dock(&ide, WSAP_PANEL_GIT);
    assert(wsap_dispatch_action(&ide, WSAP_ACT_GIT_PANEL_EXPAND_SELECTED_ENTRY, NULL));

    wui_tk_font_session *fonts = NULL;
    assert(wui_tk_font_new_session(&fonts) == WUI_TK_OK);
    wui_tk_css_sheet sheet = { 0 };
    assert(wsap_theme_build_css(ide.theme, "sans-serif", 14, &sheet));
    wui_tk_surface surface;
    wui_tk_surface_init(&surface, NULL, NULL);
    wui_tk_surface_set_fonts(&surface, fonts);
    wui_tk_surface_set_sheet(&surface, &sheet);
    wui_tk_widget_set_class(body, "ide-root");
    assert(wui_tk_surface_set_root(&surface, body));
    for (int scale = 1; scale <= 2; scale++) {
        wui_tk_font_begin_frame(fonts, (float)scale);
        wui_tk_surface_set_scale(&surface, (wui_tk_css_scale_ctx){ .dpi_scale = (float)scale });
        wui_tk_surface_resize(&surface, wui_tk_vec2i_make(200 * scale, 600 * scale));
        wui_tk_surface_prepare(&surface);
        wui_tk_widget *list = ide.dock_left_list;
        wui_tk_widget *wide = find_widget_containing(list, "a_module_with")->parent;
        wui_tk_widget *small = find_widget_containing(list, "b.py")->parent;
        wui_tk_widget *code = find_widget_containing(list, "def a_function");
        int view_end = wui_tk_rect2i_end(list->bounds).x;
        assert(list->bounds.width == 200 * scale);
        assert(wide->bounds.width == list->bounds.width && small->bounds.width == list->bounds.width);
        assert(!strcmp(wui_tk_widget_tooltip(wide), "a_module_with_a_name_that_no_narrow_dock_can_show.py"));
        wui_tk_widget *label = find_widget_containing(wide, "a_module_with");
        assert(label->bounds.width > 0 && label->bounds.x >=
               wui_tk_rect2i_end(label->prev_sibling->first_child->bounds).x + 8 * scale);
        assert(wui_tk_rect2i_end(label->bounds).x < label->next_sibling->bounds.x);
        assert(wui_tk_rect2i_end(wide->last_child->bounds).x <= view_end);
        assert(wide->bounds.height == small->bounds.height);
        assert(code->bounds.height == code->parent->first_child->bounds.height);
        assert(code->bounds.width > list->bounds.width);
        assert(wui_tk_rect2i_end(small->last_child->bounds).x <= view_end);
        static const char *const buttons[] = {
            "Commit", "More Git Actions", "Stage All", "Unstage All", "Push", "Refresh Git",
        };
        for (size_t i = 0; i < sizeof(buttons) / sizeof(*buttons); i++) {
            wui_tk_widget *button = find_widget_containing(body, buttons[i]);
            assert(button && wui_tk_rect2i_end(button->bounds).x <= view_end);
        }

        wui_tk_ui_event event = wui_tk_ui_event_pointer((wui_tk_pointer_event){
            .kind = WUI_TK_POINTER_SCROLL, .scroll_x = 24 * (float)scale,
            .pos = { list->bounds.x + 20 * scale, list->bounds.y + 10 * scale },
        }, 1);
        assert(wui_tk_surface_dispatch(&surface, &event));
        assert(wui_tk_widget_scroll_offset(list).x == 24 * scale);
        assert(wui_tk_widget_set_scroll_offset(list, (wui_tk_vec2i){ INT32_MAX, 0 }) == WUI_TK_OK);
        assert(wui_tk_rect2i_end(code->parent->bounds).x == view_end);
        assert(wui_tk_widget_set_scroll_offset(list, (wui_tk_vec2i){ 0 }) == WUI_TK_OK);

        wui_tk_surface_resize(&surface, wui_tk_vec2i_make(1400 * scale, 600 * scale));
        wui_tk_surface_prepare(&surface);
        assert(wide->bounds.width == list->bounds.width);
        assert(wui_tk_widget_set_scroll_offset(list, (wui_tk_vec2i){ 50, 0 }) == WUI_TK_OK);
        assert(wui_tk_widget_scroll_offset(list).x == 0);
    }
    assert(wui_tk_surface_set_root(&surface, NULL));
    assert(wui_tk_surface_finish(&surface));
    wui_tk_css_sheet_destroy(&sheet);
    wui_tk_font_done_session(fonts);
    destroy_ide(&ide, body);
#else
    (void)root;
#endif
}

static bool click_widget(wui_tk_surface *surface, wui_tk_widget *widget)
{
    assert(widget);
    wui_tk_surface_prepare(surface);
    wui_tk_rect2i r = widget->bounds;
    assert(r.width > 0 && r.height > 0);
    wui_tk_pointer_event p = {
        .kind = WUI_TK_POINTER_PRESS, .button = WUI_TK_POINTER_BUTTON_PRIMARY,
        .pos = { r.x + r.width / 2, r.y + r.height / 2 },
    };
    wui_tk_ui_event event = wui_tk_ui_event_pointer(p, 1);
    assert(wui_tk_surface_dispatch(surface, &event));
    p.kind = WUI_TK_POINTER_RELEASE;
    event = wui_tk_ui_event_pointer(p, 2);
    return wui_tk_surface_dispatch(surface, &event);
}

static void press_stroke(wui_tk_surface *surface, wui_tk_key_event key)
{
    key.pressed = true;
    key.action = WUI_TK_UI_KEY_PRESS;
    wui_tk_ui_event event = wui_tk_ui_event_key(key, 3);
    assert(wui_tk_surface_dispatch(surface, &event));
    event.data.key.action = WUI_TK_UI_KEY_RELEASE;
    event.data.key.pressed = false;
    wui_tk_surface_dispatch(surface, &event);
    wui_tk_surface_prepare(surface);
}

static void press_key(wui_tk_surface *surface, wui_tk_ui_key key, uint32_t mods)
{
    press_stroke(surface, (wui_tk_key_event){ .key = key, .mods = mods });
}

#ifdef WSAP_HAS_LIBGIT2
static wsap_tab *check_clean_diff(wsap_ide *ide, const char *expected)
{
    wsap_tab *tab = wsap_ide_active_tab(ide);
    assert(tab && tab->kind == WSAP_ITEM_DIFF && tab->editor && tab->editor->read_only);
    assert(!tab->shown_dirty && !editor_document_modified(tab->editor->doc));
    assert(!editor_document_can_undo(tab->editor->doc));
    char *text = editor_text_dup(editor_document_text(tab->editor->doc), NULL);
    assert(text && strstr(text, expected));
    free(text);
    return tab;
}

static void type_history_filter(wsap_ide *ide, wui_tk_surface *surface, const char *text)
{
    assert(wui_tk_widget_has_focus(wui_tk_input_widget(ide->dock_history_input)));
    wui_tk_input_select_all(ide->dock_history_input);
    wui_tk_ui_event input = wui_tk_ui_event_text(text, strlen(text), 0);
    assert(wui_tk_surface_dispatch(surface, &input));
    wui_tk_surface_prepare(surface);
    assert(!strcmp(wui_tk_input_text(ide->dock_history_input), text));
}

static void await_history(wsap_ide *ide, wui_tk_surface *surface)
{
    for (int i = 0; i < 2000 && wsap_history_pending(ide); ++i) {
        wsap_history_poll(ide);
        nanosleep(&(struct timespec){.tv_nsec = 1000000}, NULL);
    }
    assert(!wsap_history_pending(ide));
    wui_tk_surface_prepare(surface);
}

static void test_git_history_and_close(const char *root)
{
    char repo[PATH_MAX], file[PATH_MAX];
    test_path_join(repo, sizeof(repo), root, "history");
    init_git_repo(repo);
    test_path_join(file, sizeof(file), repo, "example.txt");

    wsap_ide ide;
    assert(wsap_ide_init(&ide, false));
    ide.settings.lsp_enabled = false;
    ide.session_disabled = true;
    wsap_ide_build_ui(&ide);
    wui_tk_font_session *fonts = NULL;
    assert(wui_tk_font_new_session(&fonts) == WUI_TK_OK);
    wui_tk_font_begin_frame(fonts, 1.0f);
    wui_tk_css_sheet sheet = { 0 };
    assert(wsap_theme_build_css(ide.theme, "sans-serif", 14, &sheet));
    wui_tk_surface surface;
    wui_tk_surface_init(&surface, NULL, NULL);
    wui_tk_surface_set_fonts(&surface, fonts);
    wui_tk_surface_set_sheet(&surface, &sheet);
    assert(wui_tk_surface_set_root(&surface, ide.ui_root));
    wui_tk_surface_resize(&surface, wui_tk_vec2i_make(1152, 720));
    wsap_ide_open_folder(&ide, repo);
    assert(ide.git);
    char first[41], last[41], short_id[8];
    test_write_string(file, "one\n");
    assert(wsap_git_stage_file(ide.git, "example.txt") == WSAP_GIT_OK);
    assert(wsap_git_commit(ide.git, "First revision", false, first) == WSAP_GIT_OK);
    test_write_string(file, "one\ntwo\n");
    assert(wsap_git_stage_file(ide.git, "example.txt") == WSAP_GIT_OK);
    assert(wsap_git_commit(ide.git, "Second revision\n\nBody of message", false, last) == WSAP_GIT_OK);
    test_write_string(file, "one\ntwo\nworking copy\n");
    wsap_tab *file_tab = wsap_ide_open_file(&ide, file, 1, 1);
    assert(file_tab);
    wui_tk_surface_prepare(&surface);
    wui_tk_widget *branch = wui_tk_label_widget(ide.status_branch);
    wui_tk_widget *errors = wui_tk_label_widget(ide.status_errors);
    assert(*wui_tk_label_text(ide.status_branch) && branch->bounds.height >= errors->bounds.height);
    if (branch->prev_sibling)
        assert(branch->bounds.x - wui_tk_rect2i_end(branch->prev_sibling->bounds).x >= 8);
    assert(click_widget(&surface, branch));
    assert(ide.modal_kind == WSAP_MODAL_BRANCHES);
    wsap_modals_close(&ide);
    wsap_pane *pane = ide.active_pane;
    size_t start_count = pane->tab_count;
    assert(wsap_dispatch_action(&ide, WSAP_ACT_GIT_DIFF, NULL));
    check_clean_diff(&ide, "working copy");
    assert(!wsap_ide_has_dirty_tabs(&ide) && wsap_ide_save_all(&ide));
    wsap_ide_close_tab(&ide, pane, pane->active_index, false);
    assert(!ide.dirty_prompt_active && wsap_ide_active_tab(&ide) == file_tab);

    assert(wsap_git_stage_file(ide.git, "example.txt") == WSAP_GIT_OK);
    wsap_ide_focus_dock_panel(&ide, WSAP_PANEL_GIT);
    assert(click_widget(&surface, find_widget_containing(ide.dock_left_body, "example.txt")));
    wsap_tab *staged = check_clean_diff(&ide, "working copy");
    assert(strstr(staged->title, "Staged"));
    wsap_ide_close_tab(&ide, pane, pane->active_index, false);
    assert(!ide.dirty_prompt_active && wsap_ide_active_tab(&ide) == file_tab);
    assert(click_widget(&surface, find_widget_containing(ide.dock_left_body, "History")));
    assert(ide.git_tab == 1 && ide.dock_history_input);
    wui_tk_input *filter = ide.dock_history_input;
    type_history_filter(&ide, &surface, "BODY of");
    for (int i = 0; i < 2000 && !ide.dock_git_commit; ++i) {
        wsap_history_poll(&ide);
        nanosleep(&(struct timespec){.tv_nsec = 1000000}, NULL);
    }
    assert(filter == ide.dock_history_input && wui_tk_widget_has_focus(wui_tk_input_widget(filter)));
    assert(ide.dock_git_commit && !strcmp(ide.git_history_selected, last));
    wui_tk_widget *selected_row = ide.dock_git_commit;
    assert(wui_tk_widget_is_hidden(selected_row->next_sibling));
    press_key(&surface, WUI_TK_UI_KEY_DOWN, 0);
    assert(wui_tk_widget_has_focus(selected_row));
    for (int i = 0; i < 2000 && wsap_history_pending(&ide); ++i) {
        /* Isolate the status update. A separate file watcher poll can
         * legitimately rebuild every row after staging the file above. */
        wsap_history_poll(&ide);
        nanosleep(&(struct timespec){.tv_nsec = 1000000}, NULL);
    }
    assert(!wsap_history_pending(&ide));
    assert(ide.dock_git_commit == selected_row && wui_tk_widget_has_focus(selected_row));
    assert(strstr(wui_tk_widget_tooltip(selected_row), "-0 +1"));
    wui_tk_surface_prepare(&surface);
    wui_tk_widget *subject = find_widget_containing(ide.dock_git_commit, "Second revision");
    assert(wui_tk_color_eq(wui_tk_widget_resolved_style(selected_row)->border_color, ide.theme->accent));
    wui_tk_widget *author = find_widget_containing(ide.dock_git_commit, "Test User");
    assert(subject && author && wui_tk_rect2i_end(subject->bounds).y <= author->bounds.y);
    wui_tk_widget *minus = find_widget_containing(subject->parent, "-0");
    wui_tk_widget *plus = find_widget_containing(subject->parent, "+1");
    assert(minus && plus && wui_tk_rect2i_end(subject->bounds).x <= minus->bounds.x);
    assert(wui_tk_rect2i_end(minus->bounds).x < plus->bounds.x);
    assert(wui_tk_rect2i_end(plus->bounds).x <= wui_tk_rect2i_end(selected_row->bounds).x);
    press_key(&surface, WUI_TK_UI_KEY_DOWN, 0);
    assert(ide.dock_git_commit == selected_row);
    wui_tk_widget_focus(wui_tk_input_widget(filter));
    type_history_filter(&ide, &surface, "no such commit");
    assert(!ide.dock_git_commit && wui_tk_widget_is_hidden(selected_row));
    assert(find_widget_containing(ide.dock_left_body, "0 of 2 commits"));
    type_history_filter(&ide, &surface, "Test USER");
    assert(ide.dock_git_commit == selected_row && !wui_tk_widget_is_hidden(selected_row->next_sibling));
    type_history_filter(&ide, &surface, first);
    assert(ide.dock_git_commit == selected_row->next_sibling);
    press_key(&surface, WUI_TK_UI_KEY_ESCAPE, 0);
    assert(ide.dock_git_commit == selected_row->next_sibling && !wui_tk_widget_is_hidden(selected_row));
    assert(!wui_tk_color_eq(wui_tk_widget_resolved_style(selected_row)->border_color, ide.theme->accent));
    assert(wui_tk_color_eq(wui_tk_widget_resolved_style(ide.dock_git_commit)->border_color, ide.theme->accent));
    type_history_filter(&ide, &surface, "second");
    press_key(&surface, WUI_TK_UI_KEY_ESCAPE, 0);
    assert(!*wui_tk_input_text(filter) && ide.dock_git_commit == selected_row);
    assert(click_widget(&surface, find_widget_with_tooltip(ide.dock_left_body, "Show File History")));
    await_history(&ide, &surface);
    assert(ide.dock_history_input == filter && ide.dock_git_commit);
    assert(find_widget_with_tooltip(ide.dock_left_body, "example.txt"));
    assert(click_widget(&surface, find_widget_with_tooltip(ide.dock_left_body, "Show Repository History")));
    await_history(&ide, &surface);
    assert(wui_tk_widget_has_focus(wui_tk_input_widget(filter)));
    press_key(&surface, WUI_TK_UI_KEY_DOWN, 0);
    assert(!strcmp(ide.git_history_selected, last));
    press_key(&surface, WUI_TK_UI_KEY_DOWN, 0);
    assert(!strcmp(ide.git_history_selected, first));
    wsap_panels_rebuild_left(&ide);
    assert(wui_tk_widget_has_focus(ide.dock_git_commit));
    selected_row = ide.dock_git_commit;
    press_key(&surface, WUI_TK_UI_KEY_ENTER, 0);
    wsap_tab *commit = check_clean_diff(&ide, "one");
    assert(ide.dock_git_commit == selected_row);
    assert(!strcmp(commit->commit_hash, first) && !wsap_ide_has_dirty_tabs(&ide));
    snprintf(short_id, sizeof(short_id), "%.7s", first);
    assert(wsap_ide_open_commit(&ide, short_id) == commit);
    assert(pane->tab_count == start_count + 1);
    wsap_ide_close_tab(&ide, pane, pane->active_index, false);
    assert(ide.dock_git_commit == selected_row);
    assert(!ide.dirty_prompt_active && wsap_ide_active_tab(&ide) == file_tab);
    assert(wsap_dispatch_action(&ide, WSAP_ACT_GIT_OPEN_LINE_COMMIT, NULL));
    assert(!strcmp(check_clean_diff(&ide, "one")->commit_hash, first));
    ide.tab_ctx_id = file_tab->id;
    assert(wsap_panels_invoke_tab_menu(&ide, WSAP_ACT_GIT_SHOW_FILE_HISTORY));
    await_history(&ide, &surface);
    assert(wsap_ide_active_tab(&ide) != file_tab && find_widget_with_tooltip(ide.dock_left_body, "example.txt"));
    wsap_ide_close_tab(&ide, pane, pane->active_index, false);
    wsap_modals_open(&ide, WSAP_MODAL_FILE_FINDER);
    wui_tk_ui_event query = wui_tk_ui_event_text("body", 4, 0);
    assert(wui_tk_widget_event(wui_tk_input_widget(ide.modal_input), &query));
    wui_tk_widget *mode = find_widget_containing(ide.modal_list->first_child, "Commits");
    wui_tk_ui_event enter = wui_tk_ui_event_key((wui_tk_key_event){
        .key = WUI_TK_UI_KEY_ENTER, .pressed = true, .action = WUI_TK_UI_KEY_PRESS,
    }, 3);
    assert(mode && wui_tk_widget_event(mode, &enter));
    await_history(&ide, &surface);
    assert(ide.modal_kind == WSAP_MODAL_NONE && !strcmp(wui_tk_input_text(filter), "body"));
    assert(!find_widget_with_tooltip(ide.dock_left_body, "Show Repository History"));
    assert(ide.dock_git_commit && !strcmp(ide.git_history_selected, last));
    press_key(&surface, WUI_TK_UI_KEY_ENTER, 0);
    assert(!strcmp(check_clean_diff(&ide, "two")->commit_hash, last));
    wsap_ide_close_tab(&ide, pane, pane->active_index, false);
    assert(wsap_dispatch_action(&ide, WSAP_ACT_GIT_SEARCH_COMMITS, NULL));
    assert(ide.dock_history_input == filter && !*wui_tk_input_text(filter));

    assert(editor_document_insert(file_tab->editor->doc, 0, "local", 5));
    assert(click_widget(&surface, find_widget_containing(ide.dock_left_body, "Second revision")));
    commit = check_clean_diff(&ide, "two");
    assert(find_widget_containing(ide.ui_root, "Body of message"));
    assert(!strcmp(commit->commit_hash, last) && wsap_ide_has_dirty_tabs(&ide));
    assert(click_widget(&surface, find_widget_with_tooltip(ide.dock_left_body, "Open Commit Graph in Tab")));
    wsap_tab *graph = wsap_ide_active_tab(&ide);
    assert(graph && graph->graph_view && graph->graph_view->commit_count == 2);
    assert(!wsap_history_pending(&ide));
    for (size_t i = 0; i < 2; ++i) {
        wsap_git_shortstat stat = graph->graph_view->commits[i].shortstat;
        assert(stat.available && stat.deletions == 0 && stat.additions == 1);
    }
    wui_tk_surface_prepare(&surface);
    assert(graph->graph_view->widget.bounds.height == pane->content_host->bounds.height);
    assert(graph->graph_view->widget.bounds.height > 100);
    assert(wsap_dispatch_action(&ide, WSAP_ACT_GIT_OPEN_COMMIT_GRAPH, NULL));
    assert(wsap_ide_active_tab(&ide) == graph && pane->tab_count == start_count + 2);
    press_key(&surface, WUI_TK_UI_KEY_ENTER, 0);
    assert(wsap_ide_active_tab(&ide) == commit && pane->tab_count == start_count + 2);
    wsap_ide_close_tab(&ide, pane, pane->active_index, false);
    assert(!ide.dirty_prompt_active && pane->tab_count == start_count + 1);
    assert(wsap_ide_active_tab(&ide) == graph);
    press_key(&surface, WUI_TK_UI_KEY_DOWN, 0);
    press_key(&surface, WUI_TK_UI_KEY_ENTER, 0);
    check_clean_diff(&ide, "one");
    assert(find_widget_containing(ide.ui_root, "First revision"));
    assert(!strcmp(ide.git_history_selected, first));
    wsap_ide_open_git_graph(&ide);
    assert(wsap_ide_active_tab(&ide) == graph && graph->graph_view->selected == 1);

    /* Simulate a History refresh at a different HEAD before the first
     * graph batch has been applied. Neither view should lose its totals. */
    wsap_git_commit_info head = {0};
    assert(wsap_git_commit(ide.git, "Third revision", false, head.hash) == WSAP_GIT_OK);
    wsap_ide_activate_tab(&ide, pane, 0);
    await_history(&ide, &surface);
    assert(find_widget_containing(ide.dock_left_body, "Third revision"));
    wsap_history_clear(&ide);
    wsap_git_commit_info *rows = graph->graph_view->commits;
    rows[0].shortstat = rows[1].shortstat = (wsap_git_shortstat){0};
    wsap_history_request(&ide, rows, 2);
    wsap_history_request(&ide, &head, 1);
    for (int i = 0; i < 2000 && wsap_history_pending(&ide); ++i) {
        wsap_history_poll(&ide);
        nanosleep(&(struct timespec){.tv_nsec = 1000000}, NULL);
    }
    assert(!wsap_history_pending(&ide));
    assert(rows[0].shortstat.available && rows[1].shortstat.available);
    wsap_history_request(&ide, &head, 1);
    assert(head.shortstat.available && head.shortstat.additions == 1);

    wsap_ide_close_tab(&ide, pane, 0, false);
    assert(ide.dirty_prompt_active && ide.pending_close_tab == file_tab);
    wsap_modals_close(&ide);
    assert(wui_tk_surface_finish(&surface));
    wsap_ide_destroy(&ide);
    wui_tk_css_sheet_destroy(&sheet);
    wui_tk_font_done_session(fonts);
}
#endif

#ifdef WSAP_HAS_TS_C
static void test_syntax_across_splits(const char *root)
{
    char path[PATH_MAX];
    test_path_join(path, sizeof(path), root, "heavy.c");
    FILE *file = fopen(path, "w");
    assert(file);
    for (size_t i = 0; i < 32000; ++i) fputs("int n = 1;\n", file);
    assert(fclose(file) == 0);

    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    wsap_tab *left = wsap_ide_open_new_file(&ide);
    struct wsap_tok tokens[16];
    const char *line = "int n = 1;";
    assert(left && wsap_ide_split_pane(&ide, WSAP_SPLIT_HORIZONTAL, false));
    wsap_tab *old = wsap_ide_open_file(&ide, path, 1, 1);
    assert(old && old->editor);
    size_t index = ide.active_pane->active_index;
    wsap_editor_view *editor = old->editor;
    assert(editor_document_insert(editor->doc, 0, "int n = 1;\n", 11));
    wsap_editor_view_reparse(editor, true);
    size_t n = wsap_syntax_tokens_for_line(editor->syntax, 0, 0, 10, line, tokens, 16);
    assert(n && wsap_syntax_cache_size(editor->syntax) > 16u * 1024u * 1024u);

    wsap_tab *previous = wsap_ide_open_new_file(&ide);
    assert(previous && wsap_syntax_cache_size(editor->syntax));
    wsap_tab *visible[] = {left, previous};
    for (size_t i = 0; i < 2; ++i) {
        wsap_editor_view *view = visible[i]->editor;
        assert(editor_document_insert(view->doc, 0, line, 10));
        wsap_editor_view_set_lang(view, WSAP_LANG_C);
        wsap_editor_view_reparse(view, true);
        assert(wsap_syntax_tokens_for_line(view->syntax, 0, 0, 10, line, tokens, 16));
    }
    assert(wsap_ide_open_new_file(&ide));
    assert(!wsap_syntax_cache_size(editor->syntax));
    assert(wsap_syntax_cache_size(left->editor->syntax));
    assert(wsap_syntax_cache_size(previous->editor->syntax));

    wsap_ide_activate_tab(&ide, ide.active_pane, index);
    assert(wsap_ide_active_editor(&ide) == editor);
    assert(wsap_syntax_tokens_for_line(editor->syntax, 0, 0, 10, line, tokens, 16) == n);
    assert(editor_document_undo(editor->doc, NULL));
    assert(!editor_document_modified(editor->doc));
    wsap_ide_destroy(&ide);
}
#endif

static void test_outline_panel_selected_entry_expand_collapse(const char *root)
{
    char lua_path[PATH_MAX];
    test_path_join(lua_path, sizeof(lua_path), root, "outline.lua");
    test_write_string(lua_path,
                      "local function outer()\n"
                      "  local function inner()\n"
                      "    return 1\n"
                      "  end\n"
                      "  return inner()\n"
                      "end\n");

    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    assert(wsap_ide_open_file(&ide, lua_path, 1u, 1u) != NULL);
    wsap_editor_view *ev = wsap_ide_active_editor(&ide);
    assert(ev != NULL && ev->syntax != NULL);
    wsap_editor_view_reparse(ev, true);
    struct wsap_symbol syms[16];
    size_t ns = wsap_syntax_symbols(ev->syntax, syms, 16u);
    size_t parent_idx = SIZE_MAX;
    for (size_t i = 0u; i + 1u < ns; i++) {
        if (syms[i + 1u].depth > syms[i].depth) {
            parent_idx = i;
            break;
        }
    }
    assert(parent_idx != SIZE_MAX);
    const char *child_name = syms[parent_idx + 1u].name;
    assert(child_name[0] != '\0');

    ide.outline_selected = parent_idx;
    wui_tk_widget *body = make_left_dock(&ide, WSAP_PANEL_OUTLINE);
    assert(find_widget_containing(body, child_name) != NULL);

    assert(wsap_dispatch_action(&ide, WSAP_ACT_OUTLINE_PANEL_COLLAPSE_SELECTED_ENTRY, NULL));
    assert(find_widget_containing(body, child_name) == NULL);
    assert(find_widget_containing(body, syms[parent_idx].name) != NULL);

    assert(wsap_dispatch_action(&ide, WSAP_ACT_OUTLINE_PANEL_EXPAND_SELECTED_ENTRY, NULL));
    assert(find_widget_containing(body, child_name) != NULL);

    destroy_ide(&ide, body);
}

/* Each symbol has an icon, and names of one depth line up with and without children. */
static void test_outline_rows(const char *root)
{
    char path[PATH_MAX];
    test_path_join(path, sizeof(path), root, "outline_rows.py");
    test_write_string(path, "LIMIT = 1\nclass Store:\n    def add(self):\n        return 1\n"
                            "def main():\n    return 2\n");
    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    ide.settings.lsp_enabled = false;
    assert(wsap_ide_open_file(&ide, path, 1u, 1u));
    wui_tk_widget *body = make_left_dock(&ide, WSAP_PANEL_OUTLINE);
    wui_tk_font_session *fonts = NULL;
    assert(wui_tk_font_new_session(&fonts) == WUI_TK_OK);
    wui_tk_font_begin_frame(fonts, 1.0f);
    wui_tk_css_sheet sheet = {0};
    assert(wsap_theme_build_css(ide.theme, "sans-serif", 14, &sheet));
    wui_tk_surface surface;
    wui_tk_surface_init(&surface, NULL, NULL);
    wui_tk_surface_set_fonts(&surface, fonts);
    wui_tk_surface_set_sheet(&surface, &sheet);
    assert(wui_tk_surface_set_root(&surface, body));
    wui_tk_surface_resize(&surface, wui_tk_vec2i_make(260, 300));
    wui_tk_scene scene = {0};
    assert(wui_tk_surface_build_scene(&surface, &scene) == WUI_TK_OK);

    const wui_tk_widget *list = ide.dock_left_list;
    const char *names[] = {"LIMIT", "Store", "add", "main"};
    int x[4];
    size_t i = 0;
    for (const wui_tk_widget *row = list->first_child; row; row = row->next_sibling, ++i) {
        assert(i < 4);
        const wui_tk_widget *label = row->last_child->prev_sibling;
        wui_tk_str text = wui_tk_widget_text(label);
        assert(text.len == strlen(names[i]) && !memcmp(text.data, names[i], text.len));
        assert(!strcmp(label->prev_sibling->impl.style_class, "ide-tree-icon-slot"));
        x[i] = label->bounds.x;
    }
    assert(i == 4 && x[0] == x[1] && x[3] == x[1] && x[2] > x[1]);
    wui_tk_rect2i toggle = wui_tk_widget_bounds(find_widget_with_tooltip(body, "Collapse"));
    assert(toggle.width == 14 && toggle.x + toggle.width <= x[1] - 16);
    wui_tk_scene_destroy(&scene);
    wui_tk_surface_set_root(&surface, NULL);
    wui_tk_surface_destroy(&surface);
    wui_tk_css_sheet_destroy(&sheet);
    destroy_ide(&ide, body);
    wui_tk_font_done_session(fonts);
}

static void select_settings_page(wui_tk_widget *root, const char *name)
{
    wui_tk_widget *item = find_widget_with_tooltip(root, name);
    assert(item);
    wui_tk_ui_event focus = wui_tk_ui_event_focus(true, 0);
    assert(wui_tk_widget_event(item, &focus));
}

static void test_settings_nav_collapse_expand_and_state_cleanup(void)
{
    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    assert(wsap_ide_open_special_tab(&ide, WSAP_ITEM_SETTINGS, "Settings", NULL) != NULL);
    wui_tk_widget *root = wsap_ide_active_tab(&ide)->custom_root;
    assert(root != NULL);
    assert(wsap_dispatch_action(&ide, WSAP_ACT_SETTINGS_EDITOR_FOCUS_NEXT_NAV_ENTRY, NULL));
    assert(find_widget_containing(root, "Soft Wrap") != NULL);

    assert(wsap_dispatch_action(&ide, WSAP_ACT_SETTINGS_EDITOR_COLLAPSE_NAV_ENTRY, NULL));
    assert(find_widget_containing(root, "Soft Wrap") == NULL);
    assert(find_widget_containing(root, "Entry collapsed") != NULL);

    assert(wsap_dispatch_action(&ide, WSAP_ACT_SETTINGS_EDITOR_EXPAND_NAV_ENTRY, NULL));
    assert(find_widget_containing(root, "Soft Wrap") != NULL);
    assert(find_widget_containing(root, "Entry collapsed") == NULL);

    /* Collapse category 0, then verify cleanup releases the per-IDE panel state. */
    assert(wsap_dispatch_action(&ide, WSAP_ACT_SETTINGS_EDITOR_FOCUS_FIRST_NAV_ENTRY, NULL));
    assert(wsap_dispatch_action(&ide, WSAP_ACT_SETTINGS_EDITOR_COLLAPSE_NAV_ENTRY, NULL));
    assert(find_widget_containing(root, "Dark Mode") == NULL);
    wsap_panels_cleanup(&ide);
    assert(ide.panel_state == NULL);
    assert(find_widget_containing(root, "Dark Mode") == NULL);
    assert(wsap_panels_init(&ide));
    wui_tk_widget *fresh = wsap_panels_build_settings_view(&ide);
    assert(fresh != NULL);
    assert(find_widget_containing(fresh, "Dark Mode") != NULL);
    wui_tk_widget_destroy(fresh);

    wsap_panels_cleanup(&ide);
    wsap_ide_destroy(&ide);
}

static void test_status_icons_after_theme_change(bool fallback)
{
    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    wui_tk_font_session *fonts = NULL;
    assert(wui_tk_font_new_session(&fonts) == WUI_TK_OK);
    wui_tk_surface surface;
    wui_tk_surface_init(&surface, NULL, NULL);
    wui_tk_surface_set_fonts(&surface, fonts);
    wui_tk_font_begin_frame(fonts, 1.0f);
    wsap_ide_build_ui(&ide);
    assert(wui_tk_surface_set_root(&surface, ide.ui_root));
    assert(wsap_ide_open_new_file(&ide));
    wsap_icon_cache *icons = ide.icon_cache;
    if (fallback) ide.icon_cache = NULL;
    wsap_ide_apply_theme(&ide, "One Light");
    ide.icon_cache = icons;
    wui_tk_surface_resize(&surface, wui_tk_vec2i_make(620, 380));
    int height = ide.statusbar->bounds.height;
    assert(height > 0 && height <= 32);
    wui_tk_widget *marker = wui_tk_label_widget(ide.status_warnings)->prev_sibling;
    assert(marker && marker->bounds.width > 0);
    if (fallback) assert(widget_text_contains(marker, "W:"));
    int marker_width = marker->bounds.width;

    /* A long message must leave the complete warning marker on one line. */
    memset(ide.last_status_msg, 'a', sizeof(ide.last_status_msg) - 1);
    ide.last_status_msg[sizeof(ide.last_status_msg) - 1] = 0;
    wsap_ide_update_statusbar(&ide);
    wui_tk_surface_prepare(&surface);
    assert(ide.statusbar->bounds.height == height);
    assert(marker->bounds.width == marker_width);
    assert(strstr(wui_tk_widget_tooltip(ide.status_left), ide.last_status_msg));
    assert(!strcmp(wui_tk_label_text(ide.status_errors), "0"));
    assert(!strcmp(wui_tk_label_text(ide.status_warnings), "0"));
    ide.settings.ui_font_size = 16.5f;
    wsap_ide_refresh_style(&ide);
    wui_tk_surface_prepare(&surface);
    assert(wui_tk_widget_resolved_style(ide.statusbar)->font_size.val == 16.5f);
    assert(wui_tk_surface_finish(&surface));
    wsap_ide_destroy(&ide);
    wui_tk_font_done_session(fonts);
}

static void reveal_control(wui_tk_surface *surface, wui_tk_widget *widget)
{
    assert(widget);
    assert(wui_tk_widget_scroll_into_view(widget) == WUI_TK_OK);
    wui_tk_surface_prepare(surface);
    int32_t right = wui_tk_rect2i_end(widget->bounds).x;
    int32_t bottom = wui_tk_rect2i_end(widget->bounds).y;
    for (wui_tk_widget *box = widget->parent; box; box = box->parent) {
        assert(widget->bounds.x >= box->bounds.x && widget->bounds.y >= box->bounds.y);
        assert(right <= wui_tk_rect2i_end(box->bounds).x);
        assert(bottom <= wui_tk_rect2i_end(box->bounds).y);
    }
}

static void test_settings_resize(void)
{
    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    wui_tk_font_session *fonts = NULL;
    assert(wui_tk_font_new_session(&fonts) == WUI_TK_OK);
    wui_tk_css_sheet sheet = { 0 };
    assert(wsap_theme_build_css(ide.theme, "sans-serif", 14, &sheet));
    wui_tk_surface surface;
    wui_tk_surface_init(&surface, NULL, NULL);
    wui_tk_surface_set_fonts(&surface, fonts);
    wui_tk_surface_set_sheet(&surface, &sheet);
    static const int widths[] = { 1160, 544, 380, 1160 };
    static const float scales[] = { 1.0f, 1.25f, 2.0f };

    static const struct {
        const char *title;
        uintptr_t toggle;
    } pages[] = {
        { "Appearance", 10 }, { "Editor", 14 }, { "Layout", 9 },
        { "Language & Tools", 5 }, { "Security", 6 },
    };
    wui_tk_widget *root = wsap_panels_build_settings_view(&ide);
    assert(root && wui_tk_surface_set_root(&surface, root));
    for (size_t cat = 0; cat < sizeof(pages) / sizeof(pages[0]); cat++) {
        wui_tk_widget_focus(find_widget_with_tooltip(root, pages[cat].title));
        wui_tk_widget *open = find_widget_containing(root, "Open settings.json");
        wui_tk_widget *save = find_widget_containing(root, "Save Settings");
        assert(open && save);
        wui_tk_widget *header = open->parent->parent;
        wui_tk_widget *title = header->first_child->first_child;
        wui_tk_widget *subtitle = title->next_sibling;
        wui_tk_widget *body = header->next_sibling;
        assert(subtitle && body);
        wui_tk_widget *toggle = find_toggle_by_id(body, "switch", pages[cat].toggle);
        for (size_t s = 0; s < sizeof(scales) / sizeof(scales[0]); s++) {
            float scale = scales[s];
            wui_tk_font_begin_frame(fonts, scale);
            wui_tk_surface_set_scale(&surface, (wui_tk_css_scale_ctx){ .dpi_scale = scale });
            for (size_t i = 0; i < sizeof(widths) / sizeof(widths[0]); i++) {
                int width = (int)(widths[i] * scale);
                wui_tk_surface_resize(&surface, wui_tk_vec2i_make(width, (int)(720 * scale)));
                assert(title->bounds.height > 0 && title->bounds.height < 30 * scale);
                assert(wui_tk_rect2i_end(open->bounds).y <= body->bounds.y);
                assert(wui_tk_rect2i_end(save->bounds).y <= body->bounds.y);
                assert(wui_tk_rect2i_end(save->bounds).x <= width);
                assert(open->bounds.width > 0 && save->bounds.width > 0);
                if (widths[i] <= 544) {
                    assert(open->bounds.y >= wui_tk_rect2i_end(subtitle->bounds).y);
                    assert(title->bounds.width > 150 * scale);
                } else {
                    assert(open->bounds.x >= wui_tk_rect2i_end(title->bounds).x);
                    assert(open->bounds.y < wui_tk_rect2i_end(subtitle->bounds).y);
                }
            }
            /* Header, sidebar, and body must all remain reachable in a small split. */
            wui_tk_surface_resize(&surface, (wui_tk_vec2i){ (int)(240 * scale), (int)(140 * scale) });
            assert(body->bounds.height >= 69 * scale);
            reveal_control(&surface, save);
            reveal_control(&surface, toggle);
            reveal_control(&surface, find_widget_with_tooltip(root, "Security"));
        }
    }
    /* A hidden category retains its logical scroll position across displays. */
    wui_tk_widget_focus(find_widget_with_tooltip(root, "Editor"));
    wui_tk_widget *body = find_widget_containing(root, "Open settings.json")->parent->parent->next_sibling;
    wui_tk_surface_prepare(&surface);
    assert(wui_tk_widget_set_scroll_offset(body, (wui_tk_vec2i){0, 160}) == WUI_TK_OK);
    assert(wui_tk_widget_scroll_offset(body).y == 160);
    wui_tk_widget_focus(find_widget_with_tooltip(root, "Layout"));
    wui_tk_font_begin_frame(fonts, 1.25f);
    wui_tk_surface_set_scale(&surface, (wui_tk_css_scale_ctx){ .dpi_scale = 1.25f });
    wui_tk_surface_resize(&surface, (wui_tk_vec2i){ 300, 175 });
    wui_tk_widget_focus(find_widget_with_tooltip(root, "Editor"));
    wui_tk_surface_prepare(&surface);
    assert(wui_tk_widget_scroll_offset(body).y == 100);
    assert(wui_tk_surface_set_root(&surface, NULL));
    wui_tk_widget_destroy(root);
    assert(wui_tk_surface_finish(&surface));
    wui_tk_css_sheet_destroy(&sheet);
    wui_tk_font_done_session(fonts);
    wsap_ide_destroy(&ide);
}

static wui_tk_widget *settings_body(wui_tk_widget *root)
{
    wui_tk_widget *open = find_widget_containing(root, "Open settings.json");
    assert(open);
    return open->parent->parent->next_sibling;
}

static wui_tk_font_session *show_panel_surface(wsap_ide *ide, wui_tk_surface *surface,
                                                wui_tk_vec2i size)
{
    ide->settings.left_dock_open = false;
    ide->settings.right_dock_open = false;
    ide->settings.bottom_dock_open = false;
    wui_tk_font_session *fonts = NULL;
    assert(wui_tk_font_new_session(&fonts) == WUI_TK_OK);
    wui_tk_font_begin_frame(fonts, 1.0f);
    wui_tk_surface_init(surface, NULL, NULL);
    wui_tk_surface_set_fonts(surface, fonts);
    wsap_ide_build_ui(ide);
    assert(wui_tk_surface_set_root(surface, ide->ui_root));
    assert(wui_tk_surface_add_overlay(surface, ide->modal_backdrop));
    wsap_ide_refresh_style(ide);
    wui_tk_surface_resize(surface, size);
    return fonts;
}

static void press_delete_shortcut(wui_tk_surface *surface)
{
#ifdef __APPLE__
    press_key(surface, WUI_TK_UI_KEY_DELETE, WUI_TK_UI_MOD_SUPER);
#else
    press_key(surface, WUI_TK_UI_KEY_DELETE, WUI_TK_UI_MOD_CTRL);
#endif
}

static void restore_fixture_time(const char *path)
{
    const struct timespec stamps[2] = {{1600000000, 0}, {1600000000, 0}};
    assert(test_set_times(path, stamps) == 0);
}

static void test_project_removal(const char *root)
{
    char dir[PATH_MAX], folder[PATH_MAX], file[PATH_MAX], note[PATH_MAX], added[PATH_MAX];
    test_path_join(dir, sizeof(dir), root, "removal");
    test_path_join(folder, sizeof(folder), dir, "drafts");
    test_mkdir_p(folder);
    test_path_join(file, sizeof(file), dir, "original.txt");
    test_path_join(note, sizeof(note), folder, "note.txt");
    test_path_join(added, sizeof(added), folder, "new.txt");
    test_write_string(file, "keep this\n");
    test_write_string(note, "draft");
    wsap_ide ide;
    assert(wsap_ide_init(&ide, false));
    ide.settings.lsp_enabled = false;
    wui_tk_surface surface;
    wui_tk_font_session *fonts = show_panel_surface(&ide, &surface, (wui_tk_vec2i){1220, 760});
    wsap_ide_open_folder(&ide, dir);
    wsap_ide_focus_dock_panel(&ide, WSAP_PANEL_FILES);
    wsap_tab *tab = wsap_ide_open_file(&ide, file, 1, 1);
    assert(tab && tab->editor);
    wui_tk_widget_focus(&tab->editor->widget);
    wui_tk_surface_prepare(&surface);
    wui_tk_widget *tree = wsap_panels_project_tree(&ide);
    ptrdiff_t row = wsap_project_find_entry(ide.project, folder);
    assert(row >= 0 && tree);
    assert(click_widget(&surface, wui_tk_widget_child_at(tree, (size_t)row)));
    wui_tk_surface_prepare(&surface);
    assert(wui_tk_widget_has_focus(wsap_panels_project_tree(&ide)));
    assert(ide.project_selected == (size_t)row);
    press_delete_shortcut(&surface);
    assert(ide.modal_kind == WSAP_MODAL_PROMPT && !editor_document_modified(tab->editor->doc));
    assert(find_widget_containing(ide.modal_list, "drafts"));
    assert(access(note, F_OK) == 0);
    press_key(&surface, WUI_TK_UI_KEY_ESCAPE, 0);
    assert(ide.modal_kind == WSAP_MODAL_NONE && access(note, F_OK) == 0);

    /* A newly arrived child must survive a confirmation of the earlier tree. */
#ifdef __APPLE__
    press_key(&surface, WUI_TK_UI_KEY_BACKSPACE, WUI_TK_UI_MOD_SUPER | WUI_TK_UI_MOD_ALT);
#else
    press_key(&surface, WUI_TK_UI_KEY_DELETE, WUI_TK_UI_MOD_SHIFT);
#endif
    assert(ide.modal_kind == WSAP_MODAL_PROMPT);
    test_write_string(added, "late");
    assert(wsap_modals_confirm(&ide, false));
    assert(access(note, F_OK) == 0 && access(added, F_OK) == 0);
    wsap_ide_focus_dock_panel(&ide, WSAP_PANEL_FILES);
    wsap_panels_select_project_row(&ide, (size_t)wsap_project_find_entry(ide.project, folder));
    assert(wsap_dispatch_action(&ide, WSAP_ACT_PROJECT_PANEL_DELETE, NULL));
    test_write_string(note, "changed after prompt");
    assert(wsap_modals_confirm(&ide, false));
    assert(access(note, F_OK) == 0 && access(added, F_OK) == 0);

    restore_fixture_time(note);
    assert(wsap_dispatch_action(&ide, WSAP_ACT_PROJECT_PANEL_DELETE, NULL));
    test_write_string(note, "changed AFTER prompt");
    restore_fixture_time(note);
    assert(wsap_modals_confirm(&ide, false));
    assert(access(note, F_OK) == 0 && access(added, F_OK) == 0);
    assert(wsap_dispatch_action(&ide, WSAP_ACT_PROJECT_PANEL_DELETE, NULL));
    wsap_panels_select_project_row(&ide, (size_t)wsap_project_find_entry(ide.project, file));
    assert(wsap_modals_confirm(&ide, false));
    assert(access(folder, F_OK) != 0 && access(file, F_OK) == 0);
    wsap_ide_focus_dock_panel(&ide, WSAP_PANEL_FILES);
    wsap_panels_select_project_row(&ide, (size_t)wsap_project_find_entry(ide.project, file));
    press_key(&surface, WUI_TK_UI_KEY_DELETE, 0);
    assert(ide.modal_kind == WSAP_MODAL_PROMPT && access(file, F_OK) == 0);
    wsap_modals_close(&ide);
    assert(access(file, F_OK) == 0 && !editor_document_modified(tab->editor->doc));
    assert(wui_tk_surface_finish(&surface));
    wsap_ide_destroy(&ide);
    wui_tk_font_done_session(fonts);
}

static wui_tk_widget *selected_project_row(wsap_ide *ide, wui_tk_widget *tree)
{
    wui_tk_widget *selected = NULL;
    size_t index = wsap_panels_project_row_index(tree->first_child);
    for (wui_tk_widget *row = tree->first_child; row; row = row->next_sibling) {
        assert(wsap_panels_project_row_index(row) == index);
        if (wui_tk_widget_style_pseudo(row) & WUI_TK_CSS_PSEUDO_CHECKED) {
            assert(!selected && ide->project_selected == index);
            selected = row;
        }
        ++index;
    }
    assert(selected && selected->bounds.y >= tree->bounds.y);
    assert(wui_tk_rect2i_end(selected->bounds).y <= wui_tk_rect2i_end(tree->bounds).y);
    return selected;
}

static void check_project_scroll(wsap_ide *ide, wui_tk_surface *surface, wui_tk_widget *tree,
                                 wui_tk_font_session *fonts, float scale)
{
    assert(wui_tk_widget_set_scroll_offset(tree, (wui_tk_vec2i){0}) == WUI_TK_OK);
    wui_tk_font_begin_frame(fonts, scale);
    wui_tk_surface_set_scale(surface, (wui_tk_css_scale_ctx){ .dpi_scale = scale });
    wui_tk_surface_resize(surface, wui_tk_vec2i_make(wui_tk_px(scale, 1120), wui_tk_px(scale, 600)));
    wui_tk_surface_prepare(surface);
    int height = tree->first_child->bounds.height;
    int count = (int)wsap_project_entry_count(ide->project);
    for (int step = 0; step < 2 * count; step += 7) {
        int target = step < count ? step : 2 * count - step;
        wui_tk_vec2i scroll = { 0, target * height + height / 3 };
        assert(wui_tk_widget_set_scroll_offset(tree, scroll) == WUI_TK_OK);
        wui_tk_surface_prepare(surface);
        assert(wui_tk_widget_child_count(tree) < 80);
        assert(tree->first_child->bounds.y <= tree->bounds.y + wui_tk_px(scale, 2));
        assert(wui_tk_rect2i_end(tree->last_child->bounds).y >=
               wui_tk_rect2i_end(tree->bounds).y - wui_tk_px(scale, 12));
        int top = tree->bounds.y + wui_tk_px(scale, 2) - wui_tk_widget_scroll_offset(tree).y;
        for (wui_tk_widget *w = tree->first_child; w; w = w->next_sibling) {
            size_t index = wsap_panels_project_row_index(w);
            assert(index < (size_t)count && w->bounds.height == height);
            assert(w->bounds.y == top + (int)index * height);
            assert(!!(wui_tk_widget_style_pseudo(w) & WUI_TK_CSS_PSEUDO_CHECKED) ==
                   (index == ide->project_selected));
        }
    }
}

#ifdef WSAP_HAS_LIBGIT2
/* The status is at the visible end of the row, and the name ends before it. */
static void check_row_status(const wui_tk_widget *tree, const wui_tk_widget *row, bool whole_name)
{
    const wui_tk_widget *status = row->last_child, *name = status->prev_sibling;
    wui_tk_str text = wui_tk_widget_text(status);
    assert(text.len == 1 && text.data[0] == 'M');
    int gap = wui_tk_rect2i_end(tree->bounds).x - wui_tk_rect2i_end(status->bounds).x;
    assert(gap >= wui_tk_widget_px(tree, WSAP_SCROLLBAR_LANE) && gap <= wui_tk_widget_px(tree, 14));
    assert(wui_tk_rect2i_end(name->bounds).x == status->bounds.x);
    int length = wui_tk_widget_measure((wui_tk_widget *)name, wui_tk_constraints_unbounded()).x;
    assert((name->bounds.width >= length) == whole_name);
}
#endif

static void test_large_project_tree(const char *root)
{
    char dir[PATH_MAX], src[PATH_MAX], dest[PATH_MAX], path[PATH_MAX], last[PATH_MAX];
    test_path_join(dir, sizeof(dir), root, "many");
    test_path_join(src, sizeof(src), dir, "files");
    test_path_join(dest, sizeof(dest), dir, "target");
    test_mkdir_p(src);
    test_mkdir_p(dest);
    for (int i = 0; i < 256; ++i) {
        char name[32];
        snprintf(name, sizeof(name), "unit%03d.c", i);
        test_path_join(path, sizeof(path), src, name);
        test_write_string(path, "test\n");
    }
    test_path_join(last, sizeof(last), dir, "very_long_name_that_extends_well_beyond_the_project_sidebar.c");
    test_write_string(last, "last\n");
#ifdef WSAP_HAS_LIBGIT2
    init_git_repo(dir);
    test_run_tool(dir, (const char *const[]){ "git", "add", ".", NULL });
    test_run_tool(dir, (const char *const[]){ "git", "commit", "-m", "initial", NULL });
    test_write_string(last, "changed\n");
#endif
    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    ide.settings.lsp_enabled = false;
    wui_tk_surface surface;
    wui_tk_font_session *fonts = show_panel_surface(&ide, &surface, (wui_tk_vec2i){2240, 1200});
    wsap_ide_open_folder(&ide, dir);
    assert(wsap_project_expand_all(ide.project));
    wsap_ide_focus_dock_panel(&ide, WSAP_PANEL_FILES);
    wui_tk_widget *tree = wsap_panels_project_tree(&ide);
    assert(tree && wsap_ide_open_file(&ide, last, 1, 1));
    wui_tk_font_begin_frame(fonts, 2);
    wui_tk_surface_set_scale(&surface, (wui_tk_css_scale_ctx){ .dpi_scale = 2 });
    wui_tk_surface_prepare(&surface);
    assert(wui_tk_widget_child_count(tree) < 80 && wsap_panels_project_row_index(tree->first_child) > 0);
    wui_tk_widget *row = selected_project_row(&ide, tree);
    assert(find_widget_containing(row, "very_long_name"));
#ifdef WSAP_HAS_LIBGIT2
    check_row_status(tree, row, false);
    /* The first frame after a scroll moves the status back to the edge. */
    assert(wui_tk_widget_set_scroll_offset(tree, (wui_tk_vec2i){40, wui_tk_widget_scroll_offset(tree).y}) == WUI_TK_OK);
    wui_tk_surface_prepare(&surface);
    assert(wui_tk_widget_scroll_offset(tree).x == 40);
    check_row_status(tree, row, false);
    assert(wui_tk_widget_set_scroll_offset(tree, (wui_tk_vec2i){INT32_MAX, wui_tk_widget_scroll_offset(tree).y}) == WUI_TK_OK);
    wui_tk_surface_prepare(&surface);
    check_row_status(tree, row, true);
    assert(wui_tk_widget_set_scroll_offset(tree, (wui_tk_vec2i){0, wui_tk_widget_scroll_offset(tree).y}) == WUI_TK_OK);
    wui_tk_surface_prepare(&surface);
    check_row_status(tree, row, false);
#endif
    assert(row->bounds.width > tree->bounds.width);
    for (const wui_tk_widget *r = tree->first_child; r; r = r->next_sibling)
        assert(r->bounds.width == row->bounds.width);
    wui_tk_widget *folder = find_widget_containing(tree, "target")->parent;
    wui_tk_vec2i point = wui_tk_vec2i_make(folder->bounds.x + 32, folder->bounds.y + 12);
    wsap_dnd_payload payload = { .kind = WSAP_DND_FILE };
    snprintf(payload.path, sizeof(payload.path), "%s", last);
    wsap_dnd_target drop = {0};
    assert(ide.dnd->cb.hit_test(&ide, point, &payload, &drop));
    assert(drop.kind == WSAP_DND_TARGET_TREE_DIR && !strcmp(drop.target_path, dest));
    assert(wui_tk_widget_set_scroll_offset(tree, (wui_tk_vec2i){INT32_MAX, INT32_MAX}) == WUI_TK_OK);
    assert(wui_tk_widget_scroll_offset(tree).x > 0);
    assert(wui_tk_rect2i_end(row->bounds).x == wui_tk_rect2i_end(tree->bounds).x);

    test_path_join(path, sizeof(path), src, "unit000.c");
    assert(wsap_ide_open_file(&ide, path, 1, 1));
    wui_tk_surface_prepare(&surface);
    assert(wui_tk_widget_scroll_offset(tree).x == 0);
    assert(find_widget_containing(selected_project_row(&ide, tree), "unit000.c"));
    assert(wsap_dispatch_action(&ide, WSAP_ACT_PANE_GO_BACK, NULL));
    wui_tk_surface_prepare(&surface);
    assert(find_widget_containing(selected_project_row(&ide, tree), "very_long_name"));

    /* Wayland can send the output scale after the first window layout. */
    wui_tk_font_begin_frame(fonts, 1);
    wui_tk_surface_set_scale(&surface, (wui_tk_css_scale_ctx){ .dpi_scale = 1 });
    wui_tk_surface_resize(&surface, (wui_tk_vec2i){1120, 600});
    wsap_panels_reveal_project_selection(&ide);
    wui_tk_surface_prepare(&surface);
    assert(selected_project_row(&ide, tree));
    wui_tk_font_begin_frame(fonts, 2);
    wui_tk_surface_set_scale(&surface, (wui_tk_css_scale_ctx){ .dpi_scale = 2 });
    wui_tk_surface_resize(&surface, (wui_tk_vec2i){2240, 1200});
    assert(selected_project_row(&ide, tree));

    /* Scrolling away from the selection must survive a scale change too. */
    assert(wui_tk_widget_set_scroll_offset(tree, (wui_tk_vec2i){0, 101 * 48 + 16}) == WUI_TK_OK);
    wui_tk_surface_prepare(&surface);
    wui_tk_font_begin_frame(fonts, 1.25f);
    wui_tk_surface_set_scale(&surface, (wui_tk_css_scale_ctx){ .dpi_scale = 1.25f });
    wui_tk_surface_resize(&surface, (wui_tk_vec2i){1400, 750});
    assert(wui_tk_widget_scroll_offset(tree).y == 101 * 30 + 10);
    wsap_panels_rebuild_left(&ide);
    tree = wsap_panels_project_tree(&ide);
    wui_tk_font_begin_frame(fonts, 2);
    wui_tk_surface_set_scale(&surface, (wui_tk_css_scale_ctx){ .dpi_scale = 2 });
    wui_tk_surface_resize(&surface, (wui_tk_vec2i){2240, 1200});
    assert(wui_tk_widget_scroll_offset(tree).y == 101 * 48 + 16);

    /* A distant selection can land at the bottom on the first frame. */
    wsap_panels_reset_project_scroll(&ide);
    wsap_panels_rebuild_left(&ide);
    tree = wsap_panels_project_tree(&ide);
    test_path_join(path, sizeof(path), src, "unit158.c");
    assert(wsap_ide_open_file(&ide, path, 1, 1));
    wui_tk_surface_prepare(&surface);
    assert(find_widget_containing(selected_project_row(&ide, tree), "unit158.c"));
    assert(tree->first_child->bounds.y <= tree->bounds.y);
    assert(wui_tk_rect2i_end(tree->last_child->bounds).y >= wui_tk_rect2i_end(tree->bounds).y);
    check_project_scroll(&ide, &surface, tree, fonts, 2.0f);
    check_project_scroll(&ide, &surface, tree, fonts, 1.25f);
    check_project_scroll(&ide, &surface, tree, fonts, 1.0f);
    assert(wui_tk_surface_finish(&surface));
    wsap_ide_destroy(&ide);
    wui_tk_font_done_session(fonts);
}

static void test_settings_in_splits(void)
{
    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    wui_tk_surface surface;
    wui_tk_font_session *fonts = show_panel_surface(&ide, &surface, (wui_tk_vec2i){ 910, 510 });
    wsap_tab *left = wsap_ide_open_special_tab(&ide, WSAP_ITEM_SETTINGS, "Settings", NULL);
    assert(left);
    wsap_ide_split_pane(&ide, WSAP_SPLIT_HORIZONTAL, false);
    wsap_tab *right = wsap_ide_open_special_tab(&ide, WSAP_ITEM_SETTINGS, "Settings", NULL);
    assert(right && right != left);
    wui_tk_widget *a = left->custom_root;
    wui_tk_widget *b = right->custom_root;
    wui_tk_widget *expand = find_widget_containing(a, "Toggle metrics");
    reveal_control(&surface, expand);
    assert(click_widget(&surface, expand));
    wui_tk_surface_prepare(&surface);
    wui_tk_widget *preset = find_widget_containing(a, "Minimal");
    wui_tk_widget *metric = find_toggle_by_id(a, "checkbox", WSAP_FPS_METRIC_LSP_STATS);
    assert(preset && metric);
    wui_tk_widget_focus(b);
    assert(wsap_ide_active_tab(&ide) == right);
    wui_tk_widget_focus(preset);
    assert(wsap_ide_active_tab(&ide) == left);
    wui_tk_widget_focus(b);
    wui_tk_widget_focus(metric);
    assert(wsap_ide_active_tab(&ide) == left);
    wsap_modals_open(&ide, WSAP_MODAL_THEMES);
    wsap_modals_close(&ide);
    assert(wui_tk_widget_has_focus(metric) && wsap_ide_active_tab(&ide) == left);
    wui_tk_surface_prepare(&surface);
    int appearance_offset = wui_tk_widget_scroll_offset(settings_body(a)).y;
    assert(appearance_offset > 0);
    wui_tk_widget *editor = find_widget_with_tooltip(a, "Editor");
    (void)click_widget(&surface, editor);
    assert(wsap_ide_active_tab(&ide) == left && wui_tk_widget_has_focus(editor));
    assert(wsap_panels_settings_nav_focused(&ide));
    assert(find_widget_containing(a, "Soft Wrap") && find_widget_containing(b, "Dark Mode"));
    press_key(&surface, WUI_TK_UI_KEY_DOWN, 0);
    assert(find_widget_containing(a, "Left Dock Open"));
    press_key(&surface, WUI_TK_UI_KEY_TAB, WUI_TK_UI_MOD_SHIFT);
    assert(wui_tk_widget_has_focus(editor));
    press_key(&surface, WUI_TK_UI_KEY_ENTER, 0);
    wui_tk_widget *body = settings_body(a);
    assert(wui_tk_widget_has_focus(body) && !wsap_panels_settings_nav_focused(&ide));
    press_key(&surface, WUI_TK_UI_KEY_TAB, 0);
    wui_tk_widget *decrease = find_widget_with_tooltip(body, "Decrease");
    assert(wui_tk_widget_has_focus(decrease));
    const char *theme = ide.theme->dark ? "One Light" : "One Dark";
    wsap_ide_apply_theme(&ide, theme);
    wui_tk_surface_prepare(&surface);
    assert(wui_tk_widget_has_focus(decrease) && find_widget_containing(b, theme));
    wsap_pane *pane = ide.active_pane;
    size_t index = pane->active_index;
    assert(wsap_ide_open_new_file(&ide));
    wsap_ide_activate_tab(&ide, pane, index);
    assert(wui_tk_widget_has_focus(decrease) && wsap_ide_active_tab(&ide) == left);
    press_key(&surface, WUI_TK_UI_KEY_LEFT, 0);
    assert(wui_tk_widget_has_focus(editor));

    /* Both copies display shared settings, each at its own scroll position. */
    (void)click_widget(&surface, find_widget_with_tooltip(b, "Editor"));
    assert(wsap_ide_active_tab(&ide) == right && find_widget_containing(b, "Soft Wrap"));
    wui_tk_widget *last = find_widget_containing(a, "Background Coloring")->parent->parent;
    wui_tk_widget *choice = find_widget_containing(last, "Indent Aware");
    wui_tk_widget *other_last = find_widget_containing(b, "Background Coloring")->parent->parent;
    wui_tk_widget *other_choice = find_widget_containing(other_last, "Indent Aware");
    assert(choice && other_choice);
    wui_tk_widget_focus(choice);
    wui_tk_surface_prepare(&surface);
    assert(wui_tk_widget_set_scroll_offset(body, (wui_tk_vec2i){ 0, INT32_MAX }) == WUI_TK_OK);
    int offset = wui_tk_widget_scroll_offset(body).y;
    assert(offset > 0);
    press_key(&surface, WUI_TK_UI_KEY_ENTER, 0);
    assert(wsap_ide_active_tab(&ide) == left && wui_tk_widget_has_focus(choice));
    assert(ide.settings.indent_guides.background_coloring == WSAP_GUIDE_COLORING_INDENT_AWARE);
    assert(strstr(choice->impl.style_class, " active") && strstr(other_choice->impl.style_class, " active"));
    assert(wui_tk_widget_scroll_offset(body).y == offset);
    assert(wui_tk_widget_scroll_offset(settings_body(b)).y == 0);

    press_key(&surface, WUI_TK_UI_KEY_LEFT, 0);
    press_key(&surface, WUI_TK_UI_KEY_LEFT, 0);
    assert(find_widget_containing(a, "Entry collapsed") && find_widget_containing(b, "Soft Wrap"));
    press_key(&surface, WUI_TK_UI_KEY_RIGHT, 0);
    assert(wui_tk_widget_scroll_offset(body).y == offset);
    press_key(&surface, WUI_TK_UI_KEY_HOME, 0);
    assert(wui_tk_widget_scroll_offset(body).y == appearance_offset && find_widget_containing(a, "Dark Mode"));
    press_key(&surface, WUI_TK_UI_KEY_TAB, 0);
    assert(wui_tk_widget_has_focus(editor) && wui_tk_widget_scroll_offset(body).y == offset);

    /* A command from another pane updates both switches before the next click. */
    bool wrap = ide.settings.soft_wrap;
    assert(wsap_dispatch_action(&ide, WSAP_ACT_EDITOR_TOGGLE_SOFT_WRAP, NULL));
    assert(ide.settings.soft_wrap != wrap);
    wui_tk_widget *toggle = find_toggle_by_id(b, "switch", 2u);
    assert(toggle && wui_tk_widget_scroll_into_view(toggle) == WUI_TK_OK);
    assert(click_widget(&surface, toggle));
    assert(wsap_ide_active_tab(&ide) == right && wui_tk_widget_has_focus(toggle));
    assert(ide.settings.soft_wrap == wrap && wui_tk_widget_scroll_offset(body).y == offset);
    assert(click_widget(&surface, toggle));
    assert(ide.settings.soft_wrap != wrap);

    press_key(&surface, WUI_TK_UI_KEY_ESCAPE, 0);
    assert(!ide.quit_requested && wsap_ide_active_tab(&ide) != right);
    wsap_panels_refresh_settings(&ide);
    assert(find_widget_containing(a, "Soft Wrap"));
    assert(wui_tk_surface_finish(&surface));
    wsap_ide_destroy(&ide);
    wui_tk_font_done_session(fonts);
}

static void press_button(wui_tk_widget *button)
{
    assert(button);
    wui_tk_ui_event key = wui_tk_ui_event_key((wui_tk_key_event){
        .key = WUI_TK_UI_KEY_ENTER, .action = WUI_TK_UI_KEY_PRESS, .pressed = true,
    }, 1);
    assert(wui_tk_widget_event(button, &key));
    key.data.key.action = WUI_TK_UI_KEY_RELEASE;
    key.data.key.pressed = false;
    assert(wui_tk_widget_event(button, &key));
}

static void press_panel_button(wui_tk_surface *surface, wui_tk_widget *body, const char *label)
{
    wui_tk_widget *button = find_widget_with_tooltip(body, label);
    assert(button);
    wui_tk_widget_focus(button);
    press_key(surface, WUI_TK_UI_KEY_ENTER, 0);
}

static void finish_pytest_worker(wsap_ide *ide, wui_tk_surface *surface)
{
    assert(ide->tests && ide->tests->io);
    for (int i = 0; ide->tests->io; ++i) {
        assert(i < 8000);
        wsap_ide_poll_io(ide);
        nanosleep(&(struct timespec){.tv_nsec = 1000000}, NULL);
    }
    assert(!ide->tests->message[0]);
    wui_tk_surface_prepare(surface);
}

static void test_pytest_finder(const char *root)
{
    const char *python = getenv("WSAP_TEST_PYTHON");
    char *venv = python && *python ? wsap_python_normalize_venv(python) : NULL;
    if (!venv) return;
    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    ide.settings.lsp_enabled = false;
    ide.settings.trust_all_worktrees = false;
    wui_tk_surface surface;
    wui_tk_font_session *fonts = show_panel_surface(&ide, &surface, wui_tk_vec2i_make(810, 630));
    char dir[PATH_MAX], path[PATH_MAX];
    test_path_join(dir, sizeof(dir), root, "test-finder");
    test_mkdir_p(dir);
    test_path_join(path, sizeof(path), dir, "test_delivery.py");
    test_write_string(path,
        "import pytest\n"
        "@pytest.fixture(params=[3, 7], ids=['express', 'standard'])\n"
        "def days(request): return request.param\n"
        "@pytest.mark.parametrize('count', [1, 100])\n"
        "def test_delivery(days, count): assert (days, count) == (7, 1)\n");
    wsap_ide_open_folder(&ide, dir);
    wsap_ide_set_python_venv(&ide, venv);
    free(venv);
    assert(!wsap_ide_active_tab(&ide));
    assert(wsap_dispatch_action(&ide, WSAP_ACT_PYTHON_SHOW_TESTS, NULL));
    assert(!ide.tests && ide.modal_kind == WSAP_MODAL_NONE);
    assert(wsap_dispatch_action(&ide, WSAP_ACT_PYTHON_DISCOVER_TESTS, NULL));
    assert(!ide.tests && ide.modal_kind == WSAP_MODAL_PROMPT && wsap_modals_confirm(&ide, false));
    finish_pytest_worker(&ide, &surface);
    struct wsap_pytest *run = ide.tests;
    assert(!run->path && run->count == 4 && !run->passed && !run->failed);
    wui_tk_input *filter = ide.dock_test_input;
    assert(filter && wui_tk_widget_has_focus(wui_tk_input_widget(filter)));
    const char *query = "days=7 count=1";
    wui_tk_ui_event input = wui_tk_ui_event_text(query, strlen(query), 0);
    assert(wui_tk_surface_dispatch(&surface, &input));
    assert(ide.test_selected < run->count && strstr(run->items[ide.test_selected].id, "[standard-1]"));
#ifdef __APPLE__
    press_key(&surface, WUI_TK_UI_KEY_ENTER, WUI_TK_UI_MOD_SUPER);
#else
    press_key(&surface, WUI_TK_UI_KEY_ENTER, WUI_TK_UI_MOD_CTRL);
#endif
    finish_pytest_worker(&ide, &surface);
    assert(ide.tests == run && run->passed == 1 && !run->failed && run->count == 4);
    assert(wui_tk_widget_has_focus(wui_tk_input_widget(filter)) && !strcmp(wui_tk_input_text(filter), query));
    press_key(&surface, WUI_TK_UI_KEY_ESCAPE, 0);
    assert(click_widget(&surface, find_widget_with_tooltip(ide.dock_bottom_body, "Run Test Case")));
    finish_pytest_worker(&ide, &surface);
    assert(ide.tests == run && run->passed == 1 && run->failed == 1 && run->count == 4);
    assert(ide.test_selected == 0 && run->items[0].status == WSAP_TEST_FAILED);
    assert(!wsap_ide_active_tab(&ide));
    assert(wui_tk_surface_finish(&surface));
    wsap_ide_destroy(&ide);
    wui_tk_font_done_session(fonts);
}

static void test_pytest_panel(const char *root)
{
    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    ide.settings.lsp_enabled = false;
    ide.settings.trust_all_worktrees = false;
    wui_tk_surface surface;
    wui_tk_font_session *fonts = show_panel_surface(&ide, &surface, wui_tk_vec2i_make(1164, 710));
    char path[PATH_MAX], dir[PATH_MAX];
    test_path_join(dir, sizeof(dir), root, "pytest-project");
    test_mkdir_p(dir);
    wsap_ide_open_folder(&ide, dir);
    test_path_join(path, sizeof(path), dir, "test_box.py");
    test_write_string(path, "# a\n# b\n# c\n");
    assert(wsap_dispatch_action(&ide, WSAP_ACT_PYTHON_SHOW_TESTS, NULL));
    wui_tk_widget *body = ide.dock_bottom_body;
    assert(find_widget_containing(body, "Open a Python test file"));
    struct wsap_pytest *run = ide.tests = calloc(1, sizeof(*run));
    assert(run);
    run->path = strdup(path);
    run->root = strdup(dir);
    run->count = run->total = 100;
    run->failed = 2;
    run->passed = run->count - run->failed;
    run->items = calloc(run->count, sizeof(*run->items));
    assert(run->items);
    for (size_t i = 0; i < run->count; ++i) {
        char id[96];
        snprintf(id, sizeof(id), "test_box.py::TestBox::test_volume[%zu]", i);
        run->items[i].id = strdup(id);
        run->items[i].line = 2;
        if (i == 49 || i == 99)
            run->items[i].params = strdup(i == 49 ? "color='red'\nsize=100" : "color='red'\nsize=1");
        if (i == 1 || i == 99) {
            run->items[i].status = WSAP_TEST_FAILED;
            run->items[i].line = 3;
            run->items[i].message = strdup("AssertionError in test_volume");
        }
    }
    ide.test_selected = 1;
    wsap_panels_rebuild_for(&ide, WSAP_PANEL_TESTS);
    assert(find_widget_containing(body, "AssertionError in test_volume"));
    assert(!find_widget_with_tooltip(body, run->items[99].id));
    wui_tk_surface_prepare(&surface);
    press_panel_button(&surface, body, "Next Failure");
    assert(ide.test_selected == 99 && find_widget_with_tooltip(body, run->items[99].id));
    wsap_tab *tab = wsap_ide_active_tab(&ide);
    assert(tab && !strcmp(tab->path, path) && wsap_editor_view_cursor_line(tab->editor) == 2);
    press_panel_button(&surface, body, "Previous Test Page");
    assert(ide.test_selected == 48);
    press_panel_button(&surface, body, run->items[50].id);
    assert(ide.test_selected == 50 && wsap_editor_view_cursor_line(tab->editor) == 1);
    wui_tk_input *filter = ide.dock_test_input;
    assert(filter && find_widget_with_tooltip(body, "Discover Tests"));
    assert(find_widget_with_tooltip(body, "Debug Test at Cursor"));
    wui_tk_widget_focus(wui_tk_input_widget(filter));
    const char *query = "VOLUME red";
    wui_tk_ui_event input = wui_tk_ui_event_text(query, strlen(query), 0);
    assert(wui_tk_surface_dispatch(&surface, &input));
    wui_tk_surface_prepare(&surface);
    assert(ide.dock_test_input == filter && wui_tk_widget_has_focus(wui_tk_input_widget(filter)));
    assert(find_widget_containing(body, "2 matches"));
    assert(find_widget_containing(body, "color='red' size=100"));
    assert(ide.test_selected == 49 && find_widget_with_tooltip(body, run->items[49].id));
    assert(!find_widget_with_tooltip(body, run->items[48].id));
    assert(find_widget_containing(body, "color='red'"));
    press_key(&surface, WUI_TK_UI_KEY_DOWN, 0);
    assert(ide.test_selected == 99);
    /* Refining a filter that still shows the same cases keeps the current selection. */
    input = wui_tk_ui_event_text(" size", 5, 0);
    assert(wui_tk_surface_dispatch(&surface, &input));
    assert(ide.test_selected == 99 && find_widget_containing(body, "2 matches"));
    press_key(&surface, WUI_TK_UI_KEY_UP, 0);
    assert(ide.test_selected == 49);
    press_key(&surface, WUI_TK_UI_KEY_ENTER, WUI_TK_UI_MOD_SHIFT);
    assert(wsap_dap_get_state(ide.dap) == WSAP_DAP_IDLE && strstr(ide.toast_text, "trusted folder"));
    ide.toast_text[0] = '\0';
#ifdef __APPLE__
    press_key(&surface, WUI_TK_UI_KEY_ENTER, WUI_TK_UI_MOD_SUPER);
#else
    press_key(&surface, WUI_TK_UI_KEY_ENTER, WUI_TK_UI_MOD_CTRL);
#endif
    assert(!run->io && strstr(ide.toast_text, "trusted folder"));
    wui_tk_widget *first = find_widget_with_tooltip(body, run->items[49].id);
    wui_tk_widget *play = find_widget_with_tooltip(body, "Run Test Case");
    wui_tk_widget *debug = find_widget_with_tooltip(body, "Debug Test Case");
    assert(first && play && debug && play->bounds.width > 0 && debug->bounds.width > 0);
    assert(first->bounds.x + first->bounds.width <= play->bounds.x);
    assert(play->bounds.x + play->bounds.width <= debug->bounds.x);
    assert(click_widget(&surface, play) && !run->io);
    assert(click_widget(&surface, debug) && wsap_dap_get_state(ide.dap) == WSAP_DAP_IDLE);
    wui_tk_widget_focus(wui_tk_input_widget(filter));
    wui_tk_input_select_all(filter);
    query = "size=1";
    input = wui_tk_ui_event_text(query, strlen(query), 0);
    assert(wui_tk_surface_dispatch(&surface, &input));
    assert(ide.test_selected == 99 && !find_widget_with_tooltip(body, run->items[49].id));
    assert(find_widget_containing(body, "1 match"));
    wui_tk_input_select_all(filter);
    query = "color=Red size=100";
    input = wui_tk_ui_event_text(query, strlen(query), 0);
    assert(wui_tk_surface_dispatch(&surface, &input));
    assert(ide.test_selected == 49 && !find_widget_with_tooltip(body, run->items[99].id));
    /* New results can arrive while the user is filtering a large project. */
    run->items = realloc(run->items, (run->count + 1) * sizeof(*run->items));
    assert(run->items);
    run->items[run->count++] = (struct wsap_test_result){
        .id = strdup("test_box.py::test_volume[late]"), .line = 2,
        .params = strdup("color='red'\nsize=100"), .status = WSAP_TEST_DISCOVERED,
    };
    run->capacity = run->total = run->count;
    wsap_panels_rebuild_for(&ide, WSAP_PANEL_TESTS);
    assert(find_widget_containing(body, "2 matches") && ide.test_selected == 49);
    press_key(&surface, WUI_TK_UI_KEY_DOWN, 0);
    assert(ide.test_selected == 100);
    wui_tk_input_select_all(filter);
    query = "nothing matches";
    input = wui_tk_ui_event_text(query, strlen(query), 0);
    assert(wui_tk_surface_dispatch(&surface, &input));
    assert(find_widget_containing(body, "No tests match") && ide.test_selected == SIZE_MAX);
    press_key(&surface, WUI_TK_UI_KEY_ESCAPE, 0);
    assert(!*wui_tk_input_text(filter) && ide.test_selected == 0);
    press_key(&surface, WUI_TK_UI_KEY_ENTER, 0);
    assert(wsap_editor_view_cursor_line(tab->editor) == 1);
    assert(!wsap_settings_is_path_trusted(&ide.settings, dir));
    assert(wsap_dispatch_action(&ide, WSAP_ACT_PYTHON_RERUN_FAILED_TESTS, NULL));
    assert(ide.tests == run && !run->io);
    wsap_ide_close_folder(&ide, 0);
    assert(!ide.tests);
    assert(wui_tk_surface_finish(&surface));
    wsap_ide_destroy(&ide);
    wui_tk_font_done_session(fonts);
}

#ifdef WSAP_HAS_LIBGIT2
static void assert_git_file(const char *file, const char *expected)
{
    char *bytes = editor_file_read(file, NULL);
    assert(bytes && !strcmp(bytes, expected));
    free(bytes);
}

static void assert_tab_text(const wsap_tab *tab, const char *expected)
{
    char *bytes = editor_text_dup(editor_document_text(tab->editor->doc), NULL);
    assert(bytes && !strcmp(bytes, expected));
    free(bytes);
}

static void init_git_fixture(const char *root, const char *name, char *repo, char *file)
{
    test_path_join(repo, PATH_MAX, root, name);
    init_git_repo(repo);
    test_path_join(file, PATH_MAX, repo, "example.txt");
    test_write_string(file, "base\n");
    test_run_tool(repo, (const char *const[]){ "git", "add", "example.txt", NULL });
    test_run_tool(repo, (const char *const[]){ "git", "commit", "-m", "initial", NULL });
    test_write_string(file, "base\nmodified\n");
}

static void assert_git_selection(wsap_ide *ide, const char *expected, bool staged)
{
    bool selected_staged;
    char path[PATH_MAX];
    assert(wsap_panels_git_selected_path(ide, path, sizeof(path), &selected_staged));
    assert(!strcmp(path, expected) && selected_staged == staged);
}

static void test_branch_filter(const char *root)
{
    char repo[PATH_MAX], file[PATH_MAX];
    init_git_fixture(root, "filter", repo, file);
    test_run_tool(repo, (const char *const[]){"git", "update-ref", "refs/remotes/origin/main", "HEAD", NULL});
    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    wui_tk_surface surface;
    wui_tk_font_session *fonts = show_panel_surface(&ide, &surface, (wui_tk_vec2i){960, 640});
    wsap_ide_open_folder(&ide, repo);
    assert(wsap_dispatch_action(&ide, WSAP_ACT_BRANCH_PICKER_TOGGLE_FILTER_MENU, NULL));
    assert(ide.branch_filter == 0 && ide.picker_count == 3);
    assert(!strcmp(ide.picker_items[1].label, "Local branches"));
    press_key(&surface, WUI_TK_UI_KEY_DOWN, 0);
    press_key(&surface, WUI_TK_UI_KEY_ENTER, 0);
    assert(ide.modal_kind == WSAP_MODAL_BRANCHES && ide.branch_filter == 1);
    assert(!strcmp(ide.toast_text, "Branches: Local"));
    assert(ide.picker_count == 1 && !strcmp(ide.picker_items[0].label, "main"));
    snprintf(ide.modal_query, sizeof(ide.modal_query), "mai");
    wui_tk_input_set_text(ide.modal_input, ide.modal_query);
#ifdef __APPLE__
    const uint32_t modifier = WUI_TK_UI_MOD_SUPER;
#else
    const uint32_t modifier = WUI_TK_UI_MOD_CTRL;
#endif
    press_stroke(&surface, (wui_tk_key_event){.key = WUI_TK_UI_KEY_CHAR, .keycode = 'k', .mods = modifier});
    assert(ide.branch_filter == 1 && ide.picker_count == 3 && ide.picker_selected == 1);
    press_key(&surface, WUI_TK_UI_KEY_DOWN, 0);
    press_key(&surface, WUI_TK_UI_KEY_ESCAPE, 0);
    assert(ide.modal_kind == WSAP_MODAL_BRANCHES && ide.branch_filter == 1);
    assert(!strcmp(ide.modal_query, "mai") && !strcmp(wui_tk_input_text(ide.modal_input), "mai"));
    press_stroke(&surface, (wui_tk_key_event){.key = WUI_TK_UI_KEY_CHAR, .keycode = 'i',
                                              .mods = modifier | WUI_TK_UI_MOD_SHIFT});
    assert(ide.branch_filter == 2 && ide.picker_count == 1);
    assert(!strcmp(ide.toast_text, "Branches: Remote"));
    assert(!strcmp(ide.picker_items[0].label, "origin/main"));
    assert(!strcmp(ide.modal_query, "mai"));
    assert(wsap_dispatch_action(&ide, WSAP_ACT_BRANCH_PICKER_CYCLE_BRANCH_FILTER, NULL));
    assert(ide.picker_count == 2 && ide.branch_filter == 0);
    wsap_modals_close(&ide);
    assert(wui_tk_surface_finish(&surface));
    wsap_ide_destroy(&ide);
    wui_tk_font_done_session(fonts);
}

static void test_git_keyboard(const char *root)
{
    char repo[PATH_MAX], file[PATH_MAX], added[PATH_MAX];
    init_git_fixture(root, "keyboard", repo, file);
    test_path_join(added, sizeof(added), repo, "new.txt");
    test_write_string(added, "untracked\n");
    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    wui_tk_surface surface;
    wui_tk_font_session *fonts = show_panel_surface(&ide, &surface, (wui_tk_vec2i){1220, 760});
    wsap_ide_open_folder(&ide, repo);
    wsap_tab *source = wsap_ide_open_file(&ide, file, 1, 1);
    assert(source);
    wsap_ide_focus_dock_panel(&ide, WSAP_PANEL_GIT);
    wui_tk_input *draft = ide.dock_commit_input;
    wui_tk_input_set_text(draft, "Keep the draft");
    press_key(&surface, WUI_TK_UI_KEY_DOWN, 0);
    assert(wui_tk_widget_has_focus(ide.dock_git_change));
    assert_git_selection(&ide, "example.txt", false);
    wui_tk_widget *first = ide.dock_git_change;
    press_key(&surface, WUI_TK_UI_KEY_DOWN, 0);
    assert_git_selection(&ide, "new.txt", false);
    assert(wui_tk_widget_has_focus(ide.dock_git_change) && !wui_tk_widget_is_focusable(first));
    assert(wui_tk_color_eq(wui_tk_widget_resolved_style(ide.dock_git_change)->border_color, ide.theme->accent));
    assert(!wui_tk_color_eq(wui_tk_widget_resolved_style(first)->border_color, ide.theme->accent));
    assert(wsap_dispatch_action(&ide, WSAP_ACT_WORKSPACE_COPY_RELATIVE_PATH, NULL));
    assert(!strcmp(ide.toast_text, "new.txt"));
    assert(wsap_dispatch_action(&ide, WSAP_ACT_WORKSPACE_COPY_PATH, NULL));
    assert(!strcmp(ide.toast_text, added));
    press_key(&surface, WUI_TK_UI_KEY_HOME, 0);
    assert(ide.dock_git_change == first && wui_tk_widget_has_focus(first));
    assert(wsap_dispatch_action(&ide, WSAP_ACT_GIT_PANEL_EXPAND_SELECTED_ENTRY, NULL));
    assert(wui_tk_widget_has_focus(ide.dock_git_change));
    press_key(&surface, WUI_TK_UI_KEY_DOWN, 0);
    assert_git_selection(&ide, "new.txt", false);
    press_key(&surface, WUI_TK_UI_KEY_ESCAPE, 0);
    assert(wui_tk_widget_has_focus(wui_tk_input_widget(draft)));
    assert(wsap_dispatch_action(&ide, WSAP_ACT_GIT_PANEL_ACTIVATE_HISTORY_TAB, NULL));
    await_history(&ide, &surface);
    assert(ide.git_tab == 1 && !ide.dock_git_change && wsap_ide_active_tab(&ide) == source);
    assert(wui_tk_widget_has_focus(wui_tk_input_widget(ide.dock_history_input)));
    press_key(&surface, WUI_TK_UI_KEY_DOWN, 0);
    assert(wui_tk_widget_has_focus(ide.dock_git_commit));
    press_key(&surface, WUI_TK_UI_KEY_ESCAPE, 0);
    assert(wui_tk_widget_has_focus(wui_tk_input_widget(ide.dock_history_input)));
    assert(wsap_dispatch_action(&ide, WSAP_ACT_GIT_PANEL_ACTIVATE_CHANGES_TAB, NULL));
    assert(!ide.git_tab && !ide.dock_git_commit && ide.dock_commit_input == draft);
    assert(wui_tk_widget_has_focus(wui_tk_input_widget(draft)));
    assert(!strcmp(wui_tk_input_text(draft), "Keep the draft"));
    press_key(&surface, WUI_TK_UI_KEY_DOWN, 0);
    press_key(&surface, WUI_TK_UI_KEY_ENTER, WUI_TK_UI_MOD_ALT);
    assert(!strcmp(wsap_ide_active_tab(&ide)->path, added));
    assert(wsap_dispatch_action(&ide, WSAP_ACT_GIT_PANEL_FOCUS_CHANGES, NULL));
    assert(wui_tk_widget_has_focus(ide.dock_git_change));
    wui_tk_key_event space = { .key = WUI_TK_UI_KEY_CHAR, .text = ' ' };
    press_stroke(&surface, space);
    assert_git_selection(&ide, "new.txt", true);
    assert(wui_tk_widget_has_focus(ide.dock_git_change));
    press_stroke(&surface, (wui_tk_key_event){ .key = WUI_TK_UI_KEY_CHAR, .keycode = ' ' });
    assert_git_selection(&ide, "new.txt", false);
    assert(wui_tk_widget_has_focus(ide.dock_git_change));
    assert(wsap_keymap_add_binding(ide.keymap, "ChangesList", "space", "workspace::CopyRelativePath",
                                   NULL, true, NULL));
    press_stroke(&surface, space);
    assert_git_selection(&ide, "new.txt", false);
    assert(!strcmp(ide.toast_text, "new.txt"));
    assert(!strcmp(wui_tk_input_text(draft), "Keep the draft"));
    press_key(&surface, WUI_TK_UI_KEY_UP, 0);
    press_key(&surface, WUI_TK_UI_KEY_ENTER, 0);
    check_clean_diff(&ide, "modified");
    assert(wui_tk_surface_finish(&surface));
    wsap_ide_destroy(&ide);
    wui_tk_font_done_session(fonts);
}

static void press_ctrl(wui_tk_surface *surface, char key)
{
    press_stroke(surface, (wui_tk_key_event){ .key = WUI_TK_UI_KEY_CHAR, .text = (uint32_t)key,
                                              .keycode = (uint32_t)key, .mods = WUI_TK_UI_MOD_CTRL });
}

static void test_git_jump_history(const char *root)
{
    char repo[PATH_MAX], file[PATH_MAX], other[PATH_MAX];
    init_git_fixture(root, "jumps", repo, file);
    for (int i = 0; i < 30; ++i)
        test_run_tool(repo, (const char *const[]){ "git", "commit", "--allow-empty", "-m", "empty", NULL });
    test_run_tool(repo, (const char *const[]){ "git", "commit", "-am", "second", NULL });
    test_path_join(other, sizeof(other), repo, "other.txt");
    test_write_string(other, "other\n");
    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    ide.settings.lsp_enabled = false;
    ide.settings.vim_mode = true;
    wui_tk_surface surface;
    wui_tk_font_session *fonts = show_panel_surface(&ide, &surface, (wui_tk_vec2i){1220, 760});
    wsap_ide_open_folder(&ide, repo);
    assert(wsap_ide_open_file(&ide, other, 1, 1));
    wsap_tab *source = wsap_ide_open_file(&ide, file, 2, 3);
    assert(source);

    /* A commit opened from History returns to its row, then to the file. */
    assert(wsap_dispatch_action(&ide, WSAP_ACT_GIT_PANEL_ACTIVATE_HISTORY_TAB, NULL));
    await_history(&ide, &surface);
    press_key(&surface, WUI_TK_UI_KEY_DOWN, 0);
    press_ctrl(&surface, 'o');
    assert(wsap_ide_active_tab(&ide) == source && wui_tk_widget_has_focus(&source->editor->widget));
    assert(wsap_dispatch_action(&ide, WSAP_ACT_GIT_PANEL_ACTIVATE_HISTORY_TAB, NULL));
    press_key(&surface, WUI_TK_UI_KEY_DOWN, 0);
    press_key(&surface, WUI_TK_UI_KEY_END, 0);
    char initial[41];
    snprintf(initial, sizeof(initial), "%s", ide.git_history_selected);
    press_key(&surface, WUI_TK_UI_KEY_ENTER, 0);
    wsap_tab *commit = check_clean_diff(&ide, "base");
    assert(!strcmp(commit->commit_hash, initial) && wui_tk_widget_has_focus(&commit->editor->widget));
    press_ctrl(&surface, 'o');
    assert(ide.focus_part == WSAP_FOCUS_GIT_PANEL && ide.git_tab == 1);
    assert(wui_tk_widget_has_focus(ide.dock_git_commit) && !strcmp(ide.git_history_selected, initial));
    press_ctrl(&surface, 'i');
    assert(wsap_ide_active_tab(&ide) == commit && wui_tk_widget_has_focus(&commit->editor->widget));
    press_ctrl(&surface, 'o');
    press_ctrl(&surface, 'o');
    assert(wsap_ide_active_tab(&ide) == source && wui_tk_widget_has_focus(&source->editor->widget));
    const struct wsap_cursor *caret = wsap_cursors_primary_const(&source->editor->cursors);
    assert(caret->head == strlen("base\nmo"));
    press_ctrl(&surface, 'i');
    assert(wui_tk_widget_has_focus(ide.dock_git_commit));

    /* The same commit opens again from the row. The panel can be closed or on
     * another tab when the jump returns to it. */
    press_key(&surface, WUI_TK_UI_KEY_ENTER, 0);
    assert(wsap_ide_active_tab(&ide) == commit);
    ide.git_tab = 0;
    wsap_ide_close_dock(&ide, wsap_ide_dock_of_panel(&ide, WSAP_PANEL_GIT));
    wsap_ide_focus_active_content(&ide);
    press_ctrl(&surface, 'o');
    assert(ide.git_tab == 1 && wui_tk_widget_has_focus(ide.dock_git_commit));
    assert(!strcmp(ide.git_history_selected, initial));
    wui_tk_rect2i row = ide.dock_git_commit->bounds, list = ide.dock_git_commit->parent->bounds;
    assert(row.height > 0 && row.y >= list.y && wui_tk_rect2i_end(row).y <= wui_tk_rect2i_end(list).y);

    /* The mouse takes the same path. */
    press_key(&surface, WUI_TK_UI_KEY_HOME, 0);
    assert(click_widget(&surface, find_widget_containing(ide.dock_left_body, "second")));
    wsap_tab *second = check_clean_diff(&ide, "modified");
    assert(second != commit);
    press_ctrl(&surface, 'o');
    assert(wui_tk_widget_has_focus(ide.dock_git_commit));
    assert(!strcmp(ide.git_history_selected, second->commit_hash));

    wsap_ide_activate_tab(&ide, ide.active_pane, 1);
    assert(wsap_ide_active_tab(&ide) == source);
    wsap_ide_open_git_graph(&ide);
    wsap_tab *graph = wsap_ide_active_tab(&ide);
    assert(graph && graph->graph_view);
    press_key(&surface, WUI_TK_UI_KEY_HOME, 0);
    press_key(&surface, WUI_TK_UI_KEY_ENTER, 0);
    assert(wsap_ide_active_tab(&ide) == second);
    press_ctrl(&surface, 'o');
    assert(wsap_ide_active_tab(&ide) == graph && wui_tk_widget_has_focus(&graph->graph_view->widget));
    press_ctrl(&surface, 'o');
    assert(wsap_ide_active_tab(&ide) == source);

    test_write_string(file, "base\nmodified\nagain\n");
    assert(wsap_dispatch_action(&ide, WSAP_ACT_GIT_PANEL_FOCUS_CHANGES, NULL));
    wsap_panels_git_refresh(&ide, WSAP_ACT_GIT_PANEL_FIRST_ENTRY);
    assert_git_selection(&ide, "example.txt", false);
    press_key(&surface, WUI_TK_UI_KEY_ENTER, 0);
    check_clean_diff(&ide, "again");
    press_ctrl(&surface, 'o');
    assert(!ide.git_tab && wui_tk_widget_has_focus(ide.dock_git_change));
    assert_git_selection(&ide, "example.txt", false);
    press_ctrl(&surface, 'o');
    assert(wsap_ide_active_tab(&ide) == source && wui_tk_widget_has_focus(&source->editor->widget));

    assert(wui_tk_surface_finish(&surface));
    wsap_ide_destroy(&ide);
    wui_tk_font_done_session(fonts);
}

static void test_git_remote_buttons(const char *root)
{
    char repo[PATH_MAX], file[PATH_MAX], remote[PATH_MAX];
    init_git_fixture(root, "local", repo, file);
    char other[PATH_MAX];
    init_git_fixture(root, "remote", remote, other);
    test_run_tool(repo, (const char *const[]){ "git", "remote", "add", "origin", remote, NULL });

    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    wui_tk_surface surface;
    wui_tk_font_session *fonts = show_panel_surface(&ide, &surface, (wui_tk_vec2i){1220, 760});
    wsap_ide_open_folder(&ide, repo);
    wsap_ide_focus_dock_panel(&ide, WSAP_PANEL_GIT);
    wui_tk_widget *body = wsap_dock_body_for(&ide, ide.focused_dock);
    assert(click_widget(&surface, find_widget_with_tooltip(body, "Collapse Changes")));
    assert(!find_widget_containing(body, "example.txt"));
    assert(click_widget(&surface, find_widget_with_tooltip(body, "Expand Changes")));
    assert(click_widget(&surface, find_widget_with_tooltip(body, "Stage File")));
    assert_git_selection(&ide, "example.txt", true);
    assert(click_widget(&surface, find_widget_with_tooltip(body, "Unstage File")));
    assert_git_selection(&ide, "example.txt", false);
    assert(click_widget(&surface, find_widget_with_tooltip(body, "Open File")));
    assert(wsap_ide_active_tab(&ide) && !strcmp(wsap_ide_active_tab(&ide)->path, file));
    wsap_ide_focus_dock_panel(&ide, WSAP_PANEL_GIT);
    for (int i = 0; i < 2; i++) {
        if (!i) assert(click_widget(&surface, find_widget_containing(body, "Fetch")));
        else assert(wsap_dispatch_action(&ide, WSAP_ACT_GIT_FETCH, NULL));
        assert(strstr(ide.toast_text, "Fetching"));
        assert(wsap_dispatch_action(&ide, WSAP_ACT_GIT_PULL, NULL));
        assert(strstr(ide.toast_text, "already running"));
        for (int tick = 0; tick < 3000 && strstr(ide.toast_text, "already running"); tick++) {
            nanosleep(&(struct timespec){ .tv_nsec = 1000000 }, NULL);
            wui_tk_surface_tick(&surface, (uint64_t)(i * 3000 + tick + 1) * 40);
            wui_tk_surface_prepare(&surface);
        }
        assert(strstr(ide.toast_text, "Git fetch succeeded"));
    }
    assert(wui_tk_surface_finish(&surface));
    wsap_ide_destroy(&ide);
    wui_tk_font_done_session(fonts);
}

static void test_git_line_selection(const char *root)
{
    char repo[PATH_MAX], file[PATH_MAX];
    init_git_fixture(root, "selected-lines", repo, file);
    test_write_string(file, "base\nfirst\nsecond\n");
    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    ide.settings.lsp_enabled = false;
    wsap_ide_build_ui(&ide);
    wsap_ide_open_folder(&ide, repo);
    wsap_tab *tab = wsap_ide_open_file(&ide, file, 1, 1);
    assert(tab && tab->editor);
    wsap_cursors_set(&tab->editor->cursors, 11, 5);
    assert(wsap_dispatch_action(&ide, WSAP_ACT_GIT_STAGE_RANGE, NULL));
    wsap_git_diff staged = {0};
    assert(wsap_git_diff_file(ide.git, "example.txt", true, &staged) == WSAP_GIT_OK);
    assert(staged.patch && strstr(staged.patch, "+first\n") && !strstr(staged.patch, "+second"));
    wsap_git_diff_free(&staged);
    wsap_ide_destroy(&ide);
}

static void test_git_selection(const char *root)
{
    char repo[PATH_MAX], file[PATH_MAX], earlier[PATH_MAX];
    init_git_fixture(root, "selection", repo, file);
    test_path_join(earlier, sizeof(earlier), repo, "a.txt");
    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    ide.settings.lsp_enabled = false;
    wsap_ide_build_ui(&ide);
    wsap_ide_open_folder(&ide, repo);
    wsap_ide_focus_dock_panel(&ide, WSAP_PANEL_GIT);
    assert(wsap_dispatch_action(&ide, WSAP_ACT_GIT_PANEL_NEXT_ENTRY, NULL));
    assert_git_selection(&ide, "example.txt", false);
    test_write_string(earlier, "new file\n");
    assert(wsap_dispatch_action(&ide, WSAP_ACT_GIT_STAGE_FILE, NULL));
    wsap_git_status_entry *entries = NULL;
    size_t count = 0;
    assert(wsap_git_status(ide.git, &entries, &count) == WSAP_GIT_OK && count == 2);
    assert(!strcmp(entries[1].path, "example.txt"));
    assert((entries[1].status_flags & WSAP_GIT_STATUS_STAGED) != 0);
    assert((entries[0].status_flags & WSAP_GIT_STATUS_UNTRACKED) != 0);
    wsap_git_status_free(entries, count);
    assert_git_selection(&ide, "example.txt", true);
    test_write_string(file, "partially staged\n");
    wsap_panels_rebuild_for(&ide, WSAP_PANEL_GIT);
    assert(wsap_dispatch_action(&ide, WSAP_ACT_GIT_PANEL_FIRST_ENTRY, NULL));
    assert_git_selection(&ide, "example.txt", true);
    wui_tk_widget *staged = ide.dock_git_change;
    assert(staged && (wui_tk_widget_style_pseudo(staged) & WUI_TK_CSS_PSEUDO_CHECKED));
    assert(wsap_dispatch_action(&ide, WSAP_ACT_GIT_PANEL_NEXT_ENTRY, NULL));
    assert_git_selection(&ide, "example.txt", false);
    assert(ide.dock_git_change != staged && !(wui_tk_widget_style_pseudo(staged) & WUI_TK_CSS_PSEUDO_CHECKED));
    assert(staged->parent == ide.dock_git_change->parent);
    assert(wsap_dispatch_action(&ide, WSAP_ACT_GIT_PANEL_NEXT_ENTRY, NULL));
    assert_git_selection(&ide, "a.txt", false);
    assert(wsap_dispatch_action(&ide, WSAP_ACT_GIT_PANEL_NEXT_ENTRY, NULL));
    assert_git_selection(&ide, "a.txt", false);
    assert(wsap_dispatch_action(&ide, WSAP_ACT_GIT_PANEL_FIRST_ENTRY, NULL));
    assert(ide.dock_git_change == staged && (wui_tk_widget_style_pseudo(staged) & WUI_TK_CSS_PSEUDO_CHECKED));
    assert(wsap_dispatch_action(&ide, WSAP_ACT_GIT_TOGGLE_STAGED, NULL));
    assert(wsap_git_status(ide.git, &entries, &count) == WSAP_GIT_OK && count == 2);
    assert(!(entries[1].status_flags & WSAP_GIT_STATUS_STAGED));
    wsap_git_status_free(entries, count);
    assert_git_selection(&ide, "example.txt", false);
    test_write_string(file, "base\n");
    assert(wsap_dispatch_action(&ide, WSAP_ACT_GIT_STAGE_FILE, NULL));
    assert(wsap_git_status(ide.git, &entries, &count) == WSAP_GIT_OK && count == 1);
    assert(entries[0].status_flags & WSAP_GIT_STATUS_UNTRACKED);
    wsap_git_status_free(entries, count);

    for (int i = 0; i < 260; ++i) {
        char name[24], path[PATH_MAX];
        snprintf(name, sizeof(name), "extra%03d.txt", i);
        test_path_join(path, sizeof(path), repo, name);
        test_write_string(path, "new\n");
    }
    wsap_panels_rebuild_for(&ide, WSAP_PANEL_GIT);
    assert(wsap_dispatch_action(&ide, WSAP_ACT_GIT_PANEL_LAST_ENTRY, NULL));
    assert_git_selection(&ide, "extra259.txt", false);
    assert(wsap_dispatch_action(&ide, WSAP_ACT_GIT_PANEL_PREVIOUS_ENTRY, NULL));
    assert_git_selection(&ide, "extra258.txt", false);
    assert(wsap_dispatch_action(&ide, WSAP_ACT_GIT_PANEL_FIRST_ENTRY, NULL));
    assert_git_selection(&ide, "a.txt", false);
    wsap_ide_destroy(&ide);
}

static void test_git_discard_commands(const char *root)
{
    char repo[PATH_MAX], file[PATH_MAX], added[PATH_MAX], nested[PATH_MAX], folder[PATH_MAX];
    init_git_fixture(root, "discard-commands", repo, file);
    test_path_join(added, sizeof(added), repo, "draft.txt");
    test_path_join(folder, sizeof(folder), repo, "notes");
    test_mkdir_p(folder);
    test_path_join(nested, sizeof(nested), folder, "nested.txt");
    test_write_string(added, "first\n");
    test_write_string(nested, "second\n");
    wsap_ide ide;
    assert(wsap_ide_init(&ide, false));
    ide.settings.lsp_enabled = false;
    wui_tk_surface surface;
    wui_tk_font_session *fonts = show_panel_surface(&ide, &surface, (wui_tk_vec2i){1220, 760});
    wsap_ide_open_folder(&ide, repo);
    assert(wsap_ide_open_file(&ide, file, 1, 1));
    wsap_ide_focus_dock_panel(&ide, WSAP_PANEL_GIT);
    press_key(&surface, WUI_TK_UI_KEY_DOWN, 0);
    assert_git_selection(&ide, "example.txt", false);

    press_delete_shortcut(&surface);
    assert(ide.modal_kind == WSAP_MODAL_PROMPT);
    assert_git_file(file, "base\nmodified\n");
    press_key(&surface, WUI_TK_UI_KEY_ESCAPE, 0);
    assert_git_file(file, "base\nmodified\n");
    press_key(&surface, WUI_TK_UI_KEY_DELETE, 0);
    assert(ide.modal_kind == WSAP_MODAL_PROMPT);
    wsap_modals_close(&ide);

    press_ctrl(&surface, 'g');
    press_key(&surface, WUI_TK_UI_KEY_BACKSPACE, WUI_TK_UI_MOD_SHIFT);
    assert(ide.modal_kind == WSAP_MODAL_PROMPT);
    assert_git_file(added, "first\n");
    assert_git_file(nested, "second\n");
    assert(find_widget_containing(ide.modal_list, "notes/nested.txt"));
    wsap_modals_close(&ide);
    assert_git_file(added, "first\n");
    assert_git_file(nested, "second\n");

    assert(wsap_dispatch_action(&ide, WSAP_ACT_GIT_TRASH_UNTRACKED_FILES, NULL));
    test_write_string(nested, "changed after review\n");
    assert(wsap_modals_confirm(&ide, false));
    assert_git_file(nested, "changed after review\n");
    assert_git_file(added, "first\n");
    assert(wsap_dispatch_action(&ide, WSAP_ACT_GIT_TRASH_UNTRACKED_FILES, NULL));
    assert(wsap_modals_confirm(&ide, false));
    assert(access(added, F_OK) != 0 && access(nested, F_OK) != 0);
#ifndef _WIN32
    char trash[PATH_MAX];
    test_path_join(trash, sizeof(trash), root, "data/Trash/files/draft.txt");
    assert_git_file(trash, "first\n");
    test_path_join(trash, sizeof(trash), root, "data/Trash/files/nested.txt");
    assert_git_file(trash, "changed after review\n");
#endif
    assert_git_file(file, "base\nmodified\n");

    assert(wsap_dispatch_action(&ide, WSAP_ACT_GIT_RESTORE_TRACKED_FILES, NULL));
    assert(ide.modal_kind == WSAP_MODAL_PROMPT);
    wsap_modals_close(&ide);
    assert_git_file(file, "base\nmodified\n");
    assert(wsap_dispatch_action(&ide, WSAP_ACT_GIT_RESTORE_TRACKED_FILES, NULL));
    assert(wsap_git_stage_file(ide.git, "example.txt") == WSAP_GIT_OK);
    test_write_string(file, "modified after staging\n");
    assert(wsap_modals_confirm(&ide, false));
    assert_git_file(file, "modified after staging\n");
    restore_fixture_time(file);
    assert(wsap_dispatch_action(&ide, WSAP_ACT_GIT_RESTORE_TRACKED_FILES, NULL));
    test_write_string(file, "modified AFTER staging\n");
    restore_fixture_time(file);
    assert(wsap_modals_confirm(&ide, false));
    assert_git_file(file, "modified AFTER staging\n");
    assert(wsap_dispatch_action(&ide, WSAP_ACT_GIT_RESTORE_TRACKED_FILES, NULL));
    assert(wsap_modals_confirm(&ide, false));
    assert_git_file(file, "base\nmodified\n");
    assert(wui_tk_surface_finish(&surface));
    wsap_ide_destroy(&ide);
    wui_tk_font_done_session(fonts);
}

static void test_git_discard(const char *root)
{
    char repo[PATH_MAX], file[PATH_MAX], other[PATH_MAX], second[PATH_MAX];
    init_git_fixture(root, "discard", repo, file);
    init_git_fixture(root, "other", other, second);
    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    ide.settings.lsp_enabled = false;
    wui_tk_surface surface;
    wui_tk_font_session *fonts = show_panel_surface(&ide, &surface, (wui_tk_vec2i){1220, 760});
    wsap_ide_open_folder(&ide, repo);
    wsap_tab *dirty = wsap_ide_open_file(&ide, file, 0, 0);
    assert(dirty);
    wsap_editor_view_insert_text(dirty->editor, "draft ", 6);
    wsap_ide_split_pane(&ide, WSAP_SPLIT_HORIZONTAL, false);
    wsap_tab *clean = wsap_ide_open_file(&ide, file, 0, 0);
    assert(clean && clean != dirty);
    wsap_cursors_set(&clean->editor->cursors, 1, 4);
    wsap_ide_focus_dock_panel(&ide, WSAP_PANEL_GIT);
    wui_tk_widget *body = wsap_dock_body_for(&ide, ide.focused_dock);
    assert(body);
    press_panel_button(&surface, body, "Show Hunks");
    press_panel_button(&surface, body, "Discard Hunk");
    ide.watch_check_due_ms = UINT64_MAX;
    assert(wsap_modals_confirm(&ide, false));
    (void)wsap_ide_poll_io(&ide);
    assert_git_file(file, "base\n");
    assert_tab_text(dirty, "draft base\nmodified\n");
    assert(editor_document_modified(dirty->editor->doc) && dirty->disk_conflict);
    assert_tab_text(clean, "base\n");
    const struct wsap_cursor *cursor = wsap_cursors_primary_const(&clean->editor->cursors);
    assert(cursor->anchor == 1 && cursor->head == 4);

    test_write_string(file, "base\nsecond change\n");
    wsap_panels_rebuild_for(&ide, WSAP_PANEL_GIT);
    if (!find_widget_with_tooltip(body, "Discard Hunk"))
        press_panel_button(&surface, body, "Show Hunks");
    test_write_string(file, "base\nchanged after rendering\n");
    press_panel_button(&surface, body, "Discard Hunk");
    assert(ide.modal_kind == WSAP_MODAL_NONE);
    assert_git_file(file, "base\nchanged after rendering\n");
    press_panel_button(&surface, body, "Discard Hunk");
    assert(wsap_git_stage_file(ide.git, "example.txt") == WSAP_GIT_OK);
    assert(wsap_modals_confirm(&ide, false));
    assert_git_file(file, "base\nchanged after rendering\n");
    assert(wsap_git_unstage_file(ide.git, "example.txt") == WSAP_GIT_OK);
    wsap_panels_rebuild_for(&ide, WSAP_PANEL_GIT);
    press_panel_button(&surface, body, "Discard Changes");
    test_write_string(file, "base\nexternal edit\n");
    assert(wsap_modals_confirm(&ide, false));
    assert_git_file(file, "base\nexternal edit\n");
    assert_tab_text(dirty, "draft base\nmodified\n");

    wsap_panels_rebuild_for(&ide, WSAP_PANEL_GIT);
    press_panel_button(&surface, body, "Discard Changes");
    wsap_ide_open_folder(&ide, other);
    if (ide.modal_kind != WSAP_MODAL_NONE) assert(wsap_modals_confirm(&ide, false));
    assert_git_file(file, "base\nexternal edit\n");
    assert_git_file(second, "base\nmodified\n");
    wsap_ide_close_folder(&ide, 1);
    press_panel_button(&surface, body, "Discard Changes");
    assert(wsap_modals_confirm(&ide, false));
    (void)wsap_ide_poll_io(&ide);
    assert_git_file(file, "base\n");
    assert_tab_text(dirty, "draft base\nmodified\n");
    char untracked[PATH_MAX];
    test_path_join(untracked, sizeof(untracked), repo, "scratch.txt");
    test_write_string(untracked, "draft");
    wsap_panels_rebuild_for(&ide, WSAP_PANEL_GIT);
    press_panel_button(&surface, body, "Move Untracked File to Trash");
    test_write_string(untracked, "new draft");
    assert(wsap_modals_confirm(&ide, false));
    assert_git_file(untracked, "new draft");
    assert(wsap_git_stage_file(ide.git, "scratch.txt") == WSAP_GIT_OK);
    test_write_string(untracked, "now tracked");
    press_panel_button(&surface, body, "Move Untracked File to Trash");
    assert(ide.modal_kind == WSAP_MODAL_NONE);
    assert_git_file(untracked, "now tracked");
    assert(wui_tk_surface_finish(&surface));
    wsap_ide_destroy(&ide);
    wui_tk_font_done_session(fonts);
}
#endif

static void press_setting(wui_tk_widget *root, const char *label, const char *text)
{
    wui_tk_widget *title = find_widget_containing(root, label);
    assert(title);
    wui_tk_widget *row = title->parent->parent;
    wui_tk_widget *button = find_widget_with_tooltip(row, text);
    press_button(button ? button : find_widget_containing(row, text));
}

static void test_settings_switch_callback_without_action_handler(void)
{
    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    ide.settings.soft_wrap = false;
    wui_tk_widget *root = wsap_panels_build_settings_view(&ide);
    select_settings_page(root, "Editor");
    press_button(find_toggle_by_id(root, "switch", 2u));
    assert(ide.settings.soft_wrap);

    select_settings_page(root, "Appearance");
    bool before = ide.settings.server_side_decorations;
    press_button(find_toggle_by_id(root, "switch", 13u));
    assert(ide.settings.server_side_decorations == !before);
    wui_tk_widget_destroy(root);
    wsap_ide_destroy(&ide);
}

/* path is the only debug configuration file of a trusted root. */
static void check_debug_config_reload(wsap_ide *ide, const char *path, const char *reader)
{
    char config[256];
    snprintf(config, sizeof(config), "[{\"label\":\"Server\",\"adapter\":\"%s\",\"program\":\"alpha\"}]", reader);
    test_write_string(path, config);
    assert(wsap_dispatch_action(ide, WSAP_ACT_DEBUGGER_START, NULL));
    assert(wsap_dap_config_count(ide->dap) == 1);
    assert(!strcmp(wsap_dap_config_get(ide->dap, 0)->label, "Server"));
    wsap_modals_close(ide);

    assert(wsap_dap_start_config(ide->dap, 0));
    snprintf(config, sizeof(config), "[{\"label\":\"Other\",\"adapter\":\"none\",\"program\":\"\"},{\"label\":\"Server\","
             "\"adapter\":\"%s\",\"program\":\"alpha\",\"env\":{\"MODE\":\"dev\"}}]", reader);
    test_write_string(path, config);
    assert(wsap_dispatch_action(ide, WSAP_ACT_DEBUGGER_RERUN_SESSION, NULL));
    assert(!strcmp(ide->toast_text, "Restarted debug session"));
    assert(wsap_dap_get_state(ide->dap) == WSAP_DAP_STARTING);
    assert(!strcmp(wsap_dap_config_get(ide->dap, 1)->env[0].value, "dev"));

    /* A typing error is reported and leaves the running session alone. */
    test_write_string(path, "[\n  {\"label\": }\n]");
    assert(wsap_dispatch_action(ide, WSAP_ACT_DEBUGGER_START, NULL));
    assert(strstr(ide->toast_text, "debug.json, line 2: "));
    assert(ide->modal_kind == WSAP_MODAL_NONE && wsap_dap_get_state(ide->dap) == WSAP_DAP_STARTING);
    test_write_string(path, "3");
    assert(wsap_dispatch_action(ide, WSAP_ACT_DEBUGGER_RERUN_SESSION, NULL));
    assert(strstr(ide->toast_text, "expected a list") && wsap_dap_get_state(ide->dap) == WSAP_DAP_STARTING);
    assert(wsap_dap_stop(ide->dap));

    test_write_string(path, config);
    wsap_modals_open(ide, WSAP_MODAL_DEBUG_SESSIONS);
    assert(ide->picker_count == 2);
    assert(!remove(path));
    wsap_modals_open(ide, WSAP_MODAL_DEBUG_SESSIONS);
    assert(ide->modal_kind == WSAP_MODAL_DEBUG_SESSIONS && !ide->picker_count);
    wsap_modals_close(ide);
}

static void test_project_config_lifetime(const char *root)
{
#ifdef _WIN32
    const char *reader = "more.com";
#else
    const char *reader = "/bin/cat";
#endif
    char config[256];
    char a[PATH_MAX], b[PATH_MAX], path[PATH_MAX];
    test_path_join(a, sizeof(a), root, "alpha");
    test_path_join(b, sizeof(b), root, "beta");
    test_path_join(path, sizeof(path), a, ".zed");
    test_mkdir_p(path);
    test_path_join(path, sizeof(path), a, ".zed/tasks.json");
    test_write_string(path, "[{\"label\":\"Alpha\",\"command\":\"echo\",\"args\":[\"alpha\"]}]");
    test_path_join(path, sizeof(path), a, ".zed/debug.json");
    snprintf(config, sizeof(config), "[{\"label\":\"Debug Alpha\",\"adapter\":\"%s\",\"program\":\"alpha\"}]", reader);
    test_write_string(path, config);
    test_path_join(path, sizeof(path), b, ".zed");
    test_mkdir_p(path);
    test_path_join(path, sizeof(path), b, ".zed/tasks.json");
    test_write_string(path, "[{\"label\":\"Beta\",\"command\":\"echo\",\"cwd\":\"build\"}]");
    test_path_join(path, sizeof(path), b, ".wsap");
    test_mkdir_p(path);
    test_path_join(path, sizeof(path), b, ".wsap/debug.json");
    snprintf(config, sizeof(config), "[{\"label\":\"Debug Beta\",\"adapter\":\"%s\",\"program\":\"beta\"}]", reader);
    test_write_string(path, config);
    test_path_join(path, sizeof(path), getenv("XDG_CONFIG_HOME"), "wsap_editor");
    test_mkdir_p(path);
    char *user = wsap_settings_tasks_path();
    assert(user);
    test_write_string(user, "[{\"label\":\"User\",\"command\":\"echo\"}]");
    free(user);
    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    ide.settings.lsp_enabled = false;
    ide.settings.trust_all_worktrees = false;
    assert(wsap_settings_add_trusted_path(&ide.settings, a));
    assert(wsap_dap_add_watch(ide.dap, "example"));
    assert(ide.tasks.count == 1 && !strcmp(ide.tasks.items[0].label, "User"));
    wsap_ide_open_folder(&ide, a);
    wsap_ide_open_folder(&ide, a);
    wsap_ide_open_folder(&ide, b);
    assert(ide.tasks.count == 2 && wsap_dap_config_count(ide.dap) == 1);
    assert(!strcmp(ide.tasks.items[0].label, "Alpha"));
    assert(!strcmp(ide.tasks.items[0].cwd, wsap_project_root_path(ide.project, 0)));
    assert(!strcmp(wsap_dap_config_get(ide.dap, 0)->label, "Debug Alpha"));
    assert(!strcmp(wsap_dap_config_get(ide.dap, 0)->cwd, wsap_project_root_path(ide.project, 0)));
    test_path_join(path, sizeof(path), a, ".zed/debug.json");
    check_debug_config_reload(&ide, path, reader);
    snprintf(config, sizeof(config), "[{\"label\":\"Debug Alpha\",\"adapter\":\"%s\",\"program\":\"alpha\"}]", reader);
    test_write_string(path, config);
    assert(wsap_ide_reload_debug_configs(&ide));
    wsap_modals_open(&ide, WSAP_MODAL_TASKS);
    assert(ide.picker_count == 2);
    ide.picker_selected = 1;
    assert(wsap_modals_confirm(&ide, false));
    assert(wsap_tasks_last_index(&ide.tasks) == 1);
    wsap_modals_open(&ide, WSAP_MODAL_DEBUG_SESSIONS);
    assert(wsap_dispatch_action(&ide, WSAP_ACT_WORKSPACE_TOGGLE_WORKTREE_SECURITY, NULL));
    assert(ide.modal_kind == WSAP_MODAL_NONE);
    assert(ide.tasks.count == 3 && wsap_dap_config_count(ide.dap) == 2);
    assert(wsap_tasks_last_index(&ide.tasks) == 2);
    assert(!strcmp(ide.tasks.items[1].label, "Beta"));
    test_path_join(path, sizeof(path), wsap_project_root_path(ide.project, 1), "build");
    assert(!strcmp(ide.tasks.items[1].cwd, path));

    /* Use a local pipe reader so the test exercises the launch state without
     * starting a debugger. Removing trust must leave the active adapter alone. */
    assert(wsap_dap_start_config(ide.dap, 1));
    assert(wsap_ide_run_task(&ide, 1));
    wui_tk_widget *settings = wsap_panels_build_settings_view(&ide);
    select_settings_page(settings, "Security");
    press_button(find_toggle_by_id(settings, "switch", 6u));
    assert(!ide.settings.trust_all_worktrees);
    assert(ide.tasks.count == 2 && wsap_dap_config_count(ide.dap) == 1);
    assert(wsap_tasks_last_index(&ide.tasks) == SIZE_MAX && !ide.last_task_cmd);
    assert(!wsap_dap_rerun(ide.dap));
    assert(wsap_dap_get_state(ide.dap) == WSAP_DAP_STARTING);
    assert(wsap_dap_stop(ide.dap));
    wui_tk_widget_destroy(settings);

    test_write_string(ide.settings_file.path, "{\"trust_all_worktrees\":true,\"lsp_enabled\":false}");
    ide.watch_check_due_ms = 0;
    assert(wsap_ide_poll_io(&ide));
    assert(ide.tasks.count == 3 && wsap_dap_config_count(ide.dap) == 2);
    assert(wsap_ide_run_task(&ide, 1));
    assert(wsap_dap_start_config(ide.dap, 1));
    wsap_ide_close_folder(&ide, 0);
    assert(ide.tasks.count == 2 && wsap_dap_config_count(ide.dap) == 1);
    assert(!strcmp(wsap_dap_config_get(ide.dap, 0)->label, "Debug Beta"));
    assert(wsap_tasks_last_index(&ide.tasks) == 0);
    assert(!strcmp(ide.tasks.items[0].label, "Beta"));
    assert(wsap_dap_rerun(ide.dap) && wsap_dap_stop(ide.dap));
    wsap_ide_close_all_folders(&ide);
    assert(ide.tasks.count == 1 && !strcmp(ide.tasks.items[0].label, "User"));
    assert(wsap_tasks_last_index(&ide.tasks) == SIZE_MAX && !ide.last_task_cmd);
    assert(!wsap_dap_config_count(ide.dap) && wsap_dap_watch_count(ide.dap) == 1);
    wsap_ide_destroy(&ide);
}

static void test_settings_overlay_controls(void)
{
    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    ide.settings.show_fps_overlay = false;
    wui_tk_widget *root = wsap_panels_build_settings_view(&ide);
    wui_tk_widget *other = wsap_panels_build_settings_view(&ide);
    wui_tk_surface surface;
    wui_tk_surface_init(&surface, NULL, NULL);
    wui_tk_font_session *fonts = NULL;
    assert(wui_tk_font_new_session(&fonts) == WUI_TK_OK);
    wui_tk_font_begin_frame(fonts, 1.0f);
    wui_tk_surface_set_fonts(&surface, fonts);
    wui_tk_css_sheet sheet = { 0 };
    assert(wsap_theme_build_css(ide.theme, "sans-serif", 16, &sheet));
    wui_tk_surface_set_sheet(&surface, &sheet);
    assert(wui_tk_surface_set_root(&surface, root));
    wui_tk_surface_resize(&surface, (wui_tk_vec2i){ 350, 220 });

    wui_tk_widget *label = find_widget_containing(root, "Performance Overlay");
    reveal_control(&surface, label);
    (void)click_widget(&surface, label);
    wui_tk_surface_prepare(&surface);
    assert(wui_tk_widget_has_focus(find_widget_containing(root, "Toggle metrics")));
    assert(!find_widget_containing(other, "Reset Stats"));
    wui_tk_widget *none = find_widget_containing(find_widget_containing(root, "Reset Stats")->parent, "None");
    reveal_control(&surface, none);
    assert(click_widget(&surface, none));
    assert(ide.settings.fps_overlay_flags == 0 && wui_tk_widget_has_focus(none));
    assert(find_widget_containing(other, "Off (0 selected)"));
    wui_tk_widget *metric = find_toggle_by_id(root, "checkbox", WSAP_FPS_METRIC_LSP_STATS);
    reveal_control(&surface, metric);
    assert(click_widget(&surface, metric));
    assert(ide.settings.fps_overlay_flags == WSAP_FPS_METRIC_LSP_STATS);
    assert(find_widget_containing(other, "Off (1 selected)"));
    assert(wsap_dispatch_action(&ide, WSAP_ACT_DEV_TOGGLE_FPS_OVERLAY, NULL));
    assert(ide.show_fps && find_widget_containing(root, "1/18 metrics"));
    assert(wui_tk_widget_has_focus(metric) && !strstr(none->impl.style_class, " active"));
    press_key(&surface, WUI_TK_UI_KEY_ENTER, 0);
    assert(ide.settings.fps_overlay_flags == 0 && strstr(none->impl.style_class, " active"));

    assert(wui_tk_surface_finish(&surface));
    wui_tk_widget_destroy(root);
    wui_tk_widget_destroy(other);
    wui_tk_css_sheet_destroy(&sheet);
    wui_tk_font_done_session(fonts);
    wsap_ide_destroy(&ide);
}

static void type_text(wui_tk_surface *surface, const char *text)
{
    wui_tk_ui_event event = wui_tk_ui_event_text(text, strlen(text), 0);
    assert(wui_tk_surface_dispatch(surface, &event));
    wui_tk_surface_prepare(surface);
}

#ifdef WSAP_HAS_LIBGIT2
static void assert_latest_commit(wsap_ide *ide, const char *message, size_t count)
{
    wsap_git_commit_info *commits = NULL;
    size_t n = 0;
    assert(wsap_git_list_commits(ide->git, count + 1, &commits, &n) == WSAP_GIT_OK);
    assert(n == count && !strcmp(commits[0].summary, message));
    wsap_git_commits_free(commits, n);
}

static void test_git_drafts(const char *root)
{
    char repo[PATH_MAX], file[PATH_MAX], other[PATH_MAX], second[PATH_MAX];
    init_git_fixture(root, "drafts", repo, file);
    init_git_fixture(root, "more-drafts", other, second);
    test_run_tool(other, (const char *const[]){ "git", "commit", "-am", "second", NULL });
    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    ide.settings.lsp_enabled = false;
    wui_tk_surface surface;
    wui_tk_font_session *fonts = show_panel_surface(&ide, &surface, (wui_tk_vec2i){1220, 760});
    wsap_ide_open_folder(&ide, repo);
    wsap_tab *source = wsap_ide_open_file(&ide, file, 0, 0);
    assert(source && source->editor->diff_hunks.count);
    wsap_ide_open_git_graph(&ide);
    wsap_tab *graph = wsap_ide_active_tab(&ide);
    assert(graph && graph->graph_view && graph->graph_view->commit_count == 1);
    wsap_ide_focus_dock_panel(&ide, WSAP_PANEL_GIT);
    wui_tk_input *first = ide.dock_commit_input;
    assert(first && wui_tk_widget_has_focus(wui_tk_input_widget(first)));
    char long_message[720];
    memset(long_message, 'v', sizeof(long_message) - 1);
    long_message[sizeof(long_message) - 1] = '\0';
    type_text(&surface, long_message);
    wsap_panels_rebuild_for(&ide, WSAP_PANEL_GIT);
    assert(!strcmp(wui_tk_input_text(first), long_message));
    wsap_ide_open_folder(&ide, other);
    assert(!source->editor->diff_hunks.count && graph->graph_view->commit_count == 2);
    assert(ide.dock_commit_input && ide.dock_commit_input != first);
    assert(!wui_tk_input_text(ide.dock_commit_input)[0]);
    assert(wui_tk_widget_has_focus(wui_tk_input_widget(ide.dock_commit_input)));
    type_text(&surface, "second repository");
    wsap_ide_close_folder(&ide, 1);
    assert(graph->graph_view->commit_count == 1);
    assert(ide.dock_commit_input == first && !strcmp(wui_tk_input_text(first), long_message));
    assert(wui_tk_input_command(first, WUI_TK_EDIT_UNDO) && !wui_tk_input_text(first)[0]);
    assert(wui_tk_input_command(first, WUI_TK_EDIT_REDO) && !strcmp(wui_tk_input_text(first), long_message));
    assert(wsap_git_stage_file(ide.git, "example.txt") == WSAP_GIT_OK);
    assert(wsap_dispatch_action(&ide, WSAP_ACT_GIT_COMMIT, NULL));
    assert_latest_commit(&ide, long_message, 2);
    assert(graph->graph_view->commit_count == 2);
    assert(!strcmp(graph->graph_view->commits[0].summary, long_message));
    assert(!wui_tk_input_text(first)[0]);
    assert(wsap_dispatch_action(&ide, WSAP_ACT_GIT_AMEND, NULL));
    assert(ide.prompt_kind == WSAP_PROMPT_GIT_AMEND);
    type_text(&surface, "amended");
    test_run_tool(repo, (const char *const[]){ "git", "commit", "--allow-empty", "-m", "intervening", NULL });
    assert(!wsap_modals_confirm(&ide, false));
    assert_latest_commit(&ide, "intervening", 3);
    assert(ide.prompt_kind == WSAP_PROMPT_GIT_AMEND);
    assert(wsap_modals_confirm(&ide, false));
    assert_latest_commit(&ide, "amended", 3);
    assert(graph->graph_view->commit_count == 3);
    assert(!strcmp(graph->graph_view->commits[0].summary, "amended"));
    assert(!wui_tk_input_text(first)[0]);
    assert(wsap_dispatch_action(&ide, WSAP_ACT_GIT_COMMIT, NULL));
    assert(ide.prompt_kind == WSAP_PROMPT_GIT_COMMIT);
    type_text(&surface, "stale");
    wsap_ide_open_folder(&ide, other);
    assert(ide.modal_kind == WSAP_MODAL_NONE);
    assert_latest_commit(&ide, "second", 2);
    assert(!strcmp(wui_tk_input_text(ide.dock_commit_input), "second repository"));
    assert(wsap_dispatch_action(&ide, WSAP_ACT_GIT_CANCEL, NULL));
    assert(!wui_tk_input_text(ide.dock_commit_input)[0]);
    assert(wui_tk_surface_finish(&surface));
    wsap_ide_destroy(&ide);
    wui_tk_font_done_session(fonts);
}
#endif

static void start_keymap_chord(wsap_ide *ide)
{
    assert(wsap_ide_handle_key(ide, &(wui_tk_key_event){
        .key = WUI_TK_UI_KEY_CHAR, .keycode = 'y',
        .mods = WUI_TK_UI_MOD_CTRL | WUI_TK_UI_MOD_ALT, .pressed = true,
    }));
    assert(ide->pending_count == 1 && ide->pending_hint_count && ide->which_key_visible);
}

static void copy_filter(void *ud, wui_tk_str text)
{
    assert(text.len < 32);
    memcpy(ud, text.data, text.len);
    ((char *)ud)[text.len] = '\0';
}

static void test_keymap_filter_shortcuts(void)
{
    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    wsap_ide_build_ui(&ide);
    wui_tk_surface surface;
    char copied[32] = {0};
    wui_tk_surface_init(&surface, &(wui_tk_surface_host){ .copy_text = copy_filter }, copied);
    assert(wui_tk_surface_set_root(&surface, ide.ui_root));
    wui_tk_surface_resize(&surface, (wui_tk_vec2i){1024, 600});
    wsap_tab *tab = wsap_ide_open_special_tab(&ide, WSAP_ITEM_KEYMAP, "Keymap", NULL);
    assert(tab);
    assert(wsap_dispatch_action(&ide, WSAP_ACT_SEARCH_FOCUS_SEARCH, NULL));
    type_text(&surface, "editor");
    wui_tk_input *input = wui_tk_input_of(wui_tk_surface_focused(&surface));
    assert(input);
    wui_tk_input_select_all(input);
#ifdef __APPLE__
    const uint32_t primary = WUI_TK_UI_MOD_SUPER;
#else
    const uint32_t primary = WUI_TK_UI_MOD_CTRL;
#endif
    wui_tk_ui_event key = wui_tk_ui_event_key((wui_tk_key_event){
        .key = WUI_TK_UI_KEY_CHAR, .text = 'c', .mods = primary, .pressed = true,
        .edit_command = WUI_TK_EDIT_COPY, .action = WUI_TK_UI_KEY_PRESS,
    }, 1);
    assert(wui_tk_surface_dispatch(&surface, &key));
    assert(!strcmp(copied, "editor"));
    key.data.key.text = 'z';
    key.data.key.edit_command = WUI_TK_EDIT_UNDO;
    assert(wui_tk_surface_dispatch(&surface, &key));
    assert(!wui_tk_input_text(input)[0]);
    key.data.key.mods |= WUI_TK_UI_MOD_SHIFT;
    key.data.key.edit_command = WUI_TK_EDIT_REDO;
    assert(wui_tk_surface_dispatch(&surface, &key));
    assert(!strcmp(wui_tk_input_text(input), "editor"));
    wui_tk_widget_focus(tab->custom_root->last_child);
    size_t first = wsap_panels_keymap_selection(&ide);
    press_key(&surface, WUI_TK_UI_KEY_TAB, 0);
    press_key(&surface, WUI_TK_UI_KEY_TAB, 0);
    assert(wsap_panels_keymap_selection(&ide) == first);
    press_key(&surface, WUI_TK_UI_KEY_TAB, 0);
    assert(wsap_panels_keymap_selection(&ide) != first);
    key.data.key.text = 'c';
    key.data.key.mods = primary;
    key.data.key.edit_command = WUI_TK_EDIT_COPY;
    assert(wui_tk_surface_dispatch(&surface, &key));
    const wsap_keybinding *selected = wsap_keymap_get(ide.keymap, wsap_panels_keymap_selection(&ide));
    assert(selected && !strcmp(ide.toast_text, selected->action_name));
    assert(wui_tk_surface_finish(&surface));
    wsap_ide_destroy(&ide);
}

static void test_keymap_tabs(void)
{
    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    assert(wsap_keymap_add_binding(ide.keymap, NULL, "ctrl-alt-y ctrl-n", "editor::Copy",
                                   NULL, true, NULL));
    size_t first = wsap_keymap_count(ide.keymap);
    for (size_t i = 0; i < 40; i++) {
        char context[64];
        snprintf(context, sizeof(context), "KeymapFixture%02zu", i);
        assert(wsap_keymap_add_binding(ide.keymap, context, "ctrl-y", "editor::Copy",
                                       "{\"extra\":true}", true, NULL));
    }
    assert(wsap_keymap_add_binding(ide.keymap, "KeymapFixture00", "ctrl-y",
                                   "editor::Cut", NULL, true, NULL));
    wui_tk_surface surface;
    wui_tk_font_session *fonts = show_panel_surface(&ide, &surface, (wui_tk_vec2i){ 1024, 600 });
    wsap_tab *a = wsap_ide_open_special_tab(&ide, WSAP_ITEM_KEYMAP, "Keymap", NULL);
    assert(a);
    wui_tk_widget *left = a->custom_root;
    wui_tk_widget *left_filter = left->first_child->first_child;
    assert(wsap_dispatch_action(&ide, WSAP_ACT_SEARCH_FOCUS_SEARCH, NULL));
    assert(wui_tk_widget_has_focus(left_filter));
    type_text(&surface, "KeymapFixture");
    assert(find_widget_containing(left, "41 bindings"));
    wsap_ide_split_pane(&ide, WSAP_SPLIT_HORIZONTAL, false);
    wsap_tab *b = wsap_ide_open_special_tab(&ide, WSAP_ITEM_KEYMAP, "Keymap", NULL);
    assert(b);
    wui_tk_widget *right = b->custom_root;
    wui_tk_widget *right_filter = right->first_child->first_child;
    assert(wsap_dispatch_action(&ide, WSAP_ACT_SEARCH_FOCUS_SEARCH, NULL));
    type_text(&surface, "KeymapFixture00");
    assert(find_widget_containing(right, "2 bindings"));
    assert(find_widget_containing(left, "41 bindings"));
    wsap_ide_apply_theme(&ide, ide.theme->dark ? "One Light" : "One Dark");
    wui_tk_surface_prepare(&surface);
    assert(wui_tk_widget_has_focus(right_filter));
    assert(widget_text_contains(right_filter, "KeymapFixture00"));
    (void)click_widget(&surface, left_filter);
    assert(wui_tk_widget_has_focus(left_filter) && wsap_ide_active_tab(&ide) == a);
    (void)click_widget(&surface, right_filter);
    assert(wui_tk_widget_has_focus(right_filter) && wsap_ide_active_tab(&ide) == b);
    assert(wsap_panels_keymap_selection(&ide) == first);
    assert(wsap_dispatch_action(&ide, WSAP_ACT_KEYMAP_EDITOR_TOGGLE_CONFLICT_FILTER, NULL));
    wui_tk_widget *conflicts = find_widget_containing(right, "Conflicts Only");
    assert(conflicts && strstr(conflicts->impl.style_class, "ide-btn-accent"));
    assert(find_widget_containing(right, "2 bindings"));

    /* Editing the second split updates the first without replacing its controls. */
    wui_tk_surface_prepare(&surface);
    wui_tk_widget *left_list = left->last_child;
    wui_tk_widget *left_label = find_widget_containing(left_list, "KeymapFixture00");
    wui_tk_widget *row = left_label->parent;
    assert(wui_tk_widget_set_scroll_offset(left_list, (wui_tk_vec2i){ 0, 180 }) == WUI_TK_OK);
    assert(wui_tk_widget_scroll_offset(left_list).y == 180);
    start_keymap_chord(&ide);
    assert(click_widget(&surface, find_widget_with_tooltip(right, "Edit Binding")));
    assert(ide.modal_kind == WSAP_MODAL_PROMPT);
    type_text(&surface, "ctrl-shift-y");
    assert(wsap_modals_confirm(&ide, false));
    assert(!ide.pending_count && !ide.pending_hint_count && !ide.which_key_visible);
    wui_tk_surface_prepare(&surface);
    const wsap_keybinding *edited = wsap_keymap_get(ide.keymap, first);
    assert(edited && edited->arg_json && strstr(edited->arg_json, "extra"));
    assert(find_widget_containing(row, "ctrl-shift-y"));
    assert(a->custom_root == left && b->custom_root == right);
    assert(find_widget_containing(right, "No matching bindings"));
    assert(wsap_panels_keymap_selection(&ide) == SIZE_MAX);
    assert(wui_tk_widget_scroll_offset(left_list).y == 180);
    assert(click_widget(&surface, conflicts));
    assert(find_widget_containing(right, "2 bindings"));

    wui_tk_widget *selected = find_widget_containing(left_list, "KeymapFixture12");
    reveal_control(&surface, selected);
    (void)click_widget(&surface, selected);
    assert(wsap_ide_active_tab(&ide) == a && wsap_panels_keymap_selection(&ide) == first + 12);
    assert(strstr(selected->parent->impl.style_class, " active"));
    press_key(&surface, WUI_TK_UI_KEY_DOWN, 0);
    assert(wsap_panels_keymap_selection(&ide) == first + 13);
    start_keymap_chord(&ide);
    assert(click_widget(&surface, find_widget_with_tooltip(right, "Delete Binding")));
    assert(!ide.pending_count && !ide.pending_hint_count && !ide.which_key_visible);
    assert(wsap_ide_active_tab(&ide) == b);
    assert(find_widget_containing(left, "40 bindings") && find_widget_containing(right, "1 binding"));
    wui_tk_widget_focus(left);
    assert(wsap_panels_keymap_selection(&ide) == first + 12);
    assert(strstr(find_widget_containing(left_list, "KeymapFixture13")->parent->impl.style_class, " active"));

    wsap_panels_set_keymap_filter(&ide, "KeymapFixture13");
    assert(wsap_dispatch_action(&ide, WSAP_ACT_KEYMAP_EDITOR_EDIT_BINDING, NULL));
    assert(ide.modal_kind == WSAP_MODAL_PROMPT);
    wsap_panels_refresh_keymap(&ide);
    assert(ide.modal_kind == WSAP_MODAL_NONE);
    assert(wsap_panels_keymap_selection(&ide) == first + 12);
    assert(find_widget_containing(left, "1 binding"));
    wui_tk_widget_focus(find_widget_with_tooltip(left, "Delete Binding"));
    start_keymap_chord(&ide);
    wsap_panels_refresh_keymap(&ide);
    assert(!ide.pending_count && !ide.pending_hint_count && !ide.which_key_visible);
    assert(wui_tk_widget_has_focus(left_list));
    assert(wsap_dispatch_action(&ide, WSAP_ACT_KEYMAP_EDITOR_TOGGLE_KEYSTROKE_SEARCH, NULL));
    assert(ide.modal_kind == WSAP_MODAL_KEYSTROKE && ide.keystroke_recording);
    wui_tk_ui_event chord = wui_tk_ui_event_key((wui_tk_key_event){
        .key = WUI_TK_UI_KEY_CHAR, .keycode = 'y', .mods = WUI_TK_UI_MOD_CTRL,
        .pressed = true, .action = WUI_TK_UI_KEY_PRESS,
    }, 1);
    assert(wui_tk_surface_dispatch(&surface, &chord));
    assert(!strcmp(ide.modal_query, "ctrl-y"));
    assert(!strcmp(wui_tk_input_text(ide.modal_input), "ctrl-y"));
    press_key(&surface, WUI_TK_UI_KEY_DELETE, 0);
    assert(!ide.modal_query[0] && !wui_tk_input_text(ide.modal_input)[0]);
    chord.data.key.text = 25;
    chord.data.key.keycode = 0;
    assert(wui_tk_surface_dispatch(&surface, &chord));
    assert(!strcmp(ide.modal_query, "ctrl-y"));
    assert(wsap_dispatch_action(&ide, WSAP_ACT_KEYSTROKE_INPUT_CLEAR_KEYSTROKES, NULL));
    assert(!ide.modal_query[0] && !wui_tk_input_text(ide.modal_input)[0]);
    assert(wsap_dispatch_action(&ide, WSAP_ACT_KEYSTROKE_INPUT_STOP_RECORDING, NULL));
    assert(!ide.keystroke_recording);
    assert(wsap_dispatch_action(&ide, WSAP_ACT_KEYSTROKE_INPUT_START_RECORDING, NULL));
    assert(ide.keystroke_recording);
    assert(wui_tk_surface_dispatch(&surface, &chord));
    press_key(&surface, WUI_TK_UI_KEY_ENTER, 0);
    assert(ide.modal_kind == WSAP_MODAL_NONE && !ide.keystroke_recording);
    assert(widget_text_contains(left_filter, "ctrl-y"));
    assert(widget_text_contains(right_filter, "KeymapFixture00"));

    /* Creating a binding outside the current batch should reveal the new row. */
    wsap_panels_set_keymap_filter(&ide, "");
    size_t total = wsap_keymap_count(ide.keymap);
    assert(total > 256 && find_widget_containing(left, "Showing 256 of "));
    assert(wsap_dispatch_action(&ide, WSAP_ACT_KEYMAP_EDITOR_CREATE_BINDING, NULL));
    type_text(&surface, "ctrl-alt-y ctrl-9");
    press_key(&surface, WUI_TK_UI_KEY_TAB, 0);
    type_text(&surface, "editor::Cop");
    assert(!wsap_modals_confirm(&ide, false));
    assert(wsap_keymap_count(ide.keymap) == total);
    assert(find_widget_containing(ide.modal_list, "Unknown action name"));
    type_text(&surface, "y");
    assert(!find_widget_containing(ide.modal_list, "Unknown action name"));
    assert(wsap_modals_confirm(&ide, false));
    wui_tk_surface_prepare(&surface);
    assert(wsap_panels_keymap_selection(&ide) == total);
    wui_tk_widget *created = find_widget_containing(left_list, "ctrl-alt-y ctrl-9");
    assert(created && strstr(created->parent->impl.style_class, " active"));
    assert(created->bounds.y >= left_list->bounds.y);
    assert(wui_tk_rect2i_end(created->bounds).y <= wui_tk_rect2i_end(left_list->bounds).y);
    assert(widget_text_contains(right_filter, "KeymapFixture00"));
    assert(wui_tk_surface_finish(&surface));
    wsap_ide_destroy(&ide);
    wui_tk_font_done_session(fonts);
}

static void test_dock_size_controls(void)
{
    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    ide.settings.bottom_dock_height = 720;
    static const struct {
        const char *label;
        int slot;
    } docks[] = {
        { "Left Dock Width", WSAP_DOCK_LEFT },
        { "Right Dock Width", WSAP_DOCK_RIGHT },
        { "Bottom Dock Height", WSAP_DOCK_BOTTOM },
    };
    float *values[] = { &ide.settings.left_dock_width, &ide.settings.right_dock_width,
                        &ide.settings.bottom_dock_height };
    wui_tk_widget *settings = wsap_panels_build_settings_view(&ide);
    wui_tk_widget *other = wsap_panels_build_settings_view(&ide);
    select_settings_page(settings, "Layout");
    select_settings_page(other, "Layout");
    for (size_t i = 0; i < sizeof(docks) / sizeof(docks[0]); i++) {
        float initial = *values[i];
        wui_tk_widget *row = find_widget_containing(other, docks[i].label)->parent->parent;
        press_setting(settings, docks[i].label, "Increase");
        assert(*values[i] == initial + 20);
        char text[32];
        snprintf(text, sizeof(text), "%.0f px", initial + 20);
        assert(find_widget_containing(row, text));
        wsap_ide_resize_dock(&ide, docks[i].slot, -20, false);
        snprintf(text, sizeof(text), "%.0f px", initial);
        assert(*values[i] == initial && find_widget_containing(row, text));
    }
    wui_tk_widget_destroy(settings);
    wui_tk_widget_destroy(other);
    wsap_ide_destroy(&ide);
}

static void test_concurrent_ides_panel_state_isolation(void)
{
    enum { IDE_COUNT = 6 };
    wsap_ide ides[IDE_COUNT];
    memset(ides, 0xA5, sizeof(ides));

    assert(!wsap_panels_init(NULL));
    wsap_panels_cleanup(NULL);

    for (size_t i = 0u; i < IDE_COUNT; i++) {
        assert(wsap_ide_init(&ides[i], true));
        assert(ides[i].panel_state != NULL);
    }
    for (size_t i = 0u; i < IDE_COUNT; i++) {
        for (size_t j = i + 1u; j < IDE_COUNT; j++) {
            assert(ides[i].panel_state != ides[j].panel_state);
        }
    }

    for (size_t i = 0u; i < IDE_COUNT; i++) {
        assert(wsap_ide_open_special_tab(&ides[i], WSAP_ITEM_SETTINGS, "Settings", NULL));
        assert(wsap_dispatch_action(&ides[i], WSAP_ACT_SETTINGS_EDITOR_FOCUS_NEXT_NAV_ENTRY, NULL));
        if (i % 2u)
            assert(wsap_dispatch_action(&ides[i], WSAP_ACT_SETTINGS_EDITOR_COLLAPSE_NAV_ENTRY, NULL));
    }
    for (size_t i = 0u; i < IDE_COUNT; i++) {
        wui_tk_widget *view = wsap_ide_active_tab(&ides[i])->custom_root;
        assert(view != NULL);
        bool collapsed = (i % 2u) == 1u;
        assert((find_widget_containing(view, "Soft Wrap") == NULL) == collapsed);
        assert((find_widget_containing(view, "Entry collapsed") != NULL) == collapsed);
    }

    /* Removing the Files panel leaves the dock lookup at -1 while its built button stays live. */
    wui_tk_widget *body = make_left_dock(&ides[0], WSAP_PANEL_FILES);
    wui_tk_widget *collapse_all = find_widget_with_tooltip(body, "Collapse Folders");
    assert(collapse_all != NULL);
    ides[0].dock_panels[WSAP_DOCK_LEFT][0] = WSAP_PANEL_SEARCH;
    assert(wsap_ide_dock_of_panel(&ides[0], WSAP_PANEL_FILES) == -1);
    wui_tk_key_event key = {
        .key = WUI_TK_UI_KEY_ENTER,
        .action = WUI_TK_UI_KEY_PRESS,
    };
    wui_tk_ui_event ev = wui_tk_ui_event_key(key, 1u);
    assert(wui_tk_widget_event(collapse_all, &ev));
    wui_tk_widget_destroy(body);
    ides[0].dock_left_body = NULL;
    ides[0].dock_left_list = NULL;

    for (size_t i = 0u; i < IDE_COUNT; i++) {
        wsap_panels_cleanup(&ides[i]);
        assert(ides[i].panel_state == NULL);
        wsap_panels_cleanup(&ides[i]);
        wsap_ide_destroy(&ides[i]);
    }
}

static void test_guide_and_whitespace_settings(void)
{
    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    wui_tk_widget *root = wsap_panels_build_settings_view(&ide);
    select_settings_page(root, "Editor");
    const wsap_indent_guides *guides = &ide.settings.indent_guides;
    press_setting(root, "Show Whitespaces", "Trailing");
    assert(ide.settings.show_whitespaces == WSAP_SHOW_WHITESPACES_TRAILING);
    press_setting(root, "Show Whitespaces", "Selection");
    assert(ide.settings.show_whitespaces == WSAP_SHOW_WHITESPACES_SELECTION);
    press_setting(root, "Background Coloring", "Indent Aware");
    assert(guides->background_coloring == WSAP_GUIDE_COLORING_INDENT_AWARE);
    press_setting(root, "Line Numbers", "Relative");
    assert(ide.settings.line_numbers == 2u);
    press_setting(root, "Vim Style", "Traditional");
    assert(ide.settings.vim_style == WSAP_VIM_STYLE_TRADITIONAL);

    press_setting(root, "Active Line Width", "Decrease");
    assert(guides->active_line_width == 1u);
    for (int i = 0; i < 12; i++) press_setting(root, "Active Line Width", "Increase");
    assert(guides->active_line_width == WSAP_GUIDE_MAX_WIDTH && guides->line_width == 1u);
    wui_tk_widget_destroy(root);
    wsap_ide_destroy(&ide);
}

static wui_tk_widget *font_controls(wsap_tab *settings, const char *title)
{
    wui_tk_widget *label = find_widget_containing(settings->custom_root, title);
    assert(label);
    return label->parent->next_sibling;
}

static wui_tk_font_settings session_settings(const wsap_ide *ide)
{
    wui_tk_font_settings settings;
    assert(wui_tk_font_get_settings(ide->fonts, &settings) == WUI_TK_OK);
    return settings;
}

static void test_font_rasterization(void)
{
    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    wui_tk_font_session *fonts = NULL;
    assert(wui_tk_font_new_session(&fonts) == WUI_TK_OK);
    ide.fonts = fonts;
    ide.settings.font_hinting = WSAP_FONT_HINTING_NONE;
    ide.settings.font_antialiasing = WSAP_FONT_ANTIALIASING_NONE;
    wsap_ide_build_ui(&ide);
    assert(session_settings(&ide).hinting == WUI_TK_FONT_HINT_NONE);
    assert(session_settings(&ide).antialias == WUI_TK_FONT_AA_MONO);

    ide.window = wui_tk_yasl_window_create(NULL, NULL);
    assert(ide.window);
    (void)wui_tk_yasl_window_take_repaint(ide.window);
    wsap_tab *settings = wsap_ide_open_special_tab(&ide, WSAP_ITEM_SETTINGS, "Settings", NULL);
    assert(settings);
    wsap_ide_sync_fonts(&ide);
    assert(!wui_tk_yasl_window_take_repaint(ide.window));
    press_setting(settings->custom_root, "Font Hinting", "Auto");
    assert(ide.settings.font_hinting == WSAP_FONT_HINTING_AUTO);
    assert(session_settings(&ide).hinting == WUI_TK_FONT_HINT_AUTO);
    assert(wui_tk_yasl_window_take_repaint(ide.window));

    press_setting(settings->custom_root, "Font Antialiasing", "Auto");
    assert(ide.settings.font_antialiasing == WSAP_FONT_ANTIALIASING_AUTO);
    assert(session_settings(&ide).antialias == WUI_TK_FONT_AA_AUTO);
    assert(wui_tk_yasl_window_take_repaint(ide.window));

    /* A style or mode from another platform acts as Auto and stays in the settings. */
    bool slight = wsap_font_hint_style(WSAP_FONT_HINTING_SLIGHT) == WUI_TK_FONT_HINT_SLIGHT;
    wui_tk_widget *row = font_controls(settings, "Font Hinting");
    assert(!find_widget_containing(row, "Slight") == !slight);
    ide.settings.font_hinting = WSAP_FONT_HINTING_SLIGHT;
    wsap_ide_sync_settings(&ide);
    assert(ide.settings.font_hinting == WSAP_FONT_HINTING_SLIGHT);
    assert(session_settings(&ide).hinting == (slight ? WUI_TK_FONT_HINT_SLIGHT : WUI_TK_FONT_HINT_AUTO));
    wui_tk_widget *active = find_widget_containing(row, slight ? "Slight" : "Auto");
    assert(active && strstr(active->impl.style_class, "active"));
    bool lcd = wsap_font_aa_mode(WSAP_FONT_ANTIALIASING_BGR) == WUI_TK_FONT_AA_BGR;
    row = font_controls(settings, "Font Antialiasing");
    assert(!find_widget_containing(row, "BGR") == !lcd);
    ide.settings.font_antialiasing = WSAP_FONT_ANTIALIASING_BGR;
    wsap_ide_sync_settings(&ide);
    assert(ide.settings.font_antialiasing == WSAP_FONT_ANTIALIASING_BGR);
    assert(session_settings(&ide).antialias == (lcd ? WUI_TK_FONT_AA_BGR : WUI_TK_FONT_AA_AUTO));
    active = find_widget_containing(row, lcd ? "BGR" : "Auto");
    assert(active && strstr(active->impl.style_class, "active"));

    wui_tk_yasl_window_close(ide.window);
    ide.window = NULL;
    wsap_ide_destroy(&ide);
    wui_tk_font_done_session(fonts);
}

static void test_font_controls(void)
{
    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    wui_tk_font_session *fonts = NULL;
    assert(wui_tk_font_new_session(&fonts) == WUI_TK_OK);
    ide.fonts = fonts;
    wsap_modals_build_overlays(&ide);
    wsap_tab *first = wsap_ide_open_new_file(&ide);
    wsap_tab *second = wsap_ide_open_new_file(&ide);
    wsap_tab *settings = wsap_ide_open_special_tab(&ide, WSAP_ITEM_SETTINGS, "Settings", NULL);
    assert(first && second && settings);

    assert(wsap_ide_term_layout_sig(&ide) == 0u);
    /* Exercise the terminal grid and the scene fallback without spawning shells. */
    ide.dock_terms = calloc(1, sizeof(*ide.dock_terms));
    assert(ide.dock_terms);
    ide.dock_term_count = ide.dock_term_cap = 1;
    wsap_terminal_view *grid = ide.dock_terms->view = calloc(1, sizeof(*grid));
    wsap_terminal_view *split = ide.dock_terms->split_view = calloc(1, sizeof(*split));
    assert(grid && split);
    wsap_terminal_view_init(grid, NULL, ide.theme, fonts, 14);
    wsap_terminal_view_init(split, NULL, ide.theme, fonts, 14);
    uint64_t dock_sig = wsap_ide_term_layout_sig(&ide);
    assert(dock_sig);
    ide.dock_term_count = 0;
    first->term_view = grid;
    assert(wsap_ide_term_layout_sig(&ide) == 0u);
    first->term_view = NULL;
    settings->term_view = grid;
    assert(wsap_ide_term_layout_sig(&ide) != 0u);
    settings->term_view = NULL;
    ide.dock_term_count = 1;
    assert(wsap_ide_term_layout_sig(&ide) == dock_sig);
    grid->grid_enabled = true;
    assert(wsap_ide_term_layout_sig(&ide) != dock_sig);
    wsap_terminal_view_sync_size(grid);

    press_button(find_widget_with_tooltip(font_controls(settings, "Terminal Font"), "Increase"));
    assert(grid->font_size_px == 15 && split->font_size_px == 15);
    assert(first->editor->font_size_px == 15 && ide.settings.ui_font_size == 16);
    press_button(find_widget_with_tooltip(font_controls(settings, "Buffer Font"), "Decrease"));
    assert(first->editor->font_size_px == 14 && second->editor->font_size_px == 14);
    assert(grid->font_size_px == 15 && split->font_size_px == 15);
    ide.dock_term_view = split;
    ide.focus_part = WSAP_FOCUS_TERMINAL;
    assert(wsap_dispatch_action(&ide, WSAP_ACT_ZED_INCREASE_BUFFER_FONT_SIZE, NULL));
    assert(grid->font_size_px == 16 && split->font_size_px == 16 && second->editor->font_size_px == 14);
    ide.focus_part = WSAP_FOCUS_EDITOR;
    press_button(find_widget_with_tooltip(font_controls(settings, "UI Font"), "Increase"));
    assert(ide.settings.ui_font_size == 17 && first->editor->font_size_px == 14);

    const char *titles[] = {"UI Font", "Buffer Font", "Terminal Font"};
    const wsap_modal_kind kinds[] = {WSAP_MODAL_UI_FONT, WSAP_MODAL_BUFFER_FONT, WSAP_MODAL_TERMINAL_FONT};
    for (size_t i = 0; i < 3; ++i) {
        press_button(font_controls(settings, titles[i])->first_child);
        assert(ide.modal_kind == kinds[i] && ide.picker_count);
        assert(!strcmp(ide.picker_items[0].payload, i ? "monospace" : "sans-serif"));
        if (ide.picker_count == 1) {
            /* A platform without font enumeration still offers its default. */
            wsap_modals_close(&ide);
            continue;
        }
        size_t index = 1;
        for (size_t j = 1; j < ide.picker_count; ++j) {
            if (strstr(ide.picker_items[j].label, i ? "Mono" : "Sans")) {
                index = j;
                break;
            }
        }
        char *name = strdup(ide.picker_items[index].label);
        assert(name);
        wui_tk_ui_event query = wui_tk_ui_event_text(name, strlen(name), 0);
        assert(wui_tk_widget_event(wui_tk_input_widget(ide.modal_input), &query));
        assert(!strcmp(ide.picker_items[0].label, name));
        assert(wsap_modals_confirm(&ide, false));
        assert(widget_text_contains(font_controls(settings, titles[i])->first_child, name));
        if (!i) {
            assert(!strcmp(ide.settings.ui_font_family, name));
            assert(ide.has_css_sheet && !first->editor->mono.family[0]);
        } else if (i == 1) {
            assert(!strcmp(first->editor->mono.family, name));
            assert(!strcmp(second->editor->mono.family, name));
            assert(!grid->mono.family[0] && !split->mono.family[0]);
        } else {
            assert(!strcmp(grid->mono.family, name) && !strcmp(split->mono.family, name));
            wui_tk_font_settings cfg;
            assert(wui_tk_font_get_settings(fonts, &cfg) == WUI_TK_OK);
            assert(!strcmp(cfg.cell_family, name));
            assert(grid->grid_font_epoch == grid->mono.font_epoch);
        }
        wsap_modals_open(&ide, kinds[i]);
        assert(!strcmp(ide.picker_items[0].payload, name));
        wsap_modals_close(&ide);
        free(name);
    }

    wsap_tab *fresh = wsap_ide_open_new_file(&ide);
    assert(fresh && !strcmp(fresh->editor->mono.family, first->editor->mono.family));
    assert(fresh->editor->font_size_px == 14);
    wsap_modals_open(&ide, WSAP_MODAL_BUFFER_FONT);
    if (strcmp(ide.settings.buffer_font_family, "monospace")) {
        assert(!strcmp(ide.picker_items[1].payload, "monospace"));
        wsap_modals_move_selection(&ide, 1, 0);
    }
    assert(wsap_modals_confirm(&ide, false));
    assert(!fresh->editor->mono.family[0] && !first->editor->mono.family[0]);
    assert(!strcmp(ide.settings.buffer_font_family, "monospace"));

    /* Settings files and profiles may specify fractional logical pixels. */
    ide.settings.ui_font_size = 16.5f;
    ide.settings.buffer_font_size = 15.75f;
    ide.settings.terminal_font_size = 14.5f;
    wsap_ide_sync_fonts(&ide);
    wsap_panels_refresh_settings(&ide);
    assert(find_widget_containing(font_controls(settings, "UI Font"), "16.5 px"));
    assert(find_widget_containing(font_controls(settings, "Buffer Font"), "15.75 px"));
    assert(find_widget_containing(font_controls(settings, "Terminal Font"), "14.5 px"));
    assert(first->editor->font_size_px == 15.75f && split->font_size_px == 14.5f);

    /* The value between the stepper buttons opens the size field with the
     * current value selected. Editing it must not resize open tabs yet. */
    const char *values[] = { "16.5 px", "15.75 px", "14.5 px" };
    for (size_t i = 0; i < 3; ++i) {
        press_button(find_widget_containing(font_controls(settings, titles[i]), values[i]));
        assert(ide.modal_kind == kinds[i]);
        wui_tk_widget *field = ide.modal_list->first_child->first_child;
        wui_tk_input *input = wui_tk_input_of(field);
        assert(input && wui_tk_input_selection(input, NULL, NULL));
        wui_tk_ui_event change = wui_tk_ui_event_text("10.25", 5, 0);
        assert(wui_tk_widget_event(field, &change));
        assert(!strcmp(wui_tk_input_text(input), "10.25"));
        assert(first->editor->font_size_px == 15.75f && split->font_size_px == 14.5f);
        assert(ide.settings.ui_font_size == 16.5f);
        wsap_modals_close(&ide);
    }
    wsap_tab *opened = wsap_ide_open_new_file(&ide);
    assert(opened && opened->editor->font_size_px == 15.75f);

    for (size_t i = 0; i < 3; ++i) {
        press_button(find_widget_containing(font_controls(settings, titles[i]), values[i]));
        wui_tk_widget *field = ide.modal_list->first_child->first_child;
        wui_tk_input *input = wui_tk_input_of(field);
        const char *bad[] = {
            "0", "7.999", i ? "48.01" : "36.01", "5.99pt", i ? "36.01 pt" : "27.01 pt",
            "7.99 px", "10.25em", "10.25 p", "10pxpt", "NaN", "1e1", "10..5",
        };
        for (size_t j = 0; j < sizeof(bad) / sizeof(bad[0]); ++j) {
            wui_tk_ui_event change = wui_tk_ui_event_text(bad[j], strlen(bad[j]), 0);
            assert(wui_tk_widget_event(field, &change));
            assert(!wsap_modals_confirm(&ide, false));
            assert(ide.modal_kind == kinds[i] && wui_tk_input_selection(input, NULL, NULL));
        }
        const char *text = i == 1 ? "10,25" : "10.25 px";
        wui_tk_ui_event change = wui_tk_ui_event_text(text, strlen(text), 0);
        assert(wui_tk_widget_event(field, &change));
        assert(wsap_modals_font_sample_size(&ide) == 10.25f);
        /* The press closes the picker, destroying the button before release. */
        wui_tk_ui_event apply = wui_tk_ui_event_key((wui_tk_key_event){
            .key = WUI_TK_UI_KEY_ENTER, .action = WUI_TK_UI_KEY_PRESS, .pressed = true,
        }, 1);
        assert(wui_tk_widget_event(find_widget_containing(ide.modal_list->last_child, "Apply"), &apply));
        assert(ide.modal_kind == WSAP_MODAL_NONE);
        assert(find_widget_containing(font_controls(settings, titles[i]), "10.25 px"));
        assert(ide.settings.ui_font_size == 10.25f);
        assert(first->editor->font_size_px == (i >= 1 ? 10.25f : 15.75f));
        assert(split->font_size_px == (i == 2 ? 10.25f : 14.5f));
    }
    assert(second->editor->font_size_px == 10.25f && grid->font_size_px == 10.25f);

    for (size_t i = 0; i < 3; ++i) {
        press_button(find_widget_containing(font_controls(settings, titles[i]), "10.25 px"));
        wui_tk_widget *control = ide.modal_list->first_child;
        wui_tk_input *input = wui_tk_input_of(control->first_child);
        press_button(find_widget_containing(control, "pt"));
        assert(!strcmp(wui_tk_input_text(input), "7.6875"));
        assert(wsap_modals_font_sample_size(&ide) == 10.25f);
        assert(wsap_modals_confirm(&ide, false));
        assert(find_widget_containing(font_controls(settings, titles[i]), "7.6875 pt"));
        assert(ide.settings.ui_font_size == 10.25f);
        assert(second->editor->font_size_px == 10.25f && grid->font_size_px == 10.25f);
    }
    const char *points[] = { "10", "10.25pt", "10,5 pt" };
    const char *labels[] = { "10 pt", "10.25 pt", "10.5 pt" };
    for (size_t i = 0; i < 3; ++i) {
        press_button(find_widget_containing(font_controls(settings, titles[i]), "7.6875 pt"));
        wui_tk_widget *field = ide.modal_list->first_child->first_child;
        wui_tk_ui_event edit = wui_tk_ui_event_text(points[i], strlen(points[i]), 0);
        assert(wui_tk_widget_event(field, &edit));
        assert(wsap_modals_confirm(&ide, false));
        assert(find_widget_containing(font_controls(settings, titles[i]), labels[i]));
    }
    assert(ide.settings.ui_font_size == 40.0f / 3.0f && ide.settings.ui_font_unit == WSAP_FONT_PT);
    assert(second->editor->font_size_px == 41.0f / 3.0f && grid->font_size_px == 14);
    wsap_ide_destroy(&ide);
    wui_tk_font_done_session(fonts);
}

static void test_panel_null_and_bounds_guards(void)
{
    assert(wsap_panels_project_tree(NULL) == NULL);
    wsap_panels_reset_project_scroll(NULL);
    wsap_panels_select_project_row(NULL, 0);

    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    wsap_ide_build_ui(&ide);
    wsap_panels_rebuild_slot(&ide, -1);
    wsap_panels_rebuild_slot(&ide, WSAP_DOCK_CAP);
    wsap_panels_git_reveal_commit(&ide, "0123456789abcdef");

    wui_tk_widget *welcome = wsap_panels_build_welcome_view(&ide);
    assert(welcome != NULL);
    wui_tk_widget_destroy(welcome);

    wui_tk_widget *diag = wsap_panels_build_diagnostics_view(&ide);
    assert(diag != NULL);
    wui_tk_widget_destroy(diag);

    wsap_ide_destroy(&ide);
}

int main(void)
{
    char root[512];
    test_temp_dir_create(root, sizeof(root), "panels");
    test_env_isolate(root);

    test_panel_null_and_bounds_guards();
    test_diagnostic_copy(root);
    test_search_list_direct_scroll();
    test_project_removal(root);
    test_large_project_tree(root);
    test_dock_tabs_svg_icons_tooltips_and_dnd();
    test_floating_tools();
    test_group_drag_and_guides();
    test_dock_tab_fade();
    test_git_panel_selected_entry_expand_collapse(root);
    test_git_panel_scrolls_wide_rows(root);
#ifdef WSAP_HAS_LIBGIT2
    test_git_history_and_close(root);
    test_git_discard_commands(root);
    test_git_discard(root);
    test_branch_filter(root);
    test_git_keyboard(root);
    test_git_jump_history(root);
    test_git_remote_buttons(root);
    test_git_line_selection(root);
    test_git_selection(root);
    test_git_drafts(root);
#endif
#ifdef WSAP_HAS_TS_C
    test_syntax_across_splits(root);
#endif
    test_outline_panel_selected_entry_expand_collapse(root);
    test_outline_rows(root);
    test_settings_nav_collapse_expand_and_state_cleanup();
    test_status_icons_after_theme_change(false);
    test_status_icons_after_theme_change(true);
    test_settings_resize();
    test_settings_in_splits();
    test_settings_overlay_controls();
    test_keymap_filter_shortcuts();
    test_keymap_tabs();
    test_font_rasterization();
    test_font_controls();
    test_guide_and_whitespace_settings();
    test_settings_switch_callback_without_action_handler();
    test_dock_size_controls();
    test_concurrent_ides_panel_state_isolation();
    test_pytest_panel(root);
    test_pytest_finder(root);
    test_project_config_lifetime(root);

    test_temp_dir_remove(root);
    printf("ui_panels_test: PASS\n");
    return 0;
}
