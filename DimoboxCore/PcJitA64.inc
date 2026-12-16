// ============================================================
// JIT для ARM64 (телефоны): блоки 32-битного кода гостя -> машинный код AArch64
// ============================================================
//
// Подключается из PcJit.cpp на __aarch64__. Переводит только плоский 32-битный защищённый режим (код и стек
// 32-битные, ES SS DS — база 0 и предел 4 ГБ): ядро и программы Windows 95..XP/7 x86. Остальные режимы —
// интерпретатор. Внутри блока всё, что генератор не знает, выполняет интерпретатор (JitStep), как на x64.
//
// Флаги x86 собираются из флагов ARM (N Z C V) после операции; PF — по таблице, AF — из операндов.
// У ARM флаг C при вычитании — «нет заёма»: CF x86 = !C.
//
// Регистры: X19 — PcCpu, X20 — таблица чётности. W0, W1 — значения, W2 — адрес, W3 — новый ESP, X4 — указатель
// хоста, W5..W13 — служебные, X16, X17 — адреса и большие смещения. X18 не трогаем (платформенный).

namespace
{
    // отладка: DIMOBOX_OFF32 — маска команд 32-битного JIT сессии 32 (1 BSWAP, 2 LFENCE/MFENCE/SFENCE, 4 DIV/IDIV)
    int Off32()
    {
        static const int v = []() { char* e = nullptr; size_t len = 0; _dupenv_s(&e, &len, "DIMOBOX_OFF32"); int r = e ? (int)std::atoi(e) : 0; free(e); return r; }();
        return v;
    }

    // «арена» для временных векторов компилятора блоков: тысячи блоков в секунду, у каждого десятки мелких векторов
    // (пути отказа команд, хвосты выходов…) — malloc/free занимали ~4% времени загрузки Windows. Память выдаётся
    // подряд из одного буфера и вся сразу освобождается перед следующим переводом (JitArenaReset в JitRun).
    // Векторы компилятора не должны жить дольше одного перевода. Отладка: DIMOBOX_NOARENA=1
    struct JitArenaState
    {
        uint8_t* buf = nullptr;
        size_t cap = 0;
        size_t used = 0;
    };

    // переводит только поток машины: обычная static (thread_local на Android идёт через медленный emutls)
    inline JitArenaState& JitArena()
    {
        static JitArenaState s;
        return s;
    }

    template<class T>
    struct JitAlloc
    {
        using value_type = T;

        JitAlloc() = default;
        template<class U> JitAlloc(const JitAlloc<U>&) {}

        T* allocate(size_t n)
        {
            JitArenaState& s = JitArena();
            size_t bytes = (n * sizeof(T) + 15) & ~(size_t)15;

            if (s.buf && s.used + bytes <= s.cap)
            {
                T* p = reinterpret_cast<T*>(s.buf + s.used);
                s.used += bytes;
                return p;
            }

            return static_cast<T*>(::operator new(n * sizeof(T)));
        }

        void deallocate(T* p, size_t)
        {
            JitArenaState& s = JitArena();

            if (s.buf && (uint8_t*)p >= s.buf && (uint8_t*)p < s.buf + s.cap)
            {
                return;
            }

            ::operator delete(p);
        }

        template<class U> bool operator==(const JitAlloc<U>&) const { return true; }
        template<class U> bool operator!=(const JitAlloc<U>&) const { return false; }
    };

    template<class T> using JVec = std::vector<T, JitAlloc<T>>;

    // перед переводом блока: вся память арены снова свободна
    inline void JitArenaReset()
    {
        static const bool off = []() { char* v = nullptr; size_t len = 0; _dupenv_s(&v, &len, "DIMOBOX_NOARENA"); bool r = v != nullptr; free(v); return r; }();
        JitArenaState& s = JitArena();

        if (!s.buf && !off)
        {
            s.cap = 8u << 20;
            s.buf = static_cast<uint8_t*>(std::malloc(s.cap));
            if (!s.buf) s.cap = 0;
        }

        s.used = 0;
    }

    // 1 — чётное число единиц в байте (PF)
    struct ParityTable
    {
        uint8_t v[256];

        // сразу за чётностью (X20 + 256): NZCV ARM (N 8, Z 4, C 2, V 1) -> CF ZF SF OF x86;
        // [carry * 2 + overflow][nzcv]: carry 0 — CF = 0, 1 — CF = C, 2 — CF = !C, 3 — CF не трогаем (0)
        uint16_t flags[8][16];

        ParityTable()
        {
            for (int t = 0; t < 8; t++)
            {
                for (int n = 0; n < 16; n++)
                {
                    int carry = t >> 1;
                    bool c = (n & 2) != 0;
                    uint16_t f = (uint16_t)(((n & 8) ? 0x80 : 0) | ((n & 4) ? 0x40 : 0) | (((t & 1) && (n & 1)) ? 0x800 : 0));
                    if ((carry == 1 && c) || (carry == 2 && !c)) f |= 1;
                    flags[t][n] = f;
                }
            }

            for (int i = 0; i < 256; i++)
            {
                int bits = 0;

                for (int k = 0; k < 8; k++)
                {
                    bits += (i >> k) & 1;
                }

                v[i] = (bits & 1) ? 0 : 1;
            }
        }
    };

    const ParityTable Parity;

    enum Cond { EQ = 0, NE, CS, CC, MI, PL, VS, VC, HI, LS, GE, LT, GT, LE };

    struct A64
    {
        std::vector<uint32_t> w;

        int32_t gOff = 0, eflagsOff = 0, eipOff = 0, faultEipOff = 0, readPagesOff = 0, writePagesOff = 0, cplOff = 0;
        int32_t budgetOff = 0, stopOff = 0, lastSlotOff = 0;
        int32_t ripHighOff = 0, epochOff = 0, fastOff = 0, userEpochOff = 0;
        uint32_t flatSig = SigFlat32;       // сигнатура плоского 32-битного блока (с SigCompat в режиме совместимости)
        int32_t codeGenOff = 0, ramBaseOff = 0;     // jitCodeGenMirror, jitRamBase (0 — без оживления ячеек)

        // (слово ячейки, слово пути выхода)
        JVec<std::pair<size_t, size_t>> slots;

        // буфер команд w — не здесь: 64-битный перевод берёт его из запаса (wPool). Выделение 32 КБ на каждый блок
        // (malloc/free большого куска на Android — mmap/munmap и обнуление страниц ядром) занимало ~2% загрузки Win10
        A64() { slots.reserve(64); }

        size_t Pos() const { return w.size(); }

        __forceinline void I(uint32_t v) { w.push_back(v); }

        void Quad(uint64_t v) { dataWords.push_back(Pos()); I((uint32_t)v); I((uint32_t)(v >> 32)); }

        // ---- горячий и холодный код (64-битный JIT) ----
        // Слова [0, coldStart) — основной путь, [coldStart, конец) — редкие пути: при копировании они уходят в другой
        // конец сегмента буфера кода, чтобы основные пути лежали плотно в кэше инструкций (SD732G: 55% тактов —
        // простой фронтенда, 11% промахов L1I). Переходы между частями правит RelocateWord
        size_t coldStart = 0;
        bool splitExits = false;
        JVec<size_t> dataWords;                          // начала литералов (не команды)
        struct ChainTail { uint32_t eip; size_t over, hot; uint32_t uncounted; };
        JVec<ChainTail> chainTails;                      // отложенные холодные части ChainExit
        JVec<std::pair<size_t, size_t>> chainBack;       // (ячейка, горячий b): адрес b — во втором слове ячейки
        JVec<std::pair<size_t, size_t>> relFix;          // (слово литерала, база): младшие 32 бита — байты от базы

        // откат кода к слову mark
        void Rewind(size_t mark)
        {
            w.resize(mark);
            while (!dataWords.empty() && dataWords.back() >= mark) dataWords.pop_back();
            while (!chainTails.empty() && chainTails.back().hot >= mark) chainTails.pop_back();
            while (!lookupRegSites.empty() && lookupRegSites.back() >= mark) lookupRegSites.pop_back();
            while (!retrySites.empty() && retrySites.back() >= mark) retrySites.pop_back();
            for (JVec<size_t>& hs : hostSites) while (!hs.empty() && hs.back() >= mark) hs.pop_back();
            while (!siteTails.empty() && siteTails.back().over >= mark) siteTails.pop_back();
        }

        // команда с относительным адресом: разобрать. 0 — не такая; 1 — b/bl; 2 — b.cond, cbz, ldr литерал; 3 — tbz; 4 — adr
        static int DecodeRel(uint32_t ins, int32_t& words)
        {
            if ((ins & 0x7C000000u) == 0x14000000u) { words = (int32_t)(ins << 6) >> 6; return 1; }
            if ((ins & 0xFF000010u) == 0x54000000u || (ins & 0x7E000000u) == 0x34000000u || (ins & 0x3B000000u) == 0x18000000u)
            {
                words = (int32_t)(ins << 8) >> 13;
                return 2;
            }
            if ((ins & 0x7E000000u) == 0x36000000u) { words = (int32_t)(ins << 13) >> 18; return 3; }
            if ((ins & 0x9F000000u) == 0x10000000u)
            {
                int32_t bytes = ((int32_t)(ins << 8) >> 13) * 4 + (int32_t)((ins >> 29) & 3);
                words = bytes >> 2;
                return (bytes & 3) ? -1 : 4;
            }
            return 0;
        }

        // записать новое смещение (в словах); false — не достаёт
        static bool EncodeRel(uint32_t& ins, int kind, int64_t words)
        {
            if (kind == 1)
            {
                if (words < -(1ll << 25) || words >= (1ll << 25)) return false;
                ins = (ins & 0xFC000000u) | ((uint32_t)words & 0x03FFFFFFu);
                return true;
            }
            if (kind == 2)
            {
                if (words < -(1ll << 18) || words >= (1ll << 18)) return false;
                ins = (ins & 0xFF00001Fu) | (((uint32_t)words & 0x7FFFFu) << 5);
                return true;
            }
            if (kind == 4)
            {
                int64_t bytes = words * 4;
                if (bytes < -(1ll << 20) || bytes >= (1ll << 20)) return false;
                ins = (ins & 0x9F00001Fu) | (((uint32_t)bytes & 3u) << 29) | ((((uint32_t)bytes >> 2) & 0x7FFFFu) << 5);
                return true;
            }
            return false;
        }

        // переход на известный адрес другой страницы: своя ячейка {проверка, адрес блока} в холодной части. Совпала проверка
        // (эпоха отображения + кольцо) — сразу в блок, без таблицы и общего поиска; br свой у каждого места, цель одна
        struct SiteTail { uint32_t eip; int32_t epochField; size_t over, miss, slotCheck, slotHost; };
        JVec<SiteTail> siteTails;

        void SiteExit(uint32_t eip, uint32_t n, int32_t epochField)
        {
            SubBudget(n);
            size_t over = BCond(LE);
            Field(0, 9, epochField);
            I(0x8B204000u | (9u << 16) | (21u << 5) | 9u);      // add x9, x21, w9, uxtw
            size_t slotCheck = Pos();
            I(0x5800000Au);                                     // ldr x10, ячейка
            Reg3(0xEB000000u, 31, 9, 10);                       // cmp x9, x10
            size_t miss = BCond(NE);
            size_t slotHost = Pos();
            I(0x58000010u);                                     // ldr x16, ячейка + 8
            I(0xD61F0200u);                                     // br x16
            siteTails.push_back({ eip, epochField, over, miss, slotCheck, slotHost });
        }

        void EmitSiteTails()
        {
            for (const SiteTail& t : siteTails)
            {
                // бюджет кончился
                Patch(t.over);
                MovW(9, t.eip);
                Field(1, 9, eipOff);
                MovW(0, 0);
                Epilogue();

                // ячейка устарела: общий поиск (бюджет уже списан) и запись результата. Нет в таблице — поиск уходит в эпилог
                Patch(t.miss);
                MovW(9, t.eip);
                Field(1, 9, eipOff);
                MovW(10, 0);
                lookupSites.push_back(Pos());
                I(0x94000000u);                                 // bl поиск
                Field(0, 9, t.epochField);
                I(0x8B204000u | (9u << 16) | (21u << 5) | 9u);  // add x9, x21, w9, uxtw
                size_t adr = Pos();
                I(0x1000000Au);                                 // adr x10, ячейка
                I(0xA9000000u | (16u << 10) | (10u << 5) | 9u); // stp x9, x16, [x10]
                I(0xD61F0200u);                                 // br x16

                if (Pos() & 1)
                {
                    I(0xD503201Fu);     // nop
                }

                size_t slot = Pos();
                Quad(0);
                Quad(0);

                w[adr] |= ((uint32_t)(slot - adr) & 0x7FFFFu) << 5;
                w[t.slotCheck] |= ((uint32_t)(slot - t.slotCheck) & 0x7FFFFu) << 5;
                w[t.slotHost] |= ((uint32_t)(slot + 2 - t.slotHost) & 0x7FFFFu) << 5;
            }

            siteTails.clear();
        }

        // холодные части ChainExit (W-флаги — от subs в SubBudget: LE — бюджет кончился)
        void EmitChainTails()
        {
            // компактно: [nop] bl хвост; .word EIP, число; .quad ячейка; .quad адрес горячего b
            if (chainThunkC && chainThunkU && unlinkC && unlinkU)
            {
                for (const ChainTail& t : chainTails)
                {
                    if (!t.uncounted) Patch(t.over);
                    Patch(t.hot);

                    // данные за bl — с чётного слова (ячейка 8-байтная)
                    if ((Pos() & 1) == 0)
                    {
                        I(0xD503201Fu);     // nop
                    }

                    (t.uncounted ? chainSitesU : chainSitesC).push_back(Pos());
                    I(0x94000000u);         // bl хвост
                    dataWords.push_back(Pos());
                    I(t.eip);
                    I(t.uncounted);
                    size_t slot = Pos();
                    Quad(0);
                    Quad(0);                // адрес горячего b (при копировании)
                    slotsAbs.push_back({ slot, t.uncounted ? unlinkU : unlinkC });
                    chainBack.push_back({ slot, t.hot });
                }

                chainTails.clear();
                return;
            }

            for (const ChainTail& t : chainTails)
            {
                if (!t.uncounted) Patch(t.over);
                Patch(t.hot);
                MovW(9, t.eip);
                Field(1, 9, eipOff);
                size_t over = t.uncounted ? 0 : BCond(LE);
                size_t ldr = Pos();
                I(0x58000010u);         // ldr x16, slot
                I(0xD61F0200u);         // br x16
                if (!t.uncounted) Patch(over);
                size_t exitPos = Pos();
                if (t.uncounted) SubBudget(t.uncounted);
                size_t adrPos = Pos();
                I(0x10000009u);         // adr x9, slot
                Field(7, 9, lastSlotOff);
                MovW(0, 0);
                Epilogue();

                if (Pos() & 1)
                {
                    I(0xD503201Fu);     // nop
                }

                size_t slot = Pos();
                Quad(0);
                Quad(0);                // адрес горячего b (при копировании)

                w[ldr] |= ((uint32_t)(slot - ldr) & 0x7FFFFu) << 5;
                w[adrPos] |= ((uint32_t)(slot - adrPos) & 0x7FFFFu) << 5;
                slots.push_back({ slot, exitPos });
                chainBack.push_back({ slot, t.hot });
            }

            chainTails.clear();
        }

        // ---- константы ----
        static bool ShortImmediates()
        {
            static const bool on = getenv("DIMOBOX_NOSHORTIMM") == nullptr;
            return on;
        }

        void MovW(int rd, uint32_t v)
        {
            // Любая запись Wd обнуляет старшие 32 бита Xd, в том числе MOVN.
            if ((v >> 16) == 0xFFFF && ShortImmediates())
            {
                I(0x12800000u | ((~v & 0xFFFFu) << 5) | (uint32_t)rd);           // movn wd, #~lo
                return;
            }
            if ((v & 0xFFFFu) == 0 && v && ShortImmediates())
            {
                I(0x52A00000u | ((v >> 16) << 5) | (uint32_t)rd);               // movz wd, #hi, lsl #16
                return;
            }
            I(0x52800000u | ((v & 0xFFFF) << 5) | (uint32_t)rd);                  // movz wd, lo

            if (v >> 16)
            {
                I(0x72A00000u | (((v >> 16) & 0xFFFF) << 5) | (uint32_t)rd);      // movk wd, hi, lsl 16
            }
        }

        void MovX(int rd, uint64_t v)
        {
            if (v <= 0xFFFFFFFFull && ShortImmediates())
            {
                MovW(rd, (uint32_t)v);
                return;
            }
            // Адреса ядра Windows и знаково расширенные константы. MOVN заполняет
            // оставшиеся части единицами, MOVK меняет только отличные от FFFF.
            // При нулевой части 32..47 обычная последовательность может быть короче.
            if ((v >> 48) == 0xFFFF && (uint16_t)(v >> 32) != 0 && ShortImmediates())
            {
                I(0x92800000u | (((uint32_t)~v & 0xFFFFu) << 5) | (uint32_t)rd);
                for (int k = 1; k < 3; k++)
                {
                    uint32_t part = (uint16_t)(v >> (16 * k));
                    if (part != 0xFFFFu)
                        I(0xF2800000u | ((uint32_t)k << 21) | (part << 5) | (uint32_t)rd);
                }
                return;
            }
            I(0xD2800000u | (uint32_t)((v & 0xFFFF) << 5) | (uint32_t)rd);

            for (int k = 1; k < 4; k++)
            {
                uint32_t part = (uint32_t)((v >> (16 * k)) & 0xFFFF);

                if (part)
                {
                    I(0xF2800000u | ((uint32_t)k << 21) | (part << 5) | (uint32_t)rd);
                }
            }
        }

        // ---- поля PcCpu: [X19 + off] ----
        // kind: 0 ldr w, 1 str w, 2 ldrb, 3 strb, 4 ldrh, 5 strh, 6 ldr x, 7 str x
        void Field(int kind, int rt, int32_t off)
        {
            static const uint32_t immOps[8] = { 0xB9400000u, 0xB9000000u, 0x39400000u, 0x39000000u, 0x79400000u, 0x79000000u, 0xF9400000u, 0xF9000000u };
            static const uint32_t regOps[8] = { 0xB8606800u, 0xB8206800u, 0x38606800u, 0x38206800u, 0x78606800u, 0x78206800u, 0xF8606800u, 0xF8206800u };
            static const int scale[8] = { 4, 4, 1, 1, 2, 2, 8, 8 };

            int s = scale[kind];

            if (off >= 0 && off % s == 0 && off / s < 4096)
            {
                I(immOps[kind] | ((uint32_t)(off / s) << 10) | (19u << 5) | (uint32_t)rt);
            }
            else
            {
                MovX(17, (uint64_t)(int64_t)off);
                I(regOps[kind] | (17u << 16) | (19u << 5) | (uint32_t)rt);
            }
        }

        // ---- регистры гостя ----
        int32_t Reg32(int i) const { return gOff + 8 * i; }
        int32_t Reg8(int i) const { return i < 4 ? gOff + 8 * i : gOff + 8 * (i - 4) + 1; }

        // кэш регистров (32-битный JIT): EAX, ECX, EDX, EBX, ESI, EDI живут в W23..W28 всё время, пока выполняется
        // код блоков (и в сцепленных блоках тоже); в PcCpu::g они выгружаются в эпилоге и вокруг вызовов помощников
        bool regCache = false;

        static int CachedHost(int index) { static const int map[8] = { 23, 24, 25, 26, -1, -1, 27, 28 }; return map[index & 7]; }

        void Bfi(int rd, int rn, int lsb, int width) { I(0x33000000u | ((uint32_t)((32 - lsb) & 31) << 16) | ((uint32_t)(width - 1) << 10) | ((uint32_t)rn << 5) | (uint32_t)rd); }

        void LoadReg(int rt, int index, int bits)
        {
            int h = regCache ? CachedHost(bits == 8 ? (index & 3) : index) : -1;

            if (h < 0) { Field(bits == 32 ? 0 : (bits == 16 ? 4 : 2), rt, bits == 8 ? Reg8(index) : Reg32(index)); return; }

            if (bits == 32) Mov(rt, h);
            else if (bits == 16) Ubfx(rt, h, 0, 16);
            else Ubfx(rt, h, index >= 4 ? 8 : 0, 8);
        }

        void StoreReg(int index, int rt, int bits)
        {
            int h = regCache ? CachedHost(bits == 8 ? (index & 3) : index) : -1;

            if (h < 0) { Field(bits == 32 ? 1 : (bits == 16 ? 5 : 3), rt, bits == 8 ? Reg8(index) : Reg32(index)); return; }

            if (bits == 32) Mov(h, rt);
            else if (bits == 16) Bfi(h, rt, 0, 16);
            else Bfi(h, rt, index >= 4 ? 8 : 0, 8);
        }

