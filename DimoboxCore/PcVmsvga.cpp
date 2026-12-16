#include "PcVmsvga.h"
#include "PcHyper.h"
#include "PcMachine.h"
#include "PcState.h"
#include "PcBios.h"
#include "PcFrontend.h"
#include <algorithm>
#include <cstdio>
#include <cstring>


// Номера регистров, возможности и команды — по открытому svga_reg.h (VMware, лицензия MIT)
namespace
{
    enum : uint32_t
    {
        RegId = 0, RegEnable = 1, RegWidth = 2, RegHeight = 3, RegMaxWidth = 4, RegMaxHeight = 5, RegDepth = 6,
        RegBitsPerPixel = 7, RegPseudocolor = 8, RegRedMask = 9, RegGreenMask = 10, RegBlueMask = 11,
        RegBytesPerLine = 12, RegFbStart = 13, RegFbOffset = 14, RegVramSize = 15, RegFbSize = 16,
        RegCapabilities = 17, RegMemStart = 18, RegMemSize = 19, RegConfigDone = 20, RegSync = 21, RegBusy = 22,
        RegGuestId = 23, RegCursorId = 24, RegCursorX = 25, RegCursorY = 26, RegCursorOn = 27,
        RegHostBitsPerPixel = 28, RegScratchSize = 29, RegMemRegs = 30, RegNumDisplays = 31, RegPitchLock = 32,
        RegIrqMask = 33, RegNumGuestDisplays = 34, RegDisplayId = 35, RegDisplayIsPrimary = 36,
        RegDisplayPositionX = 37, RegDisplayPositionY = 38, RegDisplayWidth = 39, RegDisplayHeight = 40,
        RegGmrId = 41, RegGmrDescriptor = 42, RegGmrMaxIds = 43, RegGmrMaxDescriptorLength = 44, RegTraces = 45,
        RegGmrsMaxPages = 46, RegMemorySize = 47,
        PaletteBase = 1024, ScratchBase = PaletteBase + 768,
    };

    enum : uint32_t
    {
        CapRectCopy = 0x2, Cap8BitEmulation = 0x100, CapExtendedFifo = 0x8000, CapPitchLock = 0x20000,
        CapIrqMask = 0x40000, CapGmr2 = 0x400000, CapScreenObject2 = 0x800000, Cap3d = 0x4000, CapGmr = 0x100000,
        CapCursor = 0x20, CapCursorBypass = 0x40, CapCursorBypass2 = 0x80, CapAlphaCursor = 0x200,
    };

    enum : uint32_t
    {
        FifoMin = 0, FifoMax = 1, FifoNextCmd = 2, FifoStop = 3, FifoCapabilities = 4, FifoFlags = 5, FifoFence = 6,
        Fifo3dHwVersion = 7, FifoPitchLock = 8, FifoBusy = 290,
        FifoCapFence = 1u << 0, FifoCapPitchLock = 1u << 2,
    };

    enum : uint32_t
    {
        CmdInvalid = 0, CmdUpdate = 1, CmdRectCopy = 3, CmdDefineCursor = 19, CmdDefineAlphaCursor = 22,
        CmdUpdateVerbose = 25, CmdFrontRopFill = 29, CmdFence = 30, CmdEscape = 33, CmdDefineGmr2 = 41,
        CmdRemapGmr2 = 42, Cmd3dFirst = 1040, Cmd3dLast = 1999,
        CmdDefineScreen = 34, CmdDestroyScreen = 35, CmdDefineGmrFb = 36, CmdBlitGmrFbToScreen = 37,
        CmdBlitScreenToGmrFb = 38, CmdAnnotationFill = 39, CmdAnnotationCopy = 40,
    };
}


bool PcVmsvga::WorkerOn()
{
    if (!with3d)
    {
        return false;
    }

    static const bool sync = []() { char* v = nullptr; size_t len = 0; _dupenv_s(&v, &len, "DIMOBOX_SVGA3D_SYNC"); bool r = v != nullptr; free(v); return r; }();

    if (sync)
    {
        return false;
    }

    if (!worker.joinable())
    {
        workerStop = false;
        worker = std::thread([this]() { WorkerMain(); });
    }

    return true;
}


void PcVmsvga::WorkerMain()
{
    std::unique_lock<std::mutex> lock(workerLock);

    for (;;)
    {
        workerWake.wait(lock, [this]() { return workerSignal || workerStop || workerReset; });

        if (workerStop)
        {
            return;
        }

        bool reset = workerReset;
        workerSignal = false;
        workerReset = false;
        workerBusy = true;
        lock.unlock();

        // GL живёт в этом потоке: и сброс объектов тоже здесь
        if (reset) svga3d.Reset();
        else RunFifo();

        lock.lock();
        workerBusy = false;
        workerWake.notify_all();
    }
}


void PcVmsvga::StopWorker()
{
    if (worker.joinable())
    {
        {
            std::lock_guard<std::mutex> lock(workerLock);
            workerStop = true;
        }

        workerWake.notify_all();
        worker.join();
    }
}


void PcVmsvga::WakeWorker()
{
    if (uint32_t* f = Fifo())
    {
        uint32_t next = f[FifoNextCmd];

        std::atomic_thread_fence(std::memory_order_seq_cst);
        safeNext.store(next, std::memory_order_release);
    }

    {
        std::lock_guard<std::mutex> lock(workerLock);
        workerSignal = true;
    }

    workerWake.notify_all();
}


// дождаться, пока поток команд всё выполнит
void PcVmsvga::Drain()
{
    if (!worker.joinable())
    {
        return;
    }

    WakeWorker();
    std::unique_lock<std::mutex> lock(workerLock);
    workerWake.wait(lock, [this]() { return !workerSignal && !workerReset && !workerBusy; });
}


