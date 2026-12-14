#pragma once


// Карта RAM Dimobox.
//
// RAM физически 1 KB (Memory::data[1024]); Bus отображает в неё адреса < 1024.
// Адреса выше 1024 к RAM не относятся (0x1000 — VGA, 0x4000 — Disk).
//
//   0x000 - 0x0FF  OS         программа ОС (загружает BootLoader)
//   0x100 - 0x3BF  Program    программы DEXE (загружает ProgramLoader)
//   0x3C0 - 0x3FF  Stack      стек программ: растёт вниз от StackEnd; PUSH/POP/CALL/RET

namespace MemoryMap
{
    const int RamSize = 1024;

    const int OsStart = 0x000;
    const int OsEnd = 0x100;

    const int ProgramStart = 0x100;
    const int ProgramEnd = 0x3C0;

    const int StackStart = 0x3C0;
    const int StackEnd = 0x400;

    // сколько байт кода помещается в область программы
    const int ProgramCapacity = ProgramEnd - ProgramStart;

    // RAM, с которой программа может работать через LOAD/STORE:
    // её собственная область и стек. ОС и устройства (VGA, диск) недоступны.
    const int UserStart = ProgramStart;
    const int UserEnd = StackEnd;


    // ---- расширенная память (версия DEXE 2, IA-32) ----
    //
    // 0x00100000 - 0x200FFFFF  RAM 512 МБ (ExtendedMemory; страницы выделяются по записи)
    //   0x100000 - 0x11FFFF    код программы DEXE 2 (128 КБ)
    //   0x120000 - 0x12FFFF    стек программы DEXE 2 (64 КБ), растёт вниз от 0x130000
    //   0x130000 - 0x200FFFFF  данные программы
    //
    // 0x000F0000 - 0x000FFFFF  BIOS ROM (64 КБ), только чтение

    const int ExtRamStart = 0x00100000;
    const int ExtRamSize = 512 * 1024 * 1024;
    const int ExtRamEnd = ExtRamStart + ExtRamSize;

    const int X86CodeStart = 0x00100000;
    const int X86CodeEnd = 0x00120000;

    const int X86StackStart = 0x00120000;
    const int X86StackEnd = 0x00130000;

    const int BiosStart = 0x000F0000;
    const int BiosEnd = 0x00100000;

    // максимальный размер кода DEXE версии 2 (поле programSize — 16 бит)
    const int X86ProgramCapacity = 0xFFFF;

    // код IA-32: область программы версии 2 и BIOS ROM
    inline bool CodeInRange(
        unsigned int address
    )
    {
        return (address >= (unsigned int)X86CodeStart &&
            address < (unsigned int)X86CodeEnd) ||
            (address >= (unsigned int)BiosStart &&
                address < (unsigned int)BiosEnd);
    }

    // данные IA-32: [address, address+size) целиком внутри расширенной RAM
    inline bool DataInRange(
        unsigned int address,
        unsigned int size
    )
    {
        unsigned int start = (unsigned int)ExtRamStart;

        return address >= start &&
            size <= (unsigned int)ExtRamSize &&
            address <= start + (unsigned int)ExtRamSize - size;
    }

    // Диапазон RAM доступен программе: [address, address+size) внутри [UserStart, UserEnd).
    inline bool IsUserRange(
        unsigned int address,
        unsigned int size
    )
    {
        unsigned int start = (unsigned int)UserStart;
        unsigned int end = (unsigned int)UserEnd;

        return address >= start &&
            size <= end &&
            address <= end - size;
    }
}
