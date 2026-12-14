#include "ShellTest.h"
#include "Bus.h"
#include "FileSystem.h"
#include "DimoGui.h"

#include <iostream>
#include <string>
#include <vector>


static int failures = 0;


static void Check(bool ok, const char* what)
{
    std::cout
        << (ok ? "  [PASS] " : "  [FAIL] ")
        << what
        << "\n";

    if (!ok)
    {
        failures++;
    }
}



static void Type(Bus& bus, const std::string& text)
{
    for (char c : text)
    {
        bus.shell.HandleKey(bus, KeyEvent{ KeyCode::Character, c });
    }
}



static void Press(Bus& bus, KeyCode code)
{
    bus.shell.HandleKey(bus, KeyEvent{ code, 0 });
}



static void Enter(Bus& bus, const std::string& text)
{
    Type(bus, text);

    Press(bus, KeyCode::Enter);
}



// весь экран подряд, строки без разделителей (позиция в строке = y*80+x)
static std::string ScreenText(VGA& vga)
{
    std::string s;

    for (int y = 0; y < VGA::Rows; y++)
    {
        for (int x = 0; x < VGA::Columns; x++)
        {
            s += vga.GetChar(x, y);
        }
    }

    return s;
}



// строка экрана под курсором без хвостовых пробелов
static std::string CursorLine(VGA& vga)
{
    std::string s;

    int y = vga.CursorY();

    for (int x = 0; x < VGA::Columns; x++)
    {
        s += vga.GetChar(x, y);
    }

    while (!s.empty() && s.back() == ' ')
    {
        s.pop_back();
    }

    return s;
}



static int CursorIndex(VGA& vga)
{
    return vga.CursorY() * VGA::Columns + vga.CursorX();
}



