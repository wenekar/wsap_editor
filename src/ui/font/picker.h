#ifndef WSAP_UI_FONT_PICKER_H
#define WSAP_UI_FONT_PICKER_H

#include "ui/workspace.h"

/* Pointers to the settings for one font role. The settings own the fields. */
typedef struct wsap_font_setting {
    char **family;
    float *size;
    wsap_font_unit *unit;
} wsap_font_setting;

/* Returns the fields for a UI, buffer, or terminal font picker. A null
 * settings pointer or another modal kind yields three null pointers. */
wsap_font_setting wsap_font_picker_setting(wsap_settings *settings, wsap_modal_kind kind);

/* Returns the display name for a stored font family or its platform default. */
const char *wsap_font_family_label(wsap_modal_kind kind, const char *family);

/* Returns the toolkit style for a hinting setting, or WUI_TK_FONT_HINT_AUTO
 * for a style that the font backend does not support. */
wui_tk_font_hint_style wsap_font_hint_style(enum wsap_font_hinting hinting);

/* Returns the toolkit mode for an antialiasing setting, or WUI_TK_FONT_AA_AUTO
 * for a mode that the font backend does not support or draws like Auto. */
wui_tk_font_aa_mode wsap_font_aa_mode(enum wsap_font_antialiasing antialiasing);

/* Size draft owned by the font picker. Invalid input leaves the preview at
 * the last valid size and prevents confirmation. */
typedef struct wsap_font_picker {
    wui_tk_input *input;
    float size;
    wsap_font_unit unit;
    bool valid;
} wsap_font_picker;

/* Adds a size field displaying the logical pixel size in unit. The parent
 * owns the result. Returns NULL on allocation failure. */
wsap_font_picker *wsap_font_picker_new(wui_tk_widget *parent, wsap_ide *ide, float size,
                                       wsap_font_unit unit);

/* Copies the selected family for the pixel preview. Pass NULL when the
 * search has no matches. */
void wsap_font_picker_select(wsap_font_picker *picker, const char *family);

/* Focuses the size field and selects its contents. Accepts NULL. */
void wsap_font_picker_focus(wsap_font_picker *picker);

#endif
