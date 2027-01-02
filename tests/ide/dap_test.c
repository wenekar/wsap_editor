#define _XOPEN_SOURCE 700
#ifdef NDEBUG
#undef NDEBUG
#endif

#include "editor/multicursor.h"
#include "ide/debug/dap.h"
#include "ide/python/pytest.h"
#include "../test_support.h"
#include "../test_frame.h"

#include <assert.h>
#include <time.h>
#include <yyjson.h>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#include <winsock2.h>
typedef int socklen_t;
#else
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

/* Streams of the connection that the fake adapter serves. */
static FILE *from, *to;

static int request(const char *cmd, const char *expected)
{
    char *body = NULL;
    size_t size;
    assert(read_frame(from, &body, &size));
    yyjson_doc *doc = yyjson_read(body, size, 0);
    yyjson_val *root = yyjson_doc_get_root(doc);
    assert(yyjson_equals_str(yyjson_obj_get(root, "command"), cmd));
    assert(!expected || strstr(body, expected));
    int seq = (int)yyjson_get_int(yyjson_obj_get(root, "seq"));
    assert(seq > 0);
    yyjson_doc_free(doc);
    free(body);
    return seq;
}

static void reply(int seq, const char *cmd, const char *body)
{
    char buf[1024];
    int n = snprintf(buf, sizeof(buf),
        "{\"type\":\"response\",\"command\":\"%s\",\"request_seq\":%d,"
        "\"success\":%s,\"body\":%s,\"message\":\"launch error\"}",
        cmd, seq, body ? "true" : "false", body ? body : "{}");
    assert(n > 0 && (size_t)n < sizeof(buf));
    write_frame(to, buf);
}

static void event(const char *name, const char *body)
{
    char buf[256];
    int n = snprintf(buf, sizeof(buf), "{\"type\":\"event\",\"event\":\"%s\",\"body\":%s}", name, body);
    assert(n > 0 && (size_t)n < sizeof(buf));
    write_frame(to, buf);
}

/* Connection of the client to one debugged process. */
struct link {
    FILE *from, *to;
};

#ifdef _WIN32
/* Accepted sockets inherit the synchronous mode that C streams need. */
static intptr_t new_listener(void)
{
    WSADATA data;
    assert(!WSAStartup(MAKEWORD(2, 2), &data));
    return (intptr_t)WSASocketW(AF_INET, SOCK_STREAM, 0, NULL, 0, 0);
}

static int accept_fd(intptr_t listener)
{
    return _open_osfhandle((intptr_t)accept((SOCKET)listener, NULL, NULL), _O_BINARY);
}
#else
static intptr_t new_listener(void) { return socket(AF_INET, SOCK_STREAM, 0); }
static int accept_fd(intptr_t listener) { return accept((int)listener, NULL, NULL); }
#endif

static void use(struct link l)
{
    from = l.from;
    to = l.to;
}

/* Answers the setup requests up to the configuration, like debugpy does. */
static void serve_setup(const char *start, const char *expected)
{
    int init = request("initialize", "\"supportsStartDebuggingRequest\":true");
    reply(init, "initialize", "{\"supportsConfigurationDoneRequest\":true}");
    int launch = request(start, expected);
    event("initialized", "{}");
    reply(request("setBreakpoints", "\"line\":3"), "setBreakpoints", "{\"breakpoints\":[]}");
    reply(request("configurationDone", NULL), "configurationDone", "{}");
    reply(launch, start, "{}");
}

/* Asks the client on link main to attach to a process, and returns the new link. */
static struct link announce(struct link main, intptr_t listener, int pid)
{
    struct sockaddr_in address;
    socklen_t size = sizeof(address);
    assert(!getsockname(listener, (struct sockaddr *)&address, &size));
    char buf[512];
    snprintf(buf, sizeof(buf), "{\"seq\":%d,\"type\":\"request\",\"command\":\"startDebugging\","
             "\"arguments\":{\"request\":\"attach\",\"configuration\":{\"subProcessId\":%d,"
             "\"connect\":{\"host\":\"127.0.0.1\",\"port\":%d}}}}", pid, pid, ntohs(address.sin_port));
    write_frame(main.to, buf);
    int fd = accept_fd(listener);
    assert(fd >= 0);
    struct link child = {fdopen(fd, "rb"), fdopen(dup(fd), "wb")};
    assert(child.from && child.to);
    char *body, expected[64];
    assert(read_frame(main.from, &body, NULL));
    snprintf(expected, sizeof(expected), "\"request_seq\":%d,", pid);
    assert(strstr(body, "\"type\":\"response\"") && strstr(body, expected) && strstr(body, "\"success\":true"));
    free(body);
    use(child);
    snprintf(expected, sizeof(expected), "\"subProcessId\":%d", pid);
    serve_setup("attach", expected);
    return child;
}

static void stop_at(int thread, const char *reason)
{
    char body[96], stack[96], expected[64];
    snprintf(body, sizeof(body), "{\"reason\":\"%s\",\"threadId\":%d}", reason, thread);
    event("stopped", body);
    snprintf(expected, sizeof(expected), "\"threadId\":%d", thread);
    snprintf(stack, sizeof(stack), "{\"stackFrames\":[{\"id\":%d,\"name\":\"%s\"}]}", thread * 10, reason);
    reply(request("threads", NULL), "threads", "{\"threads\":[]}");
    reply(request("stackTrace", expected), "stackTrace", stack);
    reply(request("scopes", NULL), "scopes", "{\"scopes\":[]}");
}

