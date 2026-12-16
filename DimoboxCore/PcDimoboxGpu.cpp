#include "PcDimoboxGpu.h"
#include "PcFrontend.h"
#include "PcMachine.h"
#include "PcState.h"

#include <algorithm>
#include <cstdio>
#include <cstring>


// Dimobox GPU: регистры, кольцо команд, 2D. Описание — PcDimoboxGpu.h и docs/notes/dimobox-gpu-plan.md

// Условия прямого чтения совпадают с PhysRead32. Окно VGA, BIOS,
// отключённая A20 и высокие страницы остаются на обычном пути.
static bool DgpuRamRange(const PcMachine& m, uint64_t address, uint64_t length)
{
    return m.A20() && address <= m.ramSize && length <= m.ramSize - address &&
        (address >= 0x100000 || address + length <= 0xA0000);
}

void PcDimoboxGpu::Reset()
{
    s = State{};
    cursor.clear();
    commands = 0;
    svga3d.Reset();

    if (enabled)
    {
        m.vga.vbe.enabled = false;
    }
}


std::string PcDimoboxGpu::Status() const
{
    char text[256];
    std::snprintf(text, sizeof(text), "dgpu io %04X enable %u mode %ux%ux%u pitch %u offset %X ring %llX/%X head %X tail %X commands %llu error %u cursor %u,%u on %u",
        ioBase, s.enable, s.width, s.height, s.bpp, Pitch(), s.fbOffset, (unsigned long long)s.ringBase, s.ringSize, s.head, s.tail,
        (unsigned long long)commands, s.error, s.cursorX, s.cursorY, s.cursorOn);
    std::string out = text;
    std::snprintf(text, sizeof(text), "\ndgpu 3d draws %llu clears %llu dmas %llu presents %llu tris %llu",
        (unsigned long long)svga3d.draws, (unsigned long long)svga3d.clears, (unsigned long long)svga3d.dmas,
        (unsigned long long)svga3d.presents, (unsigned long long)svga3d.trisOut);
    out += text;
    std::snprintf(text, sizeof(text), "\ndgpu 3d surfaces %zu (%llu MB) defines %llu destroys %llu contexts %zu",
        svga3d.SurfaceCount(), (unsigned long long)(svga3d.SurfaceBytes() >> 20), (unsigned long long)svga3d.defines,
        (unsigned long long)svga3d.destroys, svga3d.ContextCount());
    out += text;

    if (svga3d.defines)
    {
        out += "\ndgpu 3d top:" + svga3d.DefineTop();
    }

    if (traceCount)
    {
        // метки драйвера: от старых к новым
        out += "\ndgpu trace first:";

        for (uint32_t i = 0; i < traceCount && i < 64; i++)
        {
            std::snprintf(text, sizeof(text), " %X", traceFirst[i]);
            out += text;
        }

        out += "\ndgpu trace " + std::to_string(traceCount) + ":";

        for (uint32_t i = traceCount > 32 ? traceCount - 32 : 0; i < traceCount; i++)
        {
            std::snprintf(text, sizeof(text), " %X", trace[i & 31]);
            out += text;
        }
    }

    return out;
}

uint32_t PcDimoboxGpu::Pitch() const
{
    if (s.pitch)
    {
        return s.pitch;
    }

    return (s.width * BytesPerPixel() + 3) & ~3u;
}


void PcDimoboxGpu::ApplyMode()
{
    PcVga::Vbe& vbe = m.vga.vbe;

    if (!s.enable)
    {
        vbe.enabled = false;
        return;
    }

    // кадр показывает общий путь VESA (RenderPcScreen): одинаково на ПК и Android
    vbe.enabled = true;
    vbe.width = (int)std::clamp<uint32_t>(s.width, 1, (uint32_t)PcMaxFrameWidth);
    vbe.height = (int)std::clamp<uint32_t>(s.height, 1, (uint32_t)PcMaxFrameHeight);
    vbe.bpp = (int)s.bpp;
    vbe.pitch = Pitch();
    vbe.start = s.fbOffset;

    if (s.bpp == 8)
    {
        m.vga.dacMask = 0xFF;
    }
}


