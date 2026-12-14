#pragma once

// Minimal windows.h replacement for building the Dimobox core on Android/Linux.
// Only what the portable core files use: memory (mmap), UTF-8 <-> UTF-32, system language,
// file copy. Implementation: AndroidCompat.cpp.

#include <cstdint>
#include <cstddef>
#include <cwchar>
#include <ctime>

typedef int BOOL;
typedef uint8_t BYTE;
typedef uint16_t WORD;
typedef uint32_t DWORD;
typedef int32_t LONG;
typedef uint32_t ULONG;
typedef uint32_t UINT;
typedef uint16_t LANGID;
typedef void* HANDLE;
typedef void* HKEY;
typedef void* PVOID;
typedef void* LPVOID;
typedef size_t SIZE_T;
typedef uintptr_t ULONG_PTR;
typedef wchar_t* LPWSTR;
typedef const wchar_t* LPCWSTR;
typedef const char* LPCSTR;
typedef long LSTATUS;

#ifndef TRUE
#define TRUE 1
#endif
#ifndef FALSE
#define FALSE 0
#endif

#define CALLBACK
#define WINAPI

#define ERROR_SUCCESS 0L
#define ERROR_BUFFER_OVERFLOW 111L

// memory
#define MEM_COMMIT 0x1000
#define MEM_RESERVE 0x2000
#define MEM_RELEASE 0x8000
#define PAGE_READWRITE 0x04
#define PAGE_EXECUTE_READWRITE 0x40

void* VirtualAlloc(void* address, size_t size, DWORD type, DWORD protect);
BOOL VirtualFree(void* address, size_t size, DWORD type);

// exceptions: on Linux mmap(MAP_NORESERVE) pages are committed by the kernel, no handler needed
#define EXCEPTION_ACCESS_VIOLATION 0xC0000005u
#define EXCEPTION_CONTINUE_SEARCH 0
#define EXCEPTION_CONTINUE_EXECUTION (-1)

struct EXCEPTION_RECORD
{
    DWORD ExceptionCode;
    DWORD NumberParameters;
    ULONG_PTR ExceptionInformation[15];
};

struct EXCEPTION_POINTERS
{
    EXCEPTION_RECORD* ExceptionRecord;
    void* ContextRecord;
};

typedef LONG (*PVECTORED_EXCEPTION_HANDLER)(EXCEPTION_POINTERS*);

inline void* AddVectoredExceptionHandler(ULONG, PVECTORED_EXCEPTION_HANDLER) { return (void*)1; }

// strings
#define CP_UTF8 65001

int WideCharToMultiByte(UINT codePage, DWORD flags, const wchar_t* wide, int wideCount, char* out, int outBytes,
    const char* defaultChar, BOOL* usedDefault);

int MultiByteToWideChar(UINT codePage, DWORD flags, const char* utf8, int bytes, wchar_t* out, int outCount);

// language and registry
#define LANG_CHINESE 0x04
#define LANG_GERMAN 0x07
#define LANG_ENGLISH 0x09
#define LANG_SPANISH 0x0a
#define LANG_FRENCH 0x0c
#define LANG_POLISH 0x15
#define LANG_PORTUGUESE 0x16
#define LANG_RUSSIAN 0x19
#define LANG_TURKISH 0x1f
#define LANG_UKRAINIAN 0x22
#define PRIMARYLANGID(l) ((WORD)(l) & 0x3ff)

LANGID GetUserDefaultUILanguage();

#define HKEY_CURRENT_USER ((HKEY)(uintptr_t)0x80000001)
#define RRF_RT_REG_SZ 0x00000002
#define REG_SZ 1

// settings (language) live in settings.cfg in the app folder
LSTATUS RegGetValueW(HKEY key, LPCWSTR subKey, LPCWSTR value, DWORD flags, DWORD* type, void* data, DWORD* bytes);
LSTATUS RegSetKeyValueW(HKEY key, LPCWSTR subKey, LPCWSTR value, DWORD type, const void* data, DWORD bytes);

// files
BOOL CopyFileW(LPCWSTR from, LPCWSTR to, BOOL failIfExists);
inline BOOL CopyFileW(const char* from, const char* to, BOOL failIfExists)
{
    extern BOOL DimoboxCopyFile(const char*, const char*, BOOL);
    return DimoboxCopyFile(from, to, failIfExists);
}

#define FW_NORMAL 400
#define FW_SEMIBOLD 600
