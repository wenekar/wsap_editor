#define _POSIX_C_SOURCE 200809L
#ifdef NDEBUG
#undef NDEBUG
#endif

#include <math.h>
#include <wui_tk/dpi.h>
#include <wui_tk/font.h>
#include <wui_tk/render.h>
#include <yasl/yasl.h>
#include "ui/dispatch.h"
#include "ui/dnd.h"
#include "ui/docking/docking.h"
#include "ui/icons/icons.h"
#include "ui/modals.h"
#include "ui/panels.h"
#include "ui/workspace.h"
#include "../test_support.h"

static bool rounded(const wsap_ide *ide)
{
    return strstr(ide->ui_root->impl.style_class, "floating") != NULL;
}

static void check_controls(wsap_ide *ide, const char *title)
{
    if (!ide->maximize_btn) return;
    wui_tk_widget *button = wui_tk_button_widget(ide->maximize_btn);
    assert(strcmp(wui_tk_widget_tooltip(button), title) == 0);
    wui_tk_str label = wui_tk_widget_text(button);
    assert(label.len == strlen(title) && !memcmp(label.data, title, label.len));
}

static void check_tabbar_scroll(wui_tk_widget *bar)
{
    /* Before layout the strip retains its requested offset without clamping. */
    bar->bounds = wui_tk_rect2i_make(0, 0, 180, 30);
    wui_tk_ui_event ev = wui_tk_ui_event_pointer((wui_tk_pointer_event){
        .kind = WUI_TK_POINTER_SCROLL, .pos = {10, 10}, .scroll_x = 2.5f, .scroll_y = -9,
    }, 1);
    assert(wui_tk_widget_event(bar, &ev));
    assert(wui_tk_widget_scroll_offset(bar).x == 2);
    assert(wui_tk_widget_event(bar, &ev));
    assert(wui_tk_widget_scroll_offset(bar).x == 5);
    ev.data.pointer.scroll_x = 0;
    ev.data.pointer.scroll_y = -0.5f;
    ev.data.pointer.notches = true;
    assert(wui_tk_widget_event(bar, &ev));
    assert(wui_tk_widget_scroll_offset(bar).x == 25);
    ev.data.pointer.mods = WUI_TK_UI_MOD_SHIFT;
    ev.data.pointer.scroll_y = 0.25f;
    assert(wui_tk_widget_event(bar, &ev));
    assert(wui_tk_widget_scroll_offset(bar).x == 15);
}

/* Returns the window width that leaves the menu as much room as width does with the window
 * controls on the right. On the left, their 98 pixels count twice because the title bar
 * reserves equal space on both sides of the centered search field. */
static int width_for_menu(const wsap_ide *ide, int width)
{
    return width + (ide->controls_on_left ? 2 * 98 : 0);
}

static void check_workspace_scale(wsap_ide *ide)
{
    wui_tk_widget_set_hidden(ide->dock_left, false);
    wui_tk_widget_set_hidden(ide->dock_right, false);
    wui_tk_widget_set_hidden(ide->dock_bottom, false);

    wui_tk_surface surface;
    wui_tk_surface_init(&surface, NULL, NULL);
    assert(wui_tk_surface_set_root(&surface, ide->ui_root));
    const float scales[] = { 2.0f, 1.25f, 1.0f };
    for (size_t i = 0; i < sizeof(scales) / sizeof(scales[0]); ++i) {
        float scale = scales[i];
        wui_tk_surface_set_scale(&surface, (wui_tk_css_scale_ctx){ .dpi_scale = scale });
        /* Sync on a high-DPI display, then move displays without reapplying settings. */
        if (i == 0) wsap_ide_sync_dock_sizes(ide);
        wui_tk_constraints limits = wui_tk_constraints_unbounded();
        assert(wui_tk_widget_measure(ide->dock_left, limits).x ==
               wui_tk_px(scale, (int)ide->settings.left_dock_width));
        assert(wui_tk_widget_measure(ide->dock_right, limits).x ==
               wui_tk_px(scale, (int)ide->settings.right_dock_width));
        assert(wui_tk_widget_measure(ide->dock_bottom, limits).y ==
               wui_tk_px(scale, (int)ide->settings.bottom_dock_height));

        /* A larger UI font needs more space for the inline menu. */
        ide->settings.ui_font_size = 14;
        wsap_ide_sync_chrome(ide, YASL_STATE_CSD, width_for_menu(ide, 1200), true);
        assert(!wui_tk_widget_is_hidden(ide->menu_strip) && !ide->title_compact);
        wsap_settings_zoom_ui(&ide->settings, 0);
        wsap_ide_sync_chrome(ide, YASL_STATE_CSD, width_for_menu(ide, 1200), true);
        assert(wui_tk_widget_is_hidden(ide->menu_strip) && !ide->title_compact);
        wsap_ide_sync_chrome(ide, YASL_STATE_CSD, width_for_menu(ide, 1440), true);
        assert(!wui_tk_widget_is_hidden(ide->menu_strip) && !ide->title_compact);
        wsap_ide_sync_chrome(ide, YASL_STATE_CSD, 360, true);
        assert(wui_tk_widget_is_hidden(ide->menu_strip) && ide->title_compact);
    }
    wui_tk_surface_destroy(&surface);
}

static void mount_workspace_font(wsap_ide *ide, wui_tk_surface *surface,
                                 wui_tk_css_sheet *sheet, float scale, float size)
{
    assert(wsap_theme_build_css(ide->theme, "sans-serif", size, sheet));
    wui_tk_surface_init(surface, NULL, NULL);
    wui_tk_surface_set_sheet(surface, sheet);
    wui_tk_surface_set_scale(surface, (wui_tk_css_scale_ctx){ .dpi_scale = scale });
    assert(wui_tk_surface_set_root(surface, ide->ui_root));
}

static void mount_workspace(wsap_ide *ide, wui_tk_surface *surface,
                            wui_tk_css_sheet *sheet, float scale)
{
    mount_workspace_font(ide, surface, sheet, scale, 14);
}

static void click_button(wui_tk_surface *surface, wui_tk_widget *button)
{
    wui_tk_rect2i r = wui_tk_widget_bounds(button);
    wui_tk_vec2i pos = { r.x + r.width / 2, r.y + r.height / 2 };
    assert(wui_tk_surface_hit_test(surface, pos) == button);
    wui_tk_ui_event ev = wui_tk_ui_event_pointer((wui_tk_pointer_event){
        .kind = WUI_TK_POINTER_PRESS, .button = WUI_TK_POINTER_BUTTON_PRIMARY, .pos = pos,
    }, 1);
    assert(wui_tk_surface_dispatch(surface, &ev));
    ev.data.pointer.kind = WUI_TK_POINTER_RELEASE;
    assert(wui_tk_surface_dispatch(surface, &ev));
    wui_tk_surface_prepare(surface);
}

static void menu_key(wui_tk_surface *surface, wui_tk_ui_key key)
{
    wui_tk_ui_event ev = wui_tk_ui_event_key((wui_tk_key_event){
        .key = key, .pressed = true, .action = WUI_TK_UI_KEY_PRESS,
    }, 1);
    assert(wui_tk_surface_dispatch(surface, &ev));
    wui_tk_surface_prepare(surface);
}

static void test_compact_menu(void)
{
    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    wsap_ide_build_ui(&ide);
    /* A window without a native surface hosts both menus inline. */
    ide.window = wui_tk_yasl_window_create(NULL, NULL);
    assert(ide.window && wui_tk_yasl_ui_mount(ide.window, &(wui_tk_yasl_ui_spec){
        .root = ide.ui_root, .content = &ide, .ui_font_size = 14,
    }));
    wsap_ide_refresh_style(&ide);
    wsap_ide_sync_chrome(&ide, YASL_STATE_CSD, 800, true);
    wui_tk_surface *surface = wui_tk_yasl_ui_surface(ide.window);
    wui_tk_surface_resize(surface, (wui_tk_vec2i){800, 600});
    wui_tk_surface_prepare(surface);
    click_button(surface, ide.menu_toggle);
    assert(wui_tk_yasl_menu_is_open(ide.window) && !ide.app_menu_active);
    menu_key(surface, WUI_TK_UI_KEY_DOWN);
    menu_key(surface, WUI_TK_UI_KEY_ENTER);
    assert(wui_tk_yasl_menu_is_open(ide.window) && ide.app_menu_active && ide.app_menu_index == 0);
    menu_key(surface, WUI_TK_UI_KEY_RIGHT);
    assert(ide.app_menu_index == 1);
    menu_key(surface, WUI_TK_UI_KEY_LEFT);
    assert(ide.app_menu_index == 0 && !wsap_ide_active_tab(&ide));
    menu_key(surface, WUI_TK_UI_KEY_DOWN);
    menu_key(surface, WUI_TK_UI_KEY_ENTER);
    assert(!wui_tk_yasl_menu_is_open(ide.window) && !ide.app_menu_active);
    assert(wsap_ide_active_editor(&ide));
    const char *title = wui_tk_yasl_window_title(ide.window);
    assert(title && !strcmp(title, "Untitled"));
    wui_tk_yasl_window_close(ide.window);
    ide.window = NULL;
    wsap_ide_destroy(&ide);
}

static void check_modified_mark(wui_tk_surface *surface, wui_tk_widget *button,
                                wui_tk_color accent, bool visible)
{
    wui_tk_scene scene = {0};
    assert(wui_tk_surface_build_scene(surface, &scene) == WUI_TK_OK);
    wui_tk_vec2i center = wui_tk_rect2i_center(button->bounds);
    unsigned count = 0;
    for (uint32_t i = 0; i < scene.op_count; i++) {
        const wui_tk_scene_op *op = &scene.ops[i];
        if (op->kind != WUI_TK_OP_CIRCLE ||
            !wui_tk_vec2i_eq(wui_tk_rect2i_center(op->bounds_px), center)) continue;
        assert(op->bounds_px.width == 2 * wui_tk_widget_px(button, 3));
        assert(wui_tk_color_eq(op->color0, accent));
        count++;
    }
    assert(count == (unsigned)visible);
    wui_tk_scene_destroy(&scene);
}

