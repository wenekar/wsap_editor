#define _POSIX_C_SOURCE 200809L

#include "editor/vim/vim.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "editor/edit.h"
#include "editor/syntax.h"
#include "editor/text.h"
#include "editor/vim/text.h"

#include <limits.h>

static bool is_blank_byte(unsigned char c)
{
    return c == ' ' || c == '\t';
}

#define VIM_MAX_COUNT 9999u
/* Blanks that < removes when a level is a tab. */
#define VIM_SHIFT_WIDTH 4u
#define VIM_CHANGES (WSAP_VIM_MARK_COUNT - WSAP_VIM_MARK_CHANGES)

/* d, c, y, <, and > stand for themselves in pending_op. */
enum operator {
    OP_LOWER = 'u',
    OP_UPPER = 'U',
    OP_SWAP_CASE = '~',
    OP_REWRAP = 'q',
    OP_COMMENT = 'C',
    OP_BLOCK_COMMENT = 'B',
    OP_REPLACE = 'R',
    OP_SURROUND = 'S',
    OP_EXCHANGE = 'X',
};

/* Values of pending_argument besides the key itself. */
enum argument {
    ARG_GR = 'G',       /* After gr. */
    ARG_DELIMITER = 'S', /* The new delimiter of ys or cs. */
};

/* Keys that only ask the host for an action. The prefix is 0 for a single key. */
static const struct command {
    char prefix;
    char key;
    bool repeats; /* A count runs the action again. */
    const char *action;
    const char *args;
} COMMANDS[] = {
    {0, 'K', false, "editor::Hover", NULL},
    {'g', '.', false, "editor::ToggleCodeActions", NULL},
    {'g', 'd', false, "editor::GoToDefinition", NULL},
    {'g', 'D', false, "editor::GoToDeclaration", NULL},
    {'g', 'y', false, "editor::GoToTypeDefinition", NULL},
    {'g', 'I', false, "editor::GoToImplementation", NULL},
    {'g', 'A', false, "editor::FindAllReferences", NULL},
    {'g', 'h', false, "editor::Hover", NULL},
    {'g', 'B', false, "editor::BlameHover", NULL},
    {'g', 's', false, "outline::Toggle", NULL},
    {'g', 'O', false, "outline::Toggle", NULL},
    {'g', 'S', false, "project_symbols::Toggle", NULL},
    {'g', ']', true, "editor::GoToDiagnostic", NULL},
    {'g', '[', true, "editor::GoToPreviousDiagnostic", NULL},
    {'g', '/', false, "pane::DeploySearch", NULL},
    {'g', ' ', false, "editor::OpenExcerpts", NULL},
    {'g', 'l', true, "editor::SelectNext", NULL},
    {'g', 'L', true, "editor::SelectPrevious", NULL},
    {'g', '>', true, "editor::SelectNext", "{\"replace_newest\":true}"},
    {'g', '<', true, "editor::SelectPrevious", "{\"replace_newest\":true}"},
    {'g', 'a', false, "editor::SelectAllMatches", NULL},
    {'g', 't', false, "pane::ActivateNextItem", NULL},
    {'g', 'T', true, "pane::ActivatePreviousItem", NULL},
    {ARG_GR, 'a', false, "editor::ToggleCodeActions", NULL},
    {ARG_GR, 'n', false, "editor::Rename", NULL},
    {ARG_GR, 'r', false, "editor::FindAllReferences", NULL},
    {ARG_GR, 'i', false, "editor::GoToImplementation", NULL},
    {ARG_GR, 't', false, "editor::GoToTypeDefinition", NULL},
    {'c', 'd', false, "editor::Rename", NULL},
    {']', 'd', true, "editor::GoToDiagnostic", NULL},
    {'[', 'd', true, "editor::GoToPreviousDiagnostic", NULL},
    {']', 'c', true, "editor::GoToHunk", NULL},
    {'[', 'c', true, "editor::GoToPreviousHunk", NULL},
    {']', 'b', true, "pane::ActivateNextItem", NULL},
    {'[', 'b', true, "pane::ActivatePreviousItem", NULL},
    {']', 'B', false, "pane::ActivateLastItem", NULL},
    {'[', 'B', false, "pane::ActivateItem", "0"},
    {']', 'e', true, "editor::MoveLineDown", NULL},
    {'[', 'e', true, "editor::MoveLineUp", NULL},
    {']', 'x', true, "editor::SelectSmallerSyntaxNode", NULL},
    {'[', 'x', true, "editor::SelectLargerSyntaxNode", NULL},
    {']', 'n', true, "editor::SelectNextSyntaxNode", NULL},
    {'[', 'n', true, "editor::SelectPreviousSyntaxNode", NULL},
    {'z', 'a', false, "editor::ToggleFold", NULL},
    {'z', 'A', false, "editor::ToggleFoldRecursive", NULL},
    {'z', 'c', false, "editor::Fold", NULL},
    {'z', 'C', false, "editor::FoldRecursive", NULL},
    {'z', 'o', false, "editor::UnfoldLines", NULL},
    {'z', 'O', false, "editor::UnfoldRecursive", NULL},
    {'z', 'M', false, "editor::FoldAll", NULL},
    {'z', 'R', false, "editor::UnfoldAll", NULL},
};

/* Commands of the : line. An action can name several, with spaces between. */
static const struct {
    const char *names;
    enum wsap_vim_action_kind kind;
    const char *action;
} EX_COMMANDS[] = {
    {"w write up update", WSAP_VIM_ACT_WRITE, NULL},
    {"q quit clo close bd bdelete tabc tabclose", WSAP_VIM_ACT_QUIT, NULL},
    {"wq x xit exit", WSAP_VIM_ACT_WRITE_QUIT, NULL},
    {"q! quit! bd! bdelete!", WSAP_VIM_ACT_FORCE_QUIT, NULL},
    {"noh nohlsearch", WSAP_VIM_ACT_ESCAPE, NULL},
    {"wa wall", WSAP_VIM_ACT_COMMAND, "workspace::SaveAll"},
    {"wqa wqall xa xall", WSAP_VIM_ACT_COMMAND, "workspace::SaveAll zed::Quit"},
    {"qa qall quita quitall", WSAP_VIM_ACT_COMMAND, "zed::Quit"},
    {"sp split", WSAP_VIM_ACT_COMMAND, "pane::SplitDown"},
    {"vs vsplit", WSAP_VIM_ACT_COMMAND, "pane::SplitRight"},
    {"new", WSAP_VIM_ACT_COMMAND, "pane::SplitDown workspace::NewFile"},
    {"vne vnew", WSAP_VIM_ACT_COMMAND, "pane::SplitRight workspace::NewFile"},
    {"tabnew tabe tabedit ene enew", WSAP_VIM_ACT_COMMAND, "workspace::NewFile"},
    {"tabn tabnext bn bnext", WSAP_VIM_ACT_COMMAND, "pane::ActivateNextItem"},
    {"tabp tabprevious tabN bp bprevious bN", WSAP_VIM_ACT_COMMAND, "pane::ActivatePreviousItem"},
    {"tabl tablast bl blast", WSAP_VIM_ACT_COMMAND, "pane::ActivateLastItem"},
    {"on only tabo tabonly", WSAP_VIM_ACT_COMMAND, "workspace::CloseInactiveTabsAndPanes"},
    {"ls buffers files", WSAP_VIM_ACT_COMMAND, "tab_switcher::Toggle"},
    {"E Ex Explore", WSAP_VIM_ACT_COMMAND, "project_panel::ToggleFocus"},
    {"G Git", WSAP_VIM_ACT_COMMAND, "git_panel::ToggleFocus"},
    {"D Debug", WSAP_VIM_ACT_COMMAND, "debug_panel::ToggleFocus"},
    {"te term terminal", WSAP_VIM_ACT_COMMAND, "terminal_panel::Toggle"},
    {"cl clist cope copen", WSAP_VIM_ACT_COMMAND, "diagnostics::Deploy"},
    {"cc", WSAP_VIM_ACT_COMMAND, "editor::Hover"},
    {"cn cnext", WSAP_VIM_ACT_COMMAND, "editor::GoToDiagnostic"},
    {"cp cprevious cN", WSAP_VIM_ACT_COMMAND, "editor::GoToPreviousDiagnostic"},
    {"dif diff diffthis", WSAP_VIM_ACT_COMMAND, "editor::ToggleSelectedDiffHunks"},
};

/* Offsets that a batch tracks for each cursor. */
enum { AT_ANCHOR, AT_HEAD, AT_VISUAL_ANCHOR, AT_VISUAL_HEAD, AT_COUNT };

struct slot {
    bool done;  /* Processed, or inside a range that another cursor processed. */
    char *yank; /* Owned. What this cursor puts into the register. */
    size_t yank_length;
    bool yank_linewise;
};

/* One key at every cursor. */
struct batch {
    struct wsap_vim_state *v;
    struct editor_document *doc;
    struct wsap_cursor *items;
    size_t count, primary;
    uint64_t *offsets;
    struct slot *slots;
    struct editor_marks marks;
    struct wsap_vim_result res;
    bool digit;   /* The key was part of a count. */
};

/* One key at one cursor. */
struct pass {
    struct batch *all;
    struct wsap_vim_state *v;
    struct editor_document *doc;
    const struct editor_text *text;
    struct wsap_cursor *sel;
    size_t index;
};

struct motion {
    uint64_t to;
    bool found;
    bool inclusive;
    bool linewise;
    bool keep_column;
    bool jump;
};

/* --- Counts and carets --- */

static void reset_pending(struct wsap_vim_state *v)
{
    v->pending_count = v->op_count = 0u;
    v->pending_op = v->pending_argument = v->surround = 0;
}

static bool has_count(const struct wsap_vim_state *v)
{
    return v->pending_count || v->op_count;
}

static uint32_t count_of(const struct wsap_vim_state *v)
{
    uint32_t count = (v->pending_count ? v->pending_count : 1u) * (v->op_count ? v->op_count : 1u);
    return count < VIM_MAX_COUNT ? count : VIM_MAX_COUNT;
}

static uint32_t take_count(struct wsap_vim_state *v)
{
    uint32_t count = count_of(v);
    v->pending_count = v->op_count = 0u;
    return count;
}

static void start_operator(struct wsap_vim_state *v, char op)
{
    v->op_count = has_count(v) ? count_of(v) : 0u;
    v->pending_count = 0u;
    v->pending_op = op;
    v->pending_argument = 0;
}

uint64_t wsap_vim_normal_offset(const struct editor_text *text, uint64_t off)
{
    uint64_t total = editor_text_length(text);
    /* Only line endings and EOF need a line lookup. */
    if (off < total) {
        unsigned char ch = vim_byte(text, off);
        if ((ch & 0xC0u) == 0x80u) return vim_prev(text, off);
        if (ch != '\r' && ch != '\n') return off;
    }
    if (off > total) off = total;
    return vim_clamp(text, vim_line_of(text, off), off);
}

uint64_t wsap_vim_selection_caret(const struct editor_text *text, const struct wsap_cursor *cursor)
{
    if (cursor->head <= cursor->anchor) return cursor->head;
    /* Only the high end is exclusive. Normalize the final selected byte
     * to its UTF-8 character and keep a selected line break on that line. */
    uint64_t last = wsap_vim_normal_offset(text, cursor->head - 1u);
    return last < cursor->anchor ? cursor->anchor : last;
}

uint64_t wsap_vim_caret_offset(const struct wsap_vim_state *v, const struct editor_text *text,
                               const struct wsap_cursor *cursor)
{
    if (wsap_vim_is_visual(v)) return v->visual_head;
    if (!cursor) return 0u;
    if (!v || !v->enabled || v->mode == WSAP_VIM_INSERT) return cursor->head;
    return wsap_vim_selection_caret(text, cursor);
}

static uint64_t caret_of(const struct pass *p)
{
    uint64_t caret = wsap_vim_caret_offset(p->v, p->text, p->sel);
    uint64_t total = editor_text_length(p->text);
    return caret < total ? caret : total;
}

static void set_caret(struct wsap_cursor *sel, uint64_t off)
{
    sel->anchor = sel->head = off;
    sel->has_preferred_col = false;
}

/* A collapsed section is one line, so whole lines include all of it. */
static struct vim_range whole_lines(const struct wsap_vim_state *v, const struct editor_text *text,
                                    uint32_t first, uint32_t last)
{
    return vim_lines(text, editor_folds_first_line(v->folds, first), editor_folds_last_line(v->folds, last));
}

/* Selects from one character to another. Returns head on a character. */
static uint64_t select_characters(const struct wsap_vim_state *v, const struct editor_text *text,
                                  uint64_t anchor, uint64_t head, struct wsap_cursor *sel)
{
    uint64_t total = editor_text_length(text);
    if (anchor > total) anchor = total;
    head = wsap_vim_normal_offset(text, head);
    if (v->mode == WSAP_VIM_VISUAL_LINE) {
        uint32_t from = vim_line_of(text, anchor), to = vim_line_of(text, head);
        struct vim_range range = whole_lines(v, text, from < to ? from : to, from < to ? to : from);
        sel->anchor = from <= to ? range.start : range.end;
        sel->head = from <= to ? range.end : range.start;
    } else {
        /* Vim includes both endpoint characters. The editor stores byte
         * ranges with an exclusive upper bound, also for backward motion. */
        uint64_t last = head >= anchor ? head : anchor;
        uint64_t end = vim_next(text, last, total);
        if (end < total && vim_byte(text, last) == '\r' && vim_byte(text, end) == '\n') end++;
        sel->anchor = head >= anchor ? anchor : end;
        sel->head = head >= anchor ? end : head;
    }
    return head;
}

