#ifndef EDITOR_JOURNAL_H
#define EDITOR_JOURNAL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "editor/encoding.h"
#include "editor/file.h"

/* The state that a recovery journal starts from. */
struct editor_session {
    /* The document file, or NULL for an untitled document. */
    char *path;
    /* The state of the file when the session started. */
    struct editor_file_state base;
    /* The hash of the bytes of the base file. Only a match can restore in place. */
    uint64_t base_hash;
};

struct editor_journal;
struct editor_text;

/* Creates the journal and writes the session record. */
struct editor_journal *editor_journal_create(const char *path,
                                             const struct editor_session *session);
/* Creates an exclusively held draft with a complete UTF-8 checkpoint.
 * Replaces the final six Xs of pattern with a unique name. The caller owns
 * the buffer and may release it after the call. Returns NULL on failure. */
struct editor_journal *editor_journal_draft(char *pattern, const struct editor_session *session,
                                            const char *text, size_t length,
                                            struct editor_encoding_info encoding);
/* Records the changed range now and copies the original UTF-8 text on a worker.
 * Set plain when the original is byte-for-byte the disk file and its hash
 * has not been computed. Otherwise provide the encoded hash in session.
 * Text may change or be destroyed on return. Until the copy completes, replay
 * requires the unchanged disk file. */
struct editor_journal *editor_journal_delta_draft(char *pattern, const struct editor_session *session,
                                                  struct editor_text *text,
                                                  struct editor_encoding_info encoding, bool plain);
/* Reports a failed background copy, if one was started. */
bool editor_journal_backup_failed(const struct editor_journal *journal);
/* Takes exclusive ownership of an existing draft without truncating it.
 * Returns NULL if it is in use or cannot be opened. Release with destroy. */
struct editor_journal *editor_journal_claim(const char *path);
/* Records a new encoding for the next save. */
bool editor_journal_encoding(struct editor_journal *journal, struct editor_encoding_info encoding);
/* Appends one edit record: `remove` bytes at `offset` became `insert`.
 * `insert` can be NULL when `insert_length` is 0, as for a delete. */
bool editor_journal_edit(struct editor_journal *journal, uint64_t offset,
                         uint64_t remove, const char *insert,
                         size_t insert_length);
/* Appends the cursor position. */
bool editor_journal_cursor(struct editor_journal *journal, uint64_t caret,
                           uint64_t anchor);
/* Flushes the records to disk. A process crash keeps them without this call. */
bool editor_journal_sync(struct editor_journal *journal);
/* Closes the journal. The file stays on disk unless `remove` is true. */
void editor_journal_destroy(struct editor_journal *journal, bool remove);

enum editor_journal_result {
    EDITOR_JOURNAL_OK = 0,
    /* No journal, or no complete session record. */
    EDITOR_JOURNAL_NONE,
    /* The file that the session recorded is gone. */
    EDITOR_JOURNAL_BASE_MISSING,
    /* The file that the session recorded changed. */
    EDITOR_JOURNAL_BASE_CHANGED,
    /* A memory or a system call failed. */
    EDITOR_JOURNAL_ERROR,
};

struct editor_recovery {
    /* The document file, or NULL for an untitled document. */
    char *path;
    struct editor_file_state base;
    /* The hash of the bytes of the base file. */
    uint64_t base_hash;
    /* The hash of the base text after decode. A document compares the
     * recovered text with it, so a byte order mark or an encoding change does
     * not look like an edit. */
    uint64_t base_text_hash;
    /* The byte length of the base text after decode. */
    size_t base_length;
    uint64_t caret;
    uint64_t anchor;
    /* The original file encoding and the intended encoding for the next save. */
    struct editor_encoding_info saved_encoding;
    struct editor_encoding_info encoding;
    /* The draft includes a complete checkpoint, independent of the disk file. */
    bool checkpoint;
    /* The path no longer matches. Restore as an untitled copy. */
    bool detached;
    /* The decode of the base file lost bytes. */
    bool lossy;
    /* The base file starts with a UTF-8 mark, but it is not UTF-8. */
    bool mark_ignored;
    /* The recovered text. It is NUL terminated. */
    char *text;
    size_t length;
    /* The number of edit records that it applied. */
    uint32_t edits;
    /* The last record was incomplete or corrupt. The text holds the complete
     * records before it. */
    bool truncated;
};

/* Replays through the last complete record. Check truncated on success.
 * Always release the result with editor_recovery_destroy. */
enum editor_journal_result editor_journal_replay(const char *path,
                                                 struct editor_recovery *recovery);
/* Releases owned text and path storage and clears the result. */
void editor_recovery_destroy(struct editor_recovery *recovery);

#endif
