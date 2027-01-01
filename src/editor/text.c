#include "editor/text.h"
#include "editor/largefile.h"
#include "editor/utf8.h"

#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

/* Piece offsets fit in 16 bits. A short line index bounds the work to
 * split a piece even when every byte is a line break. */
#define EDITOR_PIECE_NEWLINES 64
#define EDITOR_PIECE_BYTES 8192

struct editor_buffer {
    char *bytes;
    uint64_t length;
    uint64_t capacity;
    uint64_t discarded;
    uint64_t gap, gap_length;
};

struct editor_text_storage {
    char *bytes;
    atomic_uint refs;
};

struct editor_original {
    char *bytes;
    uint64_t length;
    struct editor_text_storage *shared;
};

struct editor_piece {
    uint64_t start;
    uint16_t length;
    uint8_t newlines;
    uint8_t crlf;
    bool added;
    char first;
    char last;
};

/* A height-balanced tree. Subtree totals locate the piece by byte or line.
 * Each offset counts bytes through an LF, relative to the piece start. */
struct editor_node {
    struct editor_piece piece;
    uint64_t bytes;
    uint64_t newlines;
    uint64_t crlf;
    struct editor_node *left;
    struct editor_node *right;
    uint8_t height;
    char first;
    char last;
    uint8_t capacity;
    uint16_t ends[];
};

/* Each block stores one cumulative LF count, even for a file of blank lines. */
#define SNAPSHOT_BLOCK_SIZE 4096
#define SNAPSHOT_WINDOW_SIZE (2u * 1024u * 1024u)

struct snapshot_block {
    uint64_t breaks;
    size_t printable_from;
};

struct editor_snapshot {
    struct editor_largefile *file;
    const char *bytes;
    size_t length, blocks;
    uint64_t crlf;
    struct snapshot_block block[];
};

struct editor_text {
    struct editor_snapshot *snapshot;
    struct editor_node *root;
    /* These runs still occupy consecutive bytes of the original file even
     * when edits have split the middle into many pieces. */
    uint64_t prefix;
    uint64_t suffix;
    uint64_t id;
    uint64_t revision;
    struct editor_text_change change;
    uint32_t consecutive;
    bool backspacing;
    /* The file bytes. A piece never changes them. */
    struct editor_original original;
    /* The bytes that insertions added. A piece points into it. */
    struct editor_buffer added;
};

static int node_height(const struct editor_node *node)
{
    return node ? node->height : 0;
}

static uint64_t node_bytes(const struct editor_node *node)
{
    return node ? node->bytes : 0;
}

static uint64_t node_newlines(const struct editor_node *node)
{
    return node ? node->newlines : 0;
}

static uint64_t node_crlf(const struct editor_node *node)
{
    return node ? node->crlf : 0;
}

static void node_update(struct editor_node *node)
{
    int left = node_height(node->left);
    int right = node_height(node->right);
    node->height = 1 + (left > right ? left : right);
    node->bytes = node->piece.length + node_bytes(node->left) + node_bytes(node->right);
    node->newlines = node->piece.newlines + node_newlines(node->left) +
                     node_newlines(node->right);
    node->crlf = node->piece.crlf + node_crlf(node->left) + node_crlf(node->right);
    if (node->left && node->left->last == '\r' && node->piece.first == '\n')
        node->crlf++;
    if (node->right && node->piece.last == '\r' && node->right->first == '\n')
        node->crlf++;
    node->first = node->left ? node->left->first : node->piece.first;
    node->last = node->right ? node->right->last : node->piece.last;
}

static struct editor_node *node_rotate_left(struct editor_node *node)
{
    struct editor_node *right = node->right;
    node->right = right->left;
    right->left = node;
    node_update(node);
    node_update(right);
    return right;
}

static struct editor_node *node_rotate_right(struct editor_node *node)
{
    struct editor_node *left = node->left;
    node->left = left->right;
    left->right = node;
    node_update(node);
    node_update(left);
    return left;
}

static struct editor_node *node_fix(struct editor_node *node)
{
    node_update(node);
    int balance = node_height(node->left) - node_height(node->right);
    if (balance > 1) {
        if (node_height(node->left->left) < node_height(node->left->right))
            node->left = node_rotate_left(node->left);
        return node_rotate_right(node);
    }
    if (balance < -1) {
        if (node_height(node->right->right) < node_height(node->right->left))
            node->right = node_rotate_right(node->right);
        return node_rotate_left(node);
    }
    return node;
}

/* Splitting can remove an entire subtree. Descend the taller side until
 * the two heights differ by at most one before attaching the pivot. */
static struct editor_node *node_join(struct editor_node *left, struct editor_node *pivot,
                                     struct editor_node *right)
{
    int balance = node_height(left) - node_height(right);
    if (balance > 1) {
        left->right = node_join(left->right, pivot, right);
        return node_fix(left);
    }
    if (balance < -1) {
        right->left = node_join(left, pivot, right->left);
        return node_fix(right);
    }
    pivot->left = left;
    pivot->right = right;
    node_update(pivot);
    return pivot;
}

