#include "PcCpu.h"
#include "PcMachine.h"

#include <bit>
#include <cstdlib>
#include <unordered_set>


// Декодер и исполнение инструкций x86 (PC-режим).
// Однобайтовые опкоды — Execute(), двухбайтовые (0F xx) — Execute0F().


namespace
{

    [[noreturn]] void Fault(uint8_t vector)
    {
        throw PcFault{ vector, false, 0 };
    }

    [[noreturn]] void GP(uint32_t error)
    {
        throw PcFault{ 13, true, error };
    }

    [[noreturn]] void NP(uint32_t error)
    {
        throw PcFault{ 11, true, error };
    }

    [[noreturn]] void UD()
    {
        Fault(6);
    }

    uint32_t Mask(int bits)
    {
        return bits == 32 ? 0xFFFFFFFFu : ((1u << bits) - 1);
    }

    int64_t SignExtend(uint32_t v, int bits)
    {
        switch (bits)
        {
        case 8:
            return (int8_t)v;
        case 16:
            return (int16_t)v;
        default:
            return (int32_t)v;
        }
    }

}



// ============================================================
// Операнды
// ============================================================

void PcCpu::DecodeModRM(ModRM& mr)
{
    if (decode64)
    {
        DecodeModRM64(mr);
        return;
    }

    uint8_t b = Fetch8();

    mr.mod = b >> 6;
    mr.reg = (b >> 3) & 7;
    mr.rm = b & 7;

    if (mr.mod == 3)
    {
        mr.isReg = true;
        return;
    }

    mr.isReg = false;

    int defSeg = DS;
    uint32_t off = 0;

    if (!ad32)
    {
        uint32_t bx = r[EBX] & 0xFFFF;
        uint32_t bp = r[EBP] & 0xFFFF;
        uint32_t si = r[ESI] & 0xFFFF;
        uint32_t di = r[EDI] & 0xFFFF;

        switch (mr.rm)
        {
        case 0: off = bx + si; break;
        case 1: off = bx + di; break;
        case 2: off = bp + si; defSeg = SS; break;
        case 3: off = bp + di; defSeg = SS; break;
        case 4: off = si; break;
        case 5: off = di; break;
        case 6:
            if (mr.mod == 0)
            {
                off = Fetch16();
            }
            else
            {
                off = bp;
                defSeg = SS;
            }
            break;
        default: off = bx; break;
        }

        if (mr.mod == 1)
        {
            off += (uint32_t)(int8_t)Fetch8();
        }
        else if (mr.mod == 2)
        {
            off += Fetch16();
        }

        off &= 0xFFFF;
    }
    else
    {
        if (mr.rm == 4)
        {
            uint8_t sib = Fetch8();

            int scale = sib >> 6;
            int index = (sib >> 3) & 7;
            int base = sib & 7;

            if (base == 5 && mr.mod == 0)
            {
                off = Fetch32();
            }
            else
            {
                off = r[base];

                if (base == ESP || base == EBP)
                {
                    defSeg = SS;
                }
            }

            if (index != 4)
            {
                off += r[index] << scale;
            }
        }
        else if (mr.rm == 5 && mr.mod == 0)
        {
            off = Fetch32();
        }
        else
        {
            off = r[mr.rm];

            if (mr.rm == EBP)
            {
                defSeg = SS;
            }
        }

        if (mr.mod == 1)
        {
            off += (uint32_t)(int8_t)Fetch8();
        }
        else if (mr.mod == 2)
        {
            off += Fetch32();
        }
    }

    mr.seg = segOverride >= 0 ? segOverride : defSeg;
    mr.off = off;
}


uint32_t PcCpu::GetReg(int bits, int index)
{
    switch (bits)
    {
    case 8:
        return Reg8(index);
    case 16:
        return r[index] & 0xFFFF;
    default:
        return r[index];
    }
}


void PcCpu::SetReg(int bits, int index, uint32_t v)
{
    switch (bits)
    {
    case 8:
        Reg8(index) = (uint8_t)v;
        break;
    case 16:
        r[index] = (r[index] & 0xFFFF0000) | (v & 0xFFFF);
        break;
    default:
        r[index] = v;
        break;
    }
}


uint32_t PcCpu::ReadE(int bits, const ModRM& mr)
{
    if (mr.isReg)
    {
        return GetReg(bits, mr.rm);
    }

    return RdN(bits, mr.seg, mr.off);
}


void PcCpu::WriteE(int bits, const ModRM& mr, uint32_t v)
{
    if (mr.isReg)
    {
        SetReg(bits, mr.rm, v);
        return;
    }

    WrN(bits, mr.seg, mr.off, v);
}



// ============================================================
// Арифметика и флаги
// ============================================================

namespace
{

    // PF для каждого значения младшего байта
    struct ParityTable
    {
        uint8_t flag[256];

        constexpr ParityTable() : flag()
        {
            for (int i = 0; i < 256; i++)
            {
                int ones = 0;

                for (int b = 0; b < 8; b++)
                {
                    ones += (i >> b) & 1;
                }

                flag[i] = (ones & 1) ? 0 : 0x04;
            }
        }
    };

    constexpr ParityTable Parity;

}


void PcCpu::SetSZP(int bits, uint32_t res)
{
    res &= Mask(bits);

    eflags = (eflags & ~(FlagSF | FlagZF | FlagPF)) |
        (res == 0 ? FlagZF : 0u) |
        (((res >> (bits - 1)) & 1) ? FlagSF : 0u) |
        Parity.flag[res & 0xFF];
}


uint32_t PcCpu::Alu(int op, int bits, uint32_t a, uint32_t b)
{
    uint32_t mask = Mask(bits);
    uint32_t sign = 1u << (bits - 1);

    a &= mask;
    b &= mask;

    uint32_t res = 0;
    bool cf = false;
    bool of = false;
    bool af = false;

    switch (op)
    {
    case 0:     // ADD
    case 2:     // ADC
    {
        uint64_t carry = (op == 2 && Flag(FlagCF)) ? 1 : 0;
        uint64_t full = (uint64_t)a + b + carry;

        res = (uint32_t)full & mask;
        cf = ((full >> bits) & 1) != 0;
        of = ((a ^ res) & (b ^ res) & sign) != 0;
        af = ((a ^ b ^ res) & 0x10) != 0;
        break;
    }

    case 3:     // SBB
    case 5:     // SUB
    case 7:     // CMP
    {
        uint64_t borrow = (op == 3 && Flag(FlagCF)) ? 1 : 0;

        res = (uint32_t)((uint64_t)a - b - borrow) & mask;
        cf = (uint64_t)a < (uint64_t)b + borrow;
        of = ((a ^ b) & (a ^ res) & sign) != 0;
        af = ((a ^ b ^ res) & 0x10) != 0;
        break;
    }

    case 1:
        res = a | b;
        break;

    case 4:
        res = a & b;
        break;

    default:
        res = a ^ b;
        break;
    }

    eflags &= ~(FlagCF | FlagOF | FlagAF);

    if (cf)
    {
        eflags |= FlagCF;
    }

    if (of)
    {
        eflags |= FlagOF;
    }

    if (af)
    {
        eflags |= FlagAF;
    }

    SetSZP(bits, res);

    return res;
}


uint32_t PcCpu::IncDec(int bits, uint32_t v, bool inc)
{
    bool cf = Flag(FlagCF);

    uint32_t res = Alu(inc ? 0 : 5, bits, v, 1);

    SetFlag(FlagCF, cf);

    return res;
}


uint32_t PcCpu::Shift(int op, int bits, uint32_t v, uint32_t count)
{
    uint32_t mask = Mask(bits);
    uint32_t top = (uint32_t)bits - 1;

    v &= mask;
    count &= 0x1F;

    if (count == 0)
    {
        return v;
    }

    uint32_t res = v;
    bool cf = Flag(FlagCF);
    bool of = Flag(FlagOF);

    switch (op)
    {
    case 0:     // ROL
    {
        uint32_t c = count % bits;

        if (c)
        {
            res = ((v << c) | (v >> (bits - c))) & mask;
        }

        cf = (res & 1) != 0;
        of = (((res >> top) & 1) != 0) != cf;
        break;
    }

    case 1:     // ROR
    {
        uint32_t c = count % bits;

        if (c)
        {
            res = ((v >> c) | (v << (bits - c))) & mask;
        }

        cf = ((res >> top) & 1) != 0;
        of = (((res >> top) ^ (res >> (top - 1))) & 1) != 0;
        break;
    }

    case 2:     // RCL
    {
        uint32_t c = count % (bits + 1);

        for (uint32_t i = 0; i < c; i++)
        {
            bool out = ((res >> top) & 1) != 0;

            res = ((res << 1) | (cf ? 1u : 0u)) & mask;
            cf = out;
        }

        of = (((res >> top) & 1) != 0) != cf;
        break;
    }

    case 3:     // RCR
    {
        uint32_t c = count % (bits + 1);

        of = (((res >> top) & 1) != 0) != cf;

        for (uint32_t i = 0; i < c; i++)
        {
            bool out = (res & 1) != 0;

            res = (res >> 1) | ((cf ? 1u : 0u) << top);
            cf = out;
        }

        break;
    }

    case 4:     // SHL
    case 6:     // SAL
    {
        cf = count <= (uint32_t)bits ? (((uint64_t)v >> (bits - count)) & 1) != 0 : false;
        res = (uint32_t)(((uint64_t)v << count) & mask);
        of = (((res >> top) & 1) != 0) != cf;

        SetSZP(bits, res);
        break;
    }

    case 5:     // SHR
    {
        cf = (((uint64_t)v >> (count - 1)) & 1) != 0;
        res = (uint32_t)((uint64_t)v >> count);
        of = ((v >> top) & 1) != 0;

        SetSZP(bits, res);
        break;
    }

    default:    // SAR
    {
        int64_t sv = SignExtend(v, bits);

        cf = ((sv >> (count - 1)) & 1) != 0;
        res = (uint32_t)(sv >> count) & mask;
        of = false;

        SetSZP(bits, res);
        break;
    }
    }

    SetFlag(FlagCF, cf);
    SetFlag(FlagOF, of);

    return res;
}


uint32_t PcCpu::DoubleShift(int bits, uint32_t dst, uint32_t src, uint32_t count, bool left)
{
    count &= 0x1F;

    if (count == 0)
    {
        return dst;
    }

    uint32_t res;
    bool cf;

    if (bits == 32)
    {
        if (left)
        {
            res = (dst << count) | (src >> (32 - count));
            cf = ((dst >> (32 - count)) & 1) != 0;
        }
        else
        {
            res = (dst >> count) | (src << (32 - count));
            cf = ((dst >> (count - 1)) & 1) != 0;
        }
    }
    else
    {
        dst &= 0xFFFF;
        src &= 0xFFFF;

        // 48-битное окно dst:src:dst — так ведут себя сдвиги больше 16 на реальных процессорах
        uint64_t x = ((uint64_t)dst << 32) | ((uint64_t)src << 16) | dst;

        if (left)
        {
            res = (uint32_t)((x << count) >> 32) & 0xFFFF;
            cf = ((x >> (48 - count)) & 1) != 0;
        }
        else
        {
            res = (uint32_t)(x >> count) & 0xFFFF;
            cf = ((x >> (count - 1)) & 1) != 0;
        }
    }

    SetFlag(FlagCF, cf);
    SetFlag(FlagOF, (((res ^ dst) >> (bits - 1)) & 1) != 0);

    SetSZP(bits, res);

    return res;
}


bool PcCpu::Cond(int cc) const
{
    bool result;

    switch (cc >> 1)
    {
    case 0: result = Flag(FlagOF); break;
    case 1: result = Flag(FlagCF); break;
    case 2: result = Flag(FlagZF); break;
    case 3: result = Flag(FlagCF) || Flag(FlagZF); break;
    case 4: result = Flag(FlagSF); break;
    case 5: result = Flag(FlagPF); break;
    case 6: result = Flag(FlagSF) != Flag(FlagOF); break;
    default: result = Flag(FlagZF) || (Flag(FlagSF) != Flag(FlagOF)); break;
    }

    return (cc & 1) ? !result : result;
}


void PcCpu::Divide(int bits, uint32_t divisor, bool signedDiv)
{
    divisor &= Mask(bits);

    if (divisor == 0)
    {
        Fault(0);
    }

    if (!signedDiv)
    {
        if (bits == 8)
        {
            uint32_t num = r[EAX] & 0xFFFF;
            uint32_t q = num / divisor;

            if (q > 0xFF)
            {
                Fault(0);
            }

            SetReg16(EAX, (uint16_t)(((num % divisor) << 8) | q));
        }
        else if (bits == 16)
        {
            uint32_t num = ((r[EDX] & 0xFFFF) << 16) | (r[EAX] & 0xFFFF);
            uint32_t q = num / divisor;

            if (q > 0xFFFF)
            {
                Fault(0);
            }

            SetReg16(EAX, (uint16_t)q);
            SetReg16(EDX, (uint16_t)(num % divisor));
        }
        else
        {
            uint64_t num = ((uint64_t)r[EDX] << 32) | r[EAX];
            uint64_t q = num / divisor;

            if (q > 0xFFFFFFFFull)
            {
                Fault(0);
            }

            r[EAX] = (uint32_t)q;
            r[EDX] = (uint32_t)(num % divisor);
        }

        return;
    }

    if (bits == 8)
    {
        int64_t num = (int16_t)(r[EAX] & 0xFFFF);
        int64_t d = (int8_t)divisor;
        int64_t q = num / d;

        if (q > 127 || q < -128)
        {
            Fault(0);
        }

        SetReg16(EAX, (uint16_t)((((uint32_t)(num % d) & 0xFF) << 8) | ((uint32_t)q & 0xFF)));
    }
    else if (bits == 16)
    {
        int64_t num = (int32_t)(((r[EDX] & 0xFFFF) << 16) | (r[EAX] & 0xFFFF));
        int64_t d = (int16_t)divisor;
        int64_t q = num / d;

        if (q > 32767 || q < -32768)
        {
            Fault(0);
        }

        SetReg16(EAX, (uint16_t)q);
        SetReg16(EDX, (uint16_t)(num % d));
    }
    else
    {
        int64_t num = (int64_t)(((uint64_t)r[EDX] << 32) | r[EAX]);
        int64_t d = (int32_t)divisor;

        if (d == -1 && num == INT64_MIN)
        {
            Fault(0);
        }

        int64_t q = num / d;

        if (q > INT32_MAX || q < INT32_MIN)
        {
            Fault(0);
        }

        r[EAX] = (uint32_t)q;
        r[EDX] = (uint32_t)(num % d);
    }
}



// ============================================================
// Вспомогательные переходы и проверки
// ============================================================

void PcCpu::JumpNear(uint32_t target)
{
    if (!op32)
    {
        target &= 0xFFFF;
    }

    if (target > seg[CS].hi)
    {
        GP(0);
    }

    eip = target;
}


void PcCpu::RequireCpl0()
{
    if (ProtectedMode() && (V86() || cpl != 0))
    {
        GP(0);
    }
}



// ============================================================
// Группы
// ============================================================

