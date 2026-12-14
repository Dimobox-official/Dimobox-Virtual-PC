#include "PcDiskFormats.h"

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <map>
#include <sstream>
#include <vector>


namespace
{
    uint16_t Le16(const uint8_t* p) { return (uint16_t)(p[0] | (p[1] << 8)); }
    uint32_t Le32(const uint8_t* p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }
    uint64_t Le64(const uint8_t* p) { return (uint64_t)Le32(p) | ((uint64_t)Le32(p + 4) << 32); }
    uint32_t Be32(const uint8_t* p) { return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3]; }
    uint64_t Be64(const uint8_t* p) { return ((uint64_t)Be32(p) << 32) | Be32(p + 4); }

    void PutLe32(uint8_t* p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (8 * i)); }
    void PutLe64(uint8_t* p, uint64_t v) { for (int i = 0; i < 8; i++) p[i] = (uint8_t)(v >> (8 * i)); }
    void PutBe16(uint8_t* p, uint16_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
    void PutBe64(uint8_t* p, uint64_t v) { for (int i = 0; i < 8; i++) p[i] = (uint8_t)(v >> (56 - 8 * i)); }

    bool ReadAt(FILE* f, uint64_t offset, void* buffer, size_t bytes)
    {
        return _fseeki64(f, (long long)offset, SEEK_SET) == 0 && fread(buffer, 1, bytes, f) == bytes;
    }

    bool WriteAt(FILE* f, uint64_t offset, const void* buffer, size_t bytes)
    {
        return _fseeki64(f, (long long)offset, SEEK_SET) == 0 && fwrite(buffer, 1, bytes, f) == bytes;
    }

    uint64_t SizeOf(FILE* f)
    {
        if (_fseeki64(f, 0, SEEK_END) != 0)
        {
            return 0;
        }

        long long n = _ftelli64(f);
        return n > 0 ? (uint64_t)n : 0;
    }

    // нули в файл (новый блок)
    bool WriteZeros(FILE* f, uint64_t offset, uint64_t bytes)
    {
        static const std::vector<uint8_t> zeros(1 << 16, 0);

        while (bytes)
        {
            size_t n = (size_t)std::min<uint64_t>(bytes, zeros.size());

            if (!WriteAt(f, offset, zeros.data(), n))
            {
                return false;
            }

            offset += n;
            bytes -= n;
        }

        return true;
    }

    FILE* OpenUtf8(const std::string& path, const wchar_t* mode)
    {
        FILE* f = nullptr;
        std::filesystem::path p(std::u8string(reinterpret_cast<const char8_t*>(path.data()), path.size()));

        return _wfopen_s(&f, p.wstring().c_str(), mode) == 0 ? f : nullptr;
    }


    // Общая основа: диск из блоков одного размера; Map даёт место блока в файле (0 — не выделен),
    // Allocate — выделяет (запись нулей и обновление таблиц)
    class BlockImage : public PcImageFormat
    {

    public:

        FILE* f = nullptr;
        uint64_t size = 0;
        uint64_t block = 0;

        uint64_t Size() const override { return size; }

        // смещение блока в файле, 0 — нет (читается нулями); zero — блок явно нулевой
        virtual bool Map(uint64_t index, uint64_t& fileOffset) = 0;

        virtual bool Allocate(uint64_t index, uint64_t& fileOffset) = 0;

        bool Read(uint64_t offset, uint8_t* buffer, uint32_t bytes) override
        {
            while (bytes)
            {
                uint64_t index = offset / block;
                uint64_t within = offset % block;
                uint32_t n = (uint32_t)std::min<uint64_t>(bytes, block - within);
                uint64_t at = 0;

                if (offset + n > size || !Map(index, at))
                {
                    return false;
                }

                if (at == 0)
                {
                    std::memset(buffer, 0, n);
                }
                else if (!ReadAt(f, at + within, buffer, n))
                {
                    return false;
                }

                offset += n;
                buffer += n;
                bytes -= n;
            }

            return true;
        }

        bool Write(uint64_t offset, const uint8_t* buffer, uint32_t bytes) override
        {
            if (readOnly)
            {
                return false;
            }

            while (bytes)
            {
                uint64_t index = offset / block;
                uint64_t within = offset % block;
                uint32_t n = (uint32_t)std::min<uint64_t>(bytes, block - within);
                uint64_t at = 0;

                if (offset + n > size || !Map(index, at))
                {
                    return false;
                }

                if (at == 0)
                {
                    // нули в невыделенный блок писать незачем
                    bool zero = std::all_of(buffer, buffer + n, [](uint8_t b) { return b == 0; });

                    if (zero)
                    {
                        offset += n;
                        buffer += n;
                        bytes -= n;
                        continue;
                    }

                    if (!Allocate(index, at))
                    {
                        return false;
                    }
                }

                if (!WriteAt(f, at + within, buffer, n))
                {
                    return false;
                }

                offset += n;
                buffer += n;
                bytes -= n;
            }

            return true;
        }

        void Flush() override { if (f) fflush(f); }

        // новое место в конце файла, выровненное на align
        uint64_t EndAligned(uint64_t align)
        {
            uint64_t end = SizeOf(f);
            return (end + align - 1) / align * align;
        }
    };


    // ---------------- VirtualBox VDI ----------------

    class Vdi : public BlockImage
    {

    public:

        const char* Name() const override { return "VDI"; }

        uint32_t offBlocks = 0, offData = 0, extra = 0, allocated = 0;
        std::vector<uint32_t> map;

        bool Open(std::string& error)
        {
            uint8_t h[0x190];

            if (!ReadAt(f, 0, h, sizeof(h)) || Le32(h + 0x40) != 0xBEDA107F)
            {
                return false;
            }

            if (Le16(h + 0x46) != 1)
            {
                error = "VDI: unsupported header version";
                return false;
            }

            offBlocks = Le32(h + 0x154);
            offData = Le32(h + 0x158);
            size = Le64(h + 0x170);
            block = Le32(h + 0x178);
            extra = Le32(h + 0x17C);
            uint32_t count = Le32(h + 0x180);
            allocated = Le32(h + 0x184);

            if (block == 0 || block % 512 || size == 0 || (uint64_t)count * block < size)
            {
                error = "VDI: bad header";
                return false;
            }

            std::vector<uint8_t> raw((size_t)count * 4);

            if (!ReadAt(f, offBlocks, raw.data(), raw.size()))
            {
                error = "VDI: cannot read block map";
                return false;
            }

            map.resize(count);

            for (uint32_t i = 0; i < count; i++)
            {
                map[i] = Le32(&raw[i * 4]);
            }

            return true;
        }

        bool Map(uint64_t index, uint64_t& at) override
        {
            if (index >= map.size())
            {
                return false;
            }

            uint32_t e = map[(size_t)index];
            at = e >= 0xFFFFFFFE ? 0 : (uint64_t)offData + (uint64_t)e * (block + extra) + extra;
            return true;
        }

        bool Allocate(uint64_t index, uint64_t& at) override
        {
            uint32_t slot = allocated;
            uint64_t start = (uint64_t)offData + (uint64_t)slot * (block + extra);

            if (!WriteZeros(f, start, block + extra))
            {
                return false;
            }

            uint8_t e[4];
            PutLe32(e, slot);

            if (!WriteAt(f, offBlocks + index * 4, e, 4))
            {
                return false;
            }

            allocated++;
            PutLe32(e, allocated);

            if (!WriteAt(f, 0x184, e, 4))
            {
                return false;
            }

            map[(size_t)index] = slot;
            at = start + extra;
            return true;
        }
    };


    // ---------------- QEMU QED ----------------

    class Qed : public BlockImage
    {

    public:

        const char* Name() const override { return "QED"; }

        uint64_t l1Offset = 0;
        uint32_t tableEntries = 0;
        std::vector<uint64_t> l1;
        std::map<uint64_t, std::vector<uint64_t>> l2;      // смещение таблицы -> записи

        bool Open(std::string& error)
        {
            uint8_t h[64];

            if (!ReadAt(f, 0, h, sizeof(h)) || Le32(h) != 0x00444551)
            {
                return false;
            }

            block = Le32(h + 4);
            uint32_t tableSize = Le32(h + 8);
            uint64_t features = Le64(h + 16);
            l1Offset = Le64(h + 40);
            size = Le64(h + 48);

            if (features & 1)
            {
                error = "QED: images with a backing file are not supported";
                return false;
            }

            if (block < 4096 || (block & (block - 1)) || tableSize == 0 || tableSize > 16)
            {
                error = "QED: bad header";
                return false;
            }

            tableEntries = (uint32_t)(tableSize * block / 8);
            l1.resize(tableEntries);

            std::vector<uint8_t> raw((size_t)tableEntries * 8);

            if (!ReadAt(f, l1Offset, raw.data(), raw.size()))
            {
                error = "QED: cannot read L1 table";
                return false;
            }

            for (uint32_t i = 0; i < tableEntries; i++)
            {
                l1[i] = Le64(&raw[(size_t)i * 8]);
            }

            return true;
        }

        std::vector<uint64_t>* Table(uint64_t offset)
        {
            auto it = l2.find(offset);

            if (it != l2.end())
            {
                return &it->second;
            }

            std::vector<uint8_t> raw((size_t)tableEntries * 8);

            if (!ReadAt(f, offset, raw.data(), raw.size()))
            {
                return nullptr;
            }

            std::vector<uint64_t>& t = l2[offset];
            t.resize(tableEntries);

            for (uint32_t i = 0; i < tableEntries; i++)
            {
                t[i] = Le64(&raw[(size_t)i * 8]);
            }

            return &t;
        }

        bool Map(uint64_t index, uint64_t& at) override
        {
            uint64_t i1 = index / tableEntries, i2 = index % tableEntries;

            if (i1 >= l1.size())
            {
                return false;
            }

            at = 0;

            if (l1[(size_t)i1] == 0)
            {
                return true;
            }

            std::vector<uint64_t>* t = Table(l1[(size_t)i1]);

            if (!t)
            {
                return false;
            }

            at = (*t)[(size_t)i2];
            return true;
        }

        bool Allocate(uint64_t index, uint64_t& at) override
        {
            uint64_t i1 = index / tableEntries, i2 = index % tableEntries;
            uint64_t tableBytes = (uint64_t)tableEntries * 8;
            uint8_t e[8];

            if (l1[(size_t)i1] == 0)
            {
                uint64_t t = EndAligned(block);

                if (!WriteZeros(f, t, tableBytes))
                {
                    return false;
                }

                PutLe64(e, t);

                if (!WriteAt(f, l1Offset + i1 * 8, e, 8))
                {
                    return false;
                }

                l1[(size_t)i1] = t;
                l2[t].assign(tableEntries, 0);
            }

            std::vector<uint64_t>* t = Table(l1[(size_t)i1]);
            uint64_t data = EndAligned(block);

            if (!t || !WriteZeros(f, data, block))
            {
                return false;
            }

            PutLe64(e, data);

            if (!WriteAt(f, l1[(size_t)i1] + i2 * 8, e, 8))
            {
                return false;
            }

            (*t)[(size_t)i2] = data;
            at = data;
            return true;
        }
    };


    // ---------------- QEMU QCOW2 ----------------

    class Qcow2 : public BlockImage
    {

    public:

        const char* Name() const override { return "QCOW2"; }

        uint32_t clusterBits = 16;
        uint64_t l1Offset = 0, refTableOffset = 0;
        uint32_t l2Entries = 0, refTableEntries = 0;
        std::vector<uint64_t> l1;
        std::vector<uint64_t> refTable;
        std::map<uint64_t, std::vector<uint64_t>> l2;

        static const uint64_t OffsetMask = 0x00FFFFFFFFFFFE00ull;
        static const uint64_t Copied = 1ull << 63;
        static const uint64_t Compressed = 1ull << 62;

        bool Open(std::string& error)
        {
            uint8_t h[104] = {};

            if (!ReadAt(f, 0, h, 72) || Be32(h) != 0x514649FB)
            {
                return false;
            }

            uint32_t version = Be32(h + 4);

            if (version != 2 && version != 3)
            {
                error = "QCOW2: unsupported version";
                return false;
            }

            if (version == 3 && !ReadAt(f, 72, h + 72, 32))
            {
                error = "QCOW2: bad header";
                return false;
            }

            if (Be64(h + 8) != 0)
            {
                error = "QCOW2: images with a backing file are not supported (convert with qemu-img convert)";
                return false;
            }

            if (Be32(h + 32) != 0)
            {
                error = "QCOW2: encrypted images are not supported";
                return false;
            }

            clusterBits = Be32(h + 20);
            size = Be64(h + 24);
            uint32_t l1Size = Be32(h + 36);
            l1Offset = Be64(h + 40);
            refTableOffset = Be64(h + 48);
            uint32_t refClusters = Be32(h + 56);
            uint32_t snapshots = Be32(h + 60);

            if (version == 3)
            {
                uint64_t incompatible = Be64(h + 72);

                // разрешены только «грязный» (0) и «повреждён» (1 — тогда только чтение)
                if (incompatible & ~3ull)
                {
                    error = "QCOW2: unsupported features (external data / extended L2 / compression type)";
                    return false;
                }

                if (incompatible & 2)
                {
                    readOnly = true;
                }

                if (Be32(h + 96) != 4)
                {
                    readOnly = true;        // ширина счётчиков ссылок не 16 бит: пишем только 16-битные
                }
            }

            if (clusterBits < 9 || clusterBits > 21)
            {
                error = "QCOW2: bad cluster size";
                return false;
            }

            block = 1ull << clusterBits;
            l2Entries = (uint32_t)(block / 8);

            if (snapshots)
            {
                readOnly = true;            // кластеры общие со снимками: запись требует копирования
            }

            std::vector<uint8_t> raw((size_t)l1Size * 8);

            if (l1Size && !ReadAt(f, l1Offset, raw.data(), raw.size()))
            {
                error = "QCOW2: cannot read L1 table";
                return false;
            }

            l1.resize(l1Size);

            for (uint32_t i = 0; i < l1Size; i++)
            {
                l1[i] = Be64(&raw[(size_t)i * 8]);
            }

            refTableEntries = (uint32_t)((uint64_t)refClusters * block / 8);
            raw.assign((size_t)refTableEntries * 8, 0);

            if (refTableEntries && !ReadAt(f, refTableOffset, raw.data(), raw.size()))
            {
                readOnly = true;
            }

            refTable.resize(refTableEntries);

            for (uint32_t i = 0; i < refTableEntries; i++)
            {
                refTable[i] = Be64(&raw[(size_t)i * 8]);
            }

            return true;
        }

        std::vector<uint64_t>* Table(uint64_t offset)
        {
            auto it = l2.find(offset);

            if (it != l2.end())
            {
                return &it->second;
            }

            std::vector<uint8_t> raw((size_t)l2Entries * 8);

            if (!ReadAt(f, offset, raw.data(), raw.size()))
            {
                return nullptr;
            }

            std::vector<uint64_t>& t = l2[offset];
            t.resize(l2Entries);

            for (uint32_t i = 0; i < l2Entries; i++)
            {
                t[i] = Be64(&raw[(size_t)i * 8]);
            }

            return &t;
        }

        bool Map(uint64_t index, uint64_t& at) override
        {
            uint64_t i1 = index / l2Entries, i2 = index % l2Entries;
            at = 0;

            if (i1 >= l1.size())
            {
                return false;
            }

            uint64_t t = l1[(size_t)i1] & OffsetMask;

            if (!t)
            {
                return true;
            }

            std::vector<uint64_t>* table = Table(t);

            if (!table)
            {
                return false;
            }

            uint64_t e = (*table)[(size_t)i2];

            if (e & Compressed)
            {
                return false;               // сжатые кластеры (qemu-img convert -c) не читаем
            }

            if (e & 1)
            {
                return true;                // кластер нулей (v3)
            }

            at = e & OffsetMask;
            return true;
        }

        // счётчик ссылок кластера += 1 (16 бит; блок счётчиков выделяется при надобности)
        bool AddRef(uint64_t offset)
        {
            uint64_t cluster = offset >> clusterBits;
            uint64_t perBlock = block / 2;
            uint64_t ti = cluster / perBlock;

            if (ti >= refTable.size())
            {
                return false;
            }

            if ((refTable[(size_t)ti] & OffsetMask) == 0)
            {
                // новый блок счётчиков — в конец; он считает и самого себя, если попадает в свой диапазон
                uint64_t rb = EndAligned(block);

                if (!WriteZeros(f, rb, block))
                {
                    return false;
                }

                refTable[(size_t)ti] = rb;

                uint8_t e[8];
                PutBe64(e, rb);

                if (!WriteAt(f, refTableOffset + ti * 8, e, 8))
                {
                    return false;
                }

                if ((rb >> clusterBits) / perBlock == ti)
                {
                    uint8_t one[2];
                    PutBe16(one, 1);

                    if (!WriteAt(f, rb + ((rb >> clusterBits) % perBlock) * 2, one, 2))
                    {
                        return false;
                    }
                }
                else if (!AddRef(rb))
                {
                    return false;
                }
            }

            uint64_t at = (refTable[(size_t)ti] & OffsetMask) + (cluster % perBlock) * 2;
            uint8_t c[2];

            if (!ReadAt(f, at, c, 2))
            {
                return false;
            }

            uint16_t v = (uint16_t)((c[0] << 8) | c[1]);
            PutBe16(c, (uint16_t)(v + 1));
            return WriteAt(f, at, c, 2);
        }

        bool NewCluster(uint64_t& at)
        {
            at = EndAligned(block);
            return WriteZeros(f, at, block) && AddRef(at);
        }

        bool Allocate(uint64_t index, uint64_t& at) override
        {
            uint64_t i1 = index / l2Entries, i2 = index % l2Entries;
            uint8_t e[8];

            if ((l1[(size_t)i1] & OffsetMask) == 0)
            {
                uint64_t t = 0;

                if (!NewCluster(t))
                {
                    return false;
                }

                l1[(size_t)i1] = t | Copied;
                PutBe64(e, l1[(size_t)i1]);

                if (!WriteAt(f, l1Offset + i1 * 8, e, 8))
                {
                    return false;
                }

                l2[t].assign(l2Entries, 0);
            }

            uint64_t t = l1[(size_t)i1] & OffsetMask;
            std::vector<uint64_t>* table = Table(t);
            uint64_t data = 0;

            if (!table || !NewCluster(data))
            {
                return false;
            }

            (*table)[(size_t)i2] = data | Copied;
            PutBe64(e, data | Copied);

            if (!WriteAt(f, t + i2 * 8, e, 8))
            {
                return false;
            }

            at = data;
            return true;
        }
    };


    // ---------------- Parallels HDD ----------------

    class Parallels : public BlockImage
    {

    public:

        const char* Name() const override { return "Parallels HDD"; }

        bool clusters = false;      // записи BAT в кластерах ("WithouFreSpacExt"), иначе в секторах
        std::vector<uint32_t> bat;

        bool Open(std::string& error)
        {
            uint8_t h[64];

            if (!ReadAt(f, 0, h, sizeof(h)))
            {
                return false;
            }

            if (std::memcmp(h, "WithoutFreeSpace", 16) == 0) clusters = false;
            else if (std::memcmp(h, "WithouFreSpacExt", 16) == 0) clusters = true;
            else return false;

            uint32_t tracks = Le32(h + 28);
            uint32_t entries = Le32(h + 32);
            size = Le64(h + 36) * 512;
            block = (uint64_t)tracks * 512;

            if (tracks == 0 || entries == 0 || size == 0)
            {
                error = "Parallels: bad header";
                return false;
            }

            std::vector<uint8_t> raw((size_t)entries * 4);

            if (!ReadAt(f, 64, raw.data(), raw.size()))
            {
                error = "Parallels: cannot read BAT";
                return false;
            }

            bat.resize(entries);

            for (uint32_t i = 0; i < entries; i++)
            {
                bat[i] = Le32(&raw[i * 4]);
            }

            return true;
        }

        bool Map(uint64_t index, uint64_t& at) override
        {
            if (index >= bat.size())
            {
                return false;
            }

            uint32_t e = bat[(size_t)index];
            at = e == 0 ? 0 : (clusters ? (uint64_t)e * block : (uint64_t)e * 512);
            return true;
        }

        bool Allocate(uint64_t index, uint64_t& at) override
        {
            uint64_t start = EndAligned(clusters ? block : 512);

            if (!WriteZeros(f, start, block))
            {
                return false;
            }

            uint32_t e = (uint32_t)(clusters ? start / block : start / 512);
            uint8_t b[4];
            PutLe32(b, e);

            if (!WriteAt(f, 64 + index * 4, b, 4))
            {
                return false;
            }

            bat[(size_t)index] = e;
            at = start;
            return true;
        }
    };


    // ---------------- VMware VMDK ----------------

    // разреженный экстент (KDMV): каталог зерновых таблиц -> таблицы -> зёрна
    class VmdkSparse : public BlockImage
    {

    public:

        const char* Name() const override { return "VMDK"; }

        uint32_t gtEntries = 512;
        uint64_t gdOffset = 0, rgdOffset = 0;      // в байтах
        std::vector<uint32_t> gd, rgd;
        std::map<uint32_t, std::vector<uint32_t>> gts;      // сектор таблицы -> записи

        bool Open(std::string& error)
        {
            uint8_t h[512];

            if (!ReadAt(f, 0, h, sizeof(h)) || Le32(h) != 0x564D444B)
            {
                return false;
            }

            uint32_t flags = Le32(h + 8);
            size = Le64(h + 12) * 512;
            block = Le64(h + 20) * 512;
            gtEntries = Le32(h + 44);
            rgdOffset = Le64(h + 48) * 512;
            gdOffset = Le64(h + 56) * 512;

            if ((flags & (1u << 16)) || Le16(h + 77) != 0 || Le64(h + 56) == 0xFFFFFFFFFFFFFFFFull)
            {
                error = "VMDK: compressed (streamOptimized) images are not supported (convert to monolithicSparse)";
                return false;
            }

            if (block == 0 || gtEntries == 0 || size == 0)
            {
                error = "VMDK: bad header";
                return false;
            }

            if (!(flags & 2))
            {
                rgdOffset = 0;              // нет избыточного каталога
            }

            uint64_t gtCoverage = (uint64_t)gtEntries * block;
            uint32_t gdEntries = (uint32_t)((size + gtCoverage - 1) / gtCoverage);

            auto load = [&](uint64_t offset, std::vector<uint32_t>& out)
            {
                std::vector<uint8_t> raw((size_t)gdEntries * 4);

                if (!ReadAt(f, offset, raw.data(), raw.size()))
                {
                    return false;
                }

                out.resize(gdEntries);

                for (uint32_t i = 0; i < gdEntries; i++)
                {
                    out[i] = Le32(&raw[i * 4]);
                }

                return true;
            };

            if (!load(gdOffset, gd) || (rgdOffset && !load(rgdOffset, rgd)))
            {
                error = "VMDK: cannot read grain directory";
                return false;
            }

            return true;
        }

        std::vector<uint32_t>* Gt(uint32_t sector)
        {
            auto it = gts.find(sector);

            if (it != gts.end())
            {
                return &it->second;
            }

            std::vector<uint8_t> raw((size_t)gtEntries * 4);

            if (!ReadAt(f, (uint64_t)sector * 512, raw.data(), raw.size()))
            {
                return nullptr;
            }

            std::vector<uint32_t>& t = gts[sector];
            t.resize(gtEntries);

            for (uint32_t i = 0; i < gtEntries; i++)
            {
                t[i] = Le32(&raw[i * 4]);
            }

            return &t;
        }

        bool Map(uint64_t index, uint64_t& at) override
        {
            uint64_t gi = index / gtEntries, ti = index % gtEntries;
            at = 0;

            if (gi >= gd.size())
            {
                return false;
            }

            if (gd[(size_t)gi] == 0)
            {
                return true;
            }

            std::vector<uint32_t>* t = Gt(gd[(size_t)gi]);

            if (!t)
            {
                return false;
            }

            uint32_t e = (*t)[(size_t)ti];
            at = e <= 1 ? 0 : (uint64_t)e * 512;       // 1 — зерно нулей
            return true;
        }

        bool NewTable(uint64_t gi)
        {
            uint64_t bytes = ((uint64_t)gtEntries * 4 + 511) / 512 * 512;

            for (int copy = 0; copy < (rgdOffset ? 2 : 1); copy++)
            {
                uint64_t start = EndAligned(512);

                if (!WriteZeros(f, start, bytes))
                {
                    return false;
                }

                uint8_t e[4];
                PutLe32(e, (uint32_t)(start / 512));

                if (!WriteAt(f, (copy ? rgdOffset : gdOffset) + gi * 4, e, 4))
                {
                    return false;
                }

                (copy ? rgd : gd)[(size_t)gi] = (uint32_t)(start / 512);
            }

            gts[gd[(size_t)gi]].assign(gtEntries, 0);
            return true;
        }

        bool Allocate(uint64_t index, uint64_t& at) override
        {
            uint64_t gi = index / gtEntries, ti = index % gtEntries;

            if (gd[(size_t)gi] == 0 && !NewTable(gi))
            {
                return false;
            }

            std::vector<uint32_t>* t = Gt(gd[(size_t)gi]);
            uint64_t start = EndAligned(512);

            if (!t || !WriteZeros(f, start, block))
            {
                return false;
            }

            uint8_t e[4];
            PutLe32(e, (uint32_t)(start / 512));

            if (!WriteAt(f, (uint64_t)gd[(size_t)gi] * 512 + ti * 4, e, 4) ||
                (rgdOffset && rgd[(size_t)gi] && !WriteAt(f, (uint64_t)rgd[(size_t)gi] * 512 + ti * 4, e, 4)))
            {
                return false;
            }

            (*t)[(size_t)ti] = (uint32_t)(start / 512);
            at = start;
            return true;
        }
    };


    // описатель VMDK (текст): несколько экстентов подряд — плоские (FLAT, сырые данные со смещения) и разреженные
    class VmdkDescriptor : public PcImageFormat
    {

    public:

        const char* Name() const override { return "VMDK"; }

        struct Extent
        {
            uint64_t bytes = 0;
            FILE* file = nullptr;
            uint64_t offset = 0;                        // FLAT: начало данных в файле
            std::unique_ptr<VmdkSparse> sparse;         // SPARSE
            bool zero = false;                          // ZERO
        };

        std::vector<Extent> extents;
        uint64_t size = 0;

        ~VmdkDescriptor() override
        {
            for (Extent& e : extents)
            {
                if (e.file) fclose(e.file);
            }
        }

        uint64_t Size() const override { return size; }

        bool Open(const std::string& text, const std::string& path, bool ro, std::string& error)
        {
            std::filesystem::path dir = std::filesystem::path(std::u8string(reinterpret_cast<const char8_t*>(path.data()), path.size())).parent_path();
            std::istringstream in(text);
            std::string line;

            while (std::getline(in, line))
            {
                // RW 41943040 FLAT "disk-flat.vmdk" 0 | RW n SPARSE "disk-s001.vmdk" | RW n ZERO
                std::istringstream ls(line);
                std::string access, type;
                uint64_t sectors = 0;

                if (!(ls >> access >> sectors >> type) || (access != "RW" && access != "RDONLY" && access != "NOACCESS"))
                {
                    continue;
                }

                Extent e;
                e.bytes = sectors * 512;

                if (type == "ZERO")
                {
                    e.zero = true;
                }
                else
                {
                    size_t q1 = line.find('"'), q2 = line.find('"', q1 + 1);

                    if (q1 == std::string::npos || q2 == std::string::npos)
                    {
                        error = "VMDK: bad extent line";
                        return false;
                    }

                    std::string name = line.substr(q1 + 1, q2 - q1 - 1);
                    std::u8string u8 = (dir / std::filesystem::path(std::u8string(reinterpret_cast<const char8_t*>(name.data()), name.size()))).u8string();
                    std::string full(u8.begin(), u8.end());

                    e.file = ro || access == "RDONLY" ? nullptr : OpenUtf8(full, L"r+b");

                    if (!e.file)
                    {
                        e.file = OpenUtf8(full, L"rb");
                        readOnly = true;
                    }

                    if (!e.file)
                    {
                        error = "VMDK: extent file not found: " + name;
                        return false;
                    }

                    if (type == "FLAT" || type == "VMFS")
                    {
                        uint64_t off = 0;
                        ls.ignore(1 << 20, '"');
                        ls.ignore(1 << 20, '"');
                        ls >> off;
                        e.offset = off * 512;
                    }
                    else if (type == "SPARSE" || type == "VMFSSPARSE")
                    {
                        e.sparse = std::make_unique<VmdkSparse>();
                        e.sparse->f = e.file;

                        if (!e.sparse->Open(error))
                        {
                            if (error.empty()) error = "VMDK: bad sparse extent " + name;
                            return false;
                        }

                        readOnly = readOnly || e.sparse->readOnly;
                    }
                    else
                    {
                        error = "VMDK: unsupported extent type " + type;
                        return false;
                    }
                }

                size += e.bytes;
                extents.push_back(std::move(e));
            }

            if (extents.empty())
            {
                error = "VMDK: no extents in descriptor";
                return false;
            }

            return true;
        }

        template <class F>
        bool Each(uint64_t offset, uint32_t bytes, F fn)
        {
            uint64_t base = 0;

            for (Extent& e : extents)
            {
                if (bytes == 0)
                {
                    break;
                }

                if (offset < base + e.bytes)
                {
                    uint32_t n = (uint32_t)std::min<uint64_t>(bytes, base + e.bytes - offset);

                    if (!fn(e, offset - base, n))
                    {
                        return false;
                    }

                    offset += n;
                    bytes -= n;
                }

                base += e.bytes;
            }

            return bytes == 0;
        }

        bool Read(uint64_t offset, uint8_t* buffer, uint32_t bytes) override
        {
            return Each(offset, bytes, [&](Extent& e, uint64_t at, uint32_t n)
                {
                    bool ok = e.zero ? (std::memset(buffer, 0, n), true) :
                        (e.sparse ? e.sparse->Read(at, buffer, n) : ReadAt(e.file, e.offset + at, buffer, n));
                    buffer += n;
                    return ok;
                });
        }

        bool Write(uint64_t offset, const uint8_t* buffer, uint32_t bytes) override
        {
            if (readOnly)
            {
                return false;
            }

            return Each(offset, bytes, [&](Extent& e, uint64_t at, uint32_t n)
                {
                    bool ok = !e.zero && (e.sparse ? e.sparse->Write(at, buffer, n) : WriteAt(e.file, e.offset + at, buffer, n));
                    buffer += n;
                    return ok;
                });
        }

        void Flush() override
        {
            for (Extent& e : extents)
            {
                if (e.file) fflush(e.file);
            }
        }
    };
}


