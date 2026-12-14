#include "AssemblerTest.h"
#include "Assembler.h"
#include "Bus.h"
#include "CPU.h"
#include "Executable.h"
#include "FileSystem.h"
#include "MemoryMap.h"
#include "ProgramLoader.h"
#include "SamplePrograms.h"

#include <fstream>
#include <initializer_list>
#include <iostream>
#include <sstream>
#include <string>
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



// Байты кода из собранного DEXE (пусто, если DEXE не разобрался)
static std::vector<unsigned char> CodeOf(const AssembleResult& result)
{
    DimoExecutable exe;

    if (!result.ok ||
        DimoExecutable::Parse(result.exe, exe) != ExeResult::Ok)
    {
        return {};
    }

    return exe.code;
}



// Есть ли ошибка на нужной строке с нужным текстом
static bool HasError(
    const AssembleResult& result,
    int line,
    const std::string& text
)
{
    for (const AsmError& e : result.errors)
    {
        if (e.line == line &&
            e.message.find(text) != std::string::npos)
        {
            return true;
        }
    }

    return false;
}



// Собирает и кладёт DEXE в DimoFS, затем запускает через ProgramLoader
static ProgramResult AssembleAndRun(
    Bus& bus,
    const std::string& source,
    const std::string& name
)
{
    AssembleResult result = Assembler::Assemble(source);

    if (!result.ok)
    {
        return ProgramResult::InvalidFormat;
    }

    if (bus.fs.WriteFile(name, result.exe) != FsResult::Ok)
    {
        return ProgramResult::NotFound;
    }

    return ProgramLoader::Run(bus, name);
}



// Читает файл исходника: сначала из текущей папки, потом из папки проекта
// (тесты обычно запускаются из x64\Debug)
static bool ReadSource(
    const std::string& name,
    std::string& text
)
{
    const char* folders[] = { "", "..\\..\\", "..\\..\\DimoboxCore\\" };

    for (const char* folder : folders)
    {
        std::ifstream file(std::string(folder) + name, std::ios::binary);

        if (file)
        {
            std::stringstream buffer;

            buffer << file.rdbuf();

            text = buffer.str();

            return true;
        }
    }

    return false;
}



static void TestEncoding()
{
    AssembleResult r = Assembler::Assemble(
        "MOV EAX, 10\n"
        "MOV EBX, 20\n"
        "ADD EAX, EBX\n"
        "HALT\n");

    Check(r.ok && CodeOf(r) == Bytes({ 0x40, 0x00, 0x0A, 0x40, 0x01, 0x14, 0x47, 0x00, 0x01, 0xF0, 0x00 }),
        "MOV/ADD/HALT encode to the expected bytes (MOV 0x40, ADD reg,reg 0x47, SYSCALL 0)");

    Bus bus;

    MakeImage(bus);

    Check(AssembleAndRun(bus, "MOV EAX, 10\nMOV EBX, 20\nADD EAX, EBX\nHALT\n", "sum.exe") == ProgramResult::Finished &&
        bus.cpu.EAX == 30,
        "assembled MOV/ADD program runs on CPU and EAX = 30");

    Check(AssembleAndRun(bus, "MOV EAX, 1\nMOV EBX, 2\nMOV ECX, 3\nMOV EDX, 4\nHALT\n", "regs.exe") == ProgramResult::Finished &&
        bus.cpu.EAX == 1 && bus.cpu.EBX == 2 && bus.cpu.ECX == 3 && bus.cpu.EDX == 4,
        "all four registers EAX, EBX, ECX, EDX");

    r = Assembler::Assemble("PUSH EDX\nPOP ECX\nINC EBX\nDEC ECX\nSUB EAX, ECX\nCMP EAX, EBX\nRET\n");

    Check(r.ok && CodeOf(r) == Bytes({ 0x62, 0x03, 0x63, 0x02, 0x44, 0x01, 0x45, 0x02, 0x48, 0x00, 0x02, 0x49, 0x00, 0x01, 0x65 }),
        "register operands map to CPU register numbers (EAX=0 EBX=1 ECX=2 EDX=3)");

    r = Assembler::Assemble("MOV EAX, 0x1F\nMOV EBX, 255\nMOV ECX, -1\nMOV EDX, 'A'\nPRINT_CHAR 0\nHALT\n");

    Check(r.ok && CodeOf(r) == Bytes({ 0x40, 0x00, 0x1F, 0x40, 0x01, 0xFF, 0x40, 0x02, 0xFF, 0x40, 0x03, 0x41, 0x20, 0x00, 0xF0, 0x00 }),
        "numbers: hex 0x1F, 255, -1, char 'A' (imm8 is one byte)");

    AssembleAndRun(bus, "MOV EAX, 0x1F\nMOV EBX, 255\nMOV ECX, -1\nMOV EDX, 'A'\nHALT\n", "nums.exe");

    Check(bus.cpu.EAX == 0x1F && bus.cpu.EBX == -1 && bus.cpu.ECX == -1 && bus.cpu.EDX == 65,
        "numbers run: 255 is the byte 0xFF, which the signed CPU reads as -1");

    r = Assembler::Assemble("; header comment\nMOV EAX, 10 ; set counter\n\n   ; only comment\nHALT ; done\n");

    Check(r.ok && CodeOf(r) == Bytes({ 0x40, 0x00, 0x0A, 0xF0, 0x00 }),
        "comments (full line and trailing) are ignored");

    r = Assembler::Assemble("PRINT_STRING \"Hi; there\"\nHALT\n");

    Check(r.ok && CodeOf(r) == Bytes({ 0x30, 9, 'H', 'i', ';', ' ', 't', 'h', 'e', 'r', 'e', 0xF0, 0x00 }),
        "';' inside a string literal is not a comment");
}



