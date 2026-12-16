#include <cstdlib>
#include "PcPci.h"
#include "PcVideoLimits.h"

#include <cstring>
#include <cstdio>


namespace
{

    void Put16(uint8_t* p, uint16_t v)
    {
        p[0] = (uint8_t)v;
        p[1] = (uint8_t)(v >> 8);
    }

}



PcPci::PcPci()
{
    Reset();
}


void PcPci::Reset()
{
    address = 0;
    functions.clear();
    if (!enabled) return;

    auto add = [&](int dev, int fn, uint16_t vendor, uint16_t device, uint8_t cls, uint8_t sub, uint8_t prog,
        uint8_t revision, uint8_t header)
    {
        Function f{};

        f.devfn = dev * 8 + fn;

        Put16(f.cfg + 0x00, vendor);
        Put16(f.cfg + 0x02, device);
        Put16(f.cfg + 0x04, 0x0007);        // команда: I/O, память, bus master
        Put16(f.cfg + 0x06, 0x0280);        // состояние: средняя скорость DEVSEL, быстрые циклы
        f.cfg[0x08] = revision;
        f.cfg[0x09] = prog;
        f.cfg[0x0A] = sub;
        f.cfg[0x0B] = cls;
        f.cfg[0x0E] = header;

        // изменяемы: команда, размер строки кэша, задержка, линия прерывания и регистры устройства
        f.writable[0x04] = 0x07;
        f.writable[0x0C] = 0xFF;
        f.writable[0x0D] = 0xFF;
        f.writable[0x3C] = 0xFF;

        for (int i = 0x40; i < 0x100; i++)
        {
            f.writable[i] = 0xFF;
        }

        functions.push_back(f);
    };

    add(0, 0, 0x8086, 0x1237, 0x06, 0x00, 0x00, 0x02, 0x00);
    // мост ISA — PIIX3 (как у QEMU): PIIX4 8086:7110 HAL Windows 8/10 считает неподдерживаемым
    // (HAL_INITIALIZATION_FAILED 0x111 при опросе шины PCI)
    add(1, 0, 0x8086, 0x7000, 0x06, 0x01, 0x00, 0x00, 0x80);
    add(1, 1, 0x8086, 0x7111, 0x01, 0x01, 0x80, 0x00, 0x00);

    // BAR: изменяемые биты задают размер; значение — адрес, выданный BIOS
    auto bar = [&](Function& f, int index, uint32_t value, uint32_t size)
    {
        uint32_t mask = ~(size - 1);

        Put16(f.cfg + 0x10 + index * 4, (uint16_t)value);
        Put16(f.cfg + 0x12 + index * 4, (uint16_t)(value >> 16));

        for (int b = 0; b < 4; b++)
        {
            f.writable[0x10 + index * 4 + b] = (uint8_t)(mask >> (8 * b));
        }

        f.writable[0x10 + index * 4] &= 0xF0;
    };

    // управление питанием: база ACPI PM 600h (регистр 40h), включено (80h)
    add(1, 3, 0x8086, 0x7113, 0x06, 0x80, 0x00, 0x03, 0x00);

    {
        Function& pm = functions.back();

        Put16(pm.cfg + 0x40, 0x0601);
        pm.cfg[0x80] = 0x01;
        pm.cfg[0x3C] = 9;
        pm.cfg[0x3D] = 1;
    }

    if (cirrus)
    {
        // Cirrus Logic GD5446: BAR0 — линейный кадр 32 МБ (E0000000h, prefetchable), BAR1 — регистры BitBLT 4 КБ
        add(2, 0, 0x1013, 0x00B8, 0x03, 0x00, 0x00, 0x00, 0x00);

        Function& f = functions.back();

        bar(f, 0, 0xE0000008, 0x2000000);
        bar(f, 1, 0xFEBA0000, 0x1000);
    }
    else if (vmsvga)
    {
        // VMware SVGA II: BAR0 — порты индекс/значение, BAR1 — кадр E0000000h, BAR2 — FIFO команд сразу за кадром
        // VBoxSVGA (VirtualBox, 80EE:BEEF): те же регистры, но BAR0 — кадр, BAR1 — порты (драйвер VBoxWddm для Win7+)
        add(2, 0, vmsvgaVbox ? 0x80EE : 0x15AD, vmsvgaVbox ? 0xBEEF : 0x0405, 0x03, 0x00, 0x00, 0x00, 0x00);

        uint32_t size = 1;

        while (size < vramBytes)
        {
            size <<= 1;
        }

        Function& f = functions.back();

        bar(f, vmsvgaVbox ? 1 : 0, 0xC601, 0x10);
        bar(f, vmsvgaVbox ? 0 : 1, PcFramebufferBase(size) | 8u, size);
        bar(f, 2, PcFramebufferBase(size) + size, 0x100000);
        Put16(f.cfg + 0x2C, vmsvgaVbox ? 0x80EE : 0x15AD);
        Put16(f.cfg + 0x2E, vmsvgaVbox ? 0x0040 : 0x0405);

        // прерывание нужно драйверам 3D (ожидание FENCE): INTA -> IRQ 11
        if (vmsvgaIrq)
        {
            f.cfg[0x3C] = 11;
            f.cfg[0x3D] = 1;
        }
    }
    else if (dimoboxGpu)
    {
        // Dimobox GPU: BAR0 — линейный кадр E0000000h (prefetchable), BAR1 — порты регистров C700h, IRQ 11
        add(2, 0, 0xD1B0, 0x0001, 0x03, 0x00, 0x00, 0x01, 0x00);

        uint32_t size = 1;

        while (size < vramBytes)
        {
            size <<= 1;
        }

        Function& f = functions.back();

        bar(f, 0, PcFramebufferBase(size) | 8u, size);
        bar(f, 1, 0xC701, 0x10);
        Put16(f.cfg + 0x2C, 0xD1B0);
        Put16(f.cfg + 0x2E, 0x0001);
        f.cfg[0x3C] = 11;
        f.cfg[0x3D] = 1;
    }
    else
    {
        // VGA Bochs: линейный кадр E0000000h
        add(2, 0, 0x1234, 0x1111, 0x03, 0x00, 0x00, 0x02, 0x00);

        uint32_t size = 1;

        while (size < vramBytes)
        {
            size <<= 1;
        }

        bar(functions.back(), 0, PcFramebufferBase(size) | 8u, size);
    }

    if (ahci)
    {
        add(3, 0, 0x8086, 0x2922, 0x01, 0x06, 0x01, 0x02, 0x00);

        Function& f = functions.back();

        bar(f, 5, 0xFEB00000, 0x1000);
        f.cfg[0x3C] = 11;
        f.cfg[0x3D] = 1;
    }

    if (network && nicModel == 2)
    {
        // Intel PRO/1000 MT Desktop (82540EM): регистры в памяти (BAR0, 128 КБ) и IOADDR/IODATA (BAR1)
        add(4, 0, 0x8086, 0x100E, 0x02, 0x00, 0x00, 0x03, 0x00);

        Function& f = functions.back();

        bar(f, 0, 0xFEBC0000, 0x20000);
        bar(f, 1, 0xC101, 0x40);
        Put16(f.cfg + 0x2C, 0x8086);
        Put16(f.cfg + 0x2E, 0x001E);
        f.cfg[0x3C] = 10;
        f.cfg[0x3D] = 1;
    }
    else if (network && nicModel == 1)
    {
        // Realtek RTL8139C: регистры в портах (BAR0, 256 байт) и в памяти (BAR1)
        add(4, 0, 0x10EC, 0x8139, 0x02, 0x00, 0x00, 0x10, 0x00);

        Function& f = functions.back();

        bar(f, 0, 0xC101, 0x100);
        bar(f, 1, 0xFEBF1000, 0x100);
        Put16(f.cfg + 0x2C, 0x10EC);
        Put16(f.cfg + 0x2E, 0x8139);
        f.cfg[0x3C] = 10;
        f.cfg[0x3D] = 1;
    }
    else if (network)
    {
        add(4, 0, 0x10EC, 0x8029, 0x02, 0x00, 0x00, 0x00, 0x00);

        Function& f = functions.back();

        bar(f, 0, 0x0301, 0x20);
        f.writable[0x10] = 0xE0;
        f.cfg[0x3C] = 10;
        f.cfg[0x3D] = 1;
    }

    // вторая сетевая карта (слот 9, IRQ 10 вместе с первой)
    if (network && nic2Model == 2)
    {
        add(9, 0, 0x8086, 0x100E, 0x02, 0x00, 0x00, 0x03, 0x00);

        Function& f = functions.back();

        bar(f, 0, 0xFEA00000, 0x20000);
        bar(f, 1, 0xC501, 0x40);
        Put16(f.cfg + 0x2C, 0x8086);
        Put16(f.cfg + 0x2E, 0x001E);
        f.cfg[0x3C] = 10;
        f.cfg[0x3D] = 1;
    }
    else if (network && nic2Model == 1)
    {
        add(9, 0, 0x10EC, 0x8139, 0x02, 0x00, 0x00, 0x10, 0x00);

        Function& f = functions.back();

        bar(f, 0, 0xC401, 0x100);
        bar(f, 1, 0xFEBF2000, 0x100);
        Put16(f.cfg + 0x2C, 0x10EC);
        Put16(f.cfg + 0x2E, 0x8139);
        f.cfg[0x3C] = 10;
        f.cfg[0x3D] = 1;
    }

    if (ac97)
    {
        // Intel ICH AC'97 (82801AA): микшер BAR0 (256 портов), шинный мастер BAR1 (64 порта); драйвер есть в Windows XP
        add(6, 0, 0x8086, 0x2415, 0x04, 0x01, 0x00, 0x01, 0x00);

        Function& f = functions.back();

        bar(f, 0, 0xC201, 0x100);
        bar(f, 1, 0xC301, 0x40);
        Put16(f.cfg + 0x2C, 0x8086);
        Put16(f.cfg + 0x2E, 0x0000);
        f.cfg[0x3C] = 11;
        f.cfg[0x3D] = 1;
    }

    if (usb)
    {
        // USB 2.0 EHCI (Intel ICH4 82801DB): регистры в памяти, 4 КБ; SBRN 20h — USB 2.0, FLADJ 20h
        add(10, 0, 0x8086, 0x24CD, 0x0C, 0x03, 0x20, 0x01, 0x00);

        Function& f = functions.back();

        bar(f, 0, 0xFEB40000, 0x1000);
        Put16(f.cfg + 0x2C, 0x8086);
        Put16(f.cfg + 0x2E, 0x24CD);
        f.cfg[0x3C] = 11;
        f.cfg[0x3D] = 1;
        f.cfg[0x60] = 0x20;
        f.cfg[0x61] = 0x20;
    }

    if (virtioGpu)
    {
        // virtio-gpu 1.0: дисплей, BAR0 — 16 КБ регистров; возможности virtio (тип 09h) указывают области BAR0
        add(8, 0, 0x1AF4, 0x1050, 0x03, 0x80, 0x00, 0x01, 0x00);

        Function& f = functions.back();

        bar(f, 0, 0xFE000000, 0x4000);
        Put16(f.cfg + 0x2C, 0x1AF4);
        Put16(f.cfg + 0x2E, 0x1100);
        f.cfg[0x3C] = 11;
        f.cfg[0x3D] = 1;
        f.cfg[0x06] |= 0x10;            // есть список возможностей
        f.cfg[0x34] = 0x40;

        // cfg_type: 1 общая, 2 уведомления, 3 ISR, 4 устройство; bar 0; смещение, длина
        auto cap = [&](int at, int next, int len, int type, uint32_t offset, uint32_t length)
        {
            f.cfg[at] = 0x09;
            f.cfg[at + 1] = (uint8_t)next;
            f.cfg[at + 2] = (uint8_t)len;
            f.cfg[at + 3] = (uint8_t)type;
            f.cfg[at + 4] = 0;
            Put16(f.cfg + at + 8, (uint16_t)offset);
            Put16(f.cfg + at + 10, (uint16_t)(offset >> 16));
            Put16(f.cfg + at + 12, (uint16_t)length);
            Put16(f.cfg + at + 14, (uint16_t)(length >> 16));
        };

        cap(0x40, 0x50, 16, 1, 0x0000, 0x40);
        cap(0x50, 0x64, 20, 2, 0x3000, 0x10);
        Put16(f.cfg + 0x60, 4);         // notify_off_multiplier
        cap(0x64, 0x74, 16, 3, 0x1000, 0x4);
        cap(0x74, 0x00, 16, 4, 0x2000, 0x10);
    }

    if (voodoo)
    {
        // 3dfx Voodoo Graphics (SST-1): мультимедиа-видео, BAR0 — 16 МБ памяти (регистры, кадр, текстуры);
        // регистр 40h (initEnable) драйвер пишет — делаем его изменяемым
        add(7, 0, 0x121A, 0x0001, 0x04, 0x00, 0x00, 0x02, 0x00);

        Function& f = functions.back();

        bar(f, 0, 0xF8000000, 0x1000000);

        for (int b = 0x40; b < 0x44; b++)
        {
            f.writable[b] = 0xFF;
        }
    }

    if (hda)
    {
        // Intel ICH6 High Definition Audio: регистры в памяти, 16 КБ
        add(5, 0, 0x8086, 0x2668, 0x04, 0x03, 0x00, 0x01, 0x00);

        Function& f = functions.back();

        bar(f, 0, 0xFEB80000, 0x4000);
        // Subsystem IDs: Intel (как у настоящего ICH6 на материнках), вместо QEMU 1AF4:1100
        Put16(f.cfg + 0x2C, 0x8086);
        Put16(f.cfg + 0x2E, 0x2668);
        f.cfg[0x3C] = 11;
        f.cfg[0x3D] = 1;

        // PCI Power Management Capability (offset 0x50) — нужен для драйвера HDA в XP (UAA)
        // Capabilities Pointer в 0x34
        f.cfg[0x34] = 0x50;

        // PM Capability structure at 0x50
        f.cfg[0x50] = 0x01;           // Capability ID: PCI Power Management
        f.cfg[0x51] = 0x00;           // Next Capability Pointer: none
        Put16(f.cfg + 0x52, 0x0002);  // PM Capabilities: v1.1, PME# from D0/D3hot/D3cold, no D1/D2
        Put16(f.cfg + 0x54, 0x0000);  // PM Control/Status: D0, PME disabled
        f.cfg[0x56] = 0x00;           // Bridge Support Extensions: none
        f.cfg[0x57] = 0x00;           // Data: not supported

        // Make capability registers readable (writable mask = 0 for read-only)
        for (int i = 0x50; i <= 0x57; i++)
        {
            f.writable[i] = 0x00;
        }
        // PMCSR (0x54-0x55) is writable for power state changes
        f.writable[0x54] = 0x03;      // PowerState bits (0-1)
        f.writable[0x55] = 0x00;      // PME_En, Data_Select, Data_Scale - handled specially
    }

    // IDE: совместимый режим, оба канала включены (регистры IDETIM 40h и 42h, бит 15)
    Function& ide = functions[2];

    Put16(ide.cfg + 0x40, 0x8000);
    Put16(ide.cfg + 0x42, 0x8000);

    // bus master DMA: BAR4 — 16 портов в C000h (канал 1 и 2 по 8), ввод-вывод и bus master включены
    bar(ide, 4, 0xC001, 16);
    Put16(ide.cfg + 0x04, 0x0005);

    // PIIX3: маршрутизация PIRQA..D на IRQ 11, 10, 11, 10 (регистры 60h..63h)
    Function& isa = functions[1];

    isa.cfg[0x60] = 0x0B;
    isa.cfg[0x61] = 0x0A;
    isa.cfg[0x62] = 0x0B;
    isa.cfg[0x63] = 0x0A;
}


