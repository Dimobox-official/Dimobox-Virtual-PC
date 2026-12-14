#include "ProgramLoader.h"
#include "Bus.h"
#include "Executable.h"
#include "MemoryMap.h"


ProgramResult ProgramLoader::Run(
    Bus& bus,
    const std::string& fileName
)
{
    std::string bytes;

    if (bus.fs.ReadFile(fileName, bytes) != FsResult::Ok)
    {
        return ProgramResult::NotFound;
    }

    return RunBytes(bus, bytes);
}



ProgramResult ProgramLoader::RunBytes(
    Bus& bus,
    const std::string& bytes
)
{
    DimoExecutable exe;

    switch (DimoExecutable::Parse(bytes, exe))
    {

    case ExeResult::Ok:
        break;

    case ExeResult::InvalidFormat:
        return ProgramResult::InvalidFormat;

    case ExeResult::UnsupportedVersion:
        return ProgramResult::UnsupportedVersion;

    case ExeResult::TooLarge:
        return ProgramResult::TooLarge;

    case ExeResult::InvalidEntry:
        return ProgramResult::InvalidEntry;
    }


    // версия 2 живёт в расширенной RAM (128 КБ под код), версия 1 — в области программы
    bool x86 = exe.version == DimoExecutable::X86Version;

    int base = x86 ? MemoryMap::X86CodeStart : MemoryMap::ProgramStart;
    int end = x86 ? MemoryMap::X86CodeEnd : MemoryMap::ProgramEnd;

    // старый код из области программы не должен остаться рядом с новым
    for (int address = base; address < end; address++)
    {
        bus.Write(address, 0);
    }


    for (size_t i = 0; i < exe.code.size(); i++)
    {
        bus.Write(
            base + (int)i,
            exe.code[i]
        );
    }


    int exitCode = 0;

    ExecResult result = bus.cpu.RunProgram(
        bus,
        base + exe.entryPoint,
        exitCode,
        x86 ? ProgramMode::X86 : ProgramMode::Dimobox
    );


    switch (result)
    {

    case ExecResult::Exited:
        return ProgramResult::Finished;

    case ExecResult::IllegalOpcode:
        return ProgramResult::IllegalOpcode;

    case ExecResult::IllegalRegister:
        return ProgramResult::IllegalRegister;

    case ExecResult::BadSyscall:
        return ProgramResult::BadSyscall;

    case ExecResult::StepLimit:
        return ProgramResult::StepLimit;

    case ExecResult::Aborted:
        return ProgramResult::Aborted;

    case ExecResult::MemoryFault:
        return ProgramResult::MemoryFault;

    case ExecResult::StackOverflow:
        return ProgramResult::StackOverflow;

    case ExecResult::StackUnderflow:
        return ProgramResult::StackUnderflow;

    case ExecResult::InvalidCall:
        return ProgramResult::InvalidCall;

    case ExecResult::InvalidReturn:
        return ProgramResult::InvalidReturn;

    case ExecResult::DivideError:
        return ProgramResult::DivideError;

    case ExecResult::OutOfRange:
    case ExecResult::Running:
        return ProgramResult::OutOfRange;
    }


    return ProgramResult::OutOfRange;
}



const char* ProgramLoader::Describe(ProgramResult result)
{
    switch (result)
    {
    case ProgramResult::Finished:           return "Program finished.";
    case ProgramResult::NotFound:           return "Program not found";
    case ProgramResult::InvalidFormat:      return "Invalid executable";
    case ProgramResult::UnsupportedVersion: return "Unsupported executable version";
    case ProgramResult::TooLarge:           return "Program too large";
    case ProgramResult::InvalidEntry:       return "Invalid entry point";
    case ProgramResult::IllegalOpcode:      return "Illegal instruction (program stopped)";
    case ProgramResult::IllegalRegister:    return "Illegal register (program stopped)";
    case ProgramResult::BadSyscall:         return "Unknown system call (program stopped)";
    case ProgramResult::OutOfRange:         return "Program ran outside its memory (program stopped)";
    case ProgramResult::StepLimit:          return "Program stopped: too many steps";
    case ProgramResult::Aborted:            return "Program stopped by system";
    case ProgramResult::MemoryFault:        return "Invalid memory access (program stopped)";
    case ProgramResult::StackOverflow:      return "Stack overflow (program stopped)";
    case ProgramResult::StackUnderflow:     return "Stack underflow (program stopped)";
    case ProgramResult::InvalidCall:        return "Invalid call address (program stopped)";
    case ProgramResult::InvalidReturn:      return "Invalid return address (program stopped)";
    case ProgramResult::DivideError:        return "Division error (program stopped)";
    }

    return "Unknown program error";
}
