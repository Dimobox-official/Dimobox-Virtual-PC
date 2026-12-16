#pragma once

#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

class PcState;


// журнал для отладки (--pc-headless): вызовы BIOS и порты VGA/8042; nullptr — выключен
inline FILE* pcTrace = nullptr;
inline uint64_t pcVgaPlanarWrites = 0;
inline uint64_t pcVgaOtherWrites = 0;


class PcMachine;
struct PcConfig;
class PcCpu;
class PcDisk;
class PcCoreShell;
class PcCoreGui;


// BIOS PC-режима. Сервисы реализованы на C++ (HLE): вектор прерывания указывает
// на заглушку в ПЗУ F000:xxxx с инструкцией-ловушкой 0F FF nn, процессор вызывает Hle(nn).
// Так работают INT 10h (видео), 13h (диски), 15h (система, карта памяти E820),
// 16h (клавиатура), 1Ah (часы), а также обработчики IRQ0 и IRQ1.
// своё разрешение VESA (режимы 17Eh и 17Fh); 0 — выключено
void PcBiosSetCustomMode(int width, int height);


class PcBios
{

public:


    // снимок состояния (PcSnapshot.cpp): сохранить или восстановить поля
    void Snapshot(PcState& s);
    explicit PcBios(PcMachine& machine);

    ~PcBios();

    // ПЗУ, таблица векторов, область данных BIOS, экран POST
    void Post();

    // загрузочный сектор с первого доступного диска, начиная с устройства from в порядке загрузки;
    // false — загрузиться не с чего
    bool Boot(int from = 0);

    // следующее устройство в порядке загрузки: INT 18h (на диске нет системы) пробует его
    // (4 устройства: порядок из Setup и USB-флешка телефона — сразу после жёсткого диска или первой)
    int bootNext = 4;

    // загрузка идёт с USB-флешки: она — диск 80h, жёсткий диск C: — 81h (как «подмена дисков» настоящих BIOS)
    bool usbFirst = false;

    // расширенная область данных BIOS (мышь PS/2) по сегменту из 40:0E
    uint8_t* Ebda();

    // процессор ждёт в ПЗУ: нажмите клавишу, чтобы повторить загрузку
    void EnterIdle();


    // ---- экраны BIOS и оболочка Dimobox Core (PcBiosScreens.cpp, PcShell.cpp) ----

    enum class Applet { None, Logo, NoBoot, Setup, Shell, Gui };

    // текстовый режим оболочки: 80x25, 80x50 или 40x25 (экран очищается)
    void SetTextMode(int columns, int rows);

    // режим VESA по номеру (как INT 10h AX=4F02h); false — нет такого режима
    bool SetVesaMode(uint16_t number);

    PcCoreGui& Gui() { return *gui; }

    bool HasGui() const { return gui != nullptr; }

    // переводит процессор в цикл ПЗУ, который вызывает экран на каждом тике
    void StartApplet(Applet applet, bool reset = true);

    void SetApplet(Applet a) { applet = a; }
    void SnapshotApplet(PcState& s);

    // есть ли клавиша в буфере (не забирая её)
    bool TakeKeyPeek(uint16_t& key) { return PeekKey(key); }

    PcCoreShell& Shell() { return *shell; }

    // после логотипа или выхода из Setup: загрузка по порядку или экран «нет диска»
    void ProceedBoot();

    // клавиша из буфера BIOS (AH — скан-код, AL — символ)
    bool TakeKey(uint16_t& key);

    void ClearScreen(uint8_t attr);

    void WriteAt(int row, int col, const std::string& text, uint8_t attr);

    // строка UTF-8 (уже переведённая) — в кодах шрифта экрана
    void WriteUi(int row, int col, const std::string& utf8, uint8_t attr);

    PcMachine& Machine() { return m; }

    PcCpu& Processor() { return Cpu(); }

    Applet CurrentApplet() const { return applet; }

    // указатель мыши в Setup (точки экрана 640x400): рисуется поверх текста при выводе кадра
    bool SetupPointer(int& x, int& y) const
    {
        x = setupMouseX;
        y = setupMouseY;
        return applet == Applet::Setup && setupMouseShown;
    }

    static const uint16_t AppletLoop = 0x2200;

    void Hle(uint8_t vector);

    // текстовый вывод (для POST и сообщений): телетайп как INT 10h AH=0Eh
    void Print(const std::string& text, uint8_t attr = 0x07);

    void SetVideoMode(uint8_t mode, bool clear = true);


    // адреса внутри сегмента F000
    static const uint16_t StubBase = 0x1000;
    static const uint16_t IdleLoop = 0x2000;
    static const uint16_t MouseStub = 0x2100;
    static const uint16_t Font8 = 0xA000;
    static const uint16_t Font16 = 0xA800;
    static const uint16_t Font14 = 0xB800;
    static const uint16_t VideoInfo = 0xC700;
    static const uint16_t DiskParams0 = 0xE401;
    static const uint16_t DiskParams1 = 0xE411;
    static const uint16_t ConfigTable = 0xE6F5;
    static const uint16_t FloppyTable = 0xEFC7;
    static const uint16_t VideoParams = 0xF0A4;


    // номер привода CD для INT 13h после загрузки без эмуляции
    static const uint8_t CdDrive = 0xE0;


private:

    PcMachine& m;

    struct V86VideoWrite
    {
        uint32_t address;
        uint8_t value;
    };

    struct V86VideoFill
    {
        uint32_t address = 0;
        uint16_t value = 0;
        uint16_t words = 0;
    };

    std::vector<V86VideoWrite> v86VideoWrites;
    V86VideoFill v86VideoFill;