void PcCpu::Group3(int bits, const ModRM& mr)
{
    switch (mr.reg)
    {
    case 0:
    case 1:     // TEST E, imm
    {
        uint32_t imm = FetchN(bits);

        Alu(4, bits, ReadE(bits, mr), imm);
        return;
    }

    case 2:     // NOT
        WriteE(bits, mr, ~ReadE(bits, mr));
        return;

    case 3:     // NEG
    {
        uint32_t v = ReadE(bits, mr);
        uint32_t res = Alu(5, bits, 0, v);

        WriteE(bits, mr, res);
        return;
    }

    case 4:     // MUL
    {
        uint32_t v = ReadE(bits, mr);
        bool high;

        if (bits == 8)
        {
            uint32_t res = (r[EAX] & 0xFF) * v;

            SetReg16(EAX, (uint16_t)res);
            high = (res >> 8) != 0;
            SetSZP(8, res);
        }
        else if (bits == 16)
        {
            uint32_t res = (r[EAX] & 0xFFFF) * v;

            SetReg16(EAX, (uint16_t)res);
            SetReg16(EDX, (uint16_t)(res >> 16));
            high = (res >> 16) != 0;
            SetSZP(16, res);
        }
        else
        {
            uint64_t res = (uint64_t)r[EAX] * v;

            r[EAX] = (uint32_t)res;
            r[EDX] = (uint32_t)(res >> 32);
            high = r[EDX] != 0;
            SetSZP(32, (uint32_t)res);
        }

        SetFlag(FlagCF, high);
        SetFlag(FlagOF, high);
        return;
    }

    case 5:     // IMUL (одноадресная)
    {
        uint32_t v = ReadE(bits, mr);
        bool overflow;

        if (bits == 8)
        {
            int32_t res = (int8_t)(r[EAX] & 0xFF) * (int8_t)v;

            SetReg16(EAX, (uint16_t)res);
            overflow = res != (int8_t)res;
            SetSZP(8, (uint32_t)res);
        }
        else if (bits == 16)
        {
            int32_t res = (int16_t)(r[EAX] & 0xFFFF) * (int16_t)v;

            SetReg16(EAX, (uint16_t)res);
            SetReg16(EDX, (uint16_t)((uint32_t)res >> 16));
            overflow = res != (int16_t)res;
            SetSZP(16, (uint32_t)res);
        }
        else
        {
            int64_t res = (int64_t)(int32_t)r[EAX] * (int32_t)v;

            r[EAX] = (uint32_t)res;
            r[EDX] = (uint32_t)((uint64_t)res >> 32);
            overflow = res != (int32_t)res;
            SetSZP(32, (uint32_t)res);
        }

        SetFlag(FlagCF, overflow);
        SetFlag(FlagOF, overflow);
        return;
    }

    case 6:
        Divide(bits, ReadE(bits, mr), false);
        return;

    default:
        Divide(bits, ReadE(bits, mr), true);
        return;
    }
}


void PcCpu::Group5(int bits, const ModRM& mr)
{
    switch (mr.reg)
    {
    case 0:
        WriteE(bits, mr, IncDec(bits, ReadE(bits, mr), true));
        return;

    case 1:
        WriteE(bits, mr, IncDec(bits, ReadE(bits, mr), false));
        return;

    case 2:     // CALL near r/m
    {
        uint32_t target = ReadE(bits, mr);

        Push(bits, eip);
        JumpNear(target);
        return;
    }

    case 3:     // CALL far m16:16/32
    case 5:     // JMP far m16:16/32
    {
        if (mr.isReg)
        {
            UD();
        }

        uint32_t off = RdN(bits, mr.seg, mr.off);
        uint16_t sel = Rd16(mr.seg, mr.off + (uint32_t)bits / 8);

        JumpFar(sel, off, mr.reg == 3, bits);
        return;
    }

    case 4:
        JumpNear(ReadE(bits, mr));
        return;

    case 6:
        Push(bits, ReadE(bits, mr));
        return;

    default:
        UD();
    }
}



// ============================================================
// Строковые операции
// ============================================================

void PcCpu::StringOp(uint8_t opcode)
{
    int bits = (opcode & 1) ? (op32 ? 32 : 16) : 8;
    uint32_t bytes = (uint32_t)bits / 8;

    int src = segOverride >= 0 ? segOverride : DS;

    uint32_t amask = ad32 ? 0xFFFFFFFF : 0xFFFF;
    uint32_t delta = Flag(FlagDF) ? (uint32_t)(-(int32_t)bytes) : bytes;

    bool rep = repPrefix != 0;
    int kind = opcode & 0xFE;

    if (rep && (r[ECX] & amask) == 0)
    {
        return;
    }

    // Быстрый путь REP MOVS / REP STOS вперёд (32-битные адреса): кусками внутри страниц прямо в ОЗУ хоста.
    // Игры (HL2 в WOW64) так копируют вершины, текстуры и буферы; поэлементно через RdN/WrN уходило ~10% времени
    // телефона. Приёмником может быть и линейный кадр, если он доступен через кэш обычных записей.
    // Порядок проверок как у процессора: сначала чтение источника, потом запись приёмника
    uint32_t vramSteps = 0;
    if (rep && ad32 && !Flag(FlagDF) && (kind == 0xA4 || kind == 0xAA) && !watchPhys)
    {
        const bool user = UserAccess();
        uint32_t done = 0;

        while (true)
        {
            const uint32_t count = r[ECX];

            if (count == 0)
            {
                return;
            }

            // прерывания между частями — как у медленного пути
            if (done >= 0x10000 || vramSteps == 8192)
            {
                eip = startEip;
                return;
            }

            const uint32_t di = r[EDI];
            const uint32_t si = r[ESI];
            const uint32_t dl = seg[ES].base + di;
            const uint32_t sl = seg[src].base + si;

            uint32_t n = (0x1000 - (dl & 0xFFF)) / bytes;

            if (kind == 0xA4)
            {
                n = std::min(n, (0x1000 - (sl & 0xFFF)) / bytes);
            }

            n = std::min(n, count);
            if (vramSteps) n = std::min(n, 8192u - vramSteps);

            // элемент на стыке страниц или перенос через 4 ГБ — медленный путь
            if (n == 0 || (uint64_t)di + n * bytes > 0x100000000ull || (kind == 0xA4 && (uint64_t)si + n * bytes > 0x100000000ull))
            {
                break;
            }

            const uint32_t len = n * bytes;
            const uint8_t* hs = nullptr;

            // весь кусок внутри сегментов, иначе — медленный путь (он даст исключение ровно на нужном элементе)
            const PcSegment& sgd = seg[ES];
            const PcSegment& sgs = seg[src];

            if (!sgd.valid || !sgd.writable || di < sgd.lo || (uint64_t)di + len - 1 > sgd.hi ||
                (kind == 0xA4 && (!sgs.valid || !sgs.readable || si < sgs.lo || (uint64_t)si + len - 1 > sgs.hi)))
            {
                break;
            }

            if (kind == 0xA4)
            {
                const uint64_t ps = Translate(sl, false, user);
                const uint32_t as = (uint32_t)ps & m.a20Mask;

                if ((ps >> 32) || !m.IsFast(as & ~0xFFFu) || !m.IsFast((as & ~0xFFFu) + 0xFFF))
                {
                    break;
                }

                hs = m.ram + as;
            }

            const uint64_t pd = Translate(dl, true, user);
            const uint32_t ad = (uint32_t)pd & m.a20Mask;

            if (pd >> 32) break;
            const uint32_t page = ad & ~0xFFFu;
            uint8_t* hd;
            uint32_t repeat = 0;

            if (m.IsFast(page) && m.IsFast(page + 0xFFF))
            {
                if (vramSteps) break;
                hd = m.ram + ad;
                // Forward overlap propagates the initial pattern. Only whole
                // elements repeat. Partial elements require ordered loads.
                if (hs && hd > hs && hd < hs + len)
                {
                    repeat = uint32_t(hd - hs);
                    if (repeat % bytes || smp || lockTx) break;
                }
                JitCheckWrite(ad, len);
            }
            else
            {
                // Только однопроцессорный режим и линейный кадр. DirectVram отклоняет
                // банки, смещение адресов Cirrus, активный BitBLT и страницы регистров.
                static const bool direct = std::getenv("DIMOBOX_NOREPVRAM") == nullptr;
                if (!direct || smp || lockTx || page < m.ramSize || page < m.lfb || m.vmsvga.enabled) break;
                uint8_t* frame = m.DirectVram(page);
                if (!frame) break;
                hd = frame + (ad & 0xFFF);

                // Первый элемент новой страницы проходит через обычный диспетчер
                // MMIO. Копируем остаток только при точном совпадении с тем адресом,
                // который WrN использовал бы для каждого следующего элемента.
                uint8_t* cached = HostPtr(writePages, dl);
                if (!cached)
                {
                    WrN(bits, ES, di, hs ? RdN(bits, src, si) : GetReg(bits, EAX));
                    if (hs) r[ESI] = si + bytes;
                    r[EDI] = di + bytes;
                    r[ECX] = count - 1;
                    if (count == 1) return;
                    done += bytes;
                    ++vramSteps;
                    if (HostPtr(writePages, dl) != hd) break;
                    continue;
                }
                if (cached != hd) break;
                vramSteps += n;
            }

            if (kind == 0xA4)
            {
                if (!repeat) std::memmove(hd, hs, len);
                else if (repeat == 1) std::memset(hd, *hs, len);
                else
                {
                    std::memcpy(hd, hs, repeat);
                    for (uint32_t filled = repeat; filled < len; filled *= 2)
                        std::memcpy(hd + filled, hd, std::min(filled, len - filled));
                }
                r[ESI] = si + len;
            }
            else if (bytes == 1)
            {
                std::memset(hd, (uint8_t)r[EAX], len);
            }
            else if (bytes == 2)
            {
                const uint16_t v = (uint16_t)r[EAX];

                for (uint32_t i = 0; i < n; i++)
                {
                    std::memcpy(hd + i * 2, &v, 2);
                }
            }
            else
            {
                const uint32_t v = r[EAX];

                for (uint32_t i = 0; i < n; i++)
                {
                    std::memcpy(hd + i * 4, &v, 4);
                }
            }

            r[EDI] = di + len;
            r[ECX] = count - n;
            done += len;
        }
    }

    // REP INSW/INSD. При доступе через bitmap TSS права могут изменяться
    // самими записями в память: такие обращения всегда проверяем по одному.
    PcAta* pio = nullptr;
    if (opcode == 0x6D && rep && !Flag(FlagDF | FlagTF) && !watchPhys && !lockTx &&
        m.BootHleActive() && (!ProtectedMode() || (!V86() && cpl <= Iopl())))
    {
        const uint16_t port = (uint16_t)r[EDX];
        if (m.ata.IsDataPort(port)) pio = &m.ata;
        else if (m.ata2.IsDataPort(port)) pio = &m.ata2;
    }

    for (uint32_t iteration = vramSteps; iteration < 8192; iteration++)
    {
        uint32_t si = r[ESI] & amask;
        uint32_t di = r[EDI] & amask;

        bool advanceSi = false;
        bool advanceDi = false;

        switch (kind)
        {
        case 0xA4:      // MOVS
            WrN(bits, ES, di, RdN(bits, src, si));
            advanceSi = advanceDi = true;
            break;

        case 0xA6:      // CMPS
        {
            uint32_t a = RdN(bits, src, si);
            uint32_t b = RdN(bits, ES, di);

            Alu(7, bits, a, b);
            advanceSi = advanceDi = true;
            break;
        }

        case 0xAA:      // STOS
            WrN(bits, ES, di, GetReg(bits, EAX));
            advanceDi = true;
            break;

        case 0xAC:      // LODS
            SetReg(bits, EAX, RdN(bits, src, si));
            advanceSi = true;
            break;

        case 0xAE:      // SCAS
            Alu(7, bits, GetReg(bits, EAX), RdN(bits, ES, di));
            advanceDi = true;
            break;

        case 0x6C:      // INS
        {
            uint16_t port = (uint16_t)r[EDX];

            CheckIo(port, (int)bytes);

            // сначала проверка записи, чтобы не потерять прочитанное из порта
            const uint32_t lin = SegAddr(ES, di, bytes, true);
            const uint64_t phys = Translate(lin, true, UserAccess());
            const uint32_t before = pio ? pio->PioPosition() : 0;
            WrN(bits, ES, di, m.IoRead(port, (int)bytes));
            if (pio && !(phys >> 32))
            {
                // Только остаток той же страницы, без смены ES, переноса DI
                // и превышения бюджета REP. Первое слово проверило права и
                // заполнило кэш записи, который исключает страницы кода JIT.
                const uint32_t n = std::min(std::min(r[ECX] & amask, 8192u - iteration),
                    (0x1000u - (lin & 0xFFF)) / bytes);
                const uint32_t ad = (uint32_t)phys & m.a20Mask;
                if (n > 1 && (uint64_t)di + n * bytes - 1 <= std::min(amask, seg[ES].hi) &&
                    m.IsFast(ad) && HostPtr(writePages, lin) == m.ram + ad)
                {
                    const uint32_t extra = pio->CopyPioAfter(before, m.ram + ad + bytes, bytes, n - 1);
                    // Обычный хвост цикла учтёт ещё один элемент.
                    di += extra * bytes;
                    r[ECX] -= extra;
                    iteration += extra;
                    m.ioCount[port] += extra;
                    m.bootHleStats.pioBytes += extra * bytes;
                }
            }
            advanceDi = true;
            break;
        }

        default:        // OUTS
        {
            uint16_t port = (uint16_t)r[EDX];

            CheckIo(port, (int)bytes);

            m.IoWrite(port, RdN(bits, src, si), (int)bytes);
            advanceSi = true;
            break;
        }
        }

        if (advanceSi)
        {
            r[ESI] = (r[ESI] & ~amask) | ((si + delta) & amask);
        }

        if (advanceDi)
        {
            r[EDI] = (r[EDI] & ~amask) | ((di + delta) & amask);
        }

        if (!rep)
        {
            return;
        }

        uint32_t count = ((r[ECX] & amask) - 1) & amask;

        r[ECX] = (r[ECX] & ~amask) | count;

        if (count == 0)
        {
            return;
        }

        if (kind == 0xA6 || kind == 0xAE)
        {
            bool zf = Flag(FlagZF);

            if ((repPrefix == 0xF3 && !zf) || (repPrefix == 0xF2 && zf))
            {
                return;
            }
        }
    }

    // не закончили: инструкция выполнится снова (между частями могут прийти прерывания)
    eip = startEip;
}



// ============================================================
// Системные инструкции
// ============================================================

void PcCpu::LoadFarPointer(int s)
{
    ModRM mr;

    DecodeModRM(mr);

    if (mr.isReg)
    {
        UD();
    }

    int bits = op32 ? 32 : 16;

    uint32_t off = RdN(bits, mr.seg, mr.off);
    uint16_t sel = Rd16(mr.seg, mr.off + (uint32_t)bits / 8);

    LoadSeg(s, sel);

    SetReg(bits, mr.reg, off);
}