static struct editor_node *detach_last(struct editor_node *node, struct editor_node **last)
{
    if (!node->right) {
        *last = node;
        return node->left;
    }
    node->right = detach_last(node->right, last);
    return node_fix(node);
}

static struct editor_node *node_merge(struct editor_node *left, struct editor_node *right)
{
    if (!left) return right;
    if (!right) return left;
    if (!right->left) return node_join(left, right, right->right);
    struct editor_node *pivot;
    left = detach_last(left, &pivot);
    return node_join(left, pivot, right);
}

/* Multiple cursors can replace an earlier run while a later one is live.
 * Remember one contiguous gap for reuse without indexing every deletion. */
static void discard_added(struct editor_buffer *added, uint64_t start, uint64_t length)
{
    if (start + length == added->length) {
        added->length = start;
        if (added->gap + added->gap_length == start) {
            added->length -= added->gap_length;
            added->discarded -= added->gap_length;
            added->gap_length = 0;
        }
        return;
    }
    added->discarded += length;
    if (start + length == added->gap) {
        added->gap = start;
        added->gap_length += length;
    } else if (start == added->gap + added->gap_length) {
        added->gap_length += length;
    } else {
        added->gap = start;
        added->gap_length = length;
    }
}

/* Each appended byte belongs to at most one live piece. Visit removed
 * pieces in reverse order so undoing a paste reclaims the entire run. */
static void node_free(struct editor_node *node, struct editor_buffer *added)
{
    while (node) {
        node_free(node->right, added);
        if (added && node->piece.added)
            discard_added(added, node->piece.start, node->piece.length);
        struct editor_node *left = node->left;
        free(node);
        node = left;
    }
}

static const char *source_data(const struct editor_text *text, bool added)
{
    return added ? text->added.bytes : text->original.bytes;
}

static struct editor_node *node_alloc(bool added, unsigned lines)
{
    /* Reserve a few extra offsets for a run of typed characters. */
    unsigned capacity = added && lines < 4 ? 4 : lines;
    struct editor_node *node = malloc(sizeof(*node) + capacity * sizeof(*node->ends));
    if (node) node->capacity = (uint8_t)capacity;
    return node;
}

static struct editor_node *node_create(const char *bytes, bool added,
                                       uint64_t start, uint64_t remaining)
{
    size_t length = remaining < EDITOR_PIECE_BYTES ? (size_t)remaining : EDITOR_PIECE_BYTES;
    uint16_t ends[EDITOR_PIECE_NEWLINES];
    size_t at = 0;
    unsigned lines = 0, crlf = 0;
    while (at < length) {
        const char *nl = memchr(bytes + at, '\n', length - at);
        if (!nl)
            break;
        crlf += nl > bytes && nl[-1] == '\r';
        at = (size_t)(nl - bytes) + 1;
        ends[lines++] = (uint16_t)at;
        if (lines == EDITOR_PIECE_NEWLINES) {
            length = at;
            break;
        }
    }
    struct editor_node *node = node_alloc(added, lines);
    if (!node) return NULL;
    node->left = node->right = NULL;
    memcpy(node->ends, ends, lines * sizeof(*ends));
    node->piece = (struct editor_piece){
        .start = start, .length = (uint16_t)length, .newlines = (uint8_t)lines,
        .crlf = (uint8_t)crlf, .added = added, .first = bytes[0], .last = bytes[length - 1],
    };
    return node;
}

/* Build in order so construction visits each piece once and never rotates
 * a subtree. The left links form a reverse list until a node enters the tree. */
static struct editor_node *build_balanced(struct editor_node **last, size_t count)
{
    if (count == 0)
        return NULL;
    size_t right_count = count / 2;
    struct editor_node *right = build_balanced(last, right_count);
    struct editor_node *root = *last;
    *last = root->left;
    root->right = right;
    root->left = build_balanced(last, count - right_count - 1);
    node_update(root);
    return root;
}

static struct editor_node *tree_build(const char *bytes, bool added,
                                      uint64_t start, uint64_t length)
{
    struct editor_node *last = NULL;
    size_t count = 0;
    for (uint64_t done = 0; done < length;) {
        struct editor_node *node = node_create(bytes + done, added, start + done, length - done);
        if (!node) {
            node_free(last, NULL);
            return NULL;
        }
        done += node->piece.length;
        node->left = last;
        last = node;
        ++count;
    }
    return build_balanced(&last, count);
}

static void truncate_piece(const struct editor_text *text, struct editor_node *node,
                           uint64_t length)
{
    struct editor_piece *p = &node->piece;
    const char *bytes = source_data(text, p->added) + p->start;
    while (p->newlines && node->ends[p->newlines - 1] > length) {
        uint16_t end = node->ends[--p->newlines];
        p->crlf -= end > 1 && bytes[end - 2] == '\r';
    }
    p->length = (uint16_t)length;
    p->last = bytes[length - 1];
}

