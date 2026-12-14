#pragma once

#include <string>
#include <vector>


// Формат исполняемых файлов DEXE (собственный, не PE).
//
// Файл в DimoFS:
//
//   offset  size  поле
//   0       4     magic        "DEXE"
//   4       1     version      1 — набор команд Dimobox (opcode 0x10..0x65)
//                              2 — подмножество IA-32 (см. CpuX86.cpp)
//   5       1     reserved     0
//   6       2     entryPoint   смещение точки входа от начала кода (LE)
//   8       2     programSize  размер кода в байтах (LE)
//   10      N     code         байты для Dimobox CPU
//
// Код загружается в MemoryMap::ProgramStart, управление получает entryPoint.
// Версия 1 и 2 имеют одинаковую обёртку; различается только декодер.
struct DimoExeHeader
{
    unsigned char magic[4];

    unsigned char version;

    unsigned char reserved;

    unsigned char entryPoint[2];

    unsigned char programSize[2];
};


enum class ExeResult
{
    Ok,
    InvalidFormat,
    UnsupportedVersion,
    TooLarge,
    InvalidEntry
};


class DimoExecutable
{

public:

    static const int HeaderSize = 10;

    // версия набора команд Dimobox (1) — её выбирает ассемблер по умолчанию
    static const unsigned char CurrentVersion = 1;

    // версия с декодером IA-32 (подмножество)
    static const unsigned char X86Version = 2;


    unsigned char version = CurrentVersion;

    unsigned int entryPoint = 0;

    std::vector<unsigned char> code;


    // разбирает и проверяет файл целиком; out заполняется только при Ok
    static ExeResult Parse(
        const std::string& bytes,
        DimoExecutable& out
    );

    // собирает файл DEXE из кода и точки входа
    static std::string Build(
        const std::vector<unsigned char>& code,
        unsigned int entryPoint,
        unsigned char version = CurrentVersion
    );

};
