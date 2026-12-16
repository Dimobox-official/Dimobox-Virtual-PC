#include "PcBios.h"
#include "PcState.h"
#include "PcMachine.h"
#include "PcShell.h"
#include "PcGui.h"
#include "VmConfig.h"
#include "PcBootLogo.h"
#include "PcFont.h"
#include "Lang.h"

#include <chrono>
#include <filesystem>
#include <ctime>
#include <cstdio>
#include <algorithm>
#include <cstring>


// Экраны BIOS PC-машины: логотип загрузки, «нет загрузочного диска», BIOS Setup.
// Работают в цикле ПЗУ F000:2200 (STI; ловушка F1h; JMP), поэтому клавиатура и таймер
// идут обычным путём через IRQ, а экран обновляется на каждом тике.


namespace
{

    uint64_t NowMs()
    {
        using namespace std::chrono;

        return (uint64_t)duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
    }


    std::string FileName(const std::string& path)
    {
        size_t slash = path.find_last_of("\\/");

        return slash == std::string::npos ? path : path.substr(slash + 1);
    }


    // большие буквы логотипа: 5 строк по 5 точек
    const char* const LogoFont[7][5] =
    {
        { "#### ", "#   #", "#   #", "#   #", "#### " },     // D
        { "#####", "  #  ", "  #  ", "  #  ", "#####" },     // I
        { "#   #", "## ##", "# # #", "#   #", "#   #" },     // M
        { " ### ", "#   #", "#   #", "#   #", " ### " },     // O
        { "#### ", "#   #", "#### ", "#   #", "#### " },     // B
        { " ### ", "#   #", "#   #", "#   #", " ### " },     // O
        { "#   #", " # # ", "  #  ", " # # ", "#   #" },     // X
    };

    const uint8_t LogoColors[7] = { 0x09, 0x0B, 0x0B, 0x0F, 0x0B, 0x0B, 0x09 };

    const char* BootNames[3] = { "Floppy", "Hard disk", "CD/DVD" };

    const char* BootKeys[3] = { "floppy", "hdd", "cd" };

    std::string DiskText(PcDisk& d);

}



PcBios::PcBios(PcMachine& machine)
    : m(machine)
{
    shell = new PcCoreShell(machine, *this);
    gui = new PcCoreGui(machine, *this, *shell);
}


PcBios::~PcBios()
{
    delete setupConfig;
    delete gui;
    delete shell;
}


bool PcBios::TakeKey(uint16_t& key)
{
    if (!PeekKey(key))
    {
        return false;
    }

    PopKey();

    return true;
}


void PcBios::ClearScreen(uint8_t attr)
{
    SetVideoMode(3, true);

    for (uint32_t i = 0; i < 80 * 25; i++)
    {
        m.ram[0xB8000 + i * 2] = ' ';
        m.ram[0xB8000 + i * 2 + 1] = attr;
    }

    SetCursor(0, 0, 0);
}


void PcBios::WriteAt(int row, int col, const std::string& text, uint8_t attr)
{
    // строка целиком из таблицы перевода — в кодах шрифта экрана; иначе как есть (байты CP437: рамки, стрелки)
    const char* translated = Lang::Tr(text.c_str());
    std::string shown = translated == text.c_str() ? text : Lang::ToScreen(translated);

    // составная строка с переведёнными частями: кириллица UTF-8 (D0h/D1h + 80h..BFh) — тоже в коды шрифта
    if (translated == text.c_str())
    {
        for (size_t i = 0; i + 1 < text.size(); i++)
        {
            uint8_t a = (uint8_t)text[i];
            uint8_t b = (uint8_t)text[i + 1];

            if ((a == 0xD0 || a == 0xD1) && b >= 0x80 && b <= 0xBF)
            {
                shown = Lang::ToScreen(text);
                break;
            }
        }
    }

    for (size_t i = 0; i < shown.size() && col + (int)i < 80; i++)
    {
        uint32_t a = 0xB8000 + (uint32_t)(row * 80 + col + (int)i) * 2;

        m.ram[a] = (uint8_t)shown[i];
        m.ram[a + 1] = attr;
    }
}


void PcBios::WriteUi(int row, int col, const std::string& utf8, uint8_t attr)
{
    std::string shown = Lang::ToScreen(utf8);

    for (size_t i = 0; i < shown.size() && col + (int)i < 80; i++)
    {
        uint32_t a = 0xB8000 + (uint32_t)(row * 80 + col + (int)i) * 2;

        m.ram[a] = (uint8_t)shown[i];
        m.ram[a + 1] = attr;
    }
}


void PcBios::StartApplet(Applet next, bool reset)
{
    if (applet == Applet::Setup && next != Applet::Setup)
    {
        SetupMouseEnable(false);
    }

    applet = next;
    appletStartMs = NowMs();

    if (next == Applet::None)
    {
        return;
    }

    PcCpu& c = Cpu();

    c.LoadSegReal(PcCpu::CS, 0xF000);
    c.LoadSegReal(PcCpu::DS, 0x0000);
    c.LoadSegReal(PcCpu::ES, 0x0000);
    c.LoadSegReal(PcCpu::SS, 0x0000);
    c.r[PcCpu::ESP] = 0x7C00;
    c.eip = AppletLoop;
    c.eflags = 0x202;
    c.halted = false;

    switch (next)
    {
    case Applet::Logo:
        DrawLogo();
        break;

    case Applet::NoBoot:
        DrawNoBoot();
        break;

    case Applet::Setup:
        setupTab = 0;
        setupItem = 0;
        setupMessage.clear();
        SetupMouseEnable(true);

        if (!setupConfig)
        {
            setupConfig = new PcConfig();
        }

        *setupConfig = m.config;
        DrawSetup();
        break;

    case Applet::Shell:
        if (reset)
        {
            shell->Start();
        }
        break;

    case Applet::Gui:
        gui->Start();
        break;

    default:
        break;
    }

    // экраны BIOS и консоль Dimobox Core на русском и украинском — шрифт с кириллицей
    // (гостевая система при загрузке получает обычный CP437: SetVideoMode грузит его заново)
    if (Lang::NeedsCyrillic() && m.vga.mode <= 7 && (next == Applet::NoBoot || next == Applet::Setup || next == Applet::Shell))
    {
        int height = m.vga.charHeight;

        m.vga.LoadFont(Lang::ScreenFont(height), height, 0, 256, 0);
    }
}


