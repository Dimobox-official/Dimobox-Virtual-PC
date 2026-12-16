#include "PcAcpi.h"
#include "PcMachine.h"

#include <chrono>
#include <cstring>
#include <string>
#include <vector>


namespace
{

    double NowUs()
    {
        using namespace std::chrono;

        // часы гостя (с «прыжком времени» при простое на загрузке)
        return (double)PcCpu::HostNs() / 1000.0;
    }

}



// ============================================================
// Управление питанием ACPI (PIIX4 PM)
// ============================================================

void PcAcpiPm::Reset()
{
    sts = 0;
    en = 0;
    cnt = 0;
    gpeSts = 0;
    gpeEn = 0;
    smiSts = 0;
    powerButtonRequest = false;
}


uint8_t PcAcpiPm::ReadByte(uint16_t port)
{
    // регистры описаны относительно базы 600h
    port = port == 0xB2 ? port : (uint16_t)(port - base + 0x600);

    switch (port)
    {
    case 0xB3: return smiSts;
    case 0x600: return (uint8_t)sts;
    case 0x601: return (uint8_t)(sts >> 8);
    case 0x602: return (uint8_t)en;
    case 0x603: return (uint8_t)(en >> 8);
    case 0x604: return (uint8_t)cnt;
    case 0x605: return (uint8_t)((cnt >> 8) & ~0x20);   // SLP_EN читается как 0
    case 0x620: return (uint8_t)gpeSts;
    case 0x621: return (uint8_t)(gpeSts >> 8);
    case 0x622: return (uint8_t)gpeEn;
    case 0x623: return (uint8_t)(gpeEn >> 8);
    default: break;
    }

    if (port >= 0x608 && port < 0x60C)
    {
        // PM-таймер 3,579545 МГц, 32 бита
        uint32_t timer = (uint32_t)(uint64_t)(NowUs() * 3.579545);

        return (uint8_t)(timer >> (8 * (port - 0x608)));
    }

    return 0;
}


void PcAcpiPm::WriteByte(uint16_t port, uint8_t v)
{
    port = port == 0xB2 ? port : (uint16_t)(port - base + 0x600);

    switch (port)
    {
    case 0xB2:
        // SMI_CMD: включить / выключить режим ACPI
        if (v == 0xF1)
        {
            cnt |= 1;
        }
        else if (v == 0xF0)
        {
            cnt &= ~1;
        }

        // SMM не эмулируется: команда считается выполненной сразу (SeaBIOS ждёт статус 0)
        smiSts = 0;
        return;

    case 0xB3:
        smiSts = v;
        return;

    case 0x600: sts &= (uint16_t)~v; return;                   // запись 1 сбрасывает
    case 0x601: sts &= (uint16_t)~(v << 8); return;
    case 0x602: en = (uint16_t)((en & 0xFF00) | v); CheckSci(); return;
    case 0x603: en = (uint16_t)((en & 0x00FF) | (v << 8)); CheckSci(); return;
    case 0x604: cnt = (uint16_t)((cnt & 0xFF01) | (v & 0xFE)); return;   // SCI_EN меняется через SMI_CMD

    case 0x605:
    {
        cnt = (uint16_t)((cnt & 0x00FF) | ((v & ~0x20) << 8));

        if (v & 0x20)
        {
            // SLP_EN: SLP_TYP 5 (\_S5) — выключение, остальные состояния сна сразу «просыпаются»
            int type = (v >> 2) & 7;

            if (type == 5)
            {
                m.powerOffRequested = true;
            }
            else
            {
                sts |= 0x8000;      // WAK_STS
            }
        }

        return;
    }

    case 0x620: gpeSts &= (uint16_t)~v; return;
    case 0x621: gpeSts &= (uint16_t)~(v << 8); return;
    case 0x622: gpeEn = (uint16_t)((gpeEn & 0xFF00) | v); return;
    case 0x623: gpeEn = (uint16_t)((gpeEn & 0x00FF) | (v << 8)); return;
    default: return;
    }
}


uint32_t PcAcpiPm::Read(uint16_t port, int bytes)
{
    uint32_t v = 0;

    for (int i = 0; i < bytes; i++)
    {
        v |= (uint32_t)ReadByte((uint16_t)(port + i)) << (8 * i);
    }

    return v;
}


void PcAcpiPm::Write(uint16_t port, uint32_t value, int bytes)
{
    for (int i = 0; i < bytes; i++)
    {
        WriteByte((uint16_t)(port + i), (uint8_t)(value >> (8 * i)));
    }
}


void PcAcpiPm::CheckSci()
{
    if ((cnt & 1) && (sts & en & 0x0521))
    {
        m.RaiseIrq(9);
    }
}


