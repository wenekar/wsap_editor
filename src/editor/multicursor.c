#include "editor/multicursor.h"
#include "editor/edit.h"
#include "editor/literal.h"

#include <ctype.h>
#include <stdlib.h>
#include <string.h>

#define WSAP_DEFAULT_TAB_SIZE 4u
#define WSAP_DEFAULT_REWRAP_WIDTH 80u

static uint64_t u64_min(uint64_t a, uint64_t b)
{
    return a < b ? a : b;
}

static uint64_t u64_max(uint64_t a, uint64_t b)
{
    return a > b ? a : b;
}

static bool grow_array(void **ptr, size_t *cap, size_t needed, size_t elem_size)
{
    if (needed <= *cap) {
        return true;
    }
    size_t next = *cap ? *cap * 2 : 16;
    while (next < needed) {
        if (next > SIZE_MAX / 2) {
            next = needed;
            break;
        }
        next *= 2;
    }
    if (elem_size != 0 && next > SIZE_MAX / elem_size) {
        return false;
    }
    void *mem = realloc(*ptr, next * elem_size);
    if (!mem) {
        return false;
    }
    *ptr = mem;
    *cap = next;
    return true;
}

static void copy_bounded(char *dst, size_t dst_cap, const char *src)
{
    if (dst_cap == 0) {
        return;
    }
    if (!src) {
        dst[0] = '\0';
        return;
    }
    size_t n = strlen(src);
    if (n >= dst_cap) {
        n = dst_cap - 1;
    }
    memcpy(dst, src, n);
    dst[n] = '\0';
}

/* --- UTF-8 helpers --- */

static bool is_utf8_cont(unsigned char b)
{
    return (b & 0xC0u) == 0x80u;
}

static size_t utf8_char_len(const char *s, size_t len, size_t pos)
{
    if (pos >= len) {
        return 0;
    }
    unsigned char b = (unsigned char)s[pos];
    size_t need = 1;
    if ((b & 0x80u) == 0) {
        need = 1;
    } else if ((b & 0xE0u) == 0xC0u) {
        need = 2;
    } else if ((b & 0xF0u) == 0xE0u) {
        need = 3;
    } else if ((b & 0xF8u) == 0xF0u) {
        need = 4;
    } else {
        return 1;
    }
    if (pos + need > len) {
        return 1;
    }
    for (size_t i = 1; i < need; i++) {
        if (!is_utf8_cont((unsigned char)s[pos + i])) {
            return 1;
        }
    }
    return need;
}

static uint32_t utf8_decode_one(const char *s, size_t len, size_t pos,
                                size_t *out_len)
{
    size_t n = utf8_char_len(s, len, pos);
    if (out_len) {
        *out_len = n;
    }
    if (n == 0) {
        return 0;
    }
    unsigned char b0 = (unsigned char)s[pos];
    if (n == 1) {
        return b0;
    }
    if (n == 2) {
        return ((uint32_t)(b0 & 0x1Fu) << 6) |
               (uint32_t)((unsigned char)s[pos + 1] & 0x3Fu);
    }
    if (n == 3) {
        return ((uint32_t)(b0 & 0x0Fu) << 12) |
               ((uint32_t)((unsigned char)s[pos + 1] & 0x3Fu) << 6) |
               (uint32_t)((unsigned char)s[pos + 2] & 0x3Fu);
    }
    return ((uint32_t)(b0 & 0x07u) << 18) |
           ((uint32_t)((unsigned char)s[pos + 1] & 0x3Fu) << 12) |
           ((uint32_t)((unsigned char)s[pos + 2] & 0x3Fu) << 6) |
           (uint32_t)((unsigned char)s[pos + 3] & 0x3Fu);
}

static size_t utf8_prev_pos(const char *s, size_t pos)
{
    if (pos == 0) {
        return 0;
    }
    size_t p = pos - 1;
    size_t back = 0;
    while (p > 0 && back < 3 && is_utf8_cont((unsigned char)s[p])) {
        p--;
        back++;
    }
    return p;
}

static size_t utf8_align_down(const char *s, size_t len, size_t pos)
{
    if (pos >= len) {
        return len;
    }
    size_t p = pos;
    size_t back = 0;
    while (p > 0 && back < 3 && is_utf8_cont((unsigned char)s[p])) {
        p--;
        back++;
    }
    if (is_utf8_cont((unsigned char)s[p])) {
        return pos;
    }
    size_t clen = utf8_char_len(s, len, p);
    if (p + clen <= pos) {
        return pos;
    }
    return p;
}

static uint64_t text_clamp_utf8(const struct editor_text *text, uint64_t offset)
{
    size_t available;
    const char *at = editor_text_span(text, offset, &available);
    if (!at) return editor_text_length(text);
    if (!is_utf8_cont((unsigned char)*at)) return offset;
    /* A valid UTF-8 code point spans at most four bytes. */
    uint64_t win_start = offset >= 3 ? offset - 3 : 0;
    char buf[7];
    uint64_t copied = editor_text_copy(text, win_start, (offset - win_start) + 4, buf);
    size_t rel = (size_t)(offset - win_start);
    return win_start + utf8_align_down(buf, (size_t)copied, rel);
}

static uint64_t text_utf8_prev(const struct editor_text *text, uint64_t offset)
{
    if (offset == 0) {
        return 0;
    }
    uint64_t total = editor_text_length(text);
    if (offset > total) {
        offset = total;
    }
    uint64_t win_start = offset >= 4 ? offset - 4 : 0;
    char buf[8];
    uint64_t copied = editor_text_copy(text, win_start, offset - win_start, buf);
    return win_start + utf8_prev_pos(buf, (size_t)copied);
}

static uint64_t text_utf8_next(const struct editor_text *text, uint64_t offset)
{
    uint64_t total = editor_text_length(text);
    if (offset >= total) {
        return total;
    }
    char buf[8];
    uint64_t copied = editor_text_copy(text, offset, u64_min(total - offset, 4), buf);
    size_t step = utf8_char_len(buf, (size_t)copied, 0);
    return u64_min(total, offset + (step ? step : 1));
}

static const char *doc_eol(const struct editor_document *doc, size_t *out_len)
{
    const struct editor_text *text = editor_document_text(doc);
    if (text && editor_text_line_ending(text) == EDITOR_LINE_CRLF) {
        *out_len = 2;
        return "\r\n";
    }
    *out_len = 1;
    return "\n";
}

/* Copies one line (without terminator) into a malloc'd buffer. */
static char *copy_line_bytes(const struct editor_text *text, uint32_t line_idx,
                             struct editor_line *out_line)
{
    struct editor_line line;
    if (!editor_text_line(text, line_idx, &line)) {
        return NULL;
    }
    if (out_line) {
        *out_line = line;
    }
    char *buf = malloc((size_t)line.length + 1);
    if (!buf) {
        return NULL;
    }
    if (line.length > 0) {
        editor_text_copy(text, line.start, line.length, buf);
    }
    buf[line.length] = '\0';
    return buf;
}

/* Advance over complete characters up to either limit. A tab spanning
 * the requested column leaves the cursor at its leading edge. */
static size_t advance_columns(const char *bytes, size_t length, size_t limit,
                              uint32_t tab, uint64_t target, uint64_t *column)
{
    size_t i = 0;
    uint64_t col = *column;
    while (i < limit && col < target) {
        if (limit - i >= 8 && target - col >= 8) {
            uint64_t word;
            memcpy(&word, bytes + i, sizeof(word));
            /* A high bit signals UTF-8. A zero byte after XOR signals a tab. */
            uint64_t x = word ^ UINT64_C(0x0909090909090909);
            if (!((word | ((x - UINT64_C(0x0101010101010101)) & ~x)) &
                  UINT64_C(0x8080808080808080))) {
                col += 8;
                i += 8;
                continue;
            }
        }
        unsigned char c = (unsigned char)bytes[i];
        if (c == '\t') {
            uint64_t width = tab - col % tab;
            if (width > target - col) break;
            col += width;
        } else {
            ++col;
        }
        i += c < 128 ? 1 : utf8_char_len(bytes, length, i);
    }
    *column = col;
    return i;
}

static uint64_t display_col_of(const char *line, size_t length, uint32_t tab_size)
{
    uint64_t col = 0;
    advance_columns(line, length, length, tab_size ? tab_size : WSAP_DEFAULT_TAB_SIZE,
                    UINT64_MAX, &col);
    return col;
}

/* Read three extra bytes so a character at the end of a block can span
 * the next block or the next piece without an allocation. */
static uint64_t scan_columns(const struct editor_text *text, struct editor_line line,
                             uint64_t bytes, uint64_t target, uint32_t tab_size,
                             uint64_t *col)
{
    char local[1024];
    uint64_t pos = 0;
    *col = 0;
    bytes = u64_min(bytes, line.length);
    if (!tab_size) tab_size = WSAP_DEFAULT_TAB_SIZE;
    while (pos < bytes && *col < target) {
        size_t size = u64_min(line.length - pos, sizeof(local));
        size_t limit = u64_min(bytes - pos, sizeof(local) - 3);
        char *heap;
        const char *buf = editor_text_read(text, line.start + pos, size, local, sizeof(local), &heap);
        if (!buf) break;
        size_t step = advance_columns(buf, size, limit, tab_size, target, col);
        pos += step;
        if (step < limit) break;
    }
    return line.start + pos;
}

static uint64_t offset_display_col(const struct editor_text *text,
                                   uint64_t offset, uint32_t tab_size)
{
    uint32_t index;
    uint64_t bytes, col;
    struct editor_line line;
    if (!editor_text_locate(text, offset, &index, &bytes) ||
        !editor_text_line(text, index, &line)) return 0;
    scan_columns(text, line, bytes, UINT64_MAX, tab_size, &col);
    return col;
}

static uint64_t line_col_to_offset(const struct editor_text *text,
                                   uint32_t index, uint64_t target, uint32_t tab_size)
{
    struct editor_line line;
    uint64_t col;
    if (!editor_text_line(text, index, &line)) return editor_text_length(text);
    return scan_columns(text, line, line.length, target, tab_size, &col);
}

static size_t line_gaps(const struct wsap_line_gaps *gaps, uint32_t line,
                        struct wsap_line_gap out[WSAP_LINE_GAPS_MAX])
{
    size_t count = gaps && gaps->read ? gaps->read(gaps->data, line, out) : 0;
    /* A caret behind one gap is also behind the gaps before it in the same place. */
    for (size_t i = count; i > 1; i--) {
        if (out[i - 1].caret_after && out[i - 2].byte_col == out[i - 1].byte_col) out[i - 2].caret_after = true;
    }
    return count;
}

/* Rounds the sum instead of each gap, so several gaps do not add up their errors. */
static uint64_t gap_columns(const struct wsap_line_gap *gaps, size_t count, uint64_t byte_col)
{
    float columns = 0.0f;
    for (size_t i = 0; i < count && gaps[i].byte_col <= byte_col; i++) {
        if (gaps[i].byte_col < byte_col || gaps[i].caret_after) columns += gaps[i].columns;
    }
    return (uint64_t)(columns + 0.5f);
}

uint64_t wsap_visible_column(const struct wsap_line_gaps *gaps, const struct editor_text *text,
                             uint64_t offset)
{
    struct wsap_line_gap items[WSAP_LINE_GAPS_MAX];
    uint32_t line = 0;
    uint64_t byte_col = 0;
    uint64_t column = offset_display_col(text, offset, WSAP_DEFAULT_TAB_SIZE);
    if (!gaps || !gaps->read || !editor_text_locate(text, offset, &line, &byte_col)) return column;
    return column + gap_columns(items, line_gaps(gaps, line, items), byte_col);
}

uint64_t wsap_offset_at_visible_column(const struct wsap_line_gaps *gaps, const struct editor_text *text,
                                       uint32_t line, uint64_t column)
{
    struct wsap_line_gap items[WSAP_LINE_GAPS_MAX];
    size_t count = line_gaps(gaps, line, items);
    struct editor_line ln;
    if (!count || !editor_text_line(text, line, &ln))
        return line_col_to_offset(text, line, column, WSAP_DEFAULT_TAB_SIZE);
    /* The gaps divide the line into parts, each shifted by the gaps before it. A caret
     * position next to a gap belongs to the part on whose side the caret appears. */
    uint64_t best = ln.start, distance = UINT64_MAX;
    float shift = 0.0f;
    for (size_t i = 0; i <= count; shift += i < count ? items[i].columns : 0.0f, i++) {
        const struct wsap_line_gap *left = i ? &items[i - 1] : NULL, *right = i < count ? &items[i] : NULL;
        uint64_t low = ln.start, high = ln.start + ln.length;
        if (left) {
            low += left->byte_col;
            if (!left->caret_after) low = low < high ? text_utf8_next(text, low) : high + 1;
        }
        if (right) {
            if (right->caret_after && !right->byte_col) continue;
            high = ln.start + right->byte_col;
            if (right->caret_after) high = text_utf8_prev(text, high);
        }
        if (low > high) continue;
        uint64_t moved = (uint64_t)(shift + 0.5f);
        uint64_t at = line_col_to_offset(text, line, column > moved ? column - moved : 0,
                                         WSAP_DEFAULT_TAB_SIZE);
        at = at < low ? low : at > high ? high : at;
        uint64_t seen = offset_display_col(text, at, WSAP_DEFAULT_TAB_SIZE) +
                        gap_columns(items, count, at - ln.start);
        uint64_t off = seen > column ? seen - column : column - seen;
        if (off < distance) {
            best = at;
            distance = off;
        }
    }
    return best;
}

static uint64_t leading_space(const struct editor_text *text, uint64_t start,
                              uint64_t length, bool allow_cr)
{
    uint64_t count = 0;
    while (count < length) {
        size_t n;
        const char *p = editor_text_span(text, start + count, &n);
        if (!p) break;
        n = u64_min(n, length - count);
        for (size_t i = 0; i < n; ++i) {
            if (p[i] != ' ' && p[i] != '\t' && !(allow_cr && p[i] == '\r')) return count + i;
        }
        count += n;
    }
    return count;
}

/* --- Cursor lifecycle and normalization --- */

uint64_t wsap_cursor_start(struct wsap_cursor cursor)
{
    return u64_min(cursor.anchor, cursor.head);
}

uint64_t wsap_cursor_end(struct wsap_cursor cursor)
{
    return u64_max(cursor.anchor, cursor.head);
}

bool wsap_cursor_empty(struct wsap_cursor cursor)
{
    return cursor.anchor == cursor.head;
}

bool wsap_cursors_init(struct wsap_cursors *cursors)
{
    if (!cursors) {
        return false;
    }
    memset(cursors, 0, sizeof(*cursors));
    if (!grow_array((void **)&cursors->items, &cursors->capacity, 4,
                    sizeof(*cursors->items))) {
        return false;
    }
    cursors->items[0] = (struct wsap_cursor){0, 0, 0, false};
    cursors->count = 1;
    cursors->primary = 0;
    return true;
}

static void snapshot_free(struct wsap_cursor_snapshot *snap)
{
    free(snap->items);
    snap->items = NULL;
    snap->count = 0;
    snap->primary = 0;
}

void wsap_cursors_free(struct wsap_cursors *cursors)
{
    if (!cursors) {
        return;
    }
    free(cursors->items);
    for (size_t i = 0; i < cursors->history_count; i++) {
        size_t slot = (cursors->history_start + i) % WSAP_CURSOR_HISTORY_CAP;
        snapshot_free(&cursors->history[slot]);
    }
    memset(cursors, 0, sizeof(*cursors));
}

void wsap_cursors_clear(struct wsap_cursors *cursors)
{
    if (!cursors) {
        return;
    }
    if (!cursors->items) {
        wsap_cursors_init(cursors);
        return;
    }
    cursors->items[0] = (struct wsap_cursor){0, 0, 0, false};
    cursors->count = 1;
    cursors->primary = 0;
}

void wsap_cursors_set(struct wsap_cursors *cursors, uint64_t anchor,
                      uint64_t head)
{
    if (!cursors) {
        return;
    }
    if (!cursors->items && !wsap_cursors_init(cursors)) {
        return;
    }
    cursors->items[0] = (struct wsap_cursor){anchor, head, 0, false};
    cursors->count = 1;
    cursors->primary = 0;
}

bool wsap_cursors_set_line_ends(struct wsap_cursors *cursors, const struct editor_document *doc,
                                uint64_t anchor, uint64_t head)
{
    if (!cursors || !doc) return false;
    const struct editor_text *text = editor_document_text(doc);
    uint32_t a, h;
    if (!editor_text_locate(text, anchor, &a, NULL) ||
        !editor_text_locate(text, head, &h, NULL)) return false;
    uint32_t first = a < h ? a : h;
    uint32_t last = a < h ? h : a;
#if UINT32_MAX >= SIZE_MAX
    if ((size_t)(last - first) >= SIZE_MAX) return false;
#endif
    size_t count = (size_t)(last - first) + 1u;
    /* These carets are already sorted and distinct. Build them in one pass
     * to avoid sorting the entire set after adding each line. */
    if (!grow_array((void **)&cursors->items, &cursors->capacity, count,
                    sizeof(*cursors->items))) return false;
    for (size_t i = 0; i < count; ++i) {
        struct editor_line line;
        if (!editor_text_line(text, first + (uint32_t)i, &line)) return false;
        uint64_t end = line.start + line.length;
        cursors->items[i] = (struct wsap_cursor){ .anchor = end, .head = end };
    }
    cursors->count = count;
    cursors->primary = h - first;
    return true;
}

struct wsap_cursor *wsap_cursors_primary(struct wsap_cursors *cursors)
{
    return &cursors->items[cursors->primary < cursors->count ? cursors->primary : 0];
}

const struct wsap_cursor *wsap_cursors_primary_const(
    const struct wsap_cursors *cursors)
{
    return &cursors->items[cursors->primary < cursors->count ? cursors->primary : 0];
}

static int cmp_cursor(const void *pa, const void *pb)
{
    const struct wsap_cursor *a = pa, *b = pb;
    uint64_t start_a = wsap_cursor_start(*a), start_b = wsap_cursor_start(*b);
    if (start_a != start_b) return start_a < start_b ? -1 : 1;
    uint64_t end_a = wsap_cursor_end(*a), end_b = wsap_cursor_end(*b);
    if (end_a != end_b) return end_a < end_b ? -1 : 1;
    if (a->head != b->head) return a->head < b->head ? -1 : 1;
    return 0;
}

/* Adjacent selections stay distinct. Duplicate carets and interior overlaps merge. */
static bool cursor_follows(struct wsap_cursor a, struct wsap_cursor b)
{
    uint64_t last = wsap_cursor_end(a), next = wsap_cursor_start(b);
    return next > last || (next == last && (!wsap_cursor_empty(a) || !wsap_cursor_empty(b)));
}

static struct wsap_cursor clamp_cursor(const struct editor_text *text, struct wsap_cursor cur)
{
    bool empty = wsap_cursor_empty(cur);
    cur.head = text_clamp_utf8(text, cur.head);
    cur.anchor = empty ? cur.head : text_clamp_utf8(text, cur.anchor);
    return cur;
}

/* A pending edit borrows its input until clamping or sorting requires a copy.
 * In-place normalization cannot fail. Both callers supply a nonempty set. */
static bool normalize_items(struct wsap_cursor_snapshot *set,
                            const struct editor_text *text, bool borrowed)
{
    if (set->primary >= set->count) set->primary = set->count - 1;
    bool sorted = true;
    for (size_t i = 0; i < set->count; ++i) {
        struct wsap_cursor cur = set->items[i];
        if (text) cur = clamp_cursor(text, cur);
        if (i && !cursor_follows(set->items[i - 1], cur)) sorted = false;
        if (borrowed && (!sorted || cur.head != set->items[i].head ||
                         cur.anchor != set->items[i].anchor)) {
            if (set->count > SIZE_MAX / sizeof(cur)) return false;
            struct wsap_cursor *copy = malloc(set->count * sizeof(cur));
            if (!copy) return false;
            memcpy(copy, set->items, set->count * sizeof(cur));
            set->items = copy;
            borrowed = false;
        }
        if (!borrowed) set->items[i] = cur;
    }
    if (sorted) return true;

    struct wsap_cursor primary = set->items[set->primary];
    qsort(set->items, set->count, sizeof(*set->items), cmp_cursor);
    size_t out = 0;
    set->primary = SIZE_MAX;
    for (size_t i = 0; i < set->count; ++i) {
        struct wsap_cursor cur = set->items[i];
        bool selected = cur.anchor == primary.anchor && cur.head == primary.head;
        if (selected) cur = primary;
        if (out && !cursor_follows(set->items[out - 1], cur)) {
            struct wsap_cursor *prev = &set->items[out - 1];
            uint64_t start = wsap_cursor_start(*prev);
            uint64_t end = u64_max(wsap_cursor_end(*prev), wsap_cursor_end(cur));
            if (set->primary != out - 1) *prev = cur;
            bool forward = prev->head >= prev->anchor;
            prev->anchor = forward ? start : end;
            prev->head = forward ? end : start;
        } else {
            set->items[out++] = cur;
        }
        if (selected) set->primary = out - 1;
    }
    set->count = out;
    return true;
}

