#pragma once
#include <cstdint>
#include <cstring>

namespace
{

    // операнд ModRM в 64-битном режиме
    struct Op64
    {
        bool isReg = false;
        int reg = 0;
        int base = -1;
        int index = -1;
        int scale = 0;
        int64_t disp = 0;
        bool ripRel = false;
    };

    // разбор ModRM (+SIB, disp); возвращает длину; regField — поле reg (с REX.R)
    inline uint32_t JitModRM64(const uint8_t* p, uint8_t rex, Op64& o, int& regField)
    {
        uint8_t m = p[0];
        int mod = m >> 6, rm = m & 7;
        uint32_t len = 1;

        regField = ((m >> 3) & 7) | ((rex & 4) ? 8 : 0);

        if (mod == 3)
        {
            o.isReg = true;
            o.reg = rm | ((rex & 1) ? 8 : 0);
            return len;
        }

        if (rm == 4)
        {
            uint8_t sib = p[len++];
            int idx = ((sib >> 3) & 7) | ((rex & 2) ? 8 : 0);
            int base = sib & 7;

            o.scale = sib >> 6;
            o.index = idx == 4 ? -1 : idx;

            if (base == 5 && mod == 0)
            {
                int32_t d; std::memcpy(&d, p + len, 4); len += 4;
                o.disp = d;
            }
            else
            {
                o.base = base | ((rex & 1) ? 8 : 0);
            }
        }
        else if (rm == 5 && mod == 0)
        {
            int32_t d; std::memcpy(&d, p + len, 4); len += 4;
            o.disp = d;
            o.ripRel = true;
            return len;
        }
        else
        {
            o.base = rm | ((rex & 1) ? 8 : 0);
        }

        if (mod == 1) { o.disp += (int8_t)p[len]; len += 1; }
        else if (mod == 2) { int32_t d; std::memcpy(&d, p + len, 4); len += 4; o.disp += d; }

        return len;
    }

    struct JitMoveRun
    {
        int base = -1;
        int regs[8];
        int64_t disp[8];
        int64_t low = 0, high = 0;
        unsigned n = 0;
    };

    // p points to the first opcode, after its prefixes. Combine only same-width
    // loads OR stores with the same base. Never inspect the next code page.
    // 64 bytes is the maximum range representable by the ARM64 retry stub.
    inline uint32_t DecodeMoveRun(JitMoveRun& r, const uint8_t* p, uint32_t avail,
        uint8_t rex, uint8_t prefix, unsigned width, unsigned limit, bool store)
    {
        const bool vec = width == 16;
        const unsigned opBytes = vec ? 2 : 1;
        uint32_t len = 0;
        while (r.n < 8 && r.n < limit && avail - len >= 10)
        {
            const uint8_t* q = p + len;
            uint8_t rx = rex;
            if (r.n)
            {
                if (prefix && *q++ != prefix) break;
                rx = ((*q & 0xF0) == 0x40) ? *q++ : 0;
                if (!vec && ((rx ^ rex) & 8)) break;
                if (q[0] != p[0] || (vec && q[1] != p[1])) break;
            }
            Op64 o;
            int reg;
            const uint32_t ml = JitModRM64(q + opBytes, rx, o, reg);
            if (o.isReg || o.ripRel || o.index >= 0 || o.base < 0) break;
            if (r.n)
            {
                if (o.base != r.base || ((o.disp - r.low) & (width - 1))) break;
                const int64_t lo = o.disp < r.low ? o.disp : r.low;
                const int64_t hi = o.disp > r.high ? o.disp : r.high;
                if (hi - lo + width > 64) break;
                r.low = lo;
                r.high = hi;
            }
            else
            {
                r.base = o.base;
                r.low = r.high = o.disp;
            }
            r.regs[r.n] = reg;
            r.disp[r.n++] = o.disp;
            len = uint32_t(q - p) + opBytes + ml;
            if (!vec && !store && reg == r.base) break;
        }
        return r.n >= 2 ? len : 0;
    }
}
