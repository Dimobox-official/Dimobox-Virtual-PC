#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <algorithm>
#include <bit>
#include <fstream>
#include <filesystem>
#include "PcMachine.h"
#include "PcVideoLimits.h"
#include "PcState.h"
#include "PcShared.h"
#include "SoundDevice.h"

#include <chrono>
#include <cstdlib>
#include <cstring>
#include <thread>


static PcConfig SelectCpuBackend(PcConfig config)
{
    if (config.fastMode)
    {
        // JIT остаётся готовым и при переходе с WHPX во время работы.
        config.jit = PC_JIT_HOST != 0;
#if defined(_WIN32) && (defined(_M_X64) || defined(__x86_64__))
        config.hwAccel = true;
#endif
    }
    if (config.isaOnly)
    {
        config.sataMode = "ide";
        config.acpi = false; config.ioapic = false; config.hpetEnabled = false;
        config.cpus = 1; config.multiThread = false;
        config.usb = false; config.touch = false;
        config.hda = false; config.ac97 = false; config.voodoo = false;
        config.nic = "ne2000"; config.nic2.clear(); config.vga = "std";
    }
    return config;
}


PcMachine::PcMachine(const PcConfig& cfg)
    : config(SelectCpuBackend(cfg)),
    cpu(*this),
    kbc(*this),
    cmos(*this),
    ata(*this, 0x1F0, 0x3F6, 14),
    ata2(*this, 0x170, 0x376, 15),
    acpiPm(*this),
    lapic(*this),
    ioapic(*this),
    hpet(*this),
    ahci(*this),
    scsi(
        [this](uint32_t at, void* data, size_t n)
        {
            if (at > ramSize || n > ramSize - at || uint64_t(at) + n > 0x1000000) return false;
            if (at < 0x100000 && uint64_t(at) + n > 0xA0000) return false;
            MemRead(at, data, n); return true;
        },
        [this](uint32_t at, const void* data, size_t n)
        {
            if (at > ramSize || n > ramSize - at || uint64_t(at) + n > 0x1000000) return false;
            if (at < 0x100000 && uint64_t(at) + n > 0xA0000) return false;
            MemWrite(at, data, n); return true;
        }, [this]() { RaiseIrq(11); }),
    sb16(*this),
    net(*this),
    net2(*this),
    hda(*this),
    ac97(*this),
    usb(*this),
    bios(*this)
{
    uint64_t mb = std::clamp<uint64_t>(config.ramMb, 2, 16384);

    // 32-битный хост (Windows x86, Android x86): адресного пространства — 2..3 ГБ на всё, гостю не больше 1,5 ГБ
    if (sizeof(void*) == 4)
    {
        mb = std::min<uint64_t>(mb, 1536);
    }

    // до 3 ГБ — обычная память; выше 3 ГБ лежат видеопамять VESA (E0000000) и устройства,
    // поэтому остальное ставится выше 4 ГБ (как у настоящих ПК с PAE)
    uint64_t low = std::min<uint64_t>(mb, 3072);

    ramSize = (uint32_t)(low * 1024 * 1024);
    highSize = (mb - low) * 1024 * 1024;

    memory.reset(ReserveGuestMemory((size_t)TotalRam()));

    while (!memory && highSize > 0)
    {
        // адресного пространства хоста не хватило: меньше памяти выше 4 ГБ
        highSize /= 2;
        highSize &= ~0xFFFFFull;
        memory.reset(ReserveGuestMemory((size_t)TotalRam()));
    }

    if (!memory)
    {
        ramSize = 64u * 1024 * 1024;
        highSize = 0;
        memory.reset(ReserveGuestMemory(ramSize));
    }

    ram = memory.get();

    // процессоры: [0] — BSP. Второй (config.cpus = 2, переменная DIMOBOX_CPUS) — только с ACPI (MADT)
    {
        char* v = nullptr;
        size_t len = 0;
        _dupenv_s(&v, &len, "DIMOBOX_CPUS");

        if (v)
        {
            config.cpus = std::atoi(v);
            free(v);
        }
    }

    cpus[0] = &cpu;
    lapics[0] = &lapic;
    cpu.lapic = &lapic;

    if (config.multiThread && config.cpus >= 2 && config.acpi && config.ioapic)
    {
        cpuCount = (int)std::min<unsigned>(config.cpus, (unsigned)MaxCpus);
        config.cpus = cpuCount;

        for (int i = 1; i < cpuCount; i++)
        {
            aps[i] = std::make_unique<ApUnit>(*this);
            cpus[i] = &aps[i]->cpu;
            lapics[i] = &aps[i]->lapic;
            aps[i]->cpu.cpuIndex = i;
            aps[i]->cpu.lapic = &aps[i]->lapic;
            aps[i]->lapic.index = i;
        }

        // страницы JIT — смещения в ОЗУ хоста, как jitCode (PcCpu::JitRun)
        size_t pages = (size_t)(std::min<uint64_t>(TotalRam(), 0xFFFFF000ull) >> 12);

        for (int i = 0; i < cpuCount; i++)
        {
            cpus[i]->smp = true;
            cpus[i]->jitForeign.assign(pages, 0);
        }
    }
    else
    {
        config.cpus = 1;
    }

    // предел нагрузки процессора хоста из настроек ВМ (энергосбережение может понизить его и на ходу)
    speedLimit = config.cpuLimit < 25 ? 25 : (config.cpuLimit > 100 ? 100 : config.cpuLimit);

    uint32_t vramMb = std::clamp<uint32_t>(config.vramMb, 4,
        config.vga == "cirrus" ? 128u : PcMaxVramMb);
    lfb = PcFramebufferBase(vramMb << 20);

    // VMware SVGA II: за кадром — FIFO команд (BAR2) в том же буфере
    vmsvga.enabled = config.vga == "vmsvga" || config.vga == "vmsvga3d" || config.vga == "vboxsvga";
    vmsvga.vramSize = vramMb * 1024 * 1024;
    { char* v = nullptr; size_t len = 0; _dupenv_s(&v, &len, "DIMOBOX_SVGA3D"); vmsvga.with3d = (v && v[0] == '1') || config.vga == "vmsvga3d"; free(v); }
    vram.assign((size_t)vramMb * 1024 * 1024 + (vmsvga.enabled ? PcVmsvga::FifoSize : 0), 0);

    if (!config.floppy.empty())
    {
        floppy[0].Open(config.floppy, true);
    }

    if (!config.hdd.empty())
    {
        hdd[0].Open(config.hdd, false);
    }

    if (!config.cdrom.empty())
    {
        cdrom.Open(config.cdrom);

        // диск вставлен до включения: «смены носителя» нет
        cdrom.changed = false;
    }

    scsi.enabled = config.scsi;
    if (config.scsi) for (unsigned i = 0; i < 7; i++)
    {
        if (config.scsiImages[i].empty()) continue;
        auto& t = scsi.targets[i];
        if (config.scsiCd[i])
        {
            if (!scsiCds[i].Open(config.scsiImages[i])) continue;
            t.blocks = scsiCds[i].sectors; t.blockSize = 2048; t.cd = t.readOnly = true;
            t.read = [this, i](uint64_t lba, uint32_t n, uint8_t* b) { return scsiCds[i].Read(lba, n, b); };
        }
        else
        {
            if (!scsiDisks[i].Open(config.scsiImages[i], false)) continue;
            t.blocks = scsiDisks[i].sectors; t.readOnly = scsiDisks[i].readOnly;
            t.read = [this, i](uint64_t lba, uint32_t n, uint8_t* b) { return scsiDisks[i].Read(lba, n, b); };
            t.write = [this, i](uint64_t lba, uint32_t n, const uint8_t* b) { return scsiDisks[i].Write(lba, n, b); };
            t.flush = [this, i]() { scsiDisks[i].Flush(); };
        }
    }

    ata.Attach(0, hdd[0].IsOpen() ? &hdd[0] : nullptr);
    ata.Attach(1, nullptr);

    // режим AHCI: жёсткий диск на контроллере SATA, первичный канал IDE пуст
    pci.enabled = !config.isaOnly;
    pci.ahci = config.sataMode == "ahci";
    if (config.networkMode == "none") config.network = false;
    // The point-to-point and Ethernet clients use the same NAT lease.
    // Present only the selected transport. No TAP or listening ports in modem mode.
    if (config.modem)
    {
        modem = std::make_unique<PcModem>(*this);
        config.network = false;
        config.nic2.clear();
    }
    pci.network = config.network;
    net.nat.Configure(config.network ? config.networkMode : "none",config.dnsServer,config.hostForward,config.forwardBind,config.tapAdapter);
    net2.nat.Configure(config.network ? "user" : "none",config.dnsServer,"",config.forwardBind,"");
    net.cable = net.nat.Error().empty(); net2.cable = net2.nat.Error().empty();
    pci.nicModel = config.nic == "ne2000" ? 0 : config.nic == "e1000" ? 2 : 1;
    net.model = pci.nicModel;
    net.base = net.model >= 1 ? 0xC100 : 0x300;
    pci.nic2Model = config.nic2 == "e1000" ? 2 : config.nic2.empty() ? -1 : 1;
    net2.model = std::max(pci.nic2Model, 1);
    net2.base = net2.model == 2 ? 0xC500 : 0xC400;
    net2.nat.guestMac[5] = 0x57;
    pci.vramBytes = vmsvga.enabled ? vmsvga.vramSize : (uint32_t)vram.size();
    pci.vmsvga = vmsvga.enabled;
    pci.vmsvgaIrq = vmsvga.with3d;
    pci.vmsvgaVbox = config.vga == "vboxsvga";
    pci.cirrus = config.vga == "cirrus";
    cirrus.enabled = pci.cirrus;
    pci.voodoo = config.voodoo;
    pci.virtioGpu = config.vga == "virtio";
    pci.dimoboxGpu = config.vga == "dimobox";
    dgpu.enabled = pci.dimoboxGpu;
    dgpu.hostWidth = config.guiWidth >= 640 ? config.guiWidth : 0;
    dgpu.hostHeight = config.guiWidth >= 640 && config.guiHeight >= 400 ? config.guiHeight : 0;
    virtioGpu.enabled = pci.virtioGpu;
    virtioGpu.displayWidth = config.guiWidth >= 640 ? config.guiWidth : 1024;
    virtioGpu.displayHeight = config.guiHeight >= 400 ? config.guiHeight : virtioGpu.displayWidth * 3 / 4;
    voodoo.enabled = config.voodoo;
    sb16.enabled = config.sound;
    pci.hda = config.hda;
    pci.ac97 = config.ac97;
    ac97.enabled = config.ac97;
    hda.enabled = config.hda;
    // сенсорный экран и акселерометр — USB-устройство на том же контроллере EHCI
    pci.usb = config.usb || config.touch;
    usb.enabled = pci.usb;

    if (config.touch)
    {
        SetTouch(true);
    }

    if (pci.ahci)
    {
        ata.Attach(0, nullptr);
        ahci.Attach(hdd[0].IsOpen() ? &hdd[0] : nullptr);
    }
    // привод CD есть всегда (как в VirtualBox), даже без диска
    ata2.AttachCd(0, &cdrom);
    ata2.Attach(1, nullptr);

    // общая папка: второй жёсткий диск (BIOS — 81h, Windows — D:). Собирается в потоке
    // машины перед включением (AttachShared): большая папка копируется долго — в конструкторе (поток интерфейса
    // Android) это было «Приложение не отвечает»
}


