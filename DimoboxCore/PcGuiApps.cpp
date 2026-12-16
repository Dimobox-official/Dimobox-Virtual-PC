#include "PcGui.h"
#include "PcEmblem.h"
#include "PcMachine.h"
#include "PcShell.h"
#include "PcBootLogo.h"
#include "Lang.h"
#include "PcGuiText.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <random>


// Рабочий стол графической оболочки Dimobox Core: панель задач и окна приложений
// поверх файлового менеджера. Окна перетаскиваются за заголовок, закрываются кнопкой x или Esc.


namespace
{

    const uint32_t Face = 0xF0F2F5;
    const uint32_t Shadow = 0xB4BCC8;
    const uint32_t Black = 0x1C2430;
    const uint32_t White = 0xFFFFFF;
    const uint32_t Navy = 0x2F6FD0;
    const uint32_t Gray = 0x9AA4B2;
    const uint32_t Red = 0xC00000;
    const uint32_t Silver = 0xAAAAAA;

    // команды окон и панели задач
    enum
    {
        CmdTaskFiles = 3000,
        CmdTaskApp = 3150,          // + номер приложения
        CmdClose = 3170,            // + номер окна
        CmdNoteNew = 3100, CmdNoteOpen, CmdNoteSave, CmdNoteSaveAs, CmdNoteRun,
        CmdMinesNew = 3200,
        CmdSong = 3300,             // + номер мелодии
        CmdWinMin = 3700,           // + номер окна: свернуть
        CmdWinMax = 3720,           // + номер окна: развернуть / восстановить
        CmdSongStop = 3399,
        CmdWav = 3390,              // Музыка: проиграть выбранный .WAV
        CmdBrowser = 3800,          // + команда браузера
        CmdPaint = 3900,            // + команда рисования
        CmdSnakeNew = 3950,
        CmdMedia = 4000,            // фото 4000.., плеер 4020.. (плейлист 4100..), видео 4070..
    };

    const char* const AppTitles[19] = { "Notepad", "Minesweeper", "Console", "Music", "Calculator", "System", "Browser", "Paint", "Clock", "Snake",
        "Photos", "Player", "Video", "Settings", "Application", "Application", "Application", "Application", "App Store" };

    // значки приложений: цвет и символ; последний (10) — файловый менеджер
    const uint32_t AppColors[20] = { 0x3D8BE8, 0x6B7A8F, 0x1E2633, 0xE0533D, 0x3AA867, 0x8A5BD6, 0x1F9BD1, 0xD9468F, 0x5C6BC0, 0x43A047,
        0x00A99D, 0xF57C00, 0xC62828, 0x546E7A, 0x008C96, 0x008C96, 0x008C96, 0x008C96, 0x25A36F, 0xE8A23D };

    const char* const AppGlyphs[20] = { "≡", "*", ">_", "\x0E", "=", "i", "@", "~", "\x0F", "S", "\xDB", "\x0D", "\x10", "\x0F", "A", "A", "A", "A", "+", "\x04" };

    // файловый менеджер в меню «Пуск» и на рабочем столе
    const int FilesItem = 50;
    const int FilesIcon = 19;

    // меню «Пуск» и значки рабочего стола
    enum
    {
        CmdStart = 3040, CmdMinimize = 3030, CmdFilesClose = 3031, CmdFilesMax = 3032,
        CmdMenu = 3400,             // + пункт
        CmdIcon = 3500,             // + значок
        CmdCalc = 3600,             // + символ клавиши
    };

    const int TitleHeight = 22;

    // окно, которому принадлежит кнопка
    int OwnerOf(int command)
    {
        if (command >= CmdClose && command < CmdClose + PcCoreGui::AppCount)
        {
            return command - CmdClose;
        }

        if (command >= CmdWinMin && command < CmdWinMin + PcCoreGui::AppCount)
        {
            return command - CmdWinMin;
        }

        if (command >= CmdWinMax && command < CmdWinMax + PcCoreGui::AppCount)
        {
            return command - CmdWinMax;
        }

        if (command >= CmdMedia && command < CmdMedia + 20)
        {
            return 10;
        }

        if ((command >= CmdMedia + 20 && command < CmdMedia + 70) || (command >= CmdMedia + 100 && command < CmdMedia + 400))
        {
            return 11;
        }

        if (command >= CmdMedia + 70 && command < CmdMedia + 100)
        {
            return 12;
        }

        if (command >= CmdMedia + 400 && command < CmdMedia + 500)
        {
            return 13;
        }

        if (command >= 4600 && command < 4700) return 18;

        if (command >= CmdBrowser && command < CmdBrowser + 100)
        {
            return 6;
        }

        if (command >= CmdPaint && command < CmdPaint + 50)
        {
            return 7;
        }

        if (command == CmdSnakeNew)
        {
            return 9;
        }

        if (command >= CmdNoteNew && command < CmdNoteNew + 100)
        {
            return 0;
        }

        if (command >= CmdMinesNew && command < CmdMinesNew + 100)
        {
            return 1;
        }

        if (command >= CmdSong && command <= CmdSongStop)
        {
            return 3;
        }

        if (command >= CmdCalc && command < CmdCalc + 256)
        {
            return 4;
        }

        return -1;
    }


    uint64_t NowMs()
    {
        using namespace std::chrono;

        return (uint64_t)duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
    }


    // ноты (Гц)
    enum : uint16_t
    {
        R = 0,
        C4 = 262, D4 = 294, E4 = 330, F4 = 349, G4 = 392, Gs4 = 415, A4 = 440, B4 = 494,
        C5 = 523, D5 = 587, Ds5 = 622, E5 = 659, F5 = 698, G5 = 784, A5 = 880, B5 = 988, C6 = 1047,
    };

    struct Song
    {
        const char* name;
        std::vector<std::pair<uint16_t, uint16_t>> notes;     // частота, длительность (мс)
    };

    // народные и классические мелодии (общественное достояние)
    const std::vector<Song>& Songs()
    {
        static const std::vector<Song> songs =
        {
            { "Dimobox startup", { { C5, 110 }, { E5, 110 }, { G5, 110 }, { C6, 330 } } },
            { "Ode to Joy (Beethoven)", {
                { E4, 300 }, { E4, 300 }, { F4, 300 }, { G4, 300 }, { G4, 300 }, { F4, 300 }, { E4, 300 }, { D4, 300 },
                { C4, 300 }, { C4, 300 }, { D4, 300 }, { E4, 300 }, { E4, 450 }, { D4, 150 }, { D4, 600 },
                { E4, 300 }, { E4, 300 }, { F4, 300 }, { G4, 300 }, { G4, 300 }, { F4, 300 }, { E4, 300 }, { D4, 300 },
                { C4, 300 }, { C4, 300 }, { D4, 300 }, { E4, 300 }, { D4, 450 }, { C4, 150 }, { C4, 600 } } },
            { "Korobeiniki (folk)", {
                { E5, 400 }, { B4, 200 }, { C5, 200 }, { D5, 400 }, { C5, 200 }, { B4, 200 },
                { A4, 400 }, { A4, 200 }, { C5, 200 }, { E5, 400 }, { D5, 200 }, { C5, 200 },
                { B4, 600 }, { C5, 200 }, { D5, 400 }, { E5, 400 }, { C5, 400 }, { A4, 400 }, { A4, 800 } } },
            { "Fur Elise (Beethoven)", {
                { E5, 180 }, { Ds5, 180 }, { E5, 180 }, { Ds5, 180 }, { E5, 180 }, { B4, 180 }, { D5, 180 }, { C5, 180 },
                { A4, 360 }, { R, 180 }, { C4, 180 }, { E4, 180 }, { A4, 180 }, { B4, 360 }, { R, 180 },
                { E4, 180 }, { Gs4, 180 }, { B4, 180 }, { C5, 360 } } },
            { "Twinkle, Twinkle (folk)", {
                { C4, 300 }, { C4, 300 }, { G4, 300 }, { G4, 300 }, { A4, 300 }, { A4, 300 }, { G4, 600 },
                { F4, 300 }, { F4, 300 }, { E4, 300 }, { E4, 300 }, { D4, 300 }, { D4, 300 }, { C4, 600 } } },
            { "C major scale", {
                { C4, 200 }, { D4, 200 }, { E4, 200 }, { F4, 200 }, { G4, 200 }, { A4, 200 }, { B4, 200 }, { C5, 400 } } },
        };

        return songs;
    }

}



// ============================================================
// Окна
// ============================================================

PcCoreGui::WindowInfo PcCoreGui::GetWindowInfo(int index) const
{
    if (index < -1 || index >= AppCount)
    {
        return {};
    }

    const Window& win = index < 0 ? filesWin : windows[index];
    bool open = index < 0 ? filesVisible || filesWin.w > 0 : win.open;
    bool visible = index < 0 ? filesVisible :
        open && std::find(zorder.begin(), zorder.end(), index) != zorder.end();
    return { win.x, win.y, win.w, win.h, open, visible, win.maximized, visible && focus == index };
}


// Проводник участвует в том же порядке перекрытия, но хранится отдельно от приложений.
void PcCoreGui::FocusFiles()
{
    filesVisible = true;
    EnsureFilesWindow();
    filesZ = (int)zorder.size();
    focus = -1;
    dirty = true;
}


void PcCoreGui::RemoveFromZOrder(int index)
{
    auto it = std::find(zorder.begin(), zorder.end(), index);
    if (it != zorder.end())
    {
        if (it - zorder.begin() < filesZ)
        {
            filesZ--;
        }
        zorder.erase(it);
    }
}


int PcCoreGui::TopWindowFocus() const
{
    return zorder.empty() || (filesVisible && filesZ == (int)zorder.size()) ? -1 : zorder.back();
}


void PcCoreGui::MinimizeFiles()
{
    filesVisible = false;
    if (dragWindow == 100)
    {
        dragWindow = -1;
        resizeEdges = 0;
    }
    focus = TopWindowFocus();
    dirty = true;
}