static void refuse(struct link main, const char *text)
{
    char *body;
    write_frame(main.to, text);
    assert(read_frame(main.from, &body, NULL));
    assert(strstr(body, "\"success\":false"));
    free(body);
}

/* A server with a reloader: the main process starts a second one and replaces it. */
static int reloader(void)
{
    intptr_t listener = new_listener();
    struct sockaddr_in address = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    assert(listener >= 0 && !bind(listener, (struct sockaddr *)&address, sizeof(address)) && !listen(listener, 4));
    struct link main = {stdin, stdout};
    use(main);
    serve_setup("launch", "\"env\":{\"MODE\":\"dev\",\"PORT\":\"8000\",\"UNSET\":null}");
    refuse(main, "{\"seq\":1,\"type\":\"request\",\"command\":\"runInTerminal\",\"arguments\":{}}");
    refuse(main, "{\"seq\":2,\"type\":\"request\",\"command\":\"startDebugging\",\"arguments\":{"
                 "\"request\":\"attach\",\"configuration\":{\"connect\":{\"host\":\"192.0.2.1\",\"port\":80}}}}");
    refuse(main, "{\"seq\":3,\"type\":\"request\",\"command\":\"startDebugging\",\"arguments\":{"
                 "\"request\":\"attach\",\"configuration\":{\"connect\":{\"host\":\"127.0.0.1\",\"port\":4294967376}}}}");

    struct link first = announce(main, listener, 11);
    stop_at(5, "first");
    /* The main process stops too, and waits while the first one is shown. */
    use(main);
    event("stopped", "{\"reason\":\"main\",\"threadId\":6}");
    use(first);
    int step = request("next", "\"threadId\":5");
    event("continued", "{\"threadId\":5}");
    reply(step, "next", "{}");
    stop_at(5, "stepped");
    reply(request("continue", "\"threadId\":5"), "continue", "{}");
    use(main);
    reply(request("threads", NULL), "threads", "{\"threads\":[]}");
    reply(request("stackTrace", "\"threadId\":6"), "stackTrace", "{\"stackFrames\":[{\"id\":60,\"name\":\"main\"}]}");
    reply(request("scopes", NULL), "scopes", "{\"scopes\":[]}");
    reply(request("continue", "\"threadId\":6"), "continue", "{}");

    /* The file changes: the first process ends with a trailing message, and another one starts. */
    use(first);
    event("exited", "{\"exitCode\":3}");
    event("output", "{\"output\":\"reloading\"}");
    event("terminated", "{}");
    char byte;
    assert(!fread(&byte, 1, 1, first.from) && feof(first.from));
    fclose(first.from);
    fclose(first.to);
    struct link second = announce(main, listener, 12);
    stop_at(5, "second");
    use(main);
    request("setBreakpoints", NULL);
    use(second);
    request("setBreakpoints", NULL);
    use(main);
    event("exited", "{\"exitCode\":0}");
    event("terminated", "{}");
    assert(!fread(&byte, 1, 1, second.from) && feof(second.from));
    /* debugpy continues until the client asks for the end and closes the input. */
    reply(request("disconnect", "\"terminateDebuggee\":false"), "disconnect", "{}");
    assert(!fread(&byte, 1, 1, main.from) && feof(main.from));
    return 0;
}

/* Returns a listening socket and its port. */
static intptr_t listen_locally(int *port)
{
    intptr_t listener = new_listener();
    struct sockaddr_in address = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    assert(listener >= 0 && !bind(listener, (struct sockaddr *)&address, sizeof(address)) && !listen(listener, 4));
    socklen_t size = sizeof(address);
    assert(!getsockname(listener, (struct sockaddr *)&address, &size));
    *port = ntohs(address.sin_port);
    return listener;
}

static struct link accept_link(intptr_t listener)
{
    int fd = accept_fd(listener);
    assert(fd >= 0);
    struct link link = {fdopen(fd, "rb"), fdopen(dup(fd), "wb")};
    assert(link.from && link.to);
    return link;
}

/* Reports a port on the standard output and serves DAP there, like Delve does. */
static int listening_adapter(const char *start, const char *expected)
{
    int port;
    intptr_t listener = listen_locally(&port);
    /* The message arrives in two parts. */
    printf("starting\nserver listening at: 127.0");
    fflush(stdout);
    nanosleep(&(struct timespec){0, 20000000L}, NULL);
    printf(".0.1:%d\n", port);
    fflush(stdout);
    use(accept_link(listener));
    serve_setup(start, expected);
    printf("program output\n");
    fflush(stdout);
    stop_at(5, "listening");
    reply(request("continue", "\"threadId\":5"), "continue", "{}");
    event("exited", "{\"exitCode\":0}");
    event("terminated", "{}");
    /* The process ends only after the client asks for it. */
    reply(request("disconnect", "\"terminateDebuggee\":false"), "disconnect", "{}");
    return 0;
}

