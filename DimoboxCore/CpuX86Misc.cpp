#include "CPU.h"
#include "Bus.h"
#include "MemoryMap.h"


// Ещё часть IA-32 (версия DEXE 2): байтовые группы F6 и FE, байтовые сдвиги и ротации
// (C0, D0, D2), абсолютные MOV (A0..A3), PUSHAD/POPAD, LAHF/SAHF, XLAT, SHLD/SHRD.
// Декодер — в CpuX86.cpp; здесь — исполнение.


namespace
{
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

    enum X86Alu : unsigned char
    {
        AluAdd = 0,
        AluAnd = 4,
        AluSub = 5
    };

    const unsigned int Sign8 = 0x80;

    const unsigned int SignBit = 0x80000000u;

    // номер байтового регистра AH (см. WriteX86Byte)
    const unsigned char RegAh = 4;


    bool ParityOf(
        unsigned int value
    )
    {
        unsigned int low = value & 0xFF;

        low ^= low >> 4;
        low ^= low >> 2;
        low ^= low >> 1;

        return (low & 1) == 0;
    }


    // Сдвиг или ротация байта. ZF, SF, PF меняются только у SHL/SHR/SAR (как в IA-32).
    unsigned int ShiftByteValue(
        CPU& cpu,
        unsigned char digit,
        unsigned int v,
        unsigned int count
    )
    {
        v &= 0xFF;

        count &= 31;

        if (count == 0)
        {
            return v;
        }

        unsigned int r = v;

        switch (digit)
        {

        case 0:
        {
            // ROL: по модулю 8
            unsigned int c = count % 8;

            r = c == 0 ? v : ((v << c) | (v >> (8 - c))) & 0xFF;

            cpu.CarryFlag = (r & 1) != 0;

            if (count == 1)
            {
                cpu.OverflowFlag = (((r >> 7) & 1) != 0) != cpu.CarryFlag;
            }

            return r;
        }

        case 1:
        {
            // ROR: по модулю 8
            unsigned int c = count % 8;

            r = c == 0 ? v : ((v >> c) | (v << (8 - c))) & 0xFF;

            cpu.CarryFlag = (r & Sign8) != 0;

            if (count == 1)
            {
                cpu.OverflowFlag = (((r >> 7) & 1) != 0) != (((r >> 6) & 1) != 0);
            }

            return r;
        }

        case 2:
        case 3:
        {
            // RCL / RCR: вращение через CF, по модулю 9
            unsigned int c = count % 9;

            for (unsigned int i = 0; i < c; i++)
            {
                if (digit == 2)
                {
                    bool out = (r & Sign8) != 0;

                    r = ((r << 1) | (cpu.CarryFlag ? 1u : 0u)) & 0xFF;

                    cpu.CarryFlag = out;
                }
                else
                {
                    bool out = (r & 1) != 0;

                    r = (r >> 1) | (cpu.CarryFlag ? Sign8 : 0u);

                    cpu.CarryFlag = out;
                }
            }

            if (count == 1)
            {
                bool next = digit == 2
                    ? cpu.CarryFlag
                    : (((r >> 6) & 1) != 0);

                cpu.OverflowFlag = (((r >> 7) & 1) != 0) != next;
            }

            return r;
        }

        case 4:
        case 6:
            // SHL / SAL
            cpu.CarryFlag = count <= 8 ? ((v >> (8 - count)) & 1) != 0 : false;

            r = count >= 8 ? 0 : (v << count) & 0xFF;

            if (count == 1)
            {
                cpu.OverflowFlag = (((r >> 7) & 1) != 0) != cpu.CarryFlag;
            }

            break;

        case 5:
            // SHR
            cpu.CarryFlag = ((v >> (count - 1)) & 1) != 0;

            r = count >= 8 ? 0 : v >> count;

            if (count == 1)
            {
                cpu.OverflowFlag = (v & Sign8) != 0;
            }

            break;

        case 7:
        {
            // SAR: знак сохраняется, счётчик выше 7 даёт 0 или -1
            int s = (int)(signed char)v;

            unsigned int shiftFor = count >= 8 ? 7 : count - 1;

            cpu.CarryFlag = ((s >> shiftFor) & 1) != 0;

            r = (unsigned int)(s >> (count >= 8 ? 7 : count)) & 0xFF;

            cpu.OverflowFlag = false;

            break;
        }

        }

        cpu.ZeroFlag = r == 0;
        cpu.SignFlag = (r & Sign8) != 0;
        cpu.ParityFlag = ParityOf(r);

        return r;
    }

}