int PcCoreGui::CaptionCommand(int index, int x, int y) const
{
    const Window& win = index == 100 ? filesWin : windows[index];
    int top = win.y + (index == 100 ? 4 : 3);
    if (y < top || y >= top + 18)
    {
        return 0;
    }

    int closeX = win.x + win.w - (index == 100 ? 26 : 24);
    for (int button = 0; button < 3; button++)
    {
        int bx = closeX - button * 24;
        if (x >= bx && x < bx + 20)
        {
            if (index == 100)
            {
                return button == 0 ? CmdFilesClose : button == 1 ? CmdFilesMax : CmdMinimize;
            }
            return (button == 0 ? CmdClose : button == 1 ? CmdWinMax : CmdWinMin) + index;
        }
    }
    return 0;
}


int PcCoreGui::ResizeAt(int x, int y, int& index) const
{
    index = -1;
    if (x < 0 || x >= width || y < 0 || y >= Bottom() || contextOpen || startOpen ||
        (dialog != Dialog::None && filesVisible))
    {
        return 0;
    }

    // Видимая кнопка заголовка имеет приоритет даже над внешней зоной соседнего окна.
    int under = WindowAt(x, y);
    int owner = under >= 0 ? under : InFiles(x, y) ? 100 : -1;
    if (owner >= 0 && CaptionCommand(owner, x, y))
    {
        return 0;
    }

    // Полоса 10 точек: 6 снаружи и 4 внутри рамки; рабочая область начинается дальше.
    // У углов направление выбирается в пределах 12 точек вдоль рамки.
    auto hit = [&](const Window& win, int owner)
    {
        bool inside = x >= win.x && x < win.x + win.w && y >= win.y && y < win.y + win.h;
        if (win.maximized || win.w <= 0 || win.h <= 0)
        {
            return inside ? 0 : -1;
        }
        if (x < win.x - 6 || x >= win.x + win.w + 6 || y < win.y - 6 || y >= win.y + win.h + 6)
        {
            return -1;
        }
        if (CaptionCommand(owner, x, y))
        {
            return 0;
        }
        int edges = 0;
        if (x < win.x + 4)
        {
            edges |= ResizeLeft;
        }
        if (x >= win.x + win.w - 4)
        {
            edges |= ResizeRight;
        }
        if (y < win.y + 4)
        {
            edges |= ResizeTop;
        }
        if (y >= win.y + win.h - 4)
        {
            edges |= ResizeBottom;
        }
        if (edges)
        {
            if (x < win.x + 12)
            {
                edges |= ResizeLeft;
            }
            if (x >= win.x + win.w - 12)
            {
                edges |= ResizeRight;
            }
            if (y < win.y + 12)
            {
                edges |= ResizeTop;
            }
            if (y >= win.y + win.h - 12)
            {
                edges |= ResizeBottom;
            }
            index = owner;
        }
        return edges;
    };

    for (int pos = (int)zorder.size(); pos >= 0; pos--)
    {
        if (filesVisible && pos == filesZ)
        {
            int edges = hit(filesWin, 100);
            if (edges >= 0)
            {
                return edges;
            }
        }
        if (pos > 0)
        {
            int owner = zorder[(size_t)pos - 1];
            int edges = hit(windows[owner], owner);
            if (edges >= 0)
            {
                return edges;
            }
        }
    }
    return 0;
}


void PcCoreGui::ResizeDraggedWindow(Window& win, int x, int y)
{
    const Window& start = resizeStart;
    int left = start.x, top = start.y, right = start.x + start.w, bottom = start.y + start.h;
    // Маленькие приложения не скачут к 320 точкам уже при первом нажатии.
    int baseW = dragWindow == 100 ? 580 : dragWindow == (int)App::Mines ? 204 :
        dragWindow == (int)App::Calc ? 236 : dragWindow == (int)App::Clock ? 300 : 320;
    int minW = std::min(baseW, start.w);
    int minH = std::min(dragWindow == 100 ? 380 : 240, start.h);
    int dx = x - resizeMouseX, dy = y - resizeMouseY;

    if (resizeEdges & ResizeLeft)

    {

        left = std::clamp(start.x + dx, 0, right - minW);

    }
    if (resizeEdges & ResizeRight)
    {
        right = std::clamp(start.x + start.w + dx, left + minW, width);
    }
    if (resizeEdges & ResizeTop)
    {
        top = std::clamp(start.y + dy, 0, bottom - minH);
    }
    if (resizeEdges & ResizeBottom)
    {
        bottom = std::clamp(start.y + start.h + dy, top + minH, Bottom());
    }
    win.x = left;
    win.y = top;
    win.w = right - left;
    win.h = bottom - top;
}


void PcCoreGui::Client(int index, int& x, int& y, int& w, int& h) const
{
    const Window& win = windows[index];

    x = win.x + 4;
    y = win.y + TitleHeight + 4;
    w = win.w - 8;
    h = win.h - TitleHeight - 8;
}


void PcCoreGui::OpenApp(App app)
{
    int index = (int)app;

    Window& win = windows[index];

    if (!win.open)
    {
        static const int sizes[19][2] = { { 520, 340 }, { 9 * 20 + 24, 9 * 20 + 74 }, { 560, 320 }, { 340, 330 }, { 236, 300 }, { 460, 330 },
            { 680, 470 }, { 560, 420 }, { 300, 340 }, { 24 * 14 + 8, 18 * 14 + 66 }, { 620, 460 }, { 420, 430 }, { 660, 470 }, { 470, 520 }, { 640, 440 }, { 640, 440 }, { 640, 440 }, { 640, 440 }, { 700, 480 } };

        win.w = std::min(sizes[index][0], width - 20);
        win.h = std::min(sizes[index][1], Bottom() - 20);
        // лесенкой, но целиком на экране (браузер при 800x600 уезжал за край: полоса прокрутки и низ окна были недоступны)
        win.x = std::clamp((width - win.w) / 2 - 60 + index * 40, 10, std::max(10, width - win.w - 10));
        win.y = std::clamp((Bottom() - win.h) / 2 - 50 + index * 30, 10, std::max(10, Bottom() - win.h - 10));
        win.open = true;

        if (app == App::Mines && mineFirst)
        {
            MinesReset();
        }

        if (app == App::Browser && browserUrl.empty())
        {
            BrowserOpen("about:home");
        }

        if (app == App::Snake && snake.empty())
        {
            SnakeReset();
        }

        if (app == App::Console && consoleLines.empty())
        {
            ConsolePrint("Dimobox Core console. Commands as in the full-screen shell; type help.");
            ConsolePrint("Programs (.COM) start in the full-screen console. exit closes this window.");
        }
    }

    FocusApp(index);
}


void PcCoreGui::FocusApp(int index)
{
    RemoveFromZOrder(index);
    zorder.push_back(index);

    focus = index;
    dirty = true;
}


void PcCoreGui::MinimizeApp(int index)
{
    if (dragWindow == index)
    {
        dragWindow = -1;
        resizeEdges = 0;
    }

    // окно остаётся открытым (кнопка на панели задач), но не рисуется и не получает щелчков
    RemoveFromZOrder(index);

    focus = TopWindowFocus();
    dirty = true;
}


void PcCoreGui::ToggleMaximize(int index)
{
    if (dragWindow == index)
    {
        dragWindow = -1;
        resizeEdges = 0;
    }

    Window& win = windows[index];

    if (win.maximized)
    {
        win.x = win.rx;
        win.y = win.ry;
        win.w = win.rw;
        win.h = win.rh;
        win.maximized = false;
    }
    else
    {
        win.rx = win.x;
        win.ry = win.y;
        win.rw = win.w;
        win.rh = win.h;
        win.x = 0;
        win.y = 0;
        win.w = width;
        win.h = Bottom();
        win.maximized = true;
    }

    FocusApp(index);
}


void PcCoreGui::CloseApp(int index)
{
    if (dragWindow == index)
    {
        dragWindow = -1;
        resizeEdges = 0;
    }

    if ((index >= (int)App::External && index < (int)App::External + 4)) externalApps[index - (int)App::External].reset();

    windows[index].maximized = false;

    windows[index].open = false;

    RemoveFromZOrder(index);

    if (index == (int)App::Music)
    {
        StopMelody();
    }

    focus = TopWindowFocus();
    dirty = true;
}


int PcCoreGui::WindowAt(int x, int y) const
{
    for (int pos = (int)zorder.size(); pos >= 0; pos--)
    {
        if (pos == filesZ && InFiles(x, y))
        {
            return -1;
        }
        if (pos > 0)
        {
            int index = zorder[(size_t)pos - 1];
            const Window& win = windows[index];
            if (x >= win.x && x < win.x + win.w && y >= win.y && y < win.y + win.h)
            {
                return index;
            }
        }
    }
    return -1;
}


// ============================================================
// Рисование
// ============================================================

void PcCoreGui::DrawApps()
{

    for (int pos = 0; pos <= (int)zorder.size(); pos++)
    {
        if (filesVisible && pos == filesZ)
        {
            DrawFiles();
        }
        if (pos < (int)zorder.size())
        {
            DrawWindow(zorder[(size_t)pos]);
        }
    }

    DrawTaskbar();
    DrawContextMenu();
}


void PcCoreGui::TaskButton(int x, int y, int w, const std::string& label, bool active, int command)
{
    if (active)
    {
        Gradient(x, y, w, 24, Dk(0x3E5470), Dk(0x2C3E57));
        Fill(x, y + 22, w, 2, Dk(0x5EA2FF));
    }
    else
    {
        Gradient(x, y, w, 24, Dk(0x2A3546), Dk(0x222C3A));
    }

    int oldX = textClipX, oldY = textClipY, oldW = textClipW, oldH = textClipH;
    textClipX = x + 2;
    textClipY = y;
    textClipW = std::max(0, w - 4);
    textClipH = 24;
    Text(x + std::max(2, (w - TextWidth(label)) / 2), y + 4, label, active ? Dk(White) : Dk(0xC9D3E0));
    textClipX = oldX;
    textClipY = oldY;
    textClipW = oldW;
    textClipH = oldH;

    appButtons.push_back({ x, y, w, 24, command, label });
}