/* Asks the client to debug a process over another connection to the same port, like js-debug does. */
static struct link add_target(struct link parent, intptr_t listener, const char *id)
{
    char text[256], *body;
    snprintf(text, sizeof(text), "{\"seq\":90,\"type\":\"request\",\"command\":\"startDebugging\",\"arguments\":"
             "{\"request\":\"launch\",\"configuration\":{\"type\":\"pwa-node\",\"__pendingTargetId\":\"%s\"}}}", id);
    write_frame(parent.to, text);
    struct link child = accept_link(listener);
    assert(read_frame(parent.from, &body, NULL));
    assert(strstr(body, "\"request_seq\":90,") && strstr(body, "\"success\":true"));
    free(body);
    use(child);
    snprintf(text, sizeof(text), "\"__pendingTargetId\":\"%s\"", id);
    serve_setup("launch", text);
    return child;
}

static void output(struct link link, const char *category, const char *text)
{
    char body[512];
    use(link);
    snprintf(body, sizeof(body), "{\"category\":\"%s\",\"output\":\"%s\"}", category, text);
    event("output", body);
}

/* A server that keeps running after its sessions, like the one of js-debug. The client stops the
 * program if stops is true. Otherwise, the program ends on its own. */
static int js_adapter(const char *expected, bool stops)
{
    int port;
    intptr_t listener = listen_locally(&port);
    printf("Debug server listening at 127.0.0.1:%d\n", port);
    fflush(stdout);
    struct link main = accept_link(listener);
    use(main);
    serve_setup("launch", expected);
    struct link parent = add_target(main, listener, "a"), child = add_target(parent, listener, "b");
    output(main, "stderr", "Debugger attached.\\n\\u001b[1mbo\\u001b[22mld\\nfirst ");
    output(main, "stderr", "line\\r\\n\\nWaiting for the debugger to disconnect...\\nlast");
    output(main, "stdout", "10%\\r100%\\n");
    output(main, "stdout", "\\u001b[12\\nafter_csi\\n\\u001b]0;title\\nafter_osc\\n");
    output(main, "stdout", "Process exited with code 9999999999999999999999999\\n");
    use(child);
    stop_at(0, "script");
    if (!stops) {
        reply(request("continue", "\"threadId\":0"), "continue", "{}");
        /* Each session waits for its own request before the server can finish. */
        event("terminated", "{}");
        reply(request("disconnect", "\"terminateDebuggee\":false"), "disconnect", "{}");
        use(parent);
        event("terminated", "{}");
        reply(request("disconnect", "\"terminateDebuggee\":false"), "disconnect", "{}");
        use(main);
        event("terminated", "{}");
        reply(request("disconnect", "\"terminateDebuggee\":false"), "disconnect", "{}");
    } else {
        use(main);
        int stop = request("disconnect", "\"terminateDebuggee\":true");
        use(child);
        event("terminated", "{}");
        reply(request("disconnect", "\"terminateDebuggee\":false"), "disconnect", "{}");
        use(parent);
        event("terminated", "{}");
        reply(request("disconnect", "\"terminateDebuggee\":false"), "disconnect", "{}");
        use(main);
        reply(stop, "disconnect", "{}");
        /* The program ends only with the last request. */
        test_write_string("stopped.txt", "yes");
    }
    fclose(main.from);
    fclose(main.to);
    nanosleep(&(struct timespec){30, 0}, NULL);
    return 1;
}

/* Copies the request that ends the session to path. */
static int ending_adapter(const char *start, const char *path)
{
    use((struct link){stdin, stdout});
    serve_setup(start, NULL);
    stop_at(5, "ending");
    char *body;
    assert(read_frame(from, &body, NULL));
    test_write_string(path, body);
    free(body);
    return 0;
}

/* Send an invalid header, a burst, a split separator, and a split body. */
static int framing_adapter(void)
{
    use((struct link){stdin, stdout});
    serve_setup("launch", NULL);
    char burst[8192];
    int used = snprintf(burst, sizeof(burst), "Content-Length: 5abc\r\n\r\n");
    assert(used > 0);
    for (int i = 0; i < 32; i++) {
        char body[128], frame[256];
        int blen = snprintf(body, sizeof(body),
            "{\"type\":\"event\",\"event\":\"output\",\"body\":{\"category\":\"console\",\"output\":\"burst %d\\n\"}}", i);
        assert(blen > 0 && (size_t)blen < sizeof(body));
        int flen = snprintf(frame, sizeof(frame), "Content-Length: %d\r\n\r\n%s", blen, body);
        assert(flen > 0 && (size_t)flen < sizeof(frame));
        assert((size_t)used + (size_t)flen < sizeof(burst));
        memcpy(burst + used, frame, (size_t)flen);
        used += flen;
    }
    assert(fwrite(burst, 1u, (size_t)used, stdout) == (size_t)used);
    fflush(stdout);

    const char *split = "{\"type\":\"event\",\"event\":\"output\",\"body\":{\"category\":\"console\",\"output\":\"split\\n\"}}";
    char header[128];
    int hlen = snprintf(header, sizeof(header), "Content-Length: %zu\r\n\r\n", strlen(split));
    assert(hlen > 0 && (size_t)hlen < sizeof(header));
    /* The next chunk completes the separator with the last three bytes intact. */
    assert(fwrite(header, 1u, (size_t)hlen - 1u, stdout) == (size_t)hlen - 1u);
    fflush(stdout);
    nanosleep(&(struct timespec){0, 50000000L}, NULL);
    assert(fwrite(header + hlen - 1, 1u, 1u, stdout) == 1u);
    assert(fwrite(split, 1u, strlen(split), stdout) == strlen(split));
    fflush(stdout);

    const char *partial = "{\"type\":\"event\",\"event\":\"output\",\"body\":{\"category\":\"console\",\"output\":\"partial body\\n\"}}";
    int plen = snprintf(header, sizeof(header), "Content-Length: %zu\r\n\r\n", strlen(partial));
    assert(plen > 0 && (size_t)plen < sizeof(header));
    assert(fwrite(header, 1u, (size_t)plen, stdout) == (size_t)plen);
    assert(fwrite(partial, 1u, 10u, stdout) == 10u);
    fflush(stdout);
    nanosleep(&(struct timespec){0, 50000000L}, NULL);
    assert(fwrite(partial + 10, 1u, strlen(partial) - 10u, stdout) == strlen(partial) - 10u);
    fflush(stdout);

    char *body;
    assert(read_frame(from, &body, NULL));
    assert(strstr(body, "\"command\":\"disconnect\""));
    free(body);
    return 0;
}

