#include "platform/win32/child.h"
#include "platform/win32/utf.h"
#include "platform/program.h"

#include <limits.h>
#include <wchar.h>

/* Every argument is quoted. The CRT halves runs of backslashes before a
 * closing quote and treats an odd backslash before a quote as an escape. */
static wchar_t *command_line(char *const argv[], HANDLE interrupt)
{
    size_t cap = interrupt ? 32 : 1;
    for (size_t i = 0; argv[i]; ++i) {
        size_t n = strlen(argv[i]);
        if (n > 4 * 32767u || cap > SIZE_MAX - 2 * n - 3) {
            errno = E2BIG;
            return NULL;
        }
        cap += 2 * n + 3;
    }
    char *buf = malloc(cap);
    if (!buf) return NULL;
    char *out = buf;
    for (size_t i = 0; argv[i]; ++i) {
        if (i) *out++ = ' ';
        *out++ = '"';
        const char *s = argv[i];
        for (;;) {
            size_t slashes = 0;
            while (*s == '\\') ++slashes, ++s;
            if (!*s || *s == '"') slashes *= 2;
            memset(out, '\\', slashes);
            out += slashes;
            if (!*s) break;
            if (*s == '"') *out++ = '\\';
            *out++ = *s++;
        }
        *out++ = '"';
    }
    if (interrupt) snprintf(out, 32, " %lu", HandleToULong(interrupt));
    else *out = 0;
    wchar_t *line = wsap_wide(buf);
    free(buf);
    return line;
}

static int compare_env(const void *left, const void *right)
{
    const wchar_t *a = *(const wchar_t *const *)left;
    const wchar_t *b = *(const wchar_t *const *)right;
    const wchar_t *ae = wcschr(a + 1, '='), *be = wcschr(b + 1, '=');
    return CompareStringOrdinal(a, ae ? (int)(ae - a) : -1,
                                b, be ? (int)(be - b) : -1, TRUE) - CSTR_EQUAL;
}

static wchar_t *environment(const char *const *env, size_t n)
{
    wchar_t *inherited = GetEnvironmentStringsW();
    if (!inherited) return NULL;
    size_t used = 0;
    for (wchar_t *s = inherited; *s; s += wcslen(s) + 1) ++used;
    wchar_t **entries = calloc(used + n, sizeof(*entries));
    wchar_t **values = calloc(n, sizeof(*values));
    wchar_t *block = NULL;
    if (!entries || !values) goto done;
    size_t at = 0;
    for (wchar_t *s = inherited; *s; s += wcslen(s) + 1) entries[at++] = s;
    for (size_t i = 0; i < n; ++i) {
        if (!env[i] || env[i][0] == '=' || !strchr(env[i], '=')) continue;
        values[i] = wsap_wide(env[i]);
        if (!values[i]) goto done;
        size_t j = 0;
        while (j < used && compare_env(&entries[j], &values[i])) ++j;
        if (j == used) ++used;
        entries[j] = values[i];
    }
    qsort(entries, used, sizeof(*entries), compare_env);
    size_t units = 1;
    for (size_t i = 0; i < used; ++i) units += wcslen(entries[i]) + 1;
    block = calloc(units, sizeof(*block));
    if (block) {
        wchar_t *p = block;
        for (size_t i = 0; i < used; ++i) {
            size_t len = wcslen(entries[i]) + 1;
            memcpy(p, entries[i], len * sizeof(*p));
            p += len;
        }
    }
done:
    if (values) {
        for (size_t i = 0; i < n; ++i) free(values[i]);
    }
    free(values);
    free(entries);
    FreeEnvironmentStringsW(inherited);
    return block;
}

/* The explicit handle list prevents one child from inheriting another
 * worker's pipe and indefinitely delaying EOF. */
