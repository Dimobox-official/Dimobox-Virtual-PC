#pragma once

#include <atomic>
#include <deque>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <ctime>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "PcCpu.h"
#include "PcDevices.h"
#include "PcDisk.h"
#include "PcBios.h"
#include "PcPci.h"
#include "PcAcpi.h"
#include "PcChipset.h"
#include "PcAhci.h"
#include "PcSb16.h"
#include "PcScsi.h"
#include "PcHda.h"
#include "PcUsb.h"
#include "PcAc97.h"
#include "PcNet.h"
#include "PcModem.h"
#include "PcHyper.h"
#include "PcCirrus.h"
#include "PcVoodoo.h"
#include "PcVirtioGpu.h"
#include "PcVmsvga.h"
#include "PcDimoboxGpu.h"


class SoundDevice;

// резерв памяти гостя (страницы выделяются при первом обращении)
uint8_t* ReserveGuestMemory(size_t bytes);


// Настройки PC-машины (из vm.cfg или командной строки)
// память, выровненная по страницам 4 КБ: видеопамять отображается в гостя гипервизором напрямую
template <class T>
struct PageAllocator
{
    using value_type = T;

    PageAllocator() = default;

    template <class U>
    PageAllocator(const PageAllocator<U>&) {}

    T* allocate(size_t n)
    {
        size_t bytes = (n * sizeof(T) + 4095) & ~(size_t)4095;
#ifdef _WIN32
        void* p = _aligned_malloc(bytes, 4096);
#else
        void* p = nullptr;
        if (posix_memalign(&p, 4096, bytes) != 0) p = nullptr;
#endif
        if (!p) throw std::bad_alloc();
        return (T*)p;
    }

    void deallocate(T* p, size_t)
    {
#ifdef _WIN32
        _aligned_free(p);
#else
        free(p);
#endif
    }

    template <class U> bool operator==(const PageAllocator<U>&) const { return true; }
    template <class U> bool operator!=(const PageAllocator<U>&) const { return false; }
};


struct PcConfig
{
    uint32_t ramMb = 64;

    std::string floppy;     // образ дискеты A:
    std::string hdd;        // образ жёсткого диска C: (.img, .vhd)

    // общая папка компьютера: виртуальный диск FAT32 на вторичном канале IDE (PcShared, без копирования папки);
    // sharedImage — файл записей гостя (до переноса в папку) рядом с машиной
    std::string sharedFolder;
    std::string sharedImage = "shared.vfat";

    // сетевая карта: "rtl8139" (Windows 2000/XP/Vista, Linux) или "ne2000" (DOS, Windows 9x)
    std::string nic = "rtl8139";

    // вторая сетевая карта: "" — нет, "rtl8139" или "e1000"
    std::string nic2;

    // видеокарта: "std" (Bochs VBE) или "cirrus" (GD5446)
    std::string vga = "std";
    std::string cdrom;      // образ CD/DVD (.iso)

    // первое загрузочное устройство: "floppy", "hdd" или "cd"; остальные — следом
    std::string bootFirst = "hdd";

    // пауза на экране POST перед загрузкой
    int postDelayMs = 2000;

    // динамик PC
    bool audio = true;

    // видеопамять VESA (МБ, 4..64)
    uint32_t vramMb = 16;

    // полный порядок загрузки "hdd,cd,floppy"; пусто — от bootFirst
    std::string bootOrder;

    // USB-флешка телефона: загрузка с неё раньше всех устройств (иначе — сразу после жёсткого диска)
    bool usbBootFirst = false;

    // часы виртуальной машины: сдвиг от часов хоста в секундах (меняют Setup и гость)
    long long timeOffset = 0;

    // Secure Boot: загружаются только зарегистрированные загрузчики (хэши через запятую)
    bool secureBoot = false;
    std::string secureDb;

    // режим контроллера дисков: "ide"; "ahci" запоминается, но диски пока на портах IDE
    std::string sataMode = "ide";

    // Машина ISA: без PCI, ACPI и современных PCI-устройств; IDE, VGA, SB16 и NE2000 остаются.
    bool isaOnly = false;

