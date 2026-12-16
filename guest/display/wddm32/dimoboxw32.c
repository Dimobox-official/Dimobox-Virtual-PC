/* Windows 8 / 8.1 / 10 x86 KMDOD. Keep the same WDDM implementation as x64. */
#if !defined(_M_IX86) || !defined(__clang__)
#error Compile this translation unit with clang-cl targeting i686-pc-windows-msvc
#endif

#define DXGKDDI_INTERFACE_VERSION 0x300E
#include <ntddk.h>
#include <dispmprt.h>
#include <intrin.h>

/* Clang 18 does not emit IN/OUT for the declarations in WDK intrin.h.
 * The memory clobber orders ring writes before the doorbell. */
static __forceinline void DimoWritePort32(USHORT port, ULONG value)
{
    __asm__ volatile ("outl %0, %w1" : : "a"(value), "d"(port) : "memory");
}

static __forceinline ULONG DimoReadPort32(USHORT port)
{
    ULONG value;
    __asm__ volatile ("inl %w1, %0" : "=a"(value) : "d"(port) : "memory");
    return value;
}

#define __outdword DimoWritePort32
#define __indword DimoReadPort32
#include "..\wddm\dimoboxw.c"
