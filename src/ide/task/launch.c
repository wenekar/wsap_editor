#ifdef __linux__
#define _GNU_SOURCE
#else
#define _POSIX_C_SOURCE 200809L
#endif

#ifdef _WIN32
#include <windows.h>
#include "platform/win32/child.h"
#include "platform/win32/utf.h"
#endif

#include "ide/task/launch.h"
#include "platform/program.h"

#include <errno.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#ifndef _WIN32
#include "platform/program.h"
#include <unistd.h>
#endif

static char *dup_str_n(const char *s, size_t len)
{
    char *out = malloc(len + 1u);
    if (!out) return NULL;
    if (len) memcpy(out, s, len);
    out[len] = '\0';
    return out;
}

static char *dup_str(const char *s)
{
    return s ? dup_str_n(s, strlen(s)) : NULL;
}

bool wsap_task_command_valid(const char *command)
{
    return command && command[0] != '\0' &&
           strlen(command) <= (size_t)WSAP_TASK_MAX_COMMAND;
}

void wsap_task_free_env(char **env)
{
    if (!env) return;
    for (size_t i = 0u; env[i]; ++i) free(env[i]);
    free(env);
}

wsap_task_env_status wsap_task_build_env(const wsap_task *task, char ***out_env,
                                         const char **out_bad_key)
{
    if (!out_env) return WSAP_TASK_ENV_ERROR;
    *out_env = NULL;
    if (out_bad_key) *out_bad_key = NULL;
    if (!task || !task->env_count) return WSAP_TASK_ENV_OK;
    if (!task->env) return WSAP_TASK_ENV_INVALID;
    if (task->env_count > (SIZE_MAX / sizeof(char *)) - 1u) return WSAP_TASK_ENV_ERROR;
    char **env = calloc(task->env_count + 1u, sizeof(*env));
    if (!env) return WSAP_TASK_ENV_ERROR;
    for (size_t i = 0u; i < task->env_count; ++i) {
        const wsap_task_env *pair = &task->env[i];
        if (!pair->key || !pair->key[0] || strchr(pair->key, '=') || !pair->value) {
            if (out_bad_key && pair->key && pair->key[0]) *out_bad_key = pair->key;
            wsap_task_free_env(env);
            return WSAP_TASK_ENV_INVALID;
        }
        size_t klen = strlen(pair->key);
        size_t vlen = strlen(pair->value);
        if (klen > SIZE_MAX - 2u - vlen) {
            wsap_task_free_env(env);
            return WSAP_TASK_ENV_ERROR;
        }
        env[i] = malloc(klen + vlen + 2u);
        if (!env[i]) {
            wsap_task_free_env(env);
            return WSAP_TASK_ENV_ERROR;
        }
        memcpy(env[i], pair->key, klen);
        env[i][klen] = '=';
        memcpy(env[i] + klen + 1u, pair->value, vlen + 1u);
    }
    *out_env = env;
    return WSAP_TASK_ENV_OK;
}

const char *wsap_task_env_value(char *const *env, const char *key,
                                bool case_insensitive)
{
    return wsap_program_env((const char *const *)env, SIZE_MAX, key, case_insensitive);
}

const char **wsap_task_build_argv(const wsap_task *task, const char *program)
{
    if (!task || !program || !program[0] ||
        task->arg_count > (SIZE_MAX / sizeof(char *)) - 2u) return NULL;
    const char **argv = calloc(task->arg_count + 2u, sizeof(*argv));
    if (!argv) return NULL;
    size_t count = 1u;
    argv[0] = program;
    for (size_t i = 0u; i < task->arg_count; ++i) {
        if (task->args && task->args[i]) argv[count++] = task->args[i];
    }
    argv[count] = NULL;
    return argv;
}

/* --- Windows classification, resolution, and cmd.exe escaping --- */

static bool win_has_drive_prefix(const char *path)
{
    return path &&
           ((path[0] >= 'A' && path[0] <= 'Z') ||
            (path[0] >= 'a' && path[0] <= 'z')) &&
           path[1] == ':';
}

static bool win_is_sep(char c)
{
    return c == '/' || c == '\\';
}

static char *win_to_backslashes(char *path)
{
    if (path) {
        for (char *p = path; *p; ++p) {
            if (*p == '/') *p = '\\';
        }
    }
    return path;
}

