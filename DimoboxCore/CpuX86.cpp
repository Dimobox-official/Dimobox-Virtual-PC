#include "CPU.h"
#include "Bus.h"
#include "MemoryMap.h"


// Версия DEXE 2: подмножество IA-32 (x86) с 32-битными операндами.
//
// Кодировка совпадает с реальной IA-32, поэтому байты можно сверить с
// документацией Intel. Поддерживается:
//   MOV r32,imm32 (B8+r), MOV r/m32,r32 (89), MOV r32,r/m32 (8B), MOV r/m32,imm32 (C7 /0), LEA (8D)
//   ADD, OR, AND, SUB, XOR, CMP r/m,r и r,r/m (01, 09, 21, 29, 31, 39; 03, 0B, 23, 2B, 33, 3B)
//   ADD, OR, AND, SUB, XOR, CMP EAX,imm32 (05, 0D, 25, 2D, 35, 3D)
//   группы 81 и 83 (imm32 и imm8 со знаком), TEST r/m,r (85)
//   INC/DEC r32 (40+r, 48+r), PUSH/POP r32 (50+r, 58+r), PUSH imm32/imm8 (68, 6A)
//   JMP rel8/rel32 (EB, E9), Jcc rel8 (70..7F) и rel32 (0F 80..8F), CALL rel32 (E8), RET (C3)
//   NOP (90), HLT (F4): завершение программы с кодом EAX
//   INT n (CD): 10h при AH=0Eh выводит AL (как BIOS teletype); 20h завершает с кодом EAX
//
// Также: ADC/SBB (все группы ALU), флаги PF и AF, ROL/ROR/RCL/RCR (D0..D3, C0/C1),
//   MOV r/m8 (88, 8A, C6), MOV r8,imm8 (B0..B7), SETcc (0F 90..9F), XCHG (87, 91..97),
//   CWDE (98), CDQ (99), PUSHF/POPF (9C, 9D), LOOP/JECXZ (E2, E3), CMC/CLC/STC (F5, F8, F9)
//   8-битная ALU 00/02/04/80/84/A8, строковые MOVS/CMPS/STOS/LODS/SCAS (A4..AF) с REP (F3) и REPNE (F2),
//   CLD/STD (FC, FD), TEST EAX,imm32 (A9)
//   0F: BT/BTS/BTR/BTC (A3, AB, B3, BB, BA), BSF/BSR (BC, BD), BSWAP (C8..CF),
//   CMPXCHG (B1), XADD (C1), CPUID (A2), RDTSC (31) — см. CpuX86Ext.cpp
//
// Не поддерживаются: префиксы 66/67 и сегментные, сегменты, paging, TF и IF,
// x87/SSE. Неизвестный опкод останавливает программу
// (IllegalOpcode), как и в наборе Dimobox.
//
// Регистры: номера IA-32 (EAX=0, ECX=1, EDX=2, EBX=3, ESP=4, EBP=5, ESI=6, EDI=7).
// ESP — это SP. PC — это EIP. Адреса абсолютные в RAM и ограничены областью
// данных — расширенная RAM 512 МБ (DataInRange), код — X86CodeStart..X86CodeEnd и BIOS (CodeInRange).


namespace
{
    // номера регистров IA-32
    enum X86Reg : unsigned char
    {
        X86Eax,
        X86Ecx,
        X86Edx,
        X86Ebx,
        X86Esp,
        X86Ebp,
        X86Esi,
        X86Edi
    };

    // группы ALU: поле reg ModRM и биты 3..5 опкода
    enum X86Alu : unsigned char
    {
        AluAdd = 0,
        AluOr = 1,
        AluAdc = 2,
        AluSbb = 3,
        AluAnd = 4,
        AluSub = 5,
        AluXor = 6,
        AluCmp = 7
    };

    const unsigned int SignBit = 0x80000000u;

}



// Регистр по номеру IA-32; ESP читается из SP
unsigned int CPU::ReadX86Register(unsigned char index)
{
    switch (index)
    {
    case X86Eax: return (unsigned int)EAX;
    case X86Ecx: return (unsigned int)ECX;
    case X86Edx: return (unsigned int)EDX;
    case X86Ebx: return (unsigned int)EBX;
    case X86Esp: return SP;
    case X86Ebp: return (unsigned int)EBP;
    case X86Esi: return (unsigned int)ESI;
    case X86Edi: return (unsigned int)EDI;
    }

    return 0;
}



