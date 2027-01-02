#define _XOPEN_SOURCE 700
#define _DARWIN_C_SOURCE

#include "ide/python/pytest.h"
#include "ide/config_file.h"
#include "ide/debug/config.h"
#include "platform/path.h"
#include "ide/python/python.h"
#include "ide/process/subprocess.h"
#include "pytest_runner.h"

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <yyjson.h>

enum { MAX_CASES = 65536, MAX_EVENT = 256 * 1024, MAX_OUTPUT = 32 * 1024 * 1024 };

struct wsap_pytest_io {
    struct wsap_process child;
    struct wsap_capture output;
    char *selection;
    size_t sent, length, total, index;
    bool finished, reported;
};

static char *selection_json(const struct wsap_pytest *run, size_t index, size_t *length)
{
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) return NULL;
    yyjson_mut_val *selection = index == SIZE_MAX ? yyjson_mut_arr(doc) : yyjson_mut_obj(doc);
    char *json = NULL;
    if (!selection) goto done;
    yyjson_mut_doc_set_root(doc, selection);
    if (index != SIZE_MAX) {
        const struct wsap_test_result *row = &run->items[index];
        if (!yyjson_mut_obj_add_str(doc, selection, "id", row->id)) goto done;
        /* Distributed runs can return IDs without local collection. Omit
         * unknown inputs and reserve an empty string for a known empty set. */
        if ((run->total || row->params) &&
            !yyjson_mut_obj_add_str(doc, selection, "params", row->params ? row->params : "")) goto done;
        if (!yyjson_mut_obj_add_bool(doc, selection, "project", !run->path)) goto done;
    } else {
        for (size_t i = 0; i < run->count; ++i) {
            const struct wsap_test_result *row = &run->items[i];
            if (row->status == WSAP_TEST_FAILED && !row->collection &&
                !yyjson_mut_arr_add_str(doc, selection, row->id)) goto done;
        }
    }
    json = yyjson_mut_write(doc, 0, length);
done:
    yyjson_mut_doc_free(doc);
    return json;
}

const char *wsap_pytest_path(const struct wsap_pytest *run, size_t index)
{
    if (!run || index >= run->count) return NULL;
    return run->path ? run->path : run->items[index].path;
}

static bool contains_term(const char *text, const char *term, size_t length)
{
    if (!text) return false;
    int first = tolower((unsigned char)*term);
    for (; *text; ++text)
        if (tolower((unsigned char)*text) == first && !strncasecmp(text, term, length)) return true;
    return false;
}

static bool same_value(const char *a, size_t na, const char *b, size_t nb)
{
    if (na >= 2 && (*a == '\'' || *a == '"') && *a == a[na - 1]) {
        ++a;
        na -= 2;
    }
    if (nb >= 2 && (*b == '\'' || *b == '"') && *b == b[nb - 1]) {
        ++b;
        nb -= 2;
    }
    return na == nb && !strncasecmp(a, b, na);
}

static bool parameter_matches(const char *params, const char *term, size_t key, size_t length)
{
    while (params && *params) {
        size_t n = strcspn(params, "\n");
        if (n >= key && !strncasecmp(params, term, key))
            return same_value(params + key, n - key, term + key, length - key);
        params += n;
        if (*params) ++params;
    }
    return false;
}

bool wsap_pytest_matches(const struct wsap_test_result *row, const char *query)
{
    while (query && *query) {
        query += strspn(query, " \t");
        size_t n = strcspn(query, " \t");
        if (!n) break;
        const char *equal = memchr(query, '=', n);
        if (equal && equal != query && equal + 1 < query + n) {
            size_t key = (size_t)(equal + 1 - query);
            if (query[key] == '\'' || query[key] == '"') {
                const char *end = strchr(query + key + 1, query[key]);
                if (end) n = (size_t)(end + 1 - query);
            }
            if (!parameter_matches(row->params, query, key, n)) return false;
        } else if (!contains_term(row->id, query, n) && !contains_term(row->params, query, n)) {
            return false;
        }
        query += n;
    }
    return true;
}

size_t wsap_pytest_active_case(const struct wsap_pytest *run)
{
    return run && run->io ? run->io->index : SIZE_MAX;
}

