#include "CpuTest.h"
#include "Bus.h"
#include "CPU.h"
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



// записывает код в область программы и запускает его напрямую через CPU
static ExecResult RunCode(
    Bus& bus,
    const std::vector<unsigned char>& code,
    int& exitCode
)
{
    for (int address = MemoryMap::ProgramStart;
        address < MemoryMap::ProgramEnd;
        address++)
    {
        bus.Write(address, 0);
    }

    for (size_t i = 0; i < code.size(); i++)
    {
        bus.Write(MemoryMap::ProgramStart + (int)i, code[i]);
    }

    return bus.cpu.RunProgram(
        bus,
        MemoryMap::ProgramStart,
        exitCode
    );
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



int RunCpuTests()
{
    std::cout << "CPU tests\n";

    failures = 0;


    Bus bus;

    MakeImage(bus);

    int exitCode = 0;



    // ---- MOV / регистры ----

    RunCode(bus, { OpMovRegImm, RegEbx, 42, OpSyscall, SysExit }, exitCode);

    Check(bus.cpu.EBX == 42,
        "MOV reg, imm");

    RunCode(bus, {
        OpMovRegImm, RegEax, 1,
        OpMovRegImm, RegEbx, 2,
        OpMovRegImm, RegEcx, 3,
        OpMovRegImm, RegEdx, 4,
        OpSyscall, SysExit }, exitCode);

    Check(bus.cpu.EAX == 1 && bus.cpu.EBX == 2 &&
        bus.cpu.ECX == 3 && bus.cpu.EDX == 4,
        "four registers hold independent values");

    Check(exitCode == 1,
        "SYS_EXIT returns EAX as exit code");

    RunCode(bus, { OpMovRegImm, RegEbx, (unsigned char)-3, OpAddRegImm, RegEbx, 5, OpSyscall, SysExit }, exitCode);

    Check(bus.cpu.EBX == 2,
        "negative immediate (imm8 is signed)");


    // ---- ADD / SUB / CMP с immediate ----

    RunCode(bus, { OpMovRegImm, RegEcx, 5, OpAddRegImm, RegEcx, 10, OpSyscall, SysExit }, exitCode);

    Check(bus.cpu.ECX == 15 && !bus.cpu.ZeroFlag,
        "ADD reg, imm");

    RunCode(bus, { OpMovRegImm, RegEdx, 10, OpSubRegImm, RegEdx, 3, OpSyscall, SysExit }, exitCode);

    Check(bus.cpu.EDX == 7,
        "SUB reg, imm");

    RunCode(bus, { OpMovRegImm, RegEbx, 5, OpSubRegImm, RegEbx, 5, OpSyscall, SysExit }, exitCode);

    Check(bus.cpu.EBX == 0 && bus.cpu.ZeroFlag,
        "SUB to zero sets ZF");

    RunCode(bus, { OpMovRegImm, RegEbx, 5, OpCmpRegImm, RegEbx, 7, OpSyscall, SysExit }, exitCode);

    Check(bus.cpu.EBX == 5 && !bus.cpu.ZeroFlag,
        "CMP reg, imm (not equal): ZF clear, register unchanged");

    RunCode(bus, { OpMovRegImm, RegEbx, 5, OpCmpRegImm, RegEbx, 5, OpSyscall, SysExit }, exitCode);

    Check(bus.cpu.EBX == 5 && bus.cpu.ZeroFlag,
        "CMP reg, imm (equal): ZF set, register unchanged");


    // ---- INC / DEC ----

    RunCode(bus, {
        OpIncReg, RegEcx,
        OpIncReg, RegEcx,
        OpIncReg, RegEcx,
        OpSyscall, SysExit }, exitCode);

    Check(bus.cpu.ECX == 3,
        "INC reg three times");

    RunCode(bus, {
        OpMovRegImm, RegEcx, 1,
        OpDecReg, RegEcx,
        OpSyscall, SysExit }, exitCode);

    Check(bus.cpu.ECX == 0 && bus.cpu.ZeroFlag,
        "DEC reg to zero sets ZF");


    // ---- reg, reg ----

    RunCode(bus, {
        OpMovRegImm, RegEbx, 7,
        OpMovRegReg, RegEcx, RegEbx,
        OpAddRegReg, RegEdx, RegEcx,
        OpSyscall, SysExit }, exitCode);

    Check(bus.cpu.ECX == 7 && bus.cpu.EDX == 7 && bus.cpu.EBX == 7,
        "MOV reg, reg and ADD reg, reg");

    RunCode(bus, {
        OpMovRegImm, RegEbx, 7,
        OpMovRegReg, RegEcx, RegEbx,
        OpAddRegReg, RegEdx, RegEcx,
        OpSubRegReg, RegEcx, RegEdx,
        OpSyscall, SysExit }, exitCode);

    Check(bus.cpu.ECX == 0 && bus.cpu.ZeroFlag,
        "SUB reg, reg to zero sets ZF");

    RunCode(bus, {
        OpMovRegImm, RegEbx, 7,
        OpMovRegImm, RegEcx, 9,
        OpCmpRegReg, RegEbx, RegEcx,
        OpSyscall, SysExit }, exitCode);

    Check(bus.cpu.EBX == 7 && bus.cpu.ECX == 9 && !bus.cpu.ZeroFlag,
        "CMP reg, reg (not equal)");


    // ---- переходы ----

    // JMP пропускает MOV EBX,1
    RunCode(bus, {
        OpJmp, 6, 0,
        OpMovRegImm, RegEbx, 1,
        OpMovRegImm, RegEbx, 2,
        OpSyscall, SysExit }, exitCode);

    Check(bus.cpu.EBX == 2,
        "JMP skips instructions");

    // JZ: ZF = 1, прыжок выполняется
    RunCode(bus, {
        OpCmpRegImm, RegEbx, 0,
        OpJz, 9, 0,
        OpMovRegImm, RegEcx, 1,
        OpMovRegImm, RegEdx, 2,
        OpSyscall, SysExit }, exitCode);

    Check(bus.cpu.ECX == 0 && bus.cpu.EDX == 2,
        "JZ taken when ZF = 1");

    // JZ: ZF = 0, прыжка нет
    RunCode(bus, {
        OpMovRegImm, RegEbx, 1,
        OpCmpRegImm, RegEbx, 0,
        OpJz, 12, 0,
        OpMovRegImm, RegEcx, 1,
        OpSyscall, SysExit }, exitCode);

    Check(bus.cpu.ECX == 1,
        "JZ not taken when ZF = 0");

    // JNZ: ZF = 1, прыжка нет
    RunCode(bus, {
        OpCmpRegImm, RegEbx, 0,
        OpJnz, 12, 0,
        OpMovRegImm, RegEcx, 1,
        OpSyscall, SysExit }, exitCode);

    Check(bus.cpu.ECX == 1,
        "JNZ not taken when ZF = 1");


    // ---- цикл ----

    // MOV ECX,0 ; loop: INC ECX ; CMP ECX,5 ; JNZ loop ; SYS_EXIT
    RunCode(bus, {
        OpMovRegImm, RegEcx, 0,
        OpIncReg, RegEcx,
        OpCmpRegImm, RegEcx, 5,
        OpJnz, 3, 0,
        OpSyscall, SysExit }, exitCode);

    Check(bus.cpu.ECX == 5,
        "loop with JNZ runs exactly 5 iterations");


    // ---- PC и точка входа ----

    unsigned int pcBefore = bus.cpu.GetPC();

    RunCode(bus, { OpSyscall, SysExit }, exitCode);

    Check(bus.cpu.GetPC() == pcBefore,
        "PC is restored after program exits");

    // точка входа со смещения 3: первые три HALT не выполняются
    std::vector<unsigned char> entryCode =
    {
        OpHalt, OpHalt, OpHalt,
        OpMovRegImm, RegEbx, 9,
        OpSyscall, SysExit
    };

    RunCode(bus, entryCode, exitCode);

    ExecResult entryResult = bus.cpu.RunProgram(
        bus,
        MemoryMap::ProgramStart + 3,
        exitCode
    );

    Check(entryResult == ExecResult::Exited && bus.cpu.EBX == 9,
        "RunProgram starts at the given entry address");


    // ---- сброс регистров перед запуском ----

    RunCode(bus, { OpMovRegImm, RegEbx, 5, OpSyscall, SysExit }, exitCode);

    RunCode(bus, { OpSyscall, SysExit }, exitCode);

    Check(bus.cpu.EBX == 0 && !bus.cpu.ZeroFlag,
        "registers are reset before each program");


    // ---- ошибки и границы ----

    Check(RunCode(bus, { 0x77 }, exitCode) == ExecResult::IllegalOpcode,
        "unknown opcode -> IllegalOpcode");

    Check(RunCode(bus, { OpMovRegImm, 9, 1 }, exitCode) == ExecResult::IllegalRegister,
        "register index 9 -> IllegalRegister");

    Check(RunCode(bus, { OpIncReg, 4 }, exitCode) == ExecResult::IllegalRegister,
        "register index 4 (INC) -> IllegalRegister");

    Check(RunCode(bus, { OpJmp, 0x00, 0x04 }, exitCode) == ExecResult::OutOfRange,
        "JMP outside program area -> OutOfRange");

    Check(RunCode(bus, { OpSyscall, 5 }, exitCode) == ExecResult::BadSyscall,
        "unknown syscall -> BadSyscall");

    // код доходит до конца области программы и идёт дальше
    std::vector<unsigned char> fallOff(MemoryMap::ProgramCapacity, 0);

    fallOff[0] = OpJmp;
    fallOff[1] = (unsigned char)((MemoryMap::ProgramCapacity - 2) & 0xFF);
    fallOff[2] = (unsigned char)((MemoryMap::ProgramCapacity - 2) >> 8);
    fallOff[MemoryMap::ProgramCapacity - 2] = OpPrintChar;
    fallOff[MemoryMap::ProgramCapacity - 1] = 'x';

    Check(RunCode(bus, fallOff, exitCode) == ExecResult::OutOfRange,
        "running past the end of program area -> OutOfRange");

    Check(RunCode(bus, { OpJmp, 0, 0 }, exitCode) == ExecResult::StepLimit,
        "infinite loop -> StepLimit (CPU is not stuck)");

    Check(RunCode(bus, { OpMovRegImm, RegEbx, 1, OpSyscall, SysExit }, exitCode) == ExecResult::Exited,
        "CPU keeps working after an error");


    // ---- вывод ----

    Bus screen;

    MakeImage(screen);

    RunCode(screen, {
        OpMovRegImm, RegEax, 9,
        OpMovRegImm, RegEbx, 65,
        OpPrintReg, RegEbx,
        OpSyscall, SysExit }, exitCode);

    Check(ScreenText(screen.vga).find('A') != std::string::npos,
        "PRINT_REG prints register value as a character");

    Check(exitCode == 9,
        "PRINT_REG does not change EAX");


    // ---- counter.exe (настоящая программа через ProgramLoader) ----

    Bus counter;

    MakeImage(counter);

    counter.fs.WriteFile("counter.exe", CounterProgramBytes());

    Check(ProgramLoader::Run(counter, "counter.exe") == ProgramResult::Finished,
        "counter.exe runs and finishes");

    Check(ScreenText(counter.vga).find("Counter: 12345") != std::string::npos,
        "counter.exe prints 12345 (loop executed by CPU)");


    // ---- LOAD / STORE ----

    RunCode(bus, {
        OpMovRegImm, RegEbx, (unsigned char)-5,
        OpStoreRegAddr, RegEbx, 0x00, 0x02,
        OpLoadRegAddr, RegEcx, 0x00, 0x02,
        OpSyscall, SysExit }, exitCode);

    Check(bus.cpu.ECX == -5,
        "STORE then LOAD round-trips a 32-bit value (program area)");

    RunCode(bus, {
        OpMovRegImm, RegEbx, 0x34,
        OpStoreRegAddr, RegEbx, 0xFC, 0x03,
        OpLoadRegAddr, RegEdx, 0xFC, 0x03,
        OpSyscall, SysExit }, exitCode);

    Check(bus.cpu.EDX == 0x34,
        "STORE/LOAD inside the stack area (0x3FC)");


    // ---- PUSH / POP / SP ----

    RunCode(bus, {
        OpMovRegImm, RegEbx, 11,
        OpPushReg, RegEbx,
        OpMovRegImm, RegEbx, 0,
        OpPopReg, RegEcx,
        OpSyscall, SysExit }, exitCode);

    Check(bus.cpu.ECX == 11 && bus.cpu.GetSP() == (unsigned int)MemoryMap::StackEnd,
        "PUSH then POP restores value and SP");

    RunCode(bus, {
        OpMovRegImm, RegEbx, 1,
        OpPushReg, RegEbx,
        OpMovRegImm, RegEbx, 2,
        OpPushReg, RegEbx,
        OpPopReg, RegEcx,
        OpPopReg, RegEdx,
        OpSyscall, SysExit }, exitCode);

    Check(bus.cpu.ECX == 2 && bus.cpu.EDX == 1,
        "stack is LIFO");

    RunCode(bus, {
        OpMovRegImm, RegEbx, 1,
        OpPushReg, RegEbx,
        OpSyscall, SysExit }, exitCode);

    Check(bus.cpu.GetSP() == (unsigned int)MemoryMap::StackEnd - 4,
        "PUSH moves SP down by 4 and writes RAM");

    Check(bus.Read(MemoryMap::StackEnd - 4) == 1,
        "pushed value is stored in the stack area of RAM");


    // ---- CALL / RET ----

    // CALL f; SYS_EXIT; f: MOV EBX,7; RET
    RunCode(bus, {
        OpCall, 5, 0,
        OpSyscall, SysExit,
        OpMovRegImm, RegEbx, 7,
        OpRet }, exitCode);

    Check(bus.cpu.EBX == 7 && bus.cpu.GetSP() == (unsigned int)MemoryMap::StackEnd,
        "CALL jumps to function, RET returns, SP balanced");

    // CALL f -> f: CALL g; RET -> g: MOV ECX,9; RET
    RunCode(bus, {
        OpCall, 5, 0,
        OpSyscall, SysExit,
        OpCall, 9, 0,
        OpRet,
        OpMovRegImm, RegEcx, 9,
        OpRet }, exitCode);

    Check(bus.cpu.ECX == 9 && bus.cpu.GetSP() == (unsigned int)MemoryMap::StackEnd,
        "nested CALL (f calls g) returns to the right places");


    // ---- переполнение и опустошение стека ----

    Check(RunCode(bus, { OpCall, 0, 0 }, exitCode) == ExecResult::StackOverflow,
        "endless recursion -> StackOverflow");

    Check(RunCode(bus, { OpPopReg, RegEbx }, exitCode) == ExecResult::StackUnderflow,
        "POP from empty stack -> StackUnderflow");

    Check(RunCode(bus, { OpRet }, exitCode) == ExecResult::StackUnderflow,
        "RET from empty stack -> StackUnderflow");


    // ---- недопустимая память ----

    Check(RunCode(bus, { OpLoadRegAddr, RegEbx, 0x00, 0x00 }, exitCode) == ExecResult::MemoryFault,
        "LOAD from OS area -> MemoryFault");

    Check(RunCode(bus, { OpStoreRegAddr, RegEbx, 0x10, 0x00 }, exitCode) == ExecResult::MemoryFault,
        "STORE into OS area -> MemoryFault");

    Check(RunCode(bus, { OpStoreRegAddr, RegEbx, 0x00, 0x10 }, exitCode) == ExecResult::MemoryFault,
        "STORE into VGA area (0x1000) -> MemoryFault");

    Check(RunCode(bus, { OpLoadRegAddr, RegEbx, 0x00, 0x04 }, exitCode) == ExecResult::MemoryFault,
        "LOAD at StackEnd (outside RAM window for programs) -> MemoryFault");

    Check(RunCode(bus, { OpStoreRegAddr, RegEbx, 0xFF, 0xFF }, exitCode) == ExecResult::MemoryFault,
        "STORE at 0xFFFF -> MemoryFault");

    Check(RunCode(bus, { OpLoadRegAddr, RegEbx, 0xFE, 0x03 }, exitCode) == ExecResult::MemoryFault,
        "LOAD of 4 bytes crossing the end of RAM -> MemoryFault");


    // ---- недопустимый CALL и повреждённый адрес возврата ----

    Check(RunCode(bus, { OpCall, 0x00, 0x04 }, exitCode) == ExecResult::InvalidCall,
        "CALL outside program area -> InvalidCall");

    // f: MOV EBX,1; STORE EBX -> адрес возврата; RET -> адрес 1 вне программы
    Check(RunCode(bus, {
        OpCall, 5, 0,
        OpSyscall, SysExit,
        OpMovRegImm, RegEbx, 1,
        OpStoreRegAddr, RegEbx, 0xFC, 0x03,
        OpRet }, exitCode) == ExecResult::InvalidReturn,
        "corrupted return address -> InvalidReturn");

    Check(RunCode(bus, { OpMovRegImm, RegEbx, 1, OpSyscall, SysExit }, exitCode) == ExecResult::Exited,
        "CPU keeps working after stack and memory errors");


    // ---- functions.exe: CALL/RET, PUSH/POP, вложенный вызов, арифметика ----

    Bus functions;

    MakeImage(functions);

    functions.fs.WriteFile("functions.exe", FunctionsProgramBytes());

    Check(ProgramLoader::Run(functions, "functions.exe") == ProgramResult::Finished,
        "functions.exe runs and finishes");

    Check(ScreenText(functions.vga).find("Result: 9") != std::string::npos,
        "functions.exe prints 'Result: 9' (square(3) via nested CALL)");

    Check(functions.cpu.GetSP() == (unsigned int)MemoryMap::StackEnd,
        "functions.exe leaves the stack balanced");


    // ---- LOAD / STORE: сценарий MOV EAX, value; STORE EAX, addr; LOAD EBX, addr ----

    RunCode(bus, {
        OpMovRegImm, RegEax, 0x5A,
        OpStoreRegAddr, RegEax, 0x20, 0x03,
        OpMovRegImm, RegEbx, 0,
        OpLoadRegAddr, RegEbx, 0x20, 0x03,
        OpSyscall, SysExit }, exitCode);

    Check(bus.cpu.EBX == 0x5A && bus.Read(0x320) == 0x5A,
        "MOV EAX; STORE EAX,addr; LOAD EBX,addr -> EBX holds the stored value");

    RunCode(bus, {
        OpMovRegImm, RegEax, (unsigned char)-2,
        OpStoreRegAddr, RegEax, 0x24, 0x03,
        OpSyscall, SysExit }, exitCode);

    Check(bus.Read(0x324) == 0xFE && bus.Read(0x325) == 0xFF &&
        bus.Read(0x326) == 0xFF && bus.Read(0x327) == 0xFF,
        "STORE writes 4 little-endian bytes into RAM");


    // ---- PC, ZF и регистры при ошибках и обычной работе ----

    RunCode(bus, { OpSyscall, SysExit }, exitCode);

    unsigned int pcAfterExit = bus.cpu.GetPC();

    Check(RunCode(bus, { OpLoadRegAddr, RegEbx, 0x00, 0x00 }, exitCode) == ExecResult::MemoryFault &&
        bus.cpu.GetPC() == pcAfterExit,
        "PC is restored after a runtime error");

    RunCode(bus, {
        OpCmpRegImm, RegEbx, 0,
        OpMovRegImm, RegEcx, 5,
        OpSyscall, SysExit }, exitCode);

    Check(bus.cpu.ECX == 5 && bus.cpu.ZeroFlag,
        "MOV does not change ZF");

    RunCode(bus, {
        OpMovRegImm, RegEbx, (unsigned char)-3,
        OpMovRegImm, RegEcx, 3,
        OpAddRegReg, RegEbx, RegEcx,
        OpSyscall, SysExit }, exitCode);

    Check(bus.cpu.EBX == 0 && bus.cpu.ZeroFlag,
        "ADD reg, reg to zero sets ZF");


    // ---- память: границы и запрещённые области ----

    Check(RunCode(bus, { OpStoreRegAddr, RegEbx, 0xFE, 0x00 }, exitCode) == ExecResult::MemoryFault,
        "STORE crossing the OS boundary (0xFE..0x101) -> MemoryFault");

    Check(RunCode(bus, { OpStoreRegAddr, RegEbx, 0xFD, 0x03 }, exitCode) == ExecResult::MemoryFault,
        "STORE crossing the end of the stack (0x3FD..0x400) -> MemoryFault");

    Check(RunCode(bus, { OpLoadRegAddr, RegEbx, 0x00, 0x20 }, exitCode) == ExecResult::MemoryFault,
        "LOAD from keyboard area (0x2000) -> MemoryFault");

    Check(RunCode(bus, { OpStoreRegAddr, RegEbx, 0x00, 0x40 }, exitCode) == ExecResult::MemoryFault,
        "STORE into disk area (0x4000) -> MemoryFault");

    Check(RunCode(bus, { OpMovRegImm, RegEbx, 1, OpSyscall, SysExit }, exitCode) == ExecResult::Exited,
        "CPU keeps working after memory faults");


    // ---- CALL/RET: адрес возврата реально лежит в RAM по адресу SP ----

    // CALL f; SYS_EXIT; f: LOAD EBX,[0x3FC]; RET
    // CALL кладёт адрес следующей инструкции (0x100 + 3) по SP = 0x3FC
    RunCode(bus, {
        OpCall, 5, 0,
        OpSyscall, SysExit,
        OpLoadRegAddr, RegEbx, 0xFC, 0x03,
        OpRet }, exitCode);

    Check(bus.cpu.EBX == MemoryMap::ProgramStart + 3,
        "CALL stores return address in RAM at SP");

    // main: CALL f1; MOV EDX,5; SYS_EXIT
    // f1:   MOV ECX,1; CALL f2; ADD ECX,10; RET
    // f2:   MOV EBX,100; RET
    RunCode(bus, {
        OpCall, 8, 0,
        OpMovRegImm, RegEdx, 5,
        OpSyscall, SysExit,
        OpMovRegImm, RegEcx, 1,
        OpCall, 18, 0,
        OpAddRegImm, RegEcx, 10,
        OpRet,
        OpMovRegImm, RegEbx, 100,
        OpRet }, exitCode);

    Check(bus.cpu.EBX == 100 && bus.cpu.ECX == 11 && bus.cpu.EDX == 5 &&
        bus.cpu.GetSP() == (unsigned int)MemoryMap::StackEnd,
        "main -> f1 -> f2 -> RET -> f1 -> RET -> main, SP balanced");


    // ---- стек: переполнение и опустошение не портят SP ----

    // PUSH EAX; JMP 0: стек заполняется, пока не кончится
    Check(RunCode(bus, { OpPushReg, RegEax, OpJmp, 0, 0 }, exitCode) == ExecResult::StackOverflow &&
        bus.cpu.GetSP() == (unsigned int)MemoryMap::StackStart,
        "PUSH loop -> StackOverflow, SP stops at StackStart");

    Check(RunCode(bus, { OpPopReg, RegEbx }, exitCode) == ExecResult::StackUnderflow &&
        bus.cpu.GetSP() == (unsigned int)MemoryMap::StackEnd,
        "POP from empty stack -> StackUnderflow, SP stays at StackEnd");


    // ---- недопустимый CALL и RET ----

    // адрес ровно за концом области программы (0x100 + 0x2C0 = 0x3C0)
    Check(RunCode(bus, { OpCall, 0xC0, 0x02 }, exitCode) == ExecResult::InvalidCall,
        "CALL to the first address past the program area -> InvalidCall");

    // PUSH EAX (EAX = 0); RET -> адрес 0 вне области программы
    Check(RunCode(bus, { OpPushReg, RegEax, OpRet }, exitCode) == ExecResult::InvalidReturn,
        "RET to address 0 (outside program) -> InvalidReturn");

    Check(RunCode(bus, { OpMovRegImm, RegEbx, 2, OpSyscall, SysExit }, exitCode) == ExecResult::Exited,
        "CPU keeps working after invalid CALL and RET");


    // ---- math.exe (настоящая программа через ProgramLoader) ----

    Bus math;

    MakeImage(math);

    math.fs.WriteFile("math.exe", MathProgramBytes());

    Check(ProgramLoader::Run(math, "math.exe") == ProgramResult::Finished,
        "math.exe runs and finishes");

    Check(ScreenText(math.vga).find("Sum 1..10 = 55") != std::string::npos,
        "math.exe prints 'Sum 1..10 = 55' (sum computed by CPU)");

    Check(math.cpu.EAX == 55 && math.Read(0x300) == 55,
        "math.exe: result is in EAX at exit and was stored in RAM");

    Check(math.cpu.GetSP() == (unsigned int)MemoryMap::StackEnd,
        "math.exe leaves the stack balanced");


    // ---- остановка по Stop(): последним, потому что CPU остаётся остановлен ----

    Bus stopped;

    MakeImage(stopped);

    stopped.cpu.Stop();

    Check(RunCode(stopped, { OpSyscall, SysExit }, exitCode) == ExecResult::Aborted,
        "Stop() aborts a running program");


    std::cout
        << (failures == 0 ? "All tests passed.\n" : "Tests FAILED.\n");

    return failures;
}
