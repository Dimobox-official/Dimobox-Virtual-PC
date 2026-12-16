#include "PcCpu.h"
#include "PcMachine.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <type_traits>
#include <cstring>
#include <limits>


// SSE и SSE2: регистры XMM0..7, MXCSR, пересылки, логика, арифметика ps/pd/ss/sd,
// сравнения, преобразования, целочисленные операции над 128 битами.
// Исключения SIMD считаются замаскированными (флаги MXCSR не ставятся).
// В CPUID SSE/SSE2 видны только с настройкой ВМ sse=1 (основа для новых Windows).


namespace
{

    [[noreturn]] void SseFault(uint8_t vector, bool hasError = false)
    {
        throw PcFault{ vector, hasError, 0 };
    }


    template <class T, class W>
    T Saturate(W v)
    {
        if (v < (W)std::numeric_limits<T>::min())
        {
            return std::numeric_limits<T>::min();
        }

        if (v > (W)std::numeric_limits<T>::max())
        {
            return std::numeric_limits<T>::max();
        }

        return (T)v;
    }


    // округление по полю RC регистра MXCSR
    double RoundMx(double v, uint32_t mxcsr, bool truncate)
    {
        if (truncate)
        {
            return std::trunc(v);
        }

        switch ((mxcsr >> 13) & 3)
        {
        case 1: return std::floor(v);
        case 2: return std::ceil(v);
        case 3: return std::trunc(v);
        default: return std::nearbyint(v);
        }
    }


    int32_t ToInt32(double v, uint32_t mxcsr, bool truncate)
    {
        double r = RoundMx(v, mxcsr, truncate);

        if (!(r >= -2147483648.0 && r <= 2147483647.0))
        {
            return (int32_t)0x80000000;     // «неопределённое целое»
        }

        return (int32_t)r;
    }

    int64_t ToInt64(double v, uint32_t mxcsr, bool truncate)
    {
        double r = RoundMx(v, mxcsr, truncate);

        if (!(r >= -9223372036854775808.0 && r < 9223372036854775808.0))
        {
            return INT64_MIN;
        }

        return (int64_t)r;
    }


    // предикат CMPPS/CMPSS: 0 eq, 1 lt, 2 le, 3 unord, 4 neq, 5 nlt, 6 nle, 7 ord
    bool Compare(double a, double b, int predicate)
    {
        bool unordered = std::isnan(a) || std::isnan(b);

        switch (predicate & 7)
        {
        case 0: return !unordered && a == b;
        case 1: return !unordered && a < b;
        case 2: return !unordered && a <= b;
        case 3: return unordered;
        case 4: return unordered || a != b;
        case 5: return unordered || !(a < b);
        case 6: return unordered || !(a <= b);
        default: return !unordered;
        }
    }


    template<class T>
    T FloatOp(int op, T a, T b)
    {
        // SSE сохраняет знак и payload первого NaN (даже если второй — сигнальный).
        // Промежуточный double и перестановка операндов компилятором меняли результат ADDSS.
        using Bits = std::conditional_t<sizeof(T) == 4, uint32_t, uint64_t>;
        constexpr Bits quiet = Bits(1) << (std::numeric_limits<T>::digits - 2);
        if (op != 0x51 && std::isnan(a))
        {
            return std::bit_cast<T>(std::bit_cast<Bits>(a) | quiet);
        }
        if (std::isnan(b))
        {
            return std::bit_cast<T>(std::bit_cast<Bits>(b) | quiet);
        }

        switch (op)
        {
        case 0x51: return std::sqrt(b);
        case 0x58: return a + b;
        case 0x59: return a * b;
        case 0x5C: return a - b;
        case 0x5E: return a / b;
        default: return a;
        }
    }

}



void PcCpu::SseRead(const ModRM& mr, Xmm& v, int bytes, bool aligned)
{
    if (mr.isReg)
    {
        v = xmm[mr.rm];
        return;
    }

    if (aligned && ((seg[mr.seg].base + mr.off) & 15))
    {
        SseFault(13, true);
    }

    std::memset(&v, 0, sizeof(v));

    for (int i = 0; i < bytes; i += 4)
    {
        v.d[i / 4] = Rd32(mr.seg, mr.off + i);
    }
}


void PcCpu::SseWrite(const ModRM& mr, const Xmm& v, int bytes, bool aligned)
{
    if (mr.isReg)
    {
        std::memcpy(&xmm[mr.rm], &v, (size_t)bytes);
        return;
    }

    if (aligned && ((seg[mr.seg].base + mr.off) & 15))
    {
        SseFault(13, true);
    }

    // сначала проверка всей области (исключение до частичной записи)
    SegAddr(mr.seg, mr.off, (uint32_t)bytes, true);

    for (int i = 0; i < bytes; i += 4)
    {
        Wr32(mr.seg, mr.off + i, v.d[i / 4]);
    }
}