wsap_task_win_kind wsap_task_win_ext_kind(const char *path)
{
    if (!path) return WSAP_TASK_WIN_NONE;
    size_t len = strlen(path);
    if (len < 4u) return WSAP_TASK_WIN_NONE;
    const char *tail = path + len - 4u;
    if (!strcasecmp(tail, ".exe") || !strcasecmp(tail, ".com"))
        return WSAP_TASK_WIN_DIRECT;
    if (!strcasecmp(tail, ".cmd") || !strcasecmp(tail, ".bat"))
        return WSAP_TASK_WIN_SHELL;
    return WSAP_TASK_WIN_NONE;
}

bool wsap_task_win_is_explicit_path(const char *command)
{
    if (!command || !command[0]) return false;
    return strpbrk(command, "/\\") != NULL || win_has_drive_prefix(command);
}

bool wsap_task_win_is_cmd_builtin(const char *command)
{
    static const char *const builtins[] = {
        "assoc", "cls", "copy", "date", "del", "dir", "echo", "erase",
        "ftype", "md", "mkdir", "mklink", "move", "path", "popd", "pushd",
        "rd", "ren", "rename", "rmdir", "set", "time", "title", "type",
        "ver", "vol",
    };
    if (!command || !command[0] || wsap_task_win_is_explicit_path(command))
        return false;
    for (size_t i = 0u; i < sizeof(builtins) / sizeof(builtins[0]); ++i) {
        if (!strcasecmp(command, builtins[i])) return true;
    }
    return false;
}

static char *win_join_dir_n(const char *dir, size_t dlen, const char *leaf, size_t llen)
{
    while (llen >= 2u && leaf[0] == '.' && win_is_sep(leaf[1])) {
        leaf += 2u;
        llen -= 2u;
        while (llen > 0u && win_is_sep(leaf[0])) {
            leaf++;
            llen--;
        }
    }
    if (dlen > 0u && (llen == 0u || (llen == 1u && leaf[0] == '.')))
        return win_to_backslashes(dup_str_n(dir, dlen));
    bool sep = dlen > 0u && !win_is_sep(dir[dlen - 1u]) &&
               !(dlen == 2u && win_has_drive_prefix(dir));
    if (llen > SIZE_MAX - dlen - (sep ? 2u : 1u)) return NULL;
    char *out = malloc(dlen + llen + (sep ? 2u : 1u));
    if (!out) return NULL;
    if (dlen) memcpy(out, dir, dlen);
    size_t pos = dlen;
    if (sep) out[pos++] = '\\';
    if (llen) memcpy(out + pos, leaf, llen);
    out[pos + llen] = '\0';
    return win_to_backslashes(out);
}

static char *win_resolve_against_cwd(const char *cwd, const char *path)
{
    if (!path || !path[0]) return NULL;
    if (win_has_drive_prefix(path)) {
        if (win_is_sep(path[2])) return win_to_backslashes(dup_str(path));
        if (cwd && win_has_drive_prefix(cwd) && win_is_sep(cwd[2]) &&
            ((cwd[0] | 0x20) == (path[0] | 0x20))) {
            return win_join_dir_n(cwd, strlen(cwd), path + 2, strlen(path + 2));
        }
        return win_to_backslashes(dup_str(path));
    }
    if (win_is_sep(path[0]) && win_is_sep(path[1]))
        return win_to_backslashes(dup_str(path));
    if (win_is_sep(path[0])) {
        if (cwd && win_has_drive_prefix(cwd))
            return win_join_dir_n(cwd, 2u, path, strlen(path));
        return win_to_backslashes(dup_str(path));
    }
    if (cwd && cwd[0])
        return win_join_dir_n(cwd, strlen(cwd), path, strlen(path));
    return win_to_backslashes(dup_str(path));
}

static char *win_append_ext(const char *base, const char *ext)
{
    size_t blen = strlen(base);
    size_t elen = strlen(ext);
    if (blen > SIZE_MAX - elen - 1u) return NULL;
    char *out = malloc(blen + elen + 1u);
    if (!out) return NULL;
    memcpy(out, base, blen);
    memcpy(out + blen, ext, elen + 1u);
    return out;
}

