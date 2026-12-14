#include "X86Test.h"
#include "Bus.h"
#include "CPU.h"
#include "Executable.h"
#include "FileSystem.h"
#include "MemoryMap.h"
#include "ProgramLoader.h"
#include "SamplePrograms.h"
#include "Shell.h"

#include <chrono>
#include <initializer_list>
#include <iostream>
#include <string>
#include <thread>
#include <vector>


static int failures = 0;


static void Check(bool ok, const char* what)
{
    std::cout
        << (ok ? "  [PASS] " : "  [FAIL] ")
        << what
        << "\n";

    if (!ok)
    {
        failures++;
    }
}



static std::string ScreenText(VGA& vga)
{
    std::string s;

    for (int y = 0; y < VGA::Rows; y++)
    {
        for (int x = 0; x < VGA::Columns; x++)
        {
            s += vga.GetChar(x, y);
        }
    }

    return s;
}



static void Enter(Bus& bus, const std::string& text)
{
    for (char c : text)
    {
        bus.shell.HandleKey(bus, KeyEvent{ KeyCode::Character, c });
    }

    bus.shell.HandleKey(bus, KeyEvent{ KeyCode::Enter, 0 });
}



static void MakeImage(Bus& bus)
{
    std::vector<unsigned char> image =
    {
        'D', 'I', 'M', 'O', 1, 1, 0xFF
    };

    bus.disk.InitMemory(image);

    bus.fs.Mount(bus.disk);
}



static std::vector<unsigned char> Bytes(std::initializer_list<int> values)
{
    std::vector<unsigned char> out;

    for (int v : values)
    {
        out.push_back((unsigned char)v);
    }

    return out;
}



// Кладёт код как DEXE версии 2 в DimoFS и запускает через ProgramLoader
static ProgramResult RunX86(
    Bus& bus,
    const std::vector<unsigned char>& code,
    const std::string& name
)
{
    if (bus.fs.WriteFile(name, DimoExecutable::Build(code, 0, DimoExecutable::X86Version)) != FsResult::Ok)
    {
        return ProgramResult::NotFound;
    }

    return ProgramLoader::Run(bus, name);
}



// ---- кодировка и базовые операции ----

static void TestBasics()
{
    Bus bus;

    MakeImage(bus);

    // MOV EAX, imm32 (B8+r) и HLT
    Check(RunX86(bus, Bytes({ 0xB8, 0x2A, 0, 0, 0, 0xF4 }), "mov.exe") == ProgramResult::Finished &&
        bus.cpu.EAX == 42,
        "MOV EAX, imm32 (B8) then HLT: EAX = 42");

    // ADD r/m,r (01), SUB r/m,r (29), ADD r/m,imm8 (83 /0), SUB r/m,imm8 (83 /5)
    Check(RunX86(bus, Bytes({
        0xB8, 0x0A, 0, 0, 0,     // MOV EAX, 10
        0xBB, 0x03, 0, 0, 0,     // MOV EBX, 3
        0x01, 0xD8,              // ADD EAX, EBX        -> 13
        0x29, 0xD8,              // SUB EAX, EBX        -> 10
        0x83, 0xC0, 0x05,        // ADD EAX, 5          -> 15
        0x83, 0xE8, 0x01,        // SUB EAX, 1          -> 14
        0xF4 }), "arith.exe") == ProgramResult::Finished &&
        bus.cpu.EAX == 14 && bus.cpu.EBX == 3,
        "ADD/SUB reg,reg (01, 29) and imm8 group (83 /0, /5): EAX = 14, EBX unchanged");

    // AND (83 /4), OR (83 /1), XOR (83 /6)
    Check(RunX86(bus, Bytes({
        0xB8, 0xF0, 0, 0, 0,     // MOV EAX, 0xF0
        0x83, 0xE0, 0x0F,        // AND EAX, 0x0F       -> 0
        0x83, 0xC8, 0x05,        // OR  EAX, 5          -> 5
        0x83, 0xF0, 0x04,        // XOR EAX, 4          -> 1
        0xF4 }), "logic.exe") == ProgramResult::Finished &&
        bus.cpu.EAX == 1,
        "AND/OR/XOR via group 83: EAX = 1");

    // imm32: короткая форма ADD EAX, imm32 (05) и группа 81 (81 /0)
    Check(RunX86(bus, Bytes({
        0xB8, 0x00, 0x01, 0, 0,  // MOV EAX, 256
        0x05, 0x00, 0x01, 0, 0,  // ADD EAX, 256 (short form)  -> 512
        0x81, 0xC0, 0x01, 0, 0, 0, // ADD EAX, 1 (81 /0 imm32)  -> 513
        0xF4 }), "imm32.exe") == ProgramResult::Finished &&
        bus.cpu.EAX == 513,
        "ADD EAX,imm32 short form (05) and group 81 imm32 (81 /0)");

    // MOV r/m32, r32 (89) и MOV r32, r/m32 (8B) с абсолютным адресом
    Check(RunX86(bus, Bytes({
        0xB8, 0x34, 0x12, 0, 0,  // MOV EAX, 0x1234
        0x89, 0x05, 0x00, 0x02, 0x13, 0x00, // MOV [0x130200], EAX
        0x8B, 0x0D, 0x00, 0x02, 0x13, 0x00, // MOV ECX, [0x130200]
        0xF4 }), "abs.exe") == ProgramResult::Finished &&
        bus.cpu.ECX == 0x1234 && bus.Read(0x130200) == 0x34,
        "MOV [disp32], EAX (89) and MOV ECX, [disp32] (8B): value stored in RAM at 0x200");

    // [EBX+disp8] (mod = 01): MOV [EBX+4], EAX (89 43 04); MOV EDX, [EBX+4] (8B 53 04)
    Check(RunX86(bus, Bytes({
        0xB8, 0x78, 0x56, 0, 0,  // MOV EAX, 0x5678
        0xBB, 0x00, 0x00, 0x13, 0x00, // MOV EBX, 0x130000
        0x89, 0x43, 0x04,        // MOV [EBX+4], EAX
        0x8B, 0x53, 0x04,        // MOV EDX, [EBX+4]
        0xF4 }), "based.exe") == ProgramResult::Finished &&
        bus.cpu.EDX == 0x5678 && bus.Read(0x130004) == 0x78,
        "[EBX+disp8] addressing (mod = 01): store and load through EBX+4");

    // LEA (8D): адрес без чтения RAM
    Check(RunX86(bus, Bytes({
        0x8D, 0x05, 0x22, 0x02, 0, 0, // LEA EAX, [0x222]
        0xF4 }), "lea.exe") == ProgramResult::Finished &&
        bus.cpu.EAX == 0x222,
        "LEA EAX, [disp32] loads the address, not the memory");

    // EBP, ESI, EDI — регистры IA-32, которых нет в наборе Dimobox
    Check(RunX86(bus, Bytes({
        0xBD, 0x11, 0, 0, 0,     // MOV EBP, 0x11
        0xBE, 0x22, 0, 0, 0,     // MOV ESI, 0x22
        0xBF, 0x33, 0, 0, 0,     // MOV EDI, 0x33
        0x89, 0xE8,              // MOV EAX, EBP (89 /r: rm=EAX, reg=EBP -> EAX = EBP)
        0xF4 }), "regs2.exe") == ProgramResult::Finished &&
        bus.cpu.EBP == 0x11 && bus.cpu.ESI == 0x22 && bus.cpu.EDI == 0x33,
        "EBP, ESI, EDI are loaded by MOV r32,imm32 (BD, BE, BF)");

    // INC/DEC (40+r, 48+r) с флагом нуля
    Check(RunX86(bus, Bytes({
        0xB9, 0x03, 0, 0, 0,     // MOV ECX, 3
        0x49,                    // DEC ECX -> 2
        0x49,                    // DEC ECX -> 1
        0x41,                    // INC ECX -> 2
        0xF4 }), "incdec.exe") == ProgramResult::Finished &&
        bus.cpu.ECX == 2,
        "INC/DEC r32 (40+r, 48+r)");

    // PUSH imm8 (6A) со знаком и POP r32 (58+r): -1 попадает в EBX
    Check(RunX86(bus, Bytes({
        0x6A, 0xFF,              // PUSH -1
        0x5B,                    // POP EBX
        0xF4 }), "pushpop.exe") == ProgramResult::Finished &&
        bus.cpu.EBX == -1 && bus.cpu.GetSP() == (unsigned int)MemoryMap::X86StackEnd,
        "PUSH imm8 sign-extended and POP r32: EBX = -1, stack balanced");
}



// ---- циклы, вызовы, условия ----

