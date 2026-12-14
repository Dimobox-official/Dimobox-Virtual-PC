// Cirrus Logic CL-GD5446 — см. PcCirrus.h
#include "PcCirrus.h"
#include "PcMachine.h"

#include <algorithm>
#include <cstdio>
#include <cstring>



namespace
{
    // GR30: режим BitBLT
    const uint8_t BltBackwards = 0x01;
    const uint8_t BltSysDest = 0x02;
    const uint8_t BltSysSource = 0x04;
    const uint8_t BltTransparent = 0x08;
    const uint8_t BltPattern = 0x40;
    const uint8_t BltColorExpand = 0x80;

    // GR33: расширение режима
    const uint8_t BltExtDword = 0x01;
    const uint8_t BltExtInvert = 0x02;
    const uint8_t BltExtSolidFill = 0x04;

    // GR31: состояние / запуск
    const uint8_t BltBusy = 0x01;
    const uint8_t BltStartBit = 0x02;
    const uint8_t BltReset = 0x04;
    const uint8_t BltProgress = 0x08;
    const uint8_t BltAutoStart = 0x80;
}


void PcCirrus::Reset()
{
    std::memset(sr, 0, sizeof(sr));
    std::memset(gr, 0, sizeof(gr));
    std::memset(cr, 0, sizeof(cr));

    vramSize = m.vram.size() >= (4u << 20) ? (4u << 20) : (2u << 20);

    sr[0x06] = 0x0F;                            // расширения заперты (0x12 — открыты)
    sr[0x0F] = 0x98;                            // DRAM: 32-битная шина, банк 2 (4 МБ)
    sr[0x15] = vramSize >= (4u << 20) ? 0x04 : 0x03;    // объём: 3 — 2 МБ, 4 — 4 МБ
    sr[0x17] = 0x20;                            // шина PCI
    sr[0x1F] = 0x2D;                            // частота памяти
    gr[0x18] = 0x0F;
    cr[0x27] = 0xB8;                            // ID: GD5446
    cr[0x25] = 0x22;                            // ревизия

    hdr = 0;
    hdrReads = 0;
    cursorX = cursorY = 0;
    dacIndex = 0;
    dacComponent = 0;
    sysActive = false;
    active = false;
}


uint8_t& PcCirrus::Vram(uint32_t a)
{
    return m.vram[a & Mask()];
}


// ---------------- порты ----------------

bool PcCirrus::IoRead(uint16_t port, uint8_t& value)
{
    switch (port)
    {
    case 0x3C5:
    {
        int index = srIndex & 0x1F;

        if (index < 5)
        {
            return false;
        }

        value = sr[index];
        return true;
    }

    case 0x3CF:
        if (grIndex < 9 || grIndex >= 0x40)
        {
            return false;
        }

        value = gr[grIndex];
        return true;

    case 0x3B5:
    case 0x3D5:
        if (crIndex < 0x19 || crIndex >= 0x40)
        {
            return false;
        }

        value = cr[crIndex];
        return true;

    case 0x3C6:
        // скрытый регистр DAC: после четырёх чтений 3C6 подряд следующее обращение — к нему
        if (hdrReads == 4)
        {
            hdrReads = 0;
            value = hdr;
            return true;
        }

        hdrReads++;
        return false;

    case 0x3C7:
    case 0x3C8:
    case 0x3C9:
        hdrReads = 0;
        return false;

    default:
        return false;
    }
}


