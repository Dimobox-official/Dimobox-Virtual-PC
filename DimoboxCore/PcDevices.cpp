#include "PcDevices.h"
#include "PcMachine.h"
#include "PcDisk.h"

#include <chrono>
#include <cmath>
#include <cstring>
#include <ctime>


namespace
{

    uint64_t HostMicros()
    {
        using namespace std::chrono;

        // часы гостя (с «прыжком времени» при простое на загрузке)
        static const uint64_t origin = PcCpu::HostNs();

        return (PcCpu::HostNs() - origin) / 1000;
    }

}



// ============================================================
// 8259A
// ============================================================

void PcPic::Reset()
{
    c[0] = Chip();
    c[1] = Chip();

    c[0].base = 0x08;
    c[1].base = 0x70;

    pending = false;
}


int PcPic::Highest(const Chip& chip) const
{
    uint8_t requests = chip.irr & ~chip.imr;

    for (int i = 1; i <= 8; i++)
    {
        int irq = (chip.lowest + i) & 7;
        uint8_t bit = (uint8_t)(1 << irq);

        if ((chip.isr & bit) && !chip.specialMask)
        {
            return -1;
        }

        if (requests & bit)
        {
            return irq;
        }
    }

    return -1;
}


void PcPic::Update()
{
    // выход ведомого подключён к IRQ2 ведущего
    if (Highest(c[1]) >= 0)
    {
        c[0].irr |= 0x04;
    }
    else
    {
        c[0].irr &= ~0x04;
    }

    pending = Highest(c[0]) >= 0;
}


void PcPic::RaiseIrq(int irq)
{
    c[irq >> 3].irr |= (uint8_t)(1 << (irq & 7));

    Update();
}


int PcPic::Acknowledge()
{
    Update();

    int irq = Highest(c[0]);

    if (irq < 0)
    {
        return c[0].base + 7;
    }

    if (irq == 2 && !c[0].single)
    {
        c[0].irr &= ~0x04;

        if (!c[0].autoEoi)
        {
            c[0].isr |= 0x04;
        }

        int slave = Highest(c[1]);

        if (slave < 0)
        {
            Update();
            return c[1].base + 7;
        }

        c[1].irr &= (uint8_t)~(1 << slave);

        if (!c[1].autoEoi)
        {
            c[1].isr |= (uint8_t)(1 << slave);
        }

        Update();

        return c[1].base + slave;
    }

    c[0].irr &= (uint8_t)~(1 << irq);

    if (!c[0].autoEoi)
    {
        c[0].isr |= (uint8_t)(1 << irq);
    }

    Update();

    return c[0].base + irq;
}


void PcPic::Eoi(Chip& chip, uint8_t value)
{
    int command = value >> 5;

    switch (command)
    {
    case 1:     // неспецифический EOI
    case 5:     // неспецифический EOI с вращением
    {
        for (int i = 1; i <= 8; i++)
        {
            int irq = (chip.lowest + i) & 7;

            if (chip.isr & (1 << irq))
            {
                chip.isr &= (uint8_t)~(1 << irq);

                if (command == 5)
                {
                    chip.lowest = (uint8_t)irq;
                }

                break;
            }
        }

        break;
    }

    case 3:     // специфический EOI
        chip.isr &= (uint8_t)~(1 << (value & 7));
        break;

    case 7:     // специфический EOI с вращением
        chip.isr &= (uint8_t)~(1 << (value & 7));
        chip.lowest = value & 7;
        break;

    case 6:     // установить приоритет
        chip.lowest = value & 7;
        break;

    default:
        break;
    }
}


uint8_t PcPic::Read(uint16_t port)
{
    Chip& chip = c[(port & 0x80) ? 1 : 0];

    if (port & 1)
    {
        return chip.imr;
    }

    return chip.readIsr ? chip.isr : chip.irr;
}


void PcPic::Write(uint16_t port, uint8_t value)
{
    Chip& chip = c[(port & 0x80) ? 1 : 0];

    if (!(port & 1))
    {
        if (value & 0x10)
        {
            // ICW1: начало инициализации
            chip.icw4 = (value & 1) != 0;
            chip.single = (value & 2) != 0;
            chip.imr = 0;
            chip.isr = 0;
            chip.irr = 0;
            chip.lowest = 7;
            chip.readIsr = false;
            chip.specialMask = false;
            chip.autoEoi = false;
            chip.step = 2;
        }
        else if (value & 0x08)
        {
            // OCW3
            if (value & 0x02)
            {
                chip.readIsr = (value & 1) != 0;
            }

            if (value & 0x40)
            {
                chip.specialMask = (value & 0x20) != 0;
            }
        }
        else
        {
            Eoi(chip, value);
        }

        Update();
        return;
    }

    switch (chip.step)
    {
    case 2:
        chip.base = value & 0xF8;
        chip.step = chip.single ? (chip.icw4 ? 4 : 0) : 3;
        break;

    case 3:
        chip.step = chip.icw4 ? 4 : 0;
        break;

    case 4:
        chip.autoEoi = (value & 2) != 0;
        chip.step = 0;
        break;

    default:
        chip.imr = value;
        break;
    }

    Update();
}



// ============================================================
// 8254
// ============================================================

uint64_t PcPit::Now() const
{
    return (uint64_t)((double)HostMicros() * (Frequency / 1000000.0));
}


void PcPit::Reset()
{
    uint64_t now = Now();

    for (Channel& c : ch)
    {
        c = Channel();
        c.start = now;
    }

    // BIOS программирует канал 0: режим 3, делитель 65536 (18.2 Гц)
    ch[0].loaded = true;
    ch[1].loaded = true;
    ch[1].mode = 2;
    ch[1].reload = 18;

    gate2 = false;
}


