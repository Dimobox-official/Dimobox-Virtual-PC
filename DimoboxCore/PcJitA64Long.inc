// ============================================================
// JIT для ARM64: 64-битный режим (long mode, CS.L = 1) — Windows 7..11 x64, Linux x86-64
// ============================================================
//
// Подключается из PcJitA64.inc. Блок — инструкции одной страницы; RIP = ripHigh:eip, у блока ripHigh постоянен.
// Регистры гостя — g[0..15] по 64 бита; 32-битная запись обнуляет старшую половину (как у процессора: STR X после
// операции над W). Память — кэш страниц read64/write64 (тег страница + 1, бит 63 — кольцо 3), FS/GS — базы fsBase/gsBase.
// Что генератор не знает — блок кончается на этой инструкции, её выполняет интерпретатор, дальше — новый блок.

namespace
{
    // отладка: DIMOBOX_OFF9 — маска новых команд сессии 9 (1 CDQ/CQO, 2 XCHG, 4 BSR, 8 MOV r, CR8, 16 INC/DEC word)
    int Off9()
    {
        static const int v = []() { char* e = nullptr; size_t len = 0; _dupenv_s(&e, &len, "DIMOBOX_OFF9"); int r = e ? (int)std::strtol(e, nullptr, 0) : 0; free(e); return r; }();
        return v;
    }

    // Выключатель для сравнения холодного старта с прежним путём MOV r64, CRn.
    bool NoReadCr()
    {
        static const bool disabled = []()
        {
            char* value = nullptr;
            _dupenv_s(&value, nullptr, "DIMOBOX_NOREADCR");
            bool off = value && value[0] == '1';
            free(value);
            return off;
        }();
        return disabled;
    }

    // DIMOBOX_OFF28: 1 — RCL/RCR, 2 — MOV moffs. Для сравнения холодного старта.
    int Off28()
    {
        static const int mask = []()
        {
            char* value = nullptr;
            _dupenv_s(&value, nullptr, "DIMOBOX_OFF28");
            const int off = value ? std::atoi(value) : 0;
            free(value);
            return off;
        }();
        return mask;
    }

    // отладка: DIMOBOX_OFF10 — маска новых команд сессии 20
    // (1 CLI/STI, 2 CMC/CLC/STC/CLD/STD, 4 RDTSC, 8 SWAPGS, 16 LDMXCSR/STMXCSR, 32 CLFLUSH, 64 CMPXCHG16B)
    int Off10()
    {
        static const int v = []() { char* e = nullptr; size_t len = 0; _dupenv_s(&e, &len, "DIMOBOX_OFF10"); int r = e ? (int)std::strtol(e, nullptr, 0) : 0; free(e); return r; }();
        return v;
    }

    // цикл обнуления страниц 64-битной Windows (см. PcCpu::JitZeroLoop): длина цикла в байтах или 0
    uint32_t ZeroLoopLen(const uint8_t* p, uint32_t avail)
    {
        static const bool off = []() { char* v = nullptr; size_t len = 0; _dupenv_s(&v, &len, "DIMOBOX_NOZEROLOOP"); bool r = v != nullptr; free(v); return r; }();

        // movntdq [rcx..], xmm0 ×8, add rcx, rax; dec rdx; jnz (ntoskrnl, сразу после «pxor xmm0, xmm0; mov eax, 80h; shr rdx, 7»)
        static const uint8_t nt[47] = { 0x66, 0x0F, 0xE7, 0x01, 0x66, 0x0F, 0xE7, 0x41, 0x10, 0x66, 0x0F, 0xE7, 0x41, 0x20,
            0x66, 0x0F, 0xE7, 0x41, 0x30, 0x48, 0x03, 0xC8, 0x66, 0x0F, 0xE7, 0x41, 0xC0, 0x66, 0x0F, 0xE7, 0x41, 0xD0,
            0x48, 0xFF, 0xCA, 0x66, 0x0F, 0xE7, 0x41, 0xE0, 0x66, 0x0F, 0xE7, 0x41, 0xF0, 0x75, 0xD1 };
        // то же с movaps (одна страница: «mov edx, 20h»)
        static const uint8_t ap[39] = { 0x0F, 0x29, 0x01, 0x0F, 0x29, 0x41, 0x10, 0x0F, 0x29, 0x41, 0x20, 0x0F, 0x29, 0x41, 0x30,
            0x48, 0x03, 0xC8, 0x0F, 0x29, 0x41, 0xC0, 0x0F, 0x29, 0x41, 0xD0, 0x48, 0xFF, 0xCA, 0x0F, 0x29, 0x41, 0xE0,
            0x0F, 0x29, 0x41, 0xF0, 0x75, 0xD9 };

        if (off) return 0;
        if (avail >= sizeof(nt) && !std::memcmp(p, nt, sizeof(nt))) return sizeof(nt);
        if (avail >= sizeof(ap) && !std::memcmp(p, ap, sizeof(ap))) return sizeof(ap);
        return 0;
    }
}

namespace
{
    struct A64X : A64
    {
        static bool XmmImmediate()
        {
            static const bool on = []() { char* v = nullptr; size_t n = 0; _dupenv_s(&v, &n, "DIMOBOX_NOXMMIMM"); bool r = v == nullptr; free(v); return r; }();
            return on;
        }
        // XMM лежат близко к началу PcCpu: ldr/str с постоянным смещением вместо вычисления указателя.
        void XmmQ(bool store, int v, int32_t at)
        {
            uint32_t enc = store ? 0x3D800000u : 0x3DC00000u;
            if (XmmImmediate() && at >= 0 && (at & 15) == 0 && at < 65536)
            {
                I(enc | ((uint32_t)(at / 16) << 10) | (19u << 5) | (uint32_t)v);
                return;
            }
            MovX(17, (uint64_t)(int64_t)at);
            AddX3(17, 19, 17);
            I(enc | (17u << 5) | (uint32_t)v);
        }
        void XmmInt(bool store, int rt, int bits, int32_t at)
        {
            if (XmmImmediate()) { Field(store ? 7 : (bits == 64 ? 6 : 0), rt, at); return; }
            MovX(17, (uint64_t)(int64_t)at);
            AddX3(17, 19, 17);
            I((store ? 0xF9000000u : bits == 64 ? 0xF9400000u : 0xB9400000u) | (17u << 5) | (uint32_t)rt);
        }

        int32_t read64Off = 0, write64Off = 0, fsBaseOff = 0, gsBaseOff = 0;

        // геометрия кэша страниц (заполняется из HostPages64 при трансляции)
        int kPageBits = 10;         // log2(HostPages64)
        int kWriteDelta = 16384;    // смещение write64 относительно read64 в байтах

        // место промаха тега кэша страниц: переход на холодный стаб «заполнить кэш и повторить»
        struct RetrySite
        {
            size_t bcond;           // слово с BCond(NE) после проверки тега
            size_t resume;          // слово продолжения в теле блока (после Host64)
            uint32_t write;         // 1 — запись (таблица write64)
            uint32_t bytes;         // размер доступа (1/2/4/8/16)
            uint32_t fold;          // 1 — X4 остаётся поправкой (доступ [X4, X2]), стаб не складывает
        };
        JVec<RetrySite>* retryOut = nullptr;     // != nullptr — промахи идут в retry-стабы, иначе в fail

        // 64-битные формы
        void AddX3(int rd, int rn, int rm, int lsl = 0) { Reg3(0x8B000000u, rd, rn, rm, lsl); }
        void AddsX(int rd, int rn, int rm) { Reg3(0xAB000000u, rd, rn, rm); }
        void AdcsX(int rd, int rn, int rm) { Reg3(0xBA000000u, rd, rn, rm); }
        void SubsX(int rd, int rn, int rm) { Reg3(0xEB000000u, rd, rn, rm); }
        void SbcsX(int rd, int rn, int rm) { Reg3(0xFA000000u, rd, rn, rm); }
        void AndsX(int rd, int rn, int rm) { Reg3(0xEA000000u, rd, rn, rm); }
        void OrrX(int rd, int rn, int rm, int lsl = 0) { Reg3(0xAA000000u, rd, rn, rm, lsl); }
        void EorX(int rd, int rn, int rm) { Reg3(0xCA000000u, rd, rn, rm); }
        void MovXR(int rd, int rm) { OrrX(rd, 31, rm); }
        void TstX(int rn) { AndsX(31, rn, rn); }
        void AddImmX(int rd, int rn, uint32_t imm) { I(0x91000000u | ((imm & 0xFFF) << 10) | ((uint32_t)rn << 5) | (uint32_t)rd); }
        void SubImmX(int rd, int rn, uint32_t imm) { I(0xD1000000u | ((imm & 0xFFF) << 10) | ((uint32_t)rn << 5) | (uint32_t)rd); }
        void LsrX(int rd, int rn, int s) { I(0xD340FC00u | ((uint32_t)s << 16) | ((uint32_t)rn << 5) | (uint32_t)rd); }
        void LslX(int rd, int rn, int s) { I(0xD3400000u | ((uint32_t)((64 - s) & 63) << 16) | ((uint32_t)(63 - s) << 10) | ((uint32_t)rn << 5) | (uint32_t)rd); }
        void AsrX(int rd, int rn, int s) { I(0x9340FC00u | ((uint32_t)s << 16) | ((uint32_t)rn << 5) | (uint32_t)rd); }
        void RorX(int rd, int rn, int s) { I(0x93C00000u | ((uint32_t)rn << 16) | ((uint32_t)(s & 63) << 10) | ((uint32_t)rn << 5) | (uint32_t)rd); }
        void UbfxX(int rd, int rn, int lsb, int width) { I(0xD3400000u | ((uint32_t)lsb << 16) | ((uint32_t)(lsb + width - 1) << 10) | ((uint32_t)rn << 5) | (uint32_t)rd); }
        void MulX(int rd, int rn, int rm) { I(0x9B007C00u | ((uint32_t)rm << 16) | ((uint32_t)rn << 5) | (uint32_t)rd); }
        void SmulhX(int rd, int rn, int rm) { I(0x9B407C00u | ((uint32_t)rm << 16) | ((uint32_t)rn << 5) | (uint32_t)rd); }

        // x = x + константа (64 бита)
        void AddConstX(int rd, int rn, int64_t v)
        {
            if (v == 0) { if (rd != rn) MovXR(rd, rn); }
            else if (v > 0 && v < 4096) AddImmX(rd, rn, (uint32_t)v);
            else if (v < 0 && v > -4096) SubImmX(rd, rn, (uint32_t)-v);
            else { MovX(9, (uint64_t)v); AddX3(rd, rn, 9); }
        }

        // регистр гостя: 64 и 32 бита (32 — запись X: старшая половина обнуляется), 16, 8 (с REX — младший байт любого)
        void BfiX(int rd, int rn, int lsb, int width) { I(0xB3400000u | ((uint32_t)((64 - lsb) & 63) << 16) | ((uint32_t)(width - 1) << 10) | ((uint32_t)rn << 5) | (uint32_t)rd); }

        // кэш регистров (regCache): индекс и признак «старший байт» (AH CH DH BH без REX) -> регистр хоста или -1
        int CachedG(int index, int bits, bool rex, bool& high) const
        {
            high = bits == 8 && !rex && index >= 4 && index < 8;
            return regCache ? CachedHost64(high ? index - 4 : index) : -1;
        }

        void LoadG(int rt, int index, int bits, bool rex)
        {
            bool high;
            int h = CachedG(index, bits, rex, high);

            if (h >= 0)
            {
                if (bits == 64) MovXR(rt, h);
                else if (bits == 32) Mov(rt, h);
                else Ubfx(rt, h, high ? 8 : 0, bits);
                return;
            }

            if (bits == 64) Field(6, rt, Reg32(index));
            else if (bits == 32) Field(0, rt, Reg32(index));
            else if (bits == 16) Field(4, rt, Reg32(index));
            else Field(2, rt, (!rex && index >= 4 && index < 8) ? Reg32(index - 4) + 1 : Reg32(index));
        }

        void StoreG(int index, int rt, int bits, bool rex)
        {
            bool high;
            int h = CachedG(index, bits, rex, high);

            if (h >= 0)
            {
                if (bits == 64) MovXR(h, rt);
                else if (bits == 32) Mov(h, rt);
                else BfiX(h, rt, high ? 8 : 0, bits);
                return;
            }

            if (bits == 64 || bits == 32) Field(7, rt, Reg32(index));
            else if (bits == 16) Field(5, rt, Reg32(index));
            else Field(3, rt, (!rex && index >= 4 && index < 8) ? Reg32(index - 4) + 1 : Reg32(index));
        }

        // X10 уже указывает на пару тег/поправка. Пока LDP читает её в X11/X4,
        // вычисляем ожидаемый тег последнего байта по X2/X21, используя только X9.
        void CheckHostTag(int bytes)
        {
            static const bool early = getenv("DIMOBOX_NOEARLYLDP") == nullptr;
            auto load = [&]() { I(0xA9400000u | (4u << 10) | (10u << 5) | 11u); }; // ldp x11, x4, [x10]
            if (early) load();
            int last = 2;
            if (bytes > 1) { AddImmX(9, 2, (uint32_t)(bytes - 1)); last = 9; }
            I(0x8B400000u | ((uint32_t)last << 16) | (12u << 10) | (21u << 5) | 9u); // add x9, x21, xLast, lsr #12
            if (!early) load();
            SubsX(31, 11, 9);
        }

        // линейный адрес в X2 -> указатель хоста в X4 (кэш read64/write64); иначе переход в fail
        // fold: X4 — только поправка, доступ — LoadHostR/StoreHostR ([X4, X2]): на команду и такт короче
        void Host64(bool write, int bytes, JVec<size_t>& fail, bool fold = false)
        {
            // SMP, порядок памяти x86 (TSO) на слабом ARM: перед чтением — dmb ishld (чтения не обгоняют чтения),
            // перед записью — dmb ish (запись после всех прежних чтений и записей). Дорого; DIMOBOX_SMPTSO=0 — без барьеров
            if (tso)
            {
                I(write ? 0xD5033BBFu : 0xD50339BFu);
            }

            // проверка общей подпрограммой (в островке рядом): в блоке bl + b.ne вместо 8 команд — код блоков меньше,
            // процессору телефона реже не хватает кэша команд (загрузка Win10 упирается в выборку команд). Портит X30
            int si = bytes == 1 ? 0 : bytes == 2 ? 1 : bytes == 4 ? 2 : bytes == 8 ? 3 : bytes == 16 ? 4 : -1;

            if (si >= 0 && useVeneers && hostThunks[(write ? 5 : 0) + si])
            {
                hostSites[(write ? 5 : 0) + si].push_back(Pos());
                I(0x94000000u);                                     // bl проверка: флаги NE — промах, X4 — поправка
                size_t miss = BCond(NE);
                if (!fold) AddX3(4, 4, 2);
                if (retryOut && retryThunk) retryOut->push_back({ miss, Pos(), (uint32_t)write, (uint32_t)bytes, fold ? 1u : 0u });
                else fail.push_back(miss);
                return;
            }

            // X22 = &read64[0], write64 — следом; X21 — бит кольца 3 (из пролога: кольцо в блоке не меняется)
            UbfxX(10, 2, 12, kPageBits);                                // страница & (HostPages64 - 1)
            AddX3(10, 22, 10, 4);                                   // таблица + index * 16
            if (write) I(0x91400000u | (((uint32_t)kWriteDelta >> 12) << 10) | (10u << 5) | 10u);   // add x10, x10, #delta, lsl #12

            // тег — по последнему байту: доступ через границу страниц не совпадёт (страница конца лежит в другой
            // ячейке) и уйдёт в запасной путь без отдельной проверки смещения
            CheckHostTag(bytes);
            size_t miss = BCond(NE);

            if (!fold) AddX3(4, 4, 2);

            // промах: если есть общий retry-стаб — заполнить кэш и повторить проверку, не уходя в интерпретатор
            if (retryOut && retryThunk) retryOut->push_back({ miss, Pos(), (uint32_t)write, (uint32_t)bytes, fold ? 1u : 0u });
            else fail.push_back(miss);
        }

        void LoadHostN(int rt, int bits) { I((bits == 64 ? 0xF9400000u : bits == 32 ? 0xB9400000u : (bits == 16 ? 0x79400000u : 0x39400000u)) | (4u << 5) | (uint32_t)rt); }
        void StoreHostN(int rt, int bits) { I((bits == 64 ? 0xF9000000u : bits == 32 ? 0xB9000000u : (bits == 16 ? 0x79000000u : 0x39000000u)) | (4u << 5) | (uint32_t)rt); }
        // [X4 + X2] (после Host64 с fold)
        void LoadHostR(int rt, int bits) { I((bits == 64 ? 0xF8606800u : bits == 32 ? 0xB8606800u : (bits == 16 ? 0x78606800u : 0x38606800u)) | (2u << 16) | (4u << 5) | (uint32_t)rt); }
        void StoreHostR(int rt, int bits) { I((bits == 64 ? 0xF8206800u : bits == 32 ? 0xB8206800u : (bits == 16 ? 0x78206800u : 0x38206800u)) | (2u << 16) | (4u << 5) | (uint32_t)rt); }

        // выход с RIP = W0/X0 (64 бита)
        void ExitRegX(uint32_t n)
        {
            // RIP не пишется в память перед поиском: на три команды короче и без чтения того, что только что записано.
            // Отладка: DIMOBOX_NOREGLOOKUP=1
            static const bool noRegLookup = []() { char* v = nullptr; size_t len = 0; _dupenv_s(&v, &len, "DIMOBOX_NOREGLOOKUP"); bool r = v != nullptr; free(v); return r; }();

            if (lookupRegThunk && useVeneers && !NoBlBr() && !noRegLookup)
            {
                MovW(10, n);
                lookupRegSites.push_back(Pos());
                I(0x94000000u);     // bl
                I(0xD61F0200u);     // br x16
                return;
            }

            Field(1, 0, eipOff);
            LsrX(9, 0, 32);
            Field(1, 9, ripHighOff);
            LookupExit(n, true, SigLong);
        }

        // выход на известный RIP другой «половины» (смена ripHigh)
        void ExitAt64(uint64_t rip, uint32_t n)
        {
            MovW(9, (uint32_t)(rip >> 32));
            Field(1, 9, ripHighOff);
            MovW(9, (uint32_t)rip);
            Field(1, 9, eipOff);
            LookupExit(n, true, SigLong);
        }
    };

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
    uint32_t JitModRM64(const uint8_t* p, uint8_t rex, Op64& o, int& regField)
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
}


namespace
{
    // условие x86 (cc 0..15) -> условие ARM по NZCV после ADDS (kind 0), SUBS (1, CF x86 = !C) или логики (2, C = V = 0);
    // -1 — нельзя (PF; у сложения BE/A; у логики B/AE)
    // отладка: DIMOBOX_NOTHUNK=1 — выходы и вызовы интерпретатора встроенные (как раньше)
    bool NoThunks()
    {
        static const bool on = []() { char* v = nullptr; size_t len = 0; _dupenv_s(&v, &len, "DIMOBOX_NOTHUNK"); bool r = v != nullptr; free(v); return r; }();
        return on;
    }

    int NzcvCond(int kind, int cc)
    {
        static const int sub[16] = { VS, VC, CC, CS, EQ, NE, LS, HI, MI, PL, -1, -1, LT, GE, LE, GT };

        if (kind == 0)
        {
            if (cc == 2) return CS;
            if (cc == 3) return CC;
            if (cc == 6 || cc == 7) return -1;
        }
        else if (kind == 3)
        {
            if (cc == 2 || cc == 3 || cc == 6 || cc == 7) return -1;
        }
        else if (kind == 2)
        {
            if (cc == 2 || cc == 3) return -1;
            if (cc == 6) return EQ;
            if (cc == 7) return NE;
        }

        return sub[cc];
    }

    uint32_t X64LengthRaw(const uint8_t* p, bool& ends);

    // При анализе флагов одни и те же команды разбираются десятки раз.
    // Длина зависит только от байтов, поэтому запоминаем её до конца текущего
    // перевода. На следующем блоке эпоха новая: изменения кода гостя не теряются.
    struct LengthMemo64 { uint32_t generation = 0; uint32_t packed = 0; };
    LengthMemo64 gLengthMemo64[4096];
    const uint8_t* gLengthBase64 = nullptr;
    uint32_t gLengthGeneration64 = 1;

    uint32_t X64Length(const uint8_t* p, bool& ends)
    {
        static const bool off = []() { char* v = nullptr; size_t n = 0; _dupenv_s(&v, &n, "DIMOBOX_NOLENGTHMEMO64"); bool r = v != nullptr; free(v); return r; }();
        const uintptr_t offset = (uintptr_t)p - (uintptr_t)gLengthBase64;
        // Временные буферы команд на стыке страниц сюда не входят.
        if (off || !gLengthBase64 || offset >= 4096) return X64LengthRaw(p, ends);
        LengthMemo64& memo = gLengthMemo64[offset];
        if (memo.generation == gLengthGeneration64)
        {
            ends = (memo.packed & 0x100) != 0;
            return memo.packed & 0xFF;
        }
        const uint32_t length = X64LengthRaw(p, ends);
        memo.generation = gLengthGeneration64;
        memo.packed = length | (ends ? 0x100u : 0);
        return length;
    }

    // Флаги арифметики (маска 8D5h), которые может прочитать 64-битный код с команды по смещению off страницы base:
    // вперёд по командам и по обеим ветвям условных переходов (depth — сколько ещё ветвлений разбирать).
    // Флаг «мёртв», если до любого его чтения команда его перезаписывает. Незнакомая команда, выход за страницу,
    // CALL/RET/косвенный переход — все ещё не перезаписанные флаги живы. Как FlagsLiveAt (32 бит), но с REX
    uint32_t FlagsLiveAt64Raw(const uint8_t* base, uint32_t off, int depth);

    // FlagsLiveAt64 с запоминанием в пределах одного перевода: для каждой команды блока анализ шёл заново до 40 команд
    // вперёд по обеим ветвям (квадратично). Результат зависит только от байтов кода — память сбрасывается в начале
    // каждого перевода (gFlagsMemoGen) и при смене страницы. Отладка: DIMOBOX_NOFLAGMEMO=1
    // начало основной копии общих подпрограмм 64-битного JIT (островки — её копии в буфере кода)
    const uint8_t* thunks64Base = nullptr;

    uint32_t gFlagsMemoGen = 1;
    const uint8_t* gFlagsMemoBase = nullptr;
    struct FlagsMemo { uint32_t gen; uint32_t value; };
    FlagsMemo gFlagsMemo[3][4096];

    uint32_t FlagsLiveAt64(const uint8_t* base, uint32_t off, int depth)
    {
        static const bool noMemo = []() { char* v = nullptr; size_t len = 0; _dupenv_s(&v, &len, "DIMOBOX_NOFLAGMEMO"); bool r = v != nullptr; free(v); return r; }();

        if (noMemo || depth < 0 || depth > 2 || off >= 4096)
        {
            return FlagsLiveAt64Raw(base, off, depth);
        }

        if (base != gFlagsMemoBase)
        {
            gFlagsMemoBase = base;
            gFlagsMemoGen++;
        }

        FlagsMemo& e = gFlagsMemo[depth][off];

        if (e.gen != gFlagsMemoGen)
        {
            uint32_t v = FlagsLiveAt64Raw(base, off, depth);
            FlagsMemo& e2 = gFlagsMemo[depth][off];
            e2.gen = gFlagsMemoGen;
            e2.value = v;
            return v;
        }

        return e.value;
    }

    // синхронизация кэша команд после записи кода: обе части блока — одним набором барьеров (CTR_EL0: IDC/DIC —
    // очистка данных или команд не нужна). Отладка: DIMOBOX_LIBCLEAR=1 — как раньше (__clear_cache на каждую часть)
    void JitSyncCode(uint8_t* p1, size_t n1, uint8_t* p2, size_t n2)
    {
        static const bool lib = []() { char* v = nullptr; size_t len = 0; _dupenv_s(&v, &len, "DIMOBOX_LIBCLEAR"); bool r = v != nullptr; free(v); return r; }();

        if (lib)
        {
            if (n1) __builtin___clear_cache((char*)p1, (char*)p1 + n1);
            if (n2) __builtin___clear_cache((char*)p2, (char*)p2 + n2);
            return;
        }

        static const uint64_t ctr = []() { uint64_t v; asm volatile("mrs %0, ctr_el0" : "=r"(v)); return v; }();
        const uintptr_t dline = (uintptr_t)4 << ((ctr >> 16) & 15);
        const uintptr_t iline = (uintptr_t)4 << (ctr & 15);

        auto dc = [&](uint8_t* p, size_t n)
        {
            if (!n) return;
            for (uintptr_t a = (uintptr_t)p & ~(dline - 1), e = (uintptr_t)p + n; a < e; a += dline) asm volatile("dc cvau, %0" :: "r"(a) : "memory");
        };
        auto ic = [&](uint8_t* p, size_t n)
        {
            if (!n) return;
            for (uintptr_t a = (uintptr_t)p & ~(iline - 1), e = (uintptr_t)p + n; a < e; a += iline) asm volatile("ic ivau, %0" :: "r"(a) : "memory");
        };

        if (!((ctr >> 28) & 1))
        {
            dc(p1, n1);
            dc(p2, n2);
        }

        asm volatile("dsb ish" ::: "memory");

        if (!((ctr >> 29) & 1))
        {
            ic(p1, n1);
            ic(p2, n2);
            asm volatile("dsb ish" ::: "memory");
        }

        asm volatile("isb" ::: "memory");
    }

    uint32_t FlagsLiveAt64Raw(const uint8_t* base, uint32_t off, int depth)
    {
        const uint32_t All = 0x8D5, CF = 0x001, PF = 0x004, ZF = 0x040, SF = 0x080, OF = 0x800;
        uint32_t live = 0, covered = 0;

        auto cond = [&](int cc) -> uint32_t
        {
            static const uint32_t m[8] = { OF, CF, ZF, CF | ZF, SF, PF, SF | OF, ZF | SF | OF };
            return m[(cc >> 1) & 7];
        };

        for (int steps = 0; steps < 40; steps++)
        {
            if (off + 16 > 0x1000)
            {
                break;
            }

            const uint8_t* q = base + off;
            uint32_t k = 0;
            bool f2f3 = false;

            while (k < 4 && (q[k] == 0x3E || q[k] == 0x26 || q[k] == 0x36 || q[k] == 0x2E || q[k] == 0x64 || q[k] == 0x65 ||
                q[k] == 0x66 || q[k] == 0x67 || q[k] == 0xF2 || q[k] == 0xF3))
            {
                f2f3 = f2f3 || q[k] == 0xF2 || q[k] == 0xF3;
                k++;
            }

            uint8_t rex = 0;

            if ((q[k] & 0xF0) == 0x40)
            {
                rex = q[k++];
            }

            uint8_t op = q[k];
            uint8_t reg = (q[k + 1] >> 3) & 7;
            uint32_t reads = 0, writes = 0;

            // переходы (и bnd jcc с F2): чтение условия; дальше — обе ветви (в пределах страницы)
            if ((op >= 0x70 && op <= 0x7F) || op == 0xEB || (op == 0x0F && q[k + 1] >= 0x80 && q[k + 1] <= 0x8F) || op == 0xE9)
            {
                bool nearJcc = op == 0x0F;
                bool uncond = op == 0xEB || op == 0xE9;
                uint32_t len = k + (op == 0xEB || (op >= 0x70 && op <= 0x7F) ? 2 : (op == 0xE9 ? 5 : 6));
                int32_t rel = 0;

                if (op == 0xEB || (op >= 0x70 && op <= 0x7F)) rel = (int8_t)q[k + 1];
                else std::memcpy(&rel, q + k + (nearJcc ? 2 : 1), 4);

                if (!uncond)
                {
                    live |= cond(nearJcc ? q[k + 1] : op) & ~covered;
                }

                int64_t target = (int64_t)off + len + rel;
                uint32_t rest = All;

                if (depth > 0 && target >= 0 && target + 16 <= 0x1000)
                {
                    rest = FlagsLiveAt64(base, (uint32_t)target, depth - 1);

                    if (!uncond)
                    {
                        rest |= FlagsLiveAt64(base, off + len, depth - 1);
                    }
                }

                return (live | (rest & ~covered)) & All;
            }

            // F2/F3 — строковые команды и SSE: дальше не разбираем (кроме пересылок SSE ниже)
            if (f2f3 && !(op == 0x0F && (q[k + 1] == 0x10 || q[k + 1] == 0x11 || q[k + 1] == 0x6F || q[k + 1] == 0x7F)))
            {
                break;
            }

            if (op < 0x40 && (op & 7) < 6)
            {
                // ALU; ADC/SBB читают CF
                reads = ((op >> 3) == 2 || (op >> 3) == 3) ? CF : 0;
                writes = All;
            }
            else if (op == 0xC0 || op == 0xC1 || op == 0xD0 || op == 0xD1)
            {
                // сдвиг на константу (0 — флаги не меняются); RCL/RCR читают CF
                uint32_t cnt = 1;

                if (op == 0xC0 || op == 0xC1)
                {
                    bool ends = false;
                    uint32_t l = X64Length(q, ends);

                    if (l == 0) break;
                    cnt = q[l - 1] & ((rex & 8) && op == 0xC1 ? 63 : 31);
                }

                // RCL/RCR 8/16 бит: счёт по модулю 9/17 может стать 0 — не считаем, что флаги перезаписаны
                reads = (reg == 2 || reg == 3) ? CF : 0;
                if (cnt) writes = reg >= 4 ? (CF | PF | ZF | SF | OF) : (reg <= 1 ? (CF | OF) : 0);
            }
            else if (op == 0xD2 || op == 0xD3)
            {
                // сдвиг на CL: счёт может быть 0 — флаги не перезаписаны наверняка; RCL/RCR читают CF
                reads = (reg == 2 || reg == 3) ? CF : 0;
            }
            else if (op == 0x80 || op == 0x81 || op == 0x83)
            {
                reads = (reg == 2 || reg == 3) ? CF : 0;
                writes = All;
            }
            else if (op == 0x84 || op == 0x85 || op == 0xA8 || op == 0xA9)
            {
                writes = All;
            }
            else if (op == 0x69 || op == 0x6B)
            {
                // IMUL: SF/ZF/AF/PF «не определены» — не считаем перезаписанными
                writes = CF | OF;
            }
            else if (op == 0xF6 || op == 0xF7)
            {
                // TEST, NEG — все; NOT — ничего; MUL/IMUL — CF и OF; DIV/IDIV — ничего
                writes = (reg == 0 || reg == 1 || reg == 3) ? All : (reg == 4 || reg == 5) ? CF | OF : 0;
            }
            else if (op == 0xFE || op == 0xFF)
            {
                if (reg == 0 || reg == 1) writes = All & ~CF;
                else if (!(op == 0xFF && reg == 6)) break;
            }
            else if ((op >= 0x50 && op <= 0x5F) || (op >= 0x88 && op <= 0x8B) || op == 0x8D || (op >= 0x90 && op <= 0x99) ||
                (op >= 0xB0 && op <= 0xBF) || op == 0xC6 || op == 0xC7 || op == 0x68 || op == 0x6A || op == 0x63 ||
                (op >= 0xA0 && op <= 0xA3))
            {
                // пересылки, LEA, PUSH/POP, XCHG, MOVSXD, CDQE/CQO — флагов не касаются
            }
            else if (op == 0x0F)
            {
                uint8_t o2 = q[k + 1];

                if (o2 == 0xAF)
                {
                    writes = CF | OF;
                }
                else if (o2 == 0x2E || o2 == 0x2F)
                {
                    // (U)COMISS/SD: ZF PF CF по сравнению, OF SF AF = 0
                    writes = All;
                }
                else if ((o2 >= 0x90 && o2 <= 0x9F) || (o2 >= 0x40 && o2 <= 0x4F))
                {
                    reads = cond(o2);       // SETcc, CMOVcc
                }
                else if (!(o2 == 0xB6 || o2 == 0xB7 || o2 == 0xBE || o2 == 0xBF || o2 == 0x1F || o2 == 0x10 || o2 == 0x11 ||
                    o2 == 0x28 || o2 == 0x29 || o2 == 0x6E || o2 == 0x6F || o2 == 0x7E || o2 == 0x7F || (o2 >= 0x60 && o2 <= 0x6B) ||
                    (o2 >= 0x71 && o2 <= 0x76) || (o2 >= 0xD1 && o2 <= 0xFE) || (o2 >= 0x54 && o2 <= 0x5F)))
                {
                    break;
                }
            }
            else
            {
                break;
            }

            live |= reads & ~covered;
            covered |= writes;

            if ((covered & All) == All)
            {
                return live & All;
            }

            bool ends = false;
            uint32_t len = X64Length(q, ends);

            if (len == 0)
            {
                break;
            }

            off += len;
        }

        return (live | ~covered) & All;
    }

