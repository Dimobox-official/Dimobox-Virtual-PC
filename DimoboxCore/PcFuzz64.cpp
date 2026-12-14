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


// Сверка 64-битного режима (long mode) с настоящим процессором компьютера (--test-fuzz64).
//
// Регистровые формы с префиксом REX (R8..R15, 64-битные операнды, обнуление старших 32 бит при 32-битной записи,
// SPL/BPL/SIL/DIL) и команды, которые есть только в x86-64. Каждая выполняется со случайными регистрами и флагами
// на процессоре хоста и в интерпретаторе эмулятора (CS — 64-битный сегмент, страничная адресация PAE).
// RSP не трогается: он нужен хосту.

namespace
{
    const uint32_t CF = 0x001, PF = 0x004, AF = 0x010, ZF = 0x040, SF = 0x080, OF = 0x800;
    const uint32_t Arith = CF | PF | AF | ZF | SF | OF;

    struct State
    {
        uint64_t r[16];
        uint64_t flags;
    };

    // машинный код хоста: регистры берутся и кладутся обратно RIP-относительно из области данных после кода
    class HostRunner
    {

    public:

        // по одним и тем же адресам у хоста и гостя: буфер данных 10000000h, код 10001000h, State 10002000h
        static const uintptr_t Base = 0x10000000;

        HostRunner()
        {
            buffer = (uint8_t*)VirtualAlloc((void*)Base, 0x3000, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
            code = buffer ? buffer + 0x1000 : nullptr;
        }

        ~HostRunner()
        {
            if (buffer) VirtualFree(buffer, 0, MEM_RELEASE);
        }

        bool Ok() const { return buffer != nullptr; }

        uint8_t* buffer = nullptr;

        // смещение инструкции от начала кода (после пролога)
        size_t at = 0;

        void Run(const std::vector<uint8_t>& instruction, State& s)
        {
            const size_t dataAt = 4096;     // State лежит здесь (страница данных)
            std::vector<uint8_t> b;

            // сохранить регистры хоста, которые нельзя портить (RBX, RBP, RDI, RSI, R12..R15) — на стек
            b.insert(b.end(), { 0x53, 0x55, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57 });

            auto ripRel = [&](std::initializer_list<uint8_t> op, int field)
            {
                b.insert(b.end(), op);
                int32_t disp = (int32_t)(dataAt + field - (b.size() + 4));
                for (int i = 0; i < 4; i++) b.push_back((uint8_t)(disp >> (8 * i)));
            };

            // флаги: push qword [rip+flags]; popfq
            ripRel({ 0xFF, 0x35 }, 128);
            b.push_back(0x9D);

            // mov reg, [rip + i*8] для всех, кроме RSP
            for (int i = 0; i < 16; i++)
            {
                if (i == 4) continue;
                uint8_t rex = (uint8_t)(0x48 | (i >= 8 ? 0x04 : 0));
                ripRel({ rex, 0x8B, (uint8_t)(0x05 | ((i & 7) << 3)) }, i * 8);
            }

            at = b.size();
            b.insert(b.end(), instruction.begin(), instruction.end());

            // mov [rip + i*8], reg
            for (int i = 0; i < 16; i++)
            {
                if (i == 4) continue;
                uint8_t rex = (uint8_t)(0x48 | (i >= 8 ? 0x04 : 0));
                ripRel({ rex, 0x89, (uint8_t)(0x05 | ((i & 7) << 3)) }, i * 8);
            }

            // pushfq; pop qword [rip+flags]; cld
            b.push_back(0x9C);
            ripRel({ 0x8F, 0x05 }, 128);
            b.push_back(0xFC);

            b.insert(b.end(), { 0x41, 0x5F, 0x41, 0x5E, 0x41, 0x5D, 0x41, 0x5C, 0x5F, 0x5E, 0x5D, 0x5B, 0xC3 });

            std::memcpy(code, b.data(), b.size());
            std::memcpy(code + dataAt, &s, sizeof(s));
            FlushInstructionCache(GetCurrentProcess(), code, b.size());

            reinterpret_cast<void(*)()>(code)();

            std::memcpy(&s, code + dataAt, sizeof(s));
        }


    private:

        uint8_t* code = nullptr;
    };


    // длина пролога HostRunner::Run (инструкция начинается с этого смещения в коде)
    size_t PrologueLength()
    {
        // 12 байт сохранения + push [rip] (6) + popfq (1) + 15 загрузок по 7 байт
        return 12 + 6 + 1 + 15 * 7;
    }


    struct Case
    {
        std::string name;
        std::vector<uint8_t> body;      // опкод (+ ModRM-заготовка + непосредственное), без префиксов
        int size;                       // 8, 16, 32, 64
        int modrmAt;                    // позиция ModRM в body, -1 — нет
        bool regIsOp;                   // поле reg ModRM — часть опкода
        uint32_t defined;
        int kind;                       // 0 — обычная, 1 — деление, 2 — сдвиг, 3 — BSF/BSR, 4 — SHLD/SHRD, 5 — регистр в опкоде
        int countAt;                    // позиция непосредственного счёта (сдвиги), -1 — CL / 1
        bool countOne;
        int prefix = 0;                 // F3 / F2 перед REX (POPCNT, LZCNT, TZCNT)
    };