void PcCoreGui::DrawTaskbar()
{
    int y = Bottom();

    Gradient(0, y, width, TaskbarHeight, Dk(0x253144), Dk(0x161E2A));
    Fill(0, y, width, 1, Dk(0x4A5A72));

    // кнопка «Dimobox» с кубиком
    int sx = 4, sw = 96;

    Gradient(sx, y + 3, sw, 24, startOpen ? Dk(0x5E9BF0) : Dk(0x3F7FE0), startOpen ? Dk(0x2F6FD0) : Dk(0x2459B0));
    PcEmblem::Draw(Frame(), width, height, sx + 14, y + 15, 8);
    TextStyle(sx + 26, y + 6, "Dimobox", Dk(White), 1);
    appButtons.push_back({ sx, y + 3, sw, 24, CmdStart, "Dimobox" });

    int x = sx + sw + 8;

    TaskButton(x, y + 3, 64, "\x04 Files", filesVisible && focus < 0, CmdTaskFiles);
    x += 68;

    int openCount = 0;
    for (const Window& win : windows)
    {
        if (win.open)
        {
            openCount++;
        }
    }
    int taskWidth = openCount ? std::max(1, (width - x - 90) / openCount - 4) : 120;

    for (int i = 0; i < AppCount; i++)
    {
        if (!windows[i].open)
        {
            continue;
        }

        std::string label = (i >= (int)App::External && i < (int)App::External + 4) && externalApps[i - (int)App::External] ?
            externalApps[i - (int)App::External]->title : AppTitles[i];
        int w = std::min(taskWidth, std::min(120, TextWidth(label) + 24));

        TaskButton(x, y + 3, w, label, focus == i, CmdTaskApp + i);
        x += w + 4;
    }

    // часы ВМ и значок звука
    std::time_t now = host.Time();
    std::tm t = {};

    localtime_s(&t, &now);

    char clock[16];

    std::snprintf(clock, sizeof(clock), "%02d:%02d", t.tm_hour, t.tm_min);

    int cw = TextWidth(clock);

    Text(width - cw - 12, y + 7, clock, Dk(White));

    if (melodyIndex >= 0)
    {
        Text(width - cw - 34, y + 7, "\x0E", Dk(0x9FE7FF));
    }

    if (startOpen)
    {
        DrawStartMenu();
    }
}

void PcCoreGui::DrawWindow(int index)
{
    Window& win = windows[index];

    bool active = focus == index;

    // тень, рамка, заголовок с градиентом
    for (int s = 1; s <= 5; s++)
    {
        Fill(win.x + s, win.y + win.h + s - 1, win.w, 1, 0x26303C + 0x0E0E0E * s);
        Fill(win.x + win.w + s - 1, win.y + s, 1, win.h, 0x26303C + 0x0E0E0E * s);
    }

    Fill(win.x, win.y, win.w, win.h, Face);
    Fill(win.x - 1, win.y - 1, win.w + 2, 1, 0x4C5B70);
    Fill(win.x - 1, win.y + win.h, win.w + 2, 1, 0x4C5B70);
    Fill(win.x - 1, win.y, 1, win.h, 0x4C5B70);
    Fill(win.x + win.w, win.y, 1, win.h, 0x4C5B70);

    Gradient(win.x, win.y, win.w, TitleHeight + 3, active ? accentTop : 0xB9C2CE, active ? accentBottom : 0xA3ADBB);

    // значок приложения в заголовке
    if (index >= (int)App::External && index < (int)App::External + 4 && externalApps[index - (int)App::External] &&
        !externalPath[index - (int)App::External].empty())
    {
        DrawDappIcon(externalDrive[index - (int)App::External], externalPath[index - (int)App::External], win.x + 5, win.y + 4, 17);
    }
    else
    {
        DrawIcon(AppIconKind(index), win.x + 5, win.y + 4, 17, AppColors[index]);
    }

    std::string title = (index >= (int)App::External && index < (int)App::External + 4) && externalApps[index - (int)App::External] ? externalApps[index - (int)App::External]->title : AppTitles[index];

    if (index == (int)App::Notepad)
    {
        title += " - " + (notePath.empty() ? std::string("Untitled") : std::string(1, noteDrive) + ":" + notePath) +
            (noteModified ? " *" : "");
    }

    const int titleClipX = textClipX, titleClipY = textClipY;
    const int titleClipW = textClipW, titleClipH = textClipH;
    textClipX = win.x + 26;
    textClipY = win.y;
    textClipW = std::max(0, win.w - 100);
    textClipH = TitleHeight + 3;
    TextStyle(win.x + 26, win.y + 4, title, White, 3);
    textClipX = titleClipX;
    textClipY = titleClipY;
    textClipW = titleClipW;
    textClipH = titleClipH;

    // три кнопки: свернуть, развернуть / восстановить, закрыть
    int bx = win.x + win.w - 22;

    Fill(bx - 2, win.y + 3, 20, 18, active ? 0xE0533D : 0x9AA4B2);
    Text(bx + 4, win.y + 3, "x", White);
    appButtons.push_back({ bx - 2, win.y + 3, 20, 18, CmdClose + index, "x" });

    int mx = bx - 24;

    Fill(mx - 2, win.y + 3, 20, 18, active ? 0x3F73C4 : 0x9AA4B2);
    Fill(mx + 2, win.y + 6, 12, 10, White);
    Fill(mx + 4, win.y + (win.maximized ? 10 : 9), 8, win.maximized ? 4 : 5, active ? 0x3F73C4 : 0x9AA4B2);
    appButtons.push_back({ mx - 2, win.y + 3, 20, 18, CmdWinMax + index, "[]" });

    int nx = mx - 24;

    Fill(nx - 2, win.y + 3, 20, 18, active ? 0x3F73C4 : 0x9AA4B2);
    Fill(nx + 2, win.y + 15, 12, 2, White);
    appButtons.push_back({ nx - 2, win.y + 3, 20, 18, CmdWinMin + index, "_" });

    int x, y, w, h;

    Client(index, x, y, w, h);

    int oldClipX = textClipX;
    int oldClipY = textClipY;
    int oldClipW = textClipW;
    int oldClipH = textClipH;

    textClipX = x;
    textClipY = y;
    textClipW = w;
    textClipH = h;

    if ((index >= (int)App::External && index < (int)App::External + 4)) DrawExternal(index, x, y, w, h);
    else switch ((App)index)
    {
    case App::Notepad: DrawNotepad(x, y, w, h); break;
    case App::Mines: DrawMines(x, y, w, h); break;
    case App::Console: DrawConsole(x, y, w, h); break;
    case App::Music: DrawMusic(x, y, w, h); break;
    case App::Calc: DrawCalc(x, y, w, h); break;
    case App::System: DrawSystem(x, y, w, h); break;
    case App::Browser: DrawBrowser(x, y, w, h); break;
    case App::Paint: DrawPaint(x, y, w, h); break;
    case App::Clock: DrawClock(x, y, w, h); break;
    case App::Snake: DrawSnake(x, y, w, h); break;
    case App::Photos: DrawPhotos(x, y, w, h); break;
    case App::Player: DrawPlayer(x, y, w, h); break;
    case App::Video: DrawVideo(x, y, w, h); break;
    case App::Settings: DrawSettings(x, y, w, h); break;
    case App::Store: DrawStore(x, y, w, h); break;
    }

    textClipX = oldClipX;
    textClipY = oldClipY;
    textClipW = oldClipW;
    textClipH = oldClipH;
}


void PcCoreGui::DrawNotepad(int x, int y, int w, int h)
{
    // кнопки
    const std::pair<const char*, int> tools[] =
    {
        { "New", CmdNoteNew }, { "Open", CmdNoteOpen }, { "Save", CmdNoteSave }, { "Save as", CmdNoteSaveAs },
    };

    int bx = x + 2;

    for (const auto& t : tools)
    {
        int bw = TextWidth(t.first) + 14;

        DrawButton(bx, y + 2, bw, 20, t.first, false);
        appButtons.push_back({ bx, y + 2, bw, 20, t.second, t.first });
        bx += bw + 5;
    }

    if (notePath.size() >= 5 && notePath.substr(notePath.size() - 5) == ".dapp")
    {
        int bw = TextWidth("Run") + 16;
        DrawButton(bx, y + 2, bw, 20, "Run", false);
        appButtons.push_back({bx, y + 2, bw, 20, CmdNoteRun, "Run"});
    }

    int top = y + 26;
    int textH = h - 26 - 20;

    Fill(x, top, w, textH, White);
    Bevel(x, top, w, textH, false);

    int rows = (textH - 4) / 16;
    int cols = (w - 8) / 8;

    if (noteRow < noteTop)
    {
        noteTop = noteRow;
    }

    if (noteRow >= noteTop + rows)
    {
        noteTop = noteRow - rows + 1;
    }

    if (noteCol < noteLeft)
    {
        noteLeft = noteCol;
    }

    if (noteCol >= noteLeft + cols)
    {
        noteLeft = noteCol - cols + 1;
    }

    for (int r = 0; r < rows && noteTop + r < (int)noteLines.size(); r++)
    {
        const std::string& line = noteLines[noteTop + r];

        if ((int)line.size() > noteLeft)
        {
            TextStyle(x + 4, top + 2 + r * 16, line.substr(noteLeft, cols), Black, 2);
        }
    }

    // курсор
    if (focus == (int)App::Notepad && !noteNaming)
    {
        Fill(x + 4 + (noteCol - noteLeft) * 8, top + 2 + (noteRow - noteTop) * 16, 2, 16, Black);
    }

    // строка состояния или ввод имени файла
    int sy = y + h - 18;

    Fill(x, sy, w, 18, Face);

    if (noteNaming)
    {
        std::string prompt = "Save as " + PanePath(active) + (panes[active].path == "\\" ? "" : "\\");

        Text(x + 4, sy + 1, prompt, Black);

        int ix = x + 4 + (int)prompt.size() * 8;

        Fill(ix, sy, std::max(8, w - (ix - x) - 4), 18, White);
        TextStyle(ix + 2, sy + 1, noteName + "_", Black, 2);
    }
    else
    {
        std::string s = "Ln " + std::to_string(noteRow + 1) + ", Col " + std::to_string(noteCol + 1);

        if (!noteStatus.empty())
        {
            s += "   " + noteStatus;
        }

        Text(x + 4, sy + 1, s.substr(0, (size_t)(w / 8 - 1)), Black);
    }
}


