#include "PcDisk.h"
#include <cstdlib>
#include "PcDiskFormats.h"
#include "DiskImage.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <filesystem>
#if defined(__ANDROID__)
#include <fcntl.h>
#include <sys/resource.h>
#include <thread>
#include <unistd.h>
#endif

namespace
{
    uint64_t BootMapNowMs()
    {
        return (uint64_t)std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    }
}


namespace
{

    bool EnvIsOne(const char* name)
    {
        char* value = nullptr;
        bool enabled = _dupenv_s(&value, nullptr, name) == 0 && value && std::strcmp(value, "1") == 0;
        std::free(value);
        return enabled;
    }

    const bool gDiskStat = EnvIsOne("DIMOBOX_DISKSTAT");
    const bool gDdiNoCache = EnvIsOne("DIMOBOX_DDI_NOCACHE");
    const bool gDdiLegacyCache = EnvIsOne("DIMOBOX_DDI_LEGACYCACHE");

    using IoClock = std::chrono::steady_clock;

    struct RawIoStats
    {
        std::atomic<uint64_t> requests{ 0 };
        std::atomic<uint64_t> bytes{ 0 };
        std::atomic<uint64_t> ns{ 0 };

        void Record(IoClock::time_point start, size_t transferred)
        {
            auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(IoClock::now() - start).count();
            requests.fetch_add(1, std::memory_order_relaxed);
            bytes.fetch_add(transferred, std::memory_order_relaxed);
            ns.fetch_add(elapsed, std::memory_order_relaxed);
        }

        void Print(const char* name) const
        {
            std::printf("diskstat %s requests %llu bytes %llu time_ns %llu\n", name,
                (unsigned long long)requests.load(std::memory_order_relaxed),
                (unsigned long long)bytes.load(std::memory_order_relaxed),
                (unsigned long long)ns.load(std::memory_order_relaxed));
        }
    };

    RawIoStats gRawReads;
    RawIoStats gRawWrites;
    std::atomic<uint64_t> gDdiHits{ 0 };
    std::atomic<uint64_t> gDdiMisses{ 0 };
    std::atomic<uint64_t> gDdiBypass{ 0 };


    struct FloppyFormat
    {
        uint64_t bytes;
        uint32_t cylinders;
        uint32_t heads;
        uint32_t sectors;
        uint8_t type;
    };

    const FloppyFormat FloppyFormats[] =
    {
        {  163840, 40, 1,  8, 1 },
        {  184320, 40, 1,  9, 1 },
        {  327680, 40, 2,  8, 1 },
        {  368640, 40, 2,  9, 1 },
        {  737280, 80, 2,  9, 3 },
        { 1228800, 80, 2, 15, 2 },
        { 1474560, 80, 2, 18, 4 },
        { 1720320, 80, 2, 21, 4 },      // DMF (дистрибутивы Windows 95)
        { 1763328, 82, 2, 21, 4 },
        { 2949120, 80, 2, 36, 6 },
    };


    std::filesystem::path Utf8Path(const std::string& text)
    {
        return std::filesystem::path(std::u8string(
            reinterpret_cast<const char8_t*>(text.data()), text.size()));
    }


    FILE* OpenFile(const std::string& path, const wchar_t* mode)
    {
        FILE* f = nullptr;

        if (_wfopen_s(&f, Utf8Path(path).wstring().c_str(), mode) != 0)
        {
            return nullptr;
        }

        return f;
    }


    uint32_t ReadBe32(const uint8_t* p)
    {
        return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
    }


    uint64_t ReadBe64(const uint8_t* p)
    {
        return ((uint64_t)ReadBe32(p) << 32) | ReadBe32(p + 4);
    }


    void WriteBe32(uint8_t* p, uint32_t v)
    {
        p[0] = (uint8_t)(v >> 24);
        p[1] = (uint8_t)(v >> 16);
        p[2] = (uint8_t)(v >> 8);
        p[3] = (uint8_t)v;
    }


    uint64_t FileSize(FILE* f)
    {
        if (_fseeki64(f, 0, SEEK_END) != 0) return 0;
        long long size = _ftelli64(f);
        return size < 0 ? 0 : (uint64_t)size;
    }

}



// ============================================================
// PcDisk
// ============================================================

PcDisk::~PcDisk()
{
    Close();
}


