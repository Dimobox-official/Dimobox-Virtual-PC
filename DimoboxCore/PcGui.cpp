#include "PcGui.h"
#include "PcMachine.h"
#include "PcShell.h"
#include "PcFont.h"
#include "PcGuiFont.h"
#include "PcGuiText.h"
#include "SoundDevice.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstring>


// Файловый менеджер Dimobox Core в стиле Windows 3.1 (рисование прямо в буфер VESA).


namespace
{

    // палитра Dimobox: светлые поверхности, синий акцент
    const uint32_t Face = 0xF0F2F5;
    const uint32_t Shadow = 0xB4BCC8;
    const uint32_t Light = 0xFFFFFF;
    const uint32_t Black = 0x1C2430;
    const uint32_t Navy = 0x2F6FD0;
    const uint32_t White = 0xFFFFFF;
    const uint32_t Yellow = 0xFFE08A;
    const uint32_t Gray = 0x9AA4B2;

    enum Command
    {
        CmdCopy = 1, CmdMove, CmdFolder, CmdDelete, CmdView, CmdRun, CmdResolution, CmdConsole, CmdBoot, CmdReboot, CmdEdit,
        CmdDrive = 1000,    // + панель * 100 + номер буквы
        CmdYes = 2000, CmdNo, CmdViewerUp, CmdViewerDown,
    };

    uint64_t NowMs()
    {
        using namespace std::chrono;

        return (uint64_t)duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
    }

    std::string Upper(std::string s)
    {
        for (char& c : s)
        {
            c = (char)std::toupper((unsigned char)c);
        }

        return s;
    }

    std::string SizeText(uint32_t bytes)
    {
        if (bytes >= 10u * 1024 * 1024)
        {
            return std::to_string(bytes / (1024 * 1024)) + " MB";
        }

        if (bytes >= 10u * 1024)
        {
            return std::to_string(bytes / 1024) + " KB";
        }

        return std::to_string(bytes);
    }

    bool IsProgram(const std::string& name)
    {
        std::string up = Upper(name);

        return up.size() > 4 && (up.substr(up.size() - 4) == ".COM" || up.substr(up.size() - 4) == ".EXE" || (up.size() > 5 && up.substr(up.size() - 5) == ".DAPP"));
    }

    // стрелка курсора: 1 — чёрный контур, 2 — белая заливка
    const char* const Arrow[16] =
    {
        "1          ",
        "11         ",
        "121        ",
        "1221       ",
        "12221      ",
        "122221     ",
        "1222221    ",
        "12222221   ",
        "122222221  ",
        "1222222221 ",
        "12222211111",
        "1221221    ",
        "121 1221   ",
        "11  1221   ",
        "1    1221  ",
        "     111   ",
    };

}



namespace
{
    // оболочка внутри PC: экран VESA, клавиатура и мышь через BIOS, диски и команды Dimobox Core
    class PcMachineHost : public PcGuiHost
    {

    public:

        PcMachineHost(PcMachine& machine, PcBios& owner, PcCoreShell& coreShell)
            : m(machine), bios(owner), shell(coreShell)
        {
        }

        void SetMode(int& width, int& height) override
        {
            // своё разрешение (vm.cfg guiWidth x guiHeight) — режим 17Fh
            if (m.config.guiHeight > 0 && width == (int)(m.config.guiWidth & ~7u) && height == (int)m.config.guiHeight &&
                bios.SetVesaMode(0x17F))
            {
                return;
            }

            // 32 бита на точку: 640x480 ... 1920x1080 (широкие — режимы 16xh)
            const PcGuiResolution& r = PcGuiFindResolution(width, height);

            if (!bios.SetVesaMode(r.vesa))
            {
                width = 640;
                height = 480;

                bios.SetVesaMode(0x112);
                return;
            }

            width = r.width;
            height = r.height;
        }

        uint32_t* Frame() override { return (uint32_t*)m.vram.data(); }

        bool TakeKey(uint16_t& key) override { return bios.TakeKey(key); }

        bool Active() override { return bios.CurrentApplet() == PcBios::Applet::Gui; }

        void Idle() override { bios.Processor().HleWait(); }

        void MouseOn(bool on) override
        {
            // мышь PS/2 через BIOS: пакеты приходят в MousePacket
            if (on)
            {
                m.bios.Ebda()[0x26] = 0;
            }

            m.kbc.BiosMouse(on, true);
        }

        std::vector<Drive> Drives() override
        {
            std::vector<Drive> out;

            for (const PcCoreShell::DriveView& d : shell.DriveList())
            {
                out.push_back({ d.letter, d.kind, d.volume });
            }

            return out;
        }

        void Remount() override { shell.Remount(); }

        bool RunProgram(const std::string& fullPath) override
        {
            shell.RunFromGui(fullPath);
            return true;
        }

        std::string Prompt() override { return shell.PromptText(); }

        bool Command(const std::string& line, std::string& output) override
        {
            std::string word;

            for (char c : line)
            {
                if (c == ' ')
                {
                    if (!word.empty())
                    {
                        break;
                    }

                    continue;
                }

                word += (char)std::tolower((unsigned char)c);
            }

            // встроенные команды выполняются здесь; программы — в полноэкранной консоли
            static const char* const builtin[] =
            {
                "help", "?", "disks", "vol", "dir", "ls", "cd", "chdir", "cd..", "type", "cat", "copy", "cp", "move", "mv",
                "del", "rm", "erase", "md", "mkdir", "rd", "rmdir", "ver", "mem", "date", "time", "example", "info",
                "cpu", "vga", "devices", "about", "touch", "write", "asm", "run", "format",
                "boot", "setup", "bios", "reboot", "restart",
            };

            bool known = word.size() == 2 && word[1] == ':';

            for (const char* b : builtin)
            {
                known = known || word == b;
            }

            if (!known)
            {
                shell.RunFromGui(line);
                return false;
            }

            std::string saved = shell.lastOutput;

            shell.lastOutput.clear();
            shell.quiet = true;

            shell.Execute(line);

            shell.quiet = false;

            output = shell.lastOutput;

            shell.lastOutput = saved + output;

            return Active();
        }

        void FullConsole() override { shell.RunFromGui("ver"); }

        bool HasSetup() override { return true; }

        void OpenSetup() override { bios.StartApplet(PcBios::Applet::Setup); }

        bool HasBoot() override { return true; }

        void Boot() override
        {
            m.kbc.BiosMouse(false);
            bios.ProceedBoot();
        }

        void Reset() override { m.RequestReset(); }

        std::time_t Time() override { return m.GuestTime(); }

        bool SoundOn() override { return m.config.audio; }

        int Volume() const override { return m.audioVolumePercent; }

        void SetVolume(int percent) override
        {
            m.audioVolumePercent = std::clamp(percent, 0, 100);

            if (m.speaker)
            {
                m.speaker->SetVolume(m.audioVolumePercent);
            }
        }

        bool HasPcm() override { return m.config.audio && m.config.hda && m.hda.enabled; }

        bool PlayPcm(const int16_t* samples, size_t count, int rate) override
        {
            if (!HasPcm())
            {
                return false;
            }

            m.hda.PushPcm(samples, count, rate);
            return true;
        }

        void StopPcm() override { m.hda.ClearPcm(); }

        std::string SettingsFile() override { return m.config.vmFolder.empty() ? std::string() : m.config.vmFolder + "/gui.cfg"; }

        std::string WallpaperFile() override { return m.config.vmFolder.empty() ? std::string() : m.config.vmFolder + "/wallpaper.bmp"; }

        void Tone(int freq) override
        {
            if (!m.config.audio)
            {
                return;
            }

            if (freq <= 0)
            {
                m.IoWrite(0x61, m.IoRead(0x61, 1) & 0xFC, 1);
                return;
            }

            // канал 2 таймера и порт 61h (динамик PC)
            uint32_t divisor = 1193182u / (uint32_t)freq;

            m.IoWrite(0x43, 0xB6, 1);
            m.IoWrite(0x42, divisor & 0xFF, 1);
            m.IoWrite(0x42, (divisor >> 8) & 0xFF, 1);
            m.IoWrite(0x61, m.IoRead(0x61, 1) | 0x03, 1);
        }