uint32_t PcDimoboxGpu::ReadReg(uint32_t index) const
{
    switch (index)
    {
    case RegId: return Magic;
    case RegCaps: return Cap2d | CapCursor | CapIrq | CapFence | Cap3d;
    case RegVramSize: return (uint32_t)m.vram.size();
    case RegMaxWidth: return (uint32_t)PcMaxFrameWidth;
    case RegMaxHeight: return (uint32_t)PcMaxFrameHeight;
    case RegEnable: return s.enable;
    case RegWidth: return s.width;
    case RegHeight: return s.height;
    case RegBpp: return s.bpp;
    case RegPitch: return Pitch();
    case RegFbOffset: return s.fbOffset;
    case RegRingLo: return (uint32_t)s.ringBase;
    case RegRingHi: return (uint32_t)(s.ringBase >> 32);
    case RegRingSize: return s.ringSize;
    case RegRingHead: return s.head;
    case RegRingTail: return s.tail;
    case RegFence: return s.fence;
    case RegIrqMask: return s.irqMask;
    case RegCursorX: return s.cursorX;
    case RegCursorY: return s.cursorY;
    case RegCursorOn: return s.cursorOn;
    // размер окна ПК или экрана телефона сейчас (окно потянули), иначе — из настроек машины
    case RegHostWidth: return m.desiredWidth.load() >= 640 && m.desiredHeight.load() >= 400 ? (uint32_t)m.desiredWidth.load() : hostWidth;
    case RegHostHeight: return m.desiredWidth.load() >= 640 && m.desiredHeight.load() >= 400 ? (uint32_t)m.desiredHeight.load() : hostHeight;
    case RegError: return s.error;
    case RegCommands: return (uint32_t)commands;
    default: return 0;
    }
}


void PcDimoboxGpu::WriteReg(uint32_t index, uint32_t value)
{
    switch (index)
    {
    case RegEnable:
        s.enable = value & 1;
        ApplyMode();
        break;

    case RegWidth:
        s.width = std::clamp<uint32_t>(value, 1, (uint32_t)PcMaxFrameWidth);
        ApplyMode();
        break;

    case RegHeight:
        s.height = std::clamp<uint32_t>(value, 1, (uint32_t)PcMaxFrameHeight);
        ApplyMode();
        break;

    case RegBpp:
        s.bpp = value == 8 || value == 16 ? value : 32;
        ApplyMode();
        break;

    case RegPitch:
        s.pitch = value & ~3u;
        ApplyMode();
        break;

    case RegFbOffset:
        s.fbOffset = value < m.vram.size() ? value & ~3u : 0;
        ApplyMode();
        break;

    case RegRingLo:
        s.ringBase = (s.ringBase & 0xFFFFFFFF00000000ull) | (value & ~0xFFFu);
        break;

    case RegRingHi:
        s.ringBase = (s.ringBase & 0xFFFFFFFFull) | ((uint64_t)value << 32);
        break;

    case RegRingSize:
        // степень двойки 4 КБ..16 МБ, иначе кольцо выключено
        s.ringSize = value >= 4096 && value <= 16u * 1024 * 1024 && (value & (value - 1)) == 0 ? value : 0;
        s.head = 0;
        s.tail = 0;
        break;

    case RegRingTail:
        s.tail = s.ringSize ? value & (s.ringSize - 1) & ~3u : 0;
        ProcessRing();
        break;

    case RegIrqMask:
        s.irqMask = value;
        UpdateIrq();
        break;

    case RegCursorX: s.cursorX = value; break;
    case RegCursorY: s.cursorY = value; break;
    case RegCursorOn: s.cursorOn = value & 1; break;
    case RegDebug:
        if (traceCount < 64) traceFirst[traceCount] = value;
        trace[traceCount++ & 31] = value;
        break;
    default: break;
    }
}


uint32_t PcDimoboxGpu::Read(uint16_t port, int bytes)
{
    (void)bytes;

    switch (port - ioBase)
    {
    case 0: return s.index;
    case 4: return ReadReg(s.index);
    case 8: return s.tail;
    case 12: return s.irqStatus;
    default: return 0;
    }
}


void PcDimoboxGpu::Write(uint16_t port, uint32_t value, int bytes)
{
    (void)bytes;

    switch (port - ioBase)
    {
    case 0: s.index = value; break;
    case 4: WriteReg(s.index, value); break;
    case 8: WriteReg(RegRingTail, value); break;
    case 12: s.irqStatus &= ~value; break;
    default: break;
    }
}


void PcDimoboxGpu::UpdateIrq()
{
    if (s.irqStatus & s.irqMask)
    {
        m.RaiseIrq(11);
    }
}


void PcDimoboxGpu::Update()
{
    uint32_t w = ReadReg(RegHostWidth);
    uint32_t h = ReadReg(RegHostHeight);

    if (w == lastHostW && h == lastHostH)
    {
        return;
    }

    lastHostW = w;
    lastHostH = h;

    // драйвер включил это прерывание — значит, умеет пересобрать список режимов
    if (s.enable && (s.irqMask & IrqHostSize))
    {
        Signal(IrqHostSize);
    }
}