void CPU::WriteX86Register(
    unsigned char index,
    unsigned int value
)
{
    switch (index)
    {
    case X86Eax: EAX = (int)value; break;
    case X86Ecx: ECX = (int)value; break;
    case X86Edx: EDX = (int)value; break;
    case X86Ebx: EBX = (int)value; break;
    case X86Esp: SP = value; break;
    case X86Ebp: EBP = (int)value; break;
    case X86Esi: ESI = (int)value; break;
    case X86Edi: EDI = (int)value; break;
    }
}



// imm32, little-endian
bool CPU::FetchX86Byte(
    Bus& bus,
    unsigned char& out
)
{
    if (!MemoryMap::CodeInRange(PC))
    {
        return false;
    }

    out = bus.Read((int)PC);

    PC++;

    return true;
}



bool CPU::FetchX86Dword(
    Bus& bus,
    unsigned int& out
)
{
    out = 0;

    for (int i = 0; i < 4; i++)
    {
        unsigned char b = 0;

        if (!FetchX86Byte(bus, b))
        {
            return false;
        }

        out |= (unsigned int)b << (8 * i);
    }

    return true;
}



// ZF, SF и PF по результату. PF — чётность числа единичных бит младшего байта.
// AF здесь не трогается: его выставляет арифметика, логика его обнуляет.
void CPU::SetResultFlags(unsigned int result)
{
    ZeroFlag = result == 0;
    SignFlag = (result & SignBit) != 0;

    // свёртка XOR: бит 0 получает чётность всех восьми бит
    unsigned int low = result & 0xFF;

    low ^= low >> 4;
    low ^= low >> 2;
    low ^= low >> 1;

    ParityFlag = (low & 1) == 0;
}



// Арифметика и логика IA-32 с флагами. Для AluCmp результат не записывается,
// поэтому вызывающий код сам решает, писать ли его. ADC и SBB учитывают CF на входе.
unsigned int CPU::ComputeX86(
    unsigned char digit,
    unsigned int a,
    unsigned int b
)
{
    unsigned int r = 0;

    unsigned int carryIn = CarryFlag ? 1 : 0;

    switch (digit)
    {

    case AluAdd:
        r = a + b;
        CarryFlag = r < a;
        OverflowFlag = ((a ^ r) & (b ^ r) & SignBit) != 0;
        AuxFlag = ((a ^ b ^ r) & 0x10) != 0;
        break;

    case AluAdc:
    {
        // перенос берём из 64-битной суммы: 0xFFFFFFFF + 1 + CF даёт перенос
        unsigned long long wide = (unsigned long long)a + b + carryIn;

        r = (unsigned int)wide;
        CarryFlag = (wide >> 32) != 0;
        OverflowFlag = ((a ^ r) & (b ^ r) & SignBit) != 0;
        AuxFlag = ((a ^ b ^ r) & 0x10) != 0;
        break;
    }

    case AluSub:
    case AluCmp:
        r = a - b;
        CarryFlag = a < b;
        OverflowFlag = ((a ^ b) & (a ^ r) & SignBit) != 0;
        AuxFlag = ((a ^ b ^ r) & 0x10) != 0;
        break;

    case AluSbb:
    {
        // заём: b + CF больше a
        unsigned long long subtrahend = (unsigned long long)b + carryIn;

        r = a - b - carryIn;
        CarryFlag = (unsigned long long)a < subtrahend;
        OverflowFlag = ((a ^ b) & (a ^ r) & SignBit) != 0;
        AuxFlag = ((a ^ b ^ r) & 0x10) != 0;
        break;
    }

    case AluOr:
        r = a | b;
        CarryFlag = false;
        OverflowFlag = false;
        AuxFlag = false;
        break;

    case AluAnd:
        r = a & b;
        CarryFlag = false;
        OverflowFlag = false;
        AuxFlag = false;
        break;

    case AluXor:
        r = a ^ b;
        CarryFlag = false;
        OverflowFlag = false;
        AuxFlag = false;
        break;

    default:
        break;
    }

    SetResultFlags(r);

    return r;
}



