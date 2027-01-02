#define _XOPEN_SOURCE 700

#include "ide/settings.h"
#include "ide/config_file.h"

#ifdef _WIN32
#include <unistd.h>
#endif
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <yyjson.h>

#define WSAP_MAX_RECENT_PROJECTS 20u

static char *dup_str(const char *s)
{
    if (!s) {
        return NULL;
    }
    size_t n = strlen(s);
    char *out = malloc(n + 1u);
    if (!out) {
        return NULL;
    }
    memcpy(out, s, n + 1u);
    return out;
}

static bool set_str(char **slot, const char *val)
{
    char *copy = val ? dup_str(val) : NULL;
    if (val && !copy) {
        return false;
    }
    free(*slot);
    *slot = copy;
    return true;
}

static float clamp_f(float v, float lo, float hi)
{
    if (!isfinite(v) || v < lo) {
        return lo;
    }
    if (v > hi) {
        return hi;
    }
    return v;
}

static uint32_t clamp_u32(uint32_t v, uint32_t lo, uint32_t hi)
{
    if (v < lo) {
        return lo;
    }
    if (v > hi) {
        return hi;
    }
    return v;
}

static char *join_config_file(const char *filename)
{
    const char *xdg = getenv("XDG_CONFIG_HOME");
    char *base = NULL;
    if (xdg && xdg[0]) {
        base = dup_str(xdg);
    } else {
        const char *home = getenv("HOME");
        if (!home || !home[0]) {
            return NULL;
        }
        size_t len = strlen(home) + sizeof("/.config");
        base = malloc(len);
        if (!base) {
            return NULL;
        }
        snprintf(base, len, "%s/.config", home);
    }
    if (!base) {
        return NULL;
    }
    size_t blen = strlen(base);
    while (blen > 1u && base[blen - 1u] == '/') {
        base[--blen] = '\0';
    }
    size_t total = blen + sizeof("/wsap_editor/") + strlen(filename);
    char *out = malloc(total);
    if (!out) {
        free(base);
        return NULL;
    }
    snprintf(out, total, "%s/wsap_editor/%s", base, filename);
    free(base);
    return out;
}

char *wsap_settings_config_path(void)
{
    return join_config_file("settings.json");
}

char *wsap_settings_session_path(void)
{
    return join_config_file("session.json");
}

char *wsap_settings_recovery_dir(void)
{
    return join_config_file("recovery");
}

char *wsap_settings_keymap_path(void)
{
    return join_config_file("keymap.json");
}

char *wsap_settings_tasks_path(void)
{
    return join_config_file("tasks.json");
}

void wsap_settings_init_defaults(wsap_settings *s)
{
    if (!s) {
        return;
    }
    memset(s, 0, sizeof(*s));
    wsap_settings_apply_profile(s, NULL);
    s->ui_font_family = dup_str("sans-serif");
    s->buffer_font_family = dup_str("monospace");
    s->terminal_font_family = dup_str("monospace");
    s->terminal_font_size = WSAP_DEFAULT_TERMINAL_FONT_SIZE;
    s->tab_size = 4u;
    s->soft_tabs = true;
    s->inlay_hints = true;
    s->show_minimap = true;
    s->diff_split = true;
    s->indent_guides = WSAP_INDENT_GUIDES_DEFAULT;
    s->show_whitespaces = WSAP_SHOW_WHITESPACES_SELECTION;
    s->format_on_save = false;
    s->autosave_ms = 0u;
    s->left_dock_width = WSAP_LEFT_DOCK_DEFAULT_WIDTH;
    s->right_dock_width = WSAP_RIGHT_DOCK_DEFAULT_WIDTH;
    s->bottom_dock_height = WSAP_BOTTOM_DOCK_DEFAULT_HEIGHT;
    s->left_dock_open = true;
    s->right_dock_open = false;
    s->bottom_dock_open = false;
    s->left_dock_panel = dup_str("project");
    s->lsp_enabled = true;
    s->show_fps_overlay = false;
    s->fps_overlay_flags = WSAP_FPS_METRIC_DEFAULT;
    s->vsync = true;
    s->trust_all_worktrees = false;
}

static void free_string_array(char **arr, size_t count)
{
    for (size_t i = 0u; i < count; i++) {
        free(arr[i]);
    }
    free(arr);
}

static void free_profiles(wsap_settings_profile *profiles, size_t count)
{
    for (size_t i = 0; i < count; ++i) {
        free(profiles[i].name);
        free(profiles[i].theme_name);
    }
    free(profiles);
}

static void clear_python_projects(wsap_settings *s)
{
    for (size_t i = 0; i < s->python_environment_count; ++i) {
        free(s->python_environments[i].root);
        free(s->python_environments[i].venv);
    }
    free(s->python_environments);
    s->python_environments = NULL;
    s->python_environment_count = 0;
}

void wsap_settings_clear(wsap_settings *s)
{
    if (!s) {
        return;
    }
    free(s->theme_name);
    free(s->ui_font_family);
    free(s->buffer_font_family);
    free(s->terminal_font_family);
    free(s->left_dock_panel);
    free(s->profile_name);
    free(s->python_venv);
    clear_python_projects(s);
    free(s->icon_pack);
    free_string_array(s->recent_projects, s->recent_project_count);
    free_string_array(s->trusted_paths, s->trusted_path_count);
    free_profiles(s->profiles, s->profile_count);
    wsap_lsp_configs_clear(&s->lsp);
    yyjson_doc_free(s->source);
    memset(s, 0, sizeof(*s));
}

static void load_str_field(yyjson_val *obj, const char *key, char **slot)
{
    yyjson_val *v = yyjson_obj_get(obj, key);
    const char *text = wsap_config_string(v);
    if (text) {
        set_str(slot, text);
    }
}

