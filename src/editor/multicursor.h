#ifndef EDITOR_MULTICURSOR_H
#define EDITOR_MULTICURSOR_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "editor/annotations.h"
#include "editor/document.h"
#include "editor/edit.h"

/* Maximum number of cursor snapshots retained in the selection history ring. */
#define WSAP_CURSOR_HISTORY_CAP 64

/* Maximum number of killed text entries retained in the kill ring. */
#define WSAP_KILL_RING_CAP 32

/* A single caret or selection range expressed as UTF-8 byte offsets. */
struct wsap_cursor {
    /* Byte offset of the stationary end of a selection. */
    uint64_t anchor;
    /* Byte offset of the moving caret end of a selection. */
    uint64_t head;
    /* Target display column retained across vertical movement commands. */
    uint64_t preferred_col;
    /* True when preferred_col holds an active vertical column target. */
    bool has_preferred_col;
};

/* Space that an annotation takes up inside a line, measured in display columns. */
struct wsap_line_gap {
    uint64_t byte_col;
    float columns;
    /* A caret at byte_col stands behind the gap instead of before it. */
    bool caret_after;
};

/* Largest number of gaps that one line reports. */
#define WSAP_LINE_GAPS_MAX 16u

/* Reports the gaps of a line. Without read, lines have no gaps. */
struct wsap_line_gaps {
    /* Writes the gaps ordered by byte column and returns their number. */
    size_t (*read)(const void *data, uint32_t line, struct wsap_line_gap out[WSAP_LINE_GAPS_MAX]);
    const void *data;
};

/* Returns the display column where a caret at offset appears, including gaps. */
uint64_t wsap_visible_column(const struct wsap_line_gaps *gaps, const struct editor_text *text,
                             uint64_t offset);

/* Returns the offset in line where a caret appears at a display column. A column
 * inside a tab gives the tab, a column inside a gap gives the closest position next
 * to the gap, and a column past the end of the line gives the end of the line. */
uint64_t wsap_offset_at_visible_column(const struct wsap_line_gaps *gaps, const struct editor_text *text,
                                       uint32_t line, uint64_t column);

/* Saved cursor array state stored inside the selection history ring. */
struct wsap_cursor_snapshot {
    struct wsap_cursor *items;
    size_t count;
    size_t primary;
};

/* Sorted, non-overlapping set of one or more cursors with selection history. */
struct wsap_cursors {
    struct wsap_cursor *items;
    size_t count;
    size_t capacity;
    size_t primary;
    struct wsap_cursor_snapshot history[WSAP_CURSOR_HISTORY_CAP];
    size_t history_start;
    size_t history_count;
    size_t history_pos;
    /* Set by a view that draws annotations inside its lines. Vertical movement
     * then keeps the column that the user sees. */
    struct wsap_line_gaps gaps;
    /* Borrowed from a view that collapses sections. Moves pass over their hidden
     * lines, and edits of whole lines take a section as one line. Can be NULL. */
    struct editor_folds *folds;
};

/* Circular buffer storing text removed by line-end kill commands. */
struct wsap_kill_ring {
    char *entries[WSAP_KILL_RING_CAP];
    size_t lengths[WSAP_KILL_RING_CAP];
    size_t head;
    size_t count;
};

/* A single breakpoint entry bound to a zero-based line index. */
struct wsap_breakpoint {
    uint32_t line;
    bool enabled;
    char log_message[256];
    char condition[256];
};

/* Sorted collection of breakpoints for a single document. */
struct wsap_breakpoints {
    struct wsap_breakpoint *items;
    size_t count;
    size_t capacity;
    uint64_t generation;
};

/* Classification of an inline inlay hint annotation. */
enum wsap_inlay_kind {
    WSAP_INLAY_TYPE = 0,
    WSAP_INLAY_PARAMETER,
    WSAP_INLAY_OTHER,
};

/* An inline annotation rendered at a line and UTF-8 byte column. */
struct wsap_inlay_hint {
    uint32_t line;
    uint32_t byte_col;
    uint8_t kind;
    char label[128];
};

/* Collection of inline inlay hints for a single document. */
struct wsap_inlay_hints {
    struct wsap_inlay_hint *items;
    size_t count;
    size_t capacity;
    uint64_t generation;
    /* Two offsets per hint: the hint, and the far end of the word it belongs to. */
    struct editor_marks marks;
    size_t marks_capacity;
    uint64_t text_revision;
};

/* Change category for a version-control diff hunk. */
enum wsap_diff_kind {
    WSAP_DIFF_ADDED = 0,
    WSAP_DIFF_MODIFIED,
    WSAP_DIFF_DELETED,
};

