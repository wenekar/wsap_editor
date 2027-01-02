#ifdef __linux__
#define _GNU_SOURCE
#else
#define _POSIX_C_SOURCE 200809L
#define _DARWIN_C_SOURCE
#endif

#include "ide/debug/dap.h"
#include "ide/debug/js.h"
#include "ide/python/python.h"
#include "editor/multicursor.h"
#include "ide/process/framing.h"
#include "ide/process/subprocess.h"
#include "ide/project.h"
#include "platform/clock.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>
#include <yyjson.h>

#define WSAP_DAP_CONSOLE_CAP 512u
#define WSAP_DAP_MAX_CONFIG_BYTES (16u * 1024u * 1024u)
#define INSPECTOR_TIMEOUT_NS (UINT64_C(5) * 1000000000)

typedef struct pending_eval {
    int64_t seq;
    char *expr;
} pending_eval;

typedef struct watch {
    char *expr;
    char *result;
    int64_t seq;
} watch;

/* The program has no known stopped thread. js-debug counts its threads from 0. */
enum { NO_THREAD = -1 };

/* One DAP connection. The main session uses the pipes of the adapter process, unless the
 * adapter listens on a port. An adapter can request one more session for each process that
 * the debuggee starts. */
typedef struct session {
    struct session *next;
    wsap_pipe *in, *out;
    /* The connection of a session that does not use the pipes of the adapter process. */
    wsap_pipe streams[2];
    /* JSON arguments of the first request, or NULL for the main session. */
    char *arguments;
    bool launch;
    int64_t next_seq;
    struct wsap_frame_reader reader;
    struct wsap_capture out_buf;
    size_t out_pos;
    bool initialized;
    bool configuring;
    bool supports_done;
    bool configured;
    bool ended;
    size_t pending_breakpoints;
    int64_t initialize_seq;

    bool stopped;
    int64_t stopped_thread_id;
    char stop_reason[64];
} session;

struct wsap_dap_client {
    wsap_dap_state state;
    wsap_dap_callbacks callbacks;
    struct wsap_process child;
    session main;
    session *children;
    /* The port of an adapter that listens. */
    int port;
    /* The process to which js-debug attaches as soon as its inspector is open, and the time to
     * give up. The time is 0 if nothing waits. */
    struct wsap_node_inspector inspector;
    uint64_t inspector_due_ns;
    /* The session that the inspector shows and that receives commands. */
    session *focus;
    /* The only session that takes breakpoints while on_configure runs, or NULL. */
    session *configure_only;

    wsap_dap_config last_launch;
    bool has_last_launch;
    bool inspector_changed;
    /* The last resumption was a step, which returns to the same session. */
    bool stepping;
    int64_t resume_seq;
    int64_t threads_seq;
    int64_t stack_seq;
    int64_t scopes_seq;
    int64_t variables_seq;
    int64_t set_variable_seq;
    int64_t frame_id;
    int64_t variables_ref;

    wsap_dap_config *configs;
    size_t config_count;
    size_t config_cap;

    watch *watches;
    size_t watch_count;
    size_t watch_cap;

    char *console[WSAP_DAP_CONSOLE_CAP];
    size_t console_head;
    size_t console_count;
    /* The last line has no end yet and belongs to this category. */
    bool console_open;
    char console_category[24];

    wsap_dap_thread *threads;
    size_t thread_count;
    wsap_dap_frame *frames;
    size_t frame_count;
    wsap_dap_scope *scopes;
    size_t scope_count;
    wsap_dap_variable *variables;
    size_t variable_count;

    pending_eval *evals;
    size_t eval_count;
    size_t eval_cap;

    int64_t stopped_thread_id;
    char stop_reason[64];
    int exit_code;
};

static char *dup_str(const char *src)
{
    if (!src)
        return NULL;
    size_t len = strlen(src);
    char *out = malloc(len + 1);
    if (!out)
        return NULL;
    memcpy(out, src, len + 1);
    return out;
}

static char *dup_json_str(yyjson_val *v)
{
    return yyjson_is_str(v) ? dup_str(yyjson_get_str(v)) : NULL;
}

void wsap_dap_config_clear(wsap_dap_config *cfg)
{
    if (!cfg) return;
    free(cfg->label);
    free(cfg->adapter);
    for (size_t i = 0; i < cfg->adapter_arg_count; i++)
        free(cfg->adapter_args[i]);
    free(cfg->adapter_args);
    free(cfg->request);
    free(cfg->program);
    for (size_t i = 0; i < cfg->arg_count; i++)
        free(cfg->args[i]);
    free(cfg->args);
    for (size_t i = 0; i < cfg->env_count; i++) {
        free(cfg->env[i].name);
        free(cfg->env[i].value);
    }
    free(cfg->env);
    free(cfg->cwd);
    free(cfg->options);
    for (size_t i = 0; i < cfg->build_count; i++)
        free(cfg->build[i]);
    free(cfg->build);
    free(cfg->source);
    memset(cfg, 0, sizeof(*cfg));
}

static bool copy_str_list(const char *const *src, size_t count,
                          char ***out_list, size_t *out_count)
{
    *out_list = NULL;
    *out_count = 0;
    if (!src || count == 0)
        return true;
    char **list = calloc(count, sizeof(*list));
    if (!list)
        return false;
    for (size_t i = 0; i < count; i++) {
        list[i] = dup_str(src[i] ? src[i] : "");
        if (!list[i]) {
            for (size_t j = 0; j < i; j++)
                free(list[j]);
            free(list);
            return false;
        }
    }
    *out_list = list;
    *out_count = count;
    return true;
}

static bool copy_env(wsap_dap_config *dst, const wsap_dap_config *src)
{
    if (!src->env_count) return true;
    dst->env = calloc(src->env_count, sizeof(*dst->env));
    if (!dst->env) return false;
    for (size_t i = 0; i < src->env_count; i++) {
        const wsap_dap_env *from = &src->env[i];
        wsap_dap_env *to = &dst->env[dst->env_count++];
        to->name = dup_str(from->name);
        to->value = dup_str(from->value);
        if (!to->name || (from->value && !to->value)) return false;
    }
    return true;
}

bool wsap_dap_config_copy(wsap_dap_config *dst, const wsap_dap_config *src)
{
    if (!dst || !src) return false;
    memset(dst, 0, sizeof(*dst));
    dst->label = dup_str(src->label ? src->label : "");
    dst->adapter = dup_str(src->adapter ? src->adapter : "");
    dst->request = dup_str(src->request ? src->request : "launch");
    dst->program = dup_str(src->program ? src->program : "");
    dst->cwd = src->cwd ? dup_str(src->cwd) : NULL;
    dst->options = dup_str(src->options);
    dst->source = dup_str(src->source);
    dst->attach_pid = src->attach_pid;
    dst->build_is_task = src->build_is_task;
    dst->kind = src->kind;
    dst->registered = src->registered;
    if (!dst->label || !dst->adapter || !dst->request || !dst->program ||
        (src->cwd && !dst->cwd) || (src->options && !dst->options) || (src->source && !dst->source) ||
        !copy_str_list((const char *const *)src->adapter_args,
                       src->adapter_arg_count,
                       &dst->adapter_args, &dst->adapter_arg_count) ||
        !copy_str_list((const char *const *)src->args,
                       src->arg_count, &dst->args, &dst->arg_count) ||
        !copy_str_list((const char *const *)src->build,
                       src->build_count, &dst->build, &dst->build_count) ||
        !copy_env(dst, src)) {
        wsap_dap_config_clear(dst);
        return false;
    }
    return true;
}

static void free_threads(wsap_dap_client *c)
{
    for (size_t i = 0; i < c->thread_count; i++)
        free(c->threads[i].name);
    free(c->threads);
    c->threads = NULL;
    c->thread_count = 0;
}

static void free_frames(wsap_dap_client *c)
{
    for (size_t i = 0; i < c->frame_count; i++) {
        free(c->frames[i].name);
        free(c->frames[i].source_path);
    }
    free(c->frames);
    c->frames = NULL;
    c->frame_count = 0;
}

static void free_scopes(wsap_dap_client *c)
{
    for (size_t i = 0; i < c->scope_count; i++)
        free(c->scopes[i].name);
    free(c->scopes);
    c->scopes = NULL;
    c->scope_count = 0;
}

static void free_variables(wsap_dap_client *c)
{
    for (size_t i = 0; i < c->variable_count; i++) {
        free(c->variables[i].name);
        free(c->variables[i].value);
        free(c->variables[i].type);
    }
    free(c->variables);
    c->variables = NULL;
    c->variable_count = 0;
}

static void clear_scope(wsap_dap_client *c)
{
    c->variables_seq = c->set_variable_seq = c->variables_ref = 0;
    free_variables(c);
}

static void clear_frame(wsap_dap_client *c)
{
    c->frame_id = -1;
    c->scopes_seq = 0;
    free_scopes(c);
    clear_scope(c);
    for (size_t i = 0; i < c->eval_count; i++) free(c->evals[i].expr);
    c->eval_count = 0;
    for (size_t i = 0; i < c->watch_count; i++) {
        free(c->watches[i].result);
        c->watches[i].result = NULL;
        c->watches[i].seq = 0;
    }
}

static void clear_stop(wsap_dap_client *c)
{
    c->threads_seq = c->stack_seq = c->resume_seq = 0;
    free_threads(c);
    free_frames(c);
    clear_frame(c);
    c->stop_reason[0] = '\0';
}

static void set_state(wsap_dap_client *c, wsap_dap_state st)
{
    if (c->state == st)
        return;
    if (st == WSAP_DAP_RUNNING || st == WSAP_DAP_EXITED) clear_stop(c);
    c->inspector_changed = true;
    c->state = st;
    if (c->callbacks.on_state_change)
        c->callbacks.on_state_change(st, c->callbacks.user_data);
}

/* Adds one line to the console. Takes ownership of text. */
static void add_console_line(wsap_dap_client *c, char *text)
{
    size_t idx = (c->console_head + c->console_count) % WSAP_DAP_CONSOLE_CAP;
    if (c->console_count == WSAP_DAP_CONSOLE_CAP) {
        free(c->console[c->console_head]);
        c->console[c->console_head] = NULL;
        c->console_head = (c->console_head + 1) % WSAP_DAP_CONSOLE_CAP;
    } else {
        c->console_count++;
    }
    c->console[idx] = text;
}

/* Returns the end of the terminal control sequence at p within [p, end). */
static const char *skip_escape(const char *p, const char *end)
{
    p++;
    if (p >= end) return end;
    if (*p == '[') {
        for (p++; p < end && (*p < '@' || *p > '~'); p++) {}
    } else if (*p == ']') {
        while (p < end && *p != '\a' && (*p != '\033' || p + 1 >= end || p[1] != '\\')) p++;
        if (p < end && *p == '\033') p++;
    }
    return p < end ? p + 1 : end;
}

/* Copies the text of one line without control sequences. A carriage return starts it again. */
static char *plain_line(const char *before, const char *line, const char *end)
{
    size_t length = strlen(before);
    char *text = malloc(length + (size_t)(end - line) + 1);
    if (!text) return NULL;
    memcpy(text, before, length);
    while (line < end) {
        if (*line == '\033') {
            line = skip_escape(line, end);
            continue;
        }
        if (*line == '\r') length = line + 1 < end ? 0 : length;
        else text[length++] = *line;
        line++;
    }
    text[length] = '\0';
    return text;
}

