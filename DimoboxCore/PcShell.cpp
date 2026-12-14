#include "PcShell.h"
#include "PcMachine.h"
#include "X86Emitter.h"
#include "PcGui.h"
#include "Bus.h"
#include "ProgramLoader.h"
#include "Assembler.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <ctime>
#include <filesystem>


namespace
{

    std::string Lower(std::string s)
    {
        for (char& c : s)
        {
            c = (char)std::tolower((unsigned char)c);
        }

        return s;
    }


    std::string Upper(std::string s)
    {
        for (char& c : s)
        {
            c = (char)std::toupper((unsigned char)c);
        }

        return s;
    }


    std::string Trim(const std::string& s)
    {
        size_t a = s.find_first_not_of(" \t");

        if (a == std::string::npos)
        {
            return "";
        }

        size_t b = s.find_last_not_of(" \t");

        return s.substr(a, b - a + 1);
    }


    // слова строки; "в кавычках" — одно слово
    std::vector<std::string> Words(const std::string& s)
    {
        std::vector<std::string> out;
        std::string current;
        bool quoted = false;

        for (char c : s)
        {
            if (c == '"')
            {
                quoted = !quoted;
                continue;
            }

            if ((c == ' ' || c == '\t') && !quoted)
            {
                if (!current.empty())
                {
                    out.push_back(current);
                    current.clear();
                }

                continue;
            }

            current += c;
        }

        if (!current.empty())
        {
            out.push_back(current);
        }

        return out;
    }


    std::string Join(const std::vector<std::string>& parts)
    {
        std::string path;

        for (const std::string& p : parts)
        {
            path += "\\" + p;
        }

        return path.empty() ? "\\" : path;
    }


    std::string Pad(std::string s, size_t width)
    {
        if (s.size() < width)
        {
            s += std::string(width - s.size(), ' ');
        }

        return s;
    }


    std::string WithCommas(uint64_t n)
    {
        std::string digits = std::to_string(n);
        std::string out;

        for (size_t i = 0; i < digits.size(); i++)
        {
            if (i && (digits.size() - i) % 3 == 0)
            {
                out += ',';
            }

            out += digits[i];
        }

        return out;
    }


    const uint32_t ProgramSegment = 0x2000;

}



PcCoreShell::PcCoreShell(PcMachine& machine, PcBios& owner)
    : m(machine), bios(owner)
{
}


void PcCoreShell::Out(const std::string& text, uint8_t attr)
{
    if (!quiet)
    {
        bios.Print(text, attr);
    }

    lastOutput += text;

    if (lastOutput.size() > 16384)
    {
        lastOutput.erase(0, lastOutput.size() - 8192);
    }
}


void PcCoreShell::Mount()
{
    drives.clear();
    cwd.clear();

    // A: — дискета (или дискета, эмулируемая с CD)
    PcDisk* floppy = m.bootFloppy.IsOpen() ? &m.bootFloppy : &m.floppy[0];

    if (floppy->IsOpen())
    {
        std::vector<std::unique_ptr<PcVolume>> vols = OpenDiskVolumes(*floppy);

        if (!vols.empty())
        {
            drives.push_back({ 'A', "floppy", std::move(vols[0]) });
        }
    }

    // C:, D:, … — разделы FAT жёстких дисков
    char letter = 'C';

    for (PcDisk& hdd : m.hdd)
    {
        for (std::unique_ptr<PcVolume>& v : OpenDiskVolumes(hdd))
        {
            drives.push_back({ letter++, "hard disk", std::move(v) });
        }
    }

    // CD — следующая буква
    if (auto iso = OpenIsoVolume(m.cdrom))
    {
        drives.push_back({ letter++, "CD/DVD", std::move(iso) });
    }

    // X: — образ DimoboxOS в папке ВМ
    std::error_code ec;

    if (std::filesystem::exists("DimoboxOS.dmb", ec))
    {
        if (auto dimo = OpenDimoVolume("DimoboxOS.dmb"))
        {
            drives.push_back({ 'X', "DimoboxOS", std::move(dimo) });
        }
    }

    current = drives.empty() ? 'A' : drives.front().letter;

    for (const Drive& d : drives)
    {
        if (d.letter == 'C')
        {
            current = 'C';
        }
    }
}


bool PcCoreShell::ParseTextMode(const std::string& text, int& columns, int& rows)
{
    static const int modes[][2] =
    {
        { 80, 25 }, { 80, 50 }, { 80, 60 }, { 40, 25 }, { 100, 37 }, { 128, 48 },
        { 132, 25 }, { 132, 50 }, { 132, 60 },
    };

    for (const auto& md : modes)
    {
        if (text == std::to_string(md[0]) + "x" + std::to_string(md[1]))
        {
            columns = md[0];
            rows = md[1];
            return true;
        }
    }

    return false;
}


void PcCoreShell::Start()
{
    // режим из настроек ВМ — один раз, дальше его меняет команда mode
    if (!startModeApplied)
    {
        startModeApplied = true;

        int columns, rows;

        if (ParseTextMode(m.config.textMode, columns, rows))
        {
            textColumns = columns;
            textRows = rows;
        }

        uint32_t w = m.config.guiWidth;

        if (m.config.guiHeight > 0)
        {
            // своё разрешение (например, экран телефона с учётом масштаба)
            PcBiosSetCustomMode((int)w, (int)m.config.guiHeight);
            bios.Gui().width = (int)(w & ~7u);
            bios.Gui().height = (int)m.config.guiHeight;
        }
        else if (w == 640 || w == 800 || w == 1024 || w == 1280 || w == 1366 || w == 1920)
        {
            bios.Gui().width = (int)w;
            bios.Gui().height = w == 1920 ? 1080 : (w == 1366 ? 768 : (w == 1280 ? 1024 : (int)w * 3 / 4));
        }
    }

    running = false;
    line.clear();
    lastOutput.clear();

    bios.SetTextMode(textColumns, textRows);

    Out(" Dimobox Core ", 0x1F);
    Out("  built-in shell of the Dimobox PC BIOS\r\n", 0x0B);
    Out("Type ", 0x07);
    Out("help", 0x0E);
    Out(" for commands, ", 0x07);
    Out("disks", 0x0E);
    Out(" to see the drives, ", 0x07);
    Out("boot", 0x0E);
    Out(" to start an operating system, ", 0x07);
    Out("gui", 0x0E);
    Out(" for the File Manager.\r\n\r\n", 0x07);

    Mount();

    Disks();

    Out("\r\n", 0x07);

    Prompt();
}


