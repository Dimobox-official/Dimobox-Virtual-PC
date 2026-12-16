#include "PcCpu.h"
#include "PcMachine.h"

#include <cmath>
#include <cstring>
#include <limits>


// Сопроцессор x87 (опкоды D8..DF).
// Регистры — double (точность 53 бита вместо 64, этого хватает ОС и программам),
// в памяти — настоящие форматы x87: 80-битный, BCD, целые 16/32/64.


namespace
{

    [[noreturn]] void Fault(uint8_t vector)
    {
        throw PcFault{ vector, false, 0 };
    }

    [[noreturn]] void UD()
    {
        Fault(6);
    }

    // флаги исключений в слове состояния
    const uint16_t ExInvalid = 0x01;
    const uint16_t ExDenormal = 0x02;
    const uint16_t ExZero = 0x04;
    const uint16_t ExOverflow = 0x08;
    const uint16_t ExStack = 0x40;
    const uint16_t ExSummary = 0x80;
    const uint16_t Busy = 0x8000;

    const uint16_t C0 = 0x0100;
    const uint16_t C1 = 0x0200;
    const uint16_t C2 = 0x0400;
    const uint16_t C3 = 0x4000;
    const uint16_t ConditionMask = C0 | C1 | C2 | C3;

    double Indefinite()
    {
        uint64_t bits = 0xFFF8000000000000ull;
        double v;

        std::memcpy(&v, &bits, 8);

        return v;
    }

    // константы в точности double
    const double Pi = 3.14159265358979323846;
    const double Log2_10 = 3.32192809488736234787;
    const double Log2_e = 1.44269504088896340736;
    const double Log10_2 = 0.30102999566398119521;
    const double Ln2 = 0.69314718055994530942;


    // double -> 80-битный формат x87
    void ToExtended(double v, uint64_t& mantissa, uint16_t& signExp)
    {
        uint64_t bits;

        std::memcpy(&bits, &v, 8);

        uint16_t sign = (uint16_t)((bits >> 63) << 15);
        int exp = (int)((bits >> 52) & 0x7FF);
        uint64_t frac = bits & 0x000FFFFFFFFFFFFFull;

        if (exp == 0 && frac == 0)
        {
            mantissa = 0;
            signExp = sign;
            return;
        }

        if (exp == 0x7FF)
        {
            mantissa = 0x8000000000000000ull | (frac << 11);
            signExp = (uint16_t)(sign | 0x7FFF);
            return;
        }

        if (exp == 0)
        {
            // денормализованное double: в 80 битах оно нормальное
            int shift = 0;

            while (!(frac & 0x0010000000000000ull))
            {
                frac <<= 1;
                shift++;
            }

            mantissa = frac << 11;
            signExp = (uint16_t)(sign | (uint16_t)(1 - 1023 + 16383 - shift));
            return;
        }

        mantissa = 0x8000000000000000ull | (frac << 11);
        signExp = (uint16_t)(sign | (uint16_t)(exp - 1023 + 16383));
    }


    double FromExtended(uint64_t mantissa, uint16_t signExp)
    {
        bool negative = (signExp & 0x8000) != 0;
        int exp = signExp & 0x7FFF;

        double v;

        if (exp == 0 && mantissa == 0)
        {
            v = 0.0;
        }
        else if (exp == 0x7FFF)
        {
            if ((mantissa << 1) == 0)
            {
                v = std::numeric_limits<double>::infinity();
            }
            else
            {
                v = std::numeric_limits<double>::quiet_NaN();
            }
        }
        else
        {
            v = std::ldexp((double)mantissa, exp - 16383 - 63);
        }

        return negative ? -v : v;
    }

}



// ============================================================
// Стек и исключения
// ============================================================

void PcCpu::FpuReset()
{
    mmxUsed = false;

    fpu = FpuState();
}


bool PcCpu::FpuRaise(uint16_t flags)
{
    fpu.sw |= flags;

    // исключение не замаскировано: будет #MF (или IRQ13) на следующей инструкции FPU
    if (flags & ~fpu.cw & 0x3F)
    {
        fpu.sw |= ExSummary | Busy;

        return false;
    }

    return true;
}


void PcCpu::FpuCheckPending()
{
    if (!(fpu.sw & ExSummary))
    {
        return;
    }

    if (cr0 & Cr0NE)
    {
        Fault(16);
    }

    // старый способ (DOS, Windows 9x): линия FERR -> IRQ13
    m.RaiseIrq(13);
}


// регистр занят (класс значения — только в слове тегов, см. FpuStoreEnv)
void PcCpu::FpuSetTag(int i)
{
    fpu.tag[(fpu.top + i) & 7] = 0;
}