static bool start_worker(struct wsap_pytest *run, const char *python, const char *venv,
                         uint32_t line, const struct wsap_pytest *selection, size_t index)
{
    if (!python || !*python) return false;
    struct wsap_pytest_io *io = calloc(1, sizeof(*io));
    char *env[3] = {0};
    if (!io) return false;
    io->index = index;
    char number[16];
    snprintf(number, sizeof(number), "%u", line);
    const char *path = index == SIZE_MAX ? run->path : wsap_pytest_path(run, index);
    const char *target = number;
    if (selection) {
        /* Exact IDs can contain quotes. A list of failures can exceed the
         * Windows command-line limit, so send the selection on stdin. */
        io->selection = selection_json(selection, index, &io->length);
        if (!io->selection) goto fail;
        target = index == SIZE_MAX ? "-1" : "case";
    } else if (run->discovery) {
        target = "discover";
    }
    const char *args[] = {"-u", "-c", WSAP_PYTEST_RUNNER, path ? path : "", target, number};
    if (!wsap_python_environment(venv, env) ||
        !wsap_start_tool(&io->child, (struct wsap_spawn){
            .cwd = run->root, .process_group = true, .env = (const char *const *)env,
            .env_count = env[0] ? (env[1] ? 2u : 1u) : 0u, .errors = WSAP_MERGE,
        }, python, args, run->discovery && !selection ? 6 : 5)) goto fail;
    if (!io->length) wsap_pipe_close(&io->child.in);
    free(env[0]);
    free(env[1]);
    run->io = io;
    run->message[0] = '\0';
    run->canceled = false;
    return true;
fail:
    free(io->selection);
    free(io);
    free(env[0]);
    free(env[1]);
    return false;
}

static struct wsap_pytest *start(const char *root, const char *path, const char *python,
                                 const char *venv, uint32_t line, bool discovery,
                                 const struct wsap_pytest *selection)
{
    if (!root || !*root || (path && !*path) || (!path && line)) return NULL;
    struct wsap_pytest *run = calloc(1, sizeof(*run));
    if (!run) return NULL;
    run->root = strdup(root);
    run->path = path ? strdup(path) : NULL;
    run->discovery = discovery;
    if (!run->root || (path && !run->path) ||
        !start_worker(run, python, venv, line, selection, SIZE_MAX)) {
        wsap_pytest_free(run);
        return NULL;
    }
    return run;
}

struct wsap_pytest *wsap_pytest_start(const char *root, const char *path, const char *python,
                                      const char *venv, uint32_t line,
                                      const struct wsap_pytest *previous)
{
    if (!previous) return path ? start(root, path, python, venv, line, false, NULL) : NULL;
    if (!previous->failed || previous->io || !previous->root || !root || strcmp(previous->root, root) ||
        ((path == NULL) != (previous->path == NULL)) || (path && strcmp(previous->path, path))) return NULL;
    for (size_t i = 0; i < previous->count; ++i) {
        if (previous->items[i].collection) {
            /* A collection error has no runnable ID. Never turn a refresh of
             * project discovery into an execution of the entire suite. */
            return start(root, path, python, venv, 0, !path, NULL);
        }
    }
    return start(root, path, python, venv, 0, false, previous);
}

struct wsap_pytest *wsap_pytest_discover(const char *root, const char *path, const char *python,
                                         const char *venv, uint32_t line)
{
    return start(root, path, python, venv, line, true, NULL);
}

bool wsap_pytest_run_case(struct wsap_pytest *run, size_t index, const char *python, const char *venv)
{
    return wsap_pytest_path(run, index) && !run->io && !run->items[index].collection &&
           start_worker(run, python, venv, 0, run, index);
}