void PcAcpiPm::PowerButton()
{
    sts |= 0x0100;      // PWRBTN_STS

    CheckSci();
}


void PcAcpiPm::Update()
{
    if (powerButtonRequest.exchange(false))
    {
        // ОС без ACPI кнопку не услышит: тогда выключаем сразу
        if (!(cnt & 1) || !(en & 0x0100))
        {
            m.powerOffRequested = true;
        }
        else
        {
            PowerButton();
        }
    }
}



// ============================================================
// Локальный APIC
// ============================================================

void PcLapic::Reset()
{
    std::memset(irr, 0, sizeof(irr));
    std::memset(isr, 0, sizeof(isr));
    std::memset(tmr, 0, sizeof(tmr));

    tpr = 0;
    svr = 0xFF;
    ldr = 0;
    dfr = 0xFFFFFFFF;
    esr = 0;
    icrLow = 0;
    icrHigh = 0;
    lvtTimer = lvtThermal = lvtPerf = lvtError = 0x10000;
    lint0 = lint1 = 0x10000;
    initialCount = 0;
    divideConfig = 0;
    timerArmed = false;
    baseMsr = 0xFEE00900;

    Recompute();
}


int PcLapic::Highest(const uint32_t* bits)
{
    for (int i = 7; i >= 0; i--)
    {
        if (bits[i])
        {
            unsigned long index = 31;

            while (!(bits[i] & (1u << index)))
            {
                index--;
            }

            return i * 32 + (int)index;
        }
    }

    return -1;
}


void PcLapic::Recompute()
{
    bool on = GloballyEnabled() && (svr & 0x100);

    int v = Highest(irr);
    int inService = Highest(isr);

    int ppr = std::max((int)(tpr & 0xF0), inService >= 0 ? (inService & 0xF0) : 0);

    pending = on && v >= 16 && (v & 0xF0) > ppr;

    // 8259 работает, пока APIC выключен или LINT0 в режиме ExtINT и не замаскирован
    picRouted = !on || (!(lint0 & 0x10000) && ((lint0 >> 8) & 7) == 7);
}


void PcLapic::SetBaseMsr(uint64_t value)
{
    // бит 8 (BSP) — только у процессора 0
    baseMsr = (value & 0xFFFFF800ull) | (index == 0 ? 0x100u : 0u);

    Recompute();
}


void PcLapic::Accept(uint8_t vector, bool level)
{
    if (!GloballyEnabled() || vector < 16)
    {
        return;
    }

    irr[vector >> 5] |= 1u << (vector & 31);

    if (level)
    {
        tmr[vector >> 5] |= 1u << (vector & 31);
    }
    else
    {
        tmr[vector >> 5] &= ~(1u << (vector & 31));
    }

    Recompute();

    // SMP: процессор этого LAPIC может работать в другом потоке (или спать на HLT) — разбудить
    if (m.cpuCount > 1)
    {
        m.WakeCpu(index);
    }
}


int PcLapic::Acknowledge()
{
    int v = Highest(irr);

    if (v < 16)
    {
        return svr & 0xFF;      // ложное прерывание
    }

    irr[v >> 5] &= ~(1u << (v & 31));
    isr[v >> 5] |= 1u << (v & 31);

    Recompute();

    return v;
}


uint32_t PcLapic::Divisor() const
{
    uint32_t v = (divideConfig & 3) | ((divideConfig & 8) >> 1);

    return v == 7 ? 1 : 2u << v;
}


// частота шины APIC: 100 МГц
uint32_t PcLapic::CurrentCount()
{
    if (!timerArmed || initialCount == 0)
    {
        return 0;
    }

    double ticks = (NowUs() - timerStartUs) * 100.0 / Divisor();

    if (ticks >= initialCount)
    {
        if ((lvtTimer >> 17) & 1)
        {
            return initialCount - (uint32_t)((uint64_t)ticks % initialCount);
        }

        return 0;
    }

    return initialCount - (uint32_t)ticks;
}


void PcLapic::Update()
{
    if (!timerArmed || initialCount == 0)
    {
        return;
    }

    double period = (double)initialCount * Divisor() / 100.0;   // мкс
    double now = NowUs();

    if (now - timerStartUs < period)
    {
        return;
    }

    if (!(lvtTimer & 0x10000))
    {
        Accept((uint8_t)lvtTimer, false);
    }

    if ((lvtTimer >> 17) & 1)
    {
        // периодический: следующий период, без накопления пропущенных
        uint64_t periods = (uint64_t)((now - timerStartUs) / period);

        timerStartUs += periods * period;
    }
    else
    {
        timerArmed = false;
    }
}


