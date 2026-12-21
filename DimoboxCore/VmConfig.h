#pragma once

#include <string>
#include <array>


// Настройки виртуальной машины. Хранятся в папке ВМ:
//   vm.cfg      — параметры (ниже), текст key=value
//   bios.cfg    — порядок загрузки дисков (его меняет SETUP по Del)
//   DimoboxOS.dmb — системный образ по умолчанию
// Эмулятор запускается как DimoboxCore.exe --vm <папка>.
// Этот модуль не зависит от SDL и VGA: им пользуется и эмулятор, и менеджер ВМ.

struct VmConfig
{
    // имя в списке ВМ (UTF-8)
    std::string name = "New VM";

    // название системы из шаблона: для значка машины в менеджере
    std::string icon;

    // оперативная память для POST и отображения; допустимо 16..512 МБ
    unsigned int ramMb = 512;

    // видеопамять: сохраняется и показывается; графические режимы её пока не используют
    unsigned int vramMb = 16;

    // тип машины: "dimobox" — DimoboxOS (свой процессор), "pc" — IBM PC-совместимая (x86)
    std::string machine = "dimobox";

    // PC: образы дисков относительно папки ВМ (пусто — нет диска)
    std::string floppy;

    std::string hdd;

    // PC: образ CD/DVD (.iso), пусто — привод без диска
    std::string cdrom;

    // PC: общая папка компьютера (диск D: в машине), пусто — нет
    std::string shared;

    // PC: сетевая карта — "rtl8139" или "ne2000"
    std::string nic = "rtl8139";

    // PC: вторая сетевая карта — "" (нет), "rtl8139" или "e1000"
    std::string nic2;

    // PC: видеокарта — "std" (Bochs VBE), "cirrus" (Cirrus Logic GD5446: драйверы Windows 95/98/ME/2000/XP)
    // или "virtio" (VGA + virtio-gpu: Linux, современные системы), "vmsvga"/"vmsvga3d"/"vboxsvga" (VMware SVGA II),
    // "dimobox" (своя видеокарта Dimobox GPU: VGA + кольцо команд 2D, позже 3D)
    std::string vga = "std";

    // PC: первое загрузочное устройство — "floppy", "hdd" или "cd"
    std::string boot = "hdd";

    // звук (динамик PC и звук DimoboxOS)
    bool audio = true;

    // PC, BIOS Setup: полный порядок загрузки "hdd,cd,floppy" (пусто — от boot)
    std::string bootOrder;

    // PC: сдвиг часов ВМ от часов хоста, секунды
    long long timeOffset = 0;

    // PC: Secure Boot и зарегистрированные хэши загрузчиков через запятую
    bool secureBoot = false;
    std::string secureDb;

    // PC: режим контроллера дисков "ide" или "ahci"
    std::string sataMode = "ide";

    // Машина ISA: без PCI, ACPI и современных PCI-устройств; IDE, VGA, SB16 и NE2000 остаются.
    bool isaOnly = false;

    bool scsi = false;
    std::array<std::string, 7> scsiImages;
    std::array<bool, 7> scsiCd{};

    // PC: сторонний образ BIOS (.rom/.bin 64/128/256 КБ), пусто — встроенный
    std::string biosRom;

    // PC: логотип при загрузке (или текстовый POST), пауза логотипа, Num Lock
    bool showLogo = true;
    unsigned int logoMs = 2000;
    bool numLock = true;

    // PC: строки CRT поверх экрана гостя (эффект старого монитора)
    bool crt = false;

    // PC: CPUID сообщает SSE/SSE2 (экспериментально); своя картинка логотипа (.bmp)
    bool sse = true;

    // JIT: перевод 32-битного кода в машинный код хоста (0 — только интерпретатор)
    bool jit = true;

    // экстремальная скорость: реже опрос устройств, кадр 30 Гц, JIT всегда включён
    bool turbo = false;
    bool fastMode = false;
    bool bootHle = false;

    // звуковая карта AC'97 (Windows XP — драйвер встроен)
    bool ac97 = true;
    bool hwAccel = true;    // аппаратная виртуализация (Windows Hypervisor Platform)

    // Windows 9x: перед загрузкой дописать Logo=0 в MSDOS.SYS (с анимированным логотипом экран после него чёрный)
    bool win9xLogoFix = true;

    // PC: таблицы ACPI и APIC (Windows Vista и новее без них не запускаются)
    bool acpi = true;
    bool hpetEnabled = true, tscEnabled = true, multiThread = true;

    // PC: процессор x86-64
    bool x64 = true;

    // PC: PAE и NX у 32-битного процессора (у x86-64 есть всегда); I/O APIC в таблицах ACPI
    bool pae = true;
    bool ioapic = true;

    // PC: предел нагрузки процессора хоста, % (как «Execution Cap» VirtualBox): 25..100
    unsigned int cpuLimit = 100;

    // число процессоров гостя (1 или 2; 2 — SMP, каждый процессор в своём потоке хоста)
    unsigned int cpus = 1;

    // PC: прошивка "bios" | "rom" (biosRom) | "uefi" (uefiImage — образ OVMF .fd)
    std::string firmware = "bios";
    std::string uefiImage;

    // PC: Sound Blaster 16 + AdLib; сеть NE2000 (NAT)
    bool sound = true;

    // PC: 3dfx Voodoo Graphics (3D для игр Windows 95/98, Glide/Direct3D) — вторая карта рядом с VGA
    bool voodoo = false;

    // Intel HD Audio (Windows Vista/7/8/10, Linux)
    bool hda = true;

    // USB 2.0 EHCI для проброса устройств (по умолчанию включён)
    bool usb = true;

    // USB-сенсорный экран и акселерометр при запуске (включаются и на ходу)
    bool touch = false;
    bool modem = false;
    bool network = true;
    std::string networkMode = "user";
    std::string dnsServer;
    std::string hostForward;
    std::string forwardBind = "127.0.0.1";
    std::string tapAdapter;
    std::string logoImage;

    // PC: разрешение графической оболочки и текстовый режим Dimobox Core ("80x25", "132x50"...)
    unsigned int guiWidth = 800;

    // своё разрешение оболочки: guiWidth x guiHeight (0 — стандартное)
    unsigned int guiHeight = 0;
    std::string textMode = "80x25";

    bool IsPc() const { return machine == "pc"; }


    // допустимые значения для выпадающих списков
    static const unsigned int RamChoices[];
    static const unsigned int RamChoiceCount;

    static const unsigned int VramChoices[];
    static const unsigned int VramChoiceCount;


    // пустая строка — настройки корректны; иначе текст ошибки для пользователя
    std::string Validate() const;

    // false, если файла нет или он не читается (тогда вызывающий берёт значения по умолчанию)
    static bool Load(
        const std::string& file,
        VmConfig& out
    );

    bool Save(
        const std::string& file
    ) const;
};


// Открывает папку ВМ: делает её текущей (там лежат bios.cfg и образы) и читает vm.cfg.
// Без vm.cfg берутся значения по умолчанию. false — папки нет.
bool OpenVm(
    const std::string& folder,
    VmConfig& config
);


// Создаёт папку ВМ: vm.cfg, bios.cfg с одним образом DimoboxOS.dmb и пустой
// образ DimoboxOS.dmb, если его ещё нет. false — если папку или файлы создать нельзя.
bool CreateVmFolder(
    const std::string& folder,
    const VmConfig& config
);