static int adapter(bool fail)
{
    from = stdin;
    to = stdout;
    int init = request("initialize", "\"linesStartAt1\":true");
    write_frame(stdout, "{\"type\":\"event\",\"event\":\"initialized\"}");
    reply(init, "initialize", "{\"supportsConfigurationDoneRequest\":true}");
    int launch = request("launch", "sample file.py");
    if (fail) {
        reply(launch, "launch", NULL);
        return 0;
    }
    int bp = request("setBreakpoints", "\"breakpoints\":[{\"line\":3,\"logMessage\":\"i={i}\"},"
                     "{\"line\":4,\"condition\":\"i == 2\"}]");
    /* Exercise missing breakpoints field and rejected Content-Length header. */
    fputs("Content-Length: 5abc\r\n\r\n", stdout);
    fflush(stdout);
    reply(bp, "setBreakpoints", "{}");
    reply(request("configurationDone", NULL), "configurationDone", "{}");
    reply(launch, "launch", "{}");
    write_frame(stdout, "{\"type\":\"event\",\"event\":\"stopped\",\"body\":{\"reason\":\"step\"}}");
    reply(request("threads", NULL), "threads", "{\"threads\":[{\"id\":7,\"name\":\"main\"}]}");
    reply(request("stackTrace", "\"threadId\":7"), "stackTrace",
          "{\"stackFrames\":[{\"id\":0,\"name\":\"top\",\"line\":4294967299},"
          "{\"id\":1,\"name\":\"caller\"}]}");
    int first = request("scopes", "\"frameId\":0");
    int second = request("scopes", "\"frameId\":1");
    reply(second, "scopes", "{\"scopes\":[{\"name\":\"Globals\",\"variablesReference\":3},"
          "{\"name\":\"Locals\",\"variablesReference\":8}]}");
    reply(first, "scopes", "{\"scopes\":[{\"name\":\"Locals\",\"variablesReference\":6}]}");
    reply(request("variables", "\"variablesReference\":8"), "variables",
          "{\"variables\":[{\"name\":\"answer\",\"value\":\"42\"}]}");
    int set_var = request("setVariable", "\"name\":\"answer\"");
    reply(set_var, "setVariable", "{}");
    reply(request("variables", "\"variablesReference\":8"), "variables",
          "{\"variables\":[{\"name\":\"answer\",\"value\":\"43\"}]}");
    int watch_req = request("evaluate", "\"expression\":\"answer\"");
    reply(watch_req, "evaluate", "{\"result\":\"43\"}");
    int eval_req = request("evaluate", "\"expression\":\"1+1\"");
    reply(eval_req, "evaluate", "{\"result\":\"2\"}");
    int late = request("variables", "\"variablesReference\":11");
    reply(request("stepIn", "\"threadId\":7"), "stepIn", "{}");
    event("continued", "{\"threadId\":7}");
    reply(late, "variables", "{\"variables\":[{\"name\":\"late\",\"value\":\"13\"}]}");
    write_frame(stdout, "{\"type\":\"event\",\"event\":\"output\",\"body\":{\"output\":\"ready\"}}");
    request("disconnect", NULL);
    return 0;
}

struct session {
    wsap_dap_client *dap;
    const char *path;
    int configured, frames;
};

static void configure(void *data)
{
    struct session *s = data;
    struct wsap_breakpoints points = {0};
    assert(wsap_breakpoints_toggle(&points, 1));
    assert(wsap_breakpoints_set_enabled(&points, 1, false));
    assert(wsap_breakpoints_toggle(&points, 2));
    assert(wsap_breakpoints_set_log(&points, 2, "i={i}"));
    assert(wsap_breakpoints_toggle(&points, 3));
    assert(wsap_breakpoints_set_condition(&points, 3, "i == 2"));
    char huge[300];
    memset(huge, 'x', sizeof(huge) - 1);
    huge[sizeof(huge) - 1] = '\0';
    assert(!wsap_breakpoints_set_condition(&points, 3, huge));
    assert(wsap_dap_set_breakpoints(s->dap, s->path, &points));
    wsap_breakpoints_free(&points);
    s->configured++;
}

static void frame(const wsap_dap_frame *f, void *data)
{
    struct session *s = data;
    assert(f->id == wsap_dap_frame_id(s->dap));
    s->frames++;
}

static bool console_has(const wsap_dap_client *c, const char *text)
{
    for (size_t i = 0; i < wsap_dap_console_count(c); i++)
        if (strstr(wsap_dap_console_get(c, i), text)) return true;
    return false;
}