uint32_t PcLapic::Read(uint32_t offset)
{
    offset &= 0xFF0;

    if (offset >= 0x100 && offset < 0x180) return isr[(offset - 0x100) >> 4];
    if (offset >= 0x180 && offset < 0x200) return tmr[(offset - 0x180) >> 4];
    if (offset >= 0x200 && offset < 0x280) return irr[(offset - 0x200) >> 4];

    switch (offset)
    {
    case 0x020: return (uint32_t)index << 24;      // APIC ID = номер процессора
    case 0x030: return 0x00050014;          // версия 14h, 6 LVT
    case 0x080: return tpr;
    case 0x090: return 0;
    case 0x0A0:
    {
        int inService = Highest(isr);

        return (uint32_t)std::max((int)(tpr & 0xF0), inService >= 0 ? (inService & 0xF0) : 0);
    }
    case 0x0D0: return ldr;
    case 0x0E0: return dfr;
    case 0x0F0: return svr;
    case 0x280: return esr;
    case 0x300: return icrLow & ~0x1000u;   // доставлено сразу
    case 0x310: return icrHigh;
    case 0x320: return lvtTimer;
    case 0x330: return lvtThermal;
    case 0x340: return lvtPerf;
    case 0x350: return lint0;
    case 0x360: return lint1;
    case 0x370: return lvtError;
    case 0x380: return initialCount;
    case 0x390: return CurrentCount();
    case 0x3E0: return divideConfig;
    default: return 0;
    }
}


void PcLapic::Write(uint32_t offset, uint32_t value)
{
    offset &= 0xFF0;

    switch (offset)
    {
    case 0x080:
        tpr = value & 0xFF;
        break;

    case 0x0B0:
    {
        // EOI: снять самый приоритетный бит ISR
        int v = Highest(isr);

        if (v >= 0)
        {
            isr[v >> 5] &= ~(1u << (v & 31));

            if (tmr[v >> 5] & (1u << (v & 31)))
            {
                m.ioapic.Eoi((uint8_t)v);
            }
        }

        break;
    }

    case 0x0D0: ldr = value & 0xFF000000; break;
    case 0x0E0: dfr = value | 0x0FFFFFFF; break;
    case 0x0F0: svr = value & 0x3FF; break;
    case 0x280: esr = 0; break;
    case 0x310: icrHigh = value & 0xFF000000; break;

    case 0x300:
    {
        icrLow = value & ~0x1000u;

        int mode = (value >> 8) & 7;
        int shorthand = (value >> 18) & 3;

        // несколько процессоров: доставка любому (INIT, SIPI, IPI, сокращения) — PcSmp.cpp
        if (m.cpuCount > 1)
        {
            // INIT level de-assert (режим 5 без бита assert) — только синхронизация шины, ничего не делает
            if (!(mode == 5 && !(value & 0x4000)))
                m.ApicDeliver(index, (uint8_t)(icrHigh >> 24), (value & 0x800) != 0, mode, (uint8_t)value, (value & 0x8000) != 0, shorthand);
        }
        // фиксированное прерывание себе (процессор один)
        else if (mode == 0 && (shorthand == 1 || shorthand == 2 || (shorthand == 0 && (icrHigh >> 24) == 0)))
        {
            Accept((uint8_t)value, false);
        }

        break;
    }

    case 0x320: lvtTimer = value & 0x700FF; break;
    case 0x330: lvtThermal = value & 0x107FF; break;
    case 0x340: lvtPerf = value & 0x107FF; break;
    case 0x350: lint0 = value & 0x1A7FF; break;
    case 0x360: lint1 = value & 0x1A7FF; break;
    case 0x370: lvtError = value & 0x100FF; break;

    case 0x380:
        initialCount = value;
        timerArmed = value != 0;
        timerStartUs = NowUs();
        break;

    case 0x3E0:
        divideConfig = value & 0xB;
        break;

    default:
        break;
    }

    Recompute();
}



// ============================================================
// I/O APIC
// ============================================================

void PcIoApic::Reset()
{
    index = 0;
    id = 1;

    for (uint64_t& e : redir)
    {
        e = 0x10000;        // замаскировано
    }
}


uint32_t PcIoApic::Read(uint32_t offset)
{
    if ((offset & 0xFF) == 0x00)
    {
        return index;
    }

    if ((offset & 0xFF) != 0x10)
    {
        return 0;
    }

    switch (index)
    {
    case 0x00: return (uint32_t)id << 24;
    case 0x01: return 0x00170011;           // 24 входа, версия 11h
    case 0x02: return (uint32_t)id << 24;
    default: break;
    }

    if (index >= 0x10 && index < 0x10 + 48)
    {
        uint64_t e = redir[(index - 0x10) / 2];

        return (index & 1) ? (uint32_t)(e >> 32) : (uint32_t)e;
    }

    return 0;
}


