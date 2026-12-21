#pragma once

// JIT генерирует код x86-64 с соглашением Windows x64; на Linux/Android x86-64 — то же через ms_abi;
// на ARM64 — свой генератор (PcJitA64.inc, плоский 32-битный режим)
#if defined(_WIN32) && defined(_M_X64)
#define PC_JITABI
#define PC_JIT_HOST 1
#elif defined(__x86_64__)
#define PC_JITABI __attribute__((ms_abi))
#define PC_JIT_HOST 1
#elif defined(__aarch64__)
#define PC_JITABI
#define PC_JIT_HOST 1
#else
#define PC_JITABI
#define PC_JIT_HOST 0
#endif


#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <cstring>
#include <memory>
#include <utility>
#include <vector>

class PcState;


class PcMachine;

class PcLapic;


// Процессор PC-режима: x86 уровня 486/Pentium (целочисленная часть).
// Реальный режим, защищённый режим (сегменты, кольца 0..3, шлюзы, задачи TSS),
// режим V86, страничная память (4 КБ и 4 МБ страницы), исключения и прерывания.
// Сопроцессор x87 встроен (PcCpuFpu.cpp): регистры хранятся как double, в памяти —
// настоящий 80-битный формат, поэтому FSAVE/FRSTOR и FLD/FSTP m80 совместимы.
//
// Ошибки исполнения (#GP, #PF, ...) бросаются как PcFault из глубины инструкции
// и доставляются в Step(); EIP при этом откатывается к началу инструкции.


struct PcFault
{
    uint8_t vector;

    bool hasError;

    uint32_t error;
};


// Кэш сегментного регистра: то, что процессор держит внутри после загрузки селектора
struct PcSegment
{
    uint16_t sel = 0;

    uint32_t base = 0;

    // предел в байтах (уже с учётом бита G)
    uint32_t limit = 0xFFFF;

    // байт доступа дескриптора: P, DPL, S, тип
    uint8_t access = 0x93;

    // бит D/B: 32-битный сегмент кода или стека
    bool big = false;

    // false — загружен нулевой селектор (только защищённый режим)
    bool valid = true;

    // вычисленные из access и limit: права и допустимые смещения [lo, hi]
    bool readable = true;

    bool writable = true;

    uint32_t lo = 0;

    uint32_t hi = 0xFFFF;

    // бит L дескриптора кода: 64-битный сегмент (в long mode)
    bool code64 = false;
};


// Дескриптор из GDT/LDT/IDT (8 байт)
struct PcDesc
{
    uint32_t lo = 0;

    uint32_t hi = 0;

    uint32_t Base() const { return (lo >> 16) | ((hi & 0xFF) << 16) | (hi & 0xFF000000); }

    uint32_t Limit() const
    {
        uint32_t limit = (lo & 0xFFFF) | (hi & 0x000F0000);

        return (hi & 0x00800000) ? ((limit << 12) | 0xFFF) : limit;
    }

    uint8_t Access() const { return (uint8_t)(hi >> 8); }

    uint8_t Type() const { return (uint8_t)((hi >> 8) & 0x0F); }

    int Dpl() const { return (int)((hi >> 13) & 3); }

    bool Present() const { return (hi & 0x8000) != 0; }

    bool IsSystem() const { return (hi & 0x1000) == 0; }

    bool IsCode() const { return (hi & 0x1800) == 0x1800; }

    bool IsData() const { return (hi & 0x1800) == 0x1000; }

    bool Conforming() const { return IsCode() && (hi & 0x400) != 0; }

    bool Readable() const { return IsData() || (hi & 0x200) != 0; }

    bool Writable() const { return IsData() && (hi & 0x200) != 0; }
};


class PcCpu
{

public:


    // снимок состояния (PcSnapshot.cpp): сохранить или восстановить поля
    void Snapshot(PcState& s);
    enum Reg { EAX, ECX, EDX, EBX, ESP, EBP, ESI, EDI };

    enum SegReg { ES, CS, SS, DS, FS, GS };


    // биты EFLAGS
    static const uint32_t FlagCF = 0x0001;
    static const uint32_t FlagPF = 0x0004;
    static const uint32_t FlagAF = 0x0010;
    static const uint32_t FlagZF = 0x0040;
    static const uint32_t FlagSF = 0x0080;
    static const uint32_t FlagTF = 0x0100;
    static const uint32_t FlagIF = 0x0200;
    static const uint32_t FlagDF = 0x0400;
    static const uint32_t FlagOF = 0x0800;
    static const uint32_t FlagIOPL = 0x3000;
    static const uint32_t FlagNT = 0x4000;
    static const uint32_t FlagRF = 0x10000;
    static const uint32_t FlagVM = 0x20000;
    static const uint32_t FlagAC = 0x40000;
    static const uint32_t FlagID = 0x200000;

    // биты CR0 и CR4
    static const uint32_t Cr0PE = 0x00000001;
    static const uint32_t Cr0MP = 0x00000002;
    static const uint32_t Cr0EM = 0x00000004;
    static const uint32_t Cr0TS = 0x00000008;
    static const uint32_t Cr0ET = 0x00000010;
    static const uint32_t Cr0NE = 0x00000020;
    static const uint32_t Cr0WP = 0x00010000;
    static const uint32_t Cr0AM = 0x00040000;
    static const uint32_t Cr0PG = 0x80000000;
    static const uint32_t Cr4TSD = 0x00000004;
    static const uint32_t Cr4PSE = 0x00000010;
    static const uint32_t Cr4PAE = 0x00000020;
    static const uint32_t Cr4PGE = 0x00000080;
    static const uint32_t Cr4PCE = 0x00000100;
    static const uint32_t Cr4OSFXSR = 0x00000200;

    // сигнатура процессора: семейство 6 (P6, как Pentium II), модель 5, степпинг 2
    static const uint32_t Signature = 0x00000652;

    // CPUID: с x86-64 — семейство 6, модель 2Ah (Sandy Bridge): 64-битные Windows 10/11 не доверяют битам NX и
    // CMPXCHG16B у старых моделей P6 (Pentium II, 0652h) и останавливаются с UNSUPPORTED_PROCESSOR (0x5D)
    uint32_t CpuSignature() const;


    // ---- архитектурное состояние ----

    // регистры общего назначения x86-64: RAX..R15 по 64 бита.
    // r[i] — младшие 32 бита (EAX..EDI, R8D..R15D): так их видит 32-битный код.
    uint64_t g[16] = {};

    // r лежит сразу за g: начало g вычисляется от адреса r, без лишнего указателя
    struct Regs32
    {
        uint64_t* q() { return reinterpret_cast<uint64_t*>(this) - 16; }
        const uint64_t* q() const { return reinterpret_cast<const uint64_t*>(this) - 16; }

        uint32_t& operator[](int i) { return *reinterpret_cast<uint32_t*>(q() + i); }
        const uint32_t& operator[](int i) const { return *reinterpret_cast<const uint32_t*>(q() + i); }

        struct It
        {
            uint64_t* p;
            uint32_t& operator*() const { return *reinterpret_cast<uint32_t*>(p); }
            It& operator++() { ++p; return *this; }
            bool operator!=(const It& o) const { return p != o.p; }
        };

        It begin() { return { q() }; }
        It end() { return { q() + 8 }; }
    };

    Regs32 r;

    // старшие 32 бита RIP (в 64-битном режиме); eip — младшие
    uint32_t ripHigh = 0;