static void TestLabels()
{
    Bus bus;

    MakeImage(bus);

    // backward label: MOV до метки, цикл на INC/CMP/JNZ
    Check(AssembleAndRun(bus,
        "MOV EAX, 1\n"
        "start:\n"
        "    INC EAX\n"
        "    CMP EAX, 10\n"
        "    JNZ start\n"
        "    HALT\n", "loop.exe") == ProgramResult::Finished && bus.cpu.EAX == 10,
        "backward label: JNZ start runs the loop to EAX = 10");

    // та же форма, но MOV внутри цикла: EAX каждый раз сбрасывается в 1,
    // CMP с 10 не совпадает никогда -> программа бесконечна (ловится StepLimit)
    Check(AssembleAndRun(bus,
        "start:\n"
        "    MOV EAX, 1\n"
        "    INC EAX\n"
        "    CMP EAX, 10\n"
        "    JNZ start\n"
        "    HALT\n", "endless.exe") == ProgramResult::StepLimit,
        "MOV inside the loop -> never reaches 10, stopped by StepLimit");

    // forward label: JMP пропускает MOV EAX,5
    Check(AssembleAndRun(bus,
        "JMP skip\n"
        "MOV EAX, 5\n"
        "skip:\n"
        "MOV EAX, 7\n"
        "HALT\n", "fwd.exe") == ProgramResult::Finished && bus.cpu.EAX == 7,
        "forward label: JMP skip jumps over one instruction");

    Check(AssembleAndRun(bus,
        "MOV EBX, 0\n"
        "CMP EBX, 0\n"
        "JZ yes\n"
        "MOV ECX, 1\n"
        "HALT\n"
        "yes:\n"
        "MOV ECX, 2\n"
        "HALT\n", "jz.exe") == ProgramResult::Finished && bus.cpu.ECX == 2,
        "JZ label (forward) taken when ZF = 1");

    Check(AssembleAndRun(bus,
        "MOV EBX, 1\n"
        "CMP EBX, 0\n"
        "JZ yes\n"
        "MOV ECX, 1\n"
        "HALT\n"
        "yes:\n"
        "MOV ECX, 2\n"
        "HALT\n", "jz2.exe") == ProgramResult::Finished && bus.cpu.ECX == 1,
        "JZ label not taken when ZF = 0");

    Check(AssembleAndRun(bus,
        "MOV EBX, 0\n"
        "CMP EBX, 0\n"
        "JNZ no\n"
        "MOV ECX, 3\n"
        "HALT\n"
        "no:\n"
        "MOV ECX, 4\n"
        "HALT\n", "jnz.exe") == ProgramResult::Finished && bus.cpu.ECX == 3,
        "JNZ label not taken when ZF = 1");

    // CALL label; main -> f1 -> f2 -> RET -> f1 -> RET -> main
    Check(AssembleAndRun(bus,
        "CALL f1\n"
        "MOV EDX, 5\n"
        "HALT\n"
        "f1:\n"
        "MOV ECX, 1\n"
        "CALL f2\n"
        "ADD ECX, 10\n"
        "RET\n"
        "f2:\n"
        "MOV EBX, 100\n"
        "RET\n", "calls.exe") == ProgramResult::Finished &&
        bus.cpu.EBX == 100 && bus.cpu.ECX == 11 && bus.cpu.EDX == 5 &&
        bus.cpu.GetSP() == (unsigned int)MemoryMap::StackEnd,
        "CALL label: main -> f1 -> f2 -> RET -> f1 -> RET -> main, SP balanced");

    AssembleResult r = Assembler::Assemble("JMP end\nHALT\nend:\nHALT\n");

    Check(r.ok && CodeOf(r) == Bytes({ 0x50, 0x05, 0x00, 0xF0, 0x00, 0xF0, 0x00 }),
        "label offsets are relative to the program start (end = 5)");
}