void PcIoApic::Write(uint32_t offset, uint32_t value)
{
    if ((offset & 0xFF) == 0x00)
    {
        index = value & 0xFF;
        return;
    }

    if ((offset & 0xFF) != 0x10)
    {
        return;
    }

    if (index == 0x00)
    {
        id = (uint8_t)((value >> 24) & 0x0F);
        return;
    }

    if (index >= 0x10 && index < 0x10 + 48)
    {
        uint64_t& e = redir[(index - 0x10) / 2];

        if (index & 1)
        {
            e = (e & 0xFFFFFFFFull) | ((uint64_t)value << 32);
        }
        else
        {
            // бит 12 (доставка) и 14 (Remote IRR) только для чтения
            e = (e & 0xFFFFFFFF00005000ull) | (value & ~0x5000u);
        }
    }
}


void PcIoApic::Raise(int irq)
{
    // ISA IRQ 0 (таймер) подключён к входу 2, как у настоящих чипсетов
    RaiseGsi(irq == 0 ? 2 : irq);
}


void PcIoApic::RaiseGsi(int gsi)
{
    if (gsi < 0 || gsi >= 24)
    {
        return;
    }

    uint64_t& e = redir[gsi];

    if (e & 0x10000)
    {
        return;
    }

    int mode = (int)((e >> 8) & 7);

    if (mode != 0 && mode != 1)
    {
        return;         // NMI, SMI, INIT, ExtINT не используются
    }

    bool level = (e >> 15) & 1;

    if (level)
    {
        e |= 0x4000;    // Remote IRR
    }

    // несколько процессоров: поле назначения (физический APIC ID или логическая маска), lowest priority
    if (m.cpuCount > 1)
    {
        m.ApicDeliver(-1, (uint8_t)(e >> 56), (e & 0x800) != 0, mode, (uint8_t)e, level, 0);
        return;
    }

    m.lapic.Accept((uint8_t)e, level);
}


void PcIoApic::Eoi(uint8_t vector)
{
    for (uint64_t& e : redir)
    {
        if ((uint8_t)e == vector)
        {
            e &= ~0x4000ull;
        }
    }
}



// ============================================================
// Таблицы ACPI
// ============================================================

namespace
{

    using Bytes = std::vector<uint8_t>;


    void Add(Bytes& b, const Bytes& x)
    {
        b.insert(b.end(), x.begin(), x.end());
    }


    void Put16(uint8_t* p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }

    void Put32(uint8_t* p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (8 * i)); }

    void Put64(uint8_t* p, uint64_t v) { for (int i = 0; i < 8; i++) p[i] = (uint8_t)(v >> (8 * i)); }


    // ---- AML ----

    Bytes PkgLength(size_t content)
    {
        size_t len = content + 1;

        if (len < 0x40)
        {
            return { (uint8_t)len };
        }

        len = content + 2;

        if (len < 0x1000)
        {
            return { (uint8_t)(0x40 | (len & 0x0F)), (uint8_t)(len >> 4) };
        }

        len = content + 3;

        return { (uint8_t)(0x80 | (len & 0x0F)), (uint8_t)(len >> 4), (uint8_t)(len >> 12) };
    }


    Bytes Pkg(const Bytes& opcode, const Bytes& content)
    {
        Bytes b = opcode;

        Add(b, PkgLength(content.size()));
        Add(b, content);

        return b;
    }


    // имя из 4 символов; "\\_SB_" — от корня
    Bytes NameString(const char* name)
    {
        Bytes b;

        if (name[0] == '\\')
        {
            b.push_back('\\');
            name++;
        }

        for (int i = 0; i < 4; i++)
        {
            b.push_back(name[i] ? (uint8_t)name[i] : (uint8_t)'_');

            if (!name[i])
            {
                for (int k = i + 1; k < 4; k++)
                {
                    b.push_back('_');
                }

                break;
            }
        }

        return b;
    }


    Bytes Int(uint64_t v)
    {
        if (v == 0) return { 0x00 };
        if (v == 1) return { 0x01 };
        if (v <= 0xFF) return { 0x0A, (uint8_t)v };
        if (v <= 0xFFFF) return { 0x0B, (uint8_t)v, (uint8_t)(v >> 8) };

        return { 0x0C, (uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16), (uint8_t)(v >> 24) };
    }


    // EISA ID: "PNP0A03" -> сжатое 32-битное число
    Bytes EisaId(const char* id)
    {
        uint32_t w = ((uint32_t)(id[0] - 0x40) << 10) | ((uint32_t)(id[1] - 0x40) << 5) | (uint32_t)(id[2] - 0x40);

        auto hex = [](char c) { return (uint32_t)(c <= '9' ? c - '0' : c - 'A' + 10); };

        uint8_t b2 = (uint8_t)((hex(id[3]) << 4) | hex(id[4]));
        uint8_t b3 = (uint8_t)((hex(id[5]) << 4) | hex(id[6]));

        return { 0x0C, (uint8_t)(w >> 8), (uint8_t)w, b2, b3 };
    }


    Bytes Name(const char* name, const Bytes& value)
    {
        Bytes b = { 0x08 };

        Add(b, NameString(name));
        Add(b, value);

        return b;
    }


    Bytes Scope(const char* name, const Bytes& content)
    {
        Bytes c = NameString(name);

        Add(c, content);

        return Pkg({ 0x10 }, c);
    }


    Bytes Device(const char* name, const Bytes& content)
    {
        Bytes c = NameString(name);

        Add(c, content);

        return Pkg({ 0x5B, 0x82 }, c);
    }


    Bytes Buffer(const Bytes& data)
    {
        Bytes c = Int(data.size());

        Add(c, data);

        return Pkg({ 0x11 }, c);
    }


    Bytes Package(const std::vector<Bytes>& items)
    {
        Bytes c = { (uint8_t)items.size() };

        for (const Bytes& i : items)
        {
            Add(c, i);
        }

        return Pkg({ 0x12 }, c);
    }


    Bytes Processor(const char* name, uint8_t id, uint32_t pblk, uint8_t pblkLen)
    {
        Bytes c = NameString(name);

        c.push_back(id);

        for (int i = 0; i < 4; i++)
        {
            c.push_back((uint8_t)(pblk >> (8 * i)));
        }

        c.push_back(pblkLen);

        return Pkg({ 0x5B, 0x83 }, c);
    }


    // ---- ресурсы (_CRS) ----

    Bytes Io(uint16_t base, uint8_t length)
    {
        return { 0x47, 0x01, (uint8_t)base, (uint8_t)(base >> 8), (uint8_t)base, (uint8_t)(base >> 8), 0x01, length };
    }


    Bytes Irq(int irq)
    {
        uint16_t mask = (uint16_t)(1u << irq);

        return { 0x22, (uint8_t)mask, (uint8_t)(mask >> 8) };
    }


    Bytes WordRange(uint8_t type, uint8_t typeFlags, uint16_t min, uint16_t max)
    {
        uint16_t len = (uint16_t)(max - min + 1);

        return { 0x88, 0x0D, 0x00, type, 0x0C, typeFlags, 0, 0, (uint8_t)min, (uint8_t)(min >> 8),
            (uint8_t)max, (uint8_t)(max >> 8), 0, 0, (uint8_t)len, (uint8_t)(len >> 8) };
    }


    Bytes DWordMemory(uint32_t min, uint32_t max)
    {
        Bytes b = { 0x87, 0x17, 0x00, 0x00, 0x0C, 0x01 };

        uint32_t values[5] = { 0, min, max, 0, max - min + 1 };

        for (uint32_t v : values)
        {
            for (int i = 0; i < 4; i++)
            {
                b.push_back((uint8_t)(v >> (8 * i)));
            }
        }

        return b;
    }


    Bytes Crs(std::initializer_list<Bytes> parts)
    {
        Bytes data;

        for (const Bytes& p : parts)
        {
            Add(data, p);
        }

        data.push_back(0x79);
        data.push_back(0x00);

        return Name("_CRS", Buffer(data));
    }


    Bytes IsaDevice(const char* name, const char* hid, std::initializer_list<Bytes> resources)
    {
        Bytes c = Name("_HID", EisaId(hid));

        Add(c, Crs(resources));

        return Device(name, c);
    }


    Bytes Dsdt(uint32_t ramTop, bool sb16, int cpuCount, bool hpetEnabled, bool modem)
    {
        Bytes isa = Name("_ADR", Int(0x00010000));

        Add(isa, IsaDevice("PIC", "PNP0000", { Io(0x20, 2), Io(0xA0, 2), Irq(2) }));
        Add(isa, IsaDevice("DMA", "PNP0200", { Io(0x00, 0x10), Io(0x81, 0x0F), Io(0xC0, 0x20), { 0x2A, 0x10, 0x05 } }));
        Add(isa, IsaDevice("TMR", "PNP0100", { Io(0x40, 4), Irq(0) }));
        Add(isa, IsaDevice("RTC", "PNP0B00", { Io(0x70, 2), Irq(8) }));
        Add(isa, IsaDevice("SPKR", "PNP0800", { Io(0x61, 1) }));
        Add(isa, IsaDevice("KBD", "PNP0303", { Io(0x60, 1), Io(0x64, 1), Irq(1) }));
        Add(isa, IsaDevice("MOU", "PNP0F13", { Irq(12) }));
        Add(isa, IsaDevice("COPR", "PNP0C04", { Io(0xF0, 0x10), Irq(13) }));

        // Sound Blaster 16 (совместимые, PNPB003): 220h, OPL3 388h, IRQ 5, DMA 1 (8 бит) и 5 (16 бит) — Windows 98/ME
        // находят карту сами при загрузке, без «Установки оборудования»
        if (sb16)
        {
            Add(isa, IsaDevice("SB16", "PNPB003", { Io(0x220, 0x10), Io(0x388, 4), Irq(5), { 0x2A, 0x02, 0x00 }, { 0x2A, 0x20, 0x02 } }));
        }

        if (modem)
        {
            // ACPI guests may ignore the legacy BIOS port table. Enumerate
            // both UARTs so the modem keeps its COM2 assignment.
            for (int port = 1; port <= 2; ++port)
            {
                Bytes uart = Name("_HID", EisaId("PNP0501"));
                Add(uart, Name("_UID", Int(port)));
                Add(uart, Crs({ Io(port == 1 ? 0x3F8 : 0x2F8, 8), Irq(port == 1 ? 4 : 3) }));
                Add(isa, Device(port == 1 ? "COM1" : "COM2", uart));
            }
        }

        Bytes pci = Name("_HID", EisaId("PNP0A03"));

        Add(pci, Name("_ADR", Int(0)));
        Add(pci, Name("_UID", Int(0)));
        Add(pci, Name("_BBN", Int(0)));
        Add(pci, Crs({
            WordRange(2, 0, 0, 0),                      // шина 0
            Io(0xCF8, 8),
            WordRange(1, 3, 0x0000, 0x0CF7),
            WordRange(1, 3, 0x0D00, 0xFFFF),
            DWordMemory(0x000A0000, 0x000BFFFF),
            DWordMemory(ramTop, 0xFEBFFFFF),
        }));
        Add(pci, Device("ISA", isa));

        // прерывания PCI: AHCI (слот 3) -> 11, сеть (слот 4) -> 10, HD Audio (слот 5) -> 11
        Add(pci, Name("_PRT", Package({
            Package({ Int(0x0002FFFF), Int(0), Int(0), Int(11) }),
            Package({ Int(0x0003FFFF), Int(0), Int(0), Int(11) }),
            Package({ Int(0x0004FFFF), Int(0), Int(0), Int(10) }),
            Package({ Int(0x0005FFFF), Int(0), Int(0), Int(11) }),
                Package({ Int(0x0006FFFF), Int(0), Int(0), Int(11) }),
                Package({ Int(0x0008FFFF), Int(0), Int(0), Int(11) }),
                Package({ Int(0x0009FFFF), Int(0), Int(0), Int(10) }),
                Package({ Int(0x000AFFFF), Int(0), Int(0), Int(11) }),
        })));

        // HPET
        if (hpetEnabled)
        {
            Bytes h = Name("_HID", EisaId("PNP0103"));

            Add(h, Name("_UID", Int(0)));
            Add(h, Name("_CRS", Buffer({ 0x86, 0x09, 0x00, 0x01, 0x00, 0x00, 0xD0, 0xFE, 0x00, 0x04, 0x00, 0x00, 0x79, 0x00 })));
            Add(pci, Device("HPET", h));
        }

        // процессоры: CPU1 — второй процессор SMP (без блока P_BLK: состояния C у него не моделируются)
        Bytes processors = Processor("CPU0", 0, 0x610, 6);

        static const char* const names[] = { "CPU0", "CPU1", "CPU2", "CPU3" };

        for (int i = 1; i < cpuCount && i < 4; i++)
        {
            Add(processors, Processor(names[i], (uint8_t)i, 0, 0));
        }

        Bytes body = Scope("\\_PR", processors);

        Add(body, Name("\\_S5", Package({ Int(5), Int(5), Int(0), Int(0) })));
        Add(body, Scope("\\_SB", Device("PCI0", pci)));

        return body;
    }


    void Header(uint8_t* t, const char* signature, uint32_t length, uint8_t revision)
    {
        std::memcpy(t, signature, 4);
        Put32(t + 4, length);
        t[8] = revision;
        std::memcpy(t + 10, "DMBX  ", 6);
        std::memcpy(t + 16, "DIMOBOX ", 8);
        Put32(t + 24, 1);
        std::memcpy(t + 28, "DMBX", 4);
        Put32(t + 32, 1);
    }


    void Checksum(uint8_t* t, uint32_t length, int at)
    {
        t[at] = 0;

        uint8_t sum = 0;

        for (uint32_t i = 0; i < length; i++)
        {
            sum = (uint8_t)(sum + t[i]);
        }

        t[at] = (uint8_t)(0 - sum);
    }


    // обобщённый адрес (GAS) в порт ввода-вывода
    void IoGas(uint8_t* p, uint8_t bits, uint32_t port)
    {
        p[0] = 1;
        p[1] = bits;
        p[2] = 0;
        p[3] = 0;
        Put64(p + 4, port);
    }

}


