#pragma once

#include <unordered_map>
#include <chrono>
#include <cstdint>
#include <memory>
#include <string>


class PcMachine;


// Аппаратная виртуализация (как в VMware / VirtualBox): код гостя выполняет сам процессор ПК (Intel VT-x / AMD-V)
// через Windows Hypervisor Platform. Эмулятор обслуживает только выходы: порты ввода-вывода, устройства в памяти
// (APIC, HPET, AHCI, HD Audio, окно VGA), вызовы BIOS (ловушка 0F FF xx -> #UD) и прерывания.
// ОЗУ и линейный буфер кадра отображаются в гостя напрямую.
// Нужен компонент Windows «Платформа низкоуровневой оболочки Windows» (Windows Hypervisor Platform);
// без него Available() — false, и машина работает через JIT как раньше.
class PcHyper
{

public:

    // есть ли гипервизор (why — почему нет)
    static bool Available(std::string* why = nullptr);

    // тесты эмулятора: не включать гипервизор (DIMOBOX_TEST_HV=1 — включать, для отладки этого режима)
    static inline bool forceOff = false;

    // index — номер процессора гостя (SMP); у процессоров 1.. bsp — гипервизор процессора 0 (его раздел)
    explicit PcHyper(PcMachine& machine, int index = 0, PcHyper* bsp = nullptr);

    ~PcHyper();

    // раздел, память, виртуальный процессор; false — не удалось (error — причина)
    bool Start(std::string& error);

    // состояние PcCpu -> виртуальный процессор (включение, сброс, снимок)
    void LoadState();

    // виртуальный процессор -> PcCpu (снимок, переход на JIT)
    void SaveState();

    // поработать до ~1 мс; false — процессор стоит (HLT) и ждёт прерывания
    bool Run();

    // ошибка во время работы: машина продолжает на JIT с того же места
    bool failed = false;
    std::string failure;

    // статистика выходов из гостя (для строки состояния)
    uint64_t exits = 0;

    // доставленные прерывания по векторам (отладка)
    uint32_t injected[256] = {};

    // выходы по портам и по адресам MMIO (страницы) — отладка
    uint32_t ports[65536] = {};
    uint64_t mmioExits = 0;
    uint64_t fastMmio = 0;      // из них разобрано быстрым путём (без эмулятора WHPX)
    uint64_t runNs = 0, outsideNs = 0;              // отладка: время в RunVirtualProcessor и между вызовами
    std::chrono::steady_clock::time_point lastRunEnd{};
    uint64_t outsideByReason[16] = {};              // отладка: время вне гостя после выхода данной причины
    uint32_t lastSlot = 0;
    std::unordered_map<uint16_t, uint64_t> portNs;  // отладка: время обработки обычных IN/OUT по портам
    uint64_t lastMmio = 0;

    // исключения гостя, пойманные выходом (кроме ловушек BIOS): число, последний RIP и байты
    uint64_t guestFaults = 0;
    uint64_t irqBlocked[4] = {};     // отладка: прерывание ждёт — IF=0, тень STI, уже вброшено, закрыто TPR/CR8
    uint64_t lastCr8 = 0;

    // отладка: память гостя по виртуальному адресу (текущий CR3); false — страница не отображена
    bool ReadVirtual(uint64_t gva, void* out, uint32_t bytes);

    // прервать выполнение гостя прямо сейчас (из другого потока): устройство хочет доставить прерывание без задержки
    void Kick();

    // отладка: процессор стоит на HLT (ждёт прерывания)
    bool Halted() const;
    std::unordered_map<uint64_t, uint32_t> ripSamples;     // отладка: где гость на выходах по таймеру (страница RIP -> раз)
    uint64_t windowExits = 0, prioArmed = 0;    // отладка: выходы окна прерывания, сколько раз ждали снижения CR8
    uint64_t lastExits[8] = {};                 // отладка: причины выходов
    uint64_t reasonCount[16] = {};              // отладка: число выходов по причинам (индекс — ExitReasonSlot)
    uint32_t trail[32] = {};                    // отладка: след (причина выхода << 16 | CR8 << 8 | класс запроса)
    uint32_t trailAt = 0;
    uint32_t lastExitReason = 0;
    uint64_t lastFaultRip = 0;
    uint8_t lastFaultBytes[3] = {};
    uint64_t excBitmap = ~(uint64_t)0;   // текущая маска выходов по исключениям (меняется по режиму гостя)


private:

    struct Impl;
    std::unique_ptr<Impl> d;
};