static void load_bool_field(yyjson_val *obj, const char *key, bool *slot)
{
    yyjson_val *v = yyjson_obj_get(obj, key);
    if (v && yyjson_is_bool(v)) {
        *slot = yyjson_get_bool(v);
    }
}

static bool load_float_field(yyjson_val *obj, const char *key, float *slot, float lo, float hi)
{
    yyjson_val *v = yyjson_obj_get(obj, key);
    if (!yyjson_is_num(v)) return false;
    double value = yyjson_get_num(v);
    if (!isfinite(value)) return false;
    *slot = value < lo ? lo : value > hi ? hi : (float)value;
    return true;
}

static void load_font_size(yyjson_val *obj, const char *key, float *px, wsap_font_unit *unit, int max_px)
{
    /* Numeric settings predate unit selection and always denote logical pixels. */
    if (load_float_field(obj, key, px, WSAP_MIN_FONT_SIZE, (float)max_px)) {
        *unit = WSAP_FONT_PX;
        return;
    }
    const char *text = wsap_config_string(yyjson_obj_get(obj, key));
    wsap_font_size parsed = wsap_font_size_parse(text, max_px, WSAP_FONT_PX);
    if (parsed.px) {
        *px = parsed.px;
        *unit = parsed.unit;
    }
}

static void save_font_size(yyjson_mut_doc *doc, yyjson_mut_val *obj, const char *key,
                           float px, wsap_font_unit unit)
{
    if (unit == WSAP_FONT_PX) {
        yyjson_mut_obj_add_real(doc, obj, key, (double)px);
        return;
    }
    char text[32];
    wsap_font_size_format(text, sizeof(text), px, unit, true);
    /* A whole pixel at fractional scale may need more digits than its label. */
    if (wsap_font_size_parse(text, WSAP_MAX_TEXT_FONT_SIZE, unit).px != px)
        snprintf(text, sizeof(text), "%.9g pt", wsap_font_from_px(px, unit));
    yyjson_mut_obj_add_strcpy(doc, obj, key, text);
}

static void load_u32_field(yyjson_val *obj, const char *key, uint32_t *slot, uint32_t lo, uint32_t hi)
{
    yyjson_val *v = yyjson_obj_get(obj, key);
    if (v && yyjson_is_int(v)) {
        if (yyjson_is_sint(v)) {
            int64_t n = yyjson_get_sint(v);
            if (n <= (int64_t)lo) {
                *slot = lo;
            } else if (n >= (int64_t)hi) {
                *slot = hi;
            } else {
                *slot = clamp_u32((uint32_t)n, lo, hi);
            }
        } else {
            uint64_t n = yyjson_get_uint(v);
            if (n <= (uint64_t)lo) {
                *slot = lo;
            } else if (n >= (uint64_t)hi) {
                *slot = hi;
            } else {
                *slot = clamp_u32((uint32_t)n, lo, hi);
            }
        }
    }
}

static void load_string_array(const yyjson_val *obj, const char *key, char ***arr, size_t *count, size_t limit)
{
    yyjson_val *v = yyjson_obj_get(obj, key);
    if (!v || !yyjson_is_arr(v)) {
        return;
    }
    size_t n = yyjson_arr_size(v);
    if (n > limit) n = limit;
    char **out = n > 0u ? calloc(n, sizeof(char *)) : NULL;
    if (n > 0u && !out) {
        return;
    }
    size_t kept = 0u;
    size_t idx = 0u;
    size_t max = 0u;
    yyjson_val *el = NULL;
    yyjson_arr_foreach(v, idx, max, el) {
        const char *item = wsap_config_string(el);
        if (!item || !*item) continue;
        if (limit == WSAP_MAX_RECENT_PROJECTS) {
            size_t j = 0;
            while (j < kept && strcmp(item, out[j])) ++j;
            if (j < kept) continue;
        }
        out[kept] = dup_str(item);
        if (!out[kept]) {
            free_string_array(out, kept);
            return;
        }
        if (++kept == limit) break;
    }
    free_string_array(*arr, *count);
    *arr = out;
    *count = kept;
}

void wsap_settings_load_recent_projects(wsap_settings *s, const struct yyjson_val *root)
{
    load_string_array(root, "recent_projects", &s->recent_projects, &s->recent_project_count,
                      WSAP_MAX_RECENT_PROJECTS);
}

/* Indexed by enum wsap_guide_coloring. */
static const char *const GUIDE_COLORING_NAMES[] = { "disabled", "fixed", "indent_aware" };
/* Indexed by enum wsap_show_whitespaces. */
static const char *const SHOW_WHITESPACES_NAMES[] = {
    "selection", "none", "all", "boundary", "trailing",
};

/* Indexed by enum wsap_font_hinting. */
static const char *const FONT_HINTING_NAMES[] = { "auto", "none", "slight", "full" };

/* Indexed by enum wsap_font_antialiasing. */
static const char *const FONT_ANTIALIASING_NAMES[] = {
    "auto", "none", "grayscale", "rgb", "bgr", "vrgb", "vbgr",
};

/* Indexed by enum wsap_vim_style. */
static const char *const VIM_STYLE_NAMES[] = { "modern", "traditional" };

/* Returns the index of the string obj[key] in names, or fallback for any other value. */
static unsigned load_choice(yyjson_val *obj, const char *key, const char *const *names,
                            size_t count, unsigned fallback)
{
    const char *name = wsap_config_string(yyjson_obj_get(obj, key));
    for (size_t i = 0u; name && i < count; i++) {
        if (strcmp(name, names[i]) == 0) return (unsigned)i;
    }
    return fallback;
}

