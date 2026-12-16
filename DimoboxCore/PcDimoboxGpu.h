#pragma once

#include <cstdint>
#include <string>
#include <vector>
#include "PcSvga3d.h"

class PcMachine;
class PcState;


// Своя видеокарта Dimobox GPU (PCI D1B0:0001, класс 03.00 — совместима с VGA).
// План и описание команд — docs/notes/dimobox-gpu-plan.md.
// Пока гость не включил карту (регистр ENABLE), работает обычный VGA + VESA BIOS (DISPI) — текстовые режимы,
// загрузка, установка Windows идут как с «std». Включённая карта показывает кадр из линейной видеопамяти.
//   BAR0 — линейный кадр (вся видеопамять, prefetchable), как у Bochs VBE.
//   BAR1 — порты (16 байт): +0 индекс, +4 значение регистра, +8 «звонок» (новый хвост кольца),
//          +C состояние прерывания (чтение — флаги, запись единиц — сброс).
// Команды — в кольце в памяти гостя (физический адрес, размер — степень двойки). Гость пишет команды и
// сообщает новый хвост; карта выполняет всё от головы до хвоста и двигает голову.
class PcDimoboxGpu : public PcSvga3dHost
{

public:

    explicit PcDimoboxGpu(PcMachine& machine) : m(machine) {}

    // постоянные устройства (их же читает драйвер гостя)
    static const uint16_t Vendor = 0xD1B0;
    static const uint16_t Device = 0x0001;
    static const uint16_t DefaultIoBase = 0xC700;
    static const uint32_t Magic = 0xD1B00001u;      // регистр ID: «D1B0», версия 1

    // регистры (индекс в порт +0, значение — порт +4)
    enum Reg : uint32_t
    {
        RegId = 0,              // только чтение: Magic
        RegCaps = 1,            // только чтение: CapXxx
        RegVramSize = 2,        // байт видеопамяти
        RegMaxWidth = 3,
        RegMaxHeight = 4,
        RegEnable = 5,          // 1 — показывать кадр карты (иначе VGA)
        RegWidth = 6,
        RegHeight = 7,
        RegBpp = 8,             // 8, 16, 32
        RegPitch = 9,           // байт на строку; 0 — по ширине (чтение — действующий)
        RegFbOffset = 10,       // смещение кадра в видеопамяти (двойная буферизация)
        RegRingLo = 11,         // физический адрес кольца
        RegRingHi = 12,
        RegRingSize = 13,       // байт, степень двойки 4 КБ..16 МБ; запись сбрасывает голову и хвост
        RegRingHead = 14,       // только чтение: докуда карта выполнила
        RegRingTail = 15,       // то же, что «звонок»
        RegFence = 16,          // только чтение: последний выполненный FENCE
        RegIrqMask = 17,        // какие флаги состояния поднимают IRQ
        RegCursorX = 18,
        RegCursorY = 19,
        RegCursorOn = 20,
        RegHostWidth = 21,      // только чтение: желаемый размер экрана со стороны хоста (окно, телефон); 0 — нет
        RegHostHeight = 22,
        RegError = 23,          // только чтение: код последней неверной команды (0 — нет)
        RegCommands = 24,       // только чтение: сколько команд выполнено (младшие 32 бита)
        RegDebug = 25,          // только запись: метка отладки драйвера (последние 32 видны в Status)
        RegCount = 26
    };

    enum Caps : uint32_t
    {
        Cap2d = 1,              // FILL, COPY, UPDATE, BLIT_GUEST
        CapCursor = 2,          // аппаратный курсор ARGB
        CapIrq = 4,             // прерывание по FENCE
        CapFence = 8,
        Cap3d = 0x100           // 3D: команда CMD_3D с телом команды SVGA3D (рендер PcSvga3d: GL/GLES/Zink или процессор)
    };

    // команды кольца: первое слово — код (младшие 16 бит) и длина команды в словах вместе с ним (старшие 16)
    enum Cmd : uint32_t
    {
        CmdNop = 0,             // пропуск (для выравнивания)
        CmdFill = 1,            // x, y, w, h, цвет (в формате текущего режима)
        CmdCopy = 2,            // sx, sy, dx, dy, w, h (области могут перекрываться)
        CmdUpdate = 3,          // x, y, w, h — эта часть кадра готова (пока только счётчик)
        CmdFence = 4,           // значение -> регистр FENCE, флаг IrqFence
        CmdCursorDefine = 5,    // w, h, hotX, hotY, затем w*h точек ARGB (до 64x64)
        CmdCursorMove = 6,      // x, y, видим
        CmdSetMode = 7,         // w, h, bpp, смещение кадра
        CmdBlitGuest = 8,       // адрес lo, hi, байт на строку источника, dx, dy, w, h — из памяти гостя в кадр
        Cmd3d = 0x100           // номер команды SVGA3D (1040..1999), затем её тело как в svga3d_cmd.h (VGPU9)
    };