    // поля, которые код блоков JIT читает на каждом выходе: в начале объекта — одна команда ldr/str
    // (смещение в пределах непосредственного поля), а не три
    // сцепление блоков: остаток инструкций, флаг «выйти из цепочки» (код изменён), ячейка перехода
    // последнего выхода и её адрес назначения (ячейка заполняется, когда блок по этому адресу готов)
    int32_t jitBudget = 0;
    // остановка цепочки блоков: кроме jitStop обнуляется и бюджет (остаток — в jitBudgetStolen, JitRun вычтет его
    // из счёта команд) — коду блоков ARM64 на выходах хватает одной проверки бюджета
    int32_t jitBudgetStolen = 0;
    void JitRequestStop() { jitStop = 1; if (jitBudget > 0) { jitBudgetStolen += jitBudget; jitBudget = 0; } }
    uint8_t jitStop = 0;
    uint64_t* jitLastSlot = nullptr;
    // кэш возвратов (RSB) 64-битного JIT ARM64: CALL кладёт {RIP возврата, код продолжения в своём блоке, тег эпохи
    // и кольца}, RET сверяет RIP и тег и прыгает сразу на продолжение — без поиска по большой таблице переходов
    uint32_t jitRsbTop = 0;
    uint64_t jitReviveFills = 0;
    uint64_t jitCoveredCompiles = 0;                    // отладка: переводы блоков, начало которых внутри уже переведённого                        // отладка: заполнений read64 из LookupTail (JitReviveFill)
    uint64_t jitRsb[16 * 4] = {};
    uint64_t jitExitKind[4] = {};                       // отладка JITSTAT: выходы блоков: 0 — сцепка, 1 — известный адрес через таблицу, 2 — RET, 3 — прочие
    uint64_t jitHotBytes = 0, jitSplitRefused = 0;      // статистика разделения кода на горячий и холодный
    void* jitFastTable = nullptr;
    // 64-битный JIT: быстрые переходы блок -> блок по таблице (RIP, кольцо, эпоха -> код); эпоха растёт при любой
    // смене отображения страниц (CR3, INVLPG, #PF) и сбросе блоков — тогда все записи таблицы недействительны
    uint32_t jitEpoch = 1;

    // long mode: эпоха блоков нижней (пользовательской) половины адресов. Смена CR3 сбрасывает только её —
    // ядро (верхняя половина) отображено одинаково во всех процессах. Блоки ядра сверяются с jitEpoch
    uint32_t jitUserEpoch = 1;
    // для кода блоков ARM64 (выход через таблицу быстрых переходов): копия JitState::codeGen и начало ОЗУ —
    // ячейку с устаревшей эпохой можно оживить прямо в коде, не выходя в диспетчер
    uint32_t jitCodeGenMirror = 0;
    uint8_t* jitRamBase = nullptr;

    uint64_t Rip() const { return ((uint64_t)ripHigh << 32) | eip; }

    void SetRip(uint64_t v) { eip = (uint32_t)v; ripHigh = (uint32_t)(v >> 32); }

    uint32_t eip = 0;

    uint32_t eflags = 2;

    // seg[6] — служебный «плоский» сегмент для операндов 64-битного режима (адрес = memHigh + смещение)
    PcSegment seg[7];

    static const int Seg64 = 6;

    uint64_t memHigh = 0;

    PcSegment ldtr;

    PcSegment tr;

    uint32_t gdtBase = 0;
    uint32_t gdtLimit = 0xFFFF;
    uint32_t idtBase = 0;
    uint32_t idtLimit = 0x3FF;

    uint32_t cr0 = Cr0ET;
    uint32_t cr2 = 0;
    uint32_t cr3 = 0;
    uint32_t cr4 = 0;

    uint32_t dr[8] = {};

    // текущий уровень привилегий (0 в реальном режиме, 3 в V86)
    int cpl = 0;

    // системное обращение (GDT/LDT/IDT/TSS): права кольца 0 на время блока — как у процессора, даже из кольца 3
    struct SystemAccess
    {
        PcCpu& c;
        int saved;

        explicit SystemAccess(PcCpu& cpu) : c(cpu), saved(cpu.cpl) { cpu.cpl = 0; }
        ~SystemAccess() { c.cpl = saved; }
    };

    // HLT: ждёт прерывания
    bool halted = false;

    // для отладки: сколько раз доставлен каждый вектор внешнего прерывания
    uint32_t irqCount[256] = {};

    // счётчик тактов (RDTSC): настоящее время, 1 ГГц, со сдвигом. Счётчик инструкций не годится: в JIT он растёт
    // рывками, а PIT и таймер ACPI идут по настоящему времени — загрузчик Windows 10 калибровал по ним TSC, получал
    // меньше 1000 Гц и делил на ноль
    uint64_t tscOffset = 0;

    static uint64_t HostNs();

    // «прыжок времени»: на сколько часы гостя (TSC, PIT, HPET, ACPI, APIC, CMOS) ушли вперёд настоящих —
    // пока гость при загрузке стоит на HLT, время для него идёт сразу, без ожидания (PcMachine::ThreadMain)
    static int64_t clockSkewNs;

    uint64_t Tsc() const { return HostNs() + tscOffset; }

    void SetTsc(uint64_t value) { tscOffset = value - HostNs(); lastTsc = 0; }

    // RDTSC: счётчик всегда растёт хотя бы на 16 между чтениями. В блоке JIT счётчик инструкций обновляется
    // только в конце блока, и два RDTSC подряд давали одно значение — ядро Windows 8/10 делит на эту разницу
    // (проверка «mov cr3 против пустой пары RDTSC») и падает с делением на ноль
    uint64_t lastTsc = 0;

    uint64_t ReadTsc()
    {
        uint64_t t = Tsc();

        if (t < lastTsc + 16)
        {
            t = lastTsc + 16;
        }

        lastTsc = t;
        return t;
    }

    // SYSENTER/SYSEXIT: MSR 174h..176h
    uint32_t sysenterCs = 0;
    uint32_t sysenterEsp = 0;
    uint32_t sysenterEip = 0;

    // MXCSR (FXSAVE/LDMXCSR)
    uint32_t mxcsr = 0x1F80;

    // регистры XMM0..XMM7
    union Xmm
    {
        uint8_t b[16];
        int8_t sb[16];
        uint16_t w[8];
        int16_t sw[8];
        uint32_t d[4];
        int32_t sd[4];
        uint64_t q[2];
        float f[4];
        double r[2];
    };

    Xmm xmm[16] = {};

    // MMX: MM0..7 (в FXSAVE — на месте ST0..7); mmxUsed — после MMX-команды до EMMS
    uint64_t mm[8] = {};

    bool mmxUsed = false;

    // EFER (MSR C0000080h): бит 11 NXE — запрет исполнения в PAE
    uint64_t efer = 0;

    static const uint64_t EferNxe = 0x800;
    static const uint64_t EferSce = 0x001;
    static const uint64_t EferLme = 0x100;
    static const uint64_t EferLma = 0x400;

    // long mode: базы FS/GS, SYSCALL, базы таблиц выше 4 ГБ, CR3 и CR8
    uint64_t fsBase = 0, gsBase = 0, kernelGsBase = 0;
    uint64_t star = 0, lstar = 0, cstar = 0, fmask = 0, tscAux = 0;
    uint32_t gdtBaseHigh = 0, idtBaseHigh = 0, ldtBaseHigh = 0, trBaseHigh = 0;
    uint32_t cr3High = 0;
    uint32_t cr2High = 0;

    // выборка байта по 64-битному RIP
    __forceinline uint8_t Fetch64()
    {
        const uint64_t ip = Rip();
        if ((ip & ~0xFFFull) != fetchLin64) return FetchSlow64(ip);
        SetRip(ip + 1);
        return fetchHost64[ip & 4095];
    }

    bool LongMode() const { return (efer & EferLma) != 0; }

    // идёт 64-битный код: long mode и CS с битом L
    bool Mode64() const { return (efer & EferLma) && seg[CS].code64; }

    // 64-битное исполнение (PcCpu64.cpp)
    void Execute64();

    uint64_t Translate64(uint64_t lin, bool write, bool user);

    // 4-уровневая трансляция: физический адрес, права (1 user, 2 запись, 4 dirty, 8 NX)
    uint64_t Walk4(uint64_t lin, bool write, bool user, uint8_t& perm);

