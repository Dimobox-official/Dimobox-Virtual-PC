#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include "PcFuzz.h"
#include "PcMachine.h"

#include <cstdio>
#include <cstring>
#include <memory>
#include <random>
#include <string>
#include <vector>


// Сверка процессора PC-режима с настоящим процессором компьютера (--test-fuzz).
//
// Каждая инструкция (регистровые формы: арифметика, логика, сдвиги, умножение, деление, биты, SETcc, CMOVcc...)
// выполняется со случайными регистрами и флагами дважды: на процессоре хоста (64-битный режим — те же кодировки,
// размер операнда меняется префиксом 66h наоборот) и в эмуляторе в реальном режиме — интерпретатором и JIT.
// Сравниваются регистры и определённые архитектурой флаги.

namespace
{
    const uint32_t CF = 0x001, PF = 0x004, AF = 0x010, ZF = 0x040, SF = 0x080, OF = 0x800;
    const uint32_t Arith = CF | PF | AF | ZF | SF | OF;

    struct State
    {
        uint32_t r[8];
        uint32_t flags;
    };

    // машинный код хоста: регистры из State, инструкция, регистры и флаги обратно
    class HostRunner
    {

    public:

        HostRunner()
        {
            code = (uint8_t*)VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
        }

        ~HostRunner()
        {
            VirtualFree(code, 0, MEM_RELEASE);
        }

        void Run(const std::vector<uint8_t>& instruction, State& s)
        {
            std::vector<uint8_t> b =
            {
                0x53, 0x55, 0x56, 0x57, 0x41, 0x54,         // push rbx, rbp, rsi, rdi, r12
                0x49, 0x89, 0xCC,                           // mov r12, rcx
            };

            for (int i = 0; i < 8; i++)
            {
                if (i != 4)
                {
                    b.insert(b.end(), { 0x41, 0x8B, (uint8_t)(0x44 | (i << 3)), 0x24, (uint8_t)(i * 4) });   // mov reg, [r12 + i*4]
                }
            }

            b.insert(b.end(), { 0x45, 0x8B, 0x5C, 0x24, 0x20, 0x41, 0x53, 0x9D });  // mov r11d, [r12+32]; push r11; popfq
            b.insert(b.end(), instruction.begin(), instruction.end());
            b.insert(b.end(), { 0x9C, 0x41, 0x5B, 0xFC, 0x45, 0x89, 0x5C, 0x24, 0x20 });  // pushfq; pop r11; cld; mov [r12+32], r11d

            for (int i = 0; i < 8; i++)
            {
                if (i != 4)
                {
                    b.insert(b.end(), { 0x41, 0x89, (uint8_t)(0x44 | (i << 3)), 0x24, (uint8_t)(i * 4) });   // mov [r12 + i*4], reg
                }
            }

            b.insert(b.end(), { 0x41, 0x5C, 0x5F, 0x5E, 0x5D, 0x5B, 0xC3 });

            std::memcpy(code, b.data(), b.size());
            FlushInstructionCache(GetCurrentProcess(), code, b.size());

            reinterpret_cast<void(*)(State*)>(code)(&s);
        }


    private:

        uint8_t* code = nullptr;
    };


    struct Case
    {
        std::string name;
        std::vector<uint8_t> body;      // без префикса размера; ModRM — последний байт перед непосредственным
        int size;                        // 8, 16, 32
        int modrmAt;                     // -1 — без ModRM
        uint32_t defined;                // определённые флаги
        int kind;                        // 0 — обычная, 1 — деление, 2 — сдвиг (OF определён только для счёта 1), 3 — BSF/BSR, 4 — SHLD/SHRD
        int countAt;                     // для сдвига: позиция непосредственного счёта, -1 — CL или 1
        bool countOne;                   // D0/D1: счёт 1
    };