void PcBios::AppletTick()
{
    switch (applet)
    {
    case Applet::Logo:
        LogoTick();
        return;

    case Applet::NoBoot:
        NoBootTick();
        return;

    case Applet::Setup:
        SetupTick();
        return;

    case Applet::Shell:
        shell->Tick();
        return;

    case Applet::Gui:
        gui->Tick();
        return;

    default:
        StartApplet(Applet::NoBoot);
        return;
    }
}


void PcBios::ShellService(uint8_t vector)
{
    shell->Service(vector);
}


void PcBios::ProceedBoot()
{
    if (applet == Applet::Setup)
    {
        SetupMouseEnable(false);
    }

    // Явный режим внутренней ОС: рабочий стол без загрузчика на диске.
    if (m.config.bootOrder == "core")
    {
        StartApplet(Applet::Gui);
        return;
    }

    applet = Applet::None;

    SetVideoMode(3, true);

    if (!Boot())
    {
        StartApplet(Applet::NoBoot);
    }
}



// ============================================================
// Логотип
// ============================================================

void PcBios::DrawLogo()
{
    ClearScreen(0x07);

    // курсор не нужен
    m.vga.crtc[0x0A] |= 0x20;

    if (!m.config.showLogo)
    {
        // текстовый POST, как у классических BIOS
        WriteAt(0, 0, "Dimobox PC BIOS 2.0, (C) 2026 Dimobox", 0x0F);
        WriteAt(1, 0, "Processor: Dimobox x86 P6 family + x87 FPU", 0x07);
        WriteAt(3, 0, "Memory Test :", 0x07);
        WriteAt(5, 0, "IDE Primary Master   : " + DiskText(m.hdd[0]), 0x07);
        WriteAt(6, 0, std::string(m.sharedOnPrimary ? "IDE Primary Slave    : " : "IDE Secondary Slave  : ") + DiskText(m.hdd[1]), 0x07);
        WriteAt(7, 0, "IDE Secondary Master : " + (m.cdrom.IsOpen() ? "ATAPI CD/DVD " + FileName(m.cdrom.path) : std::string("ATAPI CD/DVD (empty)")), 0x07);
        WriteAt(8, 0, "Floppy A:            : " + (m.floppy[0].IsOpen() ? FileName(m.floppy[0].path) : std::string("empty")), 0x07);
        WriteAt(10, 0, std::string("Secure Boot          : ") + (m.config.secureBoot ? "Enabled" : "Disabled") +
            "     SATA mode: " + (m.config.sataMode == "ahci" ? "AHCI (IDE ports)" : "IDE"), 0x07);
        WriteAt(23, 0, "Press DEL to run Setup, F1 for Dimobox Core, F2 for File Manager, Enter to boot", 0x0E);
        return;
    }

    // графическая заставка VESA 640x480 (картинка из настроек или logo.bmp в папке ВМ)
    std::string image = m.config.logoImage;

    std::error_code ec;

    if (image.empty() && std::filesystem::exists("logo.bmp", ec))
    {
        image = "logo.bmp";
    }

    if (SetVesaMode(0x112))
    {
        PcBootLogo::Draw(m, image);
        return;
    }

    int left = (80 - 7 * 6) / 2;

    for (int letter = 0; letter < 7; letter++)
    {
        for (int row = 0; row < 5; row++)
        {
            std::string line = LogoFont[letter][row];

            for (int x = 0; x < 5; x++)
            {
                if (line[x] == '#')
                {
                    WriteAt(5 + row, left + letter * 6 + x, "\xDB", LogoColors[letter]);
                }
            }
        }
    }

    WriteAt(11, 31, "P C   E D I T I O N", 0x08);

    std::string about = "x86 P6-class CPU, x87 FPU, VGA + VESA, IDE, ATAPI CD, PS/2";

    WriteAt(13, (80 - (int)about.size()) / 2, about, 0x07);

    WriteAt(16, 19, "[" + std::string(40, '\xB0') + "]", 0x08);

    // какие диски подключены
    std::string disks = "RAM " + std::to_string(m.TotalRam() / (1024 * 1024)) + " MB";

    disks += m.hdd[0].IsOpen() ? "  |  C: " + std::to_string(m.hdd[0].sectors / 2048) + " MB" : "  |  C: none";
    disks += m.cdrom.IsOpen() ? "  |  CD: " + FileName(m.cdrom.path) : "  |  CD: empty";
    disks += m.floppy[0].IsOpen() ? "  |  A: " + FileName(m.floppy[0].path) : "  |  A: empty";

    if (disks.size() > 78)
    {
        disks = disks.substr(0, 78);
    }

    WriteAt(20, (80 - (int)disks.size()) / 2, disks, 0x07);

    std::string hint = "DEL: BIOS Setup    F1: Dimobox Core    F2: File Manager    Enter: boot now";

    WriteAt(23, (80 - (int)hint.size()) / 2, hint, 0x0E);
}


void PcBios::LogoTick()
{
    uint16_t key;

    while (TakeKey(key))
    {
        uint8_t scan = (uint8_t)(key >> 8);
        uint8_t ascii = (uint8_t)key;

        if (scan == 0x53)
        {
            StartApplet(Applet::Setup);
            return;
        }

        if (scan == 0x3B)
        {
            StartApplet(Applet::Shell);
            return;
        }

        if (scan == 0x3C)
        {
            StartApplet(Applet::Gui);
            return;
        }

        if (ascii == 13)
        {
            ProceedBoot();
            return;
        }
    }

    uint64_t elapsed = NowMs() - appletStartMs;
    uint64_t total = m.config.postDelayMs > 0 ? (uint64_t)m.config.postDelayMs : 1;

    int filled = (int)(elapsed * 40 / total);

    if (filled > 40)
    {
        filled = 40;
    }

    if (m.vga.vbe.enabled)
    {
        PcBootLogo::Progress(m, (double)elapsed / (double)total);
    }
    else if (m.config.showLogo)
    {
        WriteAt(16, 20, std::string(filled, '\xDB'), 0x0B);
    }
    else
    {
        uint64_t kb = m.TotalRam() / 1024 * (uint64_t)filled / 40;

        WriteAt(3, 14, std::to_string(kb) + "K" + (filled >= 40 ? " OK" : ""), 0x07);
    }

    if (elapsed >= total)
    {
        ProceedBoot();
        return;
    }

    Cpu().HleWait();
}