        std::string SystemTitle() override { return "Dimobox Virtual PC"; }

        std::string SystemSubtitle() override { return "Dimobox PC BIOS 2.0  -  Dimobox Core 2.6"; }

        std::vector<std::pair<std::string, std::string>> SystemInfo(int width, int height) override
        {
            PcCpu& c = bios.Processor();

            return
            {
                { "Processor", "x86 P6 family, CPUID 652h, " + std::to_string((int)m.mips.load()) + " MIPS" },
                { "Features", std::string("x87 PAE NX SEP CMOV FXSR") + (m.config.cpu64 ? " x86-64" : "") + (m.config.cpuSse ? " SSE2" : "") },
                { "Memory", std::to_string(m.TotalRam() / (1024 * 1024)) + " MB" +
                    (m.highSize ? " (" + std::to_string(m.highSize / (1024 * 1024)) + " MB above 4 GB, PAE)" : "") },
                { "Paging", (c.cr0 & PcCpu::Cr0PG) ? ((c.cr4 & PcCpu::Cr4PAE) ? "PAE" : "32-bit") : "off" },
                { "Video", "VGA + VESA 2.0, " + std::to_string(m.vram.size() / (1024 * 1024)) + " MB, " +
                    std::to_string(width) + "x" + std::to_string(height) },
                { "PCI 00.0", "Intel 440FX host bridge (8086:1237)" },
                { "PCI 01.0", "Intel PIIX3 ISA bridge, PIIX4 IDE and ACPI PM" },
                { "PCI 02-04", std::string("VGA Bochs") + (m.pci.ahci ? ", SATA AHCI" : "") + (m.config.network ? ", NE2000 (NAT)" : "") },
                { "Network", m.net.nat.Error().empty() ? (m.config.network ? m.config.networkMode : "none") : m.net.nat.Error() },
                { "ACPI", m.config.acpi ? "ACPI 2.0, APIC + I/O APIC, HPET" : "off (HPET still present)" },
                { "Sound", m.config.sound ? "Sound Blaster 16 + AdLib OPL2" : "PC speaker" },
                { "Disk C:", m.hdd[0].IsOpen() ? std::to_string(m.hdd[0].sectors / 2048) + " MB" : "none" },
                { "CD/DVD", m.cdrom.IsOpen() ? "inserted" : "empty" },
            };
        }


    private:

        PcMachine& m;
        PcBios& bios;
        PcCoreShell& shell;
    };
}


PcCoreGui::PcCoreGui(PcMachine& machine, PcBios& owner, PcCoreShell& coreShell)
    : ownHost(std::make_unique<PcMachineHost>(machine, owner, coreShell)), host(*ownHost)
{
}


PcCoreGui::PcCoreGui(PcGuiHost& guiHost)
    : host(guiHost)
{
    mono = host.Monochrome();
}


PcCoreGui::~PcCoreGui() { StopStore(); }



// ============================================================
// Рисование
// ============================================================

uint32_t* PcCoreGui::Frame()
{
    return backActive || uiScale != 100 ? backBuffer.data() : host.Frame();
}


void PcCoreGui::Fill(int x, int y, int w, int h, uint32_t color)
{
    int x0 = std::max(x, 0);
    int y0 = std::max(y, 0);
    int x1 = std::min(x + w, width);
    int y1 = std::min(y + h, height);

    // внутри окна программы — только в его рабочей области (ничего не вылезает за рамку)
    if (textClipW >= 0)
    {
        x0 = std::max(x0, textClipX);
        y0 = std::max(y0, textClipY);
        x1 = std::min(x1, textClipX + textClipW);
        y1 = std::min(y1, textClipY + textClipH);
    }

    uint32_t* fb = Frame();

    for (int py = y0; py < y1; py++)
    {
        uint32_t* row = fb + (size_t)py * width;

        for (int px = x0; px < x1; px++)
        {
            row[px] = color;
        }
    }
}


void PcCoreGui::Bevel(int x, int y, int w, int h, bool raised)
{
    uint32_t top = raised ? Light : Shadow;
    uint32_t bottom = raised ? Shadow : Light;

    Fill(x, y, w, 1, top);
    Fill(x, y, 1, h, top);
    Fill(x, y + h - 1, w, 1, bottom);
    Fill(x + w - 1, y, 1, h, bottom);
}


void PcCoreGui::Text(int x, int y, const std::string& text, uint32_t color)
{
    if (textClipW >= 0)
    {
        PcGuiFont::DrawClipped(Frame(), width, width, height, textClipX, textClipY, textClipW, textClipH,
            x, y, text, color, PcGuiFont::Style::Ui);
    }
    else
    {
        PcGuiFont::Draw(Frame(), width, width, height, x, y, text, color, PcGuiFont::Style::Ui);
    }
}


void PcCoreGui::TextStyle(int x, int y, const std::string& text, uint32_t color, int style)
{
    if (textClipW >= 0)
    {
        PcGuiFont::DrawClipped(Frame(), width, width, height, textClipX, textClipY, textClipW, textClipH,
            x, y, text, color, (PcGuiFont::Style)style);
    }
    else
    {
        PcGuiFont::Draw(Frame(), width, width, height, x, y, text, color, (PcGuiFont::Style)style);
    }
}


int PcCoreGui::TextWidth(const std::string& text, int style) const
{
    return PcGuiFont::Width(text, (PcGuiFont::Style)style);
}


// вертикальный градиент
void PcCoreGui::Gradient(int x, int y, int w, int h, uint32_t top, uint32_t bottom)
{
    for (int i = 0; i < h; i++)
    {
        int t = h > 1 ? i * 255 / (h - 1) : 0;

        uint32_t c =
            ((((top >> 16) & 0xFF) * (255 - t) + ((bottom >> 16) & 0xFF) * t) / 255 << 16) |
            ((((top >> 8) & 0xFF) * (255 - t) + ((bottom >> 8) & 0xFF) * t) / 255 << 8) |
            (((top & 0xFF) * (255 - t) + (bottom & 0xFF) * t) / 255);

        Fill(x, y + i, w, 1, c);
    }
}

void PcCoreGui::DrawButton(int x, int y, int w, int h, const std::string& label, bool pressed)
{
    // плоская кнопка с мягким градиентом и скруглёнными углами
    if (pressed)
    {
        Gradient(x, y, w, h, 0xCFE0F8, 0xE2ECFB);
    }
    else
    {
        Gradient(x, y, w, h, 0xFFFFFF, 0xE6EAF0);
    }

    uint32_t border = pressed ? 0x6E9BE0 : 0xA9B3C1;

    Fill(x + 1, y - 1, w - 2, 1, border);
    Fill(x + 1, y + h, w - 2, 1, border);
    Fill(x - 1, y + 1, 1, h - 2, border);
    Fill(x + w, y + 1, 1, h - 2, border);
    Fill(x, y, 1, 1, border);
    Fill(x + w - 1, y, 1, 1, border);
    Fill(x, y + h - 1, 1, 1, border);
    Fill(x + w - 1, y + h - 1, 1, 1, border);

    int tx = x + (w - TextWidth(label)) / 2;
    int ty = y + (h - 16) / 2;

    Text(tx, ty, label, Black);
}


