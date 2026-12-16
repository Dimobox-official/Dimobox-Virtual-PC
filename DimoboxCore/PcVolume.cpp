#include "PcVolume.h"
#include "PcDisk.h"
#include "Disk.h"
#include "FileSystem.h"

#include <algorithm>
#include <map>
#include <cctype>
#include <array>
#include <cstring>
#include <ctime>


namespace
{

    std::string Upper(std::string s)
    {
        for (char& c : s)
        {
            c = (char)std::toupper((unsigned char)c);
        }

        return s;
    }


    uint16_t Le16(const uint8_t* p) { return (uint16_t)(p[0] | (p[1] << 8)); }

    uint32_t Le32(const uint8_t* p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }

    void Put16(uint8_t* p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }

    void Put32(uint8_t* p, uint32_t v) { Put16(p, v); Put16(p + 2, v >> 16); }


    std::string SizeText(uint64_t bytes)
    {
        if (bytes >= 1024ull * 1024 * 1024)
        {
            return std::to_string(bytes / (1024ull * 1024 * 1024)) + " GB";
        }

        if (bytes >= 1024 * 1024)
        {
            return std::to_string(bytes / (1024 * 1024)) + " MB";
        }

        return std::to_string(bytes / 1024) + " KB";
    }



    // ============================================================
    // FAT12 / FAT16 / FAT32
    // ============================================================

    void AppendUtf8(std::string& out, uint16_t ch)
    {
        if (ch < 0x80)
        {
            out += (char)ch;
        }
        else if (ch < 0x800)
        {
            out += (char)(0xC0 | (ch >> 6));
            out += (char)(0x80 | (ch & 0x3F));
        }
        else
        {
            out += (char)(0xE0 | (ch >> 12));
            out += (char)(0x80 | ((ch >> 6) & 0x3F));
            out += (char)(0x80 | (ch & 0x3F));
        }
    }

    // UTF-8 -> UTF-16 (только BMP; неверные байты — '_')
    std::vector<uint16_t> Utf16(const std::string& text)
    {
        std::vector<uint16_t> out;

        for (size_t i = 0; i < text.size();)
        {
            uint8_t c = (uint8_t)text[i];

            if (c < 0x80)
            {
                out.push_back(c);
                i++;
            }
            else if ((c & 0xE0) == 0xC0 && i + 1 < text.size())
            {
                out.push_back((uint16_t)(((c & 0x1F) << 6) | (text[i + 1] & 0x3F)));
                i += 2;
            }
            else if ((c & 0xF0) == 0xE0 && i + 2 < text.size())
            {
                out.push_back((uint16_t)(((c & 0x0F) << 12) | ((text[i + 1] & 0x3F) << 6) | (text[i + 2] & 0x3F)));
                i += 3;
            }
            else
            {
                out.push_back('_');
                i += (c & 0xF8) == 0xF0 ? 4 : 1;
            }
        }

        return out;
    }


    class FatVolume : public PcVolume
    {

    public:

        FatVolume(PcDisk& d, uint64_t start) : disk(d), base(start) {}

        bool Init()
        {
            uint8_t bs[512];

            if (!disk.Read(base, 1, bs) || bs[510] != 0x55 || bs[511] != 0xAA)
            {
                // старые дискеты DOS бывают без подписи: проверяем BPB ниже
                if (!disk.Read(base, 1, bs))
                {
                    return false;
                }
            }

            bytesPerSector = Le16(bs + 11);
            sectorsPerCluster = bs[13];
            reserved = Le16(bs + 14);
            fats = bs[16];
            rootEntries = Le16(bs + 17);

            uint32_t total = Le16(bs + 19);

            if (total == 0)
            {
                total = Le32(bs + 32);
            }

            fatSize = Le16(bs + 22);

            if (fatSize == 0)
            {
                fatSize = Le32(bs + 36);
            }

            if (bytesPerSector != 512 || sectorsPerCluster == 0 || (sectorsPerCluster & (sectorsPerCluster - 1)) ||
                fats == 0 || fats > 2 || reserved == 0 || fatSize == 0 || total == 0)
            {
                return false;
            }

            rootSectors = (rootEntries * 32 + 511) / 512;
            fatStart = base + reserved;
            rootStart = fatStart + (uint64_t)fats * fatSize;
            dataStart = rootStart + rootSectors;

            uint64_t dataSectors = total - (reserved + (uint64_t)fats * fatSize + rootSectors);

            clusters = (uint32_t)(dataSectors / sectorsPerCluster);

            bits = clusters < 4085 ? 12 : (clusters < 65525 ? 16 : 32);

            rootCluster = bits == 32 ? Le32(bs + 44) : 0;

            totalBytes = (uint64_t)total * 512;

            // FAT целиком в памяти: дискеты и диски до нескольких ГБ — это мегабайты
            fat.resize((size_t)fatSize * 512);

            return disk.Read(fatStart, fatSize, fat.data());
        }

        std::string Describe() override
        {
            return "FAT" + std::to_string(bits) + ", " + SizeText(totalBytes) +
                (disk.readOnly ? ", read-only" : "");
        }

        bool ReadOnly() override { return disk.readOnly; }

        bool List(const std::string& path, std::vector<PcFileEntry>& out) override
        {
            Dir dir;

            if (!OpenDir(path, dir))
            {
                return false;
            }

            out.clear();

            std::vector<Entry> entries;

            ReadEntries(dir, entries);

            for (const Entry& e : entries)
            {
                out.push_back({ e.name, e.directory, e.size, e.stamp, e.cluster });
            }

            return true;
        }

        bool IsDirectory(const std::string& path) override
        {
            Dir dir;

            return OpenDir(path, dir);
        }

        bool ReadFile(const std::string& path, std::vector<uint8_t>& data) override
        {
            Entry e;

            if (!Find(path, e) || e.directory)
            {
                return false;
            }

            data.clear();
            data.reserve(e.size);

            std::vector<uint8_t> cluster(ClusterBytes());

            uint32_t c = e.cluster;

            while (data.size() < e.size && c >= 2 && c < 0x0FFFFFF0)
            {
                if (!ReadCluster(c, cluster.data()))
                {
                    return false;
                }

                size_t n = std::min<size_t>(cluster.size(), e.size - data.size());

                data.insert(data.end(), cluster.begin(), cluster.begin() + (long long)n);

                c = Next(c);
            }

            return data.size() == e.size;
        }

