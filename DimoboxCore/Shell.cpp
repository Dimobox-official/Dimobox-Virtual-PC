#include "Shell.h"
#include "Assembler.h"
#include "Bus.h"
#include "FileSystem.h"
#include "ProgramLoader.h"
#include "DimoGui.h"

#include <iostream>


static const char* Prompt = "DIMO> ";

static const int PromptLength = 6;



static bool IsBlank(char c)
{
    return c == ' ' || c == '\t';
}



ParsedCommand ParseCommand(const std::string& line)
{
    ParsedCommand result;

    size_t i = 0;
    size_t n = line.size();


    auto skipBlanks = [&]()
    {
        while (i < n && IsBlank(line[i]))
            i++;
    };

    auto token = [&]() -> std::string
    {
        size_t start = i;

        while (i < n && !IsBlank(line[i]))
            i++;

        return line.substr(start, i - start);
    };


    skipBlanks();

    result.command = token();

    skipBlanks();

    result.arg1 = token();

    skipBlanks();

    // всё остальное (с внутренними пробелами) - текст
    result.rest = line.substr(i);

    while (!result.rest.empty() && IsBlank(result.rest.back()))
    {
        result.rest.pop_back();
    }


    return result;
}



Shell::Shell()
{
    cursor = 0;

    historyIndex = 0;

    anchorX = 0;

    anchorY = 0;
}



void Shell::Start(
    Bus& bus
)
{
    bus.vga.Clear();


    PrintHeader(bus);

    bus.vga.Print("\n");


    PrintPrompt(bus);
}



void Shell::PrintHeader(Bus& bus)
{
    bus.vga.Print(
        "DimoboxOS v0.1\n"
    );

    bus.vga.Print(
        "CPU: Dimobox Virtual CPU\n"
    );

    std::string ram = "RAM: 1 KB (OS) + " + std::to_string(bus.ramSizeMb) + " MB (extended)\n";

    bus.vga.Print(ram.c_str());

    std::string post = "BIOS POST: RAM " + std::to_string(bus.ramSizeMb) + " MB OK\n";

    bus.vga.Print(
        bus.lastPost.memoryOk
            ? post.c_str()
            : "BIOS POST: not run or failed\n"
    );

    bus.vga.Print(
        bus.audioAvailable
            ? "Sound: on\n"
            : "Sound: off (no audio device)\n"
    );

    bus.vga.Print("Type help for commands, gui for the desktop\n");
}



// Новая строка ввода начинается на текущей позиции VGA.
// Redraw сам печатает приглашение от якоря.
void Shell::PrintPrompt(Bus& bus)
{
    anchorX = bus.vga.CursorX();

    anchorY = bus.vga.CursorY();

    Redraw(bus);
}



// Полностью перерисовывает строку ввода и ставит физический курсор
// на позицию cursor. Всё, что ниже якоря, принадлежит строке ввода.
void Shell::Redraw(Bus& bus)
{
    VGA& vga = bus.vga;


    vga.SetCursor(anchorX, anchorY);

    vga.ClearFrom(anchorX, anchorY);


    int scrollsBefore = vga.ScrollCount();

    vga.Print(Prompt);

    vga.Print(line.c_str());


    // если строка прокрутила экран, якорь поднимается вместе с текстом
    anchorY -= vga.ScrollCount() - scrollsBefore;


    int position =
        anchorY * VGA::Columns +
        anchorX +
        PromptLength +
        cursor;

    vga.SetCursor(
        position % VGA::Columns,
        position / VGA::Columns
    );
}



void Shell::InsertCharacter(Bus& bus, char c)
{
    unsigned char code = (unsigned char)c;

    // только печатные ASCII-символы
    if (code < 32 || code >= 127)
    {
        return;
    }

    if ((int)line.size() >= MaxCommandLength)
    {
        return;
    }


    line.insert(cursor, 1, c);

    cursor++;

    Redraw(bus);
}



// ↑: предыдущая команда. Новая строка (черновик) запоминается.
void Shell::HistoryPrevious(Bus& bus)
{
    if (history.empty() || historyIndex == 0)
    {
        return;
    }


    if (historyIndex == history.size())
    {
        draft = line;
    }


    historyIndex--;

    line = history[historyIndex];

    cursor = (int)line.size();

    Redraw(bus);
}



