#include <sstream>
#include "PcJitTest.h"
#include "PcJitMemoryRun.h"

#include "PcMachine.h"
#include "X86Emitter.h"

#include <chrono>
#include <cstdio>
#include <cstring>
#include <memory>
#include <random>
#include <vector>


// Проверка JIT против интерпретатора на случайном коде в плоском 32-битном защищённом режиме (то, что переводит
// JIT ARM64): одна и та же последовательность инструкций с одним состоянием — регистры, флаги и память
// должны совпасть до бита. Работает на любом хосте (на x64 проверяет его JIT). Плюс замер скорости.

namespace
{
    const uint32_t CodeAt = 0x20000;
    const uint32_t DataAt = 0x80000;
    const uint32_t StackTop = 0x90000;
    const uint32_t Mark = 0x4F0;

    // перевод в плоский 32-битный режим (интерпретатором): GDT, PE, дальний переход, сегменты, CLI
    void EnterFlat(PcMachine& m)
    {
        X86Emitter e(0x7C00);
        e.Byte(0xFA);
        e.Bytes({ 0x0F, 0x01, 0x16 }); e.Abs16("gdtr");
        e.Bytes({ 0x0F, 0x20, 0xC0, 0x0C, 0x01, 0x0F, 0x22, 0xC0 });
        e.Bytes({ 0x66, 0xEA }); e.Abs32("pm"); e.Word(0x08);
        e.Label("pm");
        e.Bytes({ 0x66, 0xB8, 0x10, 0x00, 0x8E, 0xD8, 0x8E, 0xC0, 0x8E, 0xD0 });
        e.Byte(0xF4);
        e.Align(8);
        e.Label("gdt");
        e.Bytes({ 0, 0, 0, 0, 0, 0, 0, 0 });
        e.Bytes({ 0xFF, 0xFF, 0, 0, 0, 0x9A, 0xCF, 0 });
        e.Bytes({ 0xFF, 0xFF, 0, 0, 0, 0x92, 0xCF, 0 });
        e.Bytes({ 0xFF, 0xFF, 0, 0, 0, 0x9A, 0xAF, 0 });       // 18h: 64-битный код
        e.Label("gdtr");
        e.Word(4 * 8 - 1);
        e.Abs32("gdt");
        e.Finish();

        std::memcpy(m.ram + e.origin, e.code.data(), e.code.size());

        PcCpu& c = m.cpu;
        c.Reset();

        for (int s = 0; s < 6; s++)
        {
            c.LoadSegReal(s, 0);
        }

        c.r[PcCpu::ESP] = 0x7000;
        c.eip = e.origin;
        c.eflags = 2;
        c.halted = false;

        for (int i = 0; i < 1000 && !c.halted; i++)
        {
            c.Step();
        }
    }

    struct Gen
    {
        std::mt19937 rng;
        std::vector<uint8_t> b;

        explicit Gen(uint32_t seed) : rng(seed) {}

        uint32_t R(uint32_t n) { return rng() % n; }
        uint32_t Imm() { uint32_t v = rng(); switch (R(4)) { case 0: return v & 0xFF; case 1: return (uint32_t)(int32_t)(int8_t)v; case 2: return v & 0x80000000u ? 0x7FFFFFFF : 0; default: return v; } }

        // приёмник 32: не EBX (база данных) и не ESP
        int Dst() { static const int d[6] = { 0, 1, 2, 5, 6, 7 }; return d[R(6)]; }
        int Src() { static const int s[7] = { 0, 1, 2, 3, 5, 6, 7 }; return s[R(7)]; }
        // 8-битный приёмник: AL CL DL AH CH DH (не BL/BH)
        int Dst8() { static const int d[6] = { 0, 1, 2, 4, 5, 6 }; return d[R(6)]; }

        void B(uint8_t v) { b.push_back(v); }
        void D(uint32_t v) { for (int i = 0; i < 4; i++) b.push_back((uint8_t)(v >> (8 * i))); }

        // [ebx + disp8]
        void Mem(int reg) { B((uint8_t)(0x43 | (reg << 3))); B((uint8_t)(R(32) * 4)); }

        void One()
        {
            static const int aluOps[8] = { 0, 1, 2, 3, 4, 5, 6, 7 };

            // BND (F2) перед переходами: bnd jcc через inc esi; bnd call / bnd ret 4
            if (R(30) == 0) { B(0xF2); B((uint8_t)(0x70 + R(16))); B(1); B(0x46); return; }
            if (R(30) == 0) { const uint8_t c[] = { 0x6A, 0x00, 0xF2, 0xE8, 0x02, 0x00, 0x00, 0x00, 0xEB, 0x04, 0xF2, 0xC2, 0x04, 0x00 }; for (uint8_t v : c) B(v); return; }

            // сессия 32, часть 5: 16-битные сдвиги (66 C1/D1) и D2 (r/m8, CL) — Half-Life
            if (R(12) == 0)
            {
                int q = (int)R(5);
                uint8_t sop = (uint8_t)R(8);
                if (q == 0) { B(0x66); B(0xC1); B((uint8_t)(0xC0 | (sop << 3) | Dst())); B((uint8_t)R(34)); }
                else if (q == 1) { B(0x66); B(0xD1); B((uint8_t)(0xC0 | (sop << 3) | Dst())); }
                else if (q == 2) { B(0x66); B(0xC1); Mem(sop); B((uint8_t)R(20)); }
                else if (q == 3) { B(0xD2); B((uint8_t)(0xC0 | (sop << 3) | Dst8())); }
                else { B(0xD2); Mem(sop); }
                return;
            }

            // сессия 32: BSWAP, DIV/IDIV r32 без #DE (делитель 1..0x7FFF, EDX подготовлен), LFENCE
            if (R(20) == 0)
            {
                static const int divs[3] = { 1, 6, 7 };      // ECX ESI EDI
                int r = divs[R(3)];
                int q = (int)R(4);
                if (q == 0) { int d = (int)R(8); if (d == 4) d = 0; B(0x0F); B((uint8_t)(0xC8 + d)); }
                else if (q == 1) { B(0x0F); B(0xAE); B(0xE8); }
                else
                {
                    B(0x81); B((uint8_t)(0xE0 | r)); D(0x7FFF);     // and r, 7FFFh
                    B(0x83); B((uint8_t)(0xC8 | r)); B(1);          // or r, 1
                    if (q == 2) { B(0x31); B(0xD2); B(0xF7); B((uint8_t)(0xF0 | r)); }     // xor edx, edx; div r
                    else { B(0x99); B(0xF7); B((uint8_t)(0xF8 | r)); }                     // cdq; idiv r
                }
                return;
            }

            switch (R(60))
            {
            case 56: { int q = (int)R(4); B(q < 2 ? 0xD8 : 0xDC); Mem(2 + (q & 1)); break; }                                         // FCOM(P) m32/m64
            case 57: { int q = (int)R(4); if (q == 0) { B(0xD8); B((uint8_t)(0xD0 + R(16))); } else if (q == 1) { B(0xDF); B(0xE0); }
                else if (q == 2) { B(0xD9); B(R(2) ? 0xE8 : 0xEE); } else { B(0xD9); Mem(7); B(0xD9); B(0x6B); B((uint8_t)(b[b.size() - 3])); } break; }   // FCOM ST(i), FNSTSW AX, FLD1/FLDZ, FNSTCW+FLDCW
            case 58: { B(0xDF); Mem(7); break; }                                                                                     // FISTP m64
            case 59: { static const int ar[6] = { 0, 1, 4, 5, 6, 7 }; B(0xDA); Mem(ar[R(6)]); break; }                               // FIADD... m32int
            case 52: { static const uint8_t ops[] = { 0xFC, 0xFD, 0xFE, 0xF8, 0xF9, 0xFA, 0xDC, 0xDD, 0xEC, 0xED, 0xD8, 0xD9, 0xE8, 0xE9, 0xD5, 0xE5, 0xF5,
                0xDB, 0xDF, 0xEB, 0xEF, 0x74, 0x75, 0x76, 0x64, 0x65, 0x66, 0x60, 0x61, 0x62, 0x68, 0x69, 0x6A, 0x6B, 0x63, 0x67 };
                B(0x0F); B(ops[R(sizeof(ops))]); if (R(2)) B((uint8_t)(0xC0 | (R(8) << 3) | R(8))); else Mem(R(8)); break; }       // MMX mm, mm/m64
            case 53: { static const uint8_t sh[8][2] = { { 0x71, 2 }, { 0x71, 4 }, { 0x71, 6 }, { 0x72, 2 }, { 0x72, 4 }, { 0x72, 6 }, { 0x73, 2 }, { 0x73, 6 } };
                int q = (int)R(8); B(0x0F); B(sh[q][0]); B((uint8_t)(0xC0 | (sh[q][1] << 3) | R(8))); B((uint8_t)(R(3) ? R(20) : R(70))); break; }   // сдвиги MMX
            case 54: B(0x0F); if (R(2)) { B(0x6E); if (R(2)) B((uint8_t)(0xC0 | (R(8) << 3) | Src())); else Mem(R(8)); }
                else { B(0x7E); if (R(2)) B((uint8_t)(0xC0 | (R(8) << 3) | Dst())); else Mem(R(8)); } break;                         // MOVD
            case 55: B(0x0F); B(0x77); break;                                                                                      // EMMS
            case 46: { static const int so[4] = { 4, 5, 6, 7 }; B(0xD3); B((uint8_t)(0xC0 | (so[R(4)] << 3) | Dst())); break; }   // сдвиг r32, cl
            case 47: { static const int so[3] = { 4, 5, 7 }; B(0xD3); Mem(so[R(3)]); break; }                                      // сдвиг [m], cl
            case 48: B(0x66); if (R(2)) { B((uint8_t)(aluOps[R(8)] * 8 + 1 + 2 * R(2))); B((uint8_t)(0xC0 | (Dst() << 3) | Dst())); }
                else { B((uint8_t)(aluOps[R(8)] * 8 + 1 + 2 * R(2))); Mem(Dst()); } break;                                          // alu r16/[m16]
            case 49: B(0x66); if (R(2)) { B(0x83); B((uint8_t)(0xC0 | (R(8) << 3) | Dst())); B((uint8_t)Imm()); }
                else { uint32_t v = Imm(); B(0x81); B((uint8_t)(0xC0 | (R(8) << 3) | Dst())); B((uint8_t)v); B((uint8_t)(v >> 8)); } break;   // alu r16, imm
            case 50: if (R(2)) { B(0x87); if (R(2)) B((uint8_t)(0xC0 | (Dst() << 3) | Dst())); else Mem(Dst()); }
                else { B(0x86); if (R(2)) B((uint8_t)(0xC0 | (Dst8() << 3) | Dst8())); else Mem(Dst8()); } break;                   // xchg
            case 51: B((uint8_t)(R(2) ? 0x99 : 0x98)); break;                                                                        // cdq / cwde
            // x87: загрузка, запись, арифметика с памятью и регистрами (данные — случайные: NaN/бесконечности тоже)
            case 44: { static const int so[5] = { 0, 1, 4, 5, 7 }; bool one = R(2) != 0; B((uint8_t)(one ? 0xD0 : 0xC0));
                if (R(2)) B((uint8_t)(0xC0 | (so[R(5)] << 3) | Dst8())); else Mem(so[R(5)]); if (!one) B((uint8_t)R(10)); break; }   // сдвиги r/m8
            case 45: B(0xF7); if (R(2)) B((uint8_t)(0xC0 | ((4 + R(2)) << 3) | Src())); else Mem((int)(4 + R(2))); break;   // mul/imul r/m32
            case 42: { int q = (int)R(3); if (q == 2) { B(0x9B); break; } B(0x0F); B((uint8_t)(q ? 0x7F : 0x6F)); if (R(2)) Mem(R(8)); else B((uint8_t)(0xC0 | (R(8) << 3) | R(8))); break; }   // MOVQ MMX, FWAIT
            case 43: { int q = (int)R(4); B(0xDB); Mem(q < 2 ? 3 : 2); break; }                                     // FIST(P) m32
            case 38: { static const uint8_t ld[3][2] = { { 0xD9, 0 }, { 0xDD, 0 }, { 0xDB, 0 } }; int q = (int)R(3); B(ld[q][0]); Mem(ld[q][1]); break; }
            case 39: { static const uint8_t st[5][2] = { { 0xD9, 3 }, { 0xDD, 3 }, { 0xDB, 3 }, { 0xD9, 2 }, { 0xDD, 2 } }; int q = (int)R(5); B(st[q][0]); Mem(st[q][1]); break; }
            case 40: { static const int ar[6] = { 0, 1, 4, 5, 6, 7 }; B((uint8_t)(R(2) ? 0xD8 : 0xDC)); Mem(ar[R(6)]); break; }
            case 41: { static const uint8_t rg[9] = { 0xC0, 0xC8, 0xE0, 0xE1, 0xD8, 0xD0, 0xC0, 0xC8, 0xE8 };
                static const uint8_t op[9] = { 0xD9, 0xD9, 0xD9, 0xD9, 0xDD, 0xDD, 0xD8, 0xDC, 0xDE };
                int q = (int)R(9); B(op[q]); uint8_t m2 = rg[q];
                if (q == 6 || q == 7) { static const int ar[6] = { 0, 1, 4, 5, 6, 7 }; m2 = (uint8_t)(0xC0 | (ar[R(6)] << 3)); }
                if (q == 8) { static const int ar[6] = { 0, 1, 4, 5, 6, 7 }; m2 = (uint8_t)(0xC0 | (ar[R(6)] << 3)); }
                if (m2 != 0xE0 && m2 != 0xE1 || q >= 6) m2 = (uint8_t)(m2 | R(8));
                B(m2); break; }
            case 0: B((uint8_t)(aluOps[R(8)] * 8 + 1)); B((uint8_t)(0xC0 | (Src() << 3) | Dst())); break;          // alu r, r
            case 1: B((uint8_t)(aluOps[R(8)] * 8 + 3)); Mem(Dst()); break;                                         // alu r, [m]
            case 2: B((uint8_t)(aluOps[R(8)] * 8 + 1)); Mem(Src()); break;                                         // alu [m], r
            case 3: B((uint8_t)(aluOps[R(8)] * 8 + 0)); B((uint8_t)(0xC0 | (R(8) << 3) | Dst8())); break;          // alu r8, r8
            case 4: B(0x83); B((uint8_t)(0xC0 | (R(8) << 3) | Dst())); B((uint8_t)Imm()); break;
            case 5: B(0x81); B((uint8_t)(0xC0 | (R(8) << 3) | Dst())); D(Imm()); break;
            case 6: B(0x80); B((uint8_t)(0xC0 | (R(8) << 3) | Dst8())); B((uint8_t)Imm()); break;
            case 7: B(0x83); Mem(R(8)); B((uint8_t)Imm()); break;
            case 8: B(0x85); B((uint8_t)(0xC0 | (Src() << 3) | Src())); break;
            case 9: B((uint8_t)(R(2) ? 0x40 : 0x48) + (uint8_t)Dst()); break;                                       // inc/dec
            case 10: B(0xFF); Mem(R(2)); break;                                                                    // inc/dec [m]
            case 11: B(0xFE); B((uint8_t)(0xC0 | (R(2) << 3) | Dst8())); break;
            case 12: B(0x89); Mem(Src()); break;
            case 13: B(0x8B); Mem(Dst()); break;
            case 14: B((uint8_t)(0xB8 + Dst())); D(Imm()); break;
            case 15: B(0xC7); Mem(0); D(Imm()); break;
            case 16: B(0x8A); B((uint8_t)(0x43 | (Dst8() << 3))); B((uint8_t)R(128)); break;
            case 17: B(0x88); B((uint8_t)(0x43 | (R(8) << 3))); B((uint8_t)R(128)); break;
            case 18: B(0x8D); B((uint8_t)(0x44 | (Dst() << 3))); B((uint8_t)((R(4) << 6) | (Src() << 3) | 3)); B((uint8_t)Imm()); break;  // lea
            case 19: { static const uint8_t ops[4] = { 0xB6, 0xBE, 0xB7, 0xBF }; uint8_t o = ops[R(4)]; B(0x0F); B(o);
                if (o == 0xB6 || o == 0xBE) { if (R(2)) B((uint8_t)(0xC0 | (Dst() << 3) | R(8))); else Mem(Dst()); } else Mem(Dst()); break; }
            case 20: B((uint8_t)(0x50 + Src())); B((uint8_t)(0x58 + Dst())); break;                                // push / pop
            case 21: B(0x0F); B((uint8_t)(0x90 + R(16))); B((uint8_t)(0xC0 | Dst8())); break;                      // setcc
            case 22: B(0x0F); B((uint8_t)(0x40 + R(16))); B((uint8_t)(0xC0 | (Dst() << 3) | Src())); break;        // cmovcc
            case 23: B((uint8_t)(0x70 + R(16))); B(1); B(0x40); break;                                            // jcc через inc eax
            case 24: B(0x0F); B((uint8_t)(0x80 + R(16))); D(1); B(0x41); break;                                   // jcc near через inc ecx
            case 25: B(0xE8); D(1); B(0x40); B(0x83); B(0xC4); B(0x04); break;                                    // call; add esp, 4
            case 26: { static const int sops[5] = { 0, 1, 4, 5, 7 }; B(0xC1); B((uint8_t)(0xC0 | (sops[R(5)] << 3) | Dst())); B((uint8_t)R(40)); B(0x85); B(0xC0); break; }   // сдвиги (интерпретатор); OF после сдвига не определён — test задаёт флаги
            case 27: B((uint8_t)(R(2) ? 0x11 : 0x19)); B((uint8_t)(0xC0 | (Src() << 3) | Dst())); break;          // adc/sbb
            case 28: B(0x6A); B((uint8_t)Imm()); B((uint8_t)(0x58 + Dst())); break;                                // push imm8; pop
            case 29: B((uint8_t)(0xA0 + R(4))); D(DataAt + 0x200 + R(64) * 4); break;                         // mov al/eax <-> [moffs]
            case 30: B(0x55); B(0x89); B(0xE5); B(0x50); B(0xC9); break;                                            // push ebp; mov ebp, esp; push eax; leave
            case 31: B(0x9C); B((uint8_t)(0x58 + Dst())); break;                                                    // pushf; pop r
            case 32: { int r = (int)R(3); B(0xF7); B((uint8_t)(0xC0 | ((r == 0 ? 0 : r + 1) << 3) | Dst())); if (r == 0) D(Imm()); break; }  // test/not/neg
            case 33: B(0xF6); Mem(R(2) ? 2 : 3); break;                                                             // not/neg byte [m]
            case 34: B(0x69); B((uint8_t)(0xC0 | (Dst() << 3) | Src())); D(Imm()); break;                           // imul r, r, imm32
            case 35: B(0x6B); Mem(Dst()); B((uint8_t)Imm()); break;                                                 // imul r, [m], imm8
            case 36: B(0x0F); B(0xAF); B((uint8_t)(0xC0 | (Dst() << 3) | Src())); break;                            // imul r, r
            case 37: B(0xD1); B((uint8_t)(0xC0 | ((R(2) ? 4 : 5) << 3) | Dst())); break;                            // shl/shr r, 1
            default: B(0x68); D(Imm()); B(0x8F); B(0xC0 | (uint8_t)Dst()); break;                                  // push imm32; pop r/m
            }
        }
    };

