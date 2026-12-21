#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <chrono>
#include <windows.h>
#if defined(__ANDROID__)
#include <unistd.h>
#include <sys/wait.h>
#endif
#if defined(__ANDROID__) || defined(__linux__)
#include <sys/mman.h>
#endif
#include <atomic>

#include "PcCpu.h"
#include "PcJitMemoryRun.h"
#include "PcMachine.h"

#include <algorithm>
#include <array>
#include <map>
#include <cstdio>
#include <cstring>
#include <unordered_map>
#include <mutex>
#include <vector>

#if defined(__linux__) || defined(__ANDROID__)
#include <sys/auxv.h>
#endif


// ============================================================
// JIT: блоки кода гостя -> машинный код x64
// ============================================================
//
// Работает в реальном режиме, V86, 16- и 32-битном защищённом режиме (не в 64-битном): размеры операнда
// и адреса 16/32 (с префиксами 66h/67h), любые сегменты. Блок — подряд идущие инструкции одной страницы
// до перехода. Арифметику выполняет процессор хоста — флаги x86 и x64 совпадают и переносятся в EFLAGS.
//
// Память: в машинном коде — проверка сегмента (предел, права, база берутся во время выполнения) и поиск
// в кэше страниц хоста (readPages/writePages). Любое расхождение — промах кэша, выход за предел, нулевой
// сегмент — и эту инструкцию целиком выполняет интерпретатор (он же выдаёт точное исключение): до всех
// проверок инструкция ничего не меняет. Безопасные, но непереводимые инструкции (строковые, FPU, SSE,
// умножение...) тоже выполняет интерпретатор прямо из блока. Запись в страницу с кодом сбрасывает её блоки.

namespace
{
    // Один бит на байт кода. Помечаем целые слова сразу: при холодной
    // загрузке ОС компилируются сотни тысяч блоков на каждом процессоре.
    void MarkCode(std::array<uint64_t, 64>& mask, uint32_t from, uint32_t end)
    {
        if (from >= end) return;
        const uint32_t first = from >> 6, last = (end - 1) >> 6;
        const uint64_t lo = ~uint64_t(0) << (from & 63);
        const uint64_t hi = ~uint64_t(0) >> (63 - ((end - 1) & 63));
        if (first == last)
        {
            mask[first] |= lo & hi;
            return;
        }
        mask[first] |= lo;
        std::fill(mask.begin() + first + 1, mask.begin() + last, ~uint64_t(0));
        mask[last] |= hi;
    }

    // блок привязан к физическому адресу, смещению в CS, базе CS и режиму (разрядность CS и SS, PE, V86)
    uint64_t gOpWords[512] = {};
    uint64_t gOpCount[512] = {};

    struct Key
    {
        uint32_t phys;
        uint32_t eip;
        uint32_t csBase;
        uint32_t sig;

        bool operator==(const Key& o) const { return phys == o.phys && eip == o.eip && csBase == o.csBase && sig == o.sig; }
    };

    struct KeyHash
    {
        size_t operator()(const Key& k) const
        {
            // все поля перемешиваются во все биты (fmix64): иначе блоки по одному адресу в разных процессах (разная
            // физическая страница, то же смещение) попадали в одну корзину — поиск по длинной цепочке
            uint64_t h = (((uint64_t)k.phys << 32) | k.eip) ^ ((((uint64_t)k.csBase << 32) | k.sig) * 0x9E3779B97F4A7C15ull);

            h ^= h >> 33;
            h *= 0xFF51AFD7ED558CCDull;
            h ^= h >> 33;
            h *= 0xC4CEB9FE1A85EC53ull;
            h ^= h >> 33;

            return (size_t)h;
        }
    };

    // таблица блоков: открытая адресация, линейное пробирование, размер — степень двойки. unordered_map на миллионах
    // блоков Windows искал через деление на простое число и цепочку разбросанных узлов (2–3 промаха кэша на поиск,
    // ~8% профиля); здесь — одна-две соседние ячейки
    class BlockTable
    {
        struct Slot { Key key; uint8_t* entry; };

        static constexpr uint32_t Empty = 0xFFFFFFFFu;      // sig пустой ячейки (настоящий sig — несколько бит)

        std::vector<Slot> slots;
        size_t mask = 0;
        size_t count = 0;

        size_t Home(const Key& k) const { return KeyHash()(k) & mask; }

        void Grow()
        {
            std::vector<Slot> old;
            old.swap(slots);
            size_t n = old.empty() ? 4 : old.size() * 2;
            slots.assign(n, Slot{ { 0, 0, 0, Empty }, nullptr });
            mask = n - 1;
            count = 0;

            for (const Slot& s : old)
            {
                if (s.key.sig != Empty) Set(s.key, s.entry);
            }
        }

    public:
        // указатель на запись блока или nullptr (запись может быть nullptr — «блока нет»)
        uint8_t** Find(const Key& k)
        {
            if (slots.empty()) return nullptr;

            for (size_t i = Home(k);; i = (i + 1) & mask)
            {
                Slot& s = slots[i];
                if (s.key.sig == Empty) return nullptr;
                if (s.key == k) return &s.entry;
            }
        }

        void Set(const Key& k, uint8_t* entry)
        {
            if ((count + 1) * 4 > slots.size() * 3) Grow();

            for (size_t i = Home(k);; i = (i + 1) & mask)
            {
                Slot& s = slots[i];
                if (s.key.sig == Empty) { s.key = k; s.entry = entry; count++; return; }
                if (s.key == k) { s.entry = entry; return; }
            }
        }

        void Erase(const Key& k)
        {
            if (slots.empty()) return;

            size_t i = Home(k);

            for (;; i = (i + 1) & mask)
            {
                if (slots[i].key.sig == Empty) return;
                if (slots[i].key == k) break;
            }

            // сдвиг назад: следующие ячейки цепочки, которым можно встать ближе к своему началу
            for (size_t j = (i + 1) & mask;; j = (j + 1) & mask)
            {
                if (slots[j].key.sig == Empty) break;

                size_t home = Home(slots[j].key);
                bool stays = i <= j ? (i < home && home <= j) : (i < home || home <= j);

                if (!stays)
                {
                    slots[i] = slots[j];
                    i = j;
                }
            }

            slots[i].key.sig = Empty;
            slots[i].entry = nullptr;
            count--;
        }

    };

    // Keep each physical page's translations next to its SMC mask. A growth
    // or an invalidation no longer walks unrelated code from other processes.
    struct CodePage
    {
        BlockTable blocks;
        std::array<uint64_t, 64> codeBytes{};
        // Only instructions straddling a page need a second reference.
        std::vector<Key> incoming;
    };

    class CodePages
    {
        using Group = std::array<std::unique_ptr<CodePage>, 1024>;
        // JIT keys use 32-bit physical RAM offsets (20 bits of page number).
        std::array<std::unique_ptr<Group>, 1024> groups{};
    public:
        CodePage* Find(uint32_t page) const
        {
            const auto& group = groups[page >> 10];
            return group ? (*group)[page & 1023].get() : nullptr;
        }
        CodePage& Get(uint32_t page)
        {
            auto& group = groups[page >> 10];
            if (!group) group = std::make_unique<Group>();
            auto& p = (*group)[page & 1023];
            if (!p) p = std::make_unique<CodePage>();
            return *p;
        }
        bool Erase(uint32_t page)
        {
            CodePage* p = Find(page);
            if (!p) return false;
            for (const Key& k : p->incoming)
                if (auto* start = Find(k.phys >> 12)) start->blocks.Erase(k);
            (*groups[page >> 10])[page & 1023].reset();
            return true;
        }
        void Clear()
        {
            for (auto& group : groups) group.reset();
        }
    };
}


bool PcJitPageTableTest()
{
    CodePages pages;
    uint8_t entries[2]{};
    const Key cross{4095, 4095, 0, 1}, other{4095, 4095, 0, 2}, high{0xFFFFFFFFu, 5, 0, 0};
    if (pages.Find(0) || pages.Erase(1)) return false;
    auto& zero = pages.Get(0).blocks;
    zero.Set(cross, entries);
    zero.Set(other, nullptr);
    pages.Get(1).incoming.push_back(cross);
    pages.Get(0xFFFFF).blocks.Set(high, entries + 1);
    if (!pages.Erase(1) || pages.Find(1) || zero.Find(cross) || !zero.Find(other) || *zero.Find(other)) return false;
    auto key = [](uint32_t i) { return Key{17, (i << 12) | 17, 0, i & 7}; };
    for (uint32_t i = 0; i < 16000; ++i) zero.Set(key(i), entries + (i & 1));
    for (uint32_t i = 0; i < 16000; i += 3) zero.Erase(key(i));
    for (uint32_t i = 0; i < 16000; ++i)
    {
        auto* slot = zero.Find(key(i));
        if (i % 3 == 0 ? slot != nullptr : !slot || *slot != entries + (i & 1)) return false;
    }
    auto* last = pages.Find(0xFFFFF);
    if (!last || !last->blocks.Find(high) || *last->blocks.Find(high) != entries + 1) return false;
    pages.Clear();
    return !pages.Find(0) && !pages.Find(0xFFFFF);
}

struct PcCpu::JitState
{
    uint8_t* code = nullptr;
    size_t size = 0;
    size_t used = 0;
    size_t coldTop = 0;     // ARM64: холодный код растёт вниз от конца сегмента 1 МБ, горячий (used) — вверх

    // ARM64: «островки» — копии общих подпрограмм JIT в начале каждых islandStride байт буфера: любой блок вызывает
    // их прямым bl (±128 МБ), без переходников в каждом блоке. 0 — островков нет
    size_t islandStride = 0;
    size_t islandBytes = 0;
    bool islandsFilled = false;     // копии подпрограмм уже записаны (64-битный JIT, при первом переводе)

    // used не должен попасть в островок
    void SkipIsland()
    {
        // островок есть и в самом начале буфера: у второго процессора (SMP) свой буфер далеко от общих подпрограмм
        if (islandStride && used % islandStride < islandBytes)
        {
            used = used / islandStride * islandStride + islandBytes;
        }
    }

    // место под блок. В пределах сегмента достают все короткие переходы (±1 МБ). false — буфер кончился.
    // coldShift: холодная часть начинается с этого байта блока — выравнивание литералов как в линейном блоке
    bool Place(size_t hot, size_t cold, size_t coldShift, uint8_t*& hotAt, uint8_t*& coldAt)
    {
        const size_t Seg = 1u << 20;
        const size_t hotAligned = (hot + 15) & ~(size_t)15;

        if (coldTop <= used)
        {
            SkipIsland();
            coldTop = (used & ~(Seg - 1)) + Seg;
        }

        if (used + hotAligned + cold + 32 > coldTop)
        {
            used = (used & ~(Seg - 1)) + Seg;
            SkipIsland();
            coldTop = (used & ~(Seg - 1)) + Seg;
        }

        // очень большой блок без разделения
        if (hotAligned + cold + 32 > Seg)
        {
            // не залезть в следующий островок
            if (islandStride)
            {
                size_t next = (used / islandStride + 1) * islandStride;

                if (used + hotAligned > next)
                {
                    used = next + islandBytes;
                }
            }

            if (used + hotAligned > size)
            {
                return false;
            }

            hotAt = code + used;
            coldAt = nullptr;
            used += hotAligned;
            coldTop = 0;
            return true;
        }

        if (coldTop > size)
        {
            return false;
        }

        if (cold)
        {
            size_t at = coldTop - cold;

            at -= (at - coldShift) & 15;
            coldTop = at;
            coldAt = code + at;
        }

        hotAt = code + used;
        used += hotAligned;
        return true;
    }

    CodePages pages;

    // Per CPU, never shared across guests. The filter only chooses when to
    // compile. Even a hash collision still requires the full block key check.
    std::vector<uint64_t> startupSeen;
    bool FirstStartupVisit(const Key& key)
    {
        constexpr unsigned bits = 24;
        if (startupSeen.empty()) startupSeen.resize(1u << (bits - 6));
        const uint32_t i = uint32_t(KeyHash{}(key)) & ((1u << bits) - 1);
        const uint64_t bit = uint64_t(1) << (i & 63);
        auto& word = startupSeen[i >> 6];
        if (word & bit) return false;
        word |= bit;
        return true;
    }

    // сколько раз страница сбрасывалась записью (часто — код вперемешку с данными: такую не переводим)
    std::vector<uint16_t> resets;

    // из них — imm32, которые блоки читают из памяти при выполнении: запись только в них не сбрасывает блоки
    std::unordered_map<uint32_t, std::array<uint64_t, 64>> dynBytes;

    // кэш перед таблицей блоков (прямое отображение; запоминает и «блока нет»)
    struct Recent
    {
        Key key = { ~0u, ~0u, ~0u, ~0u };
        uint8_t* entry = nullptr;
        uint32_t generation = 0;
    };

    // ForgetRecent за O(1): записи прошлых поколений недействительны
    uint32_t recentGeneration = 1;

    static const int RecentSize = 65536;

    // 64-битный режим: таблица быстрых переходов (см. PcCpu::jitFastTable); 32 байта на запись — так её читает код ARM64
    struct Fast
    {
        uint32_t eip = 0;
        uint32_t high = 0;
        uint32_t epoch = 0;
        uint32_t cpl = 0;
        uint8_t* host = nullptr;
        // физический адрес блока и поколение кода: после смены CR3 (эпоха устарела) ячейка годна снова, если RIP
        // ведёт на ту же физическую страницу, а код с тех пор не сбрасывался (JitFlush / запись в код)
        uint32_t phys = 0xFFFFFFFFu;
        uint32_t codeGen = 0;
    };

    // поколение кода: растёт при сбросе блоков (не при сбросе TLB)
    uint32_t codeGen = 1;

    // 16384 групп страниц по 16: код многих процессов Linux (запуск systemd/udev) не вытесняет друг друга
    // 256 ячеек на страницу: горячие страницы ядра и DLL Windows имеют сотни точек входа (при 64 — ~130 тыс.
    // вытеснений в секунду, каждое — выход в диспетчер на C++)
    static const int FastSize = 4096 * 256;

    Fast fast[FastSize];

    Recent recent[RecentSize];

    void ForgetRecent()
    {
        recentGeneration++;
    }

    ~JitState()
    {
        if (code)
        {
            VirtualFree(code, 0, MEM_RELEASE);
        }
    }
};


// уровень перевода 16-битного и сегментного кода на ARM64 (определение и смысл — у PcCpu::JitRun)
extern const int gJitSegLevel;

namespace
{
    const uint32_t Arith = 0x8D5;      // CF PF AF ZF SF OF
    const uint32_t Logic = 0x8C5;      // без AF: интерпретатор его сбрасывает
    const uint32_t NoCarry = 0x8D4;    // INC, DEC: CF не меняется

    // режим блока
    const uint32_t SigCode32 = 1;
    const uint32_t SigStack32 = 2;
    const uint32_t SigProtected = 4;
    const uint32_t SigV86 = 8;
    const uint32_t SigFlat = 16;    // защищённый режим, ES SS DS — база 0, предел 4 ГБ: адреса без проверок сегмента
    const uint32_t SigLong = 32;    // 64-битный режим (только ARM64): ключ — ripHigh вместо базы CS
    const uint32_t SigCompat = 64;  // режим совместимости long mode (32-битный код WOW64, только ARM64): плоский 32-битный
                                    // генератор, но свои блоки и пользовательская эпоха (CR3 в long mode гасит только её)
    const uint32_t SigFlat32 = SigCode32 | SigStack32 | SigProtected | SigFlat;

    // плоский 32-битный блок: обычный или в режиме совместимости
    inline bool IsFlat32(uint32_t sig) { return (sig & ~SigCompat) == SigFlat32; }

    // сцепленные блоки входят сразу за прологом
#if defined(__aarch64__)
    const size_t JitBodyOffset = 120;
#else
    const size_t JitBodyOffset = 8;
#endif

    // операнд r/m
    struct Operand
    {
        bool isReg = false;
        int reg = 0;

        // память: 16-битная адресация — до двух регистров (base, index), 32-битная — base + index * scale
        bool ad16 = false;
        int base = -1;
        int index = -1;
        int scale = 0;
        int32_t disp = 0;
        int seg = 3;            // DS

        // где в команде лежит 32-битное смещение (для самоизменяющегося кода; nullptr — его нет)
        const uint8_t* dispAt = nullptr;
    };

    // ModRM: 32-битная адресация
    uint32_t Decode32(const uint8_t* p, Operand& o, int& regField)
    {
        uint8_t m = p[0];
        int mod = m >> 6;
        int rm = m & 7;

        regField = (m >> 3) & 7;

        if (mod == 3)
        {
            o.isReg = true;
            o.reg = rm;
            return 1;
        }

        uint32_t len = 1;

        o.seg = 3;

        if (rm == 4)
        {
            uint8_t sib = p[1];
            int base = sib & 7;
            int index = (sib >> 3) & 7;

            len = 2;
            o.scale = sib >> 6;
            o.index = index == 4 ? -1 : index;

            if (base == 5 && mod == 0)
            {
                std::memcpy(&o.disp, p + 2, 4);
                o.dispAt = p + 2;
                len = 6;
            }
            else
            {
                o.base = base;

                if (base == 4 || base == 5)
                {
                    o.seg = 2;  // SS
                }
            }
        }
        else if (rm == 5 && mod == 0)
        {
            std::memcpy(&o.disp, p + 1, 4);
            o.dispAt = p + 1;
            len = 5;
        }
        else
        {
            o.base = rm;

            if (rm == 5)
            {
                o.seg = 2;
            }
        }

        if (mod == 1)
        {
            o.disp += (int8_t)p[len];
            len += 1;
        }
        else if (mod == 2)
        {
            int32_t d;
            std::memcpy(&d, p + len, 4);
            o.disp += d;
            o.dispAt = p + len;
            len += 4;
        }

        return len;
    }

    // ModRM: 16-битная адресация ([BX+SI], [BP+DI], [disp16]...)
    uint32_t Decode16(const uint8_t* p, Operand& o, int& regField)
    {
        uint8_t m = p[0];
        int mod = m >> 6;
        int rm = m & 7;

        regField = (m >> 3) & 7;

        if (mod == 3)
        {
            o.isReg = true;
            o.reg = rm;
            return 1;
        }

        static const int bases[8] = { 3, 3, 5, 5, 6, 7, 5, 3 };     // BX BX BP BP SI DI BP BX
        static const int indexes[8] = { 6, 7, 6, 7, -1, -1, -1, -1 };  // SI DI SI DI

        uint32_t len = 1;

        o.ad16 = true;
        o.seg = (rm == 2 || rm == 3 || (rm == 6 && mod != 0)) ? 2 : 3;

        if (rm == 6 && mod == 0)
        {
            o.disp = (int16_t)(p[1] | (p[2] << 8));
            return 3;
        }

        o.base = bases[rm];
        o.index = indexes[rm];

        if (mod == 1)
        {
            o.disp = (int8_t)p[1];
            len = 2;
        }
        else if (mod == 2)
        {
            o.disp = (int16_t)(p[1] | (p[2] << 8));
            len = 3;
        }

        return len;
    }

    uint32_t Decode(const uint8_t* p, Operand& o, int& regField, bool ad16)
    {
        return ad16 ? Decode16(p, o, regField) : Decode32(p, o, regField);
    }


    // ARM64: какие не плоские режимы переводит JitCompileSeg (PcJitA64Seg.inc). gJitSegLevel: 0 — никакие,
    // 1 — защищённый режим (16-битный код и стек, сегменты с базой: загрузчик Windows), 2 — ещё реальный режим и V86
    bool JitSegSig(uint32_t sig)
    {
        if ((sig & SigLong) || sig == (SigCode32 | SigStack32 | SigProtected | SigFlat) || gJitSegLevel <= 0)
        {
            return false;
        }

        return ((sig & SigProtected) && !(sig & SigV86)) || gJitSegLevel >= 2;
    }


