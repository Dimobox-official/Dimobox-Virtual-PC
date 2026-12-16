// SMP: несколько процессоров гостя, каждый в своём потоке хоста (план — docs/notes/smp-plan.md).
// При одном процессоре (cpus=1) отсюда работают только ветки «cpuCount == 1» — как было до SMP.

#include <windows.h>
#include <algorithm>
#include <chrono>
#include <cstring>
#include "PcMachine.h"
#include "PcHyper.h"

#if defined(__linux__) || defined(__ANDROID__)
#include <sched.h>
#include <unistd.h>
#endif

#if defined(_MSC_VER) && !defined(__clang__)
#include <intrin.h>
#endif


namespace
{
    // номер процессора текущего потока (поток AP ставит свой; все остальные потоки — 0)
    thread_local int tCurCpu = 0;


    // compare-and-swap 1/2/4/8 байт; false — в памяти было не expect (тогда в expect — текущее значение)
    bool Cas(uint8_t* p, int size, uint64_t& expect, uint64_t value)
    {
#if defined(_MSC_VER) && !defined(__clang__)
        uint64_t was;

        switch (size)
        {
        case 1: was = (uint8_t)_InterlockedCompareExchange8((volatile char*)p, (char)value, (char)expect); break;
        case 2: was = (uint16_t)_InterlockedCompareExchange16((volatile short*)p, (short)value, (short)expect); break;
        case 4: was = (uint32_t)_InterlockedCompareExchange((volatile long*)p, (long)value, (long)expect); break;
        default: was = (uint64_t)_InterlockedCompareExchange64((volatile long long*)p, (long long)value, (long long)expect); break;
        }

        bool ok = was == expect;
        expect = was;
        return ok;
#else
        switch (size)
        {
        case 1:
        {
            uint8_t e = (uint8_t)expect;
            bool ok = __atomic_compare_exchange_n(p, &e, (uint8_t)value, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
            expect = e;
            return ok;
        }
        case 2:
        {
            uint16_t e = (uint16_t)expect;
            bool ok = __atomic_compare_exchange_n((uint16_t*)p, &e, (uint16_t)value, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
            expect = e;
            return ok;
        }
        case 4:
        {
            uint32_t e = (uint32_t)expect;
            bool ok = __atomic_compare_exchange_n((uint32_t*)p, &e, (uint32_t)value, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
            expect = e;
            return ok;
        }
        default:
        {
            uint64_t e = expect;
            bool ok = __atomic_compare_exchange_n((uint64_t*)p, &e, value, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
            expect = e;
            return ok;
        }
        }
#endif
    }


    uint64_t AtomicLoad(const uint8_t* p, int size)
    {
#if defined(_MSC_VER) && !defined(__clang__)
        // x64: выровненное чтение атомарно; невыровненное в пределах строки кэша — тоже
        uint64_t v = 0;
        std::memcpy(&v, p, (size_t)size);
        return v;
#else
        switch (size)
        {
        case 1: return __atomic_load_n(p, __ATOMIC_SEQ_CST);
        case 2: return __atomic_load_n((const uint16_t*)p, __ATOMIC_SEQ_CST);
        case 4: return __atomic_load_n((const uint32_t*)p, __ATOMIC_SEQ_CST);
        default: return __atomic_load_n((const uint64_t*)p, __ATOMIC_SEQ_CST);
        }
#endif
    }
}


int PcMachine::CurIndex()
{
    return tCurCpu;
}


int PcMachine::AcknowledgeIrq(int i)
{
    if (cpuCount == 1)
    {
        return lapic.Pending() ? lapic.Acknowledge() : pic.Acknowledge();
    }

    DevLock lock(*this);
    PcLapic& la = *lapics[i];

    // флаг pending мог посчитать другой поток со старым TPR — проверить заново
    if (la.Deliverable())
    {
        return la.Acknowledge();
    }

    if (i == 0 && pic.Pending() && la.PicRouted())
    {
        return pic.Acknowledge();
    }

    return -1;
}


void PcMachine::ApicDeliver(int from, uint8_t dest, bool logical, int mode, uint8_t vector, bool level, int shorthand)
{
    bool to[MaxCpus] = {};

    // отладка: DIMOBOX_SMPLOG=1 — первые 64 межпроцессорных сообщения, кроме обычных (mode 0)
    static const bool smpLog = []() { char* v = nullptr; size_t len = 0; _dupenv_s(&v, &len, "DIMOBOX_SMPLOG"); bool b = v != nullptr; free(v); return b; }();
    static int smpLogged = 0;

    if (smpLog && (mode != 0 || smpLogged < 16) && smpLogged < 64)
    {
        smpLogged++;
        std::printf("smp ipi from %d dest %02X logical %d mode %d vector %02X shorthand %d\n", from, dest, logical ? 1 : 0, mode, vector, shorthand);
        std::fflush(stdout);
    }

    for (int i = 0; i < cpuCount; i++)
    {
        switch (shorthand)
        {
        case 1: to[i] = i == from; break;
        case 2: to[i] = true; break;
        case 3: to[i] = i != from; break;
        default: to[i] = logical ? lapics[i]->MatchLogical(dest) : (dest == 0xFF || dest == (uint8_t)lapics[i]->index); break;
        }
    }

    ipiModes[mode & 7]++;

    if (mode == 5 || mode == 6)
    {
        ipiLast = ((uint32_t)dest << 24) | ((uint32_t)shorthand << 16) | ((uint32_t)(logical ? 1 : 0) << 8) | (uint32_t)(from & 0xFF);
    }

    for (int i = 0; i < cpuCount; i++)
    {
        if (to[i])
        {
            ipiHit[mode & 7]++;
            break;
        }
    }

    // lowest priority: одному процессору — с наименьшим TPR (при равенстве — с меньшим номером)
    if (mode == 1)
    {
        int best = -1;

        for (int i = 0; i < cpuCount; i++)
        {
            if (to[i] && (best < 0 || lapics[i]->Tpr() < lapics[best]->Tpr()))
            {
                best = i;
            }
        }

        for (int i = 0; i < cpuCount; i++)
        {
            to[i] = i == best;
        }

        mode = 0;
    }

    for (int i = 0; i < cpuCount; i++)
    {
        if (!to[i])
        {
            continue;
        }

        switch (mode)
        {
        case 0:
            lapics[i]->Accept(vector, level);
            break;

        case 5:     // INIT (BSP не сбрасываем: так делает только перезагрузка)
            if (i != 0)
            {
                cpus[i]->SmpPost(PcCpu::SmpInit);
                WakeCpu(i);
            }
            break;

        case 6:     // SIPI
            if (i != 0)
            {
                cpus[i]->SmpPost(PcCpu::SmpSipi, vector);
                WakeCpu(i);
            }
            break;

        default:    // NMI, SMI — нет
            break;
        }
    }
}


void PcMachine::WakeCpu(int i)
{
    if (cpuCount == 1 || i == CurIndex())
    {
        return;
    }

    cpus[i]->Kick();

    // VT-x: прервать вызов гипервизора этого процессора (прерывание, INIT/SIPI, остановка)
    if (hvOn)
    {
        PcHyper* h = i == 0 ? hv.get() : apHv[i].get();

        if (h)
        {
            h->Kick();
        }
    }

    // BSP и AP спят на HLT на condition variable: разбудить
    if (i == 0)
    {
        apWake[0]++;
        std::lock_guard<std::mutex> lock(bspMutex);
        bspCv.notify_all();
    }
    else
    {
        apWake[i]++;
        std::lock_guard<std::mutex> lock(apMutex);
        apCv.notify_all();
    }
}


void PcMachine::SmpGoLive(int me)
{
    for (int i = 0; i < cpuCount; i++)
    {
        PcCpu& c = *cpus[i];

        if (c.smpLive)
        {
            continue;
        }

        if (i == me)
        {
            c.smpLive = true;
            c.JitFlush();
        }
        else
        {
            c.SmpPost(PcCpu::SmpLive);
            c.Kick();
        }
    }
}


void PcMachine::CodeWritten(uint64_t address, uint32_t length)
{
    if (cpuCount == 1)
    {
        cpu.JitWritten((uint32_t)address, length);
        return;
    }

    int me = CurIndex();

    for (int i = 0; i < cpuCount; i++)
    {
        if (i == me)
        {
            cpus[i]->JitWritten((uint32_t)address, length);
        }
        else
        {
            cpus[i]->SmpPost(PcCpu::SmpWritten, (uint32_t)address, length);
            cpus[i]->Kick();
        }
    }
}


void PcMachine::FlushHostAll()
{
    int me = CurIndex();

    for (int i = 0; i < cpuCount; i++)
    {
        if (i == me || cpuCount == 1)
        {
            cpus[i]->FlushHostPages();
        }
        else
        {
            cpus[i]->SmpPost(PcCpu::SmpFlushHost);
            cpus[i]->Kick();
        }
    }
}


void PcMachine::FlushTlbAll()
{
    int me = CurIndex();

    for (int i = 0; i < cpuCount; i++)
    {
        if (i == me || cpuCount == 1)
        {
            cpus[i]->FlushTlb();
        }
        else
        {
            cpus[i]->SmpPost(PcCpu::SmpFlushTlb);
            cpus[i]->Kick();
        }
    }
}


void PcMachine::SmpCodePage(int owner, uint32_t page, bool on)
{
    const uint8_t bit = (uint8_t)(1u << owner);

    for (int i = 0; i < cpuCount; i++)
    {
        PcCpu& c = *cpus[i];

        if (i == owner || page >= c.jitForeign.size())
        {
            continue;
        }

        if (on)
        {
            // сначала бит (новые записи кэша записи его увидят), потом — забыть уже закэшированные
#if defined(_MSC_VER) && !defined(__clang__)
            _InterlockedOr8((volatile char*)&c.jitForeign[page], (char)bit);
#else
            __atomic_fetch_or(&c.jitForeign[page], bit, __ATOMIC_SEQ_CST);
#endif
            c.SmpPost(PcCpu::SmpForgetWrite, page);
            c.Kick();
        }
        else
        {
#if defined(_MSC_VER) && !defined(__clang__)
            _InterlockedAnd8((volatile char*)&c.jitForeign[page], (char)~bit);
#else
            __atomic_fetch_and(&c.jitForeign[page], (uint8_t)~bit, __ATOMIC_SEQ_CST);
#endif
        }
    }
}


void PcMachine::StartAps()
{
    if (cpuCount < 2 || apThreads[1].joinable())
    {
        return;
    }

    apRun = true;
    apHold = false;

    for (int i = 1; i < cpuCount; i++)
    {
        apParked[i] = false;
        apThreads[i] = std::thread([this, i] { ApMain(i); });
    }
}


void PcMachine::StopAps()
{
    if (!apThreads[1].joinable())
    {
        return;
    }

    apRun = false;

    for (int i = 1; i < cpuCount; i++)
    {
        WakeCpu(i);
    }

    {
        std::lock_guard<std::mutex> lock(apMutex);
        apCv.notify_all();
    }

    for (int i = 1; i < cpuCount; i++)
    {
        if (apThreads[i].joinable()) apThreads[i].join();
    }
}


void PcMachine::HoldAps()
{
    if (!apThreads[1].joinable())
    {
        return;
    }

    apHold = true;

    for (int i = 1; i < cpuCount; i++)
    {
        cpus[i]->Kick();
        if (apHv[i]) apHv[i]->Kick();
    }

    {
        std::lock_guard<std::mutex> lock(apMutex);
        apCv.notify_all();
    }

    for (int i = 1; i < cpuCount; i++)
    {
        while (!apParked[i] && apRun)
        {
            std::this_thread::sleep_for(std::chrono::microseconds(100));
        }
    }
}


void PcMachine::ReleaseAps()
{
    apHold = false;

    std::lock_guard<std::mutex> lock(apMutex);
    apCv.notify_all();
}


void PcMachine::ApMain(int index)
{
    tCurCpu = index;
    PcCpu& c = *cpus[index];

    const int chunk = 50000;

#if defined(__linux__) || defined(__ANDROID__)
    // поток унаследовал ядра BSP (на телефоне — только большие). Процессоров гостя больше, чем этих ядер, —
    // разрешить все ядра: иначе два процессора гостя делят одно ядро хоста и ждут друг друга в спин-блокировках
    {
        cpu_set_t set;
        CPU_ZERO(&set);

        if (sched_getaffinity(0, sizeof(set), &set) == 0 && CPU_COUNT(&set) < cpuCount)
        {
            long count = sysconf(_SC_NPROCESSORS_CONF);
            CPU_ZERO(&set);

            for (long k = 0; k < count && k < CPU_SETSIZE; k++)
            {
                CPU_SET((int)k, &set);
            }

            sched_setaffinity(0, sizeof(set), &set);
        }
    }
#endif

    while (apRun)
    {
        // Между двумя HoldAps BSP может успеть снять и снова установить
        // apHold. Сбросить подтверждение до повторной проверки запроса.
        apParked[index] = false;
        if (apHold)
        {
            apParked[index] = true;

            std::unique_lock<std::mutex> lock(apMutex);
            apCv.wait_for(lock, std::chrono::milliseconds(5), [&] { return !apHold || !apRun; });
            continue;
        }

        if (paused)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            continue;
        }

        if (c.smpAny.load(std::memory_order_acquire))
        {
            c.SmpDrain();
        }

        // VT-x: процессор — виртуальный процессор гипервизора (hvOn меняет только поток BSP, пока AP стоят)
        if (hvOn && apHv[index])
        {
            PcHyper& h = *apHv[index];

            if (c.smpReload)
            {
                c.smpReload = false;

                if (!c.waitSipi)
                {
                    h.LoadState();
                }
            }

            uint32_t wake = apWake[index].load();
            bool busy = !c.waitSipi && !h.failed && h.Run();

            if (!busy)
            {
                // HLT, ждёт SIPI или сбой (его разберёт BSP): спать до новости, не дольше 1 мс
                std::unique_lock<std::mutex> lock(apMutex);
                apCv.wait_for(lock, std::chrono::milliseconds(1), [&]
                {
                    return !apRun || apHold || !hvOn || c.smpAny.load(std::memory_order_acquire) || apWake[index].load() != wake;
                });
            }

            continue;
        }

        const uint32_t wake = apWake[index].load();
        int done = c.waitSipi ? 0 : c.Run(chunk);

        if (done < chunk)
        {
            // HLT или ждёт SIPI: спать до прерывания или сообщения (не дольше 1 мс — таймер LAPIC считает BSP)
            std::unique_lock<std::mutex> lock(apMutex);
            apCv.wait_for(lock, std::chrono::milliseconds(1), [&]
            {
                return !apRun || apHold || c.smpAny.load(std::memory_order_acquire) ||
                    apWake[index].load() != wake ||
                    (!c.waitSipi && (c.eflags & PcCpu::FlagIF) && IrqPending(index));
            });
        }
    }

    apParked[index] = true;
}


void PcMachine::HvSaveAll()
{
    if (hv) hv->SaveState();

    for (int i = 1; i < cpuCount; i++)
    {
        // ждущий SIPI процессор в гипервизор не загружался: его состояние — в PcCpu
        if (apHv[i] && !cpus[i]->waitSipi) apHv[i]->SaveState();
    }
}


void PcMachine::HvLoadAll()
{
    if (hv) hv->LoadState();

    for (int i = 1; i < cpuCount; i++)
    {
        cpus[i]->smpReload = false;

        if (apHv[i] && !cpus[i]->waitSipi) apHv[i]->LoadState();
    }
}


void PcMachine::HvDropAll(const std::string& why)
{
    HoldAps();
    HvSaveAll();
    hvOn = false;
    hyperStatus = "VT-x off: " + why;

    // процессоры 1.. — раньше BSP (их VP живут в его разделе)
    for (int i = 1; i < cpuCount; i++)
    {
        apHv[i].reset();
    }

    hv.reset();

    // JIT строится с нуля по текущей памяти
    for (int i = 0; i < cpuCount; i++)
    {
        cpus[i]->FlushTlb();
        cpus[i]->JitFlush();
    }

    ReleaseAps();
}


// ============================================================
// Процессор: сообщения, атомарные LOCK
// ============================================================

void PcCpu::SmpPost(uint8_t kind, uint32_t a, uint32_t b)
{
    {
        std::lock_guard<std::mutex> lock(smpMutex);
        smpBox.push_back({ kind, a, b });
        smpAny.store(true, std::memory_order_release);
    }
}


void PcCpu::SmpDrain()
{
    std::vector<SmpMsg> work;

    {
        std::lock_guard<std::mutex> lock(smpMutex);
        work.swap(smpBox);
        smpAny.store(false, std::memory_order_release);
    }

    smpMsgs += work.size();

    for (const SmpMsg& msg : work)
    {
        switch (msg.kind)
        {
        case SmpCodeWrite:
        {
            uint32_t page = msg.a >> 12;

            if (page < jitCode.size() && jitCode[page] == 1)
            {
                JitCodeWrite(msg.a, msg.b);
            }

            break;
        }

        case SmpWritten:
            JitWritten(msg.a, msg.b);
            break;

        case SmpForgetWrite:
            ForgetWriteHost(m.ram + ((size_t)msg.a << 12));
            break;

        case SmpFlushHost:
            FlushHostPages();
            break;

        case SmpFlushTlb:
            FlushTlb();
            break;

        case SmpInit:
        {
            // INIT: состояние после сброса, ожидание SIPI. TSC общий с BSP, APIC ID и база LAPIC остаются
            uint64_t tsc = m.cpu.tscOffset;
            smpReload = true;
            Reset();
            jitEnabled = m.config.jit;
            tscOffset = tsc;
            waitSipi = true;

            PcMachine::DevLock lock(m);
            uint64_t base = lapic->baseMsr;
            lapic->Reset();
            lapic->baseMsr = base;
            break;
        }

        case SmpSipi:
            if (waitSipi)
            {
                LoadSegReal(CS, (uint16_t)(msg.a << 8));
                smpReload = true;
                eip = 0;
                ripHigh = 0;
                waitSipi = false;
                halted = false;
                m.SmpGoLive(cpuIndex);
            }

            break;

        case SmpLive:
            // код JIT, переведённый без барьеров, — заново
            if (!smpLive)
            {
                smpLive = true;
                JitFlush();
            }

            break;

        default:
            break;
        }
    }
}


void PcCpu::JitForeignWrite(uint32_t a, uint32_t size)
{
    uint8_t mask = jitForeign[a >> 12];

    for (int i = 0; i < m.cpuCount; i++)
    {
        if (mask & (1u << i))
        {
            m.cpus[i]->SmpPost(SmpCodeWrite, a, size);
            m.cpus[i]->Kick();
        }
    }
}


void PcCpu::PteUpdate(uint64_t address, uint32_t old, uint32_t value)
{
    uint8_t* p = nullptr;

    if (smp && !(address & 3))
    {
        if (address >> 32)
        {
            p = m.HighPtr(address);
        }
        else if (m.IsFast((uint32_t)address))
        {
            p = m.ram + address;
        }
    }

    if (!p)
    {
        PhysWrite32(address, value);
        return;
    }

    // как у процессора: биты ставятся атомарно; другой процессор изменил запись по существу (не A/D) —
    // ничего не ставим (трансляция и так устарела, гость сбросит TLB)
    const uint32_t bits = value & ~old;
    uint64_t cur = old;

    for (;;)
    {
        if (((uint32_t)cur & ~0x60u) != (old & ~0x60u))
        {
            return;
        }

        if (Cas(p, 4, cur, (uint32_t)cur | bits))
        {
            break;
        }
    }

    JitCheckWrite((uint32_t)(p - m.ram), 4);
}


uint8_t* PcCpu::LockPtr(uint64_t lin, int size, bool lin64)
{
    if ((lin & 0xFFF) + (uint64_t)size > 0x1000)
    {
        return nullptr;
    }

#if !defined(_M_X64) && !defined(__x86_64__)
    // ARM64: атомарные команды хоста — только по выровненному адресу
    if (lin & (uint64_t)(size - 1))
    {
        return nullptr;
    }
#endif

    // проверка как у записи: #PF на странице только для чтения, бит D
    uint64_t phys = lin64 ? Translate64(lin, true, cpl == 3) : Translate((uint32_t)lin, true, UserAccess());

    if (phys >> 32)
    {
        uint8_t* p = m.HighPtr(phys);

        return p && m.HighPtr(phys + (uint64_t)size - 1) ? p : nullptr;
    }

    uint32_t a = (uint32_t)phys & m.a20Mask;

    if (m.IsFast(a) && m.IsFast(a + (uint32_t)size - 1))
    {
        return m.ram + a;
    }

    return nullptr;
}


uint64_t PcCpu::LockRead(uint64_t lin, int size, bool lin64)
{
    if (!lockHost)
    {
        smpLockOps++;

        if (uint8_t* p = LockPtr(lin, size, lin64))
        {
            uint64_t v = AtomicLoad(p, size);

            lockHost = p;
            lockLin = lin;
            lockOld = v;
            lockSize = (uint8_t)size;
            return v;
        }
    }

    // без атомарности: MMIO, стык страниц, второе чтение той же команды
    bool keep = lockHost != nullptr;

    if (!keep)
    {
        smpLockSlow++;
    }

    lockTx = false;

    uint64_t v;

    if (lin64)
    {
        switch (size)
        {
        case 1: v = Lin8(lin); break;
        case 2: v = Lin16(lin); break;
        case 4: v = Lin32(lin); break;
        default: v = Lin64(lin); break;
        }
    }
    else
    {
        switch (size)
        {
        case 1: v = ReadLin8((uint32_t)lin, UserAccess()); break;
        case 2: v = ReadLin16((uint32_t)lin, UserAccess()); break;
        default: v = ReadLin32((uint32_t)lin, UserAccess()); break;
        }
    }

    lockTx = keep;
    return v;
}


bool PcCpu::LockWrite(uint64_t lin, int size, uint64_t v)
{
    if (!lockHost || lin != lockLin || size != lockSize)
    {
        return false;
    }

    uint8_t* p = lockHost;
    uint64_t expect = lockOld;

    lockHost = nullptr;
    lockTx = false;

    if (!Cas(p, size, expect, v))
    {
        // другой процессор успел изменить операнд: откат и команда заново
        smpLockRetry++;
        throw PcFault{ LockRetry, false, 0 };
    }

    JitCheckWrite((uint32_t)(p - m.ram), (uint32_t)size);
    return true;
}


bool PcCpu::LockCmpxchg8(uint64_t lin, bool lin64, uint64_t expect, uint64_t value, uint64_t& old)
{
    uint8_t* p = LockPtr(lin, 8, lin64);

    if (!p)
    {
        return false;
    }

    old = expect;

    if (Cas(p, 8, old, value))
    {
        JitCheckWrite((uint32_t)(p - m.ram), 8);
    }

    return true;
}


bool PcCpu::LockCmpxchg16(uint64_t lin, const uint64_t expect[2], const uint64_t value[2], uint64_t old[2])
{
    uint8_t* p = LockPtr(lin, 16, true);

    if (!p || ((uintptr_t)p & 15))
    {
        return false;
    }

    bool ok;

#if defined(_MSC_VER) && !defined(__clang__) && defined(_M_X64)
    long long cmp[2] = { (long long)expect[0], (long long)expect[1] };
    ok = _InterlockedCompareExchange128((volatile long long*)p, (long long)value[1], (long long)value[0], cmp) != 0;
    old[0] = (uint64_t)cmp[0];
    old[1] = (uint64_t)cmp[1];
#elif defined(_MSC_VER) || !defined(__SIZEOF_INT128__)
    // 32-битный хост (Android x86): 128-битного CAS нет — обычным путём интерпретатора
    (void)expect; (void)value; (void)old; (void)ok;
    return false;
#else
    unsigned __int128 e = ((unsigned __int128)expect[1] << 64) | expect[0];
    unsigned __int128 n = ((unsigned __int128)value[1] << 64) | value[0];
    ok = __atomic_compare_exchange_n((unsigned __int128*)p, &e, n, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    old[0] = (uint64_t)e;
    old[1] = (uint64_t)(e >> 64);
#endif

    if (ok)
    {
        JitCheckWrite((uint32_t)(p - m.ram), 16);
    }

    return true;
}