/* Adds output to the console line by line. If it does not end with a line break, the next output
 * of the same category continues its last line. */
static void push_output(wsap_dap_client *c, const char *category, const char *text)
{
    if (!text || !*text) return;
    if (!category) category = "console";
    bool open = c->console_open && !strcmp(c->console_category, category);
    for (const char *line = text; *line;) {
        const char *end = line + strcspn(line, "\n");
        size_t last = (c->console_head + c->console_count + WSAP_DAP_CONSOLE_CAP - 1) % WSAP_DAP_CONSOLE_CAP;
        char *plain = plain_line(open && c->console[last] ? c->console[last] : "", line, end);
        if (!plain) break;
        if (open) {
            free(c->console[last]);
            c->console[last] = plain;
        } else {
            add_console_line(c, plain);
        }
        open = !*end;
        line = *end ? end + 1 : end;
    }
    c->console_open = open;
    snprintf(c->console_category, sizeof(c->console_category), "%s", category);
    if (c->callbacks.on_output) c->callbacks.on_output(category, text, c->callbacks.user_data);
}

/* Adds a complete message. */
static void push_console(wsap_dap_client *c, const char *category, const char *text)
{
    c->console_open = false;
    push_output(c, category, text);
    c->console_open = false;
}

static void flush_out(session *s)
{
    if (*s->in == WSAP_NO_PIPE || s->out_pos >= s->out_buf.size)
        return;
    struct pollfd pfd = { .fd = wsap_pipe_fd(*s->in), .events = POLLOUT };
    if (poll(&pfd, 1, 0) <= 0 || (pfd.revents & (POLLERR | POLLHUP)))
        return;
    while (s->out_pos < s->out_buf.size) {
        ssize_t nw = wsap_pipe_write(*s->in, s->out_buf.data + s->out_pos,
                                         s->out_buf.size - s->out_pos);
        if (nw > 0) {
            s->out_pos += (size_t)nw;
        } else if (nw < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            break;
        } else if (nw < 0 && errno == EINTR) {
            continue;
        } else {
            break;
        }
    }
    if (s->out_pos >= s->out_buf.size) {
        s->out_buf.size = 0;
        s->out_pos = 0;
    }
}

/* Sends root as the next message of s. Releases mdoc. Returns its number, or -1. */
static int64_t send_message(session *s, yyjson_mut_doc *mdoc, yyjson_mut_val *root)
{
    if (s->next_seq == INT64_MAX) {
        yyjson_mut_doc_free(mdoc);
        return -1;
    }
    int64_t seq = s->next_seq++;
    yyjson_mut_doc_set_root(mdoc, root);
    yyjson_mut_obj_add_int(mdoc, root, "seq", seq);
    size_t body_len = 0;
    char *body = yyjson_mut_write(mdoc, 0, &body_len);
    yyjson_mut_doc_free(mdoc);
    if (!body)
        return -1;
    bool ok = wsap_frame_append(&s->out_buf, body, body_len);
    free(body);
    if (!ok)
        return -1;
    flush_out(s);
    return seq;
}

static int64_t send_request(session *s, const char *command,
                            yyjson_mut_doc *mdoc, yyjson_mut_val *args)
{
    if (*s->in == WSAP_NO_PIPE || !mdoc) {
        yyjson_mut_doc_free(mdoc);
        return -1;
    }
    yyjson_mut_val *root = yyjson_mut_obj(mdoc);
    if (!root) {
        yyjson_mut_doc_free(mdoc);
        return -1;
    }
    yyjson_mut_obj_add_str(mdoc, root, "type", "request");
    yyjson_mut_obj_add_strcpy(mdoc, root, "command", command);
    if (args)
        yyjson_mut_obj_add_val(mdoc, root, "arguments", args);
    return send_message(s, mdoc, root);
}

static void free_session(session *s)
{
    wsap_pipe_close(&s->streams[0]);
    wsap_pipe_close(&s->streams[1]);
    free(s->arguments);
    wsap_frame_clear(&s->reader);
    free(s->out_buf.data);
    free(s);
}

static void close_process(wsap_dap_client *c)
{
    /* The server of js-debug keeps running without a session, and it has no work left. */
    wsap_process_stop(&c->child, c->last_launch.kind == WSAP_DAP_JS ? 0 : 500);
    while (c->children) {
        session *s = c->children;
        c->children = s->next;
        free_session(s);
    }
    session *s = c->focus = &c->main;
    wsap_pipe_close(&s->streams[0]);
    wsap_pipe_close(&s->streams[1]);
    s->in = &c->child.in;
    s->out = &c->child.out;
    wsap_frame_clear(&s->reader);
    s->out_buf.size = 0;
    s->out_pos = 0;
    s->initialize_seq = 0;
    s->initialized = s->configuring = s->configured = s->stopped = false;
    s->pending_breakpoints = 0;
    c->inspector_due_ns = 0;
}

wsap_dap_client *wsap_dap_create(const wsap_dap_callbacks *callbacks)
{
    wsap_dap_client *c = calloc(1, sizeof(*c));
    if (!c)
        return NULL;
    c->state = WSAP_DAP_IDLE;
    c->child.in = c->child.out = c->child.err = WSAP_NO_PIPE;
    c->main = (session){.in = &c->child.in, .out = &c->child.out,
                        .streams = {WSAP_NO_PIPE, WSAP_NO_PIPE}, .next_seq = 1};
    c->focus = &c->main;
    c->frame_id = -1;
    c->stopped_thread_id = NO_THREAD;
    if (callbacks)
        c->callbacks = *callbacks;
    return c;
}

void wsap_dap_destroy(wsap_dap_client *c)
{
    if (!c)
        return;
    c->callbacks = (wsap_dap_callbacks){0};
    wsap_dap_stop(c);
    wsap_dap_config_clear(&c->last_launch);
    wsap_dap_configs_free(c->configs, c->config_count);
    clear_stop(c);
    for (size_t i = 0; i < c->watch_count; i++)
        free(c->watches[i].expr);
    free(c->watches);
    for (size_t i = 0; i < WSAP_DAP_CONSOLE_CAP; i++)
        free(c->console[i]);
    free(c->evals);
    free(c->main.out_buf.data);
    free(c);
}

static char *read_file_text(const char *path, size_t *out_len)
{
    FILE *fp = fopen(path, "rb");
    if (!fp)
        return NULL;
    struct stat st;
    if (fstat(fileno(fp), &st) != 0 || !S_ISREG(st.st_mode) ||
        st.st_size < 0 || (uint64_t)st.st_size > (uint64_t)WSAP_DAP_MAX_CONFIG_BYTES) {
        fclose(fp);
        return NULL;
    }
    size_t sz = (size_t)st.st_size;
    char *buf = malloc(sz + 1u);
    if (!buf) {
        fclose(fp);
        return NULL;
    }
    size_t got = sz > 0u ? fread(buf, 1, sz, fp) : 0u;
    fclose(fp);
    if (got != sz) {
        free(buf);
        return NULL;
    }
    buf[got] = '\0';
    if (out_len)
        *out_len = got;
    return buf;
}

static bool parse_json_str_array(yyjson_val *arr, char ***out_list, size_t *out_count)
{
    *out_list = NULL;
    *out_count = 0;
    if (!yyjson_is_arr(arr))
        return true;
    size_t n = yyjson_arr_size(arr);
    if (n == 0)
        return true;
    char **list = calloc(n, sizeof(*list));
    if (!list)
        return false;
    size_t i, max;
    yyjson_val *v;
    yyjson_arr_foreach(arr, i, max, v) {
        if (yyjson_is_str(v)) {
            char *copy = dup_str(yyjson_get_str(v));
            if (copy)
                list[(*out_count)++] = copy;
        }
    }
    *out_list = list;
    return true;
}

/* Reads an object of environment variables. JSON null removes an inherited variable, and
 * numbers and booleans keep their JSON spelling. */
static bool parse_env(yyjson_val *env, wsap_dap_config *cfg)
{
    size_t i, n = yyjson_obj_size(env);
    if (!n) return true;
    cfg->env = calloc(n, sizeof(*cfg->env));
    if (!cfg->env) return false;
    yyjson_val *name, *value;
    yyjson_obj_foreach(env, i, n, name, value) {
        if (yyjson_is_ctn(value)) continue;
        wsap_dap_env *e = &cfg->env[cfg->env_count++];
        e->name = dup_json_str(name);
        if (yyjson_is_str(value)) e->value = dup_json_str(value);
        else if (!yyjson_is_null(value)) e->value = yyjson_val_write(value, 0, NULL);
        if (!e->name || (!e->value && !yyjson_is_null(value))) return false;
    }
    return true;
}

/* Returns the value of a variable in debug.json as an owned string, or NULL. */
static char *variable_value(const char *name, size_t length, const char *root, const char *file)
{
    char path[PATH_MAX];
    const char *relative = file ? file : "";
    size_t root_length = strlen(root);
    if (!strncmp(relative, root, root_length) && relative[root_length] == '/') relative += root_length + 1;
#define IS(text) (length == sizeof(text) - 1 && !memcmp(name, text, length))
    if (IS("WORKTREE_ROOT")) return dup_str(root);
    if (!file) return NULL;
    if (IS("FILE")) return dup_str(file);
    if (IS("RELATIVE_FILE")) return dup_str(relative);
    const char *slash = strrchr(file, '/');
    if (IS("FILENAME")) return dup_str(slash ? slash + 1 : file);
    bool directory = IS("DIRNAME"), stem = IS("STEM");
    if (!directory && !stem && !IS("RELATIVE_DIR")) return NULL;
#undef IS
    if (snprintf(path, sizeof(path), "%s", stem ? slash ? slash + 1 : file : directory ? file : relative) >=
        (int)sizeof(path)) return NULL;
    char *end = strrchr(path, stem ? '.' : '/');
    if (end) *end = '\0';
    else if (!stem) *path = '\0';
    return dup_str(path);
}

/* Replaces $ZED_NAME, ${ZED_NAME}, and ${ZED_NAME:default} inside the strings of a JSON text.
 * Leaves a variable without a value as it is. Takes ownership of raw. */
static char *expand_variables(char *raw, size_t *length, const char *root, const char *file)
{
    if (!strstr(raw, "$ZED_") && !strstr(raw, "${ZED_")) return raw;
    struct wsap_capture out = {0};
    bool ok = true;
    for (const char *p = raw; ok && *p;) {
        bool braces = !strncmp(p, "${ZED_", 6);
        if (!braces && strncmp(p, "$ZED_", 5)) {
            size_t plain = 1 + strcspn(p + 1, "$");
            ok = wsap_capture_append(&out, p, plain);
            p += plain;
            continue;
        }
        const char *name = p + (braces ? 6 : 5), *end = name;
        while (isalnum((unsigned char)*end) || *end == '_') end++;
        char *value = variable_value(name, (size_t)(end - name), root, file);
        const char *next = end;
        if (braces) {
            next += strcspn(next, "}\"");
            if (*next != '}') next = NULL;
            else if (!value && *end == ':') value = strndup(end + 1, (size_t)(next - end - 1));
            if (next) next++;
        }
        if (!value || !next) {
            ok = wsap_capture_append(&out, p, (size_t)(end - p));
            p = end;
        } else {
            for (const char *c = value; ok && *c; c++) {
                if (*c == '"' || *c == '\\') ok = wsap_capture_append(&out, "\\", 1);
                ok = ok && wsap_capture_append(&out, c, 1);
            }
            p = next;
        }
        free(value);
    }
    free(raw);
    if (!ok) {
        free(out.data);
        return NULL;
    }
    *length = out.size;
    return out.data;
}