    bool scsi = false;
    std::array<std::string, 7> scsiImages;
    std::array<bool, 7> scsiCd{};

    // сторонний образ BIOS (64/128/256 КБ), пусто — встроенный BIOS Dimobox
    std::string biosRom;

    // графический логотип или текстовый POST; Num Lock при старте
    bool showLogo = true;
    bool numLock = true;

    // строки CRT поверх кадра (эффект старого монитора)
    bool crt = false;

    // ACPI (таблицы, управление питанием) и APIC — нужны Windows Vista/7/8/10
    bool acpi = true;
    bool hpetEnabled = true, tscEnabled = true, multiThread = true;

    // процессор x86-64 (long mode, 64-битные Windows и Linux)
    bool cpu64 = true;

    // PAE/NX у 32-битного процессора; I/O APIC в MADT (без него — только 8259); предел нагрузки хоста, %
    bool pae = true;
    bool ioapic = true;
    int cpuLimit = 100;

    // процессоров гостя: 1 или 2 (SMP — второй процессор в своём потоке; DIMOBOX_CPUS переопределяет)
    int cpus = 1;

    // прошивка: "bios" — Dimobox BIOS, "rom" — сторонний образ biosRom, "uefi" — образ UEFI (OVMF) uefiImage
    std::string firmware = "bios";
    std::string uefiImage;

    // Sound Blaster 16 + AdLib; сеть NE2000 с NAT
    bool sound = true;

    // 3dfx Voodoo Graphics на PCI (слот 7)
    bool voodoo = false;
    bool modem = false;
    bool network = true;
    std::string networkMode = "user", dnsServer, hostForward, forwardBind = "127.0.0.1", tapAdapter;

    // Intel HD Audio (PCI 00:05.0) — звук для Windows Vista/7/8/10 и Linux
    bool hda = true;

    // AC'97 (PCI 00:06.0) — звук «из коробки» в Windows XP, драйверы для 98/ME и Linux
    bool ac97 = true;

    // контроллер USB 2.0 EHCI (PCI 00:0A.0) — проброс USB-устройств телефона в гостя
    bool usb = true;

    // USB-сенсорный экран (мультитач, для старых систем — абсолютная мышь) и акселерометр (датчик HID)
    bool touch = false;

    // аппаратная виртуализация через Windows Hypervisor Platform (если включена в Windows)
    bool hwAccel = true;

    // CPUID сообщает SSE/SSE2 (экспериментально: набор инструкций ещё не полный)
    bool cpuSse = true;

    // JIT для 32-битного кода (vm.cfg jit=0 — выключить)
    bool jit = true;

    // экстремальная скорость: порции по 50 000 инструкций между опросами устройств (вместо 10 000), JIT всегда
    bool turbo = false;
    bool fastMode = false;
    bool bootHle = false;

    // папка ВМ (UTF-8): там хранятся обои оболочки и т. п.; пусто — не сохранять
    std::string vmFolder;

    // Windows 9x: Logo=0 в MSDOS.SYS перед загрузкой с диска (vm.cfg win9xLogoFix=0 — не трогать)
    bool win9xLogoFix = true;

    // своя картинка логотипа (BMP 24/32 бит) вместо встроенной
    std::string logoImage;

    // Dimobox Core: ширина экрана файлового менеджера и текстовый режим при старте
    uint32_t guiWidth = 800;

    // высота своего разрешения оболочки; 0 — по стандартному списку от guiWidth
    uint32_t guiHeight = 0;
    std::string textMode = "80x25";

    // три устройства загрузки по порядку
    void BootSequence(std::string out[3]) const;
};


// IBM PC/AT-совместимая машина: процессор PcCpu, ОЗУ, порты и устройства, BIOS (HLE).
//
// Физическая память:
//   0x00000..0x9FFFF  ОЗУ (640 КБ), 0x9FC00 — EBDA
//   0xA0000..0xBFFFF  видеопамять VGA (текст B8000, режим 13h A0000)
//   0xC0000..0xEFFFF  пусто (FF), запись игнорируется
//   0xF0000..0xFFFFF  ПЗУ BIOS
//   0x100000..        расширенная память до ramMb
class PcMachine
{

public:

    explicit PcMachine(const PcConfig& config);

