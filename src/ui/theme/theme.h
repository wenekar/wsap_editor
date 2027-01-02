#ifndef WSAP_UI_THEME_H
#define WSAP_UI_THEME_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <wui_tk/color.h>
#include <wui_tk/css.h>
#include <wui_tk/desktop.h>
#include <wsap_vtcore/wsap_vtcore.h>

/* Color palette and syntax token table defining one IDE visual theme. */
typedef struct wsap_theme {
    const char *name;
    const char *key; /* Persistent identifier for imported themes, NULL for built-ins. */
    bool dark;

    wui_tk_color bg;
    wui_tk_color surface;
    wui_tk_color panel;
    wui_tk_color elevated;
    wui_tk_color border;
    wui_tk_color fg;
    wui_tk_color fg_muted;
    wui_tk_color accent;
    wui_tk_color accent_hover;
    wui_tk_color accent_fg;
    wui_tk_color hover;
    wui_tk_color active;
    wui_tk_color selection;
    wui_tk_color find_match;
    wui_tk_color find_active;
    wui_tk_color line_active;
    wui_tk_color gutter_fg;
    wui_tk_color gutter_active_fg;
    wui_tk_color caret;
    wui_tk_color error;
    wui_tk_color warning;
    wui_tk_color info;
    wui_tk_color hint;
    wui_tk_color git_added;
    wui_tk_color git_modified;
    wui_tk_color git_deleted;
    /* Optional gutter and overview colors, falling back to the file statuses. */
    wui_tk_color diff_added;
    wui_tk_color diff_modified;
    wui_tk_color diff_deleted;
    wui_tk_color whitespace;

    /* Syntax colors indexed by wsap_tok_kind (0..19). */
    wui_tk_color tok[20];
    /* ANSI 16-color terminal palette (0xAARRGGBB). */
    uint32_t ansi[16];
} wsap_theme;

/* Returns the number of built-in themes. */
size_t wsap_theme_count(void);

/* Returns the built-in theme at index, or NULL when index is out of range. */
const wsap_theme *wsap_theme_at(size_t index);

/* Finds a built-in theme by case-insensitive name, falling back to One Dark. */
const wsap_theme *wsap_theme_find(const char *name);

/* Builds an editor theme from the supplied desktop palette. Requires both
 * arguments. The result contains only values and static string pointers. */
void wsap_theme_from_desktop(const wui_tk_desktop_theme *desktop, wsap_theme *out);

/* Returns the matching light or dark counterpart theme for ToggleMode. */
const wsap_theme *wsap_theme_toggle_mode(const wsap_theme *current);

/* Initializes out_sheet (which must be zero-initialized or already initialized)
 * with core rules, theme custom properties, and seamless IDE layout styling.
 * Caller releases out_sheet with wui_tk_css_sheet_destroy(). Returns true on
 * success. */
bool wsap_theme_build_css(const wsap_theme *theme,
                          const char *ui_font_family,
                          float ui_font_size_px,
                          wui_tk_css_sheet *out_sheet);

/* Builds the same sheet with a separate family for code in dialogs. */
bool wsap_theme_build_css_with_fonts(const wsap_theme *theme, const char *ui_font_family,
                                     float ui_font_size_px, const char *buffer_font_family,
                                     wui_tk_css_sheet *out_sheet);

/* Returns whether a family can be embedded in a quoted CSS declaration. */
bool wsap_font_family_valid(const char *name);

/* Populates out with wsap_vtcore terminal colors matching theme. */
void wsap_theme_fill_vtcore(const wsap_theme *theme,
                            struct wsap_vtcore_theme *out);

#endif /* WSAP_UI_THEME_H */