bool wsap_pytest_debug_config(const struct wsap_pytest *run, size_t index, const char *python,
                              struct wsap_dap_config *config)
{
    const char *path = wsap_pytest_path(run, index);
    if (!path || run->io || run->items[index].collection || !python || !*python || !config)
        return false;
    /* Use the same exact-ID filter as Run. A pytest CLI target without
     * brackets can start every parameter if a test changed after discovery. */
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) return false;
    yyjson_mut_val *options = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, options);
    char *selection = selection_json(run, index, NULL);
    char *args[] = {(char *)path, "debug", selection};
    bool ok = selection && options && yyjson_mut_obj_add_str(doc, options, "code", WSAP_PYTEST_RUNNER) &&
              wsap_dap_config_copy(config, &(wsap_dap_config){
                  .label = run->items[index].id, .adapter = "Debugpy", .cwd = run->root, .program = (char *)path,
                  .args = args, .arg_count = sizeof(args) / sizeof(*args),
              });
    free(selection);
    if (ok) {
        config->options = yyjson_mut_write(doc, 0, NULL);
        ok = config->options && wsap_debug_resolve(config, python);
        if (!ok) wsap_dap_config_clear(config);
    }
    yyjson_mut_doc_free(doc);
    return ok;
}

int wsap_pytest_fd(const struct wsap_pytest *run)
{
    return run && run->io ? wsap_pipe_fd(run->io->child.out) : -1;
}

bool wsap_pytest_needs_poll(const struct wsap_pytest *run)
{
    return run && run->io && (run->io->child.in != WSAP_NO_PIPE || wsap_pytest_fd(run) < 0);
}

static bool finish(struct wsap_pytest *run, const char *message)
{
    struct wsap_pytest_io *io = run->io;
    wsap_process_stop(&io->child, 0);
    free(io->selection);
    free(io->output.data);
    free(io);
    run->io = NULL;
    if (message) snprintf(run->message, sizeof(run->message), "%s", message);
    return true;
}

static void free_case(struct wsap_test_result *row)
{
    free(row->id);
    free(row->message);
    free(row->params);
    free(row->path);
}

static size_t *outcome_counter(struct wsap_pytest *run, enum wsap_test_status status)
{
    switch (status) {
    case WSAP_TEST_PASSED: return &run->passed;
    case WSAP_TEST_FAILED: return &run->failed;
    case WSAP_TEST_SKIPPED: return &run->skipped;
    default: return NULL;
    }
}

static bool record_case(struct wsap_pytest *run, yyjson_val *value, bool collection)
{
    const char *id = wsap_config_string(yyjson_obj_get(value, "id"));
    const char *status = wsap_config_string(yyjson_obj_get(value, "status"));
    const char *message = wsap_config_string(yyjson_obj_get(value, "message"));
    const char *params = wsap_config_string(yyjson_obj_get(value, "params"));
    const char *path = wsap_config_string(yyjson_obj_get(value, "path"));
    uint64_t line = yyjson_get_uint(yyjson_obj_get(value, "line"));
    if (!id || !*id || !status || !message || !line || line > UINT32_MAX) return false;
    size_t index = run->io->index;
    bool single = index != SIZE_MAX;
    enum wsap_test_status state;
    if (!strcmp(status, "passed")) state = WSAP_TEST_PASSED;
    else if (!strcmp(status, "failed")) state = WSAP_TEST_FAILED;
    else if (!strcmp(status, "skipped")) state = WSAP_TEST_SKIPPED;
    else if (!strcmp(status, "discovered") && run->discovery && !single) state = WSAP_TEST_DISCOVERED;
    else return false;
    if (single) {
        if (collection) {
            snprintf(run->message, sizeof(run->message), "Collection failed. %.480s", message);
            return true;
        }
        if (run->io->reported || strcmp(id, run->items[index].id)) return false;
        path = run->items[index].path;
    } else if (run->count == MAX_CASES || (!run->path && !wsap_path_absolute(path))) {
        return false;
    }
    if (!single && run->count == run->capacity) {
        size_t cap = run->capacity ? run->capacity * 2 : 16;
        struct wsap_test_result *rows = realloc(run->items, cap * sizeof(*rows));
        if (!rows) return false;
        run->items = rows;
        run->capacity = cap;
    }
    struct wsap_test_result row = {
        .id = strdup(id), .message = *message ? strdup(message) : NULL,
        .params = params ? strdup(params) : NULL, .path = run->path ? NULL : strdup(path),
        .line = (uint32_t)line, .status = state, .collection = collection,
        .ms = yyjson_get_num(yyjson_obj_get(value, "ms")),
    };
    if (!row.id || (*message && !row.message) || (params && !row.params) || (!run->path && !row.path)) {
        free_case(&row);
        return false;
    }
    if (single) {
        size_t *old = outcome_counter(run, run->items[index].status);
        if (old) --*old;
        free_case(&run->items[index]);
        run->io->reported = true;
    } else {
        index = run->count++;
    }
    run->items[index] = row;
    size_t *counter = outcome_counter(run, state);
    if (counter) ++*counter;
    return true;
}