static void set_visual_head(struct pass *p, uint64_t head, bool keep_column)
{
    p->v->visual_head = select_characters(p->v, p->text, p->v->visual_anchor, head, p->sel);
    if (!keep_column) p->sel->has_preferred_col = false;
}

/* Returns the characters at both ends of a selection. */
static void selection_ends(const struct editor_text *text, const struct wsap_cursor *sel,
                           uint64_t *anchor, uint64_t *head)
{
    uint64_t low = wsap_cursor_start(*sel), high = wsap_cursor_end(*sel);
    uint64_t last = high > low ? vim_prev(text, high) : high;
    if (last > low && vim_byte(text, last) == '\n' && vim_byte(text, last - 1u) == '\r') last--;
    bool forward = sel->head >= sel->anchor;
    *anchor = forward ? low : last;
    *head = forward ? last : low;
}

/* Returns false if the host changed the selection or its text. */
static bool shows_selection(const struct wsap_vim_state *v, const struct editor_text *text,
                            const struct wsap_cursor *sel)
{
    struct wsap_cursor own;
    select_characters(v, text, v->visual_anchor, v->visual_head, &own);
    return own.anchor == sel->anchor && own.head == sel->head;
}

void wsap_vim_open_selections(const struct wsap_vim_state *v, const struct editor_text *text,
                              struct wsap_cursors *cursors, bool past)
{
    for (size_t i = 0u; i < cursors->count; ++i) {
        struct wsap_cursor *sel = &cursors->items[i];
        /* A selection of whole lines does not tell the column of the caret. */
        if (i == cursors->primary && shows_selection(v, text, sel)) {
            sel->anchor = v->visual_anchor;
            sel->head = v->visual_head;
        } else {
            selection_ends(text, sel, &sel->anchor, &sel->head);
        }
        if (past) sel->head = vim_next(text, sel->head, editor_text_length(text));
    }
}

void wsap_vim_close_selections(struct wsap_vim_state *v, const struct editor_text *text,
                               struct wsap_cursors *cursors, bool past)
{
    for (size_t i = 0u; i < cursors->count; ++i) {
        struct wsap_cursor *sel = &cursors->items[i];
        uint64_t anchor = sel->anchor, head = past ? vim_prev(text, sel->head) : sel->head;
        head = select_characters(v, text, anchor, head, sel);
        if (i != cursors->primary) continue;
        v->visual_anchor = anchor;
        v->visual_head = head;
    }
    wsap_cursors_normalize(cursors, NULL);
}

void wsap_vim_follow_selections(struct wsap_vim_state *v, const struct editor_text *text,
                                struct wsap_cursors *cursors, bool edited)
{
    if (!v || !v->enabled || !text || !cursors || cursors->primary >= cursors->count ||
        v->mode == WSAP_VIM_INSERT) return;
    const struct wsap_cursor *sel = &cursors->items[cursors->primary];
    bool range = !wsap_cursor_empty(*sel);
    if (wsap_vim_is_visual(v) ? shows_selection(v, text, sel) : !range) return;
    reset_pending(v);
    if (range && edited && v->mode == WSAP_VIM_VISUAL_LINE) {
        wsap_vim_open_selections(v, text, cursors, false);
        wsap_vim_close_selections(v, text, cursors, false);
        return;
    }
    v->mode = range ? WSAP_VIM_VISUAL : WSAP_VIM_NORMAL;
    selection_ends(text, sel, &v->visual_anchor, &v->visual_head);
}

/* Ends a command in Normal mode. */
static void finish(struct pass *p, uint64_t caret)
{
    p->v->mode = WSAP_VIM_NORMAL;
    reset_pending(p->v);
    set_caret(p->sel, wsap_vim_normal_offset(p->text, caret));
}

static void start_insert(struct pass *p, uint64_t caret)
{
    uint32_t count = take_count(p->v);
    p->v->mode = WSAP_VIM_INSERT;
    reset_pending(p->v);
    p->v->insert_count = count;
    set_caret(p->sel, caret);
}

/* Returns where the edits of this pass moved the caret. */
static uint64_t moved_caret(const struct pass *p)
{
    return p->all->offsets[AT_COUNT * p->index + AT_HEAD];
}

/* --- The register --- */

static struct wsap_vim_register *register_in(struct wsap_vim_state *v)
{
    return v->shared ? v->shared : &v->own;
}

void wsap_vim_register_clear(struct wsap_vim_register *reg)
{
    if (!reg) return;
    free(reg->bytes);
    free(reg->pieces);
    *reg = (struct wsap_vim_register){0};
}

void wsap_vim_set_register(struct wsap_vim_state *v, const char *text, size_t length)
{
    if (!v || !text || !length) return;
    struct wsap_vim_register *reg = register_in(v);
    /* The clipboard holds text up to the first NUL. If it is the text that
     * went there, the register still knows its lines and its cursors. */
    if (reg->bytes && strlen(reg->bytes) == length && !memcmp(reg->bytes, text, length)) return;
    char *bytes = malloc(length + 1u);
    if (!bytes) return;
    memcpy(bytes, text, length);
    bytes[length] = '\0';
    wsap_vim_register_clear(reg);
    *reg = (struct wsap_vim_register){
        .bytes = bytes, .length = length, .linewise = text[length - 1u] == '\n',
    };
}

bool wsap_vim_reads_register(const struct wsap_vim_state *v, uint32_t cp)
{
    if (!v || !v->enabled || (v->mode != WSAP_VIM_NORMAL && !wsap_vim_is_visual(v)) || v->pending_op)
        return false;
    /* gR takes a motion, so read the clipboard when the operator starts. */
    if (v->pending_argument) return v->pending_argument == 'g' && cp == 'R';
    if (cp == '.' && v->mode == WSAP_VIM_NORMAL && v->repeat.key_count) {
        const struct wsap_vim_key *keys = v->repeat.keys;
        return keys[0].cp == 'p' || keys[0].cp == 'P' ||
               (v->repeat.key_count > 1u && keys[0].cp == 'g' && keys[1].cp == 'R');
    }
    return cp == 'p' || cp == 'P';
}

static void store_yank(struct pass *p, struct vim_range range)
{
    if (range.end <= range.start) return;
    struct slot *slot = &p->all->slots[p->index];
    size_t length = 0u;
    char *copy = vim_copy(p->text, range.start, range.end, &length);
    if (!copy) return;
    free(slot->yank);
    slot->yank = copy;
    slot->yank_length = length;
    slot->yank_linewise = range.linewise;
}

static void flash(struct wsap_vim_state *v, uint64_t start, uint64_t end)
{
    if (end <= start) return;
    if (v->yanked_count == v->yanked_capacity) {
        size_t capacity = v->yanked_capacity ? 2u * v->yanked_capacity : 4u;
        struct editor_edit_range *grown = realloc(v->yanked, capacity * sizeof(*grown));
        if (!grown) return;
        v->yanked = grown;
        v->yanked_capacity = capacity;
    }
    v->yanked[v->yanked_count++] = (struct editor_edit_range){start, end - start};
}

/* Joins the text of all cursors, one per line, and remembers the parts. */
static void fill_register(struct batch *all)
{
    struct wsap_vim_state *v = all->v;
    size_t total = 0u, used = 0u, filled = 0u;
    bool linewise = false;
    for (size_t i = 0u; i < all->count; ++i) {
        if (!all->slots[i].yank) continue;
        total += all->slots[i].yank_length + 1u;
        linewise |= all->slots[i].yank_linewise;
        filled++;
    }
    if (!filled) return;
    char *bytes = malloc(total + 1u);
    struct wsap_vim_piece *pieces = filled > 1u ? malloc(filled * sizeof(*pieces)) : NULL;
    if (bytes && (pieces || filled == 1u)) {
        size_t n = 0u;
        for (size_t i = 0u; i < all->count; ++i) {
            const struct slot *slot = &all->slots[i];
            if (!slot->yank) continue;
            if (used && bytes[used - 1u] != '\n') bytes[used++] = '\n';
            if (pieces) pieces[n++] = (struct wsap_vim_piece){used, slot->yank_length};
            memcpy(bytes + used, slot->yank, slot->yank_length);
            used += slot->yank_length;
        }
        bytes[used] = '\0';
        struct wsap_vim_register *reg = register_in(v);
        wsap_vim_register_clear(reg);
        *reg = (struct wsap_vim_register){bytes, used, linewise, pieces, pieces ? filled : 0u};
        if (v->system_clipboard && v->on_yank) v->on_yank(v->yank_ud, bytes);
    } else {
        free(bytes);
        free(pieces);
    }
    for (size_t i = 0u; i < all->count; ++i) {
        free(all->slots[i].yank);
        all->slots[i].yank = NULL;
    }
}

/* Gives each cursor its own part if there is one for each. */
static struct wsap_vim_piece register_of(const struct pass *p)
{
    const struct wsap_vim_register *reg = register_in(p->v);
    if (p->all->count > 1u && reg->piece_count == p->all->count) return reg->pieces[p->index];
    return (struct wsap_vim_piece){0u, reg->length};
}

static size_t without_break(const char *bytes, size_t length)
{
    if (length && bytes[length - 1u] == '\n') length--;
    if (length && bytes[length - 1u] == '\r') length--;
    return length;
}

/* A put is one edit, even when a linewise register needs line breaks
 * around it. Keep the file's final newline convention at EOF. */
static void put_register(struct pass *p, bool after)
{
    struct wsap_vim_state *v = p->v;
    const struct editor_text *text = p->text;
    const struct wsap_vim_register *reg = register_in(v);
    struct wsap_vim_piece piece = register_of(p);
    uint32_t count = take_count(v);
    bool visual = wsap_vim_is_visual(v);
    bool linewise = v->mode == WSAP_VIM_VISUAL_LINE;
    bool whole_lines = linewise || reg->linewise;
    uint64_t start = visual ? wsap_cursor_start(*p->sel) : p->sel->head;
    uint64_t end = visual ? wsap_cursor_end(*p->sel) : start;
    uint32_t line = vim_line_of(text, start);
    struct editor_line ln = vim_line(text, line);
    if (!piece.length) {
        reset_pending(v);
        return;
    }

    bool before_break = false, after_break = false;
    if (!visual) {
        if (reg->linewise) {
            if (after) line = editor_folds_last_line(v->folds, line);
            ln = vim_line(text, line);
            start = after ? ln.end : ln.start;
            before_break = after && ln.end == ln.start + ln.length;
            after_break = !before_break;
            if (after) line++;
        } else if (after && ln.length) {
            start = vim_next(text, start, ln.start + ln.length);
        }
        end = start;
    } else if (whole_lines) {
        before_break = !linewise && start > ln.start;
        if (before_break) line++;
        after_break = linewise ? end > start && vim_byte(text, end - 1u) == '\n'
                               : end < editor_text_length(text) && vim_byte(text, end) != '\n' &&
                                 vim_byte(text, end) != '\r';
    }

    const char *eol = editor_text_line_ending(text) == EDITOR_LINE_CRLF ? "\r\n" : "\n";
    size_t eol_length = strlen(eol);
    const char *bytes = reg->bytes + piece.start;
    size_t length = reg->linewise ? without_break(bytes, piece.length) : piece.length;
    size_t between = reg->linewise ? eol_length : 0u;
    /* Text that ends with a break already has the one after it. */
    bool ends = !reg->linewise && bytes[length - 1u] == '\n';
    size_t suffix = after_break && !ends ? eol_length : 0u;
    size_t prefix = before_break ? eol_length : 0u;
    if (length + between > (SIZE_MAX / 2u) / count) return;
    size_t size = prefix + count * length + (count - 1u) * between + suffix;
    char *joined = malloc(size + 1u);
    if (!joined) return;
    memcpy(joined, eol, prefix);
    size_t used = prefix;
    for (uint32_t i = 0u; i < count; ++i) {
        if (i && between) memcpy(joined + used, eol, between);
        if (i) used += between;
        memcpy(joined + used, bytes, length);
        used += length;
    }
    memcpy(joined + used, eol, suffix);

    /* p swaps the register with the replaced text, and P keeps the register.
     * With the system clipboard both keep it, so the same text can replace
     * several others. */
    if (visual && after && !v->system_clipboard) store_yank(p, (struct vim_range){start, end, linewise});
    bool ok = editor_document_replace(p->doc, start, end - start, joined, size);
    free(joined);
    if (!ok) return;
    finish(p, whole_lines ? vim_first_non_blank(text, line) : vim_prev(text, start + size));
}

/* --- Edits --- */

/* Marks the cursors in a range that this pass handles. They would otherwise
 * run the same command again, on the text after the range. */