void wsap_cursors_normalize(struct wsap_cursors *cursors,
                            const struct editor_document *doc)
{
    if (!cursors) return;
    if (!cursors->count) {
        if (grow_array((void **)&cursors->items, &cursors->capacity, 1,
                       sizeof(*cursors->items))) wsap_cursors_set(cursors, 0, 0);
        return;
    }
    struct wsap_cursor_snapshot set = {cursors->items, cursors->count, cursors->primary};
    normalize_items(&set, editor_document_text(doc), false);
    cursors->count = set.count;
    cursors->primary = set.primary;
}

bool wsap_cursors_add(struct wsap_cursors *cursors, struct wsap_cursor cursor,
                      const struct editor_document *doc)
{
    if (!cursors) {
        return false;
    }
    if (!grow_array((void **)&cursors->items, &cursors->capacity,
                    cursors->count + 1, sizeof(*cursors->items))) {
        return false;
    }
    cursors->items[cursors->count] = cursor;
    cursors->primary = cursors->count;
    cursors->count++;
    wsap_cursors_normalize(cursors, doc);
    return true;
}

/* --- Selection undo/redo history --- */

static struct wsap_cursor_snapshot *history_at(struct wsap_cursors *cursors,
                                               size_t idx)
{
    size_t slot = (cursors->history_start + idx) % WSAP_CURSOR_HISTORY_CAP;
    return &cursors->history[slot];
}

static bool cursors_equal_snapshot(const struct wsap_cursors *cursors,
                                   const struct wsap_cursor_snapshot *snap)
{
    if (cursors->count != snap->count || cursors->primary != snap->primary) {
        return false;
    }
    for (size_t i = 0; i < cursors->count; i++) {
        if (cursors->items[i].anchor != snap->items[i].anchor ||
            cursors->items[i].head != snap->items[i].head) {
            return false;
        }
    }
    return true;
}

static bool snapshot_capture(const struct wsap_cursors *cursors,
                             struct wsap_cursor_snapshot *dst)
{
    struct wsap_cursor *copy = malloc(cursors->count * sizeof(*copy));
    if (!copy) {
        return false;
    }
    memcpy(copy, cursors->items, cursors->count * sizeof(*copy));
    dst->items = copy;
    dst->count = cursors->count;
    dst->primary = cursors->primary;
    return true;
}

static bool snapshot_restore(struct wsap_cursors *cursors,
                             const struct wsap_cursor_snapshot *src,
                             const struct editor_document *doc)
{
    if (!grow_array((void **)&cursors->items, &cursors->capacity, src->count,
                    sizeof(*cursors->items))) {
        return false;
    }
    memcpy(cursors->items, src->items, src->count * sizeof(*src->items));
    cursors->count = src->count;
    cursors->primary = src->primary < src->count ? src->primary : 0;
    wsap_cursors_normalize(cursors, doc);
    return true;
}

static void history_trim_after(struct wsap_cursors *cursors, size_t keep_count)
{
    while (cursors->history_count > keep_count) {
        cursors->history_count--;
        snapshot_free(history_at(cursors, cursors->history_count));
    }
}

static bool history_append(struct wsap_cursors *cursors)
{
    struct wsap_cursor_snapshot snap;
    if (!snapshot_capture(cursors, &snap)) {
        return false;
    }
    if (cursors->history_count == WSAP_CURSOR_HISTORY_CAP) {
        snapshot_free(&cursors->history[cursors->history_start]);
        cursors->history_start =
            (cursors->history_start + 1) % WSAP_CURSOR_HISTORY_CAP;
        cursors->history_count--;
        if (cursors->history_pos > 0) {
            cursors->history_pos--;
        }
    }
    *history_at(cursors, cursors->history_count) = snap;
    cursors->history_pos = cursors->history_count;
    cursors->history_count++;
    return true;
}

bool wsap_cursors_snapshot_push(struct wsap_cursors *cursors)
{
    if (!cursors || cursors->count == 0) {
        return false;
    }
    if (cursors->history_count > 0 &&
        cursors_equal_snapshot(cursors, history_at(cursors, cursors->history_pos))) {
        return true;
    }
    if (cursors->history_count > 0 &&
        cursors->history_pos + 1 < cursors->history_count) {
        history_trim_after(cursors, cursors->history_pos + 1);
    }
    return history_append(cursors);
}

bool wsap_cursors_undo(struct wsap_cursors *cursors,
                       const struct editor_document *doc)
{
    if (!cursors || cursors->history_count == 0) {
        return false;
    }
    const struct wsap_cursor_snapshot *cur =
        history_at(cursors, cursors->history_pos);
    if (!cursors_equal_snapshot(cursors, cur)) {
        /* Preserve the unsaved live selection as a redo step before stepping
         * back to the stored snapshot. */
        size_t restore_idx = cursors->history_pos;
        if (cursors->history_pos + 1 < cursors->history_count) {
            history_trim_after(cursors, cursors->history_pos + 1);
        }
        size_t old_count = cursors->history_count;
        if (!history_append(cursors)) {
            return false;
        }
        if (old_count == WSAP_CURSOR_HISTORY_CAP && restore_idx > 0) {
            restore_idx--;
        }
        cursors->history_pos = restore_idx;
        return snapshot_restore(cursors, history_at(cursors, restore_idx), doc);
    }
    if (cursors->history_pos == 0) {
        return false;
    }
    cursors->history_pos--;
    return snapshot_restore(cursors, history_at(cursors, cursors->history_pos),
                            doc);
}

bool wsap_cursors_redo(struct wsap_cursors *cursors,
                       const struct editor_document *doc)
{
    if (!cursors || cursors->history_count == 0) {
        return false;
    }
    if (cursors->history_pos + 1 >= cursors->history_count) {
        return false;
    }
    cursors->history_pos++;
    return snapshot_restore(cursors, history_at(cursors, cursors->history_pos),
                            doc);
}

/* --- Character classification and word/subword scanning --- */

enum word_motion {
    WORD_FORWARD = 0,
    WORD_BACKWARD = 1,
    WORD_END = 2,
    WORD_SUB = 4,
};

enum word_kind {
    WORD_SPACE, WORD_LETTER, WORD_UPPER, WORD_DIGIT, WORD_PUNCT,
};

static bool is_word_cp(uint32_t cp)
{
    return cp >= 0x80u || cp == '_' || (cp >= '0' && cp <= '9') ||
           ((cp | 32u) >= 'a' && (cp | 32u) <= 'z');
}

/* All bytes of a non-ASCII code point have the same class, so a boundary
 * can never split a UTF-8 sequence, even across two pieces. */
static enum word_kind word_kind(unsigned char c, bool sub)
{
    if (c == ' ' || (c >= '\t' && c <= '\r')) return WORD_SPACE;
    if (!sub) return is_word_cp(c) ? WORD_LETTER : WORD_PUNCT;
    if (c == '_') return WORD_SPACE;
    if (c >= 'A' && c <= 'Z') return WORD_UPPER;
    if (c >= '0' && c <= '9') return WORD_DIGIT;
    if (c >= 0x80 || (c >= 'a' && c <= 'z')) return WORD_LETTER;
    return WORD_PUNCT;
}

static uint64_t word_target(const struct editor_text *text, uint64_t pos, unsigned motion)
{
    const bool back = motion & WORD_BACKWARD;
    const bool end = motion & WORD_END;
    const bool sub = motion & WORD_SUB;
    const uint64_t len = editor_text_length(text);
    pos = u64_min(pos, len);
    /* Each block includes the byte before the first boundary and one
     * lookahead byte for an acronym followed by a title (HTTPServer). */
    enum { BLOCK = 512 };
    char local[BLOCK + 2];
    while (back ? pos > 1 : len - pos > 1) {
        size_t count = u64_min(BLOCK, back ? pos - 1 : len - pos - 1);
        uint64_t start = back ? pos - 1 - count : pos;
        size_t size = count + 1 + (start + count + 1 < len);
        char *heap;
        const char *buf = editor_text_read(text, start, size, local, sizeof(local), &heap);
        if (!buf) return pos;
        enum word_kind adjacent = word_kind(buf[back ? count : 0], sub);
        for (size_t j = 0; j < count; ++j) {
            size_t i = back ? count - j : j + 1;
            enum word_kind next = word_kind(buf[back ? i - 1 : i], sub);
            enum word_kind left = back ? next : adjacent;
            enum word_kind right = back ? adjacent : next;
            adjacent = next;
            if ((end ? left : right) == WORD_SPACE) continue;
            if (left == WORD_UPPER && right == WORD_LETTER) continue;
            if (left == right && (right != WORD_UPPER || i + 1 >= size ||
                word_kind(buf[i + 1], true) != WORD_LETTER)) continue;
            /* A previous subword end must precede the line break. */
            if (back && sub && end && buf[i] == '\n') continue;
            return start + i;
        }
        pos = back ? pos - count : pos + count;
    }
    return back ? 0 : len;
}

/* --- Movement helpers --- */

static void apply_target(struct wsap_cursor *c, uint64_t target, bool extend)
{
    c->head = target;
    if (!extend) {
        c->anchor = target;
    }
}

typedef uint64_t (*target_fn)(const struct editor_text *text, uint64_t pos, unsigned motion);

/* Starts again behind collapsed lines that a move would end in. Stays in place
 * if there is no visible text behind them. */
static uint64_t visible_target(const struct wsap_cursors *cursors, const struct editor_text *text,
                               target_fn find, uint64_t from, unsigned motion)
{
    uint64_t target = find(text, from, motion), edge = target;
    while (editor_folds_leave(cursors->folds, text, target > from, &edge)) {
        target = find(text, edge, motion);
        if (edge > from ? target <= edge : target >= edge) return from;
        edge = target;
    }
    return target;
}

static uint64_t char_target(const struct editor_text *text, uint64_t pos, unsigned motion)
{
    return motion & WORD_BACKWARD ? text_utf8_prev(text, pos) : text_utf8_next(text, pos);
}

void wsap_cursors_move_left(struct wsap_cursors *cursors,
                            const struct editor_document *doc, bool extend)
{
    if (!cursors || !doc) {
        return;
    }
    const struct editor_text *text = editor_document_text(doc);
    for (size_t i = 0; i < cursors->count; i++) {
        struct wsap_cursor *c = &cursors->items[i];
        c->has_preferred_col = false;
        if (!extend && !wsap_cursor_empty(*c)) {
            uint64_t s = wsap_cursor_start(*c);
            c->anchor = s;
            c->head = s;
        } else {
            apply_target(c, visible_target(cursors, text, char_target, c->head, WORD_BACKWARD), extend);
        }
    }
    wsap_cursors_normalize(cursors, doc);
}

void wsap_cursors_move_right(struct wsap_cursors *cursors,
                             const struct editor_document *doc, bool extend)
{
    if (!cursors || !doc) {
        return;
    }
    const struct editor_text *text = editor_document_text(doc);
    for (size_t i = 0; i < cursors->count; i++) {
        struct wsap_cursor *c = &cursors->items[i];
        c->has_preferred_col = false;
        if (!extend && !wsap_cursor_empty(*c)) {
            uint64_t e = wsap_cursor_end(*c);
            c->anchor = e;
            c->head = e;
        } else {
            apply_target(c, visible_target(cursors, text, char_target, c->head, WORD_FORWARD), extend);
        }
    }
    wsap_cursors_normalize(cursors, doc);
}

static void move_vertical(struct wsap_cursors *cursors,
                          const struct editor_document *doc, int64_t delta,
                          bool extend)
{
    if (!cursors || !doc) {
        return;
    }
    const struct editor_text *text = editor_document_text(doc);
    uint32_t line_count = editor_text_line_count(text);
    if (line_count == 0) {
        return;
    }
    for (size_t i = 0; i < cursors->count; i++) {
        struct wsap_cursor *c = &cursors->items[i];
        uint32_t cur_line = 0;
        if (!editor_text_locate(text, c->head, &cur_line, NULL)) {
            continue;
        }
        if (!c->has_preferred_col) {
            c->preferred_col = wsap_visible_column(&cursors->gaps, text, c->head);
            c->has_preferred_col = true;
        }
        uint32_t target_line = editor_folds_step(cursors->folds, cur_line, delta, line_count);
        uint64_t off = wsap_offset_at_visible_column(&cursors->gaps, text, target_line, c->preferred_col);
        apply_target(c, off, extend);
    }
    wsap_cursors_normalize(cursors, doc);
}

void wsap_cursors_move_up(struct wsap_cursors *cursors,
                          const struct editor_document *doc, bool extend)
{
    move_vertical(cursors, doc, -1, extend);
}

void wsap_cursors_move_down(struct wsap_cursors *cursors,
                            const struct editor_document *doc, bool extend)
{
    move_vertical(cursors, doc, 1, extend);
}

void wsap_cursors_move_page_up(struct wsap_cursors *cursors,
                               const struct editor_document *doc,
                               uint32_t page_lines, bool extend)
{
    uint32_t step = page_lines ? page_lines : 1;
    move_vertical(cursors, doc, -(int64_t)step, extend);
}

void wsap_cursors_move_page_down(struct wsap_cursors *cursors,
                                 const struct editor_document *doc,
                                 uint32_t page_lines, bool extend)
{
    uint32_t step = page_lines ? page_lines : 1;
    move_vertical(cursors, doc, (int64_t)step, extend);
}

void wsap_cursors_move_line_start(struct wsap_cursors *cursors,
                                  const struct editor_document *doc,
                                  bool extend)
{
    if (!cursors || !doc) {
        return;
    }
    const struct editor_text *text = editor_document_text(doc);
    for (size_t i = 0; i < cursors->count; i++) {
        struct wsap_cursor *c = &cursors->items[i];
        c->has_preferred_col = false;
        uint32_t line_idx = 0;
        if (!editor_text_locate(text, c->head, &line_idx, NULL)) {
            continue;
        }
        struct editor_line line;
        if (!editor_text_line(text, line_idx, &line)) continue;
        uint64_t fn_off = line.start + leading_space(text, line.start, line.length, false);
        uint64_t target = (c->head == fn_off) ? line.start : fn_off;
        apply_target(c, target, extend);
    }
    wsap_cursors_normalize(cursors, doc);
}

void wsap_cursors_move_line_start_hard(struct wsap_cursors *cursors,
                                       const struct editor_document *doc,
                                       bool extend)
{
    if (!cursors || !doc) {
        return;
    }
    const struct editor_text *text = editor_document_text(doc);
    for (size_t i = 0; i < cursors->count; i++) {
        struct wsap_cursor *c = &cursors->items[i];
        c->has_preferred_col = false;
        uint32_t line_idx = 0;
        if (!editor_text_locate(text, c->head, &line_idx, NULL)) {
            continue;
        }
        struct editor_line line;
        if (editor_text_line(text, line_idx, &line)) {
            apply_target(c, line.start, extend);
        }
    }
    wsap_cursors_normalize(cursors, doc);
}

void wsap_cursors_move_line_end(struct wsap_cursors *cursors,
                                const struct editor_document *doc,
                                bool extend)
{
    if (!cursors || !doc) {
        return;
    }
    const struct editor_text *text = editor_document_text(doc);
    for (size_t i = 0; i < cursors->count; i++) {
        struct wsap_cursor *c = &cursors->items[i];
        c->has_preferred_col = false;
        uint32_t line_idx = 0;
        if (!editor_text_locate(text, c->head, &line_idx, NULL)) {
            continue;
        }
        struct editor_line line;
        if (editor_text_line(text, line_idx, &line)) {
            apply_target(c, line.start + line.length, extend);
        }
    }
    wsap_cursors_normalize(cursors, doc);
}

void wsap_cursors_move_doc_start(struct wsap_cursors *cursors,
                                 const struct editor_document *doc,
                                 bool extend)
{
    if (!cursors || !doc) {
        return;
    }
    for (size_t i = 0; i < cursors->count; i++) {
        cursors->items[i].has_preferred_col = false;
        apply_target(&cursors->items[i], 0, extend);
    }
    wsap_cursors_normalize(cursors, doc);
}

void wsap_cursors_move_doc_end(struct wsap_cursors *cursors,
                               const struct editor_document *doc, bool extend)
{
    if (!cursors || !doc) {
        return;
    }
    const struct editor_text *text = editor_document_text(doc);
    uint64_t end = editor_text_length(text);
    if (editor_folds_leave(cursors->folds, text, false, &end)) end = text_utf8_prev(text, end);
    for (size_t i = 0; i < cursors->count; i++) {
        cursors->items[i].has_preferred_col = false;
        apply_target(&cursors->items[i], end, extend);
    }
    wsap_cursors_normalize(cursors, doc);
}

static bool line_is_blank(const struct editor_text *text, uint32_t line_idx)
{
    struct editor_line line;
    return !editor_text_line(text, line_idx, &line) ||
           leading_space(text, line.start, line.length, true) == line.length;
}

static uint64_t paragraph_target(const struct editor_text *text, uint64_t pos, unsigned motion)
{
    uint32_t line = 0, last = editor_text_line_count(text) - 1;
    editor_text_locate(text, pos, &line, NULL);
    if (motion & WORD_BACKWARD) {
        if (line > 0) line--;
        while (line > 0 && line_is_blank(text, line)) line--;
        while (line > 0 && !line_is_blank(text, line - 1)) line--;
    } else {
        while (line < last && !line_is_blank(text, line)) line++;
        while (line < last && line_is_blank(text, line)) line++;
    }
    struct editor_line target;
    return editor_text_line(text, line, &target) ? target.start : pos;
}

static void apply_motion(struct wsap_cursors *cursors, const struct editor_document *doc,
                         target_fn find, unsigned motion, bool extend)
{
    if (!cursors || !doc) return;
    const struct editor_text *text = editor_document_text(doc);
    for (size_t i = 0; i < cursors->count; i++) {
        struct wsap_cursor *c = &cursors->items[i];
        c->has_preferred_col = false;
        apply_target(c, visible_target(cursors, text, find, c->head, motion), extend);
    }
    wsap_cursors_normalize(cursors, doc);
}

void wsap_cursors_move_paragraph_prev(struct wsap_cursors *cursors,
                                      const struct editor_document *doc,
                                      bool extend)
{
    apply_motion(cursors, doc, paragraph_target, WORD_BACKWARD, extend);
}

void wsap_cursors_move_paragraph_next(struct wsap_cursors *cursors,
                                      const struct editor_document *doc,
                                      bool extend)
{
    apply_motion(cursors, doc, paragraph_target, WORD_FORWARD, extend);
}

void wsap_cursors_move_word_prev_start(struct wsap_cursors *cursors,
                                       const struct editor_document *doc,
                                       bool extend)
{
    apply_motion(cursors, doc, word_target, WORD_BACKWARD, extend);
}

void wsap_cursors_move_word_prev_end(struct wsap_cursors *cursors,
                                     const struct editor_document *doc,
                                     bool extend)
{
    apply_motion(cursors, doc, word_target, WORD_BACKWARD | WORD_END, extend);
}

void wsap_cursors_move_word_next_start(struct wsap_cursors *cursors,
                                       const struct editor_document *doc,
                                       bool extend)
{
    apply_motion(cursors, doc, word_target, WORD_FORWARD, extend);
}

void wsap_cursors_move_word_next_end(struct wsap_cursors *cursors,
                                     const struct editor_document *doc,
                                     bool extend)
{
    apply_motion(cursors, doc, word_target, WORD_FORWARD | WORD_END, extend);
}

void wsap_cursors_move_subword_prev_start(struct wsap_cursors *cursors,
                                          const struct editor_document *doc,
                                          bool extend)
{
    apply_motion(cursors, doc, word_target, WORD_SUB | WORD_BACKWARD, extend);
}

void wsap_cursors_move_subword_prev_end(struct wsap_cursors *cursors,
                                        const struct editor_document *doc,
                                        bool extend)
{
    apply_motion(cursors, doc, word_target, WORD_SUB | WORD_BACKWARD | WORD_END, extend);
}

void wsap_cursors_move_subword_next_start(struct wsap_cursors *cursors,
                                          const struct editor_document *doc,
                                          bool extend)
{
    apply_motion(cursors, doc, word_target, WORD_SUB | WORD_FORWARD, extend);
}

void wsap_cursors_move_subword_next_end(struct wsap_cursors *cursors,
                                        const struct editor_document *doc,
                                        bool extend)
{
    apply_motion(cursors, doc, word_target, WORD_SUB | WORD_FORWARD | WORD_END, extend);
}

static bool is_open_bracket(char c)
{
    return c == '(' || c == '[' || c == '{';
}

static bool is_close_bracket(char c)
{
    return c == ')' || c == ']' || c == '}';
}

static char matching_bracket(char c)
{
    switch (c) {
    case '(':
        return ')';
    case ')':
        return '(';
    case '[':
        return ']';
    case ']':
        return '[';
    case '{':
        return '}';
    case '}':
        return '{';
    default:
        return '\0';
    }
}