static void load_indent_guides(yyjson_val *root, wsap_indent_guides *guides)
{
    yyjson_val *obj = yyjson_obj_get(root, "indent_guides");
    load_bool_field(obj, "enabled", &guides->enabled);
    load_u32_field(obj, "line_width", &guides->line_width, 1u, WSAP_GUIDE_MAX_WIDTH);
    load_u32_field(obj, "active_line_width", &guides->active_line_width, 1u, WSAP_GUIDE_MAX_WIDTH);
    guides->coloring = load_choice(obj, "coloring", GUIDE_COLORING_NAMES, 3u, guides->coloring);
    unsigned background = load_choice(obj, "background_coloring", GUIDE_COLORING_NAMES, 3u,
                                      guides->background_coloring);
    if (background != WSAP_GUIDE_COLORING_FIXED) guides->background_coloring = background;
}

/* Reads "lsp": { name: { "binary": { "path", "arguments", "env" } } }, the
 * form that Zed uses. */
static void load_lsp_servers(yyjson_val *root, struct wsap_lsp_configs *configs)
{
    yyjson_val *servers = yyjson_obj_get(root, "lsp"), *key, *server;
    if (!yyjson_is_obj(servers)) return;
    wsap_lsp_configs_clear(configs);
    size_t i, count;
    yyjson_obj_foreach(servers, i, count, key, server) {
        if (!yyjson_is_obj(server)) continue;
        yyjson_val *binary = yyjson_obj_get(server, "binary"), *args = yyjson_obj_get(binary, "arguments");
        yyjson_val *env = yyjson_obj_get(binary, "env"), *name, *value;
        const char *path = wsap_config_string(yyjson_obj_get(binary, "path"));
        struct wsap_lsp_config config = { .name = dup_str(wsap_config_string(key)) };
        if (!config.name) continue;
        if (path && *path) config.path = dup_str(path);
        if (yyjson_is_arr(args)) {
            size_t j, total;
            config.args = calloc(yyjson_arr_size(args) + 1, sizeof(*config.args));
            config.has_args = config.args;
            yyjson_arr_foreach(args, j, total, value) {
                char *copy = config.args ? dup_str(wsap_config_string(value)) : NULL;
                if (copy) config.args[config.arg_count++] = copy;
            }
        }
        if (yyjson_is_obj(env)) {
            size_t j, total;
            config.env = calloc(yyjson_obj_size(env) + 1, sizeof(*config.env));
            yyjson_obj_foreach(env, j, total, name, value) {
                const char *text = wsap_config_string(value), *label = wsap_config_string(name);
                if (!config.env || !text || !label) continue;
                size_t size = strlen(label) + strlen(text) + 2;
                char *entry = malloc(size);
                if (entry) snprintf(entry, size, "%s=%s", label, text);
                if (wsap_lsp_env_valid(entry)) config.env[config.env_count++] = entry;
                else free(entry);
            }
        }
        if (!wsap_lsp_configs_put(configs, &config)) wsap_lsp_config_clear(&config);
    }
}

static void save_lsp_servers(yyjson_mut_doc *doc, yyjson_mut_val *root, const struct wsap_lsp_configs *configs)
{
    if (!configs->count) return;
    yyjson_mut_val *servers = yyjson_mut_obj_add_obj(doc, root, "lsp");
    for (size_t i = 0; i < configs->count; ++i) {
        const struct wsap_lsp_config *config = &configs->items[i];
        yyjson_mut_val *server = yyjson_mut_obj(doc);
        yyjson_mut_obj_add(servers, yyjson_mut_strcpy(doc, config->name), server);
        yyjson_mut_val *binary = yyjson_mut_obj_add_obj(doc, server, "binary");
        if (config->path) yyjson_mut_obj_add_strcpy(doc, binary, "path", config->path);
        if (config->has_args) {
            yyjson_mut_val *args = yyjson_mut_obj_add_arr(doc, binary, "arguments");
            for (size_t j = 0; j < config->arg_count; ++j) yyjson_mut_arr_add_strcpy(doc, args, config->args[j]);
        }
        if (config->env_count) {
            yyjson_mut_val *env = yyjson_mut_obj_add_obj(doc, binary, "env");
            for (size_t j = 0; j < config->env_count; ++j) {
                const char *entry = config->env[j];
                const char *equals = entry ? strchr(entry, '=') : NULL;
                if (!equals) continue;
                yyjson_mut_obj_add(env, yyjson_mut_strncpy(doc, entry, (size_t)(equals - entry)),
                                   yyjson_mut_strcpy(doc, equals + 1));
            }
        }
    }
}

static int compare_names(const void *a, const void *b)
{
    return strcmp(*(const char *const *)a, *(const char *const *)b);
}

static size_t profile_index(const wsap_settings_profile *profiles, size_t count, const char *name)
{
    for (size_t i = 0; name && i < count; ++i)
        if (profiles[i].name && !strcmp(profiles[i].name, name)) return i;
    return SIZE_MAX;
}

static void read_profile_fields(yyjson_val *obj, wsap_settings_profile *p)
{
    bool inherited_dark = p->dark_mode;
    load_bool_field(obj, "dark_mode", &p->dark_mode);
    yyjson_val *field = yyjson_obj_get(obj, "theme_name");
    const char *theme = wsap_config_string(field);
    if (yyjson_is_str(field) && !theme) {
        p->theme_name = NULL;
        return;
    }
    bool explicit_mode = yyjson_is_bool(yyjson_obj_get(obj, "dark_mode"));
    bool follows_desktop = p->theme_name && !strcasecmp(p->theme_name, WSAP_DESKTOP_THEME);
    if (!theme && inherited_dark == p->dark_mode && !(explicit_mode && follows_desktop))
        theme = p->theme_name;
    p->theme_name = dup_str(theme && *theme ? theme : (p->dark_mode ? "One Dark" : "One Light"));
    load_font_size(obj, "ui_font_size", &p->ui_font_size, &p->ui_font_unit, WSAP_MAX_UI_FONT_SIZE);
    load_font_size(obj, "buffer_font_size", &p->buffer_font_size, &p->buffer_font_unit, WSAP_MAX_TEXT_FONT_SIZE);
    load_bool_field(obj, "vim_mode", &p->vim_mode);
    load_bool_field(obj, "soft_wrap", &p->soft_wrap);
    uint32_t lines = p->line_numbers;
    load_u32_field(obj, "line_numbers", &lines, 0u, 2u);
    p->line_numbers = (uint8_t)lines;
}