static void TestControlFlow()
{
    Bus bus;

    MakeImage(bus);

    // цикл: INC EAX; DEC ECX; JNZ назад (75 FC). INC стоит раньше DEC, чтобы ZF брал DEC
    Check(RunX86(bus, Bytes({
        0xB9, 0x03, 0, 0, 0,     // MOV ECX, 3          (0..4)
        0x40,                    // INC EAX             (5)
        0x49,                    // DEC ECX             (6)
        0x75, 0xFC,              // JNZ 5               (7..8)
        0xF4 }), "loop.exe") == ProgramResult::Finished &&
        bus.cpu.EAX == 3 && bus.cpu.ECX == 0,
        "loop with JNZ rel8 (75): runs 3 times");

    // CALL rel32 (E8) и RET (C3): функция выставляет EAX, RET возвращает в HLT
    Check(RunX86(bus, Bytes({
        0xE8, 0x01, 0, 0, 0,     // CALL +1 -> 0x106    (0..4)
        0xF4,                    // HLT                 (5)
        0xB8, 0x07, 0, 0, 0,     // MOV EAX, 7          (6..10)
        0xC3 }), "call.exe") == ProgramResult::Finished &&
        bus.cpu.EAX == 7 && bus.cpu.GetSP() == (unsigned int)MemoryMap::X86StackEnd,
        "CALL rel32 and RET: function result in EAX, stack balanced");

    // JL (7C, знаковое) берётся: -1 < 1; JB (72, беззнаковое) не берётся: 0xFFFFFFFF > 1
    Check(RunX86(bus, Bytes({
        0xB8, 0xFF, 0xFF, 0xFF, 0xFF, // MOV EAX, -1        (0..4)
        0x83, 0xF8, 0x01,             // CMP EAX, 1         (5..7)
        0x7C, 0x05,                   // JL +5 -> 15        (8..9)
        0xBB, 0x01, 0, 0, 0,          // MOV EBX, 1         (10..14)
        0xF4 }), "jl.exe") == ProgramResult::Finished &&
        bus.cpu.EBX == 0,
        "signed JL (7C) is taken for -1 < 1: EBX stays 0");

    Check(RunX86(bus, Bytes({
        0xB8, 0xFF, 0xFF, 0xFF, 0xFF,
        0x83, 0xF8, 0x01,
        0x72, 0x05,                   // JB +5 (беззнаковое): не берётся
        0xBB, 0x01, 0, 0, 0,
        0xF4 }), "jb.exe") == ProgramResult::Finished &&
        bus.cpu.EBX == 1,
        "unsigned JB (72) is not taken for 0xFFFFFFFF vs 1: EBX = 1");

    // переполнение: 0x7FFFFFFF + 1 даёт OF, JO (70) берётся
    Check(RunX86(bus, Bytes({
        0xB8, 0xFF, 0xFF, 0xFF, 0x7F, // MOV EAX, 0x7FFFFFFF (0..4)
        0x83, 0xC0, 0x01,             // ADD EAX, 1           (5..7)
        0x70, 0x05,                   // JO +5 -> 15          (8..9)
        0xBB, 0x01, 0, 0, 0,          // MOV EBX, 1           (10..14)
        0xF4 }), "jo.exe") == ProgramResult::Finished &&
        bus.cpu.EAX == (int)0x80000000 && bus.cpu.EBX == 0,
        "ADD sets OF on signed overflow: JO (70) taken");

    // Jcc rel32 через 0F 8x: JZ (0F 84) после CMP с равными значениями
    Check(RunX86(bus, Bytes({
        0xB8, 0x05, 0, 0, 0,          // MOV EAX, 5          (0..4)
        0x83, 0xF8, 0x05,             // CMP EAX, 5          (5..7)
        0x0F, 0x84, 0x05, 0, 0, 0,    // JZ +5 -> 19         (8..13)
        0xBB, 0x01, 0, 0, 0,          // MOV EBX, 1          (14..18)
        0xF4 }), "jz32.exe") == ProgramResult::Finished &&
        bus.cpu.EBX == 0,
        "near Jcc (0F 84) rel32 is taken when ZF = 1");

    // JMP rel8 (EB) через код: прыжок вперёд пропускает MOV EAX, 5
    Check(RunX86(bus, Bytes({
        0xEB, 0x05,                   // JMP +5 -> 7          (0..1)
        0xB8, 0x05, 0, 0, 0,          // MOV EAX, 5           (2..6)
        0xB9, 0x07, 0, 0, 0,          // MOV ECX, 7           (7..11)
        0xF4 }), "jmp.exe") == ProgramResult::Finished &&
        bus.cpu.EAX == 0 && bus.cpu.ECX == 7,
        "JMP rel8 (EB) jumps forward over one instruction");

    // CALL кладёт адрес возврата (0x100005) на стек; POP забирает его в EAX
    Check(RunX86(bus, Bytes({
        0xE8, 0x01, 0, 0, 0,          // CALL +1 -> 0x106    (0..4)
        0xF4,                         // HLT                 (5), адрес возврата
        0x58,                         // POP EAX             (6)
        0xF4 }), "callpop.exe") == ProgramResult::Finished &&
        bus.cpu.EAX == 0x100005,
        "CALL pushes the return address 0x100005; POP EAX reads it back");
}



// ---- прерывания и завершение ----

static void TestInterrupts()
{
    Bus bus;

    MakeImage(bus);

    // INT 10h, AH=0Eh: печать символа AL (BIOS teletype). EAX сохраняется.
    Check(RunX86(bus, Bytes({
        0xB8, 0x7E, 0x0E, 0, 0,       // MOV EAX, 0x0E7E  (AH=0E, AL='~')
        0xCD, 0x10,                   // INT 10h
        0xF4 }), "tty.exe") == ProgramResult::Finished &&
        ScreenText(bus.vga).find('~') != std::string::npos &&
        bus.cpu.EAX == 0x0E7E,
        "INT 10h, AH=0Eh prints AL on screen and keeps EAX");

    // INT 20h: выход с кодом EAX; код после INT не выполняется
    Check(RunX86(bus, Bytes({
        0xB8, 0x2A, 0, 0, 0,          // MOV EAX, 42
        0xCD, 0x20,                   // INT 20h (exit)
        0xB8, 0x01, 0, 0, 0,          // MOV EAX, 1 — не должен выполниться
        0xF4 }), "exit20.exe") == ProgramResult::Finished &&
        bus.cpu.EAX == 42,
        "INT 20h exits with EAX as the code; later instructions do not run");

    // запуск через shell: та же программа из DimoFS
    bus.fs.WriteFile("tty.exe", DimoExecutable::Build(
        Bytes({ 0xB8, 0x7E, 0x0E, 0, 0, 0xCD, 0x10, 0xF4 }), 0, DimoExecutable::X86Version));

    Enter(bus, "run tty.exe");

    Check(ScreenText(bus.vga).find("~") != std::string::npos,
        "shell: run tty.exe executes a version 2 program");
}



// ---- ошибки исполнения ----

static void TestErrors()
{
    Bus bus;

    MakeImage(bus);

    Check(RunX86(bus, Bytes({ 0xD6, 0xF4 }), "bad1.exe") == ProgramResult::IllegalOpcode,
        "unsupported opcode (D6) -> IllegalOpcode");

    // SIB поддерживается: MOV [ESP], EAX — ESP стартует с вершины стека
    Check(RunX86(bus, Bytes({ 0xB8, 0x77, 0, 0, 0, 0x89, 0x04, 0x24, 0xF4 }), "sib.exe") == ProgramResult::Finished &&
        bus.Read(0x130000) == 0x77,
        "SIB [ESP]: MOV [ESP], EAX stores at the top of the stack");

    Check(RunX86(bus, Bytes({ 0x8B, 0x05, 0x10, 0, 0, 0, 0xF4 }), "mem.exe") == ProgramResult::MemoryFault,
        "MOV EAX, [0x10] reads OS memory -> MemoryFault");

    Check(RunX86(bus, Bytes({ 0x50, 0xEB, 0xFD }), "over.exe") == ProgramResult::StackOverflow,
        "endless PUSH EAX -> StackOverflow");

    Check(RunX86(bus, Bytes({ 0x58, 0xF4 }), "under.exe") == ProgramResult::StackUnderflow,
        "POP on an empty stack -> StackUnderflow");

    Check(RunX86(bus, Bytes({ 0xE9, 0x00, 0x00, 0x00, 0x80 }), "jout.exe") == ProgramResult::OutOfRange,
        "JMP far outside the code area (wraps to 0x80100005) -> OutOfRange");

    Check(RunX86(bus, Bytes({ 0xE8, 0x00, 0x00, 0x20, 0x00 }), "callout.exe") == ProgramResult::InvalidCall,
        "CALL outside the code area (+0x200000) -> InvalidCall");

    Check(RunX86(bus, Bytes({ 0x68, 0x00, 0, 0, 0, 0xC3 }), "retbad.exe") == ProgramResult::InvalidReturn,
        "RET to address 0 (not in program) -> InvalidReturn");

    Check(RunX86(bus, Bytes({ 0xCD, 0x21 }), "int21.exe") == ProgramResult::BadSyscall,
        "INT 21h is not supported -> BadSyscall");

    Check(RunX86(bus, Bytes({ 0x8D, 0xC0, 0xF4 }), "leareg.exe") == ProgramResult::IllegalOpcode,
        "LEA with a register operand -> IllegalOpcode");

    Check(RunX86(bus, Bytes({ 0xEB, 0xFE }), "spin.exe") == ProgramResult::StepLimit,
        "JMP to itself -> StepLimit");

    // Jcc без операнда: операнд читается из обнулённой области программы (00),
    // а 00 — неподдерживаемый опкод, как и в наборе Dimobox
    // 00 00 — это ADD [EAX], AL (как в IA-32); EAX = 0 — адрес 0 вне RAM -> MemoryFault
    Check(RunX86(bus, Bytes({ 0x74 }), "cut.exe") == ProgramResult::MemoryFault,
        "JZ with its operand missing runs into zero-filled memory: 00 00 = ADD [EAX],AL -> MemoryFault");

    // программа без HLT: после кода идёт обнулённая память; EAX = 1 — ADD [1], AL -> MemoryFault
    Check(RunX86(bus, Bytes({ 0xB8, 0x01, 0, 0, 0 }), "noend.exe") == ProgramResult::MemoryFault,
        "program without HLT runs into zero-filled memory: ADD [EAX],AL with EAX = 1 -> MemoryFault");
}



