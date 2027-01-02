#ifdef NDEBUG
#undef NDEBUG
#endif

#include <assert.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <wui_tk/font.h>
#include <wui_tk/scene.h>

#include "ui/editor/view.h"

/* Returns the only painted text run equal to text, or NULL. */
static const wui_tk_scene_op *find_run(const wui_tk_scene *scene, const char *text)
{
    const wui_tk_scene_op *found = NULL;
    for (uint32_t i = 0; i < scene->op_count; i++) {
        const wui_tk_scene_op *op = &scene->ops[i];
        if (op->kind != WUI_TK_OP_TEXT_RUN) continue;
        wui_tk_str run = wui_tk_scene_op_text(scene, op);
        if (run.len != strlen(text) || memcmp(run.data, text, run.len) != 0) continue;
        assert(!found);
        found = op;
    }
    return found;
}

static wui_tk_rect2i run_bounds(const wui_tk_scene *scene, const char *text)
{
    const wui_tk_scene_op *op = find_run(scene, text);
    assert(op);
    return op->bounds_px;
}

static void build(wui_tk_surface *surface, wui_tk_scene *scene)
{
    assert(wui_tk_surface_build_scene(surface, scene) == WUI_TK_OK);
}

static uint64_t time_ms = 1000u;

static void pointer(wui_tk_surface *surface, wui_tk_pointer_kind kind, int x, int y)
{
    wui_tk_ui_event ev = wui_tk_ui_event_pointer((wui_tk_pointer_event){
        .kind = kind, .button = WUI_TK_POINTER_BUTTON_PRIMARY, .pos = { x, y },
    }, time_ms += 1000u);
    wui_tk_surface_dispatch(surface, &ev);
}

/* Scrolls by dy pixels with the pointer over a card of the popup. */
static void scroll_card(wui_tk_surface *surface, const wsap_editor_view *view,
                        enum wsap_popup_card_id card, float dy)
{
    wui_tk_ui_event ev = wui_tk_ui_event_pointer((wui_tk_pointer_event){
        .kind = WUI_TK_POINTER_SCROLL, .scroll_y = -dy,
        .pos = { view->popup_cards[card].body.x + 5, view->popup_cards[card].body.y + 5 },
    }, time_ms += 1000u);
    assert(wui_tk_surface_dispatch(surface, &ev));
}

static void scroll(wui_tk_surface *surface, const wsap_editor_view *view, float dy)
{
    scroll_card(surface, view, WSAP_POPUP_CARD_BODY, dy);
}

static void check_copy(wui_tk_surface *surface, const wsap_editor_view *view,
                       wui_tk_vec2i from, wui_tk_vec2i to, const char *expected)
{
    pointer(surface, WUI_TK_POINTER_PRESS, from.x, from.y);
    pointer(surface, WUI_TK_POINTER_MOTION, (from.x + to.x) / 2, (from.y + to.y) / 2);
    pointer(surface, WUI_TK_POINTER_RELEASE, to.x, to.y);
    char *copied = wsap_editor_view_copy_selection(view);
    assert(copied && strcmp(copied, expected) == 0);
    free(copied);
}

static void check_markdown_hover(wsap_editor_view *view, wui_tk_surface *surface)
{
    static const char md[] =
        "```python\ndef load(\n    path: str\n) -> None\n```\n---\n"
        "## Returns\nthe deleted\\_items **list**\n\n"
        "- a list item whose text is long enough that the popup has to wrap it onto a "
        "second row, even at its maximum width";
    wsap_editor_view_set_hover_popup(view, NULL, md, 0u, 0u, 0u, 4u, true);
    wui_tk_scene scene = { 0 };
    build(surface, &scene);
    assert(view->popup_rect_valid);

    /* Markup must not be painted, and each style must start its own run. */
    wui_tk_rect2i keyword = run_bounds(&scene, "def");
    wui_tk_rect2i heading = run_bounds(&scene, "Returns");
    wui_tk_rect2i text = run_bounds(&scene, "the deleted_items ");
    wui_tk_rect2i bold = run_bounds(&scene, "list");
    assert(keyword.x == heading.x && heading.x == text.x);
    assert(heading.y + view->line_h == text.y && bold.y == text.y);
    assert(abs(bold.x - (text.x + text.width)) <= 1);

    /* The continuation row lines up with the item text, not with the bullet. */
    wui_tk_rect2i bullet = run_bounds(&scene, "\xE2\x80\xA2 ");
    wui_tk_rect2i item = { 0 }, rest = { 0 };
    for (uint32_t i = 0; i < scene.op_count; i++) {
        const wui_tk_scene_op *op = &scene.ops[i];
        if (op->kind != WUI_TK_OP_TEXT_RUN) continue;
        wui_tk_str run = wui_tk_scene_op_text(&scene, op);
        if (op->bounds_px.y == bullet.y && op->bounds_px.x > bullet.x &&
            run.len > 6u && !memcmp(run.data, "a list", 6u)) item = op->bounds_px;
        if (run.len > 13u && !memcmp(run.data + run.len - 13u, "maximum width", 13u)) {
            rest = op->bounds_px;
        }
    }
    assert(item.width > 0 && rest.width > 0);
    assert(rest.y > item.y && abs(rest.x - item.x) <= 1);
    assert(item.x + item.width <= view->popup_rect.x + view->popup_rect.width);

    /* Hit testing uses the painted rows, across styles and a wrapped indent. */
    int mid = view->line_h / 2;
    check_copy(surface, view, (wui_tk_vec2i){ text.x, text.y + mid },
               (wui_tk_vec2i){ bold.x + bold.width, bold.y + mid }, "the deleted_items list");
    check_copy(surface, view, (wui_tk_vec2i){ rest.x + rest.width, rest.y + mid },
               (wui_tk_vec2i){ rest.x, rest.y + mid },
               strstr(view->popup_text.text, "\n\xE2\x80\xA2") +
                   (strlen(strstr(view->popup_text.text, "\n\xE2\x80\xA2")) -
                    (size_t)((float)rest.width / view->mono_ascii_adv_px[0] + 0.5f)));
    wui_tk_scene_destroy(&scene);
}