/* Marks code bytes that lie outside quoted strings and line/block comments. */
static unsigned char *build_code_mask(const char *buf, size_t len)
{
    unsigned char *mask = malloc(len ? len : 1);
    if (!mask) {
        return NULL;
    }
    memset(mask, 1, len);
    bool in_line_cmt = false;
    bool in_block_cmt = false;
    char quote = 0;
    for (size_t i = 0; i < len; i++) {
        char c = buf[i];
        char next = (i + 1 < len) ? buf[i + 1] : '\0';
        if (in_line_cmt) {
            mask[i] = 0;
            if (c == '\n') {
                in_line_cmt = false;
            }
            continue;
        }
        if (in_block_cmt) {
            mask[i] = 0;
            if (c == '*' && next == '/') {
                mask[i + 1] = 0;
                i++;
                in_block_cmt = false;
            }
            continue;
        }
        if (quote != 0) {
            mask[i] = 0;
            if (c == '\\' && i + 1 < len) {
                mask[i + 1] = 0;
                i++;
            } else if (c == quote) {
                quote = 0;
            }
            continue;
        }
        if (c == '/' && next == '/') {
            mask[i] = 0;
            mask[i + 1] = 0;
            i++;
            in_line_cmt = true;
            continue;
        }
        if (c == '/' && next == '*') {
            mask[i] = 0;
            mask[i + 1] = 0;
            i++;
            in_block_cmt = true;
            continue;
        }
        if (c == '"' || c == '\'') {
            mask[i] = 0;
            quote = c;
        }
    }
    return mask;
}

static bool find_pair_from(const char *buf, const unsigned char *mask,
                           size_t len, size_t pos, size_t *out_match)
{
    if (pos >= len || !mask[pos]) {
        return false;
    }
    char c = buf[pos];
    if (is_open_bracket(c)) {
        char target = matching_bracket(c);
        size_t depth = 1;
        for (size_t i = pos + 1; i < len; i++) {
            if (!mask[i]) {
                continue;
            }
            if (buf[i] == c) {
                depth++;
            } else if (buf[i] == target) {
                depth--;
                if (depth == 0) {
                    *out_match = i;
                    return true;
                }
            }
        }
        return false;
    }
    if (is_close_bracket(c)) {
        char target = matching_bracket(c);
        size_t depth = 1;
        for (size_t i = pos; i > 0; i--) {
            size_t idx = i - 1;
            if (!mask[idx]) {
                continue;
            }
            if (buf[idx] == c) {
                depth++;
            } else if (buf[idx] == target) {
                depth--;
                if (depth == 0) {
                    *out_match = idx;
                    return true;
                }
            }
        }
        return false;
    }
    return false;
}

void wsap_cursors_move_enclosing_bracket(struct wsap_cursors *cursors,
                                         const struct editor_document *doc,
                                         bool extend)
{
    if (!cursors || !doc) {
        return;
    }
    size_t len = 0;
    char *buf = editor_text_dup(editor_document_text(doc), &len);
    if (!buf) {
        return;
    }
    unsigned char *mask = build_code_mask(buf, len);
    if (!mask) {
        free(buf);
        return;
    }
    for (size_t i = 0; i < cursors->count; i++) {
        struct wsap_cursor *c = &cursors->items[i];
        c->has_preferred_col = false;
        size_t pos = c->head <= len ? (size_t)c->head : len;
        size_t match = 0;
        if (pos < len && mask[pos] &&
            (is_open_bracket(buf[pos]) || is_close_bracket(buf[pos])) &&
            find_pair_from(buf, mask, len, pos, &match)) {
            apply_target(c, (uint64_t)match, extend);
            continue;
        }
        /* Scan backward for the nearest unmatched opening bracket. */
        size_t stack_depth[3] = {0, 0, 0};
        for (size_t k = pos; k > 0; k--) {
            size_t idx = k - 1;
            if (!mask[idx]) {
                continue;
            }
            char ch = buf[idx];
            int kind = -1;
            bool opening = false;
            if (ch == '(') { kind = 0; opening = true; }
            else if (ch == ')') { kind = 0; }
            else if (ch == '[') { kind = 1; opening = true; }
            else if (ch == ']') { kind = 1; }
            else if (ch == '{') { kind = 2; opening = true; }
            else if (ch == '}') { kind = 2; }
            if (kind < 0) {
                continue;
            }
            if (!opening) {
                stack_depth[kind]++;
            } else if (stack_depth[kind] > 0) {
                stack_depth[kind]--;
            } else {
                apply_target(c, (uint64_t)idx, extend);
                break;
            }
        }
    }
    free(mask);
    free(buf);
    wsap_cursors_normalize(cursors, doc);
}

bool wsap_cursors_add_above(struct wsap_cursors *cursors,
                            const struct editor_document *doc)
{
    if (!cursors || !doc || cursors->count == 0) {
        return false;
    }
    const struct editor_text *text = editor_document_text(doc);
    struct wsap_cursor *top = &cursors->items[0];
    uint32_t line_idx = 0;
    if (!editor_text_locate(text, top->head, &line_idx, NULL)) {
        return false;
    }
    uint32_t above = editor_folds_step(cursors->folds, line_idx, -1, editor_text_line_count(text));
    if (above >= line_idx) {
        return false;
    }
    uint64_t pref = top->has_preferred_col
                        ? top->preferred_col
                        : wsap_visible_column(&cursors->gaps, text, top->head);
    top->preferred_col = pref;
    top->has_preferred_col = true;
    uint64_t off = wsap_offset_at_visible_column(&cursors->gaps, text, above, pref);
    struct wsap_cursor added = {off, off, pref, true};
    return wsap_cursors_add(cursors, added, doc);
}

bool wsap_cursors_add_below(struct wsap_cursors *cursors,
                            const struct editor_document *doc)
{
    if (!cursors || !doc || cursors->count == 0) {
        return false;
    }
    const struct editor_text *text = editor_document_text(doc);
    uint32_t line_count = editor_text_line_count(text);
    struct wsap_cursor *bot = &cursors->items[cursors->count - 1];
    uint32_t line_idx = 0;
    if (!editor_text_locate(text, bot->head, &line_idx, NULL)) {
        return false;
    }
    uint32_t below = editor_folds_step(cursors->folds, line_idx, 1, line_count);
    if (below <= line_idx) {
        return false;
    }
    uint64_t pref = bot->has_preferred_col
                        ? bot->preferred_col
                        : wsap_visible_column(&cursors->gaps, text, bot->head);
    bot->preferred_col = pref;
    bot->has_preferred_col = true;
    uint64_t off = wsap_offset_at_visible_column(&cursors->gaps, text, below, pref);
    struct wsap_cursor added = {off, off, pref, true};
    return wsap_cursors_add(cursors, added, doc);
}

void wsap_cursors_select_line(struct wsap_cursors *cursors,
                              const struct editor_document *doc)
{
    if (!cursors || !doc) {
        return;
    }
    const struct editor_text *text = editor_document_text(doc);
    for (size_t i = 0; i < cursors->count; i++) {
        struct wsap_cursor *c = &cursors->items[i];
        uint64_t s = wsap_cursor_start(*c);
        uint64_t e = wsap_cursor_end(*c);
        uint32_t l0 = 0, l1 = 0;
        if (!editor_text_locate(text, s, &l0, NULL) ||
            !editor_text_locate(text, e, &l1, NULL)) {
            continue;
        }
        struct editor_line line0, line1;
        if (!editor_text_line(text, l0, &line0) ||
            !editor_text_line(text, l1, &line1)) {
            continue;
        }
        c->anchor = line0.start;
        c->head = line1.end;
        c->has_preferred_col = false;
    }
    wsap_cursors_normalize(cursors, doc);
}

void wsap_cursors_select_all(struct wsap_cursors *cursors,
                             const struct editor_document *doc)
{
    if (!cursors || !doc) {
        return;
    }
    uint64_t total = editor_text_length(editor_document_text(doc));
    wsap_cursors_set(cursors, 0, total);
}

void wsap_cursors_collapse_to_primary(struct wsap_cursors *cursors)
{
    if (!cursors || cursors->count == 0) {
        return;
    }
    struct wsap_cursor p = *wsap_cursors_primary_const(cursors);
    cursors->items[0] = p;
    cursors->count = 1;
    cursors->primary = 0;
}

static bool selection_bounds(const struct editor_text *text, struct wsap_cursor cursor,
                             size_t *start, size_t *end)
{
    uint64_t length = editor_text_length(text);
    if (!length || length > SIZE_MAX || wsap_cursor_end(cursor) > length) return false;
    if (!wsap_cursor_empty(cursor)) {
        *start = (size_t)wsap_cursor_start(cursor);
        *end = (size_t)wsap_cursor_end(cursor);
        return true;
    }
    uint64_t pos = cursor.head;
    size_t n;
    const char *p = editor_text_span(text, pos, &n);
    if (!p || !is_word_cp((unsigned char)*p)) {
        if (!pos) return false;
        p = editor_text_span(text, --pos, &n);
        if (!p || !is_word_cp((unsigned char)*p)) return false;
    }
    *start = (size_t)word_target(text, pos + 1, WORD_BACKWARD);
    *end = (size_t)word_target(text, pos, WORD_END);
    return *start < *end;
}

static bool overlaps_selection(const struct wsap_cursors *cursors, size_t start, size_t length)
{
    size_t lo = 0, hi = cursors->count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (wsap_cursor_end(cursors->items[mid]) <= start) lo = mid + 1;
        else hi = mid;
    }
    return lo < cursors->count && wsap_cursor_start(cursors->items[lo]) < start + length;
}

struct occurrence_search {
    struct editor_literal query;
    char local[8192];
    char *buf;
    size_t capacity;
};

static bool start_search(struct occurrence_search *search, const char *needle,
                         size_t n, bool sensitive)
{
    if (!needle || !n || n > SIZE_MAX / 2) return false;
    search->query = editor_literal_make(needle, n, sensitive);
    search->capacity = n > sizeof(search->local) / 2 ? 2 * n : sizeof(search->local);
    search->buf = search->capacity > sizeof(search->local) ? malloc(search->capacity) : search->local;
    return search->buf != NULL;
}

static size_t find_occurrence(struct occurrence_search *search, const struct editor_text *text,
                              const struct wsap_cursors *cursors, bool forward,
                              size_t begin, size_t end)
{
    const struct editor_literal *q = &search->query;
    while (end - begin >= q->length) {
        if (forward) {
            size_t length;
            const char *p = editor_literal_window(text, begin, end, q->length, search->buf,
                                                   search->capacity, &length);
            size_t after = length - q->length + 1;
            size_t pos = 0;
            while (pos < after) {
                const char *hit = editor_literal_find(q, p + pos, after - pos);
                if (!hit) break;
                pos = (size_t)(hit - p);
                if (!overlaps_selection(cursors, begin + pos, q->length)) return begin + pos;
                ++pos;
            }
            begin += after;
        } else {
            size_t length = u64_min(end - begin, search->capacity);
            size_t from = end - length;
            char *heap;
            const char *p = editor_text_read(text, from, length, search->buf, search->capacity, &heap);
            if (!p) return SIZE_MAX;
            for (size_t pos = length - q->length + 1; pos > 0; ) {
                unsigned char c = (unsigned char)p[--pos];
                if ((q->fold_first ? literal_lower(c) : c) == q->first &&
                    literal_tail(q, p + pos) &&
                    !overlaps_selection(cursors, from + pos, q->length)) return from + pos;
            }
            end = from + q->length - 1;
        }
    }
    return SIZE_MAX;
}

static bool select_match_step(struct wsap_cursors *cursors,
                              const struct editor_document *doc, bool forward,
                              bool case_sensitive, bool replace_newest)
{
    if (!cursors || !doc || !cursors->count) return false;
    const struct editor_text *text = editor_document_text(doc);
    struct wsap_cursor *p = wsap_cursors_primary(cursors);
    size_t ns, ne;
    if (!selection_bounds(text, *p, &ns, &ne)) return false;
    if (wsap_cursor_empty(*p)) {
        /* Expanding a caret inside a partially selected word could merge it
         * with a neighboring selection during normalization. */
        if (replace_newest &&
            ((p != cursors->items && wsap_cursor_end(p[-1]) > ns) ||
             (p + 1 < cursors->items + cursors->count && wsap_cursor_start(p[1]) < ne)))
            return false;
        p->anchor = ns;
        p->head = ne;
        p->has_preferred_col = false;
        wsap_cursors_normalize(cursors, doc);
        return true;
    }
    char local[256], *heap;
    const char *needle = editor_text_read(text, ns, ne - ns, local, sizeof(local), &heap);
    struct occurrence_search search;
    if (!start_search(&search, needle, ne - ns, case_sensitive)) {
        free(heap);
        return false;
    }
    size_t len = (size_t)editor_text_length(text);
    const struct wsap_cursor *edge = replace_newest ? p :
        &cursors->items[forward ? cursors->count - 1 : 0];
    size_t pivot = forward ? wsap_cursor_end(*edge) : wsap_cursor_start(*edge);
    if (pivot > len) pivot = len;
    size_t hit = find_occurrence(&search, text, cursors, forward,
                                 forward ? pivot : 0, forward ? len : pivot);
    if (hit == SIZE_MAX)
        hit = find_occurrence(&search, text, cursors, forward,
                              forward ? 0 : pivot, forward ? pivot : len);
    if (search.buf != search.local) free(search.buf);
    free(heap);
    if (hit == SIZE_MAX) return false;
    size_t end = hit + (ne - ns);
    if (!replace_newest)
        return wsap_cursors_add(cursors, (struct wsap_cursor){hit, end, 0, false}, doc);
    bool reversed = p->head < p->anchor;
    *p = (struct wsap_cursor){reversed ? end : hit, reversed ? hit : end, 0, false};
    wsap_cursors_normalize(cursors, doc);
    return true;
}

bool wsap_cursors_select_next_match(struct wsap_cursors *cursors,
                                    const struct editor_document *doc,
                                    bool case_sensitive)
{
    return select_match_step(cursors, doc, true, case_sensitive, false);
}

bool wsap_cursors_select_prev_match(struct wsap_cursors *cursors,
                                    const struct editor_document *doc,
                                    bool case_sensitive)
{
    return select_match_step(cursors, doc, false, case_sensitive, false);
}

bool wsap_cursors_skip_match(struct wsap_cursors *cursors,
                             const struct editor_document *doc,
                             bool forward, bool case_sensitive)
{
    return select_match_step(cursors, doc, forward, case_sensitive, true);
}

size_t wsap_cursors_select_all_matches(struct wsap_cursors *cursors,
                                       const struct editor_document *doc,
                                       bool case_sensitive)
{
    if (!cursors || !doc || !cursors->count) return 0;
    const struct editor_text *text = editor_document_text(doc);
    size_t ns, ne;
    if (!selection_bounds(text, *wsap_cursors_primary_const(cursors), &ns, &ne)) return 0;
    char local[256], *heap;
    const char *needle = editor_text_read(text, ns, ne - ns, local, sizeof(local), &heap);
    struct occurrence_search search;
    if (!start_search(&search, needle, ne - ns, case_sensitive)) {
        free(heap);
        return 0;
    }
    size_t n = ne - ns, len = (size_t)editor_text_length(text);
    struct wsap_cursor *matches = NULL;
    size_t count = 0, cap = 0, primary = 0, begin = 0;
    while (len - begin >= n) {
        size_t length;
        const char *p = editor_literal_window(text, begin, len, n, search.buf, search.capacity, &length);
        size_t after = length - n + 1;
        size_t pos = 0;
        while (pos < after) {
            const char *hit = editor_literal_find(&search.query, p + pos, after - pos);
            if (!hit) break;
            pos = (size_t)(hit - p);
            if (!grow_array((void **)&matches, &cap, count + 1, sizeof(*matches))) {
                free(matches);
                count = 0;
                goto done;
            }
            if (begin + pos == ns) primary = count;
            matches[count++] = (struct wsap_cursor){begin + pos, begin + pos + n, 0, false};
            pos += n;
        }
        begin += pos > after ? pos : after;
    }
    if (count) {
        free(cursors->items);
        cursors->items = matches;
        cursors->count = count;
        cursors->capacity = cap;
        cursors->primary = primary;
        /* Exact matches of a character-aligned selection are already
         * aligned, sorted, and nonoverlapping. */
        if (text_clamp_utf8(text, ns) != ns || text_clamp_utf8(text, ne) != ne)
            wsap_cursors_normalize(cursors, doc);
    }
done:
    if (search.buf != search.local) free(search.buf);
    free(heap);
    return count;
}

/* --- Multi-cursor edit helpers --- */

static void shift_cursors_after(struct wsap_cursors *cursors, size_t start_idx,
                                uint64_t ins_len, uint64_t remove)
{
    for (size_t j = start_idx; j < cursors->count; j++) {
        if (ins_len >= remove) {
            uint64_t add = ins_len - remove;
            cursors->items[j].anchor += add;
            cursors->items[j].head += add;
        } else {
            uint64_t sub = remove - ins_len;
            cursors->items[j].anchor =
                cursors->items[j].anchor > sub ? cursors->items[j].anchor - sub : 0;
            cursors->items[j].head =
                cursors->items[j].head > sub ? cursors->items[j].head - sub : 0;
        }
    }
}

static bool apply_cursor_replace(struct wsap_cursors *cursors,
                                 struct editor_document *doc, size_t idx,
                                 uint64_t del_start, uint64_t del_end,
                                 const char *ins, size_t ins_len,
                                 uint64_t new_anchor, uint64_t new_head)
{
    uint64_t remove = del_end - del_start;
    if (remove == 0 && ins_len == 0) {
        cursors->items[idx].anchor = new_anchor;
        cursors->items[idx].head = new_head;
        cursors->items[idx].has_preferred_col = false;
        return true;
    }
    if (!editor_document_replace(doc, del_start, remove, ins ? ins : "",
                                 ins_len)) {
        return false;
    }
    cursors->items[idx].anchor = new_anchor;
    cursors->items[idx].head = new_head;
    cursors->items[idx].has_preferred_col = false;
    shift_cursors_after(cursors, idx + 1, ins_len, remove);
    return true;
}

bool wsap_edit_try_wrap(struct wsap_cursors *cursors, struct editor_document *doc,
                        uint32_t typed)
{
    char open, close;
    if (!cursors || !doc || typed > 0x7f ||
        !editor_delimiter_pair((char)typed, &open, &close)) return false;
    for (size_t i = 0; i < cursors->count; ++i) {
        if (wsap_cursor_empty(cursors->items[i])) continue;
        /* Even on failure, never fall through to replacing selected text. */
        wsap_edit_wrap_selections(cursors->items, cursors->count, doc, open, close);
        return true;
    }
    return false;
}

bool wsap_edit_wrap_selections(struct wsap_cursor *items, size_t count,
                               struct editor_document *doc, char open, char close)
{
    struct editor_replacement single[2];
    if (!items || !count || count > SIZE_MAX / sizeof(single)) return false;
    struct editor_replacement *edits = count == 1u ? single : malloc(count * sizeof(single));
    if (!edits) return false;
    for (size_t i = 0; i < count; ++i) {
        edits[2 * i] = (struct editor_replacement){wsap_cursor_start(items[i]), 0, &open, 1};
        edits[2 * i + 1] = (struct editor_replacement){wsap_cursor_end(items[i]), 0, &close, 1};
    }
    bool ok = editor_document_replace_many(doc, edits, 2 * count);
    if (edits != single) free(edits);
    if (!ok) return false;

    for (size_t i = 0; i < count; ++i) {
        /* Both delimiters of each earlier range, then our opening one. */
        items[i].anchor += 2 * i + 1;
        items[i].head += 2 * i + 1;
        items[i].has_preferred_col = false;
    }
    return true;
}

static bool insert_many(struct wsap_cursors *cursors, struct editor_document *doc,
                        const char *utf8, size_t len)
{
    struct wsap_cursor_snapshot set = {cursors->items, cursors->count, cursors->primary};
    struct editor_replacement local[8];
    if (set.count > SIZE_MAX / sizeof(*local) ||
        !normalize_items(&set, editor_document_text(doc), true)) return false;

    size_t capacity = set.count;
    if (!len) {
        for (size_t i = 0; i < set.count; ++i)
            capacity -= wsap_cursor_empty(set.items[i]);
    }
    struct editor_replacement *edits =
        capacity <= 8 ? local : malloc(capacity * sizeof(*edits));
    bool ok = false;
    if (edits) {
        size_t count = 0;
        for (size_t i = 0; i < set.count; ++i) {
            uint64_t start = wsap_cursor_start(set.items[i]);
            uint64_t remove = wsap_cursor_end(set.items[i]) - start;
            if (remove || len)
                edits[count++] = (struct editor_replacement){start, remove, utf8, len};
        }
        ok = !count || editor_document_replace_many(doc, edits, count);
        if (edits != local) free(edits);
    }
    if (ok) {
        uint64_t removed = 0, inserted = 0;
        for (size_t i = 0; i < set.count; ++i) {
            uint64_t start = wsap_cursor_start(set.items[i]);
            inserted += len;
            uint64_t caret = start - removed + inserted;
            removed += wsap_cursor_end(set.items[i]) - start;
            cursors->items[i] = (struct wsap_cursor){.anchor = caret, .head = caret};
        }
        cursors->count = set.count;
        cursors->primary = set.primary;
        wsap_cursors_normalize(cursors, doc);
    }
    if (set.items != cursors->items) free(set.items);
    return ok;
}

