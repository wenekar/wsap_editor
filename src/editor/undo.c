#define _POSIX_C_SOURCE 200809L

#include "editor/undo.h"
#include "editor/utf8.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* A very long typing run stops joining one group after this many edits. The
 * history then holds bounded memory for each group. */
#define EDITOR_UNDO_GROUP_MAX 1024

struct editor_change {
    uint64_t offset;
    char *insert;
    size_t insert_length;
    char *remove;
    size_t remove_length;
};

struct editor_group {
    /* The change array and all its bytes share one allocation. Adjacent
     * keystrokes extend a single change but still count toward the group limit. */
    struct editor_change *changes;
    size_t capacity;
    int count;
    enum editor_edit_kind kind;
    uint16_t steps;
    /* A break or a command stops the group from taking more edits. */
    bool closed;
};

struct editor_undo_node {
    struct editor_group group;
    int32_t parent_id;
    int32_t active_child;
    uint32_t depth;
    uint32_t child_count;
    uint64_t timestamp_ms;
};

struct editor_undo {
    struct editor_undo_node *nodes;
    size_t count;
    size_t capacity;
    /* Active node ID matching the current document text (always >= 0, node 0 is root). */
    int32_t current;
    /* Node ID matching the saved file, or -1 when no history node matches it. */
    int32_t saved;
};

static uint64_t now_epoch_ms(void)
{
    struct timespec ts;
    if (timespec_get(&ts, TIME_UTC) != TIME_UTC) {
        return 0u;
    }
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)(ts.tv_nsec / 1000000L);
}

static void group_free(struct editor_group *group)
{
    free(group->changes);
    *group = (struct editor_group){0};
}

static void node_free(struct editor_undo_node *node)
{
    group_free(&node->group);
    *node = (struct editor_undo_node){0};
}

static void format_preview(const char *src, size_t len, char out[28])
{
    size_t w = 0u;
    for (size_t i = 0u; i < len && w < 24u; i++) {
        unsigned char c = (unsigned char)src[i];
        if (c == '\n') {
            if (w + 2u > 24u) {
                break;
            }
            out[w++] = '\\';
            out[w++] = 'n';
        } else if (c == '\r') {
            continue;
        } else if (c == '\t') {
            out[w++] = ' ';
        } else if (c >= 0x20u && c < 0x7Fu) {
            out[w++] = (char)c;
        } else if (c >= 0x80u) {
            uint32_t scalar;
            size_t size = editor_utf8_decode(src + i, len - i, &scalar);
            if (!size) {
                out[w++] = '?';
                continue;
            }
            if (size > 24u - w) break;
            memcpy(out + w, src + i, size);
            w += size;
            i += size - 1;
        } else {
            out[w++] = '?';
        }
    }
    out[w] = '\0';
}

static void format_label(const struct editor_group *g, struct editor_undo_node_info *info)
{
    if (g->count <= 0) {
        snprintf(info->label, sizeof(info->label), "Initial");
        return;
    }
    uint64_t total_ins = 0u;
    uint64_t total_rem = 0u;
    for (int i = 0; i < g->count; i++) {
        total_ins += g->changes[i].insert_length;
        total_rem += g->changes[i].remove_length;
    }
    if (g->kind == EDITOR_EDIT_TYPING && total_rem == 0u) {
        char preview[28];
        const struct editor_change *first = &g->changes[0];
        if (g->steps == 1) {
            format_preview(first->insert, first->insert_length, preview);
            snprintf(info->label, sizeof(info->label), "Type \"%s\"", preview);
        } else {
            snprintf(info->label, sizeof(info->label), "Type %lluB",
                     (unsigned long long)total_ins);
        }
    } else if (g->kind == EDITOR_EDIT_DELETE && total_ins == 0u) {
        snprintf(info->label, sizeof(info->label), "Delete %lluB",
                 (unsigned long long)total_rem);
    } else if (total_ins > 0u && total_rem > 0u) {
        snprintf(info->label, sizeof(info->label), "Replace %lluB -> %lluB",
                 (unsigned long long)total_rem, (unsigned long long)total_ins);
    } else if (total_ins > 0u && g->count > 1) {
        snprintf(info->label, sizeof(info->label), "Insert %lluB",
                 (unsigned long long)total_ins);
    } else if (total_ins > 0u) {
        char preview[28];
        format_preview(g->changes[0].insert, g->changes[0].insert_length, preview);
        snprintf(info->label, sizeof(info->label), "Insert \"%s\"", preview);
    } else {
        snprintf(info->label, sizeof(info->label), "Delete %lluB",
                 (unsigned long long)total_rem);
    }
}

