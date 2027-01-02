#define _GNU_SOURCE
#ifdef NDEBUG
#undef NDEBUG
#endif

#include <assert.h>
#include "../terminal/capture.h"
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <wui_tk/font.h>

#include "ui/terminal/view.h"

typedef struct input_fixture {
    struct wsap_term *term;
    wui_tk_font_session *fonts;
    wui_tk_surface surface;
    wsap_terminal_view view;
    int shell;
} input_fixture;

static void fixture_init_host(input_fixture *f, const wui_tk_surface_host *host)
{
    memset(f, 0, sizeof(*f));
    struct wsap_vtcore_options opt = { .size = { 80, 24 }, .scrollback = 100 };
    f->term = calloc(1, sizeof(*f->term));
    assert(f->term);
    f->term->core = wsap_vtcore_new(&opt);
    f->term->snapshot = wsap_vtcore_snapshot_new();
    f->shell = test_terminal_capture(&f->term->pty);
    f->term->cols = 80;
    f->term->rows = 24;
    assert(f->term->core && f->term->snapshot);
    assert(wui_tk_font_new_session(&f->fonts) == WUI_TK_OK);
    wui_tk_font_begin_frame(f->fonts, 1);
    wui_tk_surface_init(&f->surface, host, NULL);
    wui_tk_surface_set_fonts(&f->surface, f->fonts);
    wsap_terminal_view_init(&f->view, f->term, NULL, f->fonts, 14);
    assert(wui_tk_surface_set_root(&f->surface, &f->view.widget));
    wui_tk_surface_resize(&f->surface, wui_tk_vec2i_make(700, 400));
    wui_tk_surface_prepare(&f->surface);
    wui_tk_widget_focus(&f->view.widget);
}

static void fixture_init(input_fixture *f)
{
    fixture_init_host(f, NULL);
}

static void fixture_destroy(input_fixture *f)
{
    wsap_terminal_view_destroy(&f->view);
    wui_tk_surface_destroy(&f->surface);
    wsap_term_destroy(f->term);
    close(f->shell);
    wui_tk_font_done_session(f->fonts);
}

/* Sends a key press and then its text, if any. Like the YASL host, drops the
 * text when a widget handles the key without keeping the text. */
static void type_key(input_fixture *f, wui_tk_ui_key key, unsigned mods, uint32_t label,
                     const char *text)
{
    wui_tk_ui_event ev = wui_tk_ui_event_key((wui_tk_key_event){
        .key = key, .mods = mods, .text = label, .pressed = 1u,
        .action = WUI_TK_UI_KEY_PRESS, .text_deferred = text != NULL,
    }, 0u);
    bool handled = wui_tk_surface_dispatch(&f->surface, &ev);
    if (!text || (handled && !wui_tk_surface_key_text_kept(&f->surface))) return;
    ev = wui_tk_ui_event_text(text, strlen(text), 0u);
    wui_tk_surface_dispatch(&f->surface, &ev);
}

static void expect_shell(input_fixture *f, const char *want)
{
    char got[64];
    ssize_t n = test_terminal_read(f->shell, got, sizeof(got));
    size_t len = n > 0 ? (size_t)n : 0u;
    if (len != strlen(want) || memcmp(got, want, len)) {
        fprintf(stderr, "shell received %zu bytes:", len);
        for (size_t i = 0; i < len; ++i) fprintf(stderr, " %02x", (unsigned char)got[i]);
        fprintf(stderr, "\n");
        abort();
    }
}

static void feed(input_fixture *f, const char *bytes)
{
    assert(wsap_vtcore_feed(f->term->core, bytes, strlen(bytes), 0));
    f->term->snapshot_dirty = true;
}

/* Option+7 types { on a Turkish keyboard, and Option+Shift+7 can type \. */
static void check_composed_text(input_fixture *f)
{
    type_key(f, WUI_TK_UI_KEY_CHAR, 0, 'a', "a");
    type_key(f, WUI_TK_UI_KEY_CHAR, WUI_TK_UI_MOD_ALT, '7', "{");
    type_key(f, WUI_TK_UI_KEY_CHAR, WUI_TK_UI_MOD_ALT | WUI_TK_UI_MOD_SHIFT, '/', "\\");
    type_key(f, WUI_TK_UI_KEY_CHAR, WUI_TK_UI_MOD_ALT, '4', "\xe2\x82\xac");
    expect_shell(f, "a{\\\xe2\x82\xac");
}

static void test_composed_text_reaches_shell(void)
{
    input_fixture f;
    fixture_init(&f);
    check_composed_text(&f);
    /* These modes report Alt+7 as an escape sequence. */
    feed(&f, "\033[>1u");
    check_composed_text(&f);
    feed(&f, "\033[<u\033[>4;2m");
    check_composed_text(&f);
    fixture_destroy(&f);
}