static void TestErrors()
{
    AssembleResult r = Assembler::Assemble("MOV EAX, 1\nFOO EAX\nHALT\n");

    Check(!r.ok && r.exe.empty() && HasError(r, 2, "Unknown instruction 'FOO'"),
        "unknown instruction -> error on its line, no EXE");

    r = Assembler::Assemble("MOV EAX, 1\nMOV FOO, 1\n");

    Check(HasError(r, 2, "Unknown register"),
        "unknown register -> error");

    r = Assembler::Assemble("JMP nowhere\nHALT\n");

    Check(HasError(r, 1, "Unknown label 'nowhere'"),
        "unknown label -> error");

    r = Assembler::Assemble("MOV EAX, 12Q\n");

    Check(HasError(r, 1, "Invalid number"),
        "invalid number -> error");

    r = Assembler::Assemble("MOV EAX\n");

    Check(HasError(r, 1, "Missing operand"),
        "missing operand (MOV EAX) -> error");

    r = Assembler::Assemble("MOV EAX,\n");

    Check(HasError(r, 1, "Missing operand"),
        "empty operand (MOV EAX,) -> error");

    r = Assembler::Assemble("HALT EAX\n");

    Check(HasError(r, 1, "Too many operands"),
        "extra operand -> error");

    r = Assembler::Assemble("a:\nMOV EAX, 1\na:\nHALT\n");

    Check(HasError(r, 3, "Duplicate label 'a'"),
        "duplicate label -> error on the second definition");

    r = Assembler::Assemble("MOV SP, 1\n");

    Check(HasError(r, 1, "SP cannot be used"),
        "SP as operand -> error (CPU manages SP itself)");

    r = Assembler::Assemble("MOV EAX, 300\n");

    Check(HasError(r, 1, "out of range"),
        "immediate 300 -> out of range");

    r = Assembler::Assemble("PRINT_CHAR EAX\n");

    Check(HasError(r, 1, "Expected number, got register"),
        "PRINT_CHAR EAX -> error (CPU has no register form of PRINT_CHAR)");

    r = Assembler::Assemble("LOAD EAX, 0x10000\n");

    Check(HasError(r, 1, "out of range"),
        "LOAD address above 0xFFFF -> out of range");

    r = Assembler::Assemble("PRINT_STRING \"abc\n");

    Check(HasError(r, 1, "Unterminated string"),
        "unterminated string -> error");

    r = Assembler::Assemble("MOV EAX, 1\nMOV FOO, 1\nJMP nowhere\nFOO2 EAX\n");

    Check(!r.ok && r.errors.size() == 3 &&
        HasError(r, 2, "Unknown register") &&
        HasError(r, 3, "Unknown label") &&
        HasError(r, 4, "Unknown instruction"),
        "several errors are collected, each with its own line number");

    Check(Assembler::Describe(AsmError{ 4, "Unknown instruction 'FOO'" }) == "Line 4: Unknown instruction 'FOO'",
        "error text starts with 'Line N:'");

    std::string big;

    for (int i = 0; i < 705; i++)
    {
        big += "WAIT\n";
    }

    r = Assembler::Assemble(big);

    Check(HasError(r, 0, "Program too large"),
        "705 bytes (over the 704-byte program area) -> Program too large");

    r = Assembler::Assemble("; only a comment\n");

    Check(HasError(r, 0, "Program is empty"),
        "source without instructions -> Program is empty");
}