void PcCoreGui::DrawCursor()
{
    uint32_t* fb = Frame();

    int target;
    int edges = dragWindow >= 0 ? resizeEdges :
        (dragIcon < 0 && !webThumbDrag && !(mouseButtons & 1) ? ResizeAt(mouseX, mouseY, target) : 0);
    if (edges)
    {
        // Двусторонняя стрелка с белой серединой и чёрной обводкой видна на любом фоне.
        // Горячая точка — центр, поэтому смена направления не смещает захват.
        int vx = (edges & (ResizeLeft | ResizeRight)) ? 1 : 0;
        int vy = (edges & (ResizeTop | ResizeBottom)) ? 1 : 0;
        if ((edges & ResizeLeft && edges & ResizeBottom) || (edges & ResizeRight && edges & ResizeTop))
        {
            vy = -1;
        }
        bool mask[21][21] = {};
        for (int t = -8; t <= 8; t++)
        {
            mask[10 + t * vy][10 + t * vx] = true;
        }
        for (int sign : { -1, 1 })
        {
            for (int i = 0; i <= 3; i++)
            {
                int ax = sign * (8 - i) * vx, ay = sign * (8 - i) * vy;
                mask[10 + ay + i * vx][10 + ax - i * vy] = true;
                mask[10 + ay - i * vx][10 + ax + i * vy] = true;
            }
        }
        for (int row = 0; row < 21; row++)
        {
            for (int col = 0; col < 21; col++)
            {
                int px = mouseX + col - 10, py = mouseY + row - 10;
                if (px < 0 || py < 0 || px >= width || py >= height)
                {
                    continue;
                }
                bool outline = false;
                for (int dy = -1; dy <= 1; dy++)
                {
                    for (int dx = -1; dx <= 1; dx++)
                    {
                        int xx = col + dx, yy = row + dy;
                        if (xx >= 0 && xx < 21 && yy >= 0 && yy < 21 && mask[yy][xx])
                        {
                            outline = true;
                        }
                    }
                }
                if (outline)
                {
                    fb[(size_t)py * width + px] = mask[row][col] ? White : 0x000000;
                }
            }
        }
        return;
    }

    for (int row = 0; row < 16; row++)
    {
        for (int col = 0; col < 11; col++)
        {
            char p = Arrow[row][col];

            int px = mouseX + col;
            int py = mouseY + row;

            if (p == ' ' || px >= width || py >= height)
            {
                continue;
            }

            fb[(size_t)py * width + px] = p == '1' ? 0x000000 : White;
        }
    }
}


void PcCoreGui::EnsureFilesWindow()
{
    if (filesWin.w > 0 && !filesWin.maximized)
    {
        // разрешение могло смениться: окно должно остаться на экране
        filesWin.w = std::min(filesWin.w, width);
        filesWin.h = std::min(filesWin.h, Bottom());
        filesWin.x = std::clamp(filesWin.x, 0, std::max(0, width - filesWin.w));
        filesWin.y = std::clamp(filesWin.y, 0, std::max(0, Bottom() - filesWin.h));
        return;
    }

    if (filesWin.maximized)
    {
        filesWin.x = 0;
        filesWin.y = 0;
        filesWin.w = width;
        filesWin.h = Bottom();
        return;
    }

    // небольшое окно слева вверху
    filesWin.x = 8;
    filesWin.y = 8;
    filesWin.w = std::min(width - 16, std::max(580, width * 3 / 5));
    filesWin.h = std::min(Bottom() - 16, std::max(380, Bottom() * 2 / 3));
}


bool PcCoreGui::InFiles(int x, int y) const
{
    const Window& f = filesWin;

    return filesVisible && x >= f.x && x < f.x + f.w && y >= f.y && y < f.y + f.h;
}


void PcCoreGui::ToggleMaximizeFiles()
{
    if (dragWindow == 100)
    {
        dragWindow = -1;
        resizeEdges = 0;
    }

    Window& f = filesWin;

    if (f.maximized)
    {
        f.maximized = false;
        f.x = f.rx;
        f.y = f.ry;
        f.w = f.rw;
        f.h = f.rh;
    }
    else
    {
        f.rx = f.x;
        f.ry = f.y;
        f.rw = f.w;
        f.rh = f.h;
        f.maximized = true;
    }

    EnsureFilesWindow();

    for (int i = 0; i < 2; i++)
    {
        panes[i].scroll = std::clamp(panes[i].selected - ListRows() + 1, 0, std::max(0, panes[i].scroll));
    }

    FocusFiles();
}


int PcCoreGui::PaneWidth() const
{
    return (filesWin.w - 12 - 8) / 2;
}


int PcCoreGui::PaneX(int index) const
{
    return filesWin.x + 6 + index * (PaneWidth() + 8);
}


int PcCoreGui::ListTop() const
{
    return filesWin.y + 112;
}


int PcCoreGui::ListRows() const
{
    return std::max(1, (filesWin.y + filesWin.h - 42 - ListTop() - 4) / RowHeight());
}


void PcCoreGui::DrawPane(int index)
{
    Pane& p = panes[index];

    int x = PaneX(index);
    int w = PaneWidth();

    // кнопки дисков
    int bx = x;

    for (const PcGuiHost::Drive& d : host.Drives())
    {
        std::string label = std::string(1, d.letter) + ":";

        DrawButton(bx, filesWin.y + 64, 32, 22, label, d.letter == p.drive);

        buttons.push_back({ bx, filesWin.y + 64, 32, 22, CmdDrive + index * 100 + (d.letter - 'A'), label });

        bx += 36;

        if (bx + 32 > x + w)
        {
            break;
        }
    }

    // путь
    bool isActive = index == active;

    Gradient(x, filesWin.y + 90, w, 20, isActive ? accentTop : 0xB9C2CE, isActive ? accentBottom : 0xA3ADBB);

    std::string path = std::string(1, p.drive ? p.drive : '?') + ":" + p.path;

    size_t maxChars = (size_t)(w - 8) / 8;

    if (path.size() > maxChars)
    {
        path = "..." + path.substr(path.size() - maxChars + 3);
    }

    Text(x + 4, filesWin.y + 92, path, White);

    // список
    int listH = ListRows() * RowHeight() + 4;

    Fill(x, ListTop(), w, listH, White);
    Bevel(x, ListTop(), w, listH, false);

    int rows = ListRows();

    for (int i = 0; i < rows; i++)
    {
        int item = p.scroll + i;

        if (item >= (int)p.entries.size())
        {
            break;
        }

        const PcFileEntry& e = p.entries[item];

        int y = ListTop() + 2 + i * RowHeight();

        bool selected = item == p.selected;
        bool marked = item < (int)p.marked.size() && p.marked[item];

        uint32_t textColor = Black;

        if (selected && isActive)
        {
            Fill(x + 2, y, w - 4, RowHeight(), 0xCCE0FA);
            Fill(x + 2, y, 2, RowHeight(), Navy);
        }
        else if (selected)
        {
            Fill(x + 2, y, w - 4, RowHeight(), 0xE8ECF2);
        }
        else if (i % 2)
        {
            Fill(x + 2, y, w - 4, RowHeight(), 0xF8F9FB);
        }

        if (marked)
        {
            textColor = 0xC0392B;
        }

        // значок: папка жёлтая, файл белый лист, программа с синей полосой
        int ix = x + 6;
        int iy = y + 3;

        std::string upName = Upper(e.name);

        if (e.directory && e.name != "..")
        {
            DrawIcon((int)IconKind::Folder, ix - 1, iy - 2, 17);
        }
        else if (e.directory)
        {
            // папка: язычок и корпус с градиентом
            Fill(ix, iy, 6, 3, 0xD9A63A);
            Gradient(ix, iy + 2, 15, 11, 0xFFD877, 0xF0B43C);
            Fill(ix, iy + 12, 15, 1, 0xC48A1E);
        }
        else if (upName.size() > 5 && upName.substr(upName.size() - 5) == ".DAPP")
        {
            // приложение Dimobox Core: свой значок (icon.bmp, «-- icon:» или по имени)
            DrawDappIcon(p.drive, FullPath(index, e.name), ix - 1, iy - 2, 17);
        }
        else if (upName.size() > 4 && upName.substr(upName.size() - 4) == ".ISO")
        {
            DrawIcon((int)IconKind::Disc, ix - 1, iy - 2, 17);
        }
        else if (IsProgram(e.name))
        {
            // программа: окошко с синим заголовком
            Fill(ix, iy, 15, 13, 0x5A6B82);
            Fill(ix + 1, iy + 3, 13, 9, White);
            Gradient(ix + 1, iy + 1, 13, 2, 0x5E9BF0, 0x2F6FD0);
        }
        else
        {
            // документ: лист с загнутым углом и строками
            Fill(ix + 1, iy, 9, 13, 0x8C97A8);
            Fill(ix + 2, iy + 1, 8, 11, White);
            Fill(ix + 10, iy + 3, 3, 10, 0x8C97A8);
            Fill(ix + 10, iy + 4, 2, 8, White);

            for (int k = 0; k < 3; k++)
            {
                Fill(ix + 4, iy + 4 + k * 3, 6, 1, 0x7FA6DE);
            }
        }

        std::string name = e.name;
        size_t nameChars = (size_t)(w - 30 - 80) / 8;

        if (name.size() > nameChars)
        {
            name = name.substr(0, nameChars - 1) + "~";
        }

        Text(x + 26, y + 1, name, textColor);

        if (!e.directory)
        {
            std::string size = SizeText(e.size);

            Text(x + w - 8 - TextWidth(size), y + 1, size, 0x6B7686);
        }
        else if (e.name != "..")
        {
            Text(x + w - 8 - TextWidth("Folder"), y + 1, "Folder", 0x6B7686);
        }
    }
}


