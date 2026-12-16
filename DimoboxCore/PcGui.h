#pragma once

#include <cstdint>
#include <string>
#include <vector>
#include <map>

#include "PcVolume.h"
#include "PcDesktopApp.h"
#include "PcAppCatalog.h"


#include <ctime>
#include <functional>
#include <memory>
#include <utility>


class PcMachine;
class PcBios;
class PcCoreShell;


// Машина, на которой работает графическая оболочка: кадр, клавиши, диски, консоль, звук.
// Две реализации: PC (Dimobox Core в ПЗУ BIOS) и DimoboxOS (зелёная система на своём процессоре).
// разрешения графической оболочки (4:3, 5:4 и широкие 16:9) и номера режимов VESA (32 бита на точку)
struct PcGuiResolution
{
    int width;
    int height;
    uint16_t vesa;
};

inline const PcGuiResolution PcGuiResolutions[] =
{
    { 640, 480, 0x112 }, { 800, 600, 0x115 }, { 1024, 768, 0x118 }, { 1280, 720, 0x161 },
    { 1280, 1024, 0x11B }, { 1366, 768, 0x165 }, { 1920, 1080, 0x16D }, { 2400, 1080, 0x175 }, { 2560, 1080, 0x170 },
    { 3200, 1440, 0x176 }, { 3440, 1440, 0x172 },
};

// ближайшее поддерживаемое разрешение (точное совпадение, иначе по ширине)
inline const PcGuiResolution& PcGuiFindResolution(int width, int height)
{
    for (const PcGuiResolution& r : PcGuiResolutions)
    {
        if (r.width == width && r.height == height)
        {
            return r;
        }
    }

    const PcGuiResolution* best = &PcGuiResolutions[0];

    for (const PcGuiResolution& r : PcGuiResolutions)
    {
        if (r.width <= width && (r.height * 4 == r.width * 3 || r.width == 1280))
        {
            best = &r;
        }
    }

    return *best;
}


class PcGuiHost
{

public:

    virtual ~PcGuiHost() = default;

    struct Drive
    {
        char letter;
        std::string kind;
        PcVolume* volume;
    };

    // включить графический режим; width и height — желаемые, на выходе — что получилось
    virtual void SetMode(int& width, int& height) = 0;

    // кадр width x height, 32 бита на точку (0x00RRGGBB)
    virtual uint32_t* Frame() = 0;

    // клавиша как у INT 16h: скан-код << 8 | ASCII
    virtual bool TakeKey(uint16_t& key) = 0;

    // false — оболочку закрыли (загрузка, перезапуск, выход в командную строку)
    virtual bool Active() = 0;

    // пауза в конце такта оболочки
    virtual void Idle() {}

    virtual void MouseOn(bool on) { (void)on; }

    virtual std::vector<Drive> Drives() = 0;

    virtual void Remount() {}

    // программа из файлового менеджера; false — пусть её выполнит окно консоли
    virtual bool RunProgram(const std::string& fullPath) = 0;

    virtual std::string Prompt() = 0;

    // команда консоли; output — что она напечатала. false — команда увела из оболочки
    virtual bool Command(const std::string& line, std::string& output) = 0;

    // пункты меню «Пуск»: полноэкранная консоль, настройка, загрузка с диска, перезапуск
    virtual void FullConsole() = 0;

    virtual bool HasSetup() { return false; }

    virtual void OpenSetup() {}

    virtual bool HasBoot() { return false; }

    virtual void Boot() {}

    virtual void Reset() = 0;

    virtual std::string ConsoleLabel() { return "Full-screen console"; }

    virtual std::string ResetLabel() { return "Restart"; }

    virtual std::string MenuTitle() { return "Dimobox Core"; }

    virtual std::string MenuSubtitle() { return "PC BIOS 2.0"; }

    // кадр показывается в одном цвете с инверсией яркости (зелёная DimoboxOS)
    virtual bool Monochrome() { return false; }

    virtual std::time_t Time() { return std::time(nullptr); }

    virtual bool SoundOn() = 0;

    // Общая громкость ВМ, 0..100%; 0 — тишина без остановки воспроизведения.
    virtual int Volume() const { return 100; }

    virtual void SetVolume(int percent) { (void)percent; }

    // динамик: частота в Гц, 0 — тишина
    virtual void Tone(int freq) = 0;

