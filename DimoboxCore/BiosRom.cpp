#include "BiosRom.h"
#include "Bus.h"
#include "CPU.h"
#include "MemoryMap.h"

#include <initializer_list>


// Код BIOS собирается из байтов IA-32 напрямую: каждая инструкция — свой вызов.
// Переходы rel32 записываются с заглушкой и правятся после сборки.
//
// POST:
//   1. логотип "DIMOBOX BIOS v1.0 " через INT 10h, AH = 0Eh (по символу на INT)
//   2. запись/чтение 32-битного слова в начале RAM (ExtRamStart)
//   3. то же в последнем слове RAM (ExtRamEnd - 4)
//   4. успех: "RAM OK", EAX = 0, HLT; ошибка: "RAM ERR", EAX = 1, HLT


namespace
{

    void Emit(
        std::vector<unsigned char>& code,
        std::initializer_list<unsigned char> bytes
    )
    {
        code.insert(code.end(), bytes);
    }



    // imm32, little-endian
    void Imm32(
        std::vector<unsigned char>& code,
        unsigned int value
    )
    {
        for (int i = 0; i < 4; i++)
        {
            code.push_back((unsigned char)((value >> (8 * i)) & 0xFF));
        }
    }



    // MOV EAX, 0E00h|ch; INT 10h
    void Teletype(
        std::vector<unsigned char>& code,
        char ch
    )
    {
        Emit(code, { 0xB8 });

        Imm32(code, 0x0E00u | (unsigned char)ch);

        Emit(code, { 0xCD, 0x10 });
    }



    void Text(
        std::vector<unsigned char>& code,
        const char* text
    )
    {
        for (const char* p = text; *p; p++)
        {
            Teletype(code, *p);
        }
    }



    // Записывает pattern по адресу, читает обратно и сравнивает.
    // Возвращает позицию rel32 для перехода при несовпадении (JNZ fail).
    size_t CheckWord(
        std::vector<unsigned char>& code,
        unsigned int address,
        unsigned int pattern
    )
    {
        Emit(code, { 0xBB });               // MOV EBX, address
        Imm32(code, address);

        Emit(code, { 0xB8 });               // MOV EAX, pattern
        Imm32(code, pattern);

        Emit(code, { 0x89, 0x03 });         // MOV [EBX], EAX
        Emit(code, { 0x31, 0xC9 });         // XOR ECX, ECX
        Emit(code, { 0x8B, 0x0B });         // MOV ECX, [EBX]
        Emit(code, { 0x39, 0xC1 });         // CMP ECX, EAX

        Emit(code, { 0x0F, 0x85 });         // JNZ rel32 (заглушка)

        size_t patch = code.size();

        Imm32(code, 0);

        return patch;
    }



    void PatchRel32(
        std::vector<unsigned char>& code,
        size_t patch,
        size_t target
    )
    {
        unsigned int rel = (unsigned int)((int)target - (int)(patch + 4));

        for (int i = 0; i < 4; i++)
        {
            code[patch + i] = (unsigned char)((rel >> (8 * i)) & 0xFF);
        }
    }

}



std::vector<unsigned char> BuildBiosImage(
    unsigned int ramBytes
)
{
    std::vector<unsigned char> code;

    // логотип: надпись в первой строке экрана
    Text(code, "DIMOBOX BIOS v1.0 ");

    size_t failLow = CheckWord(code, (unsigned int)MemoryMap::ExtRamStart, 0x5AA5C33Cu);

    size_t failHigh = CheckWord(code, (unsigned int)MemoryMap::ExtRamStart + ramBytes - 4, 0xC33C5AA5u);

    Text(code, "RAM OK");

    // короткий сигнал при успешном POST: 1000 Гц, 150 мс по часам (порт 82h)
    Emit(code, { 0xB8 });                   // MOV EAX, 1000
    Imm32(code, 1000);
    Emit(code, { 0xE7, 0x80 });             // OUT 80h, EAX — частота

    Emit(code, { 0xB8 });                   // MOV EAX, 1
    Imm32(code, 1);
    Emit(code, { 0xE7, 0x81 });             // OUT 81h, EAX — звук включён

    Emit(code, { 0xE5, 0x82 });             // IN EAX, 82h — текущее время
    Emit(code, { 0x89, 0xC3 });             // MOV EBX, EAX (89 /r: rm=EBX, reg=EAX)
    Emit(code, { 0x81, 0xC3 });             // ADD EBX, 150
    Imm32(code, 150);
    Emit(code, { 0xE5, 0x82 });             // цикл: IN EAX, 82h
    Emit(code, { 0x39, 0xD8 });             // CMP EAX, EBX
    Emit(code, { 0x72, 0xFA });             // JB цикл (назад на IN)

    Emit(code, { 0xB8 });                   // MOV EAX, 0
    Imm32(code, 0);
    Emit(code, { 0xE7, 0x81 });             // OUT 81h, EAX — тишина

    Emit(code, { 0xB8 });                   // MOV EAX, 0 — код выхода: успех
    Imm32(code, 0);

    Emit(code, { 0xF4 });                   // HLT

    size_t fail = code.size();

    Text(code, "RAM ERR");

    Emit(code, { 0xB8 });                   // MOV EAX, 1 — код выхода: ошибка
    Imm32(code, 1);

    Emit(code, { 0xF4 });                   // HLT

    PatchRel32(code, failLow, fail);
    PatchRel32(code, failHigh, fail);

    code.resize(MemoryMap::BiosEnd - MemoryMap::BiosStart, 0);

    return code;
}



PostResult RunBiosPost(Bus& bus)
{
    PostResult post;

    int exitCode = -1;

    ExecResult result = bus.cpu.RunProgram(
        bus,
        (unsigned int)MemoryMap::BiosStart,
        exitCode,
        ProgramMode::X86
    );

    post.finished = result == ExecResult::Exited;

    post.memoryOk = post.finished && exitCode == 0;

    return post;
}
