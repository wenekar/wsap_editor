#ifndef EDITOR_DOCUMENT_H
#define EDITOR_DOCUMENT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "editor/encoding.h"
#include "editor/journal.h"
#include "editor/text.h"
#include "editor/undo.h"

struct editor_document;
struct wsap_snippets;

struct editor_document *editor_document_create(void);
/* Copies the contents of an in-memory view into a clean, pathless document
 * with no undo history. The caller retains the original buffer. */
struct editor_document *editor_document_create_snapshot(const char *text, size_t length);
void editor_document_destroy(struct editor_document *document);

/* While set, edits, undo, and redo fail and leave the text as it is. */
void editor_document_set_read_only(struct editor_document *document, bool read_only);
bool editor_document_read_only(const struct editor_document *document);

/* True for read-only files above EDITOR_LARGEFILE_THRESHOLD. */
bool editor_document_large_file(const struct editor_document *document);
/* Converts a large-file snapshot into editable text without reading the file
 * again. On allocation failure the snapshot remains open and unchanged. */
bool editor_document_enable_editing(struct editor_document *document);

/* Loads the file at `path`. A missing file gives an empty document. A NULL
 * path gives a new empty document with no file. Files above the large-file
 * threshold open read-only until the user enables editing. */
bool editor_document_open(struct editor_document *document, const char *path);
/* Reloads an existing file. On failure, including deletion, keeps the buffer. */
bool editor_document_reload(struct editor_document *document);
/* Follows a file move without reloading text or clearing undo history. The
 * next save still checks the disk version seen before the move. Returns
 * false without changing the binding if the new path cannot be copied. */
bool editor_document_moved(struct editor_document *document, const char *new_path);

const char *editor_document_path(const struct editor_document *document);
/* Returns a counter that changes on edits, undo, redo, load, restore, and
 * changes to the encoding or byte order mark. */
uint64_t editor_document_revision(const struct editor_document *document);
const struct editor_text *editor_document_text(const struct editor_document *document);

/* Binds `snippets` as the active snippet state of the document. Passing NULL
 * unbinds it. Each text edit shifts the tabstop ranges, and an undo, a redo,
 * a load, and a restore clear the state. The caller must unbind `snippets`
 * before it frees the state. */
void editor_document_set_snippets(struct editor_document *document,
                                  struct wsap_snippets *snippets);

/* Byte offsets that stay at the same text while edits, undos, and redos move
 * it. The first `stay` offsets remain before text inserted at them, the others
 * move after it. A load can leave an offset beyond the end of the text. */
struct editor_marks {
    uint64_t *offsets; /* Borrowed. */
    size_t count;
    size_t stay;
    struct editor_document *document; /* Owned by editor_document_track. */
    struct editor_marks *next;
};

/* Tracks the borrowed marks in document instead of their current one. NULL
 * stops this, which must happen before marks goes away. The document can go
 * away first. */
void editor_document_track(struct editor_document *document, struct editor_marks *marks);

/* How the file holds the text. The document text stays UTF-8, and a save
 * converts it back. A load sets it from the byte order mark or the bytes. */
struct editor_encoding_info editor_document_encoding(const struct editor_document *document);
/* Sets the encoding for the next save. Ignores unknown encodings and
 * suppresses the byte order mark for single-byte encodings. */
void editor_document_set_encoding(struct editor_document *document,
                                 struct editor_encoding_info encoding);

/* Replaces `remove` bytes at `offset` with `insert_length` bytes from
 * `insert`. */
bool editor_document_replace(struct editor_document *document, uint64_t offset,
                             uint64_t remove, const char *insert,
                             size_t insert_length);
bool editor_document_insert(struct editor_document *document, uint64_t offset,
                            const char *bytes, size_t length);
/* Applies nonoverlapping edits in ascending original byte order, recording
 * one revision and undo step. The caller retains the input buffers. */
bool editor_document_replace_many(struct editor_document *document,
                                 const struct editor_replacement *items, size_t count);
bool editor_document_delete(struct editor_document *document, uint64_t offset,
                            uint64_t length);