bool wsap_edit_insert(struct wsap_cursors *cursors,
                      struct editor_document *doc, const char *utf8,
                      size_t len)
{
    if (!cursors || !doc || editor_document_read_only(doc) || (!utf8 && len)) return false;
    if (cursors->count > 1) return insert_many(cursors, doc, utf8, len);
    /* Keep consecutive single-cursor keystrokes in the same typing undo group. */
    if (cursors->count) {
        struct wsap_cursor cur = clamp_cursor(editor_document_text(doc), cursors->items[0]);
        uint64_t start = wsap_cursor_start(cur);
        uint64_t end = wsap_cursor_end(cur);
        if (!apply_cursor_replace(cursors, doc, 0, start, end, utf8, len,
                                  start + len, start + len)) return false;
    }
    wsap_cursors_normalize(cursors, doc);
    return true;
}

static int cmp_replacement(const void *pa, const void *pb)
{
    const struct editor_replacement *a = pa;
    const struct editor_replacement *b = pb;
    if (a->offset != b->offset) return a->offset < b->offset ? -1 : 1;
    if (a->remove != b->remove) return a->remove < b->remove ? -1 : 1;
    return 0;
}

enum delete_mode {
    DELETE_MOTION = 0,
    DELETE_BACKSPACE,
    DELETE_FORWARD,
    DELETE_LINE_START,
    DELETE_LINE_END,
};

static bool edit_delete_ranges(struct wsap_cursors *cursors,
                               struct editor_document *doc,
                               enum delete_mode mode, unsigned motion,
                               struct wsap_kill_ring *ring)
{
    if (!cursors || !doc || editor_document_read_only(doc)) return false;
    if (cursors->count == 0) {
        wsap_cursors_normalize(cursors, doc);
        return true;
    }
    wsap_cursors_normalize(cursors, doc);
    /* Resolve every target against the original text and merge overlapping or
     * touching ranges before mutating the document. */
    size_t n = cursors->count;
    struct editor_replacement local_edits[8];
    if (n > SIZE_MAX / sizeof(*local_edits)) return false;
    struct editor_replacement *edits =
        n <= 8 ? local_edits : malloc(n * sizeof(*edits));
    if (!edits) return false;
    const struct editor_text *text = editor_document_text(doc);
    char *killed = NULL;
    size_t killed_len = 0;
    size_t raw_count = 0;
    for (size_t i = 0; i < n; ++i) {
        struct wsap_cursor c = cursors->items[i];
        uint64_t start = wsap_cursor_start(c);
        uint64_t end = wsap_cursor_end(c);
        if (start == end) {
            if (mode == DELETE_MOTION) {
                uint64_t target = word_target(text, c.head, motion);
                if (motion & WORD_BACKWARD) start = u64_min(start, target);
                else end = u64_max(end, target);
            } else if (mode == DELETE_BACKSPACE) {
                start = text_utf8_prev(text, start);
            } else if (mode == DELETE_FORWARD) {
                end = text_utf8_next(text, end);
            } else if (mode == DELETE_LINE_START) {
                uint32_t l = 0;
                struct editor_line line;
                if (editor_text_locate(text, start, &l, NULL) &&
                    editor_text_line(text, l, &line)) {
                    start = line.start;
                }
            } else if (mode == DELETE_LINE_END) {
                uint32_t l = 0;
                struct editor_line line;
                if (editor_text_locate(text, start, &l, NULL) &&
                    editor_text_line(text, l, &line)) {
                    uint64_t line_content_end = line.start + line.length;
                    end = (start < line_content_end) ? line_content_end : line.end;
                }
            }
        }
        if (ring && i == cursors->primary && end > start) {
            uint64_t span = end - start;
            if (span >= SIZE_MAX) {
                if (edits != local_edits) free(edits);
                return false;
            }
            killed_len = (size_t)span;
            killed = malloc(killed_len + 1);
            if (!killed) {
                if (edits != local_edits) free(edits);
                return false;
            }
            editor_text_copy(text, start, span, killed);
            killed[killed_len] = '\0';
        }
        if (end > start) {
            edits[raw_count++] = (struct editor_replacement){
                .offset = start,
                .remove = end - start,
            };
        }
    }
    if (raw_count > 1) {
        qsort(edits, raw_count, sizeof(*edits), cmp_replacement);
    }
    size_t count = 0;
    for (size_t i = 0; i < raw_count; ++i) {
        if (count > 0) {
            uint64_t prev_end = edits[count - 1].offset + edits[count - 1].remove;
            if (edits[i].offset <= prev_end) {
                uint64_t cur_end = edits[i].offset + edits[i].remove;
                edits[count - 1].remove = u64_max(prev_end, cur_end) - edits[count - 1].offset;
                continue;
            }
        }
        edits[count++] = edits[i];
    }
    bool ok = count == 0 || editor_document_replace_many(doc, edits, count);
    if (ok) {
        size_t e = 0;
        uint64_t removed = 0;
        for (size_t i = 0; i < cursors->count; ++i) {
            uint64_t p = wsap_cursor_start(cursors->items[i]);
            while (e < count && edits[e].offset + edits[e].remove < p) {
                removed += edits[e].remove;
                ++e;
            }
            uint64_t offset = (e < count && p >= edits[e].offset)
                                  ? edits[e].offset - removed
                                  : p - removed;
            cursors->items[i].anchor = offset;
            cursors->items[i].head = offset;
            cursors->items[i].has_preferred_col = false;
        }
        wsap_cursors_normalize(cursors, doc);
        if (ring && killed && killed_len > 0) {
            ok = wsap_kill_ring_push(ring, killed, killed_len);
        }
    }
    free(killed);
    if (edits != local_edits) free(edits);
    return ok;
}

bool wsap_edit_backspace(struct wsap_cursors *cursors,
                         struct editor_document *doc)
{
    return edit_delete_ranges(cursors, doc, DELETE_BACKSPACE, 0, NULL);
}

bool wsap_edit_delete(struct wsap_cursors *cursors,
                      struct editor_document *doc)
{
    return edit_delete_ranges(cursors, doc, DELETE_FORWARD, 0, NULL);
}

bool wsap_edit_delete_word_prev(struct wsap_cursors *cursors,
                                struct editor_document *doc)
{
    return edit_delete_ranges(cursors, doc, DELETE_MOTION, WORD_BACKWARD, NULL);
}

bool wsap_edit_delete_word_next(struct wsap_cursors *cursors,
                                struct editor_document *doc)
{
    return edit_delete_ranges(cursors, doc, DELETE_MOTION, WORD_FORWARD | WORD_END, NULL);
}

bool wsap_edit_delete_subword_prev(struct wsap_cursors *cursors,
                                   struct editor_document *doc)
{
    return edit_delete_ranges(cursors, doc, DELETE_MOTION, WORD_SUB | WORD_BACKWARD, NULL);
}

bool wsap_edit_delete_subword_next(struct wsap_cursors *cursors,
                                   struct editor_document *doc)
{
    return edit_delete_ranges(cursors, doc, DELETE_MOTION, WORD_SUB | WORD_FORWARD | WORD_END, NULL);
}

bool wsap_edit_delete_to_line_start(struct wsap_cursors *cursors,
                                    struct editor_document *doc)
{
    return edit_delete_ranges(cursors, doc, DELETE_LINE_START, 0, NULL);
}

static bool delete_to_line_end_impl(struct wsap_cursors *cursors,
                                    struct editor_document *doc,
                                    struct wsap_kill_ring *ring)
{
    return edit_delete_ranges(cursors, doc, DELETE_LINE_END, 0, ring);
}

bool wsap_edit_delete_to_line_end(struct wsap_cursors *cursors,
                                  struct editor_document *doc)
{
    return delete_to_line_end_impl(cursors, doc, NULL);
}

/* --- Line-span grouping for line-oriented edits --- */

bool wsap_cursor_line_range(const struct editor_text *text, struct wsap_cursor cursor,
                            uint32_t *first, uint32_t *last)
{
    uint64_t start = wsap_cursor_start(cursor);
    uint64_t end = wsap_cursor_end(cursor);
    uint64_t column;
    if (!text || !first || !last || !editor_text_locate(text, start, first, NULL) ||
        !editor_text_locate(text, end, last, &column)) return false;
    if (end > start && *last > *first && column == 0) --*last;
    return true;
}

struct line_span {
    uint32_t start_line;
    uint32_t end_line;
};

static struct line_span *line_spans(const struct wsap_cursors *cursors, const struct editor_text *text,
                                    size_t *out_count, bool merge_adjacent, const struct editor_folds *folds)
{
    struct line_span *spans = malloc(cursors->count * sizeof(*spans));
    if (!spans) {
        return NULL;
    }
    size_t count = 0;
    for (size_t i = 0; i < cursors->count; i++) {
        uint32_t l0, l1;
        if (!wsap_cursor_line_range(text, cursors->items[i], &l0, &l1)) continue;
        l0 = editor_folds_first_line(folds, l0);
        l1 = editor_folds_last_line(folds, l1);
        if (count > 0 && l0 <= spans[count - 1].end_line + (uint32_t)merge_adjacent) {
            if (l1 > spans[count - 1].end_line) {
                spans[count - 1].end_line = l1;
            }
        } else {
            spans[count++] = (struct line_span){l0, l1};
        }
    }
    *out_count = count;
    return spans;
}

static struct line_span *collect_line_spans(const struct wsap_cursors *cursors,
                                            const struct editor_text *text,
                                            size_t *out_count)
{
    return line_spans(cursors, text, out_count, true, cursors->folds);
}

/* A position after the line break, where a selection of whole lines ends. */
#define AFTER_LINE UINT64_MAX

struct cursor_lc {
    uint32_t anchor_line;
    uint64_t anchor_col;
    uint32_t head_line;
    uint64_t head_col;
};

static struct cursor_lc *save_cursor_lc(const struct wsap_cursors *cursors,
                                        const struct editor_text *text)
{
    struct cursor_lc *saved = malloc(cursors->count * sizeof(*saved));
    if (!saved) {
        return NULL;
    }
    for (size_t i = 0; i < cursors->count; i++) {
        editor_text_locate(text, cursors->items[i].anchor,
                           &saved[i].anchor_line, &saved[i].anchor_col);
        editor_text_locate(text, cursors->items[i].head,
                           &saved[i].head_line, &saved[i].head_col);
    }
    return saved;
}

/* Counts the end of a selection of whole lines to the last selected line, so
 * that it goes along with that line. */
static void keep_line_ends(const struct wsap_cursors *cursors, struct cursor_lc *saved)
{
    for (size_t i = 0; i < cursors->count; i++) {
        struct cursor_lc *lc = &saved[i];
        if (lc->head_line > lc->anchor_line && !lc->head_col) {
            lc->head_line--;
            lc->head_col = AFTER_LINE;
        } else if (lc->anchor_line > lc->head_line && !lc->anchor_col) {
            lc->anchor_line--;
            lc->anchor_col = AFTER_LINE;
        }
    }
}

static uint64_t line_offset(struct editor_line line, uint64_t col)
{
    return col == AFTER_LINE ? line.end : line.start + u64_min(col, line.length);
}

static void restore_cursor_lc(struct wsap_cursors *cursors,
                              const struct editor_text *text,
                              const struct cursor_lc *saved)
{
    uint32_t line_count = editor_text_line_count(text);
    if (line_count == 0) {
        return;
    }
    for (size_t i = 0; i < cursors->count; i++) {
        uint32_t al = saved[i].anchor_line < line_count
                          ? saved[i].anchor_line
                          : line_count - 1;
        uint32_t hl = saved[i].head_line < line_count
                          ? saved[i].head_line
                          : line_count - 1;
        struct editor_line la, lh;
        editor_text_line(text, al, &la);
        editor_text_line(text, hl, &lh);
        cursors->items[i].anchor = line_offset(la, saved[i].anchor_col);
        cursors->items[i].head = line_offset(lh, saved[i].head_col);
        cursors->items[i].has_preferred_col = false;
    }
}

bool wsap_edit_delete_line(struct wsap_cursors *cursors,
                           struct editor_document *doc)
{
    if (!cursors || !doc || editor_document_read_only(doc)) {
        return false;
    }
    if (cursors->count == 0) {
        return true;
    }
    const struct editor_text *text = editor_document_text(doc);
    size_t span_count = 0;
    struct line_span *spans = collect_line_spans(cursors, text, &span_count);
    struct cursor_lc *saved = save_cursor_lc(cursors, text);
    if (!spans || !saved) {
        free(spans);
        free(saved);
        return false;
    }
    size_t undo = editor_document_mark_undo(doc);
    bool ok = true;
    for (size_t i = span_count; i > 0; i--) {
        struct line_span sp = spans[i - 1];
        struct editor_line first, last;
        if (!editor_text_line(text, sp.start_line, &first) ||
            !editor_text_line(text, sp.end_line, &last)) {
            continue;
        }
        uint64_t del_s = first.start;
        uint64_t del_e = last.end;
        uint32_t line_count = editor_text_line_count(text);
        /* When deleting the final line without a trailing newline, also remove
         * the previous line's terminator so no dangling blank line remains. */
        if (sp.end_line + 1 == line_count && sp.start_line > 0 &&
            last.end == last.start + last.length) {
            struct editor_line prev;
            if (editor_text_line(text, sp.start_line - 1, &prev)) {
                del_s = prev.start + prev.length;
            }
        }
        if (!editor_document_delete(doc, del_s, del_e - del_s)) {
            ok = false;
            break;
        }
        uint32_t removed = sp.end_line - sp.start_line + 1;
        for (size_t c = 0; c < cursors->count; c++) {
            if (saved[c].anchor_line >= sp.start_line &&
                saved[c].anchor_line <= sp.end_line) {
                saved[c].anchor_line = sp.start_line;
                saved[c].anchor_col = 0;
            } else if (saved[c].anchor_line > sp.end_line) {
                saved[c].anchor_line -= removed;
            }
            if (saved[c].head_line >= sp.start_line &&
                saved[c].head_line <= sp.end_line) {
                saved[c].head_line = sp.start_line;
                saved[c].head_col = 0;
            } else if (saved[c].head_line > sp.end_line) {
                saved[c].head_line -= removed;
            }
        }
    }
    if (ok) {
        restore_cursor_lc(cursors, text, saved);
    }
    free(spans);
    free(saved);
    editor_document_join_undo(doc, undo);
    wsap_cursors_normalize(cursors, doc);
    return ok;
}

static bool is_blank(char c)
{
    return c == ' ' || c == '\t';
}

struct block_line {
    uint64_t start;
    size_t indent;
    bool in_case;
};

static bool enclosing_line(const struct editor_text *text, uint32_t row, size_t limit,
                           const char *end, size_t end_len, const struct editor_language *language,
                           struct block_line *out)
{
    while (row && limit) {
        struct editor_line line;
        if (!editor_text_line(text, --row, &line)) return false;
        size_t blanks = leading_space(text, line.start, u64_min(line.length, limit), false);
        if (blanks == limit || blanks == line.length) continue;
        char local[512], *heap;
        const char *bytes = editor_text_read(text, line.start, line.length, local, sizeof(local), &heap);
        if (!bytes) return false;
        bool code = editor_has_code(bytes, line.length, language);
        bool found = code && (!end || editor_starts_block(bytes, line.length, end, end_len, language));
        if (found) {
            bool in_case = !end && language && language->blocks == EDITOR_BLOCKS_SHELL &&
                           editor_starts_block(bytes, line.length, "esac", 4, language);
            *out = (struct block_line){line.start, blanks, in_case};
        }
        free(heap);
        if (found) return true;
        /* A nonmatching statement belongs to an inner block. */
        if (code) limit = blanks;
    }
    return false;
}

static bool at_line_end(const struct editor_text *text, uint64_t offset)
{
    char tail[2];
    uint64_t n = editor_text_copy(text, offset, sizeof(tail), tail);
    return !n || tail[0] == '\n' || (n == 2 && tail[0] == '\r' && tail[1] == '\n');
}

struct newline_plan {
    uint64_t start;
    uint64_t end;
    uint64_t caret;
    size_t size;
    char local[128];
    char *ins;
};

static void free_newline_plan(struct newline_plan *plan)
{
    if (plan->ins && plan->ins != plan->local) free(plan->ins);
    plan->ins = NULL;
}

static bool plan_newline(const struct editor_text *text, const struct editor_document *doc,
                         uint64_t start, uint64_t end,
                         const struct editor_language *language, enum wsap_newline where,
                         struct newline_plan *plan)
{
    plan->ins = NULL;
    struct editor_line line;
    uint32_t row;
    if (!editor_text_locate(text, where == WSAP_NEWLINE_BELOW ? end : start, &row, NULL) ||
        !editor_text_line(text, row, &line) || line.length > SIZE_MAX) return false;
    bool above = where == WSAP_NEWLINE_ABOVE;
    if (where != WSAP_NEWLINE_HERE) start = end = line.start + (above ? 0 : line.length);
    size_t column = above ? line.length : u64_min(start - line.start, line.length);
    size_t base = leading_space(text, line.start, column, false);
    bool deeper = false, split = false;
    uint64_t base_start = line.start;
    if (column > base) {
        char local[512], *heap;
        const char *before = editor_text_read(text, line.start, column, local, sizeof(local), &heap);
        if (!before) return false;
        if (above) {
            /* A line above the end of a block belongs to the block. */
            deeper = (before[base] != '\0' && strchr(")]}", before[base]) != NULL) ||
                     editor_ends_block(before, column, language);
        } else {
            enum editor_indent_step step = editor_indent_step(before, column, language);
            deeper = step == EDITOR_INDENT_MORE;
            if (where == WSAP_NEWLINE_HERE) {
                /* Blanks at the break would add to the next line's indentation. */
                end += leading_space(text, end, editor_text_length(text) - end, false);
                if (deeper) {
                    size_t opening = column;
                    while (opening > base && is_blank(before[opening - 1])) --opening;
                    char next;
                    split = opening && before[opening - 1] != '\0' &&
                            strchr("([{", before[opening - 1]) != NULL &&
                            editor_text_copy(text, end, 1, &next) &&
                            editor_bracket_closes(editor_bracket_kind(before[opening - 1]), next);
                    if (split) start = line.start + opening;
                }
            }
            if (step == EDITOR_INDENT_LESS || step == EDITOR_INDENT_PATTERN) {
                struct block_line around;
                if (enclosing_line(text, row, base, NULL, 0, language, &around)) {
                    deeper = around.in_case && step == EDITOR_INDENT_PATTERN;
                    if (!around.in_case && step == EDITOR_INDENT_LESS && at_line_end(text, end)) {
                        base = around.indent;
                        base_start = around.start;
                    }
                }
            }
        }
        free(heap);
    }
    const char *unit = deeper && language ? language->indent : NULL;
    size_t step = unit ? strlen(unit) : 0;
    size_t eol_len;
    const char *eol = doc_eol(doc, &eol_len);
    if (base > SIZE_MAX - eol_len || step > SIZE_MAX - base - eol_len) return false;
    size_t size = eol_len + base + step;
    if (split) {
        if (size > SIZE_MAX - base - eol_len) return false;
        size += base + eol_len;
    }
    char *ins = size <= sizeof(plan->local) ? plan->local : malloc(size);
    if (!ins) return false;
    size_t pos = above ? 0 : eol_len;
    if (!above) memcpy(ins, eol, eol_len);
    if (base) editor_text_copy(text, base_start, base, ins + pos);
    if (step) memcpy(ins + pos + base, unit, step);
    pos += base + step;
    if (above || split) memcpy(ins + pos, eol, eol_len);
    if (split) memcpy(ins + pos + eol_len, ins + eol_len, base);
    plan->start = start;
    plan->end = end;
    plan->caret = start + pos;
    plan->size = size;
    plan->ins = ins;
    return true;
}

static bool insert_newline(struct wsap_cursors *cursors, struct editor_document *doc, size_t idx,
                           const struct editor_language *language, enum wsap_newline where)
{
    const struct editor_text *text = editor_document_text(doc);
    uint64_t start = wsap_cursor_start(cursors->items[idx]);
    uint64_t end = wsap_cursor_end(cursors->items[idx]);
    struct newline_plan plan;
    if (!plan_newline(text, doc, start, end, language, where, &plan)) return false;
    bool ok = apply_cursor_replace(cursors, doc, idx, plan.start, plan.end, plan.ins, plan.size,
                                   plan.caret, plan.caret);
    free_newline_plan(&plan);
    return ok;
}

static void adopt_snapshot(struct wsap_cursors *cursors, const struct wsap_cursor_snapshot *set)
{
    if (set->items != cursors->items)
        memcpy(cursors->items, set->items, set->count * sizeof(*set->items));
    cursors->count = set->count;
    cursors->primary = set->primary;
}

static bool newline_sequential(struct wsap_cursors *cursors, struct editor_document *doc,
                               const struct editor_language *language, enum wsap_newline where)
{
    size_t undo = editor_document_mark_undo(doc);
    bool ok = true;
    for (size_t i = cursors->count; ok && i > 0; i--)
        ok = insert_newline(cursors, doc, i - 1, language, where);
    editor_document_join_undo(doc, undo);
    wsap_cursors_normalize(cursors, doc);
    return ok;
}

struct newline_op {
    struct editor_replacement edit;
    size_t cursor;
    uint64_t caret;
};