static bool load_profiles(yyjson_val *root, wsap_settings *s)
{
    yyjson_val *list = yyjson_obj_get(root, "profiles");
    yyjson_val *selected = yyjson_obj_get(root, "profile_name");
    const char *current = selected ? wsap_config_string(selected) : s->profile_name;
    if ((list && !yyjson_is_arr(list)) || (selected && !current)) return false;
    wsap_settings_profile base = {
        .theme_name = s->theme_name, .dark_mode = s->dark_mode,
        .ui_font_size = s->ui_font_size, .buffer_font_size = s->buffer_font_size,
        .ui_font_unit = s->ui_font_unit, .buffer_font_unit = s->buffer_font_unit,
        .vim_mode = s->vim_mode, .soft_wrap = s->soft_wrap, .line_numbers = s->line_numbers,
    };
    read_profile_fields(root, &base);
    if (!base.theme_name) return false;

    size_t count = yyjson_arr_size(list);
    wsap_settings_profile *profiles = count ? calloc(count, sizeof(*profiles)) : NULL;
    const char **names = count ? calloc(count, sizeof(*names)) : NULL;
    bool ok = false;
    if (count && (!profiles || !names)) goto done;
    size_t i, max;
    yyjson_val *item;
    if (list) {
        yyjson_arr_foreach(list, i, max, item) {
            const char *name = wsap_config_string(yyjson_obj_get(item, "name"));
            if (!name || !name[0] || !strcasecmp(name, "Default")) goto done;
            names[i] = name;
            profiles[i] = base;
            profiles[i].name = dup_str(name);
            read_profile_fields(item, &profiles[i]);
            if (!profiles[i].name || !profiles[i].theme_name) goto done;
        }
    }
    /* The picker and cycle command use names as identities. Preserve the JSON order. */
    if (count > 1) {
        qsort(names, count, sizeof(*names), compare_names);
        for (i = 1; i < count; ++i)
            if (!strcmp(names[i - 1], names[i])) goto done;
    }
    wsap_settings_profile *choices = list ? profiles : s->profiles;
    size_t index = profile_index(choices, list ? count : s->profile_count, current);
    if (selected && index != SIZE_MAX) {
        /* Saved top-level edits override the selected preset. A partial
         * configuration inherits the remaining fields from the preset. */
        free(base.theme_name);
        base = choices[index];
        read_profile_fields(root, &base);
        if (!base.theme_name) goto done;
    }
    base.name = index == SIZE_MAX ? "Default" : choices[index].name;
    if (!wsap_settings_apply_profile(s, &base)) goto done;
    if (list) {
        free_profiles(s->profiles, s->profile_count);
        s->profiles = profiles;
        s->profile_count = count;
        profiles = NULL;
    }
    ok = true;
done:
    if (profiles) free_profiles(profiles, count);
    free(names);
    free(base.theme_name);
    return ok;
}

static size_t interpreter_index(const wsap_settings *s, const char *root)
{
    if (!root || !*root) return SIZE_MAX;
    for (size_t i = 0; i < s->python_environment_count; ++i)
        if (!strcmp(s->python_environments[i].root, root)) return i;
    return SIZE_MAX;
}

const char *wsap_settings_python_venv(const wsap_settings *s, const char *root)
{
    size_t i = interpreter_index(s, root);
    return i == SIZE_MAX ? s->python_venv : s->python_environments[i].venv;
}

bool wsap_settings_set_python_venv(wsap_settings *s, const char *root, const char *venv)
{
    if (!s) return false;
    char *copy = venv && *venv ? dup_str(venv) : NULL;
    if (venv && *venv && !copy) return false;
    if (!root || !*root) {
        free(s->python_venv);
        s->python_venv = copy;
        return true;
    }
    size_t i = interpreter_index(s, root);
    if (!copy && !s->python_venv) {
        if (i != SIZE_MAX) {
            free(s->python_environments[i].root);
            free(s->python_environments[i].venv);
            s->python_environments[i] = s->python_environments[--s->python_environment_count];
        }
        return true;
    }
    if (i != SIZE_MAX) {
        free(s->python_environments[i].venv);
        s->python_environments[i].venv = copy;
        return true;
    }
    char *key = dup_str(root);
    size_t n = s->python_environment_count;
    struct wsap_project_interpreter *next = key && n < 1024
        ? realloc(s->python_environments, (n + 1) * sizeof(*next)) : NULL;
    if (!next) {
        free(copy);
        free(key);
        return false;
    }
    next[n].root = key;
    next[n].venv = copy;
    s->python_environments = next;
    s->python_environment_count++;
    return true;
}

static void load_python_projects(wsap_settings *settings, yyjson_val *projects)
{
    if (!yyjson_is_obj(projects)) return;
    clear_python_projects(settings);
    size_t i, count;
    yyjson_val *key, *value;
    yyjson_obj_foreach(projects, i, count, key, value) {
        if (i == 1024) break;
        const char *root = wsap_config_string(key);
        const char *venv = wsap_config_string(value);
        if (root && *root && venv) wsap_settings_set_python_venv(settings, root, venv);
    }
}