int RunShellTests()
{
    std::cout << "Shell line editing tests\n";

    failures = 0;


    Bus bus;

    std::vector<unsigned char> image =
    {
        'D', 'I', 'M', 'O', 1, 1, 0xFF
    };

    bus.disk.InitMemory(image);

    bus.fs.Mount(bus.disk);

    bus.shell.Start(bus);


    VGA& vga = bus.vga;

    int promptRow = vga.CursorY();


    // ---- редактирование ----

    Type(bus, "hello");

    Check(CursorLine(vga) == "DIMO> hello" && vga.CursorX() == 11,
        "typing appends to end");

    Press(bus, KeyCode::Left);
    Press(bus, KeyCode::Left);

    Type(bus, "X");

    Check(CursorLine(vga) == "DIMO> helXlo" && vga.CursorX() == 10,
        "Left + insert in the middle");

    Press(bus, KeyCode::Backspace);

    Check(CursorLine(vga) == "DIMO> hello" && vga.CursorX() == 9,
        "Backspace removes char left of cursor");

    // курсор после Backspace стоит между "hel" и "lo"
    Press(bus, KeyCode::Delete);

    Check(CursorLine(vga) == "DIMO> helo" && vga.CursorX() == 9,
        "Delete removes char right of cursor");

    Check(ScreenText(vga).find("DIMO> hello") == std::string::npos,
        "old characters are erased from screen");

    Press(bus, KeyCode::Home);

    Check(vga.CursorX() == 6 && vga.CursorY() == promptRow,
        "Home moves cursor to start of command");

    Press(bus, KeyCode::End);

    Check(vga.CursorX() == 10,
        "End moves cursor to end of command");

    Press(bus, KeyCode::Escape);

    Check(CursorLine(vga) == "DIMO>" && vga.CursorX() == 6,
        "Escape clears the line");


    // ---- команды и история ----

    Enter(bus, "ver");

    Check(ScreenText(vga).find("version 0.1 Alpha") != std::string::npos,
        "command executes on Enter");

    Enter(bus, "mem");
    Enter(bus, "vga");

    Press(bus, KeyCode::Up);

    Check(CursorLine(vga) == "DIMO> vga",
        "Up shows last command");

    Press(bus, KeyCode::Up);

    Check(CursorLine(vga) == "DIMO> mem",
        "Up again shows previous command");

    Press(bus, KeyCode::Up);

    Check(CursorLine(vga) == "DIMO> ver",
        "Up again shows first command");

    Press(bus, KeyCode::Up);

    Check(CursorLine(vga) == "DIMO> ver",
        "Up on the oldest command stays put");

    Press(bus, KeyCode::Down);
    Press(bus, KeyCode::Down);

    Check(CursorLine(vga) == "DIMO> vga",
        "Down walks forward through history");

    Press(bus, KeyCode::Down);

    Check(CursorLine(vga) == "DIMO>",
        "Down past the newest returns empty draft");

    Type(bus, "ab");
    Press(bus, KeyCode::Up);

    Check(CursorLine(vga) == "DIMO> vga",
        "Up from draft shows history");

    Press(bus, KeyCode::Down);

    Check(CursorLine(vga) == "DIMO> ab",
        "draft is restored when leaving history");

    Press(bus, KeyCode::Escape);


    // пустая команда не попадает в историю
    Press(bus, KeyCode::Enter);
    Press(bus, KeyCode::Up);

    Check(CursorLine(vga) == "DIMO> vga",
        "empty command is not added to history");


    // ---- редактирование из истории и повторный запуск ----

    Press(bus, KeyCode::Escape);

    Enter(bus, "touch t1.txt");

    Check(bus.fs.Exists("t1.txt"),
        "touch executes");

    Press(bus, KeyCode::Up);

    Check(CursorLine(vga) == "DIMO> touch t1.txt",
        "touch command recalled from history");

    // стираем "t1.txt" (6 символов), остаётся "touch "
    for (int i = 0; i < 6; i++)
    {
        Press(bus, KeyCode::Backspace);
    }

    Type(bus, "t2.txt");

    Check(CursorLine(vga) == "DIMO> touch t2.txt",
        "recalled command can be edited");

    Press(bus, KeyCode::Enter);

    Check(bus.fs.Exists("t2.txt") && bus.fs.Exists("t1.txt"),
        "edited recalled command runs as new command");

    Check(bus.fs.Exists("t2.txt"),
        "t2.txt created by edited command");


    // ---- длинная команда с переносом строк ----

    Enter(bus, "clear");

    int start = vga.CursorY();

    Check(start == promptRow,
        "clear puts prompt back at top");

    Type(bus, "write long.txt ");

    std::string payload(100, 'x');

    Type(bus, payload);

    int expectedEnd = start * VGA::Columns + 6 + 15 + 100;

    Check(CursorIndex(vga) == expectedEnd,
        "cursor wraps correctly over screen line");

    Press(bus, KeyCode::Left);

    Check(CursorIndex(vga) == expectedEnd - 1,
        "Left across screen line boundary");

    Press(bus, KeyCode::End);

    // Backspace через границу строки (80 колонок)
    for (int i = 0; i < 42; i++)
    {
        Press(bus, KeyCode::Backspace);
    }

    // 115 символов минус 42 = 73: курсор переходит с начала второй строки на конец первой
    Check(CursorIndex(vga) == start * VGA::Columns + 6 + 73,
        "Backspace across screen line boundary keeps cursor index");

    Check(vga.GetChar(0, start + 1) == ' ' && vga.GetChar(79, start) == ' ',
        "erased cells beyond new end are blank");

    Press(bus, KeyCode::Enter);

    Check(bus.fs.Exists("long.txt"),
        "long command with wrapped text runs");

    std::string content;

    bus.fs.ReadFile("long.txt", content);

    Check(content.size() == 58,
        "long text stored with full length after editing");


    // ---- прокрутка экрана во время редактирования ----

    // пустые Enter двигают приглашение к низу экрана
    for (int i = 0; i < 14; i++)
    {
        Press(bus, KeyCode::Enter);
    }

    Type(bus, std::string(200, 'b'));

    std::string screen = ScreenText(vga);

    std::string marker = "DIMO> " + std::string(200, 'b');

    size_t at = screen.find(marker);

    Check(at != std::string::npos,
        "200 chars visible across scrolled screen");

    Check(at != std::string::npos &&
          CursorIndex(vga) - (int)at == 6 + 200,
        "cursor stays aligned after screen scroll");

    Press(bus, KeyCode::Backspace);

    screen = ScreenText(vga);

    Check(at != std::string::npos &&
          CursorIndex(vga) - (int)screen.find("DIMO> " + std::string(199, 'b')) == 6 + 199,
        "Backspace after scroll keeps cursor aligned");


    // ---- графическая оболочка DimoboxOS: консоль выполняет команды DIMO>, файлы — с DimoFS ----

    bus.fs.WriteFile("gui.txt", "green desktop");

    std::vector<std::string> files;
    std::vector<std::string> console = DimoGuiConsole(bus, "cat gui.txt", &files);

    bool printed = false;

    for (const std::string& line : console)
    {
        printed = printed || line.find("green desktop") != std::string::npos;
    }

    bool listed = false;

    for (const std::string& name : files)
    {
        listed = listed || name == "gui.txt";
    }

    Check(printed && listed && !console.empty() && console[0] == "DIMO> cat gui.txt",
        "gui: console window runs DIMO> commands, file manager sees DimoFS");


    std::cout
        << (failures == 0 ? "All tests passed.\n" : "Tests FAILED.\n");

    return failures;
}