bool PcCpu::FpuPush(double v)
{
    int newTop = (fpu.top - 1) & 7;

    if (fpu.tag[newTop] != 3)
    {
        // переполнение стека
        fpu.sw |= C1;

        if (!FpuRaise(ExInvalid | ExStack))
        {
            return false;
        }

        v = Indefinite();
    }

    fpu.top = newTop;
    fpu.st[newTop] = v;

    FpuSetTag(0);

    return true;
}


void PcCpu::FpuPop()
{
    fpu.tag[fpu.top & 7] = 3;
    fpu.top = (fpu.top + 1) & 7;
}


bool PcCpu::FpuRead(int i, double& v)
{
    if (FpuEmpty(i))
    {
        // чтение пустого регистра: антипереполнение стека
        fpu.sw &= ~C1;

        if (!FpuRaise(ExInvalid | ExStack))
        {
            return false;
        }

        v = Indefinite();
        return true;
    }

    v = FpuReg(i);

    return true;
}


void PcCpu::FpuStore(int i, double v)
{
    FpuReg(i) = v;

    FpuSetTag(i);
}


double PcCpu::FpuRound(double v) const
{
    switch ((fpu.cw >> 10) & 3)
    {
    case 0: return std::nearbyint(v);
    case 1: return std::floor(v);
    case 2: return std::ceil(v);
    default: return std::trunc(v);
    }
}


double PcCpu::FpuArith(int op, double a, double b, bool& ok)
{
    ok = true;

    bool nanIn = std::isnan(a) || std::isnan(b);

    double r;

    switch (op)
    {
    case 0: r = a + b; break;
    case 1: r = a * b; break;
    case 4: r = a - b; break;
    case 5: r = b - a; break;
    case 6:
    case 7:
    {
        double num = op == 6 ? a : b;
        double den = op == 6 ? b : a;

        if (den == 0.0 && !nanIn && num != 0.0 && std::isfinite(num))
        {
            ok = FpuRaise(ExZero);
        }

        r = num / den;
        break;
    }
    default:
        r = a;
        break;
    }

    if (std::isnan(r) && !nanIn)
    {
        ok = FpuRaise(ExInvalid) && ok;

        r = Indefinite();
    }
    else if (std::isinf(r) && std::isfinite(a) && std::isfinite(b) && !(op >= 6 && (op == 6 ? b : a) == 0.0))
    {
        ok = FpuRaise(ExOverflow) && ok;
    }

    return r;
}


void PcCpu::FpuCompare(double a, double b, bool unorderedQuiet, bool toEflags)
{
    bool unordered = std::isnan(a) || std::isnan(b);

    if (unordered && !unorderedQuiet)
    {
        FpuRaise(ExInvalid);
    }

    if (toEflags)
    {
        eflags &= ~(FlagZF | FlagPF | FlagCF | FlagOF | FlagSF | FlagAF);

        if (unordered)
        {
            eflags |= FlagZF | FlagPF | FlagCF;
        }
        else if (a < b)
        {
            eflags |= FlagCF;
        }
        else if (a == b)
        {
            eflags |= FlagZF;
        }

        fpu.sw &= ~C1;
        return;
    }

    fpu.sw &= ~ConditionMask;

    if (unordered)
    {
        fpu.sw |= C0 | C2 | C3;
    }
    else if (a < b)
    {
        fpu.sw |= C0;
    }
    else if (a == b)
    {
        fpu.sw |= C3;
    }
}



// ============================================================
// Операнды в памяти
// ============================================================

// kind: 0 — m32fp, 1 — m32int, 2 — m64fp, 3 — m16int, 4 — m64int, 5 — m80, 6 — m80 BCD
double PcCpu::ReadFpuMem(int kind, const ModRM& mr)
{
    switch (kind)
    {
    case 0:
    {
        uint32_t bits = Rd32(mr.seg, mr.off);
        float f;

        std::memcpy(&f, &bits, 4);

        return (double)f;
    }

    case 1:
        return (double)(int32_t)Rd32(mr.seg, mr.off);

    case 2:
    {
        uint64_t bits = (uint64_t)Rd32(mr.seg, mr.off) | ((uint64_t)Rd32(mr.seg, mr.off + 4) << 32);
        double d;

        std::memcpy(&d, &bits, 8);

        return d;
    }

    case 3:
        return (double)(int16_t)Rd16(mr.seg, mr.off);

    case 4:
    {
        uint64_t bits = (uint64_t)Rd32(mr.seg, mr.off) | ((uint64_t)Rd32(mr.seg, mr.off + 4) << 32);

        return (double)(int64_t)bits;
    }

    case 5:
    {
        uint64_t mantissa = (uint64_t)Rd32(mr.seg, mr.off) | ((uint64_t)Rd32(mr.seg, mr.off + 4) << 32);
        uint16_t signExp = Rd16(mr.seg, mr.off + 8);

        return FromExtended(mantissa, signExp);
    }

    default:
    {
        // упакованный BCD: 9 байт по две цифры, байт 9 — знак
        double v = 0.0;

        for (int i = 8; i >= 0; i--)
        {
            uint8_t b = Rd8(mr.seg, mr.off + i);

            v = v * 100.0 + (b >> 4) * 10 + (b & 0x0F);
        }

        return (Rd8(mr.seg, mr.off + 9) & 0x80) ? -v : v;
    }
    }
}