    ~PcMachine();

    PcMachine(const PcMachine&) = delete;

    PcMachine& operator=(const PcMachine&) = delete;


    // ---- память ----

    // ОЗУ гостя: calloc — страницы получают память только при первом обращении (до 3 ГБ)
    // память резервируется целиком, страницы выделяются хостом при первом обращении
    struct FreeDeleter { void operator()(uint8_t* p) const; };

    std::unique_ptr<uint8_t, FreeDeleter> memory;

    // видеопамять VESA: линейный буфер кадра по адресу LfbBase и окно-банк в A0000
    std::vector<uint8_t, PageAllocator<uint8_t>> vram;

    static const uint32_t LfbBase = 0xE0000000;

    uint8_t* ram = nullptr;

    // общая папка на ходу: диск уже открыт (OpenSharedFolder, поток интерфейса), машина подключает его к каналу IDE
    // между порциями команд, служба гостевых дополнений просит Windows пересмотреть устройства (команда порта 44420003)
    void QueueShared(const std::string& folder, std::unique_ptr<PcImageFormat> disk);
    std::atomic<bool> sharedAttachPending{ false };
    std::atomic<bool> sharedRescan{ false };
    bool SharedAttached() const { return sharedReady; }

    // ОЗУ ниже 4 ГБ (до 3 ГБ: выше — видеопамять и устройства)
    uint32_t ramSize = 0;

    // ОЗУ выше 4 ГБ (с адреса 100000000h, видно через PAE); лежит в memory сразу за ramSize
    uint64_t highSize = 0;

    uint64_t TotalRam() const { return (uint64_t)ramSize + highSize; }

    uint8_t* HighPtr(uint64_t a) const
    {
        uint64_t off = a - 0x100000000ull;

        return off < highSize ? ram + ramSize + off : nullptr;
    }

    uint32_t a20Mask = 0xFFFFFFFF;

    bool IsFast(uint32_t a) const { return a < ramSize && (a - 0xA0000u) >= 0x60000u; }

    uint8_t ReadPhysSlow(uint32_t a);

    // страница линейного буфера кадра, доступная напрямую (nullptr — только медленным путём)
    uint8_t* DirectVram(uint32_t page);

    void WritePhysSlow(uint32_t a, uint8_t v);

    bool A20() const { return a20Mask == 0xFFFFFFFF; }

    void SetA20(bool on);


    // ---- порты ----

    uint32_t IoRead(uint16_t port, int bytes);

    // отладка (dimocli): обращения к портам и к страницам MMIO (номер страницы & FFFFh)
    uint32_t ioCount[65536] = {};
    uint32_t mmioCount[65536] = {};

    void IoWrite(uint16_t port, uint32_t value, int bytes);


    // ---- прерывания ----

    // прерывание ждёт процессор i: от его локального APIC или (только BSP) от 8259, если APIC его пропускает
    bool IrqPending(int i = 0) const
    {
        return i == 0 ? (lapic.Pending() || (pic.Pending() && lapic.PicRouted())) : lapics[i]->Pending();
    }

    // вектор прерывания для процессора i; -1 — запрос уже снят (другой поток поднял TPR, SMP)
    int AcknowledgeIrq(int i = 0);

    void RaiseIrq(int irq) { DevLock lock(*this); pic.RaiseIrq(irq); ioapic.Raise(irq); }

    // регистры APIC и I/O APIC (FEC00000h, FEE00000h) по 32 бита; false — адрес не их
    bool MmioRead32(uint32_t a, uint32_t& value);

    bool MmioWrite32(uint32_t a, uint32_t value);

    // адрес регистров HD Audio (BAR0 устройства 00:05.0), 0 — нет
    uint32_t HdaBase() { return config.hda ? pci.Bar(0x28, 0) & ~(PcHda::Size - 1) : 0; }

    // выключение из гостя (ACPI S5)
    std::atomic<bool> powerOffRequested{ false };

    void Hle(uint8_t vector) { bios.Hle(vector); }

    void RequestReset() { if (resetHook && !resetRequested) resetHook(*this); resetRequested = true; }