/* The editor handles these keys. The adapter receives all others unchanged. */
static bool own_key(const char *key)
{
    static const char *const keys[] = {
        "label", "name", "adapter", "adapterArgs", "request", "program", "args", "env", "cwd", "processId", "build",
    };
    for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); i++)
        if (!strcmp(key, keys[i])) return true;
    return false;
}

static bool parse_options(yyjson_val *object, wsap_dap_config *cfg)
{
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) return false;
    yyjson_mut_val *options = yyjson_mut_obj(doc), *name, *copy;
    size_t i, max;
    yyjson_val *key, *value;
    bool ok = options != NULL;
    yyjson_mut_doc_set_root(doc, options);
    yyjson_obj_foreach(object, i, max, key, value) {
        if (own_key(yyjson_get_str(key))) continue;
        name = yyjson_val_mut_copy(doc, key);
        copy = yyjson_val_mut_copy(doc, value);
        ok = ok && name && copy && yyjson_mut_obj_add(options, name, copy);
    }
    if (ok && yyjson_mut_obj_size(options)) ok = (cfg->options = yyjson_mut_write(doc, 0, NULL)) != NULL;
    yyjson_mut_doc_free(doc);
    return ok;
}

/* Zed writes the build step as the label of a task or as an object with a command. */
static bool parse_build(yyjson_val *build, wsap_dap_config *cfg)
{
    const char *command = yyjson_get_str(yyjson_is_str(build) ? build : yyjson_obj_get(build, "command"));
    if (!command) return true;
    cfg->build_is_task = yyjson_is_str(build);
    char **args = NULL;
    size_t count = 0;
    yyjson_val *args_val = yyjson_obj_get(build, "args");
    if (args_val && !parse_json_str_array(args_val, &args, &count)) return false;
    cfg->build = calloc(count + 1, sizeof(*cfg->build));
    if (cfg->build && (cfg->build[0] = dup_str(command))) {
        cfg->build_count = count + 1;
        for (size_t i = 0; i < count; i++) cfg->build[i + 1] = args[i];
    } else {
        for (size_t i = 0; i < count; i++) free(args[i]);
    }
    free(args);
    return cfg->build_count != 0;
}

bool wsap_dap_load_configs(const char *root_dir, const char *file, wsap_dap_config **out_configs,
                           size_t *out_count, char *error, size_t error_size)
{
    if (!root_dir || !out_configs || !out_count)
        return false;
    *out_configs = NULL;
    *out_count = 0;
    if (error && error_size)
        snprintf(error, error_size, "Could not load the debug configurations");

    static const char *const k_rel[] = { ".wsap/debug.json", ".zed/debug.json" };
    char *raw = NULL;
    const char *name = NULL;
    size_t raw_len = 0;
    for (size_t i = 0; i < sizeof(k_rel) / sizeof(k_rel[0]); i++) {
        name = k_rel[i];
        char *path = wsap_project_resolve_path(root_dir, k_rel[i]);
        if (!path)
            return false;
        raw = read_file_text(path, &raw_len);
        free(path);
        if (raw)
            break;
    }
    if (!raw)
        return true;
    raw = expand_variables(raw, &raw_len, root_dir, file);
    if (!raw)
        return false;

    yyjson_read_flag flags = YYJSON_READ_ALLOW_COMMENTS | YYJSON_READ_ALLOW_TRAILING_COMMAS;
    yyjson_read_err invalid;
    yyjson_doc *doc = yyjson_read_opts(raw, raw_len, flags, NULL, &invalid);
    if (!doc) {
        size_t line = 1;
        for (size_t i = 0; i < invalid.pos && i < raw_len; i++) line += raw[i] == '\n';
        if (error && error_size)
            snprintf(error, error_size, "%s, line %zu: %s", name, line, invalid.msg);
    }
    free(raw);
    if (!doc)
        return false;
    yyjson_val *root = yyjson_doc_get_root(doc);
    yyjson_val *arr = yyjson_is_arr(root) ? root : yyjson_obj_get(root, "configurations");
    if (!yyjson_is_arr(arr)) {
        if (error && error_size)
            snprintf(error, error_size, "%s: expected a list of configurations", name);
        yyjson_doc_free(doc);
        return false;
    }

    size_t n = yyjson_arr_size(arr);
    wsap_dap_config *cfgs = n ? calloc(n, sizeof(*cfgs)) : NULL;
    if (n > 0 && !cfgs) {
        yyjson_doc_free(doc);
        return false;
    }
    size_t count = 0;
    if (cfgs) {
        size_t i, max;
        yyjson_val *cv;
        yyjson_arr_foreach(arr, i, max, cv) {
            if (!yyjson_is_obj(cv))
                continue;
            wsap_dap_config *cfg = &cfgs[count++];
            cfg->label = dup_json_str(yyjson_obj_get(cv, "label"));
            if (!cfg->label)
                cfg->label = dup_json_str(yyjson_obj_get(cv, "name"));
            cfg->adapter = dup_json_str(yyjson_obj_get(cv, "adapter"));
            cfg->request = dup_json_str(yyjson_obj_get(cv, "request"));
            cfg->program = dup_json_str(yyjson_obj_get(cv, "program"));
            cfg->cwd = wsap_project_resolve_path(root_dir, yyjson_get_str(yyjson_obj_get(cv, "cwd")));
            cfg->source = dup_str(name);
            if (!cfg->cwd || !cfg->source || !parse_env(yyjson_obj_get(cv, "env"), cfg) ||
                !parse_options(cv, cfg) || !parse_build(yyjson_obj_get(cv, "build"), cfg)) {
                wsap_dap_configs_free(cfgs, count);
                yyjson_doc_free(doc);
                return false;
            }
            yyjson_val *pid = yyjson_obj_get(cv, "processId");
            if (yyjson_is_sint(pid)) {
                int64_t val = yyjson_get_sint(pid);
                if (val >= INT_MIN && val <= INT_MAX) cfg->attach_pid = (int)val;
            } else if (yyjson_is_uint(pid) && yyjson_get_uint(pid) <= (uint64_t)INT_MAX) {
                cfg->attach_pid = (int)yyjson_get_uint(pid);
            }
            (void)parse_json_str_array(yyjson_obj_get(cv, "adapterArgs"),
                                       &cfg->adapter_args, &cfg->adapter_arg_count);
            (void)parse_json_str_array(yyjson_obj_get(cv, "args"),
                                       &cfg->args, &cfg->arg_count);
        }
    }
    yyjson_doc_free(doc);
    *out_configs = cfgs;
    *out_count = count;
    return true;
}

void wsap_dap_configs_free(wsap_dap_config *configs, size_t count)
{
    if (!configs)
        return;
    for (size_t i = 0; i < count; i++)
        wsap_dap_config_clear(&configs[i]);
    free(configs);
}

/* Adds a path that stays valid when the project folder moves. */
static bool add_path(yyjson_mut_doc *doc, yyjson_mut_val *object, const char *key, const char *path, const char *root)
{
    static const char variable[] = "$ZED_WORKTREE_ROOT";
    size_t length = strlen(root);
    if (strncmp(path, root, length) || (path[length] && path[length] != '/'))
        return yyjson_mut_obj_add_strcpy(doc, object, key, path);
    size_t size = sizeof(variable) + strlen(path + length);
    char *text = malloc(size);
    if (!text) return false;
    snprintf(text, size, "%s%s", variable, path + length);
    bool ok = yyjson_mut_obj_add_strcpy(doc, object, key, text);
    free(text);
    return ok;
}

static bool add_strings(yyjson_mut_doc *doc, yyjson_mut_val *object, const char *key, char *const *items, size_t count)
{
    if (!count) return true;
    yyjson_mut_val *list = yyjson_mut_obj_add_arr(doc, object, key);
    for (size_t i = 0; i < count; i++)
        if (!yyjson_mut_arr_add_str(doc, list, items[i])) return false;
    return list != NULL;
}

char *wsap_dap_config_json(const wsap_dap_config *cfg, const char *root)
{
    if (!cfg || !root) return NULL;
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) return NULL;
    yyjson_mut_val *object = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, object);
    bool ok = object && yyjson_mut_obj_add_str(doc, object, "label", cfg->label) &&
              yyjson_mut_obj_add_str(doc, object, "adapter", cfg->adapter) &&
              add_strings(doc, object, "adapterArgs", cfg->adapter_args, cfg->adapter_arg_count) &&
              yyjson_mut_obj_add_str(doc, object, "request", cfg->request ? cfg->request : "launch");
    if (cfg->build_count && cfg->build_is_task) {
        ok = ok && yyjson_mut_obj_add_str(doc, object, "build", cfg->build[0]);
    } else if (cfg->build_count) {
        yyjson_mut_val *build = yyjson_mut_obj_add_obj(doc, object, "build");
        ok = ok && yyjson_mut_obj_add_str(doc, build, "command", cfg->build[0]) &&
             add_strings(doc, build, "args", cfg->build + 1, cfg->build_count - 1);
    }
    if (cfg->program && *cfg->program) ok = ok && add_path(doc, object, "program", cfg->program, root);
    if (cfg->options) {
        yyjson_doc *options = yyjson_read(cfg->options, strlen(cfg->options), 0);
        yyjson_val *opts_root = yyjson_doc_get_root(options);
        if (yyjson_is_obj(opts_root)) {
            size_t i, max;
            yyjson_val *key, *value;
            yyjson_obj_foreach(opts_root, i, max, key, value) {
                yyjson_mut_val *k = yyjson_val_mut_copy(doc, key);
                yyjson_mut_val *v = yyjson_val_mut_copy(doc, value);
                ok = ok && k && v && yyjson_mut_obj_add(object, k, v);
            }
        } else {
            ok = false;
        }
        yyjson_doc_free(options);
    }
    ok = ok && add_strings(doc, object, "args", cfg->args, cfg->arg_count);
    if (cfg->env_count) {
        yyjson_mut_val *env = yyjson_mut_obj_add_obj(doc, object, "env");
        for (size_t i = 0; i < cfg->env_count; i++)
            ok = ok && (cfg->env[i].value ? yyjson_mut_obj_add_str(doc, env, cfg->env[i].name, cfg->env[i].value)
                                          : yyjson_mut_obj_add_null(doc, env, cfg->env[i].name));
    }
    if (cfg->attach_pid > 0) ok = ok && yyjson_mut_obj_add_int(doc, object, "processId", cfg->attach_pid);
    if (cfg->cwd && strcmp(cfg->cwd, root)) ok = ok && add_path(doc, object, "cwd", cfg->cwd, root);
    char *json = ok ? yyjson_mut_write(doc, YYJSON_WRITE_PRETTY, NULL) : NULL;
    yyjson_mut_doc_free(doc);
    return json;
}

bool wsap_dap_add_config(wsap_dap_client *c, const wsap_dap_config *config)
{
    if (!c || !config)
        return false;
    if (c->config_count == c->config_cap) {
        size_t ncap = c->config_cap ? c->config_cap * 2 : 8;
        wsap_dap_config *next = realloc(c->configs, ncap * sizeof(*next));
        if (!next)
            return false;
        c->configs = next;
        c->config_cap = ncap;
    }
    if (!wsap_dap_config_copy(&c->configs[c->config_count], config))
        return false;
    c->configs[c->config_count++].registered = true;
    return true;
}