uint16_t PcPit::Counter(int index, uint64_t now) const
{
    const Channel& c = ch[index];

    if (!c.loaded || (index == 2 && !gate2))
    {
        return (uint16_t)c.reload;
    }

    uint64_t elapsed = now - c.start;
    uint64_t period = c.reload;

    switch (c.mode)
    {
    case 2:
        return (uint16_t)(period - (elapsed % period));

    case 3:
    {
        uint64_t phase = (elapsed * 2) % period;

        return (uint16_t)((period - phase) & 0xFFFE);
    }

    default:
        if (elapsed < period)
        {
            return (uint16_t)(period - elapsed);
        }

        return (uint16_t)(0x10000 - ((elapsed - period) % 0x10000));
    }
}


bool PcPit::Output(int index, uint64_t now) const
{
    const Channel& c = ch[index];

    if (!c.loaded)
    {
        return c.mode != 0;
    }

    if (index == 2 && !gate2)
    {
        return c.mode != 0;
    }

    uint64_t elapsed = now - c.start;
    uint64_t period = c.reload;

    switch (c.mode)
    {
    case 2:
        return (elapsed % period) != period - 1;

    case 3:
        return (elapsed % period) < period / 2;

    default:
        return elapsed >= period;
    }
}


bool PcPit::Update()
{
    Channel& c = ch[0];

    if (!c.loaded)
    {
        return false;
    }

    uint64_t elapsed = Now() - c.start;

    if (c.mode == 2 || c.mode == 3)
    {
        uint64_t n = elapsed / c.reload;

        if (n > c.fired)
        {
            c.fired = n;
            return true;
        }

        return false;
    }

    if (c.fired == 0 && elapsed >= c.reload)
    {
        c.fired = 1;
        return true;
    }

    return false;
}


void PcPit::SetGate2(bool on)
{
    if (on && !gate2)
    {
        ch[2].start = Now();
        ch[2].fired = 0;
    }

    gate2 = on;
}


bool PcPit::Out2()
{
    return Output(2, Now());
}


uint8_t PcPit::Read(uint16_t port)
{
    int index = port & 3;

    if (index == 3)
    {
        return 0xFF;
    }

    Channel& c = ch[index];

    if (c.statusLatched)
    {
        c.statusLatched = false;
        return c.status;
    }

    uint16_t value;

    if (c.latched)
    {
        value = c.latch;
    }
    else
    {
        value = Counter(index, Now());
    }

    uint8_t result;

    switch (c.access)
    {
    case 1:
        result = (uint8_t)value;
        c.latched = false;
        break;

    case 2:
        result = (uint8_t)(value >> 8);
        c.latched = false;
        break;

    default:
        if (!c.readHigh)
        {
            result = (uint8_t)value;
            c.readHigh = true;
        }
        else
        {
            result = (uint8_t)(value >> 8);
            c.readHigh = false;
            c.latched = false;
        }
        break;
    }

    return result;
}


void PcPit::Write(uint16_t port, uint8_t value)
{
    int index = port & 3;
    uint64_t now = Now();

    if (index == 3)
    {
        int sc = value >> 6;

        if (sc == 3)
        {
            // read-back
            for (int i = 0; i < 3; i++)
            {
                if (!(value & (2 << i)))
                {
                    continue;
                }

                Channel& c = ch[i];

                if (!(value & 0x20) && !c.latched)
                {
                    c.latched = true;
                    c.latch = Counter(i, now);
                    c.readHigh = false;
                }

                if (!(value & 0x10) && !c.statusLatched)
                {
                    c.statusLatched = true;
                    c.status = (uint8_t)((Output(i, now) ? 0x80 : 0) | (c.access << 4) | (c.mode << 1));
                }
            }

            return;
        }

        Channel& c = ch[sc];

        int rw = (value >> 4) & 3;

        if (rw == 0)
        {
            if (!c.latched)
            {
                c.latched = true;
                c.latch = Counter(sc, now);
                c.readHigh = false;
            }

            return;
        }

        c.access = (uint8_t)rw;
        c.mode = (value >> 1) & 7;

        if (c.mode >= 6)
        {
            c.mode -= 4;
        }

        c.writeHigh = false;
        c.readHigh = false;
        c.latched = false;

        // в режиме 0 счётчик ждёт загрузки делителя
        if (c.mode == 0)
        {
            c.loaded = false;
        }

        return;
    }

    Channel& c = ch[index];

    uint32_t reload;

    switch (c.access)
    {
    case 1:
        reload = value;
        break;

    case 2:
        reload = (uint32_t)value << 8;
        break;

    default:
        if (!c.writeHigh)
        {
            c.lowByte = value;
            c.writeHigh = true;
            return;
        }

        reload = c.lowByte | ((uint32_t)value << 8);
        c.writeHigh = false;
        break;
    }

    c.reload = reload == 0 ? 65536 : reload;
    c.start = now;
    c.fired = 0;
    c.loaded = true;
}



// ============================================================
// 8042 и мышь PS/2
// ============================================================

void PcKbc::Reset()
{
    {
        std::lock_guard<std::mutex> lock(hostMutex);

        hostKeys.clear();
        mouseQueue.clear();
        mouseReporting = false;
        mouseId = 0;
        mouseRate = 100;
        mouseResolution = 2;
        mouseArgument = 0;
    }

    replies.clear();

    outByte = 0;
    outFull = false;
    outAux = false;
    commandByte = 0x45;
    pendingCommand = 0;
    keyboardCommand = 0;
    scanning = true;
    lastWasCommand = false;
}


void PcKbc::PushScancodes(const uint8_t* codes, int count)
{
    std::lock_guard<std::mutex> lock(hostMutex);

    for (int i = 0; i < count && hostKeys.size() < 256; i++)
    {
        hostKeys.push_back(codes[i]);
    }
}