        bool WriteFile(const std::string& path, const std::vector<uint8_t>& data) override
        {
            if (disk.readOnly)
            {
                return false;
            }

            std::vector<std::string> parts = SplitPath(path);

            if (parts.empty())
            {
                return false;
            }

            std::string name = parts.back();

            parts.pop_back();

            Dir dir;

            if (!OpenDirParts(parts, dir))
            {
                return false;
            }

            // старый файл с тем же именем — освобождаем
            std::vector<Entry> entries;

            ReadEntries(dir, entries);

            for (const Entry& e : entries)
            {
                if (Upper(e.name) == Upper(name) || Upper(e.shortName) == Upper(name))
                {
                    if (e.directory)
                    {
                        return false;
                    }

                    FreeChain(e.cluster);
                    MarkDeleted(e);
                }
            }

            // кластеры под данные
            uint32_t perCluster = ClusterBytes();
            uint32_t needed = (uint32_t)((data.size() + perCluster - 1) / perCluster);

            uint32_t first = 0;
            uint32_t prev = 0;

            std::vector<uint8_t> cluster(perCluster);

            for (uint32_t i = 0; i < needed; i++)
            {
                uint32_t c = Allocate();

                if (!c)
                {
                    FreeChain(first);
                    FlushFat();
                    return false;
                }

                if (prev)
                {
                    SetFat(prev, c);
                }
                else
                {
                    first = c;
                }

                prev = c;

                std::fill(cluster.begin(), cluster.end(), (uint8_t)0);

                size_t offset = (size_t)i * perCluster;
                size_t n = std::min<size_t>(perCluster, data.size() - offset);

                std::memcpy(cluster.data(), data.data() + offset, n);

                if (!WriteCluster(c, cluster.data()))
                {
                    return false;
                }
            }

            uint8_t entry[32] = {};

            ShortName(dir, name, entry);

            entry[11] = 0x20;
            Stamp(entry);
            Put16(entry + 20, first >> 16);
            Put16(entry + 26, first & 0xFFFF);
            Put32(entry + 28, (uint32_t)data.size());

            bool ok = AddNamed(dir, name, entry);

            FlushFat();

            return ok;
        }

        bool Remove(const std::string& path) override
        {
            if (disk.readOnly)
            {
                return false;
            }

            Entry e;

            if (!Find(path, e))
            {
                return false;
            }

            if (e.directory)
            {
                Dir dir;

                dir.root = false;
                dir.cluster = e.cluster;

                std::vector<Entry> inside;

                ReadEntries(dir, inside);

                if (!inside.empty())
                {
                    return false;   // только пустые папки
                }
            }

            FreeChain(e.cluster);
            MarkDeleted(e);
            FlushFat();

            return true;
        }

        bool MakeDirectory(const std::string& path) override
        {
            if (disk.readOnly)
            {
                return false;
            }

            std::vector<std::string> parts = SplitPath(path);

            if (parts.empty())
            {
                return false;
            }

            std::string name = parts.back();

            parts.pop_back();

            Dir parent;

            if (!OpenDirParts(parts, parent))
            {
                return false;
            }

            Entry existing;

            if (Find(path, existing))
            {
                return false;
            }

            uint32_t c = Allocate();

            if (!c)
            {
                return false;
            }

            std::vector<uint8_t> cluster(ClusterBytes(), 0);

            // "." и ".."
            std::memset(cluster.data(), ' ', 11);
            cluster[0] = '.';
            cluster[11] = 0x10;
            Stamp(cluster.data());
            Put16(cluster.data() + 20, c >> 16);
            Put16(cluster.data() + 26, c & 0xFFFF);

            std::memset(cluster.data() + 32, ' ', 11);
            cluster[32] = '.';
            cluster[33] = '.';
            cluster[32 + 11] = 0x10;
            Stamp(cluster.data() + 32);

            uint32_t parentCluster = parent.root ? 0 : parent.cluster;

            if (bits == 32 && parentCluster == rootCluster)
            {
                parentCluster = 0;
            }

            Put16(cluster.data() + 32 + 20, parentCluster >> 16);
            Put16(cluster.data() + 32 + 26, parentCluster & 0xFFFF);

            if (!WriteCluster(c, cluster.data()))
            {
                return false;
            }

            uint8_t entry[32] = {};

            ShortName(parent, name, entry);

            entry[11] = 0x10;
            Stamp(entry);
            Put16(entry + 20, c >> 16);
            Put16(entry + 26, c & 0xFFFF);

            bool ok = AddNamed(parent, name, entry);

            FlushFat();

            return ok;
        }


    private:

        PcDisk& disk;
        uint64_t base;

        uint32_t bytesPerSector = 512;
        uint32_t sectorsPerCluster = 1;
        uint32_t reserved = 1;
        uint32_t fats = 2;
        uint32_t rootEntries = 0;
        uint32_t fatSize = 0;
        uint32_t rootSectors = 0;
        uint32_t clusters = 0;
        uint32_t rootCluster = 0;
        int bits = 12;
        uint64_t fatStart = 0;
        uint64_t rootStart = 0;
        uint64_t dataStart = 0;
        uint64_t totalBytes = 0;

        std::vector<uint8_t> fat;
        bool fatDirty = false;
        bool batch = false;         // Batch(true): FlushFat — только при Batch(false)
        uint32_t freeHint = 2;      // поиск свободного кластера — с места прошлого (было с 2: квадратично на больших файлах)

        // каталог: корень FAT12/16 (фиксированная область) или цепочка кластеров
        struct Dir
        {
            bool root = true;
            uint32_t cluster = 0;
        };

        struct Entry
        {
            std::string name;
            std::string shortName;
            bool directory = false;
            uint32_t size = 0;
            uint32_t cluster = 0;
            uint32_t stamp = 0;     // дата << 16 | время изменения
            // где лежит запись (и записи длинного имени перед ней)
            std::vector<uint64_t> sectors;
            std::vector<uint32_t> offsets;
        };

        // при пакетной записи: разобранные каталоги (сбрасываются при добавлении/удалении в них) и место конца записей —
        // иначе на каждый файл каталог читался и разбирался 2–3 раза (тысячи файлов в папке — квадратично)
        std::map<uint32_t, std::vector<Entry>> dirCache;
        std::map<uint32_t, size_t> dirFreeHint;
        static uint32_t DirKey(const Dir& d) { return d.root ? 0u : d.cluster; }
        size_t lastAddStart = 0;            // AddEntries: первое место добавленных записей
        std::vector<uint64_t> lastAddSectors;

        uint32_t ClusterBytes() const { return sectorsPerCluster * 512; }

        uint64_t ClusterLba(uint32_t c) const { return dataStart + (uint64_t)(c - 2) * sectorsPerCluster; }

        bool ReadCluster(uint32_t c, uint8_t* out) { return disk.Read(ClusterLba(c), sectorsPerCluster, out); }

        bool WriteCluster(uint32_t c, const uint8_t* in) { return disk.Write(ClusterLba(c), sectorsPerCluster, in); }

        uint32_t Next(uint32_t c) const
        {
            switch (bits)
            {
            case 12:
            {
                uint32_t off = c + c / 2;
                uint32_t v = Le16(&fat[off]);
                v = (c & 1) ? (v >> 4) : (v & 0xFFF);
                return v >= 0xFF8 ? 0x0FFFFFFF : v;
            }

            case 16:
            {
                uint32_t v = Le16(&fat[c * 2]);
                return v >= 0xFFF8 ? 0x0FFFFFFF : v;
            }

            default:
                return Le32(&fat[c * 4]) & 0x0FFFFFFF;
            }
        }

