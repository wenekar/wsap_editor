#include "ui/font/picker.h"

#include <float.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include <wui_tk/custom.h>
#include <wui_tk/render.h>

#include "ui/modals.h"
#include "ui/theme/theme.h"

enum { SIZE_ROW = 46, PREVIEW_HEIGHT = 146 };

typedef struct font_sample {
    uint32_t *pixels;
    wui_tk_vec2i size;
    wui_tk_rect2i crop;
    uint64_t generation, epoch;
    float scale, logical;
    wui_tk_color fg, bg;
} font_sample;

typedef struct font_control {
    wui_tk_widget widget;
    wsap_font_picker draft;
    wsap_ide *ide;
    wui_tk_button *align, *units[2];
    int maximum;
    size_t number_length;
    float suggestion;
    wui_tk_font_role role;
    char family[sizeof(((wui_tk_css_style *)0)->font_family)];
    font_sample sample;
} font_control;

wsap_font_setting wsap_font_picker_setting(wsap_settings *settings, wsap_modal_kind kind)
{
    if (!settings) return (wsap_font_setting){0};
    switch (kind) {
    case WSAP_MODAL_UI_FONT:
        return (wsap_font_setting){
            &settings->ui_font_family, &settings->ui_font_size, &settings->ui_font_unit,
        };
    case WSAP_MODAL_BUFFER_FONT:
        return (wsap_font_setting){
            &settings->buffer_font_family, &settings->buffer_font_size, &settings->buffer_font_unit,
        };
    case WSAP_MODAL_TERMINAL_FONT:
        return (wsap_font_setting){
            &settings->terminal_font_family, &settings->terminal_font_size, &settings->terminal_font_unit,
        };
    default:
        return (wsap_font_setting){0};
    }
}

const char *wsap_font_family_label(wsap_modal_kind kind, const char *family)
{
    if (kind == WSAP_MODAL_UI_FONT) {
        return family && *family && strcmp(family, "sans-serif") ? family : "System Sans";
    }
    return family && *family && strcmp(family, "monospace") ? family : "Default Monospace";
}

static bool has_mode(const wui_tk_enum_name *names, int value)
{
    while (names->name && names->value != value) names++;
    return names->name != NULL;
}

wui_tk_font_hint_style wsap_font_hint_style(enum wsap_font_hinting hinting)
{
    wui_tk_font_hint_style style = hinting == WSAP_FONT_HINTING_NONE ? WUI_TK_FONT_HINT_NONE :
                                   hinting == WSAP_FONT_HINTING_SLIGHT ? WUI_TK_FONT_HINT_SLIGHT :
                                   hinting == WSAP_FONT_HINTING_FULL ? WUI_TK_FONT_HINT_FULL :
                                   WUI_TK_FONT_HINT_AUTO;
    wui_tk_font_raster_modes modes;
    bool supported = wui_tk_font_get_raster_modes(&modes) == WUI_TK_OK && has_mode(modes.hinting, style);
    return supported ? style : WUI_TK_FONT_HINT_AUTO;
}

wui_tk_font_aa_mode wsap_font_aa_mode(enum wsap_font_antialiasing antialiasing)
{
    static const wui_tk_font_aa_mode values[] = {
        [WSAP_FONT_ANTIALIASING_AUTO] = WUI_TK_FONT_AA_AUTO,
        [WSAP_FONT_ANTIALIASING_NONE] = WUI_TK_FONT_AA_MONO,
#ifndef __APPLE__ /* Core Text draws Auto in grayscale. */
        [WSAP_FONT_ANTIALIASING_GRAYSCALE] = WUI_TK_FONT_AA_GRAYSCALE,
#endif
        [WSAP_FONT_ANTIALIASING_RGB] = WUI_TK_FONT_AA_RGB,
        [WSAP_FONT_ANTIALIASING_BGR] = WUI_TK_FONT_AA_BGR,
        [WSAP_FONT_ANTIALIASING_VRGB] = WUI_TK_FONT_AA_VRGB,
        [WSAP_FONT_ANTIALIASING_VBGR] = WUI_TK_FONT_AA_VBGR,
    };
    wui_tk_font_raster_modes modes;
    if ((size_t)antialiasing >= sizeof(values) / sizeof(*values) ||
        wui_tk_font_get_raster_modes(&modes) != WUI_TK_OK ||
        !has_mode(modes.antialias, values[antialiasing])) return WUI_TK_FONT_AA_AUTO;
    return values[antialiasing];
}

