#include "Executable.h"
#include "MemoryMap.h"


ExeResult DimoExecutable::Parse(
    const std::string& bytes,
    DimoExecutable& out
)
{
    if (bytes.size() < (size_t)HeaderSize)
    {
        return ExeResult::InvalidFormat;
    }


    const unsigned char* d =
        reinterpret_cast<const unsigned char*>(bytes.data());


    if (d[0] != 'D' || d[1] != 'E' ||
        d[2] != 'X' || d[3] != 'E')
    {
        return ExeResult::InvalidFormat;
    }


    if (d[4] != CurrentVersion && d[4] != X86Version)
    {
        return ExeResult::UnsupportedVersion;
    }


    unsigned int entry = d[6] | (d[7] << 8);

    unsigned int size = d[8] | (d[9] << 8);


    if (size == 0)
    {
        return ExeResult::InvalidFormat;
    }


    // версия 1 — область программы 704 байта; версия 2 — расширенная RAM
    unsigned int capacity = d[4] == X86Version
        ? (unsigned int)MemoryMap::X86ProgramCapacity
        : (unsigned int)MemoryMap::ProgramCapacity;

    if (size > capacity)
    {
        return ExeResult::TooLarge;
    }


    // заголовок обещает больше байт, чем есть в файле
    if (bytes.size() < (size_t)HeaderSize + size)
    {
        return ExeResult::InvalidFormat;
    }


    if (entry >= size)
    {
        return ExeResult::InvalidEntry;
    }


    out.version = d[4];

    out.entryPoint = entry;

    out.code.assign(
        d + HeaderSize,
        d + HeaderSize + size
    );


    return ExeResult::Ok;
}



std::string DimoExecutable::Build(
    const std::vector<unsigned char>& code,
    unsigned int entryPoint,
    unsigned char version
)
{
    DimoExeHeader header;

    header.magic[0] = 'D';
    header.magic[1] = 'E';
    header.magic[2] = 'X';
    header.magic[3] = 'E';

    header.version = version;

    header.reserved = 0;

    header.entryPoint[0] = (unsigned char)(entryPoint & 0xFF);
    header.entryPoint[1] = (unsigned char)((entryPoint >> 8) & 0xFF);

    header.programSize[0] = (unsigned char)(code.size() & 0xFF);
    header.programSize[1] = (unsigned char)((code.size() >> 8) & 0xFF);


    std::string result(
        reinterpret_cast<const char*>(&header),
        sizeof(header)
    );


    for (unsigned char byte : code)
    {
        result += (char)byte;
    }


    return result;
}