// ============================================================
// Нет загрузочного диска
// ============================================================

void PcBios::DrawNoBoot()
{
    ClearScreen(0x07);

    m.vga.crtc[0x0A] |= 0x20;

    WriteAt(1, 2, "Dimobox PC BIOS 2.0", 0x0F);
    WriteAt(3, 2, "Boot order:", 0x07);

    // устройства в порядке загрузки и почему с них не загрузиться
    std::string order[3];

    m.config.BootSequence(order);

    for (int i = 0; i < 3; i++)
    {
        // подпись устройства, выровненная по ширине (в символах, не в байтах UTF-8)
        auto label = [](const char* english)
        {
            std::string text = Lang::Tr(english);
            size_t chars = 0;

            for (unsigned char ch : text)
            {
                chars += (ch & 0xC0) != 0x80;
            }

            return text + std::string(chars < 18 ? 18 - chars : 1, ' ');
        };

        std::string line;

        if (order[i] == "hdd")
        {
            line = label("Hard disk C:") + (m.hdd[0].IsOpen() ? std::to_string(m.hdd[0].sectors / 2048) + " MB, " +
                Lang::Tr("no operating system") : std::string(Lang::Tr("not attached")));
        }
        else if (order[i] == "cd")
        {
            line = label("CD/DVD:") + (m.cdrom.IsOpen() ? FileName(m.cdrom.path) + ", " + Lang::Tr("not bootable") :
                std::string(Lang::Tr("empty")));
        }
        else
        {
            line = label("Floppy A:") + (m.floppy[0].IsOpen() ? FileName(m.floppy[0].path) + ", " + Lang::Tr("no boot sector") :
                std::string(Lang::Tr("empty")));
        }

        WriteUi(4 + i, 4, std::to_string(i + 1) + ". " + line, 0x07);
    }

    if (!secureViolation.empty())
    {
        WriteAt(9, 2, "Secure Boot Violation: the boot loader on " + secureViolation + " is not enrolled.", 0x4F);
        WriteAt(10, 2, "Enroll it in BIOS Setup -> Security, or disable Secure Boot.", 0x0C);
    }
    else
    {
        WriteAt(9, 2, "No bootable device.", 0x0C);
        WriteAt(10, 2, "Insert a boot disk or attach one in DimoboxManager -> Settings -> Storage.", 0x07);
    }

    WriteAt(13, 2, "F1     Enter Dimobox Core", 0x0E);
    WriteAt(14, 2, "DEL    Enter BIOS Setup", 0x0E);
    WriteAt(15, 2, "F2     Dimobox Core File Manager", 0x0E);
    WriteAt(16, 2, "Enter  Try to boot again", 0x0E);

    WriteAt(24, 2, "Ctrl+Alt+End: restart the machine", 0x08);
}


void PcBios::NoBootTick()
{
    uint16_t key;

    while (TakeKey(key))
    {
        uint8_t scan = (uint8_t)(key >> 8);
        uint8_t ascii = (uint8_t)key;

        if (scan == 0x3B)
        {
            StartApplet(Applet::Shell);
            return;
        }

        if (scan == 0x53)
        {
            StartApplet(Applet::Setup);
            return;
        }

        if (scan == 0x3C)
        {
            StartApplet(Applet::Gui);
            return;
        }

        if (ascii == 13 || ascii == ' ')
        {
            ProceedBoot();
            return;
        }
    }

    Cpu().HleWait();
}


// ============================================================
// BIOS Setup: вкладки Main / Advanced / Boot / Security / Exit
// ============================================================

namespace
{

    const char* const SetupTabs[5] = { "Main", "Advanced", "Boot", "Security", "Exit" };

    // строки Setup (id)
    enum
    {
        IdHour = 1, IdMinute, IdSecond, IdDay, IdMonth, IdYear,
        IdSata = 10, IdNumLock, IdLogo, IdDelay, IdAudio, IdAcpi, IdSse, IdSound, IdNetwork, IdFirmware, IdX64,
        IdBoot1 = 60, IdBoot2, IdBoot3, IdCore, IdFiles,
        IdSecure = 30, IdEnroll, IdClearKeys,
        IdSaveExit = 40, IdDiscard, IdDefaults, IdSaveReset,
    };


    std::string BootName(const std::string& key)
    {
        for (int i = 0; i < 3; i++)
        {
            if (key == BootKeys[i])
            {
                return BootNames[i];
            }
        }

        return key;
    }


    std::string Two(int v)
    {
        char text[8];

        std::snprintf(text, sizeof(text), "%02d", v);

        return text;
    }


    std::string DiskText(PcDisk& d)
    {
        if (!d.IsOpen())
        {
            return "[Not Detected]";
        }

        uint64_t mb = d.sectors / 2048;

        std::string size = mb >= 10240 ? std::to_string(mb / 1024) + " GB" : std::to_string(mb) + " MB";

        const char* kind = d.format == PcDisk::Format::Ddi ? "DDI" :
            (d.format == PcDisk::Format::Raw ? "IMG" : "VHD");

        return std::string(Lang::Tr("Hard Disk")) + " " + size + " (" + kind + (d.sectors > 0x0FFFFFFF ? ", LBA48)" : ")");
    }

}