static void TestExecutableOutput()
{
    AssembleResult r = Assembler::Assemble("PRINT_STRING \"Hi\"\nHALT\n");

    DimoExecutable exe;

    Check(r.ok &&
        DimoExecutable::Parse(r.exe, exe) == ExeResult::Ok &&
        exe.entryPoint == 0 &&
        exe.code.size() == 6,
        "output is a valid DEXE (ExeResult::Ok, entry 0, code 6 bytes)");

    Check(r.exe.size() == (size_t)DimoExecutable::HeaderSize + 6 &&
        r.exe.compare(0, 4, "DEXE") == 0,
        "output starts with the DEXE magic and the standard header size");

    Bus bus;

    MakeImage(bus);

    Check(AssembleAndRun(bus, "PRINT_STRING \"Hello\"\nPRINT_CHAR '!'\nHALT\n", "hi.exe") == ProgramResult::Finished &&
        ScreenText(bus.vga).find("Hello!") != std::string::npos,
        "assembled program prints through PRINT_STRING and PRINT_CHAR");

    Check(AssembleAndRun(bus, "MOV EAX, 0\nLOAD EBX, 0x10\nHALT\n", "badld.exe") == ProgramResult::MemoryFault,
        "assembled program that reads OS memory -> MemoryFault (CPU guards it)");

    Check(AssembleAndRun(bus, "MOV EAX, 0\nMOV EBX, 1\nBOGUS\n", "bad.exe") == ProgramResult::InvalidFormat,
        "source with errors does not produce an EXE to run");
}



// команды Shell: asm <src> <out>, затем run <out>; ввод идёт через HandleKey
static void TestShellCommand()
{
    Bus bus;

    MakeImage(bus);

    VGA& vga = bus.vga;

    bus.fs.WriteFile("hi.asm", "PRINT_STRING \"From shell\"\nHALT\n");

    Enter(bus, "asm hi.asm hi.exe");

    Check(ScreenText(vga).find("Assembled") != std::string::npos &&
        bus.fs.Exists("hi.exe"),
        "shell: asm hi.asm hi.exe writes hi.exe to DimoFS");

    Enter(bus, "run hi.exe");

    Check(ScreenText(vga).find("From shell") != std::string::npos,
        "shell: run hi.exe executes the assembled program");

    bus.fs.WriteFile("bad.asm", "MOV EAX, 1\nFOO\n");

    Enter(bus, "asm bad.asm bad.exe");

    Check(ScreenText(vga).find("Line 2: Unknown instruction 'FOO'") != std::string::npos &&
        !bus.fs.Exists("bad.exe"),
        "shell: asm with errors prints 'Line 2: ...' and writes no EXE");

    Enter(bus, "asm");

    Check(ScreenText(vga).find("Usage: asm <source.asm> <output.exe>") != std::string::npos,
        "shell: asm without arguments prints usage");

    Enter(bus, "asm missing.asm out.exe");

    Check(!bus.fs.Exists("out.exe") && ScreenText(vga).find("File not found.") != std::string::npos,
        "shell: asm with a missing source reports the file error");

    Enter(bus, "help");

    Check(ScreenText(vga).find("asm      - assemble") != std::string::npos,
        "shell: help lists the asm command");
}



