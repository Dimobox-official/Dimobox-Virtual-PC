// Force-included into every core file on Android: MSVC CRT names -> POSIX.
#pragma once

#include <cstdint>
#include <cstddef>
#include <ctime>
#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <cstdarg>
#include <cwchar>
#include <string>
#include <unistd.h>
#include <strings.h>
#include <sys/time.h>
#include <algorithm>
#include <cerrno>
#include <climits>
#include <dlfcn.h>

#ifndef __forceinline
#define __forceinline inline __attribute__((always_inline))
#endif

inline int localtime_s(struct tm* tm, const time_t* t) { return localtime_r(t, tm) ? 0 : -1; }
inline int gmtime_s(struct tm* tm, const time_t* t) { return gmtime_r(t, tm) ? 0 : -1; }

template <size_t N> inline int sprintf_s(char (&buffer)[N], const char* format, ...)
{
    va_list args; va_start(args, format); int r = vsnprintf(buffer, N, format, args); va_end(args); return r;
}
inline int sprintf_s(char* buffer, size_t size, const char* format, ...)
{
    va_list args; va_start(args, format); int r = vsnprintf(buffer, size, format, args); va_end(args); return r;
}
template <size_t N> inline int strcpy_s(char (&d)[N], const char* s) { snprintf(d, N, "%s", s); return 0; }
inline int strcpy_s(char* d, size_t n, const char* s) { snprintf(d, n, "%s", s); return 0; }
template <size_t N> inline int strncpy_s(char (&d)[N], const char* s, size_t c) { size_t l = strnlen(s, c); if (l >= N) l = N - 1; memcpy(d, s, l); d[l] = 0; return 0; }
inline int strncpy_s(char* d, size_t n, const char* s, size_t c) { size_t l = strnlen(s, c); if (l >= n) l = n - 1; memcpy(d, s, l); d[l] = 0; return 0; }
template <size_t N> inline int strcat_s(char (&d)[N], const char* s) { strncat(d, s, N - strlen(d) - 1); return 0; }
inline int memcpy_s(void* d, size_t n, const void* s, size_t c) { if (c > n) return -1; memcpy(d, s, c); return 0; }
inline int _stricmp(const char* a, const char* b) { return strcasecmp(a, b); }
inline int _strnicmp(const char* a, const char* b, size_t n) { return strncasecmp(a, b, n); }

// Файлы, выбранные в Android (SAF), приходят как /proc/self/fd/N: открывать заново по пути нельзя
// (на Android 11+ это путь через FUSE без прав приложения) — берётся копия уже открытого дескриптора.
inline FILE* DimoboxOpen(const char* name, const char* mode)
{
    if (std::strncmp(name, "/proc/self/fd/", 14) == 0)
    {
        int fd = std::atoi(name + 14);
        int copy = dup(fd);

        if (copy >= 0)
        {
            lseek(copy, 0, SEEK_SET);

            if (FILE* f = fdopen(copy, mode[0] == 'w' ? "r+b" : mode))
            {
                return f;
            }

            close(copy);
        }
    }

    return fopen(name, mode);
}

inline int fopen_s(FILE** f, const char* name, const char* mode) { *f = DimoboxOpen(name, mode); return *f ? 0 : -1; }

// wchar_t on Linux is UTF-32: convert to UTF-8 for fopen
std::string DimoboxNarrow(const wchar_t* w);
inline int _wfopen_s(FILE** f, const wchar_t* name, const wchar_t* mode)
{
    *f = DimoboxOpen(DimoboxNarrow(name).c_str(), DimoboxNarrow(mode).c_str());
    return *f ? 0 : -1;
}
inline FILE* _wfopen(const wchar_t* name, const wchar_t* mode) { return DimoboxOpen(DimoboxNarrow(name).c_str(), DimoboxNarrow(mode).c_str()); }

// На 32-битном Android fseeko64 появился в API 24. На 5/6 возвращаем EOVERFLOW, а не обрезаем смещение.
inline int _fseeki64(FILE* f, long long o, int w)
{
#if __SIZEOF_POINTER__ == 4
    using Seek = int (*)(FILE*, off64_t, int);
    static auto seek = reinterpret_cast<Seek>(dlsym(RTLD_DEFAULT, "fseeko64"));
    if (seek) return seek(f, o, w);
    if (o < LONG_MIN || o > LONG_MAX) { errno = EOVERFLOW; return -1; }
#endif
    return fseeko(f, (off_t)o, w);
}
inline long long _ftelli64(FILE* f)
{
#if __SIZEOF_POINTER__ == 4
    using Tell = off64_t (*)(FILE*);
    static auto tell = reinterpret_cast<Tell>(dlsym(RTLD_DEFAULT, "ftello64"));
    if (tell) return tell(f);
#endif
    return (long long)ftello(f);
}

inline int _dupenv_s(char** buffer, size_t* len, const char* name)
{
    const char* v = getenv(name);
    if (!v) { *buffer = nullptr; if (len) *len = 0; return 0; }
    *buffer = strdup(v);
    if (len) *len = strlen(v) + 1;
    return 0;
}

inline void Sleep(unsigned ms)
{
    struct timespec ts = { (time_t)(ms / 1000), (long)(ms % 1000) * 1000000L };
    nanosleep(&ts, nullptr);
}

// веса шрифтов GDI (PcBootLogo без GDI рисует запасным шрифтом)
#define FW_NORMAL 400
#define FW_SEMIBOLD 600
