#pragma once
#include <atomic>

#include <cstdint>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>
#include <unordered_map>
#include <array>

#include "PcDiskFormats.h"


// Образ диска PC с секторами по 512 байт:
//   сырой файл (.img, .ima, .flp, .vfd, .hdd, .raw)
//   VHD фиксированный и динамический (определяется по подвалу "conectix" в конце файла)
//   QCOW2, QED (QEMU), VMDK (VMware), VDI (VirtualBox), HDD (Parallels) — см. PcDiskFormats
// Дискета определяется по флагу floppy и размеру (160 КБ .. 2.88 МБ).
// Запись идёт прямо в файл; динамический VHD растёт блоками по мере записи.
class PcDisk
{

public:

    PcDisk() = default;

    ~PcDisk();

    PcDisk(const PcDisk&) = delete;

    PcDisk& operator=(const PcDisk&) = delete;


    bool Open(const std::string& path, bool floppy);

    // часть файла как диск только для чтения (эмуляция дискеты El Torito внутри ISO)
    bool OpenRegion(const std::string& path, uint64_t offset, uint64_t bytes, bool floppy);

    // диск без файла образа (общая папка — виртуальный FAT32, см. PcShared)
    bool OpenVirtual(std::unique_ptr<PcImageFormat> virtualImage, const std::string& name);

    PcImageFormat* Image() const { return image.get(); }

    void Close();

    bool IsOpen() const { return file != nullptr || image != nullptr; }

    bool Read(uint64_t lba, uint32_t count, uint8_t* buffer);

    // счётчики секторов (для замеров dimocli)
    inline static std::atomic<uint64_t> sectorsRead{ 0 };

    // DIMOBOX_DISKSTAT=1: операции с файлом образа через ReadRaw/WriteRaw и кэш DDI.
    static void PrintIoStats();

    bool Write(uint64_t lba, uint32_t count, const uint8_t* buffer);

    // счётчики обращений (индикатор активности в окне машины, синхронизация общей папки)
    uint32_t reads = 0;
    uint32_t writes = 0;

    void Flush();


    // старый вызов: сырой пустой образ
    static bool CreateBlank(const std::string& path, uint32_t sizeMb);


    enum class Format { Raw, VhdFixed, VhdDynamic, Ddi, Other };

    // почему образ не открылся (формат узнан, но вариант не поддерживается)
    std::string error;

    std::string path;

    Format format = Format::Raw;

    bool floppy = false;

    bool readOnly = false;

    uint64_t sectors = 0;

    // геометрия BIOS (для INT 13h; у жёсткого диска — с трансляцией LBA)
    uint32_t cylinders = 0;
    uint32_t heads = 0;
    uint32_t sectorsPerTrack = 0;

    // тип дисковода для CMOS и INT 13h AH=08 (1=360K, 2=1.2M, 3=720K, 4=1.44M, 6=2.88M)
    uint8_t floppyType = 4;


private:

    FILE* file = nullptr;

    // QCOW2, VMDK, VDI, HDD, QED
    std::unique_ptr<PcImageFormat> image;

    uint64_t baseOffset = 0;

    // динамический VHD
    uint64_t batOffset = 0;
    uint32_t blockSize = 0;
    uint32_t bitmapBytes = 0;
    std::vector<uint32_t> bat;
    uint8_t footer[512] = {};

    // DDI: таблица смещений блоков (0 — блока нет)
    std::vector<uint64_t> ddiTable;
    uint64_t ddiTableOffset = 0;
    uint32_t ddiBlock = 0;
    uint32_t ddiCacheBlock = 0, ddiCacheWays = 0;
    std::vector<uint64_t> ddiCacheTags;
    std::vector<uint64_t> ddiCacheUse;
    uint64_t ddiCacheClock = 0;
    std::vector<uint8_t> ddiReadCache;

    bool OpenDdi();

    bool DdiAccess(uint64_t lba, uint32_t count, uint8_t* read, const uint8_t* write);

    void SetGeometry(uint64_t bytes);

    bool OpenVhd(uint64_t fileBytes);

    bool ReadRaw(uint64_t offset, void* buffer, size_t bytes);

    // загрузочная карта (Android): какие мегабайты файла образа читались в первые 3 минуты после открытия —
    // в <образ>.bootmap; при следующем открытии фоновый поток заранее читает их (как ReadyBoot в Windows):
    // поток машины не ждёт флеш-память, если образ вытеснен из кэша. DIMOBOX_NOBOOTMAP=1 — выключить
    std::vector<uint64_t> bootMap;
    uint64_t bootMapStartMs = 0;
    bool bootMapOn = false;
    uint32_t bootMapTick = 0;
    void BootMapStart();
    void BootMapNote(uint64_t offset, size_t bytes);
    void BootMapSave();

    bool WriteRaw(uint64_t offset, const void* buffer, size_t bytes);

    bool AllocateBlock(uint32_t block);

    std::unordered_map<uint64_t, std::array<uint8_t, 512>> overlay;

public:

    // DIMOBOX_DISK_VOLATILE=1 (замеры dimocli): запись в память, файл не меняется — прогоны со снимка повторяемы
    bool volatileWrites = false;

    // носитель только что сменили: int13 AH=16h (линия смены) сообщит гостю, и он перечитает дискету
    bool changed = false;
};


// Образ CD/DVD: .iso (сектора 2048 байт) или «сырой» .bin (2352 байта, режим 1).
class PcCdrom
{

public:

    PcCdrom() = default;

    ~PcCdrom();

    PcCdrom(const PcCdrom&) = delete;

    PcCdrom& operator=(const PcCdrom&) = delete;

    bool Open(const std::string& path);

    void Close();

    bool IsOpen() const { return file != nullptr; }

    // count секторов по 2048 байт
    bool Read(uint64_t lba, uint32_t count, uint8_t* buffer);

    // счётчики секторов (для замеров dimocli)
    inline static std::atomic<uint64_t> sectorsRead{ 0 };

    // счётчик чтений (индикатор активности)
    uint32_t reads = 0;

    std::string path;

    uint64_t sectors = 0;

    // носитель только что сменили: привод сообщит UNIT ATTENTION
    bool changed = false;

    // для GET EVENT STATUS NOTIFICATION: сообщить «новый носитель» (после открытия образа)
    bool mediaEvent = true;


private:

    FILE* file = nullptr;

    uint32_t rawSector = 2048;

    uint32_t dataOffset = 0;
};