static void claim(struct pass *p, struct vim_range range)
{
    for (size_t i = 0u; i < p->all->count; ++i) {
        uint64_t head = p->all->offsets[AT_COUNT * i + AT_HEAD];
        if (i != p->index && head >= range.start && head < range.end) p->all->slots[i].done = true;
    }
}

static uint32_t last_line_of(const struct editor_text *text, struct vim_range range)
{
    return vim_line_of(text, range.linewise && range.end > range.start ? range.end - 1u : range.end);
}

static void indent_lines(struct pass *p, uint32_t first, uint32_t last, bool right, uint32_t count)
{
    const struct editor_language *language = p->v->language;
    const char *unit = language && language->indent ? language->indent : "    ";
    size_t length = strlen(unit), width = *unit == '\t' ? VIM_SHIFT_WIDTH : length;
    for (uint32_t line = last + 1u; line-- > first;) {
        for (uint32_t i = 0u; i < count; ++i) {
            struct editor_line ln = vim_line(p->text, line);
            uint64_t remove = 0u;
            while (remove < width && remove < ln.length &&
                   vim_byte(p->text, ln.start + remove) == ' ') remove++;
            if (!remove && ln.length && vim_byte(p->text, ln.start) == '\t') remove = 1u;
            if (right && ln.length) editor_document_insert(p->doc, ln.start, unit, length);
            if (!right && remove) editor_document_delete(p->doc, ln.start, remove);
        }
    }
}

static void change_case(struct pass *p, struct vim_range range, char mode)
{
    size_t length = 0u, changed = 0u;
    char *bytes = vim_copy(p->text, range.start, range.end, &length);
    char *out = bytes ? vim_change_case(bytes, length, mode, &changed) : NULL;
    if (out && (changed != length || memcmp(bytes, out, length)))
        editor_document_replace(p->doc, range.start, length, out, changed);
    free(bytes);
    free(out);
}

static void toggle_comment(struct pass *p, struct vim_range range, bool block)
{
    enum wsap_lang lang = p->v->syntax ? wsap_syntax_lang(p->v->syntax) : WSAP_LANG_PLAIN;
    const char *line = wsap_lang_comment_line(lang), *open = NULL, *close = NULL;
    bool has_block = wsap_lang_comment_block(lang, &open, &close);
    bool has_line = line && *line;
    /* The break after the last line is not part of the comment. */
    uint64_t end = range.end;
    if (range.linewise) {
        struct editor_line last = vim_line(p->text, last_line_of(p->text, range));
        end = last.start + last.length;
    }
    struct wsap_cursor item = {.anchor = range.start, .head = end};
    struct wsap_cursors one = {.items = &item, .count = 1u, .capacity = 1u};
    if (has_block && (block || !has_line)) {
        if (range.linewise) {
            item.anchor = vim_first_non_blank(p->text, vim_line_of(p->text, range.start));
            if (item.anchor > end) item.anchor = end;
        }
        wsap_edit_toggle_block_comment(&one, p->doc, open, close);
    } else if (has_line) {
        wsap_edit_toggle_line_comment(&one, p->doc, line);
    }
}

static void replace_with_register(struct pass *p, struct vim_range range)
{
    const struct wsap_vim_register *reg = register_in(p->v);
    struct wsap_vim_piece piece = register_of(p);
    if (!piece.length) return;
    const char *bytes = reg->bytes + piece.start;
    size_t length = reg->linewise ? without_break(bytes, piece.length) : piece.length;
    uint64_t end = range.end;
    if (range.linewise) {
        struct editor_line last = vim_line(p->text, last_line_of(p->text, range));
        length = without_break(bytes, length);
        end = last.start + last.length;
    }
    editor_document_replace(p->doc, range.start, end - range.start, bytes, length);
}

/* The first call marks a range, and the second one swaps it with another. */
static void exchange(struct pass *p, struct vim_range range)
{
    struct wsap_vim_state *v = p->v;
    uint64_t *start = &v->mark_offsets[WSAP_VIM_MARK_EXCHANGE_START];
    uint64_t *end = &v->mark_offsets[WSAP_VIM_MARK_EXCHANGE_END];
    if (range.linewise) {
        struct editor_line last = vim_line(p->text, last_line_of(p->text, range));
        range.end = last.start + last.length;
    }
    if (!v->exchange) {
        *start = range.start;
        *end = range.end;
        v->exchange = true;
        flash(v, range.start, range.end);
        return;
    }
    v->exchange = false;
    if (range.start < *end && *start < range.end) return;
    struct vim_range low = {*start, *end, false}, high = range;
    if (range.start < *start) {
        high = low;
        low = range;
    }
    size_t low_length = 0u, high_length = 0u;
    char *first = vim_copy(p->text, low.start, low.end, &low_length);
    char *second = vim_copy(p->text, high.start, high.end, &high_length);
    if (first && second) {
        const struct editor_replacement edits[] = {
            {low.start, low.end - low.start, second, high_length},
            {high.start, high.end - high.start, first, low_length},
        };
        editor_document_replace_many(p->doc, edits, 2u);
    }
    free(first);
    free(second);
}

static void delete_range(struct pass *p, struct vim_range range, bool change)
{
    const struct editor_text *text = p->text;
    uint32_t line = vim_line_of(text, range.start);
    store_yank(p, range);
    if (range.linewise && change) {
        /* Keep the line itself, and its indentation. */
        struct editor_line last = vim_line(text, last_line_of(text, range));
        uint64_t end = last.start + last.length;
        while (range.start < end && is_blank_byte(vim_byte(text, range.start))) range.start++;
        range.end = end;
    } else if (range.linewise && range.start && range.end == editor_text_length(text) &&
               vim_byte(text, range.end - 1u) != '\n') {
        /* The last line has no break of its own, so remove the one before. */
        range.start -= range.start > 1u && vim_byte(text, range.start - 2u) == '\r' ? 2u : 1u;
    }
    if (range.end > range.start) editor_document_delete(p->doc, range.start, range.end - range.start);
    if (change) {
        p->v->pending_count = p->v->op_count = 0u;
        start_insert(p, range.start);
    } else {
        finish(p, range.linewise ? vim_first_non_blank(text, line) : range.start);
    }
}

static void apply_operator(struct pass *p, char op, struct vim_range range)
{
    struct wsap_vim_state *v = p->v;
    const struct editor_text *text = p->text;
    uint64_t total = editor_text_length(text);
    if (range.end > total) range.end = total;
    if (range.start > range.end) range.start = range.end;
    claim(p, range);
    uint32_t first = vim_line_of(text, range.start), last = last_line_of(text, range);
    uint64_t caret = range.start;
    switch (op) {
    case 'd':
    case 'c':
        delete_range(p, range, op == 'c');
        return;
    case 'y':
        store_yank(p, range);
        flash(v, range.start, range.end);
        /* Yanking lines leaves a caret on the first one in its column. */
        if (range.linewise && wsap_vim_is_normal(v) && vim_line_of(text, p->sel->head) == first)
            caret = p->sel->head;
        break;
    case '>':
    case '<':
        indent_lines(p, first, last, op == '>', wsap_vim_is_visual(v) ? count_of(v) : 1u);
        caret = vim_first_non_blank(text, first);
        break;
    case OP_LOWER:
    case OP_UPPER:
    case OP_SWAP_CASE:
        change_case(p, range, op);
        break;
    case OP_REWRAP: {
        struct wsap_cursor item = {.anchor = range.start, .head = range.end};
        struct wsap_cursors one = {.items = &item, .count = 1u, .capacity = 1u};
        wsap_edit_rewrap(&one, p->doc, 0u);
        caret = moved_caret(p);
        break;
    }
    case OP_COMMENT:
    case OP_BLOCK_COMMENT:
        toggle_comment(p, range, op == OP_BLOCK_COMMENT);
        caret = wsap_vim_is_visual(v) ? range.start : moved_caret(p);
        break;
    case OP_REPLACE:
        replace_with_register(p, range);
        break;
    case OP_EXCHANGE:
        if (p->index == p->all->primary) exchange(p, range);
        caret = moved_caret(p);
        break;
    case OP_SURROUND: {
        /* Select the text until the delimiter arrives. */
        if (range.linewise) {
            struct editor_line ln = vim_line(text, last);
            range.start = vim_first_non_blank(text, first);
            range.end = ln.start + ln.length;
        }
        if (range.end <= range.start) break;
        set_caret(p->sel, range.start);
        p->sel->head = range.end;
        v->pending_count = v->op_count = 0u;
        v->pending_argument = ARG_DELIMITER;
        return;
    }
    default: break;
    }
    finish(p, caret);
}

static void apply_to_lines(struct pass *p, char op, uint32_t count)
{
    uint32_t line = vim_line_of(p->text, caret_of(p)), lines = editor_text_line_count(p->text);
    uint32_t last = editor_folds_step(p->v->folds, line, (int64_t)count - 1, lines);
    apply_operator(p, op, whole_lines(p->v, p->text, line, last));
}

static struct vim_range selection_of(const struct pass *p)
{
    return (struct vim_range){wsap_cursor_start(*p->sel), wsap_cursor_end(*p->sel),
                              p->v->mode == WSAP_VIM_VISUAL_LINE};
}

static struct vim_range selected_lines(const struct pass *p)
{
    struct vim_range range = selection_of(p);
    range.linewise = true;
    return whole_lines(p->v, p->text, vim_line_of(p->text, range.start), last_line_of(p->text, range));
}

/* Leaves the caret where the last two lines meet. */
static void join_lines(struct pass *p, uint32_t line, uint32_t breaks, bool spaces)
{
    uint64_t caret = p->sel->head;
    for (uint32_t i = 0u; i < breaks && line + 1u < editor_text_line_count(p->text); ++i) {
        struct editor_line ln = vim_line(p->text, line), next = vim_line(p->text, line + 1u);
        uint64_t start = ln.start + ln.length, end = next.start, limit = next.start + next.length;
        while (spaces && end < limit && is_blank_byte(vim_byte(p->text, end))) end++;
        bool space = spaces && ln.length && end < limit && vim_byte(p->text, end) != ')' &&
                     !is_blank_byte(vim_byte(p->text, start - 1u));
        if (!editor_document_replace(p->doc, start, end - start, " ", space)) break;
        caret = start;
    }
    finish(p, caret);
}

static void add_blank_lines(struct pass *p, bool below)
{
    uint32_t count = take_count(p->v);
    struct editor_line ln = vim_line(p->text, vim_line_of(p->text, caret_of(p)));
    uint64_t caret = caret_of(p), at = below ? ln.start + ln.length : ln.start;
    const char *eol = editor_text_line_ending(p->text) == EDITOR_LINE_CRLF ? "\r\n" : "\n";
    size_t eol_len = strlen(eol);
    size_t length = count * eol_len;
    char *breaks = malloc(length + 1u);
    if (!breaks) return;
    for (uint32_t i = 0u; i < count; ++i) memcpy(breaks + i * eol_len, eol, eol_len);
    breaks[length] = '\0';
    bool ok = editor_document_insert(p->doc, at, breaks, length);
    free(breaks);
    finish(p, ok && !below ? caret + length : caret);
}

static void add_to_numbers(struct pass *p, int direction, bool growing)
{
    struct wsap_vim_state *v = p->v;
    int64_t delta = (int64_t)direction * take_count(v);
    struct vim_range number, range = {caret_of(p), 0u, false};
    char digits[80];
    uint64_t caret = range.start;
    if (wsap_vim_is_visual(v)) {
        range = selection_of(p);
        caret = range.start;
        uint32_t first = vim_line_of(p->text, range.start), last = last_line_of(p->text, range);
        /* Count the numbers first, because the edits go from the last line up. */
        uint32_t steps = 0u;
        for (uint32_t pass = 0u; pass < 2u; ++pass) {
            for (uint32_t i = last + 1u; i-- > first;) {
                uint64_t from = vim_line(p->text, i).start;
                if (from < range.start) from = range.start;
                if (!vim_add_to_number(p->text, from, pass && growing ? delta * steps : delta, &number,
                                       digits) || number.start >= range.end) continue;
                if (!pass) steps++;
                else {
                    editor_document_replace(p->doc, number.start, number.end - number.start, digits,
                                            strlen(digits));
                    steps--;
                }
            }
        }
    } else if (vim_add_to_number(p->text, range.start, delta, &number, digits) &&
               editor_document_replace(p->doc, number.start, number.end - number.start, digits,
                                       strlen(digits))) {
        caret = number.start + strlen(digits) - 1u;
    }
    finish(p, caret);
}

/* Replaces each character of a range, but no line breaks. */
static bool replace_characters(struct pass *p, struct vim_range range, uint32_t cp)
{
    char encoded[4];
    size_t width = vim_encode(cp, encoded), used = 0u;
    uint64_t length = range.end - range.start;
    char *bytes = width && length < SIZE_MAX / 4u ? malloc((size_t)length * width + 1u) : NULL;
    for (uint64_t at = range.start; bytes && at < range.end; at = vim_next(p->text, at, range.end)) {
        char c = (char)vim_byte(p->text, at);
        bool line_break = c == '\n' || (c == '\r' && vim_byte(p->text, at + 1u) == '\n');
        memcpy(bytes + used, line_break ? &c : encoded, line_break ? 1u : width);
        used += line_break ? 1u : width;
    }
    bool ok = bytes && editor_document_replace(p->doc, range.start, length, bytes, used);
    free(bytes);
    return ok;
}