// ---- разбор DEXE версии 2 ----

static void TestExecutableVersion()
{
    DimoExecutable exe;

    std::string bytes = DimoExecutable::Build(Bytes({ 0xF4 }), 0, DimoExecutable::X86Version);

    Check(DimoExecutable::Parse(bytes, exe) == ExeResult::Ok &&
        exe.version == DimoExecutable::X86Version && exe.code.size() == 1,
        "DEXE version 2 parses and records its version");

    exe = DimoExecutable();

    Check(DimoExecutable::Parse(DimoExecutable::Build(Bytes({ 0xF4 }), 0), exe) == ExeResult::Ok &&
        exe.version == DimoExecutable::CurrentVersion,
        "DEXE version 1 (default Build) still parses as version 1");
}



// ---- расширенная RAM 512 МБ и BIOS ----

static void TestExtendedMemory()
{
    Bus bus;

    // сразу после старта ни одна страница 512 МБ не выделена
    Check(bus.extMemory.AllocatedPages() == 0 && bus.Read(0x10000000) == 0,
        "fresh 512 MB RAM: no pages allocated, unwritten memory reads as zero");

    MakeImage(bus);

    // последнее слово RAM: запись и чтение из программы
    Check(RunX86(bus, Bytes({
        0xB8, 0x78, 0x56, 0x34, 0x12,       // MOV EAX, 0x12345678
        0x89, 0x05, 0xFC, 0xFF, 0x0F, 0x20, // MOV [0x200FFFFC], EAX
        0x8B, 0x0D, 0xFC, 0xFF, 0x0F, 0x20, // MOV ECX, [0x200FFFFC]
        0xF4 }), "top.exe") == ProgramResult::Finished &&
        bus.cpu.ECX == 0x12345678 && bus.Read(0x200FFFFC) == 0x78,
        "program reads and writes the last word of 512 MB RAM (0x200FFFFC)");

    // слово, которое выходит за конец RAM, — ошибка доступа
    Check(RunX86(bus, Bytes({
        0xB8, 0x01, 0, 0, 0,
        0x89, 0x05, 0xFD, 0xFF, 0x0F, 0x20, // MOV [0x200FFFFD], EAX — 4 байта не умещаются
        0xF4 }), "past.exe") == ProgramResult::MemoryFault,
        "a 32-bit store that crosses the end of RAM -> MemoryFault");

    // ROM: запись не меняет BIOS
    unsigned char before = bus.Read(MemoryMap::BiosStart);

    bus.Write(MemoryMap::BiosStart, (unsigned char)(before ^ 0xFF));

    Check(bus.Read(MemoryMap::BiosStart) == before,
        "BIOS ROM ignores writes");
}



static void TestBios()
{
    Bus bus;

    MakeImage(bus);

    // образ BIOS: начинается с кода (MOV EAX, imm32 = B8), остаток — нули
    Check(bus.Read(MemoryMap::BiosStart) == 0xB8 &&
        bus.Read(MemoryMap::BiosEnd - 1) == 0,
        "BIOS image is 64 KB: code at 0xF0000, zero padding at the end");

    PostResult post = RunBiosPost(bus);

    Check(post.finished && post.memoryOk,
        "POST finishes and checks RAM at both ends of 512 MB");

    std::string screen = ScreenText(bus.vga);

    Check(screen.find("DIMOBOX BIOS") != std::string::npos &&
        screen.find("RAM OK") != std::string::npos,
        "POST prints the banner and 'RAM OK' through INT 10h");

    // POST трогает только две страницы: начало и конец RAM
    Check(bus.extMemory.AllocatedPages() == 2,
        "POST allocates exactly two RAM pages (start and end of 512 MB)");

    // бип POST: частота 1000 Гц, после — тишина
    Check(bus.sound.Frequency() == 1000 && !bus.sound.IsOn(),
        "POST beeps at 1000 Hz and turns the sound off afterwards");

    // ОС и программы стартуют с чистым CPU после POST
    Check(RunX86(bus, Bytes({ 0xB8, 0x09, 0, 0, 0, 0xF4 }), "after.exe") == ProgramResult::Finished &&
        bus.cpu.EAX == 9,
        "a program runs normally after POST");
}



// ---- большая программа: DEXE 2 до 64 КБ ----

static void TestLargeProgram()
{
    Bus bus;

    MakeImage(bus);

    std::vector<unsigned char> code = Bytes({ 0xB8, 0x01, 0, 0, 0 });

    code.resize(code.size() + 990, 0x90);   // NOP, 990 штук

    code.push_back(0xF4);                   // HLT: всего 996 байт, больше 704

    // файл DimoFS не больше 512 байт, поэтому образ подаётся напрямую (RunBytes)
    Check(ProgramLoader::RunBytes(bus, DimoExecutable::Build(code, 0, DimoExecutable::X86Version)) == ProgramResult::Finished &&
        bus.cpu.EAX == 1,
        "DEXE version 2 accepts 996 bytes of code (more than the 704-byte version 1 limit)");

    // та же программа в версии 1 не помещается
    Check(ProgramLoader::RunBytes(bus, DimoExecutable::Build(code, 0, DimoExecutable::CurrentVersion)) == ProgramResult::TooLarge,
        "the same code as version 1 -> Program too large");
}



// ---- расширенный набор IA-32 ----