    // длина инструкции x86-64 (64-битный режим); 0 — не знаем (VEX/EVEX, недопустимые в 64 бит).
    // ends — после неё блок продолжать нельзя (смена режима, сегментов, CR, прерывания, переходы через стек и т. п.)
    uint32_t X64LengthRaw(const uint8_t* p, bool& ends)
    {
        uint32_t k = 0;
        bool p66 = false, p67 = false;
        uint8_t rex = 0;

        ends = false;

        while (k < 14)
        {
            uint8_t b = p[k];

            if (b == 0x66) p66 = true;
            else if (b == 0x67) p67 = true;
            else if (b == 0xF0 || b == 0xF2 || b == 0xF3 || b == 0x26 || b == 0x2E || b == 0x36 || b == 0x3E || b == 0x64 || b == 0x65) {}
            else break;

            k++;
        }

        if ((p[k] & 0xF0) == 0x40)
        {
            rex = p[k++];
        }

        if (k >= 14)
        {
            return 0;
        }

        uint8_t op = p[k++];
        bool modrm = false;
        uint32_t imm = 0;
        uint32_t iz = p66 ? 2 : 4;

        auto modrmLen = [&](uint32_t at) -> uint32_t
        {
            uint8_t m = p[at];
            int mod = m >> 6, rm = m & 7;
            uint32_t n = 1;

            if (mod == 3) return n;

            if (rm == 4)
            {
                uint8_t sib = p[at + 1];
                n++;
                if (mod == 0 && (sib & 7) == 5) n += 4;
            }
            else if (rm == 5 && mod == 0)
            {
                n += 4;
            }

            if (mod == 1) n += 1;
            else if (mod == 2) n += 4;

            return n;
        };

        if (op == 0x0F)
        {
            uint8_t op2 = p[k++];

            if (op2 == 0x38)
            {
                k++;
                return k + modrmLen(k);
            }

            if (op2 == 0x3A)
            {
                k++;
                return k + modrmLen(k) + 1;
            }

            if (op2 == 0x0F) return 0;      // 3DNow

            // без ModRM
            if (op2 == 0x05 || op2 == 0x06 || op2 == 0x07 || op2 == 0x08 || op2 == 0x09 || op2 == 0x0B || (op2 >= 0x30 && op2 <= 0x37) ||
                op2 == 0x77 || op2 == 0xA0 || op2 == 0xA1 || op2 == 0xA2 || op2 == 0xA8 || op2 == 0xA9 || op2 == 0xAA || (op2 >= 0xC8 && op2 <= 0xCF))
            {
                // SYSCALL, CLTS, SYSRET, INVD, WBINVD, UD2, WRMSR, RDTSC, RDMSR, RDPMC, SYSENTER/EXIT, GETSEC, PUSH/POP FS/GS, CPUID, RSM
                ends = !(op2 == 0x31 || op2 == 0xA2 || (op2 >= 0xC8 && op2 <= 0xCF) || op2 == 0x77);
                return k;
            }

            if (op2 >= 0x80 && op2 <= 0x8F) { ends = true; return k + 4; }

            uint32_t ib = (op2 >= 0x70 && op2 <= 0x73) || op2 == 0xA4 || op2 == 0xAC || op2 == 0xBA || op2 == 0xC2 ||
                op2 == 0xC4 || op2 == 0xC5 || op2 == 0xC6 ? 1 : 0;

            // системные: LGDT/LIDT/SWAPGS/INVLPG…, LLDT/LTR, MOV CR/DR, LMSW, XRSTOR/FXRSTOR — блок кончается.
            // Кроме чтения CR и записи CR8 (IRQL): интерпретатор сам выставит jitStop, если нужно
            bool cr8Write = op2 == 0x22 && (rex & 4) && ((p[k] >> 3) & 7) == 0;
            ends = op2 == 0x00 || op2 == 0x01 || op2 == 0x21 || (op2 == 0x22 && !cr8Write) || op2 == 0x23 || op2 == 0xAE;

            return k + modrmLen(k) + ib;
        }

        switch (op)
        {
        case 0x06: case 0x07: case 0x0E: case 0x16: case 0x17: case 0x1E: case 0x1F: case 0x27: case 0x2F: case 0x37: case 0x3F:
        case 0x60: case 0x61: case 0x62: case 0x82: case 0x9A: case 0xC4: case 0xC5: case 0xCE: case 0xD4: case 0xD5: case 0xD6: case 0xEA:
            return 0;
        }

        if (op < 0x40 && (op & 7) < 4) modrm = true;
        else if (op < 0x40 && (op & 7) == 4) imm = 1;
        else if (op < 0x40 && (op & 7) == 5) imm = iz;
        else if (op >= 0x50 && op <= 0x5F) {}
        else if (op == 0x63) modrm = true;
        else if (op == 0x68) imm = iz;
        else if (op == 0x69) { modrm = true; imm = iz; }
        else if (op == 0x6A) imm = 1;
        else if (op == 0x6B) { modrm = true; imm = 1; }
        else if (op >= 0x6C && op <= 0x6F) {}
        else if (op >= 0x70 && op <= 0x7F) { imm = 1; ends = true; }
        else if (op == 0x80 || op == 0x83 || op == 0xC0 || op == 0xC1 || op == 0xC6) { modrm = true; imm = 1; }
        else if (op == 0x81 || op == 0xC7) { modrm = true; imm = iz; }
        else if (op >= 0x84 && op <= 0x8F) { modrm = true; ends = op == 0x8E; }
        else if (op >= 0x90 && op <= 0x9F) { ends = op == 0x9D || op == 0x9B; }      // POPF — IF/TF
        else if (op >= 0xA0 && op <= 0xA3) imm = p67 ? 4 : 8;
        else if (op >= 0xA4 && op <= 0xA7) {}
        else if (op == 0xA8) imm = 1;
        else if (op == 0xA9) imm = iz;
        else if (op >= 0xAA && op <= 0xAF) {}
        else if (op >= 0xB0 && op <= 0xB7) imm = 1;
        else if (op >= 0xB8 && op <= 0xBF) imm = (rex & 8) ? 8 : iz;
        else if (op == 0xC2) { imm = 2; ends = true; }
        else if (op == 0xC3) ends = true;
        else if (op == 0xC8) imm = 3;
        else if (op == 0xC9) {}
        else if (op == 0xCA) { imm = 2; ends = true; }
        else if (op == 0xCB || op == 0xCC || op == 0xCF) ends = true;
        else if (op == 0xCD) { imm = 1; ends = true; }
        else if (op >= 0xD0 && op <= 0xD3) modrm = true;
        else if (op == 0xD7) {}
        else if (op >= 0xD8 && op <= 0xDF) modrm = true;
        else if (op >= 0xE0 && op <= 0xE3) { imm = 1; ends = true; }
        else if (op >= 0xE4 && op <= 0xE7) imm = 1;
        else if (op == 0xE8 || op == 0xE9) { imm = 4; ends = true; }
        else if (op == 0xEB) { imm = 1; ends = true; }
        else if (op >= 0xEC && op <= 0xEF) {}
        else if (op == 0xF1 || op == 0xF4) ends = true;
        else if (op == 0xF5 || (op >= 0xF8 && op <= 0xFD)) { ends = op == 0xFA || op == 0xFB; }    // CLI/STI
        else if (op == 0xF6 || op == 0xF7)
        {
            modrm = true;
            if (((p[k] >> 3) & 7) < 2) imm = op == 0xF6 ? 1 : iz;
        }
        else if (op == 0xFE) modrm = true;
        else if (op == 0xFF)
        {
            modrm = true;
            int r = (p[k] >> 3) & 7;
            ends = r >= 2 && r <= 5;        // CALL/JMP (и дальние)
        }
        else return 0;

        return k + (modrm ? modrmLen(k) : 0) + imm;
    }
}


// атомарные команды ARMv8.1 (LSE: CAS, LDADD, SWP…) есть у процессора; DIMOBOX_NOLSE=1 — не использовать
static bool LseAtomics()
{
    static const bool on = []()
    {
        char* v = nullptr;
        size_t len = 0;
        _dupenv_s(&v, &len, "DIMOBOX_NOLSE");
        bool off = v != nullptr;
        free(v);
#if defined(__linux__) || defined(__ANDROID__)
        return !off && (getauxval(AT_HWCAP) & (1ul << 8)) != 0;      // HWCAP_ATOMICS
#else
        (void)off;
        return false;
#endif
    }();

    return on;
}