void PcVmsvga::Reset()
{
    s = State{};
    commands3d = 0;

    if (worker.joinable())
    {
        {
            std::lock_guard<std::mutex> lock(workerLock);
            workerReset = true;
        }

        workerWake.notify_all();
        std::unique_lock<std::mutex> lock(workerLock);
        workerWake.wait(lock, [this]() { return !workerReset && !workerBusy; });
    }
    else
    {
        svga3d.Reset();
    }

    irqPending = 0;
    screenOn = false;
    screenW = screenH = 0;
    {
        std::lock_guard<std::recursive_mutex> screenGuard(screenLock);

        screen.clear();
    }


    for (auto& g : gmr)
    {
        g.clear();
    }

    // VGA-палитра по умолчанию: оттенки серого (драйвер всё равно загрузит свою)
    for (int i = 0; i < 256; i++)
    {
        s.palette[i * 3] = s.palette[i * 3 + 1] = s.palette[i * 3 + 2] = (uint8_t)i;
    }

    if (uint32_t* f = Fifo())
    {
        std::memset(f, 0, FifoSize);
    }
}


uint32_t* PcVmsvga::Fifo()
{
    if (!enabled || m.vram.size() < (size_t)vramSize + FifoSize)
    {
        return nullptr;
    }

    return reinterpret_cast<uint32_t*>(m.vram.data() + vramSize);
}


uint32_t PcVmsvga::Pitch() const
{
    if (s.pitchLock)
    {
        return s.pitchLock;
    }

    return (s.width * ((s.bpp + 7) / 8) + 3) & ~3u;
}


// включённый SVGA показывается тем же путём, что кадр VESA (PcRender: vga.vbe)
void PcVmsvga::ApplyMode()
{
    PcVga::Vbe& vbe = m.vga.vbe;

    if (!s.enable)
    {
        vbe.enabled = false;
        return;
    }

    uint32_t w = std::clamp<uint32_t>(s.width, 1, (uint32_t)PcMaxFrameWidth);
    uint32_t h = std::clamp<uint32_t>(s.height, 1, (uint32_t)PcMaxFrameHeight);

    vbe.enabled = true;
    vbe.width = (int)w;
    vbe.height = (int)h;
    vbe.bpp = (int)s.bpp;
    vbe.pitch = Pitch();
    vbe.start = 0;

    if (s.bpp == 8)
    {
        for (int i = 0; i < 256; i++)
        {
            for (int c = 0; c < 3; c++)
            {
                m.vga.dac[i][c] = (uint8_t)(s.palette[i * 3 + c] >> 2);
            }
        }

        m.vga.dacMask = 0xFF;
    }
}


uint32_t PcVmsvga::ReadReg(uint32_t index)
{
    uint32_t bytes = (s.bpp + 7) / 8;

    switch (index)
    {
    case RegId: return s.id;
    case RegEnable: return s.enable;
    case RegWidth: return s.width;
    case RegHeight: return s.height;
    case RegMaxWidth: return (uint32_t)PcMaxFrameWidth;
    case RegMaxHeight: return (uint32_t)PcMaxFrameHeight;
    case RegDepth: return s.bpp == 32 ? 24 : s.bpp;
    case RegBitsPerPixel: return s.bpp;
    case RegHostBitsPerPixel: return 32;
    case RegPseudocolor: return s.bpp == 8;
    case RegRedMask: return s.bpp == 16 ? 0xF800 : s.bpp == 15 ? 0x7C00 : s.bpp == 8 ? 0 : 0xFF0000;
    case RegGreenMask: return s.bpp == 16 ? 0x07E0 : s.bpp == 15 ? 0x03E0 : s.bpp == 8 ? 0 : 0x00FF00;
    case RegBlueMask: return s.bpp == 16 || s.bpp == 15 ? 0x001F : s.bpp == 8 ? 0 : 0x0000FF;
    case RegBytesPerLine: return Pitch();
    case RegFbStart: return m.lfb;
    case RegFbOffset: return 0;
    case RegVramSize: return vramSize;
    case RegFbSize: return std::min(vramSize, Pitch() * s.height);
    // прерываний не заявляем: драйверы ждут FIFO и FENCE опросом
    case RegCapabilities:
        // GMR2, Screen Object и 3D — только в отладочном режиме 3D: проверенный драйвер Win98 (vmwsmini) видит прежний набор
        return CapRectCopy | Cap8BitEmulation | CapExtendedFifo | CapPitchLock | (with3d ? CapGmr | CapGmr2 | CapScreenObject2 | Cap3d | CapIrqMask | CapCursor | CapCursorBypass | CapCursorBypass2 | CapAlphaCursor : 0);
    case RegMemStart: return m.lfb + vramSize;
    case RegMemSize: return FifoSize;
    case RegConfigDone: return s.configDone;
    case RegSync: return 0;
    case RegBusy:
        // драйвер ждёт, пока FIFO опустеет: выполняем всё сразу
        ProcessFifo();
        Drain();
        return 0;
    case RegGuestId: return s.guestId;
    case RegCursorId: return s.cursorId;
    case RegCursorX: return s.cursorX;
    case RegCursorY: return s.cursorY;
    case RegCursorOn: return s.cursorOn;
    case RegScratchSize: return 64;
    case RegMemRegs: return 291;
    case RegNumDisplays: return 1;
    case RegPitchLock: return s.pitchLock;
    case RegIrqMask: return s.irqMask;
    case RegNumGuestDisplays: return 1;
    case RegDisplayId: return s.displayId;
    case RegDisplayIsPrimary: return 1;
    case RegDisplayPositionX: return 0;
    case RegDisplayPositionY: return 0;
    case RegDisplayWidth: return s.width;
    case RegDisplayHeight: return s.height;
    case RegGmrMaxIds: return MaxGmrs;
    case RegGmrMaxDescriptorLength: return 4096;
    case RegGmrId: return gmrId;
    case RegGmrsMaxPages: return MaxGmrPages;
    case RegMemorySize: return vramSize + FifoSize + MaxGmrPages * 4096u;
    default: break;
    }

    if (index >= PaletteBase && index < PaletteBase + 768)
    {
        return s.palette[index - PaletteBase];
    }

    if (index >= ScratchBase && index < ScratchBase + 64)
    {
        return s.scratch[index - ScratchBase];
    }

    return 0;
}