bool PcKbc::MouseEnabled()
{
    std::lock_guard<std::mutex> lock(hostMutex);

    return mouseReporting;
}


void PcKbc::BiosMouse(bool on, bool wheel)
{
    {
        std::lock_guard<std::mutex> lock(hostMutex);

        mouseReporting = on;

        if (wheel)
        {
            mouseId = on ? 3 : 0;
        }

        if (!on)
        {
            mouseQueue.clear();
        }
    }

    if (on)
    {
        commandByte = (uint8_t)((commandByte | 0x02) & ~0x20);
    }
    else
    {
        commandByte &= (uint8_t)~0x02;
    }
}


void PcKbc::BiosMouseReset()
{
    std::lock_guard<std::mutex> lock(hostMutex);

    mouseReporting = false;
    mouseId = 0;
    mouseRate = 100;
    mouseResolution = 2;
    mouseQueue.clear();
}


uint8_t PcKbc::MouseId()
{
    std::lock_guard<std::mutex> lock(hostMutex);

    return mouseId;
}


void PcKbc::MoveMouse(int dx, int dy, int wheel, uint8_t buttons)
{
    std::lock_guard<std::mutex> lock(hostMutex);

    if (!mouseReporting)
    {
        return;
    }

    // гость ещё не начал читать последний пакет и после него ничего нет — дописать смещение в него
    int packetSize = mouseId == 3 ? 4 : 3;
    mousePopped = mousePushed - mouseQueue.size();

    if (mouseLastPacket != ~0ull && mouseLastPacket >= mousePopped && mouseLastPacket + packetSize == mousePushed)
    {
        size_t at = (size_t)(mouseLastPacket - mousePopped);
        uint8_t head = mouseQueue[at];
        int oldX = (int)mouseQueue[at + 1] - ((head & 0x10) ? 256 : 0);
        int oldY = (int)mouseQueue[at + 2] - ((head & 0x20) ? 256 : 0);
        int oldZ = packetSize == 4 ? ((int)(mouseQueue[at + 3] & 0x0F) ^ 8) - 8 : 0;
        int x = oldX + dx;
        int y = oldY + dy;
        int z = oldZ + wheel;

        // те же кнопки и смещение помещается в пакет
        if ((head & 7) == (buttons & 7) && x >= -255 && x <= 255 && y >= -255 && y <= 255 && z >= -8 && z <= 7 &&
            (packetSize == 4 || wheel == 0))
        {
            mouseQueue[at] = (uint8_t)(0x08 | (buttons & 7) | (x < 0 ? 0x10 : 0) | (y < 0 ? 0x20 : 0));
            mouseQueue[at + 1] = (uint8_t)x;
            mouseQueue[at + 2] = (uint8_t)y;

            if (packetSize == 4)
            {
                mouseQueue[at + 3] = (uint8_t)(z & 0x0F);
            }

            return;
        }
    }

    if (mouseQueue.size() > 512)
    {
        return;
    }

    // большие смещения — несколькими пакетами
    do
    {
        int x = dx < -255 ? -255 : (dx > 255 ? 255 : dx);
        int y = dy < -255 ? -255 : (dy > 255 ? 255 : dy);

        dx -= x;
        dy -= y;

        uint8_t first = (uint8_t)(0x08 | (buttons & 7) | (x < 0 ? 0x10 : 0) | (y < 0 ? 0x20 : 0));

        mouseLastPacket = mousePushed;
        mousePushed += mouseId == 3 ? 4 : 3;

        mouseQueue.push_back(first);
        mouseQueue.push_back((uint8_t)x);
        mouseQueue.push_back((uint8_t)y);

        if (mouseId == 3)
        {
            int z = wheel < -8 ? -8 : (wheel > 7 ? 7 : wheel);

            mouseQueue.push_back((uint8_t)(z & 0x0F));

            wheel = 0;
        }
    }
    while (dx != 0 || dy != 0);
}


void PcKbc::MouseCommand(uint8_t value)
{
    std::lock_guard<std::mutex> lock(hostMutex);

    auto reply = [&](uint8_t v)
    {
        replies.push_back({ v, true });
    };

    if (mouseArgument)
    {
        uint8_t command = mouseArgument;

        mouseArgument = 0;

        if (command == 0xF3)
        {
            mouseRate = value;

            rateHistory[0] = rateHistory[1];
            rateHistory[1] = rateHistory[2];
            rateHistory[2] = value;

            // «волшебная» последовательность 200, 100, 80 включает колесо (IntelliMouse)
            if (rateHistory[0] == 200 && rateHistory[1] == 100 && rateHistory[2] == 80)
            {
                mouseId = 3;
            }
        }
        else
        {
            mouseResolution = value;
        }

        reply(0xFA);
        return;
    }

    switch (value)
    {
    case 0xFF:      // сброс
        mouseReporting = false;
        mouseId = 0;
        mouseRate = 100;
        mouseResolution = 2;
        mouseQueue.clear();
        reply(0xFA);
        reply(0xAA);
        reply(0x00);
        break;

    case 0xF6:      // значения по умолчанию
        mouseReporting = false;
        mouseRate = 100;
        mouseResolution = 2;
        reply(0xFA);
        break;

    case 0xF5:
        mouseReporting = false;
        mouseQueue.clear();
        reply(0xFA);
        break;

    case 0xF4:
        mouseReporting = true;
        reply(0xFA);
        break;

    case 0xF3:      // частота
    case 0xE8:      // разрешение
        mouseArgument = value;
        reply(0xFA);
        break;

    case 0xF2:      // идентификатор
        reply(0xFA);
        reply(mouseId);
        break;

    case 0xE9:      // состояние
        reply(0xFA);
        reply((uint8_t)(mouseReporting ? 0x20 : 0x00));
        reply(mouseResolution);
        reply(mouseRate);
        break;

    case 0xEB:      // прочитать данные
        reply(0xFA);
        reply(0x08);
        reply(0x00);
        reply(0x00);
        break;

    default:
        reply(0xFA);
        break;
    }
}