    // Длина инструкции, которую блок отдаёт интерпретатору целиком и продолжает со следующей:
    // она не меняет поток управления, CS, SS, режим, флаг IF и не обращается к портам.
    bool SafeLength(const uint8_t* p, uint32_t& len, bool code16)
    {
        uint32_t i = 0;
        bool op16 = code16;
        bool ad16 = code16;

        for (; i < 4; i++)
        {
            uint8_t b = p[i];

            if (b == 0x66)
            {
                op16 = !code16;
            }
            else if (b == 0x67)
            {
                ad16 = !code16;
            }
            else if (!(b == 0xF0 || b == 0xF2 || b == 0xF3 || b == 0x26 || b == 0x2E || b == 0x36 || b == 0x3E ||
                b == 0x64 || b == 0x65))
            {
                break;
            }
        }

        uint8_t op = p[i++];
        uint32_t iz = op16 ? 2 : 4;
        Operand o;
        int reg = 0;

        auto modrm = [&](uint32_t imm)
        {
            i += Decode(p + i, o, reg, ad16);
            i += imm;
            return true;
        };

        bool ok = false;

        if (op == 0x0F)
        {
            uint8_t op2 = p[i++];

            if ((op2 >= 0x40 && op2 <= 0x4F) || (op2 >= 0x90 && op2 <= 0x9F) || op2 == 0xA3 || op2 == 0xAB || op2 == 0xB3 ||
                op2 == 0xBB || op2 == 0xA5 || op2 == 0xAD || op2 == 0xAF || op2 == 0xB0 || op2 == 0xB1 || op2 == 0xB6 ||
                op2 == 0xB7 || op2 == 0xBE || op2 == 0xBF || op2 == 0xBC || op2 == 0xBD || op2 == 0xC0 || op2 == 0xC1 ||
                (op2 >= 0x10 && op2 <= 0x17) || (op2 >= 0x18 && op2 <= 0x1F) || (op2 >= 0x28 && op2 <= 0x2F) ||
                (op2 >= 0x50 && op2 <= 0x6F) || (op2 >= 0x74 && op2 <= 0x7F && op2 != 0x77) || op2 == 0xAE || op2 == 0x0D ||
                (op2 >= 0xD0 && op2 <= 0xFE) || op2 == 0xB4 || op2 == 0xB5)
            {
                ok = modrm(0);      // ... и LFS, LGS (B4, B5)
            }
            else if (op2 == 0xBA || op2 == 0xA4 || op2 == 0xAC || (op2 >= 0x70 && op2 <= 0x73) || op2 == 0xC2 ||
                (op2 >= 0xC4 && op2 <= 0xC6))
            {
                ok = modrm(1);
            }
            else if (op2 == 0xA2 || op2 == 0x31 || (op2 >= 0xC8 && op2 <= 0xCF) || op2 == 0xA0 || op2 == 0xA1 ||
                op2 == 0xA8 || op2 == 0xA9 || op2 == 0x77)
            {
                ok = true;          // CPUID, RDTSC, BSWAP, PUSH/POP FS, GS
            }
        }
        else if (op < 0x40 && (op & 7) < 6)
        {
            ok = (op & 7) < 4 ? modrm(0) : ((op & 7) == 4 ? (i += 1, true) : (i += iz, true));
        }
        else
        {
            switch (op)
            {
            case 0x06: case 0x0E: case 0x16: case 0x1E:          // PUSH сегмент
            case 0x07: case 0x1F:                                // POP ES, DS (POP SS — нет: тень прерываний)
            case 0x27: case 0x2F: case 0x37: case 0x3F:          // DAA DAS AAA AAS
            case 0x60: case 0x61:                                // PUSHA POPA
            case 0x90: case 0x91: case 0x92: case 0x93: case 0x94: case 0x95: case 0x96: case 0x97:
            case 0x98: case 0x99: case 0x9B: case 0x9C: case 0x9E: case 0x9F:
            case 0xA4: case 0xA5: case 0xA6: case 0xA7: case 0xAA: case 0xAB: case 0xAC: case 0xAD: case 0xAE: case 0xAF:
            case 0xC9: case 0xD7:
            case 0xF5: case 0xF8: case 0xF9: case 0xFC: case 0xFD:
                ok = true;
                break;

            case 0x40: case 0x41: case 0x42: case 0x43: case 0x44: case 0x45: case 0x46: case 0x47:
            case 0x48: case 0x49: case 0x4A: case 0x4B: case 0x4C: case 0x4D: case 0x4E: case 0x4F:
            case 0x50: case 0x51: case 0x52: case 0x53: case 0x54: case 0x55: case 0x56: case 0x57:
            case 0x58: case 0x59: case 0x5A: case 0x5B: case 0x5C: case 0x5D: case 0x5E: case 0x5F:
                ok = true;
                break;

            case 0x68: i += iz; ok = true; break;
            case 0x6A: case 0xA8: case 0xD4: case 0xD5: i += 1; ok = true; break;
            case 0xA9: i += iz; ok = true; break;
            case 0xA0: case 0xA1: case 0xA2: case 0xA3: i += ad16 ? 2 : 4; ok = true; break;
            case 0xC8: i += 3; ok = true; break;

            case 0x69: ok = modrm(iz); break;
            case 0x6B: case 0x80: case 0x82: case 0x83: case 0xC0: case 0xC1: case 0xC6: ok = modrm(1); break;
            case 0x81: case 0xC7: ok = modrm(iz); break;

            case 0x84: case 0x85: case 0x86: case 0x87: case 0x88: case 0x89: case 0x8A: case 0x8B: case 0x8C: case 0x8D:
            case 0x8F: case 0xD0: case 0xD1: case 0xD2: case 0xD3: case 0xC4: case 0xC5:
            case 0xD8: case 0xD9: case 0xDA: case 0xDB: case 0xDC: case 0xDD: case 0xDE: case 0xDF:
                ok = modrm(0);
                break;

            case 0x8E:                                           // MOV Sreg (не CS и не SS)
                i += Decode(p + i, o, reg, ad16);
                ok = reg == 0 || reg == 3 || reg == 4 || reg == 5;
                break;

            case 0xB0: case 0xB1: case 0xB2: case 0xB3: case 0xB4: case 0xB5: case 0xB6: case 0xB7:
                i += 1;
                ok = true;
                break;

            case 0xB8: case 0xB9: case 0xBA: case 0xBB: case 0xBC: case 0xBD: case 0xBE: case 0xBF:
                i += iz;
                ok = true;
                break;

            case 0xF6:
            case 0xF7:
                i += Decode(p + i, o, reg, ad16);
                i += (reg == 0 || reg == 1) ? (op == 0xF6 ? 1 : iz) : 0;
                ok = true;
                break;

            case 0xFE:
            case 0xFF:
                i += Decode(p + i, o, reg, ad16);
                ok = reg == 0 || reg == 1 || (op == 0xFF && reg == 6);
                break;

            default:
                break;
            }
        }

        len = i;

        return ok && len <= 15;
    }


    // Флаги арифметики (маска EFLAGS 8D5h), которые может прочитать код, начиная с команды по смещению off
    // страницы base (32-битный плоский код): вперёд по командам, по обеим ветвям условных переходов (depth —
    // сколько ещё ветвлений разбирать). Флаг «мёртв», если до любого его чтения команда его перезаписывает.
    // Незнакомая команда, выход за страницу, CALL/RET/косвенный переход — все ещё не перезаписанные флаги живы.
    uint32_t FlagsLiveAt(const uint8_t* base, uint32_t off, int depth)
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

            while (k < 3 && (q[k] == 0x3E || q[k] == 0x26 || q[k] == 0x36 || q[k] == 0x66))
            {
                k++;
            }

            uint8_t op = q[k];
            uint8_t reg = (q[k + 1] >> 3) & 7;
            uint32_t reads = 0, writes = 0;

            // переходы: чтение условия; дальше — обе ветви (в пределах страницы)
            if ((op >= 0x70 && op <= 0x7F) || op == 0xEB || (op == 0x0F && q[k + 1] >= 0x80 && q[k + 1] <= 0x8F) || op == 0xE9)
            {
                bool nearJcc = op == 0x0F;
                bool uncond = op == 0xEB || op == 0xE9;
                uint32_t len = k + (op == 0xEB || (op >= 0x70 && op <= 0x7F) ? 2 : (op == 0xE9 ? 5 : 6));
                int32_t rel = (op == 0xEB || (op >= 0x70 && op <= 0x7F)) ? (int8_t)q[k + 1] :
                    (int32_t)(q[k + (nearJcc ? 2 : 1)] | (q[k + (nearJcc ? 3 : 2)] << 8) | (q[k + (nearJcc ? 4 : 3)] << 16) | ((uint32_t)q[k + (nearJcc ? 5 : 4)] << 24));

                if (!uncond)
                {
                    live |= cond(nearJcc ? q[k + 1] : op) & ~covered;
                }

                int64_t target = (int64_t)off + len + rel;
                uint32_t rest = All;

                if (depth > 0 && target >= 0 && target + 16 <= 0x1000)
                {
                    rest = FlagsLiveAt(base, (uint32_t)target, depth - 1);

                    if (!uncond)
                    {
                        rest |= FlagsLiveAt(base, off + len, depth - 1);
                    }
                }

                return (live | (rest & ~covered)) & All;
            }

            if (op < 0x40 && (op & 7) < 6)
            {
                // ALU; ADC/SBB читают CF
                reads = ((op >> 3) == 2 || (op >> 3) == 3) ? CF : 0;
                writes = All;
            }
            else if (op >= 0x40 && op <= 0x4F)
            {
                writes = All & ~CF;
            }
            else if (op == 0xC1 || op == 0xD1)
            {
                // сдвиг на константу (0 — флаги не меняются); RCL/RCR читают CF
                uint32_t cnt = op == 0xD1 ? 1 : 0;

                if (op == 0xC1)
                {
                    uint32_t l = 0;

                    if (!SafeLength(q, l, false) || l == 0) break;
                    cnt = q[l - 1] & 31;
                }

                if (cnt)
                {
                    reads = (reg == 2 || reg == 3) ? CF : 0;
                    writes = reg >= 4 ? (CF | PF | ZF | SF | OF) : (CF | OF);
                }
            }
            else if (op == 0xD3)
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
                // IMUL: SF/ZF/AF/PF «не определены» — интерпретатор их не трогает, значит, они не перезаписаны
                writes = CF | OF;
            }
            else if (op == 0xF6 || op == 0xF7)
            {
                // TEST, NEG — все; NOT — ничего; MUL/IMUL — CF и OF; DIV/IDIV — ничего (флаги «не определены»)
                writes = (reg == 0 || reg == 1 || reg == 3) ? All : (reg == 4 || reg == 5) ? CF | OF : 0;
            }
            else if (op == 0xFE || op == 0xFF)
            {
                if (reg == 0 || reg == 1) writes = All & ~CF;
                else if (reg != 6) break;
            }
            else if ((op >= 0x50 && op <= 0x5F) || (op >= 0x88 && op <= 0x8B) || op == 0x8D || (op >= 0x90 && op <= 0x99) ||
                (op >= 0xB0 && op <= 0xBF) || op == 0xC6 || op == 0xC7 || op == 0x68 || op == 0x6A || (op >= 0xA0 && op <= 0xA3))
            {
                // пересылки, LEA, PUSH/POP, XCHG, CWDE/CDQ — флагов не касаются
            }
            else if (op >= 0xD8 && op <= 0xDF)
            {
                // x87; FCOMI/FUCOMI (DB/DF E8-F7) пишут ZF/PF/CF
                uint8_t mm = q[k + 1];

                if ((op == 0xDB || op == 0xDF) && mm >= 0xE8 && mm <= 0xF7)
                {
                    writes = ZF | PF | CF;
                }
            }
            else if (op == 0x0F)
            {
                uint8_t o2 = q[k + 1];

                if (o2 == 0xAF)
                {
                    writes = CF | OF;
                }
                else if (o2 >= 0x90 && o2 <= 0x9F)
                {
                    reads = cond(o2);
                }
                else if (o2 >= 0x40 && o2 <= 0x4F)
                {
                    reads = cond(o2);
                }
                else if (!(o2 == 0xB6 || o2 == 0xB7 || o2 == 0xBE || o2 == 0xBF || o2 == 0x6E || o2 == 0x6F || o2 == 0x7E ||
                    o2 == 0x7F || o2 == 0x77 || (o2 >= 0x60 && o2 <= 0x6B) || (o2 >= 0x71 && o2 <= 0x76) || (o2 >= 0xD1 && o2 <= 0xFE)))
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

            uint32_t len = 0;

            if (!SafeLength(q, len, false) || len == 0)
            {
                break;
            }

            off += len;
        }

        return (live | ~covered) & All;
    }
}


#if !defined(__aarch64__)
namespace
{
    // ---------------- машинный код x64 ----------------
    //
    // RBX — PcCpu. Значения: EAX, ECX. Адрес: EDX. Запись: R8D. Служебные: R9, R10. Указатель хоста: R11.

    struct Asm
    {
        std::vector<uint8_t> b;

        int32_t gOff = 0;
        int32_t eflagsOff = 0;
        int32_t eipOff = 0;
        int32_t faultEipOff = 0;
        int32_t readPagesOff = 0;
        int32_t writePagesOff = 0;
        int32_t cplOff = 0;
        int32_t budgetOff = 0;
        int32_t stopOff = 0;
        int32_t lastSlotOff = 0;
        int32_t epochOff = 0;
        int32_t fastOff = 0;

        // поля сегментов
        int32_t segBaseOff[6] = {};
        int32_t segLoOff[6] = {};
        int32_t segHiOff[6] = {};
        int32_t segReadOff[6] = {};
        int32_t segWriteOff[6] = {};
        int32_t segValidOff[6] = {};

        std::vector<std::pair<size_t, size_t>> slots;

        // блок для плоских ES, SS, DS (SigFlat)
        bool flat = false;

        Asm() { b.reserve(16384); slots.reserve(64); }

        void Byte(uint8_t v) { b.push_back(v); }

        void Bytes(std::initializer_list<uint8_t> v) { b.insert(b.end(), v.begin(), v.end()); }

        void Dword(uint32_t v)
        {
            for (int i = 0; i < 4; i++)
            {
                b.push_back((uint8_t)(v >> (8 * i)));
            }
        }

        void Qword(uint64_t v)
        {
            for (int i = 0; i < 8; i++)
            {
                b.push_back((uint8_t)(v >> (8 * i)));
            }
        }

        int32_t Reg32(int i) const { return gOff + 8 * i; }

        int32_t Reg8(int i) const { return i < 4 ? gOff + 8 * i : gOff + 8 * (i - 4) + 1; }

        // op r, [rbx + off] (r: 0 — eax, 1 — ecx, 2 — edx)
        void Mem(std::initializer_list<uint8_t> op, int r, int32_t off)
        {
            Bytes(op);
            Byte((uint8_t)(0x80 | (r << 3) | 3));
            Dword((uint32_t)off);
        }

        void StoreImm32(int32_t off, uint32_t v) { Mem({ 0xC7 }, 0, off); Dword(v); }

        void MovImm(int r, uint32_t v) { Byte((uint8_t)(0xB8 + r)); Dword(v); }

        // регистр гостя (размер bits) -> EAX/ECX с нулевым расширением, и обратно
        void LoadReg(int r, int index, int bits)
        {
            if (bits == 32) Mem({ 0x8B }, r, Reg32(index));
            else if (bits == 16) Mem({ 0x0F, 0xB7 }, r, Reg32(index));
            else Mem({ 0x0F, 0xB6 }, r, Reg8(index));
        }

        void StoreReg(int index, int r, int bits)
        {
            if (bits == 32) Mem({ 0x89 }, r, Reg32(index));
            else if (bits == 16) Mem({ 0x66, 0x89 }, r, Reg32(index));
            else Mem({ 0x88 }, r, Reg8(index));
        }

        // [R11] -> EAX/ECX (с нулевым расширением) и обратно
        void LoadHost(int r, int bits)
        {
            uint8_t m = (uint8_t)((r << 3) | 3);

            if (bits == 32) Bytes({ 0x41, 0x8B, m });
            else if (bits == 16) Bytes({ 0x41, 0x0F, 0xB7, m });
            else Bytes({ 0x41, 0x0F, 0xB6, m });
        }

        void StoreHost(int r, int bits)
        {
            uint8_t m = (uint8_t)((r << 3) | 3);

            if (bits == 32) Bytes({ 0x41, 0x89, m });
            else if (bits == 16) Bytes({ 0x66, 0x41, 0x89, m });
            else Bytes({ 0x41, 0x88, m });
        }

        void Call(const void* f)
        {
            Bytes({ 0x48, 0x89, 0xD9 });                 // mov rcx, rbx
            Bytes({ 0x48, 0xB8 });
            Qword((uint64_t)(uintptr_t)f);
            Bytes({ 0xFF, 0xD0 });                       // call rax
        }

        void Epilogue() { Bytes({ 0x48, 0x83, 0xC4, 0x20, 0x5B, 0xC3 }); }

        size_t Jump(std::initializer_list<uint8_t> op)
        {
            Bytes(op);
            Dword(0);
            return b.size();
        }

        void Patch(size_t after)
        {
            uint32_t d = (uint32_t)(b.size() - after);
            std::memcpy(&b[after - 4], &d, 4);
        }

        void SubBudget(uint32_t n)
        {
            Mem({ 0x81 }, 5, budgetOff);
            Dword(n);
        }

        void Exit(uint32_t n)
        {
            SubBudget(n);
            Bytes({ 0x31, 0xC0 });
            Epilogue();
        }

        // 28 байт
        void ExitAt(uint32_t eip, uint32_t n)
        {
            StoreImm32(eipOff, eip);
            Exit(n);
        }

        // 31 байт
        void FaultExit(uint32_t eip, uint32_t n)
        {
            StoreImm32(faultEipOff, eip);
            SubBudget(n);
            MovImm(0, 0x10000);
            Epilogue();
        }

        // выход в следующий блок через таблицу быстрых переходов (как в ARM64: PcCpu::jitFastTable), если там
        // есть блок с этим EIP для того же режима sig, кольца и эпохи отображения; иначе — в диспетчер. EIP уже записан
        void LookupExit(uint32_t n, uint32_t sig)
        {
            SubBudget(n);
            size_t over = Jump({ 0x0F, 0x8E });                         // jle
            Mem({ 0x80 }, 7, stopOff); Byte(0);
            size_t stop = Jump({ 0x0F, 0x85 });

            Mem({ 0x8B }, 0, eipOff);                                   // mov eax, [eip]
            Bytes({ 0x89, 0xC1, 0xC1, 0xE9, 0x0C });                    // mov ecx, eax; shr ecx, 12
            Bytes({ 0x41, 0x89, 0xC0, 0x41, 0xC1, 0xE8, 0x18 });        // mov r8d, eax; shr r8d, 24
            Bytes({ 0x44, 0x31, 0xC1 });                                // xor ecx, r8d (как PcCpu::JitFastGroup)
            Bytes({ 0x81, 0xE1 }); Dword((1u << PcCpu::jitFastPageBits) - 1);   // and ecx, маска страниц
            Bytes({ 0xC1, 0xE1, 0x08 });                                // shl ecx, 8
            Bytes({ 0x89, 0xC2 });                                      // mov edx, eax
            Bytes({ 0x41, 0x89, 0xC0, 0x41, 0xC1, 0xE8, 0x08 });        // mov r8d, eax; shr r8d, 8
            Bytes({ 0x44, 0x31, 0xC2, 0x81, 0xE2, 0xFF, 0x00, 0x00, 0x00, 0x09, 0xD1 });  // xor edx, r8d; and edx, 255; or ecx, edx
            Bytes({ 0x48, 0xC1, 0xE1, 0x05 });                          // shl rcx, 5 (запись — 32 байта)
            Bytes({ 0x48, 0x03, 0x8B }); Dword((uint32_t)fastOff);      // add rcx, [jitFastTable]
            Bytes({ 0x39, 0x01 });                                      // cmp [rcx], eax
            size_t miss1 = Jump({ 0x0F, 0x85 });
            Bytes({ 0x83, 0x79, 0x04, 0x00 });                          // cmp dword [rcx+4], 0 (база CS)
            size_t miss2 = Jump({ 0x0F, 0x85 });
            Mem({ 0x8B }, 2, epochOff);                                 // mov edx, [jitEpoch]
            Bytes({ 0x39, 0x51, 0x08 });                                // cmp [rcx+8], edx
            size_t miss3 = Jump({ 0x0F, 0x85 });
            Mem({ 0x8B }, 2, cplOff);                                   // mov edx, [cpl]
            Bytes({ 0x81, 0xCA }); Dword(sig << 8);                     // or edx, sig << 8
            Bytes({ 0x39, 0x51, 0x0C });                                // cmp [rcx+12], edx
            size_t miss4 = Jump({ 0x0F, 0x85 });
            Bytes({ 0xFF, 0x61, 0x10 });                                // jmp [rcx+16]

            Patch(over);
            Patch(stop);
            Patch(miss1);
            Patch(miss2);
            Patch(miss3);
            Patch(miss4);
            Bytes({ 0x31, 0xC0 });
            Epilogue();
        }

