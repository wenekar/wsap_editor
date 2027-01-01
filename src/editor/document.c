#define _GNU_SOURCE

#include "editor/document.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>

#include "editor/encoding.h"
#include "editor/file.h"
#include "editor/largefile.h"
#include "editor/multicursor.h"
#include "editor/undo.h"

struct editor_document {
    struct editor_text *text;
    struct editor_undo *undo;
    char *path;
    /* The file state and the base text hash at the last load or save. */
    struct editor_file_state base;
    uint64_t base_hash;
    /* Plain UTF-8 retains the exact file bytes in the original text buffer.
     * Only a recovery journal needs their checksum. */
    bool base_hash_pending;
    bool original_is_base;
    /* The byte length of the base text after decode. The journal replay
     * starts from that text, not from the file bytes. */
    uint64_t base_length;
    struct editor_journal *journal;
    char *journal_path;
    bool journal_ok;
    bool draft;
    /* How the file holds the text. The document text stays UTF-8. */
    struct editor_encoding_info encoding;
    struct editor_encoding_info saved_encoding;
    /* Unedited bytes at both ends since the last UTF-8 validation. */
    size_t utf8_prefix;
    size_t utf8_suffix;
    /* The load lost bytes of the file, and no save wrote the text yet. */
    bool lossy;
    /* The file starts with a UTF-8 byte order mark, but it is not UTF-8. */
    bool mark_ignored;
    bool read_only;
    /* The active snippet state that follows text changes. */
    struct wsap_snippets *snippets;
    struct editor_marks *marks;
    /* The count of text changes. */
    uint64_t revision;
};

static void snippets_clear(struct editor_document *document)
{
    if (document->snippets)
        wsap_snippets_clear(document->snippets);
}

/* True when `bytes` start with a UTF-8 byte order mark, but `encoding` is not
 * UTF-8. The detection then ignored the mark. */
static bool ignores_mark(const char *bytes, size_t length,
                         struct editor_encoding_info encoding)
{
    return bytes && length >= 3 && memcmp(bytes, "\xEF\xBB\xBF", 3) == 0 &&
           encoding.encoding != EDITOR_ENCODING_UTF8;
}

static void journal_close(struct editor_document *document, bool remove)
{
    editor_journal_destroy(document->journal, remove);
    document->journal = NULL;
    document->journal_ok = false;
    document->draft = false;
}

static struct editor_session journal_session(struct editor_document *document)
{
    if (document->base_hash_pending) {
        size_t length;
        const char *original = editor_text_original(document->text, &length);
        document->base_hash = editor_file_hash(original, length);
        document->base_hash_pending = false;
    }
    return (struct editor_session){
        .path = document->path,
        .base = document->base,
        .base_hash = document->base_hash,
    };
}

bool editor_document_start_draft(struct editor_document *document, const char *pattern)
{
    if (!document || !pattern || editor_document_read_only(document) ||
        !editor_document_modified(document) || (document->journal && !document->draft))
        return false;
    uint64_t length = editor_text_length(document->text);
    char *name = strdup(pattern);
    if (!name) return false;
    struct editor_journal *draft = NULL;
    /* Small inline copies cost less than starting a worker. */
    if (document->original_is_base && document->base.present && document->base_length >= 16384 &&
        !editor_journal_backup_failed(document->journal)) {
        struct editor_session session = {
            .path = document->path, .base = document->base, .base_hash = document->base_hash,
        };
        draft = editor_journal_delta_draft(name, &session, document->text, document->encoding,
                                           document->base_hash_pending);
        if (!draft) memcpy(name, pattern, strlen(pattern) + 1);
    }
    if (!draft && length <= UINT32_MAX - 2) {
        struct editor_session session = journal_session(document);
        char *heap = NULL;
        const char *bytes = editor_text_read(document->text, 0, length, NULL, 0, &heap);
        if (bytes)
            draft = editor_journal_draft(name, &session, bytes, (size_t)length, document->encoding);
        free(heap);
    }
    if (!draft) {
        free(name);
        return false;
    }
    /* Retain the pattern for a new checkpoint if this file is renamed. */
    memcpy(name + strlen(name) - 6, "XXXXXX", 6);
    editor_document_journal_commit(document);
    document->journal_path = name;
    document->journal = draft;
    document->draft = document->journal_ok = true;
    return true;
}