void PcDimoboxGpu::Signal(uint32_t flags)
{
    s.irqStatus |= flags;
    UpdateIrq();
}


void PcDimoboxGpu::Fail(uint32_t code)
{
    s.error = code;
    Signal(IrqError);
}


uint32_t PcDimoboxGpu::RingWord(uint32_t offset) const
{
    uint64_t address = s.ringBase + (offset & (s.ringSize - 1));

    // кольцо в видеопамяти (так делает драйвер Windows: конец BAR0) — читаем прямо из буфера
    if (address >= m.lfb && address - m.lfb <= m.vram.size() && m.vram.size() - (address - m.lfb) >= 4)
    {
        uint32_t v;
        std::memcpy(&v, m.vram.data() + (address - m.lfb), 4);
        return v;
    }

    return m.CurCpu().PhysRead32(address);
}


void PcDimoboxGpu::ProcessRing()
{
    if (!s.ringSize)
    {
        return;
    }

    uint32_t mask = s.ringSize - 1;

    while (s.head != s.tail)
    {
        uint32_t header = RingWord(s.head);
        uint32_t op = header & 0xFFFF;
        uint32_t words = header >> 16;
        uint32_t available = ((s.tail - s.head) & mask) / 4;

        // команда длиннее того, что гость успел записать, — ошибка драйвера: пропускаем всё до хвоста
        if (words == 0 || words > available)
        {
            Fail(ErrBadLength);
            s.head = s.tail;
            break;
        }

        if (!Execute(op, s.head, words))
        {
            Fail(ErrBadCommand);
        }

        commands++;
        s.head = (s.head + words * 4) & mask;
    }
}


bool PcDimoboxGpu::ClipRect(uint32_t x, uint32_t y, uint32_t w, uint32_t h) const
{
    if (w == 0 || h == 0 || (uint64_t)x + w > s.width || (uint64_t)y + h > s.height)
    {
        return false;
    }

    uint64_t end = (uint64_t)s.fbOffset + (uint64_t)(y + h - 1) * Pitch() + (uint64_t)(x + w) * BytesPerPixel();

    return end <= m.vram.size();
}


void PcDimoboxGpu::Fill(uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t color)
{
    uint32_t pitch = Pitch();
    uint8_t* base = m.vram.data() + s.fbOffset;

    for (uint32_t row = 0; row < h; row++)
    {
        uint8_t* p = base + (size_t)(y + row) * pitch;

        switch (s.bpp)
        {
        case 8:
            std::memset(p + x, (int)(color & 0xFF), w);
            break;

        case 16:
        {
            uint16_t c = (uint16_t)color;

            for (uint32_t i = 0; i < w; i++)
            {
                std::memcpy(p + (size_t)(x + i) * 2, &c, 2);
            }
            break;
        }

        default:
        {
            uint32_t* q = reinterpret_cast<uint32_t*>(p) + x;

            std::fill(q, q + w, color);
            break;
        }
        }
    }
}


void PcDimoboxGpu::Copy(uint32_t sx, uint32_t sy, uint32_t dx, uint32_t dy, uint32_t w, uint32_t h)
{
    uint32_t pitch = Pitch();
    uint32_t bpp = BytesPerPixel();
    uint8_t* base = m.vram.data() + s.fbOffset;
    size_t line = (size_t)w * bpp;

    if (!sx && !dx && line == pitch)
    {
        std::memmove(base + (size_t)dy * pitch, base + (size_t)sy * pitch, line * h);
        return;
    }

    // перекрытие сверху вниз: идём снизу, чтобы не затереть ещё не скопированные строки
    if (dy > sy)
    {
        for (uint32_t row = h; row-- > 0;)
        {
            std::memmove(base + (size_t)(dy + row) * pitch + (size_t)dx * bpp, base + (size_t)(sy + row) * pitch + (size_t)sx * bpp, line);
        }
    }
    else
    {
        for (uint32_t row = 0; row < h; row++)
        {
            std::memmove(base + (size_t)(dy + row) * pitch + (size_t)dx * bpp, base + (size_t)(sy + row) * pitch + (size_t)sx * bpp, line);
        }
    }
}