/* Splits the tree into the bytes before `at` and the bytes from `at`.
 * A failure leaves `node` unchanged and reports the whole tree as `left`. */
static bool node_split(const struct editor_text *text, struct editor_node *node,
                       uint64_t at, struct editor_node **left,
                       struct editor_node **right)
{
    if (!at) {
        *left = NULL;
        *right = node;
        return true;
    }
    if (at == node->bytes) {
        *left = node;
        *right = NULL;
        return true;
    }
    uint64_t left_bytes = node_bytes(node->left);
    uint64_t piece_end = left_bytes + node->piece.length;
    if (at < left_bytes) {
        struct editor_node *a;
        struct editor_node *b;
        if (!node_split(text, node->left, at, &a, &b)) {
            *left = node;
            *right = NULL;
            return false;
        }
        *left = a;
        *right = node_join(b, node, node->right);
        return true;
    }
    if (at > piece_end) {
        struct editor_node *a;
        struct editor_node *b;
        if (!node_split(text, node->right, at - piece_end, &a, &b)) {
            *left = node;
            *right = NULL;
            return false;
        }
        *left = node_join(node->left, node, a);
        *right = b;
        return true;
    }
    if (at == left_bytes) {
        *left = node->left;
        *right = node_join(NULL, node, node->right);
        return true;
    }
    if (at == piece_end) {
        *right = node->right;
        *left = node_join(node->left, node, NULL);
        return true;
    }

    /* Partition the existing line index. A CRLF split by the cut belongs
     * to the boundary and must disappear from the per-piece counts. */
    uint16_t cut = (uint16_t)(at - left_bytes);
    struct editor_piece old = node->piece;
    unsigned keep = old.newlines;
    while (keep && node->ends[keep - 1] > cut) --keep;
    unsigned lines = old.newlines - keep;
    struct editor_node *tail = node_alloc(old.added, lines);
    if (!tail) {
        *left = node;
        *right = NULL;
        return false;
    }
    truncate_piece(text, node, cut);
    tail->piece = old;
    tail->piece.start += cut;
    tail->piece.first = source_data(text, old.added)[old.start + cut];
    tail->piece.length -= cut;
    tail->piece.newlines = (uint8_t)lines;
    tail->piece.crlf -= node->piece.crlf + (node->piece.last == '\r' && tail->piece.first == '\n');
    for (unsigned i = 0; i < lines; ++i)
        tail->ends[i] = node->ends[keep + i] - cut;
    struct editor_node *tail_right = node->right;
    *left = node_join(node->left, node, NULL);
    *right = node_join(NULL, tail, tail_right);
    return true;
}

/* Locate the LF of a one-based line break and the piece that contains it. */
static const struct editor_node *find_break(const struct editor_node *node, uint64_t index,
                                             uint64_t *base, unsigned *slot)
{
    uint64_t pos = 0;
    for (;;) {
        uint64_t before = node_newlines(node->left);
        if (index <= before) {
            node = node->left;
            continue;
        }
        pos += node_bytes(node->left);
        index -= before;
        if (index <= node->piece.newlines) {
            *base = pos;
            *slot = (unsigned)index - 1;
            return node;
        }
        pos += node->piece.length;
        index -= node->piece.newlines;
        node = node->right;
    }
}

static uint64_t line_start(const struct editor_node *root, uint64_t index)
{
    if (!index) return 0;
    uint64_t base;
    unsigned slot;
    const struct editor_node *node = find_break(root, index, &base, &slot);
    return base + node->ends[slot];
}

/* A copy that crosses a boundary visits only the intersecting subtrees. */
static void copy_node(const struct editor_text *text, const struct editor_node *node,
                      uint64_t offset, uint64_t length, char *bytes)
{
    for (;;) {
        uint64_t left = node_bytes(node->left);
        if (offset < left) {
            uint64_t count = left - offset;
            if (length <= count) {
                node = node->left;
                continue;
            }
            copy_node(text, node->left, offset, count, bytes);
            bytes += count;
            length -= count;
            offset = 0;
        } else {
            offset -= left;
        }
        if (offset < node->piece.length) {
            uint64_t count = node->piece.length - offset;
            if (count > length)
                count = length;
            const char *data = source_data(text, node->piece.added) + node->piece.start + offset;
            memcpy(bytes, data, (size_t)count);
            if (count == length)
                return;
            bytes += count;
            length -= count;
            offset = 0;
        } else {
            offset -= node->piece.length;
        }
        node = node->right;
    }
}