static size_t win_parse_pathext(const char *pathext, const char *exts[4],
                                wsap_task_win_kind kinds[4])
{
    if (!pathext || !pathext[0]) pathext = ".COM;.EXE;.BAT;.CMD";
    size_t count = 0u;
    const char *p = pathext;
    while (*p && count < 4u) {
        size_t len = strcspn(p, ";");
        const char *seg = p;
        size_t slen = len;
        while (slen && (*seg == ' ' || *seg == '\t')) {
            seg++;
            slen--;
        }
        while (slen && (seg[slen - 1u] == ' ' || seg[slen - 1u] == '\t'))
            slen--;
        const char *canon = NULL;
        wsap_task_win_kind kind = WSAP_TASK_WIN_NONE;
        if (slen == 4u) {
            if (!strncasecmp(seg, ".exe", 4u)) {
                canon = ".exe";
                kind = WSAP_TASK_WIN_DIRECT;
            } else if (!strncasecmp(seg, ".com", 4u)) {
                canon = ".com";
                kind = WSAP_TASK_WIN_DIRECT;
            } else if (!strncasecmp(seg, ".cmd", 4u)) {
                canon = ".cmd";
                kind = WSAP_TASK_WIN_SHELL;
            } else if (!strncasecmp(seg, ".bat", 4u)) {
                canon = ".bat";
                kind = WSAP_TASK_WIN_SHELL;
            }
        }
        if (canon) {
            bool seen = false;
            for (size_t i = 0u; i < count; ++i) {
                if (exts[i] == canon) {
                    seen = true;
                    break;
                }
            }
            if (!seen) {
                exts[count] = canon;
                kinds[count] = kind;
                count++;
            }
        }
        if (p[len] == '\0') break;
        p += len + 1u;
    }
    return count;
}

static char *win_normalize_candidate(const char *path,
                                     wsap_task_path_normalize normalize,
                                     void *ctx)
{
    if (normalize) return normalize(path, ctx);
    return win_to_backslashes(dup_str(path));
}

static char *win_find_with_exts(const char *base,
                                const char *const *exts,
                                const wsap_task_win_kind *kinds,
                                size_t ext_count,
                                wsap_task_file_probe is_file,
                                wsap_task_path_normalize normalize,
                                void *ctx,
                                wsap_task_win_kind *out_kind)
{
    wsap_task_win_kind known = wsap_task_win_ext_kind(base);
    if (known != WSAP_TASK_WIN_NONE) {
        char *norm = win_normalize_candidate(base, normalize, ctx);
        if (!norm) return NULL;
        if (!is_file(norm, ctx)) {
            free(norm);
            return NULL;
        }
        *out_kind = known;
        return norm;
    }
    for (size_t i = 0u; i < ext_count; ++i) {
        char *candidate = win_append_ext(base, exts[i]);
        if (!candidate) return NULL;
        char *norm = win_normalize_candidate(candidate, normalize, ctx);
        free(candidate);
        if (!norm) return NULL;
        if (is_file(norm, ctx)) {
            *out_kind = kinds[i];
            return norm;
        }
        free(norm);
    }
    return NULL;
}

static char *win_strip_quotes(const char *entry, size_t len)
{
    char *out = malloc(len + 1u);
    if (!out) return NULL;
    size_t pos = 0u;
    for (size_t i = 0u; i < len; ++i) {
        if (entry[i] != '"') out[pos++] = entry[i];
    }
    out[pos] = '\0';
    return out;
}

static bool win_explicit_leaf_invalid(const char *command)
{
    const char *leaf = command;
    for (const char *p = command; *p; ++p) {
        if (win_is_sep(*p)) leaf = p + 1;
    }
    if (leaf == command && win_has_drive_prefix(command)) leaf = command + 2;
    return leaf[0] == '\0' || strcmp(leaf, ".") == 0 || strcmp(leaf, "..") == 0;
}