uint8_t* PcCpu::JitCompile64(uint32_t startEip, uint32_t lin, const uint8_t* code)
{
    A64X a;

    // Анализ и разбор длин не используют результаты предыдущего перевода.
    gLengthBase64 = code - (lin & 0xFFF);
    if (++gLengthGeneration64 == 0)
    {
        std::memset(gLengthMemo64, 0, sizeof(gLengthMemo64));
        gLengthGeneration64 = 1;
    }
    gFlagsMemoGen++;

    // буфер команд — из запаса (тысячи блоков в секунду на загрузке Windows: без запаса ~10 перевыделений на блок,
    // malloc/free занимали ~3% времени)
    static std::vector<uint32_t> wPool;     // переводит только поток машины
    struct WBack { std::vector<uint32_t>& w; std::vector<uint32_t>& pool; ~WBack() { w.swap(pool); } };
    a.w.swap(wPool);
    a.w.clear();
    if (a.w.capacity() < 8192) a.w.reserve(8192);
    WBack wBack{ a.w, wPool };

    auto off = [&](const void* p) { return (int32_t)((const uint8_t*)p - (const uint8_t*)this); };

    a.gOff = off(&g[0]);
    a.eflagsOff = off(&eflags);
    a.eipOff = off(&eip);
    a.faultEipOff = off(&jitFaultEip);
    a.cplOff = off(&cpl);
    a.longRegs = true;

    // таблицы чётности и флагов перед read64 (код блоков читает их от X22, X20 — RBP гостя)
    static_assert(offsetof(PcCpu, jitFlagTab) == offsetof(PcCpu, jitParity) + 256 && offsetof(PcCpu, read64) == offsetof(PcCpu, jitFlagTab) + 256,
        "jitParity/jitFlagTab должны лежать вплотную перед read64");

    if (!jitParity[0])
    {
        std::memcpy(jitParity, Parity.v, sizeof(jitParity));
        std::memcpy(jitFlagTab, Parity.flags, sizeof(jitFlagTab));
    }
    // отладка: DIMOBOX_NOREGS64=1 — регистры гостя только в памяти
    static const bool noRegs = []() { char* v = nullptr; size_t len = 0; _dupenv_s(&v, &len, "DIMOBOX_NOREGS64"); bool r = v != nullptr; free(v); return r; }();
    // отладка: DIMOBOX_NORETRY64=1 — промахи кэша страниц сразу в интерпретатор (без retry-стаба)
    static const bool noRetry = []() { char* v = nullptr; size_t len = 0; _dupenv_s(&v, &len, "DIMOBOX_NORETRY64"); bool r = v != nullptr; free(v); return r; }();
    a.regCache = !noRegs;
    a.budgetOff = off(&jitBudget);
    a.stopOff = off(&jitStop);
    a.lastSlotOff = off(&jitLastSlot);
    {
        static const bool noSplitExits = []() { char* v = nullptr; size_t len = 0; _dupenv_s(&v, &len, "DIMOBOX_NOSPLIT"); bool r = v != nullptr; free(v); return r; }();
        a.splitExits = !noSplitExits;
    }
    // SMP: порядок памяти x86 — барьеры в Host64 (DIMOBOX_SMPTSO=0 — выключить)
    {
        static const bool tsoOff = []() { char* v = nullptr; size_t len = 0; _dupenv_s(&v, &len, "DIMOBOX_SMPTSO"); bool r = v && v[0] == '0'; free(v); return r; }();
        a.tso = smpLive && !tsoOff;     // до запуска остальных процессоров — без барьеров (SmpLive: JIT заново)
    }

    a.read64Off = off(&read64[0]);
    a.hostTableOff = a.read64Off;
    a.write64Off = off(&write64[0]);

    // Host64 считает, что write64 лежит сразу за read64; размер — степень двойки, дельта кодируется add #imm,lsl#12
    {
        int bits = 0;
        for (int n = HostPages64; n > 1; n >>= 1) bits++;
        const int delta = HostPages64 * 16;
        if ((1 << bits) != HostPages64 || a.write64Off - a.read64Off != delta || (delta & 4095) != 0 || (delta >> 12) > 4095)
        {
            return nullptr;
        }
        a.kPageBits = bits;
        a.kWriteDelta = delta;
    }

    a.fsBaseOff = off(&fsBase);
    a.gsBaseOff = off(&gsBase);
    a.ripHighOff = off(&ripHigh);
    a.epochOff = off(&jitEpoch);
    a.userEpochOff = off(&jitUserEpoch);
    a.fastOff = off(&jitFastTable);
    a.codeGenOff = off(&jitCodeGenMirror);
    a.ramBaseOff = off(&jitRamBase);

    const void* step = (const void*)&PcCpu::JitStep;
    const void* fill = (const void*)&PcCpu::JitFill64;
    const uint64_t high = (uint64_t)ripHigh << 32;

    // общая подпрограмма «интерпретатор из блока»: выгрузка кэша регистров, JitStep, загрузка — один раз на процесс,
    // в блоке вместо ~20 команд остаётся вызов (код блоков втрое меньше: буфер реже переполняется и сбрасывается)
    // общие подпрограммы (один раз на процесс; смещения полей PcCpu одинаковы у всех машин):
    // эпилог, выход через таблицу быстрых переходов, «интерпретатор из блока» — в блоке вместо десятков команд
    // остаётся переход (код блоков в разы меньше: буфер реже переполняется и сбрасывается целиком)
    if (a.regCache)
    {
        static uint8_t* thunks = nullptr;
        static size_t thunkLen = 0;
        static const void* tStep = nullptr;
        static const void* tEpi = nullptr;
        static const void* tLookup = nullptr;
        static const void* tLookupReg = nullptr;
        static const void* tFail = nullptr;
        static const void* tRetry = nullptr;
        static const void* tHost[10] = {};
        static const void* tFlags[4] = {};
        static const void* tChainC = nullptr;       // хвост сцепки (со счётом бюджета в основном пути)
        static const void* tChainU = nullptr;       // хвост сцепки «вперёд» (без счёта)
        static const void* tUnlinkC = nullptr;      // начальное значение ячейки: выход в диспетчер
        static const void* tUnlinkU = nullptr;

        if (!thunks)
        {
            A64X t = a;
            auto mark = [&]() { return t.w.size() * 4; };

            // «интерпретатор»: выгрузка регистров, JitStep, загрузка (вызов через blr, возврат ret)
            size_t stepAt = mark();
            t.I(0xF81F0FFEu);           // str x30, [sp, #-16]!
            t.SpillRegs();
            t.I(0xAA1303E0u);           // mov x0, x19
            t.CallFar(step);
            t.FillRegs();
            t.I(0xF84107FEu);           // ldr x30, [sp], #16
            t.I(0xD65F03C0u);           // ret

            // эпилог (W0 — результат)
            size_t epiAt = mark();
            t.EpilogueBody();

            // компактные хвосты ChainExit: в блоке bl сюда (x30 -> данные: EIP, число команд, ячейка, адрес горячего b)
            // вместо ~15 своих слов. Ячейка сначала указывает на «выход несвязанного», потом — на блок назначения
            auto addX9X30_8 = [&]() { t.I(0x91002000u | (30u << 5) | 9u); };       // add x9, x30, #8: ячейка
            size_t unlinkCAt = mark();
            addX9X30_8();
            t.Field(7, 9, t.lastSlotOff);
            t.MovW(0, 0);
            t.EpilogueBody();
            size_t unlinkUAt = mark();
            t.I(0xB9400000u | (1u << 10) | (30u << 5) | 10u);                       // ldr w10, [x30, #4]: число команд
            t.SubBudgetReg(10);
            addX9X30_8();
            t.Field(7, 9, t.lastSlotOff);
            t.MovW(0, 0);
            t.EpilogueBody();
            size_t chainCAt = mark();
            t.I(0xB9400000u | (30u << 5) | 9u);                                     // ldr w9, [x30]: EIP
            t.Field(1, 9, t.eipOff);
            size_t overC = t.BCond(LE);                                             // бюджет кончился (флаги от subs блока)
            t.I(0xF9400000u | (1u << 10) | (30u << 5) | 16u);                       // ldr x16, [x30, #8]: ячейка
            t.I(0xD61F0200u);                                                       // br x16
            t.PatchTo(overC, unlinkCAt / 4);           // mark() — в байтах, PatchTo — в словах
            size_t chainUAt = mark();
            t.I(0xB9400000u | (30u << 5) | 9u);
            t.Field(1, 9, t.eipOff);
            t.I(0xF9400000u | (1u << 10) | (30u << 5) | 16u);
            t.I(0xD61F0200u);

            // оживление ячеек после смены CR3: страница кода — в read64 вызовом C++, без выхода в диспетчер
            {
                static const bool noReviveFill = []() { char* v = nullptr; size_t len = 0; _dupenv_s(&v, &len, "DIMOBOX_NOREVIVEFILL"); bool r = v != nullptr; free(v); return r; }();
                if (!noReviveFill) t.reviveFill = (const void*)&PcCpu::JitReviveFill;
            }

            // выход через таблицу: W10 — число команд
            size_t lookupAt = mark();
            t.SubBudgetReg(10);
            t.lookupRet = !A64X::NoBlBr();
            t.LookupTail(true, SigLong);

            size_t lookupRegAt = mark();
            t.SubBudgetReg(10);
            t.LookupTail(true, SigLong, true);
            t.lookupRet = false;

            // команда интерпретатором прямо из блока: W9 — её RIP, W10 — номер в блоке, W11 — RIP следующей,
            // W12 — ожидаемый ripHigh. Всё в порядке — назад в блок; иначе выход (как stepResult и проверки за ним)
            // вызов: W9 = RIP, W10 = длина | номер << 8, затем bl (FailCall); возврат — обычный ret
            size_t failAt = mark();
            t.I(0xD100C3FFu);           // sub sp, sp, #48
            t.I(0xF9000000u | (4u << 10) | (31u << 5) | 30u);                      // str x30, [sp, #32]
            t.UbfxX(11, 10, 0, 8);
            t.Add(11, 9, 11);                                                        // RIP следующей
            t.UbfxX(10, 10, 8, 16);
            t.Field(0, 12, t.ripHighOff);
            for (int r : { 9, 10, 11, 12 }) t.I(0xF9000000u | ((uint32_t)(r - 9) << 10) | (31u << 5) | (uint32_t)r);
            t.Field(1, 9, t.eipOff);
            t.SpillRegs();
            t.I(0xAA1303E0u);
            t.CallFar(step);
            t.FillRegs();
            for (int r : { 9, 10, 11, 12 }) t.I(0xF9400000u | ((uint32_t)(r - 9) << 10) | (31u << 5) | (uint32_t)r);
            t.I(0xF9400000u | (4u << 10) | (31u << 5) | 30u);
            t.I(0x9100C3FFu);           // add sp, sp, #48
            size_t bad = t.Cbnz(0);
            t.Field(0, 13, t.eipOff);
            t.Subs(31, 13, 11);
            size_t moved = t.BCond(NE);
            t.Field(0, 13, t.ripHighOff);
            t.Subs(31, 13, 12);
            size_t far = t.BCond(NE);
            t.Field(2, 13, t.stopOff);
            size_t stop = t.Cbnz(13);
            t.I(0xD65F03C0u);           // ret
            t.Patch(moved); t.Patch(far); t.Patch(stop);
            t.AddImm(10, 10, 1);
            t.SubBudgetReg(10);
            t.MovW(0, 0);
            t.EpilogueBody();
            t.Patch(bad);
            t.CmpImm(0, 2);
            size_t fault = t.BCond(NE);
            t.Field(1, 9, t.eipOff);
            t.SubBudgetReg(10);
            t.MovW(0, 0);
            t.EpilogueBody();
            t.Patch(fault);
            t.Field(1, 9, t.faultEipOff);
            t.SubBudgetReg(10);
            t.MovW(0, 0x10000);
            t.EpilogueBody();

            // retry-стаб: промах тега кэша страниц в Host64. Вход: X2 = линейный адрес, X30 = &параметры
            // (биты 0..31 — смещение продолжения от X30 в байтах со знаком; 32..55 — смещение fail-пути;
            // бит 56 — запись; 57..63 — размер доступа). Заполнение кэша через C++ и повторная проверка тега
            size_t retryAt = mark();
            auto stp_ = [&](int r1, int r2, int o) { t.I(0xA9000000u | ((uint32_t)(o / 8) << 15) | ((uint32_t)r2 << 10) | (31u << 5) | (uint32_t)r1); };
            auto ldp_ = [&](int r1, int r2, int o) { t.I(0xA9400000u | ((uint32_t)(o / 8) << 15) | ((uint32_t)r2 << 10) | (31u << 5) | (uint32_t)r1); };
            auto ldr_ = [&](int d, int n, int o) { t.I(0xF9400000u | ((uint32_t)(o / 8) << 10) | ((uint32_t)n << 5) | (uint32_t)d); };
            auto str_ = [&](int d, int n, int o) { t.I(0xF9000000u | ((uint32_t)(o / 8) << 10) | ((uint32_t)n << 5) | (uint32_t)d); };

            t.I(0xD103C3FFu);           // sub sp, sp, #240
            stp_(0, 1, 0);              // ВСЕ caller-saved x0-x17: блок может держать в любом живое значение
            stp_(2, 3, 16);             // (например CALL r/m64: x13 жив через Host64 записи push64)
            stp_(4, 5, 32);
            stp_(6, 7, 48);
            stp_(8, 9, 64);
            stp_(10, 11, 80);
            stp_(12, 13, 96);
            stp_(14, 15, 112);
            stp_(16, 17, 128);
            stp_(29, 30, 144);
            t.I(0xD53B4209u);           // mrs x9, nzcv: флаги блока переживают вызов C++
            str_(9, 31, 160);
            t.I(0xAA1303E0u);           // mov x0, x19 (PcCpu)
            t.I(0xAA0203E1u);           // mov x1, x2 (линейный адрес)
            t.I(0xF9400000u | (30u << 5) | 9u);          // ldr x9, [x30]: параметры
            t.UbfxX(2, 9, 56, 1);       // w2 = запись
            t.CallFar(fill);
            size_t rFail = t.Cbnz(0);   // не заполнено (MMIO, страница с кодом, #PF) — команда интерпретатором
            ldr_(30, 31, 152);          // x30 = &параметры (лежал в паре с x29)
            t.I(0xF9400000u | (30u << 5) | 9u);          // ldr x9, [x30]
            t.UbfxX(10, 9, 57, 6);      // x10 = размер доступа - 1 (6 бит: до 64 байт — серии PUSH/POP; бит 63 — fold)
            t.UbfxX(12, 9, 56, 1);      // x12 = запись
            ldp_(2, 3, 16);             // x2 = линейный адрес
            t.UbfxX(11, 2, 12, t.kPageBits);
            t.AddX3(11, 22, 11, 4);     // &read64[index]
            size_t rRead = t.Cbz(12);   // чтение — без смещения на write64
            t.I(0x91400000u | (((uint32_t)t.kWriteDelta >> 12) << 10) | (11u << 5) | 11u);   // add x11, x11, #delta, lsl #12
            t.Patch(rRead);
            t.AddX3(10, 2, 10);         // последний байт = адрес + (размер - 1)
            t.I(0x8B400000u | (10u << 16) | (12u << 10) | (21u << 5) | 10u);   // add x10, x21, x10, lsr #12: тег
            t.I(0xF9400000u | (11u << 5) | 12u);         // ldr x12, [x11]
            t.SubsX(31, 12, 10);
            size_t rMiss = t.BCond(NE); // тег всё равно не сошёлся — в fail
            t.I(0xF9400000u | (1u << 10) | (11u << 5) | 4u);         // ldr x4, [x11, #8]: поправка
            t.I(0xF9400000u | (30u << 5) | 9u);          // ldr x9, [x30]
            t.I(0xB7000000u | (31u << 19) | (2u << 5) | 9u);         // tbnz x9, #63, +8: fold — X4 остаётся поправкой
            t.AddX3(4, 4, 2);
            t.Sxtw(17, 9);              // смещение продолжения (low32 со знаком)
            t.AddX3(17, 30, 17);
            // успех: восстановить всё, кроме x4 (там свежий указатель хоста) и x17 (там адрес продолжения)
            ldr_(9, 31, 160);
            t.I(0xD51B4209u);           // msr nzcv, x9
            ldp_(0, 1, 0);
            ldp_(2, 3, 16);
            ldr_(5, 31, 40);
            ldp_(6, 7, 48);
            ldp_(8, 9, 64);
            ldp_(10, 11, 80);
            ldp_(12, 13, 96);
            ldp_(14, 15, 112);
            ldr_(16, 31, 128);
            ldp_(29, 30, 144);
            t.I(0x9103C3FFu);           // add sp, sp, #240
            t.I(0xD61F0220u);           // br x17
            // fail: полное восстановление и переход на fail-путь команды (интерпретатор)
            t.Patch(rFail);
            t.Patch(rMiss);
            ldr_(30, 31, 152);
            t.I(0xF9400000u | (30u << 5) | 9u);
            t.I(0x93400000u | (32u << 16) | (55u << 10) | (9u << 5) | 17u);   // sbfx x17, x9, #32, #24
            t.AddX3(17, 30, 17);
            ldr_(9, 31, 160);
            t.I(0xD51B4209u);           // msr nzcv, x9
            ldp_(0, 1, 0);
            ldp_(2, 3, 16);
            ldp_(4, 5, 32);
            ldp_(6, 7, 48);
            ldp_(8, 9, 64);
            ldp_(10, 11, 80);
            ldp_(12, 13, 96);
            ldp_(14, 15, 112);
            ldr_(16, 31, 128);
            ldp_(29, 30, 144);
            t.I(0x9103C3FFu);           // add sp, sp, #240
            t.I(0xD61F0220u);           // br x17

            // проверка кэша страниц (Host64 через bl): X2 — адрес; выход — флаги (NE — промах), X4 — поправка до хоста.
            // Портит X9, X10, X11 (как встроенная проверка)
            size_t hostAt[10];

            for (int wr = 0; wr < 2; wr++)
            {
                for (int si = 0; si < 5; si++)
                {
                    int bytes = 1 << si;
                    hostAt[wr * 5 + si] = mark();
                    t.UbfxX(10, 2, 12, t.kPageBits);
                    t.AddX3(10, 22, 10, 4);
                    if (wr) t.I(0x91400000u | (((uint32_t)t.kWriteDelta >> 12) << 10) | (10u << 5) | 10u);
                    t.CheckHostTag(bytes);
                    t.I(0xD65F03C0u);                                                               // ret
                }
            }

            // сборка EFLAGS (FlagsMerge): те же команды, что в блоке, и ret
            size_t flagAt[4];
            {
                static const int carryOf[4] = { 0, 1, 2, 3 };
                static const uint32_t mergeOf[4] = { 0x8D5, 0x8D5, 0x8D5, 0x8D4 };

                for (int k = 0; k < 4; k++)
                {
                    flagAt[k] = mark();
                    t.BuildFlags(carryOf[k], k != 0, k != 0, 0x8D5);
                    t.MergeFlags(mergeOf[k]);
                    t.I(0xD65F03C0u);                                                               // ret
                }
            }

            // вход в блок: пролог (одинаковый у всех блоков), затем br x1 — тело блока
            size_t entryAt = mark();
            t.Prologue(Parity.v);
            t.I(0xD61F0020u);           // br x1

            size_t bytes = t.w.size() * 4;
            // сразу перед буфером кода (подсказка адреса): переходники блоков из первых 128 МБ — прямым b, без литерала
            size_t thunkBytes = (bytes + 4095) & ~(size_t)4095;
            uint8_t* p = nullptr;

            if (jit && jit->code)
            {
                // несколько мест вокруг начала буфера: ядро даёт адрес-подсказку, только если он свободен
                for (int64_t d : { -1, -2, -4, -8, -16, -32, -64 })
                {
                    uint8_t* hint = jit->code + d * (1ll << 20);
                    uint8_t* q = (uint8_t*)VirtualAlloc(hint, thunkBytes, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
                    int64_t dist = q ? (int64_t)((uintptr_t)q - (uintptr_t)jit->code) : 0;

                    if (q && dist > -(100ll << 20) && dist < (100ll << 20)) { p = q; break; }
                    if (q) VirtualFree(q, 0, MEM_RELEASE);
                }
            }

            if (!p) p = (uint8_t*)VirtualAlloc(nullptr, thunkBytes, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);

            if (StepStatOn() || getenv("DIMOBOX_THUNKLOG"))
            {
                std::printf("jit thunks %p, code %p, size %zu MB, distance %lld MB\n", (void*)p, (void*)(jit ? jit->code : nullptr),
                    jit ? jit->size >> 20 : 0, jit && p ? (long long)(((intptr_t)p - (intptr_t)jit->code) >> 20) : 0ll);
                std::printf("jit thunk offsets: step %zx epi %zx unlinkC %zx unlinkU %zx chainC %zx chainU %zx lookup %zx lookupReg %zx fail %zx retry %zx\n",
                    stepAt, epiAt, unlinkCAt, unlinkUAt, chainCAt, chainUAt, lookupAt, lookupRegAt, failAt, retryAt); std::fflush(stdout); if (FILE* tf = std::fopen("thunks_dump.bin", "wb")) { std::fwrite(t.w.data(), 1, bytes, tf); std::fclose(tf); }
            }

            if (p)
            {
                std::memcpy(p, t.w.data(), bytes);
                __builtin___clear_cache((char*)p, (char*)p + bytes);
                tStep = p + stepAt;
                tEpi = p + epiAt;
                tLookup = p + lookupAt;
                tLookupReg = p + lookupRegAt;
                tFail = p + failAt;
                tRetry = p + retryAt;
                for (int i = 0; i < 10; i++) tHost[i] = p + hostAt[i];
                for (int i = 0; i < 4; i++) tFlags[i] = p + flagAt[i];
                tChainC = p + chainCAt;
                tChainU = p + chainUAt;
                tUnlinkC = p + unlinkCAt;
                tUnlinkU = p + unlinkUAt;
                thunks = p;
                thunkLen = bytes;
                thunks64Base = p;

                if (!NoThunks())
                {
                    extern void* gLongEntry;
                    gLongEntry = p + entryAt;
                }
            }
        }

        // островки: копии общих подпрограмм через каждые 64 МБ буфера (пока в нём нет блоков). Отладка: DIMOBOX_NOISLANDS=1
        static const bool noIslands = []() { char* v = nullptr; size_t len = 0; _dupenv_s(&v, &len, "DIMOBOX_NOISLANDS"); bool r = v != nullptr; free(v); return r; }();

        if (thunks && !NoThunks() && !noIslands && jit && jit->code && jit->islandStride && !jit->islandsFilled && thunkLen <= jit->islandBytes)
        {
            for (size_t at = 0; at + jit->islandBytes <= jit->size; at += jit->islandStride)
            {
                std::memcpy(jit->code + at, thunks, thunkLen);
                __builtin___clear_cache((char*)jit->code + at, (char*)jit->code + at + thunkLen);
            }

            jit->islandsFilled = true;
        }

        if (thunks && !NoThunks())
        {
            a.islandMode = jit && jit->islandsFilled;
            a.useVeneers = true;
            a.stepFn = step;
            a.stepThunk = tStep;
            a.epiThunk = tEpi;
            a.lookupThunk = tLookup;
            a.lookupRegThunk = tLookupReg;
            a.failThunk = tFail;
            a.retryThunk = noRetry ? nullptr : tRetry;

            // Host64 через общую подпрограмму. Отладка: DIMOBOX_NOHOSTTHUNK=1 — проверка в самом блоке, как раньше
            static const bool noHostThunk = []() { char* v = nullptr; size_t len = 0; _dupenv_s(&v, &len, "DIMOBOX_NOHOSTTHUNK"); bool r = v != nullptr; free(v); return r; }();
            for (int i = 0; i < 10; i++) a.hostThunks[i] = noHostThunk ? nullptr : tHost[i];

            // сборка флагов через общую подпрограмму. Отладка: DIMOBOX_NOFLAGTHUNK=1 — в самом блоке, как раньше
            static const bool noFlagThunk = []() { char* v = nullptr; size_t len = 0; _dupenv_s(&v, &len, "DIMOBOX_NOFLAGTHUNK"); bool r = v != nullptr; free(v); return r; }();
            for (int i = 0; i < 4; i++) a.flagThunks[i] = noFlagThunk ? nullptr : tFlags[i];

            // компактные хвосты сцепки. Отладка: DIMOBOX_NOCHAINTHUNK=1
            static const bool noChainThunk = []() { char* v = nullptr; size_t len = 0; _dupenv_s(&v, &len, "DIMOBOX_NOCHAINTHUNK"); bool r = v != nullptr; free(v); return r; }();

            if (!noChainThunk)
            {
                a.chainThunkC = tChainC;
                a.chainThunkU = tChainU;
                a.unlinkC = tUnlinkC;
                a.unlinkU = tUnlinkU;
            }
        }
    }

    // пролог — общий (gLongEntry): блок начинается сразу с тела
    extern void* gLongEntry;

    if (!gLongEntry)
    {
        a.Prologue(Parity.v);
    }

    uint32_t pageStart = lin & ~0xFFFu;
    uint32_t pos = lin & 0xFFF;
    uint32_t count = 0;
    bool ended = false;

    // флаги ARM (NZCV) после последней команды блока — от её ADD/SUB/логики: -1 нет, 0 сложение, 1 вычитание, 2 логика.
    // Условный переход сразу за такой командой берёт условие из NZCV, не читая EFLAGS из памяти
    int nzcvKind = -1;

    static const bool noSiteCache = []() { char* v = nullptr; size_t len = 0; _dupenv_s(&v, &len, "DIMOBOX_SITECACHE"); bool r = v == nullptr; free(v); return r; }();

    // отладка: счётчик выходов (X9, X10 свободны)
    auto countExit = [&](int kind)
    {
        if (!StepStatOn()) return;
        a.Field(6, 9, off(&jitExitKind[kind]));
        a.AddImmX(9, 9, 1);
        a.Field(7, 9, off(&jitExitKind[kind]));
    };

    // переход на известный адрес: та же страница — со сцеплением; другая «половина» RIP — с записью ripHigh
    uint32_t lastExitIp = 0xFFFFFFFFu;      // адрес текущей команды: переход вперёд или назад
    int superJcc = 0;                       // условных переходов, через которые блок уже прошёл

    // сколько условных переходов блок проходит насквозь. По умолчанию 0: на загрузке Win10 (SD732G) с 2/4/10 рабочий стол позже (134/138/139 с против 130) — дублирование и компиляция перевешивают. Отладка: DIMOBOX_SUPER=N
    auto SuperMax = []() -> int
    {
        static const int v = []() { char* e = nullptr; size_t len = 0; _dupenv_s(&e, &len, "DIMOBOX_SUPER"); int r = e ? atoi(e) : 0; free(e); return r; }();
        return v;
    };

    auto exitTo = [&](uint64_t target, uint32_t n)
    {
        if ((target >> 32) != ripHigh) a.ExitAt64(target, n);
        else if (((uint32_t)target & ~0xFFFu) == pageStart) { countExit(0); a.ChainExit((uint32_t)target, n, (uint32_t)target > lastExitIp); }
        else if (a.splitExits && !noSiteCache && !A64X::NoBlBr())
        {
            // нижняя половина адресов (бит 31 ripHigh = 0) — пользовательская эпоха, как в таблице
            countExit(1);
            a.SiteExit((uint32_t)target, n, (uint32_t)(target >> 32) & 0x80000000u ? a.epochOff : a.userEpochOff);
        }
        else { countExit(1); a.MovW(9, (uint32_t)target); a.Field(1, 9, a.eipOff); a.LookupExit(n, true, SigLong); }
    };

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

    // хвост страницы: можно, если вся команда в ней (длину смотрим по байтам; за страницей — ОЗУ, читать безопасно)
    size_t tailHost = (size_t)(code - m.ram) + (0x1000 - (lin & 0xFFF));
    bool tailReadable = code >= m.ram && tailHost + 16 <= m.ramSize;

    // запасные пути команд (retry-стабы, fail-путь с интерпретатором) — в конце блока, а не следом за командой:
    // основной путь идёт подряд, без b через стабы после каждого доступа к памяти. Отладка: DIMOBOX_NODEFER=1
    static const bool noDefer = []() { char* v = nullptr; size_t len = 0; _dupenv_s(&v, &len, "DIMOBOX_NODEFER"); bool r = v != nullptr; free(v); return r; }();
    struct DeferredFail
    {
        JVec<size_t> fail;
        JVec<A64X::RetrySite> retry;
        uint32_t ip, total, n;
        int keepKind;
        size_t cont;            // слово продолжения в основном пути
        bool crossExit = false; // проверка второй страницы: после интерпретатора — выход по таблице на ip + total
    };
    JVec<DeferredFail> deferred;

    // команда на стыке страниц, переведённая нативно (crossOnly): её байты, проверка второй страницы при входе
    // (её запасной путь — интерпретатор и выход по таблице на следующий RIP). Отладка: DIMOBOX_NOCROSSNATIVE=1
    static const bool noCrossNative = []() { char* v = nullptr; size_t len = 0; _dupenv_s(&v, &len, "DIMOBOX_NOCROSSNATIVE"); bool r = v != nullptr; free(v); return r; }();
    uint8_t crossBytes[48] = {};
    bool crossOnly = false;
    uint32_t crossTotal = 0;
    JVec<size_t> crossFail;
    JVec<A64X::RetrySite> crossRetry;
    jitCrossPage = ~0u;
    jitCrossBytes = 0;

    while (!ended && count < 64)
    {
        if (crossOnly && count >= 1)
        {
            break;
        }

        if (pos + 16 > 0x1000)
        {
            bool ends = false;
            uint32_t length = tailReadable ? X64Length(code + (pos - (lin & 0xFFF)), ends) : 0;

            if (length == 0 || pos + length > 0x1000)
            {
                // блок начинается командой на стыке страниц: она — интерпретатором прямо из блока, дальше — по
                // таблице быстрых переходов (иначе каждый раз выход в диспетчер и поиск «блока нет»: сотни тысяч
                // раз в секунду в ядре Linux)
                // Длина и «конец блока» — по настоящим байтам следующей страницы гостя (раньше читались байты следующей
                // страницы хоста, и команда, после которой нужен диспетчер — MOV CR, WRMSR, IRETQ…, — шла дальше по
                // таблице: вероятная причина зависания Arch). Такая команда — выход в диспетчер. Отладка: DIMOBOX_NOCROSS=1
                static const bool cross = []() { char* v = nullptr; size_t len = 0; _dupenv_s(&v, &len, "DIMOBOX_NOCROSS"); bool r = v == nullptr; free(v); return r; }();

                uint32_t ipHere = startEip + (pos - (lin & 0xFFF));
                uint32_t crossLen = 0;
                bool crossEnds = true;
                const uint8_t* crossHost = nullptr;     // хост второй страницы (начало)

                if (count == 0 && cross)
                {
                    uint8_t buf[32] = {};
                    uint32_t avail = 0x1000 - pos;
                    std::memcpy(buf, code + (pos - (lin & 0xFFF)), avail);

                    try
                    {
                        uint64_t ph = Translate64((high | ipHere) + avail, false, cpl == 3);
                        const uint8_t* nh = nullptr;

                        if (ph + 16 <= m.ramSize) nh = m.ram + ph;
                        else if (ph >> 32) { uint8_t* hp = m.HighPtr(ph & ~0xFFFull); nh = hp ? hp + (ph & 0xFFF) : nullptr; }

                        if (nh && (ph & 0xFFF) + 16 <= 0x1000)
                        {
                            crossHost = nh - (ph & 0xFFF);
                            std::memcpy(buf + avail, nh, 16);
                            std::memcpy(crossBytes, buf, 32);
                            crossLen = X64Length(buf, crossEnds);

                            // переходы (Jcc, JMP, CALL, RET, CALL/JMP r/m): RIP уже новый — дальше по таблице, без диспетчера
                            uint32_t k = 0;
                            while (k < 4 && (buf[k] == 0x66 || buf[k] == 0x67 || buf[k] == 0xF2 || buf[k] == 0x2E || buf[k] == 0x3E)) k++;
                            if ((buf[k] & 0xF0) == 0x40) k++;
                            uint8_t o1 = buf[k], o2 = buf[k + 1];
                            int sub = (o2 >> 3) & 7;
                            bool branch = (o1 >= 0x70 && o1 <= 0x7F) || (o1 == 0x0F && o2 >= 0x80 && o2 <= 0x8F) || o1 == 0xE8 || o1 == 0xE9 ||
                                o1 == 0xEB || o1 == 0xC3 || o1 == 0xC2 || (o1 == 0xFF && (sub == 2 || sub == 4));
                            if (branch) crossEnds = false;
                        }
                    }
                    catch (const PcFault&)
                    {
                        crossLen = 0;
                        jitNoCacheBlock = true;     // вторая страница пока не отображена — без запоминания «блока нет»
                    }
                }

                uint32_t crossPage = crossHost && crossHost >= m.ram ? (uint32_t)((size_t)(crossHost - m.ram) >> 12) : ~0u;

                if (count == 0 && cross && crossLen > 0x1000 - pos && !crossEnds && !noCrossNative && crossHost &&
                    crossPage < jitCode.size() && jitCode[crossPage] != 2)
                {
                    // проверка при входе: вторая страница (тот же RIP + её начало) отображена туда же, что при переводе
                    uint32_t avail = 0x1000 - pos;
                    JVec<A64X::RetrySite>* savedRetry = a.retryOut;
                    a.retryOut = a.retryThunk ? &crossRetry : nullptr;
                    a.MovX(2, (high | ipHere) + avail);
                    a.Host64(false, 1, crossFail);
                    a.retryOut = savedRetry;
                    a.MovX(9, (uint64_t)(uintptr_t)crossHost);
                    a.SubsX(31, 4, 9);
                    crossFail.push_back(a.BCond(NE));

                    jitCrossPage = crossPage;
                    jitCrossBytes = crossLen - avail;
                    crossTotal = crossLen;
                    crossOnly = true;
                    deferred.push_back({ crossFail, crossRetry, ipHere, crossLen, 0, -1, 0, true });
                    // дальше — обычный перевод этой команды из crossBytes
                }
                else if (count == 0 && cross && crossLen > 0x1000 - pos)
                {
                    a.MovW(9, ipHere);
                    a.Field(1, 9, a.eipOff);
                    a.Call((const void*)&PcCpu::JitStep);
                    stepResult(ipHere, 0);

                    if (crossEnds)
                    {
                        a.Exit(1);
                    }
                    else
                    {
                        // кольцо сменилось — X21 пролога устарел: в диспетчер
                        a.Field(0, 9, a.cplOff);
                        a.CmpImm(9, (uint32_t)cpl);
                        size_t same = a.BCond(EQ);
                        a.Exit(1);
                        a.Patch(same);
                        a.LookupExit(1, true, SigLong);
                    }

                    count = 1;
                    ended = true;
                }

                if (!crossOnly)
                {
                    break;
                }
            }
        }

        int prevNzcv = nzcvKind;
        nzcvKind = -1;

        const uint8_t* start = crossOnly ? crossBytes : code + (pos - (lin & 0xFFF));
        uint32_t ip = startEip + (pos - (lin & 0xFFF));
        uint64_t rip = high | ip;
        uint32_t n = count;

        // блок с цикла обнуления страниц Windows: сначала итерации разом (PcCpu::JitZeroLoop), остаток — обычным телом.
        // Только в начале блока: флаги и регистры там уже в PcCpu/W29, а JNZ цикла возвращается сюда же
        if (count == 0 && !crossOnly)
        {
            if (uint32_t zl = ZeroLoopLen(start, 0x1000 - pos))
            {
                a.Call((const void*)&PcCpu::JitZeroLoop);
                size_t more = a.Cbz(0);
                a.ExitAt(ip + zl, 1);
                a.Patch(more);
            }
        }

        // префиксы: сегменты (FS/GS — база), LOCK (одно ядро — не нужен), REX — последним
        uint32_t k = 0;
        int segBase = 0;            // 0 — нет, 1 — FS, 2 — GS
        bool bad = false;
        bool f3 = false;
        bool f2 = false;
        bool p66 = false;
        bool p67 = false;
        bool lockPrefix = false;

        // до 14 префиксов: выравнивающий NOP компиляторов — «66 66 66 66 66 66 0F 1F 84 00…» (сотни тысяч за загрузку
        // Windows); у остальных команд лишние префиксы всё равно отсекаются проверками ниже
        while (k < 14)
        {
            uint8_t b = start[k];

            if (b == 0xF0) lockPrefix = true;
            else if (b == 0x2E || b == 0x3E || b == 0x26 || b == 0x36) {}
            else if (b == 0x64) segBase = 1;
            else if (b == 0x65) segBase = 2;
            else if (b == 0xF3) f3 = true;
            else if (b == 0x66) p66 = true;
            else if (b == 0xF2) f2 = true;
            else if (b == 0x67) p67 = true;
            else break;

            k++;
        }

        uint8_t rex = 0;

        if ((start[k] & 0xF0) == 0x40)
        {
            rex = start[k];
            k++;
        }

        const uint8_t* p = start + k;
        uint8_t op = p[0];
        bool W = (rex & 8) != 0;
        int os = W ? 64 : 32;

        if (p66 && !W)
        {
            os = 16;
        }
        uint32_t len = 0;
        bool native = false;
        bool endsBlock = false;
        JVec<size_t> fail;
        JVec<A64X::RetrySite> retry;
        a.retryOut = a.retryThunk ? &retry : nullptr;
        size_t mark = a.Pos();

        lastExitIp = ip;

        // отладка (DIMOBOX_JITSTAT): сколько команд ARM даёт каждый опкод x86 (основной путь)
        if (StepStatOn())
        {
            static thread_local int statKey = -1;
            static thread_local size_t statMark = 0;

            if (statKey >= 0 && mark > statMark)
            {
                gOpWords[statKey] += mark - statMark;
                gOpCount[statKey]++;
            }

            statKey = op == 0x0F ? 256 + p[1] : op;
            statMark = mark;
        }

        // префиксы 66/F3 — только там, где генератор их понимает: REP RET (так пишут компиляторы), NOP/PAUSE,
        // пересылки и логика SSE (MOVUPS/MOVAPS/MOVDQA/MOVDQU, XORPS/PXOR…)
        uint8_t op2 = op == 0x0F ? p[1] : 0;
        bool sseAny = op == 0x0F && (op2 == 0x10 || op2 == 0x11 || op2 == 0x28 || op2 == 0x29 || op2 == 0x2B || op2 == 0x54 ||
            op2 == 0x56 || op2 == 0x57);
        bool sse66 = op == 0x0F && (op2 == 0x6F || op2 == 0x7F || op2 == 0xE7 || op2 == 0xDB || op2 == 0xEB || op2 == 0xEF);
        bool nopLike = op == 0x90 || (op == 0x0F && (op2 == 0x1F || op2 == 0x18 || op2 == 0x0D));

        // ENDBR64/ENDBR32 (F3 0F 1E FA/FB): в начале каждой функции ядра и программ, собранных с CET — пустая команда
        bool endbr = f3 && op == 0x0F && op2 == 0x1E && (p[2] == 0xFA || p[2] == 0xFB);

        // 16 бит (66h): пересылки и сдвиги на константу — распаковщик LZMA/xz (squashfs Arch) хранит вероятности
        // словами: mov word [..], reg и shr word reg, 5 в каждом бите
        int sh16 = (p[1] >> 3) & 7;
        bool carryRotate = (sh16 == 2 || sh16 == 3) &&
            (op == 0xC0 || op == 0xC1 || (op >= 0xD0 && op <= 0xD3)) && !(Off28() & 1);
        const bool moffs = op >= 0xA0 && op <= 0xA3 && !(Off28() & 2);
        static const bool noWordRotate = []()
        {
            char* value = nullptr;
            _dupenv_s(&value, nullptr, "DIMOBOX_NOWORDROT");
            const bool off = value && value[0] == '1';
            free(value);
            return off;
        }();
        const bool wordRotate = p66 && !W && sh16 <= 1 && (op == 0xC1 || op == 0xD1) && !noWordRotate;
        bool word16 = wordRotate || carryRotate || moffs || op == 0x89 || op == 0x8B || op == 0xC7 || ((op == 0xC1 || op == 0xD1) && (sh16 == 4 || sh16 == 5 || sh16 == 7)) ||
            (op == 0xFF && sh16 <= 1 && !(Off9() & 16)) ||          // INC/DEC word (KernelApcDisable в каждом KeEnterCriticalRegion)
            (op == 0x0F && p[1] >= 0x40 && p[1] <= 0x4F) ||     // CMOVcc r16 (сравнение имён без учёта регистра)
            (op == 0x0F && (p[1] == 0xB1 || p[1] == 0xC1 || p[1] == 0xBA) && !(Off9() & 32));  // LOCK CMPXCHG/XADD word (ядро Win10: ~35 тыс./с)

        // 16-битная арифметика (ядро Windows: длины строк UNICODE_STRING — cmp/test/add word): кроме ADC/SBB
        // (перенос в сдвинутых операндах) — интерпретатору
        bool alu16 = (op < 0x40 && (op & 7) < 6 && (op & 7) != 4 && (op >> 3) != 2 && (op >> 3) != 3) ||
            ((op == 0x81 || op == 0x83) && sh16 != 2 && sh16 != 3) || op == 0x85 || op == 0xA9 ||
            (op == 0xF7 && sh16 == 0);       // TEST r/m16, imm16 (проверка cookie стека в каждой функции Windows)

        if (!NoLong16()) word16 = word16 || alu16;

        if (f3 && p66) bad = true;
        // MOVD/MOVQ xmm <-> r/m (66 [REX.W] 0F 6E/7E); без 66 — MMX, интерпретатором
        bool sseMovd = op == 0x0F && (op2 == 0x6E || op2 == 0x7E) && !f3 && !f2;

        // SSE на NEON: скалярная и упакованная арифметика ss/sd/ps/pd, MOVSS/MOVSD, (U)COMIS*, CMPxx, перестановки,
        // целочисленные 66 0F (сложение с насыщением, умножение, сравнения, сдвиги, распаковка/упаковка), CVT.
        // Программная отрисовка Windows (WARP — экран входа, DWM без видеодрайвера), игры и кодеки — почти целиком
        // на этих командах; интерпретатор выполнял их в десятки раз медленнее
        int ssePfx = f3 ? 3 : (f2 ? 2 : (p66 ? 1 : 0));
        bool sseNeon = false;

        if (op == 0x0F && !(f3 && f2) && !((f3 || f2) && p66))
        {
            bool mReg = (p[2] >> 6) == 3;
            int mSub = (p[2] >> 3) & 7;
            int pf = ssePfx;

            switch (op2)
            {
            case 0x10: case 0x11: sseNeon = pf >= 2; break;
            case 0x51: case 0x58: case 0x59: case 0x5C: case 0x5D: case 0x5E: case 0x5F: case 0xC2: case 0x5A: sseNeon = true; break;
            case 0x2E: case 0x2F: case 0xC6: case 0x14: case 0x15: case 0x55: sseNeon = pf <= 1; break;
            case 0x12: case 0x16: sseNeon = pf == 0 || (pf == 1 && !mReg); break;
            case 0x13: case 0x17: sseNeon = pf <= 1 && !mReg; break;
            case 0x5B: sseNeon = pf != 2; break;
            case 0x2A: case 0x2C: case 0x2D: sseNeon = pf >= 2; break;
            case 0x70: sseNeon = pf >= 1; break;
            case 0x71: case 0x72: sseNeon = pf == 1 && mReg && (mSub == 2 || mSub == 4 || mSub == 6); break;
            case 0x73: sseNeon = pf == 1 && mReg && (mSub == 2 || mSub == 3 || mSub == 6 || mSub == 7); break;
            case 0x7E: sseNeon = pf == 3; break;
            case 0xD6: sseNeon = pf == 1; break;
            case 0x60: case 0x61: case 0x62: case 0x63: case 0x64: case 0x65: case 0x66: case 0x67:
            case 0x68: case 0x69: case 0x6A: case 0x6B: case 0x6C: case 0x6D: case 0x74: case 0x75: case 0x76:
            case 0xD4: case 0xD5: case 0xD8: case 0xD9: case 0xDA: case 0xDC: case 0xDD: case 0xDE: case 0xDF:
            case 0xE0: case 0xE3: case 0xE4: case 0xE5: case 0xE8: case 0xE9: case 0xEA: case 0xEC: case 0xED: case 0xEE:
            case 0xF4: case 0xF5: case 0xF8: case 0xF9: case 0xFA: case 0xFB: case 0xFC: case 0xFD: case 0xFE:
                sseNeon = pf == 1; break;
            default: break;
            }

            static const bool noSseNeon = []() { char* v = nullptr; size_t len = 0; _dupenv_s(&v, &len, "DIMOBOX_NOSSENEON"); bool r = v != nullptr; free(v); return r; }();
            if (noSseNeon) sseNeon = false;
        }

        // F2 перед переходом, вызовом и RET — префикс BND (Intel MPX): на выполнение не влияет. Им собраны
        // __security_check_cookie и переходы ядра Windows 10 (bnd jnz / bnd ret в конце почти каждой функции) —
        // раньше весь этот код шёл интерпретатором
        int bndSub = (p[1] >> 3) & 7;
        bool bndBranch = (op >= 0x70 && op <= 0x7F) || op == 0xC3 || op == 0xC2 || op == 0xE8 || op == 0xE9 || op == 0xEB ||
            (op == 0x0F && op2 >= 0x80 && op2 <= 0x8F) || (op == 0xFF && (bndSub == 2 || bndSub == 4));
        if (f2 && !sseNeon && !(bndBranch && !f3 && !p66)) bad = true;
        if (f3 && !sseNeon && !(op == 0xC3 || op == 0xC2 || op == 0x90 || endbr || (op == 0x0F && (op2 == 0x6F || op2 == 0x7F)))) bad = true;
        if (sseMovd && !p66) bad = true;
        if (p67 && !moffs) bad = true;
        if (p66 && !(nopLike || sseAny || sse66 || word16 || sseMovd || sseNeon)) bad = true;
        if (sse66 && !p66 && !f3) bad = true;       // MMX-формы — интерпретатором

        // SMP: частые LOCK-команды с памятью (32/64 бита) и XCHG — атомарными командами ARMv8.1 LSE прямо в блоке
        // (ядро Windows: 250–500 тыс./с на процессор); остальные LOCK и XCHG с памятью — атомарно в интерпретаторе
        // (прямо из блока), PAUSE — интерпретатором (он отдаёт ядро хоста в циклах ожидания)
        bool lseLock = false;

        if (smp && LseAtomics() && !f2 && !f3 && !p67)
        {
            const int sub = (p[1] >> 3) & 7;
            const bool mem1 = (p[1] >> 6) != 3;

            // 8, 16, 32 и 64 бита (у LSE есть варианты B/H/W/X)
            if (lockPrefix)
            {
                lseLock = (op == 0x0F && (op2 == 0xB0 || op2 == 0xB1 || op2 == 0xC0 || op2 == 0xC1) && (p[2] >> 6) != 3) ||
                    ((op == 0x00 || op == 0x01 || op == 0x08 || op == 0x09 || op == 0x20 || op == 0x21 || op == 0x28 || op == 0x29 ||
                        op == 0x30 || op == 0x31) && mem1) ||
                    ((op == 0x80 || op == 0x81 || op == 0x83) && mem1 && (sub == 0 || sub == 1 || sub == 4 || sub == 5 || sub == 6)) ||
                    ((op == 0xFE || op == 0xFF) && mem1 && sub <= 1) ||
                    // BTS/BTR/BTC [m], imm8 (спин-блокировки ядра) и CMPXCHG16B (списки без блокировок)
                    (op == 0x0F && op2 == 0xBA && (p[2] >> 6) != 3 && ((p[2] >> 3) & 7) >= 5) ||
                    (!p66 && op == 0x0F && op2 == 0xC7 && (p[2] >> 6) != 3 && ((p[2] >> 3) & 7) == 1 && (rex & 8));
            }
            else
            {
                lseLock = (op == 0x86 || op == 0x87) && mem1;
            }
        }

        if (smp && !lseLock && (lockPrefix || ((op == 0x86 || op == 0x87) && (p[1] >> 6) != 3) || (f3 && op == 0x90))) bad = true;

        Op64 o;
        int reg = 0;

        auto imm32 = [&](const uint8_t* q) { int32_t v; std::memcpy(&v, q, 4); return v; };

        // следующая команда сама пишет все флаги арифметики, не читая их (ADD/SUB/AND/OR/XOR/CMP/TEST, в т. ч. с REX):
        // флаги этой команды не вычислять
        // флаги этой команды не нужны, если дальше в блоке (через команды, не трогающие флаги: MOV, LEA, PUSH/POP,
        // MOVZX, NOP, пересылки SSE) их целиком перезапишет ADD/SUB/AND/OR/XOR/CMP/TEST — до любого чтения флагов
        // и до конца блока
        // перезаписывает ли код со смещения at (от начала этой команды, в той же странице) все флаги до их чтения
        auto killsFrom = [&](int32_t at) -> bool
        {
            bool endsHere = false;

            for (int step = 0; step < 8; step++)
            {
                if (at < -(int32_t)pos || (int64_t)pos + at + 16 > 0x1000)
                {
                    return false;
                }

                const uint8_t* q = start + at;
                uint32_t j = 0;

                while (j < 4 && (q[j] == 0x3E || q[j] == 0x26 || q[j] == 0x36 || q[j] == 0x2E || q[j] == 0x64 || q[j] == 0x65 || q[j] == 0x66))
                {
                    j++;
                }

                if ((q[j] & 0xF0) == 0x40)
                {
                    j++;
                }

                uint8_t nop = q[j];
                int nreg = (q[j + 1] >> 3) & 7;

                if ((nop < 0x40 && (nop & 7) < 6 && (nop >> 3) != 2 && (nop >> 3) != 3) ||
                    ((nop == 0x80 || nop == 0x81 || nop == 0x83) && nreg != 2 && nreg != 3) ||
                    nop == 0x84 || nop == 0x85 || nop == 0xA8 || nop == 0xA9)
                {
                    return true;
                }

                uint8_t nop2 = q[j + 1];
                bool neutral = (nop >= 0x88 && nop <= 0x8B) || nop == 0x8D || nop == 0xC6 || nop == 0xC7 || (nop >= 0xB0 && nop <= 0xBF) ||
                    (nop >= 0x50 && nop <= 0x5F) || nop == 0x90 ||
                    (nop == 0x0F && (nop2 == 0x1F || nop2 == 0xB6 || nop2 == 0xB7 || nop2 == 0xBE || nop2 == 0xBF ||
                        nop2 == 0x10 || nop2 == 0x11 || nop2 == 0x28 || nop2 == 0x29 || nop2 == 0x6F || nop2 == 0x7F));

                if (!neutral)
                {
                    return false;
                }

                uint32_t l = X64Length(q, endsHere);

                if (!l || endsHere)
                {
                    return false;
                }

                at += (int32_t)l;
            }

            return false;
        };

        // флаги этой команды не нужны, если дальше в блоке (через команды, не трогающие флаги: MOV, LEA, PUSH/POP,
        // MOVZX, NOP, пересылки SSE) их целиком перезапишет ADD/SUB/AND/OR/XOR/CMP/TEST — до любого чтения флагов
        // и до конца блока.
        // flagsDeadJcc (только ADD/SUB/логика/INC/DEC): следом условный переход, слитый с NZCV, и в обеих его ветках
        // флаги перезаписываются до чтения — EFLAGS не собираем совсем (самая частая пара cmp/test + jcc)
        // flagsLive — какие флаги этой команды кто-то прочитает (FlagsLiveAt64), остальные не вычисляются
        // (отладка: DIMOBOX_NOFLAGLIVE64=1 — по-старому, только killsFrom)
        static const bool noFlagLive = []() { char* v = nullptr; size_t len = 0; _dupenv_s(&v, &len, "DIMOBOX_NOFLAGLIVE64"); bool r = v != nullptr; free(v); return r; }();
        bool flagsDead = false;
        bool flagsDeadJcc = false;
        uint32_t flagsLive = 0x8D5;
        // MOV/LEA/PUSH/POP не меняют арифметические флаги, и их генераторы
        // не используют flagsLive. Не сканируем за ними до 40 следующих команд.
        static const bool noFlagless = []() { char* v = nullptr; size_t n = 0; _dupenv_s(&v, &n, "DIMOBOX_NOFLAGLESS64"); bool r = v != nullptr; free(v); return r; }();
        const bool flagless = !noFlagless && ((op >= 0x88 && op <= 0x8F) || (op >= 0xB0 && op <= 0xBF) ||
            (op >= 0x50 && op <= 0x5F) || op == 0x63 || op == 0x68 || op == 0x6A ||
            (op >= 0x90 && op <= 0x99) || (op >= 0xA0 && op <= 0xA3) || op == 0xC6 || op == 0xC7 ||
            // Переходы читают уже готовые флаги, вычислять их живость после перехода незачем.
            bndBranch || nopLike || endbr || sseAny || sse66 || sseMovd ||
            (sseNeon && op2 != 0x2E && op2 != 0x2F) ||
            (op == 0x0F && ((op2 >= 0x40 && op2 <= 0x4F) || (op2 >= 0x90 && op2 <= 0x9F) ||
                op2 == 0xB6 || op2 == 0xB7 || op2 == 0xBE || op2 == 0xBF)));
        if (!flagless)
        {
            bool endsHere = false;
            uint32_t curLen = X64Length(start, endsHere);

            if (curLen && !endsHere)
            {
                flagsDead = killsFrom((int32_t)curLen);

                if (!noFlagLive && !flagsDead)
                {
                    flagsLive = FlagsLiveAt64(start - pos, pos + curLen, 2);
                    flagsDead = flagsLive == 0;
                }

                if (flagsDead) flagsLive = 0;

                const uint8_t* q = start + curLen;
                int cc = -1;
                uint32_t jlen = 0;
                int32_t rel = 0;

                // bnd jcc (F2 перед переходом) — тот же переход
                uint32_t bnd = q[0] == 0xF2 ? 1 : 0;
                q += bnd;

                if (pos + curLen + 9 <= 0x1000)
                {
                    if (q[0] >= 0x70 && q[0] <= 0x7F) { cc = q[0] & 15; jlen = 2 + bnd; rel = (int8_t)q[1]; }
                    else if (q[0] == 0x0F && q[1] >= 0x80 && q[1] <= 0x8F) { cc = q[1] & 15; jlen = 6 + bnd; std::memcpy(&rel, q + 2, 4); }
                }

                // переход должен попасть в этот же блок (не за предел 64 команд и хвост страницы)
                if (!flagsDead && cc >= 0 && count + 1 < 64 && pos + curLen + 16 <= 0x1000)
                {
                    int sub = (p[1] >> 3) & 7;
                    int kind = -1;
                    auto aluKind = [](int a) { return (a == 0 || a == 2) ? 0 : (a == 1 || a == 4 || a == 6) ? 2 : 1; };

                    if (op < 0x40 && (op & 7) < 6) kind = aluKind(op >> 3);
                    else if (op == 0x80 || op == 0x81 || op == 0x83) kind = aluKind(sub);
                    else if (op == 0x84 || op == 0x85 || op == 0xA8 || op == 0xA9) kind = 2;
                    else if ((op == 0xFE || op == 0xFF) && sub <= 1) kind = 3;

                    if (kind >= 0 && NzcvCond(kind, cc) >= 0)
                    {
                        const uint32_t fall = pos + curLen + jlen;
                        const int64_t taken = (int64_t)fall + rel;
                        if (fall + 16 <= 0x1000 && taken >= 0 && taken + 16 <= 0x1000)
                        {
                            // FlagsLiveAt64 для Jcc уже обошёл обе ветви с глубиной 1.
                            // Он распознаёт все нейтральные команды и перезаписи из
                            // killsFrom, поэтому при попадании не сканируем байты заново.
                            static const bool reuse = getenv("DIMOBOX_NOREUSEJCC") == nullptr;
                            const FlagsMemo& left = gFlagsMemo[1][fall];
                            const FlagsMemo& right = gFlagsMemo[1][(uint32_t)taken];
                            if (reuse && !noFlagLive && gFlagsMemoBase == start - pos &&
                                left.gen == gFlagsMemoGen && right.gen == gFlagsMemoGen)
                            {
                                flagsDeadJcc = (left.value | right.value) == 0;
                            }
                            else
                            {
                                flagsDeadJcc = killsFrom((int32_t)(fall - pos)) && killsFrom((int32_t)(taken - pos));
                                if (!flagsDeadJcc && !noFlagLive)
                                {
                                    flagsDeadJcc = FlagsLiveAt64(start - pos, fall, 1) == 0 &&
                                        FlagsLiveAt64(start - pos, (uint32_t)taken, 1) == 0;
                                }
                            }
                        }
                    }
                }
            }
        }

        // адрес операнда -> X2 (len — уже вся длина инструкции: нужен конец для RIP-относительных)
        // отладка: DIMOBOX_NOFOLD=1 — доступ к памяти через указатель X4, как раньше
        static const bool noFold = []() { char* v = nullptr; size_t len = 0; _dupenv_s(&v, &len, "DIMOBOX_NOFOLD"); bool r = v != nullptr; free(v); return r; }();

        auto address = [&](uint32_t total)
        {
            if (o.ripRel)
            {
                a.MovX(2, rip + total + (uint64_t)o.disp);
            }
            else
            {
                // база и индекс в кэше регистров — прямо из них, без копий в X2/X9 (DIMOBOX_NOFOLD — как раньше)
                bool hiB = false, hiI = false;
                int hb = (o.base >= 0 && !noFold) ? a.CachedG(o.base, 64, true, hiB) : -1;
                int hx = (o.index >= 0 && !noFold) ? a.CachedG(o.index, 64, true, hiI) : -1;

                if (hb >= 0)
                {
                    if (o.index >= 0)
                    {
                        if (hx < 0) { a.LoadG(9, o.index, 64, true); hx = 9; }
                        a.AddX3(2, hb, hx, o.scale);
                        a.AddConstX(2, 2, o.disp);
                    }
                    else
                    {
                        a.AddConstX(2, hb, o.disp);
                    }
                }
                else
                {
                    if (o.base < 0 && o.index < 0)
                    {
                        a.MovX(2, (uint64_t)(int64_t)o.disp);        // только смещение (gs:[188h] и т. п.)
                    }
                    else
                    {
                        if (o.base >= 0) a.LoadG(2, o.base, 64, true);
                        else a.MovX(2, 0);

                        if (o.index >= 0)
                        {
                            if (hx < 0) { a.LoadG(9, o.index, 64, true); hx = 9; }
                            a.AddX3(2, 2, hx, o.scale);
                        }

                        a.AddConstX(2, 2, o.disp);
                    }
                }
            }

            if (segBase)
            {
                a.Field(6, 9, segBase == 1 ? a.fsBaseOff : a.gsBaseOff);
                a.AddX3(2, 2, 9);
            }
        };

        // CALL: ячейка таблицы быстрых переходов для адреса возврата известна уже сейчас — подтянуть её в кэш
        // (RET через таблицу: иначе почти всегда промах кэша на этой ячейке — ~9% времени загрузки Windows).
        // Отладка: DIMOBOX_NOPREFETCH=1
        static const bool noPrefetch = []() { char* v = nullptr; size_t len = 0; _dupenv_s(&v, &len, "DIMOBOX_NOPREFETCH"); bool r = v != nullptr; free(v); return r; }();

        auto prefetchRet = [&](uint64_t next)
        {
            if (noPrefetch || !jitFastTable) return;
            const uint8_t* cell = (const uint8_t*)jitFastTable + (size_t)JitFastIndex((uint32_t)next) * 32;
            a.MovX(9, (uint64_t)(uintptr_t)cell);
            a.I(0xF9800000u | (9u << 5));       // prfm pldl1keep, [x9]
        };


        // кэш возвратов (RSB): CALL кладёт RIP возврата, адрес продолжения (выход этого блока на RIP возврата) и
        // тег (эпоха половины адресов + кольцо, как у SiteExit); RET при совпадении прыгает прямо на продолжение.
        // Эпоха растёт при смене CR3 (пользовательская), сбросе блоков и буфера кода — тогда запись не годится.
        // Отладка: DIMOBOX_NORSB=1
        static const bool noRsb = []() { char* v = nullptr; size_t len = 0; _dupenv_s(&v, &len, "DIMOBOX_NORSB"); bool r = v != nullptr; free(v); return r; }();
        // DIMOBOX_RSB=маска (отладка): 1 — прямой CALL, 2 — косвенный CALL, 4 — проверка в RET
        static const int rsbMask = []() { char* v = nullptr; size_t len = 0; _dupenv_s(&v, &len, "DIMOBOX_RSB"); int r = v ? atoi(v) : 7; free(v); return r; }();
        const bool rsbOn = !noRsb && a.regCache;
        const int32_t rsbTopOff = off(&jitRsbTop);
        const int32_t rsbOff = off(&jitRsb[0]);

        // X10 = &jitRsb[W9]
        auto rsbEntry = [&]()
        {
            if (rsbOff < 4096) a.I(0x91000000u | ((uint32_t)rsbOff << 10) | (19u << 5) | 10u);     // add x10, x19, #off
            else { a.MovX(10, (uint64_t)rsbOff); a.AddX(10, 19, 10); }
            a.AddX(10, 10, 9, 5);                                                                   // 32 байта на запись
        };

        // после push64: X1 = RIP возврата. Возвращает место adr x12 (дописать адрес продолжения) или 0
        auto rsbPush = [&](uint64_t next) -> size_t
        {
            if (!rsbOn) return 0;
            if (!(rsbMask & (op == 0xE8 ? 1 : 2))) return 0;
            a.Field(0, 9, rsbTopOff);
            a.I(0x11000400u | (9u << 5) | 9u);                      // add w9, w9, #1
            a.I(0x12000C00u | (9u << 5) | 9u);                      // and w9, w9, #15
            a.Field(1, 9, rsbTopOff);
            rsbEntry();
            a.Field(0, 11, (next >> 63) ? a.epochOff : a.userEpochOff);
            a.I(0x8B204000u | (11u << 16) | (21u << 5) | 11u);      // add x11, x21, w11, uxtw: тег
            size_t adr = a.Pos();
            a.I(0x1000000Cu);                                       // adr x12, продолжение
            a.I(0xA9000000u | (12u << 10) | (10u << 5) | 1u);       // stp x1, x12, [x10]
            a.I(0xF9000000u | (2u << 10) | (10u << 5) | 11u);       // str x11, [x10, #16]
            return adr;
        };

        // продолжение после CALL (в основном пути блока, за его последним выходом): выход на RIP возврата
        auto rsbLanding = [&](size_t adr, uint64_t next)
        {
            if (!adr) return;
            size_t at = a.Pos();
            a.w[adr] |= ((uint32_t)(at - adr) & 0x7FFFFu) << 5;
            exitTo(next, 1);
        };

        // RET: X0 = адрес возврата (RSP уже записан). Совпало — прямо на продолжение, иначе дальше обычный выход
        auto rsbPop = [&](uint32_t n) -> JVec<size_t>
        {
            JVec<size_t> miss;
            if (!rsbOn || !(rsbMask & 4)) return miss;
            a.Field(0, 9, rsbTopOff);
            rsbEntry();
            a.I(0x51000400u | (9u << 5) | 9u);                      // sub w9, w9, #1
            a.I(0x12000C00u | (9u << 5) | 9u);                      // and w9, w9, #15
            a.Field(1, 9, rsbTopOff);
            a.I(0xA9400000u | (12u << 10) | (10u << 5) | 11u);      // ldp x11, x12, [x10]
            a.Reg3(0xEB000000u, 31, 11, 0);                         // cmp x11, x0
            miss.push_back(a.BCond(NE));
            a.I(0xF9400000u | (2u << 10) | (10u << 5) | 16u);       // ldr x16, [x10, #16]
            a.Field(0, 13, a.epochOff);
            a.Field(0, 9, a.userEpochOff);
            a.I(0xF241001Fu);                                       // tst x0, #1 << 63
            a.I(0x1A800000u | (9u << 16) | (1u << 12) | (13u << 5) | 13u);     // csel w13, w13, w9, ne
            a.I(0x8B204000u | (13u << 16) | (21u << 5) | 13u);      // add x13, x21, w13, uxtw
            a.Reg3(0xEB000000u, 31, 16, 13);                        // cmp x16, x13
            miss.push_back(a.BCond(NE));
            a.SubBudget(n);
            miss.push_back(a.BCond(LE));
            // старшая половина RIP: возврат из драйвера в ядро меняет её (FFFFF806... -> FFFFF803...), а выходы блоков
            // пишут только EIP
            a.LsrX(9, 0, 32);
            a.Field(1, 9, a.ripHighOff);
            a.I(0xD61F0180u);                                       // br x12
            return miss;
        };

        // r/m -> X0 (bits); память: X4 — указатель (чтение без записи — X4 поправка, доступ [X4, X2])
        auto loadE = [&](int bits, bool write, uint32_t total)
        {
            if (o.isReg) { a.LoadG(0, o.reg, bits, rex != 0); return; }

            address(total);

            if (!write && !noFold)
            {
                a.Host64(false, bits / 8, fail, true);
                a.LoadHostR(0, bits);
                return;
            }

            a.Host64(write, bits / 8, fail);
            a.LoadHostN(0, bits);
        };

        auto storeE = [&](int bits)
        {
            if (o.isReg) a.StoreG(o.reg, 0, bits, rex != 0);
            else a.StoreHostN(0, bits);
        };

        // X0 <op> X1 -> X0 и флаги (bits 8/32/64); aluOp: 0 add, 1 or, 2 adc, 3 sbb, 4 and, 5 sub, 6 xor, 7 cmp
        auto alu = [&](int aluOp, int bits)
        {
            bool needAux = !flagsDead && !flagsDeadJcc && (flagsLive & 0x010) && !(aluOp == 1 || aluOp == 4 || aluOp == 6);
            if (needAux) a.MovXR(12, 0);    // W12 — первый операнд для AF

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
                if (a.FlagsInReg()) a.Mov(13, 29); else a.Field(0, 13, a.eflagsOff);
                a.Ubfx(13, 13, 0, 1);
                if (aluOp == 3) { a.MovW(9, 1); a.Eor(13, 13, 9); }
                a.CmpImm(13, 1);
            }

            bool x = bits == 64;

            switch (aluOp)
            {
            case 0: if (x) a.AddsX(ra, ra, rb); else a.Adds(ra, ra, rb); break;
            case 1: if (x) { a.OrrX(ra, ra, rb); a.TstX(ra); } else { a.Orr(ra, ra, rb); a.Tst(ra); } break;
            case 2: if (x) a.AdcsX(ra, ra, rb); else a.Adcs(ra, ra, rb); break;
            case 3: if (x) a.SbcsX(ra, ra, rb); else a.Sbcs(ra, ra, rb); break;
            case 4: if (x) a.AndsX(ra, ra, rb); else a.Ands(ra, ra, rb); break;
            case 5: case 7: if (x) a.SubsX(ra, ra, rb); else a.Subs(ra, ra, rb); break;
            case 6: if (x) { a.EorX(ra, ra, rb); a.TstX(ra); } else { a.Eor(ra, ra, rb); a.Tst(ra); } break;
            }

            if (bits == 8 || bits == 16) a.Lsr(0, 10, 32 - bits);

            bool logic = aluOp == 1 || aluOp == 4 || aluOp == 6;
            nzcvKind = logic ? 2 : (aluOp == 0 || aluOp == 2) ? 0 : 1;

            if (!flagsDead && !flagsDeadJcc)
            {
                a.FlagsMerge(logic ? 0 : ((aluOp == 0 || aluOp == 2) ? 1 : 2), !logic, !logic, flagsLive, 0x8D5 & flagsLive);
            }
        };

        // ADD/SUB/AND/OR/XOR/CMP над регистром гостя из кэша (hd), второй операнд — регистр хоста rs, когда EFLAGS
        // собирать не нужно: одна команда ARM прямо в регистре кэша (NZCV — как у alu, для слитого перехода).
        // Отладка: DIMOBOX_NOREGALU=1 — всегда через alu
        static const bool noRegAlu = []() { char* v = nullptr; size_t len = 0; _dupenv_s(&v, &len, "DIMOBOX_NOREGALU"); bool r = v != nullptr; free(v); return r; }();

        // test — TEST (AND без записи результата)
        auto regAlu = [&](int aluOp, int bits, int hd, int rs, bool test = false) -> bool
        {
            if (noRegAlu || hd < 0 || rs < 0 || (bits != 32 && bits != 64) || aluOp == 2 || aluOp == 3 || !(flagsDead || flagsDeadJcc))
            {
                return false;
            }

            bool x = bits == 64;
            int rd = (aluOp == 7 || test) ? 31 : hd;

            switch (aluOp)
            {
            case 0: if (x) a.AddsX(rd, hd, rs); else a.Adds(rd, hd, rs); break;
            case 1: if (x) { a.OrrX(rd, hd, rs); a.TstX(rd); } else { a.Orr(rd, hd, rs); a.Tst(rd); } break;
            case 4: if (x) a.AndsX(rd, hd, rs); else a.Ands(rd, hd, rs); break;
            case 5: case 7: if (x) a.SubsX(rd, hd, rs); else a.Subs(rd, hd, rs); break;
            case 6: if (x) { a.EorX(rd, hd, rs); a.TstX(rd); } else { a.Eor(rd, hd, rs); a.Tst(rd); } break;
            }

            bool logic = aluOp == 1 || aluOp == 4 || aluOp == 6;
            nzcvKind = logic ? 2 : aluOp == 0 ? 0 : 1;
            return true;
        };

        // константа -> поле N:immr:imms логической команды ARM64 (AND/ORR/EOR с маской), -1 — не кодируется
        auto logicImm = [](uint64_t v, int bits) -> int32_t
        {
            if (bits == 32) v = (v & 0xFFFFFFFFull) | (v << 32);
            if (v == 0 || v == ~0ull) return -1;

            for (int size = 2; size <= 64; size *= 2)
            {
                uint64_t mask = size == 64 ? ~0ull : ((1ull << size) - 1);
                uint64_t e = v & mask;
                bool rep = true;
                for (int k = size; k < 64; k += size) if (((v >> k) & mask) != e) { rep = false; break; }
                if (!rep) continue;

                // элемент — повёрнутая полоса единиц
                for (int r = 0; r < size; r++)
                {
                    uint64_t rot = r == 0 ? e : (((e >> r) | (e << (size - r))) & mask);
                    if (rot != 0 && ((rot + 1) & rot) == 0)
                    {
                        int ones = __builtin_popcountll(rot);
                        if (ones == size) return -1;
                        uint32_t immr = (uint32_t)((size - r) % size);
                        uint32_t imms = ((uint32_t)(~(size - 1) << 1) & 0x3Fu) | (uint32_t)(ones - 1);
                        uint32_t n = size == 64 ? 1u : 0u;
                        return (int32_t)((n << 12) | (immr << 6) | (imms & 0x3F));
                    }
                }

                return -1;
            }

            return -1;
        };

        // регистр гостя в кэше (32/64 бит) -> регистр хоста, иначе -1
        auto cachedReg = [&](int index, int bits) -> int
        {
            bool high = false;
            int h = (bits == 32 || bits == 64) ? a.CachedG(index, bits, rex != 0, high) : -1;
            return high ? -1 : h;
        };

        // 64-битный стек: X1 -> [RSP - 8]
        // val — регистр хоста со значением. Адрес считается сразу из кэшированного RSP (меньше копий; отладка: DIMOBOX_NOFOLD)
        auto push64 = [&](int val = 1)
        {
            int hs = noFold ? -1 : cachedReg(ESP, 64);

            if (hs >= 0)
            {
                a.SubImmX(2, hs, 8);
                a.Host64(true, 8, fail, true);
                a.StoreHostR(val, 64);
                a.MovXR(hs, 2);
                return;
            }

            a.LoadG(2, ESP, 64, true);
            a.SubImmX(2, 2, 8);
            a.MovXR(3, 2);
            a.Host64(true, 8, fail);
            a.StoreHostN(val, 64);
            a.StoreG(ESP, 3, 64, true);
        };

        // чтение в X0, новый RSP — в X3
        auto pop64 = [&](uint32_t extra)
        {
            a.LoadG(2, ESP, 64, true);
            a.AddConstX(3, 2, 8 + (int64_t)extra);
            a.Host64(false, 8, fail, !noFold);
            if (noFold) a.LoadHostN(0, 64); else a.LoadHostR(0, 64);
        };

        // серия PUSH/POP подряд (пролог и эпилог функций: push rbx; push rsi; push rdi; push r12…): одна проверка кэша
        // страниц на весь диапазон стека, дальше — простые ldr/str (было ~10 команд ARM на каждую). Диапазон через
        // границу страницы или промах — запасной путь: интерпретатор выполнит первую команду и блок выйдет (RIP не тот).
        // Возвращает длину серии от опкода (0 — не серия). Отладка: DIMOBOX_NOSTACKRUN=1
        auto pushPopRun = [&](bool push) -> uint32_t
        {
            static const bool noRun = []() { char* v = nullptr; size_t len = 0; _dupenv_s(&v, &len, "DIMOBOX_NOSTACKRUN"); bool r = v != nullptr; free(v); return r; }();
            int hs = noFold ? -1 : cachedReg(ESP, 64);

            if (noRun || hs < 0 || crossOnly || p66 || f2 || f3 || segBase || lockPrefix || (rex & 0x0E))
            {
                return 0;
            }

            int regs[8];
            int nRegs = 0;
            uint32_t runLen = 0;
            const uint8_t* q = p;

            while (nRegs < 8 && count + (uint32_t)nRegs < 64)
            {
                uint32_t kk = 0;
                uint8_t rx = 0;

                // первая команда: REX уже разобран (rex); дальше — только REX без R/X (W ничего не меняет)
                if (nRegs > 0 && (q[0] & 0xF0) == 0x40)
                {
                    rx = q[0];
                    kk = 1;
                }
                else if (nRegs == 0)
                {
                    rx = rex;
                }

                if (rx & 0x06) break;
                if (pos + k + runLen + kk + 1 > 0x1000) break;

                uint8_t o2 = q[kk];
                if (push ? (o2 < 0x50 || o2 > 0x57) : (o2 < 0x58 || o2 > 0x5F)) break;

                int r = (o2 & 7) | ((rx & 1) ? 8 : 0);
                if (r == ESP) break;

                regs[nRegs++] = r;
                runLen += kk + 1;
                q += kk + 1;
            }

            if (nRegs < 2)
            {
                return 0;
            }

            const int bytes = 8 * nRegs;

            if (push) a.SubImmX(2, hs, (uint32_t)bytes); else a.MovXR(2, hs);
            a.Host64(push, bytes, fail, true);
            a.AddX3(4, 4, 2);                                       // X4 — адрес нижнего слова в памяти хоста

            for (int i = 0; i < nRegs; i++)
            {
                // TSO (SMP): барьер перед каждым обращением, как у отдельных команд (первый поставил Host64)
                if (a.tso && i > 0) a.I(push ? 0xD5033BBFu : 0xD50339BFu);

                // PUSH: первая команда пишет в самое верхнее слово
                uint32_t slot = push ? (uint32_t)(nRegs - 1 - i) : (uint32_t)i;
                int h = cachedReg(regs[i], 64);

                if (push)
                {
                    if (h < 0) { a.LoadG(1, regs[i], 64, true); h = 1; }
                    a.I(0xF9000000u | (slot << 10) | (4u << 5) | (uint32_t)h);     // str xh, [x4, #8 * slot]
                }
                else if (h >= 0)
                {
                    a.I(0xF9400000u | (slot << 10) | (4u << 5) | (uint32_t)h);     // ldr xh, [x4, #8 * slot]
                }
                else
                {
                    a.I(0xF9400000u | (slot << 10) | (4u << 5) | 0u);              // ldr x0, [x4, #8 * slot]
                    a.StoreG(regs[i], 0, 64, true);
                }
            }

            if (push) a.MovXR(hs, 2); else a.AddImmX(hs, 2, (uint32_t)bytes);

            // команды серии — в счёт блока (последнюю добавит общий count++)
            count += (uint32_t)(nRegs - 1);
            return runLen;
        };

        // серия 64-битных MOV r, [база + смещение] (или MOV [база + смещение], r) с одной базой без индекса: сохранение и
        // восстановление регистров через [rsp+N], чтение полей одной структуры. Одна проверка кэша страниц на весь
        // диапазон (до 64 байт, смещения кратны 8 от наименьшего), дальше ldr/str. Промах или диапазон через границу
        // страницы — запасной путь первой команды и выход из блока. Отладка: DIMOBOX_NOMOVRUN=1
        auto movRun = [&]() -> uint32_t
        {
            static const bool noRun = []() { char* v = nullptr; size_t len = 0; _dupenv_s(&v, &len, "DIMOBOX_NOMOVRUN"); bool r = v != nullptr; free(v); return r; }();

            if (noRun || noFold || crossOnly || p66 || f2 || f3 || segBase || lockPrefix || !a.regCache)
            {
                return 0;
            }

            const bool store = op == 0x89;
            int regs[8];
            int64_t disps[8];
            int nRegs = 0, base = -1;
            uint32_t runLen = 0;
            const uint8_t* q = p;                   // опкод текущей команды серии
            uint8_t rx = rex;

            while (nRegs < 8 && count + (uint32_t)nRegs < 64)
            {
                if (nRegs > 0)
                {
                    // следующая: только REX.W (+R/B) и тот же опкод
                    if ((q[0] & 0xFA) != 0x48 || pos + k + runLen + 16 > 0x1000) break;
                    rx = q[0];
                    if (q[1] != op) break;
                    q++;
                }

                Op64 oi;
                int ri = 0;
                uint32_t ml = JitModRM64(q + 1, rx, oi, ri);

                if (oi.isReg || oi.ripRel || oi.index >= 0 || oi.base < 0) break;
                if (nRegs == 0) base = oi.base;
                else if (oi.base != base) break;

                // загрузка в саму базу: дальше база другая — она последняя в серии
                regs[nRegs] = ri;
                disps[nRegs] = oi.disp;
                nRegs++;
                runLen += (nRegs > 1 ? 1u : 0u) + 1 + ml;
                q += 1 + ml;

                if (!store && ri == base) break;
            }

            if (nRegs < 2)
            {
                return 0;
            }

            int64_t lo = disps[0], hi = disps[0];

            for (int i = 1; i < nRegs; i++)
            {
                lo = std::min(lo, disps[i]);
                hi = std::max(hi, disps[i]);
            }

            // смещения кратны 8 от наименьшего, диапазон не больше 64 байт (размер в retry-стабе — 6 бит)
            while (nRegs >= 2)
            {
                bool okRun = hi + 8 - lo <= 64;
                for (int i = 0; i < nRegs && okRun; i++) okRun = ((disps[i] - lo) & 7) == 0;
                if (okRun) break;

                // укоротить серию с конца
                nRegs--;
                uint32_t cut = 0;
                {
                    // пересчитать длину: заново пройти первые nRegs команд
                    const uint8_t* r = p;
                    for (int i = 0; i < nRegs; i++)
                    {
                        if (i > 0) { r++; cut++; }
                        Op64 oi;
                        int ri = 0;
                        uint32_t ml = JitModRM64(r + 1, i == 0 ? rex : r[-1], oi, ri);
                        cut += 1 + ml;
                        r += 1 + ml;
                    }
                }
                runLen = cut;
                lo = hi = disps[0];
                for (int i = 1; i < nRegs; i++) { lo = std::min(lo, disps[i]); hi = std::max(hi, disps[i]); }
            }

            if (nRegs < 2)
            {
                return 0;
            }

            const int bytes = (int)(hi + 8 - lo);
            bool hiB = false;
            int hb = a.CachedG(base, 64, true, hiB);

            if (hb >= 0) a.AddConstX(2, hb, lo);
            else { a.LoadG(2, base, 64, true); a.AddConstX(2, 2, lo); }

            a.Host64(store, bytes, fail, true);
            a.AddX3(4, 4, 2);                                       // X4 — адрес [база + lo] в памяти хоста

            for (int i = 0; i < nRegs; i++)
            {
                if (a.tso && i > 0) a.I(store ? 0xD5033BBFu : 0xD50339BFu);

                uint32_t slot = (uint32_t)((disps[i] - lo) / 8);
                int h = cachedReg(regs[i], 64);

                if (store)
                {
                    if (h < 0) { a.LoadG(1, regs[i], 64, true); h = 1; }
                    a.I(0xF9000000u | (slot << 10) | (4u << 5) | (uint32_t)h);     // str xh, [x4, #8 * slot]
                }
                else if (h >= 0)
                {
                    a.I(0xF9400000u | (slot << 10) | (4u << 5) | (uint32_t)h);     // ldr xh, [x4, #8 * slot]
                }
                else
                {
                    a.I(0xF9400000u | (slot << 10) | (4u << 5) | 0u);              // ldr x0, [x4, #8 * slot]
                    a.StoreG(regs[i], 0, 64, true);
                }
            }

            count += (uint32_t)(nRegs - 1);
            return runLen;
        };

        // SF ZF PF по X0 (bits 32/64) -> W5
        auto szp = [&](int bits)
        {
            if (bits == 64) a.TstX(0); else a.Tst(0);
            a.Cset(6, EQ); a.Orr(5, 5, 6, 6);
            a.Cset(6, MI); a.Orr(5, 5, 6, 7);
            a.Ubfx(6, 0, 0, 8);
            a.LoadParity6();
            a.Orr(5, 5, 6, 2);
        };

        auto modrm = [&](uint32_t at) { len = at + JitModRM64(p + at, rex, o, reg); };

        if (!bad)
        {
            if (lseLock)
            {
                // LOCK op [m], ...: X4 — указатель хоста (запись), невыровненный — интерпретатору. Атомарная команда
                // возвращает старое значение в X3, флаги — обычным alu по нему (как у x86 — по значению до записи)
                const bool byteOp = (op < 0x40 && !(op & 1)) || op == 0x80 || op == 0x86 || op == 0xFE ||
                    (op == 0x0F && (op2 == 0xB0 || op2 == 0xC0));
                const int bits = byteOp ? 8 : os;
                const bool x = bits == 64;
                const bool rx = rex != 0;           // AH..BH без REX
                // размер в битах 31:30 атомарной команды (база дана для 32 бит: 10)
                auto sized = [&](uint32_t base) -> uint32_t
                {
                    base &= 0x3FFFFFFFu;
                    return base | (bits == 64 ? 0xC0000000u : bits == 32 ? 0x80000000u : bits == 16 ? 0x40000000u : 0u);
                };
                int kind = 0;           // 0 CMPXCHG, 1 XADD, 2 ALU r/m,r, 3 ALU r/m,imm, 4 INC/DEC, 5 XCHG, 6 BTS/BTR/BTC, 7 CMPXCHG16B
                int aluOp = 0;
                int64_t imm = 0;

                if (op == 0x0F && op2 == 0xBA)
                {
                    modrm(2);
                    kind = 6;
                    aluOp = reg & 7;
                    imm = p[len] & (bits - 1);
                    len += 1;
                }
                else if (op == 0x0F && op2 == 0xC7) { modrm(2); kind = 7; }
                else if (op == 0x0F) { modrm(2); kind = (op2 == 0xB0 || op2 == 0xB1) ? 0 : 1; }
                else if (op == 0x86 || op == 0x87) { modrm(1); kind = 5; }
                else if (op == 0xFE || op == 0xFF) { modrm(1); kind = 4; aluOp = (reg & 7) == 0 ? 0 : 5; }
                else if (op == 0x80 || op == 0x81 || op == 0x83)
                {
                    modrm(1);
                    kind = 3;
                    aluOp = reg & 7;

                    if (op != 0x81) { imm = (int64_t)(int8_t)p[len]; len += 1; }
                    else if (bits == 16) { imm = (int64_t)(int16_t)(p[len] | (p[len + 1] << 8)); len += 2; }
                    else { imm = (int64_t)imm32(p + len); len += 4; }
                }
                else { modrm(1); kind = 2; aluOp = op >> 3; }

                {
                    address(k + len);
                    a.Host64(true, kind == 7 ? 16 : bits / 8, fail);

                    // невыровненный — интерпретатору (атомарные команды ARM требуют выравнивания)
                    if (bits > 8 || kind == 7)
                    {
                        a.I(kind == 7 ? 0xF2400C9Fu : (x ? 0xF240089Fu : bits == 32 ? 0xF240049Fu : 0xF240009Fu));   // tst x4, #(размер - 1)
                        fail.push_back(a.BCond(NE));
                    }

                    // атомарная команда: base | Rs << 16 | Rn (x4) << 5 | Rt
                    auto atomic = [&](uint32_t base, int rs, int rt) { a.I(sized(base) | ((uint32_t)rs << 16) | (4u << 5) | (uint32_t)rt); };

                    if (kind == 6)
                    {
                        // BTS/BTR/BTC: маска бита, старое значение -> X3, CF = старый бит (остальные флаги не меняются)
                        a.MovX(9, 1ull << imm);
                        atomic(aluOp == 5 ? 0xB8E03000u : (aluOp == 6 ? 0xB8E01000u : 0xB8E02000u), 9, 3);
                        a.UbfxX(5, 3, (int)imm, 1);
                        a.MergeFlags(0x001);
                    }
                    else if (kind == 7)
                    {
                        // CMPXCHG16B: CASPAL x0:x1 (RDX:RAX -> старое), x6:x7 (RCX:RBX); ZF = совпало. RDX:RAX = старое
                        // (при совпадении это то же значение)
                        a.LoadG(0, EAX, 64, true);
                        a.LoadG(1, EDX, 64, true);
                        a.LoadG(6, EBX, 64, true);
                        a.LoadG(7, ECX, 64, true);
                        a.MovXR(10, 0);
                        a.MovXR(11, 1);
                        a.I(0x4860FC00u | (0u << 16) | (4u << 5) | 6u);           // caspal x0, x1, x6, x7, [x4]
                        a.EorX(12, 0, 10);
                        a.EorX(13, 1, 11);
                        a.OrrX(12, 12, 13);
                        a.I(0xF100019Fu);                                         // cmp x12, #0
                        a.I(0x1A9F17E5u);                                         // cset w5, eq
                        a.I(0x531A64A5u);                                         // lsl w5, w5, #6: ZF
                        a.MergeFlags(0x040);
                        a.StoreG(EAX, 0, 64, true);
                        a.StoreG(EDX, 1, 64, true);
                    }
                    else if (kind == 0)
                    {
                        // CMPXCHG: CASAL x9 (ожидаемое -> старое), x1 (новое)
                        a.LoadG(0, EAX, bits, true);
                        a.LoadG(1, reg, bits, rx);
                        a.MovXR(9, 0);
                        a.I(sized(0x88E0FC00u) | (9u << 16) | (4u << 5) | 1u);
                        a.MovXR(3, 9);
                        a.MovXR(1, 9);
                        alu(7, bits);
                        a.I((x ? 0xB5000000u : 0x35000000u) | 0u);               // cbnz: не равно — RAX = старое
                        size_t ne = a.Pos() - 1;
                        size_t over = a.B();
                        a.Patch(ne);
                        a.StoreG(EAX, 3, bits, true);
                        a.Patch(over);
                    }
                    else if (kind == 5)
                    {
                        a.LoadG(1, reg, bits, rx);
                        atomic(0xB8E08000u, 1, 3);                               // SWPAL
                        a.StoreG(reg, 3, bits, rx);
                    }
                    else
                    {
                        // операнд -> X1
                        if (kind == 1 || kind == 2) a.LoadG(1, reg, bits, rx);
                        else if (kind == 3) a.MovX(1, x ? (uint64_t)imm : (uint64_t)(uint32_t)imm);
                        else a.MovX(1, 1);

                        switch (aluOp)
                        {
                        case 0: atomic(0xB8E00000u, 1, 3); break;                // LDADDAL
                        case 1: atomic(0xB8E03000u, 1, 3); break;                // LDSETAL (OR)
                        case 6: atomic(0xB8E02000u, 1, 3); break;                // LDEORAL (XOR)
                        case 4:                                                  // AND: LDCLRAL с ~операнд
                            a.I((x ? 0xAA2103E9u : 0x2A2103E9u));               // mvn x9, x1
                            atomic(0xB8E01000u, 9, 3);
                            break;
                        default:                                                 // SUB: LDADDAL с -операнд
                            a.I((x ? 0xCB0103E9u : 0x4B0103E9u));               // neg x9, x1
                            atomic(0xB8E00000u, 9, 3);
                            break;
                        }

                        a.MovXR(0, 3);

                        if (kind == 4)
                        {
                            // INC/DEC: флаги как у обычного INC/DEC (CF прежний)
                            a.MovXR(12, 0);
                            a.MovX(1, 1);

                            if (bits == 8 || bits == 16)
                            {
                                int sh = 32 - bits;
                                a.Lsl(10, 0, sh); a.Lsl(11, 1, sh);
                                if (aluOp == 0) a.Adds(10, 10, 11); else a.Subs(10, 10, 11);
                                a.Lsr(0, 10, sh);
                            }
                            else if (x) { if (aluOp == 0) a.AddsX(0, 0, 1); else a.SubsX(0, 0, 1); }
                            else { if (aluOp == 0) a.Adds(0, 0, 1); else a.Subs(0, 0, 1); }

                            if (!flagsDead && !flagsDeadJcc)
                            {
                                a.FlagsMerge(3, true, true, flagsLive, 0x8D4 & flagsLive);
                            }

                            nzcvKind = 3;
                        }
                        else
                        {
                            alu(aluOp, bits);
                        }

                        if (kind == 1)
                        {
                            a.StoreG(reg, 3, bits, rx);                          // XADD: регистр = старое значение
                        }
                    }

                    native = true;
                }
            }
            else if (op < 0x40 && (op & 7) < 6 && !(((op >> 3) == 2 || (op >> 3) == 3) && !(op & 1)))
            {
                int aluOp = op >> 3, form = op & 7;
                int bits = (form & 1) ? os : 8;

                if (form < 4)
                {
                    modrm(1);
                    uint32_t total = k + len;

                    if (o.isReg && form < 2 && regAlu(aluOp, bits, cachedReg(o.reg, bits), cachedReg(reg, bits)))
                    {
                    }
                    else if (o.isReg && form >= 2 && regAlu(aluOp, bits, cachedReg(reg, bits), cachedReg(o.reg, bits)))
                    {
                    }
                    else if (form < 2)
                    {
                        loadE(bits, aluOp != 7, total);
                        a.LoadG(1, reg, bits, rex != 0);
                        alu(aluOp, bits);
                        if (aluOp != 7) storeE(bits);
                    }
                    else
                    {
                        loadE(bits, false, total);
                        a.MovXR(1, 0);
                        a.LoadG(0, reg, bits, rex != 0);
                        alu(aluOp, bits);
                        if (aluOp != 7) a.StoreG(reg, 0, bits, rex != 0);
                    }

                    native = true;
                }
                else
                {
                    int64_t v = form == 4 ? (int64_t)p[1] : (bits == 16 ? (int64_t)(p[1] | (p[2] << 8)) : (int64_t)imm32(p + 1));
                    len = form == 4 ? 2 : (bits == 16 ? 3 : 5);
                    a.MovX(1, bits == 64 ? (uint64_t)v : (uint64_t)(uint32_t)v);

                    if (!regAlu(aluOp, bits, cachedReg(EAX, bits), 1))
                    {
                        a.LoadG(0, EAX, bits, rex != 0);
                        alu(aluOp, bits);
                        if (aluOp != 7) a.StoreG(EAX, 0, bits, rex != 0);
                    }

                    native = true;
                }
            }
            else if (op == 0x80 || op == 0x81 || op == 0x83)
            {
                modrm(1);
                int bits = op == 0x80 ? 8 : os;
                int64_t v = op == 0x81 ? (bits == 16 ? (int64_t)(p[len] | (p[len + 1] << 8)) : (int64_t)imm32(p + len)) : (int64_t)(int8_t)p[len];
                if (op == 0x80) v = p[len];
                if (bits == 16) v &= 0xFFFF;
                len += op == 0x81 ? (bits == 16 ? 2 : 4) : 1;

                int sub7 = reg & 7;
                bool fast = o.isReg && cachedReg(o.reg, bits) >= 0 && (flagsDead || flagsDeadJcc) && !noRegAlu && (bits == 32 || bits == 64);
                int32_t li = fast && (sub7 == 1 || sub7 == 4 || sub7 == 6) ? logicImm((uint64_t)v, bits) : -1;
                int64_t sv = bits == 32 ? (int64_t)(int32_t)(uint32_t)v : v;
                uint32_t sf = bits == 64 ? 0x80000000u : 0;

                if (fast && li >= 0)
                {
                    // AND/OR/XOR с маской-константой — одной командой ARM (ands/orr/eor #imm), без загрузки константы
                    uint32_t hd = (uint32_t)cachedReg(o.reg, bits);
                    uint32_t opc = sub7 == 4 ? 0x72000000u : (sub7 == 1 ? 0x32000000u : 0x52000000u);   // ands / orr / eor
                    a.I(sf | opc | ((uint32_t)li << 10) | (hd << 5) | hd);
                    if (sub7 != 4) { if (bits == 64) a.TstX((int)hd); else a.Tst((int)hd); }
                    nzcvKind = 2;
                    native = true;
                }
                else if (fast && (sub7 == 0 || sub7 == 5 || sub7 == 7) && sv > -4096 && sv < 4096)
                {
                    // ADD/SUB/CMP с малой константой — adds/subs #imm (отрицательная — обратной командой: NZCV тот же)
                    uint32_t hd = (uint32_t)cachedReg(o.reg, bits);
                    uint32_t rd = sub7 == 7 ? 31u : hd;
                    bool add = (sub7 == 0) == (sv >= 0);
                    uint32_t imm = (uint32_t)(sv >= 0 ? sv : -sv);
                    a.I(sf | (add ? 0x31000000u : 0x71000000u) | (imm << 10) | (hd << 5) | rd);
                    nzcvKind = sub7 == 0 ? 0 : 1;
                    native = true;
                }
                else if (o.isReg && cachedReg(o.reg, bits) >= 0 && (flagsDead || flagsDeadJcc) && (reg & 7) != 2 && (reg & 7) != 3 && !noRegAlu)
                {
                    a.MovX(1, bits == 64 ? (uint64_t)v : (uint64_t)(uint32_t)v);
                    regAlu(reg & 7, bits, cachedReg(o.reg, bits), 1);
                    native = true;
                }
                else if (!((reg & 7) == 2 || (reg & 7) == 3) || bits != 8)
                {
                    loadE(bits, (reg & 7) != 7, k + len);
                    a.MovX(1, bits == 64 ? (uint64_t)v : (uint64_t)(uint32_t)v);
                    alu(reg & 7, bits);
                    if ((reg & 7) != 7) storeE(bits);
                    native = true;
                }
            }
            else if (op == 0x84 || op == 0x85)
            {
                int bits = (op & 1) ? os : 8;
                modrm(1);

                if (!(o.isReg && regAlu(4, bits, cachedReg(o.reg, bits), cachedReg(reg, bits), true)))
                {
                    loadE(bits, false, k + len);
                    a.LoadG(1, reg, bits, rex != 0);
                    alu(4, bits);
                }

                native = true;
            }
            else if (moffs)
            {
                const int bits = (op & 1) ? os : 8;
                const bool write = op >= 0xA2;
                len = p67 ? 5 : 9;
                uint64_t offset = 0;
                std::memcpy(&offset, p + 1, len - 1);
                a.MovX(2, offset);

                // Префикс 67 обнуляет старшие биты смещения до прибавления базы FS/GS.
                if (segBase)
                {
                    a.Field(6, 9, segBase == 1 ? a.fsBaseOff : a.gsBaseOff);
                    a.AddX3(2, 2, 9);
                }

                const bool fold = !noFold;
                a.Host64(write, bits / 8, fail, fold);

                if (write)
                {
                    a.LoadG(0, EAX, bits, true);
                    if (fold) a.StoreHostR(0, bits);
                    else a.StoreHostN(0, bits);
                }
                else
                {
                    if (fold) a.LoadHostR(0, bits);
                    else a.LoadHostN(0, bits);
                    a.StoreG(EAX, 0, bits, true);
                }

                native = true;
            }
            else if (op == 0xA8 || op == 0xA9)
            {
                int bits = op == 0xA9 ? os : 8;
                int64_t v = op == 0xA8 ? (int64_t)p[1] : (bits == 16 ? (int64_t)(p[1] | (p[2] << 8)) : (int64_t)imm32(p + 1));
                len = op == 0xA8 ? 2 : (bits == 16 ? 3 : 5);
                a.MovX(1, bits == 64 ? (uint64_t)v : (uint64_t)(uint32_t)v);

                if (!regAlu(4, bits, cachedReg(EAX, bits), 1, true))
                {
                    a.LoadG(0, EAX, bits, rex != 0);
                    alu(4, bits);
                }

                native = true;
            }
            else if ((op == 0x89 || op == 0x8B) && W && (len = movRun()) != 0)
            {
                native = true;
            }
            else if (op >= 0x88 && op <= 0x8B)
            {
                int bits = (op & 1) ? os : 8;
                modrm(1);

                // регистры из кэша (32/64 бита) — без промежуточной копии в X0/X1
                int hr = cachedReg(reg, bits);
                int hm = o.isReg ? cachedReg(o.reg, bits) : -1;
                bool direct = !noFold && hr >= 0;

                if (direct && o.isReg && hm >= 0)
                {
                    if (op <= 0x89) { if (bits == 64) a.MovXR(hm, hr); else a.Mov(hm, hr); }
                    else { if (bits == 64) a.MovXR(hr, hm); else a.Mov(hr, hm); }
                }
                else if (direct && !o.isReg)
                {
                    address(k + len);
                    a.Host64(op <= 0x89, bits / 8, fail, true);
                    if (op <= 0x89) a.StoreHostR(hr, bits); else a.LoadHostR(hr, bits);
                }
                else if (op <= 0x89)
                {
                    a.LoadG(1, reg, bits, rex != 0);

                    if (o.isReg) a.StoreG(o.reg, 1, bits, rex != 0);
                    else
                    {
                        address(k + len);
                        a.Host64(true, bits / 8, fail, !noFold);
                        if (noFold) a.StoreHostN(1, bits); else a.StoreHostR(1, bits);
                    }
                }
                else
                {
                    loadE(bits, false, k + len);
                    a.StoreG(reg, 0, bits, rex != 0);
                }

                native = true;
            }
            else if (op == 0x8D)
            {
                modrm(1);

                if (!o.isReg && !segBase)
                {
                    address(k + len);
                    if (os == 32) a.Mov(2, 2);      // 32-битный результат: старшая половина — нули
                    a.StoreG(reg, 2, os == 64 ? 64 : 32, true);
                    native = true;
                }
            }
            else if (op == 0x63 && W)
            {
                // MOVSXD r64, r/m32
                modrm(1);
                loadE(32, false, k + len);
                a.Sxtw(0, 0);
                a.StoreG(reg, 0, 64, true);
                native = true;
            }
            else if (op >= 0xB0 && op <= 0xBF)
            {
                int r = (op & 7) | ((rex & 1) ? 8 : 0);

                if (op >= 0xB8)
                {
                    if (W)
                    {
                        uint64_t v; std::memcpy(&v, p + 1, 8);
                        a.MovX(0, v);
                        len = 9;
                    }
                    else
                    {
                        a.MovW(0, (uint32_t)imm32(p + 1));
                        len = 5;
                    }

                    a.StoreG(r, 0, os, true);
                }
                else
                {
                    a.MovW(0, p[1]);
                    a.StoreG(r, 0, 8, rex != 0);
                    len = 2;
                }

                native = true;
            }
            else if (op == 0xC6 || op == 0xC7)
            {
                modrm(1);
                int bits = op == 0xC7 ? os : 8;
                int64_t v = bits == 8 ? (int64_t)p[len] : (bits == 16 ? (int64_t)(p[len] | (p[len + 1] << 8)) : (int64_t)imm32(p + len));
                len += bits == 8 ? 1 : (bits == 16 ? 2 : 4);

                if ((reg & 7) == 0)
                {
                    a.MovX(1, bits == 64 ? (uint64_t)v : (uint64_t)(uint32_t)v);

                    if (o.isReg) a.StoreG(o.reg, 1, bits, rex != 0);
                    else
                    {
                        address(k + len);
                        a.Host64(true, bits / 8, fail, !noFold);
                        if (noFold) a.StoreHostN(1, bits); else a.StoreHostR(1, bits);
                    }

                    native = true;
                }
            }
            else if (op >= 0x50 && op <= 0x57 && (len = pushPopRun(true)) != 0)
            {
                native = true;
            }
            else if (op >= 0x50 && op <= 0x57)
            {
                int from = (op & 7) | ((rex & 1) ? 8 : 0);
                int hv = noFold ? -1 : cachedReg(from, 64);

                if (hv >= 0)
                {
                    push64(hv);
                }
                else
                {
                    a.LoadG(1, from, 64, true);
                    push64();
                }

                len = 1;
                native = true;
            }
            else if (op >= 0x58 && op <= 0x5F && (len = pushPopRun(false)) != 0)
            {
                native = true;
            }
            else if (op >= 0x58 && op <= 0x5F)
            {
                int to = (op & 7) | ((rex & 1) ? 8 : 0);
                int hs = noFold ? -1 : cachedReg(ESP, 64);
                int hd = noFold ? -1 : cachedReg(to, 64);

                if (hs >= 0 && hd >= 0 && to != ESP)
                {
                    a.MovXR(2, hs);
                    a.Host64(false, 8, fail, true);
                    a.LoadHostR(hd, 64);
                    a.AddImmX(hs, 2, 8);
                }
                else
                {
                    pop64(0);
                    a.StoreG(ESP, 3, 64, true);
                    a.StoreG(to, 0, 64, true);
                }

                len = 1;
                native = true;
            }
            else if (op == 0x68 || op == 0x6A)
            {
                a.MovX(1, (uint64_t)(op == 0x68 ? (int64_t)imm32(p + 1) : (int64_t)(int8_t)p[1]));
                push64();
                len = op == 0x68 ? 5 : 2;
                native = true;
            }
            else if (op == 0x9C && !p66)
            {
                // PUSHF: (EFLAGS & 247FD7h) | 2 — как GetFlags() интерпретатора, минус VM/RF
                if (a.FlagsInReg()) a.Mov(1, 29);
                else a.Field(0, 1, a.eflagsOff);
                a.MovX(9, 0x247FD7ull);
                a.And(1, 1, 9);
                a.MovW(9, 2);
                a.Orr(1, 1, 9);
                push64();
                len = 1;
                native = true;
            }
            else if ((op == 0xF5 || op == 0xF8 || op == 0xF9 || op == 0xFC || op == 0xFD) && !(Off10() & 2))
            {
                // CMC/CLC/STC/CLD/STD: один бит EFLAGS. CF может жить в NZCV — но команды, читающие флаги,
                // не дают killsFrom их выкинуть, поэтому в хранилище (W29/eflags) CF всегда верный
                len = 1;

                a.MovW(10, op == 0xFC || op == 0xFD ? 0x400u : 1u);
                int fr = a.FlagsInReg() ? 29 : 9;

                if (!a.FlagsInReg()) a.Field(0, 9, a.eflagsOff);

                if (op == 0xF8 || op == 0xFC) a.Bic(fr, fr, 10);
                else if (op == 0xF5) a.Eor(fr, fr, 10);
                else a.Orr(fr, fr, 10);

                if (!a.FlagsInReg()) a.Field(1, 9, a.eflagsOff);

                native = true;
            }
            else if ((op == 0xFA || op == 0xFB) && !(Off10() & 1))
            {
                // CLI/STI: в кольце 0 всегда разрешены; кольцо 3 — интерпретатору (#GP по IOPL)
                len = 1;
                a.I(0xF24102BFu);                                       // tst x21, #1<<63 (кольцо 3)
                fail.push_back(a.BCond(NE));

                a.MovW(10, 0x200);                                      // IF

                if (a.FlagsInReg())
                {
                    if (op == 0xFA) a.Bic(29, 29, 10);
                    else a.Orr(29, 29, 10);
                }
                else
                {
                    a.Field(0, 9, a.eflagsOff);
                    if (op == 0xFA) a.Bic(9, 9, 10);
                    else a.Orr(9, 9, 10);
                    a.Field(1, 9, a.eflagsOff);
                }

                if (op == 0xFB)
                {
                    // STI: тень прерываний — диспетчер даст выполниться следующей команде до входа в IRQ
                    a.MovW(9, 1);
                    a.Field(3, 9, off(&inhibitNext));
                    a.ExitAt(ip + 1, n + 1);
                    endsBlock = true;
                }

                native = true;
            }
            else if ((op >= 0x70 && op <= 0x7F) || op == 0xEB || op == 0xE9)
            {
                uint32_t size = op == 0xE9 ? 5 : 2;
                int64_t rel = op == 0xE9 ? (int64_t)imm32(p + 1) : (int64_t)(int8_t)p[1];
                uint64_t next = rip + k + size;
                uint64_t target = next + (uint64_t)rel;

                len = size;

                if (op <= 0x7F)
                {
                    int arm = prevNzcv >= 0 ? NzcvCond(prevNzcv, op & 15) : -1;

                    // суперблок: не взято — код идёт дальше, без перехода в другой блок
                    if (superJcc < SuperMax() && (next >> 12) == (rip >> 12) && !crossOnly)
                    {
                        size_t skip;

                        superJcc++;

                        if (arm >= 0) skip = a.BCond(static_cast<decltype(EQ)>(arm ^ 1));
                        else { a.Condition(op & 15); skip = (op & 1) ? a.Cbnz(6) : a.Cbz(6); }

                        exitTo(target, n + 1);
                        a.Patch(skip);
                        native = true;
                    }
                    else
                    {
                        size_t taken;

                        if (arm >= 0) taken = a.BCond(static_cast<decltype(EQ)>(arm));
                        else { a.Condition(op & 15); taken = (op & 1) ? a.Cbz(6) : a.Cbnz(6); }

                        exitTo(next, n + 1);
                        a.Patch(taken);
                        exitTo(target, n + 1);
                        native = true;
                        endsBlock = true;
                    }
                }
                else
                {
                    exitTo(target, n + 1);
                    native = true;
                    endsBlock = true;
                }
            }
            else if (op == 0xE8)
            {
                uint64_t next = rip + k + 5;
                uint64_t target = next + (uint64_t)(int64_t)imm32(p + 1);

                len = 5;
                prefetchRet(next);
                a.MovX(1, next);
                push64();
                size_t rsbAdr = rsbPush(next);
                exitTo(target, n + 1);
                rsbLanding(rsbAdr, next);
                endsBlock = true;
                native = true;
            }
            else if (op == 0xC3 || op == 0xC2)
            {
                uint32_t extra = op == 0xC2 ? (uint32_t)(p[1] | (p[2] << 8)) : 0;

                len = op == 0xC2 ? 3 : 1;
                pop64(extra);
                a.StoreG(ESP, 3, 64, true);
                countExit(2);
                for (size_t miss : rsbPop(n + 1)) a.Patch(miss);
                a.ExitRegX(n + 1);
                endsBlock = true;
                native = true;
            }
            else if (op == 0xC9)
            {
                // LEAVE: RSP = RBP; POP RBP
                a.LoadG(2, EBP, 64, true);
                a.MovXR(3, 2);
                a.AddImmX(3, 3, 8);
                a.Host64(false, 8, fail);
                a.LoadHostN(0, 64);
                a.StoreG(ESP, 3, 64, true);
                a.StoreG(EBP, 0, 64, true);
                len = 1;
                native = true;
            }
            else if (carryRotate)
            {
                modrm(1);
                const int bits = (op & 1) ? os : 8;
                const int mask = bits == 64 ? 63 : 31;
                const bool left = (reg & 7) == 2;
                const bool variable = op >= 0xD2;
                const int count = op < 0xC2 ? (p[len++] & mask) : 1;

                loadE(bits, true, k + len);

                if (variable || count != 0)
                {
                    size_t unchanged = 0;

                    if (variable)
                    {
                        a.LoadG(7, ECX, 8, true);
                        a.Ubfx(7, 7, 0, bits == 64 ? 6 : 5);
                        unchanged = a.Cbz(7);

                        // Счёт после маски не выше 31: для байта достаточно вычесть 18 и 9,
                        // для слова — 17. При 32/64 битах деление по модулю не требуется.
                        auto reduce = [&](int period)
                        {
                            a.CmpImm(7, period);
                            a.SubImm(10, 7, period);
                            a.Reg3(0x1A800000u, 7, 10, 7, ::CS << 2);   // csel w7, w10, w7, hs
                        };
                        if (bits == 8) { reduce(18); reduce(9); }
                        if (bits == 16) reduce(17);
                    }

                    if (a.FlagsInReg()) a.Ubfx(5, 29, 0, 1);
                    else { a.Field(0, 5, a.eflagsOff); a.Ubfx(5, 5, 0, 1); }

                    const int c = count % (bits + 1);
                    const size_t fullTurn = variable && bits < 32 ? a.Cbz(7) : 0;

                    if (variable || c != 0)
                    {
                        a.MovXR(12, 0);

                        if (variable)
                        {
                            a.SubImm(9, 7, 1);
                            a.MovW(13, bits);
                            a.Sub(13, 13, 7);
                        }

                        auto shift = [&](bool l, int dst, int src, bool byCount)
                        {
                            if (variable) a.Reg3(l ? 0x9AC02000u : 0x9AC02400u, dst, src, byCount ? 9 : 13);
                            else if (l) a.LslX(dst, src, byCount ? c - 1 : bits - c);
                            else a.LsrX(dst, src, byCount ? c - 1 : bits - c);
                        };

                        // Сначала вставить CF на первом шаге, затем сдвинуть две части
                        // кольца. На ARM при этом ни один сдвиг не равен 64.
                        if (left)
                        {
                            a.OrrX(10, 5, 12, 1);
                            a.LsrX(11, 12, 1);
                        }
                        else
                        {
                            a.LsrX(10, 12, 1);
                            a.OrrX(10, 10, 5, bits - 1);
                            a.LslX(11, 12, 1);
                        }

                        shift(left, 10, 10, true);
                        shift(!left, 11, 11, false);
                        a.OrrX(0, 10, 11);
                        shift(false, 5, 12, !left);
                        a.Ubfx(5, 5, 0, 1);
                    }

                    // При полном обороте CF и результат прежние. OF вычисляется
                    // как в Shift64, если счёт после маски был ненулевым.
                    if (fullTurn) a.Patch(fullTurn);
                    a.UbfxX(6, 0, bits - 1, 1);
                    if (left) a.Eor(6, 6, 5);
                    else { a.UbfxX(9, 0, bits - 2, 1); a.Eor(6, 6, 9); }
                    a.Orr(5, 5, 6, 11);
                    a.MergeFlags(0x801);
                    if (variable) a.Patch(unchanged);
                }

                if (bits == 32) a.Mov(0, 0);
                storeE(bits);
                native = true;
            }
            else if ((op == 0xC1 || op == 0xD1) && (((p[1] >> 3) & 7) != 2 && ((p[1] >> 3) & 7) != 3))
            {
                modrm(1);
                int bits = os;
                int mask = bits == 64 ? 63 : 31;
                uint32_t c = op == 0xD1 ? 1 : (p[len] & mask);
                len += op == 0xC1 ? 1 : 0;
                int sop = (reg & 7) == 6 ? 4 : (reg & 7);

                if (wordRotate)
                {
                    loadE(16, true, k + len);

                    if (c)
                    {
                        // Две копии слова позволяют выполнить ROL/ROR одной
                        // 32-битной командой. Ненулевой счёт 16 обновляет CF/OF как в Shift64.
                        const int rot = (sop == 0 ? -(int)c : (int)c) & 15;

                        if (rot)
                        {
                            a.Orr(0, 0, 0, 16);
                            a.Ror(0, 0, rot);
                        }

                        a.Ubfx(5, 0, sop == 0 ? 0 : 15, 1);
                        a.Ubfx(6, 0, 15, 1);
                        if (sop == 0) a.Eor(6, 6, 5);
                        else { a.Ubfx(9, 0, 14, 1); a.Eor(6, 6, 9); }
                        a.Orr(5, 5, 6, 11);
                        a.MergeFlags(0x801);
                    }

                    storeE(16);
                    native = true;
                }
                else if (bits == 16 && c != 0 && c < 16)
                {
                    // 16 бит: SHL, SHR, SAR (другие формы сюда не попадают — см. word16)
                    loadE(16, true, k + len);
                    a.MovXR(12, 0);

                    if (sop == 4)
                    {
                        a.Lsl(0, 12, (int)c);
                        a.Ubfx(5, 12, 16 - (int)c, 1);
                        a.Ubfx(6, 0, 15, 1);
                        a.Eor(6, 6, 5);
                    }
                    else if (sop == 5)
                    {
                        a.Lsr(0, 12, (int)c);
                        a.Ubfx(5, 12, (int)c - 1, 1);
                        a.Ubfx(6, 12, 15, 1);
                    }
                    else
                    {
                        a.Sxth(12, 12);
                        a.Asr(0, 12, (int)c);
                        a.Ubfx(5, 12, (int)c - 1, 1);
                        a.MovW(6, 0);
                    }

                    a.Ubfx(0, 0, 0, 16);
                    a.Orr(5, 5, 6, 11);

                    // SF ZF по 16 битам, PF по младшему байту
                    a.Lsl(9, 0, 16);
                    a.Tst(9);
                    a.Cset(6, EQ); a.Orr(5, 5, 6, 6);
                    a.Cset(6, MI); a.Orr(5, 5, 6, 7);
                    a.Ubfx(6, 0, 0, 8);
                    a.LoadParity6();
                    a.Orr(5, 5, 6, 2);
                    a.MergeFlags(0x8D5);

                    storeE(16);
                    native = true;
                }
                else if (bits != 16 && c != 0 && flagsDead)
                {
                    // флаги не нужны (их перезапишет команда дальше): только результат
                    loadE(bits, true, k + len);
                    bool x = bits == 64;

                    switch (sop)
                    {
                    case 0: if (x) a.RorX(0, 0, 64 - (int)c); else a.Ror(0, 0, 32 - (int)c); break;
                    case 1: if (x) a.RorX(0, 0, (int)c); else a.Ror(0, 0, (int)c); break;
                    case 4: if (x) a.LslX(0, 0, (int)c); else a.Lsl(0, 0, (int)c); break;
                    case 5: if (x) a.LsrX(0, 0, (int)c); else a.Lsr(0, 0, (int)c); break;
                    default: if (x) a.AsrX(0, 0, (int)c); else a.Asr(0, 0, (int)c); break;
                    }

                    storeE(bits);
                    native = true;
                }
                else if (bits != 16 && c != 0)
                {
                    loadE(bits, true, k + len);
                    a.MovXR(12, 0);
                    bool x = bits == 64;
                    int top = bits - 1;

                    switch (sop)
                    {
                    case 0: if (x) a.RorX(0, 12, 64 - (int)c); else a.Ror(0, 12, 32 - (int)c);
                        a.Ubfx(5, 0, 0, 1); if (x) a.LsrX(6, 0, 63); else a.Lsr(6, 0, 31); a.Eor(6, 6, 5); break;
                    case 1: if (x) a.RorX(0, 12, (int)c); else a.Ror(0, 12, (int)c);
                        if (x) { a.LsrX(5, 0, 63); a.UbfxX(6, 0, 62, 1); } else { a.Lsr(5, 0, 31); a.Ubfx(6, 0, 30, 1); } a.Eor(6, 6, 5); break;
                    case 4: if (x) { a.LslX(0, 12, (int)c); a.UbfxX(5, 12, 64 - (int)c, 1); a.LsrX(6, 0, 63); }
                        else { a.Lsl(0, 12, (int)c); a.Ubfx(5, 12, 32 - (int)c, 1); a.Lsr(6, 0, 31); } a.Eor(6, 6, 5); break;
                    case 5: if (x) { a.LsrX(0, 12, (int)c); a.UbfxX(5, 12, (int)c - 1, 1); a.LsrX(6, 12, 63); }
                        else { a.Lsr(0, 12, (int)c); a.Ubfx(5, 12, (int)c - 1, 1); a.Lsr(6, 12, 31); } break;
                    default: if (x) { a.AsrX(0, 12, (int)c); a.UbfxX(5, 12, (int)c - 1, 1); }
                        else { a.Asr(0, 12, (int)c); a.Ubfx(5, 12, (int)c - 1, 1); } a.MovW(6, 0); break;
                    }

                    (void)top;
                    a.Orr(5, 5, 6, 11);

                    if (sop >= 4) { szp(bits); a.MergeFlags(0x8D5); }     // как интерпретатор 64: AF = 0
                    else a.MergeFlags(0x801);

                    storeE(bits);
                    native = true;
                }
            }
            else if ((op == 0xC0 || op == 0xD0 || op == 0xD2) && (((p[1] >> 3) & 7) != 2 && ((p[1] >> 3) & 7) != 3))
            {
                // отладка: DIMOBOX_NO8SHIFT — маска выключения (1 ROL/ROR, 2 SHL, 4 SHR, 8 SAR, 16 счёт из CL)
                static const int no8 = []() { char* e = nullptr; size_t len2 = 0; _dupenv_s(&e, &len2, "DIMOBOX_NO8SHIFT"); int r = e ? (int)std::strtol(e, nullptr, 0) : 0; free(e); return r; }();
                int sopD = (reg & 7) == 6 ? 4 : (reg & 7);
                int dbgBit = sopD <= 1 ? 1 : sopD == 4 ? 2 : sopD == 5 ? 4 : 8;

                if (op == 0xD2) dbgBit |= 16;

                if (no8 & dbgBit)
                {
                    // выключено для отладки — интерпретатор
                }
                else
                {
                // сдвиги 8 бит: ROL ROR SHL SHR SAR r/m8 (RCL/RCR — интерпретатору); счёт — константа или CL (маска 31),
                // семантика — как у интерпретатора (Shift64): SHL/SHR/SAR чистят AF, OF по-разному, ROL/ROR трогают только CF/OF
                modrm(1);
                int sop = (reg & 7) == 6 ? 4 : (reg & 7);
                bool var = op == 0xD2;
                uint32_t c = op == 0xD0 ? 1 : 0;

                if (op == 0xC0) { c = p[len] & 31; len += 1; }

                if (c != 0 || var)
                {
                    loadE(8, true, k + len);
                    a.MovXR(12, 0);                     // W12 = исходное значение

                    if (var)
                    {
                        a.LoadG(7, ECX, 8, true);
                        a.MovW(9, 31);
                        a.And(7, 7, 9);                 // W7 = счёт (маска 31)
                    }

                    size_t zero = var ? a.Cbz(7) : 0;

                    // SF ZF PF по 8 битам результата в W0 -> W5 (биты 7, 6, 2); W5 уже держит CF (бит 0) и OF (бит 11)
                    auto szp8 = [&]()
                    {
                        a.Lsl(9, 0, 24);
                        a.Tst(9);
                        a.Cset(6, EQ); a.Orr(5, 5, 6, 6);
                        a.Cset(6, MI); a.Orr(5, 5, 6, 7);
                        a.Ubfx(6, 0, 0, 8);
                        a.LoadParity6();
                        a.Orr(5, 5, 6, 2);
                    };

                    if (sop <= 1)
                    {
                        // циклические: байт тиражируем на 32 бита и вращаем 32-битным ROR — младший байт совпадает с ROR8
                        a.MovW(9, 0x01010101u);
                        a.I(0x1B007C00u | (9u << 16) | (0u << 5) | 0u);      // mul w0, w0, w9

                        if (var)
                        {
                            a.MovW(9, 7);
                            a.And(10, 7, 9);                                // c8 = счёт & 7

                            if (sop == 0)
                            {
                                a.Sub(10, 31, 10);                          // -c8
                                a.And(10, 10, 9);                           // (8 - c8) & 7
                            }

                            a.I(0x1AC02C00u | (10u << 16) | (0u << 5) | 0u);   // rorv w0, w0, w10
                        }
                        else
                        {
                            uint32_t c8 = c & 7;

                            if (c8 != 0) a.Ror(0, 0, (int)(sop == 0 ? (8 - c8) & 7 : c8));
                        }

                        if (!flagsDead)
                        {
                            if (sop == 0)
                            {
                                a.Ubfx(5, 0, 0, 1);                         // ROL: CF = бит 0 результата
                                a.Ubfx(6, 0, 7, 1);
                                a.Eor(6, 6, 5);                             // OF = знак ^ CF
                            }
                            else
                            {
                                a.Ubfx(5, 0, 7, 1);                         // ROR: CF = бит 7 результата
                                a.Ubfx(6, 0, 6, 1);
                                a.Eor(6, 6, 5);                             // OF = бит 6 ^ бит 7
                            }

                            a.Orr(5, 5, 6, 11);
                            a.MergeFlags(0x801);                            // ROL/ROR: только CF и OF
                        }
                    }
                    else if (sop == 4)
                    {
                        if (var)
                        {
                            a.I(0x1AC02000u | (7u << 16) | (0u << 5) | 0u);    // lslv w0, w0, w7 (счёт >= 8 -> младший байт 0)
                        }
                        else if (c <= 8)
                        {
                            a.Lsl(0, 12, (int)c);
                        }
                        else
                        {
                            a.MovW(0, 0);
                        }

                        if (!flagsDead)
                        {
                            if (var)
                            {
                                // CF = бит (8 - счёт) для счёта 1..8, иначе 0: сдвиг (8 - c) & 31 по копии (старших бит у неё нет)
                                a.MovW(9, 8);
                                a.Sub(9, 9, 7);
                                a.MovW(10, 31);
                                a.And(9, 9, 10);
                                a.I(0x1AC02400u | (9u << 16) | (12u << 5) | 5u);   // lsrv w5, w12, w9
                                a.MovW(10, 1);
                                a.And(5, 5, 10);
                            }
                            else if (c <= 8)
                            {
                                a.Ubfx(5, 12, (int)(8 - c), 1);             // CF = выдвинутый бит
                            }
                            else
                            {
                                a.MovW(5, 0);                               // счёт > 8: результат и CF нулевые
                            }

                            a.Ubfx(6, 0, 7, 1);
                            a.Eor(6, 6, 5);                                 // OF = знак результата ^ CF
                            a.Orr(5, 5, 6, 11);
                            szp8();
                            a.MergeFlags(0x8D5);
                        }
                    }
                    else if (sop == 5)
                    {
                        if (var)
                        {
                            a.I(0x1AC02400u | (7u << 16) | (0u << 5) | 0u);    // lsrv w0, w0, w7 (счёт >= 8 -> 0)
                        }
                        else if (c < 8)
                        {
                            a.Lsr(0, 12, (int)c);
                        }
                        else
                        {
                            a.MovW(0, 0);
                        }

                        if (!flagsDead)
                        {
                            if (var)
                            {
                                a.SubImm(9, 7, 1);
                                a.I(0x1AC02400u | (9u << 16) | (12u << 5) | 5u);   // CF = бит (счёт - 1)
                                a.MovW(10, 1);
                                a.And(5, 5, 10);
                            }
                            else if (c <= 8)
                            {
                                a.Ubfx(5, 12, (int)(c - 1), 1);
                            }
                            else
                            {
                                a.MovW(5, 0);
                            }

                            a.Ubfx(6, 12, 7, 1);                            // OF = знак исходного значения
                            a.Orr(5, 5, 6, 11);
                            szp8();
                            a.MergeFlags(0x8D5);
                        }
                    }
                    else
                    {
                        // SAR: сдвиг результата min(счёт, 7), CF = бит min(счёт, 8) - 1 знакорасширенного, OF = 0
                        a.Sxtb(12, 12);

                        if (var)
                        {
                            a.MovW(9, 7);
                            a.I(0x6B00001Fu | (9u << 16) | (7u << 5));          // cmp w7, w9
                            a.I(0x1A800000u | (9u << 16) | (3u << 12) | (7u << 5) | 10u);   // csel w10, w7, w9, cc: min(c, 7)
                            a.MovW(9, 8);
                            a.I(0x6B00001Fu | (9u << 16) | (7u << 5));          // cmp w7, w9
                            a.I(0x1A800000u | (9u << 16) | (3u << 12) | (7u << 5) | 11u);   // csel w11, w7, w9, cc: min(c, 8)
                            a.I(0x1AC02800u | (10u << 16) | (12u << 5) | 0u);   // asrv w0, w12, w10

                            if (!flagsDead)
                            {
                                a.SubImm(11, 11, 1);
                                a.I(0x1AC02800u | (11u << 16) | (12u << 5) | 5u);   // asrv w5, w12, w11
                                a.MovW(10, 1);
                                a.And(5, 5, 10);
                                szp8();
                                a.MergeFlags(0x8D5);
                            }
                        }
                        else
                        {
                            a.Asr(0, 12, (int)(c < 7 ? c : 7));

                            if (!flagsDead)
                            {
                                a.Ubfx(5, 12, (int)(c < 8 ? c - 1 : 7), 1);
                                szp8();
                                a.MergeFlags(0x8D5);
                            }
                        }
                    }

                    if (var) a.Patch(zero);

                    storeE(8);
                }

                native = true;
                }
            }
            else if ((op == 0xF7 || op == 0xF6) && (((p[1] >> 3) & 7) == 0 || ((p[1] >> 3) & 7) == 2 || ((p[1] >> 3) & 7) == 3))
            {
                modrm(1);
                int bits = op == 0xF7 ? os : 8;

                if ((reg & 7) == 0)
                {
                    int64_t v = bits == 8 ? (int64_t)p[len] : bits == 16 ? (int64_t)(p[len] | (p[len + 1] << 8)) : (int64_t)imm32(p + len);
                    len += bits == 8 ? 1 : bits / 8 > 4 ? 4 : bits / 8;
                    loadE(bits, false, k + len);
                    a.MovX(1, bits == 64 ? (uint64_t)v : (uint64_t)(uint32_t)v);
                    alu(4, bits);
                }
                else
                {
                    loadE(bits, true, k + len);

                    if ((reg & 7) == 2)
                    {
                        a.MovX(9, bits == 64 ? ~0ull : (bits == 32 ? 0xFFFFFFFFull : 0xFFull));
                        a.EorX(0, 0, 9);
                    }
                    else
                    {
                        a.MovXR(1, 0);
                        a.MovX(0, 0);
                        alu(5, bits);
                    }

                    storeE(bits);
                }

                native = true;
            }
            else if (op == 0xFE || op == 0xFF)
            {
                modrm(1);
                int bits = op == 0xFF ? os : 8;
                int r = reg & 7;

                if (r == 0 || r == 1)
                {
                    loadE(bits, true, k + len);
                    a.MovXR(12, 0);
                    a.MovX(1, 1);

                    if (bits == 8 || bits == 16)
                    {
                        int sh = 32 - bits;
                        a.Lsl(10, 0, sh); a.Lsl(11, 1, sh);
                        if (r == 0) a.Adds(10, 10, 11); else a.Subs(10, 10, 11);
                        a.Lsr(0, 10, sh);
                    }
                    else if (bits == 64) { if (r == 0) a.AddsX(0, 0, 1); else a.SubsX(0, 0, 1); }
                    else { if (r == 0) a.Adds(0, 0, 1); else a.Subs(0, 0, 1); }

                    if (!flagsDead && !flagsDeadJcc)
                    {
                        a.FlagsMerge(3, true, true, flagsLive, 0x8D4 & flagsLive);
                    }

                    storeE(bits);
                    nzcvKind = 3;           // INC/DEC: ZF SF OF — из NZCV, CF прежний
                    native = true;
                }
                else if (op == 0xFF && (r == 2 || r == 4))
                {
                    // CALL/JMP r/m64
                    uint64_t next = rip + k + len;

                    loadE(64, false, k + len);

                    size_t rsbAdr = 0;

                    if (r == 2)
                    {
                        a.MovXR(13, 0);
                        prefetchRet(next);
                        a.MovX(1, next);
                        push64();
                        rsbAdr = rsbPush(next);     // X13 не трогает
                        a.MovXR(0, 13);
                    }

                    countExit(3);
                    a.ExitRegX(n + 1);
                    rsbLanding(rsbAdr, next);
                    endsBlock = true;
                    native = true;
                }
                else if (op == 0xFF && r == 6)
                {
                    loadE(64, false, k + len);
                    a.MovXR(1, 0);
                    push64();
                    native = true;
                }
            }
            else if (op == 0x99 && os != 16 && !(Off9() & 1))
            {
                // CDQ / CQO: EDX/RDX = знак EAX/RAX
                len = 1;
                if (os == 64) { a.LoadG(0, EAX, 64, true); a.AsrX(1, 0, 63); }
                else { a.LoadG(0, EAX, 32, true); a.I(0x131F7C01u); }      // asr w1, w0, #31
                a.StoreG(EDX, 1, os, true);
                native = true;
            }
            else if (op == 0x87 && os != 16 && !(Off9() & 2))
            {
                // XCHG r/m, r (одно ядро: LOCK не нужен)
                modrm(1);
                int bits = os;

                if (o.isReg)
                {
                    a.LoadG(0, o.reg, bits, true);
                    a.LoadG(1, reg, bits, true);
                    a.StoreG(o.reg, 1, bits, true);
                    a.StoreG(reg, 0, bits, true);
                }
                else
                {
                    address(k + len);
                    a.Host64(true, bits / 8, fail);
                    a.LoadHostN(0, bits);
                    a.LoadG(1, reg, bits, true);
                    a.StoreHostN(1, bits);
                    a.StoreG(reg, 0, bits, true);
                }

                native = true;
            }
            else if (op == 0x69 || op == 0x6B)
            {
                modrm(1);
                int64_t v = op == 0x69 ? (int64_t)imm32(p + len) : (int64_t)(int8_t)p[len];
                len += op == 0x69 ? 4 : 1;
                loadE(os, false, k + len);
                a.MovX(1, (uint64_t)v);
                // умножение ниже, общее с 0F AF
                if (os == 64) { a.MulX(9, 0, 1); a.SmulhX(10, 0, 1); a.AsrX(11, 9, 63); a.MovXR(0, 9); a.SubsX(31, 10, 11); }
                else { a.Smull(0, 0, 1); a.Sxtw(9, 0); a.CmpX(0, 9); }
                a.Cset(5, NE); a.Orr(5, 5, 5, 11);
                if (os == 32) a.Mov(0, 0);
                a.MergeFlags(0x801);     // как интерпретатор: только CF и OF
                a.StoreG(reg, 0, os, true);
                native = true;
            }
            else if (op == 0x98)
            {
                // CDQE (REX.W): RAX = sext(EAX); CWDE: EAX = sext(AX) (старшая половина RAX — 0)
                if (W) { a.LoadG(0, EAX, 32, true); a.Sxtw(0, 0); a.StoreG(EAX, 0, 64, true); }
                else { a.LoadG(0, EAX, 16, true); a.Sxth(0, 0); a.Mov(0, 0); a.StoreG(EAX, 0, 32, true); }
                len = 1;
                native = true;
            }
            else if (op == 0x90 && !(rex & 1))
            {
                len = 1;            // NOP, PAUSE, XCHG AX,AX
                native = true;
            }
            else if (op == 0xD3 && (((p[1] >> 3) & 7) >= 4 || ((p[1] >> 3) & 7) <= 1))
            {
                // SHL/SHR/SAL/SAR r/m, CL; счёт 0 — значение и флаги прежние (32 бита — старшая половина обнуляется)
                modrm(1);
                int bits = os;
                bool x = bits == 64;
                int sop = reg & 7;

                loadE(bits, true, k + len);
                a.MovXR(12, 0);
                a.LoadG(7, ECX, 8, true);
                a.MovW(9, x ? 63 : 31);
                a.And(7, 7, 9);
                size_t zero = a.Cbz(7);
                uint32_t sf = x ? 0x80000000u : 0;

                if (sop <= 1)
                {
                    // ROL = ROR на (bits - c); CF и OF — как у формы с константой
                    if (sop == 0) { a.MovW(9, (uint32_t)bits); a.Sub(9, 9, 7); }
                    a.I(0x1AC02C00u | sf | ((sop == 0 ? 9u : 7u) << 16) | (12u << 5) | 0u);      // rorv

                    if (sop == 0) { a.Ubfx(5, 0, 0, 1); if (x) a.LsrX(6, 0, 63); else a.Lsr(6, 0, 31); }
                    else if (x) { a.LsrX(5, 0, 63); a.UbfxX(6, 0, 62, 1); }
                    else { a.Lsr(5, 0, 31); a.Ubfx(6, 0, 30, 1); }

                    a.Eor(6, 6, 5);
                    a.Orr(5, 5, 6, 11);
                    a.MergeFlags(0x801);
                }
                else if (sop == 4 || sop == 6)
                {
                    a.I(0x1AC02000u | sf | (7u << 16) | (12u << 5) | 0u);       // lslv
                    a.MovW(9, (uint32_t)bits);
                    a.Sub(9, 9, 7);
                    a.I(0x1AC02400u | sf | (9u << 16) | (12u << 5) | 5u);       // lsrv: CF = бит (bits - c)
                    a.MovW(9, 1); a.And(5, 5, 9);
                    if (x) a.LsrX(6, 0, 63); else a.Lsr(6, 0, 31);
                    a.Eor(6, 6, 5);
                }
                else
                {
                    uint32_t shr = sop == 5 ? 0x1AC02400u : 0x1AC02800u;
                    a.SubImm(9, 7, 1);
                    a.I(shr | sf | (9u << 16) | (12u << 5) | 5u);               // CF = бит (c - 1)
                    a.MovW(9, 1); a.And(5, 5, 9);
                    a.I(shr | sf | (7u << 16) | (12u << 5) | 0u);
                    if (sop == 5) { if (x) a.LsrX(6, 12, 63); else a.Lsr(6, 12, 31); }
                    else a.MovW(6, 0);
                }

                if (sop >= 4)
                {
                    a.Orr(5, 5, 6, 11);
                    szp(bits);
                    a.MergeFlags(0x8D5);
                }

                a.Patch(zero);
                storeE(bits);
                native = true;
            }
            else if (op == 0xF7 && ((p[1] >> 3) & 7) >= 4)
            {
                // MUL/IMUL/DIV/IDIV: деление — только без переполнения и на ненулевой делитель (иначе интерпретатор: #DE)
                modrm(1);
                int sub = reg & 7;
                bool x = os == 64;

                loadE(os, false, k + len);
                a.MovXR(1, 0);

                if (sub == 4 || sub == 5)
                {
                    a.LoadG(0, EAX, os, true);

                    if (x)
                    {
                        a.MulX(9, 0, 1);
                        if (sub == 4) { a.I(0x9BC07C00u | (1u << 16) | (0u << 5) | 10u); a.SubsX(31, 10, 31); }     // umulh
                        else { a.SmulhX(10, 0, 1); a.AsrX(11, 9, 63); a.SubsX(31, 10, 11); }
                        a.MovXR(0, 9);
                    }
                    else
                    {
                        if (sub == 4) { a.I(0x9BA07C00u | (1u << 16) | (0u << 5) | 9u); a.LsrX(10, 9, 32); a.SubsX(31, 10, 31); }   // umull
                        else { a.Smull(9, 0, 1); a.Sxtw(11, 9); a.CmpX(9, 11); a.LsrX(10, 9, 32); }
                        a.Mov(0, 9);
                    }

                    a.Cset(5, NE); a.Orr(5, 5, 5, 11);
                    a.MergeFlags(0x801);
                    a.StoreG(EAX, 0, os, true);
                    a.StoreG(EDX, 10, os, true);
                }
                else
                {
                    a.I(0xB4000001u); fail.push_back(a.Pos() - 1);   // cbz x1
                    if (!x && sub == 7) a.Sxtw(1, 1);

                    if (x)
                    {
                        a.LoadG(0, EAX, 64, true);
                        a.LoadG(10, EDX, 64, true);

                        if (sub == 6)
                        {
                            a.I(0xB500000Au); fail.push_back(a.Pos() - 1);  // cbnz x10: делимое больше 64 бит — интерпретатор
                        }
                        else
                        {
                            a.AsrX(11, 0, 63);
                            a.SubsX(31, 10, 11);
                            fail.push_back(a.BCond(NE));
                            a.I(0xB100043Fu);               // cmn x1, #1
                            fail.push_back(a.BCond(EQ));
                        }
                    }
                    else
                    {
                        a.LoadG(0, EAX, 32, true);
                        a.LoadG(10, EDX, 32, true);
                        a.OrrX(0, 0, 10, 32);               // EDX:EAX
                    }

                    a.I((sub == 6 ? 0x9AC00800u : 0x9AC00C00u) | (1u << 16) | (0u << 5) | 9u);     // udiv/sdiv x9, x0, x1
                    a.I(0x9B008000u | (1u << 16) | (0u << 10) | (9u << 5) | 10u);                  // msub x10, x9, x1, x0

                    if (!x)
                    {
                        if (sub == 6) { a.LsrX(11, 9, 32); fail.push_back(a.Cbnz(11)); }
                        else { a.Sxtw(11, 9); a.CmpX(9, 11); fail.push_back(a.BCond(NE)); }
                        a.Mov(9, 9);
                        a.Mov(10, 10);
                    }

                    a.StoreG(EAX, 9, os, true);
                    a.StoreG(EDX, 10, os, true);
                }

                native = true;
            }
            else if (op == 0x0F && op2 >= 0xC8 && op2 <= 0xCF)
            {
                // BSWAP
                int r = (op2 & 7) | ((rex & 1) ? 8 : 0);
                a.LoadG(0, r, os, true);
                a.I(W ? 0xDAC00C00u : 0x5AC00800u);
                a.StoreG(r, 0, os, true);
                len = 2;
                native = true;
            }
            else if (endbr)
            {
                len = 3;
                native = true;
            }
            else if (op == 0x0F && (op2 == 0x1F || ((op2 == 0x18 || op2 == 0x0D) && (p[2] >> 6) != 3)))
            {
                modrm(2);           // NOP r/m, PREFETCH
                native = true;
            }
            else if (op == 0x0F && op2 == 0xAE && (p[2] >> 6) == 3 && ((p[2] >> 3) & 7) >= 5)
            {
                len = 3;            // LFENCE/MFENCE/SFENCE: одно ядро — ничего; несколько — dmb ish
                native = true;

                if (smpLive)
                {
                    a.I(0xD5033BBFu);
                }
            }
            else if (sseNeon)
            {
                modrm(2);
                int pf = ssePfx;                        // 0 ps, 1 66 (pd / целые), 2 F2 (sd), 3 F3 (ss)
                int dreg = reg & 15;

                auto V3 = [&](uint32_t enc, int d, int nn, int mm) { a.I(enc | ((uint32_t)mm << 16) | ((uint32_t)nn << 5) | (uint32_t)d); };
                auto V2 = [&](uint32_t enc, int d, int nn) { a.I(enc | ((uint32_t)nn << 5) | (uint32_t)d); };

                // XMM i <-> v: ldr/str q по смещению от X19 (12 бит * 16), иначе через X17
                auto xq = [&](bool store, int v, int i)
                {
                    int32_t at = (int32_t)off(&xmm[i]);
                    uint32_t enc = store ? 0x3D800000u : 0x3DC00000u;

                    if (at >= 0 && (at & 15) == 0 && at < 65536) { a.I(enc | ((uint32_t)(at / 16) << 10) | (19u << 5) | (uint32_t)v); return; }
                    a.MovX(17, (uint64_t)(int64_t)at);
                    a.AddX3(17, 19, 17);
                    a.I(enc | (17u << 5) | (uint32_t)v);
                };
                auto ldq = [&](int v, int i) { xq(false, v, i); };
                auto stq = [&](int v, int i) { xq(true, v, i); };

                // v<d>.<размер>[di] = v<n>[ni]; размер: 0 b, 1 h, 2 s, 3 d
                auto ins = [&](int d, int di, int nn, int ni, int sz)
                {
                    uint32_t imm5 = ((uint32_t)di << (sz + 1)) | (1u << sz);
                    a.I(0x6E000400u | (imm5 << 16) | (((uint32_t)ni << sz) << 11) | ((uint32_t)nn << 5) | (uint32_t)d);
                };

                // источник -> V1: регистр XMM или память (4/8/16 байт; aligned — невыровненное уходит интерпретатору: #GP)
                auto src = [&](int bytes, bool aligned)
                {
                    if (o.isReg) { ldq(1, o.reg & 15); return; }
                    address(k + len);
                    if (aligned) { a.UbfxX(9, 2, 0, 4); fail.push_back(a.Cbnz(9)); }
                    a.Host64(false, bytes, fail);
                    a.I((bytes == 16 ? 0x3DC00000u : bytes == 8 ? 0xFD400000u : 0xBD400000u) | (4u << 5) | 1u);
                };

                auto zero = [&](int v) { a.I(0x6F00E400u | (uint32_t)v); };                   // movi v.2d, #0
                auto copy = [&](int d, int nn) { V3(0x4EA01C00u, d, nn, nn); };              // mov v.16b

                // RC в MXCSR не «к ближайшему» — интерпретатору (CVTPS2DQ, CVTSS2SI)
                auto nearestOnly = [&]() { a.Field(0, 9, off(&mxcsr)); a.Ubfx(9, 9, 13, 2); fail.push_back(a.Cbnz(9)); };

                // CR0.EM / CR0.TS — #UD / #NM интерпретатором
                a.Field(0, 9, off(&cr0));
                a.Ubfx(9, 9, 2, 2);
                fail.push_back(a.Cbnz(9));

                uint32_t D = (pf == 1 || pf == 2) ? 0x00400000u : 0;     // sz = double
                bool scalar = pf >= 2;
                int lane = pf == 3 ? 2 : 3;

                switch (op2)
                {
                case 0x10:          // MOVSS / MOVSD xmm, xmm/m
                    if (o.isReg) { ldq(0, dreg); ldq(1, o.reg & 15); ins(0, 0, 1, 0, lane); stq(0, dreg); }
                    else { src(pf == 3 ? 4 : 8, false); stq(1, dreg); }
                    break;

                case 0x11:          // MOVSS / MOVSD xmm/m, xmm
                    if (o.isReg) { ldq(0, dreg); ldq(1, o.reg & 15); ins(1, 0, 0, 0, lane); stq(1, o.reg & 15); }
                    else
                    {
                        address(k + len);
                        a.Host64(true, pf == 3 ? 4 : 8, fail);
                        ldq(0, dreg);
                        a.I((pf == 3 ? 0xBD000000u : 0xFD000000u) | (4u << 5) | 0u);
                    }
                    break;

                case 0x51: case 0x58: case 0x59: case 0x5C: case 0x5D: case 0x5E: case 0x5F:
                    src(scalar ? (pf == 3 ? 4 : 8) : 16, !scalar);
                    ldq(0, dreg);

                    switch (op2)
                    {
                    case 0x58: V3(0x4E20D400u | D, 2, 0, 1); break;            // fadd
                    case 0x5C: V3(0x4EA0D400u | D, 2, 0, 1); break;            // fsub
                    case 0x59: V3(0x6E20DC00u | D, 2, 0, 1); break;            // fmul
                    case 0x5E: V3(0x6E20FC00u | D, 2, 0, 1); break;            // fdiv
                    case 0x51: V2(0x6EA1F800u | D, 2, 1); break;               // fsqrt
                    // MIN/MAX x86: при NaN и ±0 — второй операнд: сравнение и выбор (fmin/fmax ARM ведут себя иначе)
                    case 0x5D: V3(0x6EA0E400u | D, 2, 1, 0); V3(0x6E601C00u, 2, 0, 1); break;
                    default: V3(0x6EA0E400u | D, 2, 0, 1); V3(0x6E601C00u, 2, 0, 1); break;
                    }

                    // NaN в приёмнике: x86 возвращает его (с битом «тихий»), ARM предпочёл бы сигнальный NaN источника
                    if (op2 == 0x58 || op2 == 0x5C || op2 == 0x59 || op2 == 0x5E)
                    {
                        V3(0x4E20F400u | D, 3, 0, 0);       // fmax v3, v0, v0: приёмник, NaN — тихий
                        V3(0x4E20E400u | D, 4, 0, 0);       // fcmeq v4, v0, v0: приёмник не NaN
                        V3(0x6E601C00u, 4, 2, 3);           // bsl: результат или тихий приёмник
                        V3(0x4EA01C00u, 2, 4, 4);           // mov v2, v4
                    }

                    if (scalar) { ins(0, 0, 2, 0, lane); stq(0, dreg); }
                    else stq(2, dreg);
                    break;

                case 0xC2:          // CMPPS/PD/SS/SD: 0 eq, 1 lt, 2 le, 3 unord, 4 neq, 5 nlt, 6 nle, 7 ord
                {
                    int pred = p[len] & 7;
                    len++;
                    src(scalar ? (pf == 3 ? 4 : 8) : 16, !scalar);
                    ldq(0, dreg);

                    switch (pred & 3)
                    {
                    case 0: V3(0x4E20E400u | D, 2, 0, 1); break;               // fcmeq
                    case 1: V3(0x6EA0E400u | D, 2, 1, 0); break;               // fcmgt (src > dst)
                    case 2: V3(0x6E20E400u | D, 2, 1, 0); break;               // fcmge
                    default: V3(0x4E20E400u | D, 3, 0, 0); V3(0x4E20E400u | D, 4, 1, 1); V3(0x4E201C00u, 2, 3, 4); break;   // упорядочены
                    }

                    if ((pred == 3) || (pred >= 4 && pred != 7)) V2(0x6E205800u, 2, 2);       // not

                    if (scalar) { ins(0, 0, 2, 0, lane); stq(0, dreg); }
                    else stq(2, dreg);
                    break;
                }

                case 0x2E: case 0x2F:   // (U)COMISS / (U)COMISD: ZF PF CF, OF SF AF = 0
                    src(pf == 1 ? 8 : 4, false);
                    ldq(0, dreg);

                    if (!flagsDead)
                    {
                        a.I((pf == 1 ? 0x1E602000u : 0x1E202000u) | (1u << 16) | (0u << 5));   // fcmp
                        a.Cset(5, LT);                  // CF: меньше или NaN
                        a.Cset(6, VS); a.Orr(5, 5, 6, 2);       // PF: NaN
                        a.Orr(5, 5, 6, 6);                       // ZF: NaN ...
                        a.Cset(6, EQ); a.Orr(5, 5, 6, 6);       // ... или равно
                        a.MergeFlags(0x8D5);
                    }
                    break;

                case 0xC6:          // SHUFPS / SHUFPD
                {
                    int imm = p[len];
                    len++;
                    src(16, true);
                    ldq(0, dreg);

                    if (pf == 1) { ins(2, 0, 0, imm & 1, 3); ins(2, 1, 1, (imm >> 1) & 1, 3); }
                    else { ins(2, 0, 0, imm & 3, 2); ins(2, 1, 0, (imm >> 2) & 3, 2); ins(2, 2, 1, (imm >> 4) & 3, 2); ins(2, 3, 1, (imm >> 6) & 3, 2); }

                    stq(2, dreg);
                    break;
                }

                case 0x14: case 0x15:   // UNPCKLPS/HPS/LPD/HPD
                    src(16, true);
                    ldq(0, dreg);
                    V3((op2 == 0x14 ? 0x4E003800u : 0x4E007800u) | (pf == 1 ? 0x00C00000u : 0x00800000u), 2, 0, 1);
                    stq(2, dreg);
                    break;

                case 0x12: case 0x16:   // MOVLPS/MOVHLPS (12), MOVHPS/MOVLHPS (16), формы 66 — только с памятью
                    ldq(0, dreg);

                    if (o.isReg) { ldq(1, o.reg & 15); ins(0, op2 == 0x12 ? 0 : 1, 1, op2 == 0x12 ? 1 : 0, 3); }
                    else { src(8, false); ldq(0, dreg); ins(0, op2 == 0x12 ? 0 : 1, 1, 0, 3); }

                    stq(0, dreg);
                    break;

                case 0x13: case 0x17:   // MOVLPS/MOVHPS m64, xmm
                    address(k + len);
                    a.Host64(true, 8, fail);
                    ldq(0, dreg);
                    if (op2 == 0x17) ins(0, 0, 0, 1, 3);
                    a.I(0xFD000000u | (4u << 5) | 0u);
                    break;

                case 0x55: case 0xDF:   // ANDNPS/PD, PANDN: ~dst & src
                    src(16, true);
                    ldq(0, dreg);
                    V3(0x4E601C00u, 2, 1, 0);       // bic v2, v1, v0
                    stq(2, dreg);
                    break;

                case 0x5A:              // CVTSS2SD, CVTSD2SS, CVTPS2PD, CVTPD2PS
                    if (pf == 3) { src(4, false); ldq(0, dreg); V2(0x1E22C000u, 2, 1); ins(0, 0, 2, 0, 3); stq(0, dreg); }
                    else if (pf == 2) { src(8, false); ldq(0, dreg); V2(0x1E624000u, 2, 1); ins(0, 0, 2, 0, 2); stq(0, dreg); }
                    else if (pf == 0) { src(8, false); V2(0x0E617800u, 2, 1); stq(2, dreg); }
                    else { src(16, true); V2(0x0E616800u, 2, 1); stq(2, dreg); }
                    break;

                case 0x5B:              // CVTDQ2PS, CVTPS2DQ (66), CVTTPS2DQ (F3)
                    src(16, true);

                    if (pf == 0) { V2(0x4E21D800u, 2, 1); stq(2, dreg); break; }
                    if (pf == 1) { nearestOnly(); V2(0x4E21A800u, 2, 1); }      // fcvtns
                    else V2(0x4EA1B800u, 2, 1);                                  // fcvtzs

                    // вне диапазона и NaN — «неопределённое целое» 80000000h (ARM насыщает)
                    a.MovW(9, 0x4F000000u); V2(0x4E040C00u, 6, 9);             // 2^31
                    V2(0x4EA0F800u, 5, 1);                                       // |x|
                    V3(0x6EA0E400u, 5, 6, 5);                                    // 2^31 > |x|
                    a.MovW(9, 0x80000000u); V2(0x4E040C00u, 4, 9);
                    V3(0x6E601C00u, 5, 2, 4);                                    // bsl
                    stq(5, dreg);
                    break;

                case 0x2A:              // CVTSI2SS / CVTSI2SD xmm, r/m32/64
                {
                    int bits = W ? 64 : 32;
                    loadE(bits, false, k + len);
                    ldq(0, dreg);
                    V2((pf == 3 ? 0x1E220000u : 0x1E620000u) | (bits == 64 ? 0x80000000u : 0), 2, 0);
                    ins(0, 0, 2, 0, lane);
                    stq(0, dreg);
                    break;
                }

                case 0x2C: case 0x2D:   // CVTT / CVT SS2SI, SD2SI r32/64, xmm/m
                {
                    int bits = W ? 64 : 32;
                    bool dbl = pf == 2;
                    src(dbl ? 8 : 4, false);
                    if (op2 == 0x2D) nearestOnly();

                    uint32_t conv = op2 == 0x2C ? (dbl ? 0x1E780000u : 0x1E380000u) : (dbl ? 0x1E600000u : 0x1E200000u);
                    V2(conv | (bits == 64 ? 0x80000000u : 0), 0, 1);

                    // |x| < предела (2^31 / 2^63; double с округлением — 2^31 - 0,5), иначе 80000000h / 8000000000000000h
                    uint64_t limit = bits == 64 ? (dbl ? 0x43E0000000000000ull : 0x5F000000ull)
                        : (dbl ? (op2 == 0x2D ? 0x41DFFFFFFFE00000ull : 0x41E0000000000000ull) : 0x4F000000ull);
                    V2(dbl ? 0x1E60C000u : 0x1E20C000u, 5, 1);                  // fabs
                    a.MovX(9, limit);
                    V2(dbl ? 0x9E670000u : 0x1E270000u, 6, 9);                  // fmov s6/d6
                    a.I((dbl ? 0x1E602000u : 0x1E202000u) | (6u << 16) | (5u << 5));      // fcmp
                    a.MovX(9, bits == 64 ? 0x8000000000000000ull : 0x80000000ull);
                    a.I((bits == 64 ? 0x9A800000u : 0x1A800000u) | (9u << 16) | ((uint32_t)MI << 12) | (0u << 5) | 0u);   // csel mi
                    a.StoreG(reg, 0, bits, true);
                    break;
                }

                case 0x70:              // PSHUFD (66), PSHUFLW (F2), PSHUFHW (F3)
                {
                    int imm = p[len];
                    len++;
                    src(16, pf == 1);

                    if (pf == 1)
                    {
                        for (int i = 0; i < 4; i++) ins(2, i, 1, (imm >> (i * 2)) & 3, 2);
                    }
                    else
                    {
                        int base = pf == 3 ? 4 : 0;
                        copy(2, 1);
                        for (int i = 0; i < 4; i++) ins(2, base + i, 1, base + ((imm >> (i * 2)) & 3), 1);
                    }

                    stq(2, dreg);
                    break;
                }

                case 0x71: case 0x72: case 0x73:    // сдвиги на число: /2 SRL, /4 SRA, /6 SLL, 73 /3 /7 — байты
                {
                    int imm = p[len];
                    len++;
                    int sub = (p[2] >> 3) & 7;
                    int x = o.reg & 15;
                    int esize = op2 == 0x71 ? 16 : (op2 == 0x72 ? 32 : 64);
                    uint32_t szBits = op2 == 0x71 ? 0 : 0;      // размер — в immh
                    (void)szBits;
                    ldq(1, x);

                    if (op2 == 0x73 && (sub == 3 || sub == 7))
                    {
                        int nb = std::min(imm, 16);

                        if (nb >= 16) zero(2);
                        else if (nb == 0) copy(2, 1);
                        else
                        {
                            zero(7);
                            if (sub == 3) a.I(0x6E000000u | (7u << 16) | ((uint32_t)nb << 11) | (1u << 5) | 2u);           // ext v2, v1, v7, #n
                            else a.I(0x6E000000u | (1u << 16) | ((uint32_t)(16 - nb) << 11) | (7u << 5) | 2u);           // ext v2, v7, v1, #16-n
                        }
                    }
                    else if (sub == 4)
                    {
                        int sh = std::min(imm, esize - 1);
                        if (sh == 0) copy(2, 1);
                        else V2(0x4F000400u | ((uint32_t)(2 * esize - sh) << 16), 2, 1);      // sshr
                    }
                    else if (imm >= esize) zero(2);
                    else if (sub == 2)
                    {
                        if (imm == 0) copy(2, 1);
                        else V2(0x6F000400u | ((uint32_t)(2 * esize - imm) << 16), 2, 1);     // ushr
                    }
                    else V2(0x4F005400u | ((uint32_t)(esize + imm) << 16), 2, 1);           // shl

                    stq(2, x);
                    break;
                }

                case 0x7E:              // MOVQ xmm, xmm/m64 (F3): старшие 64 бита — нули
                    src(8, false);
                    V2(0x1E604000u, 2, 1);          // fmov d2, d1
                    stq(2, dreg);
                    break;

                case 0xD6:              // MOVQ xmm/m64, xmm (66)
                    if (o.isReg) { ldq(0, dreg); V2(0x1E604000u, 2, 0); stq(2, o.reg & 15); }
                    else
                    {
                        address(k + len);
                        a.Host64(true, 8, fail);
                        ldq(0, dreg);
                        a.I(0xFD000000u | (4u << 5) | 0u);
                    }
                    break;

                default:                // целочисленные 66 0F над 128 битами: V2 = V0 (приёмник) op V1 (источник)
                {
                    src(16, true);
                    ldq(0, dreg);

                    switch (op2)
                    {
                    case 0xFC: V3(0x4E208400u, 2, 0, 1); break;     // add b h s d
                    case 0xFD: V3(0x4E608400u, 2, 0, 1); break;
                    case 0xFE: V3(0x4EA08400u, 2, 0, 1); break;
                    case 0xD4: V3(0x4EE08400u, 2, 0, 1); break;
                    case 0xF8: V3(0x6E208400u, 2, 0, 1); break;     // sub
                    case 0xF9: V3(0x6E608400u, 2, 0, 1); break;
                    case 0xFA: V3(0x6EA08400u, 2, 0, 1); break;
                    case 0xFB: V3(0x6EE08400u, 2, 0, 1); break;
                    case 0xEC: V3(0x4E200C00u, 2, 0, 1); break;     // sqadd
                    case 0xED: V3(0x4E600C00u, 2, 0, 1); break;
                    case 0xDC: V3(0x6E200C00u, 2, 0, 1); break;     // uqadd
                    case 0xDD: V3(0x6E600C00u, 2, 0, 1); break;
                    case 0xE8: V3(0x4E202C00u, 2, 0, 1); break;     // sqsub
                    case 0xE9: V3(0x4E602C00u, 2, 0, 1); break;
                    case 0xD8: V3(0x6E202C00u, 2, 0, 1); break;     // uqsub
                    case 0xD9: V3(0x6E602C00u, 2, 0, 1); break;
                    case 0xDA: V3(0x6E206C00u, 2, 0, 1); break;     // umin b
                    case 0xDE: V3(0x6E206400u, 2, 0, 1); break;     // umax b
                    case 0xEA: V3(0x4E606C00u, 2, 0, 1); break;     // smin h
                    case 0xEE: V3(0x4E606400u, 2, 0, 1); break;     // smax h
                    case 0xE0: V3(0x6E201400u, 2, 0, 1); break;     // urhadd b (PAVGB)
                    case 0xE3: V3(0x6E601400u, 2, 0, 1); break;
                    case 0xD5: V3(0x4E609C00u, 2, 0, 1); break;     // mul h
                    case 0x74: V3(0x6E208C00u, 2, 0, 1); break;     // cmeq
                    case 0x75: V3(0x6E608C00u, 2, 0, 1); break;
                    case 0x76: V3(0x6EA08C00u, 2, 0, 1); break;
                    case 0x64: V3(0x4E203400u, 2, 0, 1); break;     // cmgt
                    case 0x65: V3(0x4E603400u, 2, 0, 1); break;
                    case 0x66: V3(0x4EA03400u, 2, 0, 1); break;
                    case 0x60: V3(0x4E003800u, 2, 0, 1); break;     // zip1 (PUNPCKL*)
                    case 0x61: V3(0x4E403800u, 2, 0, 1); break;
                    case 0x62: V3(0x4E803800u, 2, 0, 1); break;
                    case 0x6C: V3(0x4EC03800u, 2, 0, 1); break;
                    case 0x68: V3(0x4E007800u, 2, 0, 1); break;     // zip2 (PUNPCKH*)
                    case 0x69: V3(0x4E407800u, 2, 0, 1); break;
                    case 0x6A: V3(0x4E807800u, 2, 0, 1); break;
                    case 0x6D: V3(0x4EC07800u, 2, 0, 1); break;
                    case 0x63: V2(0x0E214800u, 2, 0); V2(0x4E214800u, 2, 1); break;      // sqxtn, sqxtn2 (PACKSSWB)
                    case 0x6B: V2(0x0E614800u, 2, 0); V2(0x4E614800u, 2, 1); break;      // PACKSSDW
                    case 0x67: V2(0x2E212800u, 2, 0); V2(0x6E212800u, 2, 1); break;      // sqxtun (PACKUSWB)
                    case 0xE5: case 0xE4:                           // PMULHW / PMULHUW: старшие половины произведений
                    {
                        uint32_t mull = op2 == 0xE5 ? 0x0E60C000u : 0x2E60C000u;
                        V3(mull, 3, 0, 1);
                        V3(mull | 0x40000000u, 4, 0, 1);
                        V3(0x4E405800u, 2, 3, 4);                   // uzp2 .8h
                        break;
                    }
                    case 0xF5:                                      // PMADDWD
                        V3(0x0E60C000u, 3, 0, 1);
                        V3(0x4E60C000u, 4, 0, 1);
                        V3(0x4EA0BC00u, 2, 3, 4);                   // addp .4s
                        break;
                    default:                                        // 0xF4 PMULUDQ: чётные 32-битные слова
                        V3(0x4E801800u, 3, 0, 0);
                        V3(0x4E801800u, 4, 1, 1);
                        V3(0x2EA0C000u, 2, 3, 4);                   // umull .2d
                        break;
                    }

                    stq(2, dreg);
                    break;
                }
                }

                native = true;
            }
            else if (sseAny || sse66)
            {
                // 128-битные пересылки и логика SSE: XMM в PcCpu, память — кэш страниц; CR0.EM/TS — интерпретатором (#UD/#NM),
                // выравнивание для MOVAPS/MOVDQA/MOVNT и операндов логики — тоже (#GP)
                modrm(2);
                bool store = op2 == 0x11 || op2 == 0x29 || op2 == 0x7F || op2 == 0x2B || op2 == 0xE7;
                bool logic = op2 == 0x54 || op2 == 0x56 || op2 == 0x57 || op2 == 0xDB || op2 == 0xEB || op2 == 0xEF;
                bool aligned = !(op2 == 0x10 || op2 == 0x11 || (f3 && (op2 == 0x6F || op2 == 0x7F)));

                if (!((op2 == 0x2B || op2 == 0xE7) && o.isReg))
                {
                    a.Field(0, 9, off(&cr0));
                    a.Ubfx(9, 9, 2, 2);
                    fail.push_back(a.Cbnz(9));

                    if (!o.isReg)
                    {
                        address(k + len);
                        if (aligned) { a.UbfxX(9, 2, 0, 4); fail.push_back(a.Cbnz(9)); }
                        a.Host64(store, 16, fail);
                    }

                    if (store)
                    {
                        a.XmmQ(false, 0, off(&xmm[reg]));
                        if (o.isReg) a.XmmQ(true, 0, off(&xmm[o.reg & 15]));
                        else a.I(0x3D800000u | (4u << 5));
                    }
                    else
                    {
                        if (o.isReg) a.XmmQ(false, 1, off(&xmm[o.reg & 15]));
                        else a.I(0x3DC00000u | (4u << 5) | 1u);

                        if (logic)
                        {
                            a.XmmQ(false, 0, off(&xmm[reg]));
                            uint32_t vop = (op2 == 0x57 || op2 == 0xEF) ? 0x6E201C00u : ((op2 == 0x54 || op2 == 0xDB) ? 0x4E201C00u : 0x4EA01C00u);
                            a.I(vop | (1u << 16) | (0u << 5) | 0u);            // eor/and/orr v0.16b, v0.16b, v1.16b
                            a.XmmQ(true, 0, off(&xmm[reg]));
                        }
                        else
                        {
                            a.XmmQ(true, 1, off(&xmm[reg]));
                        }
                    }

                    native = true;
                }
            }
            else if (sseMovd)
            {
                // MOVD/MOVQ: 7E — r/m = младшие 32/64 бита XMM; 6E — XMM = r/m с нулями выше
                modrm(2);
                int bits = W ? 64 : 32;

                a.Field(0, 9, off(&cr0));
                a.Ubfx(9, 9, 2, 2);
                fail.push_back(a.Cbnz(9));

                if (op2 == 0x7E)
                {
                    if (!o.isReg) { address(k + len); a.Host64(true, bits / 8, fail); }
                    a.XmmInt(false, 0, bits, off(&xmm[reg]));
                    storeE(bits);
                }
                else
                {
                    loadE(bits, false, k + len);
                    if (bits == 32) a.Mov(0, 0);
                    a.XmmInt(true, 0, 64, off(&xmm[reg]));
                    a.XmmInt(true, 31, 64, off(&xmm[reg]) + 8);
                }

                native = true;
            }
            else if (op == 0x0F)
            {

                if (op2 >= 0x80 && op2 <= 0x8F)
                {
                    uint64_t next = rip + k + 6;
                    uint64_t target = next + (uint64_t)(int64_t)imm32(p + 2);

                    len = 6;
                    int arm = prevNzcv >= 0 ? NzcvCond(prevNzcv, op2 & 15) : -1;

                    // суперблок (как у короткого Jcc)
                    if (superJcc < SuperMax() && (next >> 12) == (rip >> 12) && !crossOnly)
                    {
                        size_t skip;

                        superJcc++;

                        if (arm >= 0) skip = a.BCond(static_cast<decltype(EQ)>(arm ^ 1));
                        else { a.Condition(op2 & 15); skip = (op2 & 1) ? a.Cbnz(6) : a.Cbz(6); }

                        exitTo(target, n + 1);
                        a.Patch(skip);
                        native = true;
                    }
                    else
                    {
                        size_t taken;

                        if (arm >= 0) taken = a.BCond(static_cast<decltype(EQ)>(arm));
                        else { a.Condition(op2 & 15); taken = (op2 & 1) ? a.Cbz(6) : a.Cbnz(6); }
                        exitTo(next, n + 1);
                        a.Patch(taken);
                        exitTo(target, n + 1);
                        native = true;
                        endsBlock = true;
                    }
                }
                else if (op2 == 0xB6 || op2 == 0xB7 || op2 == 0xBE || op2 == 0xBF)
                {
                    modrm(2);
                    int bits = (op2 & 1) ? 16 : 8;

                    if (o.isReg) a.LoadG(0, o.reg, bits, rex != 0);
                    else { address(k + len); a.Host64(false, bits / 8, fail); a.LoadHostN(0, bits); }

                    if (op2 == 0xBE) { if (W) a.I(0x93401C00u); else a.Sxtb(0, 0); }       // sxtb x0, w0 / w0
                    if (op2 == 0xBF) { if (W) a.I(0x93403C00u); else a.Sxth(0, 0); }       // sxth x0, w0 / w0

                    a.StoreG(reg, 0, os, true);
                    native = true;
                }
                else if (op2 == 0xC3)
                {
                    // MOVNTI m32/m64, r — обычная запись (подсказка «мимо кэша» нам не нужна). Ядро Windows x64 обнуляет
                    // и копирует ею страницы: DIMOBOX_JITSTAT на телефоне — 405 млн команд за запуск через интерпретатор.
                    // Регистровая форма и префикс 66 — #UD, их оставляем интерпретатору
                    modrm(2);

                    if (!o.isReg && os != 16)
                    {
                        int bits = W ? 64 : 32;
                        a.LoadG(1, reg, bits, rex != 0);
                        address(k + len);
                        a.Host64(true, bits / 8, fail, !noFold);
                        if (noFold) a.StoreHostN(1, bits); else a.StoreHostR(1, bits);
                        native = true;
                    }
                }
                else if (op2 == 0xAF)
                {
                    modrm(2);
                    loadE(os, false, k + len);
                    a.MovXR(1, 0);
                    a.LoadG(0, reg, os, true);
                    if (os == 64) { a.MulX(9, 0, 1); a.SmulhX(10, 0, 1); a.AsrX(11, 9, 63); a.MovXR(0, 9); a.SubsX(31, 10, 11); }
                    else { a.Smull(0, 0, 1); a.Sxtw(9, 0); a.CmpX(0, 9); }
                    a.Cset(5, NE); a.Orr(5, 5, 5, 11);
                    if (os == 32) a.Mov(0, 0);
                    a.MergeFlags(0x801);     // как интерпретатор: только CF и OF
                    a.StoreG(reg, 0, os, true);
                    native = true;
                }
                else if (op2 >= 0x90 && op2 <= 0x9F)
                {
                    modrm(2);
                    a.Condition(op2 & 15);
                    if (op2 & 1) { a.MovW(9, 1); a.Eor(6, 6, 9); }

                    if (o.isReg) a.StoreG(o.reg, 6, 8, rex != 0);
                    else { address(k + len); a.Host64(true, 1, fail); a.StoreHostN(6, 8); }

                    native = true;
                }
                else if (op2 == 0xB1 || op2 == 0xC1)
                {
                    // CMPXCHG r/m, r: флаги как CMP RAX, r/m; равно — r/m = r, иначе RAX = r/m.
                    // XADD r/m, r: r = r/m, r/m = сумма (флаги сложения)
                    modrm(2);
                    int bits = os;
                    bool x = bits == 64;
                    loadE(bits, true, k + len);
                    a.MovXR(3, 0);

                    if (op2 == 0xC1)
                    {
                        a.LoadG(1, reg, bits, true);
                        alu(0, bits);
                        a.StoreG(reg, 3, bits, true);
                        storeE(bits);
                    }
                    else
                    {
                        a.LoadG(0, EAX, bits, true);
                        a.MovXR(1, 3);
                        alu(7, bits);
                        a.I((x ? 0xB5000000u : 0x35000000u) | 0u);           // cbnz: не равно
                        size_t ne = a.Pos() - 1;
                        a.LoadG(0, reg, bits, true);
                        storeE(bits);
                        size_t over = a.B();
                        a.Patch(ne);
                        a.StoreG(EAX, 3, bits, true);
                        a.Patch(over);
                    }

                    native = true;
                }
                else if (op2 == 0xBC)
                {
                    // BSF: источник 0 — только ZF = 1 (приёмник прежний); иначе ZF = 0, приёмник = номер младшего бита
                    modrm(2);
                    int bits = os;
                    bool x = bits == 64;
                    loadE(bits, false, k + len);
                    a.I((x ? 0xB4000000u : 0x34000000u) | 0u);               // cbz
                    size_t zero = a.Pos() - 1;
                    a.I((x ? 0xDAC00000u : 0x5AC00000u) | (0u << 5) | 9u);    // rbit
                    a.I((x ? 0xDAC01000u : 0x5AC01000u) | (9u << 5) | 9u);    // clz
                    a.StoreG(reg, 9, bits, true);
                    a.MovW(5, 0);
                    size_t over = a.B();
                    a.Patch(zero);
                    a.MovW(5, 0x40);
                    a.Patch(over);
                    a.MergeFlags(0x40);
                    native = true;
                }
                else if (op2 == 0xBD && os != 16 && !(Off9() & 4))
                {
                    // BSR: источник 0 — только ZF = 1 (приёмник прежний); иначе ZF = 0, приёмник = номер старшего бита
                    modrm(2);
                    int bits = os;
                    bool x = bits == 64;
                    loadE(bits, false, k + len);
                    a.I((x ? 0xB4000000u : 0x34000000u) | 0u);               // cbz
                    size_t zero = a.Pos() - 1;
                    a.I((x ? 0xDAC01000u : 0x5AC01000u) | (0u << 5) | 9u);    // clz
                    a.MovW(10, (uint32_t)(bits - 1));
                    a.I((x ? 0xCB090149u : 0x4B090149u));                     // sub x9, x10, x9
                    a.StoreG(reg, 9, bits, true);
                    a.MovW(5, 0);
                    size_t over = a.B();
                    a.Patch(zero);
                    a.MovW(5, 0x40);
                    a.Patch(over);
                    a.MergeFlags(0x40);
                    native = true;
                }
                else if (op2 == 0x20 && (p[2] >> 6) == 3 && ((p[2] >> 3) & 7) == 0 && (rex & 4) && !(Off9() & 8))
                {
                    // MOV r64, CR8 (IRQL Windows: KeGetCurrentIrql, KeRaiseIrql): TPR APIC >> 4; в кольце 3 — #GP интерпретатором
                    len = 3;
                    a.I(0xF24102BFu);                                         // tst x21, #1 << 63 (кольцо 3)
                    fail.push_back(a.BCond(NE));
                    a.Field(0, 0, off(lapic->TprPtr()));
                    a.Ubfx(0, 0, 4, 4);
                    a.StoreG((p[2] & 7) | ((rex & 1) ? 8 : 0), 0, 64, true);
                    native = true;
                }
                else if (op2 == 0x20 && (p[2] >> 6) == 3 && !(rex & 4) && !NoReadCr())
                {
                    const uint32_t* lo = nullptr;
                    const uint32_t* hi = nullptr;

                    switch ((p[2] >> 3) & 7)
                    {
                    case 0: lo = &cr0; break;
                    case 2: lo = &cr2; hi = &cr2High; break;
                    case 3: lo = &cr3; hi = &cr3High; break;
                    case 4: lo = &cr4; break;
                    }

                    if (lo)
                    {
                        len = 3;
                        // Любое кольцо кроме нулевого должно получить #GP от интерпретатора.
                        a.Field(0, 9, a.cplOff);
                        fail.push_back(a.Cbnz(9));
                        a.Field(0, 0, off(lo));

                        if (hi)
                        {
                            a.Field(0, 9, off(hi));
                            a.OrrX(0, 0, 9, 32);
                        }

                        a.StoreG((p[2] & 7) | ((rex & 1) ? 8 : 0), 0, 64, true);
                        native = true;
                    }
                }
                else if (op2 == 0x22 && (p[2] >> 6) == 3 && ((p[2] >> 3) & 7) == 0 && (rex & 4) && !(Off9() & 8))
                {
                    // MOV CR8, r64 (KeRaiseIrql/KeLowerIrql — самая частая системная команда ядра):
                    // TPR = (v & 15) << 4; понижение при запросе в IRR — jitStop (проверка в хелпере)
                    len = 3;
                    a.I(0xF24102BFu);                                         // tst x21, #1 << 63 (кольцо 3)
                    fail.push_back(a.BCond(NE));
                    a.LoadG(0, (p[2] & 7) | ((rex & 1) ? 8 : 0), 64, true);
                    a.MovW(9, 15);
                    a.And(0, 0, 9);
                    a.Orr(0, 31, 0, 4);                                       // w0 = (v & 15) << 4
                    a.Field(0, 10, off(lapic->TprPtr()));                    // старый TPR
                    a.Field(1, 0, off(lapic->TprPtr()));
                    // pending APIC пересчитывает помощник: при понижении всегда, при повышении — только если
                    // прерывание было доступно (повышение могло его закрыть); иначе флаг не меняется
                    a.Subs(31, 10, 0);
                    size_t lowered = a.BCond(HI);                             // old > now
                    a.Field(2, 9, off(lapic->PendingPtr()));
                    size_t idle = a.Cbz(9);
                    a.Patch(lowered);
                    a.Call((const void*)&PcCpu::JitCr8Lowered);
                    // прерывание стало доступно — выйти сразу за этой командой: x86 берёт его до следующей.
                    // Иначе блок идёт дальше, а в нём часто следующий MOV CR8 снова поднимает IRQL (цикл ожидания ядра
                    // Win7 x64 «опустить IRQL, чтобы пришёл APC, поднять обратно»), и запрос не придёт никогда:
                    // вечный цикл на одном процессоре (SMP: APC шлёт другой процессор) — зависание установки и входа
                    a.Field(2, 10, a.stopOff);
                    size_t calm = a.Cbz(10);
                    a.ExitAt(ip + k + len, n + 1);
                    a.Patch(calm);
                    a.Patch(idle);
                    native = true;
                }
                else if (op2 == 0x31 && m.config.tscEnabled && !p66 && !(Off10() & 4))
                {
                    // RDTSC: монотонный виртуальный TSC (EDX:EAX), как интерпретатор
                    len = 2;
                    a.Call((const void*)&PcCpu::JitReadTsc);                  // X0 = TSC
                    a.LsrX(9, 0, 32);
                    a.Mov(0, 0);                                              // W0: старшая половина X0 обнулена
                    a.StoreG(EAX, 0, 32, true);
                    a.StoreG(EDX, 9, 32, true);
                    native = true;
                }
                else if (op2 == 0x01 && p[2] == 0xF8 && !p66 && !(Off10() & 8))
                {
                    // SWAPGS (вход/выход SYSCALL): GS base <-> kernel GS base; только кольцо 0
                    len = 3;
                    a.I(0xF24102BFu);                                         // tst x21, #1 << 63 (кольцо 3)
                    fail.push_back(a.BCond(NE));
                    a.Field(6, 9, off(&gsBase));
                    a.Field(6, 10, off(&kernelGsBase));
                    a.Field(7, 9, off(&kernelGsBase));
                    a.Field(7, 10, off(&gsBase));
                    native = true;
                }
                else if (op2 == 0xAE && (p[2] >> 6) != 3 && (((p[2] >> 3) & 7) == 2 || ((p[2] >> 3) & 7) == 3) && !(Off10() & 16))
                {
                    // LDMXCSR / STMXCSR: 32 бита в/из mxcsr (окружение SSE у каждой смены контекста FPU)
                    modrm(2);
                    int sub = (p[2] >> 3) & 7;
                    address(k + len);
                    a.Host64(sub == 3, 4, fail);

                    if (sub == 3) { a.Field(0, 9, off(&mxcsr)); a.StoreHostN(9, 32); }
                    else { a.LoadHostN(9, 32); a.Field(1, 9, off(&mxcsr)); }

                    native = true;
                }
                else if (op2 == 0xAE && (p[2] >> 6) != 3 && ((p[2] >> 3) & 7) == 7 && !(Off10() & 32))
                {
                    modrm(2);           // CLFLUSH: одно ядро, кэши хоста не трогаем — пустая команда
                    native = true;
                }
                else if (op2 == 0xC7 && (rex & 8) && (p[2] >> 6) != 3 && ((p[2] >> 3) & 7) == 1 && !(Off10() & 64))
                {
                    // CMPXCHG16B: RDX:RAX с [m128] (lock-free списки ядра); не равно — RDX:RAX = [m128], ZF=0
                    modrm(2);
                    address(k + len);
                    a.I(0x72000C5Fu);                                         // tst w2, #15: не выровнено — #GP интерпретатором
                    fail.push_back(a.BCond(NE));
                    a.Host64(true, 16, fail);
                    a.I(0xA9400480u);                                         // ldp x0, x1, [x4]
                    a.LoadG(9, EAX, 64, true);
                    a.LoadG(10, EDX, 64, true);
                    a.SubsX(31, 0, 9);
                    size_t ne1 = a.BCond(NE);
                    a.SubsX(31, 1, 10);
                    size_t ne2 = a.BCond(NE);
                    a.LoadG(9, EBX, 64, true);
                    a.LoadG(10, ECX, 64, true);
                    a.I(0xA9002889u);                                         // stp x9, x10, [x4]
                    a.MovW(5, 0x40);                                          // ZF = 1
                    size_t done = a.B();
                    a.Patch(ne1);
                    a.Patch(ne2);
                    a.StoreG(EAX, 0, 64, true);
                    a.StoreG(EDX, 1, 64, true);
                    a.MovW(5, 0);                                             // ZF = 0
                    a.Patch(done);
                    a.MergeFlags(0x40);
                    native = true;
                }
                else if (op2 == 0xBA && ((p[2] >> 3) & 7) >= 4)
                {
                    // BT/BTS/BTR/BTC r/m, imm8: номер бита по модулю размера, адрес не меняется; меняется только CF
                    modrm(2);
                    int sub = reg & 7;
                    int bits = os;
                    uint32_t bit = p[len] & (uint32_t)(bits - 1);
                    len += 1;
                    loadE(bits, sub != 4, k + len);
                    a.UbfxX(5, 0, (int)bit, 1);
                    a.MergeFlags(0x001);

                    if (sub != 4)
                    {
                        a.MovX(9, 1ull << bit);

                        if (sub == 5) a.OrrX(0, 0, 9);
                        else if (sub == 6) a.Reg3(0x8A200000u, 0, 0, 9);         // bic x0, x0, x9
                        else a.EorX(0, 0, 9);

                        storeE(bits);
                    }

                    native = true;
                }
                else if (op2 == 0xA3 || op2 == 0xAB || op2 == 0xB3 || op2 == 0xBB)
                {
                    // BT/BTS/BTR/BTC r/m, r: меняется только CF (как интерпретатор). Для памяти номер бита
                    // знаковый и может быть за пределами слова: адрес сдвигается на floor(bit / size) слов
                    modrm(2);
                    int kind = op2 == 0xA3 ? 0 : (op2 == 0xAB ? 1 : (op2 == 0xB3 ? 2 : 3));
                    int bits = os;

                    if (o.isReg)
                    {
                        a.LoadG(0, o.reg, bits, true);
                        a.LoadG(1, reg, bits, true);
                        a.MovW(9, (uint32_t)(bits - 1));
                        a.And(1, 1, 9);                                     // номер бита по модулю размера
                    }
                    else
                    {
                        a.LoadG(1, reg, bits, true);

                        if (bits == 32) a.Sxtw(1, 1);                       // индекс знаковый
                        else if (bits == 16) a.Sxth(1, 1);

                        a.AsrX(10, 1, bits == 64 ? 6 : (bits == 32 ? 5 : 4));       // слов сдвинуть (floor)
                        address(k + len);
                        a.AddX3(2, 2, 10, bits == 64 ? 3 : (bits == 32 ? 2 : 1));
                        a.MovW(9, (uint32_t)(bits - 1));
                        a.And(1, 1, 9);
                        a.Host64(kind != 0, bits / 8, fail);
                        a.LoadHostN(0, bits);
                    }

                    a.I(0x9AC02400u | (1u << 16) | (0u << 5) | 5u);           // lsrv x5, x0, x1
                    a.MovW(9, 1);
                    a.And(5, 5, 9);
                    a.MergeFlags(0x001);

                    if (kind != 0)
                    {
                        a.MovX(9, 1);
                        a.I(0x9AC02000u | (1u << 16) | (9u << 5) | 9u);       // lslv x9, x9, x1

                        if (kind == 1) a.OrrX(0, 0, 9);
                        else if (kind == 2) a.Reg3(0x8A200000u, 0, 0, 9);     // bic x0, x0, x9
                        else a.EorX(0, 0, 9);

                        if (o.isReg) a.StoreG(o.reg, 0, bits, true);
                        else a.StoreHostN(0, bits);
                    }

                    native = true;
                }
                else if (op2 >= 0x40 && op2 <= 0x4F)
                {
                    // CMOVcc: при ложном условии 32-битная форма всё равно обнуляет старшую половину приёмника
                    modrm(2);
                    loadE(os, false, k + len);
                    a.Condition(op2 & 15);
                    size_t skip = (op2 & 1) ? a.Cbnz(6) : a.Cbz(6);
                    a.StoreG(reg, 0, os, true);
                    size_t over = a.B();
                    a.Patch(skip);
                    if (os == 32) { a.LoadG(0, reg, 32, true); a.StoreG(reg, 0, 32, true); }
                    a.Patch(over);
                    native = true;
                }
            }
        }

        if (!native)
        {
            a.Rewind(mark);
            fail.clear();
            retry.clear();
            nzcvKind = -1;

            // отладка (DIMOBOX_JITSTAT): первые непереведённые CMPXCHG/BT/XADD — байты
            if (StepStatOn())
            {
                static uint8_t seen[512] = {};
                int key = op == 0x0F ? 256 + op2 : op;
                if (seen[key]++ < 2) { std::printf("nonnative:"); for (int q = 0; q < 10; q++) std::printf(" %02X", start[q]); std::printf(" bad=%d\n", bad ? 1 : 0); }
            }

            bool ends = false;
            uint32_t length = X64Length(start, ends);

            // неизвестная длина или выход за страницу: блок кончается перед этой инструкцией (её выполнит интерпретатор);
            // команда на стыке, переведённая из crossBytes (crossOnly), — дальше, интерпретатором прямо из блока
            if (length == 0 || (pos + length > 0x1000 && !crossOnly))
            {
                if (count == 0)
                {
                    return nullptr;
                }

                a.ExitAt(ip, n);
                ended = true;
                break;
            }

            // интерпретатор прямо из блока (как в 32-битном JIT): без выхода в диспетчер
            if (a.failThunk && !ends)
            {
                a.FailCall(ip, length, n);
                count++;
                pos += length;
                continue;
            }

            a.MovW(9, ip);
            a.Field(1, 9, a.eipOff);
            a.Call(step);
            stepResult(ip, n);

            if (ends)
            {
                // смена режима, сегментов, прерываний, переход: дальше — диспетчер с новым RIP
                a.Exit(n + 1);
                ended = true;
                count++;
                break;
            }

            // инструкция могла уйти не туда (или выставить jitStop) — тогда выход
            a.Field(0, 10, a.eipOff);
            a.MovW(9, ip + length);
            a.Subs(31, 10, 9);
            size_t moved = a.BCond(NE);
            a.Field(0, 10, a.ripHighOff);
            a.MovW(9, (uint32_t)(high >> 32));
            a.Subs(31, 10, 9);
            size_t far = a.BCond(NE);
            a.Field(2, 10, a.stopOff);
            size_t fine = a.Cbz(10);
            a.Patch(moved);
            a.Patch(far);
            a.Exit(n + 1);
            a.Patch(fine);

            count++;
            pos += length;
            continue;
        }

        uint32_t total = k + len;

        if ((!fail.empty() || !retry.empty()) && a.failThunk && !endsBlock && !noDefer)
        {
            // NZCV для слитого перехода восстановит отложенный путь перед возвратом — здесь он остаётся как есть
            deferred.push_back({ std::move(fail), std::move(retry), ip, total, n, nzcvKind, a.Pos() });
        }
        else if (!fail.empty() || !retry.empty())
        {
            int keepKind = endsBlock ? -1 : nzcvKind;
            nzcvKind = -1;

            size_t over = endsBlock ? 0 : a.B();

            // retry-стабы промахов кэша страниц: blr в общий стаб, за ним параметры и адрес стаба;
            // смещение fail-пути (биты 32..55) заплатим ниже, когда он будет выдан
            struct StubFix { size_t bcond, stub, params; };
            JVec<StubFix> stubFix;

            for (const A64X::RetrySite& s : retry)
            {
                // bl на общий стаб (через переходник блока; рядом с ним — прямо), x30 -> параметры: 3 слова вместо 6
                size_t stub = a.Pos();
                a.retrySites.push_back(stub);
                a.I(0x94000000u);                                   // bl retry
                size_t params = a.Pos();
                int32_t resumeRel = (int32_t)(s.resume - params) * 4;
                a.Quad((uint32_t)resumeRel | (((uint64_t)(((s.bytes - 1) << 1) | s.write | (s.fold << 7))) << 56));
                stubFix.push_back({ s.bcond, stub, params });
            }

            for (size_t f : fail)
            {
                a.Patch(f);
            }

            for (const StubFix& sf : stubFix)
            {
                a.PatchTo(sf.bcond, sf.stub);
                int32_t failRel = (int32_t)(a.Pos() - sf.params) * 4;   // fail-путь — сразу за стабами
                a.w[sf.params + 1] |= ((uint32_t)failRel & 0x00FFFFFFu);
            }

            // статистика: команда пришла сюда из запасного пути (промах кэша памяти и т. п.)
            if (StepStatOn())
            {
                a.MovW(9, 1);
                a.Field(3, 9, off(&jitFromFail));
            }

            if (a.failThunk && !endsBlock)
            {
                a.FailCall(ip, total, n);
            }
            else
            {
                a.MovW(9, ip);
                a.Field(1, 9, a.eipOff);
                a.Call(step);
                stepResult(ip, n);
            }

            if (endsBlock)
            {
                a.Exit(n + 1);
            }
            else if (a.failThunk)
            {
                // NZCV для слитого условного перехода — из EFLAGS (команду выполнил интерпретатор)
                if (keepKind >= 0)
                {
                    int f = 29;
                    a.Ubfx(9, f, 7, 1); a.Orr(10, 31, 9, 31);
                    a.Ubfx(9, f, 6, 1); a.Orr(10, 10, 9, 30);
                    a.Ubfx(9, f, 0, 1);
                    if (keepKind == 1) { a.MovW(11, 1); a.Eor(9, 9, 11); }
                    a.Orr(10, 10, 9, 29);
                    a.Ubfx(9, f, 11, 1); a.Orr(10, 10, 9, 28);
                    a.I(0xD51B4200u | 10u);                     // msr nzcv, x10
                    nzcvKind = keepKind;
                }

                a.Patch(over);
            }
            else
            {
                a.Field(2, 10, a.stopOff);
                size_t fine = a.Cbz(10);
                a.ExitAt(ip + total, n + 1);
                a.Patch(fine);

                // команду выполнил интерпретатор: NZCV для следующего условного перехода — из EFLAGS
                // (N = SF, Z = ZF, C = CF или !CF у вычитания, V = OF)
                if (keepKind >= 0)
                {
                    int f = 29;
                    if (!a.FlagsInReg()) { a.Field(0, 7, a.eflagsOff); f = 7; }
                    a.Ubfx(9, f, 7, 1); a.Orr(10, 31, 9, 31);
                    a.Ubfx(9, f, 6, 1); a.Orr(10, 10, 9, 30);
                    a.Ubfx(9, f, 0, 1);
                    if (keepKind == 1) { a.MovW(11, 1); a.Eor(9, 9, 11); }
                    a.Orr(10, 10, 9, 29);
                    a.Ubfx(9, f, 11, 1); a.Orr(10, 10, 9, 28);
                    a.I(0xD51B4200u | 10u);                     // msr nzcv, x10
                    nzcvKind = keepKind;
                }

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
        exitTo(high | (startEip + (pos - (lin & 0xFFF))), count);
    }

    // отсюда — холодная часть блока
    static const bool noSplit = []() { char* v = nullptr; size_t len = 0; _dupenv_s(&v, &len, "DIMOBOX_NOSPLIT"); bool r = v != nullptr; free(v); return r; }();
    a.coldStart = a.Pos();
    const size_t sizeMain = a.Pos();

    // отложенные запасные пути: стабы, интерпретатор (FailCall), NZCV для слитого перехода, назад в основной путь
    for (const DeferredFail& d : deferred)
    {
        struct StubFix { size_t bcond, stub, params; };
        JVec<StubFix> stubFix;

        for (const A64X::RetrySite& s : d.retry)
        {
            // bl на общий стаб, x30 -> параметры (3 слова вместо 6)
            size_t stub = a.Pos();
            a.retrySites.push_back(stub);
            a.I(0x94000000u);                                   // bl retry
            size_t params = a.Pos();
            int32_t resumeRel = (int32_t)(s.resume - params) * 4;
            a.relFix.push_back({ params, params });
            a.Quad((uint32_t)resumeRel | (((uint64_t)(((s.bytes - 1) << 1) | s.write | (s.fold << 7))) << 56));
            stubFix.push_back({ s.bcond, stub, params });
        }

        for (size_t f : d.fail)
        {
            a.Patch(f);
        }

        for (const StubFix& sf : stubFix)
        {
            a.PatchTo(sf.bcond, sf.stub);
            int32_t failRel = (int32_t)(a.Pos() - sf.params) * 4;
            a.w[sf.params + 1] |= ((uint32_t)failRel & 0x00FFFFFFu);
        }

        if (StepStatOn())
        {
            a.MovW(9, 1);
            a.Field(3, 9, off(&jitFromFail));
        }

        a.FailCall(d.ip, d.total, d.n);

        if (d.crossExit)
        {
            a.MovW(9, d.ip + d.total);
            a.Field(1, 9, a.eipOff);
            a.LookupExit(1, true, SigLong);
            continue;
        }

        if (d.keepKind >= 0)
        {
            int f = 29;
            a.Ubfx(9, f, 7, 1); a.Orr(10, 31, 9, 31);
            a.Ubfx(9, f, 6, 1); a.Orr(10, 10, 9, 30);
            a.Ubfx(9, f, 0, 1);
            if (d.keepKind == 1) { a.MovW(11, 1); a.Eor(9, 9, 11); }
            a.Orr(10, 10, 9, 29);
            a.Ubfx(9, f, 11, 1); a.Orr(10, 10, 9, 28);
            a.I(0xD51B4200u | 10u);                     // msr nzcv, x10
        }

        a.BTo(d.cont);
    }

    const size_t sizeDeferred = a.Pos();
    a.EmitChainTails();
    const size_t sizeChain = a.Pos();
    a.EmitSiteTails();
    const size_t sizeSite = a.Pos();
    a.FinishVeneers();

    // отладка: DIMOBOX_SIZESTAT=1 — из чего состоит код блоков (слова: основной путь, запасные пути, хвосты сцепки,
    // хвосты выходов на другую страницу, переходники)
    {
        static const bool sizeStat = getenv("DIMOBOX_SIZESTAT") != nullptr;

        if (sizeStat)
        {
            static uint64_t sum[6] = {}, blocks = 0, instrs = 0;
            sum[0] += sizeMain;
            sum[1] += sizeDeferred - sizeMain;
            sum[2] += sizeChain - sizeDeferred;
            sum[3] += sizeSite - sizeChain;
            sum[4] += a.Pos() - sizeSite;
            instrs += count;

            if (++blocks % 50000 == 0)
            {
                std::printf("sizestat %llu blocks %.1f instr/block, bytes/instr: main %.1f deferred %.1f chain %.1f site %.1f veneer %.1f\n",
                    (unsigned long long)blocks, (double)instrs / blocks, sum[0] * 4.0 / instrs, sum[1] * 4.0 / instrs, sum[2] * 4.0 / instrs,
                    sum[3] * 4.0 / instrs, sum[4] * 4.0 / instrs);
            }
        }
    }

    size_t bytes = a.w.size() * 4;
    jitCodeBytes += bytes;
    jitCodeInstrs += count;

    // разметка: литералы не команды; холодную часть можно отделить, если все переходы через границу достанут
    const size_t words = a.w.size();
    JVec<uint8_t> isData(words, 0);

    for (size_t d : a.dataWords)
    {
        if (d + 1 < words)
        {
            isData[d] = 1;
            isData[d + 1] = 1;
        }
    }

    size_t coldStart = a.coldStart;
    bool split = !noSplit && coldStart > 0 && coldStart < words && bytes < (900u << 10);

    // переходы с относительным адресом — один разбор всех слов (раньше два прохода по всему блоку, ~половина
    // времени перевода)
    struct RelWord { uint32_t i; int32_t rel; int32_t kind; };
    JVec<RelWord> rels;
    rels.reserve(words / 3 + 8);

    for (size_t i = 0; i < words; i++)
    {
        int32_t rel = 0;
        int kind = isData[i] ? 0 : A64X::DecodeRel(a.w[i], rel);

        if (kind != 0)
        {
            rels.push_back({ (uint32_t)i, rel, kind });
        }
    }

    for (size_t r = 0; split && r < rels.size(); r++)
    {
        const size_t i = rels[r].i;
        const int32_t rel = rels[r].rel;
        const int kind = rels[r].kind;

        int64_t t = (int64_t)i + rel;

        if (kind < 0 || (kind == 3 && t >= 0 && t < (int64_t)words && ((size_t)t < coldStart) != (i < coldStart)))
        {
            split = false;
            jitSplitRefused++;
            if (StepStatOn() && jitSplitRefused < 20) std::printf("split refused: word %zu of %zu cold %zu: %08X kind %d rel %d\n", i, words, coldStart, a.w[i], kind, rel);
        }
    }

    if (!split)
    {
        coldStart = words;
    }

    const size_t hotBytes = coldStart * 4, coldBytes = bytes - hotBytes;
    uint8_t* entry = nullptr;
    uint8_t* coldAt = nullptr;

    if (!jit->Place(hotBytes, coldBytes, coldStart * 4, entry, coldAt))
    {
        JitFlush();

        if (bytes > jit->size || !jit->Place(hotBytes, coldBytes, coldStart * 4, entry, coldAt))
        {
            return nullptr;
        }
    }

    jitHotBytes += hotBytes;

    auto addrOf = [&](size_t i) -> uint8_t* { return i < coldStart ? entry + i * 4 : coldAt + (i - coldStart) * 4; };

    static const bool noDirectThunk = []() { char* v = nullptr; size_t len = 0; _dupenv_s(&v, &len, "DIMOBOX_NODIRECTCHAIN"); bool r = v != nullptr; free(v); return r; }();

    // переходы через границу частей; переход на переходник к общей подпрограмме — сразу на неё (без лишнего прыжка в холодную часть)
    for (const RelWord& rw : rels)
    {
        const size_t i = rw.i;
        const int32_t rel = rw.rel;
        const int kind = rw.kind;

        if (kind <= 0)
        {
            continue;
        }

        int64_t t = (int64_t)i + rel;

        if (t < 0 || t >= (int64_t)words)
        {
            continue;
        }

        if (kind == 1 && !noDirectThunk)
        {
            const void* thunk = nullptr;

            for (const auto& v : a.veneers)
            {
                if (v.first == (size_t)t)
                {
                    thunk = v.second;
                    break;
                }
            }

            int64_t far = thunk ? (int64_t)((uintptr_t)thunk - (uintptr_t)addrOf(i)) : 0;

            if (thunk && far > -(1ll << 27) && far < (1ll << 27))
            {
                A64X::EncodeRel(a.w[i], 1, far / 4);
                continue;
            }
        }

        if (((size_t)t < coldStart) != (i < coldStart))
        {
            int64_t delta = ((int64_t)((uintptr_t)addrOf((size_t)t) - (uintptr_t)addrOf(i))) / 4;

            if (!A64X::EncodeRel(a.w[i], kind, delta))
            {
                std::printf("jit: split reloc out of range kind %d\n", kind);
                std::abort();
            }
        }
    }

    // островки: b/bl на общую подпрограмму — в ближайшую копию (основная — перед буфером, для первых 32 МБ)
    for (const auto& fs : a.farSites)
    {
        uint8_t* site = addrOf(fs.first);
        const size_t stride = jit->islandStride;
        size_t k = (size_t)((site - jit->code) + (ptrdiff_t)(stride / 2)) / stride;

        while (k > 0 && k * stride + jit->islandBytes > jit->size) k--;

        const uint8_t* base = jit->code + k * stride;
        const uint8_t* target = base + ((const uint8_t*)fs.second - thunks64Base);
        int64_t rel = ((intptr_t)target - (intptr_t)site) / 4;

        if (!A64X::EncodeRel(a.w[fs.first], 1, rel))
        {
            std::printf("jit: island out of range\n");
            std::abort();
        }
    }

    // литералы со смещением: стаб (холодный) -> продолжение (горячее)
    for (const auto& f : a.relFix)
    {
        int32_t rel = (int32_t)a.w[f.first];
        size_t target = (size_t)((int64_t)f.second + rel / 4);
        a.w[f.first] = (uint32_t)(int32_t)((intptr_t)addrOf(target) - (intptr_t)addrOf(f.second));
    }

    std::memcpy(entry, a.w.data(), hotBytes);

    if (coldBytes)
    {
        std::memcpy(coldAt, a.w.data() + coldStart, coldBytes);
    }

    for (const auto& s : a.slots)
    {
        uint64_t exitAddress = (uint64_t)(uintptr_t)addrOf(s.second);

        std::memcpy(addrOf(s.first), &exitAddress, 8);
    }

    // компактные хвосты сцепки: ячейка сначала ведёт в общую подпрограмму выхода
    for (const auto& s : a.slotsAbs)
    {
        uint64_t exitAddress = (uint64_t)(uintptr_t)s.second;

        std::memcpy(addrOf(s.first), &exitAddress, 8);
    }

    // сцепление правит горячий b (PcJit.cpp: JitRun)
    for (const auto& c : a.chainBack)
    {
        uint64_t site = (uint64_t)(uintptr_t)addrOf(c.second);

        std::memcpy(addrOf(c.first) + 8, &site, 8);
    }

    // переходники к общим подпрограммам: ldr x16, литерал -> b подпрограмма (литерал в строке кода — промах L1D)
    {
        static const bool noDirect = []() { char* v = nullptr; size_t len = 0; _dupenv_s(&v, &len, "DIMOBOX_NODIRECTCHAIN"); bool r = v != nullptr; free(v); return r; }();

        for (const auto& v : a.veneers)
        {
            uint8_t* at = addrOf(v.first);
            int64_t rel = (int64_t)((uintptr_t)v.second - (uintptr_t)at);

            if (!noDirect && rel > -(1ll << 27) && rel < (1ll << 27))
            {
                uint32_t b = 0x14000000u | ((uint32_t)(rel >> 2) & 0x03FFFFFFu);
                std::memcpy(at, &b, 4);
            }
        }
    }

    JitSyncCode(entry, hotBytes, coldAt, coldBytes);

    return entry;
}