std::string PcCoreShell::PromptText()
{
    std::string dir = cwd[current].empty() ? "\\" : cwd[current];

    return std::string(1, current) + ":" + dir + "> ";
}


void PcCoreShell::Prompt()
{
    Out(PromptText(), 0x0F);
}


PcCoreShell::Drive* PcCoreShell::Find(char letter)
{
    letter = (char)std::toupper((unsigned char)letter);

    for (Drive& d : drives)
    {
        if (d.letter == letter)
        {
            return &d;
        }
    }

    return nullptr;
}


bool PcCoreShell::Resolve(const std::string& arg, Drive*& drive, std::string& path)
{
    char letter = current;
    std::string rest = arg;

    if (arg.size() >= 2 && arg[1] == ':')
    {
        letter = (char)std::toupper((unsigned char)arg[0]);
        rest = arg.substr(2);
    }

    drive = Find(letter);

    if (!drive)
    {
        return false;
    }

    if (!rest.empty() && (rest[0] == '\\' || rest[0] == '/'))
    {
        path = Join(SplitPath(rest));
    }
    else
    {
        path = Join(SplitPath(cwd[letter] + "\\" + rest));
    }

    return true;
}


std::string PcCoreShell::Display(char letter, const std::string& path)
{
    return std::string(1, letter) + ":" + (path.empty() ? "\\" : path);
}


bool PcCoreShell::Matches(const std::string& name, const std::string& pattern)
{
    // * и ? как в DOS; "*.*" — всё
    std::string n = Upper(name);
    std::string p = Upper(pattern);

    if (p == "*.*")
    {
        return true;
    }

    size_t ni = 0;
    size_t pi = 0;
    size_t star = std::string::npos;
    size_t mark = 0;

    while (ni < n.size())
    {
        if (pi < p.size() && (p[pi] == '?' || p[pi] == n[ni]))
        {
            ni++;
            pi++;
        }
        else if (pi < p.size() && p[pi] == '*')
        {
            star = pi++;
            mark = ni;
        }
        else if (star != std::string::npos)
        {
            pi = star + 1;
            ni = ++mark;
        }
        else
        {
            return false;
        }
    }

    while (pi < p.size() && p[pi] == '*')
    {
        pi++;
    }

    return pi == p.size();
}


bool PcCoreShell::ReadKey(uint8_t& ascii, uint8_t& scan, bool wait)
{
    (void)wait;

    uint16_t key;

    if (!bios.TakeKey(key))
    {
        return false;
    }

    ascii = (uint8_t)key;
    scan = (uint8_t)(key >> 8);

    return true;
}


void PcCoreShell::Tick()
{
    uint8_t ascii;
    uint8_t scan;

    while (ReadKey(ascii, scan, false))
    {
        if (ascii == 13)
        {
            Out("\r\n");

            std::string command = line;

            line.clear();

            if (!Trim(command).empty())
            {
                history.push_back(command);
            }

            historyPos = (int)history.size();

            Execute(command);

            // команда запустила программу, загрузку или другой экран
            if (running || bios.CurrentApplet() != PcBios::Applet::Shell)
            {
                return;
            }

            Prompt();
            continue;
        }

        if (ascii == 8)
        {
            if (!line.empty())
            {
                line.pop_back();
                Out("\b \b");
            }

            continue;
        }

        if (ascii == 27)
        {
            for (size_t i = 0; i < line.size(); i++)
            {
                Out("\b \b");
            }

            line.clear();
            continue;
        }

        if ((ascii == 0 || ascii == 0xE0) && (scan == 0x48 || scan == 0x50) && !history.empty())
        {
            if (scan == 0x48 && historyPos > 0)
            {
                historyPos--;
            }
            else if (scan == 0x50 && historyPos < (int)history.size())
            {
                historyPos++;
            }

            for (size_t i = 0; i < line.size(); i++)
            {
                Out("\b \b");
            }

            line = historyPos < (int)history.size() ? history[historyPos] : "";

            Out(line);
            continue;
        }

        if (ascii >= 32 && ascii < 127 && line.size() < 70)
        {
            line += (char)ascii;

            Out(std::string(1, (char)ascii));
        }
    }

    // ждать следующего прерывания (клавиатура или таймер)
    bios.Processor().HleWait();
}



// ============================================================
// Команды
// ============================================================

void PcCoreShell::Help()
{
    const char* lines[] =
    {
        "Drives and files:",
        "  disks              list the drives (floppy, hard disk partitions, CD, DimoboxOS)",
        "  A:  C:  D: ...     change the current drive",
        "  dir [path]         list files (wildcards * and ? work)",
        "  cd [path]          change folder (cd .. goes up)",
        "  type <file>        show a text file",
        "  copy <from> <to>   copy files between any drives, e.g. copy D:\\SETUP\\*.* C:\\SETUP",
        "  move <from> <to>   copy, then delete the original",
        "  del <file>         delete files       md <folder> / rd <folder>   make / remove a folder",
        "  format C: /yes     erase the hard disk and create a FAT16/FAT32 partition",
        "Programs:",
        "  <name>.COM         run a program written for Dimobox Core (INT 21h services)",
        "  example            write the sample program HELLO.COM to the current drive",
        "System:",
        "  boot [a|c|cd]      start an operating system (default: normal boot order)",
        "  setup              open the BIOS Setup        reboot   restart the machine",
        "  mem, ver, date, time, cls, info, cpu, vga, devices, about",
        "  mode [80x25|80x50|40x25|640x480|800x600|1024x768]   text mode / File Manager size",
        "  gui                open the graphical File Manager (also F2 at start)",
        "DimoboxOS commands:",
        "  touch <file>, write <file> <text>, cat, ls, rm, run <file>, asm <src.asm> <out.exe>",
    };

    for (const char* l : lines)
    {
        Out(std::string(l) + "\r\n", l[0] == ' ' ? 0x07 : 0x0E);
    }
}