bool wsap_task_win_resolve_with_probe(const char *command, const char *cwd,
                                      const char *path_env,
                                      const char *pathext_env,
                                      wsap_task_file_probe is_file,
                                      wsap_task_path_normalize normalize,
                                      void *ctx, char **out_program,
                                      wsap_task_win_kind *out_kind,
                                      bool *out_builtin)
{
    if (!out_program || !out_kind || !out_builtin) return false;
    *out_program = NULL;
    *out_kind = WSAP_TASK_WIN_NONE;
    *out_builtin = false;
    if (!wsap_task_command_valid(command) || !is_file) return false;

    const char *exts[4];
    wsap_task_win_kind kinds[4];
    size_t ext_count = win_parse_pathext(pathext_env, exts, kinds);

    if (wsap_task_win_is_explicit_path(command)) {
        if (win_explicit_leaf_invalid(command)) return false;
        char *base = win_resolve_against_cwd(cwd, command);
        if (!base) return false;
        wsap_task_win_kind kind = WSAP_TASK_WIN_NONE;
        char *found = win_find_with_exts(base, exts, kinds, ext_count,
                                         is_file, normalize, ctx, &kind);
        free(base);
        if (!found) return false;
        *out_program = found;
        *out_kind = kind;
        return true;
    }

    if (wsap_task_win_is_cmd_builtin(command)) {
        char *copy = dup_str(command);
        if (!copy) return false;
        *out_program = copy;
        *out_kind = WSAP_TASK_WIN_SHELL;
        *out_builtin = true;
        return true;
    }

    const char *entry = path_env;
    while (entry && *entry) {
        size_t len = strcspn(entry, ";");
        if (len) {
            char *unquoted = win_strip_quotes(entry, len);
            if (!unquoted) return false;
            if (unquoted[0]) {
                char *dir = win_resolve_against_cwd(cwd, unquoted);
                free(unquoted);
                if (!dir) return false;
                char *base = win_join_dir_n(dir, strlen(dir), command, strlen(command));
                free(dir);
                if (!base) return false;
                wsap_task_win_kind kind = WSAP_TASK_WIN_NONE;
                char *found = win_find_with_exts(base, exts, kinds, ext_count,
                                                 is_file, normalize, ctx, &kind);
                free(base);
                if (found) {
                    *out_program = found;
                    *out_kind = kind;
                    return true;
                }
            } else {
                free(unquoted);
            }
        }
        if (entry[len] == '\0') break;
        entry += len + 1u;
    }
    return false;
}

size_t wsap_task_win_cmd_max_units(void)
{
#ifdef _WIN32
    size_t overhead = wsap_win_shell_overhead();
    if (!overhead || overhead >= WSAP_TASK_MAX_SHELL_LINE) return 0u;
    return (size_t)WSAP_TASK_MAX_SHELL_LINE - overhead;
#else
    return 0u;
#endif
}

static size_t utf8_step_utf16(const unsigned char *s, size_t len, size_t *out_units)
{
    unsigned char b0 = s[0];
    if (b0 < 0x80u) {
        *out_units = 1u;
        return 1u;
    }
    if ((b0 & 0xE0u) == 0xC0u) {
        if (len < 2u || (s[1] & 0xC0u) != 0x80u) return 0u;
        uint32_t cp = ((uint32_t)(b0 & 0x1Fu) << 6) | (uint32_t)(s[1] & 0x3Fu);
        if (cp < 0x80u) return 0u;
        *out_units = 1u;
        return 2u;
    }
    if ((b0 & 0xF0u) == 0xE0u) {
        if (len < 3u || (s[1] & 0xC0u) != 0x80u || (s[2] & 0xC0u) != 0x80u)
            return 0u;
        uint32_t cp = ((uint32_t)(b0 & 0x0Fu) << 12) |
                      ((uint32_t)(s[1] & 0x3Fu) << 6) |
                      (uint32_t)(s[2] & 0x3Fu);
        if (cp < 0x800u || (cp >= 0xD800u && cp <= 0xDFFFu)) return 0u;
        *out_units = 1u;
        return 3u;
    }
    if ((b0 & 0xF8u) == 0xF0u) {
        if (len < 4u || (s[1] & 0xC0u) != 0x80u ||
            (s[2] & 0xC0u) != 0x80u || (s[3] & 0xC0u) != 0x80u)
            return 0u;
        uint32_t cp = ((uint32_t)(b0 & 0x07u) << 18) |
                      ((uint32_t)(s[1] & 0x3Fu) << 12) |
                      ((uint32_t)(s[2] & 0x3Fu) << 6) |
                      (uint32_t)(s[3] & 0x3Fu);
        if (cp < 0x10000u || cp > 0x10FFFFu) return 0u;
        *out_units = 2u;
        return 4u;
    }
    return 0u;
}