        // кэш -> PcCpu::g (перед выходом из кода блоков и вызовом помощника) и обратно
        // 64-битный JIT: RAX RCX RDX RBX RSP R8 — целиком в X23..X28
        bool longRegs = false;
        // RSI и RDI — в X14/X15 (временные регистры, свободные в 64-битном генераторе): выгружаются вокруг вызовов C++, как
        // и остальные; LookupTail в 64-битном режиме их не трогает
        // RBP гостя — в X20 (таблицы чётности и флагов тогда перед read64, адрес от X22). Отладка: DIMOBOX_NORBP=1
        static bool RbpInX20() { static const bool v = []() { char* e = nullptr; size_t len = 0; _dupenv_s(&e, &len, "DIMOBOX_NORBP"); bool r = e == nullptr; free(e); return r; }(); return v; }
        static int CachedHost64(int index) { static const int map[16] = { 23, 24, 25, 26, 27, -1, 14, 15, 28, -1, -1, -1, -1, -1, -1, -1 }; int i = index & 15; return i == 5 && RbpInX20() ? 20 : map[i]; }

        // таблицы флагов: X20 (32 бита и без RBP в X20) или X22 - 512 (64 бита)
        bool ParityX22() const { return longRegs && RbpInX20(); }

        // W6 (байт, старшие биты X6 — нули) -> чётность в W6
        void LoadParity6()
        {
            if (ParityX22())
            {
                I(0xD10800C6u);                                         // sub x6, x6, #512
                I(0x38606800u | (6u << 16) | (22u << 5) | 6u);          // ldrb w6, [x22, x6]
            }
            else
            {
                I(0x38606800u | (6u << 16) | (20u << 5) | 6u);          // ldrb w6, [x20, x6] (x20 — таблица)
            }
        }

        // 64-битный JIT с кэшем: EFLAGS гостя — в W29 (X29 сохраняется прологом)
        bool FlagsInReg() const { return regCache && longRegs; }

        void SpillRegs()
        {
            if (!regCache) return;
            if (longRegs) { for (int i : { 0, 1, 2, 3, 4, 6, 7, 8 }) Field(7, CachedHost64(i), Reg32(i)); if (RbpInX20()) Field(7, 20, Reg32(5)); Field(1, 29, eflagsOff); return; }
            for (int i : { 0, 1, 2, 3, 6, 7 }) Field(1, CachedHost(i), Reg32(i));
        }

        void FillRegs()
        {
            if (!regCache) return;
            if (longRegs) { for (int i : { 0, 1, 2, 3, 4, 6, 7, 8 }) Field(6, CachedHost64(i), Reg32(i)); if (RbpInX20()) Field(6, 20, Reg32(5)); Field(0, 29, eflagsOff); return; }
            for (int i : { 0, 1, 2, 3, 6, 7 }) Field(0, CachedHost(i), Reg32(i));
        }

        // ---- обработка данных (32 бита) ----
        void Reg3(uint32_t op, int rd, int rn, int rm, int lsl = 0) { I(op | ((uint32_t)rm << 16) | ((uint32_t)lsl << 10) | ((uint32_t)rn << 5) | (uint32_t)rd); }
        void Add(int rd, int rn, int rm, int lsl = 0) { Reg3(0x0B000000u, rd, rn, rm, lsl); }
        void Adds(int rd, int rn, int rm) { Reg3(0x2B000000u, rd, rn, rm); }
        void Adcs(int rd, int rn, int rm) { Reg3(0x3A000000u, rd, rn, rm); }
        void Sub(int rd, int rn, int rm) { Reg3(0x4B000000u, rd, rn, rm); }
        void Subs(int rd, int rn, int rm) { Reg3(0x6B000000u, rd, rn, rm); }
        void Sbcs(int rd, int rn, int rm) { Reg3(0x7A000000u, rd, rn, rm); }
        void And(int rd, int rn, int rm) { Reg3(0x0A000000u, rd, rn, rm); }
        void Ands(int rd, int rn, int rm) { Reg3(0x6A000000u, rd, rn, rm); }
        void Orr(int rd, int rn, int rm, int lsl = 0) { Reg3(0x2A000000u, rd, rn, rm, lsl); }
        void Eor(int rd, int rn, int rm) { Reg3(0x4A000000u, rd, rn, rm); }
        void Bic(int rd, int rn, int rm) { Reg3(0x0A200000u, rd, rn, rm); }
        void Mov(int rd, int rm) { Orr(rd, 31, rm); }
        void Tst(int rn) { Ands(31, rn, rn); }

        void AddImm(int rd, int rn, uint32_t imm) { I(0x11000000u | ((imm & 0xFFF) << 10) | ((uint32_t)rn << 5) | (uint32_t)rd); }
        void SubImm(int rd, int rn, uint32_t imm) { I(0x51000000u | ((imm & 0xFFF) << 10) | ((uint32_t)rn << 5) | (uint32_t)rd); }
        void CmpImm(int rn, uint32_t imm) { I(0x71000000u | ((imm & 0xFFF) << 10) | ((uint32_t)rn << 5) | 31u); }
        void AddX(int rd, int rn, int rm, int lsl = 0) { Reg3(0x8B000000u, rd, rn, rm, lsl); }

        // w = w + константа (любая)
        void AddConst(int rd, int rn, int32_t v)
        {
            if (v == 0) { if (rd != rn) Mov(rd, rn); }
            else if (v > 0 && v < 4096) AddImm(rd, rn, (uint32_t)v);
            else if (v < 0 && v > -4096) SubImm(rd, rn, (uint32_t)-v);
            else { MovW(9, (uint32_t)v); Add(rd, rn, 9); }
        }

        // битовые поля
        void Ubfx(int rd, int rn, int lsb, int width) { I(0x53000000u | ((uint32_t)lsb << 16) | ((uint32_t)(lsb + width - 1) << 10) | ((uint32_t)rn << 5) | (uint32_t)rd); }
        void Lsl(int rd, int rn, int s) { I(0x53000000u | ((uint32_t)((32 - s) & 31) << 16) | ((uint32_t)(31 - s) << 10) | ((uint32_t)rn << 5) | (uint32_t)rd); }
        void Lsr(int rd, int rn, int s) { I(0x53000000u | ((uint32_t)s << 16) | (31u << 10) | ((uint32_t)rn << 5) | (uint32_t)rd); }
        void Sxtb(int rd, int rn) { I(0x13001C00u | ((uint32_t)rn << 5) | (uint32_t)rd); }
        void Sxth(int rd, int rn) { I(0x13003C00u | ((uint32_t)rn << 5) | (uint32_t)rd); }
        void Asr(int rd, int rn, int s) { I(0x13000000u | ((uint32_t)s << 16) | (31u << 10) | ((uint32_t)rn << 5) | (uint32_t)rd); }
        void Ror(int rd, int rn, int s) { I(0x13800000u | ((uint32_t)rn << 16) | ((uint32_t)(s & 31) << 10) | ((uint32_t)rn << 5) | (uint32_t)rd); }
        void Smull(int xd, int wn, int wm) { I(0x9B207C00u | ((uint32_t)wm << 16) | ((uint32_t)wn << 5) | (uint32_t)xd); }
        void Sxtw(int xd, int wn) { I(0x93407C00u | ((uint32_t)wn << 5) | (uint32_t)xd); }
        void CmpX(int xn, int xm) { I(0xEB000000u | ((uint32_t)xm << 16) | ((uint32_t)xn << 5) | 31u); }

        // SF ZF PF по W0 (32 бита) -> добавить в W5; портит W6
        void SzpFlags()
        {
            Tst(0);
            Cset(6, EQ); Orr(5, 5, 6, 6);
            Cset(6, MI); Orr(5, 5, 6, 7);
            Ubfx(6, 0, 0, 8);
            LoadParity6();
            Orr(5, 5, 6, 2);
        }

        void Cset(int rd, Cond c) { I(0x1A9F07E0u | ((uint32_t)(c ^ 1) << 12) | (uint32_t)rd); }

        // ---- переходы ----
        size_t BCond(Cond c) { I(0x54000000u | (uint32_t)c); return Pos() - 1; }
        size_t B() { I(0x14000000u); return Pos() - 1; }
        size_t Cbz(int rt) { I(0x34000000u | (uint32_t)rt); return Pos() - 1; }
        size_t Cbnz(int rt) { I(0x35000000u | (uint32_t)rt); return Pos() - 1; }

        // переход в слове at -> сюда
        void Patch(size_t at)
        {
            int32_t d = (int32_t)(Pos() - at);
            uint32_t& ins = w[at];

            if ((ins & 0xFC000000u) == 0x14000000u) ins |= (uint32_t)d & 0x03FFFFFFu;
            else ins |= ((uint32_t)d & 0x7FFFFu) << 5;
        }

        // переход в слове at -> на слово target
        void PatchTo(size_t at, size_t target)
        {
            int32_t d = (int32_t)(target - at);
            uint32_t& ins = w[at];

            if ((ins & 0xFC000000u) == 0x14000000u) ins |= (uint32_t)d & 0x03FFFFFFu;
            else ins |= ((uint32_t)d & 0x7FFFFu) << 5;
        }

        // ---- пролог и выходы ----
        // смещение таблицы страниц read64 в PcCpu (64-битный JIT): в прологе -> X22
        int32_t hostTableOff = 0;

        // пролог: 30 слов (120 байт); сцепленные блоки входят сразу за ним. X19 — PcCpu, X20 — таблица чётности,
        // X21 — бит 63 «кольцо 3» (тег кэша страниц), X22 — &read64[0] (write64 — следом, +16 КБ)
        void Prologue(const void* parity)
        {
            I(0xA9BD7BFDu);         // stp x29, x30, [sp, #-48]!
            I(0xA90153F3u);         // stp x19, x20, [sp, #16]
            I(0xA9025BF5u);         // stp x21, x22, [sp, #32]
            I(0xAA0003F3u);         // mov x19, x0
            I(0x58000134u);         // ldr x20, lit0 (+9 слов)
            I(0x58000156u);         // ldr x22, lit1 (+10)
            I(0x8B160276u);         // add x22, x19, x22
            I(0x58000149u);         // ldr x9, lit2 (+10)
            I(0xB8696A69u);         // ldr w9, [x19, x9]
            I(0x71000D3Fu);         // cmp w9, #3
            I(0x9A9F17F5u);         // cset x21, eq
            I(0xD34102B5u);         // lsl x21, x21, #63
            I(0x14000007u);         // b через литералы (+7)
            Quad((uint64_t)(uintptr_t)parity);
            Quad((uint64_t)(int64_t)hostTableOff);
            Quad((uint64_t)(int64_t)cplOff);

            // X23..X28 (кэш регистров гостя): сохранить и загрузить (без кэша — NOP той же длины: тело — с 120 байт)
            I(0xA9BD0000u | (24u << 10) | (31u << 5) | 23u);   // stp x23, x24, [sp, #-48]!
            I(0xA9010000u | (26u << 10) | (31u << 5) | 25u);   // stp x25, x26, [sp, #16]
            I(0xA9020000u | (28u << 10) | (31u << 5) | 27u);   // stp x27, x28, [sp, #32]

            size_t before = Pos();
            FillRegs();
            I(0xB2400000u | (21u << 5) | 21u);        // orr x21, x21, #1: тег страницы = x21 + (адрес >> 12)

            while (Pos() < before + 8)
            {
                I(0xD503201Fu);     // nop
            }
        }

        // общий эпилог блока (32-битный JIT): выходы прыгают в один эпилог в конце блока — код короче
        bool sharedEpi = false;
        JVec<size_t> epiJumps;

        // безусловный переход на уже выданное слово target (назад)
        void BTo(size_t target) { I(0x14000000u | ((uint32_t)((int32_t)target - (int32_t)Pos()) & 0x03FFFFFFu)); }

        // общие подпрограммы 64-битного JIT (вне буфера блоков; переход — через литерал: буфер больше ±128 МБ)
        const void* epiThunk = nullptr;
        const void* lookupThunk = nullptr;
        const void* lookupRegThunk = nullptr;           // то же, RIP целиком в X0 (RET, косвенные переходы)
        const void* reviveFill = nullptr;               // LookupTail: заполнение read64 для страницы кода (PcCpu::JitReviveFill)
        JVec<size_t> lookupRegSites;
        JVec<size_t> retrySites;                         // bl на общий retry-стаб (через переходник блока)
        // компактные хвосты сцепки (64 бита): bl на общий хвост, его ячейка сначала ведёт в «выход несвязанного»
        const void* chainThunkC = nullptr;
        const void* chainThunkU = nullptr;
        const void* unlinkC = nullptr;
        const void* unlinkU = nullptr;
        JVec<size_t> chainSitesC, chainSitesU;
        JVec<std::pair<size_t, const void*>> slotsAbs;   // ячейка -> начальный адрес (общая подпрограмма)
        bool islandMode = false;                         // общие подпрограммы есть в островках буфера (см. JitState)
        bool tso = false;                                // SMP: барьеры памяти вокруг обращений (Host64)
        JVec<std::pair<size_t, const void*>> farSites;   // островки: место b/bl -> подпрограмма (адрес в основной копии)
        const void* failThunk = nullptr;
        const void* retryThunk = nullptr;   // общий стаб «заполнить кэш страниц и повторить» (64-битный JIT)
        // проверка кэша страниц read64/write64 общей подпрограммой (64-битный JIT): [запись * 5 + log2(размер)], размеры 1..16
        const void* hostThunks[10] = {};
        JVec<size_t> hostSites[10];
        // сборка EFLAGS (BuildFlags + MergeFlags) общей подпрограммой (64-битный JIT): 0 логика, 1 сложение, 2 вычитание, 3 INC/DEC
        const void* flagThunks[4] = {};
        JVec<size_t> flagSites[4];

        void JumpFar(const void* p) { I(0x58000050u); I(0xD61F0200u); Quad((uint64_t)(uintptr_t)p); }      // ldr x16, #8; br x16

        // переходники в конце блока (useVeneers): места внутри блока — короткий b/bl на них
        bool useVeneers = false;
        // переходники (слово ldr x16 и цель): при копировании блока на место — прямой b, если цель в ±128 МБ
        JVec<std::pair<size_t, const void*>> veneers;
        JVec<size_t> epiSites, lookupSites, failSites;

        // «интерпретатор из блока» через переходник: W9 — RIP команды, W10 — длина | номер в блоке << 8, затем bl.
        // Параметры в регистрах, а не в потоке кода: возврат — обычный ret на bl + 4 (предсказывается стеком
        // возвратов процессора), и нет чтения данных из строки кода (промах L1D)
        void FailCall(uint32_t ip, uint32_t len, uint32_t n)
        {
            MovW(9, ip);
            MovW(10, (len & 0xFF) | ((n & 0xFFFF) << 8));
            failSites.push_back(Pos());
            I(0x94000000u);                                                         // bl переходник
        }

        // отладка: DIMOBOX_STOPCHECK=1 — проверять jitStop на выходах и в 64 битах, как раньше
        static bool KeepStopCheck() { static const bool v = []() { char* e = nullptr; size_t len = 0; _dupenv_s(&e, &len, "DIMOBOX_STOPCHECK"); bool r = e != nullptr; free(e); return r; }(); return v; }

        void FinishVeneers()
        {
            auto emit = [&](JVec<size_t>& sites, const void* target)
            {
                if (sites.empty()) return;

                // островки: переходник не нужен — после размещения bl/b на ближайшую копию подпрограммы
                if (islandMode)
                {
                    for (size_t s : sites) farSites.push_back({ s, target });
                    sites.clear();
                    return;
                }

                size_t at = Pos();
                veneers.push_back({ at, target });
                JumpFar(target);
                for (size_t s : sites) w[s] |= (uint32_t)(at - s) & 0x03FFFFFFu;
                sites.clear();
            };

            // выход через таблицу быстрых переходов — своя копия в каждом блоке (не общая подпрограмма): br на
            // найденный блок у каждого блока свой, и предсказатель переходов процессора помнит его цели (RET,
            // косвенные переходы). Промах копии уходит в эпилог (epiSites — выдаются ниже).
            // Только с DIMOBOX_BLOCKLOOKUP=1: на загрузке Win10 (SD732G) не быстрее — код блоков крупнее
            static const bool sharedLookup = []() { char* v = nullptr; size_t len = 0; _dupenv_s(&v, &len, "DIMOBOX_BLOCKLOOKUP"); bool r = v == nullptr; free(v); return r; }();

            if (!lookupSites.empty() && longRegs && !sharedLookup)
            {
                size_t at = Pos();
                for (size_t s : lookupSites) w[s] |= (uint32_t)(at - s) & 0x03FFFFFFu;
                lookupSites.clear();
                SubBudgetReg(10);
                LookupTail(true, SigLong);
            }

            emit(lookupSites, lookupThunk);
            emit(lookupRegSites, lookupRegThunk);
            emit(retrySites, retryThunk);
            for (int i = 0; i < 10; i++) emit(hostSites[i], hostThunks[i]);
            for (int i = 0; i < 4; i++) emit(flagSites[i], flagThunks[i]);
            emit(chainSitesC, chainThunkC);
            emit(chainSitesU, chainThunkU);
            emit(epiSites, epiThunk);
            emit(failSites, failThunk);
        }
        void CallFar(const void* p) { I(0x58000050u); I(0x14000003u); Quad((uint64_t)(uintptr_t)p); I(0xD63F0200u); }   // ldr x16, #8; b #12; blr x16

        void SubBudgetReg(int r)
        {
            Field(0, 9, budgetOff);
            Subs(9, 9, r);
            Field(1, 9, budgetOff);
        }

        void Epilogue()
        {
            if (epiThunk)
            {
                if (useVeneers) { epiSites.push_back(Pos()); I(0x14000000u); }
                else JumpFar(epiThunk);
                return;
            }

            if (sharedEpi)
            {
                epiJumps.push_back(B());
                return;
            }

            EpilogueBody();
        }

        void FinishEpilogue()
        {
            if (epiJumps.empty())
            {
                return;
            }

            for (size_t j : epiJumps)
            {
                Patch(j);
            }

            epiJumps.clear();
            EpilogueBody();
        }

        void EpilogueBody()
        {
            SpillRegs();
            I(0xA9420000u | (28u << 10) | (31u << 5) | 27u);   // ldp x27, x28, [sp, #32]
            I(0xA9410000u | (26u << 10) | (31u << 5) | 25u);   // ldp x25, x26, [sp, #16]
            I(0xA8C30000u | (24u << 10) | (31u << 5) | 23u);   // ldp x23, x24, [sp], #48
            I(0xA9425BF5u);         // ldp x21, x22, [sp, #32]
            I(0xA94153F3u);         // ldp x19, x20, [sp, #16]
            I(0xA8C37BFDu);         // ldp x29, x30, [sp], #48
            I(0xD65F03C0u);         // ret
        }

        void SubBudget(uint32_t n)
        {
            Field(0, 9, budgetOff);
            if (n < 4096) I(0x71000000u | (n << 10) | (9u << 5) | 9u);     // subs w9, w9, #n
            else { MovW(10, n); Subs(9, 9, 10); }
            Field(1, 9, budgetOff);
        }

        void Exit(uint32_t n)
        {
            SubBudget(n);
            MovW(0, 0);
            Epilogue();
        }

        void ExitAt(uint32_t eip, uint32_t n)
        {
            MovW(9, eip);
            Field(1, 9, eipOff);
            Exit(n);
        }

        // выход в следующий блок через таблицу быстрых переходов (PcCpu::jitFastTable), если там есть блок
        // с этим EIP (и ripHigh в 64 битах) для того же режима sig, кольца и эпохи отображения; иначе — в диспетчер.
        // EIP (и ripHigh) уже записаны в PcCpu
        void LookupExit(uint32_t n, bool longMode, uint32_t sig)
        {
            if (lookupThunk && longMode)
            {
                MovW(10, n);

                // общий поиск вызывается как подпрограмма и возвращает адрес блока в X16, а br — свой в каждом месте выхода:
                // предсказатель косвенных переходов помнит цели по месту (общий br промахивался почти всегда, ~7 млн раз в
                // секунду), возврат предсказывает стек адресов. Отладка: DIMOBOX_NOBLBR=1
                if (useVeneers && !NoBlBr())
                {
                    lookupSites.push_back(Pos());
                    I(0x94000000u);     // bl
                    I(0xD61F0200u);     // br x16
                    return;
                }

                if (useVeneers) { lookupSites.push_back(Pos()); I(0x14000000u); }
                else JumpFar(lookupThunk);
                return;
            }

            SubBudget(n);
            LookupTail(longMode, sig);
        }