static bool group_alloc(struct editor_group *group, size_t count, size_t capacity)
{
    if (count > (SIZE_MAX - capacity) / sizeof(*group->changes))
        return false;
    group->changes = malloc(count * sizeof(*group->changes) + capacity);
    if (!group->changes) return false;
    group->count = (int)count;
    group->capacity = capacity;
    group->steps = 1;
    return true;
}

static char *change_init(struct editor_change *change, char *data,
                         const struct editor_text *text, uint64_t offset, size_t remove,
                         const char *insert, size_t length)
{
    *change = (struct editor_change){
        .offset = offset, .insert = data, .insert_length = length,
        .remove = data + length, .remove_length = remove,
    };
    if (length)
        memcpy(data, insert, length);
    if (remove)
        editor_text_copy(text, offset, remove, change->remove);
    return data + length + remove;
}

/* Returns true when an edit continues the run of `group`. */
static bool change_joins(const struct editor_group *group, enum editor_edit_kind kind,
                         uint64_t offset, uint64_t remove_length,
                         size_t insert_length)
{
    if (group->closed || group->kind != kind || group->steps >= EDITOR_UNDO_GROUP_MAX) {
        return false;
    }
    const struct editor_change *last = group->changes;
    if (kind == EDITOR_EDIT_TYPING) {
        return insert_length > 0 && remove_length == 0 && last->remove_length == 0 &&
               last->insert_length > 0 &&
               offset == last->offset + last->insert_length;
    }
    if (kind == EDITOR_EDIT_DELETE) {
        return insert_length == 0 && last->insert_length == 0 && remove_length > 0 &&
               last->remove_length > 0 &&
               (offset + remove_length == last->offset || offset == last->offset);
    }
    return false;
}

static void init_root_node(struct editor_undo_node *root)
{
    *root = (struct editor_undo_node){
        .parent_id = -1,
        .active_child = -1,
        .depth = 0u,
        .child_count = 0u,
        .timestamp_ms = now_epoch_ms(),
    };
}

static bool reserve_node(struct editor_undo *undo)
{
    if (undo->count >= (size_t)INT32_MAX) {
        return false;
    }
    if (undo->count == undo->capacity) {
        if (undo->capacity > SIZE_MAX / 2u / sizeof(*undo->nodes)) {
            return false;
        }
        size_t capacity = undo->capacity ? undo->capacity * 2u : 4u;
        struct editor_undo_node *grown =
            realloc(undo->nodes, capacity * sizeof(*grown));
        if (!grown) {
            return false;
        }
        undo->nodes = grown;
        undo->capacity = capacity;
    }
    return true;
}

/* Reserve the history slot before changing text so a failed allocation
 * cannot force a second edit to roll back the first. */
static void push_group(struct editor_undo *undo, struct editor_group group)
{
    int32_t parent_id = undo->current;
    int32_t new_id = (int32_t)undo->count;
    struct editor_undo_node *parent = &undo->nodes[parent_id];
    struct editor_undo_node *node = &undo->nodes[new_id];
    *node = (struct editor_undo_node){
        .group = group,
        .parent_id = parent_id,
        .active_child = -1,
        .depth = parent->depth + 1u,
        .child_count = 0u,
        .timestamp_ms = now_epoch_ms(),
    };
    parent->active_child = new_id;
    parent->child_count++;
    undo->count++;
    undo->current = new_id;
}