void PcKbc::Reply(uint8_t value, bool aux)
{
    replies.push_back({ value, aux });

    Load();
}


void PcKbc::Load()
{
    if (outFull)
    {
        // фронт IRQ 1/12 потерялся (запрос пришёл, пока гость был занят) — без повтора клавиатура молчит навсегда
        uint64_t now = (uint64_t)std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();

        if (now - outSinceMs > 200)
        {
            outSinceMs = now;

            if (outAux ? (commandByte & 0x02) : (commandByte & 0x01))
            {
                m.RaiseIrq(outAux ? 12 : 1);
            }
        }

        return;
    }

    if (!replies.empty())
    {
        outByte = replies.front().first;
        outAux = replies.front().second;
        replies.pop_front();
    }
    else
    {
        std::lock_guard<std::mutex> lock(hostMutex);

        if (!mouseQueue.empty() && !(commandByte & 0x20))
        {
            outByte = mouseQueue.front();
            outAux = true;
            mouseQueue.pop_front();
        }
        else
        {
            if (!scanning || (commandByte & 0x10) || hostKeys.empty())
            {
                return;
            }

            outByte = hostKeys.front();
            outAux = false;
            hostKeys.pop_front();
        }
    }

    outFull = true;
    outSinceMs = (uint64_t)std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();

    if (outAux ? (commandByte & 0x02) : (commandByte & 0x01))
    {
        m.RaiseIrq(outAux ? 12 : 1);
    }
}


void PcKbc::Update()
{
    Load();
}


std::string PcKbc::DebugState()
{
    char t[120];
    std::lock_guard<std::mutex> lock(hostMutex);
    std::snprintf(t, sizeof(t), "out %d aux %d byte %02X cmd %02X scan %d keys %zu mouse %zu replies %zu", outFull ? 1 : 0, outAux ? 1 : 0, outByte, commandByte, scanning ? 1 : 0, hostKeys.size(), mouseQueue.size(), replies.size());
    return t;
}


uint8_t PcKbc::ReadData()
{
    uint8_t value = outByte;

    outFull = false;

    return value;
}


uint8_t PcKbc::ReadStatus()
{
    uint8_t status = 0x10;

    if (outFull)
    {
        status |= 0x01;

        if (outAux)
        {
            status |= 0x20;
        }
    }

    if (commandByte & 0x04)
    {
        status |= 0x04;
    }

    if (lastWasCommand)
    {
        status |= 0x08;
    }

    return status;
}


void PcKbc::WriteCommand(uint8_t value)
{
    lastWasCommand = true;

    switch (value)
    {
    case 0x20:
        Reply(commandByte);
        break;

    case 0x60:
    case 0xD1:
    case 0xD2:
    case 0xD3:
    case 0xD4:
        pendingCommand = value;
        break;

    case 0xA7:
        commandByte |= 0x20;
        break;

    case 0xA8:
        commandByte &= ~0x20;
        Load();
        break;

    case 0xA9:
        Reply(0x00);
        break;

    case 0xAA:
        Reply(0x55);
        break;

    case 0xAB:
        Reply(0x00);
        break;

    case 0xAD:
        commandByte |= 0x10;
        break;

    case 0xAE:
        commandByte &= ~0x10;
        Load();
        break;

    case 0xC0:
        Reply(0x80);
        break;

    case 0xD0:
        Reply((uint8_t)(0xDD | (m.A20() ? 0x02 : 0)));
        break;

    case 0xDD:
        m.SetA20(false);
        break;

    case 0xDF:
        m.SetA20(true);
        break;

    case 0xE0:
        Reply(0x00);
        break;

    default:
        // F0..FF: импульс на линиях выходного порта; бит 0 = 0 — сброс процессора
        if (value >= 0xF0 && !(value & 1))
        {
            m.RequestReset();
        }
        break;
    }
}


void PcKbc::WriteData(uint8_t value)
{
    lastWasCommand = false;

    if (pendingCommand)
    {
        uint8_t command = pendingCommand;

        pendingCommand = 0;

        switch (command)
        {
        case 0x60:
            commandByte = value;
            Load();
            break;

        case 0xD1:
            m.SetA20((value & 0x02) != 0);

            if (!(value & 0x01))
            {
                m.RequestReset();
            }
            break;

        case 0xD2:
            Reply(value);
            break;

        case 0xD3:
            Reply(value, true);
            break;

        default:    // D4: байт для мыши
            MouseCommand(value);
            Load();
            break;
        }

        return;
    }

    if (keyboardCommand)
    {
        uint8_t command = keyboardCommand;

        keyboardCommand = 0;

        if (command == 0xF0 && value == 0)
        {
            Reply(0xFA);
            Reply((commandByte & 0x40) ? 0x41 : 0x02);
        }
        else
        {
            Reply(0xFA);
        }

        return;
    }

    switch (value)
    {
    case 0xED:
    case 0xF3:
    case 0xF0:
        keyboardCommand = value;
        Reply(0xFA);
        break;

    case 0xEE:
        Reply(0xEE);
        break;

    case 0xF2:
        Reply(0xFA);
        Reply(0xAB);
        Reply((commandByte & 0x40) ? 0x41 : 0x83);
        break;

    case 0xF4:
        scanning = true;
        Reply(0xFA);
        break;

    case 0xF5:
        scanning = false;
        Reply(0xFA);
        break;

    case 0xFF:
        scanning = true;
        Reply(0xFA);
        Reply(0xAA);
        break;

    default:
        Reply(0xFA);
        break;
    }
}



// ============================================================
// CMOS / RTC
// ============================================================

