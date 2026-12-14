#pragma once

#include <string>
#include <vector>

// у windows.h есть макросы CreateFile/DeleteFile/ReadFile/WriteFile
#ifdef CreateFile
#undef CreateFile
#endif
#ifdef DeleteFile
#undef DeleteFile
#endif
#ifdef ReadFile
#undef ReadFile
#endif
#ifdef WriteFile
#undef WriteFile
#endif


class Disk;


enum class FsResult
{
    Ok,
    NotFound,
    AlreadyExists,
    InvalidName,
    TooLarge,
    DiskFull,
    IoError,
    NotMounted
};


// DimoFS - простая файловая система внутри образа DimoboxOS.dmb.
//
// Раскладка образа (совместима со старым загрузчиком):
//
//   [0..5]            DimoHeader  (DIMO, version, programSize)
//   [6..6+prog)       программа ОС
//   fsBase = 6+prog   область DimoFS:
//       4 байта       "DFS1"
//       32 * 36 байт  таблица файлов: used(1) name(33, нуль-терминатор) size(2, LE)
//       32 * 512 байт данные: у каждого слота своя фиксированная область
//
// Файловая система работает прямо на байтах Disk (без копии в RAM),
// каждое изменение сразу сохраняется в образ. Используется только
// из потока CPU, поэтому блокировок нет.

class FileSystem
{

public:

    static const int MaxFiles = 32;
    static const int MaxNameLength = 32;
    static const int MaxFileSize = 512;


    FileSystem();


    // подключает файловую систему к диску; если области DimoFS ещё нет
    // (старый образ), создаёт её и сохраняет образ
    FsResult Mount(Disk& disk);


    FsResult CreateFile(
        const std::string& name
    );

    // создаёт файл, если его нет, и полностью заменяет содержимое
    FsResult WriteFile(
        const std::string& name,
        const std::string& text
    );

    FsResult ReadFile(
        const std::string& name,
        std::string& out
    );

    FsResult DeleteFile(
        const std::string& name
    );

    bool Exists(
        const std::string& name
    );

    std::vector<std::string> ListFiles();


    static bool IsValidName(
        const std::string& name
    );

    static const char* Describe(
        FsResult result
    );


private:

    Disk* disk;

    int base;       // смещение области DimoFS в образе

    bool mounted;


    int EntryOffset(int slot) const;

    int DataOffset(int slot) const;

    bool SlotUsed(int slot);

    std::string SlotName(int slot);

    int SlotSize(int slot);

    int FindSlot(const std::string& name);

    int FindFreeSlot();

    FsResult Format();

    FsResult Commit();

};
