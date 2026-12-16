#pragma once

#include <cstdint>
#include <vector>

class PcState;


// Шина PCI 0, механизм конфигурации №1 (порты CF8h адрес, CFCh..CFFh данные).
// Устройства как у машины i440FX (QEMU/86Box):
//   00.0  8086:1237  хост-мост 440FX
//   01.0  8086:7000  мост PCI-ISA PIIX3 (многофункциональное; PIIX4 7110 не принимает Windows 8/10)
//   01.1  8086:7111  IDE PIIX4 в режиме совместимости (порты 1F0h/170h, IRQ 14/15)
//   01.3  8086:7113  управление питанием PIIX4 (ACPI PM, база в регистре 40h)
//   02.0  1234:1111  VGA Bochs/QEMU (BAR0 — линейный кадр, порты DISPI 1CEh/1CFh)
//   03.0  8086:2922  SATA AHCI ICH9 (если включён режим AHCI), BAR5 — регистры
//   04.0  10EC:8029  сеть NE2000 / RTL8029 (если включена сеть), BAR0 — порты
class PcPci
{

public:


    // снимок состояния (PcSnapshot.cpp): сохранить или восстановить поля
    void Snapshot(PcState& s);
    PcPci();

    void Reset();

    bool Handles(uint16_t port) const { return enabled && port >= 0xCF8 && port <= 0xCFF; }

    uint32_t Read(uint16_t port, int bytes);

    void Write(uint16_t port, uint32_t value, int bytes);

    // прямой доступ к конфигурации (PCI BIOS INT 1Ah B1h); 0xFFFFFFFF — нет устройства
    uint32_t ReadConfig(int bus, int devfn, int reg, int bytes);

    void WriteConfig(int bus, int devfn, int reg, uint32_t value, int bytes);

    // поиск: номер устройства-функции (devfn) или -1
    int Find(uint16_t vendor, uint16_t device, int index) const;

    int FindClass(uint32_t classCode, int index) const;

    bool enabled = true;
    uint32_t address = 0;

    // какие устройства есть (задаёт машина до Reset)
    bool ahci = false;

    // видеокарта Cirrus GD5446 вместо Bochs VBE
    bool cirrus = false;

    // 3dfx Voodoo Graphics (121A:0001)
    bool voodoo = false;

    // virtio-gpu (1AF4:1050), слот 8
    bool virtioGpu = false;

    // своя видеокарта Dimobox GPU (D1B0:0001) в слоте 2 вместо Bochs VGA
    bool dimoboxGpu = false;
    bool vmsvga = false;
    bool vmsvgaIrq = false;
    bool vmsvgaVbox = false;
    bool network = false;

    // 0 — NE2000 (RTL8029), 1 — RTL8139
    int nicModel = 0;

    // вторая сетевая карта в слоте 9: -1 — нет, 1 — RTL8139, 2 — Intel PRO/1000
    int nic2Model = -1;

    // Intel HD Audio ICH6 в слоте 5
    bool hda = false;
    bool ac97 = false;

    // USB 2.0 EHCI в слоте 10
    bool usb = false;
    uint32_t vramBytes = 16 * 1024 * 1024;

    // базы из регистров BAR (после настройки ОС)
    uint32_t Bar(int devfn, int index) { return ReadConfig(0, devfn, 0x10 + index * 4, 4); }


private:

    struct Function
    {
        int devfn;
        uint8_t cfg[256];
        uint8_t writable[256];
    };

    std::vector<Function> functions;

    Function* At(int bus, int devfn);
};