void PcDisk::SetGeometry(uint64_t bytes)
{
    sectors = bytes / 512;

    if (floppy)
    {
        // неизвестный размер дискеты считаем 1.44 МБ
        cylinders = 80;
        heads = 2;
        sectorsPerTrack = 18;
        floppyType = 4;

        for (const FloppyFormat& f : FloppyFormats)
        {
            if (f.bytes == bytes)
            {
                cylinders = f.cylinders;
                heads = f.heads;
                sectorsPerTrack = f.sectors;
                floppyType = f.type;
            }
        }

        return;
    }

    // жёсткий диск: трансляция LBA-assist, чтобы цилиндров было не больше 1024
    sectorsPerTrack = 63;

    const uint32_t headChoices[] = { 16, 32, 64, 128, 255 };

    heads = 255;

    for (uint32_t h : headChoices)
    {
        if (sectors / (h * 63ull) <= 1024)
        {
            heads = h;
            break;
        }
    }

    uint64_t cyl = sectors / (heads * 63ull);

    if (cyl == 0)
    {
        cyl = 1;
    }

    cylinders = (uint32_t)(cyl > 1024 ? 1024 : cyl);
}


bool PcDisk::Open(const std::string& imagePath, bool isFloppy)
{
    Close();

    file = OpenFile(imagePath, L"r+b");
    readOnly = false;

    if (!file)
    {
        file = OpenFile(imagePath, L"rb");
        readOnly = true;
    }

    if (!file)
    {
        return false;
    }

    path = imagePath;

    if (!isFloppy)
    {
        BootMapStart();
    }
    floppy = isFloppy;
    baseOffset = 0;
    format = Format::Raw;
    overlay.clear();

    if (char* v = nullptr; !isFloppy && _dupenv_s(&v, nullptr, "DIMOBOX_DISK_VOLATILE") == 0 && v)
    {
        volatileWrites = v[0] == '1';
        std::free(v);
    }

    // крупный буфер файла: меньше системных вызовов при чтении подряд
    setvbuf(file, nullptr, _IOFBF, 256 * 1024);

    uint64_t bytes = FileSize(file);

    if (OpenDdi())
    {
        return true;
    }

    // образы других виртуальных машин
    error.clear();
    image = OpenImageFormat(file, imagePath, readOnly, error);

    if (image)
    {
        format = Format::Other;
        readOnly = readOnly || image->readOnly;
        SetGeometry(image->Size());
        return sectors > 0;
    }

    if (!error.empty())
    {
        Close();
        return false;
    }

    if (bytes >= 512 + 512 && OpenVhd(bytes))
    {
        return true;
    }

    if (format != Format::Raw)
    {
        // VHD, который мы не умеем читать (например, разностный)
        Close();
        return false;
    }

    SetGeometry(bytes);

    if (sectors == 0)
    {
        Close();
        return false;
    }

    return true;
}


bool PcDisk::OpenVirtual(std::unique_ptr<PcImageFormat> virtualImage, const std::string& name)
{
    Close();

    if (!virtualImage)
    {
        return false;
    }

    image = std::move(virtualImage);
    path = name;
    floppy = false;
    baseOffset = 0;
    format = Format::Other;
    overlay.clear();
    volatileWrites = false;
    readOnly = image->readOnly;
    SetGeometry(image->Size());
    return sectors > 0;
}


bool PcDisk::OpenVhd(uint64_t fileBytes)
{
    uint8_t tail[512];

    if (!ReadRaw(fileBytes - 512, tail, 512) || std::memcmp(tail, "conectix", 8) != 0)
    {
        return false;
    }

    std::memcpy(footer, tail, 512);

    uint32_t type = ReadBe32(footer + 60);
    uint64_t size = ReadBe64(footer + 48);

    if (type == 2)
    {
        format = Format::VhdFixed;

        SetGeometry(size);

        return sectors > 0;
    }

    if (type != 3)
    {
        format = Format::VhdDynamic;     // помечаем как VHD, чтобы Open вернул ошибку
        return false;
    }

    format = Format::VhdDynamic;

    uint64_t headerOffset = ReadBe64(footer + 16);

    uint8_t header[1024];

    if (!ReadRaw(headerOffset, header, 1024) || std::memcmp(header, "cxsparse", 8) != 0)
    {
        return false;
    }

    batOffset = ReadBe64(header + 16);

    uint32_t entries = ReadBe32(header + 28);

    blockSize = ReadBe32(header + 32);

    if (blockSize == 0 || blockSize % 512 != 0)
    {
        return false;
    }

    uint32_t sectorsPerBlock = blockSize / 512;

    bitmapBytes = ((sectorsPerBlock / 8 + 511) / 512) * 512;

    std::vector<uint8_t> raw((size_t)entries * 4);

    if (!ReadRaw(batOffset, raw.data(), raw.size()))
    {
        return false;
    }

    bat.resize(entries);

    for (uint32_t i = 0; i < entries; i++)
    {
        bat[i] = ReadBe32(&raw[i * 4]);
    }

    SetGeometry(size);

    return sectors > 0;
}