bool PcCpu::WriteFpuInt(int bytes, const ModRM& mr, double v)
{
    double r = FpuRound(v);

    double limit = bytes == 2 ? 32768.0 : (bytes == 4 ? 2147483648.0 : 9223372036854775808.0);

    bool invalid = std::isnan(r) || r >= limit || r < -limit;

    if (invalid && !FpuRaise(ExInvalid))
    {
        return false;
    }

    int64_t value = invalid ? INT64_MIN : (int64_t)r;

    switch (bytes)
    {
    case 2:
        Wr16(mr.seg, mr.off, invalid ? (uint16_t)0x8000 : (uint16_t)value);
        break;

    case 4:
        Wr32(mr.seg, mr.off, invalid ? 0x80000000u : (uint32_t)value);
        break;

    default:
        Wr32(mr.seg, mr.off, (uint32_t)value);
        Wr32(mr.seg, mr.off + 4, (uint32_t)((uint64_t)value >> 32));
        break;
    }

    return true;
}


void PcCpu::FpuStoreEnv(const ModRM& mr, bool saveRegs)
{
    bool big = op32;

    uint16_t tagWord = 0;

    for (int i = 0; i < 8; i++)
    {
        // занятый регистр: 0 — число, 1 — ноль, 2 — особое (бесконечность, NaN, денормал) — по значению
        const double v = fpu.st[i];
        const int t = fpu.tag[i] == 3 ? 3 : (v == 0.0 ? 1 : ((!std::isfinite(v) || std::fpclassify(v) == FP_SUBNORMAL) ? 2 : 0));

        tagWord |= (uint16_t)(t << (i * 2));
    }

    uint32_t values[7] = { fpu.cw, FpuStatus(), tagWord, fpu.fip,
        (uint32_t)fpu.fcs | ((uint32_t)(fpu.fop & 0x7FF) << 16), fpu.fdp, fpu.fds };

    uint32_t size = big ? 28 : 14;

    // сначала проверяем запись всей области, затем пишем
    SegAddr(mr.seg, mr.off, size + (saveRegs ? 80 : 0), true);

    for (int i = 0; i < 7; i++)
    {
        if (big)
        {
            Wr32(mr.seg, mr.off + i * 4, values[i]);
        }
        else
        {
            Wr16(mr.seg, mr.off + i * 2, (uint16_t)values[i]);
        }
    }

    if (!saveRegs)
    {
        // FNSTENV маскирует все исключения
        fpu.cw |= 0x3F;
        return;
    }

    for (int i = 0; i < 8; i++)
    {
        uint64_t mantissa;
        uint16_t signExp;

        ToExtended(FpuReg(i), mantissa, signExp);

        uint32_t a = mr.off + size + i * 10;

        Wr32(mr.seg, a, (uint32_t)mantissa);
        Wr32(mr.seg, a + 4, (uint32_t)(mantissa >> 32));
        Wr16(mr.seg, a + 8, signExp);
    }

    FpuReset();
}


void PcCpu::FpuLoadEnv(const ModRM& mr, bool loadRegs)
{
    bool big = op32;

    uint32_t size = big ? 28 : 14;

    auto field = [&](int i) -> uint32_t
    {
        return big ? Rd32(mr.seg, mr.off + i * 4) : Rd16(mr.seg, mr.off + i * 2);
    };

    uint16_t cw = (uint16_t)field(0);
    uint16_t sw = (uint16_t)field(1);
    uint16_t tagWord = (uint16_t)field(2);

    double regs[8] = {};

    if (loadRegs)
    {
        for (int i = 0; i < 8; i++)
        {
            uint32_t a = mr.off + size + i * 10;

            uint64_t mantissa = (uint64_t)Rd32(mr.seg, a) | ((uint64_t)Rd32(mr.seg, a + 4) << 32);

            regs[i] = FromExtended(mantissa, Rd16(mr.seg, a + 8));
        }
    }

    fpu.cw = cw;
    fpu.top = (sw >> 11) & 7;
    fpu.sw = (uint16_t)(sw & ~0x3800);
    fpu.fip = field(3);
    fpu.fdp = field(5);

    if (loadRegs)
    {
        for (int i = 0; i < 8; i++)
        {
            FpuReg(i) = regs[i];
        }
    }

    for (int phys = 0; phys < 8; phys++)
    {
        int saved = (tagWord >> (phys * 2)) & 3;

        if (saved == 3)
        {
            fpu.tag[phys] = 3;
        }
        else
        {
            FpuSetTag((phys - fpu.top) & 7);
        }
    }
}