void PcCoreGui::DrawDialog()
{
    if (dialog == Dialog::None)
    {
        return;
    }

    int w = dialog == Dialog::Viewer ? width - 80 : 420;
    int h = dialog == Dialog::Viewer ? height - 100 : (dialog == Dialog::Input ? 150 : 130);
    int x = (width - w) / 2;
    int y = (height - h) / 2;

    // мягкая тень и рамка
    for (int s = 1; s <= 6; s++)
    {
        Fill(x + s, y + h - 1 + s, w, 1, 0x000000 + 0x101010 * (2 + s));
        Fill(x + w - 1 + s, y + s, 1, h, 0x000000 + 0x101010 * (2 + s));
    }

    Fill(x, y, w, h, Face);
    Fill(x, y, w, 1, 0x5C6B80);
    Fill(x, y + h - 1, w, 1, 0x5C6B80);
    Fill(x, y, 1, h, 0x5C6B80);
    Fill(x + w - 1, y, 1, h, 0x5C6B80);

    Gradient(x + 1, y + 1, w - 2, 24, 0x4A88E6, 0x2F6FD0);
    TextStyle(x + 10, y + 4, dialogTitle, White, 3);

    if (dialog == Dialog::Viewer)
    {
        int lines = (h - 70) / 16;
        int chars = (w - 32) / 8;

        Fill(x + 10, y + 30, w - 20, lines * 16 + 8, White);
        Bevel(x + 10, y + 30, w - 20, lines * 16 + 8, false);

        for (int i = 0; i < lines; i++)
        {
            int index = viewerTop + i;

            if (index >= (int)viewerLines.size())
            {
                break;
            }

            TextStyle(x + 16, y + 34 + i * 16, viewerLines[index].substr(0, (size_t)chars), Black, 2);
        }

        int by = y + h - 32;

        DrawButton(x + w - 100, by, 84, 24, "Close", false);
        buttons.push_back({ x + w - 100, by, 84, 24, CmdNo, "Close" });

        DrawButton(x + 16, by, 60, 24, "Up", false);
        buttons.push_back({ x + 16, by, 60, 24, CmdViewerUp, "Up" });

        DrawButton(x + 84, by, 60, 24, "Down", false);
        buttons.push_back({ x + 84, by, 60, 24, CmdViewerDown, "Down" });

        std::string info = std::to_string(viewerTop + 1) + "-" +
            std::to_string(std::min<int>(viewerTop + lines, (int)viewerLines.size())) + " of " +
            std::to_string(viewerLines.size()) + " lines";

        Text(x + 160, by + 4, info, Black);
        return;
    }

    // текст сообщения (до трёх строк)
    std::vector<std::string> lines;
    std::string current;
    size_t limit = (size_t)(w - 40) / 8;

    for (char c : dialogText)
    {
        if (c == '\n' || current.size() >= limit)
        {
            lines.push_back(current);
            current.clear();

            if (c == '\n')
            {
                continue;
            }
        }

        current += c;
    }

    if (!current.empty())
    {
        lines.push_back(current);
    }

    for (size_t i = 0; i < lines.size() && i < 3; i++)
    {
        Text(x + 20, y + 34 + (int)i * 18, lines[i], Black);
    }

    if (dialog == Dialog::Input)
    {
        Fill(x + 20, y + 76, w - 40, 24, White);
        Bevel(x + 20, y + 76, w - 40, 24, false);
        Text(x + 26, y + 80, inputText + "_", Black);
    }

    int by = y + h - 36;

    if (dialog == Dialog::Message)
    {
        DrawButton(x + (w - 84) / 2, by, 84, 24, "OK", false);
        buttons.push_back({ x + (w - 84) / 2, by, 84, 24, CmdYes, "OK" });
        return;
    }

    std::string yes = dialog == Dialog::Input ? "OK" : "Yes";
    std::string no = dialog == Dialog::Input ? "Cancel" : "No";

    DrawButton(x + w / 2 - 96, by, 84, 24, yes, false);
    buttons.push_back({ x + w / 2 - 96, by, 84, 24, CmdYes, yes });

    DrawButton(x + w / 2 + 12, by, 84, 24, no, false);
    buttons.push_back({ x + w / 2 + 12, by, 84, 24, CmdNo, no });
}


void PcCoreGui::Draw()
{
    PcGuiText::SetFamily(fontFamily);
    size_t pixels = (size_t)width * height;

    if (backBuffer.size() != pixels)
    {
        backBuffer.assign(pixels, 0);
    }

    backActive = true;
    DrawScene();
    backActive = false;

    // только изменившиеся строки — меньше записи в видеопамять
    uint32_t* screen = host.Frame();

    int sw = ScreenWidth(), sh = ScreenHeight();
    scaledRow.resize(sw);
    int previousY = -1;

    for (int y = 0; y < sh; y++)
    {
        int sy = (int)((int64_t)y * height / sh);
        const uint32_t* src = backBuffer.data() + (size_t)sy * width;
        uint32_t* dst = screen + (size_t)y * sw;

        if (sw != width)
        {
            if (sy != previousY)
            {
                for (int x = 0; x < sw; x++)
                {
                    scaledRow[x] = src[(int64_t)x * width / sw];
                }
                previousY = sy;
            }
            src = scaledRow.data();
        }

        if (std::memcmp(dst, src, (size_t)sw * 4) != 0)
        {
            std::memcpy(dst, src, (size_t)sw * 4);
        }
    }
}


void PcCoreGui::DrawScene()
{
    frames++;

    buttons.clear();

    appButtons.clear();

    DrawDesktop();

    if (filesVisible)
    {
        EnsureFilesWindow();
    }

    DrawApps();
    // Сцена каждый раз собирается заново: стирается вся старая стрелка, включая обводку.
    DrawCursor();
    dirty = false;
}