static void check_literal_popups(wsap_editor_view *view, wui_tk_surface *surface)
{
    /* Commit messages and signature labels are not Markdown. */
    wsap_editor_view_set_popup(view, "Git Blame", "# fix *a_b_c*\n---", NULL, true);
    wui_tk_scene scene = { 0 };
    build(surface, &scene);
    assert(find_run(&scene, "# fix *a_b_c*") && find_run(&scene, "---"));

    wsap_editor_view_set_popup(view, "Signature Help", "__init__(self)", "Uses `x`.", true);
    build(surface, &scene);
    assert(find_run(&scene, "Uses ") && find_run(&scene, "x"));
    assert(strcmp(view->popup_text.text, "__init__(self)\nUses x.") == 0);

    wui_tk_rect2i text = run_bounds(&scene, "Uses ");
    pointer(surface, WUI_TK_POINTER_PRESS, text.x + 1, text.y + 1);
    assert(view->popup_sel.pressed && wui_tk_widget_is_captured(&view->widget));
    wsap_editor_view_set_popup(view, "Title only", NULL, NULL, true);
    assert(!view->popup_sel.pressed && !wui_tk_widget_is_captured(&view->widget));
    build(surface, &scene);
    assert(find_run(&scene, "Title only"));
    pointer(surface, WUI_TK_POINTER_PRESS, view->popup_rect.x + 12, view->popup_rect.y + 12);
    pointer(surface, WUI_TK_POINTER_RELEASE, view->popup_rect.x + 12, view->popup_rect.y + 12);

    /* Hidden popups draw nothing. */
    wsap_editor_view_set_popup(view, NULL, NULL, NULL, false);
    build(surface, &scene);
    assert(!view->popup_rect_valid);
    wui_tk_scene_destroy(&scene);
}

static void check_scrolling(wsap_editor_view *view, wui_tk_surface *surface, int width, int height)
{
    char md[1024] = "```\n";
    for (int i = 0; i < 40; i++) {
        snprintf(md + strlen(md), sizeof(md) - strlen(md), "row %02d\n", i);
    }
    const int lh = view->line_h;
    wui_tk_scene scene = { 0 };
    wsap_editor_view_set_hover_popup(view, NULL, md, 0u, 0u, 0u, 4u, true);
    build(surface, &scene);
    const wui_tk_rect2i body = view->popup_cards[WSAP_POPUP_CARD_BODY].body;
    assert(body.height == 16 * lh && view->popup_cards[WSAP_POPUP_CARD_BODY].scroll_max == 24 * lh);
    assert(run_bounds(&scene, "row 00").y == body.y);
    assert(find_run(&scene, "row 15") && !find_run(&scene, "row 16"));

    /* Rows scroll by pixel inside a popup that stays in place. */
    scroll(surface, view, (float)(2 * lh + 3));
    build(surface, &scene);
    assert(!find_run(&scene, "row 01") && find_run(&scene, "row 18"));
    assert(run_bounds(&scene, "row 02").y == body.y - 3);
    assert(view->popup_cards[WSAP_POPUP_CARD_BODY].body.y == body.y && view->popup_cards[WSAP_POPUP_CARD_BODY].body.height == body.height);

    /* A refresh with the same content keeps the position, and other content resets it. */
    wsap_editor_view_set_hover_popup(view, NULL, md, 0u, 0u, 0u, 4u, true);
    assert(view->popup_cards[WSAP_POPUP_CARD_BODY].scroll_px == 2 * lh + 3);
    wsap_editor_view_set_hover_popup(view, NULL, "short", 0u, 0u, 0u, 4u, true);
    build(surface, &scene);
    assert(view->popup_cards[WSAP_POPUP_CARD_BODY].scroll_px == 0 && view->popup_cards[WSAP_POPUP_CARD_BODY].scroll_max == 0);
    wsap_editor_view_set_hover_popup(view, NULL, md, 0u, 0u, 0u, 4u, true);
    build(surface, &scene);

    /* Scrolling past the end neither moves the editor nor dismisses the popup. */
    for (int i = 0; i < 2; i++) scroll(surface, view, 1e6f);
    build(surface, &scene);
    assert(view->popup_visible && view->scroll_y_lines == 0 && view->scroll_y_px == 0);
    wui_tk_rect2i last = run_bounds(&scene, "row 39");
    assert(last.y + lh == body.y + body.height && !find_run(&scene, "row 23"));
    check_copy(surface, view, (wui_tk_vec2i){ last.x, last.y + lh / 2 },
               (wui_tk_vec2i){ last.x + last.width, last.y + lh / 2 }, "row 39");

    /* A new showing of the same content starts at the top. */
    wsap_editor_view_dismiss_hover(view);
    wsap_editor_view_set_hover_popup(view, NULL, md, 0u, 0u, 0u, 4u, true);
    build(surface, &scene);
    assert(view->popup_cards[WSAP_POPUP_CARD_BODY].scroll_px == 0);

    /* Dragging below the popup scrolls until the selection reaches the last row. */
    pointer(surface, WUI_TK_POINTER_PRESS, body.x, body.y + lh / 2);
    pointer(surface, WUI_TK_POINTER_MOTION, body.x + body.width, body.y + body.height + 30);
    for (int i = 0; i < 40; i++) wui_tk_surface_tick(surface, time_ms += 100u);
    assert(view->popup_cards[WSAP_POPUP_CARD_BODY].scroll_px == view->popup_cards[WSAP_POPUP_CARD_BODY].scroll_max);
    pointer(surface, WUI_TK_POINTER_RELEASE, body.x + body.width, body.y + body.height + 30);
    char *copied = wsap_editor_view_copy_selection(view);
    assert(copied && strcmp(copied, view->popup_text.text) == 0);
    free(copied);

    /* Every row stays reachable when the window has no room for 16 rows. */
    wui_tk_surface_resize(surface, wui_tk_vec2i_make(width, 10 * lh));
    build(surface, &scene);
    int room = view->popup_cards[WSAP_POPUP_CARD_BODY].body.height;
    assert(room > lh && room < 10 * lh && view->popup_cards[WSAP_POPUP_CARD_BODY].scroll_max == 40 * lh - room);
    scroll(surface, view, 1e6f);
    build(surface, &scene);
    assert(run_bounds(&scene, "row 39").y + lh == view->popup_cards[WSAP_POPUP_CARD_BODY].body.y + room);
    wui_tk_surface_resize(surface, wui_tk_vec2i_make(width, height));
    wsap_editor_view_dismiss_hover(view);
    wui_tk_scene_destroy(&scene);
}