/* r replaces count characters, or puts one line break in their place. */
static void replace_at_caret(struct pass *p, uint32_t cp)
{
    uint32_t count = take_count(p->v);
    uint64_t start = p->sel->head, end = start;
    struct editor_line ln = vim_line(p->text, vim_line_of(p->text, start));
    for (uint32_t i = 0u; i < count; ++i) {
        if (end >= ln.start + ln.length) return;
        end = vim_next(p->text, end, ln.start + ln.length);
    }
    if (cp == '\n') {
        const char *eol = editor_text_line_ending(p->text) == EDITOR_LINE_CRLF ? "\r\n" : "\n";
        if (editor_document_replace(p->doc, start, end - start, eol, strlen(eol)))
            set_caret(p->sel, start + strlen(eol));
    } else if (replace_characters(p, (struct vim_range){start, end, false}, cp)) {
        char encoded[4];
        set_caret(p->sel, start + (count - 1u) * vim_encode(cp, encoded));
    }
}

/* --- Surrounding delimiters --- */

/* An opening bracket asks for a space inside the pair. */
static bool delimiters(uint32_t cp, char open[3], char close[3])
{
    static const char NAMES[] = "b)B}r]a>";
    if (cp <= ' ' || cp > 0x7eu) return false;
    const char *name = strchr(NAMES, (int)cp);
    char typed = name && (name - NAMES) % 2 == 0 ? name[1] : (char)cp;
    char left = typed, right = typed;
    if (!ispunct((unsigned char)typed)) return false;
    editor_delimiter_pair(typed, &left, &right);
    bool space = left != right && typed == left;
    snprintf(open, 3u, space ? "%c " : "%c", left);
    snprintf(close, 3u, space ? " %c" : "%c", right);
    return true;
}

/* Finds the pair that a key names after ds or cs. */
static bool surrounding(const struct pass *p, uint32_t cp, struct vim_range *outer,
                        struct vim_range *inner)
{
    uint64_t caret = caret_of(p);
    uint32_t count = count_of(p->v);
    if (cp > 0x7eu) return false;
    char kind = cp == 'a' ? '<' : (char)cp;
    if (kind == 'q' || (kind == 'b' && p->v->any_delimiters))
        return vim_any_pair(p->text, caret, kind, true, outer) &&
               vim_any_pair(p->text, caret, kind, false, inner);
    if (!strchr("()b[]r{}B<>\"'`|t", kind) || !kind) return false;
    if (!vim_object(p->text, NULL, caret, kind, true, count, outer) ||
        !vim_object(p->text, NULL, caret, kind, false, count, inner)) return false;
    if (strchr("([{<", kind)) {
        while (inner->start < inner->end && is_blank_byte(vim_byte(p->text, inner->start)))
            inner->start++;
        while (inner->end > inner->start && is_blank_byte(vim_byte(p->text, inner->end - 1u)))
            inner->end--;
    }
    return true;
}

static void change_surround(struct pass *p, struct vim_range outer, struct vim_range inner,
                            const char *open, const char *close)
{
    const struct editor_replacement edits[] = {
        {outer.start, inner.start - outer.start, open, strlen(open)},
        {inner.end, outer.end - inner.end, close, strlen(close)},
    };
    editor_document_replace_many(p->doc, edits, 2u);
}

static void wrap_selection(struct pass *p, char open, char close)
{
    struct wsap_vim_state *v = p->v;
    struct wsap_cursor inner = *p->sel;
    bool forward = inner.head >= inner.anchor;
    if (v->mode == WSAP_VIM_VISUAL_LINE) {
        /* Linewise selections include the final line terminator. Keep that
         * terminator outside the pair, including when it is CRLF. */
        struct editor_line line = vim_line(p->text, last_line_of(p->text, selection_of(p)));
        *(forward ? &inner.head : &inner.anchor) = line.start + line.length;
    }
    if (!wsap_edit_wrap_selections(&inner, 1u, p->doc, open, close)) return;
    *p->sel = inner;
    reset_pending(v);
    if (wsap_vim_is_normal(v) || wsap_cursor_empty(inner)) {
        v->mode = WSAP_VIM_NORMAL;
        return;
    }
    v->mode = WSAP_VIM_VISUAL;
    selection_ends(p->text, &inner, &v->visual_anchor, &v->visual_head);
}

/* --- Search --- */

/* Scan candidate starts in bounded blocks so a nearby n/N match doesn't
 * require flattening a large document. Include both word boundaries. */
static bool search_range(const struct editor_text *text, const struct wsap_vim_state *v,
                         char *bytes, size_t len, uint64_t lo, uint64_t hi, bool fwd,
                         uint32_t *remaining, uint64_t *hit)
{
    size_t block = len > 8192u ? len : 8192u;
    while (lo < hi) {
        size_t n = hi - lo > block ? block : (size_t)(hi - lo);
        uint64_t base = fwd ? lo : hi - n;
        size_t prefix = (base > 0u);
        size_t got = (size_t)editor_text_copy(text, base - prefix, prefix + n + len, bytes);
        if (got < prefix + n + len - 1u) return false;
        for (size_t i = 0u; i < n; i++) {
            size_t at = prefix + (fwd ? i : n - 1u - i);
            if (bytes[at] != v->last_search[0]) continue;
            if (v->last_search_whole_word &&
                ((at && vim_is_word((unsigned char)bytes[at - 1u])) ||
                 (at + len < got && vim_is_word((unsigned char)bytes[at + len])))) continue;
            if (memcmp(bytes + at, v->last_search, len) != 0) continue;
            if (--*remaining == 0u) {
                *hit = base + at - prefix;
                return true;
            }
        }
        if (fwd) lo += n;
        else hi -= n;
    }
    return false;
}

static bool search_buffer_simple(const struct editor_text *text, const struct wsap_vim_state *v,
                                 uint64_t from, bool fwd, uint32_t count, uint64_t *hit)
{
    size_t len = v->last_search ? strlen(v->last_search) : 0u;
    uint64_t total = editor_text_length(text);
    if (!len || len > total) return false;
    uint64_t end = total - len + 1u;
    uint64_t split = from < end ? from + (fwd ? 1u : 0u) : end;
    char local[8192u + 128u];
    if (len > (SIZE_MAX - 1u) / 2u) return false;
    char *bytes = len < 128u ? local : malloc((len > 8192u ? len : 8192u) + len + 1u);
    if (!bytes) return false;
    uint32_t remaining = count;
    bool found = false;
    /* A large count needs at most one additional pass after wrapping. */
    for (int pass = 0; pass < 2; pass++) {
        found = search_range(text, v, bytes, len, fwd ? split : 0, fwd ? end : split,
                             fwd, &remaining, hit) ||
                search_range(text, v, bytes, len, fwd ? 0 : split, fwd ? split : end,
                             fwd, &remaining, hit);
        uint32_t matches = count - remaining;
        if (found || !matches) break;
        remaining = (remaining - 1u) % matches + 1u;
    }
    if (bytes != local) free(bytes);
    return found;
}

/* Finds the next occurrence of the word at the caret. A search from * also
 * becomes the last search. */
static bool find_word(struct pass *p, bool forward, bool whole_word, bool remember, uint32_t count,
                      uint64_t *hit)
{
    struct wsap_vim_state *v = p->v;
    const struct editor_text *text = p->text;
    uint64_t at = caret_of(p);
    struct editor_line ln = vim_line(text, vim_line_of(text, at));
    uint64_t limit = ln.start + ln.length;
    while (at < limit && vim_is_space(vim_byte(text, at))) at++;
    if (at >= limit) return false;
    uint64_t first = at;
    while (at < limit && !vim_is_word(vim_byte(text, at))) at++;
    if (at == limit) {
        at = first;
        whole_word = false;
    }
    struct vim_range word;
    if (!vim_object(text, NULL, at, 'w', false, 1u, &word) || word.end <= word.start) return false;
    char *pattern = vim_copy(text, word.start, word.end, NULL);
    if (!pattern) return false;
    char *last = v->last_search;
    bool last_whole = v->last_search_whole_word;
    v->last_search = pattern;
    v->last_search_whole_word = whole_word;
    bool found = search_buffer_simple(text, v, word.start, forward, count, hit);
    if (remember) {
        free(last);
        v->last_search_fwd = forward;
        p->all->res.action = WSAP_VIM_ACT_WORD_SEARCH;
        p->all->res.arg = forward ? 1u : (uint32_t)-1;
        p->all->res.text = pattern;
        p->all->res.collapse = wsap_vim_is_normal(v) && !v->pending_op;
    } else {
        free(pattern);
        v->last_search = last;
        v->last_search_whole_word = last_whole;
    }
    return found;
}

static uint64_t vertical(struct pass *p, uint64_t caret, int64_t delta)
{
    const struct editor_text *text = p->text;
    struct wsap_cursor *sel = p->sel;
    uint32_t line = vim_line_of(text, caret);
    if (!sel->has_preferred_col) {
        sel->preferred_col = wsap_visible_column(&p->v->gaps, text, caret);
        sel->has_preferred_col = true;
    }
    uint32_t target = editor_folds_step(p->v->folds, line, delta, editor_text_line_count(text));
    return wsap_offset_at_visible_column(&p->v->gaps, text, target, sel->preferred_col);
}

typedef uint64_t (*step_fn)(const struct editor_text *text, uint64_t off, bool option);

/* A motion passes over collapsed lines, and stays if there is no visible text
 * behind them. An operator takes the text as it is. */
static uint64_t step_visible(const struct pass *p, step_fn step, uint64_t at, bool option)
{
    uint64_t next = step(p->text, at, option), edge = next;
    while (!p->v->pending_op && editor_folds_leave(p->v->folds, p->text, next > at, &edge)) {
        next = step(p->text, edge, option);
        if (edge > at ? next <= edge : next >= edge) return at;
        edge = next;
    }
    return next;
}

/* w stops an operator at the end of a line, and cw keeps the blanks after the
 * word. */
static uint64_t word_forward(const struct pass *p, uint64_t at, bool big, uint32_t count)
{
    char op = p->v->pending_op;
    for (uint32_t i = 0u; i < count; ++i) {
        uint64_t next = step_visible(p, vim_word_forward, at, big);
        if (op && i + 1u == count) {
            struct editor_line ln = vim_line(p->text, vim_line_of(p->text, at));
            if (op == 'c' && !vim_is_space(vim_byte(p->text, at))) next = vim_run_end(p->text, at, big);
            if (next > ln.start + ln.length) next = ln.start + ln.length;
        }
        at = next;
    }
    return at;
}

/* Moves by characters across line breaks. */
static uint64_t wrapping(const struct editor_text *text, uint64_t at, bool forward)
{
    uint64_t next = forward ? vim_next(text, at, editor_text_length(text)) : vim_prev(text, at);
    struct editor_line ln = vim_line(text, vim_line_of(text, next));
    if (!ln.length || next < ln.start + ln.length) return next;
    return forward ? (ln.end > next ? ln.end : at) : vim_prev(text, ln.start + ln.length);
}

static uint64_t repeat(const struct pass *p, step_fn step, uint64_t at, bool option, uint32_t count)
{
    for (uint32_t i = 0u; i < count; ++i) {
        uint64_t next = step_visible(p, step, at, option);
        if (next == at) break;
        at = next;
    }
    return at;
}