bool PcDisk::OpenRegion(const std::string& imagePath, uint64_t offset, uint64_t bytes, bool isFloppy)
{
    Close();

    file = OpenFile(imagePath, L"rb");

    if (!file)
    {
        return false;
    }

    path = imagePath;
    floppy = isFloppy;
    readOnly = true;
    format = Format::Raw;
    baseOffset = offset;

    SetGeometry(bytes);

    return sectors > 0;
}


void PcDisk::Close()
{
    // сеанс короче трёх минут: всё равно сохранить карту (не меньше 20 с — иначе это не загрузка)
    if (bootMapOn && BootMapNowMs() - bootMapStartMs > 20000)
    {
        BootMapSave();
    }

    bootMapOn = false;
    image.reset();

    if (file)
    {
        fflush(file);
        fclose(file);
    }

    file = nullptr;
    bat.clear();
    ddiReadCache.clear();
    ddiCacheTags.clear();
    ddiCacheUse.clear();
    ddiCacheClock = 0;
}


void PcDisk::PrintIoStats()
{
    if (!gDiskStat)
    {
        return;
    }

    gRawReads.Print("ReadRaw");
    gRawWrites.Print("WriteRaw");
    std::printf("diskstat DDI hits %llu misses %llu bypass %llu\n",
        (unsigned long long)gDdiHits.load(std::memory_order_relaxed),
        (unsigned long long)gDdiMisses.load(std::memory_order_relaxed),
        (unsigned long long)gDdiBypass.load(std::memory_order_relaxed));
}


void PcDisk::BootMapStart()
{
#if defined(__ANDROID__)
    bootMapOn = false;

    if (getenv("DIMOBOX_NOBOOTMAP") || !file)
    {
        return;
    }

    const uint64_t fileBytes = FileSize(file);

    if (fileBytes < (64ull << 20))
    {
        return;
    }

    const size_t words = (size_t)((fileBytes >> 20) / 64 + 1);
    bootMap.assign(words, 0);

    // прошлая карта: подгрузить её мегабайты заранее, по порядку смещений
    std::vector<uint64_t> old(words, 0);

    if (FILE* f = fopen((path + ".bootmap").c_str(), "rb"))
    {
        size_t got = fread(old.data(), 8, words, f);
        fclose(f);
        old.resize(got);

        size_t count = 0;
        for (uint64_t v : old) count += (size_t)__builtin_popcountll(v);

        if (count)
        {
            std::string p = path;
            // Подсказка ядру (posix_fadvise WILLNEED) вместо чтения в буфер: раньше pread копировал каждый мегабайт к нам —
            // при образе уже в кэше это пустая работа на тех же больших ядрах, где идут процессоры гостя (профиль
            // загрузки Win10: ~7% всего времени в ядре Linux). Соседние мегабайты — одним вызовом, поток с низким
            // приоритетом. Старое поведение: DIMOBOX_BOOTMAPREAD=1
            const bool readCopy = getenv("DIMOBOX_BOOTMAPREAD") != nullptr;

            std::thread([p, old, readCopy]()
            {
                setpriority(PRIO_PROCESS, 0, 10);

                int fd = open(p.c_str(), O_RDONLY);

                if (fd < 0)
                {
                    return;
                }

                std::vector<char> buf(readCopy ? (1u << 20) : 0);
                const size_t total = old.size() * 64;

                for (size_t i = 0; i < total; i++)
                {
                    if (!((old[i >> 6] >> (i & 63)) & 1))
                    {
                        continue;
                    }

                    if (readCopy)
                    {
                        if (pread(fd, buf.data(), buf.size(), (off_t)((uint64_t)i << 20)) <= 0) break;
                        continue;
                    }

                    size_t end = i + 1;

                    while (end < total && ((old[end >> 6] >> (end & 63)) & 1))
                    {
                        end++;
                    }

                    posix_fadvise(fd, (off_t)((uint64_t)i << 20), (off_t)((uint64_t)(end - i) << 20), POSIX_FADV_WILLNEED);
                    i = end - 1;
                }

                close(fd);
            }).detach();

            if (getenv("DIMOBOX_BOOTMAPLOG")) std::printf("bootmap: prefetch %zu MB\n", count);
        }

        // новая карта — объединение со старой (короткий сеанс не потеряет её)
        for (size_t i = 0; i < old.size() && i < words; i++) bootMap[i] = old[i];
    }

    bootMapStartMs = BootMapNowMs();
    bootMapTick = 0;
    bootMapOn = true;
#endif
}


