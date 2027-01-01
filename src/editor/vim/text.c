#include "editor/vim/text.h"

#include <ctype.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "editor/edit.h"
#include "editor/utf8.h"

/* Rejects embedded NUL bytes, which strchr() otherwise treats as matching. */
static bool is_any(char c, const char *set)
{
    return c != '\0' && strchr(set, c) != NULL;
}

/* Bytes that a search for an enclosing pair reads on each side. */
#define PAIR_WINDOW 65536u
#define LINE_TOKENS 512u

static bool is_continuation(unsigned char c)
{
    return (c & 0xC0u) == 0x80u;
}

/* A motion borrows one contiguous run at a time. Both forward and backward
 * steps can reuse it until the scan crosses a piece boundary. */
struct vim_reader {
    const struct editor_text *text;
    uint64_t total;
    const char *bytes;
    uint64_t start;
    size_t length;
};

static struct vim_reader reader_for(const struct editor_text *text)
{
    return (struct vim_reader){.text = text, .total = editor_text_length(text)};
}

static unsigned char reader_byte(struct vim_reader *reader, uint64_t off)
{
    if (off - reader->start >= reader->length) {
        if (off >= reader->total) return 0;
        reader->bytes = editor_text_chunk(reader->text, off, &reader->start, &reader->length);
    }
    return (unsigned char)reader->bytes[off - reader->start];
}

static uint64_t reader_next(struct vim_reader *reader, uint64_t off, uint64_t limit)
{
    if (off >= limit) return limit;
    do off++;
    while (off < limit && is_continuation(reader_byte(reader, off)));
    return off;
}

static uint64_t reader_prev(struct vim_reader *reader, uint64_t off)
{
    if (!off) return 0u;
    do off--;
    while (off && is_continuation(reader_byte(reader, off)));
    return off;
}

static const struct editor_language BRACKET_LANG = {
    .name = "vim",
    .quotes = "\"'",
    .indent = "    ",
};

size_t vim_encode(uint32_t cp, char out[4])
{
    if (cp <= 0x7Fu) {
        out[0] = (char)cp;
        return 1u;
    }
    if (cp <= 0x7FFu) {
        out[0] = (char)(0xC0u | (cp >> 6));
        out[1] = (char)(0x80u | (cp & 0x3Fu));
        return 2u;
    }
    if (cp <= 0xFFFFu) {
        out[0] = (char)(0xE0u | (cp >> 12));
        out[1] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
        out[2] = (char)(0x80u | (cp & 0x3Fu));
        return 3u;
    }
    if (cp <= 0x10FFFFu) {
        out[0] = (char)(0xF0u | (cp >> 18));
        out[1] = (char)(0x80u | ((cp >> 12) & 0x3Fu));
        out[2] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
        out[3] = (char)(0x80u | (cp & 0x3Fu));
        return 4u;
    }
    return 0u;
}

