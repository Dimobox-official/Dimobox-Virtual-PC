#include "PcChipset.h"
#include "PcMachine.h"

#include <chrono>
#include <cstring>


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
// HPET
// ============================================================

void PcHpet::Reset()
{
    config = 0;
    status = 0;
    counterBase = 0;
    startUs = NowUs();

    for (int i = 0; i < 3; i++)
    {
        // 64-битный компаратор; таймер 0 умеет периодический режим; входы I/O APIC 20..23
        timers[i] = Timer();
        timers[i].config = (1ull << 5) | (i == 0 ? (1ull << 4) : 0) | (0x00F00000ull << 32);
        timers[i].comparator = ~0ull;
    }
}


uint64_t PcHpet::Counter() const
{
    if (!(config & 1))
    {
        return counterBase;
    }

    return counterBase + (uint64_t)((NowUs() - startUs) * 10.0);
}


uint64_t PcHpet::Get64(uint32_t offset)
{
    switch (offset)
    {
    case 0x000:
        // ревизия 1, 3 таймера, 64-битный счётчик, замена PIT/RTC, производитель 8086h, период
        return 0x01ull | (2ull << 8) | (1ull << 13) | (1ull << 15) | (0x8086ull << 16) | ((uint64_t)PeriodFs << 32);
    case 0x010: return config;
    case 0x020: return status;
    case 0x0F0: return Counter();
    default: break;
    }

    if (offset >= 0x100 && offset < 0x160)
    {
        const Timer& t = timers[(offset - 0x100) / 0x20];

        switch ((offset - 0x100) % 0x20)
        {
        case 0x00: return t.config;
        case 0x08: return t.comparator;
        default: return 0;
        }
    }

    return 0;
}


uint32_t PcHpet::Read(uint32_t offset)
{
    uint64_t v = Get64(offset & ~7u);

    return (offset & 4) ? (uint32_t)(v >> 32) : (uint32_t)v;
}


void PcHpet::Write(uint32_t offset, uint32_t value)
{
    uint32_t base = offset & ~7u;
    bool high = (offset & 4) != 0;

    uint64_t mask = high ? 0xFFFFFFFF00000000ull : 0x00000000FFFFFFFFull;
    uint64_t v = high ? ((uint64_t)value << 32) : value;

    Set64(base, v, mask);
}


void PcHpet::Set64(uint32_t offset, uint64_t value, uint64_t mask)
{
    switch (offset)
    {
    case 0x010:
    {
        uint64_t old = config;
        uint64_t next = (config & ~mask) | (value & mask & 3);

        if (!(old & 1) && (next & 1))
        {
            startUs = NowUs();     // счётчик пошёл
        }
        else if ((old & 1) && !(next & 1))
        {
            counterBase = Counter();
        }

        config = next;
        return;
    }

    case 0x020:
        status &= ~(value & mask);     // запись 1 сбрасывает
        return;

    case 0x0F0:
        if (!(config & 1))
        {
            counterBase = (counterBase & ~mask) | (value & mask);
        }
        return;

    default:
        break;
    }

    if (offset < 0x100 || offset >= 0x160)
    {
        return;
    }

    Timer& t = timers[(offset - 0x100) / 0x20];
    int index = (int)((offset - 0x100) / 0x20);

    switch ((offset - 0x100) % 0x20)
    {
    case 0x00:
    {
        // изменяемы: уровень (1), разрешение (2), периодический (3), установка значения (6), 32 бита (8), вход (9..13)
        uint64_t writable = 0x3F4Eull & mask;

        if (index != 0)
        {
            writable &= ~(1ull << 3);
        }

        t.config = (t.config & ~writable) | (value & writable);
        return;
    }

    case 0x08:
    {
        uint64_t v = (t.comparator & ~mask) | (value & mask);
        bool periodic = (t.config >> 3) & 1;

        if (!periodic || (t.config & (1ull << 6)))
        {
            t.comparator = v;
        }

        t.period = (t.period & ~mask) | (value & mask);
        t.config &= ~(1ull << 6);
        t.fired = false;
        return;
    }

    default:
        return;
    }
}


void PcHpet::Fire(int index)
{
    Timer& t = timers[index];

    if (!(t.config & (1ull << 2)))
    {
        return;
    }

    if (t.config & (1ull << 1))
    {
        status |= 1ull << index;    // уровневое: бит состояния до сброса ОС
    }

    if (Legacy() && index < 2)
    {
        m.RaiseIrq(index == 0 ? 0 : 8);
        return;
    }

    int gsi = (int)((t.config >> 9) & 0x1F);

    m.ioapic.RaiseGsi(gsi);
}