    // звук PCM 16 бит моно через Intel HD Audio машины; false — такого вывода нет (тогда динамик)
    virtual bool PlayPcm(const int16_t* samples, size_t count, int rate) { (void)samples; (void)count; (void)rate; return false; }

    virtual bool HasPcm() { return false; }

    virtual void StopPcm() {}

    // файл обоев рабочего стола (BMP), пусто — обои не сохраняются
    virtual std::string WallpaperFile() { return {}; }

    // настройки оболочки (gui.cfg), пусто — не сохраняются
    virtual std::string SettingsFile() { return {}; }

    // окно System: заголовок, подзаголовок и строки «название — значение»
    virtual std::string SystemTitle() = 0;

    virtual std::string SystemSubtitle() = 0;

    virtual std::vector<std::pair<std::string, std::string>> SystemInfo(int width, int height) = 0;
};


// Графическая оболочка Dimobox Core: файловый менеджер в стиле Windows 3.1.
// Две панели (как у File Manager / Norton): в каждой диск и папка, копирование и перенос
// между панелями, папки, удаление, просмотр текста, запуск программ. Мышь PS/2 и клавиатура.
// Рисует сам в линейный буфер VESA (32 бита на точку), разрешение 640x480, 800x600 или 1024x768.
class PcCoreGui
{

public:

    PcCoreGui(PcMachine& machine, PcBios& bios, PcCoreShell& shell);

    // на другой машине (DimoboxOS)
    explicit PcCoreGui(PcGuiHost& host);

    ~PcCoreGui();

    // включить режим VESA, мышь и показать окно
    void Start();

    // клавиши и мышь (из цикла экранов BIOS)
    void Tick();

    // пакет мыши PS/2 из IRQ12: кнопки (1 — левая, 2 — правая), смещение (dy > 0 — вверх)
    void MousePacket(uint8_t buttons, int dx, int dy, int wheel = 0);

    // мышь хоста без захвата: указатель в точках кадра и кнопки
    void MouseAt(int x, int y, uint8_t buttons, int wheel = 0);

    // сколько раз кадр перерисован (хост показывает новый кадр, только если число изменилось)
    uint64_t Frames() const { return frames; }

    // разрешение, с которым оболочка откроется (меняется командой mode и кнопкой окна)
    int width = 800;
    int height = 600;

    // Физическое разрешение отдельно от логических координат интерфейса.
    int ScreenWidth() const { return screenWidth > 0 ? screenWidth : width; }
    int ScreenHeight() const { return screenHeight > 0 ? screenHeight : height; }
    void SetScreenSize(int w, int h);
    int UiScale() const { return uiScale; }
    int MaxUiScale() const;
    void SetUiScale(int percent);

    // для тестов
    std::string StatusText() const { return status; }

    std::string PanePath(int pane) const;

    void PressKey(uint16_t key);


private:

    std::unique_ptr<PcGuiHost> ownHost;
    PcGuiHost& host;

    uint64_t frames = 0;
    int screenWidth = 0, screenHeight = 0;
    int layoutWidth = 0, layoutHeight = 0;
    int uiScale = 100;
    std::vector<uint32_t> scaledRow;
    void ApplyUiScale();
    void QueueMouse(uint8_t buttons, int dx, int dy, int wheel);

    // зелёная тема DimoboxOS: кадр потом инвертируется по яркости, поэтому тёмные от природы части
    // (консоль, панель задач, меню) рисуются заранее инвертированными — и остаются тёмными
    bool mono = false;

    uint32_t Dk(uint32_t color) const { return mono ? (0xFFFFFF - color) : color; }

    struct Pane
    {
        char drive = 0;
        std::string path = "\\";
        std::vector<PcFileEntry> entries;
        int selected = 0;
        int scroll = 0;
        std::vector<bool> marked;
    };

    Pane panes[2];

    int active = 0;

    // мышь
    int mouseX = 0;
    int mouseY = 0;
    uint8_t mouseButtons = 0;
    uint8_t pendingButtons = 0;
    int pendingDx = 0;
    int pendingDy = 0;
    bool mouseChanged = false;
    uint64_t lastClickMs = 0;
    int lastClickPane = -1;
    int lastClickRow = -1;

    // диалоги
    enum class Dialog { None, Confirm, Input, Message, Viewer };
    enum class Action { None, Copy, Move, Delete, MakeFolder };