        void SetFat(uint32_t c, uint32_t value)
        {
            fatDirty = true;

            switch (bits)
            {
            case 12:
            {
                uint32_t off = c + c / 2;
                uint32_t v = Le16(&fat[off]);

                value &= 0xFFF;

                v = (c & 1) ? ((v & 0x000F) | (value << 4)) : ((v & 0xF000) | value);

                Put16(&fat[off], v);
                break;
            }

            case 16:
                Put16(&fat[c * 2], value & 0xFFFF);
                break;

            default:
                Put32(&fat[c * 4], (Le32(&fat[c * 4]) & 0xF0000000) | (value & 0x0FFFFFFF));
                break;
            }
        }

        uint32_t EndMark() const { return bits == 12 ? 0xFFF : (bits == 16 ? 0xFFFF : 0x0FFFFFFF); }

        uint32_t Allocate()
        {
            if (freeHint < 2 || freeHint >= clusters + 2) freeHint = 2;

            for (uint32_t k = 0; k < clusters; k++)
            {
                uint32_t c = freeHint + k;
                if (c >= clusters + 2) c -= clusters;

                if (Next(c) == 0)
                {
                    SetFat(c, EndMark());
                    freeHint = c + 1;
                    return c;
                }
            }

            return 0;
        }

        void Batch(bool on) override
        {
            batch = on;
            if (!on) FlushFat();
        }

        void FreeChain(uint32_t c)
        {
            int guard = 0;

            while (c >= 2 && c < clusters + 2 && guard++ < 1000000)
            {
                uint32_t next = Next(c);

                SetFat(c, 0);

                c = next;
            }
        }

        void FlushFat()
        {
            if (!fatDirty || batch)
            {
                return;
            }

            for (uint32_t i = 0; i < fats; i++)
            {
                disk.Write(fatStart + (uint64_t)i * fatSize, fatSize, fat.data());
            }

            disk.Flush();

            fatDirty = false;
        }

        // сектора каталога по порядку
        std::vector<uint64_t> DirSectors(const Dir& dir)
        {
            std::vector<uint64_t> list;

            if (dir.root && bits != 32)
            {
                for (uint32_t i = 0; i < rootSectors; i++)
                {
                    list.push_back(rootStart + i);
                }

                return list;
            }

            uint32_t c = dir.root ? rootCluster : dir.cluster;
            int guard = 0;

            while (c >= 2 && c < clusters + 2 && guard++ < 65536)
            {
                for (uint32_t i = 0; i < sectorsPerCluster; i++)
                {
                    list.push_back(ClusterLba(c) + i);
                }

                c = Next(c);
            }

            return list;
        }

        void ReadEntries(const Dir& dir, std::vector<Entry>& out)
        {
            if (batch)
            {
                auto it = dirCache.find(DirKey(dir));

                if (it != dirCache.end())
                {
                    out = it->second;
                    return;
                }

                ReadEntriesRaw(dir, out);
                dirCache[DirKey(dir)] = out;
                return;
            }

            ReadEntriesRaw(dir, out);
        }

        void ReadEntriesRaw(const Dir& dir, std::vector<Entry>& out)
        {
            out.clear();

            std::vector<uint64_t> sectors = DirSectors(dir);

            std::string longName;
            std::vector<uint64_t> lfnSectors;
            std::vector<uint32_t> lfnOffsets;

            uint8_t buf[512];

            for (uint64_t s : sectors)
            {
                if (!disk.Read(s, 1, buf))
                {
                    return;
                }

                for (uint32_t off = 0; off < 512; off += 32)
                {
                    const uint8_t* e = buf + off;

                    if (e[0] == 0x00)
                    {
                        return;
                    }

                    if (e[0] == 0xE5)
                    {
                        longName.clear();
                        lfnSectors.clear();
                        lfnOffsets.clear();
                        continue;
                    }

                    if (e[11] == 0x0F)
                    {
                        // часть длинного имени (UTF-16 -> UTF-8)
                        std::string part;
                        const int pos[13] = { 1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30 };

                        for (int p : pos)
                        {
                            uint16_t ch = Le16(e + p);

                            if (ch == 0 || ch == 0xFFFF)
                            {
                                break;
                            }

                            AppendUtf8(part, ch);
                        }

                        longName = part + longName;
                        lfnSectors.push_back(s);
                        lfnOffsets.push_back(off);
                        continue;
                    }

                    if (e[11] & 0x08)
                    {
                        longName.clear();
                        lfnSectors.clear();
                        lfnOffsets.clear();
                        continue;   // метка тома
                    }

                    std::string base8((const char*)e, 8);
                    std::string ext((const char*)e + 8, 3);

                    while (!base8.empty() && base8.back() == ' ') base8.pop_back();
                    while (!ext.empty() && ext.back() == ' ') ext.pop_back();

                    std::string shortName = ext.empty() ? base8 : base8 + "." + ext;

                    if (shortName == "." || shortName == "..")
                    {
                        longName.clear();
                        lfnSectors.clear();
                        lfnOffsets.clear();
                        continue;
                    }

                    Entry entry;

                    entry.shortName = shortName;
                    entry.name = longName.empty() ? shortName : longName;
                    entry.directory = (e[11] & 0x10) != 0;
                    entry.size = Le32(e + 28);
                    entry.stamp = ((uint32_t)Le16(e + 24) << 16) | Le16(e + 22);
                    entry.cluster = ((uint32_t)Le16(e + 20) << 16) | Le16(e + 26);

                    if (bits != 32)
                    {
                        entry.cluster &= 0xFFFF;
                    }

                    entry.sectors = lfnSectors;
                    entry.offsets = lfnOffsets;
                    entry.sectors.push_back(s);
                    entry.offsets.push_back(off);

                    out.push_back(entry);

                    longName.clear();
                    lfnSectors.clear();
                    lfnOffsets.clear();
                }
            }
        }

        bool OpenDirParts(const std::vector<std::string>& parts, Dir& dir)
        {
            dir = Dir();

            for (const std::string& part : parts)
            {
                std::vector<Entry> entries;

                ReadEntries(dir, entries);

                bool found = false;

                for (const Entry& e : entries)
                {
                    if (e.directory && (Upper(e.name) == Upper(part) || Upper(e.shortName) == Upper(part)))
                    {
                        dir.root = e.cluster == 0;
                        dir.cluster = e.cluster;
                        found = true;
                        break;
                    }
                }

                if (!found)
                {
                    return false;
                }
            }

            return true;
        }

        bool OpenDir(const std::string& path, Dir& dir)
        {
            return OpenDirParts(SplitPath(path), dir);
        }