    uint8_t Lin8(uint64_t lin);
    uint16_t Lin16(uint64_t lin);
    uint32_t Lin32(uint64_t lin);
    uint64_t Lin64(uint64_t lin);
    void LinW8(uint64_t lin, uint8_t v);
    void LinW16(uint64_t lin, uint16_t v);
    void LinW32(uint64_t lin, uint32_t v);
    void LinW64(uint64_t lin, uint64_t v);

    // декодирование ModRM в 64-битном режиме для общих частей (SSE, x87, MMX)
    bool decode64 = false;
    uint8_t rex = 0;
    int ripExtra = 0;

    struct Tlb64
    {
        uint64_t tag;
        uint64_t frame;
        uint8_t perm;
    };

    static const int Tlb64Size = 1024;     // 4096 проверено: загрузка Win10 не быстрее
    Tlb64 tlb64[Tlb64Size] = {};

    // 2-МБ области, попавшие в TLB большими страницами (хэш 4096 бит; 1 ГБ — largeGiant): только для них
    // INVLPG сбрасывает всю область, иначе — одну страницу
    uint64_t largeRegions[64] = {};
    bool largeGiant = false;

    // long mode: линейная страница -> память хоста (как readPages/writePages): тег = страница + 1, бит 63 — кольцо 3.
    // Заполняется после проверки прав (Translate64); запись — только в обычное ОЗУ без переведённого JIT кода
    struct HostPage64
    {
        uint64_t tag;
        uint8_t* host;
    };

    // 2048 страниц (8 МБ): при 512 текстуры, кадр и z-буфер Half-Life не помещались — десятки тысяч откатов блоков JIT
    // в интерпретатор в секунду. Размер — степень двойки (JIT: ubfx по номеру страницы, writePages сразу за readPages)
    static const int HostPages = 2048;
    static const int HostPages64 = 4096;    // эксперимент: меньше коллизий прямого отображения (было 1024)

    // 64-битный JIT ARM64: таблица чётности и NZCV -> флаги x86 (как ParityTable в PcJitA64.inc) — вплотную перед
    // read64: код блоков адресует их от X22 (&read64[0]), а X20 (раньше — указатель на таблицу) хранит RBP гостя
    alignas(16) uint8_t jitParity[256] = {};
    uint16_t jitFlagTab[8][16] = {};
    HostPage64 read64[HostPages64] = {};
    HostPage64 write64[HostPages64] = {};

    // какие записи read64/write64 заполнены после прошлой смены CR3 (индекс, бит 12 — write64): FlushTlbUser проверяет
    // только их; больше DirtyMax64 — проверка всей таблицы
    static const uint32_t DirtyMax64 = 512;

    // пробный обход таблиц (JitFill64): Walk4 не бросает #PF, а ставит walkFailed
    bool walkProbe = false;
    bool walkFailed = false;
    uint32_t walkError = 0;     // код ошибки #PF пробного обхода

    // #PF, найденный пробным обходом JitFill64: следующий JitStep (fail-путь той же команды) доставит его сразу,
    // без выполнения команды интерпретатором и броска исключения C++ (на Android — десятки микросекунд, а #PF при
    // загрузке Windows — до 10 тысяч в секунду). Отладка: DIMOBOX_NOPROBEFAULT=1
    bool probeFault = false;
    bool probeWrite = false;
    uint64_t probeLin = 0;
    uint32_t probeError = 0;
    uint16_t dirty64[DirtyMax64] = {};
    uint32_t dirty64Count = 0;

    uint64_t Tag64(uint64_t lin) const { return ((lin >> 12) + 1) | (cpl == 3 ? (1ull << 63) : 0); }

    uint8_t* Host64(const HostPage64* table, uint64_t lin) const
    {
        const HostPage64& p = table[(lin >> 12) & (HostPages64 - 1)];

        return p.tag == Tag64(lin) ? (uint8_t*)((uintptr_t)p.host + (uintptr_t)lin) : nullptr;      // host — поправка: страница хоста - адрес страницы гостя
    }

    void Cache64(uint64_t lin, uint64_t phys, bool write);

    uint64_t ReadPhys64Slow(uint64_t lin, bool write);

    uint64_t fetchLin64 = ~0ull;
    const uint8_t* fetchHost64 = nullptr;
    uint32_t startRipHigh = 0;
    uint64_t savedRsp64 = 0;

    // сколько инструкций выполнено (для статистики и тестов)
    uint64_t instructions = 0;

    // последнее исключение (для отладки и тестов)
    int lastException = -1;

    // сколько раз было каждое исключение, и где последнее (для отладки)
    uint64_t exceptionCount[32] = {};
    uint16_t lastExceptionCs = 0;
    uint32_t lastExceptionEip = 0;

    // последние #PF (для отладки в dimocli): RIP, CR2, код ошибки
    struct PfRecord { uint64_t rip; uint64_t cr2; uint32_t error; };
    PfRecord pfRing[64] = {};

    // последние исключения, кроме #PF (для отладки): вектор, RIP, код ошибки, кольцо
    struct ExcRecord { uint64_t rip; uint64_t regs[8]; uint32_t error; uint8_t vector; uint8_t cpl; uint8_t code[15]; };
    ExcRecord excRing[32] = {};
    uint32_t excCount = 0;

    // отладка: сколько следующих инструкций записать в журнал (pcTrace)
    int traceSteps = 0;

    // отладка: физический адрес, запись в который попадает в журнал (0 — выключено)
    uint32_t watchPhys = 0;

    void WatchHit(uint32_t a, uint32_t v);

    // отладка (журнал): байт по линейному адресу через страничную переадресацию, -1 — нет страницы;
    // и переходы из истории с кодом — при двойной и тройной ошибке защищённого режима
    int DebugByte(uint32_t lin);
    void DumpHistory(const char* why);
    void DebugStack64(const char* why);

    // байт по 64-битному линейному адресу для журнала (-1 — нет страницы; CR2 не меняется)
    int DebugByte64(uint64_t lin);
    std::string DebugModule(uint32_t lin);

    // отладка: последние 4096 инструкций (CS и EIP), пока включён pcTrace
    uint32_t historyEip[4096] = {};
    uint16_t historyCs[4096] = {};
    uint32_t historyIndex = 0;

    // первое появление каждого исключения: CS:EIP и байты инструкции
    uint16_t firstCs[32] = {};
    uint32_t firstEip[32] = {};
    uint8_t firstCode[32][12] = {};


    // ---- сопроцессор x87 ----

    struct FpuState
    {
        double st[8] = {};          // физические регистры R0..R7
        // 3 — пусто, иначе 0 (занято). Класс значения (1 — ноль, 2 — особое) считает только FpuStoreEnv по самому значению:
        // так JIT не вычисляет его после каждой операции x87 (программная отрисовка Half-Life)
        uint8_t tag[8] = { 3, 3, 3, 3, 3, 3, 3, 3 };
        uint16_t cw = 0x037F;
        uint16_t sw = 0;            // без поля TOP (оно в top)
        int top = 0;
        uint32_t fip = 0;
        uint32_t fdp = 0;
        uint16_t fcs = 0;
        uint16_t fds = 0;
        uint16_t fop = 0;
    };

    FpuState fpu;

    // слово состояния с полем TOP (как его видит FNSTSW)
    uint16_t FpuStatus() const { return (uint16_t)((fpu.sw & ~0x3800) | ((fpu.top & 7) << 11)); }

    // ST(i) как double (для тестов)
    double FpuSt(int i) const { return fpu.st[(fpu.top + i) & 7]; }


    explicit PcCpu(PcMachine& machine);


    // состояние после включения: реальный режим, CS:IP = F000:FFF0
    void Reset();


    // выполняет до budget инструкций (меньше, если процессор остановился на HLT)
    int Run(int budget);


    // одна инструкция (или доставка ожидающего прерывания)
    void Step();