void PcVmsvga::WriteReg(uint32_t index, uint32_t value)
{
    // журнал (headless: trace.txt): какие регистры и в каком порядке пишет драйвер гостя
    if (pcTrace && traced < 4000)
    {
        traced++;
        std::fprintf(pcTrace, "svga w %u=%08X\n", index, value);
    }

    switch (index)
    {
    case RegId:
        // драйвер предлагает версию протокола, начиная с новой: поддерживаем 0, 1, 2
        if (value >= 0x90000000u && value <= 0x90000002u)
        {
            s.id = value;
        }
        return;

    case RegEnable:
        s.enable = value & 1;

        if (!s.enable)
        {
            screenOn = false;
        }
        ApplyMode();
        return;

    case RegWidth:
        s.width = std::clamp<uint32_t>(value, 1, (uint32_t)PcMaxFrameWidth);
        ApplyMode();
        return;

    case RegHeight:
        s.height = std::clamp<uint32_t>(value, 1, (uint32_t)PcMaxFrameHeight);
        ApplyMode();
        return;

    case RegBitsPerPixel:
        if (value == 8 || value == 15 || value == 16 || value == 24 || value == 32)
        {
            s.bpp = value;
            ApplyMode();
        }
        return;

    case RegConfigDone:
        s.configDone = value;

        if (uint32_t* f = Fifo(); f && value)
        {
            f[FifoCapabilities] = FifoCapFence | FifoCapPitchLock | (with3d ? (1u << 6) : 0u);      // RESERVE: драйвер копирует команды блоком и двигает NEXT_CMD один раз
            f[FifoFlags] = 0;
            f[Fifo3dHwVersion] = 0;

            if (with3d)
            {
                Write3dCaps(f);
            }
        }
        return;

    case RegSync:
        ProcessFifo();
        return;

    case RegGuestId: s.guestId = value; return;
    case RegCursorId: s.cursorId = value; return;
    case RegCursorX: s.cursorX = value; return;
    case RegCursorY: s.cursorY = value; return;
    case RegCursorOn: s.cursorOn = value; return;
    case RegPitchLock: s.pitchLock = value; ApplyMode(); return;
    case RegIrqMask: s.irqMask = value; return;
    case RegDisplayId: s.displayId = value; return;
    case RegGmrId: gmrId = value; return;

    case RegGmrDescriptor:
        DefineGmrLegacy(gmrId, value);
        return;
    default: break;
    }

    if (index >= PaletteBase && index < PaletteBase + 768)
    {
        s.palette[index - PaletteBase] = (uint8_t)value;

        if (s.enable && s.bpp == 8)
        {
            uint32_t i = (index - PaletteBase) / 3, c = (index - PaletteBase) % 3;
            m.vga.dac[i][c] = (uint8_t)(value >> 2);
        }
        return;
    }

    if (index >= ScratchBase && index < ScratchBase + 64)
    {
        s.scratch[index - ScratchBase] = value;
    }
}


uint32_t PcVmsvga::Read(uint16_t port, int bytes)
{
    (void)bytes;

    switch (port - IoBase)
    {
    case 0: return s.index;
    case 1:
    {
        uint32_t v = ReadReg(s.index);

        if (pcTrace && traced < 4000 && s.index != 22)
        {
            traced++;
            std::fprintf(pcTrace, "svga r %u=%08X\n", s.index, v);
        }

        return v;
    }
    case 8: return irqPending.load();      // IRQSTATUS: 1 — FENCE, 2 — продвижение FIFO, 4 — достигнута цель FENCE
    default: return 0;
    }
}


void PcVmsvga::Write(uint16_t port, uint32_t value, int bytes)
{
    (void)bytes;

    switch (port - IoBase)
    {
    case 0: s.index = value; break;
    case 1: WriteReg(s.index, value); break;
    case 8: irqPending &= ~value; break;
    default: break;
    }
}


void PcVmsvga::RectCopy(uint32_t sx, uint32_t sy, uint32_t dx, uint32_t dy, uint32_t w, uint32_t h)
{
    uint32_t bytes = (s.bpp + 7) / 8;
    uint32_t pitch = Pitch();

    if (!w || !h || sx + w > s.width || dx + w > s.width || sy + h > s.height || dy + h > s.height ||
        (size_t)pitch * s.height > vramSize)
    {
        return;
    }

    uint8_t* fb = m.vram.data();
    size_t row = (size_t)w * bytes;

    // перекрытие: при сдвиге вниз — снизу вверх
    if (dy > sy)
    {
        for (uint32_t y = h; y-- > 0;)
        {
            std::memmove(fb + (size_t)(dy + y) * pitch + (size_t)dx * bytes, fb + (size_t)(sy + y) * pitch + (size_t)sx * bytes, row);
        }
    }
    else
    {
        for (uint32_t y = 0; y < h; y++)
        {
            std::memmove(fb + (size_t)(dy + y) * pitch + (size_t)dx * bytes, fb + (size_t)(sy + y) * pitch + (size_t)sx * bytes, row);
        }
    }
}


void PcVmsvga::ProcessFifo()
{
    // линия прерывания по уровню: пока статус не сброшен — выдавать снова (импульс, пришедший в обработчике гостя, терялся:
    // драйвер вечно ждал забор, экран Windows застывал). Только из потока машины
    ServiceIrq();

    if (WorkerOn())
    {
        uint32_t* q = Fifo();

        if (q && s.configDone && q[FifoStop] != q[FifoNextCmd])
        {
            WakeWorker();
        }

        return;
    }

    RunFifo();
}