// ============================================================
// Регистровые формы
// ============================================================

void PcCpu::FpuRegisterOp(uint8_t opcode, int reg, int rm)
{
    switch (opcode)
    {
    case 0xD8:      // ST0 = ST0 op ST(i)
    case 0xDC:      // ST(i) = ST(i) op ST0
    case 0xDE:      // то же с выталкиванием
    {
        if (opcode == 0xDE && reg == 3)
        {
            if (rm != 1)
            {
                UD();
            }

            // FCOMPP
            double a, b;

            if (!FpuRead(0, a) || !FpuRead(1, b))
            {
                return;
            }

            FpuCompare(a, b, false, false);
            FpuPop();
            FpuPop();
            return;
        }

        double a, b;

        if (!FpuRead(0, a) || !FpuRead(rm, b))
        {
            return;
        }

        if (reg == 2 || reg == 3)
        {
            FpuCompare(a, b, false, false);

            if (reg == 3 || opcode == 0xDE)
            {
                FpuPop();
            }

            return;
        }

        if (opcode == 0xD8)
        {
            bool ok;
            double r = FpuArith(reg, a, b, ok);

            if (ok)
            {
                FpuStore(0, r);
            }

            return;
        }

        // DC/DE: приёмник ST(i); у вычитания и деления операнды меняются местами
        int op = reg >= 4 ? (reg ^ 1) : reg;

        bool ok;
        double r = FpuArith(op, b, a, ok);

        if (ok)
        {
            FpuStore(rm, r);

            if (opcode == 0xDE)
            {
                FpuPop();
            }
        }

        return;
    }

    case 0xD9:
    {
        switch (reg)
        {
        case 0:     // FLD ST(i)
        {
            double v;

            if (FpuRead(rm, v))
            {
                FpuPush(v);
            }

            return;
        }

        case 1:     // FXCH
        {
            double a, b;

            if (!FpuRead(0, a) || !FpuRead(rm, b))
            {
                return;
            }

            FpuStore(0, b);
            FpuStore(rm, a);
            fpu.sw &= ~C1;
            return;
        }

        case 2:     // FNOP
            return;

        case 3:     // FSTP ST(i) (недокументированный)
        {
            double v;

            if (FpuRead(0, v))
            {
                FpuStore(rm, v);
                FpuPop();
            }

            return;
        }

        case 4:
        {
            double v;

            switch (rm)
            {
            case 0:     // FCHS
                if (FpuRead(0, v)) FpuStore(0, -v);
                return;

            case 1:     // FABS
                if (FpuRead(0, v)) FpuStore(0, std::fabs(v));
                return;

            case 4:     // FTST
                if (FpuRead(0, v)) FpuCompare(v, 0.0, false, false);
                return;

            case 5:     // FXAM
            {
                v = FpuReg(0);

                fpu.sw &= ~ConditionMask;

                if (std::signbit(v))
                {
                    fpu.sw |= C1;
                }

                if (FpuEmpty(0))
                {
                    fpu.sw |= C3 | C0;
                }
                else if (std::isnan(v))
                {
                    fpu.sw |= C0;
                }
                else if (std::isinf(v))
                {
                    fpu.sw |= C2 | C0;
                }
                else if (v == 0.0)
                {
                    fpu.sw |= C3;
                }
                else if (std::fpclassify(v) == FP_SUBNORMAL)
                {
                    fpu.sw |= C3 | C2;
                }
                else
                {
                    fpu.sw |= C2;
                }

                return;
            }

            default:
                UD();
            }
        }

        case 5:     // константы
        {
            static const double constants[7] = { 1.0, Log2_10, Log2_e, Pi, Log10_2, Ln2, 0.0 };

            if (rm == 7)
            {
                UD();
            }

            FpuPush(constants[rm]);
            return;
        }

        case 6:
        {
            double a, b;

            switch (rm)
            {
            case 0:     // F2XM1
                if (FpuRead(0, a)) FpuStore(0, std::exp2(a) - 1.0);
                return;

            case 1:     // FYL2X
                if (!FpuRead(0, a) || !FpuRead(1, b)) return;
                if (a < 0.0) { if (!FpuRaise(ExInvalid)) return; FpuStore(1, Indefinite()); }
                else if (a == 0.0) { if (!FpuRaise(ExZero)) return; FpuStore(1, b > 0 ? -INFINITY : INFINITY); }
                else FpuStore(1, b * std::log2(a));
                FpuPop();
                return;

            case 2:     // FPTAN
                if (!FpuRead(0, a)) return;
                if (std::fabs(a) >= 9.2233720368547758e18) { fpu.sw |= C2; return; }
                fpu.sw &= ~C2;
                FpuStore(0, std::tan(a));
                FpuPush(1.0);
                return;

            case 3:     // FPATAN
                if (!FpuRead(0, a) || !FpuRead(1, b)) return;
                FpuStore(1, std::atan2(b, a));
                FpuPop();
                return;

            case 4:     // FXTRACT
            {
                if (!FpuRead(0, a)) return;

                if (a == 0.0)
                {
                    if (!FpuRaise(ExZero)) return;
                    FpuStore(0, -INFINITY);
                    FpuPush(a);
                    return;
                }

                int e = 0;
                double mant = std::frexp(a, &e);

                FpuStore(0, (double)(e - 1));
                FpuPush(mant * 2.0);
                return;
            }

            case 5:     // FPREM1
            case 8:     // FPREM (rm == 0 в группе 7)
            {
                if (!FpuRead(0, a) || !FpuRead(1, b)) return;

                if (b == 0.0 || std::isinf(a) || std::isnan(a) || std::isnan(b))
                {
                    if (!FpuRaise(ExInvalid)) return;
                    FpuStore(0, Indefinite());
                    return;
                }

                double q = rm == 5 ? std::nearbyint(a / b) : std::trunc(a / b);
                double r = rm == 5 ? std::remainder(a, b) : std::fmod(a, b);

                uint64_t qi = (uint64_t)std::fabs(std::fmod(q, 8.0));

                fpu.sw &= ~ConditionMask;

                if (qi & 4) fpu.sw |= C0;
                if (qi & 2) fpu.sw |= C3;
                if (qi & 1) fpu.sw |= C1;

                FpuStore(0, r);
                return;
            }

            case 6:     // FDECSTP
                fpu.top = (fpu.top - 1) & 7;
                fpu.sw &= ~C1;
                return;

            default:    // FINCSTP
                fpu.top = (fpu.top + 1) & 7;
                fpu.sw &= ~C1;
                return;
            }
        }

        default:    // reg 7
        {
            double a, b;

            switch (rm)
            {
            case 0:     // FPREM
                FpuRegisterOp(0xD9, 6, 8);
                return;

            case 1:     // FYL2XP1
                if (!FpuRead(0, a) || !FpuRead(1, b)) return;
                FpuStore(1, b * std::log2(a + 1.0));
                FpuPop();
                return;

            case 2:     // FSQRT
                if (!FpuRead(0, a)) return;
                if (a < 0.0) { if (!FpuRaise(ExInvalid)) return; FpuStore(0, Indefinite()); return; }
                FpuStore(0, std::sqrt(a));
                return;

            case 3:     // FSINCOS
                if (!FpuRead(0, a)) return;
                if (std::fabs(a) >= 9.2233720368547758e18) { fpu.sw |= C2; return; }
                fpu.sw &= ~C2;
                FpuStore(0, std::sin(a));
                FpuPush(std::cos(a));
                return;

            case 4:     // FRNDINT
                if (FpuRead(0, a)) FpuStore(0, FpuRound(a));
                return;

            case 5:     // FSCALE
                if (!FpuRead(0, a) || !FpuRead(1, b)) return;
                FpuStore(0, std::ldexp(a, (int)std::fmax(std::fmin(std::trunc(b), 100000.0), -100000.0)));
                return;

            case 6:     // FSIN
            case 7:     // FCOS
                if (!FpuRead(0, a)) return;
                if (std::fabs(a) >= 9.2233720368547758e18) { fpu.sw |= C2; return; }
                fpu.sw &= ~C2;
                FpuStore(0, rm == 6 ? std::sin(a) : std::cos(a));
                return;

            default:
                UD();
            }
        }
        }
    }

    case 0xDA:
    {
        if (reg == 5 && rm == 1)
        {
            // FUCOMPP
            double a, b;

            if (!FpuRead(0, a) || !FpuRead(1, b))
            {
                return;
            }

            FpuCompare(a, b, true, false);
            FpuPop();
            FpuPop();
            return;
        }

        if (reg > 3)
        {
            UD();
        }

        // FCMOVB / FCMOVE / FCMOVBE / FCMOVU
        static const int conditions[4] = { 0x2, 0x4, 0x6, 0xA };

        double v;

        if (!FpuRead(rm, v))
        {
            return;
        }

        if (Cond(conditions[reg]))
        {
            FpuStore(0, v);
        }

        return;
    }

    case 0xDB:
    {
        if (reg < 4)
        {
            // FCMOVNB / FCMOVNE / FCMOVNBE / FCMOVNU
            static const int conditions[4] = { 0x3, 0x5, 0x7, 0xB };

            double v;

            if (!FpuRead(rm, v))
            {
                return;
            }

            if (Cond(conditions[reg]))
            {
                FpuStore(0, v);
            }

            return;
        }

        if (reg == 4)
        {
            switch (rm)
            {
            case 0: case 1: case 4:     // FENI, FDISI, FSETPM: ничего не делают
                return;

            case 2:     // FNCLEX
                fpu.sw &= (uint16_t)~(0x00FF | Busy);
                return;

            case 3:     // FNINIT
                FpuReset();
                return;

            default:
                UD();
            }
        }

        if (reg == 5 || reg == 6)
        {
            // FUCOMI / FCOMI
            double a, b;

            if (FpuRead(0, a) && FpuRead(rm, b))
            {
                FpuCompare(a, b, reg == 5, true);
            }

            return;
        }

        UD();
    }

    case 0xDD:
    {
        switch (reg)
        {
        case 0:     // FFREE
            fpu.tag[(fpu.top + rm) & 7] = 3;
            return;

        case 2:     // FST ST(i)
        case 3:     // FSTP ST(i)
        {
            double v;

            if (!FpuRead(0, v))
            {
                return;
            }

            FpuStore(rm, v);

            if (reg == 3)
            {
                FpuPop();
            }

            return;
        }

        case 4:     // FUCOM
        case 5:     // FUCOMP
        {
            double a, b;

            if (!FpuRead(0, a) || !FpuRead(rm, b))
            {
                return;
            }

            FpuCompare(a, b, true, false);

            if (reg == 5)
            {
                FpuPop();
            }

            return;
        }

        default:
            UD();
        }
    }

    default:    // 0xDF
    {
        if (reg == 4 && rm == 0)
        {
            // FNSTSW AX
            SetReg16(EAX, FpuStatus());
            return;
        }

        if (reg == 0)
        {
            // FFREEP
            fpu.tag[(fpu.top + rm) & 7] = 3;
            FpuPop();
            return;
        }

        if (reg == 5 || reg == 6)
        {
            // FUCOMIP / FCOMIP
            double a, b;

            if (!FpuRead(0, a) || !FpuRead(rm, b))
            {
                return;
            }

            FpuCompare(a, b, reg == 5, true);
            FpuPop();
            return;
        }

        UD();
    }
    }
}