    // ---- доступ к памяти для BIOS и тестов (как супервизор, через страничную память) ----

    uint8_t ReadLin8(uint32_t lin, bool user = false);
    uint16_t ReadLin16(uint32_t lin, bool user = false);
    uint32_t ReadLin32(uint32_t lin, bool user = false);

    void WriteLin8(uint32_t lin, uint8_t value, bool user = false);
    void WriteLin16(uint32_t lin, uint16_t value, bool user = false);
    void WriteLin32(uint32_t lin, uint32_t value, bool user = false);


    // физическая память (без страниц): маска A20 применяется здесь
    // физические адреса 64-битные: ОЗУ выше 4 ГБ доступно через PAE (36 бит)
    uint8_t PhysRead8(uint64_t a);
    uint16_t PhysRead16(uint64_t a);
    uint32_t PhysRead32(uint64_t a);
    void PhysWrite8(uint64_t a, uint8_t v);
    void PhysWrite16(uint64_t a, uint16_t v);
    void PhysWrite32(uint64_t a, uint32_t v);


    // ---- регистры ----

    uint8_t& Reg8(int index)
    {
        return index < 4
            ? *(uint8_t*)&r[index]
            : *((uint8_t*)&r[index - 4] + 1);
    }

    uint16_t Reg16(int index) const { return (uint16_t)r[index]; }

    void SetReg16(int index, uint16_t v) { r[index] = (r[index] & 0xFFFF0000) | v; }

    bool Flag(uint32_t f) const { return (eflags & f) != 0; }

    void SetFlag(uint32_t f, bool on) { eflags = on ? (eflags | f) : (eflags & ~f); }

    int Iopl() const { return (int)((eflags >> 12) & 3); }

    bool ProtectedMode() const { return (cr0 & Cr0PE) != 0; }

    bool V86() const { return (eflags & FlagVM) != 0; }


    // сегмент как в реальном режиме / V86: base = sel * 16
    void LoadSegReal(int s, uint16_t sel);


    // сбросить TLB и кэш выборки (смена CR3, A20, режимов)
    void FlushTlb();
    void CompatToLong();

    // счётчики (dimocli): полные сбросы TLB, из них — записи CR3
    uint64_t tlbFlushes = 0;
    uint64_t cr3Writes = 0;

    // забыть кэш «страница -> байты хоста» (видеопамять перестала быть прямой)
    void FlushHostPages();

    // страница стала страницей кода JIT: из кэшей записи (write64, writePages) — только её записи (раньше весь write64,
    // 64 КБ, стирался на каждую новую страницу кода — и все записи гостя потом заново проходили обход таблиц)
    void ForgetWriteHost(const uint8_t* hostPage);

    // INVLPG в long mode: все записи кэшей в пределах 2 МБ вокруг адреса
    void Invlpg64(uint64_t lin);


    // для BIOS (HLE): повторить текущую инструкцию после следующего прерывания
    void HleWait();


    // для BIOS: изменить флаг в FLAGS, сохранённом на стеке обработчиком INT
    void SetStackedFlag(uint32_t flag, bool on);


    // ---- SMP: несколько процессоров гостя, каждый в своём потоке хоста ----

    // номер процессора (0 — BSP) и его локальный APIC
    int cpuIndex = 0;
    PcLapic* lapic = nullptr;

    // машина с несколькими процессорами: атомарные LOCK, сообщения другим ядрам, блокировка устройств
    bool smp = false;
    uint32_t pauseSpins = 0;    // счётчик PAUSE: sched_yield только на каждой 16-й

    // AP ждёт SIPI (после включения и INIT): команд не исполняет
    bool waitSipi = false;

    // сообщения от других потоков; выполняет сам процессор между порциями команд (SmpDrain)
    enum SmpKind : uint8_t
    {
        SmpCodeWrite = 1,       // запись в [a, a + b) страницы, где у этого процессора блоки JIT
        SmpWritten,             // память [a, a + b) изменена в обход процессора (DMA): сбросить блоки страниц
        SmpForgetWrite,         // страница a стала кодом у другого процессора: не писать в неё напрямую
        SmpFlushHost,           // FlushHostPages
        SmpFlushTlb,            // FlushTlb
        SmpInit,                // INIT: сброс и ожидание SIPI
        SmpSipi,                // SIPI: старт с адреса a << 12 (реальный режим)
        SmpLive,                // другой процессор запущен: дальше — с барьерами памяти (JIT — заново)
    };

    struct SmpMsg
    {
        uint8_t kind;
        uint32_t a;
        uint32_t b;
    };

    std::mutex smpMutex;
    std::vector<SmpMsg> smpBox;
    std::atomic<bool> smpAny{ false };

    void SmpPost(uint8_t kind, uint32_t a = 0, uint32_t b = 0);

    // INIT/SIPI изменили регистры (VT-x: загрузить их в виртуальный процессор)
    bool smpReload = false;

    // SMP: остальные процессоры уже работают (не ждут SIPI). До этого (BIOS, загрузчик, начало ядра — первые ~70 с
    // загрузки Win10 на телефоне) барьеры памяти TSO в интерпретаторе и JIT не нужны: смотреть на память некому
    bool smpLive = false;

    void SmpDrain();

    // из другого потока: выйти из цепочки блоков JIT при первой возможности (сообщение, прерывание)
    void Kick()
    {
        *(volatile uint8_t*)&jitStop = 1;
        *(volatile int32_t*)&jitBudget = 0;
    }

    // физические страницы (как у jitCode), где блоки JIT есть у ДРУГИХ процессоров (бит — их номер): запись
    // туда — только медленным путём, с сообщением владельцу. Пусто при одном процессоре
    std::vector<uint8_t> jitForeign;

    void JitForeignWrite(uint32_t a, uint32_t size);

    // LOCK-команда интерпретатора (cpus > 1): первое чтение операнда запоминает указатель хоста и значение,
    // запись делает compare-and-swap; не сошлось — служебный сбой LockRetry: откат и команда заново
    static const uint8_t LockRetry = 0xFE;
    bool lockTx = false;
    uint8_t* lockHost = nullptr;
    uint64_t lockLin = 0;
    uint64_t lockOld = 0;
    uint8_t lockSize = 0;

    uint64_t LockRead(uint64_t lin, int size, bool lin64);

    // отладка (dimocli): LOCK без атомарности (MMIO, стык страниц, невыровненный на ARM), повторы CAS, сообщения
    uint64_t smpLockSlow = 0, smpLockRetry = 0, smpLockOps = 0, smpMsgs = 0;

    // true — записано атомарно (не сошлось — брошен повтор); false — обычная запись
    bool LockWrite(uint64_t lin, int size, uint64_t v);

    // биты A/D в записи таблицы страниц: при cpus > 1 — compare-and-swap (только если запись не изменилась,
    // как у настоящего процессора), иначе изменение записи другим процессором затёрлось бы
    void PteUpdate(uint64_t address, uint32_t old, uint32_t value);

    // указатель хоста на операнд атомарной операции (права на запись проверены); nullptr — MMIO или стык страниц
    uint8_t* LockPtr(uint64_t lin, int size, bool lin64);

    // CMPXCHG8B/16B атомарно (cpus > 1): false — операнд не в ОЗУ, делать обычным путём
    bool LockCmpxchg8(uint64_t lin, bool lin64, uint64_t expect, uint64_t value, uint64_t& old);
    bool LockCmpxchg16(uint64_t lin, const uint64_t expect[2], const uint64_t value[2], uint64_t old[2]);


private:

    PcMachine& m;
    bool BootString64(uint8_t code, int bytes, uint8_t repeat);


    // ---- TLB ----

    struct TlbEntry
    {
        uint32_t tag;       // номер линейной страницы + 1 (0 — пусто)
        uint64_t frame;     // физический адрес страницы
        uint8_t perm;       // 1 — user, 2 — запись разрешена, 4 — dirty уже стоит, 8 — исполнение запрещено (NX)
    };