bool PcCirrus::IoWrite(uint16_t port, uint8_t value)
{
    switch (port)
    {
    case 0x3C4:
        srIndex = value;
        return false;

    case 0x3C5:
    {
        int index = srIndex & 0x1F;

        if (index < 5)
        {
            return false;
        }

        switch (index)
        {
        case 0x06:
            sr[6] = (value & 0x17) == 0x12 ? 0x12 : 0x0F;
            break;

        case 0x10:      // курсор X: старшие биты; младшие 3 — биты 7..5 индекса
            sr[0x10] = value;
            cursorX = (uint16_t)((value << 3) | (srIndex >> 5));
            break;

        case 0x11:
            sr[0x11] = value;
            cursorY = (uint16_t)((value << 3) | (srIndex >> 5));
            break;

        default:
            sr[index] = value;
            break;
        }

        if (index == 0x07)
        {
            UpdateMode();
        }

        return true;
    }

    case 0x3CE:
        grIndex = value;
        return false;

    case 0x3CF:
        if (grIndex < 9 || grIndex >= 0x40)
        {
            return false;
        }

        WriteGr(grIndex, value);
        return true;

    case 0x3B4:
    case 0x3D4:
        crIndex = value;
        return false;

    case 0x3B5:
    case 0x3D5:
        if (crIndex < 0x19)
        {
            // обычный регистр CRTC: сначала в VGA, потом пересчитать кадр расширенного режима
            m.vga.Write(port, value);

            if (active)
            {
                UpdateMode();
            }

            return true;
        }

        if (crIndex < 0x40 && crIndex != 0x25 && crIndex != 0x27)
        {
            cr[crIndex] = value;

            if (crIndex == 0x1A || crIndex == 0x1B || crIndex == 0x1D)
            {
                UpdateMode();
            }
        }

        return true;

    case 0x3C6:
        if (hdrReads == 4)
        {
            hdr = value;
            hdrReads = 0;
            UpdateMode();
            return true;
        }

        hdrReads = 0;
        return false;

    case 0x3C7:
        hdrReads = 0;
        return false;

    case 0x3C8:
        hdrReads = 0;
        dacIndex = value;
        dacComponent = 0;
        return false;

    case 0x3C9:
        hdrReads = 0;

        // SR12 бит 1: цвета курсора (расширенные ячейки 00 — фон, 0F — передний план)
        if (sr[0x12] & 0x02)
        {
            int slot = dacIndex == 0x00 ? 0 : (dacIndex == 0x0F ? 1 : -1);

            if (slot >= 0)
            {
                cursorDac[slot][dacComponent] = value & 0x3F;
            }

            if (++dacComponent == 3)
            {
                dacComponent = 0;
                dacIndex++;
            }

            return true;
        }

        if (++dacComponent == 3)
        {
            dacComponent = 0;
            dacIndex++;
        }

        return false;

    default:
        return false;
    }
}


void PcCirrus::WriteGr(uint8_t index, uint8_t v)
{
    switch (index)
    {
    case 0x21: case 0x25: case 0x27: v &= 0x1F; break;
    case 0x23: v &= 0x07; break;
    case 0x2A: case 0x2E: v &= 0x3F; break;
    default: break;
    }

    if (index == 0x31)
    {
        uint8_t old = gr[0x31];

        gr[0x31] = v;

        // снятие сброса и запуск могут прийти одной записью (04h -> 02h): драйвер XP так строит сплошной узор заливок
        if ((old & BltReset) && !(v & BltReset))
        {
            BltDone();
            gr[0x31] = v;
        }

        if ((!(old & BltStartBit) || (old & BltReset)) && (v & BltStartBit) && !(v & BltReset))
        {
            BltStart();
        }

        return;
    }

    if (index == 0x0B && gr[index] != v)
    {
        DirectChanged();
    }

    gr[index] = v;

    if (index == 0x2A && (gr[0x31] & BltAutoStart))
    {
        BltStart();
    }
}


// ---------------- режим ----------------