// ============================================================
// Формы с операндом в памяти
// ============================================================

void PcCpu::FpuMemoryOp(uint8_t opcode, const ModRM& mr)
{
    // арифметика: D8 m32fp, DA m32int, DC m64fp, DE m16int
    if (opcode == 0xD8 || opcode == 0xDA || opcode == 0xDC || opcode == 0xDE)
    {
        int kind = opcode == 0xD8 ? 0 : (opcode == 0xDA ? 1 : (opcode == 0xDC ? 2 : 3));

        double b = ReadFpuMem(kind, mr);
        double a;

        if (!FpuRead(0, a))
        {
            return;
        }

        if (mr.reg == 2 || mr.reg == 3)
        {
            FpuCompare(a, b, false, false);

            if (mr.reg == 3)
            {
                FpuPop();
            }

            return;
        }

        bool ok;
        double r = FpuArith(mr.reg, a, b, ok);

        if (ok)
        {
            FpuStore(0, r);
        }

        return;
    }

    switch (opcode)
    {
    case 0xD9:
        switch (mr.reg)
        {
        case 0:
            FpuPush(ReadFpuMem(0, mr));
            return;

        case 2:
        case 3:
        {
            double v;

            if (!FpuRead(0, v))
            {
                return;
            }

            float f = (float)v;

            if (std::isfinite(v) && std::isinf(f) && !FpuRaise(ExOverflow))
            {
                return;
            }

            uint32_t bits;

            std::memcpy(&bits, &f, 4);

            Wr32(mr.seg, mr.off, bits);

            if (mr.reg == 3)
            {
                FpuPop();
            }

            return;
        }

        case 4:
            FpuLoadEnv(mr, false);
            return;

        case 5:
            fpu.cw = Rd16(mr.seg, mr.off);
            return;

        case 6:
            FpuStoreEnv(mr, false);
            return;

        case 7:
            Wr16(mr.seg, mr.off, fpu.cw);
            return;

        default:
            UD();
        }

    case 0xDB:
        switch (mr.reg)
        {
        case 0:
            FpuPush(ReadFpuMem(1, mr));
            return;

        case 1:     // FISTTP m32 (с отбрасыванием дробной части)
        case 2:
        case 3:
        {
            double v;

            if (!FpuRead(0, v))
            {
                return;
            }

            if (mr.reg == 1)
            {
                v = std::trunc(v);
            }

            if (WriteFpuInt(4, mr, v) && mr.reg != 2)
            {
                FpuPop();
            }

            return;
        }

        case 5:
            FpuPush(ReadFpuMem(5, mr));
            return;

        case 7:
        {
            double v;

            if (!FpuRead(0, v))
            {
                return;
            }

            uint64_t mantissa;
            uint16_t signExp;

            ToExtended(v, mantissa, signExp);

            SegAddr(mr.seg, mr.off, 10, true);

            Wr32(mr.seg, mr.off, (uint32_t)mantissa);
            Wr32(mr.seg, mr.off + 4, (uint32_t)(mantissa >> 32));
            Wr16(mr.seg, mr.off + 8, signExp);

            FpuPop();
            return;
        }

        default:
            UD();
        }

    case 0xDD:
        switch (mr.reg)
        {
        case 0:
            FpuPush(ReadFpuMem(2, mr));
            return;

        case 1:     // FISTTP m64
        {
            double v;

            if (FpuRead(0, v) && WriteFpuInt(8, mr, std::trunc(v)))
            {
                FpuPop();
            }

            return;
        }

        case 2:
        case 3:
        {
            double v;

            if (!FpuRead(0, v))
            {
                return;
            }

            uint64_t bits;

            std::memcpy(&bits, &v, 8);

            SegAddr(mr.seg, mr.off, 8, true);

            Wr32(mr.seg, mr.off, (uint32_t)bits);
            Wr32(mr.seg, mr.off + 4, (uint32_t)(bits >> 32));

            if (mr.reg == 3)
            {
                FpuPop();
            }

            return;
        }

        case 4:
            FpuLoadEnv(mr, true);
            return;

        case 6:
            FpuStoreEnv(mr, true);
            return;

        case 7:
            Wr16(mr.seg, mr.off, FpuStatus());
            return;

        default:
            UD();
        }

    default:        // 0xDF
        switch (mr.reg)
        {
        case 0:
            FpuPush(ReadFpuMem(3, mr));
            return;

        case 1:     // FISTTP m16
        case 2:
        case 3:
        {
            double v;

            if (!FpuRead(0, v))
            {
                return;
            }

            if (mr.reg == 1)
            {
                v = std::trunc(v);
            }

            if (WriteFpuInt(2, mr, v) && mr.reg != 2)
            {
                FpuPop();
            }

            return;
        }

        case 4:     // FBLD
            FpuPush(ReadFpuMem(6, mr));
            return;

        case 5:
            FpuPush(ReadFpuMem(4, mr));
            return;

        case 6:     // FBSTP
        {
            double v;

            if (!FpuRead(0, v))
            {
                return;
            }

            double r = FpuRound(v);

            SegAddr(mr.seg, mr.off, 10, true);

            if (std::isnan(r) || std::fabs(r) >= 1e18)
            {
                if (!FpuRaise(ExInvalid))
                {
                    return;
                }

                // «неопределённость» BCD
                for (int i = 0; i < 7; i++)
                {
                    Wr8(mr.seg, mr.off + i, 0);
                }

                Wr8(mr.seg, mr.off + 7, 0xC0);
                Wr16(mr.seg, mr.off + 8, 0xFFFF);
            }
            else
            {
                uint64_t n = (uint64_t)std::fabs(r);

                for (int i = 0; i < 9; i++)
                {
                    uint8_t lo = (uint8_t)(n % 10);
                    n /= 10;
                    uint8_t hi = (uint8_t)(n % 10);
                    n /= 10;

                    Wr8(mr.seg, mr.off + i, (uint8_t)((hi << 4) | lo));
                }

                Wr8(mr.seg, mr.off + 9, std::signbit(r) ? 0x80 : 0x00);
            }

            FpuPop();
            return;
        }

        default:    // FISTP m64
        {
            double v;

            if (FpuRead(0, v) && WriteFpuInt(8, mr, v))
            {
                FpuPop();
            }

            return;
        }
        }
    }
}