static bool extend_run(struct editor_undo_node *node, struct editor_text *text,
                       uint64_t offset, size_t remove, const char *insert, size_t length)
{
    struct editor_group *group = &node->group;
    struct editor_change *change = group->changes;
    size_t size = remove ? change->remove_length : change->insert_length;
    size_t extra = remove ? remove : length;
    bool prepend = offset < change->offset;
    char *bytes = remove ? change->remove : change->insert;
    size_t head = (size_t)(bytes - (char *)(change + 1));
    size_t space = prepend ? head : group->capacity - head - size;
    if (extra > space) {
        if (extra > SIZE_MAX - size) return false;
        size_t need = size + extra;
        size_t capacity = need < 32 ? 32 : need;
        if (group->capacity <= SIZE_MAX / 2 && capacity < 2 * group->capacity)
            capacity = 2 * group->capacity;
        struct editor_group grown = { .kind = group->kind };
        if (!group_alloc(&grown, 1, capacity)) return false;
        /* Delete can switch direction. Keep slack at both ends. */
        char *dst = (char *)(grown.changes + 1);
        if (remove)
            dst += (capacity - need) / 2 + (prepend ? extra : 0);
        memcpy(dst, bytes, size);
        *grown.changes = (struct editor_change){
            .offset = change->offset, .insert = dst, .remove = dst,
            .insert_length = change->insert_length, .remove_length = change->remove_length,
        };
        grown.steps = group->steps;
        free(change);
        *group = grown;
        change = grown.changes;
        bytes = dst;
    }
    /* Write outside the old range until the text edit succeeds. */
    char *dst = prepend ? bytes - extra : bytes + size;
    if (remove)
        editor_text_copy(text, offset, remove, dst);
    else
        memcpy(dst, insert, length);
    if (!editor_text_replace(text, offset, remove, insert, length))
        return false;
    if (prepend) {
        change->offset = offset;
        change->remove = dst;
    }
    change->insert_length += length;
    change->remove_length += remove;
    group->steps++;
    node->timestamp_ms = now_epoch_ms();
    return true;
}

struct editor_undo *editor_undo_create(void)
{
    struct editor_undo *undo = calloc(1u, sizeof(*undo));
    if (!undo) {
        return NULL;
    }
    if (!reserve_node(undo)) {
        free(undo);
        return NULL;
    }
    undo->count = 1u;
    undo->current = 0;
    undo->saved = 0;
    init_root_node(&undo->nodes[0]);
    return undo;
}

void editor_undo_destroy(struct editor_undo *undo)
{
    if (!undo) {
        return;
    }
    for (size_t i = 0u; i < undo->count; i++) {
        node_free(&undo->nodes[i]);
    }
    free(undo->nodes);
    free(undo);
}

void editor_undo_clear(struct editor_undo *undo)
{
    if (!undo) {
        return;
    }
    for (size_t i = 1u; i < undo->count; i++) {
        node_free(&undo->nodes[i]);
    }
    group_free(&undo->nodes[0].group);
    init_root_node(&undo->nodes[0]);
    undo->count = 1u;
    undo->current = 0;
    undo->saved = 0;
}

bool editor_undo_replace(struct editor_undo *undo, struct editor_text *text,
                         enum editor_edit_kind kind, uint64_t offset,
                         uint64_t remove, const char *insert,
                         size_t insert_length)
{
    if (!undo || !text) {
        return false;
    }
    uint64_t total = editor_text_length(text);
    if (offset > total || remove > total - offset) {
        return false;
    }
    if (remove == 0 && insert_length == 0) {
        return true;
    }
    if ((!insert && insert_length > 0) || remove > SIZE_MAX) {
        return false;
    }
    if (undo->current > 0 && undo->current != undo->saved) {
        struct editor_undo_node *node = &undo->nodes[undo->current];
        if (!node->child_count && change_joins(&node->group, kind, offset, remove, insert_length))
            return extend_run(node, text, offset, (size_t)remove, insert, insert_length);
    }
    struct editor_group group = { .kind = kind };
    if (remove > SIZE_MAX - insert_length || !reserve_node(undo) ||
        !group_alloc(&group, 1, (size_t)remove + insert_length))
        return false;
    change_init(group.changes, (char *)(group.changes + 1), text,
                offset, (size_t)remove, insert, insert_length);
    if (!editor_text_replace(text, offset, remove, insert, insert_length)) {
        group_free(&group);
        return false;
    }
    push_group(undo, group);
    return true;
}

/* Reports the text range that `group` covers after an undo or a redo. Each
 * change has an offset in the text that the change before it leaves. */
static struct editor_edit_range group_range(const struct editor_group *group,
                                            bool undo)
{
    const struct editor_change *first = group->changes;
    if (group->count == 1) {
        return (struct editor_edit_range){
            first->offset, undo ? first->remove_length : first->insert_length,
        };
    }
    uint64_t start = 0, end = 0;
    for (int i = 0; i < group->count; i++) {
        const struct editor_change *change = &group->changes[undo ? group->count - 1 - i : i];
        uint64_t remove = undo ? change->insert_length : change->remove_length;
        uint64_t insert = undo ? change->remove_length : change->insert_length;
        uint64_t last = change->offset + remove;
        if (!i || change->offset < start) start = change->offset;
        if (!i || last > end) end = last;
        end = end - remove + insert;
    }
    return (struct editor_edit_range){ .offset = start, .length = end - start };
}