void PcCoreShell::Disks()
{
    if (drives.empty())
    {
        Out("No readable drives. Attach a disk image in DimoboxManager -> Settings.\r\n", 0x0C);
        Out("(Supported: FAT12/16/32 floppies and hard disks, ISO 9660 CDs, DimoboxOS images.)\r\n", 0x07);
        return;
    }

    for (const Drive& d : drives)
    {
        Out("  " + std::string(1, d.letter) + ":  ", 0x0F);
        Out(Pad(d.kind, 11), 0x0B);
        Out(d.volume->Describe() + "\r\n", 0x07);
    }
}


void PcCoreShell::Dir(const std::string& arg)
{
    Drive* drive;
    std::string path;

    std::string target = arg.empty() ? "." : arg;
    std::string pattern = "*.*";

    std::vector<std::string> parts;

    if (!Resolve(target, drive, path))
    {
        Out("No such drive.\r\n", 0x0C);
        return;
    }

    if (!drive->volume->IsDirectory(path))
    {
        // последний элемент — маска или имя файла
        parts = SplitPath(path);

        if (parts.empty())
        {
            Out("Folder not found.\r\n", 0x0C);
            return;
        }

        pattern = parts.back();
        parts.pop_back();
        path = Join(parts);
    }

    std::vector<PcFileEntry> entries;

    if (!drive->volume->List(path, entries))
    {
        Out("Folder not found.\r\n", 0x0C);
        return;
    }

    Out(" Folder of " + Display(drive->letter, path) + "\r\n\r\n", 0x0B);

    int files = 0;
    int folders = 0;
    uint64_t bytes = 0;

    for (const PcFileEntry& e : entries)
    {
        if (!Matches(e.name, pattern))
        {
            continue;
        }

        if (e.directory)
        {
            Out("  " + Pad(e.name, 34) + "<DIR>\r\n", 0x0E);
            folders++;
        }
        else
        {
            std::string size = WithCommas(e.size);

            Out("  " + Pad(e.name, 34) + std::string(size.size() < 14 ? 14 - size.size() : 0, ' ') + size + "\r\n", 0x07);
            files++;
            bytes += e.size;
        }
    }

    Out("\r\n  " + std::to_string(files) + " file(s), " + WithCommas(bytes) + " bytes, " +
        std::to_string(folders) + " folder(s)\r\n", 0x0B);
}


void PcCoreShell::ChangeDir(const std::string& arg)
{
    if (arg.empty())
    {
        Out(Display(current, cwd[current]) + "\r\n");
        return;
    }

    Drive* drive;
    std::string path;

    if (!Resolve(arg, drive, path) || !drive->volume->IsDirectory(path))
    {
        Out("Folder not found.\r\n", 0x0C);
        return;
    }

    cwd[drive->letter] = path == "\\" ? "" : path;

    current = drive->letter;
}


void PcCoreShell::Type(const std::string& arg)
{
    Drive* drive;
    std::string path;
    std::vector<uint8_t> data;

    if (arg.empty() || !Resolve(arg, drive, path) || !drive->volume->ReadFile(path, data))
    {
        Out("File not found.\r\n", 0x0C);
        return;
    }

    std::string text;

    size_t limit = std::min<size_t>(data.size(), 32768);

    for (size_t i = 0; i < limit; i++)
    {
        uint8_t c = data[i];

        if (c == '\n')
        {
            text += "\r\n";
        }
        else if (c == '\t')
        {
            text += "    ";
        }
        else if (c == '\r')
        {
        }
        else if (c < 32)
        {
            text += '.';
        }
        else
        {
            text += (char)c;
        }
    }

    Out(text + "\r\n");

    if (data.size() > limit)
    {
        Out("... (only the first 32 KB are shown)\r\n", 0x08);
    }
}


void PcCoreShell::Copy(const std::string& from, const std::string& to, bool move)
{
    Drive* src;
    std::string srcPath;

    if (from.empty() || !Resolve(from, src, srcPath))
    {
        Out("Usage: " + std::string(move ? "move" : "copy") + " <from> <to>\r\n", 0x0C);
        return;
    }

    Drive* dst;
    std::string dstPath;

    if (!Resolve(to.empty() ? "." : to, dst, dstPath))
    {
        Out("No such target drive.\r\n", 0x0C);
        return;
    }

    // какие файлы: маска или один файл
    std::vector<std::string> parts = SplitPath(srcPath);

    if (parts.empty())
    {
        Out("Give a file name or a mask such as *.*\r\n", 0x0C);
        return;
    }

    std::string pattern = parts.back();

    parts.pop_back();

    std::string srcDir = Join(parts);

    std::vector<std::string> names;

    if (pattern.find_first_of("*?") != std::string::npos)
    {
        std::vector<PcFileEntry> entries;

        if (src->volume->List(srcDir, entries))
        {
            for (const PcFileEntry& e : entries)
            {
                if (!e.directory && Matches(e.name, pattern))
                {
                    names.push_back(e.name);
                }
            }
        }
    }
    else
    {
        if (src->volume->IsDirectory(srcPath))
        {
            Out("To copy a folder use a mask: " + from + "\\*.*\r\n", 0x0C);
            return;
        }

        names.push_back(pattern);
    }

    if (names.empty())
    {
        Out("File not found.\r\n", 0x0C);
        return;
    }

    bool toFolder = dst->volume->IsDirectory(dstPath);

    if (!toFolder && names.size() > 1)
    {
        Out("The target must be a folder when copying several files.\r\n", 0x0C);
        return;
    }

    int done = 0;

    for (const std::string& name : names)
    {
        std::string source = srcDir == "\\" ? "\\" + name : srcDir + "\\" + name;
        std::string target = toFolder ? (dstPath == "\\" ? "\\" + name : dstPath + "\\" + name) : dstPath;

        std::vector<uint8_t> data;

        if (!src->volume->ReadFile(source, data))
        {
            Out("  cannot read " + Display(src->letter, source) + "\r\n", 0x0C);
            continue;
        }

        if (dst->volume->ReadOnly() || !dst->volume->WriteFile(target, data))
        {
            Out("  cannot write " + Display(dst->letter, target) +
                (dst->volume->ReadOnly() ? " (read-only drive)" : " (disk full or name not allowed)") + "\r\n", 0x0C);
            continue;
        }

        if (move && !src->volume->Remove(source))
        {
            Out("  copied, but cannot delete " + Display(src->letter, source) + "\r\n", 0x0C);
        }

        Out("  " + Display(src->letter, source) + " -> " + Display(dst->letter, target) + "\r\n", 0x07);
        done++;
    }

    Out("  " + std::to_string(done) + " file(s) " + (move ? "moved" : "copied") + "\r\n", 0x0B);
}