void PcCpu::Fpu(uint8_t opcode)
{
    if (cr0 & (Cr0EM | Cr0TS))
    {
        Fault(7);
    }

    ModRM mr;

    DecodeModRM(mr);

    // инструкции без ожидания (FN...) не доставляют отложенное исключение
    bool control =
        (opcode == 0xDB && mr.isReg && mr.reg == 4) ||
        (opcode == 0xDF && mr.isReg && mr.reg == 4) ||
        (opcode == 0xD9 && !mr.isReg && mr.reg >= 4) ||
        (opcode == 0xDD && !mr.isReg && (mr.reg == 4 || mr.reg >= 6));

    if (!control)
    {
        FpuCheckPending();
    }

    fpu.fop = (uint16_t)(((opcode & 7) << 8) | (mr.mod << 6) | (mr.reg << 3) | mr.rm);
    fpu.fip = startEip;
    fpu.fcs = seg[CS].sel;

    if (!mr.isReg)
    {
        fpu.fdp = mr.off;
        fpu.fds = seg[mr.seg].sel;
    }

    if (mr.isReg)
    {
        FpuRegisterOp(opcode, mr.reg, mr.rm);
    }
    else
    {
        FpuMemoryOp(opcode, mr);
    }
}


// ============================================================
// FXSAVE / FXRSTOR: область 512 байт, выровненная на 16
// ============================================================

