#include "DiskImage.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <random>
#include <vector>


namespace
{

    std::filesystem::path Utf8Path(const std::string& text)
    {
        return std::filesystem::path(std::u8string(
            reinterpret_cast<const char8_t*>(text.data()), text.size()));
    }


    void Be32(uint8_t* p, uint32_t v)
    {
        p[0] = (uint8_t)(v >> 24);
        p[1] = (uint8_t)(v >> 16);
        p[2] = (uint8_t)(v >> 8);
        p[3] = (uint8_t)v;
    }


    void Be64(uint8_t* p, uint64_t v)
    {
        Be32(p, (uint32_t)(v >> 32));
        Be32(p + 4, (uint32_t)v);
    }


    uint32_t Checksum(const uint8_t* data, int size, int skip)
    {
        uint32_t sum = 0;

        for (int i = 0; i < size; i++)
        {
            if (i < skip || i >= skip + 4)
            {
                sum += data[i];
            }
        }

        return ~sum;
    }


    // геометрия CHS по спецификации VHD
    void VhdGeometry(uint64_t size, uint16_t& cylinders, uint8_t& heads, uint8_t& spt)
    {
        uint64_t total = size / 512;

        if (total > 65535ull * 16 * 255)
        {
            total = 65535ull * 16 * 255;
        }

        uint64_t cth;

        if (total >= 65535ull * 16 * 63)
        {
            spt = 255;
            heads = 16;
            cth = total / spt;
        }
        else
        {
            spt = 17;
            cth = total / spt;

            uint64_t h = (cth + 1023) / 1024;

            if (h < 4)
            {
                h = 4;
            }

            if (cth >= h * 1024 || h > 16)
            {
                spt = 31;
                h = 16;
                cth = total / spt;
            }

            if (cth >= h * 1024)
            {
                spt = 63;
                h = 16;
                cth = total / spt;
            }

            heads = (uint8_t)h;
        }

        cylinders = (uint16_t)(cth / heads);
    }

}



bool HasExtension(const std::string& path, const char* ext)
{
    size_t n = std::strlen(ext);

    if (path.size() < n)
    {
        return false;
    }

    for (size_t i = 0; i < n; i++)
    {
        char a = (char)std::tolower((unsigned char)path[path.size() - n + i]);
        char b = (char)std::tolower((unsigned char)ext[i]);

        if (a != b)
        {
            return false;
        }
    }

    return true;
}



bool CreateRawDisk(const std::string& path, uint32_t sizeMb)
{
    FILE* f = nullptr;

    if (_wfopen_s(&f, Utf8Path(path).wstring().c_str(), L"wb") != 0 || !f)
    {
        return false;
    }

    long long size = (long long)sizeMb * 1024 * 1024;

    bool ok = _fseeki64(f, size - 1, SEEK_SET) == 0 && fputc(0, f) != EOF;

    fclose(f);

    return ok;
}