/* Contiguous line range annotated with a version-control change category. */
struct wsap_diff_hunk {
    uint32_t start_line;
    uint32_t count;
    uint8_t kind;
};

/* Sorted collection of version-control diff hunks for a single document. */
struct wsap_diff_hunks {
    struct wsap_diff_hunk *items;
    size_t count;
    size_t capacity;
    uint64_t generation;
};

/* Cached blame metadata for a single zero-based line index. */
struct wsap_blame_line {
    uint32_t line;
    char author[64];
    char hash[16];
    char summary[160];
    int64_t timestamp;
};

/* Sorted cache of per-line blame entries for a single document. */
struct wsap_blame_info {
    struct wsap_blame_line *items;
    size_t count;
    size_t capacity;
};

/* A byte range representing one snippet tabstop placeholder. */
struct wsap_tabstop {
    uint64_t start;
    uint64_t end;
    uint32_t index;
};

/* Active snippet tabstop state updated as edits shift byte offsets. */
struct wsap_snippets {
    struct wsap_tabstop *items;
    size_t count;
    size_t capacity;
    size_t current;
    bool active;
};

/* One visual segment produced when soft-wrapping a single UTF-8 line. */
struct wsap_wrap_seg {
    /* Starting byte offset within the input line. */
    uint32_t byte_start;
    /* Byte length of the segment. */
    uint32_t byte_len;
    /* Starting display column within the unwrapped line. */
    uint32_t col_start;
    /* Display column width of the segment. */
    uint32_t col_len;
};

/* --- Cursor lifecycle and normalization --- */

/* Initializes cursors with a single caret at byte offset 0. Returns false on
 * allocation failure. */
bool wsap_cursors_init(struct wsap_cursors *cursors);

/* Releases all allocations owned by cursors, including history snapshots. */
void wsap_cursors_free(struct wsap_cursors *cursors);

/* Resets cursors to a single caret at byte offset 0 without freeing capacity
 * or history snapshots. */
void wsap_cursors_clear(struct wsap_cursors *cursors);

/* Replaces all cursors with a single cursor spanning anchor to head. */
void wsap_cursors_set(struct wsap_cursors *cursors, uint64_t anchor,
                      uint64_t head);

/* Place one caret before each line terminator between the two inclusive
 * offsets. The line containing head keeps the primary caret. */
bool wsap_cursors_set_line_ends(struct wsap_cursors *cursors, const struct editor_document *doc,
                                uint64_t anchor, uint64_t head);

/* Appends cursor, marks it primary, and normalizes the cursor set against doc
 * when doc is non-NULL. Returns false on allocation failure. */
bool wsap_cursors_add(struct wsap_cursors *cursors, struct wsap_cursor cursor,
                      const struct editor_document *doc);

/* Clamps cursors to document length and UTF-8 code-point boundaries, sorts
 * them, merges overlapping ranges or duplicate carets, and preserves at least
 * one cursor. Pass NULL for doc to skip length clamping and UTF-8 alignment. */
void wsap_cursors_normalize(struct wsap_cursors *cursors,
                            const struct editor_document *doc);

/* Returns the smaller byte offset of cursor. */
uint64_t wsap_cursor_start(struct wsap_cursor cursor);

/* Returns the larger byte offset of cursor. */
uint64_t wsap_cursor_end(struct wsap_cursor cursor);

/* Writes the inclusive zero-based lines touched by cursor. An exclusive end
 * at the start of a line omits that line. Returns false for invalid offsets. */
bool wsap_cursor_line_range(const struct editor_text *text, struct wsap_cursor cursor,
                            uint32_t *first, uint32_t *last);

/* Returns true when anchor equals head. */
bool wsap_cursor_empty(struct wsap_cursor cursor);

/* Returns a mutable pointer to the primary cursor. Caller must keep cursors
 * initialized and non-empty. */
struct wsap_cursor *wsap_cursors_primary(struct wsap_cursors *cursors);

/* Returns a read-only pointer to the primary cursor. Caller must keep cursors
 * initialized and non-empty. */
const struct wsap_cursor *wsap_cursors_primary_const(
    const struct wsap_cursors *cursors);

/* --- Selection undo/redo history --- */

/* Copies the current cursor state into the selection history ring, discarding
 * any redo entries ahead of the current position. Skips pushing if the current
 * state matches the entry at the current position. Returns false on allocation
 * failure. */
bool wsap_cursors_snapshot_push(struct wsap_cursors *cursors);