void PcDisk::BootMapNote(uint64_t offset, size_t bytes)
{
    for (uint64_t mb = offset >> 20; mb <= (offset + (bytes ? bytes - 1 : 0)) >> 20; mb++)
    {
        if ((mb >> 6) < bootMap.size()) bootMap[mb >> 6] |= 1ull << (mb & 63);
    }

    if ((++bootMapTick & 1023) == 0 && BootMapNowMs() - bootMapStartMs > 180000)
    {
        BootMapSave();
        bootMapOn = false;
    }
}


void PcDisk::BootMapSave()
{
#if defined(__ANDROID__)
    if (bootMap.empty())
    {
        return;
    }

    if (FILE* f = fopen((path + ".bootmap").c_str(), "wb"))
    {
        fwrite(bootMap.data(), 8, bootMap.size(), f);
        fclose(f);
    }
#endif
}


bool PcDisk::ReadRaw(uint64_t offset, void* buffer, size_t bytes)
{
    if (bootMapOn)
    {
        BootMapNote(offset, bytes);
    }

    auto start = gDiskStat ? IoClock::now() : IoClock::time_point{};
    bool seekOk = _fseeki64(file, (long long)offset, SEEK_SET) == 0;
    size_t transferred = seekOk ? fread(buffer, 1, bytes, file) : 0;

    if (gDiskStat)
    {
        gRawReads.Record(start, transferred);
    }

    return seekOk && transferred == bytes;
}


bool PcDisk::WriteRaw(uint64_t offset, const void* buffer, size_t bytes)
{
    auto start = gDiskStat ? IoClock::now() : IoClock::time_point{};
    bool seekOk = _fseeki64(file, (long long)offset, SEEK_SET) == 0;
    size_t transferred = seekOk ? fwrite(buffer, 1, bytes, file) : 0;

    if (gDiskStat)
    {
        gRawWrites.Record(start, transferred);
    }

    return seekOk && transferred == bytes;
}


bool PcDisk::AllocateBlock(uint32_t block)
{
    // новый блок пишется на место подвала, подвал переезжает в конец
    uint64_t fileBytes = FileSize(file);
    uint64_t blockStart = fileBytes - 512;

    std::vector<uint8_t> data(bitmapBytes + blockSize, 0);

    std::memset(data.data(), 0xFF, bitmapBytes);

    if (!WriteRaw(blockStart, data.data(), data.size()) ||
        !WriteRaw(blockStart + data.size(), footer, 512))
    {
        return false;
    }

    bat[block] = (uint32_t)(blockStart / 512);

    uint8_t entry[4];

    WriteBe32(entry, bat[block]);

    return WriteRaw(batOffset + (uint64_t)block * 4, entry, 4);
}