        bool Find(const std::string& path, Entry& out)
        {
            std::vector<std::string> parts = SplitPath(path);

            if (parts.empty())
            {
                return false;
            }

            std::string name = parts.back();

            parts.pop_back();

            Dir dir;

            if (!OpenDirParts(parts, dir))
            {
                return false;
            }

            std::vector<Entry> entries;

            ReadEntries(dir, entries);

            for (const Entry& e : entries)
            {
                if (Upper(e.name) == Upper(name) || Upper(e.shortName) == Upper(name))
                {
                    out = e;
                    return true;
                }
            }

            return false;
        }

        void MarkDeleted(const Entry& e)
        {
            dirCache.clear();
            uint8_t buf[512];

            for (size_t i = 0; i < e.sectors.size(); i++)
            {
                if (disk.Read(e.sectors[i], 1, buf))
                {
                    buf[e.offsets[i]] = 0xE5;
                    disk.Write(e.sectors[i], 1, buf);
                }
            }
        }

        void Stamp(uint8_t* entry)
        {
            std::time_t now = std::time(nullptr);
            std::tm t = {};

            localtime_s(&t, &now);

            uint32_t time = (uint32_t)((t.tm_hour << 11) | (t.tm_min << 5) | (t.tm_sec / 2));
            uint32_t date = (uint32_t)(((t.tm_year - 80) << 9) | ((t.tm_mon + 1) << 5) | t.tm_mday);

            Put16(entry + 14, time);
            Put16(entry + 16, date);
            Put16(entry + 18, date);
            Put16(entry + 22, time);
            Put16(entry + 24, date);
        }

        // имя 8.3 (длинные имена записываются коротко: NAME~1.EXT)
        void ShortName(const Dir& dir, const std::string& name, uint8_t* entry)
        {
            std::string up = Upper(name);

            size_t dot = up.find_last_of('.');

            std::string base8 = dot == std::string::npos ? up : up.substr(0, dot);
            std::string ext = dot == std::string::npos ? "" : up.substr(dot + 1);

            auto clean = [](std::string s)
            {
                std::string out;

                for (char c : s)
                {
                    if (std::isalnum((unsigned char)c) || std::strchr("!#$%&'()-@^_`{}~", c))
                    {
                        out += c;
                    }
                }

                return out;
            };

            base8 = clean(base8);
            ext = clean(ext).substr(0, std::min<size_t>(3, clean(ext).size()));

            if (base8.empty())
            {
                base8 = "FILE";
            }

            // имя не укладывается в 8.3 (длинное, русские буквы, пробелы) или уже занято: ИМЯ~N
            std::vector<Entry> existing;

            ReadEntries(dir, existing);

            std::string plain = ext.empty() ? base8 : base8 + "." + ext;
            bool plainTaken = false;

            for (const Entry& e : existing)
            {
                plainTaken = plainTaken || Upper(e.shortName) == plain;
            }

            if (base8.size() > 8 || plain != up || plainTaken)
            {
                std::vector<Entry>& entries = existing;

                for (int n = 1; n < 1000; n++)
                {
                    std::string suffix = "~" + std::to_string(n);
                    std::string candidate = base8.substr(0, 8 - suffix.size()) + suffix;
                    std::string full = ext.empty() ? candidate : candidate + "." + ext;

                    bool taken = false;

                    for (const Entry& e : entries)
                    {
                        taken = taken || Upper(e.shortName) == full;
                    }

                    if (!taken)
                    {
                        base8 = candidate;
                        break;
                    }
                }

                base8 = base8.substr(0, 8);
            }

            std::memset(entry, ' ', 11);
            std::memcpy(entry, base8.data(), base8.size());
            std::memcpy(entry + 8, ext.data(), ext.size());
        }

        // запись каталога с длинным именем (VFAT), если имя не совпадает с коротким 8.3
        bool AddNamed(Dir& dir, const std::string& name, const uint8_t* entry)
        {
            std::string base((const char*)entry, 8);
            std::string ext((const char*)entry + 8, 3);

            while (!base.empty() && base.back() == ' ') base.pop_back();
            while (!ext.empty() && ext.back() == ' ') ext.pop_back();

            std::string shortText = ext.empty() ? base : base + "." + ext;

            std::vector<std::array<uint8_t, 32>> entries;

            if (name != shortText)
            {
                std::vector<uint16_t> utf16 = Utf16(name);

                if (utf16.size() > 255)
                {
                    utf16.resize(255);
                }

                uint8_t sum = 0;

                for (int i = 0; i < 11; i++)
                {
                    sum = (uint8_t)(((sum & 1) << 7) + (sum >> 1) + entry[i]);
                }

                int count = (int)((utf16.size() + 12) / 13);
                const int pos[13] = { 1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30 };

                for (int k = count; k >= 1; k--)
                {
                    std::array<uint8_t, 32> e = {};

                    e[0] = (uint8_t)(k | (k == count ? 0x40 : 0));
                    e[11] = 0x0F;
                    e[13] = sum;

                    for (int j = 0; j < 13; j++)
                    {
                        size_t index = (size_t)(k - 1) * 13 + j;
                        uint16_t ch = index < utf16.size() ? utf16[index] : (index == utf16.size() ? 0x0000 : 0xFFFF);

                        Put16(e.data() + pos[j], ch);
                    }

                    entries.push_back(e);
                }
            }

            std::array<uint8_t, 32> last = {};

            std::memcpy(last.data(), entry, 32);
            entries.push_back(last);

            // пакетная запись: разобранный каталог не перечитывать — дописать в него новую запись
            std::vector<Entry> cached;
            bool haveCache = false;

            if (batch)
            {
                auto it = dirCache.find(DirKey(dir));
                if (it != dirCache.end()) { cached = std::move(it->second); haveCache = true; }
            }

            bool ok = AddEntries(dir, entries);

            if (ok && haveCache && batch)
            {
                Entry e;
                e.name = name;
                e.shortName = shortText;
                e.directory = (entry[11] & 0x10) != 0;
                e.size = Le32(entry + 28);
                e.cluster = ((uint32_t)Le16(entry + 20) << 16) | Le16(entry + 26);
                if (bits != 32) e.cluster &= 0xFFFF;
                e.stamp = ((uint32_t)Le16(entry + 24) << 16) | Le16(entry + 22);

                for (size_t i = 0; i < entries.size(); i++)
                {
                    size_t slot = lastAddStart + i;
                    e.sectors.push_back(lastAddSectors[slot / 16]);
                    e.offsets.push_back((uint32_t)(slot % 16) * 32);
                }

                cached.push_back(std::move(e));
                dirCache[DirKey(dir)] = std::move(cached);
            }

            return ok;
        }