void PcCoreGui::DrawMines(int x, int y, int w, int h)
{
    (void)h;

    int flags = 0;

    for (uint8_t c : mineCell)
    {
        flags += (c & 4) ? 1 : 0;
    }

    // счётчик мин, кнопка новой игры, время
    Fill(x + 4, y + 4, 40, 24, Black);
    Text(x + 8, y + 8, std::to_string(MineCount - flags), 0xFF2020);

    const char* face = mineState == 1 ? ":(" : (mineState == 2 ? "B)" : ":)");

    int fx = x + w / 2 - 16;

    DrawButton(fx, y + 4, 32, 24, face, false);
    appButtons.push_back({ fx, y + 4, 32, 24, CmdMinesNew, face });

    int seconds = mineFirst ? 0 : (mineState == 0 ? (int)((NowMs() - mineStartMs) / 1000) : mineSecond);

    Fill(x + w - 44, y + 4, 40, 24, Black);
    Text(x + w - 40, y + 8, std::to_string(std::min(seconds, 999)), 0xFF2020);

    static const uint32_t numberColors[9] =
    {
        0, 0x0000FF, 0x008000, 0xFF0000, 0x000080, 0x800000, 0x008080, 0x000000, 0x808080,
    };

    int gx = x + (w - MineCols * 20) / 2;
    int gy = y + 36;

    for (int r = 0; r < MineRows; r++)
    {
        for (int c = 0; c < MineCols; c++)
        {
            uint8_t cell = mineCell[r * MineCols + c];

            int cx = gx + c * 20;
            int cy = gy + r * 20;

            bool showMine = (cell & 1) && (mineState != 0);

            if (cell & 2 || showMine)
            {
                Fill(cx, cy, 20, 20, (cell & 1) && (cell & 2) ? Red : Silver);
                Fill(cx, cy, 20, 1, Gray);
                Fill(cx, cy, 1, 20, Gray);

                if (cell & 1)
                {
                    Fill(cx + 6, cy + 6, 8, 8, Black);
                    Fill(cx + 9, cy + 3, 2, 14, Black);
                    Fill(cx + 3, cy + 9, 14, 2, Black);
                    Fill(cx + 7, cy + 7, 2, 2, White);
                    continue;
                }

                int n = 0;

                for (int dr = -1; dr <= 1; dr++)
                {
                    for (int dc = -1; dc <= 1; dc++)
                    {
                        int rr = r + dr, cc = c + dc;

                        if (rr >= 0 && rr < MineRows && cc >= 0 && cc < MineCols && (mineCell[rr * MineCols + cc] & 1))
                        {
                            n++;
                        }
                    }
                }

                if (n > 0)
                {
                    std::string d(1, (char)('0' + n));

                    Text(cx + 6, cy + 2, d, numberColors[n]);
                    Text(cx + 7, cy + 2, d, numberColors[n]);
                }
            }
            else
            {
                Fill(cx, cy, 20, 20, Face);
                Bevel(cx, cy, 20, 20, true);
                Bevel(cx + 1, cy + 1, 18, 18, true);

                if (cell & 4)
                {
                    // флажок
                    Fill(cx + 9, cy + 4, 2, 11, Black);
                    Fill(cx + 5, cy + 14, 10, 2, Black);
                    Fill(cx + 5, cy + 4, 4, 6, Red);
                    Fill(cx + 7, cy + 5, 2, 4, Red);
                }
            }
        }
    }

    const char* hint = mineState == 1 ? "Boom! Press :) to play again" :
        (mineState == 2 ? "You win!" : "Left: open   Right: flag");

    Text(x + 4, gy + MineRows * 20 + 6, hint, mineState == 2 ? Navy : Black);
}


void PcCoreGui::DrawConsole(int x, int y, int w, int h)
{
    Fill(x, y, w, h, Dk(Black));

    int cols = std::max(1, (w - 8) / 8);
    int rows = std::max(1, (h - 4) / 16);

    // строки с переносом, затем строка ввода
    std::vector<std::pair<std::string, uint32_t>> view;

    for (const std::string& line : consoleLines)
    {
        if (line.empty())
        {
            view.push_back({ "", Dk(Silver) });
        }

        for (size_t i = 0; i < line.size(); i += (size_t)cols)
        {
            view.push_back({ line.substr(i, (size_t)cols), Dk(Silver) });
        }
    }

    std::string input = host.Prompt() + consoleInput + (focus == (int)App::Console ? "_" : "");

    for (size_t i = 0; i < input.size() || i == 0; i += (size_t)cols)
    {
        view.push_back({ input.substr(i, (size_t)cols), Dk(White) });
    }

    int first = std::max(0, (int)view.size() - rows);

    for (int r = 0; r < rows && first + r < (int)view.size(); r++)
    {
        TextStyle(x + 4, y + 2 + r * 16, view[first + r].first, view[first + r].second, 2);
    }
}


void PcCoreGui::DrawMusic(int x, int y, int w, int h)
{
    (void)h;

    Text(x + 4, y + 4, !host.SoundOn() ? "PC speaker is off (BIOS Setup)" : host.HasPcm() ? "Sound: Intel HD Audio" : "Sound: PC speaker", Black);

    const auto& songs = Songs();

    for (int i = 0; i < (int)songs.size(); i++)
    {
        int by = y + 26 + i * 28;

        bool playing = melodyIndex == i;

        DrawButton(x + 6, by, w - 12, 24, std::string(playing ? "\x10 " : "") + songs[i].name, playing);
        appButtons.push_back({ x + 6, by, w - 12, 24, CmdSong + i, songs[i].name });
    }

    int sy = y + 26 + (int)songs.size() * 28 + 4;

    DrawButton(x + 6, sy, 80, 24, "Stop", false);
    appButtons.push_back({ x + 6, sy, 80, 24, CmdSongStop, "Stop" });

    // .WAV, выбранный в файловом менеджере (через Intel HD Audio)
    if (host.HasPcm())
    {
        DrawButton(x + 92, sy, w - 98, 24, "Play selected .WAV", false);
        appButtons.push_back({ x + 92, sy, w - 98, 24, CmdWav, "Play selected .WAV" });
    }
}



// ============================================================
// Мышь, клавиши, команды
// ============================================================

