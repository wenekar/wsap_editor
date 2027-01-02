#include "ui/terminal/view.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

#include <wui_tk/cell_font.h>
#include <wui_tk/color.h>
#include <wui_tk/font.h>
#include <wui_tk/scene.h>
#include <wui_tk/str.h>
#include <wui_tk/unicode.h>
#include <wsap_vtcore/unicode/grapheme.h>

#include "ide/project.h"
#include "ide/settings.h"
#include "ui/icons/icons.h"

#define TERM_SEARCH_MAX_MATCHES 4096u
#define TERM_AUTOSCROLL_MS 45u
#define TERM_WHEEL_LINES 3.0f
#define TERM_MAX_SCROLL_REPORTS 4096
#define TERM_SEARCH_OPEN_MS 160.0f
#define TERM_SEARCH_CLOSE_MS 120.0f

static uint32_t grid_size_pt_for_px(float font_size_px)
{
    /* Only the cell grid requires a whole point size. */
    int pt = (int)lround(wsap_font_from_px(font_size_px, WSAP_FONT_PT));
    if (pt < WUI_TK_FONT_MIN_SIZE_PT) {
        pt = WUI_TK_FONT_MIN_SIZE_PT;
    } else if (pt > WUI_TK_FONT_MAX_SIZE_PT) {
        pt = WUI_TK_FONT_MAX_SIZE_PT;
    }
    return (uint32_t)pt;
}

static void update_cell_metrics(wsap_terminal_view *view)
{
    if (view->grid_enabled && view->fonts) {
        wui_tk_font_text_style style = wsap_mono_font(&view->mono, &view->widget, view->font_size_px, false, false);
        float scale = style.device_pixel_ratio > 0.0f ? style.device_pixel_ratio : 1.0f;
        uint32_t scale_120 = (uint32_t)lroundf(scale * 120.0f);
        if (scale_120 == 0u) {
            scale_120 = 120u;
        }
        wui_tk_grid_font want = {
            .size_pt = (int32_t)grid_size_pt_for_px(view->font_size_px),
            .scale_120 = scale_120,
        };
        uint64_t epoch = 0u;
        (void)wui_tk_font_get_epoch(view->fonts, &epoch);
        if (view->grid_metrics_valid &&
            epoch == view->grid_font_epoch &&
            want.size_pt == view->grid_font.size_pt &&
            want.scale_120 == view->grid_font.scale_120 &&
            view->cell_w > 0 && view->cell_h > 0) {
            return;
        }
        wui_tk_grid_cell_metrics m;
        if (wui_tk_grid_get_cell_metrics(view->fonts, want, &m) == WUI_TK_OK &&
            m.cell_w > 0 && m.cell_h > 0) {
            if (m.cell_w != view->cell_w || m.cell_h != view->cell_h) {
                view->scroll_remainder = (wui_tk_vec2f){0};
            }
            view->grid_metrics_valid = true;
            view->grid_font = want;
            view->grid_font_epoch = epoch;
            view->mono.font_epoch = epoch;
            view->mono.scale = scale;
            view->mono.size_px = (float)m.pixel_size;
            view->mono.advance = (float)m.cell_w;
            view->mono.line_height = (float)m.cell_h;
            view->pad_x = wui_tk_px(scale, 8);
            view->pad_y = wui_tk_px(scale, 6);
            view->cell_w = m.cell_w;
            view->cell_h = m.cell_h;
            return;
        }
    }
    if (view->grid_metrics_valid) view->mono.size_px = 0;
    view->grid_metrics_valid = false;
    if (!wsap_mono_sync(&view->mono, &view->widget, view->fonts, view->font_size_px)) return;
    view->scroll_remainder = (wui_tk_vec2f){0};
    float scale = view->mono.scale;
    view->pad_x = wui_tk_px(scale, 8);
    view->pad_y = wui_tk_px(scale, 6);
    view->cell_w = (int)(view->mono.advance + 0.5f);
    int ch = view->mono.line_height > 0.0f
        ? (int)(view->mono.line_height + 2.0f * scale + 0.5f)
        : wui_tk_max_i32(wui_tk_px(scale, 10), (int)(view->mono.size_px * 1.35f + 0.5f));
    view->cell_h = wui_tk_max_i32(1, ch);
}

static int col_to_x(const wsap_terminal_view *view, int col)
{
    if (view->grid_metrics_valid && view->cell_w > 0) {
        return view->pad_x + col * view->cell_w;
    }
    return view->pad_x + (int)((float)col * view->mono.advance + 0.5f);
}

/* Invert the rounded column boundaries used for painting. A boundary can
 * round down to the last pixel of the preceding mathematical cell. */
static int x_to_col(const wsap_terminal_view *view, int x)
{
    if (x <= view->pad_x) return 0;
    if (view->grid_metrics_valid && view->cell_w > 0) {
        return (x - view->pad_x) / view->cell_w;
    }
    if (view->mono.advance <= 0.0f) return 0;
    int col = (int)((float)(x - view->pad_x) / view->mono.advance);
    return col + (x >= col_to_x(view, col + 1));
}

static size_t encode_utf8(uint32_t cp, char out[4])
{
    if (cp == 0 || cp > 0x10FFFFu) {
        return 0u;
    }
    if (cp < 0x80u) {
        out[0] = (char)cp;
        return 1u;
    }
    if (cp < 0x800u) {
        out[0] = (char)(0xC0u | (cp >> 6));
        out[1] = (char)(0x80u | (cp & 0x3Fu));
        return 2u;
    }
    if (cp < 0x10000u) {
        out[0] = (char)(0xE0u | (cp >> 12));
        out[1] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
        out[2] = (char)(0x80u | (cp & 0x3Fu));
        return 3u;
    }
    out[0] = (char)(0xF0u | (cp >> 18));
    out[1] = (char)(0x80u | ((cp >> 12) & 0x3Fu));
    out[2] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
    out[3] = (char)(0x80u | (cp & 0x3Fu));
    return 4u;
}

static size_t cell_to_utf8(const struct wsap_vtcore_snapshot *snap,
                           const struct wsap_vtcore_cell *cell,
                           char *out, size_t cap)
{
    if (!cell || cap < 4u) {
        return 0u;
    }
    if (cell->text == 0u) {
        out[0] = ' ';
        return 1u;
    }
    if (cell->text & WSAP_VTCORE_TEXT_CLUSTER) {
        int count = 0;
        const uint32_t *cps = wsap_vtcore_snapshot_cluster_direct(snap, cell->text, &count);
        size_t off = 0u;
        for (int i = 0; cps && i < count && off + 4u <= cap; i++) {
            off += encode_utf8(cps[i], out + off);
        }
        if (off == 0u) {
            out[0] = ' ';
            return 1u;
        }
        return off;
    }
    size_t n = encode_utf8(cell->text, out);
    if (n == 0u) {
        out[0] = ' ';
        return 1u;
    }
    return n;
}

static uint32_t key_event_cp(const wui_tk_key_event *k)
{
    uint32_t cp = k->text;
    if (cp < 0x20u && k->keycode >= 0x20u && k->keycode <= 0x10FFFFu) {
        cp = k->keycode;
    }
    return cp;
}

static void set_search_target(wsap_terminal_view *view, bool open)
{
#ifdef WUI_TK_HAS_CANCEL_PASTE
    /* The Find field and shell share a widget. A delayed Find paste must
     * never reach the shell after the user closes Find. */
    if (view->search_open != open) wui_tk_widget_cancel_paste(&view->widget);
#endif
    view->search_open = open;
}

static bool handle_vi_char(wsap_terminal_view *view, uint32_t cp, bool ctrl)
{
    bool was_g = view->term->vi_pending_g;
    view->term->vi_pending_g = false;

    if (!ctrl && cp == 'q') {
        wsap_term_toggle_vi_mode(view->term);
        return true;
    }
    if (ctrl && (cp == 'd' || cp == 'D')) {
        wsap_term_vi_half_page(view->term, 1);
        return true;
    }
    if (ctrl && (cp == 'u' || cp == 'U')) {
        wsap_term_vi_half_page(view->term, -1);
        return true;
    }
    if (ctrl) {
        return false;
    }
    switch (cp) {
    case 'h': wsap_term_vi_move(view->term, -1, 0); return true;
    case 'l': wsap_term_vi_move(view->term, 1, 0); return true;
    case 'j': wsap_term_vi_move(view->term, 0, 1); return true;
    case 'k': wsap_term_vi_move(view->term, 0, -1); return true;
    case 'w': wsap_term_vi_word_next(view->term, false); return true;
    case 'e': wsap_term_vi_word_next(view->term, true); return true;
    case 'b': wsap_term_vi_word_prev(view->term); return true;
    case '0': wsap_term_vi_move(view->term, -view->term->vi_col, 0); return true;
    case '$': wsap_term_vi_line_end(view->term); return true;
    case 'g':
        if (was_g) {
            wsap_term_vi_jump_top(view->term);
        } else {
            view->term->vi_pending_g = true;
        }
        return true;
    case 'G': wsap_term_vi_jump_bottom(view->term); return true;
    case 'v':
        wsap_term_vi_set_visual(view->term, view->term->vi_visual == 1 ? 0 : 1);
        return true;
    case 'V':
        wsap_term_vi_set_visual(view->term, view->term->vi_visual == 2 ? 0 : 2);
        return true;
    case '/':
        view->search_retained = false;
        view->search_from_vi = true;
        set_search_target(view, true);
        view->search_selected = false;
        view->search_closing = false;
        view->search_anim_active = true;
        view->search_anim_start_ms = 0u;
        view->search_anim = 0.2f;
        view->search_query[0] = '\0';
        view->search_query_len = 0u;
        view->search_match_count = 0u;
        view->search_current = 0u;
        view->search_truncated = false;
        view->search_hover_btn = 0;
        return true;
    case 'n': wsap_terminal_view_search_step(view, 1); return true;
    case 'N': wsap_terminal_view_search_step(view, -1); return true;
    case 'y':
        if (wsap_terminal_view_copy(view) && view->term->vi_visual != 0) {
            wsap_term_vi_set_visual(view->term, 0);
        }
        return true;
    default:
        return false;
    }
}

static uint16_t map_ui_key_to_vtcore(uint8_t key)
{
    switch ((wui_tk_ui_key)key) {
    case WUI_TK_UI_KEY_ENTER: return WSAP_VTCORE_KEY_RETURN;
    case WUI_TK_UI_KEY_ESCAPE: return WSAP_VTCORE_KEY_ESCAPE;
    case WUI_TK_UI_KEY_TAB: return WSAP_VTCORE_KEY_TAB;
    case WUI_TK_UI_KEY_BACKSPACE: return WSAP_VTCORE_KEY_BACKSPACE;
    case WUI_TK_UI_KEY_DELETE: return WSAP_VTCORE_KEY_DELETE;
    case WUI_TK_UI_KEY_INSERT: return WSAP_VTCORE_KEY_INSERT;
    case WUI_TK_UI_KEY_UP: return WSAP_VTCORE_KEY_UP;
    case WUI_TK_UI_KEY_DOWN: return WSAP_VTCORE_KEY_DOWN;
    case WUI_TK_UI_KEY_LEFT: return WSAP_VTCORE_KEY_LEFT;
    case WUI_TK_UI_KEY_RIGHT: return WSAP_VTCORE_KEY_RIGHT;
    case WUI_TK_UI_KEY_HOME: return WSAP_VTCORE_KEY_HOME;
    case WUI_TK_UI_KEY_END: return WSAP_VTCORE_KEY_END;
    case WUI_TK_UI_KEY_PAGE_UP: return WSAP_VTCORE_KEY_PAGE_UP;
    case WUI_TK_UI_KEY_PAGE_DOWN: return WSAP_VTCORE_KEY_PAGE_DOWN;
    case WUI_TK_UI_KEY_F1: return WSAP_VTCORE_KEY_F1;
    case WUI_TK_UI_KEY_F2: return WSAP_VTCORE_KEY_F2;
    case WUI_TK_UI_KEY_F3: return WSAP_VTCORE_KEY_F3;
    case WUI_TK_UI_KEY_F4: return WSAP_VTCORE_KEY_F4;
    case WUI_TK_UI_KEY_F5: return WSAP_VTCORE_KEY_F5;
    case WUI_TK_UI_KEY_F6: return WSAP_VTCORE_KEY_F6;
    case WUI_TK_UI_KEY_F7: return WSAP_VTCORE_KEY_F7;
    case WUI_TK_UI_KEY_F8: return WSAP_VTCORE_KEY_F8;
    case WUI_TK_UI_KEY_F9: return WSAP_VTCORE_KEY_F9;
    case WUI_TK_UI_KEY_F10: return WSAP_VTCORE_KEY_F10;
    case WUI_TK_UI_KEY_F11: return WSAP_VTCORE_KEY_F11;
    case WUI_TK_UI_KEY_F12: return WSAP_VTCORE_KEY_F12;
    case WUI_TK_UI_KEY_KP_ENTER: return WSAP_VTCORE_KEY_KP_ENTER;
    default: return WSAP_VTCORE_KEY_NONE;
    }
}

struct term_bg_span {
    int32_t x0;
    int32_t x1;
    wui_tk_color color;
};

struct term_text_run {
    int32_t x0;
    int32_t x1;
    uint32_t text_off;
    uint32_t text_len;
    wui_tk_color fg;
    uint8_t style_idx; /* bit 0 = bold, bit 1 = italic */
};

enum term_decor_kind {
    TERM_DECOR_UNDERLINE_SINGLE = 1,
    TERM_DECOR_UNDERLINE_DOUBLE = 2,
    TERM_DECOR_UNDERLINE_CURLY  = 3,
    TERM_DECOR_STRIKE           = 4,
};

struct term_decor_span {
    int32_t x0;
    int32_t x1;
    wui_tk_color color;
    uint8_t kind;
};

struct term_row_cache {
    uint64_t row_key;
    int32_t sel_begin;
    int32_t sel_end;
    bool valid;

    struct term_bg_span *bgs;
    uint32_t bg_count;
    uint32_t bg_cap;

    struct term_text_run *texts;
    uint32_t text_count;
    uint32_t text_cap;

    struct term_decor_span *decors;
    uint32_t decor_count;
    uint32_t decor_cap;

    char *utf8;
    uint32_t utf8_len;
    uint32_t utf8_cap;
};

struct wsap_term_render_cache {
    wui_tk_color palette_lut[WSAP_VTCORE_PALETTE_SIZE];
    uint8_t palette_set[WSAP_VTCORE_PALETTE_SIZE];
    wui_tk_color default_bg;
    wui_tk_color default_fg;
    bool palette_valid;
    uint64_t palette_version;
    const wsap_theme *palette_theme;
    wui_tk_color palette_panel;
    wui_tk_color palette_fg;

    bool valid;
    const struct wsap_term *term;
    const wsap_theme *theme;
    wui_tk_color theme_panel;
    wui_tk_color theme_fg;
    wui_tk_color theme_selection;
    float font_size_px;
    float mono_scale;
    uint64_t mono_font_epoch;
    float mono_advance;
    int cell_w;
    int cell_h;
    int pad_x;
    int cols;
    int rows;
    uint64_t row_palette_version;
    bool reverse_video;

    uint64_t last_snap_version;
    int last_scroll_offset;

    struct term_row_cache *row_entries;
    int row_cap;
};

static void term_render_cache_free(struct wsap_term_render_cache *rc)
{
    if (!rc) {
        return;
    }
    for (int i = 0; i < rc->row_cap; i++) {
        free(rc->row_entries[i].bgs);
        free(rc->row_entries[i].texts);
        free(rc->row_entries[i].decors);
        free(rc->row_entries[i].utf8);
    }
    free(rc->row_entries);
    free(rc);
}

static void term_render_cache_sync_palette(struct wsap_term_render_cache *rc,
                                           const struct wsap_vtcore_view *v,
                                           const wsap_theme *th)
{
    if (rc->palette_valid &&
        rc->palette_version == v->palette_version &&
        rc->palette_theme == th &&
        wui_tk_color_eq(rc->palette_panel, th->panel) &&
        wui_tk_color_eq(rc->palette_fg, th->fg)) {
        return;
    }
    if (v->palette) {
        for (int i = 0; i < WSAP_VTCORE_PALETTE_SIZE; i++) {
            uint32_t argb = v->palette[i];
            if (argb != 0u) {
                rc->palette_lut[i] = wui_tk_color_from_argb32(argb);
                rc->palette_set[i] = 1u;
            } else {
                rc->palette_lut[i] = (wui_tk_color){ 0 };
                rc->palette_set[i] = 0u;
            }
        }
    } else {
        memset(rc->palette_set, 0, sizeof(rc->palette_set));
    }
    rc->default_bg = rc->palette_set[WSAP_VTCORE_PALETTE_BG]
        ? rc->palette_lut[WSAP_VTCORE_PALETTE_BG] : th->panel;
    rc->default_fg = rc->palette_set[WSAP_VTCORE_PALETTE_FG]
        ? rc->palette_lut[WSAP_VTCORE_PALETTE_FG] : th->fg;
    rc->palette_valid = true;
    rc->palette_version = v->palette_version;
    rc->palette_theme = th;
    rc->palette_panel = th->panel;
    rc->palette_fg = th->fg;
}