/* Restores the previous cursor snapshot from the selection history ring and
 * normalizes against doc when non-NULL. If the live state differs from the
 * current snapshot, saves the live state as a redo entry before stepping back.
 * Returns false if no earlier snapshot exists or allocation fails. */
bool wsap_cursors_undo(struct wsap_cursors *cursors,
                       const struct editor_document *doc);

/* Restores the next cursor snapshot from the selection history ring and
 * normalizes against doc when non-NULL. Returns false if no redo snapshot
 * exists or allocation fails. */
bool wsap_cursors_redo(struct wsap_cursors *cursors,
                       const struct editor_document *doc);

/* --- Cursor movement and selection --- */

/* Moves every cursor left by one UTF-8 code point. When extend is false and a
 * cursor has a non-empty selection, collapses it to its start offset. */
void wsap_cursors_move_left(struct wsap_cursors *cursors,
                            const struct editor_document *doc, bool extend);

/* Moves every cursor right by one UTF-8 code point. When extend is false and a
 * cursor has a non-empty selection, collapses it to its end offset. */
void wsap_cursors_move_right(struct wsap_cursors *cursors,
                             const struct editor_document *doc, bool extend);

/* Moves every cursor up by one line using each cursor's preferred display
 * column. When extend is true, anchors remain fixed. */
void wsap_cursors_move_up(struct wsap_cursors *cursors,
                          const struct editor_document *doc, bool extend);

/* Moves every cursor down by one line using each cursor's preferred display
 * column. When extend is true, anchors remain fixed. */
void wsap_cursors_move_down(struct wsap_cursors *cursors,
                            const struct editor_document *doc, bool extend);

/* Toggles every cursor between the first non-whitespace byte of its line and
 * column 0. When extend is true, anchors remain fixed. */
void wsap_cursors_move_line_start(struct wsap_cursors *cursors,
                                  const struct editor_document *doc,
                                  bool extend);

/* Moves every cursor to column 0 of its line. When extend is true, anchors
 * remain fixed. */
void wsap_cursors_move_line_start_hard(struct wsap_cursors *cursors,
                                       const struct editor_document *doc,
                                       bool extend);

/* Moves every cursor to the end of its line before the line terminator. When
 * extend is true, anchors remain fixed. */
void wsap_cursors_move_line_end(struct wsap_cursors *cursors,
                                const struct editor_document *doc,
                                bool extend);

/* Moves every cursor to byte offset 0. When extend is true, anchors remain
 * fixed. */
void wsap_cursors_move_doc_start(struct wsap_cursors *cursors,
                                 const struct editor_document *doc,
                                 bool extend);

/* Moves every cursor to the end of the document. When extend is true, anchors
 * remain fixed. */
void wsap_cursors_move_doc_end(struct wsap_cursors *cursors,
                               const struct editor_document *doc, bool extend);

/* Moves every cursor to the start of the previous paragraph separated by blank
 * lines. When extend is true, anchors remain fixed. */
void wsap_cursors_move_paragraph_prev(struct wsap_cursors *cursors,
                                      const struct editor_document *doc,
                                      bool extend);

/* Moves every cursor to the start of the next paragraph separated by blank
 * lines. When extend is true, anchors remain fixed. */
void wsap_cursors_move_paragraph_next(struct wsap_cursors *cursors,
                                      const struct editor_document *doc,
                                      bool extend);

/* Moves every cursor up by page_lines lines using preferred display columns.
 * Treats page_lines == 0 as 1. When extend is true, anchors remain fixed. */
void wsap_cursors_move_page_up(struct wsap_cursors *cursors,
                               const struct editor_document *doc,
                               uint32_t page_lines, bool extend);

/* Moves every cursor down by page_lines lines using preferred display columns.
 * Treats page_lines == 0 as 1. When extend is true, anchors remain fixed. */
void wsap_cursors_move_page_down(struct wsap_cursors *cursors,
                                 const struct editor_document *doc,
                                 uint32_t page_lines, bool extend);

/* Moves every cursor to the start of the previous word. */
void wsap_cursors_move_word_prev_start(struct wsap_cursors *cursors,
                                       const struct editor_document *doc,
                                       bool extend);

/* Moves every cursor to the end of the previous word. */
void wsap_cursors_move_word_prev_end(struct wsap_cursors *cursors,
                                     const struct editor_document *doc,
                                     bool extend);

/* Moves every cursor to the start of the next word. */
void wsap_cursors_move_word_next_start(struct wsap_cursors *cursors,
                                       const struct editor_document *doc,
                                       bool extend);