    static const int TlbSize = 2048;
    bool tlb32Used = true;      // tlb/readPages/writePages заполнялись после последней очистки (FlushTlbUser)

    TlbEntry tlb[TlbSize] = {};

    // кэш выборки инструкций: линейная страница и указатель на её байты
    uint32_t fetchLin = 0xFFFFFFFF;

    const uint8_t* fetchHost = nullptr;


    // ---- состояние текущей инструкции ----

    uint32_t startEip = 0;

    // ESP и EFLAGS до инструкции: при сбое восстанавливаются (точные исключения)
    uint32_t savedEsp = 0;

    uint32_t savedFlags = 2;

    bool op32 = false;

    bool ad32 = false;

    int segOverride = -1;

    uint8_t repPrefix = 0;

    // был префикс 66 (для SSE: 66 выбирает pd и целые 128-битные операции)
    bool prefix66 = false;

    // прерывания запрещены на одну инструкцию (после MOV SS, POP SS, STI)
    bool inhibitIrq = false;

    bool inhibitNext = false;

    int exceptionDepth = 0;


    struct ModRM
    {
        uint8_t mod = 0;
        uint8_t reg = 0;
        uint8_t rm = 0;
        bool isReg = false;
        int seg = DS;
        uint32_t off = 0;
    };


    // ---- страничная память ----

    uint64_t Translate(uint32_t lin, bool write, bool user);
#if defined(__ANDROID__)
    void JitCheckChild(int fd, const uint32_t* pages, int pageCount);
    void JitCheckChild64(int fd, const uint64_t* pages, int pageCount);
#endif

    uint64_t Walk(uint32_t lin, bool write, bool user);

    // PAE: 3 уровня, записи по 8 байт, страницы 4 КБ и 2 МБ (физические адреса до 4 ГБ)
    uint64_t WalkPae(uint32_t lin, bool write, bool user);

    [[noreturn]] void PageFault(uint32_t lin, bool present, bool write, bool user, bool fetch = false);


    // ---- сегменты ----

    uint32_t SegAddr(int s, uint32_t off, uint32_t size, bool write);

    [[noreturn]] void SegFault(int s);

    bool ReadDesc(uint16_t sel, PcDesc& d, uint32_t* address = nullptr);

    void SetAccessed(uint16_t sel, PcDesc& d);

    static void ComputeRights(PcSegment& s);

    static void CacheFromDesc(PcSegment& s, uint16_t sel, const PcDesc& d);

    void LoadSeg(int s, uint16_t sel);

    void LoadSegPm(int s, uint16_t sel);

    void LoadCsPm(uint16_t sel, PcDesc& d, int newCpl);

    void NullSeg(int s);

    void ValidateDataSegs();

    bool UserAccess() const { return cpl == 3; }


    // ---- память через сегменты ----

    // Быстрый путь: проверка сегмента на месте и кэш «линейная страница -> байты ОЗУ хоста»
    // (заполняется медленным путём после трансляции, сбрасывается вместе с TLB и при смене A20).
    struct HostPage
    {
        uint32_t tag;       // номер страницы + 1, бит 31 — доступ из кольца 3
        uint8_t* host;
    };


    HostPage readPages[HostPages] = {};
    HostPage writePages[HostPages] = {};

    void CachePage(uint32_t lin, uint64_t phys, bool write, bool user);

    void ForgetPage(uint32_t lin)
    {
        JitForgetFast(lin);
        readPages[(lin >> 12) & (HostPages - 1)].tag = 0;
        writePages[(lin >> 12) & (HostPages - 1)].tag = 0;
    }

    __forceinline uint32_t SegCheck(int s, uint32_t off, uint32_t size, bool write)
    {
        const PcSegment& sg = seg[s];

        if (sg.valid && (write ? sg.writable : sg.readable) && off >= sg.lo && (uint64_t)off + size - 1 <= sg.hi)
        {
            return sg.base + off;
        }

        return SegAddr(s, off, size, write);
    }

    __forceinline uint8_t* HostPtr(const HostPage* table, uint32_t lin)
    {
        const HostPage& p = table[(lin >> 12) & (HostPages - 1)];

        return p.tag == (((lin >> 12) + 1) | (cpl == 3 ? 0x80000000u : 0u)) ? p.host + (lin & 0xFFF) : nullptr;
    }

    uint8_t Rd8(int s, uint32_t off)
    {
        if (s == Seg64)
        {
            return Lin8(memHigh + off);
        }

        uint32_t lin = SegCheck(s, off, 1, false);

        if (lockTx) return (uint8_t)LockRead(lin, 1, false);

        if (uint8_t* p = HostPtr(readPages, lin))
        {
            return *p;
        }

        return ReadLin8(lin, UserAccess());
    }

    uint16_t Rd16(int s, uint32_t off)
    {
        if (s == Seg64)
        {
            return Lin16(memHigh + off);
        }

        uint32_t lin = SegCheck(s, off, 2, false);

        if (lockTx) return (uint16_t)LockRead(lin, 2, false);

        if ((lin & 0xFFF) != 0xFFF)
        {
            if (uint8_t* p = HostPtr(readPages, lin))
            {
                uint16_t v;
                std::memcpy(&v, p, 2);
                return v;
            }
        }

        return ReadLin16(lin, UserAccess());
    }

    uint32_t Rd32(int s, uint32_t off)
    {
        if (s == Seg64)
        {
            return Lin32(memHigh + off);
        }

        uint32_t lin = SegCheck(s, off, 4, false);

        if (lockTx) return (uint32_t)LockRead(lin, 4, false);

        if ((lin & 0xFFF) <= 0xFFC)
        {
            if (uint8_t* p = HostPtr(readPages, lin))
            {
                uint32_t v;
                std::memcpy(&v, p, 4);
                return v;
            }
        }

        return ReadLin32(lin, UserAccess());
    }

    void Wr8(int s, uint32_t off, uint8_t v)
    {
        if (s == Seg64)
        {
            LinW8(memHigh + off, v);
            return;
        }

        uint32_t lin = SegCheck(s, off, 1, true);

        if (lockTx && LockWrite(lin, 1, v)) return;

        if (uint8_t* p = HostPtr(writePages, lin))
        {
            *p = v;
            return;
        }

        WriteLin8(lin, v, UserAccess());
    }

    void Wr16(int s, uint32_t off, uint16_t v)
    {
        if (s == Seg64)
        {
            LinW16(memHigh + off, v);
            return;
        }

        uint32_t lin = SegCheck(s, off, 2, true);

        if (lockTx && LockWrite(lin, 2, v)) return;

        if ((lin & 0xFFF) != 0xFFF)
        {
            if (uint8_t* p = HostPtr(writePages, lin))
            {
                std::memcpy(p, &v, 2);
                return;
            }
        }

        WriteLin16(lin, v, UserAccess());
    }

    void Wr32(int s, uint32_t off, uint32_t v)
    {
        if (s == Seg64)
        {
            LinW32(memHigh + off, v);
            return;
        }

        uint32_t lin = SegCheck(s, off, 4, true);

        if (lockTx && LockWrite(lin, 4, v)) return;

        if ((lin & 0xFFF) <= 0xFFC)
        {
            if (uint8_t* p = HostPtr(writePages, lin))
            {
                std::memcpy(p, &v, 4);
                return;
            }
        }

        WriteLin32(lin, v, UserAccess());
    }

    uint32_t RdN(int bits, int s, uint32_t off);
    void WrN(int bits, int s, uint32_t off, uint32_t v);


    // ---- выборка ----