    void RunV86VideoWrites();

    // загрузка с CD по El Torito
    struct ElTorito
    {
        bool active = false;
        uint8_t media = 0;          // 0 — без эмуляции, 1..3 — дискета
        uint32_t rba = 0;           // сектор образа на CD
        uint16_t loadSegment = 0;
        uint16_t count = 0;
    };

    ElTorito elTorito;

    Applet applet = Applet::None;

    uint64_t appletStartMs = 0;

    // Setup: вкладка, строка, изменяемая копия настроек, последняя отрисованная секунда
    int setupTab = 0;

    int setupItem = 0;

    // мышь в Setup: курсора нет, пока ей не двинули; точка в 640x400, нажатия и колесо — из IRQ12 до следующего SetupTick
    bool setupMouseShown = false;
    int setupMouseX = 320, setupMouseY = 200;
    uint8_t setupMouseButtons = 0;
    bool setupClickLeft = false, setupClickRight = false;
    int setupClickRow = 0, setupClickCol = 0;
    int setupWheel = 0;
    bool setupMouseMoved = false;
    bool setupCursorDrawn = false;
    int setupCursorRow = 0, setupCursorCol = 0;
    void SetupMouse(uint8_t buttons, int dx, int dy, int wheel);
    void SetupCursorPaint();
    void SetupMouseEnable(bool on);

    PcConfig* setupConfig = nullptr;

    long long setupSecond = 0;

    std::string setupMessage;

    // Secure Boot: какое устройство не прошло проверку при последней загрузке
    std::string secureViolation;

    struct SetupLine
    {
        int id;                 // 0 — строка только для чтения
        std::string label;
        std::string value;
        std::string help;
    };

    std::vector<SetupLine> SetupLines();

    void SetupChange(int id, int direction);

    bool SetupAction(int id);

    // первые 512 байт загрузчика устройства ("floppy", "hdd", "cd")
    bool BootCode(const std::string& device, std::vector<uint8_t>& code);

    static std::string BootHash(const std::vector<uint8_t>& code);

    // Secure Boot выключен или загрузчик зарегистрирован
    bool Trusted(const std::string& device);

    PcCoreShell* shell = nullptr;

    PcCoreGui* gui = nullptr;

    void AppletTick();

    void DrawLogo();

    void LogoTick();

    void DrawNoBoot();

    void NoBootTick();

    void DrawSetup();

    void SetupTick();

    void SaveSetup();

    // INT 20h / 21h для программ оболочки
    void ShellService(uint8_t vector);

    bool BootCd();

    // INT 1Ah AH=B1h
    void PciBios();

    // INT 10h AX=4Fxxh: VESA BIOS Extensions 2.0
    void Vesa();

    // мышь PS/2 через BIOS: INT 15h C2h и IRQ12; состояние в EBDA (22h обработчик, 26h..2Ah пакет)
    void MouseServices();

    void MouseIrq();

    void CdDisk();

    bool extendedPrefix = false;

    int pauseSkip = 0;

    PcCpu& Cpu();

    // область данных BIOS (физический адрес 0x400 + offset)
    uint8_t Mem8(uint32_t a);
    void SetMem8(uint32_t a, uint8_t v);
    uint8_t Bda8(uint32_t offset);
    uint16_t Bda16(uint32_t offset);
    uint32_t Bda32(uint32_t offset);
    void SetBda8(uint32_t offset, uint8_t v);
    void SetBda16(uint32_t offset, uint16_t v);
    void SetBda32(uint32_t offset, uint32_t v);

    void BuildRom();
    void BuildVectors();
    void BuildDataArea();

    void SetCarry(bool on);
    void SetZero(bool on);

    // ---- видео ----
    void Video();
    uint32_t TextBase() const;
    uint32_t PageBase(int page);
    void Teletype(uint8_t ch, int page, uint8_t color);
    void WriteCharAt(int page, int row, int col, uint8_t ch, uint8_t attr, bool setAttr);
    void Scroll(int lines, uint8_t attr, int top, int left, int bottom, int right, bool up);
    void SetCursor(int page, int row, int col);
    void UpdateHardwareCursor();
    void DrawGlyph13(int row, int col, uint8_t ch, uint8_t color);
    bool PlanarMode() const;
    uint32_t PlanarLineBytes() const;
    void DrawGlyphPlanar(int row, int col, uint8_t ch, uint8_t color);
    void PutPixelPlanar(uint32_t x, uint32_t y, uint8_t color);
    uint8_t GetPixelPlanar(uint32_t x, uint32_t y);
    void Set256Palette();

    // ---- диски ----
    void Disk();
    PcDisk* DiskFor(uint8_t drive, bool& exists);

    // жёсткий диск BIOS номер n (80h + n): C:, общая папка, USB-флешка — в порядке номеров; nullptr — нет
    PcDisk* BiosHdd(int n);
    void DiskResult(uint8_t drive, uint8_t status);
    bool TransferSectors(PcDisk* disk, uint64_t lba, uint32_t count, uint32_t linear, bool write);
    void CopyToGuest(uint32_t linear, const uint8_t* data, size_t bytes);
    void DiskExtended(PcDisk* disk, uint8_t drive, uint8_t function);

    // ---- прочее ----
    void System();
    void Keyboard();
    void Time();
    void TimerTick();
    void KeyboardIrq();
    bool PushKey(uint16_t key);
    bool PeekKey(uint16_t& key);
    void PopKey();
    void StartBoot(uint8_t drive, const std::string& name);

    // Windows 9x на диске C: дописать Logo=0 в MSDOS.SYS (см. PcConfig::win9xLogoFix)
    void Win9xLogoFix();
};