void PcCoreShell::Delete(const std::string& arg)
{
    Drive* drive;
    std::string path;

    if (arg.empty() || !Resolve(arg, drive, path))
    {
        Out("Usage: del <file>\r\n", 0x0C);
        return;
    }

    std::vector<std::string> parts = SplitPath(path);

    if (parts.empty())
    {
        return;
    }

    std::string pattern = parts.back();

    parts.pop_back();

    std::string dir = Join(parts);

    std::vector<PcFileEntry> entries;

    drive->volume->List(dir, entries);

    int done = 0;

    for (const PcFileEntry& e : entries)
    {
        if (!e.directory && Matches(e.name, pattern))
        {
            std::string file = dir == "\\" ? "\\" + e.name : dir + "\\" + e.name;

            if (drive->volume->Remove(file))
            {
                done++;
            }
            else
            {
                Out("  cannot delete " + Display(drive->letter, file) + "\r\n", 0x0C);
            }
        }
    }

    Out("  " + std::to_string(done) + " file(s) deleted\r\n", 0x0B);
}


void PcCoreShell::MakeDir(const std::string& arg, bool remove)
{
    Drive* drive;
    std::string path;

    if (arg.empty() || !Resolve(arg, drive, path))
    {
        Out(std::string("Usage: ") + (remove ? "rd" : "md") + " <folder>\r\n", 0x0C);
        return;
    }

    bool ok = remove ? (drive->volume->IsDirectory(path) && drive->volume->Remove(path)) : drive->volume->MakeDirectory(path);

    if (!ok)
    {
        Out(remove ? "Cannot remove the folder (it must exist and be empty).\r\n" : "Cannot create the folder.\r\n", 0x0C);
    }
}


void PcCoreShell::Example()
{
    Drive* drive = Find(current);

    if (!drive || drive->volume->ReadOnly())
    {
        Out("The current drive is read-only. Change to a writable drive first (e.g. C:).\r\n", 0x0C);
        return;
    }

    // HELLO.COM: текст через INT 21h AH=09h, сведения об оболочке через AH=DBh, выход AH=4Ch
    X86Emitter e(0x100);

    e.Bytes({ 0xB4, 0x09 });
    e.Byte(0xBA); e.Abs16("msg");
    e.Bytes({ 0xCD, 0x21 });
    e.Bytes({ 0xB4, 0xDB, 0xCD, 0x21 });                // AX = 'DC' — запущено в Dimobox Core
    e.Bytes({ 0x3D, 0x43, 0x44 });                      // cmp ax, 'DC'
    e.Byte(0x75); e.Rel8("done");
    e.Bytes({ 0xB4, 0x09 });
    e.Byte(0xBA); e.Abs16("core");
    e.Bytes({ 0xCD, 0x21 });
    e.Label("done");
    e.Bytes({ 0xB8, 0x00, 0x4C, 0xCD, 0x21 });
    e.Label("msg");
    e.Text("Hello from a Dimobox Core program!\r\n$");
    e.Label("core");
    e.Text("Running inside Dimobox Core (INT 21h AH=DBh answered).\r\n$");
    e.Finish();

    std::string path = cwd[current] + "\\HELLO.COM";

    if (!drive->volume->WriteFile(path, e.code))
    {
        Out("Cannot write HELLO.COM.\r\n", 0x0C);
        return;
    }

    Out("HELLO.COM written to " + Display(current, cwd[current]) + ". Type HELLO to run it.\r\n", 0x0A);
}