/* Decimal input and nonterminating scale ratios can differ from the
 * displayed integer by a few units in the last place. */
static float device_size(float size, float scale)
{
    float px = size * scale;
    float nearest = roundf(px);
    return fabsf(nearest - px) <= px * (8 * FLT_EPSILON) ? nearest : px;
}

/* Round in device space. Clamp to whole pixels inside the role's size
 * range before converting back, including at fractional display scales. */
static float aligned_size(const font_control *control)
{
    if (!control->draft.valid || !control->family[0]) return 0;
    float scale = wui_tk_widget_scale(&control->widget);
    float px = device_size(control->draft.size, scale);
    float nearest = roundf(px);
    if (!isfinite(px) || nearest == px) return 0;
    float low = ceilf(device_size(WSAP_MIN_FONT_SIZE, scale));
    float high = floorf(device_size((float)control->maximum, scale));
    if (high < low || high < 1) return 0;
    return wui_tk_clamp_f(nearest, low, high) / scale;
}

static void update_alignment(wui_tk_widget *widget)
{
    font_control *control = WUI_TK_CONTAINER_OF(widget, font_control, widget);
    float size = aligned_size(control);
    if (!size && !control->suggestion) return;
    bool visible = control->suggestion > 0;
    control->suggestion = size;
    if (size > 0) {
        char action[40] = "Use ";
        wsap_font_size_format(action + 4, sizeof(action) - 4, size, control->draft.unit, true);
        wui_tk_button_set_text(control->align, action);
    }
    if (visible != (size > 0)) {
        wui_tk_widget_set_hidden(wui_tk_button_widget(control->align), !size);
        wui_tk_widget_invalidate_flags(widget, WUI_TK_WIDGET_INVALIDATE_MEASURE);
    }
}