static int cmp_newline_op(const void *pa, const void *pb)
{
    const struct newline_op *a = pa, *b = pb;
    if (a->edit.offset != b->edit.offset) return a->edit.offset < b->edit.offset ? -1 : 1;
    if (a->edit.remove != b->edit.remove) return a->edit.remove < b->edit.remove ? -1 : 1;
    return a->cursor < b->cursor ? -1 : a->cursor > b->cursor ? 1 : 0;
}

static bool newline_many(struct wsap_cursors *cursors, struct editor_document *doc,
                         const struct editor_language *language, enum wsap_newline where)
{
    const struct editor_text *text = editor_document_text(doc);
    struct wsap_cursor_snapshot set = {cursors->items, cursors->count, cursors->primary};
    if (!normalize_items(&set, text, true)) return false;
    size_t n = set.count;
    if (n > SIZE_MAX / sizeof(struct newline_plan) || n > SIZE_MAX / sizeof(struct newline_op) ||
        n > SIZE_MAX / sizeof(struct editor_replacement) ||
        n > SIZE_MAX / sizeof(struct wsap_cursor)) {
        if (set.items != cursors->items) free(set.items);
        return false;
    }
    struct newline_plan local_plans[8];
    struct newline_op local_ops[8];
    struct editor_replacement local_edits[8];
    struct wsap_cursor local_result[8];
    struct newline_plan *plans = n <= 8 ? local_plans : malloc(n * sizeof(*plans));
    struct newline_op *ops = n <= 8 ? local_ops : malloc(n * sizeof(*ops));
    struct editor_replacement *edits = n <= 8 ? local_edits : malloc(n * sizeof(*edits));
    struct wsap_cursor *result = n <= 8 ? local_result : malloc(n * sizeof(*result));
    bool ok = plans && ops && edits && result;
    bool fallback = false;
    size_t planned = 0, count = 0;
    for (size_t i = 0; ok && i < n; ++i) {
        plans[i].ins = NULL;
        uint64_t start = wsap_cursor_start(set.items[i]);
        uint64_t end = wsap_cursor_end(set.items[i]);
        if (!plan_newline(text, doc, start, end, language, where, &plans[i])) {
            free_newline_plan(&plans[i]);
            ok = false;
            break;
        }
        planned++;
        ops[count] = (struct newline_op){
            .edit = {plans[i].start, plans[i].end - plans[i].start, plans[i].ins, plans[i].size},
            .cursor = i,
            .caret = plans[i].caret,
        };
        count++;
        result[i] = set.items[i];
    }
    if (ok && count > 1) qsort(ops, count, sizeof(*ops), cmp_newline_op);
    if (ok) {
        for (size_t i = 1; i < count; ++i) {
            uint64_t end = ops[i - 1].edit.offset + ops[i - 1].edit.remove;
            if (ops[i].edit.offset <= end) fallback = true;
        }
    }
    if (ok && fallback) {
        for (size_t i = 0; i < planned; ++i) free_newline_plan(&plans[i]);
        if (plans != local_plans) free(plans);
        if (ops != local_ops) free(ops);
        if (edits != local_edits) free(edits);
        if (result != local_result) free(result);
        adopt_snapshot(cursors, &set);
        if (set.items != cursors->items) free(set.items);
        return newline_sequential(cursors, doc, language, where);
    }
    if (ok) {
        for (size_t i = 0; i < count; ++i) edits[i] = ops[i].edit;
        ok = !count || editor_document_replace_many(doc, edits, count);
    }
    if (ok) {
        uint64_t inserted = 0, removed = 0;
        for (size_t i = 0; i < count; ++i) {
            struct wsap_cursor *cur = &result[ops[i].cursor];
            uint64_t caret = (ops[i].caret - removed) + inserted;
            cur->anchor = caret;
            cur->head = caret;
            cur->has_preferred_col = false;
            removed += ops[i].edit.remove;
            inserted += ops[i].edit.length;
        }
        memcpy(cursors->items, result, n * sizeof(*result));
        cursors->count = n;
        cursors->primary = set.primary;
        wsap_cursors_normalize(cursors, doc);
    }
    for (size_t i = 0; i < planned; ++i) free_newline_plan(&plans[i]);
    if (plans != local_plans) free(plans);
    if (ops != local_ops) free(ops);
    if (edits != local_edits) free(edits);
    if (result != local_result) free(result);
    if (set.items != cursors->items) free(set.items);
    return ok;
}

bool wsap_edit_newline(struct wsap_cursors *cursors, struct editor_document *doc,
                       const struct editor_language *language, enum wsap_newline where)
{
    if (!cursors || !doc || editor_document_read_only(doc)) return false;
    if (cursors->count > 1) return newline_many(cursors, doc, language, where);
    return newline_sequential(cursors, doc, language, where);
}

/* Replaces the indentation of the line of the only cursor. */
static bool replace_indentation(struct wsap_cursors *cursors, struct editor_document *doc, uint64_t line,
                                const char *old, size_t old_len, const char *new, size_t new_len)
{
    size_t same = 0;
    while (same < old_len && same < new_len && old[same] == new[same]) same++;
    uint64_t caret = cursors->items[0].head - old_len + new_len;
    return apply_cursor_replace(cursors, doc, 0, line + same, line + old_len, new + same, new_len - same,
                                caret, caret);
}

/* The first word determines the block. A Python colon can follow an
 * arbitrarily long condition, so read the previous byte independently. */
static enum editor_block_word typed_block_word(const struct editor_text *text, struct editor_line line,
                                               size_t column, size_t blanks, const char *utf8, size_t len,
                                               const struct editor_language *language,
                                               char prefix[EDITOR_BLOCK_PREFIX], size_t *length)
{
    size_t left = column - blanks;
    if (!left) {
        while (len && is_blank(*utf8)) {
            ++utf8;
            --len;
        }
    }
    size_t n = u64_min(left, EDITOR_BLOCK_PREFIX);
    if (n) editor_text_copy(text, line.start + blanks, n, prefix);
    size_t inserted = u64_min(len, EDITOR_BLOCK_PREFIX - n);
    if (inserted) memcpy(prefix + n, utf8, inserted);
    n += inserted;
    if (n < EDITOR_BLOCK_PREFIX) {
        uint64_t offset = line.start + column, rest = line.length - column;
        if (!n) {
            uint64_t skip = leading_space(text, offset, rest, false);
            offset += skip;
            rest -= skip;
        }
        n += editor_text_copy(text, offset, u64_min(rest, EDITOR_BLOCK_PREFIX - n), prefix + n);
    }
    *length = n;
    if (left + len <= n) return editor_block_word(prefix, n, left + len, language);
    char previous = 0;
    if (len) previous = utf8[len - 1];
    else editor_text_copy(text, line.start + column - 1, 1, &previous);
    return editor_block_word_prefix(prefix, n, left + len, previous, language);
}

bool wsap_edit_type(struct wsap_cursors *cursors, struct editor_document *doc,
                    const struct editor_language *language, const char *utf8, size_t len,
                    struct wsap_block_move *move)
{
    if (!cursors || !doc || editor_document_read_only(doc) || !move || (!utf8 && len)) return false;
    const struct editor_text *text = editor_document_text(doc);
    struct editor_line line;
    uint32_t row;
    uint64_t column;
    if (cursors->count != 1 || !wsap_cursor_empty(cursors->items[0]) ||
        !editor_text_locate(text, cursors->items[0].head, &row, &column) ||
        !editor_text_line(text, row, &line) || column > line.length) {
        move->length = 0;
        return wsap_edit_insert(cursors, doc, utf8, len);
    }
    if (line.length > SIZE_MAX - len) return false;
    if (move->revision != editor_document_revision(doc) || move->line != line.start) move->length = 0;
    size_t blanks = 0, length = 0;
    char prefix[EDITOR_BLOCK_PREFIX];
    enum editor_block_word word = EDITOR_BLOCK_WORD_NONE;
    if (move->length || editor_can_end_block(language, utf8, len)) {
        size_t limit = move->length ? column : u64_min(column, sizeof(move->indentation) + 1);
        blanks = leading_space(text, line.start, limit, false);
        if (move->length || blanks <= sizeof(move->indentation))
            word = typed_block_word(text, line, column, blanks, utf8, len, language, prefix, &length);
    }
    bool ok = true;
    if (word == EDITOR_BLOCK_WORD_DONE && !move->length) {
        size_t mark = editor_document_mark_undo(doc);
        struct block_line around;
        if (enclosing_line(text, row, blanks + 1, prefix, length, language, &around) && around.indent < blanks) {
            char indent[sizeof(move->indentation)];
            editor_text_copy(text, around.start, around.indent, indent);
            editor_text_copy(text, line.start, blanks, move->indentation);
            ok = replace_indentation(cursors, doc, line.start, move->indentation, blanks, indent, around.indent);
            if (ok) move->length = blanks;
        }
        ok = ok && wsap_edit_insert(cursors, doc, utf8, len);
        editor_document_join_undo(doc, mark);
    } else if (word == EDITOR_BLOCK_WORD_NONE && move->length && blanks <= sizeof(move->indentation)) {
        size_t mark = editor_document_mark_undo(doc);
        char indent[sizeof(move->indentation)];
        editor_text_copy(text, line.start, blanks, indent);
        ok = replace_indentation(cursors, doc, line.start, indent, blanks, move->indentation, move->length) &&
             wsap_edit_insert(cursors, doc, utf8, len);
        editor_document_join_undo(doc, mark);
        move->length = 0;
    } else {
        ok = wsap_edit_insert(cursors, doc, utf8, len);
    }
    move->revision = editor_document_revision(doc);
    move->line = line.start;
    return ok;
}

bool wsap_edit_indent(struct wsap_cursors *cursors,
                      struct editor_document *doc, uint32_t tab_size,
                      bool soft_tabs)
{
    if (!cursors || !doc || editor_document_read_only(doc)) {
        return false;
    }
    if (tab_size == 0) {
        tab_size = WSAP_DEFAULT_TAB_SIZE;
    }
    const struct editor_text *text = editor_document_text(doc);
    size_t span_count = 0;
    struct line_span *spans = collect_line_spans(cursors, text, &span_count);
    struct cursor_lc *saved = save_cursor_lc(cursors, text);
    if (!spans || !saved) {
        free(spans);
        free(saved);
        return false;
    }
    size_t pad_len = soft_tabs ? tab_size : 1;
    if (pad_len == SIZE_MAX) {
        free(spans);
        free(saved);
        return false;
    }
    char *pad = malloc(pad_len + 1);
    if (!pad) {
        free(spans);
        free(saved);
        return false;
    }
    memset(pad, soft_tabs ? ' ' : '\t', pad_len);
    pad[pad_len] = '\0';

    size_t undo = editor_document_mark_undo(doc);
    bool ok = true;
    for (size_t i = span_count; i > 0; i--) {
        struct line_span sp = spans[i - 1];
        for (uint32_t l = sp.end_line + 1; l > sp.start_line; l--) {
            uint32_t line_idx = l - 1;
            struct editor_line line;
            if (!editor_text_line(text, line_idx, &line)) {
                continue;
            }
            if (!editor_document_insert(doc, line.start, pad, pad_len)) {
                ok = false;
                break;
            }
            for (size_t c = 0; c < cursors->count; c++) {
                if (saved[c].anchor_line == line_idx) {
                    saved[c].anchor_col += pad_len;
                }
                if (saved[c].head_line == line_idx) {
                    saved[c].head_col += pad_len;
                }
            }
        }
        if (!ok) {
            break;
        }
    }
    if (ok) {
        restore_cursor_lc(cursors, text, saved);
    }
    free(pad);
    free(spans);
    free(saved);
    editor_document_join_undo(doc, undo);
    wsap_cursors_normalize(cursors, doc);
    return ok;
}

bool wsap_edit_outdent(struct wsap_cursors *cursors,
                       struct editor_document *doc, uint32_t tab_size,
                       bool soft_tabs)
{
    (void)soft_tabs;
    if (!cursors || !doc || editor_document_read_only(doc)) {
        return false;
    }
    if (tab_size == 0) {
        tab_size = WSAP_DEFAULT_TAB_SIZE;
    }
    const struct editor_text *text = editor_document_text(doc);
    size_t span_count = 0;
    struct line_span *spans = collect_line_spans(cursors, text, &span_count);
    struct cursor_lc *saved = save_cursor_lc(cursors, text);
    if (!spans || !saved) {
        free(spans);
        free(saved);
        return false;
    }
    size_t undo = editor_document_mark_undo(doc);
    bool ok = true;
    for (size_t i = span_count; i > 0; i--) {
        struct line_span sp = spans[i - 1];
        for (uint32_t l = sp.end_line + 1; l > sp.start_line; l--) {
            uint32_t line_idx = l - 1;
            struct editor_line line;
            char *buf = copy_line_bytes(text, line_idx, &line);
            if (!buf) {
                ok = false;
                break;
            }
            size_t rm = 0;
            if (line.length > 0 && buf[0] == '\t') {
                rm = 1;
            } else {
                while (rm < line.length && rm < tab_size && buf[rm] == ' ') {
                    rm++;
                }
            }
            free(buf);
            if (rm == 0) {
                continue;
            }
            if (!editor_document_delete(doc, line.start, rm)) {
                ok = false;
                break;
            }
            for (size_t c = 0; c < cursors->count; c++) {
                if (saved[c].anchor_line == line_idx) {
                    saved[c].anchor_col = saved[c].anchor_col > rm
                                              ? saved[c].anchor_col - rm
                                              : 0;
                }
                if (saved[c].head_line == line_idx) {
                    saved[c].head_col = saved[c].head_col > rm
                                            ? saved[c].head_col - rm
                                            : 0;
                }
            }
        }
        if (!ok) {
            break;
        }
    }
    if (ok) {
        restore_cursor_lc(cursors, text, saved);
    }
    free(spans);
    free(saved);
    editor_document_join_undo(doc, undo);
    wsap_cursors_normalize(cursors, doc);
    return ok;
}

bool wsap_edit_tab(struct wsap_cursors *cursors, struct editor_document *doc,
                   uint32_t tab_size, bool soft_tabs)
{
    if (!cursors || !doc || editor_document_read_only(doc)) {
        return false;
    }
    if (tab_size == 0) {
        tab_size = WSAP_DEFAULT_TAB_SIZE;
    }
    for (size_t i = 0; i < cursors->count; i++) {
        if (!wsap_cursor_empty(cursors->items[i])) {
            return wsap_edit_indent(cursors, doc, tab_size, soft_tabs);
        }
    }
    if (!soft_tabs) {
        return wsap_edit_insert(cursors, doc, "\t", 1);
    }
    if (cursors->count > 1) {
        const struct editor_text *text = editor_document_text(doc);
        struct wsap_cursor_snapshot set = {cursors->items, cursors->count, cursors->primary};
        if (!normalize_items(&set, text, true)) return false;
        size_t n = set.count;
        if (n > SIZE_MAX / sizeof(struct editor_replacement) ||
            n > SIZE_MAX / sizeof(char *) || n > SIZE_MAX / sizeof(size_t) ||
            n > SIZE_MAX / sizeof(uint64_t) || n > SIZE_MAX / sizeof(struct wsap_cursor)) {
            if (set.items != cursors->items) free(set.items);
            return false;
        }
        struct editor_replacement local_edits[8];
        struct wsap_cursor local_result[8];
        struct editor_replacement *edits =
            n <= 8 ? local_edits : malloc(n * sizeof(*edits));
        struct wsap_cursor *result =
            n <= 8 ? local_result : malloc(n * sizeof(*result));
        char *local_pads[8] = {0};
        size_t *local_spaces = n <= 8 ? (size_t[8]){0} : NULL;
        uint64_t *local_pos = n <= 8 ? (uint64_t[8]){0} : NULL;
        char **pads = local_pads;
        size_t *spaces_arr = local_spaces;
        uint64_t *pos_arr = local_pos;
        if (n > 8) {
            pads = calloc(n, sizeof(*pads));
            spaces_arr = malloc(n * sizeof(*spaces_arr));
            pos_arr = malloc(n * sizeof(*pos_arr));
        }
        bool ok = edits && result && pads && spaces_arr && pos_arr;
        size_t built = 0;
        for (size_t i = 0; ok && i < n; ++i) {
            uint64_t pos = set.items[i].head;
            uint64_t col = offset_display_col(text, pos, tab_size);
            size_t spaces = (size_t)(tab_size - (col % tab_size));
            if (spaces == 0 || spaces == SIZE_MAX) {
                ok = false;
                break;
            }
            char *pad = malloc(spaces);
            if (!pad) {
                ok = false;
                break;
            }
            memset(pad, ' ', spaces);
            pads[i] = pad;
            spaces_arr[i] = spaces;
            pos_arr[i] = pos;
            edits[i] = (struct editor_replacement){pos, 0, pad, spaces};
            result[i] = set.items[i];
            built = i + 1;
        }
        if (ok) ok = editor_document_replace_many(doc, edits, n);
        if (ok) {
            uint64_t inserted = 0;
            for (size_t i = 0; i < n; ++i) {
                uint64_t caret = pos_arr[i] + spaces_arr[i] + inserted;
                result[i].anchor = caret;
                result[i].head = caret;
                result[i].has_preferred_col = false;
                inserted += spaces_arr[i];
            }
            memcpy(cursors->items, result, n * sizeof(*result));
            cursors->count = n;
            cursors->primary = set.primary;
            wsap_cursors_normalize(cursors, doc);
        }
        for (size_t i = 0; i < built; ++i) free(pads[i]);
        if (pads != local_pads) free(pads);
        if (spaces_arr != local_spaces) free(spaces_arr);
        if (pos_arr != local_pos) free(pos_arr);
        if (edits != local_edits) free(edits);
        if (result != local_result) free(result);
        if (set.items != cursors->items) free(set.items);
        return ok;
    }
    const struct editor_text *text = editor_document_text(doc);
    size_t undo = editor_document_mark_undo(doc);
    bool ok = true;
    for (size_t i = cursors->count; i > 0; i--) {
        size_t idx = i - 1;
        uint64_t pos = cursors->items[idx].head;
        uint64_t col = offset_display_col(text, pos, tab_size);
        size_t spaces = (size_t)(tab_size - (col % tab_size));
        if (spaces == SIZE_MAX) {
            ok = false;
            break;
        }
        char *pad = malloc(spaces + 1);
        if (!pad) {
            ok = false;
            break;
        }
        memset(pad, ' ', spaces);
        pad[spaces] = '\0';
        ok = apply_cursor_replace(cursors, doc, idx, pos, pos, pad, spaces,
                                  pos + spaces, pos + spaces);
        free(pad);
        if (!ok) {
            break;
        }
    }
    editor_document_join_undo(doc, undo);
    wsap_cursors_normalize(cursors, doc);
    return ok;
}

bool wsap_edit_backtab(struct wsap_cursors *cursors,
                       struct editor_document *doc, uint32_t tab_size,
                       bool soft_tabs)
{
    return wsap_edit_outdent(cursors, doc, tab_size, soft_tabs);
}

/* Swaps the lines from first up to middle with those from middle to last. Moves
 * the text of the upper lines if upper is set, and else of the lower ones, so that
 * marks in the other lines stay. The line breaks between and after them stay too,
 * so a file without a final one keeps it that way. */
static bool swap_lines(struct editor_document *doc, struct editor_folds *folds, uint32_t first,
                       uint32_t middle, uint32_t last, bool upper)
{
    const struct editor_text *text = editor_document_text(doc);
    struct editor_line top, above, below, bottom;
    if (!editor_text_line(text, first, &top) || !editor_text_line(text, middle - 1, &above) ||
        !editor_text_line(text, middle, &below) || !editor_text_line(text, last, &bottom)) {
        return false;
    }
    uint64_t break_start = above.start + above.length, end = bottom.start + bottom.length;
    uint64_t between = below.start - break_start;
    uint64_t start = upper ? top.start : below.start;
    size_t length = (size_t)((upper ? break_start : end) - start);
    size_t size = length + (size_t)between;
    char *moved = malloc(size);
    if (!moved) {
        return false;
    }
    /* The break goes along on the side of the lines that stay. */
    char *lines = upper ? moved + between : moved;
    editor_text_copy(text, start, length, lines);
    editor_text_copy(text, break_start, between, upper ? moved : moved + length);
    struct editor_replacement edits[] = {
        {top.start, upper ? size : 0, upper ? NULL : moved, upper ? 0 : size},
        {upper ? end : break_start, upper ? 0 : size, upper ? moved : NULL, upper ? size : 0},
    };
    bool ok = editor_document_replace_many(doc, edits, 2);
    free(moved);
    if (ok) {
        editor_folds_swap(folds, first, middle, last);
    }
    return ok;
}