void PcCoreGui::DrawFiles()
{
    // окно файлового менеджера: перетаскивается за заголовок, свернуть / развернуть / закрыть

    const int X = filesWin.x;
    const int Y = filesWin.y;
    const int W = filesWin.w;
    const int H = filesWin.h;

    for (int s = 1; s <= 5 && !filesWin.maximized; s++)
    {
        Fill(X + s, Y + H + s - 1, W, 1, 0x26303C + 0x0E0E0E * s);
        Fill(X + W + s - 1, Y + s, 1, H, 0x26303C + 0x0E0E0E * s);
    }

    Fill(X, Y, W, H, Face);
    Fill(X - 1, Y - 1, W + 2, 1, 0x5C6B80);
    Fill(X - 1, Y + H, W + 2, 1, 0x5C6B80);
    Fill(X - 1, Y, 1, H, 0x5C6B80);
    Fill(X + W, Y, 1, H, 0x5C6B80);

    bool filesActive = focus < 0;

    Gradient(X, Y, W, 28, filesActive ? accentTop : 0xB9C2CE, filesActive ? accentBottom : 0xA3ADBB);
    TextStyle(X + 8, Y + 5, host.MenuTitle() == "Dimobox Core" ? std::string("\x04  Files - Dimobox Core") : "\x04  Files - " + host.MenuTitle(), White, 3);

    std::string right = "Tab: other panel   Esc: console";

    if (W - 330 - TextWidth(right) > 0)
    {
        Text(X + W - 86 - TextWidth(right), Y + 6, right, 0xDCE8FA);
    }

    // свернуть, развернуть / восстановить, закрыть — как у окон приложений
    {
        int bx = X + W - 24;

        Fill(bx - 2, Y + 4, 20, 18, filesActive ? 0xE0533D : 0x9AA4B2);
        Text(bx + 4, Y + 4, "x", White);
        buttons.push_back({ bx - 2, Y + 4, 20, 18, 3031, "x" });

        int mx = bx - 24;

        Fill(mx - 2, Y + 4, 20, 18, filesActive ? 0x3F73C4 : 0x9AA4B2);
        Fill(mx + 2, Y + 7, 12, 10, White);
        Fill(mx + 4, Y + (filesWin.maximized ? 11 : 10), 8, filesWin.maximized ? 4 : 5, filesActive ? 0x3F73C4 : 0x9AA4B2);
        buttons.push_back({ mx - 2, Y + 4, 20, 18, 3032, "[]" });

        int nx = mx - 24;

        Fill(nx - 2, Y + 4, 20, 18, filesActive ? 0x3F73C4 : 0x9AA4B2);
        Fill(nx + 2, Y + 16, 12, 2, White);
        buttons.push_back({ nx - 2, Y + 4, 20, 18, 3030, "_" });
    }

    int oldClipX = textClipX, oldClipY = textClipY, oldClipW = textClipW, oldClipH = textClipH;

    textClipX = X;
    textClipY = Y;
    textClipW = W;
    textClipH = H;

    // панель инструментов
    struct Tool
    {
        const char* label;
        int command;
    };

    std::string resolution = std::to_string(ScreenWidth()) + "x" + std::to_string(ScreenHeight());

    const Tool tools[] =
    {
        { "Copy", CmdCopy }, { "Move", CmdMove }, { "Folder", CmdFolder }, { "Delete", CmdDelete },
        { "View", CmdView }, { "Edit", CmdEdit }, { "Run", CmdRun }, { resolution.c_str(), CmdResolution },
        { "Console", CmdConsole }, { "Boot", CmdBoot }, { "Reboot", CmdReboot },
    };

    // отступы кнопок сжимаются, если подписи (перевод длиннее английского) не помещаются в ширину окна
    int textTotal = 0;

    for (const Tool& t : tools)
    {
        textTotal += TextWidth(t.label);
    }

    int count = (int)(sizeof(tools) / sizeof(tools[0]));
    int gap = 6;
    int pad = std::clamp((W - 12 - textTotal - gap * (count - 1)) / count, 4, 16);

    if (textTotal + pad * count + gap * (count - 1) > W - 12)
    {
        gap = 2;
    }

    int bx = X + 6;

    for (const Tool& t : tools)
    {
        int w = TextWidth(t.label) + pad;

        // в узком окне лишние кнопки не помещаются (их команды есть на клавишах F3..F8)
        if (bx + w > X + W - 6)
        {
            break;
        }

        DrawButton(bx, Y + 33, w, 24, t.label, false);

        buttons.push_back({ bx, Y + 33, w, 24, t.command, t.label });

        bx += w + gap;
    }

    DrawPane(0);
    DrawPane(1);

    // строка состояния
    Fill(X + 6, Y + H - 34, W - 12, 26, Face);
    Bevel(X + 6, Y + H - 34, W - 12, 26, false);

    std::string text = status;
    size_t limit = (size_t)std::max(0, W - 28) / 8;

    if (text.size() > limit)
    {
        text = text.substr(0, limit);
    }

    Text(X + 12, Y + H - 29, text, Black);

    textClipX = oldClipX;
    textClipY = oldClipY;
    textClipW = oldClipW;
    textClipH = oldClipH;

    DrawDialog();
}



// ============================================================
// Работа
// ============================================================

PcVolume* PcCoreGui::VolumeOf(char letter)
{
    for (const PcGuiHost::Drive& d : host.Drives())
    {
        if (d.letter == letter)
        {
            return d.volume;
        }
    }

    return nullptr;
}


std::string PcCoreGui::PanePath(int pane) const
{
    return std::string(1, panes[pane].drive) + ":" + panes[pane].path;
}


std::string PcCoreGui::FullPath(int index, const std::string& name) const
{
    const std::string& dir = panes[index].path;

    return dir == "\\" ? "\\" + name : dir + "\\" + name;
}


void PcCoreGui::Load(int index)
{
    Pane& p = panes[index];

    p.entries.clear();

    // файлы могли поменяться: значки .dapp и список приложений перечитать
    dappIcons.clear();
    installedScanMs = 0;

    PcVolume* volume = VolumeOf(p.drive);

    if (!volume)
    {
        p.marked.clear();
        return;
    }

    std::vector<PcFileEntry> list;

    if (!volume->List(p.path, list))
    {
        p.path = "\\";

        volume->List(p.path, list);
    }

    std::sort(list.begin(), list.end(), [](const PcFileEntry& a, const PcFileEntry& b)
        {
            if (a.directory != b.directory)
            {
                return a.directory;
            }

            return Upper(a.name) < Upper(b.name);
        });

    if (p.path != "\\")
    {
        p.entries.push_back({ "..", true, 0 });
    }

    p.entries.insert(p.entries.end(), list.begin(), list.end());

    p.marked.assign(p.entries.size(), false);

    if (p.selected >= (int)p.entries.size())
    {
        p.selected = std::max(0, (int)p.entries.size() - 1);
    }

    if (p.scroll > p.selected)
    {
        p.scroll = p.selected;
    }

    dirty = true;
}


void PcCoreGui::SelectDrive(int index, char letter)
{
    if (!VolumeOf(letter))
    {
        return;
    }

    Pane& p = panes[index];

    p.drive = letter;
    p.path = "\\";
    p.selected = 0;
    p.scroll = 0;

    active = index;

    Load(index);

    PcVolume* v = VolumeOf(letter);

    status = std::string(1, letter) + ":  " + (v ? v->Describe() : "");
}


void PcCoreGui::SetScreenSize(int w, int h)
{
    screenWidth = width = w;
    screenHeight = height = h;
    layoutWidth = layoutHeight = 0;
}


int PcCoreGui::MaxUiScale() const
{
    // При увеличении интерфейса оставляем рабочую область не меньше 640x480.
    int limit = std::min(ScreenWidth() * 100 / 640, ScreenHeight() * 100 / 480);
    return std::clamp(limit / 25 * 25, 100, 300);
}


void PcCoreGui::ApplyUiScale()
{
    uiScale = std::clamp(uiScale / 25 * 25, 100, MaxUiScale());
    width = screenWidth * 100 / uiScale;
    height = screenHeight * 100 / uiScale;
    layoutWidth = width;
    layoutHeight = height;

    auto fit = [&](Window& win)
    {
        if (win.maximized)
        {
            win.x = win.y = 0;
            win.w = width;
            win.h = Bottom();
        }
        else
        {
            win.w = std::min(win.w, width);
            win.h = std::min(win.h, Bottom());
            win.x = std::clamp(win.x, 0, std::max(0, width - win.w));
            win.y = std::clamp(win.y, 0, std::max(0, Bottom() - win.h));
        }
        win.rw = std::min(win.rw, width);
        win.rh = std::min(win.rh, Bottom());
        win.rx = std::clamp(win.rx, 0, std::max(0, width - win.rw));
        win.ry = std::clamp(win.ry, 0, std::max(0, Bottom() - win.rh));
    };
    for (Window& win : windows)
    {
        fit(win);
    }
    fit(filesWin);
    mouseX = std::clamp(mouseX, 0, width - 1);
    mouseY = std::clamp(mouseY, 0, height - 1);
    mouseRestX = mouseRestY = 0;
    mouseQueue.clear();
    wallpaperW = wallpaperH = -1;
    webLayoutWidth = -1;
    backBuffer.assign((size_t)width * height, 0);
    dirty = true;
}


void PcCoreGui::SetUiScale(int percent)
{
    uiScale = std::clamp(percent / 25 * 25, 100, 300);
    if (screenWidth > 0 && screenHeight > 0)
    {
        ApplyUiScale();
    }
    SaveGuiSettings();
}