        // остаток LookupExit после вычета бюджета (флаги — от subs бюджета)
        // поиск как подпрограмма: при попадании ret с адресом в X16 (X30 — место вызова), при промахе — эпилог
        bool lookupRet = false;
        static bool NoBlBr() { static const bool v = []() { char* e = nullptr; size_t len = 0; _dupenv_s(&e, &len, "DIMOBOX_NOBLBR"); bool r = e != nullptr; free(e); return r; }(); return v; }

        // fromX0 (только 64 бита): RIP в X0; EIP в память — лишь при промахе (сцепленному блоку он не нужен), ripHigh — всегда:
        // его читают запасные пути блока
        void LookupTail(bool longMode, uint32_t sig, bool fromX0 = false)
        {
            // временные: в 64-битном режиме X14/X15 — кэш RSI/RDI (при промахе дальше эпилог выгружает их), берём X7/X3
            const int ra = longRegs ? 7 : 14;
            const int rb = longRegs ? 3 : 15;
            const uint32_t ua = (uint32_t)ra, ub = (uint32_t)rb;

            size_t over = BCond(LE);
            size_t stop = 0;

            // jitStop обнуляет и бюджет (PcCpu::JitRequestStop) — в 64 битах отдельная проверка не нужна
            if (!longMode || !longRegs || KeepStopCheck())
            {
                Field(2, 10, stopOff);
                stop = Cbnz(10);
            }

            // ячейка: (страница & FFF) << 8 | ((eip >> 2) ^ (eip >> 8)) & 255 — как PcCpu::JitFastIndex
            if (fromX0)
            {
                Mov(11, 0);
                I(0xD360FC00u | (12u));                                         // lsr x12, x0, #32
                Field(1, 12, ripHighOff);
            }
            else
            {
                Field(0, 11, eipOff);

                if (longMode) Field(0, 12, ripHighOff);
                else MovW(12, 0);                                               // плоский 32-бит: база CS = 0
            }

            Lsr(13, 11, 12);
            I(0x4A400000u | (11u << 16) | (24u << 10) | (13u << 5) | 13u);    // eor w13, w13, w11, lsr #24
            Ubfx(13, 13, 0, PcCpu::jitFastPageBits);
            Lsl(13, 13, 8);
            I(0x4A400000u | (11u << 16) | (8u << 10) | (11u << 5) | ub);      // eor w15, w11, w11, lsr #8
            Ubfx(rb, rb, 0, 8);
            Orr(13, 13, rb);
            Field(6, ra, fastOff);
            AddX(ra, ra, 13, 5);                                                // запись: 32 байта
            Reg3(0xAA000000u, 16, 11, 12, 32);                                  // orr x16, x11, x12, lsl #32
            I(0xF9400000u | (ua << 5) | ub);                                  // ldr x15, [x14]: eip | high
            Reg3(0xEB000000u, 31, rb, 16);                                      // cmp x15, x16
            size_t miss = BCond(NE);
            Field(0, rb, epochOff);

            if (longMode)
            {
                // нижняя половина адресов (бит 31 ripHigh = 0) — пользовательская эпоха
                Field(0, 9, userEpochOff);
                I(0x72000000u | (1u << 16) | (12u << 5) | 31u);                    // tst w12, #0x80000000
                I(0x1A800000u | (ub << 16) | (0u << 12) | (9u << 5) | ub);       // csel w15, w9, w15, eq
            }

            Field(0, 16, cplOff);
            MovW(13, sig << 8);
            Orr(16, 16, 13);                                                    // кольцо | режим << 8
            Reg3(0xAA000000u, rb, rb, 16, 32);
            I(0xF9400000u | (1u << 10) | (ua << 5) | 16u);                     // ldr x16, [x14, #8]: эпоха | кольцо, режим
            Reg3(0xEB000000u, 31, 16, rb);
            size_t old = BCond(NE);
            I(0xF9400000u | (2u << 10) | (ua << 5) | 16u);                     // ldr x16, [x14, #16]: код
            I(lookupRet ? 0xD65F03C0u : 0xD61F0200u);                           // ret или br x16

            // 64 бита: эпоха устарела (смена CR3 — ~1000 раз в секунду, каждая гасит все ячейки кода пользователя),
            // а кольцо и режим те же — ячейка годна, если поколение кода не менялось и RIP по кэшу страниц read64
            // ведёт на тот же физический адрес (как проверка phys в JitRun). Тогда новая эпоха в ячейку и переход.
            // Отладка: DIMOBOX_NOREVIVE=1
            static const bool noRevive = []() { char* v = nullptr; size_t len = 0; _dupenv_s(&v, &len, "DIMOBOX_NOREVIVE"); bool r = v != nullptr; free(v); return r; }();
            JVec<size_t> revMiss;

            if (longMode && longRegs && ramBaseOff && !noRevive)
            {
                Patch(old);
                old = 0;
                Reg3(0xCA000000u, 9, 16, rb);                                   // eor x9, x16, x15: отличие
                I(0xD360FD29u);                                                 // lsr x9, x9, #32: кольцо, режим
                revMiss.push_back(Cbnz(9));
                Field(0, 9, codeGenOff);
                I(0xB9400000u | (7u << 10) | (ua << 5) | 13u);                 // ldr w13, [x14, #28]: поколение
                Subs(31, 9, 13);
                revMiss.push_back(BCond(NE));
                Reg3(0xAA000000u, 9, 11, 12, 32);                               // x9 = RIP
                uint32_t pb = (uint32_t)__builtin_ctz((unsigned)PcCpu::HostPages64);
                I(0xD3400000u | (((12u + pb - 1) & 63) << 10) | (12u << 16) | (9u << 5) | 10u);  // ubfx x10, x9, #12, #pb
                AddX(10, 22, 10, 4);                                            // &read64[индекс]
                I(0x8B400000u | (9u << 16) | (12u << 10) | (21u << 5) | 13u);  // add x13, x21, x9, lsr #12: тег
                I(0xA9400000u | (4u << 10) | (10u << 5) | 5u);                 // ldp x5, x4, [x10]
                Reg3(0xEB000000u, 31, 5, 13);
                size_t tagMiss = BCond(NE);
                Reg3(0x8B000000u, 4, 4, 9);                                     // add x4, x4, x9: байт кода в хосте
                I(0xB9400000u | (6u << 10) | (ua << 5) | 5u);                  // ldr w5, [x14, #24]: phys
                Field(6, 6, ramBaseOff);
                Reg3(0x8B000000u, 5, 6, 5);                                     // add x5, x6, x5
                Reg3(0xEB000000u, 31, 4, 5);
                revMiss.push_back(BCond(NE));
                I(0xB9000000u | (2u << 10) | (ua << 5) | ub);                  // str w15, [x14, #8]: новая эпоха
                I(0xF9400000u | (2u << 10) | (ua << 5) | 16u);                 // ldr x16, [x14, #16]
                I(lookupRet ? 0xD65F03C0u : 0xD61F0200u);                       // ret или br x16

                // страницы кода нет в кэше read64 (после смены CR3 он пуст): заполнить вызовом C++ и проверить ещё раз —
                // без выхода в диспетчер (раньше это ~40% всех заходов в JitRun). Отладка: DIMOBOX_NOREVIVEFILL=1
                if (reviveFill)
                {
                    Patch(tagMiss);
                    auto stp = [&](int r1, int r2, int o) { I(0xA9000000u | ((uint32_t)(o / 8) << 15) | ((uint32_t)r2 << 10) | (31u << 5) | (uint32_t)r1); };
                    auto ldp = [&](int r1, int r2, int o) { I(0xA9400000u | ((uint32_t)(o / 8) << 15) | ((uint32_t)r2 << 10) | (31u << 5) | (uint32_t)r1); };
                    I(0xD10103FFu);                                             // sub sp, sp, #64
                    stp(0, rb, 0);
                    stp(ra, 11, 16);
                    stp(12, 14, 32);
                    stp(15, 30, 48);
                    I(0xAA1303E0u);                                             // mov x0, x19
                    I(0xAA0903E1u);                                             // mov x1, x9: RIP
                    CallFar(reviveFill);
                    I(0x2A0003E9u);                                             // mov w9, w0
                    ldp(0, rb, 0);
                    ldp(ra, 11, 16);
                    ldp(12, 14, 32);
                    ldp(15, 30, 48);
                    I(0x910103FFu);                                             // add sp, sp, #64
                    revMiss.push_back(Cbnz(9));
                    Reg3(0xAA000000u, 9, 11, 12, 32);                           // x9 = RIP
                    I(0xD3400000u | (((12u + pb - 1) & 63) << 10) | (12u << 16) | (9u << 5) | 10u);
                    AddX(10, 22, 10, 4);
                    I(0x8B400000u | (9u << 16) | (12u << 10) | (21u << 5) | 13u);
                    I(0xA9400000u | (4u << 10) | (10u << 5) | 5u);             // ldp x5, x4, [x10]
                    Reg3(0xEB000000u, 31, 5, 13);
                    revMiss.push_back(BCond(NE));
                    Reg3(0x8B000000u, 4, 4, 9);
                    I(0xB9400000u | (6u << 10) | (ua << 5) | 5u);
                    Field(6, 6, ramBaseOff);
                    Reg3(0x8B000000u, 5, 6, 5);
                    Reg3(0xEB000000u, 31, 4, 5);
                    revMiss.push_back(BCond(NE));
                    I(0xB9000000u | (2u << 10) | (ua << 5) | ub);
                    I(0xF9400000u | (2u << 10) | (ua << 5) | 16u);
                    I(lookupRet ? 0xD65F03C0u : 0xD61F0200u);
                }
                else
                {
                    revMiss.push_back(tagMiss);
                }
            }

            if (fromX0)
            {
                // промах после поиска: ripHigh уже записан
                Patch(miss);
                if (old) Patch(old);
                for (size_t r : revMiss) Patch(r);
                Field(1, 0, eipOff);
                MovW(0, 0);
                Epilogue();
                // бюджет кончился или остановка: поиска не было
                Patch(over);
                if (stop) Patch(stop);
                Field(1, 0, eipOff);
                I(0xD360FC00u | 9u);                                            // lsr x9, x0, #32
                Field(1, 9, ripHighOff);
                MovW(0, 0);
                Epilogue();
                return;
            }

            Patch(over);
            if (stop) Patch(stop);
            Patch(miss);
            if (old) Patch(old);
            for (size_t r : revMiss) Patch(r);
            MovW(0, 0);
            Epilogue();
        }

        // EIP — в W0; плоский 32-битный режим: дальше через таблицу быстрых переходов
        void ExitReg(uint32_t n)
        {
            Field(1, 0, eipOff);
            LookupExit(n, false, flatSig);
        }

        void FaultExit(uint32_t eip, uint32_t n)
        {
            MovW(9, eip);
            Field(1, 9, faultEipOff);
            SubBudget(n);
            MovW(0, 0x10000);
            Epilogue();
        }

        // вызов f(PcCpu*) -> W0
        // общая подпрограмма вызова f (выгрузка и загрузка кэша регистров внутри неё)
        const void* stepFn = nullptr;
        const void* stepThunk = nullptr;

        void Call(const void* f)
        {
            if (stepThunk && f == stepFn)
            {
                I(0x58000050u);         // ldr x16, #8
                I(0x14000003u);         // b #12
                Quad((uint64_t)(uintptr_t)stepThunk);
                I(0xD63F0200u);         // blr x16
                return;
            }

            SpillRegs();
            I(0xAA1303E0u);         // mov x0, x19
            I(0x58000050u);         // ldr x16, #8
            I(0x14000003u);         // b #12
            Quad((uint64_t)(uintptr_t)f);
            I(0xD63F0200u);         // blr x16
            FillRegs();
        }

        // переход на известный адрес той же страницы: сразу в следующий блок, если он готов и бюджет есть
        void ChainExit(uint32_t eip, uint32_t n, bool forward = false)
        {
            // переход вперёд в той же странице: цикла без перехода назад или выхода через таблицу не будет — в основном пути
            // один b, без счёта бюджета (ldr, subs, str, b.le: четыре команды и запись в память на каждый такой выход).
            // Команды этого блока в счётчик не попадут: «скорость MIPS» покажет немного меньше настоящей. Отладка: DIMOBOX_NOFWD=1
            static const bool noForward = []() { char* e = nullptr; size_t len = 0; _dupenv_s(&e, &len, "DIMOBOX_NOFWD"); bool r = e != nullptr; free(e); return r; }();

            if (forward && !noForward && splitExits && longRegs && !KeepStopCheck())
            {
                size_t hot = B();
                chainTails.push_back({ eip, 0, hot, n ? n : 1 });
                return;
            }

            // 64 бита: в основном пути только бюджет и переход; EIP пишет холодная часть (сцепленному блоку он не нужен:
            // каждый выход и запасной путь задают RIP сами)
            if (splitExits && longRegs && !KeepStopCheck())
            {
                SubBudget(n);
                size_t over = BCond(LE);
                size_t hot = B();
                chainTails.push_back({ eip, over, hot, 0 });
                return;
            }

            MovW(9, eip);
            Field(1, 9, eipOff);
            SubBudget(n);
            size_t over = BCond(LE);
            size_t stop = 0;

            if (!longRegs || KeepStopCheck())
            {
                Field(2, 10, stopOff);
                stop = Cbnz(10);
            }

            // ячейка — по 8-байтной границе: ldr x16, slot; br x16
            size_t ldr = Pos();
            I(0x58000010u);
            I(0xD61F0200u);         // br x16

            Patch(over);
            if (stop) Patch(stop);

            size_t exitPos = Pos();
            I(0x10000009u);         // adr x9, slot (смещение — ниже)
            Field(7, 9, lastSlotOff);
            MovW(0, 0);
            Epilogue();

            if (Pos() & 1)
            {
                I(0xD503201Fu);     // nop
            }

            size_t slot = Pos();
            Quad(0);
            // за ячейкой — расстояние до ldr в байтах: при сцеплении JitRun заменит ldr прямым b (без загрузки адреса)
            Quad((uint64_t)(slot - ldr) * 4);

            w[ldr] |= ((uint32_t)(slot - ldr) & 0x7FFFFu) << 5;
            w[exitPos] |= ((uint32_t)(slot - exitPos) & 0x7FFFFu) << 5;      // adr x9, slot

            slots.push_back({ slot, exitPos });
        }

        // ---- флаги ----
        // W5 (новые флаги) -> EFLAGS под маской mask
        void MergeFlags(uint32_t mask)
        {
            if (FlagsInReg())
            {
                MovW(8, mask);
                Bic(29, 29, 8);
                Orr(29, 29, 5);
                return;
            }

            Field(0, 7, eflagsOff);
            MovW(8, mask);
            Bic(7, 7, 8);
            Orr(7, 7, 5);
            Field(1, 7, eflagsOff);
        }

        // флаги после операции ARM; результат (нулевое расширение) — в W0, исходные операнды — W12 (a), W1 (b)
        // carry: 0 — CF = 0, 1 — CF = C (сложение), 2 — CF = !C (вычитание), 3 — CF не трогать
        // live — какие флаги нужны (маска EFLAGS; остальные не вычисляются, MergeFlags должен взять ту же маску)
        // отладка: DIMOBOX_NOFLAGTAB=1 — флаги через cset (как раньше)
        static bool NoFlagTab() { static const bool v = []() { char* e = nullptr; size_t len = 0; _dupenv_s(&e, &len, "DIMOBOX_NOFLAGTAB"); bool r = e != nullptr; free(e); return r; }(); return v; }

        // вид общей подпрограммы сборки флагов (flagThunks) или -1
        static int FlagKind(int carry, bool overflow, bool aux, uint32_t merge)
        {
            if (carry == 0 && !overflow && !aux && merge == 0x8D5) return 0;
            if (carry == 1 && overflow && aux && merge == 0x8D5) return 1;
            if (carry == 2 && overflow && aux && merge == 0x8D5) return 2;
            if (carry == 3 && overflow && aux && merge == 0x8D4) return 3;
            return -1;
        }

        // BuildFlags + MergeFlags. Все флаги нужны — bl на общую подпрограмму (те же команды; NZCV не меняет,
        // портит X30): в блоке 1 команда вместо ~15, код короче — меньше промахов кэша команд на телефоне
        void FlagsMerge(int carry, bool overflow, bool aux, uint32_t live, uint32_t merge)
        {
            int k = FlagKind(carry, overflow, aux, merge);

            if (k >= 0 && useVeneers && flagThunks[k] && FlagsInReg() && !NoFlagTab())
            {
                flagSites[k].push_back(Pos());
                I(0x94000000u);                                                     // bl
                return;
            }

            BuildFlags(carry, overflow, aux, live);
            MergeFlags(merge);
        }

        void BuildFlags(int carry, bool overflow, bool aux, uint32_t live = 0x8D5)
        {
            uint32_t need = 0x0C0 | (carry != 3 ? 0x001 : 0) | (overflow ? 0x800 : 0);

            if (FlagsInReg() && (live & need) == need && !NoFlagTab())
            {
                // NZCV одной командой и таблица за чётностью: CF ZF SF OF
                I(0xD53B4200u | 6u);                                                // mrs x6, nzcv
                Lsr(6, 6, 28);
                uint32_t at = 256 + (uint32_t)((carry * 2 + (overflow ? 1 : 0)) * 32);

                if (ParityX22())
                {
                    AddX(9, 22, 6, 1);                                              // x9 = x22 + nzcv * 2
                    int32_t d = (int32_t)at - 512;                                  // -256..-32
                    I(0x78400000u | (((uint32_t)d & 0x1FFu) << 12) | (9u << 5) | 5u);   // ldurh w5, [x9, #d]
                }
                else
                {
                    AddX(9, 20, 6, 1);                                              // x9 = x20 + nzcv * 2
                    I(0x79400000u | ((at / 2) << 10) | (9u << 5) | 5u);             // ldrh w5, [x9, #at]
                }
            }
            else
            {
            if (carry == 1 && (live & 0x001)) Cset(5, CS);
            else if (carry == 2 && (live & 0x001)) Cset(5, CC);
            else MovW(5, 0);

            if (live & 0x040) { Cset(6, EQ); Orr(5, 5, 6, 6); }
            if (live & 0x080) { Cset(6, MI); Orr(5, 5, 6, 7); }
            if (overflow && (live & 0x800)) { Cset(6, VS); Orr(5, 5, 6, 11); }
            }

            if (live & 0x004)
            {
                Ubfx(6, 0, 0, 8);                                       // PF по младшему байту
                LoadParity6();
                Orr(5, 5, 6, 2);
            }

            if (aux && (live & 0x010))
            {
                Eor(6, 12, 1);
                Eor(6, 6, 0);
                Ubfx(6, 6, 4, 1);
                Orr(5, 5, 6, 4);
            }
        }

        // условие x86 cc по EFLAGS гостя -> W6 (0/1, без учёта младшего бита cc — отрицания)
        void Condition(int cc)
        {
            if (FlagsInReg()) Mov(7, 29); else Field(0, 7, eflagsOff);

            switch (cc >> 1)
            {
            case 0: Ubfx(6, 7, 11, 1); break;                                       // O
            case 1: Ubfx(6, 7, 0, 1); break;                                        // B
            case 2: Ubfx(6, 7, 6, 1); break;                                        // Z
            case 3: Ubfx(6, 7, 0, 1); Ubfx(9, 7, 6, 1); Orr(6, 6, 9); break;       // BE
            case 4: Ubfx(6, 7, 7, 1); break;                                        // S
            case 5: Ubfx(6, 7, 2, 1); break;                                        // P
            case 6: Ubfx(6, 7, 7, 1); Ubfx(9, 7, 11, 1); Eor(6, 6, 9); break;      // L
            default: Ubfx(6, 7, 7, 1); Ubfx(9, 7, 11, 1); Eor(6, 6, 9); Ubfx(9, 7, 6, 1); Orr(6, 6, 9); break;    // LE
            }
        }

