#include "CPU.h"
#include "Bus.h"
#include "MemoryMap.h"


// Расширение IA-32 (версия DEXE 2), ближе к Pentium:
//   8-битная ALU (00, 02, 04, 80, 84, A8), строковые операции (A4..AF) с REP/REPE/REPNE и DF,
//   битовые операции (BT, BTS, BTR, BTC, BSF, BSR), BSWAP, CMPXCHG, XADD, CPUID и RDTSC.
// Декодер — в CpuX86.cpp; здесь — исполнение.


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
        X86Ebp,
        X86Esi,
        X86Edi
    };

    // группы ALU (поле reg ModRM и биты 3..5 опкода)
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

    const unsigned int Sign8 = 0x80;

    // процессор DEXE: CPUID отдаёт «DimoboxCPU», семейство 5 (как Pentium), модель 1, степпинг 3
    const unsigned int CpuidFamilyModel = 0x513;

    // EDX CPUID leaf 1: бит 4 — TSC (RDTSC), бит 15 — CMOV
    const unsigned int CpuidFeatures = (1u << 4) | (1u << 15);
}



// Байт чётности: PF = 1, если число единичных бит младшего байта чётно
static bool ParityOfLowByte(unsigned int value)
{
    unsigned int low = value & 0xFF;

    low ^= low >> 4;
    low ^= low >> 2;
    low ^= low >> 1;

    return (low & 1) == 0;
}



// Арифметика и логика над байтами; флаги ZF, SF, PF, CF, OF, AF по 8-битному результату
unsigned int CPU::ComputeX86Byte(
    unsigned char digit,
    unsigned int a,
    unsigned int b
)
{
    a &= 0xFF;
    b &= 0xFF;

    unsigned int carryIn = CarryFlag ? 1 : 0;

    unsigned int r = 0;

    switch (digit)
    {

    case AluAdd:
    {
        unsigned int wide = a + b;

        r = wide & 0xFF;
        CarryFlag = wide > 0xFF;
        OverflowFlag = ((a ^ r) & (b ^ r) & Sign8) != 0;
        AuxFlag = ((a ^ b ^ r) & 0x10) != 0;
        break;
    }

    case AluAdc:
    {
        unsigned int wide = a + b + carryIn;

        r = wide & 0xFF;
        CarryFlag = wide > 0xFF;
        OverflowFlag = ((a ^ r) & (b ^ r) & Sign8) != 0;
        AuxFlag = ((a ^ b ^ r) & 0x10) != 0;
        break;
    }

    case AluSub:
    case AluCmp:
        r = (a - b) & 0xFF;
        CarryFlag = a < b;
        OverflowFlag = ((a ^ b) & (a ^ r) & Sign8) != 0;
        AuxFlag = ((a ^ b ^ r) & 0x10) != 0;
        break;

    case AluSbb:
        r = (a - b - carryIn) & 0xFF;
        CarryFlag = a < b + carryIn;
        OverflowFlag = ((a ^ b) & (a ^ r) & Sign8) != 0;
        AuxFlag = ((a ^ b ^ r) & 0x10) != 0;
        break;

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

    }

    ZeroFlag = r == 0;
    SignFlag = (r & Sign8) != 0;
    ParityFlag = ParityOfLowByte(r);

    return r;
}