static bool reserve_insert(struct editor_buffer *buffer, const char **bytes,
                          uint64_t length)
{
    if (length == 0)
        return true;
    if (!*bytes || length > UINT64_MAX - buffer->length)
        return false;
    uint64_t need = buffer->length + length;
    if (need > buffer->capacity) {
        uint64_t capacity = buffer->capacity ? buffer->capacity : 256;
        while (capacity < need) {
            if (capacity > UINT64_MAX / 2)
                return false;
            capacity *= 2;
        }
        if (capacity > SIZE_MAX)
            return false;
        /* An insertion can borrow a span of an earlier insertion. */
        uintptr_t offset = (uintptr_t)*bytes - (uintptr_t)buffer->bytes;
        char *grown = realloc(buffer->bytes, (size_t)capacity);
        if (!grown)
            return false;
        if (offset < buffer->length) *bytes = grown + offset;
        buffer->bytes = grown;
        buffer->capacity = capacity;
    }
    return true;
}

struct editor_text *editor_text_create(void)
{
    static _Atomic uint64_t next_id;
    struct editor_text *text = calloc(1, sizeof(*text));
    if (text)
        text->id = atomic_fetch_add_explicit(&next_id, 1, memory_order_relaxed) + 1;
    return text;
}

struct editor_text_storage *editor_text_retain_original(struct editor_text *text)
{
    if (!text || !text->original.bytes) return NULL;
    struct editor_text_storage *shared = text->original.shared;
    if (!shared) {
        shared = malloc(sizeof(*shared));
        if (!shared) return NULL;
        shared->bytes = text->original.bytes;
        atomic_init(&shared->refs, 1u);
        text->original.shared = shared;
    }
    atomic_fetch_add_explicit(&shared->refs, 1u, memory_order_relaxed);
    return shared;
}

void editor_text_release_original(struct editor_text_storage *storage)
{
    if (storage && atomic_fetch_sub_explicit(&storage->refs, 1u, memory_order_acq_rel) == 1u) {
        free(storage->bytes);
        free(storage);
    }
}

static void release_original(struct editor_original *original)
{
    if (original->shared) editor_text_release_original(original->shared);
    else free(original->bytes);
}

bool editor_text_unchanged_ends(const struct editor_text *text, uint64_t *prefix, uint64_t *suffix)
{
    if (!text || !prefix || !suffix || text->snapshot) return false;
    uint64_t rest = node_bytes(text->root) - text->prefix;
    *prefix = text->prefix;
    *suffix = text->suffix < rest ? text->suffix : rest;
    return true;
}

static void release_text(struct editor_text *text)
{
    if (text->snapshot) {
        editor_largefile_close(text->snapshot->file);
        free(text->snapshot);
    }
    node_free(text->root, NULL);
    release_original(&text->original);
    free(text->added.bytes);
}

void editor_text_destroy(struct editor_text *text)
{
    if (text) release_text(text);
    free(text);
}

bool editor_text_is_snapshot(const struct editor_text *text)
{
    return text && text->snapshot;
}

bool editor_text_printable_ascii(const struct editor_text *text, const char *bytes, size_t length)
{
    const struct editor_snapshot *snap = text ? text->snapshot : NULL;
    if (snap && length > 2 * SNAPSHOT_BLOCK_SIZE) {
        size_t begin = (uintptr_t)bytes - (uintptr_t)snap->bytes;
        if (begin <= snap->length && length <= snap->length - begin) {
            size_t end = begin + length;
            size_t first = (begin + SNAPSHOT_BLOCK_SIZE - 1) / SNAPSHOT_BLOCK_SIZE;
            size_t last = end / SNAPSHOT_BLOCK_SIZE;
            size_t prefix = first * SNAPSHOT_BLOCK_SIZE - begin;
            size_t tail = end - last * SNAPSHOT_BLOCK_SIZE;
            return snap->block[last].printable_from <= first * SNAPSHOT_BLOCK_SIZE &&
                   editor_printable_ascii_prefix(bytes, prefix) == prefix &&
                   editor_printable_ascii_prefix(bytes + length - tail, tail) == tail;
        }
    }
    return editor_printable_ascii_prefix(bytes, length) == length;
}

static size_t block_end(const struct editor_snapshot *snap, size_t i)
{
    return i + 1 == snap->blocks ? snap->length : (i + 1) * SNAPSHOT_BLOCK_SIZE;
}