    Dialog dialog = Dialog::None;
    Action action = Action::None;
    std::string dialogTitle;
    std::string dialogText;
    std::string inputText;
    std::vector<std::string> viewerLines;
    int viewerTop = 0;

    std::string status;

    bool dirty = true;

    // кнопки панели инструментов (для мыши)
    struct Button
    {
        int x, y, w, h;
        int command;
        std::string label;
    };

    std::vector<Button> buttons;

    // ---- рисование ----
    uint32_t* Frame();
    void Fill(int x, int y, int w, int h, uint32_t color);
    void Bevel(int x, int y, int w, int h, bool raised);
    void Text(int x, int y, const std::string& text, uint32_t color);
    // style: 0 — обычный, 1 — полужирный, 2 — моноширинный, 3 — заголовок
    void TextStyle(int x, int y, const std::string& text, uint32_t color, int style);
    int TextWidth(const std::string& text, int style = 0) const;
    void Gradient(int x, int y, int w, int h, uint32_t top, uint32_t bottom);
    void DrawButton(int x, int y, int w, int h, const std::string& label, bool pressed);
    void DrawCursor();
    void Draw();

    // кадр собирается в своём буфере и целиком копируется на экран — без мерцания (экран не видит полуготовый кадр)
    void DrawScene();
    void DrawFiles();
    std::vector<uint32_t> backBuffer;
    bool backActive = false;
    void DrawPane(int index);
    void DrawDialog();

    // ---- геометрия ----
    int PaneX(int index) const;
    int PaneWidth() const;
    int ListTop() const;
    int ListRows() const;
    int RowHeight() const { return 18; }

    // ---- действия ----
    void Load(int index);
    void Navigate(int index, int row);
    void Execute(int command);
    void Open();
    void AskTransfer(bool move);
    void AskDelete();
    void Confirm(bool yes);
    void ShowMessage(const std::string& title, const std::string& text);
    void View(const std::string& path);
    void Click(int x, int y);
    void HandleKey(uint16_t key);
    void SelectDrive(int index, char letter);

    std::vector<std::string> Selection(int index);
    std::string FullPath(int index, const std::string& name) const;
    PcVolume* VolumeOf(char letter);
    bool CopyTree(PcVolume* from, const std::string& source, PcVolume* to, const std::string& target, int& files);
    bool RemoveTree(PcVolume* volume, const std::string& path, int& files);


    // ================= рабочий стол (PcGuiApps.cpp) =================
    // Панель задач внизу, окна приложений поверх файлового менеджера:
    // Блокнот, Сапёр, Консоль (команды Dimobox Core), Музыка (динамик PC).

public:

    enum class App { Notepad = 0, Mines, Console, Music, Calc, System, Browser, Paint, Clock, Snake, Photos, Player, Video, Settings, External, Store = 18 };

    static const int AppCount = 19;

    // значки (PcGuiIcons.cpp): сглаженные рисунки; Letter — плитка с первой буквой названия
    enum class IconKind { Letter = 0, Folder, Disc, Notepad, Mines, Console, Music, Calc, System, Browser, Paint, Clock, Snake,
        Photos, Player, Video, Settings, Store, Writer, Sheets, Slides, Cube, Game, Blocks, Numbers, Stopwatch, TicTac, Code, Help, Tasks };
    // встроенный значок по слову («writer», «doom», «store» ...); false — не найден
    static bool IconByName(const std::string& word, int& kind, uint32_t& color);

    // ждёт ли программа ввода текста (адрес и поля браузера, Блокнот, Консоль) — на телефоне открыть клавиатуру
    bool WantsText() const
    {
        return (focus == (int)App::Browser && (browserEditing || webFieldFocus >= 0)) || focus == (int)App::Notepad || focus == (int)App::Console || (focus >= (int)App::External && focus < (int)App::External + 4 && externalApps[focus - (int)App::External] && externalApps[focus - (int)App::External]->wantsText);
    }

    // для тестов: браузер
    void BrowserShow(const std::string& html, const std::string& url) { BrowserSetPage(html, url, "text/html"); }

    std::string BrowserTitle() const { return webTitle; }