// 00/02/04 (формы байтов ALU), 80 /digit ib, 84 TEST r/m8,r8, A8 TEST AL,imm8
ExecResult CPU::ExecAluByte(
    Bus& bus,
    unsigned char opcode
)
{
    // TEST AL, imm8
    if (opcode == 0xA8)
    {
        unsigned char imm = 0;

        if (!FetchX86Byte(bus, imm))
        {
            return ExecResult::OutOfRange;
        }

        ComputeX86Byte(AluAnd, ReadX86Byte(X86Eax), imm);

        return ExecResult::Running;
    }

    // ALU AL, imm8 (форма 4 в 00..3F): digit — старшие биты опкода.
    // 84 и 80 тоже дают (opcode & 7) == 4 или 0, поэтому диапазон ограничен
    if (opcode < 0x40 && (opcode & 7) == 4)
    {
        unsigned char imm = 0;

        if (!FetchX86Byte(bus, imm))
        {
            return ExecResult::OutOfRange;
        }

        unsigned char digit = (unsigned char)(opcode >> 3);

        unsigned int r = ComputeX86Byte(digit, ReadX86Byte(X86Eax), imm);

        if (digit != AluCmp)
        {
            WriteX86Byte(X86Eax, r);
        }

        return ExecResult::Running;
    }

    X86Operand rm;

    unsigned char regField = 0;

    ExecResult result = ReadModRM(bus, rm, regField);

    if (result != ExecResult::Running)
    {
        return result;
    }

    // TEST r/m8, r8 (84): только флаги
    if (opcode == 0x84)
    {
        unsigned int value = 0;

        result = ReadOperandSized(bus, rm, 1, value);

        if (result != ExecResult::Running)
        {
            return result;
        }

        ComputeX86Byte(AluAnd, value, ReadX86Byte(regField));

        return ExecResult::Running;
    }

    // группа 80: r/m8, imm8; digit — поле reg
    if (opcode == 0x80)
    {
        unsigned char imm = 0;

        if (!FetchX86Byte(bus, imm))
        {
            return ExecResult::OutOfRange;
        }

        unsigned int value = 0;

        result = ReadOperandSized(bus, rm, 1, value);

        if (result != ExecResult::Running)
        {
            return result;
        }

        unsigned int r = ComputeX86Byte(regField, value, imm);

        if (regField != AluCmp)
        {
            return WriteOperandSized(bus, rm, 1, r);
        }

        return ExecResult::Running;
    }

    unsigned char digit = (unsigned char)(opcode >> 3);

    // форма 0: r/m8, r8
    if ((opcode & 7) == 0)
    {
        unsigned int value = 0;

        result = ReadOperandSized(bus, rm, 1, value);

        if (result != ExecResult::Running)
        {
            return result;
        }

        unsigned int r = ComputeX86Byte(digit, value, ReadX86Byte(regField));

        if (digit != AluCmp)
        {
            return WriteOperandSized(bus, rm, 1, r);
        }

        return ExecResult::Running;
    }

    // форма 2: r8, r/m8
    unsigned int value = 0;

    result = ReadOperandSized(bus, rm, 1, value);

    if (result != ExecResult::Running)
    {
        return result;
    }

    unsigned int r = ComputeX86Byte(digit, ReadX86Byte(regField), value);

    if (digit != AluCmp)
    {
        WriteX86Byte(regField, r);
    }

    return ExecResult::Running;
}