bool PcCoreGui::AppMouse(int x, int y, bool leftDown, bool rightDown, bool leftUp)
{
    // Захват окна обслуживается до меню и клиентских областей, даже вне его рамки.
    if (dragWindow >= 0)
    {
        Window& win = dragWindow == 100 ? filesWin : windows[dragWindow];
        if (resizeEdges)
        {
            ResizeDraggedWindow(win, x, y);
        }
        else
        {
            win.x = std::clamp(x - dragDx, 0, std::max(0, width - win.w));
            win.y = std::clamp(y - dragDy, 0, std::max(0, Bottom() - win.h));
        }
        if (leftUp || !(mouseButtons & 1))
        {
            dragWindow = -1;
            resizeEdges = 0;
        }
        dirty = true;
        return true;
    }

    if (leftUp && (focus >= (int)App::External && focus < (int)App::External + 4) && externalApps[focus - (int)App::External])
    {
        int cx, cy, cw, ch;
        Client(focus, cx, cy, cw, ch);
        if (x < cx || y < cy || x >= cx + cw || y >= cy + ch)
            externalApps[focus - (int)App::External]->Mouse(-1, -1, mouseButtons);
    }

    // контекстное меню: щелчок по пункту или мимо (меню закрывается)
    if (contextOpen && (leftDown || rightDown))
    {
        ContextClick(x, y);
        return true;
    }

    // правая кнопка: меню для файла, окна, рабочего стола или панели задач (в сапёре — флажок)
    if (rightDown && WindowAt(x, y) != (int)App::Mines && WindowAt(x, y) < (int)App::External && dialog == Dialog::None)
    {
        OpenContextMenu(x, y);
        return true;
    }

    // рисование: ведение с нажатой кнопкой
    if (focus == (int)App::Paint && windows[focus].open && (mouseButtons & 1) && !leftDown && paintLastX >= 0)
    {
        PaintMouse(x, y, false);
        return true;
    }

    if (leftUp)
    {
        paintLastX = paintLastY = -1;
    }

    // значок рабочего стола тянется за мышью (куда угодно); отпустили — место запоминается
    if (dragIcon >= 0)
    {
        if (mouseButtons & 1)
        {
            int nx = std::clamp(x - dragIconDx, 0, std::max(0, width - iconSize - 60));
            int ny = std::clamp(y - dragIconDy, 0, std::max(0, Bottom() - iconSize - 40));

            if (nx != iconPos[dragIcon][0] || ny != iconPos[dragIcon][1])
            {
                if (!leftDown)
                {
                    iconPos[dragIcon][0] = nx;
                    iconPos[dragIcon][1] = ny;
                    dirty = true;
                }
            }

            if (!leftDown)
            {
                return true;
            }
        }
        else
        {
            dragIcon = -1;
            SaveIcons();
            dirty = true;
        }
    }

    if (!leftDown && !rightDown)
    {
        // движение без нажатия над окнами не трогает файловый менеджер
        return false;
    }

    // меню «Пуск»: пункт или щелчок мимо (меню закрывается)
    if (startOpen && leftDown)
    {
        for (auto it = appButtons.rbegin(); it != appButtons.rend(); ++it)
        {
            if (x >= it->x && x < it->x + it->w && y >= it->y && y < it->y + it->h &&
                ((it->command >= CmdMenu && it->command < CmdMenu + 100) || it->command == CmdStart))
            {
                AppCommand(it->command);
                return true;
            }
        }

        startOpen = false;
        dirty = true;
    }

    if (leftDown && y < Bottom())
    {
        int under = WindowAt(x, y);
        int owner = under >= 0 ? under : InFiles(x, y) ? 100 : -1;
        if (owner >= 0 && !(owner == 100 && dialog != Dialog::None))
        {
            int command = CaptionCommand(owner, x, y);
            if (command)
            {
                lastTitleMs = 0;
                if (owner == 100)
                {
                    FocusFiles();
                }
                else
                {
                    FocusApp(owner);
                }
                AppCommand(command);
                return true;
            }
        }

        int target;
        int edges = ResizeAt(x, y, target);
        if (edges)
        {
            if (target == 100)
            {
                FocusFiles();
            }
            else
            {
                FocusApp(target);
            }
            dragWindow = target;
            resizeEdges = edges;
            resizeStart = target == 100 ? filesWin : windows[target];
            resizeMouseX = x;
            resizeMouseY = y;
            lastTitleMs = 0;
            return true;
        }
    }

    // значки рабочего стола (только там, где нет окон)
    if (!InFiles(x, y) && leftDown && y < Bottom() && WindowAt(x, y) < 0)
    {
        for (const Button& b : appButtons)
        {
            if (b.command >= CmdIcon && b.command < CmdIcon + 90 &&
                x >= b.x && x < b.x + b.w && y >= b.y && y < b.y + b.h)
            {
                int icon = b.command - CmdIcon;
                uint64_t now = NowMs();

                // перетаскивание значка: хватаем за точку нажатия
                dragIcon = icon == FilesItem ? FilesIcon : icon;
                dragIconDx = x - (b.x + 4);
                dragIconDy = y - (b.y + 4);

                if (icon == desktopSelected && now - lastIconMs < 500)
                {
                    if (icon >= 70 && icon < 90 && (size_t)(icon - 70) < installedApps.size())
                    {
                        const InstalledApp app = installedApps[(size_t)(icon - 70)];
                        OpenExternal(app.drive, app.path);
                    }
                    else AppCommand(CmdMenu + icon);
                    desktopSelected = -1;
                }
                else
                {
                    desktopSelected = icon;
                }

                lastIconMs = now;
                dirty = true;
                return true;
            }
        }

        desktopSelected = -1;
    }

    // кнопки окон и панели задач (рисуются последними — проверяются с конца)
    if (leftDown)
    {
        for (auto it = appButtons.rbegin(); it != appButtons.rend(); ++it)
        {
            if (x < it->x || x >= it->x + it->w || y < it->y || y >= it->y + it->h)
            {
                continue;
            }

            if (y >= Bottom())
            {
                AppCommand(it->command);
                return true;
            }

            // кнопка окна нажимается, только если это окно сверху в этой точке
            int under = WindowAt(x, y);

            bool caption = (it->command >= CmdClose && it->command < CmdClose + AppCount) ||
                (it->command >= CmdWinMin && it->command < CmdWinMin + AppCount) ||
                (it->command >= CmdWinMax && it->command < CmdWinMax + AppCount);
            if (under >= 0 && OwnerOf(it->command) == under && (under != (int)App::Calc || caption))
            {
                FocusApp(under);
                AppCommand(it->command);
                return true;
            }
        }
    }

    if (y >= Bottom())
    {
        return true;
    }

    int index = WindowAt(x, y);

    if (index < 0)
    {
        // открытый диалог проводника принимает щелчки по всему экрану
        if (dialog != Dialog::None && filesVisible)
        {
            return false;
        }

        if (!InFiles(x, y))
        {
            // пустой рабочий стол
            return true;
        }

        FocusFiles();

        // заголовок проводника: перетаскивание (кнопки заголовка — справа, их обработает Click); двойной щелчок — развернуть
        if (leftDown && y < filesWin.y + 28 && x < filesWin.x + filesWin.w - 74)
        {
            uint64_t now = NowMs();

            if (now - lastTitleMs < 450)
            {
                lastTitleMs = 0;
                ToggleMaximizeFiles();
                return true;
            }

            lastTitleMs = now;

            if (!filesWin.maximized)
            {
                dragWindow = 100;
                resizeEdges = 0;
                dragDx = x - filesWin.x;
                dragDy = y - filesWin.y;
            }

            return true;
        }

        return false;
    }

    FocusApp(index);

    Window& win = windows[index];

    if (leftDown && y < win.y + TitleHeight + 3)
    {
        // двойной щелчок по заголовку — развернуть / восстановить; развёрнутое окно не перетаскивается
        uint64_t now = NowMs();

        if (now - lastTitleMs < 450)
        {
            lastTitleMs = 0;
            ToggleMaximize(index);
            return true;
        }

        lastTitleMs = now;

        if (win.maximized)
        {
            return true;
        }

        dragWindow = index;
        resizeEdges = 0;
        dragDx = x - win.x;
        dragDy = y - win.y;
        return true;
    }

    int cx, cy, cw, ch;

    Client(index, cx, cy, cw, ch);

    if ((index >= (int)App::External && index < (int)App::External + 4) && externalApps[index - (int)App::External])
    {
        if (x >= cx && y >= cy && x < cx + cw && y < cy + ch)
            externalApps[index - (int)App::External]->Mouse(x - cx, y - cy, mouseButtons);
        dirty = true;
    }
    else if (index == (int)App::Mines)
    {
        int gx = cx + (cw - MineCols * 20) / 2;
        int gy = cy + 36;

        if (x >= gx && y >= gy && x < gx + MineCols * 20 && y < gy + MineRows * 20)
        {
            MinesClick((x - gx) / 20, (y - gy) / 20, rightDown);
        }
    }
    else if (index == (int)App::Calc && leftDown)
    {
        for (auto it = appButtons.rbegin(); it != appButtons.rend(); ++it)
        {
            if (OwnerOf(it->command) == (int)App::Calc &&
                x >= it->x && x < it->x + it->w && y >= it->y && y < it->y + it->h)
            {
                CalcKey((char)(it->command - CmdCalc));
                break;
            }
        }
    }
    else if (index == (int)App::Browser && leftDown)
    {
        BrowserClick(x, y);
    }
    else if (index == (int)App::Paint && leftDown)
    {
        PaintMouse(x, y, true);
    }
    else if ((index == (int)App::Player || index == (int)App::Photos || index == (int)App::Video) && leftDown)
    {
        MediaClick((App)index, x, y);
    }
    else if (index == (int)App::Notepad && leftDown)
    {
        int top = cy + 26;

        if (y >= top + 2 && x >= cx + 4)
        {
            noteRow = std::min((int)noteLines.size() - 1, noteTop + (y - top - 2) / 16);
            noteCol = noteLeft + (x - cx - 4 + 4) / 8;
            NoteClamp();
        }
    }

    return true;
}


void PcCoreGui::AppCommand(int command)
{
    if (command >= 4600 && command < 4700) { StoreCommand(command - 4600); return; }

    dirty = true;

    if (command == CmdTaskFiles)
    {
        // повторное нажатие сворачивает файловый менеджер
        if (filesVisible && focus < 0)
        {
            MinimizeFiles();
        }
        else
        {
            FocusFiles();
        }

        return;
    }

    if (command == CmdMinimize)
    {
        MinimizeFiles();
        return;
    }

    // закрыть проводник: окно прячется, при следующем открытии — снова небольшое слева вверху
    if (command == CmdFilesClose)
    {
        MinimizeFiles();
        filesWin = Window();
        focus = TopWindowFocus();
        return;
    }

    if (command == CmdFilesMax)
    {
        ToggleMaximizeFiles();
        return;
    }

    if (command == CmdStart)
    {
        startOpen = !startOpen;
        if (startOpen) startAppOffset = 0;
        return;
    }

    if (command >= CmdMenu && command < CmdMenu + 100)
    {
        int item = command - CmdMenu;
        if (item == 64 || item == 65)
        {
            if (item == 64) startAppOffset = startAppOffset >= startAppCount ? startAppOffset - startAppCount : 0;
            else if (startAppOffset + startAppCount < installedApps.size()) startAppOffset += startAppCount;
            dirty = true;
            return;
        }
        startOpen = false;

        if (item < AppCount)
        {
            OpenApp((App)item);
        }
        else if (item == FilesItem)
        {
            FocusFiles();
        }
        else if (item >= 70 && item < 90)
        {
            const size_t index = startAppOffset + (size_t)(item - 70);
            if (index < installedApps.size())
            {
                InstalledApp a = installedApps[index];
                OpenExternal(a.drive, a.path);
            }
        }
        else if (item == 60)
        {
            StopMelody();
            host.FullConsole();
        }
        else if (item == 61)
        {
            host.OpenSetup();
        }
        else if (item == 62)
        {
            StopMelody();
            host.Boot();
        }
        else if (item == 63)
        {
            StopMelody();
            host.Reset();
        }

        return;
    }

    if (command >= CmdTaskApp && command < CmdTaskApp + AppCount)
    {
        int index = command - CmdTaskApp;

        // повторное нажатие на активное окно сворачивает его; свёрнутое — восстанавливает
        if (windows[index].open && focus == index)
        {
            MinimizeApp(index);
        }
        else
        {
            OpenApp((App)index);
        }

        return;
    }

    if (command >= CmdClose && command < CmdClose + AppCount)
    {
        CloseApp(command - CmdClose);
        return;
    }

    if (command >= CmdWinMin && command < CmdWinMin + AppCount)
    {
        MinimizeApp(command - CmdWinMin);
        return;
    }

    if (command >= CmdWinMax && command < CmdWinMax + AppCount)
    {
        ToggleMaximize(command - CmdWinMax);
        return;
    }

    switch (command)
    {
    case CmdNoteNew: NoteNew(); return;
    case CmdNoteOpen: NoteOpenSelected(); return;
    case CmdNoteSave: NoteSave(); return;
    case CmdNoteRun:
        if (NoteSave()) OpenExternal(noteDrive, notePath);
        return;
    case CmdNoteSaveAs:
        noteNaming = true;
        noteName.clear();
        return;
    case CmdMinesNew: MinesReset(); return;
    case CmdSongStop: StopMelody(); host.StopPcm(); return;
    case CmdWav: PlayWavSelected(); return;
    case CmdSnakeNew: SnakeReset(); return;
    default: break;
    }

    if (command >= CmdBrowser && command < CmdBrowser + 100)
    {
        BrowserCommand(command - CmdBrowser);
        return;
    }

    if (command >= CmdPaint && command < CmdPaint + 50)
    {
        PaintCommand(command - CmdPaint);
        return;
    }

    if (command >= CmdMedia + 400 && command < CmdMedia + 500)
    {
        SettingsCommand(command - CmdMedia - 400);
        return;
    }

    if (command >= CmdMedia && command < CmdMedia + 400)
    {
        MediaCommand(command - CmdMedia);
        return;
    }

    if (command >= CmdSong && command < CmdSong + 50)
    {
        PlayMelody(command - CmdSong);
    }
}