static bool variable(const wsap_dap_client *c, const char *key, const char *value)
{
    size_t n;
    const wsap_dap_variable *vars = wsap_dap_variables(c, &n);
    for (size_t i = 0; i < n; i++)
        if (!strcmp(vars[i].name, key) && !strcmp(vars[i].value, value)) return true;
    return false;
}

static void progress(wsap_dap_client *c, int attempt, int line)
{
    if (attempt > 8000 || wsap_dap_poll(c) < 0) {
        fprintf(stderr, "DAP wait at line %d, state %d\n", line, (int)wsap_dap_get_state(c));
        for (size_t i = 0; i < wsap_dap_console_count(c); i++)
            fprintf(stderr, "%s\n", wsap_dap_console_get(c, i));
        wsap_dap_destroy(c);
        abort();
    }
    nanosleep(&(struct timespec){0, 1000000L}, NULL);
}

#define WAIT(condition) do { \
    for (int i = 0; !(condition); ++i) progress(c, i, __LINE__); \
} while (0)

static void real_session(const char *python, const char *root, struct session *s)
{
    wsap_dap_client *c = s->dap;
    test_write_string(s->path,
        "total = 0\n"
        "for i in range(4):\n"
        "    value = i + 1\n"
        "    total += value\n"
        "print('sum', total)\n");
    assert(wsap_dap_add_watch(c, "total + i"));
    assert(wsap_dap_start_python(c, python, s->path, root));
    assert(!strcmp(wsap_dap_direct_launch(c)->adapter, python));
    for (int run = 0; run < 2; ++run) {
        if (run) assert(wsap_dap_rerun(c));
        WAIT(variable(c, "total", "3") && wsap_dap_watch_result(c, 0));
        assert(!strcmp(wsap_dap_watch_result(c, 0), "5"));
        assert(wsap_dap_get_state(c) == WSAP_DAP_STOPPED);
        assert(!strcmp(wsap_dap_stop_reason(c), "breakpoint"));
        size_t count;
        const wsap_dap_frame *frames = wsap_dap_frames(c, &count);
        assert(count && frames[0].line == 4 && strstr(frames[0].source_path, "sample file.py"));
        assert(console_has(c, "i=0") && console_has(c, "i=2"));
        if (!run) {
            assert(wsap_dap_evaluate(c, "value * 19", wsap_dap_frame_id(c)));
            WAIT(console_has(c, "57"));
            assert(wsap_dap_step_over(c));
            WAIT(variable(c, "total", "6"));
        }
        assert(wsap_dap_continue(c));
        WAIT(wsap_dap_get_state(c) == WSAP_DAP_EXITED);
        assert(!wsap_dap_exit_code(c) && console_has(c, "sum"));
        assert(wsap_dap_frame_id(c) == -1 && !wsap_dap_watch_result(c, 0));
    }
    assert(wsap_dap_remove_watch(c, 0));
    fprintf(stderr, "debugpy verified\n");
}

static void debug_case(const char *python, const char *root, struct session *s)
{
    wsap_dap_client *c = s->dap;
    test_write_string(s->path,
        "import pytest\n"
        "@pytest.mark.parametrize('i', [1, 2], ids=['first', \"two :: 'words' [2]\"])\n"
        "def test_n(i):\n"
        "    print('selected', i)\n"
        "    assert i == 2\n"
        "def test_other(): raise AssertionError('wrong selection')\n");
    struct wsap_pytest *run = wsap_pytest_discover(root, s->path, python, NULL, 4);
    wsap_dap_config config;
    assert(run && run->io && !wsap_pytest_debug_config(run, 1, python, &config));
    for (int i = 0; run->io; ++i) {
        assert(i < 8000);
        wsap_pytest_poll(run);
        nanosleep(&(struct timespec){0, 1000000L}, NULL);
    }
    assert(run->count == 2 && !wsap_pytest_debug_config(run, 2, python, &config));
    assert(wsap_pytest_debug_config(run, 1, python, &config));
    assert(config.kind == WSAP_DAP_DEBUGPY && !strcmp(config.adapter, python));
    assert(!strcmp(config.label, run->items[1].id) && !strcmp(config.cwd, root));
    wsap_pytest_free(run);
    assert(wsap_dap_launch(c, &config));
    wsap_dap_config_clear(&config);
    WAIT(variable(c, "i", "2"));
    assert(wsap_dap_get_state(c) == WSAP_DAP_STOPPED);
    size_t count;
    const wsap_dap_frame *frames = wsap_dap_frames(c, &count);
    assert(count && frames[0].line == 4 && !strcmp(frames[0].name, "test_n"));
    assert(wsap_dap_continue(c));
    WAIT(wsap_dap_get_state(c) == WSAP_DAP_EXITED);
    assert(!wsap_dap_exit_code(c) && console_has(c, "1 passed"));

    test_write_string(s->path,
        "import pytest\n"
        "@pytest.mark.parametrize('i', [77], ids=[\"two :: 'words' [2]\"])\n"
        "def test_n(i): raise RuntimeError('must not run')\n");
    assert(wsap_dap_rerun(c));
    WAIT(wsap_dap_get_state(c) == WSAP_DAP_EXITED);
    assert(wsap_dap_exit_code(c) == 5 && console_has(c, "Discover tests again"));

    test_write_string(s->path, "def test_n(): raise RuntimeError('must not run')\n");
    assert(wsap_dap_rerun(c));
    WAIT(wsap_dap_get_state(c) == WSAP_DAP_EXITED);
    assert(wsap_dap_exit_code(c) == 5 && console_has(c, "Discover tests again"));
}