bool wsap_win_launch(struct wsap_process *child, const struct wsap_spawn *spec,
                     HANDLE stdio[3], HPCON console, wchar_t *command)
{
    bool launched = false, initialized = false;
    bool needs_cwd = spec->cwd && *spec->cwd;
    wchar_t *cwd = needs_cwd ? wsap_wide(spec->cwd) : NULL;
    HANDLE inherit[4];
    HANDLE interrupt = child ? child->interrupt : NULL;
    wchar_t *line = command ? command : command_line(spec->argv, interrupt);
    wchar_t *env = spec->env_count ? environment(spec->env, spec->env_count) : NULL;
    wchar_t *image = NULL;
    STARTUPINFOEXW start = {0};
    PROCESS_INFORMATION proc = {0};
    DWORD flags = CREATE_UNICODE_ENVIRONMENT;
    start.StartupInfo.cb = sizeof(STARTUPINFOW);
    HANDLE job = NULL;
    if ((needs_cwd && !cwd) || !line || (spec->env_count && !env)) goto done;
    if (!command && !strpbrk(spec->argv[0], "/\\")) {
        /* CreateProcess searches the parent's environment, ignoring a PATH
         * override passed to a language server. Resolve the image explicitly. */
        const char *path = wsap_host_env(spec->env, spec->env_count, "PATH");
        char *file = wsap_find_program(spec->argv[0], path);
        if (!file) {
            errno = ENOENT;
            goto done;
        }
        image = wsap_wide(file);
        free(file);
        if (!image) goto done;
    }
    if (child) {
        job = CreateJobObjectW(NULL, NULL);
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits = {0};
        limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        if (!job || !SetInformationJobObject(job, JobObjectExtendedLimitInformation,
                                             &limits, sizeof(limits))) goto failed;
        SIZE_T bytes = 0;
        InitializeProcThreadAttributeList(NULL, 1, 0, &bytes);
        if (!bytes) goto failed;
        start.lpAttributeList = malloc(bytes);
        if (!start.lpAttributeList) goto done;
        if (!InitializeProcThreadAttributeList(start.lpAttributeList, 1, 0, &bytes)) goto failed;
        initialized = true;
        start.StartupInfo.cb = sizeof(start);
        flags |= CREATE_SUSPENDED | EXTENDED_STARTUPINFO_PRESENT;
        /* Explicit NULL handles let ConPTY supply all three streams even when
         * a console caller redirected its own standard input or output. */
        start.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
        if (console) {
            if (!UpdateProcThreadAttribute(start.lpAttributeList, 0,
                                           PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE,
                                           console, sizeof(console), NULL, NULL)) goto failed;
        } else {
            start.StartupInfo.hStdInput = stdio[0];
            start.StartupInfo.hStdOutput = stdio[1];
            start.StartupInfo.hStdError = stdio[2];
            SIZE_T count = stdio[2] == stdio[1] ? 2 : 3;
            memcpy(inherit, stdio, count * sizeof(HANDLE));
            if (interrupt) inherit[count++] = interrupt;
            if (!UpdateProcThreadAttribute(start.lpAttributeList, 0,
                                           PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherit,
                                           sizeof(HANDLE) * count, NULL, NULL)) goto failed;
            flags |= CREATE_NO_WINDOW;
        }
    }
    if (!CreateProcessW(image, line, NULL, NULL, stdio != NULL, flags, env, cwd,
                        &start.StartupInfo, &proc)) goto failed;
    if (child) {
        if (!AssignProcessToJobObject(job, proc.hProcess) || ResumeThread(proc.hThread) == (DWORD)-1) {
            DWORD error = GetLastError();
            TerminateProcess(proc.hProcess, 1);
            SetLastError(error);
            goto failed;
        }
        child->pid = (int)proc.dwProcessId;
        child->handle = proc.hProcess;
        child->job = job;
        proc.hProcess = job = NULL;
    }
    launched = true;
    goto done;
failed:
    wsap_file_error(GetLastError());
done:
    if (job) CloseHandle(job);
    if (proc.hProcess) CloseHandle(proc.hProcess);
    if (proc.hThread) CloseHandle(proc.hThread);
    if (initialized) DeleteProcThreadAttributeList(start.lpAttributeList);
    free(start.lpAttributeList);
    if (!command) free(line);
    free(image);
    free(cwd);
    free(env);
    return launched;
}

bool wsap_win_detach(char *const argv[], const char *cwd,
                     const char *const *env, size_t env_count)
{
    struct wsap_spawn spec = {.argv = argv, .cwd = cwd, .env = env, .env_count = env_count};
    return wsap_win_launch(NULL, &spec, NULL, NULL, NULL);
}

static bool redirect(wsap_pipe *pipe, HANDLE *handle, bool input, bool capture)
{
    if (capture) return wsap_win_pipe_create(pipe, handle, input);
    SECURITY_ATTRIBUTES sa = {sizeof(sa), NULL, TRUE};
    *handle = CreateFileW(L"NUL", input ? GENERIC_READ : GENERIC_WRITE,
                          FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, NULL);
    if (*handle != INVALID_HANDLE_VALUE) return true;
    wsap_file_error(GetLastError());
    return false;
}

static bool start_with_line(struct wsap_process *child, const struct wsap_spawn *spec,
                            wchar_t *line)
{
    *child = (struct wsap_process){.code = -1};
    HANDLE stdio[3] = {0};
    bool ok = redirect(&child->in, &stdio[0], true, spec->input) &&
              redirect(&child->out, &stdio[1], false, spec->output);
    if (ok) {
        if (spec->errors == WSAP_MERGE) stdio[2] = stdio[1];
        else ok = redirect(&child->err, &stdio[2], false, spec->errors == WSAP_CAPTURE);
    }
    if (ok && spec->interrupt_event) {
        SECURITY_ATTRIBUTES sa = { sizeof(sa), NULL, TRUE };
        child->interrupt = CreateEventW(&sa, FALSE, FALSE, NULL);
        ok = child->interrupt != NULL;
    }
    if (ok) ok = wsap_win_launch(child, spec, stdio, NULL, line);
    for (int i = 0; i < 3; ++i)
        if (stdio[i] && stdio[i] != INVALID_HANDLE_VALUE && (i != 2 || stdio[i] != stdio[1]))
            CloseHandle(stdio[i]);
    if (!ok) wsap_process_stop(child, 0);
    return ok;
}