    // отладка (dimocli): вызывается в момент запроса перезагрузки — снять кадр (синий экран), регистры
    void (*resetHook)(PcMachine&) = nullptr;

    // ---- снимки состояния (PcSnapshot.cpp) ----

    // запрос из окна: 1 — сохранить, 2 — восстановить, 3 — приостановить (снимок без копий дисков; папка snapshotDir); выполняет поток машины
    std::atomic<int> snapshotCommand{ 0 };

    // 4 — приостановка «в фоне» (Android свернули): как 3, но машина ждёт, пока suspendHold не снимут, и продолжает
    // работу (снимок к этому моменту окно уже удалило — диск дальше меняется); выход без снятия — как после 3
    std::atomic<bool> suspendHold{ false };

    // желаемый размер экрана гостя (окно ПК или экран телефона) — для гостевых дополнений через служебный порт; 0 — нет
    std::atomic<int> desiredWidth{ 0 };
    std::atomic<int> desiredHeight{ 0 };

    // 1 — готово, -1 — ошибка (текст в snapshotError)
    std::atomic<int> snapshotResult{ 0 };

    std::string snapshotDir;
    std::string snapshotError;

    // disks = false — без копий дисков («приостановка»: восстановить можно, только пока образы дисков не менялись)
    bool SaveState(const std::string& dir, std::string& error, bool disks = true);

    bool LoadState(const std::string& dir, std::string& error);

    // снимок: процессоры кроме первого (SMP)
    void SnapshotAps(PcState& s);


    // ---- работа ----

    // сброс, POST и загрузка с первого доступного диска
    void PowerOn();

    // исполнить порцию инструкций и обновить устройства; false — процессор ждёт прерывания
    bool RunSlice(int instructions);

    // поток машины: крутит RunSlice, пока running == true
    void ThreadMain(std::atomic<bool>& running);

    void UpdateDevices();

    // скан-коды набора 1 из окна
    // COM1: локальный журнал гостя, до 16 КиБ.
    std::string SerialLog();
    void ResetSerial();
    void SnapshotSerial(PcState& state);

    void PressKeys(const uint8_t* codes, int count) { kbc.PushScancodes(codes, count); }

    // мышь из окна (dy > 0 — вверх)
    void MoveMouse(int dx, int dy, int wheel, uint8_t buttons) { kbc.MoveMouse(dx, dy, wheel, buttons); }

    void FlushDisks();

    // смена дискеты и CD на ходу (из любого потока); пустая строка — извлечь
    void ChangeMedia(const std::string& floppyPath, const std::string& cdPath);

    // применить отложенную смену носителей (зовётся циклом машины; public — для тестов)
    void ApplyMedia();

    // пауза: поток машины не исполняет инструкции
    std::atomic<bool> paused{ false };

    // скорость за последнюю секунду (миллионы инструкций в секунду), для заголовка окна
    std::atomic<double> mips{ 0.0 };


    PcConfig config;

    // Per-power-on, host-only. A guest has no portable "desktop ready" signal.
    // Limit acceleration by guest work rather than host speed or paused time.
    struct BootHleStats
    {
        uint64_t copyBytes = 0, fillBytes = 0, scanBytes = 0, pioBytes = 0;
    } bootHleStats;
    static constexpr uint64_t BootHleBudget = 32'000'000'000ull;
    uint64_t bootHleStart = 0;
    bool bootHleArmed = false;
#if defined(__ANDROID__)
    // Sampled by the CPU thread. The UI must not read live CPU registers.
    std::atomic<bool> showBootHle{false};
#endif
    bool BootHleActive() const
    {
        return bootHleArmed && cpuCount == 1 && !hv &&
            cpu.instructions - bootHleStart < BootHleBudget;
    }

    // ---- SMP (config.cpus > 1, PcSmp.cpp) ----

    static const int MaxCpus = 4;

    // процессоров гостя (1 — как раньше: без блокировок и сообщений)
    int cpuCount = 1;

    // процессоры и их LAPIC по номерам: [0] — cpu и lapic, [1..] — aps[i]
    PcCpu* cpus[MaxCpus] = {};
    PcLapic* lapics[MaxCpus] = {};