bool PcCpu::ExecuteSse(uint8_t op)
{
    // подсказки предвыборки и NOP с ModRM
    if (op == 0x18 || op == 0x0D)
    {
        ModRM mr;
        DecodeModRM(mr);
        return true;
    }

    bool sse = (op >= 0x10 && op <= 0x17) || (op >= 0x28 && op <= 0x2F) || (op >= 0x50 && op <= 0x7F) ||
        op == 0xC2 || op == 0xC3 || (op >= 0xC4 && op <= 0xC6) || (op >= 0xD0 && op < 0xFF);     // 0F FF — ловушка HLE

    if (!sse)
    {
        return false;
    }

    // 0: без префикса (ps), 1: 66 (pd / целые), 2: F2 (sd), 3: F3 (ss)
    int pfx = repPrefix == 0xF3 ? 3 : (repPrefix == 0xF2 ? 2 : (prefix66 ? 1 : 0));

    // MOVNTI m32, r32 — обычная инструкция без XMM
    if (op == 0xC3 && pfx == 0)
    {
        ModRM mr;
        DecodeModRM(mr);

        if (mr.isReg)
        {
            SseFault(6);
        }

        SseSetRm(mr, SseGpr(mr.reg));        // MOVNTI m32/m64, r
        return true;
    }

    // MMX: те же опкоды без префикса (не требует CR4.OSFXSR)
    if (pfx == 0 && ((op >= 0x60 && op <= 0x7F) || op == 0xC4 || op == 0xC5 || (op >= 0xD1 && op != 0xD6 && op < 0xFF)))
    {
        return ExecuteMmx(op);
    }

    if ((cr0 & Cr0EM) || !(cr4 & Cr4OSFXSR))
    {
        SseFault(6);
    }

    if (cr0 & Cr0TS)
    {
        SseFault(7);
    }

    ModRM mr;
    DecodeModRM(mr);

    Xmm& d = xmm[mr.reg];
    Xmm s{};

    auto source = [&](int bytes, bool aligned) { SseRead(mr, s, bytes, aligned); };

    // целочисленные операции 66 0F: только с префиксом 66 (без него — MMX, не поддерживается)
    auto needPd = [&]()
    {
        if (pfx != 1)
        {
            SseFault(6);
        }
    };

    switch (op)
    {
    // ---------------- пересылки ----------------
    case 0x10:
    case 0x11:
    {
        bool store = op == 0x11;

        if (pfx == 3 || pfx == 2)
        {
            int bytes = pfx == 3 ? 4 : 8;

            if (store)
            {
                Xmm v{};

                std::memcpy(&v, &d, (size_t)bytes);

                if (mr.isReg)
                {
                    std::memcpy(&xmm[mr.rm], &v, (size_t)bytes);
                }
                else
                {
                    SseWrite(mr, v, bytes, false);
                }
            }
            else if (mr.isReg)
            {
                std::memcpy(&d, &xmm[mr.rm], (size_t)bytes);
            }
            else
            {
                source(bytes, false);
                d = s;      // из памяти — остальное обнуляется
            }

            return true;
        }

        if (store)
        {
            SseWrite(mr, d, 16, false);
        }
        else
        {
            source(16, false);
            d = s;
        }

        return true;
    }

    case 0x12:
    case 0x13:
        // MOVLPS/MOVLPD; 0F 12 reg-reg — MOVHLPS
        if (op == 0x12)
        {
            if (mr.isReg)
            {
                d.q[0] = xmm[mr.rm].q[1];
            }
            else
            {
                source(8, false);
                d.q[0] = s.q[0];
            }
        }
        else
        {
            Xmm v{};

            v.q[0] = d.q[0];
            SseWrite(mr, v, 8, false);
        }

        return true;

    case 0x16:
    case 0x17:
        // MOVHPS/MOVHPD; 0F 16 reg-reg — MOVLHPS
        if (op == 0x16)
        {
            if (mr.isReg)
            {
                d.q[1] = xmm[mr.rm].q[0];
            }
            else
            {
                source(8, false);
                d.q[1] = s.q[0];
            }
        }
        else
        {
            Xmm v{};

            v.q[0] = d.q[1];
            SseWrite(mr, v, 8, false);
        }

        return true;

    case 0x14:
    case 0x15:
    {
        source(16, true);

        Xmm res{};

        if (pfx == 1)
        {
            res.q[0] = op == 0x14 ? d.q[0] : d.q[1];
            res.q[1] = op == 0x14 ? s.q[0] : s.q[1];
        }
        else
        {
            int h = op == 0x14 ? 0 : 2;

            res.d[0] = d.d[h];
            res.d[1] = s.d[h];
            res.d[2] = d.d[h + 1];
            res.d[3] = s.d[h + 1];
        }

        d = res;
        return true;
    }

    case 0x28:
        source(16, true);
        d = s;
        return true;

    case 0x29:
        SseWrite(mr, d, 16, true);
        return true;

    case 0x2B:      // MOVNTPS / MOVNTPD
        if (mr.isReg)
        {
            SseFault(6);
        }

        SseWrite(mr, d, 16, true);
        return true;

    case 0x2A:      // CVTSI2SS / CVTSI2SD xmm, r/m32; CVTPI2PS / CVTPI2PD xmm, mm/m64
    {
        if (pfx == 0 || pfx == 1)
        {
            uint64_t v = mr.isReg ? mm[mr.rm] : ((uint64_t)Rd32(mr.seg, mr.off) | ((uint64_t)Rd32(mr.seg, mr.off + 4) << 32));

            int32_t lo = (int32_t)(uint32_t)v;
            int32_t hi = (int32_t)(uint32_t)(v >> 32);

            if (mr.isReg)
            {
                fpu.top = 0;
                mmxUsed = true;

                for (uint8_t& tag : fpu.tag)
                {
                    tag = 0;
                }
            }

            if (pfx == 0)
            {
                d.f[0] = (float)lo;
                d.f[1] = (float)hi;
            }
            else
            {
                d.r[0] = (double)lo;
                d.r[1] = (double)hi;
            }

            return true;
        }

        int64_t v = SseWide() ? (int64_t)SseRm(mr) : (int64_t)(int32_t)SseRm(mr);

        if (pfx == 3)
        {
            d.f[0] = (float)v;
        }
        else
        {
            d.r[0] = (double)v;
        }

        return true;
    }

    case 0x2C:
    case 0x2D:      // CVT(T)SS2SI / CVT(T)SD2SI r32, xmm/m; CVT(T)PS2PI / CVT(T)PD2PI mm, xmm/m
    {
        if (pfx == 0 || pfx == 1)
        {
            source(pfx == 0 ? 8 : 16, pfx == 1);

            double a = pfx == 0 ? (double)s.f[0] : s.r[0];
            double b = pfx == 0 ? (double)s.f[1] : s.r[1];

            uint32_t lo = (uint32_t)ToInt32(a, mxcsr, op == 0x2C);
            uint32_t hi = (uint32_t)ToInt32(b, mxcsr, op == 0x2C);

            mm[mr.reg & 7] = (uint64_t)lo | ((uint64_t)hi << 32);

            fpu.top = 0;
            mmxUsed = true;

            for (uint8_t& tag : fpu.tag)
            {
                tag = 0;
            }

            return true;
        }

        source(pfx == 3 ? 4 : 8, false);

        double v = pfx == 3 ? (double)s.f[0] : s.r[0];

        SseSetGpr(mr.reg, SseWide() ? (uint64_t)ToInt64(v, mxcsr, op == 0x2C) : (uint64_t)(uint32_t)ToInt32(v, mxcsr, op == 0x2C));
        return true;
    }

    case 0x2E:
    case 0x2F:      // (U)COMISS / (U)COMISD
    {
        source(pfx == 1 ? 8 : 4, false);

        double a = pfx == 1 ? d.r[0] : (double)d.f[0];
        double b = pfx == 1 ? s.r[0] : (double)s.f[0];

        bool zf, pf, cf;

        if (std::isnan(a) || std::isnan(b))
        {
            zf = pf = cf = true;
        }
        else
        {
            zf = a == b;
            pf = false;
            cf = a < b;
        }

        SetFlag(FlagZF, zf);
        SetFlag(FlagPF, pf);
        SetFlag(FlagCF, cf);
        SetFlag(FlagOF, false);
        SetFlag(FlagSF, false);
        SetFlag(FlagAF, false);
        return true;
    }

    case 0x50:      // MOVMSKPS / MOVMSKPD
    {
        if (!mr.isReg)
        {
            SseFault(6);
        }

        const Xmm& v = xmm[mr.rm];

        SseSetGpr(mr.reg, pfx == 1
            ? (uint32_t)((v.q[0] >> 63) | ((v.q[1] >> 63) << 1))
            : (uint32_t)((v.d[0] >> 31) | ((v.d[1] >> 31) << 1) | ((v.d[2] >> 31) << 2) | ((v.d[3] >> 31) << 3)));
        return true;
    }

    // ---------------- логика ----------------
    case 0x54: case 0x55: case 0x56: case 0x57:
    case 0xDB: case 0xDF: case 0xEB: case 0xEF:
    {
        if (op >= 0xDB)
        {
            needPd();
        }

        source(16, true);

        for (int i = 0; i < 2; i++)
        {
            uint64_t a = d.q[i], b = s.q[i];

            switch (op)
            {
            case 0x54: case 0xDB: d.q[i] = a & b; break;
            case 0x55: case 0xDF: d.q[i] = ~a & b; break;
            case 0x56: case 0xEB: d.q[i] = a | b; break;
            default: d.q[i] = a ^ b; break;
            }
        }

        return true;
    }

    // ---------------- арифметика ----------------
    case 0x51: case 0x58: case 0x59: case 0x5C: case 0x5D: case 0x5E: case 0x5F:
    {
        // MIN/MAX: выбирается один из операндов как есть (SNaN не превращается в QNaN, как у процессора) —
        // сравнение без перевода в double
        if (op == 0x5D || op == 0x5F)
        {
            int lanes = pfx >= 2 ? 1 : (pfx == 1 ? 2 : 4);
            bool dbl = pfx == 1 || pfx == 2;

            source(pfx == 3 ? 4 : (pfx == 2 ? 8 : 16), pfx < 2);

            for (int i = 0; i < lanes; i++)
            {
                bool first = dbl ? (op == 0x5D ? d.r[i] < s.r[i] : d.r[i] > s.r[i]) : (op == 0x5D ? d.f[i] < s.f[i] : d.f[i] > s.f[i]);

                if (dbl) d.q[i] = first ? d.q[i] : s.q[i];
                else d.d[i] = first ? d.d[i] : s.d[i];
            }

            return true;
        }

        if (pfx == 3)
        {
            source(4, false);
            d.f[0] = (float)FloatOp(op, d.f[0], s.f[0]);
        }
        else if (pfx == 2)
        {
            source(8, false);
            d.r[0] = FloatOp(op, d.r[0], s.r[0]);
        }
        else if (pfx == 1)
        {
            source(16, true);

            for (int i = 0; i < 2; i++)
            {
                d.r[i] = FloatOp(op, d.r[i], s.r[i]);
            }
        }
        else
        {
            source(16, true);

            for (int i = 0; i < 4; i++)
            {
                d.f[i] = (float)FloatOp(op, d.f[i], s.f[i]);
            }
        }

        return true;
    }

    case 0x52:      // RSQRTPS / RSQRTSS
    case 0x53:      // RCPPS / RCPSS
    {
        auto f = [&](float v) { return op == 0x52 ? 1.0f / std::sqrt(v) : 1.0f / v; };

        if (pfx == 3)
        {
            source(4, false);
            d.f[0] = f(s.f[0]);
        }
        else if (pfx == 0)
        {
            source(16, true);

            for (int i = 0; i < 4; i++)
            {
                d.f[i] = f(s.f[i]);
            }
        }
        else
        {
            SseFault(6);
        }

        return true;
    }

    case 0x5A:      // CVTPS2PD, CVTPD2PS, CVTSS2SD, CVTSD2SS
    {
        if (pfx == 3)
        {
            source(4, false);
            d.r[0] = (double)s.f[0];
        }
        else if (pfx == 2)
        {
            source(8, false);
            d.f[0] = (float)s.r[0];
        }
        else if (pfx == 1)
        {
            source(16, true);

            Xmm res{};

            res.f[0] = (float)s.r[0];
            res.f[1] = (float)s.r[1];
            d = res;
        }
        else
        {
            source(8, false);

            Xmm res{};

            res.r[0] = (double)s.f[0];
            res.r[1] = (double)s.f[1];
            d = res;
        }

        return true;
    }

    case 0x5B:      // CVTDQ2PS, CVTPS2DQ (66), CVTTPS2DQ (F3)
    {
        source(16, true);

        Xmm res{};

        for (int i = 0; i < 4; i++)
        {
            if (pfx == 0)
            {
                res.f[i] = (float)s.sd[i];
            }
            else
            {
                res.sd[i] = ToInt32(s.f[i], mxcsr, pfx == 3);
            }
        }

        d = res;
        return true;
    }

    case 0xE6:      // CVTTPD2DQ (66), CVTDQ2PD (F3), CVTPD2DQ (F2)
    {
        Xmm res{};

        if (pfx == 3)
        {
            source(8, false);
            res.r[0] = (double)s.sd[0];
            res.r[1] = (double)s.sd[1];
        }
        else if (pfx == 1 || pfx == 2)
        {
            source(16, true);
            res.sd[0] = ToInt32(s.r[0], mxcsr, pfx == 1);
            res.sd[1] = ToInt32(s.r[1], mxcsr, pfx == 1);
        }
        else
        {
            SseFault(6);
        }

        d = res;
        return true;
    }

    case 0xC2:      // CMPPS / CMPPD / CMPSS / CMPSD
    {
        int bytes = pfx == 3 ? 4 : (pfx == 2 ? 8 : 16);

        source(bytes, bytes == 16);

        int predicate = Fetch8();

        if (pfx == 3)
        {
            d.d[0] = Compare(d.f[0], s.f[0], predicate) ? 0xFFFFFFFFu : 0;
        }
        else if (pfx == 2)
        {
            d.q[0] = Compare(d.r[0], s.r[0], predicate) ? ~0ull : 0;
        }
        else if (pfx == 1)
        {
            for (int i = 0; i < 2; i++)
            {
                d.q[i] = Compare(d.r[i], s.r[i], predicate) ? ~0ull : 0;
            }
        }
        else
        {
            for (int i = 0; i < 4; i++)
            {
                d.d[i] = Compare(d.f[i], s.f[i], predicate) ? 0xFFFFFFFFu : 0;
            }
        }

        return true;
    }

    case 0xC6:      // SHUFPS / SHUFPD
    {
        source(16, true);

        int imm = Fetch8();

        Xmm res{};

        if (pfx == 1)
        {
            res.q[0] = d.q[imm & 1];
            res.q[1] = s.q[(imm >> 1) & 1];
        }
        else
        {
            res.d[0] = d.d[imm & 3];
            res.d[1] = d.d[(imm >> 2) & 3];
            res.d[2] = s.d[(imm >> 4) & 3];
            res.d[3] = s.d[(imm >> 6) & 3];
        }

        d = res;
        return true;
    }

    case 0xC4:      // PINSRW xmm, r32/m16, imm8
    {
        needPd();

        uint16_t v = mr.isReg ? (uint16_t)r[mr.rm] : Rd16(mr.seg, mr.off);

        d.w[Fetch8() & 7] = v;
        return true;
    }

    case 0xC5:      // PEXTRW r32, xmm, imm8
        needPd();

        if (!mr.isReg)
        {
            SseFault(6);
        }

        SseSetGpr(mr.reg, xmm[mr.rm].w[Fetch8() & 7]);
        return true;

    // ---------------- MOVD / MOVQ / MOVDQA / MOVDQU ----------------
    case 0x6E:      // MOVD xmm, r/m32; с REX.W — MOVQ xmm, r/m64
        needPd();
        std::memset(&d, 0, sizeof(d));
        d.q[0] = SseRm(mr);
        return true;

    case 0x7E:
        if (pfx == 3)       // MOVQ xmm, xmm/m64
        {
            source(8, false);

            Xmm res{};

            res.q[0] = s.q[0];
            d = res;
            return true;
        }

        needPd();           // MOVD r/m32, xmm; с REX.W — MOVQ r/m64, xmm
        SseSetRm(mr, SseWide() ? d.q[0] : d.d[0]);
        return true;

    case 0xD6:      // MOVQ xmm/m64, xmm; MOVQ2DQ (F3), MOVDQ2Q (F2)
    {
        if ((pfx == 3 || pfx == 2) && mr.isReg)
        {
            fpu.top = 0;
            mmxUsed = true;

            for (uint8_t& tag : fpu.tag)
            {
                tag = 0;
            }

            if (pfx == 3)
            {
                Xmm v{};

                v.q[0] = mm[mr.rm];
                d = v;
            }
            else
            {
                mm[mr.reg & 7] = xmm[mr.rm].q[0];
            }

            return true;
        }

        needPd();

        Xmm v{};

        v.q[0] = d.q[0];

        if (mr.isReg)
        {
            xmm[mr.rm] = v;
        }
        else
        {
            SseWrite(mr, v, 8, false);
        }

        return true;
    }

    case 0x6F:
        if (pfx != 1 && pfx != 3)
        {
            SseFault(6);
        }

        source(16, pfx == 1);
        d = s;
        return true;

    case 0x7F:
    case 0xE7:      // MOVDQA / MOVDQU / MOVNTDQ
        if (op == 0x7F ? (pfx != 1 && pfx != 3) : pfx != 1)
        {
            SseFault(6);
        }

        SseWrite(mr, d, 16, pfx == 1);
        return true;

    case 0x70:      // PSHUFD / PSHUFHW / PSHUFLW
    {
        if (pfx == 0)
        {
            SseFault(6);
        }

        source(16, pfx == 1);

        int imm = Fetch8();

        Xmm res = s;

        if (pfx == 1)
        {
            for (int i = 0; i < 4; i++)
            {
                res.d[i] = s.d[(imm >> (i * 2)) & 3];
            }
        }
        else
        {
            int base = pfx == 3 ? 4 : 0;

            for (int i = 0; i < 4; i++)
            {
                res.w[base + i] = s.w[base + ((imm >> (i * 2)) & 3)];
            }
        }

        d = res;
        return true;
    }

    case 0xF7:      // MASKMOVDQU xmm, xmm: байты по маске в DS:(E)DI
    {
        needPd();

        if (!mr.isReg)
        {
            SseFault(6);
        }

        int s = segOverride >= 0 ? segOverride : DS;
        uint32_t base = ad32 ? r[EDI] : (r[EDI] & 0xFFFF);

        for (int i = 0; i < 16; i++)
        {
            if (xmm[mr.rm].b[i] & 0x80)
            {
                Wr8(s, base + (uint32_t)i, d.b[i]);
            }
        }

        return true;
    }
    case 0xD7:      // PMOVMSKB r32, xmm
    {
        needPd();

        if (!mr.isReg)
        {
            SseFault(6);
        }

        uint32_t mask = 0;

        for (int i = 0; i < 16; i++)
        {
            mask |= (uint32_t)(xmm[mr.rm].b[i] >> 7) << i;
        }

        SseSetGpr(mr.reg, mask);
        return true;
    }

    // ---------------- сдвиги на непосредственное число ----------------
    case 0x71: case 0x72: case 0x73:
    {
        needPd();

        if (!mr.isReg)
        {
            SseFault(6);
        }

        Xmm& v = xmm[mr.rm];

        int count = Fetch8();
        int kind = mr.reg;

        if (op == 0x73 && (kind == 3 || kind == 7))
        {
            // PSRLDQ / PSLLDQ: сдвиг на байты
            Xmm res{};

            int n = std::min(count, 16);

            for (int i = 0; i < 16; i++)
            {
                int from = kind == 3 ? i + n : i - n;

                res.b[i] = (from >= 0 && from < 16) ? v.b[from] : 0;
            }

            v = res;
            return true;
        }

        int width = op == 0x71 ? 16 : (op == 0x72 ? 32 : 64);

        for (int i = 0; i < 128 / width; i++)
        {
            uint64_t x = width == 16 ? v.w[i] : (width == 32 ? v.d[i] : v.q[i]);
            uint64_t res;

            if (kind == 2)
            {
                res = count >= width ? 0 : x >> count;
            }
            else if (kind == 6)
            {
                res = count >= width ? 0 : x << count;
            }
            else if (kind == 4 && width != 64)
            {
                int64_t sx = width == 16 ? (int64_t)(int16_t)x : (int64_t)(int32_t)x;

                res = (uint64_t)(sx >> std::min(count, width - 1));
            }
            else
            {
                SseFault(6);
            }

            if (width == 16) v.w[i] = (uint16_t)res;
            else if (width == 32) v.d[i] = (uint32_t)res;
            else v.q[i] = res;
        }

        return true;
    }

    default:
        break;
    }

    // ---------------- целочисленные операции 66 0F xx над 128 битами ----------------
    needPd();
    source(16, true);

    Xmm res = d;

    if (!SseIntegerOp(op, d, s, res, false))
    {
        SseFault(6);
    }

    d = res;
    return true;
}