        // несколько записей подряд (длинное имя и короткая запись) в свободные места каталога
        bool AddEntries(Dir& dir, const std::vector<std::array<uint8_t, 32>>& entries)
        {
            dirCache.erase(DirKey(dir));

            std::vector<uint64_t> sectors = DirSectors(dir);
            size_t need = entries.size();

            // свободные места подряд: 00 (конец) или E5 (удалено); при пакетной записи — с места прошлой записи
            size_t run = 0;
            size_t start = 0;
            uint8_t buf[512];
            size_t firstSector = 0;

            if (batch)
            {
                auto h = dirFreeHint.find(DirKey(dir));
                if (h != dirFreeHint.end()) firstSector = std::min(h->second / 16, sectors.empty() ? 0 : sectors.size() - 1);
            }

            for (size_t si = firstSector; si < sectors.size() && run < need; si++)
            {
                if (!disk.Read(sectors[si], 1, buf))
                {
                    return false;
                }

                for (uint32_t off = 0; off < 512 && run < need; off += 32)
                {
                    size_t slot = si * 16 + off / 32;

                    if (buf[off] == 0x00 || buf[off] == 0xE5)
                    {
                        if (run == 0)
                        {
                            start = slot;
                        }

                        run++;
                    }
                    else
                    {
                        run = 0;
                    }
                }
            }

            if (run < need)
            {
                // корень FAT12/16 не растёт
                if (dir.root && bits != 32)
                {
                    return false;
                }

                // новые кластеры каталога (пустые места в конце старых тоже идут в дело)
                uint32_t last = dir.root ? rootCluster : dir.cluster;

                while (Next(last) >= 2 && Next(last) < 0x0FFFFFF0 && Next(last) < clusters + 2)
                {
                    last = Next(last);
                }

                if (run == 0)
                {
                    start = sectors.size() * 16;
                }

                size_t have = run;

                while (have < need)
                {
                    uint32_t c = Allocate();

                    if (!c)
                    {
                        return false;
                    }

                    SetFat(last, c);
                    last = c;

                    std::vector<uint8_t> zero(ClusterBytes(), 0);

                    if (!WriteCluster(c, zero.data()))
                    {
                        return false;
                    }

                    have += ClusterBytes() / 32;
                }

                sectors = DirSectors(dir);
            }

            if (batch)
            {
                dirFreeHint[DirKey(dir)] = start + need;
                lastAddStart = start;
                lastAddSectors = sectors;
            }

            for (size_t i = 0; i < need; i++)
            {
                size_t slot = start + i;
                uint64_t sector = sectors[slot / 16];

                if (!disk.Read(sector, 1, buf))
                {
                    return false;
                }

                std::memcpy(buf + (slot % 16) * 32, entries[i].data(), 32);

                if (!disk.Write(sector, 1, buf))
                {
                    return false;
                }
            }

            return true;
        }
    };



    // ============================================================
    // ISO 9660
    // ============================================================

    class IsoVolume : public PcVolume
    {

    public:

        explicit IsoVolume(PcCdrom& c) : cd(c) {}

        bool Init()
        {
            uint8_t pvd[2048];
            bool found = false;

            for (uint32_t s = 16; s < 32; s++)
            {
                if (!cd.Read(s, 1, pvd))
                {
                    return false;
                }

                if (std::memcmp(pvd + 1, "CD001", 5) != 0 || pvd[0] == 0xFF) break;
                if (pvd[0] == 2 && pvd[88] == '%' && pvd[89] == '/' && (pvd[90] == '@' || pvd[90] == 'C' || pvd[90] == 'E'))
                {
                    rootLba = Le32(pvd + 158); rootSize = Le32(pvd + 166); joliet = true; return true;
                }

                if (pvd[0] == 1)
                {
                    rootLba = Le32(pvd + 156 + 2);
                    rootSize = Le32(pvd + 156 + 10);

                    std::string label((const char*)pvd + 40, 32);

                    while (!label.empty() && label.back() == ' ') label.pop_back();

                    volumeLabel = label;
                    found = true;
                }
            }

            return found;
        }

        std::string Describe() override
        {
            return "ISO 9660 \"" + volumeLabel + "\", " + SizeText(cd.sectors * 2048) + ", read-only";
        }

        bool ReadOnly() override { return true; }

        bool List(const std::string& path, std::vector<PcFileEntry>& out) override
        {
            uint32_t lba;
            uint32_t size;

            if (!Locate(path, lba, size, true))
            {
                return false;
            }

            out.clear();

            for (const Record& r : ReadDir(lba, size))
            {
                out.push_back({ r.name, r.directory, r.size });
            }

            return true;
        }

        bool IsDirectory(const std::string& path) override
        {
            uint32_t lba;
            uint32_t size;

            return Locate(path, lba, size, true);
        }

        bool ReadFile(const std::string& path, std::vector<uint8_t>& data) override
        {
            uint32_t lba;
            uint32_t size;

            if (!Locate(path, lba, size, false))
            {
                return false;
            }

            uint32_t blocks = (size + 2047) / 2048;

            data.resize((size_t)blocks * 2048);

            if (blocks && !cd.Read(lba, blocks, data.data()))
            {
                return false;
            }

            data.resize(size);

            return true;
        }


    private:

        PcCdrom& cd;
        uint32_t rootLba = 0;
        uint32_t rootSize = 0;
        std::string volumeLabel;
        bool joliet = false;

        struct Record
        {
            std::string name;
            bool directory;
            uint32_t lba;
            uint32_t size;
        };

        std::vector<Record> ReadDir(uint32_t lba, uint32_t size)
        {
            std::vector<Record> list;

            if (size > 16 * 1024 * 1024) return list;
            uint32_t blocks = (size + 2047) / 2048;

            std::vector<uint8_t> buf((size_t)blocks * 2048);

            if (!blocks || !cd.Read(lba, blocks, buf.data()))
            {
                return list;
            }

            size_t pos = 0;

            while (pos < size)
            {
                uint8_t len = buf[pos];

                if (len == 0)
                {
                    // записи не пересекают границу сектора
                    pos = (pos / 2048 + 1) * 2048;
                    continue;
                }

                if (len < 34 || pos + len > size) break;
                const uint8_t* r = &buf[pos];

                uint8_t nameLen = r[32];
                if ((size_t)33 + nameLen > len) break;

                if (!(nameLen == 1 && (r[33] == 0 || r[33] == 1)))
                {
                    std::string name;
                    if (!joliet) name.assign((const char*)r + 33, nameLen);
                    else for (size_t n = 0; n + 1 < nameLen; n += 2)
                    {
                        uint32_t c = (uint32_t)r[33 + n] * 256 + r[34 + n];
                        if (c < 128) name += (char)c;
                        else if (c < 2048) { name += (char)(0xC0 | (c >> 6)); name += (char)(0x80 | (c & 63)); }
                        else { name += (char)(0xE0 | (c >> 12)); name += (char)(0x80 | ((c >> 6) & 63)); name += (char)(0x80 | (c & 63)); }
                    }

                    size_t semi = name.find(';');

                    if (semi != std::string::npos)
                    {
                        name = name.substr(0, semi);
                    }

                    if (!name.empty() && name.back() == '.')
                    {
                        name.pop_back();
                    }

                    list.push_back({ name, (r[25] & 0x02) != 0, Le32(r + 2), Le32(r + 10) });
                }

                pos += len;
            }

            return list;
        }