std::vector<PcBios::SetupLine> PcBios::SetupLines()
{
    PcConfig& s = *setupConfig;

    std::vector<SetupLine> lines;

    auto info = [&](const std::string& label, const std::string& value)
    {
        lines.push_back({ 0, label, Lang::Tr(value.c_str()), "" });
    };

    auto item = [&](int id, const std::string& label, const std::string& value, const std::string& help)
    {
        lines.push_back({ id, label, "[" + std::string(Lang::Tr(value.c_str())) + "]", help });
    };

    auto onOff = [](bool v) { return std::string(v ? "Enabled" : "Disabled"); };

    switch (setupTab)
    {
    case 0:
    {
        std::time_t now = std::time(nullptr) + (std::time_t)s.timeOffset;
        std::tm t = {};

        localtime_s(&t, &now);

        info("BIOS Vendor", "Dimobox PC BIOS 2.0 (HLE)");
        info("Processor", s.cpu64 ? "Dimobox x86-64 (long mode), x87" : "Dimobox x86, P6 family, x87 FPU");
        info("Total Memory", std::to_string(m.TotalRam() / (1024 * 1024)) + " MB" + (m.highSize ? " (above 4 GB with PAE)" : ""));
        info("", "");

        const char* help = "+/- or Enter: change. PgUp/PgDn: by 10. The clock of this virtual machine only; the host clock is not changed.";

        item(IdHour, "System Time  Hour", Two(t.tm_hour), help);
        item(IdMinute, "             Minute", Two(t.tm_min), help);
        item(IdSecond, "             Second", Two(t.tm_sec), help);
        item(IdDay, "System Date  Day", Two(t.tm_mday), help);
        item(IdMonth, "             Month", Two(t.tm_mon + 1), help);
        item(IdYear, "             Year", std::to_string(t.tm_year + 1900), help);

        info("", "");
        info("IDE Primary Master", DiskText(m.hdd[0]));
        info(m.sharedOnPrimary ? "IDE Primary Slave" : "IDE Secondary Slave", DiskText(m.hdd[1]));
        info("IDE Secondary Master", m.cdrom.IsOpen() ? "ATAPI CD/DVD: " + FileName(m.cdrom.path) : "ATAPI CD/DVD (empty)");
        info("Floppy A:", m.floppy[0].IsOpen() ? FileName(m.floppy[0].path) : "[Empty]");
        break;
    }

    case 1:
        item(IdSata, "SATA Mode", s.sataMode == "ahci" ? "AHCI" : "IDE",
            "IDE: disk on ports 1F0h, every OS. AHCI: SATA controller ICH9 (Windows 7+, Linux); the CD stays on IDE. Takes effect after reset.");
        item(IdFirmware, "Firmware", s.firmware == "uefi" ? "UEFI" : (s.firmware == "rom" ? "BIOS ROM" : "Dimobox BIOS"),
            "Dimobox BIOS, an external BIOS ROM or UEFI (OVMF). Files are chosen in DimoboxManager. Takes effect after reset.");
        item(IdSound, "Sound Blaster 16", onOff(s.sound), "Sound Blaster 16 (220h, IRQ 5, DMA 1/5) and AdLib FM music.");
        item(IdNetwork, "Network (NE2000)", onOff(s.network), "NE2000/RTL8029 network card with NAT: the guest uses the internet of this computer.");
        item(IdNumLock, "Bootup NumLock State", s.numLock ? "On" : "Off", "Num Lock state after power on.");
        item(IdLogo, "Quiet Boot (logo)", onOff(s.showLogo), "Enabled: Dimobox logo. Disabled: text POST screen with devices.");
        item(IdDelay, "Logo / POST delay", std::to_string(s.postDelayMs / 1000) + "." + std::to_string(s.postDelayMs % 1000 / 100) + " s",
            "How long the logo waits for DEL, F1 or F2.");
        item(IdAudio, "PC Speaker", onOff(s.audio), "Beeps and melodies of the PC speaker.");
        item(IdAcpi, "ACPI + APIC", onOff(s.acpi),
            "ACPI tables, power management and APIC. Needed by Windows Vista, 7, 8, 10. Disable for old OSes if they fail. Takes effect after reset.");
        item(IdX64, "x86-64 (long mode)", onOff(s.cpu64), "64-bit CPU mode for Windows 7/10/11 x64 and Linux x64. 32-bit systems are not affected.");
        item(IdSse, "SSE / SSE2 in CPUID", onOff(s.cpuSse),
            "Experimental. Windows 8 and 10 require SSE2. The instruction set is not complete yet.");
        info("", "");
        info("Video", "VGA + VESA VBE 2.0, " + std::to_string(m.vram.size() / (1024 * 1024)) + " MB");
        info("Chipset", "440FX/PIIX3 PCI, APIC, ACPI PM, PIT, RTC, 8042");
        info("BIOS ROM", s.biosRom.empty() ? "built-in Dimobox BIOS" : FileName(s.biosRom));
        info("", "(BIOS ROM is chosen in DimoboxManager)");
        break;

    case 2:
    {
        std::string order[3];

        s.BootSequence(order);

        const char* help = "+/- or Enter: choose the device. Devices are tried in this order.";

        item(IdBoot1, "Boot Option #1", BootName(order[0]), help);
        item(IdBoot2, "Boot Option #2", BootName(order[1]), help);
        item(IdBoot3, "Boot Option #3", BootName(order[2]), help);
        info("", "");
        lines.push_back({ IdCore, "Enter Dimobox Core", "", "Command shell of Dimobox: files on all disks, programs." });
        lines.push_back({ IdFiles, "Open File Manager", "", "Graphical Dimobox Core: files, Notepad, Minesweeper, Console, Music." });
        break;
    }

    case 3:
    {
        size_t keys = 0;

        for (size_t p = 0; p < s.secureDb.size(); p += 17)
        {
            keys++;
        }

        item(IdSecure, "Secure Boot", onOff(s.secureBoot),
            "Enabled: only enrolled boot loaders start. A changed or unknown boot sector is refused (Secure Boot Violation).");
        info("Enrolled boot loaders", std::to_string(keys));
        info("System Mode", s.secureBoot ? "User (keys enforced)" : "Setup");
        info("", "");
        lines.push_back({ IdEnroll, "Enroll boot loaders of attached disks", "",
            "Remembers the boot code of the attached floppy, hard disk and CD as trusted." });
        lines.push_back({ IdClearKeys, "Clear all enrolled keys", "", "Forgets every enrolled boot loader." });
        info("", "");
        info("Note", "this is the BIOS (CSM) form of Secure Boot:");
        info("", "UEFI-signed loaders are not checked yet.");
        break;
    }

    default:
        lines.push_back({ IdSaveExit, "Save Changes and Exit", "", "Save to vm.cfg and boot." });
        lines.push_back({ IdDiscard, "Discard Changes and Exit", "", "Boot without saving." });
        lines.push_back({ IdSaveReset, "Save Changes and Reset", "", "Save to vm.cfg and restart the machine." });
        lines.push_back({ IdDefaults, "Load Setup Defaults", "", "Default values for all options (disks are kept)." });
        break;
    }

    return lines;
}