bool wsap_settings_load_file(wsap_settings *s, const char *path)
{
    if (!s || !path || !path[0]) {
        return false;
    }
    size_t len;
    char *buf = wsap_config_read(path, &len);
    if (!buf) return false;

    yyjson_read_flag flags = YYJSON_READ_ALLOW_COMMENTS |
                             YYJSON_READ_ALLOW_TRAILING_COMMAS |
                             YYJSON_READ_ALLOW_BOM;
    yyjson_doc *doc = yyjson_read(buf, len, flags);
    free(buf);
    if (!doc) {
        return false;
    }
    yyjson_val *root = yyjson_doc_get_root(doc);
    if (!yyjson_is_obj(root) || !load_profiles(root, s)) {
        yyjson_doc_free(doc);
        return false;
    }

    load_str_field(root, "ui_font_family", &s->ui_font_family);
    load_str_field(root, "buffer_font_family", &s->buffer_font_family);
    load_str_field(root, "terminal_font_family", &s->terminal_font_family);
    /* Older configurations used the buffer size in terminals. */
    if (yyjson_obj_get(root, "buffer_font_size") && !yyjson_obj_get(root, "terminal_font_size")) {
        s->terminal_font_size = s->buffer_font_size;
        s->terminal_font_unit = s->buffer_font_unit;
    }
    load_font_size(root, "terminal_font_size", &s->terminal_font_size, &s->terminal_font_unit, WSAP_MAX_TEXT_FONT_SIZE);
    s->font_hinting = load_choice(root, "font_hinting", FONT_HINTING_NAMES, 4u, s->font_hinting);
    s->font_antialiasing = load_choice(root, "font_antialiasing", FONT_ANTIALIASING_NAMES, 7u,
                                       s->font_antialiasing);
    load_u32_field(root, "tab_size", &s->tab_size, 1u, 16u);
    load_bool_field(root, "soft_tabs", &s->soft_tabs);
    load_bool_field(root, "inlay_hints", &s->inlay_hints);
    load_bool_field(root, "show_minimap", &s->show_minimap);
    load_bool_field(root, "diff_split", &s->diff_split);
    load_bool_field(root, "finder_preview", &s->finder_preview);
    load_indent_guides(root, &s->indent_guides);
    s->show_whitespaces = load_choice(root, "show_whitespaces", SHOW_WHITESPACES_NAMES, 5u,
                                      s->show_whitespaces);
    load_bool_field(root, "server_side_decorations", &s->server_side_decorations);
    load_bool_field(root, "format_on_save", &s->format_on_save);
    load_u32_field(root, "autosave_ms", &s->autosave_ms, 0u, 3600000u);
    load_float_field(root, "left_dock_width", &s->left_dock_width,
                     WSAP_SIDE_DOCK_MIN_WIDTH, WSAP_SIDE_DOCK_MAX_WIDTH);
    load_float_field(root, "right_dock_width", &s->right_dock_width,
                     WSAP_SIDE_DOCK_MIN_WIDTH, WSAP_SIDE_DOCK_MAX_WIDTH);
    load_float_field(root, "bottom_dock_height", &s->bottom_dock_height,
                     WSAP_BOTTOM_DOCK_MIN_HEIGHT, WSAP_BOTTOM_DOCK_MAX_HEIGHT);
    load_bool_field(root, "left_dock_open", &s->left_dock_open);
    load_bool_field(root, "right_dock_open", &s->right_dock_open);
    load_bool_field(root, "bottom_dock_open", &s->bottom_dock_open);
    load_str_field(root, "left_dock_panel", &s->left_dock_panel);
    load_str_field(root, "python_venv", &s->python_venv);
    if (s->python_venv && !s->python_venv[0]) {
        free(s->python_venv);
        s->python_venv = NULL;
    }
    load_python_projects(s, yyjson_obj_get(root, "python_environments"));
    load_str_field(root, "icon_pack", &s->icon_pack);
    if (s->icon_pack && !s->icon_pack[0]) {
        free(s->icon_pack);
        s->icon_pack = NULL;
    }
    load_bool_field(root, "lsp_enabled", &s->lsp_enabled);
    load_lsp_servers(root, &s->lsp);
    s->vim_style = load_choice(root, "vim_style", VIM_STYLE_NAMES, 2u, s->vim_style);
    load_bool_field(root, "zed_shortcuts", &s->zed_shortcuts);
    load_bool_field(root, "show_fps_overlay", &s->show_fps_overlay);
    load_u32_field(root, "fps_overlay_flags", &s->fps_overlay_flags, 0u, WSAP_FPS_METRIC_ALL);
    load_bool_field(root, "vsync", &s->vsync);
    load_bool_field(root, "trust_all_worktrees", &s->trust_all_worktrees);
    wsap_settings_load_recent_projects(s, root);
    load_string_array(root, "trusted_paths", &s->trusted_paths, &s->trusted_path_count, SIZE_MAX);

    yyjson_doc_free(s->source);
    s->source = doc;
    return true;
}

bool wsap_settings_merge_session(wsap_settings *next, wsap_settings *current)
{
    yyjson_val *before = yyjson_doc_get_root(current->source);
    yyjson_val *after = yyjson_doc_get_root(next->source);
    if (after) {
        if (!wsap_config_key_changed(before, after, "left_dock_width"))
            next->left_dock_width = current->left_dock_width;
        if (!wsap_config_key_changed(before, after, "right_dock_width"))
            next->right_dock_width = current->right_dock_width;
        if (!wsap_config_key_changed(before, after, "bottom_dock_height"))
            next->bottom_dock_height = current->bottom_dock_height;
        if (!wsap_config_key_changed(before, after, "left_dock_open"))
            next->left_dock_open = current->left_dock_open;
        if (!wsap_config_key_changed(before, after, "right_dock_open"))
            next->right_dock_open = current->right_dock_open;
        if (!wsap_config_key_changed(before, after, "bottom_dock_open"))
            next->bottom_dock_open = current->bottom_dock_open;
        if (!wsap_config_key_changed(before, after, "recent_projects")) {
            free_string_array(next->recent_projects, next->recent_project_count);
            next->recent_projects = current->recent_projects;
            next->recent_project_count = current->recent_project_count;
            current->recent_projects = NULL;
            current->recent_project_count = 0;
        }
    }
    return wsap_config_key_changed(before, after, "left_dock_panel");
}