// Строковые операции. Один вызов — один элемент, или весь цикл при REP.
// Адрес источника — ESI, приёмника — EDI; шаг зависит от DF и размера элемента.
// REPE (F3) и REPNE (F2) для CMPS и SCAS проверяют ZF; для MOVS, STOS, LODS префикс — просто REP.
ExecResult CPU::ExecStringOp(
    Bus& bus,
    unsigned char opcode,
    unsigned char rep
)
{
    bool byteSize = (opcode & 1) == 0;

    unsigned char size = byteSize ? 1 : 4;

    unsigned int step = DirectionFlag ? (0u - size) : size;

    bool compares = (opcode & 0xFE) == 0xA6 || (opcode & 0xFE) == 0xAE;

    while (true)
    {
        if (rep != 0 && ReadX86Register(X86Ecx) == 0)
        {
            return ExecResult::Running;
        }

        unsigned int esi = ReadX86Register(X86Esi);
        unsigned int edi = ReadX86Register(X86Edi);

        X86Operand src;
        X86Operand dst;

        src.address = esi;
        dst.address = edi;

        ExecResult result = ExecResult::Running;

        switch (opcode & 0xFE)
        {

        case 0xA4:
        {
            // MOVS: [EDI] = [ESI]
            unsigned int value = 0;

            result = ReadOperandSized(bus, src, size, value);

            if (result != ExecResult::Running)
            {
                return result;
            }

            result = WriteOperandSized(bus, dst, size, value);

            if (result != ExecResult::Running)
            {
                return result;
            }

            WriteX86Register(X86Esi, esi + step);
            WriteX86Register(X86Edi, edi + step);
            break;
        }

        case 0xAA:
        {
            // STOS: [EDI] = AL/EAX
            unsigned int acc = byteSize ? ReadX86Byte(X86Eax) : ReadX86Register(X86Eax);

            result = WriteOperandSized(bus, dst, size, acc);

            if (result != ExecResult::Running)
            {
                return result;
            }

            WriteX86Register(X86Edi, edi + step);
            break;
        }

        case 0xAC:
        {
            // LODS: AL/EAX = [ESI]
            unsigned int value = 0;

            result = ReadOperandSized(bus, src, size, value);

            if (result != ExecResult::Running)
            {
                return result;
            }

            if (byteSize)
            {
                WriteX86Byte(X86Eax, value);
            }
            else
            {
                WriteX86Register(X86Eax, value);
            }

            WriteX86Register(X86Esi, esi + step);
            break;
        }

        case 0xA6:
        {
            // CMPS: флаги по [ESI] - [EDI]
            unsigned int a = 0;
            unsigned int b = 0;

            result = ReadOperandSized(bus, src, size, a);

            if (result != ExecResult::Running)
            {
                return result;
            }

            result = ReadOperandSized(bus, dst, size, b);

            if (result != ExecResult::Running)
            {
                return result;
            }

            if (byteSize)
            {
                ComputeX86Byte(AluCmp, a, b);
            }
            else
            {
                ComputeX86(AluCmp, a, b);
            }

            WriteX86Register(X86Esi, esi + step);
            WriteX86Register(X86Edi, edi + step);
            break;
        }

        case 0xAE:
        {
            // SCAS: флаги по AL/EAX - [EDI]
            unsigned int b = 0;

            result = ReadOperandSized(bus, dst, size, b);

            if (result != ExecResult::Running)
            {
                return result;
            }

            if (byteSize)
            {
                ComputeX86Byte(AluCmp, ReadX86Byte(X86Eax), b);
            }
            else
            {
                ComputeX86(AluCmp, ReadX86Register(X86Eax), b);
            }

            WriteX86Register(X86Edi, edi + step);
            break;
        }

        default:
            return ExecResult::IllegalOpcode;

        }

        if (rep == 0)
        {
            return ExecResult::Running;
        }

        WriteX86Register(X86Ecx, ReadX86Register(X86Ecx) - 1);

        if (compares)
        {
            // REPE (F3) выходит при ZF = 0, REPNE (F2) — при ZF = 1
            if (rep == 0xF3 && !ZeroFlag)
            {
                return ExecResult::Running;
            }

            if (rep == 0xF2 && ZeroFlag)
            {
                return ExecResult::Running;
            }
        }
    }
}



// BT/BTS/BTR/BTC: бит bitOffset & 31. Для памяти в bitString смещение может быть
// больше 31: тогда адрес сдвигается на целые слова (знак смещения учитывается).
ExecResult CPU::BitTest(
    Bus& bus,
    const X86Operand& target,
    unsigned int bitOffset,
    unsigned char kind,
    bool bitString
)
{
    X86Operand operand = target;

    unsigned int bit = bitOffset & 31;

    if (!target.isRegister && bitString)
    {
        int offset = (int)bitOffset;

        operand.address = target.address + (unsigned int)((offset >> 5) * 4);
    }

    unsigned int value = 0;

    ExecResult result = ReadOperand(bus, operand, value);

    if (result != ExecResult::Running)
    {
        return result;
    }

    CarryFlag = ((value >> bit) & 1) != 0;

    switch (kind)
    {

    case 1:
        value |= 1u << bit;
        break;

    case 2:
        value &= ~(1u << bit);
        break;

    case 3:
        value ^= 1u << bit;
        break;

    default:
        return ExecResult::Running;

    }

    return WriteOperand(bus, operand, value);
}