    struct Snap
    {
        uint32_t r[8];
        uint32_t flags;
        uint32_t eip;
        std::vector<uint8_t> data;
    };

    void SetState(PcMachine& m, const Snap& s)
    {
        PcCpu& c = m.cpu;

        for (int i = 0; i < 8; i++) c.g[i] = s.r[i];
        c.eflags = s.flags;
        c.eip = CodeAt;
        c.halted = false;
        c.fpu = PcCpu::FpuState{};
        for (int k = 0; k < 8; k++) c.mm[k] = 0x0123456789ABCDEFull * (uint64_t)(k + 1);
        c.mmxUsed = false;
        std::memcpy(m.ram + DataAt, s.data.data(), s.data.size());
        std::memset(m.ram + StackTop - 0x100, 0, 0x100);
    }

    Snap GetState(PcMachine& m)
    {
        Snap s;
        PcCpu& c = m.cpu;

        for (int i = 0; i < 8; i++) s.r[i] = (uint32_t)c.g[i];
        s.flags = c.eflags;
        s.eip = c.eip;
        s.data.assign(m.ram + DataAt, m.ram + DataAt + 0x1100);
        s.data.insert(s.data.end(), m.ram + StackTop - 0x100, m.ram + StackTop);

        // x87: регистры (по битам), теги, вершина, слово состояния
        const uint8_t* fp = (const uint8_t*)c.fpu.st;
        s.data.insert(s.data.end(), fp, fp + sizeof(c.fpu.st));
        s.data.insert(s.data.end(), c.fpu.tag, c.fpu.tag + 8);
        s.data.push_back((uint8_t)c.fpu.top);
        s.data.push_back((uint8_t)c.FpuStatus());
        const uint8_t* mmx = (const uint8_t*)c.mm;
        s.data.insert(s.data.end(), mmx, mmx + sizeof(c.mm));
        s.data.push_back((uint8_t)(c.FpuStatus() >> 8));
        return s;
    }

    void RunToHalt(PcMachine& m, bool jit)
    {
        m.cpu.jitEnabled = jit;

        for (int i = 0; i < 2000 && !m.cpu.halted; i++)
        {
            m.cpu.Run(jit ? 5000 : 1);
        }
    }
}


namespace
{
    // из плоского 32-битного режима — в 64-битный: таблицы страниц (2 МБ, первые 32 МБ один к одному), PAE, LME, PG,
    // дальний переход на 64-битный код
    void EnterLong(PcMachine& m)
    {
        EnterFlat(m);

        auto put64 = [&](uint32_t a, uint64_t v) { std::memcpy(m.ram + a, &v, 8); };

        std::memset(m.ram + 0x10000, 0, 0x3000);
        put64(0x10000, 0x11000 | 3);
        put64(0x11000, 0x12000 | 3);

        for (int i = 0; i < 16; i++)
        {
            put64(0x12000 + i * 8, ((uint64_t)i << 21) | 0x83);
        }

        const uint8_t code[] = {
            0x0F, 0x20, 0xE0, 0x83, 0xC8, 0x20, 0x0F, 0x22, 0xE0,           // cr4 |= PAE
            0xB8, 0x00, 0x00, 0x01, 0x00, 0x0F, 0x22, 0xD8,                 // cr3 = 10000h
            0xB9, 0x80, 0x00, 0x00, 0xC0, 0x0F, 0x32, 0x0D, 0x00, 0x01, 0x00, 0x00, 0x0F, 0x30,     // EFER.LME
            0x0F, 0x20, 0xC0, 0x0D, 0x00, 0x00, 0x00, 0x80, 0x0F, 0x22, 0xC0,                       // cr0 |= PG
            0xEA, 0x31, 0x7E, 0x00, 0x00, 0x18, 0x00,                       // jmp 18h:7E31h
            0xF4 };                                                         // 7E31h: hlt (64 бита)

        std::memcpy(m.ram + 0x7E00, code, sizeof(code));

        PcCpu& c = m.cpu;
        c.eip = 0x7E00;
        c.halted = false;

        for (int i = 0; i < 1000 && !c.halted; i++)
        {
            c.Step();
        }
    }

    // из 64-битного режима — в режим совместимости: jmp far [m16:32] на 32-битный код 08h (страницы те же, один к одному)
    void EnterCompat(PcMachine& m)
    {
        EnterLong(m);

        // все 4 ГБ один к одному (страницы 2 МБ): случайный код портит EBX (bswap) и обращается куда угодно — как в
        // плоском тесте без страниц, там чтение за ОЗУ даёт FF, а не #PF (без IDT исход сбоя случаен)
        auto put64 = [&](uint32_t a, uint64_t v) { std::memcpy(m.ram + a, &v, 8); };

        for (int d = 0; d < 4; d++)
        {
            const uint32_t pd = d == 0 ? 0x12000u : 0x13000u + (uint32_t)(d - 1) * 0x1000u;

            put64(0x11000 + d * 8, pd | 3);

            for (int i = 0; i < 512; i++)
            {
                put64(pd + i * 8, ((uint64_t)(d * 512 + i) << 21) | 0x83);
            }
        }

        m.cpu.FlushTlb();

        const uint8_t code[] = { 0xFF, 0x2C, 0x25, 0x60, 0x7E, 0x00, 0x00 };   // 7E40h: jmp far [7E60h]
        const uint8_t ptr[] = { 0x70, 0x7E, 0x00, 0x00, 0x08, 0x00 };          // 7E60h: 08h:7E70h

        std::memcpy(m.ram + 0x7E40, code, sizeof(code));
        std::memcpy(m.ram + 0x7E60, ptr, sizeof(ptr));
        m.ram[0x7E70] = 0xF4;                                                    // hlt (32 бита)

        PcCpu& c = m.cpu;
        c.eip = 0x7E40;
        c.halted = false;

        for (int i = 0; i < 1000 && !c.halted; i++)
        {
            c.Step();
        }
    }