void PcCpu::Enter()
{
    int bits = op32 ? 32 : 16;
    uint32_t bytes = (uint32_t)bits / 8;

    uint16_t size = Fetch16();
    uint8_t level = Fetch8() & 0x1F;

    Push(bits, GetReg(bits, EBP));

    uint32_t frame = Sp();

    if (level > 0)
    {
        uint32_t bp = seg[SS].big ? r[EBP] : (r[EBP] & 0xFFFF);

        for (int i = 1; i < level; i++)
        {
            bp = seg[SS].big ? bp - bytes : ((bp - bytes) & 0xFFFF);

            Push(bits, RdN(bits, SS, bp));
        }

        Push(bits, frame);
    }

    SetReg(bits, EBP, frame);

    SetSp(Sp() - size);
}


void PcCpu::Group6(const ModRM& mr)
{
    if (!ProtectedMode() || V86())
    {
        UD();
    }

    int bits = op32 ? 32 : 16;

    switch (mr.reg)
    {
    case 0:     // SLDT
        WriteE(mr.isReg ? bits : 16, mr, ldtr.sel);
        return;

    case 1:     // STR
        WriteE(mr.isReg ? bits : 16, mr, tr.sel);
        return;

    case 2:     // LLDT
    {
        RequireCpl0();

        uint16_t sel = (uint16_t)ReadE(16, mr);

        if ((sel & 0xFFFC) == 0)
        {
            ldtr.sel = sel;
            ldtr.valid = false;
            return;
        }

        PcDesc d;

        if ((sel & 4) || !ReadDesc(sel, d) || !d.IsSystem() || d.Type() != 2)
        {
            GP(sel & 0xFFFC);
        }

        if (!d.Present())
        {
            NP(sel & 0xFFFC);
        }

        CacheFromDesc(ldtr, sel, d);
        return;
    }

    case 3:     // LTR
    {
        RequireCpl0();

        uint16_t sel = (uint16_t)ReadE(16, mr);

        if ((sel & 0xFFFC) == 0)
        {
            GP(0);
        }

        PcDesc d;
        uint32_t address = 0;

        if ((sel & 4) || !ReadDesc(sel, d, &address) || !d.IsSystem() ||
            (d.Type() != 1 && d.Type() != 9))
        {
            GP(sel & 0xFFFC);
        }

        if (!d.Present())
        {
            NP(sel & 0xFFFC);
        }

        d.hi |= 0x200;

        WriteLin8(address + 5, (uint8_t)(d.hi >> 8));

        CacheFromDesc(tr, sel, d);
        return;
    }

    case 4:     // VERR
    case 5:     // VERW
        Verify(mr, mr.reg == 5);
        return;

    default:
        UD();
    }
}


void PcCpu::Verify(const ModRM& mr, bool write)
{
    uint16_t sel = (uint16_t)ReadE(16, mr);

    SetFlag(FlagZF, false);

    if ((sel & 0xFFFC) == 0)
    {
        return;
    }

    PcDesc d;

    if (!ReadDesc(sel, d) || d.IsSystem())
    {
        return;
    }

    if (!(d.IsCode() && d.Conforming()))
    {
        int rpl = sel & 3;

        if (d.Dpl() < cpl || d.Dpl() < rpl)
        {
            return;
        }
    }

    bool ok = write ? d.Writable() : d.Readable();

    SetFlag(FlagZF, ok);
}


void PcCpu::Lar(bool lsl)
{
    if (!ProtectedMode() || V86())
    {
        UD();
    }

    ModRM mr;

    DecodeModRM(mr);

    int bits = op32 ? 32 : 16;

    uint16_t sel = (uint16_t)ReadE(16, mr);

    SetFlag(FlagZF, false);

    if ((sel & 0xFFFC) == 0)
    {
        return;
    }

    PcDesc d;

    if (!ReadDesc(sel, d))
    {
        return;
    }

    if (d.IsSystem())
    {
        uint8_t t = d.Type();

        bool valid = lsl
            ? (t == 1 || t == 2 || t == 3 || t == 9 || t == 0xB)
            : (t == 1 || t == 2 || t == 3 || t == 4 || t == 5 || t == 9 || t == 0xB || t == 0xC);

        if (!valid)
        {
            return;
        }
    }

    if (!(d.IsCode() && d.Conforming()))
    {
        int rpl = sel & 3;

        if (d.Dpl() < cpl || d.Dpl() < rpl)
        {
            return;
        }
    }

    uint32_t value = lsl ? d.Limit() : (d.hi & (bits == 32 ? 0x00FFFF00u : 0xFF00u));

    SetReg(bits, mr.reg, value);

    SetFlag(FlagZF, true);
}


void PcCpu::Group7(const ModRM& mr)
{
    int bits = op32 ? 32 : 16;

    switch (mr.reg)
    {
    case 0:     // SGDT
    case 1:     // SIDT
    {
        if (mr.isReg)
        {
            UD();
        }

        uint32_t limit = mr.reg == 0 ? gdtLimit : idtLimit;
        uint32_t base = mr.reg == 0 ? gdtBase : idtBase;

        if (bits == 16)
        {
            base &= 0x00FFFFFF;
        }

        Wr16(mr.seg, mr.off, (uint16_t)limit);
        Wr32(mr.seg, mr.off + 2, base);
        return;
    }

    case 2:     // LGDT
    case 3:     // LIDT
    {
        if (mr.isReg)
        {
            UD();
        }

        RequireCpl0();

        uint32_t limit = Rd16(mr.seg, mr.off);
        uint32_t base = Rd32(mr.seg, mr.off + 2);

        if (bits == 16)
        {
            base &= 0x00FFFFFF;
        }

        if (mr.reg == 2)
        {
            gdtBase = base;
            gdtLimit = limit;
        }
        else
        {
            idtBase = base;
            idtLimit = limit;
        }

        return;
    }

    case 4:     // SMSW
        if (mr.isReg)
        {
            SetReg(bits, mr.rm, cr0);
        }
        else
        {
            Wr16(mr.seg, mr.off, (uint16_t)cr0);
        }
        return;

    case 6:     // LMSW
    {
        RequireCpl0();

        uint32_t v = ReadE(16, mr) & 0xF;

        // LMSW может включить PE, но не выключить
        v |= cr0 & Cr0PE;

        cr0 = (cr0 & ~0xFu) | v;
        return;
    }

    case 7:     // INVLPG
    {
        if (mr.isReg)
        {
            UD();
        }

        RequireCpl0();

        if (cr4 & (Cr4PSE | Cr4PAE))
        {
            FlushTlb();
        }
        else
        {
            uint32_t lin = seg[mr.seg].base + mr.off;

            tlb[(lin >> 12) & (TlbSize - 1)].tag = 0;
            ForgetPage(lin);

            fetchLin = 0xFFFFFFFF;
        }

        return;
    }

    default:
        UD();
    }
}


void PcCpu::MovCr(bool toCr, int crIndex, int regIndex)
{
    RequireCpl0();

    if (!toCr)
    {
        switch (crIndex)
        {
        case 0: r[regIndex] = cr0; return;
        case 2: r[regIndex] = cr2; return;
        case 3: r[regIndex] = cr3; return;
        case 4: r[regIndex] = cr4; return;
        default: UD();
        }
    }

    uint32_t v = r[regIndex];

    switch (crIndex)
    {
    case 0:
    {
        if ((v & Cr0PG) && !(v & Cr0PE))
        {
            GP(0);
        }

        uint32_t old = cr0;

        // PG при EFER.LME и CR4.PAE включает long mode (LMA), выключение PG — выключает
        if ((v & Cr0PG) && !(old & Cr0PG) && (efer & EferLme))
        {
            if (!(cr4 & Cr4PAE))
            {
                GP(0);
            }

            efer |= EferLma;
        }
        else if (!(v & Cr0PG) && (old & Cr0PG))
        {
            efer &= ~EferLma;
        }

        cr0 = v | Cr0ET;

        if ((old ^ cr0) & (Cr0PG | Cr0PE | Cr0WP))
        {
            FlushTlb();
        }

        if ((old & Cr0PE) && !(cr0 & Cr0PE))
        {
            // назад в реальный режим: сегменты остаются с прежними базами и пределами
            cpl = 0;

            for (PcSegment& s : seg)
            {
                s.valid = true;
                s.readable = true;
                s.writable = true;
            }
        }

        return;
    }

    case 2:
        cr2 = v;
        return;

    case 3:
        cr3 = v;
        FlushTlb();
        return;

    case 4:
        // поддерживаются: TSD, DE, PSE, PAE, MCE (машинных проверок не бывает), PGE (глобальные страницы
        // сбрасываются вместе с остальными), PCE, OSFXSR, OSXMMEXCPT
        if (v & ~0x000007FCu)
        {
            GP(0);
        }

        cr4 = v;
        FlushTlb();
        return;

    default:
        UD();
    }
}


void PcCpu::Cpuid()
{
    switch (r[EAX])
    {
    case 0:
    {
        // отладка: DIMOBOX_CPUMAX=<hex> — другой старший лист
        static const uint32_t forcedMax = []() { char* v = nullptr; size_t len = 0; _dupenv_s(&v, &len, "DIMOBOX_CPUMAX"); uint32_t x = v ? (uint32_t)strtoul(v, nullptr, 16) : 0; free(v); return x; }();
        // x86-64: до листа 7 (лист 4 — кэши: без него 64-битная Windows 10 падает с IRQL_NOT_LESS_OR_EQUAL (0xA)
        // при удалении из списка — топология кэшей получается пустой)
        r[EAX] = forcedMax ? forcedMax : (m.config.cpu64 ? 7u : 2u);
    }
        r[EBX] = 0x756E6547;    // "Genu"
        r[EDX] = 0x49656E69;    // "ineI"
        r[ECX] = 0x6C65746E;    // "ntel"
        break;

    case 1:
        // семейство 6 (P6), модель 5: FPU, PSE, TSC, MSR, PAE, CMPXCHG8B, SEP, PGE, CMOV, FXSR
        // EBX: строка CLFLUSH 8 * 8 = 64 байта (Windows 10 сбрасывает кэш циклом с этим шагом — при 0 цикл
        // бесконечный), один логический процессор, APIC ID 0
        r[EAX] = CpuSignature();
        r[EBX] = 0x00010800;
        r[ECX] = 0;

        // SMP: APIC ID этого процессора и число логических процессоров в корпусе
        if (m.cpuCount > 1)
        {
            r[EBX] = 0x00000800u | ((uint32_t)m.cpuCount << 16) | ((uint32_t)cpuIndex << 24);
        }
        // + MTRR (12) и PAT (16): без PAT 64-битные Windows 7/10 останавливаются с UNSUPPORTED_PROCESSOR (0x5D);
        // регистры MTRR пустые (MTRRcap = 0), PAT хранится как обычный MSR
        r[EDX] = (1u << 0) | (1u << 3) | (1u << 4) | (1u << 5) | (1u << 6) | (1u << 8) |
            (1u << 11) | (1u << 12) | (1u << 13) | (1u << 15) | (1u << 16) | (1u << 24);

        if (!m.config.tscEnabled) r[EDX] &= ~(1u << 4);

        // PAE выключен в настройках (у x86-64 он обязателен)
        if (!m.config.pae && !m.config.cpu64)
        {
            r[EDX] &= ~(1u << 6);
        }

        // x86-64: CMPXCHG16B — обязателен для 64-битных Windows 8.1/10/11; DE, MCE, MCA — 64-битное ядро Windows
        // требует весь набор EDX 0789F3FDh (KiSetFeatureBits), иначе UNSUPPORTED_PROCESSOR (0x5D). Банков MCA
        // нет (MCG_CAP = 0), машинных проверок не бывает
        if (m.config.cpu64)
        {
            r[ECX] |= 1u << 13;
            r[EDX] |= (1u << 2) | (1u << 7) | (1u << 14);
        }

        // локальный APIC — вместе с таблицами ACPI (MADT)
        if (m.config.acpi)
        {
            r[EDX] |= 1u << 9;
        }

        // SSE, SSE2, CLFLUSH — по настройке ВМ (поддержка ещё не полная)
        if (m.config.cpuSse)
        {
            r[EDX] |= (1u << 19) | (1u << 23) | (1u << 25) | (1u << 26);     // CLFLUSH, MMX, SSE, SSE2
        }

        // HTT: в корпусе несколько логических процессоров (EBX[23:16]); сколько ядер — лист 4
        if (m.cpuCount > 1)
        {
            r[EDX] |= 1u << 28;
        }
        break;

    case 2:
        // x86-64: дескриптор FFh — «кэши описывает лист 4»; иначе кэши не описываются
        r[EAX] = m.config.cpu64 ? 0x0000FF01u : 0x00000001u;
        r[EBX] = 0;
        r[ECX] = 0;
        r[EDX] = 0;
        break;

    case 4:
    {
        // кэши одного ядра: L1d 32 КБ, L1i 32 КБ (8-канальные), L2 256 КБ (4), L3 8 МБ (16), строка 64 байта.
        // EAX: тип | уровень << 5 | самоинициализация; EBX: (каналы-1) << 22 | (строка-1); ECX: наборы-1
        static const uint32_t caches[4][3] = {
            { 0x121, 0x01C0003F, 63 },
            { 0x122, 0x01C0003F, 63 },
            { 0x143, 0x00C0003F, 1023 },
            { 0x163, 0x03C0003F, 8191 },
        };

        uint32_t sub = r[ECX];

        if (sub < 4)
        {
            r[EAX] = caches[sub][0];
            r[EBX] = caches[sub][1];
            r[ECX] = caches[sub][2];

            // SMP: EAX[31:26] — ядер в корпусе - 1 (по ядру на процессор, без Hyper-Threading); L3 — общий
            if (m.cpuCount > 1)
            {
                r[EAX] |= (uint32_t)(m.cpuCount - 1) << 26;

                if (sub == 3)
                {
                    r[EAX] |= (uint32_t)(m.cpuCount - 1) << 14;
                }
            }
        }
        else
        {
            r[EAX] = 0;
            r[EBX] = 0;
            r[ECX] = 0;
        }

        r[EDX] = 0;
        break;
    }

    case 7:
        // лист 7.0: только EDX 29 — есть MSR IA32_ARCH_CAPABILITIES (10Ah), а в нём «не уязвим» (RDCL_NO и др.).
        // Без этого Linux включает PTI, а Windows 10 — KVA Shadow: CR3 меняется на каждом системном вызове и
        // прерывании, а каждая смена CR3 сбрасывает TLB и таблицы JIT (загрузка Arch на телефоне — минуты)
    {
        uint32_t sub = r[ECX];
        r[EAX] = 0;
        r[EBX] = 0;
        r[ECX] = 0;
        r[EDX] = (m.config.cpu64 && sub == 0) ? (1u << 29) : 0u;
        break;
    }

    case 0x80000000:
        r[EAX] = 0x80000008;
        r[EBX] = 0;
        r[ECX] = 0;
        r[EDX] = 0;
        break;

    case 0x80000001:
        // NX (XD) для PAE; x86-64: LM, SYSCALL, LAHF в 64-битном режиме
        r[EAX] = CpuSignature();
        r[EBX] = 0;
        r[ECX] = m.config.cpu64 ? (1u | (1u << 8)) : 0u;      // LAHF/SAHF в 64-битном режиме, PREFETCHW (нужны Windows 8.1+ x64)
        r[EDX] = ((m.config.pae || m.config.cpu64) ? (1u << 20) : 0u) | (m.config.cpu64 ? ((1u << 29) | (1u << 11)) : 0u);
        break;

    case 0x80000008:
        // 40 бит физического адреса, 48 бит линейного
        r[EAX] = 0x00003028;
        r[EBX] = 0;
        r[ECX] = 0;
        r[EDX] = 0;
        break;

    case 0x80000002:
    case 0x80000003:
    case 0x80000004:
    {
        // строка процессора, 48 байт
        static const char brand[49] = "Dimobox x86 P6-class CPU (interpreter)          ";

        const char* p = brand + (r[EAX] - 0x80000002) * 16;

        uint32_t v[4];

        std::memcpy(v, p, 16);

        r[EAX] = v[0];
        r[EBX] = v[1];
        r[ECX] = v[2];
        r[EDX] = v[3];
        break;
    }

    default:
        r[EAX] = 0;
        r[EBX] = 0;
        r[ECX] = 0;
        r[EDX] = 0;
        break;
    }
}