static char opened_url[256];

static void on_open_url(void *ud, wsap_editor_view *ev, const char *url)
{
    (void)ud;
    (void)ev;
    snprintf(opened_url, sizeof(opened_url), "%s", url);
}

static void click(wui_tk_surface *surface, wui_tk_rect2i rect)
{
    int x = rect.x + rect.width / 2, y = rect.y + rect.height / 2;
    opened_url[0] = '\0';
    pointer(surface, WUI_TK_POINTER_MOTION, x, y);
    pointer(surface, WUI_TK_POINTER_PRESS, x, y);
    pointer(surface, WUI_TK_POINTER_RELEASE, x, y);
}

static void check_links(wsap_editor_view *view, wui_tk_surface *surface)
{
    static const char url[] =
        "https://docs.example.com/x-api/authentication/guides/obtaining-access-tokens/"
        "with/a/path/that-is-longer-than-one-row-of-the-popup-at-its-maximum-width/index";
    char md[512];
    snprintf(md, sizeof(md), "See [the guide](http://example.com/a?b&amp;c)\n\n%s", url);
    wsap_editor_view_set_hover_popup(view, NULL, md, 0u, 0u, 0u, 4u, true);
    wui_tk_scene scene = { 0 };
    build(surface, &scene);

    wui_tk_rect2i link = run_bounds(&scene, "the guide");
    click(surface, link);
    assert(strcmp(opened_url, "http://example.com/a?b&c") == 0);
    assert(wui_tk_surface_cursor(surface) == WUI_TK_CURSOR_HAND);
    click(surface, run_bounds(&scene, "See "));
    assert(!opened_url[0] && wui_tk_surface_cursor(surface) == WUI_TK_CURSOR_TEXT_INPUT);

    /* A drag selects the link text and does not open it. */
    int mid = link.y + link.height / 2;
    check_copy(surface, view, (wui_tk_vec2i){ link.x, mid },
               (wui_tk_vec2i){ link.x + link.width, mid }, "the guide");
    assert(!opened_url[0]);

    /* Each row of a wrapped URL ends after punctuation and opens the whole URL. */
    size_t covered = 0u, rows = 0u;
    for (uint32_t i = 0; i < scene.op_count; i++) {
        const wui_tk_scene_op *op = &scene.ops[i];
        if (op->kind != WUI_TK_OP_TEXT_RUN || op->bounds_px.y <= link.y) continue;
        wui_tk_str run = wui_tk_scene_op_text(&scene, op);
        assert(run.len <= strlen(url + covered) && !memcmp(run.data, url + covered, run.len));
        covered += run.len;
        rows++;
        assert(!url[covered] || strchr("/-", url[covered - 1u]));
        click(surface, op->bounds_px);
        assert(strcmp(opened_url, url) == 0);
    }
    assert(rows > 1u && !url[covered]);
    wsap_editor_view_dismiss_hover(view);
    wui_tk_scene_destroy(&scene);
}