    struct Gen64 : Gen
    {
        explicit Gen64(uint32_t seed) : Gen(seed) {}

        // приёмник: любой, кроме RBX (база данных) и RSP; 0..15
        int Dst64() { static const int d[14] = { 0, 1, 2, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15 }; return d[R(14)]; }
        int Src64() { int r; do { r = (int)R(16); } while (r == 4); return r; }

        void Rex(bool w, int reg, int index, int base) { B((uint8_t)(0x40 | (w ? 8 : 0) | ((reg & 8) ? 4 : 0) | ((index & 8) ? 2 : 0) | ((base & 8) ? 1 : 0))); }

        // [префикс] [REX] 0F op2 modrm [imm]: регистр-регистр (XMM 0..15) или [rbx + disp8]
        void Sse(int pfx, uint8_t op2, int d, int sReg, bool mem, int imm = -1, bool w = false)
        {
            static const uint8_t pre[4] = { 0, 0x66, 0xF2, 0xF3 };
            if (pfx) B(pre[pfx]);
            int base = mem ? 3 : sReg;
            if ((d & 8) || (base & 8) || w) B((uint8_t)(0x40 | (w ? 8 : 0) | ((d & 8) ? 4 : 0) | ((base & 8) ? 1 : 0)));
            B(0x0F); B(op2);
            if (mem) { B((uint8_t)(0x43 | ((d & 7) << 3))); B((uint8_t)(R(32) * 8)); }
            else B((uint8_t)(0xC0 | ((d & 7) << 3) | (sReg & 7)));
            if (imm >= 0) B((uint8_t)imm);
        }

        void OneSse()
        {
            int d = (int)R(16), s2 = (int)R(16);
            int pf = (int)R(4);
            static const uint8_t arith[7] = { 0x51, 0x58, 0x59, 0x5C, 0x5D, 0x5E, 0x5F };
            static const uint8_t ints[] = { 0x60, 0x61, 0x62, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69, 0x6A, 0x6B, 0x6C, 0x6D, 0x74, 0x75, 0x76,
                0xD4, 0xD5, 0xD8, 0xD9, 0xDA, 0xDC, 0xDD, 0xDE, 0xDF, 0xE0, 0xE3, 0xE4, 0xE5, 0xE8, 0xE9, 0xEA, 0xEC, 0xED, 0xEE,
                0xF4, 0xF5, 0xF8, 0xF9, 0xFA, 0xFB, 0xFC, 0xFD, 0xFE };

            switch (R(16))
            {
            case 0: case 1: Sse(pf, arith[R(7)], d, s2, pf >= 2 && R(2)); break;                        // арифметика (скаляр — и из памяти)
            case 2: Sse(pf, 0xC2, d, s2, pf >= 2 && R(2), (int)R(8)); break;                           // CMPxx
            case 3: Sse(2 + (int)R(2), (uint8_t)(0x10 + R(2)), d, s2, R(2) != 0); break;               // MOVSS / MOVSD
            case 4: Sse((int)R(2), (uint8_t)(0x2E + R(2)), d, s2, R(2) != 0); break;                   // (U)COMIS*
            case 5: { int k = (int)R(3); Sse((int)R(2), k == 0 ? 0xC6 : (uint8_t)(0x13 + k), d, s2, false, k == 0 ? (int)R(256) : -1); break; }   // SHUFP*, UNPCK*
            case 6: { int k = (int)R(4); uint8_t o2 = (uint8_t)(0x12 + k + (k >= 2 ? 2 : 0)); bool m = (o2 == 0x13 || o2 == 0x17) || R(2); Sse(m ? (int)R(2) : 0, o2, d, s2, m); break; }   // MOVLPS/HPS...
            case 7: Sse((int)R(2), 0x55, d, s2, false); break;                                         // ANDNP*
            case 8: Sse(pf, 0x5A, d, s2, pf != 1 && R(2)); break;                                      // CVT ps/pd/ss/sd
            case 9: { static const int pp[3] = { 0, 1, 3 }; Sse(pp[R(3)], 0x5B, d, s2, false); break; }     // CVT dq/ps
            case 10: Sse(2 + (int)R(2), 0x2A, d, Src64(), R(4) == 0, -1, R(2) != 0); break;             // CVTSI2S*
            case 11: Sse(2 + (int)R(2), (uint8_t)(0x2C + R(2)), Dst64(), s2, R(4) == 0, -1, R(2) != 0); break;   // CVT(T)S*2SI
            case 12: Sse(1 + (int)R(3), 0x70, d, s2, false, (int)R(256)); break;                       // PSHUF*
            case 13: { int op2 = 0x71 + (int)R(3); static const int k3[4] = { 2, 3, 6, 7 }; static const int k12[3] = { 2, 4, 6 };
                int kind = op2 == 0x73 ? k3[R(4)] : k12[R(3)]; Sse(1, (uint8_t)op2, kind, s2, false, (int)R(70)); break; }   // сдвиги
            case 14: if (R(2)) Sse(3, 0x7E, d, s2, R(2) != 0); else Sse(1, 0xD6, d, s2, R(2) != 0); break;    // MOVQ
            default: Sse(1, ints[R(sizeof(ints))], d, s2, false); break;                               // целые 66 0F
            }
        }

