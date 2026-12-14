#pragma once
// заглушка POSIX unistd.h для сборки virglrenderer под Windows (clang, ABI MSVC)
#include <io.h>
#include <process.h>
#include <stdint.h>
#include <stdlib.h>
#ifndef DIMO_SSIZE_T
#define DIMO_SSIZE_T
typedef intptr_t ssize_t;
#endif
__declspec(dllimport) void __stdcall Sleep(unsigned long ms);
static inline int usleep(unsigned int us) { Sleep(us / 1000); return 0; }