void PcVmsvga::RunFifo()
{
    uint32_t* f = Fifo();

    if (!f || !s.configDone)
    {
        return;
    }

    uint32_t min = f[FifoMin], max = f[FifoMax];

    // кольцо: байтовые смещения в области FIFO, кратные 4
    if (min < 16 || max > FifoSize || min >= max || (min & 3) || (max & 3))
    {
        return;
    }

    auto ring = [&](uint32_t offset) -> uint32_t { return f[offset / 4]; };

    for (int guard = 0; guard < 1000000; guard++)
    {
        // с потоком команд — только до опубликованного указателя (см. safeNext)
        uint32_t stop = f[FifoStop], next = worker.joinable() ? safeNext.load(std::memory_order_acquire) : f[FifoNextCmd];

        if (stop == next || stop < min || stop >= max || next < min || next >= max)
        {
            break;
        }

        uint32_t available = next > stop ? next - stop : (max - stop) + (next - min);

        // слово команды и n аргументов: если команда ещё не дописана — подождать
        auto arg = [&](uint32_t i) -> uint32_t
        {
            uint32_t o = stop + i * 4;

            if (o >= max)
            {
                o = min + (o - max);
            }

            return ring(o);
        };

        uint32_t cmd = arg(0);

        // журнал всех команд FIFO (отладка 3D; headless trace.txt)
        if (pcTrace && with3d && fifoLogged < 20000)
        {
            fifoLogged++;
            std::fprintf(pcTrace, "fifo %u a1 %08X a2 %08X a3 %08X\n", cmd, arg(1), arg(2), arg(3));
        }
        uint32_t words = 0;

        switch (cmd)
        {
        case CmdUpdate: words = 5; break;
        case CmdUpdateVerbose: words = 6; break;
        case CmdRectCopy: words = 7; break;
        case CmdFrontRopFill: words = 7; break;
        case CmdFence: words = 2; break;
        case CmdDestroyScreen: words = 2; break;
        case CmdDefineGmrFb: words = 5; break;
        case CmdBlitGmrFbToScreen: words = 8; break;
        case CmdBlitScreenToGmrFb: words = 8; break;
        case CmdAnnotationFill: words = 2; break;
        case CmdAnnotationCopy: words = 4; break;

        case CmdDefineScreen:
            if (available < 2 * 4)
            {
                return;
            }

            // первое слово структуры — её размер в байтах
            words = 1 + (arg(1) + 3) / 4;
            break;

        case CmdDefineCursor:
        {
            if (available < 8 * 4)
            {
                return;
            }

            uint32_t w = arg(4), h = arg(5), andDepth = arg(6), xorDepth = arg(7);
            uint32_t andPitch = (w * andDepth + 31) / 32, xorPitch = (w * xorDepth + 31) / 32;
            words = 8 + andPitch * h + xorPitch * h;

            // чёрно-белый или цветной курсор (AND + XOR) -> ARGB: инверсия как чёрный с белым контуром не передаётся
            if (available >= words * 4 && w <= 256 && h <= 256 && (andDepth == 1 || andDepth == 0) && (xorDepth == 1 || xorDepth == 32 || xorDepth == 24))
            {
                cursorW = w;
                cursorH = h;
                cursorHotX = arg(2);
                cursorHotY = arg(3);
                cursorPixels.assign((size_t)w * h, 0);

                for (uint32_t y = 0; y < h; y++)
                {
                    for (uint32_t x = 0; x < w; x++)
                    {
                        uint32_t andWord = andPitch ? arg(8 + y * andPitch + x / 32) : 0;
                        uint32_t byte = (andWord >> (((x / 8) & 3) * 8)) & 0xFF;
                        bool transparent = andDepth == 1 && ((byte >> (7 - (x & 7))) & 1);
                        uint32_t color = 0;

                        if (xorDepth == 1)
                        {
                            uint32_t xw = arg(8 + andPitch * h + y * xorPitch + x / 32);
                            uint32_t xb = (xw >> (((x / 8) & 3) * 8)) & 0xFF;
                            color = ((xb >> (7 - (x & 7))) & 1) ? 0xFFFFFF : 0;
                        }
                        else if (xorDepth == 32)
                        {
                            color = arg(8 + andPitch * h + y * xorPitch + x) & 0xFFFFFF;
                        }

                        cursorPixels[(size_t)y * w + x] = transparent && color == 0 ? 0 : (0xFF000000u | color);
                    }
                }
            }
            break;
        }

        case CmdDefineAlphaCursor:
            if (available < 6 * 4)
            {
                return;
            }

            words = 6 + arg(4) * arg(5);

            if (available >= words * 4 && arg(4) <= 256 && arg(5) <= 256)
            {
                cursorW = arg(4);
                cursorH = arg(5);
                cursorHotX = arg(2);
                cursorHotY = arg(3);
                cursorPixels.resize((size_t)cursorW * cursorH);

                for (uint32_t i = 0; i < cursorW * cursorH; i++)
                {
                    cursorPixels[i] = arg(6 + i);
                }
            }
            break;

        case CmdEscape:
            if (available < 3 * 4)
            {
                return;
            }

            words = 3 + (arg(2) + 3) / 4;
            break;

        case CmdDefineGmr2: words = 3; break;

        case CmdRemapGmr2:
        {
            if (available < 5 * 4)
            {
                return;
            }

            uint32_t flags = arg(2), count = arg(4);
            uint32_t entries = (flags & 4) ? 1 : count;
            // флаги: бит 0 — список страниц в другой GMR, бит 1 — номера по 64 бита, бит 2 — одна страница подряд
            words = 5 + ((flags & 1) ? 2 : entries * ((flags & 2) ? 2 : 1));
            break;
        }

        default:
        {
            // 3D: заголовок (номер, размер в байтах) и тело
            if (cmd >= Cmd3dFirst && cmd <= Cmd3dLast)
            {
                if (available < 2 * 4)
                {
                    return;
                }

                words = 2 + (arg(1) + 3) / 4;
                break;
            }

            // неизвестная команда: FIFO встанет — пропускаем всё накопленное
            static int warned = 0;

            if (warned++ < 16)
            {
                std::fprintf(stderr, "vmsvga: unknown FIFO command %u\n", cmd);
            }

            f[FifoStop] = next;
            return;
        }
        }

        if (words * 4 > available)
        {
            return;
        }

        switch (cmd)
        {
        case CmdRectCopy:
            RectCopy(arg(1), arg(2), arg(3), arg(4), arg(5), arg(6));
            break;

        case CmdFence:
            f[FifoFence] = arg(1);
            Interrupt(1);

            // цель FENCE (FIFO 289): драйвер ждёт именно её
            if ((int32_t)(arg(1) - f[289]) >= 0)
            {
                Interrupt(4);
            }
            break;

        case CmdDefineGmr2:
            DefineGmr2(arg(1), arg(2));
            break;

        case CmdDefineScreen:
            // structSize, id, flags, ширина, высота, root x, y, backing store {gmr, смещение, шаг строки}
            DefineScreen(arg(2), arg(4), arg(5));

            if (arg(2) == 0)
            {
                bool backing = arg(1) >= 40 && arg(8) != 0xFFFFFFFFu;
                backingId = backing ? arg(8) : 0xFFFFFFFEu;
                backingOffset = backing ? arg(9) : 0;
                backingPitch = backing && arg(10) ? arg(10) : arg(4) * 4;
            }
            break;

        case CmdUpdate:
        case CmdUpdateVerbose:
            // Screen Object с подложкой в видеопамяти (драйвер Win9x рисует туда, в том числе указатель мыши):
            // обновлённый прямоугольник переносим на экран
            if (screenOn)
            {
                uint32_t savedId = gmrfbId, savedOff = gmrfbOffset, savedPitch = gmrfbPitch, savedBpp = gmrfbBpp;
                int32_t x = (int32_t)arg(1), y = (int32_t)arg(2);

                gmrfbId = backingId;
                gmrfbOffset = backingOffset;
                gmrfbPitch = backingPitch;
                gmrfbBpp = 32;
                BlitToScreen(x, y, x, y, x + (int32_t)arg(3), y + (int32_t)arg(4));
                gmrfbId = savedId;
                gmrfbOffset = savedOff;
                gmrfbPitch = savedPitch;
                gmrfbBpp = savedBpp;
            }
            break;

        case CmdDestroyScreen:
            if (arg(1) == 0)
            {
                screenOn = false;
            }
            break;

        case CmdDefineGmrFb:
            gmrfbId = arg(1);
            gmrfbOffset = arg(2);
            gmrfbPitch = arg(3);
            gmrfbBpp = arg(4) & 0xFF;
            break;

        case CmdBlitGmrFbToScreen:
            if (arg(7) == 0)
            {
                BlitToScreen((int32_t)arg(1), (int32_t)arg(2), (int32_t)arg(3), (int32_t)arg(4), (int32_t)arg(5), (int32_t)arg(6));
            }
            break;

        case CmdBlitScreenToGmrFb:
            if (arg(7) == 0)
            {
                BlitFromScreen((int32_t)arg(1), (int32_t)arg(2), (int32_t)arg(3), (int32_t)arg(4), (int32_t)arg(5), (int32_t)arg(6));
            }
            break;

        case CmdRemapGmr2:
        {
            uint32_t count = words - 5;
            std::vector<uint32_t> data(count);

            for (uint32_t i = 0; i < count; i++)
            {
                data[i] = arg(5 + i);
            }

            RemapGmr2(arg(1), arg(2), arg(3), arg(4), data.data(), count);
            break;
        }

        default:
            if (cmd >= Cmd3dFirst && cmd <= Cmd3dLast)
            {
                commands3d++;

                if (with3d)
                {
                    std::vector<uint32_t> body(words - 2);

                    for (uint32_t i = 0; i < words - 2; i++)
                    {
                        body[i] = arg(2 + i);
                    }

                    svga3d.Command(cmd, body.data(), (uint32_t)body.size() * 4);
                }

                if (pcTrace && cmd - Cmd3dFirst < 960 && seen3d[cmd - Cmd3dFirst]++ < 3)
                {
                    std::fprintf(pcTrace, "svga3d cmd %u size %u\n", cmd, arg(1));
                }
            }

            // UPDATE: кадр и так перерисовывается целиком; курсор рисует сам гость (возможность CURSOR не заявлена)
            break;
        }

        uint32_t newStop = stop + words * 4;

        if (newStop >= max)
        {
            newStop = min + (newStop - max);
        }

        f[FifoStop] = newStop;
    }

    // FIFO пуст: драйвер снова разбудит нас записью в SYNC (флаг он ставит сам). Без сброса следующая команда ждала бы такта машины
    if (min > FifoBusy * 4)
    {
        f[FifoBusy] = 0;
    }
}