        void One64()
        {
            bool w = R(2) != 0;

            // SSE на NEON (сессия 9): треть итераций — SSE-команда
            if (R(3) == 0) { OneSse(); return; }

            // сессия 9: CDQ/CQO, XCHG, BSR, INC/DEC word, MOV r64, CR8
            if (R(10) == 0)
            {
                bool w = R(2) != 0;
                int d = Dst64(), s = Src64();

                switch (R(7))
                {
                case 0: if (w) B(0x48); B(0x99); break;
                case 1: { int x = Dst64(); Rex(w, x, 0, d); B(0x87); B((uint8_t)(0xC0 | ((x & 7) << 3) | (d & 7))); break; }   // не RBX (база данных теста)
                case 2: Rex(w, d, 0, 0); B(0x87); B((uint8_t)(0x43 | ((d & 7) << 3))); B((uint8_t)(R(32) * 8)); break;
                case 3: Rex(w, d, 0, s); B(0x0F); B(0xBD); B((uint8_t)(0xC0 | ((d & 7) << 3) | (s & 7))); break;
                case 4: Rex(w, d, 0, 0); B(0x0F); B(0xBD); B((uint8_t)(0x43 | ((d & 7) << 3))); B((uint8_t)(R(32) * 8)); break;
                case 5: B(0x66); if (R(2)) { if (d & 8) B(0x41); B(0xFF); B((uint8_t)(0xC0 | (R(2) << 3) | (d & 7))); }
                    else { B(0xFF); B((uint8_t)(0x43 | (R(2) << 3))); B((uint8_t)(R(32) * 8)); } break;
                default: B((uint8_t)(0x44 | ((d & 8) ? 1 : 0))); B(0x0F); B(0x20); B((uint8_t)(0xC0 | (d & 7))); break;
                }

                return;
            }

            // BND (F2) перед переходами: bnd jcc через inc esi; bnd call / bnd ret 8
            if (R(24) == 0) { B(0xF2); B((uint8_t)(0x70 + R(16))); B(2); B(0xFF); B(0xC6); return; }
            if (R(24) == 0) { const uint8_t c[] = { 0x6A, 0x00, 0xF2, 0xE8, 0x02, 0x00, 0x00, 0x00, 0xEB, 0x04, 0xF2, 0xC2, 0x08, 0x00 }; for (uint8_t v : c) B(v); return; }

            switch (R(99))
            {
            case 98: { int s = Src64(); Rex(w, s, 0, 0); B(0x0F); B(0xC3); B((uint8_t)(0x43 | ((s & 7) << 3))); B((uint8_t)(R(32) * 8)); break; }   // MOVNTI [rbx+d], r32/r64
            case 96: case 97:
            {
                // ROL/ROR word, включая ноль и полный оборот после маски.
                const bool memory = R(2) != 0;
                const int d = memory ? 0 : Dst64();
                const bool immediate = R(2) != 0;
                B(0x66);
                if (d >= 8) Rex(false, 0, 0, d);
                B(immediate ? 0xC1 : 0xD1);
                B((uint8_t)((memory ? 0x43 : (0xC0 | (d & 7))) | (R(2) << 3)));
                if (memory) B((uint8_t)(R(16) * 8));
                if (immediate) B((uint8_t)R(256));
                break;
            }
            case 94: case 95:
            {
                const int width = R(4);
                const bool addr32 = R(2) != 0;
                if (R(2)) B(0x65);
                if (addr32) B(0x67);
                if (width == 1) B(0x66);
                if (width == 3) Rex(true, 0, 0, 0);
                B((uint8_t)((R(2) ? 0xA0 : 0xA2) + (width != 0)));
                D(DataAt + 0x200 + R(64) * 8);
                if (!addr32) D(0);
                break;
            }
            case 90: case 91: case 92: case 93:
            {
                // RCL/RCR всех размеров: регистр или память, imm8, CL или единица.
                const int width = R(4);
                const bool memory = R(2) != 0;
                const int d = memory ? 0 : Dst64();
                const int form = R(3);
                if (width == 1) B(0x66);
                if (width != 0 || d >= 8 || d == 7) Rex(width == 3, 0, 0, d);
                B((uint8_t)((form == 0 ? 0xC0 : form == 1 ? 0xD0 : 0xD2) + (width != 0)));
                B((uint8_t)((memory ? 0x43 : (0xC0 | (d & 7))) | ((2 + R(2)) << 3)));
                if (memory) B((uint8_t)(R(16) * 8));
                if (form == 0) B((uint8_t)R(256));
                break;
            }
            case 79: case 80: case 81: { int d = Dst64(), s = Src64(); static const int ops[6] = { 0, 4, 5, 7, 1, 6 };
                int pick = R(5);
                if (pick == 4) { Rex(w, 0, 0, d); B(0xFF); B((uint8_t)(0xC0 | (R(2) << 3) | (d & 7))); }        // inc/dec
                else { Rex(w, s, 0, d); if (pick == 0) B(0x85); else B((uint8_t)(ops[R(6)] * 8 + 1)); B((uint8_t)(0xC0 | ((s & 7) << 3) | (d & 7))); }
                if (R(2)) { B((uint8_t)(0x70 + R(16))); B(3); } else { B(0x0F); B((uint8_t)(0x80 + R(16))); D(3); }
                B(0x48); B(0x01); B(0xC6);                  // add rsi, rax: в ветке «не перешли» — флаги заново
                B(0x48); B(0x85); B((uint8_t)(0xC0 | (R(8) << 3) | R(8)));      // test: флаги заново в обеих ветках
                break; }
            case 77: case 78: { int s = Dst64(); static const int ops[4] = { 7, 7, 4, 0 }; Rex(w, s, 0, 0);
                if (R(3) == 0) B(0x85); else B((uint8_t)(ops[R(4)] * 8 + 1 + 2 * R(2))); B((uint8_t)(0x43 | ((s & 7) << 3))); B((uint8_t)(R(32) * 8));
                if (R(2)) { B((uint8_t)(0x70 + R(16))); B(2); } else { B(0x0F); B((uint8_t)(0x80 + R(16))); D(2); }
                B(0xFF); B(0xC6); break; }      // cmp/test/and/add с памятью; jcc через inc esi
            case 74: case 75: { int d = Dst64(); Rex(w, 0, 0, d); B(0xFF); B((uint8_t)(0xC0 | (R(2) << 3) | (d & 7)));
                if (R(2)) { B((uint8_t)(0x70 + R(16))); B(2); } else { B(0x0F); B((uint8_t)(0x80 + R(16))); D(2); }
                B(0xFF); B(0xC6); break; }      // inc/dec r; jcc через inc esi
            case 76: { int d = Dst64(); Rex(w, 0, 0, d); B(0xC1); B((uint8_t)(0xC0 | ((R(2) ? 4 + R(2) : R(2)) << 3) | (d & 7))); B((uint8_t)(1 + R(31)));
                Rex(w, 0, 0, d); B(0x85); B((uint8_t)(0xC0 | ((d & 7) << 3) | (d & 7))); break; }      // сдвиг на константу и test (флаги сдвига мёртвые)
            case 72: case 73: { int d = Dst64(), s = Src64(); static const int ops[6] = { 0, 4, 5, 7, 1, 6 };
                Rex(w, s, 0, d); if (R(4) == 0) B(0x85); else B((uint8_t)(ops[R(6)] * 8 + 1)); B((uint8_t)(0xC0 | ((s & 7) << 3) | (d & 7)));
                if (R(2)) { B((uint8_t)(0x70 + R(16))); B(2); } else { B(0x0F); B((uint8_t)(0x80 + R(16))); D(2); }
                B(0xFF); B(0xC6); break; }      // alu/test r, r; jcc через inc esi (слияние с NZCV)
            case 69: { int x = (int)R(16), r = Src64(); B(0x66); Rex(w, x, 0, r); B(0x0F); B(0x6E); B((uint8_t)(0xC0 | ((x & 7) << 3) | (r & 7))); break; }   // movd/movq xmm, r
            case 70: { int x = (int)R(16), d = Dst64(); B(0x66); Rex(w, x, 0, d); B(0x0F); B(0x7E); B((uint8_t)(0xC0 | ((x & 7) << 3) | (d & 7))); break; }   // movd/movq r, xmm
            case 71: { int x = (int)R(16); B(0x66); Rex(w, x, 0, 0); B(0x0F); B(R(2) ? 0x7E : 0x6E); B((uint8_t)(0x43 | ((x & 7) << 3))); B((uint8_t)(R(32) * 8)); break; }   // movd/movq [m] <-> xmm
            case 68: { int d = Dst64(); B(0x66); if (d & 8) B(0x41); B(0xF7); B((uint8_t)(0xC0 | (d & 7))); uint32_t v = Imm(); B((uint8_t)v); B((uint8_t)(v >> 8)); break; }   // test r16, imm16
            case 63: { int d = Dst64(), s = Src64(); B(0x66); if ((d | s) & 8) B((uint8_t)(0x40 | ((d & 8) ? 4 : 0) | ((s & 8) ? 1 : 0)));
                B(0x0F); B((uint8_t)(0x40 + R(16))); B((uint8_t)(0xC0 | ((d & 7) << 3) | (s & 7))); break; }                // cmovcc r16, r16
            case 64: { int s = Dst64(); bool m = R(2) != 0; int d = m ? 3 : Dst64(); Rex(w, s, 0, d); B(0x0F); B(R(2) ? 0xB1 : 0xC1);
                if (m) { B((uint8_t)(0x43 | ((s & 7) << 3))); B((uint8_t)(R(32) * 8)); } else B((uint8_t)(0xC0 | ((s & 7) << 3) | (d & 7))); break; }   // cmpxchg / xadd
            case 65: { int d = Dst64(), s = Src64(); Rex(w, d, 0, s); B(0x0F); B(0xBC); B((uint8_t)(0xC0 | ((d & 7) << 3) | (s & 7))); break; }   // bsf r, r
            case 66: { int d = Dst64(); Rex(w, 0, 0, d); B(0xD3); B((uint8_t)(0xC0 | (R(2) << 3) | (d & 7))); break; }                            // rol/ror r, cl
            case 67: { int d = Dst64(); Rex(w, d, 0, 0); B(0x0F); B(0xBC); B((uint8_t)(0x43 | ((d & 7) << 3))); B((uint8_t)(R(32) * 8)); break; }   // bsf r, [m]
            case 60: { int d = Dst64(); Rex(w, 0, 0, d); B(0x0F); B(0xBA); B((uint8_t)(0xC0 | ((4 + R(4)) << 3) | (d & 7))); B((uint8_t)R(256)); break; }   // BT* r, imm8
            case 61: { int d = Dst64(), s = Src64(); Rex(w, s, 0, d); B(0x0F); B(0xA3); B((uint8_t)(0xC0 | ((s & 7) << 3) | (d & 7))); break; }   // BT r, r
            case 62: { Rex(w, 0, 0, 0); B(0x98); break; }                                                                                     // CDQE / CWDE
            case 57: { int d = Dst64(), s = Dst64(); static const int ops[6] = { 0, 1, 4, 5, 6, 7 }; B(0x66); if ((d | s) & 8) B((uint8_t)(0x40 | ((s & 8) ? 4 : 0) | ((d & 8) ? 1 : 0)));
                B((uint8_t)(ops[R(6)] * 8 + 1 + 2 * R(2))); B((uint8_t)(0xC0 | ((s & 7) << 3) | (d & 7))); break; }                   // alu r16, r16
            case 58: { int d = Dst64(); B(0x66); if (d & 8) B(0x41); uint32_t v = Imm(); if (R(2)) { B(0x83); B((uint8_t)(0xC0 | (R(8) == 2 ? 0 : R(8)) << 3 | (d & 7))); B((uint8_t)v); }
                else { B(0x81); B((uint8_t)(0xC0 | (5 << 3) | (d & 7))); B((uint8_t)v); B((uint8_t)(v >> 8)); } break; }       // alu r16, imm
            case 59: { int s = Dst64(); static const int ops[4] = { 0, 5, 7, 1 }; B(0x66); if (s & 8) B(0x44); B((uint8_t)(ops[R(4)] * 8 + 1 + 2 * R(2)));
                B((uint8_t)(0x43 | ((s & 7) << 3))); B((uint8_t)(R(32) * 2)); B(0x66); B(0x85); B((uint8_t)(0xC0 | ((s & 7) << 3) | (s & 7))); break; }   // alu [m16]; test r16
            case 54: { bool st = R(2) != 0; int s = st ? Src64() : Dst64(); B(0x66); if (s & 8) B(0x44); B((uint8_t)(st ? 0x89 : 0x8B));                                // mov word [m], r16 / r16, [m]
                B((uint8_t)(0x43 | ((s & 7) << 3))); B((uint8_t)(R(32) * 2)); break; }
            case 55: { int d = Dst64(); static const int so[3] = { 4, 5, 7 }; B(0x66); if (d & 8) B(0x41);                          // сдвиг r16, imm
                B((uint8_t)(R(2) ? 0xC1 : 0xD1)); B((uint8_t)(0xC0 | (so[R(3)] << 3) | (d & 7))); if (b[b.size() - 2] == 0xC1) B((uint8_t)(1 + R(15))); break; }
            case 56: { B(0x66); B(0xC7); B(0x43); B((uint8_t)(R(32) * 2)); uint32_t v = Imm(); B((uint8_t)v); B((uint8_t)(v >> 8)); break; }   // mov word [m], imm16
            case 44: { int d = Dst64(); static const int so[4] = { 4, 5, 6, 7 }; Rex(w, 0, 0, d); B(0xD3); B((uint8_t)(0xC0 | (so[R(4)] << 3) | (d & 7))); break; }   // сдвиг r, cl
            case 45: { Rex(w, 0, 0, 0); B(0xD3); B((uint8_t)(0x43 | ((R(2) ? 4 : 5) << 3))); B((uint8_t)(R(32) * 8)); break; }   // сдвиг [m], cl
            case 46: { int d = Dst64(); Rex(w, 0, 0, d); B(0xF7); B((uint8_t)(0xC0 | ((R(2) ? 4 : 5) << 3) | (d & 7))); break; }   // mul/imul r
            case 47: { int d = Dst64(); if (d == 0 || d == 2) d = 9; Rex(w, 0, 0, d); B(0x83); B((uint8_t)(0xC8 | (d & 7))); B(1);      // or r, 1
                bool sgn = R(2) != 0; if (sgn) { if (w) B(0x48); B(0x99); } else { B(0x31); B(0xD2); }                            // cqo/cdq или xor edx, edx
                Rex(w, 0, 0, d); B(0xF7); B((uint8_t)(0xC0 | ((sgn ? 7 : 6) << 3) | (d & 7))); break; }                            // div/idiv r
            case 48: { int d = Dst64(); Rex(w, 0, 0, d); B(0x0F); B((uint8_t)(0xC8 + (d & 7))); break; }                            // bswap
            case 49: { static const uint8_t nops[6][7] = { { 5, 0x0F, 0x1F, 0x44, 0x00, 0x00 }, { 6, 0x66, 0x0F, 0x1F, 0x44, 0x00, 0x00 },
                { 2, 0xF3, 0x90 }, { 3, 0x0F, 0xAE, 0xF0 }, { 4, 0x0F, 0x18, 0x4B, 0x10 }, { 4, 0xF3, 0x0F, 0x1E, 0xFA } };
                const uint8_t* q = nops[R(6)]; for (int i = 1; i <= q[0]; i++) B(q[i]); break; }
            case 50: case 51: {                                                                                                     // SSE загрузка/запись [rip+x] (выровнено)
                static const uint8_t ops[2][6][2] = { { { 0, 0x10 }, { 0, 0x28 }, { 0x66, 0x6F }, { 0xF3, 0x6F }, { 0x66, 0x28 }, { 0x66, 0x10 } },
                    { { 0, 0x11 }, { 0, 0x29 }, { 0x66, 0x7F }, { 0xF3, 0x7F }, { 0, 0x2B }, { 0x66, 0xE7 } } };
                const uint8_t* q = ops[R(2)][R(6)]; int x = (int)R(16);
                if (q[0]) B(q[0]); if (x & 8) B(0x44); B(0x0F); B(q[1]); B((uint8_t)(0x05 | ((x & 7) << 3)));
                uint32_t at = CodeAt + (uint32_t)b.size() + 4; D(DataAt + 0x400 + R(64) * 16 - at); break; }
            default: if (R(2)) {                                                                                                      // SSE r, r
                static const uint8_t ops[8][2] = { { 0, 0x57 }, { 0, 0x54 }, { 0, 0x56 }, { 0x66, 0xEF }, { 0x66, 0xDB }, { 0x66, 0xEB }, { 0, 0x28 }, { 0x66, 0x6F } };
                const uint8_t* q = ops[R(8)]; int d = (int)R(16), s2 = (int)R(16);
                if (q[0]) B(q[0]); if ((d | s2) & 8) B((uint8_t)(0x40 | ((d & 8) ? 4 : 0) | ((s2 & 8) ? 1 : 0))); B(0x0F); B(q[1]);
                B((uint8_t)(0xC0 | ((d & 7) << 3) | (s2 & 7))); break; }
                [[fallthrough]];
            case 24: { int s = (int)R(16), d = Dst64(); Rex(false, s, 0, d); B((uint8_t)(R(8) * 8)); B((uint8_t)(0xC0 | ((s & 7) << 3) | (d & 7))); break; }   // alu r8, r8 с REX
            case 25: B(0xC6); B(0x43); B((uint8_t)(R(32) * 4)); B((uint8_t)Imm()); break;                                            // mov byte [m], imm
            case 26: B((uint8_t)(R(2) ? 0x80 : 0x48)); if (b.back() == 0x48) { B(0x83); } B((uint8_t)(0x43 | (R(8) << 3))); B((uint8_t)(R(32) * 4)); B((uint8_t)Imm()); break;   // alu [m], imm
            case 27: { int d = Dst64(); static const int so[5] = { 0, 1, 4, 5, 7 }; Rex(w, 0, 0, d); B(0xC1); B((uint8_t)(0xC0 | (so[R(5)] << 3) | (d & 7))); B((uint8_t)(1 + R(w ? 62 : 30))); B(0x48); B(0x85); B(0xC0); break; }   // все сдвиги
            case 28: { static const int so[5] = { 0, 1, 4, 5, 7 }; Rex(w, 0, 0, 0); B(0xD1); B((uint8_t)(0x43 | (so[R(5)] << 3))); B((uint8_t)(R(32) * 8)); break; }   // сдвиг [m], 1
            case 29: { int d = Dst64(); B(0xFF); B(0x73); B((uint8_t)(R(32) * 8)); Rex(false, 0, 0, d); B((uint8_t)(0x58 + (d & 7))); break; }   // push [m]; pop
            case 30: { int d = Dst64(); B(0x68); D(Imm()); Rex(false, 0, 0, d); B((uint8_t)(0x58 + (d & 7))); break; }                     // push imm32; pop
            case 31: B(0x55); B(0x48); B(0x89); B(0xE5); B(0x50); B(0xC9); break;                                                     // push rbp; mov rbp, rsp; push rax; leave
            case 32: B(0x6A); B(0x00); B(0xE8); D(2); B(0xEB); B(0x03); B(0xC2); B(0x08); B(0x00); break;                             // push 0; call; ret 8
            case 33: B(0x48); B(0x8D); B(0x05); D(2); B(0xFF); B(0xD0); B(0x48); B(0x83); B(0xC4); B(0x08); break;                    // lea rax, [rip+2]; call rax; add rsp, 8
            case 34: B(0x48); B(0x8D); B(0x05); D(2); B(0xFF); B(0xE0); break;                                                        // lea rax, [rip+2]; jmp rax
            case 35: { Rex(w, 0, 0, 0); B(0x83); B((uint8_t)(0x05 | (R(8) << 3)));                                                    // alu [rip+x], imm8
                uint32_t at = CodeAt + (uint32_t)b.size() + 5; D(DataAt + 0x400 + R(64) * 8 - at); B((uint8_t)Imm()); break; }
            case 36: { int d = Dst64(); Rex(w, d, 0, 0); B(0x0F); B((uint8_t)(R(2) ? 0xB7 : 0xBF)); B((uint8_t)(0xC0 | ((d & 7) << 3) | (R(8) & 7))); break; }   // movzx/sx r, r16
            case 37: B(0x0F); B((uint8_t)(0x90 + R(16))); B(0x43); B((uint8_t)R(128)); break;                                         // setcc [m]
            case 38: { int d = Dst64(); Rex(w, d, 0, 0); B(0x0F); B((uint8_t)(0x40 + R(16))); B((uint8_t)(0x43 | ((d & 7) << 3))); B((uint8_t)(R(32) * 8)); break; }   // cmov r, [m]
            case 39: { int d = Dst64(), s = Src64(); Rex(w, d, 0, s); B(0x6B); B((uint8_t)(0xC0 | ((d & 7) << 3) | (s & 7))); B((uint8_t)Imm()); break; }   // imul r, r, imm8
            case 40: Rex(w, 0, 0, 0); B((uint8_t)(R(2) ? 0xA9 : 0x25)); D(Imm()); break;                                               // test/and eax, imm
            case 41: { int d = Dst64(); Rex(w, 0, 0, d); B(0xF7); B((uint8_t)(0xC0 | (d & 7))); D(Imm()); break; }                     // test r, imm
            case 42: { int d = Dst64(); Rex(false, 0, 0, d); B((uint8_t)(0xB0 + (d & 7))); B((uint8_t)Imm()); break; }                 // mov r8, imm8
            case 43: { int s = Src64(); Rex(false, s, 0, 0); B(0x88); B((uint8_t)(0x43 | ((s & 7) << 3))); B((uint8_t)R(128)); break; }   // mov [m], r8
            case 82: { int d = Dst64(); static const int so[5] = { 0, 1, 4, 5, 7 };                 // сдвиг r8, cl (D2)
                if (R(2) || (d & 8)) B((uint8_t)(0x40 | ((d & 8) ? 1 : 0)));
                B(0xD2); B((uint8_t)(0xC0 | (so[R(5)] << 3) | (d & 7))); break; }
            case 83: { int d = Dst64(); static const int so[5] = { 0, 1, 4, 5, 7 };                 // сдвиг r8, imm (C0)
                if (R(2) || (d & 8)) B((uint8_t)(0x40 | ((d & 8) ? 1 : 0)));
                B(0xC0); B((uint8_t)(0xC0 | (so[R(5)] << 3) | (d & 7))); B((uint8_t)R(256)); break; }
            case 84: { static const int so[5] = { 0, 1, 4, 5, 7 }; B(0xD2); B((uint8_t)(0x43 | (so[R(5)] << 3))); B((uint8_t)(R(32) * 4)); break; }   // сдвиг byte [m], cl
            case 85: { static const int so[5] = { 0, 1, 4, 5, 7 }; B(0xC0); B((uint8_t)(0x43 | (so[R(5)] << 3))); B((uint8_t)(R(32) * 4)); B((uint8_t)R(256)); break; }   // сдвиг byte [m], imm
            case 86: { int d = Dst64(), s = Src64(); bool p16 = !w && R(4) == 0;                  // BT/BTS/BTR/BTC r, r (бывает 16 бит)
                if (p16) B(0x66);
                Rex(w, s, 0, d); B(0x0F); B((uint8_t)(0xA3 + R(4) * 8)); B((uint8_t)(0xC0 | ((s & 7) << 3) | (d & 7))); break; }
            case 87: { int s = Src64();                                                           // BT* [rbx+x], r — индекс ограничен, но бывает отрицательным
                if ((s & 7) == 3) s ^= 1;                                                           // не трогаем RBX (база данных)
                bool neg = R(2) != 0;
                Rex(false, 0, 0, s); B(0x81); B((uint8_t)(0xC0 | ((neg ? 1 : 4) << 3) | (s & 7))); D(neg ? 0xFFFFFFC0u : 0x7Fu);
                Rex(R(2), s, 0, 0); B(0x0F); B((uint8_t)(0xA3 + R(4) * 8)); B((uint8_t)(0x43 | ((s & 7) << 3))); B((uint8_t)(R(16) * 8)); break; }
            case 88: { int d = Dst64(); B(0x9C); if (d & 8) B(0x41); B((uint8_t)(0x58 + (d & 7))); break; }   // pushf; pop r
            case 89: { B(0x0F); B(0xBA); B((uint8_t)(0x43 | ((4 + R(4)) << 3))); B((uint8_t)(R(16) * 8)); B((uint8_t)R(256)); break; }   // BT* [m], imm8
            case 0: { int s = Src64(), d = Dst64(); Rex(w, s, 0, d); B((uint8_t)(R(8) * 8 + 1)); B((uint8_t)(0xC0 | ((s & 7) << 3) | (d & 7))); break; }
            case 1: { int d = Dst64(); Rex(w, d, 0, 0); B((uint8_t)(R(8) * 8 + 3)); B((uint8_t)(0x43 | ((d & 7) << 3))); B((uint8_t)(R(32) * 8)); break; }
            case 2: { int s = Src64(); Rex(w, s, 0, 0); B((uint8_t)(R(8) * 8 + 1)); B((uint8_t)(0x43 | ((s & 7) << 3))); B((uint8_t)(R(32) * 8)); break; }
            case 3: { int d = Dst64(); Rex(w, 0, 0, d); B(0x83); B((uint8_t)(0xC0 | (R(8) << 3) | (d & 7))); B((uint8_t)Imm()); break; }
            case 4: { int d = Dst64(); Rex(w, 0, 0, d); B(0x81); B((uint8_t)(0xC0 | (R(8) << 3) | (d & 7))); D(Imm()); break; }
            case 5: { int d = Dst64(); Rex(w, 0, 0, d); B(0xFF); B((uint8_t)(0xC0 | (R(2) << 3) | (d & 7))); break; }
            case 6: { int s = Src64(); Rex(w, s, 0, 0); B(0x89); B((uint8_t)(0x43 | ((s & 7) << 3))); B((uint8_t)(R(32) * 8)); break; }
            case 7: if (R(3) == 0)
                {
                    // серия MOV r64, [rbx+d] или MOV [rbx+d], r64 (слияние в JIT; иногда смещение не кратно 8)
                    bool st = R(2) != 0;
                    int n = 2 + (int)R(4);
                    for (int i = 0; i < n; i++)
                    {
                        int r = st ? Src64() : Dst64();
                        Rex(true, r, 0, 0); B(st ? 0x89 : 0x8B); B((uint8_t)(0x43 | ((r & 7) << 3))); B((uint8_t)(R(8) == 0 ? R(256) & 0xFC : R(24) * 8));
                    }
                    break;
                }
                { int d = Dst64(); Rex(w, d, 0, 0); B(0x8B); B((uint8_t)(0x43 | ((d & 7) << 3))); B((uint8_t)(R(32) * 8)); break; }
            case 8: { int d = Dst64(); Rex(true, 0, 0, d); B((uint8_t)(0xB8 + (d & 7))); D(rng()); D(rng()); break; }
            case 9: { int d = Dst64(), s = Src64(); Rex(w, d, s, 3); B(0x8D); B((uint8_t)(0x44 | ((d & 7) << 3))); B((uint8_t)((R(4) << 6) | ((s & 7) << 3) | 3)); B((uint8_t)Imm()); break; }
            case 10: { int d = Dst64(); Rex(true, d, 0, 0); B(0x63); B((uint8_t)(0x43 | ((d & 7) << 3))); B((uint8_t)(R(32) * 4)); break; }
            case 11: { int n = 1 + (int)R(5);                                                     // серия push, затем серия pop (слияние в JIT)
                for (int i = 0; i < n; i++) { int s = Src64(); if ((s & 8) || R(2)) Rex(false, 0, 0, s); B((uint8_t)(0x50 + (s & 7))); }
                for (int i = 0; i < n; i++) { int d = Dst64(); if ((d & 8) || R(2)) Rex(R(2) != 0, 0, 0, d); B((uint8_t)(0x58 + (d & 7))); }
                break; }
            case 12: { int d = Dst64(); Rex(w, 0, 0, d); B(0xC1); B((uint8_t)(0xC0 | ((R(2) ? 4 : 5) << 3) | (d & 7))); B((uint8_t)(1 + R(30))); B(0x48); B(0x85); B(0xC0); break; }
            case 13: { int d = Dst64(), s = Src64(); Rex(w, d, 0, s); B(0x0F); B(0xAF); B((uint8_t)(0xC0 | ((d & 7) << 3) | (s & 7))); break; }
            case 14: { int d = Dst64(), s = Src64(); Rex(w, d, 0, s); B(0x0F); B((uint8_t)(0x40 + R(16))); B((uint8_t)(0xC0 | ((d & 7) << 3) | (s & 7))); break; }
            case 15: { int d = Dst64(); B((uint8_t)(0x40 | ((d & 8) ? 1 : 0))); B(0x0F); B((uint8_t)(0x90 + R(16))); B((uint8_t)(0xC0 | (d & 7))); break; }
            case 16: B((uint8_t)(0x70 + R(16))); B(2); B(0xFF); B(0xC6); break;      // jcc через inc esi (направление видно по ESI)
            case 17: B(0xE8); D(4); B(0x48); B(0x83); B(0xC0); B(0x01); B(0x48); B(0x83); B(0xC4); B(0x08); break;
            case 18: { int d = Dst64(); Rex(w, d, 0, 0); B(0x8B); B((uint8_t)(0x05 | ((d & 7) << 3)));
                uint32_t at = CodeAt + (uint32_t)b.size() + 4; D(DataAt + 0x400 + R(64) * 8 - at); break; }
            case 19: { int d = Dst64(), s = Src64(); Rex(w, s, 0, d); B(0x85); B((uint8_t)(0xC0 | ((s & 7) << 3) | (d & 7))); break; }
            case 20: { int d = Dst64(); Rex(w, 0, 0, d); B(0xF7); B((uint8_t)(0xC0 | ((R(2) ? 2 : 3) << 3) | (d & 7))); break; }
            case 21: { int d = Dst64(); Rex(w, d, 0, 0); B(0x0F); B((uint8_t)(R(2) ? 0xB6 : 0xBE)); B((uint8_t)(0x43 | ((d & 7) << 3))); B((uint8_t)R(128)); break; }
            case 22: { int d = Dst64(); Rex(w, 0, 0, d); B(0xC7); B((uint8_t)(0xC0 | (d & 7))); D(Imm()); break; }
            case 23: { int s = Src64(); B(0x65); Rex(w, s, 0, 0); B(0x89); B((uint8_t)(0x43 | ((s & 7) << 3))); B((uint8_t)(R(32) * 8)); break; }
            }
        }
    };
}