/* Fills m for a key that is a motion on its own. Returns false for others. */
static bool plain_motion(struct pass *p, uint32_t cp, struct motion *m)
{
    struct wsap_vim_state *v = p->v;
    const struct editor_text *text = p->text;
    uint32_t count = count_of(v), lines = editor_text_line_count(text);
    uint64_t at = caret_of(p);
    uint32_t line = vim_line_of(text, at), target = line;
    struct editor_line ln = vim_line(text, line);
    uint64_t line_end = ln.start + ln.length;
    *m = (struct motion){.to = at, .found = true};
    switch (cp) {
    case 'h':
        while (count-- && m->to > ln.start) m->to = vim_prev(text, m->to);
        return true;
    case 'l':
        while (count-- && m->to < line_end) m->to = vim_next(text, m->to, line_end);
        return true;
    case ' ': m->to = repeat(p, wrapping, at, true, count); return true;
    case '\b': m->to = repeat(p, wrapping, at, false, count); return true;
    case 'j':
    case 'k':
        m->to = vertical(p, at, cp == 'j' ? (int64_t)count : -(int64_t)count);
        m->linewise = m->keep_column = true;
        return true;
    case 'w':
    case 'W': m->to = word_forward(p, at, cp == 'W', count); return true;
    case 'b':
    case 'B': m->to = repeat(p, vim_word_back, at, cp == 'B', count); return true;
    case 'e':
    case 'E':
        m->to = repeat(p, vim_word_end, at, cp == 'E', count);
        m->inclusive = true;
        return true;
    case '0': m->to = ln.start; return true;
    case '^': m->to = vim_first_non_blank(text, line); return true;
    case '$':
        ln = vim_line(text, editor_folds_step(v->folds, line, (int64_t)count - 1, lines));
        m->to = ln.start + ln.length;
        return true;
    case '|':
        m->to = ln.start;
        while (--count && m->to < line_end) m->to = vim_next(text, m->to, line_end);
        return true;
    case '%':
        m->jump = true;
        if (has_count(v)) {
            target = (uint32_t)(((uint64_t)(count < 100u ? count : 100u) * lines + 99u) / 100u) - 1u;
            break;
        }
        m->inclusive = true;
        m->found = vim_match_bracket(text, at, &m->to);
        return true;
    case '{':
    case '}': m->to = repeat(p, vim_paragraph, at, cp == '}', count); return true;
    case '(':
    case ')': m->to = repeat(p, vim_sentence, at, cp == ')', count); return true;
    case ';':
    case ',': {
        bool forward = (cp == ';') == v->last_find_fwd;
        uint64_t from = at;
        /* After t, the caret is already next to a match. */
        if (v->last_find_till) from = forward ? vim_next(text, at, line_end) : vim_prev(text, at);
        m->inclusive = forward;
        m->found = v->last_find_char &&
                   vim_find_char(text, from, v->last_find_char, forward, v->last_find_till, count, &m->to);
        return true;
    }
    case 'n':
    case 'N':
        m->found = search_buffer_simple(text, v, at, (cp == 'n') == v->last_search_fwd, count, &m->to);
        if (m->found && wsap_vim_is_normal(v) && !v->pending_op) {
            p->all->res.action = WSAP_VIM_ACT_REPEAT_SEARCH;
            p->all->res.collapse = true;
        }
        return true;
    case '*':
    case '#': m->found = find_word(p, cp == '*', true, true, count, &m->to); return true;
    case 'G':
        target = has_count(v) ? count - 1u : editor_folds_first_line(v->folds, lines - 1u);
        m->jump = true;
        break;
    case 'H':
    case 'M':
    case 'L': {
        uint32_t first = editor_folds_row(v->folds, v->view_first);
        uint32_t last = editor_folds_row(v->folds, v->view_last < lines ? v->view_last : lines - 1u);
        if (first > last) first = last;
        target = cp == 'H' ? first + count - 1u : cp == 'M' ? first + (last - first) / 2u
                           : last - (count - 1u < last ? count - 1u : last);
        if (target < first) target = first;
        target = editor_folds_line_at(v->folds, target > last ? last : target);
        m->jump = true;
        break;
    }
    case '+':
    case '\n': target = editor_folds_step(v->folds, line, count, lines); break;
    case '_': target = editor_folds_step(v->folds, line, (int64_t)count - 1, lines); break;
    case '-': target = editor_folds_step(v->folds, line, -(int64_t)count, lines); break;
    default: return false;
    }
    m->to = vim_first_non_blank(text, target < lines ? target : lines - 1u);
    m->linewise = true;
    return true;
}

static bool g_motion(struct pass *p, uint32_t cp, struct motion *m)
{
    const struct editor_text *text = p->text;
    uint32_t count = count_of(p->v), lines = editor_text_line_count(text);
    uint64_t at = caret_of(p);
    uint32_t line = vim_line_of(text, at);
    struct editor_line ln = vim_line(text, line);
    *m = (struct motion){.to = at, .found = true};
    switch (cp) {
    case 'g':
        m->to = vim_first_non_blank(text, count - 1u < lines ? count - 1u : lines - 1u);
        m->linewise = m->jump = true;
        return true;
    case 'e':
    case 'E':
        m->to = repeat(p, vim_word_end_back, at, cp == 'E', count);
        m->inclusive = true;
        return true;
    case '_': {
        ln = vim_line(text, editor_folds_step(p->v->folds, line, (int64_t)count - 1, lines));
        uint64_t end = ln.start + ln.length;
        while (end > ln.start && vim_is_space(vim_byte(text, end - 1u))) end--;
        m->to = end > ln.start ? vim_prev(text, end) : ln.start;
        m->inclusive = end > ln.start;
        return true;
    }
    case 'M':
        m->to = ln.start + ln.length * (has_count(p->v) && count < 100u ? count : 50u) / 100u;
        while (m->to > ln.start && (vim_byte(text, m->to) & 0xC0u) == 0x80u) m->to--;
        return true;
    case '*':
    case '#': m->found = find_word(p, cp == '*', false, true, count, &m->to); return true;
    case 'j':
    case 'k':
    case '0':
    case '^':
    case '$': return plain_motion(p, cp, m);
    default: return false;
    }
}

static bool step_bracket(struct pass *p, bool forward, uint32_t cp, uint64_t *at)
{
    const struct editor_text *text = p->text;
    struct wsap_syntax *syntax = p->v->syntax;
    uint32_t line;
    switch (cp) {
    case 'm':
    case 'M': return vim_symbol(text, syntax, *at, VIM_SYMBOL_FUNCTION, forward, cp == 'M', at);
    case '[':
    case ']':
        return vim_symbol(text, syntax, *at, VIM_SYMBOL_SECTION, forward, (cp == ']') != forward, at);
    case '*':
    case '/': return vim_comment(text, syntax, *at, forward, at);
    case '-':
    case '+':
    case '=':
        if (!vim_indent_line(text, vim_line_of(text, *at), forward, cp == '-' ? -1 : cp == '+', &line))
            return false;
        *at = vim_first_non_blank(text, line);
        return true;
    default: return false;
    }
}

/* Motions after ] and [. */
static bool bracket_motion(struct pass *p, bool forward, uint32_t cp, struct motion *m)
{
    uint32_t count = count_of(p->v);
    uint64_t at = caret_of(p);
    *m = (struct motion){.to = at};
    if (cp == (forward ? '}' : '{') || cp == (forward ? ')' : '(')) {
        m->found = vim_unmatched(p->text, at, (char)cp, count, &m->to);
        m->jump = true;
        return true;
    }
    if (cp == 'r') {
        m->found = find_word(p, forward, true, false, count, &m->to);
        m->jump = true;
        return true;
    }
    if (!cp || cp > 0x7eu || !strchr("mM[]*/-+=", (int)cp)) return false;
    for (uint32_t i = 0u; i < count && step_bracket(p, forward, cp, &m->to); ++i) m->found = true;
    m->linewise = !strchr("-+=", (int)cp);
    m->jump = m->linewise;
    return true;
}

static void apply_motion(struct pass *p, struct motion m)
{
    struct wsap_vim_state *v = p->v;
    const struct editor_text *text = p->text;
    if (!m.found) {
        reset_pending(v);
        return;
    }
    if (!v->pending_op) {
        v->pending_count = v->op_count = 0u;
        if (wsap_vim_is_visual(v)) {
            set_visual_head(p, m.to, m.keep_column);
            return;
        }
        p->sel->anchor = p->sel->head = wsap_vim_normal_offset(text, m.to);
        if (!m.keep_column) p->sel->has_preferred_col = false;
        if (m.jump) p->all->res.action = WSAP_VIM_ACT_JUMP;
        return;
    }
    uint64_t from = caret_of(p);
    struct vim_range range = {from < m.to ? from : m.to, from < m.to ? m.to : from, false};
    uint32_t first = vim_line_of(text, range.start), last = vim_line_of(text, range.end);
    if (m.linewise) {
        range = whole_lines(v, text, first, last);
    } else if (m.inclusive) {
        range.end = vim_next(text, range.end, editor_text_length(text));
    } else if (last > first && range.end == vim_line(text, last).start) {
        /* A motion to the start of a line does not touch that line. It takes
         * whole lines if it also starts at the first character of one. */
        struct editor_line ln = vim_line(text, last - 1u);
        bool whole = range.start <= vim_first_non_blank(text, first);
        range.end = ln.start + ln.length;
        if (whole) range = whole_lines(v, text, first, last - 1u);
    }
    apply_operator(p, v->pending_op, range);
}

/* --- Text objects --- */

static bool find_object(struct pass *p, uint64_t at, char kind, bool around, uint32_t count,
                        struct vim_range *out)
{
    if (kind == 'q' || (kind == 'b' && p->v->any_delimiters))
        return vim_any_pair(p->text, at, kind, around, out);
    return vim_object(p->text, p->v->syntax, at, kind, around, count, out);
}

static void select_range(struct pass *p, struct vim_range range)
{
    struct wsap_vim_state *v = p->v;
    if (range.end <= range.start) return;
    v->mode = range.linewise ? WSAP_VIM_VISUAL_LINE : WSAP_VIM_VISUAL;
    struct wsap_cursor sel = {.anchor = range.start, .head = range.end};
    selection_ends(p->text, &sel, &v->visual_anchor, &v->visual_head);
    set_visual_head(p, v->visual_head, false);
    if (!range.linewise) p->sel->head = range.end;
}

static void apply_object(struct pass *p, char kind, bool around)
{
    struct wsap_vim_state *v = p->v;
    uint32_t count = count_of(v);
    struct vim_range range, selected = selection_of(p);
    if (v->pending_op) {
        if (find_object(p, caret_of(p), kind, around, count, &range))
            apply_operator(p, v->pending_op, range);
        else reset_pending(v);
        return;
    }
    bool extends = v->visual_head > v->visual_anchor && strchr("wWsp", kind);
    uint64_t at = extends ? selected.end : v->visual_head;
    bool found = find_object(p, at, kind, around, count, &range);
    /* The object that is already selected gives way to the one around it. */
    if (found && !extends && v->visual_head != v->visual_anchor && range.start == selected.start &&
        range.end == selected.end)
        (void)find_object(p, at, kind, around, count + 1u, &range);
    if (found && extends) range.start = selected.start;
    if (found) select_range(p, range);
    reset_pending(v);
}

/* gn and gN work on the match at the caret, or the next one. */
static void apply_match(struct pass *p, bool forward)
{
    struct wsap_vim_state *v = p->v;
    size_t length = v->last_search ? strlen(v->last_search) : 0u;
    uint64_t at = caret_of(p), hit;
    bool found = length && search_buffer_simple(p->text, v, at + 1u, false, 1u, &hit) && hit <= at &&
                 hit + length > at && !wsap_vim_is_visual(v);
    if (!found) found = length && search_buffer_simple(p->text, v, at, forward, 1u, &hit);
    if (!found) {
        reset_pending(v);
        return;
    }
    struct vim_range range = {hit, hit + length, false};
    if (v->pending_op) {
        apply_operator(p, v->pending_op, range);
        return;
    }
    if (wsap_vim_is_visual(v)) set_visual_head(p, forward ? vim_prev(p->text, range.end) : hit, false);
    else select_range(p, range);
    reset_pending(v);
}

/* --- Commands --- */

static bool names_contain(const char *names, const char *name)
{
    size_t length = strlen(name);
    for (const char *at = names; length && (at = strstr(at, name)); at += length)
        if ((at == names || at[-1] == ' ') && (at[length] == ' ' || !at[length])) return true;
    return false;
}

static void run_ex_command(struct pass *p, const char *name)
{
    struct wsap_vim_result *res = &p->all->res;
    uint32_t lines = editor_text_line_count(p->text);
    char *end = NULL;
    unsigned long number = isdigit((unsigned char)*name) ? strtoul(name, &end, 10) : 0ul;
    if (!strcmp(name, "$")) number = lines;
    if (number && (!end || !*end)) {
        uint32_t line = number < lines ? (uint32_t)number : lines;
        set_caret(p->sel, vim_first_non_blank(p->text, line - 1u));
        res->action = WSAP_VIM_ACT_GOTO_LINE;
        res->arg = number > UINT32_MAX ? UINT32_MAX : (uint32_t)number;
        res->collapse = true;
        return;
    }
    for (size_t i = 0u; i < sizeof(EX_COMMANDS) / sizeof(*EX_COMMANDS); ++i) {
        if (!names_contain(EX_COMMANDS[i].names, name)) continue;
        res->action = EX_COMMANDS[i].kind;
        res->text = EX_COMMANDS[i].action;
        res->arg = 1u;
        return;
    }
    if (!*name) return;
    res->action = WSAP_VIM_ACT_UNKNOWN;
    res->text = name;
}

static void run_command_line(struct pass *p)
{
    struct wsap_vim_state *v = p->v;
    char lead = v->cmd_buf[0];
    const char *arg = v->cmd_buf + (lead ? 1 : 0);
    while (lead == ':' && (*arg == ' ' || *arg == '\t')) arg++;
    if (lead == ':') {
        run_ex_command(p, arg);
    } else if (lead) {
        char *pattern = *arg ? strdup(arg) : NULL;
        if (pattern) {
            free(v->last_search);
            v->last_search = pattern;
            v->last_search_whole_word = false;
        }
        v->last_search_fwd = lead == '/';
        p->all->res.action = WSAP_VIM_ACT_SEARCH;
        p->all->res.arg = lead == '/' ? 1u : (uint32_t)-1;
        p->all->res.text = v->last_search;
        p->all->res.collapse = true;
        uint64_t hit;
        if (search_buffer_simple(p->text, v, p->sel->head, lead == '/', 1u, &hit)) set_caret(p->sel, hit);
    }
    /* The result can still point at the command, so only cut it short. */
    v->mode = WSAP_VIM_NORMAL;
    v->cmd_len = 0u;
    reset_pending(v);
}