void PcCoreGui::Start()
{
    LoadGuiSettings();
    if (screenWidth <= 0 || width != layoutWidth || height != layoutHeight)
    {
        screenWidth = width;
        screenHeight = height;
    }
    host.SetMode(screenWidth, screenHeight);
    ApplyUiScale();
    host.MouseOn(true);
    host.Remount();

    std::vector<PcGuiHost::Drive> drives = host.Drives();

    for (int i = 0; i < 2; i++)
    {
        if (!VolumeOf(panes[i].drive))
        {
            panes[i].drive = 0;
        }
    }

    if (!drives.empty())
    {
        char first = drives.front().letter;

        for (const PcGuiHost::Drive& d : drives)
        {
            if (d.letter == 'C')
            {
                first = 'C';
            }
        }

        if (!panes[0].drive)
        {
            panes[0].drive = first;
        }

        // вторая панель — другой диск, если он есть
        if (!panes[1].drive)
        {
            panes[1].drive = panes[0].drive;

            for (const PcGuiHost::Drive& d : drives)
            {
                if (d.letter != panes[0].drive)
                {
                    panes[1].drive = d.letter;
                    break;
                }
            }
        }
    }

    Load(0);
    Load(1);

    mouseX = width / 2;
    mouseY = height / 2;

    dialog = Dialog::None;

    status = drives.empty()
        ? "No readable drives. Attach a disk in DimoboxManager -> Settings."
        : "Click a file, double-click to open. F5 copy, F6 move, F7 new folder, F8 delete, F3 view.";

    Draw();
}


std::vector<std::string> PcCoreGui::Selection(int index)
{
    Pane& p = panes[index];

    std::vector<std::string> names;

    for (size_t i = 0; i < p.entries.size(); i++)
    {
        if (p.marked[i] && p.entries[i].name != "..")
        {
            names.push_back(p.entries[i].name);
        }
    }

    if (names.empty() && p.selected < (int)p.entries.size() && p.entries[p.selected].name != "..")
    {
        names.push_back(p.entries[p.selected].name);
    }

    return names;
}


void PcCoreGui::ShowMessage(const std::string& title, const std::string& text)
{
    dialog = Dialog::Message;
    dialogTitle = title;
    dialogText = text;
    dirty = true;
}


void PcCoreGui::AskTransfer(bool move)
{
    std::vector<std::string> names = Selection(active);

    if (names.empty())
    {
        ShowMessage("Copy", "Select a file or a folder first.");
        return;
    }

    int other = 1 - active;

    PcVolume* target = VolumeOf(panes[other].drive);

    if (!target || target->ReadOnly())
    {
        ShowMessage(move ? "Move" : "Copy", "The other panel shows a read-only drive.\nChoose a writable drive there (for example C:).");
        return;
    }

    action = move ? Action::Move : Action::Copy;
    dialog = Dialog::Confirm;
    dialogTitle = move ? "Move" : "Copy";
    dialogText = std::string(move ? "Move " : "Copy ") +
        (names.size() == 1 ? names[0] : std::to_string(names.size()) + " items") +
        "\nto " + PanePath(other) + " ?";

    dirty = true;
}


void PcCoreGui::AskDelete()
{
    std::vector<std::string> names = Selection(active);

    if (names.empty())
    {
        return;
    }

    PcVolume* volume = VolumeOf(panes[active].drive);

    if (!volume || volume->ReadOnly())
    {
        ShowMessage("Delete", "This drive is read-only.");
        return;
    }

    action = Action::Delete;
    dialog = Dialog::Confirm;
    dialogTitle = "Delete";
    dialogText = "Delete " + (names.size() == 1 ? names[0] : std::to_string(names.size()) + " items") +
        " ?\nFolders are deleted with everything inside.";

    dirty = true;
}


bool PcCoreGui::CopyTree(PcVolume* from, const std::string& source, PcVolume* to, const std::string& target, int& files)
{
    if (!from->IsDirectory(source))
    {
        std::vector<uint8_t> data;

        if (!from->ReadFile(source, data) || !to->WriteFile(target, data))
        {
            return false;
        }

        files++;
        return true;
    }

    if (!to->IsDirectory(target) && !to->MakeDirectory(target))
    {
        return false;
    }

    std::vector<PcFileEntry> list;

    from->List(source, list);

    bool ok = true;

    for (const PcFileEntry& e : list)
    {
        ok = CopyTree(from, source + "\\" + e.name, to, target + "\\" + e.name, files) && ok;
    }

    return ok;
}


bool PcCoreGui::RemoveTree(PcVolume* volume, const std::string& path, int& files)
{
    if (volume->IsDirectory(path))
    {
        std::vector<PcFileEntry> list;

        volume->List(path, list);

        for (const PcFileEntry& e : list)
        {
            RemoveTree(volume, path + "\\" + e.name, files);
        }
    }
    else
    {
        files++;
    }

    return volume->Remove(path);
}


void PcCoreGui::Confirm(bool yes)
{
    Dialog was = dialog;

    dialog = Dialog::None;
    dirty = true;

    if (!yes || was == Dialog::Message || was == Dialog::Viewer)
    {
        action = Action::None;
        return;
    }

    std::vector<std::string> names = Selection(active);

    PcVolume* source = VolumeOf(panes[active].drive);
    PcVolume* target = VolumeOf(panes[1 - active].drive);

    int files = 0;
    int failed = 0;

    switch (action)
    {
    case Action::Copy:
    case Action::Move:
        for (const std::string& name : names)
        {
            std::string from = FullPath(active, name);
            std::string to = FullPath(1 - active, name);

            if (!source || !target || !CopyTree(source, from, target, to, files))
            {
                failed++;
                continue;
            }

            if (action == Action::Move)
            {
                int removed = 0;

                RemoveTree(source, from, removed);
            }
        }

        status = std::to_string(files) + " file(s) " + (action == Action::Move ? "moved" : "copied") + " to " +
            PanePath(1 - active) + (failed ? ", " + std::to_string(failed) + " failed (disk full or read-only)" : "");
        break;

    case Action::Delete:
        for (const std::string& name : names)
        {
            if (!source || !RemoveTree(source, FullPath(active, name), files))
            {
                failed++;
            }
        }

        status = std::to_string(files) + " file(s) deleted" + (failed ? ", " + std::to_string(failed) + " failed" : "");
        break;

    case Action::MakeFolder:
        if (inputText.empty())
        {
            break;
        }

        if (source && source->MakeDirectory(FullPath(active, inputText)))
        {
            status = "Folder " + inputText + " created";
        }
        else
        {
            status = "Cannot create folder " + inputText;
        }
        break;

    default:
        break;
    }

    action = Action::None;

    Load(0);
    Load(1);
}


void PcCoreGui::View(const std::string& name)
{
    // файлы открываются в своих окнах (с кнопками закрыть/свернуть): картинки, музыка, видео, остальное — Блокнот
    std::string upper = name;

    for (char& ch : upper)
    {
        ch = (char)std::toupper((unsigned char)ch);
    }

    auto ends = [&](std::initializer_list<const char*> list)
    {
        for (const char* e : list)
        {
            size_t n = std::strlen(e);

            if (upper.size() >= n && upper.compare(upper.size() - n, n, e) == 0)
            {
                return true;
            }
        }

        return false;
    };

    if (ends({ ".BMP", ".JPG", ".JPEG", ".PNG", ".GIF", ".WEBP", ".TIF" }))
    {
        OpenApp(App::Photos);
        MediaCommand(3);    // открыть папку с выбранной картинкой
        return;
    }

    if (ends({ ".WAV", ".MP3", ".OGG", ".FLAC", ".M4A", ".WMA", ".AAC" }))
    {
        OpenApp(App::Player);
        PlayerOpen();
        return;
    }

    if (ends({ ".MP4", ".AVI", ".MKV", ".WMV", ".MOV", ".WEBM", ".MPG" }))
    {
        OpenApp(App::Video);
        VideoOpen();
        return;
    }

    if (dialog == Dialog::None)
    {
        NoteOpen(panes[active].drive, FullPath(active, name));
        OpenApp(App::Notepad);
        return;
    }

    PcVolume* volume = VolumeOf(panes[active].drive);

    std::vector<uint8_t> data;

    if (!volume || !volume->ReadFile(FullPath(active, name), data))
    {
        ShowMessage("View", "Cannot read " + name);
        return;
    }

    viewerLines.clear();
    viewerTop = 0;

    size_t chars = (size_t)(width - 80 - 32) / 8;
    size_t limit = std::min<size_t>(data.size(), 256 * 1024);

    std::string line;

    for (size_t i = 0; i < limit; i++)
    {
        uint8_t c = data[i];

        if (c == '\n' || line.size() >= chars)
        {
            viewerLines.push_back(line);
            line.clear();

            if (c == '\n')
            {
                continue;
            }
        }

        if (c == '\r')
        {
            continue;
        }

        line += c == '\t' ? ' ' : (c < 32 ? '.' : (char)c);
    }

    viewerLines.push_back(line);

    dialog = Dialog::Viewer;
    dialogTitle = PanePath(active) + (panes[active].path == "\\" ? "" : "\\") + name;
    dirty = true;
}