// Выравнивание на 16 не проверяем: настоящий процессор дал бы #GP, но драйверы Win9x (Mesa9x: проверка DAZ через
// FXSAVE в стеке) рассчитывают на выровненный стек, которого Win98 не гарантирует — у VMware/VirtualBox это
// проходит по везению. Лишняя терпимость ничего не ломает
void PcCpu::FxSave(const ModRM& mr)
{

    SegAddr(mr.seg, mr.off, 512, true);

    uint8_t tags = 0;

    for (int i = 0; i < 8; i++)
    {
        if (fpu.tag[i] != 3)
        {
            tags |= (uint8_t)(1 << i);
        }
    }

    Wr16(mr.seg, mr.off + 0, fpu.cw);
    Wr16(mr.seg, mr.off + 2, FpuStatus());
    Wr16(mr.seg, mr.off + 4, tags);
    Wr16(mr.seg, mr.off + 6, (uint16_t)(fpu.fop & 0x7FF));
    Wr32(mr.seg, mr.off + 8, fpu.fip);
    Wr32(mr.seg, mr.off + 12, fpu.fcs);
    Wr32(mr.seg, mr.off + 16, fpu.fdp);
    Wr32(mr.seg, mr.off + 20, fpu.fds);
    Wr32(mr.seg, mr.off + 24, mxcsr);
    Wr32(mr.seg, mr.off + 28, 0x0000FFBF);

    for (int i = 0; i < 8; i++)
    {
        uint64_t mantissa;
        uint16_t signExp;

        ToExtended(FpuReg(i), mantissa, signExp);

        // после MMX-команд в слотах лежат регистры MM (экспонента FFFFh)
        if (mmxUsed)
        {
            mantissa = mm[i];
            signExp = 0xFFFF;
        }

        uint32_t a = mr.off + 32 + i * 16;

        Wr32(mr.seg, a, (uint32_t)mantissa);
        Wr32(mr.seg, a + 4, (uint32_t)(mantissa >> 32));
        Wr16(mr.seg, a + 8, signExp);
        Wr16(mr.seg, a + 10, 0);
        Wr32(mr.seg, a + 12, 0);
    }

    // XMM0..7 по смещению 160
    for (int i = 0; i < 8; i++)
    {
        for (int k = 0; k < 4; k++)
        {
            Wr32(mr.seg, mr.off + 160 + i * 16 + k * 4, xmm[i].d[k]);
        }
    }
}