void PcMachine::ConnectShared(bool preferPrimary)
{
    // Win98 отключает IDE-канал с ATAPI master и HDD slave (Code 10).
    // Оставляем CD на своём канале, если у системного HDD свободен slave.
    bool primary = preferPrimary && !pci.ahci && hdd[0].IsOpen() && !usbDisk.IsOpen();
    if (sharedReady && sharedOnPrimary != primary)
        (sharedOnPrimary ? ata : ata2).Attach(1, nullptr);
    (primary ? ata : ata2).Attach(1, &hdd[1]);
    sharedOnPrimary = primary;
    sharedReady = true;
}


void PcMachine::AttachShared()
{
    if (config.sharedFolder.empty() || sharedReady)
    {
        return;
    }

    std::string message;

    if (hdd[1].OpenVirtual(OpenSharedFolder(config.sharedFolder, config.sharedImage, message), config.sharedFolder))
    {
        ConnectShared(true);
    }
}


bool PcMachine::AttachUsbDisk(std::unique_ptr<PcImageFormat> disk, const std::string& name, bool writable)
{
    if (!usbDisk.OpenVirtual(std::move(disk), name))
    {
        return false;
    }

    // только чтение: гость может писать (Windows помечает тома), но записи живут в памяти до выключения
    usbDisk.volatileWrites = !writable;

    if (sharedOnPrimary) ConnectShared(false);

    // первичный канал: ведомый рядом с диском C:, а в режиме AHCI ведущий свободен
    ata.Attach(pci.ahci ? 0 : 1, &usbDisk);
    return true;
}


void PcMachine::QueueShared(const std::string& folder, std::unique_ptr<PcImageFormat> disk)
{
    std::lock_guard<std::mutex> lock(sharedQueueLock);

    sharedQueued = std::move(disk);
    sharedQueuedFolder = folder;
    sharedAttachPending = sharedQueued != nullptr;
}


void PcMachine::ChangeMedia(const std::string& floppyPath, const std::string& cdPath)
{
    std::lock_guard<std::mutex> lock(mediaMutex);

    pendingFloppy = floppyPath;
    pendingCd = cdPath;
    mediaPending = true;
}


void PcMachine::ApplyMedia()
{
    std::string newFloppy;
    std::string newCd;

    {
        std::lock_guard<std::mutex> lock(mediaMutex);

        if (!mediaPending)
        {
            return;
        }

        mediaPending = false;
        newFloppy = pendingFloppy;
        newCd = pendingCd;
    }

    if (newFloppy != floppy[0].path || !floppy[0].IsOpen())
    {
        floppy[0].Close();

        if (!newFloppy.empty())
        {
            floppy[0].Open(newFloppy, true);
        }

        floppy[0].path = newFloppy;
        floppy[0].changed = true;
        config.floppy = newFloppy;
    }

    if (newCd != cdrom.path || !cdrom.IsOpen())
    {
        cdrom.Close();

        if (!newCd.empty())
        {
            cdrom.Open(newCd);  // changed = true: гость увидит смену диска
        }

        config.cdrom = newCd;
    }
}


PcMachine::~PcMachine()
{
    StopAps();
    FlushDisks();

    // общая папка: изменения с диска D: — обратно на компьютер (все сразу), затем описание диска на следующий запуск
    if (sharedReady)
    {
        std::string message;

        SyncSharedDisk(hdd[1], message, true);
        hdd[1].Close();
    }
}



// ============================================================
// Память
// ============================================================

uint8_t* PcMachine::DirectVram(uint32_t page)
{
    if (virtioGpu.enabled && page - VirtioGpuBase() < PcVirtioGpu::Size)
    {
        return nullptr;
    }

    if (voodoo.enabled)
    {
        uint32_t base = pci.Bar(PcVoodoo::Devfn, 0) & ~0xFu;

        if (base && page - base < PcVoodoo::BarSize)
        {
            return nullptr;
        }
    }

    uint32_t off = page - lfb;

    if (cirrus.enabled)
    {
        return off < PcCirrus::BarSize ? cirrus.DirectPage(off) : nullptr;
    }

    return (size_t)off + 0x1000 <= vram.size() ? vram.data() + off : nullptr;
}


uint8_t PcMachine::ReadPhysSlow(uint32_t a)
{
    DevLock lock(*this);

    if (virtioGpu.enabled && a - VirtioGpuBase() < PcVirtioGpu::Size)
    {
        return (uint8_t)virtioGpu.Read(a - VirtioGpuBase(), 1);
    }

    if (voodoo.enabled && a >= ramSize)
    {
        uint32_t base = pci.Bar(PcVoodoo::Devfn, 0) & ~0xFu;

        if (base && a - base < PcVoodoo::BarSize)
        {
            return voodoo.Read8(a - base);
        }
    }

    if (cirrus.enabled)
    {
        if (a - lfb < PcCirrus::BarSize)
        {
            return cirrus.LinearRead(a - lfb);
        }

        if (a >= 0xA0000 && a < 0xB0000 && cirrus.Extended())
        {
            return cirrus.BankRead(a - 0xA0000);
        }

        if (a >= 0xB8000 && a < 0xB8100 && cirrus.MmioAtB8000())
        {
            return cirrus.MmioRead(a - 0xB8000);
        }

        if (a - PcCirrus::MmioBase < 0x1000)
        {
            return cirrus.MmioRead(a & 0xFF);
        }
    }

    // VESA: линейный буфер кадра
    if (a - lfb < vram.size())
    {
        return vram[a - lfb];
    }

    // VESA: окно 64 КБ (банк) в A0000
    if (a >= 0xA0000 && a < 0xB0000 && VbeWindow())
    {
        size_t off = (size_t)vga.vbe.bank * 65536 + (a - 0xA0000);

        return off < vram.size() ? vram[off] : 0xFF;
    }

    // 16-цветные режимы: окно A0000..AFFFF ведёт в плоскости VGA
    if (a >= 0xA0000 && a < 0xB0000 && vga.Planar())
    {
        return vga.ReadPlanar(a - 0xA0000);
    }

    if (a >= 0xA0000 && a < 0xB0000 && vga.FontAccess())
    {
        // плоскости 0/1 в текстовом режиме — это символы и атрибуты (у нас они лежат в B8000 через байт)
        uint32_t plane = vga.gc[4] & 3, off = a - 0xA0000;

        if (plane < 2 && off < 0x4000)
        {
            return ram[0xB8000 + off * 2 + plane];
        }

        return vga.planes[plane][off];
    }

    if (a < ramSize)
    {
        // A0000..FFFFF: видеопамять (текст, 13h) и ПЗУ лежат в том же массиве
        return ram[a];
    }

    // UEFI: образ прошивки под 4 ГБ
    if (!flash.empty() && a >= 0u - (uint32_t)flash.size())
    {
        return flash[a - (0u - (uint32_t)flash.size())];
    }

    // устройства (APIC, HPET, AHCI): побайтное чтение 32-битных регистров
    if (a >= ramSize)
    {
        uint32_t v;

        if (MmioRead32(a & ~3u, v))
        {
            return (uint8_t)(v >> (8 * (a & 3)));
        }
    }

    // копия ПЗУ BIOS под 4 ГБ (для 128 КБ — FFFE0000..FFFFFFFF)
    if (a >= 0u - romSize)
    {
        return ram[0x100000 - romSize + (a & (romSize - 1))];
    }

    return 0xFF;
}