bool PcCoreGui::AppKey(uint16_t key)
{
    if (startOpen && (uint8_t)key == 27)
    {
        startOpen = false;
        return true;
    }

    // свёрнутый файловый менеджер клавиш не получает
    if (!filesVisible && (focus < 0 || !windows[focus].open))
    {
        if ((uint8_t)key == 13 || (uint8_t)key == 27)
        {
            FocusFiles();
        }

        return true;
    }

    if (focus < 0 || !windows[focus].open)
    {
        return false;
    }

    uint8_t ascii = (uint8_t)key;
    if ((focus >= (int)App::External && focus < (int)App::External + 4))
    {
        auto& app = externalApps[focus - (int)App::External];
        if (app) app->Key(key);
        dirty = true;
        return true;
    }

    if (ascii == 27 && focus < (int)App::External && !(focus == (int)App::Notepad && noteNaming) && !(focus == (int)App::Browser && (browserEditing || webFieldFocus >= 0)))
    {
        CloseApp(focus);
        return true;
    }

    switch ((App)focus)
    {
    case App::Calc:
    {
        uint8_t scan = (uint8_t)(key >> 8);

        if (ascii == 13 || ascii == '=')
        {
            CalcKey('=');
        }
        else if (ascii == 8)
        {
            CalcKey('<');
        }
        else if (scan == 0x53 || ascii == 'c' || ascii == 'C')
        {
            CalcKey('C');
        }
        else if (ascii && std::strchr("0123456789.+-*/", ascii))
        {
            CalcKey((char)ascii);
        }

        return true;
    }

    case App::System:
    case App::Clock:
    case App::Settings:
        return true;

    case App::Browser:
        return BrowserKey(key);

    case App::Photos:
    case App::Player:
    case App::Video:
        return MediaKey((App)focus, key);

    case App::Snake:
        return SnakeKey(key);

    case App::Paint:
        if (ascii == 'c' || ascii == 'C')
        {
            PaintCommand(30);
        }
        return true;

    case App::Notepad:
        NoteKey(key);
        return true;

    case App::Console:
        ConsoleKey(key);
        return true;

    case App::Mines:
        if (ascii == 'n' || ascii == 'N' || ascii == ' ')
        {
            MinesReset();
        }
        return true;

    case App::Music:
        if (ascii >= '1' && ascii <= '9')
        {
            PlayMelody(ascii - '1');
        }
        else if (ascii == 's' || ascii == 'S' || ascii == '0')
        {
            StopMelody();
        }
        return true;
    }

    return false;
}


void PcCoreGui::AppsTick()
{
    if (!startupPlayed)
    {
        startupPlayed = true;
        LoadGuiSettings();

        if (startupSound)
        {
            PlayStartupSound();
        }
    }

    StoreTick();
    uint64_t now = NowMs();
    if (std::any_of(std::begin(externalApps), std::end(externalApps), [](const auto& app) { return app != nullptr; }) && now - externalFrameMs >= 33)
    {
        externalFrameMs = now;
        dirty = true;
    }

    // мелодия
    if (melodyIndex >= 0)
    {
        const Note& n = melody[melodyPos];

        if (!noteGap && now + n.ms / 8 >= noteEndMs)
        {
            // короткая пауза между нотами
            Tone(0);
            noteGap = true;
        }

        if (now >= noteEndMs)
        {
            melodyPos++;

            if (melodyPos >= melody.size())
            {
                StopMelody();
            }
            else
            {
                PlayNote(melody[melodyPos].freq, melody[melodyPos].ms);
                noteEndMs = now + melody[melodyPos].ms;
                noteGap = false;
            }

            dirty = true;
        }
    }

    // часы и таймер сапёра
    std::time_t t = host.Time();

    int minute = (int)(t / 60);

    if (minute != clockMinute)
    {
        clockMinute = minute;
        dirty = true;
    }

    if (windows[(int)App::Mines].open && !mineFirst && mineState == 0)
    {
        int s = (int)((now - mineStartMs) / 1000);

        if (s != mineSecond)
        {
            mineSecond = s;
            dirty = true;
        }
    }

    BrowserTick();
    SnakeTick();
    MediaTick();

    // нота динамика PC (без HD Audio) выключается по времени
    if (toneOffMs && now >= toneOffMs && melodyIndex < 0)
    {
        toneOffMs = 0;
        Tone(0);
    }

    // часы: стрелка секунд
    if (windows[(int)App::Clock].open && std::find(zorder.begin(), zorder.end(), (int)App::Clock) != zorder.end())
    {
        int s = (int)(t % 60);

        if (s != clockSecond)
        {
            clockSecond = s;
            dirty = true;
        }
    }
}



// ============================================================
// Блокнот
// ============================================================

void PcCoreGui::NoteClamp()
{
    noteRow = std::clamp(noteRow, 0, (int)noteLines.size() - 1);
    noteCol = std::clamp(noteCol, 0, (int)noteLines[noteRow].size());
}


void PcCoreGui::NoteNew()
{
    noteLines.assign(1, "");
    noteRow = noteCol = noteTop = noteLeft = 0;
    notePath.clear();
    noteDrive = 0;
    noteModified = false;
    noteNaming = false;
    noteStatus = "New document";
}


void PcCoreGui::NoteOpen(char drive, const std::string& path)
{
    PcVolume* volume = VolumeOf(drive);

    std::vector<uint8_t> data;

    if (!volume || !volume->ReadFile(path, data))
    {
        noteStatus = "Cannot read the file";
        return;
    }

    noteLines.assign(1, "");

    size_t limit = std::min<size_t>(data.size(), 128 * 1024);

    for (size_t i = 0; i < limit; i++)
    {
        uint8_t c = data[i];

        if (c == '\n')
        {
            noteLines.push_back("");
        }
        else if (c == '\t')
        {
            noteLines.back() += "    ";
        }
        else if (c != '\r')
        {
            noteLines.back() += c < 32 ? '.' : (char)c;
        }
    }

    noteRow = noteCol = noteTop = noteLeft = 0;
    noteDrive = drive;
    notePath = path;
    noteModified = false;
    noteNaming = false;
    noteStatus = data.size() > limit ? "Opened (first 128 KB)" : "Opened";
}


void PcCoreGui::NoteOpenSelected()
{
    OpenApp(App::Notepad);

    Pane& p = panes[active];

    if (p.selected < 0 || p.selected >= (int)p.entries.size() || p.entries[p.selected].directory)
    {
        noteStatus = "Select a file in the File Manager, then press Open";
        return;
    }

    NoteOpen(p.drive, FullPath(active, p.entries[p.selected].name));
}


bool PcCoreGui::NoteSave()
{
    if (notePath.empty() || !noteDrive)
    {
        noteNaming = true;
        noteName.clear();
        return false;
    }

    PcVolume* volume = VolumeOf(noteDrive);

    std::vector<uint8_t> data;

    for (size_t i = 0; i < noteLines.size(); i++)
    {
        data.insert(data.end(), noteLines[i].begin(), noteLines[i].end());

        if (i + 1 < noteLines.size())
        {
            data.push_back('\r');
            data.push_back('\n');
        }
    }

    if (!volume || volume->ReadOnly() || !volume->WriteFile(notePath, data))
    {
        noteStatus = "Cannot save: the disk is read-only or full";
        return false;
    }

    noteModified = false;
    noteStatus = "Saved, " + std::to_string(data.size()) + " bytes";

    // файл появится в панелях
    Load(0);
    Load(1);

    return true;
}


void PcCoreGui::NoteKey(uint16_t key)
{
    uint8_t ascii = (uint8_t)key;
    uint8_t scan = (uint8_t)(key >> 8);

    if (noteNaming)
    {
        if (ascii == 13 && !noteName.empty())
        {
            std::string name;

            for (char c : noteName)
            {
                name += (char)std::toupper((unsigned char)c);
            }

            if (name.find('.') == std::string::npos)
            {
                name += ".TXT";
            }

            noteDrive = panes[active].drive;
            notePath = FullPath(active, name);
            noteNaming = false;

            NoteSave();
        }
        else if (ascii == 27)
        {
            noteNaming = false;
        }
        else if (ascii == 8)
        {
            if (!noteName.empty())
            {
                noteName.pop_back();
            }
        }
        else if (ascii > 32 && ascii < 127 && noteName.size() < 12 && !std::strchr("\\/:*?\"<>| ", ascii))
        {
            noteName += (char)ascii;
        }

        return;
    }

    std::string& line = noteLines[noteRow];

    noteStatus.clear();

    if (ascii == 0x13)          // Ctrl+S
    {
        NoteSave();
        return;
    }

    if (ascii == 13)
    {
        std::string tail = line.substr(noteCol);

        line.erase(noteCol);
        noteLines.insert(noteLines.begin() + noteRow + 1, tail);
        noteRow++;
        noteCol = 0;
        noteModified = true;
        return;
    }

    if (ascii == 8)
    {
        if (noteCol > 0)
        {
            line.erase(noteCol - 1, 1);
            noteCol--;
        }
        else if (noteRow > 0)
        {
            noteCol = (int)noteLines[noteRow - 1].size();
            noteLines[noteRow - 1] += line;
            noteLines.erase(noteLines.begin() + noteRow);
            noteRow--;
        }

        noteModified = true;
        return;
    }

    if (ascii == 9)
    {
        line.insert(noteCol, "    ");
        noteCol += 4;
        noteModified = true;
        return;
    }

    if (ascii >= 32 && ascii != 127 && ascii != 0xE0)
    {
        line.insert(line.begin() + noteCol, (char)ascii);
        noteCol++;
        noteModified = true;
        return;
    }

    switch (scan)
    {
    case 0x48: noteRow--; break;
    case 0x50: noteRow++; break;
    case 0x49: noteRow -= 10; break;
    case 0x51: noteRow += 10; break;
    case 0x47: noteCol = 0; break;
    case 0x4F: noteCol = (int)line.size(); break;

    case 0x4B:
        if (noteCol > 0)
        {
            noteCol--;
        }
        else if (noteRow > 0)
        {
            noteRow--;
            noteCol = (int)noteLines[noteRow].size();
        }
        break;

    case 0x4D:
        if (noteCol < (int)line.size())
        {
            noteCol++;
        }
        else if (noteRow + 1 < (int)noteLines.size())
        {
            noteRow++;
            noteCol = 0;
        }
        break;

    case 0x53:      // Delete
        if (noteCol < (int)line.size())
        {
            line.erase(noteCol, 1);
        }
        else if (noteRow + 1 < (int)noteLines.size())
        {
            line += noteLines[noteRow + 1];
            noteLines.erase(noteLines.begin() + noteRow + 1);
        }

        noteModified = true;
        break;

    default:
        break;
    }

    noteRow = std::clamp(noteRow, 0, (int)noteLines.size() - 1);
    NoteClamp();
}