void wsap_dap_clear_configs(wsap_dap_client *c)
{
    if (!c) return;
    for (size_t i = 0; i < c->config_count; ++i) wsap_dap_config_clear(&c->configs[i]);
    c->config_count = 0;
}

size_t wsap_dap_config_count(const wsap_dap_client *c)
{
    return c ? c->config_count : 0;
}

const wsap_dap_config *wsap_dap_config_get(const wsap_dap_client *c, size_t index)
{
    if (!c || index >= c->config_count)
        return NULL;
    return &c->configs[index];
}

wsap_dap_state wsap_dap_get_state(const wsap_dap_client *c)
{
    return c ? c->state : WSAP_DAP_IDLE;
}

int wsap_dap_poll_fd(const wsap_dap_client *c)
{
    return c ? wsap_pipe_fd(c->child.out) : -1;
}

int wsap_dap_error_fd(const wsap_dap_client *c)
{
    return c ? wsap_pipe_fd(c->child.err) : -1;
}

size_t wsap_dap_child_fds(const wsap_dap_client *c, int fds[WSAP_DAP_CHILD_FD_MAX])
{
    size_t n = 0;
    if (c && c->main.streams[1] != WSAP_NO_PIPE) fds[n++] = wsap_pipe_fd(c->main.streams[1]);
    for (const session *s = c ? c->children : NULL; s && n < WSAP_DAP_CHILD_FD_MAX; s = s->next)
        fds[n++] = wsap_pipe_fd(*s->out);
    return n;
}

bool wsap_dap_needs_poll(const wsap_dap_client *c)
{
    if (!c || c->child.in == WSAP_NO_PIPE) return false;
    if (c->inspector_due_ns) return true;
    size_t n = 0;
    for (const session *s = &c->main; s; s = s == &c->main ? c->children : s->next)
        if (s->out_pos < s->out_buf.size || n++ > WSAP_DAP_CHILD_FD_MAX) return true;
    return false;
}

static void launch_failed(wsap_dap_client *c, const char *message)
{
    push_console(c, "stderr", message);
    c->exit_code = -1;
    set_state(c, WSAP_DAP_EXITED);
}

/* A child session that fails leaves the rest of the debuggee running. */
static void session_failed(wsap_dap_client *c, session *s, const char *message)
{
    if (s == &c->main) {
        launch_failed(c, message);
        return;
    }
    push_console(c, "stderr", message);
    s->ended = true;
}

static bool send_initialize(wsap_dap_client *c, session *s)
{
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) return false;
    yyjson_mut_val *args = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_str(doc, args, "clientID", "wsap_editor");
    yyjson_mut_obj_add_str(doc, args, "adapterID", c->last_launch.kind == WSAP_DAP_DEBUGPY ? "python" : "wsap_dap");
    yyjson_mut_obj_add_str(doc, args, "pathFormat", "path");
    yyjson_mut_obj_add_bool(doc, args, "linesStartAt1", true);
    yyjson_mut_obj_add_bool(doc, args, "columnsStartAt1", true);
    yyjson_mut_obj_add_bool(doc, args, "supportsVariableType", true);
    yyjson_mut_obj_add_bool(doc, args, "supportsStartDebuggingRequest", true);
    s->initialize_seq = send_request(s, "initialize", doc, args);
    return s->initialize_seq > 0;
}

/* Reports whether the program was running before the debugger started. */
static bool attaches(const wsap_dap_config *cfg)
{
    return cfg->attach_pid > 0 || (cfg->request && !strcmp(cfg->request, "attach"));
}

static void add_default(yyjson_mut_doc *doc, yyjson_mut_val *args, const char *key, yyjson_mut_val *value)
{
    if (!yyjson_mut_obj_get(args, key)) yyjson_mut_obj_add_val(doc, args, key, value);
}

static void put(yyjson_mut_doc *doc, yyjson_mut_val *args, const char *key, yyjson_mut_val *value)
{
    yyjson_mut_obj_put(args, yyjson_mut_str(doc, key), value);
}

static void add_debugpy(yyjson_mut_doc *doc, yyjson_mut_val *args, const wsap_dap_config *lc, bool attach)
{
    put(doc, args, "type", yyjson_mut_str(doc, "python"));
    put(doc, args, "request", yyjson_mut_str(doc, attach ? "attach" : "launch"));
    if (attach) return;
    yyjson_mut_obj_add_str(doc, args, "name", *lc->label ? lc->label : "Python File");
    /* The editor has no terminal for the program, so its output has to reach the console. */
    put(doc, args, "console", yyjson_mut_str(doc, "internalConsole"));
    put(doc, args, "redirectOutput", yyjson_mut_true(doc));
    yyjson_mut_val *python = yyjson_mut_arr(doc);
    yyjson_mut_arr_add_str(doc, python, lc->adapter);
    add_default(doc, args, "python", python);
}

/* js-debug knows its targets by the names in this list. Zed and VS Code accept the short ones. */
static const char *js_type(const char *name)
{
    static const char *const types[][2] = {
        {"chrome", "pwa-chrome"}, {"msedge", "pwa-msedge"}, {"edge", "pwa-msedge"}, {"node", "pwa-node"},
    };
    for (size_t i = 0; name && i < sizeof(types) / sizeof(*types); i++)
        if (!strcmp(name, types[i][0])) return types[i][1];
    return name ? name : "pwa-node";
}

/* Deno waits for a debugger only with an option, and another program can use its default port. */
static void add_deno(yyjson_mut_doc *doc, yyjson_mut_val *args)
{
    const char *runtime = yyjson_mut_get_str(yyjson_mut_obj_get(args, "runtimeExecutable"));
    for (const char *p = runtime; p && *p; p++)
        if (*p == '/' || *p == '\\') runtime = p + 1;
    if (!runtime || (strcmp(runtime, "deno") && strcmp(runtime, "deno.exe")) ||
        yyjson_mut_obj_get(args, "attachSimplePort")) return;
    int port = wsap_free_loopback_port();
    if (port <= 0) return;
    char option[64];
    snprintf(option, sizeof(option), "--inspect-wait=127.0.0.1:%d", port);
    if (!yyjson_mut_is_arr(yyjson_mut_obj_get(args, "runtimeArgs"))) {
        yyjson_mut_val *run = yyjson_mut_arr(doc);
        yyjson_mut_arr_add_str(doc, run, "run");
        put(doc, args, "runtimeArgs", run);
    }
    /* The option follows the command, such as "run" or "test". */
    yyjson_mut_val *list = yyjson_mut_obj_get(args, "runtimeArgs");
    yyjson_mut_arr_insert(list, yyjson_mut_strcpy(doc, option), yyjson_mut_arr_size(list) ? 1 : 0);
    yyjson_mut_obj_add_int(doc, args, "attachSimplePort", port);
}

static void add_js(yyjson_mut_doc *doc, yyjson_mut_val *args, const wsap_dap_config *lc, bool attach, int port)
{
    const char *type = js_type(yyjson_mut_get_str(yyjson_mut_obj_get(args, "type")));
    put(doc, args, "type", yyjson_mut_str(doc, type));
    put(doc, args, "request", yyjson_mut_str(doc, attach ? "attach" : "launch"));
    if (lc->cwd) yyjson_mut_obj_add_str(doc, args, "__workspaceFolder", lc->cwd);
    yyjson_mut_val *skipped = yyjson_mut_arr(doc);
    yyjson_mut_arr_add_str(doc, skipped, "<node_internals>/**");
    add_default(doc, args, "skipFiles", skipped);
    if (strcmp(type, "pwa-node")) {
        /* js-debug would create a new profile for each launch and never remove it. */
        char *profile = attach ? NULL : wsap_js_debug_profile(lc->cwd ? lc->cwd : "", type);
        if (profile) add_default(doc, args, "userDataDir", yyjson_mut_strcpy(doc, profile));
        free(profile);
        return;
    }
    /* Packages often name source maps that they do not contain. */
    yyjson_mut_val *maps = yyjson_mut_arr(doc);
    yyjson_mut_arr_add_str(doc, maps, "**");
    yyjson_mut_arr_add_str(doc, maps, "!**/node_modules/**");
    add_default(doc, args, "resolveSourceMapLocations", maps);
    if (attach && lc->attach_pid > 0) {
        put(doc, args, "address", yyjson_mut_str(doc, "127.0.0.1"));
        put(doc, args, "port", yyjson_mut_int(doc, port));
    }
    if (attach) return;
    /* The default of js-debug shows only what the program logs, without the output of its
     * streams and of other programs. */
    put(doc, args, "console", yyjson_mut_str(doc, "internalConsole"));
    add_default(doc, args, "outputCapture", yyjson_mut_str(doc, "std"));
    add_deno(doc, args);
}

static bool package_manager(const char *program)
{
    static const char *const names[] = {"npm", "npx", "pnpm", "yarn", "bun"};
    for (size_t i = 0; i < sizeof(names) / sizeof(*names); i++)
        if (!strcmp(program, names[i])) return true;
    return false;
}

static bool send_launch(wsap_dap_client *c, session *s)
{
    const wsap_dap_config *lc = &c->last_launch;
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) return false;
    if (s->arguments) {
        yyjson_doc *config = yyjson_read(s->arguments, strlen(s->arguments), 0);
        yyjson_mut_val *args = yyjson_val_mut_copy(doc, yyjson_doc_get_root(config));
        yyjson_doc_free(config);
        return send_request(s, s->launch ? "launch" : "attach", doc, args) > 0;
    }
    yyjson_doc *options = lc->options ? yyjson_read(lc->options, strlen(lc->options), 0) : NULL;
    yyjson_val *opts_root = yyjson_doc_get_root(options);
    yyjson_mut_val *args = yyjson_is_obj(opts_root) ? yyjson_val_mut_copy(doc, opts_root) : yyjson_mut_obj(doc);
    yyjson_doc_free(options);
    if (!args) {
        yyjson_mut_doc_free(doc);
        return false;
    }
    bool attach = attaches(lc);
    if (lc->attach_pid > 0 && lc->kind != WSAP_DAP_JS)
        yyjson_mut_obj_add_int(doc, args, lc->kind == WSAP_DAP_PLAIN ? "pid" : "processId", lc->attach_pid);
    if (lc->kind == WSAP_DAP_DELVE) {
        add_default(doc, args, "mode", yyjson_mut_str(doc, attach ? "local" : "debug"));
        yyjson_mut_obj_add_str(doc, args, "outputMode", "remote");
    }
    if (lc->kind == WSAP_DAP_DEBUGPY) add_debugpy(doc, args, lc, attach);
    if (lc->kind == WSAP_DAP_JS) add_js(doc, args, lc, attach, wsap_node_inspector_port(&c->inspector));
    if (attach) return send_request(s, "attach", doc, args) > 0;
    /* js-debug starts a package manager as a runtime, because its scripts select the program. */
    bool script = lc->kind == WSAP_DAP_JS && package_manager(lc->program);
    if (script) add_default(doc, args, "runtimeExecutable", yyjson_mut_str(doc, lc->program));
    /* Embedded Python launches retain the source path for Save on Rerun.
     * Debugpy accepts exactly one of code, module, and program. */
    else if (*lc->program && !(lc->kind == WSAP_DAP_DEBUGPY && yyjson_mut_obj_get(args, "code")))
        yyjson_mut_obj_add_str(doc, args, "program", lc->program);
    if (lc->cwd) yyjson_mut_obj_add_str(doc, args, "cwd", lc->cwd);
    yyjson_mut_val *arr = yyjson_mut_arr(doc);
    for (size_t i = 0; i < lc->arg_count; i++) yyjson_mut_arr_add_str(doc, arr, lc->args[i]);
    if (script) add_default(doc, args, "runtimeArgs", arr);
    else yyjson_mut_obj_add_val(doc, args, "args", arr);
    if (lc->env_count) {
        yyjson_mut_val *env = yyjson_mut_obj_add_obj(doc, args, "env");
        for (size_t i = 0; i < lc->env_count; i++) {
            const wsap_dap_env *e = &lc->env[i];
            put(doc, env, e->name, e->value ? yyjson_mut_str(doc, e->value) : yyjson_mut_null(doc));
        }
    }
    return send_request(s, "launch", doc, args) > 0;
}