        // переход на известный адрес той же страницы: сразу в следующий блок, если он готов и бюджет есть
        void ChainExit(uint32_t eip, uint32_t n)
        {
            StoreImm32(eipOff, eip);
            SubBudget(n);
            size_t over = Jump({ 0x0F, 0x8E });
            Mem({ 0x80 }, 7, stopOff); Byte(0);
            size_t stop = Jump({ 0x0F, 0x85 });
            Bytes({ 0xFF, 0x25 }); Dword(0);
            size_t jumpAt = b.size();

            Patch(over);
            Patch(stop);

            size_t exitPos = b.size();

            Bytes({ 0x48, 0x8D, 0x05 }); Dword(0);
            size_t leaAt = b.size();
            Bytes({ 0x48, 0x89, 0x83 }); Dword((uint32_t)lastSlotOff);
            Bytes({ 0x31, 0xC0 });
            Epilogue();

            size_t slot = b.size();

            Qword(0);

            uint32_t d = (uint32_t)(slot - jumpAt);
            std::memcpy(&b[jumpAt - 4], &d, 4);
            d = (uint32_t)(slot - leaAt);
            std::memcpy(&b[leaAt - 4], &d, 4);

            slots.push_back({ slot, exitPos });
        }

        // флаги хоста сразу после операции -> R9 (pushfq; pop r9 флагов не меняют)
        void CaptureFlags() { Bytes({ 0x9C, 0x41, 0x59 }); }

        // EFLAGS гостя = (EFLAGS & ~clear) | (R9 & take); портит R9, R10
        void MergeFlags(uint32_t take, uint32_t clear)
        {
            Bytes({ 0x41, 0x81, 0xE1 }); Dword(take);   // and r9d, take
            Bytes({ 0x44, 0x8B, 0x93 }); Dword((uint32_t)eflagsOff);   // mov r10d, [eflags]
            Bytes({ 0x41, 0x81, 0xE2 }); Dword(~clear); // and r10d, ~clear
            Bytes({ 0x45, 0x09, 0xCA });                 // or r10d, r9d
            Bytes({ 0x44, 0x89, 0x93 }); Dword((uint32_t)eflagsOff);   // mov [eflags], r10d
        }

        // флаги гостя -> флаги хоста (Jcc); портит EAX
        void LoadGuestFlags()
        {
            Mem({ 0x8B }, 0, eflagsOff);
            Byte(0x25); Dword(Arith);
            Bytes({ 0x50, 0x9D });
        }

        // CF гостя -> CF хоста (ADC, SBB)
        void GuestCarry()
        {
            Mem({ 0x0F, 0xBA }, 4, eflagsOff);
            Byte(0x00);
        }

        // смещение операнда в памяти -> EDX (портит R9)
        void Offset(const Operand& o)
        {
            if (o.ad16)
            {
                if (o.base < 0)
                {
                    MovImm(2, (uint32_t)o.disp & 0xFFFF);
                    return;
                }

                Mem({ 0x0F, 0xB7 }, 2, Reg32(o.base));              // movzx edx, word [base]

                if (o.index >= 0)
                {
                    Bytes({ 0x44, 0x0F, 0xB7, 0x8B }); Dword((uint32_t)Reg32(o.index));      // movzx r9d, word [index]
                    Bytes({ 0x44, 0x01, 0xCA });                    // add edx, r9d
                }

                if (o.disp)
                {
                    Bytes({ 0x81, 0xC2 }); Dword((uint32_t)o.disp);
                }

                Bytes({ 0x81, 0xE2 }); Dword(0xFFFF);              // and edx, 0FFFFh
                return;
            }

            if (o.base < 0 && o.index < 0)
            {
                MovImm(2, (uint32_t)o.disp);
                return;
            }

            if (o.base >= 0)
            {
                Mem({ 0x8B }, 2, Reg32(o.base));
            }
            else
            {
                Bytes({ 0x31, 0xD2 });
            }

            if (o.index >= 0)
            {
                Bytes({ 0x44, 0x8B, 0x8B }); Dword((uint32_t)Reg32(o.index));        // mov r9d, [index]
                Bytes({ 0x42, 0x8D, 0x94, (uint8_t)((o.scale << 6) | 0x0A) }); Dword((uint32_t)o.disp);   // lea edx, [rdx + r9*s + disp]
            }
            else if (o.disp)
            {
                Bytes({ 0x81, 0xC2 }); Dword((uint32_t)o.disp);
            }
        }

        // смещение в EDX -> линейный адрес в EDX с проверкой сегмента s (предел, права); иначе переход в fail
        void Segment(int s, int bytes, bool write, std::vector<size_t>& fail)
        {
            Bytes({ 0x44, 0x8B, 0x93 }); Dword((uint32_t)segHiOff[s]);     // mov r10d, [hi]
            Bytes({ 0x4C, 0x8D, 0x4A, (uint8_t)(bytes - 1) });              // lea r9, [rdx + bytes - 1]
            Bytes({ 0x4D, 0x39, 0xD1 });                                    // cmp r9, r10
            fail.push_back(Jump({ 0x0F, 0x87 }));                           // ja
            Mem({ 0x3B }, 2, segLoOff[s]);                                  // cmp edx, [lo]
            fail.push_back(Jump({ 0x0F, 0x82 }));                           // jb
            Mem({ 0x80 }, 7, write ? segWriteOff[s] : segReadOff[s]); Byte(0);     // cmp byte [права], 0
            fail.push_back(Jump({ 0x0F, 0x84 }));                           // je
            Mem({ 0x80 }, 7, segValidOff[s]); Byte(0);                      // нулевой селектор
            fail.push_back(Jump({ 0x0F, 0x84 }));
            Mem({ 0x03 }, 2, segBaseOff[s]);                                // add edx, [base]
        }

        // линейный адрес в EDX -> указатель хоста в R11 (кэш страниц, как HostPtr); иначе переход в fail
        void Host(bool write, int bytes, std::vector<size_t>& fail)
        {
            int32_t table = write ? writePagesOff : readPagesOff;

            Bytes({ 0x41, 0x89, 0xD1 });                 // mov r9d, edx
            Bytes({ 0x41, 0xC1, 0xE9, 0x0C });           // shr r9d, 12
            Bytes({ 0x45, 0x89, 0xCA });                 // mov r10d, r9d
            Bytes({ 0x41, 0x81, 0xE2 }); Dword((uint32_t)(PcCpu::HostPages - 1));     // and r10d, HostPages - 1
            Bytes({ 0x41, 0xC1, 0xE2, 0x04 });           // shl r10d, 4
            Bytes({ 0x41, 0xFF, 0xC1 });                 // inc r9d: тег = страница + 1
            Mem({ 0x83 }, 7, cplOff); Byte(3);           // cmp dword [cpl], 3
            Bytes({ 0x75, 0x07 });
            Bytes({ 0x41, 0x81, 0xC9 }); Dword(0x80000000);    // or r9d, 80000000h: кольцо 3
            Bytes({ 0x46, 0x3B, 0x8C, 0x13 }); Dword((uint32_t)table);     // cmp r9d, [rbx + r10 + table]
            fail.push_back(Jump({ 0x0F, 0x85 }));

            Bytes({ 0x41, 0x89, 0xD1 });                 // mov r9d, edx
            Bytes({ 0x41, 0x81, 0xE1 }); Dword(0xFFF);   // and r9d, 0FFFh

            if (bytes > 1)
            {
                Bytes({ 0x41, 0x81, 0xF9 }); Dword((uint32_t)(0x1000 - bytes));   // cmp r9d, 1000h - bytes
                fail.push_back(Jump({ 0x0F, 0x87 }));
            }

            Bytes({ 0x4E, 0x8B, 0x9C, 0x13 }); Dword((uint32_t)(table + 8));   // mov r11, [rbx + r10 + table + 8]
            Bytes({ 0x4D, 0x01, 0xCB });                 // add r11, r9
        }

        // операнд в памяти -> R11 (сегмент seg, bytes, на запись — кэш записи и право записи)
        void Pointer(const Operand& o, int seg, int bytes, bool write, std::vector<size_t>& fail)
        {
            Offset(o);

            if (!(flat && (seg == 0 || seg == 2 || seg == 3)))
            {
                Segment(seg, bytes, write, fail);
            }

            Host(write, bytes, fail);
        }
    };
}
#endif



// ============================================================
// Инструкция интерпретатором (из блока)
// ============================================================

// 0 — выполнена, 1 — сбой (в jitFault, состояние как до инструкции), 2 — не закончена (REP-строка порциями)
// статистика: какие инструкции блоки отдают интерпретатору (DIMOBOX_JITSTAT=1; печать — PcJitPrintStepStats)
namespace
{
    // значение — при запуске (локальная static проверяла инициализацию при каждом вызове: ~1% профиля Windows)
    const bool gStepStatOn = []() { char* v = nullptr; size_t len = 0; _dupenv_s(&v, &len, "DIMOBOX_JITSTAT"); bool r = v && v[0] == '1'; free(v); return r; }();

    inline bool StepStatOn() { return gStepStatOn; }

    uint64_t stepStat[1024];

    // Пробный обход прошёл, но прямого указателя на страницу записи нет.
    uint64_t uncachedWrite64 = 0;
    uint64_t uncachedCodeWrite64[3] = {};
    std::unordered_map<uint64_t, uint64_t> uncachedWritePages64;

    // почему JitRun не дал блок: 0 — страница только для интерпретатора, 1 — не плоский сегмент, 2 — не ОЗУ / сбой
    // выборки, 3 — блок не переведён (первая команда незнакома; её опкод — в noBlockOp)
    uint64_t noBlockWhy[4];
    uint64_t noBlockOp[512];

    // команды интерпретатора вне блоков: опкод (0F xx — 256 + xx) и режим (бит 9: 16-битный код)
    uint64_t interpOp[1024];

    // x87 через PcCpu::JitFpu: (опкод D8..DF - D8) << 8 | (ModRM для регистров, иначе поле reg)
    uint64_t fpuStat[2048];

    void NoBlockOp(const uint8_t* q)
    {
        int k = 0;

        while (k < 4 && (q[k] == 0x66 || q[k] == 0x67 || q[k] == 0xF0 || q[k] == 0xF2 || q[k] == 0xF3 || q[k] == 0x26 ||
            q[k] == 0x2E || q[k] == 0x36 || q[k] == 0x3E || q[k] == 0x64 || q[k] == 0x65))
        {
            k++;
        }

        noBlockOp[q[k] == 0x0F ? 256 + q[k + 1] : q[k]]++;
    }
}


bool PcJitStatOn()
{
    return StepStatOn();
}


// обнулить статистику (dimocli --profile-from: считать только игру, без загрузки)
void PcJitResetStepStats()
{
    std::memset(stepStat, 0, sizeof(stepStat));
    std::memset(noBlockWhy, 0, sizeof(noBlockWhy));
    std::memset(noBlockOp, 0, sizeof(noBlockOp));
    std::memset(interpOp, 0, sizeof(interpOp));
    std::memset(fpuStat, 0, sizeof(fpuStat));
}


void PcCpu::JitStatInterp()
{
    uint32_t lin = seg[CS].base + eip;

    if ((lin & ~0xFFFu) == fetchLin && (lin & 0xFFF) < 0xFF0 && fetchHost)
    {
        const uint8_t* q = fetchHost + (lin & 0xFFF);
        int k = 0;

        while (k < 4 && (q[k] == 0x66 || q[k] == 0x67 || q[k] == 0xF0 || q[k] == 0xF2 || q[k] == 0xF3 || q[k] == 0x26 ||
            q[k] == 0x2E || q[k] == 0x36 || q[k] == 0x3E || q[k] == 0x64 || q[k] == 0x65))
        {
            k++;
        }

        interpOp[(q[k] == 0x0F ? 256 + q[k + 1] : q[k]) + (seg[CS].big ? 0 : 512)]++;
    }
}


// 64-битный интерпретатор: какой опкод выполнен не JIT (DIMOBOX_JITSTAT=1)
void PcJitStatOp64(int code, bool fromFail)
{
    if (StepStatOn())
    {
        stepStat[(code & 0x1FF) | (fromFail ? 0x200 : 0)]++;
    }
}


namespace
{
    std::unordered_map<uint64_t, uint64_t> statPages;
}


// отладка (DIMOBOX_JITSTAT=1): страница RIP команды, выполненной интерпретатором в 64 битах; jit — флаг
// «страница кода только для интерпретатора» (jitCode == 2) в бите 63
void PcJitStatPage64(uint64_t page)
{
    if (StepStatOn() && statPages.size() < 100000)
    {
        statPages[page]++;
    }
}


// профиль dimocli: код хоста блока -> (размер, RIP гостя)
bool gJitLogOn = false;
std::map<uintptr_t, std::pair<uint32_t, uint64_t>> gJitLog;

uint64_t PcJitGuestForHost(uintptr_t host)
{
    auto it = gJitLog.upper_bound(host);

    if (it == gJitLog.begin())
    {
        return 0;
    }

    --it;
    return host - it->first < it->second.first ? it->second.second : 0;
}


// самая частая страница интерпретатора (0 — нет)
namespace
{
    std::unordered_map<uint64_t, uint64_t> statRips;

    struct StepRip { uint64_t count = 0; uint8_t bytes[12] = {}; };
    std::unordered_map<uint64_t, StepRip> stepRips;
}

void PcJitStatRip64(uint64_t rip)
{
    if (statRips.size() < 100000) statRips[rip]++;
}


uint64_t PcJitTopStatPage()
{
    uint64_t best = 0, count = 0;

    for (const auto& e : statPages)
    {
        if (e.second > count) { count = e.second; best = e.first; }
    }

    return (best & ~(1ull << 63)) << 12;
}


void PcJitPrintStepStats()
{
    {
        std::vector<std::pair<uint64_t, uint64_t>> v;
        for (auto& [rip, sr] : stepRips) v.push_back({ sr.count, rip });
        std::sort(v.rbegin(), v.rend());

        for (size_t i = 0; i < v.size() && i < 30; i++)
        {
            std::printf("  step %016llX %8llu:", (unsigned long long)v[i].second, (unsigned long long)v[i].first);
            for (int k = 0; k < 12; k++) std::printf(" %02X", stepRips[v[i].second].bytes[k]);
            std::printf("\n");
        }
    }

    {
        std::vector<std::pair<uint64_t, uint64_t>> v(statRips.begin(), statRips.end());
        std::sort(v.begin(), v.end(), [](const auto& x, const auto& y) { return x.second > y.second; });

        for (size_t i = 0; i < v.size() && i < 16; i++)
        {
            std::printf("  rip %016llX  %llu\n", (unsigned long long)v[i].first, (unsigned long long)v[i].second);
        }
    }
    {
        std::vector<std::pair<uint64_t, uint64_t>> v(statPages.begin(), statPages.end());
        std::sort(v.begin(), v.end(), [](const auto& x, const auto& y) { return x.second > y.second; });

        for (size_t i = 0; i < v.size() && i < 12; i++)
        {
            std::printf("  page %016llX%s  %llu\n", (unsigned long long)((v[i].first & ~(1ull << 63)) << 12),
                (v[i].first >> 63) ? " (interp-only)" : "", (unsigned long long)v[i].second);
        }
    }

    std::printf("  no block: interp-only page %llu, not flat %llu, not RAM %llu, not translated %llu\n",
        (unsigned long long)noBlockWhy[0], (unsigned long long)noBlockWhy[1], (unsigned long long)noBlockWhy[2], (unsigned long long)noBlockWhy[3]);

    {
        std::vector<std::pair<uint64_t, int>> nb;

        for (int i = 0; i < 512; i++)
        {
            if (noBlockOp[i]) nb.push_back({ noBlockOp[i], i });
        }

        std::sort(nb.rbegin(), nb.rend());

        for (size_t i = 0; i < nb.size() && i < 20; i++)
        {
            std::printf("  first %s%02X  %llu\n", (nb[i].second & 256) ? "0F " : "", nb[i].second & 0xFF, (unsigned long long)nb[i].first);
        }
    }

    {
        std::vector<std::pair<uint64_t, int>> iv;

        for (int i = 0; i < 1024; i++)
        {
            if (interpOp[i]) iv.push_back({ interpOp[i], i });
        }

        std::sort(iv.rbegin(), iv.rend());

        for (size_t i = 0; i < iv.size() && i < 25; i++)
        {
            std::printf("  interp %s%s%02X  %llu\n", (iv[i].second & 512) ? "16-bit " : "", (iv[i].second & 256) ? "0F " : "",
                iv[i].second & 0xFF, (unsigned long long)iv[i].first);
        }
    }

    {
        std::vector<std::pair<uint64_t, int>> fv;

        for (int i = 0; i < 2048; i++)
        {
            if (fpuStat[i]) fv.push_back({ fpuStat[i], i });
        }

        std::sort(fv.rbegin(), fv.rend());

        for (size_t i = 0; i < fv.size() && i < 16; i++)
        {
            int lo = fv[i].second & 0xFF;
            std::printf("  fpu %02X %s%02X  %llu\n", 0xD8 + (fv[i].second >> 8), lo >= 0xC0 ? "" : "/", lo, (unsigned long long)fv[i].first);
        }
    }

    // опкоды x86 по объёму кода ARM
    {
        std::vector<std::pair<uint64_t, int>> w;
        uint64_t all = 0, allCount = 0;

        for (int i = 0; i < 512; i++)
        {
            if (gOpWords[i]) w.push_back({ gOpWords[i], i });
            all += gOpWords[i];
            allCount += gOpCount[i];
        }

        std::sort(w.rbegin(), w.rend());
        std::printf("arm words by x86 opcode: %llu words, %llu instructions, %.1f per instruction\n", (unsigned long long)all, (unsigned long long)allCount, allCount ? (double)all / allCount : 0.0);

        for (size_t i = 0; i < w.size() && i < 36; i++)
        {
            std::printf("  op %s%02X  %5.1f%%  count %5.1f%%  %.1f words each\n", (w[i].second & 256) ? "0F " : "", w[i].second & 0xFF, 100.0 * w[i].first / all,
                100.0 * gOpCount[w[i].second] / allCount, (double)w[i].first / (gOpCount[w[i].second] ? gOpCount[w[i].second] : 1));
        }
    }

    if (uncachedWrite64)
    {
        std::printf("  uncached write64: %llu\n", (unsigned long long)uncachedWrite64);
        std::printf("  uncached write64 RAM: data %llu, JIT %llu, interp-only %llu\n",
            (unsigned long long)uncachedCodeWrite64[0], (unsigned long long)uncachedCodeWrite64[1],
            (unsigned long long)uncachedCodeWrite64[2]);
        std::vector<std::pair<uint64_t, uint64_t>> pages;

        for (const auto& [page, count] : uncachedWritePages64)
        {
            pages.emplace_back(count, page);
        }

        std::sort(pages.rbegin(), pages.rend());

        for (size_t i = 0; i < pages.size() && i < 12; i++)
        {
            std::printf("  uncached write64 phys %012llX samples %llu\n",
                (unsigned long long)(pages[i].second << 12), (unsigned long long)pages[i].first);
        }
    }

    std::vector<std::pair<uint64_t, int>> v;

    for (int i = 0; i < 1024; i++)
    {
        if (stepStat[i]) v.push_back({ stepStat[i], i });
    }

    std::sort(v.rbegin(), v.rend());

    for (size_t i = 0; i < v.size() && i < 30; i++)
    {
        std::printf("  %s%s%02X  %llu\n", v[i].second >= 512 ? "fail " : "", (v[i].second & 256) ? "0F " : "", v[i].second & 0xFF,
            (unsigned long long)v[i].first);
    }
}