static void check_diagnostics(wsap_editor_view *view, wui_tk_surface *surface, int height)
{
    editor_diagnostics_clear(view->diagnostics);
    assert(editor_diagnostics_add(view->diagnostics, &(struct editor_diagnostic){
        .range = { 0u, 4u }, .severity = EDITOR_SEVERITY_WARNING, .source = "Ruff",
        .message = "Use f-string instead of `format` call\n\nhelp: Convert to f-string",
        .code = "UP032", .code_url = "https://docs.example.com/str-format",
    }));
    wsap_editor_view_set_hover_popup(view, NULL, "body", 0u, 0u, 0u, 4u, true);
    wui_tk_scene scene = { 0 };
    build(surface, &scene);
    const struct wsap_popup_card *diag = &view->popup_cards[WSAP_POPUP_CARD_DIAG];
    const struct wsap_popup_card *body = &view->popup_cards[WSAP_POPUP_CARD_BODY];
    assert(strcmp(view->popup_text.text,
                  "Use f-string instead of `format` call\n"
                  "help: Convert to f-string (Ruff UP032)\nbody") == 0);

    /* The diagnostics are in a card of their own, between the code and the body. */
    wui_tk_rect2i word = view->popup_anchor_rect;
    assert(diag->rect.y >= word.y + word.height);
    assert(body->rect.y > diag->rect.y + diag->rect.height);
    assert(run_bounds(&scene, "body").y == body->body.y);
    click(surface, run_bounds(&scene, "UP032"));
    assert(strcmp(opened_url, "https://docs.example.com/str-format") == 0);

    /* A selection stays in its card. */
    wui_tk_rect2i first = run_bounds(&scene, "Use f-string instead of `format` call");
    check_copy(surface, view, (wui_tk_vec2i){ first.x, first.y + 2 },
               (wui_tk_vec2i){ first.x + first.width + 50, body->rect.y + body->rect.height },
               "Use f-string instead of `format` call\nhelp: Convert to f-string (Ruff UP032)");

    /* Long cards share a window without room for both, and scroll separately. */
    char md[1024] = "```\n", message[1024] = "";
    for (int i = 0; i < 40; i++) {
        snprintf(md + strlen(md), sizeof(md) - strlen(md), "row %02d\n", i);
        snprintf(message + strlen(message), sizeof(message) - strlen(message), "why %02d\n", i);
    }
    editor_diagnostics_clear(view->diagnostics);
    assert(editor_diagnostics_add(view->diagnostics, &(struct editor_diagnostic){
        .range = { 0u, 4u }, .severity = EDITOR_SEVERITY_ERROR, .message = message,
    }));
    wsap_editor_view_set_hover_popup(view, NULL, md, 0u, 0u, 0u, 4u, true);
    build(surface, &scene);
    assert(diag->scroll_max > 0 && body->scroll_max > 0);
    assert(diag->rect.y >= 0 && body->rect.y + body->rect.height <= height);
    assert(body->body.height >= view->line_h);
    scroll_card(surface, view, WSAP_POPUP_CARD_DIAG, 0.75f);
    scroll_card(surface, view, WSAP_POPUP_CARD_BODY, 0.75f);
    assert(diag->scroll_px == 0 && body->scroll_px == 0);
    scroll_card(surface, view, WSAP_POPUP_CARD_DIAG, 1e6f);
    build(surface, &scene);
    assert(diag->scroll_px == diag->scroll_max && body->scroll_px == 0);
    assert(find_run(&scene, "why 39") && find_run(&scene, "row 00"));

    /* On the last line, the popup opens above and the cards swap places. */
    editor_diagnostics_clear(view->diagnostics);
    char lines[64];
    memset(lines, '\n', sizeof(lines));
    uint64_t end = editor_text_length(editor_document_text(view->doc));
    int count = height / view->line_h - 2;
    assert(count > 2 && count < (int)sizeof(lines));
    assert(editor_document_replace(view->doc, end, 0u, lines, (size_t)count));
    uint64_t off = end + (uint64_t)count;
    assert(editor_document_replace(view->doc, off, 0u, "last", 4u));
    assert(editor_diagnostics_add(view->diagnostics, &(struct editor_diagnostic){
        .range = { off, 4u }, .severity = EDITOR_SEVERITY_ERROR, .message = "wrong",
    }));
    wsap_editor_view_set_hover_popup(view, NULL, "body", (uint32_t)count + 1u, 0u, off, off + 4u, true);
    build(surface, &scene);
    assert(view->popup_rect_valid && diag->rect.y > body->rect.y + body->rect.height);
    assert(diag->rect.y + diag->rect.height <= view->popup_anchor_rect.y);

    /* Diagnostics alone take one card, which opens without a server response. */
    wui_tk_rect2i word_rect = view->popup_anchor_rect;
    wsap_editor_view_dismiss_hover(view);
    build(surface, &scene);
    pointer(surface, WUI_TK_POINTER_MOTION, word_rect.x + 2, word_rect.y + word_rect.height / 2);
    for (int i = 0; i < 2; i++) wui_tk_surface_tick(surface, time_ms += 1000u);
    build(surface, &scene);
    assert(view->popup_visible && strcmp(view->popup_text.text, "wrong") == 0);
    assert(diag->rect.height > 0 && body->rect.height == 0);
    assert(diag->rect.height == view->popup_rect.height);
    editor_diagnostics_clear(view->diagnostics);
    wsap_editor_view_dismiss_hover(view);
    wui_tk_scene_destroy(&scene);
}

