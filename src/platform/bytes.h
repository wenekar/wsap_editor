#ifndef WSAP_PLATFORM_BYTES_H
#define WSAP_PLATFORM_BYTES_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#if defined(__SSE2__) || defined(_M_X64)
#include <emmintrin.h>
#ifdef _MSC_VER
#include <intrin.h>
#endif
#endif

/* Extends a 64-bit FNV-1a fingerprint over length bytes. */
static inline uint64_t wsap_fnv1a_extend(uint64_t hash, const char *bytes, size_t length)
{
    for (size_t i = 0; i < length; i++) {
        hash ^= (unsigned char)bytes[i];
        hash *= 0x100000001B3ull;
    }
    return hash;
}

/* Returns the first candidate byte in a bounded slice, or NULL. OR with
 * 0x20 matches both ASCII cases only when the target is a letter. */
static inline const char *wsap_find_first_byte(const char *p, size_t n,
                                               unsigned char first, bool fold)
{
    if (!fold) return memchr(p, first, n);
#if defined(__SSE2__) || defined(_M_X64)
    __m128i bit = _mm_set1_epi8(0x20);
    __m128i wanted = _mm_set1_epi8((char)first);
    while (n >= 16) {
        __m128i v = _mm_loadu_si128((const __m128i *)p);
        int mask = _mm_movemask_epi8(_mm_cmpeq_epi8(_mm_or_si128(v, bit), wanted));
        if (mask) {
#ifdef _MSC_VER
            unsigned long index;
            _BitScanForward(&index, (unsigned long)mask);
            return p + index;
#else
            return p + __builtin_ctz((unsigned)mask);
#endif
        }
        p += 16;
        n -= 16;
    }
#else
    uint64_t wanted = first * UINT64_C(0x0101010101010101);
    while (n >= 8) {
        uint64_t v;
        memcpy(&v, p, sizeof(v));
        v = (v | UINT64_C(0x2020202020202020)) ^ wanted;
        if ((v - UINT64_C(0x0101010101010101)) & ~v & UINT64_C(0x8080808080808080)) break;
        p += 8;
        n -= 8;
    }
#endif
    for (size_t i = 0; i < n; ++i)
        if (((unsigned char)p[i] | 0x20u) == first) return p + i;
    return NULL;
}

#endif