    // «GMR» в командах 3D (SVGAGuestPtr {gmrId, offset}): у своей карты таблиц страниц нет —
    //   FFFFFFFEh — видеопамять (BAR0), смещение от её начала;
    //   D1B0xxxxh — физическая память гостя: адрес = (xxxx << 32) + смещение (буфер должен быть сплошным)
    static const uint32_t GmrVram = 0xFFFFFFFEu;
    static const uint32_t GmrPhys = 0xD1B00000u;

    enum Irq : uint32_t
    {
        IrqFence = 1,
        IrqError = 2,
        IrqHostSize = 4     // окно хоста сменило размер (HOST_WIDTH/HEIGHT) — драйверу пересобрать режимы
    };

    enum Error : uint32_t
    {
        ErrNone = 0,
        ErrBadCommand = 1,      // неизвестный код
        ErrBadLength = 2,       // длина 0 или больше кольца
        ErrBadRect = 3          // прямоугольник вне кадра
    };

    bool enabled = false;
    uint16_t ioBase = DefaultIoBase;

    // желаемый размер экрана от окна хоста (регистры HOST_*)
    uint32_t hostWidth = 0, hostHeight = 0;

    void Reset();

    bool Handles(uint16_t port) const { return enabled && (uint16_t)(port - ioBase) < 16; }

    uint32_t Read(uint16_t port, int bytes);
    void Write(uint16_t port, uint32_t value, int bytes);

    // карта показывает свой кадр
    bool On() const { return enabled && s.enable != 0; }

    void DrawCursor(uint32_t* pixels, int width, int height) const;

    void Snapshot(PcState& st);

    // выполнить кольцо до хвоста (поток машины)
    void ProcessRing();

    // поток машины, между порциями команд: сообщить драйверу о новом размере окна
    void Update();

    uint64_t commands = 0;

    // строка состояния для отладки (state.txt безоконного режима)
    std::string Status() const;

    // исполнитель 3D-команд (тот же, что у VMware SVGA)
    PcSvga3d svga3d{ *this };

    // PcSvga3dHost
    bool Svga3dRead(uint32_t gmr, uint32_t offset, void* out, uint32_t length) override;
    bool Svga3dWrite(uint32_t gmr, uint32_t offset, const void* in, uint32_t length) override;
    bool Svga3dScreen(Screen& out) override;
    std::recursive_mutex& Svga3dScreenLock() override { return screenLock; }

private:

    std::recursive_mutex screenLock;
    std::vector<uint32_t> body3d;
    bool GuestRange(uint32_t gmr, uint32_t offset, uint32_t length, uint64_t& address, bool& vram) const;

    PcMachine& m;

    struct State
    {
        uint32_t index = 0;
        uint32_t enable = 0;
        uint32_t width = 1024, height = 768, bpp = 32;
        uint32_t pitch = 0;
        uint32_t fbOffset = 0;
        uint64_t ringBase = 0;
        uint32_t ringSize = 0;
        uint32_t head = 0, tail = 0;
        uint32_t fence = 0;
        uint32_t irqMask = 0, irqStatus = 0;
        uint32_t cursorX = 0, cursorY = 0, cursorOn = 0;
        uint32_t cursorW = 0, cursorH = 0, cursorHotX = 0, cursorHotY = 0;
        uint32_t error = 0;
    };

    State s;
    std::vector<uint32_t> cursor;
    uint32_t trace[32] = {};
    uint32_t traceFirst[64] = {};
    uint32_t traceCount = 0;
    uint32_t lastHostW = 0, lastHostH = 0;

    uint32_t ReadReg(uint32_t index) const;
    void WriteReg(uint32_t index, uint32_t value);

    uint32_t Pitch() const;
    uint32_t BytesPerPixel() const { return s.bpp == 8 ? 1 : s.bpp == 16 ? 2 : 4; }
    void ApplyMode();

    uint32_t RingWord(uint32_t offset) const;
    bool Execute(uint32_t op, uint32_t at, uint32_t words);
    bool ClipRect(uint32_t x, uint32_t y, uint32_t w, uint32_t h) const;
    void Fill(uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t color);
    void Copy(uint32_t sx, uint32_t sy, uint32_t dx, uint32_t dy, uint32_t w, uint32_t h);
    void BlitGuest(uint64_t src, uint32_t srcPitch, uint32_t dx, uint32_t dy, uint32_t w, uint32_t h);
    void Fail(uint32_t code);
    void Signal(uint32_t flags);
    void UpdateIrq();
};