// SVGA3D (VGPU9, как VMware Workstation 8): версия в FIFO и записи возможностей (SVGA3dCapsRecord, тип DEVCAPS)
// в словах FIFO 32..287. Номера — по svga3d_devcaps.h
void PcVmsvga::Write3dCaps(uint32_t* f)
{
    const uint32_t tex = 0x1 | 0x2 | 0x4 | 0x8 | 0x10 | 0x8000;     // текстура, объём, куб, цель рисования, sRGB
    const uint32_t depth = 0x40;                                   // буфер глубины/трафарета
    auto fl = [](float v) { uint32_t u; std::memcpy(&u, &v, 4); return u; };

    const uint32_t caps[][2] =
    {
        { 0, 1 },                 // 3D
        { 1, 8 },                 // MAX_LIGHTS
        { 2, 8 },                 // MAX_TEXTURES
        { 3, 6 },                 // MAX_CLIP_PLANES
        { 4, 9 },                 // VERTEX_SHADER_VERSION (4.0 — не ниже 3.0 при любой нумерации)
        { 5, 1 },                 // VERTEX_SHADER
        { 6, 15 },                // FRAGMENT_SHADER_VERSION
        { 7, 1 },                 // FRAGMENT_SHADER
        { 8, 4 },                 // MAX_RENDER_TARGETS
        { 9, 1 }, { 10, 1 },      // S23E8 / S10E5 текстуры
        { 11, 4 },                // MAX_FIXED_VERTEXBLEND
        { 12, 1 }, { 13, 1 }, { 14, 1 },
        { 15, 1 },                // QUERY_TYPES: occlusion
        { 16, 1 },                // TEXTURE_GRADIENT_SAMPLING
        { 17, fl(64.0f) },        // MAX_POINT_SIZE
        { 18, 16 },               // MAX_SHADER_TEXTURES
        { 19, 4096 }, { 20, 4096 }, { 21, 1024 }, { 22, 8192 }, { 23, 8192 },
        { 24, 16 },               // MAX_TEXTURE_ANISOTROPY
        { 25, 0xFFFFFF }, { 26, 0xFFFFFF },
        { 27, 65535 }, { 28, 65535 }, { 29, 32 }, { 30, 32 },
        { 31, 0xFFFFFFFF },       // TEXTURE_OPS
        { 32, tex }, { 33, tex }, { 34, tex }, { 35, tex }, { 36, tex }, { 37, tex }, { 38, tex },
        { 39, tex }, { 40, tex }, { 41, tex }, { 42, tex },
        { 43, depth }, { 44, depth }, { 45, depth },
        { 46, 0x1 }, { 47, 0x1 }, { 48, 0x1 }, { 49, 0x1 }, { 50, 0x1 },
        { 56, tex }, { 57, tex }, { 58, tex }, { 59, tex }, { 60, tex }, { 61, tex },
        { 63, 4 },                // MAX_VERTEX_SHADER_TEXTURES
        { 64, 4 },                // MAX_SIMULTANEOUS_RENDER_TARGETS
        { 65, tex }, { 66, tex }, { 67, tex },
        { 74, 1 },                // AUTOGENMIPMAPS
        { 77, 256 }, { 78, 32768 },   // MAX_CONTEXT_IDS, MAX_SURFACE_IDS
        { 79, depth }, { 80, depth }, { 81, depth },
    };

    const uint32_t count = sizeof(caps) / sizeof(caps[0]);
    uint32_t* rec = f + 32;

    rec[0] = 2 + count * 2;       // длина записи в словах вместе с заголовком
    rec[1] = 0x100;               // SVGA3DCAPS_RECORD_DEVCAPS

    for (uint32_t i = 0; i < count; i++)
    {
        rec[2 + i * 2] = caps[i][0];
        rec[3 + i * 2] = caps[i][1];
    }

    rec[2 + count * 2] = 0;       // конец списка
    f[Fifo3dHwVersion] = 0x00020001u;     // SVGA3D_HWVERSION_WS8_B1
}