bool wsap_process_start(struct wsap_process *child, const struct wsap_spawn *spec)
{
    return start_with_line(child, spec, NULL);
}

/* /E:ON enables the percent escape used for batch arguments. /V:OFF
 * keeps exclamation marks literal regardless of the user's defaults. */
static const wchar_t shell_suffix[] = L"\\cmd.exe\" /D /E:ON /V:OFF /S /C \"";

static size_t shell_wrapper_units(wchar_t system[MAX_PATH])
{
    UINT n = GetSystemDirectoryW(system, MAX_PATH);
    if (!n || n >= MAX_PATH) {
        errno = ENOENT;
        return 0;
    }
    /* Count the opening and closing quotes around the complete line. */
    return n + (ARRAYSIZE(shell_suffix) - 1) + 2;
}

size_t wsap_win_shell_overhead(void)
{
    wchar_t system[MAX_PATH];
    return shell_wrapper_units(system);
}

wchar_t *wsap_win_shell_line(const char *command)
{
    wchar_t system[MAX_PATH];
    size_t overhead = shell_wrapper_units(system);
    if (!overhead) return NULL;
    bool interactive = !command || !*command;
    wchar_t *cmd = interactive ? NULL : wsap_wide(command);
    if (!interactive && !cmd) return NULL;
    size_t length = cmd ? wcslen(cmd) : 0;
    /* CreateProcessW's 32,767-unit command-line limit includes the terminating NUL. */
    if (overhead >= 32767u || length >= 32767u - overhead) {
        free(cmd);
        errno = E2BIG;
        return NULL;
    }
    size_t capacity = overhead + length + 1;
    wchar_t *line = malloc(capacity * sizeof(*line));
    if (line) {
        int written = cmd
            ? swprintf(line, capacity, L"\"%ls%ls%ls\"", system, shell_suffix, cmd)
            : swprintf(line, capacity, L"\"%ls\\cmd.exe\" /D", system);
        if (written < 0 || (size_t)written >= capacity) {
            free(line);
            line = NULL;
            errno = E2BIG;
        }
    }
    free(cmd);
    return line;
}

bool wsap_win_start_cmd(struct wsap_process *child, const struct wsap_spawn *spec,
                        const char *command)
{
    if (!child || !spec || !command || !*command) return false;
    if (spec->interrupt_event) {
        errno = EINVAL;
        return false;
    }
    wchar_t *line = wsap_win_shell_line(command);
    if (!line) return false;
    bool ok = start_with_line(child, spec, line);
    free(line);
    return ok;
}

bool wsap_process_wait(struct wsap_process *child, int timeout_ms)
{
    if (!child->handle) return true;
    DWORD timeout = timeout_ms < 0 ? INFINITE : (DWORD)timeout_ms;
    if (WaitForSingleObject(child->handle, timeout) != WAIT_OBJECT_0) return false;
    DWORD code;
    if (GetExitCodeProcess(child->handle, &code)) child->code = (int)code;
    CloseHandle(child->handle);
    child->handle = NULL;
    child->pid = 0;
    return true;
}

void wsap_process_stop(struct wsap_process *child, int grace_ms)
{
    wsap_pipe_close(&child->in);
    wsap_pipe_close(&child->out);
    wsap_pipe_close(&child->err);
    if (!wsap_process_wait(child, grace_ms)) {
        TerminateJobObject(child->job, 1);
        wsap_process_wait(child, -1);
    }
    if (child->job) CloseHandle(child->job);
    child->job = NULL;
    if (child->interrupt) CloseHandle(child->interrupt);
    child->interrupt = NULL;
}

bool wsap_process_running(const struct wsap_process *child)
{
    return child->handle && WaitForSingleObject(child->handle, 0) == WAIT_TIMEOUT;
}

bool wsap_process_program(int pid, char *path, size_t size)
{
    if (pid <= 0 || !path || !size || size > INT_MAX) return false;
    wchar_t wide[4096];
    DWORD length = sizeof(wide) / sizeof(*wide);
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, (DWORD)pid);
    if (!process) return false;
    bool found = QueryFullProcessImageNameW(process, 0, wide, &length) &&
                 WideCharToMultiByte(CP_UTF8, 0, wide, -1, path, (int)size, NULL, NULL) > 0;
    CloseHandle(process);
    return found;
}

bool wsap_process_interrupt(struct wsap_process *child)
{
    return child->interrupt && wsap_process_running(child) && SetEvent(child->interrupt);
}