// Условие Jcc по младшим 4 битам опкода
bool CPU::ConditionX86(unsigned char condition)
{
    bool result = false;

    switch (condition >> 1)
    {
    case 0: result = OverflowFlag; break;                        // O / NO
    case 1: result = CarryFlag; break;                           // B / AE
    case 2: result = ZeroFlag; break;                            // E / NE
    case 3: result = CarryFlag || ZeroFlag; break;               // BE / A
    case 4: result = SignFlag; break;                            // S / NS
    case 5: result = ParityFlag; break;                          // P / NP
    case 6: result = SignFlag != OverflowFlag; break;            // L / GE
    case 7: result = ZeroFlag || (SignFlag != OverflowFlag); break; // LE / G
    }

    // нечётные условия — инверсия чётных
    return (condition & 1) ? !result : result;
}



// ModRM и SIB-less адрес. Возвращает регистр или адрес; смещение читается сразу.
ExecResult CPU::ReadModRM(
    Bus& bus,
    X86Operand& operand,
    unsigned char& regField
)
{
    unsigned char modrm = 0;

    if (!FetchX86Byte(bus, modrm))
    {
        return ExecResult::OutOfRange;
    }

    unsigned char mod = modrm >> 6;
    unsigned char rm = modrm & 7;

    regField = (modrm >> 3) & 7;

    operand = X86Operand{};

    if (mod == 3)
    {
        operand.isRegister = true;
        operand.reg = rm;

        return ExecResult::Running;
    }

    unsigned int address = 0;

    // нет базы: [disp32] (mod 00, rm 101 без SIB) или SIB с базой 101 при mod 00
    bool hasBase = true;

    if (rm == X86Esp)
    {
        // SIB: масштаб (2 бита), индекс (100 — индекса нет), база
        unsigned char sib = 0;

        if (!FetchX86Byte(bus, sib))
        {
            return ExecResult::OutOfRange;
        }

        unsigned char scale = sib >> 6;
        unsigned char index = (sib >> 3) & 7;
        unsigned char base = sib & 7;

        if (index != X86Esp)
        {
            address += ReadX86Register(index) << scale;
        }

        if (base == X86Ebp && mod == 0)
        {
            hasBase = false;
        }
        else
        {
            address += ReadX86Register(base);
        }
    }
    else if (mod == 0 && rm == X86Ebp)
    {
        hasBase = false;
    }
    else
    {
        address = ReadX86Register(rm);
    }

    if (mod == 1)
    {
        unsigned char disp = 0;

        if (!FetchX86Byte(bus, disp))
        {
            return ExecResult::OutOfRange;
        }

        address += (unsigned int)(int)(signed char)disp;
    }
    else if (mod == 2 || (mod == 0 && !hasBase))
    {
        unsigned int disp = 0;

        if (!FetchX86Dword(bus, disp))
        {
            return ExecResult::OutOfRange;
        }

        address += disp;
    }

    operand.address = address;

    return ExecResult::Running;
}



ExecResult CPU::ReadOperand(
    Bus& bus,
    const X86Operand& operand,
    unsigned int& out
)
{
    if (operand.isRegister)
    {
        out = ReadX86Register(operand.reg);

        return ExecResult::Running;
    }

    if (!MemoryMap::DataInRange(operand.address, 4))
    {
        return ExecResult::MemoryFault;
    }

    ReadWord(bus, operand.address, out);

    return ExecResult::Running;
}



ExecResult CPU::WriteOperand(
    Bus& bus,
    const X86Operand& operand,
    unsigned int value
)
{
    if (operand.isRegister)
    {
        WriteX86Register(operand.reg, value);

        return ExecResult::Running;
    }

    if (!MemoryMap::DataInRange(operand.address, 4))
    {
        return ExecResult::MemoryFault;
    }

    WriteWord(bus, operand.address, value);

    return ExecResult::Running;
}



// ALU r/m,r (destIsRm) или r,r/m; CMP только выставляет флаги
ExecResult CPU::ExecAluModRM(
    Bus& bus,
    unsigned char digit,
    bool destIsRm
)
{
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

    unsigned int value = destIsRm
        ? ComputeX86(digit, rmValue, regValue)
        : ComputeX86(digit, regValue, rmValue);

    if (digit == AluCmp)
    {
        return ExecResult::Running;
    }

    if (destIsRm)
    {
        return WriteOperand(bus, rm, value);
    }

    WriteX86Register(regField, value);

    return ExecResult::Running;
}