bool CreateVhdDisk(const std::string& path, uint32_t sizeMb)
{
    const uint32_t blockSize = 2 * 1024 * 1024;

    uint64_t size = (uint64_t)sizeMb * 1024 * 1024;
    uint32_t entries = (uint32_t)((size + blockSize - 1) / blockSize);
    uint32_t batBytes = ((entries * 4 + 511) / 512) * 512;

    // подвал (footer): копия в начале файла и в конце
    uint8_t footer[512] = {};

    std::memcpy(footer, "conectix", 8);
    Be32(footer + 8, 0x00000002);
    Be32(footer + 12, 0x00010000);
    Be64(footer + 16, 512);

    // секунды с 1 января 2000 года
    auto now = std::chrono::system_clock::now().time_since_epoch();
    uint64_t seconds = (uint64_t)std::chrono::duration_cast<std::chrono::seconds>(now).count();

    Be32(footer + 24, (uint32_t)(seconds - 946684800ull));
    std::memcpy(footer + 28, "dmbx", 4);
    Be32(footer + 32, 0x00010000);
    std::memcpy(footer + 36, "Wi2k", 4);
    Be64(footer + 40, size);
    Be64(footer + 48, size);

    uint16_t cylinders;
    uint8_t heads;
    uint8_t spt;

    VhdGeometry(size, cylinders, heads, spt);

    footer[56] = (uint8_t)(cylinders >> 8);
    footer[57] = (uint8_t)cylinders;
    footer[58] = heads;
    footer[59] = spt;

    Be32(footer + 60, 3);       // динамический диск

    std::mt19937_64 random((uint64_t)now.count());

    for (int i = 0; i < 16; i++)
    {
        footer[68 + i] = (uint8_t)random();
    }

    Be32(footer + 64, Checksum(footer, 512, 64));

    // заголовок динамического диска
    uint8_t header[1024] = {};

    std::memcpy(header, "cxsparse", 8);
    Be64(header + 8, 0xFFFFFFFFFFFFFFFFull);
    Be64(header + 16, 512 + 1024);
    Be32(header + 24, 0x00010000);
    Be32(header + 28, entries);
    Be32(header + 32, blockSize);
    Be32(header + 36, Checksum(header, 1024, 36));

    std::vector<uint8_t> bat(batBytes, 0xFF);

    FILE* f = nullptr;

    if (_wfopen_s(&f, Utf8Path(path).wstring().c_str(), L"wb") != 0 || !f)
    {
        return false;
    }

    bool ok =
        fwrite(footer, 1, 512, f) == 512 &&
        fwrite(header, 1, 1024, f) == 1024 &&
        fwrite(bat.data(), 1, bat.size(), f) == bat.size() &&
        fwrite(footer, 1, 512, f) == 512;

    fclose(f);

    return ok;
}



bool CreateDdiDisk(const std::string& path, uint32_t sizeMb)
{
    uint64_t size = (uint64_t)sizeMb * 1024 * 1024;
    uint32_t entries = (uint32_t)((size + DdiBlockSize - 1) / DdiBlockSize);
    uint64_t tableBytes = (((uint64_t)entries * 8 + 4095) / 4096) * 4096;

    std::vector<uint8_t> header(DdiHeaderSize, 0);

    std::memcpy(header.data(), "DMBXDDI1", 8);

    auto put32 = [&](size_t at, uint32_t v) { std::memcpy(&header[at], &v, 4); };
    auto put64 = [&](size_t at, uint64_t v) { std::memcpy(&header[at], &v, 8); };

    put32(8, 1);                    // версия
    put32(12, DdiBlockSize);
    put64(16, size);
    put64(24, DdiHeaderSize);       // таблица сразу за заголовком
    put32(32, entries);

    const char* label = "Dimobox Disk Image";

    std::memcpy(&header[64], label, std::strlen(label));

    FILE* f = nullptr;

    if (_wfopen_s(&f, Utf8Path(path).wstring().c_str(), L"wb") != 0 || !f)
    {
        return false;
    }

    std::vector<uint8_t> table((size_t)tableBytes, 0);

    bool ok = fwrite(header.data(), 1, header.size(), f) == header.size() &&
        fwrite(table.data(), 1, table.size(), f) == table.size();

    fclose(f);

    return ok;
}


namespace
{
    void PutLe(std::vector<uint8_t>& b, size_t at, uint64_t v, int bytes)
    {
        for (int i = 0; i < bytes; i++) b[at + (size_t)i] = (uint8_t)(v >> (8 * i));
    }

    void PutBe(std::vector<uint8_t>& b, size_t at, uint64_t v, int bytes)
    {
        for (int i = 0; i < bytes; i++) b[at + (size_t)i] = (uint8_t)(v >> (8 * (bytes - 1 - i)));
    }