void PcCpu::BitOp(int kind, int bits, const ModRM& mr, uint32_t bit, bool fromRegister)
{
    if (mr.isReg)
    {
        uint32_t v = GetReg(bits, mr.rm);
        uint32_t b = bit & ((uint32_t)bits - 1);

        SetFlag(FlagCF, ((v >> b) & 1) != 0);

        switch (kind)
        {
        case 1: v |= 1u << b; break;
        case 2: v &= ~(1u << b); break;
        case 3: v ^= 1u << b; break;
        default: return;
        }

        SetReg(bits, mr.rm, v);
        return;
    }

    uint32_t off = mr.off;
    uint32_t b;

    if (fromRegister)
    {
        // смещение бита из регистра может выходить за пределы слова (битовая строка)
        int32_t sbit = (int32_t)SignExtend(bit, bits);
        int32_t shift = bits == 32 ? 5 : 4;

        off += (uint32_t)((sbit >> shift) * (bits / 8));

        if (!ad32)
        {
            off &= 0xFFFF;
        }

        b = (uint32_t)sbit & ((uint32_t)bits - 1);
    }
    else
    {
        b = bit & ((uint32_t)bits - 1);
    }

    uint32_t v = RdN(bits, mr.seg, off);

    SetFlag(FlagCF, ((v >> b) & 1) != 0);

    switch (kind)
    {
    case 1: v |= 1u << b; break;
    case 2: v &= ~(1u << b); break;
    case 3: v ^= 1u << b; break;
    default: return;
    }

    WrN(bits, mr.seg, off, v);
}



// ============================================================
// Быстрый путь 32-битного кода
// ============================================================

namespace
{
    inline uint32_t Code32(const uint8_t* p)
    {
        uint32_t v;
        std::memcpy(&v, p, 4);
        return v;
    }

    // какие первые байты разбирает Fast32 (остальные и все префиксы — обычным Execute)
    struct FastTable
    {
        bool op[256] = {};

        FastTable()
        {
            for (int i = 0; i < 0x40; i++)
            {
                op[i] = (i & 7) < 6;
            }

            for (int i = 0x40; i <= 0x5F; i++) op[i] = true;
            for (int i = 0x70; i <= 0x7F; i++) op[i] = true;
            for (int i = 0xB8; i <= 0xBF; i++) op[i] = true;

            const int list[] = { 0x0F, 0x68, 0x6A, 0x80, 0x81, 0x83, 0x84, 0x85, 0x88, 0x89, 0x8A, 0x8B, 0x8D, 0x90, 0x99,
                0xA1, 0xA3, 0xC1, 0xC2, 0xC3, 0xC6, 0xC7, 0xD1, 0xD3, 0xE8, 0xE9, 0xEB, 0xF6, 0xF7, 0xFF };

            for (int i : list)
            {
                op[i] = true;
            }
        }
    };

    const FastTable Fast;
}


// ModRM с 32-битной адресацией без префиксов (байты уже в странице кода); длина ModRM, SIB и смещения
uint32_t PcCpu::FastModRM(const uint8_t* p, ModRM& mr)
{
    uint8_t b = p[0];

    mr.mod = b >> 6;
    mr.reg = (b >> 3) & 7;
    mr.rm = b & 7;

    if (mr.mod == 3)
    {
        mr.isReg = true;
        return 1;
    }

    mr.isReg = false;

    int defSeg = DS;
    uint32_t off;
    uint32_t len = 1;

    if (mr.rm == 4)
    {
        uint8_t sib = p[1];
        int base = sib & 7;
        int index = (sib >> 3) & 7;

        len = 2;

        if (base == 5 && mr.mod == 0)
        {
            off = Code32(p + 2);
            len = 6;
        }
        else
        {
            off = r[base];

            if (base == ESP || base == EBP)
            {
                defSeg = SS;
            }
        }

        if (index != 4)
        {
            off += r[index] << (sib >> 6);
        }
    }
    else if (mr.rm == 5 && mr.mod == 0)
    {
        off = Code32(p + 1);
        len = 5;
    }
    else
    {
        off = r[mr.rm];

        if (mr.rm == EBP)
        {
            defSeg = SS;
        }
    }

    if (mr.mod == 1)
    {
        off += (uint32_t)(int32_t)(int8_t)p[len];
        len += 1;
    }
    else if (mr.mod == 2)
    {
        off += Code32(p + len);
        len += 4;
    }

    mr.seg = defSeg;
    mr.off = off;

    return len;
}


// Частые инструкции 32-битного кода без префиксов разбираются прямо из байтов страницы кода, минуя
// побайтовую выборку, разбор префиксов и общий декодер; семантику дают те же помощники, что у Execute.
// false — инструкция не из этого набора (состояние не тронуто), её выполнит Execute.
int PcCpu::ShiftLoop16()
{
    static const bool off = []() { char* v = nullptr; size_t len = 0; _dupenv_s(&v, &len, "DIMOBOX_NOIDIOM16"); bool r = v != nullptr; free(v); return r; }();

    if (off)
    {
        return 0;
    }

    uint32_t lin = seg[CS].base + eip;

    if ((lin & ~0xFFFu) != fetchLin || (lin & 0xFFF) > 0xFF8 || (uint64_t)eip + 6 > seg[CS].hi)
    {
        return 0;
    }

    const uint8_t* p = fetchHost + (lin & 0xFFF);

    // D1 xx D1 yy E2 FA: два сдвига на 1 и LOOP на первый из них
    if (p[0] != 0xD1 || p[2] != 0xD1 || p[4] != 0xE2 || p[5] != 0xFA)
    {
        return 0;
    }

    const uint32_t cx = r[ECX] & 0xFFFF;

    if (cx < 2)
    {
        return 0;
    }

    const uint32_t k = cx - 1;
    uint32_t v = ((r[EDX] & 0xFFFF) << 16) | (r[EAX] & 0xFFFF);

    if (p[1] == 0xE0 && p[3] == 0xD2)           // shl ax,1 / rcl dx,1
    {
        v = k >= 32 ? 0 : v << k;
    }
    else if (p[1] == 0xEA && p[3] == 0xD8)      // shr dx,1 / rcr ax,1
    {
        v = k >= 32 ? 0 : v >> k;
    }
    else if (p[1] == 0xFA && p[3] == 0xD8)      // sar dx,1 / rcr ax,1
    {
        v = (uint32_t)((int32_t)v >> (k >= 31 ? 31 : k));
    }
    else
    {
        return 0;
    }

    // последний проход (и флаги после него) — обычным путём
    r[EAX] = (r[EAX] & 0xFFFF0000u) | (v & 0xFFFF);
    r[EDX] = (r[EDX] & 0xFFFF0000u) | (v >> 16);
    r[ECX] = (r[ECX] & 0xFFFF0000u) | 1;

    return (int)(3 * k);
}


uint32_t PcCpu::FastModRM16(const uint8_t* p, ModRM& mr)
{
    uint8_t b = p[0];

    mr.mod = b >> 6;
    mr.reg = (b >> 3) & 7;
    mr.rm = b & 7;

    if (mr.mod == 3)
    {
        mr.isReg = true;
        return 1;
    }

    mr.isReg = false;

    uint32_t off = 0;
    uint32_t len = 1;
    int defSeg = DS;

    if (mr.mod == 0 && mr.rm == 6)
    {
        off = (uint32_t)(p[1] | (p[2] << 8));
        len = 3;
    }
    else
    {
        const uint32_t bx = r[EBX] & 0xFFFF, bp = r[EBP] & 0xFFFF, si = r[ESI] & 0xFFFF, di = r[EDI] & 0xFFFF;

        switch (mr.rm)
        {
        case 0: off = bx + si; break;
        case 1: off = bx + di; break;
        case 2: off = bp + si; defSeg = SS; break;
        case 3: off = bp + di; defSeg = SS; break;
        case 4: off = si; break;
        case 5: off = di; break;
        case 6: off = bp; defSeg = SS; break;
        default: off = bx; break;
        }

        if (mr.mod == 1)
        {
            off += (uint32_t)(int32_t)(int8_t)p[1];
            len = 2;
        }
        else if (mr.mod == 2)
        {
            off += (uint32_t)(p[1] | (p[2] << 8));
            len = 3;
        }
    }

    mr.off = off & 0xFFFF;
    mr.seg = defSeg;
    return len;
}


bool PcCpu::Fast16()
{
    static const bool off = []() { char* v = nullptr; size_t len = 0; _dupenv_s(&v, &len, "DIMOBOX_NOFAST16"); bool res = v != nullptr; free(v); return res; }();

    static const struct Ops16
    {
        bool op[256] = {};

        Ops16()
        {
            for (int i = 0; i < 0x40; i++) if ((i & 7) < 6) op[i] = true;
            for (int i = 0x40; i <= 0x5F; i++) op[i] = true;
            for (int i = 0x70; i <= 0x7F; i++) op[i] = true;
            for (int i : { 0x80, 0x81, 0x83, 0x84, 0x85, 0x88, 0x89, 0x8A, 0x8B, 0x8D, 0x90, 0xC3, 0xC6, 0xC7, 0xD1, 0xD3, 0xE2, 0xE8, 0xE9, 0xEB }) op[i] = true;
            for (int i = 0xB0; i <= 0xBF; i++) op[i] = true;
        }
    } Ok;

    if (off)
    {
        return false;
    }

    uint32_t lin = seg[CS].base + eip;

    // вся команда (до 6 байт) — внутри закэшированной страницы кода и предела CS (IP не переходит через FFFF)
    if ((lin & ~0xFFFu) != fetchLin || (lin & 0xFFF) > 0xFF0 || (uint64_t)eip + 15 > seg[CS].hi || eip + 15 > 0xFFFF)
    {
        return false;
    }

    const uint8_t* p = fetchHost + (lin & 0xFFF);
    uint8_t op = p[0];

    if (!Ok.op[op])
    {
        return false;
    }

    // LEA с регистром и C6/C7 /1..7 — #UD: пусть разбирает Execute
    if ((op == 0x8D && (p[1] >> 6) == 3) || ((op == 0xC6 || op == 0xC7) && ((p[1] >> 3) & 7) != 0))
    {
        return false;
    }

    op32 = false;
    ad32 = false;
    segOverride = -1;
    repPrefix = 0;
    prefix66 = false;

    ModRM mr;
    auto imm16 = [](const uint8_t* q) { return (uint32_t)(q[0] | (q[1] << 8)); };

    // ADD OR ADC SBB AND SUB XOR CMP
    if (op < 0x40)
    {
        int aluOp = op >> 3;

        switch (op & 7)
        {
        case 0:
        {
            eip += 1 + FastModRM16(p + 1, mr);
            uint32_t res = Alu(aluOp, 8, ReadE(8, mr), Reg8(mr.reg));
            if (aluOp != 7) WriteE(8, mr, res);
            return true;
        }
        case 1:
        {
            eip += 1 + FastModRM16(p + 1, mr);
            uint32_t res = Alu(aluOp, 16, ReadE(16, mr), r[mr.reg] & 0xFFFF);
            if (aluOp != 7) WriteE(16, mr, res);
            return true;
        }
        case 2:
        {
            eip += 1 + FastModRM16(p + 1, mr);
            uint32_t res = Alu(aluOp, 8, Reg8(mr.reg), ReadE(8, mr));
            if (aluOp != 7) Reg8(mr.reg) = (uint8_t)res;
            return true;
        }
        case 3:
        {
            eip += 1 + FastModRM16(p + 1, mr);
            uint32_t res = Alu(aluOp, 16, r[mr.reg] & 0xFFFF, ReadE(16, mr));
            if (aluOp != 7) Set16(mr.reg, res);
            return true;
        }
        case 4:
        {
            eip += 2;
            uint32_t res = Alu(aluOp, 8, Reg8(0), p[1]);
            if (aluOp != 7) Reg8(0) = (uint8_t)res;
            return true;
        }
        default:
        {
            eip += 3;
            uint32_t res = Alu(aluOp, 16, r[EAX] & 0xFFFF, imm16(p + 1));
            if (aluOp != 7) Set16(EAX, res);
            return true;
        }
        }
    }

    switch (op)
    {
    case 0x40: case 0x41: case 0x42: case 0x43:
    case 0x44: case 0x45: case 0x46: case 0x47:
        eip += 1;
        Set16(op & 7, IncDec(16, r[op & 7] & 0xFFFF, true));
        return true;

    case 0x48: case 0x49: case 0x4A: case 0x4B:
    case 0x4C: case 0x4D: case 0x4E: case 0x4F:
        eip += 1;
        Set16(op & 7, IncDec(16, r[op & 7] & 0xFFFF, false));
        return true;

    case 0x50: case 0x51: case 0x52: case 0x53:
    case 0x54: case 0x55: case 0x56: case 0x57:
        eip += 1;
        Push(16, r[op & 7] & 0xFFFF);
        return true;

    case 0x58: case 0x59: case 0x5A: case 0x5B:
    case 0x5C: case 0x5D: case 0x5E: case 0x5F:
    {
        eip += 1;
        uint32_t v = Pop(16);
        Set16(op & 7, v);
        return true;
    }

    case 0x70: case 0x71: case 0x72: case 0x73:
    case 0x74: case 0x75: case 0x76: case 0x77:
    case 0x78: case 0x79: case 0x7A: case 0x7B:
    case 0x7C: case 0x7D: case 0x7E: case 0x7F:
        eip += 2;

        if (Cond(op & 0x0F))
        {
            JumpNear(eip + (uint32_t)(int32_t)(int8_t)p[1]);
        }

        return true;

    case 0x80:
    {
        uint32_t len = 1 + FastModRM16(p + 1, mr);
        uint32_t imm = p[len];
        eip += len + 1;
        uint32_t res = Alu(mr.reg, 8, ReadE(8, mr), imm);
        if (mr.reg != 7) WriteE(8, mr, res);
        return true;
    }

    case 0x81:
    case 0x83:
    {
        uint32_t len = 1 + FastModRM16(p + 1, mr);
        uint32_t imm = op == 0x81 ? imm16(p + len) : ((uint32_t)(int32_t)(int8_t)p[len] & 0xFFFF);
        eip += len + (op == 0x81 ? 2 : 1);
        uint32_t res = Alu(mr.reg, 16, ReadE(16, mr), imm);
        if (mr.reg != 7) WriteE(16, mr, res);
        return true;
    }

    case 0x84:
        eip += 1 + FastModRM16(p + 1, mr);
        Alu(4, 8, ReadE(8, mr), Reg8(mr.reg));
        return true;

    case 0x85:
        eip += 1 + FastModRM16(p + 1, mr);
        Alu(4, 16, ReadE(16, mr), r[mr.reg] & 0xFFFF);
        return true;

    case 0x88:
        eip += 1 + FastModRM16(p + 1, mr);
        WriteE(8, mr, Reg8(mr.reg));
        return true;

    case 0x89:
        eip += 1 + FastModRM16(p + 1, mr);
        WriteE(16, mr, r[mr.reg] & 0xFFFF);
        return true;

    case 0x8A:
        eip += 1 + FastModRM16(p + 1, mr);
        Reg8(mr.reg) = (uint8_t)ReadE(8, mr);
        return true;

    case 0x8B:
        eip += 1 + FastModRM16(p + 1, mr);
        Set16(mr.reg, ReadE(16, mr));
        return true;

    case 0x8D:
        eip += 1 + FastModRM16(p + 1, mr);
        Set16(mr.reg, mr.off);
        return true;

    case 0x90:
        eip += 1;
        return true;

    case 0xB0: case 0xB1: case 0xB2: case 0xB3:
    case 0xB4: case 0xB5: case 0xB6: case 0xB7:
        eip += 2;
        Reg8(op & 7) = p[1];
        return true;

    case 0xB8: case 0xB9: case 0xBA: case 0xBB:
    case 0xBC: case 0xBD: case 0xBE: case 0xBF:
        eip += 3;
        Set16(op & 7, imm16(p + 1));
        return true;

    case 0xC3:
        eip += 1;
        JumpNear(Pop(16));
        return true;

    case 0xC6:
    {
        uint32_t len = 1 + FastModRM16(p + 1, mr);
        uint8_t imm = p[len];
        eip += len + 1;
        WriteE(8, mr, imm);
        return true;
    }

    case 0xC7:
    {
        uint32_t len = 1 + FastModRM16(p + 1, mr);
        uint32_t imm = imm16(p + len);
        eip += len + 2;
        WriteE(16, mr, imm);
        return true;
    }

    case 0xD1:
    case 0xD3:
        eip += 1 + FastModRM16(p + 1, mr);
        WriteE(16, mr, Shift(mr.reg, 16, ReadE(16, mr), op == 0xD1 ? 1 : Reg8(1)));
        return true;

    case 0xE2:
    {
        // LOOP rel8 (16-битный адрес: CX)
        eip += 2;
        uint32_t cx = (r[ECX] - 1) & 0xFFFF;
        Set16(ECX, cx);

        if (cx)
        {
            JumpNear(eip + (uint32_t)(int32_t)(int8_t)p[1]);
        }

        return true;
    }

    case 0xE8:
    {
        eip += 3;
        uint32_t target = eip + imm16(p + 1);
        Push(16, eip & 0xFFFF);
        JumpNear(target);
        return true;
    }

    case 0xE9:
        eip += 3;
        JumpNear(eip + imm16(p + 1));
        return true;

    case 0xEB:
        eip += 2;
        JumpNear(eip + (uint32_t)(int32_t)(int8_t)p[1]);
        return true;

    default:
        return false;
    }
}