    // выборка байтов инструкции: страница кода закэширована (fetchHost), иначе FetchSlow
    __forceinline uint8_t Fetch8()
    {
        // общие части (SSE) внутри 64-битной инструкции
        if (decode64)
        {
            return Fetch64();
        }

        uint32_t off = eip;

        if (off > seg[CS].hi)
        {
            throw PcFault{ 13, true, 0 };
        }

        uint32_t lin = seg[CS].base + off;

        eip = off + 1;

        if ((lin & ~0xFFFu) == fetchLin)
        {
            return fetchHost[lin & 0xFFF];
        }

        return FetchSlow(lin);
    }

    __forceinline uint16_t Fetch16()
    {
        uint32_t off = eip;
        uint32_t lin = seg[CS].base + off;

        if ((lin & ~0xFFFu) == fetchLin && (lin & 0xFFF) <= 0xFFE && off + 1 <= seg[CS].hi && off < 0xFFFFFFFE)
        {
            uint16_t v;
            std::memcpy(&v, fetchHost + (lin & 0xFFF), 2);
            eip = off + 2;
            return v;
        }

        uint16_t lo = Fetch8();

        return (uint16_t)(lo | (Fetch8() << 8));
    }

    __forceinline uint32_t Fetch32()
    {
        uint32_t off = eip;
        uint32_t lin = seg[CS].base + off;

        if ((lin & ~0xFFFu) == fetchLin && (lin & 0xFFF) <= 0xFFC && off + 3 <= seg[CS].hi && off < 0xFFFFFFFC)
        {
            uint32_t v;
            std::memcpy(&v, fetchHost + (lin & 0xFFF), 4);
            eip = off + 4;
            return v;
        }

        uint32_t lo = Fetch16();

        return lo | ((uint32_t)Fetch16() << 16);
    }    uint32_t FetchN(int bits);

    uint8_t FetchSlow(uint32_t lin);


    // ---- стек ----

    uint32_t Sp() const { return seg[SS].big ? r[ESP] : (r[ESP] & 0xFFFF); }

    void SetSp(uint32_t v);

    void Push(int bits, uint32_t v);

    uint32_t Pop(int bits);

    // чтение со стека без снятия: offset — от текущего SP
    uint32_t StackPeek(int bits, uint32_t offset);

    // кладёт count значений на стек ss, начиная с esp; память пишется до фиксации регистров.
    // Возвращает новое значение ESP (для 16-битного стека старшие биты из esp).
    uint32_t PushFrame(const PcSegment& ss, uint32_t esp, int bits, const uint32_t* values, int count, bool user);


    // ---- флаги ----

    uint32_t GetFlags() const { return (eflags & 0x00277FD7) | 2; }

    void WriteFlags(uint32_t value, uint32_t mask);

    void PopFlagsChecked(int bits, uint32_t value);

    void SetIretFlags(uint32_t value, int bits, int oldCpl);

    void JumpNear(uint32_t target);

    // привилегированная инструкция: только кольцо 0 (в реальном режиме разрешена)
    void RequireCpl0();

    void SetSZP(int bits, uint32_t res);

    bool Cond(int cc) const;


    // ---- прерывания, переходы, задачи ----

    enum class IntSource { Exception, Software, External };

    enum class TaskSource { Jump, Call, Iret, Interrupt };

    void Interrupt(uint8_t vector, IntSource source, bool hasError, uint32_t error);

    void ProtectedInterrupt(uint8_t vector, IntSource source, bool hasError, uint32_t error);

    void DeliverException(const PcFault& fault);

    void TripleFault();

    void ReadTssStack(int level, uint16_t& ss, uint32_t& esp);

    void CheckNewStack(uint16_t ss, int level, PcSegment& cache, uint32_t extBit, bool taskFault);

    void TaskSwitch(uint16_t sel, TaskSource source);

    void JumpFar(uint16_t sel, uint32_t off, bool call, int bits);

    void RetFar(int bits, uint16_t imm);

    void Iret(int bits);

    bool IoAllowed(uint16_t port, int bytes);

    void CheckIo(uint16_t port, int bytes);


    // ---- декодер (PcCpuExec.cpp) ----

    void Execute();

    // быстрый путь 32-битного кода без префиксов; false — инструкцию выполнит Execute
    bool Fast32();

    // 16-битный код: побитовый сдвиг DX:AX в цикле (shl ax,1 / rcl dx,1 / loop; shr|sar dx,1 / rcr ax,1 / loop —
    // помощники 16-битных компиляторов, ~35% команд загрузчика Windows) — все проходы, кроме последнего, одним сдвигом.
    // Возвращает число «выполненных» команд (0 — не тот случай). Отладка: DIMOBOX_NOIDIOM16=1
    int ShiftLoop16();

    // 16-битный код без префиксов (загрузчик Windows, DOS): частые команды — быстрым путём, как Fast32.
    // Отладка: DIMOBOX_NOFAST16=1
    bool Fast16();
    uint32_t FastModRM16(const uint8_t* p, ModRM& mr);
    void Set16(int i, uint32_t v) { r[i] = (r[i] & 0xFFFF0000u) | (v & 0xFFFFu); }

public:

    // ---- JIT (PcJit.cpp): блоки 32-битного кода с плоскими сегментами -> машинный код x64 ----

    bool jitEnabled = true;

    // выполнить блоки с текущего EIP (не больше limit инструкций); false — блока нет (интерпретатор);
    // n — сколько инструкций выполнено
    bool JitRun(int& n, int limit);



    // эпоха для быстрой таблицы по адресу блока
    uint32_t JitEpochFor(bool longMode) const { return longMode && !(ripHigh & 0x80000000u) ? jitUserEpoch : jitEpoch; }

    // запись CR3 в long mode: TLB целиком, эпоха — только пользовательская
    void FlushTlbUser();

    // смена CR3 с теми же таблицами нижней (пользовательской) половины — KPTI Windows 10 на каждом системном вызове
    // переключает «пользовательский» и «ядерный» CR3 одного процесса: сбрасываются только негрупповые записи ядра,
    // пользовательские страницы, блоки и ячейки переходов живут дальше. Отладка: DIMOBOX_NOSAMEUSER=1
    bool SameUserHalf(uint64_t oldCr3, uint64_t newCr3) const;
    void FlushTlbKernelOnly();
    uint64_t cr3SameUser = 0;   // отладка: сколько смен CR3 прошли без сброса пользовательской половины

    // Windows то и дело уходит из процесса A в системный процесс (нижняя половина PML4 пуста) и возвращается в A:
    // кэши пользовательской половины A «паркуются» (в системном процессе пользовательских адресов нет), при возврате
    // в тот же CR3 с теми же записями PML4 0..255 — снова в деле. Иначе — обычный сброс
    bool userParked = false;
    uint64_t parkedCr3 = 0;
    uint64_t parkedPml4[256] = {};
    bool LowerHalfEmpty(uint64_t cr3Value) const;
    bool Cr3SwitchKeepsUser(uint64_t oldCr3, uint64_t newCr3);

    // Эпоха пользовательских блоков JIT своя у каждого процесса (по CR3). Windows меняет CR3 сотни раз в секунду;
    // раньше каждая смена старила все ячейки быстрых переходов, и при возврате в игру каждый горячий блок шёл через
    // диспетчер (HL2 на телефоне: 263 тыс. раз в секунду). Теперь при возврате в тот же CR3 с той же нижней половиной
    // PML4 (снимок при уходе) эпоха прежняя. Сохраняется только эпоха кода; TLB данных сбрасывается, как раньше.
    // Код по старому физическому адресу безопасен: запись в страницу кода сбрасывает блоки (JitInvalidatePage),
    // INVLPG чистит ячейки своей страницы. Отладка: DIMOBOX_NOUSEREPOCH=1 — старое поведение
    static const int UserEpochSlots = 8;
    struct UserEpochSlot
    {
        uint64_t cr3;           // физический адрес PML4 (0 — пусто)
        uint32_t epoch;
        uint32_t age;
        uint64_t pml4[256];     // нижняя половина PML4 в момент ухода из процесса
    };
    UserEpochSlot userEpochSlots[UserEpochSlots] = {};
    uint32_t userEpochNext = 1;     // последняя выданная эпоха (новые всегда больше всех прежних)
    uint32_t userEpochClock = 0;
    uint64_t userEpochCr3 = 0;      // CR3, к которому относится текущая jitUserEpoch (0 — ни к какому)
    uint64_t userEpochKept = 0;     // отладка: сколько смен CR3 вернули прежнюю эпоху
    uint32_t NewUserEpoch() { userEpochCr3 = 0; return ++userEpochNext; }
    // сброс блоков, TLB, запись в код: все запомненные эпохи недействительны, текущая — новая
    void ForgetUserEpochs();
    uint32_t UserEpochForCr3(uint64_t newCr3);