bool wsap_settings_save_file(wsap_settings *s, const char *path)
{
    if (!s || !path || !path[0]) {
        return false;
    }
    yyjson_mut_doc *mdoc = yyjson_mut_doc_new(NULL);
    if (!mdoc) {
        return false;
    }
    yyjson_mut_val *root = yyjson_mut_obj(mdoc);
    yyjson_mut_doc_set_root(mdoc, root);

    yyjson_mut_obj_add_strcpy(mdoc, root, "theme_name", s->theme_name ? s->theme_name : WSAP_DEFAULT_THEME);
    yyjson_mut_obj_add_bool(mdoc, root, "dark_mode", s->dark_mode);
    yyjson_mut_obj_add_strcpy(mdoc, root, "ui_font_family", s->ui_font_family ? s->ui_font_family : "sans-serif");
    save_font_size(mdoc, root, "ui_font_size", s->ui_font_size, s->ui_font_unit);
    yyjson_mut_obj_add_strcpy(mdoc, root, "buffer_font_family", s->buffer_font_family ? s->buffer_font_family : "monospace");
    save_font_size(mdoc, root, "buffer_font_size", s->buffer_font_size, s->buffer_font_unit);
    yyjson_mut_obj_add_strcpy(mdoc, root, "terminal_font_family",
                              s->terminal_font_family ? s->terminal_font_family : "monospace");
    save_font_size(mdoc, root, "terminal_font_size", s->terminal_font_size, s->terminal_font_unit);
    yyjson_mut_obj_add_str(mdoc, root, "font_hinting",
                           FONT_HINTING_NAMES[(unsigned)s->font_hinting < 4u ? s->font_hinting : 0]);
    yyjson_mut_obj_add_str(mdoc, root, "font_antialiasing",
                           FONT_ANTIALIASING_NAMES[(unsigned)s->font_antialiasing < 7u ?
                                                       s->font_antialiasing : 0]);
    yyjson_mut_obj_add_uint(mdoc, root, "tab_size", s->tab_size);
    yyjson_mut_obj_add_bool(mdoc, root, "soft_tabs", s->soft_tabs);
    yyjson_mut_obj_add_bool(mdoc, root, "soft_wrap", s->soft_wrap);
    yyjson_mut_obj_add_uint(mdoc, root, "line_numbers", s->line_numbers);
    yyjson_mut_obj_add_bool(mdoc, root, "inlay_hints", s->inlay_hints);
    yyjson_mut_obj_add_bool(mdoc, root, "show_minimap", s->show_minimap);
    yyjson_mut_obj_add_bool(mdoc, root, "diff_split", s->diff_split);
    yyjson_mut_obj_add_bool(mdoc, root, "finder_preview", s->finder_preview);
    unsigned ws_idx = (unsigned)s->show_whitespaces < 5u ? (unsigned)s->show_whitespaces : 0u;
    unsigned gc_idx = (unsigned)s->indent_guides.coloring < 3u
        ? (unsigned)s->indent_guides.coloring : 0u;
    unsigned bg_idx = (unsigned)s->indent_guides.background_coloring < 3u
        ? (unsigned)s->indent_guides.background_coloring : 0u;
    yyjson_mut_obj_add_str(mdoc, root, "show_whitespaces",
                           SHOW_WHITESPACES_NAMES[ws_idx]);
    yyjson_mut_val *guides = yyjson_mut_obj_add_obj(mdoc, root, "indent_guides");
    if (guides) {
        yyjson_mut_obj_add_bool(mdoc, guides, "enabled", s->indent_guides.enabled);
        yyjson_mut_obj_add_uint(mdoc, guides, "line_width", s->indent_guides.line_width);
        yyjson_mut_obj_add_uint(mdoc, guides, "active_line_width", s->indent_guides.active_line_width);
        yyjson_mut_obj_add_str(mdoc, guides, "coloring",
                               GUIDE_COLORING_NAMES[gc_idx]);
        yyjson_mut_obj_add_str(mdoc, guides, "background_coloring",
                               GUIDE_COLORING_NAMES[bg_idx]);
    }
    yyjson_mut_obj_add_bool(mdoc, root, "server_side_decorations", s->server_side_decorations);
    yyjson_mut_obj_add_bool(mdoc, root, "format_on_save", s->format_on_save);
    yyjson_mut_obj_add_uint(mdoc, root, "autosave_ms", s->autosave_ms);
    yyjson_mut_obj_add_real(mdoc, root, "left_dock_width", (double)s->left_dock_width);
    yyjson_mut_obj_add_real(mdoc, root, "right_dock_width", (double)s->right_dock_width);
    yyjson_mut_obj_add_real(mdoc, root, "bottom_dock_height", (double)s->bottom_dock_height);
    yyjson_mut_obj_add_bool(mdoc, root, "left_dock_open", s->left_dock_open);
    yyjson_mut_obj_add_bool(mdoc, root, "right_dock_open", s->right_dock_open);
    yyjson_mut_obj_add_bool(mdoc, root, "bottom_dock_open", s->bottom_dock_open);
    yyjson_mut_obj_add_strcpy(mdoc, root, "left_dock_panel", s->left_dock_panel ? s->left_dock_panel : "project");
    yyjson_mut_obj_add_strcpy(mdoc, root, "profile_name", s->profile_name ? s->profile_name : "Default");
    if (s->python_venv && s->python_venv[0]) {
        yyjson_mut_obj_add_strcpy(mdoc, root, "python_venv", s->python_venv);
    }
    if (s->python_environment_count) {
        yyjson_mut_val *projects = yyjson_mut_obj_add_obj(mdoc, root, "python_environments");
        for (size_t i = 0; i < s->python_environment_count; ++i) {
            const struct wsap_project_interpreter *entry = &s->python_environments[i];
            yyjson_mut_obj_add_str(mdoc, projects, entry->root, entry->venv ? entry->venv : "");
        }
    }
    if (s->icon_pack && s->icon_pack[0]) {
        yyjson_mut_obj_add_strcpy(mdoc, root, "icon_pack", s->icon_pack);
    }
    yyjson_mut_obj_add_bool(mdoc, root, "lsp_enabled", s->lsp_enabled);
    save_lsp_servers(mdoc, root, &s->lsp);
    yyjson_mut_obj_add_bool(mdoc, root, "vim_mode", s->vim_mode);
    yyjson_mut_obj_add_str(mdoc, root, "vim_style",
                           VIM_STYLE_NAMES[s->vim_style == WSAP_VIM_STYLE_TRADITIONAL]);
    yyjson_mut_obj_add_bool(mdoc, root, "zed_shortcuts", s->zed_shortcuts);
    yyjson_mut_obj_add_bool(mdoc, root, "show_fps_overlay", s->show_fps_overlay);
    yyjson_mut_obj_add_uint(mdoc, root, "fps_overlay_flags", s->fps_overlay_flags);
    yyjson_mut_obj_add_bool(mdoc, root, "vsync", s->vsync);
    yyjson_mut_obj_add_bool(mdoc, root, "trust_all_worktrees", s->trust_all_worktrees);

    yyjson_mut_val *recent = yyjson_mut_arr(mdoc);
    for (size_t i = 0u; i < s->recent_project_count; i++) {
        if (s->recent_projects[i]) {
            yyjson_mut_arr_add_strcpy(mdoc, recent, s->recent_projects[i]);
        }
    }
    yyjson_mut_obj_add_val(mdoc, root, "recent_projects", recent);

    yyjson_mut_val *trusted = yyjson_mut_arr(mdoc);
    for (size_t i = 0u; i < s->trusted_path_count; i++) {
        if (s->trusted_paths[i]) {
            yyjson_mut_arr_add_strcpy(mdoc, trusted, s->trusted_paths[i]);
        }
    }
    yyjson_mut_obj_add_val(mdoc, root, "trusted_paths", trusted);

    yyjson_mut_val *profiles = yyjson_mut_arr(mdoc);
    for (size_t i = 0u; i < s->profile_count; i++) {
        const wsap_settings_profile *p = &s->profiles[i];
        yyjson_mut_val *po = yyjson_mut_obj(mdoc);
        yyjson_mut_obj_add_strcpy(mdoc, po, "name", p->name ? p->name : "");
        yyjson_mut_obj_add_strcpy(mdoc, po, "theme_name", p->theme_name ? p->theme_name : "One Dark");
        yyjson_mut_obj_add_bool(mdoc, po, "dark_mode", p->dark_mode);
        save_font_size(mdoc, po, "ui_font_size", p->ui_font_size, p->ui_font_unit);
        save_font_size(mdoc, po, "buffer_font_size", p->buffer_font_size, p->buffer_font_unit);
        yyjson_mut_obj_add_bool(mdoc, po, "vim_mode", p->vim_mode);
        yyjson_mut_obj_add_bool(mdoc, po, "soft_wrap", p->soft_wrap);
        yyjson_mut_obj_add_uint(mdoc, po, "line_numbers", p->line_numbers);
        yyjson_mut_arr_append(profiles, po);
    }
    yyjson_mut_obj_add_val(mdoc, root, "profiles", profiles);

    yyjson_doc *snapshot = yyjson_mut_doc_imut_copy(mdoc, NULL);
    bool saved = snapshot && wsap_config_write_json(path, mdoc);
    if (saved) {
        yyjson_doc_free(s->source);
        s->source = snapshot;
    } else yyjson_doc_free(snapshot);
    yyjson_mut_doc_free(mdoc);
    return saved;
}