// то же для 64-битного режима (JIT ARM64; на x64 JIT в этом режиме нет — сравнение с самим собой)
extern bool gJitNoTier;

// на время теста JIT переводит код сразу (без ступени интерпретатора)
struct NoTierScope
{
    bool was = gJitNoTier;
    NoTierScope() { gJitNoTier = true; }
    ~NoTierScope() { gJitNoTier = was; }
};

// One-shot blocks followed by a repeatedly executed subset. Same guest bytecode
// and input state in both modes. Keep these timings separate from OS boot time.
int PcJitStartupTest()
{
    if (!PcJitPageTableTest())
    {
        std::puts("FAIL JIT page table");
        return 1;
    }
    std::puts("PASS JIT page table, cross-page invalidation and 16000 aliases");
    // Same decoder as the ARM64 emitter, tested even on an x64 build host.
    auto decode = [](std::initializer_list<uint8_t> code, unsigned width, uint8_t rx, uint8_t prefix,
                     unsigned expected, unsigned len, unsigned avail = 64) {
        uint8_t p[64] = {};
        std::memcpy(p, code.begin(), code.size());
        JitMoveRun run;
        const unsigned bytes = DecodeMoveRun(run, p, avail, rx, prefix, width, 64, false);
        return bytes == len && run.n == expected;
    };
    if (!decode({0x8B,0x03,0x8B,0x4B,4,0x8B,0x53,8}, 4,0,0,3,8) ||
        !decode({0x8B,0x03,0x8B,0x5B,4,0x8B,0x53,8}, 4,0,0,2,5) ||
        !decode({0x8B,0x03,0x48,0x8B,0x43,8}, 4,0,0,1,0) ||
        !decode({0x8B,0x03,0x48,0x8B,0x43,8}, 8,0x48,0,2,6) ||
        !decode({0x8B,0x03,0x8B,0x43,4}, 4,0,0,1,0,11) ||
        !decode({0x0F,0x6F,0x03,0xF3,0x44,0x0F,0x6F,0x4B,16}, 16,0,0xF3,2,9) ||
        !decode({0x0F,0x6F,0x03,0x66,0x0F,0x6F,0x4B,16}, 16,0,0xF3,1,0) ||
        !decode({0x0F,0x10,0x03,0x0F,0x10,0x4B,48,0x0F,0x10,0x53,64}, 16,0,0,2,7) ||
        !decode({0x0F,0x10,0x03,0x0F,0x10,0x4B,15}, 16,0,0,1,0) ||
        !decode({0x8B,0x03,0x8B,0x41,4}, 4,0,0,1,0))
        return 1;
    std::puts("JIT memory run decoder: 10 passed");
    constexpr uint32_t base = 0x200000, stride = 32, blocks = 262144, hot = 4096;
    for (bool hle : {false, true, true, false})
    {
        PcConfig cfg;
        cfg.ramMb = 16;
        cfg.cpus = 1;
        cfg.jit = true;
        cfg.bootHle = hle;
        cfg.hwAccel = false;
        cfg.postDelayMs = 0;
        auto m = std::make_unique<PcMachine>(cfg);
        m->PowerOn();
        EnterFlat(*m);
        auto& c = m->cpu;
        if (!c.halted || !c.seg[PcCpu::CS].big || m->BootHleActive() != hle) return 1;
        for (uint32_t i = 0; i < blocks; ++i)
        {
            // add eax,1 / xor edx,eax / add ebx,edx / jmp next
            const uint8_t block[] = {0x83,0xC0,1, 0x31,0xC2, 0x01,0xD3, 0xEB,stride-9};
            std::memcpy(m->ram + base + i * stride, block, sizeof(block));
        }
        m->ram[base + blocks * stride] = 0xF4;
        for (int pass = 0; pass < 2; ++pass)
        {
            const auto first = c.jitCompiles;
            const uint32_t size = pass ? hot : blocks;
            uint32_t dx = 0, bx = 0;
            for (uint32_t i = 1; i <= size; ++i) { dx ^= i; bx += dx; }
            const auto begin = std::chrono::steady_clock::now();
            for (int repeat = 0; repeat < (pass ? 64 : 1); ++repeat)
            {
                c.eip = base + (blocks - size) * stride;
                c.r[PcCpu::EAX] = c.r[PcCpu::EBX] = c.r[PcCpu::EDX] = 0;
                c.halted = false;
                RunToHalt(*m, true);
                if (!c.halted || c.eip != base + blocks * stride + 1 ||
                    c.r[PcCpu::EAX] != size || c.r[PcCpu::EDX] != dx || c.r[PcCpu::EBX] != bx)
                    return 1;
            }
            const double ms = std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-begin).count();
            std::printf("JIT startup hle=%d %s %.3f ms compiles=%llu checksum=%08X\n",
                int(hle), pass ? "repeat" : "cold", ms, (unsigned long long)(c.jitCompiles-first), c.r[PcCpu::EBX]);
        }
    }
    return 0;
}