static void TestSampleFiles()
{
    // hello.asm
    {
        std::string source;

        Bus bus;

        MakeImage(bus);

        Check(ReadSource("hello.asm", source),
            "hello.asm is found");

        AssembleResult r = Assembler::Assemble(source);

        Check(r.ok, "hello.asm assembles without errors");

        Check(r.ok && r.exe == HelloProgramBytes(),
            "hello.asm produces the same DEXE bytes as the hand-built HelloProgramBytes");

        Check(r.ok && AssembleAndRun(bus, source, "hello.exe") == ProgramResult::Finished &&
            ScreenText(bus.vga).find("Hello from DimoboxOS!") != std::string::npos,
            "hello.asm -> hello.exe runs and prints 'Hello from DimoboxOS!'");
    }

    // counter.asm
    {
        std::string source;

        Bus bus;

        MakeImage(bus);

        Check(ReadSource("counter.asm", source) &&
            Assembler::Assemble(source).exe == CounterProgramBytes(),
            "counter.asm produces the same DEXE bytes as the hand-built CounterProgramBytes");

        Check(ReadSource("counter.asm", source),
            "counter.asm is found");

        Check(AssembleAndRun(bus, source, "counter.exe") == ProgramResult::Finished &&
            ScreenText(bus.vga).find("Counter: 12345") != std::string::npos,
            "counter.asm -> counter.exe runs the CMP/JNZ loop and prints 'Counter: 12345'");
    }

    // math.asm
    {
        std::string source;

        Bus bus;

        MakeImage(bus);

        Check(ReadSource("math.asm", source),
            "math.asm is found");

        Check(ReadSource("math.asm", source) &&
            Assembler::Assemble(source).exe == MathProgramBytes(),
            "math.asm produces the same DEXE bytes as the hand-built MathProgramBytes");

        Check(source.size() <= (size_t)FileSystem::MaxFileSize &&
            Assembler::Assemble(source).exe.size() <= (size_t)FileSystem::MaxFileSize,
            "math.asm and math.exe fit the DimoFS file limit (512 bytes), so asm works inside DimoboxOS");

        Check(AssembleAndRun(bus, source, "math.exe") == ProgramResult::Finished &&
            ScreenText(bus.vga).find("Sum 1..10 = 55") != std::string::npos,
            "math.asm -> math.exe prints 'Sum 1..10 = 55' (CALL/RET, PUSH/POP, LOAD/STORE, JNZ)");

        Check(bus.cpu.EAX == 55 && bus.Read(0x300) == 55 &&
            bus.cpu.GetSP() == (unsigned int)MemoryMap::StackEnd,
            "math.exe: EAX = 55 at exit, result stored in RAM, stack balanced");
    }
}



// Повреждённые DEXE: ассемблерный выход и DEXE, написанный вручную, не должны
// запускаться. Каждый случай меняет один байт или поле готового файла.
static void TestBrokenExecutables()
{
    AssembleResult r = Assembler::Assemble("PRINT_STRING \"ok\"\nHALT\n");

    Bus bus;

    MakeImage(bus);

    // собранный файл после правки одного поля
    auto Run = [&](const std::string& bytes) {
        bus.fs.WriteFile("broken.exe", bytes);

        return ProgramLoader::Run(bus, "broken.exe");
    };

    Check(r.ok && Run(r.exe) == ProgramResult::Finished,
        "untouched assembler output runs (control case)");

    std::string magic = r.exe;
    magic[0] = 'X';

    Check(Run(magic) == ProgramResult::InvalidFormat,
        "damaged magic -> Invalid executable");

    Check(Run(r.exe.substr(0, DimoExecutable::HeaderSize - 1)) == ProgramResult::InvalidFormat,
        "file shorter than the header -> Invalid executable");

    Check(Run(r.exe.substr(0, r.exe.size() - 1)) == ProgramResult::InvalidFormat,
        "header promises more code than the file has -> Invalid executable");

    std::string entry = r.exe;
    entry[6] = (char)0xFF;
    entry[7] = (char)0x00;

    Check(Run(entry) == ProgramResult::InvalidEntry,
        "entry point beyond the code -> Invalid entry point");

    std::string zero = r.exe;
    zero[8] = 0;
    zero[9] = 0;

    Check(Run(zero) == ProgramResult::InvalidFormat,
        "program size 0 -> Invalid executable");

    std::string version = r.exe;
    version[4] = 9;

    Check(Run(version) == ProgramResult::UnsupportedVersion,
        "unknown version 9 -> Unsupported executable version");

    std::string huge = r.exe;
    huge[8] = (char)0xFF;
    huge[9] = (char)0xFF;

    Check(Run(huge) == ProgramResult::TooLarge,
        "program size above the program area -> Program too large");
}



int RunAssemblerTests()
{
    std::cout << "Assembler tests\n";

    failures = 0;

    TestEncoding();

    TestLabels();

    TestErrors();

    TestExecutableOutput();

    TestShellCommand();

    TestSampleFiles();

    TestBrokenExecutables();


    std::cout
        << (failures == 0 ? "All tests passed.\n" : "Tests FAILED.\n");

    return failures;
}