bool editor_document_has_draft(const struct editor_document *document)
{
    return document && document->draft;
}

static bool journal_start(struct editor_document *document, const char *path)
{
    if (editor_document_large_file(document)) return false;
    struct editor_session session = journal_session(document);
    editor_document_journal_commit(document);
    document->journal = editor_journal_create(path, &session);
    if (!document->journal)
        return false;
    document->journal_path = strdup(path);
    if (!document->journal_path) {
        journal_close(document, true);
        return false;
    }
    document->journal_ok = true;
    if (!editor_undo_modified(document->undo))
        return true;
    /* The text differs from the base text. One record makes the current text
     * recoverable. */
    size_t length = 0;
    char *text = editor_text_dup(document->text, &length);
    if (!text) {
        document->journal_ok = false;
        return false;
    }
    bool ok = editor_journal_edit(document->journal, 0, document->base_length,
                                  text, length);
    free(text);
    if (!ok)
        document->journal_ok = false;
    return ok;
}

static void journal_restart(struct editor_document *document)
{
    if (!document->journal_path) return;
    if (document->draft) {
        if (!editor_document_modified(document))
            editor_document_journal_commit(document);
        else if (!editor_document_start_draft(document, document->journal_path))
            document->journal_ok = false;
        return;
    }
    if (editor_document_large_file(document)) {
        editor_document_journal_commit(document);
        return;
    }
    char *path = strdup(document->journal_path);
    if (path) {
        journal_start(document, path);
        free(path);
    } else {
        document->journal_ok = false;
    }
}

struct editor_document *editor_document_create(void)
{
    struct editor_document *document = calloc(1, sizeof(*document));
    if (!document)
        return NULL;
    document->text = editor_text_create();
    document->undo = editor_undo_create();
    if (!document->text || !document->undo) {
        editor_document_destroy(document);
        return NULL;
    }
    document->base_hash = editor_file_hash("", 0);
    return document;
}

struct editor_document *editor_document_create_snapshot(const char *text, size_t length)
{
    if (!text && length)
        return NULL;
    struct editor_document *document = editor_document_create();
    if (!document || !length)
        return document;
    if (!editor_text_set(document->text, text, length)) {
        editor_document_destroy(document);
        return NULL;
    }
    document->base_hash_pending = true;
    document->base_length = length;
    document->revision++;
    return document;
}

void editor_document_destroy(struct editor_document *document)
{
    if (!document)
        return;
    journal_close(document, false);
    while (document->marks) editor_document_track(NULL, document->marks);
    free(document->journal_path);
    editor_text_destroy(document->text);
    editor_undo_destroy(document->undo);
    free(document->path);
    free(document);
}

