// Реализация заменителей Windows API для ядра Dimobox на Android (см. compat/windows.h).

#include "compat/windows.h"
#include "compat/iphlpapi.h"

#include <sys/mman.h>

#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#if __has_include("BakedFonts.h")
#include "BakedFonts.h"
#define DIMOBOX_HAS_BAKED_FONTS 1
#endif

// задаёт приложение (AndroidMain.cpp)
std::string gDimoboxDataDir;
std::string gDimoboxDns;
uint16_t gDimoboxLangId = LANG_ENGLISH;

namespace
{
    std::mutex gMapLock;
    std::map<uintptr_t, size_t> gMaps;

    void PutUtf8(std::string& out, uint32_t c)
    {
        if (c < 0x80) out += (char)c;
        else if (c < 0x800) { out += (char)(0xC0 | (c >> 6)); out += (char)(0x80 | (c & 0x3F)); }
        else if (c < 0x10000) { out += (char)(0xE0 | (c >> 12)); out += (char)(0x80 | ((c >> 6) & 0x3F)); out += (char)(0x80 | (c & 0x3F)); }
        else { out += (char)(0xF0 | (c >> 18)); out += (char)(0x80 | ((c >> 12) & 0x3F)); out += (char)(0x80 | ((c >> 6) & 0x3F)); out += (char)(0x80 | (c & 0x3F)); }
    }

    std::vector<wchar_t> Widen(const char* s, size_t n)
    {
        std::vector<wchar_t> out;
        const unsigned char* p = (const unsigned char*)s;

        for (size_t i = 0; i < n;)
        {
            uint32_t c = p[i];
            int extra = c >= 0xF0 ? 3 : c >= 0xE0 ? 2 : c >= 0xC0 ? 1 : 0;

            c &= extra == 3 ? 0x07 : extra == 2 ? 0x0F : extra == 1 ? 0x1F : 0x7F;
            i++;

            for (int k = 0; k < extra && i < n; k++, i++)
            {
                c = (c << 6) | (p[i] & 0x3F);
            }

            out.push_back((wchar_t)c);
        }

        return out;
    }

    std::string SettingsFile() { return gDimoboxDataDir + "/settings.cfg"; }
}


BOOL DimoboxCopyFile(const char* from, const char* to, BOOL failIfExists);


std::string DimoboxNarrow(const wchar_t* w)
{
    std::string out;

    for (; w && *w; w++)
    {
        PutUtf8(out, (uint32_t)*w);
    }

    return out;
}


void* VirtualAlloc(void* address, size_t size, DWORD type, DWORD protect)
{
    // уже зарезервированная область: страницы и так выделяются ядром при первом обращении
    if (address && (type & MEM_COMMIT) && !(type & MEM_RESERVE))
    {
        return address;
    }

    int prot = PROT_READ | PROT_WRITE | (protect == PAGE_EXECUTE_READWRITE ? PROT_EXEC : 0);
    // отладка: DIMOBOX_PREFAULT=1 — память гостя сразу целиком (без ошибок страниц при первом касании)
    static const bool prefault = getenv("DIMOBOX_PREFAULT") != nullptr;
    int flags = MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | (prefault && size >= (64u << 20) ? MAP_POPULATE : 0);
    // адрес при резервировании — подсказка (не MAP_FIXED): общие подпрограммы JIT рядом с буфером кода — прямой b
    void* p = mmap((type & MEM_RESERVE) ? address : nullptr, size, prot, flags, -1, 0);

    if (p == MAP_FAILED)
    {
        return nullptr;
    }

    // большие области (ОЗУ гостя, код JIT): страницы по 2 МБ, если ядро умеет (THP) — в сотни раз меньше
    // ошибок страниц при первом касании (распаковка образов в ОЗУ гостя)
    if (size >= (64u << 20))
    {
        madvise(p, size, MADV_HUGEPAGE);
    }

    std::lock_guard<std::mutex> lock(gMapLock);
    gMaps[(uintptr_t)p] = size;

    return p;
}


BOOL VirtualFree(void* address, size_t, DWORD)
{
    std::lock_guard<std::mutex> lock(gMapLock);

    auto it = gMaps.find((uintptr_t)address);

    if (it == gMaps.end())
    {
        return FALSE;
    }

    munmap(address, it->second);
    gMaps.erase(it);

    return TRUE;
}


int WideCharToMultiByte(UINT, DWORD, const wchar_t* wide, int wideCount, char* out, int outBytes, const char*, BOOL*)
{
    std::string s;
    size_t n = wideCount < 0 ? std::wcslen(wide) : (size_t)wideCount;

    for (size_t i = 0; i < n; i++)
    {
        PutUtf8(s, (uint32_t)wide[i]);
    }

    int need = (int)s.size() + (wideCount < 0 ? 1 : 0);

    if (!out || outBytes == 0)
    {
        return need;
    }

    if (outBytes < need)
    {
        return 0;
    }

    std::memcpy(out, s.c_str(), (size_t)need);
    return need;
}