void PcCoreShell::Execute(const std::string& commandLine)
{
    std::string trimmed = Trim(commandLine);

    if (trimmed.empty())
    {
        return;
    }

    std::vector<std::string> words = Words(trimmed);

    std::string command = Lower(words[0]);

    std::string arg1 = words.size() > 1 ? words[1] : "";
    std::string arg2 = words.size() > 2 ? words[2] : "";

    // смена диска: "C:"
    if (command.size() == 2 && command[1] == ':')
    {
        if (Find(command[0]))
        {
            current = (char)std::toupper((unsigned char)command[0]);
        }
        else
        {
            Out("No such drive. Type disks to see the list.\r\n", 0x0C);
        }

        return;
    }

    if (command == "help" || command == "?")
    {
        Help();
    }
    else if (command == "disks" || command == "drives" || command == "vol")
    {
        Mount();
        Disks();
    }
    else if (command == "dir" || command == "ls")
    {
        Dir(arg1);
    }
    else if (command == "cd" || command == "chdir")
    {
        ChangeDir(arg1);
    }
    else if (command == "cd..")
    {
        ChangeDir("..");
    }
    else if (command == "type" || command == "cat")
    {
        Type(arg1);
    }
    else if (command == "copy" || command == "cp")
    {
        Copy(arg1, arg2, false);
    }
    else if (command == "move" || command == "mv")
    {
        Copy(arg1, arg2, true);
    }
    else if (command == "del" || command == "rm" || command == "erase")
    {
        Delete(arg1);
    }
    else if (command == "md" || command == "mkdir")
    {
        MakeDir(arg1, false);
    }
    else if (command == "rd" || command == "rmdir")
    {
        MakeDir(arg1, true);
    }
    else if (command == "cls" || command == "clear")
    {
        bios.SetTextMode(textColumns, textRows);
    }
    else if (command == "mode")
    {
        Mode(arg1);
    }
    else if (command == "gui" || command == "win" || command == "fm")
    {
        bios.StartApplet(PcBios::Applet::Gui);
    }
    else if (command == "info" || command == "cpu" || command == "vga" || command == "devices" || command == "about")
    {
        Info(command);
    }
    else if (command == "touch")
    {
        Touch(arg1, "", false);
    }
    else if (command == "write")
    {
        size_t at = trimmed.find(words.size() > 1 ? words[1] : std::string("\x01"));
        std::string text = at == std::string::npos ? "" : Trim(trimmed.substr(at + words[1].size()));

        Touch(arg1, text, true);
    }
    else if (command == "asm")
    {
        Assemble(arg1, arg2);
    }
    else if (command == "run")
    {
        if (arg1.empty() || !RunProgram(arg1, words.size() > 2 ? trimmed.substr(trimmed.find(arg1) + arg1.size()) : ""))
        {
            Out("Usage: run <program> (.COM for Dimobox Core, .EXE of DimoboxOS)\r\n", 0x0C);
        }
    }
    else if (command == "ver")
    {
        Out("Dimobox Core 1.1 (Dimobox PC BIOS 1.2)\r\n");
    }
    else if (command == "mem")
    {
        Out("Memory: " + std::to_string(m.TotalRam() / (1024 * 1024)) + " MB RAM, " +
            std::to_string(m.vram.size() / (1024 * 1024)) + " MB video memory\r\n");
    }
    else if (command == "date" || command == "time")
    {
        std::time_t now = m.GuestTime();
        std::tm t = {};
        char text[64];

        localtime_s(&t, &now);
        std::strftime(text, sizeof(text), command == "date" ? "%Y-%m-%d\r\n" : "%H:%M:%S\r\n", &t);

        Out(text);
    }
    else if (command == "example")
    {
        Example();
    }
    else if (command == "format")
    {
        // разметка всего жёсткого диска C: (MBR + FAT16/FAT32); нужен ключ /yes
        if (Upper(arg1) != "C:" || Lower(arg2) != "/yes")
        {
            Out("format C: /yes   erases the WHOLE hard disk and creates one FAT16/FAT32 partition.\r\n", 0x0E);
            Out("Operating system installers usually partition the disk themselves.\r\n", 0x07);
            return;
        }

        std::string result;

        if (!FormatHardDisk(m.hdd[0], result))
        {
            Out("Cannot format: attach a writable hard disk image (4 MB or more).\r\n", 0x0C);
            return;
        }

        Mount();

        Out("Hard disk formatted: " + result + "\r\n", 0x0A);
        Disks();
    }
    else if (command == "setup" || command == "bios")
    {
        bios.StartApplet(PcBios::Applet::Setup);
    }
    else if (command == "reboot" || command == "restart")
    {
        Out("Restarting...\r\n");
        m.RequestReset();
    }
    else if (command == "boot" || command == "exit")
    {
        std::string device = Lower(arg1);

        if (device == "a" || device == "a:" || device == "floppy")
        {
            m.config.bootFirst = "floppy";
            m.config.bootOrder.clear();
        }
        else if (device == "c" || device == "c:" || device == "hdd")
        {
            m.config.bootFirst = "hdd";
            m.config.bootOrder.clear();
        }
        else if (device == "cd" || device == "cdrom" || device == "dvd")
        {
            m.config.bootFirst = "cd";
            m.config.bootOrder.clear();
        }

        bios.ProceedBoot();
    }
    else if (!RunProgram(words[0], words.size() > 1 ? trimmed.substr(words[0].size()) : ""))
    {
        Out("Unknown command or program: " + words[0] + ". Type help.\r\n", 0x0C);
    }
}



// ============================================================
// Программы .COM
// ============================================================

bool PcCoreShell::RunProgram(const std::string& arg, const std::string& tail)
{
    Drive* drive;
    std::string path;

    std::vector<uint8_t> data;

    std::string name = arg;

    if (!Resolve(name, drive, path) || !drive->volume->ReadFile(path, data))
    {
        name = arg + ".COM";

        if (!Resolve(name, drive, path) || !drive->volume->ReadFile(path, data))
        {
            return false;
        }
    }

    std::string upper = Upper(name);

    // программа DimoboxOS (формат DEXE) — на встроенном движке DimoboxOS
    if (data.size() >= 4 && std::memcmp(data.data(), "DEXE", 4) == 0)
    {
        RunDexe(data, name);
        return true;
    }

    if (upper.size() < 4 || upper.substr(upper.size() - 4) != ".COM")
    {
        if (upper.size() >= 4 && upper.substr(upper.size() - 4) == ".EXE")
        {
            Out("EXE programs need DOS. Dimobox Core runs .COM programs.\r\n", 0x0C);
            return true;
        }

        return false;
    }

    if (data.size() > 0xFE00)
    {
        Out("The program is too large for a .COM file.\r\n", 0x0C);
        return true;
    }

    uint32_t base = ProgramSegment << 4;

    std::memset(m.ram + base, 0, 0x10000);

    // PSP: INT 20h в начале, верх памяти, хвост командной строки
    m.ram[base + 0] = 0xCD;
    m.ram[base + 1] = 0x20;
    m.ram[base + 2] = 0xC0;
    m.ram[base + 3] = 0x9F;

    std::string args = tail.substr(0, std::min<size_t>(tail.size(), 126));

    m.ram[base + 0x80] = (uint8_t)args.size();
    std::memcpy(m.ram + base + 0x81, args.data(), args.size());
    m.ram[base + 0x81 + args.size()] = 0x0D;

    std::memcpy(m.ram + base + 0x100, data.data(), data.size());

    PcCpu& c = bios.Processor();

    for (uint32_t& r : c.r)
    {
        r = 0;
    }

    c.LoadSegReal(PcCpu::CS, (uint16_t)ProgramSegment);
    c.LoadSegReal(PcCpu::DS, (uint16_t)ProgramSegment);
    c.LoadSegReal(PcCpu::ES, (uint16_t)ProgramSegment);
    c.LoadSegReal(PcCpu::SS, (uint16_t)ProgramSegment);
    c.LoadSegReal(PcCpu::FS, 0);
    c.LoadSegReal(PcCpu::GS, 0);

    c.r[PcCpu::ESP] = 0xFFFE;
    c.r[PcCpu::ECX] = 0x00FF;
    c.r[PcCpu::ESI] = 0x0100;
    c.eip = 0x100;
    c.eflags = 0x202;
    c.halted = false;

    running = true;
    pendingInput.clear();

    bios.StartApplet(PcBios::Applet::None);

    return true;
}