static bool open_document(struct editor_document *document, const char *path, bool allow_missing)
{
    if (!document)
        return false;
    if (!path) {
        /* A NULL path gives a new document with no file behind it. */
        if (!editor_text_set(document->text, "", 0))
            return false;
        snippets_clear(document);
        document->encoding = document->saved_encoding = (struct editor_encoding_info){0};
        document->lossy = false;
        document->mark_ignored = false;
        document->revision++;
        free(document->path);
        document->path = NULL;
        document->base = (struct editor_file_state){0};
        document->base_hash = editor_file_hash("", 0);
        document->base_hash_pending = document->original_is_base = false;
        document->base_length = 0;
        document->utf8_prefix = document->utf8_suffix = 0;
        editor_undo_clear(document->undo);
        if (document->draft) editor_document_journal_commit(document);
        else editor_document_journal_detach(document);
        return true;
    }
    size_t length = 0;
    struct editor_file_state base = {0};
    char *bytes = editor_file_read_limited(path, EDITOR_LARGEFILE_THRESHOLD, &length, &base);
    struct editor_largefile *file = NULL;
    if (!bytes && errno == EFBIG) {
        file = editor_largefile_open_state(path, &base);
        if (!file) return false;
        length = (size_t)editor_largefile_size(file);
    } else if (!bytes && (!allow_missing || errno != ENOENT)) {
        return false;
    }
    const char *raw = file ? editor_largefile_bytes(file) : bytes;
    struct editor_encoding_info encoding =
        file ? editor_largefile_encoding(file) : editor_encoding_detect(raw, length);
    bool plain = encoding.encoding == EDITOR_ENCODING_UTF8 && !encoding.bom;
    bool ignored = ignores_mark(raw, length, encoding);
    uint64_t hash = plain ? 0 : editor_file_hash(raw, length);
    size_t text_length = length, skip = 0;
    bool lossy = false;
    if (encoding.encoding != EDITOR_ENCODING_UTF8) {
        char *decoded = editor_encoding_decode(raw, length, encoding, &text_length, &lossy);
        free(bytes);
        editor_largefile_close(file);
        if (!decoded) return false;
        bytes = decoded;
        file = NULL;
        if (length > EDITOR_LARGEFILE_THRESHOLD) {
            file = editor_largefile_take(bytes, text_length);
            if (!file) {
                free(bytes);
                return false;
            }
            bytes = NULL;
        }
    } else if (encoding.bom) {
        text_length -= 3;
        if (file) skip = 3;
        else memmove(bytes, bytes + 3, text_length + 1);
    }
    char *new_path = strdup(path);
    if (!new_path || !(file ? editor_text_take_snapshot(document->text, file, skip)
                            : editor_text_take(document->text, bytes, text_length))) {
        free(new_path);
        editor_largefile_close(file);
        free(bytes);
        return false;
    }
    snippets_clear(document);
    document->revision++;
    document->encoding = document->saved_encoding = encoding;
    document->lossy = lossy;
    document->mark_ignored = ignored;
    free(document->path);
    document->path = new_path;
    document->base = base;
    document->original_is_base = true;
    document->base_hash_pending = plain;
    document->base_hash = hash;
    document->base_length = text_length;
    document->utf8_prefix = document->utf8_suffix = text_length;
    editor_undo_clear(document->undo);
    journal_restart(document);
    return true;
}

bool editor_document_large_file(const struct editor_document *document)
{
    return document && editor_text_is_snapshot(document->text);
}

bool editor_document_enable_editing(struct editor_document *document)
{
    if (!document || document->read_only) return false;
    if (!editor_document_large_file(document)) return true;
    size_t length;
    char *copy = editor_text_dup(document->text, &length);
    if (!copy) return false;
    if (!editor_text_take(document->text, copy, length)) {
        free(copy);
        return false;
    }
    document->revision++;
    return true;
}

bool editor_document_open(struct editor_document *document, const char *path)
{
    return open_document(document, path, true);
}

bool editor_document_reload(struct editor_document *document)
{
    return document && document->path && open_document(document, document->path, false);
}

bool editor_document_moved(struct editor_document *document, const char *new_path)
{
    if (!document || !document->path || !new_path || !*new_path) return false;
    char *copy = strdup(new_path);
    if (!copy) return false;
    free(document->path);
    document->path = copy;
    journal_restart(document);
    return true;
}

uint64_t editor_document_revision(const struct editor_document *document)
{
    return document ? document->revision : 0;
}

const char *editor_document_path(const struct editor_document *document)
{
    return document ? document->path : NULL;
}

const struct editor_text *editor_document_text(const struct editor_document *document)
{
    return document ? document->text : NULL;
}

void editor_document_track(struct editor_document *document, struct editor_marks *marks)
{
    if (!marks || marks->document == document) return;
    if (marks->document) {
        struct editor_marks **link = &marks->document->marks;
        while (*link != marks) link = &(*link)->next;
        *link = marks->next;
    }
    marks->document = document;
    marks->next = document ? document->marks : NULL;
    if (document) document->marks = marks;
}

static void move_marks(struct editor_document *document, uint64_t offset, uint64_t remove,
                       uint64_t insert)
{
    for (struct editor_marks *marks = document->marks; marks; marks = marks->next) {
        for (size_t i = 0; i < marks->count; ++i) {
            uint64_t *mark = &marks->offsets[i];
            if (!remove && *mark == offset && i < marks->stay) continue;
            if (*mark >= offset + remove) *mark = *mark - remove + insert;
            else if (*mark > offset) *mark = offset;
        }
    }
}