static void accept_item(void *ud, enum wsap_popup_mode mode,
                        const struct wsap_popup_item *item, bool replace_word)
{
    assert(mode == WSAP_POPUP_CODE_ACTIONS && !replace_word);
    *(int *)ud = item->user_index;
}

static void check_popup_resize(wsap_editor_view *view, wui_tk_surface *surface, float scale)
{
    wui_tk_scene scene = { 0 };
    struct wsap_popup_item items[15] = { 0 };
    char names[15][16];
    for (int i = 0; i < 15; i++) {
        snprintf(names[i], sizeof(names[i]), "entry%d", i);
        items[i].label = names[i];
        items[i].user_index = i;
    }
    int accepted = -1;
    wsap_editor_view_show_items(view, WSAP_POPUP_CODE_ACTIONS, items, 15u, accept_item, &accepted);
    memset(names, 0, sizeof(names));
    wsap_editor_view_popup_move(view, INT_MAX);
    build(surface, &scene);
    assert(find_run(&scene, "entry14"));
    wui_tk_vec2i small = { wui_tk_px(scale, 220), wui_tk_px(scale, 130) };
    wui_tk_surface_resize(surface, small);
    build(surface, &scene);
    wui_tk_rect2i rect = view->popup_rect;
    assert(view->popup_rect_valid && rect.x >= 0 && rect.y >= 0);
    assert(rect.x + rect.width <= small.x && rect.y + rect.height <= small.y);
    assert(find_run(&scene, "entry14"));
    wsap_editor_view_popup_move(view, INT_MIN);
    build(surface, &scene);
    assert(find_run(&scene, "entry0") && !find_run(&scene, "entry14"));
    wui_tk_ui_event ev = wui_tk_ui_event_pointer((wui_tk_pointer_event){
        .kind = WUI_TK_POINTER_SCROLL, .scroll_y = -1e6f,
        .pos = { view->popup_rect.x + 10, view->popup_rect.y + 10 },
    }, time_ms += 1000u);
    assert(wui_tk_surface_dispatch(surface, &ev));
    build(surface, &scene);
    click(surface, run_bounds(&scene, "entry14"));
    assert(accepted == 14 && !wsap_editor_view_popup_is_interactive(view));

    wsap_editor_view_show_debug_hover(view, "expr", "summary\none\ntwo\nthree\nfour\nfive", true);
    wsap_editor_view_debug_hover_expand(view, true);
    wsap_editor_view_debug_hover_move(view, INT_MAX);
    build(surface, &scene);
    assert(view->popup_rect_valid && view->debug_hover_selected == 5);
    click(surface, run_bounds(&scene, "five"));
    assert(view->debug_hover_selected == 5);
    wsap_editor_view_set_hover_popup(view, NULL, "documentation", 0u, 0u, 0u, 4u, true);
    build(surface, &scene);
    assert(!view->debug_hover_active && find_run(&scene, "documentation"));
    wsap_editor_view_dismiss_hover(view);
    wui_tk_surface_resize(surface, wui_tk_vec2i_make(wui_tk_px(scale, 1000), wui_tk_px(scale, 600)));
    wui_tk_scene_destroy(&scene);
}

struct clipboard {
    bool busy;
    char text[16];
};

static bool clipboard_take(void *ud, const char *text)
{
    struct clipboard *clipboard = ud;
    snprintf(clipboard->text, sizeof(clipboard->text), "%s", text);
    return !clipboard->busy;
}

static void check_popup_cut_capture_and_folds(wsap_editor_view *view, wui_tk_surface *surface)
{
    wui_tk_scene scene = { 0 };

    /* Cutting while popup text is selected must NOT delete the document selection. */
    wsap_cursors_set(&view->cursors, 0u, 4u);
    wsap_editor_view_set_popup(view, "Info", "popup text", NULL, true);
    build(surface, &scene);
    assert(view->popup_visible);
    view->popup_has_sel = true;
    wui_tk_text_select_all(&view->popup_sel, view->popup_text.len);
    char *copied = wsap_editor_view_copy_selection(view);
    assert(copied && strcmp(copied, "popup text") == 0);
    free(copied);
    struct clipboard clipboard = { .busy = true };
    assert(!wsap_editor_view_cut_selection(view, clipboard_take, &clipboard) && !clipboard.text[0]);
    char *doc_text = editor_text_dup(editor_document_text(view->doc), NULL);
    assert(doc_text && strncmp(doc_text, "word", 4u) == 0);

    /* A clipboard that refuses the text must not cost the user the selection. */
    view->popup_has_sel = false;
    assert(!wsap_editor_view_cut_selection(view, clipboard_take, &clipboard));
    assert(strcmp(clipboard.text, "word") == 0);
    char *kept = editor_text_dup(editor_document_text(view->doc), NULL);
    assert(kept && strcmp(kept, doc_text) == 0);
    free(kept);
    clipboard.busy = false;
    assert(wsap_editor_view_cut_selection(view, clipboard_take, &clipboard));
    kept = editor_text_dup(editor_document_text(view->doc), NULL);
    assert(kept && strcmp(kept, doc_text + 4) == 0);
    free(kept);
    assert(editor_document_undo(view->doc, NULL));
    kept = editor_text_dup(editor_document_text(view->doc), NULL);
    assert(kept && strcmp(kept, doc_text) == 0);
    free(kept);
    free(doc_text);

    /* Capture-lost clears all active drag flags cleanly. */
    view->dragging = true;
    view->vbar.dragging = true;
    view->hbar.dragging = true;
    view->minimap_dragging = true;
    wui_tk_ui_event lost = { .kind = WUI_TK_EVENT_CAPTURE_LOST };
    assert(wui_tk_widget_event(&view->widget, &lost));
    assert(!view->dragging && !view->vbar.dragging && !view->hbar.dragging && !view->minimap_dragging);

    /* Fold candidates sort ascending by start_line and deduplicate keeping longest end_line. */
    struct wsap_fold_candidate cands[] = {
        { 10u, 15u },
        { 2u, 5u },
        { 2u, 9u },
        { 5u, 5u }, /* degenerate: dropped */
        { 10u, 12u },
    };
    wsap_editor_view_set_fold_candidates(view, cands, sizeof(cands) / sizeof(cands[0]));
    assert(view->fold_candidate_count == 2u);
    assert(view->fold_candidates[0].start_line == 2u && view->fold_candidates[0].end_line == 9u);
    assert(view->fold_candidates[1].start_line == 10u && view->fold_candidates[1].end_line == 15u);

    /* Stress >64 diagnostics to verify sorted diagnostic cache + batch caching under ASan+UBSan. */
    for (uint32_t i = 0u; i < 80u; i++) {
        assert(editor_diagnostics_add(view->diagnostics, &(struct editor_diagnostic){
            .range = { (uint64_t)(i % 4u), 1u },
            .severity = (i & 1u) ? EDITOR_SEVERITY_ERROR : EDITOR_SEVERITY_WARNING,
            .message = "diag",
        }));
    }
    build(surface, &scene);
    build(surface, &scene);
    editor_diagnostics_clear(view->diagnostics);
    wsap_editor_view_set_fold_candidates(view, NULL, 0u);
    wsap_editor_view_dismiss_hover(view);
    wui_tk_scene_destroy(&scene);
}

