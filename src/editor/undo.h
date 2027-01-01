#ifndef EDITOR_UNDO_H
#define EDITOR_UNDO_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "editor/text.h"

struct editor_undo;

/* The text range that an undo or a redo changed. */
struct editor_edit_range {
    /* The first byte offset of the range in the text after the operation. */
    uint64_t offset;
    /* The byte length of the range after the operation. */
    uint64_t length;
};

/* Replaces remove bytes at offset in the original text with length bytes
 * from bytes. The caller retains ownership of the replacement text. */
struct editor_replacement {
    uint64_t offset, remove;
    const char *bytes;
    size_t length;
};

/* How an edit joins the undo history. */
enum editor_edit_kind {
    /* Text typed at the caret. Adjacent typing joins one undo group. */
    EDITOR_EDIT_TYPING = 0,
    /* One step of a delete run. Adjacent steps join one undo group. */
    EDITOR_EDIT_DELETE,
    /* A command. It starts a new undo group. */
    EDITOR_EDIT_COMMAND,
};

struct editor_undo *editor_undo_create(void);
void editor_undo_destroy(struct editor_undo *undo);
void editor_undo_clear(struct editor_undo *undo);

/* Replaces `remove` bytes at `offset` with `insert_length` bytes from `insert`
 * and records the edit in the history. The caller keeps the arguments valid
 * during the call only. */
bool editor_undo_replace(struct editor_undo *undo, struct editor_text *text,
                         enum editor_edit_kind kind, uint64_t offset,
                         uint64_t remove, const char *insert,
                         size_t insert_length);

/* Applies nonoverlapping edits in ascending original byte order as one undo
 * step. Insertions at the same offset appear in the supplied order. Rejects
 * invalid and overlapping ranges before modifying the text or undo history. */
bool editor_undo_replace_many(struct editor_undo *undo, struct editor_text *text,
                             const struct editor_replacement *items, size_t count);

/* Reverses the last group. `range` is optional: it reports the text range that
 * the operation changed. */
bool editor_undo_undo(struct editor_undo *undo, struct editor_text *text,
                      struct editor_edit_range *range);
/* Applies the next redo group. `range` is optional, as for the undo. */
bool editor_undo_redo(struct editor_undo *undo, struct editor_text *text,
                      struct editor_edit_range *range);
/* Reads the changes that the last undo, or the last redo, made to the text. Each
 * has its offset in the text that the change before it left. Returns false after
 * the last one. Call it before another edit. */
struct editor_undo_change {
    uint64_t offset, remove, insert;
    /* The inserted bytes remain valid until the next history change. */
    const char *bytes;
};
bool editor_undo_applied(const struct editor_undo *undo, bool redo, size_t index,
                         struct editor_undo_change *change);
/* Ends the current undo group. The next edit starts a new group. */
void editor_undo_break(struct editor_undo *undo);
/* Ends the current undo group and returns a mark for editor_undo_join. */
size_t editor_undo_mark(struct editor_undo *undo);
/* Joins the edits since mark into one undo step, whatever their kind. Leaves
 * them alone if an undo is between them, and keeps a saved state apart. */
void editor_undo_join(struct editor_undo *undo, size_t mark);
bool editor_undo_can_undo(const struct editor_undo *undo);
bool editor_undo_can_redo(const struct editor_undo *undo);

/* Records that the text now matches the file. */
void editor_undo_mark_saved(struct editor_undo *undo);
/* Records that the text differs from the file. */
void editor_undo_mark_modified(struct editor_undo *undo);
bool editor_undo_modified(const struct editor_undo *undo);

/* Metadata snapshot for one node in the branching undo history tree. */
struct editor_undo_node_info {
    uint32_t id;
    int32_t parent_id;
    uint32_t depth;
    uint32_t child_count;
    bool on_active_path;
    bool is_current;
    uint64_t timestamp_ms;
    char label[64];
};

/* Returns the total number of nodes in the undo tree, including root node 0.
 * Returns 0 when undo is NULL. */
size_t editor_undo_node_count(const struct editor_undo *undo);

/* Returns the ID of the active node matching the current text, or 0 when undo is NULL. */
uint32_t editor_undo_current_node(const struct editor_undo *undo);

/* Populates *out with metadata for node_id. Returns false when undo or out is NULL or
 * node_id is out of range. */
bool editor_undo_get_node(const struct editor_undo *undo, uint32_t node_id,
                          struct editor_undo_node_info *out);

/* Moves text and the active cursor in undo from the current node to target_id along the
 * lowest common ancestor path, updating active-branch links along the destination leg.
 * Writes the last changed range to *range when non-NULL. Returns false on invalid
 * arguments, out-of-range target_id, allocation failure, or text mutation failure. */
bool editor_undo_jump_to(struct editor_undo *undo, struct editor_text *text,
                         uint32_t target_id, struct editor_edit_range *range);

#endif
