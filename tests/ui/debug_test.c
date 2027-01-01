#define _XOPEN_SOURCE 700
#ifdef NDEBUG
#undef NDEBUG
#endif

#include "ide/debug/js.h"
#include "ide/process/subprocess.h"
#include "ui/debug.h"
#include "ui/dispatch.h"
#include "ui/modals.h"
#include "ui/workspace.h"
#include "../test_frame.h"
#include "../test_support.h"

#include <assert.h>
#include <time.h>
#include <yyjson.h>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#else
#include <netinet/in.h>
#include <signal.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

/* --- Programs that this test starts --- */

static int next_request(const char *command, const char *expected)
{
    char *body;
    assert(read_frame(stdin, &body, NULL));
    yyjson_doc *doc = yyjson_read(body, strlen(body), 0);
    yyjson_val *root = yyjson_doc_get_root(doc);
    assert(yyjson_equals_str(yyjson_obj_get(root, "command"), command));
    assert(!expected || strstr(body, expected));
    int seq = (int)yyjson_get_int(yyjson_obj_get(root, "seq"));
    yyjson_doc_free(doc);
    free(body);
    return seq;
}

static void answer(int seq, const char *command)
{
    char text[256];
    snprintf(text, sizeof(text), "{\"type\":\"response\",\"command\":\"%s\",\"request_seq\":%d,"
             "\"success\":true,\"body\":{}}", command, seq);
    write_frame(stdout, text);
}

static void append_event(const char *path, const char *event)
{
    FILE *file = fopen(path, "ab");
    assert(file && fputs(event, file) >= 0 && fputc('\n', file) != EOF && !fclose(file));
}

static int end_session(const char *request)
{
    const char *terminate = !strcmp(request, "launch") ? "\"terminateDebuggee\":true"
                                                       : "\"terminateDebuggee\":false";
    int seq = next_request("disconnect", terminate);
    append_event(getenv("WSAP_TEST_DISCONNECTS"), request);
    answer(seq, "disconnect");
    return 0;
}

static int fake_debugger(void)
{
#ifdef _WIN32
    _setmode(_fileno(stdin), _O_BINARY);
    _setmode(_fileno(stdout), _O_BINARY);
#endif
    answer(next_request("initialize", NULL), "initialize");
    const char *start = getenv("WSAP_TEST_START");
    if (!start) start = "launch";
    answer(next_request(start, strcmp(start, "launch") ? "\"pid\":" : "/out/app\""), start);
    return end_session(start);
}

#ifndef _WIN32
static int listen_locally(int *port)
{
    struct sockaddr_in address = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    socklen_t size = sizeof(address);
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    assert(fd >= 0 && !bind(fd, (struct sockaddr *)&address, sizeof(address)) && !listen(fd, 4));
    assert(!getsockname(fd, (struct sockaddr *)&address, &size));
    *port = ntohs(address.sin_port);
    return fd;
}

/* Stands in for Node.js, either as the js-debug server or as a program without an inspector. */
static int fake_node(int argc, char **argv)
{
    if (argc == 2 && !strcmp(argv[1], "program")) {
        sigset_t request;
        int received, port;
        assert(!sigemptyset(&request) && !sigaddset(&request, SIGUSR1));
        assert(!sigprocmask(SIG_BLOCK, &request, NULL));
        assert(putchar('r') == 'r' && !fflush(stdout));
        assert(!sigwait(&request, &received) && received == SIGUSR1);
        (void)listen_locally(&port);
        for (;;) pause();
    }
    assert(argc == 5 && strstr(argv[2], "/src/dapDebugServer.js"));
    int port, listener = listen_locally(&port);
    printf("Debug server listening at 127.0.0.1:%d\n", port);
    fflush(stdout);
    int fd = accept(listener, NULL, NULL);
    assert(fd >= 0 && dup2(fd, STDIN_FILENO) >= 0 && dup2(fd, STDOUT_FILENO) >= 0);
    answer(next_request("initialize", NULL), "initialize");
    const char *start = getenv("WSAP_TEST_START");
    answer(next_request(start, "\"type\":\"pwa-node\""), start);
    return end_session(start);
}
#endif

/* The command "build STATUS FILE" adds a line to FILE. */
static int fake_build(const char *status, const char *path)
{
    append_event(path, "built");
    return atoi(status);
}

