#ifndef WSAP_IDE_PYTEST_H
#define WSAP_IDE_PYTEST_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* A collected case or its outcome after setup, the test body, and teardown. */
enum wsap_test_status { WSAP_TEST_PASSED, WSAP_TEST_FAILED, WSAP_TEST_SKIPPED, WSAP_TEST_DISCOVERED };

/* One owned pytest node ID and its one-based source line. Collection
 * failures refer to the file and require a fresh run of that file. */
struct wsap_test_result {
    char *id, *message;
    char *params; /* Bounded name=value previews, one per line, or NULL. */
    char *path; /* Owned file path for project results. File results use the run's path. */
    uint32_t line;
    enum wsap_test_status status;
    double ms;
    bool collection;
};

/* Results survive process exit. A non-NULL io means the worker is active. */
struct wsap_pytest {
    char *root, *path; /* A NULL path selects the project's configured test paths. */
    struct wsap_test_result *items;
    size_t count, capacity, total, passed, failed, skipped;
    bool canceled, discovery;
    char message[512];
    struct wsap_pytest_io *io;
};

/* Starts pytest in a trusted project with the specified interpreter. A positive
 * line selects the enclosing test. Zero runs the file. Pass previous to rerun
 * its failed cases with the original root and path. A NULL path requires
 * previous project results. Returns an owned run or NULL on launch failure. */
struct wsap_pytest *wsap_pytest_start(const char *root, const char *path, const char *python,
                                      const char *venv, uint32_t line,
                                      const struct wsap_pytest *previous);

/* Collects cases without running test bodies in a trusted project. Pass NULL
 * for path to use pytest's project configuration, or a file and an optional
 * one-based cursor line. Returns an owned run or NULL on launch failure. */
struct wsap_pytest *wsap_pytest_discover(const char *root, const char *path, const char *python,
                                         const char *venv, uint32_t line);

/* Returns the borrowed source path for index or NULL for an invalid row. */
const char *wsap_pytest_path(const struct wsap_pytest *run, size_t index);

/* Matches every whitespace-separated term against the ID or parameter
 * previews. A name=value term compares the entire displayed value with
 * optional quotes. Ignores ASCII case. A NULL or empty query matches all. */
bool wsap_pytest_matches(const struct wsap_test_result *row, const char *query);

/* Runs one case in the trusted project. Preserves the other results and the
 * previous outcome until pytest reports a new one. Returns false for a busy
 * worker, a missing case, a collection error, or a launch failure. */
bool wsap_pytest_run_case(struct wsap_pytest *run, size_t index, const char *python, const char *venv);

struct wsap_dap_config;

/* Builds an owned debugpy launch for one case. Returns false if the selection
 * is unavailable or allocation fails. Check project trust before launching
 * and release a successful result with wsap_dap_config_clear(). */
bool wsap_pytest_debug_config(const struct wsap_pytest *run, size_t index, const char *python,
                              struct wsap_dap_config *config);

/* Returns the index of a running individual case or SIZE_MAX. */
size_t wsap_pytest_active_case(const struct wsap_pytest *run);

/* Returns the worker output descriptor or -1 when no stream is open. */
int wsap_pytest_fd(const struct wsap_pytest *run);

/* Returns true while input or exit still needs polling without a read event. */
bool wsap_pytest_needs_poll(const struct wsap_pytest *run);

/* Makes bounded progress without blocking and reports visible changes. */
bool wsap_pytest_poll(struct wsap_pytest *run);

/* Stops an active worker and retains its completed results. Accepts NULL. */
void wsap_pytest_cancel(struct wsap_pytest *run);

/* Cancels the worker and frees its results. Accepts NULL. */
void wsap_pytest_free(struct wsap_pytest *run);

#endif