bool PcDisk::Read(uint64_t lba, uint32_t count, uint8_t* buffer)
{
    sectorsRead += count;

    reads++;

    if (!IsOpen() || lba + count > sectors)
    {
        return false;
    }

    if (volatileWrites && !overlay.empty())
    {
        bool ok = true;
        volatileWrites = false;
        ok = Read(lba, count, buffer);
        volatileWrites = true;

        for (uint32_t i = 0; i < count; i++)
        {
            auto it = overlay.find(lba + i);

            if (it != overlay.end())
            {
                std::memcpy(buffer + (size_t)i * 512, it->second.data(), 512);
            }
        }

        return ok;
    }

    if (format == Format::Ddi)
    {
        return DdiAccess(lba, count, buffer, nullptr);
    }

    if (image)
    {
        return image->Read(lba * 512, buffer, count * 512);
    }

    if (format != Format::VhdDynamic)
    {
        return ReadRaw(baseOffset + lba * 512, buffer, (size_t)count * 512);
    }

    uint32_t perBlock = blockSize / 512;

    // соседние секторы одного блока — одним чтением (раньше fseek+fread на каждые 512 байт: загрузка XP/Win7 с VHD
    // читает десятки тысяч секторов в секунду, и всё это в потоке процессора гостя)
    for (uint32_t i = 0; i < count; )
    {
        uint64_t s = lba + i;
        uint32_t block = (uint32_t)(s / perBlock);
        uint32_t index = (uint32_t)(s % perBlock);
        uint32_t run = std::min<uint32_t>(count - i, perBlock - index);

        uint8_t* out = buffer + (size_t)i * 512;

        if (block >= bat.size() || bat[block] == 0xFFFFFFFF)
        {
            std::memset(out, 0, (size_t)run * 512);
            i += run;
            continue;
        }

        uint64_t offset = (uint64_t)bat[block] * 512 + bitmapBytes + (uint64_t)index * 512;

        if (!ReadRaw(offset, out, (size_t)run * 512))
        {
            return false;
        }

        i += run;
    }

    return true;
}


bool PcDisk::Write(uint64_t lba, uint32_t count, const uint8_t* buffer)
{
    writes++;

    if (!IsOpen() || readOnly || lba + count > sectors)
    {
        return false;
    }

    if (volatileWrites)
    {
        for (uint32_t i = 0; i < count; i++)
        {
            std::memcpy(overlay[lba + i].data(), buffer + (size_t)i * 512, 512);
        }

        return true;
    }

    if (format == Format::Ddi)
    {
        return DdiAccess(lba, count, nullptr, buffer);
    }

    if (image)
    {
        return image->Write(lba * 512, buffer, count * 512);
    }

    if (format != Format::VhdDynamic)
    {
        return WriteRaw(baseOffset + lba * 512, buffer, (size_t)count * 512);
    }

    uint32_t perBlock = blockSize / 512;

    for (uint32_t i = 0; i < count; i++)
    {
        uint64_t s = lba + i;
        uint32_t block = (uint32_t)(s / perBlock);
        uint32_t index = (uint32_t)(s % perBlock);

        if (block >= bat.size())
        {
            return false;
        }

        if (bat[block] == 0xFFFFFFFF)
        {
            // нули в пустой блок писать незачем
            bool zero = true;

            for (int k = 0; k < 512 && zero; k++)
            {
                zero = buffer[(size_t)i * 512 + k] == 0;
            }

            if (zero)
            {
                continue;
            }

            if (!AllocateBlock(block))
            {
                return false;
            }
        }

        // блок уже есть: остаток команды в этом блоке — одной записью
        uint32_t run = std::min<uint32_t>(count - i, perBlock - index);
        uint64_t offset = (uint64_t)bat[block] * 512 + bitmapBytes + (uint64_t)index * 512;

        if (!WriteRaw(offset, buffer + (size_t)i * 512, (size_t)run * 512))
        {
            return false;
        }

        i += run - 1;
    }

    return true;
}


void PcDisk::Flush()
{
    if (image)
    {
        image->Flush();
    }

    if (file)
    {
        fflush(file);
    }
}


bool PcDisk::CreateBlank(const std::string& imagePath, uint32_t sizeMb)
{
    return CreateDiskImage(imagePath, sizeMb);
}



// ============================================================
// PcCdrom
// ============================================================

PcCdrom::~PcCdrom()
{
    Close();
}


bool PcCdrom::Open(const std::string& imagePath)
{
    Close();

    file = OpenFile(imagePath, L"rb");

    if (!file)
    {
        return false;
    }

    uint64_t bytes = FileSize(file);

    // «сырой» образ 2352 байта на сектор: данные режима 1 начинаются с байта 16
    if (bytes % 2352 == 0 && bytes % 2048 != 0)
    {
        rawSector = 2352;
        dataOffset = 16;
    }
    else
    {
        rawSector = 2048;
        dataOffset = 0;
    }

    sectors = bytes / rawSector;
    path = imagePath;
    changed = true;
    mediaEvent = true;

    if (sectors == 0)
    {
        Close();
        return false;
    }

    return true;
}


void PcCdrom::Close()
{
    if (file)
    {
        fclose(file);
    }

    file = nullptr;
    sectors = 0;
    path.clear();
}