static void test_modified_tab(void)
{
    wsap_ide ide;
    assert(wsap_ide_init(&ide, false));
    wsap_ide_build_ui(&ide);
    wsap_tab *first = wsap_ide_open_new_file(&ide);
    wsap_tab *next = wsap_ide_open_new_file(&ide);
    assert(first && next && first != next);
    wsap_ide_activate_tab(&ide, ide.active_pane, 0);
    wui_tk_surface surface;
    wui_tk_css_sheet sheet = {0};
    mount_workspace(&ide, &surface, &sheet, 1);
    wui_tk_widget *button = wui_tk_button_widget(first->close_button);
    wui_tk_widget *neighbor = wui_tk_button_widget(next->close_button)->parent;
    wui_tk_ui_event input = wui_tk_ui_event_text("x", 1, 1);
    const float scales[] = {1, 1.25f, 2};
    for (size_t i = 0; i < sizeof(scales) / sizeof(scales[0]); ++i) {
        float scale = scales[i];
        wui_tk_surface_set_scale(&surface, (wui_tk_css_scale_ctx){.dpi_scale = scale});
        wui_tk_surface_resize(&surface, (wui_tk_vec2i){wui_tk_px(scale, 1440), wui_tk_px(scale, 800)});
        wui_tk_surface_prepare(&surface);
        wui_tk_rect2i box = button->bounds, following = neighbor->bounds;
        assert(box.width == wui_tk_px(scale, 20) && box.height == box.width);
        assert(wui_tk_widget_event(&first->editor->widget, &input));
        assert(first->shown_dirty && strstr(wui_tk_widget_tooltip(button), "unsaved"));
        check_modified_mark(&surface, button, ide.theme->accent, true);
        assert(wui_tk_rect2i_eq(box, button->bounds) && wui_tk_rect2i_eq(following, neighbor->bounds));

        wui_tk_widget_set_style_pseudo(button, WUI_TK_CSS_PSEUDO_FOCUS_VISIBLE);
        check_modified_mark(&surface, button, ide.theme->accent, false);
        wui_tk_widget_set_style_pseudo(button, 0);
        assert(wsap_dispatch_action(&ide, WSAP_ACT_EDITOR_UNDO, NULL));
        assert(!first->shown_dirty && !strcmp(wui_tk_widget_tooltip(button), "Close Tab"));
        assert(!editor_document_has_draft(first->editor->doc));
        check_modified_mark(&surface, button, ide.theme->accent, false);
        assert(wui_tk_rect2i_eq(box, button->bounds) && wui_tk_rect2i_eq(following, neighbor->bounds));
    }
    assert(wui_tk_widget_event(&first->editor->widget, &input));
    wui_tk_ui_event hover = wui_tk_ui_event_pointer((wui_tk_pointer_event){
        .kind = WUI_TK_POINTER_MOTION, .pos = wui_tk_rect2i_center(button->bounds),
    }, 2);
    (void)wui_tk_surface_dispatch(&surface, &hover);
    check_modified_mark(&surface, button, ide.theme->accent, false);
    click_button(&surface, button);
    assert(ide.pending_close_tab == first && ide.dirty_prompt_active);
    wsap_modals_close(&ide);
    assert(!ide.pending_close_tab && first->shown_dirty);
    assert(editor_document_has_draft(first->editor->doc));
    click_button(&surface, button);
    assert(ide.pending_close_tab == first && wsap_modals_confirm(&ide, true));
    assert(ide.active_pane->tab_count == 1 && wsap_ide_active_tab(&ide) == next);
    assert(wui_tk_surface_finish(&surface));
    wui_tk_css_sheet_destroy(&sheet);
    wsap_ide_destroy(&ide);
}

static void test_title_actions(const char *root)
{
    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    wsap_ide_build_ui(&ide);
    const wsap_icon_id controls[] = {
        WSAP_ICON_SEARCH, WSAP_ICON_ARROW_LEFT, WSAP_ICON_ARROW_RIGHT,
        WSAP_ICON_SIDEBAR, WSAP_ICON_SIDEBAR_OFF,
        WSAP_ICON_PANEL, WSAP_ICON_PANEL_OFF,
        WSAP_ICON_RIGHT_SIDEBAR, WSAP_ICON_RIGHT_SIDEBAR_OFF,
    };
    for (unsigned size = 16; size <= 32; size += 16) {
        wui_tk_image_ref masks[sizeof(controls) / sizeof(*controls)];
        for (size_t i = 0; i < sizeof(controls) / sizeof(*controls); ++i) {
            assert(wsap_icon_cache_get(ide.icon_cache, controls[i],
                                       wui_tk_rgb(255, 255, 255), size, &masks[i]));
            for (size_t j = 0; j < i; ++j)
                assert(memcmp(masks[i].pixels, masks[j].pixels, size * size * sizeof(uint32_t)));
        }
    }
    wui_tk_surface surface;
    wui_tk_css_sheet sheet = {0};
    mount_workspace(&ide, &surface, &sheet, 1);
    int widths[] = {360, 580, 960, 1280, 1600, 2560};
    float scales[] = {1, 1.25f, 2};
    int order[] = {WSAP_DOCK_LEFT, WSAP_DOCK_BOTTOM, WSAP_DOCK_RIGHT};
    for (size_t s = 0; s < sizeof(scales) / sizeof(scales[0]); s++) {
        float scale = scales[s];
        wui_tk_surface_set_scale(&surface, (wui_tk_css_scale_ctx){.dpi_scale = scale});
        for (size_t i = 0; i < sizeof(widths) / sizeof(widths[0]); i++) {
            int width = widths[i], px = wui_tk_px(scale, width);
            wsap_ide_sync_chrome(&ide, YASL_STATE_CSD, width, false);
            wui_tk_surface_resize(&surface, (wui_tk_vec2i){px, wui_tk_px(scale, 700)});
            wui_tk_surface_prepare(&surface);
            wui_tk_rect2i search = ide.title_search->bounds;
            assert(search.width >= wui_tk_px(scale, 28));
            if (width >= 580) {
                assert(abs(2 * search.x + search.width - px) <= 4);
                wui_tk_widget *label = wui_tk_label_widget(ide.title_label);
                assert(label->bounds.width > 0);
                if (label->prev_sibling) {
                    int gap = label->bounds.x - wui_tk_rect2i_end(label->prev_sibling->bounds).x;
                    assert(gap >= wui_tk_px(scale, 8) - 1);
                }
            }
            assert(ide.title_back->bounds.x < ide.title_forward->bounds.x);
            assert(wui_tk_rect2i_end(ide.title_forward->bounds).x <= search.x);
            int end = wui_tk_rect2i_end(search).x;
            for (int j = 0; j < 3; j++) {
                wui_tk_widget *button = wui_tk_button_widget(ide.title_docks[order[j]]);
                assert(button->bounds.x >= end);
                end = wui_tk_rect2i_end(button->bounds).x;
            }
            assert(end <= px);
            if (!ide.controls_on_left && ide.maximize_btn) {
                assert(ide.window_controls->bounds.x >= end);
                assert(wui_tk_rect2i_end(ide.window_controls->bounds).x <= px);
            }
        }
    }
    assert(wui_tk_widget_is_disabled(ide.title_back));
    assert(wui_tk_widget_is_disabled(ide.title_forward));
    char paths[2][PATH_MAX];
    test_path_join(paths[0], PATH_MAX, root, "nav-first.txt");
    test_path_join(paths[1], PATH_MAX, root, "nav-second.txt");
    for (int i = 0; i < 2; i++) {
        test_write_string(paths[i], "jump\n");
        assert(wsap_ide_open_file(&ide, paths[i], 1, 1));
    }
    wsap_ide_sync_chrome(&ide, YASL_STATE_CSD, 2560, false);
    wui_tk_surface_prepare(&surface);
    assert(!wui_tk_widget_is_disabled(ide.title_back));
    click_button(&surface, ide.title_back);
    assert(!strcmp(wsap_ide_active_tab(&ide)->path, paths[0]));
    wsap_ide_sync_chrome(&ide, YASL_STATE_CSD, 2560, false);
    wui_tk_surface_prepare(&surface);
    assert(wui_tk_widget_is_disabled(ide.title_back));
    assert(!wui_tk_widget_is_disabled(ide.title_forward));
    click_button(&surface, ide.title_forward);
    assert(!strcmp(wsap_ide_active_tab(&ide)->path, paths[1]));
    wui_tk_rect2i view = wsap_ide_active_editor(&ide)->widget.bounds;
    wui_tk_ui_event side = wui_tk_ui_event_pointer((wui_tk_pointer_event){
        .kind = WUI_TK_POINTER_PRESS, .button = WUI_TK_POINTER_BUTTON_EXTRA_1,
        .pos = { view.x + view.width / 2, view.y + view.height / 2 },
    }, 3);
    wui_tk_widget_capture_pointer(ide.ui_root);
    (void)wui_tk_surface_dispatch(&surface, &side);
    assert(!strcmp(wsap_ide_active_tab(&ide)->path, paths[1]));
    wui_tk_widget_release_pointer(ide.ui_root);
    assert(wui_tk_surface_dispatch(&surface, &side));
    assert(!strcmp(wsap_ide_active_tab(&ide)->path, paths[0]));
    wui_tk_surface_prepare(&surface);
    side.data.pointer.button = WUI_TK_POINTER_BUTTON_EXTRA_2;
    side.data.pointer.kind = WUI_TK_POINTER_RELEASE;
    (void)wui_tk_surface_dispatch(&surface, &side);
    assert(!strcmp(wsap_ide_active_tab(&ide)->path, paths[0]));
    side.data.pointer.kind = WUI_TK_POINTER_PRESS;
    assert(wui_tk_surface_dispatch(&surface, &side));
    assert(!strcmp(wsap_ide_active_tab(&ide)->path, paths[1]));
    assert(wsap_dispatch_action(&ide, WSAP_ACT_PANE_ACTIVATE_ITEM, "0"));
    assert(!strcmp(wsap_ide_active_tab(&ide)->path, paths[0]));
    wsap_ide_sync_chrome(&ide, YASL_STATE_CSD, 2560, false);
    wui_tk_surface_prepare(&surface);
    click_button(&surface, ide.title_back);
    assert(!strcmp(wsap_ide_active_tab(&ide)->path, paths[1]));
    ide.dock_active_panel[WSAP_DOCK_BOTTOM] = WSAP_PANEL_PROBLEMS;
    for (int j = 0; j < 3; j++) {
        int slot = order[j];
        bool open = wsap_dock_is_open(&ide, slot);
        click_button(&surface, wui_tk_button_widget(ide.title_docks[slot]));
        wsap_ide_sync_chrome(&ide, YASL_STATE_CSD, 2560, false);
        wui_tk_surface_prepare(&surface);
        assert(wsap_dock_is_open(&ide, slot) != open);
        assert(!!(ide.chrome_docks & (1u << slot)) != open);
    }
    assert(ide.dock_active_panel[WSAP_DOCK_BOTTOM] == WSAP_PANEL_PROBLEMS);
    click_button(&surface, ide.title_search);
    assert(ide.modal_kind == WSAP_MODAL_FILE_FINDER);
    wsap_modals_close(&ide);
    assert(wui_tk_surface_finish(&surface));
    wui_tk_css_sheet_destroy(&sheet);
    wsap_ide_destroy(&ide);
}