void PcCoreGui::Navigate(int index, int row)
{
    Pane& p = panes[index];

    if (row < 0 || row >= (int)p.entries.size())
    {
        return;
    }

    const PcFileEntry e = p.entries[row];

    if (e.name == "..")
    {
        std::vector<std::string> parts = SplitPath(p.path);

        std::string leaving = parts.empty() ? "" : parts.back();

        if (!parts.empty())
        {
            parts.pop_back();
        }

        std::string path;

        for (const std::string& part : parts)
        {
            path += "\\" + part;
        }

        p.path = path.empty() ? "\\" : path;
        p.selected = 0;
        p.scroll = 0;

        Load(index);

        // встать на папку, из которой вышли
        for (size_t i = 0; i < p.entries.size(); i++)
        {
            if (p.entries[i].name == leaving)
            {
                p.selected = (int)i;
            }
        }

        if (p.selected >= p.scroll + ListRows())
        {
            p.scroll = p.selected - ListRows() + 1;
        }

        return;
    }

    if (e.directory)
    {
        p.path = FullPath(index, e.name);
        p.selected = 0;
        p.scroll = 0;

        Load(index);
        return;
    }

    if (IsProgram(e.name))
    {
        Execute(CmdRun);
        return;
    }

    View(e.name);
}


void PcCoreGui::Open()
{
    Navigate(active, panes[active].selected);
}


void PcCoreGui::Execute(int command)
{
    dirty = true;

    if (command >= 3000)
    {
        AppCommand(command);
        return;
    }

    if (command == CmdEdit)
    {
        NoteOpenSelected();
        return;
    }

    if (command >= CmdDrive && command < CmdDrive + 200)
    {
        int index = (command - CmdDrive) / 100;

        SelectDrive(index, (char)('A' + (command - CmdDrive) % 100));
        return;
    }

    switch (command)
    {
    case CmdCopy:
        AskTransfer(false);
        return;

    case CmdMove:
        AskTransfer(true);
        return;

    case CmdFolder:
    {
        PcVolume* volume = VolumeOf(panes[active].drive);

        if (!volume || volume->ReadOnly())
        {
            ShowMessage("New folder", "This drive is read-only.");
            return;
        }

        action = Action::MakeFolder;
        dialog = Dialog::Input;
        dialogTitle = "New folder";
        dialogText = "Name of the new folder in " + PanePath(active) + ":";
        inputText.clear();
        return;
    }

    case CmdDelete:
        AskDelete();
        return;

    case CmdView:
    {
        std::vector<std::string> names = Selection(active);

        Pane& p = panes[active];

        if (!names.empty() && p.selected < (int)p.entries.size() && !p.entries[p.selected].directory)
        {
            View(p.entries[p.selected].name);
        }

        return;
    }

    case CmdRun:
    {
        Pane& p = panes[active];

        if (p.selected >= (int)p.entries.size() || !IsProgram(p.entries[p.selected].name))
        {
            ShowMessage("Run", "Select a .COM program (or a DimoboxOS .EXE) to run it.");
            return;
        }

        std::string full = std::string(1, p.drive) + ":" + FullPath(active, p.entries[p.selected].name);

        std::string appName = Upper(p.entries[p.selected].name);
        if (appName.size() > 5 && appName.substr(appName.size() - 5) == ".DAPP")
        {
            OpenExternal(p.drive, FullPath(active, p.entries[p.selected].name));
            return;
        }

        host.MouseOn(false);

        if (!host.RunProgram(full))
        {
            // DimoboxOS: программа выполняется в окне консоли
            host.MouseOn(true);
            OpenApp(App::Console);
            ConsoleRun(p.entries[p.selected].name);
        }
        return;
    }

    case CmdResolution:
    {
        // следующее разрешение по кругу: 640x480 ... 1280x720 (16:9) ... 1920x1080
        const int count = (int)(sizeof(PcGuiResolutions) / sizeof(PcGuiResolutions[0]));
        int index = 0;

        for (int i = 0; i < count; i++)
        {
            if (PcGuiResolutions[i].width == ScreenWidth() && PcGuiResolutions[i].height == ScreenHeight())
            {
                index = (i + 1) % count;
            }
        }

        SetScreenSize(PcGuiResolutions[index].width, PcGuiResolutions[index].height);

        Start();

        status = "Resolution " + std::to_string(ScreenWidth()) + "x" + std::to_string(ScreenHeight()) +
            " (also: command mode " + std::to_string(ScreenWidth()) + "x" + std::to_string(ScreenHeight()) + " in the console)";
        dirty = true;
        return;
    }

    case CmdConsole:
        // консоль — окном поверх рабочего стола, без выхода из оболочки
        OpenApp(App::Console);
        return;

    case CmdBoot:
        if (host.HasBoot())
        {
            host.Boot();
        }
        else
        {
            host.FullConsole();
        }
        return;

    case CmdReboot:
        host.Reset();
        return;

    case CmdYes:
        Confirm(true);
        return;

    case CmdNo:
        Confirm(false);
        return;

    case CmdViewerUp:
        viewerTop = std::max(0, viewerTop - 10);
        return;

    case CmdViewerDown:
        viewerTop = std::min(std::max(0, (int)viewerLines.size() - 10), viewerTop + 10);
        return;

    default:
        return;
    }
}


void PcCoreGui::Click(int x, int y)
{
    // кнопки (диалог рисуется последним, его кнопки в конце списка)
    for (auto it = buttons.rbegin(); it != buttons.rend(); ++it)
    {
        if (x >= it->x && x < it->x + it->w && y >= it->y && y < it->y + it->h)
        {
            // пока открыт диалог, работают только его кнопки
            if (dialog != Dialog::None && it->command < CmdYes)
            {
                return;
            }

            Execute(it->command);
            return;
        }
    }

    if (dialog != Dialog::None)
    {
        return;
    }

    // строки списков
    for (int index = 0; index < 2; index++)
    {
        int px = PaneX(index);

        if (x < px || x >= px + PaneWidth() || y < filesWin.y + 90 || y >= filesWin.y + filesWin.h - 36)
        {
            continue;
        }

        active = index;

        if (y < ListTop() + 2)
        {
            dirty = true;
            return;
        }

        int row = panes[index].scroll + (y - ListTop() - 2) / RowHeight();

        if (row >= (int)panes[index].entries.size())
        {
            dirty = true;
            return;
        }

        uint64_t now = NowMs();

        bool doubleClick = lastClickPane == index && lastClickRow == row && now - lastClickMs < 500;

        panes[index].selected = row;

        lastClickPane = index;
        lastClickRow = row;
        lastClickMs = now;

        dirty = true;

        if (doubleClick)
        {
            lastClickRow = -1;

            Navigate(index, row);
        }

        return;
    }
}