void PcMachine::WritePhysSlow(uint32_t a, uint8_t v)
{
    DevLock lock(*this);

    if (virtioGpu.enabled && a - VirtioGpuBase() < PcVirtioGpu::Size)
    {
        virtioGpu.Write(a - VirtioGpuBase(), v, 1);
        return;
    }

    if (voodoo.enabled && a >= ramSize)
    {
        uint32_t base = pci.Bar(PcVoodoo::Devfn, 0) & ~0xFu;

        if (base && a - base < PcVoodoo::BarSize)
        {
            voodoo.Write8(a - base, v);
            return;
        }
    }

    if (cirrus.enabled)
    {
        if (a - lfb < PcCirrus::BarSize)
        {
            cirrus.LinearWrite(a - lfb, v);
            return;
        }

        if (a >= 0xA0000 && a < 0xB0000 && cirrus.Extended())
        {
            cirrus.BankWrite(a - 0xA0000, v);
            return;
        }

        if (a >= 0xB8000 && a < 0xB8100 && cirrus.MmioAtB8000())
        {
            cirrus.MmioWrite(a - 0xB8000, v);
            return;
        }

        if (a - PcCirrus::MmioBase < 0x1000)
        {
            cirrus.MmioWrite(a & 0xFF, v);
            return;
        }
    }

    // запись только в видеопамять; ПЗУ и пустые адреса её не принимают
    if (a - lfb < vram.size())
    {
        vram[a - lfb] = v;
        return;
    }

    if (a >= 0xA0000 && a < 0xB0000 && VbeWindow())
    {
        size_t off = (size_t)vga.vbe.bank * 65536 + (a - 0xA0000);

        if (off < vram.size())
        {
            vram[off] = v;
        }

        return;
    }

    if (a >= 0xA0000 && a < 0xB0000 && vga.Planar())
    {
        pcVgaPlanarWrites++;
        vga.WritePlanar(a - 0xA0000, v);
        return;
    }

    if (a >= 0xA0000 && a < 0xC0000)
    {
        pcVgaOtherWrites++;
    }

    // загрузка шрифта в текстовом режиме: байт идёт в плоскости по маске SEQ 2 (шрифт — в плоскость 2)
    if (a >= 0xA0000 && a < 0xB0000 && vga.FontAccess())
    {
        for (int i = 0; i < 4; i++)
        {
            if (vga.seq[2] & (1 << i))
            {
                vga.planes[i][a - 0xA0000] = v;

                // символы и атрибуты (сохранение/восстановление экрана окна DOS в Win9x идёт по плоскостям)
                if (i < 2 && a - 0xA0000 < 0x4000)
                {
                    ram[0xB8000 + (a - 0xA0000) * 2 + i] = v;
                }
            }
        }

        return;
    }

    if (a >= 0xA0000 && a < 0xC0000)
    {
        ram[a] = v;
        return;
    }

    // HD Audio: регистры по байтам (в них есть биты «запись 1 сбрасывает»)
    if (uint32_t base = HdaBase(); base && a - base < PcHda::Size)
    {
        hda.Write(a - base, v, 1);
        return;
    }

    // устройства: побайтная запись — чтение, замена байта, запись слова
    if (a >= ramSize && (flash.empty() || a < 0u - (uint32_t)flash.size()))
    {
        uint32_t old;

        if (MmioRead32(a & ~3u, old))
        {
            int shift = 8 * (a & 3);

            MmioWrite32(a & ~3u, (old & ~(0xFFu << shift)) | ((uint32_t)v << shift));
        }

        return;
    }

    // сторонний BIOS: теневая память C8000..FFFFF всегда открыта на запись
    if (externalBios && a >= 0xC8000 && a < 0x100000)
    {
        ram[a] = v;
    }
}


void PcMachine::SetA20(bool on)
{
    uint32_t mask = on ? 0xFFFFFFFF : 0xFFEFFFFF;

    if (mask != a20Mask)
    {
        if (pcTrace)
        {
            std::fprintf(pcTrace, "a20 %s at %04X:%08X\n", on ? "on" : "off", cpu.seg[PcCpu::CS].sel, cpu.eip);
        }

        a20Mask = mask;

        FlushTlbAll();
    }
}



// ============================================================
// Порты
// ============================================================

namespace
{
    // порты IDE и bus master — в журнал отладки (headless)
    bool AtaTracePort(uint16_t port, uint16_t bm)
    {
        return (port >= 0x1F0 && port <= 0x1F7) || port == 0x3F6 || (port >= 0x170 && port <= 0x177) || port == 0x376 ||
            (bm && port >= bm && port < bm + 16);
    }

    int ataTraced = 0;
}


std::string PcMachine::SerialLog()
{
    std::lock_guard<std::mutex> lock(serialLock);
    return std::string(serialText.begin(), serialText.end());
}

void PcMachine::ResetSerial()
{
    std::lock_guard<std::mutex> lock(serialLock);
    if (modem) modem->Reset();
    serial = {};
    serialText.clear();
}

void PcMachine::SnapshotSerial(PcState& state)
{
    std::lock_guard<std::mutex> lock(serialLock);
    state.Pod(serial);
    if (!state.saving) { serialText.clear(); if (modem) modem->Reset(); }
}

uint8_t PcMachine::SerialInterrupt() const
{
    if ((serial.ier & 1) && serial.rxReady) return 4;
    if ((serial.ier & 2) && serial.txPending) return 2;
    return 1;
}

uint8_t PcMachine::SerialRead(unsigned reg)
{
    std::lock_guard<std::mutex> lock(serialLock);
    switch (reg)
    {
    case 0:
        if (serial.lcr & 0x80) return serial.dll;
        serial.rxReady = 0;
        return serial.rx;
    case 1: return (serial.lcr & 0x80) ? serial.dlm : serial.ier;
    case 2:
    {
        const uint8_t irq = SerialInterrupt();
        if (irq == 2) serial.txPending = 0;
        return irq;
    }
    case 3: return serial.lcr;
    case 4: return serial.mcr;
    case 5: return (uint8_t)(0x60 | serial.rxReady);
    case 6:
        if (!(serial.mcr & 0x10)) return 0xB0;
        return (uint8_t)(((serial.mcr & 1) << 5) | ((serial.mcr & 2) << 3) | ((serial.mcr & 4) << 4) | ((serial.mcr & 8) << 4));
    case 7: return serial.scratch;
    default: return 0xFF;
    }
}

void PcMachine::SerialWrite(unsigned reg, uint8_t value)
{
    bool raise = false;
    {
        std::lock_guard<std::mutex> lock(serialLock);
        switch (reg)
        {
        case 0:
            if (serial.lcr & 0x80)
            {
                serial.dll = value;
                break;
            }
            if (serial.mcr & 0x10)
            {
                serial.rx = value;
                serial.rxReady = 1;
            }
            else
            {
                const bool printable = value == '\n' || value == '\r' || value == '\t' || (value >= 32 && value < 127);
                if (serialText.size() == 16 * 1024) serialText.pop_front();
                serialText.push_back(printable ? (char)value : '?');
            }
            serial.txPending = 1;
            raise = true;
            break;
        case 1:
            if (serial.lcr & 0x80)
            {
                serial.dlm = value;
                break;
            }
            if (!(serial.ier & 2) && (value & 2)) serial.txPending = 1;
            serial.ier = value & 0x0F;
            raise = true;
            break;
        case 2:
            if (value & 2) serial.rxReady = 0;
            break;
        case 3: serial.lcr = value; break;
        case 4: serial.mcr = value & 0x1F; raise = true; break;
        case 7: serial.scratch = value; break;
        default: break;
        }
        raise = raise && (serial.mcr & 8) && SerialInterrupt() != 1;
    }
    if (raise) RaiseIrq(4);
}


uint32_t PcMachine::IoRead(uint16_t port, int bytes)
{
    DevLock lock(*this);

    if (scsi.Handles(port)) return scsi.Read(port);
    ioCount[port]++;
    if (modem && bytes == 1 && port >= 0x2F8 && port <= 0x2FF) return modem->Read(port - 0x2F8);
    if (bytes == 1 && port >= 0x3F8 && port <= 0x3FF) return SerialRead(port - 0x3F8);


    static bool inTrace = false;

    if (pcTrace && !inTrace && ataTraced < 200000 && AtaTracePort(port, bmBase) && port != 0x1F0 && port != 0x170)
    {
        inTrace = true;
        uint32_t v = IoRead(port, bytes);
        inTrace = false;

        ataTraced++;
        std::fprintf(pcTrace, "ata in %03X=%0*X\n", port, bytes * 2, v);
        return v;
    }

    // конфигурация PCI: 32-битные обращения к CF8h не делятся на байты
    if (pci.Handles(port))
    {
        return pci.Read(port, bytes);
    }

    // управление питанием ACPI: 16- и 32-битные регистры
    if (acpiPm.Handles(port))
    {
        return acpiPm.Read(port, bytes);
    }

    if (port == 0x1CE || port == 0x1CF || port == 0x1D0)
    {
        return port == 0x1CE ? dispiIndex : DispiRead();
    }

    if (vmsvga.Handles(port))
    {
        return vmsvga.Read(port, bytes);
    }

    if (dgpu.Handles(port))
    {
        return dgpu.Read(port, bytes);
    }

    if (fwcfg.Handles(port))
    {
        return fwcfg.Read(port, bytes);
    }

    if (config.network && net.Handles(port))
    {
        return net.Read(port, bytes);
    }

    if (config.network && pci.nic2Model > 0 && net2.Handles(port))
    {
        return net2.Read(port, bytes);
    }

    if (config.sound && sb16.Handles(port) && bytes == 1)
    {
        return sb16.Read(port);
    }

    if (config.ac97 && ac97.mixerBase && port >= ac97.mixerBase && port < ac97.mixerBase + 0x100)
    {
        return ac97.MixerRead(port - ac97.mixerBase, bytes);
    }

    if (config.ac97 && ac97.busBase && port >= ac97.busBase && port < ac97.busBase + 0x40)
    {
        return ac97.BusRead(port - ac97.busBase, bytes);
    }

    // bus master IDE: первые 8 портов — первичный канал, следующие — вторичный
    if (bmBase && port >= bmBase && port < bmBase + 16)
    {
        int reg = port - bmBase;

        return reg < 8 ? ata.BmRead(reg, bytes) : ata2.BmRead(reg - 8, bytes);
    }

    // данные IDE бывают 16- и 32-битными
    if (ata.IsDataPort(port))
    {
        return ata.Read(port, bytes);
    }

    if (ata2.IsDataPort(port))
    {
        return ata2.Read(port, bytes);
    }

    if (bytes == 2)
    {
        return IoRead(port, 1) | (IoRead((uint16_t)(port + 1), 1) << 8);
    }

    if (bytes == 4)
    {
        return IoRead(port, 2) | (IoRead((uint16_t)(port + 2), 2) << 16);
    }

    switch (port)
    {
    case 0x20: case 0x21: case 0xA0: case 0xA1:
        return pic.Read(port);

    case 0x40: case 0x41: case 0x42: case 0x43:
        return pit.Read(port);

    case 0x60:
        return kbc.ReadData();

    case 0x64:
        return kbc.ReadStatus();

    case 0x61:
    {
        // бит 4 — обновление памяти (меняется ~каждые 15 мкс), бит 5 — выход канала 2
        uint64_t t = (uint64_t)std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();

        uint8_t value = (uint8_t)(port61 & 0x0F);

        if ((t / 15) & 1)
        {
            value |= 0x10;
        }

        if (pit.Out2())
        {
            value |= 0x20;
        }

        return value;
    }

    case 0x70: case 0x71:
        return cmos.Read(port);

    case 0x80:
        return postCode;

    case 0x92:
        return (uint32_t)(port92 & ~0x02u) | (A20() ? 0x02u : 0u);

    default:
        break;
    }

    if (ata.Handles(port))
    {
        return ata.Read(port, 1);
    }

    if (ata2.Handles(port))
    {
        return ata2.Read(port, 1);
    }

    if (port >= 0x3B0 && port <= 0x3DF)
    {
        if (cirrus.enabled)
        {
            uint8_t cv;

            if (cirrus.IoRead((uint16_t)port, cv))
            {
                return cv;
            }
        }

        uint8_t v = vga.Read(port);

        if (pcTrace && (port == 0x3CF || port == 0x3CE) && vga.Planar())
        {
            static int gcInTraced = 0;

            if (gcInTraced++ < 100000)
            {
                std::fprintf(pcTrace, "gc in %03X=%02X (index %02X) at %04X:%08X\n", port, v, vga.Read(0x3CE), cpu.seg[PcCpu::CS].sel,
                    cpu.eip);
            }
        }

        return v;
    }

    if (port < 0x20 || (port >= 0x81 && port <= 0x8F) || (port >= 0xC0 && port <= 0xDF))
    {
        return DmaRead(port);
    }

    // нет устройства
    return 0xFF;
}