    std::vector<Case> MakeCases()
    {
        std::vector<Case> cases;

        static const char* const alu[8] = { "add", "or", "adc", "sbb", "and", "sub", "xor", "cmp" };

        for (int size : { 8, 16, 32 })
        {
            uint8_t w = size == 8 ? 0 : 1;
            std::string sz = std::to_string(size);

            for (int op = 0; op < 8; op++)
            {
                uint32_t def = (op == 1 || op == 4 || op == 6) ? (Arith & ~AF) : Arith;

                cases.push_back({ std::string(alu[op]) + sz + " rm,r", { (uint8_t)(op * 8 + w), 0 }, size, 1, def, 0, -1, false });
                cases.push_back({ std::string(alu[op]) + sz + " r,rm", { (uint8_t)(op * 8 + 2 + w), 0 }, size, 1, def, 0, -1, false });

                if (size == 8)
                {
                    cases.push_back({ std::string(alu[op]) + "8 imm", { 0x80, (uint8_t)(op << 3), 0x5A }, 8, 1, def, 0, -1, false });
                }
                else
                {
                    cases.push_back({ std::string(alu[op]) + sz + " imm8", { 0x83, (uint8_t)(op << 3), 0xF3 }, size, 1, def, 0, -1, false });
                }
            }

            cases.push_back({ "test" + sz, { (uint8_t)(0x84 + w), 0 }, size, 1, Arith & ~AF, 0, -1, false });
            cases.push_back({ "xchg" + sz, { (uint8_t)(0x86 + w), 0 }, size, 1, 0, 0, -1, false });
            cases.push_back({ "not" + sz, { (uint8_t)(0xF6 + w), 0x10 }, size, 1, 0, 0, -1, false });
            cases.push_back({ "neg" + sz, { (uint8_t)(0xF6 + w), 0x18 }, size, 1, Arith, 0, -1, false });
            cases.push_back({ "mul" + sz, { (uint8_t)(0xF6 + w), 0x20 }, size, 1, CF | OF, 0, -1, false });
            cases.push_back({ "imul" + sz, { (uint8_t)(0xF6 + w), 0x28 }, size, 1, CF | OF, 0, -1, false });
            cases.push_back({ "div" + sz, { (uint8_t)(0xF6 + w), 0x30 }, size, 1, 0, 1, -1, false });
            cases.push_back({ "idiv" + sz, { (uint8_t)(0xF6 + w), 0x38 }, size, 1, 0, 1, -1, false });
            cases.push_back({ "inc" + sz, { (uint8_t)(0xFE + w), 0x00 }, size, 1, Arith & ~CF, 0, -1, false });
            cases.push_back({ "dec" + sz, { (uint8_t)(0xFE + w), 0x08 }, size, 1, Arith & ~CF, 0, -1, false });

            static const char* const sh[8] = { "rol", "ror", "rcl", "rcr", "shl", "shr", "sal", "sar" };

            for (int op = 0; op < 8; op++)
            {
                if (op == 6)
                {
                    continue;
                }

                uint32_t def = op < 4 ? (CF | OF) : (Arith & ~AF);

                cases.push_back({ std::string(sh[op]) + sz + " 1", { (uint8_t)(0xD0 + w), (uint8_t)(op << 3) }, size, 1, def, 2, -1, true });
                cases.push_back({ std::string(sh[op]) + sz + " cl", { (uint8_t)(0xD2 + w), (uint8_t)(op << 3) }, size, 1, def, 2, -1, false });
                cases.push_back({ std::string(sh[op]) + sz + " imm", { (uint8_t)(0xC0 + w), (uint8_t)(op << 3), 0 }, size, 1, def, 2, 2, false });
            }

            for (int cc = 0; cc < 16; cc++)
            {
                if (size == 8)
                {
                    cases.push_back({ "set" + std::to_string(cc), { 0x0F, (uint8_t)(0x90 + cc), 0 }, 8, 2, 0, 0, -1, false });
                }
                else
                {
                    cases.push_back({ "cmov" + std::to_string(cc) + "_" + sz, { 0x0F, (uint8_t)(0x40 + cc), 0 }, size, 2, 0, 0, -1, false });
                }
            }

            if (size != 8)
            {
                cases.push_back({ "imul" + sz + " r,rm", { 0x0F, 0xAF, 0 }, size, 2, CF | OF, 0, -1, false });
                cases.push_back({ "imul" + sz + " r,rm,i8", { 0x6B, 0, 0x85 }, size, 1, CF | OF, 0, -1, false });
                cases.push_back({ "bt" + sz, { 0x0F, 0xA3, 0 }, size, 2, CF, 0, -1, false });
                cases.push_back({ "bts" + sz, { 0x0F, 0xAB, 0 }, size, 2, CF, 0, -1, false });
                cases.push_back({ "btr" + sz, { 0x0F, 0xB3, 0 }, size, 2, CF, 0, -1, false });
                cases.push_back({ "btc" + sz, { 0x0F, 0xBB, 0 }, size, 2, CF, 0, -1, false });
                cases.push_back({ "bt" + sz + " imm", { 0x0F, 0xBA, 0x20, 0x0B }, size, 2, CF, 0, -1, false });
                cases.push_back({ "btc" + sz + " imm", { 0x0F, 0xBA, 0x38, 0x13 }, size, 2, CF, 0, -1, false });
                cases.push_back({ "bsf" + sz, { 0x0F, 0xBC, 0 }, size, 2, ZF, 3, -1, false });
                cases.push_back({ "bsr" + sz, { 0x0F, 0xBD, 0 }, size, 2, ZF, 3, -1, false });
                cases.push_back({ "shld" + sz + " imm", { 0x0F, 0xA4, 0, 0 }, size, 2, Arith & ~AF, 4, 3, false });
                cases.push_back({ "shrd" + sz + " imm", { 0x0F, 0xAC, 0, 0 }, size, 2, Arith & ~AF, 4, 3, false });
                cases.push_back({ "shld" + sz + " cl", { 0x0F, 0xA5, 0 }, size, 2, Arith & ~AF, 4, -1, false });
                cases.push_back({ "shrd" + sz + " cl", { 0x0F, 0xAD, 0 }, size, 2, Arith & ~AF, 4, -1, false });
                cases.push_back({ "movzx8_" + sz, { 0x0F, 0xB6, 0 }, size, 2, 0, 0, -1, false });
                cases.push_back({ "movsx8_" + sz, { 0x0F, 0xBE, 0 }, size, 2, 0, 0, -1, false });
                cases.push_back({ "cbw/cwde" + sz, { 0x98 }, size, -1, 0, 0, -1, false });
                cases.push_back({ "cwd/cdq" + sz, { 0x99 }, size, -1, 0, 0, -1, false });
            }

            if (size == 32)
            {
                cases.push_back({ "movzx16_32", { 0x0F, 0xB7, 0 }, 32, 2, 0, 0, -1, false });
                cases.push_back({ "movsx16_32", { 0x0F, 0xBF, 0 }, 32, 2, 0, 0, -1, false });
            }

            cases.push_back({ "cmpxchg" + sz, { 0x0F, (uint8_t)(0xB0 + w), 0 }, size, 2, Arith, 0, -1, false });
            cases.push_back({ "xadd" + sz, { 0x0F, (uint8_t)(0xC0 + w), 0 }, size, 2, Arith, 0, -1, false });
        }

        cases.push_back({ "sahf", { 0x9E }, 8, -1, CF | PF | AF | ZF | SF, 0, -1, false });
        cases.push_back({ "lahf", { 0x9F }, 8, -1, 0, 0, -1, false });
        cases.push_back({ "cmc", { 0xF5 }, 8, -1, Arith, 0, -1, false });

        return cases;
    }