static const char PREVIEW_BEFORE[] =
    "import os\n\n\ndef run(items):\n\tfor item in items:\n\t\ttry:\n\t\t\titem.stop()\n"
    "\t\texcept OSError:\n\t\t\tpass\n\treturn items\n";
static const char PREVIEW_AFTER[] =
    "import contextlib\nimport os\n\n\ndef run(items):\n\tfor item in items:\n"
    "\t\twith contextlib.suppress(OSError):\n\t\t\titem.stop()\n\treturn items\n";

static int preview_loads;

static void load_preview(void *ud, const struct wsap_popup_item *item, struct wsap_change_preview *out)
{
    assert(ud == &preview_loads);
    preview_loads++;
    if (item->user_index == 1) return;
    if (item->user_index == 2) {
        for (int i = 0; i < 90; i++) assert(wsap_change_preview_add_row(out, WSAP_ROW_NOTE, "row"));
        return;
    }
    size_t before = strlen(PREVIEW_BEFORE), after = strlen(PREVIEW_AFTER);
    assert(wsap_change_preview_add_file(out, NULL, strdup(PREVIEW_BEFORE), before,
                                        strdup(PREVIEW_AFTER), after, WSAP_LANG_PYTHON, 4u));
}

/* Collects the painted text inside rect, in paint order. */
static void text_in(const wui_tk_scene *scene, wui_tk_rect2i rect, char *out, size_t cap)
{
    size_t n = 0u;
    for (uint32_t i = 0; i < scene->op_count; i++) {
        const wui_tk_scene_op *op = &scene->ops[i];
        if (op->kind != WUI_TK_OP_TEXT_RUN ||
            !wui_tk_rect2i_contains(rect, (wui_tk_vec2i){ op->bounds_px.x, op->bounds_px.y + 1 })) continue;
        wui_tk_str run = wui_tk_scene_op_text(scene, op);
        assert(n + run.len < cap);
        memcpy(out + n, run.data, run.len);
        n += run.len;
    }
    out[n] = '\0';
}

static bool overlap(wui_tk_rect2i a, wui_tk_rect2i b)
{
    return a.x < b.x + b.width && b.x < a.x + a.width && a.y < b.y + b.height && b.y < a.y + a.height;
}

/* The list shows a long action title in full if the pane has room. The preview
 * shows the changes, and the title when the list had to shorten it. */
