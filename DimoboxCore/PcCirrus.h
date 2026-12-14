#pragma once

#include <cstdint>
#include <vector>

class PcMachine;


// Cirrus Logic CL-GD5446 (PCI 1013:00B8) поверх обычной VGA (PcVga): расширенные регистры SR/GR/CR,
// скрытый регистр DAC (15/16 бит), окно A0000 с двумя банками, линейный кадр (BAR0, 32 МБ), BitBLT
// (GR20..GR3F, MMIO в BAR1 и B8000), аппаратный курсор 32x32/64x64. Драйверы встроены в Windows 95/98/ME
// и NT 4/2000/XP. Кадр рисует путь VBE (PcVga::vbe): UpdateMode() переводит регистры в его поля.
class PcCirrus
{

public:

    explicit PcCirrus(PcMachine& machine) : m(machine) {}

    bool enabled = false;

    // объём видеопамяти, который видит драйвер (2 или 4 МБ)
    uint32_t vramSize = 4u << 20;

    static const uint32_t BarSize = 0x2000000;      // BAR0: линейный кадр и окно BitBLT (+16 МБ)
    static const uint32_t MmioBase = 0xFEBA0000;    // BAR1: регистры BitBLT (4 КБ)

    void Reset();

    // порты VGA 3B4-3DF: true — обработано здесь (value — прочитанное)
    bool IoRead(uint16_t port, uint8_t& value);
    bool IoWrite(uint16_t port, uint8_t value);

    // расширенный режим (SR7 бит 0): окно A0000 — банки видеопамяти
    bool Extended() const { return (sr[7] & 1) != 0; }

    uint8_t BankRead(uint32_t offset);
    void BankWrite(uint32_t offset, uint8_t v);

    uint8_t LinearRead(uint32_t offset);
    void LinearWrite(uint32_t offset, uint8_t v);

    // страница кадра для прямого доступа процессора (nullptr — медленным путём)
    uint8_t* DirectPage(uint32_t offset);

    void DirectChanged();

    // регистры BitBLT в памяти (смещение 0..FF)
    uint8_t MmioRead(uint32_t offset);
    void MmioWrite(uint32_t offset, uint8_t v);

    // MMIO в B8000 (SR17: бит 2 — включено, бит 6 — только в линейном кадре)
    bool MmioAtB8000() const { return (sr[0x17] & 0x44) == 0x04; }

    // регистры -> PcVga::vbe (размер, глубина, шаг строки, начало кадра)
    void UpdateMode();

    // установить расширенный режим, как это делает BIOS Cirrus (INT 10h): ширина, высота, бит на точку (8/15/16/24/32)
    void ProgramMode(int width, int height, int bpp);

    // выключить расширения (стандартный режим VGA)
    void LeaveExtended();

    // аппаратный курсор поверх готового кадра
    void DrawCursor(uint32_t* pixels, int width, int height) const;

    // снимок состояния (регистры, BitBLT; видеопамять сохраняет PcMachine)
    void Snapshot(class PcState& s);

    uint8_t sr[32] = {};
    uint8_t gr[64] = {};
    uint8_t cr[64] = {};
    uint8_t hdr = 0;                // скрытый регистр DAC


private:

    PcMachine& m;

    uint8_t srIndex = 0;
    uint8_t grIndex = 0;
    uint8_t crIndex = 0;
    int hdrReads = 0;

    // курсор: X и Y (младшие 3 бита — из индекса SR10/SR11), цвета (расширенные ячейки DAC 00 и 0F)
    uint16_t cursorX = 0;
    uint16_t cursorY = 0;
    uint8_t cursorDac[2][3] = { { 0, 0, 0 }, { 0x3F, 0x3F, 0x3F } };
    uint8_t dacIndex = 0;
    int dacComponent = 0;

    // BitBLT
    uint32_t bltWidth = 0, bltHeight = 0, bltDstPitch = 0, bltSrcPitch = 0, bltDst = 0, bltSrc = 0;
    uint8_t bltMode = 0, bltModeExt = 0, bltRop = 0;
    int bltPixel = 1;

    // источник из памяти процессора: строка накапливается здесь
    std::vector<uint8_t> sysLine;
    uint32_t sysLineBytes = 0;
    uint32_t sysRowsLeft = 0;
    uint32_t sysRow = 0;
    uint32_t sysFill = 0;
    bool sysActive = false;

    // страницы кадра отданы процессору напрямую; при смене условий — сбросить его кэш страниц
    bool directMapped = false;


    // кадр PcVga::vbe задан отсюда (расширенный режим)
    bool active = false;

    uint32_t Mask() const { return vramSize - 1; }
    uint8_t& Vram(uint32_t a);

    void WriteGr(uint8_t index, uint8_t v);
    void BltStart();
    void BltDone();
    void BltSysByte(uint8_t v);
    void BltRow(const uint8_t* src, uint32_t row);
    uint8_t Rop(uint8_t d, uint8_t s) const;
    uint32_t Fg() const;
    uint32_t Bg() const;
    void PutPixel(uint32_t addr, uint32_t color);
    void BankAddress(uint32_t offset, uint32_t& vramOffset, bool& valid) const;
    void ExpandWrite(uint32_t addr, uint8_t v, int bytesPerPixel);
    void ExpandRow(const uint8_t* bits, uint32_t dst, bool fromVram, uint32_t srcAddr, bool repeat = false);
    uint32_t Shifted(uint32_t addr) const;
};