/* Waits until the adapter process has ended. */
static void wait_for_end(wsap_dap_client *c)
{
    for (int i = 0; wsap_dap_poll_fd(c) >= 0; i++) {
        assert(i < 8000);
        (void)wsap_dap_poll(c);
        nanosleep(&(struct timespec){0, 1000000L}, NULL);
    }
}

static bool shows(const wsap_dap_client *c, const char *reason)
{
    size_t n;
    const wsap_dap_frame *frames = wsap_dap_frames(c, &n);
    return wsap_dap_get_state(c) == WSAP_DAP_STOPPED && !strcmp(wsap_dap_stop_reason(c), reason) && n &&
           !strcmp(frames[0].name, reason);
}

static void child_sessions(const char *self, const char *root, struct session *s)
{
    char dir[PATH_MAX], path[PATH_MAX], json[2 * PATH_MAX];
    test_path_join(dir, sizeof(dir), root, ".wsap");
    test_mkdir_p(dir);
    test_path_join(path, sizeof(path), dir, "debug.json");
    snprintf(json, sizeof(json), "[{\"label\":\"server\",\"adapter\":\"%s\",\"adapterArgs\":[\"--reloader\"],"
             "\"program\":\"manage.py\",\"env\":{\"MODE\":\"dev\",\"PORT\":8000,\"UNSET\":null,\"BAD\":[1]}}]", self);
    test_write_string(path, json);
    wsap_dap_config *configs;
    size_t count;
    char error[128];
    assert(wsap_dap_load_configs(root, NULL, &configs, &count, error, sizeof(error)));
    assert(count == 1 && configs[0].env_count == 3);
    wsap_dap_client *c = s->dap;
    assert(wsap_dap_add_config(c, &configs[0]));
    wsap_dap_configs_free(configs, count);

    s->configured = 0;
    int fds[WSAP_DAP_CHILD_FD_MAX];
    assert(wsap_dap_start_config(c, 0) && !wsap_dap_child_fds(c, fds));
    WAIT(shows(c, "first"));
    assert(s->configured == 2 && wsap_dap_child_fds(c, fds) == 1 && fds[0] >= 0 && !wsap_dap_needs_poll(c));
    assert(console_has(c, "Could not attach to a process"));
    assert(wsap_dap_step_over(c));
    WAIT(shows(c, "stepped"));
    assert(wsap_dap_frame_id(c) == 50 && wsap_dap_continue(c));
    WAIT(shows(c, "main"));
    assert(wsap_dap_frame_id(c) == 60 && wsap_dap_continue(c));
    WAIT(shows(c, "second"));
    assert(s->configured == 3 && wsap_dap_child_fds(c, fds) == 1 && console_has(c, "reloading"));
    configure(s);
    WAIT(wsap_dap_get_state(c) == WSAP_DAP_EXITED);
    WAIT(!wsap_dap_child_fds(c, fds));
    wait_for_end(c);
    assert(!wsap_dap_exit_code(c) && wsap_dap_stop(c));
}

/* Stopping ends a program that the debugger started, but not one that it attached to. */
static void check_stop(const char *self, const char *root, struct session *s)
{
    wsap_dap_client *c = s->dap;
    char path[PATH_MAX], body[1024];
    test_path_join(path, sizeof(path), root, "ending.json");
    char *args[] = {"--ending", "launch", path};
    wsap_dap_config config = {
        .adapter = (char *)self, .adapter_args = args, .adapter_arg_count = 3, .program = "tool", .cwd = (char *)root,
    };
    for (int attach = 0; attach < 2; attach++) {
        if (attach) {
            args[1] = config.request = "attach";
            config.attach_pid = 12;
        }
        assert(wsap_dap_launch(c, &config));
        WAIT(shows(c, "ending"));
        assert(wsap_dap_stop(c));
        FILE *file = fopen(path, "rb");
        assert(file);
        body[fread(body, 1, sizeof(body) - 1, file)] = '\0';
        assert(!fclose(file) && !remove(path));
        assert(strstr(body, "\"command\":\"disconnect\""));
        assert(strstr(body, attach ? "\"terminateDebuggee\":false" : "\"terminateDebuggee\":true"));
    }
}

static void listening_session(const char *self, const char *root, struct session *s)
{
    wsap_dap_client *c = s->dap;
    char *args[] = {"--listen"}, *attach[] = {"--listen-attach"};
    wsap_dap_config config = {
        .label = "tool", .adapter = (char *)self, .adapter_args = args, .adapter_arg_count = 1, .kind = WSAP_DAP_DELVE,
        .program = "tool", .cwd = (char *)root, .options = "{\"mode\":\"test\",\"extra\":[1]}",
    };
    for (int run = 0; run < 2; run++) {
        assert(wsap_dap_launch(c, &config));
        assert(wsap_dap_direct_launch(c) && !strcmp(wsap_dap_direct_launch(c)->label, "tool"));
        WAIT(shows(c, "listening"));
        int fds[WSAP_DAP_CHILD_FD_MAX];
        assert(wsap_dap_child_fds(c, fds) == 1 && fds[0] >= 0 && fds[0] != wsap_dap_poll_fd(c));
        WAIT(console_has(c, "program output"));
        assert(wsap_dap_continue(c));
        WAIT(wsap_dap_get_state(c) == WSAP_DAP_EXITED);
        wait_for_end(c);
        assert(!wsap_dap_exit_code(c) && !wsap_dap_child_fds(c, fds));
        assert(wsap_dap_get_state(c) == WSAP_DAP_EXITED);
        config.adapter_args = attach;
        config.request = "attach";
        config.attach_pid = 12;
        config.options = NULL;
    }
    /* An adapter that ends without a port fails to start. */
    char *silent[] = {"--silent"};
    config.adapter_args = silent;
    assert(wsap_dap_launch(c, &config));
    wait_for_end(c);
    assert(wsap_dap_get_state(c) == WSAP_DAP_EXITED && wsap_dap_exit_code(c));
}