void PcBios::DrawSetup()
{
    setupCursorDrawn = false;

    ClearScreen(0x71);

    m.vga.crtc[0x0A] |= 0x20;

    // заголовок и вкладки
    WriteAt(0, 0, std::string(80, ' '), 0x1F);
    WriteAt(0, 22, "Dimobox Setup Utility - Copyright (C) 2026", 0x1F);
    WriteAt(1, 0, std::string(80, ' '), 0x1F);

    int col = 2;

    for (int i = 0; i < 5; i++)
    {
        std::string name = Lang::ToScreen(std::string(" ") + Lang::Tr(SetupTabs[i]) + " ");

        for (size_t k = 0; k < name.size() && col + (int)k < 80; k++)
        {
            m.ram[0xB8000 + (uint32_t)(80 + col + (int)k) * 2] = (uint8_t)name[k];
            m.ram[0xB8000 + (uint32_t)(80 + col + (int)k) * 2 + 1] = i == setupTab ? 0x71 : 0x1F;
        }
        col += (int)name.size() + 1;
    }

    // рамки: список слева, справка справа
    std::string top = "\xDA" + std::string(55, '\xC4') + "\xC2" + std::string(22, '\xC4') + "\xBF";
    std::string bottom = "\xC0" + std::string(55, '\xC4') + "\xC1" + std::string(22, '\xC4') + "\xD9";

    WriteAt(2, 0, top, 0x71);
    WriteAt(22, 0, bottom, 0x71);

    for (int r = 3; r < 22; r++)
    {
        WriteAt(r, 0, "\xB3", 0x71);
        WriteAt(r, 56, "\xB3", 0x71);
        WriteAt(r, 79, "\xB3", 0x71);
    }

    std::vector<SetupLine> lines = SetupLines();

    // выделенная строка — только среди изменяемых
    std::vector<int> selectable;

    for (int i = 0; i < (int)lines.size(); i++)
    {
        if (lines[i].id != 0)
        {
            selectable.push_back(i);
        }
    }

    if (setupItem >= (int)selectable.size())
    {
        setupItem = selectable.empty() ? 0 : (int)selectable.size() - 1;
    }

    int selected = selectable.empty() ? -1 : selectable[setupItem];

    for (int i = 0; i < (int)lines.size() && i < 18; i++)
    {
        const SetupLine& l = lines[i];

        int row = 3 + i;

        if (l.id == 0)
        {
            WriteAt(row, 2, l.label, 0x71);
            WriteAt(row, 25, l.value.substr(0, 30), 0x70);
            continue;
        }

        bool action = l.value.empty();

        std::string label = action ? "\x10 " + l.label : l.label;

        if (i == selected)
        {
            WriteAt(row, 1, std::string(55, ' '), 0x1F);
        }

        WriteAt(row, 2, label, i == selected ? 0x1F : (action ? 0x71 : 0x74));
        WriteAt(row, 25, l.value, i == selected ? 0x1E : 0x70);
    }

    // справка по выделенной строке
    WriteAt(3, 58, "Item Specific Help", 0x71);

    if (selected >= 0)
    {
        // справка: перевод (если есть) — в коды шрифта до переноса строк, чтобы перенос считал символы, а не байты
        const char* translatedHelp = Lang::Tr(lines[selected].help.c_str());
        std::string help = translatedHelp == lines[selected].help.c_str() ? lines[selected].help : Lang::ToScreen(translatedHelp);

        int row = 5;

        while (!help.empty() && row < 15)
        {
            size_t cut = help.size() <= 20 ? help.size() : help.rfind(' ', 20);

            if (cut == std::string::npos || cut == 0)
            {
                cut = std::min<size_t>(20, help.size());
            }

            WriteAt(row++, 58, help.substr(0, cut), 0x70);

            help = help.substr(cut);

            while (!help.empty() && help[0] == ' ')
            {
                help.erase(0, 1);
            }
        }
    }

    WriteAt(16, 57, std::string(22, '\xC4'), 0x71);
    WriteAt(17, 58, "\x1B\x1A", 0x71);
    WriteUi(17, 63, Lang::Tr("Select Screen"), 0x71);
    WriteAt(18, 58, "\x18\x19", 0x71);
    WriteUi(18, 63, Lang::Tr("Select Item"), 0x71);
    WriteAt(19, 58, "+/-", 0x71);
    WriteUi(19, 63, Lang::Tr("Change Value"), 0x71);
    WriteAt(20, 58, "F10", 0x71);
    WriteUi(20, 63, Lang::Tr("Save and Exit"), 0x71);
    WriteAt(21, 58, "Esc", 0x71);
    WriteUi(21, 63, Lang::Tr("Exit"), 0x71);

    WriteAt(23, 0, std::string(80, ' '), 0x1F);

    if (!setupMessage.empty())
    {
        WriteAt(23, 2, setupMessage.substr(0, 76), 0x1E);
    }

    WriteAt(24, 0, std::string(80, ' '), 0x1F);
    WriteUi(24, 1, std::string("Dimobox PC BIOS 2.0   ") + Lang::Tr("Enter: select") + "   " + Lang::Tr("+/-: change") + "   " +
        Lang::Tr("F9: defaults") + "   " + Lang::Tr("F10: save"), 0x1F);

    SetupCursorPaint();
}