static void command_line_key(struct pass *p, const struct wsap_vim_key *key)
{
    struct wsap_vim_state *v = p->v;
    if (key->special == WSAP_VIM_KEY_ESC || (key->special == WSAP_VIM_KEY_BACKSPACE && v->cmd_len <= 1u)) {
        v->mode = WSAP_VIM_NORMAL;
        v->cmd_len = 0u;
        reset_pending(v);
    } else if (key->special == WSAP_VIM_KEY_BACKSPACE) {
        do v->cmd_len--;
        while (v->cmd_len > 1u && ((unsigned char)v->cmd_buf[v->cmd_len] & 0xC0u) == 0x80u);
        v->cmd_buf[v->cmd_len] = '\0';
    } else if (key->special == WSAP_VIM_KEY_ENTER) {
        run_command_line(p);
    } else if (key->cp >= 0x20u && !key->ctrl) {
        char bytes[4];
        size_t length = vim_encode(key->cp, bytes);
        if (length && v->cmd_len + length < sizeof(v->cmd_buf)) {
            memcpy(v->cmd_buf + v->cmd_len, bytes, length);
            v->cmd_len += length;
            v->cmd_buf[v->cmd_len] = '\0';
        }
    }
}

const char *wsap_vim_command_name(size_t index)
{
    size_t keys = sizeof(COMMANDS) / sizeof(*COMMANDS);
    if (index < keys) return COMMANDS[index].action;
    index -= keys;
    for (size_t i = 0u; i < sizeof(EX_COMMANDS) / sizeof(*EX_COMMANDS); ++i)
        if (EX_COMMANDS[i].action && !index--) return EX_COMMANDS[i].action;
    return NULL;
}

/* Asks the host for the action of a key. Returns false if it has none. */
static bool request_command(struct pass *p, char prefix, uint32_t cp)
{
    for (size_t i = 0u; i < sizeof(COMMANDS) / sizeof(*COMMANDS); ++i) {
        const struct command *command = &COMMANDS[i];
        if (command->prefix != prefix || (unsigned char)command->key != cp) continue;
        p->all->res.action = WSAP_VIM_ACT_COMMAND;
        p->all->res.text = command->action;
        p->all->res.args = command->args;
        p->all->res.arg = command->repeats ? count_of(p->v) : 1u;
        reset_pending(p->v);
        return true;
    }
    return false;
}

/* Returns the number of visible lines in the view. */
static int32_t page_of(const struct wsap_vim_state *v)
{
    uint32_t first = editor_folds_row(v->folds, v->view_first), last = editor_folds_row(v->folds, v->view_last);
    if (last < first) return 1;
    uint32_t span = last - first;
    return span < (uint32_t)INT32_MAX ? (int32_t)span + 1 : INT32_MAX;
}

static void scroll(struct pass *p, int32_t lines, bool whole_view)
{
    struct wsap_vim_state *v = p->v;
    /* All of these count visible lines. */
    uint32_t total = editor_folds_row(v->folds, editor_text_line_count(p->text));
    uint32_t first = editor_folds_row(v->folds, v->view_first), page = (uint32_t)page_of(v);
    int64_t last_top = total > page ? total - page : 0u, top = (int64_t)first + lines;
    top = top < 0 ? 0 : top > last_top ? last_top : top;
    uint64_t caret = caret_of(p);
    int64_t line = editor_folds_row(v->folds, vim_line_of(p->text, caret)), target = line + lines;
    if (!whole_view) {
        /* The caret stays unless its line leaves the view. */
        target = line < top ? top : line > top + page - 1 ? top + page - 1 : line;
    }
    p->all->res.action = WSAP_VIM_ACT_SCROLL;
    p->all->res.delta = (int32_t)(top - first);
    if (target != line) {
        uint64_t to = vertical(p, caret, target - line);
        apply_motion(p, (struct motion){.to = to, .found = true, .keep_column = true});
    }
    reset_pending(v);
}

/* --- Keys --- */

static bool is_find(uint32_t cp)
{
    return cp == 'f' || cp == 'F' || cp == 't' || cp == 'T';
}

static void start_command_line(struct wsap_vim_state *v, char lead)
{
    reset_pending(v);
    v->mode = WSAP_VIM_COMMAND;
    v->cmd_buf[0] = lead;
    v->cmd_buf[1] = '\0';
    v->cmd_len = 1u;
}

static void start_visual(struct pass *p, enum wsap_vim_mode mode)
{
    uint64_t caret = caret_of(p);
    p->v->mode = mode;
    p->v->visual_anchor = caret;
    set_visual_head(p, caret, false);
    reset_pending(p->v);
}

static void restore_visual(struct pass *p)
{
    struct wsap_vim_state *v = p->v;
    uint64_t total = editor_text_length(p->text);
    uint64_t anchor = v->mark_offsets[WSAP_VIM_MARK_VISUAL_ANCHOR];
    uint64_t head = v->mark_offsets[WSAP_VIM_MARK_VISUAL_HEAD];
    reset_pending(v);
    if (v->last_visual == WSAP_VIM_NORMAL || anchor > total || head > total) return;
    v->mode = v->last_visual;
    v->visual_anchor = anchor;
    set_visual_head(p, head, false);
}

/* g; goes to older changes, and g, to newer ones. */
static void visit_change(struct pass *p, bool older)
{
    struct wsap_vim_state *v = p->v;
    uint32_t count = take_count(v);
    reset_pending(v);
    if (!v->change_count) return;
    size_t at = v->change_at, last = v->change_count - 1u;
    if (older) at = at > count ? at - count : 0u;
    else at = count < last - (at < last ? at : last) ? at + count : last;
    v->change_at = at;
    uint64_t to = v->mark_offsets[WSAP_VIM_MARK_CHANGES + at];
    apply_motion(p, (struct motion){.to = to, .found = true, .jump = true});
}

/* Handles the operators and edits after g. Returns false for other keys. */
static bool g_edit(struct pass *p, uint32_t cp)
{
    struct wsap_vim_state *v = p->v;
    bool visual = wsap_vim_is_visual(v);
    char op = cp == 'u' || cp == 'U' || cp == '~' || cp == 'R' || cp == 'q' ? (char)cp
            : cp == 'w' ? OP_REWRAP : cp == 'c' ? OP_COMMENT : cp == 'b' ? OP_BLOCK_COMMENT : 0;
    if (v->pending_op) {
        if (op == v->pending_op && op != OP_COMMENT) {
            apply_to_lines(p, op, count_of(v));
        } else if (cp == 'c') {
            apply_object(p, 'C', true);
        } else if (cp == 'n' || cp == 'N') {
            apply_match(p, cp == 'n');
        } else {
            reset_pending(v);
        }
        return true;
    }
    if (op) {
        if (visual) apply_operator(p, op, selection_of(p));
        else start_operator(v, op);
        return true;
    }
    switch (cp) {
    case 'r': v->pending_argument = ARG_GR; return true;
    case 'n':
    case 'N': apply_match(p, cp == 'n'); return true;
    case 'v': restore_visual(p); return true;
    case ';':
    case ',': visit_change(p, cp == ';'); return true;
    case 'J': {
        uint32_t count = take_count(v), line = vim_line_of(p->text, caret_of(p));
        if (visual) {
            struct vim_range range = selected_lines(p);
            line = vim_line_of(p->text, range.start);
            count = last_line_of(p->text, range) - line + 1u;
        }
        join_lines(p, line, count > 2u ? count - 1u : 1u, false);
        return true;
    }
    case 'i': {
        uint64_t last = v->mark_offsets[WSAP_VIM_MARK_LAST_INSERT], total = editor_text_length(p->text);
        start_insert(p, !v->has_last_insert ? caret_of(p) : last < total ? last : total);
        return true;
    }
    case 'I':
    case 'A':
        if (!visual) return false;
        start_insert(p, p->sel->head);
        p->all->res.action = cp == 'I' ? WSAP_VIM_ACT_INSERT_LINE_STARTS : WSAP_VIM_ACT_INSERT_LINE_ENDS;
        return true;
    case 't':
        if (!has_count(v)) return false;
        p->all->res.action = WSAP_VIM_ACT_TAB;
        p->all->res.arg = take_count(v);
        reset_pending(v);
        return true;
    case 'x':
    case 'f':
        p->all->res.action = cp == 'x' ? WSAP_VIM_ACT_OPEN_URL : WSAP_VIM_ACT_OPEN_FILE;
        reset_pending(v);
        return true;
    default: return false;
    }
}

static void z_command(struct pass *p, uint32_t cp)
{
    struct wsap_vim_state *v = p->v;
    struct wsap_vim_result *res = &p->all->res;
    if (request_command(p, 'z', cp)) return;
    switch (cp) {
    case 'h':
    case 'l':
    case 'H':
    case 'L':
        res->action = WSAP_VIM_ACT_SCROLL_COLUMNS;
        res->arg = cp == 'H' || cp == 'L';
        res->delta = (int32_t)count_of(v) * (cp == 'h' || cp == 'H' ? -1 : 1);
        break;
    case 't':
    case 'z':
    case 'b':
    case '\n':
    case '.':
    case '-':
        res->action = WSAP_VIM_ACT_SCROLL_CARET;
        res->arg = cp == 't' || cp == '\n' ? 0u : cp == 'z' || cp == '.' ? 1u : 2u;
        if (cp == '\n' || cp == '.' || cp == '-') {
            uint64_t to = vim_first_non_blank(p->text, vim_line_of(p->text, caret_of(p)));
            apply_motion(p, (struct motion){.to = to, .found = true});
        }
        break;
    default: break;
    }
    reset_pending(v);
}

/* Handles the key that a prefix, a find, a replacement, or an object waits
 * for. */
static void argument_key(struct pass *p, uint32_t cp)
{
    struct wsap_vim_state *v = p->v;
    struct motion m;
    char key = v->pending_argument;
    v->pending_argument = 0;
    switch (key) {
    case 'g':
        if (g_motion(p, cp, &m)) apply_motion(p, m);
        else if (!g_edit(p, cp) && !request_command(p, 'g', cp)) reset_pending(v);
        return;
    case ARG_GR:
        if (!request_command(p, ARG_GR, cp)) reset_pending(v);
        return;
    case '[':
    case ']':
        if (bracket_motion(p, key == ']', cp, &m)) apply_motion(p, m);
        else if (v->pending_op) reset_pending(v);
        else if (cp == ' ') add_blank_lines(p, key == ']');
        else if (!request_command(p, key, cp)) reset_pending(v);
        return;
    case 'z': z_command(p, cp); return;
    case 'Z':
        if (cp == 'Z') p->all->res.action = WSAP_VIM_ACT_WRITE_QUIT;
        if (cp == 'Q') p->all->res.action = WSAP_VIM_ACT_FORCE_QUIT;
        break;
    case 'r':
        if (wsap_vim_is_visual(v)) {
            struct vim_range range = selection_of(p);
            if (cp != '\n' && replace_characters(p, range, cp)) finish(p, range.start);
        } else {
            replace_at_caret(p, cp);
        }
        break;
    case 'f':
    case 'F':
    case 't':
    case 'T':
        v->last_find_char = cp <= 0x7fu && cp != '\n' ? (char)cp : 0;
        v->last_find_fwd = key == 'f' || key == 't';
        v->last_find_till = key == 't' || key == 'T';
        m = (struct motion){.to = caret_of(p), .inclusive = v->last_find_fwd};
        m.found = v->last_find_char &&
                  vim_find_char(p->text, m.to, v->last_find_char, v->last_find_fwd, v->last_find_till,
                                count_of(v), &m.to);
        apply_motion(p, m);
        return;
    case 's': {
        struct vim_range outer, inner;
        if (!surrounding(p, cp, &outer, &inner)) break;
        if (v->pending_op == 'c') {
            v->surround = (char)cp;
            v->pending_argument = ARG_DELIMITER;
            return;
        }
        change_surround(p, outer, inner, "", "");
        finish(p, moved_caret(p));
        return;
    }
    case ARG_DELIMITER: {
        struct vim_range outer, inner;
        char open[3], close[3];
        bool known = delimiters(cp, open, close);
        if (v->pending_op == OP_SURROUND) {
            outer = inner = selection_of(p);
            if (known) change_surround(p, outer, inner, open, close);
            finish(p, outer.start);
        } else if (known && surrounding(p, (unsigned char)v->surround, &outer, &inner)) {
            change_surround(p, outer, inner, open, close);
            finish(p, moved_caret(p));
        }
        break;
    }
    case 'i':
    case 'a':
        if (cp > ' ' && cp < 0x7fu) {
            apply_object(p, (char)cp, key == 'a');
            return;
        }
        break;
    default: break;
    }
    reset_pending(v);
}