static void TestExtendedInstructions()
{
    Bus bus;

    MakeImage(bus);

    // SIB с базой, индексом и масштабом: MOV [EBX+ECX*4+4], EAX (89 44 8B 04)
    Check(RunX86(bus, Bytes({
        0xBB, 0x00, 0x00, 0x13, 0x00,     // MOV EBX, 0x130000
        0xB9, 0x02, 0, 0, 0,              // MOV ECX, 2
        0xB8, 0x5A, 0, 0, 0,              // MOV EAX, 0x5A
        0x89, 0x44, 0x8B, 0x04,           // MOV [EBX+ECX*4+4], EAX  -> 0x13000C
        0xF4 }), "sib.exe2") == ProgramResult::Finished &&
        bus.Read(0x13000C) == 0x5A,
        "SIB base + index*4 + disp8: MOV [EBX+ECX*4+4], EAX stores at 0x13000C");

    // IMUL r32, r/m32 (0F AF); IMUL r32, r/m32, imm (69, 6B)
    Check(RunX86(bus, Bytes({
        0xB8, 0x06, 0, 0, 0,              // MOV EAX, 6
        0xBB, 0x07, 0, 0, 0,              // MOV EBX, 7
        0x0F, 0xAF, 0xC3,                 // IMUL EAX, EBX  -> 42
        0xF4 }), "imul.exe") == ProgramResult::Finished &&
        bus.cpu.EAX == 42,
        "IMUL r32, r/m32 (0F AF): 6 * 7 = 42");

    Check(RunX86(bus, Bytes({
        0xB9, 0x03, 0, 0, 0,              // MOV ECX, 3
        0xBB, 0x07, 0, 0, 0,              // MOV EBX, 7
        0x69, 0xC1, 0x0A, 0, 0, 0,        // IMUL EAX, ECX, 10  -> 30
        0x6B, 0xD3, 0xFE,                 // IMUL EDX, EBX, -2  -> -14
        0xF4 }), "imul3.exe") == ProgramResult::Finished &&
        bus.cpu.EAX == 30 && bus.cpu.EDX == -14,
        "IMUL with immediate: 69 (imm32) and 6B (imm8, signed)");

    // сдвиги: SHL/SHR на imm8 и on 1, SAR на CL
    Check(RunX86(bus, Bytes({
        0xB8, 0x01, 0, 0, 0,              // MOV EAX, 1
        0xC1, 0xE0, 0x04,                 // SHL EAX, 4   -> 16
        0xD1, 0xE8,                       // SHR EAX, 1   -> 8
        0xB9, 0x02, 0, 0, 0,              // MOV ECX, 2
        0xBB, 0xF0, 0xFF, 0xFF, 0xFF,     // MOV EBX, -16
        0xD3, 0xFB,                       // SAR EBX, CL  -> -4
        0xF4 }), "shift.exe") == ProgramResult::Finished &&
        bus.cpu.EAX == 8 && bus.cpu.EBX == -4,
        "SHL/SHR/SAR: 1<<4>>1 = 8; -16 SAR 2 = -4");

    // NOT и NEG
    Check(RunX86(bus, Bytes({
        0xB8, 0x0F, 0, 0, 0,              // MOV EAX, 15
        0xF7, 0xD0,                       // NOT EAX      -> 0xFFFFFFF0
        0xBB, 0x05, 0, 0, 0,              // MOV EBX, 5
        0xF7, 0xDB,                       // NEG EBX      -> -5
        0xF4 }), "notneg.exe") == ProgramResult::Finished &&
        bus.cpu.EAX == (int)0xFFFFFFF0u && bus.cpu.EBX == -5,
        "NOT (F7 /2) and NEG (F7 /3)");

    // MUL: 0x10000 * 0x10000 = 2^32 -> EDX:EAX = 1:0, CF = 1
    Check(RunX86(bus, Bytes({
        0xB8, 0x00, 0, 0x01, 0,           // MOV EAX, 0x10000
        0xBB, 0x00, 0, 0x01, 0,           // MOV EBX, 0x10000
        0xF7, 0xE3,                       // MUL EBX
        0xF4 }), "mul.exe") == ProgramResult::Finished &&
        bus.cpu.EDX == 1 && bus.cpu.EAX == 0 && bus.cpu.CarryFlag,
        "MUL: 2^16 * 2^16 = EDX:EAX 1:0, CF set");

    // DIV: 100 / 7 = 14 остаток 2
    Check(RunX86(bus, Bytes({
        0xB8, 0x64, 0, 0, 0,              // MOV EAX, 100
        0xBA, 0, 0, 0, 0,                 // MOV EDX, 0
        0xB9, 0x07, 0, 0, 0,              // MOV ECX, 7
        0xF7, 0xF1,                       // DIV ECX
        0xF4 }), "div.exe") == ProgramResult::Finished &&
        bus.cpu.EAX == 14 && bus.cpu.EDX == 2,
        "DIV: 100 / 7 = 14 remainder 2");

    // IDIV: -7 / 2 = -3 остаток -1
    Check(RunX86(bus, Bytes({
        0xB8, 0xF9, 0xFF, 0xFF, 0xFF,     // MOV EAX, -7
        0xBA, 0xFF, 0xFF, 0xFF, 0xFF,     // MOV EDX, -1 (знак расширен)
        0xB9, 0x02, 0, 0, 0,              // MOV ECX, 2
        0xF7, 0xF9,                       // IDIV ECX
        0xF4 }), "idiv.exe") == ProgramResult::Finished &&
        bus.cpu.EAX == -3 && bus.cpu.EDX == -1,
        "IDIV: -7 / 2 = -3 remainder -1");

    // деление на ноль и переполнение частного — ошибка DivideError
    Check(RunX86(bus, Bytes({
        0xB8, 0x01, 0, 0, 0,
        0xBA, 0, 0, 0, 0,
        0xBB, 0, 0, 0, 0,
        0xF7, 0xF3,                       // DIV EBX (EBX = 0)
        0xF4 }), "div0.exe") == ProgramResult::DivideError,
        "DIV by zero -> DivideError");

    Check(RunX86(bus, Bytes({
        0xBA, 0x01, 0, 0, 0,              // EDX = 1
        0xB8, 0, 0, 0, 0,                 // EAX = 0 -> делимое 2^32
        0xB9, 0x01, 0, 0, 0,              // ECX = 1 -> частное 2^32
        0xF7, 0xF1,                       // DIV ECX
        0xF4 }), "divov.exe") == ProgramResult::DivideError,
        "DIV whose quotient does not fit in 32 bits -> DivideError");

    // FF /0: INC [disp32]; FF /2: CALL EAX; FF /4: JMP EAX (два INC в одном запуске)
    Check(RunX86(bus, Bytes({
        0xFF, 0x05, 0x10, 0x00, 0x13, 0x00, // INC [0x130010]
        0xFF, 0x05, 0x10, 0x00, 0x13, 0x00, // INC [0x130010] again
        0xF4 }), "incmem.exe") == ProgramResult::Finished &&
        bus.Read(0x130010) == 2,
        "INC [disp32] (FF /0) on memory: two INCs from 0 -> 2");

    Check(RunX86(bus, Bytes({
        0xB8, 0x0A, 0, 0x10, 0,           // MOV EAX, 0x10000A  (функция)
        0xFF, 0xD0,                       // CALL EAX
        0xF4,                             // HLT (адрес возврата)
        0x90, 0x90,
        0xB8, 0x07, 0, 0, 0,              // MOV EAX, 7         (функция, 0x10000A)
        0xC3 }), "callind.exe") == ProgramResult::Finished &&
        bus.cpu.EAX == 7 && bus.cpu.GetSP() == (unsigned int)MemoryMap::X86StackEnd,
        "indirect CALL EAX (FF D0) into a function that returns");

    Check(RunX86(bus, Bytes({
        0xB8, 0x0C, 0, 0x10, 0,           // MOV EAX, 0x10000C
        0xFF, 0xE0,                       // JMP EAX (пропускает MOV EBX, 1)
        0xBB, 0x01, 0, 0, 0,              // MOV EBX, 1
        0xF4 }), "jmpind.exe") == ProgramResult::Finished &&
        bus.cpu.EBX == 0,
        "indirect JMP EAX (FF E0) jumps over MOV EBX, 1");

    // LEAVE: стековый кадр PUSH EBP; MOV EBP, ESP; SUB ESP, 8; LEAVE
    Check(RunX86(bus, Bytes({
        0x55,                             // PUSH EBP
        0x89, 0xE5,                       // MOV EBP, ESP
        0x83, 0xEC, 0x08,                 // SUB ESP, 8
        0xC9,                             // LEAVE
        0xF4 }), "leave.exe") == ProgramResult::Finished &&
        bus.cpu.EBP == 0 && bus.cpu.GetSP() == (unsigned int)MemoryMap::X86StackEnd,
        "stack frame: PUSH EBP / MOV EBP,ESP / SUB ESP,8 / LEAVE restores EBP and ESP");

    // CMOVE: копирует, когда ZF = 1 (после CMP EAX, EAX)
    Check(RunX86(bus, Bytes({
        0xB8, 0x05, 0, 0, 0,              // MOV EAX, 5
        0x39, 0xC0,                       // CMP EAX, EAX  -> ZF = 1
        0xBB, 0x01, 0, 0, 0,              // MOV EBX, 1
        0x0F, 0x44, 0xD3,                 // CMOVE EDX, EBX
        0xF4 }), "cmov.exe") == ProgramResult::Finished &&
        bus.cpu.EDX == 1,
        "CMOVE (0F 44) copies when ZF = 1");

    // MOVZX / MOVSX из AL и AX
    Check(RunX86(bus, Bytes({
        0xB8, 0x80, 0xFF, 0xFF, 0xFF,     // MOV EAX, 0xFFFFFF80
        0x0F, 0xB6, 0xD8,                 // MOVZX EBX, AL  -> 0x80
        0x0F, 0xBE, 0xC8,                 // MOVSX ECX, AL  -> -128
        0x0F, 0xBF, 0xD0,                 // MOVSX EDX, AX  -> -128
        0xF4 }), "movx.exe") == ProgramResult::Finished &&
        bus.cpu.EBX == 0x80 && bus.cpu.ECX == -128 && bus.cpu.EDX == -128,
        "MOVZX/MOVSX from AL and AX: 0x80 zero-extended, -128 sign-extended");

    // порты: OUT 80h/81h — частота и звук; IN EAX, 80h — читает частоту
    Check(RunX86(bus, Bytes({
        0xB8, 0xB8, 0x01, 0, 0,           // MOV EAX, 440
        0xE7, 0x80,                       // OUT 80h, EAX
        0xB8, 0x01, 0, 0, 0,              // MOV EAX, 1
        0xE7, 0x81,                       // OUT 81h, EAX  (звук включён)
        0xE5, 0x80,                       // IN EAX, 80h
        0xF4 }), "sound.exe") == ProgramResult::Finished &&
        bus.sound.IsOn() && bus.sound.Frequency() == 440 && bus.cpu.EAX == 440,
        "OUT 80h/81h set frequency 440 Hz and turn sound on; IN EAX,80h reads it back");

    Check(RunX86(bus, Bytes({
        0xBA, 0x81, 0, 0, 0,              // MOV EDX, 81h
        0x31, 0xC0,                       // XOR EAX, EAX
        0xEF,                             // OUT DX, EAX  (звук выключен)
        0xF4 }), "soundoff.exe") == ProgramResult::Finished &&
        !bus.sound.IsOn(),
        "OUT DX, EAX (EF) to port 81h with 0 turns sound off");

    // неизвестный порт читается как 0 и не меняет устройств
    Check(bus.IoRead(0x1234) == 0 && bus.sound.Frequency() == 440,
        "unknown I/O port reads as 0 and does not touch the sound device");
}



// ---- звуковое устройство (без аудиоустройства: только генерация отсчётов) ----

static void TestSoundDevice()
{
    SoundDevice sound;

    sound.Write(SoundDevice::PortFrequency, 440);

    Check(sound.Frequency() == 440 && sound.Read(SoundDevice::PortFrequency) == 440,
        "frequency port stores 440 Hz and reads it back");

    sound.Write(SoundDevice::PortFrequency, 1);

    Check(sound.Frequency() == 20,
        "frequency is clamped to the audible range (1 Hz -> 20 Hz)");

    sound.Write(SoundDevice::PortFrequency, 440);

    // выключен: тишина
    std::vector<short> silence(512, 1);

    sound.Fill(silence.data(), (int)silence.size());

    bool allZero = true;

    for (short s : silence)
    {
        if (s != 0)
        {
            allZero = false;
        }
    }

    Check(allZero, "sound off: the buffer is silence");

    // включён: квадратная волна 440 Гц — около 40 смен знака на 1000 отсчётах
    sound.Write(SoundDevice::PortControl, 1);

    std::vector<short> wave(1000);

    sound.Fill(wave.data(), (int)wave.size());

    int changes = 0;

    for (size_t i = 1; i < wave.size(); i++)
    {
        if ((wave[i] > 0) != (wave[i - 1] > 0))
        {
            changes++;
        }
    }

    Check(wave[0] > 0 && changes >= 18 && changes <= 22,
        "sound on: square wave at 440 Hz (about 20 sign changes per 1000 samples at 44100 Hz)");
}