void PcDimoboxGpu::BlitGuest(uint64_t src, uint32_t srcPitch, uint32_t dx, uint32_t dy, uint32_t w, uint32_t h)
{
    uint32_t pitch = Pitch();
    uint32_t bpp = BytesPerPixel();
    uint8_t* base = m.vram.data() + s.fbOffset;
    PcCpu& cpu = m.CurCpu();
    const uint32_t n = w * bpp;
    if (h && DgpuRamRange(m, src, (uint64_t)(h - 1) * srcPitch + n))
    {
        uint8_t* out = base + (size_t)dy * pitch + (size_t)dx * bpp;
        if (srcPitch == n && pitch == n)
            std::memcpy(out, m.ram + src, (size_t)n * h);
        else
            for (uint32_t row = 0; row < h; row++)
                std::memcpy(out + (size_t)row * pitch, m.ram + src + (size_t)row * srcPitch, n);
        return;
    }

    for (uint32_t row = 0; row < h; row++)
    {
        uint8_t* out = base + (size_t)(dy + row) * pitch + (size_t)dx * bpp;
        uint64_t in = src + (uint64_t)row * srcPitch;
        uint32_t i = 0;

        for (; i + 4 <= n; i += 4)
        {
            uint32_t v = cpu.PhysRead32(in + i);
            std::memcpy(out + i, &v, 4);
        }

        for (; i < n; i++)
        {
            out[i] = cpu.PhysRead8(in + i);
        }
    }
}


bool PcDimoboxGpu::Execute(uint32_t op, uint32_t at, uint32_t words)
{
    auto arg = [&](uint32_t i) { return i < words ? RingWord(at + i * 4) : 0u; };

    switch (op)
    {
    case CmdNop:
        return true;

    case CmdFill:
        if (words < 6) return false;
        if (!ClipRect(arg(1), arg(2), arg(3), arg(4))) { Fail(ErrBadRect); return true; }
        Fill(arg(1), arg(2), arg(3), arg(4), arg(5));
        return true;

    case CmdCopy:
        if (words < 7) return false;
        if (!ClipRect(arg(1), arg(2), arg(5), arg(6)) || !ClipRect(arg(3), arg(4), arg(5), arg(6))) { Fail(ErrBadRect); return true; }
        Copy(arg(1), arg(2), arg(3), arg(4), arg(5), arg(6));
        return true;

    case CmdUpdate:
        // кадр читается из видеопамяти при каждом рисовании; позже — грязные прямоугольники для вывода на GPU хоста
        return words >= 5;

    case CmdFence:
        if (words < 2) return false;
        s.fence = arg(1);
        Signal(IrqFence);
        return true;

    case CmdCursorDefine:
    {
        if (words < 5) return false;

        uint32_t w = arg(1), h = arg(2);

        if (w > 64 || h > 64 || words < 5 + w * h)
        {
            return false;
        }

        s.cursorW = w;
        s.cursorH = h;
        s.cursorHotX = std::min(arg(3), w);
        s.cursorHotY = std::min(arg(4), h);
        cursor.resize((size_t)w * h);

        for (uint32_t i = 0; i < w * h; i++)
        {
            cursor[i] = arg(5 + i);
        }
        return true;
    }

    case CmdCursorMove:
        if (words < 4) return false;
        s.cursorX = arg(1);
        s.cursorY = arg(2);
        s.cursorOn = arg(3) & 1;
        return true;

    case CmdSetMode:
        if (words < 5) return false;
        s.width = std::clamp<uint32_t>(arg(1), 1, (uint32_t)PcMaxFrameWidth);
        s.height = std::clamp<uint32_t>(arg(2), 1, (uint32_t)PcMaxFrameHeight);
        s.bpp = arg(3) == 8 || arg(3) == 16 ? arg(3) : 32;
        s.pitch = 0;
        s.fbOffset = arg(4) < m.vram.size() ? arg(4) & ~3u : 0;
        ApplyMode();
        return true;

    case CmdBlitGuest:
        if (words < 8) return false;
        if (!ClipRect(arg(4), arg(5), arg(6), arg(7))) { Fail(ErrBadRect); return true; }
        BlitGuest((uint64_t)arg(1) | ((uint64_t)arg(2) << 32), arg(3), arg(4), arg(5), arg(6), arg(7));
        return true;

    case Cmd3d:
    {
        // тело команды SVGA3D может переходить через конец кольца — собираем в буфер
        if (words < 2) return false;

        uint32_t id = arg(1);

        if (id < 1040 || id >= 2000)
        {
            return false;
        }

        const uint32_t count = words - 2;
        if (body3d.size() < count) body3d.resize(count);

        // Сохраняем отдельную копию: команда DMA может перезаписать кольцо.
        // У драйвера оно целиком в BAR0. Даже при переходе через конец
        // достаточно двух копирований вместо чтения каждого DWORD.
        const uint8_t* ring = nullptr;
        if (s.ringBase >= m.lfb && s.ringBase - m.lfb <= m.vram.size() &&
            s.ringSize <= m.vram.size() - (s.ringBase - m.lfb))
            ring = m.vram.data() + (s.ringBase - m.lfb);
        else if (DgpuRamRange(m, s.ringBase, s.ringSize))
            ring = m.ram + s.ringBase;

        if (ring && count)
        {
            uint32_t offset = (at + 8) & (s.ringSize - 1);
            uint32_t bytes = count * 4;
            uint32_t first = std::min(bytes, s.ringSize - offset);
            std::memcpy(body3d.data(), ring + offset, first);
            if (first < bytes) std::memcpy(body3d.data() + first / 4, ring, bytes - first);
        }
        else
        {
            for (uint32_t i = 0; i < count; ++i) body3d[i] = arg(2 + i);
        }

        svga3d.Command(id, body3d.data(), count * 4);
        return true;
    }

    default:
        return false;
    }
}