// запись промахнулась мимо кэша страниц (окно VGA A0000, буфер кадра, устройства): сразу через WriteLin,
// без разбора команды интерпретатором. 0 — готово, 1 — сбой (в jitFault, ничего не изменено)
uint32_t PC_JITABI PcCpu::JitSlowStore(PcCpu* c)
{
    try
    {
        bool user = c->UserAccess();

        if (c->jitArgBytes == 1) c->WriteLin8(c->jitArgLin, (uint8_t)c->jitArgVal, user);
        else if (c->jitArgBytes == 2) c->WriteLin16(c->jitArgLin, (uint16_t)c->jitArgVal, user);
        else c->WriteLin32(c->jitArgLin, c->jitArgVal, user);

        // запись в устройство могла открыть прерывание (LAPIC: TPR, EOI, ICR — самопрерывание APC/DPC при понижении IRQL
        // в 32-битной Windows): оно обязано сработать сразу. Иначе цепочка блоков успевает выйти из функции, и APC
        // пишет в уже свободный стек, поверх кадра прерывания (Windows XP: BSOD 0xA на ядре)
        if ((c->eflags & FlagIF) && c->m.IrqPending(c->cpuIndex)) c->JitRequestStop();

        return 0;
    }
    catch (const PcFault& f)
    {
        c->jitFault = f;
        return 1;
    }
}


// Цикл обнуления страниц 64-битной Windows (KeZeroPages и соседняя функция в ntoskrnl):
//     movntdq/movaps [rcx+0..30h], xmm0; add rcx, rax (= 80h); ... [rcx-40h..-10h]; dec rdx; jnz
// Блок, начинающийся с этого цикла (PcJitA64Long.inc), сначала зовёт эту функцию: она проходит итерации разом.
// Целые страницы нулями — madvise(MADV_DONTNEED): страница хоста отдаётся ядру Linux и читается нулями. Иначе Windows 8–11
// при загрузке заполняет нулями всю память гостя (2 ГБ), процесс эмулятора распухает и телефон с 4 ГБ уходит в подкачку
// (на RMX3151: 2,2 ГБ в zram, скорость на 10 с падает в 3–5 раз). Остальное — memset.
// Возврат: 1 — цикл закончен (RCX, RDX, флаги как после последнего DEC; RIP — за JNZ), 0 — продолжить обычное тело цикла
// (RCX/RDX уже сдвинуты на пройденные итерации; осталась хотя бы одна). Страница, которую нельзя взять без ошибки
// (нет в таблицах, MMIO, страница с кодом JIT), выравнивание, CR0.EM/TS — тоже 0: всё сделает обычный перевод.
// Отладка: DIMOBOX_NOZEROLOOP=1 — не распознавать цикл; DIMOBOX_NOZERODROP=1 — без madvise (только memset)
std::atomic<uint64_t> gZeroLoopDropped{ 0 }, gZeroLoopWritten{ 0 };

uint32_t PC_JITABI PcCpu::JitZeroLoop(PcCpu* c)
{
    uint64_t rcx = c->g[ECX], rdx = c->g[EDX];

    if (c->g[EAX] != 0x80 || rdx == 0 || (rcx & 0x7F) || (c->cr0 & 0xC) || (c->eflags & FlagTF))
    {
        return 0;
    }

    const Xmm& x = c->xmm[0];
    const bool zero = x.q[0] == 0 && x.q[1] == 0;

#if defined(__ANDROID__) || defined(__linux__)
    static const bool noDrop = []() { char* v = nullptr; size_t len = 0; _dupenv_s(&v, &len, "DIMOBOX_NOZERODROP"); bool r = v != nullptr; free(v); return r; }();
    static const bool page4k = sysconf(_SC_PAGESIZE) == 4096;
    const bool drop = zero && page4k && !noDrop;
#else
    const bool drop = false;
#endif

    uint8_t* runStart = nullptr;     // подряд идущие страницы хоста для одного madvise
    size_t runBytes = 0;

    auto flush = [&]()
    {
#if defined(__ANDROID__) || defined(__linux__)
        if (runBytes) madvise(runStart, runBytes, MADV_DONTNEED);
#endif
        runStart = nullptr;
        runBytes = 0;
    };

    // за один вызов — не больше 4 МБ: прерывания и бюджет блока ждут недолго
    uint64_t left = 4u << 20;
    uint64_t dropped = 0, written = 0;

    while (rdx != 0 && left >= 128)
    {
        uint8_t* h = c->Host64(c->write64, rcx);

        if (!h)
        {
            // страница не в кэше записи: пробный обход таблиц (без #PF и исключения C++), затем снова кэш
            const bool savedProbe = c->probeFault;
            c->walkProbe = true;
            c->walkFailed = false;
            uint64_t phys = 0;

            try
            {
                phys = c->Translate64(rcx, true, c->cpl == 3);
            }
            catch (...)
            {
                c->walkFailed = true;
            }

            c->walkProbe = false;
            const bool failed = c->walkFailed;
            c->walkFailed = false;
            c->probeFault = savedProbe;

            if (failed)
            {
                break;
            }

            c->Cache64(rcx, phys, true);
            h = c->Host64(c->write64, rcx);

            if (!h)
            {
                break;      // MMIO, страница с кодом JIT и т. п. — обычным путём
            }
        }

        const bool inRam = h >= c->m.ram && h + 128 <= c->m.ram + c->m.TotalRam();

        if (!inRam)
        {
            break;
        }

        if ((rcx & 0xFFF) == 0 && rdx >= 32 && left >= 4096)
        {
            // целая страница
            if (drop)
            {
                if (runStart && runStart + runBytes == h) runBytes += 4096;
                else { flush(); runStart = h; runBytes = 4096; }
                dropped++;
            }
            else
            {
                if (zero) std::memset(h, 0, 4096);
                else for (int i = 0; i < 256; i++) std::memcpy(h + i * 16, x.b, 16);
                written++;
            }

            rcx += 4096;
            rdx -= 32;
            left -= 4096;
            continue;
        }

        flush();

        if (zero) std::memset(h, 0, 128);
        else for (int i = 0; i < 8; i++) std::memcpy(h + i * 16, x.b, 16);

        rcx += 128;
        rdx -= 1;
        left -= 128;
    }

    flush();

    if (dropped) gZeroLoopDropped.fetch_add(dropped, std::memory_order_relaxed);
    if (written) gZeroLoopWritten.fetch_add(written, std::memory_order_relaxed);

    c->g[ECX] = rcx;
    c->g[EDX] = rdx;

    if (rdx != 0)
    {
        return 0;
    }

    // последний DEC: 1 -> 0 — ZF и PF, SF/OF/AF сброшены, CF не меняется
    c->eflags = (c->eflags & ~(FlagSF | FlagOF | FlagAF)) | FlagZF | FlagPF;
    return 1;
}


uint32_t PC_JITABI PcCpu::JitCr8Lowered(PcCpu* c)
{
    // TPR записан напрямую из JIT: пересчитать pending (иначе запрос в IRR, например IRQ14 диска, так и не
    // доставится после KeLowerIrql — зависание Win10 на логотипе); при понижении и запросе в IRR — выйти из
    // цепочки блоков (как интерпретатор)
    PcMachine::DevLock lock(c->m);
    c->lapic->TprChanged();

    if (c->lapic->Requested())
    {
        c->JitRequestStop();
    }

    return 0;
}


uint64_t PC_JITABI PcCpu::JitReadTsc(PcCpu* c)
{
    return c->ReadTsc();
}


uint32_t PC_JITABI PcCpu::JitFill64(PcCpu* c, uint64_t lin, uint32_t write)
{
    // промах кэша страниц из блока ARM64: обход таблиц + заполнение; при страничной ошибке — команда
    // уйдёт в интерпретатор (fail-путь), который правильно поднимет #PF
    // обход таблиц пробный (walkProbe): отсутствующая страница — без исключения C++ (на Android бросок стоит
    // десятки микросекунд, а #PF в Windows — сотни в секунду); #PF поднимет интерпретатор
    if ((uint64_t)((int64_t)(lin << 16) >> 16) != lin)
    {
        return 1;
    }

    try
    {
        c->walkProbe = true;
        c->walkFailed = false;
        uint64_t phys = c->Translate64(lin, write != 0, c->cpl == 3);
        c->walkProbe = false;

        if (c->walkFailed)
        {
            static const bool noProbeFault = []() { char* v = nullptr; size_t len = 0; _dupenv_s(&v, &len, "DIMOBOX_NOPROBEFAULT"); bool r = v != nullptr; free(v); return r; }();

            c->walkFailed = false;
            c->probeFault = !noProbeFault;
            c->probeWrite = write != 0;
            c->probeLin = lin;
            c->probeError = c->walkError;
            return 1;
        }

        c->Cache64(lin, phys, write != 0);

        if (StepStatOn() && write && !c->Host64(c->write64, lin))
        {
            const uint64_t page = phys >> 12;

            if (phys < c->m.ramSize && page < c->jitCode.size())
            {
                const uint8_t state = c->jitCode[(size_t)page];

                if (state < 3) ++uncachedCodeWrite64[state];
            }

            // Один образец на 64 промаха, чтобы сбор статистики меньше менял время загрузки.
            if ((++uncachedWrite64 & 63) == 0 && uncachedWritePages64.size() < 32768)
            {
                ++uncachedWritePages64[phys >> 12];
            }
        }

        return 0;
    }
    catch (...)
    {
        c->walkProbe = false;
        c->walkFailed = false;
        return 1;
    }
}


// выход через таблицу быстрых переходов (LookupTail): ячейка есть, но страницы кода нет в кэше read64 (после смены
// CR3 он пуст) — обход таблиц и заполнение, без #PF (не отображена — 1, тогда обычный выход в диспетчер)
uint32_t PC_JITABI PcCpu::JitReviveFill(PcCpu* c, uint64_t lin)
{
    if ((uint64_t)((int64_t)(lin << 16) >> 16) != lin)
    {
        return 1;
    }

    try
    {
        c->walkProbe = true;
        c->walkFailed = false;
        uint64_t phys = c->Translate64(lin, false, c->cpl == 3);
        c->walkProbe = false;

        if (c->walkFailed)
        {
            c->walkFailed = false;
            return 1;
        }

        c->Cache64(lin, phys, false);
        c->jitReviveFills++;
        return 0;
    }
    catch (...)
    {
        c->walkProbe = false;
        c->walkFailed = false;
        return 1;
    }
}


uint32_t PC_JITABI PcCpu::JitFpu(PcCpu* c)
{
    c->startEip = c->eip;
    c->savedEsp = c->r[ESP];
    c->savedRsp64 = c->g[ESP];
    c->startRipHigh = c->ripHigh;
    c->savedFlags = c->eflags;

    try
    {
        uint8_t opcode = (uint8_t)c->jitArgVal;
        uint8_t modrm = (uint8_t)(c->jitArgVal >> 8);

        if (StepStatOn())
        {
            fpuStat[((opcode & 7) << 8) | (modrm >= 0xC0 ? modrm : ((modrm >> 3) & 7))]++;
        }

        if (c->cr0 & (Cr0EM | Cr0TS))
        {
            throw PcFault{ 7, false, 0 };
        }

        ModRM mr;
        mr.mod = (uint8_t)(modrm >> 6);
        mr.reg = (uint8_t)((modrm >> 3) & 7);
        mr.rm = (uint8_t)(modrm & 7);
        mr.isReg = mr.mod == 3;
        mr.seg = (int)c->jitArgBytes;
        mr.off = c->jitArgLin;

        // как PcCpu::Fpu: команды без ожидания не доставляют отложенное исключение
        bool control =
            (opcode == 0xDB && mr.isReg && mr.reg == 4) ||
            (opcode == 0xDF && mr.isReg && mr.reg == 4) ||
            (opcode == 0xD9 && !mr.isReg && mr.reg >= 4) ||
            (opcode == 0xDD && !mr.isReg && (mr.reg == 4 || mr.reg >= 6));

        if (!control)
        {
            c->FpuCheckPending();
        }

        c->fpu.fop = (uint16_t)(((opcode & 7) << 8) | modrm);
        c->fpu.fip = c->startEip;
        c->fpu.fcs = c->seg[CS].sel;

        if (!mr.isReg)
        {
            c->fpu.fdp = mr.off;
            c->fpu.fds = c->seg[mr.seg].sel;
            c->FpuMemoryOp(opcode, mr);
        }
        else
        {
            c->FpuRegisterOp(opcode, mr.reg, mr.rm);
        }

        return 0;
    }
    catch (const PcFault& f)
    {
        c->eip = c->startEip;
        c->g[ESP] = c->savedRsp64;
        c->ripHigh = c->startRipHigh;
        c->eflags = c->savedFlags;
        c->jitFault = f;
        return 1;
    }
}


uint32_t PC_JITABI PcCpu::JitStep(PcCpu* c)
{
    if (StepStatOn())
    {
        uint32_t lin = c->seg[CS].base + c->eip;

        // 64 бита — кэш выборки 64-битный (32-битный указывает на чужую страницу: статистика была мусором)
        bool lm = (c->efer & EferLma) != 0;
        uint64_t rip64 = c->Rip();
        const uint8_t* q = nullptr;

        if (lm && (rip64 & ~0xFFFull) == c->fetchLin64 && c->fetchHost64 && (rip64 & 0xFFF) < 0xFF0) q = c->fetchHost64 + (rip64 & 0xFFF);
        else if (!lm && (lin & ~0xFFFu) == c->fetchLin && (lin & 0xFFF) < 0xFF0) q = c->fetchHost + (lin & 0xFFF);

        if (q)
        {
            int k = 0;

            while (k < 4 && (q[k] == 0x66 || q[k] == 0x67 || q[k] == 0xF0 || q[k] == 0xF2 || q[k] == 0xF3 || q[k] == 0x26 ||
                q[k] == 0x2E || q[k] == 0x36 || q[k] == 0x3E || q[k] == 0x64 || q[k] == 0x65))
            {
                k++;
            }

            if (lm && (q[k] & 0xF0) == 0x40) k++;      // REX

            // по адресам: какие команды чаще всего идут из блоков в интерпретатор (байты — для разбора)
            if (stepRips.size() < 200000 || stepRips.count(rip64))
            {
                StepRip& sr = stepRips[lm ? rip64 : lin];
                if (!sr.count) std::memcpy(sr.bytes, q, 12);
                sr.count++;
            }

            stepStat[(q[k] == 0x0F ? 256 + q[k + 1] : q[k]) + (c->jitFromFail ? 512 : 0)]++;
            c->jitFromFail = 0;
        }
    }

    c->startEip = c->eip;
    c->savedEsp = c->r[ESP];
    c->savedRsp64 = c->g[ESP];
    c->startRipHigh = c->ripHigh;
    c->savedFlags = c->eflags;

    // fail-путь команды после #PF пробного обхода: если страница всё ещё недоступна — сразу #PF (cr2, код ошибки),
    // команду не выполняем (состояние — на её начале)
    if (c->probeFault)
    {
        c->probeFault = false;

        try
        {
            c->walkProbe = true;
            c->walkFailed = false;
            c->Translate64(c->probeLin, c->probeWrite, c->cpl == 3);
        }
        catch (const PcFault&)
        {
            c->walkFailed = false;
        }

        c->walkProbe = false;

        if (c->walkFailed && c->walkError == c->probeError)
        {
            c->walkFailed = false;
            c->cr2 = (uint32_t)c->probeLin;
            c->cr2High = (uint32_t)(c->probeLin >> 32);
            c->inhibitNext = false;
            c->jitFault = PcFault{ 14, true, c->probeError };
            return 1;
        }

        c->walkFailed = false;
    }

    try
    {
        if (c->smpLive) std::atomic_thread_fence(std::memory_order_seq_cst);

        c->Execute();

        if (c->smpLive) std::atomic_thread_fence(std::memory_order_seq_cst);

        // команда открыла прерывание (STI, POPF, OUT в контроллер, запись в LAPIC) — выйти из цепочки блоков, как интерпретатор
        if ((c->eflags & FlagIF) && c->m.IrqPending(c->cpuIndex)) c->JitRequestStop();

        return c->eip == c->startEip ? 2 : 0;
    }
    catch (const PcFault& f)
    {
        c->eip = c->startEip;
        c->g[ESP] = c->savedRsp64;
        c->ripHigh = c->startRipHigh;
        c->eflags = c->savedFlags;
        c->inhibitNext = false;
        c->jitFault = f;
        return 1;
    }
}



// ============================================================
// Кэш блоков
// ============================================================

int PcCpu::JitFastPageBitsInit()
{
    char* v = nullptr;
    size_t len = 0;
    _dupenv_s(&v, &len, "DIMOBOX_FASTPAGEBITS");
    int r = v ? std::atoi(v) : 12;
    free(v);
    return r >= 4 && r <= 12 ? r : 12;
}


void PcCpu::JitForgetFast(uint32_t lin)
{
    if (!jit)
    {
        return;
    }

    JitState::Fast* group = jit->fast + (JitFastGroup(lin) << 8);

    for (int i = 0; i < 256; i++)
    {
        if ((group[i].eip >> 12) == (lin >> 12))
        {
            group[i].epoch = 0;
            group[i].phys = 0xFFFFFFFFu;
        }
    }
}


void PcCpu::JitFlush()
{
    jitEpoch++;
    ForgetUserEpochs();
    jitFlushes++;

    if (jit)
    {
        jit->codeGen++;
        jitCodeGenMirror = jit->codeGen;
        jit->pages.Clear();
        jit->dynBytes.clear();
        jit->used = 0;
        jit->coldTop = 0;
        jit->ForgetRecent();
        jitPendingSlot = nullptr;
        JitRequestStop();
    }

    for (size_t page = 0; page < jitCode.size(); page++)
    {
        if (jitCode[page] == 1)
        {
            jitCode[page] = 0;

            if (smp)
            {
                m.SmpCodePage(cpuIndex, (uint32_t)page, false);
            }
        }
    }
}


void PcCpu::JitInvalidatePage(uint32_t page)
{
    jitEpoch++;
    ForgetUserEpochs();
    jitInvalidations++;

    if (smp && jitCode[page] == 1)
    {
        m.SmpCodePage(cpuIndex, page, false);
    }

    jitCode[page] = 0;

    if (!jit)
    {
        return;
    }

    // цепочка, которая сейчас выполняется, должна выйти: её блоки могли устареть
    JitRequestStop();
    jitPendingSlot = nullptr;
    jit->codeGen++;
    jitCodeGenMirror = jit->codeGen;

    if (jit->pages.Erase(page)) jit->ForgetRecent();
    jit->dynBytes.erase(page);

    // код вперемешку с часто меняемыми данными: дальше интерпретатором
    if (page < jit->resets.size() && ++jit->resets[page] > 200)
    {
        jitCode[page] = 2;
    }
}


void PcCpu::JitCodeWrite(uint32_t a, uint32_t size)
{
    uint32_t page = a >> 12;

    // отладка: DIMOBOX_NOBYTES=1 — любая запись в страницу с кодом сбрасывает её блоки (как раньше)
    static const bool noBytes = []() { char* v = nullptr; size_t len = 0; _dupenv_s(&v, &len, "DIMOBOX_NOBYTES"); bool r = v != nullptr; free(v); return r; }();

    if (jit && !noBytes)
    {
        if (const auto* p = jit->pages.Find(page))
        {
            uint32_t from = a & 0xFFF;
            uint32_t to = std::min<uint32_t>(from + size, 0x1000);
            bool hit = false;
            auto dyn = jit->dynBytes.find(page);

            for (uint32_t i = from; i < to; i++)
            {
                uint64_t bit = 1ull << (i & 63);

                if ((p->codeBytes[i >> 6] & bit) && !(dyn != jit->dynBytes.end() && (dyn->second[i >> 6] & bit)))
                {
                    hit = true;
                    break;
                }
            }

            // запись в данные рядом с кодом
            if (!hit && to - from == size)
            {
                return;
            }
        }
    }

    JitInvalidatePage(page);
}