static bool console_line(const wsap_dap_client *c, const char *text)
{
    for (size_t i = 0; i < wsap_dap_console_count(c); i++)
        if (!strcmp(wsap_dap_console_get(c, i), text)) return true;
    return false;
}

static void framing_session(const char *self, const char *root, struct session *s)
{
    wsap_dap_client *c = s->dap;
    char *args[] = {"--framing"};
    wsap_dap_config config = {
        .label = "framing", .adapter = (char *)self, .adapter_args = args, .adapter_arg_count = 1,
        .program = "tool", .cwd = (char *)root,
    };
    assert(wsap_dap_launch(c, &config));
    WAIT(console_line(c, "partial body"));
    size_t n = wsap_dap_console_count(c);
    assert(n >= 34 && !strcmp(wsap_dap_console_get(c, n - 2), "split"));
    for (int i = 0; i < 32; ++i) {
        char expected[32];
        snprintf(expected, sizeof(expected), "burst %d", i);
        assert(!strcmp(wsap_dap_console_get(c, n - 34 + (size_t)i), expected));
    }
    assert(wsap_dap_stop(c));
}

static void js_session(const char *self, const char *root, struct session *s)
{
    wsap_dap_client *c = s->dap;
    /* The programs that js_adapter() expects. The client stops the last one. */
    static const struct { char *name, *program, *options; } runs[] = {
        {"npm", "npm", NULL},
        {"deno", "main.ts", "{\"type\":\"node\",\"runtimeExecutable\":\"/bin/deno\",\"runtimeArgs\":[\"test\",\"-A\"]}"},
        {"chrome", "", "{\"type\":\"chrome\",\"url\":\"http://localhost:1\"}"},
        {"stop", "main.ts", NULL},
    };
    enum { COUNT = sizeof(runs) / sizeof(*runs) };
    char *args[] = {"--js", NULL}, *script[] = {"run", "dev"}, stopped[PATH_MAX];
    test_path_join(stopped, sizeof(stopped), root, "stopped.txt");
    wsap_dap_config config = {
        .label = "js", .adapter = (char *)self, .adapter_args = args, .adapter_arg_count = 2, .kind = WSAP_DAP_JS,
        .args = script, .cwd = (char *)root,
    };
    for (int run = 0; run < COUNT; run++) {
        args[1] = runs[run].name;
        config.program = runs[run].program;
        config.options = runs[run].options;
        config.arg_count = run ? 0 : 2;
        assert(wsap_dap_launch(c, &config));
        WAIT(shows(c, "script"));
        assert(wsap_dap_stopped_thread_id(c) == 0);
        /* The output uses another connection than the stop, so it can arrive later. */
        WAIT(console_line(c, "100%"));
        assert(console_line(c, "bold") && console_line(c, "first line") && console_line(c, "last") && console_line(c, ""));
        assert(console_line(c, "after_csi") && console_line(c, "after_osc"));
        assert(!console_has(c, "Debugger attached") && !console_has(c, "Waiting for the debugger"));
        if (run == COUNT - 1) {
            struct stat st;
            assert(stat(stopped, &st));
            assert(wsap_dap_stop(c) && wsap_dap_get_state(c) == WSAP_DAP_EXITED && !stat(stopped, &st));
        } else {
            assert(wsap_dap_continue(c));
            WAIT(wsap_dap_get_state(c) == WSAP_DAP_EXITED);
            wait_for_end(c);
        }
        assert(wsap_dap_exit_code(c) == WSAP_DAP_EXIT_UNKNOWN);
    }
}