// мышь PS/2 на время Setup (режим колеса: пакеты по 4 байта); курсор появится при первом движении
void PcBios::SetupMouseEnable(bool on)
{
    Ebda()[0x26] = 0;
    m.kbc.BiosMouse(on, true);

    setupMouseShown = false;
    setupCursorDrawn = false;
    setupMouseX = 320;
    setupMouseY = 200;
    setupMouseButtons = 0;
    setupClickLeft = setupClickRight = false;
    setupWheel = 0;
    setupMouseMoved = false;
}


// пакет мыши из IRQ12: только запоминается, разбирает SetupTick
void PcBios::SetupMouse(uint8_t buttons, int dx, int dy, int wheel)
{
    if (dx || dy)
    {
        setupMouseX = std::clamp(setupMouseX + dx, 0, 639);
        setupMouseY = std::clamp(setupMouseY - dy, 0, 399);
        setupMouseShown = true;
        setupMouseMoved = true;
    }

    int row = setupMouseY / 16, col = setupMouseX / 8;

    if ((buttons & 1) && !(setupMouseButtons & 1))
    {
        setupClickLeft = true;
        setupClickRow = row;
        setupClickCol = col;
    }

    if ((buttons & 2) && !(setupMouseButtons & 2))
    {
        setupClickRight = true;
        setupClickRow = row;
        setupClickCol = col;
    }

    setupMouseButtons = buttons;
    setupWheel += wheel;
}


// курсор — пиксельная стрелка (как «Windows Black» в XP), её рисует вывод кадра (SetupPointer);
// в видеопамяти ничего не меняется. Прежняя инвертированная клетка (если осталась) восстанавливается
void PcBios::SetupCursorPaint()
{
    if (setupCursorDrawn)
    {
        m.ram[0xB8000 + (uint32_t)(setupCursorRow * 80 + setupCursorCol) * 2 + 1] ^= 0x77;
        setupCursorDrawn = false;
    }

    if (setupMouseShown)
    {
        setupCursorRow = setupMouseY / 16;
        setupCursorCol = setupMouseX / 8;
    }
}


void PcBios::SetupChange(int id, int direction)
{
    PcConfig& s = *setupConfig;

    if (id >= IdHour && id <= IdYear)
    {
        std::time_t now = std::time(nullptr) + (std::time_t)s.timeOffset;
        std::tm t = {};

        localtime_s(&t, &now);

        switch (id)
        {
        case IdHour: t.tm_hour = (t.tm_hour + direction % 24 + 24) % 24; break;
        case IdMinute: t.tm_min = (t.tm_min + direction % 60 + 60) % 60; break;
        case IdSecond: t.tm_sec = (t.tm_sec + direction % 60 + 60) % 60; break;
        case IdDay: t.tm_mday = (t.tm_mday - 1 + direction % 31 + 31) % 31 + 1; break;
        case IdMonth: t.tm_mon = (t.tm_mon + direction % 12 + 12) % 12; break;
        case IdYear: t.tm_year = std::clamp(t.tm_year + direction, 80, 199); break;
        }

        t.tm_isdst = -1;

        std::time_t next = std::mktime(&t);

        if (next != (std::time_t)-1)
        {
            s.timeOffset = (long long)(next - std::time(nullptr));
        }

        return;
    }

    switch (id)
    {
    case IdSata: s.sataMode = s.sataMode == "ahci" ? "ide" : "ahci"; break;
    case IdNumLock: s.numLock = !s.numLock; break;
    case IdLogo: s.showLogo = !s.showLogo; break;
    case IdAudio: s.audio = !s.audio; break;
    case IdAcpi: s.acpi = !s.acpi; break;
    case IdSse: s.cpuSse = !s.cpuSse; break;
    case IdSound: s.sound = !s.sound; break;
    case IdX64: s.cpu64 = !s.cpu64; break;
    case IdNetwork: s.network = !s.network; break;

    case IdFirmware:
    {
        // только варианты, для которых есть файл
        std::vector<std::string> options = { "bios" };

        if (!s.biosRom.empty())
        {
            options.push_back("rom");
        }

        if (!s.uefiImage.empty())
        {
            options.push_back("uefi");
        }

        size_t k = 0;

        while (k < options.size() && options[k] != s.firmware)
        {
            k++;
        }

        s.firmware = options[(k + (direction > 0 ? 1 : options.size() - 1)) % options.size()];
        break;
    }
    case IdSecure: s.secureBoot = !s.secureBoot; break;

    case IdDelay:
    {
        static const int delays[] = { 1000, 2000, 3000, 5000, 10000 };

        int i = 0;

        while (i < 4 && delays[i] < s.postDelayMs)
        {
            i++;
        }

        i = (i + (direction > 0 ? 1 : 4)) % 5;
        s.postDelayMs = delays[i];
        break;
    }

    case IdBoot1:
    case IdBoot2:
    case IdBoot3:
    {
        std::string order[3];

        s.BootSequence(order);

        int slot = id - IdBoot1;
        int k = 0;

        while (k < 3 && order[slot] != BootKeys[k])
        {
            k++;
        }

        std::string next = BootKeys[(k + (direction > 0 ? 1 : 2)) % 3];

        // устройство уже стоит в другом слоте — меняются местами
        for (int j = 0; j < 3; j++)
        {
            if (j != slot && order[j] == next)
            {
                order[j] = order[slot];
            }
        }

        order[slot] = next;

        s.bootOrder = order[0] + "," + order[1] + "," + order[2];
        s.bootFirst = order[0];
        break;
    }

    default:
        break;
    }
}