/* The edits are already sorted. Each edit needs its new start and the
 * position before any inserts at that boundary. A deletion can join
 * several such boundaries. */
struct mark_position {
    uint64_t start, anchor;
};

/* Consecutive fold boundaries often fall between the same two edits. */
static size_t mark_upper_bound(const struct editor_replacement *items, size_t count,
                               uint64_t mark, size_t hint)
{
    size_t lo = 0, hi = count;
    if (hint && mark < items[hint - 1].offset) {
        hi = hint - 1;
    } else {
        if (hint == count || mark < items[hint].offset) return hint;
        lo = hint + 1;
    }
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (items[mid].offset <= mark) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

static uint64_t moved_mark(const struct editor_replacement *item,
                           const struct mark_position *pos, uint64_t mark, bool stay)
{
    uint64_t end = item->offset + item->remove;
    if (mark < end) return stay ? pos->anchor : pos->start;
    if (stay && mark == end && (!item->remove || !item->length)) return pos->anchor;
    return pos->start + item->length + (mark - end);
}

static void move_marks_many(struct editor_document *document,
                            const struct editor_replacement *items, size_t count)
{
    struct editor_marks *first = document->marks;
    while (first && !first->count) first = first->next;
    if (!first) return;
    enum { local_count = 16 };
    struct mark_position local[local_count], *positions = NULL;
    if (count > 1 && count <= SIZE_MAX / sizeof(*positions))
        positions = count <= local_count ? local : malloc(count * sizeof(*positions));
    if (!positions) {
        /* The document has already changed. Replay the edits if allocation failed. */
        for (size_t i = count; i > 0; --i) {
            const struct editor_replacement *item = &items[i - 1];
            move_marks(document, item->offset, item->remove, item->length);
        }
        return;
    }

    uint64_t old_end = 0, new_end = 0;
    for (size_t i = 0; i < count; ++i) {
        const struct editor_replacement *item = &items[i];
        uint64_t start = new_end + (item->offset - old_end);
        uint64_t anchor = start;
        if (i && item->offset == old_end && (!items[i - 1].remove || !items[i - 1].length))
            anchor = positions[i - 1].anchor;
        positions[i] = (struct mark_position){start, anchor};
        old_end = item->offset + item->remove;
        new_end = start + item->length;
    }
    for (struct editor_marks *marks = first; marks; marks = marks->next) {
        size_t bound = 0;
        for (size_t i = 0; i < marks->count; ++i) {
            uint64_t mark = marks->offsets[i];
            bound = mark_upper_bound(items, count, mark, bound);
            if (bound)
                marks->offsets[i] = moved_mark(&items[bound - 1], &positions[bound - 1],
                                               mark, i < marks->stay);
        }
    }
    if (positions != local) free(positions);
}

/* Follows an undo or a redo change by change, so that a mark between two changes
 * stays at its text. */
static void apply_history_changes(struct editor_document *document, bool redo)
{
    struct editor_undo_change change;
    for (size_t i = 0; document->marks || (document->journal && document->journal_ok); ++i) {
        if (!editor_undo_applied(document->undo, redo, i, &change)) break;
        move_marks(document, change.offset, change.remove, change.insert);
        if (document->journal && document->journal_ok &&
            !editor_journal_edit(document->journal, change.offset, change.remove,
                                 change.bytes, (size_t)change.insert))
            document->journal_ok = false;
    }
}

void editor_document_set_snippets(struct editor_document *document,
                                  struct wsap_snippets *snippets)
{
    if (document)
        document->snippets = snippets;
}

struct editor_encoding_info editor_document_encoding(const struct editor_document *document)
{
    if (!document)
        return (struct editor_encoding_info){0};
    return document->encoding;
}

static bool same_encoding(struct editor_encoding_info a, struct editor_encoding_info b)
{
    return a.encoding == b.encoding && a.bom == b.bom;
}

void editor_document_set_encoding(struct editor_document *document,
                                 struct editor_encoding_info encoding)
{
    if (!document || editor_document_read_only(document))
        return;
    if ((unsigned)encoding.encoding > EDITOR_ENCODING_WINDOWS_1252)
        return;
    if (encoding.encoding == EDITOR_ENCODING_LATIN1 || encoding.encoding == EDITOR_ENCODING_WINDOWS_1252)
        encoding.bom = false;
    if (!same_encoding(document->encoding, encoding)) {
        document->encoding = encoding;
        document->revision++;
        if (document->journal && document->journal_ok &&
            !editor_journal_encoding(document->journal, encoding))
            document->journal_ok = false;
    }
}

static void note_edit(struct editor_document *document, uint64_t total, uint64_t offset,
                      uint64_t remove, const char *insert, size_t insert_length)
{
    uint64_t after = total - offset - remove;
    if (offset < document->utf8_prefix)
        document->utf8_prefix = (size_t)offset;
    if (after < document->utf8_suffix)
        document->utf8_suffix = (size_t)after;
    if (document->snippets)
        wsap_snippets_adjust_edit(document->snippets, offset, remove, insert_length);
    if (document->journal && document->journal_ok &&
        !editor_journal_edit(document->journal, offset, remove, insert, insert_length))
        document->journal_ok = false;
}

void editor_document_set_read_only(struct editor_document *document, bool read_only)
{
    if (document) document->read_only = read_only;
}

bool editor_document_read_only(const struct editor_document *document)
{
    return document && (document->read_only || editor_document_large_file(document));
}

static bool replace_one(struct editor_document *document, enum editor_edit_kind kind,
                        uint64_t offset, uint64_t remove, const char *insert, size_t insert_length)
{
    if (!document || editor_document_read_only(document))
        return false;
    uint64_t total = editor_text_length(document->text);
    if (offset > total || remove > total - offset)
        return false;
    if (!editor_undo_replace(document->undo, document->text, kind,
                             offset, remove, insert, insert_length))
        return false;
    note_edit(document, total, offset, remove, insert, insert_length);
    move_marks(document, offset, remove, insert_length);
    document->revision++;
    return true;
}

bool editor_document_replace(struct editor_document *document, uint64_t offset,
                             uint64_t remove, const char *insert,
                             size_t insert_length)
{
    return replace_one(document, EDITOR_EDIT_TYPING, offset, remove, insert, insert_length);
}

bool editor_document_insert(struct editor_document *document, uint64_t offset,
                            const char *bytes, size_t length)
{
    return editor_document_replace(document, offset, 0, bytes, length);
}

bool editor_document_replace_many(struct editor_document *document,
                                 const struct editor_replacement *items, size_t count)
{
    if (!document || editor_document_read_only(document)) return false;
    uint64_t total = editor_text_length(document->text);
    if (!editor_undo_replace_many(document->undo, document->text, items, count)) return false;
    /* Replay the same descending offsets for snippets and journal recovery. */
    for (size_t i = count; i > 0; --i) {
        const struct editor_replacement *item = &items[i - 1];
        note_edit(document, total, item->offset, item->remove, item->bytes, item->length);
        total = total - item->remove + item->length;
    }
    move_marks_many(document, items, count);
    document->revision++;
    return true;
}

bool editor_document_delete(struct editor_document *document, uint64_t offset,
                            uint64_t length)
{
    return replace_one(document, EDITOR_EDIT_DELETE, offset, length, NULL, 0);
}

void editor_document_break_undo(struct editor_document *document)
{
    if (document)
        editor_undo_break(document->undo);
}

size_t editor_document_mark_undo(struct editor_document *document)
{
    return document ? editor_undo_mark(document->undo) : 0u;
}

void editor_document_join_undo(struct editor_document *document, size_t mark)
{
    if (document) editor_undo_join(document->undo, mark);
}

static bool apply_history(struct editor_document *document, bool redo,
                          struct editor_edit_range *range)
{
    if (!document || editor_document_read_only(document)) return false;
    bool ok = redo ? editor_undo_redo(document->undo, document->text, range)
                   : editor_undo_undo(document->undo, document->text, range);
    if (!ok) return false;
    apply_history_changes(document, redo);
    document->utf8_prefix = document->utf8_suffix = 0;
    snippets_clear(document);
    document->revision++;
    return true;
}

bool editor_document_undo(struct editor_document *document,
                          struct editor_edit_range *range)
{
    return apply_history(document, false, range);
}

bool editor_document_redo(struct editor_document *document,
                          struct editor_edit_range *range)
{
    return apply_history(document, true, range);
}

bool editor_document_can_undo(const struct editor_document *document)
{
    return document && editor_undo_can_undo(document->undo);
}

bool editor_document_can_redo(const struct editor_document *document)
{
    return document && editor_undo_can_redo(document->undo);
}

bool editor_document_modified(const struct editor_document *document)
{
    return document && (editor_undo_modified(document->undo) ||
                        !same_encoding(document->encoding, document->saved_encoding));
}

bool editor_document_lossy(const struct editor_document *document)
{
    return document && document->lossy;
}

bool editor_document_mark_ignored(const struct editor_document *document)
{
    return document && document->mark_ignored;
}

void editor_document_accept_loss(struct editor_document *document)
{
    if (document)
        document->lossy = false;
}

static bool valid_utf8(const struct editor_document *document, const char *text, size_t length)
{
    size_t start = document->utf8_prefix < length ? document->utf8_prefix : length;
    size_t end = document->utf8_suffix <= length ? length - document->utf8_suffix : 0;
    if (start == length && !end)
        return true;
    /* Byte edits may split a character. Include the last character of the
     * prefix and any continuation bytes at the start of the suffix. */
    if (start) {
        start--;
        while (start && ((unsigned char)text[start] & 0xc0u) == 0x80u)
            start--;
    }
    while (end < length && ((unsigned char)text[end] & 0xc0u) == 0x80u)
        end++;
    if (end <= start)
        return true;
    return editor_encoding_utf8_valid(text + start, end - start);
}

static bool save_document(struct editor_document *document,
                          const struct editor_file_state *expected)
{
    if (!document || !document->path)
        return false;
    if (editor_document_large_file(document)) {
        errno = EACCES;
        return false;
    }
    if (document->lossy) {
        errno = EILSEQ;
        return false;
    }
    size_t length = 0;
    char *text = editor_text_dup(document->text, &length);
    if (!text)
        return false;
    size_t file_length = length;
    char *file_bytes = text;
    bool direct = document->encoding.encoding == EDITOR_ENCODING_UTF8 &&
                  !document->encoding.bom && valid_utf8(document, text, length);
    if (!direct) {
        file_bytes = editor_encoding_encode(text, length, document->encoding, &file_length);
        if (!file_bytes) {
            free(text);
            return false;
        }
    }
    struct editor_file_state state;
    bool ok = editor_file_save_checked(document->path, file_bytes, file_length, expected, &state);
    int error = errno;
    if (ok) {
        document->mark_ignored = ignores_mark(file_bytes, file_length,
                                              document->encoding);
        document->base = state;
        document->saved_encoding = document->encoding;
        document->original_is_base = true;
        document->base_hash_pending = direct;
        editor_text_rebase(document->text, text);
        if (direct) document->utf8_prefix = document->utf8_suffix = length;
        else document->base_hash = editor_file_hash(file_bytes, file_length);
        document->base_length = length;
        editor_undo_mark_saved(document->undo);
        /* The saved group ends here. An edit after the save is a new change
         * that the modified flag reports. */
        editor_undo_break(document->undo);
        journal_restart(document);
    }
    if (!direct) free(file_bytes);
    if (!ok) {
        free(text);
        errno = error;
    }
    return ok;
}

bool editor_document_save(struct editor_document *document)
{
    return document && save_document(document, &document->base);
}

bool editor_document_save_confirmed(struct editor_document *document,
                                    const struct editor_file_state *confirmed)
{
    return confirmed && save_document(document, confirmed);
}

static bool save_as(struct editor_document *document, const char *path,
                    const struct editor_file_state *expected)
{
    if (!document || !path || !*path) {
        errno = EINVAL;
        return false;
    }
    char *copy = strdup(path);
    if (!copy) {
        errno = ENOMEM;
        return false;
    }
    char *old = document->path;
    document->path = copy;
    if (save_document(document, expected)) {
        free(old);
        return true;
    }
    int error = errno;
    free(copy);
    document->path = old;
    errno = error;
    return false;
}

bool editor_document_save_as(struct editor_document *document, const char *path)
{
    return save_as(document, path, NULL);
}

bool editor_document_save_as_checked(struct editor_document *document,
                                     const char *path,
                                     const struct editor_file_state *expected)
{
    if (!expected) {
        errno = EINVAL;
        return false;
    }
    return save_as(document, path, expected);
}

bool editor_document_disk_changed(const struct editor_document *document)
{
    if (!document || !document->path)
        return false;
    return editor_file_check(&document->base, document->path) !=
           EDITOR_FILE_UNCHANGED;
}

bool editor_document_journal_attach(struct editor_document *document,
                                    const char *path)
{
    if (!document || !path)
        return false;
    return journal_start(document, path);
}

void editor_document_journal_detach(struct editor_document *document)
{
    if (!document)
        return;
    journal_close(document, false);
    free(document->journal_path);
    document->journal_path = NULL;
}

void editor_document_journal_commit(struct editor_document *document)
{
    if (!document)
        return;
    journal_close(document, true);
    free(document->journal_path);
    document->journal_path = NULL;
}

bool editor_document_journal_cursor(struct editor_document *document,
                                    uint64_t caret, uint64_t anchor)
{
    if (!document || !document->journal || !document->journal_ok)
        return false;
    if (!editor_journal_cursor(document->journal, caret, anchor)) {
        document->journal_ok = false;
        return false;
    }
    return true;
}

bool editor_document_journal_ok(const struct editor_document *document)
{
    return document && (!document->journal || (document->journal_ok &&
                         !editor_journal_backup_failed(document->journal)));
}

bool editor_document_take_recovery(struct editor_document *document,
                                   struct editor_recovery *recovery)
{
    if (!document || !recovery || !recovery->text || editor_document_read_only(document) ||
        !editor_text_take(document->text, recovery->text, recovery->length))
        return false;
    recovery->text = NULL;
    document->revision++;
    document->utf8_prefix = document->utf8_suffix = 0;
    snippets_clear(document);
    free(document->path);
    document->path = NULL;
    if (!recovery->detached) {
        document->path = recovery->path;
        recovery->path = NULL;
    }
    document->base = recovery->detached ? (struct editor_file_state){0} : recovery->base;
    document->encoding = recovery->encoding;
    document->saved_encoding = recovery->saved_encoding;
    document->lossy = recovery->lossy;
    document->mark_ignored = recovery->mark_ignored;
    document->base_hash = recovery->detached ? editor_file_hash("", 0) : recovery->base_hash;
    document->base_hash_pending = document->original_is_base = false;
    document->base_length = recovery->detached ? 0 : recovery->base_length;
    editor_undo_clear(document->undo);
    /* Compare decoded text. A byte order mark is part of the file only. */
    if (recovery->detached || recovery->length != recovery->base_length ||
        editor_file_hash(editor_text_original(document->text, NULL), recovery->length) !=
        recovery->base_text_hash)
        editor_undo_mark_modified(document->undo);
    journal_restart(document);
    return true;
}

enum editor_journal_result editor_document_restore(struct editor_document *document,
                                                   const char *path,
                                                   uint64_t *caret,
                                                   uint64_t *anchor)
{
    if (!document || !path)
        return EDITOR_JOURNAL_ERROR;
    struct editor_recovery recovery = {0};
    enum editor_journal_result result = editor_journal_replay(path, &recovery);
    if (result == EDITOR_JOURNAL_OK && !editor_document_take_recovery(document, &recovery))
        result = EDITOR_JOURNAL_ERROR;
    if (result != EDITOR_JOURNAL_OK) {
        editor_recovery_destroy(&recovery);
        return result;
    }
    if (caret)
        *caret = recovery.caret;
    if (anchor)
        *anchor = recovery.anchor;
    editor_recovery_destroy(&recovery);
    return EDITOR_JOURNAL_OK;
}
