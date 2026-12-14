#include "ExecutableTest.h"
#include "Bus.h"
#include "CPU.h"
#include "Executable.h"
#include "FileSystem.h"
#include "MemoryMap.h"
#include "ProgramLoader.h"
#include "SamplePrograms.h"

#include <iostream>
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



static ExeResult ParseBytes(const std::string& bytes)
{
    DimoExecutable exe;

    return DimoExecutable::Parse(bytes, exe);
}



static void Enter(Bus& bus, const std::string& text)
{
    for (char c : text)
    {
        bus.shell.HandleKey(bus, KeyEvent{ KeyCode::Character, c });
    }

    bus.shell.HandleKey(bus, KeyEvent{ KeyCode::Enter, 0 });
}



int RunExecutableTests()
{
    std::cout << "Executable (DEXE) tests\n";

    failures = 0;


    // ---- формат DEXE ----

    std::string hello = HelloProgramBytes();

    DimoExecutable helloExe;

    Check(DimoExecutable::Parse(hello, helloExe) == ExeResult::Ok &&
        helloExe.entryPoint == 0 && helloExe.code.size() == 25,
        "valid DEXE parses (entry 0, 25 bytes of code)");

    std::string badMagic = hello;
    badMagic[0] = 'X';

    Check(ParseBytes(badMagic) == ExeResult::InvalidFormat,
        "wrong magic -> InvalidFormat");

    // версия 2 теперь допустима (IA-32); неизвестной остаётся 3
    std::string badVersion = hello;
    badVersion[4] = 3;

    Check(ParseBytes(badVersion) == ExeResult::UnsupportedVersion,
        "wrong version -> UnsupportedVersion");

    Check(ParseBytes(DimoExecutable::Build({}, 0)) == ExeResult::InvalidFormat,
        "zero size -> InvalidFormat");

    Check(ParseBytes("DEX") == ExeResult::InvalidFormat,
        "file shorter than header -> InvalidFormat");

    Check(ParseBytes(hello.substr(0, 15)) == ExeResult::InvalidFormat,
        "truncated file (header promises more) -> InvalidFormat");

    std::vector<unsigned char> huge(1000, OpWait);

    Check(ParseBytes(DimoExecutable::Build(huge, 0)) == ExeResult::TooLarge,
        "program bigger than program area -> TooLarge");

    Check(ParseBytes(DimoExecutable::Build(helloExe.code, 30)) == ExeResult::InvalidEntry,
        "entry point outside code -> InvalidEntry");


    // ---- загрузчик и CPU ----

    Disk disk;

    std::vector<unsigned char> image =
    {
        'D', 'I', 'M', 'O', 1, 1, 0xFF
    };

    disk.InitMemory(image);

    Bus bus;

    bus.fs.Mount(disk);

    bus.shell.Start(bus);

    VGA& vga = bus.vga;


    bus.Write(0, 0xAB);


    Check(bus.fs.WriteFile("hello.exe", hello) == FsResult::Ok,
        "hello.exe written to DimoFS");

    ProgramResult r = ProgramLoader::Run(bus, "hello.exe");

    Check(r == ProgramResult::Finished,
        "hello.exe runs and finishes");

    Check(ScreenText(vga).find("Hello from DimoboxOS!") != std::string::npos,
        "hello.exe prints its text");

    Check(bus.Read(MemoryMap::ProgramStart) == OpPrintString,
        "program code is loaded at ProgramStart");

    Check(bus.Read(0) == 0xAB,
        "OS area (address 0) is not touched by program");


    // точка входа: два байта мусора перед кодом, стартуем со смещения 2
    std::vector<unsigned char> withJunk = { OpHalt, OpHalt };

    withJunk.insert(withJunk.end(), helloExe.code.begin(), helloExe.code.end());

    bus.fs.WriteFile("entry.exe", DimoExecutable::Build(withJunk, 2));

    Check(ProgramLoader::Run(bus, "entry.exe") == ProgramResult::Finished,
        "entry point is honoured (junk before it is not executed)");


    // SYS_EXIT останавливает программу; код после него не выполняется
    bus.fs.WriteFile("exit.exe", DimoExecutable::Build(
        { OpPrintChar, 'Z', OpSyscall, SysExit, OpHalt }, 0));

    Check(ProgramLoader::Run(bus, "exit.exe") == ProgramResult::Finished &&
        ScreenText(vga).find("Z") != std::string::npos,
        "SYS_EXIT stops program; following bytes are not executed");


    bus.fs.WriteFile("sys.exe", DimoExecutable::Build(
        { OpSyscall, 5 }, 0));

    Check(ProgramLoader::Run(bus, "sys.exe") == ProgramResult::BadSyscall,
        "unknown syscall -> BadSyscall (OS keeps running)");

    bus.fs.WriteFile("ill.exe", DimoExecutable::Build(
        { 0x77 }, 0));

    Check(ProgramLoader::Run(bus, "ill.exe") == ProgramResult::IllegalOpcode,
        "unknown opcode -> IllegalOpcode (OS keeps running)");

    bus.fs.WriteFile("run.exe", DimoExecutable::Build(
        { OpPrintChar, 'Q' }, 0));

    // без SysExit CPU идёт дальше в область программы, там нули (0 = не опкод)
    Check(ProgramLoader::Run(bus, "run.exe") == ProgramResult::IllegalOpcode,
        "program without exit runs into cleared memory -> IllegalOpcode");

    Check(ProgramLoader::Run(bus, "missing.exe") == ProgramResult::NotFound,
        "missing file -> NotFound");

    bus.fs.WriteFile("broken.exe", "garbage");

    Check(ProgramLoader::Run(bus, "broken.exe") == ProgramResult::InvalidFormat,
        "corrupted file -> InvalidFormat");


    // ---- запуск из Shell ----

    Enter(bus, "hello.exe");

    Check(ScreenText(vga).find("Program finished.") != std::string::npos,
        "shell: NAME.EXE runs the program and reports finish");

    Enter(bus, "run hello.exe");

    Check(ScreenText(vga).find("Hello from DimoboxOS!") != std::string::npos,
        "shell: run <file> works");

    Enter(bus, "run missing.exe");

    Check(ScreenText(vga).find("Program not found") != std::string::npos,
        "shell: missing program -> 'Program not found'");

    Enter(bus, "broken.exe");

    Check(ScreenText(vga).find("Invalid executable") != std::string::npos,
        "shell: broken program -> 'Invalid executable'");

    Enter(bus, "run");

    Check(ScreenText(vga).find("Usage: run <filename>") != std::string::npos,
        "shell: run without argument prints usage");

    Enter(bus, "dir");

    Check(ScreenText(vga).find("hello.exe") != std::string::npos,
        "shell: dir lists hello.exe");

    Check(bus.Read(0) == 0xAB,
        "OS area still intact after all programs");


    std::cout
        << (failures == 0 ? "All tests passed.\n" : "Tests FAILED.\n");

    return failures;
}