/* --- Tests --- */

static char self[PATH_MAX], root[PATH_MAX], built[2 * PATH_MAX];

/* A mock adapter can abort after launch without failing its parent process. */
static void check_disconnects(const char *expected)
{
    const char *path = getenv("WSAP_TEST_DISCONNECTS");
    FILE *file = fopen(path, "rb");
    char events[128] = {0};
    assert(file && fread(events, 1, sizeof(events), file) < sizeof(events));
    assert(!ferror(file) && !fclose(file));
    assert(!strcmp(events, expected) && !remove(path));
}

static void report_timeout(wsap_ide *ide, int line, const char *condition)
{
    fprintf(stderr, "%s:%d timed out waiting for %s (pending %d, DAP state %d, exit %d, toast '%s')\n",
            __FILE__, line, condition, !!ide->pending_launch, (int)wsap_dap_get_state(ide->dap),
            wsap_dap_exit_code(ide->dap), ide->toast_text);
    size_t count = wsap_dap_console_count(ide->dap);
    for (size_t i = 0; i < count; ++i)
        fprintf(stderr, "%s\n", wsap_dap_console_get(ide->dap, i));
    abort();
}

#define WAIT(condition) do { \
    for (unsigned i = 0; !(condition); ++i) { \
        if (i == 8000) report_timeout(ide, __LINE__, #condition); \
        tick(ide); \
    } \
} while (0)

static void tick(wsap_ide *ide)
{
    for (size_t t = 0; t < ide->dock_term_count; t++) wsap_term_pump(ide->dock_terms[t].term);
    wsap_ide_poll_io(ide);
    nanosleep(&(struct timespec){0, 1000000L}, NULL);
}

static void put(const char *name, const char *text)
{
    char path[2 * PATH_MAX];
    snprintf(path, sizeof(path), "%s/%s", root, name);
    char *slash = strrchr(path, '/');
    *slash = '\0';
    test_mkdir_p(path);
    *slash = '/';
    test_write_string(path, text);
}

static void remove_file(const char *name)
{
    char path[2 * PATH_MAX];
    test_path_join(path, sizeof(path), root, name);
    assert(!remove(path));
}

/* Writes the build data of Meson for one program. */
static void put_program(void)
{
    char targets[4 * PATH_MAX];
    snprintf(targets, sizeof(targets), "[{\"name\":\"app\",\"type\":\"executable\",\"filename\":[\"%s/out/app\"]}]", root);
    put("out/meson-info/intro-targets.json", targets);
}

static size_t builds(void)
{
    struct stat st;
    return stat(built, &st) ? 0 : (size_t)st.st_size / strlen("built\n");
}

/* Writes debug.json with one entry that has the JSON value build as its build step. */
static void configure(const char *build)
{
    char text[8 * PATH_MAX];
    snprintf(text, sizeof(text), "[{\"label\":\"App\",\"adapter\":\"%s\",\"adapterArgs\":[\"debugger\"],"
             "\"program\":\"%s/out/app\",\"build\":%s}]", self, root, build);
    put(".wsap/debug.json", text);
}

static void configure_command(const char *status)
{
    char build[4 * PATH_MAX];
    snprintf(build, sizeof(build), "{\"command\":\"%s\",\"args\":[\"build\",\"%s\",\"%s\"]}", self, status, built);
    configure(build);
}

static void start_first(wsap_ide *ide)
{
    ide->toast_text[0] = '\0';
    ide->new_process_tab = 2;
    wsap_modals_open(ide, WSAP_MODAL_NEW_PROCESS);
    assert(ide->picker_count == 1);
    (void)wsap_modals_confirm(ide, false);
}