int PcJit64RandomTest(int iterations, bool verbose)
{
    NoTierScope noTier;
    PcConfig cfg;
    cfg.ramMb = 16;
    cfg.postDelayMs = 0;
    cfg.acpi = false;
    cfg.cpu64 = true;

    auto m = std::make_unique<PcMachine>(cfg);
    m->PowerOn();
    EnterLong(*m);

    if (!(m->cpu.efer & 0x400))
    {
        std::printf("long mode was not entered\n");
        return 1;
    }

    int failures = 0;

    // ADDSS xmm0,xmm1: первый NaN имеет приоритет, старшие 96 бит не меняются.
    // Битовые результаты сверены с аппаратным x86-64, включая случай из программы 1109.
    {
        const uint8_t addss[] = { 0xF3, 0x0F, 0x58, 0xC1, 0xF4 };
        std::memcpy(m->ram + CodeAt, addss, sizeof(addss));
        auto& c = m->cpu;
        c.JitFlush();
        c.cr0 &= ~0xCu;
        c.cr4 |= 0x600;
        for (bool jit : { false, true })
        {
            for (uint32_t dst : { 0xFFF00000u, 0xFFB00000u })
            {
                c.xmm[0].d[0] = dst;
                c.xmm[0].d[1] = 0x12345678;
                c.xmm[1].d[0] = 0x7F80F5D9;
                c.eflags = 2;
                c.SetRip(CodeAt);
                c.halted = false;
                RunToHalt(*m, jit);
                if (!c.halted || c.xmm[0].d[0] != 0xFFF00000u || c.xmm[0].d[1] != 0x12345678)
                {
                    std::printf("[FAIL jit64] ADDSS NaN, jit=%d, got %08X\n", jit, c.xmm[0].d[0]);
                    failures++;
                }
            }
        }
        c.JitFlush();
    }

    // Данные на странице без скомпилированных блоков можно писать напрямую,
    // но при наличии блока запись должна остаться под контролем инвалидации.
    {
        auto& cpu = m->cpu;
        const size_t originalSize = cpu.jitCode.size();
        if (originalSize <= (DataAt >> 12)) cpu.jitCode.resize((DataAt >> 12) + 1);
        auto& state = cpu.jitCode[DataAt >> 12];
        const uint8_t originalState = state;
        cpu.FlushHostPages();
        state = 1;
        cpu.Cache64(DataAt, DataAt, true);
        const bool protectedCode = !cpu.Host64(cpu.write64, DataAt);
        state = 2;
        cpu.Cache64(DataAt, DataAt, true);
        const bool cachedData = cpu.Host64(cpu.write64, DataAt) == m->ram + DataAt;
        state = originalState;
        cpu.jitCode.resize(originalSize);
        cpu.FlushHostPages();

        char* value = nullptr;
        _dupenv_s(&value, nullptr, "DIMOBOX_NOINTERPWRITE64");
        const bool forceSlow = value && value[0] == '1';
        free(value);

        if (!protectedCode || cachedData == forceSlow)
        {
            std::printf("long mode: неверная защита страницы записи JIT\n");
            return 1;
        }
    }

    // отладка: DIMOBOX_JITONLY=N — прогнать только итерацию N (со своими данными), для разбора FAIL
    static const long onlyIt = []() { char* v = nullptr; size_t len = 0; _dupenv_s(&v, &len, "DIMOBOX_JITONLY"); long r = v ? std::strtol(v, nullptr, 10) : -1; free(v); return r; }();

    for (int it = 0; it < iterations; it++)
    {
        if (onlyIt >= 0 && it != (int)onlyIt) continue;

        Gen64 gen((uint32_t)it * 2246822519u + 777);
        int count = 8 + (int)gen.R(40);

        // отладка: DIMOBOX_JITCUT=K — только первые K команд программы (бисект внутри FAIL-итерации)
        static const long cutAt = []() { char* v = nullptr; size_t len = 0; _dupenv_s(&v, &len, "DIMOBOX_JITCUT"); long r = v ? std::strtol(v, nullptr, 10) : -1; free(v); return r; }();

        if (cutAt >= 0 && count > (int)cutAt) count = (int)cutAt;

        // отладка: DIMOBOX_JITPROG="48 85 C0 ..." — проверить одну заданную программу (данные — от итерации 0)
        static const std::string prog = []() { char* v = nullptr; size_t len = 0; _dupenv_s(&v, &len, "DIMOBOX_JITPROG"); std::string r = v ? v : ""; free(v); return r; }();

        if (!prog.empty())
        {
            if (it > 0) break;
            std::istringstream hex(prog);
            std::string byte;
            while (hex >> byte) gen.B((uint8_t)std::stoul(byte, nullptr, 16));

            // отладка: DIMOBOX_JITDATA=N — регистры/флаги/память как у итерации N (прогон её генератора впустую)
            static const long dataIt = []() { char* v = nullptr; size_t len = 0; _dupenv_s(&v, &len, "DIMOBOX_JITDATA"); long r = v ? std::strtol(v, nullptr, 10) : -1; free(v); return r; }();

            if (dataIt >= 0)
            {
                Gen64 dg((uint32_t)dataIt * 2246822519u + 777);
                int dc = 8 + (int)dg.R(40);
                for (int i = 0; i < dc; i++) dg.One64();
                gen.rng = dg.rng;
            }
        }
        else
        {
            for (int i = 0; i < count; i++) gen.One64();
        }

        gen.B(0xF4);
        std::memcpy(m->ram + CodeAt, gen.b.data(), gen.b.size());
        m->cpu.JitFlush();

        uint64_t regs[16];
        for (int i = 0; i < 16; i++) regs[i] = ((uint64_t)gen.rng() << 32) | gen.rng();
        regs[PcCpu::EBX] = DataAt + 0x80 + gen.R(0xE00);      // [rbx - 80h .. + 7Fh] — внутри сверяемой области
        regs[PcCpu::ESP] = StackTop - 0x40;
        uint32_t flags = 2 | (gen.rng() & 0x8D5);
        std::vector<uint8_t> data(0x1100);
        for (uint8_t& v : data) v = (uint8_t)gen.rng();

        uint8_t xin[256];
        for (uint8_t& v : xin) v = (uint8_t)gen.rng();
        uint8_t x1[256], x2[256];

        auto run = [&](bool jit, uint64_t* outRegs, uint32_t& outFlags, uint64_t& outRip, std::vector<uint8_t>& outMem)
        {
            PcCpu& c = m->cpu;
            std::memcpy(c.xmm, xin, 256);
            c.cr0 &= ~0xCu;
            c.cr4 |= 0x600;
            for (int i = 0; i < 16; i++) c.g[i] = regs[i];
            c.eflags = flags;
            c.SetRip(CodeAt);
            c.halted = false;
            c.gsBase = 0;
            // сбрасываем 64-КБ сегмент данных С ЗАПАСОМ ВНИЗ: 8-битные операции со старшими регистрами
            // (bh и т. п.) меняют rbx, и обращения [rbx+x] «сбегают» за сверяемую область в обе стороны —
            // без полного сброса JIT-прогон читал бы мусор, оставленный прогоном интерпретатора
            std::memset(m->ram + DataAt - 0x10000, 0, 0x20000);
            std::memcpy(m->ram + DataAt, data.data(), data.size());
            std::memset(m->ram + StackTop - 0x100, 0, 0x100);
            RunToHalt(*m, jit);
            for (int i = 0; i < 16; i++) outRegs[i] = c.g[i];
            outFlags = c.eflags;
            outRip = c.Rip();
            outMem.assign(m->ram + DataAt, m->ram + DataAt + 0x1100);
            outMem.insert(outMem.end(), m->ram + StackTop - 0x100, m->ram + StackTop);
            std::memcpy(jit ? x2 : x1, c.xmm, 256);
        };

        uint64_t r1[16], r2[16];
        uint32_t f1 = 0, f2 = 0;
        uint64_t p1 = 0, p2 = 0;
        std::vector<uint8_t> m1, m2;

        run(false, r1, f1, p1, m1);

        for (int pass = 0; pass < 2; pass++)
        {
            run(true, r2, f2, p2, m2);

            bool same = std::memcmp(r1, r2, sizeof(r1)) == 0 && (f1 & 0x8D5) == (f2 & 0x8D5) && p1 == p2 && m1 == m2 &&
                std::memcmp(x1, x2, 256) == 0;

            if (!same)
            {
                failures++;

                if (verbose && failures <= 5)
                {
                    std::printf("[FAIL jit64] iteration %d pass %d, code:", it, pass);
                    for (uint8_t v : gen.b) std::printf(" %02X", v);
                    std::printf("\n");
                    for (int i = 0; i < 16; i++)
                        if (r1[i] != r2[i]) std::printf("  r%d interp %016llX jit %016llX\n", i, (unsigned long long)r1[i], (unsigned long long)r2[i]);
                    if ((f1 & 0x8D5) != (f2 & 0x8D5)) std::printf("  flags interp %03X jit %03X\n", f1 & 0x8D5, f2 & 0x8D5);

                    // отладка PF: байт результата add [rbx+58], rdi и его чётность
                    if (verbose)
                    {
                        int mo = (int)(r1[PcCpu::EBX] - DataAt) + 0x58;
                        uint8_t pv = (mo >= 0 && mo < (int)m1.size()) ? m1[mo] : 0;
                        int par = pv; par ^= par >> 4; par &= 0xF; par = (0x6996 >> par) & 1;
                        std::printf("  dbg rbx %016llX rdi %016llX byte %02X parityIsOdd %d\n",
                            (unsigned long long)r1[PcCpu::EBX], (unsigned long long)r1[PcCpu::EDI], pv, par);
                    }
                    for (int xr = 0; xr < 16; xr++)
                        if (std::memcmp(x1 + xr * 16, x2 + xr * 16, 16))
                        {
                            std::printf("  xmm%d in", xr);
                            for (int b = 15; b >= 0; b--) std::printf(b % 4 == 3 ? " %02X" : "%02X", xin[xr * 16 + b]);
                            std::printf("\n    interp");
                            for (int b = 15; b >= 0; b--) std::printf(b % 4 == 3 ? " %02X" : "%02X", x1[xr * 16 + b]);
                            std::printf("\n    jit   ");
                            for (int b = 15; b >= 0; b--) std::printf(b % 4 == 3 ? " %02X" : "%02X", x2[xr * 16 + b]);
                            std::printf("\n");
                        }
                    if (p1 != p2) std::printf("  rip interp %llX jit %llX\n", (unsigned long long)p1, (unsigned long long)p2);
                    for (size_t i = 0; i < m1.size(); i++)
                        if (m1[i] != m2[i]) { std::printf("  mem +%zX interp %02X jit %02X\n", i, m1[i], m2[i]); break; }
                }

                break;
            }
        }
    }

    // скорость в 64-битном режиме: add rax, [rbx+8]; xor rdx, rax; inc rsi; mov [rbx+16], rdx; lea r8, [rsi+rdx*2+5]; dec ecx; jnz
    {
        const uint8_t loop[] = { 0xB9, 0x80, 0x84, 0x1E, 0x00,
            0x48, 0x03, 0x43, 0x08, 0x48, 0x31, 0xC2, 0x48, 0xFF, 0xC6, 0x48, 0x89, 0x53, 0x10, 0x4C, 0x8D, 0x44, 0x56, 0x05,
            0xFF, 0xC9, 0x75, 0xE9, 0xF4 };
        std::memcpy(m->ram + CodeAt, loop, sizeof(loop));

        for (int jit = 0; jit < 2; jit++)
        {
            m->cpu.JitFlush();
            PcCpu& c = m->cpu;
            for (int i = 0; i < 16; i++) c.g[i] = 0;
            c.g[PcCpu::EBX] = DataAt;
            c.g[PcCpu::ESP] = StackTop - 0x40;
            c.eflags = 2;
            c.SetRip(CodeAt);
            c.halted = false;

            auto t0 = std::chrono::steady_clock::now();
            uint64_t before = c.instructions;
            c.jitEnabled = jit != 0;

            while (!c.halted) c.Run(100000);

            double sec = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();

            if (verbose) std::printf("loop64 %s: %.0f MIPS\n", jit ? "JIT" : "interpreter", (double)(c.instructions - before) / sec / 1e6);
        }
    }

    if (verbose)
    {
        std::printf("JIT 64 random test: %d programs, %d mismatches\n", iterations, failures);
    }

    return failures;
}