// ↓: следующая команда, после последней — возврат черновика.
void Shell::HistoryNext(Bus& bus)
{
    if (historyIndex >= history.size())
    {
        return;
    }


    historyIndex++;

    if (historyIndex == history.size())
    {
        line = draft;
    }
    else
    {
        line = history[historyIndex];
    }


    cursor = (int)line.size();

    Redraw(bus);
}



// Enter: выполнить текущую строку (даже если она отредактирована из истории).
void Shell::Submit(Bus& bus)
{
    cursor = (int)line.size();

    Redraw(bus);

    bus.vga.Print("\n");


    std::string text = line;


    if (!text.empty())
    {
        history.push_back(text);

        if (history.size() > HistoryLimit)
        {
            history.pop_front();
        }
    }


    line.clear();

    cursor = 0;

    draft.clear();

    historyIndex = history.size();


    Execute(bus, text);


    bus.vga.Print("\n");

    PrintPrompt(bus);
}



static bool IsExecutableName(const std::string& name)
{
    return name.size() > 4 &&
        name.compare(name.size() - 4, 4, ".exe") == 0;
}



// Запускает программу и печатает результат. Программа пишет на экран сама;
// здесь только итог (и ошибки загрузки).
static void RunProgramFile(
    Bus& bus,
    const std::string& fileName
)
{
    ProgramResult result = ProgramLoader::Run(bus, fileName);

    bus.vga.Print(ProgramLoader::Describe(result));

    bus.vga.Print("\n");
}



// Максимум строк ошибок, которые печатаются на экран (остальные — счётчиком)
static const size_t MaxPrintedErrors = 8;



// ASM <исходник> <выходной.exe>: читает текст из DimoFS, собирает DEXE и кладёт в DimoFS
static void AssembleFile(
    Bus& bus,
    const std::string& source,
    const std::string& output
)
{
    if (source.empty() ||
        output.empty() ||
        output.find(' ') != std::string::npos)
    {
        bus.vga.Print("\nUsage: asm <source.asm> <output.exe>\n");

        return;
    }


    std::string text;

    FsResult r = bus.fs.ReadFile(source, text);

    if (r != FsResult::Ok)
    {
        bus.vga.Print(
            (std::string(FileSystem::Describe(r)) + "\n").c_str()
        );

        return;
    }


    AssembleResult result = Assembler::Assemble(text);

    if (!result.ok)
    {
        bus.vga.Print("\n");

        for (size_t i = 0; i < result.errors.size() && i < MaxPrintedErrors; i++)
        {
            bus.vga.Print(
                (Assembler::Describe(result.errors[i]) + "\n").c_str()
            );
        }

        if (result.errors.size() > MaxPrintedErrors)
        {
            bus.vga.Print(
                ("... and " + std::to_string(result.errors.size() - MaxPrintedErrors) +
                    " more errors\n").c_str()
            );
        }

        return;
    }


    FsResult w = bus.fs.WriteFile(output, result.exe);

    if (w != FsResult::Ok)
    {
        bus.vga.Print(
            (std::string(FileSystem::Describe(w)) + "\n").c_str()
        );

        return;
    }

    bus.vga.Print(
        ("\nAssembled " + std::to_string(result.exe.size()) +
            " bytes -> " + output + "\n").c_str()
    );
}



std::string Shell::RunCaptured(Bus& bus, const std::string& text)
{
    std::string out;

    bus.vga.capture = &out;

    Execute(bus, text);

    bus.vga.capture = nullptr;

    return out;
}