void wsap_font_picker_select(wsap_font_picker *picker, const char *family)
{
    font_control *control = WUI_TK_CONTAINER_OF(picker, font_control, draft);
    if (!family) family = "";
    if (!strcmp(control->family, family)) return;
    snprintf(control->family, sizeof(control->family), "%s", family);
    control->sample.logical = 0;
    update_alignment(&control->widget);
    wui_tk_widget_invalidate_flags(&control->widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
}

static void show_unit(font_control *control)
{
    wsap_font_unit unit = control->draft.unit;
    wui_tk_widget_set_accessible_name(wui_tk_input_widget(control->draft.input),
        unit == WSAP_FONT_PT ? "Font size in points" : "Font size in pixels");
    for (unsigned i = 0; i < 2; ++i) {
        wui_tk_widget *button = wui_tk_button_widget(control->units[i]);
        bool current = (wsap_font_unit)i == unit;
        wui_tk_widget_set_class(button, current ? "ide-btn-compact ide-font-unit active"
                                                : "ide-btn-compact ide-font-unit");
        wui_tk_widget_set_focusable(button, !current);
        wui_tk_widget_set_accessible_description(button, current ? "Selected" : NULL);
    }
}

static void set_size(font_control *control, bool valid, float px, wsap_font_unit unit)
{
    wsap_font_picker *draft = &control->draft;
    bool changed = draft->valid != valid || (valid && draft->size != px);
    if (!changed && unit == draft->unit) return;
    if (unit != draft->unit) {
        draft->unit = unit;
        show_unit(control);
    }
    draft->valid = valid;
    if (valid) draft->size = px;
    wui_tk_widget_set_accessible_invalid(wui_tk_input_widget(draft->input), !valid);
    update_alignment(&control->widget);
    wui_tk_widget_invalidate_flags(&control->widget, WUI_TK_WIDGET_INVALIDATE_PAINT);
    if (changed) wsap_modals_refresh(control->ide);
}

static void read_size(font_control *control, wsap_font_unit unit)
{
    const char *text = wui_tk_input_text(control->draft.input);
    wsap_font_size size = wsap_font_size_parse(text, control->maximum, unit);
    control->number_length = size.number_length;
    set_size(control, size.px > 0, size.px, size.unit);
}

static void size_changed(wui_tk_input *input, void *data)
{
    (void)input;
    font_control *control = data;
    read_size(control, control->draft.unit);
}

static void display_size(font_control *control, float px, wsap_font_unit unit)
{
    /* Never reparse a rounded label when changing units. A repeating decimal
     * would otherwise shift the requested size after a few conversions. */
    char value[32];
    wsap_font_size_format(value, sizeof(value), px, unit, false);
    if (wui_tk_input_set_text(control->draft.input, value) != WUI_TK_OK) return;
    set_size(control, true, px, unit);
    wsap_font_picker_focus(&control->draft);
}

static void change_unit(wui_tk_button *button, void *data)
{
    font_control *control = data;
    wsap_font_unit unit = button == control->units[WSAP_FONT_PT] ? WSAP_FONT_PT : WSAP_FONT_PX;
    if (control->draft.valid) {
        display_size(control, control->draft.size, unit);
    } else {
        /* Reinterpret the number in the new unit. A typed suffix would
         * otherwise override the button, for example when fixing 40 pt. */
        if (control->number_length) {
            wui_tk_input *input = control->draft.input;
            char *number = strndup(wui_tk_input_text(input), control->number_length);
            if (!number) return;
            wui_tk_status result = wui_tk_input_set_text(input, number);
            free(number);
            if (result != WUI_TK_OK) return;
        }
        read_size(control, unit);
        wsap_font_picker_focus(&control->draft);
    }
}

static void use_aligned_size(wui_tk_button *button, void *data)
{
    (void)button;
    font_control *control = data;
    if (control->suggestion)
        display_size(control, control->suggestion, control->draft.unit);
}

static void size_submitted(wui_tk_input *input, void *data)
{
    (void)input;
    wsap_modals_confirm(data, false);
}

void wsap_font_picker_focus(wsap_font_picker *picker)
{
    if (!picker) return;
    wui_tk_widget_focus(wui_tk_input_widget(picker->input));
    wui_tk_input_select_all(picker->input);
}

static wui_tk_vec2f size_measure(const wui_tk_widget *widget, wui_tk_constraintsf limits)
{
    const font_control *control = WUI_TK_CONTAINER_OF(widget, font_control, widget);
    float h = SIZE_ROW;
    if (control->suggestion) h += PREVIEW_HEIGHT;
    return (wui_tk_vec2f){ limits.min.x, fminf(h, limits.max.y) };
}

typedef struct size_row {
    float field_x, field_width, units_x, unit_width, info_x, action_x;
} size_row;

static size_row size_positions(float width, bool suggestion)
{
    bool narrow = width < 356;
    float field = narrow ? 8.0f : 46.0f;
    float button = narrow ? 27.0f : 34.0f;
    float action = width - (suggestion ? (narrow ? 122.0f : 146.0f) : 12.0f);
    float available = action - field - (2 * button + 18);
    /* Leave room for a two-decimal size and the caret before shrinking
     * the alignment button. */
    float input = wui_tk_clamp_f(available, 66, 88);
    float units = field + input + 6;
    float info = units + 2 * button + 16;
    return (size_row){ field, input, units, button, info, fmaxf(action, info - 6) };
}

static void size_layout(wui_tk_widget *widget, wui_tk_rect2f bounds)
{
    font_control *control = WUI_TK_CONTAINER_OF(widget, font_control, widget);
    size_row row = size_positions(bounds.width, control->suggestion > 0);
    wui_tk_custom_place_child(wui_tk_input_widget(control->draft.input),
                              (wui_tk_rect2f){ row.field_x, 8, row.field_width, 30 });
    for (unsigned i = 0; i < 2; ++i) {
        float x = row.units_x + (row.unit_width + 4) * i;
        wui_tk_custom_place_child(wui_tk_button_widget(control->units[i]),
                                  (wui_tk_rect2f){ x, 8, row.unit_width, 30 });
    }
    if (control->suggestion)
        wui_tk_custom_place_child(wui_tk_button_widget(control->align),
            (wui_tk_rect2f){ row.action_x, 8, fmaxf(0, bounds.width - row.action_x - 12), 30 });
}

static bool caption(const wui_tk_widget *widget, wui_tk_canvas *canvas, const char *text,
                    wui_tk_color color, wui_tk_rect2f rect)
{
    if (rect.width <= 0) return false;
    wui_tk_text_spec font = { .family = widget->style.font_family, .size = 13 };
    wui_tk_str label = wui_tk_str_from(text, strlen(text));
    if (wui_tk_widget_measure_text(widget, font, label).x > rect.width) return false;
    float opacity = wui_tk_css_effective_opacity(&widget->style);
    return wui_tk_canvas_text(canvas, rect, label, wui_tk_color_opacity(color, opacity), font);
}

/* Both rows use the same origin, line height, crop, and integer zoom.
 * Preserve the ink's displacement as well as its coverage. */
static wui_tk_rect2i sample_crop(const uint32_t *pixels, int width, int height, uint32_t bg)
{
    int left = width, top = height, right = 0, bottom = 0;
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            int i = y * width + x;
            if (pixels[i] == bg && pixels[i + width * height] == bg) continue;
            if (x < left) left = x;
            if (x > right) right = x;
            if (y < top) top = y;
            if (y > bottom) bottom = y;
        }
    }
    if (right < left) return (wui_tk_rect2i){0};
    return wui_tk_rect2i_intersect((wui_tk_rect2i){0, 0, width, height},
        (wui_tk_rect2i){left - 1, top - 1, right - left + 3, bottom - top + 3});
}