        bool Locate(const std::string& path, uint32_t& lba, uint32_t& size, bool wantDir)
        {
            lba = rootLba;
            size = rootSize;

            bool isDir = true;

            for (const std::string& part : SplitPath(path))
            {
                if (!isDir)
                {
                    return false;
                }

                bool found = false;

                for (const Record& r : ReadDir(lba, size))
                {
                    if (Upper(r.name) == Upper(part))
                    {
                        lba = r.lba;
                        size = r.size;
                        isDir = r.directory;
                        found = true;
                        break;
                    }
                }

                if (!found)
                {
                    return false;
                }
            }

            return isDir == wantDir;
        }
    };



    // ============================================================
    // DimoFS (образ DimoboxOS)
    // ============================================================

    class DimoVolume : public PcVolume
    {

    public:

        bool Init(const std::string& path)
        {
            return disk->Load(path.c_str()) && fs->Mount(*disk) == FsResult::Ok;
        }

        std::string Describe() override
        {
            return "DimoFS (DimoboxOS image), " + std::to_string(fs->ListFiles().size()) + " files, max 512 bytes each";
        }

        bool List(const std::string& path, std::vector<PcFileEntry>& out) override
        {
            if (!SplitPath(path).empty())
            {
                return false;
            }

            out.clear();

            for (const std::string& name : fs->ListFiles())
            {
                std::string text;

                fs->ReadFile(name, text);

                out.push_back({ name, false, (uint32_t)text.size() });
            }

            return true;
        }

        bool IsDirectory(const std::string& path) override
        {
            return SplitPath(path).empty();
        }

        bool ReadFile(const std::string& path, std::vector<uint8_t>& data) override
        {
            std::vector<std::string> parts = SplitPath(path);

            if (parts.size() != 1)
            {
                return false;
            }

            std::string text;

            if (fs->ReadFile(Match(parts[0]), text) != FsResult::Ok)
            {
                return false;
            }

            data.assign(text.begin(), text.end());
            return true;
        }

        bool WriteFile(const std::string& path, const std::vector<uint8_t>& data) override
        {
            std::vector<std::string> parts = SplitPath(path);

            if (parts.size() != 1)
            {
                return false;
            }

            std::string name = Match(parts[0]);

            if (fs->WriteFile(name, std::string(data.begin(), data.end())) != FsResult::Ok)
            {
                return false;
            }

            return disk->Save();
        }

        bool Remove(const std::string& path) override
        {
            std::vector<std::string> parts = SplitPath(path);

            if (parts.size() != 1 || fs->DeleteFile(Match(parts[0])) != FsResult::Ok)
            {
                return false;
            }

            return disk->Save();
        }


        // диск и DimoFS работающей DimoboxOS (не своя копия образа)
        void Attach(Disk& liveDisk, FileSystem& liveFs)
        {
            disk = &liveDisk;
            fs = &liveFs;
        }


    private:

        Disk ownDisk;
        FileSystem ownFs;
        Disk* disk = &ownDisk;
        FileSystem* fs = &ownFs;

        // имена DimoFS чувствительны к регистру: ищем совпадение без учёта регистра
        std::string Match(const std::string& name)
        {
            for (const std::string& existing : fs->ListFiles())
            {
                if (Upper(existing) == Upper(name))
                {
                    return existing;
                }
            }

            return name;
        }
    };

}



std::vector<std::string> SplitPath(const std::string& path)
{
    std::vector<std::string> parts;
    std::string current;

    for (char c : path)
    {
        if (c == '\\' || c == '/')
        {
            if (!current.empty() && current != ".")
            {
                if (current == "..")
                {
                    if (!parts.empty())
                    {
                        parts.pop_back();
                    }
                }
                else
                {
                    parts.push_back(current);
                }
            }

            current.clear();
        }
        else
        {
            current += c;
        }
    }

    if (!current.empty() && current != ".")
    {
        if (current == "..")
        {
            if (!parts.empty())
            {
                parts.pop_back();
            }
        }
        else
        {
            parts.push_back(current);
        }
    }

    return parts;
}


std::unique_ptr<PcVolume> OpenFatVolume(PcDisk& disk, uint64_t startLba, uint64_t sectors)
{
    (void)sectors;

    auto volume = std::make_unique<FatVolume>(disk, startLba);

    if (!volume->Init())
    {
        return nullptr;
    }

    return volume;
}


std::vector<std::unique_ptr<PcVolume>> OpenDiskVolumes(PcDisk& disk)
{
    std::vector<std::unique_ptr<PcVolume>> list;

    if (!disk.IsOpen())
    {
        return list;
    }

    uint8_t mbr[512];

    if (!disk.Read(0, 1, mbr))
    {
        return list;
    }

    // таблица разделов: только если это не загрузочный сектор FAT («суперфлоппи»)
    bool superfloppy = (mbr[0] == 0xEB || mbr[0] == 0xE9) && Le16(mbr + 11) == 512 && mbr[13] != 0;

    if (!disk.floppy && !superfloppy && mbr[510] == 0x55 && mbr[511] == 0xAA)
    {
        for (int i = 0; i < 4; i++)
        {
            const uint8_t* p = mbr + 446 + i * 16;

            uint8_t type = p[4];
            uint32_t start = Le32(p + 8);
            uint32_t count = Le32(p + 12);

            if (type == 0x01 || type == 0x04 || type == 0x06 || type == 0x0B || type == 0x0C || type == 0x0E)
            {
                if (auto v = OpenFatVolume(disk, start, count))
                {
                    list.push_back(std::move(v));
                }
            }
        }

        if (!list.empty())
        {
            return list;
        }

        // GPT: защитный раздел EEh, таблица в секторах 1..33
        if (mbr[446 + 4] == 0xEE)
        {
            uint8_t header[512];

            if (disk.Read(1, 1, header) && std::memcmp(header, "EFI PART", 8) == 0)
            {
                uint64_t entriesLba = (uint64_t)Le32(header + 72) | ((uint64_t)Le32(header + 76) << 32);
                uint32_t count = Le32(header + 80);
                uint32_t size = Le32(header + 84);

                std::vector<uint8_t> table(((size_t)count * size + 511) / 512 * 512);

                if (size >= 128 && count <= 1024 && disk.Read(entriesLba, (uint32_t)(table.size() / 512), table.data()))
                {
                    for (uint32_t i = 0; i < count; i++)
                    {
                        const uint8_t* e = &table[(size_t)i * size];

                        uint64_t first = (uint64_t)Le32(e + 32) | ((uint64_t)Le32(e + 36) << 32);
                        uint64_t last = (uint64_t)Le32(e + 40) | ((uint64_t)Le32(e + 44) << 32);

                        bool used = false;

                        for (int k = 0; k < 16; k++)
                        {
                            used = used || e[k] != 0;
                        }

                        if (used && last >= first)
                        {
                            if (auto v = OpenFatVolume(disk, first, last - first + 1))
                            {
                                list.push_back(std::move(v));
                            }
                        }
                    }
                }
            }

            return list;
        }
    }

    if (auto v = OpenFatVolume(disk, 0, disk.sectors))
    {
        list.push_back(std::move(v));
    }

    return list;
}