static void check_item_preview(wsap_editor_view *view, wui_tk_surface *surface, float scale)
{
    static const char title[] =
        "Ruff (SIM105): Replace `try`-`except`-`pass` with `contextlib.suppress(OSError)`";
    struct wsap_popup_item items[3] = { { .user_index = 0 }, { .label = "Disable for this line", .user_index = 1 },
                                        { .label = "Fix all problems", .user_index = 2 } };
    items[0].label = title;
    char *text = malloc(65536);
    assert(text);
    wsap_cursors_set(&view->cursors, 0u, editor_text_length(editor_document_text(view->doc)));
    wsap_editor_view_insert_text(view, PREVIEW_BEFORE, strlen(PREVIEW_BEFORE));
    size_t caret = (size_t)(strstr(PREVIEW_BEFORE, "except") - PREVIEW_BEFORE);
    static const struct { int width, height; } sizes[] = {
        { 1600, 700 }, { 1000, 700 }, { 560, 700 }, { 560, 300 }, { 420, 900 },
    };
    for (size_t i = 0u; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
        for (int bottom = 0; bottom < 2; bottom++) {
            /* The popup opens upward when the caret is near the bottom. */
            wsap_cursors_set(&view->cursors, caret, caret);
            int width = wui_tk_px(scale, sizes[i].width);
            wui_tk_surface_resize(surface, wui_tk_vec2i_make(width,
                wui_tk_px(scale, bottom ? 190 : sizes[i].height)));
            wui_tk_scene scene = { 0 };
            build(surface, &scene);
            preview_loads = 0;
            wsap_editor_view_show_items(view, WSAP_POPUP_CODE_ACTIONS, items, 3u, NULL, NULL);
            wsap_editor_view_set_item_preview(view, load_preview, &preview_loads);
            build(surface, &scene);
            build(surface, &scene);
            assert(preview_loads == 1);
            wui_tk_rect2i list = view->popup_rect, preview = view->item_preview.rect;
            wui_tk_rect2i anchor = view->popup_anchor_rect;
            text_in(&scene, list, text, 65536);
            bool complete = strstr(text, title) != NULL;
            assert(complete == (sizes[i].width >= 1000) && (complete || strstr(text, "\u2026")));
            if (!preview.width) {
                assert(bottom);
                wui_tk_scene_destroy(&scene);
                continue;
            }
            assert(preview.x >= 0 && preview.y >= 0 && preview.x + preview.width <= width);
            assert(preview.y + preview.height <= view->widget.bounds.height);
            assert(!overlap(preview, list) && !overlap(preview, anchor));
            if (sizes[i].width == 1600 && !bottom) {
                assert(preview.x >= list.x + list.width && preview.y == list.y);
            }
            text_in(&scene, preview, text, 65536);
            assert((strstr(text, "Ruff (SIM105)") != NULL) == !complete);
            if (!bottom && sizes[i].height >= 700) {
                assert(strstr(text, "+import contextlib") && strstr(text, "-        try:") && strstr(text, "+        with"));
                assert(view->item_preview.scroll_max == 0 || !complete);
            }

            /* A press on the preview neither accepts an item nor closes the list. */
            pointer(surface, WUI_TK_POINTER_PRESS, preview.x + 5, preview.y + 5);
            pointer(surface, WUI_TK_POINTER_RELEASE, preview.x + 5, preview.y + 5);
            assert(wsap_editor_view_popup_is_interactive(view) && view->popup_selected == 0u);

            /* An item without changes shows no preview. */
            wsap_editor_view_popup_move(view, 1);
            build(surface, &scene);
            assert(preview_loads == 2 && !view->item_preview.rect.width);

            wsap_editor_view_popup_move(view, 1);
            build(surface, &scene);
            preview = view->item_preview.rect;
            int editor_line = view->scroll_y_lines, max = view->item_preview.scroll_max;
            assert(preview_loads == 3 && preview.width && max > 0 && !view->item_preview.scroll_px);
            for (int step = 0; step < 2; step++) {
                wui_tk_ui_event ev = wui_tk_ui_event_pointer((wui_tk_pointer_event){
                    .kind = WUI_TK_POINTER_SCROLL, .scroll_y = step ? -1e6f : -10.0f,
                    .pos = { preview.x + 5, preview.y + 5 },
                }, time_ms += 1000u);
                assert(wui_tk_surface_dispatch(surface, &ev));
                assert(view->item_preview.scroll_px == (step ? max : 10));
            }
            assert(view->scroll_y_lines == editor_line && wsap_editor_view_popup_is_interactive(view));
            wsap_editor_view_popup_dismiss(view);
            assert(!view->item_preview.changes.count && !view->item_preview.rect.width);
            wui_tk_scene_destroy(&scene);
        }
    }
    free(text);

    /* The list moves left of a caret near the right edge to keep the preview on
     * its right. It stays there for an item without changes. */
    items[0].label = "Fix";
    wui_tk_surface_resize(surface, wui_tk_vec2i_make(wui_tk_px(scale, 1000), wui_tk_px(scale, 700)));
    char spaces[91];
    memset(spaces, ' ', 90u);
    spaces[90] = '\0';
    wsap_cursors_set(&view->cursors, 0u, 0u);
    wsap_editor_view_insert_text(view, spaces, 90u);
    wui_tk_scene scene = { 0 };
    wsap_editor_view_show_items(view, WSAP_POPUP_CODE_ACTIONS, items, 3u, NULL, NULL);
    wsap_editor_view_set_item_preview(view, load_preview, &preview_loads);
    build(surface, &scene);
    wui_tk_rect2i list = view->popup_rect, preview = view->item_preview.rect;
    assert(list.x + list.width < view->popup_anchor_rect.x);
    assert(preview.x >= list.x + list.width && preview.y == list.y);
    assert(preview.x + preview.width <= view->widget.bounds.width);
    wsap_editor_view_popup_move(view, 1);
    build(surface, &scene);
    assert(!view->item_preview.rect.width && wui_tk_rect2i_eq(view->popup_rect, list));
    wsap_editor_view_popup_dismiss(view);
    wui_tk_scene_destroy(&scene);
}

