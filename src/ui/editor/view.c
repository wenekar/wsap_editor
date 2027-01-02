#include "ui/editor/view.h"

#include <ctype.h>
#include <limits.h>
#include <math.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <wui_tk/color.h>
#include <wui_tk/font.h>
#include <wui_tk/scene.h>

#include "editor/array.h"
#include "editor/edit.h"
#include "editor/position.h"
#include "editor/text.h"
#include "editor/utf8.h"
#include "ui/editor/vim.h"
#include "ui/icons/icons.h"
#include "ui/inline_changes.h"

static int editor_px(const wsap_editor_view *view, float logical_px)
{
    return wui_tk_snap_px(view->mono.scale, logical_px);
}

static uint64_t next_image_gen(void)
{
    static _Atomic uint64_t seq = 1u;
    return atomic_fetch_add_explicit(&seq, 1u, memory_order_relaxed);
}

static inline uint32_t color_to_premul_argb32(wui_tk_color c)
{
    uint32_t a = c.a;
    uint32_t r = ((uint32_t)c.r * a + 127u) / 255u;
    uint32_t g = ((uint32_t)c.g * a + 127u) / 255u;
    uint32_t b = ((uint32_t)c.b * a + 127u) / 255u;
    return (a << 24) | (r << 16) | (g << 8) | b;
}

static inline uint32_t premul_over_argb32(uint32_t dst, uint32_t src)
{
    if (dst == 0u) return src;
    uint32_t sa = src >> 24;
    if (sa >= 255u) return src;
    uint32_t inv = 255u - sa;
    uint32_t da = dst >> 24;
    uint32_t dr = (dst >> 16) & 0xFFu;
    uint32_t dg = (dst >> 8) & 0xFFu;
    uint32_t db = dst & 0xFFu;
    uint32_t sr = (src >> 16) & 0xFFu;
    uint32_t sg = (src >> 8) & 0xFFu;
    uint32_t sb = src & 0xFFu;
    uint32_t oa = sa + (da * inv + 127u) / 255u;
    uint32_t or_ = sr + (dr * inv + 127u) / 255u;
    uint32_t og = sg + (dg * inv + 127u) / 255u;
    uint32_t ob = sb + (db * inv + 127u) / 255u;
    if (oa > 255u) oa = 255u;
    if (or_ > 255u) or_ = 255u;
    if (og > 255u) og = 255u;
    if (ob > 255u) ob = 255u;
    return (oa << 24) | (or_ << 16) | (og << 8) | ob;
}

static size_t format_u32_ascii(uint32_t val, char out[16])
{
    char tmp[16];
    size_t n = 0u;
    do {
        tmp[n++] = (char)('0' + (val % 10u));
        val /= 10u;
    } while (val > 0u);
    for (size_t i = 0u; i < n; i++) {
        out[i] = tmp[n - 1u - i];
    }
    out[n] = '\0';
    return n;
}

static inline bool is_printable_ascii_run(const char *utf8, size_t len)
{
    return editor_printable_ascii_prefix(utf8, len) == len;
}

/* The font backend shapes words between spaces. Keep mixed-script words
 * intact and retain ASCII context at both ends of long fixed-width runs.
 * Hit testing and painting must agree on the advances at these cuts. */
static size_t segment_length(const char *bytes, size_t length, bool uniform)
{
    if (!uniform || length <= 1024) {
        const char *tab = memchr(bytes, '\t', length);
        return tab ? (size_t)(tab - bytes) : length;
    }
    size_t i = 0;
    while (i < length) {
        size_t n = editor_printable_ascii_prefix(bytes + i, length - i);
        if (!i && (n == length || bytes[n] == '\t')) return n;
        if (n > 1024 + 32) return i ? i + 32 : n - 32;
        size_t start = i > 512 ? i : 512;
        if (i + n > start) {
            const char *space = memchr(bytes + start, ' ', i + n - start);
            if (space) return (size_t)(space - bytes);
        }
        i += n;
        if (i == length || bytes[i] == '\t') return i;
        ++i;
    }
    return length;
}

static void refresh_mono_ascii_cache(wsap_editor_view *view)
{
    int cw = view->cell_w > 0 ? view->cell_w : 8;
    static const char ASCII_ALL[] =
        " !\"#$%&'()*+,-./0123456789:;<=>?@"
        "ABCDEFGHIJKLMNOPQRSTUVWXYZ[\\]^_`"
        "abcdefghijklmnopqrstuvwxyz{|}~";
    const size_t n_all = sizeof(ASCII_ALL) - 1u;
    static const char PROBE_CHARS[] = " iW0x-({m.";

    for (int s = 0; s < 4; s++) {
        bool bold = (s & 1) != 0;
        bool italic = (s & 2) != 0;
        if (!view->fonts) {
            view->mono_ascii_adv_px[s] = (float)cw;
            view->mono_ascii_uniform[s] = true;
            continue;
        }
        wui_tk_font_text_style font = wsap_mono_font(&view->mono, &view->widget, view->font_size_px, bold, italic);
        wui_tk_grid_text_style grid = { .advance = cw };
        float w1 = wui_tk_measure_font_px(view->fonts, WUI_TK_LIT(" "), &font, grid).x;
        bool uniform = (w1 >= 1.0f);
        if (uniform) {
            for (size_t i = 1u; i < sizeof(PROBE_CHARS) - 1u; i++) {
                float wi = wui_tk_measure_font_px(
                    view->fonts, wui_tk_str_from(&PROBE_CHARS[i], 1u), &font, grid).x;
                if (fabsf(wi - w1) > 1e-4f) {
                    uniform = false;
                    break;
                }
            }
        }
        if (uniform) {
            float wall = wui_tk_measure_font_px(
                view->fonts, wui_tk_str_from(ASCII_ALL, n_all), &font, grid).x;
            if (fabsf(wall - (float)n_all * w1) > 0.02f) {
                uniform = false;
            } else {
                w1 = wall / (float)n_all;
            }
        }
        view->mono_ascii_adv_px[s] = w1 >= 1.0f ? w1 : (float)cw;
        view->mono_ascii_uniform[s] = uniform;
    }
    view->space_w_px = view->mono_ascii_adv_px[0] >= 1.0f
        ? view->mono_ascii_adv_px[0]
        : (float)cw;
    float a0 = view->mono_ascii_adv_px[0];
    view->mono_all_styles_uniform =
        view->mono_ascii_uniform[0] && view->mono_ascii_uniform[1] &&
        view->mono_ascii_uniform[2] && view->mono_ascii_uniform[3] &&
        fabsf(view->mono_ascii_adv_px[1] - a0) <= 1e-4f &&
        fabsf(view->mono_ascii_adv_px[2] - a0) <= 1e-4f &&
        fabsf(view->mono_ascii_adv_px[3] - a0) <= 1e-4f;
}

static void update_metrics(wsap_editor_view *view)
{
    float old_scale = view->mono.scale;
    if (!wsap_mono_sync(&view->mono, &view->widget, view->fonts, view->font_size_px)) return;
    if (old_scale > 0.0f && old_scale != view->mono.scale) {
        /* Keep the same horizontal position when moving between displays. */
        view->scroll_x_px = wui_tk_px(view->mono.scale / old_scale, view->scroll_x_px);
    }
    view->minimap_cache_rev = UINT64_MAX;
    view->cell_w = (int)(view->mono.advance + 0.5f);
    int lh = view->mono.line_height > 0.0f
        ? wui_tk_max_i32(editor_px(view, view->font_size_px + 6), (int)(view->mono.line_height * 1.32f + 0.5f))
        : wui_tk_max_i32(editor_px(view, 12), (int)(view->mono.size_px * 1.48f + 0.5f));
    lh = wui_tk_max_i32(1, lh);
    if (view->line_h > 0 && view->line_h != lh) {
        /* Preserve the fraction of the top row across font and DPI changes. */
        view->scroll_y_px = wui_tk_min_i32(lh - 1,
            (int)(((int64_t)view->scroll_y_px * lh + view->line_h / 2) / view->line_h));
    }
    view->line_h = lh;
    view->scroll_remainder_px = (wui_tk_vec2f){0};
    view->popup_scroll_remainder_px = 0.0f;
    for (size_t i = 0u; i < WSAP_POPUP_CARD_COUNT; i++) {
        view->popup_cards[i].scroll_remainder_px = 0.0f;
    }
    view->pad_y = editor_px(view, 4);
    view->scrollbar_lane = editor_px(view, WSAP_SCROLLBAR_LANE);
    view->minimap_pitch = wui_tk_max_i32(1, editor_px(view, 3));
    view->popup_pad = editor_px(view, 10);
    view->popup_rule_h = editor_px(view, 15);
    view->cached_max_line_w = 0;
    view->cached_max_line_rev = UINT64_MAX;
    view->cached_wrap_rows_valid = false;
    view->popup_rect_valid = false;
    view->popup_rows_valid = false;
    refresh_mono_ascii_cache(view);
}

/* --- Per-view paint caches and reusable deferred batch storage --- */

#define WSAP_TOK_CACHE_SLOTS 256u
#define WSAP_TOK_CACHE_MASK (WSAP_TOK_CACHE_SLOTS - 1u)
#define WSAP_TOK_POOL_LIMIT 16384u

#define WSAP_MINIMAP_MAX_BANDS_PER_LINE 6u
#define WSAP_MINIMAP_STRIPS 16

/* Repeated edits in a row keep the images above and below that row valid. */
struct minimap_strip {
    uint64_t gen, row_gen;
    int row_begin, row_end;
};

/* The 72 logical pixels include two 5-pixel margins. With 0.85 logical
 * pixels per column, 96 columns cover the content even after rounding. */
struct minimap_grid {
    int x[96];
    uint32_t columns;
    uint32_t colors[20];
};

struct minimap_band {
    uint8_t begin, end, kind;
};

/* Retain the bands when a tab is hidden so it can restore its bitmap
 * without a new syntax tree. An empty interval ends the row. */
struct minimap_row {
    struct minimap_band bands[WSAP_MINIMAP_MAX_BANDS_PER_LINE];
};

struct wsap_tok_cache_slot {
    uint32_t gen;
    uint32_t line_idx;
    uint32_t offset;
    uint16_t count;
    uint16_t capacity;
};

struct wsap_sticky_scope_span {
    uint32_t start_line;
    uint32_t end_line;
};

struct pc_rect_op {
    wui_tk_rect2i rect;
    wui_tk_color color;
};

struct pc_caret_op {
    wui_tk_rect2i rect;
    size_t run; /* Text run beneath the block, or SIZE_MAX for a blank cell or bar. */
};

struct pc_rrect_op {
    wui_tk_rect2i rect;
    int radius;
    wui_tk_color color;
};

struct pc_circle_op {
    wui_tk_vec2i center;
    int radius;
    wui_tk_color color;
};

struct pc_fold_chev_op {
    int cx;
    int cy;
    bool collapsed;
    wui_tk_color color;
};

struct pc_gnum_op {
    int x;
    int y;
    int w;
    wui_tk_color color;
    bool bold;
    uint8_t len;
    char text[16];
};

struct pc_tab_chev_op {
    wui_tk_vec2f pts[3];
    float width;
    wui_tk_color color;
};

struct pc_ws_strip_op {
    wui_tk_rect2i dst;
    wui_tk_rect2i uv;
};

/* Prefix sums of visual rows. Unindexed lines outside [first, end) have one row. */
struct visual_rows {
    uint32_t *starts;
    size_t cap;
    uint32_t first, end;
    uint32_t wrap_first, wrap_end;
    uint32_t total;
    uint64_t rev, text_rev, folds_rev, hints_hash, changes_gen;
    uint32_t lines;
    uint32_t tab_size;
};

/* The guide at depth on lines first_line to last_line. No guide is active when
 * first_line is greater. */
struct active_guide {
    uint32_t depth;
    uint32_t first_line;
    uint32_t last_line;
};

/* A resize can move a byte to a different visual row without changing the document. */
struct painted_viewport {
    int text_width, height;
    int top_line, subrow;
    uint64_t anchor_byte;
    uint64_t wrap_layout;
    bool wrapped;
    bool caret_visible;
};

struct run_counts {
    size_t marks, arrows, strips, runs;
};

/* The primary row can replace its text and whitespace in place while
 * the surrounding rows keep their indices into the batch arrays. */
struct editable_row {
    uint64_t layout, revision;
    struct run_counts before, through, total;
    uint32_t pool_end;
    int other_width;
    bool valid;
};

struct wsap_editor_paint_cache {
    struct visual_rows rows;
    struct painted_viewport viewport;
    wui_tk_rect2i primary_rect;
    uint64_t first_byte;
    uint64_t ascii_revision;
    uint32_t ascii_lines[32];
    uint32_t unbroken;

    struct active_guide active_guide;
    uint64_t active_guide_rev;
    uint32_t active_guide_caret;
    uint32_t active_guide_tab;
    bool active_guide_valid;

    /* Direct-mapped per-line syntax token cache. */
    uint64_t tok_rev;
    uint64_t tok_text_rev;
    enum wsap_lang tok_lang;
    uint32_t tok_gen;
    struct wsap_tok_cache_slot tok_slots[WSAP_TOK_CACHE_SLOTS];
    struct wsap_tok *tok_pool;
    uint32_t tok_pool_used;
    uint32_t tok_pool_cap;

    /* Caret and paint state for the current document revision. */
    struct editable_row editable;
    uint64_t primary_line_rev;
    uint64_t primary_line_head;
    uint32_t primary_line;

    /* Revision and line count of the text whose folds and sticky scopes the
     * view shows. The next paint takes them from the current text when the
     * revision is UINT64_MAX or the line count differs. */
    uint64_t structure_rev;
    uint32_t structure_line_count;

    /* One outline covers the visible gutter and its enclosing scopes. */
    uint32_t outline_first, outline_after;
    enum wsap_lang outline_lang;
    uint32_t *fold_starts;
    size_t fold_start_count, fold_start_cap;
    struct wsap_sticky_scope_span *sticky_scopes;
    size_t sticky_scope_count, sticky_scope_cap;

    bool sticky_valid;
    uint32_t sticky_res_top_line;
    bool sticky_res_top_clipped;
    uint64_t sticky_res_folds_rev;
    int sticky_res_lh;

    /* Cached viewport batch state for zero-recompute replay on steady frames. */
    uint64_t batch_key_hash;
    bool batch_valid;
    bool batch_lightbulb_visible;
    wui_tk_rect2i batch_lightbulb_rect;
    bool batch_blame_inline_valid;
    wui_tk_rect2i batch_blame_inline_rect;
    uint32_t batch_blame_inline_line;
    bool batch_anchor_found;
    int batch_anchor_x;
    int batch_anchor_y;
    wui_tk_rect2i batch_anchor_rect;
    int batch_vis_max_line_w;

    /* Only an insertion caret also probes the previous character. */
    bool highlights_block_caret;

    /* Cached matching bracket pair. */
    uint64_t bmatch_rev;
    uint64_t bmatch_head;
    enum wsap_lang bmatch_lang;
    bool bmatch_valid;
    bool bmatch_has;
    uint64_t bmatch_a;
    uint64_t bmatch_b;

    /* Cached caret highlight word. */
    uint64_t hl_rev;
    uint64_t hl_head;
    uint64_t hl_anchor;
    bool hl_valid;
    bool hl_has;
    char hl_word[128];
    size_t hl_word_len;
    uint64_t hl_self_s;
    uint64_t hl_self_e;

    uint64_t minimap_text_rev;
    struct minimap_grid minimap_grid;
    struct minimap_row *minimap_rows;
    size_t minimap_row_cap;
    struct minimap_strip strips[WSAP_MINIMAP_STRIPS];

    /* Reusable per-frame deferred batch arrays (zero per-frame mallocs after warmup). */
    struct pc_circle_op *gutter_circles;
    size_t gutter_circle_count, gutter_circle_cap;
    struct pc_rect_op *gutter_rects;
    size_t gutter_rect_count, gutter_rect_cap;
    struct pc_fold_chev_op *gutter_chevs;
    size_t gutter_chev_count, gutter_chev_cap;
    struct pc_gnum_op *gutter_nums;
    size_t gutter_num_count, gutter_num_cap;

    struct pc_rect_op *layer1_rects;
    size_t layer1_rect_count, layer1_rect_cap;
    struct pc_rrect_op *layer2_rrects;
    size_t layer2_rrect_count, layer2_rrect_cap;
    struct pc_rect_op *layer3_rects;
    size_t layer3_rect_count, layer3_rect_cap;
    struct pc_tab_chev_op *layer4_chevs;
    size_t layer4_chev_count, layer4_chev_cap;
    struct pc_ws_strip_op *layer5_ws_strips;
    size_t layer5_ws_strip_count, layer5_ws_strip_cap;
    struct pc_rrect_op *layer5b_rrects;
    size_t layer5b_rrect_count, layer5b_rrect_cap;
    wui_tk_scene_text_span *layer6_runs;
    size_t layer6_run_count, layer6_run_cap;
    char *text_pool;
    size_t text_pool_cap;
    uint32_t text_pool_len;
    struct pc_rect_op *layer7_waves;
    size_t layer7_wave_count, layer7_wave_cap;
    struct pc_rect_op *layer7_rects;
    size_t layer7_rect_count, layer7_rect_cap;
    /* Cached sorted diagnostic spans for O(log D) viewport queries. */
    struct pc_diag_span {
        uint64_t start;
        uint64_t end;
        enum editor_severity severity;
    } *sorted_diags;
    size_t sorted_diag_count;
    size_t sorted_diag_cap;
    uint64_t sorted_diag_gen;
    uint64_t sorted_diag_max_len;
    bool sorted_diag_valid;

    /* Carets of the visible cursors, kept out of layer7_rects because the batch is reused while
     * the caret blinks: painting emits them only in the visible phase. */
    struct pc_caret_op *carets;
    size_t caret_count, caret_cap;
};

static struct wsap_editor_paint_cache *ensure_paint_cache(wsap_editor_view *view)
{
    if (!view) return NULL;
    if (view->paint_cache) return view->paint_cache;
    struct wsap_editor_paint_cache *pc = calloc(1u, sizeof(*pc));
    if (!pc) return NULL;
    pc->tok_rev = UINT64_MAX;
    pc->primary_line_rev = UINT64_MAX;
    pc->structure_rev = UINT64_MAX;
    view->paint_cache = pc;
    return pc;
}

static inline uint64_t mix_u64(uint64_t h, uint64_t v)
{
    h ^= v + UINT64_C(0x9e3779b97f4a7c15) + (h << 6) + (h >> 2);
    return h;
}

static void destroy_paint_cache(struct wsap_editor_paint_cache *pc)
{
    if (!pc) return;
    free(pc->rows.starts);
    free(pc->fold_starts);
    free(pc->sticky_scopes);
    free(pc->minimap_rows);
    free(pc->tok_pool);
    free(pc->gutter_circles);
    free(pc->gutter_rects);
    free(pc->gutter_chevs);
    free(pc->gutter_nums);
    free(pc->layer1_rects);
    free(pc->layer2_rrects);
    free(pc->layer3_rects);
    free(pc->layer4_chevs);
    free(pc->layer5_ws_strips);
    free(pc->layer5b_rrects);
    free(pc->layer6_runs);
    free(pc->text_pool);
    free(pc->layer7_waves);
    free(pc->layer7_rects);
    free(pc->sorted_diags);
    free(pc->carets);
    free(pc);
}

static int compare_pc_diag_spans(const void *a, const void *b)
{
    const struct pc_diag_span *x = a;
    const struct pc_diag_span *y = b;
    if (x->start != y->start) {
        return x->start < y->start ? -1 : 1;
    }
    if (x->end != y->end) {
        return x->end < y->end ? -1 : 1;
    }
    return 0;
}

static void ensure_sorted_diags_cached(struct wsap_editor_paint_cache *pc,
                                       const struct editor_diagnostics *diagnostics,
                                       size_t diag_count)
{
    if (!pc) return;
    uint64_t gen = editor_diagnostics_generation(diagnostics);
    if (pc->sorted_diag_valid && pc->sorted_diag_gen == gen &&
        pc->sorted_diag_count == diag_count) {
        return;
    }
    pc->sorted_diag_count = 0u;
    pc->sorted_diag_max_len = 0u;
    pc->sorted_diag_gen = gen;
    pc->sorted_diag_valid = true;
    if (!diagnostics || diag_count == 0u) {
        return;
    }
    if (diag_count > pc->sorted_diag_cap) {
        if (diag_count > SIZE_MAX / sizeof(*pc->sorted_diags)) {
            pc->sorted_diag_valid = false;
            return;
        }
        struct pc_diag_span *grown = realloc(pc->sorted_diags,
                                             diag_count * sizeof(*pc->sorted_diags));
        if (!grown) {
            pc->sorted_diag_valid = false;
            return;
        }
        pc->sorted_diags = grown;
        pc->sorted_diag_cap = diag_count;
    }
    size_t out = 0u;
    uint64_t max_len = 0u;
    for (size_t i = 0u; i < diag_count; i++) {
        struct editor_diagnostic d;
        if (!editor_diagnostics_get(diagnostics, i, &d)) {
            continue;
        }
        uint64_t len = d.range.length > 0u ? d.range.length : 1u;
        uint64_t ds = d.range.start;
        uint64_t de = (UINT64_MAX - ds >= len) ? (ds + len) : UINT64_MAX;
        pc->sorted_diags[out++] = (struct pc_diag_span){
            .start = ds,
            .end = de,
            .severity = d.severity,
        };
        if (len > max_len) {
            max_len = len;
        }
    }
    if (out > 1u) {
        qsort(pc->sorted_diags, out, sizeof(*pc->sorted_diags), compare_pc_diag_spans);
    }
    pc->sorted_diag_count = out;
    pc->sorted_diag_max_len = max_len;
}

static struct run_counts run_counts(const struct wsap_editor_paint_cache *pc)
{
    return (struct run_counts){ pc->layer3_rect_count, pc->layer4_chev_count,
                                pc->layer5_ws_strip_count, pc->layer6_run_count };
}

static void set_run_counts(struct wsap_editor_paint_cache *pc, struct run_counts n)
{
    pc->layer3_rect_count = n.marks;
    pc->layer4_chev_count = n.arrows;
    pc->layer5_ws_strip_count = n.strips;
    pc->layer6_run_count = n.runs;
}

static bool fits_row(const struct editable_row *row, struct run_counts n)
{
    return n.marks == row->through.marks && n.arrows == row->through.arrows &&
           n.strips == row->through.strips && n.runs == row->through.runs;
}

static bool other_rows_unchanged(const wsap_editor_view *view, const struct editable_row *row,
                                 uint64_t layout, uint32_t primary_line, uint64_t revision)
{
    if (!row->valid || row->layout != layout) return false;
    if (row->revision == revision) return true;
    struct wsap_syntax_change change;
    return wsap_syntax_changed_lines(view->syntax, row->revision, &change) &&
           change.first == primary_line && change.new_after == primary_line + 1 &&
           change.old_after == change.new_after;
}

static void pc_reset_batches(struct wsap_editor_paint_cache *pc)
{
    pc->gutter_circle_count = 0u;
    pc->gutter_rect_count = 0u;
    pc->gutter_chev_count = 0u;
    pc->gutter_num_count = 0u;
    pc->layer1_rect_count = 0u;
    pc->layer2_rrect_count = 0u;
    set_run_counts(pc, (struct run_counts){0});
    pc->layer5b_rrect_count = 0u;
    pc->text_pool_len = 0u;
    pc->layer7_wave_count = 0u;
    pc->layer7_rect_count = 0u;
    pc->caret_count = 0u;
    pc->primary_rect = (wui_tk_rect2i){0};
    pc->first_byte = 0u;
}

static inline void pc_push_rect(struct pc_rect_op **arr, size_t *cnt, size_t *cap,
                                wui_tk_rect2i r, wui_tk_color c)
{
    if (c.a == 0u || r.width <= 0 || r.height <= 0) return;
    if (!wsap_array_grow((void **)arr, cap, *cnt + 1u, sizeof(**arr))) return;
    (*arr)[(*cnt)++] = (struct pc_rect_op){ r, c };
}

static inline void pc_push_rrect(struct pc_rrect_op **arr, size_t *cnt, size_t *cap,
                                 wui_tk_rect2i r, int radius, wui_tk_color c)
{
    if (c.a == 0u || r.width <= 0 || r.height <= 0) return;
    if (!wsap_array_grow((void **)arr, cap, *cnt + 1u, sizeof(**arr))) return;
    (*arr)[(*cnt)++] = (struct pc_rrect_op){ r, radius, c };
}

static inline void pc_push_circle(struct wsap_editor_paint_cache *pc,
                                  wui_tk_vec2i center, int radius, wui_tk_color c)
{
    if (c.a == 0u || radius <= 0) return;
    if (!wsap_array_grow((void **)&pc->gutter_circles, &pc->gutter_circle_cap,
                         pc->gutter_circle_count + 1u, sizeof(*pc->gutter_circles))) return;
    pc->gutter_circles[pc->gutter_circle_count++] = (struct pc_circle_op){ center, radius, c };
}

static inline void pc_push_fold_chev(struct wsap_editor_paint_cache *pc,
                                     int cx, int cy, bool collapsed, wui_tk_color c)
{
    if (c.a == 0u) return;
    if (!wsap_array_grow((void **)&pc->gutter_chevs, &pc->gutter_chev_cap,
                         pc->gutter_chev_count + 1u, sizeof(*pc->gutter_chevs))) return;
    pc->gutter_chevs[pc->gutter_chev_count++] = (struct pc_fold_chev_op){ cx, cy, collapsed, c };
}

static inline void pc_push_gnum(struct wsap_editor_paint_cache *pc,
                                int x, int y, int w, wui_tk_color c, bool bold,
                                const char *text, size_t len)
{
    if (c.a == 0u || len == 0u || len >= 16u) return;
    if (!wsap_array_grow((void **)&pc->gutter_nums, &pc->gutter_num_cap,
                         pc->gutter_num_count + 1u, sizeof(*pc->gutter_nums))) return;
    struct pc_gnum_op *op = &pc->gutter_nums[pc->gutter_num_count++];
    op->x = x;
    op->y = y;
    op->w = w;
    op->color = c;
    op->bold = bold;
    op->len = (uint8_t)len;
    memcpy(op->text, text, len);
    op->text[len] = '\0';
}

static inline void pc_push_tab_chev(struct wsap_editor_paint_cache *pc,
                                    const wui_tk_vec2f pts[3], float width, wui_tk_color c)
{
    if (c.a == 0u) return;
    if (!wsap_array_grow((void **)&pc->layer4_chevs, &pc->layer4_chev_cap,
                         pc->layer4_chev_count + 1u, sizeof(*pc->layer4_chevs))) return;
    struct pc_tab_chev_op *op = &pc->layer4_chevs[pc->layer4_chev_count++];
    op->pts[0] = pts[0];
    op->pts[1] = pts[1];
    op->pts[2] = pts[2];
    op->width = width;
    op->color = c;
}

static inline void pc_push_ws_strip(struct wsap_editor_paint_cache *pc,
                                    wui_tk_rect2i dst, wui_tk_rect2i uv)
{
    if (dst.width <= 0 || dst.height <= 0 || uv.width <= 0 || uv.height <= 0) return;
    if (!wsap_array_grow((void **)&pc->layer5_ws_strips, &pc->layer5_ws_strip_cap,
                         pc->layer5_ws_strip_count + 1u, sizeof(*pc->layer5_ws_strips))) return;
    pc->layer5_ws_strips[pc->layer5_ws_strip_count++] = (struct pc_ws_strip_op){ dst, uv };
}

static inline void pc_push_text_run(struct wsap_editor_paint_cache *pc,
                                    int x, int y, int w,
                                    const char *utf8, size_t len,
                                    wui_tk_color c, bool italic, bool bold)
{
    if (!utf8 || len == 0u || c.a == 0u) return;
    if (len > UINT32_MAX - pc->text_pool_len) return;
    uint32_t need_txt = pc->text_pool_len + (uint32_t)len;
    if (need_txt > pc->text_pool_cap &&
        !wsap_array_grow((void **)&pc->text_pool, &pc->text_pool_cap,
                         need_txt < 4096u ? 4096u : need_txt, 1)) return;
    if (!wsap_array_grow((void **)&pc->layer6_runs, &pc->layer6_run_cap,
                         pc->layer6_run_count + 1u, sizeof(*pc->layer6_runs))) return;
    uint32_t off = pc->text_pool_len;
    memcpy(pc->text_pool + off, utf8, len);
    pc->text_pool_len = need_txt;
    pc->layer6_runs[pc->layer6_run_count++] = (wui_tk_scene_text_span){
        .x = x,
        .y = y,
        .width = w > 1 ? w : 1,
        .text_offset = off,
        .text_len = (uint32_t)len,
        .color = c,
        .italic = italic,
        .weight = bold ? 700u : 400u,
        .role = bold ? WUI_TK_FONT_MONO_BOLD : WUI_TK_FONT_MONO,
    };
}

static size_t line_tokens(const wsap_editor_view *view, uint32_t line, uint32_t start,
                          uint32_t length, const char *bytes, struct wsap_tok out[256])
{
    if (view->decor) return view->decor->tokens(view->decor->ud, view, line, bytes, length, out, 256u);
    return wsap_syntax_tokens_for_line(view->syntax, line, start, length, bytes, out, 256u);
}

static struct wsap_row_info row_info(const wsap_editor_view *view, uint32_t line)
{
    struct wsap_row_info info = {0};
    if (view->decor) view->decor->row(view->decor->ud, view, line, &info);
    return info;
}

static void reset_token_pool(struct wsap_editor_paint_cache *pc)
{
    pc->tok_pool_used = 0;
    if (++pc->tok_gen == 0) {
        memset(pc->tok_slots, 0, sizeof(pc->tok_slots));
        pc->tok_gen = 1;
    }
}

static bool is_wrap_break_byte(unsigned char c)
{
    return c == ' ' || c == '\t' || c == '-' || c == '/' || c == ',' || c == ';' ||
           c == ')' || c == ']' || c == '}';
}

/* A printable edit within a line preserves every known printable row.
 * Inserting between CR and LF exposes a previously hidden CR. */
static bool preserves_ascii_lines(const struct editor_text *text, struct wsap_editor_paint_cache *pc)
{
    struct editor_text_change change;
    if (!editor_text_change_since(text, pc->ascii_revision, &change) ||
        change.removed_tail != change.old_end - change.start)
        return false;
    uint64_t inserted = change.new_end - change.start;
    if (!inserted)
        return true;
    size_t length;
    const char *bytes = editor_text_span(text, change.start, &length);
    char prev;
    if (length < inserted || !is_printable_ascii_run(bytes, (size_t)inserted) ||
        (change.start && (!editor_text_copy(text, change.start - 1, 1, &prev) || prev == '\r')))
        return false;
    if (pc->unbroken) {
        for (size_t i = 0; i < inserted; ++i) {
            if (is_wrap_break_byte((unsigned char)bytes[i])) {
                pc->unbroken = 0;
                break;
            }
        }
    }
    return true;
}

static bool printable_line(struct wsap_editor_paint_cache *pc, const struct editor_text *text,
                           uint32_t line, const char *bytes, size_t length)
{
    uint64_t revision = editor_text_revision(text);
    if (pc->ascii_revision != revision) {
        if (!preserves_ascii_lines(text, pc)) {
            memset(pc->ascii_lines, 0, sizeof(pc->ascii_lines));
            pc->unbroken = 0;
        }
        pc->ascii_revision = revision;
    }
    size_t slot = line % (sizeof(pc->ascii_lines) / sizeof(pc->ascii_lines[0]));
    if (pc->ascii_lines[slot] == line + 1)
        return true;
    if (!editor_text_printable_ascii(text, bytes, length))
        return false;
    pc->ascii_lines[slot] = line + 1;
    pc->unbroken &= ~(UINT32_C(1) << slot);
    return true;
}

static void shift_token_slots(struct wsap_editor_paint_cache *pc, struct wsap_syntax_change change)
{
    /* A moved line can occupy another line's old slot, including across
     * the end of the table. Transfer each pool allocation at most once. */
    struct wsap_tok_cache_slot old[WSAP_TOK_CACHE_SLOTS];
    memcpy(old, pc->tok_slots, sizeof(old));
    memset(pc->tok_slots, 0, sizeof(old));
    for (size_t i = 0; i < WSAP_TOK_CACHE_SLOTS; ++i) {
        struct wsap_tok_cache_slot slot = old[i];
        if (slot.gen != pc->tok_gen || slot.line_idx == UINT32_MAX) continue;
        if (slot.line_idx >= change.first) {
            if (slot.line_idx < change.old_after) continue;
            slot.line_idx = slot.line_idx - change.old_after + change.new_after;
        }
        pc->tok_slots[slot.line_idx & WSAP_TOK_CACHE_MASK] = slot;
    }
}

static void update_token_cache(wsap_editor_view *view, struct wsap_editor_paint_cache *pc,
                               enum wsap_lang lang, uint64_t doc_rev)
{
    struct wsap_syntax_change change;
    if (view->decor || pc->tok_rev == UINT64_MAX || pc->tok_lang != lang ||
        !wsap_syntax_changed_lines(view->syntax, pc->tok_text_rev, &change)) {
        reset_token_pool(pc);
    } else if (change.old_after != change.new_after) {
        shift_token_slots(pc, change);
    } else if (change.new_after - change.first >= WSAP_TOK_CACHE_SLOTS) {
        reset_token_pool(pc);
    } else {
        for (uint32_t i = change.first; i < change.new_after; ++i) {
            struct wsap_tok_cache_slot *slot = &pc->tok_slots[i & WSAP_TOK_CACHE_MASK];
            if (slot->line_idx == i)
                slot->line_idx = UINT32_MAX;
        }
    }
    pc->tok_rev = doc_rev;
    pc->tok_lang = lang;
    pc->tok_text_rev = editor_text_revision(editor_document_text(view->doc));
}

static const struct wsap_tok *get_line_tokens_cached(wsap_editor_view *view,
                                                     uint64_t doc_rev,
                                                     uint32_t line_idx,
                                                     uint32_t line_start,
                                                     uint32_t line_len,
                                                     const char *bytes,
                                                     struct wsap_tok fallback[256],
                                                     size_t *out_count)
{
    *out_count = 0;
    if (!view->syntax || !line_len)
        return NULL;
    enum wsap_lang lang = wsap_syntax_lang(view->syntax);
    if (!view->decor && lang == WSAP_LANG_PLAIN)
        return NULL;
    struct wsap_editor_paint_cache *pc = view->paint_cache;
    if (pc->tok_rev != doc_rev || pc->tok_lang != lang)
        update_token_cache(view, pc, lang, doc_rev);
    struct wsap_tok_cache_slot *slot = &pc->tok_slots[line_idx & WSAP_TOK_CACHE_MASK];
    if (slot->gen == pc->tok_gen && slot->line_idx == line_idx) {
        *out_count = slot->count;
        return slot->count ? pc->tok_pool + slot->offset : NULL;
    }
    size_t n = line_tokens(view, line_idx, line_start, line_len, bytes, fallback);
    *out_count = n;
    /* An invalidated line keeps its storage until the pool is reset. */
    if (slot->gen != pc->tok_gen || n > slot->capacity) {
        if (pc->tok_pool_used + n > WSAP_TOK_POOL_LIMIT)
            reset_token_pool(pc);
        uint32_t need = pc->tok_pool_used + (uint32_t)n;
        if (need > pc->tok_pool_cap) {
            uint32_t cap = pc->tok_pool_cap ? pc->tok_pool_cap * 2 : 256;
            while (cap < need) cap *= 2;
            struct wsap_tok *grown = realloc(pc->tok_pool, (size_t)cap * sizeof(*grown));
            if (!grown) return fallback;
            pc->tok_pool = grown;
            pc->tok_pool_cap = cap;
        }
        slot->gen = pc->tok_gen;
        slot->capacity = (uint16_t)n;
        slot->offset = pc->tok_pool_used;
        pc->tok_pool_used = need;
    }
    slot->line_idx = line_idx;
    slot->count = (uint16_t)n;
    if (!n) return NULL;
    memcpy(pc->tok_pool + slot->offset, fallback, n * sizeof(*fallback));
    return pc->tok_pool + slot->offset;
}

static bool is_sticky_scope_kind(uint8_t kind)
{
    return kind == WSAP_SYM_FUNCTION || kind == WSAP_SYM_METHOD ||
           kind == WSAP_SYM_STRUCT || kind == WSAP_SYM_ENUM ||
           kind == WSAP_SYM_CLASS || kind == WSAP_SYM_INTERFACE ||
           kind == WSAP_SYM_MODULE || kind == WSAP_SYM_HEADING ||
           kind == WSAP_SYM_SECTION;
}

static int compare_fold_starts(const void *left, const void *right)
{
    uint32_t a = *(const uint32_t *)left, b = *(const uint32_t *)right;
    return (a > b) - (a < b);
}

static void ensure_view_outline(wsap_editor_view *view, enum wsap_lang lang,
                                uint32_t first, uint32_t after)
{
    struct wsap_editor_paint_cache *pc = view->paint_cache;
    if (pc->outline_lang == lang && pc->outline_first <= first &&
        pc->outline_after >= after) return;

    /* Keep a margin for scrolling without scanning distant subtrees. */
    first = first > 32 ? first - 32 : 0;
    after = after <= UINT32_MAX - 32 ? after + 32 : UINT32_MAX;
    struct wsap_syntax_outline outline = wsap_syntax_view_outline(view->syntax, first, after);
    pc->sticky_valid = false;
    pc->fold_start_count = pc->sticky_scope_count = 0;
    pc->outline_after = 0;
    bool sorted = true;
    for (size_t i = 0; i < outline.fold_count; ++i) {
        const struct wsap_syntax_fold *fold = &outline.folds[i];
        uint32_t start = fold->start_line;
        if (start < first || start >= after || fold->end_line <= start) continue;
        size_t n = pc->fold_start_count;
        if (!wsap_array_grow((void **)&pc->fold_starts, &pc->fold_start_cap, n + 1,
                             sizeof(*pc->fold_starts))) return;
        if (n && pc->fold_starts[n - 1] > start) sorted = false;
        pc->fold_starts[pc->fold_start_count++] = start;
    }
    if (!sorted)
        qsort(pc->fold_starts, pc->fold_start_count, sizeof(*pc->fold_starts), compare_fold_starts);
    for (size_t i = 0; i < outline.symbol_count; ++i) {
        const struct wsap_symbol *sym = &outline.symbols[i];
        if (sym->start_line >= after || sym->end_line < first ||
            sym->end_line <= sym->start_line || !is_sticky_scope_kind(sym->kind)) continue;
        if (!wsap_array_grow((void **)&pc->sticky_scopes, &pc->sticky_scope_cap,
                             pc->sticky_scope_count + 1, sizeof(*pc->sticky_scopes))) return;
        pc->sticky_scopes[pc->sticky_scope_count++] = (struct wsap_sticky_scope_span){
            .start_line = sym->start_line, .end_line = sym->end_line,
        };
    }
    pc->outline_first = first;
    pc->outline_after = after;
    pc->outline_lang = lang;
}

static bool ensure_ws_dot_strip(wsap_editor_view *view, int dot_sz,
                                float space_w, wui_tk_color color,
                                wui_tk_image_ref *out_ref)
{
    if (dot_sz <= 0 || space_w < 1.0f || color.a == 0u) return false;
    uint32_t argb = color_to_premul_argb32(color);
    if (view->ws_dot_pixels &&
        view->ws_dot_tex_h == dot_sz &&
        view->ws_dot_space_w == space_w &&
        view->ws_dot_argb == argb &&
        view->ws_dot_max_cols > 0) {
        *out_ref = (wui_tk_image_ref){
            .pixels = view->ws_dot_pixels,
            .size = { view->ws_dot_tex_w, view->ws_dot_tex_h },
            .gen = view->ws_dot_tex_gen,
        };
        return true;
    }
    int max_cols = 64;
    while (max_cols > 1) {
        int last_dx = (int)((float)(max_cols - 1) * space_w +
                            (space_w - (float)dot_sz) * 0.5f + 0.5f);
        if (last_dx + dot_sz <= 4096) break;
        max_cols /= 2;
    }
    int last_dx = (int)((float)(max_cols - 1) * space_w +
                        (space_w - (float)dot_sz) * 0.5f + 0.5f);
    int tex_w = last_dx + dot_sz;
    if (tex_w <= 0) return false;
    size_t count = (size_t)tex_w * (size_t)dot_sz;
    uint32_t *buf = realloc(view->ws_dot_pixels, count * sizeof(uint32_t));
    if (!buf) return false;
    memset(buf, 0, count * sizeof(uint32_t));
    for (int k = 0; k < max_cols; k++) {
        int dx = (int)((float)k * space_w + (space_w - (float)dot_sz) * 0.5f + 0.5f);
        if (dx < 0) dx = 0;
        int x1 = dx + dot_sz;
        if (x1 > tex_w) x1 = tex_w;
        for (int y = 0; y < dot_sz; y++) {
            uint32_t *row = buf + (size_t)y * (size_t)tex_w;
            for (int x = dx; x < x1; x++) {
                row[x] = argb;
            }
        }
    }
    view->ws_dot_pixels = buf;
    view->ws_dot_tex_w = tex_w;
    view->ws_dot_tex_h = dot_sz;
    view->ws_dot_max_cols = max_cols;
    view->ws_dot_space_w = space_w;
    view->ws_dot_argb = argb;
    view->ws_dot_tex_gen = next_image_gen();
    *out_ref = (wui_tk_image_ref){
        .pixels = view->ws_dot_pixels,
        .size = { view->ws_dot_tex_w, view->ws_dot_tex_h },
        .gen = view->ws_dot_tex_gen,
    };
    return true;
}

struct gutter_layout {
    int column_w; /* Distance between the right edges of two number columns. */
    int bp_cx;
    int num_left_x;
    int num_right_x;
    int fold_x;
    int fold_w;
    int mark_x; /* The bar of a change, or of the selected rows with decor. */
    int gutter_w;
    int text_x0;
};

static struct gutter_layout compute_gutter_layout(const wsap_editor_view *view)
{
    struct gutter_layout gl = { 0 };
    if (view->decor) {
        int cell = view->cell_w > 0 ? view->cell_w : 8;
        gl.num_left_x = gl.num_right_x = editor_px(view, 8);
        if (view->line_numbers) {
            uint32_t cols = view->decor->columns > 0u ? view->decor->columns : 1u;
            int digits = 2;
            for (uint32_t n = view->decor->max_number; n >= 100u; n /= 10u) digits++;
            gl.column_w = digits * cell + editor_px(view, 8);
            gl.num_right_x += digits * cell + (int)(cols - 1u) * gl.column_w;
        }
        gl.fold_x = gl.num_right_x + editor_px(view, 4);
        gl.fold_w = wui_tk_max_i32(cell, editor_px(view, 10));
        gl.mark_x = gl.fold_x + gl.fold_w + editor_px(view, 2);
        gl.gutter_w = gl.mark_x + editor_px(view, 2);
        gl.text_x0 = gl.gutter_w + editor_px(view, 3);
        return gl;
    }
    gl.bp_cx = editor_px(view, 10);
    gl.num_left_x = editor_px(view, 16);
    gl.fold_w = editor_px(view, 10);
    if (!view->doc || view->line_numbers == 0u) {
        gl.num_right_x = 0;
        gl.fold_x = gl.num_left_x;
    } else {
        uint32_t total = editor_text_line_count(editor_document_text(view->doc));
        int digits = 2;
        while (total >= 100u && digits < 7) {
            total /= 10u;
            digits++;
        }
        int cw = view->cell_w > 0 ? view->cell_w : 8;
        gl.num_right_x = gl.num_left_x + digits * cw;
        gl.fold_x = gl.num_right_x + editor_px(view, 1);
    }
    gl.gutter_w = gl.fold_x + gl.fold_w;
    gl.text_x0 = gl.gutter_w + editor_px(view, 2);
    return gl;
}

static void draw_fold_chevron(wui_tk_paint_context *paint, const wsap_editor_view *view,
                              int cx, int cy, bool collapsed, wui_tk_color color)
{
    int side = editor_px(view, 12);
    wsap_icon_id id = collapsed ? WSAP_ICON_CHEVRON_RIGHT_SMALL : WSAP_ICON_CHEVRON_DOWN_SMALL;
    wui_tk_rect2i box = { cx - side / 2, cy - side / 2, side, side };
    if (wsap_icon_paint(view->icon_cache, paint, id, box, color)) return;
    float scale = view->mono.scale;
    wui_tk_vec2f pts[3];
    if (collapsed) {
        pts[0] = (wui_tk_vec2f){ (float)cx - 1.5f * scale, (float)cy - 3.5f * scale };
        pts[1] = (wui_tk_vec2f){ (float)cx + 2.0f * scale, (float)cy };
        pts[2] = (wui_tk_vec2f){ (float)cx - 1.5f * scale, (float)cy + 3.5f * scale };
    } else {
        pts[0] = (wui_tk_vec2f){ (float)cx - 3.5f * scale, (float)cy - 1.5f * scale };
        pts[1] = (wui_tk_vec2f){ (float)cx,        (float)cy + 2.0f * scale };
        pts[2] = (wui_tk_vec2f){ (float)cx + 3.5f * scale, (float)cy - 1.5f * scale };
    }
    wui_tk_scene_style st = {
        .color = color,
        .blend = WUI_TK_BLEND_PREMUL,
        .xform = wui_tk_xform_identity(),
    };
    (void)wui_tk_scene_add_path_px(paint->scene, pts, 3u, false, false, 1.25f * scale, &st);
}

static uint32_t byte_col_to_visual_col(const char *line, uint64_t len,
                                       uint64_t byte_col, uint32_t tab_size)
{
    if (tab_size == 0u) tab_size = 4u;
    uint32_t vcol = 0u;
    uint64_t i = 0u;
    while (i < len && i < byte_col) {
        unsigned char c = (unsigned char)line[i];
        if (c == '\t') {
            vcol += tab_size - (vcol % tab_size);
            i++;
        } else if ((c & 0xC0u) == 0x80u) {
            i++;
        } else {
            vcol++;
            if (c < 0x80u) i += 1u;
            else if ((c & 0xE0u) == 0xC0u) i += 2u;
            else if ((c & 0xF0u) == 0xE0u) i += 3u;
            else i += 4u;
        }
    }
    return vcol;
}

struct line_buffer {
    char *heap;
    char local[512];
};

static const char *read_line(const struct editor_text *text, uint32_t index,
                             struct editor_line *line, struct line_buffer *buffer)
{
    if (!editor_text_line(text, index, line)) {
        buffer->heap = NULL;
        return NULL;
    }
    return editor_text_read(text, line->start, line->length, buffer->local,
                            sizeof(buffer->local), &buffer->heap);
}

static bool has_fold_candidate_starting(const wsap_editor_view *view, uint32_t line,
                                        uint32_t *out_end)
{
    if (!view->fold_candidates) {
        return false;
    }
    /* fold_candidates is kept sorted ascending by start_line. */
    size_t lo = 0u, hi = view->fold_candidate_count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2u;
        if (view->fold_candidates[mid].start_line < line) {
            lo = mid + 1u;
        } else {
            hi = mid;
        }
    }
    if (lo < view->fold_candidate_count &&
        view->fold_candidates[lo].start_line == line &&
        view->fold_candidates[lo].end_line > line) {
        if (out_end) *out_end = view->fold_candidates[lo].end_line;
        return true;
    }
    return false;
}

static float measure_segment_px(const wsap_editor_view *view,
                                const char *utf8, size_t len, bool bold, bool italic)
{
    if (!utf8 || len == 0u) return 0.0f;
    int style_idx = (bold ? 1 : 0) | (italic ? 2 : 0);
    if (view->mono_ascii_uniform[style_idx] &&
        is_printable_ascii_run(utf8, len)) {
        return (float)len * view->mono_ascii_adv_px[style_idx];
    }
    int cw = view->cell_w > 0 ? view->cell_w : 8;
    wui_tk_font_text_style font = wsap_mono_font(&view->mono, &view->widget, view->font_size_px, bold, italic);
    return wui_tk_measure_font_px(view->fonts, wui_tk_str_from(utf8, len), &font,
                                  (wui_tk_grid_text_style){ .advance = cw }).x;
}

static float space_advance_px(const wsap_editor_view *view)
{
    if (view->space_w_px >= 1.0f) {
        return view->space_w_px;
    }
    float sw = measure_segment_px(view, " ", 1u, false, false);
    if (sw >= 1.0f) return sw;
    return (float)(view->cell_w > 0 ? view->cell_w : 8);
}

#define WSAP_MAX_LINE_HINTS 16u
#define WSAP_INLAY_PAD_X 3
#define WSAP_INLAY_GAP_BEFORE 2
#define WSAP_INLAY_GAP_AFTER 3

struct span_inlay_hint {
    uint64_t rel_byte;
    float gap_before;
    float pill_w;
    float total_adv;
    uint8_t kind;
    const char *label;
    size_t label_len;
};

static size_t collect_span_inlay_hints(const wsap_editor_view *view,
                                       uint32_t line,
                                       uint64_t span_s,
                                       uint64_t span_e,
                                       bool is_last_wrap,
                                       struct wsap_inlay_hint raw_buf[WSAP_MAX_LINE_HINTS],
                                       struct span_inlay_hint out[WSAP_MAX_LINE_HINTS])
{
    if (!view || !view->show_inlay_hints || view->inlay_hints.count == 0u) {
        return 0u;
    }
    size_t nh = wsap_inlay_hints_for_line(&view->inlay_hints, line, raw_buf,
                                          WSAP_MAX_LINE_HINTS);
    if (nh == 0u) {
        return 0u;
    }
    size_t count = 0u;
    for (size_t i = 0u; i < nh && count < WSAP_MAX_LINE_HINTS; i++) {
        uint64_t hcol = raw_buf[i].byte_col;
        if (hcol < span_s || (is_last_wrap ? hcol > span_e : hcol >= span_e)) {
            continue;
        }
        size_t llen = strlen(raw_buf[i].label);
        if (llen == 0u) {
            continue;
        }
        uint64_t rel_b = hcol - span_s;
        float text_w = measure_segment_px(view, raw_buf[i].label, llen, false, true);
        float gap_before = rel_b > 0u ? editor_px(view, WSAP_INLAY_GAP_BEFORE) : 0.0f;
        float pill_w = text_w + editor_px(view, WSAP_INLAY_PAD_X) * 2.0f;
        struct span_inlay_hint item = {
            .rel_byte = rel_b,
            .gap_before = gap_before,
            .pill_w = pill_w,
            .total_adv = gap_before + pill_w + editor_px(view, WSAP_INLAY_GAP_AFTER),
            .kind = raw_buf[i].kind,
            .label = raw_buf[i].label,
            .label_len = llen,
        };
        /* Insertion-sort stably by rel_byte so painting, wrapping, and hit-testing agree. */
        size_t pos = count;
        while (pos > 0u && out[pos - 1u].rel_byte > item.rel_byte) {
            out[pos] = out[pos - 1u];
            pos--;
        }
        out[pos] = item;
        count++;
    }
    return count;
}

static float inlay_advance_at(const struct span_inlay_hint *sh, size_t nsh,
                              uint64_t rel_byte, bool include_at)
{
    float adv = 0.0f;
    for (size_t i = 0u; i < nsh; i++) {
        if (include_at ? (sh[i].rel_byte <= rel_byte) : (sh[i].rel_byte < rel_byte)) {
            adv += sh[i].total_adv;
        } else {
            break;
        }
    }
    return adv;
}

/* A parameter hint belongs to the text after it, and any other hint to the text
 * before it. A bar caret stands between a hint and the text that the hint belongs
 * to only if there is no other choice. A block caret covers the character at byte_col. */
static bool caret_after_hint(enum wsap_inlay_kind kind, bool at_end, bool block)
{
    return !at_end && (block || kind == WSAP_INLAY_PARAMETER);
}

/* Returns how many of the hints a caret at byte_col has on its left. */
static size_t hints_before_caret(const struct span_inlay_hint *sh, size_t nsh,
                                 uint64_t byte_col, bool at_end, bool block)
{
    size_t count = 0u;
    for (size_t i = 0u; i < nsh && sh[i].rel_byte <= byte_col; i++) {
        if (sh[i].rel_byte < byte_col || caret_after_hint(sh[i].kind, at_end, block)) count = i + 1u;
    }
    return count;
}

/* Computes the pixel offset from the line origin for byte_col using the same
 * token boundaries, tab stops, inlay hints, and shaped advances as editor_paint(). */
static int line_byte_to_x_px_h(const wsap_editor_view *view,
                               const char *bytes, uint64_t len,
                               const struct wsap_tok *toks, size_t ntoks,
                               uint64_t target_byte, uint32_t tab_size,
                               const struct span_inlay_hint *sh, size_t nsh,
                               bool include_hint_at_target)
{
    if (target_byte > len) target_byte = len;
    if ((!bytes || len == 0u) && nsh == 0u) return 0;
    if (nsh == 0u && view->mono_all_styles_uniform &&
        (target_byte <= 8192 ? is_printable_ascii_run(bytes, (size_t)target_byte) :
         editor_text_printable_ascii(editor_document_text(view->doc), bytes, (size_t)target_byte))) {
        return (int)((float)target_byte * view->mono_ascii_adv_px[0] + 0.5f);
    }
    if (tab_size == 0u) tab_size = 4u;

    float space_w = space_advance_px(view);
    float cur_x = 0.0f;
    size_t pos_b = 0u;
    size_t ti = 0u;
    size_t shi = 0u;
    uint32_t vcol = 0u;

    while (pos_b < (size_t)len && pos_b < (size_t)target_byte) {
        while (shi < nsh && sh[shi].rel_byte <= pos_b) {
            cur_x += sh[shi].total_adv;
            shi++;
        }
        while (ti < ntoks && (size_t)(toks[ti].start + toks[ti].len) <= pos_b) {
            ti++;
        }
        uint8_t tkind = WSAP_TOK_DEFAULT;
        size_t run_end = (size_t)len;
        if (ti < ntoks) {
            if (pos_b < toks[ti].start) {
                run_end = toks[ti].start;
            } else {
                tkind = toks[ti].kind < 20u ? toks[ti].kind : 0u;
                run_end = (size_t)toks[ti].start + (size_t)toks[ti].len;
                if (run_end > (size_t)len) run_end = (size_t)len;
            }
        }
        if (shi < nsh && sh[shi].rel_byte < run_end) {
            run_end = (size_t)sh[shi].rel_byte;
        }
        bool italic = (tkind == WSAP_TOK_COMMENT || tkind == WSAP_TOK_EMPHASIS);
        bool bold = (tkind == WSAP_TOK_HEADING);
        size_t seg_start = pos_b;
        while (seg_start < run_end && seg_start < (size_t)target_byte) {
            if (bytes[seg_start] == '\t') {
                uint32_t adv = tab_size - (vcol % tab_size);
                vcol += adv;
                cur_x += (float)adv * space_w;
                seg_start++;
                continue;
            }
            size_t seg_end = seg_start + segment_length(bytes + seg_start, run_end - seg_start,
                                                         view->mono_all_styles_uniform);
            if ((size_t)target_byte < seg_end) {
                cur_x += measure_segment_px(view, bytes + seg_start,
                                            (size_t)target_byte - seg_start, bold, italic);
                return (int)(cur_x + 0.5f);
            }
            cur_x += measure_segment_px(view, bytes + seg_start,
                                        seg_end - seg_start, bold, italic);
            vcol += byte_col_to_visual_col(bytes + seg_start, seg_end - seg_start,
                                           seg_end - seg_start, tab_size);
            seg_start = seg_end;
        }
        pos_b = run_end;
    }
    while (shi < nsh && (include_hint_at_target
                         ? (sh[shi].rel_byte <= target_byte)
                         : (sh[shi].rel_byte < target_byte))) {
        cur_x += sh[shi].total_adv;
        shi++;
    }
    return (int)(cur_x + 0.5f);
}

static uint64_t byte_col_from_x_px_h(const wsap_editor_view *view,
                                     const char *bytes, uint64_t len,
                                     float rel_x, uint32_t tab_size, bool on_cell,
                                     const struct span_inlay_hint *sh, size_t nsh)
{
    if (!bytes || len == 0u || rel_x <= 0.0f) return 0u;
    /* Block carets target the cell under the pointer. Insertion points
     * and selection endpoints use the closest boundary instead. */
    const bool uniform = !nsh && view->mono_ascii_uniform[0];
    if (tab_size == 0u) tab_size = 4u;
    float space_w = space_advance_px(view);
    float cur_x = 0.0f;
    uint32_t vcol = 0u;
    uint64_t i = 0u;
    size_t shi = 0u;

    while (i < len) {
        while (shi < nsh && sh[shi].rel_byte <= i) {
            if (rel_x < cur_x + sh[shi].total_adv) {
                return i;
            }
            cur_x += sh[shi].total_adv;
            shi++;
        }
        if (uniform && (unsigned char)bytes[i] - 0x20u <= 0x5eu) {
            size_t count = editor_printable_ascii_prefix(bytes + i, (size_t)(len - i));
            float adv = view->mono_ascii_adv_px[0];
            float end = cur_x + (float)count * adv;
            if (rel_x < (on_cell ? roundf(end) : end)) {
                float at = fmaxf(rel_x - cur_x, 0.0f) / adv;
                uint64_t col = (uint64_t)(at + (on_cell ? 0.0f : 0.5f));
                if (on_cell) {
                    if (col >= count) return i + count - 1;
                    if (rel_x >= roundf(cur_x + (float)(col + 1) * adv)) ++col;
                }
                return i + (col > count ? count : col);
            }
            i += count;
            cur_x = end;
            vcol += (uint32_t)count;
            continue;
        }
        if (bytes[i] == '\t') {
            uint32_t adv = tab_size - (vcol % tab_size);
            float w = (float)adv * space_w;
            if (on_cell ? rel_x < roundf(cur_x + w) : rel_x < cur_x + w * 0.5f) return i;
            cur_x += w;
            vcol += adv;
            i++;
            continue;
        }
        uint64_t next = i + 1u;
        while (next < len && ((unsigned char)bytes[next] & 0xC0u) == 0x80u) {
            next++;
        }
        float w = measure_segment_px(view, bytes + i, (size_t)(next - i), false, false);
        if (on_cell ? rel_x < roundf(cur_x + w) : rel_x < cur_x + w * 0.5f) return i;
        cur_x += w;
        vcol++;
        i = next;
    }
    if (on_cell) {
        i = len - 1u;
        while (i > 0u && ((unsigned char)bytes[i] & 0xC0u) == 0x80u) i--;
        return i;
    }
    return len;
}

struct wrap_span {
    uint64_t byte_start;
    uint64_t byte_end;
};

#define WSAP_WRAP_SCAN_LINE_CAP 4000u

#define WSAP_MINIMAP_W 72
#define WSAP_MINIMAP_MIN_VIEW_W 640
#define WSAP_MINIMAP_MIN_VIEW_H 80

static bool minimap_should_show(const wsap_editor_view *view, int bounds_w, int bounds_h)
{
    return view && view->show_minimap && view->doc &&
           bounds_w >= editor_px(view, WSAP_MINIMAP_MIN_VIEW_W) &&
           bounds_h >= editor_px(view, WSAP_MINIMAP_MIN_VIEW_H);
}

static int minimap_width_px(const wsap_editor_view *view, int bounds_w, int bounds_h)
{
    return minimap_should_show(view, bounds_w, bounds_h) ? editor_px(view, WSAP_MINIMAP_W) : 0;
}

static int editor_wrap_width_px(const wsap_editor_view *view, int bounds_w)
{
    struct gutter_layout gl = compute_gutter_layout(view);
    int mm_w = minimap_width_px(view, bounds_w, view->widget.bounds.height);
    /* Always reserve the vertical scrollbar lane while wrapping so line breaks do not oscillate
     * when total visual rows cross page_lines. */
    int w = bounds_w - mm_w - gl.text_x0 - view->scrollbar_lane - editor_px(view, 6);
    return w > 24 ? w : 24;
}

struct wrap_output {
    struct wrap_span *stack;
    struct wrap_span **spans;
    size_t count, cap;
};

/* Counting rows for the scrollbar does not require storing any spans. */
static bool wrap_push(struct wrap_output *out, uint64_t start, uint64_t end)
{
    if (out->spans) {
        if (out->count == out->cap) {
            if (out->cap > SIZE_MAX / 2 / sizeof(struct wrap_span)) return false;
            bool stack = *out->spans == out->stack;
            size_t cap = out->cap * 2;
            struct wrap_span *next = realloc(stack ? NULL : *out->spans, cap * sizeof(*next));
            if (!next) return false;
            if (stack) memcpy(next, out->stack, out->count * sizeof(*next));
            *out->spans = next;
            out->cap = cap;
        }
        (*out->spans)[out->count] = (struct wrap_span){start, end};
    }
    ++out->count;
    return true;
}

static size_t wrap_ascii(struct wrap_output *out, const char *bytes, size_t len,
                         float space_w, float max_w, struct wsap_editor_paint_cache *pc,
                         uint32_t line)
{
    if ((float)(len + 1) * space_w <= max_w) {
        wrap_push(out, 0, len);
        return 1;
    }
    /* Match the fractional additions of the tab and Unicode path exactly.
     * The same column limit applies to every row on this line. */
    size_t cols = 1;
    float x = space_w;
    while (cols < len && x + space_w <= max_w) {
        ++cols;
        x += space_w;
    }
    uint32_t bit = UINT32_C(1) << (line % 32);
    bool unbroken = pc && (pc->unbroken & bit);
    if (unbroken && !out->spans) return 1 + (len - 1) / cols;
    size_t start = 0;
    bool saw_break = false;
    while (len - start > cols) {
        size_t cut = start + cols;
        if (!unbroken) {
            while (cut > start && !is_wrap_break_byte((unsigned char)bytes[cut - 1])) --cut;
            if (cut == start) cut += cols;
            else saw_break = true;
        }
        if (!wrap_push(out, start, cut)) return out->count;
        start = cut;
    }
    if (pc && !unbroken && !saw_break) {
        /* Future edits can move a break from the last row into an earlier one. */
        size_t i = start;
        while (i < len && !is_wrap_break_byte((unsigned char)bytes[i])) ++i;
        if (i == len) pc->unbroken |= bit;
    }
    wrap_push(out, start, len);
    return out->count;
}

static size_t compute_line_wrap_spans_alloc(const wsap_editor_view *view,
                                            uint32_t line_idx,
                                            const char *bytes,
                                            uint64_t len,
                                            int wrap_w_px,
                                            uint32_t tab_sz,
                                            struct wrap_span *stack_buf,
                                            size_t stack_cap,
                                            struct wrap_span **out_spans)
{
    if (!view->soft_wrap || wrap_w_px < 24 || !bytes || len == 0u) {
        if (out_spans) {
            stack_buf[0] = (struct wrap_span){ 0u, len };
            *out_spans = stack_buf;
        }
        return 1u;
    }
    if (tab_sz == 0u) tab_sz = 4u;
    float space_w = space_advance_px(view);
    float max_w = (float)wrap_w_px;
    struct wsap_inlay_hint raw_hints[WSAP_MAX_LINE_HINTS];
    struct span_inlay_hint sh[WSAP_MAX_LINE_HINTS];
    size_t nsh = collect_span_inlay_hints(view, line_idx, 0u, len, true, raw_hints, sh);
    size_t shi = 0u;

    if (out_spans) *out_spans = stack_buf;
    struct wrap_output out = {stack_buf, out_spans, 0, stack_cap};
    if (!nsh) {
        struct wsap_editor_paint_cache *pc = len > 1024 && line_idx != UINT32_MAX
            ? view->paint_cache : NULL;
        if (pc ? printable_line(pc, editor_document_text(view->doc), line_idx, bytes, (size_t)len)
               : is_printable_ascii_run(bytes, (size_t)len))
            return wrap_ascii(&out, bytes, (size_t)len, space_w, max_w, pc, line_idx);
    }

    uint64_t row_start = 0u;
    uint32_t vcol = 0u;
    float cur_x = 0.0f;
    uint64_t last_break = 0u;
    bool has_break = false;
    uint64_t i = 0u;

    while (i < len) {
        float hint_adv = 0.0f;
        size_t next_shi = shi;
        while (next_shi < nsh && sh[next_shi].rel_byte <= i) {
            hint_adv += sh[next_shi].total_adv;
            next_shi++;
        }
        uint64_t next = i + 1u;
        float adv_w = 0.0f;
        uint32_t next_vcol = vcol;
        unsigned char c = (unsigned char)bytes[i];
        if (c == '\t') {
            uint32_t adv = tab_sz - (vcol % tab_sz);
            adv_w = (float)adv * space_w;
            next_vcol = vcol + adv;
        } else {
            while (next < len && ((unsigned char)bytes[next] & 0xC0u) == 0x80u) {
                next++;
            }
            if (c < 0x80u && next == i + 1u) {
                adv_w = space_w;
            } else {
                adv_w = measure_segment_px(view, bytes + i, (size_t)(next - i), false, false);
            }
            next_vcol = vcol + 1u;
        }

        if (i > row_start && cur_x + hint_adv + adv_w > max_w) {
            uint64_t cut = (has_break && last_break > row_start) ? last_break : i;
            if (!wrap_push(&out, row_start, cut)) return out.count;
            row_start = cut;
            i = cut;
            shi = 0u;
            while (shi < nsh && sh[shi].rel_byte < cut) shi++;
            vcol = 0u;
            cur_x = 0.0f;
            has_break = false;
            continue;
        }

        cur_x += hint_adv + adv_w;
        shi = next_shi;
        vcol = next_vcol;
        if (is_wrap_break_byte(c)) {
            last_break = next;
            has_break = true;
        }
        i = next;
    }

    wrap_push(&out, row_start, len);
    return out.count;
}

static uint32_t wrap_rows_for_line(const wsap_editor_view *view, const struct editor_text *text,
                                    uint32_t line, int width, uint32_t tab_size)
{
    struct editor_line li;
    struct line_buffer buffer;
    const char *bytes = read_line(text, line, &li, &buffer);
    if (!bytes) return 1;
    size_t count = compute_line_wrap_spans_alloc(view, line, bytes, li.length, width, tab_size,
                                                NULL, 0, NULL);
    free(buffer.heap);
    return count > INT_MAX ? INT_MAX : (uint32_t)count;
}

static uint32_t line_byte_to_wrap_subrow(const wsap_editor_view *view,
                                         uint32_t line_idx,
                                         const char *bytes,
                                         uint64_t len,
                                         uint64_t bcol,
                                         int wrap_w_px,
                                         uint32_t tab_sz)
{
    if (!view->soft_wrap || !bytes || len == 0u) {
        return 0u;
    }
    struct wrap_span stack_spans[16];
    struct wrap_span *spans = stack_spans;
    size_t n = compute_line_wrap_spans_alloc(view, line_idx, bytes, len, wrap_w_px,
                                             tab_sz, stack_spans, 16u, &spans);
    uint32_t sub = 0u;
    for (size_t i = 0u; i < n; i++) {
        bool last = (i + 1u == n);
        if (bcol >= spans[i].byte_start && (last ? bcol <= spans[i].byte_end : bcol < spans[i].byte_end)) {
            sub = (uint32_t)i;
            break;
        }
    }
    if (spans != stack_spans) free(spans);
    return sub;
}

#define WSAP_GUIDE_SCAN_LIMIT 4000u /* Limits the lookup of the active guide to about 4 ms. */
#define WSAP_GUIDE_MAX_DEPTH 128u

struct line_sel_span {
    uint64_t start;
    uint64_t end;
};

static inline uint64_t hash_line_bytes(const char *s, size_t n)
{
    uint64_t h = UINT64_C(14695981039346656037) ^ (uint64_t)n;
    for (size_t i = 0u; i < n; i++) {
        h ^= (uint8_t)s[i];
        h *= UINT64_C(1099511628211);
    }
    return h;
}

static uint64_t hash_inlay_hints(const wsap_editor_view *view)
{
    if (!view->show_inlay_hints) return 0u;
    return mix_u64(view->inlay_hints.generation ^ 1u, (uint64_t)view->inlay_hints.count);
}

static uint32_t visual_row_start(const struct visual_rows *rows, uint32_t line)
{
    if (line < rows->first || rows->first == rows->end) return line;
    if (line <= rows->end) return rows->starts[line - rows->first];
    uint32_t end = rows->starts[rows->end - rows->first];
    return line - rows->end <= INT_MAX - end ? end + (line - rows->end) : INT_MAX;
}

static uint32_t top_line(const wsap_editor_view *view)
{
    return view->scroll_y_lines > 0 ? (uint32_t)view->scroll_y_lines : 0u;
}

/* The rows of a line start with the removed lines of an open change. */
static uint32_t rows_above(const wsap_editor_view *view, uint32_t line)
{
    return wsap_inline_changes_rows_above(view->changes, line);
}

/* Compares the text with Git again after an edit, and moves the change bars. */
static void refresh_changes(wsap_editor_view *view)
{
    struct wsap_inline_changes *changes = view->changes;
    uint64_t revision = editor_document_revision(view->doc);
    if (!changes || changes->revision == revision) return;
    if (!wsap_inline_changes_update(changes, editor_document_text(view->doc), revision)) return;
    wsap_diff_hunks_clear(&view->diff_hunks);
    for (size_t i = 0u; i < changes->file.block_count; i++) {
        const struct wsap_diff_block *block = &changes->file.blocks[i];
        wsap_diff_hunks_add(&view->diff_hunks, block->start[1], block->count[1] ? block->count[1] : 1u,
                            !block->count[1] ? WSAP_DIFF_DELETED
                            : block->count[0] ? WSAP_DIFF_MODIFIED : WSAP_DIFF_ADDED);
    }
}

/* Counts the rows of the removed lines of every open change. */
static void measure_changes(const wsap_editor_view *view, int wrap_w, uint32_t tab_sz)
{
    struct wsap_inline_changes *changes = view->changes;
    for (size_t i = 0u; i < changes->file.block_count; i++) {
        struct wsap_inline_change *item = &changes->items[i];
        const struct wsap_diff_block *block = &changes->file.blocks[i];
        free(item->row_starts);
        item->row_starts = NULL;
        item->rows = item->open ? block->count[0] : 0u;
        if (!item->rows || !view->soft_wrap) continue;
        item->row_starts = malloc(((size_t)block->count[0] + 1u) * sizeof(*item->row_starts));
        if (!item->row_starts) continue;
        item->rows = 0u;
        for (uint32_t line = 0u; line < block->count[0]; line++) {
            size_t length = 0u;
            const char *bytes = wsap_diff_side_line(&changes->file.sides[0], block->start[0] + line, &length);
            item->row_starts[line] = item->rows;
            item->rows += (uint32_t)compute_line_wrap_spans_alloc(view, UINT32_MAX, bytes, length,
                                                                  wrap_w, tab_sz, NULL, 0, NULL);
        }
        item->row_starts[block->count[0]] = item->rows;
    }
}

/* With no change in line numbering, only the edited line can change height.
 * A shifted suffix needs one addition per entry and no text measurements. */
static bool update_wrapped_line(const wsap_editor_view *view, const struct editor_text *text,
                                struct visual_rows *rows, int width)
{
    struct editor_text_change change;
    uint32_t line;
    if (rows->total >= INT_MAX || !editor_text_change_since(text, rows->text_rev, &change) ||
        change.removed_tail != change.old_end - change.start ||
        !editor_text_locate(text, change.start, &line, NULL))
        return false;
    if (line < rows->wrap_first || line >= rows->wrap_end) return true;
    uint32_t index = line - rows->first;
    uint32_t old = rows->starts[index + 1] - rows->starts[index];
    if (!old) return true;
    int delta = (int)wrap_rows_for_line(view, text, line, width, rows->tab_size) - (int)old;
    if (!delta) return true;
    if ((int64_t)rows->total + delta > INT_MAX) return false;
    for (uint32_t i = index + 1; i <= rows->end - rows->first; ++i)
        rows->starts[i] = (uint32_t)((int64_t)rows->starts[i] + delta);
    rows->total = (uint32_t)((int64_t)rows->total + delta);
    return true;
}

/* Keep the bounded wrap scan near the viewport. Distant, unmeasured lines
 * contribute one row each to the scrollbar estimate. */
static const struct visual_rows *editor_rows(wsap_editor_view *view, uint32_t focus)
{
    struct wsap_editor_paint_cache *pc = ensure_paint_cache(view);
    if (!pc) return NULL;
    struct visual_rows *rows = &pc->rows;
    const struct editor_text *txt = editor_document_text(view->doc);
    uint32_t lines = editor_text_line_count(txt);
    if (lines > INT_MAX) lines = INT_MAX;
    if (focus >= lines && lines) focus = lines - 1u;
    uint32_t top = top_line(view), above = rows_above(view, top);
    refresh_changes(view);
    uint64_t changes_gen = view->changes ? view->changes->generation : 0u;
    int wrap_w = view->soft_wrap ? editor_wrap_width_px(view, view->widget.bounds.width) : 0;
    uint32_t tab_sz = view->tab_size ? view->tab_size : 4u;
    uint64_t rev = editor_document_revision(view->doc);
    uint64_t folds = editor_folds_revision(view->folds);
    uint64_t hints = view->soft_wrap ? hash_inlay_hints(view) : 0u;
    uint32_t margin = WSAP_WRAP_SCAN_LINE_CAP / 4u;
    bool near_focus = (rows->wrap_first == 0u || focus >= rows->wrap_first + margin) &&
                      (rows->wrap_end == lines || focus + margin < rows->wrap_end);
    if (view->cached_wrap_rows_valid && view->cached_wrap_w_px == wrap_w &&
        rows->lines == lines && rows->tab_size == tab_sz && rows->folds_rev == folds &&
        rows->hints_hash == hints && rows->changes_gen == changes_gen &&
        (!view->soft_wrap || near_focus)) {
        if (rows->rev == rev) return rows;
        if (!view->changes && (!view->soft_wrap || update_wrapped_line(view, txt, rows, wrap_w))) {
            rows->rev = rev;
            rows->text_rev = editor_text_revision(txt);
            view->cached_wrap_total_rows = rows->total;
            return rows;
        }
    }

    uint32_t span = lines < WSAP_WRAP_SCAN_LINE_CAP ? lines : WSAP_WRAP_SCAN_LINE_CAP;
    uint32_t first = focus > span / 2u ? focus - span / 2u : 0u;
    if (first > lines - span) first = lines - span;
    rows->wrap_first = view->soft_wrap ? first : 0u;
    rows->wrap_end = view->soft_wrap ? first + span : 0u;
    bool open_changes = view->changes && view->changes->open_count;
    rows->first = folds || open_changes ? 0u : rows->wrap_first;
    rows->end = folds || open_changes ? lines : rows->wrap_end;
    rows->tab_size = tab_sz;
    rows->rev = rev;
    rows->text_rev = editor_text_revision(txt);
    rows->lines = lines;
    rows->folds_rev = folds;
    rows->hints_hash = hints;
    rows->changes_gen = changes_gen;
    view->cached_wrap_rows_valid = false;
    if (view->changes) {
        measure_changes(view, wrap_w, tab_sz);
        /* The same text stays at the top when the rows above it change. */
        uint32_t sub = view->scroll_y_subrow > 0 ? (uint32_t)view->scroll_y_subrow : 0u;
        if (sub && sub >= above) view->scroll_y_subrow = (int)(sub - above + rows_above(view, top));
    }
    uint32_t n = rows->end - rows->first;
    if (n) {
        if (!wsap_array_grow((void **)&rows->starts, &rows->cap, (size_t)n + 1u,
                             sizeof(*rows->starts))) return NULL;
        for (uint32_t i = 0; i < n; i++) rows->starts[i] = 1u;
        for (size_t i = 0; i < editor_folds_count(view->folds); i++) {
            struct editor_fold_range r;
            if (!editor_folds_get(view->folds, i, &r) || r.start_line >= lines) continue;
            uint32_t end = r.end_line < lines ? r.end_line : lines - 1u;
            if (end <= r.start_line) continue;
            memset(rows->starts + r.start_line + 1u, 0, (end - r.start_line) * sizeof(*rows->starts));
        }
        if (view->soft_wrap) {
            if (folds && lines > span) {
                /* A single fold can span the whole scan window. Count visible
                 * lines so the wrap index still covers both sides of the fold. */
                rows->wrap_first = focus;
                rows->wrap_end = focus;
                uint32_t visible = 0u;
                while (rows->wrap_first && visible < span / 2u) {
                    visible += rows->starts[--rows->wrap_first];
                }
                while (rows->wrap_end < lines && visible < span) {
                    visible += rows->starts[rows->wrap_end++];
                }
            }
            for (uint32_t i = rows->wrap_first; i < rows->wrap_end; ++i) {
                uint32_t *count = &rows->starts[i - rows->first];
                if (*count) *count = wrap_rows_for_line(view, txt, i, wrap_w, tab_sz);
            }
        }
        for (size_t i = 0u; open_changes && i < view->changes->file.block_count; i++) {
            uint32_t line = view->changes->file.blocks[i].start[1];
            if (line < lines && rows->starts[line]) rows->starts[line] += view->changes->items[i].rows;
        }
        uint32_t sum = rows->first;
        for (uint32_t i = 0; i < n; i++) {
            uint32_t count = rows->starts[i];
            rows->starts[i] = sum;
            sum = count <= INT_MAX - sum ? sum + count : INT_MAX;
        }
        rows->starts[n] = sum;
    }
    rows->total = visual_row_start(rows, lines);
    view->cached_wrap_w_px = wrap_w;
    view->cached_wrap_total_rows = rows->total;
    view->cached_wrap_rows_valid = true;
    if (view->changes && !open_changes) {
        wsap_inline_changes_destroy(view->changes);
        view->changes = NULL;
        rows->changes_gen = 0u;
    }
    return rows;
}

static uint32_t visual_row_line(const struct visual_rows *rows, uint32_t row)
{
    if (row < rows->first || rows->first == rows->end) return row;
    uint32_t end = visual_row_start(rows, rows->end);
    if (row >= end) return rows->end + (row - end);
    /* Equal starts represent hidden lines. Select the last equal start. */
    uint32_t lo = rows->first, hi = rows->end;
    while (hi - lo > 1u) {
        uint32_t mid = lo + (hi - lo) / 2u;
        if (visual_row_start(rows, mid) <= row) lo = mid;
        else hi = mid;
    }
    return lo;
}

static int64_t scroll_position_y(const wsap_editor_view *view, const struct visual_rows *rows)
{
    uint32_t line = top_line(view);
    uint32_t start = visual_row_start(rows, line);
    uint32_t count = visual_row_start(rows, line + 1u) - start;
    uint32_t sub = view->scroll_y_subrow > 0 ? (uint32_t)view->scroll_y_subrow : 0u;
    if (sub >= count) sub = count ? count - 1u : 0u;
    return ((int64_t)start + sub) * view->line_h + view->scroll_y_px;
}

static uint32_t visual_line_at_y(const wsap_editor_view *view, const struct visual_rows *rows,
                                 int local_y, uint32_t *subrow)
{
    if (subrow) *subrow = 0u;
    if (!rows || !rows->total || view->line_h <= 0) return 0u;
    int64_t y = scroll_position_y(view, rows) + wui_tk_max_i32(0, local_y - view->pad_y);
    uint32_t row = (uint32_t)(y / view->line_h);
    if (row >= rows->total) row = rows->total - 1u;
    uint32_t line = visual_row_line(rows, row);
    if (subrow) *subrow = row - visual_row_start(rows, line);
    return line;
}

static uint32_t line_at_y(wsap_editor_view *view, int local_y, uint32_t *subrow)
{
    return visual_line_at_y(view, editor_rows(view, top_line(view)), local_y, subrow);
}

static bool on_removed_row(wsap_editor_view *view, int local_y)
{
    if (!view->changes) return false;
    uint32_t subrow, line = line_at_y(view, local_y, &subrow);
    return subrow < rows_above(view, line);
}

static const struct wsap_diff_hunk *change_hunk_at(const wsap_editor_view *view, uint32_t line)
{
    for (size_t i = 0u; i < view->diff_hunks.count; i++) {
        const struct wsap_diff_hunk *hunk = &view->diff_hunks.items[i];
        if (line >= hunk->start_line && line - hunk->start_line < (hunk->count ? hunk->count : 1u)) return hunk;
    }
    return NULL;
}

/* Returns the open change that covers a line, or WSAP_DIFF_NONE. */
static uint32_t open_change_at(const wsap_editor_view *view, uint32_t line)
{
    uint32_t block = view->changes ? wsap_inline_changes_find(view->changes, line) : WSAP_DIFF_NONE;
    return block != WSAP_DIFF_NONE && view->changes->items[block].open ? block : WSAP_DIFF_NONE;
}

#define CHANGE_BAR_WIDTH 4.0f
#define CHANGE_BAR_HOT_WIDTH 6.0f /* Under the pointer. Ends where the breakpoints start. */

/* Finds the changed line whose bar is under a point. */
static bool change_bar_at(wsap_editor_view *view, wui_tk_vec2i pos, uint32_t *line)
{
    if (view->decor || !view->on_change_click || !view->diff_hunks.count || pos.y < view->pad_y ||
        pos.x < 0 || pos.x >= editor_px(view, CHANGE_BAR_HOT_WIDTH)) return false;
    uint32_t subrow;
    *line = line_at_y(view, pos.y, &subrow);
    if (subrow < rows_above(view, *line)) return true;
    uint32_t change = open_change_at(view, *line);
    /* An open deletion has its bar beside the removed rows only. */
    return change != WSAP_DIFF_NONE ? view->changes->file.blocks[change].count[1] > 0u
                                    : change_hunk_at(view, *line) != NULL;
}

static uint64_t offset_from_pos(wsap_editor_view *view, wui_tk_vec2i pos, bool on_cell)
{
    uint32_t subrow;
    uint32_t line = line_at_y(view, pos.y - view->widget.bounds.y, &subrow);
    struct editor_line li;
    struct line_buffer buffer;
    const char *bytes = read_line(editor_document_text(view->doc), line, &li, &buffer);
    if (!bytes) return 0u;
    uint32_t above = rows_above(view, line);
    if (subrow < above) {
        free(buffer.heap);
        return li.start;
    }
    subrow -= above;
    struct wrap_span span = { 0u, li.length };
    if (view->soft_wrap) {
        struct wrap_span stack_spans[16];
        struct wrap_span *spans = stack_spans;
        size_t n = compute_line_wrap_spans_alloc(view, line, bytes, li.length,
            editor_wrap_width_px(view, view->widget.bounds.width), view->tab_size,
            stack_spans, 16u, &spans);
        if (n) span = spans[subrow < n ? subrow : n - 1u];
        if (spans != stack_spans) free(spans);
    }
    int scroll_x = view->soft_wrap ? 0 : view->scroll_x_px;
    struct gutter_layout gl = compute_gutter_layout(view);
    int64_t rel_x = (int64_t)pos.x - view->widget.bounds.x - gl.text_x0 + scroll_x;
    if (rel_x < 0) rel_x = 0;
    uint64_t se = span.byte_end <= li.length ? span.byte_end : li.length;
    uint64_t ss = span.byte_start <= se ? span.byte_start : se;
    bool is_last = (se == li.length);
    struct wsap_inlay_hint raw_hints[WSAP_MAX_LINE_HINTS];
    struct span_inlay_hint sh[WSAP_MAX_LINE_HINTS];
    size_t nsh = collect_span_inlay_hints(view, line, ss, se, is_last, raw_hints, sh);
    uint64_t byte_col = byte_col_from_x_px_h(view, bytes + ss, se - ss,
                                             (float)rel_x, view->tab_size, on_cell, sh, nsh);
    free(buffer.heap);
    return li.start + ss + byte_col;
}

static int64_t max_scroll_y_px(const wsap_editor_view *view, const struct visual_rows *rows)
{
    uint32_t page = wsap_editor_view_page_lines(view);
    return rows->total > page ? (int64_t)(rows->total - page) * view->line_h : 0;
}

static void set_scroll_y(wsap_editor_view *view, const struct visual_rows *rows, int64_t y)
{
    if (view->line_h <= 0) return;
    int64_t max_y = max_scroll_y_px(view, rows);
    y = wui_tk_scroll_clamp(y, max_y, &view->scroll_remainder_px.y);
    uint32_t row = (uint32_t)(y / view->line_h);
    uint32_t line = visual_row_line(rows, row);
    view->scroll_y_lines = (int)line;
    view->scroll_y_subrow = (int)(row - visual_row_start(rows, line));
    view->scroll_y_px = (int)(y % view->line_h);
}

static void scroll_by_y(wsap_editor_view *view, int64_t delta)
{
    const struct visual_rows *rows = editor_rows(view, top_line(view));
    if (!rows) return;
    int64_t y = scroll_position_y(view, rows) + delta;
    if (view->soft_wrap && y >= max_scroll_y_px(view, rows) &&
        rows->wrap_end < editor_text_line_count(editor_document_text(view->doc))) {
        rows = editor_rows(view, UINT32_MAX);
        if (!rows) return;
        y = max_scroll_y_px(view, rows);
    }
    set_scroll_y(view, rows, y);
}

/* Call after input moves the viewport. Painting must not call this, because
 * it can only clamp a position that the other view already shares. */
static void mirror_scroll(wsap_editor_view *view)
{
    wsap_editor_view *peer = view->scroll_peer;
    if (!peer) return;
    if (peer->scroll_y_lines == view->scroll_y_lines && peer->scroll_y_px == view->scroll_y_px &&
        peer->scroll_x_px == view->scroll_x_px) return;
    peer->scroll_y_lines = view->scroll_y_lines;
    peer->scroll_y_subrow = 0;
    peer->scroll_y_px = view->scroll_y_px;
    peer->scroll_x_px = view->scroll_x_px;
    peer->scroll_remainder_px = (wui_tk_vec2f){0};
    wui_tk_widget_invalidate_flags(&peer->widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
}

/* Linked views share one horizontal range, so the narrower text can follow. */
static int widest_line_px(const wsap_editor_view *view)
{
    int width = view->cached_max_line_w;
    if (view->scroll_peer) width = wui_tk_max_i32(width, view->scroll_peer->cached_max_line_w);
    return width;
}

static void set_scroll_x(wsap_editor_view *view, int64_t x)
{
    int max_x = view->soft_wrap ? 0 : view->cached_scroll_x_max;
    view->scroll_x_px = (int)wui_tk_scroll_clamp(x, max_x, &view->scroll_remainder_px.x);
}

static void hide_minimap(wsap_editor_view *view)
{
    if (view->minimap_dragging) wui_tk_widget_release_pointer(&view->widget);
    view->minimap_dragging = view->minimap_hover = view->minimap_visible = false;
    view->minimap_rect = (wui_tk_rect2i){0};
}

static void update_scrollbar_layout(wsap_editor_view *view,
                                    wui_tk_rect2i bounds,
                                    const struct visual_rows *rows)
{
    wui_tk_widget *widget = &view->widget;
    int mm_w = minimap_width_px(view, bounds.width, bounds.height);
    int right = bounds.width - mm_w;
    if (mm_w > 0) {
        view->minimap_visible = true;
        view->minimap_rect = (wui_tk_rect2i){right, 0, mm_w, bounds.height};
    } else {
        hide_minimap(view);
    }

    int lane = view->scrollbar_lane;
    int min_track = editor_px(view, WSAP_SCROLLBAR_MIN);
    uint32_t page = wsap_editor_view_page_lines(view);
    bool vertical = rows->total > page && right >= lane && bounds.height > min_track;
    struct gutter_layout gl = compute_gutter_layout(view);
    int text_width = wui_tk_max_i32(right - gl.text_x0 - (vertical ? lane : 0), 1);
    int track_width = right - gl.gutter_w - 1 - (vertical ? lane : 0);
    int widest = widest_line_px(view);
    bool overflow = !view->soft_wrap && widest > text_width;
    bool horizontal = overflow && track_width > min_track && bounds.height >= lane;
    int track_height = bounds.height - (horizontal ? lane : 0);

    /* A narrow split can hide the entire track while the line still overflows.
     * Preserve the horizontal range for wheel input and subsequent expansion. */
    int end_pad = editor_px(view, 24);
    int content_w = wui_tk_min_i32(widest, INT_MAX - end_pad) + end_pad;
    view->cached_scroll_x_max = overflow ? content_w - text_width : 0;
    if (vertical && track_height > min_track) {
        wsap_scrollbar_layout(&view->vbar, widget, (wui_tk_rect2i){0, 0, right, track_height},
                              false, (double)page * view->line_h, (double)rows->total * view->line_h,
                              (double)scroll_position_y(view, rows));
    } else {
        wsap_scrollbar_reset(&view->vbar, widget);
    }
    if (horizontal) {
        wsap_scrollbar_layout(&view->hbar, widget,
                              (wui_tk_rect2i){gl.gutter_w + 1, 0, track_width, bounds.height},
                              true, text_width, content_w, view->scroll_x_px);
    } else {
        wsap_scrollbar_reset(&view->hbar, widget);
    }
}

static void editor_layout(wui_tk_widget *widget, wui_tk_rect2i bounds)
{
    wsap_editor_view *view = WUI_TK_CONTAINER_OF(widget, wsap_editor_view, widget);
    update_metrics(view);
    view->gutter_w = compute_gutter_layout(view).gutter_w;
    /* A second input event can arrive before paint rebuilds the viewport. */
    if (!view->doc || bounds.width <= 0 || bounds.height <= 0) {
        wsap_scrollbar_reset(&view->vbar, widget);
        wsap_scrollbar_reset(&view->hbar, widget);
        hide_minimap(view);
        return;
    }
    const struct visual_rows *rows = editor_rows(view, top_line(view));
    if (rows) update_scrollbar_layout(view, bounds, rows);
}

static wui_tk_color diff_color(const wsap_theme *th, uint8_t kind)
{
    if (kind == WSAP_DIFF_ADDED) return th->diff_added.a ? th->diff_added : th->git_added;
    if (kind == WSAP_DIFF_MODIFIED) return th->diff_modified.a ? th->diff_modified : th->git_modified;
    return th->diff_deleted.a ? th->diff_deleted : th->git_deleted;
}

/* The diff lexer reuses syntax categories. Imported string and error colors
 * can look nearly identical, so use the theme's Git foregrounds here. */
static wui_tk_color token_color(const wsap_theme *th, enum wsap_lang lang, size_t kind)
{
    if (lang == WSAP_LANG_DIFF) {
        if (kind == WSAP_TOK_STRING) return th->git_added;
        if (kind == WSAP_TOK_ERROR) return th->git_deleted;
        if (kind == WSAP_TOK_HEADING) return th->fg;
    }
    return th->tok[kind];
}

static void draw_overview_ruler(wui_tk_paint_context *paint,
                                const wsap_editor_view *view,
                                const wsap_theme *th,
                                wui_tk_rect2i bounds,
                                const struct editor_text *txt,
                                uint32_t total_lines)
{
    int content_right = bounds.width - view->minimap_rect.width;
    if (total_lines == 0u || !txt || content_right <= view->scrollbar_lane) {
        return;
    }
    size_t nh = view->diff_hunks.count;
    size_t nm = view->search_match_count;
    size_t nd = view->diagnostics ? editor_diagnostics_count(view->diagnostics) : 0u;
    if (nh == 0u && nm == 0u && nd == 0u) {
        return;
    }
    wui_tk_rect2i lane = view->vbar.track.width
        ? view->vbar.track
        : (wui_tk_rect2i){
              content_right - view->scrollbar_lane,
              0,
              view->scrollbar_lane,
              bounds.height - (view->hbar.track.width ? view->scrollbar_lane : 0),
          };
    /* All marks end here, one pixel before the thin bar at rest. */
    int right = lane.x + lane.width - editor_px(view, 3);
    int ty = lane.y;
    int tick = editor_px(view, 2);
    int track_h = lane.height;
    if (track_h < 8) {
        return;
    }

    if (nh > 512u) nh = 512u;
    for (size_t i = 0u; i < nh; i++) {
        const struct wsap_diff_hunk *h = &view->diff_hunks.items[i];
        uint32_t span = h->count > 0u ? h->count : 1u;
        int y0 = ty + (int)((uint64_t)h->start_line * (uint64_t)track_h / (uint64_t)total_lines);
        int y1 = ty + (int)(((uint64_t)h->start_line + span) * (uint64_t)track_h / (uint64_t)total_lines);
        int hh = y1 - y0;
        if (hh < tick) hh = tick;
        if (y0 + hh > ty + track_h) hh = ty + track_h - y0;
        if (hh <= 0) continue;
        wui_tk_color dc = diff_color(th, h->kind);
        wui_tk_paint_rect(paint, (wui_tk_rect2i){ right - tick, y0, tick, hh },
                          wui_tk_color_scale_alpha(dc, 0.78f));
    }

    if (nm > 512u) nm = 512u;
    for (size_t i = 0u; i < nm; i++) {
        uint32_t mline = 0u;
        if (!editor_text_locate(txt, view->search_matches[i].start, &mline, NULL)) {
            continue;
        }
        int my = ty + (int)((uint64_t)mline * (uint64_t)track_h / (uint64_t)total_lines);
        if (my + tick > ty + track_h) my = ty + track_h - tick;
        wui_tk_color mc = (i == view->search_active_index)
            ? th->find_active
            : wui_tk_color_scale_alpha(th->warning, 0.72f);
        wui_tk_paint_rect(paint, (wui_tk_rect2i){ right - editor_px(view, 4), my, editor_px(view, 4), tick }, mc);
    }

    /* Diagnostic severity ticks drawn last so errors remain legible over hunk bands. */
    if (nd > 512u) nd = 512u;
    for (size_t i = 0u; i < nd; i++) {
        struct editor_diagnostic d;
        if (!editor_diagnostics_get(view->diagnostics, i, &d)) {
            continue;
        }
        uint32_t dline = 0u;
        if (!editor_text_locate(txt, d.range.start, &dline, NULL)) {
            continue;
        }
        int dy = ty + (int)((uint64_t)dline * (uint64_t)track_h / (uint64_t)total_lines);
        if (dy + tick > ty + track_h) dy = ty + track_h - tick;
        wui_tk_color dc = d.severity == EDITOR_SEVERITY_ERROR ? th->error
                        : d.severity == EDITOR_SEVERITY_WARNING ? th->warning
                        : d.severity == EDITOR_SEVERITY_INFO ? th->info
                        : th->hint;
        float alpha = (d.severity == EDITOR_SEVERITY_ERROR || d.severity == EDITOR_SEVERITY_WARNING)
            ? 0.92f : 0.65f;
        wui_tk_paint_rect(paint, (wui_tk_rect2i){ right - editor_px(view, 5), dy, editor_px(view, 5), tick },
                          wui_tk_color_scale_alpha(dc, alpha));
    }
}

static void minimap_fill_band_px(uint32_t *row, int begin, int end, uint32_t color)
{
    for (int x = begin; x < end; ++x)
        row[x] = premul_over_argb32(row[x], color);
}

static void minimap_prepare_grid(wsap_editor_view *view, int width, const wsap_theme *theme)
{
    struct minimap_grid *grid = &view->paint_cache->minimap_grid;
    enum wsap_lang lang = wsap_syntax_lang(view->syntax);
    for (size_t k = 0; k < sizeof(grid->colors) / sizeof(grid->colors[0]); ++k) {
        wui_tk_color color = token_color(theme, lang, k);
        grid->colors[k] = color_to_premul_argb32(wui_tk_color_scale_alpha(color, 0.48f));
    }
    float column_w = 0.85f * view->mono.scale;
    grid->columns = 0;
    while (grid->columns < sizeof(grid->x) / sizeof(grid->x[0])) {
        float x = (float)grid->columns * column_w;
        if (x >= (float)width) break;
        grid->x[grid->columns++] = (int)x;
    }
}

static void minimap_line_bands(const wsap_editor_view *view,
                               uint32_t li_idx, uint64_t line_start,
                               const char *bytes, size_t len,
                               struct minimap_row *row, uint32_t tab_sz)
{
    const struct wsap_editor_paint_cache *pc = view->paint_cache;
    struct wsap_tok fallback[64];
    const struct wsap_tok *toks = fallback;
    size_t ntoks = 0;
    if (view->syntax && wsap_syntax_lang(view->syntax) != WSAP_LANG_PLAIN) {
        const struct wsap_tok_cache_slot *slot = &pc->tok_slots[li_idx & WSAP_TOK_CACHE_MASK];
        if (!view->decor && pc->tok_rev == view->parsed_revision &&
            slot->gen == pc->tok_gen && slot->line_idx == li_idx && slot->count < 64) {
            ntoks = slot->count;
            if (ntoks) toks = pc->tok_pool + slot->offset;
        } else {
            ntoks = wsap_syntax_tokens_for_line(view->syntax, li_idx, (uint32_t)line_start,
                                               (uint32_t)len, bytes, fallback, 64);
        }
    }
    uint32_t vcol = 0u;
    size_t ti = 0u;
    size_t emitted = 0u;
    uint32_t columns = pc->minimap_grid.columns;
    struct minimap_band *run = NULL;
    for (size_t bi = 0u; bi < len && vcol < columns; ) {
        unsigned char c = (unsigned char)bytes[bi];
        if (c == '\t') {
            uint32_t adv = tab_sz - (vcol % tab_sz);
            vcol += adv;
            bi++;
            continue;
        }
        if (c == ' ' || c == '\r') {
            vcol++;
            bi++;
            continue;
        }
        while (ti < ntoks && toks[ti].start + toks[ti].len <= bi) ti++;
        uint8_t tk = WSAP_TOK_DEFAULT;
        if (ti < ntoks && bi >= toks[ti].start) {
            tk = toks[ti].kind < 20u ? toks[ti].kind : 0u;
        }
        if (!run || tk != run->kind || vcol > (uint32_t)run->end + 1u) {
            if (emitted == WSAP_MINIMAP_MAX_BANDS_PER_LINE) break;
            run = &row->bands[emitted++];
            run->begin = (uint8_t)vcol;
            run->kind = tk;
        }
        run->end = (uint8_t)(vcol + 1u);
        vcol++;
        if (c < 0x80u) bi += 1u;
        else if ((c & 0xE0u) == 0xC0u) bi += 2u;
        else if ((c & 0xF0u) == 0xE0u) bi += 3u;
        else bi += 4u;
    }
}

static void minimap_update_rows(wsap_editor_view *view, const struct editor_text *txt,
                                uint32_t start, uint32_t *begin, uint32_t *end,
                                uint32_t tab_sz, bool compare)
{
    uint32_t first = *end, after = 0;
    for (uint32_t i = *begin; i < *end; ++i) {
        struct editor_line line;
        struct line_buffer buffer;
        struct minimap_row row = {0};
        const char *p = read_line(txt, start + i, &line, &buffer);
        if (p && line.length) {
            minimap_line_bands(view, start + i, line.start, p, line.length, &row, tab_sz);
        }
        if (buffer.heap) free(buffer.heap);
        struct minimap_row *saved = &view->paint_cache->minimap_rows[i];
        if (compare && !memcmp(saved, &row, sizeof(row))) continue;
        *saved = row;
        if (i < first) first = i;
        after = i + 1;
    }
    *begin = first;
    *end = after;
}

/* Match the unchanged suffix in the previous and current minimap windows.
 * The retained rows occupy [begin, end) after the move. */
static bool minimap_move_suffix(wsap_editor_view *view, struct wsap_syntax_change change,
                                uint32_t start, uint32_t count, int width, int pitch,
                                int band_h, bool rebuild, uint32_t *begin, uint32_t *end)
{
    int64_t from = (int64_t)change.old_after - view->minimap_cache_start;
    int64_t to = (int64_t)change.new_after - start;
    int64_t skip = from < to ? from : to;
    if (skip < 0) {
        from -= skip;
        to -= skip;
    }
    if (from >= count || to >= count) return false;
    uint32_t kept = count - (uint32_t)(from > to ? from : to);
    *begin = (uint32_t)to;
    *end = *begin + kept;
    if (from == to) return false;
    struct minimap_row *rows = view->paint_cache->minimap_rows;
    size_t bytes = (size_t)kept * sizeof(*rows);
    if (start == view->minimap_cache_start && !memcmp(rows + from, rows + to, bytes))
        return false;
    memmove(rows + to, rows + from, bytes);
    if (!rebuild) {
        size_t stride = (size_t)pitch * width;
        size_t pixels = (size_t)(kept - 1) * stride + (size_t)band_h * width;
        memmove(view->minimap_pixels + (size_t)to * stride,
                view->minimap_pixels + (size_t)from * stride, pixels * sizeof(uint32_t));
    }
    return true;
}

/* Bound the upload and repaint of a local edit to a strip of the minimap.
 * Avoid tiny images on short viewports. */
static int minimap_strip_height(int height)
{
    return wui_tk_max_i32(160, 1 + (height - 1) / WSAP_MINIMAP_STRIPS);
}

static void minimap_mark_rows(wsap_editor_view *view, int height, int pitch, int band_h,
                              uint32_t begin, uint32_t end, bool replace_all)
{
    int h = minimap_strip_height(height);
    int first = replace_all ? 0 : (int)begin * pitch;
    int after = replace_all ? height : (int)(end - 1) * pitch + band_h;
    const uint64_t gen = next_image_gen();
    view->minimap_tex_gen = gen;
    for (int i = first / h; i <= (after - 1) / h; ++i) {
        struct minimap_strip *strip = &view->paint_cache->strips[i];
        if (replace_all || end - begin > 1) {
            *strip = (struct minimap_strip){ .gen = gen };
            continue;
        }
        /* A band can span two strips when the pitch does not divide h. */
        int y0 = wui_tk_max_i32(first, i * h);
        int y1 = i * h + wui_tk_min_i32(after - i * h, h);
        if (strip->row_begin != y0 || strip->row_end != y1) {
            strip->gen = gen;
            strip->row_begin = y0;
            strip->row_end = y1;
        }
        strip->row_gen = gen;
    }
}

static void minimap_image(wui_tk_paint_context *paint, const uint32_t *pixels,
                          int x, int y, int width, int begin, int end, uint64_t gen)
{
    if (begin >= end) return;
    wui_tk_image_ref ref = {
        .pixels = pixels + (size_t)begin * width,
        .size = { width, end - begin },
        .gen = gen,
    };
    wui_tk_paint_image(paint, (wui_tk_vec2i){ x, y + begin }, &ref);
}

static void minimap_rasterize(wsap_editor_view *view, int width, int pitch, int band_h,
                              uint32_t begin, uint32_t end)
{
    const struct minimap_grid *grid = &view->paint_cache->minimap_grid;
    int min_band_w = wui_tk_max_i32(1, editor_px(view, 1));
    const size_t row_bytes = (size_t)width * sizeof(uint32_t);
    uint32_t *pixels = view->minimap_pixels + (size_t)begin * pitch * width;
    size_t scanlines = (size_t)(end - begin - 1) * pitch + band_h;
    memset(pixels, 0, scanlines * row_bytes);
    for (uint32_t i = begin; i < end; ++i) {
        const struct minimap_row *row = &view->paint_cache->minimap_rows[i];
        uint32_t *dst = view->minimap_pixels + (size_t)i * pitch * width;
        if (!row->bands[0].end) continue;
        for (size_t j = 0; j < WSAP_MINIMAP_MAX_BANDS_PER_LINE; ++j) {
            struct minimap_band b = row->bands[j];
            if (!b.end) break;
            int right = wui_tk_min_i32(width, grid->x[b.end - 1u] + min_band_w);
            minimap_fill_band_px(dst, grid->x[b.begin], right, grid->colors[b.kind]);
        }
        for (int y = 1; y < band_h; ++y)
            memcpy(dst + (size_t)y * width, dst, row_bytes);
    }
}

void wsap_editor_view_drop_minimap_bitmap(wsap_editor_view *view)
{
    if (!view) return;
    free(view->minimap_pixels);
    view->minimap_pixels = NULL;
    view->minimap_pixel_cap = 0;
}

static void minimap_compute_window(const wsap_editor_view *view,
                                   uint32_t total_lines,
                                   int bounds_h,
                                   uint32_t *out_start,
                                   uint32_t *out_shown)
{
    int avail_h = bounds_h - editor_px(view, 4) * 2;
    uint32_t cap_rows = avail_h >= view->minimap_pitch
        ? (uint32_t)(avail_h / view->minimap_pitch)
        : 1u;
    if (total_lines <= cap_rows) {
        *out_start = 0u;
        *out_shown = total_lines;
        return;
    }
    uint32_t cur_line = top_line(view);
    uint32_t page = wsap_editor_view_page_lines(view);
    uint32_t max_scroll = total_lines > page ? total_lines - page : 1u;
    float frac = (float)cur_line / (float)max_scroll;
    if (frac < 0.0f) frac = 0.0f;
    if (frac > 1.0f) frac = 1.0f;
    uint32_t max_start = total_lines - cap_rows;
    *out_start = (uint32_t)(frac * (float)max_start + 0.5f);
    if (*out_start > max_start) *out_start = max_start;
    *out_shown = cap_rows;
}

static void minimap_scroll_to_y(wsap_editor_view *view, int ly, int bounds_h)
{
    if (!view || !view->doc || view->minimap_lines_shown == 0u) {
        return;
    }
    uint32_t page = wsap_editor_view_page_lines(view);
    int avail_h = bounds_h - editor_px(view, 4) * 2;
    if (avail_h < view->minimap_pitch) {
        return;
    }
    int rel_y = ly - view->minimap_rect.y - editor_px(view, 4);
    int row_idx = rel_y / view->minimap_pitch;
    if (row_idx < 0) row_idx = 0;
    if ((uint32_t)row_idx >= view->minimap_lines_shown) {
        row_idx = (int)view->minimap_lines_shown - 1;
    }
    uint32_t line = view->minimap_start_line + (uint32_t)row_idx;
    const struct visual_rows *rows = editor_rows(view, line);
    if (!rows) return;
    int64_t target = (int64_t)visual_row_start(rows, line) - page / 2u;
    view->scroll_remainder_px.y = 0.0f;
    set_scroll_y(view, rows, target * view->line_h);
}

/* The minimap has one band per document line, even for wrapped lines. */
static double minimap_line_at_y(const wsap_editor_view *view, const struct visual_rows *rows,
                                int64_t y, uint32_t total_lines)
{
    uint32_t row = (uint32_t)(y / view->line_h);
    if (row >= rows->total) return total_lines;
    uint32_t line = visual_row_line(rows, row);
    uint32_t start = visual_row_start(rows, line);
    uint32_t count = visual_row_start(rows, line + 1u) - start;
    return line + ((double)y / view->line_h - start) / count;
}

static void draw_minimap(wui_tk_paint_context *paint,
                         wsap_editor_view *view,
                         const wsap_theme *th,
                         wui_tk_rect2i bounds,
                         const struct editor_text *txt,
                         uint32_t total_lines,
                         uint64_t doc_rev)
{
    if (!view->minimap_visible || !txt || total_lines == 0u) {
        return;
    }
    wui_tk_rect2i mr = view->minimap_rect;
    int pad_x = editor_px(view, 5);
    int pad_y = editor_px(view, 4);
    int inner_w = mr.width - pad_x * 2;
    if (inner_w < 8) {
        return;
    }
    uint32_t start_line = 0u, shown = 0u;
    minimap_compute_window(view, total_lines, bounds.height, &start_line, &shown);
    view->minimap_start_line = start_line;
    view->minimap_lines_shown = shown;

    int pitch = view->minimap_pitch > 0 ? view->minimap_pitch : 1;
    int band_h = wui_tk_max_i32(1, editor_px(view, 2));
    int avail_h = mr.height - pad_y;
    uint32_t draw_rows = 0u;
    int tex_h = 0;
    if (avail_h >= band_h && shown > 0u) {
        uint32_t max_rows = (uint32_t)((avail_h - band_h) / pitch + 1);
        draw_rows = shown < max_rows ? shown : max_rows;
        tex_h = (int)(draw_rows - 1u) * pitch + band_h;
        if (tex_h > avail_h) tex_h = avail_h;
    }

    uint32_t tab_sz = view->tab_size > 0u ? view->tab_size : 4u;
    if (draw_rows > 0u && tex_h > 0) {
        struct wsap_editor_paint_cache *pc = view->paint_cache;
        bool layout_match = pc->minimap_rows && view->minimap_cache_theme == th &&
                            view->minimap_tex_w == inner_w && view->minimap_tex_h == tex_h &&
                            view->minimap_cache_pitch == pitch &&
                            view->minimap_cache_band_h == band_h &&
                            view->minimap_cache_scale == view->mono.scale &&
                            view->minimap_cache_tab_sz == tab_sz &&
                            view->minimap_cache_lines == draw_rows;
        bool same_text = view->minimap_cache_rev == doc_rev;
        int64_t delta = (int64_t)start_line - view->minimap_cache_start;
        if (!layout_match || !same_text || delta || !view->minimap_pixels) {
            bool rebuild = !view->minimap_pixels || !layout_match;
            size_t need = (size_t)inner_w * tex_h;
            if (!wsap_array_grow((void **)&pc->minimap_rows, &pc->minimap_row_cap,
                                 draw_rows, sizeof(*pc->minimap_rows))) return;
            if (need > view->minimap_pixel_cap) {
                uint32_t *grown = realloc(view->minimap_pixels, need * sizeof(*grown));
                if (!grown) return;
                view->minimap_pixels = grown;
                view->minimap_pixel_cap = need;
            }

            uint32_t begin = 0, end = draw_rows, tail = draw_rows;
            bool cached = layout_match && view->minimap_cache_rev != UINT64_MAX;
            bool moved = false;
            struct wsap_syntax_change change = {0};
            if (cached && (same_text || wsap_syntax_changed_lines(
                              view->syntax, pc->minimap_text_rev, &change))) {
                if (!delta && change.first > start_line)
                    begin = change.first - start_line;
                moved = minimap_move_suffix(view, change, start_line, draw_rows,
                                            inner_w, pitch, band_h, rebuild, &end, &tail);
            }
            if (!cached) minimap_prepare_grid(view, inner_w, th);
            uint32_t dirty = moved ? end : draw_rows;
            uint32_t last = moved ? tail : 0;
            /* Deleting lines can expose rows at the bottom as well as
             * changing the edited rows above the retained interval. */
            for (unsigned part = 0; part < 2; ++part) {
                uint32_t a = part ? tail : begin;
                uint32_t b = part ? draw_rows : end;
                if (a >= b) continue;
                minimap_update_rows(view, txt, start_line, &a, &b, tab_sz, cached);
                if (rebuild || a >= b) continue;
                minimap_rasterize(view, inner_w, pitch, band_h, a, b);
                if (a < dirty) dirty = a;
                if (b > last) last = b;
            }
            if (rebuild) {
                minimap_rasterize(view, inner_w, pitch, band_h, 0, draw_rows);
                minimap_mark_rows(view, tex_h, pitch, band_h, 0, draw_rows, true);
            } else if (dirty < last) {
                minimap_mark_rows(view, tex_h, pitch, band_h, dirty, last, false);
            }
            pc->minimap_text_rev = editor_text_revision(txt);
            view->minimap_tex_w = inner_w;
            view->minimap_tex_h = tex_h;
            view->minimap_cache_rev = doc_rev;
            view->minimap_cache_theme = th;
            view->minimap_cache_start = start_line;
            view->minimap_cache_lines = draw_rows;
            view->minimap_cache_pitch = pitch;
            view->minimap_cache_band_h = band_h;
            view->minimap_cache_scale = view->mono.scale;
            view->minimap_cache_tab_sz = tab_sz;
        }
    }

    wui_tk_paint_rect(paint, mr, wui_tk_color_scale_alpha(th->elevated, 0.25f));
    wui_tk_paint_rect(paint, (wui_tk_rect2i){ mr.x, mr.y, 1, mr.height },
                      wui_tk_color_scale_alpha(th->border, 0.55f));

    const struct visual_rows *rows = &view->paint_cache->rows;
    int64_t y = scroll_position_y(view, rows);
    int64_t page_h = (int64_t)wsap_editor_view_page_lines(view) * view->line_h;
    double first = minimap_line_at_y(view, rows, y, total_lines);
    double last = minimap_line_at_y(view, rows, y + page_h, total_lines);
    int lens_y0 = mr.y + pad_y + (int)round((first - start_line) * pitch);
    int lens_h = (int)round(fmin(last - first, shown) * pitch);
    if (lens_h < 10) lens_h = 10;
    if (lens_y0 < mr.y) {
        lens_h -= (mr.y - lens_y0);
        lens_y0 = mr.y;
    }
    if (lens_y0 + lens_h > mr.y + mr.height) {
        lens_h = mr.y + mr.height - lens_y0;
    }
    if (lens_h > 0) {
        bool hot = view->minimap_hover || view->minimap_dragging;
        wui_tk_paint_rect(paint, (wui_tk_rect2i){ mr.x + 1, lens_y0, mr.width - 1, lens_h },
                          wui_tk_color_scale_alpha(th->fg_muted, hot ? 0.16f : 0.10f));
        wui_tk_paint_rect(paint, (wui_tk_rect2i){ mr.x + 1, lens_y0, mr.width - 1, 1 },
                          wui_tk_color_scale_alpha(th->border, 0.35f));
        wui_tk_paint_rect(paint, (wui_tk_rect2i){ mr.x + 1, lens_y0 + lens_h - 1, mr.width - 1, 1 },
                          wui_tk_color_scale_alpha(th->border, 0.35f));
    }

    if (draw_rows > 0u && tex_h > 0 && view->minimap_pixels) {
        int h = minimap_strip_height(tex_h);
        int x = mr.x + pad_x, base_y = mr.y + pad_y;
        const uint32_t *pixels = view->minimap_pixels;
        for (int top = 0, i = 0; top < tex_h; ++i) {
            const struct minimap_strip *strip = &view->paint_cache->strips[i];
            int bottom = top + wui_tk_min_i32(h, tex_h - top);
            if (strip->row_gen) {
                minimap_image(paint, pixels, x, base_y, inner_w, top, strip->row_begin, strip->gen);
                minimap_image(paint, pixels, x, base_y, inner_w, strip->row_begin, strip->row_end,
                              strip->row_gen);
                top = strip->row_end;
            }
            minimap_image(paint, pixels, x, base_y, inner_w, top, bottom, strip->gen);
            top = bottom;
        }
    }
}

static void draw_overlay_scrollbars(wui_tk_paint_context *paint,
                                    const wsap_editor_view *view,
                                    const wsap_theme *th,
                                    wui_tk_rect2i bounds,
                                    const struct editor_text *txt,
                                    uint32_t total_lines)
{
    draw_overview_ruler(paint, view, th, bounds, txt, total_lines);
    wsap_scrollbar_paint_thumb(&view->vbar, paint, th);
    wsap_scrollbar_paint_thumb(&view->hbar, paint, th);
}

static uint32_t advance_leading_ws(const char *bytes, uint64_t len, uint32_t tab_sz,
                                   uint32_t vcol, uint64_t *out_used, bool *out_all_ws)
{
    uint64_t i = 0u;
    while (i < len) {
        char c = bytes[i];
        if (c == ' ') {
            vcol++;
            i++;
        } else if (c == '\t') {
            vcol += tab_sz - (vcol % tab_sz);
            i++;
        } else {
            break;
        }
    }
    if (out_used) *out_used = i;
    if (out_all_ws) *out_all_ws = (i == len);
    return vcol;
}

static uint32_t line_leading_ws_vcol_fast(const struct editor_text *txt,
                                          uint32_t line_idx,
                                          uint32_t tab_sz,
                                          bool *out_all_ws)
{
    struct editor_line li;
    if (!editor_text_line(txt, line_idx, &li)) {
        if (out_all_ws) *out_all_ws = true;
        return 0u;
    }
    uint32_t vcol = 0u;
    uint64_t off = 0u;
    char chunk[128];
    /* Cap the scan so very long whitespace-only lines stay bounded without heap allocation. */
    uint64_t max_scan = li.length < 512u ? li.length : 512u;
    while (off < max_scan) {
        uint64_t take = max_scan - off;
        if (take > sizeof(chunk)) take = sizeof(chunk);
        editor_text_copy(txt, li.start + off, take, chunk);
        bool chunk_all_ws = false;
        vcol = advance_leading_ws(chunk, take, tab_sz, vcol, NULL, &chunk_all_ws);
        if (!chunk_all_ws) {
            if (out_all_ws) *out_all_ws = false;
            return vcol;
        }
        off += take;
    }
    if (out_all_ws) *out_all_ws = (off == li.length);
    return vcol;
}

/* Finds the nearest line before (step -1) or after (step 1) from that is not blank and
 * has an indentation of at most max_vcol columns. */
static bool find_indented_line(const struct editor_text *txt, uint32_t total_lines,
                               uint32_t from, int step, uint32_t max_vcol, uint32_t tab_sz,
                               uint32_t *out_line, uint32_t *out_vcol)
{
    int64_t line = from;
    for (uint32_t n = 0u; n < WSAP_GUIDE_SCAN_LIMIT; n++) {
        line += step;
        if (line < 0 || line >= (int64_t)total_lines) return false;
        bool blank = false;
        uint32_t vcol = line_leading_ws_vcol_fast(txt, (uint32_t)line, tab_sz, &blank);
        if (!blank && vcol <= max_vcol) {
            *out_line = (uint32_t)line;
            *out_vcol = vcol;
            return true;
        }
    }
    return false;
}

/* Finds the indent guide of the block that contains caret_line. A line that opens a
 * block counts as part of it, and a blank line belongs to the deeper of its neighbors.
 * The guide is the one under the line that opens the block. */
static struct active_guide find_active_guide(const struct editor_text *txt, uint32_t total_lines,
                                             uint32_t caret_line, uint32_t tab_sz)
{
    const struct active_guide none = { .first_line = 1u, .last_line = 0u };
    uint32_t line = caret_line;
    bool blank = false;
    uint32_t vcol = line_leading_ws_vcol_fast(txt, line, tab_sz, &blank);
    uint32_t near_line = 0u, near_vcol = 0u;
    if (blank) {
        vcol = 0u;
        if (find_indented_line(txt, total_lines, caret_line, -1, UINT32_MAX, tab_sz,
                               &near_line, &near_vcol)) {
            line = near_line;
            vcol = near_vcol;
        }
    }
    if (find_indented_line(txt, total_lines, caret_line, 1, UINT32_MAX, tab_sz,
                           &near_line, &near_vcol) && near_vcol > vcol) {
        line = near_line;
        vcol = near_vcol;
    }

    uint32_t above = 0u, above_vcol = 0u, below = 0u, below_vcol = 0u;
    if (vcol < tab_sz ||
        !find_indented_line(txt, total_lines, line, -1, vcol - 1u, tab_sz, &above, &above_vcol)) {
        return none;
    }
    bool has_below = find_indented_line(txt, total_lines, line, 1, vcol - 1u, tab_sz,
                                        &below, &below_vcol);
    uint32_t depth = (above_vcol > below_vcol ? above_vcol : below_vcol) / tab_sz;
    if (depth >= vcol / tab_sz) depth = vcol / tab_sz - 1u;

    /* With irregular indentation, the guide can continue past those two lines. */
    uint32_t max_vcol = (depth + 1u) * tab_sz - 1u;
    bool has_above = above_vcol <= max_vcol ||
        find_indented_line(txt, total_lines, above, -1, max_vcol, tab_sz, &above, &above_vcol);
    has_below = has_below && (below_vcol <= max_vcol ||
        find_indented_line(txt, total_lines, below, 1, max_vcol, tab_sz, &below, &below_vcol));
    return (struct active_guide){
        .depth = depth,
        .first_line = has_above ? above + 1u : 0u,
        .last_line = has_below ? below - 1u : UINT32_MAX,
    };
}

static bool is_line_byte_selected(const wsap_editor_view *view,
                                  uint64_t line_start,
                                  uint64_t byte_col,
                                  const struct line_sel_span *sels,
                                  size_t sel_count,
                                  bool sel_overflow)
{
    for (size_t i = 0u; i < sel_count; i++) {
        if (byte_col >= sels[i].start && byte_col < sels[i].end) {
            return true;
        }
    }
    if (!sel_overflow) {
        return false;
    }
    uint64_t off = line_start + byte_col;
    for (size_t ci = 0u; ci < view->cursors.count; ci++) {
        struct wsap_cursor c = view->cursors.items[ci];
        uint64_t s = wsap_cursor_start(c);
        uint64_t e = wsap_cursor_end(c);
        if (off >= s && off < e) {
            return true;
        }
    }
    return false;
}

static void batch_space_dot(struct wsap_editor_paint_cache *pc,
                            int dot_sz, float sx, float space_w, int py, int lh,
                            int gw, int max_x, wui_tk_color color)
{
    if (color.a == 0u || dot_sz <= 0) {
        return;
    }
    int dx = (int)(sx + (space_w - (float)dot_sz) * 0.5f + 0.5f);
    if (dx + dot_sz <= gw || dx >= max_x) {
        return;
    }
    int dy = py + (lh - dot_sz) / 2;
    pc_push_rect(&pc->layer3_rects, &pc->layer3_rect_count, &pc->layer3_rect_cap,
                 (wui_tk_rect2i){ dx, dy, dot_sz, dot_sz }, color);
}

static void batch_tab_arrow(struct wsap_editor_paint_cache *pc,
                            const wsap_editor_view *view, int dot_sz,
                            float sx, float tw, int py, int lh,
                            int gw, int max_x, wui_tk_color color)
{
    float scale = view->mono.scale;
    if (tw <= 2.0f * scale || color.a == 0u) {
        return;
    }
    int x0 = (int)(sx + 2.0f * scale + 0.5f);
    int x1 = (int)(sx + tw - 2.0f * scale + 0.5f);
    if (x1 <= x0 + 1) {
        x0 = (int)(sx + 1.0f * scale + 0.5f);
        x1 = (int)(sx + tw - 1.0f * scale + 0.5f);
    }
    if (x1 <= x0) {
        batch_space_dot(pc, dot_sz, sx, tw, py, lh, gw, max_x, color);
        return;
    }
    if (x1 + 2 <= gw || x0 - 2 >= max_x) {
        return;
    }
    int mid_y = py + lh / 2;
    pc_push_rect(&pc->layer3_rects, &pc->layer3_rect_count, &pc->layer3_rect_cap,
                 (wui_tk_rect2i){ x0, mid_y, x1 - x0 + 1, editor_px(view, 1) }, color);

    float head = (float)(x1 - x0) - 1.0f;
    if (head > 3.0f * scale) head = 3.0f * scale;
    if (head >= 2.0f) {
        float tip_x = (float)x1 + 0.5f;
        float cy = (float)mid_y + 0.5f * scale;
        wui_tk_vec2f chev[3] = {
            wui_tk_vec2f_make(tip_x - head, cy - head),
            wui_tk_vec2f_make(tip_x, cy),
            wui_tk_vec2f_make(tip_x - head, cy + head),
        };
        pc_push_tab_chev(pc, chev, 1.1f * scale, color);
    }
}

/* Whitespace that can get a marker in one display row. */
struct ws_row {
    enum wsap_show_whitespaces mode;
    const char *line; /* The whole line, and the offset of the row in it. */
    uint64_t len;
    uint64_t start;
    uint64_t trailing; /* Offset in line of the whitespace that ends it. */
    bool has_selection;
};

/* Returns whether the space or tab at pos in the row gets a marker. */
static bool ws_marker_visible(const struct ws_row *row, uint64_t pos, bool selected)
{
    uint64_t at = row->start + pos;
    const char *c = row->line + at;
    switch (row->mode) {
    case WSAP_SHOW_WHITESPACES_SELECTION: return selected;
    case WSAP_SHOW_WHITESPACES_NONE: return false;
    case WSAP_SHOW_WHITESPACES_ALL: return true;
    case WSAP_SHOW_WHITESPACES_TRAILING: return at >= row->trailing;
    case WSAP_SHOW_WHITESPACES_BOUNDARY:
        return selected || *c == '\t' || at == 0u || at + 1u == row->len ||
               c[-1] == ' ' || c[-1] == '\t' || c[1] == ' ' || c[1] == '\t';
    }
    return false;
}

/* Adds a dot for each visible space in bytes [seg_start, seg_end) of the row, except
 * for the first handled_lead_spaces, which a strip already covers. */
static void batch_segment_space_markers(struct wsap_editor_paint_cache *pc,
                                        const wsap_editor_view *view,
                                        const struct ws_row *row,
                                        int dot_sz,
                                        size_t seg_start,
                                        size_t seg_end,
                                        uint64_t handled_lead_spaces,
                                        const struct line_sel_span *sels,
                                        size_t sel_count,
                                        bool sel_overflow,
                                        uint64_t line_start_off,
                                        float seg_x,
                                        float space_w,
                                        int py,
                                        int lh,
                                        int gw,
                                        int max_x,
                                        bool bold,
                                        bool italic,
                                        wui_tk_color ws_unsel,
                                        wui_tk_color ws_sel)
{
    if (row->mode == WSAP_SHOW_WHITESPACES_NONE ||
        (row->mode == WSAP_SHOW_WHITESPACES_SELECTION && !row->has_selection) ||
        (row->mode == WSAP_SHOW_WHITESPACES_TRAILING && row->start + seg_end <= row->trailing)) {
        return;
    }
    const char *bytes = row->line + row->start;
    float sx = seg_x;
    size_t measured = seg_start;
    for (size_t pos = seg_start; pos < seg_end; pos++) {
        const char *found = memchr(bytes + pos, ' ', seg_end - pos);
        if (!found) break;
        pos = (size_t)(found - bytes);
        bool sel = row->has_selection &&
                   is_line_byte_selected(view, line_start_off, (uint64_t)pos,
                                         sels, sel_count, sel_overflow);
        if (pos < handled_lead_spaces || !ws_marker_visible(row, pos, sel)) continue;
        if (pos > measured) {
            sx += measure_segment_px(view, bytes + measured, pos - measured, bold, italic);
        }
        batch_space_dot(pc, dot_sz, sx, space_w, py, lh, gw, max_x, sel ? ws_sel : ws_unsel);
        sx += space_w;
        measured = pos + 1u;
    }
}

static void draw_measured_line_text(wui_tk_paint_context *paint,
                                    const wsap_editor_view *view,
                                    int x, int y, int h,
                                    const char *utf8, size_t len, float advance,
                                    wui_tk_color color, bool italic, bool bold)
{
    if (!utf8 || len == 0u || color.a == 0u) {
        return;
    }
    int cw = view->cell_w > 0 ? view->cell_w : 8;
    wui_tk_rect2i r = { x, y, wui_tk_max_i32(1, (int)ceilf(advance)), h };
    wsap_mono_paint(paint, r, wui_tk_str_from(utf8, len), color, view->fonts,
                    wsap_mono_font(&view->mono, &view->widget, view->font_size_px, bold, italic), cw);
}

static void draw_line_text(wui_tk_paint_context *paint,
                           const wsap_editor_view *view,
                           int x, int y, int h,
                           const char *utf8, size_t len,
                           wui_tk_color color, bool italic, bool bold)
{
    float advance = measure_segment_px(view, utf8, len, bold, italic);
    draw_measured_line_text(paint, view, x, y, h, utf8, len, advance, color, italic, bold);
}

#define WSAP_POPUP_MAX_LINES 16 /* Taller popups scroll. */
#define WSAP_POPUP_MAX_WIDTH 720 /* Fits an 80-column docstring at the default font size. */
#define WSAP_HOVER_DWELL_MS 360u
#define WSAP_BLAME_HOVER_DWELL_MS 250u
#define WSAP_BLAME_LINK_LABEL "Open commit diff"

/* One wrapped row of popup_text, covering [start, start + len). */
struct wsap_popup_row {
    size_t start;
    size_t len;
    int y; /* From the top of the first row of the card. */
    int height;
    float indent;
    bool is_hr;
};

static bool is_ident_byte(unsigned char c)
{
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
           (c >= '0' && c <= '9') || c == '_' || c >= 0x80u;
}

static bool is_modifier_key(uint8_t key)
{
    return key == WUI_TK_UI_KEY_LSHIFT || key == WUI_TK_UI_KEY_RSHIFT ||
           key == WUI_TK_UI_KEY_LCTRL || key == WUI_TK_UI_KEY_RCTRL ||
           key == WUI_TK_UI_KEY_LALT || key == WUI_TK_UI_KEY_RALT ||
           key == WUI_TK_UI_KEY_LSUPER || key == WUI_TK_UI_KEY_RSUPER ||
           key == WUI_TK_UI_KEY_LHYPER || key == WUI_TK_UI_KEY_RHYPER ||
           key == WUI_TK_UI_KEY_LMETA || key == WUI_TK_UI_KEY_RMETA ||
           key == WUI_TK_UI_KEY_ISO_LEVEL3_SHIFT || key == WUI_TK_UI_KEY_ISO_LEVEL5_SHIFT;
}

static size_t utf8_next_char(const char *s, size_t len, size_t pos)
{
    if (pos >= len) return len;
    size_t next = pos + 1u;
    while (next < len && ((unsigned char)s[next] & 0xC0u) == 0x80u) {
        next++;
    }
    return next;
}

static bool word_bounds_at(const wsap_editor_view *view, uint64_t off,
                           uint64_t *out_start, uint64_t *out_end)
{
    if (!view || !view->doc) return false;
    const struct editor_text *txt = editor_document_text(view->doc);
    uint32_t line = 0u;
    uint64_t col = 0u;
    if (!editor_text_locate(txt, off, &line, &col)) {
        return false;
    }
    struct editor_line li;
    struct line_buffer buffer;
    const char *bytes = read_line(txt, line, &li, &buffer);
    if (!bytes) {
        return false;
    }
    if (col >= li.length || !is_ident_byte((unsigned char)bytes[col])) {
        if (buffer.heap) free(buffer.heap);
        return false;
    }
    uint64_t s = col;
    while (s > 0u && is_ident_byte((unsigned char)bytes[s - 1u])) {
        s--;
    }
    uint64_t e = col + 1u;
    while (e < li.length && is_ident_byte((unsigned char)bytes[e])) {
        e++;
    }
    if (buffer.heap) free(buffer.heap);
    if (out_start) *out_start = li.start + s;
    if (out_end) *out_end = li.start + e;
    return true;
}

static void clear_popup_sel(wsap_editor_view *view)
{
    if (view->popup_sel.pressed) {
        wui_tk_widget_release_pointer(&view->widget);
        view->drag_autoscroll_due_ms = 0u;
    }
    view->popup_has_sel = false;
    wui_tk_text_select_clear(&view->popup_sel);
}

static void clear_popup_anchor(wsap_editor_view *view)
{
    view->popup_is_hover = false;
    view->popup_has_anchor = false;
    view->popup_anchor_line = 0u;
    view->popup_anchor_off = 0u;
    view->popup_hl_start = 0u;
    view->popup_hl_end = 0u;
    view->popup_rect_valid = false;
    view->popup_diag_end = 0u;
    view->popup_diag_severity = EDITOR_SEVERITY_HINT;
    view->blame_popup_active = false;
    view->blame_popup_hash[0] = '\0';
    view->blame_popup_link_rect = (wui_tk_rect2i){ 0 };
    view->blame_popup_hash_rect = (wui_tk_rect2i){ 0 };
    view->blame_popup_link_hover = false;
    view->debug_hover_active = false;
    view->debug_hover_expandable = false;
    view->debug_hover_expanded = false;
    view->debug_hover_selected = 0;
    view->debug_hover_first = 0;
    view->debug_hover_expr[0] = '\0';
    view->debug_hover_value[0] = '\0';
    clear_popup_sel(view);
}

#define WSAP_DEBUG_HOVER_MAX_ROWS 13

struct debug_hover_row {
    const char *text;
    size_t len;
    bool is_child;
    char owned[160];
};

static void trim_ws_range(const char *s, size_t *io_start, size_t *io_end)
{
    size_t a = *io_start;
    size_t b = *io_end;
    while (a < b && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) a++;
    while (b > a && (s[b - 1u] == ' ' || s[b - 1u] == '\t' || s[b - 1u] == '\r' || s[b - 1u] == '\n')) b--;
    *io_start = a;
    *io_end = b;
}

static int debug_hover_push_owned(struct debug_hover_row *rows, int count,
                                  const char *src, size_t len, bool is_child)
{
    if (count >= WSAP_DEBUG_HOVER_MAX_ROWS) {
        return count;
    }
    struct debug_hover_row *r = &rows[count];
    size_t max_len = sizeof(r->owned) - 1u;
    if (len > max_len) len = max_len;
    if (len > 0u) memcpy(r->owned, src, len);
    r->owned[len] = '\0';
    r->text = r->owned;
    r->len = len;
    r->is_child = is_child;
    return count + 1;
}

static int debug_hover_build_rows(const wsap_editor_view *view,
                                  struct debug_hover_row rows[WSAP_DEBUG_HOVER_MAX_ROWS])
{
    if (!view || !view->debug_hover_active) {
        return 0;
    }
    const char *val = view->debug_hover_value;
    size_t vlen = strlen(val);
    const char *nl = memchr(val, '\n', vlen);
    size_t summary_len = nl ? (size_t)(nl - val) : vlen;
    while (summary_len > 0u && (val[summary_len - 1u] == '\r' || val[summary_len - 1u] == ' ')) {
        summary_len--;
    }
    if (summary_len > 96u) summary_len = 96u;
    int n = debug_hover_push_owned(rows, 0, val, summary_len, false);
    if (!view->debug_hover_expandable || !view->debug_hover_expanded) {
        return n;
    }

    if (nl) {
        size_t pos = (size_t)(nl - val) + 1u;
        while (pos < vlen && n < WSAP_DEBUG_HOVER_MAX_ROWS) {
            const char *next = memchr(val + pos, '\n', vlen - pos);
            size_t end = next ? (size_t)(next - val) : vlen;
            size_t a = pos, b = end;
            trim_ws_range(val, &a, &b);
            if (b > a) {
                n = debug_hover_push_owned(rows, n, val + a, b - a, true);
            }
            if (!next) break;
            pos = end + 1u;
        }
        return n;
    }

    /* Split GDB/LLDB-style single-line "{a = 1, b = 2}" struct readouts into child rows. */
    const char *lbrace = memchr(val, '{', vlen);
    const char *rbrace = vlen > 0u ? val + vlen - 1u : NULL;
    while (rbrace && rbrace > val && (*rbrace == ' ' || *rbrace == '\t')) rbrace--;
    if (lbrace && rbrace && rbrace > lbrace + 1 && *rbrace == '}') {
        size_t inner_s = (size_t)(lbrace - val) + 1u;
        size_t inner_e = (size_t)(rbrace - val);
        size_t seg_s = inner_s;
        int depth = 0;
        bool in_quote = false;
        char qchar = '\0';
        for (size_t i = inner_s; i <= inner_e && n < WSAP_DEBUG_HOVER_MAX_ROWS; i++) {
            char c = (i < inner_e) ? val[i] : ',';
            if (in_quote) {
                if (c == '\\' && i + 1u < inner_e) {
                    i++;
                } else if (c == qchar) {
                    in_quote = false;
                }
                continue;
            }
            if (c == '"' || c == '\'') {
                in_quote = true;
                qchar = c;
            } else if (c == '{' || c == '[' || c == '(') {
                depth++;
            } else if (c == '}' || c == ']' || c == ')') {
                if (depth > 0) depth--;
            } else if (c == ',' && depth == 0) {
                size_t a = seg_s, b = i;
                trim_ws_range(val, &a, &b);
                if (b > a) {
                    n = debug_hover_push_owned(rows, n, val + a, b - a, true);
                }
                seg_s = i + 1u;
            }
        }
    }
    if (n == 1 && vlen > 0u) {
        n = debug_hover_push_owned(rows, n, val, vlen, true);
    }
    return n;
}

static bool has_committed_hash(const char *hash)
{
    if (!hash || !hash[0]) {
        return false;
    }
    for (size_t i = 0u; hash[i]; i++) {
        if (hash[i] != '0') {
            return true;
        }
    }
    return false;
}

static bool is_over_blame_link(const wsap_editor_view *view, wui_tk_vec2i lpos)
{
    if (!view->popup_visible || !view->blame_popup_active || !view->blame_popup_hash[0]) {
        return false;
    }
    return (view->blame_popup_link_rect.width > 0 &&
            wui_tk_rect2i_contains(view->blame_popup_link_rect, lpos)) ||
           (view->blame_popup_hash_rect.width > 0 &&
            wui_tk_rect2i_contains(view->blame_popup_hash_rect, lpos));
}

/* Appends the message without its blank lines, then the source and code. */
static void append_diagnostic(struct wsap_rich_text *rt, const struct editor_diagnostic *d)
{
    if (rt->len > 0u) wsap_rich_text_append_rule(rt);
    bool first = true;
    for (const char *line = d->message; *line;) {
        size_t len = strcspn(line, "\r\n");
        if (strspn(line, " \t") < len) {
            if (!first) wsap_rich_text_append(rt, "\n", 1u, 0u);
            wsap_rich_text_append(rt, line, len, 0u);
            first = false;
        }
        line += len;
        line += strspn(line, "\r\n");
    }
    const char *source = d->source ? d->source : "";
    const char *code = d->code ? d->code : "";
    if (!source[0] && !code[0]) return;
    wsap_rich_text_append(rt, " (", 2u, 0u);
    wsap_rich_text_append(rt, source, strlen(source), 0u);
    if (source[0] && code[0]) wsap_rich_text_append(rt, " ", 1u, 0u);
    if (d->code_url && code[0]) {
        wsap_rich_text_append_link(rt, code, strlen(code), d->code_url);
    } else {
        wsap_rich_text_append(rt, code, strlen(code), 0u);
    }
    wsap_rich_text_append(rt, ")", 1u, 0u);
}

/* Finds the diagnostics whose range contains or touches off. Appends them to out, and
 * reports the worst severity and the union of the ranges. Each output can be NULL. */
static bool collect_diagnostics_at(const wsap_editor_view *view,
                                   uint64_t off,
                                   struct wsap_rich_text *out,
                                   uint8_t *out_sev,
                                   uint64_t *out_start,
                                   uint64_t *out_end)
{
    if (out_sev) *out_sev = EDITOR_SEVERITY_HINT;
    if (out_start) *out_start = 0u;
    if (out_end) *out_end = 0u;
    if (!view || !view->diagnostics) return false;

    size_t nd = editor_diagnostics_count(view->diagnostics);
    bool found = false;
    uint8_t worst = EDITOR_SEVERITY_HINT;
    uint64_t span_s = 0u, span_e = 0u;

    for (size_t i = 0u; i < nd; i++) {
        struct editor_diagnostic d;
        if (!editor_diagnostics_get(view->diagnostics, i, &d) || !d.message || !d.message[0]) {
            continue;
        }
        uint64_t ds = d.range.start;
        uint64_t de = ds + (d.range.length > 0u ? d.range.length : 1u);
        if (off < ds || off > de) {
            continue;
        }
        if (!found) {
            found = true;
            worst = (uint8_t)d.severity;
            span_s = ds;
            span_e = de;
        } else {
            if ((uint8_t)d.severity < worst) worst = (uint8_t)d.severity;
            if (ds < span_s) span_s = ds;
            if (de > span_e) span_e = de;
        }
        if (out) append_diagnostic(out, &d);
    }
    if (found) {
        if (out_sev) *out_sev = worst;
        if (out_start) *out_start = span_s;
        if (out_end) *out_end = span_e;
    }
    return found;
}

#define WSAP_NO_DIAGNOSTICS UINT64_MAX

/* Replaces the popup content with the diagnostics at document offset diag_off, then
 * text as written, then rendered markdown. Pass WSAP_NO_DIAGNOSTICS to show none.
 * text and markdown can be NULL. Keeps the scroll offsets only when a visible popup
 * gets the content that it already shows. */
static void rebuild_popup_text(wsap_editor_view *view, uint64_t diag_off,
                               const char *text, const char *markdown)
{
    struct wsap_rich_text next = { 0 };
    view->popup_diag_severity = EDITOR_SEVERITY_HINT;
    if (diag_off != WSAP_NO_DIAGNOSTICS) {
        collect_diagnostics_at(view, diag_off, &next, &view->popup_diag_severity, NULL, NULL);
    }
    view->popup_diag_end = next.len;
    /* Selection needs a non-NULL buffer even when only the title is shown. */
    wsap_rich_text_append(&next, text ? text : "", text ? strlen(text) : 0u, 0u);
    if (markdown && markdown[0]) wsap_rich_text_append_markdown(&next, markdown, strlen(markdown));

    bool changed = next.len != view->popup_text.len ||
        (next.len > 0u && memcmp(next.text, view->popup_text.text, next.len) != 0);
    if (changed) clear_popup_sel(view);
    if (changed || !view->popup_visible) {
        for (size_t i = 0u; i < WSAP_POPUP_CARD_COUNT; i++) {
            view->popup_cards[i].scroll_px = 0;
            view->popup_cards[i].scroll_remainder_px = 0.0f;
        }
    }
    view->popup_rows_valid = false;
    view->popup_rect_valid = false;
    wsap_rich_text_free(&view->popup_text);
    view->popup_text = next;
}

static bool editor_block_caret(const wsap_editor_view *view)
{
    return view->vim && view->vim->enabled && view->vim->mode != WSAP_VIM_INSERT;
}

static size_t read_hint_gaps(const void *data, uint32_t line, struct wsap_line_gap out[WSAP_LINE_GAPS_MAX])
{
    _Static_assert(WSAP_MAX_LINE_HINTS <= WSAP_LINE_GAPS_MAX,
                   "WSAP_MAX_LINE_HINTS exceeds WSAP_LINE_GAPS_MAX");
    const wsap_editor_view *view = data;
    struct wsap_inlay_hint raw_hints[WSAP_MAX_LINE_HINTS];
    struct span_inlay_hint sh[WSAP_MAX_LINE_HINTS];
    struct editor_line li;
    if (!view->show_inlay_hints || !view->inlay_hints.count ||
        !editor_text_line(editor_document_text(view->doc), line, &li)) return 0u;
    size_t count = collect_span_inlay_hints(view, line, 0u, li.length, true, raw_hints, sh);
    for (size_t i = 0u; i < count; i++) {
        out[i] = (struct wsap_line_gap){
            .byte_col = sh[i].rel_byte,
            .columns = sh[i].total_adv / space_advance_px(view),
            .caret_after = caret_after_hint(sh[i].kind, sh[i].rel_byte >= li.length, editor_block_caret(view)),
        };
    }
    return count;
}

static void notify_caret_line_if_changed(wsap_editor_view *view)
{
    if (!view || !view->doc || (!view->on_caret_line_changed && !view->decor)) {
        return;
    }
    uint32_t primary_line = 0u;
    if (!editor_text_locate(editor_document_text(view->doc), wsap_editor_view_caret_offset(view),
                            &primary_line, NULL)) {
        return;
    }
    if (!view->last_caret_line_valid || primary_line != view->last_caret_line) {
        view->last_caret_line = primary_line;
        view->last_caret_line_valid = true;
        if (view->decor) view->decor->moved(view->decor->ud, view);
        if (view->on_caret_line_changed) view->on_caret_line_changed(view->cb_ud, view, primary_line);
    }
}

void wsap_editor_view_refresh_caret(wsap_editor_view *view)
{
    wsap_editor_view_scroll_to_caret(view);
    notify_caret_line_if_changed(view);
    wui_tk_widget_invalidate_flags(&view->widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
}

static void format_relative_time(int64_t ts, char *out, size_t cap)
{
    if (!out || cap == 0u) return;
    out[0] = '\0';
    if (ts <= 0) return;
    int64_t diff = (int64_t)time(NULL) - ts;
    if (diff < 0) diff = 0;
    if (diff < 60) {
        snprintf(out, cap, "just now");
    } else if (diff < 3600) {
        long long m = (long long)(diff / 60);
        snprintf(out, cap, m == 1 ? "%lld min ago" : "%lld mins ago", m);
    } else if (diff < 86400) {
        long long h = (long long)(diff / 3600);
        snprintf(out, cap, h == 1 ? "%lld hr ago" : "%lld hrs ago", h);
    } else if (diff < 172800) {
        snprintf(out, cap, "yesterday");
    } else if (diff < 86400 * 14) {
        snprintf(out, cap, "%lld days ago", (long long)(diff / 86400));
    } else if (diff < 86400 * 60) {
        snprintf(out, cap, "%lld weeks ago", (long long)(diff / (86400 * 7)));
    } else if (diff < 86400 * 365) {
        snprintf(out, cap, "%lld months ago", (long long)(diff / (86400 * 30)));
    } else {
        long long y = (long long)(diff / (86400 * 365));
        snprintf(out, cap, y <= 1 ? "1 year ago" : "%lld years ago", y);
    }
}

static void format_blame_summary(const char *src, char *out, size_t cap)
{
    if (!out || cap == 0u) return;
    out[0] = '\0';
    if (!src || !src[0]) return;
    size_t len = 0u;
    while (src[len] && src[len] != '\n' && src[len] != '\r') {
        len++;
    }
    size_t limit = cap - 1u;
    if (limit > 72u) limit = 72u;
    if (len <= limit) {
        memcpy(out, src, len);
        out[len] = '\0';
        return;
    }
    size_t cut = limit > 3u ? limit - 3u : limit;
    while (cut > 0u && ((unsigned char)src[cut] & 0xC0u) == 0x80u) {
        cut--;
    }
    memcpy(out, src, cut);
    if (cut + 3u < cap) {
        memcpy(out + cut, "...", 3u);
        out[cut + 3u] = '\0';
    } else {
        out[cut] = '\0';
    }
}

static size_t format_inline_blame(const struct wsap_blame_line *bl, char *out, size_t cap)
{
    if (!bl || !out || cap == 0u) return 0u;
    char rel[48];
    char sum[80];
    format_relative_time(bl->timestamp, rel, sizeof(rel));
    format_blame_summary(bl->summary, sum, sizeof(sum));
    bool ha = bl->author[0] != '\0';
    bool ht = rel[0] != '\0';
    bool hs = sum[0] != '\0';
    int n = 0;
    if (ha && ht && hs) {
        n = snprintf(out, cap, "%s, %s \xC2\xB7 %s", bl->author, rel, sum);
    } else if (ha && ht) {
        n = snprintf(out, cap, "%s, %s", bl->author, rel);
    } else if (ha && hs) {
        n = snprintf(out, cap, "%s \xC2\xB7 %s", bl->author, sum);
    } else if (ht && hs) {
        n = snprintf(out, cap, "%s \xC2\xB7 %s", rel, sum);
    } else if (ha) {
        n = snprintf(out, cap, "%s", bl->author);
    } else if (ht) {
        n = snprintf(out, cap, "%s", rel);
    } else if (hs) {
        n = snprintf(out, cap, "%s", sum);
    }
    return n > 0 ? ((size_t)n < cap ? (size_t)n : cap - 1u) : 0u;
}

static const struct wsap_blame_line *current_blame(const wsap_editor_view *view, uint32_t line)
{
    if (view->blame_revision != editor_document_revision(view->doc)) return NULL;
    return wsap_blame_get(&view->blame, line);
}

static void open_blame_hover_popup(wsap_editor_view *view, uint32_t line)
{
    if (!view || !view->blame_inline_valid || view->blame_inline_line != line) {
        return;
    }
    const struct wsap_blame_line *bl = current_blame(view, line);
    if (!bl) {
        return;
    }
    char rel[48];
    format_relative_time(bl->timestamp, rel, sizeof(rel));
    bool has_hash = has_committed_hash(bl->hash);
    bool has_author = bl->author[0] != '\0';
    bool has_time = rel[0] != '\0';

    size_t pos = 0u;
    view->popup_title[0] = '\0';
    if (has_hash) {
        int n = snprintf(view->popup_title + pos, sizeof(view->popup_title) - pos, "%s", bl->hash);
        if (n > 0) pos += (size_t)n < sizeof(view->popup_title) - pos ? (size_t)n : sizeof(view->popup_title) - pos - 1u;
    }
    if (has_author) {
        int n = snprintf(view->popup_title + pos, sizeof(view->popup_title) - pos,
                         "%s%s", pos > 0u ? " \xC2\xB7 " : "", bl->author);
        if (n > 0) pos += (size_t)n < sizeof(view->popup_title) - pos ? (size_t)n : sizeof(view->popup_title) - pos - 1u;
    }
    if (has_time) {
        (void)snprintf(view->popup_title + pos, sizeof(view->popup_title) - pos,
                       "%s%s", pos > 0u ? " \xC2\xB7 " : "", rel);
    }

    rebuild_popup_text(view, WSAP_NO_DIAGNOSTICS,
                       bl->summary[0] ? bl->summary : "No commit message", NULL);

    view->hover_pending = false;
    view->popup_visible = true;
    view->popup_is_hover = true;
    view->popup_has_anchor = true;
    view->popup_anchor_line = line;
    view->popup_anchor_off = 0u;
    view->popup_hl_start = 0u;
    view->popup_hl_end = 0u;
    view->blame_popup_active = true;
    view->blame_popup_link_hover = false;
    view->blame_popup_link_rect = (wui_tk_rect2i){ 0 };
    view->blame_popup_hash_rect = (wui_tk_rect2i){ 0 };
    if (has_hash) {
        snprintf(view->blame_popup_hash, sizeof(view->blame_popup_hash), "%s", bl->hash);
    } else {
        view->blame_popup_hash[0] = '\0';
    }
    wui_tk_widget_invalidate_flags(&view->widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
}

/* Part of a popup row with uniform style. */
struct popup_piece {
    size_t start;
    size_t len;
    const char *url;
    unsigned styles;
    uint8_t tok;
    bool bold;
    bool italic;
};

/* Returns the longest uniformly styled piece that starts at from and ends by to. */
static struct popup_piece popup_piece_at(const wsap_editor_view *view, size_t from, size_t to)
{
    struct popup_piece piece = { .start = from, .len = to - from };
    const struct wsap_rich_run *run = wsap_rich_text_run_at(&view->popup_text, from);
    if (!run) return piece;
    size_t end = run->start;
    if (run->start <= from) {
        end = run->start + run->len;
        piece.url = run->url;
        piece.styles = run->styles;
        piece.tok = run->tok;
        piece.bold = (run->styles & WSAP_RICH_BOLD) != 0u || run->tok == WSAP_TOK_HEADING;
        piece.italic = (run->styles & WSAP_RICH_ITALIC) != 0u ||
                       run->tok == WSAP_TOK_COMMENT || run->tok == WSAP_TOK_EMPHASIS;
    }
    if (end < to) piece.len = end - from;
    return piece;
}

static float measure_popup_px(const wsap_editor_view *view, size_t from, size_t to)
{
    float w = 0.0f;
    while (from < to) {
        struct popup_piece piece = popup_piece_at(view, from, to);
        w += measure_segment_px(view, view->popup_text.text + from, piece.len,
                                piece.bold, piece.italic);
        from += piece.len;
    }
    return w;
}

/* Returns the indentation for the continuation rows of the line [start, end), so
 * that wrapped list items and code stay visually attached to their first row. */
static float popup_hanging_indent_px(const wsap_editor_view *view, size_t start, size_t end,
                                     float max_w)
{
    const char *text = view->popup_text.text;
    size_t body = start;
    while (body < end && text[body] == ' ') body++;
    if (body == end) return 0.0f;
    struct popup_piece piece = popup_piece_at(view, body, end);
    float extra = 0.0f;
    if (piece.styles & WSAP_RICH_MARKER) {
        body += piece.len;
    } else if (piece.styles & WSAP_RICH_CODE_BLOCK) {
        extra = 4.0f * space_advance_px(view);
    }
    return fminf(measure_popup_px(view, start, body) + extra, max_w * 0.5f);
}

/* Returns the end of the text that fits in max_w from pos: after the last whole
 * word, or inside the first word when even that is too wide. Such a word breaks
 * after punctuation in the second half of the row, or else at the edge. */
static size_t popup_row_end(const wsap_editor_view *view, size_t pos, size_t end, float max_w)
{
    const char *text = view->popup_text.text;
    size_t fit = pos;
    for (size_t scan = pos; scan < end;) {
        while (scan < end && text[scan] == ' ') scan++;
        while (scan < end && text[scan] != ' ') scan++;
        if (measure_popup_px(view, pos, scan) > max_w) break;
        fit = scan;
    }
    if (fit > pos) return fit;
    fit = utf8_next_char(text, end, pos);
    while (fit < end) {
        size_t next = utf8_next_char(text, end, fit);
        if (measure_popup_px(view, pos, next) > max_w) break;
        fit = next;
    }
    for (size_t at = fit; at < end && at > pos + (fit - pos) / 2u; at--) {
        if (ispunct((unsigned char)text[at - 1u]) && !ispunct((unsigned char)text[at])) return at;
    }
    return fit;
}

static struct wsap_popup_row *push_popup_row(wsap_editor_view *view)
{
    if (view->popup_row_count == view->popup_row_cap) {
        size_t cap = view->popup_row_cap ? view->popup_row_cap * 2u : 32u;
        struct wsap_popup_row *grown = realloc(view->popup_rows, cap * sizeof(*grown));
        if (!grown) return NULL;
        view->popup_rows = grown;
        view->popup_row_cap = cap;
    }
    struct wsap_popup_row *row = &view->popup_rows[view->popup_row_count++];
    *row = (struct wsap_popup_row){ 0 };
    return row;
}

/* Splits popup_text into popup_rows no wider than max_w, collapses blank lines, and
 * assigns the rows to the cards. Keeps the current rows when neither the text, the
 * font, nor max_w changed. An allocation failure drops the remaining rows. */
static void wrap_popup_text(wsap_editor_view *view, float max_w)
{
    if (view->popup_rows_valid && view->popup_wrap_w == max_w) return;
    const char *text = view->popup_text.text;
    size_t len = view->popup_text.len;
    bool prev_blank = true;
    view->popup_row_count = 0u;
    for (size_t i = 0u; i < WSAP_POPUP_CARD_COUNT; i++) {
        view->popup_cards[i].first_row = 0u;
        view->popup_cards[i].row_count = 0u;
        view->popup_cards[i].rows_w = 0.0f;
    }
    struct wsap_popup_card *card = &view->popup_cards[WSAP_POPUP_CARD_DIAG];

    for (size_t next = 0u; next < len;) {
        size_t start = next;
        if (start >= view->popup_diag_end && card == &view->popup_cards[WSAP_POPUP_CARD_DIAG]) {
            card->row_count = view->popup_row_count;
            card = &view->popup_cards[WSAP_POPUP_CARD_BODY];
            card->first_row = view->popup_row_count;
            prev_blank = true;
        }
        size_t end = start + strcspn(text + start, "\r\n");
        next = end;
        if (next < len && text[next] == '\r') next++;
        if (next < len && text[next] == '\n') next++;
        while (end > start && text[end - 1u] == ' ') end--;

        const struct wsap_rich_run *run = wsap_rich_text_run_at(&view->popup_text, start);
        bool is_hr = run && run->start <= start && (run->styles & WSAP_RICH_RULE);
        if (is_hr || end == start) {
            size_t count = view->popup_row_count;
            if (is_hr ? count > 0u && !view->popup_rows[count - 1u].is_hr : !prev_blank) {
                struct wsap_popup_row *row = push_popup_row(view);
                if (!row) break;
                row->start = start;
                row->is_hr = is_hr;
            }
            prev_blank = true;
            continue;
        }
        prev_blank = false;

        float hang = popup_hanging_indent_px(view, start, end, max_w);
        for (size_t pos = start; pos < end;) {
            struct wsap_popup_row *row = push_popup_row(view);
            if (!row) break;
            row->start = pos;
            row->indent = pos > start ? hang : 0.0f;
            size_t row_end = popup_row_end(view, pos, end, max_w - row->indent);
            row->len = row_end - pos;
            card->rows_w = fmaxf(card->rows_w, row->indent + measure_popup_px(view, pos, row_end));
            pos = row_end;
            while (pos < end && text[pos] == ' ') pos++;
        }
    }

    while (view->popup_row_count > card->first_row &&
           view->popup_rows[view->popup_row_count - 1u].len == 0u) {
        view->popup_row_count--;
    }
    card->row_count = view->popup_row_count - card->first_row;
    int y = 0;
    for (size_t i = 0u; i < view->popup_row_count; i++) {
        struct wsap_popup_row *row = &view->popup_rows[i];
        if (i == view->popup_cards[WSAP_POPUP_CARD_BODY].first_row) y = 0;
        row->y = y;
        row->height = row->is_hr ? view->popup_rule_h : (view->line_h > 0 ? view->line_h : 20);
        y += row->height;
    }
    view->popup_wrap_w = max_w;
    view->popup_rows_valid = true;
}

/* Returns the height of all rows of card, including the ones scrolled out of view. */
static int popup_rows_height(const wsap_editor_view *view, const struct wsap_popup_card *card)
{
    if (card->row_count == 0u) return 0;
    const struct wsap_popup_row *last = &view->popup_rows[card->first_row + card->row_count - 1u];
    return last->y + last->height;
}

/* Paints one popup row with its top-left corner at (x, y). */
static void paint_popup_row(wui_tk_paint_context *paint, const wsap_editor_view *view,
                            const wsap_theme *th, const struct wsap_popup_row *row,
                            float x, int y, int lh, wui_tk_color base)
{
    size_t end = row->start + row->len;
    for (size_t pos = row->start; pos < end;) {
        struct popup_piece piece = popup_piece_at(view, pos, end);
        const char *text = view->popup_text.text + pos;
        float w = measure_segment_px(view, text, piece.len, piece.bold, piece.italic);
        int px = (int)(x + 0.5f);
        int pw = (int)(x + w + 0.5f) - px;
        wui_tk_color color = base;
        if (piece.styles & WSAP_RICH_CODE_BLOCK) color = th->tok[piece.tok];
        if (piece.styles & (WSAP_RICH_QUOTE | WSAP_RICH_MARKER)) color = th->fg_muted;
        if (piece.styles & WSAP_RICH_LINK) color = th->accent;
        if (piece.styles & WSAP_RICH_CODE) {
            int out = editor_px(view, 1);
            wui_tk_paint_rounded_rect(paint,
                                      (wui_tk_rect2i){ px - out, y + out, pw + 2 * out, lh - 2 * out },
                                      editor_px(view, 3), wui_tk_color_scale_alpha(th->fg, 0.10f));
        }
        draw_line_text(paint, view, px, y, lh, text, piece.len, color, piece.italic, piece.bold);
        if (piece.styles & WSAP_RICH_LINK) {
            wui_tk_paint_rect(paint, (wui_tk_rect2i){ px, y + lh - editor_px(view, 2), pw, editor_px(view, 1) },
                              wui_tk_color_scale_alpha(color, 0.72f));
        }
        x += w;
        pos += piece.len;
    }
}

static int popup_max_width(const wsap_editor_view *view, wui_tk_rect2i bounds)
{
    int avail = bounds.width - view->gutter_w - editor_px(view, 24);
    if (avail < editor_px(view, 120)) avail = bounds.width - editor_px(view, 16);
    return wui_tk_min_i32(avail, editor_px(view, WSAP_POPUP_MAX_WIDTH));
}

static wui_tk_rect2i position_popup_rect(const wsap_editor_view *view,
                                         wui_tk_rect2i bounds,
                                         int anchor_x,
                                         int anchor_y,
                                         bool anchor_found,
                                         int pw,
                                         int ph)
{
    int gw = view->gutter_w;
    int lh = view->line_h > 0 ? view->line_h : 20;
    int top_pad = view->pad_y;
    ph = wui_tk_min_i32(ph, bounds.height - 2 * top_pad);
    if (!anchor_found) {
        anchor_x = gw + editor_px(view, 24);
        anchor_y = (view->popup_anchor_line < top_line(view))
            ? top_pad
            : bounds.height - ph - lh - 2 * top_pad;
    }

    int edge = editor_px(view, 6);
    int gap = top_pad;
    int below_y = anchor_y + lh + gap;
    int above_y = anchor_y - ph - gap;
    bool fits_above = above_y >= top_pad;
    bool fits_below = below_y + ph <= bounds.height - edge;
    int space_above = anchor_y - gap - top_pad;
    int space_below = bounds.height - edge - below_y;
    bool place_above = view->popup_is_hover
        ? (fits_above || (!fits_below && space_above >= space_below))
        : (!fits_below && (fits_above || space_above > space_below));
    int py;
    if (place_above) {
        py = fits_above ? above_y : top_pad;
        if (!fits_above && space_above >= view->popup_pad * 2 + lh && ph > space_above) {
            ph = space_above;
        }
    } else {
        py = below_y;
        if (!fits_below && space_below >= view->popup_pad * 2 + lh && ph > space_below) {
            ph = space_below;
        }
    }
    if (py + ph > bounds.height - top_pad) py = bounds.height - ph - top_pad;
    if (py < top_pad) py = top_pad;

    int px = wui_tk_max_i32(anchor_x, gw + edge);
    px = wui_tk_max_i32(edge, wui_tk_min_i32(px, bounds.width - pw - edge));
    return (wui_tk_rect2i){ px, py, pw, ph };
}

/* Sets the geometry and scroll range of card. head_h and foot_h are the heights above
 * and below its rows. */
static void place_popup_card(const wsap_editor_view *view, struct wsap_popup_card *card,
                             wui_tk_rect2i rect, int head_h, int foot_h)
{
    int pad = view->popup_pad;
    int body_h = wui_tk_max_i32(0, rect.height - pad * 2 - head_h - foot_h);
    card->rect = rect;
    card->body = (wui_tk_rect2i){ rect.x + pad, rect.y + pad + head_h, rect.width - pad * 2, body_h };
    card->scroll_max = wui_tk_max_i32(0, popup_rows_height(view, card) - body_h);
    card->scroll_px = (int)wui_tk_scroll_clamp(card->scroll_px, card->scroll_max,
                                               &card->scroll_remainder_px);
}

/* Lays out the text popup near its anchor: sets popup_rect, which spans both cards, and
 * the geometry of each card. Returns false when the popup has nothing to show. */
static bool layout_text_popup(wsap_editor_view *view, wui_tk_rect2i bounds,
                              int anchor_x, int anchor_y, bool anchor_found)
{
    int lh = view->line_h > 0 ? view->line_h : 20;
    int pad = view->popup_pad;

    int max_pw = popup_max_width(view, bounds);
    int max_content_w = max_pw - pad * 2;
    if (max_content_w < view->cell_w || bounds.height < 2 * (view->pad_y + pad) + lh) return false;

    wrap_popup_text(view, (float)max_content_w);
    struct wsap_popup_card *diag = &view->popup_cards[WSAP_POPUP_CARD_DIAG];
    struct wsap_popup_card *body = &view->popup_cards[WSAP_POPUP_CARD_BODY];
    diag->rect = body->rect = (wui_tk_rect2i){ 0 };
    bool has_title = view->popup_title[0] != '\0';
    bool show_diag = diag->row_count > 0u;
    bool show_body = has_title || body->row_count > 0u;
    if (!show_diag && !show_body) return false;

    bool has_blame_link = view->blame_popup_active && view->blame_popup_hash[0] != '\0';
    float widths[WSAP_POPUP_CARD_COUNT] = { diag->rows_w, body->rows_w };
    if (has_title) {
        widths[WSAP_POPUP_CARD_BODY] =
            fmaxf(body->rows_w, measure_segment_px(view, view->popup_title,
                                                   strlen(view->popup_title), true, false));
    }
    if (has_blame_link) {
        widths[WSAP_POPUP_CARD_BODY] =
            fmaxf(widths[WSAP_POPUP_CARD_BODY],
                  measure_segment_px(view, WSAP_BLAME_LINK_LABEL,
                                     sizeof(WSAP_BLAME_LINK_LABEL) - 1u, false, false));
    }
    int card_w[WSAP_POPUP_CARD_COUNT];
    for (size_t i = 0u; i < WSAP_POPUP_CARD_COUNT; i++) {
        int w = (int)(fminf(widths[i], (float)max_content_w) + 0.5f) + pad * 2;
        card_w[i] = wui_tk_min_i32(wui_tk_max_i32(w, 80), max_pw);
    }

    int max_rows_h = WSAP_POPUP_MAX_LINES * lh;
    int rows_h = popup_rows_height(view, body);
    int head_h = has_title ? lh + (rows_h > 0 ? editor_px(view, 4) : 0) : 0;
    int foot_h = has_blame_link ? view->popup_rule_h + lh : 0;
    int body_h = show_body ? pad * 2 + head_h + wui_tk_min_i32(rows_h, max_rows_h) + foot_h : 0;
    int diag_h = show_diag
        ? pad * 2 + wui_tk_min_i32(popup_rows_height(view, diag), max_rows_h) : 0;
    int gap = show_diag && show_body ? editor_px(view, 6) : 0;
    wui_tk_rect2i pr = position_popup_rect(
        view, bounds, anchor_x, anchor_y, anchor_found,
        wui_tk_max_i32(show_diag ? card_w[WSAP_POPUP_CARD_DIAG] : 0,
                       show_body ? card_w[WSAP_POPUP_CARD_BODY] : 0),
        diag_h + gap + body_h);

    /* When neither side of the anchor has room, the body shrinks first, down to one row. */
    if (show_diag && show_body) {
        int min_body_h = wui_tk_min_i32(body_h, pad * 2 + head_h + lh + foot_h);
        diag_h = wui_tk_max_i32(0, wui_tk_min_i32(diag_h, pr.height - gap - min_body_h));
    }
    bool above = anchor_found && pr.y < anchor_y;
    if (show_body) {
        int h = show_diag ? wui_tk_max_i32(0, pr.height - gap - diag_h) : pr.height;
        place_popup_card(view, body,
                         (wui_tk_rect2i){ pr.x, above ? pr.y : pr.y + pr.height - h,
                                          card_w[WSAP_POPUP_CARD_BODY], h },
                         head_h, foot_h);
    }
    if (show_diag) {
        int h = show_body ? diag_h : pr.height;
        place_popup_card(view, diag,
                         (wui_tk_rect2i){ pr.x, above ? pr.y + pr.height - h : pr.y,
                                          card_w[WSAP_POPUP_CARD_DIAG], h },
                         0, 0);
    }
    view->popup_rect = pr;
    return true;
}

static void debug_hover_paint_popup(wui_tk_paint_context *paint,
                                    wsap_editor_view *view,
                                    const wsap_theme *th,
                                    wui_tk_rect2i bounds,
                                    int anchor_x,
                                    int anchor_y,
                                    bool anchor_found,
                                    wui_tk_rect2i anchor_rect)
{
    struct debug_hover_row rows[WSAP_DEBUG_HOVER_MAX_ROWS];
    int row_count = debug_hover_build_rows(view, rows);
    if (row_count <= 0) {
        return;
    }
    int lh = view->line_h > 0 ? view->line_h : 20;
    int max_pw = popup_max_width(view, bounds);
    if (max_pw < 2 * view->popup_pad + view->cell_w) return;

    const char *expr = view->debug_hover_expr[0] ? view->debug_hover_expr : "expr";
    size_t expr_len = strlen(expr);
    float root_w = editor_px(view, 16) + measure_segment_px(view, expr, expr_len, true, false) +
                   measure_segment_px(view, " = ", 3u, false, false) +
                   measure_segment_px(view, rows[0].text, rows[0].len, false, false);
    float content_w = root_w;
    for (int i = 1; i < row_count; i++) {
        float rw = editor_px(view, 20) + measure_segment_px(view, rows[i].text, rows[i].len, false, false);
        if (rw > content_w) content_w = rw;
    }
    int pw = (int)(content_w + 0.5f) + view->popup_pad * 2 + 6;
    if (pw < 120) pw = 120;
    if (pw > max_pw) pw = max_pw;
    int ph = view->popup_pad * 2 + row_count * lh;

    wui_tk_rect2i pr = position_popup_rect(view, bounds, anchor_x, anchor_y, anchor_found, pw, ph);
    int visible_rows = (pr.height - 2 * view->popup_pad) / lh;
    if (visible_rows <= 0) return;
    pr.height = 2 * view->popup_pad + visible_rows * lh;
    int px = pr.x, py = pr.y;
    pw = pr.width;
    view->popup_rect = pr;
    view->popup_anchor_rect = anchor_rect;
    view->popup_rect_valid = true;

    int sel = view->debug_hover_selected;
    if (sel < 0) sel = 0;
    if (sel >= row_count) sel = row_count - 1;
    view->debug_hover_selected = sel;
    int first = wui_tk_min_i32(view->debug_hover_first, row_count - visible_rows);
    view->debug_hover_first = wui_tk_clamp_i32(first, sel - visible_rows + 1, sel);

    wui_tk_paint_shadow(paint, pr, 6, 12, wui_tk_rgba(0, 0, 0, 120));
    wui_tk_paint_rounded_rect(paint, pr, 6, th->elevated);
    wui_tk_scene_add_rounded_rect_stroke_px(paint->scene, pr, 6, 1, th->border);
    wui_tk_paint_push_clip(paint, (wui_tk_rect2i){ px + 1, py + 1, pw - 2, pr.height - 2 });

    int cur_y = py + view->popup_pad;
    for (int i = view->debug_hover_first; i < view->debug_hover_first + visible_rows; i++) {
        if (i == sel) {
            wui_tk_rect2i row_r = { px + 4, cur_y, pw - 8, lh };
            wui_tk_paint_rounded_rect(paint, row_r, 4, wui_tk_color_scale_alpha(th->accent, 0.16f));
            wui_tk_paint_rect(paint, (wui_tk_rect2i){ px + 4, cur_y + 2, 2, lh - 4 }, th->accent);
        }
        int rx = px + view->popup_pad;
        if (i == 0) {
            if (view->debug_hover_expandable) {
                const char *chev = view->debug_hover_expanded ? "v" : ">";
                draw_line_text(paint, view, rx, cur_y, lh, chev, 1u, th->fg_muted, false, false);
            }
            rx += editor_px(view, 14);
            draw_line_text(paint, view, rx, cur_y, lh, expr, expr_len, th->accent, false, true);
            rx += (int)(measure_segment_px(view, expr, expr_len, true, false) + 0.5f);
            draw_line_text(paint, view, rx, cur_y, lh, " = ", 3u, th->fg_muted, false, false);
            rx += (int)(measure_segment_px(view, " = ", 3u, false, false) + 0.5f);
            draw_line_text(paint, view, rx, cur_y, lh, rows[0].text, rows[0].len, th->fg, false, false);
        } else {
            rx += editor_px(view, 18);
            const char *eq = memchr(rows[i].text, '=', rows[i].len);
            const char *colon = eq ? eq : memchr(rows[i].text, ':', rows[i].len);
            if (colon && colon > rows[i].text) {
                size_t klen = (size_t)(colon - rows[i].text) + 1u;
                draw_line_text(paint, view, rx, cur_y, lh, rows[i].text, klen, th->fg_muted, false, false);
                rx += (int)(measure_segment_px(view, rows[i].text, klen, false, false) + 0.5f);
                if (klen < rows[i].len) {
                    draw_line_text(paint, view, rx, cur_y, lh,
                                   rows[i].text + klen, rows[i].len - klen, th->fg, false, false);
                }
            } else {
                draw_line_text(paint, view, rx, cur_y, lh, rows[i].text, rows[i].len, th->fg, false, false);
            }
        }
        cur_y += lh;
    }
    wui_tk_paint_pop_clip(paint);
}

/* Returns the card of the text popup at local_pos, or NULL. */
static const struct wsap_popup_card *popup_card_at(const wsap_editor_view *view,
                                                   wui_tk_vec2i local_pos)
{
    if (!view->popup_visible || !view->popup_rect_valid || view->debug_hover_active ||
        view->popup_mode != WSAP_POPUP_TEXT) {
        return NULL;
    }
    for (size_t i = 0u; i < WSAP_POPUP_CARD_COUNT; i++) {
        if (wui_tk_rect2i_contains(view->popup_cards[i].rect, local_pos)) return &view->popup_cards[i];
    }
    return NULL;
}

static bool popup_contains(const wsap_editor_view *view, wui_tk_vec2i local_pos)
{
    if (!view->popup_visible || !view->popup_rect_valid) return false;
    if (view->debug_hover_active || view->popup_mode != WSAP_POPUP_TEXT) {
        return wui_tk_rect2i_contains(view->popup_rect, local_pos) ||
               wui_tk_rect2i_contains(view->item_preview.rect, local_pos);
    }
    return popup_card_at(view, local_pos) != NULL;
}

/* Returns the index of the row of card nearest to the widget-local y. */
static size_t popup_row_at(const wsap_editor_view *view, const struct wsap_popup_card *card, int y)
{
    const struct wsap_popup_row *rows = view->popup_rows;
    y = wui_tk_max_i32(wui_tk_min_i32(y - card->body.y, card->body.height - 1), 0) + card->scroll_px;
    size_t pick = card->first_row;
    size_t end = card->first_row + card->row_count;
    while (pick + 1u < end && y >= rows[pick].y + rows[pick].height) pick++;
    return pick;
}

/* Returns the popup_text offset nearest to local_pos among the visible rows of card. */
static size_t popup_hit_offset(wsap_editor_view *view, const struct wsap_popup_card *card,
                               wui_tk_vec2i local_pos)
{
    if (!view->popup_rect_valid) return 0u;
    wrap_popup_text(view, view->popup_wrap_w);
    if (card->row_count == 0u) return 0u;

    const struct wsap_popup_row *rows = view->popup_rows;
    size_t pick = popup_row_at(view, card, local_pos.y);
    if (rows[pick].is_hr) {
        if (pick + 1u < card->first_row + card->row_count) pick++;
        else if (pick > card->first_row) pick--;
    }
    size_t end = rows[pick].start + rows[pick].len;
    float x = (float)card->body.x + rows[pick].indent;
    size_t pos = rows[pick].start;
    while (pos < end) {
        size_t next = utf8_next_char(view->popup_text.text, end, pos);
        float w = measure_popup_px(view, pos, next);
        if ((float)local_pos.x < x + w * 0.5f) break;
        x += w;
        pos = next;
    }
    return pos;
}

/* Returns the target of the popup link at local_pos, or NULL. */
static const char *popup_link_at(const wsap_editor_view *view, wui_tk_vec2i local_pos)
{
    const struct wsap_popup_card *card = popup_card_at(view, local_pos);
    if (!card || !view->popup_rows_valid || card->row_count == 0u ||
        !wui_tk_rect2i_contains(card->body, local_pos)) {
        return NULL;
    }
    const struct wsap_popup_row *row = &view->popup_rows[popup_row_at(view, card, local_pos.y)];
    size_t end = row->start + row->len;
    float x = (float)card->body.x + row->indent;
    for (size_t pos = row->start; pos < end && (float)local_pos.x >= x;) {
        struct popup_piece piece = popup_piece_at(view, pos, end);
        x += measure_popup_px(view, pos, pos + piece.len);
        if ((float)local_pos.x < x) return piece.url;
        pos += piece.len;
    }
    return NULL;
}

static void scroll_popup_card(wsap_editor_view *view, struct wsap_popup_card *card, int64_t dy)
{
    int next = (int)wui_tk_scroll_clamp(card->scroll_px + dy, card->scroll_max,
                                        &card->scroll_remainder_px);
    if (next == card->scroll_px) return;
    card->scroll_px = next;
    wui_tk_widget_invalidate_flags(&view->widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
}

/* Extends a popup selection drag to the text at pos, in surface coordinates. The drag
 * stays in the card in which it started. */
static void drag_popup_selection(wsap_editor_view *view, wui_tk_vec2i pos)
{
    wui_tk_vec2i lpos = { pos.x - view->widget.bounds.x, pos.y - view->widget.bounds.y };
    size_t hit = popup_hit_offset(view, &view->popup_cards[view->popup_sel_card], lpos);
    if (wui_tk_text_select_drag(&view->popup_sel, view->popup_text.text,
                                view->popup_text.len, hit, pos, 2)) {
        wui_tk_widget_invalidate_flags(&view->widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
    }
}

/* Returns the rows that a drag at y scrolls per autoscroll tick: negative above
 * [top, bottom), positive below it, and faster farther away. */
static int drag_autoscroll_rows(int y, int top, int bottom)
{
    if (y < top) return wui_tk_max_i32(-4, -(1 + (top - y) / 24));
    if (y >= bottom) return wui_tk_min_i32(4, 1 + (y - bottom) / 24);
    return 0;
}

/* As above for a popup selection drag, or 0 when there is nothing left to scroll to. */
static int popup_autoscroll_rows(const wsap_editor_view *view)
{
    if (!view->popup_sel.pressed || !view->popup_sel.dragged || !view->popup_visible ||
        !view->popup_rect_valid) {
        return 0;
    }
    const struct wsap_popup_card *card = &view->popup_cards[view->popup_sel_card];
    int top = view->widget.bounds.y + card->body.y;
    int rows = drag_autoscroll_rows(view->drag_last_pos.y, top, top + card->body.height);
    int limit = rows < 0 ? 0 : card->scroll_max;
    return card->scroll_px == limit ? 0 : rows;
}

static bool point_in_popup_or_bridge(const wsap_editor_view *view, wui_tk_vec2i local_pos)
{
    if (!view->popup_visible || !view->popup_is_hover || !view->popup_rect_valid) {
        return false;
    }
    wui_tk_rect2i pr = view->popup_rect;
    if (wui_tk_rect2i_contains(pr, local_pos)) {
        return true;
    }
    wui_tk_rect2i ar = view->popup_anchor_rect;
    if (ar.width <= 0 || ar.height <= 0) {
        return false;
    }
    int bx0 = ar.x - 4;
    int bx1 = ar.x + ar.width + 4;
    int py0 = pr.y;
    int py1 = pr.y + pr.height;
    int ay0 = ar.y;
    int ay1 = ar.y + ar.height;
    if (local_pos.x < bx0 || local_pos.x > bx1) {
        return false;
    }
    /* Bridge covers only the gap between anchor rect and popup card. */
    if (py1 <= ay0 && local_pos.y >= py1 - 2 && local_pos.y <= ay0 + 2) {
        return true;
    }
    if (py0 >= ay1 && local_pos.y >= ay1 - 2 && local_pos.y <= py0 + 2) {
        return true;
    }
    return false;
}

#define WSAP_POPUP_LIST_MAX_VIS 10u
#define WSAP_POPUP_LIST_MIN_W 240
#define WSAP_POPUP_LIST_MAX_W 540
#define WSAP_POPUP_LABEL_X 36
#define WSAP_POPUP_RIGHT_PAD 12
#define WSAP_POPUP_COLUMN_GAP 16
#define WSAP_ITEM_PREVIEW_MIN_W 240
/* Width and rows that make the space to the right of the list good enough. */
#define WSAP_ITEM_PREVIEW_SIDE_W 360
#define WSAP_ITEM_PREVIEW_SIDE_ROWS 6
#define WSAP_ITEM_PREVIEW_MAX_ROWS 24
#define WSAP_DRAG_AUTOSCROLL_MS 45u
#define WSAP_FLASH_MS 200u
#define WSAP_BRACKET_SCAN_WINDOW 65536u

static unsigned char ascii_lower(unsigned char c)
{
    return (c >= 'A' && c <= 'Z') ? (unsigned char)(c + ('a' - 'A')) : c;
}

static bool is_ident_ascii(unsigned char c)
{
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
           (c >= '0' && c <= '9') || c == '_';
}

static bool str_starts_with_ci(const char *hay, const char *prefix, size_t plen)
{
    for (size_t i = 0u; i < plen; i++) {
        if (!hay[i] || ascii_lower((unsigned char)hay[i]) != ascii_lower((unsigned char)prefix[i])) {
            return false;
        }
    }
    return true;
}

static bool str_contains_ci(const char *hay, const char *needle, size_t nlen)
{
    if (nlen == 0u) return true;
    size_t hlen = strlen(hay);
    if (nlen > hlen) return false;
    for (size_t i = 0u; i + nlen <= hlen; i++) {
        if (str_starts_with_ci(hay + i, needle, nlen)) {
            return true;
        }
    }
    return false;
}

void wsap_editor_view_language(const wsap_editor_view *view, struct editor_language *out, char indent_buf[17])
{
    memset(out, 0, sizeof(*out));
    enum wsap_lang lang = view->syntax ? wsap_syntax_lang(view->syntax) : WSAP_LANG_PLAIN;
    uint32_t tab_sz = view->tab_size > 0u ? view->tab_size : 4u;
    if (view->soft_tabs) {
        size_t n = tab_sz <= 16u ? tab_sz : 16u;
        memset(indent_buf, ' ', n);
        indent_buf[n] = '\0';
    } else {
        indent_buf[0] = '\t';
        indent_buf[1] = '\0';
    }
    out->name = wsap_lang_name(lang);
    out->comments.line = wsap_lang_comment_line(lang);
    (void)wsap_lang_comment_block(lang, &out->comments.block_start, &out->comments.block_end);
    /* Omit single quotes in prose and Rust (where ' starts lifetime annotations). */
    switch (lang) {
    case WSAP_LANG_PLAIN:
    case WSAP_LANG_MARKDOWN:
    case WSAP_LANG_JSON:
    case WSAP_LANG_RUST:
        out->quotes = "\"";
        break;
    case WSAP_LANG_JS:
    case WSAP_LANG_TS:
    case WSAP_LANG_SHELL:
    case WSAP_LANG_GO:
        out->quotes = "\"'`";
        break;
    default:
        out->quotes = "\"'";
        break;
    }
    out->indent = indent_buf;
    out->blocks = lang == WSAP_LANG_PYTHON  ? EDITOR_BLOCKS_PYTHON
                  : lang == WSAP_LANG_YAML  ? EDITOR_BLOCKS_COLON
                  : lang == WSAP_LANG_SHELL ? EDITOR_BLOCKS_SHELL
                  : lang == WSAP_LANG_LUA   ? EDITOR_BLOCKS_LUA
                                            : EDITOR_BLOCKS_BRACKETS;
}

static bool is_pairable_bracket(char c)
{
    return c == '(' || c == ')' || c == '[' || c == ']' || c == '{' || c == '}';
}

static bool is_matching_empty_pair(const struct editor_language *lang, char left, char right)
{
    if ((left == '(' && right == ')') ||
        (left == '[' && right == ']') ||
        (left == '{' && right == '}')) {
        return true;
    }
    return left == right && lang && lang->quotes && left != '\0' && strchr(lang->quotes, left) != NULL;
}

static bool find_matching_bracket_pair(const wsap_editor_view *view,
                                       uint64_t caret_off,
                                       uint64_t *out_a,
                                       uint64_t *out_b)
{
    if (!view || !view->doc) return false;
    const struct editor_text *txt = editor_document_text(view->doc);
    uint64_t total_len = editor_text_length(txt);
    if (total_len < 2u) return false;

    uint64_t probe = UINT64_MAX;
    char ch = '\0';
    if (caret_off < total_len) {
        editor_text_copy(txt, caret_off, 1u, &ch);
        if (is_pairable_bracket(ch)) probe = caret_off;
    }
    if (probe == UINT64_MAX && caret_off > 0u && !editor_block_caret(view)) {
        editor_text_copy(txt, caret_off - 1u, 1u, &ch);
        if (is_pairable_bracket(ch)) probe = caret_off - 1u;
    }
    if (probe == UINT64_MAX) return false;

    uint64_t half = WSAP_BRACKET_SCAN_WINDOW / 2u;
    uint64_t win_start = probe > half ? probe - half : 0u;
    uint64_t win_end = total_len - win_start > WSAP_BRACKET_SCAN_WINDOW
        ? win_start + WSAP_BRACKET_SCAN_WINDOW
        : total_len;
    size_t win_len = (size_t)(win_end - win_start);
    char *buf = malloc(win_len + 1u);
    if (!buf) return false;
    editor_text_copy(txt, win_start, win_len, buf);
    buf[win_len] = '\0';

    char indent_buf[17];
    struct editor_language lang;
    wsap_editor_view_language(view, &lang, indent_buf);

    size_t match_rel = 0u;
    bool found = editor_bracket_match(buf, win_len, &lang, (size_t)(probe - win_start), &match_rel);
    free(buf);
    if (!found) return false;

    uint64_t other = win_start + (uint64_t)match_rel;
    if (other == probe) return false;
    if (out_a) *out_a = probe;
    if (out_b) *out_b = other;
    return true;
}

static bool apply_auto_close_char(wsap_editor_view *view, char typed)
{
    if (!view || !view->doc || view->cursors.count == 0u) return false;
    bool is_quote = false;
    char indent_buf[17];
    struct editor_language lang;
    wsap_editor_view_language(view, &lang, indent_buf);
    if (lang.quotes && strchr(lang.quotes, typed) != NULL) {
        is_quote = true;
    }
    bool is_open_b = (typed == '(' || typed == '[' || typed == '{');
    bool is_close_b = (typed == ')' || typed == ']' || typed == '}');
    /* Skip '<' and '>' so comparison operators never auto-insert a matching delimiter. */
    if (!is_quote && !is_open_b && !is_close_b) {
        return false;
    }
    const struct editor_text *txt = editor_document_text(view->doc);
    uint64_t total_len = editor_text_length(txt);
    char pair[2] = { typed, '\0' };

    enum editor_auto_close_action first_act = EDITOR_AUTO_CLOSE_NONE;
    char close_ch = '\0';
    for (size_t i = 0u; i < view->cursors.count; i++) {
        uint64_t pos = view->cursors.items[i].head;
        char ctx[2] = { 0, 0 };
        size_t ctx_len = 0u;
        size_t ctx_off = 0u;
        if (pos > 0u) {
            editor_text_copy(txt, pos - 1u, 1u, &ctx[ctx_len++]);
            ctx_off = 1u;
        }
        if (pos < total_len) {
            editor_text_copy(txt, pos, 1u, &ctx[ctx_len++]);
        }
        struct editor_auto_close_result res = editor_auto_close(ctx, ctx_len, &lang, ctx_off, typed);
        if (res.action == EDITOR_AUTO_CLOSE_PAIR) {
            if (is_quote && pos > 0u && is_ident_ascii((unsigned char)ctx[0])) {
                return false;
            }
            if (is_open_b && ctx_off < ctx_len && is_ident_ascii((unsigned char)ctx[ctx_off])) {
                return false;
            }
        }
        if (i == 0u) {
            first_act = res.action;
            close_ch = res.close;
        } else if (res.action != first_act || res.close != close_ch) {
            return false;
        }
    }

    if (first_act == EDITOR_AUTO_CLOSE_SKIP) {
        for (size_t i = 0u; i < view->cursors.count; i++) {
            uint64_t next = view->cursors.items[i].head + 1u;
            view->cursors.items[i].anchor = next;
            view->cursors.items[i].head = next;
            view->cursors.items[i].has_preferred_col = false;
        }
        wsap_cursors_normalize(&view->cursors, view->doc);
        return true;
    }
    if (first_act == EDITOR_AUTO_CLOSE_PAIR) {
        pair[1] = close_ch;
        editor_document_break_undo(view->doc);
        for (size_t i = view->cursors.count; i > 0u; i--) {
            size_t idx = i - 1u;
            uint64_t pos = view->cursors.items[idx].head;
            if (!editor_document_replace(view->doc, pos, 0u, pair, 2u)) {
                break;
            }
            view->cursors.items[idx].anchor = pos + 1u;
            view->cursors.items[idx].head = pos + 1u;
            view->cursors.items[idx].has_preferred_col = false;
            for (size_t j = idx + 1u; j < view->cursors.count; j++) {
                view->cursors.items[j].anchor += 2u;
                view->cursors.items[j].head += 2u;
            }
        }
        wsap_cursors_normalize(&view->cursors, view->doc);
        return true;
    }
    return false;
}

static bool apply_backspace_pair(wsap_editor_view *view)
{
    if (!view || !view->doc || view->cursors.count == 0u) return false;
    const struct editor_text *txt = editor_document_text(view->doc);
    uint64_t total_len = editor_text_length(txt);
    char indent_buf[17];
    struct editor_language lang;
    wsap_editor_view_language(view, &lang, indent_buf);

    for (size_t i = 0u; i < view->cursors.count; i++) {
        uint64_t s = wsap_cursor_start(view->cursors.items[i]);
        uint64_t e = wsap_cursor_end(view->cursors.items[i]);
        if (s != e || s == 0u || s >= total_len) return false;
        char around[2];
        editor_text_copy(txt, s - 1u, 2u, around);
        if (!is_matching_empty_pair(&lang, around[0], around[1])) {
            return false;
        }
    }

    editor_document_break_undo(view->doc);
    for (size_t i = view->cursors.count; i > 0u; i--) {
        size_t idx = i - 1u;
        uint64_t pos = view->cursors.items[idx].head;
        if (!editor_document_delete(view->doc, pos - 1u, 2u)) {
            break;
        }
        view->cursors.items[idx].anchor = pos - 1u;
        view->cursors.items[idx].head = pos - 1u;
        view->cursors.items[idx].has_preferred_col = false;
        for (size_t j = idx + 1u; j < view->cursors.count; j++) {
            view->cursors.items[j].anchor -= 2u;
            view->cursors.items[j].head -= 2u;
        }
    }
    wsap_cursors_normalize(&view->cursors, view->doc);
    return true;
}

bool wsap_editor_view_newline(wsap_editor_view *view, enum wsap_newline where)
{
    if (!view || !view->doc || view->read_only) return false;
    char indent[17];
    struct editor_language language;
    wsap_editor_view_language(view, &language, indent);
    if (!wsap_edit_newline(&view->cursors, view->doc, &language, where)) return false;
    wsap_editor_view_popup_dismiss(view);
    wsap_editor_view_notify_change(view);
    wsap_editor_view_refresh_caret(view);
    return true;
}

static bool is_offset_in_comment_or_string(wsap_editor_view *view,
                                           uint64_t off,
                                           bool skip_strings)
{
    if (!view || !view->doc || !view->syntax ||
        wsap_syntax_lang(view->syntax) == WSAP_LANG_PLAIN) return false;
    const struct editor_text *txt = editor_document_text(view->doc);
    uint32_t line = 0u;
    uint64_t col = 0u;
    if (!editor_text_locate(txt, off, &line, &col)) return false;
    struct editor_line li;
    struct line_buffer buffer;
    const char *bytes = read_line(txt, line, &li, &buffer);
    if (!bytes) return false;
    struct wsap_tok fallback[256];
    size_t ntoks;
    const struct wsap_tok *toks;
    if (view->paint_cache && !view->decor) {
        toks = get_line_tokens_cached(view, editor_document_revision(view->doc), line,
                                      (uint32_t)li.start, (uint32_t)li.length, bytes,
                                      fallback, &ntoks);
    } else {
        ntoks = wsap_syntax_tokens_for_line(view->syntax, line, (uint32_t)li.start,
                                             (uint32_t)li.length, bytes, fallback, 256);
        toks = fallback;
    }
    free(buffer.heap);
    uint64_t check = col > 0u ? col - 1u : 0u;
    for (size_t i = 0u; i < ntoks; i++) {
        uint64_t s = toks[i].start;
        uint64_t e = s + toks[i].len;
        if (check >= s && check < e) {
            if (toks[i].kind == WSAP_TOK_COMMENT) return true;
            if (skip_strings && toks[i].kind == WSAP_TOK_STRING) return true;
            return false;
        }
    }
    return false;
}

bool wsap_editor_view_type(wsap_editor_view *view, const char *text, size_t len)
{
    if (!view || !view->doc || view->read_only) return false;
    char indent[17];
    struct editor_language language;
    wsap_editor_view_language(view, &language, indent);
    if (!view->block_move.length && !editor_can_end_block(&language, text, len))
        return wsap_edit_insert(&view->cursors, view->doc, text, len);
    const struct wsap_cursor *cursor = wsap_cursors_primary_const(&view->cursors);
    /* Words in a string or a comment are text. */
    if (language.blocks != EDITOR_BLOCKS_BRACKETS && cursor && is_offset_in_comment_or_string(view, cursor->head, true))
        language.blocks = EDITOR_BLOCKS_BRACKETS;
    size_t moved = view->block_move.length;
    bool ok = wsap_edit_type(&view->cursors, view->doc, &language, text, len, &view->block_move);
    /* The popup still points to the old place of the word. */
    if (moved != view->block_move.length) wsap_editor_view_popup_dismiss(view);
    return ok;
}

static void clear_item_preview(struct wsap_item_preview *preview)
{
    wsap_change_preview_clear(&preview->changes);
    free(preview->lines);
    *preview = (struct wsap_item_preview){ .item = SIZE_MAX };
}

static void popup_clear_interactive(wsap_editor_view *view)
{
    clear_item_preview(&view->item_preview);
    free(view->popup_items);
    if (view->popup_release) view->popup_release(view->popup_accept_ud);
    view->popup_release = NULL;
    free(view->popup_filtered);
    view->popup_items = NULL;
    view->popup_filtered = NULL;
    view->popup_item_count = 0u;
    view->popup_filtered_count = 0u;
    view->popup_selected = 0u;
    view->popup_scroll = 0u;
    view->popup_list_rows = 0u;
    view->popup_scroll_remainder_px = 0.0f;
    view->popup_hover_idx = 0u;
    view->popup_hover_valid = false;
    view->popup_filter_anchor = 0u;
    view->popup_filter_anchor_valid = false;
    view->popup_mode = WSAP_POPUP_TEXT;
    view->popup_on_accept = NULL;
    view->popup_accept_ud = NULL;
}

static void popup_ensure_selected_visible(wsap_editor_view *view)
{
    view->popup_scroll_remainder_px = 0.0f;
    size_t vis = view->popup_list_rows ? view->popup_list_rows : WSAP_POPUP_LIST_MAX_VIS;
    if (view->popup_selected < view->popup_scroll) {
        view->popup_scroll = view->popup_selected;
    } else if (view->popup_selected >= view->popup_scroll + vis) {
        view->popup_scroll = view->popup_selected - vis + 1u;
    }
    if (view->popup_filtered_count <= vis) {
        view->popup_scroll = 0u;
    } else if (view->popup_scroll + vis > view->popup_filtered_count) {
        view->popup_scroll = view->popup_filtered_count - vis;
    }
}

static void popup_refilter_items(wsap_editor_view *view, bool keep_all_on_empty)
{
    if (!view || view->popup_mode == WSAP_POPUP_TEXT || view->popup_item_count == 0u ||
        !view->popup_filtered) {
        return;
    }
    if (view->popup_mode != WSAP_POPUP_COMPLETIONS || !view->popup_filter_anchor_valid || !view->doc) {
        for (size_t i = 0u; i < view->popup_item_count; i++) {
            view->popup_filtered[i] = i;
        }
        view->popup_filtered_count = view->popup_item_count;
        if (view->popup_selected >= view->popup_filtered_count) view->popup_selected = 0u;
        popup_ensure_selected_visible(view);
        return;
    }

    const struct wsap_cursor *pc = wsap_cursors_primary_const(&view->cursors);
    if (!pc || pc->head < view->popup_filter_anchor) {
        wsap_editor_view_popup_dismiss(view);
        return;
    }
    view->popup_filter_caret = pc->head;
    uint64_t plen_u = pc->head - view->popup_filter_anchor;
    if (plen_u > 127u) {
        wsap_editor_view_popup_dismiss(view);
        return;
    }
    char prefix[128];
    size_t plen = (size_t)plen_u;
    if (plen > 0u) {
        editor_text_copy(editor_document_text(view->doc), view->popup_filter_anchor, plen, prefix);
        for (size_t i = 0u; i < plen; i++) {
            if (!is_ident_ascii((unsigned char)prefix[i])) {
                wsap_editor_view_popup_dismiss(view);
                return;
            }
        }
    }
    prefix[plen] = '\0';

    size_t out = 0u, tail = view->popup_item_count;
    /* Preserve server order within each group. Store substring matches from
     * the far end so each candidate only needs one prefix comparison. */
    for (size_t i = 0; i < view->popup_item_count; ++i) {
        const char *key = view->popup_items[i].filter_text;
        if (!plen || str_starts_with_ci(key, prefix, plen)) {
            view->popup_filtered[out++] = i;
        } else if (*key && str_contains_ci(key + 1, prefix, plen)) {
            view->popup_filtered[--tail] = i;
        }
    }
    for (size_t i = view->popup_item_count; i > tail; --i) {
        size_t target = out + view->popup_item_count - i;
        if (target >= i - 1) break;
        size_t tmp = view->popup_filtered[target];
        view->popup_filtered[target] = view->popup_filtered[i - 1];
        view->popup_filtered[i - 1] = tmp;
    }
    out += view->popup_item_count - tail;

    if (out == 0u) {
        if (keep_all_on_empty) {
            for (size_t i = 0u; i < view->popup_item_count; i++) {
                view->popup_filtered[out++] = i;
            }
        } else {
            wsap_editor_view_popup_dismiss(view);
            return;
        }
    }
    view->popup_filtered_count = out;
    if (view->popup_selected >= out) view->popup_selected = 0u;
    view->popup_hover_valid = false;
    popup_ensure_selected_visible(view);
}

static size_t compute_interactive_popup_rect(wsap_editor_view *view,
                                             wui_tk_rect2i bounds,
                                             int anchor_x,
                                             int anchor_y,
                                             wui_tk_rect2i *out_pr,
                                             int *out_row_h)
{
    int lh = view->line_h > 0 ? view->line_h : 20;
    int pad = editor_px(view, 4);
    int row_h = lh + pad;
    size_t count = view->popup_filtered_count;
    size_t vis = count < WSAP_POPUP_LIST_MAX_VIS ? count : WSAP_POPUP_LIST_MAX_VIS;
    int capacity = (bounds.height - 4 * pad) / row_h;
    if (capacity <= 0 || bounds.width <= 4 * pad) return 0u;
    if (vis > (size_t)capacity) vis = (size_t)capacity;
    if (view->popup_list_rows != vis) {
        /* Preserve manual scrolling when the user has scrolled away from the selection. */
        bool selected_visible = !view->popup_list_rows ||
            (view->popup_selected >= view->popup_scroll &&
             view->popup_selected < view->popup_scroll + view->popup_list_rows);
        view->popup_list_rows = vis;
        if (selected_visible) popup_ensure_selected_visible(view);
        else if (view->popup_scroll > count - vis) view->popup_scroll = count - vis;
        view->popup_scroll_remainder_px = 0;
    }

    /* An action is a sentence that decides what happens to the code, so the
     * whole width is available. A completion only needs its name. */
    bool actions = view->popup_mode == WSAP_POPUP_CODE_ACTIONS;
    int max_pw = bounds.width - 2 * pad;
    if (!actions) max_pw = wui_tk_min_i32(max_pw, editor_px(view, WSAP_POPUP_LIST_MAX_W));

    float max_row_w = (float)editor_px(view, WSAP_POPUP_LIST_MIN_W);
    size_t end = actions ? count : view->popup_scroll + vis;
    if (end > count) end = count;
    for (size_t i = actions ? 0u : view->popup_scroll; i < end; i++) {
        const struct wsap_popup_item *it = &view->popup_items[view->popup_filtered[i]];
        float lw = measure_segment_px(view, it->label, strlen(it->label), true, false);
        float dw = it->detail[0]
            ? measure_segment_px(view, it->detail, strlen(it->detail), false, false) +
              editor_px(view, WSAP_POPUP_COLUMN_GAP)
            : 0.0f;
        float tw = ceilf(lw) + ceilf(dw) + editor_px(view, WSAP_POPUP_LABEL_X) +
                   editor_px(view, WSAP_POPUP_RIGHT_PAD) + (count > vis ? editor_px(view, 8) : 0);
        if (tw > max_row_w) max_row_w = tw;
    }
    int pw = (int)(max_row_w + 0.5f);
    if (pw > max_pw) pw = max_pw;

    int ph = (int)vis * row_h + 2 * pad;
    int gap = pad;
    int below_y = anchor_y + lh + gap;
    int above_y = anchor_y - ph - gap;
    int py = (below_y + ph <= bounds.height - pad || above_y < pad) ? below_y : above_y;
    if (py + ph > bounds.height - pad) py = bounds.height - ph - pad;
    if (py < pad) py = pad;
    int px = wui_tk_max_i32(anchor_x - editor_px(view, 20), view->gutter_w + pad);
    px = wui_tk_min_i32(px, bounds.width - pw - pad);
    if (view->item_preview.load) {
        /* Leave room for the preview on the right. The room is the same for
         * each item, so the list stays in place when the selection moves. */
        int beside = bounds.width - pw - editor_px(view, WSAP_ITEM_PREVIEW_SIDE_W) - 2 * pad;
        if (beside >= view->gutter_w + pad) px = wui_tk_min_i32(px, beside);
    }

    *out_pr = (wui_tk_rect2i){ px, py, pw, ph };
    *out_row_h = row_h;
    return vis;
}

static bool interactive_popup_row_at(const wsap_editor_view *view,
                                     wui_tk_vec2i lpos,
                                     size_t *out_idx)
{
    if (!wsap_editor_view_popup_is_interactive(view) || !view->popup_rect_valid) {
        return false;
    }
    if (!wui_tk_rect2i_contains(view->popup_rect, lpos)) {
        return false;
    }
    int lh = view->line_h > 0 ? view->line_h : 20;
    int row_h = lh + editor_px(view, 4);
    int ry = lpos.y - (view->popup_rect.y + editor_px(view, 4));
    if (ry < 0) return false;
    size_t row = (size_t)(ry / row_h);
    if (row >= view->popup_list_rows) return false;
    size_t idx = view->popup_scroll + row;
    if (idx >= view->popup_filtered_count) return false;
    if (out_idx) *out_idx = idx;
    return true;
}

/* Indices follow CompletionItemKind in the Language Server Protocol. */
static const struct {
    wsap_icon_id icon;
    enum wsap_tok_kind token;
} completion_icons[] = {
    {WSAP_ICON_FILE_TEXT,          WSAP_TOK_DEFAULT},
    {WSAP_ICON_FILE_TEXT,          WSAP_TOK_DEFAULT},
    {WSAP_ICON_SYMBOL_METHOD,      WSAP_TOK_FUNCTION},
    {WSAP_ICON_SYMBOL_METHOD,      WSAP_TOK_FUNCTION},
    {WSAP_ICON_SYMBOL_METHOD,      WSAP_TOK_FUNCTION},
    {WSAP_ICON_SYMBOL_FIELD,       WSAP_TOK_FIELD},
    {WSAP_ICON_SYMBOL_VARIABLE,    WSAP_TOK_VARIABLE},
    {WSAP_ICON_SYMBOL_CLASS,       WSAP_TOK_TYPE},
    {WSAP_ICON_SYMBOL_INTERFACE,   WSAP_TOK_TYPE},
    {WSAP_ICON_SYMBOL_NAMESPACE,   WSAP_TOK_PREPROC},
    {WSAP_ICON_SYMBOL_PROPERTY,    WSAP_TOK_PROPERTY},
    {WSAP_ICON_FILE_HASH,          WSAP_TOK_NUMBER},
    {WSAP_ICON_SYMBOL_STRING,      WSAP_TOK_STRING},
    {WSAP_ICON_SYMBOL_ENUM,        WSAP_TOK_TYPE},
    {WSAP_ICON_SYMBOL_KEYWORD,     WSAP_TOK_KEYWORD},
    {WSAP_ICON_FILE_BRACES,        WSAP_TOK_DEFAULT},
    {WSAP_ICON_PALETTE,            WSAP_TOK_DEFAULT},
    {WSAP_ICON_FILE,               WSAP_TOK_DEFAULT},
    {WSAP_ICON_OPEN_FILE,          WSAP_TOK_LINK},
    {WSAP_ICON_FOLDER,             WSAP_TOK_DEFAULT},
    {WSAP_ICON_SYMBOL_ENUM_MEMBER, WSAP_TOK_CONSTANT},
    {WSAP_ICON_SYMBOL_CONSTANT,    WSAP_TOK_CONSTANT},
    {WSAP_ICON_SYMBOL_STRUCTURE,   WSAP_TOK_TYPE},
    {WSAP_ICON_SYMBOL_EVENT,       WSAP_TOK_FUNCTION},
    {WSAP_ICON_SYMBOL_OPERATOR,    WSAP_TOK_OPERATOR},
    {WSAP_ICON_SYMBOL_PARAMETER,   WSAP_TOK_TYPE},
};

static void paint_item_icon(wui_tk_paint_context *paint, const wsap_editor_view *view,
                            const wsap_theme *th, int32_t kind, int x, int y, int height)
{
    bool action = view->popup_mode == WSAP_POPUP_CODE_ACTIONS;
    size_t idx = (size_t)kind;
    if (idx >= sizeof(completion_icons) / sizeof(completion_icons[0])) idx = 0;
    wsap_icon_id icon = action ? WSAP_ICON_LIGHTBULB : completion_icons[idx].icon;
    wui_tk_color color = action ? th->warning : th->tok[completion_icons[idx].token];
    int size = wui_tk_min_i32(height, editor_px(view, action ? 12.0f : 16.0f));
    int cx = x + editor_px(view, 18), cy = y + height / 2;
    wui_tk_rect2i box = {cx - size / 2, cy - size / 2, size, size};
    if (wsap_icon_paint(view->icon_cache, paint, icon, box, color)) return;
    int radius = editor_px(view, 3);
    wui_tk_paint_rounded_rect(paint, (wui_tk_rect2i){cx - radius, cy - radius, radius * 2, radius * 2},
                              radius, color);
}

/* Returns the end of the characters that fit in max_w from pos, at least one. */
static size_t fit_text(const wsap_editor_view *view, const char *text, size_t pos, size_t end,
                       float max_w, bool bold)
{
    size_t fit = utf8_next_char(text, end, pos);
    while (fit < end) {
        size_t next = utf8_next_char(text, end, fit);
        if (measure_segment_px(view, text + pos, next - pos, bold, false) > max_w) break;
        fit = next;
    }
    return fit;
}

static const char *preview_text(const wsap_editor_view *view, uint32_t row, size_t *length)
{
    const struct wsap_item_preview *preview = &view->item_preview;
    const char *text = row == UINT32_MAX ? view->popup_items[preview->item].label
                                         : preview->changes.rows[row].text;
    *length = strlen(text);
    return text;
}

static bool preview_text_bold(const struct wsap_item_preview *preview, uint32_t row)
{
    return row == UINT32_MAX || preview->changes.rows[row].kind == WSAP_ROW_HEADER;
}

/* Width of the column for the plus and minus signs. */
static int preview_sign_width(const wsap_editor_view *view)
{
    return (view->cell_w > 0 ? view->cell_w : 8) * 2;
}

static bool wrap_preview_row(wsap_editor_view *view, uint32_t row, float max_w)
{
    struct wsap_item_preview *preview = &view->item_preview;
    size_t length = 0u;
    const char *text = preview_text(view, row, &length);
    bool bold = preview_text_bold(preview, row);
    size_t pos = 0u;
    do {
        size_t end = length;
        if (measure_segment_px(view, text + pos, length - pos, bold, false) > max_w) {
            end = fit_text(view, text, pos, length, max_w, bold);
            for (size_t at = end; at > pos + (end - pos) / 2u; at--) {
                if (text[at - 1u] != ' ') continue;
                end = at;
                break;
            }
        }
        if (!wsap_array_grow((void **)&preview->lines, &preview->line_cap, preview->line_count + 1u,
                             sizeof(*preview->lines))) return false;
        preview->lines[preview->line_count++] =
            (struct wsap_preview_line){ row, (uint32_t)pos, (uint32_t)end };
        pos = end;
    } while (pos < length);
    return true;
}

/* Loads the changes of the selected item, and places them to the right of the
 * list. If the text does not fit there, they go where the most text is visible
 * with the least wrapping. The line with the caret stays visible. label_w is the
 * room for a title in the list. */
static void layout_item_preview(wsap_editor_view *view, wui_tk_rect2i bounds, wui_tk_rect2i list,
                                int anchor_y, int label_w)
{
    struct wsap_item_preview *preview = &view->item_preview;
    if (!preview->load) return;
    int lh = view->line_h > 0 ? view->line_h : 20;
    size_t item = view->popup_filtered[view->popup_selected];
    wui_tk_vec2i space = { bounds.width, bounds.height };
    if (preview->item != item) {
        wsap_change_preview_clear(&preview->changes);
        preview->item = item;
        preview->scroll_px = 0;
        preview->scroll_remainder_px = 0.0f;
        preview->load(preview->ud, &view->popup_items[item], &preview->changes);
    } else if (preview->line_h == lh && preview->anchor_y == anchor_y && preview->space.x == space.x &&
               preview->space.y == space.y && wui_tk_rect2i_eq(preview->list, list) &&
               preview->rect.width) {
        return;
    }
    preview->list = list;
    preview->space = space;
    preview->anchor_y = anchor_y;
    preview->line_h = lh;
    preview->rect = (wui_tk_rect2i){ 0 };
    preview->line_count = 0u;
    if (!preview->changes.count) return;

    const char *title = view->popup_items[item].label;
    bool clipped = measure_segment_px(view, title, strlen(title), true, false) > (float)label_w;
    uint32_t first = clipped ? UINT32_MAX : 0u;
    int gap = editor_px(view, 4), pad_x = editor_px(view, 8), pad_y = editor_px(view, 6);
    int sign_w = preview_sign_width(view);
    float widest = 0.0f;
    for (uint32_t row = first; row != preview->changes.count; row++) {
        size_t length = 0u;
        const char *text = preview_text(view, row, &length);
        float width = measure_segment_px(view, text, length, preview_text_bold(preview, row), false);
        if (row != UINT32_MAX && preview->changes.rows[row].kind <= WSAP_ROW_REMOVED) width += (float)sign_w;
        if (width > widest) widest = width;
    }
    int least = editor_px(view, WSAP_ITEM_PREVIEW_MIN_W);
    int natural = wui_tk_max_i32((int)ceilf(widest) + 2 * pad_x, least);

    bool below = list.y > anchor_y;
    int right_edge = bounds.width - gap, bottom_edge = bounds.height - gap;
    int side_y = below ? list.y : gap;
    int side_h = (below ? bottom_edge : list.y + list.height) - side_y;
    int under_y = below ? list.y + list.height + gap : anchor_y + lh + gap;
    int over_h = (below ? anchor_y : list.y) - 2 * gap;
    enum { RIGHT, UNDER, OVER, LEFT };
    const wui_tk_rect2i areas[] = {
        [RIGHT] = { list.x + list.width + gap, side_y, right_edge - list.x - list.width - gap, side_h },
        [UNDER] = { gap, under_y, right_edge - gap, bottom_edge - under_y },
        [OVER] = { gap, gap, right_edge - gap, over_h },
        [LEFT] = { gap, side_y, list.x - 2 * gap, side_h },
    };
    const wui_tk_rect2i *best = NULL;
    float best_score = 0.0f;
    for (size_t i = 0u; i < sizeof(areas) / sizeof(areas[0]); i++) {
        int width = wui_tk_min_i32(natural, areas[i].width);
        float text_w = (float)(width - 2 * pad_x);
        int rows = (areas[i].height - 2 * pad_y) / lh;
        if (width < least || rows < 1) continue;
        size_t lines = 0u;
        float line_w = fmaxf(1.0f, text_w - (float)sign_w);
        for (uint32_t row = first; row != preview->changes.count; row++) {
            size_t length = 0u;
            const char *text = preview_text(view, row, &length);
            float width_px = measure_segment_px(view, text, length, preview_text_bold(preview, row), false);
            float ratio = width_px > 0.0f ? width_px / line_w : 0.0f;
            lines += 1u + (isfinite(ratio) && ratio < (float)SIZE_MAX ? (size_t)ratio : 0u);
        }
        if (i == RIGHT && width >= wui_tk_min_i32(natural, editor_px(view, WSAP_ITEM_PREVIEW_SIDE_W)) &&
            (rows >= WSAP_ITEM_PREVIEW_SIDE_ROWS || (size_t)rows >= lines)) {
            best = &areas[i];
            break;
        }
        float score = (float)width / (float)natural;
        if ((size_t)rows < lines) score *= (float)rows / (float)lines;
        if (score > best_score * 1.05f) {
            best = &areas[i];
            best_score = score;
        }
    }
    if (!best) return;

    int width = wui_tk_min_i32(natural, best->width);
    for (uint32_t row = first; row != preview->changes.count; row++) {
        bool code = row != UINT32_MAX && preview->changes.rows[row].kind <= WSAP_ROW_REMOVED;
        if (!wrap_preview_row(view, row, (float)(width - 2 * pad_x - (code ? sign_w : 0)))) break;
    }
    int content = (int)preview->line_count * lh;
    int rows = wui_tk_min_i32((best->height - 2 * pad_y) / lh, WSAP_ITEM_PREVIEW_MAX_ROWS);
    int height = wui_tk_min_i32((int)preview->line_count, rows) * lh + 2 * pad_y;
    /* Stay next to the list on every side. */
    int x = best == &areas[RIGHT] ? best->x
          : best == &areas[LEFT] ? best->x + best->width - width
          : wui_tk_max_i32(gap, wui_tk_min_i32(list.x, right_edge - width));
    bool upward = best == &areas[OVER] || (!below && best != &areas[UNDER]);
    int y = upward ? best->y + best->height - height : best->y;
    preview->rect = (wui_tk_rect2i){ x, y, width, height };
    preview->scroll_max = wui_tk_max_i32(0, content - (height - 2 * pad_y));
    preview->scroll_px = (int)wui_tk_scroll_clamp(preview->scroll_px, preview->scroll_max,
                                                  &preview->scroll_remainder_px);
}

static void paint_preview_code(wui_tk_paint_context *paint, const wsap_editor_view *view,
                               const wsap_theme *th, const struct wsap_preview_row *row,
                               const struct wsap_preview_line *line, int x, int y, int lh)
{
    const char *text = row->text;
    wui_tk_color mark = row->kind == WSAP_ROW_REMOVED ? th->git_deleted : th->git_added;
    for (size_t i = 0u; i < row->span_count; i++) {
        uint32_t start = row->spans[i].start > line->start ? row->spans[i].start : line->start;
        uint32_t end = row->spans[i].end < line->end ? row->spans[i].end : line->end;
        if (start >= end) continue;
        float left = measure_segment_px(view, text + line->start, start - line->start, false, false);
        float width = measure_segment_px(view, text + start, end - start, false, false);
        wui_tk_paint_rounded_rect(paint, (wui_tk_rect2i){ x + (int)left, y, (int)ceilf(width), lh },
                                  2, wui_tk_color_scale_alpha(mark, 0.30f));
    }
    size_t token = 0u;
    float left = (float)x;
    for (uint32_t pos = line->start; pos < line->end;) {
        while (token < row->token_count && row->tokens[token].start + row->tokens[token].len <= pos) token++;
        uint32_t end = line->end;
        size_t kind = WSAP_TOK_DEFAULT;
        if (token < row->token_count) {
            const struct wsap_tok *tok = &row->tokens[token];
            uint32_t edge = tok->start > pos ? tok->start : tok->start + tok->len;
            if (tok->start <= pos && tok->kind < 20u) kind = tok->kind;
            if (edge < end) end = edge;
        }
        bool italic = kind == WSAP_TOK_COMMENT || kind == WSAP_TOK_EMPHASIS;
        draw_line_text(paint, view, (int)roundf(left), y, lh, text + pos, end - pos,
                       th->tok[kind], italic, false);
        left += measure_segment_px(view, text + pos, end - pos, false, italic);
        pos = end;
    }
}

/* The shadow has to separate a list from the code behind it on a dark theme,
 * where a small black shadow is not visible. */
static void paint_list_shadow(wui_tk_paint_context *paint, const wsap_editor_view *view,
                              wui_tk_rect2i rect)
{
    rect.y += editor_px(view, 4);
    wui_tk_paint_shadow(paint, rect, 6, editor_px(view, 20), wui_tk_rgba(0, 0, 0, 170));
}

static void paint_item_preview(wui_tk_paint_context *paint, const wsap_editor_view *view,
                               const wsap_theme *th)
{
    const struct wsap_item_preview *preview = &view->item_preview;
    wui_tk_rect2i rect = preview->rect;
    if (rect.width <= 0) return;
    wui_tk_paint_rounded_rect(paint, rect, 6, th->elevated);
    wui_tk_scene_add_rounded_rect_stroke_px(paint->scene, rect, 6, 1, th->border);
    int lh = preview->line_h, pad_y = editor_px(view, 6);
    int x = rect.x + editor_px(view, 8), sign_w = preview_sign_width(view);
    wui_tk_rect2i body = { rect.x + 1, rect.y + pad_y, rect.width - 2, rect.height - 2 * pad_y };
    wui_tk_paint_push_clip(paint, body);
    for (size_t i = (size_t)(preview->scroll_px / lh); i < preview->line_count; i++) {
        const struct wsap_preview_line *line = &preview->lines[i];
        int y = body.y + (int)i * lh - preview->scroll_px;
        if (y >= body.y + body.height) break;
        size_t length = 0u;
        const char *text = preview_text(view, line->row, &length);
        const struct wsap_preview_row *row =
            line->row == UINT32_MAX ? NULL : &preview->changes.rows[line->row];
        if (!row || row->kind > WSAP_ROW_REMOVED) {
            bool bold = preview_text_bold(preview, line->row);
            draw_line_text(paint, view, x, y, lh, text + line->start, line->end - line->start,
                           bold ? th->fg : th->fg_muted, false, bold);
            continue;
        }
        if (row->kind != WSAP_ROW_CONTEXT) {
            wui_tk_color color = row->kind == WSAP_ROW_ADDED ? th->git_added : th->git_deleted;
            wui_tk_paint_rect(paint, (wui_tk_rect2i){ body.x, y, body.width, lh },
                              wui_tk_color_scale_alpha(color, 0.13f));
            if (!line->start)
                draw_line_text(paint, view, x, y, lh, row->kind == WSAP_ROW_ADDED ? "+" : "-", 1u,
                               color, false, false);
        }
        paint_preview_code(paint, view, th, row, line, x + sign_w, y, lh);
    }
    wui_tk_paint_pop_clip(paint);
    wsap_scrollbar_paint(NULL, paint, th, body, false, body.height,
                         (double)preview->line_count * lh, preview->scroll_px);
}

static void paint_interactive_popup(wui_tk_paint_context *paint,
                                    wsap_editor_view *view,
                                    const wsap_theme *th,
                                    wui_tk_rect2i bounds,
                                    int anchor_x,
                                    int anchor_y)
{
    wui_tk_rect2i pr = { 0 };
    int row_h = 0;
    size_t vis = compute_interactive_popup_rect(view, bounds, anchor_x, anchor_y, &pr, &row_h);
    if (!wui_tk_rect2i_eq(view->popup_rect, pr)) view->popup_hover_valid = false;
    if (!vis) {
        view->item_preview.rect = (wui_tk_rect2i){ 0 };
        return;
    }
    view->popup_rect = pr;
    view->popup_anchor_rect = (wui_tk_rect2i){ anchor_x, anchor_y, view->cell_w, view->line_h };
    view->popup_rect_valid = true;

    int bar_pad = (view->popup_filtered_count > vis) ? editor_px(view, 8) : 0;
    int lx = pr.x + editor_px(view, WSAP_POPUP_LABEL_X);
    int right = pr.x + pr.width - editor_px(view, WSAP_POPUP_RIGHT_PAD) - bar_pad;
    layout_item_preview(view, bounds, pr, anchor_y, right - lx);

    /* Paint both shadows first. A shadow would otherwise darken the other box. */
    paint_list_shadow(paint, view, pr);
    if (view->item_preview.rect.width > 0) paint_list_shadow(paint, view, view->item_preview.rect);
    wui_tk_paint_rounded_rect(paint, pr, 6, th->elevated);
    wui_tk_scene_add_rounded_rect_stroke_px(paint->scene, pr, 6, 1, th->border);

    wui_tk_paint_push_clip(paint, (wui_tk_rect2i){ pr.x + 1, pr.y + 1, pr.width - 2, pr.height - 2 });
    int lh = view->line_h > 0 ? view->line_h : 20;

    for (size_t ri = 0u; ri < vis; ri++) {
        size_t idx = view->popup_scroll + ri;
        if (idx >= view->popup_filtered_count) break;
        const struct wsap_popup_item *it = &view->popup_items[view->popup_filtered[idx]];
        int ry = pr.y + editor_px(view, 4) + (int)ri * row_h;
        bool is_sel = (idx == view->popup_selected);
        bool is_hov = (view->popup_hover_valid && idx == view->popup_hover_idx);
        if (is_sel) {
            wui_tk_paint_rect(paint, (wui_tk_rect2i){ pr.x + 1, ry, pr.width - 2, row_h }, th->active);
            wui_tk_paint_rect(paint, (wui_tk_rect2i){ pr.x + 1, ry, 2, row_h }, th->accent);
        } else if (is_hov) {
            wui_tk_paint_rect(paint, (wui_tk_rect2i){ pr.x + 1, ry, pr.width - 2, row_h }, th->hover);
        }

        paint_item_icon(paint, view, th, it->kind, pr.x, ry, row_h);
        int text_y = ry + (row_h - lh) / 2;
        int available = right - lx, label_w = available;
        size_t length = strlen(it->label);
        float width = measure_segment_px(view, it->label, length, is_sel, false);
        if (it->detail[0] && available > editor_px(view, 120)) {
            int gap = editor_px(view, WSAP_POPUP_COLUMN_GAP);
            size_t dlen = strlen(it->detail);
            int dw = (int)ceilf(measure_segment_px(view, it->detail, dlen, false, false));
            int limit = available - gap - wui_tk_min_i32((int)ceilf(width), (available - gap) / 2);
            if (dw > limit) dw = limit;
            int dx = right - dw;
            wui_tk_paint_push_clip(paint, (wui_tk_rect2i){ dx, ry, dw, row_h });
            draw_line_text(paint, view, dx, text_y, lh, it->detail, dlen, th->fg_muted, false, false);
            wui_tk_paint_pop_clip(paint);
            label_w -= dw + gap;
        }
        if (label_w > 8) {
            wui_tk_paint_push_clip(paint, (wui_tk_rect2i){ lx, ry, label_w, row_h });
            if (width > (float)label_w) {
                float dots = measure_segment_px(view, "\u2026", 3u, is_sel, false);
                length = fit_text(view, it->label, 0u, length, (float)label_w - dots, is_sel);
                width = measure_segment_px(view, it->label, length, is_sel, false);
                draw_line_text(paint, view, lx + (int)ceilf(width), text_y, lh, "\u2026", 3u,
                               th->fg, false, is_sel);
            }
            draw_line_text(paint, view, lx, text_y, lh, it->label, length, th->fg, false, is_sel);
            wui_tk_paint_pop_clip(paint);
        }
    }

    /* Keep the bar off the border and the round corners. */
    int pad = editor_px(view, 4);
    wsap_scrollbar_paint(NULL, paint, th,
                         (wui_tk_rect2i){ pr.x + 1, pr.y + pad, pr.width - 2, pr.height - 2 * pad }, false, (double)vis,
                         (double)view->popup_filtered_count, (double)view->popup_scroll);
    wui_tk_paint_pop_clip(paint);

    paint_item_preview(paint, view, th);
}

static void maybe_trigger_completion(wsap_editor_view *view, char ch, uint64_t inserted_end_off)
{
    if (!view || !view->on_completion_trigger || !view->doc) return;
    const struct editor_text *txt = editor_document_text(view->doc);
    bool is_dot = (ch == '.');
    bool is_scope = false;
    bool is_arrow = false;
    bool is_ident = is_ident_ascii((unsigned char)ch);

    if (ch == ':' && inserted_end_off >= 2u) {
        char prev2[2];
        editor_text_copy(txt, inserted_end_off - 2u, 2u, prev2);
        is_scope = (prev2[0] == ':' && prev2[1] == ':');
    } else if (ch == '>' && inserted_end_off >= 2u) {
        char prev2[2];
        editor_text_copy(txt, inserted_end_off - 2u, 2u, prev2);
        is_arrow = (prev2[0] == '-' && prev2[1] == '>');
    }
    if (!is_dot && !is_scope && !is_arrow && !is_ident) {
        if (view->popup_mode == WSAP_POPUP_COMPLETIONS && view->popup_visible) {
            wsap_editor_view_popup_dismiss(view);
        }
        return;
    }

    if (is_offset_in_comment_or_string(view, inserted_end_off, is_ident)) {
        return;
    }
    if (is_dot || is_scope || is_arrow) {
        wsap_editor_view_popup_dismiss(view);
    }
    view->on_completion_trigger(view->completion_trigger_ud, ch, false);
}

static void update_drag_selection(wsap_editor_view *view, uint64_t off)
{
    struct wsap_cursor *pc = wsap_cursors_primary(&view->cursors);
    if (!pc) return;
    uint64_t old_head = pc->head;
    if (view->drag_mode == 1u) {
        uint64_t ws = off, we = off;
        (void)word_bounds_at(view, off, &ws, &we);
        if (ws < view->drag_anchor_start) {
            pc->anchor = view->drag_anchor_end;
            pc->head = ws;
        } else if (we > view->drag_anchor_end) {
            pc->anchor = view->drag_anchor_start;
            pc->head = we;
        } else {
            pc->anchor = view->drag_anchor_start;
            pc->head = view->drag_anchor_end;
        }
    } else if (view->drag_mode == 2u) {
        uint32_t dline = 0u;
        struct editor_line li;
        if (editor_text_locate(editor_document_text(view->doc), off, &dline, NULL) &&
            editor_text_line(editor_document_text(view->doc), dline, &li)) {
            if (li.start < view->drag_anchor_start) {
                pc->anchor = view->drag_anchor_end;
                pc->head = li.start;
            } else if (li.end > view->drag_anchor_end) {
                pc->anchor = view->drag_anchor_start;
                pc->head = li.end;
            } else {
                pc->anchor = view->drag_anchor_start;
                pc->head = view->drag_anchor_end;
            }
        } else {
            pc->head = off;
        }
    } else {
        pc->head = off;
    }
    if (pc->head != old_head) {
        /* Refresh the status column even for a drag within one line. */
        view->last_caret_line_valid = false;
        wsap_caret_reset(&view->caret);
    }
    pc->has_preferred_col = false;
    wsap_cursors_normalize(&view->cursors, view->doc);
    wsap_editor_vim_follow(view, false);
}

static size_t slice_tokens_for_span(const struct wsap_tok *src, size_t nsrc,
                                    uint64_t span_s, uint64_t span_e,
                                    struct wsap_tok *dst, size_t max_dst)
{
    size_t out = 0u;
    for (size_t i = 0u; i < nsrc && out < max_dst; i++) {
        uint64_t ts = src[i].start;
        uint64_t te = ts + src[i].len;
        if (te <= span_s || ts >= span_e) {
            continue;
        }
        uint64_t cs = ts > span_s ? ts - span_s : 0u;
        uint64_t ce = te < span_e ? te - span_s : span_e - span_s;
        if (ce > cs) {
            dst[out].start = (uint32_t)cs;
            dst[out].len = (uint32_t)(ce - cs);
            dst[out].kind = src[i].kind;
            out++;
        }
    }
    return out;
}

static bool line_has_diagnostic(const wsap_editor_view *view,
                                uint64_t li_start, uint64_t li_end)
{
    if (!view->diagnostics) {
        return false;
    }
    size_t nd = editor_diagnostics_count(view->diagnostics);
    for (size_t i = 0u; i < nd; i++) {
        struct editor_diagnostic d;
        if (!editor_diagnostics_get(view->diagnostics, i, &d)) {
            continue;
        }
        uint64_t ds = d.range.start;
        uint64_t de = ds + (d.range.length > 0u ? d.range.length : 1u);
        if (de > li_start && ds < li_end) {
            return true;
        }
    }
    return false;
}

static void draw_lightbulb_icon(wui_tk_paint_context *paint, const wsap_editor_view *view,
                                const wsap_theme *th)
{
    wui_tk_rect2i rect = view->lightbulb_rect;
    int cx = rect.x + rect.width / 2;
    int cy = rect.y + rect.height / 2 - editor_px(view, 1);
    bool hover = view->lightbulb_hover;
    if (hover) {
        wui_tk_paint_rounded_rect(paint, rect, editor_px(view, 3),
                                  wui_tk_color_scale_alpha(th->warning, 0.18f));
    }
    wui_tk_color col = hover ? th->warning : wui_tk_color_scale_alpha(th->warning, 0.88f);
    if (wsap_icon_paint(view->icon_cache, paint, WSAP_ICON_LIGHTBULB, rect, col)) return;
    int unit = editor_px(view, 1);
    wui_tk_scene_add_circle_px(paint->scene, (wui_tk_vec2i){ cx, cy - unit },
                               editor_px(view, 4), col, col.a);
    wui_tk_paint_rect(paint, (wui_tk_rect2i){ cx - editor_px(view, 2), cy + editor_px(view, 3),
                                             editor_px(view, 5), unit }, col);
    wui_tk_paint_rect(paint, (wui_tk_rect2i){ cx - unit, cy + editor_px(view, 5),
                                             editor_px(view, 3), unit },
                      wui_tk_color_scale_alpha(th->fg_muted, hover ? 0.9f : 0.7f));
}

static bool find_caret_highlight_word(const wsap_editor_view *view,
                                      const struct wsap_cursor *pc,
                                      char out_word[128],
                                      size_t *out_len,
                                      uint64_t *out_self_s,
                                      uint64_t *out_self_e)
{
    if (!view || !view->doc || !pc || pc->anchor != pc->head) {
        return false;
    }
    /* A word of 128 bytes or more cannot be highlighted. Inspect just
     * enough of each side to distinguish a complete word from a prefix. */
    const struct editor_text *text = editor_document_text(view->doc);
    uint64_t begin = pc->head > 128 ? pc->head - 128 : 0;
    char local[256];
    size_t n = (size_t)editor_text_copy(text, begin, sizeof(local), local);
    size_t at = (size_t)(pc->head - begin);
    if (at >= n || !is_ident_byte((unsigned char)local[at])) {
        if (editor_block_caret(view) || !at || at > n ||
            !is_ident_byte((unsigned char)local[at - 1]))
            return false;
        --at;
    }
    size_t first = at, after = at + 1;
    while (first && is_ident_byte((unsigned char)local[first - 1])) --first;
    while (after < n && is_ident_byte((unsigned char)local[after])) ++after;
    size_t len = after - first;
    if (len >= 128) return false;
    uint64_t ws = begin + first, we = begin + after;
    memcpy(out_word, local + first, len);
    out_word[len] = '\0';
    if (out_len) *out_len = (size_t)len;
    if (out_self_s) *out_self_s = ws;
    if (out_self_e) *out_self_e = we;
    return true;
}

static bool token_skips_doc_highlight(const struct wsap_tok *toks, size_t ntoks, size_t byte_col)
{
    for (size_t i = 0u; i < ntoks; i++) {
        if (byte_col >= toks[i].start && byte_col < (size_t)(toks[i].start + toks[i].len)) {
            return toks[i].kind == WSAP_TOK_COMMENT || toks[i].kind == WSAP_TOK_STRING;
        }
    }
    return false;
}

static void batch_inlay_hint_pill(struct wsap_editor_paint_cache *pc,
                                  const wsap_editor_view *view,
                                  const wsap_theme *th,
                                  float cur_x,
                                  int py,
                                  int lh,
                                  int clip_left,
                                  int clip_right,
                                  const struct span_inlay_hint *sh)
{
    int px = (int)(cur_x + sh->gap_before + 0.5f);
    int pw = (int)(sh->pill_w + 0.5f);
    if (pw <= 0 || px >= clip_right || px + pw <= clip_left) {
        return;
    }
    pc_push_rrect(&pc->layer5b_rrects, &pc->layer5b_rrect_count, &pc->layer5b_rrect_cap,
                  (wui_tk_rect2i){ px, py + 2, pw, lh - 4 }, 3,
                  wui_tk_color_scale_alpha(th->fg_muted, 0.13f));
    int pad = editor_px(view, WSAP_INLAY_PAD_X);
    pc_push_text_run(pc, px + pad, py,
                     wui_tk_max_i32(1, (int)ceilf(sh->pill_w - 2 * pad)),
                     sh->label, sh->label_len,
                     wui_tk_color_scale_alpha(th->fg_muted, 0.90f),
                     true, false);
}

/* For long fixed-pitch ASCII runs, shape only the visible columns. Keep
 * context on both sides for ink overhang and ligatures. Geometry still
 * uses the full advance, including the skipped columns. */
static void visible_columns(float x, float advance, int left, int right,
                            size_t length, size_t *first, size_t *after)
{
    double a = (left - (double)x) / advance - 4;
    double b = (right - (double)x) / advance + 5;
    *first = a <= 0 ? 0 : a >= length ? length : (size_t)a;
    *after = b <= 0 ? 0 : b >= length ? length : (size_t)b;
}

#define CARET_WORD_ALPHA 0.19f

static bool has_doc_highlight(const wsap_editor_view *view, uint64_t start, uint64_t end)
{
    for (size_t i = 0u; i < view->doc_highlight_count; i++)
        if (view->doc_highlights[i].start == start && view->doc_highlights[i].end == end) return true;
    return false;
}

/* A server reports the name itself as an error if it cannot resolve the name. */
static bool is_unresolved_word(const struct wsap_editor_paint_cache *pc, uint64_t start, uint64_t end)
{
    size_t lo = 0u, hi = pc->sorted_diag_valid ? pc->sorted_diag_count : 0u;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2u;
        if (pc->sorted_diags[mid].start < start) lo = mid + 1u;
        else hi = mid;
    }
    for (; lo < pc->sorted_diag_count && pc->sorted_diags[lo].start == start; lo++)
        if (pc->sorted_diags[lo].end == end && pc->sorted_diags[lo].severity == EDITOR_SEVERITY_ERROR)
            return true;
    return false;
}

/* Paints the word at the caret and the words equal to it. Without all, an equal word
 * can be another symbol, so paints only those that the server cannot resolve. With lsp,
 * leaves out the words that batch_lsp_doc_highlights_for_span paints. */
static void batch_doc_highlights_for_span(struct wsap_editor_paint_cache *pc,
                                          const wsap_editor_view *view,
                                          const wsap_theme *th,
                                          const char *rbytes, uint64_t rlen, bool printable,
                                          const struct wsap_tok *rtoks, size_t nrtoks,
                                          uint64_t r_start,
                                          const char *word, size_t wlen,
                                          uint64_t self_s, uint64_t self_e, bool all, bool lsp,
                                          int text_x0, int py, int lh, uint32_t tab_sz,
                                          const struct span_inlay_hint *sh, size_t nsh)
{
    if (!word || wlen == 0u || rlen < (uint64_t)wlen) {
        return;
    }
    size_t i = 0u;
    size_t limit = (size_t)rlen - wlen;
    bool fixed = false;
    if (rlen > 1024 && !nsh && view->mono_all_styles_uniform) {
        size_t first, after;
        visible_columns((float)(text_x0 - view->scroll_x_px), view->mono_ascii_adv_px[0],
                        0, view->widget.bounds.width, (size_t)rlen, &first, &after);
        size_t prefix = after <= limit ? after + wlen : (size_t)rlen;
        fixed = printable || is_printable_ascii_run(rbytes, prefix);
        if (fixed) {
            i = first > wlen ? first - wlen : 0;
            if (limit > after) limit = after;
        }
    }
    while (i <= limit) {
        const char *hit = memchr(rbytes + i, word[0], limit - i + 1u);
        if (!hit) {
            break;
        }
        i = (size_t)(hit - rbytes);
        if (wlen > 1u && memcmp(rbytes + i + 1u, word + 1u, wlen - 1u) != 0) {
            i++;
            continue;
        }
        bool left_ok = (i == 0u) || !is_ident_byte((unsigned char)rbytes[i - 1u]);
        bool right_ok = (i + wlen >= (size_t)rlen) || !is_ident_byte((unsigned char)rbytes[i + wlen]);
        if (left_ok && right_ok && !token_skips_doc_highlight(rtoks, nrtoks, i)) {
            uint64_t abs_s = r_start + (uint64_t)i;
            uint64_t abs_e = abs_s + (uint64_t)wlen;
            bool is_self = (abs_s == self_s && abs_e == self_e);
            if ((lsp && has_doc_highlight(view, abs_s, abs_e)) ||
                (!all && !is_self && !is_unresolved_word(pc, abs_s, abs_e))) {
                i += wlen;
                continue;
            }
            int origin = text_x0 - view->scroll_x_px;
            int hx = origin + (fixed ? (int)roundf((float)i * view->mono_ascii_adv_px[0]) :
                line_byte_to_x_px_h(view, rbytes, rlen, rtoks, nrtoks, i,
                                    tab_sz, sh, nsh, true));
            int ex = origin + (fixed ? (int)roundf((float)(i + wlen) * view->mono_ascii_adv_px[0]) :
                line_byte_to_x_px_h(view, rbytes, rlen, rtoks, nrtoks, i + wlen,
                                    tab_sz, sh, nsh, false));
            pc_push_rrect(&pc->layer2_rrects, &pc->layer2_rrect_count, &pc->layer2_rrect_cap,
                          (wui_tk_rect2i){ hx - 1, py + 1, (ex - hx > 2 ? ex - hx : 2) + 2, lh - 2 },
                          2, wui_tk_color_scale_alpha(th->accent, is_self ? CARET_WORD_ALPHA : 0.11f));
            i += wlen;
        } else {
            i++;
        }
    }
}

static void batch_lsp_doc_highlights_for_span(struct wsap_editor_paint_cache *pc,
                                              const wsap_editor_view *view,
                                              const wsap_theme *th,
                                              const char *rbytes, uint64_t rlen,
                                              const struct wsap_tok *rtoks, size_t nrtoks,
                                              uint64_t r_start, uint64_t self_s, uint64_t self_e,
                                              int text_x0, int py, int lh, uint32_t tab_sz,
                                              const struct span_inlay_hint *sh, size_t nsh)
{
    uint64_t r_end = r_start + rlen;
    for (size_t i = 0u; i < view->doc_highlight_count; i++) {
        const struct wsap_doc_highlight *h = &view->doc_highlights[i];
        if (h->end <= r_start || h->start >= r_end) {
            continue;
        }
        uint64_t cs = h->start > r_start ? h->start - r_start : 0u;
        uint64_t ce = h->end < r_end ? h->end - r_start : rlen;
        if (ce <= cs) {
            continue;
        }
        int hx = text_x0 - view->scroll_x_px +
                 line_byte_to_x_px_h(view, rbytes, rlen, rtoks, nrtoks,
                                     cs, tab_sz, sh, nsh, true);
        int ex = text_x0 - view->scroll_x_px +
                 line_byte_to_x_px_h(view, rbytes, rlen, rtoks, nrtoks,
                                     ce, tab_sz, sh, nsh, false);
        float alpha = h->kind == 3 ? 0.24f : (h->kind == 2 ? 0.17f : 0.14f);
        if (h->start == self_s && h->end == self_e && alpha < CARET_WORD_ALPHA) alpha = CARET_WORD_ALPHA;
        pc_push_rrect(&pc->layer2_rrects, &pc->layer2_rrect_count, &pc->layer2_rrect_cap,
                      (wui_tk_rect2i){ hx - 1, py + 1, (ex - hx > 2 ? ex - hx : 2) + 2, lh - 2 },
                      2, wui_tk_color_scale_alpha(th->accent, alpha));
    }
}

/* Paints on every row of a multiline range, also on its empty lines. */
static void batch_flashes_for_span(struct wsap_editor_paint_cache *pc,
                                   const wsap_editor_view *view, const wsap_theme *th,
                                   const char *rbytes, uint64_t rlen,
                                   const struct wsap_tok *rtoks, size_t nrtoks,
                                   uint64_t r_start, int text_x0, int py, int lh, uint32_t tab_sz,
                                   const struct span_inlay_hint *sh, size_t nsh)
{
    for (size_t i = 0u; i < view->flash_count; i++) {
        uint64_t start = view->flashes[i].offset;
        uint64_t end = start + view->flashes[i].length;
        if (end <= r_start || start > r_start + rlen || (start == r_start + rlen && rlen)) continue;
        uint64_t cs = start > r_start ? start - r_start : 0u;
        uint64_t ce = end < r_start + rlen ? end - r_start : rlen;
        int x0 = text_x0 - view->scroll_x_px +
                 line_byte_to_x_px_h(view, rbytes, rlen, rtoks, nrtoks, cs, tab_sz, sh, nsh, true);
        int x1 = text_x0 - view->scroll_x_px +
                 line_byte_to_x_px_h(view, rbytes, rlen, rtoks, nrtoks, ce, tab_sz, sh, nsh, false);
        pc_push_rect(&pc->layer3_rects, &pc->layer3_rect_count, &pc->layer3_rect_cap,
                     (wui_tk_rect2i){ x0, py, wui_tk_max_i32(x1 - x0, view->cell_w), lh },
                     wui_tk_color_scale_alpha(th->accent, 0.32f));
    }
}

static int find_active_param_index(const wsap_editor_view *view, uint64_t caret_off)
{
    if (!view || !view->doc || caret_off == 0u) {
        return -1;
    }
    const struct editor_text *txt = editor_document_text(view->doc);
    uint64_t win_len = caret_off < 2048u ? caret_off : 2048u;
    uint64_t win_start = caret_off - win_len;
    char buf[2048];
    editor_text_copy(txt, win_start, win_len, buf);

    int paren_depth = 0;
    int bracket_depth = 0;
    int brace_depth = 0;
    int commas = 0;
    for (size_t i = (size_t)win_len; i > 0u; i--) {
        char c = buf[i - 1u];
        if (c == ';') {
            return -1;
        }
        if (c == ')') paren_depth++;
        else if (c == ']') bracket_depth++;
        else if (c == '}') brace_depth++;
        else if (c == '(') {
            if (paren_depth == 0 && bracket_depth == 0 && brace_depth == 0) {
                return commas;
            }
            if (paren_depth > 0) paren_depth--;
        } else if (c == '[' && bracket_depth > 0) bracket_depth--;
        else if (c == '{' && brace_depth > 0) brace_depth--;
        else if (c == ',' && paren_depth == 0 && bracket_depth == 0 && brace_depth == 0) {
            commas++;
        }
    }
    return -1;
}

static bool find_signature_param_span(const char *sig, size_t sig_len, int param_idx,
                                      size_t *out_s, size_t *out_e)
{
    if (!sig || sig_len == 0u || param_idx < 0) {
        return false;
    }
    size_t open = 0u;
    while (open < sig_len && sig[open] != '(') {
        open++;
    }
    if (open >= sig_len) {
        return false;
    }
    int cur = 0;
    int p_depth = 0, b_depth = 0, a_depth = 0, c_depth = 0;
    size_t p_start = open + 1u;
    for (size_t i = open + 1u; i < sig_len; i++) {
        char ch = sig[i];
        if (ch == '(') p_depth++;
        else if (ch == ')') {
            if (p_depth == 0 && b_depth == 0 && a_depth == 0 && c_depth == 0) {
                if (cur == param_idx) {
                    size_t s = p_start, e = i;
                    while (s < e && (sig[s] == ' ' || sig[s] == '\t')) s++;
                    while (e > s && (sig[e - 1u] == ' ' || sig[e - 1u] == '\t')) e--;
                    if (e > s) {
                        *out_s = s;
                        *out_e = e;
                        return true;
                    }
                }
                return false;
            }
            if (p_depth > 0) p_depth--;
        } else if (ch == '[') b_depth++;
        else if (ch == ']' && b_depth > 0) b_depth--;
        else if (ch == '<') a_depth++;
        else if (ch == '>' && a_depth > 0) a_depth--;
        else if (ch == '{') c_depth++;
        else if (ch == '}' && c_depth > 0) c_depth--;
        else if (ch == ',' && p_depth == 0 && b_depth == 0 && a_depth == 0 && c_depth == 0) {
            if (cur == param_idx) {
                size_t s = p_start, e = i;
                while (s < e && (sig[s] == ' ' || sig[s] == '\t')) s++;
                while (e > s && (sig[e - 1u] == ' ' || sig[e - 1u] == '\t')) e--;
                if (e > s) {
                    *out_s = s;
                    *out_e = e;
                    return true;
                }
                return false;
            }
            cur++;
            p_start = i + 1u;
        }
    }
    return false;
}

static void compute_sticky_scroll(wsap_editor_view *view,
                                  uint32_t total_lines,
                                  int bounds_h,
                                  int lh,
                                  uint64_t folds_rev)
{
    struct wsap_editor_paint_cache *pc = view->paint_cache;
    uint32_t top = top_line(view);
    int above = (int)rows_above(view, top);
    bool top_clipped = view->scroll_y_subrow > above ||
                       (view->scroll_y_subrow == above && view->scroll_y_px > view->pad_y);
    if (view->decor) {
        uint32_t header = bounds_h >= lh * 8 && top < total_lines
            ? view->decor->sticky(view->decor->ud, view, top) : UINT32_MAX;
        bool show = header < top || (header == top && top_clipped);
        view->sticky_count = show ? 1u : 0u;
        view->sticky_lines[0] = header;
        view->sticky_height_px = show ? lh + 1 : 0;
        if (!show) view->sticky_hover_idx = -1;
        return;
    }
    if (!view->syntax || bounds_h < lh * 8 || top >= total_lines ||
        (top == 0u && !top_clipped)) {
        /* The resolved header lives in the view, not in a separate cache entry. */
        pc->sticky_valid = false;
        view->sticky_count = 0u;
        view->sticky_height_px = 0;
        view->sticky_hover_idx = -1;
        return;
    }
    if (pc->sticky_valid &&
        pc->sticky_res_top_line == top &&
        pc->sticky_res_top_clipped == top_clipped &&
        pc->sticky_res_folds_rev == folds_rev &&
        pc->sticky_res_lh == lh) {
        if (view->sticky_hover_idx >= (int)view->sticky_count) {
            view->sticky_hover_idx = -1;
        }
        return;
    }
    uint32_t chosen[3];
    size_t nchosen = 0u;
    bool has_folds = (folds_rev != 0u);
    for (size_t i = 0u; i < pc->sticky_scope_count; i++) {
        uint32_t sl = pc->sticky_scopes[i].start_line;
        uint32_t el = pc->sticky_scopes[i].end_line;
        if (sl > top || (sl == top && !top_clipped) || el < top) {
            continue;
        }
        if (has_folds && editor_folds_hidden(view->folds, sl)) {
            continue;
        }
        bool dup = false;
        for (size_t j = 0u; j < nchosen; j++) {
            if (chosen[j] == sl) { dup = true; break; }
        }
        if (dup) continue;
        if (nchosen < 3u) {
            size_t pos = nchosen;
            while (pos > 0u && chosen[pos - 1u] > sl) {
                chosen[pos] = chosen[pos - 1u];
                pos--;
            }
            chosen[pos] = sl;
            nchosen++;
        } else if (sl < chosen[2]) {
            size_t pos = 2u;
            while (pos > 0u && chosen[pos - 1u] > sl) {
                chosen[pos] = chosen[pos - 1u];
                pos--;
            }
            chosen[pos] = sl;
        }
    }
    pc->sticky_valid = true;
    pc->sticky_res_top_line = top;
    pc->sticky_res_top_clipped = top_clipped;
    pc->sticky_res_folds_rev = folds_rev;
    pc->sticky_res_lh = lh;
    for (size_t i = 0u; i < nchosen; i++) {
        view->sticky_lines[i] = chosen[i];
    }
    view->sticky_count = nchosen;
    view->sticky_height_px = nchosen > 0u ? (int)nchosen * lh + 1 : 0;
    if (view->sticky_hover_idx >= (int)nchosen) {
        view->sticky_hover_idx = -1;
    }
}

static void paint_sticky_scroll(wui_tk_paint_context *paint,
                                wsap_editor_view *view,
                                const wsap_theme *th,
                                const struct editor_text *txt,
                                wui_tk_rect2i bounds,
                                struct gutter_layout gl,
                                int lh,
                                uint32_t tab_sz,
                                uint64_t doc_rev)
{
    if (view->sticky_count == 0u || view->sticky_height_px <= 0) {
        return;
    }
    int gw = gl.gutter_w;
    int text_x0 = gl.text_x0;
    int avail_w = bounds.width - view->minimap_rect.width -
                  (view->vbar.track.width ? view->scrollbar_lane : 0);
    if (avail_w <= gw + 16) {
        return;
    }
    int hdr_h = view->sticky_height_px;
    wui_tk_paint_rect(paint, (wui_tk_rect2i){ 0, 0, avail_w, hdr_h - 1 }, th->bg);
    if (view->sticky_hover_idx >= 0 && (size_t)view->sticky_hover_idx < view->sticky_count) {
        wui_tk_paint_rect(paint, (wui_tk_rect2i){ 0, view->sticky_hover_idx * lh, avail_w, lh },
                          th->hover);
    }
    wui_tk_paint_rect(paint, (wui_tk_rect2i){ 0, hdr_h - 1, avail_w, 1 },
                      wui_tk_color_scale_alpha(th->border, 0.85f));
    wui_tk_paint_rect(paint, (wui_tk_rect2i){ gw, 0, 1, hdr_h - 1 },
                      wui_tk_color_scale_alpha(th->border, 0.45f));

    if (view->decor) {
        struct wsap_row_info row = row_info(view, view->sticky_lines[0]);
        wui_tk_paint_rect(paint, (wui_tk_rect2i){ 0, 0, avail_w, hdr_h - 1 }, th->elevated);
        draw_fold_chevron(paint, view, gl.fold_x + gl.fold_w / 2, lh / 2, row.collapsed, th->fg_muted);
    } else if (view->line_numbers != 0u) {
        for (size_t si = 0u; si < view->sticky_count; si++) {
            uint32_t sline = view->sticky_lines[si];
            int py = (int)si * lh;
            char num[16];
            size_t nn = format_u32_ascii(sline + 1u, num);
            float num_w = measure_segment_px(view, num, nn, false, false);
            int nx = gl.num_right_x - (int)(num_w + 0.5f);
            if (nx < gl.num_left_x) nx = gl.num_left_x;
            draw_measured_line_text(paint, view, nx, py, lh, num, nn, num_w,
                                    th->gutter_fg, false, false);
        }
    }

    struct wsap_tok tok_fallback[256];
    float space_w = space_advance_px(view);
    int scroll_x = view->soft_wrap ? 0 : view->scroll_x_px;
    float em_pad = ceilf(view->mono.size_px);

    wui_tk_paint_push_clip(paint, (wui_tk_rect2i){ gw + 1, 0, avail_w - gw - 1, hdr_h - 1 });
    for (size_t si = 0u; si < view->sticky_count; si++) {
        uint32_t sline = view->sticky_lines[si];
        int py = (int)si * lh;
        struct editor_line li;
        struct line_buffer buffer;
        const char *bytes = read_line(txt, sline, &li, &buffer);
        if (!bytes) {
            continue;
        }
        size_t ntoks = 0u;
        const struct wsap_tok *toks = get_line_tokens_cached(
            view, doc_rev, sline, (uint32_t)li.start, (uint32_t)li.length,
            bytes, tok_fallback, &ntoks);
        float cur_x = (float)(text_x0 - scroll_x);
        size_t pos_b = 0u;
        size_t ti = 0u;
        uint32_t vcol = 0u;

        bool run_open = false;
        float run_x = 0.0f;
        size_t run_start_b = 0u;
        size_t run_end_b = 0u;
        float run_adv = 0.0f;
        wui_tk_color run_col = { 0 };
        bool run_italic = false;
        bool run_bold = false;

        while (pos_b < li.length) {
            while (ti < ntoks && toks[ti].start + toks[ti].len <= pos_b) ti++;
            uint8_t tkind = WSAP_TOK_DEFAULT;
            size_t run_end = (size_t)li.length;
            if (ti < ntoks) {
                if (pos_b < toks[ti].start) {
                    run_end = toks[ti].start;
                } else {
                    tkind = toks[ti].kind < 20u ? toks[ti].kind : 0u;
                    run_end = toks[ti].start + toks[ti].len;
                    if (run_end > (size_t)li.length) run_end = (size_t)li.length;
                }
            }
            size_t seg_start = pos_b;
            while (seg_start < run_end) {
                if (bytes[seg_start] == '\t') {
                    if (run_open) {
                        int tx = (int)roundf(run_x);
                        if ((float)tx - em_pad < (float)avail_w && (float)tx + run_adv + em_pad > (float)gw) {
                            draw_measured_line_text(paint, view, tx, py, lh,
                                                    bytes + run_start_b, run_end_b - run_start_b,
                                                    run_adv, run_col, run_italic, run_bold);
                        }
                        run_open = false;
                    }
                    uint32_t adv = tab_sz - (vcol % tab_sz);
                    vcol += adv;
                    cur_x += (float)adv * space_w;
                    seg_start++;
                    continue;
                }
                size_t seg_end = seg_start;
                while (seg_end < run_end && bytes[seg_end] != '\t') seg_end++;
                size_t vis_s = seg_start;
                while (vis_s < seg_end && bytes[vis_s] == ' ') vis_s++;
                size_t vis_e = seg_end;
                while (vis_e > vis_s && bytes[vis_e - 1u] == ' ') vis_e--;
                if (vis_s == vis_e) {
                    cur_x += (float)(seg_end - seg_start) * space_w;
                    vcol += (uint32_t)(seg_end - seg_start);
                    seg_start = seg_end;
                    continue;
                }
                enum wsap_lang lang = view->decor ? WSAP_LANG_DIFF : wsap_syntax_lang(view->syntax);
                wui_tk_color tc = token_color(th, lang, tkind);
                bool italic = (tkind == WSAP_TOK_COMMENT || tkind == WSAP_TOK_EMPHASIS);
                bool bold = (tkind == WSAP_TOK_HEADING);
                int sidx = (bold ? 1 : 0) | (italic ? 2 : 0);
                float lead_adv = (float)(vis_s - seg_start) * space_w;
                float vis_adv = measure_segment_px(view, bytes + vis_s, vis_e - vis_s, bold, italic);
                float trail_adv = (float)(seg_end - vis_e) * space_w;
                bool can_merge = run_open &&
                                 wui_tk_color_eq(run_col, tc) &&
                                 run_italic == italic && run_bold == bold &&
                                 view->mono_ascii_uniform[sidx] &&
                                 (vis_e - run_start_b) <= 128u &&
                                 is_printable_ascii_run(bytes + run_start_b, vis_e - run_start_b);
                if (can_merge) {
                    run_end_b = vis_e;
                    run_adv = (float)(run_end_b - run_start_b) * view->mono_ascii_adv_px[sidx];
                } else {
                    if (run_open) {
                        int tx = (int)roundf(run_x);
                        if ((float)tx - em_pad < (float)avail_w && (float)tx + run_adv + em_pad > (float)gw) {
                            draw_measured_line_text(paint, view, tx, py, lh,
                                                    bytes + run_start_b, run_end_b - run_start_b,
                                                    run_adv, run_col, run_italic, run_bold);
                        }
                    }
                    run_open = true;
                    run_x = cur_x + lead_adv;
                    run_start_b = vis_s;
                    run_end_b = vis_e;
                    run_adv = vis_adv;
                    run_col = tc;
                    run_italic = italic;
                    run_bold = bold;
                }
                cur_x += lead_adv + vis_adv + trail_adv;
                if (is_printable_ascii_run(bytes + seg_start, seg_end - seg_start)) {
                    vcol += (uint32_t)(seg_end - seg_start);
                } else {
                    vcol += byte_col_to_visual_col(bytes + seg_start, seg_end - seg_start,
                                                   seg_end - seg_start, tab_sz);
                }
                seg_start = seg_end;
            }
            pos_b = run_end;
        }
        if (run_open) {
            int tx = (int)roundf(run_x);
            if ((float)tx - em_pad < (float)avail_w && (float)tx + run_adv + em_pad > (float)gw) {
                draw_measured_line_text(paint, view, tx, py, lh,
                                        bytes + run_start_b, run_end_b - run_start_b,
                                        run_adv, run_col, run_italic, run_bold);
            }
        }
        if (buffer.heap) free(buffer.heap);
    }
    wui_tk_paint_pop_clip(paint);
}

static void draw_vim_command_bar(wui_tk_paint_context *paint,
                                 const wsap_editor_view *view,
                                 const wsap_theme *th,
                                 wui_tk_rect2i bounds,
                                 int content_right,
                                 int lh)
{
    if (!view->vim || !view->vim->enabled || view->vim->mode != WSAP_VIM_COMMAND) {
        return;
    }
    int bar_h = lh + 4;
    int bar_y = bounds.height - (view->hbar.track.width ? view->scrollbar_lane : 0) - bar_h;
    if (bar_y < 0 || content_right <= 12) {
        return;
    }
    wui_tk_paint_rect(paint, (wui_tk_rect2i){ 0, bar_y, content_right, bar_h }, th->elevated);
    wui_tk_paint_rect(paint, (wui_tk_rect2i){ 0, bar_y, content_right, 1 },
                      wui_tk_color_scale_alpha(th->border, 0.75f));
    const char *label = wsap_vim_status_label(view->vim);
    if (label && label[0]) {
        draw_line_text(paint, view, 10, bar_y + 2, lh, label, strlen(label), th->fg, false, false);
    }
}

/* Two linked views show one active line, in the view that has the focus. */
static bool shows_active_line(const wsap_editor_view *view)
{
    return !view->scroll_peer || !wui_tk_widget_has_focus(&view->scroll_peer->widget);
}

static uint64_t compute_viewport_batch_hash(const wsap_editor_view *view,
                                            const struct wsap_editor_paint_cache *pcache,
                                            const wsap_theme *th,
                                            wui_tk_rect2i bounds,
                                            int gw, int content_right,
                                            int cw, int lh,
                                            uint32_t tab_sz,
                                            uint64_t doc_rev,
                                            enum wsap_lang cur_lang,
                                            uint32_t primary_line,
                                            uint64_t folds_rev,
                                            size_t diag_count,
                                            bool has_lsp_highlights,
                                            bool vim_block,
                                            bool have_ws_dot_strip,
                                            uint64_t ws_dot_gen,
                                            uint64_t hints_hash,
                                            uint64_t *run_layout)
{
    uint32_t size_bits, scale_bits;
    memcpy(&size_bits, &view->font_size_px, sizeof(size_bits));
    memcpy(&scale_bits, &view->mono.scale, sizeof(scale_bits));
    uint64_t h = UINT64_C(0x9e3779b97f4a7c15);
    h = mix_u64(h, ((uint64_t)cur_lang << 32) | (uint64_t)primary_line);
    h = mix_u64(h, (uint64_t)(uintptr_t)th);
    h = mix_u64(h, (uint64_t)(uintptr_t)view->fonts);
    h = mix_u64(h, ((uint64_t)size_bits << 32) | scale_bits);
    h = mix_u64(h, view->mono.font_epoch);
    h = mix_u64(h, ((uint64_t)(uint32_t)cw << 32) | (uint32_t)lh);
    h = mix_u64(h, ((uint64_t)(uint32_t)gw << 32) | (uint32_t)content_right);
    h = mix_u64(h, ((uint64_t)(uint32_t)bounds.width << 32) | (uint32_t)bounds.height);
    h = mix_u64(h, ((uint64_t)(uint32_t)view->scroll_y_lines << 32) | (uint32_t)view->scroll_y_subrow);
    h = mix_u64(h, ((uint64_t)(uint32_t)view->scroll_x_px << 32) | tab_sz);
    uint64_t flags = (uint64_t)(view->soft_wrap ? 1u : 0u) |
                     ((uint64_t)view->line_numbers << 1) |
                     ((uint64_t)(view->show_inlay_hints ? 1u : 0u) << 4) |
                     ((uint64_t)(view->inline_blame_enabled ? 1u : 0u) << 5) |
                     ((uint64_t)(vim_block ? 1u : 0u) << 7) |
                     ((uint64_t)(view->popup_visible ? 1u : 0u) << 8) |
                     ((uint64_t)(view->popup_is_hover ? 1u : 0u) << 9) |
                     ((uint64_t)(view->popup_has_anchor ? 1u : 0u) << 10) |
                     ((uint64_t)(view->blame_popup_active ? 1u : 0u) << 11) |
                     ((uint64_t)(view->blame_hover_pending ? 1u : 0u) << 12) |
                     ((uint64_t)(view->ctrl_link_active ? 1u : 0u) << 13) |
                     ((uint64_t)(view->has_code_actions ? 1u : 0u) << 14) |
                     ((uint64_t)(view->lightbulb_hover ? 1u : 0u) << 15) |
                     ((uint64_t)(has_lsp_highlights ? 1u : 0u) << 16) |
                     ((uint64_t)(have_ws_dot_strip ? 1u : 0u) << 17) |
                     ((uint64_t)view->show_whitespaces << 18) |
                     ((uint64_t)view->indent_guides.enabled << 21) |
                     ((uint64_t)view->indent_guides.coloring << 22) |
                     ((uint64_t)view->indent_guides.background_coloring << 24) |
                     ((uint64_t)view->indent_guides.line_width << 26) |
                     ((uint64_t)view->indent_guides.active_line_width << 30);
    h = mix_u64(h, flags);
    h = mix_u64(h, have_ws_dot_strip ? ws_dot_gen : 0u);
    *run_layout = h;
    h = mix_u64(h, doc_rev);
    h = mix_u64(h, ((uint64_t)view->gutter_hover_change << 32) | (uint32_t)view->gutter_hover_line);
    h = mix_u64(h, folds_rev);
    h = mix_u64(h, view->fold_cand_gen);
    h = mix_u64(h, view->search_gen);
    h = mix_u64(h, view->search_active_index);
    h = mix_u64(h, view->doc_hl_gen);
    h = mix_u64(h, view->flash_gen);
    if (view->popup_has_anchor || view->popup_visible) {
        h = mix_u64(h, view->popup_anchor_line);
        h = mix_u64(h, view->popup_anchor_off);
        h = mix_u64(h, view->popup_hl_start);
        h = mix_u64(h, view->popup_hl_end);
    }
    if (view->ctrl_link_active) {
        h = mix_u64(h, view->ctrl_link_line);
        h = mix_u64(h, view->ctrl_link_start);
        h = mix_u64(h, view->ctrl_link_end);
    }
    h = mix_u64(h, view->cursors.count);
    h = mix_u64(h, pcache->primary_line_head);
    for (size_t ci = 0u; ci < view->cursors.count; ci++) {
        h = mix_u64(h, view->cursors.items[ci].anchor);
        h = mix_u64(h, view->cursors.items[ci].head);
    }
    h = mix_u64(h, view->breakpoints.generation);
    h = mix_u64(h, (uint64_t)view->breakpoints.count | ((uint64_t)view->debug_line << 32));
    h = mix_u64(h, view->diff_hunks.generation);
    h = mix_u64(h, (uint64_t)view->diff_hunks.count);
    h = mix_u64(h, view->changes ? view->changes->generation : 0u);
    if (view->decor) h = mix_u64(mix_u64(h, view->decor->generation), shows_active_line(view));
    h = mix_u64(h, hints_hash);
    if (view->inline_blame_enabled) {
        const struct wsap_blame_line *bl = current_blame(view, primary_line);
        if (bl) {
            h = mix_u64(h, (uint64_t)bl->timestamp ^ 1u);
            h = mix_u64(h, hash_line_bytes(bl->author, strlen(bl->author)));
            h = mix_u64(h, hash_line_bytes(bl->summary, strlen(bl->summary)));
        }
    }
    h = mix_u64(h, editor_diagnostics_generation(view->diagnostics));
    h = mix_u64(h, (uint64_t)diag_count);
    return h;
}

static void paint_cached_run(wui_tk_paint_context *paint, const wsap_editor_view *view,
                             const struct wsap_editor_paint_cache *cache, size_t index,
                             int dy, wui_tk_font_text_style font, wui_tk_color color)
{
    const wui_tk_scene_text_span *run = &cache->layer6_runs[index];
    font.weight = run->weight;
    font.role = (wui_tk_font_role)run->role;
    font.italic = run->italic;
    wsap_mono_paint(paint, (wui_tk_rect2i){ run->x, run->y + dy, run->width, view->line_h },
                    wui_tk_str_from(cache->text_pool + run->text_offset, run->text_len),
                    color, view->fonts, font, view->cell_w);
}

/* A guide that grows downward while consecutive rows continue it. */
struct guide_span {
    int x;
    int y0;
    int y1;
    bool active;
};

/* Colors of the guides at one depth. Transparent colors are not painted. */
static void guide_colors(const wsap_indent_guides *guides, const wsap_theme *th, uint32_t depth,
                         bool active, wui_tk_color *line, wui_tk_color *background)
{
    /* Yellow, magenta, blue, green, cyan, red: neighbors stay distinct in every theme. */
    static const uint8_t order[] = { 3u, 5u, 4u, 2u, 6u, 1u };
    uint32_t argb = th->ansi[order[depth % sizeof(order)]];
    uint8_t r = (uint8_t)(argb >> 16), g = (uint8_t)(argb >> 8), b = (uint8_t)argb;
    *line = *background = (wui_tk_color){ 0 };
    if (guides->coloring == WSAP_GUIDE_COLORING_INDENT_AWARE) {
        *line = wui_tk_rgba(r, g, b, active ? 128 : 64);
    } else if (guides->coloring == WSAP_GUIDE_COLORING_FIXED) {
        *line = wui_tk_color_scale_alpha(th->fg, active ? 0.35f : 0.14f);
    }
    if (guides->background_coloring == WSAP_GUIDE_COLORING_INDENT_AWARE) {
        *background = wui_tk_rgba(r, g, b, active ? 38 : 18);
    }
}

static void flush_guide(struct wsap_editor_paint_cache *pc, const wsap_editor_view *view,
                        const wsap_theme *th, const struct guide_span *span, uint32_t depth,
                        int indent_w, int gw, int max_x)
{
    const wsap_indent_guides *guides = &view->indent_guides;
    if (span->y1 <= span->y0) return;
    wui_tk_color line, background;
    guide_colors(guides, th, depth, span->active, &line, &background);
    int line_w = line.a > 0u
        ? editor_px(view, (float)(span->active ? guides->active_line_width : guides->line_width)) : 0;
    const struct { int x0, x1; wui_tk_color color; } parts[] = {
        { span->x + line_w, span->x + indent_w, background },
        { span->x, span->x + line_w, line },
    };
    for (size_t i = 0u; i < 2u; i++) {
        int x0 = wui_tk_max_i32(parts[i].x0, gw + 1);
        int x1 = wui_tk_min_i32(parts[i].x1, max_x);
        if (parts[i].color.a == 0u || x1 <= x0) continue;
        pc_push_rect(&pc->layer1_rects, &pc->layer1_rect_count, &pc->layer1_rect_cap,
                     (wui_tk_rect2i){ x0, span->y0, x1 - x0, span->y1 - span->y0 },
                     parts[i].color);
    }
}

/* The indent guides of the rows painted so far. */
struct guide_run {
    struct guide_span spans[WSAP_GUIDE_MAX_DEPTH];
    uint32_t count; /* Only spans below count are initialized. */
    struct active_guide active;
    int indent_w;
    int left, right; /* The text area. */
};

/* Continues depth guides through the row at py of a line, starting at x0, and
 * draws the deeper ones that ended above it. */
static void extend_guides(struct wsap_editor_paint_cache *pc, const wsap_editor_view *view,
                          const wsap_theme *th, struct guide_run *run, uint32_t line, uint32_t depth,
                          float x0, float step, int py, int lh)
{
    if (depth > WSAP_GUIDE_MAX_DEPTH) depth = WSAP_GUIDE_MAX_DEPTH;
    for (uint32_t d = 0u; d < depth; d++) {
        struct guide_span *span = &run->spans[d];
        int x = (int)(x0 + (float)d * step + 0.5f);
        if (d >= run->count || span->y1 != py || span->x != x) {
            if (d < run->count) {
                flush_guide(pc, view, th, span, d, run->indent_w, run->left, run->right);
            }
            span->x = x;
            span->y0 = py;
            span->active = d == run->active.depth && line >= run->active.first_line &&
                           line <= run->active.last_line;
        }
        span->y1 = py + lh;
    }
    for (uint32_t d = depth; d < run->count; d++) {
        flush_guide(pc, view, th, &run->spans[d], d, run->indent_w, run->left, run->right);
    }
    run->count = depth;
}

/* Paints the frame of a popup card and clips to its inside. The caller pops the clip. */
static void begin_popup_card(wui_tk_paint_context *paint, const wsap_theme *th,
                             wui_tk_rect2i rect, wui_tk_color border)
{
    wui_tk_paint_shadow(paint, rect, 6, 12, wui_tk_rgba(0, 0, 0, 120));
    wui_tk_paint_rounded_rect(paint, rect, 6, th->elevated);
    wui_tk_scene_add_rounded_rect_stroke_px(paint->scene, rect, 6, 1, border);
    wui_tk_paint_push_clip(paint, (wui_tk_rect2i){ rect.x + 1, rect.y + 1, rect.width - 2, rect.height - 2 });
}

/* Paints the signature row [ls, le) with the parameter [ps, pe) highlighted. */
static void paint_signature_row(wui_tk_paint_context *paint, const wsap_editor_view *view,
                                const wsap_theme *th, size_t ls, size_t le, size_t ps, size_t pe,
                                int x, int y, int lh)
{
    const char *text = view->popup_text.text;
    if (ps < ls) ps = ls;
    if (pe > le) pe = le;
    int sx = x + (int)(measure_segment_px(view, text + ls, ps - ls, false, false) + 0.5f);
    int ex = sx + (int)(measure_segment_px(view, text + ps, pe - ps, true, false) + 0.5f);
    wui_tk_paint_rounded_rect(paint, (wui_tk_rect2i){ sx - 1, y + 1, ex - sx + 2, lh - 2 },
                              3, wui_tk_color_scale_alpha(th->accent, 0.18f));
    if (ps > ls) draw_line_text(paint, view, x, y, lh, text + ls, ps - ls, th->fg, false, false);
    draw_line_text(paint, view, sx, y, lh, text + ps, pe - ps, th->accent, false, true);
    if (pe < le) draw_line_text(paint, view, ex, y, lh, text + pe, le - pe, th->fg, false, false);
}

/* Paints the visible rows of card, their selection, and the scrollbar thumb. */
static void paint_popup_rows(wui_tk_paint_context *paint, const wsap_editor_view *view,
                             const wsap_theme *th, const struct wsap_popup_card *card)
{
    const wui_tk_rect2i pr = card->rect, body = card->body;
    int lh = view->line_h > 0 ? view->line_h : 20;
    size_t sel_s = 0u, sel_e = 0u;
    bool show_sel = view->popup_has_sel &&
                    wui_tk_text_select_range(&view->popup_sel, &sel_s, &sel_e);

    size_t param_s = 0u, param_e = 0u;
    bool has_param = false;
    const struct wsap_cursor *pc = wsap_cursors_primary_const(&view->cursors);
    if (pc && card->row_count > 0u && strncmp(view->popup_title, "Signature Help", 14) == 0) {
        const char *text = view->popup_text.text;
        has_param = find_signature_param_span(text, strcspn(text, "\n"),
                                              find_active_param_index(view, pc->head),
                                              &param_s, &param_e);
    }

    wui_tk_paint_push_clip(paint, (wui_tk_rect2i){ pr.x + 1, body.y, pr.width - 2, body.height });
    for (size_t i = 0u; i < card->row_count; i++) {
        const struct wsap_popup_row *row = &view->popup_rows[card->first_row + i];
        int y = body.y + row->y - card->scroll_px;
        if (y + row->height <= body.y) continue;
        if (y >= body.y + body.height) break;
        if (row->is_hr) {
            wui_tk_paint_rect(paint, (wui_tk_rect2i){ body.x, y + row->height / 2, body.width, 1 },
                              wui_tk_color_scale_alpha(th->border, 0.85f));
            continue;
        }
        size_t ls = row->start;
        size_t le = ls + row->len;
        float row_x = (float)body.x + row->indent;
        size_t hs = sel_s > ls ? sel_s : ls;
        size_t he = sel_e < le ? sel_e : le;
        if (show_sel && he > hs) {
            int sx = (int)(row_x + measure_popup_px(view, ls, hs) + 0.5f);
            int ex = (int)(row_x + measure_popup_px(view, ls, he) + 0.5f);
            wui_tk_paint_rect(paint, (wui_tk_rect2i){ sx, y, ex - sx > 2 ? ex - sx : 2, lh },
                              th->selection);
        }
        if (has_param && param_e > ls && param_s < le) {
            paint_signature_row(paint, view, th, ls, le, param_s, param_e,
                                (int)(row_x + 0.5f), y, lh);
        } else {
            paint_popup_row(paint, view, th, row, row_x, y, lh, th->fg);
        }
    }
    wui_tk_paint_pop_clip(paint);
    wsap_scrollbar_paint(NULL, paint, th,
                         (wui_tk_rect2i){ pr.x + 1, body.y, pr.width - 2, body.height },
                         false, body.height, body.height + card->scroll_max, card->scroll_px);
}

/* Paints the cards that layout_text_popup() placed. */
static void paint_text_popup(wui_tk_paint_context *paint, wsap_editor_view *view, const wsap_theme *th)
{
    const struct wsap_popup_card *diag = &view->popup_cards[WSAP_POPUP_CARD_DIAG];
    const struct wsap_popup_card *body = &view->popup_cards[WSAP_POPUP_CARD_BODY];
    if (diag->rect.height > 0) {
        wui_tk_color color = view->popup_diag_severity == EDITOR_SEVERITY_ERROR ? th->error
                           : view->popup_diag_severity == EDITOR_SEVERITY_WARNING ? th->warning
                           : view->popup_diag_severity == EDITOR_SEVERITY_INFO ? th->info
                           : th->hint;
        begin_popup_card(paint, th, diag->rect, wui_tk_color_scale_alpha(color, 0.55f));
        paint_popup_rows(paint, view, th, diag);
        wui_tk_paint_pop_clip(paint);
    }
    if (body->rect.height <= 0) return;

    int lh = view->line_h > 0 ? view->line_h : 20;
    int x = body->body.x;
    bool has_blame_link = view->blame_popup_active && view->blame_popup_hash[0] != '\0';
    begin_popup_card(paint, th, body->rect, th->border);
    if (view->popup_title[0]) {
        int title_y = body->rect.y + view->popup_pad;
        draw_line_text(paint, view, x, title_y, lh, view->popup_title, strlen(view->popup_title),
                       th->accent, false, true);
        if (has_blame_link) {
            size_t hlen = strlen(view->blame_popup_hash);
            int hw = (int)(measure_segment_px(view, view->popup_title, hlen, true, false) + 0.5f);
            if (hw > 0) view->blame_popup_hash_rect = (wui_tk_rect2i){ x, title_y, hw, lh };
        }
    }
    paint_popup_rows(paint, view, th, body);
    int y = body->body.y + body->body.height;
    int bottom = body->rect.y + body->rect.height - view->popup_pad;
    if (has_blame_link && y + view->popup_rule_h + lh <= bottom + 1) {
        wui_tk_paint_rect(paint, (wui_tk_rect2i){ x, y + view->popup_rule_h / 2, body->body.width, 1 },
                          wui_tk_color_scale_alpha(th->border, 0.85f));
        y += view->popup_rule_h;
        size_t llen = sizeof(WSAP_BLAME_LINK_LABEL) - 1u;
        int lw = (int)(measure_segment_px(view, WSAP_BLAME_LINK_LABEL, llen, false, false) + 0.5f);
        wui_tk_color lcol = view->blame_popup_link_hover ? th->accent_hover : th->accent;
        draw_line_text(paint, view, x, y, lh, WSAP_BLAME_LINK_LABEL, llen, lcol, false, false);
        if (view->blame_popup_link_hover && lw > 0) {
            wui_tk_paint_rect(paint, (wui_tk_rect2i){ x, y + lh - 2, lw, 1 }, lcol);
        }
        view->blame_popup_link_rect = (wui_tk_rect2i){ x, y, lw > 0 ? lw : body->body.width, lh };
    }
    wui_tk_paint_pop_clip(paint);
}

static void position_caret(wsap_editor_view *view, uint32_t line, uint64_t bcol,
                           bool center, bool reflow);

/* Tints a whole row, including its gutter. */
static void batch_row_fill(struct wsap_editor_paint_cache *pc, const struct gutter_layout *gl,
                           int py, int lh, int content_right, wui_tk_color fill)
{
    pc_push_rect(&pc->gutter_rects, &pc->gutter_rect_count, &pc->gutter_rect_cap,
                 (wui_tk_rect2i){ 0, py, gl->gutter_w, lh }, fill);
    pc_push_rect(&pc->layer1_rects, &pc->layer1_rect_count, &pc->layer1_rect_cap,
                 (wui_tk_rect2i){ gl->gutter_w, py, content_right - gl->gutter_w, lh }, fill);
}

/* Queues the bar of a changed row. */
static void batch_change_bar(struct wsap_editor_paint_cache *pc, const wsap_editor_view *view,
                             const struct gutter_layout *gl, int py, int lh, wui_tk_color color, bool hot)
{
    int width = editor_px(view, hot ? CHANGE_BAR_HOT_WIDTH : CHANGE_BAR_WIDTH);
    pc_push_rect(&pc->gutter_rects, &pc->gutter_rect_count, &pc->gutter_rect_cap,
                 (wui_tk_rect2i){ gl->mark_x, py, width, lh }, color);
}

/* Queues the text of a removed row. Returns the position after its end. */
static float batch_removed_text(struct wsap_editor_paint_cache *pc, const wsap_editor_view *view,
                                const wsap_theme *th, enum wsap_lang lang, const char *bytes, size_t len,
                                const struct wsap_tok *toks, size_t ntoks, float x, int py,
                                int left, int right, uint32_t tab_sz)
{
    float margin = ceilf(view->mono.size_px);
    uint32_t column = 0u;
    for (size_t pos = 0u, t = 0u; pos < len;) {
        if (bytes[pos] == '\t') {
            uint32_t advance = tab_sz - column % tab_sz;
            column += advance;
            x += (float)advance * space_advance_px(view);
            pos++;
            continue;
        }
        while (t < ntoks && toks[t].start + toks[t].len <= pos) t++;
        uint8_t kind = WSAP_TOK_DEFAULT;
        size_t end = len;
        if (t < ntoks) {
            bool inside = pos >= toks[t].start;
            size_t stop = inside ? (size_t)toks[t].start + toks[t].len : toks[t].start;
            if (stop < end) end = stop;
            if (inside && toks[t].kind < 20u) kind = toks[t].kind;
        }
        const char *tab = memchr(bytes + pos, '\t', end - pos);
        if (tab) end = (size_t)(tab - bytes);
        bool italic = kind == WSAP_TOK_COMMENT || kind == WSAP_TOK_EMPHASIS;
        bool bold = kind == WSAP_TOK_HEADING;
        float width = measure_segment_px(view, bytes + pos, end - pos, bold, italic);
        if (x - margin < (float)right && x + width + margin > (float)left) {
            pc_push_text_run(pc, (int)roundf(x), py, wui_tk_max_i32(1, (int)ceilf(width)),
                             bytes + pos, end - pos, token_color(th, lang, kind), italic, bold);
        }
        column += byte_col_to_visual_col(bytes + pos, end - pos, end - pos, tab_sz);
        x += width;
        pos = end;
    }
    return x;
}

/* Where to queue the removed rows of a change. */
struct removed_rows {
    uint32_t block;
    uint32_t first; /* The first row to show. */
    int max_rows;
    int y;
    int content_right;
    int wrap_w;
    uint32_t tab_size;
    enum wsap_lang lang;
    bool hot; /* The pointer is on the change bar. */
    struct guide_run *guides; /* NULL without indent guides. */
    uint32_t line;            /* The document line below the rows. */
    uint32_t depth;           /* Guides of that line, which blank rows continue. */
};

/* Queues the removed lines of an open change. Returns the number of rows, and
 * raises max_width to the width of the longest line. */
static int batch_removed_rows(struct wsap_editor_paint_cache *pc, wsap_editor_view *view,
                              const wsap_theme *th, const struct gutter_layout *gl,
                              const struct removed_rows *at, int *max_width)
{
    struct wsap_inline_changes *changes = view->changes;
    const struct wsap_inline_change *item = &changes->items[at->block];
    const struct wsap_diff_block *block = &changes->file.blocks[at->block];
    const struct wsap_diff_side *side = &changes->file.sides[0];
    struct wsap_syntax *syntax = wsap_inline_changes_syntax(changes);
    wui_tk_color bar = diff_color(th, block->count[1] ? WSAP_DIFF_MODIFIED : WSAP_DIFF_DELETED);
    uint32_t index = at->first;
    size_t skip = 0u;
    if (item->row_starts) {
        uint32_t lo = 0u, hi = block->count[0];
        while (hi - lo > 1u) {
            uint32_t mid = lo + (hi - lo) / 2u;
            if (item->row_starts[mid] <= at->first) lo = mid;
            else hi = mid;
        }
        index = lo;
        skip = at->first - item->row_starts[lo];
    }
    int used = 0, lh = view->line_h;
    float x0 = (float)(gl->text_x0 - (view->soft_wrap ? 0 : view->scroll_x_px));
    for (; index < block->count[0] && used < at->max_rows; index++, skip = 0u) {
        uint32_t line = block->start[0] + index;
        size_t length = 0u, word_count = 0u;
        const char *bytes = wsap_diff_side_line(side, line, &length);
        if (!bytes) break;
        struct wsap_tok toks[256], row_toks[256];
        size_t ntoks = syntax ? wsap_syntax_tokens_for_line(syntax, line, side->starts[line], (uint32_t)length,
                                                            bytes, toks, 256u) : 0u;
        const struct wsap_diff_span *words = wsap_diff_line_words(&changes->file, at->block, 0, line, &word_count);
        uint64_t indent;
        bool blank = false;
        uint32_t depth = advance_leading_ws(bytes, length, at->tab_size, 0u, &indent, &blank) / at->tab_size;
        if (blank) depth = at->depth;
        struct wrap_span stack_spans[16];
        struct wrap_span *spans = stack_spans;
        size_t count = compute_line_wrap_spans_alloc(view, UINT32_MAX, bytes, length, at->wrap_w,
                                                     at->tab_size, stack_spans, 16u, &spans);
        if (!item->row_starts && count > 1u) count = 1u;
        for (size_t s = skip; s < count && used < at->max_rows; s++, used++) {
            int py = at->y + used * lh;
            const char *text = bytes + spans[s].byte_start;
            uint64_t len = spans[s].byte_end - spans[s].byte_start;
            const struct wsap_tok *use = toks;
            size_t nuse = ntoks;
            if (count > 1u) {
                nuse = slice_tokens_for_span(toks, ntoks, spans[s].byte_start, spans[s].byte_end, row_toks, 256u);
                use = row_toks;
            }
            batch_row_fill(pc, gl, py, lh, at->content_right, wui_tk_color_scale_alpha(th->git_deleted, 0.13f));
            batch_change_bar(pc, view, gl, py, lh, bar, at->hot);
            if (at->guides) {
                extend_guides(pc, view, th, at->guides, at->line, s ? 0u : depth, x0,
                              (float)at->tab_size * space_advance_px(view), py, lh);
            }
            for (size_t w = 0u; w < word_count; w++) {
                if (words[w].end <= spans[s].byte_start || words[w].start >= spans[s].byte_end) continue;
                uint64_t from = words[w].start > spans[s].byte_start ? words[w].start - spans[s].byte_start : 0u;
                uint64_t to = words[w].end < spans[s].byte_end ? words[w].end - spans[s].byte_start : len;
                int sx = (int)x0 + line_byte_to_x_px_h(view, text, len, use, nuse, from, at->tab_size, NULL, 0u, true);
                int ex = (int)x0 + line_byte_to_x_px_h(view, text, len, use, nuse, to, at->tab_size, NULL, 0u, false);
                pc_push_rrect(&pc->layer2_rrects, &pc->layer2_rrect_count, &pc->layer2_rrect_cap,
                              (wui_tk_rect2i){ sx, py, ex - sx, lh }, editor_px(view, 2),
                              wui_tk_color_scale_alpha(th->git_deleted, 0.30f));
            }
            float end = batch_removed_text(pc, view, th, at->lang, text, (size_t)len, use, nuse, x0, py,
                                           gl->gutter_w, at->content_right, at->tab_size);
            *max_width = wui_tk_max_i32(*max_width, (int)(end - x0 + 0.5f));
        }
        if (spans != stack_spans) free(spans);
    }
    return used;
}

/* Queues the background, line numbers, sign, and arrow of a decorated row. */
static void batch_row_decor(struct wsap_editor_paint_cache *pc, const wsap_editor_view *view,
                            const wsap_theme *th, const struct wsap_row_info *row,
                            const struct gutter_layout *gl, int py, int lh, int content_right,
                            bool first_wrap)
{
    wui_tk_color fill = {0}, sign_color = {0};
    char sign = 0;
    switch (row->kind) {
    case WSAP_ROW_ADDED:
        fill = wui_tk_color_scale_alpha(th->git_added, 0.13f);
        sign_color = th->git_added;
        sign = '+';
        break;
    case WSAP_ROW_REMOVED:
        fill = wui_tk_color_scale_alpha(th->git_deleted, 0.13f);
        sign_color = th->git_deleted;
        sign = '-';
        break;
    case WSAP_ROW_FILLER: fill = wui_tk_color_scale_alpha(th->fg_muted, 0.07f); break;
    case WSAP_ROW_GAP: fill = th->panel; break;
    case WSAP_ROW_HEADER: fill = th->elevated; break;
    default: break;
    }
    if (fill.a) batch_row_fill(pc, gl, py, lh, content_right, fill);
    if (row->selected) {
        pc_push_rect(&pc->gutter_rects, &pc->gutter_rect_count, &pc->gutter_rect_cap,
                     (wui_tk_rect2i){ gl->mark_x, py, editor_px(view, 2), lh }, th->accent);
    }
    if (!first_wrap) return;
    for (uint32_t i = 0u; view->line_numbers && i < view->decor->columns; i++) {
        if (!row->numbers[i]) continue;
        char num[16];
        size_t len = format_u32_ascii(row->numbers[i], num);
        int right = gl->num_right_x - (int)(view->decor->columns - 1u - i) * gl->column_w;
        float width = measure_segment_px(view, num, len, false, false);
        pc_push_gnum(pc, right - (int)(width + 0.5f), py, wui_tk_max_i32(1, (int)ceilf(width)),
                     th->gutter_fg, false, num, len);
    }
    int center = gl->fold_x + gl->fold_w / 2;
    if (sign) {
        float width = measure_segment_px(view, &sign, 1u, false, false);
        pc_push_gnum(pc, center - (int)(width * 0.5f + 0.5f), py, wui_tk_max_i32(1, (int)ceilf(width)),
                     sign_color, false, &sign, 1u);
    } else if (row->kind == WSAP_ROW_GAP || row->kind == WSAP_ROW_HEADER) {
        pc_push_fold_chev(pc, center, py + lh / 2, row->collapsed, th->fg_muted);
    }
}

static void push_visible_run(struct wsap_editor_paint_cache *pc, int left, int right,
                             float pad, float x, int y, float width, const char *bytes,
                             size_t len, wui_tk_color color, bool italic, bool bold)
{
    int tx = (int)roundf(x);
    if ((float)tx - pad < right && (float)tx + width + pad > left)
        pc_push_text_run(pc, tx, y, wui_tk_max_i32(1, (int)ceilf(width)),
                         bytes, len, color, italic, bold);
}

static void editor_paint(const wui_tk_widget *widget, wui_tk_paint_context *paint)
{
    wsap_editor_view *view = WUI_TK_CONTAINER_OF((wui_tk_widget *)widget,
                                                 wsap_editor_view, widget);
    const wsap_theme *th = view->theme ? view->theme : wsap_theme_at(0);
    wui_tk_rect2i bounds = wui_tk_paint_bounds(paint);
    wui_tk_paint_rect(paint, bounds, th->bg);

    if (!view->doc || bounds.width <= 0 || bounds.height <= 0) {
        return;
    }

    update_metrics(view);
    struct wsap_editor_paint_cache *pcache = ensure_paint_cache(view);
    if (!pcache) {
        return;
    }

    const struct editor_text *txt = editor_document_text(view->doc);
    uint32_t total_lines = editor_text_line_count(txt);
    uint64_t doc_rev = editor_document_revision(view->doc);

    const struct wsap_cursor *pc = wsap_cursors_primary_const(&view->cursors);
    uint64_t head = wsap_editor_view_caret_offset(view);
    bool edited = pcache->primary_line_rev != doc_rev;
    bool moved = pcache->primary_line_head != head;
    if (edited || moved) {
        pcache->primary_line = 0u;
        editor_text_locate(txt, head, &pcache->primary_line, NULL);
        pcache->primary_line_rev = doc_rev;
        pcache->primary_line_head = head;
    }
    uint32_t primary_line = pcache->primary_line;
    enum wsap_lang cur_lang = view->syntax ? wsap_syntax_lang(view->syntax) : WSAP_LANG_PLAIN;
    wsap_editor_view_reparse(view, false);
    if (pcache->structure_rev == UINT64_MAX ||
        pcache->structure_line_count != total_lines) {
        pcache->outline_after = 0;
        pcache->structure_rev = doc_rev;
        pcache->structure_line_count = total_lines;
        view->structure_deferred = false;
    } else if (edited) {
        /* Reuse line numbers during a typing burst. A lexer can still
         * require a full scan to determine the surrounding scopes. */
        view->structure_deferred = true;
        view->structure_due_ms = 0u;
    }

    int cw = view->cell_w > 0 ? view->cell_w : 8;
    int lh = view->line_h > 0 ? view->line_h : 20;
    struct gutter_layout gl = compute_gutter_layout(view);
    view->gutter_w = gl.gutter_w;
    int gw = gl.gutter_w;
    int text_x0 = gl.text_x0;
    int top_pad = view->pad_y;

    wui_tk_paint_push_clip(paint, bounds);

    uint32_t tab_sz = view->tab_size > 0u ? view->tab_size : 4u;
    int mm_w = minimap_width_px(view, bounds.width, bounds.height);
    int content_right = bounds.width - mm_w;
    wui_tk_rect2i content_bounds = { bounds.x, bounds.y, content_right, bounds.height };
    int wrap_w = view->soft_wrap ? editor_wrap_width_px(view, bounds.width) : 0;
    const struct visual_rows *rows = editor_rows(view, top_line(view));
    if (!rows) {
        wui_tk_paint_pop_clip(paint);
        return;
    }
    uint64_t hints_hash = view->soft_wrap ? rows->hints_hash : hash_inlay_hints(view);
    uint64_t width_layout = mix_u64(mix_u64(rows->folds_rev, tab_sz), hints_hash);
    uint64_t wrap_layout = mix_u64(tab_sz, rows->hints_hash);
    struct painted_viewport *vp = &pcache->viewport;
    bool same_top = !edited && vp->top_line == view->scroll_y_lines &&
                    vp->subrow == view->scroll_y_subrow;
    bool reflow = same_top && (vp->text_width != content_right - text_x0 ||
                  vp->height != bounds.height || vp->wrapped != view->soft_wrap ||
                  vp->wrap_layout != wrap_layout || view->cached_max_line_rev == UINT64_MAX);
    bool max_w_cache_valid = view->cached_max_line_rev == doc_rev &&
                             view->cached_max_line_layout == width_layout;
    if (!max_w_cache_valid) {
        view->cached_max_line_w = 0;
        view->cached_max_line_rev = doc_rev;
        view->cached_max_line_layout = width_layout;
    }
    int anchor_subrow = -1;
    if (same_top && vp->wrapped && view->soft_wrap && vp->anchor_byte > 0u) {
        anchor_subrow = vp->subrow;
        if (reflow) {
            struct editor_line li;
            struct line_buffer buffer;
            const char *bytes = read_line(txt, top_line(view), &li, &buffer);
            if (bytes) {
                anchor_subrow = (int)line_byte_to_wrap_subrow(
                    view, top_line(view), bytes, li.length, vp->anchor_byte, wrap_w, tab_sz) +
                    (int)rows_above(view, top_line(view));
                view->scroll_y_subrow = anchor_subrow;
                free(buffer.heap);
            }
        }
    }
    if (reflow && !moved && vp->caret_visible && !view->scroll_peer) {
        struct editor_line li;
        if (editor_text_line(txt, primary_line, &li)) {
            position_caret(view, primary_line, head - li.start, false, true);
        }
    }
    set_scroll_y(view, rows, scroll_position_y(view, rows));
    update_scrollbar_layout(view, bounds, rows);
    if (max_w_cache_valid || view->soft_wrap || view->scroll_x_px < 0) {
        set_scroll_x(view, view->scroll_x_px);
    }

    bool has_lsp_highlights = pc && pc->anchor == pc->head &&
                              view->doc_highlights && view->doc_highlight_count > 0u &&
                              view->doc_highlights_rev == doc_rev &&
                              wsap_editor_view_in_doc_highlight(view, pc->head);
    bool vim_block = editor_block_caret(view);
    bool show_caret = wsap_caret_active(&view->caret, widget) && !view->caret.off;
    uint64_t folds_rev = rows->folds_rev;
    bool has_any_folds = (folds_rev != 0u);
    size_t diag_count = view->diagnostics ? editor_diagnostics_count(view->diagnostics) : 0u;
    float space_w = space_advance_px(view);
    int dot_sz = wui_tk_max_i32(1, editor_px(view, 2));
    int wave_period = editor_px(view, 6);
    wui_tk_color ws_unsel_col = wui_tk_color_scale_alpha(th->whitespace, 0.72f);

    wui_tk_image_ref ws_dot_ref = { 0 };
    /* The strip covers a whole indentation, so only modes that mark all of it use it. */
    bool have_ws_dot_strip = (view->show_whitespaces == WSAP_SHOW_WHITESPACES_ALL ||
                              view->show_whitespaces == WSAP_SHOW_WHITESPACES_BOUNDARY) &&
        ensure_ws_dot_strip(view, dot_sz, space_w, ws_unsel_col, &ws_dot_ref);

    uint64_t batch_key, run_layout;
measure_viewport:
    batch_key = compute_viewport_batch_hash(
        view, pcache, th, bounds, gw, content_right, cw, lh, tab_sz,
        doc_rev, cur_lang, primary_line, folds_rev, diag_count, has_lsp_highlights,
        vim_block, have_ws_dot_strip, ws_dot_ref.gen, hints_hash, &run_layout);

    int vis_max_line_w = 0;
    bool anchor_found = false;
    int anchor_x = text_x0;
    int anchor_y = top_pad;
    wui_tk_rect2i anchor_rect = { 0 };

    if (pcache->batch_valid && pcache->batch_key_hash == batch_key) {
        view->lightbulb_visible = pcache->batch_lightbulb_visible;
        view->lightbulb_rect = pcache->batch_lightbulb_rect;
        view->blame_inline_valid = pcache->batch_blame_inline_valid;
        view->blame_inline_rect = pcache->batch_blame_inline_rect;
        view->blame_inline_line = pcache->batch_blame_inline_line;
        anchor_found = pcache->batch_anchor_found;
        anchor_x = pcache->batch_anchor_x;
        anchor_y = pcache->batch_anchor_y;
        anchor_rect = pcache->batch_anchor_rect;
        vis_max_line_w = pcache->batch_vis_max_line_w;
    } else {
        pc_reset_batches(pcache);

        if (pcache->highlights_block_caret != vim_block) {
            pcache->highlights_block_caret = vim_block;
            pcache->bmatch_valid = false;
            pcache->hl_valid = false;
        }
        uint64_t bmatch_a = 0u, bmatch_b = 0u;
        bool has_bmatch = false;
        bool active_line = shows_active_line(view);
        if (pc && active_line) {
            if (!pcache->bmatch_valid ||
                pcache->bmatch_rev != doc_rev ||
                pcache->bmatch_head != head ||
                pcache->bmatch_lang != cur_lang) {
                pcache->bmatch_has = find_matching_bracket_pair(view, head,
                                                                &pcache->bmatch_a,
                                                                &pcache->bmatch_b);
                pcache->bmatch_rev = doc_rev;
                pcache->bmatch_head = head;
                pcache->bmatch_lang = cur_lang;
                pcache->bmatch_valid = true;
            }
            has_bmatch = pcache->bmatch_has;
            bmatch_a = pcache->bmatch_a;
            bmatch_b = pcache->bmatch_b;
        }

        bool has_hl_word = false;
        const char *hl_word = NULL;
        size_t hl_word_len = 0u;
        uint64_t hl_self_s = 0u, hl_self_e = 0u;
        if (pc && active_line) {
            if (!pcache->hl_valid ||
                pcache->hl_rev != doc_rev ||
                pcache->hl_head != pc->head ||
                pcache->hl_anchor != pc->anchor) {
                pcache->hl_has = find_caret_highlight_word(view, pc, pcache->hl_word,
                                                           &pcache->hl_word_len,
                                                           &pcache->hl_self_s,
                                                           &pcache->hl_self_e);
                pcache->hl_rev = doc_rev;
                pcache->hl_head = pc->head;
                pcache->hl_anchor = pc->anchor;
                pcache->hl_valid = true;
            }
            has_hl_word = pcache->hl_has;
            hl_word = pcache->hl_word;
            hl_word_len = pcache->hl_word_len;
            hl_self_s = pcache->hl_self_s;
            hl_self_e = pcache->hl_self_e;
        }
        /* All equal words match without a server, or if it does not know the word. */
        bool match_all = !view->doc_highlight_client_id ||
            (view->doc_highlight_seen_valid && view->doc_highlight_seen_rev == doc_rev &&
             !view->doc_highlight_due_valid && !view->doc_highlight_req_id && !view->doc_highlights &&
             view->doc_highlight_word_start == hl_self_s && view->doc_highlight_word_end == hl_self_e);

        view->lightbulb_visible = false;
        view->lightbulb_rect = (wui_tk_rect2i){ 0 };
        view->blame_inline_valid = false;
        view->blame_inline_rect = (wui_tk_rect2i){ 0 };

        const bool show_guides = view->indent_guides.enabled &&
            (view->indent_guides.coloring != WSAP_GUIDE_COLORING_DISABLED ||
             view->indent_guides.background_coloring != WSAP_GUIDE_COLORING_DISABLED);
        struct active_guide active_guide = { .first_line = 1u };
        if (show_guides) {
            if (!pcache->active_guide_valid || pcache->active_guide_rev != doc_rev ||
                pcache->active_guide_caret != primary_line || pcache->active_guide_tab != tab_sz) {
                pcache->active_guide = find_active_guide(txt, total_lines, primary_line, tab_sz);
                pcache->active_guide_rev = doc_rev;
                pcache->active_guide_caret = primary_line;
                pcache->active_guide_tab = tab_sz;
                pcache->active_guide_valid = true;
            }
            active_guide = pcache->active_guide;
        }
        wui_tk_color ws_sel_col = wui_tk_color_scale_alpha(th->fg_muted, 0.65f);
        int max_vis_rows = (bounds.height - top_pad) / lh + 2;
        uint32_t line = top_line(view);
        size_t sub_start = ((view->soft_wrap || view->changes) && view->scroll_y_subrow > 0)
            ? (size_t)view->scroll_y_subrow : 0u;
        int vis_row = 0;

        /* The next line that is not blank, for blank lines before it. */
        uint32_t next_nonblank_line = 0u;
        uint32_t next_nonblank_vcol = 0u;

        uint32_t anchor_line = view->popup_has_anchor ? view->popup_anchor_line : primary_line;
        uint64_t anchor_off = view->popup_has_anchor ? view->popup_anchor_off : (pc ? pc->head : 0u);

        float text_x0_f = (float)(text_x0 - view->scroll_x_px);
        float em_pad = ceilf(view->mono.size_px);
        int bp_r = editor_px(view, 4);
        int caret_bar_w = editor_px(view, 2);
        int wave_h = editor_px(view, 3);
        int fold_pad = editor_px(view, 5);
        int fold_inset = editor_px(view, 2);
        int fold_rad = editor_px(view, 3);
        wui_tk_color fold_cand_col = wui_tk_color_scale_alpha(th->fg_muted, 0.58f);
        wui_tk_color bp_hov_col = wui_tk_color_scale_alpha(th->error, 0.42f);
        wui_tk_color bmatch_fill_col = wui_tk_color_scale_alpha(th->fg, 0.14f);
        wui_tk_color hover_hl_col = wui_tk_color_scale_alpha(th->accent, 0.16f);
        bool has_breakpoints = (view->breakpoints.count > 0u);
        bool has_diff_hunks = (view->diff_hunks.count > 0u) && !view->decor;
        const struct wsap_diff_hunk *hot_hunk = view->gutter_hover_change && view->gutter_hover_line >= 0
            ? change_hunk_at(view, (uint32_t)view->gutter_hover_line) : NULL;

        if (!view->decor && line < total_lines) {
            uint64_t stop = (uint64_t)line + max_vis_rows;
            if (has_any_folds) {
                uint64_t last = (uint64_t)visual_row_start(rows, line) + sub_start + max_vis_rows;
                stop = last < rows->total ? (uint64_t)visual_row_line(rows, (uint32_t)last) + 1
                                          : total_lines;
            }
            ensure_view_outline(view, cur_lang, line, stop < total_lines ? (uint32_t)stop : total_lines);
        }
        size_t n_syn_folds = view->decor ? 0 : pcache->fold_start_count;
        size_t syn_fold_idx = 0;

        size_t fold_cand_idx = 0u;
        if (view->fold_candidates && view->fold_candidate_count > 0u) {
            size_t lo = 0u, hi = view->fold_candidate_count;
            while (lo < hi) {
                size_t mid = lo + (hi - lo) / 2u;
                if (view->fold_candidates[mid].start_line < line) lo = mid + 1u;
                else hi = mid;
            }
            fold_cand_idx = lo;
        }

        size_t search_cursor = 0u;
        if (view->search_match_count > 0u && view->search_matches_sorted && line < total_lines) {
            struct editor_line first_li;
            if (editor_text_line(txt, line, &first_li)) {
                uint64_t target = first_li.start > view->search_max_match_len
                    ? first_li.start - view->search_max_match_len
                    : 0u;
                size_t lo = 0u, hi = view->search_match_count;
                while (lo < hi) {
                    size_t mid = lo + (hi - lo) / 2u;
                    if (view->search_matches[mid].start < target) lo = mid + 1u;
                    else hi = mid;
                }
                search_cursor = lo;
            }
        }

        size_t diag_cursor = 0u;
        bool use_sorted_diags = false;
        if (diag_count > 0u) {
            ensure_sorted_diags_cached(pcache, view->diagnostics, diag_count);
            if (pcache->sorted_diag_valid) {
                use_sorted_diags = true;
                if (pcache->sorted_diag_count > 0u && line < total_lines) {
                    struct editor_line first_li;
                    if (editor_text_line(txt, line, &first_li)) {
                        uint64_t target = first_li.start > pcache->sorted_diag_max_len
                            ? first_li.start - pcache->sorted_diag_max_len
                            : 0u;
                        size_t lo = 0u, hi = pcache->sorted_diag_count;
                        while (lo < hi) {
                            size_t mid = lo + (hi - lo) / 2u;
                            if (pcache->sorted_diags[mid].start < target) lo = mid + 1u;
                            else hi = mid;
                        }
                        diag_cursor = lo;
                    }
                }
            }
        }

        struct guide_run guides;
        guides.count = 0u;
        guides.active = active_guide;
        guides.indent_w = (int)((float)tab_sz * space_w + 0.5f);
        guides.left = gw;
        guides.right = content_right;

        struct wsap_tok tok_fallback[256];
        struct wsap_tok rtoks[256];
        struct wsap_inlay_hint raw_hints[WSAP_MAX_LINE_HINTS];
        struct span_inlay_hint span_hints[WSAP_MAX_LINE_HINTS];
        struct wrap_span stack_spans[16];

        /* Selections, brackets, search results, and flashes share the
         * whitespace layer. A single row must own all of its marks. */
        bool simple = !view->soft_wrap && !has_any_folds && !view->changes && !view->decor &&
            !(view->show_inlay_hints && view->inlay_hints.count) &&
            !view->search_match_count && !view->flash_count && !has_bmatch &&
            pc && view->cursors.count == 1 && pc->head == pc->anchor;
        struct editable_row *editable = &pcache->editable;
        uint64_t revision = editor_text_revision(txt);
        bool reuse = simple && pcache->batch_valid &&
            other_rows_unchanged(view, editable, run_layout, primary_line, revision);
        editable->valid = false;
        if (reuse) {
            set_run_counts(pcache, editable->before);
            /* Overwrite the same tail on each edit. Stable runs still
             * refer to the text stored by the last full build. */
            pcache->text_pool_len = editable->pool_end;
            vis_max_line_w = editable->other_width;
        } else {
            editable->other_width = 0;
        }

        while (line < total_lines && vis_row < max_vis_rows) {
            if (has_any_folds && editor_folds_hidden(view->folds, line)) {
                line = visual_row_line(rows, visual_row_start(rows, line));
                sub_start = 0u;
                continue;
            }
            struct editor_line li;
            struct line_buffer buffer;
            const char *bytes = read_line(txt, line, &li, &buffer);
            if (!bytes) {
                break;
            }
            bool printable = li.length > 1024 && view->mono_all_styles_uniform &&
                             printable_line(pcache, txt, line, bytes, (size_t)li.length);
            size_t ntoks = 0u;
            const struct wsap_tok *toks = get_line_tokens_cached(
                view, doc_rev, line, (uint32_t)li.start, (uint32_t)li.length,
                bytes, tok_fallback, &ntoks);
            struct wsap_row_info row = row_info(view, line);
            /* These rows carry Git colors. File rows use the syntax colors. */
            enum wsap_lang row_lang = row.kind > WSAP_ROW_FILLER ? WSAP_LANG_DIFF : cur_lang;
            struct wsap_row_span row_spans[64];
            size_t row_span_count = view->decor
                ? view->decor->spans(view->decor->ud, view, line, row_spans,
                                     sizeof(row_spans) / sizeof(row_spans[0])) : 0u;
            const struct wsap_diff_hunk *hunk = has_diff_hunks ? change_hunk_at(view, line) : NULL;
            uint32_t change = open_change_at(view, line);
            if (change != WSAP_DIFF_NONE && view->changes->file.blocks[change].count[1]) {
                size_t word_count = 0u;
                const struct wsap_diff_span *words = wsap_diff_line_words(&view->changes->file, change, 1,
                                                                          line, &word_count);
                row.kind = WSAP_ROW_ADDED;
                for (; row_span_count < word_count && row_span_count < 64u; row_span_count++)
                    row_spans[row_span_count] = (struct wsap_row_span){ words[row_span_count].start,
                                                                        words[row_span_count].end };
            } else if (change != WSAP_DIFF_NONE) {
                /* The removed rows carry the bar of an open deletion. */
                hunk = NULL;
            }
            uint64_t lead_bytes = 0u;
            bool all_ws = false;
            uint32_t lead_vcol = advance_leading_ws(bytes, li.length, tab_sz, 0u,
                                                    &lead_bytes, &all_ws);
            uint32_t guide_depth = lead_vcol / tab_sz;
            if (all_ws && show_guides) {
                /* A blank line continues the guides of the block that follows. */
                if (line >= next_nonblank_line &&
                    !find_indented_line(txt, total_lines, line, 1, UINT32_MAX, tab_sz,
                                        &next_nonblank_line, &next_nonblank_vcol)) {
                    next_nonblank_line = total_lines;
                    next_nonblank_vcol = 0u;
                }
                guide_depth = next_nonblank_vcol / tab_sz;
            }
            if (row.kind >= WSAP_ROW_FILLER) guide_depth = 0u;
            uint64_t trailing = li.length;
            if (view->show_whitespaces == WSAP_SHOW_WHITESPACES_TRAILING) {
                while (trailing > 0u &&
                       (bytes[trailing - 1u] == ' ' || bytes[trailing - 1u] == '\t')) trailing--;
            }

            uint32_t fold_end = 0u;
            bool is_collapsed_fold = has_any_folds && editor_folds_starting(view->folds, line, &fold_end);
            while (syn_fold_idx < n_syn_folds && pcache->fold_starts[syn_fold_idx] < line)
                ++syn_fold_idx;
            bool has_syn_fold = syn_fold_idx < n_syn_folds &&
                                pcache->fold_starts[syn_fold_idx] == line;
            while (fold_cand_idx < view->fold_candidate_count &&
                   view->fold_candidates[fold_cand_idx].start_line < line) {
                fold_cand_idx++;
            }
            bool has_lsp_fold = (fold_cand_idx < view->fold_candidate_count &&
                                 view->fold_candidates[fold_cand_idx].start_line == line &&
                                 view->fold_candidates[fold_cand_idx].end_line > line);
            bool has_cand_fold = !is_collapsed_fold && (has_lsp_fold || has_syn_fold);

            struct wrap_span *spans = stack_spans;
            size_t nspans = compute_line_wrap_spans_alloc(
                view, line, bytes, li.length, wrap_w, tab_sz, stack_spans, 16u, &spans);
            uint32_t above = rows_above(view, line);
            if (sub_start < above) {
                if (vis_row == 0) pcache->first_byte = 0u;
                vis_row += batch_removed_rows(pcache, view, th, &gl, &(struct removed_rows){
                    .block = change, .first = (uint32_t)sub_start, .max_rows = max_vis_rows - vis_row,
                    .y = top_pad + vis_row * lh, .content_right = content_right, .wrap_w = wrap_w,
                    .tab_size = tab_sz, .lang = cur_lang,
                    .hot = hot_hunk && hot_hunk->start_line == line,
                    .guides = show_guides ? &guides : NULL, .line = line, .depth = guide_depth,
                }, &vis_max_line_w);
                sub_start = 0u;
            } else {
                sub_start -= above;
            }
            if (sub_start >= nspans) {
                sub_start = nspans > 0u ? nspans - 1u : 0u;
            }

            for (size_t si = sub_start; si < nspans && vis_row < max_vis_rows; si++) {
                bool is_first_wrap = (si == 0u);
                bool is_last_wrap = (si + 1u == nspans);
                uint64_t span_s = spans[si].byte_start;
                uint64_t span_e = spans[si].byte_end;
                if (vis_row == 0) pcache->first_byte = span_s;
                const char *rbytes = bytes + span_s;
                uint64_t rlen = span_e - span_s;
                uint64_t r_start = li.start + span_s;
                uint64_t r_end = li.start + span_e;
                uint64_t r_lead = is_first_wrap ? (lead_bytes < rlen ? lead_bytes : rlen) : 0u;
                const struct wsap_tok *use_toks = toks;
                size_t use_ntoks = ntoks;
                if (view->soft_wrap && nspans > 1u) {
                    use_ntoks = slice_tokens_for_span(toks, ntoks, span_s, span_e,
                                                      rtoks, sizeof(rtoks) / sizeof(rtoks[0]));
                    use_toks = rtoks;
                }
                size_t nsh = collect_span_inlay_hints(view, line, span_s, span_e, is_last_wrap,
                                                      raw_hints, span_hints);
                float col0_hint_adv = (nsh > 0u && span_hints[0].rel_byte == 0u)
                    ? inlay_advance_at(span_hints, nsh, 0u, true)
                    : 0.0f;
                int py = top_pad + vis_row * lh;

                if (view->decor) {
                    batch_row_decor(pcache, view, th, &row, &gl, py, lh, content_right, is_first_wrap);
                } else if (row.kind == WSAP_ROW_ADDED) {
                    batch_row_fill(pcache, &gl, py, lh, content_right, wui_tk_color_scale_alpha(th->git_added, 0.13f));
                }
                if (hunk) {
                    batch_change_bar(pcache, view, &gl, py, lh, diff_color(th, hunk->kind), hunk == hot_hunk);
                }
                if (row_span_count) {
                    for (size_t di = 0u; di < row_span_count; di++) {
                        if (row_spans[di].end <= span_s || row_spans[di].start >= span_e) continue;
                        uint64_t cs = row_spans[di].start > span_s ? row_spans[di].start - span_s : 0u;
                        uint64_t ce = row_spans[di].end < span_e ? row_spans[di].end - span_s : rlen;
                        int sx = text_x0 - view->scroll_x_px +
                                 line_byte_to_x_px_h(view, rbytes, rlen, use_toks, use_ntoks,
                                                     cs, tab_sz, span_hints, nsh, true);
                        int ex = text_x0 - view->scroll_x_px +
                                 line_byte_to_x_px_h(view, rbytes, rlen, use_toks, use_ntoks,
                                                     ce, tab_sz, span_hints, nsh, false);
                        wui_tk_color color = row.kind == WSAP_ROW_REMOVED ? th->git_deleted : th->git_added;
                        pc_push_rrect(&pcache->layer2_rrects, &pcache->layer2_rrect_count,
                                      &pcache->layer2_rrect_cap, (wui_tk_rect2i){ sx, py, ex - sx, lh },
                                      editor_px(view, 2), wui_tk_color_scale_alpha(color, 0.30f));
                    }
                }

                /* The tint of a changed line says more than the caret line does. */
                bool tinted = row.kind == WSAP_ROW_ADDED || row.kind == WSAP_ROW_REMOVED;
                bool stopped = view->debug_line && line + 1u == view->debug_line;
                if (stopped || (line == primary_line && active_line && !tinted)) {
                    pc_push_rect(&pcache->layer1_rects, &pcache->layer1_rect_count,
                                 &pcache->layer1_rect_cap,
                                 (wui_tk_rect2i){ gw + 1, py, content_right - gw - 1, lh },
                                 stopped ? wui_tk_color_scale_alpha(th->warning, 0.19f) : th->line_active);
                }

                if (is_first_wrap) {
                    const struct wsap_breakpoint *bp = has_breakpoints
                        ? wsap_breakpoints_find(&view->breakpoints, line)
                        : NULL;
                    bool hov_bp = !bp && !view->gutter_hover_change && (int)line == view->gutter_hover_line;
                    if (bp) {
                        wui_tk_color bc = !bp->enabled ? th->fg_muted :
                                          bp->log_message[0] ? th->accent : th->error;
                        wui_tk_vec2i center = { gl.bp_cx, py + lh / 2 };
                        pc_push_circle(pcache, center, bp_r, bc);
                        if (bp->condition[0] && bp_r > 1)
                            pc_push_circle(pcache, center, bp_r / 2, th->warning);
                    } else if (hov_bp) {
                        pc_push_circle(pcache, (wui_tk_vec2i){ gl.bp_cx, py + lh / 2 }, bp_r, bp_hov_col);
                    }

                    if (view->line_numbers != 0u && !view->decor) {
                        char num[16];
                        uint32_t display_num = line + 1u;
                        if (view->line_numbers == 2u && line != primary_line) {
                            display_num = line > primary_line ? line - primary_line : primary_line - line;
                        }
                        size_t nn = format_u32_ascii(display_num, num);
                        bool is_primary = (line == primary_line);
                        wui_tk_color lc = row.kind == WSAP_ROW_ADDED ? th->git_added
                            : is_primary ? th->gutter_active_fg : th->gutter_fg;
                        float num_w = measure_segment_px(view, num, nn, is_primary, false);
                        int nx = gl.num_right_x - (int)(num_w + 0.5f);
                        if (nx < gl.num_left_x) nx = gl.num_left_x;
                        pc_push_gnum(pcache, nx, py, wui_tk_max_i32(1, (int)ceilf(num_w)),
                                     lc, is_primary, num, nn);
                    }

                    if (is_collapsed_fold) {
                        pc_push_fold_chev(pcache, gl.fold_x + gl.fold_w / 2, py + lh / 2,
                                          true, th->fg_muted);
                    } else if (has_cand_fold) {
                        pc_push_fold_chev(pcache, gl.fold_x + gl.fold_w / 2, py + lh / 2,
                                          false, fold_cand_col);
                    }

                    if (line == primary_line &&
                        (view->has_code_actions ||
                         (diag_count > 0u && line_has_diagnostic(view, li.start, li.end)))) {
                        int offset = editor_px(view, 6);
                        int bx = gl.bp_cx + ((bp || hov_bp) ? offset : -offset);
                        view->lightbulb_rect = (wui_tk_rect2i){ bx, py + 1, editor_px(view, 13), lh - 2 };
                        view->lightbulb_visible = true;
                    }
                }

                /* Text on a continuation row starts at column 0, where a guide would cross it. */
                extend_guides(pcache, view, th, &guides, line,
                              show_guides && is_first_wrap ? guide_depth : 0u,
                              text_x0_f + col0_hint_adv, (float)tab_sz * space_w, py, lh);

                if (line == anchor_line && !view->blame_popup_active &&
                    anchor_off >= r_start && (is_last_wrap ? anchor_off <= r_end : anchor_off < r_end)) {
                    uint64_t acol = anchor_off - r_start;
                    anchor_x = text_x0 - view->scroll_x_px +
                               line_byte_to_x_px_h(view, rbytes, rlen, use_toks, use_ntoks,
                                                   acol, tab_sz, span_hints, nsh, acol < rlen);
                    anchor_y = py;
                    anchor_found = true;
                    anchor_rect = (wui_tk_rect2i){ anchor_x, py, cw * 4, lh };
                    if (view->popup_hl_end > view->popup_hl_start &&
                        view->popup_hl_end > r_start && view->popup_hl_start < r_end) {
                        uint64_t hs = view->popup_hl_start > r_start ? view->popup_hl_start - r_start : 0u;
                        uint64_t he = view->popup_hl_end < r_end ? view->popup_hl_end - r_start : rlen;
                        int ax0 = text_x0 - view->scroll_x_px +
                                  line_byte_to_x_px_h(view, rbytes, rlen, use_toks, use_ntoks,
                                                      hs, tab_sz, span_hints, nsh, true);
                        int ax1 = text_x0 - view->scroll_x_px +
                                  line_byte_to_x_px_h(view, rbytes, rlen, use_toks, use_ntoks,
                                                      he, tab_sz, span_hints, nsh, false);
                        anchor_rect = (wui_tk_rect2i){ ax0, py, ax1 - ax0 > 4 ? ax1 - ax0 : 4, lh };
                    }
                }

                if (view->popup_visible && view->popup_is_hover &&
                    view->popup_hl_end > view->popup_hl_start &&
                    view->popup_hl_end > r_start && view->popup_hl_start < r_end) {
                    uint64_t cs = view->popup_hl_start > r_start ? view->popup_hl_start - r_start : 0u;
                    uint64_t ce = view->popup_hl_end < r_end ? view->popup_hl_end - r_start : rlen;
                    int hx = text_x0 - view->scroll_x_px +
                             line_byte_to_x_px_h(view, rbytes, rlen, use_toks, use_ntoks,
                                                 cs, tab_sz, span_hints, nsh, true);
                    int ex = text_x0 - view->scroll_x_px +
                             line_byte_to_x_px_h(view, rbytes, rlen, use_toks, use_ntoks,
                                                 ce, tab_sz, span_hints, nsh, false);
                    pc_push_rrect(&pcache->layer2_rrects, &pcache->layer2_rrect_count,
                                  &pcache->layer2_rrect_cap,
                                  (wui_tk_rect2i){ hx - 1, py + 1, (ex - hx > 2 ? ex - hx : 2) + 2, lh - 2 },
                                  3, hover_hl_col);
                }

                if (has_lsp_highlights) {
                    batch_lsp_doc_highlights_for_span(pcache, view, th, rbytes, rlen, use_toks,
                                                      use_ntoks, r_start, hl_self_s, hl_self_e,
                                                      text_x0, py, lh, tab_sz, span_hints, nsh);
                }
                if (has_hl_word && hl_word_len > 0u) {
                    batch_doc_highlights_for_span(pcache, view, th, rbytes, rlen, printable,
                                                  use_toks, use_ntoks, r_start, hl_word, hl_word_len, hl_self_s, hl_self_e,
                                                  match_all, has_lsp_highlights, text_x0, py, lh, tab_sz, span_hints, nsh);
                }

                if (view->flash_count && view->flash_revision == doc_rev) {
                    batch_flashes_for_span(pcache, view, th, rbytes, rlen, use_toks, use_ntoks,
                                           r_start, text_x0, py, lh, tab_sz, span_hints, nsh);
                }

                if (view->search_match_count > 0u) {
                    if (view->search_matches_sorted) {
                        while (search_cursor < view->search_match_count &&
                               view->search_matches[search_cursor].end <= r_start) {
                            search_cursor++;
                        }
                        for (size_t mi = search_cursor; mi < view->search_match_count; mi++) {
                            uint64_t ms = view->search_matches[mi].start;
                            uint64_t me = view->search_matches[mi].end;
                            if (ms >= r_end) break;
                            if (me <= r_start) continue;
                            uint64_t cs = ms > r_start ? ms - r_start : 0u;
                            uint64_t ce = me < r_end ? me - r_start : rlen;
                            int sx = text_x0 - view->scroll_x_px +
                                     line_byte_to_x_px_h(view, rbytes, rlen, use_toks, use_ntoks,
                                                         cs, tab_sz, span_hints, nsh, true);
                            int ex = text_x0 - view->scroll_x_px +
                                     line_byte_to_x_px_h(view, rbytes, rlen, use_toks, use_ntoks,
                                                         ce, tab_sz, span_hints, nsh, false);
                            wui_tk_color mc = (mi == view->search_active_index)
                                ? th->find_active : th->find_match;
                            pc_push_rect(&pcache->layer3_rects, &pcache->layer3_rect_count,
                                         &pcache->layer3_rect_cap,
                                         (wui_tk_rect2i){ sx, py + 1, ex - sx > 2 ? ex - sx : 2, lh - 2 }, mc);
                        }
                    } else {
                        for (size_t mi = 0u; mi < view->search_match_count; mi++) {
                            uint64_t ms = view->search_matches[mi].start;
                            uint64_t me = view->search_matches[mi].end;
                            if (me <= r_start || ms >= r_end) continue;
                            uint64_t cs = ms > r_start ? ms - r_start : 0u;
                            uint64_t ce = me < r_end ? me - r_start : rlen;
                            int sx = text_x0 - view->scroll_x_px +
                                     line_byte_to_x_px_h(view, rbytes, rlen, use_toks, use_ntoks,
                                                         cs, tab_sz, span_hints, nsh, true);
                            int ex = text_x0 - view->scroll_x_px +
                                     line_byte_to_x_px_h(view, rbytes, rlen, use_toks, use_ntoks,
                                                         ce, tab_sz, span_hints, nsh, false);
                            wui_tk_color mc = (mi == view->search_active_index)
                                ? th->find_active : th->find_match;
                            pc_push_rect(&pcache->layer3_rects, &pcache->layer3_rect_count,
                                         &pcache->layer3_rect_cap,
                                         (wui_tk_rect2i){ sx, py + 1, ex - sx > 2 ? ex - sx : 2, lh - 2 }, mc);
                        }
                    }
                }

                struct line_sel_span line_sels[16];
                size_t line_sel_count = 0u;
                bool line_sel_overflow = false;
                for (size_t ci = 0u; ci < view->cursors.count; ci++) {
                    struct wsap_cursor c = view->cursors.items[ci];
                    uint64_t s = wsap_cursor_start(c);
                    uint64_t e = wsap_cursor_end(c);
                    if (s == e || e <= r_start || s >= (is_last_wrap ? li.end : r_end)) {
                        continue;
                    }
                    uint64_t cs = s > r_start ? s - r_start : 0u;
                    uint64_t ce = e < r_end ? e - r_start : rlen;
                    if (ce > cs) {
                        if (line_sel_count < sizeof(line_sels) / sizeof(line_sels[0])) {
                            line_sels[line_sel_count++] = (struct line_sel_span){ cs, ce };
                        } else {
                            line_sel_overflow = true;
                        }
                    }
                    int sx = text_x0 - view->scroll_x_px +
                             line_byte_to_x_px_h(view, rbytes, rlen, use_toks, use_ntoks,
                                                 cs, tab_sz, span_hints, nsh, true);
                    int ex = text_x0 - view->scroll_x_px +
                             line_byte_to_x_px_h(view, rbytes, rlen, use_toks, use_ntoks,
                                                 ce, tab_sz, span_hints, nsh, false);
                    if (is_last_wrap && e > li.start + li.length && ex <= sx) {
                        ex = sx + cw;
                    }
                    pc_push_rect(&pcache->layer3_rects, &pcache->layer3_rect_count,
                                 &pcache->layer3_rect_cap,
                                 (wui_tk_rect2i){ sx, py, ex - sx > 2 ? ex - sx : 2, lh },
                                 th->selection);
                }

                if (has_bmatch) {
                    uint64_t pairs[2] = { bmatch_a, bmatch_b };
                    for (int bi = 0; bi < 2; bi++) {
                        if (pairs[bi] >= r_start && pairs[bi] < r_end) {
                            uint64_t bc = pairs[bi] - r_start;
                            int bx0 = text_x0 - view->scroll_x_px +
                                      line_byte_to_x_px_h(view, rbytes, rlen, use_toks, use_ntoks,
                                                          bc, tab_sz, span_hints, nsh, true);
                            int bx1 = text_x0 - view->scroll_x_px +
                                      line_byte_to_x_px_h(view, rbytes, rlen, use_toks, use_ntoks,
                                                          bc + 1u, tab_sz, span_hints, nsh, false);
                            int bw = bx1 > bx0 ? bx1 - bx0 : cw;
                            wui_tk_rect2i br = { bx0, py, bw, lh };
                            pc_push_rect(&pcache->layer3_rects, &pcache->layer3_rect_count,
                                         &pcache->layer3_rect_cap, br, bmatch_fill_col);
                        }
                    }
                }

                size_t first_row_run = pcache->layer6_run_count;
                if (reuse && line != primary_line) goto row_overlays;
                if (simple && !reuse && line == primary_line) editable->before = run_counts(pcache);

                const struct ws_row ws_row = {
                    .mode = view->show_whitespaces, .line = bytes, .len = li.length,
                    .start = span_s, .trailing = trailing,
                    .has_selection = line_sel_count > 0u || line_sel_overflow,
                };
                uint64_t handled_lead_spaces = 0u;
                if (have_ws_dot_strip && r_lead >= 2u && col0_hint_adv == 0.0f &&
                    line_sel_count == 0u && !line_sel_overflow) {
                    uint64_t lead_sp = 0u;
                    while (lead_sp < r_lead && rbytes[lead_sp] == ' ') {
                        lead_sp++;
                    }
                    if (lead_sp >= 2u) {
                        int n_strip = lead_sp <= (uint64_t)view->ws_dot_max_cols
                            ? (int)lead_sp
                            : view->ws_dot_max_cols;
                        int last_dx = (int)((float)(n_strip - 1) * space_w +
                                            (space_w - (float)dot_sz) * 0.5f + 0.5f);
                        int strip_w = last_dx + dot_sz;
                        if (strip_w > view->ws_dot_tex_w) strip_w = view->ws_dot_tex_w;
                        int dst_x = text_x0 - view->scroll_x_px;
                        int dst_y = py + (lh - dot_sz) / 2;
                        int clip_x0 = dst_x < gw + 1 ? gw + 1 : dst_x;
                        int clip_x1 = dst_x + strip_w > content_right ? content_right : dst_x + strip_w;
                        if (clip_x1 > clip_x0) {
                            pc_push_ws_strip(pcache,
                                             (wui_tk_rect2i){ clip_x0, dst_y, clip_x1 - clip_x0, dot_sz },
                                             (wui_tk_rect2i){ clip_x0 - dst_x, 0, clip_x1 - clip_x0, dot_sz });
                        }
                        handled_lead_spaces = (uint64_t)n_strip;
                    }
                }

                size_t pos_b = 0u;
                size_t ti = 0u;
                size_t shi = 0u;
                uint32_t vcol = 0u;
                float cur_x = text_x0_f;

                bool run_open = false;
                float run_x = 0.0f;
                size_t run_start_b = 0u;
                size_t run_end_b = 0u;
                float run_adv = 0.0f;
                wui_tk_color run_col = { 0 };
                bool run_italic = false;
                bool run_bold = false;

                while (pos_b < rlen) {
                    while (shi < nsh && span_hints[shi].rel_byte <= pos_b) {
                        if (run_open) {
                            push_visible_run(pcache, gw, content_right, em_pad, run_x, py, run_adv,
                                             rbytes + run_start_b, run_end_b - run_start_b,
                                             run_col, run_italic, run_bold);
                            run_open = false;
                        }
                        batch_inlay_hint_pill(pcache, view, th, cur_x, py, lh,
                                              gw, content_right, &span_hints[shi]);
                        cur_x += span_hints[shi].total_adv;
                        shi++;
                    }
                    while (ti < use_ntoks && use_toks[ti].start + use_toks[ti].len <= pos_b) {
                        ti++;
                    }
                    uint8_t tkind = WSAP_TOK_DEFAULT;
                    size_t run_end = (size_t)rlen;
                    if (ti < use_ntoks) {
                        if (pos_b < use_toks[ti].start) {
                            run_end = use_toks[ti].start;
                        } else {
                            tkind = use_toks[ti].kind < 20u ? use_toks[ti].kind : 0u;
                            run_end = use_toks[ti].start + use_toks[ti].len;
                            if (run_end > (size_t)rlen) run_end = (size_t)rlen;
                        }
                    }
                    if (shi < nsh && span_hints[shi].rel_byte < run_end) {
                        run_end = (size_t)span_hints[shi].rel_byte;
                    }
                    size_t seg_start = pos_b;
                    while (seg_start < run_end) {
                        if (rbytes[seg_start] == '\t') {
                            if (run_open) {
                                push_visible_run(pcache, gw, content_right, em_pad, run_x, py, run_adv,
                                                 rbytes + run_start_b, run_end_b - run_start_b,
                                                 run_col, run_italic, run_bold);
                                run_open = false;
                            }
                            uint32_t adv = tab_sz - (vcol % tab_sz);
                            float tab_w = (float)adv * space_w;
                            bool sel = ws_row.has_selection &&
                                       is_line_byte_selected(view, r_start, (uint64_t)seg_start,
                                                             line_sels, line_sel_count,
                                                             line_sel_overflow);
                            if (ws_marker_visible(&ws_row, seg_start, sel)) {
                                batch_tab_arrow(pcache, view, dot_sz, cur_x, tab_w, py, lh,
                                                gw, content_right, sel ? ws_sel_col : ws_unsel_col);
                            }
                            vcol += adv;
                            cur_x += tab_w;
                            seg_start++;
                            continue;
                        }
                        size_t seg_end = printable ? run_end :
                            seg_start + segment_length(rbytes + seg_start, run_end - seg_start,
                                                       view->mono_all_styles_uniform);
                        wui_tk_color tc = token_color(th, row_lang, tkind);
                        if (row.kind == WSAP_ROW_GAP || row.kind == WSAP_ROW_NOTE) tc = th->gutter_fg;
                        bool italic = (tkind == WSAP_TOK_COMMENT || tkind == WSAP_TOK_EMPHASIS);
                        bool bold = (tkind == WSAP_TOK_HEADING);

                        size_t draw_s = seg_start, draw_e = seg_end;
                        bool ascii = printable || is_printable_ascii_run(rbytes + seg_start, seg_end - seg_start);
                        bool clip = seg_end - seg_start > 1024 && ascii && view->mono_all_styles_uniform;
                        float draw_x = cur_x;
                        if (clip) {
                            size_t first, after;
                            visible_columns(cur_x, space_w, gw, content_right,
                                            seg_end - seg_start, &first, &after);
                            draw_s = seg_start + first;
                            draw_e = seg_start + after;
                            draw_x += (float)first * space_w;
                        }
                        batch_segment_space_markers(pcache, view, &ws_row, dot_sz, draw_s, draw_e,
                                                    handled_lead_spaces,
                                                    line_sels, line_sel_count, line_sel_overflow,
                                                    r_start, draw_x, space_w, py, lh, gw, content_right,
                                                    bold, italic, ws_unsel_col, ws_sel_col);

                        size_t vis_s = draw_s;
                        while (vis_s < draw_e && rbytes[vis_s] == ' ') vis_s++;
                        size_t vis_e = draw_e;
                        while (vis_e > vis_s && rbytes[vis_e - 1u] == ' ') vis_e--;

                        if (vis_s == vis_e) {
                            cur_x += (float)(seg_end - seg_start) * space_w;
                            vcol += (uint32_t)(seg_end - seg_start);
                        } else {
                            int sidx = (bold ? 1 : 0) | (italic ? 2 : 0);
                            float lead_adv = (float)(vis_s - seg_start) * space_w;
                            float vis_adv = ascii && view->mono_ascii_uniform[sidx]
                                ? (float)(vis_e - vis_s) * view->mono_ascii_adv_px[sidx]
                                : measure_segment_px(view, rbytes + vis_s, vis_e - vis_s, bold, italic);
                            float trail_adv = (float)(seg_end - vis_e) * space_w;
                            bool can_merge = run_open &&
                                             wui_tk_color_eq(run_col, tc) &&
                                             run_italic == italic && run_bold == bold &&
                                             view->mono_ascii_uniform[sidx] &&
                                             (vis_e - run_start_b) <= 128u &&
                                             is_printable_ascii_run(rbytes + run_start_b,
                                                                    vis_e - run_start_b);
                            if (can_merge) {
                                run_end_b = vis_e;
                                run_adv = (float)(run_end_b - run_start_b) *
                                          view->mono_ascii_adv_px[sidx];
                            } else {
                                if (run_open) {
                                    push_visible_run(pcache, gw, content_right, em_pad, run_x, py, run_adv,
                                                     rbytes + run_start_b, run_end_b - run_start_b,
                                                     run_col, run_italic, run_bold);
                                }
                                run_open = true;
                                run_x = cur_x + lead_adv;
                                run_start_b = vis_s;
                                run_end_b = vis_e;
                                run_adv = vis_adv;
                                run_col = tc;
                                run_italic = italic;
                                run_bold = bold;
                            }
                            cur_x += clip ? (float)(seg_end - seg_start) * space_w
                                          : lead_adv + vis_adv + trail_adv;
                            if (ascii) {
                                vcol += (uint32_t)(seg_end - seg_start);
                            } else {
                                vcol += byte_col_to_visual_col(rbytes + seg_start, seg_end - seg_start,
                                                               seg_end - seg_start, tab_sz);
                            }
                        }
                        seg_start = seg_end;
                    }
                    pos_b = run_end;
                }
                if (run_open) {
                    push_visible_run(pcache, gw, content_right, em_pad, run_x, py, run_adv,
                                     rbytes + run_start_b, run_end_b - run_start_b,
                                     run_col, run_italic, run_bold);
                    run_open = false;
                }
                while (shi < nsh) {
                    batch_inlay_hint_pill(pcache, view, th, cur_x, py, lh,
                                          gw, content_right, &span_hints[shi]);
                    cur_x += span_hints[shi].total_adv;
                    shi++;
                }

                float line_end_x = cur_x;
                if (is_last_wrap && is_collapsed_fold) {
                    int fx = (int)(cur_x + space_w + 0.5f);
                    float dots_w = measure_segment_px(view, "...", 3u, false, false);
                    int width = (int)(dots_w + 0.5f) + 2 * fold_pad;
                    pc_push_rrect(&pcache->layer5b_rrects, &pcache->layer5b_rrect_count,
                                  &pcache->layer5b_rrect_cap,
                                  (wui_tk_rect2i){ fx, py + fold_inset, width, lh - 2 * fold_inset },
                                  fold_rad, th->elevated);
                    pc_push_text_run(pcache, fx + fold_pad, py, wui_tk_max_i32(1, (int)ceilf(dots_w)),
                                     "...", 3u, th->fg_muted, false, false);
                    line_end_x = (float)(fx + width);
                }

                if (!view->soft_wrap) {
                    int line_content_w = (int)(line_end_x - text_x0_f + 0.5f);
                    if (line_content_w > vis_max_line_w) {
                        vis_max_line_w = line_content_w;
                    }
                    if (simple && line != primary_line && line_content_w > editable->other_width)
                        editable->other_width = line_content_w;
                }
                if (is_last_wrap && view->inline_blame_enabled && line == primary_line) {
                    const struct wsap_blame_line *bl = current_blame(view, line);
                    if (bl) {
                        char blame_buf[200];
                        size_t blen = format_inline_blame(bl, blame_buf, sizeof(blame_buf));
                        if (blen > 0u) {
                            int bx = (int)(line_end_x + editor_px(view, 36) + 0.5f);
                            if (bx < content_right) {
                                bool hot_blame = view->blame_hover_pending ||
                                                 (view->blame_popup_active && view->popup_visible);
                                float blame_w = measure_segment_px(view, blame_buf, blen, false, true);
                                wui_tk_color color = wui_tk_color_scale_alpha(
                                    th->fg_muted, hot_blame ? 0.88f : 0.62f);
                                pc_push_text_run(pcache, bx, py, wui_tk_max_i32(1, (int)ceilf(blame_w)),
                                                 blame_buf, blen, color, true, false);
                                int bw = (int)(blame_w + 0.5f);
                                int vis_bw = content_right - bx;
                                if (bw < vis_bw) vis_bw = bw;
                                if (vis_bw > 0) {
                                    view->blame_inline_rect = (wui_tk_rect2i){ bx, py, vis_bw, lh };
                                    view->blame_inline_line = line;
                                    view->blame_inline_valid = true;
                                    if (view->blame_popup_active && line == anchor_line) {
                                        anchor_x = bx;
                                        anchor_y = py;
                                        anchor_rect = view->blame_inline_rect;
                                        anchor_found = true;
                                    }
                                }
                            }
                        }
                    }
                }

                if (simple && line == primary_line) {
                    if (!reuse) editable->through = run_counts(pcache);
                    editable->valid = !reuse || fits_row(editable, run_counts(pcache));
                }

row_overlays:
                if (diag_count > 0u) {
                    uint64_t row_end = is_last_wrap ? li.end : r_end;
                    if (use_sorted_diags) {
                        while (diag_cursor < pcache->sorted_diag_count &&
                               pcache->sorted_diags[diag_cursor].end <= r_start) {
                            diag_cursor++;
                        }
                        for (size_t di = diag_cursor; di < pcache->sorted_diag_count; di++) {
                            uint64_t ds = pcache->sorted_diags[di].start;
                            uint64_t de = pcache->sorted_diags[di].end;
                            if (ds >= row_end) {
                                break;
                            }
                            if (de <= r_start) {
                                continue;
                            }
                            uint64_t cs = ds > r_start ? ds - r_start : 0u;
                            uint64_t ce = de < r_end ? de - r_start : rlen;
                            int ux = text_x0 - view->scroll_x_px +
                                     line_byte_to_x_px_h(view, rbytes, rlen, use_toks, use_ntoks,
                                                         cs, tab_sz, span_hints, nsh, true);
                            int ex = text_x0 - view->scroll_x_px +
                                     line_byte_to_x_px_h(view, rbytes, rlen, use_toks, use_ntoks,
                                                         ce, tab_sz, span_hints, nsh, false);
                            enum editor_severity sev = pcache->sorted_diags[di].severity;
                            wui_tk_color dc = sev == EDITOR_SEVERITY_ERROR ? th->error
                                            : sev == EDITOR_SEVERITY_WARNING ? th->warning
                                            : sev == EDITOR_SEVERITY_INFO ? th->info
                                            : th->hint;
                            pc_push_rect(&pcache->layer7_waves, &pcache->layer7_wave_count,
                                         &pcache->layer7_wave_cap,
                                         (wui_tk_rect2i){ ux, py + lh - wave_h,
                                                          wui_tk_max_i32(ex - ux, wave_period), wave_h },
                                         dc);
                        }
                    } else {
                        for (size_t di = 0u; di < diag_count; di++) {
                            struct editor_diagnostic diag;
                            if (!editor_diagnostics_get(view->diagnostics, di, &diag)) {
                                continue;
                            }
                            uint64_t ds = diag.range.start;
                            uint64_t de = ds + (diag.range.length > 0u ? diag.range.length : 1u);
                            if (de <= r_start || ds >= row_end) {
                                continue;
                            }
                            uint64_t cs = ds > r_start ? ds - r_start : 0u;
                            uint64_t ce = de < r_end ? de - r_start : rlen;
                            int ux = text_x0 - view->scroll_x_px +
                                     line_byte_to_x_px_h(view, rbytes, rlen, use_toks, use_ntoks,
                                                         cs, tab_sz, span_hints, nsh, true);
                            int ex = text_x0 - view->scroll_x_px +
                                     line_byte_to_x_px_h(view, rbytes, rlen, use_toks, use_ntoks,
                                                         ce, tab_sz, span_hints, nsh, false);
                            wui_tk_color dc = diag.severity == EDITOR_SEVERITY_ERROR ? th->error
                                            : diag.severity == EDITOR_SEVERITY_WARNING ? th->warning
                                            : diag.severity == EDITOR_SEVERITY_INFO ? th->info
                                            : th->hint;
                            pc_push_rect(&pcache->layer7_waves, &pcache->layer7_wave_count,
                                         &pcache->layer7_wave_cap,
                                         (wui_tk_rect2i){ ux, py + lh - wave_h,
                                                          wui_tk_max_i32(ex - ux, wave_period), wave_h },
                                         dc);
                        }
                    }
                }

                if (view->ctrl_link_active && view->ctrl_link_end > view->ctrl_link_start &&
                    line == view->ctrl_link_line &&
                    view->ctrl_link_end > r_start && view->ctrl_link_start < r_end) {
                    uint64_t cs = view->ctrl_link_start > r_start ? view->ctrl_link_start - r_start : 0u;
                    uint64_t ce = view->ctrl_link_end < r_end ? view->ctrl_link_end - r_start : rlen;
                    int ux = text_x0 - view->scroll_x_px +
                             line_byte_to_x_px_h(view, rbytes, rlen, use_toks, use_ntoks,
                                                 cs, tab_sz, span_hints, nsh, true);
                    int ex = text_x0 - view->scroll_x_px +
                             line_byte_to_x_px_h(view, rbytes, rlen, use_toks, use_ntoks,
                                                 ce, tab_sz, span_hints, nsh, false);
                    pc_push_rect(&pcache->layer7_rects, &pcache->layer7_rect_count,
                                 &pcache->layer7_rect_cap,
                                 (wui_tk_rect2i){ ux, py + lh - 2, ex - ux > 2 ? ex - ux : 2, 1 },
                                 th->accent);
                }

                for (size_t ci = 0u; ci < view->cursors.count; ci++) {
                    const struct wsap_cursor *cursor = &view->cursors.items[ci];
                    uint64_t off = cursor == pc ? head : cursor->head;
                    if (cursor != pc && vim_block && off >= r_start && off <= li.end)
                        off = wsap_vim_selection_caret(txt, cursor);
                    if (off < r_start || (is_last_wrap ? off > r_end : off >= r_end)) {
                        continue;
                    }
                    uint64_t hcol = off - r_start;
                    int cx = text_x0 - view->scroll_x_px +
                             line_byte_to_x_px_h(view, rbytes, rlen, use_toks, use_ntoks, hcol, tab_sz, span_hints,
                                                 hints_before_caret(span_hints, nsh, hcol, hcol >= rlen, vim_block),
                                                 true);
                    struct pc_caret_op caret = { { cx, py + 1, caret_bar_w, lh - 2 }, SIZE_MAX };
                    if (vim_block) {
                        int bw = cw;
                        if (hcol < rlen && rbytes[hcol] != '\t') {
                            uint64_t next = hcol + 1u;
                            while (next < rlen && ((unsigned char)rbytes[next] & 0xC0u) == 0x80u) {
                                next++;
                            }
                            int nx = text_x0 - view->scroll_x_px +
                                     line_byte_to_x_px_h(view, rbytes, rlen, use_toks, use_ntoks,
                                                         next, tab_sz, span_hints, nsh, false);
                            if (nx > cx) bw = nx - cx;
                            int mid = cx + bw / 2;
                            for (size_t ri = first_row_run; ri < pcache->layer6_run_count; ri++) {
                                const wui_tk_scene_text_span *run = &pcache->layer6_runs[ri];
                                if (run->x <= mid && mid < run->x + run->width) {
                                    caret.run = ri;
                                    break;
                                }
                            }
                        }
                        caret.rect = (wui_tk_rect2i){ cx, py, bw, lh };
                    }
                    if (cursor == pc) pcache->primary_rect = caret.rect;
                    if (wsap_array_grow((void **)&pcache->carets, &pcache->caret_cap,
                                        pcache->caret_count + 1u, sizeof(*pcache->carets))) {
                        pcache->carets[pcache->caret_count++] = caret;
                    }
                }

                vis_row++;
            }

            if (spans != stack_spans) free(spans);
            if (buffer.heap) free(buffer.heap);
            line++;
            sub_start = 0u;
        }

        for (uint32_t d = 0u; d < guides.count; d++) {
            flush_guide(pcache, view, th, &guides.spans[d], d, guides.indent_w, gw, content_right);
        }

        if (reuse) {
            if (!editable->valid) {
                /* A different number of runs would move the suffix. */
                pcache->batch_valid = false;
                goto measure_viewport;
            }
            set_run_counts(pcache, editable->total);
        } else if (editable->valid) {
            editable->layout = run_layout;
            editable->total = run_counts(pcache);
            editable->pool_end = pcache->text_pool_len;
        }
        editable->revision = revision;
        pcache->batch_key_hash = batch_key;
        pcache->batch_valid = true;
        pcache->batch_lightbulb_visible = view->lightbulb_visible;
        pcache->batch_lightbulb_rect = view->lightbulb_rect;
        pcache->batch_blame_inline_valid = view->blame_inline_valid;
        pcache->batch_blame_inline_rect = view->blame_inline_rect;
        pcache->batch_blame_inline_line = view->blame_inline_line;
        pcache->batch_anchor_found = anchor_found;
        pcache->batch_anchor_x = anchor_x;
        pcache->batch_anchor_y = anchor_y;
        pcache->batch_anchor_rect = anchor_rect;
        pcache->batch_vis_max_line_w = vis_max_line_w;
    }

    if (vis_max_line_w > view->cached_max_line_w) {
        view->cached_max_line_w = vis_max_line_w;
        update_scrollbar_layout(view, bounds, rows);
    }
    int measured_x = view->scroll_x_px;
    set_scroll_x(view, measured_x);
    if (view->scroll_x_px != measured_x) {
        /* After a document edit the first batch measures the new width. Rebuild
         * once at the clamped position before emitting its clipped runs. */
        goto measure_viewport;
    }

    /* Batches include the extra bottom row and stay row-aligned. Translate
     * only when replaying so a pixel scroll can reuse text and decoration runs. */
    wui_tk_vec2i shift = { 0, -view->scroll_y_px };
    if (view->lightbulb_visible) view->lightbulb_rect.y += shift.y;
    if (view->blame_inline_valid) view->blame_inline_rect.y += shift.y;
    if (anchor_found) {
        anchor_y += shift.y;
        anchor_rect.y += shift.y;
    }

    wui_tk_paint_rect(paint, (wui_tk_rect2i){ gw, 0, 1, bounds.height },
                      wui_tk_color_scale_alpha(th->border, 0.45f));
    /* Do not expose a strip of the preceding row in the fixed top padding. */
    if (shift.y) {
        wui_tk_paint_push_clip(paint, (wui_tk_rect2i){ 0, top_pad, bounds.width, bounds.height - top_pad });
    }
    for (size_t i = 0u; i < pcache->gutter_rect_count; i++) {
        const struct pc_rect_op *op = &pcache->gutter_rects[i];
        wui_tk_paint_rect(paint, wui_tk_rect2i_translate(op->rect, shift), op->color);
    }
    for (size_t i = 0u; i < pcache->gutter_circle_count; i++) {
        const struct pc_circle_op *c = &pcache->gutter_circles[i];
        wui_tk_scene_add_circle_px(paint->scene, wui_tk_vec2i_add(c->center, shift), c->radius, c->color,
                                   c->color.a);
    }
    for (size_t i = 0u; i < pcache->gutter_chev_count; i++) {
        const struct pc_fold_chev_op *ch = &pcache->gutter_chevs[i];
        draw_fold_chevron(paint, view, ch->cx, ch->cy + shift.y, ch->collapsed, ch->color);
    }
    if (pcache->gutter_num_count > 0u) {
        wui_tk_font_text_style num_font_reg = wsap_mono_font(&view->mono, &view->widget, view->font_size_px, false, false);
        wui_tk_font_text_style num_font_bold = wsap_mono_font(&view->mono, &view->widget, view->font_size_px, true, false);
        for (size_t i = 0u; i < pcache->gutter_num_count; i++) {
            const struct pc_gnum_op *gn = &pcache->gutter_nums[i];
            wsap_mono_paint(paint, (wui_tk_rect2i){ gn->x, gn->y + shift.y, gn->w, lh },
                            wui_tk_str_from(gn->text, gn->len), gn->color, view->fonts,
                            gn->bold ? num_font_bold : num_font_reg, cw);
        }
    }
    if (view->lightbulb_visible) {
        draw_lightbulb_icon(paint, view, th);
    }

    /* Emit entire text viewport inside ONE clip and layered GPU-batched passes. */
    wui_tk_paint_push_clip(paint, (wui_tk_rect2i){ gw + 1, 0, content_right - gw - 1, bounds.height });

    for (size_t i = 0u; i < pcache->layer1_rect_count; i++) {
        const struct pc_rect_op *op = &pcache->layer1_rects[i];
        wui_tk_paint_rect(paint, wui_tk_rect2i_translate(op->rect, shift), op->color);
    }
    for (size_t i = 0u; i < pcache->layer2_rrect_count; i++) {
        const struct pc_rrect_op *rr = &pcache->layer2_rrects[i];
        wui_tk_paint_rounded_rect(paint, wui_tk_rect2i_translate(rr->rect, shift), rr->radius, rr->color);
    }
    for (size_t i = 0u; i < pcache->layer3_rect_count; i++) {
        const struct pc_rect_op *op = &pcache->layer3_rects[i];
        wui_tk_paint_rect(paint, wui_tk_rect2i_translate(op->rect, shift), op->color);
    }
    for (size_t i = 0u; i < pcache->layer4_chev_count; i++) {
        const struct pc_tab_chev_op *tc = &pcache->layer4_chevs[i];
        wui_tk_scene_style st = {
            .color = tc->color,
            .blend = WUI_TK_BLEND_PREMUL,
            .xform = wui_tk_xform_identity(),
        };
        wui_tk_vec2f pts[3];
        for (int j = 0; j < 3; j++) {
            pts[j] = tc->pts[j];
            pts[j].y += shift.y;
        }
        (void)wui_tk_scene_add_path_px(paint->scene, pts, 3u, false, false, tc->width, &st);
    }
    if (pcache->layer5_ws_strip_count > 0u && have_ws_dot_strip) {
        for (size_t i = 0u; i < pcache->layer5_ws_strip_count; i++) {
            const struct pc_ws_strip_op *ws = &pcache->layer5_ws_strips[i];
            wui_tk_cpu_image_options opt = { .uv = ws->uv, .opacity = 255u };
            (void)wui_tk_scene_add_cpu_image_rect_px(paint->scene,
                wui_tk_rect2i_translate(ws->dst, shift), &ws_dot_ref, &opt);
        }
    }
    for (size_t i = 0u; i < pcache->layer5b_rrect_count; i++) {
        const struct pc_rrect_op *rr = &pcache->layer5b_rrects[i];
        wui_tk_paint_rounded_rect(paint, wui_tk_rect2i_translate(rr->rect, shift), rr->radius, rr->color);
    }
    wui_tk_font_text_style run_font =
        wsap_mono_font(&view->mono, &view->widget, view->font_size_px, false, false);
    if (view->fonts && pcache->layer6_run_count) {
        wui_tk_scene_add_text_spans_px(paint->scene, &(wui_tk_scene_text_batch){
            .spans = pcache->layer6_runs,
            .count = pcache->layer6_run_count,
            .text = wui_tk_str_from(pcache->text_pool, pcache->text_pool_len),
            .family = run_font.family,
            .offset = shift,
            .size_px = run_font.size_px,
            .line_height_px = view->line_h,
        });
    } else {
        for (size_t i = 0u; i < pcache->layer6_run_count; i++) {
            paint_cached_run(paint, view, pcache, i, shift.y, run_font, pcache->layer6_runs[i].color);
        }
    }
    if (pcache->layer7_wave_count > 0u) {
        int amp = editor_px(view, 2);
        int thick = editor_px(view, 1);
        for (size_t i = 0u; i < pcache->layer7_wave_count; i++) {
            const struct pc_rect_op *op = &pcache->layer7_waves[i];
            wui_tk_scene_add_wavy_underline_px(paint->scene, wui_tk_rect2i_translate(op->rect, shift),
                                               amp, wave_period, thick, op->color);
        }
    }
    for (size_t i = 0u; i < pcache->layer7_rect_count; i++) {
        const struct pc_rect_op *op = &pcache->layer7_rects[i];
        wui_tk_paint_rect(paint, wui_tk_rect2i_translate(op->rect, shift), op->color);
    }
    if (show_caret) {
        wui_tk_color fill = th->caret;
        if (vim_block) fill.a = 255u;
        for (size_t i = 0u; i < pcache->caret_count; i++) {
            const struct pc_caret_op *op = &pcache->carets[i];
            wui_tk_rect2i rect = wui_tk_rect2i_translate(op->rect, shift);
            wui_tk_paint_rect(paint, rect, fill);
            /* Clip the original shaped run to keep the inverted glyph on
             * the same baseline and pixel grid, even inside a ligature. */
            if (op->run != SIZE_MAX && wui_tk_paint_push_clip(paint, rect)) {
                paint_cached_run(paint, view, pcache, op->run, shift.y, run_font, th->bg);
                wui_tk_paint_pop_clip(paint);
            }
        }
    }

    wui_tk_paint_pop_clip(paint);
    if (shift.y) wui_tk_paint_pop_clip(paint);

    compute_sticky_scroll(view, total_lines, bounds.height, lh, folds_rev);
    wui_tk_rect2i primary = wui_tk_rect2i_translate(pcache->primary_rect, shift);
    /* Keep the original byte across successive resize events to avoid drifting
     * toward the start of a long line as each new wrap rounds down. */
    bool kept_anchor = view->scroll_y_lines == vp->top_line && view->scroll_y_subrow == anchor_subrow;
    *vp = (struct painted_viewport){
        .text_width = content_right - text_x0, .height = bounds.height,
        .top_line = view->scroll_y_lines, .subrow = view->scroll_y_subrow,
        .anchor_byte = kept_anchor ? vp->anchor_byte : pcache->first_byte,
        .wrap_layout = wrap_layout, .wrapped = view->soft_wrap,
        .caret_visible = primary.width > 0 && primary.x >= gw && primary.x < content_right &&
                         primary.y >= view->sticky_height_px && primary.y + primary.height <= bounds.height,
    };
    paint_sticky_scroll(paint, view, th, txt, bounds, gl, lh, tab_sz, doc_rev);
    draw_minimap(paint, view, th, bounds, txt, total_lines, doc_rev);
    if (!view->structure_deferred && wsap_syntax_pending(view->syntax)) {
        /* A line count change already refreshed the gutter. The syntax
         * tree may still need work once the user pauses. */
        view->structure_deferred = true;
        view->structure_due_ms = 0u;
    }
    draw_overlay_scrollbars(paint, view, th, bounds, txt, total_lines);
    draw_vim_command_bar(paint, view, th, bounds, content_right, lh);

    /* Floating auto-sized unified hover/diagnostic/completion/code-action/rename popup. */
    view->popup_rect_valid = false;
    view->blame_popup_link_rect = (wui_tk_rect2i){ 0 };
    view->blame_popup_hash_rect = (wui_tk_rect2i){ 0 };
    if (wsap_editor_view_popup_is_interactive(view)) {
        paint_interactive_popup(paint, view, th, content_bounds, anchor_x, anchor_y);
    } else if (view->popup_visible && view->debug_hover_active &&
               (!view->popup_is_hover || anchor_found)) {
        debug_hover_paint_popup(paint, view, th, content_bounds,
                                anchor_x, anchor_y, anchor_found, anchor_rect);
    } else if (view->popup_visible && (view->popup_title[0] || view->popup_text.len > 0u) &&
               (!view->popup_is_hover || anchor_found)) {
        if (layout_text_popup(view, content_bounds, anchor_x, anchor_y, anchor_found)) {
            view->popup_anchor_rect = anchor_rect;
            view->popup_rect_valid = true;
            paint_text_popup(paint, view, th);
        }
    }

    wui_tk_paint_pop_clip(paint);
}

static bool end_editor_drag(wsap_editor_view *view)
{
    bool had_drag = view->vbar.dragging || view->hbar.dragging ||
                    view->minimap_dragging || view->dragging || view->popup_sel.pressed;
    view->vbar.dragging = view->vbar.hover = false;
    view->hbar.dragging = view->hbar.hover = false;
    view->minimap_dragging = view->minimap_hover = false;
    view->dragging = false;
    view->drag_mode = 0u;
    view->drag_autoscroll_due_ms = 0u;
    wui_tk_text_select_end(&view->popup_sel);
    if (had_drag) {
        wui_tk_widget_release_pointer(&view->widget);
        wui_tk_widget_invalidate_flags(&view->widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
    }
    return had_drag;
}

static bool editor_scrollbar_event(wsap_editor_view *view, const wui_tk_ui_event *ev)
{
    wui_tk_widget *widget = &view->widget;
    wui_tk_vec2i pos = wui_tk_widget_to_local(widget, ev->data.pointer.pos);
    if (view->vbar.dragging || (!view->hbar.dragging && wui_tk_rect2i_contains(view->vbar.track, pos))) {
        const struct visual_rows *rows = editor_rows(view, top_line(view));
        if (!rows) return false;
        int64_t before = scroll_position_y(view, rows);
        double offset = (double)before;
        if (!wsap_scrollbar_event(&view->vbar, widget, ev, &offset)) return false;
        if (offset != before) {
            view->scroll_remainder_px.y = 0;
            scroll_by_y(view, (int64_t)round(offset) - before);
            mirror_scroll(view);
        }
        return true;
    }
    double offset = view->scroll_x_px;
    if (!wsap_scrollbar_event(&view->hbar, widget, ev, &offset)) return false;
    if (offset != view->scroll_x_px) {
        view->scroll_remainder_px.x = 0;
        set_scroll_x(view, (int64_t)round(offset));
        mirror_scroll(view);
    }
    return true;
}

static bool editor_event(wui_tk_widget *widget, const wui_tk_ui_event *ev)
{
    wsap_editor_view *view = WUI_TK_CONTAINER_OF(widget, wsap_editor_view, widget);
    if (!view->doc || !ev) {
        return false;
    }

    switch (ev->kind) {
    case WUI_TK_EVENT_FOCUS_IN:
    case WUI_TK_EVENT_FOCUS_OUT:
    case WUI_TK_EVENT_WINDOW_FOCUS:
        wsap_caret_focus(&view->caret, widget, ev);
        if (ev->kind == WUI_TK_EVENT_FOCUS_IN && view->decor) view->decor->focused(view->decor->ud, view);
        return false;
    case WUI_TK_EVENT_POINTER: {
        const wui_tk_pointer_event *p = &ev->data.pointer;
        if (p->kind == WUI_TK_POINTER_SCROLL) {
            wui_tk_vec2i lpos = { p->pos.x - widget->bounds.x, p->pos.y - widget->bounds.y };
            bool in_popup = popup_contains(view, lpos);
            struct wsap_item_preview *preview = &view->item_preview;
            bool in_preview = in_popup && wui_tk_rect2i_contains(preview->rect, lpos);
            bool in_list = in_popup && !in_preview && wsap_editor_view_popup_is_interactive(view);
            int row_h = view->line_h + (in_list ? editor_px(view, 4) : 0);
            float lines = p->notches ? 3.0f : 1.0f;
            wui_tk_vec2f delta = wui_tk_scroll_delta_px(p,
                wui_tk_vec2f_make(lines * editor_px(view, 24), lines * row_h));
            if (in_preview) {
                int64_t next = (int64_t)preview->scroll_px +
                    wui_tk_scroll_accumulate(&preview->scroll_remainder_px, delta.y);
                next = wui_tk_scroll_clamp(next, preview->scroll_max, &preview->scroll_remainder_px);
                if (next != preview->scroll_px) {
                    preview->scroll_px = (int)next;
                    wui_tk_widget_invalidate_flags(widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
                }
                return true;
            }
            if (in_list && delta.y != 0.0f) {
                size_t count = view->popup_filtered_count;
                size_t max_sc = count > view->popup_list_rows ? count - view->popup_list_rows : 0u;
                float *rem = &view->popup_scroll_remainder_px;
                int64_t next = (int64_t)view->popup_scroll +
                    wui_tk_scroll_accumulate_steps(rem, delta.y, (float)row_h);
                next = wui_tk_scroll_clamp(next, (int64_t)max_sc, rem);
                if (view->popup_scroll != (size_t)next) {
                    view->popup_scroll = (size_t)next;
                    view->popup_hover_valid = false;
                    wui_tk_widget_invalidate_flags(widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
                }
                return true;
            }
            const struct wsap_popup_card *hit_card = popup_card_at(view, lpos);
            if (hit_card && hit_card->scroll_max > 0) {
                /* Consumed at the ends too, or the editor would scroll and dismiss the popup. */
                struct wsap_popup_card *card = &view->popup_cards[hit_card - view->popup_cards];
                scroll_popup_card(view, card, wui_tk_scroll_accumulate(&card->scroll_remainder_px, delta.y));
                if (view->popup_sel.pressed) drag_popup_selection(view, p->pos);
                return true;
            }
            if (view->soft_wrap) set_scroll_x(view, 0);
            if (view->soft_wrap || !view->cached_scroll_x_max) delta.x = 0.0f;
            if (delta.x == 0.0f && delta.y == 0.0f) return false;
            int old_x = view->scroll_x_px, old_line = view->scroll_y_lines;
            int old_sub = view->scroll_y_subrow, old_y = view->scroll_y_px;
            if (delta.x != 0.0f) {
                int dx = wui_tk_scroll_accumulate(&view->scroll_remainder_px.x, delta.x);
                set_scroll_x(view, (int64_t)view->scroll_x_px + dx);
            }
            if (delta.y != 0.0f) {
                int dy = wui_tk_scroll_accumulate(&view->scroll_remainder_px.y, delta.y);
                scroll_by_y(view, dy);
            }
            if (old_x == view->scroll_x_px && old_line == view->scroll_y_lines &&
                old_sub == view->scroll_y_subrow && old_y == view->scroll_y_px) return true;
            mirror_scroll(view);
            view->hover_pending = false;
            view->hover_has_sent = false;
            view->blame_hover_pending = false;
            view->gutter_hover_line = -1;
            view->ctrl_link_active = false;
            view->ctrl_link_start = 0u;
            view->ctrl_link_end = 0u;
            wsap_editor_view_dismiss_hover(view);
            wui_tk_widget_invalidate_flags(widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
            return true;
        }
        if (p->kind == WUI_TK_POINTER_LEAVE) {
            bool need_paint = view->ctrl_link_active || view->popup_hover_valid;
            view->popup_hover_valid = false;
            if (!view->vbar.dragging && view->vbar.hover) {
                view->vbar.hover = false;
                need_paint = true;
            }
            if (!view->hbar.dragging && view->hbar.hover) {
                view->hbar.hover = false;
                need_paint = true;
            }
            if (!view->minimap_dragging && view->minimap_hover) {
                view->minimap_hover = false;
                need_paint = true;
            }
            if (view->lightbulb_hover) {
                view->lightbulb_hover = false;
                need_paint = true;
            }
            if (view->sticky_hover_idx >= 0) {
                view->sticky_hover_idx = -1;
                need_paint = true;
            }
            if (view->gutter_hover_line != -1) {
                view->gutter_hover_line = -1;
                need_paint = true;
            }
            if (view->popup_sel.pressed) {
                if (need_paint) {
                    wui_tk_widget_invalidate_flags(widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
                }
                return false;
            }
            view->hover_pending = false;
            view->hover_has_sent = false;
            view->blame_hover_pending = false;
            view->ctrl_link_active = false;
            view->ctrl_link_start = 0u;
            view->ctrl_link_end = 0u;
            wsap_editor_view_dismiss_hover(view);
            if (need_paint) {
                wui_tk_widget_invalidate_flags(widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
            }
            return false;
        }
        bool release = p->kind == WUI_TK_POINTER_RELEASE && p->button == WUI_TK_POINTER_BUTTON_PRIMARY;
        if (view->minimap_dragging && (p->kind == WUI_TK_POINTER_MOTION || release)) {
            wui_tk_vec2i pos = wui_tk_widget_to_local(widget, p->pos);
            if (p->pos.y != view->drag_last_pos.y) {
                minimap_scroll_to_y(view, pos.y, widget->bounds.height);
                view->drag_last_pos = p->pos;
            }
            if (release) {
                view->minimap_dragging = false;
                view->minimap_hover = wui_tk_rect2i_contains(view->minimap_rect, pos);
                wui_tk_widget_release_pointer(widget);
            }
            wui_tk_widget_invalidate_flags(widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
            return true;
        }
        if (view->vbar.dragging || view->hbar.dragging ||
            (p->kind == WUI_TK_POINTER_PRESS && p->button == WUI_TK_POINTER_BUTTON_PRIMARY)) {
            if (editor_scrollbar_event(view, ev)) return true;
        }
        if (p->kind == WUI_TK_POINTER_PRESS && p->button == WUI_TK_POINTER_BUTTON_SECONDARY) {
            wui_tk_widget_focus(widget);
            wui_tk_vec2i lpos = { p->pos.x - widget->bounds.x, p->pos.y - widget->bounds.y };
            if (popup_contains(view, lpos)) {
                return true;
            }
            if (view->on_context_menu) {
                view->on_context_menu(view->cb_ud, view, p->pos);
                return true;
            }
            return false;
        }
        if (p->kind == WUI_TK_POINTER_PRESS && p->button == WUI_TK_POINTER_BUTTON_PRIMARY) {
            int lx = p->pos.x - widget->bounds.x;
            int ly = p->pos.y - widget->bounds.y;
            wui_tk_vec2i lpos = { lx, ly };
            if (view->minimap_visible && wui_tk_rect2i_contains(view->minimap_rect, lpos)) {
                wui_tk_widget_focus(widget);
                view->minimap_dragging = true;
                view->drag_last_pos = p->pos;
                view->minimap_hover = true;
                wui_tk_widget_capture_pointer(widget);
                minimap_scroll_to_y(view, ly, widget->bounds.height);
                wui_tk_widget_invalidate_flags(widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
                return true;
            }
            wui_tk_widget_focus(widget);
            if (wsap_editor_view_popup_is_interactive(view) && popup_contains(view, lpos)) {
                size_t hit_idx = 0u;
                if (interactive_popup_row_at(view, lpos, &hit_idx)) {
                    view->popup_selected = hit_idx;
                    (void)wsap_editor_view_popup_accept(view, false);
                }
                return true;
            }
            if (popup_contains(view, lpos)) {
                if (view->debug_hover_active) {
                    struct debug_hover_row rows[WSAP_DEBUG_HOVER_MAX_ROWS];
                    int row_count = debug_hover_build_rows(view, rows);
                    int lh = view->line_h > 0 ? view->line_h : 20;
                    int ry = ly - (view->popup_rect.y + view->popup_pad);
                    int ri = view->debug_hover_first + ry / lh;
                    if (ry >= 0 && ry < view->popup_rect.height - 2 * view->popup_pad && ri < row_count) {
                        if (ri == 0 && view->debug_hover_expandable) {
                            view->debug_hover_expanded = !view->debug_hover_expanded;
                            if (!view->debug_hover_expanded) {
                                view->debug_hover_selected = 0;
                            }
                        } else {
                            view->debug_hover_selected = ri;
                        }
                        wui_tk_widget_invalidate_flags(widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
                    }
                    return true;
                }
                if (is_over_blame_link(view, lpos)) {
                    char hash_copy[sizeof(view->blame_popup_hash)];
                    snprintf(hash_copy, sizeof(hash_copy), "%s", view->blame_popup_hash);
                    view->blame_hover_pending = false;
                    view->popup_visible = false;
                    clear_popup_anchor(view);
                    if (view->on_open_commit_diff) {
                        view->on_open_commit_diff(view->cb_ud, view, hash_copy);
                        if (wui_tk_widget_is_destroyed(widget)) return true;
                    }
                    wui_tk_widget_invalidate_flags(widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
                    return true;
                }
                const struct wsap_popup_card *card = popup_card_at(view, lpos);
                if (!card) return true;
                view->popup_sel_card = (enum wsap_popup_card_id)(card - view->popup_cards);
                size_t hit = popup_hit_offset(view, card, lpos);
                view->drag_last_pos = p->pos;
                view->drag_autoscroll_due_ms = 0u;
                wui_tk_text_select_click clk = {
                    .pos = p->pos,
                    .time_ms = ev->time_ms,
                    .offset = hit,
                    .interval_ms = 400u,
                    .threshold_px = editor_px(view, 6),
                    .mods = p->mods,
                    .clicks = p->clicks,
                    .selects = true,
                    .multiline = true,
                };
                wui_tk_text_select_press(&view->popup_sel, view->popup_text.text,
                                         view->popup_text.len, &clk);
                view->popup_has_sel = true;
                view->hover_pending = false;
                wui_tk_widget_capture_pointer(widget);
                wui_tk_widget_invalidate_flags(widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
                return true;
            }
            if (view->sticky_count > 0u && ly >= 0 && ly < view->sticky_height_px - 1) {
                int lh = view->line_h > 0 ? view->line_h : 20;
                size_t si = (size_t)(ly / lh);
                if (si < view->sticky_count) {
                    view->scroll_y_lines = (int)view->sticky_lines[si];
                    view->scroll_y_subrow = 0;
                    view->scroll_y_px = 0;
                    view->scroll_remainder_px.y = 0.0f;
                    mirror_scroll(view);
                    wui_tk_widget_invalidate_flags(widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
                    return true;
                }
            }
            if (view->lightbulb_visible &&
                wui_tk_rect2i_contains(view->lightbulb_rect, lpos)) {
                if (view->on_code_action_click) {
                    view->on_code_action_click(view->code_action_ud);
                }
                return true;
            }
            uint32_t changed_line = 0u;
            if (view->decor) {
                enum wsap_row_input input = lx < view->gutter_w ? WSAP_ROW_CLICK_GUTTER
                    : p->mods & (WUI_TK_UI_MOD_CTRL | WUI_TK_UI_MOD_SUPER) ? WSAP_ROW_OPEN
                    : WSAP_ROW_CLICK;
                if (view->decor->activate(view->decor->ud, view, line_at_y(view, ly, NULL), input))
                    return true;
            } else if (change_bar_at(view, lpos, &changed_line)) {
                view->on_change_click(view->cb_ud, view, changed_line);
                return true;
            } else if (on_removed_row(view, ly)) {
                return true;
            } else if (lx < view->gutter_w) {
                uint32_t clicked = line_at_y(view, ly, NULL);
                struct gutter_layout gl = compute_gutter_layout(view);
                if (lx >= gl.fold_x) {
                    wsap_editor_view_toggle_fold(view, clicked);
                } else {
                    wsap_breakpoints_toggle(&view->breakpoints, clicked);
                    if (view->on_breakpoint_toggle) {
                        view->on_breakpoint_toggle(view->cb_ud, view, clicked);
                        if (wui_tk_widget_is_destroyed(widget)) return true;
                    }
                }
                wui_tk_widget_invalidate_flags(widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
                return true;
            }

            if (!(p->mods & WUI_TK_UI_MOD_SHIFT)) wsap_editor_vim_cancel_visual(view);
            bool on_cell = wsap_vim_is_normal(view->vim) && !(p->mods & WUI_TK_UI_MOD_SHIFT);
            uint64_t off = offset_from_pos(view, p->pos, on_cell);
            if (ev->time_ms - view->click_at_ms < 400u &&
                abs(p->pos.x - view->last_click_pos.x) < editor_px(view, 6) &&
                abs(p->pos.y - view->last_click_pos.y) < editor_px(view, 6)) {
                view->click_count++;
            } else {
                view->click_count = 1;
            }
            view->click_at_ms = ev->time_ms;
            view->last_click_pos = p->pos;
            /* Focus updates the status bar before this click places the caret.
             * Report the new column even when the line stays the same. */
            view->last_caret_line_valid = false;
            wsap_caret_restart(&view->caret, widget);
            view->hover_pending = false;
            view->hover_has_sent = false;
            view->blame_hover_pending = false;
            view->ctrl_link_active = false;
            view->ctrl_link_start = 0u;
            view->ctrl_link_end = 0u;
            wsap_editor_view_popup_dismiss(view);
            view->popup_visible = false;
            clear_popup_anchor(view);

            if (view->click_count == 1 &&
                (p->mods & (WUI_TK_UI_MOD_CTRL | WUI_TK_UI_MOD_SUPER)) != 0u &&
                (p->mods & WUI_TK_UI_MOD_ALT) == 0u) {
                wsap_cursors_set(&view->cursors, off, off);
                view->dragging = false;
                notify_caret_line_if_changed(view);
                uint32_t gline = 0u;
                uint64_t gcol = 0u;
                if (editor_text_locate(editor_document_text(view->doc), off, &gline, &gcol) &&
                    view->on_goto_def) {
                    view->on_goto_def(view->cb_ud, view, gline, (uint32_t)gcol, off);
                    if (wui_tk_widget_is_destroyed(widget)) return true;
                }
                wui_tk_widget_invalidate_flags(widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
                return true;
            }

            view->drag_mode = 0u;
            if (p->mods & WUI_TK_UI_MOD_ALT) {
                wsap_cursors_add(&view->cursors, (struct wsap_cursor){ off, off, 0, false }, view->doc);
            } else if (view->click_count >= 3) {
                wsap_cursors_set(&view->cursors, off, off);
                wsap_cursors_select_line(&view->cursors, view->doc);
                const struct wsap_cursor *pc = wsap_cursors_primary_const(&view->cursors);
                if (pc) {
                    view->drag_mode = 2u;
                    view->drag_anchor_start = wsap_cursor_start(*pc);
                    view->drag_anchor_end = wsap_cursor_end(*pc);
                }
            } else if (view->click_count == 2) {
                wsap_cursors_set(&view->cursors, off, off);
                wsap_cursors_select_next_match(&view->cursors, view->doc, true);
                const struct wsap_cursor *pc = wsap_cursors_primary_const(&view->cursors);
                if (pc) {
                    view->drag_mode = 1u;
                    view->drag_anchor_start = wsap_cursor_start(*pc);
                    view->drag_anchor_end = wsap_cursor_end(*pc);
                }
            } else if (p->mods & WUI_TK_UI_MOD_SHIFT) {
                struct wsap_cursor *pc = wsap_cursors_primary(&view->cursors);
                if (pc) {
                    pc->head = off;
                    wsap_cursors_normalize(&view->cursors, view->doc);
                }
            } else {
                wsap_cursors_set(&view->cursors, off, off);
            }
            wsap_editor_vim_follow(view, false);
            view->dragging = true;
            view->drag_last_pos = p->pos;
            view->drag_autoscroll_due_ms = 0u;
            wui_tk_widget_capture_pointer(widget);
            notify_caret_line_if_changed(view);
            wui_tk_widget_invalidate_flags(widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
            return true;
        }
        bool drag_move = p->kind == WUI_TK_POINTER_MOTION ||
                         (release && !wui_tk_vec2i_eq(p->pos, view->drag_last_pos));
        if (drag_move && view->popup_sel.pressed) {
            view->drag_last_pos = p->pos;
            drag_popup_selection(view, p->pos);
            if (popup_autoscroll_rows(view) != 0) {
                /* A repaint makes the surface tick, which starts the autoscroll timer. */
                wui_tk_widget_invalidate_flags(widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
            }
            if (!release) return true;
        }
        if (p->kind == WUI_TK_POINTER_MOTION && !view->dragging) {
            int lx = p->pos.x - widget->bounds.x;
            wui_tk_vec2i lpos = { lx, p->pos.y - widget->bounds.y };
            bool vh = view->vbar.track.width && wui_tk_rect2i_contains(view->vbar.track, lpos);
            bool hh = view->hbar.track.width && wui_tk_rect2i_contains(view->hbar.track, lpos);
            bool mh = view->minimap_visible && wui_tk_rect2i_contains(view->minimap_rect, lpos);
            bool sb_changed = (vh != view->vbar.hover || hh != view->hbar.hover ||
                               mh != view->minimap_hover);
            view->vbar.hover = vh;
            view->hbar.hover = hh;
            view->minimap_hover = mh;
            if (vh || hh || mh) {
                if (view->gutter_hover_line != -1) {
                    view->gutter_hover_line = -1;
                    sb_changed = true;
                }
                if (sb_changed) {
                    wui_tk_widget_invalidate_flags(widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
                }
                return true;
            }
            if (wsap_editor_view_popup_is_interactive(view) && view->popup_rect_valid &&
                wui_tk_rect2i_contains(view->popup_rect, lpos)) {
                size_t hit_idx = 0u;
                bool over = interactive_popup_row_at(view, lpos, &hit_idx);
                if (over != view->popup_hover_valid || (over && hit_idx != view->popup_hover_idx)) {
                    view->popup_hover_valid = over;
                    view->popup_hover_idx = hit_idx;
                    sb_changed = true;
                }
                if (sb_changed) {
                    wui_tk_widget_invalidate_flags(widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
                }
                return true;
            }
            if (view->popup_hover_valid) {
                view->popup_hover_valid = false;
                sb_changed = true;
            }
            if (point_in_popup_or_bridge(view, lpos)) {
                bool in_card = popup_contains(view, lpos);
                bool link_hot = in_card && is_over_blame_link(view, lpos);
                if (link_hot != view->blame_popup_link_hover) {
                    view->blame_popup_link_hover = link_hot;
                    sb_changed = true;
                }
                if (in_card && view->ctrl_link_active) {
                    view->ctrl_link_active = false;
                    view->ctrl_link_start = 0u;
                    view->ctrl_link_end = 0u;
                    sb_changed = true;
                }
                if (sb_changed) {
                    wui_tk_widget_invalidate_flags(widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
                }
                return in_card;
            }
            if (view->blame_popup_link_hover) {
                view->blame_popup_link_hover = false;
                sb_changed = true;
            }
            int sticky_hov = -1;
            if (view->sticky_count > 0u && lpos.y >= 0 && lpos.y < view->sticky_height_px - 1) {
                int lh = view->line_h > 0 ? view->line_h : 20;
                int si = lpos.y / lh;
                if (si >= 0 && (size_t)si < view->sticky_count) {
                    sticky_hov = si;
                }
            }
            if (sticky_hov != view->sticky_hover_idx) {
                view->sticky_hover_idx = sticky_hov;
                sb_changed = true;
            }
            if (sticky_hov >= 0) {
                view->lightbulb_hover = false;
                if (view->gutter_hover_line != -1) {
                    view->gutter_hover_line = -1;
                    sb_changed = true;
                }
                if (sb_changed) {
                    wui_tk_widget_invalidate_flags(widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
                }
                return true;
            }
            bool lb_hov = view->lightbulb_visible &&
                          wui_tk_rect2i_contains(view->lightbulb_rect, lpos);
            if (lb_hov != view->lightbulb_hover) {
                view->lightbulb_hover = lb_hov;
                sb_changed = true;
            }
            if (lb_hov) {
                if (view->gutter_hover_line != -1) {
                    view->gutter_hover_line = -1;
                    sb_changed = true;
                }
                if (sb_changed) {
                    wui_tk_widget_invalidate_flags(widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
                }
                return true;
            }
            if (view->blame_inline_valid &&
                wui_tk_rect2i_contains(view->blame_inline_rect, lpos)) {
                view->hover_pending = false;
                view->hover_has_sent = false;
                if (view->ctrl_link_active) {
                    view->ctrl_link_active = false;
                    view->ctrl_link_start = 0u;
                    view->ctrl_link_end = 0u;
                    sb_changed = true;
                }
                bool same_blame = (view->blame_popup_active && view->popup_visible &&
                                   view->popup_anchor_line == view->blame_inline_line) ||
                                  (view->blame_hover_pending &&
                                   view->blame_hover_line == view->blame_inline_line);
                if (!same_blame) {
                    wsap_editor_view_dismiss_hover(view);
                    view->blame_hover_pending = true;
                    view->blame_hover_line = view->blame_inline_line;
                    view->blame_hover_due_ms = ev->time_ms ? ev->time_ms + WSAP_BLAME_HOVER_DWELL_MS : 0u;
                    sb_changed = true;
                }
                if (sb_changed) {
                    wui_tk_widget_invalidate_flags(widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
                }
                return true;
            }
            if (view->blame_hover_pending) {
                view->blame_hover_pending = false;
                sb_changed = true;
            }
            uint32_t changed_line = 0u;
            bool on_change = change_bar_at(view, lpos, &changed_line);
            if (lx < view->gutter_w || on_change) {
                view->hover_pending = false;
                view->hover_has_sent = false;
                bool need_paint = sb_changed || view->ctrl_link_active;
                view->ctrl_link_active = false;
                view->ctrl_link_start = 0u;
                view->ctrl_link_end = 0u;
                wsap_editor_view_dismiss_hover(view);
                int next_hov = -1;
                struct gutter_layout gl = compute_gutter_layout(view);
                if (on_change) {
                    next_hov = (int)changed_line;
                } else if (!view->decor && lx >= 0 && lx < gl.fold_x && lpos.y >= view->pad_y) {
                    uint32_t hsub;
                    uint32_t hline = line_at_y(view, lpos.y, &hsub);
                    uint32_t total = editor_text_line_count(editor_document_text(view->doc));
                    if (hline < total && hsub == rows_above(view, hline)) {
                        next_hov = (int)hline;
                    }
                }
                if (next_hov != view->gutter_hover_line || on_change != view->gutter_hover_change) {
                    view->gutter_hover_line = next_hov;
                    view->gutter_hover_change = on_change;
                    need_paint = true;
                }
                if (need_paint) {
                    wui_tk_widget_invalidate_flags(widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
                }
                return false;
            }
            if (view->gutter_hover_line != -1) {
                view->gutter_hover_line = -1;
                sb_changed = true;
            }
            uint64_t off = offset_from_pos(view, p->pos, false);
            uint64_t ws = 0u, we = 0u;
            bool on_text = !on_removed_row(view, lpos.y);
            bool on_word = on_text && word_bounds_at(view, off, &ws, &we);
            uint64_t ds = 0u, de = 0u;
            bool on_diag = on_text && collect_diagnostics_at(view, off, NULL, NULL, &ds, &de);
            uint32_t hline = 0u;
            uint64_t hcol = 0u;
            if (on_word || on_diag) {
                editor_text_locate(editor_document_text(view->doc), off, &hline, &hcol);
            }
            bool need_paint = sb_changed;
            bool want_link = on_word &&
                             ((p->mods & (WUI_TK_UI_MOD_CTRL | WUI_TK_UI_MOD_SUPER)) != 0u);
            if (want_link) {
                if (!view->ctrl_link_active || view->ctrl_link_line != hline ||
                    view->ctrl_link_start != ws || view->ctrl_link_end != we) {
                    view->ctrl_link_active = true;
                    view->ctrl_link_line = hline;
                    view->ctrl_link_start = ws;
                    view->ctrl_link_end = we;
                    need_paint = true;
                }
            } else if (view->ctrl_link_active) {
                view->ctrl_link_active = false;
                view->ctrl_link_start = 0u;
                view->ctrl_link_end = 0u;
                need_paint = true;
            }
            if (!on_word && !on_diag) {
                view->hover_pending = false;
                view->hover_has_sent = false;
                wsap_editor_view_dismiss_hover(view);
            } else {
                uint64_t tws = on_word ? ws : ds;
                uint64_t twe = on_word ? we : de;
                bool same_target = (tws == view->hover_word_start && twe == view->hover_word_end);
                if (!same_target || (!view->hover_pending && !view->hover_has_sent)) {
                    wsap_editor_view_dismiss_hover(view);
                    view->hover_pending = true;
                    view->hover_has_sent = false;
                    view->hover_due_ms = ev->time_ms ? ev->time_ms + WSAP_HOVER_DWELL_MS : 0u;
                    view->hover_line = hline;
                    view->hover_col = (uint32_t)hcol;
                    view->hover_off = off;
                    view->hover_word_start = tws;
                    view->hover_word_end = twe;
                    view->hover_pos = p->pos;
                    need_paint = true;
                } else if (view->hover_pending) {
                    view->hover_line = hline;
                    view->hover_col = (uint32_t)hcol;
                    view->hover_off = off;
                    view->hover_pos = p->pos;
                }
            }
            if (need_paint) {
                wui_tk_widget_invalidate_flags(widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
            }
            return false;
        }
        if (drag_move && view->dragging) {
            view->drag_last_pos = p->pos;
            int top_edge = widget->bounds.y + view->pad_y;
            int bot_edge = widget->bounds.y + widget->bounds.height - view->pad_y;
            bool outside_y = (p->pos.y < top_edge || p->pos.y >= bot_edge);
            if (outside_y) {
                if (view->drag_autoscroll_due_ms == 0u) {
                    view->drag_autoscroll_due_ms = ev->time_ms
                        ? ev->time_ms + WSAP_DRAG_AUTOSCROLL_MS : 0u;
                }
            } else {
                view->drag_autoscroll_due_ms = 0u;
            }
            wui_tk_vec2i clamped = p->pos;
            if (clamped.y < top_edge) clamped.y = top_edge;
            if (clamped.y >= bot_edge && bot_edge > top_edge) clamped.y = bot_edge - 1;
            uint64_t off = offset_from_pos(view, clamped, false);
            update_drag_selection(view, off);
            if (!outside_y) {
                wsap_editor_view_scroll_to_caret(view);
            }
            wui_tk_widget_invalidate_flags(widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
            if (!release) return true;
        }
        if (release) {
            bool had_capture = view->dragging || view->popup_sel.pressed;
            view->dragging = false;
            view->drag_mode = 0u;
            view->drag_autoscroll_due_ms = 0u;
            size_t sel_s = 0u, sel_e = 0u;
            wui_tk_vec2i lpos = { p->pos.x - widget->bounds.x, p->pos.y - widget->bounds.y };
            const char *url = view->popup_sel.pressed && !view->popup_sel.dragged &&
                              !wui_tk_text_select_range(&view->popup_sel, &sel_s, &sel_e)
                ? popup_link_at(view, lpos) : NULL;
            wui_tk_text_select_release(&view->popup_sel);
            if (had_capture) {
                wui_tk_widget_release_pointer(widget);
            }
            if (url && view->on_open_url) view->on_open_url(view->cb_ud, view, url);
            return true;
        }
        return false;
    }
    case WUI_TK_EVENT_KEY: {
        const wui_tk_key_event *k = &ev->data.key;
        if (wsap_editor_vim_hold(view, ev)) return true;
        if (!k->pressed) {
            if (view->ctrl_link_active &&
                (k->key == WUI_TK_UI_KEY_LCTRL || k->key == WUI_TK_UI_KEY_RCTRL ||
                 k->key == WUI_TK_UI_KEY_LSUPER || k->key == WUI_TK_UI_KEY_RSUPER)) {
                view->ctrl_link_active = false;
                view->ctrl_link_start = 0u;
                view->ctrl_link_end = 0u;
                wui_tk_widget_invalidate_flags(widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
            }
            return false;
        }
        wsap_caret_restart(&view->caret, widget);
        bool accel = (k->mods & (WUI_TK_UI_MOD_CTRL | WUI_TK_UI_MOD_SUPER)) != 0u;
        bool alt = (k->mods & WUI_TK_UI_MOD_ALT) != 0u;
        if (wsap_editor_view_popup_is_interactive(view)) {
            if (!accel && !alt) {
                if (k->key == WUI_TK_UI_KEY_UP) {
                    wsap_editor_view_popup_move(view, -1);
                    return true;
                }
                if (k->key == WUI_TK_UI_KEY_DOWN) {
                    wsap_editor_view_popup_move(view, 1);
                    return true;
                }
                if (k->key == WUI_TK_UI_KEY_PAGE_UP || k->key == WUI_TK_UI_KEY_PAGE_DOWN) {
                    int page = wui_tk_max_i32(1, (int)view->popup_list_rows - 2);
                    wsap_editor_view_popup_move(view, k->key == WUI_TK_UI_KEY_PAGE_UP ? -page : page);
                    return true;
                }
                if (k->key == WUI_TK_UI_KEY_HOME) {
                    wsap_editor_view_popup_move(view, INT_MIN);
                    return true;
                }
                if (k->key == WUI_TK_UI_KEY_END) {
                    wsap_editor_view_popup_move(view, INT_MAX);
                    return true;
                }
                if (k->key == WUI_TK_UI_KEY_ENTER || k->key == WUI_TK_UI_KEY_TAB) {
                    bool replace = k->key == WUI_TK_UI_KEY_ENTER && (k->mods & WUI_TK_UI_MOD_SHIFT);
                    (void)wsap_editor_view_popup_accept(view, replace);
                    return true;
                }
                if (k->key == WUI_TK_UI_KEY_ESCAPE) {
                    wsap_editor_view_popup_dismiss(view);
                    return true;
                }
                if (k->key == WUI_TK_UI_KEY_BACKSPACE && !view->read_only) {
                    bool handled = false;
                    if (apply_backspace_pair(view)) {
                        wsap_editor_view_notify_change(view);
                        handled = true;
                    } else if (view->on_key && view->on_key(view->cb_ud, view, k)) {
                        if (wui_tk_widget_is_destroyed(widget)) return true;
                        handled = true;
                    }
                    if (handled) {
                        if (view->popup_mode == WSAP_POPUP_COMPLETIONS) {
                            popup_refilter_items(view, false);
                            if (view->popup_visible && view->popup_release && view->on_completion_trigger)
                                view->on_completion_trigger(view->completion_trigger_ud, 0, false);
                        } else {
                            wsap_editor_view_popup_dismiss(view);
                        }
                        wsap_editor_view_refresh_caret(view);
                        return true;
                    }
                }
            } else if (k->key == WUI_TK_UI_KEY_ESCAPE) {
                wsap_editor_view_popup_dismiss(view);
                return true;
            }
        }
        if (view->popup_visible && view->popup_has_sel) {
            if (accel && (k->text == 'c' || k->text == 'C' || k->text == 3u)) {
                return view->on_key ? view->on_key(view->cb_ud, view, k) : false;
            }
            if (accel && (k->text == 'a' || k->text == 'A' || k->text == 1u)) {
                wui_tk_text_select_all(&view->popup_sel, view->popup_text.len);
                wui_tk_widget_invalidate_flags(widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
                return true;
            }
            if (k->key == WUI_TK_UI_KEY_ESCAPE) {
                view->popup_visible = false;
                clear_popup_anchor(view);
                wui_tk_widget_invalidate_flags(widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
                return true;
            }
        }
        if (!is_modifier_key(k->key)) {
            view->hover_pending = false;
            view->hover_has_sent = false;
            view->blame_hover_pending = false;
            if (view->ctrl_link_active) {
                view->ctrl_link_active = false;
                view->ctrl_link_start = 0u;
                view->ctrl_link_end = 0u;
                wui_tk_widget_invalidate_flags(widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
            }
            wsap_editor_view_dismiss_hover(view);
        }
        if (view->decor && k->key == WUI_TK_UI_KEY_ENTER && !k->mods &&
            !(view->vim && view->vim->enabled && view->vim->mode == WSAP_VIM_COMMAND)) {
            uint32_t line = 0u;
            editor_text_locate(editor_document_text(view->doc), wsap_editor_view_caret_offset(view),
                               &line, NULL);
            if (view->decor->activate(view->decor->ud, view, line, WSAP_ROW_ENTER)) return true;
        }
        if (wsap_editor_vim_key(view, k)) return true;
        if (!accel && !alt && k->key == WUI_TK_UI_KEY_ENTER && wsap_editor_view_newline(view, WSAP_NEWLINE_HERE))
            return true;
        if (!view->read_only && !accel && !alt && k->key == WUI_TK_UI_KEY_BACKSPACE) {
            if (apply_backspace_pair(view)) {
                wsap_editor_view_notify_change(view);
                wsap_editor_view_refresh_caret(view);
                return true;
            }
        }
        if (view->on_key && view->on_key(view->cb_ud, view, k)) {
            if (wui_tk_widget_is_destroyed(widget)) return true;
            wsap_editor_view_refresh_caret(view);
            return true;
        }
        return false;
    }
    case WUI_TK_EVENT_TEXT:
        if (wsap_editor_vim_hold(view, ev)) return true;
        wsap_caret_restart(&view->caret, widget);
        if (wsap_editor_vim_text(view, ev->data.text.data, ev->data.text.len)) return true;
        if (!view->read_only && ev->data.text.data && ev->data.text.len > 0u) {
            /* Ignore ASCII control characters delivered alongside Ctrl combos. */
            if (ev->data.text.len == 1u && (unsigned char)ev->data.text.data[0] < 0x20u) {
                return false;
            }
            view->hover_pending = false;
            view->hover_has_sent = false;
            view->blame_hover_pending = false;
            view->ctrl_link_active = false;
            view->ctrl_link_start = 0u;
            view->ctrl_link_end = 0u;
            if (view->popup_mode == WSAP_POPUP_TEXT) {
                view->popup_visible = false;
                clear_popup_anchor(view);
            }
            bool single_ascii = (ev->data.text.len == 1u && (unsigned char)ev->data.text.data[0] < 0x80u);
            char typed = single_ascii ? ev->data.text.data[0] : '\0';
            if (single_ascii && wsap_edit_try_wrap(&view->cursors, view->doc, typed)) {
                wsap_editor_view_popup_dismiss(view);
                wsap_editor_view_notify_change(view);
                wsap_editor_view_refresh_caret(view);
                return true;
            }
            if (!(single_ascii && apply_auto_close_char(view, typed))) {
                wsap_editor_view_type(view, ev->data.text.data, ev->data.text.len);
            }
            wsap_editor_view_notify_change(view);
            if (view->popup_mode == WSAP_POPUP_COMPLETIONS && view->popup_visible) {
                popup_refilter_items(view, false);
            }
            if (single_ascii && view->cursors.count == 1u) {
                maybe_trigger_completion(view, typed, view->cursors.items[0].head);
            } else if (view->popup_mode != WSAP_POPUP_COMPLETIONS) {
                wsap_editor_view_popup_dismiss(view);
            }
            wsap_editor_view_refresh_caret(view);
            return true;
        }
        return false;
    case WUI_TK_EVENT_CAPTURE_LOST:
        return end_editor_drag(view);
    case WUI_TK_EVENT_PASTE:
        if (wsap_editor_vim_paste(view, ev->data.text.data, ev->data.text.len)) return true;
        if (!view->read_only && ev->data.text.data && ev->data.text.len > 0u) {
            wsap_editor_view_insert_text(view, ev->data.text.data, ev->data.text.len);
            return true;
        }
        return false;
    default:
        return false;
    }
}

static uint64_t editor_tick(wui_tk_widget *widget, uint64_t now_ms)
{
    wsap_editor_view *view = WUI_TK_CONTAINER_OF(widget, wsap_editor_view, widget);
    uint64_t next = wsap_caret_tick(&view->caret, widget, now_ms, true);
    if (view->hover_pending && !view->hover_has_sent) {
        if (view->hover_due_ms == 0u) {
            view->hover_due_ms = now_ms + WSAP_HOVER_DWELL_MS;
        } else if (now_ms >= view->hover_due_ms) {
            view->hover_pending = false;
            view->hover_has_sent = true;
            if (collect_diagnostics_at(view, view->hover_off, NULL, NULL, NULL, NULL)) {
                uint64_t ws = 0u, we = 0u;
                bool on_word = word_bounds_at(view, view->hover_off, &ws, &we);
                view->popup_title[0] = '\0';
                rebuild_popup_text(view, view->hover_off, NULL, NULL);
                view->popup_visible = true;
                view->popup_is_hover = true;
                view->popup_has_anchor = true;
                view->popup_anchor_line = view->hover_line;
                view->popup_anchor_off = on_word ? ws : view->hover_off;
                view->popup_hl_start = on_word ? ws : 0u;
                view->popup_hl_end = on_word ? we : 0u;
                wui_tk_widget_invalidate_flags(widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
            }
            if (view->on_hover_request) {
                view->on_hover_request(view->cb_ud, view,
                                       view->hover_line, view->hover_col,
                                       view->hover_off,
                                       view->hover_word_start, view->hover_word_end);
            }
        }
    }
    if (view->blame_hover_pending) {
        if (view->blame_hover_due_ms == 0u) {
            view->blame_hover_due_ms = now_ms + WSAP_BLAME_HOVER_DWELL_MS;
        } else if (now_ms >= view->blame_hover_due_ms) {
            uint32_t bline = view->blame_hover_line;
            view->blame_hover_pending = false;
            open_blame_hover_popup(view, bline);
        }
    }
    if (view->flash_count) {
        if (!view->flash_end_ms) view->flash_end_ms = now_ms + WSAP_FLASH_MS;
        if (now_ms >= view->flash_end_ms || !view->doc ||
            view->flash_revision != editor_document_revision(view->doc))
            wsap_editor_view_flash(view, NULL, 0u);
        else if (next == 0u || view->flash_end_ms < next)
            next = view->flash_end_ms;
    }
    if (view->dragging && view->doc) {
        int top_edge = widget->bounds.y + view->pad_y;
        int bot_edge = widget->bounds.y + widget->bounds.height - view->pad_y;
        int step = drag_autoscroll_rows(view->drag_last_pos.y, top_edge, bot_edge);
        if (step != 0) {
            if (view->drag_autoscroll_due_ms == 0u) {
                view->drag_autoscroll_due_ms = now_ms + WSAP_DRAG_AUTOSCROLL_MS;
            } else if (now_ms >= view->drag_autoscroll_due_ms) {
                view->drag_autoscroll_due_ms = now_ms + WSAP_DRAG_AUTOSCROLL_MS;
                view->scroll_remainder_px.y = 0.0f;
                scroll_by_y(view, (int64_t)step * view->line_h);
                mirror_scroll(view);
                wui_tk_vec2i clamped = view->drag_last_pos;
                clamped.y = step < 0 ? top_edge : (bot_edge > top_edge ? bot_edge - 1 : top_edge);
                update_drag_selection(view, offset_from_pos(view, clamped, false));
                wui_tk_widget_invalidate_flags(widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
            }
        } else {
            view->drag_autoscroll_due_ms = 0u;
        }
    } else if (view->popup_sel.pressed) {
        int step = popup_autoscroll_rows(view);
        if (step == 0) {
            view->drag_autoscroll_due_ms = 0u;
        } else if (view->drag_autoscroll_due_ms == 0u) {
            view->drag_autoscroll_due_ms = now_ms + WSAP_DRAG_AUTOSCROLL_MS;
        } else if (now_ms >= view->drag_autoscroll_due_ms) {
            view->drag_autoscroll_due_ms = now_ms + WSAP_DRAG_AUTOSCROLL_MS;
            scroll_popup_card(view, &view->popup_cards[view->popup_sel_card],
                              (int64_t)step * view->line_h);
            drag_popup_selection(view, view->drag_last_pos);
        }
    }
    if (view->structure_deferred && view->paint_cache) {
        if (view->structure_due_ms == 0u) {
            view->structure_due_ms = now_ms + 150u;
        } else if (now_ms >= view->structure_due_ms) {
            if (wsap_syntax_resume(view->syntax))
                wsap_editor_view_reparse(view, true);
            if (wsap_syntax_pending(view->syntax)) {
                view->structure_due_ms = now_ms + 16u;
            } else {
                view->structure_deferred = false;
                view->paint_cache->structure_rev = UINT64_MAX;
                view->paint_cache->batch_valid = false;
                wui_tk_widget_invalidate_flags(widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
            }
        }
    }
    notify_caret_line_if_changed(view);
    if (view->structure_deferred && view->structure_due_ms > 0u &&
        (next == 0u || view->structure_due_ms < next)) {
        next = view->structure_due_ms;
    }
    if (view->hover_pending && view->hover_due_ms > 0u &&
        (next == 0u || view->hover_due_ms < next)) {
        next = view->hover_due_ms;
    }
    if (view->blame_hover_pending && view->blame_hover_due_ms > 0u &&
        (next == 0u || view->blame_hover_due_ms < next)) {
        next = view->blame_hover_due_ms;
    }
    if ((view->dragging || view->popup_sel.pressed) && view->drag_autoscroll_due_ms > 0u &&
        (next == 0u || view->drag_autoscroll_due_ms < next)) {
        next = view->drag_autoscroll_due_ms;
    }
    uint64_t poll = wsap_editor_vim_tick(view, now_ms);
    if (wui_tk_widget_is_destroyed(widget)) return 0u;
    if (poll && (next == 0u || poll < next)) next = poll;
    return next;
}

static wui_tk_cursor editor_cursor_cb(const wui_tk_widget *widget, wui_tk_vec2i pos)
{
    const wsap_editor_view *view = WUI_TK_CONTAINER_OF((wui_tk_widget *)widget,
                                                       wsap_editor_view, widget);
    wui_tk_vec2i lpos = { pos.x - widget->bounds.x, pos.y - widget->bounds.y };
    if (view->vbar.dragging || view->hbar.dragging || view->minimap_dragging ||
        (view->vbar.track.width && wui_tk_rect2i_contains(view->vbar.track, lpos)) ||
        (view->hbar.track.width && wui_tk_rect2i_contains(view->hbar.track, lpos)) ||
        (view->minimap_visible && wui_tk_rect2i_contains(view->minimap_rect, lpos))) {
        return WUI_TK_CURSOR_ARROW;
    }
    if (is_over_blame_link(view, lpos) ||
        (view->blame_inline_valid && wui_tk_rect2i_contains(view->blame_inline_rect, lpos))) {
        return WUI_TK_CURSOR_HAND;
    }
    if ((view->sticky_count > 0u && lpos.y >= 0 && lpos.y < view->sticky_height_px - 1) ||
        (view->lightbulb_visible && wui_tk_rect2i_contains(view->lightbulb_rect, lpos))) {
        return WUI_TK_CURSOR_HAND;
    }
    if ((wsap_editor_view_popup_is_interactive(view) ||
         (view->popup_visible && view->debug_hover_active)) &&
        view->popup_rect_valid &&
        wui_tk_rect2i_contains(view->popup_rect, lpos)) {
        return WUI_TK_CURSOR_HAND;
    }
    if (popup_contains(view, lpos)) {
        return popup_link_at(view, lpos) ? WUI_TK_CURSOR_HAND : WUI_TK_CURSOR_TEXT_INPUT;
    }
    if (view->decor && view->paint_cache && !view->ctrl_link_active) {
        uint32_t line = visual_line_at_y(view, &view->paint_cache->rows, lpos.y, NULL);
        enum wsap_row_kind kind = row_info(view, line).kind;
        bool gutter = lpos.x < view->gutter_w;
        if (kind == WSAP_ROW_GAP || (gutter && kind == WSAP_ROW_HEADER)) return WUI_TK_CURSOR_HAND;
        return gutter ? WUI_TK_CURSOR_ARROW : WUI_TK_CURSOR_TEXT_INPUT;
    }
    if (pos.x - widget->bounds.x < view->gutter_w || view->ctrl_link_active) {
        return WUI_TK_CURSOR_HAND;
    }
    if (view->changes && view->paint_cache) {
        uint32_t row, line = visual_line_at_y(view, &view->paint_cache->rows, lpos.y, &row);
        if (row < rows_above(view, line)) return WUI_TK_CURSOR_ARROW;
    }
    return WUI_TK_CURSOR_TEXT_INPUT;
}

static void editor_cancel_interaction(wui_tk_widget *widget)
{
    end_editor_drag(WUI_TK_CONTAINER_OF(widget, wsap_editor_view, widget));
}

static const wui_tk_widget_ops WSAP_EDITOR_VIEW_OPS = {
    .name = "wsap_editor_view",
    .layout_px = editor_layout,
    .event_px = editor_event,
    .tick = editor_tick,
    .paint_px = editor_paint,
    .cursor_px = editor_cursor_cb,
    .cancel_interaction = editor_cancel_interaction,
    .clip_children = true,
};

enum wsap_lang wsap_editor_view_detect_lang(const wsap_editor_view *view)
{
    if (!view || !view->doc || editor_document_large_file(view->doc)) return WSAP_LANG_PLAIN;
    const char *path = editor_document_path(view->doc);
    char first_line[256] = { 0 };
    struct editor_line li;
    const struct editor_text *txt = editor_document_text(view->doc);
    if (editor_text_line(txt, 0u, &li) && li.length > 0u) {
        size_t n = li.length < sizeof(first_line) - 1u ? (size_t)li.length : sizeof(first_line) - 1u;
        editor_text_copy(txt, li.start, n, first_line);
        first_line[n] = '\0';
    }
    return wsap_lang_detect(path, first_line);
}

bool wsap_editor_view_init(wsap_editor_view *view,
                           struct editor_document *doc,
                           bool take_ownership,
                           const wsap_theme *theme,
                           wui_tk_font_session *fonts,
                           float font_size_px)
{
    if (!view) {
        return false;
    }
    memset(view, 0, sizeof(*view));
    if (doc) {
        view->doc = doc;
        view->owns_doc = take_ownership;
    } else {
        view->doc = editor_document_create();
        if (!view->doc) {
            return false;
        }
        view->owns_doc = true;
    }
    if (!wsap_cursors_init(&view->cursors)) {
        if (view->owns_doc) {
            editor_document_destroy(view->doc);
        }
        view->doc = NULL;
        view->owns_doc = false;
        return false;
    }
    view->cursors.gaps = (struct wsap_line_gaps){ read_hint_gaps, view };
    view->folds = editor_folds_create();
    editor_folds_track(view->folds, view->doc);
    view->cursors.folds = view->folds;
    view->diagnostics = editor_diagnostics_create();
    wsap_breakpoints_init(&view->breakpoints);
    wsap_inlay_hints_init(&view->inlay_hints);
    wsap_inlay_hints_track(&view->inlay_hints, view->doc);
    wsap_diff_hunks_init(&view->diff_hunks);
    wsap_blame_init(&view->blame);
    wsap_snippets_init(&view->snippets);
    editor_document_set_snippets(view->doc, &view->snippets);
    wsap_kill_ring_init(&view->kill_ring);

    view->read_only = editor_document_read_only(view->doc);
    view->notified_revision = editor_document_revision(view->doc);
    view->syntax = wsap_syntax_create(wsap_editor_view_detect_lang(view));
    wsap_syntax_enable_interactive(view->syntax);
    view->parsed_revision = UINT64_MAX;
    view->minimap_cache_rev = UINT64_MAX;
    view->show_minimap = !editor_document_large_file(view->doc);
    view->indent_guides = WSAP_INDENT_GUIDES_DEFAULT;
    view->sticky_hover_idx = -1;
    view->gutter_hover_line = -1;
    view->theme = theme ? theme : wsap_theme_at(0);
    view->fonts = fonts;
    view->font_size_px = font_size_px > 0 ? font_size_px : WSAP_DEFAULT_BUFFER_FONT_SIZE;
    view->tab_size = 4u;
    view->soft_tabs = true;
    view->line_numbers = 1u;
    view->show_inlay_hints = true;
    view->inline_blame_enabled = true;
    wui_tk_widget_init(&view->widget, &WSAP_EDITOR_VIEW_OPS, view);
    update_metrics(view);
    view->gutter_w = compute_gutter_layout(view).gutter_w;

    wui_tk_widget_set_focusable(&view->widget, true);
    wui_tk_widget_set_class(&view->widget, "wsap-editor");
    wsap_editor_view_reparse(view, true);
    return true;
}

void wsap_editor_view_destroy(wsap_editor_view *view)
{
    if (!view) {
        return;
    }
    wui_tk_widget_destroy(&view->widget);
    wsap_syntax_destroy(view->syntax);
    editor_folds_destroy(view->folds);
    editor_diagnostics_destroy(view->diagnostics);
    wsap_cursors_free(&view->cursors);
    wsap_breakpoints_free(&view->breakpoints);
    wsap_inlay_hints_free(&view->inlay_hints);
    wsap_diff_hunks_free(&view->diff_hunks);
    wsap_inline_changes_destroy(view->changes);
    wsap_blame_free(&view->blame);
    editor_document_set_snippets(view->doc, NULL);
    wsap_snippets_free(&view->snippets);
    wsap_kill_ring_free(&view->kill_ring);
    popup_clear_interactive(view);
    wsap_rich_text_free(&view->popup_text);
    free(view->popup_rows);
    free(view->fold_candidates);
    free(view->doc_highlights);
    free(view->flashes);
    wsap_editor_view_drop_minimap_bitmap(view);
    free(view->ws_dot_pixels);
    destroy_paint_cache(view->paint_cache);
    wsap_vim_destroy(view->vim);
    free(view->vim);
    wsap_editor_vim_wait_clear(&view->vim_wait);
    free(view->search_matches);
    if (view->owns_doc) {
        editor_document_destroy(view->doc);
    }
    memset(view, 0, sizeof(*view));
}

void wsap_editor_view_set_document(wsap_editor_view *view, struct editor_document *doc,
                                   bool take_ownership)
{
    if (!view || !doc || doc == view->doc) return;
    end_editor_drag(view);
    wui_tk_widget_cancel_paste(&view->widget);
    wsap_editor_vim_wait_clear(&view->vim_wait);
    wsap_editor_vim_cancel_visual(view);
    wsap_editor_view_popup_dismiss(view);
    wsap_editor_view_set_popup(view, NULL, NULL, NULL, false);
    editor_document_set_snippets(view->doc, NULL);
    wsap_syntax_bind(view->syntax, editor_document_text(doc));
    if (view->owns_doc) editor_document_destroy(view->doc);
    view->doc = doc;
    view->owns_doc = take_ownership;
    editor_document_set_snippets(doc, &view->snippets);

    wsap_cursors_set(&view->cursors, 0u, 0u);
    wsap_editor_view_unfold_all(view);
    editor_folds_track(view->folds, doc);
    wsap_editor_view_set_fold_candidates(view, NULL, 0u);
    wsap_editor_view_set_matches(view, NULL, 0u, 0u);
    wsap_editor_view_clear_doc_highlights(view);
    wsap_editor_view_flash(view, NULL, 0u);
    wsap_editor_view_clear_blame(view);
    editor_diagnostics_clear(view->diagnostics);
    wsap_inlay_hints_track(&view->inlay_hints, doc);
    wsap_diff_hunks_clear(&view->diff_hunks);
    wsap_inline_changes_destroy(view->changes);
    view->changes = NULL;

    /* Revisions restart with each document, so they cannot tell a cached line
     * of the old text from a line of the new one. */
    destroy_paint_cache(view->paint_cache);
    view->paint_cache = NULL;
    view->notified_revision = editor_document_revision(doc);
    view->minimap_cache_rev = UINT64_MAX;
    view->cached_max_line_rev = UINT64_MAX;
    view->cached_max_line_w = 0;
    view->cached_scroll_x_max = 0;
    view->cached_wrap_rows_valid = false;
    view->structure_deferred = false;
    view->last_caret_line_valid = false;
    view->scroll_x_px = view->scroll_y_lines = view->scroll_y_subrow = view->scroll_y_px = 0;
    view->scroll_remainder_px = (wui_tk_vec2f){0};
    view->gutter_w = compute_gutter_layout(view).gutter_w;
    wsap_editor_view_reparse(view, true);
    wui_tk_widget_invalidate_flags(&view->widget, WUI_TK_WIDGET_INVALIDATE_LAYOUT |
                                                  WUI_TK_WIDGET_INVALIDATE_PAINT);
}

void wsap_editor_view_set_caret(wsap_editor_view *view, uint32_t line, uint64_t column)
{
    if (!view || !view->doc) return;
    const struct editor_text *txt = editor_document_text(view->doc);
    uint32_t total = editor_text_line_count(txt);
    struct editor_line li;
    if (!total || !editor_text_line(txt, line < total ? line : total - 1u, &li)) return;
    uint64_t offset = li.start + (column < li.length ? column : li.length);
    wsap_cursors_set(&view->cursors, offset, offset);
    wsap_editor_view_normalize_carets(view);
    wui_tk_widget_invalidate_flags(&view->widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
}

bool wsap_editor_view_set_change_base(wsap_editor_view *view, struct wsap_diff_file *file)
{
    if (!view || !view->doc) return false;
    if (!file) {
        for (uint32_t i = 0u; view->changes && i < view->changes->file.block_count; i++)
            wsap_inline_changes_set_open(view->changes, i, false);
        (void)editor_rows(view, top_line(view));
    } else if (view->changes) {
        wsap_inline_changes_set_base(view->changes, file);
    } else {
        view->changes = wsap_inline_changes_create(file);
        if (!view->changes) return false;
    }
    wui_tk_widget_invalidate_flags(&view->widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
    return true;
}

/* Scrolls as little as possible to show an open change from its first row. */
static void reveal_change(wsap_editor_view *view, uint32_t line, uint32_t count)
{
    const struct visual_rows *rows = editor_rows(view, line);
    if (!rows || view->line_h <= 0) return;
    int64_t scroll = scroll_position_y(view, rows), target = scroll;
    int64_t start = (int64_t)visual_row_start(rows, line) * view->line_h;
    /* A deletion ends with its removed rows, above the line that follows it. */
    int64_t end = count ? (int64_t)visual_row_start(rows, line + count) * view->line_h
                        : start + (int64_t)rows_above(view, line) * view->line_h;
    int height = view->widget.bounds.height - 2 * view->pad_y;
    if (end > scroll + height) target = end - height;
    if (start < target + view->sticky_height_px) target = start - view->sticky_height_px;
    if (target == scroll) return;
    view->scroll_remainder_px.y = 0.0f;
    set_scroll_y(view, rows, target);
}

bool wsap_editor_view_toggle_change(wsap_editor_view *view, uint32_t line)
{
    if (!view || !view->doc || !view->changes) return false;
    refresh_changes(view);
    uint32_t block = wsap_inline_changes_find(view->changes, line);
    bool found = block != WSAP_DIFF_NONE, open = found && !view->changes->items[block].open;
    if (found) {
        const struct wsap_diff_block *change = &view->changes->file.blocks[block];
        wsap_inline_changes_set_open(view->changes, block, open);
        if (open) reveal_change(view, change->start[1], change->count[1]);
    }
    /* Laying out the rows releases the base when nothing is open. */
    (void)editor_rows(view, top_line(view));
    wui_tk_widget_invalidate_flags(&view->widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
    return found;
}

/* Returns the first byte of a line, or the end of the text after its last line. */
static uint64_t line_start_or_end(const struct editor_text *text, uint32_t index)
{
    struct editor_line line;
    return editor_text_line(text, index, &line) ? line.start : editor_text_length(text);
}

bool wsap_editor_view_restore_change(wsap_editor_view *view, uint32_t line)
{
    if (!view || !view->doc || !view->changes) return false;
    refresh_changes(view);
    uint32_t index = wsap_inline_changes_find(view->changes, line);
    if (index == WSAP_DIFF_NONE) return false;
    const struct wsap_diff_block block = view->changes->file.blocks[index];
    const struct wsap_diff_side *old = &view->changes->file.sides[0];
    uint32_t from = old->starts[block.start[0]], to = old->starts[block.start[0] + block.count[0]];
    const struct editor_text *text = editor_document_text(view->doc);
    uint64_t start = line_start_or_end(text, block.start[1]);
    uint64_t end = line_start_or_end(text, block.start[1] + block.count[1]);
    /* The comparison can hold LF where the document has CRLF. */
    bool crlf = view->changes->ignore_cr && editor_text_line_ending(text) == EDITOR_LINE_CRLF;
    char *lines = malloc(2u * (size_t)(to - from) + 1u);
    if (!lines) return false;
    size_t length = 0u;
    for (uint32_t i = from; i < to; i++) {
        if (crlf && old->text[i] == '\n' && (i == from || old->text[i - 1u] != '\r')) lines[length++] = '\r';
        lines[length++] = old->text[i];
    }
    editor_document_break_undo(view->doc);
    bool ok = editor_document_replace(view->doc, start, end - start, lines, length);
    editor_document_break_undo(view->doc);
    free(lines);
    if (!ok) return false;
    wsap_cursors_set(&view->cursors, start, start);
    wsap_editor_view_normalize_carets(view);
    wsap_editor_view_notify_change(view);
    wsap_editor_view_refresh_caret(view);
    return true;
}

size_t wsap_editor_view_toggle_all_changes(wsap_editor_view *view)
{
    if (!view || !view->doc || !view->changes) return 0u;
    refresh_changes(view);
    size_t count = view->changes->file.block_count;
    bool open = view->changes->open_count < count;
    for (uint32_t i = 0u; i < count; i++) wsap_inline_changes_set_open(view->changes, i, open);
    (void)editor_rows(view, top_line(view));
    wui_tk_widget_invalidate_flags(&view->widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
    return count;
}

void wsap_editor_view_scroll_line_to(wsap_editor_view *view, uint32_t line, int offset_px)
{
    if (!view || !view->doc) return;
    const struct visual_rows *rows = editor_rows(view, line);
    if (!rows) return;
    view->scroll_remainder_px.y = 0.0f;
    set_scroll_y(view, rows, (int64_t)visual_row_start(rows, line) * view->line_h - offset_px);
    mirror_scroll(view);
    wui_tk_widget_invalidate_flags(&view->widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
}

int wsap_editor_view_line_offset(wsap_editor_view *view, uint32_t line)
{
    const struct visual_rows *rows = view && view->doc ? editor_rows(view, line) : NULL;
    if (!rows) return 0;
    int64_t offset = (int64_t)visual_row_start(rows, line) * view->line_h - scroll_position_y(view, rows);
    return wui_tk_sat_i32(offset);
}

void wsap_editor_view_set_theme(wsap_editor_view *view, const wsap_theme *theme)
{
    if (!view) return;
    view->theme = theme ? theme : wsap_theme_at(0);
    view->minimap_cache_theme = NULL;
    if (view->paint_cache) view->paint_cache->batch_valid = false;
    wui_tk_widget_invalidate_flags(&view->widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
}

void wsap_editor_view_set_font(wsap_editor_view *view, const char *family, float size_px)
{
    if (!view) return;
    if (wsap_mono_set_family(&view->mono, family)) {
        if (view->paint_cache) view->paint_cache->batch_valid = false;
    } else if (view->font_size_px == size_px) {
        return;
    }
    wsap_editor_view_set_font_size(view, size_px);
}

void wsap_editor_view_set_font_size(wsap_editor_view *view, float font_size_px)
{
    if (!view) return;
    view->font_size_px = (font_size_px >= 8 && font_size_px <= 48)
        ? font_size_px : WSAP_DEFAULT_BUFFER_FONT_SIZE;
    update_metrics(view);
    view->gutter_w = compute_gutter_layout(view).gutter_w;
    wui_tk_widget_invalidate_flags(&view->widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
}

void wsap_editor_view_set_lang(wsap_editor_view *view, enum wsap_lang lang)
{
    if (!view || !view->syntax) return;
    wsap_syntax_set_lang(view->syntax, editor_document_large_file(view->doc) ? WSAP_LANG_PLAIN : lang);
    wsap_editor_view_reparse(view, true);
    wui_tk_widget_invalidate_flags(&view->widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
}

void wsap_editor_view_clear_blame(wsap_editor_view *view)
{
    if (!view) return;
    wsap_blame_clear(&view->blame);
    view->blame_revision = UINT64_MAX;
    view->blame_inline_valid = false;
    view->blame_hover_pending = false;
    if (view->blame_popup_active) wsap_editor_view_dismiss_hover(view);
    wui_tk_widget_invalidate_flags(&view->widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
}

bool wsap_editor_view_notify_change(wsap_editor_view *view)
{
    if (!view || !view->doc) return false;
    uint64_t revision = editor_document_revision(view->doc);
    if (view->notified_revision == revision) return false;
    view->notified_revision = revision;
    wsap_inlay_hints_follow(&view->inlay_hints);
    if (view->blame.count && view->blame_revision != revision)
        wsap_editor_view_clear_blame(view);
    wsap_editor_view_normalize_carets(view);
    wsap_caret_reset(&view->caret);
    view->hover_has_sent = false;
    wsap_editor_view_dismiss_hover(view);
    if (!view->on_change) return false;
    view->on_change(view->cb_ud, view);
    return true;
}

void wsap_editor_view_reparse(wsap_editor_view *view, bool force)
{
    if (!view || !view->doc || !view->syntax) return;
    uint64_t rev = editor_document_revision(view->doc);
    if (!force && view->parsed_revision == rev) {
        return;
    }
    wsap_syntax_bind(view->syntax, editor_document_large_file(view->doc) ?
                                   NULL : editor_document_text(view->doc));
    view->parsed_revision = rev;
    struct wsap_editor_paint_cache *pc = view->paint_cache;
    if (pc) {
        pc->bmatch_valid = false;
        pc->hl_valid = false;
    }
    if (force) {
        view->minimap_cache_rev = UINT64_MAX;
        if (pc) {
            pc->batch_valid = false;
            pc->structure_rev = UINT64_MAX;
            pc->tok_rev = UINT64_MAX;
        }
    }
}

static void install_matches(wsap_editor_view *view, wsap_search_match *matches,
                            size_t count, size_t active_index, size_t literal_length)
{
    free(view->search_matches);
    view->search_matches = matches;
    view->search_match_count = count;
    view->search_active_index = active_index < count ? active_index : 0;
    view->search_matches_sorted = count > 0;
    view->search_max_match_len = count ? literal_length : 0;
    view->search_gen++;
    view->search_revision = view->doc ? editor_document_revision(view->doc) : 0;
    if (!literal_length) {
        for (size_t i = 0; i < count; ++i) {
            uint64_t start = matches[i].start, end = matches[i].end;
            if (i && start < matches[i - 1].start) view->search_matches_sorted = false;
            if (end > start && end - start > view->search_max_match_len)
                view->search_max_match_len = end - start;
        }
    }
    wui_tk_widget_invalidate_flags(&view->widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
}

void wsap_editor_view_take_matches(wsap_editor_view *view, wsap_search_match *matches,
                                   size_t count, size_t literal_length)
{
    if (!view) {
        free(matches);
        return;
    }
    install_matches(view, matches, matches ? count : 0, 0, literal_length);
}

void wsap_editor_view_set_matches(wsap_editor_view *view,
                                  const struct wsap_search_match *matches,
                                  size_t count, size_t active_index)
{
    if (!view) return;
    wsap_search_match *copy = NULL;
    if (matches && count && count <= SIZE_MAX / sizeof(*copy)) {
        copy = malloc(count * sizeof(*copy));
        if (copy) memcpy(copy, matches, count * sizeof(*copy));
    }
    install_matches(view, copy, copy ? count : 0, active_index, 0);
}

void wsap_editor_view_set_doc_highlights(wsap_editor_view *view,
                                         const struct wsap_doc_highlight *ranges,
                                         size_t count, uint64_t revision)
{
    if (!view) return;
    free(view->doc_highlights);
    view->doc_highlights = NULL;
    view->doc_highlight_count = 0u;
    view->doc_highlights_rev = revision;
    view->doc_hl_gen++;
    if (ranges && count > 0u && count <= SIZE_MAX / sizeof(*ranges)) {
        view->doc_highlights = malloc(count * sizeof(*ranges));
        if (view->doc_highlights) {
            size_t kept = 0u;
            for (size_t i = 0u; i < count; i++) {
                if (ranges[i].end > ranges[i].start) {
                    view->doc_highlights[kept++] = ranges[i];
                }
            }
            if (kept == 0u) {
                free(view->doc_highlights);
                view->doc_highlights = NULL;
            } else {
                view->doc_highlight_count = kept;
            }
        }
    }
    wui_tk_widget_invalidate_flags(&view->widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
}

bool wsap_editor_view_in_doc_highlight(const wsap_editor_view *view, uint64_t offset)
{
    for (size_t i = 0u; i < view->doc_highlight_count; i++)
        if (offset >= view->doc_highlights[i].start && offset <= view->doc_highlights[i].end) return true;
    return false;
}

void wsap_editor_view_caret_word(const wsap_editor_view *view, uint64_t *start, uint64_t *end)
{
    if (!start || !end) return;
    if (!view) {
        *start = *end = 0u;
        return;
    }
    const struct wsap_cursor *pc = wsap_cursors_primary_const(&view->cursors);
    char word[128];
    if (!find_caret_highlight_word(view, pc, word, NULL, start, end)) *start = *end = pc ? pc->head : 0u;
}

void wsap_editor_view_flash(wsap_editor_view *view, const struct editor_edit_range *ranges,
                            size_t count)
{
    if (!view || !view->doc || (!count && !view->flash_count)) return;
    if (count && (!ranges || count > SIZE_MAX / sizeof(*ranges))) return;
    free(view->flashes);
    view->flashes = count ? malloc(count * sizeof(*ranges)) : NULL;
    view->flash_count = view->flashes ? count : 0u;
    if (view->flashes) memcpy(view->flashes, ranges, count * sizeof(*ranges));
    view->flash_revision = editor_document_revision(view->doc);
    view->flash_end_ms = 0u;
    view->flash_gen++;
    wui_tk_widget_invalidate_flags(&view->widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
}

void wsap_editor_view_clear_doc_highlights(wsap_editor_view *view)
{
    if (!view) return;
    free(view->doc_highlights);
    view->doc_highlights = NULL;
    view->doc_highlight_count = 0u;
    view->doc_highlights_rev = UINT64_MAX;
    view->doc_hl_gen++;
    view->doc_highlight_req_id = 0;
    view->doc_highlight_req_rev = 0u;
    view->doc_highlight_req_off = 0u;
    view->doc_highlight_client_id = 0u;
    view->doc_highlight_seen_off = 0u;
    view->doc_highlight_seen_rev = 0u;
    view->doc_highlight_word_start = 0u;
    view->doc_highlight_word_end = 0u;
    view->doc_highlight_due_ms = 0u;
    view->doc_highlight_seen_valid = false;
    view->doc_highlight_due_valid = false;
    wui_tk_widget_invalidate_flags(&view->widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
}

uint32_t wsap_editor_view_cursor_line(const wsap_editor_view *ev)
{
    if (!ev || !ev->doc) {
        return 0u;
    }
    const struct wsap_cursor *pc = wsap_cursors_primary_const(&ev->cursors);
    uint32_t line = 0u;
    editor_text_locate(editor_document_text(ev->doc), pc ? pc->head : 0u, &line, NULL);
    return line;
}

uint32_t wsap_editor_view_page_lines(const wsap_editor_view *view)
{
    if (!view || view->line_h <= 0 || view->widget.bounds.height <= 0) {
        return 20u;
    }
    int n = (view->widget.bounds.height - 2 * view->pad_y) / view->line_h;
    return n > 1 ? (uint32_t)n : 1u;
}

uint32_t wsap_editor_view_last_visible_line(const wsap_editor_view *view)
{
    if (!view || !view->doc) return 0;
    const struct visual_rows *rows = view->paint_cache ? &view->paint_cache->rows : NULL;
    int height = view->widget.bounds.height;
    if (height > 0 && view->cached_wrap_rows_valid && rows && rows->total &&
        rows->folds_rev == editor_folds_revision(view->folds) &&
        rows->rev == editor_document_revision(view->doc)) {
        return visual_line_at_y(view, rows, height - 1, NULL);
    }
    uint32_t total = editor_text_line_count(editor_document_text(view->doc));
    uint32_t last = top_line(view) + wsap_editor_view_page_lines(view);
    return last < total ? last : total ? total - 1 : 0;
}

void wsap_editor_view_scroll_rows(wsap_editor_view *view, int delta)
{
    if (!view || !view->doc || !delta) return;
    view->scroll_remainder_px.y = 0.0f;
    scroll_by_y(view, (int64_t)delta * view->line_h - view->scroll_y_px);
    mirror_scroll(view);
    wui_tk_widget_invalidate_flags(&view->widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
}

void wsap_editor_view_scroll_columns(wsap_editor_view *view, int count, bool half)
{
    if (!view || !view->doc || view->soft_wrap || !count) return;
    double step = half ? (double)view->widget.bounds.width / 2.0 : (double)space_advance_px(view);
    double delta = step * (double)count;
    int64_t offset = !isfinite(delta) ? (delta < 0.0 ? INT_MIN : INT_MAX)
        : delta < (double)INT_MIN ? INT_MIN
        : delta > (double)INT_MAX ? INT_MAX
        : (int64_t)delta;
    view->scroll_remainder_px.x = 0.0f;
    set_scroll_x(view, (int64_t)view->scroll_x_px + offset);
    mirror_scroll(view);
    wui_tk_widget_invalidate_flags(&view->widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
}

static void reveal_caret(wsap_editor_view *view, bool center)
{
    if (!view || !view->doc) return;
    /* A jump replaces a Visual selection. */
    if (wsap_vim_is_visual(view->vim)) wsap_editor_vim_follow(view, false);
    wsap_editor_view_normalize_carets(view);
    const struct wsap_cursor *pc = wsap_cursors_primary_const(&view->cursors);
    const struct editor_text *txt = editor_document_text(view->doc);
    uint32_t line = 0u;
    uint64_t bcol = 0u;
    if (!pc || !editor_text_locate(txt, wsap_editor_view_caret_offset(view), &line, &bcol)) {
        return;
    }
    /* Moves pass over a collapsed section. A jump into one, or an edit there, opens it. */
    if (editor_folds_hidden(view->folds, line)) editor_folds_remove(view->folds, line, line, false);
    if (view->popup_visible && view->popup_mode == WSAP_POPUP_COMPLETIONS &&
        view->popup_filter_anchor_valid) {
        if (line != view->popup_anchor_line || pc->head != pc->anchor ||
            view->cursors.count != 1u || pc->head < view->popup_filter_anchor) {
            wsap_editor_view_popup_dismiss(view);
        } else if (pc->head != view->popup_filter_caret) {
            /* Navigation does not produce a text event. Recheck the prefix
             * here too so crossing whitespace or punctuation closes the list. */
            popup_refilter_items(view, false);
        }
    }
    position_caret(view, line, bcol, center, false);
}

static void position_caret(wsap_editor_view *view, uint32_t line, uint64_t bcol,
                           bool center, bool reflow)
{
    const struct editor_text *txt = editor_document_text(view->doc);
    int page = (int)wsap_editor_view_page_lines(view);
    uint32_t tab_sz = view->tab_size > 0u ? view->tab_size : 4u;
    int wrap_w = view->soft_wrap ? editor_wrap_width_px(view, view->widget.bounds.width) : 0;

    uint32_t caret_sub = 0u;
    struct editor_line li;
    struct line_buffer buffer;
    buffer.heap = NULL;
    const char *bytes = NULL;
    if (editor_text_line(txt, line, &li)) {
        uint64_t need = view->soft_wrap || bcol >= li.length ? li.length : bcol;
        bytes = editor_text_read(txt, li.start, need, buffer.local, sizeof(buffer.local), &buffer.heap);
    }
    if (view->soft_wrap && bytes) {
        caret_sub = line_byte_to_wrap_subrow(view, line, bytes, li.length, bcol, wrap_w, tab_sz);
    }

    const struct visual_rows *rows = editor_rows(view, line);
    if (rows) {
        int64_t scroll_y = scroll_position_y(view, rows);
        int64_t caret_y = ((int64_t)visual_row_start(rows, line) + rows_above(view, line) + caret_sub) *
                          view->line_h;
        int64_t target = scroll_y;
        int sticky = view->widget.bounds.height >= 8 * view->line_h ? (int)view->sticky_count : 0;
        if (center) {
            target = caret_y - (int64_t)(page / 2) * view->line_h;
        } else if (caret_y < scroll_y + (int64_t)sticky * view->line_h) {
            target = caret_y - (int64_t)sticky * view->line_h;
        } else if (caret_y >= scroll_y + (int64_t)(page - (reflow ? 0 : 1)) * view->line_h) {
            target = caret_y - (int64_t)wui_tk_max_i32(0, page - 2) * view->line_h;
        }
        if (center || target != scroll_y) view->scroll_remainder_px.y = 0.0f;
        set_scroll_y(view, rows, target);
    }

    int old_x = view->scroll_x_px;
    if (view->soft_wrap) {
        view->scroll_x_px = 0;
    } else if (bytes) {
        struct wsap_inlay_hint raw_hints[WSAP_MAX_LINE_HINTS];
        struct span_inlay_hint sh[WSAP_MAX_LINE_HINTS];
        size_t nsh = collect_span_inlay_hints(view, line, 0u, li.length, true, raw_hints, sh);
        nsh = hints_before_caret(sh, nsh, bcol, bcol >= li.length, editor_block_caret(view));
        int caret_x = line_byte_to_x_px_h(view, bytes, bcol < li.length ? bcol : li.length,
                                          NULL, 0, bcol, tab_sz, sh, nsh, true);
        /* A jump can reveal a wider line than any measured by the last paint. */
        if (caret_x > view->cached_max_line_w) view->cached_max_line_w = caret_x;
        struct gutter_layout gl = compute_gutter_layout(view);
        int avail = view->widget.bounds.width -
                    minimap_width_px(view, view->widget.bounds.width, view->widget.bounds.height) -
                    gl.text_x0 - editor_px(view, 18);
        if (avail > 20) {
            if (caret_x < view->scroll_x_px) {
                view->scroll_x_px = caret_x;
            } else if (caret_x > (int64_t)view->scroll_x_px + avail) {
                view->scroll_x_px = caret_x - avail;
            }
        }
    }
    if (view->soft_wrap || old_x != view->scroll_x_px) view->scroll_remainder_px.x = 0.0f;
    free(buffer.heap);
    mirror_scroll(view);
}

void wsap_editor_view_scroll_to_caret(wsap_editor_view *view)
{
    reveal_caret(view, false);
}

void wsap_editor_view_center_caret(wsap_editor_view *view)
{
    if (!view || !view->doc) return;
    reveal_caret(view, true);
    wui_tk_widget_invalidate_flags(&view->widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
}

/* Returns the visible position that stands for an end of a selection. */
static uint64_t outside_folds(const wsap_editor_view *view, uint64_t off, bool exclusive)
{
    const struct editor_text *text = editor_document_text(view->doc);
    uint32_t line = 0u;
    if (!editor_text_locate(text, off - (exclusive && off), &line, NULL)) return off;
    uint32_t first = editor_folds_first_line(view->folds, line);
    return first == line ? off
        : wsap_offset_at_visible_column(&view->cursors.gaps, text, first,
                                        wsap_visible_column(&view->cursors.gaps, text, off));
}

void wsap_editor_view_folded(wsap_editor_view *view)
{
    if (!view || !view->doc) return;
    uint64_t before = wsap_editor_view_caret_offset(view);
    bool visual = wsap_editor_vim_open(view, false);
    for (size_t i = 0u; i < view->cursors.count; i++) {
        struct wsap_cursor *c = &view->cursors.items[i];
        uint64_t head = outside_folds(view, c->head, !visual && c->head > c->anchor);
        uint64_t anchor = outside_folds(view, c->anchor, !visual && c->anchor > c->head);
        if (head == c->head && anchor == c->anchor) continue;
        c->anchor = head == c->head ? anchor : head;
        c->head = head;
        c->has_preferred_col = false;
    }
    wsap_cursors_normalize(&view->cursors, view->doc);
    if (visual) wsap_editor_vim_close(view, false);
    if (before != wsap_editor_view_caret_offset(view)) wsap_editor_view_refresh_caret(view);
    wui_tk_widget_invalidate_flags(&view->widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
}

bool wsap_editor_view_toggle_fold(wsap_editor_view *view, uint32_t line)
{
    if (!view || view->decor || !view->folds || !view->syntax) {
        return false;
    }
    if (editor_folds_remove_start(view->folds, line)) {
        wui_tk_widget_invalidate_flags(&view->widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
        return true;
    }
    uint32_t end = 0;
    if (!has_fold_candidate_starting(view, line, &end)) {
        wsap_editor_view_reparse(view, false);
        struct wsap_syntax_outline outline =
            wsap_syntax_outline_for_lines(view->syntax, line, line + 1);
        for (size_t i = 0; i < outline.fold_count; ++i) {
            const struct wsap_syntax_fold *fold = &outline.folds[i];
            if (fold->start_line == line && fold->end_line > line) {
                end = fold->end_line;
                break;
            }
        }
    }
    if (end <= line || !editor_folds_add(view->folds, line, end, "...")) return false;
    wsap_editor_view_folded(view);
    return true;
}

void wsap_editor_view_fold_at_level(wsap_editor_view *view, uint32_t min_depth)
{
    if (!view || view->decor || !view->folds || !view->syntax) return;
    wsap_editor_view_reparse(view, false);
    editor_folds_clear(view->folds);
    struct wsap_syntax_outline outline =
        wsap_syntax_outline_for_lines(view->syntax, 0, UINT32_MAX);
    for (size_t i = 0; i < outline.fold_count; ++i) {
        const struct wsap_syntax_fold *fold = &outline.folds[i];
        if (fold->depth >= min_depth && fold->end_line > fold->start_line)
            editor_folds_add(view->folds, fold->start_line, fold->end_line, "...");
    }
    wsap_editor_view_folded(view);
}

void wsap_editor_view_unfold_all(wsap_editor_view *view)
{
    if (!view || !view->folds) return;
    editor_folds_clear(view->folds);
    wui_tk_widget_invalidate_flags(&view->widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
}

/* Copies a selection without the rows that belong to no file, unless it lies
 * within one of them. Returns the byte count, at most end - start. */
static size_t copy_rows(const wsap_editor_view *view, const struct editor_text *txt,
                        uint64_t start, uint64_t end, char *out)
{
    uint32_t first = 0u, last = 0u;
    if (view->decor) {
        editor_text_locate(txt, start, &first, NULL);
        editor_text_locate(txt, end, &last, NULL);
    }
    if (first == last) return (size_t)editor_text_copy(txt, start, end - start, out);
    size_t length = 0u;
    for (uint32_t line = first; line <= last; line++) {
        struct editor_line li;
        if (row_info(view, line).kind >= WSAP_ROW_FILLER || !editor_text_line(txt, line, &li)) continue;
        uint64_t from = li.start > start ? li.start : start;
        uint64_t to = li.end < end ? li.end : end;
        if (to > from) length += (size_t)editor_text_copy(txt, from, to - from, out + length);
    }
    return length;
}

static char *copy_document_selection(const wsap_editor_view *view)
{
    if (!view || !view->doc) return NULL;
    const struct editor_text *txt = editor_document_text(view->doc);
    size_t total = 0u;
    for (size_t i = 0u; i < view->cursors.count; i++) {
        uint64_t s = wsap_cursor_start(view->cursors.items[i]);
        uint64_t e = wsap_cursor_end(view->cursors.items[i]);
        if (e > s) {
            uint64_t span = e - s;
            if (span >= SIZE_MAX - total) return NULL;
            total += (size_t)span + 1u;
        }
    }
    if (total == 0u) return NULL;
    char *out = malloc(total + 1u);
    if (!out) return NULL;
    size_t off = 0u;
    bool first = true;
    for (size_t i = 0u; i < view->cursors.count; i++) {
        uint64_t s = wsap_cursor_start(view->cursors.items[i]);
        uint64_t e = wsap_cursor_end(view->cursors.items[i]);
        if (e <= s) continue;
        if (!first) out[off++] = '\n';
        first = false;
        off += copy_rows(view, txt, s, e, out + off);
    }
    out[off] = '\0';
    return out;
}

char *wsap_editor_view_copy_selection(const wsap_editor_view *view)
{
    if (!view) return NULL;
    size_t ps = 0u, pe = 0u;
    if (view->popup_visible && view->popup_has_sel &&
        wui_tk_text_select_range(&view->popup_sel, &ps, &pe)) {
        size_t plen = view->popup_text.len;
        if (ps > plen) ps = plen;
        if (pe > plen) pe = plen;
        if (pe > ps) {
            char *out = malloc(pe - ps + 1u);
            if (!out) return NULL;
            memcpy(out, view->popup_text.text + ps, pe - ps);
            out[pe - ps] = '\0';
            return out;
        }
    }
    return copy_document_selection(view);
}

bool wsap_editor_view_cut_selection(wsap_editor_view *view,
                                    bool (*take)(void *ud, const char *text), void *ud)
{
    if (!view || !view->doc || view->read_only) return false;
    /* Popup text is read-only; refuse cut so document selection is not silently deleted. */
    size_t ps = 0u, pe = 0u;
    if (view->popup_visible && view->popup_has_sel &&
        wui_tk_text_select_range(&view->popup_sel, &ps, &pe) && pe > ps) {
        return false;
    }
    char *text = copy_document_selection(view);
    bool taken = text && take(ud, text);
    free(text);
    if (!taken) return false;
    editor_document_break_undo(view->doc);
    wsap_edit_insert(&view->cursors, view->doc, "", 0u);
    wsap_editor_view_notify_change(view);
    wui_tk_widget_invalidate_flags(&view->widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
    return true;
}

void wsap_editor_view_set_popup(wsap_editor_view *view,
                                const char *title,
                                const char *text,
                                const char *markdown,
                                bool visible)
{
    if (!view) return;
    popup_clear_interactive(view);
    snprintf(view->popup_title, sizeof(view->popup_title), "%s", title ? title : "");
    view->hover_pending = false;
    clear_popup_anchor(view);
    rebuild_popup_text(view, WSAP_NO_DIAGNOSTICS, text, markdown);
    view->popup_visible = visible;
    wui_tk_widget_invalidate_flags(&view->widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
}

void wsap_editor_view_set_hover_popup(wsap_editor_view *view,
                                      const char *title,
                                      const char *markdown,
                                      uint32_t line,
                                      uint32_t col,
                                      uint64_t word_start,
                                      uint64_t word_end,
                                      bool visible)
{
    if (!view) return;
    if (!visible || ((!title || !title[0]) && (!markdown || !markdown[0]))) {
        wsap_editor_view_dismiss_hover(view);
        return;
    }
    if (view->popup_mode != WSAP_POPUP_TEXT) {
        return;
    }
    if (view->debug_hover_active || view->blame_popup_active) clear_popup_anchor(view);
    uint64_t anchor_off = 0u;
    if (word_end > word_start) {
        anchor_off = word_start;
    } else if (view->doc) {
        struct editor_line li;
        if (editor_text_line(editor_document_text(view->doc), line, &li)) {
            anchor_off = li.start + (col <= li.length ? col : li.length);
        }
    }
    uint64_t diag_off = (view->hover_off >= word_start && view->hover_off <= word_end &&
                         word_end > word_start)
        ? view->hover_off
        : anchor_off;
    snprintf(view->popup_title, sizeof(view->popup_title), "%s", title ? title : "");
    rebuild_popup_text(view, diag_off, NULL, markdown);
    view->hover_pending = false;
    view->popup_visible = true;
    view->popup_is_hover = true;
    view->popup_has_anchor = true;
    view->popup_anchor_line = line;
    view->popup_anchor_off = anchor_off;
    view->popup_hl_start = word_start;
    view->popup_hl_end = word_end;
    wui_tk_widget_invalidate_flags(&view->widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
}

void wsap_editor_view_dismiss_hover(wsap_editor_view *view)
{
    if (!view) return;
    view->hover_has_sent = false;
    view->hover_pending = false;
    view->blame_hover_pending = false;
    if (view->popup_is_hover && view->popup_mode == WSAP_POPUP_TEXT) {
        bool was_visible = view->popup_visible || view->popup_hl_end > view->popup_hl_start;
        view->popup_visible = false;
        clear_popup_anchor(view);
        if (was_visible) {
            wui_tk_widget_invalidate_flags(&view->widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
        }
    }
}

void wsap_editor_view_show_items(struct wsap_editor_view *ev,
                                 enum wsap_popup_mode mode,
                                 const struct wsap_popup_item *items,
                                 size_t count,
                                 wsap_popup_accept_cb on_accept, void *ud)
{
    if (!ev) return;
    if (mode == WSAP_POPUP_TEXT || !items || count == 0u) {
        wsap_editor_view_popup_dismiss(ev);
        return;
    }
    if (count > SIZE_MAX / sizeof(*items)) return;
    size_t size = count * sizeof(*items);
    for (size_t i = 0; i < count; ++i) {
        const char *strings[] = {items[i].label, items[i].detail, items[i].filter_text};
        for (size_t k = 0; k < 3; ++k) {
            if (!strings[k]) continue;
            size_t length = strlen(strings[k]) + 1;
            if (length > SIZE_MAX - size) return;
            size += length;
        }
    }
    struct wsap_popup_item *copy = malloc(size);
    if (!copy) return;
    char *dst = (char *)(copy + count);
    for (size_t i = 0; i < count; ++i) {
        copy[i] = items[i];
        const char **strings[] = {&copy[i].label, &copy[i].detail, &copy[i].filter_text};
        for (size_t k = 0; k < 3; ++k) {
            const char *src = *strings[k];
            if (!src) continue;
            size_t length = strlen(src) + 1;
            *strings[k] = memcpy(dst, src, length);
            dst += length;
        }
    }
    wsap_editor_view_take_items(ev, mode, copy, count, on_accept, ud, NULL);
}

void wsap_editor_view_take_items(wsap_editor_view *ev, enum wsap_popup_mode mode,
                                 struct wsap_popup_item *items, size_t count,
                                 wsap_popup_accept_cb on_accept, void *ud,
                                 void (*release)(void *ud))
{
    size_t *filt = ev && items && count && mode != WSAP_POPUP_TEXT
        ? calloc(count, sizeof(*filt)) : NULL;
    if (!filt) {
        free(items);
        if (release) release(ud);
        wsap_editor_view_popup_dismiss(ev);
        return;
    }
    for (size_t i = 0; i < count; ++i) {
        if (!items[i].label) items[i].label = "";
        if (!items[i].detail) items[i].detail = "";
        if (!items[i].filter_text || !*items[i].filter_text) items[i].filter_text = items[i].label;
    }
    popup_clear_interactive(ev);
    clear_popup_anchor(ev);
    ev->hover_pending = false;
    ev->blame_hover_pending = false;
    ev->popup_items = items;
    ev->popup_release = release;
    ev->popup_item_count = count;
    ev->popup_filtered = filt;
    ev->popup_filtered_count = 0u;
    ev->popup_mode = mode;
    ev->popup_on_accept = on_accept;
    ev->popup_accept_ud = ud;
    ev->popup_visible = true;
    ev->popup_is_hover = false;

    const struct wsap_cursor *pc = wsap_cursors_primary_const(&ev->cursors);
    uint64_t head = pc ? pc->head : 0u;
    uint32_t pline = 0u;
    if (ev->doc) {
        (void)editor_text_locate(editor_document_text(ev->doc), head, &pline, NULL);
    }
    ev->popup_has_anchor = true;
    ev->popup_anchor_line = pline;
    ev->popup_anchor_off = head;

    if (mode == WSAP_POPUP_COMPLETIONS && ev->doc) {
        const struct editor_text *txt = editor_document_text(ev->doc);
        uint64_t anchor = head;
        while (anchor > 0u) {
            char c = '\0';
            editor_text_copy(txt, anchor - 1u, 1u, &c);
            if (!is_ident_ascii((unsigned char)c)) {
                break;
            }
            anchor--;
        }
        ev->popup_filter_anchor = anchor;
        ev->popup_filter_anchor_valid = true;
        ev->popup_anchor_off = anchor;
    }
    popup_refilter_items(ev, true);
    wui_tk_widget_invalidate_flags(&ev->widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
}

void wsap_editor_view_set_item_preview(struct wsap_editor_view *ev,
                                       wsap_popup_preview_cb load, void *ud)
{
    if (!wsap_editor_view_popup_is_interactive(ev)) return;
    clear_item_preview(&ev->item_preview);
    ev->item_preview.load = load;
    ev->item_preview.ud = ud;
    wui_tk_widget_invalidate_flags(&ev->widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
}

bool wsap_editor_view_popup_is_interactive(const struct wsap_editor_view *ev)
{
    return ev && ev->popup_visible && ev->popup_mode != WSAP_POPUP_TEXT &&
           ev->popup_filtered_count > 0u && ev->popup_items && ev->popup_filtered;
}

void wsap_editor_view_popup_move(struct wsap_editor_view *ev, int delta)
{
    if (!wsap_editor_view_popup_is_interactive(ev)) return;
    size_t count = ev->popup_filtered_count;
    if (delta == INT_MIN) {
        ev->popup_selected = 0u;
    } else if (delta == INT_MAX) {
        ev->popup_selected = count - 1u;
    } else {
        int64_t next = (int64_t)ev->popup_selected + (int64_t)delta;
        if (next < 0) next = 0;
        if ((size_t)next >= count) next = (int64_t)(count - 1u);
        ev->popup_selected = (size_t)next;
    }
    ev->popup_hover_valid = false;
    popup_ensure_selected_visible(ev);
    wui_tk_widget_invalidate_flags(&ev->widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
}

bool wsap_editor_view_popup_accept(struct wsap_editor_view *ev, bool replace_word)
{
    if (!wsap_editor_view_popup_is_interactive(ev)) return false;
    struct wsap_popup_item *items = ev->popup_items;
    size_t selected = ev->popup_filtered[ev->popup_selected];
    void (*release)(void *) = ev->popup_release;
    ev->popup_items = NULL;
    ev->popup_release = NULL;
    enum wsap_popup_mode mode = ev->popup_mode;
    wsap_popup_accept_cb cb = ev->popup_on_accept;
    void *ud = ev->popup_accept_ud;
    wsap_editor_view_popup_dismiss(ev);
    if (cb) cb(ud, mode, &items[selected], replace_word);
    free(items);
    if (release) release(ud);
    return cb != NULL;
}

void wsap_editor_view_popup_dismiss(struct wsap_editor_view *ev)
{
    if (!ev) return;
    bool was_open = (ev->popup_mode != WSAP_POPUP_TEXT) || ev->popup_items != NULL;
    popup_clear_interactive(ev);
    if (was_open) {
        ev->popup_visible = false;
        clear_popup_anchor(ev);
        wui_tk_widget_invalidate_flags(&ev->widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
    }
}

void wsap_editor_view_set_completion_trigger_cb(struct wsap_editor_view *ev,
                                                wsap_popup_trigger_cb cb,
                                                void *ud)
{
    if (!ev) return;
    ev->on_completion_trigger = cb;
    ev->completion_trigger_ud = ud;
}

void wsap_editor_view_set_code_action_cb(struct wsap_editor_view *ev,
                                         wsap_code_action_click_cb cb,
                                         void *ud)
{
    if (!ev) return;
    ev->on_code_action_click = cb;
    ev->code_action_ud = ud;
}

void wsap_editor_view_set_has_code_actions(struct wsap_editor_view *ev,
                                           bool has_actions)
{
    if (!ev) return;
    if (ev->has_code_actions != has_actions) {
        ev->has_code_actions = has_actions;
        wui_tk_widget_invalidate_flags(&ev->widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
    }
}

static int compare_fold_candidates(const void *a, const void *b)
{
    const struct wsap_fold_candidate *x = a;
    const struct wsap_fold_candidate *y = b;
    if (x->start_line != y->start_line) {
        return x->start_line < y->start_line ? -1 : 1;
    }
    if (x->end_line != y->end_line) {
        return x->end_line > y->end_line ? -1 : 1;
    }
    return 0;
}

void wsap_editor_view_set_fold_candidates(struct wsap_editor_view *ev,
                                          const struct wsap_fold_candidate *cands,
                                          size_t count)
{
    if (!ev) return;
    free(ev->fold_candidates);
    ev->fold_candidates = NULL;
    ev->fold_candidate_count = 0u;
    ev->fold_cand_gen++;
    if (cands && count > 0u && count <= SIZE_MAX / sizeof(*cands)) {
        struct wsap_fold_candidate *copy = malloc(count * sizeof(*copy));
        if (copy) {
            size_t valid = 0u;
            for (size_t i = 0u; i < count; i++) {
                if (cands[i].end_line > cands[i].start_line) {
                    copy[valid++] = cands[i];
                }
            }
            if (valid > 1u) {
                qsort(copy, valid, sizeof(*copy), compare_fold_candidates);
            }
            /* Deduplicate equal start_line keeping the longest range (first after sort). */
            size_t out = 0u;
            for (size_t i = 0u; i < valid; i++) {
                if (out == 0u || copy[i].start_line != copy[out - 1u].start_line) {
                    copy[out++] = copy[i];
                }
            }
            if (out > 0u) {
                ev->fold_candidates = copy;
                ev->fold_candidate_count = out;
            } else {
                free(copy);
            }
        }
    }
    wui_tk_widget_invalidate_flags(&ev->widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
}

void wsap_editor_view_set_show_minimap(struct wsap_editor_view *ev, bool show)
{
    if (!ev) return;
    if (editor_document_large_file(ev->doc)) show = false;
    if (ev->show_minimap != show) {
        ev->show_minimap = show;
        ev->cached_wrap_rows_valid = false;
        if (!show) {
            hide_minimap(ev);
            wsap_editor_view_drop_minimap_bitmap(ev);
        }
        wui_tk_widget_invalidate_flags(&ev->widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
    }
}

bool wsap_editor_view_show_minimap(const struct wsap_editor_view *ev)
{
    return ev ? ev->show_minimap : false;
}

void wsap_editor_view_insert_text(struct wsap_editor_view *ev,
                                  const char *utf8, size_t len)
{
    if (!ev || !ev->doc || ev->read_only || !utf8 || len == 0u) {
        return;
    }
    ev->hover_pending = false;
    ev->hover_has_sent = false;
    ev->blame_hover_pending = false;
    ev->ctrl_link_active = false;
    ev->ctrl_link_start = 0u;
    ev->ctrl_link_end = 0u;
    wsap_editor_view_popup_dismiss(ev);
    ev->popup_visible = false;
    clear_popup_anchor(ev);
    editor_document_break_undo(ev->doc);
    wsap_edit_insert(&ev->cursors, ev->doc, utf8, len);
    wsap_editor_view_notify_change(ev);
    wsap_editor_view_refresh_caret(ev);
}

void wsap_editor_view_show_debug_hover(struct wsap_editor_view *ev,
                                       const char *expr, const char *value,
                                       bool expandable)
{
    if (!ev || !ev->doc) {
        return;
    }
    uint32_t anchor_line = ev->popup_has_anchor ? ev->popup_anchor_line : ev->hover_line;
    uint64_t anchor_off = ev->popup_has_anchor ? ev->popup_anchor_off : ev->hover_off;
    uint64_t hl_s = ev->popup_has_anchor ? ev->popup_hl_start : ev->hover_word_start;
    uint64_t hl_e = ev->popup_has_anchor ? ev->popup_hl_end : ev->hover_word_end;
    if (!ev->popup_has_anchor && !ev->hover_has_sent && !ev->hover_pending) {
        const struct wsap_cursor *pc = wsap_cursors_primary_const(&ev->cursors);
        anchor_off = pc ? pc->head : 0u;
        editor_text_locate(editor_document_text(ev->doc), anchor_off, &anchor_line, NULL);
        hl_s = 0u;
        hl_e = 0u;
    }
    ev->hover_pending = false;
    ev->blame_hover_pending = false;
    popup_clear_interactive(ev);
    clear_popup_anchor(ev);

    snprintf(ev->debug_hover_expr, sizeof(ev->debug_hover_expr), "%s", expr ? expr : "");
    snprintf(ev->debug_hover_value, sizeof(ev->debug_hover_value), "%s", value ? value : "");
    snprintf(ev->popup_title, sizeof(ev->popup_title), "%s", ev->debug_hover_expr);
    rebuild_popup_text(ev, WSAP_NO_DIAGNOSTICS, ev->debug_hover_value, NULL);
    ev->debug_hover_active = true;
    ev->debug_hover_expandable = expandable;
    ev->debug_hover_expanded = false;
    ev->debug_hover_selected = 0;
    ev->popup_visible = true;
    ev->popup_is_hover = true;
    ev->popup_has_anchor = true;
    ev->popup_anchor_line = anchor_line;
    ev->popup_anchor_off = anchor_off;
    ev->popup_hl_start = hl_s;
    ev->popup_hl_end = hl_e;
    wui_tk_widget_invalidate_flags(&ev->widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
}

void wsap_editor_view_debug_hover_move(struct wsap_editor_view *ev, int delta)
{
    if (!ev || !ev->popup_visible || !ev->debug_hover_active) {
        return;
    }
    struct debug_hover_row rows[WSAP_DEBUG_HOVER_MAX_ROWS];
    int row_count = debug_hover_build_rows(ev, rows);
    if (row_count <= 0) {
        return;
    }
    int next = ev->debug_hover_selected;
    if (delta == INT_MIN) {
        next = 0;
    } else if (delta == INT_MAX) {
        next = row_count - 1;
    } else {
        int64_t sum = (int64_t)next + (int64_t)delta;
        if (sum < 0) next = 0;
        else if (sum >= row_count) next = row_count - 1;
        else next = (int)sum;
    }
    if (next != ev->debug_hover_selected) {
        ev->debug_hover_selected = next;
        wui_tk_widget_invalidate_flags(&ev->widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
    }
}

void wsap_editor_view_debug_hover_expand(struct wsap_editor_view *ev,
                                         bool expand)
{
    if (!ev || !ev->popup_visible || !ev->debug_hover_active ||
        !ev->debug_hover_expandable) {
        return;
    }
    if (ev->debug_hover_expanded == expand) {
        return;
    }
    ev->debug_hover_expanded = expand;
    if (!expand) {
        ev->debug_hover_selected = 0;
    }
    wui_tk_widget_invalidate_flags(&ev->widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
}
