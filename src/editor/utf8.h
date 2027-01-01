#ifndef EDITOR_UTF8_H
#define EDITOR_UTF8_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

/* The caller can pass an unaligned slice ending at the last readable byte. */
static inline size_t editor_ascii_prefix(const char *bytes, size_t length)
{
    const uint64_t high = UINT64_C(0x8080808080808080);
    size_t i = 0;
    while (length - i >= 64) {
        uint64_t words[8];
        memcpy(words, bytes + i, sizeof(words));
        uint64_t bits = (words[0] | words[1]) | (words[2] | words[3]) |
                        (words[4] | words[5]) | (words[6] | words[7]);
        if (bits & high) break;
        i += sizeof(words);
    }
    while (length - i >= 8) {
        uint64_t word;
        memcpy(&word, bytes + i, sizeof(word));
        if (word & high) break;
        i += sizeof(word);
    }
    while (i < length && (unsigned char)bytes[i] < 128) ++i;
    return i;
}

/* Returns the number of leading printable ASCII bytes, including spaces. */
static inline size_t editor_printable_ascii_prefix(const char *utf8, size_t len)
{
    /* Subtraction marks controls, addition marks DEL, and the original
     * high bits exclude non-ASCII. memcpy permits unaligned input. */
    size_t i = 0;
    while (len - i >= 8) {
        uint64_t word;
        memcpy(&word, utf8 + i, sizeof(word));
        if ((word | (word - UINT64_C(0x2020202020202020)) |
             (word + UINT64_C(0x0101010101010101))) & UINT64_C(0x8080808080808080))
            break;
        i += 8;
    }
    while (i < len && (unsigned char)utf8[i] - 0x20u <= 0x5eu) ++i;
    return i;
}

/* Reads one UTF-8 sequence. Returns its byte count, or 0 when the sequence is
 * not valid. */
static inline size_t editor_utf8_decode(const char *bytes, size_t length, uint32_t *code)
{
    const unsigned char *b = (const unsigned char *)bytes;
    if (length == 0)
        return 0;
    uint32_t lead = b[0];
    if (lead < 0x80) {
        *code = lead;
        return 1;
    }
    size_t count;
    uint32_t value;
    uint32_t minimum;
    if ((lead & 0xE0) == 0xC0) {
        count = 2;
        value = lead & 0x1F;
        minimum = 0x80;
    } else if ((lead & 0xF0) == 0xE0) {
        count = 3;
        value = lead & 0x0F;
        minimum = 0x800;
    } else if ((lead & 0xF8) == 0xF0) {
        count = 4;
        value = lead & 0x07;
        minimum = 0x10000;
    } else {
        return 0;
    }
    if (length < count)
        return 0;
    for (size_t i = 1; i < count; i++) {
        if ((b[i] & 0xC0) != 0x80)
            return 0;
        value = (value << 6) | (b[i] & 0x3F);
    }
    if (value < minimum || value > 0x10FFFF || (value >= 0xD800 && value <= 0xDFFF))
        return 0;
    *code = value;
    return count;
}

#endif