void Shell::Execute(
    Bus& bus,
    const std::string& text
)
{
    ParsedCommand cmd = ParseCommand(text);

    const std::string& name = cmd.command;


    if (name.empty())
    {
        return;
    }


    // Команда HELP
    if (name == "help")
    {
        bus.vga.Print("\nCommands:\n\n");

        bus.vga.Print("help     - show commands\n");
        bus.vga.Print("clear    - clear screen\n");
        bus.vga.Print("info     - system information\n");
        bus.vga.Print("ver      - OS version\n");
        bus.vga.Print("cpu      - CPU information\n");
        bus.vga.Print("vga      - VGA information\n");
        bus.vga.Print("devices  - list devices\n");
        bus.vga.Print("mem      - memory information\n");
        bus.vga.Print("\n");
        bus.vga.Print("ls       - list files\n");
        bus.vga.Print("touch    - create file\n");
        bus.vga.Print("write    - write file\n");
        bus.vga.Print("cat      - read file\n");
        bus.vga.Print("rm       - delete file\n");
        bus.vga.Print("about    - about DimoboxOS\n");
        bus.vga.Print("dir      - list files (same as ls)\n");
        bus.vga.Print("run      - run program: run <file>\n");
        bus.vga.Print("asm      - assemble: asm <src.asm> <out.exe>\n");
        bus.vga.Print("bios     - BIOS POST: RAM 512 MB check and beep\n");
        bus.vga.Print("ram.exe  - RAM 512 MB check (IA-32 program)\n");
        bus.vga.Print("tone.exe - play a short melody (IA-32 program)\n");
        bus.vga.Print("NAME.EXE - run program by name\n");
        bus.vga.Print("gui      - graphical desktop: files, notepad, games, music\n");
    }

    // графическая оболочка (рабочий стол, файлы, программы)
    else if (name == "gui" || name == "win" || name == "desktop")
    {
        RunDimoGui(bus);

        bus.vga.Clear();
        PrintHeader(bus);
    }

    // Команда INFO
    else if (name == "info")
    {
        bus.vga.Print("\nDimoboxOS v0.1\n");
        bus.vga.Print("CPU: Dimobox Virtual CPU\n");
        bus.vga.Print("RAM: 1 KB (OS) + 512 MB (extended)\n");
    }

    // Команда CLEAR
    else if (name == "clear")
    {
        bus.vga.Clear();

        PrintHeader(bus);
    }

    // Версия
    else if (name == "ver")
    {
        bus.vga.Print("\nDimoboxOS version 0.1 Alpha\n");
    }

    // Процессор
    else if (name == "cpu")
    {
        bus.vga.Print("\nCPU: Dimobox Virtual CPU\n");
        bus.vga.Print("Architecture: Dimobox\n");
        bus.vga.Print("Status: OK\n");
    }

    // VGA
    else if (name == "vga")
    {
        bus.vga.Print("\nVGA Information:\n");
        bus.vga.Print("Mode: Text\n");
        bus.vga.Print("Resolution: 80x25\n");
        bus.vga.Print("Cursor: Enabled\n");
    }

    // Devices
    else if (name == "devices")
    {
        bus.vga.Print("\nDevices:\n");

        bus.vga.Print("[OK] CPU\n");
        bus.vga.Print("[OK] RAM\n");
        bus.vga.Print("[OK] VGA\n");
        bus.vga.Print("[OK] Keyboard\n");
        bus.vga.Print("[OK] Timer\n");
        bus.vga.Print("[OK] Disk\n");
        bus.vga.Print("[OK] Interrupt Controller\n");
    }

    // RAM
    else if (name == "mem")
    {
        bus.vga.Print("\nMemory Information:\n");

        bus.vga.Print("Size: 1 KB (OS and v1 programs) + 512 MB (v2 programs)\n");
        bus.vga.Print(bus.lastPost.memoryOk
            ? "BIOS POST: RAM 512 MB OK\n"
            : "BIOS POST: not run or failed\n");
        bus.vga.Print("Status: OK\n");
    }

    // About
    else if (name == "about")
    {
        bus.vga.Print("\nDimoboxOS v0.1\n\n");
        bus.vga.Print("Dimobox Virtual Operating System\n");
        bus.vga.Print("Architecture: Dimobox\n");
        bus.vga.Print("Display: DIMOVGA\n");
        bus.vga.Print("Storage: DMB Virtual Disk\n");
        bus.vga.Print("Filesystem: DimoFS\n");
    }

    // RUN <file>
    else if (name == "run")
    {
        if (cmd.arg1.empty())
        {
            bus.vga.Print("Usage: run <filename>\n");
        }
        else
        {
            RunProgramFile(bus, cmd.arg1);
        }
    }

    // программа по имени: HELLO.EXE (DOS-стиль)
    else if (IsExecutableName(name))
    {
        RunProgramFile(bus, name);
    }

    // ASM <исходник> <выход>: rest — всё после имени исходника
    else if (name == "asm")
    {
        AssembleFile(bus, cmd.arg1, cmd.rest);
    }

    // BIOS: повторный POST (проверка RAM 512 МБ и короткий сигнал)
    else if (name == "bios")
    {
        PostResult post = RunBiosPost(bus);

        bus.vga.Print(post.finished
            ? "\nBIOS POST finished.\n"
            : "\nBIOS POST failed.\n");

        std::string ram = "RAM " + std::to_string(bus.ramSizeMb) + " MB: ";

        bus.vga.Print((ram + (post.memoryOk ? "OK\n" : "ERROR\n")).c_str());
    }

    // LS (DIR - то же самое)
    else if (name == "ls" || name == "dir")
    {
        std::vector<std::string> files = bus.fs.ListFiles();

        bus.vga.Print("\nFiles:\n");

        if (files.empty())
        {
            bus.vga.Print("(empty)\n");
        }

        for (const std::string& file : files)
        {
            bus.vga.Print((file + "\n").c_str());
        }
    }

    // TOUCH
    else if (name == "touch")
    {
        if (cmd.arg1.empty())
        {
            bus.vga.Print("\nUsage: touch <filename>\n");
        }
        else
        {
            FsResult r = bus.fs.CreateFile(cmd.arg1);

            bus.vga.Print(
                r == FsResult::Ok
                ? "File created.\n"
                : (std::string(FileSystem::Describe(r)) + "\n").c_str()
            );
        }
    }

    // WRITE
    else if (name == "write")
    {
        if (cmd.arg1.empty() || cmd.rest.empty())
        {
            bus.vga.Print("\nUsage: write <filename> <text>\n");
        }
        else
        {
            FsResult r = bus.fs.WriteFile(cmd.arg1, cmd.rest);

            bus.vga.Print(
                r == FsResult::Ok
                ? "File written.\n"
                : (std::string(FileSystem::Describe(r)) + "\n").c_str()
            );
        }
    }

    // CAT
    else if (name == "cat")
    {
        if (cmd.arg1.empty())
        {
            bus.vga.Print("\nUsage: cat <filename>\n");
        }
        else
        {
            std::string content;

            FsResult r = bus.fs.ReadFile(cmd.arg1, content);

            if (r == FsResult::Ok)
            {
                bus.vga.Print("\n");
                bus.vga.Print((content + "\n").c_str());
            }
            else
            {
                bus.vga.Print(
                    (std::string(FileSystem::Describe(r)) + "\n").c_str()
                );
            }
        }
    }

    // RM
    else if (name == "rm")
    {
        if (cmd.arg1.empty())
        {
            bus.vga.Print("\nUsage: rm <filename>\n");
        }
        else
        {
            FsResult r = bus.fs.DeleteFile(cmd.arg1);

            bus.vga.Print(
                r == FsResult::Ok
                ? "File deleted.\n"
                : (std::string(FileSystem::Describe(r)) + "\n").c_str()
            );
        }
    }

    else
    {
        bus.vga.Print("\nUnknown command\n");
    }
}



