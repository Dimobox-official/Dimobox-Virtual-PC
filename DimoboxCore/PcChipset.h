#pragma once

#include <cstdint>
#include <map>
#include <string>
#include <vector>

class PcState;


class PcMachine;


// HPET — таймер высокой точности (FED00000h), 10 МГц, 3 компаратора, режим замены PIT/RTC.
// Windows Vista и новее используют его как основной источник времени, если он есть.
class PcHpet
{

public:


    // снимок состояния (PcSnapshot.cpp): сохранить или восстановить поля
    void Snapshot(PcState& s);
    explicit PcHpet(PcMachine& machine) : m(machine) {}

    void Reset();

    uint32_t Read(uint32_t offset);

    void Write(uint32_t offset, uint32_t value);

    void Update();

    // таймеры 0 и 1 заменяют IRQ 0 и IRQ 8 (PIT и RTC молчат)
    bool Legacy() const { return (config & 3) == 3; }

    // для отладки
    std::string Debug() const
    {
        char s[200];
        std::snprintf(s, sizeof(s), "cfg %llX cnt %llX t0 %llX/%llX t1 %llX/%llX st %llX", (unsigned long long)config, (unsigned long long)Counter(),
            (unsigned long long)timers[0].config, (unsigned long long)timers[0].comparator, (unsigned long long)timers[1].config,
            (unsigned long long)timers[1].comparator, (unsigned long long)status);
        return s;
    }

    static const uint32_t Base = 0xFED00000;

    // 10 МГц: период 100 нс = 100 000 000 фс
    static const uint32_t PeriodFs = 100000000;


private:

    PcMachine& m;

    uint64_t config = 0;
    uint64_t status = 0;
    uint64_t counterBase = 0;
    double startUs = 0;

    struct Timer
    {
        uint64_t config = 0;
        uint64_t comparator = 0;
        uint64_t period = 0;
        bool fired = false;
    };

    Timer timers[3];

    uint64_t Counter() const;

    uint64_t Get64(uint32_t offset);

    void Set64(uint32_t offset, uint64_t value, uint64_t mask);

    void Fire(int index);
};


// fw_cfg (порты 510h/511h, как у QEMU): через него UEFI (OVMF) узнаёт память, процессоры и карту E820.
class PcFwCfg
{

public:


    // снимок состояния (PcSnapshot.cpp): сохранить или восстановить поля
    void Snapshot(PcState& s);
    void Reset(PcMachine& m);

    bool Handles(uint16_t port) const { return port == 0x510 || port == 0x511; }

    uint32_t Read(uint16_t port, int bytes);

    void Write(uint16_t port, uint32_t value, int bytes);

    void AddFile(const std::string& name, const std::vector<uint8_t>& data);


private:

    uint16_t selector = 0;
    uint32_t offset = 0;

    std::map<uint16_t, std::vector<uint8_t>> items;

    uint16_t nextFile = 0x20;

    void BuildDirectory();

    std::vector<std::pair<std::string, uint16_t>> files;
};