void PcCmos::Reset()
{
    std::memset(reg, 0, sizeof(reg));

    reg[0x0A] = 0x26;
    reg[0x0B] = 0x02;
    reg[0x0D] = 0x80;

    // дисководы: A — тип в старшей тетраде
    uint8_t floppyA = m.floppy[0].IsOpen() ? m.floppy[0].floppyType : 4;
    uint8_t floppyB = m.floppy[1].IsOpen() ? m.floppy[1].floppyType : 0;

    reg[0x10] = (uint8_t)((floppyA << 4) | floppyB);

    // жёсткий диск C: тип 47 (параметры пользователя)
    if (m.hdd[0].IsOpen())
    {
        reg[0x12] = 0xF0;
        reg[0x19] = 47;

        uint32_t cyl = m.hdd[0].cylinders;

        reg[0x1B] = (uint8_t)cyl;
        reg[0x1C] = (uint8_t)(cyl >> 8);
        reg[0x1D] = (uint8_t)m.hdd[0].heads;
        reg[0x23] = (uint8_t)m.hdd[0].sectorsPerTrack;
    }

    // оборудование: дисковод, сопроцессор, VGA (тип 00)
    reg[0x14] = 0x01 | 0x02 | (floppyB ? 0x40 : 0x00);

    reg[0x15] = 0x80;       // 640 КБ основной памяти
    reg[0x16] = 0x02;

    uint32_t extKb = m.ramSize / 1024 - 1024;

    if (extKb > 0xFFFF)
    {
        extKb = 0xFFFF;
    }

    reg[0x17] = (uint8_t)extKb;
    reg[0x18] = (uint8_t)(extKb >> 8);
    reg[0x30] = (uint8_t)extKb;
    reg[0x31] = (uint8_t)(extKb >> 8);

    // память выше 16 МБ блоками по 64 КБ
    uint32_t above16 = m.ramSize > 16u * 1024 * 1024 ? (m.ramSize - 16u * 1024 * 1024) / 65536 : 0;

    reg[0x34] = (uint8_t)above16;
    reg[0x35] = (uint8_t)(above16 >> 8);

    // память выше 4 ГБ в блоках по 64 КБ (как у SeaBIOS)
    uint64_t high = m.highSize / 65536;

    reg[0x5B] = (uint8_t)high;
    reg[0x5C] = (uint8_t)(high >> 8);
    reg[0x5D] = (uint8_t)(high >> 16);

    reg[0x32] = 0x20;       // век
    reg[0x37] = 0x20;

    uint16_t sum = 0;

    for (int i = 0x10; i <= 0x2D; i++)
    {
        sum = (uint16_t)(sum + reg[i]);
    }

    reg[0x2E] = (uint8_t)(sum >> 8);
    reg[0x2F] = (uint8_t)sum;

    lastPeriodic = HostMicros();
}


uint8_t PcCmos::ToBcd(int value) const
{
    if (reg[0x0B] & 0x04)
    {
        return (uint8_t)value;
    }

    return (uint8_t)(((value / 10) << 4) | (value % 10));
}


uint8_t PcCmos::TimeRegister(int r) const
{
    std::time_t now = m.GuestTime();

    std::tm local = {};

    localtime_s(&local, &now);

    switch (r)
    {
    case 0x00: return ToBcd(local.tm_sec);
    case 0x02: return ToBcd(local.tm_min);
    case 0x04:
    {
        if (reg[0x0B] & 0x02)
        {
            return ToBcd(local.tm_hour);
        }

        int h = local.tm_hour % 12;

        if (h == 0)
        {
            h = 12;
        }

        return (uint8_t)(ToBcd(h) | (local.tm_hour >= 12 ? 0x80 : 0));
    }
    case 0x06: return ToBcd(local.tm_wday + 1);
    case 0x07: return ToBcd(local.tm_mday);
    case 0x08: return ToBcd(local.tm_mon + 1);
    case 0x09: return ToBcd(local.tm_year % 100);
    case 0x32: return ToBcd(19 + local.tm_year / 100);
    default: return reg[r];
    }
}


uint8_t PcCmos::Read(uint16_t port)
{
    if (!(port & 1))
    {
        return 0xFF;
    }

    uint8_t r = index & 0x7F;

    switch (r)
    {
    case 0x00: case 0x02: case 0x04: case 0x06:
    case 0x07: case 0x08: case 0x09: case 0x32:
        return TimeRegister(r);

    case 0x0A:
        // бит UIP: короткое окно обновления раз в секунду
        return (uint8_t)((reg[0x0A] & 0x7F) | ((HostMicros() % 1000000) < 2000 ? 0x80 : 0));

    case 0x0C:
    {
        uint8_t value = reg[0x0C];

        reg[0x0C] = 0;

        return value;
    }

    default:
        return reg[r];
    }
}


void PcCmos::Write(uint16_t port, uint8_t value)
{
    if (!(port & 1))
    {
        index = value;
        return;
    }

    uint8_t r = index & 0x7F;

    switch (r)
    {
    case 0x0A:
        reg[0x0A] = value & 0x7F;
        break;

    case 0x0C:
    case 0x0D:
        break;

    case 0x00: case 0x02: case 0x04: case 0x07: case 0x08: case 0x09: case 0x32:
    {
        // гость ставит часы (DOS TIME, Windows): меняется сдвиг часов ВМ
        bool binary = (reg[0x0B] & 0x04) != 0;
        bool pm = false;

        uint8_t v = value;

        if (r == 0x04 && !(reg[0x0B] & 0x02))
        {
            pm = (v & 0x80) != 0;
            v &= 0x7F;
        }

        int n = binary ? v : (v >> 4) * 10 + (v & 0x0F);

        std::time_t now = m.GuestTime();
        std::tm t = {};

        localtime_s(&t, &now);

        switch (r)
        {
        case 0x00: t.tm_sec = n; break;
        case 0x02: t.tm_min = n; break;
        case 0x04: t.tm_hour = (reg[0x0B] & 0x02) ? n : (n % 12) + (pm ? 12 : 0); break;
        case 0x07: t.tm_mday = n; break;
        case 0x08: t.tm_mon = n - 1; break;
        case 0x09: t.tm_year = (t.tm_year + 1900) / 100 * 100 + n - 1900; break;
        case 0x32: t.tm_year = n * 100 + (t.tm_year + 1900) % 100 - 1900; break;
        }

        t.tm_isdst = -1;

        std::time_t next = std::mktime(&t);

        if (next != (std::time_t)-1)
        {
            m.SetGuestTime(next);
        }

        break;
    }

    default:
        reg[r] = value;
        break;
    }
}


