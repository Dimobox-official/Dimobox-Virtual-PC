#include "CPU.h"
#include "Bus.h"
#include "MemoryMap.h"

#include <limits>


// Расширенный набор IA-32 (версия DEXE 2): сдвиги, умножение и деление,
// NOT/NEG/TEST, IMUL, косвенные CALL/JMP/INC/DEC/PUSH, LEAVE, CMOVcc,
// MOVZX/MOVSX и порты ввода-вывода (IN/OUT).
// Декодер опкодов и ModRM — в CpuX86.cpp; здесь — исполнение групп.


namespace
{
    // номера регистров IA-32 (как в CpuX86.cpp)
    enum X86Reg : unsigned char
    {
        X86Eax,
        X86Ecx,
        X86Edx,
        X86Ebx,
        X86Esp,
        X86Ebp
    };

    const unsigned int SignBit = 0x80000000u;

    // группа ALU с кодом 4 — AND (используется TEST)
    const unsigned char AluAndDigit = 4;

    const unsigned char AluCmpDigit = 7;
}



// Байтовый регистр IA-32: 0..3 — младший байт EAX..EBX, 4..7 — старший байт тех же
unsigned int CPU::ReadX86Byte(unsigned char index)
{
    if (index < 4)
    {
        return ReadX86Register(index) & 0xFF;
    }

    return (ReadX86Register((unsigned char)(index - 4)) >> 8) & 0xFF;
}



// Операнд размером 1 или 2 байта (MOVZX/MOVSX); регистр или память.
// Память читается по байтам, little-endian; диапазон проверяется целиком.
ExecResult CPU::ReadOperandSized(
    Bus& bus,
    const X86Operand& operand,
    unsigned char size,
    unsigned int& out
)
{
    if (operand.isRegister)
    {
        out = size == 1
            ? ReadX86Byte(operand.reg)
            : ReadX86Register(operand.reg) & 0xFFFF;

        return ExecResult::Running;
    }

    if (!MemoryMap::DataInRange(operand.address, size))
    {
        return ExecResult::MemoryFault;
    }

    out = 0;

    for (unsigned char i = 0; i < size; i++)
    {
        out |= (unsigned int)bus.Read((int)(operand.address + i)) << (8 * i);
    }

    return ExecResult::Running;
}



// SHL/SAL, SHR, SAR. count берётся по модулю 32; при нуле флаги не меняются.
unsigned int CPU::ShiftX86(
    unsigned char digit,
    unsigned int value,
    unsigned int count
)
{
    count &= 31;

    if (count == 0)
    {
        return value;
    }

    if (digit < 4)
    {
        // ROL, ROR, RCL, RCR: меняют только CF и OF; ZF, SF, PF не трогают
        unsigned int r = value;

        switch (digit)
        {

        case 0:
            r = (value << count) | (value >> (32 - count));
            CarryFlag = (r & 1) != 0;
            break;

        case 1:
            r = (value >> count) | (value << (32 - count));
            CarryFlag = (r & SignBit) != 0;
            break;

        case 2:
            // RCL: вращение через CF, по одному биту
            for (unsigned int i = 0; i < count; i++)
            {
                bool out = (r & SignBit) != 0;

                r = (r << 1) | (CarryFlag ? 1u : 0u);
                CarryFlag = out;
            }
            break;

        case 3:
            // RCR: вращение через CF, по одному биту
            for (unsigned int i = 0; i < count; i++)
            {
                bool out = (r & 1) != 0;

                r = (r >> 1) | (CarryFlag ? SignBit : 0u);
                CarryFlag = out;
            }
            break;

        }

        // OF при счётчике 1: старший бит XOR CF (ROL, RCL) или XOR следующий бит (ROR, RCR)
        if (count == 1)
        {
            bool next = (digit == 0 || digit == 2)
                ? CarryFlag
                : (r & 0x40000000u) != 0;

            OverflowFlag = ((r & SignBit) != 0) != next;
        }

        return r;
    }

    unsigned int r = value;

    switch (digit)
    {

    case 4:
    case 6:
        // SHL / SAL: CF — последний выдвинутый бит
        CarryFlag = ((value >> (32 - count)) & 1) != 0;
        r = value << count;
        OverflowFlag = count == 1 && (((r & SignBit) != 0) != CarryFlag);
        break;

    case 5:
        // SHR: логический сдвиг вправо
        CarryFlag = ((value >> (count - 1)) & 1) != 0;
        r = value >> count;
        OverflowFlag = count == 1 && (value & SignBit) != 0;
        break;

    case 7:
        // SAR: арифметический сдвиг вправо (знак сохраняется)
        CarryFlag = ((value >> (count - 1)) & 1) != 0;
        r = (unsigned int)((int)value >> count);
        OverflowFlag = false;
        break;

    }

    ZeroFlag = r == 0;
    SignFlag = (r & SignBit) != 0;

    return r;
}