static int FlatRandomTest(int iterations, bool verbose, bool compat)
{
    NoTierScope noTier;
    PcConfig cfg;
    cfg.ramMb = 16;
    cfg.postDelayMs = 0;
    cfg.acpi = false;

    auto m = std::make_unique<PcMachine>(cfg);
    m->PowerOn();

    if (compat)
    {
        EnterCompat(*m);

        // проверка: long mode и 32-битный CS
        if (!(m->cpu.efer & 0x400) || m->cpu.seg[PcCpu::CS].code64 || !m->cpu.seg[PcCpu::CS].big)
        {
            if (verbose) std::printf("JIT compat test: cannot enter compatibility mode\n");
            return 1;
        }
    }
    else
    {
        EnterFlat(*m);
    }

    int failures = 0;

    for (int it = 0; it < iterations; it++)
    {
        Gen gen((uint32_t)it * 2654435761u + 12345);

        int count = 8 + (int)gen.R(40);

        for (int i = 0; i < count; i++)
        {
            gen.One();
        }

        gen.B(0xF4);

        std::memcpy(m->ram + CodeAt, gen.b.data(), gen.b.size());
        m->cpu.JitFlush();

        Snap start;

        for (int i = 0; i < 8; i++) start.r[i] = gen.rng();
        start.r[PcCpu::EBX] = DataAt + gen.R(0xF80) * 1;
        start.r[PcCpu::ESP] = StackTop - 0x40;
        start.flags = 2 | (gen.rng() & 0x8D5);
        start.data.resize(0x1100);
        for (uint8_t& v : start.data) v = (uint8_t)gen.rng();

        // интерпретатор
        SetState(*m, start);
        RunToHalt(*m, false);
        Snap ref = GetState(*m);

        // JIT: дважды (второй раз страницы уже в кэше — работает переведённый код, а не откат)
        Snap got;

        for (int pass = 0; pass < 2; pass++)
        {
            SetState(*m, start);
            RunToHalt(*m, true);
            got = GetState(*m);

            bool same = std::memcmp(ref.r, got.r, sizeof(ref.r)) == 0 && (ref.flags & 0x8D5) == (got.flags & 0x8D5) &&
                ref.eip == got.eip && ref.data == got.data;

            // отладка: DIMOBOX_JITTEST_IT=N — флаги программы N (сравнить плоский режим и режим совместимости)
            {
                static const int showIt = []() { char* v = nullptr; size_t len = 0; _dupenv_s(&v, &len, "DIMOBOX_JITTEST_IT"); int r = v ? std::atoi(v) : -1; free(v); return r; }();

                if (verbose && it == showIt)
                {
                    std::printf("  it %d%s pass %d: flags interp %03X jit %03X\n", it, compat ? " compat" : "", pass, ref.flags & 0x8D5, got.flags & 0x8D5);
                    for (int i = 0; i < 8; i++) std::printf("   r%d %08X %08X\n", i, ref.r[i], got.r[i]);
                    std::printf("   start flags %03X\n", start.flags);
                }
            }

            if (!same)
            {
                failures++;

                if (verbose && failures <= 5)
                {
                    std::printf("[FAIL jit] iteration %d pass %d, code:", it, pass);
                    for (uint8_t v : gen.b) std::printf(" %02X", v);
                    std::printf("\n");
                    for (int i = 0; i < 8; i++)
                        if (ref.r[i] != got.r[i]) std::printf("  r%d interp %08X jit %08X\n", i, ref.r[i], got.r[i]);
                    if ((ref.flags & 0x8D5) != (got.flags & 0x8D5)) std::printf("  flags interp %03X jit %03X\n", ref.flags & 0x8D5, got.flags & 0x8D5);
                    if (ref.eip != got.eip) std::printf("  eip interp %08X jit %08X\n", ref.eip, got.eip);
                    for (size_t i = 0; i < ref.data.size(); i++)
                        if (ref.data[i] != got.data[i]) { std::printf("  mem +%zX interp %02X jit %02X\n", i, ref.data[i], got.data[i]); break; }
                    // x87 и MMX целиком (после данных и стека)
                    for (int which = 0; which < 2; which++)
                    {
                        const std::vector<uint8_t>& d = which ? got.data : ref.data;
                        std::printf("  %s fpu:", which ? "jit   " : "interp");
                        for (size_t i = 0x1200; i < d.size(); i++) std::printf("%s%02X", (i - 0x1200) % 8 == 0 ? " " : "", d[i]);
                        std::printf("\n");
                    }
                }

                break;
            }
        }
    }

    // скорость: цикл с арифметикой и памятью
    {
        Gen gen(1);
        auto& b = gen.b;
        // ecx = 2 000 000; цикл: add eax, [ebx+8]; xor edx, eax; inc esi; mov [ebx+16], edx; lea edi, [esi+edx*2+5]; dec ecx; jnz
        b = { 0xB9, 0x80, 0x84, 0x1E, 0x00,
              0x03, 0x43, 0x08, 0x31, 0xC2, 0x46, 0x89, 0x53, 0x10, 0x8D, 0x7C, 0x56, 0x05, 0x49, 0x75, 0xF0, 0xF4 };

        std::memcpy(m->ram + CodeAt, b.data(), b.size());

        for (int jit = 0; jit < 2; jit++)
        {
            m->cpu.JitFlush();
            Snap s{};
            s.r[PcCpu::EBX] = DataAt;
            s.r[PcCpu::ESP] = StackTop - 0x40;
            s.flags = 2;
            s.data.assign(0x1100, 0);
            SetState(*m, s);

            auto t0 = std::chrono::steady_clock::now();
            uint64_t before = m->cpu.instructions;
            m->cpu.jitEnabled = jit != 0;

            while (!m->cpu.halted)
            {
                m->cpu.Run(100000);
            }

            double sec = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
            double mips = (double)(m->cpu.instructions - before) / sec / 1e6;

            if (verbose) std::printf("loop%s %s: %.0f MIPS\n", compat ? " (compat)" : "", jit ? "JIT" : "interpreter", mips);
        }
    }

    if (verbose)
    {
        std::printf("JIT random test%s: %d programs, %d mismatches\n", compat ? " (compat mode)" : "", iterations, failures);
    }

    return failures;
}


int PcJitRandomTest(int iterations, bool verbose)
{
    return FlatRandomTest(iterations, verbose, false);
}


int PcJitCompatRandomTest(int iterations, bool verbose)
{
    return FlatRandomTest(iterations, verbose, true);
}



// ============================================================
// 16-битный защищённый режим с сегментами (как загрузчик Windows bootmgr): ARM64 — PcJitA64Seg.inc
// ============================================================

namespace
{
    // кэши сегментов задаются прямо (дескрипторы не нужны: ни JIT, ни интерпретатор их не перечитывают)
    void Seg16(PcCpu& c, int s, uint32_t base, bool code)
    {
        PcSegment& g = c.seg[s];
        g.sel = code ? 0x50 : 0x58;
        g.base = base;
        g.limit = 0xFFFF;
        g.access = code ? 0x9B : 0x93;
        g.big = false;
        g.valid = true;
        g.readable = true;
        g.writable = !code;
        g.lo = 0;
        g.hi = 0xFFFF;
        g.code64 = false;
    }

    // CS: база CodeAt, IP 0; DS ES SS: база DataAt (данные — смещения 0..1100h, стек — SP около FFC0h = StackTop - 40h)
    void Enter16(PcMachine& m)
    {
        PcCpu& c = m.cpu;
        Seg16(c, PcCpu::CS, CodeAt, true);

        for (int s : { PcCpu::DS, PcCpu::ES, PcCpu::SS, PcCpu::FS, PcCpu::GS })
        {
            Seg16(c, s, DataAt, false);
        }

        c.FlushTlb();
    }

    struct Gen16
    {
        std::mt19937 rng;
        std::vector<uint8_t> b;

        explicit Gen16(uint32_t seed) : rng(seed) {}