    int BrowserLinkCount() const { return (int)webLinks.size(); }
    // для тестов: адрес, ссылка, переход, прокрутка, ожидание загрузки, точки кнопок
    std::string BrowserAddress() const { return browserUrl; }
    std::string BrowserLinkUrl(int i) const { return i >= 0 && i < (int)webLinks.size() ? webLinks[(size_t)i] : std::string(); }
    void BrowserGo(const std::string& url) { BrowserOpen(url, true); }
    int BrowserScroll() const { return webScroll; }
    bool BrowserLoading() const { return webJob != nullptr; }
    void BrowserPoints(int& backX, int& backY, int& homeX, int& homeY, int& barX, int& barY, int& barH) const;

    std::string BrowserText() const;

    static const int TaskbarHeight = 30;

    void OpenApp(App app);
    bool LaunchApplication(char drive, const std::string& path) { return OpenExternal(drive, path); }

    // свернуть на панель задач (окно остаётся открытым) и развернуть / восстановить
    void MinimizeApp(int index);

    void ToggleMaximize(int index);

    bool AppOpen(App app) const { return windows[(int)app].open; }

    // Снимок для тестов: index = -1 — проводник, 0..AppCount-1 — приложение.
    // visible означает «не свёрнуто»; перекрытие другим окном его не меняет.
    struct WindowInfo
    {
        int x = 0, y = 0, w = 0, h = 0;
        bool open = false, visible = false, maximized = false, focused = false;
    };

    WindowInfo GetWindowInfo(int index) const;

    // для тестов
    std::vector<std::string> NoteText() const { return noteLines; }

    std::vector<std::string> ConsoleText() const { return consoleLines; }

    int MinesOpened() const;

    bool MelodyPlaying() const { return melodyIndex >= 0; }

    void ConsoleCommand(const std::string& command) { ConsoleRun(command); }

    void MinesPress(int col, int row, bool flag) { MinesClick(col, row, flag); }

    void PlaySong(int index) { PlayMelody(index); }

    void CalcInput(char key) { CalcKey(key); }

    std::string CalcText() const { return calcDisplay; }

    bool FilesVisible() const { return filesVisible; }

    void MinimizeFiles();

private:

    int Bottom() const { return height - TaskbarHeight; }

    struct Window
    {
        int x = 0, y = 0, w = 0, h = 0;
        bool open = false;

        // развёрнуто на весь рабочий стол: прежние место и размер — для восстановления
        bool maximized = false;
        int rx = 0, ry = 0, rw = 0, rh = 0;
    };

    struct StoreJob;
    std::shared_ptr<StoreJob> storeJob;
    std::vector<PcAppEntry> storeEntries;
    int storeSelected = 0, storeTop = 0;
    std::vector<int> storeVisibleRows;
    std::string storeMessage;
    void DrawStore(int x, int y, int w, int h);
    void StoreCommand(int command);
    void StoreTick();
    void StoreWheel(int steps);
    int storePageRows = 1;
    void StopStore();
    // установленные приложения: .dapp в корне дисков и в APPS/*/ — на рабочем столе и в меню «Пуск»
    struct InstalledApp
    {
        char drive;
        std::string path, title, folder, id, version;
        int64_t installedAt = 0;
    };
    std::vector<InstalledApp> installedApps;
    size_t startAppOffset = 0;
    size_t startAppCount = 0;
    uint64_t installedScanMs = 0;
    void ScanInstalled(bool force = false);
    bool StoreUninstall(const std::string& id);
    std::string StoreInstalledVersion(const std::string& id, char* drive = nullptr, std::string* entry = nullptr);
    char storeImportDrive = 0;
    std::string storeImportFolder;
    bool storeAutoLoaded = false;
    int storeTab = 0;               // 0 — каталог, 1 — установленные

    // значки
    struct DappIcon
    {
        int kind = 0;
        uint32_t color = 0;
        std::string title, letter;
        std::vector<uint32_t> bmp;
        int bw = 0, bh = 0;
    };
    std::map<std::string, DappIcon> dappIcons;
    void Blit(const uint32_t* argb, int w, int h, int x, int y, int size);
    void DrawIcon(int kind, int x, int y, int size, uint32_t color = 0, const std::string& letter = std::string());
    static int AppIconKind(int app);
    const DappIcon& DappInfo(char drive, const std::string& path);
    void DrawDappIcon(char drive, const std::string& path, int x, int y, int size);
    Window windows[AppCount];

    std::unique_ptr<PcDesktopApp> externalApps[4];
    char externalDrive[4] = {};
    std::string externalPath[4];
    uint64_t externalFrameMs = 0;
    bool OpenExternal(char drive, const std::string& path);
    void DrawExternal(int index, int x, int y, int w, int h);