static bool report_event(struct wsap_pytest *run, const char *line, size_t length)
{
    if (run->io->finished) return false;
    yyjson_doc *doc = yyjson_read(line, length, 0);
    if (!doc) return false;
    yyjson_val *value = yyjson_doc_get_root(doc);
    const char *kind = wsap_config_string(yyjson_obj_get(value, "event"));
    bool ok = false;
    if (kind && !strcmp(kind, "collected")) {
        yyjson_val *count = yyjson_obj_get(value, "count");
        if (yyjson_is_uint(count) && yyjson_get_uint(count) <= MAX_CASES) {
            if (run->io->index == SIZE_MAX) run->total = (size_t)yyjson_get_uint(count);
            ok = run->io->index == SIZE_MAX || yyjson_get_uint(count) <= 1;
        }
    } else if (kind && (!strcmp(kind, "finished") || !strcmp(kind, "error"))) {
        const char *message = wsap_config_string(yyjson_obj_get(value, "message"));
        if (message && *message) snprintf(run->message, sizeof(run->message), "%s", message);
        run->io->finished = true;
        ok = true;
    } else if (kind && (!strcmp(kind, "test") || !strcmp(kind, "collection"))) {
        ok = record_case(run, value, kind[0] == 'c');
    }
    yyjson_doc_free(doc);
    return ok;
}

bool wsap_pytest_poll(struct wsap_pytest *run)
{
    if (!run || !run->io) return false;
    struct wsap_pytest_io *io = run->io;
    if (io->child.in != WSAP_NO_PIPE) {
        ssize_t sent = wsap_pipe_write(io->child.in, io->selection + io->sent, io->length - io->sent);
        if (sent > 0) io->sent += (size_t)sent;
        else if (sent < 0 && errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK)
            return finish(run, "Could not send test selection to pytest");
        if (io->sent == io->length) wsap_pipe_close(&io->child.in);
    }
    bool changed = false;
    struct wsap_capture *buf = &io->output;
    if (io->child.out != WSAP_NO_PIPE) {
        size_t old = buf->size;
        if (!wsap_collect_pipe(&io->child.out, buf, MAX_EVENT + 65536u))
            return finish(run, "Could not read pytest results");
        io->total += buf->size - old;
        if (io->total > MAX_OUTPUT) return finish(run, "Test output exceeded 32 MiB");
        size_t used = 0;
        while (used < buf->size) {
            char *line = buf->data + used;
            char *end = memchr(line, '\n', buf->size - used);
            if (!end) break;
            size_t n = (size_t)(end - line);
            if (n > MAX_EVENT || !report_event(run, line, n))
                return finish(run, "Invalid or oversized pytest result");
            used += n + 1;
            changed = true;
        }
        if (used) {
            buf->size -= used;
            if (buf->size) memmove(buf->data, buf->data + used, buf->size);
        }
        if (buf->size > MAX_EVENT) return finish(run, "Test result exceeded 256 KiB");
    }
    if (io->child.out != WSAP_NO_PIPE || !wsap_process_wait(&io->child, 0)) return changed;
    if (io->index != SIZE_MAX && !io->reported && !run->message[0])
        return finish(run, "pytest stopped before reporting the selected case");
    if (!io->finished || buf->size || io->child.signal_number ||
        (io->child.code != 0 && !run->failed && !run->message[0]))
        return finish(run, "pytest stopped before reporting all results");
    return finish(run, NULL);
}

void wsap_pytest_cancel(struct wsap_pytest *run)
{
    if (run && run->io) {
        run->canceled = true;
        finish(run, "Test run canceled");
    }
}

void wsap_pytest_free(struct wsap_pytest *run)
{
    if (!run) return;
    wsap_pytest_cancel(run);
    for (size_t i = 0; i < run->count; ++i) free_case(&run->items[i]);
    free(run->items);
    free(run->path);
    free(run->root);
    free(run);
}
