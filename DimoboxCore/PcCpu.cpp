#include "PcCpu.h"
#include "PcMachine.h"

#include <algorithm>
#include <bit>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <ctime>


// Ядро процессора PC-режима: память (сегменты + страницы), стек, прерывания,
// исключения, переходы между кольцами защиты и переключение задач.
// Декодер инструкций — в PcCpuExec.cpp.


namespace
{

    [[noreturn]] void Fault(uint8_t vector)
    {
        throw PcFault{ vector, false, 0 };
    }

    [[noreturn]] void FaultErr(uint8_t vector, uint32_t error)
    {
        throw PcFault{ vector, true, error };
    }

    [[noreturn]] void GP(uint32_t error) { FaultErr(13, error); }

    [[noreturn]] void TS(uint32_t error) { FaultErr(10, error); }

    [[noreturn]] void NP(uint32_t error) { FaultErr(11, error); }

    [[noreturn]] void SSF(uint32_t error) { FaultErr(12, error); }


    // исключения, двойное наложение которых даёт #DF
    bool IsContributory(int vector)
    {
        return vector == 0 || (vector >= 10 && vector <= 13);
    }

    const uint32_t FlagsMask = 0x00277FD7;

}



PcCpu::PcCpu(PcMachine& machine)
    : m(machine)
{
    Reset();
}



void PcCpu::Reset()
{
    for (uint32_t& x : r)
    {
        x = 0;
    }

    // x86-64: все 16 регистров, long mode выключен, служебный плоский сегмент
    std::memset(g, 0, sizeof(g));
    ripHigh = 0;
    efer = 0;
    cr2High = cr3High = 0;
    fsBase = gsBase = kernelGsBase = 0;
    star = lstar = cstar = fmask = 0;
    gdtBaseHigh = idtBaseHigh = ldtBaseHigh = trBaseHigh = 0;
    decode64 = false;

    PcSegment& flat = seg[Seg64];

    flat.base = 0;
    flat.limit = 0xFFFFFFFF;
    flat.valid = flat.readable = flat.writable = true;
    flat.lo = 0;
    flat.hi = 0xFFFFFFFF;
    // после сброса EDX содержит сигнатуру процессора (как CPUID лист 1)
    r[EDX] = Signature;

    eip = 0xFFF0;
    eflags = 2;

    for (int i = 0; i < 6; i++)
    {
        seg[i] = PcSegment();
    }

    seg[CS].sel = 0xF000;
    seg[CS].base = 0xF0000;
    seg[CS].access = 0x9B;

    ldtr = PcSegment();
    ldtr.valid = false;
    ldtr.access = 0x82;

    tr = PcSegment();
    tr.access = 0x8B;
    tr.valid = false;

    gdtBase = 0;
    gdtLimit = 0xFFFF;
    idtBase = 0;
    idtLimit = 0x3FF;

    cr0 = 0x60000010;
    cr2 = 0;
    cr3 = 0;
    cr4 = 0;

    for (uint32_t& d : dr)
    {
        d = 0;
    }

    dr[6] = 0xFFFF0FF0;
    dr[7] = 0x00000400;

    cpl = 0;
    halted = false;
    inhibitIrq = false;
    inhibitNext = false;
    exceptionDepth = 0;
    lastException = -1;
    SetTsc(0);

    // переведённый код больше не годится: память после сброса могли переписать в обход процессора
    JitFlush();

    FpuReset();

    FlushTlb();
}



void PcCpu::JitCheckHigh(const uint8_t* p, uint32_t size)
{
    uint64_t off = (uint64_t)(p - m.ram);

    if (off < jitHostLimit)
    {
        JitCheckWrite((uint32_t)off, size);
    }
}


void PcCpu::FlushHostPages()
{
    std::memset(readPages, 0, sizeof(readPages));
    std::memset(writePages, 0, sizeof(writePages));
    std::memset(read64, 0, sizeof(read64));
    std::memset(write64, 0, sizeof(write64));
}


void PcCpu::ForgetWriteHost(const uint8_t* hostPage)
{
    static const bool wipeAll = []() { char* v = nullptr; size_t len = 0; _dupenv_s(&v, &len, "DIMOBOX_WIPEWRITE"); bool r = v != nullptr; free(v); return r; }();

    if (wipeAll)
    {
        std::memset(writePages, 0, sizeof(writePages));
        std::memset(write64, 0, sizeof(write64));
        return;
    }

    // A flush may leave stale index nodes. Tags are authoritative. An entry
    // is relinked on every refill, even after a flush or physical remap.
    uint16_t node = writeNext[WriteHead(hostPage)];
    while (node)
    {
        const uint16_t next = writeNext[node];
        if (node <= HostPages64)
        {
            HostPage64& e = write64[node - 1];
            const uint64_t linPage = ((e.tag & ~(1ull << 63)) - 1) << 12;
            if (e.tag && uintptr_t(e.host) + uintptr_t(linPage) == uintptr_t(hostPage))
                e.tag = 0;
            if (!e.tag) UnlinkWrite(node);
        }
        else
        {
            auto& e = writePages[node - HostPages64 - 1];
            if (e.tag && e.host == hostPage) e.tag = 0;
            if (!e.tag) UnlinkWrite(node);
        }
        node = next;
    }
}


bool PcCpu::SameUserHalf(uint64_t oldCr3, uint64_t newCr3) const
{
    static const bool off = []() { char* v = nullptr; size_t len = 0; _dupenv_s(&v, &len, "DIMOBOX_NOSAMEUSER"); bool r = v != nullptr; free(v); return r; }();

    // тот же CR3 — гость нарочно сбрасывает TLB; PCID не поддерживаем — бит 63 не смотрим
    const uint64_t mask = 0x000FFFFFFFFFF000ull;
    const uint64_t a = oldCr3 & mask, b = newCr3 & mask;

    if (off || a == b || !(efer & EferLma) || !(cr4 & Cr4PGE) || !(cr0 & Cr0PG))
    {
        return false;
    }

    if (a + 4096 > m.ramSize || b + 4096 > m.ramSize)
    {
        return false;
    }

    // записи PML4 0..255 — нижняя половина адресов
    bool same = std::memcmp(m.ram + a, m.ram + b, 256 * 8) == 0;

    // отладка: DIMOBOX_CR3LOG=N — первые N смен CR3 (сколько записей нижней половины различаются)
    static int logLeft = []() { char* v = nullptr; size_t len = 0; _dupenv_s(&v, &len, "DIMOBOX_CR3LOG"); int r = v ? std::atoi(v) : 0; free(v); return r; }();

    if (logLeft > 0)
    {
        logLeft--;
        int diff = 0, first = -1;
        const uint64_t* pa = (const uint64_t*)(m.ram + a);
        const uint64_t* pb = (const uint64_t*)(m.ram + b);

        for (int i = 0; i < 512; i++)
        {
            if (pa[i] != pb[i]) { if (i < 256) diff++; if (first < 0) first = i; }
        }

        std::printf("cr3 %llx -> %llx: low diff %d first %d [%llx %llx] cpl %d\n", (unsigned long long)oldCr3, (unsigned long long)newCr3, diff, first,
            first >= 0 ? (unsigned long long)pa[first] : 0ull, first >= 0 ? (unsigned long long)pb[first] : 0ull, cpl);
    }

    return same;
}


bool PcCpu::LowerHalfEmpty(uint64_t cr3Value) const
{
    const uint64_t a = cr3Value & 0x000FFFFFFFFFF000ull;

    if (a + 4096 > m.ramSize)
    {
        return false;
    }

    const uint64_t* p = (const uint64_t*)(m.ram + a);

    for (int i = 0; i < 256; i++)
    {
        if (p[i])
        {
            return false;
        }
    }

    return true;
}


bool PcCpu::Cr3SwitchKeepsUser(uint64_t oldCr3, uint64_t newCr3)
{
    // ВЫКЛЮЧЕНО по умолчанию (включить: DIMOBOX_SAMEUSER=1). Сверка только PML4 не видит правок нижних уровней
    // таблиц процесса, пока он не текущий (Windows не сбрасывает TLB чужого процесса — надеется на смену CR3):
    // устаревшие записи давали случайные 0xC0000005 при старте процессов Win7 x64 (audit.exe, regsvr32, winlogon ->
    // синий экран C000021A) — на телефоне при каждой загрузке, на ПК без VT-x через раз
    static const bool off = []() { char* v = nullptr; size_t len = 0; _dupenv_s(&v, &len, "DIMOBOX_SAMEUSER"); bool r = !(v && v[0] == '1'); free(v); return r; }();
    const uint64_t mask = 0x000FFFFFFFFFF000ull;

    if (off || !(efer & EferLma) || !(cr4 & Cr4PGE) || !(cr0 & Cr0PG) || (oldCr3 & mask) == (newCr3 & mask))
    {
        userParked = false;
        return false;
    }

    const uint64_t b = newCr3 & mask;

    // возврат из системного процесса в тот же процесс, его записи PML4 нижней половины не менялись
    if (userParked)
    {
        userParked = false;

        if ((parkedCr3 & mask) == b && b + 4096 <= m.ramSize && std::memcmp(parkedPml4, m.ram + b, sizeof(parkedPml4)) == 0)
        {
            return true;
        }

        return SameUserHalf(oldCr3, newCr3);
    }

    // уход в системный процесс: нижняя половина нового CR3 пуста — кэши A не нужны, но и не вредны
    const uint64_t a = oldCr3 & mask;

    if (a + 4096 <= m.ramSize && !LowerHalfEmpty(oldCr3) && LowerHalfEmpty(newCr3))
    {
        userParked = true;
        parkedCr3 = oldCr3;
        std::memcpy(parkedPml4, m.ram + a, sizeof(parkedPml4));
        return true;
    }

    return SameUserHalf(oldCr3, newCr3);
}


void PcCpu::DropNonGlobal64(bool kernelOnly)
{
    static_assert(Tlb64Size % 64 == 0);
    for (unsigned group = 0; group < Tlb64Size / 64; ++group)
    {
        uint64_t pending = nonGlobalTlb64[group];
        if (!pending) continue;
        uint64_t keep = 0;
        while (pending)
        {
            const unsigned bit = std::countr_zero(pending);
            pending &= pending - 1;
            Tlb64& t = tlb64[group * 64 + bit];
            if (!t.tag || (t.perm & 0x10)) continue;
            if (kernelOnly && !((t.tag - 1) & (1ull << 35)))
                keep |= 1ull << bit;
            else
                t.tag = 0;
        }
        nonGlobalTlb64[group] = keep;
    }
}

void PcCpu::FlushTlbKernelOnly()
{
    tlbFlushes++;

    if (tlb32Used)
    {
        std::memset(tlb, 0, sizeof(tlb));
        std::memset(readPages, 0, sizeof(readPages));
        std::memset(writePages, 0, sizeof(writePages));
        tlb32Used = false;
    }

    // верхняя половина: номер страницы с битом 35 (бит 47 адреса)
    auto upper = [](uint64_t page) { return ((page >> 35) & 1) != 0; };

    DropNonGlobal64(true);

    // read64/write64: записи нижней половины живут и остаются в списке «заполненных после смены» (их проверит
    // следующая настоящая смена процесса); записи ядра — как в FlushTlbUser
    auto check = [&](HostPage64* h) -> bool
    {
        if (!h->tag)
        {
            return false;
        }

        const uint64_t page = (h->tag & ~(1ull << 63)) - 1;

        if (!upper(page))
        {
            return true;
        }

        const Tlb64& t = tlb64[page & (Tlb64Size - 1)];

        if (!(t.tag && (t.perm & 0x10) && t.tag == page + 1))
        {
            h->tag = 0;
        }

        return false;
    };

    if (dirty64Count <= DirtyMax64)
    {
        uint32_t keep = 0;

        for (uint32_t i = 0; i < dirty64Count; i++)
        {
            uint32_t d = dirty64[i];

            if (check(&((d & 0x1000) ? write64 : read64)[d & (HostPages64 - 1)]))
            {
                dirty64[keep++] = d;
            }
        }

        dirty64Count = keep;
    }
    else
    {
        for (int i = 0; i < HostPages64; i++)
        {
            check(&read64[i]);
            check(&write64[i]);
        }
    }

    fetchLin64 = ~0ull;
    fetchHost64 = nullptr;
    fetchLin = 0xFFFFFFFF;
    fetchHost = nullptr;
}


void PcCpu::FlushTlbUser()
{
    userParked = false;

    // отладка: DIMOBOX_NOSPLIT=1 — смена CR3 сбрасывает и блоки ядра
    static const bool noSplit = []() { char* v = nullptr; size_t len = 0; _dupenv_s(&v, &len, "DIMOBOX_NOSPLIT"); bool r = v != nullptr; free(v); return r; }();
    uint32_t keep = jitEpoch;

    if (noSplit || !(cr4 & Cr4PGE) || !(efer & EferLma))
    {
        FlushTlb();

        // long mode: блоки ядра остаются годными. 32 бита: эпоха одна на всё, сохранять нельзя — иначе таблица быстрых
        // переходов выдаст блок другого процесса с тем же EIP
        if (!noSplit && (efer & EferLma))
        {
            jitEpoch = keep;
        }

        return;
    }

    // long mode с CR4.PGE: глобальные страницы (ядро Windows и Linux) переживают смену CR3, как у процессора.
    // Записи read64/write64 живут, если tlb64 держит ту же страницу глобальной (проверка по номеру страницы из тега)
    tlbFlushes++;
    jitUserEpoch = UserEpochForCr3(((uint64_t)cr3High << 32) | cr3);

    // 32-битные кэши (64 КБ) — только если их заполняли: в 64-битной Windows они почти всегда пусты, а CR3
    // меняется тысячи раз в секунду
    if (tlb32Used)
    {
        std::memset(tlb, 0, sizeof(tlb));
        std::memset(readPages, 0, sizeof(readPages));
        std::memset(writePages, 0, sizeof(writePages));
        tlb32Used = false;
    }

    DropNonGlobal64(false);

    // read64/write64 (размер HostPages64): запись живёт, если её страница глобальная и tlb64 держит ту же страницу.
    // Проверяются только записи, заполненные после прошлой смены (остальные её уже пережили — глобальные)
    auto check = [&](HostPage64* h)
    {
        if (h->tag)
        {
            const uint64_t page = (h->tag & ~(1ull << 63)) - 1;
            const Tlb64& t = tlb64[page & (Tlb64Size - 1)];

            if (!(t.tag && (t.perm & 0x10) && t.tag == page + 1))
            {
                h->tag = 0;
            }
        }
    };

    if (dirty64Count <= DirtyMax64)
    {
        for (uint32_t i = 0; i < dirty64Count; i++)
        {
            uint32_t d = dirty64[i];
            check(&((d & 0x1000) ? write64 : read64)[d & (HostPages64 - 1)]);
        }
    }
    else
    {
        for (int i = 0; i < HostPages64; i++)
        {
            check(&read64[i]);
            check(&write64[i]);
        }
    }

    dirty64Count = 0;

    fetchLin64 = ~0ull;
    fetchHost64 = nullptr;
    fetchLin = 0xFFFFFFFF;
    fetchHost = nullptr;
}