static void test_build(wsap_ide *ide)
{
    size_t terminals = ide->dock_term_count, before = builds();
    configure_command("0");
    start_first(ide);
    assert(ide->pending_launch && ide->dock_term_count == terminals + 1);
    assert(wsap_dap_poll_fd(ide->dap) < 0);
    /* The end of the build asks for the next poll at once. */
    ide->toast_until_ms = 0;
    assert(!wsap_debug_needs_poll(ide));
    struct wsap_term *term = ide->dock_terms[ide->dock_term_active].term;
    for (unsigned i = 0; !term->exited; i++) {
        assert(i < 8000);
        wsap_term_pump(term);
        wsap_ide_poll_terminals(ide);
        nanosleep(&(struct timespec){0, 1000000L}, NULL);
    }
    assert(wsap_debug_needs_poll(ide) && wsap_ide_poll_delay_ms(ide, 1) == WSAP_IDE_POLL_MS);
    WAIT(!ide->pending_launch);
    assert(builds() == before + 1 && ide->dock_term_count == terminals);
    WAIT(wsap_dap_get_state(ide->dap) == WSAP_DAP_RUNNING);

    /* A restart ends the program before it builds again. */
    assert(wsap_dispatch_action(ide, WSAP_ACT_DEBUGGER_RERUN, NULL));
    assert(ide->pending_launch && wsap_dap_poll_fd(ide->dap) < 0);
    WAIT(!ide->pending_launch);
    assert(builds() == before + 2 && wsap_dap_poll_fd(ide->dap) >= 0);
    WAIT(wsap_dap_get_state(ide->dap) == WSAP_DAP_RUNNING);
    assert(wsap_dispatch_action(ide, WSAP_ACT_DEBUGGER_STOP, NULL));

    /* The output of a failed build stays open until the next build. */
    configure_command("3");
    for (int run = 0; run < 2; run++) {
        start_first(ide);
        WAIT(!ide->pending_launch);
        assert(!strcmp(ide->toast_text, "Build failed") && ide->dock_term_count == terminals + 1);
        assert(wsap_dap_poll_fd(ide->dap) < 0);
    }
    configure_command("0");
    start_first(ide);
    assert(ide->pending_launch && ide->dock_term_count == terminals + 1);
    assert(wsap_dispatch_action(ide, WSAP_ACT_DEBUGGER_STOP, NULL));
    assert(!ide->pending_launch && ide->dock_term_count == terminals && !strcmp(ide->toast_text, "Build canceled"));

    /* Closing the terminal cancels the launch as well. */
    start_first(ide);
    assert(ide->pending_launch);
    wsap_ide_close_dock_terminal(ide, ide->dock_term_active);
    tick(ide);
    assert(!ide->pending_launch && wsap_dap_poll_fd(ide->dap) < 0);

    configure("{\"command\":\"no such program\"}");
    start_first(ide);
    assert(!ide->pending_launch && strstr(ide->toast_text, "Build program \"no such program\" not found"));
    configure("\"Missing\"");
    start_first(ide);
    assert(!ide->pending_launch && !strcmp(ide->toast_text, "Task \"Missing\" not found"));
    char tasks[4 * PATH_MAX];
    snprintf(tasks, sizeof(tasks), "[{\"label\":\"Compile\",\"command\":\"%s\",\"args\":[\"build\",\"0\",\"%s\"]}]",
             self, built);
    put(".zed/tasks.json", tasks);
    wsap_ide_reload_project_configs(ide);
    configure("\"Compile\"");
    before = builds();
    start_first(ide);
    WAIT(!ide->pending_launch);
    assert(builds() == before + 1 && wsap_dap_poll_fd(ide->dap) >= 0);
    WAIT(wsap_dap_get_state(ide->dap) == WSAP_DAP_RUNNING);
    assert(wsap_dap_stop(ide->dap));
    remove_file(".wsap/debug.json");
}

static char *document(wsap_tab *tab) { return editor_text_dup(editor_document_text(tab->editor->doc), NULL); }

/* path is the file that receives the suggestion. */
static void test_edit(wsap_ide *ide, const char *path)
{
    ide->new_process_tab = 2;
    wsap_modals_open(ide, WSAP_MODAL_NEW_PROCESS);
    assert(ide->picker_count == 1 && ide->debug_suggestion_count == 1 && !wsap_dap_config_count(ide->dap));
    assert(wsap_modals_confirm(ide, true));
    wsap_tab *tab = wsap_ide_active_tab(ide);
    assert(tab && strstr(tab->path, path) && !editor_document_modified(tab->editor->doc));
    char *text = document(tab);
    assert(strstr(text, "\"label\": \"out/app\"") && strstr(text, "\"$ZED_WORKTREE_ROOT/out/app\""));
    free(text);
    assert(wsap_editor_view_cursor_line(tab->editor) == 2);

    /* The entry replaces the suggestion, and the same shortcut now opens it. */
    ide->new_process_tab = 2;
    wsap_modals_open(ide, WSAP_MODAL_NEW_PROCESS);
    assert(ide->picker_count == 1 && !ide->debug_suggestion_count && wsap_dap_config_count(ide->dap) == 1);
    wsap_ide_open_file(ide, tab->path, 1, 1);
    assert(wsap_modals_confirm(ide, true) && wsap_editor_view_cursor_line(tab->editor) == 2);
    assert(!editor_document_modified(tab->editor->doc));
    wsap_modals_close(ide);
    remove_file(path);
}

