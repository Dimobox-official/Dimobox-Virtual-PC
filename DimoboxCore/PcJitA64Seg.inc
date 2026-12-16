// JIT ARM64: 16-битный и сегментный код (защищённый режим с не плоскими сегментами; реальный режим и V86 —
// по DIMOBOX_JITSEG=2). Подключается из PcJitA64.inc.
//
// Главный потребитель — 16-битный загрузчик Windows (bootmgr: первые ~4 с загрузки Win10, ~130 млн команд, раньше
// только интерпретатором). Блок — команды одной страницы; база, предел и права сегментов данных читаются при
// выполнении (загрузка сегмента внутри блока ничего не ломает), режим кода и стека (16/32 бита) и база CS —
// часть ключа блока. Частые команды — нативно, остальные «безопасные» — интерпретатором прямо из блока (JitStep),
// переходы, прерывания и привилегированные — конец блока. Флаги — точно как интерпретатор (PcCpu::Alu, Shift).
//
// Регистры: W23..W28 — EAX ECX EDX EBX ESI EDI (кэш, как в 32-битном JIT), ESP/EBP — в PcCpu::g, EFLAGS — в памяти.
// Временные: W0, W1 — операнды; W2 — смещение, затем линейный адрес; X4 — указатель хоста; W5..W8 — флаги;
// W9..W12 — адрес и кэш страниц; W13 — новый SP; W14 — цель косвенного перехода.