void PcHpet::Update()
{
    if (!(config & 1))
    {
        return;
    }

    uint64_t now = Counter();

    for (int i = 0; i < 3; i++)
    {
        Timer& t = timers[i];

        bool periodic = (t.config >> 3) & 1;
        bool narrow = (t.config >> 8) & 1;

        uint64_t comparator = narrow ? (t.comparator & 0xFFFFFFFF) : t.comparator;

        // 32-битный режим — сравнение с учётом переполнения: счётчик проходит 2^32 каждые 5 минут (14,3 МГц). Раньше младшая
        // половина становилась 0, а сравнитель оставался у самого верха: таймер молчал почти 5 минут — Windows «висла» через
        // несколько минут после старта (часы стоят, экран застыл). Широкий режим — обычное сравнение
        bool reached = narrow ? (int32_t)((uint32_t)now - (uint32_t)comparator) >= 0 : now >= comparator;
        uint64_t late = narrow ? (uint64_t)(uint32_t)((uint32_t)now - (uint32_t)comparator) : now - comparator;

        if (periodic && t.period)
        {
            if (reached)
            {
                Fire(i);

                // следующий период, без лавины пропущенных
                uint64_t periods = late / t.period + 1;

                t.comparator += periods * t.period;

                if (narrow)
                {
                    t.comparator &= 0xFFFFFFFF;
                }
            }
        }
        else if (!t.fired && reached && comparator != ~0ull)
        {
            t.fired = true;
            Fire(i);
        }
    }
}



// ============================================================
// fw_cfg
// ============================================================

namespace
{

    std::vector<uint8_t> Le(uint64_t v, int bytes)
    {
        std::vector<uint8_t> b((size_t)bytes);

        for (int i = 0; i < bytes; i++)
        {
            b[(size_t)i] = (uint8_t)(v >> (8 * i));
        }

        return b;
    }

}


void PcFwCfg::Reset(PcMachine& m)
{
    selector = 0;
    offset = 0;
    items.clear();
    files.clear();
    nextFile = 0x20;

    items[0x0000] = { 'Q', 'E', 'M', 'U' };          // подпись
    items[0x0001] = Le(1, 4);                        // интерфейс без DMA
    items[0x0003] = Le(m.ramSize, 8);                // ОЗУ ниже 4 ГБ
    items[0x0005] = Le(1, 2);                        // процессоров
    items[0x000F] = Le(1, 2);                        // максимум процессоров
    items[0x000E] = Le(0, 2);                        // меню загрузки выключено

    // карта памяти: обычная память (без области ACPI BIOS) и память выше 4 ГБ
    std::vector<uint8_t> e820;

    auto entry = [&](uint64_t base, uint64_t length, uint32_t type)
    {
        auto a = Le(base, 8), l = Le(length, 8), t = Le(type, 4);

        e820.insert(e820.end(), a.begin(), a.end());
        e820.insert(e820.end(), l.begin(), l.end());
        e820.insert(e820.end(), t.begin(), t.end());
    };

    entry(0, m.ramSize, 1);

    if (m.highSize)
    {
        entry(0x100000000ull, m.highSize, 1);
    }

    AddFile("etc/e820", e820);
    AddFile("etc/boot-fail-wait", Le(5, 4));
}


void PcFwCfg::AddFile(const std::string& name, const std::vector<uint8_t>& data)
{
    uint16_t key = nextFile++;

    items[key] = data;
    files.push_back({ name, key });

    BuildDirectory();
}


void PcFwCfg::BuildDirectory()
{
    // каталог файлов: число (BE32), затем записи: размер BE32, ключ BE16, 2 байта, имя 56 байт
    std::vector<uint8_t> dir(4, 0);

    uint32_t count = (uint32_t)files.size();

    dir[0] = (uint8_t)(count >> 24); dir[1] = (uint8_t)(count >> 16); dir[2] = (uint8_t)(count >> 8); dir[3] = (uint8_t)count;

    for (const auto& f : files)
    {
        uint8_t e[64] = {};
        uint32_t size = (uint32_t)items[f.second].size();

        e[0] = (uint8_t)(size >> 24); e[1] = (uint8_t)(size >> 16); e[2] = (uint8_t)(size >> 8); e[3] = (uint8_t)size;
        e[4] = (uint8_t)(f.second >> 8); e[5] = (uint8_t)f.second;
        std::memcpy(e + 8, f.first.c_str(), std::min<size_t>(55, f.first.size()));

        dir.insert(dir.end(), e, e + 64);
    }

    items[0x0019] = dir;
}


uint32_t PcFwCfg::Read(uint16_t port, int bytes)
{
    if (port != 0x511)
    {
        return 0;
    }

    uint32_t v = 0;

    auto it = items.find(selector);

    for (int i = 0; i < bytes; i++)
    {
        uint8_t b = 0;

        if (it != items.end() && offset < it->second.size())
        {
            b = it->second[offset];
        }

        offset++;
        v |= (uint32_t)b << (8 * i);
    }

    return v;
}


void PcFwCfg::Write(uint16_t port, uint32_t value, int bytes)
{
    (void)bytes;

    if (port == 0x510)
    {
        selector = (uint16_t)value;
        offset = 0;
    }
}