// C1 /r ib, D1 /r, D3 /r: сдвиги на imm8, на 1 и на CL
ExecResult CPU::ExecShiftGroup(
    Bus& bus,
    unsigned char opcode
)
{
    X86Operand rm;

    unsigned char digit = 0;

    ExecResult result = ReadModRM(bus, rm, digit);

    if (result != ExecResult::Running)
    {
        return result;
    }

    unsigned int count = 1;

    if (opcode == 0xC1)
    {
        unsigned char imm = 0;

        if (!FetchX86Byte(bus, imm))
        {
            return ExecResult::OutOfRange;
        }

        count = imm;
    }
    else if (opcode == 0xD3)
    {
        count = ReadX86Register(X86Ecx) & 0xFF;
    }

    unsigned int value = 0;

    result = ReadOperand(bus, rm, value);

    if (result != ExecResult::Running)
    {
        return result;
    }

    return WriteOperand(bus, rm, ShiftX86(digit, value, count));
}



// F7 /0 TEST imm32, /2 NOT, /3 NEG, /4 MUL, /5 IMUL, /6 DIV, /7 IDIV
ExecResult CPU::ExecGroupF7(Bus& bus)
{
    X86Operand rm;

    unsigned char digit = 0;

    ExecResult result = ReadModRM(bus, rm, digit);

    if (result != ExecResult::Running)
    {
        return result;
    }

    if (digit == 0)
    {
        unsigned int imm = 0;

        if (!FetchX86Dword(bus, imm))
        {
            return ExecResult::OutOfRange;
        }

        unsigned int value = 0;

        result = ReadOperand(bus, rm, value);

        if (result != ExecResult::Running)
        {
            return result;
        }

        ComputeX86(AluAndDigit, value, imm);

        return ExecResult::Running;
    }

    unsigned int value = 0;

    result = ReadOperand(bus, rm, value);

    if (result != ExecResult::Running)
    {
        return result;
    }

    unsigned int eax = ReadX86Register(X86Eax);
    unsigned int edx = ReadX86Register(X86Edx);

    switch (digit)
    {

    case 2:
        return WriteOperand(bus, rm, ~value);

    case 3:
    {
        CarryFlag = value != 0;
        OverflowFlag = value == SignBit;

        unsigned int r = 0u - value;

        AuxFlag = ((value ^ r) & 0x10) != 0;

        SetResultFlags(r);

        return WriteOperand(bus, rm, r);
    }

    case 4:
    {
        // MUL: EDX:EAX = EAX * r/m (беззнаковое)
        unsigned long long p = (unsigned long long)eax * value;

        unsigned int hi = (unsigned int)(p >> 32);

        WriteX86Register(X86Eax, (unsigned int)p);
        WriteX86Register(X86Edx, hi);

        CarryFlag = hi != 0;
        OverflowFlag = hi != 0;

        return ExecResult::Running;
    }

    case 5:
    {
        // IMUL (один операнд): EDX:EAX = EAX * r/m (знаковое)
        long long p = (long long)(int)eax * (long long)(int)value;

        unsigned int lo = (unsigned int)p;

        WriteX86Register(X86Eax, lo);
        WriteX86Register(X86Edx, (unsigned int)((unsigned long long)p >> 32));

        CarryFlag = p != (long long)(int)lo;
        OverflowFlag = CarryFlag;

        return ExecResult::Running;
    }

    case 6:
    {
        // DIV: EDX:EAX / r/m; частное не помещается в 32 бита или делитель 0 — ошибка
        if (value == 0)
        {
            return ExecResult::DivideError;
        }

        unsigned long long dividend = ((unsigned long long)edx << 32) | eax;

        unsigned long long q = dividend / value;

        if (q > 0xFFFFFFFFull)
        {
            return ExecResult::DivideError;
        }

        WriteX86Register(X86Eax, (unsigned int)q);
        WriteX86Register(X86Edx, (unsigned int)(dividend % value));

        return ExecResult::Running;
    }

    case 7:
    {
        // IDIV: знаковое деление с той же проверкой переполнения
        int divisor = (int)value;

        if (divisor == 0)
        {
            return ExecResult::DivideError;
        }

        long long dividend = (long long)(((unsigned long long)edx << 32) | eax);

        if (divisor == -1 && dividend == std::numeric_limits<long long>::min())
        {
            return ExecResult::DivideError;
        }

        long long q = dividend / divisor;

        if (q < (long long)std::numeric_limits<int>::min() ||
            q > (long long)std::numeric_limits<int>::max())
        {
            return ExecResult::DivideError;
        }

        WriteX86Register(X86Eax, (unsigned int)q);
        WriteX86Register(X86Edx, (unsigned int)(dividend % divisor));

        return ExecResult::Running;
    }

    }

    return ExecResult::IllegalOpcode;
}