    // общая блокировка устройств: порты, MMIO, LAPIC/IOAPIC, UpdateDevices (только при cpuCount > 1)
    std::recursive_mutex devLock;

private:
    struct SerialRegisters
    {
        uint8_t dll = 1, dlm = 0, ier = 0, lcr = 0, mcr = 0, scratch = 0;
        uint8_t rx = 0, rxReady = 0, txPending = 1;
    } serial;
    std::mutex serialLock;
    std::deque<char> serialText;
    uint8_t SerialRead(unsigned reg);
    void SerialWrite(unsigned reg, uint8_t value);
    uint8_t SerialInterrupt() const;

public:

    struct DevLock
    {
        PcMachine& m;
        bool on;

        explicit DevLock(PcMachine& machine) : m(machine), on(machine.cpuCount > 1) { if (on) m.devLock.lock(); }
        ~DevLock() { if (on) m.devLock.unlock(); }
    };

    // номер процессора, чей поток сейчас работает (0 — поток BSP и все остальные потоки)
    static int CurIndex();
    PcCpu& CurCpu() { return *cpus[CurIndex()]; }

    // доставка прерывания локальным APIC: dest — поле назначения (ID или логическая маска), mode — режим доставки
    // (0 фиксированное, 1 lowest priority, 4 NMI, 5 INIT, 6 SIPI), shorthand — 0 по dest, 1 себе, 2 всем, 3 всем, кроме себя
    void ApicDeliver(int from, uint8_t dest, bool logical, int mode, uint8_t vector, bool level, int shorthand);

    // отладка: IPI по режимам доставки (0..7) и сколько из них нашли адресата; последний INIT/SIPI (dest, shorthand)
    std::atomic<uint32_t> ipiModes[8] = {};
    std::atomic<uint32_t> ipiHit[8] = {};
    std::atomic<uint32_t> ipiLast{ 0 };

    // другой процессор должен посмотреть на прерывания и сообщения: выйти из блоков JIT, проснуться с HLT
    void WakeCpu(int i);

    // процессор me запущен по SIPI: всем — барьеры памяти с этого момента (PcCpu::smpLive)
    void SmpGoLive(int me);

    // память изменена в обход процессоров (DMA, BIOS): блоки JIT на этих страницах — у всех процессоров
    void CodeWritten(uint64_t address, uint32_t length);

    // всем процессорам: забыть кэш страниц хоста / сбросить TLB
    void FlushHostAll();
    void FlushTlbAll();

    // у процессора owner появились (on) или пропали блоки JIT на физической странице page — сказать остальным
    void SmpCodePage(int owner, uint32_t page, bool on);

    // потоки процессоров 1..: ждут SIPI, крутят Run порциями (или VT-x), на HLT спят до прерывания
    std::thread apThreads[MaxCpus];
    std::atomic<bool> apRun{ false };
    std::atomic<bool> apHold{ false };
    std::atomic<bool> apParked[MaxCpus] = {};
    std::atomic<uint32_t> apWake[MaxCpus] = {};     // WakeCpu: счётчик «есть новость» (сон AP на HLT под VT-x)

    // сон BSP на HLT при нескольких процессорах: межпроцессорное прерывание будит сразу (сон по таймеру Windows —
    // 1–2 мс, а отправитель IPI крутится в ожидании ответа: при загрузке Windows это тысячи раз)
    std::mutex bspMutex;
    std::condition_variable bspCv;
    std::mutex apMutex;
    std::condition_variable apCv;

    void StartAps();
    void StopAps();

    // остановить AP на границе порции (сброс машины, снимок) и отпустить
    void HoldAps();
    void ReleaseAps();

    void ApMain(int index);

    PcCpu cpu;
    PcPic pic;
    PcPit pit;
    PcKbc kbc;
    PcCmos cmos;
    PcVga vga;
    PcAta ata;      // первичный канал: жёсткий диск
    PcAta ata2;     // вторичный канал: CD-ROM
    PcPci pci;      // шина PCI: 440FX, PIIX3
    PcAcpiPm acpiPm;
    PcLapic lapic;

    // процессор 1.. и его LAPIC — в одном объекте: JIT читает TPR по смещению от PcCpu (int32)
    struct ApUnit
    {
        PcCpu cpu;
        PcLapic lapic;