bool PcCpu::SseIntegerOp(uint8_t op, const Xmm& d, const Xmm& s, Xmm& res, bool mmx)
{
    switch (op)
    {
    case 0x60: case 0x61: case 0x62: case 0x6C:     // PUNPCKL*
    case 0x68: case 0x69: case 0x6A: case 0x6D:     // PUNPCKH*
    {
        int size = (op == 0x60 || op == 0x68) ? 1 : ((op == 0x61 || op == 0x69) ? 2 : ((op == 0x62 || op == 0x6A) ? 4 : 8));
        int half = op >= 0x68 && op != 0x6C ? 8 : 0;

        if (op == 0x6D)
        {
            half = 8;
        }

        // MMX: 64 бита, «старшая половина» — байты 4..7
        if (mmx)
        {
            if (size == 8)
            {
                return false;
            }

            half = half ? 4 : 0;
        }

        for (int i = 0; i < (mmx ? 4 : 8) / size; i++)
        {
            std::memcpy(&res.b[i * 2 * size], &d.b[half + i * size], (size_t)size);
            std::memcpy(&res.b[i * 2 * size + size], &s.b[half + i * size], (size_t)size);
        }

        break;
    }

    case 0x63: case 0x6B: case 0x67:                 // PACKSSWB, PACKSSDW, PACKUSWB
        if (mmx)
        {
            Xmm r{};

            for (int i = 0; i < 4; i++)
            {
                if (op == 0x6B)
                {
                    if (i < 2)
                    {
                        r.sw[i] = Saturate<int16_t>(d.sd[i]);
                        r.sw[i + 2] = Saturate<int16_t>(s.sd[i]);
                    }
                }
                else if (op == 0x63)
                {
                    r.sb[i] = Saturate<int8_t>(d.sw[i]);
                    r.sb[i + 4] = Saturate<int8_t>(s.sw[i]);
                }
                else
                {
                    r.b[i] = Saturate<uint8_t>((int)d.sw[i]);
                    r.b[i + 4] = Saturate<uint8_t>((int)s.sw[i]);
                }
            }

            res = r;
            break;
        }

        if (op == 0x6B)
        {
            for (int i = 0; i < 4; i++)
            {
                res.sw[i] = Saturate<int16_t>(d.sd[i]);
                res.sw[i + 4] = Saturate<int16_t>(s.sd[i]);
            }
        }
        else
        {
            for (int i = 0; i < 8; i++)
            {
                if (op == 0x63)
                {
                    res.sb[i] = Saturate<int8_t>(d.sw[i]);
                    res.sb[i + 8] = Saturate<int8_t>(s.sw[i]);
                }
                else
                {
                    res.b[i] = Saturate<uint8_t>((int)d.sw[i]);
                    res.b[i + 8] = Saturate<uint8_t>((int)s.sw[i]);
                }
            }
        }

        break;

    case 0x64: for (int i = 0; i < 16; i++) res.b[i] = d.sb[i] > s.sb[i] ? 0xFF : 0; break;
    case 0x65: for (int i = 0; i < 8; i++) res.w[i] = d.sw[i] > s.sw[i] ? 0xFFFF : 0; break;
    case 0x66: for (int i = 0; i < 4; i++) res.d[i] = d.sd[i] > s.sd[i] ? 0xFFFFFFFFu : 0; break;
    case 0x74: for (int i = 0; i < 16; i++) res.b[i] = d.b[i] == s.b[i] ? 0xFF : 0; break;
    case 0x75: for (int i = 0; i < 8; i++) res.w[i] = d.w[i] == s.w[i] ? 0xFFFF : 0; break;
    case 0x76: for (int i = 0; i < 4; i++) res.d[i] = d.d[i] == s.d[i] ? 0xFFFFFFFFu : 0; break;

    // PAND, PANDN, POR, PXOR (для MMX; XMM-вариант обрабатывается раньше)
    case 0xDB: for (int i = 0; i < 2; i++) res.q[i] = d.q[i] & s.q[i]; break;
    case 0xDF: for (int i = 0; i < 2; i++) res.q[i] = ~d.q[i] & s.q[i]; break;
    case 0xEB: for (int i = 0; i < 2; i++) res.q[i] = d.q[i] | s.q[i]; break;
    case 0xEF: for (int i = 0; i < 2; i++) res.q[i] = d.q[i] ^ s.q[i]; break;
    case 0xFC: for (int i = 0; i < 16; i++) res.b[i] = (uint8_t)(d.b[i] + s.b[i]); break;
    case 0xFD: for (int i = 0; i < 8; i++) res.w[i] = (uint16_t)(d.w[i] + s.w[i]); break;
    case 0xFE: for (int i = 0; i < 4; i++) res.d[i] = d.d[i] + s.d[i]; break;
    case 0xD4: for (int i = 0; i < 2; i++) res.q[i] = d.q[i] + s.q[i]; break;
    case 0xF8: for (int i = 0; i < 16; i++) res.b[i] = (uint8_t)(d.b[i] - s.b[i]); break;
    case 0xF9: for (int i = 0; i < 8; i++) res.w[i] = (uint16_t)(d.w[i] - s.w[i]); break;
    case 0xFA: for (int i = 0; i < 4; i++) res.d[i] = d.d[i] - s.d[i]; break;
    case 0xFB: for (int i = 0; i < 2; i++) res.q[i] = d.q[i] - s.q[i]; break;

    case 0xEC: for (int i = 0; i < 16; i++) res.sb[i] = Saturate<int8_t>((int)d.sb[i] + s.sb[i]); break;
    case 0xED: for (int i = 0; i < 8; i++) res.sw[i] = Saturate<int16_t>((int)d.sw[i] + s.sw[i]); break;
    case 0xDC: for (int i = 0; i < 16; i++) res.b[i] = Saturate<uint8_t>((int)d.b[i] + s.b[i]); break;
    case 0xDD: for (int i = 0; i < 8; i++) res.w[i] = Saturate<uint16_t>((int)d.w[i] + s.w[i]); break;
    case 0xE8: for (int i = 0; i < 16; i++) res.sb[i] = Saturate<int8_t>((int)d.sb[i] - s.sb[i]); break;
    case 0xE9: for (int i = 0; i < 8; i++) res.sw[i] = Saturate<int16_t>((int)d.sw[i] - s.sw[i]); break;
    case 0xD8: for (int i = 0; i < 16; i++) res.b[i] = Saturate<uint8_t>((int)d.b[i] - s.b[i]); break;
    case 0xD9: for (int i = 0; i < 8; i++) res.w[i] = Saturate<uint16_t>((int)d.w[i] - s.w[i]); break;

    case 0xDA: for (int i = 0; i < 16; i++) res.b[i] = std::min(d.b[i], s.b[i]); break;
    case 0xDE: for (int i = 0; i < 16; i++) res.b[i] = std::max(d.b[i], s.b[i]); break;
    case 0xEA: for (int i = 0; i < 8; i++) res.sw[i] = std::min(d.sw[i], s.sw[i]); break;
    case 0xEE: for (int i = 0; i < 8; i++) res.sw[i] = std::max(d.sw[i], s.sw[i]); break;
    case 0xE0: for (int i = 0; i < 16; i++) res.b[i] = (uint8_t)((d.b[i] + s.b[i] + 1) >> 1); break;
    case 0xE3: for (int i = 0; i < 8; i++) res.w[i] = (uint16_t)((d.w[i] + s.w[i] + 1) >> 1); break;

    case 0xD5: for (int i = 0; i < 8; i++) res.w[i] = (uint16_t)(d.sw[i] * s.sw[i]); break;
    case 0xE5: for (int i = 0; i < 8; i++) res.w[i] = (uint16_t)((d.sw[i] * s.sw[i]) >> 16); break;
    case 0xE4: for (int i = 0; i < 8; i++) res.w[i] = (uint16_t)(((uint32_t)d.w[i] * s.w[i]) >> 16); break;
    case 0xF4: for (int i = 0; i < 2; i++) res.q[i] = (uint64_t)d.d[i * 2] * s.d[i * 2]; break;
    case 0xF5: for (int i = 0; i < 4; i++) res.sd[i] = d.sw[i * 2] * s.sw[i * 2] + d.sw[i * 2 + 1] * s.sw[i * 2 + 1]; break;

    case 0xF6:      // PSADBW
        for (int h = 0; h < 2; h++)
        {
            uint32_t sum = 0;

            for (int i = 0; i < 8; i++)
            {
                sum += (uint32_t)std::abs((int)d.b[h * 8 + i] - (int)s.b[h * 8 + i]);
            }

            res.q[h] = sum;
        }

        break;

    // сдвиги на число из XMM
    case 0xD1: case 0xD2: case 0xD3: case 0xE1: case 0xE2: case 0xF1: case 0xF2: case 0xF3:
    {
        uint64_t count = s.q[0];

        int width = (op == 0xD1 || op == 0xE1 || op == 0xF1) ? 16 : ((op == 0xD2 || op == 0xE2 || op == 0xF2) ? 32 : 64);
        bool left = op >= 0xF1;
        bool arith = op == 0xE1 || op == 0xE2;

        for (int i = 0; i < 128 / width; i++)
        {
            uint64_t x = width == 16 ? d.w[i] : (width == 32 ? d.d[i] : d.q[i]);
            uint64_t v;

            if (arith)
            {
                int64_t sx = width == 16 ? (int64_t)(int16_t)x : (int64_t)(int32_t)x;

                v = (uint64_t)(sx >> std::min<uint64_t>(count, (uint64_t)width - 1));
            }
            else if (count >= (uint64_t)width)
            {
                v = 0;
            }
            else
            {
                v = left ? x << count : x >> count;
            }

            if (width == 16) res.w[i] = (uint16_t)v;
            else if (width == 32) res.d[i] = (uint32_t)v;
            else res.q[i] = v;
        }

        break;
    }

    default:
        return false;
    }

    return true;
}