// FF /0 INC, /1 DEC, /2 CALL r/m, /4 JMP r/m, /6 PUSH r/m
ExecResult CPU::ExecGroupFF(Bus& bus)
{
    X86Operand rm;

    unsigned char digit = 0;

    ExecResult result = ReadModRM(bus, rm, digit);

    if (result != ExecResult::Running)
    {
        return result;
    }

    unsigned int value = 0;

    result = ReadOperand(bus, rm, value);

    if (result != ExecResult::Running)
    {
        return result;
    }

    switch (digit)
    {

    case 0:
    case 1:
    {
        // INC / DEC r/m32: CF не меняется
        bool increment = digit == 0;

        unsigned int r = increment ? value + 1 : value - 1;

        OverflowFlag = increment
            ? value == 0x7FFFFFFFu
            : value == SignBit;

        AuxFlag = ((value ^ 1u ^ r) & 0x10) != 0;

        SetResultFlags(r);

        return WriteOperand(bus, rm, r);
    }

    case 2:
    {
        // CALL r/m32: адрес следующей инструкции — на стек
        if (!MemoryMap::CodeInRange(value))
        {
            return ExecResult::InvalidCall;
        }

        result = PushX86(bus, PC);

        if (result != ExecResult::Running)
        {
            return result;
        }

        PC = value;

        return ExecResult::Running;
    }

    case 4:
        // JMP r/m32
        if (!MemoryMap::CodeInRange(value))
        {
            return ExecResult::OutOfRange;
        }

        PC = value;

        return ExecResult::Running;

    case 6:
        return PushX86(bus, value);

    }

    return ExecResult::IllegalOpcode;
}



// IMUL r32, r/m32 (0F AF); IMUL r32, r/m32, imm32 (69); IMUL r32, r/m32, imm8 (6B)
ExecResult CPU::ExecImul(
    Bus& bus,
    unsigned char opcode
)
{
    X86Operand rm;

    unsigned char regField = 0;

    ExecResult result = ReadModRM(bus, rm, regField);

    if (result != ExecResult::Running)
    {
        return result;
    }

    // множители: 0F AF — reg * r/m; 69/6B — r/m * imm
    unsigned int a = 0;
    unsigned int b = 0;

    if (opcode == 0xAF)
    {
        a = ReadX86Register(regField);

        result = ReadOperand(bus, rm, b);

        if (result != ExecResult::Running)
        {
            return result;
        }
    }
    else
    {
        if (opcode == 0x69)
        {
            if (!FetchX86Dword(bus, b))
            {
                return ExecResult::OutOfRange;
            }
        }
        else
        {
            unsigned char imm = 0;

            if (!FetchX86Byte(bus, imm))
            {
                return ExecResult::OutOfRange;
            }

            b = (unsigned int)(int)(signed char)imm;
        }

        result = ReadOperand(bus, rm, a);

        if (result != ExecResult::Running)
        {
            return result;
        }
    }

    long long p = (long long)(int)a * (long long)(int)b;

    unsigned int low = (unsigned int)p;

    // CF и OF: результат не помещается в знаковые 32 бита
    CarryFlag = p != (long long)(int)low;
    OverflowFlag = CarryFlag;

    ZeroFlag = low == 0;
    SignFlag = (low & SignBit) != 0;

    WriteX86Register(regField, low);

    return ExecResult::Running;
}



// MOVZX r32, r/m8 (0F B6), r/m16 (0F B7); MOVSX (0F BE, 0F BF)
ExecResult CPU::ExecMovExt(
    Bus& bus,
    unsigned char opcode
)
{
    X86Operand rm;

    unsigned char regField = 0;

    ExecResult result = ReadModRM(bus, rm, regField);

    if (result != ExecResult::Running)
    {
        return result;
    }

    unsigned char size = (opcode == 0xB6 || opcode == 0xBE) ? 1 : 2;

    unsigned int value = 0;

    result = ReadOperandSized(bus, rm, size, value);

    if (result != ExecResult::Running)
    {
        return result;
    }

    bool sign = opcode == 0xBE || opcode == 0xBF;

    if (sign)
    {
        value = size == 1
            ? (unsigned int)(int)(signed char)value
            : (unsigned int)(int)(short)value;
    }

    WriteX86Register(regField, value);

    return ExecResult::Running;
}