void PcCirrus::UpdateMode()
{
    PcVga& vga = m.vga;

    if (!Extended())
    {
        if (active)
        {
            vga.vbe.enabled = false;
            active = false;
        }

        return;
    }

    int bpp = 8;

    switch (sr[7] & 0x0E)
    {
    case 0x00: bpp = 8; break;
    case 0x02: case 0x06: bpp = (hdr & 0xCF) == 0xC1 ? 16 : 15; break;
    case 0x04: bpp = 24; break;
    case 0x08: bpp = 32; break;
    default: bpp = 8; break;
    }

    int width = (vga.crtc[0x01] + 1) * 8;
    int height = (vga.crtc[0x12] | ((vga.crtc[0x07] & 0x02) << 7) | ((vga.crtc[0x07] & 0x40) << 3)) + 1;

    if (cr[0x1A] & 0x01)
    {
        height *= 2;        // чересстрочный
    }

    // удвоение строк (CR09 бит 7 и повтор строк): DirectDraw 320x240/320x200/400x300 — иначе
    // показывались два буфера друг под другом (Half-Life: игра сверху, меню снизу)
    int repeat = (vga.crtc[0x09] & 0x1F) + 1;

    if (vga.crtc[0x09] & 0x80)
    {
        repeat *= 2;
    }

    // BIOS оставляет CR09 от режима 13h и в 640x480 (XP): делим, только если так ближе к 4:3
    if (repeat > 1 && std::abs(height / repeat * 4 - width * 3) < std::abs(height * 4 - width * 3))
    {
        height /= repeat;
    }

    uint32_t pitch = ((uint32_t)vga.crtc[0x13] | ((uint32_t)(cr[0x1B] & 0x10) << 4)) * 8;
    uint32_t start = ((uint32_t)vga.crtc[0x0D] | ((uint32_t)vga.crtc[0x0C] << 8) | ((uint32_t)(cr[0x1B] & 0x01) << 16) |
        ((uint32_t)(cr[0x1B] & 0x0C) << 15) | ((uint32_t)(cr[0x1D] & 0x80) << 12)) * 4;

    vga.vbe.enabled = true;
    vga.vbe.width = std::clamp(width, 64, 2048);
    vga.vbe.height = std::clamp(height, 64, 1536);
    vga.vbe.bpp = bpp;
    vga.vbe.pitch = pitch ? pitch : (uint32_t)width * (uint32_t)((bpp + 7) / 8);
    vga.vbe.start = start;
    vga.mode = 0x7F;

    if (!active)
    {
        DirectChanged();
    }

    active = true;
}


void PcCirrus::ProgramMode(int width, int height, int bpp)
{
    PcVga& vga = m.vga;
    int bytes = (bpp + 7) / 8;
    uint32_t pitch = (uint32_t)width * (uint32_t)bytes;
    uint32_t offset = pitch / 8;
    int h = height - 1;

    sr[7] = (uint8_t)(0x01 | (bpp == 8 ? 0x00 : (bpp <= 16 ? 0x06 : (bpp == 24 ? 0x04 : 0x08))));
    hdr = bpp == 15 ? 0xF0 : (bpp == 16 ? 0xE1 : (bpp >= 24 ? 0xE5 : 0x00));

    vga.crtc[0x01] = (uint8_t)(width / 8 - 1);
    vga.crtc[0x12] = (uint8_t)h;
    vga.crtc[0x07] = (uint8_t)((vga.crtc[0x07] & ~0x42) | ((h & 0x100) ? 0x02 : 0) | ((h & 0x200) ? 0x40 : 0));
    vga.crtc[0x13] = (uint8_t)offset;
    vga.crtc[0x0C] = 0;
    vga.crtc[0x0D] = 0;
    cr[0x1B] = (uint8_t)(0x02 | ((offset & 0x100) ? 0x10 : 0));
    cr[0x1A] = 0;
    cr[0x1D] = 0;

    // упакованные точки, chain-4, окно A0000 64 КБ
    vga.gc[5] = 0x40;
    vga.gc[6] = 0x05;
    vga.seq[4] = 0x0E;
    vga.attr[0x10] = 0x41;

    gr[0x09] = 0;
    gr[0x0A] = 0;
    gr[0x0B] = 0;

    UpdateMode();
}


void PcCirrus::LeaveExtended()
{
    sr[7] = 0;
    hdr = 0;
    cr[0x1A] = 0;
    cr[0x1B] = 0;
    cr[0x1D] = 0;
    gr[0x09] = 0;
    gr[0x0A] = 0;
    gr[0x0B] = 0;
    sr[0x12] = 0;

    UpdateMode();
}


// ---------------- память ----------------

uint32_t PcCirrus::Shifted(uint32_t addr) const
{
    // расширенные режимы записи 4/5: адрес в окне — номер группы из 8 (16 бит: 16) байт
    if ((gr[0x0B] & 0x14) == 0x14)
    {
        return addr << 4;
    }

    if (gr[0x0B] & 0x02)
    {
        return addr << 3;
    }

    return addr;
}