#ifndef _WIN32
/* Runs a suggestion with stand-ins for meson and lldb-dap. */
static void test_suggestion(wsap_ide *ide)
{
    char path[2 * PATH_MAX], source[2 * PATH_MAX];
    static const char *const tools[] = {"meson", "lldb-dap"};
    test_path_join(path, sizeof(path), root, "tools");
    test_mkdir_p(path);
    assert(!setenv("PATH", path, 1) && !setenv("WSAP_TEST_BUILT", built, 1));
    for (size_t i = 0; i < 2; i++) {
        snprintf(path, sizeof(path), "%s/tools/%s", root, tools[i]);
        assert(!symlink(self, path));
    }
    test_path_join(source, sizeof(source), root, "app.c");
    wsap_tab *tab = wsap_ide_open_file(ide, source, 1, 1);
    assert(tab);
    wsap_editor_view_insert_text(tab->editor, "/**/", 4);
    assert(editor_document_modified(tab->editor->doc));

    size_t before = builds();
    assert(!wsap_settings_is_path_trusted(&ide->settings, root));
    assert(wsap_dispatch_action(ide, WSAP_ACT_DEBUGGER_START, NULL));
    assert(ide->modal_kind == WSAP_MODAL_NEW_PROCESS && ide->picker_count == 1);
    assert(wsap_modals_confirm(ide, false));
    assert(ide->modal_kind == WSAP_MODAL_PROMPT && !ide->pending_launch);
    wsap_modals_close(ide);
    assert(!wsap_settings_is_path_trusted(&ide->settings, root) && !ide->pending_launch);
    assert(editor_document_modified(tab->editor->doc));

    assert(wsap_dispatch_action(ide, WSAP_ACT_DEBUGGER_START, NULL));
    assert(wsap_modals_confirm(ide, false) && wsap_modals_confirm(ide, false));
    assert(wsap_settings_is_path_trusted(&ide->settings, root) && ide->pending_launch);
    assert(!editor_document_modified(tab->editor->doc));
    WAIT(wsap_dap_get_state(ide->dap) == WSAP_DAP_RUNNING);
    assert(builds() == before + 1 && !strcmp(wsap_dap_direct_launch(ide->dap)->label, "out/app"));

    /* A restart saves the source again and repeats the build. */
    wsap_editor_view_insert_text(tab->editor, "/**/", 4);
    assert(editor_document_modified(tab->editor->doc));
    assert(wsap_dispatch_action(ide, WSAP_ACT_DEBUGGER_RERUN, NULL));
    assert(!editor_document_modified(tab->editor->doc));
    WAIT(!ide->pending_launch);
    WAIT(wsap_dap_get_state(ide->dap) == WSAP_DAP_RUNNING);
    assert(builds() == before + 2 && wsap_dap_stop(ide->dap));
}

static void put_script(const char *name, const char *text)
{
    char path[2 * PATH_MAX];
    put(name, text);
    test_path_join(path, sizeof(path), root, name);
    assert(!chmod(path, 0755));
}

static void attach(wsap_ide *ide, int pid)
{
    ide->new_process_tab = 1;
    wsap_modals_open(ide, WSAP_MODAL_NEW_PROCESS);
    snprintf(ide->modal_query, sizeof(ide->modal_query), "%d", pid);
    assert(wsap_modals_confirm(ide, false));
}