static bool move_lines(struct wsap_cursors *cursors, struct editor_document *doc, bool down)
{
    if (!cursors || !doc || editor_document_read_only(doc)) {
        return false;
    }
    const struct editor_text *text = editor_document_text(doc);
    size_t span_count = 0;
    struct line_span *spans = collect_line_spans(cursors, text, &span_count);
    struct cursor_lc *saved = save_cursor_lc(cursors, text);
    if (!spans || !saved) {
        free(spans);
        free(saved);
        return false;
    }
    keep_line_ends(cursors, saved);
    size_t undo = editor_document_mark_undo(doc);
    bool ok = true;
    for (size_t i = 0; ok && i < span_count; i++) {
        struct line_span sp = spans[down ? span_count - 1 - i : i];
        if (down ? sp.end_line + 1 >= editor_text_line_count(text) : sp.start_line == 0) {
            continue;
        }
        /* The collapsed section next to the lines is one step. */
        uint32_t first = down ? sp.start_line : editor_folds_first_line(cursors->folds, sp.start_line - 1);
        uint32_t last = down ? editor_folds_last_line(cursors->folds, sp.end_line + 1) : sp.end_line;
        ok = swap_lines(doc, cursors->folds, first, down ? sp.end_line + 1 : sp.start_line, last, !down);
        uint32_t by = down ? last - sp.end_line : first - sp.start_line;
        for (size_t c = 0; ok && c < cursors->count; c++) {
            uint32_t line = saved[c].head_line < saved[c].anchor_line ? saved[c].head_line : saved[c].anchor_line;
            if (line >= sp.start_line && line <= sp.end_line) {
                saved[c].anchor_line += by;
                saved[c].head_line += by;
            }
        }
    }
    if (ok) {
        restore_cursor_lc(cursors, text, saved);
    }
    free(spans);
    free(saved);
    editor_document_join_undo(doc, undo);
    wsap_cursors_normalize(cursors, doc);
    return ok;
}

bool wsap_edit_move_line_up(struct wsap_cursors *cursors,
                            struct editor_document *doc)
{
    return move_lines(cursors, doc, false);
}

bool wsap_edit_move_line_down(struct wsap_cursors *cursors,
                              struct editor_document *doc)
{
    return move_lines(cursors, doc, true);
}

static bool duplicate_lines(struct wsap_cursors *cursors,
                            struct editor_document *doc, bool below)
{
    if (!cursors || !doc || editor_document_read_only(doc)) {
        return false;
    }
    const struct editor_text *text = editor_document_text(doc);
    size_t eol_len = 0;
    const char *eol = doc_eol(doc, &eol_len);
    size_t span_count = 0;
    struct line_span *spans = collect_line_spans(cursors, text, &span_count);
    struct cursor_lc *saved = save_cursor_lc(cursors, text);
    if (!spans || !saved) {
        free(spans);
        free(saved);
        return false;
    }
    keep_line_ends(cursors, saved);
    size_t undo = editor_document_mark_undo(doc);
    bool ok = true;
    for (size_t i = span_count; i > 0; i--) {
        struct line_span sp = spans[i - 1];
        struct editor_line first, last;
        if (!editor_text_line(text, sp.start_line, &first) ||
            !editor_text_line(text, sp.end_line, &last)) {
            continue;
        }
        uint64_t content_len = last.start + last.length - first.start;
        char *ins = malloc((size_t)content_len + eol_len + 1);
        if (!ins) {
            ok = false;
            break;
        }
        uint64_t at = below ? (last.start + last.length) : first.start;
        if (below) {
            memcpy(ins, eol, eol_len);
            if (content_len > 0) {
                editor_text_copy(text, first.start, content_len, ins + eol_len);
            }
        } else {
            if (content_len > 0) {
                editor_text_copy(text, first.start, content_len, ins);
            }
            memcpy(ins + content_len, eol, eol_len);
        }
        ok = editor_document_insert(doc, at, ins, (size_t)content_len + eol_len);
        free(ins);
        if (!ok) {
            break;
        }
        uint32_t added = sp.end_line - sp.start_line + 1;
        for (size_t c = 0; c < cursors->count; c++) {
            if (below) {
                if (saved[c].anchor_line >= sp.start_line) {
                    saved[c].anchor_line += added;
                }
                if (saved[c].head_line >= sp.start_line) {
                    saved[c].head_line += added;
                }
            } else {
                if (saved[c].anchor_line > sp.end_line) {
                    saved[c].anchor_line += added;
                }
                if (saved[c].head_line > sp.end_line) {
                    saved[c].head_line += added;
                }
            }
        }
    }
    if (ok) {
        restore_cursor_lc(cursors, text, saved);
    }
    free(spans);
    free(saved);
    editor_document_join_undo(doc, undo);
    wsap_cursors_normalize(cursors, doc);
    return ok;
}

bool wsap_edit_duplicate_line_up(struct wsap_cursors *cursors,
                                 struct editor_document *doc)
{
    return duplicate_lines(cursors, doc, false);
}

bool wsap_edit_duplicate_line_down(struct wsap_cursors *cursors,
                                   struct editor_document *doc)
{
    return duplicate_lines(cursors, doc, true);
}

struct line_ref {
    const char *bytes;
    size_t len;
};

static int compare_lines(const void *left, const void *right)
{
    const struct line_ref *a = left, *b = right;
    int cmp = memcmp(a->bytes, b->bytes, a->len < b->len ? a->len : b->len);
    return cmp ? cmp : (a->len > b->len) - (a->len < b->len);
}

static int compare_line_positions(const void *left, const void *right)
{
    const struct line_ref *a = left, *b = right;
    return (a->bytes > b->bytes) - (a->bytes < b->bytes);
}

static size_t unique_lines(struct line_ref *lines, size_t count)
{
    /* qsort is unstable. Use the earliest source address for each equal run
     * and restore source order after removing duplicates. */
    size_t kept = 0;
    for (size_t i = 0; i < count; i++) {
        if (!kept || compare_lines(&lines[kept - 1], &lines[i]))
            lines[kept++] = lines[i];
        else if (lines[i].bytes < lines[kept - 1].bytes)
            lines[kept - 1] = lines[i];
    }
    qsort(lines, kept, sizeof(*lines), compare_line_positions);
    return kept;
}

static bool transform_line_block(const struct editor_text *text, struct line_span span,
                                 enum wsap_line_operation op, struct editor_replacement *edit)
{
    if (span.start_line == span.end_line) return true;
    struct editor_line first, last;
    if (!editor_text_line(text, span.start_line, &first) ||
        !editor_text_line(text, span.end_line, &last)) return false;
    size_t count = (size_t)span.end_line - span.start_line + 1;
    /* A trailing newline creates a caret position, not another sortable line. */
    if (last.start == last.end) --count;
    if (count < 2) return true;
    uint64_t length = last.end - first.start;
    if (length > SIZE_MAX || count > SIZE_MAX / sizeof(struct line_ref)) return false;
    char local[512], *heap;
    const char *src = editor_text_read(text, first.start, length, local, sizeof(local), &heap);
    if (!src) return false;
    struct line_ref *lines = malloc(count * sizeof(*lines));
    unsigned char *endings = malloc(count);
    char *out = malloc((size_t)length);
    bool ok = lines && endings && out;
    if (!ok) goto done;
    const char *end = src + length;
    const char *p = src;
    for (size_t i = 0; i < count; i++) {
        const char *nl = memchr(p, '\n', (size_t)(end - p));
        const char *next = nl ? nl + 1 : end;
        endings[i] = !nl ? 0 : nl > p && nl[-1] == '\r' ? 2 : 1;
        lines[i] = (struct line_ref){p, (size_t)(next - p) - endings[i]};
        p = next;
    }
    qsort(lines, count, sizeof(*lines), compare_lines);
    size_t kept = op == WSAP_LINES_UNIQUE ? unique_lines(lines, count) : count;
    size_t n = 0;
    for (size_t i = 0; i < kept; i++) {
        struct line_ref line = lines[op == WSAP_LINES_DESCENDING ? kept - 1 - i : i];
        memcpy(out + n, line.bytes, line.len);
        n += line.len;
        unsigned ending = endings[i + 1 < kept ? i : count - 1];
        if (ending == 2) out[n++] = '\r';
        if (ending) out[n++] = '\n';
    }
    if (n != length || memcmp(src, out, n)) {
        *edit = (struct editor_replacement){first.start, length, out, n};
        out = NULL;
    }
done:
    free(heap);
    free(lines);
    free(endings);
    free(out);
    return ok;
}

static void select_line_edits(struct wsap_cursors *cursors, const struct editor_replacement *edits,
                              size_t count)
{
    size_t edit = 0;
    uint64_t removed = 0;
    for (size_t i = 0; i < cursors->count; i++) {
        struct wsap_cursor *c = &cursors->items[i];
        uint64_t start = wsap_cursor_start(*c);
        while (edit < count && edits[edit].offset + edits[edit].remove <= start) {
            removed += edits[edit].remove - edits[edit].length;
            ++edit;
        }
        if (edit < count && start >= edits[edit].offset) {
            uint64_t a = edits[edit].offset - removed;
            uint64_t b = a + edits[edit].length;
            bool forward = c->anchor <= c->head;
            c->anchor = forward ? a : b;
            c->head = forward ? b : a;
        } else {
            c->anchor -= removed;
            c->head -= removed;
        }
        c->has_preferred_col = false;
    }
}

bool wsap_edit_transform_lines(struct wsap_cursors *cursors, struct editor_document *doc,
                               enum wsap_line_operation op)
{
    if (!cursors || !cursors->count || !doc || editor_document_read_only(doc) ||
        (unsigned)op > WSAP_LINES_UNIQUE) return false;
    const struct editor_text *text = editor_document_text(doc);
    bool whole = cursors->count == 1 && wsap_cursor_empty(cursors->items[0]);
    struct cursor_lc *caret = whole ? save_cursor_lc(cursors, text) : NULL;
    size_t count = 0, changed = 0;
    struct line_span *spans = line_spans(cursors, text, &count, false, NULL);
    struct editor_replacement *edits = calloc(count, sizeof(*edits));
    bool ok = count && spans && edits && (!whole || caret);
    if (whole && ok) spans[0] = (struct line_span){0, editor_text_line_count(text) - 1};
    for (size_t i = 0; ok && i < count; i++) {
        ok = transform_line_block(text, spans[i], op, &edits[changed]);
        if (edits[changed].bytes) changed++;
    }
    if (ok && changed) {
        ok = editor_document_replace_many(doc, edits, changed);
        if (ok) {
            if (whole) restore_cursor_lc(cursors, text, caret);
            else select_line_edits(cursors, edits, changed);
            wsap_cursors_normalize(cursors, doc);
        }
    }
    for (size_t i = 0; i < changed; i++) free((void *)edits[i].bytes);
    free(edits);
    free(spans);
    free(caret);
    return ok;
}

bool wsap_edit_join_lines(struct wsap_cursors *cursors,
                          struct editor_document *doc)
{
    if (!cursors || !doc || editor_document_read_only(doc)) {
        return false;
    }
    const struct editor_text *text = editor_document_text(doc);
    uint32_t line_count = editor_text_line_count(text);
    size_t span_count = 0;
    struct line_span *spans = line_spans(cursors, text, &span_count, true, NULL);
    if (!spans) {
        return false;
    }
    size_t undo = editor_document_mark_undo(doc);
    bool ok = true;
    for (size_t i = span_count; i > 0; i--) {
        struct line_span sp = spans[i - 1];
        uint32_t start_l = sp.start_line;
        uint32_t end_l = sp.end_line;
        if (start_l == end_l && end_l + 1 < line_count) {
            end_l++;
        }
        if (end_l <= start_l) {
            continue;
        }
        for (uint32_t l = end_l; l > start_l; l--) {
            struct editor_line prev, cur;
            if (!editor_text_line(text, l - 1, &prev) ||
                !editor_text_line(text, l, &cur)) {
                continue;
            }
            char *buf = copy_line_bytes(text, l, &cur);
            if (!buf) {
                ok = false;
                break;
            }
            size_t ws = 0;
            while (ws < cur.length && (buf[ws] == ' ' || buf[ws] == '\t')) {
                ws++;
            }
            bool has_content = (ws < cur.length);
            free(buf);
            uint64_t rm_start = prev.start + prev.length;
            uint64_t rm_end = cur.start + ws;
            const char *rep = has_content ? " " : "";
            size_t rep_len = has_content ? 1 : 0;
            if (!editor_document_replace(doc, rm_start, rm_end - rm_start, rep,
                                         rep_len)) {
                ok = false;
                break;
            }
            uint64_t rm_len = rm_end - rm_start;
            for (size_t c = 0; c < cursors->count; c++) {
                struct wsap_cursor *cur_c = &cursors->items[c];
                if (cur_c->anchor > rm_start) {
                    cur_c->anchor = cur_c->anchor <= rm_end
                                        ? rm_start
                                        : cur_c->anchor - rm_len + rep_len;
                }
                if (cur_c->head > rm_start) {
                    cur_c->head = cur_c->head <= rm_end
                                      ? rm_start
                                      : cur_c->head - rm_len + rep_len;
                }
            }
        }
        if (!ok) {
            break;
        }
    }
    free(spans);
    editor_document_join_undo(doc, undo);
    wsap_cursors_normalize(cursors, doc);
    return ok;
}

static size_t detect_rewrap_prefix(const char *line, size_t len)
{
    size_t p = 0;
    while (p < len && (line[p] == ' ' || line[p] == '\t')) {
        p++;
    }
    if (p + 1 < len && line[p] == '/' && line[p + 1] == '/') {
        p += 2;
        if (p < len && line[p] == ' ') {
            p++;
        }
    } else if (p < len && (line[p] == '#' || line[p] == '>' || line[p] == '*')) {
        if (p + 1 == len || line[p + 1] == ' ') {
            p++;
            if (p < len && line[p] == ' ') {
                p++;
            }
        }
    } else if (p + 1 < len && line[p] == '-' && line[p + 1] == '-') {
        p += 2;
        if (p < len && line[p] == ' ') {
            p++;
        }
    }
    return p;
}

static bool rewrap_line_span(struct editor_document *doc,
                             const struct editor_text *text,
                             uint32_t start_line, uint32_t end_line,
                             uint32_t target_width)
{
    struct editor_line first, last;
    if (!editor_text_line(text, start_line, &first) ||
        !editor_text_line(text, end_line, &last)) {
        return false;
    }
    char *first_buf = copy_line_bytes(text, start_line, NULL);
    if (!first_buf) {
        return false;
    }
    size_t pref_len = detect_rewrap_prefix(first_buf, (size_t)first.length);
    char *prefix = malloc(pref_len + 1);
    if (!prefix) {
        free(first_buf);
        return false;
    }
    memcpy(prefix, first_buf, pref_len);
    prefix[pref_len] = '\0';
    free(first_buf);
    uint64_t pref_cols = display_col_of(prefix, pref_len,
                                        WSAP_DEFAULT_TAB_SIZE);

    size_t words_len = 0, words_cap = 0;
    char *words_buf = NULL;
    for (uint32_t l = start_line; l <= end_line; l++) {
        struct editor_line line;
        char *buf = copy_line_bytes(text, l, &line);
        if (!buf) {
            free(prefix);
            free(words_buf);
            return false;
        }
        size_t lp = detect_rewrap_prefix(buf, (size_t)line.length);
        size_t pos = lp;
        while (pos < line.length) {
            while (pos < line.length &&
                   (buf[pos] == ' ' || buf[pos] == '\t' || buf[pos] == '\r')) {
                pos++;
            }
            if (pos >= line.length) {
                break;
            }
            size_t ws = pos;
            while (pos < line.length && buf[pos] != ' ' && buf[pos] != '\t' &&
                   buf[pos] != '\r') {
                pos++;
            }
            size_t wl = pos - ws;
            if (!grow_array((void **)&words_buf, &words_cap,
                            words_len + wl + 2, 1)) {
                free(buf);
                free(prefix);
                free(words_buf);
                return false;
            }
            if (words_len > 0) {
                words_buf[words_len++] = ' ';
            }
            memcpy(words_buf + words_len, buf + ws, wl);
            words_len += wl;
        }
        free(buf);
    }
    if (words_len == 0) {
        free(prefix);
        free(words_buf);
        return true;
    }
    words_buf[words_len] = '\0';

    size_t eol_len = 0;
    const char *eol = doc_eol(doc, &eol_len);
    size_t out_len = 0, out_cap = 0;
    char *out = NULL;
    size_t pos = 0;
    uint64_t line_cols = 0;
    bool line_has_word = false;
    while (pos < words_len) {
        while (pos < words_len && words_buf[pos] == ' ') {
            pos++;
        }
        size_t ws = pos;
        while (pos < words_len && words_buf[pos] != ' ') {
            pos++;
        }
        size_t wl = pos - ws;
        if (wl == 0) {
            break;
        }
        uint64_t wcols = display_col_of(words_buf + ws, wl,
                                        WSAP_DEFAULT_TAB_SIZE);
        if (!line_has_word) {
            if (!grow_array((void **)&out, &out_cap, out_len + pref_len + wl + 1, 1)) {
                free(prefix);
                free(words_buf);
                free(out);
                return false;
            }
            memcpy(out + out_len, prefix, pref_len);
            out_len += pref_len;
            memcpy(out + out_len, words_buf + ws, wl);
            out_len += wl;
            line_cols = pref_cols + wcols;
            line_has_word = true;
        } else if (line_cols + 1 + wcols <= target_width) {
            if (!grow_array((void **)&out, &out_cap, out_len + 1 + wl + 1, 1)) {
                free(prefix);
                free(words_buf);
                free(out);
                return false;
            }
            out[out_len++] = ' ';
            memcpy(out + out_len, words_buf + ws, wl);
            out_len += wl;
            line_cols += 1 + wcols;
        } else {
            if (!grow_array((void **)&out, &out_cap,
                            out_len + eol_len + pref_len + wl + 1, 1)) {
                free(prefix);
                free(words_buf);
                free(out);
                return false;
            }
            memcpy(out + out_len, eol, eol_len);
            out_len += eol_len;
            memcpy(out + out_len, prefix, pref_len);
            out_len += pref_len;
            memcpy(out + out_len, words_buf + ws, wl);
            out_len += wl;
            line_cols = pref_cols + wcols;
        }
    }
    free(prefix);
    free(words_buf);
    uint64_t rep_start = first.start;
    uint64_t rep_len = last.start + last.length - first.start;
    bool ok = editor_document_replace(doc, rep_start, rep_len, out, out_len);
    free(out);
    return ok;
}

bool wsap_edit_rewrap(struct wsap_cursors *cursors,
                      struct editor_document *doc, uint32_t target_width)
{
    if (!cursors || !doc || editor_document_read_only(doc)) {
        return false;
    }
    if (target_width == 0) {
        target_width = WSAP_DEFAULT_REWRAP_WIDTH;
    }
    const struct editor_text *text = editor_document_text(doc);
    uint32_t line_count = editor_text_line_count(text);
    size_t span_count = 0;
    struct line_span *spans = line_spans(cursors, text, &span_count, true, NULL);
    if (!spans) {
        return false;
    }
    /* Expand single-line spans to their full non-blank paragraph. */
    for (size_t i = 0; i < span_count; i++) {
        if (spans[i].start_line == spans[i].end_line &&
            !line_is_blank(text, spans[i].start_line)) {
            while (spans[i].start_line > 0 &&
                   !line_is_blank(text, spans[i].start_line - 1)) {
                spans[i].start_line--;
            }
            while (spans[i].end_line + 1 < line_count &&
                   !line_is_blank(text, spans[i].end_line + 1)) {
                spans[i].end_line++;
            }
        }
    }
    /* Merge overlapping expanded paragraphs. */
    size_t merged = 0;
    for (size_t i = 0; i < span_count; i++) {
        if (merged > 0 && spans[i].start_line <= spans[merged - 1].end_line + 1) {
            if (spans[i].end_line > spans[merged - 1].end_line) {
                spans[merged - 1].end_line = spans[i].end_line;
            }
        } else {
            spans[merged++] = spans[i];
        }
    }
    size_t undo = editor_document_mark_undo(doc);
    bool ok = true;
    for (size_t i = merged; i > 0; i--) {
        if (!rewrap_line_span(doc, text, spans[i - 1].start_line,
                              spans[i - 1].end_line, target_width)) {
            ok = false;
            break;
        }
    }
    free(spans);
    editor_document_join_undo(doc, undo);
    wsap_cursors_normalize(cursors, doc);
    return ok;
}

struct transpose_plan {
    char bytes[16];
    uint64_t offset;
    uint64_t length;
    uint64_t new_pos;
    size_t cursor;
};