        explicit ApUnit(PcMachine& machine) : cpu(machine), lapic(machine) {}
    };

    std::unique_ptr<ApUnit> aps[MaxCpus];
    PcIoApic ioapic;
    PcHpet hpet;
    PcFwCfg fwcfg;
    PcAhci ahci;
    PcScsi scsi;
    std::array<PcDisk, 7> scsiDisks;
    std::array<PcCdrom, 7> scsiCds;
    PcSb16 sb16;
    std::unique_ptr<PcModem> modem;
    PcNe2000 net;

    // вторая сетевая карта (config.nic2), своя NAT-сеть
    PcNe2000 net2;
    PcHda hda;
    PcAc97 ac97;
    PcEhci usb;

    // состояние сенсорного экрана и акселерометра (nullptr — выключены)
    std::shared_ptr<UsbInputState> usbInput;
    int touchId = 0;

    // подключить/отключить сенсорный экран и акселерометр на ходу (вызывать под общей блокировкой интерфейса);
    // false — нет контроллера USB или свободного порта
    bool SetTouch(bool on);
    PcCirrus cirrus{ *this };
    PcVoodoo voodoo{ *this };
    PcVirtioGpu virtioGpu{ *this };
    PcVmsvga vmsvga{ *this };

    // своя видеокарта Dimobox GPU (vga=dimobox)
    PcDimoboxGpu dgpu{ *this };

    // окно A0000 показывает банк видеопамяти VESA. Включённый VMware SVGA сюда не относится: его кадр — только
    // в линейной памяти, а окно остаётся за VGA (мини-драйвер Win9x грузит через него шрифт для окна DOS)
    bool VbeWindow() const { return vga.vbe.enabled && !vmsvga.SvgaOn() && !dgpu.On(); }
    bool VmwareDevice() const { return vmsvga.enabled; }

    // BAR0 virtio-gpu (ОС может перенести)
    // BAR ещё не назначен (0) — несуществующий адрес, чтобы не перехватить ОЗУ с нуля
    uint32_t VirtioGpuBase() { uint32_t b = pci.Bar(PcVirtioGpu::Devfn, 0) & ~0xFu; return b && b != 0xFFFFFFF0u ? b : 0xEFFF0000u; }

    // память гостя для устройств с DMA (AHCI): по физическим адресам
    void MemRead(uint64_t address, void* data, size_t bytes);

    void MemWrite(uint64_t address, const void* data, size_t bytes);

    // канал DMA 8237 (0..3 — 8 бит, 5..7 — 16 бит): bytes байт из памяти
    void DmaTransfer(int channel, uint8_t* data, uint32_t bytes);

    // линейный буфер кадра (BAR0 VGA; ОС может перенести)
    uint32_t lfb = LfbBase;

    // порты bus master IDE (BAR4 PIIX4): 0 — выключено
    uint16_t bmBase = 0;

    // образ UEFI под 4 ГБ
    std::vector<uint8_t> flash;

    // Образ прошивки неизменяем между сбросами машины.
    const uint8_t* FirmwarePtr(uint32_t address) const
    {
        const uint32_t base = 0u - (uint32_t)flash.size();
        return !flash.empty() && address >= base ? flash.data() + (address - base) : nullptr;
    }
    PcBios bios;

    PcDisk floppy[2];
    PcDisk hdd[2];

    // USB-флешка телефона (Android, свой драйвер USB Mass Storage — PcUsbDisk): жёсткий диск на первичном канале IDE
    // (ведомый; в режиме AHCI — ведущий); в BIOS — диск после C: или 80h, если загрузка идёт с неё
    PcDisk usbDisk;
    // подключить до включения машины; writable = false — запись гостя остаётся в памяти, флешка не меняется
    bool AttachUsbDisk(std::unique_ptr<PcImageFormat> disk, const std::string& name, bool writable);