static bool apply_group_undo(const struct editor_group *group, struct editor_text *text)
{
    for (int i = group->count - 1; i >= 0; i--) {
        const struct editor_change *change = &group->changes[i];
        if (!editor_text_replace(text, change->offset, change->insert_length,
                                 change->remove, change->remove_length)) {
            for (int j = i + 1; j < group->count; j++) {
                const struct editor_change *redo = &group->changes[j];
                (void)editor_text_replace(text, redo->offset, redo->remove_length,
                                          redo->insert, redo->insert_length);
            }
            return false;
        }
    }
    return true;
}

static bool apply_group_redo(const struct editor_group *group, struct editor_text *text)
{
    for (int i = 0; i < group->count; i++) {
        const struct editor_change *change = &group->changes[i];
        if (!editor_text_replace(text, change->offset, change->remove_length,
                                 change->insert, change->insert_length)) {
            for (int j = i - 1; j >= 0; j--) {
                const struct editor_change *un = &group->changes[j];
                (void)editor_text_replace(text, un->offset, un->insert_length,
                                          un->remove, un->remove_length);
            }
            return false;
        }
    }
    return true;
}

bool editor_undo_replace_many(struct editor_undo *undo, struct editor_text *text,
                             const struct editor_replacement *items, size_t count)
{
    if (!undo || !text || !items || !count || count > INT_MAX) return false;
    uint64_t total = editor_text_length(text);
    uint64_t limit = total;
    size_t bytes = 0;
    for (size_t i = count; i > 0; --i) {
        const struct editor_replacement *item = &items[i - 1];
        if (item->offset > limit || item->remove > limit - item->offset ||
            (!item->remove && !item->length) || (item->length && !item->bytes) ||
            item->length > UINT64_MAX - (total - item->remove) ||
            item->length > SIZE_MAX - bytes || item->remove > SIZE_MAX - bytes - item->length)
            return false;
        bytes += item->length + (size_t)item->remove;
        limit = item->offset;
        total = total - item->remove + item->length;
    }
    struct editor_group group = { .kind = EDITOR_EDIT_COMMAND, .closed = true };
    if (!reserve_node(undo) || !group_alloc(&group, count, bytes))
        return false;
    char *data = (char *)(group.changes + count);
    for (size_t i = 0; i < count; ++i) {
        const struct editor_replacement *item = &items[count - 1 - i];
        data = change_init(&group.changes[i], data, text, item->offset,
                           (size_t)item->remove, item->bytes, item->length);
    }
    if (!apply_group_redo(&group, text)) {
        group_free(&group);
        return false;
    }
    push_group(undo, group);
    return true;
}

bool editor_undo_undo(struct editor_undo *undo, struct editor_text *text,
                      struct editor_edit_range *range)
{
    if (!undo || !text || undo->current <= 0) {
        return false;
    }
    struct editor_undo_node *node = &undo->nodes[undo->current];
    struct editor_edit_range changed = group_range(&node->group, true);
    if (!apply_group_undo(&node->group, text)) {
        return false;
    }
    undo->current = node->parent_id >= 0 ? node->parent_id : 0;
    if (range) {
        *range = changed;
    }
    return true;
}

bool editor_undo_redo(struct editor_undo *undo, struct editor_text *text,
                      struct editor_edit_range *range)
{
    if (!undo || !text) {
        return false;
    }
    int32_t next_id = undo->nodes[undo->current].active_child;
    if (next_id < 0 || (size_t)next_id >= undo->count) {
        return false;
    }
    struct editor_undo_node *next = &undo->nodes[next_id];
    struct editor_edit_range changed = group_range(&next->group, false);
    if (!apply_group_redo(&next->group, text)) {
        return false;
    }
    undo->current = next_id;
    if (range) {
        *range = changed;
    }
    return true;
}

