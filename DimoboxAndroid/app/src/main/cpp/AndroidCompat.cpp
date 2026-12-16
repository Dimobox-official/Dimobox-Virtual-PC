// Реализация заменителей Windows API для ядра Dimobox на Android (см. compat/windows.h).

#include "compat/windows.h"
#include "compat/iphlpapi.h"

#include <sys/mman.h>
#include <sys/stat.h>
#include <algorithm>
#include <limits>
#include <fcntl.h>
#include <unistd.h>

#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include "BakedFonts.h"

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


static bool IsDocumentFd(const char* name)
{
    return std::strncmp(name, "/proc/self/fd/", 14) == 0;
}


static int OpenCopyFd(const char* name, int flags)
{
    if (IsDocumentFd(name))
    {
        char* end = nullptr;
        const long number = std::strtol(name + 14, &end, 10);
        if (end == name + 14 || *end || number < 0 || number > std::numeric_limits<int>::max())
        {
            errno = EBADF;
            return -1;
        }
        return fcntl((int)number, F_DUPFD_CLOEXEC, 0);
    }
    return open(name, flags | O_CLOEXEC, 0644);
}


// SAF: копируем через уже выданные дескрипторы, не меняя их позицию.
BOOL DimoboxCopyImage(const char* from, const char* to, BOOL failIfExists)
{
    const bool sourceDocument = IsDocumentFd(from);
    const bool document = IsDocumentFd(to);
    if (document && failIfExists)
    {
        errno = EEXIST;
        return FALSE;
    }

    const int in = OpenCopyFd(from, O_RDONLY);
    if (in < 0)
    {
        return FALSE;
    }

    const int out = OpenCopyFd(to, O_WRONLY | O_CREAT | (failIfExists ? O_EXCL : 0));
    if (out < 0)
    {
        const int error = errno;
        close(in);
        errno = error;
        return FALSE;
    }

    const auto copy = [&]() -> bool
    {
        struct stat64 source{}, target{};
        if (fstat64(in, &source) != 0 || fstat64(out, &target) != 0)
        {
            return false;
        }
        // SAF может выдать прокси-дескриптор. Для образа важен произвольный
        // доступ, а не тип узла, указанный файловым провайдером.
        auto imageSize = [](int fd, const struct stat64& info, bool isDocument) -> off64_t
        {
            if (S_ISREG(info.st_mode) && (!isDocument || info.st_size > 0))
            {
                return info.st_size;
            }
            if (!isDocument || S_ISDIR(info.st_mode))
            {
                errno = ESPIPE;
                return -1;
            }
            const off64_t saved = lseek64(fd, 0, SEEK_CUR);
            if (saved < 0)
            {
                return -1;
            }
            const off64_t size = lseek64(fd, 0, SEEK_END);
            const int error = errno;
            if (lseek64(fd, saved, SEEK_SET) < 0)
            {
                return -1;
            }
            errno = error;
            return size;
        };
        const off64_t sourceSize = imageSize(in, source, sourceDocument);
        if (sourceSize < 0)
        {
            return false;
        }
        const off64_t targetSize = imageSize(out, target, document);
        if (targetSize < 0)
        {
            return false;
        }
        if (source.st_ino && source.st_dev == target.st_dev && source.st_ino == target.st_ino)
        {
            errno = EINVAL;
            return false;
        }
        const int mode = fcntl(out, F_GETFL);
        if (mode < 0)
        {
            return false;
        }
        if ((mode & O_ACCMODE) == O_RDONLY || (mode & O_APPEND))
        {
            errno = EACCES;
            return false;
        }

        // В новом файле нулевые блоки остаются дырками. При откате в SAF
        // записываем и нули, чтобы стереть любые данные после снимка.
        if (!document && ftruncate64(out, 0) != 0)
        {
            return false;
        }
        std::vector<char> buffer(1 << 20);
        for (off64_t pos = 0; pos < sourceSize;)
        {
            const size_t size = (size_t)std::min<off64_t>(buffer.size(), sourceSize - pos);
            const ssize_t n = pread64(in, buffer.data(), size, pos);
            if (n < 0 && errno == EINTR)
            {
                continue;
            }
            if (n <= 0)
            {
                if (n == 0) errno = EIO;
                return false;
            }
            if (document || !std::all_of(buffer.data(), buffer.data() + n, [](char byte) { return byte == 0; }))
            {
                for (ssize_t done = 0; done < n;)
                {
                    const ssize_t written = pwrite64(out, buffer.data() + done, (size_t)(n - done), pos + done);
                    if (written < 0 && errno == EINTR)
                    {
                        continue;
                    }
                    if (written <= 0)
                    {
                        if (written == 0) errno = EIO;
                        return false;
                    }
                    done += written;
                }
            }
            pos += n;
        }
        return ((document && targetSize == sourceSize) || ftruncate64(out, sourceSize) == 0) &&
            fsync(out) == 0;
    };

    const bool copied = copy();
    int error = copied ? 0 : errno;
    close(in);
    if (close(out) != 0 && copied)
    {
        error = errno;
    }
    errno = error;
    return copied && !error ? TRUE : FALSE;
}


BOOL DimoboxCopyFile(const char* from, const char* to, BOOL failIfExists)
{
    if (IsDocumentFd(from) || IsDocumentFd(to))
    {
        return DimoboxCopyImage(from, to, failIfExists);
    }

    std::error_code ec;
    const bool copied = std::filesystem::copy_file(from, to,
        failIfExists ? std::filesystem::copy_options::none : std::filesystem::copy_options::overwrite_existing, ec);
    errno = ec.value();
    return copied ? TRUE : FALSE;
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


// графическая оболочка DimoboxOS (зелёная) работает через окно SDL — на Android её нет, Dimobox Core GUI есть
class Bus;
void RunDimoGui(Bus&) {}