bool PcCpu::Fast32()
{
    uint32_t lin = seg[CS].base + eip;

    // вся инструкция (до 15 байт) — внутри закэшированной страницы кода и предела CS
    if ((lin & ~0xFFFu) != fetchLin || (lin & 0xFFF) > 0xFF0 || (uint64_t)eip + 15 > seg[CS].hi)
    {
        return false;
    }

    const uint8_t* p = fetchHost + (lin & 0xFFF);
    uint8_t op = p[0];

    if (!Fast.op[op])
    {
        return false;
    }

    uint8_t op2 = 0;

    if (op == 0x0F)
    {
        op2 = p[1];

        if (!((op2 >= 0x80 && op2 <= 0x8F) || op2 == 0xB6 || op2 == 0xB7 || op2 == 0xBE || op2 == 0xBF))
        {
            return false;
        }
    }

    // LEA с регистром и C6 /1..7 — #UD: пусть разбирает Execute
    if ((op == 0x8D && (p[1] >> 6) == 3) || (op == 0xC6 && ((p[1] >> 3) & 7) != 0))
    {
        return false;
    }

    op32 = true;
    ad32 = true;
    segOverride = -1;
    repPrefix = 0;
    prefix66 = false;

    ModRM mr;

    // ADD OR ADC SBB AND SUB XOR CMP (0Fh — двухбайтовые, ниже)
    if (op < 0x40 && op != 0x0F)
    {
        int aluOp = op >> 3;

        switch (op & 7)
        {
        case 0:
        {
            eip += 1 + FastModRM(p + 1, mr);
            uint32_t res = Alu(aluOp, 8, ReadE(8, mr), Reg8(mr.reg));
            if (aluOp != 7) WriteE(8, mr, res);
            return true;
        }
        case 1:
        {
            eip += 1 + FastModRM(p + 1, mr);
            uint32_t res = Alu(aluOp, 32, ReadE(32, mr), r[mr.reg]);
            if (aluOp != 7) WriteE(32, mr, res);
            return true;
        }
        case 2:
        {
            eip += 1 + FastModRM(p + 1, mr);
            uint32_t res = Alu(aluOp, 8, Reg8(mr.reg), ReadE(8, mr));
            if (aluOp != 7) Reg8(mr.reg) = (uint8_t)res;
            return true;
        }
        case 3:
        {
            eip += 1 + FastModRM(p + 1, mr);
            uint32_t res = Alu(aluOp, 32, r[mr.reg], ReadE(32, mr));
            if (aluOp != 7) r[mr.reg] = res;
            return true;
        }
        case 4:
        {
            eip += 2;
            uint32_t res = Alu(aluOp, 8, Reg8(0), p[1]);
            if (aluOp != 7) Reg8(0) = (uint8_t)res;
            return true;
        }
        default:
        {
            eip += 5;
            uint32_t res = Alu(aluOp, 32, r[EAX], Code32(p + 1));
            if (aluOp != 7) r[EAX] = res;
            return true;
        }
        }
    }

    switch (op)
    {
    case 0x40: case 0x41: case 0x42: case 0x43:
    case 0x44: case 0x45: case 0x46: case 0x47:
        eip += 1;
        r[op & 7] = IncDec(32, r[op & 7], true);
        return true;

    case 0x48: case 0x49: case 0x4A: case 0x4B:
    case 0x4C: case 0x4D: case 0x4E: case 0x4F:
        eip += 1;
        r[op & 7] = IncDec(32, r[op & 7], false);
        return true;

    case 0x50: case 0x51: case 0x52: case 0x53:
    case 0x54: case 0x55: case 0x56: case 0x57:
        eip += 1;
        Push(32, r[op & 7]);
        return true;

    case 0x58: case 0x59: case 0x5A: case 0x5B:
    case 0x5C: case 0x5D: case 0x5E: case 0x5F:
    {
        eip += 1;
        uint32_t v = Pop(32);
        r[op & 7] = v;
        return true;
    }

    case 0x68:
        eip += 5;
        Push(32, Code32(p + 1));
        return true;

    case 0x6A:
        eip += 2;
        Push(32, (uint32_t)(int32_t)(int8_t)p[1]);
        return true;

    case 0x70: case 0x71: case 0x72: case 0x73:
    case 0x74: case 0x75: case 0x76: case 0x77:
    case 0x78: case 0x79: case 0x7A: case 0x7B:
    case 0x7C: case 0x7D: case 0x7E: case 0x7F:
        eip += 2;

        if (Cond(op & 0x0F))
        {
            JumpNear(eip + (uint32_t)(int32_t)(int8_t)p[1]);
        }

        return true;

    case 0x80:
    {
        uint32_t len = 1 + FastModRM(p + 1, mr);
        uint32_t imm = p[len];
        eip += len + 1;
        uint32_t res = Alu(mr.reg, 8, ReadE(8, mr), imm);
        if (mr.reg != 7) WriteE(8, mr, res);
        return true;
    }

    case 0x81:
    case 0x83:
    {
        uint32_t len = 1 + FastModRM(p + 1, mr);
        uint32_t imm = op == 0x81 ? Code32(p + len) : (uint32_t)(int32_t)(int8_t)p[len];
        eip += len + (op == 0x81 ? 4 : 1);
        uint32_t res = Alu(mr.reg, 32, ReadE(32, mr), imm);
        if (mr.reg != 7) WriteE(32, mr, res);
        return true;
    }

    case 0x84:
        eip += 1 + FastModRM(p + 1, mr);
        Alu(4, 8, ReadE(8, mr), Reg8(mr.reg));
        return true;

    case 0x85:
        eip += 1 + FastModRM(p + 1, mr);
        Alu(4, 32, ReadE(32, mr), r[mr.reg]);
        return true;

    case 0x88:
        eip += 1 + FastModRM(p + 1, mr);
        WriteE(8, mr, Reg8(mr.reg));
        return true;

    case 0x89:
        eip += 1 + FastModRM(p + 1, mr);
        WriteE(32, mr, r[mr.reg]);
        return true;

    case 0x8A:
        eip += 1 + FastModRM(p + 1, mr);
        Reg8(mr.reg) = (uint8_t)ReadE(8, mr);
        return true;

    case 0x8B:
        eip += 1 + FastModRM(p + 1, mr);
        r[mr.reg] = ReadE(32, mr);
        return true;

    case 0x8D:
        eip += 1 + FastModRM(p + 1, mr);
        r[mr.reg] = mr.off;
        return true;

    case 0x90:
        eip += 1;
        return true;

    case 0x99:
        eip += 1;
        r[EDX] = (r[EAX] & 0x80000000u) ? 0xFFFFFFFFu : 0;
        return true;

    case 0xA1:
        eip += 5;
        r[EAX] = Rd32(DS, Code32(p + 1));
        return true;

    case 0xA3:
        eip += 5;
        Wr32(DS, Code32(p + 1), r[EAX]);
        return true;

    case 0xB8: case 0xB9: case 0xBA: case 0xBB:
    case 0xBC: case 0xBD: case 0xBE: case 0xBF:
        eip += 5;
        r[op & 7] = Code32(p + 1);
        return true;

    case 0xC1:
    {
        uint32_t len = 1 + FastModRM(p + 1, mr);
        uint32_t count = p[len];
        eip += len + 1;
        WriteE(32, mr, Shift(mr.reg, 32, ReadE(32, mr), count));
        return true;
    }

    case 0xC2:
    {
        uint16_t imm = (uint16_t)(p[1] | (p[2] << 8));
        eip += 3;
        uint32_t target = Pop(32);
        SetSp(Sp() + imm);
        JumpNear(target);
        return true;
    }

    case 0xC3:
        eip += 1;
        JumpNear(Pop(32));
        return true;

    case 0xC6:
    {
        uint32_t len = 1 + FastModRM(p + 1, mr);
        uint8_t imm = p[len];
        eip += len + 1;
        WriteE(8, mr, imm);
        return true;
    }

    case 0xC7:
    {
        uint32_t len = 1 + FastModRM(p + 1, mr);
        uint32_t imm = Code32(p + len);
        eip += len + 4;
        WriteE(32, mr, imm);
        return true;
    }

    case 0xD1:
    case 0xD3:
        eip += 1 + FastModRM(p + 1, mr);
        WriteE(32, mr, Shift(mr.reg, 32, ReadE(32, mr), op == 0xD1 ? 1 : Reg8(1)));
        return true;

    case 0xE8:
    {
        eip += 5;
        uint32_t target = eip + Code32(p + 1);
        Push(32, eip);
        JumpNear(target);
        return true;
    }

    case 0xE9:
        eip += 5;
        JumpNear(eip + Code32(p + 1));
        return true;

    case 0xEB:
        eip += 2;
        JumpNear(eip + (uint32_t)(int32_t)(int8_t)p[1]);
        return true;

    case 0xF6:
        // непосредственный операнд TEST Group3 выберет сам (eip — сразу за ModRM)
        eip += 1 + FastModRM(p + 1, mr);
        Group3(8, mr);
        return true;

    case 0xF7:
        eip += 1 + FastModRM(p + 1, mr);
        Group3(32, mr);
        return true;

    case 0xFF:
        eip += 1 + FastModRM(p + 1, mr);
        Group5(32, mr);
        return true;

    case 0x0F:
        if (op2 >= 0x80 && op2 <= 0x8F)
        {
            eip += 6;

            if (Cond(op2 & 0x0F))
            {
                JumpNear(eip + Code32(p + 2));
            }

            return true;
        }
        else
        {
            eip += 2 + FastModRM(p + 2, mr);

            int srcBits = (op2 & 1) ? 16 : 8;
            uint32_t v = ReadE(srcBits, mr);

            if (op2 >= 0xBE)
            {
                v = (uint32_t)SignExtend(v, srcBits);
            }

            r[mr.reg] = v;
            return true;
        }

    default:
        return false;
    }
}


// ============================================================
// Однобайтовые опкоды
// ============================================================

// отладка: задана ли точка останова DIMOBOX_BPRVA (тогда быстрые пути интерпретатора выключены)
bool PcDebugBpOn()
{
    char* v = nullptr;
    size_t len = 0;
    _dupenv_s(&v, &len, "DIMOBOX_BPRVA");
    bool on = v != nullptr;
    free(v);
    return on;
}