static inline wui_tk_color resolve_vt_color_cached(const struct wsap_term_render_cache *rc,
                                                   wsap_vtcore_color c,
                                                   wui_tk_color fallback)
{
    if (wsap_vtcore_color_is_slot(c)) {
        uint32_t idx = c & WSAP_VTCORE_COLOR_SLOT_INDEX;
        if (idx < WSAP_VTCORE_PALETTE_SIZE && rc->palette_set[idx]) {
            return rc->palette_lut[idx];
        }
        return fallback;
    }
    if (c == 0u) {
        return fallback;
    }
    return wui_tk_color_from_argb32(c);
}

static void term_row_cache_reverse(struct term_row_cache *arr, int lo, int hi)
{
    while (lo + 1 < hi) {
        struct term_row_cache tmp = arr[lo];
        arr[lo] = arr[hi - 1];
        arr[hi - 1] = tmp;
        lo++;
        hi--;
    }
}

static int term_row_cache_shift(const struct wsap_term_render_cache *rc,
                                const struct wsap_vtcore_snapshot *snap,
                                const struct wsap_vtcore_view *v)
{
    /* The scroll hint is relative to the last snapshot, not the last paint. */
    if (v->version == rc->last_snap_version + 1u &&
        (v->scrolled != 0 || v->scroll_offset == rc->last_scroll_offset)) {
        return v->scrolled;
    }

    const struct term_row_cache *old = rc->row_entries;
    uint64_t top = wsap_vtcore_snapshot_row_key(snap, 0);
    if (old[0].valid && old[0].row_key == top) {
        return 0;
    }
    for (int y = 1; y < rc->rows; y++) {
        if (old[y].valid && old[y].row_key == top) {
            return y;
        }
        if (old[0].valid && old[0].row_key == wsap_vtcore_snapshot_row_key(snap, y)) {
            return -y;
        }
    }
    return 0;
}

static void term_row_cache_rotate(struct term_row_cache *arr, int rows, int shift)
{
    if (shift == 0 || rows <= 0) {
        return;
    }
    if (shift >= rows || shift <= -rows) {
        for (int i = 0; i < rows; i++) {
            arr[i].valid = false;
        }
        return;
    }
    if (shift > 0) {
        /* Content shifted up by shift rows: old[shift..rows-1] -> new[0..rows-shift-1]. */
        term_row_cache_reverse(arr, 0, shift);
        term_row_cache_reverse(arr, shift, rows);
        term_row_cache_reverse(arr, 0, rows);
        for (int i = rows - shift; i < rows; i++) {
            arr[i].valid = false;
        }
    } else {
        /* Content shifted down by d rows: old[0..rows-d-1] -> new[d..rows-1]. */
        int d = -shift;
        term_row_cache_reverse(arr, 0, rows - d);
        term_row_cache_reverse(arr, rows - d, rows);
        term_row_cache_reverse(arr, 0, rows);
        for (int i = 0; i < d; i++) {
            arr[i].valid = false;
        }
    }
}

static bool row_push_bg(struct term_row_cache *e, int32_t x0, int32_t x1, wui_tk_color color)
{
    if (e->bg_count > 0u) {
        struct term_bg_span *prev = &e->bgs[e->bg_count - 1u];
        if (prev->x1 == x0 && wui_tk_color_eq(prev->color, color)) {
            prev->x1 = x1;
            return true;
        }
    }
    if (e->bg_count == e->bg_cap) {
        uint32_t next = e->bg_cap ? e->bg_cap * 2u : 8u;
        struct term_bg_span *grown = realloc(e->bgs, (size_t)next * sizeof(*grown));
        if (!grown) {
            return false;
        }
        e->bgs = grown;
        e->bg_cap = next;
    }
    e->bgs[e->bg_count++] = (struct term_bg_span){ .x0 = x0, .x1 = x1, .color = color };
    return true;
}

static bool row_push_text_run(struct term_row_cache *e, struct term_text_run run)
{
    if (e->text_count == e->text_cap) {
        uint32_t next = e->text_cap ? e->text_cap * 2u : 8u;
        struct term_text_run *grown = realloc(e->texts, (size_t)next * sizeof(*grown));
        if (!grown) {
            return false;
        }
        e->texts = grown;
        e->text_cap = next;
    }
    e->texts[e->text_count++] = run;
    return true;
}

static bool row_push_decor(struct term_row_cache *e, int32_t x0, int32_t x1,
                           wui_tk_color color, uint8_t kind, int32_t *open_idx)
{
    if (*open_idx >= 0 && (uint32_t)*open_idx < e->decor_count) {
        struct term_decor_span *prev = &e->decors[*open_idx];
        if (prev->kind == kind && prev->x1 == x0 && wui_tk_color_eq(prev->color, color)) {
            prev->x1 = x1;
            return true;
        }
    }
    if (e->decor_count == e->decor_cap) {
        uint32_t next = e->decor_cap ? e->decor_cap * 2u : 8u;
        struct term_decor_span *grown = realloc(e->decors, (size_t)next * sizeof(*grown));
        if (!grown) {
            return false;
        }
        e->decors = grown;
        e->decor_cap = next;
    }
    *open_idx = (int32_t)e->decor_count;
    e->decors[e->decor_count++] = (struct term_decor_span){
        .x0 = x0, .x1 = x1, .color = color, .kind = kind,
    };
    return true;
}

static bool row_append_utf8(struct term_row_cache *e, const char *bytes, size_t len)
{
    if (len == 0u) {
        return true;
    }
    if (len > UINT32_MAX - e->utf8_len) {
        return false;
    }
    uint32_t need = e->utf8_len + (uint32_t)len;
    if (need > e->utf8_cap) {
        uint32_t next = e->utf8_cap ? e->utf8_cap : 128u;
        while (next < need) {
            next = (next > UINT32_MAX / 2u) ? need : next * 2u;
        }
        char *grown = realloc(e->utf8, (size_t)next);
        if (!grown) {
            return false;
        }
        e->utf8 = grown;
        e->utf8_cap = next;
    }
    memcpy(e->utf8 + e->utf8_len, bytes, len);
    e->utf8_len = need;
    return true;
}

static bool term_row_cache_build(const wsap_terminal_view *view,
                                 const struct wsap_term_render_cache *rc,
                                 const struct wsap_vtcore_snapshot *snap,
                                 const struct wsap_vtcore_view *v,
                                 const wsap_theme *th, int y,
                                 uint64_t row_key, int32_t sel_begin, int32_t sel_end,
                                 struct term_row_cache *e)
{
    e->bg_count = 0u;
    e->text_count = 0u;
    e->decor_count = 0u;
    e->utf8_len = 0u;
    e->valid = false;

    const struct wsap_vtcore_cell *row = wsap_vtcore_snapshot_row(snap, y);
    if (!row) {
        e->row_key = row_key;
        e->sel_begin = sel_begin;
        e->sel_end = sel_end;
        e->valid = (row_key != 0u);
        return true;
    }

    const wsap_vtcore_color *ul_colors = wsap_vtcore_snapshot_row_underline_colors(snap, y);
    wui_tk_color default_bg = rc->default_bg;
    wui_tk_color default_fg = rc->default_fg;
    bool rev = v->reverse_video;
    int cols = v->size.x;

    bool run_open = false;
    int32_t run_x0 = 0;
    int32_t run_x1 = 0;
    uint32_t run_utf8_start = 0u;
    uint32_t run_utf8_end = 0u;
    wui_tk_color run_fg = { 0 };
    uint8_t run_style = 0u;
    int run_trailing_spaces = 0;

    int32_t open_ul_idx = -1;
    int32_t open_strike_idx = -1;

    for (int x = 0; x < cols; ) {
        const struct wsap_vtcore_cell *cell = &row[x];
        if (cell->width == 0 || (cell->attrs & WSAP_VTCORE_ATTR_WRAP_PAD) != 0u) {
            if (run_open) {
                if (run_utf8_end > run_utf8_start) {
                    e->utf8_len = run_utf8_end;
                    if (!row_push_text_run(e, (struct term_text_run){
                            .x0 = run_x0, .x1 = run_x1,
                            .text_off = run_utf8_start,
                            .text_len = run_utf8_end - run_utf8_start,
                            .fg = run_fg, .style_idx = run_style })) {
                        return false;
                    }
                } else {
                    e->utf8_len = run_utf8_start;
                }
                run_open = false;
                run_trailing_spaces = 0;
            }
            open_ul_idx = -1;
            open_strike_idx = -1;
            x++;
            continue;
        }

        int adv = cell->width > 1 ? cell->width : 1;
        int32_t x0 = col_to_x(view, x);
        int32_t x1 = col_to_x(view, x + adv);

        wui_tk_color fg = resolve_vt_color_cached(rc, cell->fg, default_fg);
        wui_tk_color bg = resolve_vt_color_cached(rc, cell->bg, default_bg);
        if (rev) {
            wui_tk_color tmp = fg;
            fg = bg;
            bg = tmp;
        }
        if (sel_end > sel_begin && x >= sel_begin && x < sel_end) {
            bg = th->selection;
        }
        if (cell->attrs & WSAP_VTCORE_ATTR_FAINT) {
            fg = wui_tk_color_scale_alpha(fg, 0.65f);
        }

        if (!wui_tk_color_eq(bg, default_bg)) {
            if (!row_push_bg(e, x0, x1, bg)) {
                return false;
            }
        }

        if (cell->attrs & WSAP_VTCORE_ATTR_CONCEAL) {
            if (run_open) {
                if (run_utf8_end > run_utf8_start) {
                    e->utf8_len = run_utf8_end;
                    if (!row_push_text_run(e, (struct term_text_run){
                            .x0 = run_x0, .x1 = run_x1,
                            .text_off = run_utf8_start,
                            .text_len = run_utf8_end - run_utf8_start,
                            .fg = run_fg, .style_idx = run_style })) {
                        return false;
                    }
                } else {
                    e->utf8_len = run_utf8_start;
                }
                run_open = false;
                run_trailing_spaces = 0;
            }
            open_ul_idx = -1;
            open_strike_idx = -1;
            x += adv;
            continue;
        }

        uint8_t style_idx = (uint8_t)(((cell->attrs & WSAP_VTCORE_ATTR_BOLD) ? 1u : 0u) |
                                      ((cell->attrs & WSAP_VTCORE_ATTR_ITALIC) ? 2u : 0u));
        bool is_blank = (cell->text == 0u || cell->text == ' ');

        if (run_open) {
            bool can_continue = (adv == 1) &&
                                wui_tk_color_eq(fg, run_fg) &&
                                style_idx == run_style &&
                                (!is_blank || run_trailing_spaces < 8) &&
                                (e->utf8_len - run_utf8_start) < 960u;
            if (!can_continue) {
                if (run_utf8_end > run_utf8_start) {
                    e->utf8_len = run_utf8_end;
                    if (!row_push_text_run(e, (struct term_text_run){
                            .x0 = run_x0, .x1 = run_x1,
                            .text_off = run_utf8_start,
                            .text_len = run_utf8_end - run_utf8_start,
                            .fg = run_fg, .style_idx = run_style })) {
                        return false;
                    }
                } else {
                    e->utf8_len = run_utf8_start;
                }
                run_open = false;
                run_trailing_spaces = 0;
            }
        }

        if (!is_blank) {
            if (!run_open) {
                run_open = true;
                run_x0 = x0;
                run_utf8_start = e->utf8_len;
                run_utf8_end = run_utf8_start;
                run_fg = fg;
                run_style = style_idx;
                run_trailing_spaces = 0;
            }
            char u8[84];
            size_t n = cell_to_utf8(snap, cell, u8, sizeof(u8));
            if (!row_append_utf8(e, u8, n)) {
                return false;
            }
            run_x1 = x1;
            run_utf8_end = e->utf8_len;
            run_trailing_spaces = 0;
            if (adv > 1) {
                if (!row_push_text_run(e, (struct term_text_run){
                        .x0 = run_x0, .x1 = run_x1,
                        .text_off = run_utf8_start,
                        .text_len = run_utf8_end - run_utf8_start,
                        .fg = run_fg, .style_idx = run_style })) {
                    return false;
                }
                run_open = false;
            }
        } else if (run_open) {
            char sp = ' ';
            if (!row_append_utf8(e, &sp, 1u)) {
                return false;
            }
            run_trailing_spaces++;
        }

        enum wsap_vtcore_underline ul = wsap_vtcore_attr_underline(cell->attrs);
        if (ul != WSAP_VTCORE_UNDERLINE_NONE) {
            uint8_t dkind = (ul == WSAP_VTCORE_UNDERLINE_CURLY)
                ? TERM_DECOR_UNDERLINE_CURLY
                : (ul == WSAP_VTCORE_UNDERLINE_DOUBLE
                    ? TERM_DECOR_UNDERLINE_DOUBLE
                    : TERM_DECOR_UNDERLINE_SINGLE);
            wui_tk_color ulc = fg;
            if (ul_colors && ul_colors[x] != WSAP_VTCORE_COLOR_NONE) {
                ulc = resolve_vt_color_cached(rc, ul_colors[x], fg);
            }
            if (!row_push_decor(e, x0, x1, ulc, dkind, &open_ul_idx)) {
                return false;
            }
        } else {
            open_ul_idx = -1;
        }

        if ((cell->attrs & WSAP_VTCORE_ATTR_STRIKE) != 0u) {
            if (!row_push_decor(e, x0, x1, fg, TERM_DECOR_STRIKE, &open_strike_idx)) {
                return false;
            }
        } else {
            open_strike_idx = -1;
        }

        x += adv;
    }

    if (run_open) {
        if (run_utf8_end > run_utf8_start) {
            e->utf8_len = run_utf8_end;
            if (!row_push_text_run(e, (struct term_text_run){
                    .x0 = run_x0, .x1 = run_x1,
                    .text_off = run_utf8_start,
                    .text_len = run_utf8_end - run_utf8_start,
                    .fg = run_fg, .style_idx = run_style })) {
                return false;
            }
        } else {
            e->utf8_len = run_utf8_start;
        }
    }

    e->row_key = row_key;
    e->sel_begin = sel_begin;
    e->sel_end = sel_end;
    e->valid = (row_key != 0u);
    return true;
}

static void term_row_cache_replay(const wsap_terminal_view *view,
                                  wui_tk_paint_context *paint,
                                  const struct term_row_cache *e,
                                  int py, int cw, int ch,
                                  float scale, int stroke, int thick,
                                  const wui_tk_font_text_style mono_fonts[4])
{
    for (uint32_t i = 0u; i < e->bg_count; i++) {
        const struct term_bg_span *bg = &e->bgs[i];
        wui_tk_paint_rect(paint, (wui_tk_rect2i){ bg->x0, py, bg->x1 - bg->x0, ch }, bg->color);
    }
    for (uint32_t i = 0u; i < e->text_count; i++) {
        const struct term_text_run *tr = &e->texts[i];
        wui_tk_rect2i rect = { tr->x0, py, tr->x1 - tr->x0, ch };
        wsap_mono_paint(paint, rect,
                        wui_tk_str_from(e->utf8 + tr->text_off, tr->text_len),
                        tr->fg, view->fonts, mono_fonts[tr->style_idx & 3u], cw);
    }
    for (uint32_t i = 0u; i < e->decor_count; i++) {
        const struct term_decor_span *d = &e->decors[i];
        int32_t w = d->x1 - d->x0;
        if (d->kind == TERM_DECOR_UNDERLINE_CURLY) {
            wui_tk_rect2i ur = { d->x0, py + ch - thick, w, thick };
            wui_tk_scene_add_wavy_underline_px(paint->scene, ur, thick,
                                               wui_tk_px(scale, 6), stroke, d->color);
        } else if (d->kind == TERM_DECOR_STRIKE) {
            wui_tk_paint_rect(paint, (wui_tk_rect2i){ d->x0, py + ch / 2, w, stroke }, d->color);
        } else {
            int uy = py + ch - thick;
            wui_tk_paint_rect(paint, (wui_tk_rect2i){ d->x0, uy, w, stroke }, d->color);
            if (d->kind == TERM_DECOR_UNDERLINE_DOUBLE) {
                wui_tk_paint_rect(paint, (wui_tk_rect2i){ d->x0, uy - thick, w, stroke }, d->color);
            }
        }
    }
}

