#ifndef WSAP_WIN32_CHILD_H
#define WSAP_WIN32_CHILD_H

#include <windows.h>
#include "platform/process.h"

/* Creates a synchronous child endpoint and an asynchronous editor endpoint.
 * Only the child end is inheritable. The caller owns both on success. */
bool wsap_win_pipe_create(wsap_pipe *stream, HANDLE *child, bool input);

/* Opens an asynchronous connection to a TCP port of this computer, or returns NULL. */
HANDLE wsap_win_socket_open(int port, bool ipv6);
void wsap_win_socket_close(HANDLE socket);

/* Starts a process attached to a pseudoconsole or to the three borrowed
 * standard handles. An optional mutable command line supplies shell syntax. */
bool wsap_win_launch(struct wsap_process *child, const struct wsap_spawn *spec,
                     HANDLE stdio[3], HPCON console, wchar_t *command);

/* Builds a writable command line for the system cmd.exe. A nonempty command
 * must already be escaped for cmd.exe. NULL or empty starts an interactive
 * shell. The caller frees the result. Returns NULL on failure. */
wchar_t *wsap_win_shell_line(const char *command);

/* Starts a nonempty, pre-escaped batch command with spec's pipes and
 * environment. Does not support spec->interrupt_event: with it set, returns
 * false and sets errno to EINVAL. Returns true if the caller owns a running child. */
bool wsap_win_start_cmd(struct wsap_process *child, const struct wsap_spawn *spec,
                        const char *command);

/* Launches an independent desktop program. None of the parent's handles pass. */
bool wsap_win_detach(char *const argv[], const char *cwd,
                     const char *const *env, size_t env_count);

#endif