        uint32_t R(uint32_t n) { return rng() % n; }
        void B(uint8_t v) { b.push_back(v); }
        void W(uint32_t v) { B((uint8_t)v); B((uint8_t)(v >> 8)); }
        void D(uint32_t v) { W(v); W(v >> 16); }
        uint32_t Imm16() { uint32_t v = rng(); switch (R(4)) { case 0: return v & 0xFF; case 1: return (uint32_t)(int32_t)(int8_t)v & 0xFFFF; case 2: return (v & 0x8000) ? 0x7FFF : 0x8000; default: return v & 0xFFFF; } }

        // приёмник 16: не BX (база данных) и не SP
        int Dst() { static const int d[6] = { 0, 1, 2, 5, 6, 7 }; return d[R(6)]; }
        int Src() { return (int)R(8); }
        // 8-битный приёмник: AL CL DL AH CH DH (не BL/BH)
        int Dst8() { static const int d[6] = { 0, 1, 2, 4, 5, 6 }; return d[R(6)]; }

        // [bx + disp8] (смещения до 7Ch)
        void Mem(int reg) { B((uint8_t)(0x47 | (reg << 3))); B((uint8_t)(R(32) * 4)); }
        void RegRm(int reg, int rm) { B((uint8_t)(0xC0 | (reg << 3) | rm)); }

        void One()
        {
            int alu = (int)R(8);

            switch (R(30))
            {
            case 0: B((uint8_t)(0x01 + 8 * alu)); RegRm(Src(), Dst()); break;                         // ALU r/m16, r16
            case 1: B((uint8_t)(0x03 + 8 * alu)); Mem(Dst()); break;                                   // ALU r16, [bx+d]
            case 2: B((uint8_t)(0x01 + 8 * alu)); Mem(Src()); break;                                   // ALU [bx+d], r16
            case 3: B((uint8_t)(0x00 + 8 * alu)); RegRm(Src(), Dst8()); break;                         // ALU r/m8, r8
            case 4: B((uint8_t)(0x05 + 8 * alu)); W(Imm16()); break;                                   // ALU AX, imm16
            case 5: B((uint8_t)(0x04 + 8 * alu)); B((uint8_t)rng()); break;                            // ALU AL, imm8
            case 6:
            {
                int q = (int)R(4);
                if (q == 0) { B(0x83); RegRm(alu, Dst()); B((uint8_t)rng()); }
                else if (q == 1) { B(0x81); RegRm(alu, Dst()); W(Imm16()); }
                else if (q == 2) { B(0x80); RegRm(alu, Dst8()); B((uint8_t)rng()); }
                else { B(0x83); Mem(alu); B((uint8_t)rng()); }
                break;
            }
            case 7: B((uint8_t)((R(2) ? 0x40 : 0x48) + Dst())); break;                                 // INC/DEC r16
            case 8: if (R(2)) { B(0xFF); Mem((int)R(2)); } else { B(0xFE); RegRm((int)R(2), Dst8()); } break;   // INC/DEC r/m
            case 9: B((uint8_t)(0x50 + Src())); B((uint8_t)(0x58 + Dst())); break;                     // PUSH r16; POP r16
            case 10: if (R(2)) { B(0x6A); B((uint8_t)rng()); } else { B(0x68); W(Imm16()); } B((uint8_t)(0x58 + Dst())); break;
            case 11:
            {
                int q = (int)R(4);
                if (q == 0) { B(0x8B); RegRm(Dst(), Src()); }
                else if (q == 1) { B(0x8B); Mem(Dst()); }
                else if (q == 2) { B(0x89); Mem(Src()); }
                else if (R(2)) { B(0x8A); Mem(Dst8()); }
                else { B(0x88); RegRm(Src(), Dst8()); }
                break;
            }
            case 12: if (R(2)) { B((uint8_t)(0xB8 + Dst())); W(Imm16()); } else { B((uint8_t)(0xB0 + Dst8())); B((uint8_t)rng()); } break;
            case 13: if (R(2)) { B(0xC7); Mem(0); W(Imm16()); } else { B(0xC6); Mem(0); B((uint8_t)rng()); } break;
            case 14: B(0x8D); B((uint8_t)(0x40 | (Dst() << 3) | R(8))); B((uint8_t)rng()); break;   // LEA r16, [.. + d8]
            case 15:
            {
                int sop = (int)R(8);
                int q = (int)R(3);
                if (q == 0) { B(0xD1); RegRm(sop, Dst()); }
                else if (q == 1) { B(0xD0); RegRm(sop, Dst8()); }
                else { B(0xD1); Mem(sop); }
                break;
            }
            case 16: B((uint8_t)(0x70 + R(16))); B(1); B(0x46); break;                                // Jcc через INC SI
            case 17: B(0xEB); B(1); B(0x46); break;
            case 18: { const uint8_t c[] = { 0xE8, 0x02, 0x00, 0xEB, 0x01, 0xC3 }; for (uint8_t v : c) B(v); break; }   // CALL, RET
            case 19: B(R(2) ? 0xE3 : 0xE2); B(1); B(0x46); break;                                     // JCXZ / LOOP
            case 20:
                if (R(2)) { B(0x85); RegRm(Src(), Dst()); }
                else if (R(2)) { B(0xA9); W(Imm16()); }
                else { B(0xA8); B((uint8_t)rng()); }
                break;
            case 21:
            {
                int q = (int)R(5);                                                                     // 32-битные операции
                B(0x66);
                if (q == 0) { B((uint8_t)(0x01 + 8 * alu)); RegRm(Src(), Dst()); }
                else if (q == 1) { B((uint8_t)(0xB8 + Dst())); D(rng()); }
                else if (q == 2) { B(0x83); RegRm(alu, Dst()); B((uint8_t)rng()); }
                else if (q == 3) { B(0xD1); RegRm((int)R(8), Dst()); }
                else { B((uint8_t)(0x50 + Src())); B(0x66); B((uint8_t)(0x58 + Dst())); }
                break;
            }
            case 22:
            {
                int q = (int)R(6);                                                                     // интерпретатором из блока
                if (q == 0) B(0x98);
                else if (q == 1) B(0x99);
                else if (q == 2) { B(0xF7); RegRm(4, Dst()); }
                else if (q == 3) { static const uint8_t x[4] = { 0x91, 0x92, 0x96, 0x97 }; B(x[R(4)]); }
                else if (q == 4) { B(0x0F); B(0xB6); RegRm(Dst(), Src()); }
                else { B(0xC1); RegRm((int)R(8), Dst()); B((uint8_t)R(20)); }
                break;
            }
            case 23: { static const uint8_t f[3] = { 0xF5, 0xF8, 0xF9 }; B(f[R(3)]); break; }
            case 24: { static const int d[5] = { 0, 1, 2, 6, 7 }; B(0x55); B(0x89); B(0xE5); B((uint8_t)(0x01 + 8 * alu)); RegRm(Src(), d[R(5)]); B(0xC9); break; }   // PUSH BP; MOV BP, SP; ... (не BP); LEAVE
            case 25: { static const uint8_t s[3] = { 0x26, 0x36, 0x3E }; B(s[R(3)]); B((uint8_t)(0x03 + 8 * alu)); Mem(Dst()); break; }
            case 26: B(0x2E); B(0x8B); Mem(Dst()); break;                                              // MOV r16, CS:[bx+d] (код)
            case 27: B(0xFF); Mem(6); B((uint8_t)(0x58 + Dst())); break;                               // PUSH [bx+d]; POP r16
            case 28: B(R(2) ? 0xA1 : 0xA3); W(R(0x7F0) * 2); break;                                    // MOV AX, moffs и обратно
            default: B((uint8_t)(0x01 + 8 * alu)); RegRm(Src(), Dst()); B((uint8_t)(0x13 + 8 * R(2))); RegRm(Dst(), Src()); break;   // ADC/SBB следом
            }
        }
    };
}


int PcJit16RandomTest(int iterations, bool verbose)
{
    NoTierScope noTier;
    PcConfig cfg;
    cfg.ramMb = 16;
    cfg.postDelayMs = 0;
    cfg.acpi = false;

    auto m = std::make_unique<PcMachine>(cfg);
    m->PowerOn();
    EnterFlat(*m);

    int failures = 0;

    auto set16 = [&](const Snap& s)
    {
        SetState(*m, s);
        Enter16(*m);
        m->cpu.eip = 0;
    };

    for (int it = 0; it < iterations; it++)
    {
        Gen16 gen((uint32_t)it * 2246822519u + 777);

        int count = 8 + (int)gen.R(40);

        for (int i = 0; i < count; i++)
        {
            gen.One();
        }

        gen.B(0xF4);

        std::memcpy(m->ram + CodeAt, gen.b.data(), gen.b.size());
        m->cpu.JitFlush();

        Snap start;

        for (int i = 0; i < 8; i++) start.r[i] = gen.rng();
        start.r[PcCpu::EBX] = (start.r[PcCpu::EBX] & 0xFFFF0000u) | (gen.R(0xF80) & ~1u);
        start.r[PcCpu::ESP] = (start.r[PcCpu::ESP] & 0xFFFF0000u) | 0xFFC0u;
        start.flags = 2 | (gen.rng() & 0x8D5);
        start.data.resize(0x1100);
        for (uint8_t& v : start.data) v = (uint8_t)gen.rng();

        set16(start);
        RunToHalt(*m, false);
        Snap ref = GetState(*m);

        Snap got;

        for (int pass = 0; pass < 2; pass++)
        {
            set16(start);
            RunToHalt(*m, true);
            got = GetState(*m);

            bool same = std::memcmp(ref.r, got.r, sizeof(ref.r)) == 0 && (ref.flags & 0x8D5) == (got.flags & 0x8D5) &&
                ref.eip == got.eip && ref.data == got.data;

            if (!same)
            {
                failures++;

                if (verbose && failures <= 5)
                {
                    std::printf("[FAIL jit16] iteration %d pass %d, code:", it, pass);
                    for (uint8_t v : gen.b) std::printf(" %02X", v);
                    std::printf("\n");
                    for (int i = 0; i < 8; i++)
                        if (ref.r[i] != got.r[i]) std::printf("  r%d interp %08X jit %08X\n", i, ref.r[i], got.r[i]);
                    if ((ref.flags & 0x8D5) != (got.flags & 0x8D5)) std::printf("  flags interp %03X jit %03X\n", ref.flags & 0x8D5, got.flags & 0x8D5);
                    if (ref.eip != got.eip) std::printf("  eip interp %08X jit %08X\n", ref.eip, got.eip);
                    for (size_t i = 0; i < ref.data.size(); i++)
                        if (ref.data[i] != got.data[i]) { std::printf("  mem +%zX interp %02X jit %02X\n", i, ref.data[i], got.data[i]); break; }
                }

                break;
            }
        }
    }

    // скорость: 16-битный цикл с памятью (как в загрузчике): mov ax, [bx+8]; add ax, si; shl ax, 1; rcl dx, 1;
    // mov [bx+16], ax; inc si; loop
    {
        std::vector<uint8_t> b = { 0xB9, 0x00, 0x00,
            0x8B, 0x47, 0x08, 0x01, 0xF0, 0xD1, 0xE0, 0xD1, 0xD2, 0x89, 0x47, 0x10, 0x46, 0xE2, 0xF1, 0xF4 };
        std::memcpy(m->ram + CodeAt, b.data(), b.size());

        for (int jit = 0; jit < 2; jit++)
        {
            m->cpu.JitFlush();
            Snap s{};
            s.r[PcCpu::ESP] = 0xFFC0;
            s.flags = 2;
            s.data.assign(0x1100, 0);
            set16(s);

            auto t0 = std::chrono::steady_clock::now();
            uint64_t before = m->cpu.instructions;
            m->cpu.jitEnabled = jit != 0;

            for (int rounds = 0; rounds < 30; rounds++)
            {
                m->cpu.eip = 0;
                m->cpu.halted = false;

                while (!m->cpu.halted)
                {
                    m->cpu.Run(100000);
                }
            }

            double sec = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
            double mips = (double)(m->cpu.instructions - before) / sec / 1e6;

            if (verbose) std::printf("loop16 %s: %.0f MIPS\n", jit ? "JIT" : "interpreter", mips);
        }
    }

    if (verbose)
    {
        std::printf("JIT 16 random test: %d programs, %d mismatches\n", iterations, failures);
    }

    return failures;
}