/* An initialized event can arrive before or after the initialize response.
 * Some adapters withhold the launch response until configuration completes. */
static void configure(wsap_dap_client *c, session *s)
{
    if (s->initialize_seq || !s->initialized || s->configured || s->ended || c->state == WSAP_DAP_EXITED)
        return;
    if (!s->configuring) {
        s->configuring = true;
        c->configure_only = s;
        if (c->callbacks.on_configure) c->callbacks.on_configure(c->callbacks.user_data);
        c->configure_only = NULL;
    }
    if (s->pending_breakpoints) return;
    s->configured = true;
    if (s->supports_done) {
        yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
        if (!doc || send_request(s, "configurationDone", doc, yyjson_mut_obj(doc)) < 0)
            session_failed(c, s, "Could not finish debugger configuration");
    }
}

static void show_stop(wsap_dap_client *c, session *s)
{
    clear_stop(c);
    c->focus = s;
    c->stopped_thread_id = s->stopped_thread_id;
    memcpy(c->stop_reason, s->stop_reason, sizeof(c->stop_reason));
    set_state(c, WSAP_DAP_STOPPED);
    wsap_dap_request_threads(c);
    if (c->stopped_thread_id != NO_THREAD) wsap_dap_request_stack(c, c->stopped_thread_id);
}

/* Shows a session that stopped while another one had the inspector. */
static bool show_waiting_stop(wsap_dap_client *c)
{
    if (c->state == WSAP_DAP_EXITED) return false;
    for (session *s = &c->main; s; s = s == &c->main ? c->children : s->next) {
        if (!s->stopped || s->ended) continue;
        show_stop(c, s);
        return true;
    }
    return false;
}

static void stopped(wsap_dap_client *c, session *s, yyjson_val *body)
{
    if (c->state == WSAP_DAP_EXITED) return;
    const char *reason = yyjson_get_str(yyjson_obj_get(body, "reason"));
    s->stopped = true;
    yyjson_val *thread = yyjson_obj_get(body, "threadId");
    s->stopped_thread_id = yyjson_is_int(thread) ? yyjson_get_sint(thread) : NO_THREAD;
    snprintf(s->stop_reason, sizeof(s->stop_reason), "%s", reason ? reason : "stopped");
    if (c->state != WSAP_DAP_STOPPED || s == c->focus) show_stop(c, s);
}

static void resumed(wsap_dap_client *c, session *s)
{
    s->stopped = false;
    if (s != c->focus || c->state == WSAP_DAP_EXITED) return;
    set_state(c, WSAP_DAP_RUNNING);
    if (!c->stepping) show_waiting_stop(c);
}

static bool disconnect(session *s, bool terminate)
{
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) return false;
    yyjson_mut_val *args = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_bool(doc, args, "terminateDebuggee", terminate);
    return send_request(s, "disconnect", doc, args) > 0;
}

/* Opens the session that a startDebugging request describes. debugpy requests one for each
 * Python process that the debuggee starts, and that process waits until it is attached.
 * js-debug requests one for each process or page, including the first, on its own port. */
static bool start_child(wsap_dap_client *c, yyjson_val *request)
{
    yyjson_val *config = yyjson_obj_get(request, "configuration");
    bool launch = yyjson_equals_str(yyjson_obj_get(request, "request"), "launch"), ipv6 = false;
    int port = c->port;
    if (c->last_launch.kind != WSAP_DAP_JS) {
        /* An adapter on another computer is not supported. */
        yyjson_val *address = yyjson_obj_get(config, "connect");
        const char *host = yyjson_get_str(yyjson_obj_get(address, "host"));
        ipv6 = host && !strcmp(host, "::1");
        if (launch || !host || (!ipv6 && strcmp(host, "127.0.0.1") && strcmp(host, "localhost"))) return false;
        yyjson_val *port_val = yyjson_obj_get(address, "port");
        if (!yyjson_is_uint(port_val) || yyjson_get_uint(port_val) == 0 ||
            yyjson_get_uint(port_val) > UINT16_MAX) return false;
        port = (int)yyjson_get_uint(port_val);
    }
    session *s = calloc(1, sizeof(*s));
    if (!s) return false;
    s->streams[0] = s->streams[1] = WSAP_NO_PIPE;
    s->in = &s->streams[0];
    s->out = &s->streams[1];
    s->next_seq = 1;
    s->launch = launch;
    s->arguments = yyjson_val_write(config, 0, NULL);
    if (!s->arguments || !wsap_connect_loopback(port, ipv6, s->in, s->out) || !send_initialize(c, s)) {
        free_session(s);
        return false;
    }
    session **end = &c->children;
    while (*end) end = &(*end)->next;
    *end = s;
    if (c->state != WSAP_DAP_STOPPED) {
        /* Pause interrupts the newest process, such as a server rather than its reloader. */
        clear_stop(c);
        c->stopped_thread_id = NO_THREAD;
        c->focus = s;
    }
    return true;
}

static void handle_request(wsap_dap_client *c, session *s, yyjson_val *root)
{
    const char *cmd = yyjson_get_str(yyjson_obj_get(root, "command"));
    if (!cmd || c->state == WSAP_DAP_EXITED) return;
    bool start = !strcmp(cmd, "startDebugging");
    bool ok = start && start_child(c, yyjson_obj_get(root, "arguments"));
    if (start && !ok) push_console(c, "stderr", "Could not attach to a process that the program started");
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) return;
    yyjson_mut_val *reply = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_str(doc, reply, "type", "response");
    yyjson_mut_obj_add_sint(doc, reply, "request_seq", yyjson_get_sint(yyjson_obj_get(root, "seq")));
    yyjson_mut_obj_add_str(doc, reply, "command", cmd);
    yyjson_mut_obj_add_bool(doc, reply, "success", ok);
    if (!ok) yyjson_mut_obj_add_str(doc, reply, "message", start ? "cannot attach" : "not supported");
    send_message(s, doc, reply);
}

/* Closes child sessions that ended. Runs after all sessions were read, so that a new session
 * cannot take the descriptor of a closed one before the event loop sees the change. */
static void close_ended_children(wsap_dap_client *c)
{
    for (session **link = &c->children; *link;) {
        session *s = *link;
        if (!s->ended) {
            link = &s->next;
            continue;
        }
        *link = s->next;
        if (c->focus == s) {
            c->focus = &c->main;
            for (session *n = c->children; n; n = n->next) c->focus = n;
            c->stopped_thread_id = NO_THREAD;
            if (c->state == WSAP_DAP_STOPPED) set_state(c, WSAP_DAP_RUNNING);
            else clear_stop(c);
            show_waiting_stop(c);
        }
        free_session(s);
    }
}

static void evaluate_reply(wsap_dap_client *c, int64_t seq, const char *result, bool success)
{
    if (seq <= 0) return;
    for (size_t i = 0; i < c->watch_count; i++) {
        watch *w = &c->watches[i];
        if (w->seq != seq) continue;
        w->seq = 0;
        free(w->result);
        w->result = dup_str(result);
        c->inspector_changed = true;
        return;
    }
    for (size_t i = 0; i < c->eval_count; i++) {
        if (c->evals[i].seq != seq) continue;
        char *expr = c->evals[i].expr;
        c->evals[i] = c->evals[--c->eval_count];
        push_console(c, success ? "eval" : "stderr", result);
        if (c->callbacks.on_evaluate)
            c->callbacks.on_evaluate(expr, result, !success, c->callbacks.user_data);
        free(expr);
        break;
    }
}

static void read_threads(wsap_dap_client *c, yyjson_val *arr)
{
    free_threads(c);
    size_t i, n = yyjson_arr_size(arr);
    if (!n || !(c->threads = calloc(n, sizeof(*c->threads)))) return;
    yyjson_val *item;
    yyjson_arr_foreach(arr, i, n, item) {
        yyjson_val *id = yyjson_obj_get(item, "id");
        if (!yyjson_is_int(id)) continue;
        wsap_dap_thread *t = &c->threads[c->thread_count++];
        t->id = yyjson_get_sint(id);
        t->name = dup_json_str(yyjson_obj_get(item, "name"));
    }
    if (c->thread_count && c->stopped_thread_id == NO_THREAD && c->state == WSAP_DAP_STOPPED)
        wsap_dap_request_stack(c, c->threads[0].id);
}

/* Returns the owned path of a source file in the form that the editor uses. */
static char *source_path(yyjson_val *value)
{
    char *path = dup_json_str(value);
#ifdef _WIN32
    /* Adapters write backslashes and drive letters in either case. */
    char *file = path ? realpath(path, NULL) : NULL;
    if (file) {
        free(path);
        return file;
    }
#endif
    return path;
}

static void read_frames(wsap_dap_client *c, yyjson_val *arr)
{
    size_t i, n = yyjson_arr_size(arr);
    if (!n || !(c->frames = calloc(n, sizeof(*c->frames)))) return;
    yyjson_val *item;
    yyjson_arr_foreach(arr, i, n, item) {
        yyjson_val *id = yyjson_obj_get(item, "id");
        if (!yyjson_is_int(id)) continue;
        wsap_dap_frame *f = &c->frames[c->frame_count++];
        f->id = yyjson_get_sint(id);
        f->name = dup_json_str(yyjson_obj_get(item, "name"));
        f->source_path = source_path(yyjson_obj_get(yyjson_obj_get(item, "source"), "path"));
        uint64_t line = yyjson_get_uint(yyjson_obj_get(item, "line"));
        uint64_t column = yyjson_get_uint(yyjson_obj_get(item, "column"));
        f->line = line > UINT32_MAX ? UINT32_MAX : (uint32_t)line;
        f->column = column > UINT32_MAX ? UINT32_MAX : (uint32_t)column;
    }
    if (c->frame_count) wsap_dap_request_scopes(c, c->frames[0].id);
}

