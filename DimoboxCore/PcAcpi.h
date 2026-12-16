#pragma once

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <string>

class PcState;


class PcMachine;


// ACPI и APIC — то, без чего не запускаются Windows Vista, 7, 8, 10:
//   PcAcpiPm  — регистры управления питанием (как у PIIX4): PM1 события/управление 600h..605h,
//               PM-таймер 3,579545 МГц 608h (32 бита), GPE0 620h, SMI_CMD B2h, SCI = IRQ 9,
//               кнопка питания (мягкое выключение), S5 — выключение машины, сброс через CF9h.
//   PcLapic   — локальный APIC процессора (FEE00000h): TPR, EOI, ISR/IRR, таймер, самоадресные IPI,
//               LINT0 в режиме ExtINT пропускает прерывания 8259.
//   PcIoApic  — I/O APIC (FEC00000h), 24 входа, IRQ 0 ISA -> GSI 2.
//   BuildAcpiTables — RSDP (E0000h), RSDT, XSDT, FADT 3.0, FACS, MADT, DSDT (AML) в конце ОЗУ.

class PcAcpiPm
{

public:


    // снимок состояния (PcSnapshot.cpp): сохранить или восстановить поля
    void Snapshot(PcState& s);
    explicit PcAcpiPm(PcMachine& machine) : m(machine) {}

    void Reset();

    // база (регистр 40h функции 01.3 PIIX4): PM1 base+0..5, таймер +8, GPE0 +20h
    uint16_t base = 0x600;

    bool Handles(uint16_t port) const
    {
        return (port >= base && port < base + 0x0C) || (port >= base + 0x20 && port < base + 0x24) || port == 0xB2 || port == 0xB3;
    }

    uint32_t Read(uint16_t port, int bytes);

    void Write(uint16_t port, uint32_t value, int bytes);

    // кнопка питания: ОС с ACPI выключается сама (из потока окна — через флаг)
    void PowerButton();

    std::atomic<bool> powerButtonRequest{ false };

    // опрос из цикла устройств
    void Update();

    bool SciEnabled() const { return (cnt & 1) != 0; }

    uint16_t sts = 0;
    uint16_t en = 0;
    uint16_t cnt = 0;
    uint16_t gpeSts = 0;
    uint16_t gpeEn = 0;

    // APM/SMI статус (порт B3h): прошивка ждёт 0 после команды в B2h
    uint8_t smiSts = 0;


private:

    PcMachine& m;

    uint8_t ReadByte(uint16_t port);

    void WriteByte(uint16_t port, uint8_t v);

    void CheckSci();
};


class PcLapic
{

public:


    // снимок состояния (PcSnapshot.cpp): сохранить или восстановить поля
    void Snapshot(PcState& s);
    explicit PcLapic(PcMachine& machine) : m(machine) {}

    // номер процессора (он же APIC ID)
    int index = 0;

    void Reset();

    // регистры по 32 бита, смещение от базы
    uint32_t Read(uint32_t offset);

    void Write(uint32_t offset, uint32_t value);

    // приход прерывания (от I/O APIC или IPI)
    void Accept(uint8_t vector, bool level);

    bool Pending() const { return pending; }

    // есть запрос в IRR (без учёта TPR) — VT-x: пора перечитать CR8 гостя
    bool Requested() const { return Highest(irr) >= 16; }

    // класс приоритета старшего запроса (вектор >> 4) — VT-x: выход, когда CR8 гостя опустится ниже
    int RequestedClass() const { return Highest(irr) >> 4; }

    // адрес TPR — JIT читает CR8 (IRQL Windows x64) прямо из него
    const uint32_t* TprPtr() const { return &tpr; }

    // флаг «прерывание доступно» — JIT после записи TPR вызывает TprChanged, только если флаг мог измениться
    const bool* PendingPtr() const { return &pending; }

    // TPR записан напрямую (JIT, MOV CR8): пересчитать pending, как Write(0x80)
    void TprChanged() { Recompute(); }

    int Acknowledge();

    // SMP: прерывание доступно с учётом TPR, приоритета ISR и включения; пересчитать (флаг pending — подсказка)
    bool Deliverable() { Recompute(); return pending; }

    // SMP: адресация процессора — логическое назначение (DFR flat/cluster и LDR), физическое (APIC ID)
    bool MatchLogical(uint8_t dest) const;

    // TPR для выбора процессора в режиме lowest priority
    uint32_t Tpr() const { return tpr; }

    // прерывания 8259 идут процессору (APIC выключен или LINT0 = ExtINT)
    bool PicRouted() const { return picRouted; }

    void Update();

    // MSR 1Bh: база FEE00000h, бит 8 — BSP, бит 11 — APIC включён
    uint64_t baseMsr = 0xFEE00900;

    uint32_t Base() const { return (uint32_t)(baseMsr & 0xFFFFF000u); }

    bool GloballyEnabled() const { return (baseMsr & 0x800) != 0; }

    void SetBaseMsr(uint64_t value);

    // для отладки: TPR, SVR, таймер, старшие запросы и обслуживаемые
    std::string Debug()
    {
        char t[200];
        std::snprintf(t, sizeof(t), "tpr %02X svr %03X lvtT %05X init %08X cur %08X div %X irr %d isr %d lint0 %05X armed %d pend %d msr %llX ldr %08X dfr %08X",
            tpr, svr, lvtTimer, initialCount, CurrentCount(), divideConfig, Highest(irr), Highest(isr), lint0, timerArmed ? 1 : 0,
            pending ? 1 : 0, (unsigned long long)baseMsr, ldr, dfr);
        return t;
    }

    uint32_t lint0 = 0x10000;
    uint32_t lint1 = 0x10000;


private:

    PcMachine& m;

    uint32_t irr[8] = {};
    uint32_t isr[8] = {};
    uint32_t tmr[8] = {};

    uint32_t tpr = 0;
    uint32_t svr = 0xFF;
    uint32_t ldr = 0;
    uint32_t dfr = 0xFFFFFFFF;
    uint32_t esr = 0;
    uint32_t icrLow = 0;
    uint32_t icrHigh = 0;
    uint32_t lvtTimer = 0x10000;
    uint32_t lvtThermal = 0x10000;
    uint32_t lvtPerf = 0x10000;
    uint32_t lvtError = 0x10000;
    uint32_t initialCount = 0;
    uint32_t divideConfig = 0;

    bool timerArmed = false;
    double timerStartUs = 0;

    bool pending = false;
    bool picRouted = true;

    static int Highest(const uint32_t* bits);

    void Recompute();

    uint32_t Divisor() const;

    uint32_t CurrentCount();
};


class PcIoApic
{

public:


    // снимок состояния (PcSnapshot.cpp): сохранить или восстановить поля
    void Snapshot(PcState& s);
    explicit PcIoApic(PcMachine& machine) : m(machine) {}

    void Reset();

    uint32_t Read(uint32_t offset);

    void Write(uint32_t offset, uint32_t value);

    // фронт IRQ ISA (0..15)
    void Raise(int irq);

    // фронт по номеру входа (HPET, PCI)
    void RaiseGsi(int gsi);

    // EOI уровневого прерывания: снять Remote IRR
    void Eoi(uint8_t vector);

    static const uint32_t Base = 0xFEC00000;

    uint64_t redir[24] = {};


private:

    PcMachine& m;

    uint32_t index = 0;
    uint8_t id = 1;
};


// таблицы ACPI в памяти машины; размер области у верха ОЗУ ниже 4 ГБ
void BuildAcpiTables(PcMachine& m);

const uint32_t AcpiAreaSize = 0x10000;