        // ---- память (плоская): линейный адрес в W2 -> указатель хоста в X4; иначе переход в fail ----
        void Host(bool write, int bytes, JVec<size_t>& fail)
        {
            // X22 = &readPages[0] (пролог), writePages — сразу за ним (+8 КБ); X21 бит 63 — кольцо 3 (CPL внутри
            // цепочки блоков не меняется: смена кольца — только через интерпретатор, вне блока)
            Lsr(9, 2, 12);                                          // страница

            // ниже 64 КБ — интерпретатору (нижняя граница сегмента данных Windows 9x); в режиме совместимости
            // нижняя граница сегментов блока — 0 (PcCpu::JitRun), проверка не нужна
            if (!(flatSig & SigCompat))
            {
                CmpImm(9, 16);
                fail.push_back(BCond(CC));
            }
            Ubfx(10, 9, 0, HostPageBits());                         // & (HostPages - 1)
            AddX(10, 22, 10, 4);                                    // x10 = &readPages[index]
            if (write) HostWriteTable(10);                          // writePages — сразу за readPages
            AddImm(9, 9, 1);                                        // тег = страница + 1
            I(0xAA400000u | (21u << 16) | (32u << 10) | (9u << 5) | 9u);    // orr x9, x9, x21, lsr #32: бит 31 — кольцо 3
            I(0xB9400000u | (10u << 5) | 11u);                      // ldr w11, [x10]
            Subs(31, 11, 9);
            fail.push_back(BCond(NE));

            Ubfx(12, 2, 0, 12);                                     // смещение в странице

            if (bytes > 1)
            {
                CmpImm(12, (uint32_t)(0x1000 - bytes));
                fail.push_back(BCond(HI));
            }

            I(0xF9400000u | (1u << 10) | (10u << 5) | 4u);          // ldr x4, [x10, #8]
            AddX(4, 4, 12);
        }

        // размер кэша страниц readPages/writePages (PcCpu::HostPages): бит номера страницы в индексе
        static int HostPageBits() { int b = 0; while ((1 << b) < PcCpu::HostPages) b++; return b; }

        // x = &readPages[i] -> &writePages[i] (таблица записи лежит сразу за таблицей чтения)
        void HostWriteTable(int x)
        {
            const uint32_t delta = (uint32_t)PcCpu::HostPages * 16u;
            I(0x91400000u | ((delta >> 12) << 10) | ((uint32_t)x << 5) | (uint32_t)x);     // add x, x, #delta, lsl #12
        }

        // то же для адреса, известного при переводе (глобальные переменные: mov eax, [12345678h]): страница, ячейка
        // кэша и проверка границы страницы — константы; W2 уже содержит адрес (его берут пути отказа)
        void HostConst(bool write, int bytes, uint32_t addr, JVec<size_t>& fail)
        {
            uint32_t page = addr >> 12, off = addr & 0xFFF;

            if (page < 16 || off > 0x1000u - (uint32_t)bytes)
            {
                Host(write, bytes, fail);
                return;
            }

            const uint32_t extra = write ? (uint32_t)PcCpu::HostPages * 16u : 0u;

            MovW(10, (page & (uint32_t)(PcCpu::HostPages - 1)) * 16 + extra);
            AddX(10, 22, 10);                                       // x10 = &readPages[index] (или writePages)
            MovW(9, page + 1);
            I(0xAA400000u | (21u << 16) | (32u << 10) | (9u << 5) | 9u);    // orr x9, x9, x21, lsr #32: бит 31 — кольцо 3
            I(0xB9400000u | (10u << 5) | 11u);                      // ldr w11, [x10]
            Subs(31, 11, 9);
            fail.push_back(BCond(NE));
            I(0xF9400000u | (1u << 10) | (10u << 5) | 4u);          // ldr x4, [x10, #8]

            if (off)
            {
                I(0x91000000u | (off << 10) | (4u << 5) | 4u);              // add x4, x4, #off
            }
        }

        // [X4] <-> W(rt)
        void LoadHost(int rt, int bits) { I((bits == 32 ? 0xB9400000u : (bits == 16 ? 0x79400000u : 0x39400000u)) | (4u << 5) | (uint32_t)rt); }
        void StoreHost(int rt, int bits) { I((bits == 32 ? 0xB9000000u : (bits == 16 ? 0x79000000u : 0x39000000u)) | (4u << 5) | (uint32_t)rt); }
    };
}


namespace
{
    // отладка: DIMOBOX_NOLONG16=1 — 16-битная арифметика 64-битного кода интерпретатором
    bool NoLong16()
    {
        static const bool on = []() { char* v = nullptr; size_t len = 0; _dupenv_s(&v, &len, "DIMOBOX_NOLONG16"); bool r = v != nullptr; free(v); return r; }();
        return on;
    }
}


#include "PcJitA64Long.inc"


namespace
{
    // отладка: DIMOBOX_OFFOPS=маска — выключить новые родные команды: 1 — 16-битная арифметика (66h), 2 — сдвиги на CL,
    // 4 — XCHG, 8 — CDQ/CWDE, 16 — пропуск флагов у сдвигов на константу
    uint32_t OffOps()
    {
        static const uint32_t v = []() { char* s = nullptr; size_t len = 0; _dupenv_s(&s, &len, "DIMOBOX_OFFOPS"); uint32_t r = s ? strtoul(s, nullptr, 0) : 0; free(s); return r; }();
        return v;
    }

    // отладка: DIMOBOX_NOCOLD=1 — пути отката сразу за командой и эпилог в каждом выходе (как раньше)
    bool NoColdStubs()
    {
        static const bool on = []() { char* v = nullptr; size_t len = 0; _dupenv_s(&v, &len, "DIMOBOX_NOCOLD"); bool r = v != nullptr; free(v); return r; }();
        return on;
    }

    // отладка: DIMOBOX_NOFPUCHAIN=1 — каждая команда x87 заново готовит TOP и указатели
    bool NoFpuChain()
    {
        static const bool on = []() { char* v = nullptr; size_t len = 0; _dupenv_s(&v, &len, "DIMOBOX_NOFPUCHAIN"); bool r = v != nullptr; free(v); return r; }();
        return on;
    }

    // отладка: DIMOBOX_NOREGCACHE=1 — регистры гостя в памяти (без кэша W23..W28)
    bool NoRegCache()
    {
        static const bool on = []() { char* v = nullptr; size_t len = 0; _dupenv_s(&v, &len, "DIMOBOX_NOREGCACHE"); bool r = v != nullptr; free(v); return r; }();
        return on;
    }

    // команды MMX, которые генератор переводит в NEON (0F xx; для 71/72/73 — по полю reg байта ModRM)
    bool MmxNeon(uint8_t op2, uint8_t modrm)
    {
        int r = (modrm >> 3) & 7;

        switch (op2)
        {
        case 0xFC: case 0xFD: case 0xFE: case 0xF8: case 0xF9: case 0xFA:
        case 0xDC: case 0xDD: case 0xEC: case 0xED: case 0xD8: case 0xD9: case 0xE8: case 0xE9:
        case 0xD5: case 0xE5: case 0xF5: case 0xDB: case 0xDF: case 0xEB: case 0xEF:
        case 0x74: case 0x75: case 0x76: case 0x64: case 0x65: case 0x66:
        case 0x60: case 0x61: case 0x62: case 0x68: case 0x69: case 0x6A: case 0x6B: case 0x63: case 0x67:
        case 0x6E: case 0x7E: case 0x77:
            return true;
        case 0x71: case 0x72:
            return (modrm >> 6) == 3 && (r == 2 || r == 4 || r == 6);
        case 0x73:
            return (modrm >> 6) == 3 && (r == 2 || r == 6);
        default:
            return false;
        }
    }

    // простая целочисленная команда (первый байт после префиксов): ни в JIT, ни интерпретатором не меняет CR0, слово
    // состояния, TOP и теги x87 — проверки и знание тегов x87 переживают её (код игр: FLD; ADD EAX,4; DEC ESI; FMUL…)
    bool FpuNeutral(const uint8_t* p)
    {
        uint8_t op = p[0];

        if (op < 0x40) return op != 0x0F;
        if (op <= 0x5F) return true;                                        // INC/DEC/PUSH/POP r32
        if (op == 0x68 || op == 0x69 || op == 0x6A || op == 0x6B) return true;
        if (op >= 0x80 && op <= 0x8B) return true;
        if (op == 0x8D || (op >= 0x90 && op <= 0x99)) return true;
        if (op == 0xA8 || op == 0xA9 || (op >= 0xB0 && op <= 0xBF)) return true;
        if (op == 0xC0 || op == 0xC1 || op == 0xC6 || op == 0xC7 || (op >= 0xD0 && op <= 0xD3)) return true;
        if (op == 0xF6 || op == 0xF7 || op == 0xFE) return true;
        if (op == 0xFF) { int r = (p[1] >> 3) & 7; return r == 0 || r == 1 || r == 6; }

        if (op == 0x0F)
        {
            uint8_t o2 = p[1];
            return o2 == 0xB6 || o2 == 0xB7 || o2 == 0xBE || o2 == 0xBF || o2 == 0xAF || (o2 >= 0x40 && o2 <= 0x4F) ||
                (o2 >= 0x90 && o2 <= 0x9F) || o2 == 0xA3 || o2 == 0xAB || o2 == 0xB3 || o2 == 0xBB || o2 == 0xBA;
        }

        return false;
    }

    // отладка: DIMOBOX_NOFPUKNOWN=1 — без знания тегов x87 между командами (каждая проверяет всё заново)
    bool NoFpuKnown()
    {
        static const bool on = []() { char* v = nullptr; size_t len = 0; _dupenv_s(&v, &len, "DIMOBOX_NOFPUKNOWN"); bool r = v != nullptr; free(v); return r; }();
        return on;
    }

    // отладка: DIMOBOX_NOMMXJIT=1 — MOVQ MMX интерпретатором
    bool NoMmxJit()
    {
        static const bool on = []() { char* v = nullptr; size_t len = 0; _dupenv_s(&v, &len, "DIMOBOX_NOMMXJIT"); bool r = v != nullptr; free(v); return r; }();
        return on;
    }
}


// SMP: временная память компилятора (арена, wPool, память анализа флагов) и общие подпрограммы — одни на процесс,
// поэтому переводят блоки процессоры по очереди (при одном процессоре блокировка не берётся)
static std::mutex gJitCompileLock;