int main(int argc, char **argv)
{
#ifdef _WIN32
    if (argc > 1) {
        _setmode(_fileno(stdin), _O_BINARY);
        _setmode(_fileno(stdout), _O_BINARY);
    }
#endif
    if (argc > 1 && !strcmp(argv[1], "--reloader")) return reloader();
    if (argc > 1 && !strcmp(argv[1], "--silent")) return 0;
    if (argc > 3 && !strcmp(argv[1], "--ending")) return ending_adapter(argv[2], argv[3]);
    if (argc > 1 && !strcmp(argv[1], "--listen"))
        return listening_adapter("launch", "\"mode\":\"test\",\"extra\":[1],\"outputMode\":\"remote\",\"program\":\"tool\"");
    if (argc > 1 && !strcmp(argv[1], "--listen-attach"))
        return listening_adapter("attach", "\"processId\":12,\"mode\":\"local\"");
    if (argc > 1 && !strcmp(argv[1], "--framing")) return framing_adapter();
    if (argc > 2 && !strcmp(argv[1], "--js")) {
        static const char *const expected[][2] = {
            {"npm", "\"runtimeExecutable\":\"npm\",\"cwd\":"},
            {"deno", "\"runtimeArgs\":[\"test\",\"--inspect-wait=127.0.0.1:"},
            {"chrome", "/debug_adapters/profiles/pwa-chrome-"},
            {"stop", "\"outputCapture\":\"std\",\"program\":\"main.ts\""},
        };
        size_t i = 0;
        while (strcmp(expected[i][0], argv[2])) i++;
        return js_adapter(expected[i][1], !strcmp(argv[2], "stop"));
    }
    if (argc > 1) return adapter(!strcmp(argv[1], "--fail"));
    char root[PATH_MAX], sub[PATH_MAX], path[PATH_MAX], self[PATH_MAX];
    test_temp_dir_create(root, sizeof(root), "dap");
    test_path_join(sub, sizeof(sub), root, "project with spaces");
    test_mkdir_p(sub);
    test_path_join(path, sizeof(path), sub, "sample file.py");
    assert(realpath(argv[0], self));
    struct session s = {.path = path};
    wsap_dap_client *c = s.dap = wsap_dap_create(&(wsap_dap_callbacks){
        .on_configure = configure, .on_frame = frame, .user_data = &s});
    assert(c && !wsap_dap_continue(c) && !wsap_dap_pause(c));
    const char *arg = "--session";
    assert(wsap_dap_start(c, self, &arg, 1, path, NULL, 0, sub, 0));
    WAIT(s.frames);
    assert(wsap_dap_take_inspector_change(c));
    assert(!wsap_dap_take_inspector_change(c));
    assert(s.configured == 1 && wsap_dap_stopped_thread_id(c) == 7);
    assert(wsap_dap_request_scopes(c, 1));
    WAIT(variable(c, "answer", "42"));
    size_t frame_n = 0;
    const wsap_dap_frame *all_frames = wsap_dap_frames(c, &frame_n);
    assert(frame_n == 2 && all_frames[0].line == UINT32_MAX);
    assert(wsap_dap_variables_ref(c) == 8 && s.frames == 2);
    assert(wsap_dap_set_variable(c, 8, "answer", "43"));
    WAIT(variable(c, "answer", "43"));
    assert(wsap_dap_add_watch(c, "answer"));
    assert(wsap_dap_watch_count(c) == 1 && !strcmp(wsap_dap_watch_get(c, 0), "answer"));
    WAIT(wsap_dap_watch_result(c, 0) && !strcmp(wsap_dap_watch_result(c, 0), "43"));
    assert(wsap_dap_remove_watch(c, 0) && !wsap_dap_watch_count(c));
    assert(wsap_dap_evaluate(c, "1+1", 1));
    WAIT(console_has(c, "2"));
    assert(wsap_dap_request_variables(c, 11));
    assert(wsap_dap_step_into(c));
    WAIT(console_has(c, "ready"));
    size_t count;
    assert(wsap_dap_get_state(c) == WSAP_DAP_RUNNING && !wsap_dap_variables(c, &count) && !count);
    assert(wsap_dap_stop(c));
    /* Non-array options JSON and NULL error buffer with huge processId. */
    wsap_dap_config arr_opt = {
        .adapter = (char *)self, .adapter_args = (char **)&arg, .adapter_arg_count = 1,
        .program = path, .cwd = sub, .options = "[]",
    };
    assert(wsap_dap_launch(c, &arr_opt));
    assert(wsap_dap_stop(c));
    char bad_dir[PATH_MAX], bad_file[PATH_MAX];
    test_path_join(bad_dir, sizeof(bad_dir), sub, ".wsap");
    test_mkdir_p(bad_dir);
    test_path_join(bad_file, sizeof(bad_file), bad_dir, "debug.json");
    test_write_string(bad_file, "[{\"label\":\"bigpid\",\"adapter\":\"GDB\",\"processId\":4294967297}]");
    wsap_dap_config *loaded = NULL;
    size_t loaded_n = 0;
    assert(wsap_dap_load_configs(sub, NULL, &loaded, &loaded_n, NULL, 0));
    assert(loaded_n == 1 && loaded[0].attach_pid == 0);
    wsap_dap_configs_free(loaded, loaded_n);
    assert(!remove(bad_file));
    assert(!wsap_dap_config_json(NULL, sub));
    assert(!wsap_dap_config_copy(NULL, NULL));
    arg = "--fail";
    assert(wsap_dap_start(c, self, &arg, 1, path, NULL, 0, sub, 0));
    WAIT(wsap_dap_get_state(c) == WSAP_DAP_EXITED);
    assert(wsap_dap_exit_code(c) != 0 && console_has(c, "launch error"));
    child_sessions(self, sub, &s);
    listening_session(self, sub, &s);
    framing_session(self, sub, &s);
    js_session(self, sub, &s);
    check_stop(self, sub, &s);
    const char *python = getenv("WSAP_TEST_PYTHON");
    if (python && *python) {
        real_session(python, sub, &s);
        debug_case(python, sub, &s);
    }
    /* Malformed or non-object options must return NULL without undefined behavior. */
    wsap_dap_config bad_opt = {.label = "bad", .adapter = "CodeLLDB", .options = "{"};
    assert(wsap_dap_config_json(&bad_opt, sub) == NULL);
    bad_opt.options = "[]";
    assert(wsap_dap_config_json(&bad_opt, sub) == NULL);

    wsap_dap_destroy(c);
    test_temp_dir_remove(root);
    return 0;
}