bool PcCdrom::Read(uint64_t lba, uint32_t count, uint8_t* buffer)
{
    sectorsRead += count;

    reads++;

    if (!file || lba + count > sectors)
    {
        return false;
    }

    if (rawSector == 2048)
    {
        if (_fseeki64(file, (long long)(lba * 2048), SEEK_SET) != 0)
        {
            return false;
        }

        return fread(buffer, 2048, count, file) == count;
    }

    for (uint32_t i = 0; i < count; i++)
    {
        if (_fseeki64(file, (long long)((lba + i) * rawSector + dataOffset), SEEK_SET) != 0 ||
            fread(buffer + (size_t)i * 2048, 1, 2048, file) != 2048)
        {
            return false;
        }
    }

    return true;
}



// ============================================================
// DDI (Dimobox Disk Image)
// ============================================================

bool PcDisk::OpenDdi()
{
    uint8_t header[64];

    if (!ReadRaw(0, header, sizeof(header)) || std::memcmp(header, "DMBXDDI1", 8) != 0)
    {
        return false;
    }

    uint32_t version;
    uint64_t size;
    uint32_t entries;

    std::memcpy(&version, header + 8, 4);
    std::memcpy(&ddiBlock, header + 12, 4);
    std::memcpy(&size, header + 16, 8);
    std::memcpy(&ddiTableOffset, header + 24, 8);
    std::memcpy(&entries, header + 32, 4);

    if (version != 1 || ddiBlock == 0 || ddiBlock % 512 != 0 || size == 0)
    {
        return false;
    }

    ddiTable.resize(entries);

    // Кэшируем окна по 64 КиБ, а не целые блоки DDI (обычно 1 МиБ): при
    // случайных чтениях загрузчика не тянем мегабайт ради одного сектора.
    // 4-канальный кэш: до 8 МиБ RAM, сравнение только четырёх меток.
    // DIMOBOX_DDI_LEGACYCACHE=1 — старый алгоритм для сравнения.
    if (!gDdiNoCache && ddiBlock <= 8u * 1024 * 1024)
    {
        ddiCacheBlock = gDdiLegacyCache ? ddiBlock : std::min<uint32_t>(ddiBlock, 64u * 1024);
        size_t slots = std::min<size_t>(gDdiLegacyCache ? 8 : 128, (8u * 1024 * 1024) / ddiCacheBlock);
        ddiCacheWays = gDdiLegacyCache ? (uint32_t)slots : 4;
        ddiReadCache.resize((size_t)ddiCacheBlock * slots);
        ddiCacheTags.assign(slots, UINT64_MAX);
        ddiCacheUse.assign(slots, 0);
    }

    if (entries && !ReadRaw(ddiTableOffset, ddiTable.data(), (size_t)entries * 8))
    {
        return false;
    }

    format = Format::Ddi;

    SetGeometry(size);

    return sectors > 0;
}