uint8_t* PcCpu::JitCompileSeg(uint32_t startEip, uint32_t lin, const uint8_t* code, uint32_t sig)
{
    // страница, которую уже сбрасывали записью в код: самоизменяющийся код — интерпретатором
    if (jitDynImm)
    {
        return nullptr;
    }

    A64 a;
    a.w.reserve(8192);

    auto off = [&](const void* p) { return (int32_t)((const uint8_t*)p - (const uint8_t*)this); };

    a.gOff = off(&g[0]);
    a.regCache = a.gOff >= 0 && a.gOff + 8 * 7 < 16384 && (a.gOff & 3) == 0 && !NoRegCache();
    a.sharedEpi = !NoColdStubs();
    a.eflagsOff = off(&eflags);
    a.eipOff = off(&eip);
    a.faultEipOff = off(&jitFaultEip);
    a.readPagesOff = off(&readPages[0]);
    a.writePagesOff = off(&writePages[0]);
    a.cplOff = off(&cpl);
    a.budgetOff = off(&jitBudget);
    a.stopOff = off(&jitStop);
    a.lastSlotOff = off(&jitLastSlot);
    a.epochOff = off(&jitEpoch);
    a.fastOff = off(&jitFastTable);
    a.ripHighOff = off(&ripHigh);
    a.hostTableOff = a.readPagesOff;

    if (a.writePagesOff != a.readPagesOff + HostPages * 16)
    {
        return nullptr;
    }

    const void* step = (const void*)&PcCpu::JitStep;

    a.Prologue(Parity.v);

    const bool code16 = !(sig & SigCode32);
    const bool stack32 = (sig & SigStack32) != 0;
    const int stackBits = stack32 ? 32 : 16;

    uint32_t csBase = lin - startEip;
    uint32_t pageStart = lin & ~0xFFFu;
    uint32_t pos = lin & 0xFFF;
    uint32_t count = 0;
    bool ended = false;

    struct ColdStub
    {
        JVec<size_t> fails;
        uint32_t ip = 0, n = 0, total = 0;
        bool endsBlock = false;
        size_t resume = 0;
    };

    JVec<ColdStub> cold;

    // переход на известный адрес: в той же линейной странице — со сцеплением блоков, иначе через диспетчер
    auto exitTo = [&](uint32_t target, uint32_t n)
    {
        if (((csBase + target) & ~0xFFFu) == pageStart)
        {
            a.ChainExit(target, n);
        }
        else
        {
            a.ExitAt(target, n);
        }
    };

    // результат JitStep (W0): 0 — дальше, 2 — выйти на ip, 1 — сбой
    auto stepResult = [&](uint32_t ip, uint32_t n)
    {
        size_t done = a.Cbz(0);
        a.CmpImm(0, 2);
        size_t fault = a.BCond(NE);
        a.ExitAt(ip, n);
        a.Patch(fault);
        a.FaultExit(ip, n);
        a.Patch(done);
    };

    auto stopCheck = [&](uint32_t next, uint32_t n)
    {
        a.Field(2, 10, a.stopOff);
        size_t fine = a.Cbz(10);
        a.ExitAt(next, n);
        a.Patch(fine);
    };

    // 64-битные команды ARM, которых нет в A64
    auto subX = [&](int rd, int rn, int rm) { a.Reg3(0xCB000000u, rd, rn, rm); };
    auto ubfxX = [&](int rd, int rn, int lsb, int width) { a.I(0xD3400000u | ((uint32_t)lsb << 16) | ((uint32_t)(lsb + width - 1) << 10) | ((uint32_t)rn << 5) | (uint32_t)rd); };

    // хвост страницы: можно, если вся команда в ней (за страницей — ОЗУ, читать безопасно)
    size_t tailHost = (size_t)(code - m.ram) + (0x1000 - (lin & 0xFFF));
    bool tailReadable = code >= m.ram && tailHost + 16 <= m.ramSize;

    while (!ended && count < 64)
    {
        if (pos + 15 > 0x1000)
        {
            uint32_t length = 0;

            if (!tailReadable || !SafeLength(code + (pos - (lin & 0xFFF)), length, code16) || length == 0 || pos + length > 0x1000)
            {
                break;
            }
        }

        const uint8_t* start = code + (pos - (lin & 0xFFF));
        uint32_t ip = startEip + (pos - (lin & 0xFFF));
        uint32_t n = count;

        // 16-битный IP не должен переполниться внутри блока
        if (code16 && ip + 15 > 0xFFFF)
        {
            break;
        }

        // ---- префиксы ----
        bool op16 = code16;
        bool ad16 = code16;
        int segOverride = -1;
        bool plain = true;
        uint32_t k = 0;

        for (; k < 4; k++)
        {
            uint8_t b = start[k];

            if (b == 0x66) op16 = !code16;
            else if (b == 0x67) ad16 = !code16;
            else if (b == 0x26) segOverride = ES;
            else if (b == 0x2E) segOverride = CS;
            else if (b == 0x36) segOverride = SS;
            else if (b == 0x3E) segOverride = DS;
            else if (b == 0x64) segOverride = FS;
            else if (b == 0x65) segOverride = GS;
            else if (b == 0xF0 || b == 0xF2 || b == 0xF3) plain = false;     // LOCK, REP — интерпретатору
            else break;
        }

        const uint8_t* p = start + k;
        uint8_t op = p[0];
        const int os = op16 ? 16 : 32;
        const uint32_t iz = op16 ? 2 : 4;
        const uint32_t ipMask = op16 ? 0xFFFFu : 0xFFFFFFFFu;

        Operand o;
        int reg = 0;
        uint32_t len = 0;
        bool native = false;
        bool endsBlock = false;
        JVec<size_t> fail;
        size_t mark = a.Pos();

        auto imm = [&](const uint8_t* q, uint32_t bytes) -> uint32_t
        {
            if (bytes == 1) return q[0];
            if (bytes == 2) return (uint32_t)(q[0] | (q[1] << 8));

            uint32_t v;
            std::memcpy(&v, q, 4);
            return v;
        };

        auto segOf = [&](const Operand& x) { return segOverride >= 0 ? segOverride : x.seg; };

        // флаги этой команды никому не нужны: следующая команда того же блока перезаписывает все шесть, не читая
        // (ADD/SUB/AND/OR/XOR/CMP/TEST в любой форме). len должна быть уже известна
        auto flagsDead = [&]() -> bool
        {
            uint32_t at = pos + k + len;

            if (count + 1 >= 64 || at + 16 > 0x1000)
            {
                return false;
            }

            const uint8_t* q = start + k + len;
            uint32_t i = 0;

            while (i < 4 && (q[i] == 0x26 || q[i] == 0x2E || q[i] == 0x36 || q[i] == 0x3E || q[i] == 0x64 || q[i] == 0x65 ||
                q[i] == 0x66 || q[i] == 0x67))
            {
                i++;
            }

            uint8_t nop = q[i];

            if (nop < 0x40 && (nop & 7) < 6 && (nop >> 3) != 2 && (nop >> 3) != 3)
            {
                return true;
            }

            if (nop == 0x80 || nop == 0x81 || nop == 0x83)
            {
                int r = (q[i + 1] >> 3) & 7;
                return r != 2 && r != 3;
            }

            return nop == 0x84 || nop == 0x85 || nop == 0xA8 || nop == 0xA9;
        };

        // ---- адреса ----
        // смещение операнда -> W2 (16-битная адресация — по модулю 64 КБ)
        auto offset = [&](const Operand& x)
        {
            if (x.base < 0 && x.index < 0)
            {
                a.MovW(2, x.ad16 ? ((uint32_t)x.disp & 0xFFFFu) : (uint32_t)x.disp);
                return;
            }

            if (x.base >= 0) a.LoadReg(2, x.base, 32);
            else a.MovW(2, 0);

            if (x.index >= 0)
            {
                a.LoadReg(9, x.index, 32);
                a.Add(2, 2, 9, x.ad16 ? 0 : x.scale);
            }

            a.AddConst(2, 2, x.disp);

            if (x.ad16)
            {
                a.Ubfx(2, 2, 0, 16);
            }
        };

        // смещение в W2 -> линейный адрес в W2 с проверкой сегмента s (предел, права, нулевой селектор), иначе fail
        auto segment = [&](int s, int bytes, bool write)
        {
            a.Field(0, 9, off(&seg[s].hi));
            a.I(0x91000000u | ((uint32_t)(bytes - 1) << 10) | (2u << 5) | 10u);    // add x10, x2, #bytes - 1
            a.CmpX(10, 9);
            fail.push_back(a.BCond(HI));
            a.Field(0, 9, off(&seg[s].lo));
            a.Subs(31, 2, 9);
            fail.push_back(a.BCond(CC));
            a.Field(2, 9, off(write ? &seg[s].writable : &seg[s].readable));
            fail.push_back(a.Cbz(9));
            a.Field(2, 9, off(&seg[s].valid));
            fail.push_back(a.Cbz(9));
            a.Field(0, 9, off(&seg[s].base));
            a.Add(2, 2, 9);
        };

        // линейный адрес в W2 -> указатель хоста в X4 (кэш страниц readPages/writePages, как A64::Host, но и ниже 64 КБ)
        auto host = [&](bool write, int bytes)
        {
            a.Lsr(9, 2, 12);
            a.Ubfx(10, 9, 0, A64::HostPageBits());
            a.AddX(10, 22, 10, 4);
            if (write) a.HostWriteTable(10);
            a.AddImm(9, 9, 1);
            a.I(0xAA400000u | (21u << 16) | (32u << 10) | (9u << 5) | 9u);        // orr x9, x9, x21, lsr #32: кольцо 3
            a.I(0xB9400000u | (10u << 5) | 11u);                                  // ldr w11, [x10]
            a.Subs(31, 11, 9);
            fail.push_back(a.BCond(NE));
            a.Ubfx(12, 2, 0, 12);

            if (bytes > 1)
            {
                a.CmpImm(12, (uint32_t)(0x1000 - bytes));
                fail.push_back(a.BCond(HI));
            }

            a.I(0xF9400000u | (1u << 10) | (10u << 5) | 4u);                      // ldr x4, [x10, #8]
            a.AddX(4, 4, 12);
        };

        auto pointer = [&](const Operand& x, int s, int bytes, bool write)
        {
            offset(x);
            segment(s, bytes, write);
            host(write, bytes);
        };

        // r/m -> W0 (память: X4 — указатель; write — кэш записи для чтения-изменения-записи)
        auto loadE = [&](int bits, bool write)
        {
            if (o.isReg)
            {
                a.LoadReg(0, o.reg, bits);
                return;
            }

            pointer(o, segOf(o), bits / 8, write);
            a.LoadHost(0, bits);
        };

        auto storeE = [&](int bits)
        {
            if (o.isReg) a.StoreReg(o.reg, 0, bits);
            else a.StoreHost(0, bits);
        };

        // ---- стек ----
        // W1 (bits) -> [SS:SP - bits/8], затем SP
        auto push = [&](int bits)
        {
            a.LoadReg(2, ESP, 32);
            a.SubImm(2, 2, (uint32_t)(bits / 8));
            if (!stack32) a.Ubfx(2, 2, 0, 16);
            a.Mov(13, 2);
            segment(SS, bits / 8, true);
            host(true, bits / 8);
            a.StoreHost(1, bits);
            a.StoreReg(ESP, 13, stackBits);
        };

        // [SS:SP] -> W0 (bits); новый SP (+ extra) — в W13, записать после проверок (commitPop)
        auto pop = [&](int bits, uint32_t extra)
        {
            a.LoadReg(2, ESP, 32);
            if (!stack32) a.Ubfx(2, 2, 0, 16);
            a.AddConst(13, 2, (int32_t)((uint32_t)(bits / 8) + extra));
            segment(SS, bits / 8, false);
            host(false, bits / 8);
            a.LoadHost(0, bits);
        };

        auto commitPop = [&]() { a.StoreReg(ESP, 13, stackBits); };

        // цель перехода в пределах CS, иначе — интерпретатору (он выдаст #GP)
        auto checkTarget = [&](uint32_t target)
        {
            a.Field(0, 9, off(&seg[CS].hi));
            a.MovW(10, target);
            a.Subs(31, 10, 9);
            fail.push_back(a.BCond(HI));
        };

        auto checkTargetW0 = [&]()
        {
            a.Field(0, 9, off(&seg[CS].hi));
            a.Subs(31, 0, 9);
            fail.push_back(a.BCond(HI));
        };

        // ---- флаги (как PcCpu::Alu / SetSZP) ----
        // SF ZF PF по W0 (уже обрезан до bits) -> добавить в W5
        auto szp = [&](int bits)
        {
            a.Tst(0);
            a.Cset(6, EQ);
            a.Orr(5, 5, 6, 6);
            a.Ubfx(6, 0, bits - 1, 1);
            a.Orr(5, 5, 6, 7);
            a.Ubfx(6, 0, 0, 8);
            a.I(0x38606800u | (6u << 16) | (20u << 5) | 6u);                   // ldrb w6, [x20, x6]: чётность
            a.Orr(5, 5, 6, 2);
        };

        // W0 <aluOp> W1 -> W0 (обрезан до bits); флаги -> EFLAGS под маской mergeMask (live = false — не считать)
        auto arith = [&](int aluOp, int bits, uint32_t mergeMask, bool live)
        {
            if (bits < 32)
            {
                a.Ubfx(12, 0, 0, bits);
                a.Ubfx(1, 1, 0, bits);
            }
            else
            {
                a.Mov(12, 0);
            }

            bool logic = aluOp == 1 || aluOp == 4 || aluOp == 6;

            if (aluOp == 2 || aluOp == 3)
            {
                a.Field(0, 7, a.eflagsOff);
                a.Ubfx(7, 7, 0, 1);
            }

            switch (aluOp)
            {
            case 0: a.AddX(0, 12, 1); break;
            case 2: a.AddX(0, 12, 1); a.AddX(0, 0, 7); break;
            case 3: subX(0, 12, 1); subX(0, 0, 7); break;
            case 5: case 7: subX(0, 12, 1); break;
            case 1: a.Orr(0, 12, 1); break;
            case 4: a.And(0, 12, 1); break;
            default: a.Eor(0, 12, 1); break;
            }

            if (live)
            {
                if (logic)
                {
                    a.MovW(5, 0);
                }
                else
                {
                    ubfxX(5, 0, bits, 1);                                           // CF: перенос/заём за bits

                    if (aluOp == 0 || aluOp == 2) { a.Eor(6, 12, 0); a.Eor(7, 1, 0); }     // OF: (a ^ r) & (b ^ r)
                    else { a.Eor(6, 12, 1); a.Eor(7, 12, 0); }                              //     (a ^ b) & (a ^ r)

                    a.And(6, 6, 7);
                    a.Ubfx(6, 6, bits - 1, 1);
                    a.Orr(5, 5, 6, 11);
                    a.Eor(6, 12, 1);                                                // AF
                    a.Eor(6, 6, 0);
                    a.Ubfx(6, 6, 4, 1);
                    a.Orr(5, 5, 6, 4);
                }
            }

            if (bits < 32) a.Ubfx(0, 0, 0, bits);
            else a.Mov(0, 0);

            if (live)
            {
                szp(bits);

                // INC/DEC: CF посчитан, но не меняется (MergeFlags берёт W5 целиком)
                if (mergeMask != 0x8D5u)
                {
                    a.MovW(6, mergeMask);
                    a.And(5, 5, 6);
                }

                a.MergeFlags(mergeMask);
            }
        };

        // сдвиг на 1 (D0/D1): W0 — значение, результат — W0 (как PcCpu::Shift со счётом 1)
        auto shift1 = [&](int sop, int bits, bool live)
        {
            const int top = bits - 1;

            if (sop == 6) sop = 4;

            if (bits < 32) a.Ubfx(12, 0, 0, bits);
            else a.Mov(12, 0);

            if (sop == 2 || sop == 3)
            {
                a.Field(0, 7, a.eflagsOff);
                a.Ubfx(7, 7, 0, 1);                                                 // CF до сдвига
            }

            uint32_t mergeMask = sop >= 4 ? 0x8C5u : 0x801u;

            switch (sop)
            {
            case 4:     // SHL: CF — старший бит, OF = старший бит результата ^ CF
                a.Ubfx(5, 12, top, 1);
                a.Lsl(0, 12, 1);
                if (bits < 32) a.Ubfx(0, 0, 0, bits);
                a.Ubfx(6, 0, top, 1);
                a.Eor(6, 6, 5);
                a.Orr(5, 5, 6, 11);
                break;

            case 5:     // SHR: CF — младший бит, OF — старший бит исходного
                a.Ubfx(5, 12, 0, 1);
                a.Lsr(0, 12, 1);
                a.Ubfx(6, 12, top, 1);
                a.Orr(5, 5, 6, 11);
                break;

            case 7:     // SAR: OF = 0
                a.Ubfx(5, 12, 0, 1);
                if (bits == 8) a.Sxtb(0, 12);
                else if (bits == 16) a.Sxth(0, 12);
                else a.Mov(0, 12);
                a.Asr(0, 0, 1);
                if (bits < 32) a.Ubfx(0, 0, 0, bits);
                break;

            case 0:     // ROL: CF — младший бит результата, OF = старший ^ CF
                a.Lsl(0, 12, 1);
                a.Lsr(6, 12, top);
                a.Orr(0, 0, 6);
                if (bits < 32) a.Ubfx(0, 0, 0, bits);
                a.Ubfx(5, 0, 0, 1);
                a.Ubfx(6, 0, top, 1);
                a.Eor(6, 6, 5);
                a.Orr(5, 5, 6, 11);
                break;

            case 1:     // ROR: CF — старший бит результата, OF = два старших бита результата различны
                a.Lsr(0, 12, 1);
                a.Lsl(6, 12, top);
                a.Orr(0, 0, 6);
                if (bits < 32) a.Ubfx(0, 0, 0, bits);
                a.Ubfx(5, 0, top, 1);
                a.Ubfx(6, 0, top - 1, 1);
                a.Eor(6, 6, 5);
                a.Orr(5, 5, 6, 11);
                break;

            case 2:     // RCL: CF — старший бит исходного, OF = старший бит результата ^ новый CF
                a.Lsl(0, 12, 1);
                a.Orr(0, 0, 7);
                if (bits < 32) a.Ubfx(0, 0, 0, bits);
                a.Ubfx(5, 12, top, 1);
                a.Ubfx(6, 0, top, 1);
                a.Eor(6, 6, 5);
                a.Orr(5, 5, 6, 11);
                break;

            default:    // RCR: OF = старший бит исходного ^ старый CF, CF — младший бит исходного
                a.Ubfx(6, 12, top, 1);
                a.Eor(6, 6, 7);
                a.Lsr(0, 12, 1);
                a.Lsl(13, 7, top);
                a.Orr(0, 0, 13);
                a.Ubfx(5, 12, 0, 1);
                a.Orr(5, 5, 6, 11);
                break;
            }

            if (live)
            {
                if (sop >= 4) szp(bits);
                a.MergeFlags(mergeMask);
            }
        };

        // ---- команды ----
        if (plain && op < 0x40 && (op & 7) < 6)
        {
            int aluOp = op >> 3;
            int bits = (op & 1) ? os : 8;

            switch (op & 7)
            {
            case 0:
            case 1:
                len = 1 + Decode(p + 1, o, reg, ad16);
                loadE(bits, aluOp != 7);
                a.LoadReg(1, reg, bits);
                arith(aluOp, bits, 0x8D5, !flagsDead());
                if (aluOp != 7) storeE(bits);
                break;

            case 2:
            case 3:
                len = 1 + Decode(p + 1, o, reg, ad16);
                loadE(bits, false);
                a.Mov(1, 0);
                a.LoadReg(0, reg, bits);
                arith(aluOp, bits, 0x8D5, !flagsDead());
                if (aluOp != 7) a.StoreReg(reg, 0, bits);
                break;

            case 4:
                len = 2;
                a.LoadReg(0, EAX, 8);
                a.MovW(1, p[1]);
                arith(aluOp, 8, 0x8D5, !flagsDead());
                if (aluOp != 7) a.StoreReg(EAX, 0, 8);
                break;

            default:
                len = 1 + iz;
                a.LoadReg(0, EAX, os);
                a.MovW(1, imm(p + 1, iz));
                arith(aluOp, os, 0x8D5, !flagsDead());
                if (aluOp != 7) a.StoreReg(EAX, 0, os);
                break;
            }

            native = true;
        }
        else if (plain)
        {
            switch (op)
            {
            case 0x40: case 0x41: case 0x42: case 0x43:
            case 0x44: case 0x45: case 0x46: case 0x47:
            case 0x48: case 0x49: case 0x4A: case 0x4B:
            case 0x4C: case 0x4D: case 0x4E: case 0x4F:
                len = 1;
                a.LoadReg(0, op & 7, os);
                a.MovW(1, 1);
                arith(op < 0x48 ? 0 : 5, os, 0x8D4, !flagsDead());       // CF не меняется
                a.StoreReg(op & 7, 0, os);
                native = true;
                break;

            case 0x50: case 0x51: case 0x52: case 0x53:
            case 0x54: case 0x55: case 0x56: case 0x57:
                len = 1;
                a.LoadReg(1, op & 7, os);
                push(os);
                native = true;
                break;

            case 0x58: case 0x59: case 0x5A: case 0x5B:
            case 0x5C: case 0x5D: case 0x5E: case 0x5F:
                len = 1;
                pop(os, 0);
                commitPop();
                a.StoreReg(op & 7, 0, os);
                native = true;
                break;

            case 0x68:
            case 0x6A:
                len = op == 0x68 ? 1 + iz : 2;
                a.MovW(1, op == 0x68 ? imm(p + 1, iz) : (uint32_t)(int32_t)(int8_t)p[1]);
                push(os);
                native = true;
                break;

            case 0x70: case 0x71: case 0x72: case 0x73:
            case 0x74: case 0x75: case 0x76: case 0x77:
            case 0x78: case 0x79: case 0x7A: case 0x7B:
            case 0x7C: case 0x7D: case 0x7E: case 0x7F:
            {
                len = 2;
                uint32_t next = (ip + k + len) & ipMask;
                uint32_t target = (next + (uint32_t)(int32_t)(int8_t)p[1]) & ipMask;

                checkTarget(target);
                a.Condition(op & 0x0F);
                size_t taken = (op & 1) ? a.Cbz(6) : a.Cbnz(6);
                exitTo(next, n + 1);
                a.Patch(taken);
                exitTo(target, n + 1);
                endsBlock = true;
                native = true;
                break;
            }

            case 0x0F:
                if (p[1] >= 0x80 && p[1] <= 0x8F)
                {
                    len = 2 + iz;
                    uint32_t next = (ip + k + len) & ipMask;
                    uint32_t rel = op16 ? (uint32_t)(int32_t)(int16_t)imm(p + 2, 2) : imm(p + 2, 4);
                    uint32_t target = (next + rel) & ipMask;

                    checkTarget(target);
                    a.Condition(p[1] & 0x0F);
                    size_t taken = (p[1] & 1) ? a.Cbz(6) : a.Cbnz(6);
                    exitTo(next, n + 1);
                    a.Patch(taken);
                    exitTo(target, n + 1);
                    endsBlock = true;
                    native = true;
                }

                break;

            case 0x80:
            case 0x81:
            case 0x83:
            {
                int bits = op == 0x80 ? 8 : os;
                len = 1 + Decode(p + 1, o, reg, ad16);
                uint32_t value;

                if (op == 0x81)
                {
                    value = imm(p + len, iz);
                    len += iz;
                }
                else
                {
                    value = op == 0x83 ? (uint32_t)(int32_t)(int8_t)p[len] : p[len];
                    len += 1;
                }

                loadE(bits, reg != 7);
                a.MovW(1, value);
                arith(reg, bits, 0x8D5, !flagsDead());
                if (reg != 7) storeE(bits);
                native = true;
                break;
            }

            case 0x84:
            case 0x85:
            {
                int bits = op == 0x85 ? os : 8;
                len = 1 + Decode(p + 1, o, reg, ad16);
                loadE(bits, false);
                a.LoadReg(1, reg, bits);
                arith(4, bits, 0x8D5, !flagsDead());
                native = true;
                break;
            }

            case 0xA8:
            case 0xA9:
            {
                int bits = op == 0xA9 ? os : 8;
                len = 1 + (bits == 8 ? 1 : iz);
                a.LoadReg(0, EAX, bits);
                a.MovW(1, imm(p + 1, bits == 8 ? 1 : iz));
                arith(4, bits, 0x8D5, !flagsDead());
                native = true;
                break;
            }

            case 0x88:
            case 0x89:
            {
                int bits = op == 0x89 ? os : 8;
                len = 1 + Decode(p + 1, o, reg, ad16);
                a.LoadReg(0, reg, bits);
                if (!o.isReg) pointer(o, segOf(o), bits / 8, true);
                storeE(bits);
                native = true;
                break;
            }

            case 0x8A:
            case 0x8B:
            {
                int bits = op == 0x8B ? os : 8;
                len = 1 + Decode(p + 1, o, reg, ad16);
                loadE(bits, false);
                a.StoreReg(reg, 0, bits);
                native = true;
                break;
            }

            case 0x8D:
                len = 1 + Decode(p + 1, o, reg, ad16);

                if (!o.isReg)
                {
                    offset(o);
                    a.StoreReg(reg, 2, os);
                    native = true;
                }

                break;

            case 0x90:
                len = 1;
                native = true;
                break;

            case 0xA0: case 0xA1: case 0xA2: case 0xA3:
            {
                uint32_t az = ad16 ? 2 : 4;
                len = 1 + az;
                o.ad16 = ad16;
                o.disp = (int32_t)imm(p + 1, az);
                o.seg = DS;
                int bits = (op & 1) ? os : 8;

                if (op < 0xA2)
                {
                    pointer(o, segOf(o), bits / 8, false);
                    a.LoadHost(0, bits);
                    a.StoreReg(EAX, 0, bits);
                }
                else
                {
                    a.LoadReg(0, EAX, bits);
                    pointer(o, segOf(o), bits / 8, true);
                    a.StoreHost(0, bits);
                }

                native = true;
                break;
            }

            case 0xB0: case 0xB1: case 0xB2: case 0xB3:
            case 0xB4: case 0xB5: case 0xB6: case 0xB7:
                len = 2;
                a.MovW(0, p[1]);
                a.StoreReg(op & 7, 0, 8);
                native = true;
                break;

            case 0xB8: case 0xB9: case 0xBA: case 0xBB:
            case 0xBC: case 0xBD: case 0xBE: case 0xBF:
                len = 1 + iz;
                a.MovW(0, imm(p + 1, iz));
                a.StoreReg(op & 7, 0, os);
                native = true;
                break;

            case 0xC2:
            case 0xC3:
            {
                uint32_t extra = op == 0xC2 ? imm(p + 1, 2) : 0;
                len = op == 0xC2 ? 3 : 1;
                pop(os, extra);
                checkTargetW0();
                commitPop();
                a.Field(1, 0, a.eipOff);
                a.Exit(n + 1);
                endsBlock = true;
                native = true;
                break;
            }

            case 0xC6:
            case 0xC7:
            {
                int bits = op == 0xC7 ? os : 8;
                len = 1 + Decode(p + 1, o, reg, ad16);

                if (reg == 0)
                {
                    uint32_t value = imm(p + len, bits == 8 ? 1 : iz);
                    len += bits == 8 ? 1 : iz;

                    if (!o.isReg) pointer(o, segOf(o), bits / 8, true);
                    a.MovW(0, value);
                    storeE(bits);
                    native = true;
                }

                break;
            }

            case 0xC9:      // LEAVE: SP = BP, BP = pop
                len = 1;
                a.LoadReg(2, EBP, 32);
                if (!stack32) a.Ubfx(2, 2, 0, 16);
                a.AddConst(13, 2, os / 8);
                segment(SS, os / 8, false);
                host(false, os / 8);
                a.LoadHost(0, os);
                commitPop();
                a.StoreReg(EBP, 0, os);
                native = true;
                break;

            case 0xD0:
            case 0xD1:
            {
                int bits = op == 0xD1 ? os : 8;
                len = 1 + Decode(p + 1, o, reg, ad16);
                loadE(bits, true);
                shift1(reg, bits, !flagsDead());
                storeE(bits);
                native = true;
                break;
            }

            case 0xE2:      // LOOP
            case 0xE3:      // JCXZ / JECXZ
            {
                len = 2;
                uint32_t next = (ip + k + len) & ipMask;
                uint32_t target = (next + (uint32_t)(int32_t)(int8_t)p[1]) & ipMask;
                int cb = ad16 ? 16 : 32;

                checkTarget(target);
                a.LoadReg(0, ECX, cb);
                size_t taken;

                if (op == 0xE2)
                {
                    a.SubImm(0, 0, 1);
                    if (cb == 16) a.Ubfx(0, 0, 0, 16);
                    a.StoreReg(ECX, 0, cb);
                    taken = a.Cbnz(0);
                }
                else
                {
                    taken = a.Cbz(0);
                }

                exitTo(next, n + 1);
                a.Patch(taken);
                exitTo(target, n + 1);
                endsBlock = true;
                native = true;
                break;
            }

            case 0xE8:
            {
                len = 1 + iz;
                uint32_t next = (ip + k + len) & ipMask;
                uint32_t target = (next + (op16 ? (uint32_t)(int32_t)(int16_t)imm(p + 1, 2) : imm(p + 1, 4))) & ipMask;

                checkTarget(target);
                a.MovW(1, next);
                push(os);
                exitTo(target, n + 1);
                endsBlock = true;
                native = true;
                break;
            }

            case 0xE9:
            case 0xEB:
            {
                len = op == 0xE9 ? 1 + iz : 2;
                uint32_t next = (ip + k + len) & ipMask;
                uint32_t d = op == 0xEB ? (uint32_t)(int32_t)(int8_t)p[1] : (op16 ? (uint32_t)(int32_t)(int16_t)imm(p + 1, 2) : imm(p + 1, 4));
                uint32_t target = (next + d) & ipMask;

                checkTarget(target);
                exitTo(target, n + 1);
                endsBlock = true;
                native = true;
                break;
            }

            case 0xF5: case 0xF8: case 0xF9: case 0xFC: case 0xFD:      // CMC CLC STC CLD STD
                len = 1;
                a.Field(0, 7, a.eflagsOff);
                a.MovW(8, (op == 0xFC || op == 0xFD) ? 0x400u : 1u);
                if (op == 0xF5) a.Eor(7, 7, 8);
                else if (op == 0xF8 || op == 0xFC) a.Bic(7, 7, 8);
                else a.Orr(7, 7, 8);
                a.Field(1, 7, a.eflagsOff);
                native = true;
                break;

            case 0xFE:
            case 0xFF:
            {
                int bits = op == 0xFE ? 8 : os;
                len = 1 + Decode(p + 1, o, reg, ad16);
                uint32_t next = (ip + k + len) & ipMask;

                if (reg == 0 || reg == 1)
                {
                    loadE(bits, true);
                    a.MovW(1, 1);
                    arith(reg == 0 ? 0 : 5, bits, 0x8D4, !flagsDead());
                    storeE(bits);
                    native = true;
                }
                else if (op == 0xFF && reg == 6)
                {
                    loadE(os, false);
                    a.Mov(1, 0);
                    push(os);
                    native = true;
                }
                else if (op == 0xFF && (reg == 2 || reg == 4))
                {
                    // CALL / JMP r/m: цель — из регистра или памяти, дальше через диспетчер
                    loadE(os, false);
                    checkTargetW0();
                    a.Mov(14, 0);

                    if (reg == 2)
                    {
                        a.MovW(1, next);
                        push(os);
                    }

                    a.Field(1, 14, a.eipOff);
                    a.Exit(n + 1);
                    endsBlock = true;
                    native = true;
                }

                break;
            }

            default:
                break;
            }
        }

        if (!native)
        {
            // откатить то, что успело попасть в код
            a.Rewind(mark);
            fail.clear();

            uint32_t stepLen = 0;

            if (!SafeLength(start, stepLen, code16) || pos + stepLen > 0x1000)
            {
                // переход, прерывание, привилегированная команда — блок кончается, дальше интерпретатор
                if (count == 0)
                {
                    return nullptr;
                }

                a.ExitAt(ip, n);
                ended = true;
                break;
            }

            // команда интерпретатором прямо из блока
            a.MovW(9, ip);
            a.Field(1, 9, a.eipOff);
            a.Call(step);
            stepResult(ip, n);
            stopCheck(ip + stepLen, n + 1);
            count++;
            pos += stepLen;
            continue;
        }

        uint32_t total = k + len;

        // откат: сегмент, кэш страниц, предел — инструкцию целиком выполняет интерпретатор
        if (!fail.empty())
        {
            ColdStub cs;
            cs.fails = fail;
            cs.ip = ip;
            cs.n = n;
            cs.total = total;
            cs.endsBlock = endsBlock;
            cs.resume = a.Pos();
            cold.push_back(std::move(cs));
        }

        if (endsBlock)
        {
            ended = true;
        }

        count++;
        pos += total;
    }

    jitBlockEnd = pos;

    if (count == 0)
    {
        return nullptr;
    }

    if (!ended)
    {
        exitTo(startEip + (pos - (lin & 0xFFF)), count);
    }

    for (const ColdStub& cs : cold)
    {
        for (size_t f : cs.fails)
        {
            a.Patch(f);
        }

        a.MovW(9, 1);
        a.Field(3, 9, off(&jitFromFail));
        a.MovW(9, cs.ip);
        a.Field(1, 9, a.eipOff);
        a.Call(step);
        stepResult(cs.ip, cs.n);

        if (cs.endsBlock)
        {
            a.Exit(cs.n + 1);
        }
        else
        {
            stopCheck(cs.ip + cs.total, cs.n + 1);
            a.BTo(cs.resume);
        }
    }

    a.FinishEpilogue();

    size_t bytes = a.w.size() * 4;
    uint8_t* entry = nullptr;
    uint8_t* coldAt = nullptr;

    if (!jit->Place(bytes, 0, 0, entry, coldAt))
    {
        JitFlush();

        if (bytes > jit->size || !jit->Place(bytes, 0, 0, entry, coldAt))
        {
            return nullptr;
        }
    }

    std::memcpy(entry, a.w.data(), bytes);

    for (const auto& s : a.slots)
    {
        uint64_t exitAddress = (uint64_t)(uintptr_t)(entry + s.second * 4);

        std::memcpy(entry + s.first * 4, &exitAddress, 8);
    }

    __builtin___clear_cache((char*)entry, (char*)entry + bytes);

    return entry;
}
