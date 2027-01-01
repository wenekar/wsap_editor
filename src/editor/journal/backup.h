#ifndef EDITOR_JOURNAL_BACKUP_H
#define EDITOR_JOURNAL_BACKUP_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct editor_text;
struct editor_backup;

/* Retains the immutable original buffer and writes a private file beside
 * the journal. Returns NULL if it could not start. Finish before releasing
 * the journal lock. The worker never accesses the document or text tree. */
struct editor_backup *editor_backup_start(const char *journal, struct editor_text *text);
/* Reports a failed write. NULL and an unfinished backup return false. */
bool editor_backup_failed(const struct editor_backup *backup);
/* Waits for the copy to finish and releases its resources. Cancel stops it at
 * the next block and removes its file. NULL is allowed. */
void editor_backup_finish(struct editor_backup *backup, bool cancel);
/* Removes a completed or interrupted backup after claiming its journal. */
void editor_backup_remove(const char *journal);
/* Returns owned original bytes and their verified hash. Returns NULL for
 * missing, incomplete or corrupt data. */
char *editor_backup_read(const char *journal, size_t length, uint64_t *hash);

#endif