// ---- примеры версии 2, порт времени и команда bios ----

static void TestSamplesAndShell()
{
    Bus bus;

    MakeImage(bus);

    Check(ProgramLoader::RunBytes(bus, RamTestProgramBytes()) == ProgramResult::Finished &&
        ScreenText(bus.vga).find("RAM OK") != std::string::npos,
        "ram.exe checks the top of 512 MB and prints RAM OK");

    unsigned int t0 = bus.IoRead(Bus::PortClock);

    std::this_thread::sleep_for(std::chrono::milliseconds(30));

    unsigned int t1 = bus.IoRead(Bus::PortClock);

    Check(t1 - t0 >= 20,
        "port 82h counts milliseconds (30 ms sleep reads as at least 20 ms)");

    auto start = std::chrono::steady_clock::now();

    ProgramResult tone = ProgramLoader::RunBytes(bus, ToneProgramBytes());

    auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - start).count();

    Check(tone == ProgramResult::Finished && elapsed >= 990 &&
        !bus.sound.IsOn() && bus.sound.Frequency() == 1047,
        "tone.exe plays four 250 ms notes (about 1 s) and ends with the sound off");

    Enter(bus, "bios");

    Check(ScreenText(bus.vga).find("RAM 512 MB: OK") != std::string::npos,
        "shell: bios runs POST and reports RAM 512 MB OK");
}



// ---- флаги PF, ADC/SBB, ротации, 8-битные операции, XCHG, SETcc, LOOP, PUSHF ----

static void TestFoundation()
{
    Bus bus;

    MakeImage(bus);

    // ADC: 0xFFFFFFFF + 1 даёт CF = 1 и 0; ADC EBX, 0 (83 /2) -> 5 + 0 + 1 = 6
    Check(RunX86(bus, Bytes({
        0xB8, 0xFF, 0xFF, 0xFF, 0xFF,     // MOV EAX, 0xFFFFFFFF
        0x83, 0xC0, 0x01,                 // ADD EAX, 1         -> 0, CF = 1
        0xBB, 0x05, 0, 0, 0,              // MOV EBX, 5
        0x83, 0xD3, 0x00,                 // ADC EBX, 0         -> 6
        0xF4 }), "adc.exe") == ProgramResult::Finished &&
        bus.cpu.EAX == 0 && bus.cpu.EBX == 6 && !bus.cpu.CarryFlag,
        "ADC (83 /2) adds the carry from ADD: 5 + 0 + CF = 6");

    // SBB: 0 - 1 даёт заём (CF = 1); SBB EBX, 0 (83 /3) -> 10 - 0 - 1 = 9
    Check(RunX86(bus, Bytes({
        0xB8, 0x00, 0, 0, 0,
        0x83, 0xE8, 0x01,                 // SUB EAX, 1         -> -1, CF = 1
        0xBB, 0x0A, 0, 0, 0,
        0x83, 0xDB, 0x00,                 // SBB EBX, 0         -> 9
        0xF4 }), "sbb.exe") == ProgramResult::Finished &&
        bus.cpu.EBX == 9 && bus.cpu.EAX == -1,
        "SBB (83 /3) subtracts the borrow: 10 - 0 - CF = 9");

    // PF: в младшем байте 3 (два бита) — чётность, JP (7A) берётся
    Check(RunX86(bus, Bytes({
        0xB8, 0x03, 0, 0, 0,              // MOV EAX, 3
        0x83, 0xC0, 0x00,                 // ADD EAX, 0 -> 3, PF = 1
        0x7A, 0x05,                       // JP +5: прыгает через MOV EBX, 1
        0xBB, 0x01, 0, 0, 0,
        0xF4 }), "jp.exe") == ProgramResult::Finished &&
        bus.cpu.EBX == 0 && bus.cpu.ParityFlag,
        "PF after ADD: low byte 0x03 has even parity, JP (7A) is taken");

    // SETE AL (0F 94), SETE BH (0F 94 /7): байтовая запись не трогает остальные байты
    Check(RunX86(bus, Bytes({
        0x31, 0xC0,                       // XOR EAX, EAX -> ZF = 1
        0x0F, 0x94, 0xC0,                 // SETE AL      -> AL = 1
        0xBB, 0x00, 0x56, 0x34, 0x12,     // MOV EBX, 0x12345600
        0x0F, 0x94, 0xC7,                 // SETE BH      -> BH = 1
        0xF4 }), "setcc.exe") == ProgramResult::Finished &&
        bus.cpu.EAX == 1 && bus.cpu.EBX == 0x12340100,
        "SETE AL (0F 94) and SETE BH: byte writes keep the other bytes");

    // MOV r8, imm8 (B0+r) и MOV r/m8, r8 / r8, r/m8 (88, 8A) в память
    Check(RunX86(bus, Bytes({
        0xBB, 0x44, 0x33, 0x22, 0x11,     // MOV EBX, 0x11223344
        0xB3, 0x80,                       // MOV BL, 0x80   -> 0x11223380
        0xB8, 0x00, 0, 0, 0,              // MOV EAX, 0
        0xB4, 0x7F,                       // MOV AH, 0x7F   -> 0x7F00
        0xB0, 0x5A,                       // MOV AL, 0x5A   -> 0x7F5A
        0x88, 0x05, 0x20, 0x00, 0x13, 0x00, // MOV [0x130020], AL
        0x8A, 0x0D, 0x20, 0x00, 0x13, 0x00, // MOV CL, [0x130020]
        0xC6, 0x05, 0x21, 0x00, 0x13, 0x00, 0x77, // MOV byte [0x130021], 0x77
        0xF4 }), "byte.exe") == ProgramResult::Finished &&
        bus.cpu.EBX == 0x11223380 && bus.cpu.EAX == 0x7F5A &&
        bus.cpu.ECX == 0x5A && bus.Read(0x130020) == 0x5A && bus.Read(0x130021) == 0x77,
        "8-bit MOV: B0/B3/B4 registers, 88/8A and C6 with memory");

    // XCHG EAX, EBX (93) и XCHG ECX, EDX (87 /r)
    Check(RunX86(bus, Bytes({
        0xB8, 0x01, 0, 0, 0,              // MOV EAX, 1
        0xBB, 0x02, 0, 0, 0,              // MOV EBX, 2
        0x93,                             // XCHG EAX, EBX -> EAX = 2, EBX = 1
        0xB9, 0x05, 0, 0, 0,              // MOV ECX, 5
        0xBA, 0x06, 0, 0, 0,              // MOV EDX, 6
        0x87, 0xCA,                       // XCHG ECX, EDX -> ECX = 6, EDX = 5
        0xF4 }), "xchg.exe") == ProgramResult::Finished &&
        bus.cpu.EAX == 2 && bus.cpu.EBX == 1 && bus.cpu.ECX == 6 && bus.cpu.EDX == 5,
        "XCHG EAX,EBX (93) and XCHG r/m32,r32 (87)");

    // CDQ (99) и CWDE (98)
    Check(RunX86(bus, Bytes({
        0xB8, 0xFB, 0xFF, 0xFF, 0xFF,     // MOV EAX, -5
        0x99,                             // CDQ -> EDX = -1
        0xB8, 0x00, 0x80, 0, 0,           // MOV EAX, 0x8000
        0x98,                             // CWDE -> EAX = 0xFFFF8000
        0xF4 }), "cdq.exe") == ProgramResult::Finished &&
        bus.cpu.EDX == -1 && bus.cpu.EAX == (int)0xFFFF8000u,
        "CDQ (99) sign-extends EAX into EDX; CWDE (98) sign-extends AX into EAX");

    // LOOP (E2): INC EAX четыре раза; JECXZ (E3): при ECX = 0 прыжок пропускает MOV
    Check(RunX86(bus, Bytes({
        0xB9, 0x04, 0, 0, 0,              // MOV ECX, 4          (0..4)
        0x31, 0xC0,                       // XOR EAX, EAX        (5..6)
        0x40,                             // INC EAX             (7)
        0xE2, 0xFD,                       // LOOP -3 -> 7        (8..9)
        0xB9, 0x00, 0, 0, 0,              // MOV ECX, 0          (10..14)
        0xE3, 0x05,                       // JECXZ +5 -> 22      (15..16)
        0xB8, 0x05, 0, 0, 0,              // MOV EAX, 5          (17..21)
        0xF4 }), "loop.exe2") == ProgramResult::Finished &&
        bus.cpu.EAX == 4 && bus.cpu.ECX == 0,
        "LOOP (E2) runs 4 times (EAX = 4); JECXZ (E3) jumps over MOV EAX, 5 when ECX = 0");

    // PUSHF (9C) и POPF (9D): ZF восстанавливается после ADD, который её сбросил
    Check(RunX86(bus, Bytes({
        0x31, 0xC0,                       // XOR EAX, EAX -> ZF = 1
        0x9C,                             // PUSHF
        0x83, 0xC0, 0x01,                 // ADD EAX, 1   -> ZF = 0
        0x9D,                             // POPF         -> ZF = 1
        0x0F, 0x94, 0xC3,                 // SETE BL      -> BL = 1
        0xF4 }), "pushf.exe") == ProgramResult::Finished &&
        bus.cpu.EBX == 1 && bus.cpu.GetSP() == (unsigned int)MemoryMap::X86StackEnd,
        "PUSHF/POPF save and restore ZF; the stack is balanced");

    // CLC/STC/CMC: STC; ADC EAX, EAX (11 C0) -> 1, CF = 0; CMC -> CF = 1; SETB CL -> 1
    Check(RunX86(bus, Bytes({
        0xF9,                             // STC
        0x11, 0xC0,                       // ADC EAX, EAX -> EAX = 1, CF = 0
        0xF5,                             // CMC          -> CF = 1
        0x0F, 0x92, 0xC1,                 // SETB CL      -> CL = 1
        0xF4 }), "carry.exe") == ProgramResult::Finished &&
        bus.cpu.EAX == 1 && bus.cpu.ECX == 1,
        "STC, CMC and ADC r/m32,r32 (11): carry flow");

    // ROL (D1 /0), ROR (D1 /1), RCL (D1 /2), RCR (D1 /3): меняют CF и OF, но не ZF
    Check(RunX86(bus, Bytes({
        0xB8, 0x01, 0, 0, 0x80,           // MOV EAX, 0x80000001
        0xD1, 0xC0,                       // ROL EAX, 1 -> 3, CF = 1
        0xBB, 0x01, 0, 0, 0,              // MOV EBX, 1
        0xD1, 0xCB,                       // ROR EBX, 1 -> 0x80000000, CF = 1
        0xF9,                             // STC
        0xBA, 0, 0, 0, 0,                 // MOV EDX, 0
        0xD1, 0xD2,                       // RCL EDX, 1 -> 1 (CF вошёл), CF = 0
        0xF9,                             // STC
        0xBE, 0, 0, 0, 0,                 // MOV ESI, 0
        0xD1, 0xDE,                       // RCR ESI, 1 -> 0x80000000 (CF вошёл), CF = 0
        0xF4 }), "rot.exe") == ProgramResult::Finished &&
        bus.cpu.EAX == 3 && bus.cpu.EBX == (int)0x80000000u &&
        bus.cpu.EDX == 1 && bus.cpu.ESI == (int)0x80000000u && !bus.cpu.CarryFlag,
        "ROL/ROR/RCL/RCR by 1 (D1 /0../3) with the carry rules");

    // CMOVcc по паритету и JP/JNP: 0F 4A (CMOVP) уже доступен
    Check(RunX86(bus, Bytes({
        0xB8, 0x03, 0, 0, 0,              // MOV EAX, 3
        0x83, 0xC0, 0x00,                 // ADD EAX, 0 -> PF = 1
        0xBB, 0x00, 0, 0, 0,              // MOV EBX, 0
        0xB9, 0x09, 0, 0, 0,              // MOV ECX, 9
        0x0F, 0x4A, 0xD9,                 // CMOVP EBX, ECX (reg EBX, rm ECX) -> EBX = 9
        0xF4 }), "cmovp.exe") == ProgramResult::Finished &&
        bus.cpu.EBX == 9,
        "CMOVP (0F 4A) copies when PF = 1");
}