// ============================================================
// Сапёр
// ============================================================

void PcCoreGui::MinesReset()
{
    std::memset(mineCell, 0, sizeof(mineCell));

    mineState = 0;
    mineFirst = true;
    mineSecond = -1;
    dirty = true;
}


int PcCoreGui::MinesOpened() const
{
    int n = 0;

    for (uint8_t c : mineCell)
    {
        n += (c & 2) ? 1 : 0;
    }

    return n;
}


void PcCoreGui::MinesClick(int col, int row, bool flag)
{
    if (mineState != 0 || col < 0 || row < 0 || col >= MineCols || row >= MineRows)
    {
        return;
    }

    uint8_t& cell = mineCell[row * MineCols + col];

    if (flag)
    {
        if (!(cell & 2))
        {
            cell ^= 4;
        }

        return;
    }

    if (cell & 4)
    {
        return;
    }

    if (mineFirst)
    {
        // первая клетка и её соседи всегда без мин
        std::mt19937 random((uint32_t)NowMs());

        int placed = 0;

        while (placed < MineCount)
        {
            int i = (int)(random() % (MineCols * MineRows));
            int r = i / MineCols, c = i % MineCols;

            if ((mineCell[i] & 1) || (std::abs(r - row) <= 1 && std::abs(c - col) <= 1))
            {
                continue;
            }

            mineCell[i] |= 1;
            placed++;
        }

        mineFirst = false;
        mineStartMs = NowMs();
    }

    if (cell & 1)
    {
        cell |= 2;
        mineState = 1;
        mineSecond = (int)((NowMs() - mineStartMs) / 1000);
        Tone(0);
        PlayMelody(-1);
        return;
    }

    // открытие пустых областей
    std::vector<int> stack = { row * MineCols + col };

    while (!stack.empty())
    {
        int i = stack.back();

        stack.pop_back();

        if (mineCell[i] & 2)
        {
            continue;
        }

        mineCell[i] = (uint8_t)((mineCell[i] | 2) & ~4);

        int r = i / MineCols, c = i % MineCols, n = 0;

        for (int dr = -1; dr <= 1; dr++)
        {
            for (int dc = -1; dc <= 1; dc++)
            {
                int rr = r + dr, cc = c + dc;

                if (rr >= 0 && rr < MineRows && cc >= 0 && cc < MineCols && (mineCell[rr * MineCols + cc] & 1))
                {
                    n++;
                }
            }
        }

        if (n == 0)
        {
            for (int dr = -1; dr <= 1; dr++)
            {
                for (int dc = -1; dc <= 1; dc++)
                {
                    int rr = r + dr, cc = c + dc;

                    if (rr >= 0 && rr < MineRows && cc >= 0 && cc < MineCols && !(mineCell[rr * MineCols + cc] & 2))
                    {
                        stack.push_back(rr * MineCols + cc);
                    }
                }
            }
        }
    }

    if (MinesOpened() == MineCols * MineRows - MineCount)
    {
        mineState = 2;
        mineSecond = (int)((NowMs() - mineStartMs) / 1000);
        PlayMelody(0);
    }
}



// ============================================================
// Консоль
// ============================================================

void PcCoreGui::ConsolePrint(const std::string& text)
{
    std::string line;

    for (char c : text)
    {
        if (c == '\n')
        {
            consoleLines.push_back(line);
            line.clear();
        }
        else if (c != '\r')
        {
            line += c == '\t' ? ' ' : c;
        }
    }

    if (!line.empty())
    {
        consoleLines.push_back(line);
    }

    if (consoleLines.size() > 400)
    {
        consoleLines.erase(consoleLines.begin(), consoleLines.begin() + (consoleLines.size() - 400));
    }
}


void PcCoreGui::ConsoleRun(const std::string& command)
{
    ConsolePrint(host.Prompt() + command);

    std::string word;

    for (char c : command)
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

    if (word.empty())
    {
        return;
    }

    if (word == "cls" || word == "clear")
    {
        consoleLines.clear();
        return;
    }

    if (word == "exit")
    {
        CloseApp((int)App::Console);
        return;
    }

    if (word == "gui" || word == "win" || word == "fm")
    {
        ConsolePrint("You are in the File Manager already.");
        return;
    }

    if (word == "mode")
    {
        std::string arg = command.size() > 5 ? command.substr(5) : "";

        while (!arg.empty() && arg[0] == ' ')
        {
            arg.erase(0, 1);
        }

        size_t x = arg.find('x');

        if (x != std::string::npos)
        {
            int w = std::atoi(arg.c_str());
            int h = std::atoi(arg.c_str() + x + 1);

            for (const PcGuiResolution& r : PcGuiResolutions)
            {
                if (r.width == w && r.height == h)
                {
                    width = w;
                    height = h;

                    Start();
                    return;
                }
            }
        }

        ConsolePrint("Text modes work in the full-screen console (Console button of the File Manager).");
        ConsolePrint("Here: mode 640x480 | 800x600 | 1024x768 | 1280x720 | 1280x1024 | 1366x768 | 1920x1080");
        return;
    }

    std::string output;

    if (!host.Command(command, output))
    {
        return;
    }

    ConsolePrint(output);

    // после команды могли измениться диски и файлы
    if (host.Active())
    {
        Load(0);
        Load(1);
    }
}


void PcCoreGui::ConsoleKey(uint16_t key)
{
    uint8_t ascii = (uint8_t)key;
    uint8_t scan = (uint8_t)(key >> 8);

    if (ascii == 13)
    {
        std::string command = consoleInput;

        consoleInput.clear();

        if (!command.empty())
        {
            consoleHistory.push_back(command);
        }

        historyIndex = (int)consoleHistory.size();

        ConsoleRun(command);
        return;
    }

    if (ascii == 8)
    {
        if (!consoleInput.empty())
        {
            consoleInput.pop_back();
        }

        return;
    }

    if (scan == 0x48 || scan == 0x50)
    {
        if (consoleHistory.empty())
        {
            return;
        }

        historyIndex = std::clamp(historyIndex + (scan == 0x48 ? -1 : 1), 0, (int)consoleHistory.size());
        consoleInput = historyIndex < (int)consoleHistory.size() ? consoleHistory[historyIndex] : "";
        return;
    }

    if (ascii >= 32 && ascii < 127 && consoleInput.size() < 200)
    {
        consoleInput += (char)ascii;
    }
}



// ============================================================
// Музыка: канал 2 таймера и порт 61h (динамик PC)
// ============================================================

void PcCoreGui::Tone(int freq)
{
    host.Tone(freq);
}


void PcCoreGui::PlayMelody(int index)
{
    const auto& songs = Songs();

    melody.clear();

    if (index == -1)
    {
        // проигрыш в сапёре: нисходящие ноты
        melody = { { G4, 150 }, { E4, 150 }, { C4, 400 } };
        index = 1000;
    }
    else if (index >= 0 && index < (int)songs.size())
    {
        for (const auto& n : songs[index].notes)
        {
            melody.push_back({ n.first, n.second });
        }
    }
    else
    {
        return;
    }

    melodyIndex = index;
    melodyPos = 0;
    noteGap = false;
    noteEndMs = NowMs() + melody[0].ms;

    PlayNote(melody[0].freq, melody[0].ms);

    dirty = true;
}


void PcCoreGui::StopMelody()
{
    melodyIndex = -1;
    melody.clear();
    melodyPos = 0;

    Tone(0);

    dirty = true;
}


// ============================================================
// Рабочий стол, меню «Пуск», калькулятор, сведения о системе
// ============================================================

void PcCoreGui::DrawDesktop()
{
    // обои считаются один раз на разрешение; свои (из «Фото» или браузера) — с заполнением экрана
    LoadSavedWallpaper();

    if (wallpaperW != width || wallpaperH != height)
    {
        wallpaper.assign((size_t)width * height, 0);

        if (!customWallpaper.empty() && customWallW > 0 && customWallH > 0)
        {
            double k = std::max((double)width / customWallW, (double)height / customWallH);
            int ox = (int)((customWallW * k - width) / 2), oy = (int)((customWallH * k - height) / 2);

            for (int y = 0; y < height; y++)
            {
                int sy = std::clamp((int)((y + oy) / k), 0, customWallH - 1);

                for (int x = 0; x < width; x++)
                {
                    wallpaper[(size_t)y * width + x] = customWallpaper[(size_t)sy * customWallW + std::clamp((int)((x + ox) / k), 0, customWallW - 1)];
                }
            }
        }
        else
        {
            PcBootLogo::Wallpaper(wallpaper.data(), width, height);
        }

        wallpaperW = width;
        wallpaperH = height;
    }

    std::memcpy(Frame(), wallpaper.data(), wallpaper.size() * 4);

    // значки: Files, затем приложения (столбцы по высоте экрана) или по имени; свои места — после перетаскивания
    LoadIcons();

    int order[16] = { FilesIcon, 0, 6, 10, 11, 12, 7, 2, 3, 4, 8, 1, 9, 5, 13, 18 };
    auto title = [](int app) { return std::string(app == FilesIcon ? "Files" : AppTitles[app]); };

    if (iconSort == 1)
    {
        std::sort(order, order + 16, [&](int a, int b) { return title(a) < title(b); });
    }

    int s = iconSize;
    int cellW = s + 60, cellH = s + 46;
    int perColumn = std::max(1, (Bottom() - 16) / cellH);

    // установленные приложения (.dapp) — после встроенных, значки 70..89
    ScanInstalled();
    int total = 16 + (int)std::min<size_t>(installedApps.size(), 20);

    for (int k = 0; k < total; k++)
    {
        bool dapp = k >= 16;
        int app = dapp ? 70 + (k - 16) : order[k];
        int id = app == FilesIcon ? FilesItem : app;
        int x = iconPos[app][0] >= 0 ? iconPos[app][0] : 16 + (k / perColumn) * (cellW + 8);
        int y = iconPos[app][0] >= 0 ? iconPos[app][1] : 16 + (k % perColumn) * cellH;

        bool selected = desktopSelected == id;

        if (selected || dragIcon == app)
        {
            Fill(x - 4, y - 4, cellW, cellH - 6, 0x3D6FB0);
        }

        int ix = x + (cellW - 8 - s) / 2;
        std::string label;

        if (dapp)
        {
            const InstalledApp& a = installedApps[(size_t)(k - 16)];
            DrawDappIcon(a.drive, a.path, ix, y, s);
            label = a.title;
        }
        else
        {
            DrawIcon(app == FilesIcon ? (int)IconKind::Folder : AppIconKind(app), ix, y, s, AppColors[app]);
            label = title(app);
        }

        int cx = x + (cellW - 8) / 2;

        {
            PcGuiText::Utf8Scope utf8(dapp);

            // длинное название — с многоточием по ширине ячейки
            while (label.size() > 3 && TextWidth(label) > cellW + 4)
            {
                size_t cut = label.size() - 1;
                while (cut > 0 && ((unsigned char)label[cut] & 0xC0) == 0x80) cut--;
                label = label.substr(0, cut);
                if (TextWidth(label + "...") <= cellW + 4) { label += "..."; break; }
            }

            Text(cx - TextWidth(label) / 2 + 1, y + s + 7, label, 0x101820);
            Text(cx - TextWidth(label) / 2, y + s + 6, label, White);
        }

        appButtons.push_back({ x - 4, y - 4, cellW, cellH - 6, CmdIcon + id, label });
    }
}