// CMOVcc r32, r/m32 (0F 40+cc): копирует, если условие выполнено
ExecResult CPU::ExecCmov(
    Bus& bus,
    unsigned char condition
)
{
    X86Operand rm;

    unsigned char regField = 0;

    ExecResult result = ReadModRM(bus, rm, regField);

    if (result != ExecResult::Running)
    {
        return result;
    }

    unsigned int value = 0;

    result = ReadOperand(bus, rm, value);

    if (result != ExecResult::Running)
    {
        return result;
    }

    if (ConditionX86(condition))
    {
        WriteX86Register(regField, value);
    }

    return ExecResult::Running;
}



// LEAVE: ESP = EBP; EBP = pop()
ExecResult CPU::ExecLeave(Bus& bus)
{
    WriteX86Register(X86Esp, ReadX86Register(X86Ebp));

    unsigned int value = 0;

    ExecResult result = PopX86(bus, value);

    if (result != ExecResult::Running)
    {
        return result;
    }

    WriteX86Register(X86Ebp, value);

    return ExecResult::Running;
}



// Запись байта IA-32 в регистр (AL..BH) или в память. Размер 4 — обычная запись.
void CPU::WriteX86Byte(
    unsigned char index,
    unsigned int value
)
{
    unsigned int byte = value & 0xFF;

    if (index < 4)
    {
        unsigned int full = ReadX86Register(index);

        WriteX86Register(index, (full & 0xFFFFFF00u) | byte);
    }
    else
    {
        unsigned char base = (unsigned char)(index - 4);

        unsigned int full = ReadX86Register(base);

        WriteX86Register(base, (full & 0xFFFF00FFu) | (byte << 8));
    }
}



// Запись операнда размером 1 байт (регистр или память) или 4 байта
ExecResult CPU::WriteOperandSized(
    Bus& bus,
    const X86Operand& operand,
    unsigned char size,
    unsigned int value
)
{
    if (size == 4)
    {
        return WriteOperand(bus, operand, value);
    }

    if (operand.isRegister)
    {
        WriteX86Byte(operand.reg, value);

        return ExecResult::Running;
    }

    if (!MemoryMap::DataInRange(operand.address, size))
    {
        return ExecResult::MemoryFault;
    }

    for (unsigned char i = 0; i < size; i++)
    {
        bus.Write((int)(operand.address + i), (unsigned char)(value >> (8 * i)));
    }

    return ExecResult::Running;
}



// MOV r/m8, r8 (88); MOV r8, r/m8 (8A); MOV r/m8, imm8 (C6 /0)
ExecResult CPU::ExecMovByte(
    Bus& bus,
    unsigned char opcode
)
{
    X86Operand rm;

    unsigned char regField = 0;

    ExecResult result = ReadModRM(bus, rm, regField);

    if (result != ExecResult::Running)
    {
        return result;
    }

    if (opcode == 0xC6)
    {
        if (regField != 0)
        {
            return ExecResult::IllegalOpcode;
        }

        unsigned char imm = 0;

        if (!FetchX86Byte(bus, imm))
        {
            return ExecResult::OutOfRange;
        }

        return WriteOperandSized(bus, rm, 1, imm);
    }

    if (opcode == 0x88)
    {
        return WriteOperandSized(bus, rm, 1, ReadX86Byte(regField));
    }

    unsigned int value = 0;

    result = ReadOperandSized(bus, rm, 1, value);

    if (result != ExecResult::Running)
    {
        return result;
    }

    WriteX86Byte(regField, value);

    return ExecResult::Running;
}



// SETcc r/m8 (0F 90+cc): байт 1, если условие выполнено, иначе 0
ExecResult CPU::ExecSetcc(
    Bus& bus,
    unsigned char condition
)
{
    X86Operand rm;

    unsigned char regField = 0;

    ExecResult result = ReadModRM(bus, rm, regField);

    if (result != ExecResult::Running)
    {
        return result;
    }

    return WriteOperandSized(bus, rm, 1, ConditionX86(condition) ? 1 : 0);
}