    bool WriteWhole(const std::string& path, const std::vector<uint8_t>& data)
    {
        FILE* f = nullptr;

        if (_wfopen_s(&f, Utf8Path(path).wstring().c_str(), L"wb") != 0 || !f)
        {
            return false;
        }

        bool ok = fwrite(data.data(), 1, data.size(), f) == data.size();
        fclose(f);
        return ok;
    }
}


bool CreateVdiDisk(const std::string& path, uint32_t sizeMb)
{
    const uint64_t block = 1024 * 1024;
    uint64_t size = (uint64_t)sizeMb * 1024 * 1024;
    uint32_t blocks = (uint32_t)((size + block - 1) / block);
    uint32_t offBlocks = 0x200;
    uint32_t offData = (uint32_t)((offBlocks + (uint64_t)blocks * 4 + 0xFFFFF) / 0x100000 * 0x100000);
    std::vector<uint8_t> b(offData, 0);
    const char* text = "<<< Oracle VM VirtualBox Disk Image >>>\n";

    std::memcpy(b.data(), text, std::strlen(text));
    PutLe(b, 0x40, 0xBEDA107F, 4);
    PutLe(b, 0x44, 0x00010001, 4);          // версия 1.1
    PutLe(b, 0x48, 0x190, 4);               // размер заголовка
    PutLe(b, 0x4C, 1, 4);                   // динамический
    PutLe(b, 0x154, offBlocks, 4);
    PutLe(b, 0x158, offData, 4);
    PutLe(b, 0x168, 512, 4);                // байт в секторе (старая геометрия)
    PutLe(b, 0x170, size, 8);
    PutLe(b, 0x178, block, 4);
    PutLe(b, 0x180, blocks, 4);
    PutLe(b, 0x184, 0, 4);

    // UUID образа и изменения: случайные (версия 4)
    std::mt19937_64 rng((uint64_t)std::chrono::steady_clock::now().time_since_epoch().count());

    for (size_t at : { (size_t)0x188, (size_t)0x198 })
    {
        PutLe(b, at, rng(), 8);
        PutLe(b, at + 8, rng(), 8);
        b[at + 6] = (uint8_t)((b[at + 6] & 0x0F) | 0x40);
        b[at + 8] = (uint8_t)((b[at + 8] & 0x3F) | 0x80);
    }

    for (uint32_t i = 0; i < blocks; i++)
    {
        PutLe(b, offBlocks + (size_t)i * 4, 0xFFFFFFFF, 4);
    }

    return WriteWhole(path, b);
}