static bool render_samples(font_control *control, const wsap_theme *theme, float scale)
{
    wui_tk_font_session *fonts = control->ide->fonts;
    uint64_t epoch;
    if (!fonts || wui_tk_font_get_epoch(fonts, &epoch) != WUI_TK_OK) return false;
    font_sample *sample = &control->sample;
    if (sample->logical == control->draft.size && sample->scale == scale &&
        sample->epoch == epoch && wui_tk_color_eq(sample->fg, theme->fg) &&
        wui_tk_color_eq(sample->bg, theme->bg)) return true;

    float sizes[] = { control->draft.size * scale, roundf(control->suggestion * scale) };
    float em = fmaxf(sizes[0], sizes[1]);
    /* Bound both the allocation and the conversion from the window scale. */
    if (!(em > 0 && em <= 256)) return false;
    int width = (int)ceilf(4 * em) + 8;
    int height = (int)ceilf(1.7f * em) + 4;
    wui_tk_scene scene = {0};
    wui_tk_rect2f area = { 0, 0, (float)width, (float)(height * 2) };
    bool ok = wui_tk_scene_reset(&scene, area) == WUI_TK_OK;
    for (int i = 0; ok && i < 2; ++i) {
        wui_tk_scene_text_style style = {
            .family = control->family, .role = control->role,
            .size_px = sizes[i], .line_height_px = (float)height, .color = theme->fg,
        };
        wui_tk_rect2i bounds = { 4, i * height, width - 4, height };
        ok = wui_tk_scene_add_text_run_px(&scene, bounds, WUI_TK_LIT("Hint"), &style) == WUI_TK_OK;
    }
    int count = width * 2 * height;
    uint32_t *pixels = ok ? malloc((size_t)count * sizeof(*pixels)) : NULL;
    if (pixels) {
        uint32_t bg = wui_tk_color_to_argb32(theme->bg) | 0xff000000u;
        for (int i = 0; i < count; ++i) pixels[i] = bg;
        wui_tk_render_scene_cpu_clipped(&scene, fonts, NULL, pixels, width, 2 * height, width,
                                        (wui_tk_rect2i){ 0, 0, width, 2 * height });
        wui_tk_rect2i crop = sample_crop(pixels, width, height, bg);
        if (crop.width > 0) {
            static uint64_t generation;
            free(sample->pixels);
            *sample = (font_sample){
                .pixels = pixels, .size = { width, height }, .crop = crop,
                .generation = ++generation, .epoch = epoch, .scale = scale,
                .logical = control->draft.size, .fg = theme->fg, .bg = theme->bg,
            };
        } else {
            free(pixels);
            pixels = NULL;
        }
    }
    wui_tk_scene_destroy(&scene);
    return pixels != NULL;
}

static void paint_sample(wui_tk_paint_context *paint, const font_sample *sample, int index,
                         wui_tk_rect2i box, wui_tk_rect2i crop, int zoom, wui_tk_color lines)
{
    int w = crop.width * zoom, h = crop.height * zoom;
    int x = box.x + (box.width - w) / 2, y = box.y + (box.height - h) / 2;
    wui_tk_image_ref image = {
        .pixels = sample->pixels + index * sample->size.x * sample->size.y,
        .size = sample->size, .gen = sample->generation,
    };
    /* The canvas scales images with a linear filter. Sample the physical
     * bitmap directly to preserve a hard boundary between adjacent pixels. */
    float opacity = wui_tk_css_effective_opacity(&paint->widget->style);
    uint8_t alpha = (uint8_t)roundf(opacity * 255);
    if (!alpha) return;
    wui_tk_cpu_image_options options = { .uv = crop, .opacity = alpha };
    wui_tk_scene_add_cpu_image_rect_px(paint->scene, (wui_tk_rect2i){x, y, w, h}, &image, &options);
    if (zoom < 5) return;
    lines = wui_tk_color_opacity(lines, opacity);
    for (int dx = 0; dx <= w; dx += zoom)
        wui_tk_paint_rect(paint, (wui_tk_rect2i){x + dx, y, 1, h}, lines);
    for (int dy = 0; dy <= h; dy += zoom)
        wui_tk_paint_rect(paint, (wui_tk_rect2i){x, y + dy, w, 1}, lines);
}