void PcMachine::IoWrite(uint16_t port, uint32_t value, int bytes)
{
    DevLock lock(*this);
    if (scsi.Handles(port)) { scsi.Write(port, uint8_t(value)); return; }

    ioCount[port]++;
    if (modem && bytes == 1 && port >= 0x2F8 && port <= 0x2FF)
    {
        modem->Write(port - 0x2F8, (uint8_t)value);
        return;
    }
    if (bytes == 1 && port >= 0x3F8 && port <= 0x3FF)
    {
        SerialWrite(port - 0x3F8, (uint8_t)value);
        return;
    }


    if (pcTrace && ataTraced < 200000 && AtaTracePort(port, bmBase) && port != 0x1F0 && port != 0x170)
    {
        ataTraced++;
        std::fprintf(pcTrace, "ata out %03X,%0*X\n", port, bytes * 2, value);
    }

    if (pcTrace && (port == 0x60 || port == 0x64 || (port >= 0x3C0 && port <= 0x3C9)))
    {
        static int traced = 0;

        if (traced++ < 20000)
        {
            std::fprintf(pcTrace, "out %03X,%0*X\n", port, bytes * 2, value);
        }
    }

    // отладка: регистры графического контроллера в графическом режиме — с адресом кода
    if (pcTrace && (port == 0x3CE || port == 0x3CF) && vga.Planar())
    {
        static int gcTraced = 0;

        if (gcTraced++ < 100000)
        {
            std::fprintf(pcTrace, "gc out %03X,%0*X at %04X:%08X%s\n", port, bytes * 2, value, cpu.seg[PcCpu::CS].sel, cpu.eip,
                cpu.V86() ? " v86" : "");
        }
    }

    // CF9h: регистр сброса (ACPI RESET_REG)
    if (port == 0xCF9 && bytes == 1)
    {
        if (value & 0x04)
        {
            RequestReset();
        }

        return;
    }

    if (pci.Handles(port))
    {
        pci.Write(port, value, bytes);
        SyncPci();
        return;
    }

    if (acpiPm.Handles(port))
    {
        acpiPm.Write(port, value, bytes);
        return;
    }

    if (port == 0x1CE)
    {
        dispiIndex = (uint16_t)value;
        return;
    }

    if (port == 0x1CF || port == 0x1D0)
    {
        DispiWrite((uint16_t)value);
        return;
    }

    if (vmsvga.Handles(port))
    {
        vmsvga.Write(port, value, bytes);
        return;
    }

    if (dgpu.Handles(port))
    {
        dgpu.Write(port, value, bytes);
        return;
    }

    if (fwcfg.Handles(port))
    {
        fwcfg.Write(port, value, bytes);
        return;
    }

    if (config.network && net.Handles(port))
    {
        net.Write(port, value, bytes);
        return;
    }

    if (config.network && pci.nic2Model > 0 && net2.Handles(port))
    {
        net2.Write(port, value, bytes);
        return;
    }

    if (config.ac97 && ac97.mixerBase && port >= ac97.mixerBase && port < ac97.mixerBase + 0x100)
    {
        ac97.MixerWrite(port - ac97.mixerBase, value, bytes);
        return;
    }

    if (config.ac97 && ac97.busBase && port >= ac97.busBase && port < ac97.busBase + 0x40)
    {
        ac97.BusWrite(port - ac97.busBase, value, bytes);
        return;
    }

    if (config.sound && sb16.Handles(port))
    {
        for (int i = 0; i < bytes; i++)
        {
            sb16.Write((uint16_t)(port + i), (uint8_t)(value >> (8 * i)));
        }

        return;
    }

    if (ata.IsDataPort(port))
    {
        ata.Write(port, value, bytes);
        return;
    }

    if (ata2.IsDataPort(port))
    {
        ata2.Write(port, value, bytes);
        return;
    }

    if (bmBase && port >= bmBase && port < bmBase + 16)
    {
        int reg = port - bmBase;

        if (reg < 8)
        {
            ata.BmWrite(reg, value, bytes);
        }
        else
        {
            ata2.BmWrite(reg - 8, value, bytes);
        }

        return;
    }

    if (bytes == 2)
    {
        IoWrite(port, value & 0xFF, 1);
        IoWrite((uint16_t)(port + 1), (value >> 8) & 0xFF, 1);
        return;
    }

    if (bytes == 4)
    {
        IoWrite(port, value & 0xFFFF, 2);
        IoWrite((uint16_t)(port + 2), value >> 16, 2);
        return;
    }

    uint8_t v = (uint8_t)value;

    switch (port)
    {
    case 0x20: case 0x21: case 0xA0: case 0xA1:
        pic.Write(port, v);
        return;

    case 0x40: case 0x41: case 0x42: case 0x43:
        pit.Write(port, v);
        UpdateSpeaker();
        return;

    case 0x60:
        kbc.WriteData(v);
        return;

    case 0x64:
        kbc.WriteCommand(v);
        return;

    case 0x61:
        port61 = v;
        pit.SetGate2((v & 1) != 0);
        UpdateSpeaker();
        return;

    case 0x70: case 0x71:
        cmos.Write(port, v);
        return;

    case 0x80:
        postCode = v;
        return;

    case 0x92:
        port92 = v;
        SetA20((v & 0x02) != 0);

        if (v & 0x01)
        {
            RequestReset();
        }
        return;

    default:
        break;
    }

    if (ata.Handles(port))
    {
        ata.Write(port, v, 1);
        return;
    }

    if (ata2.Handles(port))
    {
        ata2.Write(port, v, 1);
        return;
    }

    if (port >= 0x3B0 && port <= 0x3DF)
    {
        if (cirrus.enabled && cirrus.IoWrite((uint16_t)port, v))
        {
            return;
        }

        vga.Write(port, v);
        return;
    }

    if (port < 0x20 || (port >= 0x81 && port <= 0x8F) || (port >= 0xC0 && port <= 0xDF))
    {
        DmaWrite(port, v);
    }
}


void PcMachine::UpdateSpeaker()
{
    if (!speaker)
    {
        return;
    }

    bool on = (port61 & 0x03) == 0x03 && pit.Mode(2) == 3;

    if (on)
    {
        uint32_t frequency = (uint32_t)(PcPit::Frequency / pit.Reload(2));

        if (frequency < 20 || frequency > 20000)
        {
            on = false;
        }
        else
        {
            speaker->Write(SoundDevice::PortFrequency, frequency);
        }
    }

    speaker->Write(SoundDevice::PortControl, on ? 1 : 0);
}



// ============================================================
// Работа машины
// ============================================================