bool editor_undo_applied(const struct editor_undo *undo, bool redo, size_t index,
                         struct editor_undo_change *change)
{
    if (!undo || !change) return false;
    int32_t id = redo ? undo->current : undo->nodes[undo->current].active_child;
    if (id < 0 || (size_t)id >= undo->count) return false;
    const struct editor_group *group = &undo->nodes[id].group;
    if (index >= (size_t)group->count) return false;
    const struct editor_change *c = &group->changes[redo ? index : (size_t)group->count - 1u - index];
    *change = (struct editor_undo_change){
        .offset = c->offset,
        .remove = redo ? c->remove_length : c->insert_length,
        .insert = redo ? c->insert_length : c->remove_length,
        .bytes = redo ? c->insert : c->remove,
    };
    return true;
}

void editor_undo_break(struct editor_undo *undo)
{
    if (!undo || undo->current <= 0) {
        return;
    }
    undo->nodes[undo->current].group.closed = true;
}

size_t editor_undo_mark(struct editor_undo *undo)
{
    editor_undo_break(undo);
    return undo ? undo->count : 0u;
}

void editor_undo_join(struct editor_undo *undo, size_t mark)
{
    if (!undo) return;
    editor_undo_break(undo);
    if (undo->saved >= 0 && undo->saved < undo->current && (size_t)undo->saved >= mark)
        mark = (size_t)undo->saved + 1u;
    size_t last = (size_t)undo->current;
    if (!mark || mark >= last || last + 1u != undo->count) return;

    /* Changes point inside their own group's allocation. Repack the whole
     * chain once so that a failed allocation leaves the history intact. */
    int count = 0;
    size_t bytes = 0;
    for (size_t i = mark; i <= last; ++i) {
        const struct editor_undo_node *node = &undo->nodes[i];
        if (i != mark && node->parent_id != (int32_t)i - 1) return;
        if (node->group.count > INT_MAX - count) return;
        count += node->group.count;
        for (int j = 0; j < node->group.count; ++j) {
            const struct editor_change *change = &node->group.changes[j];
            size_t size = change->insert_length + change->remove_length;
            if (size > SIZE_MAX - bytes) return;
            bytes += size;
        }
    }
    struct editor_group joined = { .kind = EDITOR_EDIT_COMMAND, .closed = true };
    if (!group_alloc(&joined, count, bytes)) return;
    struct editor_change *dst = joined.changes;
    char *data = (char *)(dst + count);
    for (size_t i = mark; i <= last; ++i) {
        struct editor_group *group = &undo->nodes[i].group;
        for (int j = 0; j < group->count; ++j, ++dst) {
            const struct editor_change *src = &group->changes[j];
            *dst = *src;
            dst->insert = data;
            memcpy(data, src->insert, src->insert_length);
            data += src->insert_length;
            dst->remove = data;
            memcpy(data, src->remove, src->remove_length);
            data += src->remove_length;
        }
        group_free(group);
    }
    struct editor_undo_node *node = &undo->nodes[mark];
    node->group = joined;
    node->active_child = -1;
    node->child_count = 0;
    undo->count = mark + 1;
    undo->current = (int32_t)mark;
    if (undo->saved == (int32_t)last) undo->saved = undo->current;
}

bool editor_undo_can_undo(const struct editor_undo *undo)
{
    return undo && undo->current > 0;
}

bool editor_undo_can_redo(const struct editor_undo *undo)
{
    if (!undo) {
        return false;
    }
    int32_t next = undo->nodes[undo->current].active_child;
    return next >= 0 && (size_t)next < undo->count;
}

void editor_undo_mark_saved(struct editor_undo *undo)
{
    if (undo) {
        undo->saved = undo->current;
    }
}

void editor_undo_mark_modified(struct editor_undo *undo)
{
    if (undo) {
        undo->saved = -1;
    }
}

bool editor_undo_modified(const struct editor_undo *undo)
{
    return undo && (undo->saved < 0 || undo->saved != undo->current);
}

size_t editor_undo_node_count(const struct editor_undo *undo)
{
    return undo ? undo->count : 0u;
}

uint32_t editor_undo_current_node(const struct editor_undo *undo)
{
    return undo ? (uint32_t)undo->current : 0u;
}

static bool node_on_active_path(const struct editor_undo *undo, uint32_t node_id)
{
    int32_t id = (int32_t)node_id;
    int32_t cur = undo->current;
    uint32_t target_depth = undo->nodes[id].depth;
    uint32_t cur_depth = undo->nodes[cur].depth;
    if (target_depth <= cur_depth) {
        while (cur >= 0 && undo->nodes[cur].depth > target_depth) {
            cur = undo->nodes[cur].parent_id;
        }
        return cur == id;
    }
    while (cur >= 0 && undo->nodes[cur].depth < target_depth) {
        cur = undo->nodes[cur].active_child;
    }
    return cur == id;
}