void PcDimoboxGpu::DrawCursor(uint32_t* pixels, int width, int height) const
{
    if (!On() || !s.cursorOn || cursor.empty())
    {
        return;
    }

    int left = (int)s.cursorX - (int)s.cursorHotX;
    int top = (int)s.cursorY - (int)s.cursorHotY;

    for (uint32_t y = 0; y < s.cursorH; y++)
    {
        int py = top + (int)y;

        if (py < 0 || py >= height)
        {
            continue;
        }

        for (uint32_t x = 0; x < s.cursorW; x++)
        {
            int px = left + (int)x;

            if (px < 0 || px >= width)
            {
                continue;
            }

            uint32_t c = cursor[(size_t)y * s.cursorW + x];
            uint32_t a = c >> 24;

            if (a == 0)
            {
                continue;
            }

            uint32_t& d = pixels[(size_t)py * width + px];

            if (a == 255)
            {
                d = c;
                continue;
            }

            // смешивание по альфе (точки курсора — с неумноженной альфой)
            uint32_t r = (((c >> 16) & 0xFF) * a + ((d >> 16) & 0xFF) * (255 - a)) / 255;
            uint32_t g = (((c >> 8) & 0xFF) * a + ((d >> 8) & 0xFF) * (255 - a)) / 255;
            uint32_t b = ((c & 0xFF) * a + (d & 0xFF) * (255 - a)) / 255;

            d = 0xFF000000u | (r << 16) | (g << 8) | b;
        }
    }
}


void PcDimoboxGpu::Snapshot(PcState& st)
{
    st.Pod(s);
    st.Vec(cursor);

    if (!st.saving)
    {
        ApplyMode();
    }
}


// ---- 3D: память гостя и кадр для рендера SVGA3D ----

bool PcDimoboxGpu::GuestRange(uint32_t gmr, uint32_t offset, uint32_t length, uint64_t& address, bool& vram) const
{
    if (gmr == GmrVram)
    {
        vram = true;
        address = offset;
        return (uint64_t)offset + length <= m.vram.size();
    }

    if ((gmr & 0xFFFF0000u) == GmrPhys)
    {
        vram = false;
        address = ((uint64_t)(gmr & 0xFFFF) << 32) + offset;

        // физический адрес внутри BAR0 — та же видеопамять
        if (address >= m.lfb && address + length <= (uint64_t)m.lfb + m.vram.size())
        {
            vram = true;
            address -= m.lfb;
        }
        return true;
    }

    return false;
}


bool PcDimoboxGpu::Svga3dRead(uint32_t gmr, uint32_t offset, void* out, uint32_t length)
{
    uint64_t address;
    bool vram;

    if (!GuestRange(gmr, offset, length, address, vram))
    {
        return false;
    }

    if (vram)
    {
        std::memcpy(out, m.vram.data() + address, length);
    }
    else
    {
        m.MemRead(address, out, length);
    }
    return true;
}


bool PcDimoboxGpu::Svga3dWrite(uint32_t gmr, uint32_t offset, const void* in, uint32_t length)
{
    uint64_t address;
    bool vram;

    if (!GuestRange(gmr, offset, length, address, vram))
    {
        return false;
    }

    if (vram)
    {
        std::memcpy(m.vram.data() + address, in, length);
    }
    else
    {
        m.MemWrite(address, in, length);
    }
    return true;
}


bool PcDimoboxGpu::Svga3dScreen(Screen& out)
{
    // PRESENT — прямо в кадр карты (32 бит на точку)
    if (s.bpp != 32 || (uint64_t)s.fbOffset + (uint64_t)Pitch() * s.height > m.vram.size())
    {
        return false;
    }

    out.base = m.vram.data() + s.fbOffset;
    out.pitch = Pitch();
    out.width = s.width;
    out.height = s.height;
    return true;
}