void PcCpu::Execute()
{
    if ((efer & EferLma) && seg[CS].code64)
    {
        Execute64();
        return;
    }


    op32 = seg[CS].big;
    ad32 = seg[CS].big;
    segOverride = -1;
    repPrefix = 0;
    prefix66 = false;

    // SMP: транзакция LOCK живёт одну команду
    if (lockTx)
    {
        lockTx = false;
        lockHost = nullptr;
    }

    if (pcTrace)
    {
        historyCs[historyIndex & 4095] = seg[CS].sel;
        historyEip[historyIndex & 4095] = eip;
        historyIndex++;

        // отладка: DIMOBOX_BPRVA=<модуль.pdb>:<rva hex> — точка останова (только интерпретатор, jit=0): журнал и цепочка вызовов
        static const std::string bpWant = []()
        {
            char* v = nullptr;
            size_t len = 0;
            _dupenv_s(&v, &len, "DIMOBOX_BPRVA");
            std::string s = v ? v : "";
            free(v);
            size_t colon = s.find(':');
            return colon == std::string::npos ? std::string() : "+" + s.substr(colon + 1) + " " + s.substr(0, colon);
        }();
        static int bpHits = 0;

        if (!bpWant.empty() && bpHits < 8 && (cr0 & 0x80000000u))
        {
            static const uint32_t bpLow = (uint32_t)strtoul(bpWant.c_str() + 1, nullptr, 16) & 0xFFF;
            uint32_t lin = seg[CS].base + eip;

            // адреса, уже проверенные и не подошедшие (поиск модуля дорогой)
            static std::unordered_set<uint32_t> bpMiss;

            if ((lin & 0xFFF) == bpLow && lin >= 0x80000000u && !bpMiss.count(lin) && (DebugModule(lin) == bpWant || (bpMiss.insert(lin), false)))
            {
                bpHits++;
                std::fprintf(pcTrace, "breakpoint %s at %08X eax=%08X ecx=%08X edx=%08X esp=%08X ebp=%08X\n", bpWant.c_str(), lin,
                    r[EAX], r[ECX], r[EDX], r[ESP], r[EBP]);
                startEip = eip;
                DumpHistory("breakpoint");
            }
        }
    }

    if (traceSteps && pcTrace)
    {
        traceSteps--;

        // байты кода — из кэша выборки, если страница кода уже там
        uint32_t lin = seg[CS].base + eip;
        uint8_t code[4] = {};

        if ((lin & ~0xFFFu) == fetchLin && (lin & 0xFFF) <= 0xFFC)
        {
            std::memcpy(code, fetchHost + (lin & 0xFFF), 4);
        }

        std::fprintf(pcTrace, "step %04X:%08X %02X %02X %02X %02X  eax=%08X ebx=%08X ecx=%08X edx=%08X esi=%08X edi=%08X ds=%04X es=%04X fl=%08X\n",
            seg[CS].sel, eip, code[0], code[1], code[2], code[3], r[EAX], r[EBX], r[ECX], r[EDX], r[ESI], r[EDI], seg[DS].sel,
            seg[ES].sel, eflags);
    }

    uint8_t op = 0;

    for (int count = 0; ; count++)
    {
        if (count >= 15)
        {
            GP(0);
        }

        op = Fetch8();

        switch (op)
        {
        case 0x26: segOverride = ES; continue;
        case 0x2E: segOverride = CS; continue;
        case 0x36: segOverride = SS; continue;
        case 0x3E: segOverride = DS; continue;
        case 0x64: segOverride = FS; continue;
        case 0x65: segOverride = GS; continue;
        case 0x66: op32 = !seg[CS].big; prefix66 = true; continue;
        case 0x67: ad32 = !seg[CS].big; continue;
        case 0xF0: lockTx = smp; continue;
        case 0xF2:
        case 0xF3: repPrefix = op; continue;
        default: break;
        }

        break;
    }

    int osz = op32 ? 32 : 16;
    uint32_t obytes = (uint32_t)osz / 8;


    // ADD OR ADC SBB AND SUB XOR CMP: формы 0..5
    if (op < 0x40 && (op & 7) < 6)
    {
        int aluOp = op >> 3;

        switch (op & 7)
        {
        case 0:
        {
            ModRM mr;
            DecodeModRM(mr);
            uint32_t res = Alu(aluOp, 8, ReadE(8, mr), Reg8(mr.reg));
            if (aluOp != 7) WriteE(8, mr, res);
            return;
        }
        case 1:
        {
            ModRM mr;
            DecodeModRM(mr);
            uint32_t res = Alu(aluOp, osz, ReadE(osz, mr), GetReg(osz, mr.reg));
            if (aluOp != 7) WriteE(osz, mr, res);
            return;
        }
        case 2:
        {
            ModRM mr;
            DecodeModRM(mr);
            uint32_t res = Alu(aluOp, 8, Reg8(mr.reg), ReadE(8, mr));
            if (aluOp != 7) Reg8(mr.reg) = (uint8_t)res;
            return;
        }
        case 3:
        {
            ModRM mr;
            DecodeModRM(mr);
            uint32_t res = Alu(aluOp, osz, GetReg(osz, mr.reg), ReadE(osz, mr));
            if (aluOp != 7) SetReg(osz, mr.reg, res);
            return;
        }
        case 4:
        {
            uint32_t res = Alu(aluOp, 8, Reg8(0), Fetch8());
            if (aluOp != 7) Reg8(0) = (uint8_t)res;
            return;
        }
        default:
        {
            uint32_t res = Alu(aluOp, osz, GetReg(osz, EAX), FetchN(osz));
            if (aluOp != 7) SetReg(osz, EAX, res);
            return;
        }
        }
    }


    switch (op)
    {
    // ---- сегментные регистры на стеке ----
    case 0x06: Push(osz, seg[ES].sel); return;
    case 0x0E: Push(osz, seg[CS].sel); return;
    case 0x16: Push(osz, seg[SS].sel); return;
    case 0x1E: Push(osz, seg[DS].sel); return;

    case 0x07:
    case 0x17:
    case 0x1F:
    {
        int s = op == 0x07 ? ES : (op == 0x17 ? SS : DS);

        bool big = seg[SS].big;
        uint32_t sp = Sp() + obytes;
        uint16_t v = (uint16_t)StackPeek(osz, 0);

        LoadSeg(s, v);

        if (big)
        {
            r[ESP] = sp;
        }
        else
        {
            SetReg16(ESP, (uint16_t)sp);
        }

        return;
    }

    case 0x0F:
        Execute0F();
        return;

    // ---- десятичная коррекция ----
    case 0x27:      // DAA
    {
        uint8_t al = Reg8(0);
        bool oldCf = Flag(FlagCF);
        bool cf = false;
        bool af = false;

        if ((al & 0x0F) > 9 || Flag(FlagAF))
        {
            cf = oldCf || al > 0xF9;
            al = (uint8_t)(al + 6);
            af = true;
        }

        if (Reg8(0) > 0x99 || oldCf)
        {
            al = (uint8_t)(al + 0x60);
            cf = true;
        }

        Reg8(0) = al;
        SetSZP(8, al);
        SetFlag(FlagCF, cf);
        SetFlag(FlagAF, af);
        return;
    }

    case 0x2F:      // DAS
    {
        uint8_t al = Reg8(0);
        uint8_t oldAl = al;
        bool oldCf = Flag(FlagCF);
        bool cf = false;
        bool af = false;

        if ((al & 0x0F) > 9 || Flag(FlagAF))
        {
            cf = oldCf || al < 6;
            al = (uint8_t)(al - 6);
            af = true;
        }

        if (oldAl > 0x99 || oldCf)
        {
            al = (uint8_t)(al - 0x60);
            cf = true;
        }

        Reg8(0) = al;
        SetSZP(8, al);
        SetFlag(FlagCF, cf);
        SetFlag(FlagAF, af);
        return;
    }

    case 0x37:      // AAA
    case 0x3F:      // AAS
    {
        bool adjust = (Reg8(0) & 0x0F) > 9 || Flag(FlagAF);

        if (adjust)
        {
            if (op == 0x37)
            {
                SetReg16(EAX, (uint16_t)((r[EAX] & 0xFFFF) + 0x106));
            }
            else
            {
                Reg8(0) = (uint8_t)(Reg8(0) - 6);
                Reg8(4) = (uint8_t)(Reg8(4) - 1);
            }
        }

        Reg8(0) &= 0x0F;
        SetFlag(FlagCF, adjust);
        SetFlag(FlagAF, adjust);
        return;
    }

    // ---- INC/DEC/PUSH/POP регистр ----
    case 0x40: case 0x41: case 0x42: case 0x43:
    case 0x44: case 0x45: case 0x46: case 0x47:
        SetReg(osz, op & 7, IncDec(osz, GetReg(osz, op & 7), true));
        return;

    case 0x48: case 0x49: case 0x4A: case 0x4B:
    case 0x4C: case 0x4D: case 0x4E: case 0x4F:
        SetReg(osz, op & 7, IncDec(osz, GetReg(osz, op & 7), false));
        return;

    case 0x50: case 0x51: case 0x52: case 0x53:
    case 0x54: case 0x55: case 0x56: case 0x57:
        Push(osz, GetReg(osz, op & 7));
        return;

    case 0x58: case 0x59: case 0x5A: case 0x5B:
    case 0x5C: case 0x5D: case 0x5E: case 0x5F:
    {
        uint32_t v = Pop(osz);

        SetReg(osz, op & 7, v);
        return;
    }

    case 0x60:      // PUSHA
    {
        uint32_t frame[8] =
        {
            GetReg(osz, EAX), GetReg(osz, ECX), GetReg(osz, EDX), GetReg(osz, EBX),
            GetReg(osz, ESP), GetReg(osz, EBP), GetReg(osz, ESI), GetReg(osz, EDI)
        };

        r[ESP] = PushFrame(seg[SS], r[ESP], osz, frame, 8, UserAccess());
        return;
    }

    case 0x61:      // POPA
    {
        uint32_t v[8];

        for (int i = 0; i < 8; i++)
        {
            v[i] = StackPeek(osz, (uint32_t)i * obytes);
        }

        SetReg(osz, EDI, v[0]);
        SetReg(osz, ESI, v[1]);
        SetReg(osz, EBP, v[2]);
        SetReg(osz, EBX, v[4]);
        SetReg(osz, EDX, v[5]);
        SetReg(osz, ECX, v[6]);
        SetReg(osz, EAX, v[7]);

        SetSp(Sp() + 8 * obytes);
        return;
    }

    case 0x62:      // BOUND
    {
        ModRM mr;
        DecodeModRM(mr);

        if (mr.isReg)
        {
            UD();
        }

        int64_t lower = SignExtend(RdN(osz, mr.seg, mr.off), osz);
        int64_t upper = SignExtend(RdN(osz, mr.seg, mr.off + obytes), osz);
        int64_t index = SignExtend(GetReg(osz, mr.reg), osz);

        if (index < lower || index > upper)
        {
            Fault(5);
        }

        return;
    }

    case 0x63:      // ARPL
    {
        if (!ProtectedMode() || V86())
        {
            // #UD без исключения C++: VMM Windows 9x ставит ARPL ловушкой в код V86 и ловит её
            // десятки тысяч раз в секунду, а раскрутка стека C++ на каждую стоила микросекунды
            eip = startEip;
            DeliverException(PcFault{ 6, false, 0 });
            return;
        }

        ModRM mr;
        DecodeModRM(mr);

        uint32_t dst = ReadE(16, mr);
        uint32_t src = r[mr.reg] & 0xFFFF;

        if ((dst & 3) < (src & 3))
        {
            WriteE(16, mr, (dst & ~3u) | (src & 3));
            SetFlag(FlagZF, true);
        }
        else
        {
            SetFlag(FlagZF, false);
        }

        return;
    }

    case 0x68:
        Push(osz, FetchN(osz));
        return;

    case 0x6A:
        Push(osz, (uint32_t)(int32_t)(int8_t)Fetch8());
        return;

    case 0x69:      // IMUL Gv, Ev, Iv
    case 0x6B:      // IMUL Gv, Ev, Ib
    {
        ModRM mr;
        DecodeModRM(mr);

        int64_t a = SignExtend(ReadE(osz, mr), osz);
        int64_t b = op == 0x69 ? SignExtend(FetchN(osz), osz) : (int8_t)Fetch8();
        int64_t p = a * b;

        uint32_t res = (uint32_t)p & Mask(osz);
        bool overflow = p != SignExtend(res, osz);

        SetReg(osz, mr.reg, res);
        SetSZP(osz, res);
        SetFlag(FlagCF, overflow);
        SetFlag(FlagOF, overflow);
        return;
    }

    case 0x6C: case 0x6D: case 0x6E: case 0x6F:
        StringOp(op);
        return;

    // ---- короткие условные переходы ----
    case 0x70: case 0x71: case 0x72: case 0x73:
    case 0x74: case 0x75: case 0x76: case 0x77:
    case 0x78: case 0x79: case 0x7A: case 0x7B:
    case 0x7C: case 0x7D: case 0x7E: case 0x7F:
    {
        int8_t d = (int8_t)Fetch8();

        if (Cond(op & 0x0F))
        {
            JumpNear(eip + (uint32_t)(int32_t)d);
        }

        return;
    }

    // ---- группа 1: ALU с непосредственным операндом ----
    case 0x80:
    case 0x82:
    {
        ModRM mr;
        DecodeModRM(mr);
        uint32_t imm = Fetch8();
        uint32_t res = Alu(mr.reg, 8, ReadE(8, mr), imm);
        if (mr.reg != 7) WriteE(8, mr, res);
        return;
    }

    case 0x81:
    case 0x83:
    {
        ModRM mr;
        DecodeModRM(mr);
        uint32_t imm = op == 0x81 ? FetchN(osz) : (uint32_t)(int32_t)(int8_t)Fetch8();
        uint32_t res = Alu(mr.reg, osz, ReadE(osz, mr), imm);
        if (mr.reg != 7) WriteE(osz, mr, res);
        return;
    }

    case 0x84:
    {
        ModRM mr;
        DecodeModRM(mr);
        Alu(4, 8, ReadE(8, mr), Reg8(mr.reg));
        return;
    }

    case 0x85:
    {
        ModRM mr;
        DecodeModRM(mr);
        Alu(4, osz, ReadE(osz, mr), GetReg(osz, mr.reg));
        return;
    }

    case 0x86:
    {
        ModRM mr;
        DecodeModRM(mr);
        lockTx = smp && !mr.isReg;      // XCHG с памятью — всегда атомарный
        uint32_t a = ReadE(8, mr);
        WriteE(8, mr, Reg8(mr.reg));
        Reg8(mr.reg) = (uint8_t)a;
        return;
    }

    case 0x87:
    {
        ModRM mr;
        DecodeModRM(mr);
        lockTx = smp && !mr.isReg;
        uint32_t a = ReadE(osz, mr);
        WriteE(osz, mr, GetReg(osz, mr.reg));
        SetReg(osz, mr.reg, a);
        return;
    }

    // ---- MOV ----
    case 0x88:
    {
        ModRM mr;
        DecodeModRM(mr);
        WriteE(8, mr, Reg8(mr.reg));
        return;
    }

    case 0x89:
    {
        ModRM mr;
        DecodeModRM(mr);
        WriteE(osz, mr, GetReg(osz, mr.reg));
        return;
    }

    case 0x8A:
    {
        ModRM mr;
        DecodeModRM(mr);
        Reg8(mr.reg) = (uint8_t)ReadE(8, mr);
        return;
    }

    case 0x8B:
    {
        ModRM mr;
        DecodeModRM(mr);
        SetReg(osz, mr.reg, ReadE(osz, mr));
        return;
    }

    case 0x8C:      // MOV Ev, Sreg
    {
        ModRM mr;
        DecodeModRM(mr);

        if (mr.reg > 5)
        {
            UD();
        }

        if (mr.isReg)
        {
            SetReg(osz, mr.rm, seg[mr.reg].sel);
        }
        else
        {
            Wr16(mr.seg, mr.off, seg[mr.reg].sel);
        }

        return;
    }

    case 0x8D:      // LEA
    {
        ModRM mr;
        DecodeModRM(mr);

        if (mr.isReg)
        {
            UD();
        }

        SetReg(osz, mr.reg, mr.off);
        return;
    }

    case 0x8E:      // MOV Sreg, Ew
    {
        ModRM mr;
        DecodeModRM(mr);

        if (mr.reg == CS || mr.reg > 5)
        {
            UD();
        }

        LoadSeg(mr.reg, (uint16_t)ReadE(16, mr));
        return;
    }

    case 0x8F:      // POP Ev: адрес считается уже после снятия со стека
    {
        uint32_t v = StackPeek(osz, 0);

        SetSp(Sp() + obytes);

        ModRM mr;
        DecodeModRM(mr);

        WriteE(osz, mr, v);
        return;
    }

    case 0x90:
        // PAUSE при нескольких процессорах: отдать ядро хоста — раз в 16 команд (sched_yield — системный вызов;
        // на каждую PAUSE он давал ~3% времени загрузки Win10 на телефоне, а свободное ядро у второго ЦП обычно есть)
        if (smp && repPrefix == 0xF3 && (++pauseSpins & 15) == 0)
        {
            std::this_thread::yield();
        }
        return;

    case 0x91: case 0x92: case 0x93:
    case 0x94: case 0x95: case 0x96: case 0x97:
    {
        uint32_t a = GetReg(osz, EAX);

        SetReg(osz, EAX, GetReg(osz, op & 7));
        SetReg(osz, op & 7, a);
        return;
    }

    case 0x98:      // CBW / CWDE
        if (op32)
        {
            r[EAX] = (uint32_t)(int32_t)(int16_t)(r[EAX] & 0xFFFF);
        }
        else
        {
            SetReg16(EAX, (uint16_t)(int16_t)(int8_t)Reg8(0));
        }
        return;

    case 0x99:      // CWD / CDQ
        if (op32)
        {
            r[EDX] = (r[EAX] & 0x80000000) ? 0xFFFFFFFF : 0;
        }
        else
        {
            SetReg16(EDX, (r[EAX] & 0x8000) ? 0xFFFF : 0);
        }
        return;

    case 0x9A:      // CALL far ptr
    {
        uint32_t off = FetchN(osz);
        uint16_t sel = Fetch16();

        JumpFar(sel, off, true, osz);
        return;
    }

    case 0x9B:      // WAIT
        if ((cr0 & (Cr0MP | Cr0TS)) == (Cr0MP | Cr0TS))
        {
            Fault(7);
        }

        FpuCheckPending();
        return;

    case 0x9C:      // PUSHF
        if (V86() && Iopl() < 3)
        {
            GP(0);
        }

        Push(osz, GetFlags() & ~(FlagRF | FlagVM));
        return;

    case 0x9D:      // POPF
    {
        uint32_t v = StackPeek(osz, 0);

        PopFlagsChecked(osz, v);

        SetSp(Sp() + obytes);
        return;
    }

    case 0x9E:      // SAHF
        eflags = (eflags & ~0xD5u) | (Reg8(4) & 0xD5u) | 2;
        return;

    case 0x9F:      // LAHF
        Reg8(4) = (uint8_t)((eflags & 0xD5) | 2);
        return;

    // ---- MOV с прямым адресом ----
    case 0xA0: case 0xA1: case 0xA2: case 0xA3:
    {
        uint32_t off = ad32 ? Fetch32() : Fetch16();
        int s = segOverride >= 0 ? segOverride : DS;

        switch (op)
        {
        case 0xA0: Reg8(0) = Rd8(s, off); break;
        case 0xA1: SetReg(osz, EAX, RdN(osz, s, off)); break;
        case 0xA2: Wr8(s, off, Reg8(0)); break;
        default: WrN(osz, s, off, GetReg(osz, EAX)); break;
        }

        return;
    }

    case 0xA4: case 0xA5: case 0xA6: case 0xA7:
    case 0xAA: case 0xAB: case 0xAC: case 0xAD:
    case 0xAE: case 0xAF:
        StringOp(op);
        return;

    case 0xA8:
        Alu(4, 8, Reg8(0), Fetch8());
        return;

    case 0xA9:
        Alu(4, osz, GetReg(osz, EAX), FetchN(osz));
        return;

    case 0xB0: case 0xB1: case 0xB2: case 0xB3:
    case 0xB4: case 0xB5: case 0xB6: case 0xB7:
        Reg8(op & 7) = Fetch8();
        return;

    case 0xB8: case 0xB9: case 0xBA: case 0xBB:
    case 0xBC: case 0xBD: case 0xBE: case 0xBF:
        SetReg(osz, op & 7, FetchN(osz));
        return;

    // ---- сдвиги ----
    case 0xC0:
    {
        ModRM mr;
        DecodeModRM(mr);
        uint32_t count = Fetch8();
        WriteE(8, mr, Shift(mr.reg, 8, ReadE(8, mr), count));
        return;
    }

    case 0xC1:
    {
        ModRM mr;
        DecodeModRM(mr);
        uint32_t count = Fetch8();
        WriteE(osz, mr, Shift(mr.reg, osz, ReadE(osz, mr), count));
        return;
    }

    case 0xD0:
    case 0xD2:
    {
        ModRM mr;
        DecodeModRM(mr);
        uint32_t count = op == 0xD0 ? 1 : Reg8(1);
        WriteE(8, mr, Shift(mr.reg, 8, ReadE(8, mr), count));
        return;
    }

    case 0xD1:
    case 0xD3:
    {
        ModRM mr;
        DecodeModRM(mr);
        uint32_t count = op == 0xD1 ? 1 : Reg8(1);
        WriteE(osz, mr, Shift(mr.reg, osz, ReadE(osz, mr), count));
        return;
    }

    // ---- возвраты ----
    case 0xC2:
    {
        uint16_t imm = Fetch16();
        uint32_t target = Pop(osz);

        SetSp(Sp() + imm);
        JumpNear(target);
        return;
    }

    case 0xC3:
        JumpNear(Pop(osz));
        return;

    case 0xC4:
        LoadFarPointer(ES);
        return;

    case 0xC5:
        LoadFarPointer(DS);
        return;

    case 0xC6:
    {
        ModRM mr;
        DecodeModRM(mr);
        WriteE(8, mr, Fetch8());
        return;
    }

    case 0xC7:
    {
        ModRM mr;
        DecodeModRM(mr);
        WriteE(osz, mr, FetchN(osz));
        return;
    }

    case 0xC8:
        Enter();
        return;

    case 0xC9:      // LEAVE
    {
        SetSp(seg[SS].big ? r[EBP] : (r[EBP] & 0xFFFF));

        uint32_t v = Pop(osz);

        SetReg(osz, EBP, v);
        return;
    }

    case 0xCA:
        RetFar(osz, Fetch16());
        return;

    case 0xCB:
        RetFar(osz, 0);
        return;

    // ---- прерывания ----
    case 0xCC:
        Interrupt(3, IntSource::Software, false, 0);
        return;

    case 0xCD:
        Interrupt(Fetch8(), IntSource::Software, false, 0);
        return;

    case 0xCE:
        if (Flag(FlagOF))
        {
            Interrupt(4, IntSource::Software, false, 0);
        }
        return;

    case 0xCF:
        Iret(osz);
        return;

    case 0xD4:      // AAM
    {
        uint8_t base = Fetch8();

        if (base == 0)
        {
            Fault(0);
        }

        uint8_t al = Reg8(0);

        Reg8(4) = (uint8_t)(al / base);
        Reg8(0) = (uint8_t)(al % base);
        SetSZP(8, Reg8(0));
        return;
    }

    case 0xD5:      // AAD
    {
        uint8_t base = Fetch8();

        Reg8(0) = (uint8_t)(Reg8(0) + Reg8(4) * base);
        Reg8(4) = 0;
        SetSZP(8, Reg8(0));
        return;
    }

    case 0xD6:      // SALC
        Reg8(0) = Flag(FlagCF) ? 0xFF : 0;
        return;

    case 0xD7:      // XLAT
    {
        int s = segOverride >= 0 ? segOverride : DS;
        uint32_t off = (ad32 ? r[EBX] : (r[EBX] & 0xFFFF)) + Reg8(0);

        if (!ad32)
        {
            off &= 0xFFFF;
        }

        Reg8(0) = Rd8(s, off);
        return;
    }

    case 0xD8: case 0xD9: case 0xDA: case 0xDB:
    case 0xDC: case 0xDD: case 0xDE: case 0xDF:
        Fpu(op);
        return;

    // ---- циклы ----
    case 0xE0:
    case 0xE1:
    case 0xE2:
    {
        int8_t d = (int8_t)Fetch8();
        uint32_t amask = ad32 ? 0xFFFFFFFF : 0xFFFF;
        uint32_t count = ((r[ECX] & amask) - 1) & amask;

        r[ECX] = (r[ECX] & ~amask) | count;

        bool take = count != 0;

        if (op == 0xE0)
        {
            take = take && !Flag(FlagZF);
        }
        else if (op == 0xE1)
        {
            take = take && Flag(FlagZF);
        }

        if (take)
        {
            JumpNear(eip + (uint32_t)(int32_t)d);
        }

        return;
    }

    case 0xE3:      // JCXZ / JECXZ
    {
        int8_t d = (int8_t)Fetch8();
        uint32_t count = ad32 ? r[ECX] : (r[ECX] & 0xFFFF);

        if (count == 0)
        {
            JumpNear(eip + (uint32_t)(int32_t)d);
        }

        return;
    }

    // ---- порты ----
    case 0xE4:
        Reg8(0) = (uint8_t)IoIn(Fetch8(), 1);
        return;

    case 0xE5:
        SetReg(osz, EAX, IoIn(Fetch8(), (int)obytes));
        return;

    case 0xE6:
        IoOut(Fetch8(), Reg8(0), 1);
        return;

    case 0xE7:
        IoOut(Fetch8(), GetReg(osz, EAX), (int)obytes);
        return;

    case 0xEC:
        Reg8(0) = (uint8_t)IoIn((uint16_t)r[EDX], 1);
        return;

    case 0xED:
        if (Backdoor((uint16_t)r[EDX], (int)obytes)) return;
        SetReg(osz, EAX, IoIn((uint16_t)r[EDX], (int)obytes));
        return;

    case 0xEE:
        IoOut((uint16_t)r[EDX], Reg8(0), 1);
        return;

    case 0xEF:
        IoOut((uint16_t)r[EDX], GetReg(osz, EAX), (int)obytes);
        return;

    // ---- переходы и вызовы ----
    case 0xE8:
    {
        uint32_t d = op32 ? Fetch32() : (uint32_t)(int32_t)(int16_t)Fetch16();
        uint32_t target = eip + d;

        Push(osz, eip);
        JumpNear(target);
        return;
    }

    case 0xE9:
    {
        uint32_t d = op32 ? Fetch32() : (uint32_t)(int32_t)(int16_t)Fetch16();

        JumpNear(eip + d);
        return;
    }

    case 0xEA:
    {
        uint32_t off = FetchN(osz);
        uint16_t sel = Fetch16();

        JumpFar(sel, off, false, osz);
        return;
    }

    case 0xEB:
    {
        int8_t d = (int8_t)Fetch8();

        JumpNear(eip + (uint32_t)(int32_t)d);
        return;
    }

    case 0xF1:      // INT1 (ICEBP)
        Interrupt(1, IntSource::Exception, false, 0);
        return;

    case 0xF4:      // HLT
        if (ProtectedMode() && cpl != 0)
        {
            GP(0);
        }

        halted = true;
        return;

    case 0xF5:
        SetFlag(FlagCF, !Flag(FlagCF));
        return;

    case 0xF6:
    {
        ModRM mr;
        DecodeModRM(mr);
        Group3(8, mr);
        return;
    }

    case 0xF7:
    {
        ModRM mr;
        DecodeModRM(mr);
        Group3(osz, mr);
        return;
    }

    case 0xF8: SetFlag(FlagCF, false); return;
    case 0xF9: SetFlag(FlagCF, true); return;

    case 0xFA:      // CLI
    case 0xFB:      // STI
    {
        if (ProtectedMode() && (V86() ? Iopl() < 3 : cpl > Iopl()))
        {
            GP(0);
        }

        if (op == 0xFA)
        {
            SetFlag(FlagIF, false);
        }
        else
        {
            if (!Flag(FlagIF))
            {
                inhibitNext = true;
            }

            SetFlag(FlagIF, true);
        }

        return;
    }

    case 0xFC: SetFlag(FlagDF, false); return;
    case 0xFD: SetFlag(FlagDF, true); return;

    case 0xFE:
    {
        ModRM mr;
        DecodeModRM(mr);

        if (mr.reg > 1)
        {
            UD();
        }

        WriteE(8, mr, IncDec(8, ReadE(8, mr), mr.reg == 0));
        return;
    }

    case 0xFF:
    {
        ModRM mr;
        DecodeModRM(mr);
        Group5(osz, mr);
        return;
    }

    default:
        UD();
    }
}