uint8_t* PcCpu::JitCompile(uint32_t startEip, uint32_t lin, const uint8_t* code, uint32_t sig)
{
    std::unique_lock<std::mutex> compileGuard(gJitCompileLock, std::defer_lock);

    if (smp)
    {
        compileGuard.lock();
    }

    // временные векторы прошлого перевода больше никому не нужны
    JitArenaReset();

    if (sig == SigLong)
    {
        return JitCompile64(startEip, lin, code);
    }

    // 16-битный и сегментный код — свой генератор (PcJitA64Seg.inc)
    if (!IsFlat32(sig))
    {
        return !(sig & SigCompat) && JitSegSig(sig) ? JitCompileSeg(startEip, lin, code, sig) : nullptr;
    }

    A64 a;
    a.w.reserve(8192);

    auto off = [&](const void* p) { return (int32_t)((const uint8_t*)p - (const uint8_t*)this); };

    a.gOff = off(&g[0]);
    // кэш регистров: смещения g[] должны помещаться в одну команду ldr/str (иначе длина пролога другая)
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
    // режим совместимости: ячейки быстрых переходов — с пользовательской эпохой (как в PcCpu::JitRun)
    a.epochOff = off((sig & SigCompat) ? &jitUserEpoch : &jitEpoch);
    a.flatSig = sig;
    a.fastOff = off(&jitFastTable);
    a.ripHighOff = off(&ripHigh);

    // X22 — таблица кэша страниц; writePages лежит сразу за readPages (см. Host)
    static_assert(sizeof(HostPage) == 16, "HostPage");
    a.hostTableOff = a.readPagesOff;

    if (a.writePagesOff != a.readPagesOff + HostPages * 16)
    {
        return nullptr;
    }

    const void* step = (const void*)&PcCpu::JitStep;

    a.Prologue(Parity.v);

    uint32_t csBase = lin - startEip;
    uint32_t pageStart = lin & ~0xFFFu;
    uint32_t pos = lin & 0xFFF;
    uint32_t count = 0;
    bool ended = false;

    // пути отката (редкие) — в конец блока, чтобы быстрый путь шёл подряд и кэш команд не забивался:
    // переходы fail, команда, продолжение (слово сразу за командой)
    struct ColdStub
    {
        JVec<size_t> fails;
        uint32_t ip = 0, n = 0, total = 0, slowStore = 0;
        bool endsBlock = false, fpuInsn = false;
        size_t resume = 0;
    };

    JVec<ColdStub> cold;
    bool coldStubs = !NoColdStubs();

    // предыдущая команда блока — родная x87: W5 = TOP, X3 = &st[0], X8 = &tag[0] уже готовы, проверки CR0.EM/TS и
    // отложенного исключения сделаны (блок линейный: между такими командами ничего другого не выполняется)
    bool fpuReady = false;

    // x87 по всему блоку: сбрасывается любой командой, кроме родной x87 и простой целочисленной (FpuNeutral).
    // fpuChecked — проверки CR0.EM/TS и отложенного исключения уже сделаны; fpuRel — сдвиг TOP от начала участка;
    // fpuKnown[(fpuRel + i) & 7] — тег ST(i): 0 — неизвестно, 1 — занят, 2 — занят и в памяти тег 0, 3 — пуст;
    // fpuDirty — прошлая команда x87 выполнена не родным кодом (интерпретатор мог изменить всё)
    bool fpuChecked = false;
    int fpuRel = 0;
    uint8_t fpuKnown[8] = {};
    bool fpuDirty = false;
    // в цепочке подряд идущих родных команд x87: значение ячейки (ключ) уже лежит в D16 + ключ
    bool fpuCachedD[8] = {};

    // предыдущая команда — CMP/SUB/TEST..., чьи флаги нужны только следующему условному переходу: он ветвится
    // прямо по флагам ARM (условие ARM; -1 — нет)
    int armCcCarry = -1;

    auto exitTo = [&](uint32_t target, uint32_t n)
    {
        if (((csBase + target) & ~0xFFFu) == pageStart)
        {
            a.ChainExit(target, n);
        }
        else
        {
            a.MovW(9, target);
            a.Field(1, 9, a.eipOff);
            a.LookupExit(n, false, sig);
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

    // хвост страницы: можно, если вся команда в ней (длину смотрим по байтам; за страницей — ОЗУ, читать безопасно)
    size_t tailHost = (size_t)(code - m.ram) + (0x1000 - (lin & 0xFFF));
    bool tailReadable = code >= m.ram && tailHost + 16 <= m.ramSize;

    while (!ended && count < 64)
    {
        if (pos + 15 > 0x1000)
        {
            uint32_t length = 0;

            if (!tailReadable || !SafeLength(code + (pos - (lin & 0xFFF)), length, false) || length == 0 || pos + length > 0x1000)
            {
                break;
            }
        }

        const uint8_t* start = code + (pos - (lin & 0xFFF));
        uint32_t ip = startEip + (pos - (lin & 0xFFF));
        uint32_t n = count;

        // префиксы: в плоском блоке DS/ES/SS-замены ничего не меняют; остальное — интерпретатору
        uint32_t k = 0;
        bool plain = true;
        bool op16 = false;
        bool bnd32 = false;
        bool segFs = false;

        while (k < 4 && (start[k] == 0x3E || start[k] == 0x26 || start[k] == 0x36 || start[k] == 0x66 || start[k] == 0x67 ||
            start[k] == 0xF0 || start[k] == 0xF2 || start[k] == 0xF3 || start[k] == 0x2E || start[k] == 0x64 || start[k] == 0x65))
        {
            if (start[k] == 0x66)
            {
                op16 = true;
            }
            else if (start[k] == 0xF2)
            {
                bnd32 = true;
            }
            else if (start[k] == 0x64 && !(OffOps() & 128))
            {
                segFs = true;
            }
            else if (!(start[k] == 0x3E || start[k] == 0x26 || start[k] == 0x36))
            {
                plain = false;
            }

            k++;
        }

        const uint8_t* p = start + k;
        uint8_t op = p[0];

        // F2 перед переходом, вызовом и RET — префикс BND (MPX), на выполнение не влияет; с другими командами — REPNE
        if (bnd32)
        {
            int sub = (p[1] >> 3) & 7;
            bool branch = (op >= 0x70 && op <= 0x7F) || op == 0xC3 || op == 0xC2 || op == 0xE8 || op == 0xE9 || op == 0xEB ||
                (op == 0x0F && p[1] >= 0x80 && p[1] <= 0x8F) || (op == 0xFF && (sub == 2 || sub == 4));

            if (!branch || op16) plain = false;
        }

        // FS: (KPCR ядра, TEB программ — в 32-битной Windows на каждом шагу): частые обращения — нативно, база и предел
        // сегмента читаются при выполнении (см. address)
        if (segFs && !(op == 0x8B || op == 0x89 || op == 0xA1 || op == 0xA3 || op == 0x85 || op == 0x3B || op == 0x39 ||
            op == 0x83 || op == 0x81 || op == 0xC7 || op == 0x03 || op == 0x2B || op == 0x33 || op == 0x0B || op == 0x23))
        {
            plain = false;
        }

        // 66h: пересылки, NOP и 16-битная арифметика (кроме ADC/SBB: перенос в сдвинутых операндах); остальное — интерпретатору
        if (op16)
        {
            int r16 = (p[1] >> 3) & 7;
            bool alu16 = op < 0x40 && (op & 7) < 6 && (op & 7) != 4 && (op >> 3) != 2 && (op >> 3) != 3;
            bool imm16 = (op == 0x81 || op == 0x83) && r16 != 2 && r16 != 3;

            if (OffOps() & 1)
            {
                alu16 = imm16 = false;
            }

            // C1/D1 — 16-битные сдвиги (программная отрисовка Half-Life: упаковка цвета 5:6:5, ~1 млн в секунду)
            bool shift16 = (op == 0xC1 || op == 0xD1) && r16 != 2 && r16 != 3 && !(OffOps() & 256);

            if (op != 0x89 && op != 0x8B && op != 0xC7 && op != 0x90 && !alu16 && !imm16 && !shift16 && !(op == 0x85 && !(OffOps() & 1)))
            {
                plain = false;
            }
        }

        // запись, которая может промахнуться мимо кэша страниц: W1 — значение, W2 — адрес (0 — нет)
        uint32_t slowStore = 0;

        // какие флаги этой команды кто-то прочитает (FlagsLiveAt: вперёд по коду и по ветвям переходов) — только их
        // и вычислять: ADD перед SBB/ADC — один CF, CMP перед JZ — один ZF; никто — ничего (полный расчёт и слияние
        // флагов — около 17 команд ARM)
        uint32_t flagsLive = 0x8D5;
        {
            uint32_t curLen = 0;

            if (SafeLength(start, curLen, false) && pos + curLen + 16 <= 0x1000)
            {
                static const bool allFlags = []() { char* v = nullptr; size_t len = 0; _dupenv_s(&v, &len, "DIMOBOX_ALLFLAGS"); bool b = v != nullptr; free(v); return b; }();

                if (!allFlags) flagsLive = FlagsLiveAt(start - pos, pos + curLen, 2);
            }

            // отладка: DIMOBOX_FLAGDBG=<eip> — что вернул разбор живости флагов для команды по этому адресу
            static const uint32_t dbgEip = []() { char* v = nullptr; size_t len = 0; _dupenv_s(&v, &len, "DIMOBOX_FLAGDBG"); uint32_t r = v ? strtoul(v, nullptr, 16) : 0; free(v); return r; }();

            if (dbgEip && ip == dbgEip)
            {
                std::printf("flagdbg %08X len %u pos %03X live %03X bytes", ip, curLen, pos, flagsLive);
                for (int i = 0; i < 16; i++) std::printf(" %02X", start[i]);
                std::printf("\n");
            }
        }
        bool flagsDead = flagsLive == 0;

        bool fpuWas = fpuReady;
        bool fpuInsn = false;
        fpuReady = false;

        {
            bool isX87 = op >= 0xD8 && op <= 0xDF;

            if (fpuDirty || NoFpuKnown() || !(isX87 || (plain && FpuNeutral(p))))
            {
                fpuChecked = false;
                fpuRel = 0;
                std::memset(fpuKnown, 0, sizeof(fpuKnown));
            }

            fpuDirty = isX87;       // снимается, если команду переведёт fpuNative
        }

        int armCcPrev = armCcCarry;
        armCcCarry = -1;

        // следующая команда — Jcc без префиксов в этой же странице и этом же блоке: её условие (иначе -1)
        int nextJcc = -1;
        {
            uint32_t curLen = 0;

            if (count + 2 < 64 && SafeLength(start, curLen, false) && pos + curLen + 16 <= 0x1000)
            {
                const uint8_t* q = start + curLen;
                uint32_t at = pos + curLen;
                int cc = -1;
                uint32_t jlen = 0;
                int32_t rel = 0;

                if (q[0] >= 0x70 && q[0] <= 0x7F) { cc = q[0] & 15; jlen = 2; rel = (int8_t)q[1]; }
                else if (q[0] == 0x0F && q[1] >= 0x80 && q[1] <= 0x8F) { cc = q[1] & 15; jlen = 6; std::memcpy(&rel, q + 2, 4); }

                // флаги не нужны никому после перехода (ни на одной из ветвей) — иначе их надо записать в EFLAGS
                int64_t target = (int64_t)at + jlen + rel;

                if (cc >= 0 && target >= 0 && target + 16 <= 0x1000 &&
                    FlagsLiveAt(start - pos, at + jlen, 1) == 0 && FlagsLiveAt(start - pos, (uint32_t)target, 1) == 0)
                {
                    nextJcc = cc;
                }
            }
        }
        uint32_t len = 0;
        bool native = false;
        bool endsBlock = false;
        JVec<size_t> fail;
        size_t mark = a.Pos();

        Operand o;
        int reg = 0;

        auto imm32 = [&](const uint8_t* q) { uint32_t v; std::memcpy(&v, q, 4); return v; };

        // 32-битное слово команды -> Wrd. На странице, которую уже сбрасывали записью в код (jitDynImm), — читать
        // из ОЗУ гостя при выполнении: программа сама подменяет адреса и константы в командах (программная
        // отрисовка Quake / Half-Life: R_Surf8Patch и др.), и блок остаётся верным без сброса
        auto word32 = [&](int rd, const uint8_t* q)
        {
            if (jitDynImm && q >= m.ram && q + 4 <= m.ram + m.ramSize)
            {
                a.MovX(rd, (uint64_t)(uintptr_t)q);
                a.I(0xB9400000u | ((uint32_t)rd << 5) | (uint32_t)rd);     // ldr wrd, [xrd]
                jitDynList.push_back((uint32_t)(q - m.ram));
            }
            else
            {
                a.MovW(rd, imm32(q));
            }
        };

        // адрес операнда известен при переводе (для hostAt): -1 — нет
        int64_t constAddr = -1;

        // смещение операнда -> W2 (32-битная адресация, сегмент плоский)
        auto addressOnly = [&]()
        {
            bool dynDisp = jitDynImm && o.dispAt && !o.ad16;

            constAddr = -1;

            if (o.base < 0 && o.index < 0)
            {
                if (dynDisp) word32(2, o.dispAt);
                else { a.MovW(2, (uint32_t)o.disp); constAddr = (uint32_t)o.disp; }
                return;
            }

            if (o.base >= 0) a.LoadReg(2, o.base, 32);
            else a.MovW(2, 0);

            if (o.index >= 0)
            {
                a.LoadReg(9, o.index, 32);
                a.Add(2, 2, 9, o.scale);
            }

            if (dynDisp)
            {
                word32(9, o.dispAt);
                a.Add(2, 2, 9);
            }
            else
            {
                a.AddConst(2, 2, o.disp);
            }
        };

        // с FS: смещение сверяется с пределом сегмента, в W2 — линейный адрес
        auto address = [&]()
        {
            addressOnly();

            if (segFs)
            {
                constAddr = -1;
                a.Field(2, 9, off(&seg[FS].valid));
                fail.push_back(a.Cbz(9));
                a.Field(0, 9, off(&seg[FS].limit));
                a.Subs(31, 2, 9);
                fail.push_back(a.BCond(HI));
                a.Field(0, 9, off(&seg[FS].base));
                a.Add(2, 2, 9);
            }
        };

        // указатель на память по адресу из address() -> X4 (сразу после address())
        auto hostAt = [&](bool write, int bytes)
        {
            if (constAddr >= 0) a.HostConst(write, bytes, (uint32_t)constAddr, fail);
            else a.Host(write, bytes, fail);
        };

        // r/m -> W0 (память: X4 — указатель)
        auto loadE = [&](int bits, bool write)
        {
            if (o.isReg)
            {
                a.LoadReg(0, o.reg, bits);
                return;
            }

            address();
            hostAt(write, bits / 8);
            a.LoadHost(0, bits);
        };

        auto storeE = [&](int bits)
        {
            if (o.isReg) a.StoreReg(o.reg, 0, bits);
            else a.StoreHost(0, bits);
        };

        // W0 <op> W1 -> W0 и флаги; store — записать результат в r/m (dst — 0: r/m, 1: регистр reg)
        // aluOp: 0 add, 1 or, 2 adc, 3 sbb, 4 and, 5 sub, 6 xor, 7 cmp
        auto alu = [&](int aluOp, int bits)
        {
            a.Mov(12, 0);

            int ra = 0, rb = 1;

            if (bits == 8 || bits == 16)
            {
                a.Lsl(10, 0, 32 - bits);
                a.Lsl(11, 1, 32 - bits);
                ra = 10;
                rb = 11;
            }

            if (aluOp == 2 || aluOp == 3)
            {
                // CF гостя -> C хоста (у SBB — инверсия)
                a.Field(0, 13, a.eflagsOff);
                a.Ubfx(13, 13, 0, 1);

                if (aluOp == 3)
                {
                    a.MovW(9, 1);
                    a.Eor(13, 13, 9);
                }

                a.CmpImm(13, 1);
            }

            switch (aluOp)
            {
            case 0: a.Adds(ra, ra, rb); break;
            case 1: a.Orr(ra, ra, rb); a.Tst(ra); break;
            case 2: a.Adcs(ra, ra, rb); break;
            case 3: a.Sbcs(ra, ra, rb); break;
            case 4: a.Ands(ra, ra, rb); break;
            case 5: case 7: a.Subs(ra, ra, rb); break;
            case 6: a.Eor(ra, ra, rb); a.Tst(ra); break;
            }

            // результат в W0 (флаги ARM не меняются: lsr/mov — не S-формы)
            if (bits == 8 || bits == 16) a.Lsr(0, 10, 32 - bits);

            bool logic = aluOp == 1 || aluOp == 4 || aluOp == 6;

            // слияние с Jcc: флаги нужны только ему. После SUBS флаги ARM — флаги x86 (CF = !C); после ORR/EOR+TST
            // и ANDS верны только Z и N (C и V хоста не те) — для них лишь E/NE/S/NS
            if (nextJcc >= 0 && !(OffOps() & 32))
            {
                static const uint32_t condFlags[8] = { 0x800, 0x001, 0x040, 0x041, 0x080, 0x004, 0x880, 0x8C0 };
                static const int armSub[16] = { 6, 7, 3, 2, 0, 1, 9, 8, 4, 5, -1, -1, 11, 10, 13, 12 };   // VS VC CC CS EQ NE LS HI MI PL - - LT GE LE GT
                int cc = nextJcc;
                bool okOp = aluOp == 5 || aluOp == 7 || (logic && ((cc >> 1) == 2 || (cc >> 1) == 4));
                int armCc = armSub[cc];

                if (okOp && armCc >= 0 && (flagsLive & ~condFlags[cc >> 1]) == 0)
                {
                    armCcCarry = armCc;
                    fpuInsn = true;     // путь отката этой команды — выход из блока (флаги ARM после него не те)
                    return;
                }
            }

            if (!flagsDead)
            {
                a.BuildFlags(logic ? 0 : ((aluOp == 0 || aluOp == 2) ? 1 : 2), !logic, !logic, flagsLive);
                a.MergeFlags(0x8D5 & flagsLive);
            }
        };

        // стек (плоский, 32 бита): W1 -> [ESP - 4]
        auto push32 = [&]()
        {
            a.LoadReg(2, ESP, 32);
            a.SubImm(2, 2, 4);
            a.Mov(3, 2);
            a.Host(true, 4, fail);
            a.StoreHost(1, 32);
            a.StoreReg(ESP, 3, 32);
        };

        // [ESP] -> W0, новый ESP (+ extra) в W3 — записать после проверок
        auto pop32 = [&](uint32_t extra)
        {
            a.LoadReg(2, ESP, 32);
            a.Mov(3, 2);
            a.AddConst(3, 3, (int32_t)(4 + extra));
            a.Host(false, 4, fail);
            a.LoadHost(0, 32);
        };

        // W0 * W1 (знаковое) -> регистр dst: CF = OF = переполнение, SF ZF PF по результату (AF не трогается)
        auto imul = [&](int dst)
        {
            a.Smull(0, 0, 1);
            a.Sxtw(9, 0);
            a.CmpX(0, 9);
            a.Cset(5, NE);
            a.Orr(5, 5, 5, 11);
            a.SzpFlags();
            a.MergeFlags(0x8C5);
            a.StoreReg(dst, 0, 32);
        };

        if (plain && op != 0x0F)
        {
            if (op < 0x40 && (op & 7) < 6 && !(((op >> 3) == 2 || (op >> 3) == 3) && !(op & 1)))
            {
                // ALU: 00-05 (кроме ADC/SBB — интерпретатору: их 8-битные формы неудобны)
                int aluOp = op >> 3;
                int form = op & 7;
                int bits = (form & 1) ? (op16 ? 16 : 32) : 8;

                if (form < 4)
                {
                    len = 1 + Decode(p + 1, o, reg, false);

                    if (o.ad16 || (!o.isReg && o.seg != 3 && o.seg != 2 && o.seg != 0))
                    {
                        len = 0;
                    }
                    else if (form < 2)
                    {
                        // r/m <op>= reg
                        loadE(bits, aluOp != 7);
                        a.LoadReg(1, reg, bits);
                        alu(aluOp, bits);
                        if (aluOp != 7) storeE(bits);
                        native = true;
                    }
                    else
                    {
                        // reg <op>= r/m
                        loadE(bits, false);
                        a.Mov(1, 0);
                        a.LoadReg(0, reg, bits);
                        alu(aluOp, bits);
                        if (aluOp != 7) a.StoreReg(reg, 0, bits);
                        native = true;
                    }
                }
                else
                {
                    // AL/EAX, imm
                    len = form == 4 ? 2 : (bits == 16 ? 3 : 5);
                    a.LoadReg(0, EAX, bits);
                    if (form == 4) a.MovW(1, p[1]);
                    else if (bits == 16) a.MovW(1, (uint32_t)(p[1] | (p[2] << 8)));
                    else word32(1, p + 1);
                    alu(aluOp, bits);
                    if (aluOp != 7) a.StoreReg(EAX, 0, bits);
                    native = true;
                }
            }
            else if (op == 0x80 || op == 0x81 || op == 0x83)
            {
                len = 1 + Decode(p + 1, o, reg, false);
                int bits = op == 0x80 ? 8 : (op16 ? 16 : 32);
                uint32_t v = op == 0x81 ? (bits == 16 ? (uint32_t)(p[len] | (p[len + 1] << 8)) : imm32(p + len)) :
                    (op == 0x83 ? (uint32_t)(int32_t)(int8_t)p[len] : p[len]);
                if (bits == 16) v &= 0xFFFF;
                len += op == 0x81 ? (bits == 16 ? 2 : 4) : 1;

                if (((reg == 2 || reg == 3) && bits == 8) || o.ad16 || (!o.isReg && o.seg != 3 && o.seg != 2 && o.seg != 0))
                {
                    len = 0;
                }
                else
                {
                    loadE(bits, reg != 7);

                    if (op == 0x81 && bits == 32) word32(1, p + len - 4);
                    else a.MovW(1, v);

                    alu(reg, bits);
                    if (reg != 7) storeE(bits);
                    native = true;
                }
            }
            else if (op == 0xA1 || op == 0xA3)
            {
                // MOV EAX, [адрес] и MOV [адрес], EAX (в том числе FS:): глобальные переменные ядра, запись TPR
                o.isReg = false;
                o.base = -1;
                o.index = -1;
                o.disp = (int32_t)imm32(p + 1);
                o.dispAt = nullptr;
                len = 5;
                address();

                if (op == 0xA1)
                {
                    hostAt(false, 4);
                    a.LoadHost(0, 32);
                    a.StoreReg(EAX, 0, 32);
                }
                else
                {
                    hostAt(true, 4);
                    a.LoadReg(0, EAX, 32);
                    a.StoreHost(0, 32);
                }

                native = true;
            }
            else if (op == 0x84 || op == 0x85 || op == 0xA8 || op == 0xA9)
            {
                int bits = (op & 1) ? (op16 ? 16 : 32) : 8;

                if (op >= 0xA8)
                {
                    a.LoadReg(0, EAX, bits);
                    a.MovW(1, op == 0xA8 ? p[1] : imm32(p + 1));
                    len = op == 0xA8 ? 2 : 5;
                    alu(4, bits);
                    native = true;
                }
                else
                {
                    len = 1 + Decode(p + 1, o, reg, false);

                    if (o.ad16 || (!o.isReg && o.seg != 3 && o.seg != 2 && o.seg != 0)) len = 0;
                    else
                    {
                        loadE(bits, false);
                        a.LoadReg(1, reg, bits);
                        alu(4, bits);
                        native = true;
                    }
                }
            }
            else if (op >= 0x40 && op <= 0x4F)
            {
                // INC/DEC r32: CF не меняется
                int r = op & 7;
                a.LoadReg(0, r, 32);
                a.Mov(12, 0);
                a.MovW(1, 1);
                if (op < 0x48) a.Adds(0, 0, 1); else a.Subs(0, 0, 1);

                if (flagsLive & 0x8D4)
                {
                    a.BuildFlags(3, true, true, flagsLive);
                    a.MergeFlags(0x8D4 & flagsLive);
                }
                a.StoreReg(r, 0, 32);
                len = 1;
                native = true;
            }
            else if (op >= 0x50 && op <= 0x57)
            {
                a.LoadReg(1, op & 7, 32);
                push32();
                len = 1;
                native = true;
            }
            else if (op >= 0x58 && op <= 0x5F)
            {
                pop32(0);
                a.StoreReg(ESP, 3, 32);
                a.StoreReg(op & 7, 0, 32);
                len = 1;
                native = true;
            }
            else if (op == 0x68 || op == 0x6A)
            {
                a.MovW(1, op == 0x68 ? imm32(p + 1) : (uint32_t)(int32_t)(int8_t)p[1]);
                push32();
                len = op == 0x68 ? 5 : 2;
                native = true;
            }
            else if (op == 0x90)
            {
                len = 1;
                native = true;
            }
            else if ((op == 0xC0 || op == 0xD0) && ((p[1] >> 3) & 7) != 2 && ((p[1] >> 3) & 7) != 3 && ((p[1] >> 3) & 7) != 6)
            {
                // сдвиги и вращения r/m8 на константу 1..7 (Half-Life: C0)
                len = 1 + Decode(p + 1, o, reg, false);
                uint32_t c = op == 0xD0 ? 1 : (p[len] & 31);
                len += op == 0xC0 ? 1 : 0;

                if (c == 0 || c > 7 || o.ad16 || (!o.isReg && o.seg != 3 && o.seg != 2 && o.seg != 0)) len = 0;
                else
                {
                    int ci = (int)c;
                    loadE(8, true);
                    a.Mov(12, 0);

                    switch (reg)
                    {
                    case 0:     // ROL
                        a.Lsl(9, 12, ci); a.Lsr(10, 12, 8 - ci); a.Orr(0, 9, 10); a.Ubfx(0, 0, 0, 8);
                        a.Ubfx(5, 0, 0, 1); a.Ubfx(6, 0, 7, 1); a.Eor(6, 6, 5);
                        break;
                    case 1:     // ROR
                        a.Lsr(9, 12, ci); a.Lsl(10, 12, 8 - ci); a.Orr(0, 9, 10); a.Ubfx(0, 0, 0, 8);
                        a.Ubfx(5, 0, 7, 1); a.Ubfx(6, 0, 6, 1); a.Eor(6, 6, 5);
                        break;
                    case 4:     // SHL
                        a.Ubfx(5, 12, 8 - ci, 1); a.Lsl(0, 12, ci); a.Ubfx(0, 0, 0, 8);
                        a.Ubfx(6, 0, 7, 1); a.Eor(6, 6, 5);
                        break;
                    case 5:     // SHR
                        a.Ubfx(5, 12, ci - 1, 1); a.Lsr(0, 12, ci); a.Ubfx(6, 12, 7, 1);
                        break;
                    default:    // SAR
                        a.Ubfx(5, 12, ci - 1, 1); a.Sxtb(9, 12); a.Asr(0, 9, ci); a.Ubfx(0, 0, 0, 8); a.MovW(6, 0);
                        break;
                    }

                    a.Orr(5, 5, 6, 11);

                    if (reg >= 4)
                    {
                        // SF ZF по 8 битам, PF по байту
                        a.Lsl(10, 0, 24);
                        a.Tst(10);
                        a.Cset(6, EQ); a.Orr(5, 5, 6, 6);
                        a.Cset(6, MI); a.Orr(5, 5, 6, 7);
                        a.Ubfx(6, 0, 0, 8);
                        a.I(0x38606800u | (6u << 16) | (20u << 5) | 6u);
                        a.Orr(5, 5, 6, 2);
                        a.MergeFlags(0x8C5);
                    }
                    else
                    {
                        a.MergeFlags(0x801);
                    }

                    storeE(8);
                    native = true;
                }
            }
            else if (op == 0xF7 && (((p[1] >> 3) & 7) == 6 || ((p[1] >> 3) & 7) == 7) && !(Off32() & 4))
            {
                // DIV / IDIV r/m32: EDX:EAX / src. Ноль и переполнение (#DE) — интерпретатором, как в 64-битном JIT
                len = 1 + Decode(p + 1, o, reg, false);

                if (o.ad16 || (!o.isReg && o.seg != 3 && o.seg != 2 && o.seg != 0)) len = 0;
                else
                {
                    loadE(32, false);
                    a.Mov(1, 0);
                    fail.push_back(a.Cbz(1));

                    if (reg == 7)
                    {
                        a.Sxtw(1, 1);
                    }

                    a.LoadReg(0, EAX, 32);
                    a.LoadReg(10, EDX, 32);
                    a.I(0xAA000000u | (10u << 16) | (32u << 10) | (0u << 5) | 0u);          // orr x0, x0, x10, lsl #32
                    a.I((reg == 6 ? 0x9AC00800u : 0x9AC00C00u) | (1u << 16) | (0u << 5) | 9u);     // udiv/sdiv x9, x0, x1
                    a.I(0x9B008000u | (1u << 16) | (0u << 10) | (9u << 5) | 10u);              // msub x10, x9, x1, x0

                    if (reg == 6)
                    {
                        a.I(0xD360FC00u | (9u << 5) | 11u);         // lsr x11, x9, #32
                        fail.push_back(a.Cbnz(11));                 // частное не помещается — #DE
                    }
                    else
                    {
                        a.Sxtw(11, 9);
                        a.CmpX(9, 11);
                        fail.push_back(a.BCond(NE));
                    }

                    a.StoreReg(EAX, 9, 32);
                    a.StoreReg(EDX, 10, 32);
                    native = true;                  // флаги после DIV не определены — не трогаем
                }
            }
            else if (op == 0xF7 && (((p[1] >> 3) & 7) == 4 || ((p[1] >> 3) & 7) == 5))
            {
                // MUL / IMUL r/m32: EDX:EAX = EAX * src; CF = OF = старшая часть значима; SF ZF PF по младшей
                len = 1 + Decode(p + 1, o, reg, false);

                if (o.ad16 || (!o.isReg && o.seg != 3 && o.seg != 2 && o.seg != 0)) len = 0;
                else
                {
                    loadE(32, false);
                    a.LoadReg(1, EAX, 32);

                    if (reg == 4)
                    {
                        a.I(0x9BA07C00u | (0u << 16) | (1u << 5) | 2u);         // umull x2, w1, w0
                        a.I(0xD360FC00u | (2u << 5) | 3u);                       // lsr x3, x2, #32
                        a.CmpImm(3, 0);
                        a.Cset(5, NE);
                    }
                    else
                    {
                        a.Smull(2, 1, 0);
                        a.I(0xD360FC00u | (2u << 5) | 3u);                       // lsr x3, x2, #32
                        a.Sxtw(9, 2);
                        a.CmpX(2, 9);
                        a.Cset(5, NE);
                    }

                    a.Orr(5, 5, 5, 11);
                    a.Mov(0, 2);
                    a.SzpFlags();
                    a.MergeFlags(0x8C5);
                    a.StoreReg(EAX, 2, 32);
                    a.StoreReg(EDX, 3, 32);
                    native = true;
                }
            }
            else if (op == 0x9B)
            {
                // FWAIT: ничего, если нет отложенного исключения x87 и CR0.TS (иначе — интерпретатор: #MF/#NM)
                a.Field(0, 9, off(&cr0));
                a.Ubfx(9, 9, 3, 1);
                fail.push_back(a.Cbnz(9));
                a.Field(4, 9, off(&fpu.sw));
                a.Ubfx(9, 9, 7, 1);
                fail.push_back(a.Cbnz(9));
                len = 1;
                native = true;
            }
            else if (op >= 0xD8 && op <= 0xDF && !op16)
            {
                // x87: адрес считает блок, команду — функции FPU напрямую (без разбора интерпретатором)
                uint8_t modrm = p[1];
                len = 1 + Decode(p + 1, o, reg, false);

                // ---- частые команды x87 — прямо в ARM (double, как fpu.st). Всё необычное (пустой/занятый регистр,
                // NaN/бесконечность в результате, отложенное исключение, CR0.TS, округление не к ближайшему) —
                // путь отката: команду целиком выполнит интерпретатор ----
                auto fpuNative = [&]() -> bool
                {
                    int r = reg & 7;
                    int rmi = o.isReg ? (o.reg & 7) : 0;
                    int kind = 0;   // 1 FLD m, 2 FST(P) m, 3 арифметика m, 4 FILD m32, 5 FIST(P) m32,
                                    // 6 FLD ST(i), 7 FXCH, 8 FCHS/FABS, 9 FST(P) ST(i), 10 D8 рег., 11 DC/DE рег.
                    int bytes = 0;

                    if (!o.isReg)
                    {
                        if ((op == 0xD9 || op == 0xDD) && r == 0) { kind = 1; bytes = op == 0xD9 ? 4 : 8; }
                        else if ((op == 0xD9 || op == 0xDD) && (r == 2 || r == 3)) { kind = 2; bytes = op == 0xD9 ? 4 : 8; }
                        else if ((op == 0xD8 || op == 0xDC) && r != 2 && r != 3) { kind = 3; bytes = op == 0xD8 ? 4 : 8; }
                        else if (op == 0xDB && r == 0) { kind = 4; bytes = 4; }
                        else if (op == 0xDB && (r == 2 || r == 3)) { kind = 5; bytes = 4; }
                        else if ((op == 0xD8 || op == 0xDC) && (r == 2 || r == 3)) { kind = 12; bytes = op == 0xD8 ? 4 : 8; }
                        else if (op == 0xD9 && r == 5) { kind = 14; bytes = 2; }
                        else if (op == 0xD9 && r == 7) { kind = 15; bytes = 2; }
                        else if (op == 0xDF && r == 7) { kind = 16; bytes = 8; }
                        else if (op == 0xDA && r != 2 && r != 3) { kind = 18; bytes = 4; }
                    }
                    else
                    {
                        if (op == 0xD9 && r == 0) kind = 6;
                        else if (op == 0xD9 && r == 1) kind = 7;
                        else if (op == 0xD9 && r == 4 && (rmi == 0 || rmi == 1)) kind = 8;
                        else if (op == 0xDD && (r == 2 || r == 3)) kind = 9;
                        else if (op == 0xD8 && r != 2 && r != 3) kind = 10;
                        else if ((op == 0xDC || op == 0xDE) && r != 2 && r != 3) kind = 11;
                        else if (op == 0xDF && r == 4 && rmi == 0) kind = 13;
                        else if (op == 0xD9 && r == 5 && (rmi == 0 || rmi == 6)) kind = 17;
                        else if (op == 0xD8 && (r == 2 || r == 3)) kind = 19;
                    }

                    if (OffOps() & 128)
                    {
                        if (kind >= 12) kind = 0;
                    }

                    if (kind == 0)
                    {
                        return false;
                    }

                    if (!fpuWas)
                    {
                        // CR0.EM/TS (ленивое переключение FPU в Windows) и отложенное исключение — интерпретатору
                        // (уже проверено в этом блоке и с тех пор были только x87 и простые целочисленные — не нужно)
                        if (!fpuChecked)
                        {
                            a.Field(0, 9, off(&cr0));
                            a.Ubfx(9, 9, 2, 2);
                            fail.push_back(a.Cbnz(9));
                            a.Field(4, 9, off(&fpu.sw));
                            a.Ubfx(9, 9, 7, 1);
                            fail.push_back(a.Cbnz(9));
                        }

                        // W5 — TOP, X3 — &st[0], X8 — &tag[0] (Host их не трогает)
                        a.Field(0, 5, off(&fpu.top));
                        a.MovX(17, (uint64_t)off(&fpu.st[0]));
                        a.AddX(3, 19, 17);
                        a.MovX(17, (uint64_t)off(&fpu.tag[0]));
                        a.AddX(8, 19, 17);

                        // регистры значений D16..D23 — только внутри цепочки (между цепочками их мог занять другой код)
                        std::memset(fpuCachedD, 0, sizeof(fpuCachedD));
                    }

                    // Ww — номер ячейки ST(i); wKey[w] — та же ячейка как ключ участка (fpuRel + i) & 7
                    int wKey[8] = {};
                    auto idx = [&](int w, int i) { if (i) a.AddImm(w, 5, (uint32_t)i); a.Ubfx(w, i ? w : 5, 0, 3); wKey[w] = (fpuRel + i) & 7; };
                    auto tagOf = [&](int dst, int w) { a.AddX(16, 8, w); a.I(0x39400000u | (16u << 5) | (uint32_t)dst); };
                    auto setTag = [&](int src, int w) { a.AddX(16, 8, w); a.I(0x39000000u | (16u << 5) | (uint32_t)src); };
                    // ST(i) (индекс уже в Ww) должен быть занят; уже проверенный или записанный в этом участке — без проверки
                    auto full = [&](int w, int i)
                    {
                        int kk = (fpuRel + i) & 7;
                        if (fpuKnown[kk] == 1 || fpuKnown[kk] == 2) return;
                        tagOf(13, w); a.CmpImm(13, 3); fail.push_back(a.BCond(EQ));
                        fpuKnown[kk] = 1;
                    };
                    // тег ST(i) = 0 (занят, класс считает FpuStoreEnv); если он уже 0 — не писать
                    auto setTag0 = [&](int w, int i)
                    {
                        int kk = (fpuRel + i) & 7;
                        if (fpuKnown[kk] != 2) setTag(31, w);
                        fpuKnown[kk] = 2;
                    };
                    auto storeD = [&](int d, int w) { a.AddX(16, 3, w, 3); a.I(0xFD000000u | (16u << 5) | (uint32_t)d); };

                    // значения стека внутри цепочки команд x87 — в D16..D23 (D16 + ключ ячейки): запись в st[] сразу
                    // (пути отката и интерпретатор видят память), чтение — из регистра, если он уже загружен
                    auto cacheReg = [&](int w) { return 16 + wKey[w]; };
                    auto get = [&](int w) -> int
                    {
                        int d = cacheReg(w);
                        if (!fpuCachedD[wKey[w]])
                        {
                            a.AddX(16, 3, w, 3); a.I(0xFD400000u | (16u << 5) | (uint32_t)d);   // ldr dN, [st + i*8]
                            fpuCachedD[wKey[w]] = true;
                        }
                        return d;
                    };
                    // значение в Dd записать в ячейку Ww (в память и в её регистр)
                    auto put = [&](int d, int w)
                    {
                        int c = cacheReg(w);
                        if (d != c) a.I(0x1E604000u | ((uint32_t)d << 5) | (uint32_t)c);       // fmov dc, dd
                        storeD(c, w);
                        fpuCachedD[wKey[w]] = true;
                    };

                    // NaN/бесконечность в Dd — откат (тег результата — 0, пишет setTag0): d - d даёт NaN ровно для них
                    auto classify = [&](int d)
                    {
                        a.I(0x1E603800u | ((uint32_t)d << 16) | ((uint32_t)d << 5) | 30u);    // fsub d30, dd, dd
                        a.I(0x1E6023C8u);                                                       // fcmp d30, #0.0
                        fail.push_back(a.BCond(VS));                                            // неупорядочено
                    };

                    // Ddst = FpuArith(op, Dx, Dy): 0 x+y, 1 x*y, 4 x-y, 5 y-x, 6 x/y, 7 y/x
                    auto arith = [&](int opn, int x, int y, int dst)
                    {
                        static const uint32_t ops[8] = { 0x1E602800u, 0x1E600800u, 0, 0, 0x1E603800u, 0x1E603800u, 0x1E601800u, 0x1E601800u };
                        bool swap = opn == 5 || opn == 7;
                        int n = swap ? y : x, mreg = swap ? x : y;
                        a.I(ops[opn] | ((uint32_t)mreg << 16) | ((uint32_t)n << 5) | (uint32_t)dst);
                    };

                    // новая вершина (W7, ключ в wKey[7]): место должно быть пустым
                    auto pushCheck = [&]()
                    {
                        a.SubImm(7, 5, 1); a.Ubfx(7, 7, 0, 3);
                        wKey[7] = (fpuRel - 1) & 7;
                        if (fpuKnown[wKey[7]] != 3) { tagOf(13, 7); a.CmpImm(13, 3); fail.push_back(a.BCond(NE)); }
                    };
                    // занести Dd (обычно уже регистр новой вершины) на вершину
                    auto pushStore = [&](int d)
                    {
                        put(d, 7); setTag(31, 7); a.Field(1, 7, off(&fpu.top)); a.Mov(5, 7);
                        fpuRel--;
                        fpuKnown[fpuRel & 7] = 2;
                    };
                    auto pop = [&]()
                    {
                        a.MovW(13, 3); setTag(13, 5); a.AddImm(5, 5, 1); a.Ubfx(5, 5, 0, 3); a.Field(1, 5, off(&fpu.top));
                        fpuKnown[fpuRel & 7] = 3;
                        fpuCachedD[fpuRel & 7] = false;
                        fpuRel++;
                    };
                    // fcvt* xd, dN по полю RC: 0 — к ближайшему чётному, 1 — вниз, 2 — вверх, 3 — к нулю
                    auto toInt = [&](int v)
                    {
                        a.Field(4, 10, off(&fpu.cw));
                        a.Ubfx(10, 10, 10, 2);
                        size_t rc0 = a.Cbz(10);
                        a.CmpImm(10, 1);
                        size_t rc1 = a.BCond(EQ);
                        a.CmpImm(10, 2);
                        size_t rc2 = a.BCond(EQ);
                        a.I(0x9E780000u | ((uint32_t)v << 5) | 9u);                     // fcvtzs x9, dv
                        size_t done3 = a.B();
                        a.Patch(rc0);
                        a.I(0x9E600000u | ((uint32_t)v << 5) | 9u);                     // fcvtns x9, dv
                        size_t done0 = a.B();
                        a.Patch(rc1);
                        a.I(0x9E700000u | ((uint32_t)v << 5) | 9u);                     // fcvtms x9, dv
                        size_t done1 = a.B();
                        a.Patch(rc2);
                        a.I(0x9E680000u | ((uint32_t)v << 5) | 9u);                     // fcvtps x9, dv
                        a.Patch(done3);
                        a.Patch(done0);
                        a.Patch(done1);
                    };

                    switch (kind)
                    {
                    case 1:     // FLD m32/m64
                    {
                        pushCheck();
                        int d = cacheReg(7);
                        address();
                        hostAt(false, bytes);
                        if (bytes == 4) { a.I(0xBD400080u | 0u); a.I(0x1E22C000u | (uint32_t)d); }     // ldr s0, [x4]; fcvt dN, s0
                        else a.I(0xFD400080u | (uint32_t)d);                                      // ldr dN, [x4]
                        classify(d);
                        pushStore(d);
                        break;
                    }

                    case 2:     // FST/FSTP m32/m64
                    {
                        idx(6, 0);
                        full(6, 0);
                        int v = get(6);
                        classify(v);
                        if (bytes == 4)
                        {
                            a.I(0x1E624000u | ((uint32_t)v << 5) | 1u);                 // fcvt s1, dv
                            a.I(0x1E260000u | (1u << 5) | 9u);                          // fmov w9, s1
                            a.Ubfx(9, 9, 23, 8);
                            a.CmpImm(9, 255);                                           // переполнение float — откат
                            fail.push_back(a.BCond(EQ));
                        }
                        address();
                        hostAt(true, bytes);
                        if (bytes == 4) a.I(0xBD000080u | 1u); else a.I(0xFD000080u | (uint32_t)v);
                        if (r == 3) pop();
                        break;
                    }

                    case 3:     // ST0 = ST0 op m32/m64
                    {
                        idx(6, 0);
                        full(6, 0);
                        address();
                        hostAt(false, bytes);
                        if (bytes == 4) { a.I(0xBD400080u | 1u); a.I(0x1E22C000u | (1u << 5) | 1u); }
                        else a.I(0xFD400080u | 1u);
                        int x = get(6);
                        int dst = cacheReg(6);
                        arith(r, x, 1, dst);
                        classify(dst);
                        put(dst, 6);
                        setTag0(6, 0);
                        break;
                    }

                    case 4:     // FILD m32
                    {
                        pushCheck();
                        int d = cacheReg(7);
                        address();
                        hostAt(false, 4);
                        a.LoadHost(9, 32);
                        a.I(0x1E620000u | (9u << 5) | (uint32_t)d);                     // scvtf dN, w9
                        classify(d);
                        pushStore(d);
                        break;
                    }

                    case 5:     // FIST/FISTP m32: округление по полю RC слова управления
                    {
                        idx(6, 0);
                        full(6, 0);
                        int v = get(6);
                        classify(v);
                        toInt(v);
                        a.Sxtw(10, 9);
                        a.CmpX(9, 10);
                        fail.push_back(a.BCond(NE));                                    // не влезает в 32 бита
                        a.Mov(13, 9);
                        address();
                        hostAt(true, 4);
                        a.StoreHost(13, 32);
                        if (r == 3) pop();
                        break;
                    }

                    case 6:     // FLD ST(i)
                    {
                        idx(6, rmi);
                        full(6, rmi);
                        pushCheck();
                        int v = get(6);
                        classify(v);
                        pushStore(v);
                        break;
                    }

                    case 7:     // FXCH ST(i)
                    {
                        idx(6, 0);
                        idx(7, rmi);
                        full(6, 0);
                        full(7, rmi);
                        int x = get(6), y = get(7);
                        // оба регистра заняты и остаются занятыми: теги не меняются
                        storeD(y, 6);
                        storeD(x, 7);
                        fpuCachedD[wKey[6]] = false;            // значения в регистрах ячеек теперь наоборот
                        fpuCachedD[wKey[7]] = false;
                        a.Field(4, 9, off(&fpu.sw));                // FXCH сбрасывает C1 (как интерпретатор)
                        a.MovW(10, 0x200);
                        a.Bic(9, 9, 10);
                        a.Field(5, 9, off(&fpu.sw));
                        break;
                    }

                    case 8:     // FCHS / FABS
                    {
                        idx(6, 0);
                        full(6, 0);
                        int v = get(6);
                        a.I((rmi == 0 ? 0x1E614000u : 0x1E60C000u) | ((uint32_t)v << 5) | (uint32_t)v);   // fneg/fabs dv, dv
                        classify(v);
                        put(v, 6);
                        setTag0(6, 0);
                        break;
                    }

                    case 9:     // FST/FSTP ST(i)
                    {
                        idx(6, 0);
                        idx(7, rmi);
                        full(6, 0);
                        int v = get(6);
                        classify(v);
                        put(v, 7);
                        setTag0(7, rmi);
                        if (r == 3) pop();
                        break;
                    }

                    case 10:    // ST0 = ST0 op ST(i)
                    {
                        idx(6, 0);
                        idx(7, rmi);
                        full(6, 0);
                        full(7, rmi);
                        int x = get(6), y = get(7);
                        int dst = cacheReg(6);
                        arith(r, x, y, dst);
                        classify(dst);
                        put(dst, 6);
                        setTag0(6, 0);
                        break;
                    }

                    case 11:    // ST(i) = ST(i) op ST0 (DE — и вытолкнуть); у вычитания и деления операнды наоборот
                    {
                        int opn = r >= 4 ? (r ^ 1) : r;
                        idx(6, 0);
                        idx(7, rmi);
                        full(6, 0);
                        full(7, rmi);
                        int x = get(6), y = get(7);
                        int dst = cacheReg(7);
                        arith(opn, y, x, dst);
                        classify(dst);
                        put(dst, 7);
                        setTag0(7, rmi);
                        if (op == 0xDE) pop();
                        break;
                    }

                    case 12:    // FCOM/FCOMP m32/m64
                    case 19:    // FCOM/FCOMP ST(i)
                    {
                        idx(6, 0);
                        full(6, 0);
                        int y = 1;

                        if (kind == 19)
                        {
                            idx(7, rmi);
                            full(7, rmi);
                            y = get(7);
                        }
                        else
                        {
                            address();
                            hostAt(false, bytes);
                            if (bytes == 4) { a.I(0xBD400080u | 1u); a.I(0x1E22C000u | (1u << 5) | 1u); }
                            else a.I(0xFD400080u | 1u);
                        }

                        int x = get(6);
                        classify(x);                // NaN — интерпретатору (исключение «недопустимая операция»)
                        classify(y);
                        a.I(0x1E602000u | ((uint32_t)y << 16) | ((uint32_t)x << 5));     // fcmp dx, dy
                        a.Cset(9, LT);              // C0: ST0 < операнд
                        a.Cset(10, EQ);             // C3: равны
                        a.Field(4, 11, off(&fpu.sw));
                        a.MovW(12, 0x4700);
                        a.Bic(11, 11, 12);
                        a.Orr(11, 11, 9, 8);
                        a.Orr(11, 11, 10, 14);
                        a.Field(5, 11, off(&fpu.sw));
                        if (r == 3) pop();
                        break;
                    }

                    case 13:    // FNSTSW AX: слово состояния с TOP
                        a.Field(4, 9, off(&fpu.sw));
                        a.MovW(10, 0x3800);
                        a.Bic(9, 9, 10);
                        a.Orr(9, 9, 5, 11);
                        a.StoreReg(EAX, 9, 16);
                        break;

                    case 14:    // FLDCW m16
                        address();
                        hostAt(false, 2);
                        a.LoadHost(9, 16);
                        a.Field(5, 9, off(&fpu.cw));
                        break;

                    case 15:    // FNSTCW m16
                        a.Field(4, 13, off(&fpu.cw));
                        address();
                        hostAt(true, 2);
                        a.StoreHost(13, 16);
                        break;

                    case 16:    // FISTP m64: округление по RC
                    {
                        idx(6, 0);
                        full(6, 0);
                        int v = get(6);
                        classify(v);
                        toInt(v);
                        // насыщение (вне диапазона int64) — интерпретатору: «неопределённое целое» и исключение
                        a.MovX(10, 0x7FFFFFFFFFFFFFFFull);
                        a.CmpX(9, 10);
                        fail.push_back(a.BCond(EQ));
                        a.MovX(10, 0x8000000000000000ull);
                        a.CmpX(9, 10);
                        fail.push_back(a.BCond(EQ));
                        a.I(0xAA0903EDu);                                               // mov x13, x9
                        address();
                        hostAt(true, 8);
                        a.I(0xF9000000u | (4u << 5) | 13u);                             // str x13, [x4]
                        pop();
                        break;
                    }

                    case 17:    // FLD1 / FLDZ
                    {
                        pushCheck();
                        int d = cacheReg(7);
                        a.MovX(9, rmi == 0 ? 0x3FF0000000000000ull : 0ull);
                        a.I(0x9E670000u | (9u << 5) | (uint32_t)d);                     // fmov dN, x9
                        classify(d);
                        pushStore(d);
                        break;
                    }

                    case 18:    // ST0 = ST0 op m32int (FIADD, FIMUL, FISUB, FISUBR, FIDIV, FIDIVR)
                    {
                        idx(6, 0);
                        full(6, 0);
                        address();
                        hostAt(false, 4);
                        a.LoadHost(9, 32);
                        a.I(0x1E620000u | (9u << 5) | 1u);                              // scvtf d1, w9
                        int x = get(6);
                        int dst = cacheReg(6);
                        arith(r, x, 1, dst);
                        classify(dst);
                        put(dst, 6);
                        setTag0(6, 0);
                        break;
                    }
                    }

                    return true;
                };

                if (!o.ad16 && (o.isReg || o.seg == 0 || o.seg == 2 || o.seg == 3) && !NoMmxJit() && fpuNative())
                {
                    native = true;
                    fpuInsn = true;
                    fpuReady = !NoFpuChain();
                    fpuChecked = true;
                    fpuDirty = false;
                }
                else if (!o.ad16 && (o.isReg || o.seg == 0 || o.seg == 2 || o.seg == 3))
                {
                    if (!o.isReg)
                    {
                        address();
                        a.Field(1, 2, off(&jitArgLin));
                        a.MovW(9, (uint32_t)o.seg);
                        a.Field(1, 9, off(&jitArgBytes));
                    }

                    a.MovW(9, (uint32_t)op | ((uint32_t)modrm << 8));
                    a.Field(1, 9, off(&jitArgVal));
                    a.MovW(9, ip);
                    a.Field(1, 9, a.eipOff);
                    a.Call((const void*)&PcCpu::JitFpu);
                    stepResult(ip, n);

                    // запись в память могла задеть страницу с кодом
                    if (!o.isReg)
                    {
                        stopCheck(ip + k + len, n + 1);
                    }

                    native = true;
                }
                else
                {
                    len = 0;
                }
            }
            else if (op >= 0x88 && op <= 0x8B)
            {
                len = 1 + Decode(p + 1, o, reg, false);
                int bits = (op & 1) ? (op16 ? 16 : 32) : 8;

                if (o.ad16 || (!o.isReg && o.seg != 3 && o.seg != 2 && o.seg != 0)) len = 0;
                else if (op <= 0x89)
                {
                    a.LoadReg(1, reg, bits);

                    if (o.isReg) a.StoreReg(o.reg, 1, bits);
                    else
                    {
                        address();
                        hostAt(true, bits / 8);
                        a.StoreHost(1, bits);
                        slowStore = (uint32_t)bits / 8;
                    }

                    native = true;
                }
                else
                {
                    loadE(bits, false);
                    a.StoreReg(reg, 0, bits);
                    native = true;
                }
            }
            else if (op == 0x8D)
            {
                len = 1 + Decode(p + 1, o, reg, false);

                if (o.isReg || o.ad16) len = 0;
                else
                {
                    address();
                    a.StoreReg(reg, 2, 32);
                    native = true;
                }
            }
            else if (op >= 0xB0 && op <= 0xBF)
            {
                bool wide = op >= 0xB8;
                if (wide) word32(0, p + 1);
                else a.MovW(0, p[1]);
                a.StoreReg(op & 7, 0, wide ? 32 : 8);
                len = wide ? 5 : 2;
                native = true;
            }
            else if (op == 0xC6 || op == 0xC7)
            {
                len = 1 + Decode(p + 1, o, reg, false);
                int bits = op == 0xC7 ? (op16 ? 16 : 32) : 8;
                uint32_t v = bits == 32 ? imm32(p + len) : (bits == 16 ? (uint32_t)(p[len] | (p[len + 1] << 8)) : p[len]);
                len += bits / 8;

                if (reg != 0 || o.ad16 || (!o.isReg && o.seg != 3 && o.seg != 2 && o.seg != 0)) len = 0;
                else
                {
                    if (bits == 32) word32(1, p + len - 4);
                    else a.MovW(1, v);

                    if (o.isReg) a.StoreReg(o.reg, 1, bits);
                    else
                    {
                        address();
                        hostAt(true, bits / 8);
                        a.StoreHost(1, bits);
                        slowStore = (uint32_t)bits / 8;
                    }

                    native = true;
                }
            }
            else if ((op >= 0x70 && op <= 0x7F) || op == 0xEB || op == 0xE9)
            {
                uint32_t size = (op == 0xE9) ? 5 : 2;
                int32_t rel = op == 0xE9 ? (int32_t)imm32(p + 1) : (int32_t)(int8_t)p[1];
                uint32_t next = ip + k + size;
                uint32_t target = next + (uint32_t)rel;

                len = size;

                if (op <= 0x7F)
                {
                    size_t taken;

                    if (armCcPrev >= 0)
                    {
                        taken = a.BCond(static_cast<decltype(EQ)>(armCcPrev));
                    }
                    else
                    {
                        a.Condition(op & 15);
                        taken = (op & 1) ? a.Cbz(6) : a.Cbnz(6);
                    }

                    exitTo(next, n + 1);
                    a.Patch(taken);
                }

                exitTo(target, n + 1);
                native = true;
                endsBlock = true;
            }
            else if (op == 0xE8)
            {
                uint32_t next = ip + k + 5;
                uint32_t target = next + imm32(p + 1);

                len = 5;
                a.MovW(1, next);
                push32();
                endsBlock = true;
                native = true;

                // путь отката (сбой стека) — после этого выхода: интерпретатор сам перейдёт на цель
                exitTo(target, n + 1);
            }
            else if (op == 0xC3 || op == 0xC2)
            {
                uint32_t extra = op == 0xC2 ? (uint32_t)(p[1] | (p[2] << 8)) : 0;

                len = op == 0xC2 ? 3 : 1;
                pop32(extra);
                a.StoreReg(ESP, 3, 32);
                a.ExitReg(n + 1);
                endsBlock = true;
                native = true;
            }
            else if ((op == 0xC1 || op == 0xD1) && ((p[1] >> 3) & 7) != 2 && ((p[1] >> 3) & 7) != 3)
            {
                // сдвиги и вращения r/m32 на константу (RCL/RCR — интерпретатору)
                len = 1 + Decode(p + 1, o, reg, false);
                uint32_t c = op == 0xD1 ? 1 : (p[len] & 31);
                len += op == 0xC1 ? 1 : 0;
                int sop = reg == 6 ? 4 : reg;

                if (c == 0 || o.ad16 || (!o.isReg && o.seg != 3 && o.seg != 2 && o.seg != 0)) len = 0;
                else if (op16)
                {
                    // 16 бит (66h): как PcCpu::Shift — счёт 1..31, вращение по модулю 16, CF за пределом — 0 / знак
                    const int ci = (int)c;
                    const int cr = ci % 16;

                    loadE(16, true);
                    a.Mov(12, 0);

                    switch (sop)
                    {
                    case 0:     // ROL
                        if (cr) { a.Lsl(9, 12, cr); a.Lsr(10, 12, 16 - cr); a.Orr(0, 9, 10); a.Ubfx(0, 0, 0, 16); }
                        a.Ubfx(5, 0, 0, 1); a.Ubfx(6, 0, 15, 1); a.Eor(6, 6, 5);
                        break;
                    case 1:     // ROR
                        if (cr) { a.Lsr(9, 12, cr); a.Lsl(10, 12, 16 - cr); a.Orr(0, 9, 10); a.Ubfx(0, 0, 0, 16); }
                        a.Ubfx(5, 0, 15, 1); a.Ubfx(6, 0, 14, 1); a.Eor(6, 6, 5);
                        break;
                    case 4:     // SHL
                        if (ci <= 16) a.Ubfx(5, 12, 16 - ci, 1); else a.MovW(5, 0);
                        a.Lsl(0, 12, ci); a.Ubfx(0, 0, 0, 16);
                        a.Ubfx(6, 0, 15, 1); a.Eor(6, 6, 5);
                        break;
                    case 5:     // SHR
                        if (ci <= 16) a.Ubfx(5, 12, ci - 1, 1); else a.MovW(5, 0);
                        a.Lsr(0, 12, ci); a.Ubfx(6, 12, 15, 1);
                        break;
                    default:    // SAR
                        a.Sxth(9, 12);
                        a.Asr(5, 9, ci - 1); a.Ubfx(5, 5, 0, 1);
                        a.Asr(0, 9, ci); a.Ubfx(0, 0, 0, 16); a.MovW(6, 0);
                        break;
                    }

                    if (!flagsDead || (OffOps() & 16))
                    {
                        a.Orr(5, 5, 6, 11);

                        if (sop >= 4)
                        {
                            // SF ZF по 16 битам, PF по байту
                            a.Lsl(10, 0, 16);
                            a.Tst(10);
                            a.Cset(6, EQ); a.Orr(5, 5, 6, 6);
                            a.Cset(6, MI); a.Orr(5, 5, 6, 7);
                            a.Ubfx(6, 0, 0, 8);
                            a.I(0x38606800u | (6u << 16) | (20u << 5) | 6u);
                            a.Orr(5, 5, 6, 2);
                            a.MergeFlags(0x8C5);
                        }
                        else
                        {
                            a.MergeFlags(0x801);
                        }
                    }

                    storeE(16);
                    native = true;
                }
                else
                {
                    loadE(32, true);
                    a.Mov(12, 0);

                    switch (sop)
                    {
                    case 0: a.Ror(0, 12, 32 - (int)c); a.Ubfx(5, 0, 0, 1); a.Lsr(6, 0, 31); a.Eor(6, 6, 5); break;          // ROL
                    case 1: a.Ror(0, 12, (int)c); a.Lsr(5, 0, 31); a.Ubfx(6, 0, 30, 1); a.Eor(6, 6, 5); break;            // ROR
                    case 4: a.Lsl(0, 12, (int)c); a.Ubfx(5, 12, 32 - (int)c, 1); a.Lsr(6, 0, 31); a.Eor(6, 6, 5); break;   // SHL
                    case 5: a.Lsr(0, 12, (int)c); a.Ubfx(5, 12, (int)c - 1, 1); a.Lsr(6, 12, 31); break;                  // SHR
                    default: a.Asr(0, 12, (int)c); a.Ubfx(5, 12, (int)c - 1, 1); a.MovW(6, 0); break;                     // SAR
                    }

                    if (!flagsDead || (OffOps() & 16))
                    {
                        a.Orr(5, 5, 6, 11);

                        if (sop >= 4)
                        {
                            a.SzpFlags();
                            a.MergeFlags(0x8C5);
                        }
                        else
                        {
                            a.MergeFlags(0x801);
                        }
                    }

                    storeE(32);
                    native = true;
                }
            }
            else if (op == 0xD3 && ((p[1] >> 3) & 7) >= 4 && !(OffOps() & 2))
            {
                // SHL/SHR/SAR r/m32, CL (счёт 0 — ничего не меняется); флаги — как у интерпретатора (PcCpu::Shift)
                len = 1 + Decode(p + 1, o, reg, false);
                int sop = reg == 6 ? 4 : reg;

                if (o.ad16 || (!o.isReg && o.seg != 3 && o.seg != 2 && o.seg != 0)) len = 0;
                else
                {
                    loadE(32, true);
                    a.Mov(12, 0);
                    a.LoadReg(9, ECX, 32);
                    a.Ubfx(9, 9, 0, 5);
                    size_t zero = a.Cbz(9);

                    if (sop == 4)
                    {
                        a.I(0x1AC02000u | (9u << 16) | (12u << 5) | 0u);       // lslv w0, w12, w9
                        a.MovW(10, 32);
                        a.Sub(10, 10, 9);
                        a.I(0x1AC02400u | (10u << 16) | (12u << 5) | 5u);      // lsrv w5, w12, w10: CF — бит 32-c
                        a.Ubfx(5, 5, 0, 1);
                        a.Lsr(6, 0, 31);
                        a.Eor(6, 6, 5);
                    }
                    else
                    {
                        bool sar = sop == 7;
                        a.I((sar ? 0x1AC02800u : 0x1AC02400u) | (9u << 16) | (12u << 5) | 0u);   // asrv/lsrv w0, w12, w9
                        a.SubImm(10, 9, 1);
                        a.I((sar ? 0x1AC02800u : 0x1AC02400u) | (10u << 16) | (12u << 5) | 5u);  // CF — бит c-1
                        a.Ubfx(5, 5, 0, 1);
                        if (sar) a.MovW(6, 0); else a.Lsr(6, 12, 31);
                    }

                    if (!flagsDead)
                    {
                        a.Orr(5, 5, 6, 11);
                        a.SzpFlags();
                        a.MergeFlags(0x8C5);
                    }

                    storeE(32);
                    a.Patch(zero);
                    native = true;
                }
            }
            else if (op == 0xD2 && ((p[1] >> 3) & 7) >= 4 && !(OffOps() & 512))
            {
                // SHL/SHR/SAR r/m8, CL (Half-Life: маски битов, ~40 тыс. в секунду); счёт 0 — ничего не меняется
                len = 1 + Decode(p + 1, o, reg, false);
                int sop = reg == 6 ? 4 : reg;

                if (o.ad16 || (!o.isReg && o.seg != 3 && o.seg != 2 && o.seg != 0)) len = 0;
                else
                {
                    loadE(8, true);
                    a.Mov(12, 0);
                    a.LoadReg(9, ECX, 8);
                    a.Ubfx(9, 9, 0, 5);
                    size_t zero = a.Cbz(9);

                    if (sop == 4)
                    {
                        a.I(0x1AC02000u | (9u << 16) | (12u << 5) | 0u);       // lslv w0, w12, w9
                        a.Ubfx(5, 0, 8, 1);                                     // CF — бит 8 (0 при счёте больше 8)
                        a.Ubfx(0, 0, 0, 8);
                        a.Ubfx(6, 0, 7, 1);
                        a.Eor(6, 6, 5);
                    }
                    else
                    {
                        bool sar = sop == 7;
                        if (sar) a.Sxtb(12, 12);
                        a.I((sar ? 0x1AC02800u : 0x1AC02400u) | (9u << 16) | (12u << 5) | 0u);   // asrv/lsrv w0, w12, w9
                        a.SubImm(10, 9, 1);
                        a.I((sar ? 0x1AC02800u : 0x1AC02400u) | (10u << 16) | (12u << 5) | 5u);  // CF — бит c-1
                        a.Ubfx(5, 5, 0, 1);
                        a.Ubfx(0, 0, 0, 8);
                        if (sar) a.MovW(6, 0); else a.Ubfx(6, 12, 7, 1);
                    }

                    if (!flagsDead)
                    {
                        a.Orr(5, 5, 6, 11);
                        a.Lsl(10, 0, 24);
                        a.Tst(10);
                        a.Cset(6, EQ); a.Orr(5, 5, 6, 6);
                        a.Cset(6, MI); a.Orr(5, 5, 6, 7);
                        a.Ubfx(6, 0, 0, 8);
                        a.I(0x38606800u | (6u << 16) | (20u << 5) | 6u);
                        a.Orr(5, 5, 6, 2);
                        a.MergeFlags(0x8C5);
                    }

                    storeE(8);
                    a.Patch(zero);
                    native = true;
                }
            }
            else if (op == 0x99 && !op16 && !(OffOps() & 8))
            {
                // CDQ
                a.LoadReg(0, EAX, 32);
                a.Asr(0, 0, 31);
                a.StoreReg(EDX, 0, 32);
                len = 1;
                native = true;
            }
            else if (op == 0x98 && !op16 && !(OffOps() & 8))
            {
                // CWDE
                a.LoadReg(0, EAX, 32);
                a.I(0x13003C00u);                                               // sxth w0, w0
                a.StoreReg(EAX, 0, 32);
                len = 1;
                native = true;
            }
            else if ((op == 0x87 || op == 0x86) && !(OffOps() & 4) && !(smp && (p[1] >> 6) != 3))
            {
                // XCHG r/m, r
                len = 1 + Decode(p + 1, o, reg, false);
                int bits = op == 0x87 ? 32 : 8;

                if (o.ad16 || (!o.isReg && o.seg != 3 && o.seg != 2 && o.seg != 0)) len = 0;
                else if (o.isReg)
                {
                    a.LoadReg(0, o.reg, bits);
                    a.LoadReg(1, reg, bits);
                    a.StoreReg(o.reg, 1, bits);
                    a.StoreReg(reg, 0, bits);
                    native = true;
                }
                else
                {
                    loadE(bits, true);
                    a.LoadReg(1, reg, bits);
                    a.StoreHost(1, bits);
                    a.StoreReg(reg, 0, bits);
                    native = true;
                }
            }
            else if (op >= 0xA0 && op <= 0xA3)
            {
                // MOV AL/EAX <-> [moffs32]
                int bits = (op & 1) ? 32 : 8;

                len = 5;
                a.MovW(2, imm32(p + 1));

                // запись: значение — в W1 до проверки кэша (медленный путь берёт его оттуда)
                if (op >= 0xA2) a.LoadReg(1, EAX, bits);

                a.Host(op >= 0xA2, bits / 8, fail);

                if (op < 0xA2)
                {
                    a.LoadHost(0, bits);
                    a.StoreReg(EAX, 0, bits);
                }
                else
                {
                    a.StoreHost(1, bits);
                    slowStore = (uint32_t)bits / 8;
                }

                native = true;
            }
            else if (op == 0xC9)
            {
                // LEAVE: ESP = EBP; POP EBP
                a.LoadReg(2, EBP, 32);
                a.Mov(3, 2);
                a.AddImm(3, 3, 4);
                a.Host(false, 4, fail);
                a.LoadHost(0, 32);
                a.StoreReg(ESP, 3, 32);
                a.StoreReg(EBP, 0, 32);
                len = 1;
                native = true;
            }
            else if (op == 0x9C)
            {
                // PUSHF (без RF и VM)
                a.Field(0, 1, a.eflagsOff);
                a.MovW(9, 0x00247FD7u);
                a.And(1, 1, 9);
                a.MovW(9, 2);
                a.Orr(1, 1, 9);
                push32();
                len = 1;
                native = true;
            }
            else if ((op == 0xF7 || op == 0xF6) && (((p[1] >> 3) & 7) == 0 || ((p[1] >> 3) & 7) == 2 || ((p[1] >> 3) & 7) == 3))
            {
                // TEST imm, NOT, NEG
                len = 1 + Decode(p + 1, o, reg, false);
                int bits = op == 0xF7 ? 32 : 8;

                if (o.ad16 || (!o.isReg && o.seg != 3 && o.seg != 2 && o.seg != 0)) len = 0;
                else if (reg == 0)
                {
                    uint32_t v = bits == 32 ? imm32(p + len) : p[len];
                    len += bits / 8;
                    loadE(bits, false);
                    a.MovW(1, v);
                    alu(4, bits);
                    native = true;
                }
                else
                {
                    loadE(bits, true);

                    if (reg == 2)
                    {
                        a.MovW(9, bits == 32 ? 0xFFFFFFFFu : 0xFFu);
                        a.Eor(0, 0, 9);
                    }
                    else
                    {
                        a.Mov(1, 0);
                        a.MovW(0, 0);
                        alu(5, bits);
                    }

                    storeE(bits);
                    native = true;
                }
            }
            else if (op == 0x69 || op == 0x6B)
            {
                // IMUL r32, r/m32, imm
                len = 1 + Decode(p + 1, o, reg, false);
                uint32_t v = op == 0x69 ? imm32(p + len) : (uint32_t)(int32_t)(int8_t)p[len];
                len += op == 0x69 ? 4 : 1;

                if (o.ad16 || (!o.isReg && o.seg != 3 && o.seg != 2 && o.seg != 0)) len = 0;
                else
                {
                    loadE(32, false);
                    a.MovW(1, v);
                    imul(reg);
                    native = true;
                }
            }
            else if (op == 0xFE || op == 0xFF)
            {
                len = 1 + Decode(p + 1, o, reg, false);
                int bits = op == 0xFF ? 32 : 8;

                if (o.ad16 || (!o.isReg && o.seg != 3 && o.seg != 2 && o.seg != 0)) len = 0;
                else if (reg == 0 || reg == 1)
                {
                    loadE(bits, true);
                    a.Mov(12, 0);
                    a.MovW(1, 1);

                    if (bits == 8)
                    {
                        a.Lsl(10, 0, 24);
                        a.Lsl(11, 1, 24);
                        if (reg == 0) a.Adds(10, 10, 11); else a.Subs(10, 10, 11);
                        a.Lsr(0, 10, 24);
                    }
                    else if (reg == 0) a.Adds(0, 0, 1);
                    else a.Subs(0, 0, 1);

                    a.BuildFlags(3, true, true);
                    a.MergeFlags(0x8D4);
                    storeE(bits);
                    native = true;
                }
                else if (op == 0xFF && (reg == 2 || reg == 4))
                {
                    // CALL/JMP r/m32
                    uint32_t next = ip + k + len;

                    loadE(32, false);

                    if (reg == 2)
                    {
                        a.Mov(13, 0);
                        a.MovW(1, next);
                        push32();
                        a.Mov(0, 13);
                    }

                    a.ExitReg(n + 1);
                    endsBlock = true;
                    native = true;
                }
                else if (op == 0xFF && reg == 6)
                {
                    loadE(32, false);
                    a.Mov(1, 0);
                    push32();
                    native = true;
                }
                else len = 0;
            }
        }
        else if (plain && op == 0x0F)
        {
            uint8_t op2 = p[1];

            if (op2 >= 0x80 && op2 <= 0x8F)
            {
                uint32_t next = ip + k + 6;
                uint32_t target = next + imm32(p + 2);

                len = 6;
                size_t taken;

                if (armCcPrev >= 0)
                {
                    taken = a.BCond(static_cast<decltype(EQ)>(armCcPrev));
                }
                else
                {
                    a.Condition(op2 & 15);
                    taken = (op2 & 1) ? a.Cbz(6) : a.Cbnz(6);
                }

                exitTo(next, n + 1);
                a.Patch(taken);
                exitTo(target, n + 1);
                native = true;
                endsBlock = true;
            }
            else if (op2 >= 0xC8 && op2 <= 0xCF && !(Off32() & 1))
            {
                // BSWAP r32 (хеши и сжатие в 32-битных программах Windows: десятки тысяч в секунду при загрузке)
                a.LoadReg(0, op2 & 7, 32);
                a.I(0x5AC00800u);               // rev w0, w0
                a.StoreReg(op2 & 7, 0, 32);
                len = 2;
                native = true;
            }
            else if (op2 == 0xAE && (p[2] >> 6) == 3 && ((p[2] >> 3) & 7) >= 5 && !(Off32() & 2))
            {
                // LFENCE/MFENCE/SFENCE: одно ядро — ничего; несколько (SMP) — барьер ARM (MFENCE упорядочивает и записи)
                if (smpLive)
                {
                    a.I(((p[2] >> 3) & 7) == 5 ? 0xD50339BFu : 0xD5033BBFu);      // dmb ishld / dmb ish
                }

                len = 3;
                native = true;
            }
            else if (op2 == 0xB6 || op2 == 0xB7 || op2 == 0xBE || op2 == 0xBF)
            {
                len = 2 + Decode(p + 2, o, reg, false);
                int bits = (op2 & 1) ? 16 : 8;

                if (o.ad16 || (!o.isReg && o.seg != 3 && o.seg != 2 && o.seg != 0)) len = 0;
                else
                {
                    if (o.isReg) a.LoadReg(0, o.reg, bits);
                    else
                    {
                        address();
                        hostAt(false, bits / 8);
                        a.LoadHost(0, bits);
                    }

                    if (op2 == 0xBE) a.Sxtb(0, 0);
                    if (op2 == 0xBF) a.Sxth(0, 0);

                    a.StoreReg(reg, 0, 32);
                    native = true;
                }
            }
            else if (op2 == 0xA4 || op2 == 0xAC)
            {
                // SHLD/SHRD r/m32, r32, imm8 (Doom: рисование пола и потолка)
                len = 2 + Decode(p + 2, o, reg, false);
                uint32_t c = p[len] & 31;
                len += 1;

                if (c == 0 || o.ad16 || (!o.isReg && o.seg != 3 && o.seg != 2 && o.seg != 0)) len = 0;
                else
                {
                    loadE(32, true);
                    a.Mov(12, 0);
                    a.LoadReg(1, reg, 32);

                    // extr w0, wn, wm, #lsb: (wn:wm) >> lsb
                    if (op2 == 0xA4)
                    {
                        a.I(0x13800000u | (1u << 16) | ((32 - c) << 10) | (12u << 5) | 0u);
                        a.Ubfx(5, 12, (int)(32 - c), 1);
                    }
                    else
                    {
                        a.I(0x13800000u | (12u << 16) | (c << 10) | (1u << 5) | 0u);
                        a.Ubfx(5, 12, (int)(c - 1), 1);
                    }

                    a.Eor(6, 0, 12);
                    a.Lsr(6, 6, 31);
                    a.Orr(5, 5, 6, 11);
                    a.SzpFlags();
                    a.MergeFlags(0x8C5);
                    storeE(32);
                    native = true;
                }
            }
            else if (MmxNeon(op2, p[2]) && !NoMmxJit() && !(OffOps() & 64))
            {
                // арифметика и логика MMX на NEON (64-битные D-регистры): освещение и смешение цветов в Half-Life
                // (у EMMS нет байта ModRM)
                len = op2 == 0x77 ? 2 : 2 + Decode(p + 2, o, reg, false);
                bool shiftImm = op2 == 0x71 || op2 == 0x72 || op2 == 0x73;
                uint32_t cnt = shiftImm ? p[len] : 0;
                len += shiftImm ? 1 : 0;

                if (o.ad16 || (!o.isReg && o.seg != 3 && o.seg != 2 && o.seg != 0) || (shiftImm && !o.isReg)) len = 0;
                else
                {
                    a.Field(0, 9, off(&cr0));
                    a.Ubfx(9, 9, 2, 2);                     // EM, TS — исключение интерпретатором
                    fail.push_back(a.Cbnz(9));

                    int32_t mmOff = off(&mm[0]);

                    // D(rt) <-> mm[i]
                    auto ldD = [&](int rt, int i)
                    {
                        int32_t o8 = mmOff + 8 * (i & 7);
                        if (o8 % 8 == 0 && o8 / 8 < 4096) a.I(0xFD400000u | ((uint32_t)(o8 / 8) << 10) | (19u << 5) | (uint32_t)rt);
                        else { a.MovX(17, (uint64_t)o8); a.I(0xFC606800u | (17u << 16) | (19u << 5) | (uint32_t)rt); }
                    };
                    auto stD = [&](int rt, int i)
                    {
                        int32_t o8 = mmOff + 8 * (i & 7);
                        if (o8 % 8 == 0 && o8 / 8 < 4096) a.I(0xFD000000u | ((uint32_t)(o8 / 8) << 10) | (19u << 5) | (uint32_t)rt);
                        else { a.MovX(17, (uint64_t)o8); a.I(0xFC206800u | (17u << 16) | (19u << 5) | (uint32_t)rt); }
                    };
                    auto v3 = [&](uint32_t opc, int d, int n, int m2) { a.I(opc | ((uint32_t)m2 << 16) | ((uint32_t)n << 5) | (uint32_t)d); };

                    int dreg = shiftImm ? (o.reg & 7) : (reg & 7);

                    if (op2 == 0x7E)
                    {
                        // MOVD r/m32, mm
                        a.Field(6, 13, mmOff + 8 * (reg & 7));

                        if (o.isReg) a.StoreReg(o.reg, 13, 32);
                        else
                        {
                            address();
                            hostAt(true, 4);
                            a.StoreHost(13, 32);
                        }
                    }
                    else if (op2 == 0x6E)
                    {
                        // MOVD mm, r/m32 (старшая половина — нули)
                        if (o.isReg) a.LoadReg(13, o.reg, 32);
                        else
                        {
                            address();
                            hostAt(false, 4);
                            a.LoadHost(13, 32);
                        }

                        a.Field(7, 13, mmOff + 8 * (reg & 7));
                    }
                    else if (op2 == 0x77)
                    {
                        // EMMS: все регистры x87 пусты
                        a.MovX(13, 0x0303030303030303ull);
                        a.Field(7, 13, off(&fpu.tag[0]));
                    }
                    else
                    {
                        ldD(0, dreg);

                        if (!shiftImm)
                        {
                            if (o.isReg) ldD(1, o.reg);
                            else
                            {
                                address();
                                hostAt(false, 8);
                                a.I(0xFD400081u);                                   // ldr d1, [x4]
                            }
                        }

                        int sz = 0;
                        int g = (int)(op2 & 3);

                        switch (op2)
                        {
                        case 0xFC: case 0xFD: case 0xFE: v3(0x0E208400u | ((uint32_t)(op2 - 0xFC) << 22), 0, 0, 1); break;   // PADDB/W/D
                        case 0xF8: case 0xF9: case 0xFA: v3(0x2E208400u | ((uint32_t)(op2 - 0xF8) << 22), 0, 0, 1); break;   // PSUBB/W/D
                        case 0xDC: case 0xDD: v3(0x2E200C00u | ((uint32_t)(op2 - 0xDC) << 22), 0, 0, 1); break;             // PADDUSB/W
                        case 0xEC: case 0xED: v3(0x0E200C00u | ((uint32_t)(op2 - 0xEC) << 22), 0, 0, 1); break;             // PADDSB/W
                        case 0xD8: case 0xD9: v3(0x2E202C00u | ((uint32_t)(op2 - 0xD8) << 22), 0, 0, 1); break;             // PSUBUSB/W
                        case 0xE8: case 0xE9: v3(0x0E202C00u | ((uint32_t)(op2 - 0xE8) << 22), 0, 0, 1); break;             // PSUBSB/W
                        case 0xD5: v3(0x0E609C00u, 0, 0, 1); break;                                                          // PMULLW
                        case 0xE5: v3(0x0E60C000u, 2, 0, 1); a.I(0x0F108400u | (2u << 5) | 0u); break;                       // PMULHW: smull, shrn #16
                        case 0xF5: v3(0x0E60C000u, 2, 0, 1); v3(0x4EA0BC00u, 0, 2, 2); break;                                // PMADDWD: smull, addp
                        case 0xDB: v3(0x0E201C00u, 0, 0, 1); break;                                                          // PAND
                        case 0xDF: v3(0x0E601C00u, 0, 1, 0); break;                                                          // PANDN: src & ~dst
                        case 0xEB: v3(0x0EA01C00u, 0, 0, 1); break;                                                          // POR
                        case 0xEF: v3(0x2E201C00u, 0, 0, 1); break;                                                          // PXOR
                        case 0x74: case 0x75: case 0x76: v3(0x2E208C00u | ((uint32_t)(op2 - 0x74) << 22), 0, 0, 1); break;   // PCMPEQB/W/D
                        case 0x64: case 0x65: case 0x66: v3(0x0E203400u | ((uint32_t)(op2 - 0x64) << 22), 0, 0, 1); break;   // PCMPGTB/W/D
                        case 0x60: case 0x61: case 0x62: v3(0x0E003800u | ((uint32_t)(op2 - 0x60) << 22), 0, 0, 1); break;   // PUNPCKL: zip1
                        case 0x68: case 0x69: case 0x6A: v3(0x0E007800u | ((uint32_t)(op2 - 0x68) << 22), 0, 0, 1); break;   // PUNPCKH: zip2
                        case 0x6B: a.I(0x6E180400u | (1u << 5) | 0u); a.I(0x0E614800u | (0u << 5) | 0u); break;            // PACKSSDW: ins, sqxtn 4h
                        case 0x63: a.I(0x6E180400u | (1u << 5) | 0u); a.I(0x0E214800u | (0u << 5) | 0u); break;            // PACKSSWB: sqxtn 8b
                        case 0x67: a.I(0x6E180400u | (1u << 5) | 0u); a.I(0x2E212800u | (0u << 5) | 0u); break;            // PACKUSWB: sqxtun 8b
                        default:
                        {
                            // сдвиги на константу: 71 — слова, 72 — двойные слова, 73 — учетверённые; /2 логич. вправо, /4 арифм., /6 влево
                            int esize = op2 == 0x71 ? 16 : (op2 == 0x72 ? 32 : 64);
                            int kind = reg & 7;
                            uint32_t s = cnt;
                            sz = esize;

                            if (kind == 4 && s >= (uint32_t)esize) s = (uint32_t)esize;   // арифм. — знак во все биты

                            if (s == 0) {}
                            else if (kind != 4 && s >= (uint32_t)esize) a.I(0x2F00E400u | 0u);                  // movi d0, #0
                            else if (kind == 2 || kind == 4)
                            {
                                uint32_t immhb = (uint32_t)(2 * esize) - s;                                     // ushr/sshr
                                uint32_t base = kind == 2 ? 0x2F000400u : 0x0F000400u;
                                if (esize == 64) base |= 0x40000000u;                                           // Q=1 для .2D (младшая половина)
                                a.I(base | (immhb << 16) | (0u << 5) | 0u);
                            }
                            else
                            {
                                uint32_t immhb = (uint32_t)esize + s;                                           // shl
                                uint32_t base = 0x0F005400u;
                                if (esize == 64) base |= 0x40000000u;
                                a.I(base | (immhb << 16) | (0u << 5) | 0u);
                            }
                            break;
                        }
                        }

                        (void)sz;
                        (void)g;
                        stD(0, dreg);
                    }

                    if (op2 != 0x77)
                    {
                        a.Field(1, 31, off(&fpu.top));
                        a.Field(7, 31, off(&fpu.tag[0]));
                    }

                    a.MovW(9, op2 == 0x77 ? 0 : 1);
                    a.Field(3, 9, off(&mmxUsed));
                    native = true;
                }
            }
            else if (op2 == 0x2B && (p[2] >> 6) != 3 && !NoMmxJit())
            {
                // MOVNTPS m128, xmm: очистка страниц ядром Windows (KiXMMIZeroPage) — 256 таких команд на страницу
                len = 2 + Decode(p + 2, o, reg, false);

                if (o.ad16 || o.seg != 3 && o.seg != 2 && o.seg != 0) len = 0;
                else
                {
                    a.Field(0, 9, off(&cr0));
                    a.Ubfx(9, 9, 2, 2);                     // EM, TS — исключение интерпретатором
                    fail.push_back(a.Cbnz(9));
                    address();
                    a.Ubfx(9, 2, 0, 4);                     // не выровнено — #GP интерпретатором
                    fail.push_back(a.Cbnz(9));
                    hostAt(true, 16);
                    a.Field(6, 13, off(&xmm[reg & 7]));
                    a.Field(6, 9, off(&xmm[reg & 7]) + 8);
                    a.I(0xA9000000u | (9u << 10) | (4u << 5) | 13u);    // stp x13, x9, [x4]
                    native = true;
                }
            }
            else if ((op2 == 0x6F || op2 == 0x7F) && !NoMmxJit())
            {
                // MOVQ mm, mm/m64 и MOVQ mm/m64, mm (MMX: Half-Life, Quake 2): стек x87 занят MMX — вершина 0, все метки
                len = 2 + Decode(p + 2, o, reg, false);

                if (o.ad16 || (!o.isReg && o.seg != 3 && o.seg != 2 && o.seg != 0)) len = 0;
                else
                {
                    a.Field(0, 9, off(&cr0));
                    a.Ubfx(9, 9, 2, 2);                     // EM, TS — исключение интерпретатором
                    fail.push_back(a.Cbnz(9));

                    int32_t dst = off(&mm[0]) + 8 * (reg & 7);

                    if (op2 == 0x6F)
                    {
                        if (o.isReg) a.Field(6, 13, off(&mm[0]) + 8 * (o.reg & 7));
                        else
                        {
                            address();
                            hostAt(false, 8);
                            a.I(0xF9400000u | (4u << 5) | 13u);         // ldr x13, [x4]
                        }

                        a.Field(7, 13, dst);
                    }
                    else
                    {
                        a.Field(6, 13, dst);

                        if (o.isReg) a.Field(7, 13, off(&mm[0]) + 8 * (o.reg & 7));
                        else
                        {
                            address();
                            hostAt(true, 8);
                            a.I(0xF9000000u | (4u << 5) | 13u);         // str x13, [x4]
                        }
                    }

                    a.Field(1, 31, off(&fpu.top));
                    a.Field(7, 31, off(&fpu.tag[0]));
                    a.MovW(9, 1);
                    a.Field(3, 9, off(&mmxUsed));
                    native = true;
                }
            }
            else if (op2 == 0xAF)
            {
                len = 2 + Decode(p + 2, o, reg, false);

                if (o.ad16 || (!o.isReg && o.seg != 3 && o.seg != 2 && o.seg != 0)) len = 0;
                else
                {
                    loadE(32, false);
                    a.Mov(1, 0);
                    a.LoadReg(0, reg, 32);
                    imul(reg);
                    native = true;
                }
            }
            else if (op2 >= 0x90 && op2 <= 0x9F)
            {
                // SETcc r/m8
                len = 2 + Decode(p + 2, o, reg, false);

                if (o.ad16 || (!o.isReg && o.seg != 3 && o.seg != 2 && o.seg != 0)) len = 0;
                else
                {
                    a.Condition(op2 & 15);

                    if (op2 & 1)
                    {
                        a.MovW(9, 1);
                        a.Eor(6, 6, 9);
                    }

                    if (o.isReg) a.StoreReg(o.reg, 6, 8);
                    else
                    {
                        address();
                        hostAt(true, 1);
                        a.StoreHost(6, 8);
                    }

                    native = true;
                }
            }
            else if (op2 >= 0x40 && op2 <= 0x4F)
            {
                // CMOVcc r32, r/m32 (память читается всегда, как у процессора)
                len = 2 + Decode(p + 2, o, reg, false);

                if (o.ad16 || (!o.isReg && o.seg != 3 && o.seg != 2 && o.seg != 0)) len = 0;
                else
                {
                    loadE(32, false);
                    a.Condition(op2 & 15);
                    size_t skip = (op2 & 1) ? a.Cbnz(6) : a.Cbz(6);
                    a.StoreReg(reg, 0, 32);
                    a.Patch(skip);
                    native = true;
                }
            }
        }

        if (!native)
        {
            // откатить то, что успело попасть в код
            a.Rewind(mark);
            fail.clear();

            uint32_t stepLen = 0;

            if (!SafeLength(start, stepLen, false))
            {
                // переход, прерывание, привилегированная инструкция — блок кончается, дальше интерпретатор
                if (count == 0)
                {
                    return nullptr;
                }

                a.ExitAt(ip, n);
                ended = true;
                break;
            }

            a.MovW(9, ip);
            a.Field(1, 9, a.eipOff);
            a.Call(step);
            stepResult(ip, n);

            // загрузка сегмента: блок плоский — выйти
            uint32_t q = 0;

            while (q < 4 && (start[q] == 0x66 || start[q] == 0x67 || start[q] == 0xF0 || start[q] == 0xF2 || start[q] == 0xF3 ||
                start[q] == 0x26 || start[q] == 0x2E || start[q] == 0x36 || start[q] == 0x3E || start[q] == 0x64 || start[q] == 0x65))
            {
                q++;
            }

            uint8_t sop = start[q];
            uint8_t sop2 = start[q + 1];
            bool segLoad = sop == 0x07 || sop == 0x1F || sop == 0x8E || sop == 0xC4 || sop == 0xC5 ||
                (sop == 0x0F && (sop2 == 0xA1 || sop2 == 0xA9 || sop2 == 0xB2 || sop2 == 0xB4 || sop2 == 0xB5));

            if (segLoad)
            {
                a.Exit(n + 1);
                count++;
                ended = true;
                break;
            }

            stopCheck(ip + stepLen, n + 1);
            count++;
            pos += stepLen;
            continue;
        }

        uint32_t total = k + len;

        // откат: кэш страниц не попал / страница пересекается — инструкцию целиком выполняет интерпретатор
        if (!fail.empty() && coldStubs)
        {
            ColdStub cs;
            cs.fails = fail;
            cs.ip = ip;
            cs.n = n;
            cs.total = total;
            cs.slowStore = slowStore;
            cs.endsBlock = endsBlock;
            cs.fpuInsn = fpuInsn;
            cs.resume = a.Pos();
            cold.push_back(std::move(cs));
        }
        else if (!fail.empty())
        {
            size_t over = endsBlock ? 0 : a.B();

            for (size_t f : fail)
            {
                a.Patch(f);
            }

            if (slowStore)
            {
                // одна запись мимо кэша: значение и адрес ещё в W1, W2
                a.Field(1, 2, off(&jitArgLin));
                a.Field(1, 1, off(&jitArgVal));
                a.MovW(9, slowStore);
                a.Field(1, 9, off(&jitArgBytes));
                a.Call((const void*)&PcCpu::JitSlowStore);
                stepResult(ip, n);
            }
            else
            {
                a.MovW(9, 1);
                a.Field(3, 9, off(&jitFromFail));

                a.MovW(9, ip);
                a.Field(1, 9, a.eipOff);
                a.Call(step);
                stepResult(ip, n);
            }

            if (endsBlock)
            {
                a.Exit(n + 1);
            }
            else if (fpuInsn)
            {
                // после шага интерпретатора W5/X3/X8 испорчены — следующую команду x87 начать заново, из диспетчера
                a.Exit(n + 1);
                a.Patch(over);
            }
            else
            {
                stopCheck(ip + total, n + 1);
                a.Patch(over);
            }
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

        if (cs.slowStore)
        {
            // одна запись мимо кэша: значение и адрес ещё в W1, W2
            a.Field(1, 2, off(&jitArgLin));
            a.Field(1, 1, off(&jitArgVal));
            a.MovW(9, cs.slowStore);
            a.Field(1, 9, off(&jitArgBytes));
            a.Call((const void*)&PcCpu::JitSlowStore);
            stepResult(cs.ip, cs.n);
        }
        else
        {
            a.MovW(9, 1);
            a.Field(3, 9, off(&jitFromFail));
            a.MovW(9, cs.ip);
            a.Field(1, 9, a.eipOff);
            a.Call(step);
            stepResult(cs.ip, cs.n);
        }

        if (cs.endsBlock || cs.fpuInsn)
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


// 16-битный и сегментный код
#include "PcJitA64Seg.inc"
