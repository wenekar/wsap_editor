#ifndef WSAP_IDE_SETTINGS_H
#define WSAP_IDE_SETTINGS_H

#include "ide/font_size.h"
#include "ide/lsp/config.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct yyjson_val;

/* Persistent choice for users who follow the Linux desktop palette. */
#define WSAP_DESKTOP_THEME "Desktop"
#ifdef __linux__
#define WSAP_DEFAULT_THEME WSAP_DESKTOP_THEME
#else
#define WSAP_DEFAULT_THEME "One Dark"
#endif

/* Logical pixels, before display scaling. */
#define WSAP_DEFAULT_UI_FONT_SIZE 16
#define WSAP_DEFAULT_BUFFER_FONT_SIZE 15
#define WSAP_DEFAULT_TERMINAL_FONT_SIZE 14

/* Bitmask flags selecting individual metrics displayed in the FPS HUD overlay. */
enum wsap_fps_metric {
    WSAP_FPS_METRIC_FPS            = 1u << 0,
    WSAP_FPS_METRIC_FRAME_TIME     = 1u << 1,
    WSAP_FPS_METRIC_CPU_TIME       = 1u << 2,
    WSAP_FPS_METRIC_GPU_TIME       = 1u << 3,
    WSAP_FPS_METRIC_DISPLAY_TIME   = 1u << 4,
    WSAP_FPS_METRIC_PRESENT_TIME   = 1u << 5,
    WSAP_FPS_METRIC_INPUT_PRESENT  = 1u << 6,
    WSAP_FPS_METRIC_INPUT_SCREEN   = 1u << 7,
    WSAP_FPS_METRIC_FRAME_COUNT    = 1u << 8,
    WSAP_FPS_METRIC_SLOW_FRAMES    = 1u << 9,
    WSAP_FPS_METRIC_PACING_JITTER  = 1u << 10,
    WSAP_FPS_METRIC_GRAPH          = 1u << 11,
    WSAP_FPS_METRIC_RENDERER       = 1u << 12,
    WSAP_FPS_METRIC_SCENE_OPS      = 1u << 13,
    WSAP_FPS_METRIC_MEMORY_RSS     = 1u << 14,
    WSAP_FPS_METRIC_LSP_STATS      = 1u << 15,
    WSAP_FPS_METRIC_UPTIME         = 1u << 16,
    WSAP_FPS_METRIC_ONE_PCT_LOW    = 1u << 17,
};

#define WSAP_FPS_METRIC_DEFAULT ( \
    WSAP_FPS_METRIC_FPS | WSAP_FPS_METRIC_FRAME_TIME | \
    WSAP_FPS_METRIC_GRAPH | WSAP_FPS_METRIC_RENDERER)
#define WSAP_FPS_METRIC_ALL ((1u << 18) - 1u)

/* Named preset storing appearance and editing overrides selectable at runtime. */
typedef struct wsap_settings_profile {
    char *name;
    char *theme_name;
    bool dark_mode;
    float ui_font_size;
    float buffer_font_size;
    wsap_font_unit ui_font_unit;
    wsap_font_unit buffer_font_unit;
    bool vim_mode;
    bool soft_wrap;
    uint8_t line_numbers;
} wsap_settings_profile;

/* Spaces and tabs that get a visible marker. */
enum wsap_show_whitespaces {
    WSAP_SHOW_WHITESPACES_SELECTION = 0,
    WSAP_SHOW_WHITESPACES_NONE,
    WSAP_SHOW_WHITESPACES_ALL,
    WSAP_SHOW_WHITESPACES_BOUNDARY, /* All except single spaces between words. */
    WSAP_SHOW_WHITESPACES_TRAILING,
};

/* Alignment of letter strokes to the pixel grid in all text. */
enum wsap_font_hinting {
    WSAP_FONT_HINTING_AUTO = 0,
    WSAP_FONT_HINTING_NONE,
    WSAP_FONT_HINTING_SLIGHT,
    WSAP_FONT_HINTING_FULL,
};

/* Edge smoothing of all text. The four LCD modes name the order of the subpixels:
 * RGB and BGR run horizontally, and VRGB and VBGR run vertically. */
enum wsap_font_antialiasing {
    WSAP_FONT_ANTIALIASING_AUTO = 0,
    WSAP_FONT_ANTIALIASING_NONE,
    WSAP_FONT_ANTIALIASING_GRAYSCALE,
    WSAP_FONT_ANTIALIASING_RGB,
    WSAP_FONT_ANTIALIASING_BGR,
    WSAP_FONT_ANTIALIASING_VRGB,
    WSAP_FONT_ANTIALIASING_VBGR,
};