/* Runs a script with stand-ins for Node.js and curl. */
static void test_javascript(wsap_ide *ide)
{
    char path[2 * PATH_MAX], node[2 * PATH_MAX];
    test_path_join(node, sizeof(node), root, "tools/node");
    /* Linux reports the executable path after resolving symlinks. A hard link
     * preserves the name and shares cached pages with the test executable. */
#ifdef __linux__
    if (link(self, node) != 0)
#endif
    {
        int code;
        assert(wsap_run_cmd((char *[]){"/bin/cp", self, node, NULL}, NULL, NULL, 0, &code) && !code);
    }
    assert(!setenv("WSAP_TEST_START", "launch", 1));
    put(".wsap/debug.json", "[{\"label\": \"Script\", \"adapter\": \"JavaScript\", \"program\": \"main.js\"}]");

    put_script("tools/curl", "#!/bin/sh\nexec /bin/sleep 60\n");
    start_first(ide);
    assert(wsap_debug_downloading(ide) && wsap_ide_poll_delay_ms(ide, 1) == WSAP_IDE_POLL_MS);
    tick(ide);
    assert(wsap_debug_downloading(ide) && wsap_dap_poll_fd(ide->dap) < 0);
    assert(wsap_dispatch_action(ide, WSAP_ACT_DEBUGGER_STOP, NULL));
    assert(!ide->pending_launch && !strcmp(ide->toast_text, "Download canceled"));

    put_script("tools/curl", "#!/bin/sh\necho other\n");
    start_first(ide);
    WAIT(!ide->pending_launch);
    assert(strstr(ide->toast_text, "The download is damaged") && wsap_dap_poll_fd(ide->dap) < 0);

    /* With an installed debugger, the program starts at once. */
    snprintf(path, sizeof(path), "%s/wsap_editor/debug_adapters/js-debug-1.151.0/src", getenv("XDG_DATA_HOME"));
    test_mkdir_p(path);
    strncat(path, "/dapDebugServer.js", sizeof(path) - strlen(path) - 1);
    test_write_string(path, "");
    char *server = wsap_js_debug_server();
    assert(server && !strcmp(server, path));
    free(server);
    for (int run = 0; run < 2; run++) {
        if (run) assert(wsap_dispatch_action(ide, WSAP_ACT_DEBUGGER_RERUN, NULL));
        else start_first(ide);
        assert(!ide->pending_launch && !wsap_dap_direct_launch(ide->dap));
        WAIT(wsap_dap_get_state(ide->dap) == WSAP_DAP_RUNNING);
        assert(wsap_dap_rerun_config(ide->dap)->kind == WSAP_DAP_JS);
    }
    assert(wsap_dap_stop(ide->dap));

    /* The dialog chooses the debugger by the program of the process. */
    assert(!setenv("WSAP_TEST_START", "attach", 1));
    struct wsap_process process;
    char *program[] = {node, "program", NULL}, ready = 0;
    assert(wsap_process_start(&process, &(struct wsap_spawn){.argv = program, .output = true}));
    WAIT(wsap_pipe_read(process.out, &ready, 1) == 1);
    attach(ide, process.pid);
    WAIT(wsap_dap_get_state(ide->dap) == WSAP_DAP_RUNNING);
    assert(wsap_dap_direct_launch(ide->dap)->kind == WSAP_DAP_JS && wsap_dap_stop(ide->dap));
    assert(!kill(process.pid, 0));
    wsap_process_stop(&process, 0);
    attach(ide, getpid());
    assert(strstr(wsap_dap_direct_launch(ide->dap)->adapter, "lldb-dap"));
    WAIT(wsap_dap_get_state(ide->dap) == WSAP_DAP_RUNNING);
    assert(wsap_dap_stop(ide->dap) && !unsetenv("WSAP_TEST_START"));
    remove_file(".wsap/debug.json");
}
#endif