// ============================================================
// MMX
// ============================================================

bool PcCpu::ExecuteMmx(uint8_t op)
{
    if (cr0 & Cr0EM)
    {
        SseFault(6);
    }

    if (cr0 & Cr0TS)
    {
        SseFault(7);
    }

    if (op == 0x77)     // EMMS
    {
        for (uint8_t& tag : fpu.tag)
        {
            tag = 3;
        }

        mmxUsed = false;
        return true;
    }

    ModRM mr;
    DecodeModRM(mr);

    // регистры MMX занимают стек x87: все метки «заняты», вершина 0
    fpu.top = 0;

    for (uint8_t& tag : fpu.tag)
    {
        tag = 0;
    }

    mmxUsed = true;

    uint64_t& d = mm[mr.reg & 7];

    auto load = [&]() -> uint64_t
    {
        if (mr.isReg)
        {
            return mm[mr.rm];
        }

        return (uint64_t)Rd32(mr.seg, mr.off) | ((uint64_t)Rd32(mr.seg, mr.off + 4) << 32);
    };

    auto store = [&](uint64_t v)
    {
        if (mr.isReg)
        {
            mm[mr.rm] = v;
            return;
        }

        SegAddr(mr.seg, mr.off, 8, true);
        Wr32(mr.seg, mr.off, (uint32_t)v);
        Wr32(mr.seg, mr.off + 4, (uint32_t)(v >> 32));
    };

    switch (op)
    {
    case 0x6E:      // MOVD mm, r/m32 (REX.W — MOVQ mm, r/m64)
        d = SseRm(mr);
        return true;

    case 0x7E:      // MOVD r/m32, mm (REX.W — MOVQ r/m64, mm)
        SseSetRm(mr, SseWide() ? d : (uint32_t)d);
        return true;

    case 0x6F:      // MOVQ mm, mm/m64
        d = load();
        return true;

    case 0x7F:      // MOVQ mm/m64, mm
    case 0xE7:      // MOVNTQ
        store(d);
        return true;

    case 0x70:      // PSHUFW
    {
        uint64_t s = load();
        int imm = Fetch8();
        uint64_t res = 0;

        for (int i = 0; i < 4; i++)
        {
            res |= ((s >> (16 * ((imm >> (2 * i)) & 3))) & 0xFFFF) << (16 * i);
        }

        d = res;
        return true;
    }

    case 0x71: case 0x72: case 0x73:
    {
        if (!mr.isReg || (op == 0x73 && (mr.reg == 3 || mr.reg == 7)))
        {
            SseFault(6);
        }

        Xmm v{}, count{}, res{};

        v.q[0] = mm[mr.rm];
        count.q[0] = Fetch8();

        // как D1..F3 со счётчиком в регистре
        static const uint8_t forms[3][8] = {
            { 0, 0, 0xD1, 0, 0xE1, 0, 0xF1, 0 },
            { 0, 0, 0xD2, 0, 0xE2, 0, 0xF2, 0 },
            { 0, 0, 0xD3, 0, 0, 0, 0xF3, 0 },
        };

        uint8_t form = forms[op - 0x71][mr.reg];

        if (!form || !SseIntegerOp(form, v, count, res, true))
        {
            SseFault(6);
        }

        mm[mr.rm] = res.q[0];
        return true;
    }

    case 0xC4:      // PINSRW mm, r32/m16, imm8
    {
        uint16_t v = mr.isReg ? (uint16_t)r[mr.rm] : Rd16(mr.seg, mr.off);
        int at = (Fetch8() & 3) * 16;

        d = (d & ~(0xFFFFull << at)) | ((uint64_t)v << at);
        return true;
    }

    case 0xC5:      // PEXTRW r32, mm, imm8
        if (!mr.isReg)
        {
            SseFault(6);
        }

        SseSetGpr(mr.reg, (uint32_t)((mm[mr.rm] >> ((Fetch8() & 3) * 16)) & 0xFFFF));
        return true;

    case 0xD7:      // PMOVMSKB r32, mm
    {
        if (!mr.isReg)
        {
            SseFault(6);
        }

        uint32_t mask = 0;

        for (int i = 0; i < 8; i++)
        {
            mask |= (uint32_t)((mm[mr.rm] >> (8 * i + 7)) & 1) << i;
        }

        SseSetGpr(mr.reg, mask);
        return true;
    }

    case 0xF7:      // MASKMOVQ
    {
        if (!mr.isReg)
        {
            SseFault(6);
        }

        int s = segOverride >= 0 ? segOverride : DS;
        uint32_t base = ad32 ? r[EDI] : (r[EDI] & 0xFFFF);

        for (int i = 0; i < 8; i++)
        {
            if ((mm[mr.rm] >> (8 * i + 7)) & 1)
            {
                Wr8(s, base + (uint32_t)i, (uint8_t)(d >> (8 * i)));
            }
        }

        return true;
    }

    default:
        break;
    }

    Xmm a{}, b{}, res{};

    a.q[0] = d;
    b.q[0] = load();
    res = a;

    if (!SseIntegerOp(op, a, b, res, true))
    {
        SseFault(6);
    }

    d = res.q[0];
    return true;
}


// регистр или память r/m32 (r/m64 с REX.W) для SSE/MMX
uint64_t PcCpu::SseRm(const ModRM& mr)
{
    if (mr.isReg)
    {
        return SseGpr(mr.rm);
    }

    uint64_t v = Rd32(mr.seg, mr.off);

    if (SseWide())
    {
        v |= (uint64_t)Rd32(mr.seg, mr.off + 4) << 32;
    }

    return v;
}


void PcCpu::SseSetRm(const ModRM& mr, uint64_t v)
{
    if (mr.isReg)
    {
        SseSetGpr(mr.rm, v);
        return;
    }

    Wr32(mr.seg, mr.off, (uint32_t)v);

    if (SseWide())
    {
        Wr32(mr.seg, mr.off + 4, (uint32_t)(v >> 32));
    }
}