bool wsap_settings_load(wsap_settings *s)
{
    char *path = wsap_settings_config_path();
    if (!path) {
        return false;
    }
    bool ok = wsap_settings_load_file(s, path);
    free(path);
    return ok;
}

bool wsap_settings_save(wsap_settings *s)
{
    char *path = wsap_settings_config_path();
    if (!path) {
        return false;
    }
    bool ok = wsap_settings_save_file(s, path);
    free(path);
    return ok;
}

static float zoom_size(float px, wsap_font_unit unit, float delta, float maximum, float initial)
{
    if (delta == 0) return initial;
    /* Step in the displayed unit so 10 pt + 1 pt matches typing 11 pt. */
    float value = (float)wsap_font_from_px(px, unit);
    return clamp_f((float)wsap_font_to_px(value + delta, unit), WSAP_MIN_FONT_SIZE, maximum);
}

void wsap_settings_zoom_buffer(wsap_settings *s, float delta)
{
    if (s) s->buffer_font_size = zoom_size(s->buffer_font_size, s->buffer_font_unit, delta,
                                           WSAP_MAX_TEXT_FONT_SIZE, WSAP_DEFAULT_BUFFER_FONT_SIZE);
}

void wsap_settings_zoom_terminal(wsap_settings *s, float delta)
{
    if (s) s->terminal_font_size = zoom_size(s->terminal_font_size, s->terminal_font_unit, delta,
                                             WSAP_MAX_TEXT_FONT_SIZE, WSAP_DEFAULT_TERMINAL_FONT_SIZE);
}

void wsap_settings_zoom_ui(wsap_settings *s, float delta)
{
    if (s) s->ui_font_size = zoom_size(s->ui_font_size, s->ui_font_unit, delta,
                                       WSAP_MAX_UI_FONT_SIZE, WSAP_DEFAULT_UI_FONT_SIZE);
}