    // ячейка таблицы быстрых переходов: 1024 группы по страницам x 16 (INVLPG гасит только группу своей страницы)
    // 4096 групп страниц по 64 ячейки (16 на страницу было мало: точки входа одной страницы вытесняли друг друга)
    // jitFastPageBits — сколько бит номера страницы в индексе (12 — 4096 групп, 32 МБ; меньше — таблица компактнее:
    // меньше промахов кэша и TLB хоста при выходах RET/косвенных переходах). Отладка: DIMOBOX_FASTPAGEBITS
    static int JitFastPageBitsInit();
    static inline const int jitFastPageBits = JitFastPageBitsInit();
    // группа — по странице (с битами 24+: ядро и драйверы через 16 МБ не делят группу), ячейка — по младшим битам
    // адреса (соседние точки входа — RET после коротких CALL — в разных ячейках; было (eip >> 2): по 4 байта в одну)
    static uint32_t JitFastGroup(uint32_t eip) { return ((eip >> 12) ^ (eip >> 24)) & ((1u << jitFastPageBits) - 1); }
    static uint32_t JitFastIndex(uint32_t eip) { return (JitFastGroup(eip) << 8) | ((eip ^ (eip >> 8)) & 255); }

    // INVLPG / #PF: забыть быстрые переходы на эту страницу
    void JitForgetFast(uint32_t lin);

    // счётчики (dimocli): входы в JitRun, построенные блоки
    uint64_t jitRuns = 0;
    uint64_t jitCompiles = 0;
    uint64_t jitInvalidations = 0;
    uint64_t jitFastHits = 0;
    // отладка: почему вход в JitRun не попал в таблицу (0 пусто/чужая, 1 эпоха, 2 кольцо/режим, 3 ripHigh) и частые RIP
    uint64_t jitMissWhy[4] = {};
    // отладка (dimocli): почему код блоков вернулся в диспетчер — 0 бюджет, 1 jitStop, 2 сбой, 3 блок по новому RIP
    // уже в таблице быстрых переходов (выход не через неё: после интерпретатора, смены кольца и т. п.), 4 промах таблицы
    uint64_t jitExitWhy[5] = {};
    uint64_t jitCompileNs = 0;          // время компиляции блоков (отладка dimocli)
    uint64_t jitCodeBytes = 0, jitCodeInstrs = 0;    // объём кода 64-битного JIT на команду гостя (отладка)

    // холодный код (JitRun): интерпретатор до перехода, без поиска блоков; счётчики заходов (хэш)
    bool jitCold = false;
    uint8_t jitColdLeft = 0;
    uint8_t jitHeat[65536] = {};
    uint64_t jitNotFlat[6] = {};
    uint64_t jitRunRip[256] = {};
    uint64_t jitMapFinds = 0;
    uint64_t jitFlushes = 0;
    uint64_t* jitPendingSlot = nullptr;
    uint32_t jitPendingTarget = 0;
    uint32_t jitPendingCsBase = 0;
    uint32_t jitPendingSig = 0;
    uint64_t jitPendingStamp = 0;

    // запись в физическую память [a, a + length) вне процессора (DMA): сбросить блоки на этих страницах
    void JitWritten(uint32_t a, uint32_t length);

    // сбросить весь кэш блоков
    void JitFlush();

    struct JitState;

    std::shared_ptr<JitState> jit;

    // страницы ОЗУ с переведённым кодом: запись в них сбрасывает блоки (1), страницы без JIT (2)
    std::vector<uint8_t> jitCode;

    // поля для сгенерированного кода: сбой в блоке, адрес операнда, временные флаги
    PcFault jitFault{};
    uint32_t jitFaultEip = 0;
    uint8_t jitFromFail = 0;

    // запись из блока ARM64 мимо кэша страниц (видеопамять, устройства): адрес, значение, байт
    uint32_t jitArgLin = 0;
    uint32_t jitArgVal = 0;
    uint32_t jitArgBytes = 0;
    static uint32_t PC_JITABI JitSlowStore(PcCpu* c);
    static uint32_t PC_JITABI JitZeroLoop(PcCpu* c);     // цикл обнуления страниц Windows x64 разом (PcJit.cpp)

    // команда x87 из блока ARM64 без общего интерпретатора: jitArgVal = код | modrm << 8, jitArgLin — смещение
    // операнда (сегмент плоский), jitArgBytes — номер сегмента. 0 — готово, 1 — сбой (jitFault)
    static uint32_t PC_JITABI JitFpu(PcCpu* c);        // отладка: JitStep вызван путём отката (промах кэша страниц)
    uint64_t jitInstructions = 0;   // статистика: сколько инструкций выполнено блоками JIT
    uint32_t jitEa = 0;
    uint32_t jitFlags = 0;

    void JitInvalidatePage(uint32_t page);

    __forceinline void JitCheckWrite(uint32_t a, uint32_t size = 1)
    {
        uint32_t page = a >> 12;

        if (page < jitCode.size() && jitCode[page] == 1)
        {
            JitCodeWrite(a, size);
        }

        // блоки других процессоров (только при cpus > 1)
        if (page < jitForeign.size() && jitForeign[page])
        {
            JitForeignWrite(a, size);
        }
    }

    // запись в страницу с переведённым кодом: сброс, только если задеты байты самих блоков
    void JitCodeWrite(uint32_t a, uint32_t size);

    // конец последнего переведённого блока (смещение в странице)
    uint32_t jitBlockEnd = 0;
    // блок — команда на стыке страниц, переведённая нативно: страница хоста второй половины и сколько её байт
    // (JitRun регистрирует блок и на ней — запись туда сбрасывает блок); ~0 — нет
    uint32_t jitCrossPage = ~0u;
    uint32_t jitCrossBytes = 0;
    // «блока нет» не запоминать: команда на стыке, а вторая страница ещё не отображена (после #PF — перевести снова)
    bool jitNoCacheBlock = false;

    // граница смещений ОЗУ хоста, с которыми работает JIT (нижняя память + память выше 4 ГБ)
    uint32_t jitHostLimit = 0;

    // запись в память выше 4 ГБ: страница с переведённым кодом? (по смещению в буфере ОЗУ)
    void JitCheckHigh(const uint8_t* p, uint32_t size);

    // страница с самоизменяющимся кодом: imm32 команды 81h читается из памяти гостя при выполнении
    // (Doom: R_DrawColumn вписывает шаг текстуры в add ebp, imm32 на каждый столбец); физ. адреса таких imm32
    bool jitDynImm = false;
    // служебный порт Dimobox (IN EAX, DX: DX = 5658h, EAX = 'VMXh') — для гостевых дополнений из любого кольца;
    // true — команда выполнена (регистры заполнены), false — обычное чтение порта
    bool Backdoor(uint16_t port, int bytes);

    std::vector<uint32_t> jitDynList;

    // помощники для сгенерированного кода: не бросают исключений, сбой — в jitFault
    static uint32_t PC_JITABI JitStep(PcCpu* c);

    // запись CR8 из блока ARM64 (IRQL понижен): если в IRR есть запрос — jitStop (как интерпретатор)
    static uint32_t PC_JITABI JitCr8Lowered(PcCpu* c);