// ---- строки с REP, биты, BSWAP, CMPXCHG/XADD, CPUID, RDTSC, 8-битная ALU ----

static void TestStringsAndBits()
{
    Bus bus;

    MakeImage(bus);

    // REP STOSD: 4 двойных слова AAAA... -> 0x130000..0x13000F
    Check(RunX86(bus, Bytes({
        0xBF, 0x00, 0x00, 0x13, 0x00,     // MOV EDI, 0x130000
        0xB9, 0x04, 0, 0, 0,              // MOV ECX, 4
        0xB8, 0xDD, 0xCC, 0xBB, 0xAA,     // MOV EAX, 0xAABBCCDD
        0xFC,                             // CLD
        0xF3, 0xAB,                       // REP STOSD
        0xF4 }), "repstos.exe") == ProgramResult::Finished &&
        bus.Read(0x130000) == 0xDD && bus.Read(0x13000F) == 0xAA &&
        bus.cpu.ECX == 0 && bus.cpu.EDI == 0x130010,
        "REP STOSD (F3 AB) fills 4 dwords; ECX = 0, EDI advanced by 16");

    // REP MOVSB (F3 A4) вперёд: 01 02 03 04 из 0x130000 в 0x130100
    Check(RunX86(bus, Bytes({
        0xB8, 0x01, 0x02, 0x03, 0x04,     // MOV EAX, 0x04030201
        0x89, 0x05, 0x00, 0x00, 0x13, 0x00, // MOV [0x130000], EAX
        0xBE, 0x00, 0x00, 0x13, 0x00,     // MOV ESI, 0x130000
        0xBF, 0x00, 0x01, 0x13, 0x00,     // MOV EDI, 0x130100
        0xB9, 0x04, 0, 0, 0,              // MOV ECX, 4
        0xFC,                             // CLD
        0xF3, 0xA4,                       // REP MOVSB
        0xF4 }), "repmovs.exe") == ProgramResult::Finished &&
        bus.Read(0x130100) == 1 && bus.Read(0x130103) == 4,
        "REP MOVSB (F3 A4) copies 4 bytes forward when DF = 0");

    // STD: копирование назад (DF = 1): ESI и EDI уменьшаются
    Check(RunX86(bus, Bytes({
        0xBE, 0x03, 0x00, 0x13, 0x00,     // MOV ESI, 0x130003
        0xBF, 0x03, 0x02, 0x13, 0x00,     // MOV EDI, 0x130203
        0xB9, 0x04, 0, 0, 0,              // MOV ECX, 4
        0xFD,                             // STD
        0xF3, 0xA4,                       // REP MOVSB backwards
        0xFC,                             // CLD
        0xF4 }), "stdmovs.exe") == ProgramResult::Finished &&
        bus.Read(0x130200) == 1 && bus.Read(0x130203) == 4 &&
        bus.cpu.ESI == 0x12FFFF && bus.cpu.EDI == 0x1301FF,
        "STD then REP MOVSB copies backwards: ESI and EDI decrease");

    // REPNE SCASB (F2 AE): ищем нулевой байт в "xyz\0"; AL = 0
    Check(RunX86(bus, Bytes({
        0xB8, 0x78, 0x79, 0x7A, 0x00,     // MOV EAX, 0x007A7978 ('x','y','z',0)
        0x89, 0x05, 0x00, 0x04, 0x13, 0x00, // MOV [0x130400], EAX
        0xBF, 0x00, 0x04, 0x13, 0x00,     // MOV EDI, 0x130400
        0xB9, 0x0A, 0, 0, 0,              // MOV ECX, 10
        0x31, 0xC0,                       // XOR EAX, EAX  (AL = 0)
        0xFC,                             // CLD
        0xF2, 0xAE,                       // REPNE SCASB
        0xF4 }), "repne.exe") == ProgramResult::Finished &&
        bus.cpu.ECX == 6 && bus.cpu.EDI == 0x130404 && bus.cpu.ZeroFlag,
        "REPNE SCASB stops at the zero byte: 4 compares, ECX = 6, ZF = 1");

    // REPE CMPSB (F3 A6): "abc" против "abd" — остановка на третьем байте, ZF = 0
    Check(RunX86(bus, Bytes({
        0xB8, 0x61, 0x62, 0x63, 0x00,     // MOV EAX, "abc"
        0x89, 0x05, 0x00, 0x05, 0x13, 0x00, // MOV [0x130500], EAX
        0xB8, 0x61, 0x62, 0x64, 0x00,     // MOV EAX, "abd"
        0x89, 0x05, 0x10, 0x05, 0x13, 0x00, // MOV [0x130510], EAX
        0xBE, 0x00, 0x05, 0x13, 0x00,     // MOV ESI, 0x130500
        0xBF, 0x10, 0x05, 0x13, 0x00,     // MOV EDI, 0x130510
        0xB9, 0x03, 0, 0, 0,              // MOV ECX, 3
        0xFC,                             // CLD
        0xF3, 0xA6,                       // REPE CMPSB
        0xF4 }), "repe.exe") == ProgramResult::Finished &&
        bus.cpu.ECX == 0 && !bus.cpu.ZeroFlag &&
        bus.cpu.ESI == 0x130503 && bus.cpu.EDI == 0x130513,
        "REPE CMPSB stops at the first difference: ZF = 0, ESI and EDI at the third byte");

    // BTS r/m32, r32 (0F AB): EAX = 0 -> бит 5, CF = старый бит (0);
    // BT (0F A3): CF = бит 5 = 1
    Check(RunX86(bus, Bytes({
        0xB8, 0x00, 0, 0, 0,              // MOV EAX, 0
        0xBB, 0x05, 0, 0, 0,              // MOV EBX, 5
        0x0F, 0xAB, 0xD8,                 // BTS EAX, EBX -> EAX = 0x20
        0x0F, 0xA3, 0xD8,                 // BT EAX, EBX  -> CF = 1
        0xF4 }), "bts.exe") == ProgramResult::Finished &&
        bus.cpu.EAX == 0x20 && bus.cpu.CarryFlag,
        "BTS (0F AB) sets bit 5 in a register; BT (0F A3) reads it into CF");

    // BTS с памятью и битовой строкой: бит 40 — слово +4, бит 8 в нём (0F AB /r с ECX=40)
    Check(RunX86(bus, Bytes({
        0xBB, 0x00, 0x06, 0x13, 0x00,     // MOV EBX, 0x130600
        0xB9, 0x28, 0, 0, 0,              // MOV ECX, 40
        0x0F, 0xAB, 0x0B,                 // BTS [EBX], ECX  (ModRM 00 001 011)
        0xF4 }), "btsmem.exe") == ProgramResult::Finished &&
        bus.Read(0x130605) == 1 && bus.Read(0x130600) == 0,
        "BTS on memory with a bit offset of 40 sets bit 8 of the dword at +4");

    // BSF (0F BC) и BSR (0F BD): 0x280 = биты 7 и 9
    Check(RunX86(bus, Bytes({
        0xBB, 0x80, 0x02, 0, 0,           // MOV EBX, 0x280
        0x0F, 0xBC, 0xC3,                 // BSF EAX, EBX -> 7
        0x0F, 0xBD, 0xCB,                 // BSR ECX, EBX -> 9
        0xF4 }), "bitscan.exe") == ProgramResult::Finished &&
        bus.cpu.EAX == 7 && bus.cpu.ECX == 9 && !bus.cpu.ZeroFlag,
        "BSF finds the lowest set bit (7), BSR the highest (9)");

    // BSF с нулём: ZF = 1, приёмник не меняется
    Check(RunX86(bus, Bytes({
        0xBA, 0x55, 0, 0, 0,              // MOV EDX, 0x55
        0xBB, 0, 0, 0, 0,                 // MOV EBX, 0
        0x0F, 0xBC, 0xD3,                 // BSF EDX, EBX (EBX = 0)
        0xF4 }), "bitscan0.exe") == ProgramResult::Finished &&
        bus.cpu.EDX == 0x55 && bus.cpu.ZeroFlag,
        "BSF of zero: ZF = 1 and the destination is not changed");

    // BSWAP EAX (0F C8): 0x11223344 -> 0x44332211
    Check(RunX86(bus, Bytes({
        0xB8, 0x44, 0x33, 0x22, 0x11,     // MOV EAX, 0x11223344
        0x0F, 0xC8,                       // BSWAP EAX
        0xF4 }), "bswap.exe") == ProgramResult::Finished &&
        bus.cpu.EAX == (int)0x44332211u,
        "BSWAP EAX (0F C8) reverses the byte order");

    // CMPXCHG (0F B1): равенство -> запись; неравенство -> EAX = значение
    Check(RunX86(bus, Bytes({
        0xB8, 0x05, 0, 0, 0,              // MOV EAX, 5
        0xBB, 0x05, 0, 0, 0,              // MOV EBX, 5
        0xB9, 0x09, 0, 0, 0,              // MOV ECX, 9
        0x0F, 0xB1, 0xCB,                 // CMPXCHG EBX, ECX -> EBX = 9, ZF = 1
        0xB8, 0x01, 0, 0, 0,              // MOV EAX, 1
        0x0F, 0xB1, 0xCB,                 // CMPXCHG EBX, ECX -> EBX != 1: EAX = 9, ZF = 0
        0xF4 }), "cmpxchg.exe") == ProgramResult::Finished &&
        bus.cpu.EBX == 9 && bus.cpu.EAX == 9 && !bus.cpu.ZeroFlag,
        "CMPXCHG (0F B1): equal stores ECX into EBX; not equal loads EAX from EBX");

    // XADD (0F C1): EBX = 3 + 4 = 7; EAX = старое значение EBX = 3
    Check(RunX86(bus, Bytes({
        0xBB, 0x03, 0, 0, 0,              // MOV EBX, 3
        0xB8, 0x04, 0, 0, 0,              // MOV EAX, 4
        0x0F, 0xC1, 0xC3,                 // XADD EBX, EAX
        0xF4 }), "xadd.exe") == ProgramResult::Finished &&
        bus.cpu.EAX == 3 && bus.cpu.EBX == 7,
        "XADD (0F C1): sum goes to EBX, old EBX goes to EAX");

    // CPUID лист 0: имя «DimoboxCPU», максимальный лист 1
    Check(RunX86(bus, Bytes({
        0x31, 0xC0,                       // XOR EAX, EAX
        0x0F, 0xA2,                       // CPUID
        0xF4 }), "cpuid0.exe") == ProgramResult::Finished &&
        bus.cpu.EAX == 1 && bus.cpu.EBX == (int)0x6F6D6944u &&
        bus.cpu.EDX == (int)0x43786F62u && bus.cpu.ECX == (int)0x20205550u,
        "CPUID leaf 0: max leaf 1, vendor \"DimoboxCPU  \" in EBX:EDX:ECX");

    // CPUID лист 1: семейство 5 (0x513), бит TSC в EDX
    Check(RunX86(bus, Bytes({
        0xB8, 0x01, 0, 0, 0,              // MOV EAX, 1
        0x0F, 0xA2,                       // CPUID
        0xF4 }), "cpuid1.exe") == ProgramResult::Finished &&
        bus.cpu.EAX == 0x513 && (bus.cpu.EDX & 0x10) != 0,
        "CPUID leaf 1: family 5 model 1 (0x513), TSC bit set");

    // RDTSC (0F 31): второе чтение больше первого
    Check(RunX86(bus, Bytes({
        0x0F, 0x31,                       // RDTSC
        0x89, 0xC1,                       // MOV ECX, EAX
        0x0F, 0x31,                       // RDTSC
        0xF4 }), "rdtsc.exe") == ProgramResult::Finished &&
        (unsigned int)bus.cpu.EAX > (unsigned int)bus.cpu.ECX,
        "RDTSC (0F 31) grows from one read to the next");

    // 8-битная ALU: ADD AL,BL (00 /r), ADD AL,imm8 (80 /0), ADD AL,BL (02 /r), CMP AL,imm8 (3C)
    Check(RunX86(bus, Bytes({
        0xB8, 0xFF, 0, 0, 0,              // MOV EAX, 0xFF
        0xBB, 0x02, 0, 0, 0,              // MOV EBX, 2
        0x00, 0xD8,                       // ADD AL, BL   -> AL = 0x01, CF = 1
        0x80, 0xC0, 0x10,                 // ADD AL, 0x10 -> AL = 0x11
        0x02, 0xC3,                       // ADD AL, BL   -> AL = 0x13
        0x3C, 0x13,                       // CMP AL, 0x13 -> ZF = 1
        0x0F, 0x94, 0xC1,                 // SETE CL      -> CL = 1
        0xF4 }), "alu8.exe") == ProgramResult::Finished &&
        (bus.cpu.EAX & 0xFF) == 0x13 && bus.cpu.EAX == (int)0x00000013u &&
        (bus.cpu.ECX & 0xFF) == 1,
        "8-bit ALU: 00, 80 /0, 02 and CMP AL,imm8 (3C) with byte flags");

    // CLD/STD меняют DF; PUSHF видит бит 10
    Check(RunX86(bus, Bytes({
        0xFD, 0x9C, 0x58, 0xF4 }), "std.exe") == ProgramResult::Finished &&
        (bus.cpu.EAX & 0x400) != 0,
        "STD (FD) sets DF: PUSHF/POP shows bit 10");

    Check(RunX86(bus, Bytes({
        0xFD, 0xFC, 0x9C, 0x58, 0xF4 }), "cld.exe") == ProgramResult::Finished &&
        (bus.cpu.EAX & 0x400) == 0,
        "CLD (FC) clears DF after STD");

    // REP перед не строковой инструкцией — ошибка
    Check(RunX86(bus, Bytes({ 0xF3, 0x90, 0xF4 }), "repnop.exe") == ProgramResult::IllegalOpcode,
        "REP before a non-string instruction -> IllegalOpcode");
}