int main(int argc, char **argv)
{
#ifndef _WIN32
    const char *name = strrchr(argv[0], '/');
    name = name ? name + 1 : argv[0];
    if (!strcmp(name, "node")) return fake_node(argc, argv);
    if (!strcmp(name, "lldb-dap")) return fake_debugger();
    if (!strcmp(name, "meson")) {
        assert(argc == 5 && !strcmp(argv[1], "compile") && !strcmp(argv[4], "app:executable"));
        return fake_build("0", getenv("WSAP_TEST_BUILT"));
    }
#endif
    if (argc > 1 && !strcmp(argv[1], "debugger")) return fake_debugger();
    if (argc > 3 && !strcmp(argv[1], "build")) return fake_build(argv[2], argv[3]);

    char base[PATH_MAX];
    assert(realpath(argv[0], self));
    test_temp_dir_create(base, sizeof(base), "debug");
    test_env_isolate(base);
    test_path_join(root, sizeof(root), base, "project");
    test_path_join(built, sizeof(built), base, "built.txt");
    char disconnects[2 * PATH_MAX];
    test_path_join(disconnects, sizeof(disconnects), base, "disconnects.txt");
    assert(!setenv("WSAP_TEST_DISCONNECTS", disconnects, 1));
    put("app.c", "int main(void) { return 0; }\n");
    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    ide.settings.lsp_enabled = false;
    wsap_ide_open_folder(&ide, root);

    /* Without programs, the picker is empty. */
    ide.new_process_tab = 2;
    wsap_modals_open(&ide, WSAP_MODAL_NEW_PROCESS);
    assert(!ide.picker_count && !wsap_modals_confirm(&ide, false));
    wsap_modals_close(&ide);
    put_program();
#ifndef _WIN32
    test_suggestion(&ide);
    check_disconnects("launch\nlaunch\n");
#endif
    assert(wsap_settings_add_trusted_path(&ide.settings, root));
    test_edit(&ide, ".wsap/debug.json");
    remove_file("out/meson-info/intro-targets.json");
#ifndef _WIN32
    test_javascript(&ide);
    check_disconnects("launch\nlaunch\nattach\nattach\n");
#endif
    test_build(&ide);
    check_disconnects("launch\nlaunch\nlaunch\n");
    put_program();
    test_edit(&ide, ".zed/debug.json");

    /* Suggestion with NULL cwd must fail cleanly without calling strdup(NULL). */
    assert(!ide.debug_suggestion_count);
    free(ide.debug_suggestions);
    ide.debug_suggestions = calloc(1, sizeof(*ide.debug_suggestions));
    assert(ide.debug_suggestions);
    ide.debug_suggestion_count = 1;
    ide.debug_suggestions[0].label = strdup("NoCwd");
    assert(!wsap_debug_start_item(&ide, wsap_dap_config_count(ide.dap)));
    assert(!wsap_debug_edit_item(&ide, wsap_dap_config_count(ide.dap)));
    wsap_dap_configs_free(ide.debug_suggestions, ide.debug_suggestion_count);
    ide.debug_suggestions = NULL;
    ide.debug_suggestion_count = 0;

    /* Editing a read-only debug.json buffer must report failure rather than success. */
    put(".wsap/debug.json", "[]\n");
    char dj[2 * PATH_MAX];
    test_path_join(dj, sizeof(dj), root, ".wsap/debug.json");
    wsap_tab *dtab = wsap_ide_open_file(&ide, dj, 1, 1);
    assert(dtab && dtab->editor);
    dtab->editor->read_only = true;
    ide.debug_suggestions = calloc(1, sizeof(*ide.debug_suggestions));
    assert(ide.debug_suggestions);
    ide.debug_suggestion_count = 1;
    ide.debug_suggestions[0].label = strdup("program");
    ide.debug_suggestions[0].adapter = strdup("GDB");
    ide.debug_suggestions[0].program = strdup("app");
    ide.debug_suggestions[0].cwd = strdup(root);
    assert(!wsap_debug_edit_item(&ide, wsap_dap_config_count(ide.dap)));
    assert(strstr(ide.toast_text, "read-only"));
    /* Making it writable inserts the entry and jumps to the label value, not the "program" key. */
    dtab->editor->read_only = false;
    assert(wsap_debug_edit_item(&ide, wsap_dap_config_count(ide.dap)));
    char *updated = document(dtab);
    assert(strstr(updated, "\"label\": \"program\""));
    uint32_t label_line = wsap_editor_view_cursor_line(dtab->editor);
    uint32_t prog_key_line = 0, cur_line = 0;
    bool found_prog = false;
    for (const char *p = updated; *p; p++) {
        if (!found_prog && !strncmp(p, "\"program\":", 10)) {
            prog_key_line = cur_line;
            found_prog = true;
        }
        if (*p == '\n') cur_line++;
    }
    assert(found_prog && prog_key_line != label_line);
    free(updated);
    wsap_dap_configs_free(ide.debug_suggestions, ide.debug_suggestion_count);
    ide.debug_suggestions = NULL;
    ide.debug_suggestion_count = 0;
    remove_file(".wsap/debug.json");

    wsap_ide_destroy(&ide);
    test_temp_dir_remove(base);
    return 0;
}