static wui_tk_ui_event press_sash(wui_tk_surface *surface, wui_tk_widget *sash)
{
    wui_tk_rect2i r = wui_tk_widget_bounds(sash);
    assert(r.width && r.height);
    wui_tk_ui_event ev = wui_tk_ui_event_pointer((wui_tk_pointer_event){
        .kind = WUI_TK_POINTER_PRESS, .button = WUI_TK_POINTER_BUTTON_PRIMARY,
        .pos = { r.x + r.width / 2, r.y + r.height / 2 },
    }, 1);
    assert(wui_tk_surface_dispatch(surface, &ev));
    assert(wui_tk_widget_is_captured(sash));
    return ev;
}

static void move_sash(wui_tk_surface *surface, wui_tk_ui_event *ev, int dx, int dy, bool release)
{
    ev->data.pointer.kind = release ? WUI_TK_POINTER_RELEASE : WUI_TK_POINTER_MOTION;
    ev->data.pointer.pos.x += dx;
    ev->data.pointer.pos.y += dy;
    assert(wui_tk_surface_dispatch(surface, ev));
    if (release) assert(!wui_tk_surface_captured(surface));
    wui_tk_surface_prepare(surface);
}

static void escape_sash(wui_tk_surface *surface, wui_tk_ui_event drag)
{
    wui_tk_ui_event escape = wui_tk_ui_event_key((wui_tk_key_event){
        .key = WUI_TK_UI_KEY_ESCAPE, .pressed = true, .action = WUI_TK_UI_KEY_PRESS,
    }, 2);
    assert(wui_tk_surface_dispatch(surface, &escape));
    assert(!wui_tk_surface_captured(surface));
    drag.data.pointer.kind = WUI_TK_POINTER_RELEASE;
    (void)wui_tk_surface_dispatch(surface, &drag);
    wui_tk_surface_prepare(surface);
}

static void check_split(wsap_pane_node *node, wui_tk_widget *widget)
{
    if (node->pane) {
        assert(node->pane->root == widget);
        return;
    }
    wui_tk_rect2i r = wui_tk_widget_bounds(widget);
    wui_tk_rect2i a = wui_tk_widget_bounds(widget->first_child);
    wui_tk_rect2i b = wui_tk_widget_bounds(widget->last_child);
    wui_tk_rect2i sash = wui_tk_widget_bounds(widget->first_child->next_sibling);
    assert(a.x == r.x && a.y == r.y && a.width > 0 && a.height > 0);
    assert(b.width > 0 && b.height > 0);
    assert(wui_tk_vec2i_eq(wui_tk_rect2i_end(b), wui_tk_rect2i_end(r)));
    if (node->dir == WSAP_SPLIT_VERTICAL) {
        assert(sash.height == wui_tk_widget_px(widget, 4) && sash.width == r.width);
        assert(a.y + a.height == sash.y && sash.y + sash.height == b.y);
        assert(fabsf(a.height - (r.height - sash.height) * node->ratio) <= 0.51f);
    } else {
        assert(sash.width == wui_tk_widget_px(widget, 4) && sash.height == r.height);
        assert(a.x + a.width == sash.x && sash.x + sash.width == b.x);
        assert(fabsf(a.width - (r.width - sash.width) * node->ratio) <= 0.51f);
    }
    check_split(node->first, widget->first_child);
    check_split(node->second, widget->last_child);
}

static void test_split_resize(const char *root)
{
    char paths[4][PATH_MAX], json[4 * PATH_MAX + 768];
    for (int i = 0; i < 4; ++i) {
        char name[] = "1.txt";
        name[0] += i;
        test_path_join(paths[i], sizeof(paths[i]), root, name);
        test_write_string(paths[i], "hello\n");
    }
    snprintf(json, sizeof(json),
        "{\"docks\":{\"left_open\":true,\"right_open\":true,\"bottom_open\":false,"
        "\"left_width\":144,\"right_width\":740},\"pane_tree\":{\"dir\":\"horizontal\",\"ratio\":0.2,"
        "\"first\":{\"tabs\":[{\"kind\":1,\"path\":\"%s\"}]},"
        "\"second\":{\"dir\":\"horizontal\",\"ratio\":0.7,"
        "\"first\":{\"tabs\":[{\"kind\":1,\"path\":\"%s\"}]},"
        "\"second\":{\"dir\":\"vertical\",\"ratio\":0.3,"
        "\"first\":{\"tabs\":[{\"kind\":1,\"path\":\"%s\"}]},"
        "\"second\":{\"tabs\":[{\"kind\":1,\"path\":\"%s\"}]}}}}}",
        paths[0], paths[1], paths[2], paths[3]);
    char *path = wsap_settings_session_path();
    assert(path);
    test_write_string(path, json);
    free(path);

    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    wsap_ide_build_ui(&ide);
    assert(wsap_ide_restore_session(&ide));
    assert(ide.settings.left_dock_width == 144 && ide.settings.right_dock_width == 740);
    assert(ide.pane_root->ratio == 0.2f && ide.pane_root->second->ratio == 0.7f);
    assert(ide.pane_root->second->second->ratio == 0.3f);

    wui_tk_css_sheet sheet = {0};
    wui_tk_surface surface;
    mount_workspace(&ide, &surface, &sheet, 1);
    const float scales[] = {1.25f, 2.0f, 1.0f};
    for (size_t i = 0; i < sizeof(scales) / sizeof(scales[0]); ++i) {
        wui_tk_surface_set_scale(&surface, (wui_tk_css_scale_ctx){ .dpi_scale = scales[i] });
        wui_tk_surface_resize(&surface, (wui_tk_vec2i){2400, 1100});
        check_split(ide.pane_root, ide.panes_host->first_child);
        wsap_ide_rebuild_panes(&ide);
        wui_tk_surface_prepare(&surface);
        check_split(ide.pane_root, ide.panes_host->first_child);
        wui_tk_surface_resize(&surface, (wui_tk_vec2i){620, 380});
        assert(ide.center_area->bounds.width > 0);
        assert(ide.dock_right->bounds.x + ide.dock_right->bounds.width == 620);
        check_split(ide.pane_root, ide.panes_host->first_child);
        assert(ide.settings.left_dock_width == 144 && ide.settings.right_dock_width == 740);
    }
    wui_tk_surface_resize(&surface, (wui_tk_vec2i){2400, 1100});
    wui_tk_widget *split = ide.panes_host->first_child->last_child;
    wui_tk_widget *sash = split->first_child->next_sibling;
    int x = sash->bounds.x;
    wui_tk_ui_event drag = press_sash(&surface, sash);
    move_sash(&surface, &drag, -70, 0, false);
    assert(sash->bounds.x == x - 70);
    escape_sash(&surface, drag);
    assert(sash->bounds.x == x && ide.pane_root->second->ratio == 0.7f);
    drag = press_sash(&surface, sash);
    move_sash(&surface, &drag, -70, 0, false);
    /* The parent can move during a drag. Release can carry the final delta. */
    wui_tk_surface_resize(&surface, (wui_tk_vec2i){2200, 1100});
    move_sash(&surface, &drag, 5, 0, true);
    assert(sash->bounds.x == x - 65);
    float ratio = ide.pane_root->second->ratio;
    check_split(ide.pane_root, ide.panes_host->first_child);
    sash = split->last_child->first_child->next_sibling;
    int y = sash->bounds.y;
    drag = press_sash(&surface, sash);
    move_sash(&surface, &drag, 0, 33, true);
    assert(sash->bounds.y == y + 33);
    float vertical = ide.pane_root->second->second->ratio;
    assert(wui_tk_surface_finish(&surface));
    wui_tk_css_sheet_destroy(&sheet);
    ide.headless = false;
    assert(wsap_ide_save_session(&ide));
    ide.headless = true;
    wsap_ide_destroy(&ide);
    assert(wsap_ide_init(&ide, true));
    assert(wsap_ide_restore_session(&ide));
    assert(ide.pane_root->second->ratio == ratio);
    assert(ide.pane_root->second->second->ratio == vertical);
    wsap_ide_destroy(&ide);
}