static bool term_render_cache_prepare(wsap_terminal_view *view,
                                      const struct wsap_vtcore_snapshot *snap,
                                      const struct wsap_vtcore_view *v,
                                      const wsap_theme *th)
{
    if (!view->render_cache) {
        view->render_cache = calloc(1u, sizeof(*view->render_cache));
        if (!view->render_cache) {
            return false;
        }
    }
    struct wsap_term_render_cache *rc = view->render_cache;
    term_render_cache_sync_palette(rc, v, th);

    int rows = v->size.y;
    if (rows > rc->row_cap) {
        struct term_row_cache *grown =
            realloc(rc->row_entries, (size_t)rows * sizeof(*grown));
        if (!grown) {
            return false;
        }
        memset(grown + rc->row_cap, 0, (size_t)(rows - rc->row_cap) * sizeof(*grown));
        rc->row_entries = grown;
        rc->row_cap = rows;
    }

    bool global_match = rc->valid &&
                        rc->term == view->term &&
                        rc->theme == th &&
                        wui_tk_color_eq(rc->theme_panel, th->panel) &&
                        wui_tk_color_eq(rc->theme_fg, th->fg) &&
                        wui_tk_color_eq(rc->theme_selection, th->selection) &&
                        rc->font_size_px == view->font_size_px &&
                        rc->mono_scale == view->mono.scale &&
                        rc->mono_font_epoch == view->mono.font_epoch &&
                        rc->mono_advance == view->mono.advance &&
                        rc->cell_w == view->cell_w &&
                        rc->cell_h == view->cell_h &&
                        rc->pad_x == view->pad_x &&
                        rc->cols == v->size.x &&
                        rc->rows == rows &&
                        rc->row_palette_version == v->palette_version &&
                        rc->reverse_video == v->reverse_video;

    if (!global_match) {
        for (int y = 0; y < rows; y++) {
            rc->row_entries[y].valid = false;
        }
        rc->valid = true;
        rc->term = view->term;
        rc->theme = th;
        rc->theme_panel = th->panel;
        rc->theme_fg = th->fg;
        rc->theme_selection = th->selection;
        rc->font_size_px = view->font_size_px;
        rc->mono_scale = view->mono.scale;
        rc->mono_font_epoch = view->mono.font_epoch;
        rc->mono_advance = view->mono.advance;
        rc->cell_w = view->cell_w;
        rc->cell_h = view->cell_h;
        rc->pad_x = view->pad_x;
        rc->cols = v->size.x;
        rc->rows = rows;
        rc->row_palette_version = v->palette_version;
        rc->reverse_video = v->reverse_video;
        rc->last_snap_version = v->version;
        rc->last_scroll_offset = v->scroll_offset;
    } else if (v->version != rc->last_snap_version) {
        int shift = term_row_cache_shift(rc, snap, v);
        if (shift != 0) {
            term_row_cache_rotate(rc->row_entries, rows, shift);
            view->render_cache_rotations++;
        }
        rc->last_snap_version = v->version;
        rc->last_scroll_offset = v->scroll_offset;
    }
    return true;
}

static void term_search_refresh(wsap_terminal_view *view, bool jump_to_nearest,
                                const struct wsap_vtcore_view *snapshot)
{
    if (!view || !view->term || (!view->search_open && !view->search_retained)) return;
    if (view->search_retained && !view->term->vi_mode) {
        wsap_terminal_view_set_search_open(view, false);
        return;
    }
    if (view->search_query_len == 0u || view->search_query[0] == '\0') {
        view->search_match_count = 0u;
        view->search_current = 0u;
        view->search_truncated = false;
        return;
    }
    if (!snapshot) {
        const struct wsap_vtcore_snapshot *snap = wsap_term_snapshot(view->term);
        if (snap) snapshot = wsap_vtcore_snapshot_view(snap);
    }
    /* The viewport can stay still while output arrives below a scrolled view. */
    if (!jump_to_nearest && snapshot && view->search_version == snapshot->version &&
        view->search_feed_seq == view->term->snapshot_feed_seq) return;
    if (!view->search_matches) {
        view->search_matches = malloc(TERM_SEARCH_MAX_MATCHES * sizeof(*view->search_matches));
        if (!view->search_matches) {
            view->search_match_count = 0u;
            return;
        }
        view->search_match_cap = TERM_SEARCH_MAX_MATCHES;
    }
    view->search_version = snapshot ? snapshot->version : UINT64_MAX;
    view->search_feed_seq = view->term->snapshot_feed_seq;
    view->search_match_count = wsap_term_search_scrollback(
        view->term, view->search_query, false,
        view->search_matches, view->search_match_cap,
        &view->search_truncated);
    if (view->search_match_count == 0u) {
        view->search_current = 0u;
        return;
    }
    if (jump_to_nearest) {
        int cur_off = wsap_term_scroll_offset(view->term);
        int rows = view->term->rows > 0 ? view->term->rows : 1;
        int cur_top = cur_off + rows - 1;
        /* Pick the newest match visible at or above the current viewport bottom. */
        size_t best = view->search_match_count - 1u;
        for (size_t i = view->search_match_count; i > 0u; i--) {
            if (view->search_matches[i - 1u].hist_row >= cur_off &&
                view->search_matches[i - 1u].hist_row <= cur_top) {
                best = i - 1u;
                break;
            }
        }
        view->search_current = best;
        if (view->search_matches[best].hist_row < cur_off ||
            view->search_matches[best].hist_row > cur_top) {
            wsap_term_scroll_to_hist_row(view->term, view->search_matches[best].hist_row);
        }
    } else if (view->search_current >= view->search_match_count) {
        view->search_current = view->search_match_count - 1u;
    }
}

