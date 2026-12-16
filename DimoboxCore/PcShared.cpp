#include "PcShared.h"
#include "PcDisk.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <map>
#include <mutex>
#include <string>
#include <system_error>
#include <unordered_map>
#include <unordered_set>
#include <vector>


namespace fs = std::filesystem;

namespace
{
    fs::path PathOf(const std::string& utf8)
    {
        return fs::path(std::u8string(reinterpret_cast<const char8_t*>(utf8.data()), utf8.size()));
    }

    std::string Utf8(const fs::path& p)
    {
        std::u8string s = p.u8string();

        return std::string(reinterpret_cast<const char*>(s.data()), s.size());
    }

    FILE* OpenHost(const fs::path& p, const wchar_t* mode)
    {
        FILE* f = nullptr;

        if (_wfopen_s(&f, p.wstring().c_str(), mode) != 0)
        {
            return nullptr;
        }

        return f;
    }

    void W16(uint8_t* p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
    void W32(uint8_t* p, uint32_t v) { W16(p, v); W16(p + 2, v >> 16); }
    uint32_t R16(const uint8_t* p) { return p[0] | (p[1] << 8); }
    uint32_t R32(const uint8_t* p) { return R16(p) | (R16(p + 2) << 16); }

    uint64_t Fnv(uint64_t h, const void* data, size_t n)
    {
        const uint8_t* p = (const uint8_t*)data;

        for (size_t i = 0; i < n; i++)
        {
            h = (h ^ p[i]) * 0x100000001B3ull;
        }

        return h;
    }

    // FAT32: файл меньше 4 ГБ
    const uint64_t MaxFile = 0xFFFFFFFFull;

    // раздел с 1 МБ (как у современных разметчиков)
    const uint32_t PartStart = 2048;

    // записи гостя хранятся кусками по 4 КБ (8 секторов): кластер не меньше 4 КБ — кусок целиком внутри кластера
    const uint32_t ChunkSectors = 8;

    const char* TmpSuffix = ".dimobox~";

    bool ToUtf16(const std::string& s, std::u16string& out)
    {
        out.clear();

        for (size_t i = 0; i < s.size();)
        {
            uint8_t c = (uint8_t)s[i];
            uint32_t cp;
            int n;

            if (c < 0x80) { cp = c; n = 1; }
            else if ((c & 0xE0) == 0xC0) { cp = c & 0x1F; n = 2; }
            else if ((c & 0xF0) == 0xE0) { cp = c & 0x0F; n = 3; }
            else if ((c & 0xF8) == 0xF0) { cp = c & 0x07; n = 4; }
            else return false;

            if (i + n > s.size())
            {
                return false;
            }

            for (int k = 1; k < n; k++)
            {
                uint8_t d = (uint8_t)s[i + k];

                if ((d & 0xC0) != 0x80)
                {
                    return false;
                }

                cp = (cp << 6) | (d & 0x3F);
            }

            i += n;

            if (cp >= 0x10000)
            {
                cp -= 0x10000;
                out.push_back((char16_t)(0xD800 + (cp >> 10)));
                out.push_back((char16_t)(0xDC00 + (cp & 0x3FF)));
            }
            else
            {
                out.push_back((char16_t)cp);
            }
        }

        return true;
    }

    std::string FromUtf16(const std::u16string& s)
    {
        std::string out;

        for (size_t i = 0; i < s.size(); i++)
        {
            uint32_t cp = s[i];

            if (cp >= 0xD800 && cp < 0xDC00 && i + 1 < s.size() && s[i + 1] >= 0xDC00 && s[i + 1] < 0xE000)
            {
                cp = 0x10000 + ((cp - 0xD800) << 10) + (s[i + 1] - 0xDC00);
                i++;
            }

            if (cp < 0x80) out += (char)cp;
            else if (cp < 0x800) { out += (char)(0xC0 | (cp >> 6)); out += (char)(0x80 | (cp & 0x3F)); }
            else if (cp < 0x10000) { out += (char)(0xE0 | (cp >> 12)); out += (char)(0x80 | ((cp >> 6) & 0x3F)); out += (char)(0x80 | (cp & 0x3F)); }
            else { out += (char)(0xF0 | (cp >> 18)); out += (char)(0x80 | ((cp >> 12) & 0x3F)); out += (char)(0x80 | ((cp >> 6) & 0x3F)); out += (char)(0x80 | (cp & 0x3F)); }
        }

        return out;
    }

    // время изменения файла компьютера -> дата и время FAT (местное время)
    uint32_t DosStamp(fs::file_time_type ft)
    {
        auto sys = std::chrono::time_point_cast<std::chrono::system_clock::duration>(
            ft - fs::file_time_type::clock::now() + std::chrono::system_clock::now());
        time_t t = std::chrono::system_clock::to_time_t(sys);
        tm lt{};

        if (localtime_s(&lt, &t) != 0 || lt.tm_year < 80 || lt.tm_year > 207)
        {
            return (uint32_t)((0 << 9) | (1 << 5) | 1) << 16;
        }

        uint32_t date = (uint32_t)(((lt.tm_year - 80) << 9) | ((lt.tm_mon + 1) << 5) | lt.tm_mday);
        uint32_t time = (uint32_t)((lt.tm_hour << 11) | (lt.tm_min << 5) | (lt.tm_sec / 2));

        return (date << 16) | time;
    }

    // имя годится для длинного имени FAT (на Android в имени бывают \ : * ? и т.п.)
    bool ValidName(const std::string& name, std::u16string& utf16)
    {
        if (name.empty() || name == "." || name == ".." || name.back() == '.' || name.back() == ' ')
        {
            return false;
        }

        for (char ch : name)
        {
            uint8_t c = (uint8_t)ch;

            if (c < 0x20 || std::strchr("\"*/:<>?\\|", c))
            {
                return false;
            }
        }

        return ToUtf16(name, utf16) && utf16.size() <= 255 && name.size() < 1024 &&
            name.compare(name.size() - std::min(name.size(), std::strlen(TmpSuffix)), std::string::npos, TmpSuffix) != 0;
    }

    bool ShortChar(char c)
    {
        return (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || (c && std::strchr("$%'-_@~`!(){}^#&", c));
    }

    // имя уже 8.3 заглавными (README.TXT) — без длинного имени
    bool Is83(const std::string& name, std::string& out)
    {
        size_t dot = name.find('.');

        if (dot != name.rfind('.'))
        {
            return false;
        }

        std::string base = dot == std::string::npos ? name : name.substr(0, dot);
        std::string ext = dot == std::string::npos ? std::string() : name.substr(dot + 1);

        if (base.empty() || base.size() > 8 || ext.size() > 3 || (dot != std::string::npos && ext.empty()))
        {
            return false;
        }

        for (char c : base + ext)
        {
            if (!ShortChar(c))
            {
                return false;
            }
        }

        out = base;
        out.resize(8, ' ');
        out += ext;
        out.resize(11, ' ');
        return true;
    }

    // короткое имя к длинному (как Windows: ДЛИННО~1.TXT), уникальное в каталоге
    std::string MakeShort(const std::string& name, std::unordered_set<std::string>& used, std::unordered_map<std::string, int>& counters)
    {
        std::string clean;
        size_t start = name.find_first_not_of(". ");

        for (size_t i = start == std::string::npos ? name.size() : start; i < name.size();)
        {
            uint8_t c = (uint8_t)name[i];
            int n = c < 0x80 ? 1 : (c & 0xE0) == 0xC0 ? 2 : (c & 0xF0) == 0xE0 ? 3 : 4;

            if (c == ' ')
            {
            }
            else if (c == '.')
            {
                clean += '.';
            }
            else if (c < 0x80 && ShortChar((char)std::toupper(c)))
            {
                clean += (char)std::toupper(c);
            }
            else
            {
                clean += '_';
            }

            i += n;
        }

        size_t dot = clean.rfind('.');
        std::string ext = dot == std::string::npos ? std::string() : clean.substr(dot + 1, 3);
        std::string base = dot == std::string::npos ? clean : clean.substr(0, dot);

        base.erase(std::remove(base.begin(), base.end(), '.'), base.end());

        if (base.empty())
        {
            base = "_";
        }

        std::string key = base.substr(0, 6) + "." + ext;
        int& n = counters[key];

        while (true)
        {
            std::string tail = "~" + std::to_string(++n);
            std::string s = base.substr(0, 8 - tail.size()) + tail;

            s.resize(8, ' ');
            s += ext;
            s.resize(11, ' ');

            if (used.insert(s).second)
            {
                return s;
            }
        }
    }

    uint8_t ShortSum(const uint8_t* s)
    {
        uint8_t sum = 0;

        for (int i = 0; i < 11; i++)
        {
            sum = (uint8_t)(((sum & 1) << 7) + (sum >> 1) + s[i]);
        }

        return sum;
    }

    // файл или каталог папки компьютера
    struct Node
    {
        std::string name;
        std::u16string name16;
        bool directory = false;
        uint64_t size = 0;
        uint32_t stamp = 0;
        std::vector<Node> kids;

        // раскладка на диске
        std::string shortName;
        bool longName = false;
        uint32_t cluster = 0;
        uint32_t clusters = 0;
        uint32_t entryBytes = 0;     // каталог: байт записей
    };

    // обход папки: дерево, отпечаток (имена, размеры, время — для повторного использования прежнего диска)
    void Scan(const fs::path& dir, const std::string& rel, Node& node, uint64_t& hash, int& skipped, int depth)
    {
        std::error_code ec;
        std::vector<fs::directory_entry> list;

        for (fs::directory_iterator it(dir, fs::directory_options::skip_permission_denied, ec), end; !ec && it != end; it.increment(ec))
        {
            list.push_back(*it);
        }

        std::sort(list.begin(), list.end(), [](const fs::directory_entry& a, const fs::directory_entry& b) { return a.path().filename() < b.path().filename(); });

        for (const fs::directory_entry& e : list)
        {
            Node n;
            n.name = Utf8(e.path().filename());

            std::error_code ec2;

            if (!ValidName(n.name, n.name16) || e.is_symlink(ec2))
            {
                skipped++;
                continue;
            }

            std::string path = rel + "/" + n.name;

            if (e.is_directory(ec2))
            {
                if (depth >= 32)
                {
                    skipped++;
                    continue;
                }

                n.directory = true;
                n.stamp = DosStamp(e.last_write_time(ec2));
                hash = Fnv(hash, path.data(), path.size() + 1);
                Scan(e.path(), path, n, hash, skipped, depth + 1);
            }
            else if (e.is_regular_file(ec2))
            {
                n.size = e.file_size(ec2);

                if (ec2 || n.size > MaxFile)
                {
                    skipped++;
                    continue;
                }

                auto t = e.last_write_time(ec2);
                long long raw = (long long)t.time_since_epoch().count();
                n.stamp = DosStamp(t);
                hash = Fnv(hash, path.data(), path.size());
                hash = Fnv(hash, &n.size, sizeof(n.size));
                hash = Fnv(hash, &raw, sizeof(raw));
            }
            else
            {
                continue;
            }

            node.kids.push_back(std::move(n));
        }
    }

    // короткие имена и размер каталогов
    void Names(Node& dir, bool root)
    {
        std::unordered_set<std::string> used;
        std::unordered_map<std::string, int> counters;

        // сначала настоящие имена 8.3, затем придуманные ~N (чтобы не совпасть с настоящим)
        for (Node& n : dir.kids)
        {
            std::string s;

            if (Is83(n.name, s) && used.insert(s).second)
            {
                n.shortName = s;
            }
        }

        uint32_t entries = root ? 1 : 2;    // метка тома или «.» и «..»

        for (Node& n : dir.kids)
        {
            if (n.shortName.empty())
            {
                n.shortName = MakeShort(n.name, used, counters);
                n.longName = true;
            }

            entries += 1 + (n.longName ? (uint32_t)(n.name16.size() + 12) / 13 : 0);

            if (n.directory)
            {
                Names(n, false);
            }
        }

        dir.entryBytes = (entries + 1) * 32;    // +1: конец каталога
    }

    uint64_t UsedBytes(const Node& dir, uint32_t cs)
    {
        uint64_t total = std::max<uint64_t>(1, (dir.entryBytes + cs - 1) / cs) * cs;

        for (const Node& n : dir.kids)
        {
            total += n.directory ? UsedBytes(n, cs) : (n.size + cs - 1) / cs * cs;
        }

        return total;
    }

    // кластер — как у format в Windows для FAT32
    uint32_t ClusterFor(uint64_t bytes)
    {
        const uint64_t gb = 1ull << 30;

        return bytes <= 8 * gb ? 4096 : bytes <= 16 * gb ? 8192 : bytes <= 32 * gb ? 16384 : 32768;
    }


    // Двоичная запись/чтение описания диска (statePath.map)
    struct Out
    {
        std::vector<uint8_t> b;
        void U32(uint32_t v) { uint8_t t[4]; W32(t, v); b.insert(b.end(), t, t + 4); }
        void U64(uint64_t v) { U32((uint32_t)v); U32((uint32_t)(v >> 32)); }
        void Bytes(const void* p, size_t n) { U64(n); b.insert(b.end(), (const uint8_t*)p, (const uint8_t*)p + n); }
        void Str(const std::string& s) { Bytes(s.data(), s.size()); }
    };

    struct In
    {
        std::vector<uint8_t> b;
        size_t pos = 0;
        bool ok = true;
        uint32_t U32() { if (pos + 4 > b.size()) { ok = false; return 0; } uint32_t v = R32(&b[pos]); pos += 4; return v; }
        uint64_t U64() { uint64_t lo = U32(); return lo | ((uint64_t)U32() << 32); }
        void Bytes(std::vector<uint8_t>& out)
        {
            uint64_t n = U64();
            if (!ok || n > b.size() - pos) { ok = false; return; }
            out.assign(b.begin() + (long long)pos, b.begin() + (long long)(pos + n));
            pos += (size_t)n;
        }
        std::string Str() { std::vector<uint8_t> v; Bytes(v); return std::string(v.begin(), v.end()); }
    };


    // Виртуальный диск FAT32 из папки
    class SharedFat : public PcImageFormat
    {

    public:

        const char* Name() const override { return "Shared folder"; }

        uint64_t Size() const override { return totalSectors * 512; }

        ~SharedFat() override
        {
            std::lock_guard<std::mutex> lock(mutex);

            for (Handle& h : handles)
            {
                if (h.f) fclose(h.f);
                h.f = nullptr;
            }

            Save();

            if (overlayFile)
            {
                fclose(overlayFile);
            }
        }

        bool Read(uint64_t offset, uint8_t* buffer, uint32_t bytes) override
        {
            std::lock_guard<std::mutex> lock(mutex);

            ReadSectors(offset / 512, bytes / 512, buffer);
            return true;
        }

        bool Write(uint64_t offset, const uint8_t* buffer, uint32_t bytes) override
        {
            std::lock_guard<std::mutex> lock(mutex);

            return WriteSectors(offset / 512, bytes / 512, buffer);
        }

        void Flush() override
        {
            std::lock_guard<std::mutex> lock(mutex);

            if (overlayFile)
            {
                fflush(overlayFile);
            }
        }

        // собрать диск по папке (или взять прежний, если папка та же)
        bool Open(const std::string& folder, const std::string& state, std::string& message)
        {
            hostDir = folder;
            host = PathOf(folder);
            statePath = state;

            std::error_code ec;

            if (!fs::is_directory(host, ec))
            {
                message = "Shared folder not found: " + folder;
                return false;
            }

            Node root;
            root.directory = true;
            int skipped = 0;
            uint64_t hash = 0xCBF29CE484222325ull;

            Scan(host, "", root, hash, skipped, 0);

            if (Load(hash))
            {
                message = "Shared folder " + folder + ": unchanged, same disk";
            }
            else if (!Build(root, hash, skipped, message))
            {
                return false;
            }

            // что сейчас на диске — синхронизация переносит только то, что гость изменит
            Walk(rootCluster, "", host, false, true, nullptr, nullptr, 0);
            return true;
        }

        bool Sync(bool force, int& written)
        {
            std::lock_guard<std::mutex> lock(mutex);

            bool pendingAny = false;

            fatCacheLba = ~0ull;
            Walk(rootCluster, "", host, force, false, &written, &pendingAny, 0);
            morePending = pendingAny;

            if (overlayFile)
            {
                fflush(overlayFile);
            }

            return true;
        }

        bool morePending = false;


    private:

        std::mutex mutex;
        std::string hostDir;
        fs::path host;
        std::string statePath;

        // разметка
        uint64_t totalSectors = 0;
        uint32_t partSectors = 0;
        uint32_t spc = 8;
        uint32_t reserved = 32;
        uint32_t fatSize = 0;
        uint32_t clusters = 0;
        uint32_t rootCluster = 2;
        uint32_t freeCount = 0;
        uint32_t nextFree = 2;
        uint32_t serial = 0;
        uint64_t hostHash = 0;

        uint32_t ClusterBytes() const { return spc * 512; }
        uint64_t DataStart() const { return PartStart + reserved + 2ull * fatSize; }
        uint64_t LbaOf(uint32_t c) const { return DataStart() + (uint64_t)(c - 2) * spc; }

        // цепочки кластеров исходного диска: подряд, конец — EOC (всё остальное — свободно)
        std::vector<std::pair<uint32_t, uint32_t>> chains;

        // что лежит в кластерах: файл компьютера (file >= 0, first — номер кластера в файле)
        // или каталог в памяти (file = -1 - номер каталога)
        struct Ext
        {
            uint32_t count = 0;
            int32_t file = 0;
            uint64_t first = 0;
        };

        std::map<uint32_t, Ext> extents;
        std::vector<std::string> files;                         // путь в папке (UTF-8, через /)
        std::unordered_map<std::string, int32_t> fileIds;
        std::vector<std::vector<uint8_t>> dirs;

        // записи гостя: кусок 4 КБ -> место в файле statePath и какие из 8 секторов записаны
        struct Slot
        {
            uint32_t slot = 0;
            uint8_t mask = 0;
        };

        std::unordered_map<uint64_t, Slot> overlay;
        std::vector<uint32_t> freeSlots;
        uint32_t slotCount = 0;
        FILE* overlayFile = nullptr;

        // открытые файлы компьютера (последние читавшиеся)
        struct Handle
        {
            int32_t id = -1;
            FILE* f = nullptr;
            uint64_t use = 0;
        };

        Handle handles[8];
        uint64_t useClock = 0;

        // синхронизация: что уже в папке и что ждёт второй проверки
        struct Meta
        {
            uint32_t size = 0, stamp = 0, cluster = 0;
            bool operator==(const Meta& o) const { return size == o.size && stamp == o.stamp && cluster == o.cluster; }
        };

        std::unordered_map<std::string, Meta> known;
        std::unordered_map<std::string, Meta> pending;

        uint64_t fatCacheLba = ~0ull;
        uint8_t fatCache[512] = {};


        std::string MapPath() const { return statePath + ".map"; }

        int32_t FileId(const std::string& rel)
        {
            auto it = fileIds.find(rel);

            if (it != fileIds.end())
            {
                return it->second;
            }

            files.push_back(rel);
            fileIds[rel] = (int32_t)files.size() - 1;
            return (int32_t)files.size() - 1;
        }

        fs::path HostPath(int32_t id) const
        {
            fs::path p = host;

            size_t start = 0;
            const std::string& rel = files[(size_t)id];

            while (start < rel.size())
            {
                size_t slash = rel.find('/', start);
                if (slash == std::string::npos) slash = rel.size();
                if (slash > start) p /= PathOf(rel.substr(start, slash - start));
                start = slash + 1;
            }

            return p;
        }


        bool Build(Node& root, uint64_t hash, int skipped, std::string& message)
        {
            Names(root, true);

            std::error_code ec;
            const uint64_t gb = 1ull << 30;
            fs::space_info space = fs::space(host, ec);
            uint64_t spare = ec ? 4 * gb : std::clamp<uint64_t>(space.available, gb, 16 * gb);

            // размер: занято + свободное место (сколько есть у компьютера, не больше 16 ГБ); предел MBR — 2 ТБ
            uint32_t cs = 4096;
            uint64_t bytes = 0;

            for (int i = 0; i < 4; i++)
            {
                bytes = UsedBytes(root, cs) + spare;
                bytes += (bytes / cs + 2) * 8 + (2 << 20);
                cs = ClusterFor(bytes);
            }

            bytes = UsedBytes(root, cs) + spare;
            bytes += (bytes / cs + 2) * 8 + (2 << 20);

            const uint64_t maxSectors = 0xFFFFFFFFull - PartStart - 64;

            if (UsedBytes(root, cs) / 512 + (UsedBytes(root, cs) / cs) / 64 > maxSectors - 4096)
            {
                message = "Shared folder is larger than 2 TB";
                return false;
            }

            uint64_t sectors64 = std::min<uint64_t>(bytes / 512, maxSectors);
            sectors64 = std::max<uint64_t>(sectors64, (1ull << 30) / 512);

            partSectors = (uint32_t)sectors64;
            spc = cs / 512;

            // FAT с запасом, затем выравнивание начала данных на кластер
            fatSize = (uint32_t)(((uint64_t)partSectors / spc + 2) * 4 + 511) / 512;
            reserved = 32;
            uint64_t data0 = PartStart + reserved + 2ull * fatSize;
            reserved += (uint32_t)((spc - data0 % spc) % spc);
            clusters = (uint32_t)std::min<uint64_t>((partSectors - reserved - 2ull * fatSize) / spc, 0x0FFFFFF5u - 2);
            totalSectors = PartStart + (uint64_t)partSectors;
            serial = (uint32_t)Fnv(0xCBF29CE484222325ull, hostDir.data(), hostDir.size()) | 1;
            hostHash = hash;

            // кластеры: сначала все каталоги, затем файлы
            uint32_t next = 2;
            AllocDirs(root, next);
            AllocFiles(root, "", next);

            if (next - 2 > clusters)
            {
                message = "Shared folder does not fit";
                return false;
            }

            nextFree = next;
            freeCount = clusters - (next - 2);

            // содержимое каталогов
            dirs.clear();
            FillDir(root, nullptr, true);

            // старый файл записей не нужен
            if (overlayFile) fclose(overlayFile);
            overlay.clear();
            freeSlots.clear();
            slotCount = 0;
            overlayFile = OpenHost(PathOf(statePath), L"w+b");

            if (!overlayFile)
            {
                message = "Cannot create " + statePath;
                return false;
            }

            message = "Shared folder " + hostDir + ": " + std::to_string(files.size()) + " files, " +
                std::to_string((uint64_t)clusters * cs >> 20) + " MB disk" +
                (skipped ? ", " + std::to_string(skipped) + " skipped (over 4 GB or bad names)" : "");

            return true;
        }

        void AllocDirs(Node& dir, uint32_t& next)
        {
            dir.clusters = std::max<uint32_t>(1, (dir.entryBytes + ClusterBytes() - 1) / ClusterBytes());
            dir.cluster = next;
            next += dir.clusters;
            chains.push_back({ dir.cluster, dir.clusters });

            for (Node& n : dir.kids)
            {
                if (n.directory)
                {
                    AllocDirs(n, next);
                }
            }
        }

        void AllocFiles(Node& dir, const std::string& rel, uint32_t& next)
        {
            for (Node& n : dir.kids)
            {
                std::string path = rel.empty() ? n.name : rel + "/" + n.name;

                if (n.directory)
                {
                    AllocFiles(n, path, next);
                }
                else if (n.size > 0)
                {
                    n.clusters = (uint32_t)((n.size + ClusterBytes() - 1) / ClusterBytes());
                    n.cluster = next;
                    next += n.clusters;
                    chains.push_back({ n.cluster, n.clusters });
                    extents[n.cluster] = { n.clusters, FileId(path), 0 };
                }
            }
        }

        static void PutShort(uint8_t* e, const std::string& name11, uint8_t attr, uint32_t cluster, uint32_t size, uint32_t stamp)
        {
            std::memcpy(e, name11.data(), 11);
            e[11] = attr;
            W16(e + 14, stamp & 0xFFFF);        // создан
            W16(e + 16, stamp >> 16);
            W16(e + 18, stamp >> 16);           // открыт
            W16(e + 20, cluster >> 16);
            W16(e + 22, stamp & 0xFFFF);        // изменён
            W16(e + 24, stamp >> 16);
            W16(e + 26, cluster & 0xFFFF);
            W32(e + 28, size);
        }

        void FillDir(const Node& dir, const Node* parent, bool root)
        {
            std::vector<uint8_t> data((size_t)dir.clusters * ClusterBytes(), 0);
            uint8_t* e = data.data();

            if (root)
            {
                PutShort(e, "SHARED     ", 0x08, 0, 0, dir.stamp);
                e += 32;
            }
            else
            {
                PutShort(e, ".          ", 0x10, dir.cluster, 0, dir.stamp);
                PutShort(e + 32, "..         ", 0x10, parent && parent->cluster != rootCluster ? parent->cluster : 0, 0, dir.stamp);
                e += 64;
            }

            for (const Node& n : dir.kids)
            {
                if (n.longName)
                {
                    uint8_t sum = ShortSum((const uint8_t*)n.shortName.data());
                    int count = (int)(n.name16.size() + 12) / 13;

                    for (int k = count; k >= 1; k--)
                    {
                        e[0] = (uint8_t)(k | (k == count ? 0x40 : 0));
                        e[11] = 0x0F;
                        e[13] = sum;

                        static const int pos[13] = { 1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30 };

                        for (int j = 0; j < 13; j++)
                        {
                            size_t i = (size_t)(k - 1) * 13 + j;
                            uint32_t ch = i < n.name16.size() ? n.name16[i] : i == n.name16.size() ? 0 : 0xFFFF;
                            W16(e + pos[j], ch);
                        }

                        e += 32;
                    }
                }

                PutShort(e, n.shortName, n.directory ? 0x10 : 0x20, n.cluster, n.directory ? 0 : (uint32_t)n.size, n.stamp);
                e += 32;
            }

            int32_t index = (int32_t)dirs.size();
            dirs.push_back(std::move(data));
            extents[dir.cluster] = { dir.clusters, -1 - index, 0 };

            for (const Node& n : dir.kids)
            {
                if (n.directory)
                {
                    FillDir(n, &dir, false);
                }
            }
        }


        // --- исходный (не записанный гостем) вид секторов ---

        void Mbr(uint8_t* s) const
        {
            std::memset(s, 0, 512);
            W32(s + 440, serial);
            uint8_t* p = s + 446;
            p[1] = 0xFE; p[2] = 0xFF; p[3] = 0xFF;
            p[4] = 0x0C;                        // FAT32 LBA
            p[5] = 0xFE; p[6] = 0xFF; p[7] = 0xFF;
            W32(p + 8, PartStart);
            W32(p + 12, partSectors);
            s[510] = 0x55;
            s[511] = 0xAA;
        }

        void Boot(uint8_t* s) const
        {
            std::memset(s, 0, 512);
            s[0] = 0xEB; s[1] = 0x58; s[2] = 0x90;
            std::memcpy(s + 3, "MSWIN4.1", 8);
            W16(s + 11, 512);
            s[13] = (uint8_t)spc;
            W16(s + 14, reserved);
            s[16] = 2;
            s[21] = 0xF8;
            W16(s + 24, 63);
            W16(s + 26, 255);
            W32(s + 28, PartStart);
            W32(s + 32, partSectors);
            W32(s + 36, fatSize);
            W32(s + 44, rootCluster);
            W16(s + 48, 1);
            W16(s + 50, 6);
            s[64] = 0x80;
            s[66] = 0x29;
            W32(s + 67, serial);
            std::memcpy(s + 71, "SHARED     FAT32   ", 19);
            s[90] = 0xCD; s[91] = 0x18;         // int 18h: не загрузочный
            s[510] = 0x55;
            s[511] = 0xAA;
        }

        void FsInfo(uint8_t* s) const
        {
            std::memset(s, 0, 512);
            W32(s, 0x41615252);
            W32(s + 484, 0x61417272);
            W32(s + 488, freeCount);
            W32(s + 492, nextFree);
            W32(s + 508, 0xAA550000);
        }

        void FatSector(uint32_t k, uint8_t* s) const
        {
            for (uint32_t j = 0; j < 128; j++)
            {
                uint64_t c = (uint64_t)k * 128 + j;
                uint32_t v = 0;

                if (c == 0) v = 0x0FFFFFF8;
                else if (c == 1) v = 0x0FFFFFFF;
                else if (c < (uint64_t)clusters + 2)
                {
                    auto it = std::upper_bound(chains.begin(), chains.end(), std::make_pair((uint32_t)c, 0xFFFFFFFFu));

                    if (it != chains.begin())
                    {
                        --it;

                        if (c < (uint64_t)it->first + it->second)
                        {
                            v = c + 1 == (uint64_t)it->first + it->second ? 0x0FFFFFFF : (uint32_t)c + 1;
                        }
                    }
                }

                W32(s + j * 4, v);
            }
        }

        std::map<uint32_t, Ext>::iterator FindExt(uint32_t c)
        {
            auto it = extents.upper_bound(c);

            if (it == extents.begin())
            {
                return extents.end();
            }

            --it;
            return c < it->first + it->second.count ? it : extents.end();
        }

        FILE* HostFile(int32_t id)
        {
            Handle* victim = &handles[0];

            for (Handle& h : handles)
            {
                if (h.id == id && h.f)
                {
                    h.use = ++useClock;
                    return h.f;
                }

                if (!h.f || h.use < victim->use)
                {
                    victim = &h;
                }
            }

            if (victim->f)
            {
                fclose(victim->f);
            }

            victim->f = OpenHost(HostPath(id), L"rb");
            victim->id = id;
            victim->use = ++useClock;
            return victim->f;
        }

        void CloseHost(int32_t id)
        {
            for (Handle& h : handles)
            {
                if (h.id == id && h.f)
                {
                    fclose(h.f);
                    h.f = nullptr;
                    h.id = -1;
                }
            }
        }

        // исходный вид сектора lba и следующих (не больше max): сколько секторов выдано
        uint32_t BaseRead(uint64_t lba, uint32_t max, uint8_t* out)
        {
            if (lba == 0)
            {
                Mbr(out);
                return 1;
            }

            if (lba < PartStart || lba >= totalSectors)
            {
                std::memset(out, 0, 512);
                return 1;
            }

            uint64_t rel = lba - PartStart;

            if (rel < reserved)
            {
                if (rel == 0 || rel == 6) Boot(out);
                else if (rel == 1 || rel == 7) FsInfo(out);
                else std::memset(out, 0, 512);
                return 1;
            }

            if (rel < reserved + 2ull * fatSize)
            {
                FatSector((uint32_t)((rel - reserved) % fatSize), out);
                return 1;
            }

            uint64_t d = lba - DataStart();
            uint64_t c64 = d / spc + 2;
            uint32_t within = (uint32_t)(d % spc);

            if (c64 >= (uint64_t)clusters + 2)
            {
                std::memset(out, 0, 512);
                return 1;
            }

            uint32_t c = (uint32_t)c64;
            auto it = FindExt(c);

            if (it == extents.end())
            {
                uint32_t n = std::min(max, spc - within);
                std::memset(out, 0, (size_t)n * 512);
                return n;
            }

            const Ext& ext = it->second;
            uint64_t left = (uint64_t)(it->first + ext.count - c) * spc - within;
            uint32_t n = (uint32_t)std::min<uint64_t>({ (uint64_t)max, left, 256 });
            uint64_t offset = ((ext.first + (c - it->first)) * spc + within) * 512;

            if (ext.file < 0)
            {
                const std::vector<uint8_t>& dir = dirs[(size_t)(-1 - ext.file)];
                size_t bytes = (size_t)n * 512;

                std::memset(out, 0, bytes);

                if (offset < dir.size())
                {
                    std::memcpy(out, dir.data() + offset, std::min<size_t>(bytes, dir.size() - (size_t)offset));
                }

                return n;
            }

            FILE* f = HostFile(ext.file);
            size_t got = 0;

            if (f && _fseeki64(f, (long long)offset, SEEK_SET) == 0)
            {
                got = fread(out, 1, (size_t)n * 512, f);
            }

            std::memset(out + got, 0, (size_t)n * 512 - got);
            return n;
        }

        bool OverlayRead(uint64_t lba, uint8_t* out)
        {
            auto it = overlay.find(lba / ChunkSectors);

            if (it == overlay.end() || !(it->second.mask & (1u << (lba % ChunkSectors))))
            {
                return false;
            }

            uint64_t pos = (uint64_t)it->second.slot * ChunkSectors * 512 + (lba % ChunkSectors) * 512;

            if (_fseeki64(overlayFile, (long long)pos, SEEK_SET) != 0 || fread(out, 1, 512, overlayFile) != 512)
            {
                std::memset(out, 0, 512);
            }

            return true;
        }

        void ReadSectors(uint64_t lba, uint32_t count, uint8_t* buffer)
        {
            for (uint32_t i = 0; i < count;)
            {
                uint8_t* out = buffer + (size_t)i * 512;

                if (!overlay.empty() && OverlayRead(lba + i, out))
                {
                    i++;
                    continue;
                }

                uint32_t n = BaseRead(lba + i, count - i, out);

                if (!overlay.empty())
                {
                    for (uint32_t j = 1; j < n; j++)
                    {
                        OverlayRead(lba + i + j, out + (size_t)j * 512);
                    }
                }

                i += n;
            }
        }

        bool WriteSectors(uint64_t lba, uint32_t count, const uint8_t* buffer)
        {
            if (!overlayFile)
            {
                return false;
            }

            for (uint32_t i = 0; i < count;)
            {
                uint64_t s = lba + i;
                uint64_t chunk = s / ChunkSectors;
                uint32_t index = (uint32_t)(s % ChunkSectors);
                uint32_t n = std::min<uint32_t>(count - i, ChunkSectors - index);

                auto it = overlay.find(chunk);

                if (it == overlay.end())
                {
                    Slot slot;

                    if (!freeSlots.empty())
                    {
                        slot.slot = freeSlots.back();
                        freeSlots.pop_back();
                    }
                    else
                    {
                        slot.slot = slotCount++;
                    }

                    it = overlay.emplace(chunk, slot).first;
                }

                uint64_t pos = (uint64_t)it->second.slot * ChunkSectors * 512 + (uint64_t)index * 512;

                if (_fseeki64(overlayFile, (long long)pos, SEEK_SET) != 0 ||
                    fwrite(buffer + (size_t)i * 512, 512, n, overlayFile) != n)
                {
                    return false;
                }

                it->second.mask |= (uint8_t)(((1u << n) - 1) << index);
                i += n;
            }

            return true;
        }

        void DropCluster(uint32_t c)
        {
            if (overlay.empty())
            {
                return;
            }

            uint64_t chunk = LbaOf(c) / ChunkSectors;

            for (uint32_t k = 0; k < spc / ChunkSectors; k++)
            {
                auto it = overlay.find(chunk + k);

                if (it != overlay.end())
                {
                    freeSlots.push_back(it->second.slot);
                    overlay.erase(it);
                }
            }
        }

        bool ClusterInOverlay(uint32_t c) const
        {
            if (overlay.empty())
            {
                return false;
            }

            uint64_t chunk = LbaOf(c) / ChunkSectors;

            for (uint32_t k = 0; k < spc / ChunkSectors; k++)
            {
                if (overlay.count(chunk + k))
                {
                    return true;
                }
            }

            return false;
        }

        void Unmap(uint32_t c0, uint32_t n)
        {
            uint32_t c1 = c0 + n;
            auto it = extents.upper_bound(c0);

            if (it != extents.begin())
            {
                --it;
            }

            while (it != extents.end() && it->first < c1)
            {
                uint32_t s = it->first;
                Ext e = it->second;

                if (s + e.count <= c0)
                {
                    ++it;
                    continue;
                }

                it = extents.erase(it);

                if (s < c0)
                {
                    extents[s] = { c0 - s, e.file, e.first };
                }

                if (s + e.count > c1)
                {
                    extents[c1] = { s + e.count - c1, e.file, e.first + (c1 - s) };
                }

                it = extents.upper_bound(c0);
            }
        }

        uint32_t FatGet(uint32_t c)
        {
            uint64_t lba = PartStart + reserved + c / 128;

            if (lba != fatCacheLba)
            {
                ReadSectors(lba, 1, fatCache);
                fatCacheLba = lba;
            }

            return R32(fatCache + (c % 128) * 4) & 0x0FFFFFFF;
        }

        struct DirEnt
        {
            std::string name;
            bool directory = false;
            uint32_t size = 0, cluster = 0, stamp = 0;
        };

        // каталог как его видит гость (с длинными именами)
        void ListDir(uint32_t cluster, std::vector<DirEnt>& out)
        {
            std::vector<uint8_t> data(ClusterBytes());
            std::vector<char16_t> lfn;
            int lfnCount = 0;
            uint8_t lfnSum = 0;
            uint32_t c = cluster;

            for (int guard = 0; guard < 65536 && c >= 2 && c < clusters + 2; guard++)
            {
                ReadSectors(LbaOf(c), spc, data.data());
                fatCacheLba = ~0ull;

                for (size_t off = 0; off < data.size(); off += 32)
                {
                    const uint8_t* e = data.data() + off;

                    if (e[0] == 0)
                    {
                        return;
                    }

                    if (e[0] == 0xE5)
                    {
                        lfnCount = 0;
                        continue;
                    }

                    if (e[11] == 0x0F)
                    {
                        int ord = e[0] & 0x3F;

                        if (e[0] & 0x40)
                        {
                            lfnCount = ord;
                            lfnSum = e[13];
                            lfn.assign((size_t)ord * 13, 0);
                        }

                        if (ord >= 1 && ord <= lfnCount && e[13] == lfnSum)
                        {
                            static const int pos[13] = { 1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30 };

                            for (int j = 0; j < 13; j++)
                            {
                                lfn[(size_t)(ord - 1) * 13 + j] = (char16_t)R16(e + pos[j]);
                            }
                        }

                        continue;
                    }

                    if (e[11] & 0x08)
                    {
                        lfnCount = 0;
                        continue;
                    }

                    DirEnt d;

                    if (lfnCount && ShortSum(e) == lfnSum)
                    {
                        std::u16string s;

                        for (char16_t ch : lfn)
                        {
                            if (ch == 0 || ch == 0xFFFF) break;
                            s += ch;
                        }

                        d.name = FromUtf16(s);
                    }
                    else
                    {
                        // короткое имя; Windows NT хранит строчные буквы флагами (байт 12)
                        std::string base((const char*)e, 8), ext((const char*)e + 8, 3);
                        base.erase(base.find_last_not_of(' ') + 1);
                        ext.erase(ext.find_last_not_of(' ') == std::string::npos ? 0 : ext.find_last_not_of(' ') + 1);
                        if (!base.empty() && (uint8_t)base[0] == 0x05) base[0] = (char)0xE5;
                        if (e[12] & 0x08) for (char& ch : base) ch = (char)std::tolower((uint8_t)ch);
                        if (e[12] & 0x10) for (char& ch : ext) ch = (char)std::tolower((uint8_t)ch);
                        d.name = ext.empty() ? base : base + "." + ext;
                    }

                    lfnCount = 0;

                    if (d.name.empty() || d.name == "." || d.name == "..")
                    {
                        continue;
                    }

                    d.directory = (e[11] & 0x10) != 0;
                    d.size = R32(e + 28);
                    d.cluster = (R16(e + 20) << 16) | R16(e + 26);
                    d.stamp = (R16(e + 24) << 16) | R16(e + 22);
                    out.push_back(std::move(d));
                }

                c = FatGet(c);
            }
        }

        // обход диска: remember — только запомнить, что есть; иначе перенести изменённое в папку
        void Walk(uint32_t cluster, const std::string& rel, const fs::path& dir, bool force, bool remember,
            int* written, bool* pendingAny, int depth)
        {
            std::vector<DirEnt> entries;

            ListDir(cluster, entries);

            std::error_code ec;

            for (const DirEnt& e : entries)
            {
                std::u16string check;

                if (!ValidName(e.name, check))
                {
                    continue;
                }

                std::string path = rel.empty() ? e.name : rel + "/" + e.name;
                fs::path target = dir / PathOf(e.name);

                if (e.directory)
                {
                    if (depth < 32 && e.cluster >= 2)
                    {
                        if (!remember)
                        {
                            fs::create_directories(target, ec);
                        }

                        Walk(e.cluster, path, target, force, remember, written, pendingAny, depth + 1);
                    }

                    continue;
                }

                Meta meta{ e.size, e.stamp, e.cluster };

                if (remember)
                {
                    known[path] = meta;
                    continue;
                }

                auto k = known.find(path);

                if (k != known.end() && k->second == meta)
                {
                    pending.erase(path);
                    continue;
                }

                // гость ещё пишет файл — перенести, когда перестанет меняться
                if (!force)
                {
                    auto p = pending.find(path);

                    if (p == pending.end() || !(p->second == meta))
                    {
                        pending[path] = meta;
                        *pendingAny = true;
                        continue;
                    }
                }

                pending.erase(path);

                bool copied = false;

                // не вышло (файл занят на компьютере, на его месте каталог) — до следующего изменения гостем
                WriteBack(path, target, e, copied);
                known[path] = meta;

                if (copied)
                {
                    (*written)++;
                }
            }
        }

        // перенести файл гостя в папку и связать его кластеры с файлом компьютера (место записей освобождается)
        bool WriteBack(const std::string& rel, const fs::path& target, const DirEnt& e, bool& copied)
        {
            const uint32_t cs = ClusterBytes();
            uint32_t count = (uint32_t)(((uint64_t)e.size + cs - 1) / cs);
            std::vector<uint32_t> chain;
            uint32_t c = e.cluster;

            chain.reserve(count);

            for (uint32_t i = 0; i < count; i++)
            {
                if (c < 2 || c >= clusters + 2)
                {
                    return false;
                }

                chain.push_back(c);

                if (i + 1 < count)
                {
                    c = FatGet(c);
                }
            }

            int32_t id = FileId(rel);
            std::error_code ec;

            // уже то же самое (гость поменял только время)
            uint64_t hostSize = fs::file_size(target, ec);
            bool same = !ec && hostSize == e.size;

            for (uint32_t i = 0; i < count && same; i++)
            {
                auto it = FindExt(chain[i]);
                same = it != extents.end() && it->second.file == id && it->second.first + (chain[i] - it->first) == i &&
                    !ClusterInOverlay(chain[i]);
            }

            if (same)
            {
                return true;
            }

            // во временный файл, затем замена (старое содержимое ещё нужно для чтения)
            fs::path tmp = target;
            tmp += TmpSuffix;

            FILE* out = OpenHost(tmp, L"wb");

            if (!out)
            {
                return false;
            }

            std::vector<uint8_t> buffer(cs);
            bool ok = true;

            for (uint32_t i = 0; i < count && ok; i++)
            {
                ReadSectors(LbaOf(chain[i]), spc, buffer.data());
                size_t n = (size_t)std::min<uint64_t>(cs, (uint64_t)e.size - (uint64_t)i * cs);
                ok = fwrite(buffer.data(), 1, n, out) == n;
            }

            ok = fclose(out) == 0 && ok;

            if (!ok)
            {
                fs::remove(tmp, ec);
                return false;
            }

            // другие кластеры, связанные с этим файлом компьютера (старые копии у гостя): их данные — в записи,
            // иначе после замены файла они изменятся
            std::unordered_set<uint32_t> inChain(chain.begin(), chain.end());
            std::vector<std::pair<uint32_t, uint32_t>> drop;

            for (const auto& x : extents)
            {
                if (x.second.file == id)
                {
                    drop.push_back({ x.first, x.second.count });
                }
            }

            for (const auto& r : drop)
            {
                for (uint32_t k = 0; k < r.second; k++)
                {
                    uint32_t cl = r.first + k;

                    if (inChain.count(cl))
                    {
                        continue;
                    }

                    if (FatGet(cl) != 0)
                    {
                        ReadSectors(LbaOf(cl), spc, buffer.data());
                        WriteSectors(LbaOf(cl), spc, buffer.data());
                    }

                    Unmap(cl, 1);
                }
            }

            CloseHost(id);
            fs::rename(tmp, target, ec);

            if (ec)
            {
                fs::remove(tmp, ec);
                return false;
            }

            // кластеры файла -> файл компьютера, записи гостя в них больше не нужны
            for (uint32_t i = 0; i < count;)
            {
                uint32_t j = i + 1;

                while (j < count && chain[j] == chain[j - 1] + 1)
                {
                    j++;
                }

                Unmap(chain[i], j - i);
                extents[chain[i]] = { j - i, id, i };

                for (uint32_t k = i; k < j; k++)
                {
                    DropCluster(chain[k]);
                }

                i = j;
            }

            fatCacheLba = ~0ull;
            copied = true;
            return true;
        }


        // --- описание диска между запусками (тот же диск, если папка не менялась) ---

        void Save()
        {
            if (!overlayFile || statePath.empty())
            {
                return;
            }

            // отпечаток папки сейчас (после переноса файлов гостя)
            Node root;
            int skipped = 0;
            uint64_t hash = 0xCBF29CE484222325ull;
            Scan(host, "", root, hash, skipped, 0);

            // файл записей: только занятые места, подряд
            std::string newPath = statePath + ".new";
            FILE* compact = OpenHost(PathOf(newPath), L"wb");

            if (!compact)
            {
                return;
            }

            std::vector<uint8_t> chunk(ChunkSectors * 512);
            std::vector<std::pair<uint64_t, Slot>> slots(overlay.begin(), overlay.end());
            std::sort(slots.begin(), slots.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
            bool ok = true;

            for (size_t i = 0; i < slots.size() && ok; i++)
            {
                std::memset(chunk.data(), 0, chunk.size());

                ok = _fseeki64(overlayFile, (long long)slots[i].second.slot * (long long)chunk.size(), SEEK_SET) == 0;
                size_t got = ok ? fread(chunk.data(), 1, chunk.size(), overlayFile) : 0;
                (void)got;
                ok = ok && fwrite(chunk.data(), 1, chunk.size(), compact) == chunk.size();
                slots[i].second.slot = (uint32_t)i;
            }

            ok = fclose(compact) == 0 && ok;
            fclose(overlayFile);
            overlayFile = nullptr;

            std::error_code ec;

            if (!ok)
            {
                fs::remove(PathOf(newPath), ec);
                return;
            }

            fs::rename(PathOf(newPath), PathOf(statePath), ec);

            if (ec)
            {
                return;
            }

            Out o;
            o.Bytes("DMBXSHF1", 8);
            o.Str(hostDir);
            o.U64(hash);
            o.U64(totalSectors);
            o.U32(partSectors); o.U32(spc); o.U32(reserved); o.U32(fatSize); o.U32(clusters);
            o.U32(rootCluster); o.U32(freeCount); o.U32(nextFree); o.U32(serial);

            o.U64(chains.size());
            for (const auto& c : chains) { o.U32(c.first); o.U32(c.second); }

            o.U64(files.size());
            for (const std::string& f : files) o.Str(f);

            o.U64(extents.size());
            for (const auto& x : extents) { o.U32(x.first); o.U32(x.second.count); o.U32((uint32_t)x.second.file); o.U64(x.second.first); }

            o.U64(dirs.size());
            for (const auto& d : dirs) o.Bytes(d.data(), d.size());

            o.U64(slots.size());
            for (const auto& s : slots) { o.U64(s.first); o.U32(s.second.slot); o.U32(s.second.mask); }

            o.Bytes("END!", 4);

            FILE* f = OpenHost(PathOf(MapPath()), L"wb");

            if (f)
            {
                bool w = fwrite(o.b.data(), 1, o.b.size(), f) == o.b.size();

                if (fclose(f) != 0 || !w)
                {
                    fs::remove(PathOf(MapPath()), ec);
                }
            }
        }

        bool Load(uint64_t hash)
        {
            In in;
            std::error_code ec;

            {
                FILE* f = OpenHost(PathOf(MapPath()), L"rb");

                if (!f)
                {
                    return false;
                }

                uint8_t buf[65536];
                size_t n;

                while ((n = fread(buf, 1, sizeof(buf), f)) > 0)
                {
                    in.b.insert(in.b.end(), buf, buf + n);
                }

                fclose(f);
            }

            // описание годится на один запуск: если машина упадёт, не выключившись, — в следующий раз диск соберётся заново
            fs::remove(PathOf(MapPath()), ec);

            std::vector<uint8_t> magic;
            in.Bytes(magic);

            if (!in.ok || magic.size() != 8 || std::memcmp(magic.data(), "DMBXSHF1", 8) != 0 || in.Str() != hostDir || in.U64() != hash)
            {
                return false;
            }

            totalSectors = in.U64();
            partSectors = in.U32(); spc = in.U32(); reserved = in.U32(); fatSize = in.U32(); clusters = in.U32();
            rootCluster = in.U32(); freeCount = in.U32(); nextFree = in.U32(); serial = in.U32();

            if (!in.ok || spc < ChunkSectors || spc > 64 || (spc & (spc - 1)) || clusters < 65525)
            {
                return false;
            }

            for (uint64_t i = 0, n = in.U64(); in.ok && i < n; i++) { uint32_t a = in.U32(); uint32_t b = in.U32(); chains.push_back({ a, b }); }

            for (uint64_t i = 0, n = in.U64(); in.ok && i < n; i++)
            {
                files.push_back(in.Str());
                fileIds[files.back()] = (int32_t)files.size() - 1;
            }

            for (uint64_t i = 0, n = in.U64(); in.ok && i < n; i++)
            {
                uint32_t s = in.U32();
                Ext e;
                e.count = in.U32();
                e.file = (int32_t)in.U32();
                e.first = in.U64();
                extents[s] = e;
            }

            for (uint64_t i = 0, n = in.U64(); in.ok && i < n; i++)
            {
                dirs.emplace_back();
                in.Bytes(dirs.back());
            }

            for (uint64_t i = 0, n = in.U64(); in.ok && i < n; i++)
            {
                uint64_t chunk = in.U64();
                Slot s;
                s.slot = in.U32();
                s.mask = (uint8_t)in.U32();
                overlay[chunk] = s;
                slotCount = std::max(slotCount, s.slot + 1);
            }

            std::vector<uint8_t> end;
            in.Bytes(end);

            bool valid = in.ok && end.size() == 4 && std::memcmp(end.data(), "END!", 4) == 0;

            for (const auto& x : extents)
            {
                valid = valid && (x.second.file >= 0 ? (size_t)x.second.file < files.size() : (size_t)(-1 - x.second.file) < dirs.size());
            }

            overlayFile = valid ? OpenHost(PathOf(statePath), L"r+b") : nullptr;

            if (!overlayFile)
            {
                chains.clear(); files.clear(); fileIds.clear(); extents.clear(); dirs.clear(); overlay.clear(); slotCount = 0;
                return false;
            }

            hostHash = hash;
            return true;
        }
    };

    SharedFat* SharedOf(PcDisk& disk)
    {
        return dynamic_cast<SharedFat*>(disk.Image());
    }
}



std::unique_ptr<PcImageFormat> OpenSharedFolder(const std::string& hostDir, const std::string& statePath, std::string& message)
{
    // прежняя схема собирала копию папки в образ (shared.img) — он больше не нужен
    std::error_code ec;
    fs::path state = PathOf(statePath);
    fs::path old = state.parent_path() / "shared.img";

    if (state.filename() != "shared.img")
    {
        fs::remove(old, ec);
        fs::remove(fs::path(old) += ".host", ec);
    }

    auto fat = std::make_unique<SharedFat>();

    if (!fat->Open(hostDir, statePath, message))
    {
        return nullptr;
    }

    return fat;
}


bool SyncSharedDisk(PcDisk& disk, std::string& message, bool force)
{
    SharedFat* fat = SharedOf(disk);

    if (!fat)
    {
        message = "Not a shared folder disk";
        return false;
    }

    int written = 0;
    fat->Sync(force, written);
    message = "Shared folder: " + std::to_string(written) + " files copied back";
    return true;
}


bool SharedSyncPending(PcDisk& disk)
{
    SharedFat* fat = SharedOf(disk);

    return fat && fat->morePending;
}