bool editor_undo_get_node(const struct editor_undo *undo, uint32_t node_id,
                          struct editor_undo_node_info *out)
{
    if (!undo || !out || (size_t)node_id >= undo->count) {
        return false;
    }
    const struct editor_undo_node *node = &undo->nodes[node_id];
    *out = (struct editor_undo_node_info){
        .id = node_id,
        .parent_id = node->parent_id,
        .depth = node->depth,
        .child_count = node->child_count,
        .on_active_path = node_on_active_path(undo, node_id),
        .is_current = (int32_t)node_id == undo->current,
        .timestamp_ms = node->timestamp_ms,
    };
    format_label(&node->group, out);
    return true;
}

bool editor_undo_jump_to(struct editor_undo *undo, struct editor_text *text,
                         uint32_t target_id, struct editor_edit_range *range)
{
    if (!undo || !text || (size_t)target_id >= undo->count) {
        return false;
    }
    if ((int32_t)target_id == undo->current) {
        if (range) {
            *range = (struct editor_edit_range){0};
        }
        return true;
    }

    int32_t a = undo->current;
    int32_t b = (int32_t)target_id;
    while (undo->nodes[a].depth > undo->nodes[b].depth) {
        a = undo->nodes[a].parent_id;
    }
    while (undo->nodes[b].depth > undo->nodes[a].depth) {
        b = undo->nodes[b].parent_id;
    }
    while (a != b) {
        a = undo->nodes[a].parent_id;
        b = undo->nodes[b].parent_id;
    }
    int32_t lca = a;

    size_t up_len = (size_t)(undo->nodes[undo->current].depth - undo->nodes[lca].depth);
    size_t down_len = (size_t)(undo->nodes[target_id].depth - undo->nodes[lca].depth);
    int32_t *up_ids = up_len > 0u ? malloc(up_len * sizeof(*up_ids)) : NULL;
    int32_t *down_ids = down_len > 0u ? malloc(down_len * sizeof(*down_ids)) : NULL;
    if ((up_len > 0u && !up_ids) || (down_len > 0u && !down_ids)) {
        free(up_ids);
        free(down_ids);
        return false;
    }

    int32_t walk = undo->current;
    for (size_t i = 0u; i < up_len; i++) {
        up_ids[i] = walk;
        walk = undo->nodes[walk].parent_id;
    }
    walk = (int32_t)target_id;
    for (size_t i = down_len; i > 0u; i--) {
        down_ids[i - 1u] = walk;
        walk = undo->nodes[walk].parent_id;
    }

    struct editor_edit_range last_range = {0};
    size_t undone = 0u;
    for (size_t i = 0u; i < up_len; i++) {
        const struct editor_group *g = &undo->nodes[up_ids[i]].group;
        if (!apply_group_undo(g, text)) {
            for (size_t k = undone; k > 0u; k--) {
                (void)apply_group_redo(&undo->nodes[up_ids[k - 1u]].group, text);
            }
            free(up_ids);
            free(down_ids);
            return false;
        }
        last_range = group_range(g, true);
        undone++;
    }

    size_t redone = 0u;
    for (size_t i = 0u; i < down_len; i++) {
        const struct editor_group *g = &undo->nodes[down_ids[i]].group;
        if (!apply_group_redo(g, text)) {
            for (size_t k = redone; k > 0u; k--) {
                (void)apply_group_undo(&undo->nodes[down_ids[k - 1u]].group, text);
            }
            for (size_t k = up_len; k > 0u; k--) {
                (void)apply_group_redo(&undo->nodes[up_ids[k - 1u]].group, text);
            }
            free(up_ids);
            free(down_ids);
            return false;
        }
        last_range = group_range(g, false);
        redone++;
    }

    for (size_t i = 0u; i < down_len; i++) {
        int32_t child = down_ids[i];
        int32_t parent = undo->nodes[child].parent_id;
        if (parent >= 0) {
            undo->nodes[parent].active_child = child;
        }
    }
    undo->current = (int32_t)target_id;
    free(up_ids);
    free(down_ids);
    if (range) {
        *range = last_range;
    }
    return true;
}
