#include "CPU.h"
#include "Bus.h"
#include "MemoryMap.h"

// Выполнение программ DEXE: декодер и исполнение инструкций.
//
// Программа выполняется в потоке CPU. Shell вызывает её из обработчика IRQ,
// поэтому второго потока и гонок нет. Каждый байт программы проверяется по
// границам перед чтением, переходы и возвраты проверяются до изменения PC.
//
// ABI (минимальный):
//   EAX        результат функции и код выхода программы (SYS_EXIT)
//   EBX, ECX, EDX  аргументы и временные значения; передаются через регистры
//   SP         стек; растёт вниз, 32-битные слова, little-endian
//   CALL       кладёт адрес следующей инструкции на стек и переходит на функцию
//   RET        забирает адрес со стека и возвращается в вызывающую программу
//   Вызываемая функция может менять любой регистр; сохранять — через PUSH/POP.


// Сбрасывает регистры, флаги и SP перед запуском программы.
void CPU::ResetRegisters()
{
    EAX = 0;
    EBX = 0;
    ECX = 0;
    EDX = 0;
    EBP = 0;
    ESI = 0;
    EDI = 0;

    ZeroFlag = false;
    CarryFlag = false;
    SignFlag = false;
    OverflowFlag = false;
    ParityFlag = false;
    AuxFlag = false;
    DirectionFlag = false;

    SP = MemoryMap::StackEnd;
}



unsigned int CPU::GetPC() const
{
    return PC;
}



unsigned int CPU::GetSP() const
{
    return SP;
}



// Читает байт программы по PC; PC должен быть внутри области программы.
bool CPU::FetchProgramByte(
    Bus& bus,
    unsigned char& out
)
{
    if (PC < (unsigned int)MemoryMap::ProgramStart ||
        PC >= (unsigned int)MemoryMap::ProgramEnd)
    {
        return false;
    }

    out = bus.Read((int)PC);

    PC++;

    return true;
}



// addr16, little-endian
bool CPU::FetchProgramWord(
    Bus& bus,
    unsigned int& out
)
{
    unsigned char low = 0;
    unsigned char high = 0;

    if (!FetchProgramByte(bus, low) ||
        !FetchProgramByte(bus, high))
    {
        return false;
    }

    out = low | (high << 8);

    return true;
}



void CPU::PrintFromProgram(
    Bus& bus,
    unsigned char c
)
{
    bus.vga.Write(0, c);

    EAX = c;
}



// Регистр по номеру; nullptr для номера вне 0..3
int* CPU::RegisterPointer(unsigned char index)
{
    switch (index)
    {
    case RegEax: return &EAX;
    case RegEbx: return &EBX;
    case RegEcx: return &ECX;
    case RegEdx: return &EDX;
    }

    return nullptr;
}



// 32-битное слово из RAM, little-endian
bool CPU::ReadWord(
    Bus& bus,
    unsigned int address,
    unsigned int& out
)
{
    unsigned int value = 0;

    for (int i = 0; i < 4; i++)
    {
        value |= (unsigned int)bus.Read((int)(address + i)) << (8 * i);
    }

    out = value;

    return true;
}



void CPU::WriteWord(
    Bus& bus,
    unsigned int address,
    unsigned int value
)
{
    for (int i = 0; i < 4; i++)
    {
        bus.Write(
            (int)(address + i),
            (unsigned char)((value >> (8 * i)) & 0xFF)
        );
    }
}



// SP -= 4; запись. Проверка до изменения SP: при переполнении ничего не меняется.
ExecResult CPU::PushValue(
    Bus& bus,
    unsigned int value
)
{
    if (SP < (unsigned int)MemoryMap::StackStart + 4)
    {
        return ExecResult::StackOverflow;
    }

    SP -= 4;

    WriteWord(bus, SP, value);

    return ExecResult::Running;
}



// чтение; SP += 4. Пустой стек (SP == StackEnd) — ошибка.
ExecResult CPU::PopValue(
    Bus& bus,
    unsigned int& out
)
{
    if (SP >= (unsigned int)MemoryMap::StackEnd)
    {
        return ExecResult::StackUnderflow;
    }

    ReadWord(bus, SP, out);

    SP += 4;

    return ExecResult::Running;
}



// Арифметика и сравнения. MOV ZF не меняет; CMP только выставляет ZF.
static void ApplyAlu(
    unsigned char opcode,
    int& dst,
    int src,
    bool& zeroFlag
)
{
    switch (opcode)
    {
    case OpMovRegImm:
    case OpMovRegReg:
        dst = src;
        break;

    case OpAddRegImm:
    case OpAddRegReg:
        dst += src;
        zeroFlag = (dst == 0);
        break;

    case OpSubRegImm:
    case OpSubRegReg:
        dst -= src;
        zeroFlag = (dst == 0);
        break;

    case OpCmpRegImm:
    case OpCmpRegReg:
        zeroFlag = (dst == src);
        break;
    }
}