static void test_dock_resize(void)
{
    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    wsap_ide_build_ui(&ide);
    wsap_ide_reset_dock_layout(&ide);
    wsap_tab *file = wsap_ide_open_new_file(&ide);
    assert(file && file->editor);
    wui_tk_css_sheet sheet = {0};
    wui_tk_surface surface;
    mount_workspace(&ide, &surface, &sheet, 1.25f);
    wsap_ide_focus_active_content(&ide);
    wsap_ide_activate_dock_panel(&ide, WSAP_PANEL_DIAGNOSTICS);
    ide.settings.left_dock_width = 900;
    ide.settings.right_dock_width = 700;
    wsap_ide_sync_dock_sizes(&ide);
    wui_tk_surface_resize(&surface, (wui_tk_vec2i){850, 875});
    assert(ide.dock_left->bounds.width == 350 && ide.dock_right->bounds.width == 350);
    assert(ide.center_area->bounds.width == 150);
    wsap_ide_resize_dock(&ide, WSAP_DOCK_LEFT, 20, false);
    assert(ide.settings.left_dock_width == 900);
    wui_tk_surface_resize(&surface, (wui_tk_vec2i){2700, 875});
    assert(ide.dock_left->bounds.width == 1125 && ide.dock_right->bounds.width == 875);
    wui_tk_surface_resize(&surface, (wui_tk_vec2i){850, 875});
    assert(wsap_dispatch_action(&ide, WSAP_ACT_WORKSPACE_DECREASE_OPEN_DOCKS_SIZE, "{\"px\":20}"));
    wui_tk_surface_prepare(&surface);
    assert(ide.dock_left->bounds.width == 325 && ide.dock_right->bounds.width == 325);
    assert(ide.center_area->bounds.width == 200);
    ide.settings.left_dock_width = 900;
    ide.settings.right_dock_width = 700;
    wsap_ide_sync_dock_sizes(&ide);
    wui_tk_surface_prepare(&surface);
    wui_tk_ui_event drag = press_sash(&surface, ide.sash_left);
    move_sash(&surface, &drag, -25, 0, true);
    assert(ide.settings.left_dock_width == 260 && ide.dock_left->bounds.width == 325);
    assert(ide.active_dock == WSAP_DOCK_LEFT);
    assert(wsap_dispatch_action(&ide, WSAP_ACT_WORKSPACE_DECREASE_ACTIVE_DOCK_SIZE, "{\"px\":20}"));
    wui_tk_surface_prepare(&surface);
    assert(ide.dock_left->bounds.width == 300);
    assert(ide.dock_right->bounds.width == 400);
    drag = press_sash(&surface, ide.sash_right);
    move_sash(&surface, &drag, 25, 0, false);
    assert(ide.settings.right_dock_width == 300);
    escape_sash(&surface, drag);
    assert(ide.settings.right_dock_width == 700 && ide.dock_right->bounds.width == 400);
    assert(ide.active_dock == WSAP_DOCK_LEFT && wui_tk_widget_has_focus(&file->editor->widget));
    drag = press_sash(&surface, ide.sash_right);
    move_sash(&surface, &drag, 25, 0, false);
    wui_tk_surface_cancel_capture(&surface);
    assert(!wui_tk_surface_captured(&surface));
    assert(ide.settings.right_dock_width == 300 && ide.dock_right->bounds.width == 375);
    assert(wui_tk_widget_has_focus(&file->editor->widget));

    drag = press_sash(&surface, ide.sash_right);
    move_sash(&surface, &drag, -10, 0, false);
    ide.settings.right_dock_width = 275;
    wsap_ide_sync_dock_sizes(&ide);
    assert(!wui_tk_surface_captured(&surface));
    drag.data.pointer.kind = WUI_TK_POINTER_RELEASE;
    drag.data.pointer.pos.x -= 10;
    (void)wui_tk_surface_dispatch(&surface, &drag);
    assert(ide.settings.right_dock_width == 275);
    drag = press_sash(&surface, ide.sash_right);
    move_sash(&surface, &drag, 25, 0, false);
    wsap_ide_resize_dock(&ide, WSAP_DOCK_RIGHT, 5, false);
    assert(!wui_tk_surface_captured(&surface) && ide.settings.right_dock_width == 260);

    wsap_ide_move_dock_panel(&ide, WSAP_PANEL_OUTLINE, WSAP_DOCK_TOP, 0);
    wsap_ide_activate_dock_panel(&ide, WSAP_PANEL_PROBLEMS);
    ide.top_dock_height = 800;
    ide.settings.bottom_dock_height = 800;
    wsap_ide_sync_dock_sizes(&ide);
    wui_tk_surface_prepare(&surface);
    int top = ide.dock_top->bounds.height;
    int bottom = ide.dock_bottom->bounds.height;
    assert(top > 200 && bottom > 200 && top + bottom == ide.center_area->bounds.height);
    wsap_ide_resize_dock(&ide, WSAP_DOCK_BOTTOM, -20, false);
    wui_tk_surface_prepare(&surface);
    assert(ide.dock_bottom->bounds.height == bottom - 25);
    drag = press_sash(&surface, ide.dock_top->last_child);
    move_sash(&surface, &drag, 0, -25, true);
    assert(ide.dock_top->bounds.height == top);
    assert(ide.panes_host->bounds.height == 25);

    /* Fractional dock heights at 2.5x must round to the same shared sash edge. */
    wui_tk_surface_set_scale(&surface, (wui_tk_css_scale_ctx){ .dpi_scale = 2.5f });
    ide.top_dock_height = 216.6f;
    ide.settings.bottom_dock_height = 515.9f;
    wsap_ide_sync_dock_sizes(&ide);
    wui_tk_surface_resize(&surface, (wui_tk_vec2i){3000, 2000});
    int left = ide.sash_left->bounds.x;
    int edge = ide.sash_bottom->bounds.y;
    drag = press_sash(&surface, ide.sash_left);
    move_sash(&surface, &drag, 1, 0, false);
    assert(ide.sash_left->bounds.x == left + 1);
    escape_sash(&surface, drag);
    assert(ide.sash_left->bounds.x == left);
    drag = press_sash(&surface, ide.sash_bottom);
    move_sash(&surface, &drag, 0, 1, false);
    assert(ide.sash_bottom->bounds.y == edge + 1);
    escape_sash(&surface, drag);
    assert(ide.settings.bottom_dock_height == 515.9f && ide.sash_bottom->bounds.y == edge);
    int chrome = 2000 - ide.body->bounds.height;
    wui_tk_surface_resize(&surface, (wui_tk_vec2i){3000, chrome + 1829});
    assert(ide.dock_top->bounds.height + ide.dock_bottom->bounds.height == 1829);
    wui_tk_surface_resize(&surface, (wui_tk_vec2i){3000, chrome + 3});
    assert(ide.dock_top->last_child->bounds.height == ide.dock_top->bounds.height);
    assert(ide.sash_bottom->bounds.height == ide.dock_bottom->bounds.height);
    wui_tk_surface_set_scale(&surface, (wui_tk_css_scale_ctx){ .dpi_scale = 1.25f });
    wui_tk_surface_resize(&surface, (wui_tk_vec2i){850, 875});

    wsap_ide_focus_dock_panel(&ide, WSAP_PANEL_SEARCH);
    assert(wui_tk_widget_has_focus(wui_tk_input_widget(ide.dock_search_input)));
    wsap_ide_close_dock(&ide, WSAP_DOCK_RIGHT);
    assert(wui_tk_widget_has_focus(wui_tk_input_widget(ide.dock_search_input)));
    assert(wsap_dispatch_action(&ide, WSAP_ACT_WORKSPACE_TOGGLE_ZOOM, NULL));
    assert(ide.zoomed && ide.focused_dock < 0 && wui_tk_widget_has_focus(&file->editor->widget));
    assert(ide.settings.left_dock_open && wui_tk_widget_is_hidden(ide.dock_left));
    wsap_ide_sync_chrome(&ide, YASL_STATE_CSD, 680, true);
    assert(!(ide.chrome_docks & (1u << WSAP_DOCK_LEFT)));
    assert(wsap_dispatch_action(&ide, WSAP_ACT_WORKSPACE_TOGGLE_LEFT_DOCK, NULL));
    assert(!ide.zoomed && !wui_tk_widget_is_hidden(ide.dock_left));
    assert(wui_tk_widget_is_hidden(ide.dock_right));
    assert(!wui_tk_widget_is_hidden(ide.dock_top) && !wui_tk_widget_is_hidden(ide.dock_bottom));

    wsap_ide_reset_dock_layout(&ide);
    wui_tk_surface_prepare(&surface);
    assert(!wsap_ide_tick_dock_anims(&ide, 10));
    wsap_ide_toggle_dock(&ide, WSAP_DOCK_RIGHT);
    assert(wsap_ide_tick_dock_anims(&ide, 11));
    wui_tk_surface_prepare(&surface);
    assert(ide.dock_right->bounds.width == 0);
    assert(wsap_ide_tick_dock_anims(&ide, 65));
    wui_tk_surface_prepare(&surface);
    int width = ide.dock_right->bounds.width;
    assert(width > 200 && width < 375);
    drag = press_sash(&surface, ide.sash_right);
    move_sash(&surface, &drag, 25, 0, true);
    assert(abs(ide.dock_right->bounds.width - (width - 25)) <= 1);
    assert(!wsap_ide_tick_dock_anims(&ide, 70));
    wsap_ide_toggle_dock(&ide, WSAP_DOCK_RIGHT);
    assert(wsap_ide_tick_dock_anims(&ide, 80));
    assert(wsap_ide_tick_dock_anims(&ide, 100));
    wui_tk_surface_prepare(&surface);
    int closing = ide.dock_right->bounds.width;
    assert(closing > 0 && closing < width - 25);
    wsap_ide_toggle_dock(&ide, WSAP_DOCK_RIGHT);
    assert(wsap_ide_tick_dock_anims(&ide, 101));
    assert(!wsap_ide_tick_dock_anims(&ide, 350));
    wui_tk_surface_prepare(&surface);
    assert(!wui_tk_widget_is_hidden(ide.dock_right));
    assert(abs(ide.dock_right->bounds.width - (width - 25)) <= 1);
    assert(wsap_ide_toggle_float(&ide, WSAP_PANEL_FILES, true));
    wsap_ide_focus_active_content(&ide);
    wsap_ide_set_dock_open(&ide, WSAP_DOCK_LEFT, true);
    assert(ide.settings.left_dock_open && wsap_ide_dock_of_panel(&ide, WSAP_PANEL_FILES) == WSAP_DOCK_LEFT);
    assert(ide.focused_dock < 0 && wui_tk_widget_has_focus(&file->editor->widget));
    assert(wui_tk_surface_finish(&surface));
    wui_tk_css_sheet_destroy(&sheet);
    wsap_ide_destroy(&ide);
}

static void check_bottom_dock_resize(wsap_ide *ide)
{
    wui_tk_css_sheet sheet = { 0 };
    wui_tk_surface surface;
    const float scale = 1.25f;
    mount_workspace(ide, &surface, &sheet, scale);
    wsap_ide_focus_dock_panel(ide, WSAP_PANEL_PROBLEMS);
    wui_tk_widget *panel = wui_tk_surface_focused(&surface);
    assert(panel && panel != &wsap_ide_active_editor(ide)->widget);
    wui_tk_vec2i tall = wui_tk_vec2i_make(1600, 1800);
    wui_tk_surface_resize(&surface, tall);
    wui_tk_ui_event drag = press_sash(&surface, ide->sash_bottom);
    move_sash(&surface, &drag, 0, -wui_tk_px(scale, 600), false);
    move_sash(&surface, &drag, 0, 0, true);
    assert(wui_tk_widget_bounds(ide->dock_bottom).height == wui_tk_px(scale, 820));
    assert(wui_tk_surface_focused(&surface) == panel);
    assert(wsap_dispatch_action(ide, WSAP_ACT_WORKSPACE_INCREASE_ACTIVE_DOCK_SIZE, "{\"px\":300}"));
    wui_tk_surface_prepare(&surface);
    assert(wui_tk_widget_bounds(ide->dock_bottom).height == wui_tk_px(scale, 1120));

    /* A full-height dock keeps its sash visible and retains its preferred size. */
    wui_tk_surface_resize(&surface, wui_tk_vec2i_make(1600, 720));
    wui_tk_rect2i dock = wui_tk_widget_bounds(ide->dock_bottom);
    assert(dock.height > 0 && wui_tk_rect2i_end(dock).y == wui_tk_widget_bounds(ide->statusbar).y);
    wui_tk_rect2i center = wui_tk_widget_bounds(ide->center_area);
    assert(dock.y == center.y && dock.height == center.height);
    wui_tk_rect2i sash = wui_tk_widget_bounds(ide->sash_bottom);
    assert(sash.y == center.y && sash.height > 0);
    assert(wui_tk_widget_bounds(ide->panes_host).height == 0);
    wui_tk_surface_resize(&surface, tall);
    assert(wui_tk_widget_bounds(ide->dock_bottom).height == wui_tk_px(scale, 1120));

    /* A diagnostics refresh rebuilds the panel without taking away its focus. */
    wsap_panels_rebuild_bottom(ide);
    assert(wui_tk_surface_focused(&surface) == ide->dock_bottom_body->last_child);
    assert(wui_tk_surface_finish(&surface));
    wui_tk_css_sheet_destroy(&sheet);
}

static void check_welcome(const wsap_ide *ide, bool visible)
{
    assert(!wsap_ide_active_tab(ide) && ide->pane_root->pane == ide->active_pane);
    wui_tk_widget *child = ide->panes_host->first_child;
    if (visible) {
        assert(child && child->impl.style_class && strstr(child->impl.style_class, "ide-welcome"));
    } else {
        assert(!child);
    }
}