static void test_alt_is_meta_without_text(void)
{
    input_fixture f;
    fixture_init(&f);
    type_key(&f, WUI_TK_UI_KEY_CHAR, WUI_TK_UI_MOD_ALT, 'b', NULL);
    expect_shell(&f, "\033b");
    type_key(&f, WUI_TK_UI_KEY_BACKSPACE, WUI_TK_UI_MOD_ALT, 0, NULL);
    expect_shell(&f, "\033\x7f");
    type_key(&f, WUI_TK_UI_KEY_ENTER, WUI_TK_UI_MOD_ALT, 0, NULL);
    expect_shell(&f, "\033\r");
    type_key(&f, WUI_TK_UI_KEY_UP, WUI_TK_UI_MOD_ALT, 0, NULL);
    expect_shell(&f, "\033[1;3A");
    fixture_destroy(&f);
}

static void test_search_receives_typed_text(void)
{
    input_fixture f;
    fixture_init(&f);
    wsap_terminal_view_set_search_open(&f.view, true);
    type_key(&f, WUI_TK_UI_KEY_CHAR, 0, 'i', "i");
    type_key(&f, WUI_TK_UI_KEY_CHAR, 0, 'f', "f");
    type_key(&f, WUI_TK_UI_KEY_CHAR, WUI_TK_UI_MOD_ALT, '7', "{");
    assert(f.view.search_query_len == 3u && !memcmp(f.view.search_query, "if{", 3u));
    expect_shell(&f, "");
    fixture_destroy(&f);
}

static void test_vi_mode_receives_typed_text(void)
{
    input_fixture f;
    fixture_init(&f);
    feed(&f, "one\r\ntwo\r\nthree");
    wsap_term_toggle_vi_mode(f.term);
    int row = f.term->vi_row, col = f.term->vi_col;
    type_key(&f, WUI_TK_UI_KEY_CHAR, 0, 'k', "k");
    type_key(&f, WUI_TK_UI_KEY_CHAR, 0, 'h', "h");
    assert(f.term->vi_row == row - 1 && f.term->vi_col == col - 1);
    type_key(&f, WUI_TK_UI_KEY_CHAR, 0, 'w', "w");
    type_key(&f, WUI_TK_UI_KEY_CHAR, 0, 'e', "e");
    type_key(&f, WUI_TK_UI_KEY_CHAR, 0, 'b', "b");
    type_key(&f, WUI_TK_UI_KEY_CHAR, 0, '0', "0");
    type_key(&f, WUI_TK_UI_KEY_CHAR, 0, '$', "$");
    type_key(&f, WUI_TK_UI_KEY_CHAR, 0, 'g', "g");
    type_key(&f, WUI_TK_UI_KEY_CHAR, 0, 'g', "g");
    type_key(&f, WUI_TK_UI_KEY_CHAR, WUI_TK_UI_MOD_SHIFT, 'G', "G");
    type_key(&f, WUI_TK_UI_KEY_CHAR, 0, 'v', "v");
    type_key(&f, WUI_TK_UI_KEY_LEFT, 0, 0, NULL);
    type_key(&f, WUI_TK_UI_KEY_RIGHT, 0, 0, NULL);
    type_key(&f, WUI_TK_UI_KEY_UP, 0, 0, NULL);
    type_key(&f, WUI_TK_UI_KEY_DOWN, 0, 0, NULL);
    type_key(&f, WUI_TK_UI_KEY_ESCAPE, 0, 0, NULL);
    type_key(&f, WUI_TK_UI_KEY_CHAR, WUI_TK_UI_MOD_SHIFT, 'V', "V");
    type_key(&f, WUI_TK_UI_KEY_CHAR, WUI_TK_UI_MOD_CTRL, 'u', NULL);
    type_key(&f, WUI_TK_UI_KEY_CHAR, WUI_TK_UI_MOD_CTRL, 'd', NULL);
    type_key(&f, WUI_TK_UI_KEY_CHAR, 0, 'y', "y");
    type_key(&f, WUI_TK_UI_KEY_CHAR, WUI_TK_UI_MOD_SHIFT, '/', "/");
    assert(f.view.search_open);
    type_key(&f, WUI_TK_UI_KEY_CHAR, 0, 'o', "o");
    assert(f.view.search_query_len == 1u && f.view.search_query[0] == 'o');
    type_key(&f, WUI_TK_UI_KEY_ENTER, 0, 0, NULL);
    assert(!f.view.search_open && f.view.search_retained);
    type_key(&f, WUI_TK_UI_KEY_CHAR, 0, 'n', "n");
    type_key(&f, WUI_TK_UI_KEY_CHAR, WUI_TK_UI_MOD_SHIFT, 'N', "N");
    type_key(&f, WUI_TK_UI_KEY_CHAR, 0, 'q', "q");
    assert(!f.term->vi_mode);
    expect_shell(&f, "");
    fixture_destroy(&f);
}