// 0F A3 BT, 0F AB BTS, 0F B3 BTR, 0F BB BTC (r/m32, r32); 0F BA /4..7 ib (r/m32, imm8);
// 0F BC BSF, 0F BD BSR; 0F B1 CMPXCHG; 0F C1 XADD; 0F C8..CF BSWAP
ExecResult CPU::ExecBitOp(
    Bus& bus,
    unsigned char opcode
)
{
    // BSWAP r32: переставляет байты
    if (opcode >= 0xC8 && opcode <= 0xCF)
    {
        unsigned char index = (unsigned char)(opcode & 7);

        unsigned int v = ReadX86Register(index);

        unsigned int r = ((v & 0xFF) << 24) | ((v & 0xFF00) << 8) |
            ((v >> 8) & 0xFF00) | (v >> 24);

        WriteX86Register(index, r);

        return ExecResult::Running;
    }

    X86Operand rm;

    unsigned char regField = 0;

    ExecResult result = ReadModRM(bus, rm, regField);

    if (result != ExecResult::Running)
    {
        return result;
    }

    switch (opcode)
    {

    case 0xA3:
        return BitTest(bus, rm, ReadX86Register(regField), 0, true);

    case 0xAB:
        return BitTest(bus, rm, ReadX86Register(regField), 1, true);

    case 0xB3:
        return BitTest(bus, rm, ReadX86Register(regField), 2, true);

    case 0xBB:
        return BitTest(bus, rm, ReadX86Register(regField), 3, true);

    case 0xBA:
    {
        // группа BA: BT, BTS, BTR, BTC с imm8; с памятью смещение не выходит за слово
        unsigned char imm = 0;

        if (!FetchX86Byte(bus, imm))
        {
            return ExecResult::OutOfRange;
        }

        if (regField < 4)
        {
            return ExecResult::IllegalOpcode;
        }

        return BitTest(bus, rm, imm, (unsigned char)(regField - 4), false);
    }

    case 0xBC:
    case 0xBD:
    {
        // BSF (младший set-бит) и BSR (старший); при нуле ZF = 1 и приёмник не меняется
        unsigned int value = 0;

        result = ReadOperand(bus, rm, value);

        if (result != ExecResult::Running)
        {
            return result;
        }

        ZeroFlag = value == 0;

        if (value == 0)
        {
            return ExecResult::Running;
        }

        unsigned int index = 0;

        if (opcode == 0xBC)
        {
            while (((value >> index) & 1) == 0)
            {
                index++;
            }
        }
        else
        {
            index = 31;

            while (((value >> index) & 1) == 0)
            {
                index--;
            }
        }

        WriteX86Register(regField, index);

        return ExecResult::Running;
    }

    case 0xB1:
    {
        // CMPXCHG r/m32, r32: если EAX == r/m32, r/m32 = r32 (ZF = 1), иначе EAX = r/m32
        unsigned int dest = 0;

        result = ReadOperand(bus, rm, dest);

        if (result != ExecResult::Running)
        {
            return result;
        }

        ComputeX86(AluCmp, ReadX86Register(X86Eax), dest);

        if (ZeroFlag)
        {
            return WriteOperand(bus, rm, ReadX86Register(regField));
        }

        WriteX86Register(X86Eax, dest);

        return ExecResult::Running;
    }

    case 0xC1:
    {
        // XADD r/m32, r32: сумма — в r/m32, старое значение r/m32 — в регистр
        unsigned int dest = 0;

        result = ReadOperand(bus, rm, dest);

        if (result != ExecResult::Running)
        {
            return result;
        }

        unsigned int source = ReadX86Register(regField);

        unsigned int sum = ComputeX86(AluAdd, dest, source);

        result = WriteOperand(bus, rm, sum);

        if (result != ExecResult::Running)
        {
            return result;
        }

        WriteX86Register(regField, dest);

        return ExecResult::Running;
    }

    }

    return ExecResult::IllegalOpcode;
}



// CPUID: лист 0 — максимальный лист и имя «DimoboxCPU»; лист 1 — семейство 5, модель 1, TSC и CMOV
// RDTSC: EDX:EAX = счётчик тактов (учитывается по инструкциям)
ExecResult CPU::ExecSystemOp(
    Bus& bus,
    unsigned char opcode
)
{
    (void)bus;

    if (opcode == 0x31)
    {
        WriteX86Register(X86Eax, (unsigned int)(TimeStampCounter & 0xFFFFFFFFull));
        WriteX86Register(X86Edx, (unsigned int)(TimeStampCounter >> 32));

        return ExecResult::Running;
    }

    unsigned int leaf = ReadX86Register(X86Eax);

    unsigned int eax = 0;
    unsigned int ebx = 0;
    unsigned int ecx = 0;
    unsigned int edx = 0;

    if (leaf == 0)
    {
        eax = 1;

        // «Dimo» «boxC» «PU  »: EBX, EDX, ECX по четыре символа
        ebx = 0x6F6D6944u;
        edx = 0x43786F62u;
        ecx = 0x20205550u;
    }
    else if (leaf == 1)
    {
        eax = CpuidFamilyModel;
        edx = CpuidFeatures;
    }

    WriteX86Register(X86Eax, eax);
    WriteX86Register(X86Ebx, ebx);
    WriteX86Register(X86Ecx, ecx);
    WriteX86Register(X86Edx, edx);

    return ExecResult::Running;
}