PcPci::Function* PcPci::At(int bus, int devfn)
{
    if (!enabled || bus != 0)
    {
        return nullptr;
    }

    for (Function& f : functions)
    {
        if (f.devfn == devfn)
        {
            return &f;
        }
    }

    return nullptr;
}


uint32_t PcPci::ReadConfig(int bus, int devfn, int reg, int bytes)
{
    Function* f = At(bus, devfn);

    if (!f)
    {
        return bytes == 4 ? 0xFFFFFFFFu : (bytes == 2 ? 0xFFFFu : 0xFFu);
    }

    uint32_t v = 0;

    for (int i = 0; i < bytes; i++)
    {
        v |= (uint32_t)f->cfg[(reg + i) & 0xFF] << (8 * i);
    }

    return v;
}


void PcPci::WriteConfig(int bus, int devfn, int reg, uint32_t value, int bytes)
{
    Function* f = At(bus, devfn);

    if (!f)
    {
        return;
    }

    for (int i = 0; i < bytes; i++)
    {
        int r = (reg + i) & 0xFF;
        uint8_t mask = f->writable[r];

        f->cfg[r] = (uint8_t)((f->cfg[r] & ~mask) | ((uint8_t)(value >> (8 * i)) & mask));
    }
}


uint32_t PcPci::Read(uint16_t port, int bytes)
{
    if (!enabled) return bytes == 4 ? 0xFFFFFFFFu : bytes == 2 ? 0xFFFFu : 0xFFu;
    if (port == 0xCF8 && bytes == 4)
    {
        return address;
    }

    if (port < 0xCFC)
    {
        return 0xFFFFFFFFu >> (32 - 8 * bytes);
    }

    if (!(address & 0x80000000u))
    {
        return 0xFFFFFFFFu >> (32 - 8 * bytes);
    }

    int bus = (address >> 16) & 0xFF;
    int devfn = (address >> 8) & 0xFF;
    int reg = (int)(address & 0xFC) + (port - 0xCFC);

    uint32_t configValue = ReadConfig(bus, devfn, reg, bytes);

    // отладка: DIMOBOX_VOODOOLOG=1 — настройка PCI слота 7 (Voodoo) в stdout
    static const bool logVoodoo = []() { char* v = nullptr; size_t len = 0; _dupenv_s(&v, &len, "DIMOBOX_VOODOOLOG"); bool b = v != nullptr; std::free(v); return b; }();

    if (logVoodoo && bus == 0 && (devfn >> 3) == 7)
    {
        std::printf("vd PR %06X %08X\n", reg, configValue);
        std::fflush(stdout);
    }

    return configValue;
}