    std::vector<Case> MakeCases()
    {
        std::vector<Case> cases;
        static const char* const alu[8] = { "add", "or", "adc", "sbb", "and", "sub", "xor", "cmp" };
        static const char* const sh[8] = { "rol", "ror", "rcl", "rcr", "shl", "shr", "sal", "sar" };

        for (int size : { 8, 16, 32, 64 })
        {
            uint8_t w = size == 8 ? 0 : 1;
            std::string sz = std::to_string(size);

            for (int op = 0; op < 8; op++)
            {
                uint32_t def = (op == 1 || op == 4 || op == 6) ? (Arith & ~AF) : Arith;

                cases.push_back({ std::string(alu[op]) + sz + " rm,r", { (uint8_t)(op * 8 + w), 0 }, size, 1, false, def, 0, -1, false });
                cases.push_back({ std::string(alu[op]) + sz + " r,rm", { (uint8_t)(op * 8 + 2 + w), 0 }, size, 1, false, def, 0, -1, false });

                if (size == 8)
                    cases.push_back({ std::string(alu[op]) + "8 imm", { 0x80, (uint8_t)(op << 3), 0x5A }, 8, 1, true, def, 0, -1, false });
                else
                {
                    cases.push_back({ std::string(alu[op]) + sz + " imm8", { 0x83, (uint8_t)(op << 3), 0xF3 }, size, 1, true, def, 0, -1, false });
                    if (size != 16)
                        cases.push_back({ std::string(alu[op]) + sz + " imm32", { 0x81, (uint8_t)(op << 3), 0x78, 0x56, 0x34, 0x92 }, size, 1, true, def, 0, -1, false });
                }
            }

            cases.push_back({ "test" + sz, { (uint8_t)(0x84 + w), 0 }, size, 1, false, Arith & ~AF, 0, -1, false });
            cases.push_back({ "xchg" + sz, { (uint8_t)(0x86 + w), 0 }, size, 1, false, 0, 0, -1, false });
            cases.push_back({ "mov" + sz + " rm,r", { (uint8_t)(0x88 + w), 0 }, size, 1, false, 0, 0, -1, false });
            cases.push_back({ "mov" + sz + " r,rm", { (uint8_t)(0x8A + w), 0 }, size, 1, false, 0, 0, -1, false });
            cases.push_back({ "not" + sz, { (uint8_t)(0xF6 + w), 0x10 }, size, 1, true, 0, 0, -1, false });
            cases.push_back({ "neg" + sz, { (uint8_t)(0xF6 + w), 0x18 }, size, 1, true, Arith, 0, -1, false });
            cases.push_back({ "mul" + sz, { (uint8_t)(0xF6 + w), 0x20 }, size, 1, true, CF | OF, 0, -1, false });
            cases.push_back({ "imul" + sz, { (uint8_t)(0xF6 + w), 0x28 }, size, 1, true, CF | OF, 0, -1, false });
            cases.push_back({ "div" + sz, { (uint8_t)(0xF6 + w), 0x30 }, size, 1, true, 0, 1, -1, false });
            cases.push_back({ "idiv" + sz, { (uint8_t)(0xF6 + w), 0x38 }, size, 1, true, 0, 1, -1, false });
            cases.push_back({ "inc" + sz, { (uint8_t)(0xFE + w), 0x00 }, size, 1, true, Arith & ~CF, 0, -1, false });
            cases.push_back({ "dec" + sz, { (uint8_t)(0xFE + w), 0x08 }, size, 1, true, Arith & ~CF, 0, -1, false });

            for (int op = 0; op < 8; op++)
            {
                if (op == 6) continue;
                uint32_t def = op < 4 ? (CF | OF) : (Arith & ~AF);
                cases.push_back({ std::string(sh[op]) + sz + " 1", { (uint8_t)(0xD0 + w), (uint8_t)(op << 3) }, size, 1, true, def, 2, -1, true });
                cases.push_back({ std::string(sh[op]) + sz + " cl", { (uint8_t)(0xD2 + w), (uint8_t)(op << 3) }, size, 1, true, def, 2, -1, false });
                cases.push_back({ std::string(sh[op]) + sz + " imm", { (uint8_t)(0xC0 + w), (uint8_t)(op << 3), 0 }, size, 1, true, def, 2, 2, false });
            }

            if (size == 8)
            {
                for (int cc = 0; cc < 16; cc++)
                    cases.push_back({ "set" + std::to_string(cc), { 0x0F, (uint8_t)(0x90 + cc), 0 }, 8, 2, false, 0, 0, -1, false });
            }
            else
            {
                for (int cc = 0; cc < 16; cc++)
                    cases.push_back({ "cmov" + std::to_string(cc) + "_" + sz, { 0x0F, (uint8_t)(0x40 + cc), 0 }, size, 2, false, 0, 0, -1, false });

                cases.push_back({ "imul" + sz + " r,rm", { 0x0F, 0xAF, 0 }, size, 2, false, CF | OF, 0, -1, false });
                cases.push_back({ "imul" + sz + " r,rm,i8", { 0x6B, 0, 0x85 }, size, 1, false, CF | OF, 0, -1, false });
                cases.push_back({ "bt" + sz, { 0x0F, 0xA3, 0 }, size, 2, false, CF, 0, -1, false });
                cases.push_back({ "bts" + sz, { 0x0F, 0xAB, 0 }, size, 2, false, CF, 0, -1, false });
                cases.push_back({ "btr" + sz, { 0x0F, 0xB3, 0 }, size, 2, false, CF, 0, -1, false });
                cases.push_back({ "btc" + sz, { 0x0F, 0xBB, 0 }, size, 2, false, CF, 0, -1, false });
                cases.push_back({ "bt" + sz + " imm", { 0x0F, 0xBA, 0x20, 0x2B }, size, 2, true, CF, 0, -1, false });
                cases.push_back({ "bts" + sz + " imm", { 0x0F, 0xBA, 0x28, 0x3D }, size, 2, true, CF, 0, -1, false });
                cases.push_back({ "btc" + sz + " imm", { 0x0F, 0xBA, 0x38, 0x13 }, size, 2, true, CF, 0, -1, false });
                cases.push_back({ "bsf" + sz, { 0x0F, 0xBC, 0 }, size, 2, false, ZF, 3, -1, false });
                cases.push_back({ "bsr" + sz, { 0x0F, 0xBD, 0 }, size, 2, false, ZF, 3, -1, false });
                cases.push_back({ "shld" + sz + " imm", { 0x0F, 0xA4, 0, 0 }, size, 2, false, Arith & ~AF, 4, 3, false });
                cases.push_back({ "shrd" + sz + " imm", { 0x0F, 0xAC, 0, 0 }, size, 2, false, Arith & ~AF, 4, 3, false });
                cases.push_back({ "shld" + sz + " cl", { 0x0F, 0xA5, 0 }, size, 2, false, Arith & ~AF, 4, -1, false });
                cases.push_back({ "shrd" + sz + " cl", { 0x0F, 0xAD, 0 }, size, 2, false, Arith & ~AF, 4, -1, false });
                cases.push_back({ "movzx8_" + sz, { 0x0F, 0xB6, 0 }, size, 2, false, 0, 0, -1, false });
                cases.push_back({ "movsx8_" + sz, { 0x0F, 0xBE, 0 }, size, 2, false, 0, 0, -1, false });
                cases.push_back({ "movzx16_" + sz, { 0x0F, 0xB7, 0 }, size, 2, false, 0, 0, -1, false });
                cases.push_back({ "movsx16_" + sz, { 0x0F, 0xBF, 0 }, size, 2, false, 0, 0, -1, false });
                cases.push_back({ "cbw/cwde/cdqe" + sz, { 0x98 }, size, -1, false, 0, 0, -1, false });
                cases.push_back({ "cwd/cdq/cqo" + sz, { 0x99 }, size, -1, false, 0, 0, -1, false });
                cases.push_back({ "popcnt" + sz, { 0x0F, 0xB8, 0 }, size, 2, false, Arith, 0, -1, false, 0xF3 });
                // TZCNT/LZCNT процессор не объявляет (CPUID) — у него это BSF/BSR, как у старых процессоров
                cases.push_back({ "mov" + sz + " r,imm", { 0xB8 }, size, -1, false, 0, 5, -1, false });
            }

            if (size >= 32)
            {
                cases.push_back({ "bswap" + sz, { 0x0F, 0xC8 }, size, -1, false, 0, 5, -1, false });
            }

            cases.push_back({ "cmpxchg" + sz, { 0x0F, (uint8_t)(0xB0 + w), 0 }, size, 2, false, Arith, 0, -1, false });
            cases.push_back({ "xadd" + sz, { 0x0F, (uint8_t)(0xC0 + w), 0 }, size, 2, false, Arith, 0, -1, false });
        }

        cases.push_back({ "movsxd", { 0x63, 0 }, 64, 1, false, 0, 0, -1, false });
        cases.push_back({ "movsxd32", { 0x63, 0 }, 32, 1, false, 0, 0, -1, false });
        cases.push_back({ "lea64", { 0x8D, 0x84, 0, 0x40, 0x12, 0x00, 0x00 }, 64, -2, false, 0, 6, -1, false });
        cases.push_back({ "lea32", { 0x8D, 0x84, 0, 0x40, 0x12, 0x00, 0x00 }, 32, -2, false, 0, 6, -1, false });
        cases.push_back({ "sahf", { 0x9E }, 8, -1, false, CF | PF | AF | ZF | SF, 0, -1, false });
        cases.push_back({ "lahf", { 0x9F }, 8, -1, false, 0, 0, -1, false });
        cases.push_back({ "cmc", { 0xF5 }, 8, -1, false, Arith, 0, -1, false });

        return cases;
    }