void PcCpu::JitWritten(uint32_t a, uint32_t length)
{
    if (jitCode.empty() || length == 0)
    {
        return;
    }

    for (uint32_t page = a >> 12; page <= (a + length - 1) >> 12 && page < jitCode.size(); page++)
    {
        if (jitCode[page] == 1)
        {
            JitInvalidatePage(page);
        }
    }
}


// 64-битный JIT (ARM64): общий пролог — вход в блок через него (x0 = PcCpu, x1 = тело блока); блоки без своего пролога
void* gLongEntry = nullptr;

// jit-test: без ступени «сначала интерпретатор» (иначе случайные программы JIT не увидит)
// отладка: DIMOBOX_NOTIER=1 — без холодного яруса (блок переводится с первого захода)
bool gJitNoTier = []() { char* v = nullptr; size_t len = 0; _dupenv_s(&v, &len, "DIMOBOX_NOTIER"); bool r = v != nullptr; free(v); return r; }();

// уровень JitSegSig: DIMOBOX_JITSEG (0, 1, 2), по умолчанию 1
extern const int gJitSegLevel = []()
{
    char* v = nullptr;
    size_t len = 0;
    _dupenv_s(&v, &len, "DIMOBOX_JITSEG");
    int r = v ? std::atoi(v) : 1;
    free(v);
    return r;
}();


bool PcCpu::JitRun(int& n, int limit)
{
    probeFault = false;

    // ячейка прошлого выхода годится только для блока, который выполнится сразу следом
    // (и только если между блоками не было ни инструкций интерпретатора, ни прерываний: иначе тот же IP
    // может оказаться в другом сегменте)
    uint64_t* pending = jitPendingSlot && jitPendingStamp == instructions ? jitPendingSlot : nullptr;
    uint32_t pendingTarget = jitPendingTarget;

    jitPendingSlot = nullptr;

    bool longMode = (efer & EferLma) != 0;

    // 64-битный режим: только генератор ARM64 (на x64 — интерпретатор). Режим совместимости (32-битные программы
    // в Windows x64) на ARM64 — плоский 32-битный генератор: адреса до 4 ГБ, 32-битный кэш страниц уже ходит по
    // 4-уровневым таблицам (Walk -> Walk4). Дальше longMode = «64-битный код». Отладка: DIMOBOX_NOCOMPATJIT=1 — интерпретатор
    bool compat = false;

#if defined(__aarch64__)
    static const bool noCompatJit = []() { char* v = nullptr; size_t len = 0; _dupenv_s(&v, &len, "DIMOBOX_NOCOMPATJIT"); bool r = v != nullptr; free(v); return r; }();

    if (longMode && !seg[CS].code64 && !noCompatJit)
    {
        compat = true;
        longMode = false;
    }
#endif

#if defined(__aarch64__)
    if (!PC_JIT_HOST || (longMode && !seg[CS].code64))
#else
    if (!PC_JIT_HOST || longMode)
#endif
    {
        return false;
    }

    uint32_t lin = longMode ? eip : seg[CS].base + eip;
    const uint8_t* codeHost = nullptr;
    uint32_t phys = 0;

    if (longMode)
    {
        uint64_t rip = Rip();

        if ((rip & ~0xFFFull) != fetchLin64)
        {
            try
            {
                FillFetch64(rip);
            }
            catch (const PcFault& f)
            {
                // страница кода недоступна: тот же #PF поднял бы интерпретатор (второй бросок исключения C++) —
                // доставить сразу. Состояние команды Run уже сохранил (startEip и др.)
                static const bool noFetchFault = []() { char* v = nullptr; size_t len = 0; _dupenv_s(&v, &len, "DIMOBOX_NOPROBEFAULT"); bool r = v != nullptr; free(v); return r; }();

                if (noFetchFault)
                {
                    return false;
                }

                DeliverException(f);
                n = 1;
                return true;
            }

            if ((rip & ~0xFFFull) != fetchLin64)
            {
                return false;
            }
        }

        if (fetchHost64 < m.ram || (uint64_t)(fetchHost64 - m.ram) >= (jit ? jitHostLimit : m.ramSize))
        {
            return false;
        }

        phys = (uint32_t)(fetchHost64 - m.ram) + (eip & 0xFFF);
        codeHost = fetchHost64 + (eip & 0xFFF);

        // страница кода — и в кэше чтения read64: по нему код блоков оживляет ячейки быстрых переходов после смены CR3
        {
            const HostPage64& e = read64[(rip >> 12) & (HostPages64 - 1)];

            // phys здесь — смещение в буфере ОЗУ хоста; Cache64 нужен настоящий адрес гостя (TLB уже знает его)
            if (e.tag != Tag64(rip))
            {
                try
                {
                    Cache64(rip, Translate64(rip, false, cpl == 3), false);
                }
                catch (const PcFault&)
                {
                }
            }
        }
    }
    else
    {

    // страница кода — в кэше выборки (подтянуть её может и сбой: тогда пусть разбирается интерпретатор)
    if ((lin & ~0xFFFu) != fetchLin)
    {
        try
        {
            FetchSlow(lin);
        }
        catch (const PcFault&)
        {
            return false;
        }

        if ((lin & ~0xFFFu) != fetchLin)
        {
            return false;
        }
    }

    // только обычное ОЗУ
    if ((uintptr_t)fetchHost - (uintptr_t)m.ram >= m.ramSize)
    {
        noBlockWhy[2]++;
        return false;
    }

    phys = (uint32_t)(fetchHost - m.ram) + (lin & 0xFFF);
    codeHost = fetchHost + (lin & 0xFFF);
    }

    // Сторонняя прошивка меняет режимы сегментов и переписывает теневое ПЗУ во время POST.
    // Код из этой области выполняем интерпретатором. Загрузчик и ОС в ОЗУ используют JIT.
    if (m.externalBios && phys >= 0xC0000 && phys < 0x100000)
    {
        return false;
    }

    uint32_t page = phys >> 12;

    if (!jit)
    {
        jit = std::make_shared<JitState>();
        // 64-битный гость на ARM64 даёт много кода (загрузка Windows x64 — сотни МБ блоков): 256 МБ, страницы по мере записи
        jit->size = sizeof(void*) == 8 ? (256u << 20) : (64u << 20);

#if defined(__ANDROID__)
        // телефон с 6 ГБ ОЗУ и больше: 512 МБ — буфер Windows 10 переполнялся каждые несколько секунд, и весь код
        // переводился заново
        {
            long pages = sysconf(_SC_PHYS_PAGES), pageSize = sysconf(_SC_PAGESIZE);

            if (pages > 0 && pageSize > 0 && (uint64_t)pages * (uint64_t)pageSize >= (6ull << 30) - (512ull << 20))
            {
                jit->size = 512u << 20;
            }

            // от 8 ГБ: 768 МБ — загрузка Win10 укладывается без сброса буфера (Redmi SD732G: переводов 2,16 -> 1,72 млн,
            // рабочий стол на 1–2 с раньше). Память занимается по мере заполнения
            if (pages > 0 && pageSize > 0 && (uint64_t)pages * (uint64_t)pageSize >= (7ull << 30))
            {
                jit->size = 768u << 20;
            }
        }
#if defined(__aarch64__)
        // Для A/B-замера: только явно поддерживаемые размеры, иначе остаётся автоматический выбор.
        {
            char* value = nullptr;
            size_t len = 0;
            _dupenv_s(&value, &len, "DIMOBOX_JITCACHE_MB");

            if (value)
            {
                if (std::strcmp(value, "512") == 0) jit->size = 512u << 20;
                else if (std::strcmp(value, "768") == 0) jit->size = 768u << 20;
                else if (std::strcmp(value, "1024") == 0) jit->size = 1024u << 20;
            }

            free(value);
        }
#endif
#endif
        jit->code = (uint8_t*)VirtualAlloc(nullptr, jit->size, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);

#if defined(__aarch64__)
        // место под островки общих подпрограмм — сразу (Place его обходит), заполнит их первый 64-битный перевод.
        // Отладка: DIMOBOX_NOISLANDS=1
        if (jit->size >= (128u << 20) && !getenv("DIMOBOX_NOISLANDS"))
        {
            jit->islandStride = 64u << 20;
            jit->islandBytes = 64u << 10;
        }
#endif
        // «физический» номер страницы для JIT — смещение в буфере ОЗУ хоста: нижняя память, затем память выше
        // 4 ГБ (ВМ с ОЗУ больше ~3,5 ГБ: ядро Windows 11 там). Не больше 4 ГБ смещений (ключ блока 32-битный)
        jitHostLimit = (uint32_t)std::min<uint64_t>(m.TotalRam(), 0xFFFFF000ull);
        jit->resets.assign(jitHostLimit >> 12, 0);
        jitCode.assign(jitHostLimit >> 12, 0);
        jitFastTable = jit->fast;

        if (!jit->code)
        {
            jitEnabled = false;
            return false;
        }
    }

    jitCodeGenMirror = jit->codeGen;
    jitRamBase = m.ram;

    if (page >= jitCode.size() || jitCode[page] == 2)
    {
        noBlockWhy[0]++;
        return false;
    }

    auto flat = [&](int s)
    {
        const PcSegment& sg = seg[s];

#if defined(__aarch64__)
        // Windows 9x: общий сегмент данных 016F растёт вниз с нижней границей около A7A1h (ловушка нулевых указателей) —
        // тоже «плоский»: генератор ARM64 отдаёт обращения ниже 64 КБ интерпретатору (Host), он и выдаст #GP
        // Режим совместимости (WOW64): только нижняя граница 0 — генератор там не проверяет адреса ниже 64 КБ
        // (Windows 9x в long mode не бывает; нижние страницы 64-битной Windows не отображены — промах кэша страниц)
        return sg.base == 0 && (compat ? sg.lo == 0 : sg.lo <= 0x10000) && sg.hi == 0xFFFFFFFF && sg.valid && sg.readable && sg.writable;
#else
        return sg.base == 0 && sg.lo == 0 && sg.hi == 0xFFFFFFFF && sg.valid && sg.readable && sg.writable;
#endif
    };

    uint32_t sig = longMode ? SigLong : (seg[CS].big ? SigCode32 : 0) | (seg[SS].big ? SigStack32 : 0) | ((cr0 & Cr0PE) ? SigProtected : 0) |
        ((cr0 & Cr0PE) && !V86() && flat(DS) && flat(ES) && flat(SS) ? SigFlat : 0) |
        (V86() ? SigV86 : 0) | (compat ? SigCompat : 0);
    uint32_t keyBase = longMode ? ripHigh : seg[CS].base;

    static uint32_t debugMask = []() { char* v = nullptr; size_t len = 0; _dupenv_s(&v, &len, "DIMOBOX_JITSIG"); uint32_t r = v ? strtoul(v, nullptr, 16) : 0xFFFFFFFFu; free(v); return r; }();

    // режим совместимости — по биту обычного плоского кода (сдвиг больше 31 был бы неопределённым)
    if (!(debugMask & (1u << (sig & ~SigCompat))))
    {
        return false;
    }

#if defined(__aarch64__)
    // генератор ARM64: плоский 32-битный, 64-битный и (JitSegSig) 16-битный/сегментный код; для остального блок не ищем.
    // Режим совместимости — только плоский 32-битный (генератор сегментного кода о long mode не знает)
    if (!longMode && !IsFlat32(sig) && (compat || !JitSegSig(sig)))
    {
        // отладка (dimocli): почему не плоский — CS16, SS16, DS, ES, SS, V86/реальный
        if (!(sig & SigCode32)) jitNotFlat[0]++;
        else if (!(sig & SigStack32)) jitNotFlat[1]++;
        else if (!(sig & SigProtected) || (sig & SigV86)) jitNotFlat[5]++;
        else if (!flat(DS)) jitNotFlat[2]++;
        else if (!flat(ES)) jitNotFlat[3]++;
        else jitNotFlat[4]++;
        noBlockWhy[1]++;
        return false;
    }
#endif

    Key key = { phys, eip, keyBase, sig };

    jitRuns++;

    // таблица быстрых переходов (та же, что у кода блоков): попадание — без поиска по ключу
    uint8_t* fastEntry = nullptr;

    {
        const JitState::Fast& f = jit->fast[JitFastIndex(eip)];

        // режим совместимости: код пользователя — пользовательская эпоха (общая в long mode переживает смену CR3)
        uint32_t epoch = compat ? jitUserEpoch : JitEpochFor(longMode);

        if (f.eip == eip && f.high == (longMode ? ripHigh : 0u) && f.epoch == epoch && f.cpl == ((uint32_t)cpl | (sig << 8)) && f.host)
        {
            fastEntry = f.host - (longMode && gLongEntry ? 0 : JitBodyOffset);
        }
        else if (f.eip == eip && f.high == (longMode ? ripHigh : 0u) && f.cpl == ((uint32_t)cpl | (sig << 8)) && f.host &&
            f.phys == phys && f.codeGen == jit->codeGen)
        {
            // эпоха устарела только из-за смены CR3/TLB, а RIP ведёт в тот же физический код: ячейка снова годна
            // (без поиска по таблице блоков — Windows меняет CR3 ~2400 раз в секунду)
            const_cast<JitState::Fast&>(f).epoch = epoch;
            fastEntry = f.host - (longMode && gLongEntry ? 0 : JitBodyOffset);
            jitMissWhy[1]++;
        }
        else
        {
            int why = f.eip != eip || !f.host ? 0 : (f.epoch != epoch ? 1 : (f.cpl != ((uint32_t)cpl | (sig << 8)) ? 2 : 3));
            jitMissWhy[why]++;

            // отладка (dimocli «top rips»): адреса промахов «пусто»
            if (why == 0 && (jitMissWhy[0] & 63) == 0)
            {
                jitRunRip[(jitMissWhy[0] >> 6) & 255] = ((uint64_t)ripHigh << 32) | eip;
            }
        }
    }

    JitState::Recent& recent = jit->recent[((lin * 0x9E3779B1u) >> 16 ^ sig) & (JitState::RecentSize - 1)];

    uint8_t* entry;

    // быстрый кэш, затем таблица (итераторы — только при промахе: в отладочной сборке они дорогие)
    bool found = fastEntry != nullptr || (recent.key == key && recent.generation == jit->recentGeneration);

    // At boot millions of distinct targets rapidly saturate the 64K heat
    // array. On a first visit skip both compilation and the large map lookup.
    // Explicit DIMOBOX_HEAT and the differential tests retain their old policy.
    static const int heatLevel = []()
    {
        char* v = nullptr;
        size_t len = 0;
        _dupenv_s(&v, &len, "DIMOBOX_HEAT");
        int r = v ? (int)strtol(v, nullptr, 0) : -1;
        free(v);
        return r;
    }();
    const bool startupTier = !found && heatLevel < 0 && !gJitNoTier && m.BootHleActive();
    if (startupTier && jit->FirstStartupVisit(key))
    {
        jitCold = true;
        jitColdLeft = 64;
        return false;
    }

    if (fastEntry)
    {
        entry = fastEntry;
        jitFastHits++;
    }
    else if (found)
    {
        entry = recent.entry;
    }
    else
    {
        auto* p = jit->pages.Find(page);
        uint8_t** it = p ? p->blocks.Find(key) : nullptr;
        jitMapFinds++;

        found = it != nullptr;
        entry = found ? *it : nullptr;

        if (found)
        {
            recent.key = key;
            recent.entry = entry;
            recent.generation = jit->recentGeneration;
        }
    }

    // холодный ярус: первые heatMax заходов блок выполняется интерпретатором — компиляция (~8 мкс) дороже,
    // чем один-два прохода куска кода, а загрузка Windows исполняет десятки тысяч таких кусков по одному разу.
    // Порог: DIMOBOX_HEAT (0 — выключен, перевод с первого захода). Без переменной: ярус включён только при
    // буфере кода меньше 512 МБ (в старых замерах Win10 на телефоне с 512 МБ буфера перевод с первого захода
    // был быстрее на 3% — но те замеры были до retry-стаба и других правок, проверяется снова A/B-замером).
    bool tierColdBlocks = jit->size < (512u << 20);
#if defined(__ANDROID__) && defined(__aarch64__)
    // Windows startup touches many blocks once. On a single fast core,
    // defer their translation even when the code cache has plenty of room.
    tierColdBlocks |= m.config.fastMode && m.config.cpu64 && m.cpuCount == 1;
#endif
    const int heatMax = heatLevel >= 0 ? heatLevel : (tierColdBlocks ? 1 : 0);

    if (!found && !startupTier && heatMax > 0 && !gJitNoTier)
    {
        uint32_t h = (phys * 0x9E3779B1u) ^ (eip * 0x85EBCA6Bu) ^ (longMode ? ripHigh : 0u);
        uint8_t& heat = jitHeat[(h >> 16) & 0xFFFF];

        if (heat < heatMax)
        {
            heat++;
            jitCold = true;
            jitColdLeft = 64;
            return false;
        }
    }

    if (!found)
    {
        // страница уже сбрасывалась записью в код — imm32 читать из памяти
        // отладка: DIMOBOX_DYNALL=1 — так переводится любой блок (проверка jit-test)
        static const bool dynAll = []() { char* v = nullptr; size_t len = 0; _dupenv_s(&v, &len, "DIMOBOX_DYNALL"); bool r = v != nullptr; free(v); return r; }();
        jitDynImm = !longMode && ((page < jit->resets.size() && jit->resets[page] >= 2) || dynAll);
        jitDynList.clear();

        size_t usedBefore = jit->used;

        // отладка: новый блок начинается в байтах, уже покрытых другим блоком (вход в середину)
        {
            const auto* p = jit->pages.Find(page);
            uint32_t at = phys & 0xFFF;
            if (p && ((p->codeBytes[at >> 6] >> (at & 63)) & 1)) jitCoveredCompiles++;
        }

        auto compileStart = std::chrono::steady_clock::now();
        jitCrossPage = ~0u;
        jitNoCacheBlock = false;
        entry = JitCompile(eip, lin, codeHost, sig);
        jitCompileNs += (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - compileStart).count();
        jitDynImm = false;

        if (gJitLogOn && entry && jit->used > usedBefore)
        {
            gJitLog[(uintptr_t)entry] = { (uint32_t)std::min<size_t>(jit->used - usedBefore, 65536), longMode ? (((uint64_t)ripHigh << 32) | eip) : lin };
        }
        jitCompiles++;

        // команда на стыке, вторая страница не отображена: «блока нет» не запоминать — интерпретатор поднимет #PF,
        // в следующий раз блок переведётся (раньше такая команда навсегда шла через диспетчер)
        if (!entry && jitNoCacheBlock)
        {
            jitNoCacheBlock = false;
            noBlockWhy[3]++;
            return false;
        }

        // Compile can flush the entire code cache. Reacquire the page here.
        auto& owner = jit->pages.Get(page);
        owner.blocks.Set(key, entry);

        // байты блока (хотя бы первый — и для «блока нет»)
        {
            auto& mask = owner.codeBytes;
            uint32_t from = phys & 0xFFF;
            uint32_t to = entry ? std::min<uint32_t>(std::max(jitBlockEnd, from + 1), 0x1000) : from + 1;

            MarkCode(mask, from, to);

            for (uint32_t at : jitDynList)
            {
                if ((at >> 12) == page)
                {
                    auto& dyn = jit->dynBytes[page];

                    for (uint32_t i = at & 0xFFF; i < (at & 0xFFF) + 4 && i < 0x1000; i++)
                    {
                        dyn[i >> 6] |= 1ull << (i & 63);
                    }
                }
            }
        }

        JitState::Recent& slot = jit->recent[((lin * 0x9E3779B1u) >> 16 ^ sig) & (JitState::RecentSize - 1)];

        slot.key = key;
        slot.entry = entry;
        slot.generation = jit->recentGeneration;

        // запись в эту страницу теперь идёт медленным путём и сбрасывает блоки
        if (jitCode[page] == 0)
        {
            jitCode[page] = 1;
            ForgetWriteHost(m.ram + ((size_t)page << 12));

            if (smp)
            {
                m.SmpCodePage(cpuIndex, page, true);
            }
        }

        // команда на стыке страниц, переведённая нативно: её байты на второй странице — тоже код этого блока
        if (entry && jitCrossPage != ~0u && jitCrossPage < jitCode.size())
        {
            uint32_t p2 = jitCrossPage;
            auto& second = jit->pages.Get(p2);
            second.incoming.push_back(key);
            auto& mask2 = second.codeBytes;

            MarkCode(mask2, 0, std::min<uint32_t>(jitCrossBytes, 4096));

            if (jitCode[p2] == 0)
            {
                jitCode[p2] = 1;
                ForgetWriteHost(m.ram + ((size_t)p2 << 12));

                if (smp)
                {
                    m.SmpCodePage(cpuIndex, p2, true);
                }
            }
        }

        jitCrossPage = ~0u;
    }

    if (!entry)
    {
        noBlockWhy[3]++;

        if (StepStatOn() && (phys & 0xFFF) < 0xFF0)
        {
            NoBlockOp(codeHost);
        }

        return false;
    }

    // 64 бита и плоский 32-бит (ARM64): запомнить блок для быстрых переходов из других блоков (RET, косвенные,
    // на другую страницу); «кольцо» в таблице — cpl | sig << 8
    if (!fastEntry && (longMode || IsFlat32(sig)))
    {
        JitState::Fast& f = jit->fast[JitFastIndex(eip)];

        f.eip = eip;
        f.high = longMode ? ripHigh : 0;
        f.epoch = compat ? jitUserEpoch : JitEpochFor(longMode);
        f.cpl = (uint32_t)cpl | (sig << 8);
        f.host = entry + (longMode && gLongEntry ? 0 : JitBodyOffset);
        f.phys = phys;
        f.codeGen = jit->codeGen;
    }

    // предыдущий блок вышел через ячейку на этот адрес: сцепить (тело — после пролога из 8 байт)
    if (pending && pendingTarget == eip && jitPendingCsBase == keyBase && jitPendingSig == sig && !jitStop)
    {
        uint8_t* target = entry + (longMode && gLongEntry ? 0 : JitBodyOffset);
        *pending = (uint64_t)(uintptr_t)target;

#if defined(__aarch64__)
        // ldr x16, ячейка -> b цель (в пределах ±128 МБ): переход без загрузки адреса из памяти (данные рядом с
        // кодом — промах L1D на каждом сцепленном выходе). Отладка: DIMOBOX_NODIRECTCHAIN=1
        static const bool noDirect = []() { char* v = nullptr; size_t len = 0; _dupenv_s(&v, &len, "DIMOBOX_NODIRECTCHAIN"); bool r = v != nullptr; free(v); return r; }();
        uint64_t back = pending[1];
        uint32_t* ldr = (uint32_t*)((uint8_t*)pending - back);

        // 64 бита: во втором слове ячейки — адрес горячего b (холодная часть в другом конце сегмента)
        if (!noDirect && back >= 0x10000)
        {
            uint32_t* site = (uint32_t*)(uintptr_t)back;
            int64_t rel = (int64_t)((uintptr_t)target - (uintptr_t)site);

            if ((*site & 0xFC000000u) == 0x14000000u && rel > -(1ll << 27) && rel < (1ll << 27))
            {
                *site = 0x14000000u | ((uint32_t)(rel >> 2) & 0x03FFFFFFu);
                __builtin___clear_cache((char*)site, (char*)site + 4);
            }
        }
        else if (!noDirect && back >= 8 && back < 4096 && *ldr == (0x58000010u | ((uint32_t)(back / 4) << 5)))
        {
            int64_t rel = (int64_t)((uintptr_t)target - (uintptr_t)ldr);

            if (rel > -(1ll << 27) && rel < (1ll << 27))
            {
                *ldr = 0x14000000u | ((uint32_t)(rel >> 2) & 0x03FFFFFFu);
                __builtin___clear_cache((char*)ldr, (char*)ldr + 4);
            }
        }
#endif
    }

#if defined(__ANDROID__) && defined(__aarch64__)
    // отладка: DIMOBOX_JITCHECK=<N> — первые N запусков каждого 32-битного блока сверяются с интерпретатором
    // (fork: потомок повторяет блок интерпретатором и сравнивает регистры и память возле указателей)
    static const int jitCheck = []() { char* v = nullptr; size_t len = 0; _dupenv_s(&v, &len, "DIMOBOX_JITCHECK"); int r = v ? atoi(v) : 0; free(v); return r; }();
    int checkPipe = -1;
    int checkPid = 0;
    uint32_t checkPages[10];
    int checkPageCount = 0;
    uint64_t checkPages64[20];

    // 64 бита: те же сверки, с полными регистрами и XMM (запускать вместе с DIMOBOX_NOFWD=1)
    if (jitCheck && longMode)
    {
        static std::unordered_map<uint8_t*, int> seen64;
        static const bool userOnly = []() { char* v = nullptr; size_t len = 0; _dupenv_s(&v, &len, "DIMOBOX_JITCHECK_USER"); bool b = v != nullptr; free(v); return b; }();

        if ((!userOnly || cpl == 3) && seen64[entry]++ < jitCheck)
        {
            limit = 1;

            auto addPage = [&](uint64_t a)
            {
                try
                {
                    uint64_t ph = Translate64(a, false, false) & ~0xFFFull;

                    if (ph + 4096 > m.ramSize) return;

                    for (int i = 0; i < checkPageCount; i++) if (checkPages64[i] == ph) return;
                    if (checkPageCount < 20) checkPages64[checkPageCount++] = ph;
                }
                catch (const PcFault&)
                {
                }
            };

            for (int i = 0; i < 16; i++) addPage(g[i]);
            addPage(g[ESP] - 0x100);
            addPage(g[ESP] + 0x100);

            int fds[2];

            if (pipe(fds) == 0)
            {
                fflush(stdout);
                checkPid = fork();

                if (checkPid == 0)
                {
                    close(fds[1]);
                    alarm(5);
                    JitCheckChild64(fds[0], checkPages64, checkPageCount);
                    _exit(0);
                }

                close(fds[0]);
                checkPipe = fds[1];
            }
        }
    }

    if (jitCheck && !longMode)
    {
        static std::unordered_map<uint8_t*, int> seen;

        if (seen[entry]++ < jitCheck)
        {
            limit = 1;

            // страницы гостя возле указателей: стек и все регистры
            auto addPage = [&](uint32_t a)
            {
                try
                {
                    uint64_t ph = Translate(a, false, false);

                    if (ph + 4096 > m.ramSize) return;

                    uint32_t pg = (uint32_t)ph & ~0xFFFu;

                    for (int i = 0; i < checkPageCount; i++) if (checkPages[i] == pg) return;
                    if (checkPageCount < 10) checkPages[checkPageCount++] = pg;
                }
                catch (const PcFault&)
                {
                }
            };

            for (int i = 0; i < 8; i++) addPage(r[i]);
            addPage(r[ESP] - 0x100);
            addPage(r[EBP] + 0x70);

            int fds[2];

            if (pipe(fds) == 0)
            {
                fflush(stdout);
                checkPid = fork();

                if (checkPid == 0)
                {
                    close(fds[1]);
                    alarm(5);
                    JitCheckChild(fds[0], checkPages, checkPageCount);
                    _exit(0);
                }

                close(fds[0]);
                checkPipe = fds[1];
            }
        }
    }
#endif

    // 64 бита: переходы вперёд внутри страницы бюджет не считают (ChainExit) — настоящих команд около втрое больше сосчитанных;
    // порции работы устройств и показ MIPS должны оставаться прежней длины
#if defined(__aarch64__)
    const int countScale = longMode ? 3 : 1;
#else
    const int countScale = 1;
#endif
    const int budgetStart = (limit > 1 ? limit : 1) / countScale > 0 ? (limit > 1 ? limit : 1) / countScale : 1;

    jitBudget = budgetStart;
    jitBudgetStolen = 0;
    jitStop = 0;
    jitLastSlot = nullptr;

    uint32_t result = longMode && gLongEntry ? reinterpret_cast<uint32_t(PC_JITABI*)(PcCpu*, uint8_t*)>(gLongEntry)(this, entry) :
        reinterpret_cast<uint32_t(PC_JITABI*)(PcCpu*)>(entry)(this);

    n = (int)(budgetStart - jitBudget - jitBudgetStolen) * countScale;
    jitBudgetStolen = 0;
    probeFault = false;

    {
        int why = (result & 0x10000) ? 2 : jitBudget <= 0 ? 0 : jitStop ? 1 : 4;

        if (why == 4)
        {
            bool lm = (efer & EferLma) != 0;
            const JitState::Fast& f = jit->fast[JitFastIndex(eip)];
            if (f.eip == eip && f.host && f.high == (lm ? ripHigh : 0u) && f.epoch == JitEpochFor(lm)) why = 3;
        }

        jitExitWhy[why]++;
    }

    // выход через несвязанную ячейку: свяжем её, когда блок по новому EIP будет готов
    if (jitLastSlot && !(result & 0x10000))
    {
        jitPendingSlot = jitLastSlot;
        jitPendingTarget = eip;
        jitPendingCsBase = keyBase;
        jitPendingSig = sig;
        jitPendingStamp = instructions + (uint64_t)n;
    }

    if (result & 0x10000)
    {
        // сбой: инструкция ничего не изменила — исключение с её адреса
        eip = jitFaultEip;
        startEip = eip;
        savedEsp = r[ESP];
        savedRsp64 = g[ESP];
        startRipHigh = ripHigh;
        savedFlags = eflags;

        DeliverException(jitFault);

        n++;
    }

#if defined(__ANDROID__) && defined(__aarch64__)
    if (checkPipe >= 0 && longMode)
    {
        uint64_t head[20];

        for (int i = 0; i < 16; i++) head[i] = g[i];

        head[16] = eflags;
        head[17] = ((uint64_t)ripHigh << 32) | eip;
        head[18] = (uint64_t)(n / countScale);
        head[19] = result;
        write(checkPipe, head, sizeof(head));
        write(checkPipe, xmm, sizeof(xmm));

        for (int i = 0; i < checkPageCount; i++) write(checkPipe, m.ram + checkPages64[i], 4096);

        close(checkPipe);

        int status = 0;

        waitpid(checkPid, &status, 0);
    }
    else if (checkPipe >= 0)
    {
        // потомку: регистры после блока и содержимое страниц
        uint32_t head[12];

        for (int i = 0; i < 8; i++) head[i] = r[i];

        head[8] = eflags;
        head[9] = eip;
        head[10] = (uint32_t)n;
        head[11] = result;
        write(checkPipe, head, sizeof(head));

        for (int i = 0; i < checkPageCount; i++) write(checkPipe, m.ram + checkPages[i], 4096);

        close(checkPipe);

        int status = 0;

        waitpid(checkPid, &status, 0);
    }
#endif

    return true;
}