// XCHG r/m32, r32 (87); XCHG EAX, r32 (91..97). Сначала пишется память, потом регистр,
// чтобы при ошибке доступа регистр не менялся.
ExecResult CPU::ExecXchg(
    Bus& bus,
    unsigned char opcode
)
{
    if (opcode != 0x87)
    {
        unsigned char index = (unsigned char)(opcode & 7);

        unsigned int eax = ReadX86Register(X86Eax);

        WriteX86Register(X86Eax, ReadX86Register(index));
        WriteX86Register(index, eax);

        return ExecResult::Running;
    }

    X86Operand rm;

    unsigned char regField = 0;

    ExecResult result = ReadModRM(bus, rm, regField);

    if (result != ExecResult::Running)
    {
        return result;
    }

    unsigned int rmValue = 0;

    result = ReadOperand(bus, rm, rmValue);

    if (result != ExecResult::Running)
    {
        return result;
    }

    unsigned int regValue = ReadX86Register(regField);

    result = WriteOperand(bus, rm, regValue);

    if (result != ExecResult::Running)
    {
        return result;
    }

    WriteX86Register(regField, rmValue);

    return ExecResult::Running;
}



// LOOP rel8 (E2): ECX--, прыжок если ECX != 0; JECXZ rel8 (E3): прыжок если ECX == 0.
// Флаги не меняются.
ExecResult CPU::ExecLoop(
    Bus& bus,
    unsigned char opcode
)
{
    unsigned char d = 0;

    if (!FetchX86Byte(bus, d))
    {
        return ExecResult::OutOfRange;
    }

    if (opcode == 0xE2)
    {
        unsigned int ecx = ReadX86Register(X86Ecx) - 1;

        WriteX86Register(X86Ecx, ecx);

        if (ecx == 0)
        {
            return ExecResult::Running;
        }
    }
    else if (ReadX86Register(X86Ecx) != 0)
    {
        return ExecResult::Running;
    }

    return TakeRelative((signed char)d);
}



// PUSHF (9C) и POPF (9D): 32-битное слово флагов в стандартной раскладке IA-32
unsigned int CPU::PackFlags() const
{
    unsigned int word = 0x0002;     // бит 1 всегда установлен

    if (CarryFlag) word |= 0x0001;
    if (ParityFlag) word |= 0x0004;
    if (AuxFlag) word |= 0x0010;
    if (ZeroFlag) word |= 0x0040;
    if (SignFlag) word |= 0x0080;
    if (DirectionFlag) word |= 0x0400;
    if (OverflowFlag) word |= 0x0800;

    return word;
}



void CPU::UnpackFlags(
    unsigned int word
)
{
    CarryFlag = (word & 0x0001) != 0;
    ParityFlag = (word & 0x0004) != 0;
    AuxFlag = (word & 0x0010) != 0;
    ZeroFlag = (word & 0x0040) != 0;
    SignFlag = (word & 0x0080) != 0;
    DirectionFlag = (word & 0x0400) != 0;
    OverflowFlag = (word & 0x0800) != 0;
}



ExecResult CPU::ExecPushPopFlags(
    Bus& bus,
    unsigned char opcode
)
{
    if (opcode == 0x9C)
    {
        return PushX86(bus, PackFlags());
    }

    unsigned int value = 0;

    ExecResult result = PopX86(bus, value);

    if (result != ExecResult::Running)
    {
        return result;
    }

    UnpackFlags(value);

    return ExecResult::Running;
}



// IN EAX, imm8 (E5); OUT imm8, EAX (E7); IN EAX, DX (ED); OUT DX, EAX (EF)
ExecResult CPU::ExecPortIo(
    Bus& bus,
    unsigned char opcode
)
{
    switch (opcode)
    {

    case 0xE5:
    case 0xE7:
    {
        unsigned char port = 0;

        if (!FetchX86Byte(bus, port))
        {
            return ExecResult::OutOfRange;
        }

        if (opcode == 0xE5)
        {
            WriteX86Register(X86Eax, bus.IoRead(port));
        }
        else
        {
            bus.IoWrite(port, ReadX86Register(X86Eax));
        }

        return ExecResult::Running;
    }

    case 0xED:
        WriteX86Register(X86Eax, bus.IoRead((unsigned short)ReadX86Register(X86Edx)));
        return ExecResult::Running;

    case 0xEF:
        bus.IoWrite((unsigned short)ReadX86Register(X86Edx), ReadX86Register(X86Eax));
        return ExecResult::Running;

    }

    return ExecResult::IllegalOpcode;
}