// ---- байтовые группы, абсолютные MOV, PUSHAD/POPAD, LAHF/SAHF, XLAT, SHLD/SHRD ----

static void TestMiscInstructions()
{
    Bus bus;

    MakeImage(bus);

    // NOT AL (F6 /2): 0x0F -> 0xF0
    Check(RunX86(bus, Bytes({
        0xB8, 0x0F, 0, 0, 0,              // MOV EAX, 0x0F
        0xF6, 0xD0,                       // NOT AL (ModRM 11 010 000)
        0xF4 }), "not8.exe") == ProgramResult::Finished &&
        (bus.cpu.EAX & 0xFF) == 0xF0,
        "NOT r/m8 (F6 /2): AL = ~0x0F = 0xF0");

    // TEST AL, imm8 (F6 /0): 0xF0 & 0x80 != 0 -> ZF = 0
    Check(RunX86(bus, Bytes({
        0xB8, 0xF0, 0, 0, 0,
        0xF6, 0xC0, 0x80,                 // TEST AL, 0x80
        0xF4 }), "test8.exe") == ProgramResult::Finished &&
        !bus.cpu.ZeroFlag && (bus.cpu.EAX & 0xFF) == 0xF0,
        "TEST r/m8, imm8 (F6 /0) sets flags without changing AL");

    // MUL BL (F6 /4): 0x10 * 0x10 = 0x100 -> AX, CF = 1 (AH != 0)
    Check(RunX86(bus, Bytes({
        0xB8, 0x10, 0, 0, 0,
        0xB3, 0x10,                       // MOV BL, 0x10
        0xF6, 0xE3,                       // MUL BL (ModRM 11 100 011)
        0xF4 }), "mul8.exe") == ProgramResult::Finished &&
        (bus.cpu.EAX & 0xFFFF) == 0x100 && bus.cpu.CarryFlag,
        "MUL r/m8 (F6 /4): AX = AL * BL = 0x100, CF = 1");

    // DIV CL (F6 /6): AX = 100, CL = 7 -> AL = 14, AH = 2
    Check(RunX86(bus, Bytes({
        0xB8, 0x64, 0, 0, 0,
        0xB1, 0x07,                       // MOV CL, 7
        0xF6, 0xF1,                       // DIV CL (ModRM 11 110 001)
        0xF4 }), "div8.exe") == ProgramResult::Finished &&
        (bus.cpu.EAX & 0xFFFF) == 0x020E,
        "DIV r/m8 (F6 /6): 100 / 7 = AL 14, AH 2");

    Check(RunX86(bus, Bytes({
        0xB8, 0x01, 0, 0, 0,
        0xB3, 0x00,                       // MOV BL, 0
        0xF6, 0xF3,                       // DIV BL
        0xF4 }), "div8zero.exe") == ProgramResult::DivideError,
        "DIV r/m8 by zero -> DivideError");

    // INC AL (FE /0): 0xFF -> 0, ZF = 1
    Check(RunX86(bus, Bytes({
        0xB8, 0xFF, 0, 0, 0,
        0xFE, 0xC0,                       // INC AL
        0xF4 }), "inc8.exe") == ProgramResult::Finished &&
        (bus.cpu.EAX & 0xFF) == 0 && bus.cpu.ZeroFlag,
        "INC r/m8 (FE /0): 0xFF wraps to 0 and sets ZF");

    // SHL AL, 1 (D0 /4): 0x81 -> 0x02, CF = 1
    Check(RunX86(bus, Bytes({
        0xB8, 0x81, 0, 0, 0,
        0xD0, 0xE0,                       // SHL AL, 1
        0xF4 }), "shl8.exe") == ProgramResult::Finished &&
        (bus.cpu.EAX & 0xFF) == 0x02 && bus.cpu.CarryFlag,
        "SHL r/m8, 1 (D0 /4): 0x81 -> 0x02, CF = 1");

    // SAR AL, 1 (C0 /7 ib): -128 >> 1 = -64 (0xC0)
    Check(RunX86(bus, Bytes({
        0xB8, 0x80, 0, 0, 0,
        0xC0, 0xF8, 0x01,                 // SAR AL, 1
        0xF4 }), "sar8.exe") == ProgramResult::Finished &&
        (bus.cpu.EAX & 0xFF) == 0xC0,
        "SAR r/m8, imm8 (C0 /7): 0x80 -> 0xC0");

    // ROL AL, 1 (D0 /0): 0x81 -> 0x03, CF = 1
    Check(RunX86(bus, Bytes({
        0xB8, 0x81, 0, 0, 0,
        0xD0, 0xC0,                       // ROL AL, 1
        0xF4 }), "rol8.exe") == ProgramResult::Finished &&
        (bus.cpu.EAX & 0xFF) == 0x03 && bus.cpu.CarryFlag,
        "ROL r/m8, 1 (D0 /0): 0x81 -> 0x03, CF = 1");

    // MOV [moffs], AL (A2) и MOV AL, [moffs] (A0)
    Check(RunX86(bus, Bytes({
        0xB0, 0x5A,                       // MOV AL, 0x5A
        0xA2, 0x00, 0x00, 0x13, 0x00,     // MOV [0x130000], AL
        0xB0, 0x00,                       // MOV AL, 0
        0xA0, 0x00, 0x00, 0x13, 0x00,     // MOV AL, [0x130000]
        0xF4 }), "moffs.exe") == ProgramResult::Finished &&
        (bus.cpu.EAX & 0xFF) == 0x5A && bus.Read(0x130000) == 0x5A,
        "MOV moffs: A2 stores AL at an absolute address, A0 loads it back");

    // PUSHAD (60) / POPAD (61): регистры возвращаются, стек сбалансирован
    Check(RunX86(bus, Bytes({
        0xB8, 0x01, 0, 0, 0,              // MOV EAX, 1
        0xBB, 0x02, 0, 0, 0,              // MOV EBX, 2
        0xB9, 0x03, 0, 0, 0,              // MOV ECX, 3
        0xBA, 0x04, 0, 0, 0,              // MOV EDX, 4
        0x60,                             // PUSHAD
        0xB8, 0x09, 0, 0, 0,              // MOV EAX, 9
        0x61,                             // POPAD
        0xF4 }), "pushad.exe") == ProgramResult::Finished &&
        bus.cpu.EAX == 1 && bus.cpu.EBX == 2 && bus.cpu.ECX == 3 && bus.cpu.EDX == 4 &&
        bus.cpu.GetSP() == (unsigned int)MemoryMap::X86StackEnd,
        "PUSHAD/POPAD restore EAX, EBX, ECX, EDX and leave the stack balanced");

    // LAHF (9F): после XOR EAX,EAX флаги ZF = 1, PF = 1 -> AH = 0x46 (бит 1 всегда 1)
    Check(RunX86(bus, Bytes({
        0x31, 0xC0,                       // XOR EAX, EAX
        0x9F,                             // LAHF
        0xF4 }), "lahf.exe") == ProgramResult::Finished &&
        ((bus.cpu.EAX >> 8) & 0xFF) == 0x46,
        "LAHF (9F): AH holds SF, ZF, AF, PF, CF; after XOR AH = 0x46");

    // SAHF (9E): AH = 1 -> CF = 1
    Check(RunX86(bus, Bytes({
        0xB8, 0x00, 0x01, 0, 0,           // MOV EAX, 0x100 (AH = 1)
        0x9E,                             // SAHF
        0xF4 }), "sahf.exe") == ProgramResult::Finished &&
        bus.cpu.CarryFlag,
        "SAHF (9E): AH bit 0 becomes CF");

    // XLAT (D7): AL = [EBX + AL]
    Check(RunX86(bus, Bytes({
        0xB0, 0x42,                       // MOV AL, 0x42
        0xA2, 0x00, 0x05, 0x13, 0x00,     // MOV [0x130500], AL
        0xBB, 0x00, 0x05, 0x13, 0x00,     // MOV EBX, 0x130500
        0xB0, 0x00,                       // MOV AL, 0
        0xD7,                             // XLAT
        0xF4 }), "xlat.exe") == ProgramResult::Finished &&
        (bus.cpu.EAX & 0xFF) == 0x42,
        "XLAT (D7): AL = [EBX + AL] = 0x42");

    // SHLD EAX, EBX, 4 (0F A4): (1 << 4) | (0x80000000 >> 28) = 0x18
    Check(RunX86(bus, Bytes({
        0xB8, 0x01, 0, 0, 0,
        0xBB, 0x00, 0, 0, 0x80,           // MOV EBX, 0x80000000
        0x0F, 0xA4, 0xD8, 0x04,           // SHLD EAX, EBX, 4
        0xF4 }), "shld.exe") == ProgramResult::Finished &&
        bus.cpu.EAX == 0x18,
        "SHLD r/m32, r32, imm8 (0F A4): 0x00000001 << 4 with bits from EBX");

    // SHRD EAX, EBX, 4 (0F AC): (0x10 >> 4) | (1 << 28) = 0x10000001
    Check(RunX86(bus, Bytes({
        0xB8, 0x10, 0, 0, 0,
        0xBB, 0x01, 0, 0, 0,
        0x0F, 0xAC, 0xD8, 0x04,           // SHRD EAX, EBX, 4
        0xF4 }), "shrd.exe") == ProgramResult::Finished &&
        bus.cpu.EAX == (int)0x10000001u,
        "SHRD r/m32, r32, imm8 (0F AC): 0x10 >> 4 with bits from EBX");
}