// F6 /0 ib TEST, /2 NOT, /3 NEG, /4 MUL, /5 IMUL, /6 DIV, /7 IDIV — для байтов
ExecResult CPU::ExecGroupF6(Bus& bus)
{
    X86Operand rm;

    unsigned char digit = 0;

    ExecResult result = ReadModRM(bus, rm, digit);

    if (result != ExecResult::Running)
    {
        return result;
    }

    unsigned char imm = 0;

    if (digit == 0)
    {
        if (!FetchX86Byte(bus, imm))
        {
            return ExecResult::OutOfRange;
        }
    }

    unsigned int v = 0;

    result = ReadOperandSized(bus, rm, 1, v);

    if (result != ExecResult::Running)
    {
        return result;
    }

    unsigned int eax = ReadX86Register(X86Eax);

    switch (digit)
    {

    case 0:
        ComputeX86Byte(AluAnd, v, imm);
        return ExecResult::Running;

    case 2:
        return WriteOperandSized(bus, rm, 1, ~v);

    case 3:
        return WriteOperandSized(bus, rm, 1, ComputeX86Byte(AluSub, 0, v));

    case 4:
    {
        // MUL: AX = AL * r/m8 (беззнаковое)
        unsigned int p = (eax & 0xFF) * (v & 0xFF);

        WriteX86Register(X86Eax, (eax & 0xFFFF0000u) | (p & 0xFFFF));

        CarryFlag = (p >> 8) != 0;
        OverflowFlag = CarryFlag;

        return ExecResult::Running;
    }

    case 5:
    {
        // IMUL: AX = AL * r/m8 (знаковое)
        int p = (int)(signed char)(eax & 0xFF) * (int)(signed char)(v & 0xFF);

        WriteX86Register(X86Eax, (eax & 0xFFFF0000u) | ((unsigned int)p & 0xFFFF));

        CarryFlag = p != (int)(signed char)(p & 0xFF);
        OverflowFlag = CarryFlag;

        return ExecResult::Running;
    }

    case 6:
    {
        // DIV: AL = AX / r/m8, AH = остаток; частное больше 255 или делитель 0 — ошибка
        unsigned int divisor = v & 0xFF;

        if (divisor == 0)
        {
            return ExecResult::DivideError;
        }

        unsigned int ax = eax & 0xFFFF;

        unsigned int q = ax / divisor;

        if (q > 0xFF)
        {
            return ExecResult::DivideError;
        }

        unsigned int rem = ax % divisor;

        WriteX86Register(X86Eax, (eax & 0xFFFF0000u) | ((rem & 0xFF) << 8) | (q & 0xFF));

        return ExecResult::Running;
    }

    case 7:
    {
        // IDIV: знаковое деление AX на байт; частное должно помещаться в байт
        int divisor = (int)(signed char)(v & 0xFF);

        if (divisor == 0)
        {
            return ExecResult::DivideError;
        }

        int dividend = (int)(short)(eax & 0xFFFF);

        int q = dividend / divisor;

        if (q < -128 || q > 127)
        {
            return ExecResult::DivideError;
        }

        int rem = dividend % divisor;

        WriteX86Register(X86Eax,
            (eax & 0xFFFF0000u) | (((unsigned int)rem & 0xFF) << 8) | ((unsigned int)q & 0xFF));

        return ExecResult::Running;
    }

    }

    return ExecResult::IllegalOpcode;
}



// FE /0 INC r/m8, /1 DEC r/m8; CF не меняется
ExecResult CPU::ExecGroupFE(Bus& bus)
{
    X86Operand rm;

    unsigned char digit = 0;

    ExecResult result = ReadModRM(bus, rm, digit);

    if (result != ExecResult::Running)
    {
        return result;
    }

    if (digit > 1)
    {
        return ExecResult::IllegalOpcode;
    }

    unsigned int v = 0;

    result = ReadOperandSized(bus, rm, 1, v);

    if (result != ExecResult::Running)
    {
        return result;
    }

    bool carry = CarryFlag;

    unsigned int r = ComputeX86Byte(digit == 0 ? AluAdd : AluSub, v, 1);

    CarryFlag = carry;

    return WriteOperandSized(bus, rm, 1, r);
}



// C0 /digit ib, D0 /digit (на 1), D2 /digit (на CL): сдвиги и ротации байта
ExecResult CPU::ExecShiftByteGroup(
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

    if (opcode == 0xC0)
    {
        unsigned char imm = 0;

        if (!FetchX86Byte(bus, imm))
        {
            return ExecResult::OutOfRange;
        }

        count = imm;
    }
    else if (opcode == 0xD2)
    {
        count = ReadX86Register(X86Ecx) & 0xFF;
    }

    unsigned int v = 0;

    result = ReadOperandSized(bus, rm, 1, v);

    if (result != ExecResult::Running)
    {
        return result;
    }

    return WriteOperandSized(bus, rm, 1, ShiftByteValue(*this, digit, v, count));
}