// Opcode 00..3F, формы: 1 (r/m,r), 3 (r,r/m), 5 (EAX,imm32). Все восемь групп ALU.
ExecResult CPU::ExecAluGroup(
    Bus& bus,
    unsigned char opcode
)
{
    unsigned char digit = (unsigned char)(opcode >> 3);

    switch (opcode & 7)
    {

    case 1:
        return ExecAluModRM(bus, digit, true);

    case 3:
        return ExecAluModRM(bus, digit, false);

    default:
    {
        unsigned int imm = 0;

        if (!FetchX86Dword(bus, imm))
        {
            return ExecResult::OutOfRange;
        }

        unsigned int value = ComputeX86(
            digit,
            ReadX86Register(X86Eax),
            imm
        );

        if (digit != AluCmp)
        {
            WriteX86Register(X86Eax, value);
        }

        return ExecResult::Running;
    }

    }
}



// Группы 81 (imm32) и 83 (imm8 со знаком): все восемь операций ALU r/m32
ExecResult CPU::ExecImmGroup(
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

    unsigned int imm = 0;

    if (opcode == 0x81)
    {
        if (!FetchX86Dword(bus, imm))
        {
            return ExecResult::OutOfRange;
        }
    }
    else
    {
        unsigned char b = 0;

        if (!FetchX86Byte(bus, b))
        {
            return ExecResult::OutOfRange;
        }

        imm = (unsigned int)(int)(signed char)b;
    }

    unsigned int current = 0;

    result = ReadOperand(bus, rm, current);

    if (result != ExecResult::Running)
    {
        return result;
    }

    unsigned int value = ComputeX86(digit, current, imm);

    if (digit == AluCmp)
    {
        return ExecResult::Running;
    }

    return WriteOperand(bus, rm, value);
}



// INC / DEC r32: CF не меняет
ExecResult CPU::ExecIncDec(
    unsigned char index,
    bool increment
)
{
    unsigned int a = ReadX86Register(index);

    unsigned int r = increment ? a + 1 : a - 1;

    OverflowFlag = increment
        ? (a == 0x7FFFFFFFu)
        : (a == SignBit);

    AuxFlag = ((a ^ 1u ^ r) & 0x10) != 0;

    SetResultFlags(r);

    WriteX86Register(index, r);

    return ExecResult::Running;
}



// Переход относительно адреса следующей инструкции; цель должна быть в области программы
ExecResult CPU::TakeRelative(int displacement)
{
    unsigned int target = PC + (unsigned int)displacement;

    if (!MemoryMap::CodeInRange(target))
    {
        return ExecResult::OutOfRange;
    }

    PC = target;

    return ExecResult::Running;
}



// Jcc rel8 (70..7F) и rel32 (0F 80..8F). Смещение читается всегда, даже если прыжка нет.
ExecResult CPU::ExecJcc(
    Bus& bus,
    unsigned char condition,
    bool nearForm
)
{
    int displacement = 0;

    if (nearForm)
    {
        unsigned int d = 0;

        if (!FetchX86Dword(bus, d))
        {
            return ExecResult::OutOfRange;
        }

        displacement = (int)d;
    }
    else
    {
        unsigned char d = 0;

        if (!FetchX86Byte(bus, d))
        {
            return ExecResult::OutOfRange;
        }

        displacement = (signed char)d;
    }

    if (!ConditionX86(condition))
    {
        return ExecResult::Running;
    }

    return TakeRelative(displacement);
}



// PUSH r32 / PUSH imm: проверка до изменения SP и границ RAM
ExecResult CPU::PushX86(
    Bus& bus,
    unsigned int value
)
{
    if (SP < (unsigned int)MemoryMap::X86StackStart + 4)
    {
        return ExecResult::StackOverflow;
    }

    if (!MemoryMap::DataInRange(SP - 4, 4))
    {
        return ExecResult::MemoryFault;
    }

    SP -= 4;

    WriteWord(bus, SP, value);

    return ExecResult::Running;
}