void PcCpu::ForgetUserEpochs()
{
    for (int i = 0; i < UserEpochSlots; i++)
    {
        userEpochSlots[i].cr3 = 0;
    }

    jitUserEpoch = NewUserEpoch();
}


// Смена CR3 в long mode: эпоха пользовательских блоков нового процесса (см. PcCpu.h, UserEpochSlot)
uint32_t PcCpu::UserEpochForCr3(uint64_t newCr3)
{
    static const bool off = []() { char* v = nullptr; size_t len = 0; _dupenv_s(&v, &len, "DIMOBOX_NOUSEREPOCH"); bool r = v != nullptr; free(v); return r; }();
    const uint64_t mask = 0x000FFFFFFFFFF000ull;
    const uint64_t b = newCr3 & mask;
    const size_t half = sizeof(userEpochSlots[0].pml4);

    if (off || b == 0 || b + 4096 > m.ramSize)
    {
        ForgetUserEpochs();
        return jitUserEpoch;
    }

    // уход из процесса: снимок нижней половины его PML4 (по нему при возврате видно, что адресное пространство то же)
    if (userEpochCr3 && userEpochCr3 != b)
    {
        for (int i = 0; i < UserEpochSlots; i++)
        {
            if (userEpochSlots[i].cr3 == userEpochCr3)
            {
                std::memcpy(userEpochSlots[i].pml4, m.ram + userEpochCr3, half);
                break;
            }
        }
    }

    UserEpochSlot* slot = nullptr;

    for (int i = 0; i < UserEpochSlots; i++)
    {
        if (userEpochSlots[i].cr3 == b)
        {
            slot = &userEpochSlots[i];
            break;
        }
    }

    // возврат в процесс: та же PML4 — прежняя эпоха. Перезапись того же CR3 (сброс TLB гостем) — всегда новая
    if (slot && b != userEpochCr3 && std::memcmp(slot->pml4, m.ram + b, half) == 0)
    {
        slot->age = ++userEpochClock;
        userEpochCr3 = b;
        userEpochKept++;
        return slot->epoch;
    }

    if (!slot)
    {
        slot = &userEpochSlots[0];

        for (int i = 1; i < UserEpochSlots; i++)
        {
            if (userEpochSlots[i].age < slot->age)
            {
                slot = &userEpochSlots[i];
            }
        }
    }

    const uint32_t e = NewUserEpoch();
    slot->cr3 = b;
    slot->epoch = e;
    slot->age = ++userEpochClock;
    userEpochCr3 = b;
    return e;
}


// Переход из режима совместимости (32-битный код в long mode) в 64-битный. Настоящий процессор при 32-битной записи
// в регистр в режиме совместимости обнуляет его старшие 32 бита; наш 32-битный интерпретатор пишет только младшую
// половину (r[]). WOW64 Windows x64 на это опирается: 32-битная заглушка кладёт номер вызова в ECX, а wow64cpu после
// jmp far 33:... делает jmp [r15+rcx*8] — с мусором в старшей половине RCX любой 32-битный процесс падал с 0xC0000005.
// Обнуляем старшие половины RAX..RDI (R8..R15 32-битному коду недоступны и сохраняются, как у процессора)
void PcCpu::CompatToLong()
{
    for (int i = 0; i < 8; i++)
    {
        g[i] &= 0xFFFFFFFFull;
    }
}


void PcCpu::FlushTlb()
{
    userParked = false;

    tlbFlushes++;
    jitEpoch++;
    ForgetUserEpochs();
    std::memset(tlb, 0, sizeof(tlb));
    std::memset(tlb64, 0, sizeof(tlb64));
    std::memset(nonGlobalTlb64, 0, sizeof(nonGlobalTlb64));
    fetchLin64 = ~0ull;
    fetchHost64 = nullptr;
    std::memset(largeRegions, 0, sizeof(largeRegions));
    largeGiant = false;
    std::memset(readPages, 0, sizeof(readPages));
    std::memset(writePages, 0, sizeof(writePages));
    std::memset(read64, 0, sizeof(read64));
    std::memset(write64, 0, sizeof(write64));

    fetchLin = 0xFFFFFFFF;
    fetchHost = nullptr;
}



void PcCpu::HleWait()
{
    eip = startEip;
    halted = true;
}



void PcCpu::SetStackedFlag(uint32_t flag, bool on)
{
    // обработчик INT: [SP] = IP, [SP+2] = CS, [SP+4] = FLAGS (16-битный кадр BIOS)
    uint32_t lin = seg[SS].base + ((Sp() + 4) & (seg[SS].big ? 0xFFFFFFFF : 0xFFFF));

    uint16_t flags = ReadLin16(lin);

    flags = on ? (uint16_t)(flags | flag) : (uint16_t)(flags & ~flag);

    WriteLin16(lin, flags);
}



// ============================================================
// Физическая память
// ============================================================

uint8_t PcCpu::PhysRead8(uint64_t address)
{
    if (address >> 32)
    {
        const uint8_t* p = m.HighPtr(address);

        return p ? *p : 0xFF;
    }

    uint32_t a = (uint32_t)address & m.a20Mask;

    if (m.IsFast(a))
    {
        return m.ram[a];
    }

    return m.ReadPhysSlow(a);
}


uint16_t PcCpu::PhysRead16(uint64_t address)
{
    if (address >> 32)
    {
        return (uint16_t)(PhysRead8(address) | (PhysRead8(address + 1) << 8));
    }

    uint32_t a = (uint32_t)address & m.a20Mask;

    if ((a & 0xFFF) != 0xFFF && m.IsFast(a))
    {
        uint16_t v;
        std::memcpy(&v, m.ram + a, 2);
        return v;
    }

    return (uint16_t)(PhysRead8(a) | (PhysRead8(a + 1) << 8));
}


uint32_t PcCpu::PhysRead32(uint64_t address)
{
    if (address >> 32)
    {
        const uint8_t* p = m.HighPtr(address);

        if (p && (address & 0xFFF) <= 0xFFC)
        {
            uint32_t v;
            std::memcpy(&v, p, 4);
            return v;
        }

        return (uint32_t)PhysRead16(address) | ((uint32_t)PhysRead16(address + 2) << 16);
    }

    uint32_t a = (uint32_t)address & m.a20Mask;

    if ((a & 0xFFF) <= 0xFFC && m.IsFast(a))
    {
        uint32_t v;
        std::memcpy(&v, m.ram + a, 4);
        return v;
    }

    if (a >= m.ramSize && !(a & 3))
    {
        uint32_t v;

        if (m.MmioRead32(a, v))
        {
            return v;
        }
    }

    return (uint32_t)PhysRead16(a) | ((uint32_t)PhysRead16(a + 2) << 16);
}


uint32_t PcCpu::CpuSignature() const
{
    // отладка: DIMOBOX_CPUSIG=<hex> — другая сигнатура
    static const uint32_t forced = []() { char* v = nullptr; size_t len = 0; _dupenv_s(&v, &len, "DIMOBOX_CPUSIG"); uint32_t x = v ? (uint32_t)strtoul(v, nullptr, 16) : 0; free(v); return x; }();

    if (forced)
    {
        return forced;
    }

    return m.config.cpu64 ? 0x000206A7 : Signature;
}


int64_t PcCpu::clockSkewNs = 0;