static void check_tool_ownership(const wsap_ide *ide)
{
    bool seen[WSAP_PANEL_COUNT] = {0};
    for (int d = 0; d < WSAP_DOCK_CAP; ++d) {
        bool active = false;
        for (size_t i = 0; i < ide->dock_panel_count[d]; ++i) {
            wsap_dock_panel_id id = ide->dock_panels[d][i];
            assert(id < WSAP_PANEL_COUNT && !seen[id]);
            seen[id] = true;
            if (ide->dock_active_panel[d] == id) active = true;
        }
        assert(active || !ide->dock_panel_count[d]);
    }
    for (int id = 0; id < WSAP_PANEL_COUNT; ++id) assert(seen[id]);
}

static void test_live_dock_settings(void)
{
    char *config = wsap_settings_config_path();
    char *session = wsap_settings_session_path();
    assert(config && session);
    test_write_string(config, "{\"left_dock_panel\":\"search\",\"left_dock_width\":425}");
    wsap_ide ide;
    assert(wsap_ide_init(&ide, false));
    wsap_ide_build_ui(&ide);
    wsap_tab *file = wsap_ide_open_new_file(&ide);
    assert(file && file->editor);
    wui_tk_css_sheet sheet = {0};
    wui_tk_surface surface;
    mount_workspace(&ide, &surface, &sheet, 2);
    wui_tk_surface_resize(&surface, (wui_tk_vec2i){2800, 1600});
    assert(ide.dock_left->bounds.width == 850 && ide.dock_search_input);
    assert(ide.dock_active_panel[WSAP_DOCK_LEFT] == WSAP_PANEL_SEARCH);
    assert(wui_tk_widget_is_hidden(ide.dock_right));
    test_write_string(session, "{\"docks\":{\"panels\":[[0,1,2,3,4],[9,10],[6,5,7,8]]}}");
    (void)wsap_ide_restore_session(&ide);
    assert(ide.dock_search_input && ide.dock_active_panel[WSAP_DOCK_LEFT] == WSAP_PANEL_SEARCH);
    test_write_string(session, "{\"docks\":{\"left_width\":725,\"right_width\":121,"
                               "\"left_open\":true,\"right_open\":true,\"top_open\":true,"
                               "\"panels\":[[0,1,2,3,4],[9,10],[5,6,7,8]],"
                               "\"active_panel\":[3,9,6]}}");
    assert(!wsap_ide_tick_dock_anims(&ide, 10));
    wsap_ide_close_dock(&ide, WSAP_DOCK_LEFT);
    assert(wsap_ide_tick_dock_anims(&ide, 11));
    (void)wsap_ide_restore_session(&ide);
    assert(!wsap_ide_tick_dock_anims(&ide, 20));
    wui_tk_surface_prepare(&surface);
    assert(!ide.top_dock_open && wui_tk_widget_is_hidden(ide.dock_top));
    assert(ide.dock_left->bounds.width == 1450 && ide.dock_right->bounds.width == 242);
    assert(!ide.dock_search_input && ide.dock_active_panel[WSAP_DOCK_LEFT] == WSAP_PANEL_OUTLINE);
    assert(!ide.session_dirty && wui_tk_widget_has_focus(&file->editor->widget));

    /* Only an explicit panel preference change overrides the session selection. */
    test_write_string(config, "{\"left_dock_width\":425.25,\"bottom_dock_open\":true}");
    assert(wsap_settings_load(&ide.settings));
    wsap_ide_sync_dock_settings(&ide, false);
    wui_tk_surface_prepare(&surface);
    assert(ide.session_dirty && ide.dock_active_panel[WSAP_DOCK_LEFT] == WSAP_PANEL_OUTLINE);
    assert(ide.dock_left->bounds.width == 851 && !wui_tk_widget_is_hidden(ide.dock_bottom));
#if defined(__APPLE__) || defined(__linux__)
    assert(ide.dock_term_count == 1 && ide.dock_term_view->widget.parent);
#endif
    assert(ide.focused_dock < 0 && wui_tk_widget_has_focus(&file->editor->widget));
    test_write_string(config, "{\"left_dock_width\":425,\"left_dock_panel\":\"project\"}");
    assert(wsap_settings_load(&ide.settings));
    wsap_ide_sync_dock_settings(&ide, true);
    wui_tk_surface_prepare(&surface);
    assert(ide.dock_left->bounds.width == 850 && ide.dock_active_panel[WSAP_DOCK_LEFT] == WSAP_PANEL_FILES);
    wsap_ide_focus_dock_panel(&ide, WSAP_PANEL_SEARCH);
    assert(wui_tk_widget_has_focus(wui_tk_input_widget(ide.dock_search_input)));
    wsap_ide_close_dock(&ide, WSAP_DOCK_RIGHT);
    assert(wsap_dispatch_action(&ide, WSAP_ACT_WORKSPACE_INCREASE_ACTIVE_DOCK_SIZE, "{\"px\":4294967297}"));
    assert(ide.settings.left_dock_width == WSAP_SIDE_DOCK_MAX_WIDTH);
    test_write_string(config, "{\"left_dock_open\":false,\"right_dock_open\":false}");
    assert(wsap_settings_load(&ide.settings));
    wsap_ide_sync_dock_settings(&ide, false);
    assert(ide.focused_dock < 0 && wui_tk_widget_has_focus(&file->editor->widget));
    assert(wui_tk_widget_is_hidden(ide.dock_left) && wui_tk_widget_is_hidden(ide.dock_right));
    float height = ide.settings.bottom_dock_height;
    assert(wsap_dispatch_action(&ide, WSAP_ACT_WORKSPACE_DECREASE_ACTIVE_DOCK_SIZE, "{\"px\":20}"));
    assert(ide.settings.bottom_dock_height == height - 20);
    wsap_ide_set_zoom(&ide, true);
    assert(wsap_dispatch_action(&ide, WSAP_ACT_WORKSPACE_RESET_ACTIVE_DOCK_SIZE, NULL));
    assert(ide.settings.bottom_dock_height == height - 20);
    assert(ide.settings.left_dock_width == WSAP_SIDE_DOCK_MAX_WIDTH);
    ide.settings.right_dock_open = true;
    wsap_ide_sync_dock_settings(&ide, false);
    assert(ide.zoomed && wui_tk_widget_is_hidden(ide.dock_right));
    assert(wsap_ide_save_session(&ide));
    wsap_ide_set_zoom(&ide, false);
    wsap_ide_reset_dock_layout(&ide);
    (void)wsap_ide_restore_session(&ide);
    assert(!ide.settings.left_dock_open && wui_tk_widget_is_hidden(ide.dock_left));
    assert(ide.settings.right_dock_open && !wui_tk_widget_is_hidden(ide.dock_right));
    assert(ide.dock_active_panel[WSAP_DOCK_LEFT] == WSAP_PANEL_SEARCH);
    assert(ide.settings.left_dock_width == WSAP_SIDE_DOCK_MAX_WIDTH);
    assert(wsap_dispatch_action(&ide, WSAP_ACT_WORKSPACE_CLOSE_ACTIVE_DOCK, NULL));
    assert(!ide.settings.right_dock_open && ide.settings.bottom_dock_open);
    assert(wsap_ide_save_session(&ide) && !ide.session_dirty);
    wui_tk_surface_prepare(&surface);
    wui_tk_ui_event drag = press_sash(&surface, ide.sash_bottom);
    move_sash(&surface, &drag, 0, -20, false);
    wui_tk_surface_cancel_capture(&surface);
    assert(ide.session_dirty && ide.settings.bottom_dock_height == height - 10);
    assert(wsap_ide_save_session(&ide));
    (void)wsap_ide_restore_session(&ide);
    assert(ide.settings.bottom_dock_height == height - 10);
    assert(wui_tk_surface_finish(&surface));
    wui_tk_css_sheet_destroy(&sheet);
    wsap_ide_destroy(&ide);
    free(config);
    free(session);
}

static wui_tk_rect2i check_visible_tab(wui_tk_widget *strip, size_t index)
{
    assert(strip);
    wui_tk_rect2i bar = wui_tk_widget_bounds(strip);
    wui_tk_rect2i tab = wui_tk_widget_bounds(wui_tk_widget_child_at(strip, index));
    assert(tab.width > 0 && tab.x >= bar.x && tab.x + tab.width <= bar.x + bar.width);
    return tab;
}

static void test_dock_tab_visibility(void)
{
    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    wsap_ide_build_ui(&ide);
    wsap_ide_reset_dock_layout(&ide);
    ide.settings.left_dock_width = WSAP_SIDE_DOCK_MIN_WIDTH;
    wsap_ide_sync_dock_sizes(&ide);
    wui_tk_css_sheet sheet = {0};
    wui_tk_surface surface;
    mount_workspace(&ide, &surface, &sheet, 1);
    wui_tk_surface_resize(&surface, (wui_tk_vec2i){1200, 850});
    wsap_ide_focus_dock_panel(&ide, WSAP_PANEL_ROOTS);
    wui_tk_surface_prepare(&surface);
    wsap_ide_sync_tab_bars(&ide);
    wui_tk_widget *strip = ide.dock_left_body->first_child;
    check_visible_tab(strip, 4);
    assert(wui_tk_widget_scroll_offset(strip).x > 0);
    wui_tk_widget_set_scroll_offset(strip, (wui_tk_vec2i){8, 0});
    wsap_panels_rebuild_left(&ide);
    wui_tk_surface_prepare(&surface);
    wsap_ide_sync_tab_bars(&ide);
    strip = ide.dock_left_body->first_child;
    assert(wui_tk_widget_scroll_offset(strip).x == 8);
    wui_tk_surface_set_scale(&surface, (wui_tk_css_scale_ctx){.dpi_scale = 1.25f});
    wui_tk_surface_prepare(&surface);
    wsap_ide_sync_tab_bars(&ide);
    check_visible_tab(strip, 4);
    wsap_ide_focus_dock_panel(&ide, WSAP_PANEL_FILES);
    wui_tk_surface_prepare(&surface);
    wsap_ide_sync_tab_bars(&ide);
    check_visible_tab(ide.dock_left_body->first_child, 0);

    /* Terminal titles suffice for strip layout and drop testing without a shell. */
    ide.dock_term_count = ide.dock_term_cap = 8;
    ide.dock_terms = calloc(ide.dock_term_count, sizeof(*ide.dock_terms));
    assert(ide.dock_terms);
    for (size_t i = 0; i < ide.dock_term_count; ++i)
        snprintf(ide.dock_terms[i].title, sizeof(ide.dock_terms[i].title), "Terminal %zu", i + 1);
    ide.settings.left_dock_width = 280;
    wsap_ide_sync_dock_sizes(&ide);
    wsap_ide_move_dock_panel(&ide, WSAP_PANEL_TERMINAL, WSAP_DOCK_LEFT, 0);
    wsap_ide_select_dock_terminal(&ide, 7);
    wui_tk_surface_prepare(&surface);
    wsap_ide_sync_tab_bars(&ide);
    strip = wsap_panels_terminal_strip(&ide);
    wui_tk_rect2i tab = check_visible_tab(strip, 7);
    assert(wui_tk_widget_scroll_offset(strip).x > 0);
    wsap_dnd_payload drag = {.kind = WSAP_DND_DOCK_TERM, .dock_term_idx = 0};
    wsap_dnd_target drop;
    wui_tk_vec2i point = {tab.x + tab.width / 3, tab.y + tab.height / 2};
    assert(ide.dnd->cb.hit_test(&ide, point, &drag, &drop));
    assert(drop.kind == WSAP_DND_TARGET_BOTTOM_TERM_BAR && drop.insert_idx == 7);
    assert(wui_tk_rect2i_eq(drop.preview_rect, wui_tk_widget_bounds(strip)));
    wui_tk_widget_set_scroll_offset(strip, (wui_tk_vec2i){0, 0});
    wui_tk_ui_event wheel = wui_tk_ui_event_pointer((wui_tk_pointer_event){
        .kind = WUI_TK_POINTER_SCROLL, .pos = point, .scroll_y = -35,
    }, 1);
    assert(wui_tk_surface_dispatch(&surface, &wheel));
    wsap_panels_rebuild_left(&ide);
    wui_tk_surface_prepare(&surface);
    wsap_ide_sync_tab_bars(&ide);
    assert(wui_tk_widget_scroll_offset(wsap_panels_terminal_strip(&ide)).x == 35);
    wsap_ide_focus_dock_panel(&ide, WSAP_PANEL_FILES);
    assert(!wsap_panels_terminal_strip(&ide));
    wsap_ide_focus_dock_panel(&ide, WSAP_PANEL_TERMINAL);
    wui_tk_surface_prepare(&surface);
    wsap_ide_sync_tab_bars(&ide);
    check_visible_tab(wsap_panels_terminal_strip(&ide), 7);
    assert(wui_tk_surface_finish(&surface));
    wui_tk_css_sheet_destroy(&sheet);
    wsap_ide_destroy(&ide);
}