// POP: читает слово и поднимает SP; пустой стек и адрес вне области — ошибки
ExecResult CPU::PopX86(
    Bus& bus,
    unsigned int& out
)
{
    if (SP >= (unsigned int)MemoryMap::X86StackEnd)
    {
        return ExecResult::StackUnderflow;
    }

    if (!MemoryMap::DataInRange(SP, 4))
    {
        return ExecResult::MemoryFault;
    }

    ReadWord(bus, SP, out);

    SP += 4;

    return ExecResult::Running;
}



// INT n: подмножество прерываний ОС для программ версии 2
ExecResult CPU::ExecInt(
    Bus& bus,
    unsigned char vector,
    int& exitCode
)
{
    switch (vector)
    {

    case 0x10:
    {
        // INT 10h, AH = 0Eh: вывести символ AL; EAX не меняется, как в BIOS
        unsigned int eax = ReadX86Register(X86Eax);

        if (((eax >> 8) & 0xFF) != 0x0E)
        {
            return ExecResult::BadSyscall;
        }

        bus.vga.Write(0, (unsigned char)(eax & 0xFF));

        return ExecResult::Running;
    }

    case 0x20:
        exitCode = EAX;

        return ExecResult::Exited;

    }

    return ExecResult::BadSyscall;
}



// Одна инструкция IA-32. PC уже указывает на следующую инструкцию.
ExecResult CPU::StepX86(
    Bus& bus,
    int& exitCode
)
{
    TimeStampCounter++;

    unsigned char op = 0;

    if (!FetchX86Byte(bus, op))
    {
        return ExecResult::OutOfRange;
    }


    // префикс REP: F3 (REP / REPE), F2 (REPNE); действует только на строковые операции
    unsigned char rep = 0;

    if (op == 0xF2 || op == 0xF3)
    {
        rep = op;

        if (!FetchX86Byte(bus, op))
        {
            return ExecResult::OutOfRange;
        }
    }

    bool stringOp = (op >= 0xA4 && op <= 0xA7) || (op >= 0xAA && op <= 0xAF);

    if (stringOp)
    {
        return ExecStringOp(bus, op, rep);
    }

    if (rep != 0)
    {
        return ExecResult::IllegalOpcode;
    }


    // ---- диапазоны опкодов ----

    // ALU: 00..3F, формы 1, 3 и 5 (остальные формы — байты и префиксы)
    if (op < 0x40 && ((op & 7) == 1 || (op & 7) == 3 || (op & 7) == 5))
    {
        return ExecAluGroup(bus, op);
    }

    // ALU на байтах: формы 0, 2 и 4 (00, 02, 04 и т.д.)
    if (op < 0x40 && ((op & 7) == 0 || (op & 7) == 2 || (op & 7) == 4))
    {
        return ExecAluByte(bus, op);
    }

    if (op >= 0x40 && op <= 0x4F)
    {
        return ExecIncDec((unsigned char)(op & 7), op < 0x48);
    }

    if (op >= 0x50 && op <= 0x57)
    {
        return PushX86(bus, ReadX86Register((unsigned char)(op & 7)));
    }

    if (op >= 0x58 && op <= 0x5F)
    {
        unsigned int value = 0;

        ExecResult result = PopX86(bus, value);

        if (result != ExecResult::Running)
        {
            return result;
        }

        WriteX86Register((unsigned char)(op & 7), value);

        return ExecResult::Running;
    }

    if (op >= 0x70 && op <= 0x7F)
    {
        return ExecJcc(bus, (unsigned char)(op & 0x0F), false);
    }

    if (op >= 0x91 && op <= 0x97)
    {
        // XCHG EAX, r32
        return ExecXchg(bus, op);
    }

    if (op >= 0xB0 && op <= 0xB7)
    {
        // MOV r8, imm8: AL, CL, DL, BL, AH, CH, DH, BH
        unsigned char imm = 0;

        if (!FetchX86Byte(bus, imm))
        {
            return ExecResult::OutOfRange;
        }

        WriteX86Byte((unsigned char)(op & 7), imm);

        return ExecResult::Running;
    }

    if (op >= 0xB8 && op <= 0xBF)
    {
        unsigned int imm = 0;

        if (!FetchX86Dword(bus, imm))
        {
            return ExecResult::OutOfRange;
        }

        WriteX86Register((unsigned char)(op & 7), imm);

        return ExecResult::Running;
    }


    // ---- отдельные опкоды ----

    switch (op)
    {

    case 0x0F:
    {
        unsigned char second = 0;

        if (!FetchX86Byte(bus, second))
        {
            return ExecResult::OutOfRange;
        }

        if (second >= 0x80 && second <= 0x8F)
        {
            return ExecJcc(bus, (unsigned char)(second & 0x0F), true);
        }

        if (second >= 0x90 && second <= 0x9F)
        {
            return ExecSetcc(bus, (unsigned char)(second & 0x0F));
        }

        if (second >= 0x40 && second <= 0x4F)
        {
            return ExecCmov(bus, (unsigned char)(second & 0x0F));
        }

        if (second == 0xAF)
        {
            return ExecImul(bus, second);
        }

        if (second == 0xA3 || second == 0xAB || second == 0xB3 || second == 0xBB ||
            second == 0xBA || second == 0xBC || second == 0xBD || second == 0xB1 ||
            second == 0xC1 || (second >= 0xC8 && second <= 0xCF))
        {
            return ExecBitOp(bus, second);
        }

        if (second == 0xA4 || second == 0xA5 || second == 0xAC || second == 0xAD)
        {
            return ExecDoubleShift(bus, second);
        }

        if (second == 0xA2 || second == 0x31)
        {
            return ExecSystemOp(bus, second);
        }

        if (second == 0xB6 || second == 0xB7 ||
            second == 0xBE || second == 0xBF)
        {
            return ExecMovExt(bus, second);
        }

        return ExecResult::IllegalOpcode;
    }


    case 0x80:
    case 0x84:
    case 0xA8:
        return ExecAluByte(bus, op);


    case 0xA9:
    {
        // TEST EAX, imm32
        unsigned int imm = 0;

        if (!FetchX86Dword(bus, imm))
        {
            return ExecResult::OutOfRange;
        }

        ComputeX86(AluAnd, ReadX86Register(X86Eax), imm);

        return ExecResult::Running;
    }


    case 0xFC:
        DirectionFlag = false;
        return ExecResult::Running;


    case 0xFD:
        DirectionFlag = true;
        return ExecResult::Running;


    case 0xC0:
    case 0xD0:
    case 0xD2:
        return ExecShiftByteGroup(bus, op);


    case 0xF6:
        return ExecGroupF6(bus);


    case 0xFE:
        return ExecGroupFE(bus);


    case 0xA0:
    case 0xA1:
    case 0xA2:
    case 0xA3:
        return ExecMoffs(bus, op);


    case 0x60:
    case 0x61:
        return ExecPushAllPopAll(bus, op);


    case 0x9E:
    case 0x9F:
        return ExecLahfSahf(bus, op);


    case 0xD7:
        return ExecXlat(bus);


    case 0x87:
        return ExecXchg(bus, op);


    case 0x88:
    case 0x8A:
    case 0xC6:
        return ExecMovByte(bus, op);


    case 0x98:
        // CWDE: EAX = знаковое расширение AX
        WriteX86Register(X86Eax, (unsigned int)(int)(short)(ReadX86Register(X86Eax) & 0xFFFF));
        return ExecResult::Running;


    case 0x99:
        // CDQ: EDX = знак EAX (0 или -1)
        WriteX86Register(X86Edx, (ReadX86Register(X86Eax) & SignBit) ? 0xFFFFFFFFu : 0u);
        return ExecResult::Running;


    case 0x9C:
    case 0x9D:
        return ExecPushPopFlags(bus, op);


    case 0xE2:
    case 0xE3:
        return ExecLoop(bus, op);


    case 0xF5:
        CarryFlag = !CarryFlag;
        return ExecResult::Running;


    case 0xF8:
        CarryFlag = false;
        return ExecResult::Running;


    case 0xF9:
        CarryFlag = true;
        return ExecResult::Running;


    case 0x68:
    {
        unsigned int imm = 0;

        if (!FetchX86Dword(bus, imm))
        {
            return ExecResult::OutOfRange;
        }

        return PushX86(bus, imm);
    }


    case 0x6A:
    {
        unsigned char b = 0;

        if (!FetchX86Byte(bus, b))
        {
            return ExecResult::OutOfRange;
        }

        return PushX86(bus, (unsigned int)(int)(signed char)b);
    }


    case 0x81:
    case 0x83:
        return ExecImmGroup(bus, op);


    case 0x85:
    {
        // TEST r/m,r: только флаги, как AND без записи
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

        ComputeX86(AluAnd, value, ReadX86Register(regField));

        return ExecResult::Running;
    }


    case 0x89:
    {
        X86Operand rm;

        unsigned char regField = 0;

        ExecResult result = ReadModRM(bus, rm, regField);

        if (result != ExecResult::Running)
        {
            return result;
        }

        return WriteOperand(bus, rm, ReadX86Register(regField));
    }


    case 0x8B:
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

        WriteX86Register(regField, value);

        return ExecResult::Running;
    }


    case 0x8D:
    {
        // LEA: только адрес, RAM не читается
        X86Operand rm;

        unsigned char regField = 0;

        ExecResult result = ReadModRM(bus, rm, regField);

        if (result != ExecResult::Running)
        {
            return result;
        }

        if (rm.isRegister)
        {
            return ExecResult::IllegalOpcode;
        }

        WriteX86Register(regField, rm.address);

        return ExecResult::Running;
    }


    case 0x69:
    case 0x6B:
        return ExecImul(bus, op);


    case 0xC1:
    case 0xD1:
    case 0xD3:
        return ExecShiftGroup(bus, op);


    case 0xC9:
        return ExecLeave(bus);


    case 0xE5:
    case 0xE7:
    case 0xED:
    case 0xEF:
        return ExecPortIo(bus, op);


    case 0xF7:
        return ExecGroupF7(bus);


    case 0xFF:
        return ExecGroupFF(bus);


    case 0x90:
        return ExecResult::Running;


    case 0xC3:
    {
        // RET: адрес со стека должен лежать в области программы
        unsigned int address = 0;

        ExecResult result = PopX86(bus, address);

        if (result != ExecResult::Running)
        {
            return result;
        }

        if (!MemoryMap::CodeInRange(address))
        {
            return ExecResult::InvalidReturn;
        }

        PC = address;

        return ExecResult::Running;
    }


    case 0xC7:
    {
        // MOV r/m32, imm32 (только /0)
        X86Operand rm;

        unsigned char regField = 0;

        ExecResult result = ReadModRM(bus, rm, regField);

        if (result != ExecResult::Running)
        {
            return result;
        }

        if (regField != 0)
        {
            return ExecResult::IllegalOpcode;
        }

        unsigned int imm = 0;

        if (!FetchX86Dword(bus, imm))
        {
            return ExecResult::OutOfRange;
        }

        return WriteOperand(bus, rm, imm);
    }


    case 0xCD:
    {
        unsigned char vector = 0;

        if (!FetchX86Byte(bus, vector))
        {
            return ExecResult::OutOfRange;
        }

        return ExecInt(bus, vector, exitCode);
    }


    case 0xE8:
    {
        // CALL rel32: адрес следующей инструкции — на стек
        unsigned int d = 0;

        if (!FetchX86Dword(bus, d))
        {
            return ExecResult::OutOfRange;
        }

        unsigned int target = PC + d;

        if (!MemoryMap::CodeInRange(target))
        {
            return ExecResult::InvalidCall;
        }

        ExecResult result = PushX86(bus, PC);

        if (result != ExecResult::Running)
        {
            return result;
        }

        PC = target;

        return ExecResult::Running;
    }


    case 0xE9:
    {
        unsigned int d = 0;

        if (!FetchX86Dword(bus, d))
        {
            return ExecResult::OutOfRange;
        }

        return TakeRelative((int)d);
    }


    case 0xEB:
    {
        unsigned char d = 0;

        if (!FetchX86Byte(bus, d))
        {
            return ExecResult::OutOfRange;
        }

        return TakeRelative((signed char)d);
    }


    case 0xF4:
        // HLT: в программах завершает выполнение с кодом EAX
        exitCode = EAX;

        return ExecResult::Exited;


    default:
        return ExecResult::IllegalOpcode;

    }
}