void PcCoreGui::HandleKey(uint16_t key)
{
    uint8_t ascii = (uint8_t)key;
    uint8_t scan = (uint8_t)(key >> 8);

    dirty = true;

    // клавиши окна приложения
    if (focus >= 0 && AppKey(key))
    {
        return;
    }

    if (dialog != Dialog::None)
    {
        if (dialog == Dialog::Input)
        {
            if (ascii == 13)
            {
                Confirm(true);
            }
            else if (ascii == 27)
            {
                Confirm(false);
            }
            else if (ascii == 8)
            {
                if (!inputText.empty())
                {
                    inputText.pop_back();
                }
            }
            else if (ascii > 32 && ascii < 127 && inputText.size() < 40 && !std::strchr("\\/:*?\"<>|", ascii))
            {
                inputText += (char)ascii;
            }

            return;
        }

        if (dialog == Dialog::Viewer)
        {
            int page = (height - 170) / 16;
            int maxTop = std::max(0, (int)viewerLines.size() - page);

            if (scan == 0x48) viewerTop = std::max(0, viewerTop - 1);
            else if (scan == 0x50) viewerTop = std::min(maxTop, viewerTop + 1);
            else if (scan == 0x49) viewerTop = std::max(0, viewerTop - page);
            else if (scan == 0x51) viewerTop = std::min(maxTop, viewerTop + page);
            else if (scan == 0x47) viewerTop = 0;
            else if (scan == 0x4F) viewerTop = maxTop;
            else if (ascii == 27 || ascii == 13) Confirm(false);

            return;
        }

        if (ascii == 13 || ascii == 'y' || ascii == 'Y')
        {
            Confirm(true);
        }
        else if (ascii == 27 || ascii == 'n' || ascii == 'N')
        {
            Confirm(false);
        }

        return;
    }

    Pane& p = panes[active];
    int count = (int)p.entries.size();
    int page = ListRows();

    auto moveTo = [&](int row)
    {
        if (count == 0)
        {
            return;
        }

        p.selected = std::clamp(row, 0, count - 1);

        if (p.selected < p.scroll)
        {
            p.scroll = p.selected;
        }

        if (p.selected >= p.scroll + page)
        {
            p.scroll = p.selected - page + 1;
        }
    };

    switch (scan)
    {
    case 0x48: moveTo(p.selected - 1); return;
    case 0x50: moveTo(p.selected + 1); return;
    case 0x49: moveTo(p.selected - page); return;
    case 0x51: moveTo(p.selected + page); return;
    case 0x47: moveTo(0); return;
    case 0x4F: moveTo(count - 1); return;
    case 0x3D: Execute(CmdView); return;
    case 0x3F: Execute(CmdCopy); return;
    case 0x40: Execute(CmdMove); return;
    case 0x41: Execute(CmdFolder); return;
    case 0x42: Execute(CmdDelete); return;
    case 0x53: if (ascii == 0 || ascii == 0xE0) { Execute(CmdDelete); return; } break;

    case 0x4B:
    case 0x4D:
    {
        // соседний диск в активной панели
        std::vector<PcGuiHost::Drive> drives = host.Drives();

        for (size_t i = 0; i < drives.size(); i++)
        {
            if (drives[i].letter == p.drive)
            {
                size_t next = scan == 0x4D ? (i + 1) % drives.size() : (i + drives.size() - 1) % drives.size();

                SelectDrive(active, drives[next].letter);
                break;
            }
        }

        return;
    }

    case 0x52:
        if (p.selected < count)
        {
            p.marked[p.selected] = !p.marked[p.selected] && p.entries[p.selected].name != "..";
            moveTo(p.selected + 1);
        }
        return;

    default:
        break;
    }

    switch (ascii)
    {
    case 13:
        Open();
        return;

    case 8:
        if (p.path != "\\" && count > 0)
        {
            Navigate(active, 0);
        }
        return;

    case 9:
        active = 1 - active;
        return;

    case ' ':
        if (p.selected < count)
        {
            p.marked[p.selected] = !p.marked[p.selected] && p.entries[p.selected].name != "..";
            moveTo(p.selected + 1);
        }
        return;

    case 27:
        Execute(CmdConsole);
        return;

    default:
        return;
    }
}


void PcCoreGui::PressKey(uint16_t key)
{
    HandleKey(key);

    if (host.Active() && dirty)
    {
        Draw();
    }
}


void PcCoreGui::MouseAt(int x, int y, uint8_t buttonsNow, int wheel)
{
    // Хост передаёт физические пиксели, элементы GUI живут в логических координатах.
    x = (int)((int64_t)std::clamp(x, 0, ScreenWidth() - 1) * width / ScreenWidth());
    y = (int)((int64_t)std::clamp(y, 0, ScreenHeight() - 1) * height / ScreenHeight());
    int qx = mouseX, qy = mouseY;

    for (const MouseEvent& e : mouseQueue)
    {
        qx = std::clamp(qx + e.dx, 0, width - 1);
        qy = std::clamp(qy - e.dy, 0, height - 1);
    }

    // Скорость относительной мыши не должна смещать абсолютное нажатие пальцем/хостом.
    QueueMouse(buttonsNow, x - qx, qy - y, wheel);
}


void PcCoreGui::MousePacket(uint8_t buttonsNow, int dx, int dy, int wheel)
{
    // Дробные остатки сохраняются: при DPI > 100% малые движения не теряются.
    int64_t sx = mouseRestX + (int64_t)dx * mouseSpeed * width;
    int64_t sy = mouseRestY + (int64_t)dy * mouseSpeed * height;
    int divisorX = ScreenWidth() * 100, divisorY = ScreenHeight() * 100;
    dx = (int)(sx / divisorX);
    dy = (int)(sy / divisorY);
    mouseRestX = (int)(sx % divisorX);
    mouseRestY = (int)(sy % divisorY);
    QueueMouse(buttonsNow, dx, dy, wheel);
}


void PcCoreGui::QueueMouse(uint8_t buttonsNow, int dx, int dy, int wheel)
{
    // движение без смены кнопок сливается с прошлым событием; смена кнопок — отдельное событие
    if (!mouseQueue.empty() && mouseQueue.back().buttons == buttonsNow)
    {
        mouseQueue.back().dx += dx;
        mouseQueue.back().dy += dy;
        mouseQueue.back().wheel += wheel;
    }
    else if (mouseQueue.size() < 64)
    {
        mouseQueue.push_back({ dx, dy, buttonsNow, wheel });
    }

    mouseChanged = true;
}


void PcCoreGui::Tick()
{
    uint16_t key;

    while (host.TakeKey(key))
    {
        HandleKey(key);

        if (!host.Active())
        {
            return;
        }
    }

    std::vector<MouseEvent> events;

    if (mouseChanged)
    {
        mouseChanged = false;
        events.swap(mouseQueue);
    }

    for (const MouseEvent& ev : events)
    {
        mouseX = std::clamp(mouseX + ev.dx, 0, width - 1);
        mouseY = std::clamp(mouseY - ev.dy, 0, height - 1);

        pendingButtons = ev.buttons;

        bool pressed = (pendingButtons & 1) && !(mouseButtons & 1);
        bool rightPressed = (pendingButtons & 2) && !(mouseButtons & 2);
        bool released = !(pendingButtons & 1) && (mouseButtons & 1);

        mouseButtons = pendingButtons;

        dirty = true;

        // Колесо прокручивает верхнее окно под указателем.
        if (ev.wheel && !startOpen && !contextOpen && dialog == Dialog::None)
        {
            const int window = WindowAt(mouseX, mouseY);
            if (window == (int)App::Browser) BrowserWheel(ev.wheel);
            else if (window == (int)App::Store) StoreWheel(ev.wheel);
        }

        // ползунок полосы прокрутки браузера: перетаскивание с зажатой левой кнопкой
        int resizeTarget;
        if (dragWindow < 0 && !contextOpen && !startOpen &&
            (webThumbDrag || !ResizeAt(mouseX, mouseY, resizeTarget)) &&
            BrowserBarMouse(mouseX, mouseY, pressed, (mouseButtons & 1) != 0))
        {
            continue;
        }

        // окна и панель задач забирают мышь раньше файлового менеджера
        if (AppMouse(mouseX, mouseY, pressed, rightPressed, released))
        {
            if (!host.Active())
            {
                return;
            }
        }
        else if (pressed)
        {
            Click(mouseX, mouseY);

            if (!host.Active())
            {
                return;
            }
        }
    }

    AppsTick();

    if (!host.Active())
    {
        return;
    }

    if (dirty)
    {
        Draw();
    }

    host.Idle();
}