    // RDTSC из блока ARM64: монотонный виртуальный TSC (как ReadTsc)
    static uint64_t PC_JITABI JitReadTsc(PcCpu* c);

    // промах кэша страниц в JIT: заполнить через обход таблиц (0 — успех, 1 — команда уйдёт в интерпретатор)
    static uint32_t PC_JITABI JitFill64(PcCpu* c, uint64_t lin, uint32_t write);
    static uint32_t PC_JITABI JitReviveFill(PcCpu* c, uint64_t lin);

    // отладка (DIMOBOX_JITSTAT=1): опкод команды, которую выполняет интерпретатор вне блоков
    void JitStatInterp();

private:

    uint8_t* JitCompile(uint32_t startEip, uint32_t lin, const uint8_t* code, uint32_t sig);
    uint8_t* JitCompile64(uint32_t startEip, uint32_t lin, const uint8_t* code);
    uint8_t* JitCompileSeg(uint32_t startEip, uint32_t lin, const uint8_t* code, uint32_t sig);   // ARM64: 16-битный и сегментный код

    // страница кода в кэш выборки 64-битного режима (без сдвига RIP); сбой — исключение
    void FillFetch64(uint64_t rip);
    uint8_t FetchSlow64(uint64_t rip);

    uint32_t FastModRM(const uint8_t* p, ModRM& mr);

    void Execute0F();

    void DecodeModRM(ModRM& m);

    // 64-битный режим (PcCpu64.cpp)
    void DecodeModRM64(ModRM& m);

    void InterruptLong(uint8_t vector, IntSource source, bool hasError, uint32_t error);

    uint32_t ReadE(int bits, const ModRM& m);

    void WriteE(int bits, const ModRM& m, uint32_t v);

    uint32_t GetReg(int bits, int index);

    void SetReg(int bits, int index, uint32_t v);

    uint32_t Alu(int op, int bits, uint32_t a, uint32_t b);

    uint32_t Shift(int op, int bits, uint32_t v, uint32_t count);

    uint32_t IncDec(int bits, uint32_t v, bool inc);

    void Group3(int bits, const ModRM& m);

    void Group5(int bits, const ModRM& m);

    void StringOp(uint8_t opcode);

    void Divide(int bits, uint32_t divisor, bool signedDiv);

    uint32_t DoubleShift(int bits, uint32_t dst, uint32_t src, uint32_t count, bool left);

    void BitOp(int kind, int bits, const ModRM& m, uint32_t bit, bool fromRegister);

    void Group6(const ModRM& m);

    void Group7(const ModRM& m);

    void MovCr(bool toCr, int crIndex, int regIndex);

    void Cpuid();

    void Sysenter();

    void Sysexit();

    // плоский сегмент 0..4 ГБ (SYSENTER/SYSEXIT)
    void FlatSeg(int s, uint16_t sel, uint8_t access);

    void FxSave(const ModRM& mr);

    // SSE/SSE2 (PcCpuSse.cpp): false — опкод не SSE
    bool ExecuteSse(uint8_t op);

    bool ExecuteMmx(uint8_t op);

    // целочисленная операция 0F 60..FE над 128 битами (или 64 для MMX); false — нет такой
    bool SseIntegerOp(uint8_t op, const union Xmm& d, const union Xmm& s, union Xmm& res, bool mmx);

    void SseRead(const ModRM& mr, union Xmm& v, int bytes, bool aligned);

    void SseWrite(const ModRM& mr, const union Xmm& v, int bytes, bool aligned);

    // регистр общего назначения в SSE/MMX: в 64-битном режиме REX.W — 64 бита (MOVQ r64, CVTSI2SD r64...),
    // запись 32-битного значения обнуляет старшую половину (как у любой 32-битной записи в x86-64)
    bool SseWide() const { return decode64 && (rex & 8); }
    uint64_t SseGpr(int i) const { return SseWide() ? g[i] : (uint64_t)r[i]; }
    void SseSetGpr(int i, uint64_t v) { if (decode64) g[i] = SseWide() ? v : (uint32_t)v; else r[i] = (uint32_t)v; }
    uint64_t SseRm(const ModRM& mr);
    void SseSetRm(const ModRM& mr, uint64_t v);

    void FxRestore(const ModRM& mr);

    // остальные MSR: хранятся, как записал гость
    std::vector<std::pair<uint32_t, uint64_t>> msrStore;

    uint64_t ReadMsr(uint32_t index);

    void WriteMsr(uint32_t index, uint64_t value);

    void Lar(bool lsl);

    void Verify(const ModRM& m, bool write);

    void LoadFarPointer(int s);

    void Enter();

    // ---- x87 (PcCpuFpu.cpp) ----

    void Fpu(uint8_t opcode);

    void FpuReset();

    void FpuCheckPending();

    bool FpuRaise(uint16_t flags);

    double& FpuReg(int i) { return fpu.st[(fpu.top + i) & 7]; }

    bool FpuEmpty(int i) const { return fpu.tag[(fpu.top + i) & 7] == 3; }

    void FpuSetTag(int i);

    bool FpuPush(double v);

    void FpuPop();

    bool FpuRead(int i, double& v);

    void FpuStore(int i, double v);

    double FpuArith(int op, double a, double b, bool& ok);

    void FpuCompare(double a, double b, bool unordered, bool toEflags);

    double FpuRound(double v) const;

    double ReadFpuMem(int kind, const ModRM& mr);

    bool WriteFpuInt(int bytes, const ModRM& mr, double v);

    void FpuStoreEnv(const ModRM& mr, bool saveRegs);

    void FpuLoadEnv(const ModRM& mr, bool loadRegs);

    void FpuRegisterOp(uint8_t opcode, int reg, int rm);

    void FpuMemoryOp(uint8_t opcode, const ModRM& mr);

    uint32_t IoIn(uint16_t port, int bytes);

    void IoOut(uint16_t port, uint32_t v, int bytes);


    // Keep this out of the region accessed with fixed offsets by the ARM JIT.
    // Only non-global fills set bits. INVLPG and replacement may leave stale
    // bits, so the flush always checks the current slot before clearing it.
    uint64_t nonGlobalTlb64[Tlb64Size / 64] = {};
    void DropNonGlobal64(bool kernelOnly);

    // Reverse index for cached writes. Keep the arrays after all fields used
    // by native JIT code so the read/write table layouts remain unchanged.
    // Node IDs 1..HostPages64 are long-mode slots, followed by legacy slots.
    // The remaining IDs are list heads. Zero is the end of a chain.
    static constexpr unsigned WriteSlots = HostPages64 + HostPages;
    static constexpr unsigned WriteBuckets = 2048;
    static_assert(WriteSlots + WriteBuckets < 65536);
    uint16_t writeNext[1 + WriteSlots + WriteBuckets] = {};
    uint16_t writePrev[1 + WriteSlots] = {};
    static uint16_t WriteHead(const uint8_t* page)
    {
        const auto key = uintptr_t(page) >> 12;
        return uint16_t(WriteSlots + 1 + ((key ^ (key >> 11)) & (WriteBuckets - 1)));
    }
    void UnlinkWrite(uint16_t node)
    {
        const uint16_t prev = writePrev[node];
        if (!prev) return;
        const uint16_t next = writeNext[node];
        writeNext[prev] = next;
        if (next) writePrev[next] = prev;
        writePrev[node] = 0;
    }
    void IndexWrite(unsigned slot, const uint8_t* page)
    {
        const uint16_t node = uint16_t(slot + 1), head = WriteHead(page);
        if (writePrev[node] == head) return;
        UnlinkWrite(node);
        const uint16_t old = writeNext[head];
        writeNext[node] = old;
        if (old) writePrev[old] = node;
        writePrev[node] = head;
        writeNext[head] = node;
    }

    friend class PcCpuTestAccess;
    friend class PcHyper;
    friend class PcBios;
};