void wsap_terminal_view_search_step(wsap_terminal_view *view, int delta)
{
    if (!view || !view->term) return;
    term_search_refresh(view, false, NULL);
    if (!view->search_match_count) {
        wui_tk_widget_invalidate_flags(&view->widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
        return;
    }
    if (delta >= 0) {
        view->search_current = (view->search_current + 1u) % view->search_match_count;
    } else {
        view->search_current = (view->search_current == 0u)
            ? view->search_match_count - 1u : view->search_current - 1u;
    }
    const struct wsap_term_match *m = &view->search_matches[view->search_current];
    if (view->term->vi_mode) {
        wsap_term_vi_goto_hist(view->term, m->hist_row, m->start_col);
    } else {
        wsap_term_scroll_to_hist_row(view->term, m->hist_row);
    }
    wui_tk_widget_invalidate_flags(&view->widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
}

static float ease_out_expo(float t)
{
    if (t <= 0.0f) return 0.0f;
    if (t >= 1.0f) return 1.0f;
    return 1.0f - powf(2.0f, -10.0f * t);
}

static void paint_search_bar(wsap_terminal_view *view, wui_tk_paint_context *paint,
                             wui_tk_rect2i bounds, const wsap_theme *th,
                             int cw, int ch)
{
    float alpha = view->search_anim_active ? view->search_anim : (view->search_open ? 1.0f : 0.0f);
    if (alpha <= 0.01f) {
        return;
    }
    float scale = view->mono.scale;
    int margin = wui_tk_px(scale, 10);
    int radius = wui_tk_px(scale, 5);
    int gap = wui_tk_px(scale, 2);
    int inset = wui_tk_px(scale, 4);
    int text_pad = wui_tk_px(scale, 6);
    int slide_y = (int)((alpha - 1.0f) * (float)margin);
    int bar_w = wui_tk_min_i32(bounds.width - 2 * margin, wui_tk_px(scale, 340));
    if (bar_w < wui_tk_px(scale, 160)) bar_w = bounds.width - 2 * inset;
    if (bar_w <= 0) return;
    int bar_h = wui_tk_max_i32(ch + margin, wui_tk_px(scale, 28));
    int bx = wui_tk_max_i32(inset, bounds.width - bar_w - margin);
    int by = view->pad_y + slide_y;

    wui_tk_rect2i bar = { bx, by, bar_w, bar_h };
    view->search_bar_rect = bar;
    wui_tk_scene_add_shadow_px(paint->scene, bar, radius, wui_tk_px(scale, 12),
                               wui_tk_color_scale_alpha(wui_tk_rgba(0, 0, 0, 105), alpha));
    wui_tk_scene_add_rounded_rect_px(paint->scene, bar, radius,
                                     wui_tk_color_scale_alpha(th->elevated, alpha));
    wui_tk_color ring = view->search_closing
        ? wui_tk_color_scale_alpha(th->border, alpha)
        : wui_tk_color_scale_alpha(th->accent, 0.72f * alpha);
    int stroke = wui_tk_px(scale, 1);
    wui_tk_scene_add_rounded_rect_stroke_px(paint->scene, bar, radius, stroke, ring);

    int btn_w = wui_tk_px(scale, 22);
    int close_x = bx + bar_w - btn_w - inset;
    int next_x = close_x - btn_w - gap;
    int prev_x = next_x - btn_w - gap;
    int btn_pad = wui_tk_px(scale, 3);
    int btn_y = by + btn_pad;
    int btn_h = bar_h - 2 * btn_pad;
    view->search_prev_rect = (wui_tk_rect2i){ prev_x, btn_y, btn_w, btn_h };
    view->search_next_rect = (wui_tk_rect2i){ next_x, btn_y, btn_w, btn_h };
    view->search_close_rect = (wui_tk_rect2i){ close_x, btn_y, btn_w, btn_h };

    const struct { int id; wui_tk_rect2i r; wsap_icon_id icon; const char *lbl; } btns[3] = {
        { 1, view->search_prev_rect, WSAP_ICON_ARROW_UP, "\xe2\x86\x91" },
        { 2, view->search_next_rect, WSAP_ICON_ARROW_DOWN, "\xe2\x86\x93" },
        { 3, view->search_close_rect, WSAP_ICON_CLOSE, "\xc3\x97" },
    };
    float ui_sz = fmaxf(12, view->font_size_px - 1);
    wui_tk_font_text_style ui_font = wsap_mono_font(&view->mono, &view->widget, ui_sz, false, false);
    for (int i = 0; i < 3; i++) {
        if (view->search_hover_btn == btns[i].id) {
            wui_tk_scene_add_rounded_rect_px(paint->scene, btns[i].r, btn_pad,
                                             wui_tk_color_scale_alpha(th->hover, alpha));
        }
        wui_tk_rect2i tr = { btns[i].r.x + text_pad, btns[i].r.y + (btn_h - ch) / 2,
                             btn_w - text_pad, ch };
        wui_tk_color bfg = view->search_hover_btn == btns[i].id ? th->fg : th->fg_muted;
        bfg = wui_tk_color_scale_alpha(bfg, alpha);
        if (!wsap_icon_paint(view->icon_cache, paint, btns[i].icon, btns[i].r, bfg))
            wsap_mono_paint(paint, tr, wui_tk_cstr(btns[i].lbl), bfg, view->fonts, ui_font, cw);
    }

    char count_buf[48];
    if (view->search_query_len == 0u) {
        count_buf[0] = '\0';
    } else if (view->search_match_count == 0u) {
        snprintf(count_buf, sizeof(count_buf), "0/0");
    } else {
        snprintf(count_buf, sizeof(count_buf), "%zu/%zu%s",
                 view->search_current + 1u, view->search_match_count,
                 view->search_truncated ? "+" : "");
    }
    int count_w = count_buf[0] ? wui_tk_px(scale, (int)strlen(count_buf) * 7 + 8) : 0;
    int count_x = prev_x - count_w;
    if (count_buf[0] && count_w > 0) {
        wui_tk_rect2i cr = { count_x, by + (bar_h - ch) / 2, count_w, ch };
        wui_tk_color cfg = view->search_match_count == 0u ? th->error : th->fg_muted;
        wsap_mono_paint(paint, cr, wui_tk_cstr(count_buf), wui_tk_color_scale_alpha(cfg, alpha),
                        view->fonts, wsap_mono_font(&view->mono, &view->widget, 11, false, false), cw);
    }

    int qx = bx + view->pad_x;
    int qw = count_x - qx - text_pad;
    if (qw > margin) {
        wui_tk_rect2i qr = { qx, by + (bar_h - ch) / 2, qw, ch };
        wui_tk_paint_push_clip(paint, qr);
        if (view->search_query_len > 0u) {
            const char *prefix = view->search_from_vi ? "/" : "";
            char disp[260];
            int dn = snprintf(disp, sizeof(disp), "%s%s", prefix, view->search_query);
            if (dn > 0) {
                wui_tk_str query = wui_tk_str_from(disp, (size_t)dn);
                wui_tk_vec2f size = wui_tk_measure_font_px(view->fonts, query, &ui_font,
                    (wui_tk_grid_text_style){ .advance = cw });
                if (view->search_selected) {
                    int start = view->search_from_vi ? cw : 0;
                    int sel_w = (int)lroundf(size.x) - start;
                    if (sel_w > 0) {
                        wui_tk_rect2i selection = { qx + start, qr.y, sel_w, ch };
                        wui_tk_paint_rect(paint, selection, wui_tk_color_scale_alpha(th->selection, alpha));
                    }
                }
                wsap_mono_paint(paint, qr, query, wui_tk_color_scale_alpha(th->fg, alpha),
                                view->fonts, ui_font, cw);
                int caret_off = (int)lroundf(size.x) + stroke;
                int caret_x = qx + wui_tk_min_i32(caret_off, qw - gap);
                wui_tk_paint_rect(paint, (wui_tk_rect2i){ caret_x, qr.y + gap, stroke, ch - 2 * gap },
                                  wui_tk_color_scale_alpha(th->caret, alpha));
            }
        } else {
            const char *ph = view->search_from_vi ? "/ Search..." : "Find in terminal...";
            wsap_mono_paint(paint, qr, wui_tk_cstr(ph), wui_tk_color_scale_alpha(th->fg_muted, alpha),
                            view->fonts, ui_font, cw);
        }
        wui_tk_paint_pop_clip(paint);
    }
}

#define TERM_ATTR_DECOR_BITS \
    (WSAP_VTCORE_ATTR_UNDERLINE_MASK | WSAP_VTCORE_ATTR_STRIKE | \
     WSAP_VTCORE_ATTR_OVERLINE | WSAP_VTCORE_ATTR_LINK)
#define TERM_ATTR_VARIANT_BITS (WSAP_VTCORE_ATTR_BOLD | WSAP_VTCORE_ATTR_ITALIC)
#define TERM_ROW_KEY_SELECTION UINT64_C(0x51E5E1EC7105E1EC)
#define TERM_ROW_KEY_CURSOR    UINT64_C(0xC0125012C0125012)

_Static_assert((unsigned)WSAP_VTCORE_ATTR_BOLD == (unsigned)WUI_TK_CELL_STYLE_BOLD,
               "BOLD attribute bit must match wui_tk style bit");
_Static_assert((unsigned)WSAP_VTCORE_ATTR_ITALIC == (unsigned)WUI_TK_CELL_STYLE_ITALIC,
               "ITALIC attribute bit must match wui_tk style bit");
_Static_assert(((unsigned)WSAP_VTCORE_ATTR_EMOJI << 1) == (unsigned)WUI_TK_CELL_STYLE_EMOJI,
               "EMOJI attribute bit must shift cleanly into wui_tk style bit");
_Static_assert(((unsigned)WSAP_VTCORE_ATTR_TEXT << 1) == (unsigned)WUI_TK_CELL_STYLE_TEXT,
               "TEXT attribute bit must shift cleanly into wui_tk style bit");
_Static_assert((unsigned)WSAP_VTCORE_UNDERLINE_NONE == (unsigned)WUI_TK_UNDERLINE_NONE &&
               (unsigned)WSAP_VTCORE_UNDERLINE_SINGLE == (unsigned)WUI_TK_UNDERLINE_SINGLE &&
               (unsigned)WSAP_VTCORE_UNDERLINE_DOUBLE == (unsigned)WUI_TK_UNDERLINE_DOUBLE &&
               (unsigned)WSAP_VTCORE_UNDERLINE_CURLY == (unsigned)WUI_TK_UNDERLINE_CURLY &&
               (unsigned)WSAP_VTCORE_UNDERLINE_DOTTED == (unsigned)WUI_TK_UNDERLINE_DOTTED &&
               (unsigned)WSAP_VTCORE_UNDERLINE_DASHED == (unsigned)WUI_TK_UNDERLINE_DASHED,
               "wsap_vtcore underline enum must match wui_tk underline enum");

#if defined(__GNUC__) || defined(__clang__)
#define TERM_NOINLINE __attribute__((noinline))
#else
#define TERM_NOINLINE
#endif

static const uint32_t s_zero_palette[WSAP_VTCORE_PALETTE_SIZE];

static inline uint32_t grid_resolve_color(const uint32_t *palette, wsap_vtcore_color c)
{
    uint32_t idx = c - WSAP_VTCORE_COLOR_SLOT;
    if (idx < WSAP_VTCORE_PALETTE_SIZE) {
        return palette[idx];
    }
    if (!wsap_vtcore_color_is_slot(c)) {
        return c;
    }
    idx = c & WSAP_VTCORE_COLOR_SLOT_INDEX;
    return idx < WSAP_VTCORE_PALETTE_SIZE ? palette[idx] : 0u;
}

static inline uint16_t grid_cell_style(const struct wsap_vtcore_cell *c)
{
    uint16_t a = c->attrs;
    return (uint16_t)((a & TERM_ATTR_VARIANT_BITS) |
                      ((a & (WSAP_VTCORE_ATTR_EMOJI | WSAP_VTCORE_ATTR_TEXT)) << 1) |
                      (c->width == 2 ? WUI_TK_CELL_STYLE_WIDE : 0u));
}

static inline uint16_t grid_decor_flags(uint16_t attrs)
{
    if (!(attrs & TERM_ATTR_DECOR_BITS)) {
        return 0u;
    }
    unsigned ul = (unsigned)wsap_vtcore_attr_underline(attrs);
    uint16_t fl = 0u;
    if (attrs & WSAP_VTCORE_ATTR_LINK) {
        fl |= WUI_TK_CELL_LINK;
        if (ul == WUI_TK_UNDERLINE_NONE) {
            ul = WUI_TK_UNDERLINE_SINGLE;
        }
    }
    fl |= (uint16_t)(ul << WUI_TK_CELL_UNDERLINE_SHIFT);
    if (attrs & WSAP_VTCORE_ATTR_STRIKE) {
        fl |= WUI_TK_CELL_STRIKE;
    }
    if (attrs & WSAP_VTCORE_ATTR_OVERLINE) {
        fl |= WUI_TK_CELL_OVERLINE;
    }
    return fl;
}

static inline uint16_t grid_faint_flag(uint16_t attrs, uint16_t flags)
{
    bool marks = !(flags & WUI_TK_CELL_BLANK) || (flags & WUI_TK_CELL_DECOR_MASK);
    return (attrs & WSAP_VTCORE_ATTR_FAINT) && marks ? WUI_TK_CELL_FAINT : 0u;
}

/* Keep grapheme interning out of line so locking stays out of the cell loop. */
static TERM_NOINLINE uint32_t grid_resolve_cluster(const wsap_term_grid_entry *f,
                                                   wui_tk_font_session *fonts,
                                                   uint32_t text)
{
    int n = 0;
    const uint32_t *cps = wsap_vtcore_snapshot_cluster_direct(f->snap, text, &n);
    if (!cps || n <= 0) {
        return ' ';
    }
    if (n == 1) {
        return cps[0];
    }
    uint32_t id = wui_tk_grid_intern_grapheme(fonts, cps, n);
    return id ? id : 0xFFFDu;
}

static TERM_NOINLINE void grid_translate_wide_head_for_tail(
    const wsap_term_grid_entry *f, wui_tk_font_session *fonts,
    const struct wsap_vtcore_cell *head, uint16_t hidden_mask,
    wui_tk_grid_cell *out)
{
    if (head->text == 0u) {
        out->text = ' ';
        out->style = 0u;
        out->flags = WUI_TK_CELL_BLANK | WUI_TK_CELL_WIDE_TAIL;
        return;
    }
    out->style = grid_cell_style(head);
    uint32_t text = (head->text & WSAP_VTCORE_TEXT_CLUSTER)
                        ? grid_resolve_cluster(f, fonts, head->text)
                        : head->text;
    out->text = text;
    if (head->attrs & hidden_mask) {
        out->flags = WUI_TK_CELL_BLANK | WUI_TK_CELL_WIDE_TAIL;
        return;
    }
    uint16_t flags = (uint16_t)(grid_decor_flags(head->attrs) | WUI_TK_CELL_WIDE);
    if (text <= ' ') {
        flags |= WUI_TK_CELL_BLANK;
    }
    flags |= grid_faint_flag(head->attrs, flags);
    out->flags = (uint16_t)((flags & ~WUI_TK_CELL_WIDE) | WUI_TK_CELL_WIDE_TAIL);
}

static inline struct wsap_vtcore_span grid_cursor_span(
    const struct wsap_vtcore_cell *cells, int32_t cols, int x)
{
    struct wsap_vtcore_span s = { .begin = x, .end = x + 1 };
    if (!cells) {
        return s;
    }
    if (cells[x].width == 2 && x + 1 < cols && cells[x + 1].width == 0) {
        s.end = x + 2;
    } else if (cells[x].width == 0 && x > 0 && cells[x - 1].width == 2) {
        s.begin = x - 1;
    }
    return s;
}

static TERM_NOINLINE void grid_apply_policy_row(
    const wsap_term_grid_entry *f, const struct wsap_vtcore_cell *cells,
    int32_t cols, int32_t row, int32_t c0, int32_t c1,
    wui_tk_grid_cell *out_cells)
{
    int32_t n = c1 - c0;
    if (f->reverse_video) {
        for (int32_t i = 0; i < n; i++) {
            uint32_t fg = out_cells[i].fg;
            out_cells[i].fg = out_cells[i].bg;
            out_cells[i].bg = fg;
        }
    }
    if (f->has_selection) {
        struct wsap_vtcore_span sel = wsap_vtcore_snapshot_row_selection(f->snap, row);
        if (sel.begin < 0) sel.begin = 0;
        if (sel.end > cols) sel.end = cols;
        if (sel.begin < sel.end) {
            int32_t s0 = sel.begin > c0 ? sel.begin : c0;
            int32_t s1 = sel.end < c1 ? sel.end : c1;
            for (int32_t col = s0; col < s1; col++) {
                if (f->selection_fg != 0u) {
                    out_cells[col - c0].fg = f->selection_fg;
                }
                out_cells[col - c0].bg = f->selection_bg;
            }
        }
    }
    if (f->cursor_y == row && f->cursor_x >= 0 && f->cursor_x < cols) {
        bool block = false;
        uint16_t cur_first = 0u;
        uint16_t cur_rest = 0u;
        struct wsap_vtcore_span cur = {0};
        switch (f->cursor_style) {
        case WSAP_VTCORE_CURSOR_BLOCK:
            block = true;
            cur = grid_cursor_span(cells, cols, f->cursor_x);
            break;
        case WSAP_VTCORE_CURSOR_BAR:
            cur_first = WUI_TK_CELL_CURSOR_BAR;
            cur = grid_cursor_span(cells, cols, f->cursor_x);
            break;
        case WSAP_VTCORE_CURSOR_UNDERLINE:
            cur_first = cur_rest = WUI_TK_CELL_CURSOR_UNDERLINE;
            cur = grid_cursor_span(cells, cols, f->cursor_x);
            break;
        default:
            return;
        }
        int32_t k0 = cur.begin > c0 ? cur.begin : c0;
        int32_t k1 = cur.end < c1 ? cur.end : c1;
        for (int32_t col = k0; col < k1; col++) {
            wui_tk_grid_cell *rc = &out_cells[col - c0];
            if (block) {
                rc->fg = rc->bg == f->cursor_color ? f->default_bg : rc->bg;
                rc->bg = f->cursor_color;
            }
            rc->flags |= (col == cur.begin) ? cur_first : cur_rest;
        }
    }
}

static TERM_NOINLINE void grid_fill_blank_row(
    const wsap_term_grid_entry *f, int32_t cols, int32_t row,
    int32_t c0, int32_t c1, wui_tk_grid_cell *out_cells)
{
    int32_t n = c1 - c0;
    for (int32_t i = 0; i < n; i++) {
        out_cells[i] = (wui_tk_grid_cell){
            .fg = f->default_fg,
            .bg = f->default_bg,
            .text = ' ',
            .flags = WUI_TK_CELL_BLANK,
        };
    }
    if (f->reverse_video || f->has_selection || f->cursor_y == row) {
        grid_apply_policy_row(f, NULL, cols, row, c0, c1, out_cells);
    }
}

static wui_tk_grid_line_size grid_line_size(const void *source, int32_t row)
{
    const wsap_term_grid_entry *f = source;
    if (!f || !f->snap) {
        return WUI_TK_LINE_SINGLE;
    }
    switch (wsap_vtcore_snapshot_row_size(f->snap, row)) {
    case WSAP_VTCORE_LINE_DOUBLE_WIDTH:  return WUI_TK_LINE_DOUBLE_WIDTH;
    case WSAP_VTCORE_LINE_DOUBLE_TOP:    return WUI_TK_LINE_DOUBLE_TOP;
    case WSAP_VTCORE_LINE_DOUBLE_BOTTOM: return WUI_TK_LINE_DOUBLE_BOTTOM;
    case WSAP_VTCORE_LINE_SINGLE:
    default:                             return WUI_TK_LINE_SINGLE;
    }
}

static void grid_read_row(const void *source, wui_tk_font_session *fonts,
                          int32_t row, int32_t c0, int32_t c1,
                          wui_tk_grid_cell *out_cells)
{
    const wsap_term_grid_entry *f = source;
    if (!f || !f->snap || !out_cells || c1 <= c0) {
        return;
    }
    int32_t cols = f->cols;
    if (wsap_vtcore_snapshot_row_size(f->snap, row) != WSAP_VTCORE_LINE_SINGLE && cols > 0) {
        cols = cols / 2 > 0 ? cols / 2 : 1;
    }
    if (c0 < 0) c0 = 0;
    if (c1 > cols) c1 = cols;
    if (c0 >= c1) return;

    const struct wsap_vtcore_cell *cells = wsap_vtcore_snapshot_row(f->snap, row);
    if (!cells) {
        grid_fill_blank_row(f, cols, row, c0, c1, out_cells);
        return;
    }

    const struct wsap_vtcore_view *view = wsap_vtcore_snapshot_view(f->snap);
    const uint32_t *palette = (view && view->palette) ? view->palette : s_zero_palette;
    const wsap_vtcore_color *ul = wsap_vtcore_snapshot_row_underline_colors(f->snap, row);
    const uint32_t default_fg = f->default_fg;
    const uint32_t default_bg = f->default_bg;
    const uint16_t hidden_mask = (uint16_t)(WSAP_VTCORE_ATTR_CONCEAL |
                                            (f->blink_on ? 0u : WSAP_VTCORE_ATTR_BLINK));
    const uint16_t wide_special_mask = (uint16_t)(TERM_ATTR_DECOR_BITS |
                                                  WSAP_VTCORE_ATTR_FAINT |
                                                  hidden_mask);
    const uint16_t special_mask = (uint16_t)(wide_special_mask |
                                             WSAP_VTCORE_ATTR_EMOJI |
                                             WSAP_VTCORE_ATTR_TEXT);

    wsap_vtcore_color last_raw_fg = WSAP_VTCORE_COLOR_FG;
    wsap_vtcore_color last_raw_bg = WSAP_VTCORE_COLOR_BG;
    uint32_t last_fg = palette[WSAP_VTCORE_PALETTE_FG];
    uint32_t last_bg = palette[WSAP_VTCORE_PALETTE_BG];
    bool prev_shapeable = false;
    if (c0 > 0) {
        const struct wsap_vtcore_cell *p = &cells[c0 - 1];
        if (p->width != 0 && p->width != 2 && p->text != 0u) {
            uint32_t pt = (p->text & WSAP_VTCORE_TEXT_CLUSTER)
                              ? grid_resolve_cluster(f, fonts, p->text)
                              : p->text;
            prev_shapeable = pt > ' ' && pt < WUI_TK_GRAPHEME_HANDLE_BASE;
        }
        if (prev_shapeable) {
            last_raw_fg = p->fg;
            last_raw_bg = p->bg;
            last_fg = grid_resolve_color(palette, last_raw_fg);
            last_bg = grid_resolve_color(palette, last_raw_bg);
        }
    }

    wui_tk_grid_cell *out = out_cells;
    int32_t col = c0;
    while (col < c1) {
        const struct wsap_vtcore_cell *c = &cells[col];

        if (c->width == 1 && !(c->attrs & special_mask) &&
            c->fg == last_raw_fg && c->bg == last_raw_bg &&
            (c->text - 1u) < WUI_TK_GRAPHEME_HANDLE_BASE - 1u) {
            uint32_t last_text = c->text;
            do {
                uint32_t text = c->text;
                last_text = text;
                *out++ = (wui_tk_grid_cell){
                    .fg = last_fg,
                    .bg = last_bg,
                    .text = text,
                    .style = (uint16_t)(c->attrs & TERM_ATTR_VARIANT_BITS),
                    .flags = text <= ' ' ? WUI_TK_CELL_BLANK : 0u,
                };
                col++;
                if (col >= c1) goto done_cells;
                c = &cells[col];
            } while (c->width == 1 && !(c->attrs & special_mask) &&
                     c->fg == last_raw_fg && c->bg == last_raw_bg &&
                     (c->text - 1u) < WUI_TK_GRAPHEME_HANDLE_BASE - 1u);
            prev_shapeable = last_text > ' ';
        }

        if (c->width != 0 && c->text == 0u) {
            if (c->width == 1) {
                const wui_tk_grid_cell blank = {
                    .fg = default_fg, .bg = default_bg, .text = ' ',
                    .flags = WUI_TK_CELL_BLANK,
                };
                do {
                    *out++ = blank;
                    col++;
                    if (col >= c1) goto done_cells;
                    c = &cells[col];
                } while (c->width == 1 && c->text == 0u);
                prev_shapeable = false;
                continue;
            }
            *out++ = (wui_tk_grid_cell){
                .fg = default_fg, .bg = default_bg, .text = ' ',
                .flags = (uint16_t)((c->width == 2 ? WUI_TK_CELL_WIDE : 0u) |
                                    WUI_TK_CELL_BLANK),
            };
            prev_shapeable = false;
            col++;
            continue;
        }

        bool color_changed = false;
        if (c->fg != last_raw_fg) {
            last_raw_fg = c->fg;
            last_fg = grid_resolve_color(palette, c->fg);
            color_changed = true;
        }
        if (c->bg != last_raw_bg) {
            last_raw_bg = c->bg;
            last_bg = grid_resolve_color(palette, c->bg);
            color_changed = true;
        }

        if (c->width == 1 && !(c->attrs & special_mask) &&
            (c->text - 1u) < WUI_TK_GRAPHEME_HANDLE_BASE - 1u) {
            uint32_t text = c->text;
            bool is_shape = text > ' ';
            *out++ = (wui_tk_grid_cell){
                .fg = last_fg,
                .bg = last_bg,
                .text = text,
                .style = (uint16_t)(c->attrs & TERM_ATTR_VARIANT_BITS),
                .flags = !is_shape
                    ? WUI_TK_CELL_BLANK
                    : (prev_shapeable ? WUI_TK_CELL_SHAPE_BREAK : 0u),
            };
            prev_shapeable = is_shape;
            col++;
            continue;
        }

        if (c->width == 2 && col + 1 < c1 && cells[col + 1].width == 0 &&
            !(c->attrs & wide_special_mask) &&
            !(c->text & WSAP_VTCORE_TEXT_CLUSTER)) {
            do {
                uint32_t text = c->text;
                uint16_t style = (uint16_t)((c->attrs & TERM_ATTR_VARIANT_BITS) |
                                            ((c->attrs & (WSAP_VTCORE_ATTR_EMOJI |
                                                          WSAP_VTCORE_ATTR_TEXT)) << 1) |
                                            WUI_TK_CELL_STYLE_WIDE);
                uint16_t blank = text <= ' ' ? WUI_TK_CELL_BLANK : 0u;
                uint32_t head_fg = last_fg;
                uint32_t head_bg = last_bg;
                const struct wsap_vtcore_cell *tail = &cells[col + 1];
                if (tail->fg != last_raw_fg) {
                    last_raw_fg = tail->fg;
                    last_fg = grid_resolve_color(palette, tail->fg);
                }
                if (tail->bg != last_raw_bg) {
                    last_raw_bg = tail->bg;
                    last_bg = grid_resolve_color(palette, tail->bg);
                }
                out[0] = (wui_tk_grid_cell){
                    .fg = head_fg, .bg = head_bg, .text = text, .style = style,
                    .flags = (uint16_t)(WUI_TK_CELL_WIDE | blank),
                };
                out[1] = (wui_tk_grid_cell){
                    .fg = last_fg, .bg = last_bg, .text = text, .style = style,
                    .flags = (uint16_t)(WUI_TK_CELL_WIDE_TAIL | blank),
                };
                out += 2;
                col += 2;
                if (col >= c1) goto done_cells;
                c = &cells[col];
            } while (col + 1 < c1 && c->width == 2 && cells[col + 1].width == 0 &&
                     !(c->attrs & wide_special_mask) &&
                     c->text != 0u && !(c->text & WSAP_VTCORE_TEXT_CLUSTER) &&
                     c->fg == last_raw_fg && c->bg == last_raw_bg);
            prev_shapeable = false;
            continue;
        }

        if (c->width == 0) {
            uint16_t flags;
            if (col == 0 || cells[col - 1].width != 2) {
                out->text = ' ';
                out->style = grid_cell_style(c);
                if (c->attrs & hidden_mask) {
                    flags = WUI_TK_CELL_BLANK;
                } else {
                    flags = (uint16_t)(grid_decor_flags(c->attrs) | WUI_TK_CELL_BLANK);
                    flags |= grid_faint_flag(c->attrs, flags);
                }
            } else if (col > c0) {
                out->text = out[-1].text;
                out->style = out[-1].style;
                flags = (uint16_t)((out[-1].flags & ~(WUI_TK_CELL_WIDE | WUI_TK_CELL_UL_COLOR)) |
                                   WUI_TK_CELL_WIDE_TAIL);
            } else {
                grid_translate_wide_head_for_tail(f, fonts, &cells[col - 1], hidden_mask, out);
                flags = out->flags;
            }
            uint32_t ul_color = 0u;
            if ((flags & WUI_TK_CELL_UNDERLINE_MASK) && ul && ul[col] != WSAP_VTCORE_COLOR_NONE) {
                ul_color = grid_resolve_color(palette, ul[col]);
                flags |= WUI_TK_CELL_UL_COLOR;
            }
            out->fg = last_fg;
            out->bg = last_bg;
            out->ul = ul_color;
            out->flags = flags;
            prev_shapeable = false;
            out++;
            col++;
            continue;
        }

        uint16_t width_flag = c->width == 2 ? WUI_TK_CELL_WIDE : 0u;
        uint32_t text = (c->text & WSAP_VTCORE_TEXT_CLUSTER)
                            ? grid_resolve_cluster(f, fonts, c->text)
                            : c->text;
        uint16_t style = grid_cell_style(c);
        uint16_t flags;
        if (c->attrs & hidden_mask) {
            flags = (uint16_t)(width_flag | WUI_TK_CELL_BLANK);
        } else {
            flags = (uint16_t)(grid_decor_flags(c->attrs) | width_flag);
            if (text <= ' ') flags |= WUI_TK_CELL_BLANK;
            flags |= grid_faint_flag(c->attrs, flags);
        }
        bool is_shape = text > ' ' && text < WUI_TK_GRAPHEME_HANDLE_BASE && !width_flag;
        if (is_shape && prev_shapeable && color_changed) {
            flags |= WUI_TK_CELL_SHAPE_BREAK;
        }
        uint32_t ul_color = 0u;
        if ((flags & WUI_TK_CELL_UNDERLINE_MASK) && ul && ul[col] != WSAP_VTCORE_COLOR_NONE) {
            ul_color = grid_resolve_color(palette, ul[col]);
            flags |= WUI_TK_CELL_UL_COLOR;
        }
        *out++ = (wui_tk_grid_cell){
            .fg = last_fg,
            .bg = last_bg,
            .text = text,
            .ul = ul_color,
            .style = style,
            .flags = flags,
        };
        prev_shapeable = is_shape;
        col++;
    }

done_cells:
    if (f->reverse_video || f->has_selection || f->cursor_y == row) {
        grid_apply_policy_row(f, cells, cols, row, c0, c1, out_cells);
    }
}

static uint64_t grid_row_key(const void *source, int32_t row)
{
    const wsap_term_grid_entry *f = source;
    if (!f || !f->snap) {
        return 0u;
    }
    uint64_t tk = wsap_vtcore_snapshot_row_key(f->snap, row);
    if (!tk) {
        return 0u;
    }
    bool has_cur = f->cursor_y >= 0 && f->cursor_y == row;
    if (!f->has_selection && !has_cur) {
        return tk;
    }
    struct wsap_vtcore_span sel = {0};
    bool has_sel = false;
    if (f->has_selection) {
        int max_cols = f->cols;
        if (wsap_vtcore_snapshot_row_size(f->snap, row) != WSAP_VTCORE_LINE_SINGLE &&
            max_cols > 0) {
            max_cols = max_cols / 2 > 0 ? max_cols / 2 : 1;
        }
        sel = wsap_vtcore_snapshot_row_selection(f->snap, row);
        if (sel.begin < 0) sel.begin = 0;
        if (sel.end > max_cols) sel.end = max_cols;
        has_sel = sel.end > sel.begin;
    }
    if (!has_sel && !has_cur) {
        return tk;
    }
    uint64_t h = wui_tk_hash64_finish(tk ^ WUI_TK_HASH64_BASIS);
    if (has_sel) {
        h = wui_tk_hash64_finish(h ^ TERM_ROW_KEY_SELECTION ^
                                 ((uint64_t)(uint32_t)sel.begin << 32 | (uint32_t)sel.end));
    }
    if (has_cur) {
        h = wui_tk_hash64_finish(h ^ TERM_ROW_KEY_CURSOR ^
                                 ((uint64_t)(uint32_t)f->cursor_x << 32 |
                                  (uint32_t)f->cursor_style));
    }
    return h ? h : 1u;
}

static const wui_tk_grid_ops TERM_GRID_OPS = {
    .read_row = grid_read_row,
    .line_size = grid_line_size,
    .row_key = grid_row_key,
};

static uint32_t blend_over_opaque(wui_tk_color src, uint32_t dst_argb)
{
    uint32_t a = src.a;
    if (a == 255u) {
        return wui_tk_color_to_argb32(src);
    }
    if (a == 0u) {
        return dst_argb;
    }
    uint32_t inv = 255u - a;
    uint32_t dr = (dst_argb >> 16) & 0xFFu;
    uint32_t dg = (dst_argb >> 8) & 0xFFu;
    uint32_t db = dst_argb & 0xFFu;
    uint32_t r = (src.r * a + dr * inv + 127u) / 255u;
    uint32_t g = (src.g * a + dg * inv + 127u) / 255u;
    uint32_t b = (src.b * a + db * inv + 127u) / 255u;
    return 0xFF000000u | (r << 16) | (g << 8) | b;
}

static void clear_hover_link(wsap_terminal_view *view);

static bool layout_term_scrollbar(wsap_terminal_view *view, int rows)
{
    wui_tk_rect2i bounds = { 0, 0, view->widget.bounds.width, view->widget.bounds.height };
    struct wsap_vtcore_scrollback sb = wsap_vtcore_scrollback(view->term->core);
    if (wsap_term_mouse_reporting(view->term)) sb.total = 0;
    /* History offsets count up from the live screen. Only the terminal margin
     * should accept clicks on the track. */
    wsap_scrollbar *bar = &view->scrollbar;
    bool changed = wsap_scrollbar_layout(bar, &view->widget, bounds, false, rows,
                                         (double)rows + sb.total, sb.total - sb.offset);
    if (bar->track.width > view->pad_x) {
        bar->track.x += bar->track.width - view->pad_x;
        bar->track.width = view->pad_x;
    }
    return changed;
}

static void term_paint(const wui_tk_widget *widget, wui_tk_paint_context *paint)
{
    wsap_terminal_view *view = WUI_TK_CONTAINER_OF((wui_tk_widget *)widget,
                                                   wsap_terminal_view, widget);
    const wsap_theme *th = view->theme ? view->theme : wsap_theme_at(0);
    wui_tk_rect2i bounds = wui_tk_paint_bounds(paint);

    if (!view->term || bounds.width <= 0 || bounds.height <= 0 ||
        view->cell_w <= 0 || view->cell_h <= 0) {
        wui_tk_paint_rect(paint, bounds, th->panel);
        return;
    }
    const struct wsap_vtcore_snapshot *snap = wsap_term_snapshot(view->term);
    if (!snap) {
        wui_tk_paint_rect(paint, bounds, th->panel);
        return;
    }
    const struct wsap_vtcore_view *v = wsap_vtcore_snapshot_view(snap);
    if (!v || v->size.x <= 0 || v->size.y <= 0) {
        wui_tk_paint_rect(paint, bounds, th->panel);
        return;
    }

    term_search_refresh(view, false, v);
    if (view->hover_link_valid && !view->link_pressed &&
        (view->hover_link_version != v->version || view->hover_link_offset != v->scroll_offset)) {
        clear_hover_link(view);
    }

    int cw = view->cell_w;
    int ch = view->cell_h;
    int pad_x = view->pad_x;
    int pad_y = view->pad_y;
    float scale = view->mono.scale;
    int stroke = wui_tk_px(scale, 1);
    int thick = wui_tk_px(scale, 2);
    bool use_grid_slot = view->grid_enabled && view->grid_metrics_valid &&
                         view->grid_slot != WSAP_TERM_GRID_SLOT_NONE &&
                         cw > 0 && ch > 0;
    bool active = wsap_caret_active(&view->caret, widget);

    wui_tk_paint_push_clip(paint, bounds);

    int max_rows = (bounds.height - pad_y) / ch + 1;
    if (max_rows > v->size.y) {
        max_rows = v->size.y;
    }

    if (use_grid_slot) {
        wui_tk_color bg_color = (v->palette && v->palette[WSAP_VTCORE_PALETTE_BG] != 0u)
            ? wui_tk_color_from_argb32(v->palette[WSAP_VTCORE_PALETTE_BG] | 0xFF000000u)
            : th->panel;
        view->last_margin_bg = wui_tk_color_to_argb32(bg_color);
        int slot_x = pad_x;
        int slot_y = pad_y;
        int slot_w = wui_tk_min_i32(v->size.x * cw, bounds.width - slot_x);
        int slot_h = wui_tk_min_i32(v->size.y * ch, bounds.height - slot_y);
        if (slot_w <= 0 || slot_h <= 0) {
            wui_tk_paint_rect(paint, bounds, bg_color);
            wui_tk_paint_pop_clip(paint);
            return;
        }
        int slot_x1 = slot_x + slot_w;
        int slot_y1 = slot_y + slot_h;
        /* Paint only margin strips around the grid slot so the UI pass never
         * covers the embedded grid with an opaque panel rectangle. */
        if (slot_y > 0) {
            wui_tk_paint_rect(paint, (wui_tk_rect2i){ 0, 0, bounds.width, slot_y }, bg_color);
        }
        if (slot_y1 < bounds.height) {
            wui_tk_paint_rect(paint, (wui_tk_rect2i){ 0, slot_y1, bounds.width, bounds.height - slot_y1 }, bg_color);
        }
        if (slot_x > 0) {
            wui_tk_paint_rect(paint, (wui_tk_rect2i){ 0, slot_y, slot_x, slot_h }, bg_color);
        }
        if (slot_x1 < bounds.width) {
            wui_tk_paint_rect(paint, (wui_tk_rect2i){ slot_x1, slot_y, bounds.width - slot_x1, slot_h }, bg_color);
        }
        wui_tk_scene_add_grid_slot_px(
            paint->scene,
            (wui_tk_rect2i){ slot_x, slot_y, slot_w, slot_h },
            view->grid_slot);
    } else {
        wui_tk_paint_rect(paint, bounds, th->panel);
        wui_tk_font_text_style mono_fonts[4] = {
            wsap_mono_font(&view->mono, &view->widget, view->font_size_px, false, false),
            wsap_mono_font(&view->mono, &view->widget, view->font_size_px, true, false),
            wsap_mono_font(&view->mono, &view->widget, view->font_size_px, false, true),
            wsap_mono_font(&view->mono, &view->widget, view->font_size_px, true, true),
        };

        if (term_render_cache_prepare(view, snap, v, th)) {
            struct wsap_term_render_cache *rc = view->render_cache;
            for (int y = 0; y < max_rows; y++) {
                uint64_t key = wsap_vtcore_snapshot_row_key(snap, y);
                struct wsap_vtcore_span sel = wsap_vtcore_snapshot_row_selection(snap, y);
                int32_t sel_begin = (sel.end > sel.begin) ? sel.begin : 0;
                int32_t sel_end = (sel.end > sel.begin) ? sel.end : 0;
                struct term_row_cache *entry = &rc->row_entries[y];
                if (entry->valid && key != 0u &&
                    entry->row_key == key &&
                    entry->sel_begin == sel_begin &&
                    entry->sel_end == sel_end) {
                    view->render_cache_hits++;
                } else {
                    view->render_cache_misses++;
                    if (!term_row_cache_build(view, rc, snap, v, th, y,
                                              key, sel_begin, sel_end, entry)) {
                        continue;
                    }
                }
                term_row_cache_replay(view, paint, entry, pad_y + y * ch,
                                      cw, ch, scale, stroke, thick, mono_fonts);
            }
        }
    }

    /* Highlight visible search matches using binary search over descending hist_row. */
    if (view->search_match_count > 0u && view->search_matches && max_rows > 0) {
        int max_hr = v->scroll_offset + (v->size.y - 1);
        int min_hr = max_hr - (max_rows - 1);

        size_t lo = 0u;
        size_t hi = view->search_match_count;
        while (lo < hi) {
            size_t mid = lo + (hi - lo) / 2u;
            const struct wsap_term_match *m = &view->search_matches[mid];
            int end_hr = (m->end_hist_row <= m->hist_row) ? m->end_hist_row : m->hist_row;
            if (end_hr > max_hr) {
                lo = mid + 1u;
            } else {
                hi = mid;
            }
        }

        for (size_t mi = lo; mi < view->search_match_count; mi++) {
            const struct wsap_term_match *m = &view->search_matches[mi];
            if (m->hist_row < min_hr) {
                break;
            }
            bool is_current = (mi == view->search_current);
            int end_hr = (m->end_hist_row <= m->hist_row) ? m->end_hist_row : m->hist_row;
            int hr_start = m->hist_row < max_hr ? m->hist_row : max_hr;
            int hr_stop = end_hr > min_hr ? end_hr : min_hr;
            for (int hr = hr_start; hr >= hr_stop; hr--) {
                int vy = max_hr - hr;
                int sc = (hr == m->hist_row) ? m->start_col : 0;
                int ec = (hr == end_hr) ? m->end_col : v->size.x;
                if (ec <= sc) {
                    continue;
                }
                int x0 = col_to_x(view, sc);
                int x1 = col_to_x(view, ec);
                wui_tk_rect2i mr = { x0, pad_y + vy * ch, x1 - x0, ch };
                wui_tk_paint_rect(paint, mr, is_current ? th->find_active : th->find_match);
                if (is_current) {
                    wui_tk_paint_rect_stroke(paint, mr, stroke, th->accent);
                }
            }
        }
    }

    /* Link offsets are continuous across the grid's soft-wrapped rows. */
    if (view->hover_link_valid && v->size.x > 0) {
        size_t cols = (size_t)v->size.x;
        size_t end = view->hover_link.end;
        for (size_t at = view->hover_link.start; at < end && at / cols < (size_t)max_rows;) {
            size_t count = cols - at % cols;
            if (count > end - at) count = end - at;
            int ux0 = col_to_x(view, (int)(at % cols));
            int ux1 = col_to_x(view, (int)(at % cols + count));
            int uy = pad_y + ((int)(at / cols) + 1) * ch - thick;
            wui_tk_paint_rect(paint, (wui_tk_rect2i){ ux0, uy, ux1 - ux0, stroke }, th->accent);
            at += count;
        }
    }

    /* Draw vi-mode or live terminal cursor. In grid-slot mode the focused
     * cursor is rasterized inside the grid row callback itself. */
    if (view->term->vi_mode) {
        int vx = view->term->vi_col;
        int vy = view->term->vi_row;
        if (vx >= 0 && vx < v->size.x && vy >= 0 && vy < max_rows) {
            int cx0 = col_to_x(view, vx);
            wui_tk_rect2i cr = { cx0, pad_y + vy * ch, col_to_x(view, vx + 1) - cx0, ch };
            wui_tk_paint_rect_stroke(paint, cr, thick, th->accent);
        }
        const char *mode_lbl = view->term->vi_visual == 2
            ? "-- VISUAL LINE --"
            : (view->term->vi_visual == 1 ? "-- VISUAL --" : "-- VI --");
        int pill_w = wui_tk_px(scale, (int)strlen(mode_lbl) * 7 + 16);
        int pill_h = ch + 2 * stroke;
        int radius = wui_tk_px(scale, 4);
        wui_tk_rect2i pill = { bounds.width - pill_w - pad_x, bounds.height - pill_h - pad_y,
                               pill_w, pill_h };
        wui_tk_scene_add_rounded_rect_px(paint->scene, pill, radius, th->elevated);
        wui_tk_scene_add_rounded_rect_stroke_px(paint->scene, pill, radius, stroke, th->accent);
        wui_tk_rect2i label = { pill.x + pad_x, pill.y + stroke, pill_w - 2 * pad_x, ch };
        wsap_mono_paint(paint, label, wui_tk_cstr(mode_lbl), th->accent, view->fonts,
                        wsap_mono_font(&view->mono, &view->widget, 11, true, false), cw);
    } else if ((!use_grid_slot || !active) &&
               v->scroll_offset == 0 && v->cursor.visible &&
               (!active || !v->cursor.blink || !view->caret.off)) {
        int cx = v->cursor.pos.x;
        int cy = v->cursor.pos.y;
        if (cx >= 0 && cx < v->size.x && cy >= 0 && cy < max_rows) {
            int cx0 = col_to_x(view, cx);
            wui_tk_rect2i cr = { cx0, pad_y + cy * ch, col_to_x(view, cx + 1) - cx0, ch };
            wui_tk_color cc = wui_tk_color_scale_alpha(th->caret, 0.85f);
            if (!active) {
                wui_tk_paint_rect_stroke(paint, cr, stroke, cc);
            } else switch (v->cursor.style) {
            case WSAP_VTCORE_CURSOR_BAR:
                cr.width = thick;
                wui_tk_paint_rect(paint, cr, cc);
                break;
            case WSAP_VTCORE_CURSOR_UNDERLINE:
                cr.y += ch - thick;
                cr.height = thick;
                wui_tk_paint_rect(paint, cr, cc);
                break;
            default:
                wui_tk_paint_rect(paint, cr, wui_tk_color_scale_alpha(th->caret, 0.55f));
                break;
            }
        }
    }

    layout_term_scrollbar(view, v->size.y);
    wsap_scrollbar_paint_thumb(&view->scrollbar, paint, th);

    if (view->search_open || view->search_closing) {
        paint_search_bar(view, paint, bounds, th, cw, ch);
    }

    if (view->term->exited) {
        wui_tk_rect2i badge = { pad_x, bounds.height - ch - wui_tk_px(scale, 4), bounds.width - 2 * pad_x, ch };
        wui_tk_paint_rect(paint, badge, wui_tk_color_scale_alpha(th->surface, 0.9f));
        char msg[128];
        int mn = snprintf(msg, sizeof(msg), "[Process exited with status %d]",
                          view->term->exit_status);
        if (mn > 0) {
            wsap_mono_paint(paint, badge, wui_tk_str_from(msg, (size_t)mn), th->fg_muted,
                            view->fonts, wsap_mono_font(&view->mono, &view->widget, view->font_size_px, false, false), cw);
        }
    }

    if (view->has_split_state) {
        if (view->is_active_pane) {
            wui_tk_paint_rect(paint, (wui_tk_rect2i){ 0, 0, bounds.width, thick },
                              wui_tk_color_scale_alpha(th->accent, 0.85f));
        } else {
            wui_tk_paint_rect(paint, (wui_tk_rect2i){ 0, 0, bounds.width, bounds.height },
                              wui_tk_color_scale_alpha(th->panel, 0.30f));
        }
    }

    wui_tk_paint_pop_clip(paint);
}

static void term_layout(wui_tk_widget *widget, wui_tk_rect2i bounds)
{
    (void)bounds;
    wsap_terminal_view *view = WUI_TK_CONTAINER_OF(widget, wsap_terminal_view, widget);
    wsap_terminal_view_sync_size(view);
}

static bool same_osc_link(const struct wsap_term *term, const struct wsap_vtcore_snapshot *snap,
                          size_t cols, size_t at, const char *target)
{
    int x = (int)(at % cols), y = (int)(at / cols);
    const struct wsap_vtcore_cell *cells = wsap_vtcore_snapshot_row(snap, y);
    if (!cells || !(cells[x].attrs & WSAP_VTCORE_ATTR_LINK)) return false;
    char *url = wsap_term_link_at(term, x, y);
    bool same = url && !strcmp(url, target);
    free(url);
    return same;
}

static bool detect_link_at(wsap_terminal_view *view, int col, int row, wsap_terminal_link *link)
{
    const struct wsap_vtcore_snapshot *snap = wsap_term_snapshot(view->term);
    const struct wsap_vtcore_view *v = snap ? wsap_vtcore_snapshot_view(snap) : NULL;
    if (!v || col < 0 || row < 0 || col >= v->size.x || row >= v->size.y) return false;
    const struct wsap_vtcore_cell *cells = wsap_vtcore_snapshot_row(snap, row);
    if (!cells || (cells[col].attrs & WSAP_VTCORE_ATTR_CONCEAL)) return false;
    size_t cols = (size_t)v->size.x;
    int first = row, last = row;
    while (first && wsap_vtcore_snapshot_row_wrapped(snap, first - 1)) first--;
    while (last + 1 < v->size.y && wsap_vtcore_snapshot_row_wrapped(snap, last)) last++;

    if (cells[col].attrs & WSAP_VTCORE_ATTR_LINK) {
        char *url = wsap_term_link_at(view->term, col, row);
        bool found = wsap_terminal_link_parse(view->term, view->project, url, 0, true, link);
        if (found) {
            link->start = (size_t)row * cols + (size_t)col;
            link->end = link->start + 1;
            while (link->start > (size_t)first * cols &&
                   same_osc_link(view->term, snap, cols, link->start - 1, url)) link->start--;
            while (link->end < (size_t)(last + 1) * cols &&
                   same_osc_link(view->term, snap, cols, link->end, url)) link->end++;
        }
        free(url);
        return found;
    }

    /* Reconstitute one logical line, retaining a UTF-8 byte -> grid cell map.
     * Hard newlines break links. Never activate a truncated destination. */
    char buf[8192];
    uint32_t cell[sizeof(buf)];
    size_t len = 0, pos = SIZE_MAX;
    for (int y = first; y <= last; ++y) {
        cells = wsap_vtcore_snapshot_row(snap, y);
        if (!cells) return false;
        for (int x = 0; x < v->size.x; ++x) {
            const struct wsap_vtcore_cell *c = &cells[x];
            if (!c->width || (c->attrs & WSAP_VTCORE_ATTR_WRAP_PAD)) continue;
            if (len + 5 > sizeof(buf)) return false;
            if (y == row && col >= x && col < x + c->width) pos = len;
            size_t n;
            if (c->attrs & (WSAP_VTCORE_ATTR_LINK | WSAP_VTCORE_ATTR_CONCEAL)) {
                buf[len] = ' ';
                n = 1;
            } else {
                size_t cap = sizeof(buf) - len - 1;
                if ((c->text & WSAP_VTCORE_TEXT_CLUSTER) &&
                    cap < WSAP_VTCORE_GRAPHEME_MAX_LEN * 4u)
                    return false;
                n = cell_to_utf8(snap, c, buf + len, cap);
            }
            for (size_t i = 0; i < n; ++i) cell[len++] = (uint32_t)((size_t)y * cols + (size_t)x);
        }
    }
    buf[len] = '\0';
    if (pos >= len || !wsap_terminal_link_parse(view->term, view->project, buf, pos, false, link))
        return false;
    link->start = cell[link->start];
    size_t end = cell[link->end - 1];
    cells = wsap_vtcore_snapshot_row(snap, (int)(end / cols));
    if (!cells) return false;
    link->end = end + cells[end % cols].width;
    return true;
}

static void search_query_backspace(wsap_terminal_view *view)
{
    if (view->search_query_len == 0u) {
        return;
    }
    size_t i = view->search_selected ? 0u : view->search_query_len - 1u;
    view->search_selected = false;
    while (i > 0u && (((unsigned char)view->search_query[i]) & 0xC0u) == 0x80u) {
        i--;
    }
    view->search_query[i] = '\0';
    view->search_query_len = i;
    term_search_refresh(view, true, NULL);
}

static void search_query_append(wsap_terminal_view *view, const char *utf8, size_t len)
{
    if (!utf8 || len == 0u) {
        return;
    }
    size_t start = view->search_selected ? 0u : view->search_query_len;
    size_t avail = sizeof(view->search_query) - 1u - start;
    size_t wrote = 0u;
    while (wrote < len && wrote < avail && utf8[wrote] != '\r' && utf8[wrote] != '\n' &&
           utf8[wrote] != '\0') wrote++;
    while (wrote && wrote < len && ((unsigned char)utf8[wrote] & 0xc0u) == 0x80u) --wrote;
    if (!wrote) return;
    memmove(view->search_query + start, utf8, wrote);
    view->search_selected = false;
    view->search_query_len = start + wrote;
    view->search_query[view->search_query_len] = '\0';
    term_search_refresh(view, true, NULL);
}

static bool same_link(const wsap_terminal_link *a, const wsap_terminal_link *b)
{
    return a->start == b->start && a->end == b->end && a->line == b->line &&
           a->col == b->col && a->is_url == b->is_url && !strcmp(a->target, b->target);
}

static void clear_hover_link(wsap_terminal_view *view)
{
    view->link_pressed = false;
    if (!view->hover_link_valid) return;
    view->hover_link_valid = false;
    wui_tk_widget_set_tooltip(&view->widget, NULL);
    wui_tk_widget_invalidate_flags(&view->widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
}

static bool update_hover_link(wsap_terminal_view *view, int col, int row, bool motion)
{
    const struct wsap_vtcore_snapshot *snap = wsap_term_snapshot(view->term);
    const struct wsap_vtcore_view *v = snap ? wsap_vtcore_snapshot_view(snap) : NULL;
    if (!v || col < 0 || row < 0 || col >= v->size.x || row >= v->size.y) {
        clear_hover_link(view);
        return false;
    }
    /* Don't repeat path lookups for every pixel of motion over the same
     * destination. Press and release always resolve the current contents. */
    size_t pos = (size_t)row * (size_t)v->size.x + (size_t)col;
    if (motion && view->hover_link_valid && view->hover_link_version == v->version &&
        view->hover_link_offset == v->scroll_offset && pos >= view->hover_link.start &&
        pos < view->hover_link.end) return true;
    view->hover_link_version = v->version;
    view->hover_link_offset = v->scroll_offset;
    wsap_terminal_link link;
    if (!detect_link_at(view, col, row, &link)) {
        clear_hover_link(view);
        return false;
    }
    if (view->hover_link_valid && same_link(&view->hover_link, &link)) return true;
    view->hover_link_valid = true;
    view->hover_link = link;
    char tip[sizeof(link.target) + 32];
    if (link.col) snprintf(tip, sizeof(tip), "%s:%u:%u", link.target, link.line, link.col);
    else if (link.line) snprintf(tip, sizeof(tip), "%s:%u", link.target, link.line);
    else snprintf(tip, sizeof(tip), "%s", link.target);
    wui_tk_widget_set_tooltip(&view->widget, tip);
    wui_tk_widget_invalidate_flags(&view->widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
    return true;
}

static int selection_scroll(const wsap_terminal_view *view, int y)
{
    int ch = wui_tk_max_i32(1, view->cell_h);
    int64_t top = (int64_t)view->widget.bounds.y + view->pad_y;
    int64_t bottom = top + (int64_t)wui_tk_max_i32(1, view->term->rows) * ch;
    if (y >= top && y < bottom) return 0;
    int64_t distance = y < top ? top - y : y - bottom + 1;
    int lines = wui_tk_min_i32(3, 1 + (int)(distance / (ch * 2)));
    return y < top ? lines : -lines;
}

static void extend_selection(wsap_terminal_view *view, int row, int scroll, uint64_t now_ms)
{
    if (!view->sel_drag_started) {
        if (!scroll && view->sel_last_col == view->sel_anchor_col && row == view->sel_anchor_row &&
            view->sel_last_right_half == view->sel_anchor_right_half) return;
        clear_hover_link(view);
        wsap_term_select_start(view->term, view->sel_anchor_col, view->sel_anchor_row,
                               view->sel_anchor_right_half, WSAP_VTCORE_SELECT_CELL);
        view->sel_drag_started = true;
    }
    if (scroll) {
        wsap_term_scroll_lines(view->term, scroll);
        row = scroll > 0 ? 0 : wui_tk_max_i32(0, view->term->rows - 1);
        view->next_autoscroll_ms = now_ms + TERM_AUTOSCROLL_MS;
    }
    wsap_term_select_extend(view->term, view->sel_last_col, row, view->sel_last_right_half);
    wui_tk_widget_invalidate_flags(&view->widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
}

static void end_selection(wsap_terminal_view *view)
{
    if (view->selecting) wui_tk_widget_release_pointer(&view->widget);
    view->selecting = view->sel_drag_started = view->link_pressed = false;
    view->next_autoscroll_ms = 0;
}

static enum wsap_vtcore_mouse_button map_mouse_btn(uint32_t btn)
{
    switch (btn) {
    case WUI_TK_POINTER_BUTTON_PRIMARY:   return WSAP_VTCORE_MOUSE_BUTTON_PRIMARY;
    case WUI_TK_POINTER_BUTTON_SECONDARY: return WSAP_VTCORE_MOUSE_BUTTON_SECONDARY;
    case WUI_TK_POINTER_BUTTON_MIDDLE:    return WSAP_VTCORE_MOUSE_BUTTON_MIDDLE;
    default:                              return WSAP_VTCORE_MOUSE_BUTTON_NONE;
    }
}

static void send_scroll_reports(struct wsap_term *term,
                                const struct wsap_vtcore_mouse_event *mev, int steps)
{
    int count = abs(wui_tk_clamp_i32(steps, -TERM_MAX_SCROLL_REPORTS, TERM_MAX_SCROLL_REPORTS));
    for (int i = 0; i < count; i++) {
        (void)wsap_term_send_mouse(term, mev);
    }
}

static bool term_scrollbar_event(wsap_terminal_view *view, const wui_tk_ui_event *ev)
{
    wui_tk_widget *widget = &view->widget;
    wsap_scrollbar *bar = &view->scrollbar;
    if (bar->track.width && wsap_term_mouse_reporting(view->term)) {
        bool dragging = bar->dragging;
        wsap_scrollbar_reset(bar, widget);
        wui_tk_widget_invalidate_flags(widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
        return dragging && ev->kind == WUI_TK_EVENT_POINTER;
    }
    if (!bar->dragging) {
        if (ev->kind != WUI_TK_EVENT_POINTER || ev->data.pointer.kind == WUI_TK_POINTER_SCROLL ||
            view->selecting) return false;
        wui_tk_vec2i pos = wui_tk_widget_to_local(widget, ev->data.pointer.pos);
        if (!bar->hover && !wui_tk_rect2i_contains(bar->track, pos)) return false;
        if (view->search_open && wui_tk_rect2i_contains(view->search_bar_rect, pos)) {
            if (bar->hover) {
                bar->hover = false;
                wui_tk_widget_invalidate_flags(widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
            }
            return false;
        }
    }
    struct wsap_vtcore_scrollback sb = wsap_vtcore_scrollback(view->term->core);
    double offset = sb.total - sb.offset;
    if (!wsap_scrollbar_event(bar, widget, ev, &offset)) return false;
    if (ev->data.pointer.kind == WUI_TK_POINTER_PRESS) wui_tk_widget_focus(widget);
    int delta = sb.total - sb.offset - (int)round(offset);
    if (delta) {
        wsap_term_scroll_lines(view->term, delta);
        view->scroll_remainder.y = 0;
    }
    clear_hover_link(view);
    return true;
}

static bool term_event(wui_tk_widget *widget, const wui_tk_ui_event *ev)
{
    wsap_terminal_view *view = WUI_TK_CONTAINER_OF(widget, wsap_terminal_view, widget);
    if (!view->term || !ev) {
        return false;
    }

    if (term_scrollbar_event(view, ev)) return true;
    int ch = view->cell_h;
    switch (ev->kind) {
    case WUI_TK_EVENT_CAPTURE_LOST:
        end_selection(view);
        return false;
    case WUI_TK_EVENT_FOCUS_IN:
    case WUI_TK_EVENT_FOCUS_OUT:
    case WUI_TK_EVENT_WINDOW_FOCUS:
        wsap_caret_focus(&view->caret, widget, ev);
        return false;
    case WUI_TK_EVENT_POINTER: {
        if (ch <= 0) return false;
        const wui_tk_pointer_event *p = &ev->data.pointer;
        int x = p->pos.x - widget->bounds.x;
        int rel_x = x - view->pad_x;
        int rel_y = p->pos.y - widget->bounds.y - view->pad_y;
        int col = x_to_col(view, x);
        int row = rel_y >= 0 ? (rel_y / ch) : 0;
        bool right_half = x - col_to_x(view, col) >= col_to_x(view, col + 1) - x;
        bool shift = (p->mods & WUI_TK_UI_MOD_SHIFT) != 0u;
        int link_col = rel_x >= 0 && rel_y >= 0 && x < col_to_x(view, view->term->cols) ? col : -1;
        bool app_mouse = !shift && wsap_term_mouse_reporting(view->term);
        uint32_t vt_mods = p->mods & (WSAP_VTCORE_MOD_SHIFT | WSAP_VTCORE_MOD_ALT |
                                      WSAP_VTCORE_MOD_CTRL | WSAP_VTCORE_MOD_SUPER);

        if (p->kind == WUI_TK_POINTER_LEAVE) {
            bool dirty = view->search_hover_btn != 0;
            clear_hover_link(view);
            view->search_hover_btn = 0;
            if (dirty) {
                wui_tk_widget_invalidate_flags(widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
            }
            return false;
        }
        if (p->kind == WUI_TK_POINTER_SCROLL) {
            if (view->scroll_reports_mouse != app_mouse) {
                view->scroll_reports_mouse = app_mouse;
                view->scroll_remainder = (wui_tk_vec2f){0};
            }
            float cw = view->mono.advance;
            float step = p->notches && !app_mouse ? TERM_WHEEL_LINES : 1.0f;
            wui_tk_vec2f delta = wui_tk_scroll_delta_px(p, wui_tk_vec2f_make(cw, (float)ch * step));
            if (delta.y == 0.0f && (!app_mouse || delta.x == 0.0f)) {
                return false;
            }
            /* Scrollback offsets and wheel reports count upward. */
            int rows = wui_tk_scroll_accumulate_steps(&view->scroll_remainder.y, -delta.y, (float)ch);
            if (app_mouse) {
                int cols = cw > 0.0f
                    ? wui_tk_scroll_accumulate_steps(&view->scroll_remainder.x, delta.x, cw)
                    : 0;
                struct wsap_vtcore_mouse_event mev = {
                    .kind = WSAP_VTCORE_MOUSE_SCROLL,
                    .pos = { col, row },
                    .pixel = { rel_x, rel_y },
                    .mods = vt_mods,
                };
                if (cols) {
                    mev.button = cols > 0 ? WSAP_VTCORE_MOUSE_WHEEL_RIGHT : WSAP_VTCORE_MOUSE_WHEEL_LEFT;
                    send_scroll_reports(view->term, &mev, cols);
                }
                if (rows) {
                    mev.button = rows > 0 ? WSAP_VTCORE_MOUSE_WHEEL_UP : WSAP_VTCORE_MOUSE_WHEEL_DOWN;
                    send_scroll_reports(view->term, &mev, rows);
                }
                return true;
            }
            if (rows) {
                wsap_term_scroll_lines(view->term, rows);
                clear_hover_link(view);
                wui_tk_widget_invalidate_flags(widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
            }
            if (view->scroll_remainder.y != 0.0f) {
                struct wsap_vtcore_scrollback sb = wsap_vtcore_scrollback(view->term->core);
                (void)wui_tk_scroll_clamp(sb.offset, sb.total, &view->scroll_remainder.y);
            }
            return true;
        }
        if (p->kind == WUI_TK_POINTER_PRESS) {
            wui_tk_widget_focus(widget);
            wui_tk_vec2i local_pos = { p->pos.x - widget->bounds.x, p->pos.y - widget->bounds.y };
            if (view->search_open && p->button == WUI_TK_POINTER_BUTTON_PRIMARY &&
                wui_tk_rect2i_contains(view->search_bar_rect, local_pos)) {
                if (wui_tk_rect2i_contains(view->search_prev_rect, local_pos)) {
                    wsap_terminal_view_search_step(view, -1);
                } else if (wui_tk_rect2i_contains(view->search_next_rect, local_pos)) {
                    wsap_terminal_view_search_step(view, 1);
                } else if (wui_tk_rect2i_contains(view->search_close_rect, local_pos)) {
                    wsap_terminal_view_set_search_open(view, false);
                } else if (view->search_selected) {
                    view->search_selected = false;
                    wui_tk_widget_invalidate_flags(widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
                }
                return true;
            }
            /* Recognized links get the click even in mouse-reporting TUIs.
             * Shift always allows selection and other clicks go to the app. */
            view->link_pressed = p->button == WUI_TK_POINTER_BUTTON_PRIMARY && !shift &&
                !(p->mods & WUI_TK_UI_MOD_ALT) && update_hover_link(view, link_col, row, false);
            if (app_mouse && !view->link_pressed) {
                struct wsap_vtcore_mouse_event mev = {
                    .kind = WSAP_VTCORE_MOUSE_PRESS,
                    .button = map_mouse_btn(p->button),
                    .pos = { col, row },
                    .pixel = { rel_x, rel_y },
                    .mods = vt_mods,
                };
                if (mev.button != WSAP_VTCORE_MOUSE_BUTTON_NONE) {
                    (void)wsap_term_send_mouse(view->term, &mev);
                    return true;
                }
            }
            if (p->button == WUI_TK_POINTER_BUTTON_SECONDARY) {
                if (view->on_context_menu) {
                    view->on_context_menu(view->cb_ud, view, p->pos);
                    return true;
                }
                return false;
            }
            if (p->button == WUI_TK_POINTER_BUTTON_MIDDLE) {
                return wsap_terminal_view_request_paste(view, true);
            }
            if (p->button == WUI_TK_POINTER_BUTTON_PRIMARY) {
                uint64_t dt = ev->time_ms >= view->last_click_ms
                    ? (ev->time_ms - view->last_click_ms) : 1000u;
                int threshold = wui_tk_px(view->mono.scale, 6);
                if (dt <= 450u &&
                    abs(p->pos.x - view->last_click_pos.x) < threshold &&
                    abs(p->pos.y - view->last_click_pos.y) < threshold) {
                    view->click_count++;
                } else {
                    view->click_count = 1;
                }
                view->last_click_ms = ev->time_ms;
                view->last_click_pos = p->pos;

                view->selecting = true;
                view->sel_anchor_col = col;
                view->sel_anchor_row = row;
                view->sel_anchor_right_half = right_half;
                view->sel_last_pos = p->pos;
                view->sel_last_col = col;
                view->sel_last_right_half = right_half;
                view->next_autoscroll_ms = ev->time_ms + TERM_AUTOSCROLL_MS;
                wui_tk_widget_capture_pointer(widget);

                if (view->click_count >= 3) {
                    view->sel_drag_started = true;
                    wsap_term_select_start(view->term, col, row, right_half,
                                           WSAP_VTCORE_SELECT_LINE);
                } else if (view->click_count == 2) {
                    view->sel_drag_started = true;
                    wsap_term_select_start(view->term, col, row, right_half,
                                           WSAP_VTCORE_SELECT_WORD);
                } else if (shift && view->term->has_selection) {
                    view->sel_drag_started = true;
                    wsap_term_select_extend(view->term, col, row, right_half);
                } else {
                    view->sel_drag_started = false;
                    wsap_term_clear_selection(view->term);
                }
                wui_tk_widget_invalidate_flags(widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
                return true;
            }
            return false;
        }
        bool release = p->kind == WUI_TK_POINTER_RELEASE && p->button == WUI_TK_POINTER_BUTTON_PRIMARY;
        if (view->selecting && (p->kind == WUI_TK_POINTER_MOTION ||
                                (release && !wui_tk_vec2i_eq(p->pos, view->sel_last_pos)))) {
            view->sel_last_pos = p->pos;
            view->sel_last_col = col;
            view->sel_last_right_half = right_half;
            extend_selection(view, row, selection_scroll(view, p->pos.y), ev->time_ms);
            if (!release) return true;
        }
        if (p->kind == WUI_TK_POINTER_MOTION) {
            wui_tk_vec2i local_pos = { p->pos.x - widget->bounds.x, p->pos.y - widget->bounds.y };
            if (view->search_open) {
                int hb = 0;
                if (wui_tk_rect2i_contains(view->search_prev_rect, local_pos)) hb = 1;
                else if (wui_tk_rect2i_contains(view->search_next_rect, local_pos)) hb = 2;
                else if (wui_tk_rect2i_contains(view->search_close_rect, local_pos)) hb = 3;
                if (hb != view->search_hover_btn) {
                    view->search_hover_btn = hb;
                    wui_tk_widget_invalidate_flags(widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
                }
            }
            if (view->search_open && wui_tk_rect2i_contains(view->search_bar_rect, local_pos)) {
                clear_hover_link(view);
                return true;
            }
            update_hover_link(view, link_col, row, true);
            if (app_mouse) {
                struct wsap_vtcore_mouse_event mev = {
                    .kind = WSAP_VTCORE_MOUSE_MOTION,
                    .button = map_mouse_btn(p->button),
                    .pos = { col, row },
                    .pixel = { rel_x, rel_y },
                    .mods = vt_mods,
                };
                (void)wsap_term_send_mouse(view->term, &mev);
                return true;
            }
            return false;
        }
        if (p->kind == WUI_TK_POINTER_RELEASE) {
            if (view->selecting && p->button == WUI_TK_POINTER_BUTTON_PRIMARY) {
                wsap_terminal_link link;
                bool follow = view->link_pressed && !view->sel_drag_started &&
                    view->hover_link_valid && detect_link_at(view, link_col, row, &link) &&
                    same_link(&link, &view->hover_link);
                end_selection(view);
                if (follow) {
                    view->click_count = 0;
                    if (link.is_url) {
                        if (view->on_open_url) view->on_open_url(view->cb_ud, link.target);
                        else (void)wsap_project_open_url(link.target);
                    } else if (view->on_open_file) {
                        view->on_open_file(view->on_open_file_ud, link.target, link.line, link.col);
                    }
                }
                return true;
            }
            if (app_mouse) {
                struct wsap_vtcore_mouse_event mev = {
                    .kind = WSAP_VTCORE_MOUSE_RELEASE,
                    .button = map_mouse_btn(p->button),
                    .pos = { col, row },
                    .pixel = { rel_x, rel_y },
                    .mods = vt_mods,
                };
                if (mev.button != WSAP_VTCORE_MOUSE_BUTTON_NONE) {
                    (void)wsap_term_send_mouse(view->term, &mev);
                    return true;
                }
            }
            return false;
        }
        return false;
    }
    case WUI_TK_EVENT_KEY: {
        const wui_tk_key_event *k = &ev->data.key;
        if (!k->pressed) {
            return false;
        }
        bool ctrl = (k->mods & WUI_TK_UI_MOD_CTRL) != 0u;
        bool shift = (k->mods & WUI_TK_UI_MOD_SHIFT) != 0u;
        wsap_caret_restart(&view->caret, widget);
        uint32_t key_cp = key_event_cp(k);
        /* Search and vi mode take every key but read characters from the TEXT
         * event. The host drops that event unless the key keeps its text. */
        if (k->text_deferred && (view->search_open || view->term->vi_mode))
            wui_tk_surface_keep_key_text(wui_tk_widget_surface(widget));

        if (view->search_open) {
            if (k->key == WUI_TK_UI_KEY_ESCAPE) {
                wsap_terminal_view_set_search_open(view, false);
                return true;
            }
            if (k->key == WUI_TK_UI_KEY_ENTER || k->key == WUI_TK_UI_KEY_KP_ENTER) {
                if (view->search_from_vi) {
                    term_search_refresh(view, false, NULL);
                    if (view->search_match_count) {
                        const struct wsap_term_match *m = &view->search_matches[view->search_current];
                        wsap_term_vi_goto_hist(view->term, m->hist_row, m->start_col);
                    }
                    view->search_retained = view->search_query_len > 0;
                    set_search_target(view, false);
                    view->search_from_vi = false;
                    view->search_hover_btn = 0;
                    view->search_anim_active = false;
                    view->search_anim = 0;
                } else {
                    wsap_terminal_view_search_step(view, shift ? -1 : 1);
                }
                wui_tk_widget_invalidate_flags(widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
                return true;
            }
            if (k->key == WUI_TK_UI_KEY_BACKSPACE ||
                (k->key == WUI_TK_UI_KEY_DELETE && view->search_selected)) {
                if (k->mods & WUI_TK_UI_MOD_SUPER) view->search_selected = view->search_query_len > 0;
                search_query_backspace(view);
                wui_tk_widget_invalidate_flags(widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
                return true;
            }
            if (k->key == WUI_TK_UI_KEY_RIGHT || k->key == WUI_TK_UI_KEY_END) {
                view->search_selected = false;
                wui_tk_widget_invalidate_flags(widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
                return true;
            }
            if (ctrl && (key_cp == 'f' || key_cp == 'F')) {
                return true;
            }
            if (!ctrl && !(k->mods & (WUI_TK_UI_MOD_ALT | WUI_TK_UI_MOD_SUPER)) &&
                k->key == WUI_TK_UI_KEY_CHAR && k->text >= 0x20u && !k->text_deferred) {
                char u8[4];
                size_t n = encode_utf8(k->text, u8);
                search_query_append(view, u8, n);
                wui_tk_widget_invalidate_flags(widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
                return true;
            }
            return true;
        }
        if (ctrl && shift && (key_cp == 'f' || key_cp == 'F')) {
            wsap_terminal_view_set_search_open(view, true);
            return true;
        }
        if (ctrl && shift && (key_cp == 'c' || key_cp == 'C')) {
            if (view->term->has_selection || view->term->vi_mode) {
                if (wsap_terminal_view_copy(view) && view->term->vi_mode && view->term->vi_visual != 0) {
                    wsap_term_vi_set_visual(view->term, 0);
                    wui_tk_widget_invalidate_flags(widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
                }
                return true;
            }
        }
        if (view->on_key && view->on_key(view->cb_ud, k)) {
            return true;
        }
        if (view->term->vi_mode) {
            if (k->key == WUI_TK_UI_KEY_ESCAPE) {
                view->term->vi_pending_g = false;
                if (view->term->vi_visual != 0) {
                    wsap_term_vi_set_visual(view->term, 0);
                } else {
                    wsap_term_toggle_vi_mode(view->term);
                }
            } else if (k->key == WUI_TK_UI_KEY_LEFT) {
                view->term->vi_pending_g = false;
                wsap_term_vi_move(view->term, -1, 0);
            } else if (k->key == WUI_TK_UI_KEY_RIGHT) {
                view->term->vi_pending_g = false;
                wsap_term_vi_move(view->term, 1, 0);
            } else if (k->key == WUI_TK_UI_KEY_DOWN) {
                view->term->vi_pending_g = false;
                wsap_term_vi_move(view->term, 0, 1);
            } else if (k->key == WUI_TK_UI_KEY_UP) {
                view->term->vi_pending_g = false;
                wsap_term_vi_move(view->term, 0, -1);
            } else if (ctrl || !k->text_deferred) {
                (void)handle_vi_char(view, key_cp, ctrl);
            }
            wui_tk_widget_invalidate_flags(widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
            return true;
        }
        struct wsap_vtcore_key_event vkev = {
            .action = k->repeat ? WSAP_VTCORE_KEY_REPEAT : WSAP_VTCORE_KEY_PRESS,
            .key = map_ui_key_to_vtcore(k->key),
            .mods = k->mods & (WSAP_VTCORE_MOD_SHIFT | WSAP_VTCORE_MOD_ALT |
                               WSAP_VTCORE_MOD_CTRL | WSAP_VTCORE_MOD_SUPER),
            .codepoint = k->text,
            .text = k->text,
            .text_deferred = k->text_deferred != 0u,
        };
        bool printable = (k->key == WUI_TK_UI_KEY_CHAR && k->text >= 0x20u &&
                          !vkev.text_deferred);
        /* Option can compose a character, such as { from Option+7 on a Turkish
         * keyboard. Its text is deferred, and handling the key would drop it.
         * Alt is Meta only when the key inserts no text. */
        unsigned command_mods = WSAP_VTCORE_MOD_CTRL |
                                (vkev.text_deferred ? 0u : WSAP_VTCORE_MOD_ALT);
        if (vkev.key != WSAP_VTCORE_KEY_NONE || printable || (vkev.mods & command_mods)) {
            wsap_term_send_key(view->term, &vkev);
            wui_tk_widget_invalidate_flags(widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
            return true;
        }
        return false;
    }
    case WUI_TK_EVENT_TEXT:
        wsap_caret_restart(&view->caret, widget);
        if (view->search_open && ev->data.text.data && ev->data.text.len > 0u) {
            search_query_append(view, ev->data.text.data, ev->data.text.len);
            wui_tk_widget_invalidate_flags(widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
            return true;
        }
        if (view->term->vi_mode && ev->data.text.data && ev->data.text.len > 0u) {
            bool changed = false;
            for (size_t i = 0u; i < ev->data.text.len; i++) {
                unsigned char byte = (unsigned char)ev->data.text.data[i];
                if (byte >= 0x20u && byte < 0x7fu) {
                    changed |= handle_vi_char(view, byte, false);
                    if (view->search_open && i + 1u < ev->data.text.len) {
                        search_query_append(view, ev->data.text.data + i + 1u,
                                            ev->data.text.len - (i + 1u));
                        changed = true;
                        break;
                    }
                    if (!view->term->vi_mode) {
                        break;
                    }
                }
            }
            if (changed) {
                wui_tk_widget_invalidate_flags(widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
            }
            return true;
        }
        if (!view->term->vi_mode && ev->data.text.data && ev->data.text.len > 0u) {
            wsap_term_send_text(view->term, ev->data.text.data, ev->data.text.len);
            wui_tk_widget_invalidate_flags(widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
            return true;
        }
        return false;
    case WUI_TK_EVENT_PASTE:
        if (ev->data.text.data && ev->data.text.len > 0u) {
            wsap_terminal_view_paste(view, ev->data.text.data, ev->data.text.len);
            return true;
        }
        return false;
    default:
        return false;
    }
}

static uint64_t term_tick(wui_tk_widget *widget, uint64_t now_ms)
{
    wsap_terminal_view *view = WUI_TK_CONTAINER_OF(widget, wsap_terminal_view, widget);
    if (!view->term) {
        return 0u;
    }
    uint64_t next = 0u;
    if (view->search_anim_active) {
        if (view->search_anim_start_ms == 0u) {
            view->search_anim_start_ms = now_ms;
        }
        float dur = view->search_closing ? TERM_SEARCH_CLOSE_MS : TERM_SEARCH_OPEN_MS;
        uint64_t elapsed = now_ms >= view->search_anim_start_ms
            ? (now_ms - view->search_anim_start_ms) : 0u;
        float t = (float)elapsed / dur;
        if (t >= 1.0f) {
            view->search_anim = view->search_closing ? 0.0f : 1.0f;
            view->search_anim_active = false;
            view->search_closing = false;
        } else {
            float e = ease_out_expo(t);
            float next_a = view->search_closing ? (1.0f - e) : e;
            view->search_anim = (!view->search_closing && next_a < 0.2f) ? 0.2f : next_a;
            next = now_ms;
        }
        wui_tk_widget_invalidate_flags(widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
    }
    if (view->selecting) {
        int scroll = selection_scroll(view, view->sel_last_pos.y);
        if (scroll) {
            if (!view->next_autoscroll_ms || now_ms >= view->next_autoscroll_ms)
                extend_selection(view, 0, scroll, now_ms);
            if (next == 0u || view->next_autoscroll_ms < next) {
                next = view->next_autoscroll_ms;
            }
        }
    }
    const struct wsap_vtcore_snapshot *snap = wsap_term_snapshot(view->term);
    const struct wsap_vtcore_view *v = snap ? wsap_vtcore_snapshot_view(snap) : NULL;
    /* Suppress 530 ms blink invalidations and keep the caret steady while the
     * worker is coalescing a sustained output flood; blinking resumes on the
     * post-flood frame. */
    bool cursor_blinking = !wsap_term_in_flood(view->term) &&
                           !view->term->exited && !view->term->vi_mode &&
                           v && v->scroll_offset == 0 &&
                           v->cursor.visible && v->cursor.blink;
    uint64_t blink = wsap_caret_tick(&view->caret, widget, now_ms, cursor_blinking);
    return blink && (!next || blink < next) ? blink : next;
}

static wui_tk_cursor term_cursor(const wui_tk_widget *widget, wui_tk_vec2i pos)
{
    const wsap_terminal_view *view = WUI_TK_CONTAINER_OF(
        (wui_tk_widget *)widget, wsap_terminal_view, widget);
    if (view->search_open) {
        wui_tk_vec2i lp = { pos.x - widget->bounds.x, pos.y - widget->bounds.y };
        if (wui_tk_rect2i_contains(view->search_prev_rect, lp) ||
            wui_tk_rect2i_contains(view->search_next_rect, lp) ||
            wui_tk_rect2i_contains(view->search_close_rect, lp)) {
            return WUI_TK_CURSOR_HAND;
        }
        if (wui_tk_rect2i_contains(view->search_bar_rect, lp)) {
            return WUI_TK_CURSOR_TEXT_INPUT;
        }
    }
    if (view->scrollbar.dragging ||
        wui_tk_rect2i_contains(view->scrollbar.track, wui_tk_widget_to_local(widget, pos))) {
        return WUI_TK_CURSOR_AUTO;
    }
    if (view->hover_link_valid) {
        return WUI_TK_CURSOR_HAND;
    }
    return WUI_TK_CURSOR_TEXT_INPUT;
}

static const wui_tk_widget_ops WSAP_TERMINAL_VIEW_OPS = {
    .name = "wsap_terminal_view",
    .layout_px = term_layout,
    .event_px = term_event,
    .tick = term_tick,
    .paint_px = term_paint,
    .cursor_px = term_cursor,
    .clip_children = true,
};

void wsap_terminal_view_init(wsap_terminal_view *view,
                             struct wsap_term *term,
                             const wsap_theme *theme,
                             wui_tk_font_session *fonts,
                             float font_size_px)
{
    if (!view) {
        return;
    }
    memset(view, 0, sizeof(*view));
    view->term = term;
    view->theme = theme ? theme : wsap_theme_at(0);
    view->fonts = fonts;
    view->font_size_px = font_size_px > 0 ? font_size_px : WSAP_DEFAULT_TERMINAL_FONT_SIZE;
    view->is_active_pane = true;
    view->grid_slot = WSAP_TERM_GRID_SLOT_NONE;
    wui_tk_widget_init(&view->widget, &WSAP_TERMINAL_VIEW_OPS, view);
    update_cell_metrics(view);
    wui_tk_widget_set_focusable(&view->widget, true);
    wui_tk_widget_set_class(&view->widget, "wsap-terminal");
    if (view->term && view->theme) {
        struct wsap_vtcore_theme vt_theme;
        wsap_theme_fill_vtcore(view->theme, &vt_theme);
        wsap_term_set_theme(view->term, &vt_theme);
    }
}

void wsap_terminal_view_destroy(wsap_terminal_view *view)
{
    if (!view) {
        return;
    }
    term_render_cache_free(view->render_cache);
    view->render_cache = NULL;
    free(view->search_matches);
    view->search_matches = NULL;
    view->search_match_count = 0u;
    view->search_match_cap = 0u;
    wui_tk_widget_destroy(&view->widget);
}

void wsap_terminal_view_set_theme(wsap_terminal_view *view,
                                  const wsap_theme *theme)
{
    if (!view) {
        return;
    }
    view->theme = theme ? theme : wsap_theme_at(0);
    if (view->term && view->theme) {
        struct wsap_vtcore_theme vt_theme;
        wsap_theme_fill_vtcore(view->theme, &vt_theme);
        wsap_term_set_theme(view->term, &vt_theme);
    }
    wui_tk_widget_invalidate_flags(&view->widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
}

void wsap_terminal_view_set_font(wsap_terminal_view *view, const char *family, float size_px)
{
    if (!view) return;
    if (wsap_mono_set_family(&view->mono, family)) {
        view->grid_font_epoch = UINT64_MAX;
        term_render_cache_free(view->render_cache);
        view->render_cache = NULL;
    } else if (view->font_size_px == size_px) {
        return;
    }
    wsap_terminal_view_set_font_size(view, size_px);
}

void wsap_terminal_view_set_font_size(wsap_terminal_view *view,
                                      float font_size_px)
{
    if (!view) {
        return;
    }
    view->font_size_px = (font_size_px >= 8 && font_size_px <= 48) ? font_size_px : WSAP_DEFAULT_TERMINAL_FONT_SIZE;
    wsap_terminal_view_sync_size(view);
    wui_tk_widget_invalidate_flags(&view->widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
}

void wsap_terminal_view_sync_size(wsap_terminal_view *view)
{
    if (!view) return;
    update_cell_metrics(view);
    struct wsap_term *term = view->term;
    wui_tk_rect2i bounds = view->widget.bounds;
    if (!term || bounds.width <= 0 || bounds.height <= 0 || view->cell_h <= 0) {
        wsap_scrollbar_reset(&view->scrollbar, &view->widget);
        end_selection(view);
        return;
    }
    int cols = wui_tk_max_i32(10, x_to_col(view, bounds.width - view->pad_x));
    int rows = wui_tk_max_i32(4, (bounds.height - 2 * view->pad_y) / view->cell_h);
    if (cols != term->cols || rows != term->rows ||
        view->cell_w != term->cell_w || view->cell_h != term->cell_h) {
        if (!wsap_term_resize(term, cols, rows, view->cell_w, view->cell_h)) return;
        view->search_version = UINT64_MAX;
        view->search_hover_btn = 0;
        clear_hover_link(view);
        view->click_count = 0;
        end_selection(view);
    }
    if (layout_term_scrollbar(view, term->rows))
        wui_tk_widget_invalidate_flags(&view->widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
}

bool wsap_terminal_view_request_paste(wsap_terminal_view *view, bool primary)
{
    if (!view || !wui_tk_widget_has_focus(&view->widget)) return false;
    wui_tk_surface *surface = wui_tk_widget_surface(&view->widget);
    return primary ? wui_tk_surface_paste_primary(surface) : wui_tk_surface_paste_text(surface);
}

void wsap_terminal_view_paste(wsap_terminal_view *view,
                              const char *utf8, size_t len)
{
    if (!view || !view->term || !utf8 || len == 0u) {
        return;
    }
    wsap_caret_reset(&view->caret);
    if (view->search_open) search_query_append(view, utf8, len);
    else wsap_term_send_paste(view->term, utf8, len);
    wui_tk_widget_invalidate_flags(&view->widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
}

bool wsap_terminal_view_copy(wsap_terminal_view *view)
{
    if (!view || !view->term || !view->widget.impl.surface) {
        return false;
    }
    if (view->search_open)
        return view->search_selected && wui_tk_surface_copy_text(view->widget.impl.surface, view->search_query);
    char *text = wsap_term_copy_selection(view->term);
    if (!text) {
        return false;
    }
    bool ok = wui_tk_surface_copy_text(view->widget.impl.surface, text);
    free(text);
    return ok;
}

bool wsap_terminal_view_cut_query(wsap_terminal_view *view)
{
    if (!view || !view->search_open || !view->search_selected || !wsap_terminal_view_copy(view))
        return false;
    search_query_backspace(view);
    wui_tk_widget_invalidate_flags(&view->widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
    return true;
}

void wsap_terminal_view_set_open_file_cb(struct wsap_terminal_view *tv,
                                         wsap_term_open_file_cb cb, void *ud)
{
    if (!tv) {
        return;
    }
    tv->on_open_file = cb;
    tv->on_open_file_ud = ud;
}

void wsap_terminal_view_set_search_open(struct wsap_terminal_view *tv,
                                        bool open)
{
    if (!tv) {
        return;
    }
    tv->search_hover_btn = 0;
    tv->search_retained = false;
    tv->search_from_vi = false;
    tv->search_selected = open && tv->search_query_len > 0u;
    if (!open) {
        bool was_open = tv->search_open;
        set_search_target(tv, false);
        tv->search_match_count = 0u;
        tv->search_current = 0u;
        tv->search_truncated = false;
        if (was_open && !tv->search_closing) {
            tv->search_closing = true;
            tv->search_anim_active = true;
            tv->search_anim_start_ms = 0u;
            tv->search_anim = 1.0f;
        } else if (!tv->search_closing) {
            tv->search_anim_active = false;
            tv->search_anim = 0.0f;
        }
    } else {
        set_search_target(tv, true);
        tv->search_closing = false;
        tv->search_anim_active = true;
        tv->search_anim_start_ms = 0u;
        if (tv->search_anim < 0.2f) {
            tv->search_anim = 0.2f;
        }
        if (tv->search_query_len > 0u) {
            term_search_refresh(tv, true, NULL);
        }
    }
    wui_tk_widget_invalidate_flags(&tv->widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
}

void wsap_terminal_view_send_text(struct wsap_terminal_view *tv,
                                  const char *utf8, size_t len)
{
    if (!tv || !tv->term || !utf8 || len == 0u) {
        return;
    }
    if (!tv->search_open && wsap_term_scroll_offset(tv->term) > 0) {
        wsap_term_scroll_to_bottom(tv->term);
    }
    wsap_terminal_view_paste(tv, utf8, len);
}

static void set_split_state(wsap_terminal_view *tv, bool split, bool active)
{
    if (!tv || (tv->has_split_state == split && tv->is_active_pane == active)) return;
    tv->has_split_state = split;
    tv->is_active_pane = active;
    wui_tk_widget_invalidate_flags(&tv->widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
}

void wsap_terminal_view_set_active(struct wsap_terminal_view *tv, bool active)
{
    set_split_state(tv, true, active);
}

void wsap_terminal_view_clear_split(wsap_terminal_view *view)
{
    set_split_state(view, false, true);
}

static void use_text_rendering(wsap_terminal_view *tv)
{
    if (!tv->grid_enabled && tv->grid_slot == WSAP_TERM_GRID_SLOT_NONE) return;
    tv->grid_enabled = false;
    tv->grid_slot = WSAP_TERM_GRID_SLOT_NONE;
    wsap_terminal_view_sync_size(tv);
    wui_tk_widget_invalidate_flags(&tv->widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
}

struct grid_slots {
    wsap_terminal_view *assigned[WSAP_TERM_MAX_GRID_SLOTS];
    wsap_terminal_view *waiting[WSAP_TERM_MAX_GRID_SLOTS];
    size_t count;
};

/* Existing visible slots have priority. Every other visible view must switch
 * back to text if its old slot was claimed while the view was hidden. */
static void collect_visible_term_views(wui_tk_widget *w, struct grid_slots *slots)
{
    if (!w || wui_tk_widget_is_destroyed(w) || wui_tk_widget_is_hidden(w)) return;
    if (w->ops == &WSAP_TERMINAL_VIEW_OPS) {
        wsap_terminal_view *tv = WUI_TK_CONTAINER_OF(w, wsap_terminal_view, widget);
        uint32_t prev = tv->grid_slot;
        if (!tv->fonts || !tv->term || w->bounds.width <= 0 || w->bounds.height <= 0) {
            use_text_rendering(tv);
        } else if (prev < WSAP_TERM_MAX_GRID_SLOTS && !slots->assigned[prev]) {
            slots->assigned[prev] = tv;
        } else if (slots->count < WSAP_TERM_MAX_GRID_SLOTS) {
            slots->waiting[slots->count++] = tv;
        } else {
            use_text_rendering(tv);
        }
        return;
    }
    for (wui_tk_widget *child = w->first_child; child; child = child->next_sibling) {
        collect_visible_term_views(child, slots);
    }
}

void wsap_terminal_view_collect_grids(wui_tk_widget *root,
                                      wsap_term_grid_batch *batch)
{
    if (!batch) return;
    memset(batch, 0, sizeof(*batch));
    struct grid_slots slots = {0};
    collect_visible_term_views(root, &slots);
    size_t next = 0u;
    for (uint32_t i = 0; i < WSAP_TERM_MAX_GRID_SLOTS && next < slots.count; i++) {
        if (!slots.assigned[i]) slots.assigned[i] = slots.waiting[next++];
    }
    while (next < slots.count) use_text_rendering(slots.waiting[next++]);

    uint32_t max_slot_plus_one = 0u;
    for (uint32_t slot = 0; slot < WSAP_TERM_MAX_GRID_SLOTS; slot++) {
        wsap_terminal_view *tv = slots.assigned[slot];
        if (!tv) continue;
        bool changed = !tv->grid_enabled || tv->grid_slot != slot;
        uint64_t epoch = tv->grid_font_epoch;
        tv->grid_enabled = true;
        tv->grid_slot = slot;
        wsap_terminal_view_sync_size(tv);
        if (!tv->grid_metrics_valid) {
            use_text_rendering(tv);
            continue;
        }
        if (changed || tv->grid_font_epoch != epoch) {
            wui_tk_widget_invalidate_flags(&tv->widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
        }
        const struct wsap_vtcore_snapshot *snap = wsap_term_snapshot(tv->term);
        if (!snap) {
            continue;
        }
        const struct wsap_vtcore_view *v = wsap_vtcore_snapshot_view(snap);
        if (!v || v->size.x <= 0 || v->size.y <= 0) {
            continue;
        }
        const wsap_theme *th = tv->theme ? tv->theme : wsap_theme_at(0);
        const uint32_t *pal = v->palette ? v->palette : s_zero_palette;
        uint32_t def_fg = pal[WSAP_VTCORE_PALETTE_FG]
            ? (pal[WSAP_VTCORE_PALETTE_FG] | 0xFF000000u)
            : wui_tk_color_to_argb32(th->fg);
        uint32_t def_bg = pal[WSAP_VTCORE_PALETTE_BG]
            ? (pal[WSAP_VTCORE_PALETTE_BG] | 0xFF000000u)
            : wui_tk_color_to_argb32(th->panel);
        if (layout_term_scrollbar(tv, v->size.y) || tv->last_margin_bg != def_bg) {
            tv->last_margin_bg = def_bg;
            wui_tk_widget_invalidate_flags(&tv->widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
        }
        uint32_t cur_col = pal[WSAP_VTCORE_PALETTE_CURSOR]
            ? pal[WSAP_VTCORE_PALETTE_CURSOR]
            : wui_tk_color_to_argb32(th->caret);
        uint32_t sel_bg = blend_over_opaque(th->selection, def_bg);
        bool has_sel = false;
        const struct wsap_vtcore_span *sel = wsap_vtcore_snapshot_selections(snap);
        if (sel) {
            for (int y = 0; y < v->size.y; y++) {
                if (sel[y].end > sel[y].begin) {
                    has_sel = true;
                    break;
                }
            }
        }
        bool active = wsap_caret_active(&tv->caret, &tv->widget);
        bool show_cur = active && !tv->term->vi_mode && v->scroll_offset == 0 &&
                        v->cursor.visible && (!v->cursor.blink || !tv->caret.off);

        wsap_term_grid_entry *e = &batch->entries[slot];
        *e = (wsap_term_grid_entry){
            .snap = snap,
            .cols = v->size.x,
            .rows = v->size.y,
            .palette_gen = v->palette_version,
            .default_fg = def_fg,
            .default_bg = def_bg,
            .cursor_color = cur_col,
            .selection_fg = 0u,
            .selection_bg = sel_bg,
            .cursor_x = v->cursor.pos.x,
            .cursor_y = show_cur ? v->cursor.pos.y : -1,
            .cursor_style = v->cursor.style,
            .has_selection = has_sel,
            .reverse_video = v->reverse_video,
            .blink_on = true,
        };
        batch->views[slot] = (wui_tk_grid_view){
            .ops = &TERM_GRID_OPS,
            .source = e,
            .font = tv->grid_font,
            .rect = {
                tv->widget.bounds.x + tv->pad_x,
                tv->widget.bounds.y + tv->pad_y,
                v->size.x * tv->cell_w,
                v->size.y * tv->cell_h,
            },
            .cells = { v->size.x, v->size.y },
            .palette_gen = e->palette_gen,
            .default_fg = def_fg,
            .default_bg = def_bg,
            .cursor_color = cur_col,
            .selection_fg = 0u,
            .selection_bg = sel_bg,
            .reverse_video = e->reverse_video,
            .blink_on = true,
        };
        if (slot + 1u > max_slot_plus_one) {
            max_slot_plus_one = slot + 1u;
        }
    }
    batch->count = max_slot_plus_one;
}