static void fake_copy_text(void *user_data, wui_tk_str text)
{
    char *dst = user_data;
    size_t n = text.len < 255u ? text.len : 255u;
    if (n > 0u) memcpy(dst, text.data, n);
    dst[n] = '\0';
}

typedef struct fake_clipboard {
    bool accepted;
    int calls;
    char text[16];
} fake_clipboard;

static bool try_copy_text(void *ud, const char *text)
{
    fake_clipboard *clip = ud;
    ++clip->calls;
    assert(!strcmp(text, "al"));
    if (!clip->accepted) return false;
    memcpy(clip->text, text, sizeof("al"));
    return true;
}

static void test_failed_query_cut(void)
{
    fake_clipboard clip = { .text = "unchanged" };
    wui_tk_surface_host host = { .try_copy_text = try_copy_text, .userdata = &clip };
    input_fixture f;
    fixture_init_host(&f, &host);
    feed(&f, "alpha\r\nbeta\r\nalpha");
    wsap_terminal_view_set_search_open(&f.view, true);
    wsap_terminal_view_send_text(&f.view, "al", 2);
    type_key(&f, WUI_TK_UI_KEY_ENTER, 0, 0, NULL);
    size_t current = f.view.search_current;
    f.view.search_selected = true;
    assert(f.view.search_match_count == 2u);
    assert(!wsap_terminal_view_cut_query(&f.view));
    assert(clip.calls == 1 && !strcmp(clip.text, "unchanged"));
    assert(f.view.search_query_len == 2u && !strcmp(f.view.search_query, "al"));
    assert(f.view.search_selected && f.view.search_open && f.view.search_match_count == 2u);
    assert(f.view.search_current == current);
    clip.accepted = true;
    assert(wsap_terminal_view_cut_query(&f.view));
    assert(clip.calls == 2 && !strcmp(clip.text, "al"));
    assert(f.view.search_query_len == 0u && !f.view.search_selected);
    expect_shell(&f, "");
    fixture_destroy(&f);
}

static void test_vi_rejected_copy(bool shortcut)
{
    fake_clipboard clip = {0};
    wui_tk_surface_host host = { .try_copy_text = try_copy_text, .userdata = &clip };
    input_fixture f;
    fixture_init_host(&f, &host);
    feed(&f, "alpha");
    wsap_term_toggle_vi_mode(f.term);
    type_key(&f, WUI_TK_UI_KEY_CHAR, 0, '0', "0");
    type_key(&f, WUI_TK_UI_KEY_CHAR, 0, 'v', "v");
    type_key(&f, WUI_TK_UI_KEY_CHAR, 0, 'l', "l");
    assert(f.term->vi_visual && f.term->has_selection);
    for (int attempt = 0; attempt < 2; ++attempt) {
        clip.accepted = attempt != 0;
        if (shortcut)
            type_key(&f, WUI_TK_UI_KEY_CHAR, WUI_TK_UI_MOD_CTRL | WUI_TK_UI_MOD_SHIFT, 'c', NULL);
        else
            type_key(&f, WUI_TK_UI_KEY_CHAR, 0, 'y', "y");
        assert(clip.calls == attempt + 1);
        if (clip.accepted) {
            assert(!strcmp(clip.text, "al"));
            assert(!f.term->vi_visual && !f.term->has_selection);
        } else {
            assert(!clip.text[0]);
            assert(f.term->vi_visual && f.term->has_selection);
        }
        assert(f.term->vi_mode);
        expect_shell(&f, "");
    }
    fixture_destroy(&f);
}