static void operator_key(struct pass *p, uint32_t cp)
{
    struct wsap_vim_state *v = p->v;
    char op = v->pending_op;
    struct motion m;
    bool lines = cp == (unsigned char)op;
    if (op == OP_COMMENT || op == OP_BLOCK_COMMENT) lines = cp == 'c';
    if (op == OP_REWRAP) lines = cp == 'q' || cp == 'w';
    if (op == OP_REPLACE) lines = cp == 'r' || cp == 'R';
    if (op == OP_SURROUND) lines = cp == 's';
    if (op == OP_EXCHANGE) lines = cp == 'x';
    if (lines) {
        apply_to_lines(p, op, count_of(v));
        return;
    }
    if (op == 'c' && cp == 'x') {
        v->pending_op = OP_EXCHANGE;
        return;
    }
    if (op == 'y' && cp == 's') {
        v->pending_op = OP_SURROUND;
        return;
    }
    if (op == OP_EXCHANGE && cp == 'c') {
        v->exchange = false;
        reset_pending(v);
        return;
    }
    if ((op == 'c' || op == 'd') && cp == 's') {
        v->pending_argument = 's';
        return;
    }
    if (op == 'd' && cp && cp < 0x7fu && strchr("oOpuU", (int)cp)) {
        p->all->res.action = WSAP_VIM_ACT_HUNK;
        p->all->res.arg = cp;
        reset_pending(v);
        return;
    }
    if (op == 'c' && request_command(p, 'c', cp)) return;
    if (cp == 'g' || cp == 'i' || cp == 'a' || cp == '[' || cp == ']' || is_find(cp)) {
        v->pending_argument = (char)cp;
        return;
    }
    if (plain_motion(p, cp, &m)) apply_motion(p, m);
    else reset_pending(v);
}

/* Returns false for keys shared with Normal mode, such as motions and g. */
static bool visual_key(struct pass *p, uint32_t cp)
{
    struct wsap_vim_state *v = p->v;
    struct vim_range range = selection_of(p);
    bool linewise = v->mode == WSAP_VIM_VISUAL_LINE;
    switch (cp) {
    case 'p':
    case 'P': put_register(p, cp == 'p'); return true;
    case 'd':
    case 'x': apply_operator(p, 'd', range); return true;
    case 'X':
    case 'D': apply_operator(p, 'd', selected_lines(p)); return true;
    case 'c':
    case 's': apply_operator(p, 'c', range); return true;
    case 'C':
    case 'S':
    case 'R': apply_operator(p, 'c', selected_lines(p)); return true;
    case 'y': apply_operator(p, 'y', range); return true;
    case 'Y': apply_operator(p, 'y', selected_lines(p)); return true;
    case '>':
    case '<':
    case OP_LOWER:
    case OP_UPPER:
    case OP_SWAP_CASE: apply_operator(p, (char)cp, range); return true;
    case 'J': {
        range = selected_lines(p);
        uint32_t line = vim_line_of(p->text, range.start), breaks = last_line_of(p->text, range) - line;
        join_lines(p, line, breaks ? breaks : 1u, true);
        return true;
    }
    case 'I':
        start_insert(p, linewise ? vim_first_non_blank(p->text, vim_line_of(p->text, range.start))
                                 : range.start);
        return true;
    case 'A':
        if (linewise) {
            struct editor_line last = vim_line(p->text, last_line_of(p->text, range));
            range.end = last.start + last.length;
        }
        start_insert(p, range.end);
        return true;
    case 'r':
    case 'i':
    case 'a': v->pending_argument = (char)cp; return true;
    case 'o':
    case 'O': {
        uint64_t anchor = v->visual_anchor;
        v->visual_anchor = v->visual_head;
        set_visual_head(p, anchor, false);
        return true;
    }
    case 'v':
    case 'V':
        if (linewise == (cp == 'V')) {
            finish(p, v->visual_head);
        } else {
            v->mode = cp == 'V' ? WSAP_VIM_VISUAL_LINE : WSAP_VIM_VISUAL;
            set_visual_head(p, v->visual_head, false);
            reset_pending(v);
        }
        return true;
    default: return false;
    }
}

static void open_line(struct pass *p, bool below)
{
    uint64_t caret = p->sel->head;
    uint32_t line = vim_line_of(p->text, caret), last = editor_folds_last_line(p->v->folds, line);
    if (below && last > line) caret = vim_line(p->text, last).start;
    struct wsap_cursor item = {.anchor = caret, .head = caret};
    struct wsap_cursors one = {.items = &item, .count = 1u, .capacity = 1u};
    wsap_edit_newline(&one, p->doc, p->v->language, below ? WSAP_NEWLINE_BELOW : WSAP_NEWLINE_ABOVE);
    p->v->pending_count = p->v->op_count = 0u;
    start_insert(p, item.head);
}

static void travel_history(struct pass *p, bool undo)
{
    uint32_t count = take_count(p->v);
    struct editor_edit_range range;
    uint64_t caret = p->sel->head;
    while (count-- && (undo ? editor_document_undo : editor_document_redo)(p->doc, &range))
        caret = range.offset;
    finish(p, caret);
    p->all->res.action = undo ? WSAP_VIM_ACT_UNDO : WSAP_VIM_ACT_REDO;
    p->all->res.collapse = true;
}

static void edit_key(struct pass *p, uint32_t cp)
{
    struct wsap_vim_state *v = p->v;
    const struct editor_text *text = p->text;
    uint64_t caret = p->sel->head;
    uint32_t line = vim_line_of(text, caret);
    struct editor_line ln = vim_line(text, line);
    uint64_t line_end = ln.start + ln.length;
    if (request_command(p, 0, cp)) return;
    switch (cp) {
    case 'g':
    case 'z':
    case 'Z':
    case '[':
    case ']':
    case 'f':
    case 'F':
    case 't':
    case 'T':
    case 'r': v->pending_argument = (char)cp; return;
    case 'd':
    case 'c':
    case 'y':
    case '>':
    case '<': start_operator(v, (char)cp); return;
    case 'Y': apply_to_lines(p, 'y', take_count(v)); return;
    case 'S': apply_to_lines(p, 'c', take_count(v)); return;
    case 'D':
    case 'C':
        apply_operator(p, cp == 'D' ? 'd' : 'c', (struct vim_range){caret, line_end, false});
        return;
    case 'x':
    case 's':
    case 'X':
    case '~': {
        struct vim_range range = {caret, caret, false};
        for (uint32_t count = take_count(v); count; --count) {
            if (cp == 'X' && range.start > ln.start) range.start = vim_prev(text, range.start);
            if (cp != 'X' && range.end < line_end) range.end = vim_next(text, range.end, line_end);
        }
        if (cp == '~') {
            uint64_t length = editor_text_length(text);
            change_case(p, range, OP_SWAP_CASE);
            finish(p, range.end + editor_text_length(text) - length);
        } else if (cp == 's' || range.end > range.start) {
            apply_operator(p, cp == 's' ? 'c' : 'd', range);
        } else {
            reset_pending(v);
        }
        return;
    }
    case 'J': {
        uint32_t count = take_count(v);
        join_lines(p, line, count > 2u ? count - 1u : 1u, true);
        return;
    }
    case 'p':
    case 'P': put_register(p, cp == 'p'); return;
    case 'u': travel_history(p, true); return;
    case 'i':
        /* A selection stays, so that typing replaces or wraps it. */
        v->mode = WSAP_VIM_INSERT;
        v->insert_count = take_count(v);
        reset_pending(v);
        return;
    case 'a': start_insert(p, ln.length ? vim_next(text, caret, line_end) : caret); return;
    case 'I': start_insert(p, vim_first_non_blank(text, line)); return;
    case 'A': start_insert(p, line_end); return;
    case 'o':
    case 'O': open_line(p, cp == 'o'); return;
    case 'v': start_visual(p, WSAP_VIM_VISUAL); return;
    case 'V': start_visual(p, WSAP_VIM_VISUAL_LINE); return;
    case ':':
    case '/':
    case '?': start_command_line(v, (char)cp); return;
    default: reset_pending(v); return;
    }
}

static void control_key(struct pass *p, uint32_t cp)
{
    struct wsap_vim_state *v = p->v;
    int32_t page = page_of(v);
    int32_t count = (int32_t)count_of(v), half = page > 1 ? page / 2 : 1;
    bool growing = v->pending_argument == 'g' && wsap_vim_is_visual(v);
    if (cp != 'a' && cp != 'x') v->pending_op = v->pending_argument = 0;
    switch (cp) {
    case 'r': travel_history(p, false); return;
    case 'a':
    case 'x': add_to_numbers(p, cp == 'a' ? 1 : -1, growing); return;
    case 'd':
    case 'u':
        if (has_count(v)) half = count;
        scroll(p, cp == 'd' ? half : -half, true);
        return;
    case 'f':
    case 'b':
        page = (page > 3 ? page - 2 : 1) * count;
        scroll(p, cp == 'f' ? page : -page, true);
        return;
    case 'e':
    case 'y': scroll(p, cp == 'e' ? count : -count, false); return;
    default: p->all->res.consumed = false; return;
    }
}

static void escape(struct pass *p)
{
    struct wsap_vim_state *v = p->v;
    if (wsap_vim_is_normal(v) && !v->pending_op && !v->pending_argument && !has_count(v)) {
        if (p->all->count > 1u) p->all->res.collapse = true;
        else p->all->res.action = WSAP_VIM_ACT_ESCAPE;
    }
    finish(p, v->pending_argument == ARG_DELIMITER ? wsap_cursor_start(*p->sel) : caret_of(p));
}

static void key_pass(struct pass *p, const void *arg)
{
    const struct wsap_vim_key *key = arg;
    struct wsap_vim_state *v = p->v;
    uint32_t cp = key->special == WSAP_VIM_KEY_ENTER ? '\n'
                : key->special == WSAP_VIM_KEY_BACKSPACE ? '\b' : key->cp;
    char open, close;
    struct motion m;
    if (v->mode == WSAP_VIM_COMMAND) {
        command_line_key(p, key);
    } else if (key->special == WSAP_VIM_KEY_ESC) {
        escape(p);
    } else if (key->ctrl) {
        control_key(p, cp);
    } else if (!cp) {
        p->all->res.consumed = false;
    } else if (v->pending_argument) {
        argument_key(p, cp);
    } else if ((cp >= '1' && cp <= '9') || (cp == '0' && v->pending_count)) {
        uint32_t count = v->pending_count * 10u + (cp - '0');
        v->pending_count = count < VIM_MAX_COUNT ? count : VIM_MAX_COUNT;
        p->all->digit = true;
    } else if (v->pending_op) {
        operator_key(p, cp);
    } else if (wsap_vim_is_visual(v) && visual_key(p, cp)) {
        return;
    } else if ((!wsap_cursor_empty(*p->sel) || wsap_vim_is_visual(v)) && cp <= 0x7fu &&
               editor_delimiter_pair((char)cp, &open, &close)) {
        /* Give pending motions, text objects, and Visual indentation precedence.
         * The mouse can also leave a selection while Vim stays in Normal mode. */
        wrap_selection(p, open, close);
    } else {
        /* Normal commands act on the displayed character. Entering Insert mode
         * with i keeps the range available for replacement or wrapping. */
        if (wsap_vim_is_normal(v) && !wsap_cursor_empty(*p->sel) && cp != 'i')
            set_caret(p->sel, caret_of(p));
        if (plain_motion(p, cp, &m)) apply_motion(p, m);
        else edit_key(p, cp);
    }
}

/* --- Batches --- */

static void each_cursor(struct batch *all, void (*act)(struct pass *p, const void *arg), const void *arg,
                        bool primary_only)
{
    struct wsap_vim_state *v = all->v;
    const struct wsap_vim_state before = *v;
    for (size_t n = 0u; n < all->count; ++n) {
        /* The primary cursor goes last, so its state is the one that remains. */
        size_t i = n + 1u == all->count ? all->primary : n < all->primary ? n : n + 1u;
        if (all->slots[i].done || (primary_only && i != all->primary)) continue;
        uint64_t *at = all->offsets + AT_COUNT * i;
        struct wsap_cursor *sel = &all->items[i];
        v->mode = before.mode;
        v->pending_count = before.pending_count;
        v->op_count = before.op_count;
        v->pending_op = before.pending_op;
        v->pending_argument = before.pending_argument;
        v->surround = before.surround;
        sel->anchor = at[AT_ANCHOR];
        sel->head = at[AT_HEAD];
        v->visual_anchor = at[AT_VISUAL_ANCHOR];
        v->visual_head = at[AT_VISUAL_HEAD];
        act(&(struct pass){all, v, all->doc, editor_document_text(all->doc), sel, i}, arg);
        at[AT_ANCHOR] = sel->anchor;
        at[AT_HEAD] = sel->head;
        at[AT_VISUAL_ANCHOR] = v->visual_anchor;
        at[AT_VISUAL_HEAD] = v->visual_head;
        all->slots[i].done = true;
    }
    for (size_t i = 0u; i < all->count; ++i) {
        const uint64_t *at = all->offsets + AT_COUNT * i;
        all->items[i].anchor = at[AT_ANCHOR];
        all->items[i].head = at[AT_HEAD];
        /* A deletion can leave a skipped selection empty. */
        if (v->mode == WSAP_VIM_NORMAL && !v->pending_argument && !primary_only &&
            before.mode != WSAP_VIM_NORMAL) all->items[i].anchor = all->items[i].head;
        all->slots[i].done = false;
    }
    fill_register(all);
}