    std::vector<int> zorder;        // снизу вверх

    int focus = -1;                 // -1 — файловый менеджер

    int dragWindow = -1;
    // Маска неподвижна до отпускания мыши; геометрия считается от начала захвата.
    enum ResizeEdge { ResizeLeft = 1, ResizeRight = 2, ResizeTop = 4, ResizeBottom = 8 };
    int resizeEdges = 0;
    Window resizeStart;
    int resizeMouseX = 0, resizeMouseY = 0;
    int filesZ = 0;                 // сколько окон приложений находится ниже проводника

    int CaptionCommand(int index, int x, int y) const;
    int ResizeAt(int x, int y, int& index) const;
    void ResizeDraggedWindow(Window& win, int x, int y);
    void FocusFiles();
    void RemoveFromZOrder(int index);
    int TopWindowFocus() const;

    // время прошлого щелчка по заголовку окна (двойной щелчок — развернуть)
    uint64_t lastTitleMs = 0;
    int lastTitleWindow = -1;
    int lastTitleX = 0, lastTitleY = 0;
    int dragDx = 0;
    int dragDy = 0;

    std::vector<Button> appButtons;

    // границы текста текущего окна приложения; -1 отключает локальное ограничение
    int textClipX = 0;
    int textClipY = 0;
    int textClipW = -1;
    int textClipH = -1;

    // Блокнот
    std::vector<std::string> noteLines{ "" };
    int noteRow = 0;
    int noteCol = 0;
    int noteTop = 0;
    int noteLeft = 0;
    char noteDrive = 0;
    std::string notePath;
    bool noteModified = false;
    bool noteNaming = false;
    std::string noteName;
    std::string noteStatus;

    // Сапёр 9x9, 10 мин: бит 0 — мина, 1 — открыта, 2 — флажок
    static const int MineCols = 9;
    static const int MineRows = 9;
    static const int MineCount = 10;
    uint8_t mineCell[MineCols * MineRows] = {};
    int mineState = 0;              // 0 — игра, 1 — проигрыш, 2 — победа
    bool mineFirst = true;
    uint64_t mineStartMs = 0;
    int mineSecond = -1;

    // Консоль
    std::vector<std::string> consoleLines;
    std::string consoleInput;
    std::vector<std::string> consoleHistory;
    int historyIndex = 0;

    // Музыка
    struct Note
    {
        uint16_t freq;      // 0 — пауза
        uint16_t ms;
    };

    std::vector<Note> melody;
    size_t melodyPos = 0;
    uint64_t noteEndMs = 0;
    bool noteGap = false;
    int melodyIndex = -1;
    bool startupPlayed = false;
    int clockMinute = -1;

    // рабочий стол: файловый менеджер можно свернуть, значки, меню «Пуск», обои (кэш)
    bool filesVisible = true;

    // окно файлового менеджера (по умолчанию небольшое, в левом верхнем углу); w == 0 — ещё не задано
    Window filesWin;

    void EnsureFilesWindow();

    bool InFiles(int x, int y) const;

    void ToggleMaximizeFiles();

    // события мыши по порядку: быстрое нажатие и отпускание в одном такте не теряются
    struct MouseEvent
    {
        int dx, dy;
        uint8_t buttons;
        int wheel = 0;          // колесо: > 0 — к себе (вниз по странице)
    };

    std::vector<MouseEvent> mouseQueue;
    bool startOpen = false;
    int desktopSelected = -1;
    uint64_t lastIconMs = 0;

    // значки рабочего стола: свои места (x, y; -1 — по сетке), размер 24/32/48, порядок (0 — обычный, 1 — по имени);
    // перетаскивание мышью; хранится рядом с обоями (файл .icons)
    int iconPos[96][2];     // 0..31 — встроенные, 70..89 — установленные приложения
    bool iconsLoaded = false;
    int iconSize = 32;
    int iconSort = 0;
    int dragIcon = -1;
    int dragIconDx = 0;
    int dragIconDy = 0;
    void LoadIcons();
    void SaveIcons();
    std::vector<uint32_t> wallpaper;
    int wallpaperW = 0;
    int wallpaperH = 0;

    // калькулятор
    std::string calcDisplay = "0";
    double calcStored = 0;
    char calcOp = 0;
    bool calcNew = true;

