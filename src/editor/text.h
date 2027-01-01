#ifndef EDITOR_TEXT_H
#define EDITOR_TEXT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* An editable piece tree or an immutable snapshot with per-block line counts. */
struct editor_text;
struct editor_largefile;

/* One replacement in byte coordinates. The old and new ranges both start at
 * start. removed_tail counts the removed bytes after the last removed LF, or
 * the entire removal if it contained no LF. */
struct editor_text_change {
    uint64_t start;
    uint64_t old_end;
    uint64_t new_end;
    uint64_t removed_tail;
};

/* The line ending that a text uses. */
enum editor_line_ending {
    EDITOR_LINE_LF = 0,
    EDITOR_LINE_CRLF,
};

/* One line of the line index. The offsets count bytes from the text start. */
struct editor_line {
    /* The first byte of the line. */
    uint64_t start;
    /* The byte length of the line, without its terminator. */
    uint64_t length;
    /* The first byte after the terminator. It is the text length for the
     * last line. */
    uint64_t end;
};

/* Creates an empty text. Returns NULL on allocation failure. */
struct editor_text *editor_text_create(void);
/* Releases the text and its backing buffers. Accepts NULL. */
void editor_text_destroy(struct editor_text *text);

/* Replaces all text with `length` bytes from `bytes`. */
bool editor_text_set(struct editor_text *text, const char *bytes, size_t length);

/* Replaces the text without copying. On success the text owns the allocation
 * at bytes and releases it with free(). On failure the caller retains it. */
bool editor_text_take(struct editor_text *text, char *bytes, size_t length);

/* On success takes the snapshot, skips the UTF-8 mark if present, and exposes
 * the remaining bytes as read-only text. On failure the caller owns file. */
bool editor_text_take_snapshot(struct editor_text *text, struct editor_largefile *file,
                               size_t prefix);

/* Returns true when the text uses an immutable large-file snapshot. */
bool editor_text_is_snapshot(const struct editor_text *text);

/* Tests whether a byte run contains only printable ASCII. Reuses the block
 * summaries when bytes belongs to a large-file snapshot. */
bool editor_text_printable_ascii(const struct editor_text *text, const char *bytes, size_t length);

/* Borrows the immutable bytes from the last set or rebase. Edits leave them
 * valid until the next set, rebase, or destruction. The pointer can be NULL
 * for an empty buffer. Snapshots have no piece buffer. The byte count is optional. */
const char *editor_text_original(const struct editor_text *text, size_t *length);

struct editor_text_storage;

/* Keeps the current original bytes alive through edits, rebase and destruction.
 * The caller must release the handle once, on any thread. Returns NULL on
 * allocation failure or without a piece buffer. */
struct editor_text_storage *editor_text_retain_original(struct editor_text *text);
/* Releases a retained original. NULL is allowed. */
void editor_text_release_original(struct editor_text_storage *storage);
/* Reports nonoverlapping runs at both ends still backed by the original.
 * Returns false for immutable snapshots. Both outputs are required. */
bool editor_text_unchanged_ends(const struct editor_text *text, uint64_t *prefix, uint64_t *suffix);

/* Takes ownership of a successful editor_text_dup() of the current text.
 * The caller must not edit the text between the copy and this call. */
void editor_text_rebase(struct editor_text *text, char *copy);

/* Returns the byte length, or zero for NULL. */
uint64_t editor_text_length(const struct editor_text *text);

/* Process-unique identity, stable across edits and reloads. Returns zero
 * for NULL. Use it to associate revisions without retaining a pointer. */
uint64_t editor_text_id(const struct editor_text *text);

/* Identifies the current contents of this text. Rebasing preserves the revision. */
uint64_t editor_text_revision(const struct editor_text *text);

/* Reports a replacement covering edits since revision. Returns false after
 * a reset, for an unchanged revision, or when the edits cannot be combined. */
bool editor_text_change_since(const struct editor_text *text, uint64_t revision,
                              struct editor_text_change *out);

/* Borrows a contiguous run at offset until the next mutation or rebase.
 * Writes its byte count to length. Returns NULL and zero at or past EOF. */
const char *editor_text_span(const struct editor_text *text, uint64_t offset, size_t *length);

/* Borrows a contiguous run containing offset for scans in either direction.
 * Writes its starting byte offset and length. The next mutation or rebase
 * invalidates the pointer. Returns NULL with start = offset and length = 0 at
 * or past the end of the text. */
const char *editor_text_chunk(const struct editor_text *text, uint64_t offset,
                              uint64_t *start, size_t *length);

/* Reads exactly length bytes at offset. Borrows a contiguous span when
 * possible. Otherwise copies into local or a new allocation. Returns NULL
 * for an invalid range or allocation failure. Free *heap after use. The
 * result is valid until the next mutation or rebase and has no terminator. */
const char *editor_text_read(const struct editor_text *text, uint64_t offset,
                             uint64_t length, char *local, size_t capacity, char **heap);

/* The number of line breaks. A CRLF pair is one line break. */
uint64_t editor_text_newline_count(const struct editor_text *text);
/* The number of CRLF pairs. A CRLF pair that a piece boundary splits still
 * counts. */
uint64_t editor_text_crlf_count(const struct editor_text *text);
/* CRLF when the text holds at least one CRLF pair, or LF. */
enum editor_line_ending editor_text_line_ending(const struct editor_text *text);
/* The number of lines. A final line break starts an empty last line. */
uint32_t editor_text_line_count(const struct editor_text *text);

/* Inserts `length` bytes at `offset`. */
bool editor_text_insert(struct editor_text *text, uint64_t offset, const char *bytes, size_t length);
/* Removes `length` bytes at `offset`. */
bool editor_text_delete(struct editor_text *text, uint64_t offset, uint64_t length);
/* Replaces `remove` bytes at `offset` with `length` bytes from `bytes`. */
bool editor_text_replace(struct editor_text *text, uint64_t offset, uint64_t remove,
                         const char *bytes, size_t length);

/* Copies up to `length` bytes of the text from `offset` into `bytes`.
 * Returns the byte count that it copied. */
uint64_t editor_text_copy(const struct editor_text *text, uint64_t offset,
                          uint64_t length, char *bytes);

/* Returns a NUL-terminated copy of the whole text, or NULL on failure. */
char *editor_text_dup(const struct editor_text *text, size_t *length);

/* Reads one line of the line index. Returns false past the last line. */
bool editor_text_line(const struct editor_text *text, uint32_t index,
                      struct editor_line *line);

/* Finds the line and the byte column of `offset`. A column counts bytes from
 * the line start. `line` and `column` are optional. Returns false when the
 * offset is past the end of the text. */
bool editor_text_locate(const struct editor_text *text, uint64_t offset,
                        uint32_t *line, uint64_t *column);

#endif