#if defined(__ANDROID__) && defined(__aarch64__)
// потомок fork, 64 бита: повторить блок интерпретатором и сравнить регистры, XMM и память
void PcCpu::JitCheckChild64(int fd, const uint64_t* pages, int pageCount)
{
    uint64_t before[18];
    Xmm xmmBefore[16];

    for (int i = 0; i < 16; i++) before[i] = g[i];

    before[16] = eflags;
    before[17] = ((uint64_t)ripHigh << 32) | eip;
    memcpy(xmmBefore, xmm, sizeof(xmm));

    auto readAll = [&](void* p, size_t size)
    {
        size_t got = 0;

        while (got < size)
        {
            ssize_t k = read(fd, (char*)p + got, size - got);

            if (k <= 0) return false;

            got += (size_t)k;
        }

        return true;
    };

    uint64_t head[20];
    static Xmm xmmJit[16];
    static uint8_t theirs[20][4096];

    if (!readAll(head, sizeof(head)) || !readAll(xmmJit, sizeof(xmmJit))) return;

    for (int i = 0; i < pageCount; i++)
    {
        if (!readAll(theirs[i], 4096)) return;
    }

    jitEnabled = false;

    int steps = 0;

    do
    {
        try
        {
            startEip = eip;
            savedEsp = r[ESP];
            savedRsp64 = g[ESP];
            startRipHigh = ripHigh;
            savedFlags = eflags;
            Execute();
        }
        catch (const PcFault& f)
        {
            eip = startEip;
            g[ESP] = savedRsp64;
            ripHigh = startRipHigh;
            eflags = savedFlags;
            inhibitNext = false;
            DeliverException(f);
        }

        steps++;
    }
    while (steps < (int)head[18] && steps < 4096);

    uint64_t rip = ((uint64_t)ripHigh << 32) | eip;
    static const bool allFlags = []() { char* v = nullptr; size_t len = 0; _dupenv_s(&v, &len, "DIMOBOX_ALLFLAGS"); bool b = v != nullptr; free(v); return b; }();
    bool regs = rip != head[17] || (allFlags && ((eflags ^ head[16]) & 0xCC5));

    for (int i = 0; i < 16; i++) regs = regs || g[i] != head[i];

    bool vec = memcmp(xmm, xmmJit, sizeof(xmm)) != 0;
    int memDiff = -1;

    for (int i = 0; i < pageCount && memDiff < 0; i++)
    {
        if (memcmp(m.ram + pages[i], theirs[i], 4096) != 0) memDiff = i;
    }

    if (!regs && !vec && memDiff < 0) return;

    FILE* log = fopen("jitcheck.log", "a");

    if (!log) return;

    static const char* const names[16] = { "rax", "rcx", "rdx", "rbx", "rsp", "rbp", "rsi", "rdi", "r8", "r9", "r10", "r11", "r12", "r13", "r14", "r15" };

    fprintf(log, "BLOCK rip %016llX n %llu steps %d result %llX cpl %d fl %08llX ->jit %08llX interp %08X\n", (unsigned long long)before[17], (unsigned long long)head[18], steps, (unsigned long long)head[19], cpl,
        (unsigned long long)before[16], (unsigned long long)head[16], eflags);

    if (rip != head[17]) fprintf(log, "  rip jit %016llX interp %016llX\n", (unsigned long long)head[17], (unsigned long long)rip);

    for (int i = 0; i < 16; i++)
    {
        if (g[i] != head[i]) fprintf(log, "  %s before %016llX jit %016llX interp %016llX\n", names[i], (unsigned long long)before[i], (unsigned long long)head[i], (unsigned long long)g[i]);
    }

    for (int i = 0; i < 16; i++)
    {
        if (memcmp(&xmm[i], &xmmJit[i], sizeof(Xmm)) != 0)
        {
            uint64_t a[2], b[2], c[2];

            memcpy(a, &xmmBefore[i], 16);
            memcpy(b, &xmmJit[i], 16);
            memcpy(c, &xmm[i], 16);
            fprintf(log, "  xmm%d before %016llX%016llX jit %016llX%016llX interp %016llX%016llX\n", i, (unsigned long long)a[1], (unsigned long long)a[0], (unsigned long long)b[1], (unsigned long long)b[0], (unsigned long long)c[1], (unsigned long long)c[0]);
        }
    }

    if (memDiff >= 0)
    {
        const uint8_t* ours = m.ram + pages[memDiff];
        int shown = 0;

        for (int k = 0; k < 4096 && shown < 12; k++)
        {
            if (ours[k] != theirs[memDiff][k])
            {
                fprintf(log, "  mem %09llX: jit %02X interp %02X\n", (unsigned long long)(pages[memDiff] + k), theirs[memDiff][k], ours[k]);
                shown++;
            }
        }
    }

    fprintf(log, "  code:");

    try
    {
        for (uint32_t k = 0; k < 48; k++)
        {
            uint64_t ph = Translate64(before[17] + k, false, false);
            fprintf(log, " %02X", ph < m.ramSize ? m.ram[ph] : 0);
        }
    }
    catch (const PcFault&)
    {
    }

    fprintf(log, "\n");
    fclose(log);
}

// потомок fork: память и регистры — как до блока. Выполнить блок интерпретатором и сравнить с тем, что сделал JIT
void PcCpu::JitCheckChild(int fd, const uint32_t* pages, int pageCount)
{
    uint32_t before[10];

    for (int i = 0; i < 8; i++) before[i] = r[i];

    before[8] = eflags;
    before[9] = eip;

    uint32_t head[12];
    size_t got = 0;

    while (got < sizeof(head))
    {
        ssize_t k = read(fd, (char*)head + got, sizeof(head) - got);

        if (k <= 0) return;

        got += (size_t)k;
    }

    static uint8_t theirs[10][4096];

    for (int i = 0; i < pageCount; i++)
    {
        got = 0;

        while (got < 4096)
        {
            ssize_t k = read(fd, theirs[i] + got, 4096 - got);

            if (k <= 0) return;

            got += (size_t)k;
        }
    }

    const uint32_t startAt = eip;
    jitEnabled = false;

    int steps = 0;

    do
    {
        try
        {
            startEip = eip;
            savedEsp = r[ESP];
            savedRsp64 = g[ESP];
            startRipHigh = ripHigh;
            savedFlags = eflags;

            if (!seg[CS].big || !Fast32())
            {
                Execute();
            }
        }
        catch (const PcFault& f)
        {
            eip = startEip;
            g[ESP] = savedRsp64;
            ripHigh = startRipHigh;
            eflags = savedFlags;
            inhibitNext = false;
            DeliverException(f);
        }

        steps++;
    }
    while (steps < (int)head[10] && steps < 4096);

    const uint32_t flagMask = 0xCD5 & ~0x10u;     // CF PF ZF SF DF OF
    static const bool allFlags = []() { char* v = nullptr; size_t len = 0; _dupenv_s(&v, &len, "DIMOBOX_ALLFLAGS"); bool b = v != nullptr; free(v); return b; }();
    bool bad = eip != head[9] || (allFlags && ((eflags ^ head[8]) & flagMask));

    for (int i = 0; i < 8; i++) bad = bad || r[i] != head[i];

    int memDiff = -1;

    for (int i = 0; i < pageCount && memDiff < 0; i++)
    {
        if (memcmp(m.ram + pages[i], theirs[i], 4096) != 0) memDiff = i;
    }

    if (!bad && memDiff < 0) return;

    FILE* log = fopen("jitcheck.log", "a");

    if (!log) return;

    fprintf(log, "BLOCK cs:eip %04X:%08X n %u steps %d result %X cpl %d\n", seg[CS].sel, startAt, head[10], steps, head[11], cpl);
    fprintf(log, "  before eax %08X ecx %08X edx %08X ebx %08X esp %08X ebp %08X esi %08X edi %08X fl %08X\n", before[0], before[1], before[2], before[3], before[4], before[5], before[6], before[7], before[8]);
    fprintf(log, "  jit    eax %08X ecx %08X edx %08X ebx %08X esp %08X ebp %08X esi %08X edi %08X fl %08X eip %08X\n", head[0], head[1], head[2], head[3], head[4], head[5], head[6], head[7], head[8], head[9]);
    fprintf(log, "  interp eax %08X ecx %08X edx %08X ebx %08X esp %08X ebp %08X esi %08X edi %08X fl %08X eip %08X\n", r[0], r[1], r[2], r[3], r[4], r[5], r[6], r[7], eflags, eip);

    if (memDiff >= 0)
    {
        const uint8_t* ours = m.ram + pages[memDiff];
        int shown = 0;

        for (int k = 0; k < 4096 && shown < 12; k++)
        {
            if (ours[k] != theirs[memDiff][k])
            {
                fprintf(log, "  mem %08X: jit %02X interp %02X\n", pages[memDiff] + k, theirs[memDiff][k], ours[k]);
                shown++;
            }
        }
    }

    // код блока
    eip = startAt;
    fprintf(log, "  code:");

    try
    {
        for (uint32_t k = 0; k < 48; k++)
        {
            uint64_t ph = Translate(seg[CS].base + startAt + k, false, false);
            fprintf(log, " %02X", ph < m.ramSize ? m.ram[ph] : 0);
        }
    }
    catch (const PcFault&)
    {
    }

    fprintf(log, "\n");
    fclose(log);
}
#endif