    void DrawDesktop();
    void DrawStartMenu();
    void DrawCalc(int x, int y, int w, int h);

    // ---- браузер, рисование, часы, змейка (PcGuiApps2.cpp) ----
    struct WebRun
    {
        std::string text;       // в кодах шрифта экрана
        int style = 0;          // 0 обычный, 1 полужирный, 2 моноширинный, 3 заголовок
        int link = -1;
        int image = -1;         // картинка страницы (webImages)
        int field = -1;         // поле формы (webFields)
        bool spaceBefore = false;
    };

    // формы страницы: поля ввода, кнопки отправки, скрытые значения
    struct WebForm
    {
        std::string action;
        std::string method;
    };

    struct WebField
    {
        int form = -1;
        std::string name;
        std::string value;
        std::string type;       // text, password, hidden, submit
    };

    std::vector<WebForm> webForms;
    std::vector<WebField> webFields;
    int webFieldFocus = -1;

    void BrowserSubmit(int form, int button);

    struct WebImage
    {
        std::string url;
        std::vector<uint32_t> px;
        int w = 0, h = 0;
    };

    struct WebImageJob;
    std::vector<WebImage> webImages;
    std::shared_ptr<WebImageJob> webImageJob;

    struct WebBlock
    {
        std::vector<WebRun> runs;
        int indent = 0;
        bool pre = false;
        int gapBefore = 0;
    };

    struct WebWord
    {
        std::string text;
        int x = 0;
        int width = 0;
        int style = 0;
        int link = -1;
        int image = -1;
        int field = -1;
    };

    struct WebLine
    {
        std::vector<WebWord> words;
        int height = 18;
    };

    struct WebJob;

    std::string browserUrl;
    std::string browserInput;
    bool browserEditing = false;
    std::vector<std::string> browserHistory;
    std::vector<WebBlock> webBlocks;
    std::vector<WebLine> webLines;
    std::vector<std::string> webLinks;
    std::string webTitle;
    std::string webStatus;
    int webScroll = 0;
    // полоса прокрутки браузера: дорожка (x, верх, высота), высота ползунка, всего строк; перетаскивание ползунка
    int webBarX = 0, webBarY = 0, webBarH = 0, webThumb = 0, webTotal = 0;
    bool webThumbDrag = false;
    int webRefreshes = 0;       // перенаправлений <meta refresh> подряд
    int webThumbGrab = 0;
    void BrowserWheel(int steps);
    bool BrowserBarMouse(int x, int y, bool leftDown, bool held);
    int webLayoutWidth = -1;
    int webViewX = 0, webViewY = 0, webViewW = 0, webViewH = 0;
    std::shared_ptr<WebJob> webJob;

    std::vector<uint32_t> paintCanvas;
    int paintW = 0, paintH = 0;
    int paintX = 0, paintY = 0;
    uint32_t paintColor = 0x1C2430;
    int paintSize = 3;
    int paintLastX = -1, paintLastY = -1;
    std::string paintStatus;

    std::vector<std::pair<int, int>> snake;
    int snakeDir = 0, snakeNextDir = 0;
    std::pair<int, int> snakeFood{ 5, 5 };
    int snakeScore = 0;
    int snakeBest = 0;
    bool snakeOver = true;
    uint64_t snakeStepMs = 0;
    int clockSecond = -1;

    void DrawBrowser(int x, int y, int w, int h);
    void DrawPaint(int x, int y, int w, int h);
    void DrawClock(int x, int y, int w, int h);
    void DrawSnake(int x, int y, int w, int h);
    void BrowserOpen(const std::string& url, bool remember = true);
    void BrowserSetPage(const std::string& body, const std::string& url, const std::string& contentType);
    void BrowserLayout(int width);
    bool BrowserKey(uint16_t key);
    void BrowserClick(int x, int y);
    void BrowserTick();
    void BrowserImagesTick();
    void BrowserCommand(int command);
    void PaintMouse(int x, int y, bool down);
    void PaintCommand(int command);
    void SnakeReset();
    void SnakeTick();
    bool SnakeKey(uint16_t key);
    void PlayNote(int freq, int ms, double level = 1.0);
    void PlayWavSelected();

    // ---- фото, плеер, видео, обои (PcGuiApps3.cpp) ----
    struct MediaFile
    {
        char drive;
        std::string path;
        std::string name;
    };

    struct AudioJob;
    struct VideoJob;