// MOV / ADD / SUB / CMP reg, imm8
ExecResult CPU::ExecRegImm(
    Bus& bus,
    unsigned char opcode
)
{
    unsigned char regIndex = 0;
    unsigned char immediate = 0;

    if (!FetchProgramByte(bus, regIndex) ||
        !FetchProgramByte(bus, immediate))
    {
        return ExecResult::OutOfRange;
    }

    int* dst = RegisterPointer(regIndex);

    if (dst == nullptr)
    {
        return ExecResult::IllegalRegister;
    }

    // imm8 знаковый: 0xFF = -1
    ApplyAlu(opcode, *dst, (signed char)immediate, ZeroFlag);

    return ExecResult::Running;
}



// MOV / ADD / SUB / CMP reg, reg
ExecResult CPU::ExecRegReg(
    Bus& bus,
    unsigned char opcode
)
{
    unsigned char dstIndex = 0;
    unsigned char srcIndex = 0;

    if (!FetchProgramByte(bus, dstIndex) ||
        !FetchProgramByte(bus, srcIndex))
    {
        return ExecResult::OutOfRange;
    }

    int* dst = RegisterPointer(dstIndex);
    int* src = RegisterPointer(srcIndex);

    if (dst == nullptr || src == nullptr)
    {
        return ExecResult::IllegalRegister;
    }

    ApplyAlu(opcode, *dst, *src, ZeroFlag);

    return ExecResult::Running;
}



// INC / DEC / PRINT_REG reg
ExecResult CPU::ExecOneReg(
    Bus& bus,
    unsigned char opcode
)
{
    unsigned char regIndex = 0;

    if (!FetchProgramByte(bus, regIndex))
    {
        return ExecResult::OutOfRange;
    }

    int* reg = RegisterPointer(regIndex);

    if (reg == nullptr)
    {
        return ExecResult::IllegalRegister;
    }

    switch (opcode)
    {

    case OpIncReg:
        (*reg)++;
        ZeroFlag = (*reg == 0);
        break;

    case OpDecReg:
        (*reg)--;
        ZeroFlag = (*reg == 0);
        break;

    case OpPrintReg:
        // EAX не трогаем: это регистр программы, а не канал вывода
        bus.vga.Write(0, (unsigned char)*reg);
        break;
    }

    return ExecResult::Running;
}



// JMP / JZ / JNZ addr16. Инструкция всегда занимает 3 байта;
// если условие не выполнено, PC просто идёт дальше.
ExecResult CPU::ExecJump(
    Bus& bus,
    unsigned char opcode
)
{
    unsigned int target = 0;

    if (!FetchProgramWord(bus, target))
    {
        return ExecResult::OutOfRange;
    }

    if (target >= (unsigned int)MemoryMap::ProgramCapacity)
    {
        return ExecResult::OutOfRange;
    }

    bool take =
        opcode == OpJmp ||
        (opcode == OpJz && ZeroFlag) ||
        (opcode == OpJnz && !ZeroFlag);

    if (take)
    {
        PC = (unsigned int)MemoryMap::ProgramStart + target;
    }

    return ExecResult::Running;
}



// LOAD reg, addr / STORE reg, addr — 32-битное значение.
// Адрес должен лежать целиком в области программы и стека.
ExecResult CPU::ExecMemory(
    Bus& bus,
    unsigned char opcode
)
{
    unsigned char regIndex = 0;
    unsigned int address = 0;

    if (!FetchProgramByte(bus, regIndex) ||
        !FetchProgramWord(bus, address))
    {
        return ExecResult::OutOfRange;
    }

    int* reg = RegisterPointer(regIndex);

    if (reg == nullptr)
    {
        return ExecResult::IllegalRegister;
    }

    if (!MemoryMap::IsUserRange(address, 4))
    {
        return ExecResult::MemoryFault;
    }

    if (opcode == OpLoadRegAddr)
    {
        unsigned int value = 0;

        ReadWord(bus, address, value);

        *reg = (int)value;
    }
    else
    {
        WriteWord(bus, address, (unsigned int)*reg);
    }

    return ExecResult::Running;
}



// PUSH reg / POP reg
ExecResult CPU::ExecStackReg(
    Bus& bus,
    unsigned char opcode
)
{
    unsigned char regIndex = 0;

    if (!FetchProgramByte(bus, regIndex))
    {
        return ExecResult::OutOfRange;
    }

    int* reg = RegisterPointer(regIndex);

    if (reg == nullptr)
    {
        return ExecResult::IllegalRegister;
    }

    if (opcode == OpPushReg)
    {
        return PushValue(bus, (unsigned int)*reg);
    }

    unsigned int value = 0;

    ExecResult result = PopValue(bus, value);

    if (result != ExecResult::Running)
    {
        return result;
    }

    *reg = (int)value;

    return ExecResult::Running;
}