// ============================================================
// Перевод блока
// ============================================================

#if defined(__aarch64__)
#include "PcJitA64.inc"
#else
uint8_t* PcCpu::JitCompile(uint32_t startEip, uint32_t lin, const uint8_t* code, uint32_t sig)
{
    // SMP: общие static генератора — переводят процессоры по очереди
    static std::mutex compileLock;
    std::unique_lock<std::mutex> compileGuard(compileLock, std::defer_lock);

    if (smp)
    {
        compileGuard.lock();
    }

    Asm a;

    auto off = [&](const void* p) { return (int32_t)((const uint8_t*)p - (const uint8_t*)this); };

    a.gOff = off(&g[0]);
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

    for (int s = 0; s < 6; s++)
    {
        a.segBaseOff[s] = off(&seg[s].base);
        a.segLoOff[s] = off(&seg[s].lo);
        a.segHiOff[s] = off(&seg[s].hi);
        a.segReadOff[s] = off(&seg[s].readable);
        a.segWriteOff[s] = off(&seg[s].writable);
        a.segValidOff[s] = off(&seg[s].valid);
    }

    const void* step = (const void*)&PcCpu::JitStep;

    bool code16 = !(sig & SigCode32);
    bool stack32 = (sig & SigStack32) != 0;

    a.flat = (sig & SigFlat) != 0;

    // пролог: push rbx; sub rsp, 32; mov rbx, rcx (8 байт — сцепленные блоки входят сразу за ним)
    a.Bytes({ 0x53, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x89, 0xCB });

    uint32_t csBase = lin - startEip;
    uint32_t pageStart = lin & ~0xFFFu;
    uint32_t pos = lin & 0xFFF;
    uint32_t count = 0;
    bool ended = false;

    // плоский 32-битный код: переходы на другую страницу и косвенные — через таблицу быстрых переходов
    const bool fastExits = sig == (SigCode32 | SigStack32 | SigProtected | SigFlat);

    auto exitReg = [&](uint32_t n)
    {
        if (fastExits) a.LookupExit(n, sig);
        else a.Exit(n);
    };

    // переход на известный адрес: в той же линейной странице — со сцеплением блоков
    auto exitTo = [&](uint32_t target, uint32_t n)
    {
        if (((csBase + target) & ~0xFFFu) == pageStart)
        {
            a.ChainExit(target, n);
        }
        else if (fastExits)
        {
            a.StoreImm32(a.eipOff, target);
            a.LookupExit(n, sig);
        }
        else
        {
            a.ExitAt(target, n);
        }
    };

    // хвост страницы: можно, если вся команда в ней (длину смотрим по байтам; за страницей — ОЗУ, читать безопасно)
    size_t tailHost = (size_t)(code - m.ram) + (0x1000 - (lin & 0xFFF));
    bool tailReadable = code >= m.ram && tailHost + 16 <= m.ramSize;

    while (!ended && count < 48)
    {
        if (pos + 15 > 0x1000)
        {
            uint32_t length = 0;

            if (!tailReadable || !SafeLength(code + (pos - (lin & 0xFFF)), length, code16) || length == 0 || pos + length > 0x1000)
            {
                break;
            }
        }

        // 16-битный IP не должен переполниться внутри блока
        if (code16 && startEip + (pos - (lin & 0xFFF)) + 15 > 0xFFFF)
        {
            break;
        }

        const uint8_t* start = code + (pos - (lin & 0xFFF));
        uint32_t ip = startEip + (pos - (lin & 0xFFF));
        uint32_t n = count;

        // ---- префиксы ----
        bool op16 = code16;
        bool ad16 = code16;
        int segOverride = -1;
        bool rep = false;
        uint32_t k = 0;
        bool lockPrefix = false;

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
            else if (b == 0xF0) lockPrefix = true;
            else if (b == 0xF2 || b == 0xF3) rep = true;
            else break;
        }

        const uint8_t* p = start + k;
        uint8_t op = p[0];
        int os = op16 ? 16 : 32;
        uint32_t iz = op16 ? 2 : 4;
        uint32_t ipMask = op16 ? 0xFFFFu : 0xFFFFFFFFu;

        Operand o;
        int reg = 0;
        uint32_t len = 0;
        // F2/F3 важны только для строковых инструкций и расширений 0F
        bool supported = !rep || (op != 0x0F && !(op >= 0xA4 && op <= 0xAF) && !(op >= 0x6C && op <= 0x6F));

        // SMP: LOCK и XCHG с памятью — атомарно в интерпретаторе
        if (smp && (lockPrefix || ((op == 0x86 || op == 0x87) && (p[1] >> 6) != 3)))
        {
            supported = false;
        }
        bool endsBlock = false;

        std::vector<size_t> fail;

        auto imm = [&](const uint8_t* q, uint32_t bytes) -> uint32_t
        {
            if (bytes == 1) return q[0];
            if (bytes == 2) return (uint32_t)(q[0] | (q[1] << 8));

            uint32_t v;
            std::memcpy(&v, q, 4);
            return v;
        };

        auto segOf = [&](const Operand& x) { return segOverride >= 0 ? segOverride : x.seg; };

        // r/m -> EAX (память: R11 — указатель, write — кэш записи для чтения-изменения-записи)
        auto loadE = [&](int bits, bool write)
        {
            if (o.isReg)
            {
                a.LoadReg(0, o.reg, bits);
                return;
            }

            a.Pointer(o, segOf(o), bits / 8, write, fail);
            a.LoadHost(0, bits);
        };

        // EAX -> r/m (R11 уже указывает на операнд)
        auto storeE = [&](int bits)
        {
            if (o.isReg)
            {
                a.StoreReg(o.reg, 0, bits);
            }
            else
            {
                a.StoreHost(0, bits);
            }
        };

        // EAX <op> ECX, флаги хоста -> R9
        auto alu = [&](int aluOp, int bits)
        {
            if (aluOp == 2 || aluOp == 3)
            {
                a.GuestCarry();
            }

            if (bits == 16)
            {
                a.Byte(0x66);
            }

            a.Bytes({ (uint8_t)((aluOp << 3) | (bits == 8 ? 0 : 1)), 0xC8 });
            a.CaptureFlags();
        };

        auto aluFlags = [&](int aluOp) { return (aluOp == 1 || aluOp == 4 || aluOp == 6) ? Logic : Arith; };

        // стек: значение в ECX (bits) -> [SS:SP - bits/8], затем SP; сбой — откат
        auto push = [&](int bits)
        {
            a.Mem({ 0x8B }, 2, a.Reg32(ESP));
            a.Bytes({ 0x83, 0xEA, (uint8_t)(bits / 8) });                  // sub edx, bytes

            if (!stack32)
            {
                a.Bytes({ 0x81, 0xE2 }); a.Dword(0xFFFF);
            }

            a.Bytes({ 0x41, 0x89, 0xD0 });                                 // mov r8d, edx: новый SP
            if (!a.flat) a.Segment(SS, bits / 8, true, fail);
            a.Host(true, bits / 8, fail);
            a.StoreHost(1, bits);

            if (stack32)
            {
                a.Bytes({ 0x44, 0x89, 0x83 }); a.Dword((uint32_t)a.Reg32(ESP));          // mov [esp], r8d
            }
            else
            {
                a.Bytes({ 0x66, 0x44, 0x89, 0x83 }); a.Dword((uint32_t)a.Reg32(ESP));    // mov [sp], r8w
            }
        };

        // [SS:SP] -> EAX (bits); новый SP (+ extra) в R8D — записать после проверок: commitPop
        auto pop = [&](int bits, uint32_t extra)
        {
            a.Mem({ 0x8B }, 2, a.Reg32(ESP));

            if (!stack32)
            {
                a.Bytes({ 0x81, 0xE2 }); a.Dword(0xFFFF);
            }

            a.Bytes({ 0x41, 0x89, 0xD0 });                                 // mov r8d, edx
            a.Bytes({ 0x41, 0x81, 0xC0 }); a.Dword((uint32_t)(bits / 8) + extra);    // add r8d, bytes + extra
            if (!a.flat) a.Segment(SS, bits / 8, false, fail);
            a.Host(false, bits / 8, fail);
            a.LoadHost(0, bits);
        };

        auto commitPop = [&]()
        {
            if (stack32)
            {
                a.Bytes({ 0x44, 0x89, 0x83 }); a.Dword((uint32_t)a.Reg32(ESP));
            }
            else
            {
                a.Bytes({ 0x66, 0x44, 0x89, 0x83 }); a.Dword((uint32_t)a.Reg32(ESP));
            }
        };

        // цель перехода (константа) в пределах CS, иначе — откат (интерпретатор выдаст #GP)
        auto checkTarget = [&](uint32_t target)
        {
            a.Mem({ 0x81 }, 7, off(&seg[CS].hi)); a.Dword(target);   // cmp dword [cs.hi], target
            fail.push_back(a.Jump({ 0x0F, 0x82 }));                  // jb
        };

        auto checkTargetEax = [&]()
        {
            a.Mem({ 0x3B }, 0, off(&seg[CS].hi));                    // cmp eax, [cs.hi]
            fail.push_back(a.Jump({ 0x0F, 0x87 }));                  // ja
        };

        // реальный режим и V86: сегментный регистр s = AX (как LoadSegReal; защищённый режим — интерпретатором)
        bool realSegments = !(sig & SigProtected) || (sig & SigV86);

        auto loadSegReal = [&](int s)
        {
            a.Mem({ 0x66, 0x89 }, 0, off(&seg[s].sel));
            a.Bytes({ 0xC1, 0xE0, 0x04 });                          // shl eax, 4
            a.Mem({ 0x89 }, 0, off(&seg[s].base));
            a.Mem({ 0xC6 }, 0, off(&seg[s].code64)); a.Byte(0);
            a.Mem({ 0xC6 }, 0, off(&seg[s].valid)); a.Byte(1);
            a.Mem({ 0xC6 }, 0, off(&seg[s].readable)); a.Byte(1);
            a.Mem({ 0xC6 }, 0, off(&seg[s].writable)); a.Byte(1);

            if (sig & SigV86)
            {
                a.StoreImm32(off(&seg[s].limit), 0xFFFF);
                a.Mem({ 0xC6 }, 0, off(&seg[s].access)); a.Byte(0xF3);
                a.Mem({ 0xC6 }, 0, off(&seg[s].big)); a.Byte(0);
            }

            a.StoreImm32(off(&seg[s].lo), 0);
            a.Mem({ 0x8B }, 0, off(&seg[s].limit));
            a.Mem({ 0x89 }, 0, off(&seg[s].hi));
        };

        // EAX * ECX -> регистр dst: CF, OF от умножения, SF ZF PF по результату (как интерпретатор)
        auto imulFlags = [&](int dst)
        {
            if (os == 16) a.Byte(0x66);
            a.Bytes({ 0x0F, 0xAF, 0xC1 });                           // imul eax, ecx
            a.CaptureFlags();
            a.Bytes({ 0x41, 0x81, 0xE1 }); a.Dword(0x801);           // and r9d, CF|OF
            if (os == 16) a.Byte(0x66);
            a.Bytes({ 0x85, 0xC0 });                                 // test eax, eax
            a.Bytes({ 0x9C, 0x41, 0x5A });                           // pushfq; pop r10
            a.Bytes({ 0x41, 0x81, 0xE2 }); a.Dword(0xC4);            // and r10d, SF|ZF|PF
            a.Bytes({ 0x45, 0x09, 0xD1 });                           // or r9d, r10d
            a.StoreReg(dst, 0, os);
            a.MergeFlags(0x8C5, 0x8C5);
        };

        // сдвиг или вращение r/m (группа 2): sop — поле reg, счёт — CL или константа
        auto shiftOp = [&](int bits, int sop, bool countCl, uint32_t count)
        {
            if (sop == 6)
            {
                sop = 4;
            }

            loadE(bits, true);

            if (countCl)
            {
                a.LoadReg(1, ECX, 8);
            }
            else
            {
                a.MovImm(1, count);
            }

            // OF при счёте больше 1 у x86 «не определён», и процессоры хоста ставят его по-разному: считаем, как
            // интерпретатор (и ARM64 JIT). SHR, RCR — по исходному значению: R10 до сдвига
            uint8_t top = (uint8_t)(bits - 1);

            if (sop == 5 || sop == 3)
            {
                a.Bytes({ 0x41, 0x89, 0xC2, 0x41, 0xC1, 0xEA, top });         // mov r10d, eax; shr r10d, top
                if (sop == 3) { a.Bytes({ 0x44, 0x33, 0x93 }); a.Dword((uint32_t)a.eflagsOff); }      // xor r10d, [eflags] (CF до сдвига)
                a.Bytes({ 0x41, 0x83, 0xE2, 0x01 });                           // and r10d, 1
            }

            if (sop == 2 || sop == 3)
            {
                a.GuestCarry();
            }

            if (bits == 16) a.Byte(0x66);
            a.Bytes({ (uint8_t)(bits == 8 ? 0xD2 : 0xD3), (uint8_t)(0xC0 | (sop << 3)) });
            a.CaptureFlags();

            if (sop == 0 || sop == 2 || sop == 4)
            {
                // ROL, RCL, SHL: OF = старший бит результата ^ CF
                a.Bytes({ 0x41, 0x89, 0xC2, 0x41, 0xC1, 0xEA, top });         // mov r10d, eax; shr r10d, top
                a.Bytes({ 0x45, 0x31, 0xCA, 0x41, 0x83, 0xE2, 0x01 });         // xor r10d, r9d; and r10d, 1
            }
            else if (sop == 1)
            {
                // ROR: OF = бит top ^ бит top-1 результата
                a.Bytes({ 0x41, 0x89, 0xC2, 0x41, 0xC1, 0xEA, (uint8_t)(top - 1) });
                a.Bytes({ 0x41, 0x83, 0xE2, 0x03, 0x41, 0x83, 0xC2, 0x01, 0x41, 0xD1, 0xEA, 0x41, 0x83, 0xE2, 0x01 });
            }
            else if (sop == 7)
            {
                a.Bytes({ 0x45, 0x31, 0xD2 });                                 // SAR: OF = 0
            }

            a.Bytes({ 0x41, 0x81, 0xE1, 0xFF, 0xF7, 0xFF, 0xFF });             // and r9d, ~800h
            a.Bytes({ 0x41, 0xC1, 0xE2, 0x0B, 0x45, 0x09, 0xD1 });             // shl r10d, 11; or r9d, r10d
            storeE(bits);

            // счёт 0 — флаги не меняются
            size_t zero = 0;

            if (countCl)
            {
                a.Bytes({ 0xF6, 0xC1, 0x1F });                      // test cl, 1Fh
                zero = a.Jump({ 0x0F, 0x84 });
            }

            uint32_t mask = sop < 4 ? 0x801u : 0x8C5u;

            a.MergeFlags(mask, mask);

            if (countCl)
            {
                a.Patch(zero);
            }
        };

        if (supported && op < 0x40 && (op & 7) < 6 && op != 0x0F && op != 0x26 && op != 0x2E && op != 0x36 && op != 0x3E)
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
                alu(aluOp, bits);
                if (aluOp != 7) storeE(bits);
                a.MergeFlags(aluOp == 7 ? Arith : aluFlags(aluOp), Arith);
                break;

            case 2:
            case 3:
                len = 1 + Decode(p + 1, o, reg, ad16);
                loadE(bits, false);
                a.Bytes({ 0x89, 0xC1 });                   // mov ecx, eax
                a.LoadReg(0, reg, bits);
                alu(aluOp, bits);
                if (aluOp != 7) a.StoreReg(reg, 0, bits);
                a.MergeFlags(aluOp == 7 ? Arith : aluFlags(aluOp), Arith);
                break;

            case 4:
                len = 2;
                a.LoadReg(0, 0, 8);
                a.MovImm(1, p[1]);
                alu(aluOp, 8);
                if (aluOp != 7) a.StoreReg(0, 0, 8);
                a.MergeFlags(aluOp == 7 ? Arith : aluFlags(aluOp), Arith);
                break;

            default:
                len = 1 + iz;
                a.LoadReg(0, EAX, os);
                a.MovImm(1, imm(p + 1, iz));
                alu(aluOp, os);
                if (aluOp != 7) a.StoreReg(EAX, 0, os);
                a.MergeFlags(aluOp == 7 ? Arith : aluFlags(aluOp), Arith);
                break;
            }
        }
        else if (supported)
        {
            switch (op)
            {
            case 0x40: case 0x41: case 0x42: case 0x43:
            case 0x44: case 0x45: case 0x46: case 0x47:
            case 0x48: case 0x49: case 0x4A: case 0x4B:
            case 0x4C: case 0x4D: case 0x4E: case 0x4F:
                len = 1;
                a.LoadReg(0, op & 7, os);
                if (os == 16) a.Byte(0x66);
                a.Bytes({ 0xFF, (uint8_t)(op < 0x48 ? 0xC0 : 0xC8) });
                a.CaptureFlags();
                a.StoreReg(op & 7, 0, os);
                a.MergeFlags(NoCarry, NoCarry);
                break;

            case 0x50: case 0x51: case 0x52: case 0x53:
            case 0x54: case 0x55: case 0x56: case 0x57:
                len = 1;
                a.LoadReg(1, op & 7, os);
                push(os);
                break;

            case 0x58: case 0x59: case 0x5A: case 0x5B:
            case 0x5C: case 0x5D: case 0x5E: case 0x5F:
                len = 1;
                pop(os, 0);
                commitPop();
                a.StoreReg(op & 7, 0, os);
                break;

            case 0x68:
            case 0x6A:
                len = op == 0x68 ? 1 + iz : 2;
                a.MovImm(1, op == 0x68 ? imm(p + 1, iz) : (uint32_t)(int32_t)(int8_t)p[1]);
                push(os);
                break;

            case 0x70: case 0x71: case 0x72: case 0x73:
            case 0x74: case 0x75: case 0x76: case 0x77:
            case 0x78: case 0x79: case 0x7A: case 0x7B:
            case 0x7C: case 0x7D: case 0x7E: case 0x7F:
            {
                len = 2;
                uint32_t next = ip + k + 2;
                uint32_t target = (next + (uint32_t)(int32_t)(int8_t)p[1]) & ipMask;

                checkTarget(target);
                a.LoadGuestFlags();
                size_t taken = a.Jump({ 0x0F, (uint8_t)(0x80 | (op & 0x0F)) });
                exitTo(next, n + 1);
                a.Patch(taken);
                exitTo(target, n + 1);
                endsBlock = true;
                break;
            }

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

                if (op == 0x81 && iz == 4 && jitDynImm && p + len - 4 >= m.ram && p + len <= m.ram + m.ramSize)
                {
                    // mov rcx, адрес imm32 в ОЗУ гостя; mov ecx, [rcx]
                    uint64_t at = (uint64_t)(uintptr_t)(p + len - 4);
                    a.Bytes({ 0x48, 0xB9 });
                    for (int k = 0; k < 8; k++) a.Byte((uint8_t)(at >> (8 * k)));
                    a.Bytes({ 0x8B, 0x09 });
                    jitDynList.push_back((uint32_t)(p + len - 4 - m.ram));
                }
                else
                {
                    a.MovImm(1, value);
                }

                alu(reg, bits);
                if (reg != 7) storeE(bits);
                a.MergeFlags(reg == 7 ? Arith : aluFlags(reg), Arith);
                break;
            }

            case 0x84:
            case 0x85:
            {
                int bits = op == 0x85 ? os : 8;
                len = 1 + Decode(p + 1, o, reg, ad16);
                loadE(bits, false);
                a.LoadReg(1, reg, bits);
                if (bits == 16) a.Byte(0x66);
                a.Bytes({ (uint8_t)(bits == 8 ? 0x84 : 0x85), 0xC8 });
                a.CaptureFlags();
                a.MergeFlags(Logic, Arith);
                break;
            }

            case 0xA8:
            case 0xA9:
            {
                int bits = op == 0xA9 ? os : 8;
                len = 1 + (bits == 8 ? 1 : iz);
                a.LoadReg(0, EAX, bits);
                a.MovImm(1, imm(p + 1, bits == 8 ? 1 : iz));
                if (bits == 16) a.Byte(0x66);
                a.Bytes({ (uint8_t)(bits == 8 ? 0x84 : 0x85), 0xC8 });
                a.CaptureFlags();
                a.MergeFlags(Logic, Arith);
                break;
            }

            case 0x88:
            case 0x89:
            {
                int bits = op == 0x89 ? os : 8;
                len = 1 + Decode(p + 1, o, reg, ad16);
                a.LoadReg(0, reg, bits);

                if (!o.isReg)
                {
                    a.Pointer(o, segOf(o), bits / 8, true, fail);
                }

                storeE(bits);
                break;
            }

            case 0x8A:
            case 0x8B:
            {
                int bits = op == 0x8B ? os : 8;
                len = 1 + Decode(p + 1, o, reg, ad16);
                loadE(bits, false);
                a.StoreReg(reg, 0, bits);
                break;
            }

            case 0x8D:
                len = 1 + Decode(p + 1, o, reg, ad16);

                if (o.isReg)
                {
                    supported = false;
                    break;
                }

                a.Offset(o);
                a.StoreReg(reg, 2, os);
                break;

            case 0x90:
                len = 1;
                break;

            case 0x98:                                     // CBW / CWDE
                len = 1;

                if (op16)
                {
                    a.Mem({ 0x0F, 0xBE }, 0, a.Reg8(0));    // movsx eax, byte [al]
                    a.StoreReg(EAX, 0, 16);
                }
                else
                {
                    a.Mem({ 0x0F, 0xBF }, 0, a.Reg32(EAX));  // movsx eax, word [ax]
                    a.StoreReg(EAX, 0, 32);
                }
                break;

            case 0x99:                                     // CWD / CDQ
                len = 1;

                if (op16)
                {
                    a.Mem({ 0x0F, 0xBF }, 0, a.Reg32(EAX));
                    a.Bytes({ 0xC1, 0xF8, 0x1F });          // sar eax, 31
                    a.StoreReg(EDX, 0, 16);
                }
                else
                {
                    a.LoadReg(0, EAX, 32);
                    a.Byte(0x99);
                    a.StoreReg(EDX, 2, 32);
                }
                break;

            case 0xA0: case 0xA1: case 0xA2: case 0xA3:
            {
                int bits = (op & 1) ? os : 8;
                uint32_t abytes = ad16 ? 2 : 4;
                len = 1 + abytes;

                Operand m;
                m.ad16 = ad16;
                m.disp = (int32_t)imm(p + 1, abytes);
                m.seg = DS;
                o = m;

                if (op <= 0xA1)
                {
                    a.Pointer(o, segOf(o), bits / 8, false, fail);
                    a.LoadHost(0, bits);
                    a.StoreReg(EAX, 0, bits);
                }
                else
                {
                    a.LoadReg(0, EAX, bits);
                    a.Pointer(o, segOf(o), bits / 8, true, fail);
                    a.StoreHost(0, bits);
                }
                break;
            }

            case 0xB0: case 0xB1: case 0xB2: case 0xB3:
            case 0xB4: case 0xB5: case 0xB6: case 0xB7:
                len = 2;
                a.MovImm(0, p[1]);
                a.StoreReg(op & 7, 0, 8);
                break;

            case 0xB8: case 0xB9: case 0xBA: case 0xBB:
            case 0xBC: case 0xBD: case 0xBE: case 0xBF:
                len = 1 + iz;
                a.MovImm(0, imm(p + 1, iz));
                a.StoreReg(op & 7, 0, os);
                break;

            case 0xC2:
            case 0xC3:
            {
                uint32_t extra = op == 0xC2 ? imm(p + 1, 2) : 0;
                len = op == 0xC2 ? 3 : 1;
                pop(os, extra);
                checkTargetEax();
                commitPop();
                a.Mem({ 0x89 }, 0, a.eipOff);
                exitReg(n + 1);
                endsBlock = true;
                break;
            }

            case 0xC6:
            case 0xC7:
            {
                int bits = op == 0xC7 ? os : 8;
                len = 1 + Decode(p + 1, o, reg, ad16);

                if (reg != 0)
                {
                    supported = false;
                    break;
                }

                uint32_t ib = bits == 8 ? 1 : iz;
                uint32_t value = imm(p + len, ib);
                len += ib;

                a.MovImm(0, value);

                if (!o.isReg)
                {
                    a.Pointer(o, segOf(o), bits / 8, true, fail);
                }

                storeE(bits);
                break;
            }

            case 0xE8:
            {
                len = 1 + iz;
                uint32_t next = (ip + k + len) & ipMask;
                uint32_t target = (next + imm(p + 1, iz)) & ipMask;

                checkTarget(target);
                a.MovImm(1, next);
                push(os);
                exitTo(target, n + 1);
                endsBlock = true;
                break;
            }

            case 0xE9:
            case 0xEB:
            {
                uint32_t d = op == 0xE9 ? imm(p + 1, iz) : (uint32_t)(int32_t)(int8_t)p[1];

                if (op == 0xE9 && op16)
                {
                    d = (uint32_t)(int32_t)(int16_t)d;
                }

                len = op == 0xE9 ? 1 + iz : 2;
                uint32_t target = (ip + k + len + d) & ipMask;

                checkTarget(target);
                exitTo(target, n + 1);
                endsBlock = true;
                break;
            }

            case 0xF6:
            case 0xF7:
            {
                int bits = op == 0xF7 ? os : 8;
                len = 1 + Decode(p + 1, o, reg, ad16);

                if (reg == 0)
                {
                    uint32_t ib = bits == 8 ? 1 : iz;
                    uint32_t value = imm(p + len, ib);
                    len += ib;

                    loadE(bits, false);
                    a.MovImm(1, value);
                    if (bits == 16) a.Byte(0x66);
                    a.Bytes({ (uint8_t)(bits == 8 ? 0x84 : 0x85), 0xC8 });
                    a.CaptureFlags();
                    a.MergeFlags(Logic, Arith);
                }
                else if (reg == 2)
                {
                    loadE(bits, true);
                    a.Bytes({ 0xF7, 0xD0 });                // not eax (флаги не меняются)
                    storeE(bits);
                }
                else if (reg == 3)
                {
                    loadE(bits, true);
                    if (bits == 16) a.Byte(0x66);
                    a.Bytes({ (uint8_t)(bits == 8 ? 0xF6 : 0xF7), 0xD8 });      // neg
                    a.CaptureFlags();
                    storeE(bits);
                    a.MergeFlags(Arith, Arith);
                }
                else
                {
                    supported = false;
                }
                break;
            }

            case 0xFE:
            case 0xFF:
            {
                int bits = op == 0xFE ? 8 : os;
                len = 1 + Decode(p + 1, o, reg, ad16);

                if (reg == 0 || reg == 1)
                {
                    loadE(bits, true);
                    if (bits == 16) a.Byte(0x66);
                    a.Bytes({ (uint8_t)(bits == 8 ? 0xFE : 0xFF), (uint8_t)(reg == 0 ? 0xC0 : 0xC8) });
                    a.CaptureFlags();
                    storeE(bits);
                    a.MergeFlags(NoCarry, NoCarry);
                }
                else if (op == 0xFF && reg == 2)
                {
                    // CALL r/m: цель сразу в EIP (при откате интерпретатор начнёт с этой же инструкции)
                    loadE(os, false);
                    checkTargetEax();
                    a.Mem({ 0x89 }, 0, a.eipOff);
                    a.MovImm(1, ip + k + len);
                    push(os);
                    exitReg(n + 1);
                    endsBlock = true;
                }
                else if (op == 0xFF && reg == 4)
                {
                    loadE(os, false);
                    checkTargetEax();
                    a.Mem({ 0x89 }, 0, a.eipOff);
                    exitReg(n + 1);
                    endsBlock = true;
                }
                else if (op == 0xFF && reg == 6)
                {
                    loadE(os, false);
                    a.Bytes({ 0x89, 0xC1 });
                    push(os);
                }
                else
                {
                    supported = false;
                }
                break;
            }

            case 0x06: case 0x0E: case 0x16: case 0x1E:            // PUSH сегмент
                len = 1;
                a.Mem({ 0x0F, 0xB7 }, 1, off(&seg[op >> 3].sel));
                push(os);
                break;

            case 0x07:
            case 0x1F:                                               // POP ES, DS
                if (!realSegments)
                {
                    supported = false;
                    break;
                }

                len = 1;
                pop(os, 0);
                commitPop();
                a.Bytes({ 0x0F, 0xB7, 0xC0 });                       // movzx eax, ax
                loadSegReal(op >> 3);
                break;

            case 0x8C:                                               // MOV r/m, Sreg
                len = 1 + Decode(p + 1, o, reg, ad16);

                if (reg > 5)
                {
                    supported = false;
                    break;
                }

                if (!o.isReg)
                {
                    a.Pointer(o, segOf(o), 2, true, fail);
                }

                a.Mem({ 0x0F, 0xB7 }, 0, off(&seg[reg].sel));

                if (o.isReg)
                {
                    a.StoreReg(o.reg, 0, os);
                }
                else
                {
                    a.StoreHost(0, 16);
                }
                break;

            case 0x8E:                                               // MOV Sreg, r/m (не CS и не SS)
                len = 1 + Decode(p + 1, o, reg, ad16);

                if (!realSegments || !(reg == 0 || reg == 3 || reg == 4 || reg == 5))
                {
                    supported = false;
                    break;
                }

                loadE(16, false);
                loadSegReal(reg);
                break;

            case 0x86:
            case 0x87:                                               // XCHG r/m, r
            {
                int bits = op == 0x87 ? os : 8;
                len = 1 + Decode(p + 1, o, reg, ad16);
                loadE(bits, true);
                a.LoadReg(1, reg, bits);
                a.StoreReg(reg, 0, bits);

                if (o.isReg)
                {
                    a.StoreReg(o.reg, 1, bits);
                }
                else
                {
                    a.StoreHost(1, bits);
                }
                break;
            }

            case 0x91: case 0x92: case 0x93: case 0x94: case 0x95: case 0x96: case 0x97:
                len = 1;
                a.LoadReg(0, EAX, os);
                a.LoadReg(1, op & 7, os);
                a.StoreReg(EAX, 1, os);
                a.StoreReg(op & 7, 0, os);
                break;

            case 0xF5: case 0xF8: case 0xF9: case 0xFC: case 0xFD:  // CMC CLC STC CLD STD
                len = 1;

                if (op == 0xF5) { a.Mem({ 0x81 }, 6, a.eflagsOff); a.Dword(1); }
                else if (op == 0xF8) { a.Mem({ 0x81 }, 4, a.eflagsOff); a.Dword(~1u); }
                else if (op == 0xF9) { a.Mem({ 0x81 }, 1, a.eflagsOff); a.Dword(1); }
                else if (op == 0xFC) { a.Mem({ 0x81 }, 4, a.eflagsOff); a.Dword(~0x400u); }
                else { a.Mem({ 0x81 }, 1, a.eflagsOff); a.Dword(0x400); }
                break;

            case 0xC0: case 0xC1: case 0xD0: case 0xD1: case 0xD2: case 0xD3:
            {
                int bits = (op & 1) ? os : 8;
                len = 1 + Decode(p + 1, o, reg, ad16);

                if (op == 0xC0 || op == 0xC1)
                {
                    uint32_t count = p[len];
                    len += 1;

                    // 8 бит со счётом из константы — интерпретатором: у процессора хоста OF при счёте > 1 не
                    // определён и не совпадает с интерпретатором (случайный тест JIT)
                    if ((count & 0x1F) == 0 || op == 0xC0)
                    {
                        supported = false;
                        break;
                    }

                    shiftOp(bits, reg, false, count);
                }
                else
                {
                    shiftOp(bits, reg, op >= 0xD2, 1);
                }
                break;
            }

            case 0x69:
            case 0x6B:                                               // IMUL r, r/m, imm
            {
                len = 1 + Decode(p + 1, o, reg, ad16);
                uint32_t value;

                if (op == 0x69)
                {
                    value = imm(p + len, iz);
                    len += iz;
                }
                else
                {
                    value = (uint32_t)(int32_t)(int8_t)p[len];
                    len += 1;
                }

                loadE(os, false);
                a.MovImm(1, value);
                imulFlags(reg);
                break;
            }

            case 0xE0: case 0xE1: case 0xE2: case 0xE3:             // LOOPNE LOOPE LOOP JCXZ
            {
                len = 2;
                uint32_t next = ip + k + 2;
                uint32_t target = (next + (uint32_t)(int32_t)(int8_t)p[1]) & ipMask;
                int cbits = ad16 ? 16 : 32;

                checkTarget(target);
                a.LoadReg(0, ECX, cbits);

                std::vector<size_t> notTaken;

                if (op == 0xE3)
                {
                    a.Bytes({ 0x85, 0xC0 });
                    notTaken.push_back(a.Jump({ 0x0F, 0x85 }));
                }
                else
                {
                    a.Bytes({ 0x83, 0xE8, 0x01 });                   // sub eax, 1 (флаги гостя не трогаем)
                    a.StoreReg(ECX, 0, cbits);
                    if (cbits == 16) a.Byte(0x66);
                    a.Bytes({ 0x85, 0xC0 });
                    notTaken.push_back(a.Jump({ 0x0F, 0x84 }));

                    if (op != 0xE2)
                    {
                        a.Mem({ 0xF7 }, 0, a.eflagsOff); a.Dword(0x40);          // test [eflags], ZF
                        notTaken.push_back(a.Jump({ 0x0F, (uint8_t)(op == 0xE1 ? 0x84 : 0x85) }));
                    }
                }

                exitTo(target, n + 1);

                for (size_t j : notTaken)
                {
                    a.Patch(j);
                }

                exitTo(next, n + 1);
                endsBlock = true;
                break;
            }

            case 0x0F:
            {
                uint8_t op2 = p[1];

                if (op2 >= 0x80 && op2 <= 0x8F)
                {
                    len = 2 + iz;
                    uint32_t next = ip + k + len;
                    uint32_t d = imm(p + 2, iz);

                    if (op16)
                    {
                        d = (uint32_t)(int32_t)(int16_t)d;
                    }

                    uint32_t target = (next + d) & ipMask;

                    checkTarget(target);
                    a.LoadGuestFlags();
                    size_t taken = a.Jump({ 0x0F, op2 });
                    exitTo(next, n + 1);
                    a.Patch(taken);
                    exitTo(target, n + 1);
                    endsBlock = true;
                }
                else if (op2 >= 0x90 && op2 <= 0x9F)                // SETcc
                {
                    len = 2 + Decode(p + 2, o, reg, ad16);

                    if (!o.isReg)
                    {
                        a.Pointer(o, segOf(o), 1, true, fail);
                    }

                    a.LoadGuestFlags();
                    a.Bytes({ 0x0F, op2, 0xC0 });                    // setcc al
                    storeE(8);
                }
                else if (op2 >= 0x40 && op2 <= 0x4F)                // CMOVcc
                {
                    len = 2 + Decode(p + 2, o, reg, ad16);
                    loadE(os, false);
                    a.Bytes({ 0x89, 0xC1 });                         // mov ecx, eax
                    a.LoadGuestFlags();
                    size_t skip = a.Jump({ 0x0F, (uint8_t)(0x80 | ((op2 & 0x0F) ^ 1)) });
                    a.StoreReg(reg, 1, os);
                    a.Patch(skip);
                }
                else if (op2 == 0xAF)                                // IMUL r, r/m
                {
                    len = 2 + Decode(p + 2, o, reg, ad16);
                    loadE(os, false);
                    a.LoadReg(1, reg, os);
                    imulFlags(reg);
                }
                else if (op2 == 0xA0 || op2 == 0xA8)                // PUSH FS, GS
                {
                    len = 2;
                    a.Mem({ 0x0F, 0xB7 }, 1, off(&seg[op2 == 0xA0 ? FS : GS].sel));
                    push(os);
                }
                else if ((op2 == 0xA1 || op2 == 0xA9) && realSegments)      // POP FS, GS
                {
                    len = 2;
                    pop(os, 0);
                    commitPop();
                    a.Bytes({ 0x0F, 0xB7, 0xC0 });
                    loadSegReal(op2 == 0xA1 ? FS : GS);
                }
                else if (op2 == 0xB6 || op2 == 0xB7 || op2 == 0xBE || op2 == 0xBF)
                {
                    int srcBits = (op2 & 1) ? 16 : 8;

                    len = 2 + Decode(p + 2, o, reg, ad16);
                    loadE(srcBits, false);

                    if (op2 == 0xBE)
                    {
                        a.Bytes({ 0x0F, 0xBE, 0xC0 });     // movsx eax, al
                    }
                    else if (op2 == 0xBF)
                    {
                        a.Bytes({ 0x0F, 0xBF, 0xC0 });     // movsx eax, ax
                    }

                    a.StoreReg(reg, 0, os);
                }
                else
                {
                    supported = false;
                }
                break;
            }

            default:
                supported = false;
                break;
            }
        }

        if (!supported)
        {
            // не переводится, но безопасна: её выполнит интерпретатор, и блок пойдёт дальше
            uint32_t stepLen = 0;

            if (!SafeLength(start, stepLen, code16) || pos + stepLen > 0x1000)
            {
                break;
            }

            // всё, что успело попасть в код этой инструкции до отказа, выбрасываем
            fail.clear();
            len = stepLen;
            k = 0;

            a.StoreImm32(a.eipOff, ip);
            a.Call(step);

            a.Bytes({ 0x85, 0xC0 });
            size_t done = a.Jump({ 0x0F, 0x84 });
            a.Bytes({ 0x83, 0xF8, 0x02 });
            a.Bytes({ 0x75, 28 });
            a.ExitAt(ip, n);
            a.FaultExit(ip, n);
            a.Patch(done);

            // загрузка сегмента в плоском блоке: дальше адреса без проверок могут стать неверными — выход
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

            if (a.flat && segLoad)
            {
                a.Exit(n + 1);
                count++;
                pos += stepLen;
                ended = true;
                break;
            }

            a.Mem({ 0x80 }, 7, a.stopOff);
            a.Byte(0);
            size_t fine = a.Jump({ 0x0F, 0x84 });
            a.ExitAt(ip + stepLen, n + 1);
            a.Patch(fine);

            count++;
            pos += stepLen;
            continue;
        }

        uint32_t total = k + len;

        // откат: проверки (предел сегмента, кэш страниц) не прошли — инструкцию целиком выполняет интерпретатор
        if (!fail.empty())
        {
            size_t over = endsBlock ? 0 : a.Jump({ 0xE9 });

            for (size_t f : fail)
            {
                a.Patch(f);
            }

            a.StoreImm32(a.eipOff, ip);
            a.Call(step);

            a.Bytes({ 0x85, 0xC0 });
            size_t done = a.Jump({ 0x0F, 0x84 });
            a.Bytes({ 0x83, 0xF8, 0x02 });
            a.Bytes({ 0x75, 28 });
            a.ExitAt(ip, n);
            a.FaultExit(ip, n);
            a.Patch(done);

            if (endsBlock)
            {
                // переход выполнил интерпретатор: EIP уже на цели
                a.Exit(n + 1);
            }
            else
            {
                a.Mem({ 0x80 }, 7, a.stopOff);
                a.Byte(0);
                size_t fine = a.Jump({ 0x0F, 0x84 });
                a.ExitAt(ip + total, n + 1);
                a.Patch(fine);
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

    if (jit->used + a.b.size() > jit->size)
    {
        JitFlush();

        if (a.b.size() > jit->size)
        {
            return nullptr;
        }
    }

    uint8_t* entry = jit->code + jit->used;

    std::memcpy(entry, a.b.data(), a.b.size());

    for (const auto& s : a.slots)
    {
        uint64_t exitAddress = (uint64_t)(uintptr_t)(entry + s.second);

        std::memcpy(entry + s.first, &exitAddress, 8);
    }

    jit->used += (a.b.size() + 15) & ~(size_t)15;

    return entry;
}
#endif