void PcCmos::Update()
{
    if (!(reg[0x0B] & 0x40))
    {
        return;
    }

    int rate = reg[0x0A] & 0x0F;

    if (rate == 0)
    {
        return;
    }

    if (rate < 3)
    {
        rate += 7;
    }

    uint64_t periodUs = 1000000ull * (1ull << (rate - 1)) / 32768;

    if (periodUs == 0)
    {
        periodUs = 1;
    }

    uint64_t now = HostMicros();

    if (now - lastPeriodic >= periodUs)
    {
        lastPeriodic = now;

        reg[0x0C] |= 0xC0;

        // HPET в режиме замены (legacy): IRQ 8 принадлежит таймеру 1 HPET, RTC его не трогает
        // (иначе Windows 7 получает «шторм» прерываний 8 кГц вместо своего таймера и зависает)
        if (!m.hpet.Legacy())
        {
            m.RaiseIrq(8);
        }
    }
}



// ============================================================
// VGA
// ============================================================

void PcVga::Reset()
{
    std::memset(crtc, 0, sizeof(crtc));
    std::memset(seq, 0, sizeof(seq));
    std::memset(gc, 0, sizeof(gc));
    std::memset(attr, 0, sizeof(attr));

    crtc[0x0A] = 0x0D;
    crtc[0x0B] = 0x0E;

    // палитра атрибутов текстового режима
    const uint8_t palette[16] = { 0, 1, 2, 3, 4, 5, 0x14, 7, 0x38, 0x39, 0x3A, 0x3B, 0x3C, 0x3D, 0x3E, 0x3F };

    for (int i = 0; i < 16; i++)
    {
        attr[i] = palette[i];
    }

    attr[0x10] = 0x0C;      // текст, мигание включено
    attr[0x12] = 0x0F;

    misc = 0x67;
    dacMask = 0xFF;
    attrFlip = false;

    mode = 3;
    textRows = 25;
    textColumns = 80;
    charHeight = 16;

    vbe = Vbe();

    SetDefaultPalette();
}


void PcVga::SetDefaultPalette()
{
    // 0..63: палитра EGA (для текстовых режимов), значения 6 бит
    for (int i = 0; i < 64; i++)
    {
        dac[i][0] = (uint8_t)(((i >> 2) & 1) * 42 + ((i >> 5) & 1) * 21);
        dac[i][1] = (uint8_t)(((i >> 1) & 1) * 42 + ((i >> 4) & 1) * 21);
        dac[i][2] = (uint8_t)((i & 1) * 42 + ((i >> 3) & 1) * 21);
    }

    for (int i = 64; i < 256; i++)
    {
        dac[i][0] = dac[i][1] = dac[i][2] = 0;
    }
}


uint8_t PcVga::Read(uint16_t port)
{
    switch (port)
    {
    case 0x3C0:
        return attrIndex;

    case 0x3C1:
        return attr[attrIndex & 0x1F];

    case 0x3C2:
        return 0x70;

    case 0x3C4:
        return seqIndex;

    case 0x3C5:
        return seq[seqIndex & 7];

    case 0x3C6:
        return dacMask;

    case 0x3C7:
        return 0x03;

    case 0x3C8:
        return dacWrite;

    case 0x3C9:
    {
        uint8_t value = dac[dacRead][dacComponent];

        if (++dacComponent == 3)
        {
            dacComponent = 0;
            dacRead++;
        }

        return value;
    }

    case 0x3CC:
        return misc;

    case 0x3CE:
        return gcIndex;

    case 0x3CF:
        return gc[gcIndex & 0x0F];

    case 0x3B4:
    case 0x3D4:
        return crtcIndex;

    case 0x3B5:
    case 0x3D5:
        return crtc[crtcIndex & 0x1F];

    case 0x3BA:
    case 0x3DA:
    {
        attrFlip = false;

        // кадровый обратный ход ~1 мс из 16.7 мс; бит 0 переключается на каждом чтении
        uint64_t t = HostMicros() % 16667;

        statusReads++;

        uint8_t value = 0;

        if (t < 1000)
        {
            value |= 0x09;
        }
        else if (statusReads & 1)
        {
            value |= 0x01;
        }

        return value;
    }

    default:
        return 0xFF;
    }
}


void PcVga::Write(uint16_t port, uint8_t value)
{
    switch (port)
    {
    case 0x3C0:
        if (!attrFlip)
        {
            attrIndex = value;
        }
        else
        {
            attr[attrIndex & 0x1F] = value;
        }

        attrFlip = !attrFlip;
        break;

    case 0x3C2:
        misc = value;
        break;

    case 0x3C4:
        seqIndex = value;
        break;

    case 0x3C5:
        seq[seqIndex & 7] = value;
        break;

    case 0x3C6:
        dacMask = value;
        break;

    case 0x3C7:
        dacRead = value;
        dacComponent = 0;
        break;

    case 0x3C8:
        dacWrite = value;
        dacComponent = 0;
        break;

    case 0x3C9:
        dac[dacWrite][dacComponent] = value & 0x3F;

        if (++dacComponent == 3)
        {
            dacComponent = 0;
            dacWrite++;
        }
        break;

    case 0x3CE:
        gcIndex = value;
        break;

    case 0x3CF:
        gc[gcIndex & 0x0F] = value;
        break;

    case 0x3B4:
    case 0x3D4:
        crtcIndex = value;
        break;

    case 0x3B5:
    case 0x3D5:
        crtc[crtcIndex & 0x1F] = value;
        break;

    default:
        break;
    }
}