static bool cmd_char_special(unsigned char c)
{
    if (c < 0x20u || c == 0x7fu || c >= 0x80u) return true;
    if ((c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') ||
        (c >= 'a' && c <= 'z')) return false;
    return strchr("#$*+-./:?@\\_", (int)c) == NULL;
}

static bool cmd_arg_needs_quotes(const char *arg, bool force_quote)
{
    if (force_quote || !arg[0]) return true;
    size_t len = strlen(arg);
    if (arg[len - 1u] == '\\') return true;
    for (size_t i = 0u; i < len; ++i) {
        if (cmd_char_special((unsigned char)arg[i])) return true;
    }
    return false;
}

static bool add_bounded(size_t *value, size_t add, size_t limit)
{
    if (add > limit - *value) return false;
    *value += add;
    return true;
}

static bool cmd_arg_measure(const char *arg, bool force_quote, size_t max_units,
                            size_t *out_bytes, size_t *out_units)
{
    if (!arg) return false;
    bool quote = cmd_arg_needs_quotes(arg, force_quote);
    size_t bytes = 0u;
    size_t units = 0u;
    if (quote) {
        if (!add_bounded(&bytes, 1u, SIZE_MAX - 1u) ||
            !add_bounded(&units, 1u, max_units)) return false;
    }
    const unsigned char *p = (const unsigned char *)arg;
    size_t rem = strlen(arg);
    size_t backslashes = 0u;
    while (rem > 0u) {
        size_t u16 = 0u;
        size_t step = utf8_step_utf16(p, rem, &u16);
        if (!step) return false;
        unsigned char c = p[0];
        if (c == '\r' || c == '\n') return false;
        if (c == '\\') {
            backslashes++;
            if (!add_bounded(&bytes, 1u, SIZE_MAX - 1u) ||
                !add_bounded(&units, 1u, max_units)) return false;
        } else if (c == '"') {
            /* Double backslashes before '"' and emit '""' so cmd.exe keeps
             * quote polarity balanced while UCRT decodes a literal '"'. */
            if (!add_bounded(&bytes, backslashes, SIZE_MAX - 1u) ||
                !add_bounded(&bytes, 2u, SIZE_MAX - 1u) ||
                !add_bounded(&units, backslashes, max_units) ||
                !add_bounded(&units, 2u, max_units)) return false;
            backslashes = 0u;
        } else if (c == '%') {
            /* '%%cd:~,%' expands '%cd:~,%' to empty under /E:ON, leaving one
             * literal '%' that cannot pair with a later '%' to read env vars. */
            if (!add_bounded(&bytes, 8u, SIZE_MAX - 1u) ||
                !add_bounded(&units, 8u, max_units)) return false;
            backslashes = 0u;
        } else {
            if (!add_bounded(&bytes, step, SIZE_MAX - 1u) ||
                !add_bounded(&units, u16, max_units)) return false;
            backslashes = 0u;
        }
        p += step;
        rem -= step;
    }
    if (quote) {
        if (!add_bounded(&bytes, backslashes, SIZE_MAX - 1u) ||
            !add_bounded(&bytes, 1u, SIZE_MAX - 1u) ||
            !add_bounded(&units, backslashes, max_units) ||
            !add_bounded(&units, 1u, max_units)) return false;
    }
    *out_bytes = bytes;
    *out_units = units;
    return true;
}

static void cmd_write_arg(char *out, size_t *pos, const char *arg, bool force_quote)
{
    bool quote = cmd_arg_needs_quotes(arg, force_quote);
    if (quote) out[(*pos)++] = '"';
    size_t backslashes = 0u;
    for (const unsigned char *p = (const unsigned char *)arg; *p; ++p) {
        unsigned char c = *p;
        if (c == '\\') {
            backslashes++;
            out[(*pos)++] = (char)c;
            continue;
        }
        if (c == '"') {
            for (size_t i = 0u; i < backslashes; ++i) out[(*pos)++] = '\\';
            out[(*pos)++] = '"';
        } else if (c == '%') {
            memcpy(out + *pos, "%%cd:~,", 7u);
            *pos += 7u;
        }
        backslashes = 0u;
        out[(*pos)++] = (char)c;
    }
    if (quote) {
        for (size_t i = 0u; i < backslashes; ++i) out[(*pos)++] = '\\';
        out[(*pos)++] = '"';
    }
}

static char *build_cmd_line(const char *command, bool is_builtin,
                            const char *const *args, size_t arg_count, size_t max_utf16_units)
{
    if ((arg_count && !args) || !command || !command[0] || !max_utf16_units) return NULL;
    /* Quote resolved batch paths so leading '@', ':', or '/' cannot be parsed
     * as cmd.exe operators or switches. Bare builtins must stay unquoted. */
    bool quote_command = !is_builtin;
    size_t total_bytes = 0u;
    size_t total_units = 0u;
    if (!cmd_arg_measure(command, quote_command, max_utf16_units,
                         &total_bytes, &total_units)) {
        return NULL;
    }
    for (size_t i = 0u; i < arg_count; ++i) {
        if (!args[i]) continue;
        size_t arg_bytes = 0u;
        size_t arg_units = 0u;
        if (!cmd_arg_measure(args[i], false, max_utf16_units,
                             &arg_bytes, &arg_units)) {
            return NULL;
        }
        if (!add_bounded(&total_bytes, 1u, SIZE_MAX - 1u) ||
            !add_bounded(&total_bytes, arg_bytes, SIZE_MAX - 1u) ||
            !add_bounded(&total_units, 1u, max_utf16_units) ||
            !add_bounded(&total_units, arg_units, max_utf16_units)) {
            return NULL;
        }
    }
    char *out = malloc(total_bytes + 1u);
    if (!out) return NULL;
    size_t pos = 0u;
    cmd_write_arg(out, &pos, command, quote_command);
    for (size_t i = 0u; i < arg_count; ++i) {
        if (!args[i]) continue;
        out[pos++] = ' ';
        cmd_write_arg(out, &pos, args[i], false);
    }
    out[pos] = '\0';
    return out;
}

char *wsap_task_win_build_cmd_line(const char *command, bool is_builtin,
                                   const wsap_task *task, size_t max_utf16_units)
{
    if (!task) return NULL;
    return build_cmd_line(command, is_builtin, (const char *const *)task->args,
                          task->arg_count, max_utf16_units);
}

/* --- Host platform task program resolution --- */

#ifdef _WIN32
static bool win_is_file(const char *path, void *ctx)
{
    (void)ctx;
    if (!path || !path[0]) return false;
    wchar_t *wide = wsap_native_path(path);
    if (!wide) return false;
    /* GetFileAttributesW succeeds on App Execution Aliases where CreateFileW
     * fails with ERROR_CANT_ACCESS_FILE. */
    DWORD attrs = GetFileAttributesW(wide);
    free(wide);
    return attrs != INVALID_FILE_ATTRIBUTES &&
           !(attrs & FILE_ATTRIBUTE_DIRECTORY);
}

static char *win_normalize_path(const char *path, void *ctx)
{
    (void)ctx;
    wchar_t *wide = wsap_wide(path);
    if (!wide) return NULL;
    for (wchar_t *p = wide; *p; ++p) {
        if (*p == L'/') *p = L'\\';
    }
    DWORD need = GetFullPathNameW(wide, 0, NULL, NULL);
    if (!need) {
        free(wide);
        return NULL;
    }
    wchar_t *full = malloc((size_t)need * sizeof(*full));
    if (!full) {
        free(wide);
        return NULL;
    }
    DWORD len = GetFullPathNameW(wide, need, full, NULL);
    free(wide);
    if (!len || len >= need) {
        free(full);
        return NULL;
    }
    char *utf8 = wsap_utf8(full);
    free(full);
    return utf8;
}

static bool win_resolve(const char *command, const char *cwd, const char *const *env,
                        size_t env_count, char **out_program, bool *out_shell, bool *out_builtin)
{
    if (!out_program || !out_shell || !out_builtin) return false;
    *out_program = NULL;
    *out_shell = false;
    *out_builtin = false;
    const char *path_env = wsap_host_env(env, env_count, "PATH");
    if (!path_env) path_env = getenv("PATH");
    const char *pathext_env = wsap_host_env(env, env_count, "PATHEXT");
    if (!pathext_env) pathext_env = getenv("PATHEXT");
    wsap_task_win_kind kind = WSAP_TASK_WIN_NONE;
    if (!wsap_task_win_resolve_with_probe(command, cwd, path_env, pathext_env,
                                          win_is_file, win_normalize_path, NULL,
                                          out_program, &kind, out_builtin)) {
        return false;
    }
    *out_shell = (kind == WSAP_TASK_WIN_SHELL);
    return true;
}

bool wsap_task_resolve_program(const char *command, const char *cwd,
                               char *const *env, char **out_program,
                               bool *out_shell, bool *out_builtin)
{
    return win_resolve(command, cwd, (const char *const *)env, SIZE_MAX,
                       out_program, out_shell, out_builtin);
}

char *wsap_win_resolve_tool(const char *command, const char *cwd, const char *const *env,
                            size_t env_count, bool *batch)
{
    char *program;
    bool shell, builtin;
    if (!win_resolve(command, cwd, env, env_count, &program, &shell, &builtin)) return NULL;
    if (builtin) {
        free(program);
        return NULL;
    }
    if (batch) *batch = shell;
    return program;
}

char *wsap_win_batch_line(const char *program, const char *const *args, size_t count)
{
    return build_cmd_line(program, false, args, count, wsap_task_win_cmd_max_units());
}
#else
static char *posix_getcwd(void)
{
    size_t cap = 256u;
    for (;;) {
        char *buf = malloc(cap);
        if (!buf) return NULL;
        if (getcwd(buf, cap)) return buf;
        int err = errno;
        free(buf);
        if (err != ERANGE || cap > SIZE_MAX / 2u) return NULL;
        cap *= 2u;
    }
}

static char *posix_join_n(const char *dir, size_t dlen, const char *rel, size_t rlen)
{
    while (rlen >= 2u && rel[0] == '.' && rel[1] == '/') {
        rel += 2u;
        rlen -= 2u;
        while (rlen > 0u && rel[0] == '/') {
            rel++;
            rlen--;
        }
    }
    if (rlen == 0u || (rlen == 1u && rel[0] == '.'))
        return dup_str_n(dir, dlen);
    bool need_sep = dlen > 0u && dir[dlen - 1u] != '/';
    if (rlen > SIZE_MAX - dlen - (need_sep ? 2u : 1u)) return NULL;
    char *out = malloc(dlen + rlen + (need_sep ? 2u : 1u));
    if (!out) return NULL;
    if (dlen) memcpy(out, dir, dlen);
    size_t pos = dlen;
    if (need_sep) out[pos++] = '/';
    memcpy(out + pos, rel, rlen);
    out[pos + rlen] = '\0';
    return out;
}

static char *posix_make_base_dir(const char *cwd)
{
    if (!cwd || !cwd[0]) return posix_getcwd();
    if (cwd[0] == '/') return dup_str(cwd);
    char *proc = posix_getcwd();
    if (!proc) return NULL;
    char *abs = posix_join_n(proc, strlen(proc), cwd, strlen(cwd));
    free(proc);
    return abs;
}

bool wsap_task_resolve_program(const char *command, const char *cwd,
                               char *const *env, char **out_program,
                               bool *out_shell, bool *out_builtin)
{
    if (!out_program || !out_shell || !out_builtin) return false;
    *out_program = NULL;
    *out_shell = false;
    *out_builtin = false;
    if (!wsap_task_command_valid(command)) return false;

    if (strchr(command, '/')) {
        char *candidate = NULL;
        if (command[0] == '/') {
            candidate = dup_str(command);
        } else {
            char *base = posix_make_base_dir(cwd);
            if (!base) return false;
            candidate = posix_join_n(base, strlen(base), command, strlen(command));
            free(base);
        }
        if (!candidate) return false;
        if (wsap_program_file(candidate)) {
            *out_program = candidate;
            return true;
        }
        free(candidate);
        return false;
    }

    const char *path = wsap_task_env_value(env, "PATH", false);
    if (!path) path = getenv("PATH");
    if (!path || !path[0]) return false;

    size_t clen = strlen(command);
    char *base = NULL;
    for (const char *entry = path; ; ) {
        const char *colon = strchr(entry, ':');
        size_t len = colon ? (size_t)(colon - entry) : strlen(entry);
        char *candidate = NULL;
        if (len == 0u || entry[0] != '/') {
            if (!base) {
                base = posix_make_base_dir(cwd);
                if (!base) return false;
            }
            if (len == 0u) {
                candidate = posix_join_n(base, strlen(base), command, clen);
            } else {
                char *dir = posix_join_n(base, strlen(base), entry, len);
                if (!dir) {
                    free(base);
                    return false;
                }
                candidate = posix_join_n(dir, strlen(dir), command, clen);
                free(dir);
            }
        } else {
            candidate = posix_join_n(entry, len, command, clen);
        }
        if (!candidate) {
            free(base);
            return false;
        }
        if (wsap_program_file(candidate)) {
            free(base);
            *out_program = candidate;
            return true;
        }
        free(candidate);
        if (!colon) break;
        entry = colon + 1;
    }
    free(base);
    return false;
}
#endif