void PcCirrus::BankAddress(uint32_t offset, uint32_t& vramOffset, bool& valid) const
{
    int bank = (offset >> 15) & 1;
    uint32_t base = (gr[0x0B] & 0x01) ? gr[0x09 + bank] : gr[0x09];
    uint32_t within = offset & 0x7FFF;

    base <<= (gr[0x0B] & 0x20) ? 14 : 12;

    // один банк на всё окно: вторая половина — его продолжение
    if (!(gr[0x0B] & 0x01) && bank)
    {
        within += 0x8000;
    }

    vramOffset = base + within;
    valid = vramOffset < vramSize;
}


void PcCirrus::ExpandWrite(uint32_t addr, uint8_t v, int bytesPerPixel)
{
    int mode = m.vga.gc[5] & 7;
    uint8_t mask = m.vga.seq[2];

    for (int i = 0; i < 8; i++)
    {
        uint8_t bit = (uint8_t)(0x80 >> i);

        if (!(mask & bit))
        {
            continue;
        }

        uint32_t at = addr + (uint32_t)(i * bytesPerPixel);

        if (v & bit)
        {
            Vram(at) = m.vga.gc[1];
            if (bytesPerPixel == 2) Vram(at + 1) = gr[0x11];
        }
        else if (mode == 5)
        {
            Vram(at) = m.vga.gc[0];
            if (bytesPerPixel == 2) Vram(at + 1) = gr[0x10];
        }
    }
}


uint8_t PcCirrus::BankRead(uint32_t offset)
{
    uint32_t a;
    bool valid;

    BankAddress(offset, a, valid);

    return valid ? Vram(Shifted(a)) : 0xFF;
}


void PcCirrus::BankWrite(uint32_t offset, uint8_t v)
{
    if (pcTrace)
    {
        static int n = 0;
        if (n++ < 200) std::fprintf(pcTrace, "bank write %05X = %02X sys %d gr9 %02X grA %02X gr0b %02X\n", offset, v, sysActive ? 1 : 0, gr[9], gr[10], gr[0x0B]);
    }

    if (sysActive)
    {
        BltSysByte(v);
        return;
    }

    uint32_t a;
    bool valid;

    BankAddress(offset, a, valid);

    if (!valid)
    {
        return;
    }

    int mode = m.vga.gc[5] & 7;

    if (mode < 4 || mode > 5 || !(gr[0x0B] & 0x04))
    {
        Vram(Shifted(a)) = v;
    }
    else
    {
        ExpandWrite(Shifted(a), v, (gr[0x0B] & 0x14) == 0x14 ? 2 : 1);
    }
}


uint8_t* PcCirrus::DirectPage(uint32_t offset)
{
    // блиттер ждёт данные от процессора, расширенные режимы записи/сдвиг адреса, страница MMIO — медленно
    if (sysActive || (gr[0x0B] & 0x06) || (offset & 0x3FF000) == 0x3FF000)
    {
        return nullptr;
    }

    size_t limit = active ? std::min<size_t>(vramSize, m.vram.size()) : m.vram.size();

    if (offset >= 0x1000000 || (size_t)offset + 0x1000 > limit)
    {
        return nullptr;
    }

    directMapped = true;
    return m.vram.data() + offset;
}


void PcCirrus::DirectChanged()
{
    if (directMapped)
    {
        directMapped = false;
        m.cpu.FlushHostPages();
    }
}


uint8_t PcCirrus::LinearRead(uint32_t offset)
{
    if ((sr[0x17] & 0x44) == 0x44 && (offset & 0x3FFF00) == 0x3FFF00)
    {
        return MmioRead(offset & 0xFF);
    }

    // выше видеопамяти — пусто (не зеркало): драйвер XP так измеряет её объём; с зеркалами он видел 16 МБ
    // и клал узоры и кэши поверх кадра (заливки чёрные/с мусором)
    if (offset >= 0x1000000 || (active && offset >= vramSize))
    {
        return 0xFF;
    }

    // режимы VBE больше 4 МБ — весь объём видеопамяти; в режимах Cirrus — первые vramSize (выше — зеркала)
    uint32_t a = Shifted(offset);

    return !active && a < m.vram.size() ? m.vram[a] : Vram(a);
}