std::unique_ptr<PcVolume> OpenIsoVolume(PcCdrom& cd)
{
    if (!cd.IsOpen())
    {
        return nullptr;
    }

    auto volume = std::make_unique<IsoVolume>(cd);

    if (!volume->Init())
    {
        return nullptr;
    }

    return volume;
}


std::unique_ptr<PcVolume> OpenDimoVolume(Disk& disk, FileSystem& fs)
{
    auto volume = std::make_unique<DimoVolume>();

    volume->Attach(disk, fs);

    return volume;
}


std::unique_ptr<PcVolume> OpenDimoVolume(const std::string& path)
{
    auto volume = std::make_unique<DimoVolume>();

    if (!volume->Init(path))
    {
        return nullptr;
    }

    return volume;
}


namespace
{

    uint32_t Crc32(const uint8_t* data, size_t size)
    {
        uint32_t crc = 0xFFFFFFFF;

        for (size_t i = 0; i < size; i++)
        {
            crc ^= data[i];

            for (int k = 0; k < 8; k++)
            {
                crc = (crc >> 1) ^ (0xEDB88320 & (0 - (crc & 1)));
            }
        }

        return ~crc;
    }


    void Put64(uint8_t* p, uint64_t v) { Put32(p, (uint32_t)v); Put32(p + 4, (uint32_t)(v >> 32)); }


    void RandomGuid(uint8_t* p)
    {
        static uint64_t seed = (uint64_t)std::time(nullptr) * 6364136223846793005ull + 1442695040888963407ull;

        for (int i = 0; i < 16; i++)
        {
            seed = seed * 6364136223846793005ull + 1442695040888963407ull;
            p[i] = (uint8_t)(seed >> 33);
        }

        p[7] = (uint8_t)((p[7] & 0x0F) | 0x40);
        p[8] = (uint8_t)((p[8] & 0x3F) | 0x80);
    }


    bool ZeroSectors(PcDisk& disk, uint64_t from, uint64_t count)
    {
        std::vector<uint8_t> zero(512 * 64, 0);

        for (uint64_t s = 0; s < count; s += 64)
        {
            uint32_t n = (uint32_t)std::min<uint64_t>(64, count - s);

            if (!disk.Write(from + s, n, zero.data()))
            {
                return false;
            }
        }

        return true;
    }


    // FAT16 или FAT32 в разделе [start, start + total)
    bool FormatFat(PcDisk& disk, uint64_t start, uint32_t total, bool fat32, std::string& description)
    {
        uint32_t reserved = fat32 ? 32 : 1;
        uint32_t rootEntries = fat32 ? 0 : 512;
        uint32_t rootSectors = rootEntries * 32 / 512;
        uint32_t spc;

        if (fat32)
        {
            uint64_t mb = (uint64_t)total / 2048;

            spc = mb <= 8192 ? 8 : (mb <= 16384 ? 16 : (mb <= 32768 ? 32 : 64));

            // FAT32 требует не меньше 65525 кластеров
            while (spc > 1 && total / spc < 66000)
            {
                spc /= 2;
            }

            if (total / spc < 66000)
            {
                return false;
            }
        }
        else
        {
            spc = 1;

            while ((total / spc) >= 65525 && spc < 64)
            {
                spc *= 2;
            }

            if (total / spc >= 65525)
            {
                return false;   // для FAT16 слишком большой раздел (больше 2 ГБ)
            }
        }

        uint32_t fatSize = 1;

        for (int i = 0; i < 8; i++)
        {
            uint32_t data = total - reserved - 2 * fatSize - rootSectors;

            fatSize = (uint32_t)(((uint64_t)(data / spc + 2) * (fat32 ? 4 : 2) + 511) / 512);
        }

        uint32_t clusters = (total - reserved - 2 * fatSize - rootSectors) / spc;

        std::vector<uint8_t> sector(512, 0);
        uint8_t* bs = sector.data();

        bs[0] = 0xEB;
        bs[1] = fat32 ? 0x58 : 0x3C;
        bs[2] = 0x90;
        std::memcpy(bs + 3, "DIMOBOX ", 8);
        Put16(bs + 11, 512);
        bs[13] = (uint8_t)spc;
        Put16(bs + 14, reserved);
        bs[16] = 2;
        Put16(bs + 17, rootEntries);
        bs[21] = 0xF8;
        Put16(bs + 24, 63);
        Put16(bs + 26, 255);
        Put32(bs + 28, (uint32_t)start);

        if (!fat32 && total < 65536)
        {
            Put16(bs + 19, total);
        }
        else
        {
            Put32(bs + 32, total);
        }

        uint32_t code;

        if (fat32)
        {
            Put32(bs + 36, fatSize);
            Put32(bs + 44, 2);
            Put16(bs + 48, 1);
            Put16(bs + 50, 6);
            bs[64] = 0x80;
            bs[66] = 0x29;
            Put32(bs + 67, 0x44424F58);
            std::memcpy(bs + 71, "DIMOBOX    ", 11);
            std::memcpy(bs + 82, "FAT32   ", 8);
            code = 0x5A;
        }
        else
        {
            Put16(bs + 22, fatSize);
            bs[36] = 0x80;
            bs[38] = 0x29;
            Put32(bs + 39, 0x44424F58);
            std::memcpy(bs + 43, "DIMOBOX    ", 11);
            std::memcpy(bs + 54, "FAT16   ", 8);
            code = 0x3E;
        }

        // системы на разделе нет: INT 18h
        bs[code] = 0xCD;
        bs[code + 1] = 0x18;
        bs[510] = 0x55;
        bs[511] = 0xAA;

        if (!disk.Write(start, 1, bs))
        {
            return false;
        }

        if (fat32)
        {
            disk.Write(start + 6, 1, bs);

            std::vector<uint8_t> info(512, 0);

            Put32(info.data(), 0x41615252);
            Put32(info.data() + 484, 0x61417272);
            Put32(info.data() + 488, 0xFFFFFFFF);
            Put32(info.data() + 492, 0xFFFFFFFF);
            Put32(info.data() + 508, 0xAA550000);

            disk.Write(start + 1, 1, info.data());
            disk.Write(start + 7, 1, info.data());
        }

        if (!ZeroSectors(disk, start + reserved, 2ull * fatSize + (fat32 ? spc : rootSectors)))
        {
            return false;
        }

        std::fill(sector.begin(), sector.end(), (uint8_t)0);

        if (fat32)
        {
            Put32(sector.data(), 0x0FFFFFF8);
            Put32(sector.data() + 4, 0x0FFFFFFF);
            Put32(sector.data() + 8, 0x0FFFFFFF);
        }
        else
        {
            Put16(sector.data(), 0xFFF8);
            Put16(sector.data() + 2, 0xFFFF);
        }

        for (int f = 0; f < 2; f++)
        {
            disk.Write(start + reserved + (uint64_t)f * fatSize, 1, sector.data());
        }

        description = std::string(fat32 ? "FAT32" : "FAT16") + ", " + SizeText((uint64_t)total * 512) +
            ", clusters of " + std::to_string(spc * 512 / 1024) + " KB";

        return true;
    }


