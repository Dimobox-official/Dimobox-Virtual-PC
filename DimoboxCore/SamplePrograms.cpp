#include "SamplePrograms.h"
#include "CPU.h"
#include "Disk.h"
#include "Assembler.h"
#include "Executable.h"
#include "FileSystem.h"

#include <fstream>
#include <initializer_list>
#include <iostream>
#include <iterator>
#include <vector>


static const char* HelloText = "Hello from DimoboxOS!";

static const char* CounterText = "Counter: ";


std::string HelloProgramBytes()
{
    std::vector<unsigned char> code;

    std::string text(HelloText);

    code.push_back(OpPrintString);

    code.push_back((unsigned char)text.size());

    for (char c : text)
    {
        code.push_back((unsigned char)c);
    }

    code.push_back(OpSyscall);

    code.push_back(SysExit);


    return DimoExecutable::Build(code, 0);
}



std::string CounterProgramBytes()
{
    std::vector<unsigned char> code;

    std::string text(CounterText);

    code.push_back(OpPrintString);

    code.push_back((unsigned char)text.size());

    for (char c : text)
    {
        code.push_back((unsigned char)c);
    }


    // MOV EBX, '1'
    code.push_back(OpMovRegImm);
    code.push_back(RegEbx);
    code.push_back('1');


    // адрес метки loop (смещение от начала программы)
    unsigned int loop = (unsigned int)code.size();


    // PRINT_REG EBX
    code.push_back(OpPrintReg);
    code.push_back(RegEbx);

    // INC EBX
    code.push_back(OpIncReg);
    code.push_back(RegEbx);

    // CMP EBX, '6'
    code.push_back(OpCmpRegImm);
    code.push_back(RegEbx);
    code.push_back('6');

    // JNZ loop
    code.push_back(OpJnz);
    code.push_back((unsigned char)(loop & 0xFF));
    code.push_back((unsigned char)((loop >> 8) & 0xFF));


    // PRINT_CHAR '\n'
    code.push_back(OpPrintChar);
    code.push_back('\n');

    code.push_back(OpSyscall);

    code.push_back(SysExit);


    return DimoExecutable::Build(code, 0);
}



std::string FunctionsProgramBytes()
{
    // Смещения меток (от начала программы):
    //   main 0, square 33, mul 44, loop 47, done 61
    std::vector<unsigned char> code =
    {
        // main
        OpPrintString, 8, 'R', 'e', 's', 'u', 'l', 't', ':', ' ',
        OpMovRegImm, RegEbx, 3,
        OpCall, 33, 0,
        OpStoreRegAddr, RegEax, 0x00, 0x03,
        OpLoadRegAddr, RegEdx, 0x00, 0x03,
        OpAddRegImm, RegEdx, '0',
        OpPrintReg, RegEdx,
        OpPrintChar, '\n',
        OpSyscall, SysExit,

        // square (33): EAX = EBX * EBX
        OpPushReg, RegEbx,
        OpMovRegReg, RegEcx, RegEbx,
        OpCall, 44, 0,
        OpPopReg, RegEbx,
        OpRet,

        // mul (44): EAX = EBX * ECX
        OpMovRegImm, RegEax, 0,
        // loop (47)
        OpCmpRegImm, RegEcx, 0,
        OpJz, 61, 0,
        OpAddRegReg, RegEax, RegEbx,
        OpDecReg, RegEcx,
        OpJmp, 47, 0,
        // done (61)
        OpRet
    };


    return DimoExecutable::Build(code, 0);
}



// Адрес (2 байта, little-endian) в код; для меток, которые ещё не известны, — 0
static void PutAddress(
    std::vector<unsigned char>& code,
    unsigned int address
)
{
    code.push_back((unsigned char)(address & 0xFF));
    code.push_back((unsigned char)((address >> 8) & 0xFF));
}



// Заполняет адрес, записанный раньше через PutAddress (вперёд по коду)
static void PatchAddress(
    std::vector<unsigned char>& code,
    size_t at,
    unsigned int address
)
{
    code[at] = (unsigned char)(address & 0xFF);
    code[at + 1] = (unsigned char)((address >> 8) & 0xFF);
}