void wsap_settings_toggle_mode(wsap_settings *s)
{
    if (!s) {
        return;
    }
    if (set_str(&s->theme_name, s->dark_mode ? "One Light" : "One Dark"))
        s->dark_mode = !s->dark_mode;
}

bool wsap_settings_apply_profile(wsap_settings *s, const wsap_settings_profile *profile)
{
    if (!s) return false;
    static const wsap_settings_profile defaults = {
        .name = "Default", .theme_name = WSAP_DEFAULT_THEME, .dark_mode = true,
        .ui_font_size = WSAP_DEFAULT_UI_FONT_SIZE,
        .buffer_font_size = WSAP_DEFAULT_BUFFER_FONT_SIZE,
        .line_numbers = 1,
    };
    const wsap_settings_profile *p = profile ? profile : &defaults;
    if (!p->name || !*p->name) return false;
    char *name = dup_str(p->name);
    char *theme = dup_str(p->theme_name && *p->theme_name ? p->theme_name :
                          (p->dark_mode ? "One Dark" : "One Light"));
    if (!name || !theme) {
        free(name);
        free(theme);
        return false;
    }
    free(s->profile_name);
    free(s->theme_name);
    s->profile_name = name;
    s->theme_name = theme;
    s->dark_mode = p->dark_mode;
    s->ui_font_unit = p->ui_font_unit;
    s->buffer_font_unit = p->buffer_font_unit;
    s->ui_font_size = clamp_f(p->ui_font_size, WSAP_MIN_FONT_SIZE, WSAP_MAX_UI_FONT_SIZE);
    s->buffer_font_size = clamp_f(p->buffer_font_size, WSAP_MIN_FONT_SIZE, WSAP_MAX_TEXT_FONT_SIZE);
    s->vim_mode = p->vim_mode;
    s->soft_wrap = p->soft_wrap;
    s->line_numbers = p->line_numbers <= 2u ? p->line_numbers : 1u;
    return true;
}

bool wsap_settings_cycle_profile(wsap_settings *s)
{
    if (!s || s->profile_count == 0u) {
        return false;
    }
    size_t current = profile_index(s->profiles, s->profile_count, s->profile_name);
    size_t next = current == SIZE_MAX ? 0 : (current + 1) % s->profile_count;
    return wsap_settings_apply_profile(s, &s->profiles[next]);
}

bool wsap_settings_add_recent_project(wsap_settings *s, const char *path)
{
    if (!s || !path || !path[0]) {
        return false;
    }
    char *copy = dup_str(path);
    if (!copy) {
        return false;
    }
    wsap_settings_remove_recent_project(s, copy);
    size_t new_count = s->recent_project_count + 1u;
    if (new_count > WSAP_MAX_RECENT_PROJECTS) {
        new_count = WSAP_MAX_RECENT_PROJECTS;
    }
    char **narr = calloc(new_count, sizeof(char *));
    if (!narr) {
        free(copy);
        return false;
    }
    narr[0] = copy;
    size_t keep = new_count - 1u;
    for (size_t i = 0u; i < keep; i++) {
        narr[i + 1u] = s->recent_projects[i];
    }
    for (size_t i = keep; i < s->recent_project_count; i++) {
        free(s->recent_projects[i]);
    }
    free(s->recent_projects);
    s->recent_projects = narr;
    s->recent_project_count = new_count;
    return true;
}

bool wsap_settings_remove_recent_project(wsap_settings *s, const char *path)
{
    if (!s || !path || !path[0]) {
        return false;
    }
    /* path can be borrowed from the array while filtering duplicates. */
    char *borrowed = NULL;
    size_t kept = 0;
    for (size_t i = 0; i < s->recent_project_count; ++i) {
        char *entry = s->recent_projects[i];
        if (!entry || strcmp(entry, path)) s->recent_projects[kept++] = entry;
        else if (entry == path) borrowed = entry;
        else free(entry);
    }
    free(borrowed);
    bool removed = kept != s->recent_project_count;
    s->recent_project_count = kept;
    return removed;
}

bool wsap_settings_add_trusted_path(wsap_settings *s, const char *path)
{
    if (!s || !path || !path[0]) {
        return false;
    }
    for (size_t i = 0u; i < s->trusted_path_count; i++) {
        if (s->trusted_paths[i] && strcmp(s->trusted_paths[i], path) == 0) {
            return true;
        }
    }
    char *copy = dup_str(path);
    if (!copy) {
        return false;
    }
    char **narr = realloc(s->trusted_paths, (s->trusted_path_count + 1u) * sizeof(char *));
    if (!narr) {
        free(copy);
        return false;
    }
    s->trusted_paths = narr;
    s->trusted_paths[s->trusted_path_count++] = copy;
    return true;
}

bool wsap_settings_is_path_trusted(const wsap_settings *s, const char *path)
{
    if (!s || !path || !path[0]) {
        return false;
    }
    if (s->trust_all_worktrees) {
        return true;
    }
    char path_real[PATH_MAX];
    const char *cmp_path = realpath(path, path_real) ? path_real : path;
    for (size_t i = 0u; i < s->trusted_path_count; i++) {
        const char *tp = s->trusted_paths[i];
        if (!tp || !tp[0]) {
            continue;
        }
        char tp_real[PATH_MAX];
        const char *cmp_tp = realpath(tp, tp_real) ? tp_real : tp;
        size_t tlen = strlen(cmp_tp);
        while (tlen > 1u && cmp_tp[tlen - 1u] == '/') {
            tlen--;
        }
        if (tlen == 1u && cmp_tp[0] == '/') {
            if (cmp_path[0] == '/') {
                return true;
            }
            continue;
        }
        if (strncmp(cmp_path, cmp_tp, tlen) == 0 &&
            (cmp_path[tlen] == '\0' || cmp_path[tlen] == '/')) {
            return true;
        }
    }
    return false;
}