static void read_scopes(wsap_dap_client *c, yyjson_val *arr)
{
    size_t i, n = yyjson_arr_size(arr);
    if (!n || !(c->scopes = calloc(n, sizeof(*c->scopes)))) return;
    yyjson_val *item;
    int64_t ref = 0;
    bool found = false;
    yyjson_arr_foreach(arr, i, n, item) {
        if (!yyjson_is_obj(item)) continue;
        wsap_dap_scope *s = &c->scopes[c->scope_count++];
        s->name = dup_json_str(yyjson_obj_get(item, "name"));
        s->variables_ref = yyjson_get_sint(yyjson_obj_get(item, "variablesReference"));
        s->expensive = yyjson_is_true(yyjson_obj_get(item, "expensive"));
        if (s->expensive || s->variables_ref <= 0) continue;
        /* js-debug lists several local scopes, the innermost block first. */
        bool locals = yyjson_equals_str(yyjson_obj_get(item, "presentationHint"), "locals") ||
                      (s->name && strcasecmp(s->name, "locals") == 0);
        if (!ref || (locals && !found)) ref = s->variables_ref;
        found = found || locals;
    }
    if (ref) wsap_dap_request_variables(c, ref);
}

static void read_variables(wsap_dap_client *c, yyjson_val *arr)
{
    size_t i, n = yyjson_arr_size(arr);
    if (!n || !(c->variables = calloc(n, sizeof(*c->variables)))) return;
    yyjson_val *item;
    yyjson_arr_foreach(arr, i, n, item) {
        if (!yyjson_is_obj(item)) continue;
        wsap_dap_variable *v = &c->variables[c->variable_count++];
        v->name = dup_json_str(yyjson_obj_get(item, "name"));
        v->value = dup_json_str(yyjson_obj_get(item, "value"));
        v->type = dup_json_str(yyjson_obj_get(item, "type"));
        v->variables_ref = yyjson_get_sint(yyjson_obj_get(item, "variablesReference"));
    }
}

static void handle_response(wsap_dap_client *c, session *s, yyjson_val *root)
{
    const char *cmd = yyjson_get_str(yyjson_obj_get(root, "command"));
    int64_t seq = yyjson_get_sint(yyjson_obj_get(root, "request_seq"));
    bool success = yyjson_is_true(yyjson_obj_get(root, "success"));
    yyjson_val *body = yyjson_obj_get(root, "body");
    const char *error = yyjson_get_str(yyjson_obj_get(root, "message"));
    if (cmd && !strcmp(cmd, "disconnect")) {
        /* debugpy waits for the end of its input before it exits. */
        if (s == &c->main) wsap_pipe_close(s->in);
        else s->ended = true;
    }
    if (!cmd || seq <= 0 || c->state == WSAP_DAP_EXITED) return;
    bool shown = s == c->focus;
    if (shown && success && (seq == c->threads_seq || seq == c->stack_seq || seq == c->scopes_seq ||
                             seq == c->variables_seq)) c->inspector_changed = true;
    if (!error) error = "Debugger request failed";
    if (seq == s->initialize_seq) {
        s->initialize_seq = 0;
        s->supports_done = yyjson_is_true(yyjson_obj_get(body, "supportsConfigurationDoneRequest"));
        if (success && s == &c->main && c->last_launch.kind == WSAP_DAP_JS && c->last_launch.attach_pid > 0)
            c->inspector_due_ns = wsap_clock_ns() + INSPECTOR_TIMEOUT_NS;
        else if (!success || !send_launch(c, s)) session_failed(c, s, error);
        else configure(c, s);
    } else if (!strcmp(cmd, "launch") || !strcmp(cmd, "attach") || !strcmp(cmd, "configurationDone")) {
        if (!success) session_failed(c, s, error);
        else if (c->state == WSAP_DAP_STARTING && strcmp(cmd, "configurationDone") != 0)
            set_state(c, WSAP_DAP_RUNNING);
    } else if (!strcmp(cmd, "setBreakpoints")) {
        if (!success) push_console(c, "stderr", error);
        yyjson_val *arr = yyjson_obj_get(body, "breakpoints");
        if (yyjson_is_arr(arr)) {
            size_t i, n;
            yyjson_val *item;
            yyjson_arr_foreach(arr, i, n, item) {
                if (!yyjson_is_false(yyjson_obj_get(item, "verified"))) continue;
                const char *message = yyjson_get_str(yyjson_obj_get(item, "message"));
                /* js-debug verifies a breakpoint later, when the program loads the file. */
                if (c->last_launch.kind != WSAP_DAP_JS) push_console(c, "stderr", message ? message : "Unverified breakpoint");
            }
        }
        if (s->pending_breakpoints) s->pending_breakpoints--;
        configure(c, s);
    } else if (!shown) {
        /* Numbers of the remaining requests belong to the session in the inspector. */
        return;
    } else if (!strcmp(cmd, "evaluate")) {
        const char *res = success ? yyjson_get_str(yyjson_obj_get(body, "result")) : error;
        evaluate_reply(c, seq, res ? res : "", success);
    } else if (seq == c->resume_seq) {
        c->resume_seq = 0;
        if (success) resumed(c, s);
        else push_console(c, "stderr", error);
    } else if (seq == c->threads_seq) {
        c->threads_seq = 0;
        if (success) read_threads(c, yyjson_obj_get(body, "threads"));
    } else if (seq == c->stack_seq) {
        c->stack_seq = 0;
        if (success) read_frames(c, yyjson_obj_get(body, "stackFrames"));
        else push_console(c, "stderr", error);
    } else if (seq == c->scopes_seq) {
        c->scopes_seq = 0;
        if (success) read_scopes(c, yyjson_obj_get(body, "scopes"));
        else push_console(c, "stderr", error);
    } else if (seq == c->variables_seq) {
        c->variables_seq = 0;
        if (success) read_variables(c, yyjson_obj_get(body, "variables"));
        else push_console(c, "stderr", error);
    } else if (seq == c->set_variable_seq) {
        c->set_variable_seq = 0;
        if (success) wsap_dap_request_variables(c, c->variables_ref);
        else push_console(c, "stderr", error);
    }
}

static void disconnect_children(wsap_dap_client *c)
{
    for (session *s = c->children; s; s = s->next)
        if (!s->ended && !disconnect(s, false)) s->ended = true;
}

/* Leaves out the lines with which Node.js and Deno announce the debugger. js-debug prints an exit
 * code instead of sending an event, but only if it does not capture the output of the program. */
static void push_js_output(wsap_dap_client *c, const char *category, const char *text)
{
    static const char *const notices[] = {
        "Debugger attached.", "Waiting for the debugger to disconnect...", "Debugger listening on ws://",
        "For help, see: https://nodejs.org/", "Debugger ending on ws://", "Debugger session started.",
        "Debugger session ended", "Visit chrome://inspect to connect", "Deno is waiting for debugger to connect.",
    };
    static const char prefix[] = "Process exited with code ";
    if (!strncmp(text, prefix, sizeof(prefix) - 1u)) {
        char *end = NULL;
        errno = 0;
        long code = strtol(text + sizeof(prefix) - 1u, &end, 10);
        if (end != text + sizeof(prefix) - 1u && errno == 0 && code >= INT_MIN && code <= INT_MAX) {
            c->exit_code = (int)code;
            return;
        }
    }
    struct wsap_capture kept = {0};
    bool ok = true;
    for (const char *line = text; ok && *line;) {
        size_t length = strcspn(line, "\n");
        length += line[length] == '\n';
        bool notice = false;
        for (size_t i = 0; !notice && i < sizeof(notices) / sizeof(*notices); i++)
            notice = !strncmp(line, notices[i], strlen(notices[i]));
        ok = notice || wsap_capture_append(&kept, line, length);
        line += length;
    }
    push_output(c, category, ok ? kept.data : text);
    free(kept.data);
}

static void dispatch_message(wsap_dap_client *c, session *s, const char *json, size_t len)
{
    yyjson_doc *doc = yyjson_read(json, len, 0);
    if (!doc)
        return;
    yyjson_val *root = yyjson_doc_get_root(doc);
    if (!yyjson_is_obj(root)) {
        yyjson_doc_free(doc);
        return;
    }

    const char *type = yyjson_get_str(yyjson_obj_get(root, "type"));
    if (!type) {
        yyjson_doc_free(doc);
        return;
    }

    if (strcmp(type, "event") == 0) {
        const char *ev = yyjson_get_str(yyjson_obj_get(root, "event"));
        yyjson_val *body = yyjson_obj_get(root, "body");
        if (!ev) {
            yyjson_doc_free(doc);
            return;
        }
        if (strcmp(ev, "initialized") == 0) {
            s->initialized = true;
            configure(c, s);
        } else if (strcmp(ev, "stopped") == 0) {
            stopped(c, s, body);
        } else if (strcmp(ev, "continued") == 0) {
            resumed(c, s);
        } else if (s != &c->main && (!strcmp(ev, "exited") || !strcmp(ev, "terminated"))) {
            /* Output can follow the exit, and only the main session has a visible exit code. */
            if (!strcmp(ev, "terminated")) {
                s->stopped = false;
                /* js-debug finishes only after each session disconnected. */
                s->ended = c->last_launch.kind != WSAP_DAP_JS || !disconnect(s, false);
            }
        } else if (strcmp(ev, "exited") == 0) {
            if (yyjson_is_obj(body)) {
                yyjson_val *ec = yyjson_obj_get(body, "exitCode");
                if (yyjson_is_int(ec))
                    c->exit_code = (int)yyjson_get_int(ec);
            }
            set_state(c, WSAP_DAP_EXITED);
        } else if (strcmp(ev, "terminated") == 0) {
            set_state(c, WSAP_DAP_EXITED);
            /* The adapter runs until the client disconnects. Other processes of the program
             * can continue. */
            if (c->last_launch.kind == WSAP_DAP_JS) disconnect_children(c);
            (void)disconnect(s, false);
        } else if (strcmp(ev, "output") == 0 && yyjson_is_obj(body)) {
            const char *cat = yyjson_get_str(yyjson_obj_get(body, "category"));
            const char *out = yyjson_get_str(yyjson_obj_get(body, "output"));
            if (cat && !strcmp(cat, "telemetry")) out = NULL;
            if (out && c->last_launch.kind == WSAP_DAP_JS) push_js_output(c, cat, out);
            else push_output(c, cat, out);
        }
        yyjson_doc_free(doc);
        return;
    }

    if (strcmp(type, "response") == 0) handle_response(c, s, root);
    else if (strcmp(type, "request") == 0) handle_request(c, s, root);

    yyjson_doc_free(doc);
}

bool wsap_dap_take_inspector_change(wsap_dap_client *c)
{
    if (!c || !c->inspector_changed) return false;
    c->inspector_changed = false;
    return true;
}

/* Reads and dispatches the available messages of s. Sets *open to false at the end of its
 * stream and after an error. Writes the I/O error number or zero to error. */
static int read_session(wsap_dap_client *c, session *s, bool *open, int *error)
{
    int status = wsap_frame_receive(&s->reader, *s->out, 32, s->out == &s->streams[1]);
    *open = status > 0;
    *error = status < 0 ? errno : 0;
    if (status < 0) return 0;

    int dispatched = 0;
    while (!s->ended) {
        const char *body;
        size_t length;
        enum wsap_frame_result result = wsap_frame_next(&s->reader, &body, &length);
        if (result == WSAP_FRAME_WAIT) break;
        if (result == WSAP_FRAME_HEADER_TOO_LARGE) {
            session_failed(c, s, "Debugger message header too large");
            *open = false;
            break;
        }
        dispatch_message(c, s, body, length);
        ++dispatched;
    }
    return dispatched;
}

/* Reads the standard output of an adapter that listens on a port. Connects when the output
 * names the port, such as "DAP server listening at: 127.0.0.1:4711". Sets *open to false if
 * the adapter ends before that or if the connection fails. */