void PcCoreShell::ProgramExit(int code)
{
    running = false;

    if (code != 0)
    {
        Out("\r\n[exit code " + std::to_string(code) + "]", 0x08);
    }

    Out("\r\n");

    bios.StartApplet(PcBios::Applet::Shell, false);

    Prompt();
}


void PcCoreShell::Service(uint8_t vector)
{
    PcCpu& c = bios.Processor();

    // вне программы оболочки вызов ничего не делает (как IRET)
    if (!running)
    {
        return;
    }

    if (vector == 0x20)
    {
        ProgramExit(0);
        return;
    }

    uint8_t ah = c.Reg8(4);
    uint8_t al = c.Reg8(0);

    auto waitKey = [&](uint8_t& ascii) -> bool
    {
        uint8_t scan;

        if (!ReadKey(ascii, scan, false))
        {
            c.HleWait();
            return false;
        }

        return true;
    };

    auto carry = [&](bool on)
    {
        c.SetStackedFlag(PcCpu::FlagCF, on);
    };

    switch (ah)
    {
    case 0x01:      // клавиша с эхом
    {
        uint8_t ascii;

        if (!waitKey(ascii))
        {
            return;
        }

        Out(std::string(1, ascii == 13 ? '\r' : (char)ascii));
        c.Reg8(0) = ascii;
        return;
    }

    case 0x02:      // символ DL
        Out(std::string(1, (char)c.Reg8(2)));
        return;

    case 0x06:      // прямой ввод-вывод
        if (c.Reg8(2) != 0xFF)
        {
            Out(std::string(1, (char)c.Reg8(2)));
            return;
        }
        else
        {
            uint8_t ascii;
            uint8_t scan;

            bool have = ReadKey(ascii, scan, false);

            c.SetStackedFlag(PcCpu::FlagZF, !have);
            c.Reg8(0) = have ? ascii : 0;
            return;
        }

    case 0x07:
    case 0x08:      // клавиша без эха
    {
        uint8_t ascii;

        if (!waitKey(ascii))
        {
            return;
        }

        c.Reg8(0) = ascii;
        return;
    }

    case 0x09:      // строка до '$' по DS:DX
    {
        uint32_t lin = c.seg[PcCpu::DS].base + c.Reg16(PcCpu::EDX);
        std::string text;

        for (int i = 0; i < 4096; i++)
        {
            char ch = (char)c.ReadLin8(lin + i);

            if (ch == '$')
            {
                break;
            }

            text += ch;
        }

        Out(text);
        return;
    }

    case 0x0A:      // ввод строки в буфер DS:DX
    {
        uint32_t lin = c.seg[PcCpu::DS].base + c.Reg16(PcCpu::EDX);
        uint8_t max = c.ReadLin8(lin);

        uint8_t ascii;
        uint8_t scan;

        while (ReadKey(ascii, scan, false))
        {
            if (ascii == 13)
            {
                c.WriteLin8(lin + 1, (uint8_t)pendingInput.size());

                for (size_t i = 0; i < pendingInput.size(); i++)
                {
                    c.WriteLin8(lin + 2 + (uint32_t)i, (uint8_t)pendingInput[i]);
                }

                c.WriteLin8(lin + 2 + (uint32_t)pendingInput.size(), 13);

                pendingInput.clear();

                Out("\r\n");
                return;
            }

            if (ascii == 8)
            {
                if (!pendingInput.empty())
                {
                    pendingInput.pop_back();
                    Out("\b \b");
                }
            }
            else if (ascii >= 32 && max > 1 && pendingInput.size() < (size_t)max - 1)
            {
                pendingInput += (char)ascii;
                Out(std::string(1, (char)ascii));
            }
        }

        c.HleWait();
        return;
    }

    case 0x0B:      // есть ли клавиша
    {
        uint16_t key;

        c.Reg8(0) = bios.TakeKeyPeek(key) ? 0xFF : 0x00;
        return;
    }

    case 0x19:      // текущий диск (0 = A)
        c.Reg8(0) = (uint8_t)(current - 'A');
        return;

    case 0x25:      // установить вектор AL = DS:DX
    {
        uint32_t a = al * 4u;
        uint16_t off = c.Reg16(PcCpu::EDX);
        uint16_t segment = c.seg[PcCpu::DS].sel;

        m.ram[a] = (uint8_t)off;
        m.ram[a + 1] = (uint8_t)(off >> 8);
        m.ram[a + 2] = (uint8_t)segment;
        m.ram[a + 3] = (uint8_t)(segment >> 8);
        return;
    }

    case 0x35:      // получить вектор AL -> ES:BX
    {
        uint32_t a = al * 4u;

        c.SetReg16(PcCpu::EBX, (uint16_t)(m.ram[a] | (m.ram[a + 1] << 8)));
        c.LoadSegReal(PcCpu::ES, (uint16_t)(m.ram[a + 2] | (m.ram[a + 3] << 8)));
        return;
    }

    case 0x2A:      // дата
    case 0x2C:      // время
    {
        std::time_t now = m.GuestTime();
        std::tm t = {};

        localtime_s(&t, &now);

        if (ah == 0x2A)
        {
            c.SetReg16(PcCpu::ECX, (uint16_t)(t.tm_year + 1900));
            c.Reg8(6) = (uint8_t)(t.tm_mon + 1);
            c.Reg8(2) = (uint8_t)t.tm_mday;
            c.Reg8(0) = (uint8_t)t.tm_wday;
        }
        else
        {
            c.Reg8(5) = (uint8_t)t.tm_hour;
            c.Reg8(1) = (uint8_t)t.tm_min;
            c.Reg8(6) = (uint8_t)t.tm_sec;
            c.Reg8(2) = 0;
        }

        return;
    }

    case 0x30:      // версия: как DOS 5.0
        c.SetReg16(PcCpu::EAX, 0x0005);
        c.SetReg16(PcCpu::EBX, 0);
        return;

    case 0x4C:      // выход
        ProgramExit(al);
        return;

    case 0xDB:      // Dimobox Core: AX = 'DC', CX = версия 1.0, DL = текущий диск
        c.SetReg16(PcCpu::EAX, 0x4443);
        c.SetReg16(PcCpu::ECX, 0x0100);
        c.Reg8(2) = (uint8_t)current;
        carry(false);
        return;

    default:
        c.SetReg16(PcCpu::EAX, 0x0001);
        carry(true);
        return;
    }
}