static void test_dock_drop_geometry(void)
{
    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    ide.settings.left_dock_open = true;
    wsap_ide_set_zoom(&ide, true);
    wsap_ide_build_ui(&ide);
    assert(wui_tk_widget_is_hidden(ide.dock_left));
    wsap_ide_reset_dock_layout(&ide);
    ide.settings.left_dock_width = ide.settings.right_dock_width = 600;
    ide.settings.right_dock_open = true;
    wsap_ide_sync_dock_settings(&ide, false);
    wui_tk_css_sheet sheet = {0};
    wui_tk_surface surface;
    mount_workspace(&ide, &surface, &sheet, 1.25f);
    wui_tk_surface_resize(&surface, (wui_tk_vec2i){1100, 900});
    wsap_dnd_payload drag = {
        .kind = WSAP_DND_DOCK_PANEL, .src_dock = WSAP_DOCK_LEFT, .whole_group = true,
        .dock_panel_id = WSAP_PANEL_FILES, .dock_area = ide.body->bounds,
    };
    wsap_dnd_begin_candidate(ide.dnd, &drag, (wui_tk_vec2i){10, 70}, ide.dock_left->bounds);
    assert(wsap_dnd_pointer_move(ide.dnd, (wui_tk_vec2i){500, 400}, 5));
    wui_tk_surface_resize(&surface, (wui_tk_vec2i){1001, 895});
    assert(wui_tk_rect2i_eq(wsap_dnd_active_payload(ide.dnd)->dock_area, ide.body->bounds));
    wui_tk_rect2i tile = wsap_dnd_guide_rect(ide.body->bounds, WSAP_DOCK_TOP, false, 1.25f);
    wui_tk_vec2i point = {tile.x + tile.width / 2, tile.y + tile.height / 2};
    assert(wsap_dnd_pointer_move(ide.dnd, point, 10));
    const wsap_dnd_target *target = wsap_dnd_active_target(ide.dnd);
    assert(target && target->kind == WSAP_DND_TARGET_DOCK_HEADER && target->dst_dock == WSAP_DOCK_TOP);
    wui_tk_rect2i preview = target->preview_rect;
    assert(wsap_dnd_pointer_release(ide.dnd, point, 11));
    wui_tk_surface_prepare(&surface);
    assert(wui_tk_widget_is_hidden(ide.dock_left));
    assert(wui_tk_rect2i_eq(preview, ide.dock_top->bounds));
#if defined(__APPLE__) || defined(__linux__)
    /* A hidden Terminal panel still accepts tabs on its current edge. */
    wsap_ide_move_dock_panel(&ide, WSAP_PANEL_TERMINAL, WSAP_DOCK_RIGHT, 0);
    wsap_ide_close_dock(&ide, WSAP_DOCK_RIGHT);
    assert(wsap_ide_open_terminal_tab(&ide, "exec cat", "Test"));
    wui_tk_surface_prepare(&surface);
    drag = (wsap_dnd_payload){ .kind = WSAP_DND_TAB };
    wsap_dnd_target drop;
    point = (wui_tk_vec2i){ide.body->bounds.width - 15, 650};
    assert(ide.dnd->cb.hit_test(&ide, point, &drag, &drop));
    assert(drop.kind == WSAP_DND_TARGET_BOTTOM_TERM_DOCK);
    ide.dnd->cb.on_drop(&ide, &drag, &drop);
    wui_tk_surface_prepare(&surface);
    assert(ide.dock_term_count == 1 && ide.settings.right_dock_open);
    assert(wui_tk_rect2i_eq(drop.preview_rect, ide.dock_right->bounds));
#endif
    assert(wui_tk_surface_finish(&surface));
    wui_tk_css_sheet_destroy(&sheet);
    wsap_ide_destroy(&ide);
}

static void test_dock_session(void)
{
    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    wsap_ide_build_ui(&ide);
    wsap_ide_move_dock_panel(&ide, WSAP_PANEL_SEARCH, WSAP_DOCK_TOP, 0);
    ide.top_dock_height = 312;
    assert(wsap_ide_toggle_float(&ide, WSAP_PANEL_GIT, false));
    int group = wsap_ide_dock_of_panel(&ide, WSAP_PANEL_GIT);
    assert(group >= WSAP_DOCK_COUNT);
    wsap_ide_move_dock_panel(&ide, WSAP_PANEL_OUTLINE, group, 1);
    wsap_floating_dock *f = &ide.floating[group - WSAP_DOCK_COUNT];
    f->size = (wui_tk_vec2i){ 565, 430 };
    f->position = (wui_tk_vec2i){ -750, 82 };
    f->has_position = true;
    assert(wsap_ide_toggle_float(&ide, WSAP_PANEL_DIAGNOSTICS, true));
    check_tool_ownership(&ide);
    /* Use the normal session writer after creating the groups without OS windows. */
    ide.headless = false;
    assert(wsap_ide_save_session(&ide));
    ide.headless = true;
    wsap_ide_destroy(&ide);

    assert(wsap_ide_init(&ide, true));
    wsap_ide_build_ui(&ide);
    (void)wsap_ide_restore_session(&ide);
    check_tool_ownership(&ide);
    group = wsap_ide_dock_of_panel(&ide, WSAP_PANEL_GIT);
    assert(group >= WSAP_DOCK_COUNT && ide.dock_panel_count[group] == 2);
    assert(ide.dock_panels[group][0] == WSAP_PANEL_GIT);
    assert(ide.dock_active_panel[group] == WSAP_PANEL_OUTLINE);
    f = &ide.floating[group - WSAP_DOCK_COUNT];
    assert(f->root && f->body && f->home == WSAP_DOCK_LEFT && f->home_index == 1);
    assert(f->size.x == 565 && f->size.y == 430 && f->has_position);
    assert(f->position.x == -750 && f->position.y == 82);
    assert(ide.top_dock_open && ide.top_dock_height == 312);
    assert(wsap_ide_dock_of_panel(&ide, WSAP_PANEL_SEARCH) == WSAP_DOCK_TOP);
    int right = wsap_ide_dock_of_panel(&ide, WSAP_PANEL_DIAGNOSTICS);
    assert(right >= WSAP_DOCK_COUNT && right != group && ide.dock_panel_count[right] == 2);
    /* Reapplying the saved layout must not treat a mounted window as a failed open. */
    wui_tk_widget *mounted = f->root;
    wsap_ide_resize_dock(&ide, group, -30, false);
    assert(f->size.x == 535 && f->size.y == 400);
    (void)wsap_ide_restore_session(&ide);
    check_tool_ownership(&ide);
    assert(wsap_ide_dock_of_panel(&ide, WSAP_PANEL_GIT) == group);
    assert(wsap_ide_dock_of_panel(&ide, WSAP_PANEL_DIAGNOSTICS) == right);
    assert(f->root == mounted && f->size.x == 565 && f->size.y == 430);
    assert(wsap_ide_toggle_float(&ide, WSAP_PANEL_GIT, true));
    assert(ide.dock_panels[WSAP_DOCK_LEFT][1] == WSAP_PANEL_GIT);
    assert(ide.dock_panels[WSAP_DOCK_LEFT][2] == WSAP_PANEL_OUTLINE);
    wsap_ide_reset_dock_layout(&ide);
    check_tool_ownership(&ide);
    assert(!ide.top_dock_open && ide.dock_panel_count[WSAP_DOCK_TOP] == 0);
    assert(ide.dock_panel_count[WSAP_DOCK_LEFT] == 5 && ide.dock_panel_count[WSAP_DOCK_RIGHT] == 2);
    for (size_t i = 0; i < WSAP_PANEL_COUNT; ++i) assert(!ide.floating[i].root);
    wsap_ide_destroy(&ide);

    /* An unavailable window host must return the tools to accessible edges. */
    assert(wsap_ide_init(&ide, false));
    wsap_ide_build_ui(&ide);
    (void)wsap_ide_restore_session(&ide);
    check_tool_ownership(&ide);
    assert(wsap_ide_dock_of_panel(&ide, WSAP_PANEL_GIT) == WSAP_DOCK_LEFT);
    assert(wsap_ide_dock_of_panel(&ide, WSAP_PANEL_DIAGNOSTICS) == WSAP_DOCK_RIGHT);
    wsap_ide_destroy(&ide);

    char *path = wsap_settings_session_path();
    assert(path);
    test_write_string(path, "{\"docks\":{\"panels\":[[2,0,2,-1],[1,9],[5,6,999]],"
                            "\"active_panel\":[2,1,8]}}");
    free(path);
    assert(wsap_ide_init(&ide, true));
    (void)wsap_ide_restore_session(&ide);
    check_tool_ownership(&ide);
    assert(ide.dock_active_panel[WSAP_DOCK_LEFT] == WSAP_PANEL_GIT);
    assert(ide.dock_active_panel[WSAP_DOCK_RIGHT] == WSAP_PANEL_SEARCH);
    assert(ide.dock_panel_count[WSAP_DOCK_TOP] == 0 && !ide.top_dock_open);
    wsap_ide_destroy(&ide);
}