static void check_change_preview(void)
{
    struct wsap_change_preview preview = { 0 };
    assert(wsap_change_preview_add_file(&preview, "pkg/run.py", strdup(PREVIEW_BEFORE), strlen(PREVIEW_BEFORE),
                                        strdup(PREVIEW_AFTER), strlen(PREVIEW_AFTER), WSAP_LANG_PYTHON, 4u));
    static const struct { enum wsap_row_kind kind; const char *text; } expected[] = {
        { WSAP_ROW_HEADER, "pkg/run.py" }, { WSAP_ROW_ADDED, "import contextlib" },
        { WSAP_ROW_CONTEXT, "import os" }, { WSAP_ROW_CONTEXT, "" }, { WSAP_ROW_GAP, "\u22ef" },
        { WSAP_ROW_CONTEXT, "def run(items):" }, { WSAP_ROW_CONTEXT, "    for item in items:" },
        { WSAP_ROW_REMOVED, "        try:" }, { WSAP_ROW_ADDED, "        with contextlib.suppress(OSError):" },
        { WSAP_ROW_CONTEXT, "            item.stop()" }, { WSAP_ROW_REMOVED, "        except OSError:" },
        { WSAP_ROW_REMOVED, "            pass" }, { WSAP_ROW_CONTEXT, "    return items" },
    };
    assert(preview.count == sizeof(expected) / sizeof(expected[0]));
    for (size_t i = 0u; i < preview.count; i++) {
        const struct wsap_preview_row *row = &preview.rows[i];
        assert(row->kind == expected[i].kind && !strcmp(row->text, expected[i].text));
        assert(row->length == strlen(row->text));
        for (size_t t = 0u; t < row->token_count; t++)
            assert(row->tokens[t].start + row->tokens[t].len <= row->length);
    }
    assert(preview.rows[1].token_count && preview.rows[1].tokens[0].kind == WSAP_TOK_KEYWORD);
    wsap_change_preview_clear(&preview);

    /* Shared indentation goes, and changed words keep their place behind a tab. */
    const char *a = "\t\tvalue = first;\n", *b = "\t\tvalue = second;\n";
    assert(wsap_change_preview_add_file(&preview, NULL, strdup(a), strlen(a), strdup(b), strlen(b), WSAP_LANG_C, 8u));
    assert(preview.count == 2u && !strcmp(preview.rows[1].text, "value = second;"));
    assert(preview.rows[1].span_count == 1u && preview.rows[1].spans[0].start == 8u && preview.rows[1].spans[0].end == 14u);
    assert(wsap_change_preview_add_file(&preview, NULL, strdup(a), strlen(a), strdup(a), strlen(a), WSAP_LANG_C, 8u));
    assert(preview.count == 3u && !strcmp(preview.rows[2].text, "No changes"));
    wsap_change_preview_clear(&preview);

    /* A fix can change only the end of the last line. */
    assert(wsap_change_preview_add_file(&preview, NULL, strdup("x"), 1u, strdup("x\n"), 2u, WSAP_LANG_C, 4u));
    assert(preview.count == 3u && !strcmp(preview.rows[0].text, "x") && !strcmp(preview.rows[2].text, "x"));
    assert(preview.rows[1].kind == WSAP_ROW_NOTE && !strcmp(preview.rows[1].text, "No newline at end of file"));
    wsap_change_preview_clear(&preview);

    char *large = malloc(200001);
    assert(large);
    for (int i = 0; i < 100000; i++) memcpy(large + i * 2, "x\n", 2u);
    large[200000] = '\0';
    assert(wsap_change_preview_add_file(&preview, NULL, strdup(""), 0u, large, 200000u, WSAP_LANG_C, 4u));
    assert(preview.count == 401u && !strcmp(preview.rows[400].text, "99600 more changed lines"));
    wsap_change_preview_clear(&preview);
}

int main(void)
{
    wui_tk_font_session *fonts = NULL;
    assert(wui_tk_font_new_session(&fonts) == WUI_TK_OK);
    static const float scales[] = { 1.0f, 1.25f, 2.0f };
    for (size_t i = 0u; i < sizeof(scales) / sizeof(scales[0]); i++) {
        float scale = scales[i];
        wui_tk_font_begin_frame(fonts, scale);
        wui_tk_surface surface;
        wui_tk_surface_init(&surface, NULL, NULL);
        wui_tk_surface_set_fonts(&surface, fonts);
        wsap_editor_view view;
        assert(wsap_editor_view_init(&view, NULL, false, wsap_theme_at(0), fonts, 14));
        wsap_editor_view_insert_text(&view, "word\n", 5u);
        assert(wui_tk_surface_set_root(&surface, &view.widget));
        wui_tk_surface_set_scale(&surface, (wui_tk_css_scale_ctx){ .dpi_scale = scale });
        int width = wui_tk_px(scale, 1000), height = wui_tk_px(scale, 600);
        wui_tk_surface_resize(&surface, wui_tk_vec2i_make(width, height));
        check_markdown_hover(&view, &surface);
        check_literal_popups(&view, &surface);
        check_scrolling(&view, &surface, width, height);
        view.on_open_url = on_open_url;
        check_links(&view, &surface);
        check_popup_resize(&view, &surface, scale);
        check_diagnostics(&view, &surface, height);
        check_popup_cut_capture_and_folds(&view, &surface);
        check_item_preview(&view, &surface, scale);
        wui_tk_surface_destroy(&surface);
        wsap_editor_view_destroy(&view);
    }
    wui_tk_font_done_session(fonts);
    check_change_preview();
    return 0;
}