void PcCirrus::LinearWrite(uint32_t offset, uint8_t v)
{
    if (pcTrace && offset >= 0xE1000)
    {
        static int n = 0;
        if (n++ < 200) std::fprintf(pcTrace, "lin write %06X = %02X sys %d gr0b %02X\n", offset, v, sysActive ? 1 : 0, gr[0x0B]);
    }

    if ((sr[0x17] & 0x44) == 0x44 && (offset & 0x3FFF00) == 0x3FFF00)
    {
        MmioWrite(offset & 0xFF, v);
        return;
    }

    if (sysActive)
    {
        BltSysByte(v);
        return;
    }

    if (offset >= 0x1000000 || (active && offset >= vramSize))
    {
        return;
    }

    int mode = m.vga.gc[5] & 7;

    if (mode < 4 || mode > 5 || !(gr[0x0B] & 0x04))
    {
        uint32_t a = Shifted(offset);

        if (!active && a < m.vram.size()) m.vram[a] = v; else Vram(a) = v;
    }
    else
    {
        ExpandWrite(Shifted(offset), v, (gr[0x0B] & 0x14) == 0x14 ? 2 : 1);
    }
}


// ---------------- MMIO BitBLT ----------------

namespace
{
    // смещение MMIO -> индекс GR (0xFF — нет такого регистра); 0x00/0x01 — GR0/GR1 обычной VGA
    int MmioToGr(uint32_t offset)
    {
        static const uint8_t bg[4] = { 0x00, 0x10, 0x12, 0x14 };
        static const uint8_t fg[4] = { 0x01, 0x11, 0x13, 0x15 };

        if (offset < 4) return bg[offset];
        if (offset < 8) return fg[offset - 4];
        if (offset >= 0x08 && offset <= 0x0F) return 0x20 + (int)(offset - 0x08);
        if (offset >= 0x10 && offset <= 0x12) return 0x28 + (int)(offset - 0x10);
        if (offset >= 0x14 && offset <= 0x16) return 0x2C + (int)(offset - 0x14);

        switch (offset)
        {
        case 0x17: return 0x2F;
        case 0x18: return 0x30;
        case 0x1A: return 0x32;
        case 0x1B: return 0x33;
        case 0x1C: return 0x34;
        case 0x1D: return 0x35;
        case 0x20: return 0x38;
        case 0x21: return 0x39;
        case 0x40: return 0x31;
        default: return -1;
        }
    }
}


uint8_t PcCirrus::MmioRead(uint32_t offset)
{
    int index = MmioToGr(offset & 0xFF);

    if (index < 0)
    {
        return 0xFF;
    }

    if (index < 2)
    {
        return m.vga.gc[index];
    }

    return gr[index];
}


void PcCirrus::MmioWrite(uint32_t offset, uint8_t v)
{

    int index = MmioToGr(offset & 0xFF);

    if (index < 0)
    {
        return;
    }

    if (index < 2)
    {
        m.vga.gc[index] = v;
        return;
    }

    WriteGr((uint8_t)index, v);
}


// ---------------- BitBLT ----------------

uint8_t PcCirrus::Rop(uint8_t d, uint8_t s) const
{
    switch (bltRop)
    {
    case 0x00: return 0;
    case 0x05: return (uint8_t)(s & d);
    case 0x06: return d;
    case 0x09: return (uint8_t)(s & ~d);
    case 0x0B: return (uint8_t)~d;
    case 0x0D: return s;
    case 0x0E: return 0xFF;
    case 0x50: return (uint8_t)(~s & d);
    case 0x59: return (uint8_t)(s ^ d);
    case 0x6D: return (uint8_t)(s | d);
    case 0x90: return (uint8_t)~(s & d);
    case 0x95: return (uint8_t)~(s ^ d);
    case 0xAD: return (uint8_t)(s | ~d);
    case 0xD0: return (uint8_t)~s;
    case 0xD6: return (uint8_t)(~s | d);
    case 0xDA: return (uint8_t)~(s | d);
    default: return s;
    }
}