// A0 MOV AL, [moffs]; A1 MOV EAX, [moffs]; A2 MOV [moffs], AL; A3 MOV [moffs], EAX
ExecResult CPU::ExecMoffs(
    Bus& bus,
    unsigned char opcode
)
{
    unsigned int address = 0;

    if (!FetchX86Dword(bus, address))
    {
        return ExecResult::OutOfRange;
    }

    X86Operand memory;

    memory.address = address;

    unsigned int value = 0;

    switch (opcode)
    {

    case 0xA0:
    case 0xA1:
    {
        unsigned char size = opcode == 0xA0 ? 1 : 4;

        ExecResult result = ReadOperandSized(bus, memory, size, value);

        if (result != ExecResult::Running)
        {
            return result;
        }

        if (size == 1)
        {
            WriteX86Byte(X86Eax, value);
        }
        else
        {
            WriteX86Register(X86Eax, value);
        }

        return ExecResult::Running;
    }

    case 0xA2:
        return WriteOperandSized(bus, memory, 1, ReadX86Byte(X86Eax));

    case 0xA3:
        return WriteOperandSized(bus, memory, 4, ReadX86Register(X86Eax));

    }

    return ExecResult::IllegalOpcode;
}



// PUSHAD (60): EAX, ECX, EDX, EBX, ESP (исходный), EBP, ESI, EDI. POPAD (61) — обратно, ESP пропускается.
ExecResult CPU::ExecPushAllPopAll(
    Bus& bus,
    unsigned char opcode
)
{
    ExecResult result = ExecResult::Running;

    if (opcode == 0x60)
    {
        unsigned int espOriginal = ReadX86Register(X86Esp);

        unsigned int order[] =
        {
            ReadX86Register(X86Eax),
            ReadX86Register(X86Ecx),
            ReadX86Register(X86Edx),
            ReadX86Register(X86Ebx),
            espOriginal,
            ReadX86Register(X86Ebp),
            ReadX86Register(X86Esi),
            ReadX86Register(X86Edi)
        };

        for (unsigned int value : order)
        {
            result = PushX86(bus, value);

            if (result != ExecResult::Running)
            {
                return result;
            }
        }

        return ExecResult::Running;
    }

    // POPAD: EDI, ESI, EBP, (ESP отбрасывается), EBX, EDX, ECX, EAX
    unsigned char targets[] = { X86Edi, X86Esi, X86Ebp, 0xFF, X86Ebx, X86Edx, X86Ecx, X86Eax };

    for (unsigned char target : targets)
    {
        unsigned int value = 0;

        result = PopX86(bus, value);

        if (result != ExecResult::Running)
        {
            return result;
        }

        if (target != 0xFF)
        {
            WriteX86Register(target, value);
        }
    }

    return ExecResult::Running;
}



// LAHF (9F): AH = младший байт флагов; SAHF (9E): флаги из AH (OF не трогается)
ExecResult CPU::ExecLahfSahf(
    Bus& bus,
    unsigned char opcode
)
{
    (void)bus;

    if (opcode == 0x9F)
    {
        WriteX86Byte(RegAh, PackFlags() & 0xFF);

        return ExecResult::Running;
    }

    unsigned int ah = ReadX86Byte(RegAh);

    CarryFlag = (ah & 0x01) != 0;
    ParityFlag = (ah & 0x04) != 0;
    AuxFlag = (ah & 0x10) != 0;
    ZeroFlag = (ah & 0x40) != 0;
    SignFlag = (ah & 0x80) != 0;

    return ExecResult::Running;
}



// XLAT (D7): AL = [EBX + AL]
ExecResult CPU::ExecXlat(Bus& bus)
{
    X86Operand memory;

    memory.address = ReadX86Register(X86Ebx) + ReadX86Byte(X86Eax);

    unsigned int value = 0;

    ExecResult result = ReadOperandSized(bus, memory, 1, value);

    if (result != ExecResult::Running)
    {
        return result;
    }

    WriteX86Byte(X86Eax, value);

    return ExecResult::Running;
}



// SHLD (0F A4 ib, 0F A5 CL) и SHRD (0F AC ib, 0F AD CL): двойной сдвиг r/m32 с битами из reg
ExecResult CPU::ExecDoubleShift(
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

    unsigned int count = 0;

    if (opcode == 0xA4 || opcode == 0xAC)
    {
        unsigned char imm = 0;

        if (!FetchX86Byte(bus, imm))
        {
            return ExecResult::OutOfRange;
        }

        count = imm;
    }
    else
    {
        count = ReadX86Register(X86Ecx) & 0xFF;
    }

    count &= 31;

    unsigned int dest = 0;

    result = ReadOperand(bus, rm, dest);

    if (result != ExecResult::Running)
    {
        return result;
    }

    if (count == 0)
    {
        return ExecResult::Running;
    }

    unsigned int source = ReadX86Register(regField);

    bool left = opcode == 0xA4 || opcode == 0xA5;

    unsigned int r = 0;

    if (left)
    {
        CarryFlag = ((dest >> (32 - count)) & 1) != 0;

        r = (dest << count) | (source >> (32 - count));
    }
    else
    {
        CarryFlag = ((dest >> (count - 1)) & 1) != 0;

        r = (dest >> count) | (source << (32 - count));
    }

    if (count == 1)
    {
        OverflowFlag = ((r ^ dest) & SignBit) != 0;
    }

    SetResultFlags(r);

    return WriteOperand(bus, rm, r);
}