void PcMachine::PowerOn()
{
    resetRequested = false;

    // первый мегабайт очищается; остальная память после сброса сохраняется, как на настоящем ПК
    std::memset(ram, 0, 0x100000);

    a20Mask = 0xFFFFFFFF;
    port61 = 0;
    port92 = 0x02;

    cpu.Reset();
    cpu.jitEnabled = config.jit;
    bootHleArmed = config.bootHle && cpuCount == 1;
    bootHleStart = cpu.instructions;
    bootHleStats = {};
#if defined(__ANDROID__)
    showBootHle.store(BootHleActive(), std::memory_order_relaxed);
#endif
    pic.Reset();
    pit.Reset();
    kbc.Reset();
    cmos.Reset();
    vga.Reset();
    cirrus.Reset();

    if (voodoo.enabled)
    {
        voodoo.Reset();
    }

    virtioGpu.Reset();
    vmsvga.Reset();
    dgpu.Reset();

    ata.Reset();
    ata2.Reset();
    pci.Reset();
    acpiPm.Reset();
    lapic.Reset();

    // второй процессор: ждёт SIPI от BSP (Windows шлёт INIT-SIPI-SIPI сама), TSC общий
    // остальные процессоры снова ждут SIPI: барьеры памяти не нужны, пока их не запустят
    cpu.smpLive = false;

    for (int i = 1; i < cpuCount; i++)
    {
        ApUnit* ap = aps[i].get();

        ap->cpu.Reset();
        ap->cpu.jitEnabled = config.jit;
        ap->cpu.waitSipi = true;
        ap->cpu.tscOffset = cpu.tscOffset;
        ap->lapic.Reset();
        ap->lapic.baseMsr = 0xFEE00800;     // без бита BSP
        ap->cpu.smpLive = false;

        for (int i = 0; i < cpuCount; i++)
        {
            std::fill(cpus[i]->jitForeign.begin(), cpus[i]->jitForeign.end(), (uint8_t)0);
        }
    }

    ioapic.Reset();
    hpet.Reset();
    ahci.Reset();
    scsi.Reset();
    sb16.Reset();
    net.Reset();
    net2.Reset();
    hda.Reset();
    usb.Reset();
    ResetSerial();
    ac97.Reset();
    fwcfg.Reset(*this);
    SyncPci();
    dmaMasked = 0xFF;
    flash.clear();
    std::memset(dispi, 0, sizeof(dispi));    powerOffRequested = false;

    bootFloppy.Close();

    // как после POST: IRQ0, IRQ1, каскад и IRQ14 разрешены
    pic.Write(0x20, 0x11);
    pic.Write(0x21, 0x08);
    pic.Write(0x21, 0x04);
    pic.Write(0x21, 0x01);
    pic.Write(0xA0, 0x11);
    pic.Write(0xA1, 0x70);
    pic.Write(0xA1, 0x02);
    pic.Write(0xA1, 0x01);
    pic.Write(0x21, 0xF8);
    pic.Write(0xA1, 0x2F);      // IRQ12 (мышь), IRQ14, IRQ15 (диски)

    if (speaker)
    {
        speaker->Write(SoundDevice::PortControl, 0);
    }

    // сторонний BIOS (как в 86Box): сам делает POST с вектора сброса F000:FFF0
    externalBios = false;
    romSize = 0x10000;

    if (config.firmware == "uefi")
    {
        if (LoadUefi())
        {
            status = "UEFI firmware";
            return;
        }

        status = "UEFI image not loaded, using Dimobox BIOS";
    }

    if (!config.biosRom.empty() && config.firmware != "bios" && config.firmware != "uefi")
    {
        if (LoadExternalBios())
        {
            status = "External BIOS";
            return;
        }

        status = "External BIOS not loaded, using Dimobox BIOS";
    }

    bios.Post();

    // логотип с выбором (Del — Setup, F1 — Dimobox Core), затем загрузка
    // В быстром режиме сохраняем выбор загрузочного диска, пропускаем только паузу POST.
    if (!config.fastMode && config.postDelayMs > 0)
    {
        bios.StartApplet(PcBios::Applet::Logo);
    }
    else if (!bios.Boot())
    {
        bios.EnterIdle();
    }

    // аппаратная виртуализация (Windows Hypervisor Platform): процессор гостя — настоящий процессор ПК.
    // Только BIOS (не UEFI). Не вышло — работает JIT, причина — в строке состояния.
    if (config.hwAccel && config.tscEnabled && !PcHyper::forceOff && config.firmware != "uefi" && !hv && hyperStatus.empty())
    {
        auto h = std::make_unique<PcHyper>(*this);

        if (h->Start(hyperStatus))
        {
            // SMP: остальные процессоры — виртуальные процессоры того же раздела
            bool all = true;

            for (int i = 1; i < cpuCount && all; i++)
            {
                apHv[i] = std::make_unique<PcHyper>(*this, i, h.get());
                all = apHv[i]->Start(hyperStatus);
            }

            if (all)
            {
                hv = std::move(h);
                hyperStatus = "VT-x";
                hvOn = true;
            }
            else
            {
                hyperStatus = "VT-x off: CPU " + hyperStatus;

                for (int i = 1; i < cpuCount; i++)
                {
                    apHv[i].reset();
                }
            }
        }
    }
    else if (hv)
    {
        HvLoadAll();
    }
}


void PcMachine::UpdateDevices()
{
    DevLock lock(*this);

    // таймер 8254; в режиме замены его роль играет HPET
    if (pit.Update() && (!config.hpetEnabled || !hpet.Legacy()))
    {
        RaiseIrq(0);
    }

    if (config.hpetEnabled) hpet.Update();

    // Dimobox GPU: окно хоста сменило размер — прерывание драйверу
    if (dgpu.enabled)
    {
        dgpu.Update();
    }

    // VMware SVGA: команды, которые драйвер оставил в FIFO без SYNC
    if (vmsvga.enabled)
    {
        vmsvga.ProcessFifo();
    }

    scsi.Update();

    if (config.sound)
    {
        sb16.Update();
    }

    if (modem) modem->Update();
    if (config.network)
    {
        net.Update();

        if (pci.nic2Model > 0)
        {
            net2.Update();
        }
    }

    if (config.hda)
    {
        hda.Update();
    }

    if (config.ac97)
    {
        ac97.Update();
    }

    if (usb.enabled)
    {
        usb.Update();
    }

    kbc.Update();
    cmos.Update();
    lapic.Update();

    for (int i = 1; i < cpuCount; i++)
    {
        aps[i]->lapic.Update();
    }

    acpiPm.Update();
}


bool PcMachine::RunSlice(int instructions)
{
    // общая папка на ходу (диск уже открыт): подключить между порциями команд
    if (sharedAttachPending.exchange(false) && !sharedReady)
    {
        std::lock_guard<std::mutex> lock(sharedQueueLock);

        if (sharedQueued && hdd[1].OpenVirtual(std::move(sharedQueued), sharedQueuedFolder))
        {
            config.sharedFolder = sharedQueuedFolder;
            ConnectShared(true);
            sharedRescan = true;
        }

        sharedQueued.reset();
    }

    // гость на настоящем процессоре: ~1 мс работы, затем устройства и прерывания
    if (hv)
    {
        bool busy = hv->Run();

        UpdateDevices();

        if (hvDrop.exchange(false) && !hv->failed)
        {
            hv->failed = true;
            hv->failure = "debug";
        }

        // сбой любого процессора — неподдерживаемое место: дальше JIT с того же состояния у всех
        std::string why = hv->failed ? hv->failure : std::string();

        for (int i = 1; i < cpuCount && why.empty(); i++)
        {
            if (apHv[i] && apHv[i]->failed) why = "CPU " + std::to_string(i) + ": " + apHv[i]->failure;
        }

        if (!why.empty())
        {
            HvDropAll(why);
            return true;
        }

        return busy || resetRequested;
    }

    // Достаточно частые тики для таймеров и ввода, но без лишних вызовов всех
    // устройств после каждой пары тысяч инструкций. При скорости эмулятора это
    // ограничивает задержку событий десятками микросекунд и снижает накладные расходы.
    // При включённом JIT (x64/ARM64) безопасен больший chunk — JIT-блоки исполняются
    // без прерываний между UpdateDevices, поэтому оверхед почти нулевой.
    const int chunk = config.turbo ? 50000 : (config.jit ? 50000 : 10000);

    int left = instructions;

    while (left > 0)
    {
        int n = left < chunk ? left : chunk;

        int done = cpu.Run(n);

        UpdateDevices();

        if (resetRequested)
        {
            return true;
        }

        if (done < n)
        {
            return false;   // HLT: ждёт прерывания
        }

        left -= n;
    }

    return true;
}