static int read_listener(wsap_dap_client *c, bool *open)
{
    session *s = &c->main;
    char tmp[4096];
    ssize_t nr = 1;
    int count = 0;
    while (count < 32 && (nr = wsap_pipe_read(c->child.out, tmp, sizeof(tmp) - 1)) > 0) {
        tmp[nr] = '\0';
        count++;
        if (*s->in != WSAP_NO_PIPE) {
            push_output(c, "stdout", tmp);
            continue;
        }
        struct wsap_capture *input = &s->reader.input;
        if (input->size > sizeof(tmp) || !wsap_capture_append(input, tmp, (size_t)nr)) {
            *open = false;
            break;
        }
        const char *address = strstr(input->data, "listening at");
        const char *end = address ? strchr(address, '\n') : NULL;
        if (!end) continue;
        const char *colon = end;
        while (colon > address && *colon != ':') colon--;
        char *port_end = NULL;
        errno = 0;
        long port = *colon == ':' ? strtol(colon + 1, &port_end, 10) : 0;
        c->port = (errno == 0 && port_end != colon + 1 && port > 0 && port <= UINT16_MAX) ? (int)port : 0;
        bool ipv6 = strstr(address, "[::1]") != NULL;
        wsap_frame_clear(&s->reader);
        if (!wsap_connect_loopback(c->port, ipv6, s->in, s->out) ||
            !send_initialize(c, s)) {
            *open = false;
            break;
        }
    }
    if (!nr && *s->in == WSAP_NO_PIPE) *open = false;
    return count;
}

static bool listens(const wsap_dap_config *cfg)
{
    return cfg->kind == WSAP_DAP_DELVE || cfg->kind == WSAP_DAP_JS;
}

/* Reads and writes all connections. Sets *open to false when the adapter ended, with the error
 * or zero in *error. Returns the number of messages. */
static int serve_sessions(wsap_dap_client *c, bool *open, int *error)
{
    int dispatched = 0;
    *open = true;
    *error = 0;
    flush_out(&c->main);
    if (listens(&c->last_launch)) dispatched += read_listener(c, open);
    if (*c->main.out != WSAP_NO_PIPE) dispatched += read_session(c, &c->main, open, error);
    if (*error) return dispatched;
    if (c->inspector_due_ns && c->state != WSAP_DAP_EXITED) {
        bool ready = wsap_node_inspector_port(&c->inspector) > 0, late = wsap_clock_ns() > c->inspector_due_ns;
        if (ready || late) c->inspector_due_ns = 0;
        if (ready ? !send_launch(c, &c->main) : late) launch_failed(c, "The process did not open a port for the debugger.");
    }
    for (session *s = c->children; s; s = s->next) {
        bool child_open;
        int child_error;
        flush_out(s);
        dispatched += read_session(c, s, &child_open, &child_error);
        /* Closing the connection lets a process continue that outlives the main program. */
        if (!child_open || (c->state == WSAP_DAP_EXITED && c->last_launch.kind != WSAP_DAP_JS)) s->ended = true;
        if (s->ended) dispatched++;
    }
    close_ended_children(c);
    return dispatched;
}

int wsap_dap_poll(wsap_dap_client *c)
{
    if (!c || c->child.out == WSAP_NO_PIPE)
        return -1;

    char tmp[8192];
    int dispatched = 0;
    for (unsigned i = 0; i < 32 && c->child.err != WSAP_NO_PIPE; ++i) {
        ssize_t nr = wsap_pipe_read(c->child.err, tmp, sizeof(tmp) - 1);
        if (nr <= 0) {
            if (!nr || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR))
                wsap_pipe_close(&c->child.err);
            break;
        }
        tmp[nr] = '\0';
        push_output(c, "stderr", tmp);
        dispatched++;
    }
    bool open;
    int error;
    dispatched += serve_sessions(c, &open, &error);
    if (error) {
        close_process(c);
        set_state(c, WSAP_DAP_EXITED);
        return -1;
    }

    if (!open || (c->state == WSAP_DAP_EXITED && c->exit_code == -1)) {
        if (c->state == WSAP_DAP_STARTING)
            launch_failed(c, c->last_launch.kind == WSAP_DAP_DEBUGPY
                                 ? "Could not start Python debugging. Check debugpy in the selected interpreter."
                                 : "The debug adapter closed during startup.");
        close_process(c);
        set_state(c, WSAP_DAP_EXITED);
        return dispatched > 0 ? dispatched : -1;
    }
    return dispatched;
}

bool wsap_dap_launch(wsap_dap_client *c, const wsap_dap_config *config)
{
    if (!c || !config || !config->adapter || !config->adapter[0]) return false;
    wsap_dap_config cloned;
    if (!wsap_dap_config_copy(&cloned, config)) return false;
    if (c->child.in != WSAP_NO_PIPE) wsap_dap_stop(c);
    else close_process(c);
    clear_stop(c);
    c->stopped_thread_id = NO_THREAD;
    c->exit_code = cloned.kind == WSAP_DAP_JS ? WSAP_DAP_EXIT_UNKNOWN : 0;
    c->has_last_launch = false;
    wsap_dap_config_clear(&c->last_launch);
    c->last_launch = cloned;
    struct wsap_spawn spec = { .cwd = cloned.cwd, .errors = WSAP_CAPTURE };
    char *venv = cloned.kind == WSAP_DAP_DEBUGPY ? wsap_python_normalize_venv(cloned.adapter) : NULL;
    char *env[3] = {0};
    bool ready = wsap_python_environment(venv, env);
    if (ready && cloned.kind == WSAP_DAP_JS) env[0] = wsap_node_environment(cloned.adapter);
    spec.env = (const char *const *)env;
    spec.env_count = env[0] ? (env[1] ? 2u : 1u) : 0u;
    if (ready && cloned.kind == WSAP_DAP_JS && cloned.attach_pid > 0 &&
        !wsap_node_open_inspector(&c->inspector, cloned.attach_pid)) {
        free(env[0]);
        free(env[1]);
        launch_failed(c, "Could not attach. The process does not run Node.js or belongs to another user.");
        return false;
    }
    bool started = ready && wsap_start_tool(&c->child, spec, cloned.adapter,
                                              (const char *const *)cloned.adapter_args,
                                              cloned.adapter_arg_count);
    free(venv);
    free(env[0]);
    free(env[1]);
    if (!started) {
        char message[256];
        snprintf(message, sizeof(message), "Could not start the debug adapter \"%.200s\"", cloned.adapter);
        launch_failed(c, message);
        return false;
    }
    if (listens(&cloned)) {
        c->main.in = &c->main.streams[0];
        c->main.out = &c->main.streams[1];
    }
    set_state(c, WSAP_DAP_STARTING);
    if (!listens(&cloned) && !send_initialize(c, &c->main)) {
        close_process(c);
        launch_failed(c, "Could not initialize the debug adapter");
        return false;
    }
    c->has_last_launch = true;
    return true;
}

bool wsap_dap_start(wsap_dap_client *c, const char *adapter_cmd,
                    const char *const *adapter_args, size_t adapter_arg_count,
                    const char *program, const char *const *args,
                    size_t arg_count, const char *cwd, int attach_pid)
{
    wsap_dap_config config = {
        .adapter = (char *)adapter_cmd,
        .adapter_args = (char **)adapter_args,
        .adapter_arg_count = adapter_arg_count,
        .request = (char *)(attach_pid > 0 ? "attach" : "launch"),
        .program = (char *)(program ? program : ""),
        .args = (char **)args,
        .arg_count = arg_count,
        .cwd = (char *)cwd,
        .attach_pid = attach_pid,
    };
    return wsap_dap_launch(c, &config);
}

bool wsap_dap_start_python(wsap_dap_client *c, const char *interpreter,
                           const char *program, const char *cwd)
{
    if (!program || !*program || !cwd || !*cwd) return false;
    char *args[] = { "-Xfrozen_modules=off", "-m", "debugpy.adapter" };
    wsap_dap_config config = {
        .adapter = (char *)interpreter, .adapter_args = args,
        .adapter_arg_count = sizeof(args) / sizeof(args[0]),
        .program = (char *)program, .cwd = (char *)cwd, .kind = WSAP_DAP_DEBUGPY,
    };
    return wsap_dap_launch(c, &config);
}

const wsap_dap_config *wsap_dap_direct_launch(const wsap_dap_client *c)
{
    return c && c->has_last_launch && !c->last_launch.registered ? &c->last_launch : NULL;
}

bool wsap_dap_start_config(wsap_dap_client *c, size_t index)
{
    return wsap_dap_launch(c, wsap_dap_config_get(c, index));
}

static bool send_breakpoints(session *s, const char *file, const struct wsap_breakpoints *points)
{
    yyjson_mut_doc *mdoc = yyjson_mut_doc_new(NULL);
    if (!mdoc)
        return false;
    yyjson_mut_val *args = yyjson_mut_obj(mdoc);
    yyjson_mut_val *src = yyjson_mut_obj(mdoc);
    yyjson_mut_obj_add_strcpy(mdoc, src, "path", file);
    yyjson_mut_obj_add_val(mdoc, args, "source", src);
    yyjson_mut_val *bps = yyjson_mut_arr(mdoc);
    for (size_t i = 0; i < points->count; i++) {
        const struct wsap_breakpoint *point = &points->items[i];
        if (!point->enabled) continue;
        yyjson_mut_val *bp = yyjson_mut_obj(mdoc);
        yyjson_mut_obj_add_uint(mdoc, bp, "line", (uint64_t)point->line + 1u);
        if (point->condition[0]) yyjson_mut_obj_add_str(mdoc, bp, "condition", point->condition);
        if (point->log_message[0]) yyjson_mut_obj_add_str(mdoc, bp, "logMessage", point->log_message);
        yyjson_mut_arr_add_val(bps, bp);
    }
    yyjson_mut_obj_add_val(mdoc, args, "breakpoints", bps);
    if (send_request(s, "setBreakpoints", mdoc, args) <= 0) return false;
    if (!s->configured) s->pending_breakpoints++;
    return true;
}

bool wsap_dap_set_breakpoints(wsap_dap_client *c, const char *file,
                              const struct wsap_breakpoints *points)
{
    if (!c || !file || !*file || !points || c->state == WSAP_DAP_EXITED)
        return false;
    bool any = false, all = true;
    for (session *s = &c->main; s; s = s == &c->main ? c->children : s->next) {
        if (!s->configuring || s->ended || (c->configure_only && s != c->configure_only)) continue;
        any = true;
        all = send_breakpoints(s, file, points) && all;
    }
    return any && all;
}

static bool send_thread_cmd(wsap_dap_client *c, const char *cmd)
{
    bool pause = !strcmp(cmd, "pause");
    if (!c || c->resume_seq || c->state != (pause ? WSAP_DAP_RUNNING : WSAP_DAP_STOPPED))
        return false;
    /* While a step runs, another session can already wait for the inspector. */
    if (pause && show_waiting_stop(c)) return true;
    yyjson_mut_doc *mdoc = yyjson_mut_doc_new(NULL);
    if (!mdoc) return false;
    yyjson_mut_val *args = yyjson_mut_obj(mdoc);
    yyjson_mut_obj_add_int(mdoc, args, "threadId", c->stopped_thread_id == NO_THREAD ? 0 : c->stopped_thread_id);
    int64_t seq = send_request(c->focus, cmd, mdoc, args);
    if (!pause && seq > 0) {
        c->resume_seq = seq;
        c->stepping = strcmp(cmd, "continue") != 0;
    }
    return seq > 0;
}