/* Moves every cursor to the end of the next word. */
void wsap_cursors_move_word_next_end(struct wsap_cursors *cursors,
                                     const struct editor_document *doc,
                                     bool extend);

/* Moves every cursor to the start of the previous camelCase or snake_case
 * subword. */
void wsap_cursors_move_subword_prev_start(struct wsap_cursors *cursors,
                                          const struct editor_document *doc,
                                          bool extend);

/* Moves every cursor to the end of the previous camelCase or snake_case
 * subword. */
void wsap_cursors_move_subword_prev_end(struct wsap_cursors *cursors,
                                        const struct editor_document *doc,
                                        bool extend);

/* Moves every cursor to the start of the next camelCase or snake_case
 * subword. */
void wsap_cursors_move_subword_next_start(struct wsap_cursors *cursors,
                                          const struct editor_document *doc,
                                          bool extend);

/* Moves every cursor to the end of the next camelCase or snake_case
 * subword. */
void wsap_cursors_move_subword_next_end(struct wsap_cursors *cursors,
                                        const struct editor_document *doc,
                                        bool extend);

/* Moves each cursor to its matching bracket when head sits on (), [], or {},
 * or outward to the enclosing opening bracket when head is inside a pair.
 * Skips brackets inside quoted strings and line or block comments. When extend
 * is true, anchors remain fixed. */
void wsap_cursors_move_enclosing_bracket(struct wsap_cursors *cursors,
                                         const struct editor_document *doc,
                                         bool extend);

/* Adds a cursor one line above the topmost cursor, preserving its preferred
 * column. Returns false if the topmost cursor is on line 0 or on allocation
 * failure. */
bool wsap_cursors_add_above(struct wsap_cursors *cursors,
                            const struct editor_document *doc);

/* Adds a cursor one line below the bottommost cursor, preserving its preferred
 * column. Returns false if the bottommost cursor is on the last line or on
 * allocation failure. */
bool wsap_cursors_add_below(struct wsap_cursors *cursors,
                            const struct editor_document *doc);

/* Expands every cursor to cover its full line range, including the trailing
 * line terminator when present. */
void wsap_cursors_select_line(struct wsap_cursors *cursors,
                              const struct editor_document *doc);

/* Replaces all cursors with one selection spanning the entire document. */
void wsap_cursors_select_all(struct wsap_cursors *cursors,
                             const struct editor_document *doc);

/* Removes all cursors except the primary cursor, preserving the primary
 * cursor's anchor and head offsets. */
void wsap_cursors_collapse_to_primary(struct wsap_cursors *cursors);

/* Selects the word under the primary cursor when it is empty, or adds the next
 * occurrence of the primary cursor's selected bytes (wrapping around document
 * end). Returns false when no word or additional match exists. */
bool wsap_cursors_select_next_match(struct wsap_cursors *cursors,
                                    const struct editor_document *doc,
                                    bool case_sensitive);

/* Selects the word under the primary cursor when it is empty, or adds the
 * previous occurrence of the primary cursor's selected bytes (wrapping around
 * document start). Returns false when no word or additional match exists. */
bool wsap_cursors_select_prev_match(struct wsap_cursors *cursors,
                                    const struct editor_document *doc,
                                    bool case_sensitive);

/* Moves the primary selection to the next or previous non-overlapping match,
 * wrapping at document boundaries and preserving the other selections.
 * An empty primary cursor selects the word under it if available. Returns
 * false without changing the selections when the operation fails. */
bool wsap_cursors_skip_match(struct wsap_cursors *cursors,
                             const struct editor_document *doc,
                             bool forward, bool case_sensitive);

/* Selects every non-overlapping occurrence of the primary cursor's selection,
 * or the word under the primary cursor when empty. Returns the number of
 * matched occurrences. */
size_t wsap_cursors_select_all_matches(struct wsap_cursors *cursors,
                                       const struct editor_document *doc,
                                       bool case_sensitive);

/* --- Multi-cursor editing --- */

/* Handle a typed delimiter when at least one cursor has selected text. */
bool wsap_edit_try_wrap(struct wsap_cursors *cursors, struct editor_document *doc,
                        uint32_t typed);

/* Surround sorted, non-overlapping ranges in one undo step. Keep each
 * selection's direction and leave empty carets inside their pair. */
bool wsap_edit_wrap_selections(struct wsap_cursor *items, size_t count,
                               struct editor_document *doc, char open, char close);

/* Clamps each endpoint down to a UTF-8 boundary in the document, replaces
 * each selection with len bytes from utf8, and collapses the cursors after
 * the inserted text. A multi-cursor edit uses one revision and undo step.
 * Pass NULL for utf8 only when len is zero. Returns false on failure and
 * preserves the original cursor set if the document rejects the edit. */