uint32_t PcCirrus::Fg() const
{
    return (uint32_t)m.vga.gc[1] | ((uint32_t)gr[0x11] << 8) | ((uint32_t)gr[0x13] << 16) | ((uint32_t)gr[0x15] << 24);
}


uint32_t PcCirrus::Bg() const
{
    return (uint32_t)m.vga.gc[0] | ((uint32_t)gr[0x10] << 8) | ((uint32_t)gr[0x12] << 16) | ((uint32_t)gr[0x14] << 24);
}


void PcCirrus::PutPixel(uint32_t addr, uint32_t color)
{
    for (int i = 0; i < bltPixel; i++)
    {
        uint8_t& d = Vram(addr + (uint32_t)i);

        d = Rop(d, (uint8_t)(color >> (8 * i)));
    }
}


// строка с расширением цвета: 1 бит источника -> точка (bits — из памяти процессора, иначе из видеопамяти srcAddr)
void PcCirrus::ExpandRow(const uint8_t* bits, uint32_t dst, bool fromVram, uint32_t srcAddr, bool repeat)
{
    uint32_t pixels = bltWidth / (uint32_t)bltPixel;
    // 24 бита: пропуск слева задан в байтах (3 на точку), иначе текст едет
    uint32_t skip = bltPixel == 3 ? (gr[0x2F] & 0x1F) / 3 : (bltModeExt & BltExtDword) ? (gr[0x2F] & 0x1F) : (gr[0x2F] & 0x07);
    bool transparent = (bltMode & BltTransparent) != 0;
    bool invert = (bltModeExt & BltExtInvert) != 0;
    uint32_t fg = Fg(), bg = Bg();

    for (uint32_t x = skip; x < pixels; x++)
    {
        uint8_t byte = fromVram ? Vram(srcAddr + (x >> 3)) : (repeat ? bits[0] : bits[x >> 3]);
        bool on = ((byte >> (7 - (x & 7))) & 1) != 0;

        if (invert)
        {
            on = !on;
        }

        if (on)
        {
            PutPixel(dst + x * (uint32_t)bltPixel, fg);
        }
        else if (!transparent)
        {
            PutPixel(dst + x * (uint32_t)bltPixel, bg);
        }
    }
}