// прерывание (только в режиме 3D: линия 11, INTA слота 2 — см. _PRT в PcAcpi)
void PcVmsvga::ServiceIrq()
{
    if (with3d && (irqPending.load(std::memory_order_relaxed) & s.irqMask))
    {
        m.RaiseIrq(11);
    }
}


std::string PcVmsvga::DebugState()
{
    uint32_t* f = Fifo();
    char t[320];

    if (!f)
    {
        return "no fifo";
    }

    uint32_t stop = f[FifoStop], next = f[FifoNextCmd];

    std::snprintf(t, sizeof(t), "stop %X next %X fence %u irq %X busy %u cmds3d %llu draws %llu presents %llu ms cmd %llu draw %llu sync %llu dma %llu syncs %llu progs %llu dmas %llu",
        stop, next, f[FifoFence], irqPending.load(), f[FifoBusy], (unsigned long long)commands3d,
        (unsigned long long)svga3d.draws, (unsigned long long)svga3d.presents, (unsigned long long)(svga3d.nsCommand / 1000000), (unsigned long long)(svga3d.nsDraw / 1000000),
        (unsigned long long)(svga3d.nsSync / 1000000), (unsigned long long)(svga3d.nsDma / 1000000), (unsigned long long)svga3d.syncs, (unsigned long long)svga3d.compiled, (unsigned long long)svga3d.dmas);
    return t;
}


void PcVmsvga::Interrupt(uint32_t flags)
{
    // линию поднимает поток машины (ProcessFifo), тут может быть поток команд
    irqPending.fetch_or(flags);

    if (!worker.joinable() && with3d && (irqPending.load() & s.irqMask))
    {
        m.RaiseIrq(11);
    }
    else if (worker.joinable() && m.hv && (irqPending.load() & s.irqMask))
    {
        // гость мог крутиться в ожидании забора без единого выхода: иначе он узнал бы о заборе через ~1 мс
        m.hv->Kick();
    }
}


void PcVmsvga::DefineScreen(uint32_t id, uint32_t w, uint32_t h)
{
    if (id != 0 || w == 0 || h == 0 || w > (uint32_t)PcMaxFrameWidth || h > (uint32_t)PcMaxFrameHeight)
    {
        return;
    }

    if (w != screenW || h != screenH)
    {
        std::lock_guard<std::recursive_mutex> screenGuard(screenLock);

        screen.assign((size_t)w * h, 0xFF000000u);
    }

    screenW = w;
    screenH = h;
    screenOn = true;
}