bool wsap_dap_continue(wsap_dap_client *c) { return send_thread_cmd(c, "continue"); }
bool wsap_dap_pause(wsap_dap_client *c) { return send_thread_cmd(c, "pause"); }
bool wsap_dap_step_over(wsap_dap_client *c) { return send_thread_cmd(c, "next"); }
bool wsap_dap_step_into(wsap_dap_client *c) { return send_thread_cmd(c, "stepIn"); }
bool wsap_dap_step_out(wsap_dap_client *c) { return send_thread_cmd(c, "stepOut"); }

bool wsap_dap_stop(wsap_dap_client *c)
{
    if (!c)
        return false;
    if (c->child.in != WSAP_NO_PIPE) {
        bool running = c->state != WSAP_DAP_EXITED;
        bool sent = disconnect(&c->main, !attaches(&c->last_launch)) && running;
        if (sent && c->last_launch.kind == WSAP_DAP_JS) {
            /* js-debug starts the program in its own process group and ends it only after this
             * request. It closes the connection after all sessions left. */
            bool open = true;
            int error = 0;
            set_state(c, WSAP_DAP_EXITED);
            for (int i = 0; i < 500 && open && !error && !wsap_process_wait(&c->child, 2); i++)
                (void)serve_sessions(c, &open, &error);
        } else if (sent) {
            /* The adapter needs time to deliver termination to its debuggee. */
            wsap_pipe_close(c->main.in);
            wsap_process_wait(&c->child, 150);
        }
    }
    close_process(c);
    set_state(c, WSAP_DAP_EXITED);
    return true;
}

static bool same_text(const char *a, const char *b)
{
    return !strcmp(a ? a : "", b ? b : "");
}

static bool same_strings(char *const *a, size_t a_count, char *const *b, size_t b_count)
{
    if (a_count != b_count) return false;
    for (size_t i = 0; i < a_count; i++)
        if (strcmp(a[i], b[i])) return false;
    return true;
}

static bool same_launch(const wsap_dap_config *a, const wsap_dap_config *b)
{
    if (a->attach_pid != b->attach_pid || a->env_count != b->env_count || a->build_is_task != b->build_is_task ||
        strcmp(a->adapter, b->adapter) || strcmp(a->request, b->request) || strcmp(a->program, b->program) ||
        !same_text(a->cwd, b->cwd) || !same_text(a->options, b->options) ||
        !same_strings(a->args, a->arg_count, b->args, b->arg_count) ||
        !same_strings(a->adapter_args, a->adapter_arg_count, b->adapter_args, b->adapter_arg_count) ||
        !same_strings(a->build, a->build_count, b->build, b->build_count)) return false;
    for (size_t i = 0; i < a->env_count; i++) {
        const char *x = a->env[i].value, *y = b->env[i].value;
        if (strcmp(a->env[i].name, b->env[i].name) || !x != !y || (x && strcmp(x, y))) return false;
    }
    return true;
}

const wsap_dap_config *wsap_dap_rerun_config(const wsap_dap_client *c)
{
    if (!c || !c->has_last_launch) return NULL;
    const wsap_dap_config *last = &c->last_launch, *match = NULL;
    if (!last->registered) return last;
    for (size_t i = 0; i < c->config_count; ++i) {
        if (same_launch(last, &c->configs[i])) return &c->configs[i];
        /* An edited configuration keeps its label. */
        if (!match && last->label[0] && !strcmp(last->label, c->configs[i].label)) match = &c->configs[i];
    }
    return match;
}

bool wsap_dap_rerun(wsap_dap_client *c)
{
    const wsap_dap_config *config = wsap_dap_rerun_config(c);
    if (!config) return false;
    if (config->registered) (void)wsap_dap_stop(c);
    return wsap_dap_launch(c, config);
}

static int64_t evaluate(wsap_dap_client *c, const char *expr, int64_t frame_id)
{
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) return -1;
    yyjson_mut_val *args = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_str(doc, args, "expression", expr);
    yyjson_mut_obj_add_str(doc, args, "context", "watch");
    if (frame_id >= 0) yyjson_mut_obj_add_int(doc, args, "frameId", frame_id);
    return send_request(c->focus, "evaluate", doc, args);
}

bool wsap_dap_evaluate(wsap_dap_client *c, const char *expr, int64_t frame_id)
{
    if (!c || !expr || !*expr || c->state != WSAP_DAP_STOPPED) return false;
    if (c->eval_count == c->eval_cap) {
        size_t ncap = c->eval_cap ? c->eval_cap * 2 : 16;
        pending_eval *next = realloc(c->evals, ncap * sizeof(*next));
        if (!next) return false;
        c->evals = next;
        c->eval_cap = ncap;
    }
    char *copy = dup_str(expr);
    if (!copy) return false;
    int64_t seq = evaluate(c, expr, frame_id);
    if (seq <= 0) {
        free(copy);
        return false;
    }
    c->evals[c->eval_count++] = (pending_eval){seq, copy};
    return true;
}

bool wsap_dap_request_threads(wsap_dap_client *c)
{
    if (!c || (c->state != WSAP_DAP_STOPPED && c->state != WSAP_DAP_RUNNING)) return false;
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) return false;
    c->threads_seq = send_request(c->focus, "threads", doc, NULL);
    return c->threads_seq > 0;
}

static int64_t request_ref(wsap_dap_client *c, const char *cmd, const char *key, int64_t id)
{
    if (!c || c->state != WSAP_DAP_STOPPED || id < 0) return -1;
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) return -1;
    yyjson_mut_val *args = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_int(doc, args, key, id);
    return send_request(c->focus, cmd, doc, args);
}

bool wsap_dap_request_stack(wsap_dap_client *c, int64_t thread_id)
{
    int64_t seq = request_ref(c, "stackTrace", "threadId", thread_id);
    if (seq <= 0) return false;
    c->stack_seq = seq;
    c->stopped_thread_id = thread_id;
    free_frames(c);
    clear_frame(c);
    return true;
}

bool wsap_dap_request_scopes(wsap_dap_client *c, int64_t frame_id)
{
    int64_t seq = request_ref(c, "scopes", "frameId", frame_id);
    if (seq <= 0) return false;
    clear_frame(c);
    c->frame_id = frame_id;
    c->scopes_seq = seq;
    for (size_t i = 0; i < c->watch_count; i++)
        c->watches[i].seq = evaluate(c, c->watches[i].expr, frame_id);
    if (c->callbacks.on_frame) {
        for (size_t i = 0; i < c->frame_count; i++) {
            if (c->frames[i].id != frame_id) continue;
            c->callbacks.on_frame(&c->frames[i], c->callbacks.user_data);
            break;
        }
    }
    return true;
}

bool wsap_dap_request_variables(wsap_dap_client *c, int64_t variables_ref)
{
    if (variables_ref <= 0) return false;
    int64_t seq = request_ref(c, "variables", "variablesReference", variables_ref);
    if (seq <= 0) return false;
    clear_scope(c);
    c->variables_seq = seq;
    c->variables_ref = variables_ref;
    return true;
}

int64_t wsap_dap_frame_id(const wsap_dap_client *c)
{
    return c ? c->frame_id : -1;
}

int64_t wsap_dap_variables_ref(const wsap_dap_client *c)
{
    return c ? c->variables_ref : 0;
}

bool wsap_dap_set_variable(wsap_dap_client *c, int64_t variables_ref,
                           const char *name, const char *value)
{
    if (!c || !name || !value || variables_ref <= 0 || variables_ref != c->variables_ref)
        return false;
    yyjson_mut_doc *mdoc = yyjson_mut_doc_new(NULL);
    if (!mdoc)
        return false;
    yyjson_mut_val *args = yyjson_mut_obj(mdoc);
    yyjson_mut_obj_add_int(mdoc, args, "variablesReference", variables_ref);
    yyjson_mut_obj_add_strcpy(mdoc, args, "name", name);
    yyjson_mut_obj_add_strcpy(mdoc, args, "value", value);
    c->set_variable_seq = send_request(c->focus, "setVariable", mdoc, args);
    return c->set_variable_seq > 0;
}

bool wsap_dap_add_watch(wsap_dap_client *c, const char *expr)
{
    if (!c || !expr || !expr[0])
        return false;
    if (c->watch_count == c->watch_cap) {
        size_t ncap = c->watch_cap ? c->watch_cap * 2 : 8;
        watch *next = realloc(c->watches, ncap * sizeof(*next));
        if (!next)
            return false;
        c->watches = next;
        c->watch_cap = ncap;
    }
    char *copy = dup_str(expr);
    if (!copy)
        return false;
    watch *w = &c->watches[c->watch_count++];
    *w = (watch){ .expr = copy };
    if (c->frame_id >= 0) w->seq = evaluate(c, copy, c->frame_id);
    return true;
}

bool wsap_dap_remove_watch(wsap_dap_client *c, size_t index)
{
    if (!c || index >= c->watch_count)
        return false;
    free(c->watches[index].expr);
    free(c->watches[index].result);
    if (index + 1 < c->watch_count) {
        memmove(&c->watches[index], &c->watches[index + 1],
                (c->watch_count - index - 1) * sizeof(c->watches[0]));
    }
    c->watch_count--;
    return true;
}

size_t wsap_dap_watch_count(const wsap_dap_client *c)
{
    return c ? c->watch_count : 0;
}

const char *wsap_dap_watch_get(const wsap_dap_client *c, size_t index)
{
    if (!c || index >= c->watch_count)
        return NULL;
    return c->watches[index].expr;
}

const char *wsap_dap_watch_result(const wsap_dap_client *c, size_t index)
{
    return c && index < c->watch_count ? c->watches[index].result : NULL;
}

size_t wsap_dap_console_count(const wsap_dap_client *c)
{
    return c ? c->console_count : 0;
}

const char *wsap_dap_console_get(const wsap_dap_client *c, size_t index)
{
    if (!c || index >= c->console_count)
        return NULL;
    return c->console[(c->console_head + index) % WSAP_DAP_CONSOLE_CAP];
}

const wsap_dap_thread *wsap_dap_threads(const wsap_dap_client *c, size_t *out_count)
{
    if (out_count)
        *out_count = c ? c->thread_count : 0;
    return c ? c->threads : NULL;
}

const wsap_dap_frame *wsap_dap_frames(const wsap_dap_client *c, size_t *out_count)
{
    if (out_count)
        *out_count = c ? c->frame_count : 0;
    return c ? c->frames : NULL;
}

const wsap_dap_scope *wsap_dap_scopes(const wsap_dap_client *c, size_t *out_count)
{
    if (out_count)
        *out_count = c ? c->scope_count : 0;
    return c ? c->scopes : NULL;
}

const wsap_dap_variable *wsap_dap_variables(const wsap_dap_client *c, size_t *out_count)
{
    if (out_count)
        *out_count = c ? c->variable_count : 0;
    return c ? c->variables : NULL;
}

int64_t wsap_dap_stopped_thread_id(const wsap_dap_client *c)
{
    return c ? c->stopped_thread_id : NO_THREAD;
}

const char *wsap_dap_stop_reason(const wsap_dap_client *c)
{
    return c ? c->stop_reason : "";
}

int wsap_dap_exit_code(const wsap_dap_client *c)
{
    return c ? c->exit_code : 0;
}