bool PcBios::SetupAction(int id)
{
    PcConfig& s = *setupConfig;

    switch (id)
    {
    case IdCore:
        StartApplet(Applet::Shell);
        return true;

    case IdFiles:
        StartApplet(Applet::Gui);
        return true;

    case IdEnroll:
    {
        int added = 0;

        for (const char* device : BootKeys)
        {
            std::vector<uint8_t> code;

            if (BootCode(device, code))
            {
                std::string h = BootHash(code);

                if (s.secureDb.find(h) == std::string::npos)
                {
                    s.secureDb += (s.secureDb.empty() ? "" : ",") + h;
                    added++;
                }
            }
        }

        setupMessage = "Enrolled " + std::to_string(added) + " new boot loader(s). Press F10 to save.";
        return false;
    }

    case IdClearKeys:
        s.secureDb.clear();
        setupMessage = "All Secure Boot keys cleared.";
        return false;

    case IdSaveExit:
        SaveSetup();
        ProceedBoot();
        return true;

    case IdDiscard:
        ProceedBoot();
        return true;

    case IdSaveReset:
        SaveSetup();
        m.RequestReset();
        return true;

    case IdDefaults:
    {
        PcConfig d;

        s.bootOrder.clear();
        s.bootFirst = d.bootFirst;
        s.timeOffset = 0;
        s.secureBoot = false;
        s.sataMode = d.sataMode;
        s.showLogo = d.showLogo;
        s.numLock = d.numLock;
        s.audio = d.audio;
        s.acpi = d.acpi;
        s.cpuSse = d.cpuSse;
        s.postDelayMs = d.postDelayMs;
        setupMessage = "Defaults loaded (Secure Boot keys are kept).";
        return false;
    }

    default:
        return false;
    }
}


// Встроенные экраны восстанавливаются отдельно от памяти гостя.
void PcBios::SnapshotApplet(PcState& state)
{
    uint8_t screen = static_cast<uint8_t>(applet);
    state.Pod(screen);
    if (!state.ok || screen > static_cast<uint8_t>(Applet::Gui))
    {
        state.ok = false;
        return;
    }
    const Applet saved = static_cast<Applet>(screen);
    if (saved != Applet::Setup)
    {
        if (!state.saving)
        {
            // Shell и Gui создают новый сеанс на том же экране.
            // Для гостевой ОС оставляем процессор и устройства из снимка.
            if (saved == Applet::None) SetApplet(saved);
            else StartApplet(saved);
        }
        return;
    }

    PcConfig pending = state.saving && setupConfig ? *setupConfig : m.config;
    int tab = setupTab, item = setupItem;
    std::string message = setupMessage;
    state.Pod(tab);
    state.Pod(item);
    state.Str(message);
    state.Str(pending.bootFirst);
    state.Str(pending.bootOrder);
    state.Pod(pending.timeOffset);
    state.Pod(pending.secureBoot);
    state.Str(pending.secureDb);
    state.Str(pending.sataMode);
    state.Pod(pending.showLogo);
    state.Pod(pending.numLock);
    state.Pod(pending.audio);
    state.Pod(pending.acpi);
    state.Pod(pending.cpuSse);
    state.Pod(pending.sound);
    state.Pod(pending.cpu64);
    state.Pod(pending.network);
    state.Str(pending.firmware);
    state.Pod(pending.postDelayMs);
    if (!state.saving && state.ok)
    {
        StartApplet(Applet::Setup);
        *setupConfig = std::move(pending);
        setupTab = std::clamp(tab, 0, 4);
        setupItem = std::max(0, item);
        setupMessage = std::move(message);
        DrawSetup();
    }
}


void PcBios::SaveSetup()
{
    PcConfig& s = *setupConfig;

    m.config.bootFirst = s.bootFirst;
    m.config.bootOrder = s.bootOrder;
    m.config.timeOffset = s.timeOffset;
    m.config.secureBoot = s.secureBoot;
    m.config.secureDb = s.secureDb;
    m.config.sataMode = s.sataMode;
    m.config.showLogo = s.showLogo;
    m.config.numLock = s.numLock;
    m.config.audio = s.audio;
    m.config.acpi = s.acpi;
    m.config.cpuSse = s.cpuSse;
    m.config.sound = s.sound;
    m.config.cpu64 = s.cpu64;
    m.config.network = s.network;
    m.config.firmware = s.firmware;
    m.config.postDelayMs = s.postDelayMs;

    VmConfig cfg;

    if (VmConfig::Load("vm.cfg", cfg))
    {
        cfg.boot = s.bootFirst;
        cfg.bootOrder = s.bootOrder;
        cfg.timeOffset = s.timeOffset;
        cfg.secureBoot = s.secureBoot;
        cfg.secureDb = s.secureDb;
        cfg.sataMode = s.sataMode;
        cfg.showLogo = s.showLogo;
        cfg.numLock = s.numLock;
        cfg.audio = s.audio;
        cfg.acpi = s.acpi;
        cfg.sse = s.cpuSse;
        cfg.sound = s.sound;
        cfg.x64 = s.cpu64;
        cfg.network = s.network;
        cfg.firmware = s.firmware;
        cfg.logoMs = (unsigned int)s.postDelayMs;
        cfg.Save("vm.cfg");
    }
}