void PcMachine::ThreadMain(std::atomic<bool>& running)
{
    uint32_t bspSeen = 0;       // последняя увиденная «новость» для BSP (WakeCpu(0))

    AttachShared();
    PowerOn();
    StartAps();

    auto second = std::chrono::steady_clock::now();
    uint64_t counted = 0;
    for (int i = 0; i < cpuCount; i++) counted += cpus[i]->instructions;

    // «прыжок времени» при простое: первые warpSeconds после включения (загрузка ОС) гость на HLT не ждёт
    // настоящего времени — его часы сразу уходят вперёд до следующего тика. Загрузчики и службы Windows
    // много раз ждут таймеры (до ~10% загрузки). DIMOBOX_WARP=<секунды>, 0 — выключить (по умолчанию 240)
    static const int warpSeconds = []()
    {
        char* v = nullptr;
        size_t len = 0;
        _dupenv_s(&v, &len, "DIMOBOX_WARP");
        int r = v ? std::atoi(v) : 240;
        free(v);
        return r;
    }();
    auto warpUntil = std::chrono::steady_clock::now() + std::chrono::seconds(warpSeconds);

    while (running)
    {
        ApplyMedia();

        if (resetRequested)
        {
            HoldAps();
            FlushDisks();
            PowerOn();
            ReleaseAps();
            warpUntil = std::chrono::steady_clock::now() + std::chrono::seconds(warpSeconds);
            continue;
        }

        // снимок: между порциями, процессор стоит на границе инструкции
        if (int command = snapshotCommand.load())
        {
            std::string error;

            // 1 — снимок, 2 — восстановить, 3 — приостановка (снимок без копий дисков), 4 — приостановка в фоне
            bool suspend = command == 3 || command == 4;
            HoldAps();
            HvSaveAll();
            bool ok = command == 2 ? LoadState(snapshotDir, error) : SaveState(snapshotDir, error, !suspend);
            HvLoadAll();
            // При приостановке и дополнительные процессоры должны остаться
            // остановленными, пока память снимка соответствует дискам.
            if (!suspend || !ok) ReleaseAps();

            // после восстановления снимка — обычное время (загрузка ОС уже позади)
            if (command == 2)
            {
                warpUntil = std::chrono::steady_clock::now();
            }

            snapshotError = error;

            if (suspend && ok)
            {
                // приостановка: больше ни одной команды гостя — иначе диск уйдёт вперёд снимка памяти
                FlushDisks();

                if (command == 4)
                {
                    suspendHold = true;
                }

                snapshotResult = 1;
                snapshotCommand = 0;

                while (running && (command == 3 || suspendHold))
                {
                    std::this_thread::sleep_for(std::chrono::milliseconds(10));
                }

                if (!running)
                {
                    break;
                }

                // вернулись из фона: дальше как после обычной паузы
                ReleaseAps();
                continue;
            }

            snapshotResult = ok ? 1 : -1;
            snapshotCommand = 0;
            continue;
        }

        // общая папка: изменения с диска D: — на компьютер (раз в 3 с, если машина туда писала, или по запросу)
        if (sharedReady)
        {
            auto now = std::chrono::steady_clock::now();
            bool due = now - sharedLastCheck > std::chrono::seconds(3) &&
                (hdd[1].writes != sharedSyncedWrites || SharedSyncPending(hdd[1]));
            bool request = sharedSyncRequest.exchange(false);

            if (due || request)
            {
                sharedLastCheck = now;
                sharedSyncedWrites = hdd[1].writes;

                std::string message;

                SyncSharedDisk(hdd[1], message, request);
                sharedSyncCount++;
            }
        }

        if (paused)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            continue;
        }

        auto sliceStart = std::chrono::steady_clock::now();
        bspSeen = apWake[0].load();

        if (!RunSlice(200000))
        {
            // несколько процессоров: время не «прыгает» (второй может работать, пока BSP на HLT) — но пока остальные
            // ждут SIPI (smpLive ещё нет: BIOS, загрузчик, начало ядра), машина по сути однопроцессорная
            if (sliceStart < warpUntil && !hv && (cpuCount == 1 || !cpu.smpLive))
            {
                // загрузка: время гостя — сразу на полмиллисекунды вперёд, без сна
                PcCpu::clockSkewNs += 500000;
                warpedNs += 500000;
            }
            else
            {
                // процессор стоит на HLT: даём хосту отдохнуть до следующего события
                if (cpuCount > 1)
                {
                    // несколько процессоров: IPI от другого процессора будит сразу
                    std::unique_lock<std::mutex> lock(bspMutex);
                    bspCv.wait_for(lock, std::chrono::microseconds(500), [&] { return apWake[0].load() != bspSeen || resetRequested; });
                    bspSeen = apWake[0].load();
                }
                else
                {
                    std::this_thread::sleep_for(std::chrono::microseconds(500));
                }
            }
        }
        else if (int limit = speedLimit.load(); limit > 0 && limit < 100)
        {
            // экономия заряда: после работы — пауза, чтобы работа занимала limit% времени
            auto busy = std::chrono::steady_clock::now() - sliceStart;
            std::this_thread::sleep_for(busy * (100 - limit) / limit);
        }

        auto now = std::chrono::steady_clock::now();
        double elapsed = std::chrono::duration<double>(now - second).count();

        if (elapsed >= 1.0)
        {
            uint64_t all = 0;
            for (int i = 0; i < cpuCount; i++) all += cpus[i]->instructions;
            mips = (double)(all - counted) / elapsed / 1e6;
#if defined(__ANDROID__)
            showBootHle.store(BootHleActive(), std::memory_order_relaxed);
#endif
            counted = all;
            second = now;
        }
    }

    StopAps();
    FlushDisks();
}


void PcMachine::FlushDisks()
{
    for (PcDisk& d : floppy)
    {
        d.Flush();
    }

    for (PcDisk& d : hdd)
    {
        d.Flush();
    }

    for (PcDisk& disk : scsiDisks) disk.Flush();
    usbDisk.Flush();
}


// ============================================================
// Порядок загрузки
// ============================================================

void PcConfig::BootSequence(std::string out[3]) const
{
    const char* all[3] = { "floppy", "hdd", "cd" };

    int n = 0;

    auto add = [&](const std::string& d)
    {
        if (d != "floppy" && d != "hdd" && d != "cd")
        {
            return;
        }

        for (int i = 0; i < n; i++)
        {
            if (out[i] == d)
            {
                return;
            }
        }

        if (n < 3)
        {
            out[n++] = d;
        }
    };

    size_t start = 0;

    while (start <= bootOrder.size() && !bootOrder.empty())
    {
        size_t comma = bootOrder.find(',', start);

        add(bootOrder.substr(start, comma == std::string::npos ? std::string::npos : comma - start));

        if (comma == std::string::npos)
        {
            break;
        }

        start = comma + 1;
    }

    if (n == 0)
    {
        add(bootFirst);

        // как было раньше: после первого — жёсткий диск, CD, дискета
        add("hdd");
        add("cd");
    }

    for (const char* d : all)
    {
        add(d);
    }
}



// ============================================================
// DMA 8237 (регистры без передачи данных: их проверяют BIOS и драйверы)
// ============================================================

uint8_t PcMachine::DmaRead(uint16_t port)
{
    if (port >= 0x81 && port <= 0x8F)
    {
        return dmaPage[port & 0x0F];
    }

    int unit = port >= 0xC0 ? 1 : 0;
    int reg = unit ? (port - 0xC0) / 2 : port;

    if (reg < 8)
    {
        // читаются текущие адрес и счётчик
        uint16_t w = dmaCur[unit * 8 + reg];

        bool high = dmaFlip[unit];

        dmaFlip[unit] = !high;

        return (uint8_t)(high ? w >> 8 : w);
    }

    if (reg == 8)
    {
        uint8_t s = dmaStatus[unit];

        dmaStatus[unit] &= 0xF0;    // флаги окончания сбрасываются чтением

        return s;
    }

    return dmaMisc[unit][reg];
}


void PcMachine::DmaWrite(uint16_t port, uint8_t v)
{
    if (port >= 0x81 && port <= 0x8F)
    {
        dmaPage[port & 0x0F] = v;
        return;
    }

    int unit = port >= 0xC0 ? 1 : 0;
    int reg = unit ? (port - 0xC0) / 2 : port;

    if (reg < 8)
    {
        uint16_t& w = dmaWord[unit * 8 + reg];

        w = dmaFlip[unit] ? (uint16_t)((w & 0x00FF) | (v << 8)) : (uint16_t)((w & 0xFF00) | v);

        dmaCur[unit * 8 + reg] = w;     // запись базового задаёт и текущий
        dmaFlip[unit] = !dmaFlip[unit];
        return;
    }

    switch (reg)
    {
    case 0x0A:      // одиночная маска
    {
        int ch = unit * 4 + (v & 3);

        dmaMasked = (uint8_t)((v & 4) ? (dmaMasked | (1 << ch)) : (dmaMasked & ~(1 << ch)));
        break;
    }

    case 0x0B:      // режим канала
        dmaMode[unit * 4 + (v & 3)] = v;
        break;

    case 0x0C:
        dmaFlip[unit] = false;
        break;

    case 0x0D:      // общий сброс
        dmaFlip[unit] = false;
        dmaMasked |= (uint8_t)(0x0F << (unit * 4));
        break;

    case 0x0E:
        dmaMasked &= (uint8_t)~(0x0F << (unit * 4));
        break;

    case 0x0F:
        dmaMasked = (uint8_t)((dmaMasked & ~(0x0F << (unit * 4))) | ((v & 0x0F) << (unit * 4)));
        break;

    default:
        break;
    }

    dmaMisc[unit][reg] = v;
}


void PcMachine::DmaTransfer(int channel, uint8_t* data, uint32_t bytes)
{
    static const uint8_t pagePorts[8] = { 0x87, 0x83, 0x81, 0x82, 0x8F, 0x8B, 0x89, 0x8A };

    int unit = channel >= 4 ? 1 : 0;
    int c = channel & 3;
    int ia = unit * 8 + c * 2;

    std::memset(data, 0, bytes);

    if (dmaMasked & (1 << channel))
    {
        return;
    }

    uint8_t mode = dmaMode[channel];
    uint8_t page = dmaPage[pagePorts[channel] & 0x0F];

    uint32_t step = unit ? 2 : 1;

    for (uint32_t done = 0; done < bytes; done += step)
    {
        uint32_t address = unit ? (((uint32_t)(page & 0xFE) << 16) | ((uint32_t)dmaCur[ia] << 1))
            : (((uint32_t)page << 16) | dmaCur[ia]);

        for (uint32_t b = 0; b < step && done + b < bytes; b++)
        {
            data[done + b] = address + b < ramSize ? ram[address + b] : 0;
        }

        dmaCur[ia] = (uint16_t)(dmaCur[ia] + ((mode & 0x20) ? -1 : 1));

        if (dmaCur[ia + 1]-- == 0)
        {
            // конец блока: автоповтор или маска
            dmaStatus[unit] |= (uint8_t)(1 << c);

            if (mode & 0x10)
            {
                dmaCur[ia] = dmaWord[ia];
                dmaCur[ia + 1] = dmaWord[ia + 1];
            }
            else
            {
                dmaMasked |= (uint8_t)(1 << channel);
                return;
            }
        }
    }
}



// ============================================================
// Память для устройств, DISPI, PCI, UEFI
// ============================================================