void Shell::HandleKey(
    Bus& bus,
    KeyEvent key
)
{
    std::cout
        << "SHELL KEY: code "
        << (int)key.code
        << " char "
        << (int)(unsigned char)key.ch
        << "\n";


    switch (key.code)
    {

    case KeyCode::Character:
        InsertCharacter(bus, key.ch);
        break;

    case KeyCode::Enter:
        Submit(bus);
        break;

    // удаляет символ слева от курсора
    case KeyCode::Backspace:
        if (cursor > 0)
        {
            line.erase(cursor - 1, 1);

            cursor--;

            Redraw(bus);
        }
        break;

    // удаляет символ справа от курсора
    case KeyCode::Delete:
        if (cursor < (int)line.size())
        {
            line.erase(cursor, 1);

            Redraw(bus);
        }
        break;

    case KeyCode::Left:
        if (cursor > 0)
        {
            cursor--;

            Redraw(bus);
        }
        break;

    case KeyCode::Right:
        if (cursor < (int)line.size())
        {
            cursor++;

            Redraw(bus);
        }
        break;

    case KeyCode::Home:
        cursor = 0;

        Redraw(bus);
        break;

    case KeyCode::End:
        cursor = (int)line.size();

        Redraw(bus);
        break;

    case KeyCode::Up:
        HistoryPrevious(bus);
        break;

    case KeyCode::Down:
        HistoryNext(bus);
        break;

    // очищает строку ввода
    case KeyCode::Escape:
        line.clear();

        cursor = 0;

        Redraw(bus);
        break;

    case KeyCode::None:
        break;
    }
}