static int paint_comparison(font_control *control, wui_tk_canvas *canvas, const wsap_theme *theme)
{
    const wui_tk_widget *widget = &control->widget;
    float scale = wui_tk_widget_scale(widget);
    float w = (canvas->bounds.width - 34) / 2, h = canvas->bounds.height - SIZE_ROW - 36;
    if (w < 16 || h < 14) return 0;
    if (!render_samples(control, theme, scale)) {
        caption(widget, canvas, "Pixel preview unavailable", theme->fg_muted,
                (wui_tk_rect2f){ 12, SIZE_ROW, canvas->bounds.width - 24, 26 });
        return 0;
    }
    const font_sample *sample = &control->sample;
    wui_tk_rect2i crop = sample->crop;
    int width = (int)((w - 10) * scale), height = (int)((h - 8) * scale);
    /* For large fonts in small windows, magnify the first strokes of both
     * words instead of shrinking a source pixel below two display pixels. */
    int zoom = wui_tk_max_i32(2, wui_tk_min_i32(width / crop.width, height / crop.height));
    crop.width = wui_tk_min_i32(crop.width, width / zoom);
    int rows = wui_tk_min_i32(crop.height, height / zoom);
    crop.y += (crop.height - rows) / 2;
    crop.height = rows;
    if (crop.width < 1 || crop.height < 1) return 0;
    float opacity = wui_tk_css_effective_opacity(&widget->style);
    /* The fractional label is wider. Use the same units on both cards. */
    enum { LABEL_FULL, LABEL_SHORT, LABEL_NUMBER } format = LABEL_FULL;
    for (int i = 0; i < 2; ++i) {
        float x = i ? w + 22 : 12;
        wui_tk_rect2f card = { x, SIZE_ROW, w, h };
        wui_tk_canvas_rounded_rect(canvas, card, 5, wui_tk_color_opacity(theme->bg, opacity));
        wui_tk_canvas_stroke(canvas, card, 5, 1, wui_tk_color_opacity(theme->border, opacity));
        paint_sample(canvas->pixels, sample, i, wui_tk_rect_to_px(scale, card), crop, zoom,
                     wui_tk_color_scale_alpha(theme->fg, 0.15f));
        float device = i ? roundf(control->suggestion * scale) : control->draft.size * scale;
        char label[80];
        const char *kind = i ? "Aligned" : "Fractional";
        wui_tk_rect2f rect = { x, SIZE_ROW + h, w, 29 };
        wui_tk_color color = i ? theme->accent : theme->fg;
        for (; format <= LABEL_NUMBER; ++format) {
            const char *unit = format == LABEL_SHORT ? "px" : "device px";
            const char *prefix = format == LABEL_NUMBER ? "" : kind;
            const char *space = format == LABEL_NUMBER ? "" : "  ";
            snprintf(label, sizeof(label), "%s%s%.7g %s", prefix, space, device, unit);
            if (caption(widget, canvas, label, color, rect)) break;
        }
    }
    return zoom;
}