uint64_t PcCpu::HostNs()
{
    // отладка: DIMOBOX_CLOCKX=N — часы гостя идут в N раз быстрее (опыт: упирается ли загрузка в ожидания по времени)
    static const uint64_t scale = []() { char* v = nullptr; size_t len = 0; _dupenv_s(&v, &len, "DIMOBOX_CLOCKX"); uint64_t r = v ? (uint64_t)std::atoi(v) : 1; free(v); return r ? r : 1; }();
    static const uint64_t origin = (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    uint64_t now = (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();

    if (scale != 1)
    {
        now = origin + (now - origin) * scale;
    }

    return now + (uint64_t)clockSkewNs;
}


int PcCpu::DebugByte64(uint64_t lin)
{
    uint32_t savedCr2 = cr2;
    uint32_t savedCr2High = cr2High;

    try
    {
        uint8_t perm = 0;
        uint64_t phys = Walk4(lin, false, false, perm);

        cr2 = savedCr2;
        cr2High = savedCr2High;
        return phys < m.ramSize ? m.ram[phys] : -1;
    }
    catch (...)
    {
        cr2 = savedCr2;
        cr2High = savedCr2High;
        return -1;
    }
}


int PcCpu::DebugByte(uint32_t lin)
{
    if (!(cr0 & 0x80000000u))
    {
        return lin < m.ramSize ? m.ram[lin] : -1;
    }

    // в x86-64 адрес 32-битный — читать нечего (и обход таблиц испортил бы старшую половину CR2)
    if (LongMode())
    {
        return -1;
    }

    // CR2 целиком: отладочное чтение не должно менять адрес, который увидит обработчик #PF гостя
    uint32_t savedCr2 = cr2;
    uint32_t savedCr2High = cr2High;

    try
    {
        uint64_t phys = Walk(lin, false, false);

        cr2 = savedCr2;
        cr2High = savedCr2High;
        return phys < m.ramSize ? m.ram[phys] : -1;
    }
    catch (...)
    {
        cr2 = savedCr2;
        cr2High = savedCr2High;
        return -1;
    }
}


std::string PcCpu::DebugModule(uint32_t lin)
{
    auto rd32 = [&](uint32_t a) -> int64_t
    {
        int b0 = DebugByte(a);
        int b1 = DebugByte(a + 1);
        int b2 = DebugByte(a + 2);
        int b3 = DebugByte(a + 3);

        return b0 < 0 || b1 < 0 || b2 < 0 || b3 < 0 ? -1 : (int64_t)(uint32_t)(b0 | b1 << 8 | b2 << 16 | b3 << 24);
    };

    // начало образа: заголовок MZ/PE на границе страницы ниже адреса (до 16 МБ)
    for (uint32_t p = lin & ~0xFFFu, n = 0; n < 4096; p -= 0x1000, n++)
    {
        if (DebugByte(p) != 'M' || DebugByte(p + 1) != 'Z')
        {
            continue;
        }

        int64_t pe = rd32(p + 0x3C);

        if (pe < 0 || pe > 0x1000 || rd32(p + (uint32_t)pe) != 0x00004550)
        {
            continue;
        }

        int64_t size = rd32(p + (uint32_t)pe + 0x50);

        if (size <= 0 || lin - p >= (uint64_t)size)
        {
            return "";
        }

        // имя PDB из записи отладки RSDS
        for (uint32_t a = p; a + 64 < p + (uint32_t)std::min<int64_t>(size, 0x800000); a += 4)
        {
            if (rd32(a) == 0x53445352)      // "RSDS"
            {
                std::string name;

                for (uint32_t i = 24; i < 24 + 200; i++)
                {
                    int c = DebugByte(a + i);

                    if (c <= 0)
                    {
                        break;
                    }

                    name += (char)c;
                }

                if (!name.empty())
                {
                    char buffer[32];

                    std::snprintf(buffer, sizeof(buffer), "+%X ", lin - p);
                    return std::string(buffer) + name.substr(name.find_last_of("\\/") == std::string::npos ? 0 : name.find_last_of("\\/") + 1);
                }
            }
        }

        return "";
    }

    return "";
}


// отладка: RIP и 12 значений со стека x86-64 (кто вызвал DbgBreakPoint и т. п.)
void PcCpu::DebugStack64(const char* why)
{
    static int shown = 0;

    if (!pcTrace || !LongMode() || ++shown > 8)
    {
        return;
    }

    std::fprintf(pcTrace, "%s at %016llX rsp %016llX, stack:", why, (unsigned long long)Rip(), (unsigned long long)g[4]);

    uint32_t saved = cr2;
    uint32_t savedHigh = cr2High;

    for (int i = 0; i < 12; i++)
    {
        uint64_t v = 0;

        try
        {
            uint8_t perm = 0;
            uint64_t phys = Walk4(g[4] + (uint64_t)i * 8, false, false, perm);

            if (phys + 8 <= m.ramSize)
            {
                std::memcpy(&v, m.ram + phys, 8);
            }
        }
        catch (...)
        {
        }

        std::fprintf(pcTrace, " %016llX", (unsigned long long)v);
    }

    cr2 = saved;
    cr2High = savedHigh;
    std::fprintf(pcTrace, "\n");
    std::fflush(pcTrace);
}


void PcCpu::DumpHistory(const char* why)
{
    if (!pcTrace)
    {
        return;
    }

    std::fprintf(pcTrace, "%s at %04X:%08X eax=%08X ebx=%08X ecx=%08X edx=%08X esi=%08X edi=%08X ebp=%08X esp=%08X cr2=%08X cr3=%08X "
        "cr4=%08X fl=%08X\njumps (from -> to):", why, seg[CS].sel, startEip, r[EAX], r[EBX], r[ECX], r[EDX], r[ESI], r[EDI], r[EBP],
        r[ESP], (uint32_t)cr2, (uint32_t)cr3, (uint32_t)cr4, eflags);

    int shown = 0;

    for (uint32_t i = 1; i < 4096; i++)
    {
        uint32_t k = (historyIndex + i) & 4095;
        uint32_t p = (k - 1) & 4095;

        if (historyCs[k] != historyCs[p] || historyEip[k] < historyEip[p] || historyEip[k] > historyEip[p] + 15)
        {
            std::fprintf(pcTrace, "%s%04X:%08X->%04X:%08X", shown++ % 4 ? "  " : "\n  ", historyCs[p], historyEip[p], historyCs[k],
                historyEip[k]);
        }
    }

    // код вокруг текущей инструкции
    std::fprintf(pcTrace, "\ncode at %08X (-32..+16):", seg[CS].base + startEip);

    for (int i = -32; i < 16; i++)
    {
        int v = DebugByte(seg[CS].base + startEip + (uint32_t)i);

        std::fprintf(pcTrace, i == 0 ? " [%02X" : (v < 0 ? " --" : " %02X"), v);
    }

    // код последних 48 инструкций
    std::fprintf(pcTrace, "\nlast instructions:");

    for (uint32_t i = 4096 - 48; i < 4096; i++)
    {
        uint32_t k = (historyIndex + i) & 4095;

        std::fprintf(pcTrace, "\n  %04X:%08X ", historyCs[k], historyEip[k]);

        for (uint32_t b = 0; b < 10; b++)
        {
            int v = DebugByte(seg[CS].base + historyEip[k] + b);

            std::fprintf(pcTrace, v < 0 ? " --" : " %02X", v);
        }
    }

    std::fprintf(pcTrace, "\nstack:");

    for (uint32_t i = 0; i < 32; i++)
    {
        uint32_t a = seg[SS].base + r[ESP] + i * 4;
        int b0 = DebugByte(a);
        int b1 = DebugByte(a + 1);
        int b2 = DebugByte(a + 2);
        int b3 = DebugByte(a + 3);

        std::fprintf(pcTrace, "%s%08X", i % 8 ? " " : "\n  ", b0 < 0 ? 0xEEEEEEEEu : (uint32_t)(b0 | b1 << 8 | b2 << 16 | b3 << 24));
    }

    // цепочка вызовов по EBP (32 бита): адреса возврата [ebp+4] и модули
    auto dword = [&](uint32_t a) -> uint32_t
    {
        int b0 = DebugByte(a);
        int b1 = DebugByte(a + 1);
        int b2 = DebugByte(a + 2);
        int b3 = DebugByte(a + 3);

        return b0 < 0 || b1 < 0 || b2 < 0 || b3 < 0 ? 0xEEEEEEEEu : (uint32_t)(b0 | b1 << 8 | b2 << 16 | b3 << 24);
    };

    if ((cr0 & 0x80000000u) && !LongMode())
    {
        std::fprintf(pcTrace, "\nebp chain:");

        uint32_t frame = r[EBP];

        for (int f = 0; f < 16 && frame != 0xEEEEEEEEu && frame > 0x1000; f++)
        {
            uint32_t ret = dword(frame + 4);
            std::string name = DebugModule(ret);

            std::fprintf(pcTrace, "\n  %08X %s (args %08X %08X %08X)", ret, name.c_str(), dword(frame + 8), dword(frame + 12), dword(frame + 16));
            frame = dword(frame);
        }
    }

    // модули: текущий адрес, последние переходы и адреса возврата на стеке
    if (cr0 & 0x80000000u)
    {
        std::vector<uint32_t> where = { seg[CS].base + startEip };

        for (uint32_t i = 4096 - 24; i < 4096; i++)
        {
            where.push_back(seg[CS].base + historyEip[(historyIndex + i) & 4095]);
        }

        for (uint32_t i = 0; i < 48; i++)
        {
            uint32_t a = seg[SS].base + r[ESP] + i * 4;
            int b0 = DebugByte(a);
            int b1 = DebugByte(a + 1);
            int b2 = DebugByte(a + 2);
            int b3 = DebugByte(a + 3);

            if (b0 >= 0 && b1 >= 0 && b2 >= 0 && b3 >= 0)
            {
                where.push_back((uint32_t)(b0 | b1 << 8 | b2 << 16 | b3 << 24));
            }
        }

        std::vector<uint32_t> shownPages;

        std::fprintf(pcTrace, "modules:");

        for (uint32_t a : where)
        {
            if (a < 0x80000000u || std::find(shownPages.begin(), shownPages.end(), a >> 16) != shownPages.end())
            {
                continue;
            }

            shownPages.push_back(a >> 16);

            std::string name = DebugModule(a);

            if (!name.empty())
            {
                std::fprintf(pcTrace, "\n  %08X %s", a, name.c_str());
            }
        }
    }

    std::fprintf(pcTrace, "\n");
    std::fflush(pcTrace);
}


void PcCpu::WatchHit(uint32_t a, uint32_t v)
{
    if (pcTrace)
    {
        std::fprintf(pcTrace, "watch: write %08X to %08X at %04X:%08X, a20=%d, recent:", v, a, seg[CS].sel, startEip, m.A20() ? 1 : 0);

        for (uint32_t i = 4096 - 16; i < 4096; i++)
        {
            uint32_t k = (historyIndex + i) & 4095;

            std::fprintf(pcTrace, " %04X:%04X", historyCs[k], historyEip[k]);
        }

        std::fprintf(pcTrace, "\n  eax=%08X ebx=%08X ecx=%08X edx=%08X esi=%08X edi=%08X ebp=%08X esp=%08X ds=%04X es=%04X fl=%08X code:",
            r[EAX], r[EBX], r[ECX], r[EDX], r[ESI], r[EDI], r[EBP], r[ESP], seg[DS].sel, seg[ES].sel, eflags);

        static int dumps = 0;

        if (dumps < 6)
        {
            try
            {
                uint32_t src = seg[DS].base + (r[ESI] & 0xFFFF);

                std::fprintf(pcTrace, " ds.base=%08X ds:si lin=%08X phys=%08llX", seg[DS].base, src,
                    (unsigned long long)Translate(src, false, false));
            }
            catch (...)
            {
            }
        }

        if (dumps++ < 6)
        {
            for (int i = -48; i < 32; i++)
            {
                try
                {
                    std::fprintf(pcTrace, "%s%02X", i == 0 ? " [" : " ", ReadLin8(seg[CS].base + startEip + i));
                }
                catch (...)
                {
                    std::fprintf(pcTrace, " ??");
                }
            }
        }

        std::fprintf(pcTrace, "\n");
    }
}


void PcCpu::PhysWrite8(uint64_t address, uint8_t v)
{
    if (address >> 32)
    {
        if (uint8_t* p = m.HighPtr(address))
        {
            JitCheckHigh(p, 1);
            *p = v;
        }

        return;
    }

    uint32_t a = (uint32_t)address & m.a20Mask;

    if (watchPhys && a == watchPhys)
    {
        WatchHit(a, v);
    }

    JitCheckWrite(a);

    if (m.IsFast(a))
    {
        m.ram[a] = v;
        return;
    }

    m.WritePhysSlow(a, v);
}


void PcCpu::PhysWrite16(uint64_t address, uint16_t v)
{
    if (address >> 32)
    {
        PhysWrite8(address, (uint8_t)v);
        PhysWrite8(address + 1, (uint8_t)(v >> 8));
        return;
    }

    uint32_t a = (uint32_t)address & m.a20Mask;

    if (watchPhys && watchPhys - a < 2)
    {
        WatchHit(a, v);
    }

    JitCheckWrite(a, 2);

    if ((a & 0xFFF) != 0xFFF && m.IsFast(a))
    {
        std::memcpy(m.ram + a, &v, 2);
        return;
    }

    PhysWrite8(a, (uint8_t)v);
    PhysWrite8(a + 1, (uint8_t)(v >> 8));
}


void PcCpu::PhysWrite32(uint64_t address, uint32_t v)
{
    if (address >> 32)
    {
        uint8_t* p = m.HighPtr(address);

        if (p && (address & 0xFFF) <= 0xFFC)
        {
            JitCheckHigh(p, 4);
            std::memcpy(p, &v, 4);
            return;
        }

        PhysWrite16(address, (uint16_t)v);
        PhysWrite16(address + 2, (uint16_t)(v >> 16));
        return;
    }

    uint32_t a = (uint32_t)address & m.a20Mask;

    if (watchPhys && watchPhys - a < 4)
    {
        WatchHit(a, v);
    }

    JitCheckWrite(a, 4);

    if ((a & 0xFFF) <= 0xFFC && m.IsFast(a))
    {
        std::memcpy(m.ram + a, &v, 4);
        return;
    }

    if (a >= m.ramSize && !(a & 3) && m.MmioWrite32(a, v))
    {
        return;
    }

    PhysWrite16(a, (uint16_t)v);
    PhysWrite16(a + 2, (uint16_t)(v >> 16));
}


// ============================================================
// Страничная память
// ============================================================

void PcCpu::PageFault(uint32_t lin, bool present, bool write, bool user, bool fetch)
{
    cr2 = lin;

    FaultErr(14, (present ? 1u : 0u) | (write ? 2u : 0u) | (user ? 4u : 0u) | (fetch ? 0x10u : 0u));
}


uint64_t PcCpu::Translate(uint32_t lin, bool write, bool user)
{
    if (!(cr0 & Cr0PG))
    {
        return lin;
    }

    uint32_t page = lin >> 12;

    const TlbEntry& e = tlb[page & (TlbSize - 1)];

    if (e.tag == page + 1)
    {
        bool ok = true;

        if (user && !(e.perm & 1))
        {
            ok = false;
        }
        else if (write)
        {
            if (!(e.perm & 2) && (user || (cr0 & Cr0WP)))
            {
                ok = false;
            }
            else if (!(e.perm & 4))
            {
                ok = false;     // нужен проход по таблицам, чтобы поставить бит D
            }
        }

        if (ok)
        {
            return e.frame | (lin & 0xFFF);
        }
    }

    return Walk(lin, write, user);
}


uint64_t PcCpu::Walk(uint32_t lin, bool write, bool user)
{
    // режим совместимости long mode: таблицы в 4 уровня
    if (efer & EferLma)
    {
        uint8_t perm;
        uint64_t phys = Walk4(lin, write, user, perm);

        TlbEntry& e = tlb[(lin >> 12) & (TlbSize - 1)];
        tlb32Used = true;

        e.tag = (lin >> 12) + 1;
        e.frame = phys & ~0xFFFull;
        e.perm = perm;

        return phys;
    }

    if (cr4 & Cr4PAE)
    {
        return WalkPae(lin, write, user);
    }

    uint32_t pdeAddr = (cr3 & 0xFFFFF000) | ((lin >> 20) & 0xFFC);

    uint32_t pde = PhysRead32(pdeAddr);

    if (!(pde & 1))
    {
        PageFault(lin, false, write, user);
    }

    uint32_t effective;
    uint32_t frame;
    bool dirty;

    if ((pde & 0x80) && (cr4 & Cr4PSE))
    {
        // страница 4 МБ
        effective = pde;

        bool permUser = (effective & 4) != 0;
        bool permWrite = (effective & 2) != 0;

        if ((user && !permUser) || (write && !permWrite && (user || (cr0 & Cr0WP))))
        {
            PageFault(lin, true, write, user);
        }

        uint32_t updated = pde | 0x20 | (write ? 0x40u : 0u);

        if (updated != pde)
        {
            PteUpdate(pdeAddr, pde, updated);
        }

        frame = (pde & 0xFFC00000) | (lin & 0x003FF000);
        dirty = (updated & 0x40) != 0;
    }
    else
    {
        uint32_t pteAddr = (pde & 0xFFFFF000) | ((lin >> 10) & 0xFFC);

        uint32_t pte = PhysRead32(pteAddr);

        if (!(pte & 1))
        {
            PageFault(lin, false, write, user);
        }

        effective = pde & pte;

        bool permUser = (effective & 4) != 0;
        bool permWrite = (effective & 2) != 0;

        if ((user && !permUser) || (write && !permWrite && (user || (cr0 & Cr0WP))))
        {
            PageFault(lin, true, write, user);
        }

        if (!(pde & 0x20))
        {
            PteUpdate(pdeAddr, pde, pde | 0x20);
        }

        uint32_t updated = pte | 0x20 | (write ? 0x40u : 0u);

        if (updated != pte)
        {
            PteUpdate(pteAddr, pte, updated);
        }

        frame = pte & 0xFFFFF000;
        dirty = (updated & 0x40) != 0;
    }

    TlbEntry& e = tlb[(lin >> 12) & (TlbSize - 1)];
    tlb32Used = true;

    e.tag = (lin >> 12) + 1;
    e.frame = frame;
    e.perm = (uint8_t)(((effective & 4) ? 1 : 0) | ((effective & 2) ? 2 : 0) | (dirty ? 4 : 0));

    return frame | (lin & 0xFFF);
}



uint64_t PcCpu::WalkPae(uint32_t lin, bool write, bool user)
{
    // физические адреса до 36 бит (64 ГБ): старшие биты из второй половины записи
    uint64_t pdpteAddr = (cr3 & 0xFFFFFFE0) + (lin >> 30) * 8;
    uint32_t pdpte = PhysRead32(pdpteAddr);
    uint64_t pdpteHigh = PhysRead32(pdpteAddr + 4) & 0xF;

    if (!(pdpte & 1))
    {
        PageFault(lin, false, write, user);
    }

    uint64_t pdeAddr = ((pdpteHigh << 32) | (pdpte & 0xFFFFF000)) + ((lin >> 21) & 0x1FF) * 8;
    uint32_t pde = PhysRead32(pdeAddr);
    uint32_t pdeHigh = PhysRead32(pdeAddr + 4);

    bool nx = (efer & EferNxe) && (pdeHigh & 0x80000000u);

    if (!(pde & 1))
    {
        PageFault(lin, false, write, user);
    }

    uint32_t effective;
    uint64_t frame;
    bool dirty;

    auto check = [&](uint32_t e)
    {
        bool permUser = (e & 4) != 0;
        bool permWrite = (e & 2) != 0;

        if ((user && !permUser) || (write && !permWrite && (user || (cr0 & Cr0WP))))
        {
            PageFault(lin, true, write, user);
        }
    };

    if (pde & 0x80)
    {
        // страница 2 МБ
        effective = pde;
        check(effective);

        uint32_t updated = pde | 0x20 | (write ? 0x40u : 0u);

        if (updated != pde)
        {
            PteUpdate(pdeAddr, pde, updated);
        }

        frame = ((uint64_t)(pdeHigh & 0xF) << 32) | (pde & 0xFFE00000) | (lin & 0x001FF000);
        dirty = (updated & 0x40) != 0;
    }
    else
    {
        uint64_t pteAddr = (((uint64_t)(pdeHigh & 0xF) << 32) | (pde & 0xFFFFF000)) + ((lin >> 12) & 0x1FF) * 8;
        uint32_t pte = PhysRead32(pteAddr);
        uint32_t pteHigh = PhysRead32(pteAddr + 4);

        nx = nx || ((efer & EferNxe) && (pteHigh & 0x80000000u));

        if (!(pte & 1))
        {
            PageFault(lin, false, write, user);
        }

        effective = pde & pte;
        check(effective);

        if (!(pde & 0x20))
        {
            PteUpdate(pdeAddr, pde, pde | 0x20);
        }

        uint32_t updated = pte | 0x20 | (write ? 0x40u : 0u);

        if (updated != pte)
        {
            PteUpdate(pteAddr, pte, updated);
        }

        frame = ((uint64_t)(pteHigh & 0xF) << 32) | (pte & 0xFFFFF000);
        dirty = (updated & 0x40) != 0;
    }

    TlbEntry& e = tlb[(lin >> 12) & (TlbSize - 1)];
    tlb32Used = true;

    e.tag = (lin >> 12) + 1;
    e.frame = frame;
    e.perm = (uint8_t)(((effective & 4) ? 1 : 0) | ((effective & 2) ? 2 : 0) | (dirty ? 4 : 0) | (nx ? 8 : 0));

    return frame | (lin & 0xFFF);
}


// ============================================================
// Линейная память (через страницы)
// ============================================================

void PcCpu::CachePage(uint32_t lin, uint64_t phys, bool write, bool user)
{
    uint8_t* host = nullptr;

    if (phys >> 32)
    {
        host = m.HighPtr(phys & ~0xFFFull);
    }
    else
    {
        uint32_t page = (uint32_t)phys & ~0xFFFu & m.a20Mask;

        // только обычное ОЗУ: видеопамять, ПЗУ и устройства идут медленным путём
        if (m.IsFast(page) && m.IsFast(page + 0xFFF))
        {
            host = m.ram + page;
        }
        else if (page >= m.ramSize)
        {
            // линейный буфер кадра (VBE/Cirrus без блиттера и сдвигов) — напрямую, как ОЗУ
            host = m.DirectVram(page);
        }
    }

    if (!host)
    {
        return;
    }

    // страница с переведённым JIT кодом: запись только медленным путём (сбрасывает блоки)
    if (write && (uint32_t)(phys >> 12) < jitCode.size() && jitCode[(uint32_t)(phys >> 12)] == 1)
    {
        return;
    }

    // SMP: блоки другого процессора
    if (write && (uint32_t)(phys >> 12) < jitForeign.size() && jitForeign[(uint32_t)(phys >> 12)])
    {
        return;
    }

    // отладка: страницу под наблюдением пишем только медленным путём
    if (write && watchPhys && ((uint32_t)phys & ~0xFFFu) == (watchPhys & ~0xFFFu))
    {
        return;
    }

    HostPage& e = (write ? writePages : readPages)[(lin >> 12) & (HostPages - 1)];
    tlb32Used = true;

    e.tag = ((lin >> 12) + 1) | (user ? 0x80000000u : 0u);
    e.host = host;
    if (write) IndexWrite(HostPages64 + ((lin >> 12) & (HostPages - 1)), host);
}


uint8_t PcCpu::ReadLin8(uint32_t lin, bool user)
{
    uint64_t phys = Translate(lin, false, user);

    CachePage(lin, phys, false, user);

    return PhysRead8(phys);
}


uint16_t PcCpu::ReadLin16(uint32_t lin, bool user)
{
    if ((lin & 0xFFF) != 0xFFF)
    {
        uint64_t phys = Translate(lin, false, user);

        CachePage(lin, phys, false, user);

        return PhysRead16(phys);
    }

    uint64_t p0 = Translate(lin, false, user);
    uint64_t p1 = Translate(lin + 1, false, user);

    return (uint16_t)(PhysRead8(p0) | (PhysRead8(p1) << 8));
}


uint32_t PcCpu::ReadLin32(uint32_t lin, bool user)
{
    if ((lin & 0xFFF) <= 0xFFC)
    {
        uint64_t phys = Translate(lin, false, user);

        CachePage(lin, phys, false, user);

        return PhysRead32(phys);
    }

    uint64_t p[4];

    for (int i = 0; i < 4; i++)
    {
        p[i] = Translate(lin + i, false, user);
    }

    return (uint32_t)PhysRead8(p[0]) | ((uint32_t)PhysRead8(p[1]) << 8) |
        ((uint32_t)PhysRead8(p[2]) << 16) | ((uint32_t)PhysRead8(p[3]) << 24);
}


void PcCpu::WriteLin8(uint32_t lin, uint8_t value, bool user)
{
    uint64_t phys = Translate(lin, true, user);

    CachePage(lin, phys, true, user);

    PhysWrite8(phys, value);
}


void PcCpu::WriteLin16(uint32_t lin, uint16_t value, bool user)
{
    if ((lin & 0xFFF) != 0xFFF)
    {
        uint64_t phys = Translate(lin, true, user);

        CachePage(lin, phys, true, user);

        PhysWrite16(phys, value);
        return;
    }

    // через границу страниц: сначала обе трансляции, потом запись
    uint64_t p0 = Translate(lin, true, user);
    uint64_t p1 = Translate(lin + 1, true, user);

    PhysWrite8(p0, (uint8_t)value);
    PhysWrite8(p1, (uint8_t)(value >> 8));
}


void PcCpu::WriteLin32(uint32_t lin, uint32_t value, bool user)
{
    if ((lin & 0xFFF) <= 0xFFC)
    {
        uint64_t phys = Translate(lin, true, user);

        CachePage(lin, phys, true, user);

        PhysWrite32(phys, value);
        return;
    }

    uint64_t p[4];

    for (int i = 0; i < 4; i++)
    {
        p[i] = Translate(lin + i, true, user);
    }

    for (int i = 0; i < 4; i++)
    {
        PhysWrite8(p[i], (uint8_t)(value >> (8 * i)));
    }
}



// ============================================================
// Сегменты
// ============================================================

void PcCpu::SegFault(int s)
{
    if (s == SS)
    {
        SSF(0);
    }

    GP(0);
}


uint32_t PcCpu::SegAddr(int s, uint32_t off, uint32_t size, bool write)
{
    const PcSegment& sg = seg[s];

    if (!sg.valid ||
        (write ? !sg.writable : !sg.readable) ||
        off < sg.lo ||
        (uint64_t)off + size - 1 > sg.hi)
    {
        SegFault(s);
    }

    return sg.base + off;
}


uint32_t PcCpu::RdN(int bits, int s, uint32_t off)
{
    switch (bits)
    {
    case 8:
        return Rd8(s, off);
    case 16:
        return Rd16(s, off);
    default:
        return Rd32(s, off);
    }
}


void PcCpu::WrN(int bits, int s, uint32_t off, uint32_t v)
{
    switch (bits)
    {
    case 8:
        Wr8(s, off, (uint8_t)v);
        break;
    case 16:
        Wr16(s, off, (uint16_t)v);
        break;
    default:
        Wr32(s, off, v);
        break;
    }
}


bool PcCpu::ReadDesc(uint16_t sel, PcDesc& d, uint32_t* address)
{
    uint32_t base;
    uint32_t limit;

    if (sel & 4)
    {
        if (!ldtr.valid)
        {
            return false;
        }

        base = ldtr.base;
        limit = ldtr.limit;
    }
    else
    {
        base = gdtBase;
        limit = gdtLimit;
    }

    uint32_t index = sel & 0xFFF8u;

    if (index + 7 > limit)
    {
        return false;
    }

    uint32_t a = base + index;

    // long mode: таблицы могут лежать выше 4 ГБ
    if (efer & EferLma)
    {
        uint64_t a64 = ((uint64_t)((sel & 4) ? ldtBaseHigh : gdtBaseHigh) << 32) + a;
        SystemAccess system(*this);

        d.lo = Lin32(a64);
        d.hi = Lin32(a64 + 4);

        if (address)
        {
            *address = a;
        }

        return true;
    }

    // быстрый путь: страница таблицы уже в кэше чтения (16-битный код Windows грузит сегменты постоянно)
    const HostPage& page = readPages[(a >> 12) & (HostPages - 1)];

    if ((a & 0xFFF) <= 0xFF8 && page.tag == (a >> 12) + 1)
    {
        std::memcpy(&d.lo, page.host + (a & 0xFFF), 4);
        std::memcpy(&d.hi, page.host + (a & 0xFFF) + 4, 4);
    }
    else
    {
        SystemAccess system(*this);

        d.lo = ReadLin32(a);
        d.hi = ReadLin32(a + 4);
    }

    if (address)
    {
        *address = a;
    }

    return true;
}


void PcCpu::SetAccessed(uint16_t sel, PcDesc& d)
{
    if (d.IsSystem() || (d.hi & 0x100) || (efer & EferLma))
    {
        return;
    }

    d.hi |= 0x100;

    uint32_t base = (sel & 4) ? ldtr.base : gdtBase;
    SystemAccess system(*this);

    WriteLin8(base + (sel & 0xFFF8u) + 5, (uint8_t)(d.hi >> 8));
}


void PcCpu::ComputeRights(PcSegment& s)
{
    s.lo = 0;
    s.hi = s.limit;

    if (!(s.access & 0x10))
    {
        s.readable = false;
        s.writable = false;
        return;
    }

    if (s.access & 0x08)
    {
        // код: чтение только если бит R, запись никогда
        s.readable = (s.access & 0x02) != 0;
        s.writable = false;
        return;
    }

    s.readable = true;
    s.writable = (s.access & 0x02) != 0;

    if (s.access & 0x04)
    {
        // растущий вниз сегмент: допустимы смещения выше предела
        s.lo = s.limit + 1;
        s.hi = s.big ? 0xFFFFFFFF : 0xFFFF;
    }
}


void PcCpu::CacheFromDesc(PcSegment& s, uint16_t sel, const PcDesc& d)
{
    s.sel = sel;
    s.base = d.Base();
    s.limit = d.Limit();
    s.access = d.Access();
    s.big = (d.hi & 0x00400000) != 0;
    s.valid = true;
    s.code64 = (d.hi & 0x00201800) == 0x00201800;      // S=1, код, L=1

    ComputeRights(s);
}


void PcCpu::LoadSegReal(int s, uint16_t sel)
{
    PcSegment& sg = seg[s];

    sg.sel = sel;
    sg.code64 = false;
    sg.base = (uint32_t)sel << 4;
    sg.valid = true;
    sg.readable = true;
    sg.writable = true;

    if (V86())
    {
        sg.limit = 0xFFFF;
        sg.access = (s == CS) ? 0xFB : 0xF3;
        sg.big = false;
    }

    sg.lo = 0;
    sg.hi = sg.limit;

    if (s == CS)
    {
        fetchLin = 0xFFFFFFFF;
    }
}


void PcCpu::NullSeg(int s)
{
    PcSegment& sg = seg[s];

    sg.sel = 0;
    sg.code64 = false;
    sg.base = 0;
    sg.limit = 0;
    sg.access = 0;
    sg.big = false;
    sg.valid = false;
    sg.readable = false;
    sg.writable = false;
    sg.lo = 1;
    sg.hi = 0;
}


void PcCpu::LoadSeg(int s, uint16_t sel)
{
    if (!ProtectedMode() || V86())
    {
        LoadSegReal(s, sel);
    }
    else
    {
        LoadSegPm(s, sel);
    }

    if (s == SS)
    {
        inhibitNext = true;
    }
}


void PcCpu::LoadSegPm(int s, uint16_t sel)
{
    if ((sel & 0xFFFC) == 0)
    {
        if (s == SS)
        {
            GP(0);
        }

        NullSeg(s);

        seg[s].sel = sel;

        return;
    }

    PcDesc d;

    if (!ReadDesc(sel, d))
    {
        GP(sel & 0xFFFC);
    }

    int rpl = sel & 3;
    int dpl = d.Dpl();

    if (s == SS)
    {
        if (rpl != cpl || dpl != cpl || !d.Writable())
        {
            GP(sel & 0xFFFC);
        }

        if (!d.Present())
        {
            SSF(sel & 0xFFFC);
        }
    }
    else
    {
        if (!(d.IsData() || (d.IsCode() && d.Readable())))
        {
            GP(sel & 0xFFFC);
        }

        if (d.IsData() || !d.Conforming())
        {
            if (rpl > dpl || cpl > dpl)
            {
                GP(sel & 0xFFFC);
            }
        }

        if (!d.Present())
        {
            NP(sel & 0xFFFC);
        }
    }

    SetAccessed(sel, d);

    CacheFromDesc(seg[s], sel, d);
}


void PcCpu::LoadCsPm(uint16_t sel, PcDesc& d, int newCpl)
{
    SetAccessed(sel, d);

    CacheFromDesc(seg[CS], (uint16_t)((sel & 0xFFFC) | newCpl), d);

    cpl = newCpl;

    fetchLin = 0xFFFFFFFF;
}


void PcCpu::ValidateDataSegs()
{
    const int list[4] = { ES, DS, FS, GS };

    for (int s : list)
    {
        PcSegment& sg = seg[s];

        if (!sg.valid)
        {
            continue;
        }

        int dpl = (sg.access >> 5) & 3;

        bool conformingCode = (sg.access & 0x18) == 0x18 && (sg.access & 0x04);

        if (!conformingCode && dpl < cpl)
        {
            NullSeg(s);
        }
    }
}



// ============================================================
// Выборка инструкций
// ============================================================

uint8_t PcCpu::FetchSlow(uint32_t lin)
{
    uint64_t full = Translate(lin, false, UserAccess());

    // NX: исполнение со страницы, где оно запрещено
    if ((cr0 & Cr0PG) && (tlb[(lin >> 12) & (TlbSize - 1)].perm & 8))
    {
        PageFault(lin, true, false, UserAccess(), true);
    }

    if (full >> 32)
    {
        // ОЗУ выше 4 ГБ
        if (const uint8_t* p = m.HighPtr(full & ~0xFFFull))
        {
            fetchLin = lin & ~0xFFFu;
            fetchHost = p;

            return fetchHost[lin & 0xFFF];
        }

        fetchLin = 0xFFFFFFFF;

        return 0xFF;
    }

    uint32_t phys = (uint32_t)full & m.a20Mask;

    uint32_t page = phys & ~0xFFFu;
    if (m.a20Mask == 0xFFFFFFFFu)
    {
        if (const uint8_t* firmware = m.FirmwarePtr(page))
        {
            fetchLin = lin & ~0xFFFu;
            fetchHost = firmware;
            return fetchHost[lin & 0xFFF];
        }
    }

    // страницы ОЗУ и ПЗУ читаются напрямую; видеопамять и пустые адреса — по байту
    if (page < m.ramSize && (page < 0xA0000 || page >= 0xC0000))
    {
        fetchLin = lin & ~0xFFFu;
        fetchHost = m.ram + page;

        return fetchHost[lin & 0xFFF];
    }

    fetchLin = 0xFFFFFFFF;

    return PhysRead8(phys);
}


uint32_t PcCpu::FetchN(int bits)
{
    switch (bits)
    {
    case 8:
        return Fetch8();
    case 16:
        return Fetch16();
    default:
        return Fetch32();
    }
}



// ============================================================
// Стек
// ============================================================

void PcCpu::SetSp(uint32_t v)
{
    if (seg[SS].big)
    {
        r[ESP] = v;
    }
    else
    {
        r[ESP] = (r[ESP] & 0xFFFF0000) | (v & 0xFFFF);
    }
}


void PcCpu::Push(int bits, uint32_t v)
{
    uint32_t bytes = (uint32_t)bits / 8;

    uint32_t sp = seg[SS].big ? r[ESP] - bytes : ((r[ESP] - bytes) & 0xFFFF);

    if (bits == 32)
    {
        Wr32(SS, sp, v);
    }
    else
    {
        Wr16(SS, sp, (uint16_t)v);
    }

    SetSp(sp);
}


uint32_t PcCpu::Pop(int bits)
{
    uint32_t sp = Sp();

    uint32_t v = (bits == 32) ? Rd32(SS, sp) : Rd16(SS, sp);

    SetSp(sp + (uint32_t)bits / 8);

    return v;
}


uint32_t PcCpu::StackPeek(int bits, uint32_t offset)
{
    uint32_t sp = Sp() + offset;

    if (!seg[SS].big)
    {
        sp &= 0xFFFF;
    }

    return (bits == 32) ? Rd32(SS, sp) : Rd16(SS, sp);
}


uint32_t PcCpu::PushFrame(const PcSegment& ss, uint32_t esp, int bits, const uint32_t* values, int count, bool user)
{
    uint32_t bytes = (uint32_t)bits / 8;

    uint32_t sp = ss.big ? esp : (esp & 0xFFFF);

    for (int i = 0; i < count; i++)
    {
        sp = ss.big ? sp - bytes : ((sp - bytes) & 0xFFFF);

        if (!ss.valid || !ss.writable || sp < ss.lo || (uint64_t)sp + bytes - 1 > ss.hi)
        {
            SSF(0);
        }

        uint32_t lin = ss.base + sp;

        if (bits == 32)
        {
            WriteLin32(lin, values[i], user);
        }
        else
        {
            WriteLin16(lin, (uint16_t)values[i], user);
        }
    }

    return ss.big ? sp : ((esp & 0xFFFF0000) | sp);
}



// ============================================================
// Флаги
// ============================================================

void PcCpu::WriteFlags(uint32_t value, uint32_t mask)
{
    uint32_t old = eflags;

    eflags = (((eflags & ~mask) | (value & mask)) & FlagsMask) | 2;

    if ((old ^ eflags) & FlagVM)
    {
        fetchLin = 0xFFFFFFFF;
    }
}


void PcCpu::PopFlagsChecked(int bits, uint32_t value)
{
    uint32_t mask = FlagCF | FlagPF | FlagAF | FlagZF | FlagSF | FlagTF |
        FlagDF | FlagOF | FlagNT | FlagAC | FlagID;

    if (!ProtectedMode())
    {
        mask |= FlagIF | FlagIOPL;
    }
    else if (V86())
    {
        if (Iopl() < 3)
        {
            GP(0);
        }

        mask |= FlagIF;
    }
    else if (cpl == 0)
    {
        mask |= FlagIF | FlagIOPL;
    }
    else if (cpl <= Iopl())
    {
        mask |= FlagIF;
    }

    if (bits == 16)
    {
        mask &= 0xFFFF;
    }

    WriteFlags(value, mask);
}


void PcCpu::SetIretFlags(uint32_t value, int bits, int oldCpl)
{
    uint32_t mask = FlagCF | FlagPF | FlagAF | FlagZF | FlagSF | FlagTF |
        FlagDF | FlagOF | FlagNT | FlagRF | FlagAC | FlagID;

    if (oldCpl <= Iopl())
    {
        mask |= FlagIF;
    }

    if (oldCpl == 0)
    {
        mask |= FlagIOPL;
    }

    if (bits == 16)
    {
        mask &= 0xFFFF;
    }

    WriteFlags(value, mask);
}



// ============================================================
// Главный цикл
// ============================================================

int PcCpu::Run(int budget)
{
    int done = 0;

    while (done < budget)
    {
        // SMP: сообщения других процессоров (сброс блоков, INIT/SIPI); AP до SIPI не работает
        if (smp)
        {
            if (smpAny.load(std::memory_order_acquire))
            {
                SmpDrain();
            }

            if (waitSipi)
            {
                break;
            }
        }

        if (halted && !((eflags & FlagIF) && m.IrqPending(cpuIndex)))
        {
            break;
        }

        // быстрый путь: подряд инструкции без прерываний, трассировки и задержки IRQ
        if (!inhibitIrq && !halted && !(eflags & FlagTF) && !((eflags & FlagIF) && m.IrqPending(cpuIndex)))
        {
            try
            {
                do
                {
                    startEip = eip;
                    savedEsp = r[ESP];
                    savedRsp64 = g[ESP];
                    startRipHigh = ripHigh;
                    savedFlags = eflags;
                    const bool compatMode = (efer & EferLma) && !seg[CS].code64;

                    // блок JIT (любой режим, кроме 64-битного)
#if defined(__aarch64__)
                    // генератор ARM64 знает только 64-битный и плоский 32-битный код: в реальном режиме, V86 и 16-битном
                    // коде не спрашивать JitRun перед каждой командой (загрузчик Windows — 130 млн команд, DOS, Win9x)
                    // 16-битный и сегментный код — тоже (PcJitA64Seg.inc, gJitSegLevel: 1 — защищённый режим, 2 — и реальный/V86)
                    // long mode: 64-битный код и режим совместимости с 32-битными CS и SS (WOW64 — плоский 32-битный генератор)
                    extern const int gJitSegLevel;
                    const bool jitMode = (efer & EferLma) ? (seg[CS].code64 || (seg[CS].big && seg[SS].big)) :
                        ((cr0 & Cr0PE) && !V86() ? ((seg[CS].big && seg[SS].big) || gJitSegLevel >= 1) : gJitSegLevel >= 2);
#else
                    // У генератора x64 нет long mode. Раньше на каждую команду Win10 x64
                    // делали вызов JitRun только затем, чтобы сразу вернуться в интерпретатор.
                    const bool jitMode = PC_JIT_HOST && !(efer & EferLma);
#endif

                    if (jitEnabled && !traceSteps && !jitCold && jitMode)
                    {
                        int n = 0;

                        if (JitRun(n, budget - done))
                        {
                            instructions += (uint64_t)n;
                            jitInstructions += (uint64_t)n;
                            done += n;
                            continue;
                        }
                    }

                    {
                        extern bool PcJitStatOn();
                        static const bool stat = PcJitStatOn();
                        if (stat) JitStatInterp();
                    }

                    // 16-битный код: побитовые сдвиги DX:AX в цикле — разом. Сначала дешёвая проверка первого байта (D1):
                    // вызов ShiftLoop16 перед каждой командой занимал ~5% времени 16-битного загрузчика Windows
                    if (!seg[CS].big && !traceSteps && !(efer & EferLma) && ((seg[CS].base + eip) & ~0xFFFu) == fetchLin &&
                        fetchHost[(seg[CS].base + eip) & 0xFFF] == 0xD1)
                    {
                        if (int bulk = ShiftLoop16())
                        {
                            instructions += (uint64_t)bulk;
                            done += bulk;
                            continue;
                        }
                    }

                    // 32-битный код без префиксов: частые инструкции — быстрым путём; 16-битный — Fast16
                    // отладка: при DIMOBOX_BPRVA быстрые пути выключены — каждая команда через Execute (точка останова)
                    extern bool PcDebugBpOn();
                    static const bool bpOn = PcDebugBpOn();

                    if (traceSteps || bpOn || (seg[CS].big ? !Fast32() : ((efer & EferLma) || !Fast16())))
                    {
                        // SMP: обращения интерпретатора к памяти — по порядку с кодом JIT (барьеры TSO в блоках)
                        if (smpLive) std::atomic_thread_fence(std::memory_order_seq_cst);

                        Execute();

                        if (smpLive) std::atomic_thread_fence(std::memory_order_seq_cst);
                    }

                    // режим совместимости -> 64-битный (WOW64: jmp far 33:...) — см. CompatToLong
                    if (compatMode && seg[CS].code64)
                    {
                        CompatToLong();
                    }

                    instructions++;
                    done++;

                    // холодный код: до перехода (RIP не следом за командой) или 64 команд
                    if (jitCold && ((uint32_t)(eip - startEip) > 15 || ripHigh != startRipHigh || --jitColdLeft == 0))
                    {
                        jitCold = false;
                    }

                    if (inhibitNext)
                    {
                        inhibitNext = false;
                        inhibitIrq = true;
                        break;
                    }
                }
                while (done < budget && !halted && !(eflags & FlagTF) && !((eflags & FlagIF) && m.IrqPending(cpuIndex)) &&
                    !(smp && smpAny.load(std::memory_order_relaxed)));
            }
            catch (const PcFault& f)
            {
                jitCold = false;
                eip = startEip;
                g[ESP] = savedRsp64;
            ripHigh = startRipHigh;
                eflags = savedFlags;
                inhibitNext = false;

                DeliverException(f);

                done++;
            }

            continue;
        }

        Step();

        done++;
    }

    return done;
}


void PcCpu::Step()
{
    bool inhibit = inhibitIrq;

    inhibitIrq = false;

    startEip = eip;
    savedEsp = r[ESP];
        savedRsp64 = g[ESP];
        startRipHigh = ripHigh;
    savedFlags = eflags;

    if (!inhibit && (eflags & FlagIF) && m.IrqPending(cpuIndex))
    {
        int vector = m.AcknowledgeIrq(cpuIndex);

        // SMP: запрос уже снят (другой поток поднял TPR) — дальше обычная команда
        if (vector >= 0)
        {
            irqCount[vector & 0xFF]++;
            halted = false;

            try
            {
                Interrupt((uint8_t)vector, IntSource::External, false, 0);
            }
            catch (const PcFault& f)
            {
                eip = startEip;
                g[ESP] = savedRsp64;
                ripHigh = startRipHigh;
                eflags = savedFlags;

                DeliverException(f);
            }

            return;
        }
    }

    if (halted)
    {
        return;
    }

    bool trap = (eflags & FlagTF) != 0;

    try
    {
        const bool compatMode = (efer & EferLma) && !seg[CS].code64;

        extern bool PcDebugBpOn();
        static const bool bpOn = PcDebugBpOn();

        if (!seg[CS].big || traceSteps || bpOn || !Fast32())
        {
            Execute();
        }

        if (compatMode && seg[CS].code64)
        {
            CompatToLong();
        }

        instructions++;
    }
    catch (const PcFault& f)
    {
        eip = startEip;
        g[ESP] = savedRsp64;
            ripHigh = startRipHigh;
        eflags = savedFlags;
        inhibitNext = false;

        DeliverException(f);

        return;
    }

    if (inhibitNext)
    {
        inhibitNext = false;
        inhibitIrq = true;
        return;
    }

    // пошаговый режим: #DB после инструкции, которая началась с TF = 1
    if (trap && !halted)
    {
        startEip = eip;
        savedEsp = r[ESP];
        savedRsp64 = g[ESP];
        startRipHigh = ripHigh;
        savedFlags = eflags;

        dr[6] |= 0x4000;

        try
        {
            Interrupt(1, IntSource::Exception, false, 0);
        }
        catch (const PcFault& f)
        {
            eip = startEip;
            g[ESP] = savedRsp64;
            ripHigh = startRipHigh;
            eflags = savedFlags;

            DeliverException(f);
        }
    }
}



// ============================================================
// Прерывания и исключения
// ============================================================

void PcCpu::DeliverException(const PcFault& fault)
{
    // SMP: транзакция LOCK прервана; LockRetry — операнд изменил другой процессор, команда просто выполнится заново
    lockTx = false;
    lockHost = nullptr;

    if (fault.vector == LockRetry)
    {
        return;
    }

    lastException = fault.vector;
    exceptionCount[fault.vector & 31]++;
    lastExceptionCs = seg[CS].sel;
    lastExceptionEip = startEip;

    if (fault.vector != 14 && LongMode())
    {
        ExcRecord& rec = excRing[excCount++ & 31];
        rec.rip = Rip();
        rec.error = fault.error;
        rec.vector = (uint8_t)fault.vector;
        rec.cpl = (uint8_t)cpl;
        for (int i = 0; i < 8; i++) rec.regs[i] = g[i];
        uint32_t keep2 = cr2, keep2High = cr2High;

        for (int i = 0; i < 15; i++)
        {
            try
            {
                uint64_t ph = Translate64(rec.rip + i, false, false);
                rec.code[i] = ph < m.ramSize ? m.ram[ph] : 0;
            }
            catch (...)
            {
                rec.code[i] = 0;
            }
        }

        cr2 = keep2;
        cr2High = keep2High;
    }

    if (fault.vector == 14)
    {
        PfRecord& rec = pfRing[exceptionCount[14] & 63];
        rec.rip = Rip();
        rec.cr2 = ((uint64_t)cr2High << 32) | cr2;
        rec.error = fault.error;

        // как у настоящего процессора: #PF сбрасывает запись TLB для адреса сбоя (иначе после того, как ОС
        // исправит PTE без INVLPG — например, снимет NX, — сбой повторялся бы бесконечно)
        uint64_t lin = rec.cr2;

        tlb64[(lin >> 12) & (Tlb64Size - 1)].tag = 0;
        read64[(lin >> 12) & (HostPages64 - 1)].tag = 0;
        write64[(lin >> 12) & (HostPages64 - 1)].tag = 0;
        tlb[(lin >> 12) & (TlbSize - 1)].tag = 0;
        ForgetPage((uint32_t)lin);
        fetchLin64 = ~0ull;
        fetchLin = 0xFFFFFFFF;
    }

    // отладка: обращение по «отрицательному» адресу около нуля (поле структуры по нулевому указателю)
    if (pcTrace && fault.vector == 14 && (uint32_t)cr2 >= 0xFFFFF000u && cpl == 0)
    {
        static int highFaults = 0;

        if (++highFaults <= 3)
        {
            DumpHistory("page fault near zero");
        }
    }

    // отладка: #PF ядра x86-64 по адресу ниже 4 ГБ (признак обрезанного указателя) — RIP, CR2 и регистры
    if (pcTrace && LongMode() && cpl == 0 && (Rip() >> 47) != 0 && ((fault.vector == 14 && cr2High == 0) || (Rip() & 0xFFFFF) == 0x14C38))
    {
        static int lowFaults = 0;

        if (++lowFaults <= 6)
        {
            std::fprintf(pcTrace, "#%d64 at %016llX cr2 %08X%08X err %X:", fault.vector, (unsigned long long)Rip(), cr2High, cr2, fault.error);

            for (int i = 0; i < 16; i++)
            {
                std::fprintf(pcTrace, " r%d=%llX", i, (unsigned long long)g[i]);
            }

            std::fprintf(pcTrace, "\n");
            std::fflush(pcTrace);
        }
    }

    // отладка: каждая неизвестная инструкция защищённого режима (первые 40) — адрес и байты кода
    if (pcTrace && fault.vector == 6 && ProtectedMode() && exceptionCount[6] <= 40)
    {
        std::fprintf(pcTrace, "#UD %llu at %04X:%08X%08X:", (unsigned long long)exceptionCount[6], seg[CS].sel, startRipHigh, startEip);

        for (uint32_t i = 0; i < 12; i++)
        {
            // 64-битный режим — через таблицы 4 уровней (CR2 не трогается)
            int b = LongMode() ? DebugByte64((((uint64_t)startRipHigh << 32) | startEip) + i) : DebugByte(seg[CS].base + startEip + i);

            std::fprintf(pcTrace, b < 0 ? " --" : " %02X", b);
        }

        std::fprintf(pcTrace, "\n");
    }

    // отладка: page fault из 16-битного кода кольца 3 (драйверы Windows 3.x/9x)
    if (pcTrace && fault.vector == 14 && !V86() && cpl == 3 && !seg[CS].big)
    {
        static int pf16 = 0;

        if (pf16++ < 3000)
        {
            std::fprintf(pcTrace, "pf16 at %04X:%08X cr2=%08X err=%X\n", seg[CS].sel, startEip, (uint32_t)cr2, fault.error);
        }
    }

    // отладка: перехваченный ввод-вывод VGA в защищённом режиме (#GP на OUT/IN к 3C0-3DF)
    if (pcTrace && fault.vector == 13 && !V86() && (cr0 & Cr0PE) && (r[EDX] & 0xFFFF) >= 0x3C0 && (r[EDX] & 0xFFFF) <= 0x3DF)
    {
        static int ioTraps = 0;

        if (ioTraps++ < 50000)
        {
            uint8_t b[4] = {};

            for (int i = 0; i < 4; i++)
            {
                try
                {
                    b[i] = ReadLin8(seg[CS].base + startEip + i);
                }
                catch (...)
                {
                }
            }

            std::fprintf(pcTrace, "io trap at %04X:%08X %02X %02X %02X %02X eax=%08X edx=%08X", seg[CS].sel, startEip, b[0], b[1], b[2],
                b[3], r[EAX], r[EDX]);

            if (ioTraps < 40 || ioTraps % 1000 == 0)
            {
                try
                {
                    uint32_t ioBase = ReadLin16(tr.base + 0x66);
                    uint16_t port = (uint16_t)r[EDX];

                    std::fprintf(pcTrace, " | cpl=%d iopl=%d tr=%04X base=%08X limit=%X iobase=%X bits=%04X", cpl, Iopl(), tr.sel, tr.base,
                        tr.limit, ioBase, ioBase + port / 8 + 1 <= tr.limit ? ReadLin16(tr.base + ioBase + port / 8) : 0xFFFF);
                }
                catch (...)
                {
                }
            }

            std::fprintf(pcTrace, "\n");
        }
    }

    if (exceptionCount[fault.vector & 31] == 1)
    {
        int v = fault.vector & 31;
        uint32_t lin = seg[CS].base + startEip;

        firstCs[v] = seg[CS].sel;
        firstEip[v] = startEip;

        if (pcTrace)
        {
            std::fprintf(pcTrace, "a20=%d ", m.A20() ? 1 : 0);
            std::fprintf(pcTrace, "first exception %d at %04X:%08X cr0=%08X eax=%08X ecx=%08X esi=%08X edi=%08X esp=%08X "
                "ds=%04X/%08X/%08X es=%04X/%08X/%08X ss=%04X/%08X\n", v, seg[CS].sel, startEip, cr0, r[EAX], r[ECX], r[ESI],
                r[EDI], r[ESP], seg[DS].sel, seg[DS].base, seg[DS].limit, seg[ES].sel, seg[ES].base, seg[ES].limit,
                seg[SS].sel, seg[SS].limit);

            // код перед инструкцией: откуда ждали «большие» сегменты
            for (int i = -160; i < 16; i++)
            {
                uint64_t a = (uint64_t)lin + i;

                std::fprintf(pcTrace, "%s%02X", (i + 160) % 32 ? " " : "\n  ", a < m.ramSize ? m.ram[a] : 0);
            }

            // обработчик из таблицы векторов (реальный режим)
            if (!ProtectedMode() && v < 32)
            {
                uint32_t vec = m.ram[v * 4] | m.ram[v * 4 + 1] << 8 | m.ram[v * 4 + 2] << 16 | (uint32_t)m.ram[v * 4 + 3] << 24;
                uint32_t h = ((vec >> 16) << 4) + (vec & 0xFFFF);

                std::fprintf(pcTrace, "\nvector %04X:%04X:", vec >> 16, vec & 0xFFFF);

                for (int i = 0; i < 128 && h + i < m.ramSize; i++)
                {
                    std::fprintf(pcTrace, "%s%02X", i % 32 ? " " : "\n  ", m.ram[h + i]);
                }
            }

            std::fprintf(pcTrace, "\n");
            std::fflush(pcTrace);

            if ((v == 8 || v == 6 || v == 0 || (v == 14 && (cr0 & 0x80000000u))) && ProtectedMode())
            {
                DumpHistory(v == 8 ? "double fault" : v == 6 ? "invalid opcode" : v == 0 ? "divide error" : "page fault");
            }

            if (v == 6)
            {
                // код загрузчика (последние инструкции из истории) и вершина стека
                uint32_t from = ((uint32_t)historyCs[(historyIndex - 3) & 4095] << 4) + historyEip[(historyIndex - 3) & 4095];
                uint32_t stack = seg[SS].base + (r[ESP] & 0xFFFF);

                std::fprintf(pcTrace, "code at %05X:", from - 0x60);

                for (uint32_t i = 0; i < 0x70; i++)
                {
                    std::fprintf(pcTrace, "%s%02X", i % 32 ? " " : "\n  ", m.ram[(from - 0x60 + i) & 0xFFFFF]);
                }

                std::fprintf(pcTrace, "\nstack at %05X:", stack);

                for (uint32_t i = 0; i < 32; i++)
                {
                    std::fprintf(pcTrace, " %02X", m.ram[(stack + i) & 0xFFFFF]);
                }

                // DIMOBOX_DUMP=<hex>,<hex>: память по этим линейным адресам
                char* dump = nullptr;
                size_t dumpLength = 0;

                if (_dupenv_s(&dump, &dumpLength, "DIMOBOX_DUMP") == 0 && dump)
                {
                    for (char* p = dump; *p; )
                    {
                        uint32_t at = (uint32_t)std::strtoul(p, &p, 16);

                        std::fprintf(pcTrace, "\ndump %05X:", at);

                        for (uint32_t b = 0; b < 64; b++)
                        {
                            std::fprintf(pcTrace, "%s%02X", b % 32 ? " " : "\n  ", m.ram[(at + b) & 0xFFFFF]);
                        }

                        while (*p == ',' || *p == ' ')
                        {
                            p++;
                        }
                    }

                    std::free(dump);
                }

                // байты у последних 12 инструкций перед сбоем (реальный режим)
                std::fprintf(pcTrace, "\nlast instructions:");

                for (uint32_t i = 4096 - 12; i < 4096; i++)
                {
                    uint32_t k = (historyIndex + i) & 4095;
                    uint32_t lin = (((uint32_t)historyCs[k] << 4) + historyEip[k]) & 0xFFFFF;

                    std::fprintf(pcTrace, "\n  %04X:%04X ", historyCs[k], historyEip[k]);

                    for (uint32_t b = 0; b < 10; b++)
                    {
                        std::fprintf(pcTrace, " %02X", m.ram[(lin + b) & 0xFFFFF]);
                    }
                }

                // переходы: пары «откуда -> куда», где адрес следующей инструкции не подряд
                std::fprintf(pcTrace, "\njumps before first #UD (from -> to):");

                int shown = 0;

                for (uint32_t i = 1; i < 4096; i++)
                {
                    uint32_t k = (historyIndex + i) & 4095;
                    uint32_t p = (k - 1) & 4095;

                    bool jump = historyCs[k] != historyCs[p] || historyEip[k] < historyEip[p] || historyEip[k] > historyEip[p] + 15;

                    if (jump)
                    {
                        std::fprintf(pcTrace, "%s%04X:%04X->%04X:%04X", shown++ % 6 ? "  " : "\n  ", historyCs[p], historyEip[p],
                            historyCs[k], historyEip[k]);
                    }
                }

                std::fprintf(pcTrace, "\n");
                std::fflush(pcTrace);
            }
        }

        for (int i = 0; i < 12; i++)
        {
            uint64_t a = (uint64_t)lin + i;

            firstCode[v][i] = a < m.ramSize ? m.ram[a] : 0;
        }
    }

    if (++exceptionDepth > 4)
    {
        exceptionDepth = 0;

        TripleFault();

        return;
    }

    try
    {
        Interrupt(fault.vector, IntSource::Exception, fault.hasError, fault.error);
    }
    catch (const PcFault& second)
    {
        eip = startEip;
        g[ESP] = savedRsp64;
            ripHigh = startRipHigh;
        eflags = savedFlags;

        if (fault.vector == 8)
        {
            exceptionDepth = 0;

            TripleFault();

            return;
        }

        bool doubleFault =
            (IsContributory(fault.vector) && IsContributory(second.vector)) ||
            (fault.vector == 14 && (second.vector == 14 || IsContributory(second.vector)));

        if (doubleFault)
        {
            DeliverException(PcFault{ 8, true, 0 });
        }
        else
        {
            DeliverException(second);
        }
    }

    if (exceptionDepth > 0)
    {
        exceptionDepth--;
    }
}


void PcCpu::TripleFault()
{
    // машина перезагрузится сама: причина остаётся в dimobox.log в папке ВМ
    FILE* log = nullptr;

    if (fopen_s(&log, "dimobox.log", "a") == 0 && log)
    {
        std::time_t now = std::time(nullptr);
        std::tm local = {};
        char when[32] = {};

        localtime_s(&local, &now);
        std::strftime(when, sizeof(when), "%Y-%m-%d %H:%M:%S", &local);
        std::fprintf(log, "%s triple fault: exception %d at %04X:%08X, CR0 %08X, CR2 %08X, CR3 %08X, EFLAGS %08X, %llu instructions\n",
            when, lastException, seg[CS].sel, startEip, cr0, (uint32_t)cr2, (uint32_t)cr3, eflags, (unsigned long long)instructions);
        std::fclose(log);
    }

    DumpHistory("triple fault");

    halted = true;

    m.RequestReset();
}


void PcCpu::Interrupt(uint8_t vector, IntSource source, bool hasError, uint32_t error)
{
    halted = false;

    // отладка: вызовы VDD (INT 2Fh AH=40h) из любого режима
    if (pcTrace && vector == 0x2F && source == IntSource::Software && ((r[EAX] & 0xFF00) == 0x4000 || (r[EAX] & 0xFF00) == 0x4A00 || (r[EAX] & 0xFFF0) == 0x1680 || (r[EAX] & 0xFFFF) == 0x1605 || (r[EAX] & 0xFFFF) == 0x1608))
    {
        static int vddCalls = 0;

        if (vddCalls++ < 2000)
        {
            std::fprintf(pcTrace, "int2f ax=%04X bx=%04X from %04X:%08X%s%s\n", r[EAX] & 0xFFFF, r[EBX] & 0xFFFF, seg[CS].sel, eip,
                V86() ? " v86" : "", ProtectedMode() ? " pm" : "");
        }
    }

    // long mode: шлюзы IDT по 16 байт, кадр по 8 байт
    if (efer & EferLma)
    {
        InterruptLong(vector, source, hasError, error);
        return;
    }

    if (!ProtectedMode())
    {
        uint32_t a = idtBase + vector * 4u;

        uint16_t ip = ReadLin16(a);
        uint16_t cs = ReadLin16(a + 2);

        uint32_t frame[3] = { GetFlags(), seg[CS].sel, eip };

        r[ESP] = PushFrame(seg[SS], r[ESP], 16, frame, 3, false);

        eflags &= ~(FlagIF | FlagTF | FlagAC | FlagRF);

        LoadSegReal(CS, cs);

        eip = ip;

        return;
    }

    if (V86() && source == IntSource::Software && Iopl() < 3)
    {
        GP(0);
    }

    ProtectedInterrupt(vector, source, hasError, error);
}


void PcCpu::ProtectedInterrupt(uint8_t vector, IntSource source, bool hasError, uint32_t error)
{
    uint32_t ext = (source == IntSource::Software) ? 0 : 1;

    uint32_t idtErr = vector * 8u + 2 + ext;

    if (vector * 8u + 7 > idtLimit)
    {
        GP(idtErr);
    }

    PcDesc gate;

    gate.lo = ReadLin32(idtBase + vector * 8u);
    gate.hi = ReadLin32(idtBase + vector * 8u + 4);

    uint8_t type = (uint8_t)((gate.hi >> 8) & 0x1F);

    if (type != 0x05 && type != 0x06 && type != 0x07 && type != 0x0E && type != 0x0F)
    {
        GP(idtErr);
    }

    if (source == IntSource::Software && gate.Dpl() < cpl)
    {
        GP(idtErr);
    }

    if (!gate.Present())
    {
        NP(idtErr);
    }

    if (type == 0x05)
    {
        TaskSwitch((uint16_t)(gate.lo >> 16), TaskSource::Interrupt);

        if (hasError)
        {
            Push((tr.access & 8) ? 32 : 16, error);
        }

        return;
    }

    bool gate32 = (type & 8) != 0;
    bool trapGate = (type & 1) != 0;
    int bits = gate32 ? 32 : 16;

    uint16_t sel = (uint16_t)(gate.lo >> 16);
    uint32_t offset = gate32 ? ((gate.lo & 0xFFFF) | (gate.hi & 0xFFFF0000)) : (gate.lo & 0xFFFF);

    if ((sel & 0xFFFC) == 0)
    {
        GP(ext);
    }

    PcDesc cd;

    if (!ReadDesc(sel, cd) || !cd.IsCode() || cd.Dpl() > cpl)
    {
        GP((sel & 0xFFFC) + ext);
    }

    if (!cd.Present())
    {
        NP((sel & 0xFFFC) + ext);
    }

    bool fromV86 = V86();

    uint32_t oldFlags = GetFlags();
    uint16_t oldCs = seg[CS].sel;
    uint32_t oldEip = eip;

    if (!cd.Conforming() && cd.Dpl() < cpl)
    {
        // в более привилегированное кольцо: новый стек из TSS
        int newCpl = cd.Dpl();

        if (fromV86 && newCpl != 0)
        {
            GP((sel & 0xFFFC) + ext);
        }

        uint16_t newSs;
        uint32_t newEsp;

        ReadTssStack(newCpl, newSs, newEsp);

        PcSegment ssCache;

        CheckNewStack(newSs, newCpl, ssCache, ext, true);

        uint32_t frame[10];
        int n = 0;

        if (fromV86)
        {
            frame[n++] = seg[GS].sel;
            frame[n++] = seg[FS].sel;
            frame[n++] = seg[DS].sel;
            frame[n++] = seg[ES].sel;
        }

        frame[n++] = seg[SS].sel;
        frame[n++] = r[ESP];
        frame[n++] = oldFlags;
        frame[n++] = oldCs;
        frame[n++] = oldEip;

        if (hasError)
        {
            frame[n++] = error;
        }

        uint32_t esp = PushFrame(ssCache, newEsp, bits, frame, n, newCpl == 3);

        if (fromV86)
        {
            eflags &= ~FlagVM;

            NullSeg(ES);
            NullSeg(DS);
            NullSeg(FS);
            NullSeg(GS);
        }

        seg[SS] = ssCache;
        r[ESP] = esp;

        LoadCsPm(sel, cd, newCpl);
    }
    else if (cd.Conforming() || cd.Dpl() == cpl)
    {
        if (fromV86)
        {
            GP((sel & 0xFFFC) + ext);
        }

        uint32_t frame[4];
        int n = 0;

        frame[n++] = oldFlags;
        frame[n++] = oldCs;
        frame[n++] = oldEip;

        if (hasError)
        {
            frame[n++] = error;
        }

        r[ESP] = PushFrame(seg[SS], r[ESP], bits, frame, n, cpl == 3);

        LoadCsPm(sel, cd, cpl);
    }
    else
    {
        GP((sel & 0xFFFC) + ext);
    }

    eip = offset;

    eflags &= ~(FlagTF | FlagNT | FlagRF | FlagVM);

    if (!trapGate)
    {
        eflags &= ~FlagIF;
    }
}


void PcCpu::ReadTssStack(int level, uint16_t& ss, uint32_t& esp)
{
    uint8_t type = tr.access & 0x0F;

    if (!tr.valid)
    {
        TS(tr.sel & 0xFFFC);
    }

    if (type == 0x9 || type == 0xB)
    {
        uint32_t off = 4 + level * 8u;

        if (off + 5 > tr.limit)
        {
            TS(tr.sel & 0xFFFC);
        }

        esp = ReadLin32(tr.base + off);
        ss = ReadLin16(tr.base + off + 4);
    }
    else
    {
        uint32_t off = 2 + level * 4u;

        if (off + 3 > tr.limit)
        {
            TS(tr.sel & 0xFFFC);
        }

        esp = ReadLin16(tr.base + off);
        ss = ReadLin16(tr.base + off + 2);
    }
}


void PcCpu::CheckNewStack(uint16_t ss, int level, PcSegment& cache, uint32_t extBit, bool taskFault)
{
    auto fail = [&](uint32_t code)
    {
        if (taskFault)
        {
            TS(code);
        }

        GP(code);
    };

    if ((ss & 0xFFFC) == 0)
    {
        fail(extBit);
    }

    PcDesc d;

    if (!ReadDesc(ss, d))
    {
        fail((ss & 0xFFFC) + extBit);
    }

    if ((ss & 3) != level || d.Dpl() != level || !d.Writable())
    {
        fail((ss & 0xFFFC) + extBit);
    }

    if (!d.Present())
    {
        SSF((ss & 0xFFFC) + extBit);
    }

    SetAccessed(ss, d);

    CacheFromDesc(cache, ss, d);
}



// ============================================================
// Переключение задач (TSS 16 и 32 бита)
// ============================================================

void PcCpu::TaskSwitch(uint16_t sel, TaskSource source)
{
    bool fromIret = (source == TaskSource::Iret);

    PcDesc nd;
    uint32_t ndAddr = 0;

    if ((sel & 4) || !ReadDesc(sel, nd, &ndAddr))
    {
        if (fromIret)
        {
            TS(sel & 0xFFFC);
        }

        GP(sel & 0xFFFC);
    }

    uint8_t type = nd.Type();

    if (!nd.IsSystem() || (type & 5) != 1)
    {
        if (fromIret)
        {
            TS(sel & 0xFFFC);
        }

        GP(sel & 0xFFFC);
    }

    bool busy = (type & 2) != 0;

    if (fromIret ? !busy : busy)
    {
        if (fromIret)
        {
            TS(sel & 0xFFFC);
        }

        GP(sel & 0xFFFC);
    }

    if (!nd.Present())
    {
        NP(sel & 0xFFFC);
    }

    bool new32 = (type & 8) != 0;

    uint32_t nbase = nd.Base();
    uint32_t nlimit = nd.Limit();

    if (nlimit < (new32 ? 0x67u : 0x2Bu))
    {
        TS(sel & 0xFFFC);
    }

    // новое состояние читаем до сохранения старого: сбой оставляет старую задачу целой
    uint32_t nr[8];
    uint16_t nsel[6] = {};
    uint32_t neip;
    uint32_t nflags;
    uint32_t ncr3 = cr3;
    uint16_t nldt;

    if (new32)
    {
        ncr3 = ReadLin32(nbase + 0x1C);
        neip = ReadLin32(nbase + 0x20);
        nflags = ReadLin32(nbase + 0x24);

        for (int i = 0; i < 8; i++)
        {
            nr[i] = ReadLin32(nbase + 0x28 + i * 4);
        }

        for (int s = 0; s < 6; s++)
        {
            nsel[s] = ReadLin16(nbase + 0x48 + s * 4);
        }

        nldt = ReadLin16(nbase + 0x60);
    }
    else
    {
        neip = ReadLin16(nbase + 0x0E);
        nflags = ReadLin16(nbase + 0x10);

        for (int i = 0; i < 8; i++)
        {
            nr[i] = (r[i] & 0xFFFF0000) | ReadLin16(nbase + 0x12 + i * 2);
        }

        for (int s = 0; s < 4; s++)
        {
            nsel[s] = ReadLin16(nbase + 0x22 + s * 2);
        }

        nldt = ReadLin16(nbase + 0x2A);
    }

    // сохраняем текущую задачу
    if ((tr.sel & 0xFFFC) != 0 && tr.valid)
    {
        uint32_t ob = tr.base;

        uint32_t saveFlags = GetFlags();

        if (fromIret)
        {
            saveFlags &= ~FlagNT;
        }

        if (tr.access & 8)
        {
            WriteLin32(ob + 0x20, eip);
            WriteLin32(ob + 0x24, saveFlags);

            for (int i = 0; i < 8; i++)
            {
                WriteLin32(ob + 0x28 + i * 4, r[i]);
            }

            for (int s = 0; s < 6; s++)
            {
                WriteLin16(ob + 0x48 + s * 4, seg[s].sel);
            }
        }
        else
        {
            WriteLin16(ob + 0x0E, (uint16_t)eip);
            WriteLin16(ob + 0x10, (uint16_t)saveFlags);

            for (int i = 0; i < 8; i++)
            {
                WriteLin16(ob + 0x12 + i * 2, (uint16_t)r[i]);
            }

            for (int s = 0; s < 4; s++)
            {
                WriteLin16(ob + 0x22 + s * 2, seg[s].sel);
            }
        }

        if (source == TaskSource::Jump || fromIret)
        {
            uint32_t a = gdtBase + (tr.sel & 0xFFF8u) + 5;

            WriteLin8(a, (uint8_t)(ReadLin8(a) & ~0x02));
        }
    }

    if (source == TaskSource::Call || source == TaskSource::Interrupt)
    {
        WriteLin16(nbase, tr.sel);

        nflags |= FlagNT;
    }

    if (!fromIret)
    {
        WriteLin8(ndAddr + 5, (uint8_t)(ReadLin8(ndAddr + 5) | 0x02));

        nd.hi |= 0x200;
    }

    // фиксируем новую задачу
    tr.sel = sel;
    tr.base = nbase;
    tr.limit = nlimit;
    tr.access = nd.Access();
    tr.valid = true;

    cr0 |= Cr0TS;

    if (new32 && (cr0 & Cr0PG))
    {
        cr3 = ncr3;
    }

    FlushTlb();

    eip = neip;
    eflags = (nflags & FlagsMask) | 2;

    for (int i = 0; i < 8; i++)
    {
        r[i] = nr[i];
    }

    // с этого момента сбои относятся уже к новой задаче
    startEip = eip;
    savedEsp = r[ESP];
        savedRsp64 = g[ESP];
        startRipHigh = ripHigh;
    savedFlags = eflags;

    if ((nldt & 0xFFFC) == 0)
    {
        ldtr.sel = nldt;
        ldtr.valid = false;
    }
    else
    {
        PcDesc ld;

        if ((nldt & 4) || !ReadDesc(nldt, ld) || !ld.IsSystem() || ld.Type() != 2 || !ld.Present())
        {
            ldtr.valid = false;

            TS(nldt & 0xFFFC);
        }

        CacheFromDesc(ldtr, nldt, ld);
    }

    if (eflags & FlagVM)
    {
        cpl = 3;

        for (int s = 0; s < 6; s++)
        {
            LoadSegReal(s, nsel[s]);
        }

        return;
    }

    // сначала просто селекторы: при #TS обработчик увидит значения новой задачи
    for (int s = 0; s < 6; s++)
    {
        seg[s].sel = nsel[s];
    }

    int newCpl = nsel[CS] & 3;

    PcDesc cd;

    if ((nsel[CS] & 0xFFFC) == 0 || !ReadDesc(nsel[CS], cd) || !cd.IsCode())
    {
        TS(nsel[CS] & 0xFFFC);
    }

    if (cd.Conforming() ? cd.Dpl() > newCpl : cd.Dpl() != newCpl)
    {
        TS(nsel[CS] & 0xFFFC);
    }

    if (!cd.Present())
    {
        NP(nsel[CS] & 0xFFFC);
    }

    LoadCsPm(nsel[CS], cd, newCpl);

    PcSegment ssCache;

    CheckNewStack(nsel[SS], newCpl, ssCache, 0, true);

    seg[SS] = ssCache;

    const int dataSegs[4] = { ES, DS, FS, GS };

    for (int s : dataSegs)
    {
        try
        {
            LoadSegPm(s, nsel[s]);
        }
        catch (const PcFault& f)
        {
            if (f.vector == 11)
            {
                throw;
            }

            TS(nsel[s] & 0xFFFC);
        }
    }
}



// ============================================================
// Дальние переходы, возвраты, IRET
// ============================================================

void PcCpu::JumpFar(uint16_t sel, uint32_t off, bool call, int bits)
{
    if (bits == 16)
    {
        off &= 0xFFFF;
    }

    if (!ProtectedMode() || V86())
    {
        if (call)
        {
            uint32_t frame[2] = { seg[CS].sel, eip };

            r[ESP] = PushFrame(seg[SS], r[ESP], bits, frame, 2, UserAccess());
        }

        LoadSegReal(CS, sel);

        eip = off;

        return;
    }

    if ((sel & 0xFFFC) == 0)
    {
        GP(0);
    }

    PcDesc d;

    if (!ReadDesc(sel, d))
    {
        GP(sel & 0xFFFC);
    }

    int rpl = sel & 3;

    if (d.IsCode())
    {
        if (d.Conforming())
        {
            if (d.Dpl() > cpl)
            {
                GP(sel & 0xFFFC);
            }
        }
        else if (rpl > cpl || d.Dpl() != cpl)
        {
            GP(sel & 0xFFFC);
        }

        if (!d.Present())
        {
            NP(sel & 0xFFFC);
        }

        // 64-битный сегмент кода (long mode, бит L): предел не проверяется — так загрузчик Windows x64 входит в long mode
        if (off > d.Limit() && !((efer & EferLma) && (d.hi & 0x00200000)))
        {
            GP(0);
        }

        if (call)
        {
            uint32_t frame[2] = { seg[CS].sel, eip };

            r[ESP] = PushFrame(seg[SS], r[ESP], bits, frame, 2, UserAccess());
        }

        LoadCsPm(sel, d, cpl);

        eip = off;

        return;
    }

    if (!d.IsSystem())
    {
        GP(sel & 0xFFFC);
    }

    switch (d.Type())
    {
    case 0x1:
    case 0x9:
    {
        if (d.Dpl() < cpl || d.Dpl() < rpl)
        {
            GP(sel & 0xFFFC);
        }

        TaskSwitch(sel, call ? TaskSource::Call : TaskSource::Jump);

        return;
    }

    case 0x5:
    {
        if (d.Dpl() < cpl || d.Dpl() < rpl)
        {
            GP(sel & 0xFFFC);
        }

        if (!d.Present())
        {
            NP(sel & 0xFFFC);
        }

        TaskSwitch((uint16_t)(d.lo >> 16), call ? TaskSource::Call : TaskSource::Jump);

        return;
    }

    case 0x4:
    case 0xC:
    {
        if (d.Dpl() < cpl || d.Dpl() < rpl)
        {
            GP(sel & 0xFFFC);
        }

        if (!d.Present())
        {
            NP(sel & 0xFFFC);
        }

        bool gate32 = d.Type() == 0xC;
        int gbits = gate32 ? 32 : 16;

        uint16_t tsel = (uint16_t)(d.lo >> 16);
        uint32_t toff = gate32 ? ((d.lo & 0xFFFF) | (d.hi & 0xFFFF0000)) : (d.lo & 0xFFFF);

        int count = (int)(d.hi & 0x1F);

        if ((tsel & 0xFFFC) == 0)
        {
            GP(0);
        }

        PcDesc cd;

        if (!ReadDesc(tsel, cd) || !cd.IsCode() || cd.Dpl() > cpl)
        {
            GP(tsel & 0xFFFC);
        }

        if (!cd.Present())
        {
            NP(tsel & 0xFFFC);
        }

        if (!call)
        {
            if (!cd.Conforming() && cd.Dpl() != cpl)
            {
                GP(tsel & 0xFFFC);
            }

            LoadCsPm(tsel, cd, cpl);

            eip = toff;

            return;
        }

        if (!cd.Conforming() && cd.Dpl() < cpl)
        {
            int newCpl = cd.Dpl();

            uint16_t nss;
            uint32_t nesp;

            ReadTssStack(newCpl, nss, nesp);

            PcSegment ssCache;

            CheckNewStack(nss, newCpl, ssCache, 0, true);

            uint32_t frame[40];
            int n = 0;

            frame[n++] = seg[SS].sel;
            frame[n++] = r[ESP];

            // параметры со старого стека в том же порядке
            for (int i = count - 1; i >= 0; i--)
            {
                frame[n++] = StackPeek(gbits, (uint32_t)i * (gbits / 8));
            }

            frame[n++] = seg[CS].sel;
            frame[n++] = eip;

            uint32_t esp = PushFrame(ssCache, nesp, gbits, frame, n, newCpl == 3);

            seg[SS] = ssCache;
            r[ESP] = esp;

            LoadCsPm(tsel, cd, newCpl);
        }
        else
        {
            uint32_t frame[2] = { seg[CS].sel, eip };

            r[ESP] = PushFrame(seg[SS], r[ESP], gbits, frame, 2, UserAccess());

            LoadCsPm(tsel, cd, cpl);
        }

        eip = toff;

        return;
    }

    default:
        GP(sel & 0xFFFC);
    }
}


void PcCpu::RetFar(int bits, uint16_t imm)
{
    uint32_t bytes = (uint32_t)bits / 8;

    if (!ProtectedMode() || V86())
    {
        uint32_t ip = StackPeek(bits, 0);
        uint16_t cs = (uint16_t)StackPeek(bits, bytes);

        SetSp(Sp() + 2 * bytes + imm);

        LoadSegReal(CS, cs);

        eip = (bits == 16) ? (ip & 0xFFFF) : ip;

        return;
    }

    uint32_t newEip = StackPeek(bits, 0);
    uint16_t newCs = (uint16_t)StackPeek(bits, bytes);

    if ((newCs & 0xFFFC) == 0)
    {
        GP(0);
    }

    PcDesc d;

    if (!ReadDesc(newCs, d) || !d.IsCode())
    {
        GP(newCs & 0xFFFC);
    }

    int rpl = newCs & 3;

    if (rpl < cpl || (d.Conforming() ? d.Dpl() > rpl : d.Dpl() != rpl))
    {
        GP(newCs & 0xFFFC);
    }

    if (!d.Present())
    {
        NP(newCs & 0xFFFC);
    }

    if (bits == 16)
    {
        newEip &= 0xFFFF;
    }

    if (rpl == cpl)
    {
        SetSp(Sp() + 2 * bytes + imm);

        LoadCsPm(newCs, d, cpl);

        eip = newEip;

        return;
    }

    // во внешнее кольцо: со стека снимаются ещё ESP и SS
    uint32_t newEsp = StackPeek(bits, 2 * bytes + imm);
    uint16_t newSs = (uint16_t)StackPeek(bits, 3 * bytes + imm);

    PcSegment ssCache;

    CheckNewStack(newSs, rpl, ssCache, 0, false);

    LoadCsPm(newCs, d, rpl);

    eip = newEip;

    seg[SS] = ssCache;

    SetSp(newEsp + imm);

    ValidateDataSegs();
}


void PcCpu::Iret(int bits)
{
    uint32_t bytes = (uint32_t)bits / 8;

    if (!ProtectedMode() || V86())
    {
        if (V86() && Iopl() < 3)
        {
            GP(0);
        }

        uint32_t ip = StackPeek(bits, 0);
        uint16_t cs = (uint16_t)StackPeek(bits, bytes);
        uint32_t fl = StackPeek(bits, 2 * bytes);

        uint32_t mask = FlagCF | FlagPF | FlagAF | FlagZF | FlagSF | FlagTF |
            FlagIF | FlagDF | FlagOF | FlagNT | FlagAC | FlagID;

        if (!V86())
        {
            mask |= FlagIOPL;
        }

        if (bits == 16)
        {
            mask &= 0xFFFF;
        }

        SetSp(Sp() + 3 * bytes);

        LoadSegReal(CS, cs);

        eip = (bits == 16) ? (ip & 0xFFFF) : ip;

        WriteFlags(fl, mask);

        return;
    }

    if (eflags & FlagNT)
    {
        TaskSwitch(ReadLin16(tr.base), TaskSource::Iret);

        return;
    }

    uint32_t newEip = StackPeek(bits, 0);
    uint16_t newCs = (uint16_t)StackPeek(bits, bytes);
    uint32_t newFlags = StackPeek(bits, 2 * bytes);

    if (bits == 32 && (newFlags & FlagVM) && cpl == 0)
    {
        // возврат в режим V86
        uint32_t newEsp = StackPeek(32, 12);
        uint16_t nss = (uint16_t)StackPeek(32, 16);
        uint16_t nes = (uint16_t)StackPeek(32, 20);
        uint16_t nds = (uint16_t)StackPeek(32, 24);
        uint16_t nfs = (uint16_t)StackPeek(32, 28);
        uint16_t ngs = (uint16_t)StackPeek(32, 32);

        eflags = (newFlags & FlagsMask) | 2;

        cpl = 3;

        LoadSegReal(CS, newCs);
        LoadSegReal(SS, nss);
        LoadSegReal(ES, nes);
        LoadSegReal(DS, nds);
        LoadSegReal(FS, nfs);
        LoadSegReal(GS, ngs);

        r[ESP] = newEsp;

        eip = newEip & 0xFFFF;

        return;
    }

    if ((newCs & 0xFFFC) == 0)
    {
        GP(0);
    }

    PcDesc d;

    if (!ReadDesc(newCs, d) || !d.IsCode())
    {
        GP(newCs & 0xFFFC);
    }

    int rpl = newCs & 3;

    if (rpl < cpl || (d.Conforming() ? d.Dpl() > rpl : d.Dpl() != rpl))
    {
        GP(newCs & 0xFFFC);
    }

    if (!d.Present())
    {
        NP(newCs & 0xFFFC);
    }

    if (bits == 16)
    {
        newEip &= 0xFFFF;
    }

    int oldCpl = cpl;

    if (rpl == cpl)
    {
        SetSp(Sp() + 3 * bytes);

        LoadCsPm(newCs, d, cpl);

        eip = newEip;

        SetIretFlags(newFlags, bits, oldCpl);

        return;
    }

    uint32_t newEsp = StackPeek(bits, 3 * bytes);
    uint16_t newSs = (uint16_t)StackPeek(bits, 4 * bytes);

    PcSegment ssCache;

    CheckNewStack(newSs, rpl, ssCache, 0, false);

    LoadCsPm(newCs, d, rpl);

    eip = newEip;

    SetIretFlags(newFlags, bits, oldCpl);

    seg[SS] = ssCache;

    if (bits == 32)
    {
        SetSp(newEsp);
    }
    else
    {
        SetReg16(ESP, (uint16_t)newEsp);
    }

    ValidateDataSegs();
}



// ============================================================
// Порты ввода-вывода: IOPL и карта разрешений в TSS
// ============================================================

bool PcCpu::IoAllowed(uint16_t port, int bytes)
{
    if (!ProtectedMode())
    {
        return true;
    }

    if (!V86() && cpl <= Iopl())
    {
        return true;
    }

    uint8_t type = tr.access & 0x0F;

    if (!tr.valid || (type != 0x9 && type != 0xB) || tr.limit < 0x67)
    {
        return false;
    }

    uint32_t ioBase = ReadLin16(tr.base + 0x66);

    uint32_t byteOff = ioBase + port / 8u;

    if (byteOff + 1 > tr.limit)
    {
        return false;
    }

    uint32_t bitmap = ReadLin16(tr.base + byteOff);

    uint32_t mask = ((1u << bytes) - 1) << (port & 7);

    return (bitmap & mask) == 0;
}


void PcCpu::CheckIo(uint16_t port, int bytes)
{
    if (!IoAllowed(port, bytes))
    {
        GP(0);
    }
}


// Служебный порт (как у VMware: проверка прав ввода-вывода не нужна — гостевые программы в кольце 3):
//   ECX = 44420001h — время: EAX:EBX = местное время машины (как в CMOS) в секундах от 1970, ECX = микросекунды
//   ECX = 44420002h — желаемый размер экрана (окно или экран телефона): EAX = ширина, EBX = высота (0 — нет)
// В EDX — 'DIMO' (4F4D4944h): ответ эмулятора. Остальные команды — обычный порт (проверка прав, #GP)
bool PcCpu::Backdoor(uint16_t port, int bytes)
{
    if (port != 0x5658 || bytes != 4 || (uint32_t)g[EAX] != 0x564D5868u)
    {
        return false;
    }

    uint32_t command = (uint32_t)g[ECX];

    if (command == 0x44420001u)
    {
        int64_t us = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
        std::time_t now = (std::time_t)(us / 1000000 + (int64_t)m.config.timeOffset);

        // местные «часы на стене», как в CMOS (Windows считает RTC местным временем): секунды от 1970 без пояса
        std::tm t = {};
        localtime_s(&t, &now);

        int64_t y = t.tm_year + 1900 - (t.tm_mon < 2);
        int64_t era = (y >= 0 ? y : y - 399) / 400;
        int64_t yoe = y - era * 400;
        int64_t mp = (t.tm_mon + 10) % 12;
        int64_t doy = (153 * mp + 2) / 5 + t.tm_mday - 1;
        int64_t days = era * 146097 + yoe * 365 + yoe / 4 - yoe / 100 + doy - 719468;
        int64_t seconds = days * 86400 + t.tm_hour * 3600 + t.tm_min * 60 + t.tm_sec;

        g[EAX] = (uint32_t)seconds;
        g[EBX] = (uint32_t)((uint64_t)seconds >> 32);
        g[ECX] = (uint32_t)(us % 1000000);
    }
    else if (command == 0x44420002u)
    {
        g[EAX] = (uint32_t)m.desiredWidth.load();
        g[EBX] = (uint32_t)m.desiredHeight.load();
        g[ECX] = 0;
    }
    else if (command == 0x44420003u)
    {
        // подключён новый диск (общая папка на ходу): 1 — один раз
        g[EAX] = m.sharedRescan.exchange(false) ? 1u : 0u;
        g[EBX] = 0;
        g[ECX] = 0;
    }
    else if (m.VmwareDevice())
    {
        // видеокарта VMware: её драйверы (vm3dum, vmtools) сами спрашивают порт из кольца 3 — без ответа #GP и падение программы.
        // Команды — как у open-vm-tools; RPC (30) и остальное: «не поддерживается» (ECX = 0, драйверы это обрабатывают)
        switch (command & 0xFFFF)
        {
        case 1:         // GETMHZ
            g[EAX] = 2000;
            g[EBX] = 0x564D5868u;
            break;

        case 10:        // GETVERSION: версия протокола, магия, тип (4 — Workstation)
            g[EAX] = 6;
            g[EBX] = 0x564D5868u;
            g[ECX] = 4;
            break;

        default:
            g[EAX] = 0;
            g[EBX] = 0;
            g[ECX] = 0;
            break;
        }

        return true;
    }
    else
    {
        return false;
    }

    g[EDX] = 0x4F4D4944u;
    return true;
}


uint32_t PcCpu::IoIn(uint16_t port, int bytes)
{
    CheckIo(port, bytes);

    uint32_t value = m.IoRead(port, bytes);

    if (traceSteps && pcTrace)
    {
        std::fprintf(pcTrace, "  in %03X -> %0*X\n", port, bytes * 2, value);
    }

    return value;
}


void PcCpu::IoOut(uint16_t port, uint32_t v, int bytes)
{
    CheckIo(port, bytes);

    m.IoWrite(port, v, bytes);
}