void PcBios::SetupTick()
{
    uint16_t key;

    bool changed = false;

    // мышь: щелчки по вкладкам, пунктам и подсказкам справа, колесо — выделение
    if (setupClickLeft || setupClickRight || setupWheel)
    {
        bool left = setupClickLeft, right = setupClickRight;
        int row = setupClickRow, col = setupClickCol, wheel = setupWheel;

        setupClickLeft = setupClickRight = false;
        setupWheel = 0;
        changed = true;

        std::vector<SetupLine> lines = SetupLines();
        std::vector<int> selectable;

        for (int i = 0; i < (int)lines.size(); i++)
        {
            if (lines[i].id != 0)
            {
                selectable.push_back(i);
            }
        }

        int count = (int)selectable.size();

        if (wheel && count)
        {
            setupItem = ((setupItem + wheel) % count + count) % count;
        }

        if ((left || right) && row == 1)
        {
            // вкладки: те же границы, что при рисовании
            int at = 2;

            for (int i = 0; i < 5; i++)
            {
                int width = (int)Lang::ToScreen(std::string(" ") + Lang::Tr(SetupTabs[i]) + " ").size();

                if (col >= at && col < at + width)
                {
                    setupTab = i;
                    setupItem = 0;
                    setupMessage.clear();
                    break;
                }

                at += width + 1;
            }
        }
        else if ((left || right) && row >= 3 && row < 21 && col >= 1 && col < 56)
        {
            int line = row - 3;

            for (int k = 0; k < count; k++)
            {
                if (selectable[k] != line)
                {
                    continue;
                }

                // первый щелчок выделяет; по выделенному пункту — действие или смена значения (правая кнопка — назад)
                if (k != setupItem)
                {
                    setupItem = k;
                }
                else if (lines[line].value.empty())
                {
                    if (left && SetupAction(lines[line].id))
                    {
                        return;
                    }
                }
                else
                {
                    SetupChange(lines[line].id, left ? 1 : -1);
                }

                break;
            }
        }
        else if (left && col >= 57 && row >= 17 && row <= 21)
        {
            // подсказки справа работают как клавиши
            int id = count ? lines[selectable[std::min(setupItem, count - 1)]].id : 0;
            bool action = count && lines[selectable[std::min(setupItem, count - 1)]].value.empty();

            if (row == 17)
            {
                setupTab = (setupTab + 1) % 5;
                setupItem = 0;
                setupMessage.clear();
            }
            else if (row == 18 && count)
            {
                setupItem = (setupItem + 1) % count;
            }
            else if (row == 19 && id && !action)
            {
                SetupChange(id, 1);
            }
            else if (row == 20)
            {
                SaveSetup();
                ProceedBoot();
                return;
            }
            else if (row == 21)
            {
                if (setupTab != 4)
                {
                    setupTab = 4;
                    setupItem = 1;
                }
                else
                {
                    ProceedBoot();
                    return;
                }
            }
        }
    }

    while (TakeKey(key))
    {
        uint8_t scan = (uint8_t)(key >> 8);
        uint8_t ascii = (uint8_t)key;

        std::vector<SetupLine> lines = SetupLines();
        std::vector<int> ids;

        for (const SetupLine& l : lines)
        {
            if (l.id != 0)
            {
                ids.push_back(l.id);
            }
        }

        int count = (int)ids.size();
        int id = count ? ids[std::min(setupItem, count - 1)] : 0;
        bool action = false;

        for (const SetupLine& l : lines)
        {
            if (l.id == id)
            {
                action = l.value.empty();
            }
        }

        changed = true;

        if (scan == 0x4B || scan == 0x4D)
        {
            setupTab = (setupTab + (scan == 0x4B ? 4 : 1)) % 5;
            setupItem = 0;
            setupMessage.clear();
        }
        else if (scan == 0x48 && count)
        {
            setupItem = (setupItem + count - 1) % count;
        }
        else if (scan == 0x50 && count)
        {
            setupItem = (setupItem + 1) % count;
        }
        else if (scan == 0x44)
        {
            SaveSetup();
            ProceedBoot();
            return;
        }
        else if (scan == 0x43)
        {
            SetupAction(IdDefaults);
        }
        else if (ascii == 27)
        {
            if (setupTab != 4)
            {
                setupTab = 4;
                setupItem = 1;
            }
            else
            {
                ProceedBoot();
                return;
            }
        }
        else if (id && action && (ascii == 13 || ascii == ' '))
        {
            if (SetupAction(id))
            {
                return;
            }
        }
        else if (id && !action)
        {
            int direction = 0;

            if (ascii == '+' || ascii == '=' || ascii == 13 || ascii == ' ')
            {
                direction = 1;
            }
            else if (ascii == '-' || ascii == '_')
            {
                direction = -1;
            }
            else if (scan == 0x49)
            {
                direction = 10;
            }
            else if (scan == 0x51)
            {
                direction = -10;
            }

            if (direction)
            {
                SetupChange(id, direction);
            }
        }
    }

    // часы на вкладке Main идут
    long long second = (long long)std::time(nullptr);

    if (setupTab == 0 && second != setupSecond)
    {
        setupSecond = second;
        changed = true;
    }

    if (changed)
    {
        DrawSetup();
    }
    else if (setupMouseMoved)
    {
        SetupCursorPaint();
    }

    setupMouseMoved = false;

    Cpu().HleWait();
}



void PcBios::SetTextMode(int columns, int rows)
{
    SetVideoMode(columns == 40 ? 1 : 3, true);

    if (columns != 40 && (columns != 80 || rows != 25))
    {
        // режимы SVGA-текста: 80x50, 80x60, 100x37, 128x48, 132x25/50/60.
        // Шрифт 8x16, пока экран не выше 768 точек, иначе 8x8.
        columns = std::clamp(columns, 80, 132);
        rows = std::clamp(rows, 25, 60);

        int height = rows * 16 <= 768 ? 16 : 8;

        m.vga.textColumns = columns;
        m.vga.textRows = rows;
        m.vga.charHeight = height;
        m.vga.crtc[0x01] = (uint8_t)(columns - 1);
        m.vga.crtc[0x09] = (uint8_t)((m.vga.crtc[0x09] & 0x60) | (height - 1));
        int lastLine = rows * height - 1;
        m.vga.crtc[0x12] = (uint8_t)lastLine;
        m.vga.crtc[0x07] = (uint8_t)((m.vga.crtc[0x07] & ~0x42) |
            ((lastLine >> 7) & 0x02) | ((lastLine >> 3) & 0x40));
        m.vga.crtc[0x13] = (uint8_t)(columns / 2);
        m.vga.LoadFont(applet != Applet::None ? Lang::ScreenFont(height) : PcFont(height), height, 0, 256, 0);

        SetBda16(0x4A, (uint16_t)columns);
        SetBda8(0x84, (uint8_t)(rows - 1));
        SetBda16(0x85, (uint16_t)height);
        SetBda16(0x4C, (uint16_t)((columns * rows * 2 + 0xFF) & ~0xFF));

        m.vga.crtc[0x0A] = (uint8_t)(height - 2);
        m.vga.crtc[0x0B] = (uint8_t)(height - 1);
    }

    uint32_t cells = (uint32_t)(m.vga.textColumns * m.vga.textRows);

    for (uint32_t i = 0; i < cells; i++)
    {
        m.ram[0xB8000 + i * 2] = ' ';
        m.ram[0xB8000 + i * 2 + 1] = 0x07;
    }

    SetCursor(0, 0, 0);
}