bool editor_text_take_snapshot(struct editor_text *text, struct editor_largefile *file,
                               size_t prefix)
{
    if (!text || !file || prefix > editor_largefile_size(file)) return false;
    size_t length = (size_t)editor_largefile_size(file) - prefix;
    size_t blocks = length / SNAPSHOT_BLOCK_SIZE + (length % SNAPSHOT_BLOCK_SIZE != 0);
    struct editor_snapshot *snap = calloc(1, sizeof(*snap) + (blocks + 1) * sizeof(*snap->block));
    if (!snap) return false;
    snap->file = file;
    snap->bytes = editor_largefile_bytes(file) + prefix;
    snap->length = length;
    snap->blocks = blocks;
    size_t released = 0;
    uint64_t count = 0;
    for (size_t i = 0; i < blocks; ++i) {
        const char *p = snap->bytes + i * SNAPSHOT_BLOCK_SIZE;
        size_t end = block_end(snap, i);
        const char *stop = snap->bytes + end;
        while ((p = memchr(p, '\n', (size_t)(stop - p)))) {
            count++;
            snap->crlf += p > snap->bytes && p[-1] == '\r';
            p++;
        }
        size_t begin = i * SNAPSHOT_BLOCK_SIZE;
        bool simple = count == snap->block[i].breaks &&
                      editor_printable_ascii_prefix(snap->bytes + begin, end - begin) == end - begin;
        snap->block[i + 1] = (struct snapshot_block){
            .breaks = count,
            .printable_from = simple ? snap->block[i].printable_from : end,
        };
        if (end - released >= SNAPSHOT_WINDOW_SIZE) {
            editor_largefile_release_pages(file, released, SNAPSHOT_WINDOW_SIZE);
            released += SNAPSHOT_WINDOW_SIZE;
        }
    }
    editor_largefile_release_pages(file, released, length + prefix - released);
    release_text(text);
    *text = (struct editor_text){
        .snapshot = snap, .id = text->id, .revision = text->revision + 1,
    };
    return true;
}

/* Skip entire blocks even if a single line spans most of the file. */
static size_t snapshot_line_start(const struct editor_snapshot *snap, uint64_t line)
{
    if (!line) return 0;
    size_t lo = 0, hi = snap->blocks;
    while (lo + 1 < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (snap->block[mid].breaks < line) lo = mid;
        else hi = mid;
    }
    const char *p = snap->bytes + lo * SNAPSHOT_BLOCK_SIZE;
    const char *end = snap->bytes + block_end(snap, lo);
    for (uint64_t n = snap->block[lo].breaks; n < line; ++n)
        p = (const char *)memchr(p, '\n', (size_t)(end - p)) + 1;
    return (size_t)(p - snap->bytes);
}

static bool snapshot_line(const struct editor_snapshot *snap, uint32_t index,
                          struct editor_line *line)
{
    uint64_t breaks = snap->block[snap->blocks].breaks;
    if (index > breaks) return false;
    if (!line) return true;
    line->start = snapshot_line_start(snap, index);
    line->end = index == breaks ? snap->length : snapshot_line_start(snap, (uint64_t)index + 1);
    line->length = line->end - line->start - (index < breaks);
    if (index < breaks && line->length && snap->bytes[line->end - 2] == '\r') --line->length;
    return true;
}

static bool snapshot_locate(const struct editor_snapshot *snap, uint64_t offset,
                            uint32_t *line, uint64_t *column)
{
    if (offset > snap->length) return false;
    size_t block = (size_t)offset / SNAPSHOT_BLOCK_SIZE;
    uint64_t count = snap->block[block].breaks;
    const char *p = snap->bytes + block * SNAPSHOT_BLOCK_SIZE;
    const char *end = snap->bytes + offset;
    while ((p = memchr(p, '\n', (size_t)(end - p)))) {
        ++count;
        ++p;
    }
    if (line) *line = count > UINT32_MAX ? UINT32_MAX : (uint32_t)count;
    if (column) *column = offset - snapshot_line_start(snap, count);
    return true;
}

bool editor_text_take(struct editor_text *text, char *bytes, size_t length)
{
    if (!text || (!bytes && length))
        return false;
    struct editor_text next = {
        .original = {.bytes = bytes, .length = length},
        .prefix = length, .suffix = length,
        .id = text->id,
        .revision = text->revision + 1,
    };
    if (length) {
        next.root = tree_build(bytes, false, 0, length);
        if (!next.root)
            return false;
    }
    release_text(text);
    *text = next;
    return true;
}

bool editor_text_set(struct editor_text *text, const char *bytes, size_t length)
{
    if (!text || (!bytes && length))
        return false;
    char *copy = NULL;
    if (length) {
        copy = malloc(length);
        if (!copy) return false;
        memcpy(copy, bytes, length);
    }
    if (editor_text_take(text, copy, length))
        return true;
    free(copy);
    return false;
}

const char *editor_text_original(const struct editor_text *text, size_t *length)
{
    if (!text) {
        if (length) *length = 0;
        return NULL;
    }
    if (length) *length = (size_t)text->original.length;
    return text->original.bytes;
}

static void rebase_node(struct editor_node *node, uint64_t offset, bool added)
{
    if (!node)
        return;
    rebase_node(node->left, offset, added);
    node->piece.start = offset + node_bytes(node->left);
    node->piece.added = added;
    rebase_node(node->right, node->piece.start + node->piece.length, added);
}

void editor_text_rebase(struct editor_text *text, char *copy)
{
    if (text->snapshot) {
        free(copy);
        return;
    }
    /* The saved copy contains the same pieces in order. Their line counts,
     * subtree sizes, and the undo history are still valid. */
    uint64_t length = node_bytes(text->root);
    rebase_node(text->root, 0, false);
    release_original(&text->original);
    free(text->added.bytes);
    text->original = (struct editor_original){.bytes = copy, .length = length};
    text->added = (struct editor_buffer){0};
    text->prefix = text->suffix = length;
}