static void test_search_controls_and_guards(void)
{
    char copied[256] = { 0 };
    wui_tk_surface_host host = { .copy_text = fake_copy_text, .userdata = copied };
    input_fixture f;
    fixture_init_host(&f, &host);
    feed(&f, "alpha\r\nbeta\r\nalpha");
    wsap_terminal_view_set_search_open(&f.view, true);
    /* UTF-8 paste, backspace deletes whole code point, copy/cut/send_text work. */
    wsap_terminal_view_send_text(&f.view, "a\xc3\xa9", 3);
    assert(f.view.search_query_len == 3u);
    type_key(&f, WUI_TK_UI_KEY_BACKSPACE, 0, 0, NULL);
    assert(f.view.search_query_len == 1u && f.view.search_query[0] == 'a');
    type_key(&f, WUI_TK_UI_KEY_CHAR, 0, 'l', "l");
    assert(f.view.search_match_count == 2u);
    type_key(&f, WUI_TK_UI_KEY_ENTER, 0, 0, NULL);
    type_key(&f, WUI_TK_UI_KEY_ENTER, WUI_TK_UI_MOD_SHIFT, 0, NULL);
    f.view.search_selected = true;
    assert(wsap_terminal_view_copy(&f.view) && !strcmp(copied, "al"));
    assert(wsap_terminal_view_cut_query(&f.view) && f.view.search_query_len == 0u);
    wsap_terminal_view_paste(&f.view, "alpha", 5);
    type_key(&f, WUI_TK_UI_KEY_RIGHT, 0, 0, NULL);
    assert(!f.view.search_selected);
    type_key(&f, WUI_TK_UI_KEY_BACKSPACE, WUI_TK_UI_MOD_SUPER, 0, NULL);
    assert(f.view.search_query_len == 0u);
    /* Clock rollback during search open animation must not crash or wrap. */
    f.view.search_anim_active = true;
    f.view.search_anim_start_ms = 5000u;
    (void)f.view.widget.ops->tick(&f.view.widget, 4999u);
    assert(f.view.search_anim_active);
    (void)f.view.widget.ops->tick(&f.view.widget, 5200u);
    assert(!f.view.search_anim_active);
    /* Narrow width must not produce negative search bar dimensions. */
    wui_tk_surface_resize(&f.surface, wui_tk_vec2i_make(4, 40));
    wui_tk_scene scene = { 0 };
    assert(wui_tk_surface_build_scene(&f.surface, &scene) == WUI_TK_OK);
    wui_tk_scene_destroy(&scene);
    wsap_terminal_view_set_search_open(&f.view, false);
    assert(!f.view.search_open && f.view.search_closing);
    (void)f.view.widget.ops->tick(&f.view.widget, 6000u);
    (void)f.view.widget.ops->tick(&f.view.widget, 6200u);
    assert(!f.view.search_closing);
    expect_shell(&f, "");
    fixture_destroy(&f);

    /* Mouse button ID > 255 must not narrow to WUI_TK_POINTER_BUTTON_PRIMARY. */
    fixture_init(&f);
    feed(&f, "\033[?1000h\033[?1006h");
    wui_tk_ui_event bad_btn = wui_tk_ui_event_pointer((wui_tk_pointer_event){
        .kind = WUI_TK_POINTER_PRESS,
        .button = 256u | WUI_TK_POINTER_BUTTON_PRIMARY,
        .pos = { 40, 40 },
    }, 100u);
    (void)wui_tk_surface_dispatch(&f.surface, &bad_btn);
    expect_shell(&f, "");
    fixture_destroy(&f);

    /* Zeroed metrics (e.g., cached mono epoch matched before cell_h was set)
     * must not divide by zero in paint, layout, or pointer hit testing. */
    struct wsap_vtcore_options opt = { .size = { 20, 5 }, .scrollback = 10 };
    struct wsap_term *term = calloc(1, sizeof(*term));
    assert(term);
    term->core = wsap_vtcore_new(&opt);
    term->snapshot = wsap_vtcore_snapshot_new();
    term->pty.master_fd = -1;
    term->pty.pid = -1;
    term->cols = 20;
    term->rows = 5;
    wui_tk_surface surf;
    wui_tk_surface_init(&surf, NULL, NULL);
    wsap_terminal_view tv;
    wsap_terminal_view_init(&tv, term, NULL, NULL, 14);
    assert(wui_tk_surface_set_root(&surf, &tv.widget));
    wui_tk_surface_resize(&surf, wui_tk_vec2i_make(200, 100));
    wui_tk_surface_prepare(&surf);
    tv.cell_w = 0;
    tv.cell_h = 0;
    tv.mono.advance = 0.0f;
    wsap_terminal_view_sync_size(&tv);
    wui_tk_scene sc = { 0 };
    assert(wui_tk_surface_build_scene(&surf, &sc) == WUI_TK_OK);
    wui_tk_scene_destroy(&sc);
    wui_tk_ui_event ptr = wui_tk_ui_event_pointer((wui_tk_pointer_event){
        .kind = WUI_TK_POINTER_PRESS,
        .button = WUI_TK_POINTER_BUTTON_PRIMARY,
        .pos = { 50, 50 },
    }, 200u);
    assert(!wui_tk_surface_dispatch(&surf, &ptr));
    wsap_terminal_view_destroy(&tv);
    wui_tk_surface_destroy(&surf);
    wsap_term_destroy(term);
}

int main(void)
{
    test_composed_text_reaches_shell();
    test_alt_is_meta_without_text();
    test_search_receives_typed_text();
    test_vi_mode_receives_typed_text();
    test_failed_query_cut();
    test_vi_rejected_copy(false);
    test_vi_rejected_copy(true);
    test_search_controls_and_guards();
    puts("ui_terminal_input_test: PASS");
    return 0;
}