std::string MathProgramBytes()
{
    std::vector<unsigned char> code;

    std::string text = "Sum 1..10 = ";

    // main
    code.push_back(OpPrintString);

    code.push_back((unsigned char)text.size());

    for (char c : text)
    {
        code.push_back((unsigned char)c);
    }


    // EBX = 10; CALL sumTo -> EAX = 55
    code.push_back(OpMovRegImm);
    code.push_back(RegEbx);
    code.push_back(10);

    code.push_back(OpCall);

    size_t callSumTo = code.size();

    PutAddress(code, 0);


    // результат в RAM, затем обратно через LOAD
    code.push_back(OpStoreRegAddr);
    code.push_back(RegEax);
    PutAddress(code, 0x300);

    code.push_back(OpLoadRegAddr);
    code.push_back(RegEdx);
    PutAddress(code, 0x300);


    // CALL printDec: печатает EDX
    code.push_back(OpCall);

    size_t callPrintDec = code.size();

    PutAddress(code, 0);


    // PRINT_REG EBX с EBX = 10 даёт перевод строки; EAX при этом не меняется
    code.push_back(OpMovRegImm);
    code.push_back(RegEbx);
    code.push_back(10);

    code.push_back(OpPrintReg);
    code.push_back(RegEbx);

    code.push_back(OpSyscall);
    code.push_back(SysExit);


    // sumTo (EBX = n -> EAX = n + ... + 1)
    PatchAddress(code, callSumTo, (unsigned int)code.size());

    code.push_back(OpPushReg);
    code.push_back(RegEbx);

    code.push_back(OpMovRegImm);
    code.push_back(RegEax);
    code.push_back(0);

    unsigned int sumLoop = (unsigned int)code.size();

    code.push_back(OpAddRegReg);
    code.push_back(RegEax);
    code.push_back(RegEbx);

    code.push_back(OpDecReg);
    code.push_back(RegEbx);

    code.push_back(OpJnz);
    PutAddress(code, sumLoop);

    code.push_back(OpPopReg);
    code.push_back(RegEbx);

    code.push_back(OpRet);


    // printDec (EDX = 0..99): EBX — десятки, ECX — единицы
    PatchAddress(code, callPrintDec, (unsigned int)code.size());

    code.push_back(OpMovRegImm);
    code.push_back(RegEbx);
    code.push_back(0);

    code.push_back(OpMovRegImm);
    code.push_back(RegEcx);
    code.push_back(0);

    unsigned int countLoop = (unsigned int)code.size();

    // while (EDX != 0)
    code.push_back(OpCmpRegImm);
    code.push_back(RegEdx);
    code.push_back(0);

    code.push_back(OpJz);

    size_t jzDone = code.size();

    PutAddress(code, 0);

    // ECX++; if (ECX == 10) { ECX = 0; EBX++; }
    code.push_back(OpIncReg);
    code.push_back(RegEcx);

    code.push_back(OpCmpRegImm);
    code.push_back(RegEcx);
    code.push_back(10);

    code.push_back(OpJnz);

    size_t jnzNext = code.size();

    PutAddress(code, 0);

    code.push_back(OpMovRegImm);
    code.push_back(RegEcx);
    code.push_back(0);

    code.push_back(OpIncReg);
    code.push_back(RegEbx);

    PatchAddress(code, jnzNext, (unsigned int)code.size());

    // EDX--; повторить
    code.push_back(OpDecReg);
    code.push_back(RegEdx);

    code.push_back(OpJmp);
    PutAddress(code, countLoop);

    PatchAddress(code, jzDone, (unsigned int)code.size());

    // печать: десятки, затем единицы
    code.push_back(OpCall);

    size_t callDigitTens = code.size();

    PutAddress(code, 0);

    code.push_back(OpMovRegReg);
    code.push_back(RegEbx);
    code.push_back(RegEcx);

    code.push_back(OpCall);

    size_t callDigitOnes = code.size();

    PutAddress(code, 0);

    code.push_back(OpRet);


    // digit (EBX = 0..9): печатает EBX + '0', EBX сохраняется
    unsigned int digit = (unsigned int)code.size();

    PatchAddress(code, callDigitTens, digit);
    PatchAddress(code, callDigitOnes, digit);

    code.push_back(OpPushReg);
    code.push_back(RegEbx);

    code.push_back(OpAddRegImm);
    code.push_back(RegEbx);
    code.push_back('0');

    code.push_back(OpPrintReg);
    code.push_back(RegEbx);

    code.push_back(OpPopReg);
    code.push_back(RegEbx);

    code.push_back(OpRet);


    return DimoExecutable::Build(code, 0);
}