    // общая папка подключена как hdd[1]; синхронизация на компьютер — в потоке машины
    bool sharedReady = false;
    bool sharedOnPrimary = false;
    void ConnectShared(bool preferPrimary);
    // собрать диск общей папки и подключить (поток машины, перед включением)
    void AttachShared();
    std::atomic<bool> sharedSyncRequest{ false };
    std::atomic<int> sharedSyncCount{ 0 };
    uint32_t sharedSyncedWrites = 0;
    std::chrono::steady_clock::time_point sharedLastCheck;
    std::mutex sharedQueueLock;
    std::unique_ptr<PcImageFormat> sharedQueued;
    std::string sharedQueuedFolder;
    PcCdrom cdrom;

    // эмуляция дискеты при загрузке с CD (El Torito)
    PcDisk bootFloppy;

    // динамик PC (порт 61h + канал 2 таймера); может быть nullptr
    SoundDevice* speaker = nullptr;

    // Громкость всей ВМ из оболочки; хранится и при недоступном звуковом устройстве.
    int audioVolumePercent = 100;

    // последний код POST (порт 80h)
    uint8_t postCode = 0;

    std::atomic<bool> resetRequested{ false };

    // аппаратная виртуализация: работает — hv; иначе причина в hyperStatus («VT-x» — работает)
    std::unique_ptr<PcHyper> hv;

    // SMP с VT-x: виртуальные процессоры 1.. (в разделе hv); работают в потоках AP
    std::unique_ptr<PcHyper> apHv[MaxCpus];

    // все гипервизоры: регистры -> PcCpu и обратно (снимок, сброс, переход на JIT); процессоры 1.. должны стоять
    void HvSaveAll();
    void HvLoadAll();

    // выключить VT-x у всех процессоров (сбой одного из них): дальше JIT с того же состояния
    void HvDropAll(const std::string& why);
    std::string hyperStatus;

    // для окна: гость сейчас на аппаратной виртуализации
    std::atomic<bool> hvOn{ false };
    std::atomic<bool> hvDrop{ false };

    // энергосбережение: доля времени, которую процессор гостя может работать (100 — без ограничения, 25..99)
    std::atomic<int> speedLimit{ 100 };
    std::atomic<uint64_t> warpedNs{ 0 };      // сколько времени гостя «пропущено» на HLT при загрузке (dimocli)

    friend class PcHyper;

    // сообщения для окна (имя дискеты, ошибки загрузки)
    std::string status;

    // часы ВМ: часы хоста плюс config.timeOffset
    std::time_t GuestTime() const { return std::time(nullptr) + (std::time_t)config.timeOffset; }

    void SetGuestTime(std::time_t t) { config.timeOffset = (long long)(t - std::time(nullptr)); }

    // сторонний BIOS: ПЗУ размером romSize в конце первого мегабайта и под 4 ГБ
    bool externalBios = false;

    uint32_t romSize = 0x10000;

    // ловушки HLE разрешены по этому линейному адресу (ПЗУ Dimobox или VGA option ROM)
    bool HleAllowed(uint32_t lin) const
    {
        return (lin >= 0xC0000 && lin < 0xC8000) || (!externalBios && lin >= 0xF0000 && lin < 0x100000);
    }


private:

    uint8_t port61 = 0;

    uint8_t port92 = 0;

    // DMA 8237: регистры адреса и счётчика (с триггером байтов), страницы, режимы
    uint16_t dmaWord[16] = {};
    uint16_t dmaCur[16] = {};
    uint8_t dmaMode[8] = {};
    uint8_t dmaMasked = 0xFF;
    uint8_t dmaStatus[2] = {};

    // регистры Bochs DISPI (порты 1CEh/1CFh)
    uint16_t dispiIndex = 0;
    uint16_t dispi[16] = {};

    uint16_t DispiRead();

    void DispiWrite(uint16_t value);

    // базы устройств из регистров PCI
    void SyncPci();

    bool LoadUefi();
    uint8_t dmaPage[16] = {};
    uint8_t dmaMisc[2][16] = {};
    bool dmaFlip[2] = {};

    uint8_t DmaRead(uint16_t port);

    void DmaWrite(uint16_t port, uint8_t v);

    bool LoadExternalBios();

    void UpdateSpeaker();

    std::mutex mediaMutex;
    bool mediaPending = false;
    std::string pendingFloppy;
    std::string pendingCd;
};
