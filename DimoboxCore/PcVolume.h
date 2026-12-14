#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>


class PcDisk;
class PcCdrom;


// Файловые тома для оболочки Dimobox Core:
//   FAT12/16/32 на дискете или разделе жёсткого диска — чтение и запись
//   ISO 9660 на CD — только чтение
//   DimoFS в образе DimoboxOS.dmb — чтение и запись (файлы до 512 байт)
// Пути внутри тома: "\DIR\FILE.TXT" или "DIR/FILE.TXT", регистр не важен.

struct PcFileEntry
{
    std::string name;
    bool directory = false;
    uint32_t size = 0;
    // FAT: дата и время изменения (дата << 16 | время) и первый кластер — признак, что файл переписан (общая папка)
    uint32_t stamp = 0;
    uint32_t cluster = 0;
};


class PcVolume
{

public:

    virtual ~PcVolume() = default;

    // описание для команды disks: тип, размер
    virtual std::string Describe() = 0;

    virtual bool ReadOnly() { return false; }

    virtual bool List(const std::string& path, std::vector<PcFileEntry>& out) = 0;

    virtual bool IsDirectory(const std::string& path) = 0;

    virtual bool ReadFile(const std::string& path, std::vector<uint8_t>& data) = 0;

    virtual bool WriteFile(const std::string& path, const std::vector<uint8_t>& data) { (void)path; (void)data; return false; }

    virtual bool Remove(const std::string& path) { (void)path; return false; }

    virtual bool MakeDirectory(const std::string& path) { (void)path; return false; }

    // пакетная запись (сборка общей папки): таблица размещения пишется на диск не после каждого файла, а при выключении
    virtual void Batch(bool on) { (void)on; }
};


// FAT на диске: startLba и sectors — раздел (или весь диск для дискеты); nullptr — не FAT
std::unique_ptr<PcVolume> OpenFatVolume(PcDisk& disk, uint64_t startLba, uint64_t sectors);

// все тома диска: разделы FAT из MBR или «суперфлоппи» без таблицы разделов
std::vector<std::unique_ptr<PcVolume>> OpenDiskVolumes(PcDisk& disk);

std::unique_ptr<PcVolume> OpenIsoVolume(PcCdrom& cd);

// образ DimoboxOS (.dmb) по пути
std::unique_ptr<PcVolume> OpenDimoVolume(const std::string& path);

// DimoFS работающей DimoboxOS (графическая оболочка в самой DimoboxOS)
class Disk;
class FileSystem;
std::unique_ptr<PcVolume> OpenDimoVolume(Disk& disk, FileSystem& fs);

// разбор пути на части
std::vector<std::string> SplitPath(const std::string& path);

// разметка всего жёсткого диска: MBR и один раздел FAT16 (до 512 МБ) или FAT32 (больше).
// Все данные на диске стираются. description — что получилось.
bool FormatHardDisk(PcDisk& disk, std::string& description);

// разметка: scheme — "mbr" или "gpt"; fs — "fat16", "fat32", "auto", "ntfs" (пустой раздел для Windows) или "none"
bool PartitionDisk(PcDisk& disk, const std::string& scheme, const std::string& fs, std::string& description);