bool wsap_edit_insert(struct wsap_cursors *cursors,
                      struct editor_document *doc, const char *utf8,
                      size_t len);

/* Deletes each cursor's selection, or the preceding UTF-8 code point when
 * empty. Returns false on document edit failure. */
bool wsap_edit_backspace(struct wsap_cursors *cursors,
                         struct editor_document *doc);

/* Deletes each cursor's selection, or the following UTF-8 code point when
 * empty. Returns false on document edit failure. */
bool wsap_edit_delete(struct wsap_cursors *cursors,
                      struct editor_document *doc);

/* Deletes each cursor's selection, or back to the start of the previous word
 * when empty. Returns false on document edit failure. */
bool wsap_edit_delete_word_prev(struct wsap_cursors *cursors,
                                struct editor_document *doc);

/* Deletes each cursor's selection, or forward to the end of the next word
 * when empty. Returns false on document edit failure. */
bool wsap_edit_delete_word_next(struct wsap_cursors *cursors,
                                struct editor_document *doc);

/* Deletes each cursor's selection, or back to the start of the previous
 * subword when empty. Returns false on document edit failure. */
bool wsap_edit_delete_subword_prev(struct wsap_cursors *cursors,
                                   struct editor_document *doc);

/* Deletes each cursor's selection, or forward to the end of the next subword
 * when empty. Returns false on document edit failure. */
bool wsap_edit_delete_subword_next(struct wsap_cursors *cursors,
                                   struct editor_document *doc);

/* Deletes from each cursor's start offset back to column 0 of its line (or
 * deletes the selection if non-empty). Returns false on document edit
 * failure. */
bool wsap_edit_delete_to_line_start(struct wsap_cursors *cursors,
                                    struct editor_document *doc);

/* Deletes from each cursor's start offset forward to the line terminator (or
 * deletes the terminator when already at line end). Returns false on document
 * edit failure. */
bool wsap_edit_delete_to_line_end(struct wsap_cursors *cursors,
                                  struct editor_document *doc);

/* Deletes every unique line touched by any cursor, including line terminators.
 * Returns false on document edit failure. */
bool wsap_edit_delete_line(struct wsap_cursors *cursors,
                           struct editor_document *doc);

enum wsap_newline {
    WSAP_NEWLINE_HERE,  /* Breaks the line at the cursor, and replaces a selection. */
    WSAP_NEWLINE_BELOW, /* Adds a line, whatever the column of the cursor is. */
    WSAP_NEWLINE_ABOVE,
};

/* Starts a new line at each cursor with the indentation that language asks for,
 * and puts the cursor after it. A break between two brackets of a pair moves the
 * closing one to a line of its own. After the last line of a block, such as a
 * return in Python, the indentation is that of the line that starts the block. Every command that starts a line uses this.
 * language can be NULL, which keeps the indentation of the line. Returns false
 * on document edit failure. */
bool wsap_edit_newline(struct wsap_cursors *cursors, struct editor_document *doc,
                       const struct editor_language *language, enum wsap_newline where);

/* The indentation that a line had before wsap_edit_type moved it. Start with
 * zeros, and keep it between calls. */
struct wsap_block_move {
    uint64_t revision;   /* Of the document after the last call. */
    uint64_t line;       /* Where the line starts. */
    size_t length;       /* Zero if no move can be taken back. */
    char indentation[64]; /* Lines with more than this do not move. */
};

/* Inserts typed text at each cursor. A word that ends a block, such as `end` in
 * Lua, moves its line to the level of the line that starts the block. If the
 * next characters make another word of it, such as `endpoint`, the line moves
 * back. Only a single cursor without a selection moves its line. len can be 0,
 * which looks at the text in front of the cursor. Returns false on document
 * edit failure. */
bool wsap_edit_type(struct wsap_cursors *cursors, struct editor_document *doc,
                    const struct editor_language *language, const char *utf8, size_t len,
                    struct wsap_block_move *move);

/* Indents every unique line touched by any cursor by one tab stop (tab_size
 * spaces when soft_tabs is true, or one '\t' otherwise). Treats tab_size == 0
 * as 4. Returns false on document edit failure. */
bool wsap_edit_indent(struct wsap_cursors *cursors,
                      struct editor_document *doc, uint32_t tab_size,
                      bool soft_tabs);

/* Outdents every unique line touched by any cursor by one leading tab or up to
 * tab_size leading spaces. Treats tab_size == 0 as 4. Returns false on
 * document edit failure. */
