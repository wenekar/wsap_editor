#define _XOPEN_SOURCE 700
#ifdef NDEBUG
#undef NDEBUG
#endif

#include "ide/process/subprocess.h"

#include "../test_support.h"

#include <stdint.h>
#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#include <wchar.h>
#include "ide/task/launch.h"
#include "platform/win32/child.h"
#endif

enum { BLOCK = 4096, BLOCKS = 128, TOTAL = BLOCK * BLOCKS };

static int pump(void)
{
#ifdef _WIN32
    _setmode(_fileno(stdin), _O_BINARY);
    _setmode(_fileno(stdout), _O_BINARY);
    _setmode(_fileno(stderr), _O_BINARY);
#endif
    /* Write more than either output pipe can hold before reading any input. */
    char block[BLOCK];
    for (int i = 0; i < BLOCKS; ++i) {
        memset(block, i, BLOCK);
        if (fwrite(block, 1, BLOCK, stdout) != BLOCK) return 2;
        if (fwrite(block, 1, BLOCK, stderr) != BLOCK) return 3;
    }
    fflush(stdout);
    fflush(stderr);
    for (int i = 0; i < BLOCKS; ++i) {
        if (fread(block, 1, BLOCK, stdin) != BLOCK) return 4;
        for (int j = 0; j < BLOCK; ++j)
            if (block[j] != (char)j) return 5;
    }
    return fgetc(stdin) == EOF ? 17 : 6;
}

#ifdef _WIN32
static void test_windows_shell(void)
{
    /* Derive the wrapper length from the actual system path and quoting. */
    wchar_t *line = wsap_win_shell_line("x");
    assert(line && wcslen(line) > 1);
    size_t overhead = wcslen(line) - 1;
    free(line);
    assert(wsap_task_win_cmd_max_units() + overhead == WSAP_TASK_MAX_SHELL_LINE);

    /* A supplementary character takes four UTF-8 bytes but two UTF-16 units. */
    size_t units = 32766 - overhead;
    char *command = malloc(units + 4);
    assert(command);
    memcpy(command, "\xf0\x9f\x98\x80", 4);
    memset(command + 4, 'x', units - 2);
    command[units + 2] = '\0';
    line = wsap_win_shell_line(command);
    assert(line && wcslen(line) == 32766);
    free(line);
    command[units + 2] = 'x';
    command[units + 3] = '\0';
    errno = 0;
    assert(!wsap_win_shell_line(command) && errno == E2BIG);
    free(command);

    struct wsap_process child = {.code = 23};
    struct wsap_spawn spec = {.interrupt_event = true};
    errno = 0;
    assert(!wsap_win_start_cmd(&child, &spec, "exit /b 7") && errno == EINVAL);
    assert(child.code == 23 && !child.handle && !child.job && !child.interrupt);
    spec.interrupt_event = false;
    assert(wsap_win_start_cmd(&child, &spec, "exit /b 7"));
    assert(wsap_process_wait(&child, 5000) && child.code == 7);
    wsap_process_stop(&child, 0);
}
#endif

int main(int argc, char **argv)
{
    if (argc > 1 && !strcmp(argv[1], "--pump")) return pump();
    if (argc > 1 && !strcmp(argv[1], "--wait")) {
        while (getchar() != EOF) {}
        return 0;
    }
    if (argc > 1 && !strcmp(argv[1], "--args")) {
        if (argc != 7 || strcmp(argv[2], "") || strcmp(argv[3], "a b") ||
            strcmp(argv[4], "a\\\"b") || strcmp(argv[5], "ends in \\") ||
            strcmp(argv[6], "c & (d) | e") || !getenv("WSAP_TEST_ENV") ||
            strcmp(getenv("WSAP_TEST_ENV"), "a=b c")) return 7;
        fputs("abc", stdout);
        return 0;
    }

#ifdef _WIN32
    test_windows_shell();
#endif
    char *waiting[] = {argv[0], "--wait", NULL};
    struct wsap_process group;
    assert(wsap_process_start(&group, &(struct wsap_spawn){
        .argv = waiting, .input = true, .process_group = true,
    }));
#ifndef _WIN32
    assert(getpgid(group.pid) == group.pid && group.pid != getpgrp());
#endif
    wsap_process_stop(&group, 0);
    assert(!wsap_process_running(&group) && group.in == WSAP_NO_PIPE);

    char *args[] = {argv[0], "--args", "", "a b", "a\\\"b", "ends in \\", "c & (d) | e", NULL};
    const char *env[] = {"WSAP_TEST_ENV=a=b c"};
    struct wsap_spawn spec = {.argv = args, .env = env, .env_count = 1};
    char *out, *err;
    size_t n;
    int code;
    assert(wsap_capture_cmd(spec, NULL, 0, 4, &out, &n, NULL, &code));
    assert(code == 0 && n == 3 && !strcmp(out, "abc"));
    free(out);
    assert(!wsap_capture_cmd(spec, NULL, 0, 3, &out, &n, NULL, &code));
    assert(!out && !n && code == -1 && errno == EFBIG);
    assert(!wsap_capture_cmd(spec, NULL, 0, 0, &out, &n, NULL, &code));
    assert(!out && !n && code == -1 && errno == EFBIG);
    assert(!wsap_capture_cmd((struct wsap_spawn){0}, NULL, 0, 16, &out, &n, NULL, &code));
    assert(errno == EINVAL);
    assert(!wsap_capture_cmd(spec, NULL, 4, 16, &out, &n, NULL, &code));
    assert(errno == EINVAL);
    assert(!wsap_start_tool(NULL, spec, argv[0], NULL, 0));
    assert(!wsap_start_tool(&group, spec, argv[0], NULL, 1));
    assert(!setenv("WSAP_TEST_ENV", "a=b c", 1));
    assert(wsap_run_cmd(args, &out, &n, 4, &code) && code == 0 && n == 3 && !strcmp(out, "abc"));
    assert(!unsetenv("WSAP_TEST_ENV"));
    free(out);
    uint16_t ports[4];
    assert(!wsap_process_ports(0, ports, 4));
    assert(!wsap_process_ports(1, ports, 0));
    assert(!wsap_process_ports(1, NULL, 4));

    /* Running a project task in the editor's directory can change unrelated files. */
    spec.cwd = argv[0];
    bool ran = wsap_capture_cmd(spec, NULL, 0, 256, &out, &n, &err, &code);
    if (ran) {
        assert(code == 126 && !n && strstr(err, "working directory"));
        free(out);
        free(err);
    }

    char *child[] = {argv[0], "--pump", NULL};
    char *input = malloc(TOTAL);
    assert(input);
    for (int i = 0; i < TOTAL; ++i) input[i] = (char)i;
    spec = (struct wsap_spawn){.argv = child};
    assert(wsap_capture_cmd(spec, input, TOTAL, SIZE_MAX, &out, &n, &err, &code));
    assert(code == 17 && n == TOTAL);
    for (int i = 0; i < TOTAL; ++i)
        assert(out[i] == (char)(i / BLOCK) && err[i] == out[i]);
    assert(!out[TOTAL] && !err[TOTAL]);
    free(out);
    free(err);
    free(input);
    return 0;
}