static bool ReadTextFile(
    const std::string& path,
    std::string& text
)
{
    std::ifstream file(path, std::ios::binary);

    if (!file)
    {
        return false;
    }

    text.assign(
        std::istreambuf_iterator<char>(file),
        std::istreambuf_iterator<char>()
    );

    return true;
}



// Примеры, которые собираются из байтов (без .asm): ставятся в ВМ при каждой загрузке,
// если их ещё нет на диске. Существующие файлы не трогаем.
void InstallBuiltinSamples(FileSystem& fs)
{
    struct Builtin
    {
        const char* name;
        std::string bytes;
    };

    Builtin builtins[] =
    {
        { "functions.exe", FunctionsProgramBytes() },
        { "ram.exe", RamTestProgramBytes() },
        { "tone.exe", ToneProgramBytes() }
    };

    for (const Builtin& builtin : builtins)
    {
        if (fs.Exists(builtin.name))
        {
            continue;
        }

        fs.WriteFile(builtin.name, builtin.bytes);
    }
}



int InstallSamplePrograms()
{
    Disk disk;

    if (!disk.Load("DimoboxOS.dmb"))
    {
        std::cout << "Disk ERROR: DimoboxOS.dmb not found\n";

        return 1;
    }


    FileSystem fs;

    if (fs.Mount(disk) != FsResult::Ok)
    {
        std::cout << "Filesystem mount failed\n";

        return 1;
    }


    // hello, counter, math собираются ассемблером из .asm рядом с DimoboxOS.dmb
    const char* asmSamples[] = { "hello", "counter", "math" };

    for (const char* base : asmSamples)
    {
        std::string path = std::string(base) + ".asm";
        std::string source;

        if (!ReadTextFile(path, source))
        {
            std::cout << path << ": not found\n";

            return 1;
        }

        AssembleResult result = Assembler::Assemble(source);

        if (!result.ok)
        {
            for (const AsmError& error : result.errors)
            {
                std::cout << path << ": " << Assembler::Describe(error) << "\n";
            }

            return 1;
        }

        std::string exe = std::string(base) + ".exe";

        FsResult r = fs.WriteFile(exe, result.exe);

        if (r != FsResult::Ok)
        {
            std::cout << exe << ": " << FileSystem::Describe(r) << "\n";

            return 1;
        }

        std::cout << exe << " installed (from " << path << ").\n";
    }


    // functions.exe пока собирается из байтов в C++
    struct Sample
    {
        const char* name;
        std::string bytes;
    };

    Sample samples[] =
    {
        { "functions.exe", FunctionsProgramBytes() },
        { "ram.exe", RamTestProgramBytes() },
        { "tone.exe", ToneProgramBytes() }
    };


    for (const Sample& sample : samples)
    {
        FsResult r = fs.WriteFile(sample.name, sample.bytes);

        if (r != FsResult::Ok)
        {
            std::cout << sample.name << ": " << FileSystem::Describe(r) << "\n";

            return 1;
        }

        std::cout << sample.name << " installed.\n";
    }

    return 0;
}



// ---- примеры версии 2 (IA-32): собираются байтами, без ассемблера ----

namespace
{

    void EmitBytes(
        std::vector<unsigned char>& code,
        std::initializer_list<unsigned char> bytes
    )
    {
        code.insert(code.end(), bytes);
    }

    void EmitImm32(
        std::vector<unsigned char>& code,
        unsigned int value
    )
    {
        for (int i = 0; i < 4; i++)
        {
            code.push_back((unsigned char)((value >> (8 * i)) & 0xFF));
        }
    }

    // MOV EAX, 0E00h|ch; INT 10h — печать символа через BIOS teletype
    void EmitTeletype(
        std::vector<unsigned char>& code,
        char ch
    )
    {
        EmitBytes(code, { 0xB8 });
        EmitImm32(code, 0x0E00u | (unsigned char)ch);
        EmitBytes(code, { 0xCD, 0x10 });
    }