bool wsap_edit_outdent(struct wsap_cursors *cursors,
                       struct editor_document *doc, uint32_t tab_size,
                       bool soft_tabs);

/* Indents touched lines if any cursor has a non-empty selection; otherwise
 * inserts a '\t' or spaces to the next tab_size stop at each cursor. Treats
 * tab_size == 0 as 4. Returns false on document edit failure. */
bool wsap_edit_tab(struct wsap_cursors *cursors, struct editor_document *doc,
                   uint32_t tab_size, bool soft_tabs);

/* Outdents every unique line touched by any cursor. Treats tab_size == 0 as 4.
 * Returns false on document edit failure. */
bool wsap_edit_backtab(struct wsap_cursors *cursors,
                       struct editor_document *doc, uint32_t tab_size,
                       bool soft_tabs);

/* Swaps each contiguous touched line span with the visible line immediately
 * above it, keeping cursors and folds on the moved text. Returns false on
 * document edit failure. */
bool wsap_edit_move_line_up(struct wsap_cursors *cursors,
                            struct editor_document *doc);

/* Swaps each contiguous touched line span with the visible line immediately
 * below it, keeping cursors and folds on the moved text. Returns false on
 * document edit failure. */
bool wsap_edit_move_line_down(struct wsap_cursors *cursors,
                              struct editor_document *doc);

/* Duplicates each contiguous touched line span immediately above itself.
 * Returns false on document edit failure. */
bool wsap_edit_duplicate_line_up(struct wsap_cursors *cursors,
                                 struct editor_document *doc);

/* Duplicates each contiguous touched line span immediately below itself.
 * Returns false on document edit failure. */
bool wsap_edit_duplicate_line_down(struct wsap_cursors *cursors,
                                   struct editor_document *doc);

/* Joins each cursor's selected lines (or current line and next line when
 * single-line), replacing each removed line break and leading whitespace with
 * a single space when the following line is non-empty. Returns false on
 * document edit failure. */
bool wsap_edit_join_lines(struct wsap_cursors *cursors,
                          struct editor_document *doc);

/* Operations on complete lines. Comparisons use exact bytes. */
enum wsap_line_operation {
    WSAP_LINES_ASCENDING,
    WSAP_LINES_DESCENDING,
    WSAP_LINES_UNIQUE,
};

/* Sorts selected line blocks or retains the first occurrence of each line in
 * its original order. A single caret targets the entire document. Preserves
 * line endings and applies all changes in one undo step. Returns false on
 * invalid input, a read-only document, or allocation or edit failure. */
bool wsap_edit_transform_lines(struct wsap_cursors *cursors, struct editor_document *doc,
                               enum wsap_line_operation op);

/* Rewraps the paragraph or line range touched by each cursor to target_width
 * columns while preserving leading indentation and common line-comment
 * prefixes. Treats target_width == 0 as 80. Returns false on document edit
 * failure. */
bool wsap_edit_rewrap(struct wsap_cursors *cursors,
                      struct editor_document *doc, uint32_t target_width);

/* Swaps the two UTF-8 code points around each empty caret (or the final two
 * code points when the caret sits at line end). Skips non-empty selections
 * and lines shorter than two code points. Returns false on document edit
 * failure. */
bool wsap_edit_transpose(struct wsap_cursors *cursors,
                         struct editor_document *doc);

/* Comments or uncomments every non-blank line touched by any cursor using
 * prefix (for example "//" or "#"). Uncomments only when every non-blank
 * touched line begins with prefix after leading indentation. Returns false if
 * prefix is NULL or empty, or on document edit failure. */
bool wsap_edit_toggle_line_comment(struct wsap_cursors *cursors,
                                   struct editor_document *doc,
                                   const char *prefix);

/* Wraps each cursor's selection (or current line when empty) with open and
 * close tokens, or removes them when the range already starts with open and
 * ends with close. Returns false if open or close is NULL or empty, or on
 * document edit failure. */
bool wsap_edit_toggle_block_comment(struct wsap_cursors *cursors,
                                    struct editor_document *doc,
                                    const char *open, const char *close);

/* --- Kill ring --- */

/* Initializes an empty kill ring. */
void wsap_kill_ring_init(struct wsap_kill_ring *ring);

/* Releases all strings owned by ring. */
void wsap_kill_ring_free(struct wsap_kill_ring *ring);

/* Copies len bytes from utf8 into ring as the newest entry. Ignores empty
 * strings. Returns false on allocation failure. */
bool wsap_kill_ring_push(struct wsap_kill_ring *ring, const char *utf8,
                         size_t len);