bool PcDisk::DdiAccess(uint64_t lba, uint32_t count, uint8_t* read, const uint8_t* write)
{
    uint32_t perBlock = ddiBlock / 512;
    auto cacheFirst = [&](uint64_t tag) -> size_t
    {
        const uint64_t hash = tag ^ (tag >> 5) ^ (tag >> 10);
        return (size_t)(hash % (ddiCacheTags.size() / ddiCacheWays)) * ddiCacheWays;
    };

    while (count > 0)
    {
        uint64_t block = lba / perBlock;
        uint32_t index = (uint32_t)(lba % perBlock);
        uint32_t run = std::min<uint32_t>(count, perBlock - index);

        if (block >= ddiTable.size())
        {
            return false;
        }

        // Крупное последовательное чтение — сразу в выходной буфер: не дробим его
        // на окна и не вытесняем кэш мелких случайных запросов.
        if (read && !gDdiLegacyCache && ddiCacheBlock && run >= 2 * (ddiCacheBlock / 512) && ddiTable[block])
        {
            const size_t bytes = (size_t)run * 512;
            if (!ReadRaw(ddiTable[block] + (uint64_t)index * 512, read, bytes)) return false;
            if (gDiskStat) gDdiBypass.fetch_add(1, std::memory_order_relaxed);
            read += bytes;
            lba += run;
            count -= run;
            continue;
        }

        // Только мелкое чтение делим на окна. Запись остаётся цельной, а ниже
        // обновляются все пересекающиеся строки кэша.
        uint64_t tag = 0;
        uint32_t cacheOffset = 0;
        uint32_t cacheBase = 0;
        size_t first = 0, endSlot = 0;

        if (!ddiReadCache.empty())
        {
            const uint32_t perCache = ddiCacheBlock / 512;
            const uint32_t chunk = index / perCache;
            cacheOffset = (index % perCache) * 512;
            cacheBase = chunk * ddiCacheBlock;
            if (read) run = std::min(run, perCache - index % perCache);
            tag = block * ((ddiBlock - 1) / ddiCacheBlock + 1) + chunk;
            // Перемешиваем номер окна: шаг в целый блок не должен попадать в один набор.
            first = cacheFirst(tag);
            endSlot = first + ddiCacheWays;
        }

        size_t bytes = (size_t)run * 512;

        if (read)
        {
            if (ddiTable[block] == 0)
            {
                std::memset(read, 0, bytes);
            }
            else if (ddiReadCache.empty())
            {
                if (gDiskStat)
                {
                    gDdiBypass.fetch_add(1, std::memory_order_relaxed);
                }

                if (!ReadRaw(ddiTable[block] + (uint64_t)index * 512, read, bytes))
                {
                    return false;
                }
            }
            else
            {
                size_t slot = first;

                for (; slot < endSlot; slot++)
                {
                    if (ddiCacheTags[slot] == tag)
                    {
                        break;
                    }
                }

                if (gDiskStat)
                {
                    auto& counter = slot == endSlot ? gDdiMisses : gDdiHits;
                    counter.fetch_add(1, std::memory_order_relaxed);
                }

                if (slot == endSlot)
                {
                    slot = first;

                    for (size_t i = first + 1; i < endSlot; i++)
                    {
                        if (ddiCacheUse[i] < ddiCacheUse[slot])
                        {
                            slot = i;
                        }
                    }

                    uint8_t* cache = ddiReadCache.data() + slot * (size_t)ddiCacheBlock;
                    // Короткое чтение не должно оставить старую метку над частично заменёнными данными.
                    ddiCacheTags[slot] = UINT64_MAX;

                    if (!ReadRaw(ddiTable[block] + cacheBase, cache, std::min(ddiCacheBlock, ddiBlock - cacheBase)))
                    {
                        return false;
                    }

                    ddiCacheTags[slot] = tag;
                }

                ddiCacheUse[slot] = ++ddiCacheClock;
                std::memcpy(read, ddiReadCache.data() + slot * (size_t)ddiCacheBlock + cacheOffset, bytes);
            }

            read += bytes;
        }
        else
        {
            if (ddiTable[block] == 0)
            {
                // нули в пустой блок не пишем
                bool zero = true;

                for (size_t i = 0; i < bytes && zero; i++)
                {
                    zero = write[i] == 0;
                }

                if (zero)
                {
                    write += bytes;
                    lba += run;
                    count -= run;
                    continue;
                }

                // новый блок в конце файла (выровнен на 4 КБ)
                uint64_t end = FileSize(file);

                end = (end + 4095) / 4096 * 4096;

                uint8_t last = 0;

                if (!WriteRaw(end + ddiBlock - 1, &last, 1))
                {
                    return false;
                }

                ddiTable[block] = end;

                if (!WriteRaw(ddiTableOffset + block * 8, &ddiTable[block], 8))
                {
                    return false;
                }
            }

            if (!WriteRaw(ddiTable[block] + (uint64_t)index * 512, write, bytes))
            {
                return false;
            }

            if (!ddiReadCache.empty())
            {
                const uint32_t start = index * 512;
                uint32_t at = start;
                const uint32_t stop = start + (uint32_t)bytes;
                const uint64_t chunks = (ddiBlock - 1) / ddiCacheBlock + 1;
                while (at < stop)
                {
                    const uint32_t offset = at % ddiCacheBlock;
                    const uint32_t n = std::min(stop - at, ddiCacheBlock - offset);
                    const uint64_t writeTag = block * chunks + at / ddiCacheBlock;
                    const size_t writeFirst = cacheFirst(writeTag);
                    for (size_t slot = writeFirst; slot < writeFirst + ddiCacheWays; slot++)
                    {
                        if (ddiCacheTags[slot] == writeTag)
                        {
                            std::memcpy(ddiReadCache.data() + slot * (size_t)ddiCacheBlock + offset, write + at - start, n);
                            ddiCacheUse[slot] = ++ddiCacheClock;
                            break;
                        }
                    }
                    at += n;
                }
            }

            write += bytes;
        }

        lba += run;
        count -= run;
    }

    return true;
}