static void size_paint(const wui_tk_widget *widget, wui_tk_canvas *canvas)
{
    font_control *control = WUI_TK_CONTAINER_OF((wui_tk_widget *)widget, font_control, widget);
    const wsap_theme *theme = control->ide->theme;
    if (!theme) theme = wsap_theme_at(0);
    float opacity = wui_tk_css_effective_opacity(&widget->style);
    if (opacity <= 0) return;
    float width = canvas->bounds.width;
    float scale = wui_tk_widget_scale(widget);
    size_row row = size_positions(width, control->suggestion > 0);
    if (row.field_x > 12)
        caption(widget, canvas, "Size", theme->fg, (wui_tk_rect2f){ 12, 0, 34, SIZE_ROW });
    char status[80], brief[40];
    if (!control->draft.valid) {
        wsap_font_unit unit = control->draft.unit;
        snprintf(brief, sizeof(brief), "%g to %g %s", wsap_font_from_px(WSAP_MIN_FONT_SIZE, unit),
                 wsap_font_from_px(control->maximum, unit), wsap_font_unit_name(unit));
        snprintf(status, sizeof(status), "Enter %s", brief);
    } else if (control->suggestion) {
        int zoom = paint_comparison(control, canvas, theme);
        snprintf(brief, sizeof(brief), "%g%%", scale * 100);
        if (zoom) snprintf(status, sizeof(status), "%s scale   ·   %d× zoom", brief, zoom);
        else snprintf(status, sizeof(status), "%s display scale", brief);
    } else {
        snprintf(brief, sizeof(brief), "%.7g device px", device_size(control->draft.size, scale));
        snprintf(status, sizeof(status), "%s at %g%%", brief, scale * 100);
    }
    wui_tk_color color = control->draft.valid ? theme->fg_muted : theme->error;
    wui_tk_rect2f rect = { row.info_x, 0, row.action_x - row.info_x - 6, SIZE_ROW };
    if (!caption(widget, canvas, status, color, rect))
        caption(widget, canvas, brief, color, rect);
    wui_tk_canvas_rect(canvas, (wui_tk_rect2f){ 0, canvas->bounds.height - 1, width, 1 },
                       wui_tk_color_opacity(theme->border, opacity));
}

static void size_destroy(wui_tk_widget *widget)
{
    font_control *control = WUI_TK_CONTAINER_OF(widget, font_control, widget);
    free(control->sample.pixels);
}

static const wui_tk_widget_ops SIZE_OPS = {
    .name = "wsap_font_size",
    .measure = size_measure,
    .layout = size_layout,
    .paint = size_paint,
    .destroy = size_destroy,
    .style_changed = update_alignment,
    .clip_children = true,
};

wsap_font_picker *wsap_font_picker_new(wui_tk_widget *parent, wsap_ide *ide, float size,
                                       wsap_font_unit unit)
{
    font_control *control = calloc(1, sizeof(*control));
    if (!control) return NULL;
    bool ui = ide->modal_kind == WSAP_MODAL_UI_FONT;
    control->ide = ide;
    control->draft.size = size;
    control->draft.unit = unit;
    control->draft.valid = true;
    control->maximum = ui ? WSAP_MAX_UI_FONT_SIZE : WSAP_MAX_TEXT_FONT_SIZE;
    control->role = ui ? WUI_TK_FONT_REGULAR : WUI_TK_FONT_MONO;
    wui_tk_widget_init(&control->widget, &SIZE_OPS, control);
    control->widget.impl.owns_storage = true;
    wui_tk_widget_set_class(&control->widget, "ide-font-picker");
    char value[32];
    wsap_font_size_format(value, sizeof(value), size, unit, false);
    wui_tk_input *input = control->draft.input = wui_tk_input_new(&control->widget, value);
    /* Tab from the size field goes directly to the suggestion when visible. */
    control->align = wui_tk_button_new(&control->widget, "");
    control->units[WSAP_FONT_PX] = wui_tk_button_new(&control->widget, "px");
    control->units[WSAP_FONT_PT] = wui_tk_button_new(&control->widget, "pt");
    if (!input || !control->align || !control->units[0] || !control->units[1] ||
        !wui_tk_widget_add_child(parent, &control->widget)) {
        wui_tk_widget_destroy(&control->widget);
        return NULL;
    }
    for (unsigned i = 0; i < 2; ++i) {
        wui_tk_widget *button = wui_tk_button_widget(control->units[i]);
        const char *name = i == WSAP_FONT_PT ? "Points" : "Pixels";
        wui_tk_widget_set_accessible_name(button, name);
        wui_tk_widget_set_tooltip(button, name);
        wui_tk_button_on_click(control->units[i], change_unit, control);
    }
    show_unit(control);
    wui_tk_input_on_change(input, size_changed, control);
    wui_tk_input_on_submit(input, size_submitted, ide);
    wui_tk_widget *action = wui_tk_button_widget(control->align);
    wui_tk_widget_set_class(action, "ide-btn-compact ide-align-font");
    wui_tk_widget_set_tooltip(action, "Preview the nearest whole device pixel size");
    wui_tk_widget_set_hidden(action, true);
    wui_tk_button_on_click(control->align, use_aligned_size, control);
    return &control->draft;
}