/* Borrows the newest entry from ring and writes its byte length to out_len
 * when non-NULL. Returns NULL when ring is empty. */
const char *wsap_kill_ring_top(const struct wsap_kill_ring *ring,
                               size_t *out_len);

/* Borrows the entry at age (0 = newest) from ring and writes its byte length
 * to out_len when non-NULL. Returns NULL if age >= count. */
const char *wsap_kill_ring_get(const struct wsap_kill_ring *ring, size_t age,
                               size_t *out_len);

/* Returns the number of entries stored in ring. */
size_t wsap_kill_ring_count(const struct wsap_kill_ring *ring);

/* Cuts from each cursor to line end (or removes the terminator if already at
 * line end) and pushes the primary cut text into ring. Returns false on
 * document edit or allocation failure. */
bool wsap_edit_cut_to_line_end(struct wsap_cursors *cursors,
                               struct editor_document *doc,
                               struct wsap_kill_ring *ring);

/* Inserts the newest entry of ring at every cursor. Returns false if ring is
 * empty or on document edit failure. */
bool wsap_edit_yank(struct wsap_cursors *cursors, struct editor_document *doc,
                    const struct wsap_kill_ring *ring);

/* --- Breakpoints --- */

/* Initializes an empty breakpoint store. */
void wsap_breakpoints_init(struct wsap_breakpoints *bp);

/* Releases all memory owned by bp. */
void wsap_breakpoints_free(struct wsap_breakpoints *bp);

/* Removes all breakpoints from bp. */
void wsap_breakpoints_clear(struct wsap_breakpoints *bp);

/* Adds an enabled breakpoint on line if absent, or removes the existing one.
 * Returns true if a breakpoint is now present on line. */
bool wsap_breakpoints_toggle(struct wsap_breakpoints *bp, uint32_t line);

/* Sets the enabled flag of the breakpoint on line. Returns false if no
 * breakpoint exists on line. */
bool wsap_breakpoints_set_enabled(struct wsap_breakpoints *bp, uint32_t line,
                                  bool enabled);

/* Sets the log message of the breakpoint on line (NULL clears it), truncating
 * to fit the entry buffer. Returns false if no breakpoint exists on line. */
bool wsap_breakpoints_set_log(struct wsap_breakpoints *bp, uint32_t line,
                              const char *msg);

/* Sets the condition on an existing breakpoint. NULL clears the condition.
 * Returns false if the expression does not fit or the breakpoint is absent. */
bool wsap_breakpoints_set_condition(struct wsap_breakpoints *bp, uint32_t line,
                                    const char *condition);

/* Returns a borrowed pointer to the breakpoint on line, or NULL if absent. */
const struct wsap_breakpoint *wsap_breakpoints_find(
    const struct wsap_breakpoints *bp, uint32_t line);

/* Finds the next breakpoint strictly after from_line, wrapping to the first
 * breakpoint when needed. Returns false when bp is empty. */
bool wsap_breakpoints_next(const struct wsap_breakpoints *bp,
                           uint32_t from_line, uint32_t *out_line);

/* Finds the previous breakpoint strictly before from_line, wrapping to the
 * last breakpoint when needed. Returns false when bp is empty. */
bool wsap_breakpoints_prev(const struct wsap_breakpoints *bp,
                           uint32_t from_line, uint32_t *out_line);

/* --- Inlay hints --- */

/* Initializes an empty inlay hint store. */
void wsap_inlay_hints_init(struct wsap_inlay_hints *hints);

/* Releases all memory owned by hints. */
void wsap_inlay_hints_free(struct wsap_inlay_hints *hints);

/* Removes all inlay hints from hints. */
void wsap_inlay_hints_clear(struct wsap_inlay_hints *hints);

/* Removes all inlay hints and lets later ones move with the edits of document.
 * NULL stops this. */
void wsap_inlay_hints_track(struct wsap_inlay_hints *hints, struct editor_document *document);

/* Updates the lines and columns after edits of the tracked document. A hint
 * stays at its word while the word grows or shrinks, and goes away with it. */
void wsap_inlay_hints_follow(struct wsap_inlay_hints *hints);

/* Appends an inlay hint at line and byte_col. Truncates label if longer than
 * the entry buffer. Returns false on allocation failure or for a position
 * outside the tracked document. */
bool wsap_inlay_hints_add(struct wsap_inlay_hints *hints, uint32_t line,
                          uint32_t byte_col, const char *label,
                          enum wsap_inlay_kind kind);

/* Copies up to max_out inlay hints matching line into out_buf, ordered by
 * byte_col. Returns the number of hints written. */