// прямоугольник экрана [left,right)x[top,bottom) <- GMRFB с точки (sx, sy); только 32 бита на точку
void PcVmsvga::BlitToScreen(int32_t sx, int32_t sy, int32_t left, int32_t top, int32_t right, int32_t bottom)
{
    std::lock_guard<std::recursive_mutex> screenGuard(screenLock);

    if (!screenOn || gmrfbBpp != 32)
    {
        return;
    }

    int32_t x0 = std::max(left, 0), y0 = std::max(top, 0);
    int32_t x1 = std::min(right, (int32_t)screenW), y1 = std::min(bottom, (int32_t)screenH);

    if (x0 >= x1 || y0 >= y1)
    {
        return;
    }

    for (int32_t y = y0; y < y1; y++)
    {
        int64_t srcX = (int64_t)sx + (x0 - left), srcY = (int64_t)sy + (y - top);

        if (srcX < 0 || srcY < 0)
        {
            continue;
        }

        uint32_t* row = screen.data() + (size_t)y * screenW + x0;
        uint64_t at = (uint64_t)gmrfbOffset + (uint64_t)srcY * gmrfbPitch + (uint64_t)srcX * 4;

        if (at + (uint64_t)(x1 - x0) * 4 > 0xFFFFFFFFull || !GmrRead(gmrfbId, (uint32_t)at, row, (uint32_t)(x1 - x0) * 4))
        {
            continue;
        }

        for (int32_t x = 0; x < x1 - x0; x++)
        {
            row[x] |= 0xFF000000u;
        }
    }
}


void PcVmsvga::BlitFromScreen(int32_t dx, int32_t dy, int32_t left, int32_t top, int32_t right, int32_t bottom)
{
    std::lock_guard<std::recursive_mutex> screenGuard(screenLock);

    if (!screenOn || gmrfbBpp != 32)
    {
        return;
    }

    int32_t x0 = std::max(left, 0), y0 = std::max(top, 0);
    int32_t x1 = std::min(right, (int32_t)screenW), y1 = std::min(bottom, (int32_t)screenH);

    for (int32_t y = y0; y < y1 && x0 < x1; y++)
    {
        int64_t dstX = (int64_t)dx + (x0 - left), dstY = (int64_t)dy + (y - top);

        if (dstX < 0 || dstY < 0)
        {
            continue;
        }

        uint64_t at = (uint64_t)gmrfbOffset + (uint64_t)dstY * gmrfbPitch + (uint64_t)dstX * 4;

        if (at + (uint64_t)(x1 - x0) * 4 <= 0xFFFFFFFFull)
        {
            GmrWrite(gmrfbId, (uint32_t)at, screen.data() + (size_t)y * screenW + x0, (uint32_t)(x1 - x0) * 4);
        }
    }
}


// аппаратный курсор поверх кадра (ARGB, цвет уже умножен на альфу)
void PcVmsvga::DrawCursor(uint32_t* pixels, int width, int height) const
{
    if (!enabled || !s.enable || !s.cursorOn || s.cursorOn == 2 || cursorPixels.empty())
    {
        return;
    }

    const int x0 = (int)s.cursorX - (int)cursorHotX, y0 = (int)s.cursorY - (int)cursorHotY;

    for (uint32_t y = 0; y < cursorH; y++)
    {
        int py = y0 + (int)y;

        if (py < 0 || py >= height)
        {
            continue;
        }

        for (uint32_t x = 0; x < cursorW; x++)
        {
            int px = x0 + (int)x;

            if (px < 0 || px >= width)
            {
                continue;
            }

            const uint32_t c = cursorPixels[(size_t)y * cursorW + x];
            const uint32_t a = c >> 24;

            if (!a)
            {
                continue;
            }

            uint32_t& d = pixels[(size_t)py * width + px];

            if (a == 255)
            {
                d = c | 0xFF000000u;
                continue;
            }

            const uint32_t ia = 255 - a;
            const uint32_t r = ((c >> 16) & 255) + (((d >> 16) & 255) * ia) / 255;
            const uint32_t g = ((c >> 8) & 255) + (((d >> 8) & 255) * ia) / 255;
            const uint32_t b = (c & 255) + ((d & 255) * ia) / 255;
            d = 0xFF000000u | (std::min(r, 255u) << 16) | (std::min(g, 255u) << 8) | std::min(b, 255u);
        }
    }
}


void PcVmsvga::Render(uint32_t* pixels, int& width, int& height) const
{
    std::lock_guard<std::recursive_mutex> screenGuard(screenLock);

    width = (int)screenW;
    height = (int)screenH;

    if (screen.size() >= (size_t)screenW * screenH)
    {
        std::memcpy(pixels, screen.data(), (size_t)screenW * screenH * 4);
    }
}


bool PcVmsvga::HasVisibleContent() const
{
    std::lock_guard<std::recursive_mutex> screenGuard(screenLock);

    if (!Displaying() || screen.size() < (size_t)screenW * screenH)
    {
        return false;
    }

    // Текстовый VGA-режим может быть активен поверх пустого Screen Object (DOS fullscreen в Win98).
    // Редкая сетка проб не копирует весь буфер на каждом кадре.
    uint32_t stepX = std::max<uint32_t>(screenW / 16, 1);
    uint32_t stepY = std::max<uint32_t>(screenH / 16, 1);
    uint32_t visible = 0;

    for (uint32_t y = 0; y < screenH; y += stepY)
    {
        for (uint32_t x = 0; x < screenW; x += stepX)
        {
            if (screen[(size_t)y * screenW + x] & 0x00FFFFFF)
            {
                visible++;
            }
        }
    }

    return visible >= 64;
}