// CALL addr16: адрес следующей инструкции — на стек, затем переход.
ExecResult CPU::ExecCall(Bus& bus)
{
    unsigned int target = 0;

    if (!FetchProgramWord(bus, target))
    {
        return ExecResult::OutOfRange;
    }

    if (target >= (unsigned int)MemoryMap::ProgramCapacity)
    {
        return ExecResult::InvalidCall;
    }

    // PC уже указывает на инструкцию после CALL
    ExecResult result = PushValue(bus, PC);

    if (result != ExecResult::Running)
    {
        return result;
    }

    PC = (unsigned int)MemoryMap::ProgramStart + target;

    return ExecResult::Running;
}



// RET: адрес со стека в PC. Адрес должен быть внутри области программы.
ExecResult CPU::ExecRet(Bus& bus)
{
    unsigned int address = 0;

    ExecResult result = PopValue(bus, address);

    if (result != ExecResult::Running)
    {
        return result;
    }

    if (address < (unsigned int)MemoryMap::ProgramStart ||
        address >= (unsigned int)MemoryMap::ProgramEnd)
    {
        return ExecResult::InvalidReturn;
    }

    PC = address;

    return ExecResult::Running;
}



// Одна инструкция: fetch -> decode -> execute. PC уже указывает на следующую.
ExecResult CPU::StepProgram(
    Bus& bus,
    int& exitCode
)
{
    unsigned char opcode = 0;

    if (!FetchProgramByte(bus, opcode))
    {
        return ExecResult::OutOfRange;
    }


    switch (opcode)
    {

    case OpWait:
        return ExecResult::Running;


    case OpPrintChar:
    {
        unsigned char symbol = 0;

        if (!FetchProgramByte(bus, symbol))
        {
            return ExecResult::OutOfRange;
        }

        PrintFromProgram(bus, symbol);

        return ExecResult::Running;
    }


    case OpPrintString:
    {
        unsigned char length = 0;

        if (!FetchProgramByte(bus, length))
        {
            return ExecResult::OutOfRange;
        }

        for (int i = 0; i < length; i++)
        {
            unsigned char symbol = 0;

            if (!FetchProgramByte(bus, symbol))
            {
                return ExecResult::OutOfRange;
            }

            PrintFromProgram(bus, symbol);
        }

        return ExecResult::Running;
    }


    case OpSyscall:
    {
        unsigned char number = 0;

        if (!FetchProgramByte(bus, number))
        {
            return ExecResult::OutOfRange;
        }

        if (number == SysExit)
        {
            exitCode = EAX;

            return ExecResult::Exited;
        }

        return ExecResult::BadSyscall;
    }


    case OpMovRegImm:
    case OpAddRegImm:
    case OpSubRegImm:
    case OpCmpRegImm:
        return ExecRegImm(bus, opcode);


    case OpMovRegReg:
    case OpAddRegReg:
    case OpSubRegReg:
    case OpCmpRegReg:
        return ExecRegReg(bus, opcode);


    case OpIncReg:
    case OpDecReg:
    case OpPrintReg:
        return ExecOneReg(bus, opcode);


    case OpJmp:
    case OpJz:
    case OpJnz:
        return ExecJump(bus, opcode);


    case OpLoadRegAddr:
    case OpStoreRegAddr:
        return ExecMemory(bus, opcode);


    case OpPushReg:
    case OpPopReg:
        return ExecStackReg(bus, opcode);


    case OpCall:
        return ExecCall(bus);


    case OpRet:
        return ExecRet(bus);


    default:
        return ExecResult::IllegalOpcode;

    }
}



ExecResult CPU::RunProgram(
    Bus& bus,
    unsigned int entry,
    int& exitCode,
    ProgramMode mode
)
{
    unsigned int savedPC = PC;

    PC = entry;

    ResetRegisters();

    // IA-32 программы работают в расширенной RAM и имеют свой стек
    if (mode == ProgramMode::X86)
    {
        SP = (unsigned int)MemoryMap::X86StackEnd;
    }


    ExecResult result = ExecResult::Running;

    int steps = 0;

    while (result == ExecResult::Running)
    {
        // Stop() из главного потока: программа не должна держать CPU вечно
        if (!running)
        {
            result = ExecResult::Aborted;

            break;
        }

        if (steps >= MaxProgramSteps)
        {
            result = ExecResult::StepLimit;

            break;
        }

        steps++;

        result = mode == ProgramMode::X86
            ? StepX86(bus, exitCode)
            : StepProgram(bus, exitCode);
    }


    // прерванная ОС продолжает с того же места
    PC = savedPC;

    return result;
}