static void run_key(struct batch *all, const struct wsap_vim_key *key)
{
    const struct wsap_vim_state *v = all->v;
    bool idle = wsap_vim_is_normal(v) && !v->pending_op && !v->pending_argument;
    /* The history, the command line, and the last search exist only once. */
    bool once = v->mode == WSAP_VIM_COMMAND || (key->ctrl && key->cp == 'r') ||
                (idle && !key->ctrl && !key->special && key->cp && key->cp < 0x7fu &&
                 strchr("u:/?nN*#", (int)key->cp)) ||
                (v->pending_argument == 'g' && !v->pending_op && (key->cp == '*' || key->cp == '#'));
    each_cursor(all, key_pass, key, once);
}

static struct wsap_vim_shape shape_of(const struct batch *all)
{
    const struct wsap_vim_state *v = all->v;
    const struct editor_text *text = editor_document_text(all->doc);
    if (!wsap_vim_is_visual(v)) return (struct wsap_vim_shape){0};
    uint64_t low = v->visual_anchor, high = v->visual_head, length = 0u;
    if (low > high) {
        low = v->visual_head;
        high = v->visual_anchor;
    }
    uint32_t first = vim_line_of(text, low), last = vim_line_of(text, high);
    if (first != last) length = high - vim_line(text, last).start;
    else for (; low < high; length++) low = vim_next(text, low, high);
    return (struct wsap_vim_shape){v->mode, last - first, length};
}

static void select_shape(struct pass *p, const void *arg)
{
    const struct wsap_vim_shape *shape = arg;
    uint64_t head = caret_of(p);
    uint32_t line = vim_line_of(p->text, head) + shape->lines, lines = editor_text_line_count(p->text);
    if (shape->lines) {
        struct editor_line ln = vim_line(p->text, line < lines ? line : lines - 1u);
        head = ln.start + (shape->length < ln.length ? shape->length : ln.length);
    } else {
        struct editor_line ln = vim_line(p->text, line);
        for (uint64_t i = 0u; i < shape->length; ++i) head = vim_next(p->text, head, ln.start + ln.length);
    }
    start_visual(p, shape->mode);
    set_visual_head(p, head, false);
}

struct insertion {
    const char *bytes;
    size_t length;
    uint32_t times;
};

/* Inserts text times times, and leaves Insert mode. */
static void leave_insert(struct pass *p, const void *arg)
{
    const struct insertion *text = arg;
    uint64_t at = p->sel->head;
    for (uint32_t i = 0u; text->length && i < text->times; ++i)
        if (editor_document_insert(p->doc, at, text->bytes, text->length)) at += text->length;
    if (p->index == p->all->primary) {
        p->v->mark_offsets[WSAP_VIM_MARK_LAST_INSERT] = at;
        p->v->has_last_insert = true;
    }
    if (at > vim_line(p->text, vim_line_of(p->text, at)).start) at = vim_prev(p->text, at);
    finish(p, at);
}

/* Keeps the text that was typed since the start of Insert mode. */
static void end_insert(struct batch *all)
{
    struct wsap_vim_state *v = all->v;
    const struct editor_text *text = editor_document_text(all->doc);
    uint64_t start = v->mark_offsets[WSAP_VIM_MARK_INSERT_START];
    uint64_t end = v->mark_offsets[WSAP_VIM_MARK_INSERT_END];
    free(v->repeat_text);
    v->repeat_text = vim_copy(text, start, end < editor_text_length(text) ? end : editor_text_length(text),
                              &v->repeat_length);
    if (!v->repeat_text) v->repeat_length = 0u;
    struct insertion more = {v->repeat_text, v->repeat_length, v->insert_count ? v->insert_count - 1u : 0u};
    each_cursor(all, leave_insert, &more, false);
}

static void repeat_change(struct batch *all)
{
    struct wsap_vim_state *v = all->v;
    if (has_count(v)) v->repeat.count = count_of(v);
    reset_pending(v);
    if (!v->repeat.key_count) return;
    if (v->repeat.shape.mode != WSAP_VIM_NORMAL) each_cursor(all, select_shape, &v->repeat.shape, false);
    v->pending_count = v->repeat.count;
    for (size_t i = 0u; i < v->repeat.key_count; ++i) run_key(all, &v->repeat.keys[i]);
    if (v->mode == WSAP_VIM_INSERT) {
        struct insertion text = {v->repeat_text, v->repeat_length, v->insert_count};
        each_cursor(all, leave_insert, &text, false);
    }
    reset_pending(v);
    all->res = (struct wsap_vim_result){.consumed = true};
}

/* Remembers where the last changes were, at most once for a line. */
static void note_change(struct wsap_vim_state *v, const struct editor_text *text, uint64_t at)
{
    uint64_t *changes = v->mark_offsets + WSAP_VIM_MARK_CHANGES;
    if (v->change_count && vim_line_of(text, changes[v->change_count - 1u]) == vim_line_of(text, at))
        v->change_count--;
    if (v->change_count == VIM_CHANGES)
        memmove(changes, changes + 1, --v->change_count * sizeof(*changes));
    changes[v->change_count++] = at;
    v->change_at = v->change_count;
}

static struct wsap_vim_result handle_batch(struct batch *all, const struct wsap_vim_key *key)
{
    struct wsap_vim_state *v = all->v;
    struct editor_document *doc = all->doc;
    const struct editor_text *text = editor_document_text(doc);
    enum wsap_vim_mode before = v->mode;
    uint64_t revision = editor_document_revision(doc);
    bool idle = !v->pending_op && !v->pending_argument;
    uint32_t count = has_count(v) ? count_of(v) : 0u;
    size_t undo = before == WSAP_VIM_INSERT ? v->insert_undo : editor_document_mark_undo(doc);
    if (wsap_vim_is_visual(v)) {
        v->last_visual = v->mode;
        v->mark_offsets[WSAP_VIM_MARK_VISUAL_ANCHOR] = v->visual_anchor;
        v->mark_offsets[WSAP_VIM_MARK_VISUAL_HEAD] = v->visual_head;
    }
    if (before == WSAP_VIM_INSERT) {
        end_insert(all);
        revision = v->insert_revision;
    } else if (wsap_vim_is_normal(v) && idle && key->cp == '.' && !key->ctrl) {
        repeat_change(all);
    } else {
        if (idle && !v->pending_count) v->change = (struct wsap_vim_change){0};
        if (idle) v->change.shape = shape_of(all);
        run_key(all, key);
        struct wsap_vim_change *change = &v->change;
        if (!all->digit && change->key_count <= WSAP_VIM_REPEAT_KEYS) {
            if (change->key_count < WSAP_VIM_REPEAT_KEYS) change->keys[change->key_count] = *key;
            change->key_count++;
        }
        bool ended = !v->pending_op && !v->pending_argument && !all->digit &&
                     (v->mode == WSAP_VIM_NORMAL || v->mode == WSAP_VIM_INSERT);
        bool edited = revision != editor_document_revision(doc) || v->mode == WSAP_VIM_INSERT;
        if (ended && edited && !all->res.action && change->key_count <= WSAP_VIM_REPEAT_KEYS) {
            v->repeat = *change;
            v->repeat.count = count;
        } else if (v->mode == WSAP_VIM_INSERT) {
            v->repeat.key_count = 0u; /* The host places these carets. */
        }
    }
    if (v->mode == WSAP_VIM_INSERT) {
        v->mark_offsets[WSAP_VIM_MARK_INSERT_START] = all->items[all->primary].head;
        v->mark_offsets[WSAP_VIM_MARK_INSERT_END] = all->items[all->primary].head;
        v->insert_undo = undo;
        v->insert_revision = revision;
    } else {
        editor_document_join_undo(doc, undo);
        if (revision != editor_document_revision(doc) && all->res.action != WSAP_VIM_ACT_UNDO &&
            all->res.action != WSAP_VIM_ACT_REDO) note_change(v, text, all->items[all->primary].head);
    }
    return all->res;
}

struct wsap_vim_result wsap_vim_handle_keys(struct wsap_vim_state *v,
                                            struct editor_document *doc,
                                            struct wsap_cursor *items, size_t count, size_t primary,
                                            uint32_t cp, enum wsap_vim_special_key special,
                                            bool ctrl, bool alt)
{
    if (!v || !v->enabled || !doc || !items || primary >= count) return (struct wsap_vim_result){0};
    v->yanked_count = 0u;
    bool command = v->mode == WSAP_VIM_COMMAND;
    if ((v->mode == WSAP_VIM_INSERT && special != WSAP_VIM_KEY_ESC) ||
        (alt && !command && special != WSAP_VIM_KEY_ESC)) return (struct wsap_vim_result){0};

    const struct editor_text *text = editor_document_text(doc);
    uint64_t total = editor_text_length(text), one[AT_COUNT];
    struct slot slot = {0};
    struct batch all = {
        .v = v, .doc = doc, .items = items, .count = count, .primary = primary,
        .offsets = count > 1u ? calloc(count, sizeof(one)) : one,
        .slots = count > 1u ? calloc(count, sizeof(slot)) : &slot,
        .res = {.consumed = true},
    };
    uint64_t *starts = count > 1u ? malloc(count * sizeof(*starts)) : &(uint64_t){0};
    if (!all.offsets || !all.slots || !starts) {
        if (count > 1u) {
            free(all.offsets);
            free(all.slots);
            free(starts);
        }
        return all.res;
    }
    for (size_t i = 0u; i < WSAP_VIM_MARK_COUNT; ++i)
        if (v->mark_offsets[i] > total) v->mark_offsets[i] = total;
    if (v->visual_anchor > total) v->visual_anchor = total;
    if (v->visual_head > total) v->visual_head = total;
    for (size_t i = 0u; i < count; ++i) {
        uint64_t *at = all.offsets + AT_COUNT * i;
        if (items[i].anchor > total) items[i].anchor = total;
        if (items[i].head > total) items[i].head = total;
        starts[i] = wsap_cursor_start(items[i]);
        at[AT_ANCHOR] = items[i].anchor;
        at[AT_HEAD] = items[i].head;
        selection_ends(text, &items[i], &at[AT_VISUAL_ANCHOR], &at[AT_VISUAL_HEAD]);
        if (i != primary) continue;
        at[AT_VISUAL_ANCHOR] = v->visual_anchor;
        at[AT_VISUAL_HEAD] = v->visual_head;
    }
    all.marks = (struct editor_marks){.offsets = all.offsets, .count = count * AT_COUNT};
    v->marks.offsets = v->mark_offsets;
    v->marks.count = WSAP_VIM_MARK_COUNT;
    v->marks.stay = WSAP_VIM_MARK_STAY;
    editor_document_track(doc, &v->marks);
    editor_document_track(doc, &all.marks);
    struct wsap_vim_key key = {alt ? 0u : cp, special, ctrl};
    struct wsap_vim_result res = handle_batch(&all, &key);
    editor_document_track(NULL, &all.marks);

    /* The document refuses every edit, but a command still places the caret
     * where its edit would have left it. */
    if (editor_document_read_only(doc)) {
        if (v->mode == WSAP_VIM_INSERT) {
            v->mode = WSAP_VIM_NORMAL;
            reset_pending(v);
            for (size_t i = 0u; i < count; ++i) items[i].anchor = items[i].head = starts[i];
            res.action = WSAP_VIM_ACT_NONE;
        }
        for (size_t i = 0u; i < count && wsap_vim_is_normal(v); ++i)
            if (wsap_cursor_empty(items[i]))
                items[i].anchor = items[i].head = wsap_vim_normal_offset(text, items[i].head);
    }
    if (count > 1u) {
        free(all.offsets);
        free(all.slots);
        free(starts);
    }
    return res;
}

struct wsap_vim_result wsap_vim_handle_key(struct wsap_vim_state *v,
                                           struct editor_document *doc,
                                           struct wsap_cursor *sel,
                                           uint32_t cp,
                                           enum wsap_vim_special_key special,
                                           bool ctrl, bool alt)
{
    return wsap_vim_handle_keys(v, doc, sel, 1u, 0u, cp, special, ctrl, alt);
}

/* --- State --- */

void wsap_vim_init(struct wsap_vim_state *v)
{
    if (v) *v = (struct wsap_vim_state){0};
}

void wsap_vim_destroy(struct wsap_vim_state *v)
{
    if (!v) return;
    editor_document_track(NULL, &v->marks);
    wsap_vim_register_clear(&v->own);
    free(v->yanked);
    free(v->last_search);
    free(v->repeat_text);
    *v = (struct wsap_vim_state){0};
}

void wsap_vim_set_enabled(struct wsap_vim_state *v, bool enabled)
{
    if (!v || v->enabled == enabled) return;
    v->enabled = enabled;
    v->mode = WSAP_VIM_NORMAL;
    v->cmd_len = 0u;
    v->cmd_buf[0] = '\0';
    reset_pending(v);
}

const char *wsap_vim_status_label(const struct wsap_vim_state *v)
{
    if (!v || !v->enabled) return "";
    switch (v->mode) {
    case WSAP_VIM_INSERT: return "INSERT";
    case WSAP_VIM_VISUAL: return "VISUAL";
    case WSAP_VIM_VISUAL_LINE: return "V-LINE";
    case WSAP_VIM_COMMAND: return v->cmd_buf;
    default: return "NORMAL";
    }
}
