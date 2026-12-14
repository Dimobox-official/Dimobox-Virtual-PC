#pragma once

// 128-битное умножение и деление для 64-битных MUL/IMUL/DIV гостя на 32-битных хостах (Windows x86, Android x86),
// где нет ни __int128, ни интринсиков MSVC _mul128/_umul128/_udiv128. На 64-битных хостах — их собственные.

#include <cstdint>

#if defined(_M_IX86) || (!defined(_MSC_VER) && !defined(__SIZEOF_INT128__))

inline uint64_t _umul128(uint64_t a, uint64_t b, uint64_t* high)
{
    uint64_t al = (uint32_t)a, ah = a >> 32, bl = (uint32_t)b, bh = b >> 32;
    uint64_t ll = al * bl, lh = al * bh, hl = ah * bl, hh = ah * bh;
    uint64_t mid = (ll >> 32) + (uint32_t)lh + (uint32_t)hl;

    *high = hh + (lh >> 32) + (hl >> 32) + (mid >> 32);
    return (mid << 32) | (uint32_t)ll;
}

inline int64_t _mul128(int64_t a, int64_t b, int64_t* high)
{
    uint64_t h;
    uint64_t low = _umul128((uint64_t)a, (uint64_t)b, &h);

    // знаковое произведение = беззнаковое минус поправки за отрицательные множители (в старшей половине)
    if (a < 0) h -= (uint64_t)b;
    if (b < 0) h -= (uint64_t)a;

    *high = (int64_t)h;
    return (int64_t)low;
}

// (high:low) / d; частное должно помещаться в 64 бита (high < d) — это проверяет вызывающий (иначе #DE)
inline uint64_t _udiv128(uint64_t high, uint64_t low, uint64_t d, uint64_t* rem)
{
    uint64_t q = 0;
    uint64_t r = high;

    for (int i = 63; i >= 0; i--)
    {
        bool carry = (r >> 63) != 0;

        r = (r << 1) | ((low >> i) & 1);

        if (carry || r >= d)
        {
            r -= d;
            q |= 1ull << i;
        }
    }

    *rem = r;
    return q;
}

#endif

// 32-битная Windows: у MSVC нет 64-битных BitScan — из двух 32-битных
#if defined(_MSC_VER) && defined(_M_IX86)
#include <intrin.h>

inline unsigned char _BitScanForward64(unsigned long* index, unsigned __int64 v)
{
    if ((unsigned long)v) return _BitScanForward(index, (unsigned long)v);
    if (_BitScanForward(index, (unsigned long)(v >> 32))) { *index += 32; return 1; }
    return 0;
}

inline unsigned char _BitScanReverse64(unsigned long* index, unsigned __int64 v)
{
    if (_BitScanReverse(index, (unsigned long)(v >> 32))) { *index += 32; return 1; }
    return _BitScanReverse(index, (unsigned long)v);
}
#endif
