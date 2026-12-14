#pragma once

#include <cstdint>

class PcState;


class PcMachine;
class PcDisk;


// Контроллер SATA AHCI 1.3 (как Intel ICH9, 8086:2922): один порт с жёстким диском.
// Регистры в памяти (ABAR из BAR5 PCI), список команд, FIS, таблица PRDT с DMA в память гостя.
// Команды: IDENTIFY, READ/WRITE DMA (EXT), READ/WRITE SECTORS (EXT), FLUSH, SET FEATURES,
// READ VERIFY, CHECK POWER MODE, IDLE, STANDBY, READ NATIVE MAX, DATA SET MANAGEMENT.
// Windows 7 и новее работают с ним штатным драйвером (msahci / storahci).
class PcAhci
{

public:


    // снимок состояния (PcSnapshot.cpp): сохранить или восстановить поля
    void Snapshot(PcState& s);
    explicit PcAhci(PcMachine& machine) : m(machine) {}

    void Reset();

    void Attach(PcDisk* disk) { this->disk = disk; }

    uint32_t Read(uint32_t offset);

    void Write(uint32_t offset, uint32_t value);

    // прерывание (INTA -> IRQ 11)
    static const int Irq = 11;

    // адрес по умолчанию (BIOS) для BAR5
    static const uint32_t DefaultBase = 0xFEB00000;


private:

    PcMachine& m;

    PcDisk* disk = nullptr;

    uint32_t ghc = 0x80000000;      // AE
    uint32_t is = 0;

    // порт 0
    uint32_t clb = 0, clbu = 0, fb = 0, fbu = 0;
    uint32_t pxIs = 0, pxIe = 0, pxCmd = 0;
    uint32_t tfd = 0x50;            // DRDY, DSC
    uint32_t sctl = 0, serr = 0, sact = 0, ci = 0;

    void ProcessCommands();

    void Execute(int slot);

    void Identify(uint8_t* data);

    void Complete(bool error, bool pio);

    void UpdateIrq();
};