size_t wsap_inlay_hints_for_line(const struct wsap_inlay_hints *hints,
                                 uint32_t line,
                                 struct wsap_inlay_hint *out_buf,
                                 size_t max_out);

/* --- Git diff hunks --- */

/* Initializes an empty diff hunk store. */
void wsap_diff_hunks_init(struct wsap_diff_hunks *hunks);

/* Releases all memory owned by hunks. */
void wsap_diff_hunks_free(struct wsap_diff_hunks *hunks);

/* Removes all diff hunks from hunks. */
void wsap_diff_hunks_clear(struct wsap_diff_hunks *hunks);

/* Inserts a diff hunk in sorted start_line order. Returns false on allocation
 * failure. */
bool wsap_diff_hunks_add(struct wsap_diff_hunks *hunks, uint32_t start_line,
                         uint32_t count, enum wsap_diff_kind kind);

/* Writes the diff kind covering line to out_kind when present. Returns false if
 * no hunk covers line. */
bool wsap_diff_hunks_kind_for_line(const struct wsap_diff_hunks *hunks,
                                   uint32_t line, uint8_t *out_kind);

/* Finds the start line of the next hunk strictly after from_line, wrapping to
 * the first hunk when needed. Returns false when hunks is empty. */
bool wsap_diff_hunks_next(const struct wsap_diff_hunks *hunks,
                          uint32_t from_line, uint32_t *out_line);

/* Finds the start line of the previous hunk strictly before from_line, wrapping
 * to the last hunk when needed. Returns false when hunks is empty. */
bool wsap_diff_hunks_prev(const struct wsap_diff_hunks *hunks,
                          uint32_t from_line, uint32_t *out_line);

/* --- Blame line cache --- */

/* Initializes an empty blame cache. */
void wsap_blame_init(struct wsap_blame_info *blame);

/* Releases all memory owned by blame. */
void wsap_blame_free(struct wsap_blame_info *blame);

/* Removes all cached blame entries from blame. */
void wsap_blame_clear(struct wsap_blame_info *blame);

/* Inserts or updates the blame entry for entry->line in sorted order. Returns
 * false if entry is NULL or on allocation failure. */
bool wsap_blame_set(struct wsap_blame_info *blame,
                    const struct wsap_blame_line *entry);

/* Returns a borrowed pointer to the blame entry for line, or NULL if absent. */
const struct wsap_blame_line *wsap_blame_get(
    const struct wsap_blame_info *blame, uint32_t line);

/* --- Snippet tabstops --- */

/* Initializes an inactive snippet state. */
void wsap_snippets_init(struct wsap_snippets *snips);

/* Releases all memory owned by snips. */
void wsap_snippets_free(struct wsap_snippets *snips);

/* Clears all tabstops and marks snips inactive. */
void wsap_snippets_clear(struct wsap_snippets *snips);

/* Copies count tabstops into snips, sorts them by tabstop index with index 0
 * placed last as the exit stop, marks snips active, and selects the first
 * tabstop in cursors when non-NULL. Returns false if count is 0 or on
 * allocation failure. */
bool wsap_snippets_start(struct wsap_snippets *snips,
                         const struct wsap_tabstop *stops, size_t count,
                         struct wsap_cursors *cursors);

/* Advances to the next tabstop and selects it in cursors when non-NULL. Marks
 * snips inactive and returns false when past the last tabstop. */
bool wsap_snippets_next(struct wsap_snippets *snips,
                        struct wsap_cursors *cursors);

/* Moves to the previous tabstop and selects it in cursors when non-NULL.
 * Returns false if inactive or already at the first tabstop. */
bool wsap_snippets_prev(struct wsap_snippets *snips,
                        struct wsap_cursors *cursors);

/* Updates stored tabstop byte ranges after replacing removed bytes at offset
 * with inserted bytes. */
void wsap_snippets_adjust_edit(struct wsap_snippets *snips, uint64_t offset,
                               uint64_t removed, uint64_t inserted);

/* --- Soft-wrap helper --- */

/* Splits a single UTF-8 line into visual segments of at most max_cols display
 * columns, expanding tabs to tab_size stops (defaults to 4 when 0) and keeping
 * UTF-8 code points intact. When max_cols is 0 or the line is empty, writes
 * one segment covering the entire line. Returns the total number of visual
 * segments required (writing up to max_out entries into out when non-NULL). */
size_t wsap_wrap_line(const char *utf8, size_t byte_len, uint32_t max_cols,
                      uint32_t tab_size, struct wsap_wrap_seg *out,
                      size_t max_out);

#endif