// ============================================================
// Для графической оболочки
// ============================================================

std::vector<PcCoreShell::DriveView> PcCoreShell::DriveList()
{
    if (drives.empty())
    {
        Mount();
    }

    std::vector<DriveView> list;

    for (Drive& d : drives)
    {
        list.push_back({ d.letter, d.kind, d.volume.get() });
    }

    return list;
}


void PcCoreShell::RunFromGui(const std::string& fullPath)
{
    bios.StartApplet(PcBios::Applet::Shell, true);

    if (fullPath.size() > 2 && fullPath[1] == ':')
    {
        current = (char)std::toupper((unsigned char)fullPath[0]);
    }

    Out("Starting " + fullPath + "  (type gui to return to the File Manager)\r\n\r\n", 0x08);

    Execute(fullPath);

    if (!running)
    {
        Out("\r\n");
        Prompt();
    }
}



// ============================================================
// Команды старой оболочки DimoboxOS
// ============================================================

void PcCoreShell::Mode(const std::string& arg)
{
    std::string a = Lower(arg);

    if (a.empty())
    {
        Out("Console: " + std::to_string(textColumns) + "x" + std::to_string(textRows) + " text.  File Manager: " +
            std::to_string(bios.Gui().width) + "x" + std::to_string(bios.Gui().height) + ", 32-bit color.\r\n");
        Out("mode 80x25 | 80x50 | 80x60 | 40x25   console text mode\r\n", 0x07);
        Out("mode 100x37 | 128x48 | 132x25 | 132x50 | 132x60   wide text modes\r\n", 0x07);
        Out("mode 640x480 | 800x600 | 1024x768 | 1280x1024    File Manager resolution\r\n", 0x07);
        return;
    }

    int columns = 0;
    int rows = 0;

    if (ParseTextMode(a, columns, rows))
    {
        textColumns = columns;
        textRows = rows;

        bios.SetTextMode(textColumns, textRows);

        Out("Text mode " + a + "\r\n", 0x0A);
        return;
    }

    if (a == "640x480" || a == "800x600" || a == "1024x768" || a == "1280x1024")
    {
        PcCoreGui& g = bios.Gui();

        g.width = a == "640x480" ? 640 : (a == "800x600" ? 800 : (a == "1024x768" ? 1024 : 1280));
        g.height = a == "640x480" ? 480 : (a == "800x600" ? 600 : (a == "1024x768" ? 768 : 1024));

        Out("The File Manager will open in " + a + ". Type gui to open it.\r\n", 0x0A);
        return;
    }

    Out("Unknown mode. Type mode to see the choices.\r\n", 0x0C);
}