    void EmitText(
        std::vector<unsigned char>& code,
        const char* text
    )
    {
        for (const char* p = text; *p; p++)
        {
            EmitTeletype(code, *p);
        }
    }

}



// ram.exe: записывает слово в самый конец RAM 512 МБ (0x200FFFFC) и читает обратно.
// Печатает "RAM OK" (код выхода 0) или "RAM ERR" (код выхода 1).
std::string RamTestProgramBytes()
{
    std::vector<unsigned char> code;

    EmitText(code, "RAM ");

    EmitBytes(code, { 0xBB });                  // MOV EBX, 0x200FFFFC
    EmitImm32(code, 0x200FFFFCu);

    EmitBytes(code, { 0xB8 });                  // MOV EAX, pattern
    EmitImm32(code, 0x5AA5C33Cu);

    EmitBytes(code, { 0x89, 0x03 });            // MOV [EBX], EAX
    EmitBytes(code, { 0x31, 0xC9 });            // XOR ECX, ECX
    EmitBytes(code, { 0x8B, 0x0B });            // MOV ECX, [EBX]
    EmitBytes(code, { 0x39, 0xC1 });            // CMP ECX, EAX
    EmitBytes(code, { 0x0F, 0x85 });            // JNZ fail (rel32, правится ниже)

    size_t patch = code.size();

    EmitImm32(code, 0);

    EmitText(code, "OK");

    EmitBytes(code, { 0xB8 });                  // MOV EAX, 0 — успех
    EmitImm32(code, 0);
    EmitBytes(code, { 0xF4 });                  // HLT

    size_t fail = code.size();

    EmitText(code, "ERR");

    EmitBytes(code, { 0xB8 });                  // MOV EAX, 1 — ошибка
    EmitImm32(code, 1);
    EmitBytes(code, { 0xF4 });                  // HLT

    unsigned int rel = (unsigned int)((int)fail - (int)(patch + 4));

    for (int i = 0; i < 4; i++)
    {
        code[patch + i] = (unsigned char)((rel >> (8 * i)) & 0xFF);
    }

    return DimoExecutable::Build(code, 0, DimoExecutable::X86Version);
}



// tone.exe: короткая мелодия C5 E5 G5 C6. Каждая нота 250 мс по часам порта 82h.
// Печатает "TONE DONE" и выходит с кодом 0.
std::string ToneProgramBytes()
{
    std::vector<unsigned char> code;

    EmitText(code, "TONE ");

    const unsigned int notes[] = { 523, 659, 784, 1047 };

    for (unsigned int hz : notes)
    {
        EmitBytes(code, { 0xB8 });              // MOV EAX, частота
        EmitImm32(code, hz);
        EmitBytes(code, { 0xE7, 0x80 });        // OUT 80h, EAX

        EmitBytes(code, { 0xB8 });              // MOV EAX, 1
        EmitImm32(code, 1);
        EmitBytes(code, { 0xE7, 0x81 });        // OUT 81h, EAX — звук on

        EmitBytes(code, { 0xE5, 0x82 });        // IN EAX, 82h — время начала
        EmitBytes(code, { 0x89, 0xC3 });        // MOV EBX, EAX
        EmitBytes(code, { 0x81, 0xC3 });        // ADD EBX, 250
        EmitImm32(code, 250);

        EmitBytes(code, { 0xE5, 0x82 });        // ждать: IN EAX, 82h
        EmitBytes(code, { 0x39, 0xD8 });        // CMP EAX, EBX
        EmitBytes(code, { 0x72, 0xFA });        // JB назад на IN
    }

    EmitBytes(code, { 0xB8 });                  // MOV EAX, 0
    EmitImm32(code, 0);
    EmitBytes(code, { 0xE7, 0x81 });            // OUT 81h, EAX — тишина

    EmitText(code, "DONE");

    EmitBytes(code, { 0xB8 });                  // MOV EAX, 0 — код выхода
    EmitImm32(code, 0);
    EmitBytes(code, { 0xF4 });                  // HLT

    return DimoExecutable::Build(code, 0, DimoExecutable::X86Version);
}