std::unique_ptr<PcImageFormat> OpenImageFormat(FILE* file, const std::string& path, bool readOnly, std::string& error)
{
    error.clear();

    uint8_t head[512] = {};
    uint64_t fileBytes = SizeOf(file);

    // описатель VMDK бывает меньше сектора
    if (fileBytes < 32 || !ReadAt(file, 0, head, (size_t)std::min<uint64_t>(fileBytes, 512)))
    {
        return nullptr;
    }

    bool small = fileBytes < 512;

    auto finish = [&](auto image) -> std::unique_ptr<PcImageFormat>
    {
        image->f = file;
        image->readOnly = readOnly;

        if (!image->Open(error))
        {
            return nullptr;
        }

        return image;
    };

    if (small) {}
    else if (Be32(head) == 0x514649FB) return finish(std::make_unique<Qcow2>());
    else if (Le32(head) == 0x00444551) return finish(std::make_unique<Qed>());
    else if (Le32(head + 0x40) == 0xBEDA107F) return finish(std::make_unique<Vdi>());
    else if (std::memcmp(head, "WithoutFreeSpace", 16) == 0 || std::memcmp(head, "WithouFreSpacExt", 16) == 0) return finish(std::make_unique<Parallels>());
    else if (Le32(head) == 0x564D444B) return finish(std::make_unique<VmdkSparse>());

    // текстовый описатель VMDK
    if (std::memcmp(head, "# Disk DescriptorFile", 21) == 0 && fileBytes < (1 << 20))
    {
        std::string text((size_t)fileBytes, '\0');

        if (!ReadAt(file, 0, text.data(), text.size()))
        {
            return nullptr;
        }

        auto d = std::make_unique<VmdkDescriptor>();

        if (!d->Open(text, path, readOnly, error))
        {
            return nullptr;
        }

        return d;
    }

    return nullptr;
}
