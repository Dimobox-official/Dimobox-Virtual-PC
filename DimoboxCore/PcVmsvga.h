#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include "PcSvga3d.h"

class PcMachine;
class PcState;


// Видеокарта VMware SVGA II (PCI 15AD:0405): 2D — любые разрешения, FIFO команд, копирование прямоугольников.
// Драйверы: Win9x vmwsmini (VMDisp9x), Linux vmwgfx/xf86-video-vmware, VMware Tools. Основа для SVGA3D.
// Устройство дополняет обычный VGA (текстовые режимы, VESA BIOS): пока гость не включил SVGA (ENABLE),
// работает VGA. BAR0 — порты индекс/значение, BAR1 — кадр (общая видеопамять), BAR2 — FIFO (сразу за кадром
// в том же буфере m.vram: отображается гостю одним куском и в VT-x)
class PcVmsvga : public PcSvga3dHost
{

public:

    explicit PcVmsvga(PcMachine& machine) : m(machine) {}
    ~PcVmsvga() { StopWorker(); }

    static const uint16_t IoBase = 0xC600;
    static const uint32_t FifoSize = 1024 * 1024;

    bool enabled = false;

    // заявлять 3D (SVGA3D): пока только для отладки — DIMOBOX_SVGA3D=1; команды 3D ещё не выполняются
    bool with3d = false;

    // видеопамять кадра (без FIFO), байт
    uint32_t vramSize = 0;

    void Reset();

    bool Handles(uint16_t port) const { return enabled && (uint16_t)(port - IoBase) < 16; }

    // гость включил режим SVGA (кадр в линейной видеопамяти)
    bool SvgaOn() const { return enabled && s.enable; }

    uint32_t Read(uint16_t port, int bytes);
    void Write(uint16_t port, uint32_t value, int bytes);

    // выполнить команды из FIFO (поток машины)
    void ProcessFifo();

    void Snapshot(PcState& st);

private:

    friend class PcSvga3d;

    PcMachine& m;

    uint32_t* Fifo();

    uint32_t ReadReg(uint32_t index);
    void WriteReg(uint32_t index, uint32_t value);

    // GMR (guest memory region): страницы памяти гостя, которые драйвер отдал под буферы 3D
    static const uint32_t MaxGmrs = 64;
    static const uint32_t MaxGmrPages = 65536;
    std::vector<uint64_t> gmr[MaxGmrs];

    // аппаратный курсор (DEFINE_ALPHA_CURSOR, DEFINE_CURSOR; положение — регистры CURSOR_*)
    std::vector<uint32_t> cursorPixels;
    uint32_t cursorW = 0, cursorH = 0, cursorHotX = 0, cursorHotY = 0;

    bool screenOn = false;
    uint32_t screenW = 0, screenH = 0;
    std::vector<uint32_t> screen;

    // GMRFB: источник/приёмник BLIT_GMRFB_*: адрес в GMR, байт на строку, бит на точку
    uint32_t gmrfbId = 0xFFFFFFFEu, gmrfbOffset = 0, gmrfbPitch = 0, gmrfbBpp = 32;
    uint32_t backingId = 0xFFFFFFFEu, backingOffset = 0, backingPitch = 0;

    void DefineScreen(uint32_t id, uint32_t w, uint32_t h);
    void Write3dCaps(uint32_t* f);
    void Interrupt(uint32_t flags);
    std::atomic<uint32_t> irqPending{ 0 };

    // команды 3D — в своём потоке: гость не стоит, пока видеокарта хоста рисует (DIMOBOX_SVGA3D_SYNC=1 — как раньше)
    std::thread worker;
    std::mutex workerLock;

    // докуда поток команд может читать FIFO. ARM: записи гостя (данные, потом NEXT_CMD) другое ядро может увидеть в другом
    // порядке — JIT пишет обычными str. Поток машины публикует NEXT_CMD после барьера: всё, что до него, уже видно
    std::atomic<uint32_t> safeNext{ 0 };

public:
    // буфер экрана: пишет поток команд, читает поток рисования
    mutable std::recursive_mutex screenLock;

private:
    std::condition_variable workerWake;
    bool workerStop = false, workerSignal = false, workerReset = false;
    std::atomic<bool> workerBusy{ false };
    bool WorkerOn();
    void WorkerMain();
    void StopWorker();
    void Drain();
    void WakeWorker();
    void RunFifo();
    void BlitToScreen(int32_t sx, int32_t sy, int32_t left, int32_t top, int32_t right, int32_t bottom);
    void BlitFromScreen(int32_t dx, int32_t dy, int32_t left, int32_t top, int32_t right, int32_t bottom);

    void DefineGmr2(uint32_t id, uint32_t pages);
    void DefineGmrLegacy(uint32_t id, uint32_t descriptorPpn);
    uint32_t gmrId = 0;
    void RemapGmr2(uint32_t id, uint32_t flags, uint32_t offset, uint32_t count, const uint32_t* data, uint32_t words);

public:

    // байты по адресу GMR (id, смещение); false — вне области. id FFFFFFFEh — видеопамять кадра
    bool GmrRead(uint32_t id, uint32_t offset, void* out, uint32_t length);
    bool GmrWrite(uint32_t id, uint32_t offset, const void* in, uint32_t length);

    // PcSvga3dHost: память гостя через GMR, кадр — Screen Object или видеопамять
    bool Svga3dRead(uint32_t gmr, uint32_t offset, void* out, uint32_t length) override { return GmrRead(gmr, offset, out, length); }
    bool Svga3dWrite(uint32_t gmr, uint32_t offset, const void* in, uint32_t length) override { return GmrWrite(gmr, offset, in, length); }
    bool Svga3dScreen(Screen& out) override;
    std::recursive_mutex& Svga3dScreenLock() override { return screenLock; }

    // Screen Object: экран 0 — свой буфер XRGB; показывается вместо кадра в видеопамяти
    bool Displaying() const { return screenOn && screenW > 0 && screenH > 0; }
    bool HasVisibleContent() const;
    void DrawCursor(uint32_t* pixels, int width, int height) const;

    // поток машины: поднять линию, если команды 3D закончили и есть что сообщить гостю (без ожидания такта устройств)
    void ServiceIrq();
    std::string DebugState();
    void Render(uint32_t* pixels, int& width, int& height) const;

    // счётчик 3D-команд
    uint64_t commands3d = 0;
    int traced = 0;
    int fifoLogged = 0;

    // исполнитель 3D-команд
    PcSvga3d svga3d{ *this };
    uint8_t seen3d[960] = {};

private:

    void ApplyMode();
    void RectCopy(uint32_t sx, uint32_t sy, uint32_t dx, uint32_t dy, uint32_t w, uint32_t h);
    uint32_t Pitch() const;

    struct State
    {
        uint32_t index = 0;
        uint32_t id = 0x90000002u;
        uint32_t enable = 0;
        uint32_t width = 1024, height = 768, bpp = 32;
        uint32_t configDone = 0;
        uint32_t guestId = 0;
        uint32_t cursorId = 0, cursorX = 0, cursorY = 0, cursorOn = 0;
        uint32_t irqMask = 0;
        uint32_t pitchLock = 0;
        uint32_t displayId = 0;
        uint32_t scratch[64] = {};
        uint8_t palette[256 * 3] = {};
        uint32_t paletteSeen = 0;
    };

    State s;
};