    std::vector<MediaFile> photoFiles;
    int photoIndex = -1;
    std::vector<uint32_t> photoPx;
    int photoW = 0, photoH = 0;
    std::string photoStatus;

    std::vector<MediaFile> playlist;
    int trackIndex = -1;
    std::vector<int16_t> trackPcm;
    int trackRate = 44100;
    size_t trackOffset = 0;
    uint64_t trackStartMs = 0;
    bool trackPlaying = false;
    int volume = 80;
    std::string playerStatus;
    std::shared_ptr<AudioJob> audioJob;
    uint64_t lastVisualMs = 0;

    std::shared_ptr<VideoJob> videoJob;
    std::vector<uint32_t> videoPx;
    int videoW = 0, videoH = 0;
    uint64_t videoStartMs = 0;
    std::string videoStatus;

    std::vector<uint32_t> webImage;
    int webImageW = 0, webImageH = 0;

    std::vector<uint32_t> customWallpaper;
    int customWallW = 0, customWallH = 0;
    bool wallpaperChecked = false;

    void DrawPhotos(int x, int y, int w, int h);
    void DrawPlayer(int x, int y, int w, int h);
    void DrawVideo(int x, int y, int w, int h);
    void DrawImageFit(const std::vector<uint32_t>& px, int iw, int ih, int x, int y, int w, int h, bool clip = false);
    void MediaCommand(int command);
    bool MediaKey(App app, uint16_t key);
    void MediaClick(App app, int x, int y);
    void MediaTick();
    std::vector<MediaFile> FolderFiles(const char* const* extensions);
    void PhotoShow(int index);
    void PlayerOpen();
    void PlayerPlay(int index);
    void PlayerPush(size_t from);
    size_t PlayerPosition() const;
    void PlayerPause();
    void VideoOpen();
    void VideoStop();
    void SetWallpaper(const std::vector<uint32_t>& px, int w, int h, bool save);
    void LoadSavedWallpaper();

    // ---- параметры, контекстное меню, звук запуска (PcGuiApps3.cpp) ----
    uint32_t accentTop = 0x4A88E6, accentBottom = 0x2F6FD0;
    int accentIndex = 0;
    int fontFamily = 0;
    int mouseSpeed = 100;
    int mouseRestX = 0, mouseRestY = 0;
    bool startupSound = true;
    bool guiSettingsLoaded = false;
    uint64_t toneOffMs = 0;
    int snakeQueue[2] = { -1, -1 };

    struct ContextItem
    {
        std::string label;
        std::function<void()> action;
    };

    std::vector<ContextItem> contextItems;
    bool contextOpen = false;
    int contextX = 0, contextY = 0;

    void DrawSettings(int x, int y, int w, int h);
    void SettingsCommand(int command);
    void LoadGuiSettings();
    void SaveGuiSettings();
    void ApplyAccent();
    void PlayStartupSound();
    void OpenContextMenu(int x, int y);
    void DrawContextMenu();
    void ContextClick(int x, int y);
    void DrawSystem(int x, int y, int w, int h);
    void TaskButton(int x, int y, int w, const std::string& label, bool active, int command);
    void CalcKey(char key);

    void Client(int index, int& x, int& y, int& w, int& h) const;
    void CloseApp(int index);
    void FocusApp(int index);
    int WindowAt(int x, int y) const;

    void DrawApps();
    void DrawTaskbar();
    void DrawWindow(int index);
    void DrawNotepad(int x, int y, int w, int h);
    void DrawMines(int x, int y, int w, int h);
    void DrawConsole(int x, int y, int w, int h);
    void DrawMusic(int x, int y, int w, int h);

    // мышь и клавиши для окон; true — событие забрало окно или панель задач
    bool AppMouse(int x, int y, bool leftDown, bool rightDown, bool leftUp);
    bool AppKey(uint16_t key);
    void AppCommand(int command);
    void AppsTick();

    void NoteKey(uint16_t key);
    void NoteNew();
    void NoteOpen(char drive, const std::string& path);
    void NoteOpenSelected();
    bool NoteSave();
    void NoteClamp();

    void MinesReset();
    void MinesClick(int col, int row, bool flag);

    void ConsoleKey(uint16_t key);
    void ConsoleRun(const std::string& command);
    void ConsolePrint(const std::string& text);

    void PlayMelody(int index);
    void StopMelody();
    void Tone(int freq);
};