// ============================================================
// Двухбайтовые опкоды 0F xx
// ============================================================

void PcCpu::Execute0F()
{
    uint8_t op = Fetch8();

    int osz = op32 ? 32 : 16;

    if (ExecuteSse(op))
    {
        return;
    }

    switch (op)
    {
    case 0x00:
    {
        ModRM mr;
        DecodeModRM(mr);
        Group6(mr);
        return;
    }

    case 0x01:
    {
        ModRM mr;
        DecodeModRM(mr);
        Group7(mr);
        return;
    }

    case 0x02:
        Lar(false);
        return;

    case 0x03:
        Lar(true);
        return;

    case 0x06:      // CLTS
        RequireCpl0();
        cr0 &= ~Cr0TS;
        return;

    case 0x08:      // INVD
    case 0x09:      // WBINVD
        RequireCpl0();
        return;

    case 0x0B:      // UD2
        UD();

    case 0x1F:      // NOP Ev
    {
        ModRM mr;
        DecodeModRM(mr);
        return;
    }

    case 0x20:
    case 0x22:
    {
        uint8_t b = Fetch8();

        MovCr(op == 0x22, (b >> 3) & 7, b & 7);
        return;
    }

    case 0x21:
    case 0x23:
    {
        uint8_t b = Fetch8();
        int index = (b >> 3) & 7;

        RequireCpl0();

        if (index == 4 || index == 5)
        {
            index += 2;
        }

        if (op == 0x21)
        {
            r[b & 7] = dr[index];
        }
        else
        {
            dr[index] = r[b & 7];
        }

        return;
    }

    case 0x30:      // WRMSR
        RequireCpl0();
        WriteMsr(r[ECX], ((uint64_t)r[EDX] << 32) | r[EAX]);
        return;

    case 0x31:      // RDTSC
        if (!m.config.tscEnabled) UD();
        if ((cr4 & Cr4TSD) && ProtectedMode() && (cpl != 0 || V86()))
        {
            GP(0);
        }

        {
            uint64_t t = ReadTsc();

            r[EAX] = (uint32_t)t;
            r[EDX] = (uint32_t)(t >> 32);
        }
        return;

    case 0x32:      // RDMSR
    {
        RequireCpl0();

        uint64_t v = ReadMsr(r[ECX]);

        r[EAX] = (uint32_t)v;
        r[EDX] = (uint32_t)(v >> 32);
        return;
    }

    case 0x33:      // RDPMC: счётчиков производительности нет, читаются нули
        if ((!(cr4 & Cr4PCE) && cpl != 0 && ProtectedMode()) || r[ECX] > 1)
        {
            GP(0);
        }

        r[EAX] = 0;
        r[EDX] = 0;
        return;

    case 0x34:      // SYSENTER
        Sysenter();
        return;

    case 0x35:      // SYSEXIT
        Sysexit();
        return;

    case 0xAE:      // FXSAVE, FXRSTOR, LDMXCSR, STMXCSR, барьеры памяти
    {
        ModRM mr;
        DecodeModRM(mr);

        if (mr.isReg)
        {
            // LFENCE, MFENCE, SFENCE: память и так упорядочена
            if (mr.reg < 5)
            {
                UD();
            }

            return;
        }

        switch (mr.reg)
        {
        case 0: FxSave(mr); return;
        case 1: FxRestore(mr); return;
        case 2:
        {
            uint32_t v = Rd32(mr.seg, mr.off);

            if (v & 0xFFFF0000u)
            {
                GP(0);
            }

            mxcsr = v;
            return;
        }
        case 3: Wr32(mr.seg, mr.off, mxcsr); return;
        case 7: return;     // CLFLUSH
        default: UD();
        }
    }

    case 0x40: case 0x41: case 0x42: case 0x43:
    case 0x44: case 0x45: case 0x46: case 0x47:
    case 0x48: case 0x49: case 0x4A: case 0x4B:
    case 0x4C: case 0x4D: case 0x4E: case 0x4F:
    {
        ModRM mr;
        DecodeModRM(mr);

        uint32_t v = ReadE(osz, mr);

        if (Cond(op & 0x0F))
        {
            SetReg(osz, mr.reg, v);
        }

        return;
    }

    case 0x80: case 0x81: case 0x82: case 0x83:
    case 0x84: case 0x85: case 0x86: case 0x87:
    case 0x88: case 0x89: case 0x8A: case 0x8B:
    case 0x8C: case 0x8D: case 0x8E: case 0x8F:
    {
        uint32_t d = op32 ? Fetch32() : (uint32_t)(int32_t)(int16_t)Fetch16();

        if (Cond(op & 0x0F))
        {
            JumpNear(eip + d);
        }

        return;
    }

    case 0x90: case 0x91: case 0x92: case 0x93:
    case 0x94: case 0x95: case 0x96: case 0x97:
    case 0x98: case 0x99: case 0x9A: case 0x9B:
    case 0x9C: case 0x9D: case 0x9E: case 0x9F:
    {
        ModRM mr;
        DecodeModRM(mr);
        WriteE(8, mr, Cond(op & 0x0F) ? 1 : 0);
        return;
    }

    case 0xA0: Push(osz, seg[FS].sel); return;
    case 0xA8: Push(osz, seg[GS].sel); return;

    case 0xA1:
    case 0xA9:
    {
        uint16_t v = (uint16_t)StackPeek(osz, 0);

        LoadSeg(op == 0xA1 ? FS : GS, v);

        SetSp(Sp() + (uint32_t)osz / 8);
        return;
    }

    case 0xA2:
        Cpuid();
        return;

    case 0xA3: case 0xAB: case 0xB3: case 0xBB:
    {
        ModRM mr;
        DecodeModRM(mr);

        int kind = op == 0xA3 ? 0 : (op == 0xAB ? 1 : (op == 0xB3 ? 2 : 3));

        BitOp(kind, osz, mr, GetReg(osz, mr.reg), true);
        return;
    }

    case 0xBA:
    {
        ModRM mr;
        DecodeModRM(mr);

        uint32_t imm = Fetch8();

        if (mr.reg < 4)
        {
            UD();
        }

        BitOp(mr.reg - 4, osz, mr, imm, false);
        return;
    }

    case 0xA4: case 0xA5: case 0xAC: case 0xAD:
    {
        ModRM mr;
        DecodeModRM(mr);

        uint32_t count = (op & 1) ? Reg8(1) : Fetch8();
        bool left = op < 0xA8;

        uint32_t res = DoubleShift(osz, ReadE(osz, mr), GetReg(osz, mr.reg), count, left);

        WriteE(osz, mr, res);
        return;
    }

    case 0xAF:      // IMUL Gv, Ev
    {
        ModRM mr;
        DecodeModRM(mr);

        int64_t p = SignExtend(GetReg(osz, mr.reg), osz) * SignExtend(ReadE(osz, mr), osz);

        uint32_t res = (uint32_t)p & Mask(osz);
        bool overflow = p != SignExtend(res, osz);

        SetReg(osz, mr.reg, res);
        SetSZP(osz, res);
        SetFlag(FlagCF, overflow);
        SetFlag(FlagOF, overflow);
        return;
    }

    case 0xB0:
    case 0xB1:      // CMPXCHG
    {
        ModRM mr;
        DecodeModRM(mr);

        int bits = op == 0xB0 ? 8 : osz;

        uint32_t v = ReadE(bits, mr);

        Alu(7, bits, GetReg(bits, EAX), v);

        if (Flag(FlagZF))
        {
            WriteE(bits, mr, GetReg(bits, mr.reg));
        }
        else
        {
            WriteE(bits, mr, v);
            SetReg(bits, EAX, v);
        }

        return;
    }

    case 0xB2:
        LoadFarPointer(SS);
        return;

    case 0xB4:
        LoadFarPointer(FS);
        return;

    case 0xB5:
        LoadFarPointer(GS);
        return;

    case 0xB6: case 0xB7: case 0xBE: case 0xBF:
    {
        ModRM mr;
        DecodeModRM(mr);

        int srcBits = (op & 1) ? 16 : 8;

        uint32_t v = ReadE(srcBits, mr);

        if (op >= 0xBE)
        {
            v = (uint32_t)SignExtend(v, srcBits);
        }

        SetReg(osz, mr.reg, v);
        return;
    }

    case 0xBC:      // BSF
    case 0xBD:      // BSR
    {
        ModRM mr;
        DecodeModRM(mr);

        uint32_t v = ReadE(osz, mr) & Mask(osz);

        if (v == 0)
        {
            SetFlag(FlagZF, true);
            return;
        }

        SetFlag(FlagZF, false);

        uint32_t index = op == 0xBC ? (uint32_t)std::countr_zero(v) : (uint32_t)(31 - std::countl_zero(v));

        SetReg(osz, mr.reg, index);
        return;
    }

    case 0x38:      // CRC32 (F2 0F 38 F0/F1, SSE4.2): refs.sys Windows 8.1 x86 зовёт её без проверки CPUID
    {
        uint8_t third = Fetch8();

        if (repPrefix != 0xF2 || (third != 0xF0 && third != 0xF1))
        {
            UD();
        }

        ModRM mr;
        DecodeModRM(mr);

        int bits = third == 0xF0 ? 8 : osz;
        uint32_t v = ReadE(bits, mr);
        uint32_t crc = r[mr.reg];

        for (int i = 0; i < bits / 8; i++)
        {
            crc ^= (uint8_t)(v >> (8 * i));

            for (int b = 0; b < 8; b++)
            {
                crc = (crc >> 1) ^ (0x82F63B78u & (0u - (crc & 1)));
            }
        }

        r[mr.reg] = crc;
        return;
    }

    case 0xC0:
    case 0xC1:      // XADD
    {
        ModRM mr;
        DecodeModRM(mr);

        int bits = op == 0xC0 ? 8 : osz;

        uint32_t dst = ReadE(bits, mr);
        uint32_t src = GetReg(bits, mr.reg);
        uint32_t sum = Alu(0, bits, dst, src);

        SetReg(bits, mr.reg, dst);
        WriteE(bits, mr, sum);
        return;
    }

    case 0xC7:      // CMPXCHG8B
    {
        ModRM mr;
        DecodeModRM(mr);

        if (mr.isReg || mr.reg != 1)
        {
            UD();
        }

        // SMP: атомарно, одной операцией хоста
        if (smp)
        {
            bool lin64 = mr.seg == Seg64;
            uint64_t lin = lin64 ? memHigh + mr.off : SegCheck(mr.seg, mr.off, 8, true);
            uint64_t expect = ((uint64_t)r[EDX] << 32) | r[EAX];
            uint64_t old = 0;

            lockTx = false;

            if (LockCmpxchg8(lin, lin64, expect, ((uint64_t)r[ECX] << 32) | r[EBX], old))
            {
                bool equal = old == expect;

                if (!equal)
                {
                    r[EAX] = (uint32_t)old;
                    r[EDX] = (uint32_t)(old >> 32);
                }

                SetFlag(FlagZF, equal);
                return;
            }
        }

        uint32_t lo = Rd32(mr.seg, mr.off);
        uint32_t hi = Rd32(mr.seg, mr.off + 4);

        if (lo == r[EAX] && hi == r[EDX])
        {
            Wr32(mr.seg, mr.off, r[EBX]);
            Wr32(mr.seg, mr.off + 4, r[ECX]);
            SetFlag(FlagZF, true);
        }
        else
        {
            Wr32(mr.seg, mr.off, lo);
            Wr32(mr.seg, mr.off + 4, hi);
            r[EAX] = lo;
            r[EDX] = hi;
            SetFlag(FlagZF, false);
        }

        return;
    }

    case 0xC8: case 0xC9: case 0xCA: case 0xCB:
    case 0xCC: case 0xCD: case 0xCE: case 0xCF:
    {
        uint32_t v = r[op & 7];

        r[op & 7] = (v >> 24) | ((v >> 8) & 0xFF00) | ((v << 8) & 0xFF0000) | (v << 24);
        return;
    }

    case 0xFF:      // ловушка BIOS (HLE): 0F FF номер — только из ПЗУ F0000..FFFFF
    {
        uint8_t vector = Fetch8();

        uint32_t lin = seg[CS].base + startEip;

        if (!m.HleAllowed(lin))
        {
            UD();
        }

        m.Hle(vector);
        return;
    }

    default:
        UD();
    }
}