uint64_t editor_text_length(const struct editor_text *text)
{
    if (text && text->snapshot) return text->snapshot->length;
    return text ? node_bytes(text->root) : 0;
}

uint64_t editor_text_id(const struct editor_text *text)
{
    return text ? text->id : 0;
}

uint64_t editor_text_revision(const struct editor_text *text)
{
    return text ? text->revision : 0;
}

bool editor_text_change_since(const struct editor_text *text, uint64_t revision,
                              struct editor_text_change *out)
{
    if (!text || !out || revision >= text->revision)
        return false;
    uint64_t count = text->revision - revision;
    if (count > text->consecutive)
        return false;
    *out = text->change;
    if (count > 1) {
        uint64_t removed = count * (out->old_end - out->start);
        out->start -= (count - 1) * (out->new_end - out->start);
        out->old_end = out->start + removed;
        out->removed_tail = removed;
    }
    return true;
}

/* Equal-width adjacent edits can be reconstructed from the last edit and
 * the revision distance. A removed LF needs its own old end column. */
static void record_change(struct editor_text *text, uint64_t offset, uint64_t remove,
                          size_t length, uint64_t tail)
{
    const struct editor_text_change *prev = &text->change;
    bool backspace = !length && offset + remove == prev->start;
    if (text->consecutive && text->consecutive < UINT32_MAX &&
        (offset == prev->new_end || backspace) &&
        length == prev->new_end - prev->start && remove == prev->old_end - prev->start &&
        tail == remove && prev->removed_tail == remove) {
        if (text->backspacing != backspace) text->consecutive = 1;
        ++text->consecutive;
    } else {
        text->consecutive = 1;
    }
    text->backspacing = backspace;
    text->change = (struct editor_text_change){offset, offset + remove, offset + length, tail};
    text->revision++;
}

/* Return the requested byte and the extent of its contiguous storage in
 * both directions. Forward-only callers need no extra tree traversal. */
static inline const char *span_at(const struct editor_text *text, uint64_t offset,
                                  size_t *before, size_t *length)
{
    if (text && text->snapshot && offset < text->snapshot->length) {
        *before = (size_t)offset;
        *length = text->snapshot->length - *before;
        return text->snapshot->bytes + offset;
    }
    if (text && offset < node_bytes(text->root)) {
        if (offset < text->prefix) {
            *before = (size_t)offset;
            *length = (size_t)(text->prefix - offset);
            return text->original.bytes + offset;
        }
        uint64_t remaining = node_bytes(text->root) - offset;
        if (remaining <= text->suffix) {
            *before = (size_t)(text->suffix - remaining);
            *length = (size_t)remaining;
            return text->original.bytes + (text->original.length - remaining);
        }
        const struct editor_node *node = text->root;
        while (node) {
            uint64_t left = node_bytes(node->left);
            if (offset < left) {
                node = node->left;
                continue;
            }
            offset -= left;
            if (offset < node->piece.length) {
                *before = (size_t)offset;
                *length = (size_t)(node->piece.length - offset);
                return source_data(text, node->piece.added) + node->piece.start + offset;
            }
            offset -= node->piece.length;
            node = node->right;
        }
    }
    *before = *length = 0;
    return NULL;
}

const char *editor_text_span(const struct editor_text *text, uint64_t offset, size_t *length)
{
    size_t before;
    return span_at(text, offset, &before, length);
}

const char *editor_text_chunk(const struct editor_text *text, uint64_t offset,
                              uint64_t *start, size_t *length)
{
    size_t before;
    const char *at = span_at(text, offset, &before, length);
    *start = offset - before;
    *length += before;
    return at ? at - before : NULL;
}

uint64_t editor_text_newline_count(const struct editor_text *text)
{
    if (text && text->snapshot) return text->snapshot->block[text->snapshot->blocks].breaks;
    return text ? node_newlines(text->root) : 0;
}

uint64_t editor_text_crlf_count(const struct editor_text *text)
{
    if (text && text->snapshot) return text->snapshot->crlf;
    return text ? node_crlf(text->root) : 0;
}

enum editor_line_ending editor_text_line_ending(const struct editor_text *text)
{
    return editor_text_crlf_count(text) > 0 ? EDITOR_LINE_CRLF : EDITOR_LINE_LF;
}

uint32_t editor_text_line_count(const struct editor_text *text)
{
    uint64_t count = editor_text_newline_count(text) + 1;
    return count > UINT32_MAX ? UINT32_MAX : (uint32_t)count;
}

/* Consecutive typing and backspacing usually change the end of an existing
 * piece. Its height stays fixed, so only the totals on its path change. */