/* What the Vim commands use for the text that they copy and put. */
enum wsap_vim_style {
    /* The system clipboard. y, d, c, and x write it, and p reads it. */
    WSAP_VIM_STYLE_MODERN = 0,
    /* A register of its own, as in Vim. The clipboard keeps its text. */
    WSAP_VIM_STYLE_TRADITIONAL,
};

/* How indent guides or their backgrounds pick a color. */
enum wsap_guide_coloring {
    WSAP_GUIDE_COLORING_DISABLED = 0,
    WSAP_GUIDE_COLORING_FIXED,        /* One color for every depth. */
    WSAP_GUIDE_COLORING_INDENT_AWARE, /* A color per depth. */
};

#define WSAP_GUIDE_MAX_WIDTH 10u

/* Vertical lines that mark indentation levels. Widths are in logical pixels, from 1 to
 * WSAP_GUIDE_MAX_WIDTH. The active guide is the one of the block with the caret. */
typedef struct wsap_indent_guides {
    bool enabled;
    uint32_t line_width;
    uint32_t active_line_width;
    enum wsap_guide_coloring coloring;
    enum wsap_guide_coloring background_coloring; /* Never WSAP_GUIDE_COLORING_FIXED. */
} wsap_indent_guides;

#define WSAP_INDENT_GUIDES_DEFAULT ((wsap_indent_guides){ \
    .enabled = true, .line_width = 1u, .active_line_width = 1u, \
    .coloring = WSAP_GUIDE_COLORING_INDENT_AWARE, \
    .background_coloring = WSAP_GUIDE_COLORING_DISABLED })

/* Minimum preferred sidebar width in logical pixels, including the sash. */
#define WSAP_SIDE_DOCK_MIN_WIDTH 120.0f
/* Maximum preferred sidebar width in logical pixels, including the sash. */
#define WSAP_SIDE_DOCK_MAX_WIDTH 1200.0f
/* Initial width of the left sidebar in logical pixels. */
#define WSAP_LEFT_DOCK_DEFAULT_WIDTH 280.0f
/* Initial width of the right sidebar in logical pixels. */
#define WSAP_RIGHT_DOCK_DEFAULT_WIDTH 300.0f
/* Minimum preferred top or bottom dock height in logical pixels, including the sash. */
#define WSAP_BOTTOM_DOCK_MIN_HEIGHT 120.0f
/* Maximum preferred top or bottom dock height in logical pixels, including the sash. */
#define WSAP_BOTTOM_DOCK_MAX_HEIGHT 16384.0f
/* Initial height of the top and bottom docks in logical pixels. */
#define WSAP_BOTTOM_DOCK_DEFAULT_HEIGHT 220.0f

/* A project override for interpreter discovery. A NULL venv requests automatic detection. */
struct wsap_project_interpreter {
    char *root;
    char *venv;
};

/* Persisted IDE configuration loaded from and saved to settings.json. */
typedef struct wsap_settings {
    char *theme_name;
    bool dark_mode;
    char *ui_font_family;
    float ui_font_size;
    wsap_font_unit ui_font_unit;
    char *buffer_font_family;
    float buffer_font_size;
    wsap_font_unit buffer_font_unit;
    char *terminal_font_family;
    float terminal_font_size;
    wsap_font_unit terminal_font_unit;
    enum wsap_font_hinting font_hinting;
    enum wsap_font_antialiasing font_antialiasing;
    uint32_t tab_size;
    bool soft_tabs;
    bool soft_wrap;
    /* 0 = off, 1 = absolute, 2 = relative. */
    uint8_t line_numbers;
    bool inlay_hints;
    bool show_minimap;
    bool diff_split; /* Show diffs side by side. */
    bool finder_preview; /* Show a source preview next to finder results. */
    wsap_indent_guides indent_guides;
    enum wsap_show_whitespaces show_whitespaces;
    bool server_side_decorations;
    bool format_on_save;
    uint32_t autosave_ms;
    float left_dock_width;
    float right_dock_width;
    float bottom_dock_height;
    bool left_dock_open;
    bool right_dock_open;
    bool bottom_dock_open;
    char *left_dock_panel;
    char *profile_name;
    char *python_venv;
    struct wsap_project_interpreter *python_environments;
    size_t python_environment_count;
    char *icon_pack;
    bool lsp_enabled;
    struct wsap_lsp_configs lsp; /* Settings of single servers. */
    bool vim_mode;
    enum wsap_vim_style vim_style;
    bool zed_shortcuts;
    bool show_fps_overlay;
    uint32_t fps_overlay_flags;
    bool vsync;
    bool trust_all_worktrees;
    char **recent_projects;
    size_t recent_project_count;
    char **trusted_paths;
    size_t trusted_path_count;
    wsap_settings_profile *profiles;
    size_t profile_count;
    /* The last valid file distinguishes explicit changes from session overrides. */
    struct yyjson_doc *source;
} wsap_settings;