void PcCoreGui::DrawStartMenu()
{
    struct Item
    {
        int id;
        const char* label;
    };

    std::string consoleLabel = host.ConsoleLabel();
    std::string resetLabel = host.ResetLabel();

    std::vector<Item> items =
    {
        { FilesItem, "Files" }, { 0, "Notepad" }, { 6, "Browser" }, { 10, "Photos" }, { 11, "Player" }, { 12, "Video" }, { 7, "Paint" },
        { 2, "Console" }, { 3, "Music" }, { 4, "Calculator" }, { 8, "Clock" }, { 1, "Minesweeper" }, { 9, "Snake" }, { 5, "System" }, { 13, "Settings" }, { 18, "App Store" },
    };

    // Установленные приложения показываем страницами, последние установки идут первыми.
    ScanInstalled();

    if (!installedApps.empty())
    {
        items.push_back({ -1, "" });

        startAppCount = (size_t)std::clamp((Bottom() - 54) / 16 - 24, 1, 8);
        if (startAppOffset >= installedApps.size()) startAppOffset = 0;
        const size_t end = std::min(startAppOffset + startAppCount, installedApps.size());
        for (size_t i = startAppOffset; i < end; ++i)
        {
            items.push_back({ 70 + (int)(i - startAppOffset), installedApps[i].title.c_str() });
        }
        if (startAppOffset > 0) items.push_back({ 64, "< Previous apps" });
        if (end < installedApps.size()) items.push_back({ 65, "More apps >" });
    }

    items.push_back({ -1, "" });
    items.push_back({ 60, consoleLabel.c_str() });

    if (host.HasSetup())
    {
        items.push_back({ 61, "BIOS Setup" });
    }

    if (host.HasBoot())
    {
        items.push_back({ 62, "Boot from disk" });
    }

    items.push_back({ 63, resetLabel.c_str() });

    int count = (int)items.size();
    int w = 230;
    int ih = std::clamp((Bottom() - 60) / std::max(1, count), 16, 24);
    int h = 52 + count * ih;
    int x = 4;
    int y = Bottom() - h - 2;

    Fill(x, y, w, h, Dk(0x1C2533));
    Fill(x, y, w, 1, Dk(0x4A5A72));
    Fill(x + w - 1, y, 1, h, Dk(0x4A5A72));

    // шапка с кубиком
    Gradient(x, y, w, 44, Dk(0x3F7FE0), Dk(0x2459B0));
    PcEmblem::Draw(Frame(), width, height, x + 22, y + 23, 15);
    TextStyle(x + 44, y + 6, host.MenuTitle(), Dk(White), 3);
    Text(x + 44, y + 24, host.MenuSubtitle(), Dk(0xC9DBF5));

    int iy = y + 48;

    for (int i = 0; i < count; i++)
    {
        const Item& it = items[i];

        if (it.id < 0)
        {
            Fill(x + 10, iy + ih / 2, w - 20, 1, Dk(0x3A4658));
            iy += ih;
            continue;
        }

        bool hover = mouseX >= x && mouseX < x + w && mouseY >= iy && mouseY < iy + ih;

        if (hover)
        {
            Fill(x + 2, iy, w - 4, ih, Dk(0x2F6FD0));
        }

        if (it.id < AppCount || it.id == FilesItem)
        {
            int icon = it.id == FilesItem ? FilesIcon : it.id;

            DrawIcon(it.id == FilesItem ? (int)IconKind::Folder : AppIconKind(icon), x + 11, iy + (ih - 18) / 2, 18, AppColors[icon]);
        }
        else if (it.id >= 70 && it.id < 90 && startAppOffset + (size_t)(it.id - 70) < installedApps.size())
        {
            const InstalledApp& a = installedApps[startAppOffset + (size_t)(it.id - 70)];
            DrawDappIcon(a.drive, a.path, x + 11, iy + (ih - 18) / 2, 18);
        }

        {
            PcGuiText::Utf8Scope utf8(it.id >= 70 && it.id < 90);
            Text(x + 38, iy + (ih - 16) / 2, it.label, Dk(White));
        }

        appButtons.push_back({ x, iy, w, ih, CmdMenu + it.id, it.label });

        iy += ih;
    }
}


void PcCoreGui::DrawCalc(int x, int y, int w, int h)
{
    (void)h;

    // табло
    Fill(x + 6, y + 6, w - 12, 44, 0x1C2533);

    std::string shown = calcDisplay.size() > 16 ? calcDisplay.substr(0, 16) : calcDisplay;

    TextStyle(x + w - 14 - TextWidth(shown, 3), y + 16, shown, White, 3);

    if (calcOp)
    {
        Text(x + 12, y + 8, std::string(1, calcOp), 0x9FE7FF);
    }

    const char* keys = "C<%/789*456-123+0.=";
    const int bw = (w - 12 - 3 * 4) / 4;

    int col = 0, row = 0;

    for (const char* k = keys; *k; k++)
    {
        int span = *k == '0' ? 2 : 1;

        int bx = x + 6 + col * (bw + 4);
        int by = y + 58 + row * 38;
        int width2 = bw * span + 4 * (span - 1);

        std::string label = *k == '<' ? "\x1B" : std::string(1, *k);

        bool op = std::strchr("/*-+=", *k) != nullptr;

        if (op)
        {
            Gradient(bx, by, width2, 34, *k == '=' ? 0x5E9BF0 : 0xE8EEF7, *k == '=' ? 0x2F6FD0 : 0xD6DEEA);
            TextStyle(bx + (width2 - TextWidth(label, 1)) / 2, by + 9, label, *k == '=' ? White : Black, 1);
        }
        else
        {
            DrawButton(bx, by, width2, 34, label, false);
        }

        appButtons.push_back({ bx, by, width2, 34, CmdCalc + (uint8_t)*k, label });

        col += span;

        if (col >= 4)
        {
            col = 0;
            row++;
        }
    }
}


void PcCoreGui::CalcKey(char key)
{
    auto value = [&]() { return std::atof(calcDisplay.c_str()); };

    auto show = [&](double v)
    {
        char text[32];

        if (std::isfinite(v))
        {
            std::snprintf(text, sizeof(text), "%.12g", v);
        }
        else
        {
            std::snprintf(text, sizeof(text), "Error");
        }

        calcDisplay = text;
    };

    auto apply = [&]()
    {
        double b = value();

        switch (calcOp)
        {
        case '+': calcStored += b; break;
        case '-': calcStored -= b; break;
        case '*': calcStored *= b; break;
        case '/': calcStored = b == 0 ? NAN : calcStored / b; break;
        default: calcStored = b; break;
        }

        show(calcStored);
    };

    if (key >= '0' && key <= '9')
    {
        if (calcNew || calcDisplay == "0" || calcDisplay == "Error")
        {
            calcDisplay.clear();
        }

        if (calcDisplay.size() < 15)
        {
            calcDisplay += key;
        }

        calcNew = false;
    }
    else if (key == '.')
    {
        if (calcNew)
        {
            calcDisplay = "0";
            calcNew = false;
        }

        if (calcDisplay.find('.') == std::string::npos)
        {
            calcDisplay += '.';
        }
    }
    else if (key == 'C')
    {
        calcDisplay = "0";
        calcStored = 0;
        calcOp = 0;
        calcNew = true;
    }
    else if (key == '<')
    {
        if (!calcNew && calcDisplay.size() > 1)
        {
            calcDisplay.pop_back();
        }
        else
        {
            calcDisplay = "0";
        }
    }
    else if (key == '%')
    {
        show(calcOp ? calcStored * value() / 100 : value() / 100);
        calcNew = true;
    }
    else if (key == '=')
    {
        apply();
        calcOp = 0;
        calcNew = true;
    }
    else if (std::strchr("+-*/", key))
    {
        if (!calcNew || !calcOp)
        {
            apply();
        }

        calcOp = key;
        calcNew = true;
    }

    dirty = true;
}


void PcCoreGui::DrawSystem(int x, int y, int w, int h)
{
    Fill(x, y, w, std::min(56, h), White);
    PcEmblem::Draw(Frame(), width, height, x + 26, y + 27, 16);
    TextStyle(x + 54, y + 10, host.SystemTitle(), Black, 3);
    Text(x + 54, y + 30, host.SystemSubtitle(), 0x5C6B80);

    std::vector<std::pair<std::string, std::string>> lines = host.SystemInfo(width, height);

    int rowHeight = lines.empty() ? 22 : std::clamp((h - 68) / (int)lines.size(), 16, 22);
    int ly = y + 64;

    for (const auto& l : lines)
    {
        Text(x + 12, ly, l.first, 0x5C6B80);
        Text(x + 100, ly, l.second, Black);
        ly += rowHeight;
    }
}