// ---- планарная память VGA ----

uint8_t PcVga::ReadPlanar(uint32_t offset)
{
    offset &= 0xFFFF;

    for (int i = 0; i < 4; i++)
    {
        latch[i] = planes[i][offset];
    }

    if (!(gc[5] & 0x08))
    {
        // режим чтения 0: одна плоскость
        return latch[gc[4] & 3];
    }

    // режим чтения 1: сравнение цветов (1 — точка совпала с Color Compare)
    uint8_t result = 0;

    for (int i = 0; i < 4; i++)
    {
        if (gc[7] & (1 << i))
        {
            result |= (uint8_t)(latch[i] ^ ((gc[2] & (1 << i)) ? 0xFF : 0x00));
        }
    }

    return (uint8_t)~result;
}


void PcVga::WritePlanar(uint32_t offset, uint8_t value)
{
    offset &= 0xFFFF;

    int writeMode = gc[5] & 3;
    int rotate = gc[3] & 7;
    int function = (gc[3] >> 3) & 3;
    uint8_t bitMask = gc[8];
    uint8_t mapMask = seq[2];

    uint8_t rotated = (uint8_t)((value >> rotate) | (value << (8 - rotate)));

    auto apply = [&](uint8_t data, uint8_t l) -> uint8_t
    {
        switch (function)
        {
        case 1: return (uint8_t)(data & l);
        case 2: return (uint8_t)(data | l);
        case 3: return (uint8_t)(data ^ l);
        default: return data;
        }
    };

    for (int i = 0; i < 4; i++)
    {
        if (!(mapMask & (1 << i)))
        {
            continue;
        }

        uint8_t result;

        switch (writeMode)
        {
        case 0:
        {
            uint8_t data = (gc[1] & (1 << i)) ? ((gc[0] & (1 << i)) ? 0xFF : 0x00) : rotated;

            data = apply(data, latch[i]);
            result = (uint8_t)((data & bitMask) | (latch[i] & ~bitMask));
            break;
        }

        case 1:
            result = latch[i];
            break;

        case 2:
        {
            uint8_t data = (value & (1 << i)) ? 0xFF : 0x00;

            data = apply(data, latch[i]);
            result = (uint8_t)((data & bitMask) | (latch[i] & ~bitMask));
            break;
        }

        default:
        {
            uint8_t mask = (uint8_t)(rotated & bitMask);
            uint8_t data = (gc[0] & (1 << i)) ? 0xFF : 0x00;

            data = apply(data, latch[i]);
            result = (uint8_t)((data & mask) | (latch[i] & ~mask));
            break;
        }
        }

        planes[i][offset] = result;
    }
}


// блоки шрифта 0..7 в плоскости 2: 0, 16, 32, 48 КБ, затем 8, 24, 40, 56 КБ
static const uint32_t FontBlocks[8] = { 0x0000, 0x4000, 0x8000, 0xC000, 0x2000, 0x6000, 0xA000, 0xE000 };


void PcVga::LoadFont(const uint8_t* font, int height, int first, int count, int block)
{
    uint32_t base = FontBlocks[block & 7];

    for (int ch = 0; ch < count && first + ch < 256; ch++)
    {
        uint8_t* glyph = planes[2] + base + (uint32_t)(first + ch) * 32;

        std::memset(glyph, 0, 32);
        std::memcpy(glyph, font + (size_t)ch * height, (size_t)std::min(height, 32));
    }
}


uint32_t PcVga::FontBase(bool mapA) const
{
    // SEQ 3: таблица A — биты 5, 3, 2; таблица B — биты 4, 1, 0
    const int map = mapA ? ((seq[3] >> 3) & 4) | ((seq[3] >> 2) & 3) :
        ((seq[3] >> 2) & 4) | (seq[3] & 3);

    return FontBlocks[map];
}


int PcVga::DisplayWidth() const
{
    int chars = crtc[0x01] + 1;

    // 256 цветов: одна точка на 4 бита строки CRTC
    if (attr[0x10] & 0x40)
    {
        return chars * 4;
    }

    return chars * 8;
}


int PcVga::DisplayHeight() const
{
    int lines = crtc[0x12] | ((crtc[0x07] & 0x02) << 7) | ((crtc[0x07] & 0x40) << 3);

    lines += 1;

    // удвоение строк: бит 7 регистра 9 или повтор строк (биты 0..4)
    int repeat = (crtc[0x09] & 0x1F) + 1;

    if (crtc[0x09] & 0x80)
    {
        repeat *= 2;
    }

    if ((gc[6] & 0x01) && repeat > 1)
    {
        lines /= repeat;
    }

    return lines;
}