static void test_empty_workspace(const char *root)
{
    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    wsap_ide_build_ui(&ide);
    check_welcome(&ide, true);
    wsap_ide_open_folder(&ide, root);
    check_welcome(&ide, false);
    wsap_ide_split_pane(&ide, WSAP_SPLIT_HORIZONTAL, false);
    assert(ide.pane_root->pane == ide.active_pane && wsap_ide_active_editor(&ide));
    wsap_ide_close_tab(&ide, ide.active_pane, 0, false);
    check_welcome(&ide, false);
    assert(!ide.active_pane->tabbar && !ide.active_pane->search_input);
    assert(wsap_ide_open_new_file(&ide));
    wsap_ide_close_all_tabs(&ide, ide.active_pane);
    check_welcome(&ide, false);
    wsap_ide_close_folder(&ide, 0);
    check_welcome(&ide, true);

    /* Legacy sessions could contain both a Welcome tab (kind 0) and empty splits. */
    char *path = wsap_settings_session_path();
    assert(path);
    char session[PATH_MAX + 256];
    snprintf(session, sizeof(session),
             "{\"roots\":[\"%s\"],\"pane_tree\":{\"dir\":\"horizontal\","
             "\"first\":{\"tabs\":[{\"kind\":0}]},\"second\":{\"tabs\":[],\"active_pane\":true}}}",
             root);
    test_write_string(path, session);
    (void)wsap_ide_restore_session(&ide);
    assert(wsap_project_root_count(ide.project) == 1);
    check_welcome(&ide, false);
    wsap_ide_close_all_folders(&ide);
    check_welcome(&ide, true);

    assert(wsap_dispatch_action(&ide, WSAP_ACT_WELCOME_OPEN_RECENT_PROJECT, NULL));
    check_welcome(&ide, false);

    /* Dropping a legacy tab before the selected file must not change the selection. */
    char first[PATH_MAX], second[PATH_MAX], mixed[3 * PATH_MAX + 512];
    test_path_join(first, sizeof(first), root, "first.txt");
    test_path_join(second, sizeof(second), root, "second.txt");
    test_write_string(first, "a");
    test_write_string(second, "b");
    snprintf(mixed, sizeof(mixed),
             "{\"pane_tree\":{\"dir\":\"vertical\","
             "\"first\":{\"active_pane\":true,\"tabs\":[{\"kind\":1,\"path\":\"%s/gone\"}]},"
             "\"second\":{\"active_index\":1,\"tabs\":[{\"kind\":0},"
             "{\"kind\":1,\"path\":\"%s\"},{\"kind\":1,\"path\":\"%s\"}]}}}",
             root, first, second);
    test_write_string(path, mixed);
    free(path);
    assert(wsap_ide_restore_session(&ide));
    assert(ide.pane_root->pane == ide.active_pane && ide.active_pane->tab_count == 2);
    assert(!strcmp(wsap_ide_active_tab(&ide)->path, first));
    wsap_ide_destroy(&ide);
}

static uint32_t color_argb(wui_tk_color c)
{
    return ((uint32_t)c.a << 24) | ((uint32_t)c.r << 16) | ((uint32_t)c.g << 8) | (uint32_t)c.b;
}

static void render_floating_frame(wui_tk_surface *surface, wui_tk_font_session *fonts,
                                  int width, int height, uint32_t *pixels)
{
    wui_tk_font_begin_frame(fonts, 1.0f);
    wui_tk_surface_resize(surface, wui_tk_vec2i_make(width, height));
    wui_tk_scene scene = {0};
    assert(wui_tk_surface_build_scene(surface, &scene) == WUI_TK_OK);
    memset(pixels, 0, (size_t)width * (size_t)height * sizeof(*pixels));
    wui_tk_render_scene_cpu_clipped(&scene, fonts, NULL, pixels, width, height, width,
                                    wui_tk_rect2i_make(0, 0, width, height));
    wui_tk_scene_destroy(&scene);
}

/* Closing all tabs in a rounded floating window must keep the editor area
 * opaque with the theme editor background instead of exposing transparent pixels. */
static void test_empty_pane_opaque_background(const char *root)
{
    enum { W = 960, H = 600 };
    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    ide.settings.lsp_enabled = false;
    ide.settings.left_dock_width = 220;
    ide.settings.right_dock_width = 220;
    ide.settings.bottom_dock_height = 160;
    wsap_ide_build_ui(&ide);
    wui_tk_widget_set_hidden(ide.dock_left, false);
    wui_tk_widget_set_hidden(ide.dock_right, true);
    wui_tk_widget_set_hidden(ide.dock_bottom, true);
    wsap_ide_sync_chrome(&ide, YASL_STATE_CSD, W, true);
    assert(rounded(&ide));

    wui_tk_font_session *fonts = NULL;
    assert(wui_tk_font_new_session(&fonts) == WUI_TK_OK);
    wui_tk_surface surface;
    wui_tk_css_sheet sheet = {0};
    mount_workspace(&ide, &surface, &sheet, 1.0f);
    wui_tk_surface_set_fonts(&surface, fonts);

    uint32_t *pixels = malloc((size_t)W * (size_t)H * sizeof(*pixels));
    assert(pixels != NULL);
    uint32_t editor_bg = color_argb(ide.theme->bg);

    /* Case 1: Floating Welcome view (no folder, no tabs) paints editor_bg opaquely. */
    render_floating_frame(&surface, fonts, W, H, pixels);
    wui_tk_rect2i panes = wui_tk_widget_bounds(ide.panes_host);
    assert(panes.width > 100 && panes.height > 100);
    assert((pixels[0] >> 24) == 0u);
    assert(pixels[(panes.y + 8) * W + (panes.x + 8)] == editor_bg);

    /* Case 2: Open a folder and file, then close all tabs; editor area stays opaque. */
    wsap_ide_open_folder(&ide, root);
    assert(wsap_ide_open_new_file(&ide));
    wsap_ide_close_all_tabs(&ide, ide.active_pane);
    assert(!ide.active_pane->tab_count && !ide.panes_host->first_child);
    render_floating_frame(&surface, fonts, W, H, pixels);
    panes = wui_tk_widget_bounds(ide.panes_host);
    assert(panes.width > 100 && panes.height > 100);
    assert((pixels[0] >> 24) == 0u);
    assert(pixels[(panes.y + panes.height / 2) * W + (panes.x + panes.width / 2)] == editor_bg);
    assert(pixels[(panes.y + 8) * W + (panes.x + 8)] == editor_bg);
    assert(pixels[(panes.y + panes.height - 8) * W + (panes.x + panes.width - 8)] == editor_bg);

    /* Dock sash divider paints its border color rather than remaining blank. */
    wui_tk_rect2i sash = wui_tk_widget_bounds(ide.sash_left);
    assert(sash.width > 0 && sash.height > 0);
    assert(pixels[(sash.y + sash.height / 2) * W + (sash.x + sash.width - 1)] ==
           color_argb(ide.theme->border));

    free(pixels);
    wui_tk_surface_set_root(&surface, NULL);
    wui_tk_surface_destroy(&surface);
    wui_tk_css_sheet_destroy(&sheet);
    wui_tk_font_done_session(fonts);
    wsap_ide_destroy(&ide);
}

static void test_recording_button(float font_size, float cell_width)
{
    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    ide.settings.ui_font_size = font_size;
    wui_tk_session *session = ide.timing_session = wui_tk_session_create();
    assert(session);
    wsap_ide_build_ui(&ide);
    assert(wsap_ide_open_new_file(&ide));
    wui_tk_widget *button = wui_tk_button_widget(ide.status_recording);
    assert(button && wui_tk_widget_is_hidden(button));
    wui_tk_font_session *fonts = NULL;
    assert(wui_tk_font_new_session(&fonts) == WUI_TK_OK);
    wui_tk_surface surface;
    wui_tk_css_sheet sheet = {0};
    mount_workspace_font(&ide, &surface, &sheet, 1, font_size);
    wui_tk_surface_set_fonts(&surface, fonts);
    const int widths[] = { 1280, 900, 850, 760, 640, 520, 390, 320 };
    enum { IDLE, RECORDING, STOPPED };
    for (int state = IDLE; state <= STOPPED; ++state) {
        if (state == RECORDING)
            assert(wsap_dispatch_action(&ide, WSAP_ACT_DEV_START_PERFORMANCE_RECORDING, NULL));
        ide.status_has_lsp = true;
        wui_tk_label_set_text(ide.status_lsp_lbl, "Pyright");
        wui_tk_label_set_text(ide.status_lang_lbl, "Python (.venv)");
        assert(wui_tk_widget_is_hidden(button) == (state == IDLE));
        if (state != IDLE)
            assert(!strcmp(wui_tk_widget_tooltip(button), state == RECORDING ?
                           "Stop and save performance recording" : "Save performance recording"));
        for (int scale = 1; scale <= 2; ++scale) {
            wui_tk_surface_set_scale(&surface, (wui_tk_css_scale_ctx){
                .dpi_scale = (float)scale, .cell_w = cell_width * scale,
            });
            for (size_t i = 0; i < sizeof(widths) / sizeof(widths[0]); ++i) {
                int width = widths[i];
                wsap_ide_sync_chrome(&ide, YASL_STATE_CSD, width, true);
                bool eol_hidden = wui_tk_widget_is_hidden(ide.status_eol_btn);
                wsap_ide_update_editor_status(&ide);
                assert(wui_tk_widget_is_hidden(ide.status_eol_btn) == eol_hidden);
                wui_tk_surface_resize(&surface, (wui_tk_vec2i){ width * scale, 700 * scale });
                wui_tk_surface_prepare(&surface);
                wui_tk_rect2i left = wui_tk_widget_bounds(ide.status_left);
                wui_tk_rect2i term = wui_tk_widget_bounds(ide.status_term_btn);
                wui_tk_rect2i rec = wui_tk_widget_bounds(button);
                wui_tk_rect2i pos = wui_tk_widget_bounds(ide.status_pos_btn);
                assert(left.width > 0 && left.x + left.width <= term.x);
                /* Even at the minimum window width, diagnostics need a click target. */
                if (width == 320) assert(left.width >= term.width);
                assert(term.x + term.width <= pos.x && pos.width > 0);
                if (state != IDLE) {
                    assert(rec.x >= 0 && rec.width > 0 && rec.x + rec.width <= left.x);
                }
                assert(pos.x + pos.width <= width * scale);
                wui_tk_rect2i vim = wui_tk_widget_bounds(ide.status_vim_btn);
                assert(wui_tk_widget_is_hidden(ide.status_vim_btn) ||
                       vim.x + vim.width <= width * scale);
            }
        }
        if (state == IDLE) continue;
        click_button(&surface, button);
        assert(ide.prompt_kind == WSAP_PROMPT_SAVE_RECORDING);
        assert(!wui_tk_session_get_stats(session).recording);
        wsap_modals_close(&ide);
    }
    assert(wui_tk_surface_finish(&surface));
    wui_tk_css_sheet_destroy(&sheet);
    wui_tk_font_done_session(fonts);
    wsap_ide_destroy(&ide);
    wui_tk_session_destroy(session);
}

