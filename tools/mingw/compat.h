#pragma once
#include <cstdint>
#include <windows.h>
#include <mfidl.h>
#undef DrawText
#undef far
#undef near

// В заголовках MinGW нет объявления для этой функции Media Foundation.
extern "C" HRESULT WINAPI MFCreateMFByteStreamOnStream(IStream*, IMFByteStream**);

inline uint64_t _udiv128(uint64_t hi, uint64_t lo, uint64_t d, uint64_t* rem)
{
    unsigned __int128 n = ((unsigned __int128)hi << 64) | lo;
    *rem = n % d;
    return n / d;
}