/* Ends the current undo group. Call it before a command that is not typing. */
void editor_document_break_undo(struct editor_document *document);
/* Ends the current undo group and returns a mark for editor_document_join_undo,
 * which makes the edits since then one undo step. */
size_t editor_document_mark_undo(struct editor_document *document);
void editor_document_join_undo(struct editor_document *document, size_t mark);
bool editor_document_undo(struct editor_document *document,
                          struct editor_edit_range *range);
bool editor_document_redo(struct editor_document *document,
                          struct editor_edit_range *range);
bool editor_document_can_undo(const struct editor_document *document);
bool editor_document_can_redo(const struct editor_document *document);
/* Returns true when the text, encoding, or byte order mark differs from
 * the last load or successful save. */
bool editor_document_modified(const struct editor_document *document);

/* True when the load could not keep every byte of the file. The text holds
 * U+FFFD in place of the bytes that it lost, so a save would change those
 * bytes. A save then fails with EILSEQ and writes nothing. */
bool editor_document_lossy(const struct editor_document *document);
/* True when the file starts with a UTF-8 byte order mark, but the bytes after
 * it are not UTF-8. The load then used a single-byte encoding, and the mark
 * is three characters of the text. A UTF-8 save re-encodes every non-ASCII
 * byte of the file, the mark too. */
bool editor_document_mark_ignored(const struct editor_document *document);
/* Clears the lossy flag. Call it when the user accepts the loss. The next
 * save then writes U+FFFD in the file encoding. */
void editor_document_accept_loss(struct editor_document *document);

/* Writes the text in place and flushes the file. A save fails with EILSEQ
 * before writing when the document is lossy or the file encoding cannot
 * hold a character. Returns false with ESTALE if the file changed on disk
 * since the last load or save. An I/O failure can leave a partial write. */
bool editor_document_save(struct editor_document *document);
/* Writes over the disk version the user approved. A subsequent change
 * causes another ESTALE instead of overwriting that newer version. */
bool editor_document_save_confirmed(struct editor_document *document,
                                    const struct editor_file_state *confirmed);
/* Writes the text to path, replacing any existing file without a version
 * check. Only a successful write changes the document path and saved state. */
bool editor_document_save_as(struct editor_document *document,
                             const char *path);
/* Saves at path if its disk version matches expected. An absent version
 * requires a new file. A mismatch sets errno to ESTALE and preserves the
 * document path and saved state. */
bool editor_document_save_as_checked(struct editor_document *document,
                                     const char *path,
                                     const struct editor_file_state *expected);
/* True when the file changed on disk since the last load or save. */
bool editor_document_disk_changed(const struct editor_document *document);

/* Writes a recovery journal for the document. The journal keeps the file until
 * `editor_document_journal_commit` removes it. */
bool editor_document_journal_attach(struct editor_document *document,
                                    const char *path);
/* Starts a private draft at a unique name derived from pattern, which must
 * end in XXXXXX. Replaces an earlier draft only after the checkpoint succeeds.
 * Saving or reloading removes the draft. */
bool editor_document_start_draft(struct editor_document *document, const char *pattern);
/* True while a private recovery draft is attached. */
bool editor_document_has_draft(const struct editor_document *document);
/* Closes the journal. Its file stays for the next start. */
void editor_document_journal_detach(struct editor_document *document);
/* Closes the journal and removes its file. */
void editor_document_journal_commit(struct editor_document *document);
/* Appends a selection to the attached journal. Returns false without one. */
bool editor_document_journal_cursor(struct editor_document *document,
                                    uint64_t caret, uint64_t anchor);
/* False when the journal stopped writing because of an error. */
bool editor_document_journal_ok(const struct editor_document *document);

/* Adopts the text of a successful replay and its path unless detached.
 * On failure the caller retains ownership. Always destroy the replay result. */
bool editor_document_take_recovery(struct editor_document *document,
                                   struct editor_recovery *recovery);
/* Restores the document from a journal. `caret` and `anchor` are optional.
 * The result is `EDITOR_JOURNAL_OK` when the document holds the text. */
enum editor_journal_result editor_document_restore(struct editor_document *document,
                                                   const char *path,
                                                   uint64_t *caret,
                                                   uint64_t *anchor);

#endif