void PcCirrus::BltStart()
{
    bltWidth = (((uint32_t)gr[0x20] | ((uint32_t)gr[0x21] << 8)) & 0x1FFF) + 1;
    bltHeight = (((uint32_t)gr[0x22] | ((uint32_t)gr[0x23] << 8)) & 0x7FF) + 1;
    bltDstPitch = ((uint32_t)gr[0x24] | ((uint32_t)gr[0x25] << 8)) & 0x1FFF;
    bltSrcPitch = ((uint32_t)gr[0x26] | ((uint32_t)gr[0x27] << 8)) & 0x1FFF;
    bltDst = ((uint32_t)gr[0x28] | ((uint32_t)gr[0x29] << 8) | ((uint32_t)gr[0x2A] << 16)) & 0x3FFFFF;
    bltSrc = ((uint32_t)gr[0x2C] | ((uint32_t)gr[0x2D] << 8) | ((uint32_t)gr[0x2E] << 16)) & 0x3FFFFF;
    bltMode = gr[0x30];
    bltModeExt = gr[0x33];
    bltRop = gr[0x32];
    bltPixel = 1 + ((bltMode >> 4) & 3);

    gr[0x31] |= BltBusy;

    // отладка: первые операции BitBLT в журнал
    static int traced = 0;

    if (pcTrace && traced < 3000)
    {
        traced++;
        std::fprintf(pcTrace, "blt mode %02X ext %02X rop %02X px %d w %u h %u dp %u sp %u dst %06X src %06X fg %08X bg %08X 2f %02X key %02X%02X\n",
            bltMode, bltModeExt, bltRop, bltPixel, bltWidth, bltHeight, bltDstPitch, bltSrcPitch, bltDst, bltSrc, Fg(), Bg(), gr[0x2F], gr[0x35], gr[0x34]);
        std::fprintf(pcTrace, "  src bytes %02X %02X %02X %02X %02X %02X %02X %02X gr0b %02X sr17 %02X\n", Vram(bltSrc), Vram(bltSrc + 1), Vram(bltSrc + 2), Vram(bltSrc + 3), Vram(bltSrc + 4), Vram(bltSrc + 5), Vram(bltSrc + 6), Vram(bltSrc + 7), gr[0x0B], sr[0x17]);
    }

    if (bltMode & BltSysDest)
    {
        BltDone();
        return;
    }

    // заливка цветом переднего плана
    if ((bltModeExt & BltExtSolidFill) && (bltMode & (BltSysDest | BltTransparent | BltPattern | BltColorExpand)) == (BltPattern | BltColorExpand))
    {
        uint32_t fg = Fg();

        for (uint32_t y = 0; y < bltHeight; y++)
        {
            uint32_t row = bltDst + y * bltDstPitch;

            for (uint32_t x = 0; x + (uint32_t)bltPixel <= bltWidth; x += (uint32_t)bltPixel)
            {
                PutPixel(row + x, fg);
            }
        }

        BltDone();
        return;
    }

    // источник — запись процессора в окно/кадр: строки копятся в sysLine
    if (bltMode & BltSysSource)
    {
        if (bltMode & BltColorExpand)
        {
            uint32_t pixels = bltWidth / (uint32_t)bltPixel;

            sysLineBytes = (bltModeExt & BltExtDword) ? ((pixels + 31) / 32) * 4 : (pixels + 7) / 8;
        }
        else
        {
            sysLineBytes = (bltWidth + 3) & ~3u;
        }

        sysLine.assign(sysLineBytes ? sysLineBytes : 1, 0);
        sysRowsLeft = bltHeight;
        sysRow = 0;
        sysFill = 0;
        sysActive = sysLineBytes != 0;

        if (sysActive)
        {
            DirectChanged();
        }

        if (!sysActive)
        {
            BltDone();
        }

        return;
    }

    // узор 8x8
    if (bltMode & BltPattern)
    {
        uint32_t patternY = bltSrc & 7;
        uint32_t base = bltSrc & ~7u;

        for (uint32_t y = 0; y < bltHeight; y++)
        {
            uint32_t row = bltDst + y * bltDstPitch;
            uint32_t py = (patternY + y) & 7;

            if (bltMode & BltColorExpand)
            {
                uint8_t bits = Vram(base + py);         // строка узора повторяется каждые 8 точек

                ExpandRow(&bits, row, false, 0, true);
            }
            else
            {
                uint32_t skip = gr[0x2F] & 0x07;

                for (uint32_t x = skip * (uint32_t)bltPixel; x + (uint32_t)bltPixel <= bltWidth; x += (uint32_t)bltPixel)
                {
                    uint32_t px = (x / (uint32_t)bltPixel) & 7;
                    // 24 бита: узор 8x8 лежит строками по 32 байта (как у CL-GD5446), а не вплотную — иначе заливки «едут»
                    uint32_t from = base + (bltPixel == 3 ? py * 32 + px * 3 : (py * 8 + px) * (uint32_t)bltPixel);
                    uint32_t color = 0;

                    for (int i = 0; i < bltPixel; i++)
                    {
                        color |= (uint32_t)Vram(from + (uint32_t)i) << (8 * i);
                    }

                    PutPixel(row + x, color);
                }
            }
        }

        BltDone();
        return;
    }

    // видеопамять -> видеопамять
    if (bltMode & BltColorExpand)
    {
        // источник — подряд идущие биты, каждая строка с нового байта
        uint32_t pixels = bltWidth / (uint32_t)bltPixel;
        uint32_t lineBytes = (bltModeExt & BltExtDword) ? ((pixels + 31) / 32) * 4 : (pixels + 7) / 8;

        for (uint32_t y = 0; y < bltHeight; y++)
        {
            ExpandRow(nullptr, bltDst + y * bltDstPitch, true, bltSrc + y * lineBytes);
        }

        BltDone();
        return;
    }

    bool transparent = (bltMode & BltTransparent) != 0 && bltPixel <= 2;
    uint32_t key = (uint32_t)gr[0x34] | ((uint32_t)gr[0x35] << 8);

    if (bltMode & BltBackwards)
    {
        for (uint32_t y = 0; y < bltHeight; y++)
        {
            uint32_t d = bltDst - y * bltDstPitch;
            uint32_t s = bltSrc - y * bltSrcPitch;

            for (uint32_t x = 0; x < bltWidth; x++)
            {
                uint8_t& out = Vram(d - x);
                out = Rop(out, Vram(s - x));
            }
        }
    }
    else
    {
        for (uint32_t y = 0; y < bltHeight; y++)
        {
            uint32_t d = bltDst + y * bltDstPitch;
            uint32_t s = bltSrc + y * bltSrcPitch;

            if (transparent)
            {
                for (uint32_t x = 0; x + (uint32_t)bltPixel <= bltWidth; x += (uint32_t)bltPixel)
                {
                    uint32_t color = Vram(s + x) | (bltPixel == 2 ? (uint32_t)Vram(s + x + 1) << 8 : 0u);

                    if (color != (key & (bltPixel == 2 ? 0xFFFFu : 0xFFu)))
                    {
                        PutPixel(d + x, color);
                    }
                }

                continue;
            }

            for (uint32_t x = 0; x < bltWidth; x++)
            {
                uint8_t& out = Vram(d + x);
                out = Rop(out, Vram(s + x));
            }
        }
    }

    BltDone();
}