// ============================================================
// MSR, SYSENTER / SYSEXIT
// ============================================================

uint64_t PcCpu::ReadMsr(uint32_t index)
{
    switch (index)
    {
    case 0x10: if (!m.config.tscEnabled) GP(0); return ReadTsc();
    case 0x174: return sysenterCs;
    case 0x175: return sysenterEsp;
    case 0x176: return sysenterEip;
    case 0xC0000080: return efer;
    case 0xC0000081: return star;
    case 0xC0000082: return lstar;
    case 0xC0000083: return cstar;
    case 0xC0000084: return fmask;
    case 0xC0000100: return fsBase;
    case 0xC0000101: return gsBase;
    case 0xC0000102: return kernelGsBase;
    case 0xC0000103: return tscAux;
    case 0x1B: return lapic->baseMsr;
    case 0xFE: return 0;                        // MTRRcap: нет переменных и фиксированных MTRR

    // IA32_ARCH_CAPABILITIES: RDCL_NO (нет Meltdown — без PTI/KVA Shadow), SKIP_L1DFL_VMENTRY, SSB_NO, MDS_NO,
    // PSCHANGE_MC_NO, TAA_NO, SBDR_SSDP_NO, FBSDP_NO, PSDP_NO, PBRSB_NO, GDS_NO, RFDS_NO
    case 0x10A:
        return (1ull << 0) | (1ull << 3) | (1ull << 4) | (1ull << 5) | (1ull << 6) | (1ull << 8) |
            (1ull << 13) | (1ull << 14) | (1ull << 15) | (1ull << 24) | (1ull << 26) | (1ull << 27);
    default: break;
    }

    for (const auto& e : msrStore)
    {
        if (e.first == index)
        {
            return e.second;
        }
    }

    // PAT после сброса (пока ОС не записала свой)
    if (index == 0x277)
    {
        return 0x0007040600070406ull;
    }

    return 0;
}


void PcCpu::WriteMsr(uint32_t index, uint64_t value)
{
    switch (index)
    {
    case 0x10: if (!m.config.tscEnabled) GP(0); SetTsc(value); return;
    case 0x174: sysenterCs = (uint32_t)value & 0xFFFF; return;
    case 0x175: sysenterEsp = (uint32_t)value; return;
    case 0x176: sysenterEip = (uint32_t)value; return;

    case 0x1B:
        { PcMachine::DevLock lock(m); lapic->SetBaseMsr(value); }
        return;

    case 0xC0000080:
        // EFER: SCE, LME, NXE (LMA ставит процессор); без x86-64 — только NXE
        efer = (efer & EferLma) | (value & (m.config.cpu64 ? (EferNxe | EferLme | EferSce) : EferNxe));
        FlushTlb();
        return;

    case 0xC0000081: star = value; return;
    case 0xC0000082: lstar = value; return;
    case 0xC0000083: cstar = value; return;
    case 0xC0000084: fmask = value & 0xFFFFFFFF; return;
    case 0xC0000100: fsBase = value; return;
    case 0xC0000101: gsBase = value; return;
    case 0xC0000102: kernelGsBase = value; return;
    case 0xC0000103: tscAux = value & 0xFFFFFFFF; return;

    default: break;
    }

    for (auto& e : msrStore)
    {
        if (e.first == index)
        {
            e.second = value;
            return;
        }
    }

    if (msrStore.size() < 256)
    {
        msrStore.push_back({ index, value });
    }
}


void PcCpu::FlatSeg(int s, uint16_t sel, uint8_t access)
{
    PcSegment& sg = seg[s];

    sg.sel = sel;
    sg.base = 0;
    sg.limit = 0xFFFFFFFF;
    sg.access = access;
    sg.big = true;
    sg.valid = true;

    ComputeRights(sg);

    if (s == CS)
    {
        fetchLin = 0xFFFFFFFF;
    }
}


void PcCpu::Sysenter()
{
    if (!ProtectedMode() || (sysenterCs & 0xFFFC) == 0)
    {
        GP(0);
    }

    eflags &= ~(FlagVM | FlagIF | 0x10000u);

    cpl = 0;

    FlatSeg(CS, (uint16_t)(sysenterCs & 0xFFFC), 0x9B);
    FlatSeg(SS, (uint16_t)((sysenterCs & 0xFFFC) + 8), 0x93);

    r[ESP] = sysenterEsp;
    eip = sysenterEip;
}


void PcCpu::Sysexit()
{
    if (!ProtectedMode() || V86() || cpl != 0 || (sysenterCs & 0xFFFC) == 0)
    {
        GP(0);
    }

    cpl = 3;

    FlatSeg(CS, (uint16_t)(((sysenterCs & 0xFFFC) + 16) | 3), 0xFB);
    FlatSeg(SS, (uint16_t)(((sysenterCs & 0xFFFC) + 24) | 3), 0xF3);

    r[ESP] = r[ECX];
    eip = r[EDX];
}