static bool transpose_sequential(struct wsap_cursors *cursors, struct editor_document *doc)
{
    const struct editor_text *text = editor_document_text(doc);
    size_t undo = editor_document_mark_undo(doc);
    bool ok = true;
    for (size_t i = cursors->count; i > 0; i--) {
        size_t idx = i - 1;
        if (!wsap_cursor_empty(cursors->items[idx])) {
            continue;
        }
        uint64_t pos = cursors->items[idx].head;
        uint32_t l = 0;
        struct editor_line line;
        if (!editor_text_locate(text, pos, &l, NULL) ||
            !editor_text_line(text, l, &line)) {
            continue;
        }
        char *buf = copy_line_bytes(text, l, &line);
        if (!buf) {
            ok = false;
            break;
        }
        size_t rel = (size_t)(pos - line.start);
        if (line.length < 2) {
            free(buf);
            continue;
        }
        size_t pivot = rel;
        if (pivot == 0) {
            free(buf);
            continue;
        }
        if (pivot >= line.length) {
            pivot = utf8_prev_pos(buf, (size_t)line.length);
        }
        size_t a_start = utf8_prev_pos(buf, pivot);
        size_t a_len = pivot - a_start;
        size_t b_len = utf8_char_len(buf, (size_t)line.length, pivot);
        if (a_len == 0 || b_len == 0 || pivot + b_len > line.length) {
            free(buf);
            continue;
        }
        char swapped[16];
        size_t total = a_len + b_len;
        if (total > sizeof(swapped)) {
            free(buf);
            continue;
        }
        memcpy(swapped, buf + pivot, b_len);
        memcpy(swapped + b_len, buf + a_start, a_len);
        free(buf);
        uint64_t new_pos = (rel >= line.length) ? (line.start + line.length)
                                                : (line.start + a_start + total);
        if (!apply_cursor_replace(cursors, doc, idx, line.start + a_start,
                                  line.start + a_start + total, swapped, total,
                                  new_pos, new_pos)) {
            ok = false;
            break;
        }
    }
    editor_document_join_undo(doc, undo);
    wsap_cursors_normalize(cursors, doc);
    return ok;
}

static bool transpose_many(struct wsap_cursors *cursors, struct editor_document *doc)
{
    const struct editor_text *text = editor_document_text(doc);
    struct wsap_cursor_snapshot set = {cursors->items, cursors->count, cursors->primary};
    if (!normalize_items(&set, text, true)) return false;
    size_t n = set.count;
    if (n > SIZE_MAX / sizeof(struct transpose_plan) ||
        n > SIZE_MAX / sizeof(struct editor_replacement) ||
        n > SIZE_MAX / sizeof(struct wsap_cursor)) {
        if (set.items != cursors->items) free(set.items);
        return false;
    }
    struct transpose_plan local_plans[8];
    struct editor_replacement local_edits[8];
    struct wsap_cursor local_result[8];
    struct transpose_plan *plans = n <= 8 ? local_plans : malloc(n * sizeof(*plans));
    struct wsap_cursor *result = n <= 8 ? local_result : malloc(n * sizeof(*result));
    bool ok = plans && result;
    if (result) memcpy(result, set.items, n * sizeof(*result));
    size_t plan_count = 0;
    bool fallback = false;
    uint32_t last_line = 0;
    bool has_line = false;
    uint64_t last_end = 0;
    for (size_t i = 0; ok && i < n; ++i) {
        if (!wsap_cursor_empty(set.items[i])) continue;
        uint64_t pos = set.items[i].head;
        uint32_t l = 0;
        struct editor_line line;
        if (!editor_text_locate(text, pos, &l, NULL) ||
            !editor_text_line(text, l, &line)) continue;
        if (line.length < 2) continue;
        size_t length = (size_t)line.length;
        size_t rel = (size_t)(pos - line.start);
        size_t pivot = rel;
        if (pivot == 0) continue;
        if (pivot >= length) {
            size_t start = length > 4 ? length - 4 : 0;
            size_t window = length - start;
            char tail[4];
            editor_text_copy(text, line.start + start, window, tail);
            pivot = start + utf8_prev_pos(tail, window);
        }
        size_t before_start = pivot > 4 ? pivot - 4 : 0;
        size_t before_len = pivot - before_start;
        char before[4];
        if (before_len) editor_text_copy(text, line.start + before_start, before_len, before);
        size_t a_start = before_start + utf8_prev_pos(before, before_len);
        size_t a_len = pivot - a_start;
        size_t remain = length > pivot ? length - pivot : 0;
        size_t after_len = remain < 4 ? remain : 4;
        char after[4];
        if (after_len) editor_text_copy(text, line.start + pivot, after_len, after);
        size_t b_len = utf8_char_len(after, after_len, 0);
        if (a_len == 0 || b_len == 0 || pivot + b_len > length) continue;
        size_t span = a_len + b_len;
        if (span > sizeof(plans[0].bytes)) continue;
        char swapped[16];
        memcpy(swapped, after, b_len);
        memcpy(swapped + b_len, before + (a_start - before_start), a_len);
        uint64_t new_pos = (rel >= length) ? (line.start + length)
                                           : (line.start + a_start + span);
        uint64_t offset = line.start + a_start;
        if (has_line && (l == last_line || offset <= last_end)) fallback = true;
        has_line = true;
        last_line = l;
        last_end = offset + span;
        plans[plan_count] = (struct transpose_plan){
            .offset = offset,
            .length = span,
            .new_pos = new_pos,
            .cursor = i,
        };
        memcpy(plans[plan_count].bytes, swapped, span);
        plan_count++;
        result[i].anchor = new_pos;
        result[i].head = new_pos;
        result[i].has_preferred_col = false;
    }
    if (ok && fallback) {
        if (plans != local_plans) free(plans);
        if (result != local_result) free(result);
        adopt_snapshot(cursors, &set);
        if (set.items != cursors->items) free(set.items);
        return transpose_sequential(cursors, doc);
    }
    struct editor_replacement *edits =
        plan_count <= 8 ? local_edits : malloc(plan_count * sizeof(*edits));
    if (ok && plan_count && !edits) ok = false;
    if (ok) {
        for (size_t i = 0; i < plan_count; ++i) {
            edits[i] = (struct editor_replacement){
                plans[i].offset,
                plans[i].length,
                plans[i].bytes,
                (size_t)plans[i].length,
            };
        }
        ok = !plan_count || editor_document_replace_many(doc, edits, plan_count);
    }
    if (ok) {
        memcpy(cursors->items, result, n * sizeof(*result));
        cursors->count = n;
        cursors->primary = set.primary;
        wsap_cursors_normalize(cursors, doc);
    }
    if (plans != local_plans) free(plans);
    if (result != local_result) free(result);
    if (edits != local_edits) free(edits);
    if (set.items != cursors->items) free(set.items);
    return ok;
}

bool wsap_edit_transpose(struct wsap_cursors *cursors,
                         struct editor_document *doc)
{
    if (!cursors || !doc || editor_document_read_only(doc)) {
        return false;
    }
    if (cursors->count > 1) return transpose_many(cursors, doc);
    return transpose_sequential(cursors, doc);
}
bool wsap_edit_toggle_line_comment(struct wsap_cursors *cursors,
                                   struct editor_document *doc,
                                   const char *prefix)
{
    if (!cursors || !doc || editor_document_read_only(doc) || !prefix || prefix[0] == '\0') {
        return false;
    }
    const struct editor_text *text = editor_document_text(doc);
    size_t plen = strlen(prefix);
    size_t span_count = 0;
    struct line_span *spans = collect_line_spans(cursors, text, &span_count);
    struct cursor_lc *saved = save_cursor_lc(cursors, text);
    if (!spans || !saved) {
        free(spans);
        free(saved);
        return false;
    }

    bool any_nonblank = false;
    bool all_commented = true;
    size_t min_indent = SIZE_MAX;
    for (size_t i = 0; i < span_count; i++) {
        for (uint32_t l = spans[i].start_line; l <= spans[i].end_line; l++) {
            struct editor_line line;
            char *buf = copy_line_bytes(text, l, &line);
            if (!buf) {
                continue;
            }
            size_t ws = 0;
            while (ws < line.length && (buf[ws] == ' ' || buf[ws] == '\t')) {
                ws++;
            }
            if (ws < line.length) {
                any_nonblank = true;
                if (ws < min_indent) {
                    min_indent = ws;
                }
                if (ws + plen > line.length ||
                    memcmp(buf + ws, prefix, plen) != 0) {
                    all_commented = false;
                }
            }
            free(buf);
        }
    }
    if (min_indent == SIZE_MAX) {
        min_indent = 0;
    }
    bool uncomment = any_nonblank && all_commented;

    char *ins = malloc(plen + 2);
    if (!ins) {
        free(spans);
        free(saved);
        return false;
    }
    memcpy(ins, prefix, plen);
    ins[plen] = ' ';
    ins[plen + 1] = '\0';
    size_t ins_len = plen + 1;

    size_t undo = editor_document_mark_undo(doc);
    bool ok = true;
    for (size_t i = span_count; i > 0; i--) {
        struct line_span sp = spans[i - 1];
        for (uint32_t l = sp.end_line + 1; l > sp.start_line; l--) {
            uint32_t line_idx = l - 1;
            struct editor_line line;
            char *buf = copy_line_bytes(text, line_idx, &line);
            if (!buf) {
                ok = false;
                break;
            }
            size_t ws = 0;
            while (ws < line.length && (buf[ws] == ' ' || buf[ws] == '\t')) {
                ws++;
            }
            if (any_nonblank && ws == line.length) {
                free(buf);
                continue;
            }
            if (uncomment) {
                if (ws + plen <= line.length &&
                    memcmp(buf + ws, prefix, plen) == 0) {
                    size_t rm = plen;
                    if (ws + plen < line.length && buf[ws + plen] == ' ') {
                        rm++;
                    }
                    free(buf);
                    if (!editor_document_delete(doc, line.start + ws, rm)) {
                        ok = false;
                        break;
                    }
                    for (size_t c = 0; c < cursors->count; c++) {
                        if (saved[c].anchor_line == line_idx &&
                            saved[c].anchor_col > ws) {
                            saved[c].anchor_col =
                                saved[c].anchor_col > ws + rm
                                    ? saved[c].anchor_col - rm
                                    : ws;
                        }
                        if (saved[c].head_line == line_idx &&
                            saved[c].head_col > ws) {
                            saved[c].head_col = saved[c].head_col > ws + rm
                                                    ? saved[c].head_col - rm
                                                    : ws;
                        }
                    }
                } else {
                    free(buf);
                }
            } else {
                free(buf);
                size_t at_col = min_indent <= line.length ? min_indent : ws;
                if (!editor_document_insert(doc, line.start + at_col, ins,
                                            ins_len)) {
                    ok = false;
                    break;
                }
                for (size_t c = 0; c < cursors->count; c++) {
                    if (saved[c].anchor_line == line_idx &&
                        saved[c].anchor_col >= at_col) {
                        saved[c].anchor_col += ins_len;
                    }
                    if (saved[c].head_line == line_idx &&
                        saved[c].head_col >= at_col) {
                        saved[c].head_col += ins_len;
                    }
                }
            }
        }
        if (!ok) {
            break;
        }
    }
    if (ok) {
        restore_cursor_lc(cursors, text, saved);
    }
    free(ins);
    free(spans);
    free(saved);
    editor_document_join_undo(doc, undo);
    wsap_cursors_normalize(cursors, doc);
    return ok;
}

static bool toggle_block_comment_sequential(struct wsap_cursors *cursors, struct editor_document *doc,
                                            const char *open, const char *close);

struct block_span {
    uint64_t s;
    uint64_t e;
    size_t cursor;
    size_t comp;
    uint32_t line;
};

struct block_comp {
    uint64_t s;
    uint64_t e;
    char *bytes;
    size_t len;
    uint64_t anchor;
    uint64_t head;
};

static int cmp_block_span(const void *pa, const void *pb)
{
    const struct block_span *a = pa, *b = pb;
    if (a->s != b->s) return a->s < b->s ? -1 : 1;
    if (a->e != b->e) return a->e < b->e ? -1 : 1;
    return a->cursor < b->cursor ? -1 : a->cursor > b->cursor ? 1 : 0;
}

static bool block_span_overlaps(const struct block_comp *comp, uint64_t s, uint64_t e)
{
    if (s == comp->s && e == comp->e) return true;
    uint64_t lo = s > comp->s ? s : comp->s;
    uint64_t hi = e < comp->e ? e : comp->e;
    if (lo <= hi) return true;
    if (comp->s == comp->e && s <= comp->s && comp->s <= e) return true;
    if (s == e && comp->s <= s && s <= comp->e) return true;
    return false;
}

static bool build_block_replacement(const struct editor_text *text, uint64_t s, uint64_t e,
                                    const char *open, size_t olen, const char *close, size_t clen,
                                    char **out_bytes, size_t *out_len)
{
    *out_bytes = NULL;
    *out_len = 0;
    if (e < s || e - s > SIZE_MAX) return false;
    size_t rlen = (size_t)(e - s);
    char *buf = malloc(rlen + 1);
    if (!buf) return false;
    if (rlen) editor_text_copy(text, s, rlen, buf);
    buf[rlen] = '\0';
    size_t ls = 0;
    while (ls < rlen && (buf[ls] == ' ' || buf[ls] == '\t')) ls++;
    size_t le = rlen;
    while (le > ls && (buf[le - 1] == ' ' || buf[le - 1] == '\t')) le--;
    if (le - ls >= olen && le - ls - olen >= clen &&
        memcmp(buf + ls, open, olen) == 0 && memcmp(buf + le - clen, close, clen) == 0) {
        size_t inner_s = ls + olen;
        size_t inner_e = le - clen;
        if (inner_s < inner_e && buf[inner_s] == ' ') inner_s++;
        if (inner_e > inner_s && buf[inner_e - 1] == ' ') inner_e--;
        size_t new_len = inner_e - inner_s;
        if (new_len) {
            char *bytes = malloc(new_len);
            if (!bytes) {
                free(buf);
                return false;
            }
            memcpy(bytes, buf + inner_s, new_len);
            *out_bytes = bytes;
        }
        *out_len = new_len;
        free(buf);
        return true;
    }
    if (olen > SIZE_MAX - 1 - clen || rlen > SIZE_MAX - (olen + clen + 2)) {
        free(buf);
        return false;
    }
    size_t new_len = olen + 1 + rlen + 1 + clen;
    char *wrapped = malloc(new_len);
    if (!wrapped) {
        free(buf);
        return false;
    }
    size_t off = 0;
    memcpy(wrapped + off, open, olen);
    off += olen;
    wrapped[off++] = ' ';
    if (rlen) memcpy(wrapped + off, buf, rlen);
    off += rlen;
    wrapped[off++] = ' ';
    memcpy(wrapped + off, close, clen);
    off += clen;
    free(buf);
    *out_bytes = wrapped;
    *out_len = off;
    return true;
}

static bool block_comment_many(struct wsap_cursors *cursors, struct editor_document *doc,
                               const char *open, const char *close)
{
    const struct editor_text *text = editor_document_text(doc);
    struct wsap_cursor_snapshot set = {cursors->items, cursors->count, cursors->primary};
    if (!normalize_items(&set, text, true)) return false;
    size_t n = set.count;
    if (n > SIZE_MAX / sizeof(struct block_span) ||
        n > SIZE_MAX / sizeof(struct block_comp) ||
        n > SIZE_MAX / sizeof(struct wsap_cursor) ||
        n > SIZE_MAX / sizeof(struct editor_replacement)) {
        if (set.items != cursors->items) free(set.items);
        return false;
    }
    size_t olen = strlen(open), clen = strlen(close);
    struct block_span local_spans[8];
    struct block_comp local_comps[8];
    struct wsap_cursor local_result[8];
    struct editor_replacement local_edits[8];
    struct block_span *spans = n <= 8 ? local_spans : malloc(n * sizeof(*spans));
    struct block_comp *comps = n <= 8 ? local_comps : malloc(n * sizeof(*comps));
    struct wsap_cursor *result = n <= 8 ? local_result : malloc(n * sizeof(*result));
    bool ok = spans && comps && result;
    if (result) memcpy(result, set.items, n * sizeof(*result));
    size_t span_count = 0;
    for (size_t i = 0; ok && i < n; ++i) {
        uint64_t s = wsap_cursor_start(set.items[i]);
        uint64_t e = wsap_cursor_end(set.items[i]);
        if (s == e) {
            uint32_t l = 0;
            struct editor_line line;
            if (!editor_text_locate(text, s, &l, NULL) ||
                !editor_text_line(text, l, &line)) continue;
            s = line.start;
            e = line.start + line.length;
        }
        uint32_t line = 0;
        editor_text_locate(text, s, &line, NULL);
        spans[span_count++] = (struct block_span){s, e, i, 0, line};
    }
    if (ok && span_count > 1) qsort(spans, span_count, sizeof(*spans), cmp_block_span);
    bool force_shadow = false;
    for (size_t i = 1; ok && i < span_count; ++i)
        if (spans[i].line == spans[i - 1].line) force_shadow = true;
    size_t comp_count = 0;
    for (size_t i = 0; ok && i < span_count; ++i) {
        if (comp_count && block_span_overlaps(&comps[comp_count - 1], spans[i].s, spans[i].e)) {
            if (spans[i].e > comps[comp_count - 1].e) comps[comp_count - 1].e = spans[i].e;
            spans[i].comp = comp_count - 1;
        } else {
            comps[comp_count] = (struct block_comp){
                .s = spans[i].s,
                .e = spans[i].e,
                .bytes = NULL,
                .len = 0,
                .anchor = 0,
                .head = 0,
            };
            spans[i].comp = comp_count;
            comp_count++;
        }
    }
    if (ok && (force_shadow || comp_count < span_count)) {
        if (spans != local_spans) free(spans);
        if (comps != local_comps) free(comps);
        if (result != local_result) free(result);
        adopt_snapshot(cursors, &set);
        if (set.items != cursors->items) free(set.items);
        return toggle_block_comment_sequential(cursors, doc, open, close);
    }
    size_t built = 0;
    for (size_t i = 0; ok && i < comp_count; ++i) {
        if (!build_block_replacement(text, comps[i].s, comps[i].e, open, olen, close, clen,
                                     &comps[i].bytes, &comps[i].len)) {
            ok = false;
            break;
        }
        built++;
    }
    struct editor_replacement *edits =
        comp_count <= 8 ? local_edits : malloc(comp_count * sizeof(*edits));
    if (ok && comp_count && !edits) ok = false;
    if (ok) {
        for (size_t i = 0; i < comp_count; ++i) {
            edits[i] = (struct editor_replacement){
                comps[i].s,
                comps[i].e - comps[i].s,
                comps[i].bytes,
                comps[i].len,
            };
        }
        ok = !comp_count || editor_document_replace_many(doc, edits, comp_count);
    }
    if (ok) {
        uint64_t inserted = 0, removed = 0;
        for (size_t i = 0; i < comp_count; ++i) {
            uint64_t start = comps[i].s - removed + inserted;
            comps[i].anchor = start;
            comps[i].head = start + comps[i].len;
            removed += comps[i].e - comps[i].s;
            inserted += comps[i].len;
        }
        for (size_t i = 0; i < span_count; ++i) {
            size_t c = spans[i].comp;
            struct wsap_cursor *cur = &result[spans[i].cursor];
            cur->anchor = comps[c].anchor;
            cur->head = comps[c].head;
            cur->has_preferred_col = false;
        }
        memcpy(cursors->items, result, n * sizeof(*result));
        cursors->count = n;
        cursors->primary = set.primary;
        wsap_cursors_normalize(cursors, doc);
    }
    for (size_t i = 0; i < built; ++i) free(comps[i].bytes);
    if (spans != local_spans) free(spans);
    if (comps != local_comps) free(comps);
    if (result != local_result) free(result);
    if (edits != local_edits) free(edits);
    if (set.items != cursors->items) free(set.items);
    return ok;
}

static bool toggle_block_comment_sequential(struct wsap_cursors *cursors,
                                            struct editor_document *doc,
                                            const char *open, const char *close)
{
    if (!cursors || !doc || editor_document_read_only(doc) || !open || !close ||
        open[0] == '\0' || close[0] == '\0') {
        return false;
    }
    const struct editor_text *text = editor_document_text(doc);
    size_t olen = strlen(open);
    size_t clen = strlen(close);
    size_t undo = editor_document_mark_undo(doc);
    bool ok = true;
    for (size_t i = cursors->count; i > 0; i--) {
        size_t idx = i - 1;
        uint64_t s = wsap_cursor_start(cursors->items[idx]);
        uint64_t e = wsap_cursor_end(cursors->items[idx]);
        if (s == e) {
            uint32_t l = 0;
            struct editor_line line;
            if (!editor_text_locate(text, s, &l, NULL) ||
                !editor_text_line(text, l, &line)) {
                continue;
            }
            s = line.start;
            e = line.start + line.length;
        }
        size_t rlen = (size_t)(e - s);
        char *buf = malloc(rlen + 1);
        if (!buf) {
            ok = false;
            break;
        }
        if (rlen > 0) {
            editor_text_copy(text, s, rlen, buf);
        }
        buf[rlen] = '\0';

        size_t ls = 0;
        while (ls < rlen && (buf[ls] == ' ' || buf[ls] == '\t')) {
            ls++;
        }
        size_t le = rlen;
        while (le > ls && (buf[le - 1] == ' ' || buf[le - 1] == '\t')) {
            le--;
        }
        if (le - ls >= olen + clen &&
            memcmp(buf + ls, open, olen) == 0 &&
            memcmp(buf + le - clen, close, clen) == 0) {
            size_t inner_s = ls + olen;
            size_t inner_e = le - clen;
            if (inner_s < inner_e && buf[inner_s] == ' ') {
                inner_s++;
            }
            if (inner_e > inner_s && buf[inner_e - 1] == ' ') {
                inner_e--;
            }
            size_t new_len = inner_e - inner_s;
            ok = apply_cursor_replace(cursors, doc, idx, s, e, buf + inner_s,
                                      new_len, s, s + new_len);
        } else {
            size_t new_len = olen + 1 + rlen + 1 + clen;
            char *wrapped = malloc(new_len + 1);
            if (!wrapped) {
                free(buf);
                ok = false;
                break;
            }
            size_t off = 0;
            memcpy(wrapped + off, open, olen);
            off += olen;
            wrapped[off++] = ' ';
            memcpy(wrapped + off, buf, rlen);
            off += rlen;
            wrapped[off++] = ' ';
            memcpy(wrapped + off, close, clen);
            off += clen;
            ok = apply_cursor_replace(cursors, doc, idx, s, e, wrapped, off,
                                      s, s + off);
            free(wrapped);
        }
        free(buf);
        if (!ok) {
            break;
        }
    }
    editor_document_join_undo(doc, undo);
    wsap_cursors_normalize(cursors, doc);
    return ok;
}