bool CreateVmdkDisk(const std::string& path, uint32_t sizeMb)
{
    const uint64_t grain = 128;             // секторов (64 КБ)
    const uint64_t gtEntries = 512;
    uint64_t capacity = (uint64_t)sizeMb * 2048;
    uint64_t gdEntries = (capacity + grain * gtEntries - 1) / (grain * gtEntries);
    uint64_t descOffset = 1, descSize = 20;
    uint64_t gdOffset = descOffset + descSize;
    uint64_t gdSectors = (gdEntries * 4 + 511) / 512;
    uint64_t gtOffset = gdOffset + gdSectors;
    uint64_t gtSectors = gtEntries * 4 / 512;
    uint64_t end = gtOffset + gdEntries * gtSectors;
    uint64_t overHead = (end + grain - 1) / grain * grain;

    std::vector<uint8_t> b((size_t)overHead * 512, 0);

    PutLe(b, 0, 0x564D444B, 4);             // KDMV
    PutLe(b, 4, 1, 4);
    PutLe(b, 8, 1, 4);                      // проверка перевода строк
    PutLe(b, 12, capacity, 8);
    PutLe(b, 20, grain, 8);
    PutLe(b, 28, descOffset, 8);
    PutLe(b, 36, descSize, 8);
    PutLe(b, 44, gtEntries, 4);
    PutLe(b, 48, 0, 8);                     // без избыточного каталога
    PutLe(b, 56, gdOffset, 8);
    PutLe(b, 64, overHead, 8);
    b[72] = 0;
    b[73] = '\n'; b[74] = ' '; b[75] = '\r'; b[76] = '\n';

    std::string name = Utf8Path(path).filename().u8string().empty() ? "disk.vmdk" :
        std::string((const char*)Utf8Path(path).filename().u8string().c_str());
    uint64_t cylinders = std::min<uint64_t>(capacity / (16 * 63), 65535);
    std::string desc = "# Disk DescriptorFile\nversion=1\nencoding=\"UTF-8\"\nCID=fffffffe\nparentCID=ffffffff\n"
        "createType=\"monolithicSparse\"\n\n# Extent description\nRW " + std::to_string(capacity) + " SPARSE \"" + name + "\"\n\n"
        "# The Disk Data Base\n#DDB\n\nddb.virtualHWVersion = \"4\"\nddb.geometry.cylinders = \"" + std::to_string(cylinders) +
        "\"\nddb.geometry.heads = \"16\"\nddb.geometry.sectors = \"63\"\nddb.adapterType = \"ide\"\n";

    if (desc.size() > descSize * 512)
    {
        return false;
    }

    std::memcpy(b.data() + descOffset * 512, desc.data(), desc.size());

    // каталог: таблицы зёрен заранее (как у VMware), зёрна — по мере записи
    for (uint64_t i = 0; i < gdEntries; i++)
    {
        PutLe(b, (size_t)(gdOffset * 512 + i * 4), gtOffset + i * gtSectors, 4);
    }

    return WriteWhole(path, b);
}


bool CreateQcow2Disk(const std::string& path, uint32_t sizeMb)
{
    const uint64_t cluster = 65536;
    uint64_t size = (uint64_t)sizeMb * 1024 * 1024;
    uint64_t l2Cover = (cluster / 8) * cluster;
    uint64_t l1Size = (size + l2Cover - 1) / l2Cover;
    uint64_t l1Clusters = (l1Size * 8 + cluster - 1) / cluster;

    // кластер 0 — заголовок, 1 — таблица счётчиков ссылок, 2 — блок счётчиков, 3.. — L1
    uint64_t clusters = 3 + l1Clusters;
    std::vector<uint8_t> b((size_t)(clusters * cluster), 0);

    PutBe(b, 0, 0x514649FB, 4);
    PutBe(b, 4, 3, 4);                      // версия 3
    PutBe(b, 20, 16, 4);                    // кластер 2^16
    PutBe(b, 24, size, 8);
    PutBe(b, 36, l1Size, 4);
    PutBe(b, 40, 3 * cluster, 8);           // L1
    PutBe(b, 48, cluster, 8);               // таблица счётчиков
    PutBe(b, 56, 1, 4);
    PutBe(b, 96, 4, 4);                     // счётчики 16 бит
    PutBe(b, 100, 104, 4);                  // длина заголовка

    PutBe(b, (size_t)cluster, 2 * cluster, 8);

    for (uint64_t i = 0; i < clusters; i++)
    {
        PutBe(b, (size_t)(2 * cluster + i * 2), 1, 2);
    }

    return WriteWhole(path, b);
}


bool CreateDiskImage(const std::string& path, uint32_t sizeMb)
{
    if (HasExtension(path, ".vdi"))
    {
        return CreateVdiDisk(path, sizeMb);
    }

    if (HasExtension(path, ".vmdk"))
    {
        return CreateVmdkDisk(path, sizeMb);
    }

    if (HasExtension(path, ".qcow2"))
    {
        return CreateQcow2Disk(path, sizeMb);
    }

    if (HasExtension(path, ".vhd"))
    {
        return CreateVhdDisk(path, sizeMb);
    }

    if (HasExtension(path, ".ddi"))
    {
        return CreateDdiDisk(path, sizeMb);
    }

    return CreateRawDisk(path, sizeMb);
}