    uint32_t Mask(int size) { return size == 8 ? 0xFF : (size == 16 ? 0xFFFF : 0xFFFFFFFF); }


    // деление без #DE: делитель не 0, частное помещается
    bool DivisionOk(const Case& c, const State& s, int rm)
    {
        bool isSigned = c.name.rfind("idiv", 0) == 0;
        int size = c.size;

        uint64_t divisor;

        if (size == 8)
        {
            divisor = rm < 4 ? (s.r[rm] & 0xFF) : ((s.r[rm - 4] >> 8) & 0xFF);
        }
        else
        {
            divisor = s.r[rm] & Mask(size);
        }

        if (divisor == 0)
        {
            return false;
        }

        if (!isSigned)
        {
            uint64_t dividend = size == 8 ? (s.r[0] & 0xFFFF) :
                (size == 16 ? (((uint64_t)(s.r[2] & 0xFFFF) << 16) | (s.r[0] & 0xFFFF)) : (((uint64_t)s.r[2] << 32) | s.r[0]));

            return dividend / divisor <= Mask(size);
        }

        int64_t d;
        int64_t v;

        if (size == 8)
        {
            d = (int8_t)divisor;
            v = (int16_t)(s.r[0] & 0xFFFF);
        }
        else if (size == 16)
        {
            d = (int16_t)divisor;
            v = (int32_t)(((s.r[2] & 0xFFFF) << 16) | (s.r[0] & 0xFFFF));
        }
        else
        {
            d = (int32_t)divisor;
            v = (int64_t)(((uint64_t)s.r[2] << 32) | s.r[0]);

            if (v == INT64_MIN && d == -1)
            {
                return false;
            }
        }

        int64_t q = v / d;
        int64_t lim = size == 8 ? 0x7F : (size == 16 ? 0x7FFF : 0x7FFFFFFF);

        return q <= lim && q >= -lim - 1;
    }
}