bool wsap_edit_toggle_block_comment(struct wsap_cursors *cursors,
                                    struct editor_document *doc,
                                    const char *open, const char *close)
{
    if (!cursors || !doc || editor_document_read_only(doc) || !open || !close ||
        open[0] == '\0' || close[0] == '\0') {
        return false;
    }
    if (cursors->count > 1) return block_comment_many(cursors, doc, open, close);
    return toggle_block_comment_sequential(cursors, doc, open, close);
}

/* --- Kill ring --- */

void wsap_kill_ring_init(struct wsap_kill_ring *ring)
{
    if (!ring) {
        return;
    }
    memset(ring, 0, sizeof(*ring));
}

void wsap_kill_ring_free(struct wsap_kill_ring *ring)
{
    if (!ring) {
        return;
    }
    for (size_t i = 0; i < WSAP_KILL_RING_CAP; i++) {
        free(ring->entries[i]);
        ring->entries[i] = NULL;
        ring->lengths[i] = 0;
    }
    ring->head = 0;
    ring->count = 0;
}

bool wsap_kill_ring_push(struct wsap_kill_ring *ring, const char *utf8,
                         size_t len)
{
    if (!ring || !utf8 || len == 0) {
        return ring != NULL;
    }
    char *copy = malloc(len + 1);
    if (!copy) {
        return false;
    }
    memcpy(copy, utf8, len);
    copy[len] = '\0';
    size_t slot = (ring->head + 1) % WSAP_KILL_RING_CAP;
    if (ring->count == 0) {
        slot = 0;
    }
    free(ring->entries[slot]);
    ring->entries[slot] = copy;
    ring->lengths[slot] = len;
    ring->head = slot;
    if (ring->count < WSAP_KILL_RING_CAP) {
        ring->count++;
    }
    return true;
}

const char *wsap_kill_ring_get(const struct wsap_kill_ring *ring, size_t age,
                               size_t *out_len)
{
    if (!ring || age >= ring->count) {
        if (out_len) {
            *out_len = 0;
        }
        return NULL;
    }
    size_t slot = (ring->head + WSAP_KILL_RING_CAP - age) % WSAP_KILL_RING_CAP;
    if (out_len) {
        *out_len = ring->lengths[slot];
    }
    return ring->entries[slot];
}

const char *wsap_kill_ring_top(const struct wsap_kill_ring *ring,
                               size_t *out_len)
{
    return wsap_kill_ring_get(ring, 0, out_len);
}

size_t wsap_kill_ring_count(const struct wsap_kill_ring *ring)
{
    return ring ? ring->count : 0;
}

bool wsap_edit_cut_to_line_end(struct wsap_cursors *cursors,
                               struct editor_document *doc,
                               struct wsap_kill_ring *ring)
{
    return delete_to_line_end_impl(cursors, doc, ring);
}

bool wsap_edit_yank(struct wsap_cursors *cursors, struct editor_document *doc,
                    const struct wsap_kill_ring *ring)
{
    size_t len = 0;
    const char *top = wsap_kill_ring_top(ring, &len);
    if (!top || len == 0) {
        return false;
    }
    return wsap_edit_insert(cursors, doc, top, len);
}

/* --- Breakpoints --- */

void wsap_breakpoints_init(struct wsap_breakpoints *bp)
{
    if (bp) {
        memset(bp, 0, sizeof(*bp));
    }
}

void wsap_breakpoints_free(struct wsap_breakpoints *bp)
{
    if (!bp) {
        return;
    }
    free(bp->items);
    memset(bp, 0, sizeof(*bp));
}

void wsap_breakpoints_clear(struct wsap_breakpoints *bp)
{
    if (bp && bp->count > 0) {
        bp->count = 0;
        bp->generation++;
    }
}

static size_t bp_lower_bound(const struct wsap_breakpoints *bp, uint32_t line)
{
    size_t lo = 0, hi = bp->count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (bp->items[mid].line < line) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    return lo;
}

bool wsap_breakpoints_toggle(struct wsap_breakpoints *bp, uint32_t line)
{
    if (!bp) {
        return false;
    }
    size_t idx = bp_lower_bound(bp, line);
    if (idx < bp->count && bp->items[idx].line == line) {
        if (idx + 1 < bp->count) {
            memmove(&bp->items[idx], &bp->items[idx + 1],
                    (bp->count - idx - 1) * sizeof(*bp->items));
        }
        bp->count--;
        bp->generation++;
        return false;
    }
    if (!grow_array((void **)&bp->items, &bp->capacity, bp->count + 1,
                    sizeof(*bp->items))) {
        return false;
    }
    if (idx < bp->count) {
        memmove(&bp->items[idx + 1], &bp->items[idx],
                (bp->count - idx) * sizeof(*bp->items));
    }
    bp->items[idx] = (struct wsap_breakpoint){.line = line, .enabled = true};
    bp->count++;
    bp->generation++;
    return true;
}

bool wsap_breakpoints_set_enabled(struct wsap_breakpoints *bp, uint32_t line,
                                  bool enabled)
{
    if (!bp) {
        return false;
    }
    size_t idx = bp_lower_bound(bp, line);
    if (idx >= bp->count || bp->items[idx].line != line) {
        return false;
    }
    if (bp->items[idx].enabled != enabled) {
        bp->items[idx].enabled = enabled;
        bp->generation++;
    }
    return true;
}

bool wsap_breakpoints_set_log(struct wsap_breakpoints *bp, uint32_t line,
                              const char *msg)
{
    if (!bp) {
        return false;
    }
    size_t idx = bp_lower_bound(bp, line);
    if (idx >= bp->count || bp->items[idx].line != line) {
        return false;
    }
    copy_bounded(bp->items[idx].log_message,
                 sizeof(bp->items[idx].log_message), msg);
    bp->generation++;
    return true;
}

bool wsap_breakpoints_set_condition(struct wsap_breakpoints *bp, uint32_t line,
                                    const char *condition)
{
    if (!bp) return false;
    size_t idx = bp_lower_bound(bp, line);
    if (idx >= bp->count || bp->items[idx].line != line ||
        (condition && strlen(condition) >= sizeof(bp->items[idx].condition))) return false;
    copy_bounded(bp->items[idx].condition, sizeof(bp->items[idx].condition), condition);
    bp->generation++;
    return true;
}

const struct wsap_breakpoint *wsap_breakpoints_find(
    const struct wsap_breakpoints *bp, uint32_t line)
{
    if (!bp) {
        return NULL;
    }
    size_t idx = bp_lower_bound(bp, line);
    if (idx < bp->count && bp->items[idx].line == line) {
        return &bp->items[idx];
    }
    return NULL;
}

bool wsap_breakpoints_next(const struct wsap_breakpoints *bp,
                           uint32_t from_line, uint32_t *out_line)
{
    if (!bp || bp->count == 0) {
        return false;
    }
    for (size_t i = 0; i < bp->count; i++) {
        if (bp->items[i].line > from_line) {
            if (out_line) {
                *out_line = bp->items[i].line;
            }
            return true;
        }
    }
    if (out_line) {
        *out_line = bp->items[0].line;
    }
    return true;
}

bool wsap_breakpoints_prev(const struct wsap_breakpoints *bp,
                           uint32_t from_line, uint32_t *out_line)
{
    if (!bp || bp->count == 0) {
        return false;
    }
    for (size_t i = bp->count; i > 0; i--) {
        if (bp->items[i - 1].line < from_line) {
            if (out_line) {
                *out_line = bp->items[i - 1].line;
            }
            return true;
        }
    }
    if (out_line) {
        *out_line = bp->items[bp->count - 1].line;
    }
    return true;
}

/* --- Inlay hints --- */

void wsap_inlay_hints_init(struct wsap_inlay_hints *hints)
{
    if (hints) {
        memset(hints, 0, sizeof(*hints));
    }
}

void wsap_inlay_hints_free(struct wsap_inlay_hints *hints)
{
    if (!hints) {
        return;
    }
    free(hints->items);
    memset(hints, 0, sizeof(*hints));
}

void wsap_inlay_hints_clear(struct wsap_inlay_hints *hints)
{
    if (hints && hints->count > 0) {
        hints->count = 0;
        hints->generation++;
    }
}

static int cmp_inlay_col(const void *pa, const void *pb)
{
    const struct wsap_inlay_hint *a = (const struct wsap_inlay_hint *)pa;
    const struct wsap_inlay_hint *b = (const struct wsap_inlay_hint *)pb;
    if (a->byte_col != b->byte_col) {
        return a->byte_col < b->byte_col ? -1 : 1;
    }
    return 0;
}

bool wsap_inlay_hints_add(struct wsap_inlay_hints *hints, uint32_t line,
                          uint32_t byte_col, const char *label,
                          enum wsap_inlay_kind kind)
{
    if (!hints) {
        return false;
    }
    if (!grow_array((void **)&hints->items, &hints->capacity, hints->count + 1,
                    sizeof(*hints->items))) {
        return false;
    }
    struct wsap_inlay_hint *h = &hints->items[hints->count++];
    h->line = line;
    h->byte_col = byte_col;
    h->kind = (uint8_t)kind;
    copy_bounded(h->label, sizeof(h->label), label);
    hints->generation++;
    return true;
}

size_t wsap_inlay_hints_for_line(const struct wsap_inlay_hints *hints,
                                 uint32_t line,
                                 struct wsap_inlay_hint *out_buf,
                                 size_t max_out)
{
    if (!hints || !out_buf || max_out == 0) {
        return 0;
    }
    size_t n = 0;
    for (size_t i = 0; i < hints->count && n < max_out; i++) {
        if (hints->items[i].line == line) {
            out_buf[n++] = hints->items[i];
        }
    }
    if (n > 1) {
        qsort(out_buf, n, sizeof(*out_buf), cmp_inlay_col);
    }
    return n;
}

/* --- Git diff hunks --- */

void wsap_diff_hunks_init(struct wsap_diff_hunks *hunks)
{
    if (hunks) {
        memset(hunks, 0, sizeof(*hunks));
    }
}

void wsap_diff_hunks_free(struct wsap_diff_hunks *hunks)
{
    if (!hunks) {
        return;
    }
    free(hunks->items);
    memset(hunks, 0, sizeof(*hunks));
}

void wsap_diff_hunks_clear(struct wsap_diff_hunks *hunks)
{
    if (hunks && hunks->count > 0) {
        hunks->count = 0;
        hunks->generation++;
    }
}

bool wsap_diff_hunks_add(struct wsap_diff_hunks *hunks, uint32_t start_line,
                         uint32_t count, enum wsap_diff_kind kind)
{
    if (!hunks) {
        return false;
    }
    if (!grow_array((void **)&hunks->items, &hunks->capacity, hunks->count + 1,
                    sizeof(*hunks->items))) {
        return false;
    }
    size_t idx = hunks->count;
    while (idx > 0 && hunks->items[idx - 1].start_line > start_line) {
        hunks->items[idx] = hunks->items[idx - 1];
        idx--;
    }
    hunks->items[idx] = (struct wsap_diff_hunk){
        .start_line = start_line,
        .count = count,
        .kind = (uint8_t)kind,
    };
    hunks->count++;
    hunks->generation++;
    return true;
}

bool wsap_diff_hunks_kind_for_line(const struct wsap_diff_hunks *hunks,
                                   uint32_t line, uint8_t *out_kind)
{
    if (!hunks) {
        return false;
    }
    for (size_t i = 0; i < hunks->count; i++) {
        const struct wsap_diff_hunk *h = &hunks->items[i];
        uint32_t span = h->count ? h->count : 1;
        if (line >= h->start_line && line - h->start_line < span) {
            if (out_kind) {
                *out_kind = h->kind;
            }
            return true;
        }
    }
    return false;
}

bool wsap_diff_hunks_next(const struct wsap_diff_hunks *hunks,
                          uint32_t from_line, uint32_t *out_line)
{
    if (!hunks || hunks->count == 0) {
        return false;
    }
    for (size_t i = 0; i < hunks->count; i++) {
        if (hunks->items[i].start_line > from_line) {
            if (out_line) {
                *out_line = hunks->items[i].start_line;
            }
            return true;
        }
    }
    if (out_line) {
        *out_line = hunks->items[0].start_line;
    }
    return true;
}

bool wsap_diff_hunks_prev(const struct wsap_diff_hunks *hunks,
                          uint32_t from_line, uint32_t *out_line)
{
    if (!hunks || hunks->count == 0) {
        return false;
    }
    for (size_t i = hunks->count; i > 0; i--) {
        if (hunks->items[i - 1].start_line < from_line) {
            if (out_line) {
                *out_line = hunks->items[i - 1].start_line;
            }
            return true;
        }
    }
    if (out_line) {
        *out_line = hunks->items[hunks->count - 1].start_line;
    }
    return true;
}

/* --- Blame line cache --- */

void wsap_blame_init(struct wsap_blame_info *blame)
{
    if (blame) {
        memset(blame, 0, sizeof(*blame));
    }
}

void wsap_blame_free(struct wsap_blame_info *blame)
{
    if (!blame) {
        return;
    }
    free(blame->items);
    memset(blame, 0, sizeof(*blame));
}

void wsap_blame_clear(struct wsap_blame_info *blame)
{
    if (blame) {
        blame->count = 0;
    }
}

static size_t blame_lower_bound(const struct wsap_blame_info *blame,
                                uint32_t line)
{
    size_t lo = 0, hi = blame->count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (blame->items[mid].line < line) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    return lo;
}

bool wsap_blame_set(struct wsap_blame_info *blame,
                    const struct wsap_blame_line *entry)
{
    if (!blame || !entry) {
        return false;
    }
    size_t idx = blame_lower_bound(blame, entry->line);
    if (idx < blame->count && blame->items[idx].line == entry->line) {
        blame->items[idx] = *entry;
        return true;
    }
    if (!grow_array((void **)&blame->items, &blame->capacity, blame->count + 1,
                    sizeof(*blame->items))) {
        return false;
    }
    if (idx < blame->count) {
        memmove(&blame->items[idx + 1], &blame->items[idx],
                (blame->count - idx) * sizeof(*blame->items));
    }
    blame->items[idx] = *entry;
    blame->count++;
    return true;
}

const struct wsap_blame_line *wsap_blame_get(
    const struct wsap_blame_info *blame, uint32_t line)
{
    if (!blame) {
        return NULL;
    }
    size_t idx = blame_lower_bound(blame, line);
    if (idx < blame->count && blame->items[idx].line == line) {
        return &blame->items[idx];
    }
    return NULL;
}

/* --- Snippet tabstops --- */

void wsap_snippets_init(struct wsap_snippets *snips)
{
    if (snips) {
        memset(snips, 0, sizeof(*snips));
    }
}

void wsap_snippets_free(struct wsap_snippets *snips)
{
    if (!snips) {
        return;
    }
    free(snips->items);
    memset(snips, 0, sizeof(*snips));
}

void wsap_snippets_clear(struct wsap_snippets *snips)
{
    if (!snips) {
        return;
    }
    snips->count = 0;
    snips->current = 0;
    snips->active = false;
}

static int cmp_tabstop(const void *pa, const void *pb)
{
    const struct wsap_tabstop *a = (const struct wsap_tabstop *)pa;
    const struct wsap_tabstop *b = (const struct wsap_tabstop *)pb;
    /* Place $0 (final exit stop) after numbered stops when both appear. */
    if (a->index != b->index) {
        if (a->index == 0) {
            return 1;
        }
        if (b->index == 0) {
            return -1;
        }
        return a->index < b->index ? -1 : 1;
    }
    if (a->start != b->start) {
        return a->start < b->start ? -1 : 1;
    }
    return 0;
}

bool wsap_snippets_start(struct wsap_snippets *snips,
                         const struct wsap_tabstop *stops, size_t count,
                         struct wsap_cursors *cursors)
{
    if (!snips || !stops || count == 0) {
        return false;
    }
    if (!grow_array((void **)&snips->items, &snips->capacity, count,
                    sizeof(*snips->items))) {
        return false;
    }
    memcpy(snips->items, stops, count * sizeof(*stops));
    qsort(snips->items, count, sizeof(*snips->items), cmp_tabstop);
    snips->count = count;
    snips->current = 0;
    snips->active = true;
    if (cursors) {
        wsap_cursors_set(cursors, snips->items[0].start, snips->items[0].end);
    }
    return true;
}

bool wsap_snippets_next(struct wsap_snippets *snips,
                        struct wsap_cursors *cursors)
{
    if (!snips || !snips->active || snips->count == 0) {
        return false;
    }
    if (snips->current + 1 >= snips->count) {
        snips->active = false;
        return false;
    }
    snips->current++;
    if (cursors) {
        const struct wsap_tabstop *t = &snips->items[snips->current];
        wsap_cursors_set(cursors, t->start, t->end);
    }
    return true;
}

bool wsap_snippets_prev(struct wsap_snippets *snips,
                        struct wsap_cursors *cursors)
{
    if (!snips || !snips->active || snips->count == 0 || snips->current == 0) {
        return false;
    }
    snips->current--;
    if (cursors) {
        const struct wsap_tabstop *t = &snips->items[snips->current];
        wsap_cursors_set(cursors, t->start, t->end);
    }
    return true;
}

static uint64_t shift_point(uint64_t p, uint64_t offset, uint64_t removed,
                            uint64_t inserted)
{
    uint64_t end = offset + removed;
    if (p <= offset) {
        return p;
    }
    if (p >= end) {
        return p - removed + inserted;
    }
    return offset + inserted;
}

void wsap_snippets_adjust_edit(struct wsap_snippets *snips, uint64_t offset,
                               uint64_t removed, uint64_t inserted)
{
    if (!snips || !snips->active) {
        return;
    }
    for (size_t i = 0; i < snips->count; i++) {
        struct wsap_tabstop *t = &snips->items[i];
        t->start = shift_point(t->start, offset, removed, inserted);
        t->end = shift_point(t->end, offset, removed, inserted);
        if (t->end < t->start) {
            t->end = t->start;
        }
    }
}

/* --- Soft-wrap helper --- */

static bool is_wrap_break_cp(uint32_t cp)
{
    return cp == ' ' || cp == '\t' || cp == '-' || cp == '/' || cp == ',' ||
           cp == ';' || cp == ':';
}

size_t wsap_wrap_line(const char *utf8, size_t byte_len, uint32_t max_cols,
                      uint32_t tab_size, struct wsap_wrap_seg *out,
                      size_t max_out)
{
    if (tab_size == 0) {
        tab_size = WSAP_DEFAULT_TAB_SIZE;
    }
    if (!utf8 || byte_len == 0) {
        if (out && max_out > 0) {
            out[0] = (struct wsap_wrap_seg){0, 0, 0, 0};
        }
        return 1;
    }
    if (max_cols == 0) {
        uint32_t total_cols = (uint32_t)display_col_of(utf8, byte_len,
                                                       tab_size);
        if (out && max_out > 0) {
            out[0] = (struct wsap_wrap_seg){0, (uint32_t)byte_len, 0, total_cols};
        }
        return 1;
    }
    size_t seg_count = 0;
    size_t pos = 0;
    uint32_t col = 0;
    while (pos < byte_len) {
        size_t seg_start = pos;
        uint32_t seg_col_start = col;
        uint32_t seg_cols = 0;
        size_t break_pos = 0;
        uint32_t break_cols = 0;
        bool has_break = false;

        while (pos < byte_len) {
            size_t clen = 0;
            uint32_t cp = utf8_decode_one(utf8, byte_len, pos, &clen);
            if (clen == 0) {
                break;
            }
            uint32_t w = (cp == '\t') ? (tab_size - (col % tab_size)) : 1u;
            if (seg_cols > 0 && (uint64_t)seg_cols + w > max_cols) {
                if (has_break && break_pos > seg_start) {
                    pos = break_pos;
                    seg_cols = break_cols;
                    col = seg_col_start + seg_cols;
                }
                break;
            }
            pos += clen;
            col += w;
            seg_cols += w;
            if (is_wrap_break_cp(cp)) {
                break_pos = pos;
                break_cols = seg_cols;
                has_break = true;
            }
        }
        if (out && seg_count < max_out) {
            out[seg_count] = (struct wsap_wrap_seg){
                .byte_start = (uint32_t)seg_start,
                .byte_len = (uint32_t)(pos - seg_start),
                .col_start = seg_col_start,
                .col_len = seg_cols,
            };
        }
        seg_count++;
    }
    return seg_count;
}
