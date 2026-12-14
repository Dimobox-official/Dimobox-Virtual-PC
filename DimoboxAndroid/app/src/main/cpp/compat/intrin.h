#pragma once
// MSVC intrinsics via clang builtins (x86-64 and ARM64)
#include <cstdint>

#if defined(__x86_64__) || defined(__i386__)
#include <x86intrin.h>
#else
inline uint64_t __rdtsc()
{
    uint64_t v;
    __asm__ volatile("mrs %0, cntvct_el0" : "=r"(v));
    return v * 32;
}
inline void _mm_pause() { __asm__ volatile("yield"); }
#endif

inline unsigned char _BitScanForward(unsigned long* index, unsigned long mask) { if (!mask) return 0; *index = (unsigned long)__builtin_ctzl(mask); return 1; }
inline unsigned char _BitScanReverse(unsigned long* index, unsigned long mask) { if (!mask) return 0; *index = (unsigned long)(31 - __builtin_clz((unsigned)mask)); return 1; }
inline unsigned char _BitScanForward64(unsigned long* index, unsigned long long mask) { if (!mask) return 0; *index = (unsigned long)__builtin_ctzll(mask); return 1; }
inline unsigned char _BitScanReverse64(unsigned long* index, unsigned long long mask) { if (!mask) return 0; *index = (unsigned long)(63 - __builtin_clzll(mask)); return 1; }

#ifndef __popcnt
#define __popcnt(x) ((unsigned)__builtin_popcount(x))
#define __popcnt64(x) ((unsigned long long)__builtin_popcountll(x))
#define __popcnt16(x) ((unsigned short)__builtin_popcount((unsigned short)(x)))
#endif
#define _byteswap_ushort(x) __builtin_bswap16(x)
#define _byteswap_ulong(x) __builtin_bswap32(x)
#define _byteswap_uint64(x) __builtin_bswap64(x)

#if defined(__SIZEOF_INT128__)
inline int64_t _mul128(int64_t a, int64_t b, int64_t* high) { __int128 r = (__int128)a * b; *high = (int64_t)(r >> 64); return (int64_t)r; }
inline uint64_t _umul128(uint64_t a, uint64_t b, uint64_t* high) { unsigned __int128 r = (unsigned __int128)a * b; *high = (uint64_t)(r >> 64); return (uint64_t)r; }
inline uint64_t _udiv128(uint64_t high, uint64_t low, uint64_t d, uint64_t* rem) { unsigned __int128 n = ((unsigned __int128)high << 64) | low; *rem = (uint64_t)(n % d); return (uint64_t)(n / d); }
inline int64_t _div128(int64_t high, uint64_t low, int64_t d, int64_t* rem) { __int128 n = (__int128)(((unsigned __int128)(uint64_t)high << 64) | low); *rem = (int64_t)(n % d); return (int64_t)(n / d); }
#else
// 32-битный x86: без __int128 — переносимые версии
#include "PcInt128.h"
#endif