void BuildAcpiTables(PcMachine& m)
{
    uint32_t base = m.ramSize - AcpiAreaSize;
    uint8_t* area = m.ram + base;

    std::memset(area, 0, AcpiAreaSize);

    uint32_t facs = base;
    uint32_t dsdt = base + 0x40;

    // FACS (64 байта, выровнена на 64)
    std::memcpy(area, "FACS", 4);
    Put32(area + 4, 64);
    area[32] = 1;

    // DSDT
    Bytes aml = Dsdt(m.ramSize, m.config.sound, m.cpuCount, m.config.hpetEnabled, m.config.modem);
    uint32_t dsdtLength = 36 + (uint32_t)aml.size();

    Header(m.ram + dsdt, "DSDT", dsdtLength, 1);
    std::memcpy(m.ram + dsdt + 36, aml.data(), aml.size());
    Checksum(m.ram + dsdt, dsdtLength, 9);

    uint32_t fadt = (dsdt + dsdtLength + 15) & ~15u;

    // FADT 3.0 (244 байта)
    {
        uint8_t* t = m.ram + fadt;

        Header(t, "FACP", 244, 3);
        Put32(t + 36, facs);
        Put32(t + 40, dsdt);
        t[45] = 1;                  // настольный ПК
        Put16(t + 46, 9);           // SCI
        Put32(t + 48, 0xB2);        // SMI_CMD
        t[52] = 0xF1;
        t[53] = 0xF0;
        Put32(t + 56, 0x600);       // PM1a_EVT
        Put32(t + 64, 0x604);       // PM1a_CNT
        Put32(t + 76, 0x608);       // PM_TMR
        Put32(t + 80, 0x620);       // GPE0
        t[88] = 4;
        t[89] = 2;
        t[91] = 4;
        t[92] = 4;
        Put16(t + 96, 101);         // C2 нет
        Put16(t + 98, 1001);        // C3 нет
        t[106] = 0x0D;
        t[108] = 0x32;              // CMOS: век
        Put16(t + 109, 0x0003);     // устаревшие устройства ISA и 8042
        // WBINVD, C1, нет кнопки сна, 32-битный PM-таймер, регистр сброса
        Put32(t + 112, (1u << 0) | (1u << 2) | (1u << 5) | (1u << 8) | (1u << 10));
        IoGas(t + 116, 8, 0xCF9);
        t[128] = 0x06;
        Put64(t + 132, facs);
        Put64(t + 140, dsdt);
        IoGas(t + 148, 32, 0x600);
        IoGas(t + 172, 16, 0x604);
        IoGas(t + 208, 32, 0x608);
        IoGas(t + 220, 32, 0x620);
        Checksum(t, 244, 9);
    }

    // MADT: процессор, I/O APIC, переназначения IRQ 0 -> 2 и SCI, NMI на LINT1
    uint32_t madt = (fadt + 244 + 15) & ~15u;
    uint32_t madtLength;

    {
        uint8_t* t = m.ram + madt;

        Put32(t + 36, 0xFEE00000);
        Put32(t + 40, 1);           // есть 8259

        uint8_t* p = t + 44;

        const uint8_t cpu[8] = { 0, 8, 0, 0, 1, 0, 0, 0 };

        std::memcpy(p, cpu, 8);
        p += 8;

        // остальные процессоры SMP: ACPI ID = APIC ID = номер, включены
        for (int i = 1; i < m.cpuCount; i++)
        {
            const uint8_t ap[8] = { 0, 8, (uint8_t)i, (uint8_t)i, 1, 0, 0, 0 };

            std::memcpy(p, ap, 8);
            p += 8;
        }

        // I/O APIC и переназначения его входов (настройка ioapic=0 — только 8259, как «I/O APIC» в VirtualBox)
        if (m.config.ioapic)
        {
            p[0] = 1; p[1] = 12; p[2] = 1; p[3] = 0;
            Put32(p + 4, PcIoApic::Base);
            Put32(p + 8, 0);
            p += 12;

            p[0] = 2; p[1] = 10; p[2] = 0; p[3] = 0;
            Put32(p + 4, 2);
            Put16(p + 8, 0);
            p += 10;

            p[0] = 2; p[1] = 10; p[2] = 0; p[3] = 9;
            Put32(p + 4, 9);
            Put16(p + 8, 0x000F);       // низкий уровень, по уровню
            p += 10;
        }

        p[0] = 4; p[1] = 6; p[2] = 0;          // NMI на LINT1 процессора 0 (0xFF «все» — из ACPI 3.0, Windows 2000 его не знает)
        Put16(p + 3, 0);
        p[5] = 1;
        p += 6;

        for (int i = 1; i < m.cpuCount; i++)
        {
            p[0] = 4; p[1] = 6; p[2] = (uint8_t)i;     // NMI на LINT1 процессора i
            Put16(p + 3, 0);
            p[5] = 1;
            p += 6;
        }

        madtLength = (uint32_t)(p - t);

        Header(t, "APIC", madtLength, 1);
        Checksum(t, madtLength, 9);
    }

    // HPET: блок таймеров FED00000h
    uint32_t hpet = (madt + madtLength + 15) & ~15u;

    if (m.config.hpetEnabled)
    {
        uint8_t* t = m.ram + hpet;

        Header(t, "HPET", 56, 1);
        Put32(t + 36, 0x8086A201);          // ID блока: производитель, 3 таймера, 64 бита, замена PIT
        t[40] = 0;                          // GAS: память
        t[41] = 64;
        Put64(t + 44, 0xFED00000);
        t[52] = 0;                          // номер HPET
        Put16(t + 53, 0x0080);              // минимальный тик
        t[55] = 0;
        Checksum(t, 56, 9);
    }

    uint32_t rsdt = (hpet + 56 + 15) & ~15u;

    {
        uint8_t* t = m.ram + rsdt;

        // без I/O APIC таблицы MADT нет: иначе установщик XP берёт HAL с APIC, а тот останавливается («requires an MPS system»)
        const bool withMadt = m.config.ioapic;
        uint32_t length = 36 + 4 * (1 + (withMadt ? 1 : 0) + (m.config.hpetEnabled ? 1 : 0));

        Header(t, "RSDT", length, 1);
        Put32(t + 36, fadt);

        if (withMadt)
        {
            Put32(t + 40, madt);
            if (m.config.hpetEnabled) Put32(t + 44, hpet);
        }
        else
        {
            if (m.config.hpetEnabled) Put32(t + 40, hpet);
        }

        Checksum(t, length, 9);
    }

    uint32_t xsdt = rsdt + 48;

    {
        uint8_t* t = m.ram + xsdt;

        const bool withMadt = m.config.ioapic;
        uint32_t length = 36 + 8 * (1 + (withMadt ? 1 : 0) + (m.config.hpetEnabled ? 1 : 0));

        Header(t, "XSDT", length, 1);
        Put64(t + 36, fadt);

        if (withMadt)
        {
            Put64(t + 44, madt);
            if (m.config.hpetEnabled) Put64(t + 52, hpet);
        }
        else
        {
            if (m.config.hpetEnabled) Put64(t + 44, hpet);
        }

        Checksum(t, length, 9);
    }

    // RSDP 2.0 в области BIOS E0000h
    uint8_t* r = m.ram + 0xE0000;

    std::memset(r, 0, 36);
    std::memcpy(r, "RSD PTR ", 8);
    std::memcpy(r + 9, "DMBX  ", 6);
    r[15] = 2;
    Put32(r + 16, rsdt);
    Put32(r + 20, 36);
    Put64(r + 24, xsdt);
    Checksum(r, 20, 8);
    Checksum(r, 36, 32);
}

// логическое назначение прерывания (Intel SDM 10.6.2.2): flat — пересечение 8-битных масок;
// cluster — старшие 4 бита — номер кластера (15 — всем), младшие — маска внутри кластера
bool PcLapic::MatchLogical(uint8_t dest) const
{
    const uint8_t mine = (uint8_t)(ldr >> 24);

    if (dest == 0xFF)
    {
        return true;
    }

    if (((dfr >> 28) & 0xF) == 0xF)
    {
        return (mine & dest) != 0;
    }

    const bool sameCluster = (dest >> 4) == 0xF || (dest >> 4) == (mine >> 4);

    return sameCluster && (mine & dest & 0x0F) != 0;
}