static void test_narrow_statusbar_layout(const char *root)
{
    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    ide.settings.lsp_enabled = false;
    wsap_ide_build_ui(&ide);
    char path[PATH_MAX];
    test_path_join(path, sizeof(path), root, "narrow.c");
    test_write_string(path, "int main(void) { return 0; }\n");
    wsap_ide_open_folder(&ide, root);
    assert(wsap_ide_open_file(&ide, path, 1, 1));
    snprintf(ide.last_status_msg, sizeof(ide.last_status_msg),
             "Long diagnostic status message for narrow width clipping");
    wsap_ide_update_statusbar(&ide);
    ide.status_has_lsp = true;

    wui_tk_font_session *fonts = NULL;
    assert(wui_tk_font_new_session(&fonts) == WUI_TK_OK);
    wui_tk_surface surface;
    wui_tk_css_sheet sheet = {0};
    mount_workspace(&ide, &surface, &sheet, 1.0f);
    wui_tk_surface_set_fonts(&surface, fonts);

    const int widths[] = { 1280, 390, 320, 1280 };
    for (size_t i = 0; i < sizeof(widths) / sizeof(widths[0]); ++i) {
        int w = widths[i];
        wsap_ide_sync_chrome(&ide, YASL_STATE_CSD, w, true);
        wui_tk_surface_resize(&surface, (wui_tk_vec2i){ w, 700 });
        wui_tk_surface_prepare(&surface);
        wui_tk_rect2i left = wui_tk_widget_bounds(ide.status_left);
        wui_tk_rect2i term = wui_tk_widget_bounds(ide.status_term_btn);
        wui_tk_rect2i pos = wui_tk_widget_bounds(ide.status_pos_btn);
        assert(left.x >= 0 && left.width > 0);
        assert(term.width > 0 && pos.width > 0);
        assert(left.x + left.width <= term.x);
        assert(term.x + term.width <= pos.x);
        assert(pos.x + pos.width <= w);
        if (w == 390 || w == 320) {
            assert(wui_tk_widget_is_hidden(ide.status_wrap_btn));
            assert(wui_tk_widget_is_hidden(ide.status_enc_btn));
            assert(wui_tk_widget_is_hidden(ide.status_eol_btn));
            assert(wui_tk_widget_is_hidden(ide.status_indent_btn));
            assert(wui_tk_widget_is_hidden(ide.status_lsp_btn));
            assert(wui_tk_widget_is_hidden(ide.status_lang_btn));
            assert(wui_tk_widget_is_hidden(ide.status_vim_btn));
        } else {
            assert(!wui_tk_widget_is_hidden(ide.status_wrap_btn));
            assert(!wui_tk_widget_is_hidden(ide.status_enc_btn));
            assert(!wui_tk_widget_is_hidden(ide.status_eol_btn));
            assert(!wui_tk_widget_is_hidden(ide.status_indent_btn));
            assert(!wui_tk_widget_is_hidden(ide.status_lsp_btn));
            assert(!wui_tk_widget_is_hidden(ide.status_lang_btn));
            assert(!wui_tk_widget_is_hidden(ide.status_vim_btn));
        }
    }

    assert(wui_tk_surface_finish(&surface));
    wui_tk_css_sheet_destroy(&sheet);
    wui_tk_font_done_session(fonts);
    wsap_ide_destroy(&ide);
}

static wui_tk_widget *find_label_with_text(wui_tk_widget *root, const char *needle)
{
    if (!root) return NULL;
    if (root->ops && root->ops->name && !strcmp(root->ops->name, "label")) {
        wui_tk_str t = wui_tk_widget_text(root);
        if (t.data && t.len == strlen(needle) && !memcmp(t.data, needle, t.len)) return root;
    }
    for (wui_tk_widget *c = root->first_child; c; c = c->next_sibling) {
        wui_tk_widget *hit = find_label_with_text(c, needle);
        if (hit) return hit;
    }
    return NULL;
}

static void test_dock_empty_state_after_animation(void)
{
    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    ide.settings.lsp_enabled = false;
    ide.settings.left_dock_open = false;
    ide.settings.right_dock_open = false;
    ide.settings.bottom_dock_open = false;
    ide.settings.right_dock_width = 300;
    wsap_ide_build_ui(&ide);
    assert(ide.dock_right_body && ide.dock_right_body->impl.style_class &&
           !strcmp(ide.dock_right_body->impl.style_class, "ide-pane-content"));

    wui_tk_font_session *fonts = NULL;
    assert(wui_tk_font_new_session(&fonts) == WUI_TK_OK);
    wui_tk_surface surface;
    wui_tk_css_sheet sheet = {0};
    mount_workspace(&ide, &surface, &sheet, 1.0f);
    wui_tk_surface_set_fonts(&surface, fonts);
    wui_tk_surface_resize(&surface, (wui_tk_vec2i){ 1280, 800 });
    wui_tk_surface_prepare(&surface);
    (void)wsap_ide_tick_dock_anims(&ide, 100u);
    wui_tk_surface_prepare(&surface);

    /* Open the right dock and force its initial animation frame at zero width. */
    assert(wsap_dispatch_action(&ide, WSAP_ACT_WORKSPACE_TOGGLE_RIGHT_DOCK, NULL));
    assert(ide.settings.right_dock_open);
    (void)wsap_ide_tick_dock_anims(&ide, 200u);
    ide.dock_anim_progress[WSAP_DOCK_RIGHT] = 0.0f;
    ide.dock_anim_active[WSAP_DOCK_RIGHT] = true;
    wui_tk_widget_invalidate_flags(ide.dock_right->parent, WUI_TK_WIDGET_INVALIDATE_LAYOUT);
    wui_tk_surface_prepare(&surface);

    /* Complete the slide-in animation without resizing the window. */
    (void)wsap_ide_tick_dock_anims(&ide, 1000u);
    wui_tk_surface_prepare(&surface);
    wui_tk_widget *lbl = find_label_with_text(ide.dock_right, "No diagnostics");
    assert(lbl != NULL);
    wui_tk_rect2i b = wui_tk_widget_bounds(lbl);
    assert(b.width >= 60 && b.height > 0 && b.height <= 40);

    assert(wui_tk_surface_finish(&surface));
    wui_tk_css_sheet_destroy(&sheet);
    wui_tk_font_done_session(fonts);
    wsap_ide_destroy(&ide);
}

int main(void)
{
    char root[PATH_MAX];
    test_temp_dir_create(root, sizeof(root), "chrome");
    test_env_isolate(root);
    test_modified_tab();
    test_compact_menu();
    test_title_actions(root);
    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    assert(!ide.settings.server_side_decorations);
    wsap_ide_build_ui(&ide);
    assert(wsap_ide_open_new_file(&ide));
    wsap_ide_sync_chrome(&ide, YASL_STATE_CSD, width_for_menu(&ide, 1280), true);
    assert(!wui_tk_widget_is_hidden(ide.window_controls));
    assert(rounded(&ide));
    assert(wui_tk_widget_is_hidden(ide.menu_toggle));
    assert(!wui_tk_widget_is_hidden(ide.menu_strip));
    assert(strcmp(wui_tk_label_text(ide.title_label), "Untitled") == 0);
    check_controls(&ide, "Maximize");

    wsap_ide_sync_chrome(&ide, YASL_STATE_CSD | YASL_STATE_MAXIMIZED, 1280, true);
    assert(!rounded(&ide));
    check_controls(&ide, "Restore");
    wsap_ide_sync_chrome(&ide, YASL_STATE_CSD | YASL_STATE_TILED, 360, true);
    assert(!rounded(&ide));
    assert(!wui_tk_widget_is_hidden(ide.menu_toggle));
    assert(wui_tk_widget_is_hidden(ide.menu_strip));
    assert(!wui_tk_label_text(ide.title_label)[0]);
    check_controls(&ide, "Maximize");
    wsap_ide_sync_chrome(&ide, YASL_STATE_CSD | YASL_STATE_FULLSCREEN, 1280, true);
    assert(wui_tk_widget_is_hidden(ide.window_controls));
    assert(ide.fullscreen && !rounded(&ide));
    wsap_ide_sync_chrome(&ide, YASL_STATE_CSD, 1280, false);
    assert(!ide.fullscreen && !rounded(&ide));
    assert(!wui_tk_widget_is_hidden(ide.window_controls));
    wsap_ide_sync_chrome(&ide, 0, 1280, true);
    assert(wui_tk_widget_is_hidden(ide.window_controls));
    assert(!rounded(&ide));
    check_tabbar_scroll(ide.active_pane->tabbar);
    check_workspace_scale(&ide);
    check_bottom_dock_resize(&ide);
    ide.settings.server_side_decorations = true;
    assert(wsap_settings_save(&ide.settings));
    wsap_ide_destroy(&ide);
    assert(wsap_ide_init(&ide, false));
    assert(ide.settings.server_side_decorations);
    assert(ide.settings.bottom_dock_height == 1120);
    char path[PATH_MAX];
    test_path_join(path, sizeof(path), root, "session.txt");
    test_write_string(path, "test");
    assert(wsap_ide_open_file(&ide, path, 1, 1));
    assert(wsap_ide_save_session(&ide));
    wsap_ide_destroy(&ide);
    assert(wsap_ide_init(&ide, true));
    ide.settings.bottom_dock_height = 220;
    assert(wsap_ide_restore_session(&ide));
    assert(ide.settings.bottom_dock_height == 1120);
    wsap_ide_destroy(&ide);
    test_split_resize(root);
    test_dock_resize();
    test_dock_session();
    test_empty_workspace(root);
    test_empty_pane_opaque_background(root);
    test_live_dock_settings();
    test_dock_tab_visibility();
    test_dock_drop_geometry();
    test_recording_button(14, 0);
    test_recording_button(20, 0);
    test_recording_button(36, 0);
    /* The Wayland host passes the UI font's measured cell width to CSS. */
    test_recording_button(20, 12);
    test_recording_button(24, 14);
    test_recording_button(36, 22);
    test_narrow_statusbar_layout(root);
    test_dock_empty_state_after_animation();
    test_temp_dir_remove(root);
    return 0;
}