int MultiByteToWideChar(UINT, DWORD, const char* utf8, int bytes, wchar_t* out, int outCount)
{
    size_t n = bytes < 0 ? std::strlen(utf8) : (size_t)bytes;
    std::vector<wchar_t> w = Widen(utf8, n);

    if (bytes < 0)
    {
        w.push_back(0);
    }

    if (!out || outCount == 0)
    {
        return (int)w.size();
    }

    if (outCount < (int)w.size())
    {
        return 0;
    }

    std::memcpy(out, w.data(), w.size() * sizeof(wchar_t));
    return (int)w.size();
}


LANGID GetUserDefaultUILanguage()
{
    return gDimoboxLangId;
}


LSTATUS RegGetValueW(HKEY, LPCWSTR, LPCWSTR value, DWORD, DWORD*, void* data, DWORD* bytes)
{
    std::ifstream f(SettingsFile());
    std::string line, key = DimoboxNarrow(value) + "=";

    while (std::getline(f, line))
    {
        if (line.rfind(key, 0) == 0)
        {
            std::vector<wchar_t> w = Widen(line.c_str() + key.size(), line.size() - key.size());
            w.push_back(0);

            if (!bytes || *bytes < w.size() * sizeof(wchar_t))
            {
                return ERROR_BUFFER_OVERFLOW;
            }

            std::memcpy(data, w.data(), w.size() * sizeof(wchar_t));
            *bytes = (DWORD)(w.size() * sizeof(wchar_t));
            return ERROR_SUCCESS;
        }
    }

    return 2;
}


LSTATUS RegSetKeyValueW(HKEY, LPCWSTR, LPCWSTR value, DWORD, const void* data, DWORD)
{
    std::string key = DimoboxNarrow(value) + "=";
    std::vector<std::string> lines;

    {
        std::ifstream f(SettingsFile());
        std::string line;

        while (std::getline(f, line))
        {
            if (line.rfind(key, 0) != 0)
            {
                lines.push_back(line);
            }
        }
    }

    lines.push_back(key + DimoboxNarrow((const wchar_t*)data));

    std::ofstream f(SettingsFile(), std::ios::trunc);

    for (const std::string& l : lines)
    {
        f << l << "\n";
    }

    return ERROR_SUCCESS;
}


BOOL CopyFileW(LPCWSTR from, LPCWSTR to, BOOL failIfExists)
{
    return DimoboxCopyFile(DimoboxNarrow(from).c_str(), DimoboxNarrow(to).c_str(), failIfExists);
}


BOOL DimoboxCopyFile(const char* from, const char* to, BOOL failIfExists)
{
    std::error_code ec;

    std::filesystem::copy_file(from, to,
        failIfExists ? std::filesystem::copy_options::none : std::filesystem::copy_options::overwrite_existing, ec);

    return ec ? FALSE : TRUE;
}


unsigned long GetNetworkParams(FIXED_INFO* info, uint32_t* size)
{
    if (!info || *size < sizeof(FIXED_INFO))
    {
        *size = sizeof(FIXED_INFO);
        return ERROR_BUFFER_OVERFLOW;
    }

    if (gDimoboxDns.empty())
    {
        return 1;
    }

    std::memset(info, 0, sizeof(FIXED_INFO));
    std::strncpy(info->DnsServerList.IpAddress.String, gDimoboxDns.c_str(), 15);

    return ERROR_SUCCESS;
}


#ifdef DIMOBOX_HAS_BAKED_FONTS
// шрифты, снятые с Windows (BakedFonts.h, генерирует DimoboxCore.exe --bake-fonts)
// маски текста заставки (Segoe UI)
const uint8_t* PcBakedLogoText(size_t& size)
{
    size = sizeof(kBakedLogo);
    return kBakedLogo;
}


const uint8_t* PcBakedGuiFont(int style)
{
    static const unsigned char* fonts[4] = { kBakedGui0, kBakedGui1, kBakedGui2, kBakedGui3 };
    static const size_t sizes[4] = { sizeof(kBakedGui0), sizeof(kBakedGui1), sizeof(kBakedGui2), sizeof(kBakedGui3) };

    return style >= 0 && style < 4 && sizes[style] >= 95 * (1 + 24 * 24) ? fonts[style] : nullptr;
}


void PcBakedScreenFont(std::vector<uint8_t>& font, int height)
{
    const unsigned char* src = height == 8 ? kBakedScreen8 : height == 14 ? kBakedScreen14 : kBakedScreen16;

    font.assign(src, src + 256 * height);
}
#else
// The public build uses the existing built-in GUI and screen font fallbacks.
const uint8_t* PcBakedLogoText(size_t& size)
{
    size = 0;
    return nullptr;
}

const uint8_t* PcBakedGuiFont(int)
{
    return nullptr;
}

void PcBakedScreenFont(std::vector<uint8_t>&, int)
{
    // Lang::ScreenFont already seeded the buffer with the built-in PC font.
}
#endif


// графическая оболочка DimoboxOS (зелёная) работает через окно SDL — на Android её нет, Dimobox Core GUI есть
class Bus;
void RunDimoGui(Bus&) {}