void PcVga::LoadModeRegisters(int biosMode)
{
    struct Regs
    {
        uint8_t misc;
        uint8_t seq[5];
        uint8_t crtc[25];
        uint8_t gc[9];
        uint8_t attr[21];
    };

    static const Regs text3 =
    {
        0x67,
        { 0x03, 0x00, 0x03, 0x00, 0x02 },
        { 0x5F, 0x4F, 0x50, 0x82, 0x55, 0x81, 0xBF, 0x1F, 0x00, 0x4F, 0x0D, 0x0E, 0x00, 0x00, 0x00, 0x00,
          0x9C, 0x8E, 0x8F, 0x28, 0x1F, 0x96, 0xB9, 0xA3, 0xFF },
        { 0x00, 0x00, 0x00, 0x00, 0x00, 0x10, 0x0E, 0x00, 0xFF },
        { 0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x14, 0x07, 0x38, 0x39, 0x3A, 0x3B, 0x3C, 0x3D, 0x3E, 0x3F,
          0x0C, 0x00, 0x0F, 0x08, 0x00 },
    };

    static const Regs text1 =
    {
        0x67,
        { 0x0B, 0x08, 0x03, 0x00, 0x02 },
        { 0x2D, 0x27, 0x28, 0x90, 0x2B, 0xA0, 0xBF, 0x1F, 0x00, 0x4F, 0x0D, 0x0E, 0x00, 0x00, 0x00, 0x00,
          0x9C, 0x8E, 0x8F, 0x14, 0x1F, 0x96, 0xB9, 0xA3, 0xFF },
        { 0x00, 0x00, 0x00, 0x00, 0x00, 0x10, 0x0E, 0x00, 0xFF },
        { 0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x14, 0x07, 0x38, 0x39, 0x3A, 0x3B, 0x3C, 0x3D, 0x3E, 0x3F,
          0x0C, 0x00, 0x0F, 0x08, 0x00 },
    };

    static const Regs g0D =
    {
        0x63,
        { 0x03, 0x09, 0x0F, 0x00, 0x06 },
        { 0x2D, 0x27, 0x28, 0x90, 0x2B, 0x80, 0xBF, 0x1F, 0x00, 0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
          0x9C, 0x8E, 0x8F, 0x14, 0x00, 0x96, 0xB9, 0xE3, 0xFF },
        { 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x05, 0x0F, 0xFF },
        { 0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17,
          0x01, 0x00, 0x0F, 0x00, 0x00 },
    };

    static const Regs g0E =
    {
        0x63,
        { 0x03, 0x01, 0x0F, 0x00, 0x06 },
        { 0x5F, 0x4F, 0x50, 0x82, 0x54, 0x80, 0xBF, 0x1F, 0x00, 0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
          0x9C, 0x8E, 0x8F, 0x28, 0x00, 0x96, 0xB9, 0xE3, 0xFF },
        { 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x05, 0x0F, 0xFF },
        { 0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17,
          0x01, 0x00, 0x0F, 0x00, 0x00 },
    };

    static const Regs g10 =
    {
        0xA3,
        { 0x03, 0x01, 0x0F, 0x00, 0x06 },
        { 0x5F, 0x4F, 0x50, 0x82, 0x54, 0x80, 0xBF, 0x1F, 0x00, 0x40, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
          0x83, 0x85, 0x5D, 0x28, 0x0F, 0x63, 0xBA, 0xE3, 0xFF },
        { 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x05, 0x0F, 0xFF },
        { 0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x14, 0x07, 0x38, 0x39, 0x3A, 0x3B, 0x3C, 0x3D, 0x3E, 0x3F,
          0x01, 0x00, 0x0F, 0x00, 0x00 },
    };

    static const Regs g12 =
    {
        0xE3,
        { 0x03, 0x01, 0x0F, 0x00, 0x06 },
        { 0x5F, 0x4F, 0x50, 0x82, 0x54, 0x80, 0x0B, 0x3E, 0x00, 0x40, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
          0xEA, 0x8C, 0xDF, 0x28, 0x00, 0xE7, 0x04, 0xE3, 0xFF },
        { 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x05, 0x0F, 0xFF },
        { 0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x14, 0x07, 0x38, 0x39, 0x3A, 0x3B, 0x3C, 0x3D, 0x3E, 0x3F,
          0x01, 0x00, 0x0F, 0x00, 0x00 },
    };

    static const Regs g11 =
    {
        0xE3,
        { 0x03, 0x01, 0x0F, 0x00, 0x06 },
        { 0x5F, 0x4F, 0x50, 0x82, 0x54, 0x80, 0x0B, 0x3E, 0x00, 0x40, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
          0xEA, 0x8C, 0xDF, 0x28, 0x00, 0xE7, 0x04, 0xC3, 0xFF },
        { 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x05, 0x0F, 0xFF },
        { 0x00, 0x3F, 0x3F, 0x3F, 0x3F, 0x3F, 0x3F, 0x3F, 0x3F, 0x3F, 0x3F, 0x3F, 0x3F, 0x3F, 0x3F, 0x3F,
          0x01, 0x00, 0x01, 0x00, 0x00 },
    };

    static const Regs g13 =
    {
        0x63,
        { 0x03, 0x01, 0x0F, 0x00, 0x0E },
        { 0x5F, 0x4F, 0x50, 0x82, 0x54, 0x80, 0xBF, 0x1F, 0x00, 0x41, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
          0x9C, 0x8E, 0x8F, 0x28, 0x40, 0x96, 0xB9, 0xA3, 0xFF },
        { 0x00, 0x00, 0x00, 0x00, 0x00, 0x40, 0x05, 0x0F, 0xFF },
        { 0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0A, 0x0B, 0x0C, 0x0D, 0x0E, 0x0F,
          0x41, 0x00, 0x0F, 0x00, 0x00 },
    };

    const Regs* r;

    switch (biosMode)
    {
    case 0x00: case 0x01: r = &text1; break;
    case 0x0D: r = &g0D; break;
    case 0x0E: r = &g0E; break;
    case 0x0F: case 0x10: r = &g10; break;
    case 0x11: r = &g11; break;
    case 0x12: r = &g12; break;
    case 0x13: r = &g13; break;
    default: r = &text3; break;
    }

    misc = r->misc;

    std::memcpy(seq, r->seq, 5);
    std::memcpy(crtc, r->crtc, 25);
    std::memcpy(gc, r->gc, 9);
    std::memcpy(attr, r->attr, 21);
}