// Встроенные примеры ставятся на пустой диск и запускаются из оболочки
static void TestBuiltinSamples()
{
    Bus bus;

    MakeImage(bus);

    InstallBuiltinSamples(bus.fs);

    Check(bus.fs.Exists("ram.exe") && bus.fs.Exists("tone.exe") && bus.fs.Exists("functions.exe"),
        "builtin samples (ram.exe, tone.exe, functions.exe) are installed on a blank disk");

    Enter(bus, "ram.exe");

    Check(ScreenText(bus.vga).find("RAM OK") != std::string::npos &&
        ScreenText(bus.vga).find("not found") == std::string::npos,
        "shell: ram.exe runs and prints RAM OK (no 'program not found')");

    bus.vga.Clear();

    Enter(bus, "tone.exe");

    Check(ScreenText(bus.vga).find("not found") == std::string::npos,
        "shell: tone.exe runs without 'program not found'");

    // повторная установка не трогает существующие файлы
    InstallBuiltinSamples(bus.fs);

    Check(bus.fs.Exists("ram.exe"),
        "installing the builtin samples again keeps the existing files");
}



int RunX86Tests()
{
    std::cout << "x86 tests (DEXE version 2)\n";

    failures = 0;

    TestBasics();

    TestControlFlow();

    TestInterrupts();

    TestErrors();

    TestExecutableVersion();

    TestExtendedMemory();

    TestBios();

    TestLargeProgram();

    TestExtendedInstructions();

    TestFoundation();

    TestStringsAndBits();

    TestMiscInstructions();

    TestBuiltinSamples();

    TestSoundDevice();

    TestSamplesAndShell();


    std::cout
        << (failures == 0 ? "All tests passed.\n" : "Tests FAILED.\n");

    return failures;
}