// старый способ (SVGA_CAP_GMR, драйверы Win9x): страница-описатель — пары {номер страницы, число страниц},
// {0, 0} — конец, {страница, 0} — продолжение на другой странице; описатель 0 — удалить GMR
void PcVmsvga::DefineGmrLegacy(uint32_t id, uint32_t descriptorPpn)
{
    if (id >= MaxGmrs)
    {
        return;
    }

    gmr[id].clear();

    uint64_t page = descriptorPpn;

    for (int guard = 0; page && guard < 4096; guard++)
    {
        uint64_t next = 0;

        for (uint32_t i = 0; i < 512; i++)
        {
            uint64_t at = (page << 12) + i * 8;
            uint32_t ppn = m.CurCpu().PhysRead32(at), count = m.CurCpu().PhysRead32(at + 4);

            if (ppn == 0 && count == 0)
            {
                return;
            }

            if (count == 0)
            {
                next = ppn;
                break;
            }

            for (uint32_t k = 0; k < count && gmr[id].size() < MaxGmrPages; k++)
            {
                gmr[id].push_back((uint64_t)ppn + k);
            }
        }

        page = next;
    }
}


void PcVmsvga::DefineGmr2(uint32_t id, uint32_t pages)
{
    if (id < MaxGmrs && pages <= MaxGmrPages)
    {
        gmr[id].assign(pages, 0);
    }
}


// страницы GMR: номера физических страниц (32 или 64 бита), одна страница подряд, или список в другой GMR
void PcVmsvga::RemapGmr2(uint32_t id, uint32_t flags, uint32_t offset, uint32_t count, const uint32_t* data, uint32_t words)
{
    if (id >= MaxGmrs || (uint64_t)offset + count > gmr[id].size())
    {
        return;
    }

    bool wide = (flags & 2) != 0, single = (flags & 4) != 0;
    uint32_t entry = wide ? 8 : 4;
    std::vector<uint8_t> list;

    if (flags & 1)
    {
        if (words < 2)
        {
            return;
        }

        list.resize((size_t)(single ? 1 : count) * entry);

        if (!GmrRead(data[0], data[1], list.data(), (uint32_t)list.size()))
        {
            return;
        }
    }
    else
    {
        list.resize((size_t)words * 4);
        std::memcpy(list.data(), data, list.size());
    }

    for (uint32_t i = 0; i < count; i++)
    {
        size_t at = (size_t)(single ? 0 : i) * entry;

        if (at + entry > list.size())
        {
            return;
        }

        uint64_t ppn = 0;
        std::memcpy(&ppn, list.data() + at, entry);
        gmr[id][offset + i] = ppn + (single ? i : 0);
    }
}


bool PcVmsvga::Svga3dScreen(Screen& out)
{
    // без Screen Object (драйвер VMware для Windows: кадровый буфер + UPDATE) — прямо в видеопамять
    if (screenOn)
    {
        if (screen.size() < (size_t)screenW * screenH)
        {
            return false;
        }

        out.base = reinterpret_cast<uint8_t*>(screen.data());
        out.pitch = (size_t)screenW * 4;
        out.width = screenW;
        out.height = screenH;
        return true;
    }

    if (s.bpp != 32 || (size_t)Pitch() * s.height > m.vram.size())
    {
        return false;
    }

    out.base = m.vram.data();
    out.pitch = Pitch();
    out.width = s.width;
    out.height = s.height;
    return true;
}


bool PcVmsvga::GmrRead(uint32_t id, uint32_t offset, void* out, uint32_t length)
{
    uint8_t* dst = static_cast<uint8_t*>(out);

    if (id == 0xFFFFFFFEu)
    {
        if ((uint64_t)offset + length > vramSize)
        {
            return false;
        }

        std::memcpy(dst, m.vram.data() + offset, length);
        return true;
    }

    if (id >= MaxGmrs)
    {
        return false;
    }

    while (length)
    {
        uint32_t page = offset >> 12, in = offset & 0xFFF, n = std::min(length, 4096 - in);

        if (page >= gmr[id].size())
        {
            return false;
        }

        uint64_t phys = (gmr[id][page] << 12) + in;

        for (uint32_t i = 0; i < n; i++)
        {
            dst[i] = m.CurCpu().PhysRead8(phys + i);
        }

        dst += n;
        offset += n;
        length -= n;
    }

    return true;
}


bool PcVmsvga::GmrWrite(uint32_t id, uint32_t offset, const void* in, uint32_t length)
{
    const uint8_t* src = static_cast<const uint8_t*>(in);

    if (id == 0xFFFFFFFEu)
    {
        if ((uint64_t)offset + length > vramSize)
        {
            return false;
        }

        std::memcpy(m.vram.data() + offset, src, length);
        return true;
    }

    if (id >= MaxGmrs)
    {
        return false;
    }

    while (length)
    {
        uint32_t page = offset >> 12, at = offset & 0xFFF, n = std::min(length, 4096 - at);

        if (page >= gmr[id].size())
        {
            return false;
        }

        uint64_t phys = (gmr[id][page] << 12) + at;

        for (uint32_t i = 0; i < n; i++)
        {
            m.CurCpu().PhysWrite8(phys + i, src[i]);
        }

        src += n;
        offset += n;
        length -= n;
    }

    return true;
}


void PcVmsvga::Snapshot(PcState& st)
{
    Drain();
    st.Pod(s);

    for (auto& g : gmr)
    {
        st.Vec(g);
    }

    st.Pod(screenOn);
    st.Pod(screenW);
    st.Pod(screenH);
    st.Vec(screen);
    st.Pod(gmrfbId);
    st.Pod(gmrfbOffset);
    st.Pod(gmrfbPitch);
    st.Pod(gmrfbBpp);

    if (!st.saving)
    {
        ApplyMode();
    }
}