    uint64_t Mask(int size) { return size == 64 ? ~0ull : ((1ull << size) - 1); }


    // 8-битный регистр по номеру: с REX — SPL/BPL/SIL/DIL, без — AH..BH
    uint64_t Reg8(const State& s, int n, bool rex) { return (!rex && n >= 4 && n < 8) ? ((s.r[n - 4] >> 8) & 0xFF) : (s.r[n] & 0xFF); }


    // деление без #DE
    bool DivisionOk(const Case& c, const State& s, int rm, bool rex)
    {
        bool isSigned = c.name.rfind("idiv", 0) == 0;
        int size = c.size;
        uint64_t divisor = size == 8 ? Reg8(s, rm, rex) : (s.r[rm] & Mask(size));

        if (divisor == 0) return false;

        if (size == 64)
        {
            if (!isSigned) return s.r[2] < divisor;

            // знаковое 128/64: только если RDX — знаковое расширение RAX
            int64_t a = (int64_t)s.r[0];
            if (s.r[2] != (a < 0 ? ~0ull : 0)) return false;
            return !(a == INT64_MIN && (int64_t)divisor == -1);
        }

        if (!isSigned)
        {
            uint64_t dividend = size == 8 ? (s.r[0] & 0xFFFF) :
                (size == 16 ? (((s.r[2] & 0xFFFF) << 16) | (s.r[0] & 0xFFFF)) : (((s.r[2] & 0xFFFFFFFF) << 32) | (s.r[0] & 0xFFFFFFFF)));
            return dividend / divisor <= Mask(size);
        }

        int64_t d, v;

        if (size == 8) { d = (int8_t)divisor; v = (int16_t)(s.r[0] & 0xFFFF); }
        else if (size == 16) { d = (int16_t)divisor; v = (int32_t)(((s.r[2] & 0xFFFF) << 16) | (s.r[0] & 0xFFFF)); }
        else
        {
            d = (int32_t)divisor;
            v = (int64_t)(((s.r[2] & 0xFFFFFFFF) << 32) | (s.r[0] & 0xFFFFFFFF));
            if (v == INT64_MIN && d == -1) return false;
        }

        int64_t q = v / d;
        int64_t lim = size == 8 ? 0x7F : (size == 16 ? 0x7FFF : 0x7FFFFFFF);
        return q <= lim && q >= -lim - 1;
    }
}


int RunCpuFuzz64()
{
    // сверка идёт с процессором хоста в 64-битном коде — на 32-битной сборке не выполняется
    if (sizeof(void*) != 8)
    {
        std::printf("CPU fuzz: skipped (32-bit host)\n");
        return 0;
    }

    PcConfig cfg;

    cfg.ramMb = 512;
    cfg.postDelayMs = 0;
    cfg.cpu64 = true;
    cfg.hwAccel = false;

    auto machine = std::make_unique<PcMachine>(cfg);
    PcMachine& m = *machine;

    m.PowerOn();

    PcCpu& c = m.cpu;
    HostRunner host;
    std::mt19937_64 rng(4242);

    // таблицы страниц: первые 1 ГБ один к одному страницами по 2 МБ
    auto put64 = [&](uint32_t a, uint64_t v) { std::memcpy(m.ram + a, &v, 8); };

    std::memset(m.ram + 0x1000, 0, 0x3000);
    put64(0x1000, 0x2000 | 3);
    put64(0x2000, 0x3000 | 3);

    for (int i = 0; i < 512; i++)
    {
        put64(0x3000 + i * 8, ((uint64_t)i << 21) | 0x83);
    }

    if (!host.Ok())
    {
        std::printf("CPU fuzz 64: cannot reserve 10000000h\n");
        return 1;
    }

    const uint64_t codeAt = HostRunner::Base + 0x1000 + PrologueLength();

    // одна инструкция в эмуляторе: тот же адрес кода, тот же буфер данных
    auto guest = [&](const std::vector<uint8_t>& code, const State& s, const uint8_t* bufferIn)
    {
        std::memcpy(m.ram + HostRunner::Base, bufferIn, 0x1000);
        std::memcpy(m.ram + codeAt, code.data(), code.size());
        m.ram[codeAt + code.size()] = 0xF4;

        c.Reset();
        c.cr4 |= PcCpu::Cr4PAE | 0x600;      // + OSFXSR, OSXMMEXCPT: SSE разрешены
        c.cr3 = 0x1000;
        c.efer = PcCpu::EferLme | PcCpu::EferLma;
        c.cr0 |= PcCpu::Cr0PE | PcCpu::Cr0PG;
        c.seg[PcCpu::CS].code64 = true;
        c.seg[PcCpu::CS].big = false;
        c.seg[PcCpu::CS].base = 0;
        c.FlushTlb();

        for (int i = 0; i < 16; i++) c.g[i] = s.r[i];

        c.g[4] = 0x6000;
        c.SetRip(codeAt);
        c.eflags = (uint32_t)s.flags;
        c.halted = false;
        c.jitEnabled = false;

        c.Step();
    };

    static const uint64_t special[] = { 0, 1, 2, 0x7F, 0x80, 0xFF, 0x100, 0x7FFF, 0x8000, 0xFFFF, 0x10000, 0x7FFFFFFF,
        0x80000000, 0xFFFFFFFF, 0x100000000ull, 0x7FFFFFFFFFFFFFFFull, 0x8000000000000000ull, 0xFFFFFFFFFFFFFFFFull,
        0xFFFFFFFF00000000ull, 0x123456789ABCDEF0ull, 0x00000000FFFF0000ull };

    auto randomValue = [&]() -> uint64_t
    {
        switch (rng() % 6)
        {
        case 0: return special[rng() % (sizeof(special) / sizeof(special[0]))];
        case 1: return rng() & 0xFF;
        case 2: return rng() & 0xFFFFFFFF;
        case 3: return (uint64_t)(int64_t)(int32_t)rng();
        default: return rng();
        }
    };

    std::vector<Case> cases = MakeCases();
    int failures = 0, tested = 0;

    for (const Case& cs : cases)
    {
        int reported = 0;

        for (int iter = 0; iter < 300; iter++)
        {
            State s = {};

            for (int i = 0; i < 16; i++) s.r[i] = randomValue();

            s.r[4] = 0;
            s.flags = (rng() & Arith) | 2;

            // REX: W для 64 бит; R, B, X — случайно (расширенные регистры); для 8 бит без REX — AH..BH
            bool useRex = cs.size == 64 || (rng() % 3) != 0;
            uint8_t rexR = (uint8_t)(rng() & 1), rexB = (uint8_t)(rng() & 1), rexX = (uint8_t)(rng() & 1);
            if (cs.regIsOp) rexR = 0;
            if (cs.kind == 6) rexR = rexB = rexX = 0;

            std::vector<uint8_t> body = cs.body;
            int rm = 0, reg = 0;

            if (cs.kind == 5)
            {
                // регистр в младших 3 битах опкода (MOV r,imm; BSWAP)
                int r3;
                do { r3 = (int)(rng() % 8); } while (r3 == 4 && !rexB);
                body.back() = (uint8_t)(body.back() + r3);
                rm = r3 | (rexB << 3);
                useRex = useRex || rexB;
                if (r3 == 4 && rexB == 0) continue;

                if (cs.body[0] == 0xB8)
                {
                    int imm = cs.size == 64 ? 8 : cs.size / 8;
                    for (int i = 0; i < imm; i++) body.push_back((uint8_t)rng());
                }
            }

            if (cs.modrmAt >= 0)
            {
                bool okPair;

                do
                {
                    rm = (int)(rng() % 8) | (rexB << 3);
                    reg = cs.regIsOp ? ((body[cs.modrmAt] >> 3) & 7) : ((int)(rng() % 8) | (rexR << 3));
                    okPair = rm != 4 && (cs.regIsOp || reg != 4);

                    // 8-битные операнды без REX: 4..7 — AH..BH (это RSP-независимо, можно)
                    if (cs.size == 8 && !(useRex || rexR || rexB) && cs.modrmAt == 1)
                    {
                        okPair = true;
                    }

                    // MOVZX/MOVSX 8 и SETcc без REX: источник AH..BH, но приёмник — полный регистр
                    if (cs.size != 8 && !(useRex || rexR || rexB) && cs.modrmAt == 2 && (body[0] == 0x0F && (body[1] == 0xB6 || body[1] == 0xBE)))
                    {
                        okPair = reg != 4;
                    }
                } while (!okPair);

                if (!cs.regIsOp)
                {
                    body[cs.modrmAt] = (uint8_t)(0xC0 | ((reg & 7) << 3) | (rm & 7));
                }
                else
                {
                    body[cs.modrmAt] = (uint8_t)(0xC0 | (body[cs.modrmAt] & 0x38) | (rm & 7));
                }
            }
            else if (cs.kind == 6)
            {
                // LEA r, [base + index*2 + disp32]
                int base, index;
                do { base = (int)(rng() % 8); index = (int)(rng() % 8); reg = (int)(rng() % 8); } while (base == 4 || base == 5 || index == 4 || reg == 4);
                body[1] = (uint8_t)(0x84 | (reg << 3));
                body[2] = (uint8_t)((1 << 6) | (index << 3) | base);
                rexR = rexB = rexX = 0;
            }

            if (cs.kind == 2 && cs.countAt >= 0) body[cs.countAt] = (uint8_t)(rng() % 80);

            if (cs.kind == 4)
            {
                uint32_t count = (uint32_t)(rng() % cs.size);
                if (cs.countAt >= 0) body[cs.countAt] = (uint8_t)count;
                else s.r[1] = (s.r[1] & ~0xFFull) | count;
            }

            bool rexPresent = useRex || rexR || rexB;

            if (cs.kind == 1 && !DivisionOk(cs, s, rm, rexPresent)) continue;

            uint64_t srcVal = cs.size == 8 ? Reg8(s, rm, rexPresent) : (s.r[rm] & Mask(cs.size));
            if (cs.kind == 3 && srcVal == 0) continue;

            uint32_t defined = cs.defined;

            if (cs.kind == 2 || cs.kind == 4)
            {
                uint32_t count = cs.countOne ? 1 : (cs.countAt >= 0 ? body[cs.countAt] : (uint32_t)(s.r[1] & 0xFF));
                count &= cs.size == 64 ? 0x3F : 0x1F;

                if (count != 1) defined &= ~OF;

                bool plainShift = cs.kind == 2 && ((body[cs.modrmAt] >> 3) & 7) >= 4;
                if (plainShift && count >= (uint32_t)cs.size) defined &= ~CF;

                // RCL/RCR/ROL/ROR 8/16 со счётом больше размера: флаги по правилам маски — не сверяем
                if (cs.kind == 2 && cs.size < 32 && ((body[cs.modrmAt] >> 3) & 7) < 4 && count >= (uint32_t)cs.size) defined = 0;
            }

            std::vector<uint8_t> code;

            if (cs.prefix) code.push_back((uint8_t)cs.prefix);
            if (cs.size == 16) code.insert(code.begin(), 0x66);

            if (rexPresent)
            {
                code.push_back((uint8_t)(0x40 | (cs.size == 64 ? 8 : 0) | (rexR << 2) | (rexX << 1) | rexB));
            }

            code.insert(code.end(), body.begin(), body.end());

            State expected = s;
            uint8_t bufferIn[0x1000];
            std::memcpy(bufferIn, host.buffer, sizeof(bufferIn));
            host.Run(code, expected);

            // эмулятор: 64-битный режим
            guest(code, s, bufferIn);

            bool regsOk = true;

            for (int i = 0; i < 16; i++)
            {
                if (i != 4) regsOk = regsOk && c.g[i] == expected.r[i];
            }

            bool flagsOk = ((c.eflags ^ (uint32_t)expected.flags) & defined) == 0;
            bool ripOk = c.Rip() == codeAt + code.size();

            tested++;

            if (!(regsOk && flagsOk && ripOk))
            {
                failures++;

                if (reported++ < 2)
                {
                    std::printf("[FAIL] %s:", cs.name.c_str());
                    for (uint8_t b : code) std::printf(" %02X", b);
                    std::printf("  (exception %d, rip %llX)\n", c.lastException, (unsigned long long)c.Rip());

                    for (int i = 0; i < 16; i++)
                    {
                        if (i == 4) continue;
                        if (c.g[i] != expected.r[i] || s.r[i] != expected.r[i])
                            std::printf("  r%-2d in %016llX cpu %016llX emu %016llX%s\n", i, (unsigned long long)s.r[i],
                                (unsigned long long)expected.r[i], (unsigned long long)c.g[i], c.g[i] != expected.r[i] ? "  <--" : "");
                    }

                    std::printf("  flags in %03X cpu %03X emu %03X (defined %03X)\n", (unsigned)(s.flags & Arith),
                        (unsigned)(expected.flags & defined), c.eflags & defined, defined);
                }
            }
        }
    }

    // ---- операнды в памяти: [база], [база+disp8], [база+disp32], [база+индекс*масштаб+disp8], [RIP+disp32]; префикс 67h ----
    int memTested = 0, memFailures = 0;

    for (const Case& cs : cases)
    {
        if (cs.modrmAt < 0 || cs.kind == 1 || cs.kind == 5 || cs.kind == 6)
        {
            continue;
        }

        bool bitReg = cs.body[0] == 0x0F && (cs.body[1] == 0xA3 || cs.body[1] == 0xAB || cs.body[1] == 0xB3 || cs.body[1] == 0xBB);
        int reported = 0;

        for (int iter = 0; iter < 200; iter++)
        {
            State s = {};

            for (int i = 0; i < 16; i++) s.r[i] = randomValue();

            s.r[4] = 0;
            s.flags = (rng() & Arith) | 2;

            for (int i = 0; i < 0x1000; i++) host.buffer[i] = (uint8_t)rng();

            uint8_t rexR = cs.regIsOp ? 0 : (uint8_t)(rng() & 1), rexX = (uint8_t)(rng() & 1), rexB = (uint8_t)(rng() & 1);
            int reg = cs.regIsOp ? ((cs.body[cs.modrmAt] >> 3) & 7) : ((int)(rng() % 8) | (rexR << 3));
            int form = (int)(rng() % 5);
            bool addr32 = form != 4 && (rng() % 4) == 0;

            if (!cs.regIsOp && reg == 4)
            {
                continue;
            }

            int base, index = -1, scale = 0;

            do { base = (int)(rng() % 8) | (rexB << 3); } while ((base & 7) == 4 || (base & 7) == 5 || (bitReg && base == reg));

            if (form == 3)
            {
                do { index = (int)(rng() % 8) | (rexX << 3); } while (index == 4 || index == base || (bitReg && index == reg));
                scale = (int)(rng() % 4);
            }

            uint64_t off = rng() % 1500;

            if (form != 4)
            {
                s.r[base] = HostRunner::Base + off;
                if (addr32) s.r[base] |= rng() << 32;      // старшие биты адреса при 67h не участвуют
            }

            if (index >= 0)
            {
                s.r[index] = (rng() % 64) | (addr32 ? (rng() << 32) : 0);
            }

            if (bitReg)
            {
                s.r[reg] = rng() % 512;
            }

            std::vector<uint8_t> body = cs.body;

            if (cs.kind == 2 && cs.countAt >= 0) body[cs.countAt] = (uint8_t)(rng() % 80);

            if (cs.kind == 4)
            {
                uint32_t count = (uint32_t)(rng() % cs.size);
                if (cs.countAt >= 0) body[cs.countAt] = (uint8_t)count;
                else if (base != 1 && index != 1) s.r[1] = (s.r[1] & ~0xFFull) | count;
                else continue;
            }

            int mod = form == 0 || form == 4 ? 0 : (form == 2 ? 2 : 1);
            int rmField = form == 4 ? 5 : (form == 3 ? 4 : (base & 7));
            std::vector<uint8_t> addr;

            addr.push_back((uint8_t)((mod << 6) | ((cs.regIsOp ? (body[cs.modrmAt] >> 3) : reg) & 7) << 3 | rmField));

            if (form == 3) addr.push_back((uint8_t)((scale << 6) | ((index & 7) << 3) | (base & 7)));
            if (mod == 1) addr.push_back((uint8_t)(rng() % 128));
            if (mod == 2) { uint32_t d = (uint32_t)(rng() % 256); for (int i = 0; i < 4; i++) addr.push_back((uint8_t)(d >> (8 * i))); }

            size_t ripDispAt = 0;

            if (form == 4) { ripDispAt = addr.size(); for (int i = 0; i < 4; i++) addr.push_back(0); }

            // ModRM из тела заменяется адресной частью; непосредственное остаётся после
            size_t modrmPos = (size_t)cs.modrmAt;
            body.erase(body.begin() + (long)modrmPos);
            body.insert(body.begin() + (long)modrmPos, addr.begin(), addr.end());

            bool rexPresent = cs.size == 64 || rexR || (form == 3 && (index & 8)) || ((form != 4) && (base & 8)) || (rng() % 3) == 0;
            std::vector<uint8_t> code;

            if (cs.size == 16) code.push_back(0x66);
            if (cs.prefix) code.push_back((uint8_t)cs.prefix);
            if (addr32) code.push_back(0x67);

            if (rexPresent)
            {
                code.push_back((uint8_t)(0x40 | (cs.size == 64 ? 8 : 0) | (rexR << 2) | ((form == 3 && (index & 8)) ? 2 : 0) |
                    ((form != 4 && (base & 8)) ? 1 : 0)));
            }

            size_t bodyAt = code.size();
            code.insert(code.end(), body.begin(), body.end());

            if (form == 4)
            {
                int64_t target = (int64_t)(HostRunner::Base + off);
                int32_t disp = (int32_t)(target - (int64_t)(codeAt + code.size()));
                for (int i = 0; i < 4; i++) code[bodyAt + modrmPos + ripDispAt + i] = (uint8_t)(disp >> (8 * i));
            }

            uint32_t defined = cs.defined;

            if (cs.kind == 2 || cs.kind == 4)
            {
                uint32_t count = cs.countOne ? 1 : (cs.countAt >= 0 ? body[cs.countAt + addr.size() - 1] : (uint32_t)(s.r[1] & 0xFF));
                count &= cs.size == 64 ? 0x3F : 0x1F;
                if (count != 1) defined &= ~OF;
                bool plainShift = cs.kind == 2 && ((cs.body[cs.modrmAt] >> 3) & 7) >= 4;
                if (plainShift && count >= (uint32_t)cs.size) defined &= ~CF;
                if (cs.kind == 2 && cs.size < 32 && ((cs.body[cs.modrmAt] >> 3) & 7) < 4 && count >= (uint32_t)cs.size) defined = 0;
            }

            if (cs.kind == 3) defined = 0;      // источник 0 — приёмник не определён: регистры сверяются только при ZF=0

            uint8_t bufferIn[0x1000];
            std::memcpy(bufferIn, host.buffer, sizeof(bufferIn));

            State expected = s;
            host.Run(code, expected);
            guest(code, s, bufferIn);

            bool regsOk = true;

            for (int i = 0; i < 16; i++)
            {
                if (i != 4 && !(cs.kind == 3 && (expected.flags & ZF))) regsOk = regsOk && c.g[i] == expected.r[i];
            }

            bool flagsOk = ((c.eflags ^ (uint32_t)expected.flags) & defined) == 0;
            bool ripOk = c.Rip() == codeAt + code.size();
            bool memOk = std::memcmp(m.ram + HostRunner::Base, host.buffer, 0x1000) == 0;

            memTested++;

            if (!(regsOk && flagsOk && ripOk && memOk))
            {
                memFailures++;

                if (reported++ < 2)
                {
                    std::printf("[FAIL mem] %s:", cs.name.c_str());
                    for (uint8_t b : code) std::printf(" %02X", b);
                    std::printf("  (exception %d, rip %+lld)%s\n", c.lastException, (long long)(c.Rip() - codeAt - code.size()), memOk ? "" : "  MEMORY DIFFERS");

                    for (int i = 0; i < 16; i++)
                    {
                        if (i == 4) continue;
                        if (c.g[i] != expected.r[i] || i == base || i == index)
                            std::printf("  r%-2d in %016llX cpu %016llX emu %016llX%s\n", i, (unsigned long long)s.r[i],
                                (unsigned long long)expected.r[i], (unsigned long long)c.g[i], c.g[i] != expected.r[i] ? "  <--" : "");
                    }

                    if (!memOk)
                    {
                        for (int i = 0; i < 0x1000; i++)
                        {
                            if (m.ram[HostRunner::Base + i] != host.buffer[i])
                            {
                                std::printf("  mem +%03X in %02X cpu %02X emu %02X\n", i, bufferIn[i], host.buffer[i], m.ram[HostRunner::Base + i]);
                                break;
                            }
                        }
                    }

                    std::printf("  flags in %03X cpu %03X emu %03X (defined %03X)\n", (unsigned)(s.flags & Arith),
                        (unsigned)(expected.flags & defined), c.eflags & defined, defined);
                }
            }
        }
    }

    // ---- обычные регистры <-> XMM (MOVD/MOVQ с REX.W, CVTSI2SD/CVTTSD2SI r64, PMOVMSKB, PEXTRW): пары команд ----
    int sseTested = 0, sseFailures = 0;

    for (int kind = 0; kind < 6; kind++)
    {
        int reported = 0;

        for (int iter = 0; iter < 400; iter++)
        {
            State s = {};

            for (int i = 0; i < 16; i++) s.r[i] = randomValue();

            s.r[4] = 0;
            s.flags = 2;

            int a, b;
            do { a = (int)(rng() % 16); b = (int)(rng() % 16); } while (a == 4 || b == 4);

            int x = (int)(rng() % 6);      // XMM0..5: у Windows x64 это изменяемые регистры
            bool w = (rng() & 1) != 0;
            auto rexFor = [&](bool wide, int xmmReg, int gpr) { return (uint8_t)(0x40 | (wide ? 8 : 0) | ((xmmReg & 8) ? 4 : 0) | ((gpr & 8) ? 1 : 0)); };
            auto rexRev = [&](bool wide, int gprReg, int xmmRm) { return (uint8_t)(0x40 | (wide ? 8 : 0) | ((gprReg & 8) ? 4 : 0) | ((xmmRm & 8) ? 1 : 0)); };

            std::vector<uint8_t> code;

            // первая: MOVD/MOVQ xmm_x, r_a
            code.insert(code.end(), { 0x66, rexFor(w || kind == 2, x, a), 0x0F, 0x6E, (uint8_t)(0xC0 | ((x & 7) << 3) | (a & 7)) });

            switch (kind)
            {
            case 0: case 1:     // MOVD/MOVQ r_b, xmm_x
                code.insert(code.end(), { 0x66, rexFor(kind == 1, x, b), 0x0F, 0x7E, (uint8_t)(0xC0 | ((x & 7) << 3) | (b & 7)) });
                break;
            case 2:             // CVTSI2SD xmm_x, r_a (64 или 32) ; CVTTSD2SI r_b, xmm_x
                code.clear();
                code.insert(code.end(), { 0xF2, rexRev(w, x, a), 0x0F, 0x2A, (uint8_t)(0xC0 | ((x & 7) << 3) | (a & 7)) });
                code.insert(code.end(), { 0xF2, rexRev(w, b, x), 0x0F, 0x2C, (uint8_t)(0xC0 | ((b & 7) << 3) | (x & 7)) });
                break;
            case 3:             // PMOVMSKB r_b, xmm_x
                code.insert(code.end(), { 0x66, rexRev(false, b, x), 0x0F, 0xD7, (uint8_t)(0xC0 | ((b & 7) << 3) | (x & 7)) });
                break;
            case 4:             // PEXTRW r_b, xmm_x, imm
                code.insert(code.end(), { 0x66, rexRev(false, b, x), 0x0F, 0xC5, (uint8_t)(0xC0 | ((b & 7) << 3) | (x & 7)), (uint8_t)(rng() & 7) });
                break;
            default:            // MOVQ mm? нет — CVTTSD2SI 32 в 64-битном регистре: обнуление старших бит
                code.clear();
                code.insert(code.end(), { 0xF2, rexRev(true, x, a), 0x0F, 0x2A, (uint8_t)(0xC0 | ((x & 7) << 3) | (a & 7)) });
                code.insert(code.end(), { 0xF2, rexRev(false, b, x), 0x0F, 0x2C, (uint8_t)(0xC0 | ((b & 7) << 3) | (x & 7)) });
                break;
            }

            uint8_t bufferIn[0x1000];
            std::memcpy(bufferIn, host.buffer, sizeof(bufferIn));

            State expected = s;
            host.Run(code, expected);
            guest(code, s, bufferIn);
            c.Step();

            bool regsOk = true;

            for (int i = 0; i < 16; i++)
            {
                if (i != 4) regsOk = regsOk && c.g[i] == expected.r[i];
            }

            sseTested++;

            if (!regsOk || c.Rip() != codeAt + code.size())
            {
                sseFailures++;

                if (reported++ < 3)
                {
                    std::printf("[FAIL sse] kind %d:", kind);
                    for (uint8_t v : code) std::printf(" %02X", v);
                    std::printf("  (exception %d)\n", c.lastException);

                    for (int i = 0; i < 16; i++)
                    {
                        if (i != 4 && c.g[i] != expected.r[i])
                            std::printf("  r%-2d in %016llX cpu %016llX emu %016llX\n", i, (unsigned long long)s.r[i],
                                (unsigned long long)expected.r[i], (unsigned long long)c.g[i]);
                    }
                }
            }
        }
    }

    std::printf("CPU fuzz 64 (gpr<->xmm): %d runs, %d mismatches\n", sseTested, sseFailures);
    failures += sseFailures;

    std::printf("CPU fuzz 64 (memory): %d runs, %d mismatches\n", memTested, memFailures);
    failures += memFailures;

    std::printf("CPU fuzz 64: %d runs, %d mismatches\n", tested, failures);
    return failures == 0 ? 0 : 1;
}