void PcCirrus::BltSysByte(uint8_t v)
{
    sysLine[sysFill++] = v;

    if (sysFill < sysLineBytes)
    {
        return;
    }

    sysFill = 0;
    BltRow(sysLine.data(), sysRow++);

    if (--sysRowsLeft == 0)
    {
        BltDone();
    }
}


void PcCirrus::BltRow(const uint8_t* src, uint32_t row)
{
    uint32_t dst = bltDst + row * bltDstPitch;

    if (bltMode & BltColorExpand)
    {
        ExpandRow(src, dst, false, 0);
        return;
    }

    for (uint32_t x = 0; x < bltWidth; x++)
    {
        uint8_t& out = Vram(dst + x);
        out = Rop(out, src[x]);
    }
}


void PcCirrus::BltDone()
{
    sysActive = false;
    sysFill = 0;
    gr[0x31] &= (uint8_t)~(BltBusy | BltStartBit | BltProgress);
}


// ---------------- курсор ----------------

void PcCirrus::DrawCursor(uint32_t* pixels, int width, int height) const
{
    if (!(sr[0x12] & 0x01) || !Extended())
    {
        return;
    }

    bool big = (sr[0x12] & 0x04) != 0;
    int size = big ? 64 : 32;
    uint32_t base = vramSize - 0x4000 + (uint32_t)(big ? (sr[0x13] & 0x3C) : (sr[0x13] & 0x3F)) * 256;

    auto color = [](const uint8_t* c) { return 0xFF000000u | ((uint32_t)(c[0] * 255 / 63) << 16) | ((uint32_t)(c[1] * 255 / 63) << 8) | (uint32_t)(c[2] * 255 / 63); };
    uint32_t bg = color(cursorDac[0]);
    uint32_t fg = color(cursorDac[1]);

    for (int y = 0; y < size; y++)
    {
        int py = cursorY + y;

        if (py < 0 || py >= height)
        {
            continue;
        }

        for (int x = 0; x < size; x++)
        {
            int px = cursorX + x;

            if (px >= width)
            {
                break;
            }

            uint32_t at0 = big ? base + (uint32_t)y * 16 + (uint32_t)(x >> 3) : base + (uint32_t)y * 4 + (uint32_t)(x >> 3);
            uint32_t at1 = big ? at0 + 8 : at0 + 128;
            uint8_t mask = (uint8_t)(0x80 >> (x & 7));
            bool p0 = (m.vram[at0 & (vramSize - 1)] & mask) != 0;
            bool p1 = (m.vram[at1 & (vramSize - 1)] & mask) != 0;
            uint32_t& out = pixels[(size_t)py * width + px];

            if (p1)
            {
                out = p0 ? fg : bg;
            }
            else if (p0)
            {
                out ^= 0x00FFFFFF;
            }
        }
    }
}