/* Initializes s with default configuration values. Call wsap_settings_clear to
 * release owned memory. */
void wsap_settings_init_defaults(wsap_settings *s);

/* Returns the borrowed project preference, falling back to python_venv.
 * A NULL or empty preference requests automatic discovery. */
const char *wsap_settings_python_venv(const wsap_settings *s, const char *root);

/* Saves a copy of the environment path for a canonical project root. With
 * no root, sets the global preference. A NULL venv enables auto-detection. */
bool wsap_settings_set_python_venv(wsap_settings *s, const char *root, const char *venv);

/* Releases all heap allocations owned by s and resets s to zero. Accepts NULL. */
void wsap_settings_clear(wsap_settings *s);

/* Returns a newly allocated path to $XDG_CONFIG_HOME/wsap_editor/settings.json
 * (falling back to ~/.config/wsap_editor/settings.json). Caller must free(). */
char *wsap_settings_config_path(void);

/* Returns a newly allocated path to the user session.json file. Caller must free(). */
char *wsap_settings_session_path(void);

/* Returns the recovery directory beside session.json. Caller frees the path. */
char *wsap_settings_recovery_dir(void);

/* Returns a newly allocated path to the user keymap.json file. Caller must free(). */
char *wsap_settings_keymap_path(void);

/* Returns a newly allocated path to the user tasks.json file. Caller must free(). */
char *wsap_settings_tasks_path(void);

/* Applies JSONC settings from path to s. Explicit fields override a selected
 * profile. Other omitted fields retain their values, except that a buffer
 * font size also sets an omitted terminal font size for older configurations.
 * Returns false if the file cannot be read or parsed. */
bool wsap_settings_load_file(wsap_settings *s, const char *path);

/* Serializes s as pretty JSON, creating parent directories and preserving
 * existing links. Updates the file snapshot on success. Returns false on failure. */
bool wsap_settings_save_file(wsap_settings *s, const char *path);

/* Transfers session overrides to the replacement settings for fields unchanged
 * on disk. Call before clearing current. Returns true if the left panel
 * preference changed and the workspace must reselect the panel. */
bool wsap_settings_merge_session(wsap_settings *next, wsap_settings *current);

/* Copies the recent_projects list from a settings or session object.
 * Preserves the current list when the property is missing or invalid. */
void wsap_settings_load_recent_projects(wsap_settings *s, const struct yyjson_val *root);

/* Loads settings from wsap_settings_config_path(). Returns false if unavailable. */
bool wsap_settings_load(wsap_settings *s);

/* Saves settings to wsap_settings_config_path(). Returns false on failure. */
bool wsap_settings_save(wsap_settings *s);

/* Adjusts the buffer size in its selected unit. Clamps to 8–48 logical pixels.
 * Zero restores the default size in the same unit. */
void wsap_settings_zoom_buffer(wsap_settings *s, float delta);

/* Adjusts the terminal size in its selected unit. Clamps to 8–48 logical pixels.
 * Zero restores the default size in the same unit. */
void wsap_settings_zoom_terminal(wsap_settings *s, float delta);

/* Adjusts the UI size in its selected unit. Clamps to 8–36 logical pixels.
 * Zero restores the default size in the same unit. */
void wsap_settings_zoom_ui(wsap_settings *s, float delta);

/* Toggles dark_mode between light and dark themes. */
void wsap_settings_toggle_mode(wsap_settings *s);

/* Copies a preset into s, preserving options outside the profile. Pass NULL
 * for the built-in defaults. Returns false without changes if s is NULL,
 * the preset has no name, or allocation fails. */
bool wsap_settings_apply_profile(wsap_settings *s, const wsap_settings_profile *profile);

/* Advances profile_name to the next entry in s->profiles and applies its
 * preset fields. Returns false when s has no profiles. */
bool wsap_settings_cycle_profile(wsap_settings *s);

/* Moves path to the front of recent_projects, deduplicating and capping at 20.
 * Returns false on invalid input or allocation failure. */
bool wsap_settings_add_recent_project(wsap_settings *s, const char *path);

/* Removes path from recent_projects if present. Returns true if removed. */
bool wsap_settings_remove_recent_project(wsap_settings *s, const char *path);

/* Adds path to trusted_paths when not already present. Returns false on error. */
bool wsap_settings_add_trusted_path(wsap_settings *s, const char *path);

/* Returns true when trust_all_worktrees is set or path matches or lies inside
 * an entry in trusted_paths. */
bool wsap_settings_is_path_trusted(const wsap_settings *s, const char *path);

#endif /* WSAP_IDE_SETTINGS_H */