int RunCpuFuzz()
{
    // сверка идёт с процессором хоста в 64-битном коде — на 32-битной сборке не выполняется
    if (sizeof(void*) != 8)
    {
        std::printf("CPU fuzz: skipped (32-bit host)\n");
        return 0;
    }

    PcConfig cfg;

    cfg.ramMb = 16;
    cfg.postDelayMs = 0;

    auto machine = std::make_unique<PcMachine>(cfg);
    PcMachine& m = *machine;

    m.PowerOn();

    PcCpu& c = m.cpu;
    HostRunner host;
    std::mt19937 rng(12345);

    static const uint32_t special[] = { 0, 1, 2, 0x7F, 0x80, 0xFF, 0x100, 0x7FFF, 0x8000, 0xFFFF, 0x10000, 0x7FFFFFFF,
        0x80000000, 0xFFFFFFFF, 0xFFFFFFFE, 0x55AA55AA, 0x0F0F0F0F, 0x12345678 };

    auto randomValue = [&]() -> uint32_t
    {
        uint32_t k = rng() % 4;

        if (k == 0)
        {
            return special[rng() % (sizeof(special) / sizeof(special[0]))];
        }

        if (k == 1)
        {
            return rng() & 0xFF;
        }

        if (k == 2)
        {
            return rng() & 0xFFFF;
        }

        return rng();
    };

    std::vector<Case> cases = MakeCases();

    int failures = 0;
    int tested = 0;

    for (const Case& cs : cases)
    {
        int reported = 0;


        for (int iter = 0; iter < 400; iter++)
        {
            State s = {};

            for (int i = 0; i < 8; i++)
            {
                s.r[i] = randomValue();
            }

            s.r[4] = 0x7000;
            s.flags = (rng() & Arith) | 2;

            // ModRM: регистровая форма, без SP/ESP (у 8-битных 4..7 — AH..BH)
            std::vector<uint8_t> body = cs.body;
            int rm = 0;
            int reg = 0;

            if (cs.modrmAt >= 0)
            {
                do
                {
                    rm = (int)(rng() % 8);
                    reg = (int)(rng() % 8);
                } while ((cs.size != 8 || cs.modrmAt == 2) && (rm == 4 || reg == 4));

                bool regFieldIsOp = body[cs.modrmAt] != 0 || cs.body[0] == 0xF6 || cs.body[0] == 0xF7 || cs.body[0] == 0xFE || cs.body[0] == 0xFF ||
                    cs.body[0] == 0xD0 || cs.body[0] == 0xD1 || cs.body[0] == 0xD2 || cs.body[0] == 0xD3 || cs.body[0] == 0xC0 ||
                    cs.body[0] == 0xC1 || cs.body[0] == 0x80 || cs.body[0] == 0x83 || (cs.body[0] == 0x0F && cs.body[1] == 0xBA);

                // MOVZX/MOVSX 8 -> 16/32 и SETcc: источник/приёмник 8-битный, второй регистр — полный: SP запрещён только там
                body[cs.modrmAt] = (uint8_t)(0xC0 | (regFieldIsOp ? body[cs.modrmAt] : (reg << 3)) | rm);

                if (regFieldIsOp)
                {
                    reg = (body[cs.modrmAt] >> 3) & 7;
                }
            }

            if (cs.kind == 2 && cs.countAt >= 0)
            {
                body[cs.countAt] = (uint8_t)(rng() % 40);
            }

            // SHLD/SHRD: счёт меньше размера (иначе результат не определён)
            if (cs.kind == 4)
            {
                uint32_t count = rng() % cs.size;

                if (cs.countAt >= 0)
                {
                    body[cs.countAt] = (uint8_t)count;
                }
                else
                {
                    s.r[1] = (s.r[1] & ~0xFFu) | count;
                }
            }

            if (cs.kind == 1 && !DivisionOk(cs, s, rm))
            {
                continue;
            }

            // BSF/BSR: источник 0 — приёмник не определён
            if (cs.kind == 3 && (s.r[rm] & Mask(cs.size)) == 0)
            {
                continue;
            }

            // сдвиги: OF определён только при счёте 1 (с маской 1Fh), при счёте 0 флаги не меняются
            uint32_t defined = cs.defined;

            if (cs.kind == 2 || cs.kind == 4)
            {
                uint32_t count = cs.countOne ? 1 : (cs.countAt >= 0 ? body[cs.countAt] : (s.r[1] & 0xFF));

                count &= 0x1F;

                if (count != 1)
                {
                    defined &= ~OF;
                }

                // SHL/SHR/SAR со счётом не меньше размера: CF не определён
                bool plainShift = cs.kind == 2 && ((body[cs.modrmAt] >> 3) & 7) >= 4;

                if (plainShift && count >= (uint32_t)cs.size)
                {
                    defined &= ~CF;
                }

                // RCL/RCR 8/16: счёт по модулю 9/17; ROL/ROR 8/16 с кратным размеру счётом — OF тоже не определён
            }

            std::vector<uint8_t> hostCode;
            std::vector<uint8_t> guestCode;

            if (cs.size == 16)
            {
                hostCode.push_back(0x66);
            }

            if (cs.size == 32)
            {
                guestCode.push_back(0x66);
            }

            hostCode.insert(hostCode.end(), body.begin(), body.end());
            guestCode.insert(guestCode.end(), body.begin(), body.end());

            State expected = s;

            host.Run(hostCode, expected);

            // эмулятор: интерпретатор, затем JIT
            for (int mode = 0; mode < 2; mode++)
            {
                std::memcpy(m.ram + 0x7C00, guestCode.data(), guestCode.size());
                m.ram[0x7C00 + guestCode.size()] = 0xF4;
                c.JitWritten(0x7C00, 16);

                c.Reset();

                for (int sg = 0; sg < 6; sg++)
                {
                    c.LoadSegReal(sg, 0);
                }

                for (int i = 0; i < 8; i++)
                {
                    c.g[i] = s.r[i];
                }

                c.eip = 0x7C00;
                c.eflags = s.flags;
                c.halted = false;

                c.jitEnabled = mode == 1;

                if (mode == 0)
                {
                    c.Step();
                }
                else
                {
                    c.Run(1);
                }

                bool regsOk = true;

                for (int i = 0; i < 8; i++)
                {
                    regsOk = regsOk && (uint32_t)c.g[i] == expected.r[i];
                }

                bool flagsOk = ((c.eflags ^ expected.flags) & defined) == 0;
                bool eipOk = c.eip == 0x7C00 + guestCode.size();

                tested++;

                if (!(regsOk && flagsOk && eipOk))
                {
                    failures++;

                    if (reported++ < 3)
                    {
                        std::printf("[FAIL] %s (%s):", cs.name.c_str(), mode ? "jit" : "interpreter");

                        for (uint8_t b : guestCode)
                        {
                            std::printf(" %02X", b);
                        }

                        std::printf("\n  in : ");

                        for (int i = 0; i < 8; i++)
                        {
                            std::printf("%08X ", s.r[i]);
                        }

                        std::printf("fl=%03X\n  cpu: ", s.flags & Arith);

                        for (int i = 0; i < 8; i++)
                        {
                            std::printf("%08X ", expected.r[i]);
                        }

                        std::printf("fl=%03X\n  emu: ", expected.flags & defined);

                        for (int i = 0; i < 8; i++)
                        {
                            std::printf("%08X ", (uint32_t)c.g[i]);
                        }

                        std::printf("fl=%03X eip=%X\n", c.eflags & defined, c.eip);
                    }
                }
            }
        }
    }

    std::printf("CPU fuzz: %d runs, %d mismatches\n", tested, failures);

    return failures == 0 ? 0 : 1;
}