bool vim_is_space(unsigned char c)
{
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

bool vim_is_word(unsigned char c)
{
    return isalnum(c) || c == '_' || c >= 0x80u;
}

static int char_class(unsigned char c, bool big)
{
    if (vim_is_space(c)) return 0;
    return big || vim_is_word(c) ? 1 : 2;
}

unsigned char vim_byte(const struct editor_text *text, uint64_t off)
{
    size_t length;
    const char *at = editor_text_span(text, off, &length);
    return at ? (unsigned char)*at : 0u;
}

uint64_t vim_next(const struct editor_text *text, uint64_t off, uint64_t limit)
{
    struct vim_reader reader = reader_for(text);
    return reader_next(&reader, off, limit);
}

uint64_t vim_prev(const struct editor_text *text, uint64_t off)
{
    struct vim_reader reader = reader_for(text);
    return reader_prev(&reader, off);
}

char *vim_copy(const struct editor_text *text, uint64_t start, uint64_t end, size_t *length)
{
    uint64_t want = end > start ? end - start : 0u;
    char *copy = want < SIZE_MAX ? malloc((size_t)want + 1u) : NULL;
    uint64_t got = copy && want ? editor_text_copy(text, start, want, copy) : 0u;
    if (copy) copy[got] = '\0';
    if (length) *length = (size_t)got;
    return copy;
}

uint32_t vim_line_of(const struct editor_text *text, uint64_t off)
{
    uint32_t line = 0u;
    uint64_t total = editor_text_length(text);
    (void)editor_text_locate(text, off < total ? off : total, &line, NULL);
    return line;
}

struct editor_line vim_line(const struct editor_text *text, uint32_t line)
{
    struct editor_line out = {0};
    uint32_t count = editor_text_line_count(text);
    if (count) (void)editor_text_line(text, line < count ? line : count - 1u, &out);
    return out;
}

uint64_t vim_clamp(const struct editor_text *text, uint32_t line, uint64_t off)
{
    struct editor_line ln = vim_line(text, line);
    if (!ln.length || off <= ln.start) return ln.start;
    uint64_t end = ln.start + ln.length;
    return off >= end ? vim_prev(text, end) : off;
}

/* Returns the count of blanks at the start of a line. */
static uint64_t line_indent(const struct editor_text *text, struct editor_line line)
{
    uint64_t at = 0u;
    char bytes[64];
    while (at < line.length) {
        uint64_t left = line.length - at;
        uint64_t got = editor_text_copy(text, line.start + at, left < sizeof(bytes) ? left : sizeof(bytes),
                                        bytes);
        for (uint64_t i = 0u; i < got; ++i)
            if (bytes[i] != ' ' && bytes[i] != '\t') return at + i;
        if (!got) break;
        at += got;
    }
    return line.length;
}

uint64_t vim_first_non_blank(const struct editor_text *text, uint32_t line)
{
    struct editor_line ln = vim_line(text, line);
    return vim_clamp(text, line, ln.start + line_indent(text, ln));
}

bool vim_line_is_blank(const struct editor_text *text, uint32_t line)
{
    struct editor_line ln = vim_line(text, line);
    return line_indent(text, ln) == ln.length;
}

struct vim_range vim_lines(const struct editor_text *text, uint32_t first, uint32_t last)
{
    return (struct vim_range){vim_line(text, first).start, vim_line(text, last).end, true};
}

/* --- Words, sentences, and paragraphs --- */

static bool at_empty_line(struct vim_reader *reader, uint64_t off)
{
    unsigned char c = reader_byte(reader, off);
    return (c == '\n' || (c == '\r' && reader_byte(reader, off + 1u) == '\n')) &&
           (!off || reader_byte(reader, off - 1u) == '\n');
}

static uint64_t run_end(struct vim_reader *reader, uint64_t off, bool big)
{
    if (off >= reader->total) return off;
    int class = char_class(reader_byte(reader, off), big);
    do off = reader_next(reader, off, reader->total);
    while (off < reader->total && char_class(reader_byte(reader, off), big) == class);
    return off;
}

uint64_t vim_run_end(const struct editor_text *text, uint64_t off, bool big)
{
    struct vim_reader reader = reader_for(text);
    return run_end(&reader, off, big);
}

static uint64_t run_start(struct vim_reader *reader, uint64_t off, bool big)
{
    int class = char_class(reader_byte(reader, off), big);
    while (off) {
        uint64_t before = reader_prev(reader, off);
        if (char_class(reader_byte(reader, before), big) != class) break;
        off = before;
    }
    return off;
}

uint64_t vim_word_forward(const struct editor_text *text, uint64_t off, bool big)
{
    struct vim_reader reader = reader_for(text);
    uint64_t total = reader.total, start = off;
    if (off < total && !vim_is_space(reader_byte(&reader, off))) off = run_end(&reader, off, big);
    for (; off < total && vim_is_space(reader_byte(&reader, off));
         off = reader_next(&reader, off, total))
        if (off != start && at_empty_line(&reader, off)) break;
    return off;
}

static uint64_t previous_word_end(struct vim_reader *reader, uint64_t off)
{
    off = reader_prev(reader, off);
    while (off && vim_is_space(reader_byte(reader, off)) && !at_empty_line(reader, off))
        off = reader_prev(reader, off);
    return off;
}

uint64_t vim_word_back(const struct editor_text *text, uint64_t off, bool big)
{
    if (!off) return 0u;
    struct vim_reader reader = reader_for(text);
    off = previous_word_end(&reader, off);
    return vim_is_space(reader_byte(&reader, off)) ? off : run_start(&reader, off, big);
}

uint64_t vim_word_end(const struct editor_text *text, uint64_t off, bool big)
{
    struct vim_reader reader = reader_for(text);
    uint64_t total = reader.total;
    off = reader_next(&reader, off, total);
    while (off < total && vim_is_space(reader_byte(&reader, off)))
        off = reader_next(&reader, off, total);
    return reader_prev(&reader, off < total ? run_end(&reader, off, big) : total);
}

uint64_t vim_word_end_back(const struct editor_text *text, uint64_t off, bool big)
{
    struct vim_reader reader = reader_for(text);
    unsigned char c = reader_byte(&reader, off);
    if (!vim_is_space(c)) off = run_start(&reader, off, big);
    return previous_word_end(&reader, off);
}

uint64_t vim_paragraph(const struct editor_text *text, uint64_t off, bool forward)
{
    uint32_t count = editor_text_line_count(text), line = vim_line_of(text, off);
    if (!count) return off;
    if (forward) {
        uint32_t from = line;
        while (line + 1u < count && vim_line_is_blank(text, line)) line++;
        while (line + 1u < count && !vim_line_is_blank(text, line)) line++;
        if (line == from && line + 1u < count) line++;
        struct editor_line ln = vim_line(text, line);
        return vim_line_is_blank(text, line) ? ln.start : ln.start + ln.length;
    }
    while (line && vim_line_is_blank(text, line)) line--;
    while (line && !vim_line_is_blank(text, line)) line--;
    return vim_line(text, line).start;
}

/* A sentence starts after a period, question mark, or exclamation mark with a
 * blank, and at both ends of a paragraph. */
static bool starts_sentence(struct vim_reader *reader, uint64_t off)
{
    if (!off) return true;
    if (at_empty_line(reader, off))
        return !at_empty_line(reader, vim_line(reader->text, vim_line_of(reader->text, off) - 1u).start);
    if (vim_is_space(reader_byte(reader, off))) return false;
    uint64_t at = off;
    unsigned breaks = 0u;
    while (at) {
        unsigned char c = reader_byte(reader, at - 1u);
        if (!vim_is_space(c)) break;
        if (c == '\n' && ++breaks > 1u) return true;
        --at;
    }
    if (at == off) return false;
    if (!at) return true;
    while (at && is_any((char)reader_byte(reader, at - 1u), ")]\"'")) at--;
    return at && is_any((char)reader_byte(reader, at - 1u), ".!?");
}

static uint64_t next_sentence(struct vim_reader *reader, uint64_t off)
{
    do off = reader_next(reader, off, reader->total);
    while (off < reader->total && !starts_sentence(reader, off));
    return off;
}

uint64_t vim_sentence(const struct editor_text *text, uint64_t off, bool forward)
{
    struct vim_reader reader = reader_for(text);
    if (forward) return next_sentence(&reader, off);
    if (off) {
        do off = reader_prev(&reader, off);
        while (off && !starts_sentence(&reader, off));
    }
    return off;
}

/* --- Characters, brackets, and indentation --- */

bool vim_find_char(const struct editor_text *text, uint64_t off, char target, bool forward,
                   bool till, uint32_t count, uint64_t *out)
{
    struct editor_line ln = vim_line(text, vim_line_of(text, off));
    if (!ln.length) return false;
    uint64_t end = ln.start + ln.length;
    uint64_t hit = off < ln.start ? ln.start : off < end ? off : end - 1u;
    struct vim_reader reader = reader_for(text);
    while (count) {
        if (forward ? hit + 1u >= end : hit == ln.start) return false;
        hit = forward ? hit + 1u : hit - 1u;
        if (reader_byte(&reader, hit) == (unsigned char)target) --count;
    }
    if (till) hit = forward ? reader_prev(&reader, hit) : reader_next(&reader, hit, end);
    *out = hit;
    return true;
}

/* Copies the text around off. Clamps off to the text and stores it back. */
static char *copy_window(const struct editor_text *text, uint64_t *off, uint64_t *start, size_t *length)
{
    uint64_t total = editor_text_length(text);
    if (*off > total) *off = total;
    *start = *off > PAIR_WINDOW ? *off - PAIR_WINDOW : 0u;
    return vim_copy(text, *start, total - *off > PAIR_WINDOW ? *off + PAIR_WINDOW : total, length);
}

bool vim_match_bracket(const struct editor_text *text, uint64_t off, uint64_t *out)
{
    uint64_t start;
    size_t length, match = 0u;
    char *bytes = copy_window(text, &off, &start, &length);
    if (!bytes) return false;
    size_t at = (size_t)(off - start);
    while (at < length && bytes[at] != '\n' && !is_any(bytes[at], "()[]{}")) at++;
    bool ok = at < length && bytes[at] != '\n' &&
              editor_bracket_match(bytes, length, &BRACKET_LANG, at, &match);
    free(bytes);
    if (ok) *out = start + match;
    return ok;
}

bool vim_unmatched(const struct editor_text *text, uint64_t off, char bracket, uint32_t count,
                   uint64_t *out)
{
    char open, close;
    uint64_t start;
    size_t length;
    if (!count || !editor_delimiter_pair(bracket, &open, &close) || open == close) return false;
    char *bytes = copy_window(text, &off, &start, &length);
    if (!bytes) return false;
    size_t at = (size_t)(off - start), depth = 0u;
    bool forward = bracket == close, found = false;
    while (!found && (forward ? at + 1u < length : at > 0u)) {
        at += forward ? 1u : (size_t)-1;
        if (bytes[at] == (forward ? open : close)) depth++;
        else if (bytes[at] == bracket && depth) depth--;
        else if (bytes[at] == bracket) found = --count == 0u;
    }
    free(bytes);
    if (found) *out = start + at;
    return found;
}

bool vim_indent_line(const struct editor_text *text, uint32_t line, bool forward, int more,
                     uint32_t *out)
{
    uint32_t count = editor_text_line_count(text);
    uint64_t base = line_indent(text, vim_line(text, line));
    while (forward ? line + 1u < count : line > 0u) {
        line += forward ? 1u : (uint32_t)-1;
        struct editor_line ln = vim_line(text, line);
        uint64_t indent = line_indent(text, ln);
        if (indent == ln.length) continue;
        if (more < 0 ? indent < base : more ? indent > base : indent == base) {
            *out = line;
            return true;
        }
    }
    return false;
}

/* --- Symbols and comments --- */

static struct wsap_symbol *copy_symbols(struct wsap_syntax *syntax, size_t *count)
{
    *count = syntax ? wsap_syntax_symbols(syntax, NULL, 0u) : 0u;
    struct wsap_symbol *symbols =
        *count && *count <= SIZE_MAX / sizeof(*symbols) ? malloc(*count * sizeof(*symbols)) : NULL;
    if (symbols) wsap_syntax_symbols(syntax, symbols, *count);
    else *count = 0u;
    return symbols;
}

static bool symbol_is(const struct wsap_symbol *symbol, bool function)
{
    switch (symbol->kind) {
    case WSAP_SYM_FUNCTION:
    case WSAP_SYM_METHOD: return function;
    case WSAP_SYM_CONSTANT:
    case WSAP_SYM_VARIABLE: return false;
    default: return !function;
    }
}

bool vim_symbol(const struct editor_text *text, struct wsap_syntax *syntax, uint64_t off,
                enum vim_symbols kind, bool forward, bool end, uint64_t *out)
{
    size_t count;
    struct wsap_symbol *symbols = copy_symbols(syntax, &count);
    bool function = kind == VIM_SYMBOL_FUNCTION, found = false;
    if (kind == VIM_SYMBOL_SECTION) {
        function = true;
        for (size_t i = 0u; i < count; ++i) function &= !symbol_is(&symbols[i], false);
    }
    for (size_t i = 0u; i < count; ++i) {
        if (!symbol_is(&symbols[i], function)) continue;
        uint64_t at = end ? vim_clamp(text, symbols[i].end_line, UINT64_MAX)
                          : vim_first_non_blank(text, symbols[i].start_line);
        if (forward ? at <= off || (found && at >= *out) : at >= off || (found && at <= *out)) continue;
        *out = at;
        found = true;
    }
    free(symbols);
    return found;
}

static bool line_comment(const struct editor_text *text, struct wsap_syntax *syntax,
                         uint32_t line, uint64_t *start, bool *whole)
{
    struct editor_line ln = vim_line(text, line);
    if (ln.start > UINT32_MAX || !ln.length || ln.length > UINT32_MAX) return false;
    char local[512], *heap;
    const char *bytes = editor_text_read(text, ln.start, ln.length, local, sizeof(local), &heap);
    if (!bytes) return false;
    struct wsap_tok tokens[LINE_TOKENS];
    size_t count = wsap_syntax_tokens_for_line(syntax, line, (uint32_t)ln.start, (uint32_t)ln.length,
                                               bytes, tokens, LINE_TOKENS);
    size_t indent = 0;
    while (indent < ln.length && (bytes[indent] == ' ' || bytes[indent] == '\t')) ++indent;
    free(heap);
    for (size_t i = 0; i < count; ++i) {
        if (tokens[i].kind != WSAP_TOK_COMMENT) continue;
        uint64_t from = tokens[i].start > indent ? tokens[i].start : indent;
        if (from >= (uint64_t)tokens[i].start + tokens[i].len) continue;
        *start = ln.start + from;
        *whole = from == indent;
        return true;
    }
    return false;
}

static bool whole_comment(const struct editor_text *text, struct wsap_syntax *syntax, uint32_t line)
{
    uint64_t start;
    bool whole;
    return line_comment(text, syntax, line, &start, &whole) && whole;
}

bool vim_comment(const struct editor_text *text, struct wsap_syntax *syntax, uint64_t off,
                 bool forward, uint64_t *out)
{
    uint32_t count = editor_text_line_count(text), line = vim_line_of(text, off);
    if (!syntax) return false;
    for (;;) {
        uint64_t start;
        bool whole;
        if (line_comment(text, syntax, line, &start, &whole) && (forward ? start > off : start < off) &&
            (!whole || !line || !whole_comment(text, syntax, line - 1u))) {
            *out = start;
            return true;
        }
        if (forward ? line + 1u >= count : !line) return false;
        line += forward ? 1u : (uint32_t)-1;
    }
}

static bool comment_object(const struct editor_text *text, struct wsap_syntax *syntax,
                           uint64_t off, struct vim_range *out)
{
    uint32_t first = vim_line_of(text, off), last = first;
    uint64_t start;
    bool whole;
    if (!syntax || !line_comment(text, syntax, first, &start, &whole)) return false;
    if (!whole) {
        struct editor_line ln = vim_line(text, first);
        *out = (struct vim_range){start, ln.start + ln.length, false};
        return off >= start;
    }
    while (first && whole_comment(text, syntax, first - 1u)) first--;
    while (last + 1u < editor_text_line_count(text) && whole_comment(text, syntax, last + 1u)) last++;
    *out = vim_lines(text, first, last);
    return true;
}

/* Finds the lines of the body: after the line that opens a block, and before
 * a line that only closes it. */
static struct vim_range symbol_body(const struct editor_text *text, uint32_t first, uint32_t last)
{
    uint32_t header = first;
    for (; header <= last; ++header) {
        struct editor_line ln = vim_line(text, header);
        uint64_t end = ln.start + ln.length;
        while (end > ln.start && vim_is_space(vim_byte(text, end - 1u))) end--;
        unsigned char c = end > ln.start ? vim_byte(text, end - 1u) : 0u;
        if (c == '{' || c == ':') break;
    }
    if (header >= last) {
        struct vim_range inner, all = vim_lines(text, first, last);
        uint64_t end = vim_clamp(text, last, UINT64_MAX);
        if (vim_byte(text, end) == '}' && vim_match_bracket(text, end, &inner.start))
            return (struct vim_range){inner.start + 1u, end, false};
        return all;
    }
    char close[4] = {0};
    editor_text_copy(text, vim_first_non_blank(text, last), 3u, close);
    if (close[0] == '}' || !strcmp(close, "end")) last--;
    uint64_t start = vim_line(text, header + 1u).start;
    return header < last ? vim_lines(text, header + 1u, last) : (struct vim_range){start, start, true};
}

static bool symbol_object(const struct editor_text *text, struct wsap_syntax *syntax, uint64_t off,
                          bool function, bool around, uint32_t count, struct vim_range *out)
{
    size_t total;
    struct wsap_symbol *symbols = copy_symbols(syntax, &total);
    uint32_t line = vim_line_of(text, off), limit = UINT32_MAX;
    const struct wsap_symbol *best = NULL;
    /* Each pass takes the smallest symbol that is larger than the last one. */
    for (uint32_t pass = 0u; pass < count; ++pass) {
        const struct wsap_symbol *next = NULL;
        for (size_t i = 0u; i < total; ++i) {
            const struct wsap_symbol *s = &symbols[i];
            uint32_t span = s->end_line - s->start_line;
            if (!symbol_is(s, function) || line < s->start_line || line > s->end_line) continue;
            if (pass && span <= limit) continue;
            if (!next || span < next->end_line - next->start_line) next = s;
        }
        if (!next) break;
        best = next;
        limit = best->end_line - best->start_line;
    }
    if (best) *out = around ? vim_lines(text, best->start_line, best->end_line)
                            : symbol_body(text, best->start_line, best->end_line);
    free(symbols);
    return best != NULL;
}

/* --- Text objects --- */

static struct vim_range word_object(const struct editor_text *text, uint64_t off, bool big, bool around,
                                    uint32_t count)
{
    struct editor_line ln = vim_line(text, vim_line_of(text, off));
    uint64_t limit = ln.start + ln.length;
    if (off >= limit) return (struct vim_range){off, off, false};
    struct vim_reader reader = reader_for(text);
    uint64_t start = run_start(&reader, off, big), end = off;
    if (start < ln.start) start = ln.start;
    bool blank = vim_is_space(reader_byte(&reader, off)), trailing = false;
    for (uint32_t i = 0u; i < count && end < limit; ++i) {
        end = run_end(&reader, end, big);
        /* Around a word includes the blanks on one side. */
        trailing = around && end < limit && (blank || vim_is_space(reader_byte(&reader, end)));
        if (trailing) end = run_end(&reader, end, big);
        if (end > limit) end = limit;
    }
    if (around && !blank && !trailing) {
        while (start > ln.start && vim_is_space(reader_byte(&reader, start - 1u))) start--;
        /* Indentation is not a separator. */
        if (start == ln.start) start = run_start(&reader, off, big);
    }
    return (struct vim_range){start, end, false};
}

static bool quote_object(const struct editor_text *text, uint64_t off, char quote, bool around,
                         struct vim_range *out)
{
    struct editor_line ln = vim_line(text, vim_line_of(text, off));
    struct vim_reader reader = reader_for(text);
    uint64_t end = ln.start + ln.length;
    /* Take the pair around the cursor, or the next one on the line. */
    for (uint64_t open = ln.start; open < end; ++open) {
        if (reader_byte(&reader, open) != (unsigned char)quote) continue;
        uint64_t close = open + 1u;
        while (close < end) {
            unsigned char c = reader_byte(&reader, close);
            if (c == (unsigned char)quote) break;
            close += c == '\\' ? 2u : 1u;
        }
        if (close >= end) break;
        if (off <= close) {
            *out = (struct vim_range){open + !around, close + around, false};
            return true;
        }
        open = close;
    }
    return false;
}

static bool bracket_object(const struct editor_text *text, uint64_t off, char kind, bool around,
                           uint32_t count, struct vim_range *out)
{
    char open_char, close_char;
    if (!editor_delimiter_pair(kind, &open_char, &close_char)) return false;
    uint64_t start, open, close;
    size_t length;
    char *bytes = copy_window(text, &off, &start, &length);
    if (!bytes || !length) {
        free(bytes);
        return false;
    }
    size_t at = (size_t)(off - start), depth = 0u;
    bool found = at < length && bytes[at] == open_char && --count == 0u;
    while (!found && at) {
        --at;
        if (bytes[at] == close_char) depth++;
        else if (bytes[at] == open_char && depth) depth--;
        else if (bytes[at] == open_char) found = --count == 0u;
    }
    open = start + at;
    for (depth = 0u, at++, close = 0u; found && !close && at < length; ++at) {
        if (bytes[at] == open_char) depth++;
        else if (bytes[at] == close_char && depth) depth--;
        else if (bytes[at] == close_char) close = start + at;
    }
    free(bytes);
    if (!found || !close) return false;
    *out = (struct vim_range){open + !around, close + around, false};
    return true;
}

static bool sentence_object(const struct editor_text *text, uint64_t off, bool around,
                            struct vim_range *out)
{
    struct vim_reader reader = reader_for(text);
    uint64_t start = off, end;
    while (start && !starts_sentence(&reader, start)) start = reader_prev(&reader, start);
    end = next_sentence(&reader, start);
    if (!around)
        while (end > start && vim_is_space(reader_byte(&reader, end - 1u))) end--;
    *out = (struct vim_range){start, end, false};
    return end > start;
}

static struct vim_range paragraph_object(const struct editor_text *text, uint64_t off, bool around,
                                         uint32_t count)
{
    uint32_t lines = editor_text_line_count(text), first = vim_line_of(text, off), last = first;
    bool blank = vim_line_is_blank(text, first);
    while (first && vim_line_is_blank(text, first - 1u) == blank) first--;
    uint32_t blocks = around ? 2u * count : count;
    for (uint32_t i = 0u; i < blocks; ++i) {
        if (i && last + 1u >= lines) {
            /* No blank lines follow, so take the ones before. */
            if (around && i % 2u && !blank)
                while (first && vim_line_is_blank(text, first - 1u)) first--;
            break;
        }
        bool kind = i ? vim_line_is_blank(text, ++last) : blank;
        while (last + 1u < lines && vim_line_is_blank(text, last + 1u) == kind) last++;
    }
    return vim_lines(text, first, last);
}

/* Finds the item between commas in the innermost brackets around off. */
static bool argument_object(const struct editor_text *text, uint64_t off, bool around,
                            struct vim_range *out)
{
    uint64_t start;
    size_t length;
    char *bytes = copy_window(text, &off, &start, &length);
    if (!bytes) return false;
    size_t cursor = (size_t)(off - start), open = cursor, depth = 0u;
    bool found = false;
    while (!found && open) {
        char c = bytes[--open];
        if (is_any(c, ")]}")) depth++;
        else if (is_any(c, "([{") && depth) depth--;
        else found = is_any(c, "([{");
    }
    if (!found) {
        open = cursor;
        found = cursor < length && is_any(bytes[cursor], "([{");
    }
    size_t first = open + 1u, last = 0u, comma = 0u;
    char quote = 0;
    depth = 0u;
    for (size_t i = first; found && !last && i < length; ++i) {
        char c = bytes[i];
        if (quote) {
            if (c == '\\') i++;
            else if (c == quote || c == '\n') quote = 0;
        } else if (is_any(c, "\"'`")) quote = c;
        else if (is_any(c, "([{")) depth++;
        else if (is_any(c, ")]}") && depth) depth--;
        else if (is_any(c, ")]}") || (c == ',' && !depth)) {
            if (i < cursor && c == ',') {
                comma = i;
                first = i + 1u;
            } else last = i;
        }
    }
    bool followed = last && bytes[last] == ',';
    size_t next = last;
    while (first < last && vim_is_space((unsigned char)bytes[first])) first++;
    while (last > first && vim_is_space((unsigned char)bytes[last - 1u])) last--;
    if (around && followed) {
        do next++;
        while (next < length && vim_is_space((unsigned char)bytes[next]));
        last = next;
    } else if (around && comma) first = comma;
    free(bytes);
    *out = (struct vim_range){start + first, start + last, false};
    return found && last > first;
}

/* Returns the length of the tag name at bytes. */
static size_t tag_name(const char *bytes, size_t length)
{
    size_t n = 0u;
    while (n < length && (isalnum((unsigned char)bytes[n]) || is_any(bytes[n], "_-.:"))) n++;
    return n;
}

static bool tag_object(const struct editor_text *text, uint64_t off, bool around, uint32_t count,
                       struct vim_range *out)
{
    struct tag { size_t name, name_length, start, end; } stack[256];
    uint64_t start;
    size_t length, depth = 0u;
    char *bytes = copy_window(text, &off, &start, &length);
    if (!bytes) return false;
    size_t cursor = (size_t)(off - start);
    bool found = false;
    for (size_t i = 0u; !found && i < length; ++i) {
        if (bytes[i] != '<') continue;
        bool closing = i + 1u < length && bytes[i + 1u] == '/';
        size_t name = i + 1u + closing, name_length = tag_name(bytes + name, length - name);
        if (!name_length) continue;
        size_t end = name + name_length;
        for (char quote = 0; end < length && (quote || bytes[end] != '>'); ++end) {
            if (quote ? bytes[end] == quote : is_any(bytes[end], "\"'")) quote = quote ? 0 : bytes[end];
        }
        if (end >= length) break;
        if (!closing) {
            if (bytes[end - 1u] != '/' && depth < sizeof(stack) / sizeof(stack[0]))
                stack[depth++] = (struct tag){name, name_length, i, end + 1u};
        } else {
            /* An unclosed tag, such as <br>, has no partner. */
            size_t match = depth;
            while (match && (stack[match - 1u].name_length != name_length ||
                             memcmp(bytes + stack[match - 1u].name, bytes + name, name_length))) match--;
            if (match) {
                struct tag tag = stack[depth = match - 1u];
                found = tag.start <= cursor && cursor <= end && --count == 0u;
                *out = (struct vim_range){start + (around ? tag.start : tag.end),
                                          start + (around ? end + 1u : i), false};
            }
        }
        i = end;
    }
    free(bytes);
    return found;
}

/* kind i takes the line above, and kind I also the line below. */
static struct vim_range indent_object(const struct editor_text *text, uint64_t off, bool around,
                                      bool below)
{
    uint32_t lines = editor_text_line_count(text), line = vim_line_of(text, off);
    while (line + 1u < lines && vim_line_is_blank(text, line)) line++;
    uint64_t indent = line_indent(text, vim_line(text, line));
    uint32_t first = line, last = line;
    for (uint32_t i = line; i; --i) {
        if (vim_line_is_blank(text, i - 1u)) continue;
        if (line_indent(text, vim_line(text, i - 1u)) < indent) break;
        first = i - 1u;
    }
    for (uint32_t i = line + 1u; i < lines; ++i) {
        if (vim_line_is_blank(text, i)) continue;
        if (line_indent(text, vim_line(text, i)) < indent) break;
        last = i;
    }
    if (around && first) first--;
    if (around && below && last + 1u < lines) last++;
    return vim_lines(text, first, last);
}

bool vim_object(const struct editor_text *text, struct wsap_syntax *syntax, uint64_t off, char kind,
                bool around, uint32_t count, struct vim_range *out)
{
    uint64_t total = editor_text_length(text);
    if (!total || !count) return false;
    switch (kind) {
    case 'w':
    case 'W': *out = word_object(text, off, kind == 'W', around, count); return true;
    case '"':
    case '\'':
    case '`':
    case '|': return quote_object(text, off, kind, around, out);
    case 'b': return bracket_object(text, off, '(', around, count, out);
    case 'B': return bracket_object(text, off, '{', around, count, out);
    case 'r': return bracket_object(text, off, '[', around, count, out);
    case 's': return sentence_object(text, off, around, out);
    case 'p': *out = paragraph_object(text, off, around, count); return true;
    case 'a': return argument_object(text, off, around, out);
    case 't': return tag_object(text, off, around, count, out);
    case 'i':
    case 'I': *out = indent_object(text, off, around, kind == 'I'); return true;
    case 'f':
    case 'c': return symbol_object(text, syntax, off, kind == 'f', around, count, out);
    case 'C': return comment_object(text, syntax, off, out);
    case 'e': *out = (struct vim_range){0u, total, true}; return true;
    default: return bracket_object(text, off, kind, around, count, out);
    }
}

/* Prefer an enclosing pair to a quote pair later on the line. */
bool vim_any_pair(const struct editor_text *text, uint64_t off, char kind, bool around,
                  struct vim_range *out)
{
    struct vim_range best = {0};
    for (const char *pairs = kind == 'b' ? "([{<" : "\"'`"; *pairs; pairs++) {
        struct vim_range pair;
        if (!vim_object(text, NULL, off, *pairs, true, 1u, &pair)) continue;
        if (!best.end || (pair.start <= off && (best.start > off || pair.start > best.start)) ||
            (pair.start > off && best.start > pair.start))
            best = pair;
    }
    if (!best.end) return false;
    *out = (struct vim_range){best.start + !around, best.end - !around, false};
    return true;
}

/* --- Numbers and letters --- */

bool vim_add_to_number(const struct editor_text *text, uint64_t off, int64_t delta,
                       struct vim_range *range, char out[80])
{
    struct editor_line ln = vim_line(text, vim_line_of(text, off));
    size_t length = 0u;
    char *bytes = vim_copy(text, ln.start, ln.start + ln.length, &length);
    if (!bytes) return false;
    size_t at = (size_t)(off - ln.start), first = 0u, last = 0u;
    unsigned base = 10u;
    /* Take the first number that ends after the cursor. */
    for (size_t i = 0u; i < length && last <= at; ++i) {
        if (!isdigit((unsigned char)bytes[i])) continue;
        first = i;
        base = 10u;
        bool starts = !i || !vim_is_word((unsigned char)bytes[i - 1u]);
        char mark = i + 2u < length ? (char)tolower((unsigned char)bytes[i + 1u]) : 0;
        if (starts && bytes[i] == '0' && mark == 'x' && isxdigit((unsigned char)bytes[i + 2u])) base = 16u;
        if (starts && bytes[i] == '0' && mark == 'b' &&
            (bytes[i + 2u] == '0' || bytes[i + 2u] == '1')) base = 2u;
        last = base == 10u ? i : i + 2u;
        if (base != 10u) first = last;
        while (last < length && (base == 16u ? isxdigit((unsigned char)bytes[last])
                                 : base == 2u ? bytes[last] == '0' || bytes[last] == '1'
                                              : isdigit((unsigned char)bytes[last]))) last++;
        i = last;
    }
    size_t digits = last - first;
    bool ok = last > at && digits && digits <= (base == 2u ? 63u : base == 16u ? 16u : 18u);
    if (ok && base != 10u) {
        uint64_t value = strtoull(bytes + first, NULL, (int)base) + (uint64_t)delta;
        bool upper = false;
        for (size_t i = first; i < last; ++i) upper |= bytes[i] >= 'A' && bytes[i] <= 'F';
        size_t bits = base == 16u ? 4u : 1u, width = 1u;
        while (width * bits < 64u && value >> (width * bits)) width++;
        if (width < digits) width = digits;
        for (size_t i = 0u; i < width; ++i)
            out[width - 1u - i] = (upper ? "0123456789ABCDEF" : "0123456789abcdef")
                [i * bits < 64u ? value >> (i * bits) & (base - 1u) : 0u];
        out[width] = '\0';
    } else if (ok) {
        /* A minus sign after a word is a hyphen or a subtraction. */
        bool negative = first && bytes[first - 1u] == '-' &&
                        (first < 2u || !vim_is_word((unsigned char)bytes[first - 2u]));
        int64_t base_value = (int64_t)strtoull(bytes + first, NULL, 10);
        if (negative) base_value = -base_value;
        if ((delta > 0 && base_value > INT64_MAX - delta) ||
            (delta < 0 && base_value < INT64_MIN - delta)) {
            ok = false;
        } else {
            int64_t value = base_value + delta;
            uint64_t mag = value < 0 ? UINT64_C(0) - (uint64_t)value : (uint64_t)value;
            bool padded = digits > 1u && bytes[first] == '0';
            first -= negative;
            snprintf(out, 80u, "%s%0*llu", value < 0 ? "-" : "", padded ? (int)digits : 0,
                     (unsigned long long)mag);
        }
    }
    free(bytes);
    if (ok) *range = (struct vim_range){ln.start + first, ln.start + last, false};
    return ok;
}

/* Covers Latin, Greek, and Cyrillic letters that have one letter in the other
 * case. The C library covers only the letters of the locale. */
static uint32_t other_case(uint32_t cp, bool upper)
{
    if (cp < 0x80u) return (uint32_t)(upper ? toupper((int)cp) : tolower((int)cp));
    if (cp == 0x131u) return upper ? 'I' : cp;
    if (cp == 0x130u) return upper ? cp : 'i';
    if (cp == 0xFFu) return upper ? 0x178u : cp;
    if (cp == 0x178u) return upper ? cp : 0xFFu;
    if (upper) {
        if (cp >= 0xE0u && cp <= 0xFEu && cp != 0xF7u) return cp - 32u;
        if ((cp >= 0x3B1u && cp <= 0x3C9u && cp != 0x3C2u) || (cp >= 0x430u && cp <= 0x44Fu)) return cp - 32u;
        if (cp >= 0x450u && cp <= 0x45Fu) return cp - 80u;
    } else {
        if (cp >= 0xC0u && cp <= 0xDEu && cp != 0xD7u) return cp + 32u;
        if ((cp >= 0x391u && cp <= 0x3A9u && cp != 0x3A2u) || (cp >= 0x410u && cp <= 0x42Fu)) return cp + 32u;
        if (cp >= 0x400u && cp <= 0x40Fu) return cp + 80u;
    }
    bool odd_upper = (cp >= 0x139u && cp <= 0x148u) || (cp >= 0x179u && cp <= 0x17Eu);
    bool pairs = odd_upper || (cp >= 0x100u && cp <= 0x137u) || (cp >= 0x14Au && cp <= 0x177u) ||
                 (cp >= 0x460u && cp <= 0x481u) || (cp >= 0x48Au && cp <= 0x4BFu) ||
                 (cp >= 0x4D0u && cp <= 0x52Fu) || (cp >= 0x1E00u && cp <= 0x1E95u) ||
                 (cp >= 0x1EA0u && cp <= 0x1EFFu);
    if (!pairs || (cp % 2u == odd_upper) == upper) return cp;
    return upper ? cp - 1u : cp + 1u;
}

char *vim_change_case(const char *bytes, size_t length, char mode, size_t *out_length)
{
    /* No letter that other_case covers gets longer. */
    char *out = length < SIZE_MAX ? malloc(length + 1u) : NULL;
    size_t n = 0u;
    for (size_t i = 0u; out && i < length;) {
        uint32_t cp = 0u;
        size_t width = editor_utf8_decode(bytes + i, length - i, &cp);
        if (!width) {
            out[n++] = bytes[i++];
            continue;
        }
        uint32_t upper = other_case(cp, true);
        n += vim_encode(mode == 'u' ? other_case(cp, false) : mode == 'U' || upper != cp ? upper
                                                                                    : other_case(cp, false),
                        out + n);
        i += width;
    }
    if (out) out[n] = '\0';
    if (out_length) *out_length = n;
    return out;
}