static bool resize_at_end(struct editor_text *text, struct editor_node *node,
                          uint64_t end, uint64_t remove, uint64_t start, size_t append,
                          uint64_t *removed_tail)
{
    if (!node || !end)
        return false;
    struct editor_piece *p = &node->piece;
    uint64_t left = node_bytes(node->left);
    if (end <= left) {
        if (!resize_at_end(text, node->left, end, remove, start, append, removed_tail))
            return false;
    } else if (end > left + p->length) {
        if (!resize_at_end(text, node->right, end - left - p->length, remove, start, append, removed_tail))
            return false;
    } else if (end != left + p->length) {
        return false;
    } else if (remove) {
        if (remove >= p->length)
            return false;
        if (p->newlines && node->ends[p->newlines - 1] > p->length - remove)
            *removed_tail = p->length - node->ends[p->newlines - 1];
        if (p->added)
            discard_added(&text->added, p->start + p->length - remove, remove);
        truncate_piece(text, node, p->length - remove);
    } else {
        if (!p->added || p->start + p->length != start ||
            append > (size_t)EDITOR_PIECE_BYTES - p->length)
            return false;
        const char *data = text->added.bytes + start;
        unsigned lines = p->newlines, crlf = p->crlf;
        for (size_t i = 0; i < append; i++) {
            if (data[i] == '\n') {
                if (lines >= node->capacity)
                    return false;
                node->ends[lines++] = (uint16_t)(p->length + i + 1);
                crlf += i ? data[i - 1] == '\r' : p->last == '\r';
            }
        }
        p->newlines = (uint8_t)lines;
        p->crlf = (uint8_t)crlf;
        p->length += (uint16_t)append;
        p->last = data[append - 1];
    }
    node_update(node);
    return true;
}

static bool splice_pieces(struct editor_text *text, uint64_t offset, uint64_t remove,
                           const char *bytes, size_t length, uint64_t *tail)
{
    struct editor_buffer *added = &text->added;
    uint64_t start = added->length;
    struct editor_node *insert = NULL;
    if (length) {
        if (!reserve_insert(added, &bytes, length)) return false;
        if (!remove) {
            memcpy(added->bytes + start, bytes, length);
            if (start && length <= 256 &&
                resize_at_end(text, text->root, offset, 0, start, length, NULL)) {
                added->length += length;
                return true;
            }
        }
        insert = tree_build(bytes, true, start, length);
        if (!insert) return false;
    } else if (resize_at_end(text, text->root, offset + remove, remove, 0, 0, tail)) {
        return true;
    }

    struct editor_node *left, *right;
    if (!node_split(text, text->root, offset, &left, &right)) {
        node_free(insert, NULL);
        return false;
    }
    if (remove) {
        struct editor_node *middle, *rest;
        if (!node_split(text, right, remove, &middle, &rest)) {
            text->root = node_merge(left, right);
            node_free(insert, NULL);
            return false;
        }
        *tail = remove - line_start(middle, node_newlines(middle));
        node_free(middle, added);
        right = rest;
        /* Commit only after both splits succeed. The removed bytes can be
         * the source of the replacement and can overlap the reclaimed tail. */
        if (length) {
            uint64_t pos = added->length;
            if (added->gap_length >= length) {
                pos = added->gap;
                added->gap += length;
                added->gap_length -= length;
                added->discarded -= length;
            } else {
                added->length += length;
            }
            memmove(added->bytes + pos, bytes, length);
            if (pos != start) rebase_node(insert, pos, true);
        }
    } else {
        added->length += length;
    }
    text->root = insert && insert->height == 1 ? node_join(left, insert, right)
                                                 : node_merge(node_merge(left, insert), right);
    return true;
}

static void pack_added(struct editor_node *node, const char *old, struct editor_buffer *next)
{
    if (!node) return;
    pack_added(node->left, old, next);
    if (node->piece.added) {
        memcpy(next->bytes + next->length, old + node->piece.start, node->piece.length);
        node->piece.start = next->length;
        next->length += node->piece.length;
    }
    pack_added(node->right, old, next);
}

/* Rebuild only the insertion buffer when at least half of it is unreachable.
 * The original file remains available to the save and change tracking code. */
static void compact_added(struct editor_text *text)
{
    struct editor_buffer *added = &text->added;
    uint64_t live = added->length - added->discarded;
    if (added->discarded < live) return;
    uint64_t cap = live > SIZE_MAX / 2 ? live : live * 2;
    if (cap > SIZE_MAX) return;
    struct editor_buffer next = { .capacity = cap };
    if (live) {
        next.bytes = malloc((size_t)next.capacity);
        if (!next.bytes) return;
        pack_added(text->root, added->bytes, &next);
    }
    free(added->bytes);
    *added = next;
}