void PcMachine::MemRead(uint64_t address, void* data, size_t bytes)
{
    uint8_t* d = (uint8_t*)data;

    if (address <= ramSize && bytes <= ramSize - address && (address >= 0x100000 || address + bytes <= 0xA0000))
    {
        std::memcpy(d, ram + address, bytes);
        return;
    }

    for (size_t i = 0; i < bytes; i++)
    {
        d[i] = CurCpu().PhysRead8(address + i);
    }
}


void PcMachine::MemWrite(uint64_t address, const void* data, size_t bytes)
{
    const uint8_t* s = (const uint8_t*)data;

    if (address <= ramSize && bytes <= ramSize - address && (address >= 0x100000 || address + bytes <= 0xA0000))
    {
        std::memcpy(ram + address, s, bytes);

        // DMA устройства поверх страницы с переведённым кодом: блоки JIT устарели (иначе после перезаписи
        // страницы новым кодом выполнялся бы старый — падения программ в Linux)
        CodeWritten(address, (uint32_t)bytes);
        return;
    }

    for (size_t i = 0; i < bytes; i++)
    {
        CurCpu().PhysWrite8(address + i, s[i]);
    }
}


uint16_t PcMachine::DispiRead()
{
    switch (dispiIndex)
    {
    case 0x0: return 0xB0C5;                                    // версия 5
    case 0xA: return (uint16_t)(pci.vramBytes / 65536);

    // GETCAPS (бит 1 ENABLE): наибольшие разрешение и глубина цвета
    case 0x1: return (dispi[4] & 0x02) ? PcMaxFrameWidth : dispi[1];
    case 0x2: return (dispi[4] & 0x02) ? PcMaxFrameHeight : dispi[2];
    case 0x3: return (dispi[4] & 0x02) ? 32 : dispi[3];
    default: return dispiIndex < 16 ? dispi[dispiIndex] : 0;
    }
}


void PcMachine::DispiWrite(uint16_t value)
{
    if (dispiIndex >= 16 || dispiIndex == 0 || dispiIndex == 0xA)
    {
        return;
    }

    dispi[dispiIndex] = value;

    PcVga::Vbe& vbe = vga.vbe;

    if (dispiIndex == 4 || vbe.enabled)
    {
        int width = dispi[1] ? dispi[1] : 640;
        int height = dispi[2] ? dispi[2] : 480;
        int bpp = dispi[3] ? dispi[3] : 32;
        int virtualWidth = std::max<int>(width, dispi[6]);

        if (dispi[4] & 1)
        {
            bool wasOn = vbe.enabled;

            vbe.enabled = true;
            vbe.mode = 0x7F;
            vbe.width = width;
            vbe.height = height;
            vbe.bpp = bpp;
            vbe.pitch = (uint32_t)virtualWidth * (uint32_t)((bpp + 7) / 8);
            vbe.start = (uint32_t)dispi[9] * vbe.pitch + (uint32_t)dispi[8] * (uint32_t)((bpp + 7) / 8);
            vbe.bank = dispi[5];

            // включение без NOCLEARMEM (бит 7) очищает кадр
            if (!wasOn && dispiIndex == 4 && !(value & 0x80))
            {
                std::fill(vram.begin(), vram.end(), (uint8_t)0);
            }
        }
        else if (dispiIndex == 4)
        {
            vbe.enabled = false;
        }
    }
}


void PcMachine::SyncPci()
{
    if (!pci.enabled)
    {
        bmBase = 0;
        return;
    }
    uint32_t pm = pci.ReadConfig(0, 0x0B, 0x40, 4) & 0xFFC0;

    if (pm && (pci.ReadConfig(0, 0x0B, 0x80, 1) & 1))
    {
        acpiPm.base = (uint16_t)pm;
    }

    // у VMware SVGA кадр — BAR1 (BAR0 — порты)
    uint32_t frame = pci.Bar(0x10, vmsvga.enabled && !pci.vmsvgaVbox ? 1 : 0) & 0xFFFFFFF0;

    if (frame && frame != lfb)
    {
        // При проверке размера BAR драйвер записывает все единицы. Конфигурация
        // возвращает маску, но переносить кадр на место BIOS и APIC нельзя.
        // Для VMware размер BAR не включает FIFO, у Cirrus окно всегда 32 МиБ.
        const uint32_t aperture = pci.cirrus ? PcCirrus::BarSize : std::bit_ceil(pci.vramBytes);
        if (uint64_t(frame) + aperture < 0x100000000ull)
        {
            lfb = frame;
            FlushHostAll();
        }
    }

    // Dimobox GPU: порты регистров — BAR1 (ОС может переставить)
    if (dgpu.enabled)
    {
        uint32_t io = pci.Bar(0x10, 1) & 0xFFFC;

        if (io)
        {
            dgpu.ioBase = (uint16_t)io;
        }
    }

    // bus master IDE: BAR4 функции 1.1, если включены ввод-вывод и bus master
    uint32_t ideCommand = pci.ReadConfig(0, 0x09, 0x04, 2);

    bmBase = (ideCommand & 0x05) == 0x05 ? (uint16_t)(pci.Bar(0x09, 4) & 0xFFF0) : 0;

    if (config.ac97)
    {
        ac97.mixerBase = (uint16_t)(pci.Bar(0x30, 0) & 0xFF00);
        ac97.busBase = (uint16_t)(pci.Bar(0x30, 1) & 0xFFC0);
    }

    if (config.network)
    {
        uint32_t io = net.model == 2 ? pci.Bar(0x20, 1) & 0xFFC0 : pci.Bar(0x20, 0) & (net.model == 1 ? 0xFF00 : 0xFFE0);

        if (io)
        {
            net.base = (uint16_t)io;
        }

        if (pci.nic2Model > 0)
        {
            uint32_t io2 = net2.model == 2 ? pci.Bar(0x48, 1) & 0xFFC0 : pci.Bar(0x48, 0) & 0xFF00;

            if (io2)
            {
                net2.base = (uint16_t)io2;
            }
        }
    }
}


bool PcMachine::LoadUefi()
{
    std::filesystem::path path(std::u8string(
        reinterpret_cast<const char8_t*>(config.uefiImage.data()), config.uefiImage.size()));

    std::error_code ec;

    uint64_t size = std::filesystem::file_size(path, ec);

    if (ec || size < 0x20000 || size > 16u * 1024 * 1024 || (size & 0xFFF))
    {
        return false;
    }

    std::ifstream in(path, std::ios::binary);

    flash.assign((size_t)size, 0);

    if (!in.read((char*)flash.data(), (std::streamsize)size))
    {
        flash.clear();
        return false;
    }

    // последние 128 КБ видны и в первом мегабайте (вектор сброса F000:FFF0)
    std::memcpy(ram + 0xE0000, flash.data() + (size - 0x20000), 0x20000);

    externalBios = true;
    romSize = 0x20000;

    // карта памяти и таблицы для прошивки — через fw_cfg; ACPI-таблицы Dimobox тоже передаём
    if (config.acpi)
    {
        BuildAcpiTables(*this);
    }

    cpu.Reset();

    return true;
}


// ============================================================
// Сторонний BIOS
// ============================================================

bool PcMachine::LoadExternalBios()
{
    std::filesystem::path path(std::u8string(
        reinterpret_cast<const char8_t*>(config.biosRom.data()), config.biosRom.size()));

    std::error_code ec;

    uint64_t size = std::filesystem::file_size(path, ec);

    if (ec || (size != 0x10000 && size != 0x20000 && size != 0x40000 && size != 0x80000))
    {
        return false;
    }

    std::ifstream in(path, std::ios::binary);

    std::vector<uint8_t> rom((size_t)size);

    if (!in.read((char*)rom.data(), (std::streamsize)size))
    {
        return false;
    }

    // Внизу виден хвост ПЗУ (256 КБ — весь образ от C0000, как ждёт SeaBIOS 256K),
    // под 4 ГБ — весь образ, включая код и таблицы больших BIOS.
    uint32_t low = (uint32_t)std::min<uint64_t>(size, 0x40000);

    std::memcpy(ram + 0x100000 - low, rom.data() + (size - low), low);

    romSize = low;
    flash = std::move(rom);
    externalBios = true;

    // VGA option ROM в C0000: ставит INT 10h на ловушку HLE и включает текстовый режим 3
    std::vector<uint8_t> opt(512, 0);

    const uint8_t code[] =
    {
        0x55, 0xAA, 0x01,                       // подпись, размер 512 байт
        0xEB, 0x1B,                             // jmp 0020h
    };

    std::memcpy(opt.data(), code, sizeof(code));
    std::memcpy(opt.data() + 6, "DIMOBOX VGA BIOS", 16);

    const uint8_t init[] =
    {
        0x1E,                                   // push ds
        0x50,                                   // push ax
        0x31, 0xC0,                             // xor ax, ax
        0x8E, 0xD8,                             // mov ds, ax
        0xC7, 0x06, 0x40, 0x00, 0x40, 0x00,     // mov word [40h], 0040h
        0xC7, 0x06, 0x42, 0x00, 0x00, 0xC0,     // mov word [42h], C000h
        0xB8, 0x03, 0x00,                       // mov ax, 3
        0xCD, 0x10,                             // int 10h
        0x58,                                   // pop ax
        0x1F,                                   // pop ds
        0xCB,                                   // retf
    };

    std::memcpy(opt.data() + 0x20, init, sizeof(init));

    const uint8_t int10[] = { 0x0F, 0xFF, 0x10, 0xCF };   // ловушка видео-BIOS; iret

    std::memcpy(opt.data() + 0x40, int10, sizeof(int10));

    uint8_t sum = 0;

    for (int i = 0; i < 511; i++)
    {
        sum = (uint8_t)(sum + opt[i]);
    }

    opt[511] = (uint8_t)(0 - sum);

    std::memcpy(ram + 0xC0000, opt.data(), opt.size());

    // пространство между VGA option ROM и образом ПЗУ пустое
    uint32_t romStart = 0x100000 - low;

    if (romStart > 0xC0200)
    {
        std::memset(ram + 0xC0200, 0xFF, romStart - 0xC0200);
    }

    // процессор начинает с F000:FFF0, как после включения
    cpu.Reset();

    return true;
}