void PcCpu::FxRestore(const ModRM& mr)
{

    uint32_t newMxcsr = Rd32(mr.seg, mr.off + 24);

    if (newMxcsr & 0xFFFF0000u)
    {
        throw PcFault{ 13, true, 0 };
    }

    double regs[8];

    for (int i = 0; i < 8; i++)
    {
        uint32_t a = mr.off + 32 + i * 16;

        uint64_t mantissa = (uint64_t)Rd32(mr.seg, a) | ((uint64_t)Rd32(mr.seg, a + 4) << 32);

        regs[i] = FromExtended(mantissa, Rd16(mr.seg, a + 8));
        mm[i] = mantissa;
    }

    uint16_t sw = Rd16(mr.seg, mr.off + 2);
    uint8_t tags = (uint8_t)Rd16(mr.seg, mr.off + 4);

    fpu.cw = Rd16(mr.seg, mr.off + 0);
    fpu.top = (sw >> 11) & 7;
    fpu.sw = (uint16_t)(sw & ~0x3800);
    fpu.fop = Rd16(mr.seg, mr.off + 6);
    fpu.fip = Rd32(mr.seg, mr.off + 8);
    fpu.fcs = (uint16_t)Rd32(mr.seg, mr.off + 12);
    fpu.fdp = Rd32(mr.seg, mr.off + 16);
    fpu.fds = (uint16_t)Rd32(mr.seg, mr.off + 20);
    mxcsr = newMxcsr;

    for (int i = 0; i < 8; i++)
    {
        FpuReg(i) = regs[i];

        for (int k = 0; k < 4; k++)
        {
            xmm[i].d[k] = Rd32(mr.seg, mr.off + 160 + i * 16 + k * 4);
        }
    }

    for (int phys = 0; phys < 8; phys++)
    {
        if (tags & (1 << phys))
        {
            FpuSetTag((phys - fpu.top) & 7);
        }
        else
        {
            fpu.tag[phys] = 3;
        }
    }
}