bool editor_text_replace(struct editor_text *text, uint64_t offset, uint64_t remove,
                         const char *bytes, size_t length)
{
    if (!text || text->snapshot)
        return false;
    uint64_t total = editor_text_length(text);
    if (offset > total || remove > total - offset)
        return false;
    if (remove == 0 && length == 0)
        return true;
    uint64_t tail = remove;
    if (length > UINT64_MAX - (total - remove) ||
        !splice_pieces(text, offset, remove, bytes, length, &tail))
        return false;
    if (text->prefix > offset)
        text->prefix = offset;
    uint64_t suffix = total - offset - remove;
    if (text->suffix > suffix)
        text->suffix = suffix;
    if (remove && text->added.discarded >= 1024 * 1024)
        compact_added(text);
    record_change(text, offset, remove, length, tail);
    return true;
}

bool editor_text_insert(struct editor_text *text, uint64_t offset, const char *bytes,
                        size_t length)
{
    return editor_text_replace(text, offset, 0, bytes, length);
}

bool editor_text_delete(struct editor_text *text, uint64_t offset, uint64_t length)
{
    return editor_text_replace(text, offset, length, NULL, 0);
}

uint64_t editor_text_copy(const struct editor_text *text, uint64_t offset,
                          uint64_t length, char *bytes)
{
    if (!text || !bytes || length == 0)
        return 0;
    uint64_t total = editor_text_length(text);
    if (offset >= total)
        return 0;
    if (length > total - offset)
        length = total - offset;
    if (text->snapshot)
        memcpy(bytes, text->snapshot->bytes + offset, (size_t)length);
    else if (offset + length <= text->prefix)
        memcpy(bytes, text->original.bytes + offset, (size_t)length);
    else if (total - offset <= text->suffix)
        memcpy(bytes, text->original.bytes + (text->original.length - (total - offset)),
               (size_t)length);
    else
        copy_node(text, text->root, offset, length, bytes);
    return length;
}

const char *editor_text_read(const struct editor_text *text, uint64_t offset,
                             uint64_t length, char *local, size_t capacity, char **heap)
{
    *heap = NULL;
    uint64_t total = editor_text_length(text);
    if (!text || offset > total || length > total - offset || length > SIZE_MAX)
        return NULL;
    if (!length) return "";
    size_t n;
    const char *p = editor_text_span(text, offset, &n);
    if (n >= length) return p;
    if (!local || capacity < length) {
        *heap = local = malloc((size_t)length);
        if (!local) return NULL;
    }
    editor_text_copy(text, offset, length, local);
    return local;
}

char *editor_text_dup(const struct editor_text *text, size_t *length)
{
    uint64_t total = editor_text_length(text);
    if (total >= SIZE_MAX)
        return NULL;
    char *copy = malloc((size_t)total + 1);
    if (!copy)
        return NULL;
    editor_text_copy(text, 0, total, copy);
    copy[total] = '\0';
    if (length)
        *length = (size_t)total;
    return copy;
}

bool editor_text_line(const struct editor_text *text, uint32_t index,
                      struct editor_line *line)
{
    if (text && text->snapshot) return snapshot_line(text->snapshot, index, line);
    if (!text || index > node_newlines(text->root))
        return false;
    if (!line)
        return true;
    if (index == node_newlines(text->root)) {
        line->start = line_start(text->root, index);
        line->end = node_bytes(text->root);
        line->length = line->end - line->start;
        return true;
    }
    uint64_t base;
    unsigned slot;
    const struct editor_node *node = find_break(text->root, (uint64_t)index + 1, &base, &slot);
    line->start = slot ? base + node->ends[slot - 1] : line_start(text->root, index);
    unsigned end = node->ends[slot];
    line->end = base + end;
    line->length = line->end - line->start - 1;
    if (line->length && (node->piece.crlf || end == 1)) {
        char prev;
        if (end == 1)
            editor_text_copy(text, base - 1, 1, &prev);
        else
            prev = source_data(text, node->piece.added)[node->piece.start + end - 2];
        line->length -= prev == '\r';
    }
    return true;
}

bool editor_text_locate(const struct editor_text *text, uint64_t offset,
                        uint32_t *line, uint64_t *column)
{
    if (text && text->snapshot) return snapshot_locate(text->snapshot, offset, line, column);
    if (!text || offset > node_bytes(text->root))
        return false;
    const struct editor_node *node = text->root;
    uint64_t base = 0, before = 0;
    while (node) {
        uint64_t start = base + node_bytes(node->left);
        if (offset < start) {
            node = node->left;
            continue;
        }
        before += node_newlines(node->left);
        base = start + node->piece.length;
        if (offset > base) {
            before += node->piece.newlines;
            node = node->right;
            continue;
        }
        unsigned lo = 0, hi = node->piece.newlines;
        while (lo < hi) {
            unsigned mid = (lo + hi) / 2;
            if (node->ends[mid] <= offset - start)
                lo = mid + 1;
            else
                hi = mid;
        }
        if (column) {
            uint64_t begin = lo ? start + node->ends[lo - 1] : line_start(text->root, before);
            *column = offset - begin;
        }
        before += lo;
        break;
    }
    if (!text->root && column)
        *column = 0;
    if (line)
        *line = before > UINT32_MAX ? UINT32_MAX : (uint32_t)before;
    return true;
}