void PcPci::Write(uint16_t port, uint32_t value, int bytes)
{
    if (!enabled) return;
    if (port == 0xCF8 && bytes == 4)
    {
        address = value & 0x80FFFFFCu;
        return;
    }

    if (port < 0xCFC || !(address & 0x80000000u))
    {
        return;
    }

    int bus = (address >> 16) & 0xFF;
    int devfn = (address >> 8) & 0xFF;
    int reg = (int)(address & 0xFC) + (port - 0xCFC);

    WriteConfig(bus, devfn, reg, value, bytes);

    static const bool logVoodoo = []() { char* v = nullptr; size_t len = 0; _dupenv_s(&v, &len, "DIMOBOX_VOODOOLOG"); bool b = v != nullptr; std::free(v); return b; }();

    if (logVoodoo && bus == 0 && (devfn >> 3) == 7)
    {
        std::printf("vd PW %06X %08X\n", reg, value);
        std::fflush(stdout);
    }
}


int PcPci::Find(uint16_t vendor, uint16_t device, int index) const
{
    for (const Function& f : functions)
    {
        uint16_t v = (uint16_t)(f.cfg[0] | (f.cfg[1] << 8));
        uint16_t d = (uint16_t)(f.cfg[2] | (f.cfg[3] << 8));

        if (v == vendor && d == device && index-- == 0)
        {
            return f.devfn;
        }
    }

    return -1;
}


int PcPci::FindClass(uint32_t classCode, int index) const
{
    for (const Function& f : functions)
    {
        uint32_t c = (uint32_t)f.cfg[0x09] | ((uint32_t)f.cfg[0x0A] << 8) | ((uint32_t)f.cfg[0x0B] << 16);

        if (c == (classCode & 0xFFFFFF) && index-- == 0)
        {
            return f.devfn;
        }
    }

    return -1;
}