// ============================================================
// Память гостя: резерв адресного пространства, страницы — по первому обращению
// ============================================================

namespace
{

    struct ReservedRange
    {
        std::atomic<uintptr_t> base{ 0 };
        std::atomic<size_t> size{ 0 };
    };

    ReservedRange gRanges[16];

    std::once_flag gHandlerOnce;

    // обращение к ещё не выделенной странице: выделить 64 КБ и повторить инструкцию
    LONG CALLBACK CommitOnTouch(EXCEPTION_POINTERS* info)
    {
        if (info->ExceptionRecord->ExceptionCode != EXCEPTION_ACCESS_VIOLATION ||
            info->ExceptionRecord->NumberParameters < 2)
        {
            return EXCEPTION_CONTINUE_SEARCH;
        }

        uintptr_t address = (uintptr_t)info->ExceptionRecord->ExceptionInformation[1];

        for (ReservedRange& r : gRanges)
        {
            uintptr_t base = r.base.load();
            size_t size = r.size.load();

            if (base && address >= base && address < base + size)
            {
                uintptr_t chunk = base + ((address - base) & ~(uintptr_t)0xFFFF);
                size_t bytes = std::min<size_t>(0x10000, base + size - chunk);

                return VirtualAlloc((void*)chunk, bytes, MEM_COMMIT, PAGE_READWRITE)
                    ? EXCEPTION_CONTINUE_EXECUTION : EXCEPTION_CONTINUE_SEARCH;
            }
        }

        return EXCEPTION_CONTINUE_SEARCH;
    }

}


uint8_t* ReserveGuestMemory(size_t bytes)
{
    std::call_once(gHandlerOnce, [] { AddVectoredExceptionHandler(1, CommitOnTouch); });

    void* p = VirtualAlloc(nullptr, bytes, MEM_RESERVE, PAGE_READWRITE);

    if (!p)
    {
        return nullptr;
    }

    for (ReservedRange& r : gRanges)
    {
        uintptr_t expected = 0;

        if (r.base.compare_exchange_strong(expected, (uintptr_t)p))
        {
            r.size = bytes;
            return (uint8_t*)p;
        }
    }

    // слишком много машин сразу: память выделяется целиком
    VirtualFree(p, 0, MEM_RELEASE);

    return (uint8_t*)VirtualAlloc(nullptr, bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
}


void PcMachine::FreeDeleter::operator()(uint8_t* p) const
{
    for (ReservedRange& r : gRanges)
    {
        if (r.base.load() == (uintptr_t)p)
        {
            r.size = 0;
            r.base = 0;
        }
    }

    VirtualFree(p, 0, MEM_RELEASE);
}


// ============================================================
// APIC: регистры в памяти
// ============================================================

bool PcMachine::MmioRead32(uint32_t a, uint32_t& value)
{
    DevLock lock(*this);

    mmioCount[(a >> 12) & 0xFFFF]++;

    if (virtioGpu.enabled && a - VirtioGpuBase() < PcVirtioGpu::Size)
    {
        value = virtioGpu.Read(a - VirtioGpuBase(), 4);
        return true;
    }

    if (voodoo.enabled)
    {
        uint32_t base = pci.Bar(PcVoodoo::Devfn, 0) & ~0xFu;

        if (base && a - base < PcVoodoo::BarSize)
        {
            value = voodoo.Read32(a - base);
            return true;
        }
    }

    if (cirrus.enabled && a - lfb < PcCirrus::BarSize)
    {
        uint32_t off = a - lfb;

        value = (uint32_t)cirrus.LinearRead(off) | ((uint32_t)cirrus.LinearRead(off + 1) << 8) |
            ((uint32_t)cirrus.LinearRead(off + 2) << 16) | ((uint32_t)cirrus.LinearRead(off + 3) << 24);
        return true;
    }

    if (uint32_t base = HdaBase(); base && a - base < PcHda::Size)
    {
        value = hda.Read(a - base, 4);
        return true;
    }

    if (config.network && net.model == 1)
    {
        uint32_t nicBar = pci.Bar(0x20, 1) & ~0xFFu;

        if (nicBar && a >= nicBar && a < nicBar + 0x100)
        {
            value = net.MmioRead(a - nicBar, 4);
            return true;
        }
    }

    if (config.network && net.model == 2)
    {
        uint32_t nicBar = pci.Bar(0x20, 0) & ~(PcNe2000::E1kMmioSize - 1);

        if (nicBar && a >= nicBar && a < nicBar + PcNe2000::E1kMmioSize)
        {
            value = net.E1kRead(a - nicBar);
            return true;
        }
    }

    if (config.network && pci.nic2Model > 0)
    {
        uint32_t size = net2.model == 2 ? PcNe2000::E1kMmioSize : 0x100;
        uint32_t nicBar = pci.Bar(0x48, net2.model == 2 ? 0 : 1) & ~(size - 1);

        if (nicBar && a >= nicBar && a < nicBar + size)
        {
            value = net2.MmioRead(a - nicBar, 4);
            return true;
        }
    }

    if (config.hpetEnabled && a >= PcHpet::Base && a < PcHpet::Base + 0x400)
    {
        value = hpet.Read(a - PcHpet::Base);
        return true;
    }

    if (pci.ahci)
    {
        uint32_t abar = pci.Bar(0x18, 5) & ~0xFFFu;

        if (abar && a >= abar && a < abar + 0x1000)
        {
            value = ahci.Read(a - abar);
            return true;
        }
    }

    if (usb.enabled)
    {
        uint32_t base = pci.Bar(PcEhci::Devfn, 0) & ~(PcEhci::Size - 1);

        if (base && a - base < PcEhci::Size)
        {
            value = usb.Read(a - base);
            return true;
        }
    }
    if (a >= PcIoApic::Base && a < PcIoApic::Base + 0x20)
    {
        value = ioapic.Read(a - PcIoApic::Base);
        return true;
    }

    // LAPIC того процессора, который обращается
    if (PcLapic& la = *lapics[CurIndex()]; la.GloballyEnabled() && a >= la.Base() && a < la.Base() + 0x1000)
    {
        value = la.Read(a - la.Base());
        return true;
    }

    return false;
}


bool PcMachine::MmioWrite32(uint32_t a, uint32_t value)
{
    DevLock lock(*this);

    mmioCount[(a >> 12) & 0xFFFF]++;

    if (virtioGpu.enabled && a - VirtioGpuBase() < PcVirtioGpu::Size)
    {
        virtioGpu.Write(a - VirtioGpuBase(), value, 4);
        return true;
    }

    if (voodoo.enabled)
    {
        uint32_t base = pci.Bar(PcVoodoo::Devfn, 0) & ~0xFu;

        if (base && a - base < PcVoodoo::BarSize)
        {
            voodoo.Write32(a - base, value);
            return true;
        }
    }

    if (cirrus.enabled && a - lfb < PcCirrus::BarSize)
    {
        uint32_t off = a - lfb;

        for (int i = 0; i < 4; i++)
        {
            cirrus.LinearWrite(off + (uint32_t)i, (uint8_t)(value >> (8 * i)));
        }

        return true;
    }

    if (uint32_t base = HdaBase(); base && a - base < PcHda::Size)
    {
        hda.Write(a - base, value, 4);
        return true;
    }

    if (config.network && net.model == 1)
    {
        uint32_t nicBar = pci.Bar(0x20, 1) & ~0xFFu;

        if (nicBar && a >= nicBar && a < nicBar + 0x100)
        {
            net.MmioWrite(a - nicBar, value, 4);
            return true;
        }
    }

    if (config.network && net.model == 2)
    {
        uint32_t nicBar = pci.Bar(0x20, 0) & ~(PcNe2000::E1kMmioSize - 1);

        if (nicBar && a >= nicBar && a < nicBar + PcNe2000::E1kMmioSize)
        {
            net.E1kWrite(a - nicBar, value);
            return true;
        }
    }

    if (config.network && pci.nic2Model > 0)
    {
        uint32_t size = net2.model == 2 ? PcNe2000::E1kMmioSize : 0x100;
        uint32_t nicBar = pci.Bar(0x48, net2.model == 2 ? 0 : 1) & ~(size - 1);

        if (nicBar && a >= nicBar && a < nicBar + size)
        {
            net2.MmioWrite(a - nicBar, value, 4);
            return true;
        }
    }

    if (config.hpetEnabled && a >= PcHpet::Base && a < PcHpet::Base + 0x400)
    {
        hpet.Write(a - PcHpet::Base, value);
        return true;
    }

    if (pci.ahci)
    {
        uint32_t abar = pci.Bar(0x18, 5) & ~0xFFFu;

        if (abar && a >= abar && a < abar + 0x1000)
        {
            ahci.Write(a - abar, value);
            return true;
        }
    }

    if (usb.enabled)
    {
        uint32_t base = pci.Bar(PcEhci::Devfn, 0) & ~(PcEhci::Size - 1);

        if (base && a - base < PcEhci::Size)
        {
            usb.Write(a - base, value);
            return true;
        }
    }
    if (a >= PcIoApic::Base && a < PcIoApic::Base + 0x20)
    {
        ioapic.Write(a - PcIoApic::Base, value);
        return true;
    }

    if (PcLapic& la = *lapics[CurIndex()]; la.GloballyEnabled() && a >= la.Base() && a < la.Base() + 0x1000)
    {
        la.Write(a - la.Base(), value);
        return true;
    }

    return false;
}