void PcCoreShell::Info(const std::string& what)
{
    PcCpu& c = bios.Processor();

    if (what == "info" || what == "about")
    {
        Out("\r\nDimobox Core 1.0  -  shell of the Dimobox PC BIOS 1.2\r\n", 0x0F);
        Out("Machine:  IBM PC compatible (x86), DimoboxCore emulator\r\n");
        Out("CPU:      x86 P6 class (PAE, SYSENTER, FXSR) with x87 FPU, " + std::to_string((int)m.mips.load()) + " MIPS\r\n");
        Out("RAM:      " + std::to_string(m.TotalRam() / (1024 * 1024)) + " MB\r\n");
        Out("Video:    VGA + VESA 2.0, " + std::to_string(m.vram.size() / (1024 * 1024)) + " MB\r\n");
        Out("Drives:   " + std::to_string(drives.size()) + " (type disks)\r\n");

        if (what == "about")
        {
            Out("\r\nDimobox Core joins the DimoboxOS shell with the PC: it reads and writes FAT\r\n");
            Out("disks, reads CDs, runs .COM programs and DimoboxOS programs (DEXE),\r\n");
            Out("assembles DimoboxOS programs and boots operating systems.\r\n");
        }

        return;
    }

    if (what == "cpu")
    {
        Out("\r\nCPU: x86, family 5 (Pentium class), x87 FPU\r\n", 0x0F);
        Out("Modes: real, protected, virtual 8086, paging (4 KB and 4 MB pages)\r\n");
        Out("Features: FPU, PSE, TSC, MSR, CMPXCHG8B, CMOV\r\n");
        Out("Speed: about " + std::to_string((int)m.mips.load()) + " million instructions per second\r\n");
        Out("Instructions executed: " + std::to_string(c.instructions) + "\r\n");
        return;
    }

    if (what == "vga")
    {
        Out("\r\nVGA: text " + std::to_string(textColumns) + "x" + std::to_string(textRows) +
            ", VGA graphics up to 640x480x16 and 320x200x256\r\n", 0x0F);
        Out("VESA 2.0: up to 1280x1024, 8/16/32-bit color, " + std::to_string(m.vram.size() / (1024 * 1024)) +
            " MB video memory, linear frame buffer\r\n");
        Out("File Manager resolution: " + std::to_string(bios.Gui().width) + "x" + std::to_string(bios.Gui().height) + "\r\n");
        return;
    }

    // devices
    Out("\r\nDevices:\r\n", 0x0F);
    Out("[OK] CPU x86 + x87 FPU\r\n");
    Out("[OK] RAM " + std::to_string(m.TotalRam() / (1024 * 1024)) + " MB\r\n");
    Out("[OK] VGA / VESA video, " + std::to_string(m.vram.size() / (1024 * 1024)) + " MB\r\n");
    Out("[OK] Interrupt controllers 8259 (2), timer 8254, CMOS clock\r\n");
    Out("[OK] Keyboard and PS/2 mouse (8042)\r\n");
    Out("[OK] PC speaker\r\n");
    Out(std::string(m.hdd[0].IsOpen() ? "[OK] " : "[--] ") + "IDE hard disk C: " +
        (m.hdd[0].IsOpen() ? std::to_string(m.hdd[0].sectors / 2048) + " MB" : "not attached") + "\r\n");
    Out(std::string(m.cdrom.IsOpen() ? "[OK] " : "[--] ") + "ATAPI CD/DVD " + (m.cdrom.IsOpen() ? "with a disc" : "empty") + "\r\n");
    Out(std::string(m.floppy[0].IsOpen() ? "[OK] " : "[--] ") + "Floppy A: " + (m.floppy[0].IsOpen() ? "with a disk" : "empty") + "\r\n");
}


void PcCoreShell::Touch(const std::string& arg, const std::string& text, bool write)
{
    Drive* drive;
    std::string path;

    if (arg.empty() || !Resolve(arg, drive, path))
    {
        Out(write ? "Usage: write <file> <text>\r\n" : "Usage: touch <file>\r\n", 0x0C);
        return;
    }

    std::vector<uint8_t> data;

    if (write)
    {
        data.assign(text.begin(), text.end());
        data.push_back('\r');
        data.push_back('\n');
    }
    else if (drive->volume->ReadFile(path, data))
    {
        Out("The file already exists.\r\n", 0x0E);
        return;
    }

    if (drive->volume->ReadOnly() || !drive->volume->WriteFile(path, data))
    {
        Out("Cannot write " + Display(drive->letter, path) + "\r\n", 0x0C);
        return;
    }

    Out(write ? "File written.\r\n" : "File created.\r\n", 0x0A);
}


void PcCoreShell::Assemble(const std::string& source, const std::string& output)
{
    Drive* drive;
    std::string path;
    std::vector<uint8_t> data;

    if (source.empty() || !Resolve(source, drive, path) || !drive->volume->ReadFile(path, data))
    {
        Out("Usage: asm <source.asm> [output.exe]  (DimoboxOS assembler)\r\n", 0x0C);
        return;
    }

    AssembleResult result = Assembler::Assemble(std::string(data.begin(), data.end()));

    if (!result.ok)
    {
        for (const AsmError& e : result.errors)
        {
            Out(Assembler::Describe(e) + "\r\n", 0x0C);
        }

        return;
    }

    std::string target = output;

    if (target.empty())
    {
        size_t dot = source.find_last_of('.');

        target = (dot == std::string::npos ? source : source.substr(0, dot)) + ".EXE";
    }

    Drive* outDrive;
    std::string outPath;

    if (!Resolve(target, outDrive, outPath) || outDrive->volume->ReadOnly() ||
        !outDrive->volume->WriteFile(outPath, std::vector<uint8_t>(result.exe.begin(), result.exe.end())))
    {
        Out("Cannot write " + target + "\r\n", 0x0C);
        return;
    }

    Out("Assembled " + std::to_string(result.exe.size()) + " bytes -> " + Display(outDrive->letter, outPath) +
        ". Run it with: run " + target + "\r\n", 0x0A);
}


void PcCoreShell::RunDexe(const std::vector<uint8_t>& image, const std::string& name)
{
    Out("[" + name + " on the DimoboxOS engine]\r\n", 0x08);

    // отдельная машина DimoboxOS: свой процессор, память и экран 80x25
    std::unique_ptr<Bus> bus = std::make_unique<Bus>();

    bus->SetRamSize(std::min<uint32_t>(512, std::max<uint32_t>(16, m.ramSize / (1024 * 1024))));
    bus->vga.Clear();

    ProgramResult result = ProgramLoader::RunBytes(*bus, std::string(image.begin(), image.end()));

    // экран программы переносится в консоль
    char cells[VGA::Columns * VGA::Rows];
    int cx = 0;
    int cy = 0;

    bus->vga.Snapshot(cells, cx, cy);

    int lastRow = cx > 0 ? cy : cy - 1;

    for (int row = 0; row <= lastRow && row < VGA::Rows; row++)
    {
        std::string text(cells + row * VGA::Columns, VGA::Columns);

        while (!text.empty() && (text.back() == ' ' || text.back() == 0))
        {
            text.pop_back();
        }

        for (char& ch : text)
        {
            if ((unsigned char)ch < 32)
            {
                ch = ' ';
            }
        }

        Out(text + "\r\n");
    }

    if (result != ProgramResult::Finished)
    {
        Out(std::string("[") + ProgramLoader::Describe(result) + "]\r\n", 0x0C);
    }
}