#ifndef EDITOR_FILE_H
#define EDITOR_FILE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* The state of a file on disk, as `stat` reports it. */
struct editor_file_state {
    /* A regular file was present. */
    bool present;
    uint64_t device;
    uint64_t inode;
    uint64_t size;
    int64_t mtime_ns;
};

enum editor_file_result {
    EDITOR_FILE_UNCHANGED = 0,
    EDITOR_FILE_CHANGED,
    EDITOR_FILE_MISSING,
};

/* Reads the whole file. Returns a NUL-terminated buffer, or NULL with errno
 * set. `length` is optional. */
char *editor_file_read(const char *path, size_t *length);

/* Also captures the opened file's state. With a non-NULL state, fails with
 * EAGAIN if the file changes during the read. */
char *editor_file_read_state(const char *path, size_t *length, struct editor_file_state *state);

/* Reads a complete file like editor_file_read_state. Returns NULL with
 * EFBIG before allocating the buffer if the open file exceeds limit bytes. */
char *editor_file_read_limited(const char *path, size_t limit, size_t *length,
                               struct editor_file_state *state);

/* Fingerprints the directory entry for a confirmation prompt, including
 * its change time. A symbolic link describes the link itself. Returns false
 * with errno set for missing entries, directories or unsupported file types. */
bool editor_file_entry_stamp(const char *path, uint64_t *stamp);

/* Reads the state of the file. Returns false with errno set when the file is
 * missing or is not a regular file. */
bool editor_file_state_get(const char *path, struct editor_file_state *state);

/* Compares presence, identity, size, and modification time. */
bool editor_file_state_equal(const struct editor_file_state *a,
                             const struct editor_file_state *b);

/* Compares the file to a recorded state. */
enum editor_file_result editor_file_check(const struct editor_file_state *state,
                                          const char *path);

/* Saves in place and flushes the file. Existing readable files receive only
 * changed ranges. Preserves links and inode metadata. A failed write may leave
 * partial changes. On success, state receives the new file state if non-NULL. */
bool editor_file_save(const char *path, const char *bytes, size_t length,
                      struct editor_file_state *state);

/* Checks the opened file against expected before writing. Returns false
 * with ESTALE on conflict. NULL skips the check for an explicit Save As. */
bool editor_file_save_checked(const char *path, const char *bytes, size_t length,
                              const struct editor_file_state *expected,
                              struct editor_file_state *state);

/* Hashes the bytes. The journal uses the hash to identify the base text. */
uint64_t editor_file_hash(const char *bytes, size_t length);
/* Extends a prior editor_file_hash over the next contiguous bytes. */
uint64_t editor_file_hash_extend(uint64_t hash, const char *bytes, size_t length);

#endif