    // MBR с одним разделом; код MBR — INT 18h (системы пока нет)
    bool WriteMbr(PcDisk& disk, uint32_t start, uint32_t total, uint8_t type, bool active)
    {
        std::vector<uint8_t> mbr(512, 0);

        mbr[0] = 0xCD;
        mbr[1] = 0x18;

        Put32(mbr.data() + 440, (uint32_t)std::time(nullptr));     // подпись диска

        uint8_t* p = mbr.data() + 446;

        p[0] = active ? 0x80 : 0x00;
        p[1] = 1; p[2] = 1; p[3] = 0;
        p[4] = type;
        p[5] = 0xFE; p[6] = 0xFF; p[7] = 0xFF;
        Put32(p + 8, start);
        Put32(p + 12, total);

        mbr[510] = 0x55;
        mbr[511] = 0xAA;

        return disk.Write(0, 1, mbr.data());
    }


    // GPT: защитный MBR, основная и резервная таблицы, один раздел «Basic data»
    bool WriteGpt(PcDisk& disk, uint64_t& start, uint64_t& count)
    {
        uint64_t sectors = disk.sectors;

        if (sectors < 4096)
        {
            return false;
        }

        uint64_t lastUsable = sectors - 34;

        start = 2048;
        count = lastUsable - start + 1;

        // защитный MBR
        std::vector<uint8_t> mbr(512, 0);
        uint8_t* p = mbr.data() + 446;

        p[1] = 0; p[2] = 2; p[3] = 0;
        p[4] = 0xEE;
        p[5] = 0xFF; p[6] = 0xFF; p[7] = 0xFF;
        Put32(p + 8, 1);
        Put32(p + 12, (uint32_t)std::min<uint64_t>(sectors - 1, 0xFFFFFFFF));
        mbr[510] = 0x55;
        mbr[511] = 0xAA;

        if (!disk.Write(0, 1, mbr.data()))
        {
            return false;
        }

        // 128 записей по 128 байт = 32 сектора
        std::vector<uint8_t> entries(128 * 128, 0);

        // тип «Basic data» EBD0A0A2-B9E5-4433-87C0-68B6B72699C7
        const uint8_t basicData[16] = { 0xA2, 0xA0, 0xD0, 0xEB, 0xE5, 0xB9, 0x33, 0x44,
                                        0x87, 0xC0, 0x68, 0xB6, 0xB7, 0x26, 0x99, 0xC7 };

        std::memcpy(entries.data(), basicData, 16);
        RandomGuid(entries.data() + 16);
        Put64(entries.data() + 32, start);
        Put64(entries.data() + 40, start + count - 1);

        const char* name = "Basic data partition";

        for (size_t i = 0; name[i]; i++)
        {
            Put16(entries.data() + 56 + i * 2, (uint8_t)name[i]);
        }

        uint32_t entriesCrc = Crc32(entries.data(), entries.size());

        uint8_t diskGuid[16];

        RandomGuid(diskGuid);

        auto header = [&](uint64_t current, uint64_t backup, uint64_t entriesLba)
        {
            std::vector<uint8_t> h(512, 0);

            std::memcpy(h.data(), "EFI PART", 8);
            Put32(h.data() + 8, 0x00010000);
            Put32(h.data() + 12, 92);
            Put64(h.data() + 24, current);
            Put64(h.data() + 32, backup);
            Put64(h.data() + 40, 34);
            Put64(h.data() + 48, lastUsable);
            std::memcpy(h.data() + 56, diskGuid, 16);
            Put64(h.data() + 72, entriesLba);
            Put32(h.data() + 80, 128);
            Put32(h.data() + 84, 128);
            Put32(h.data() + 88, entriesCrc);
            Put32(h.data() + 16, Crc32(h.data(), 92));

            return h;
        };

        std::vector<uint8_t> primary = header(1, sectors - 1, 2);
        std::vector<uint8_t> backup = header(sectors - 1, 1, sectors - 33);

        return disk.Write(1, 1, primary.data()) &&
            disk.Write(2, 32, entries.data()) &&
            disk.Write(sectors - 33, 32, entries.data()) &&
            disk.Write(sectors - 1, 1, backup.data());
    }

}


bool PartitionDisk(PcDisk& disk, const std::string& scheme, const std::string& fs, std::string& description)
{
    if (!disk.IsOpen() || disk.readOnly || disk.floppy || disk.sectors < 8192)
    {
        return false;
    }

    // старые таблицы и загрузочные секторы стираем
    ZeroSectors(disk, 0, 2048);
    ZeroSectors(disk, disk.sectors - 64, 64);

    bool gpt = scheme == "gpt";

    std::string system = fs;

    if (system == "auto")
    {
        system = disk.sectors * 512ull > 512ull * 1024 * 1024 ? "fat32" : "fat16";
    }

    uint64_t start = 63;
    uint64_t count = std::min<uint64_t>(disk.sectors - start, 0xFFFFFFFF);

    // MBR: раздел кончается на границе цилиндра (255 головок x 63 сектора), как у DOS/Windows XP.
    // Иначе установка XP видит раздел больше диска («16384 МБ на диске 16379 МБ») и ошибается при форматировании.
    if (!gpt)
    {
        const uint64_t cylinder = 255 * 63;
        uint64_t end = std::min<uint64_t>(disk.sectors, 0xFFFFFFFFull) / cylinder * cylinder;

        if (end > start + cylinder)
        {
            count = end - start;
        }
    }

    if (gpt && !WriteGpt(disk, start, count))
    {
        return false;
    }

    std::string fsText;

    if (system == "fat16" || system == "fat32")
    {
        if (count > 0xFFFFFFFF)
        {
            count = 0xFFFFFFFF;
        }

        if (!FormatFat(disk, start, (uint32_t)count, system == "fat32", fsText))
        {
            return false;
        }
    }
    else if (system == "ntfs")
    {
        fsText = "partition for NTFS (Windows Setup formats it)";
    }
    else
    {
        fsText = "unformatted partition";
    }

    if (!gpt)
    {
        uint8_t type = system == "fat32" ? 0x0C : (system == "fat16" ? 0x06 : 0x07);

        if (!WriteMbr(disk, (uint32_t)start, (uint32_t)count, type, system == "ntfs"))
        {
            return false;
        }
    }

    disk.Flush();

    description = std::string(gpt ? "GPT" : "MBR") + ", " + fsText;

    return true;
}


bool FormatHardDisk(PcDisk& disk, std::string& description)
{
    return PartitionDisk(disk, "mbr", "auto", description);
}