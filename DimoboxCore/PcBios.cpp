#include "PcBios.h"
#include "PcMachine.h"
#include "PcVideoLimits.h"
#include "PcFont.h"
#include "Lang.h"
#include "PcGui.h"
#include "SoundDevice.h"
#include "PcVolume.h"
#include "X86Emitter.h"

static void BuildVbeRom(uint8_t* video, uint32_t vramBytes, uint16_t int10);

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <thread>
#include <vector>


// Регистры процессора внутри обработчиков BIOS
#define AL c.Reg8(0)
#define CL c.Reg8(1)
#define DL c.Reg8(2)
#define BL c.Reg8(3)
#define AH c.Reg8(4)
#define CH c.Reg8(5)
#define DH c.Reg8(6)
#define BH c.Reg8(7)


namespace
{

    const uint32_t RomBase = 0xF0000;

    // клавиатура: обычный, Shift, Ctrl, Alt для скан-кодов 00..58h
    const uint16_t KeyTable[0x59][4] =
    {
        { 0, 0, 0, 0 },
        { 0x011B, 0x011B, 0x011B, 0x0100 },
        { 0x0231, 0x0221, 0, 0x7800 },
        { 0x0332, 0x0340, 0x0300, 0x7900 },
        { 0x0433, 0x0423, 0, 0x7A00 },
        { 0x0534, 0x0524, 0, 0x7B00 },
        { 0x0635, 0x0625, 0, 0x7C00 },
        { 0x0736, 0x075E, 0x071E, 0x7D00 },
        { 0x0837, 0x0826, 0, 0x7E00 },
        { 0x0938, 0x092A, 0, 0x7F00 },
        { 0x0A39, 0x0A28, 0, 0x8000 },
        { 0x0B30, 0x0B29, 0, 0x8100 },
        { 0x0C2D, 0x0C5F, 0x0C1F, 0x8200 },
        { 0x0D3D, 0x0D2B, 0, 0x8300 },
        { 0x0E08, 0x0E08, 0x0E7F, 0x0E00 },
        { 0x0F09, 0x0F00, 0x9400, 0xA500 },
        { 0x1071, 0x1051, 0x1011, 0x1000 },
        { 0x1177, 0x1157, 0x1117, 0x1100 },
        { 0x1265, 0x1245, 0x1205, 0x1200 },
        { 0x1372, 0x1352, 0x1312, 0x1300 },
        { 0x1474, 0x1454, 0x1414, 0x1400 },
        { 0x1579, 0x1559, 0x1519, 0x1500 },
        { 0x1675, 0x1655, 0x1615, 0x1600 },
        { 0x1769, 0x1749, 0x1709, 0x1700 },
        { 0x186F, 0x184F, 0x180F, 0x1800 },
        { 0x1970, 0x1950, 0x1910, 0x1900 },
        { 0x1A5B, 0x1A7B, 0x1A1B, 0x1A00 },
        { 0x1B5D, 0x1B7D, 0x1B1D, 0x1B00 },
        { 0x1C0D, 0x1C0D, 0x1C0A, 0x1C00 },
        { 0, 0, 0, 0 },
        { 0x1E61, 0x1E41, 0x1E01, 0x1E00 },
        { 0x1F73, 0x1F53, 0x1F13, 0x1F00 },
        { 0x2064, 0x2044, 0x2004, 0x2000 },
        { 0x2166, 0x2146, 0x2106, 0x2100 },
        { 0x2267, 0x2247, 0x2207, 0x2200 },
        { 0x2368, 0x2348, 0x2308, 0x2300 },
        { 0x246A, 0x244A, 0x240A, 0x2400 },
        { 0x256B, 0x254B, 0x250B, 0x2500 },
        { 0x266C, 0x264C, 0x260C, 0x2600 },
        { 0x273B, 0x273A, 0, 0x2700 },
        { 0x2827, 0x2822, 0, 0x2800 },
        { 0x2960, 0x297E, 0, 0x2900 },
        { 0, 0, 0, 0 },
        { 0x2B5C, 0x2B7C, 0x2B1C, 0x2B00 },
        { 0x2C7A, 0x2C5A, 0x2C1A, 0x2C00 },
        { 0x2D78, 0x2D58, 0x2D18, 0x2D00 },
        { 0x2E63, 0x2E43, 0x2E03, 0x2E00 },
        { 0x2F76, 0x2F56, 0x2F16, 0x2F00 },
        { 0x3062, 0x3042, 0x3002, 0x3000 },
        { 0x316E, 0x314E, 0x310E, 0x3100 },
        { 0x326D, 0x324D, 0x320D, 0x3200 },
        { 0x332C, 0x333C, 0, 0x3300 },
        { 0x342E, 0x343E, 0, 0x3400 },
        { 0x352F, 0x353F, 0, 0x3500 },
        { 0, 0, 0, 0 },
        { 0x372A, 0x372A, 0x9600, 0x3700 },
        { 0, 0, 0, 0 },
        { 0x3920, 0x3920, 0x3920, 0x3920 },
        { 0, 0, 0, 0 },
        { 0x3B00, 0x5400, 0x5E00, 0x6800 },
        { 0x3C00, 0x5500, 0x5F00, 0x6900 },
        { 0x3D00, 0x5600, 0x6000, 0x6A00 },
        { 0x3E00, 0x5700, 0x6100, 0x6B00 },
        { 0x3F00, 0x5800, 0x6200, 0x6C00 },
        { 0x4000, 0x5900, 0x6300, 0x6D00 },
        { 0x4100, 0x5A00, 0x6400, 0x6E00 },
        { 0x4200, 0x5B00, 0x6500, 0x6F00 },
        { 0x4300, 0x5C00, 0x6600, 0x7000 },
        { 0x4400, 0x5D00, 0x6700, 0x7100 },
        { 0, 0, 0, 0 },
        { 0, 0, 0, 0 },
        { 0x4700, 0x4737, 0x7700, 0 },
        { 0x4800, 0x4838, 0x8D00, 0 },
        { 0x4900, 0x4939, 0x8400, 0 },
        { 0x4A2D, 0x4A2D, 0x8E00, 0x4A00 },
        { 0x4B00, 0x4B34, 0x7300, 0 },
        { 0x4C00, 0x4C35, 0x8F00, 0 },
        { 0x4D00, 0x4D36, 0x7400, 0 },
        { 0x4E2B, 0x4E2B, 0x9000, 0x4E00 },
        { 0x4F00, 0x4F31, 0x7500, 0 },
        { 0x5000, 0x5032, 0x9100, 0 },
        { 0x5100, 0x5133, 0x7600, 0 },
        { 0x5200, 0x5230, 0x9200, 0 },
        { 0x5300, 0x532E, 0x9300, 0 },
        { 0, 0, 0, 0 },
        { 0, 0, 0, 0 },
        { 0x565C, 0x567C, 0, 0 },
        { 0x8500, 0x8700, 0x8900, 0x8B00 },
        { 0x8600, 0x8800, 0x8A00, 0x8C00 },
    };


    // серые клавиши (префикс E0): обычный, Ctrl, Alt
    struct GrayKey
    {
        uint8_t scan;
        uint16_t normal;
        uint16_t ctrl;
        uint16_t alt;
    };

    const GrayKey GrayKeys[] =
    {
        { 0x47, 0x47E0, 0x77E0, 0x9700 },
        { 0x48, 0x48E0, 0x8DE0, 0x9800 },
        { 0x49, 0x49E0, 0x84E0, 0x9900 },
        { 0x4B, 0x4BE0, 0x73E0, 0x9B00 },
        { 0x4D, 0x4DE0, 0x74E0, 0x9D00 },
        { 0x4F, 0x4FE0, 0x75E0, 0x9F00 },
        { 0x50, 0x50E0, 0x91E0, 0xA000 },
        { 0x51, 0x51E0, 0x76E0, 0xA100 },
        { 0x52, 0x52E0, 0x92E0, 0xA200 },
        { 0x53, 0x53E0, 0x93E0, 0xA300 },
        { 0x1C, 0xE00D, 0xE00A, 0xA600 },
        { 0x35, 0xE02F, 0x9500, 0xA400 },
    };


    uint8_t Bcd(int value)
    {
        return (uint8_t)(((value / 10) << 4) | (value % 10));
    }


    // E820: обычная память, EBDA, ПЗУ, расширенная память
    struct MemoryRange
    {
        uint64_t base;
        uint64_t length;
        uint32_t type;
    };

}



PcCpu& PcBios::Cpu()
{
    return m.cpu;
}


// Память для видеоBIOS. В режиме V86 (окно DOS в Windows 9x) первый мегабайт у каждой DOS-машины свой: текстовая
// видеопамять и данные BIOS — по линейным адресам через таблицы страниц. Исключение страницы гостю не отдаём:
// VDD Windows эмулирует инструкцию, на которой случился #PF, а нашу ловушку BIOS он разобрать не может (загрузка
// зависает). Страницы нет — пишем по физическому адресу, как раньше
uint8_t PcBios::Mem8(uint32_t a)
{
    PcCpu& c = Cpu();

    if (c.V86())
    {
        uint32_t cr2 = c.cr2;

        try
        {
            return c.ReadLin8(a);
        }
        catch (const PcFault&)
        {
            c.cr2 = cr2;
        }
    }

    return m.ram[a];
}

void PcBios::SetMem8(uint32_t a, uint8_t v)
{
    PcCpu& c = Cpu();

    if (c.V86() && a >= 0xA0000 && a < 0xC0000)
    {
        v86VideoWrites.push_back({ a, v });
        return;
    }

    if (c.V86())
    {
        uint32_t cr2 = c.cr2;

        try
        {
            c.WriteLin8(a, v);
            return;
        }
        catch (const PcFault&)
        {
            c.cr2 = cr2;
        }
    }

    m.ram[a] = v;
}


void PcBios::RunV86VideoWrites()
{
    if (v86VideoWrites.empty() && !v86VideoFill.words)
    {
        return;
    }

    PcCpu& c = Cpu();
    constexpr uint16_t codeBase = 0x3000;
    constexpr uint16_t codeLimit = 0xA000;

    std::vector<uint8_t> code;
    code.reserve(24 + v86VideoWrites.size() * 5);

    code.insert(code.end(), { 0x9C, 0x60, 0x1E, 0x06 });              // pushf, pusha, push ds/es

    if (v86VideoFill.words)
    {
        uint16_t segment = (uint16_t)((v86VideoFill.address >> 16) << 12);
        uint16_t offset = (uint16_t)v86VideoFill.address;
        code.insert(code.end(), { 0xB8, (uint8_t)segment, (uint8_t)(segment >> 8), 0x8E, 0xC0 }); // mov es, segment
        code.insert(code.end(), { 0xBF, (uint8_t)offset, (uint8_t)(offset >> 8) });              // mov di, offset
        code.insert(code.end(), { 0xB9, (uint8_t)v86VideoFill.words, (uint8_t)(v86VideoFill.words >> 8) }); // mov cx, words
        code.insert(code.end(), { 0xB8, (uint8_t)v86VideoFill.value, (uint8_t)(v86VideoFill.value >> 8), 0xF3, 0xAB }); // rep stosw
    }

    uint16_t count = (uint16_t)std::min<size_t>(v86VideoWrites.size(), 0xFFFF);

    size_t dataOffsetPatch = 0;
    if (count)
    {
        code.insert(code.end(), { 0x0E, 0x1F });                      // push cs / pop ds
        code.push_back(0xBE);                                        // mov si, таблица записей
        dataOffsetPatch = code.size();
        code.insert(code.end(), { 0, 0 });
        code.push_back(0xB9);                                        // mov cx, число записей
        code.push_back((uint8_t)count);
        code.push_back((uint8_t)(count >> 8));

        size_t loop = code.size();
        code.insert(code.end(), { 0xAD, 0x8E, 0xC0, 0xAD, 0x8B, 0xF8, 0xAC, 0x26, 0x88, 0x05, 0xE2, 0 });
        code.back() = (uint8_t)(int8_t)((int)loop - (int)code.size());
    }

    // без ловушки 0F FF: её перехватывает VDD Win9x и загрузка висит (HANDOFF сессии 12-13);
    // возврат в гостевой код — только jmp far
    code.insert(code.end(), { 0x07, 0x1F, 0x61, 0x9D, 0xEA }); // restore, jmp far
    uint16_t returnIp = (uint16_t)c.eip;
    uint16_t returnCs = c.seg[PcCpu::CS].sel;
    code.push_back((uint8_t)returnIp);
    code.push_back((uint8_t)(returnIp >> 8));
    code.push_back((uint8_t)returnCs);
    code.push_back((uint8_t)(returnCs >> 8));

    if (count)
    {
        uint16_t dataOffset = (uint16_t)(codeBase + code.size());
        code[dataOffsetPatch] = (uint8_t)dataOffset;
        code[dataOffsetPatch + 1] = (uint8_t)(dataOffset >> 8);
    }

    for (size_t i = 0; i < count; i++)
    {
        const V86VideoWrite& write = v86VideoWrites[i];
        uint16_t segment = (uint16_t)((write.address >> 16) << 12);
        uint16_t offset = (uint16_t)write.address;
        code.push_back((uint8_t)segment);
        code.push_back((uint8_t)(segment >> 8));
        code.push_back((uint8_t)offset);
        code.push_back((uint8_t)(offset >> 8));
        code.push_back(write.value);
    }

    if (code.size() > codeLimit - codeBase)
    {
        // Слишком большой запрос оставляем по старому пути, не повреждая ПЗУ.
        for (const V86VideoWrite& write : v86VideoWrites)
        {
            m.ram[write.address] = write.value;
        }

        v86VideoWrites.clear();
        return;
    }

    std::memcpy(m.ram + RomBase + codeBase, code.data(), code.size());
    c.eip = codeBase;
    v86VideoWrites.clear();
    v86VideoFill = {};
}

uint8_t PcBios::Bda8(uint32_t offset) { return Mem8(0x400 + offset); }

uint16_t PcBios::Bda16(uint32_t offset)
{
    return (uint16_t)(Mem8(0x400 + offset) | (Mem8(0x400 + offset + 1) << 8));
}

uint32_t PcBios::Bda32(uint32_t offset)
{
    uint32_t v;
    std::memcpy(&v, m.ram + 0x400 + offset, 4);
    return v;
}

void PcBios::SetBda8(uint32_t offset, uint8_t v) { SetMem8(0x400 + offset, v); }

void PcBios::SetBda16(uint32_t offset, uint16_t v) { SetMem8(0x400 + offset, (uint8_t)v); SetMem8(0x401 + offset, (uint8_t)(v >> 8)); }

void PcBios::SetBda32(uint32_t offset, uint32_t v) { std::memcpy(m.ram + 0x400 + offset, &v, 4); }


void PcBios::SetCarry(bool on)
{
    PcCpu& c = Cpu();

    c.SetStackedFlag(PcCpu::FlagCF, on);
    c.SetFlag(PcCpu::FlagCF, on);
}


void PcBios::SetZero(bool on)
{
    PcCpu& c = Cpu();

    c.SetStackedFlag(PcCpu::FlagZF, on);
    c.SetFlag(PcCpu::FlagZF, on);
}



// ============================================================
// ПЗУ, векторы, область данных
// ============================================================

void PcBios::BuildRom()
{
    uint8_t* rom = m.ram + RomBase;

    std::memset(rom, 0, 0x10000);

    // заглушки векторов: по 16 байт на вектор
    for (int v = 0; v < 256; v++)
    {
        uint8_t* s = rom + StubBase + v * 16;

        s[0] = 0xCF;    // IRET по умолчанию
    }

    auto stub = [&](int v, std::initializer_list<uint8_t> code)
    {
        uint8_t* s = rom + StubBase + v * 16;
        int i = 0;

        for (uint8_t b : code)
        {
            s[i++] = b;
        }
    };

    // сервисы BIOS: STI; ловушка 0F FF nn; IRET
    // 20h и 21h — сервисы программ оболочки Dimobox Core (DOS их потом заменит своими)
    const int services[] = { 0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17, 0x18, 0x19, 0x1A, 0x20, 0x21 };

    for (int v : services)
    {
        stub(v, { 0xFB, 0x0F, 0xFF, (uint8_t)v, 0xCF });
    }

    // IRQ0: счётчик тиков, INT 1Ch, EOI
    stub(0x08, { 0x0F, 0xFF, 0x08, 0xCD, 0x1C, 0x50, 0xB0, 0x20, 0xE6, 0x20, 0x58, 0xCF });

    // IRQ1: IN AL,60h; обработка скан-кода; EOI
    stub(0x09, { 0x50, 0xE4, 0x60, 0x0F, 0xFF, 0x09, 0xB0, 0x20, 0xE6, 0x20, 0x58, 0xCF });

    // IRQ2..7: только EOI ведущему
    for (int v = 0x0A; v <= 0x0F; v++)
    {
        stub(v, { 0x50, 0xB0, 0x20, 0xE6, 0x20, 0x58, 0xCF });
    }

    // IRQ8 (RTC): прочитать регистр C, EOI обоим
    stub(0x70, { 0x50, 0xB0, 0x0C, 0xE6, 0x70, 0xE4, 0x71, 0xB0, 0x20, 0xE6, 0xA0, 0xE6, 0x20, 0x58, 0xCF });

    for (int v = 0x71; v <= 0x77; v++)
    {
        stub(v, { 0x50, 0xB0, 0x20, 0xE6, 0xA0, 0xE6, 0x20, 0x58, 0xCF });
    }

    // IRQ14: флаг «диск готов» в BDA
    stub(0x76, { 0x0F, 0xFF, 0x76, 0x50, 0xB0, 0x20, 0xE6, 0xA0, 0xE6, 0x20, 0x58, 0xCF });

    // IRQ12 (мышь): пакет из 3 байт -> дальний вызов обработчика драйвера (INT 15h C207h)
    {
        const uint8_t code[] =
        {
            0x60,                       // pusha
            0x1E,                       // push ds
            0x0F, 0xFF, 0x74,           // HLE: байт мыши; AX=1 — пакет готов, DS=EBDA, BX/CX/DX
            0x85, 0xC0,                 // test ax, ax
            0x74, 0x0C,                 // jz done
            0x53, 0x51, 0x52, 0x6A, 0x00,   // push состояние, X, Y, 0
            0xFF, 0x1E, 0x22, 0x00,     // call far [0022h]
            0x83, 0xC4, 0x08,           // add sp, 8
            0xB0, 0x20, 0xE6, 0xA0, 0xE6, 0x20,     // done: EOI обоим
            0x1F,                       // pop ds
            0x61,                       // popa
            0xCF,                       // iret
        };

        std::memcpy(rom + MouseStub, code, sizeof(code));
    }

    // цикл экранов BIOS и оболочки: STI; ловушка F1h; JMP назад
    {
        const uint8_t code[] = { 0xFB, 0x0F, 0xFF, 0xF1, 0xEB, 0xFA };

        std::memcpy(rom + AppletLoop, code, sizeof(code));
    }

    // ожидание загрузочного диска: STI; ловушка 18h; JMP назад
    {
        uint8_t* s = rom + IdleLoop;
        const uint8_t code[] = { 0xFB, 0x0F, 0xFF, 0x18, 0xEB, 0xFA };

        std::memcpy(s, code, sizeof(code));
    }

    // шрифты
    std::memcpy(rom + Font8, PcFont(8), 256 * 8);
    std::memcpy(rom + Font16, PcFont(16), 256 * 16);
    std::memcpy(rom + Font14, PcFont(14), 256 * 14);

    // таблица параметров дискеты 1.44 МБ (INT 1Eh)
    {
        const uint8_t table[11] = { 0xDF, 0x02, 0x25, 0x02, 0x12, 0x1B, 0xFF, 0x6C, 0xF6, 0x0F, 0x08 };

        std::memcpy(rom + FloppyTable, table, sizeof(table));
    }

    // таблица конфигурации (INT 15h AH=C0h): AT, второй PIC, RTC, EBDA
    {
        const uint8_t table[10] = { 0x08, 0x00, 0xFC, 0x01, 0x00, 0x74, 0x00, 0x00, 0x00, 0x00 };

        std::memcpy(rom + ConfigTable, table, sizeof(table));
    }

    // параметры жёстких дисков (INT 41h / 46h)
    for (int d = 0; d < 2; d++)
    {
        uint8_t* t = rom + (d == 0 ? DiskParams0 : DiskParams1);

        PcDisk* disk = BiosHdd(d);
        if (!disk)
        {
            continue;
        }

        uint16_t cyl = (uint16_t)disk->cylinders;

        t[0] = (uint8_t)cyl;
        t[1] = (uint8_t)(cyl >> 8);
        t[2] = (uint8_t)disk->heads;
        t[5] = 0xFF;
        t[6] = 0xFF;
        t[8] = disk->heads > 8 ? 0x08 : 0x00;
        t[12] = (uint8_t)cyl;
        t[13] = (uint8_t)(cyl >> 8);
        t[14] = (uint8_t)disk->sectorsPerTrack;
    }

    // таблица возможностей видео (INT 10h AH=1Bh): режимы 0..7, 0Dh..13h
    {
        const uint8_t table[16] = { 0xFF, 0xE0, 0x0F, 0, 0, 0, 0, 0x07, 0x02, 0x08, 0xE7, 0x0C, 0, 0, 0, 0 };

        std::memcpy(rom + VideoInfo, table, sizeof(table));
    }

    // вектор сброса F000:FFF0 -> F000:E05B (ловушка перезагрузки)
    {
        const uint8_t reset[5] = { 0xEA, 0x5B, 0xE0, 0x00, 0xF0 };
        const uint8_t warm[6] = { 0x0F, 0xFF, 0xFE, 0xF4, 0xEB, 0xFD };

        std::memcpy(rom + 0xFFF0, reset, sizeof(reset));
        std::memcpy(rom + 0xE05B, warm, sizeof(warm));


        rom[0xFFFE] = 0xFC;

        // дата BIOS: без неё Windows 2000/XP считают ACPI «слишком старым» и ставят HAL без ACPI (чёрный экран: «requires an MPS system»)
        std::memcpy(rom + 0xFFF5, "06/15/10", 8);
    }

    // строка BIOS для программ, которые её ищут
    const char* banner = "Dimobox PC BIOS 2.0 (c) DimoboxCore";

    std::memcpy(rom + 0xE000, banner, std::strlen(banner));

    // пустая область адаптеров C0000..EFFFF читается как FF
    std::memset(m.ram + 0xC0000, 0xFF, 0x30000);

    // ПЗУ видеокарты в C0000 (32 КБ), как у настоящей VGA: сигнатура 55 AA, «IBM» в 1Eh и вход INT 10h в C000:0100
    // (переход в обработчик BIOS). Без него Windows 9x считает C0000 свободной памятью (кладёт туда свой код),
    // а VDD не отдаёт системной машине видеокарту: драйвер рисует «в пустоту», экран после логотипа чёрный.
    uint8_t* video = m.ram + 0xC0000;

    std::memset(video, 0, 0x8000);
    video[0] = 0x55;
    video[1] = 0xAA;
    video[2] = 0x40;
    video[3] = 0xCB;                // инициализация: RETF
    std::memcpy(video + 0x1E, "IBM", 3);

    const char* videoName = "Dimobox VGA BIOS (VGA, VESA 2.0)";

    std::memcpy(video + 0x40, videoName, std::strlen(videoName));

    uint16_t int10 = (uint16_t)(StubBase + 0x10 * 16);

    video[0x100] = 0xEA;            // JMP FAR F000:обработчик INT 10h (если код VBE не собрался)
    video[0x101] = (uint8_t)int10;
    video[0x102] = (uint8_t)(int10 >> 8);
    video[0x103] = 0x00;
    video[0x104] = 0xF0;

    // VBE 4F00..4F03 настоящим кодом (для программного эмулятора x86 в Windows 7/8/10), остальное — в BIOS
    BuildVbeRom(video, m.pci.vramBytes, int10);

    uint8_t sum = 0;

    for (int i = 0; i < 0x7FFF; i++)
    {
        sum = (uint8_t)(sum + video[i]);
    }

    video[0x7FFF] = (uint8_t)(0x100 - sum);
}


void PcBios::BuildVectors()
{
    for (int v = 0; v < 256; v++)
    {
        uint16_t off = (uint16_t)(StubBase + v * 16);
        uint16_t segment = 0xF000;

        // все векторы ведут на IRET, как у SeaBIOS: WIN.COM Windows 9x вызывает INT 68h (есть ли отладчик)
        // без проверки вектора, и нулевой вектор уводил его в таблицу векторов. 79h — ноль по традиции
        if (v == 0x79)
        {
            off = 0;
            segment = 0;
        }

        m.ram[v * 4 + 0] = (uint8_t)off;
        m.ram[v * 4 + 1] = (uint8_t)(off >> 8);
        m.ram[v * 4 + 2] = (uint8_t)segment;
        m.ram[v * 4 + 3] = (uint8_t)(segment >> 8);
    }

    auto set = [&](int v, uint16_t off)
    {
        m.ram[v * 4 + 0] = (uint8_t)off;
        m.ram[v * 4 + 1] = (uint8_t)(off >> 8);
        m.ram[v * 4 + 2] = 0x00;
        m.ram[v * 4 + 3] = 0xF0;
    };

    set(0x74, MouseStub);
    set(0x1D, VideoParams);

    // INT 10h — через ПЗУ видеокарты (C000:0100), как на настоящем PC
    m.ram[0x10 * 4 + 0] = 0x00;
    m.ram[0x10 * 4 + 1] = 0x01;
    m.ram[0x10 * 4 + 2] = 0x00;
    m.ram[0x10 * 4 + 3] = 0xC0;
    set(0x1E, FloppyTable);
    set(0x1F, (uint16_t)(Font8 + 128 * 8));
    set(0x41, DiskParams0);
    set(0x43, Font8);
    set(0x46, DiskParams1);
}


void PcBios::BuildDataArea()
{
    std::memset(m.ram + 0x400, 0, 0x100);

    int floppies = m.floppy[1].IsOpen() ? 2 : 1;
    int disks = 0;

    while (disks < 10 && BiosHdd(disks))
    {
        disks++;
    }

    // оборудование: дисководы, 80x25 цвет и COM1.
    SetBda16(0x00, 0x3F8);
    SetBda16(0x02, m.config.modem ? 0x2F8 : 0);
    SetBda16(0x10, (uint16_t)((m.config.modem ? 0x0400 : 0x0200) | 0x0001 | 0x0002 | 0x0004 | 0x0020 | ((floppies - 1) << 6)));
    SetBda16(0x13, 639);
    SetBda16(0x0E, 0x9FC0);

    SetBda16(0x1A, 0x1E);
    SetBda16(0x1C, 0x1E);
    SetBda16(0x80, 0x1E);
    SetBda16(0x82, 0x3E);

    SetBda8(0x75, (uint8_t)disks);
    SetBda8(0x96, 0x10);

    // Num Lock при старте — настройка Setup
    SetBda8(0x17, m.config.numLock ? 0x20 : 0x00);

    // EBDA: 1 КБ в конце обычной памяти
    std::memset(m.ram + 0x9FC00, 0, 0x400);
    m.ram[0x9FC00] = 1;

    // тики от полуночи по часам хоста
    std::time_t now = m.GuestTime();
    std::tm local = {};

    localtime_s(&local, &now);

    double seconds = local.tm_hour * 3600.0 + local.tm_min * 60.0 + local.tm_sec;

    SetBda32(0x6C, (uint32_t)(seconds * 18.2065));

    // состояние носителей дискет: 1.44 МБ
    SetBda8(0x90, 0x17);
    SetBda8(0x91, 0x17);
}


void PcBios::Post()
{
    BuildRom();
    BuildVectors();
    BuildDataArea();

    // ACPI и APIC в режиме «виртуального провода»: 8259 через LINT0, NMI через LINT1
    if (m.config.acpi)
    {
        BuildAcpiTables(m);

        m.lapic.Write(0x350, 0x700);
        m.lapic.Write(0x360, 0x400);
    }

    SetVideoMode(3, true);

    Print("Dimobox PC BIOS 2.0\r\n", 0x0F);
    Print("x86 processor (P6 class: PAE, SYSENTER, FXSR, x87 FPU)\r\n\r\n", 0x07);

    Print("Memory test: " + std::to_string(m.TotalRam() / 1024) + " KB OK\r\n", 0x07);

    for (int d = 0; d < 2; d++)
    {
        if (m.floppy[d].IsOpen())
        {
            Print(std::string("Floppy ") + (char)('A' + d) + ":  " +
                std::to_string(m.floppy[d].sectors / 2) + " KB image\r\n", 0x07);
        }
    }

    if (!m.floppy[0].IsOpen())
    {
        Print("Floppy A:  empty\r\n", 0x07);
    }

    for (int d = 0; d < 2; d++)
    {
        if (m.hdd[d].IsOpen())
        {
            Print(std::string("Hard disk ") + (char)('C' + d) + ": " +
                std::to_string(m.hdd[d].sectors / 2048) + " MB (CHS " +
                std::to_string(m.hdd[d].cylinders) + "/" + std::to_string(m.hdd[d].heads) + "/" +
                std::to_string(m.hdd[d].sectorsPerTrack) + ")\r\n", 0x07);
        }
    }

    if (m.usbDisk.IsOpen())
    {
        Print("USB flash: " + std::to_string(m.usbDisk.sectors / 2048) + " MB" +
            (m.usbDisk.volatileWrites ? " (read-only)" : "") + "\r\n", 0x07);
    }

    if (m.cdrom.IsOpen())
    {
        std::string name = m.cdrom.path;
        size_t slash = name.find_last_of("\\/");

        if (slash != std::string::npos)
        {
            name = name.substr(slash + 1);
        }

        Print("CD-ROM:     " + name + " (" + std::to_string(m.cdrom.sectors * 2048 / (1024 * 1024)) + " MB)\r\n", 0x07);
    }
    else
    {
        Print("CD-ROM:     empty\r\n", 0x07);
    }

    Print("Mouse:      PS/2\r\n", 0x07);

    Print("\r\n", 0x07);
}


void PcBios::StartBoot(uint8_t drive, const std::string& name)
{
    PcCpu& c = Cpu();

    Print("Booting from " + name + "...\r\n", 0x0E);

    c.LoadSegReal(PcCpu::CS, 0);
    c.LoadSegReal(PcCpu::DS, 0);
    c.LoadSegReal(PcCpu::ES, 0);
    c.LoadSegReal(PcCpu::SS, 0);
    c.LoadSegReal(PcCpu::FS, 0);
    c.LoadSegReal(PcCpu::GS, 0);

    for (uint32_t& x : c.r)
    {
        x = 0;
    }

    c.r[PcCpu::ESP] = 0x7C00;
    c.r[PcCpu::EDX] = drive;
    c.eip = 0x7C00;
    c.eflags = 0x202;
    c.halted = false;

    m.status = "Booting from " + name;
}


bool PcBios::BootCd()
{
    PcCdrom& cd = m.cdrom;

    if (!cd.IsOpen())
    {
        return false;
    }

    std::vector<uint8_t> s(2048);

    // том загрузки El Torito — сектор 17
    if (!cd.Read(17, 1, s.data()) || s[0] != 0 || std::memcmp(&s[1], "CD001", 5) != 0 ||
        std::memcmp(&s[7], "EL TORITO SPECIFICATION", 23) != 0)
    {
        Print("CD-ROM: the disc is not bootable\r\n", 0x07);
        return false;
    }

    uint32_t catalog = s[0x47] | (s[0x48] << 8) | (s[0x49] << 16) | ((uint32_t)s[0x4A] << 24);

    if (!cd.Read(catalog, 1, s.data()) || s[0] != 1 || s[0x1E] != 0x55 || s[0x1F] != 0xAA || s[32] != 0x88)
    {
        Print("CD-ROM: bad boot catalog\r\n", 0x07);
        return false;
    }

    const uint8_t* entry = &s[32];

    elTorito.media = entry[1] & 0x0F;
    elTorito.loadSegment = (uint16_t)(entry[2] | (entry[3] << 8));
    elTorito.count = (uint16_t)(entry[6] | (entry[7] << 8));
    elTorito.rba = entry[8] | (entry[9] << 8) | (entry[10] << 16) | ((uint32_t)entry[11] << 24);

    if (elTorito.loadSegment == 0)
    {
        elTorito.loadSegment = 0x07C0;
    }

    if (elTorito.media == 0)
    {
        // без эмуляции: count виртуальных секторов по 512 байт в load segment
        uint32_t count = elTorito.count ? elTorito.count : 4;
        uint32_t bytes = count * 512;
        uint32_t blocks = (bytes + 2047) / 2048;

        std::vector<uint8_t> image((size_t)blocks * 2048);

        if (!cd.Read(elTorito.rba, blocks, image.data()))
        {
            return false;
        }

        uint32_t target = (uint32_t)elTorito.loadSegment << 4;

        if (target + bytes > 0xA0000)
        {
            return false;
        }

        std::memcpy(m.ram + target, image.data(), bytes);
        m.CodeWritten(target, bytes);

        elTorito.active = true;

        StartBoot(CdDrive, "CD-ROM");

        PcCpu& c = Cpu();

        if (elTorito.loadSegment != 0x07C0)
        {
            c.LoadSegReal(PcCpu::CS, elTorito.loadSegment);
            c.eip = 0;
        }

        return true;
    }

    if (elTorito.media >= 1 && elTorito.media <= 3)
    {
        // эмуляция дискеты: образ внутри ISO становится диском A:
        static const uint64_t sizes[4] = { 0, 1228800, 1474560, 2949120 };

        if (!m.bootFloppy.OpenRegion(cd.path, (uint64_t)elTorito.rba * 2048, sizes[elTorito.media], true))
        {
            return false;
        }

        uint8_t sector[512];

        if (!m.bootFloppy.Read(0, 1, sector))
        {
            return false;
        }

        std::memcpy(m.ram + 0x7C00, sector, 512);
        m.CodeWritten(0x7C00, 512);

        elTorito.active = true;

        StartBoot(0x00, "CD-ROM (floppy emulation)");
        return true;
    }

    Print("CD-ROM: hard disk emulation is not supported\r\n", 0x07);
    return false;
}


bool PcBios::Boot(int from)
{
    uint8_t sector[512];

    elTorito = ElTorito();

    // порядок устройств из Setup (Boot option #1..#3)
    std::string setup[3];

    m.config.BootSequence(setup);

    // USB-флешка телефона — сразу после жёсткого диска (пустой новый диск пропускается, и установщик с флешки
    // стартует сам, а после установки грузится уже жёсткий диск) или первой, если так выбрано в настройках машины
    std::string order[4];
    int count = 0;

    if (m.config.usbBootFirst)
    {
        order[count++] = "usb";
    }

    for (const std::string& d : setup)
    {
        order[count++] = d;

        if (d == "hdd" && !m.config.usbBootFirst)
        {
            order[count++] = "usb";
        }
    }

    usbFirst = false;

    if (from == 0)
    {
        secureViolation.clear();

        // Windows 9x на C: — Logo=0 при любом порядке загрузки (в том числе через меню загрузочного CD)
        Win9xLogoFix();
    }

    for (int i = from; i < count; i++)
    {
        const std::string& d = order[i];

        bootNext = i + 1;

        // Secure Boot: незарегистрированный загрузчик пропускается
        if (!Trusted(d))
        {
            continue;
        }

        if (d == "floppy")
        {
            if (m.floppy[0].IsOpen() && m.floppy[0].Read(0, 1, sector))
            {
                std::memcpy(m.ram + 0x7C00, sector, 512);
                m.CodeWritten(0x7C00, 512);

                StartBoot(0x00, "floppy A:");
                return true;
            }
        }
        else if (d == "hdd")
        {
            PcDisk* bootDisk = BiosHdd(0);
            if (bootDisk && bootDisk->Read(0, 1, sector) && sector[510] == 0x55 && sector[511] == 0xAA)
            {
                std::memcpy(m.ram + 0x7C00, sector, 512);
                m.CodeWritten(0x7C00, 512);

                StartBoot(0x80, "hard disk C:");
                return true;
            }
        }
        else if (d == "usb")
        {
            if (m.usbDisk.IsOpen() && m.usbDisk.Read(0, 1, sector) && sector[510] == 0x55 && sector[511] == 0xAA)
            {
                usbFirst = true;

                std::memcpy(m.ram + 0x7C00, sector, 512);
                m.CodeWritten(0x7C00, 512);

                StartBoot(0x80, "USB flash drive");
                return true;
            }
        }
        else if (d == "cd" && BootCd())
        {
            return true;
        }
    }

    bootNext = 4;

    return false;
}


void PcBios::EnterIdle()
{
    m.status = "No bootable device";

    StartApplet(Applet::NoBoot);
}



// ============================================================
// Диспетчер HLE
// ============================================================

void PcBios::Hle(uint8_t vector)
{
    switch (vector)
    {
    case 0x08:
        TimerTick();
        return;

    case 0x09:
        KeyboardIrq();
        return;

    case 0xFD:
        if (pcTrace)
        {
            std::fprintf(pcTrace, "v86 video trampoline completed at %04X:%08X\n", Cpu().seg[PcCpu::CS].sel, Cpu().eip);
        }
        return;

    case 0x10:
    {
        PcCpu& c = Cpu();
        static uint32_t tracedVideoCalls = 0;
        if (pcTrace && c.V86() && tracedVideoCalls++ < 200)
        {
            std::fprintf(pcTrace, "v86 int10 ax=%04X bx=%04X cx=%04X dx=%04X at %04X:%08X\n",
                c.Reg16(PcCpu::EAX), c.Reg16(PcCpu::EBX), c.Reg16(PcCpu::ECX), c.Reg16(PcCpu::EDX), c.seg[PcCpu::CS].sel, c.eip);
        }
        v86VideoWrites.clear();
        v86VideoFill = {};
        Video();
        if (pcTrace && c.V86() && (!v86VideoWrites.empty() || v86VideoFill.words))
        {
            if (!v86VideoWrites.empty())
            {
                std::fprintf(pcTrace, "v86 video queued %u writes, first=%05X:%02X, code=%04X:3000\n",
                    (unsigned)v86VideoWrites.size(), v86VideoWrites.front().address, v86VideoWrites.front().value, c.seg[PcCpu::CS].sel);
            }
            else
            {
                std::fprintf(pcTrace, "v86 video queued fill %u words at %05X=%04X, code=%04X:3000\n",
                    v86VideoFill.words, v86VideoFill.address, v86VideoFill.value, c.seg[PcCpu::CS].sel);
            }
        }
        RunV86VideoWrites();
        return;
    }

    case 0x11:
    {
        PcCpu& c = Cpu();
        c.SetReg16(PcCpu::EAX, Bda16(0x10));
        return;
    }

    case 0x12:
    {
        PcCpu& c = Cpu();
        c.SetReg16(PcCpu::EAX, Bda16(0x13));
        return;
    }

    case 0x13:
        Disk();
        return;

    case 0x14:
    {
        // последовательных портов нет: тайм-аут
        PcCpu& c = Cpu();
        AH = 0x80;
        AL = 0;
        return;
    }

    case 0x15:
        System();
        return;

    case 0x16:
        Keyboard();
        return;

    case 0x17:
    {
        // принтера нет
        PcCpu& c = Cpu();
        AH = 0x00;
        return;
    }

    case 0x18:
        // на устройстве нет системы (пустой MBR): как настоящий BIOS, пробуем следующее
        // по порядку загрузки, а если не осталось — экран с выбором Dimobox Core / BIOS Setup
        if (bootNext < 4 && Boot(bootNext))
        {
            return;
        }

        StartApplet(Applet::NoBoot);
        return;

    case 0xF1:
        AppletTick();
        return;

    case 0x20:
    case 0x21:
        ShellService(vector);
        return;

    case 0x19:
        if (!Boot())
        {
            EnterIdle();
        }
        return;

    case 0x1A:
        Time();
        return;

    case 0x76:
        SetBda8(0x8E, 0xFF);
        return;

    case 0x74:
        MouseIrq();
        return;

    case 0xFE:
        m.RequestReset();
        return;

    default:
        return;
    }
}



// ============================================================
// INT 08h и INT 09h
// ============================================================

void PcBios::TimerTick()
{
    uint32_t ticks = Bda32(0x6C) + 1;

    if (ticks >= 0x1800B0)
    {
        ticks = 0;
        SetBda8(0x70, 1);
    }

    SetBda32(0x6C, ticks);

    // мотор дисковода
    uint8_t motor = Bda8(0x40);

    if (motor)
    {
        SetBda8(0x40, (uint8_t)(motor - 1));

        if (motor == 1)
        {
            SetBda8(0x3F, (uint8_t)(Bda8(0x3F) & 0xF0));
        }
    }
}


bool PcBios::PushKey(uint16_t key)
{
    uint16_t head = Bda16(0x1A);
    uint16_t tail = Bda16(0x1C);
    uint16_t start = Bda16(0x80);
    uint16_t end = Bda16(0x82);

    uint16_t next = (uint16_t)(tail + 2);

    if (next >= end)
    {
        next = start;
    }

    if (next == head)
    {
        return false;   // буфер полон
    }

    SetBda16(tail, key);
    SetBda16(0x1C, next);

    return true;
}


bool PcBios::PeekKey(uint16_t& key)
{
    uint16_t head = Bda16(0x1A);
    uint16_t tail = Bda16(0x1C);

    if (head == tail)
    {
        return false;
    }

    key = Bda16(head);

    return true;
}


void PcBios::PopKey()
{
    uint16_t head = (uint16_t)(Bda16(0x1A) + 2);

    if (head >= Bda16(0x82))
    {
        head = Bda16(0x80);
    }

    SetBda16(0x1A, head);
}


void PcBios::KeyboardIrq()
{
    PcCpu& c = Cpu();

    uint8_t code = AL;

    if (pauseSkip > 0)
    {
        pauseSkip--;
        return;
    }

    if (code == 0xE1)
    {
        pauseSkip = 5;
        return;
    }

    if (code == 0xE0)
    {
        extendedPrefix = true;
        return;
    }

    bool extended = extendedPrefix;

    extendedPrefix = false;

    bool release = (code & 0x80) != 0;
    uint8_t scan = code & 0x7F;

    uint8_t flags = Bda8(0x17);
    uint8_t flags2 = Bda8(0x18);
    uint8_t flags3 = Bda8(0x96);

    auto setBit = [](uint8_t& v, uint8_t bit, bool on)
    {
        v = on ? (uint8_t)(v | bit) : (uint8_t)(v & ~bit);
    };

    switch (scan)
    {
    case 0x2A:      // левый Shift (E0 2A — «фальшивый» Shift серых клавиш)
        if (!extended)
        {
            setBit(flags, 0x02, !release);
        }
        break;

    case 0x36:
        if (!extended)
        {
            setBit(flags, 0x01, !release);
        }
        break;

    case 0x1D:      // Ctrl
        setBit(flags, 0x04, !release || (extended ? (flags2 & 0x01) : (flags3 & 0x04)));

        if (extended)
        {
            setBit(flags3, 0x04, !release);
        }
        else
        {
            setBit(flags2, 0x01, !release);
        }
        break;

    case 0x38:      // Alt
        setBit(flags, 0x08, !release || (extended ? (flags2 & 0x02) : (flags3 & 0x08)));

        if (extended)
        {
            setBit(flags3, 0x08, !release);
        }
        else
        {
            setBit(flags2, 0x02, !release);
        }
        break;

    case 0x3A:      // Caps Lock
        if (!release && !(flags2 & 0x40))
        {
            flags ^= 0x40;
        }
        setBit(flags2, 0x40, !release);
        break;

    case 0x45:      // Num Lock
        if (!release && !(flags2 & 0x20))
        {
            flags ^= 0x20;
        }
        setBit(flags2, 0x20, !release);
        break;

    case 0x46:      // Scroll Lock
        if (!release && !(flags2 & 0x10))
        {
            flags ^= 0x10;
        }
        setBit(flags2, 0x10, !release);
        break;

    default:
    {
        if (release)
        {
            if (scan == 0x52)
            {
                flags2 &= ~0x80;
            }
            break;
        }

        bool ctrl = (flags & 0x04) != 0;
        bool alt = (flags & 0x08) != 0;
        bool shift = (flags & 0x03) != 0;

        // Ctrl+Alt+Del — перезагрузка
        if (ctrl && alt && scan == 0x53)
        {
            SetBda16(0x72, 0x1234);
            m.RequestReset();
            break;
        }

        if (scan == 0x52 && !(flags2 & 0x80))
        {
            flags ^= 0x80;
            flags2 |= 0x80;
        }

        uint16_t key = 0;

        if (extended)
        {
            for (const GrayKey& g : GrayKeys)
            {
                if (g.scan == scan)
                {
                    key = alt ? g.alt : (ctrl ? g.ctrl : g.normal);
                }
            }
        }
        else if (scan < 0x59)
        {
            const uint16_t* row = KeyTable[scan];

            if (alt)
            {
                key = row[3];
            }
            else if (ctrl)
            {
                key = row[2];
            }
            else
            {
                bool useShift = shift;

                uint8_t ascii = (uint8_t)row[0];

                if (ascii >= 'a' && ascii <= 'z' && (flags & 0x40))
                {
                    useShift = !useShift;
                }

                if (scan >= 0x47 && scan <= 0x53 && scan != 0x4A && scan != 0x4E && (flags & 0x20))
                {
                    useShift = !useShift;
                }

                key = useShift ? row[1] : row[0];
            }
        }

        if (key != 0)
        {
            PushKey(key);
        }

        break;
    }
    }

    SetBda8(0x17, flags);
    SetBda8(0x18, flags2);
    SetBda8(0x96, flags3);
}



// ============================================================
// INT 16h
// ============================================================

void PcBios::Keyboard()
{
    PcCpu& c = Cpu();

    uint8_t function = AH;

    auto convert = [&](uint16_t key) -> uint16_t
    {
        if (function >= 0x10)
        {
            return key;
        }

        // старые функции не знают кодов E0
        if ((key >> 8) == 0xE0)
        {
            uint8_t ascii = (uint8_t)key;

            return (uint16_t)(((ascii == 0x0D || ascii == 0x0A) ? 0x1C00 : 0x3500) | ascii);
        }

        if ((key & 0xFF) == 0xE0 && (key >> 8) != 0)
        {
            return (uint16_t)(key & 0xFF00);
        }

        return key;
    };

    switch (function)
    {
    case 0x00:
    case 0x10:
    {
        uint16_t key;

        if (!PeekKey(key))
        {
            c.HleWait();
            return;
        }

        PopKey();

        c.SetReg16(PcCpu::EAX, convert(key));
        return;
    }

    case 0x01:
    case 0x11:
    {
        uint16_t key;

        if (!PeekKey(key))
        {
            SetZero(true);
            return;
        }

        c.SetReg16(PcCpu::EAX, convert(key));
        SetZero(false);
        return;
    }

    case 0x02:
        AL = Bda8(0x17);
        return;

    case 0x12:
        AL = Bda8(0x17);
        AH = (uint8_t)((Bda8(0x18) & 0x73) | ((Bda8(0x96) & 0x0C) ? 0 : 0));
        return;

    case 0x03:
        return;

    case 0x05:
        AL = PushKey((uint16_t)c.Reg16(PcCpu::ECX)) ? 0 : 1;
        return;

    case 0x0A:
        c.SetReg16(PcCpu::EBX, 0x41AB);
        return;

    case 0x92:
        AH = 0x80;
        return;

    default:
        return;
    }
}



// ============================================================
// INT 1Ah
// ============================================================

void PcBios::Time()
{
    PcCpu& c = Cpu();

    if (AH == 0xB1)
    {
        PciBios();
        return;
    }

    std::time_t now = m.GuestTime();
    std::tm local = {};

    localtime_s(&local, &now);

    switch (AH)
    {
    case 0x00:
    {
        uint32_t ticks = Bda32(0x6C);

        c.SetReg16(PcCpu::ECX, (uint16_t)(ticks >> 16));
        c.SetReg16(PcCpu::EDX, (uint16_t)ticks);

        AL = Bda8(0x70);
        SetBda8(0x70, 0);
        return;
    }

    case 0x01:
        SetBda32(0x6C, ((uint32_t)c.Reg16(PcCpu::ECX) << 16) | c.Reg16(PcCpu::EDX));
        SetBda8(0x70, 0);
        return;

    case 0x02:
        CH = Bcd(local.tm_hour);
        CL = Bcd(local.tm_min);
        DH = Bcd(local.tm_sec);
        DL = 0;
        SetCarry(false);
        return;

    case 0x04:
        CH = Bcd(19 + local.tm_year / 100);
        CL = Bcd(local.tm_year % 100);
        DH = Bcd(local.tm_mon + 1);
        DL = Bcd(local.tm_mday);
        SetCarry(false);
        return;

    case 0x03:
    case 0x05:
    {
        // установка часов RTC: меняется сдвиг часов ВМ
        auto bcd = [](uint8_t v) { return (v >> 4) * 10 + (v & 0x0F); };

        if (AH == 0x03)
        {
            local.tm_hour = bcd(CH);
            local.tm_min = bcd(CL);
            local.tm_sec = bcd(DH);
        }
        else
        {
            local.tm_year = bcd(CH) * 100 + bcd(CL) - 1900;
            local.tm_mon = bcd(DH) - 1;
            local.tm_mday = bcd(DL);
        }

        local.tm_isdst = -1;

        std::time_t t = std::mktime(&local);

        if (t != (std::time_t)-1)
        {
            m.SetGuestTime(t);
        }

        SetCarry(false);
        return;
    }

    default:
        // будильника и PCI BIOS нет
        SetCarry(true);
        return;
    }
}



// ============================================================
// INT 15h
// ============================================================

void PcBios::System()
{
    PcCpu& c = Cpu();

    uint32_t extKb = m.ramSize / 1024 - 1024;

    switch (AH)
    {
    case 0x24:      // A20
        switch (AL)
        {
        case 0x00:
            m.SetA20(false);
            AH = 0;
            SetCarry(false);
            return;

        case 0x01:
            m.SetA20(true);
            AH = 0;
            SetCarry(false);
            return;

        case 0x02:
            AH = 0;
            AL = m.A20() ? 1 : 0;
            SetCarry(false);
            return;

        case 0x03:
            AH = 0;
            c.SetReg16(PcCpu::EBX, 0x0003);
            SetCarry(false);
            return;

        default:
            AH = 0x86;
            SetCarry(true);
            return;
        }

    case 0x4F:      // перехват клавиатуры: не обрабатываем
        SetCarry(true);
        return;

    case 0x86:      // ожидание CX:DX микросекунд
    {
        uint32_t us = ((uint32_t)c.Reg16(PcCpu::ECX) << 16) | c.Reg16(PcCpu::EDX);

        if (us > 100000)
        {
            us = 100000;
        }

        std::this_thread::sleep_for(std::chrono::microseconds(us));

        AH = 0;
        SetCarry(false);
        return;
    }

    case 0x87:      // копирование блока через GDT в ES:SI
    {
        uint32_t gdt = c.seg[PcCpu::ES].base + c.Reg16(PcCpu::ESI);

        auto base = [&](uint32_t desc)
        {
            return (uint32_t)c.ReadLin8(desc + 2) | ((uint32_t)c.ReadLin8(desc + 3) << 8) |
                ((uint32_t)c.ReadLin8(desc + 4) << 16) | ((uint32_t)c.ReadLin8(desc + 7) << 24);
        };

        uint32_t src = base(gdt + 0x10);
        uint32_t dst = base(gdt + 0x18);
        uint32_t bytes = (uint32_t)c.Reg16(PcCpu::ECX) * 2;

        for (uint32_t i = 0; i < bytes; i++)
        {
            c.PhysWrite8(dst + i, c.PhysRead8(src + i));
        }

        AH = 0;
        SetCarry(false);
        return;
    }

    case 0x88:      // расширенная память в КБ
        c.SetReg16(PcCpu::EAX, (uint16_t)(extKb > 0xFFFF ? 0xFFFF : extKb));
        SetCarry(false);
        return;

    case 0x90:
    case 0x91:
        AH = 0;
        SetCarry(false);
        return;

    case 0xC0:      // таблица конфигурации
        c.LoadSegReal(PcCpu::ES, 0xF000);
        c.SetReg16(PcCpu::EBX, ConfigTable);
        AH = 0;
        SetCarry(false);
        return;

    case 0xC1:      // сегмент EBDA (DOS 7 переносит её вниз и правит 40:0E)
        c.LoadSegReal(PcCpu::ES, Bda16(0x0E));
        SetCarry(false);
        return;

    case 0xC2:      // мышь PS/2
        MouseServices();
        return;

    case 0xE8:
    {
        if (AL == 0x01 || AL == 0x81)
        {
            uint32_t low = extKb > 15360 ? 15360 : extKb;
            uint32_t high = m.ramSize > 16u * 1024 * 1024 ? (m.ramSize - 16u * 1024 * 1024) / 65536 : 0;

            if (AL == 0x01)
            {
                c.SetReg16(PcCpu::EAX, (uint16_t)low);
                c.SetReg16(PcCpu::ECX, (uint16_t)low);
                c.SetReg16(PcCpu::EBX, (uint16_t)high);
                c.SetReg16(PcCpu::EDX, (uint16_t)high);
            }
            else
            {
                c.r[PcCpu::EAX] = low;
                c.r[PcCpu::ECX] = low;
                c.r[PcCpu::EBX] = high;
                c.r[PcCpu::EDX] = high;
            }

            SetCarry(false);
            return;
        }

        if (AL == 0x20 && c.r[PcCpu::EDX] == 0x534D4150)
        {
            // таблицы ACPI в конце ОЗУ (тип 3), APIC (зарезервировано), память выше 4 ГБ
            uint64_t acpiSize = m.config.acpi ? AcpiAreaSize : 0;

            std::vector<MemoryRange> ranges =
            {
                { 0x00000000, 0x0009FC00, 1 },
                { 0x0009FC00, 0x00000400, 2 },
                { 0x000E0000, 0x00020000, 2 },
                { 0x00100000, (uint64_t)m.ramSize - 0x100000 - acpiSize, 1 },
            };

            if (acpiSize)
            {
                ranges.push_back({ (uint64_t)m.ramSize - acpiSize, acpiSize, 3 });
                ranges.push_back({ 0xFEC00000, 0x1000, 2 });
                ranges.push_back({ 0xFEE00000, 0x1000, 2 });
            }

            if (m.highSize)
            {
                ranges.push_back({ 0x100000000ull, m.highSize, 1 });
            }

            uint32_t count = (uint32_t)ranges.size();
            uint32_t index = c.r[PcCpu::EBX];

            if (index >= count)
            {
                AH = 0x86;
                SetCarry(true);
                return;
            }

            uint32_t dest = c.seg[PcCpu::ES].base + (c.r[PcCpu::EDI] & 0xFFFF);
            const MemoryRange& r = ranges[index];

            c.WriteLin32(dest + 0, (uint32_t)r.base);
            c.WriteLin32(dest + 4, (uint32_t)(r.base >> 32));
            c.WriteLin32(dest + 8, (uint32_t)r.length);
            c.WriteLin32(dest + 12, (uint32_t)(r.length >> 32));
            c.WriteLin32(dest + 16, r.type);

            c.r[PcCpu::EAX] = 0x534D4150;
            c.r[PcCpu::ECX] = 20;
            c.r[PcCpu::EBX] = index + 1 < count ? index + 1 : 0;

            SetCarry(false);
            return;
        }

        AH = 0x86;
        SetCarry(true);
        return;
    }

    default:
        // APM, мышь PS/2 и прочее не поддерживаются
        AH = 0x86;
        SetCarry(true);
        return;
    }
}



// ============================================================
// INT 13h
// ============================================================

PcDisk* PcBios::DiskFor(uint8_t drive, bool& exists)
{
    exists = false;

    // загрузка с CD с эмуляцией дискеты: образ внутри ISO становится диском A:
    if (drive == 0 && m.bootFloppy.IsOpen())
    {
        exists = true;

        return &m.bootFloppy;
    }

    if (drive < 2)
    {
        exists = drive == 0 || m.floppy[1].IsOpen();

        return m.floppy[drive].IsOpen() ? &m.floppy[drive] : nullptr;
    }

    // До 10 дисков: IDE, общая папка, USB и семь целей SCSI.
    if (drive >= 0x80 && drive <= 0x89)
    {
        PcDisk* d = BiosHdd(drive - 0x80);

        exists = d != nullptr;

        return d;
    }

    return nullptr;
}


PcDisk* PcBios::BiosHdd(int n)
{
    bool usb = m.usbDisk.IsOpen();
    if (m.scsi.enabled)
    {
        PcDisk* disks[10] = {};
        int count = 0;
        if (usb && usbFirst) disks[count++] = &m.usbDisk;
        for (PcDisk& disk : m.hdd) if (disk.IsOpen()) disks[count++] = &disk;
        if (usb && !usbFirst) disks[count++] = &m.usbDisk;
        for (PcDisk& disk : m.scsiDisks) if (disk.IsOpen()) disks[count++] = &disk;
        return n >= 0 && n < count ? disks[n] : nullptr;
    }

    // как раньше: C: — 80h, общая папка — 81h; флешка — следующий свободный номер
    PcDisk* list[10] = { &m.hdd[0], &m.hdd[1], nullptr };
    int count = 2;

    if (usb && usbFirst)
    {
        // загрузка с флешки: она 80h, остальные открытые диски — следом
        list[0] = &m.usbDisk;
        count = 1;

        for (PcDisk& d : m.hdd)
        {
            if (d.IsOpen())
            {
                list[count++] = &d;
            }
        }
    }
    else if (usb)
    {
        list[m.hdd[1].IsOpen() ? 2 : 1] = &m.usbDisk;
        count = 3;
    }

    if (!usb && !m.hdd[0].IsOpen() && !m.hdd[1].IsOpen()) count = 0;
    if (n < 0 || n >= count || !list[n] || !list[n]->IsOpen())
    {
        return nullptr;
    }

    return list[n];
}


void PcBios::DiskResult(uint8_t drive, uint8_t status)
{
    PcCpu& c = Cpu();

    AH = status;

    if (pcTrace && status)
    {
        std::fprintf(pcTrace, "  -> error %02X\n", status);
    }

    if (drive & 0x80)
    {
        SetBda8(0x74, status);
    }
    else
    {
        SetBda8(0x41, status);
    }

    SetCarry(status != 0);
}


// буфер -> память гостя по страницам (одна трансляция и memcpy на страницу вместо записи по байту:
// загрузчики читают через int 13h сотни мегабайт — boot.wim Windows)
void PcBios::CopyToGuest(uint32_t linear, const uint8_t* data, size_t bytes)
{
    PcCpu& c = Cpu();

    while (bytes)
    {
        size_t chunk = std::min<size_t>(bytes, 0x1000 - (linear & 0xFFF));
        uint64_t phys = c.Translate(linear, true, false);

        m.MemWrite(phys, data, chunk);
        linear += (uint32_t)chunk;
        data += chunk;
        bytes -= chunk;
    }
}


bool PcBios::TransferSectors(PcDisk* disk, uint64_t lba, uint32_t count, uint32_t linear, bool write)
{
    PcCpu& c = Cpu();

    // Один запрос INT 13h читает до 64 КиБ за операцию с образом. При ошибке
    // дочитываем посекторно, как прежде, до первого недоступного сектора.
    if (!write && count > 1)
    {
        std::vector<uint8_t> batch(std::min(count, 128u) * 512u);
        while (count > 1)
        {
            uint32_t n = std::min(count, 128u);
            if (!disk->Read(lba, n, batch.data())) break;
            CopyToGuest(linear, batch.data(), n * 512u);
            count -= n;
            lba += n;
            linear += n * 512u;
        }
    }

    uint8_t buffer[512];

    for (uint32_t s = 0; s < count; s++)
    {
        uint32_t base = linear + s * 512;

        if (write)
        {
            for (int i = 0; i < 512; i++)
            {
                buffer[i] = c.ReadLin8(base + i);
            }

            if (!disk->Write(lba + s, 1, buffer))
            {
                return false;
            }
        }
        else
        {
            if (!disk->Read(lba + s, 1, buffer))
            {
                return false;
            }

            CopyToGuest(base, buffer, 512);
        }
    }

    return true;
}


void PcBios::DiskExtended(PcDisk* disk, uint8_t drive, uint8_t function)
{
    PcCpu& c = Cpu();

    uint32_t packet = c.seg[PcCpu::DS].base + c.Reg16(PcCpu::ESI);

    if (function == 0x48)
    {
        uint16_t size = c.ReadLin16(packet);

        if (size < 0x1A)
        {
            DiskResult(drive, 0x01);
            return;
        }

        c.WriteLin16(packet + 0, 0x1A);
        c.WriteLin16(packet + 2, 0x0002);
        c.WriteLin32(packet + 4, disk->cylinders);
        c.WriteLin32(packet + 8, disk->heads);
        c.WriteLin32(packet + 12, disk->sectorsPerTrack);
        c.WriteLin32(packet + 16, (uint32_t)disk->sectors);
        c.WriteLin32(packet + 20, (uint32_t)(disk->sectors >> 32));
        c.WriteLin16(packet + 24, 512);

        DiskResult(drive, 0x00);
        return;
    }

    uint16_t count = c.ReadLin16(packet + 2);
    uint16_t offset = c.ReadLin16(packet + 4);
    uint16_t segment = c.ReadLin16(packet + 6);
    uint64_t lba = (uint64_t)c.ReadLin32(packet + 8) | ((uint64_t)c.ReadLin32(packet + 12) << 32);

    uint32_t linear = ((uint32_t)segment << 4) + offset;

    if (segment == 0xFFFF && offset == 0xFFFF && c.ReadLin8(packet) >= 0x18)
    {
        linear = c.ReadLin32(packet + 16);
    }

    if (function == 0x44 || function == 0x47)
    {
        DiskResult(drive, lba < disk->sectors ? 0x00 : 0x04);
        return;
    }

    if (lba > disk->sectors || count > disk->sectors - lba)
    {
        c.WriteLin16(packet + 2, 0);
        DiskResult(drive, 0x04);
        return;
    }

    if (function == 0x43 && disk->readOnly)
    {
        c.WriteLin16(packet + 2, 0);
        DiskResult(drive, 0x03);
        return;
    }

    if (!TransferSectors(disk, lba, count, linear, function == 0x43))
    {
        c.WriteLin16(packet + 2, 0);
        DiskResult(drive, 0x04);
        return;
    }

    DiskResult(drive, 0x00);
}


void PcBios::CdDisk()
{
    PcCpu& c = Cpu();

    uint8_t function = AH;

    switch (function)
    {
    case 0x00:
    case 0x0D:
    case 0x10:
        DiskResult(CdDrive, 0x00);
        return;

    case 0x41:
        if (c.Reg16(PcCpu::EBX) != 0x55AA)
        {
            DiskResult(CdDrive, 0x01);
            return;
        }

        c.SetReg16(PcCpu::EBX, 0xAA55);
        c.SetReg16(PcCpu::ECX, 0x0001);
        AH = 0x21;
        SetCarry(false);
        return;

    case 0x42:      // чтение секторов по 2048 байт
    {
        uint32_t packet = c.seg[PcCpu::DS].base + c.Reg16(PcCpu::ESI);

        uint16_t count = c.ReadLin16(packet + 2);
        uint16_t offset = c.ReadLin16(packet + 4);
        uint16_t segment = c.ReadLin16(packet + 6);
        uint64_t lba = (uint64_t)c.ReadLin32(packet + 8) | ((uint64_t)c.ReadLin32(packet + 12) << 32);

        uint32_t linear = ((uint32_t)segment << 4) + offset;

        if (segment == 0xFFFF && offset == 0xFFFF && c.ReadLin8(packet) >= 0x18)
        {
            linear = c.ReadLin32(packet + 16);
        }

        std::vector<uint8_t> block(std::min<uint32_t>(count, 32) * 2048u);

        for (uint32_t i = 0; i < count; )
        {
            uint32_t n = std::min<uint32_t>(count - i, 32);
            if (lba >= m.cdrom.sectors || i >= m.cdrom.sectors - lba)
            {
                c.WriteLin16(packet + 2, (uint16_t)i);
                DiskResult(CdDrive, 0x04);
                return;
            }
            n = (uint32_t)std::min<uint64_t>(n, m.cdrom.sectors - lba - i);
            if (!m.cdrom.Read(lba + i, n, block.data()))
            {
                if (n == 1 || !m.cdrom.Read(lba + i, 1, block.data()))
                {
                    c.WriteLin16(packet + 2, (uint16_t)i);
                    DiskResult(CdDrive, 0x04);
                    return;
                }
                n = 1;
            }
            CopyToGuest(linear + i * 2048u, block.data(), n * 2048u);
            i += n;
        }

        DiskResult(CdDrive, 0x00);
        return;
    }

    case 0x44:
    case 0x47:
        DiskResult(CdDrive, 0x00);
        return;

    case 0x48:
    {
        uint32_t packet = c.seg[PcCpu::DS].base + c.Reg16(PcCpu::ESI);

        if (c.ReadLin16(packet) < 0x1A)
        {
            DiskResult(CdDrive, 0x01);
            return;
        }

        c.WriteLin16(packet + 0, 0x1A);
        c.WriteLin16(packet + 2, 0x0074);
        c.WriteLin32(packet + 4, 0xFFFFFFFF);
        c.WriteLin32(packet + 8, 0xFFFFFFFF);
        c.WriteLin32(packet + 12, 0xFFFFFFFF);
        c.WriteLin32(packet + 16, (uint32_t)m.cdrom.sectors);
        c.WriteLin32(packet + 20, 0);
        c.WriteLin16(packet + 24, 2048);

        DiskResult(CdDrive, 0x00);
        return;
    }

    case 0x4B:      // El Torito: состояние / завершение эмуляции
    {
        uint32_t packet = c.seg[PcCpu::DS].base + c.Reg16(PcCpu::ESI);

        c.WriteLin8(packet + 0, 0x13);
        c.WriteLin8(packet + 1, elTorito.media);
        c.WriteLin8(packet + 2, elTorito.media == 0 ? CdDrive : 0x00);
        c.WriteLin8(packet + 3, 0);
        c.WriteLin32(packet + 4, elTorito.rba);
        c.WriteLin16(packet + 8, 0);
        c.WriteLin16(packet + 10, 0);
        c.WriteLin16(packet + 12, elTorito.loadSegment);
        c.WriteLin16(packet + 14, elTorito.count);
        c.WriteLin8(packet + 16, 0);
        c.WriteLin8(packet + 17, 0);
        c.WriteLin8(packet + 18, 0);

        DiskResult(CdDrive, 0x00);
        return;
    }

    default:
        DiskResult(CdDrive, 0x01);
        return;
    }
}


void PcBios::Disk()
{
    PcCpu& c = Cpu();

    uint8_t function = AH;
    uint8_t drive = DL;

    if (pcTrace)
    {
        uint32_t frame = (c.seg[PcCpu::SS].base + c.Reg16(PcCpu::ESP)) & 0xFFFFF;

        std::fprintf(pcTrace, "int13 ax=%04X bx=%04X cx=%04X dx=%04X es=%04X from %04X:%04X\n", c.Reg16(PcCpu::EAX),
            c.Reg16(PcCpu::EBX), c.Reg16(PcCpu::ECX), c.Reg16(PcCpu::EDX), c.seg[PcCpu::ES].sel,
            m.ram[frame + 2] | m.ram[frame + 3] << 8, m.ram[frame] | m.ram[frame + 1] << 8);

        if (function == 0x42 || function == 0x43)
        {
            uint32_t packet = c.seg[PcCpu::DS].base + c.Reg16(PcCpu::ESI);

            std::fprintf(pcTrace, "  dap ds:si=%04X:%04X count=%u buf=%04X:%04X lba=%u v86=%d\n", c.seg[PcCpu::DS].sel,
                c.Reg16(PcCpu::ESI), c.ReadLin16(packet + 2), c.ReadLin16(packet + 6), c.ReadLin16(packet + 4),
                c.ReadLin32(packet + 8), c.V86() ? 1 : 0);
        }
    }

    // CD: после загрузки без эмуляции или если загрузчик спрашивает привод E0h
    if (drive == CdDrive && m.cdrom.IsOpen())
    {
        CdDisk();
        return;
    }

    // состояние El Torito спрашивают и через диск загрузки (AX=4B01h)
    if (function == 0x4B && elTorito.active)
    {
        CdDisk();
        return;
    }

    bool exists;
    PcDisk* disk = DiskFor(drive, exists);

    switch (function)
    {
    case 0x00:      // сброс
    case 0x0D:
        DiskResult(drive, exists ? 0x00 : 0x01);
        return;

    case 0x01:      // состояние последней операции
    {
        uint8_t last = (drive & 0x80) ? Bda8(0x74) : Bda8(0x41);

        AH = last;
        SetCarry(last != 0);
        return;
    }

    case 0x02:      // чтение
    case 0x03:      // запись
    case 0x04:      // проверка
    {
        if (!exists)
        {
            DiskResult(drive, 0x01);
            return;
        }

        if (!disk)
        {
            AL = 0;
            DiskResult(drive, 0x80);
            return;
        }

        uint32_t count = AL;
        uint32_t sectorNumber = CL & 0x3F;
        uint32_t cylinder = CH | ((uint32_t)(CL & 0xC0) << 2);
        uint32_t headNumber = DH;

        if (count == 0 || sectorNumber == 0 || sectorNumber > disk->sectorsPerTrack || headNumber >= disk->heads)
        {
            AL = 0;
            DiskResult(drive, function == 0x02 && count == 0 ? 0x01 : 0x04);
            return;
        }

        uint64_t lba = ((uint64_t)cylinder * disk->heads + headNumber) * disk->sectorsPerTrack + sectorNumber - 1;

        if (lba + count > disk->sectors)
        {
            AL = 0;
            DiskResult(drive, 0x04);
            return;
        }

        if (function == 0x04)
        {
            DiskResult(drive, 0x00);
            return;
        }

        if (function == 0x03 && disk->readOnly)
        {
            AL = 0;
            DiskResult(drive, 0x03);
            return;
        }

        uint32_t linear = c.seg[PcCpu::ES].base + c.Reg16(PcCpu::EBX);

        if (!TransferSectors(disk, lba, count, linear, function == 0x03))
        {
            AL = 0;
            DiskResult(drive, 0x04);
            return;
        }

        AL = (uint8_t)count;
        DiskResult(drive, 0x00);
        return;
    }

    case 0x05:      // форматирование дорожки
        DiskResult(drive, disk ? 0x00 : 0x80);
        return;

    case 0x08:      // параметры диска
    {
        if (!exists)
        {
            DiskResult(drive, 0x01);
            return;
        }

        if (drive & 0x80)
        {
            uint32_t maxCyl = disk->cylinders - 1;

            CH = (uint8_t)maxCyl;
            CL = (uint8_t)((disk->sectorsPerTrack & 0x3F) | ((maxCyl >> 2) & 0xC0));
            DH = (uint8_t)(disk->heads - 1);
            DL = Bda8(0x75);
            AL = 0;
            BL = 0;
        }
        else
        {
            uint8_t type = disk ? disk->floppyType : 4;
            uint32_t cylinders = disk ? disk->cylinders : 80;
            uint32_t spt = disk ? disk->sectorsPerTrack : 18;
            uint32_t heads = disk ? disk->heads : 2;

            BL = type;
            CH = (uint8_t)(cylinders - 1);
            CL = (uint8_t)spt;
            DH = (uint8_t)(heads - 1);
            DL = m.floppy[1].IsOpen() ? 2 : 1;
            AL = 0;
            BH = 0;

            c.LoadSegReal(PcCpu::ES, 0xF000);
            c.SetReg16(PcCpu::EDI, FloppyTable);
        }

        DiskResult(drive, 0x00);
        return;
    }

    case 0x09:
    case 0x0C:
    case 0x10:
    case 0x11:
    case 0x14:
        DiskResult(drive, exists ? 0x00 : 0x01);
        return;

    case 0x15:      // тип диска
    {
        if (!exists)
        {
            AH = 0;
            SetCarry(false);
            return;
        }

        if (drive & 0x80)
        {
            AH = 0x03;
            c.SetReg16(PcCpu::ECX, (uint16_t)(disk->sectors >> 16));
            c.SetReg16(PcCpu::EDX, (uint16_t)disk->sectors);
        }
        else
        {
            AH = 0x02;  // дисковод с линией смены носителя: гость сможет увидеть смену дискеты на ходу
        }

        SetCarry(false);
        return;
    }

    case 0x16:      // смена носителя
        if (!exists || !disk)
        {
            AH = 0x06;  // линия есть, состояние неизвестно (дискеты нет)
        }
        else if (disk->changed)
        {
            disk->changed = false;
            AH = 0x01;  // носитель сменили — гость перечитает дискету
        }
        else
        {
            AH = 0x00;
        }
        SetCarry(false);
        return;

    case 0x17:
    case 0x18:
        if (function == 0x18)
        {
            c.LoadSegReal(PcCpu::ES, 0xF000);
            c.SetReg16(PcCpu::EDI, FloppyTable);
        }

        DiskResult(drive, exists ? 0x00 : 0x01);
        return;

    case 0x41:      // расширения EDD
        if (!(drive & 0x80) || !disk || c.Reg16(PcCpu::EBX) != 0x55AA)
        {
            DiskResult(drive, 0x01);
            return;
        }

        c.SetReg16(PcCpu::EBX, 0xAA55);
        c.SetReg16(PcCpu::ECX, 0x0005);
        AH = 0x21;
        SetCarry(false);
        return;

    case 0x42:
    case 0x43:
    case 0x44:
    case 0x47:
    case 0x48:
        if (!(drive & 0x80) || !disk)
        {
            DiskResult(drive, 0x01);
            return;
        }

        DiskExtended(disk, drive, function);
        return;

    default:
        DiskResult(drive, 0x01);
        return;
    }
}



// ============================================================
// INT 10h
// ============================================================

uint32_t PcBios::TextBase() const
{
    return m.vga.mode == 7 ? 0xB0000 : 0xB8000;
}


uint32_t PcBios::PageBase(int page)
{
    return TextBase() + (uint32_t)page * Bda16(0x4C);
}


void PcBios::Set256Palette()
{
    static const uint8_t gray[16] = { 0, 5, 8, 11, 14, 17, 20, 24, 28, 32, 36, 40, 45, 50, 56, 63 };

    // 0..15 — стандартные цвета
    for (int i = 0; i < 16; i++)
    {
        int ega = i < 8 ? (i == 6 ? 0x14 : i) : (i + 0x30);

        m.vga.dac[i][0] = (uint8_t)(((ega >> 2) & 1) * 42 + ((ega >> 5) & 1) * 21);
        m.vga.dac[i][1] = (uint8_t)(((ega >> 1) & 1) * 42 + ((ega >> 4) & 1) * 21);
        m.vga.dac[i][2] = (uint8_t)((ega & 1) * 42 + ((ega >> 3) & 1) * 21);
    }

    for (int i = 0; i < 16; i++)
    {
        m.vga.dac[16 + i][0] = m.vga.dac[16 + i][1] = m.vga.dac[16 + i][2] = gray[i];
    }

    // 32..247: 24 оттенка в 9 вариантах яркости и насыщенности
    const int brightness[3] = { 63, 28, 16 };
    const double saturation[3] = { 1.0, 0.55, 0.3 };

    for (int group = 0; group < 9; group++)
    {
        for (int hue = 0; hue < 24; hue++)
        {
            double h = hue / 4.0;
            int sector = (int)h;
            double f = h - sector;

            double rgb[3];
            double p = 0.0, q = 1.0 - f, t = f;

            switch (sector % 6)
            {
            case 0: rgb[0] = 1; rgb[1] = t; rgb[2] = p; break;
            case 1: rgb[0] = q; rgb[1] = 1; rgb[2] = p; break;
            case 2: rgb[0] = p; rgb[1] = 1; rgb[2] = t; break;
            case 3: rgb[0] = p; rgb[1] = q; rgb[2] = 1; break;
            case 4: rgb[0] = t; rgb[1] = p; rgb[2] = 1; break;
            default: rgb[0] = 1; rgb[1] = p; rgb[2] = q; break;
            }

            double s = saturation[group % 3];
            int v = brightness[group / 3];

            for (int k = 0; k < 3; k++)
            {
                double value = (1.0 - s) + s * rgb[k];

                m.vga.dac[32 + group * 24 + hue][k] = (uint8_t)(value * v);
            }
        }
    }

    for (int i = 248; i < 256; i++)
    {
        m.vga.dac[i][0] = m.vga.dac[i][1] = m.vga.dac[i][2] = 0;
    }
}


void PcBios::SetVideoMode(uint8_t requested, bool clear)
{
    uint8_t mode = requested & 0x7F;

    // стандартный режим VGA отменяет ранее выбранный VBE-кадр
    m.vga.vbe.enabled = false;

    if (m.cirrus.enabled)
    {
        m.cirrus.LeaveExtended();
    }

    int columns = 80;
    int rows = 25;
    int charHeight = 16;
    uint16_t pageSize = 4096;
    bool graphics = false;

    switch (mode)
    {
    case 0x00:
    case 0x01:
        columns = 40;
        pageSize = 2048;
        break;

    case 0x02:
    case 0x03:
    case 0x07:
        break;

    case 0x13:
        columns = 40;
        charHeight = 8;
        pageSize = 0;
        graphics = true;
        break;

    case 0x0D:      // 320x200, 16 цветов
    case 0x0E:      // 640x200, 16 цветов
        columns = mode == 0x0D ? 40 : 80;
        charHeight = 8;
        pageSize = mode == 0x0D ? 0x2000 : 0x4000;
        graphics = true;
        break;

    case 0x0F:      // 640x350, монохромный
    case 0x10:      // 640x350, 16 цветов
        charHeight = 14;
        pageSize = 0x8000;
        graphics = true;
        break;

    case 0x11:      // 640x480, 2 цвета
    case 0x12:      // 640x480, 16 цветов
        charHeight = 16;
        rows = 30;
        pageSize = 0;
        graphics = true;
        break;

    default:
        // CGA-режимы 4..6 пока не показываются
        graphics = true;
        charHeight = 8;
        pageSize = 0;
        break;
    }

    m.vga.Reset();

    m.vga.LoadModeRegisters(mode);

    m.vga.mode = mode;
    m.vga.textColumns = columns;
    m.vga.textRows = rows;
    m.vga.charHeight = charHeight;

    if (mode == 0x13)
    {
        Set256Palette();
    }

    // текст рисуется из знакогенератора (плоскость 2), как на настоящем VGA. Экраны BIOS и консоль Dimobox Core
    // на русском и украинском — шрифт с кириллицей; гостевая система (applet None) получает обычный CP437
    if (!graphics)
    {
        bool own = applet == Applet::NoBoot || applet == Applet::Setup || applet == Applet::Shell;

        m.vga.LoadFont(own ? Lang::ScreenFont(charHeight) : PcFont(charHeight), charHeight, 0, 256, 0);
    }

    SetBda8(0x49, mode);
    SetBda16(0x4A, (uint16_t)columns);
    SetBda16(0x4C, pageSize);
    SetBda16(0x4E, 0);

    for (int p = 0; p < 8; p++)
    {
        SetBda16(0x50 + p * 2, 0);
    }

    SetBda16(0x60, 0x0607);
    SetBda8(0x62, 0);
    SetBda16(0x63, mode == 7 ? 0x3B4 : 0x3D4);
    SetBda8(0x65, 0x29);
    SetBda8(0x66, 0x30);
    SetBda8(0x84, (uint8_t)(rows - 1));
    SetBda16(0x85, (uint16_t)charHeight);
    SetBda8(0x87, (uint8_t)(0x60 | ((requested & 0x80) ? 0x80 : 0)));
    SetBda8(0x88, 0x09);
    SetBda8(0x89, 0x11);
    SetBda8(0x8A, 0x0B);

    if (clear)
    {
        if (!graphics)
        {
            uint32_t base = mode == 7 ? 0xB0000 : 0xB8000;

            if (Cpu().V86())
            {
                v86VideoFill = { base, 0x0720, 0x4000 };
            }
            else
            {
                for (uint32_t i = 0; i < 0x8000; i += 2)
                {
                    SetMem8(base + i, 0x20);
                    SetMem8(base + i + 1, 0x07);
                }
            }
        }
        else
        {
            std::memset(m.ram + 0xA0000, 0, 0x10000);
            std::memset(m.vga.planes, 0, sizeof(m.vga.planes));
        }
    }

    UpdateHardwareCursor();
}


bool PcBios::PlanarMode() const
{
    int mode = m.vga.mode;

    return mode >= 0x0D && mode <= 0x12;
}


uint32_t PcBios::PlanarLineBytes() const
{
    return m.vga.mode == 0x0D ? 40 : 80;
}


void PcBios::DrawGlyphPlanar(int row, int col, uint8_t ch, uint8_t color)
{
    int height = m.vga.charHeight;
    uint32_t line = PlanarLineBytes();

    const uint8_t* glyph = PcFont(height) + ch * height;

    for (int y = 0; y < height; y++)
    {
        uint32_t off = (uint32_t)(row * height + y) * line + col;

        if (off >= 0x10000)
        {
            return;
        }

        for (int p = 0; p < 4; p++)
        {
            uint8_t& b = m.vga.planes[p][off];
            bool on = (color & (1 << p)) != 0;

            if (color & 0x80)
            {
                if (on)
                {
                    b ^= glyph[y];
                }
            }
            else
            {
                b = on ? glyph[y] : 0;
            }
        }
    }
}


void PcBios::PutPixelPlanar(uint32_t x, uint32_t y, uint8_t color)
{
    uint32_t off = y * PlanarLineBytes() + x / 8;

    if (off >= 0x10000)
    {
        return;
    }

    uint8_t bit = (uint8_t)(0x80 >> (x & 7));

    for (int p = 0; p < 4; p++)
    {
        uint8_t& b = m.vga.planes[p][off];
        bool on = (color & (1 << p)) != 0;

        if (color & 0x80)
        {
            if (on)
            {
                b ^= bit;
            }
        }
        else if (on)
        {
            b |= bit;
        }
        else
        {
            b &= (uint8_t)~bit;
        }
    }
}


uint8_t PcBios::GetPixelPlanar(uint32_t x, uint32_t y)
{
    uint32_t off = y * PlanarLineBytes() + x / 8;

    if (off >= 0x10000)
    {
        return 0;
    }

    uint8_t bit = (uint8_t)(0x80 >> (x & 7));
    uint8_t color = 0;

    for (int p = 0; p < 4; p++)
    {
        if (m.vga.planes[p][off] & bit)
        {
            color |= (uint8_t)(1 << p);
        }
    }

    return color;
}


void PcBios::UpdateHardwareCursor()
{
    int page = Bda8(0x62);
    uint16_t pos = Bda16(0x50 + page * 2);

    int row = pos >> 8;
    int col = pos & 0xFF;

    uint32_t offset = (uint32_t)(row * Bda16(0x4A) + col) + Bda16(0x4E) / 2;

    m.vga.crtc[0x0E] = (uint8_t)(offset >> 8);
    m.vga.crtc[0x0F] = (uint8_t)offset;

    uint32_t start = Bda16(0x4E) / 2;

    m.vga.crtc[0x0C] = (uint8_t)(start >> 8);
    m.vga.crtc[0x0D] = (uint8_t)start;
}


void PcBios::SetCursor(int page, int row, int col)
{
    SetBda16(0x50 + (page & 7) * 2, (uint16_t)((row << 8) | (col & 0xFF)));

    if ((page & 7) == Bda8(0x62))
    {
        UpdateHardwareCursor();
    }
}


void PcBios::DrawGlyph13(int row, int col, uint8_t ch, uint8_t color)
{
    const uint8_t* glyph = PcFont(8) + ch * 8;

    for (int y = 0; y < 8; y++)
    {
        uint32_t line = 0xA0000 + (uint32_t)(row * 8 + y) * 320 + col * 8;

        if (line + 8 > 0xAFA00)
        {
            return;
        }

        for (int x = 0; x < 8; x++)
        {
            bool on = (glyph[y] & (0x80 >> x)) != 0;

            if (color & 0x80)
            {
                if (on)
                {
                    SetMem8(line + x, (uint8_t)(Mem8(line + x) ^ (uint8_t)(color & 0x7F)));
                }
            }
            else
            {
                SetMem8(line + x, on ? color : 0);
            }
        }
    }
}


void PcBios::WriteCharAt(int page, int row, int col, uint8_t ch, uint8_t attr, bool setAttr)
{
    if (m.vga.mode == 0x13)
    {
        DrawGlyph13(row, col, ch, attr);
        return;
    }

    if (PlanarMode())
    {
        DrawGlyphPlanar(row, col, ch, attr);
        return;
    }

    if (m.vga.mode > 7)
    {
        return;
    }

    uint32_t a = PageBase(page) + (uint32_t)(row * Bda16(0x4A) + col) * 2;

    if (a + 1 >= 0xC0000)
    {
        return;
    }

    SetMem8(a, ch);

    if (setAttr)
    {
        SetMem8(a + 1, attr);
    }
}


void PcBios::Scroll(int lines, uint8_t attr, int top, int left, int bottom, int right, bool up)
{
    int columns = Bda16(0x4A);
    int rows = Bda8(0x84) + 1;

    if (right >= columns)
    {
        right = columns - 1;
    }

    if (bottom >= rows)
    {
        bottom = rows - 1;
    }

    if (top > bottom || left > right)
    {
        return;
    }

    int height = bottom - top + 1;

    if (lines == 0 || lines > height)
    {
        lines = height;
    }

    if (m.vga.mode == 0x13)
    {
        for (int i = 0; i < height; i++)
        {
            int dst = up ? top + i : bottom - i;
            int src = up ? dst + lines : dst - lines;

            for (int y = 0; y < 8; y++)
            {
                uint8_t* d = m.ram + 0xA0000 + (dst * 8 + y) * 320 + left * 8;

                if (src >= top && src <= bottom)
                {
                    std::memmove(d, m.ram + 0xA0000 + (src * 8 + y) * 320 + left * 8, (right - left + 1) * 8);
                }
                else
                {
                    std::memset(d, attr, (right - left + 1) * 8);
                }
            }
        }

        return;
    }

    if (PlanarMode())
    {
        int height = m.vga.charHeight;
        uint32_t line = PlanarLineBytes();
        uint32_t width = (uint32_t)(right - left + 1);

        for (int i = 0; i < bottom - top + 1; i++)
        {
            int dst = up ? top + i : bottom - i;
            int src = up ? dst + lines : dst - lines;

            for (int y = 0; y < height; y++)
            {
                uint32_t d = (uint32_t)(dst * height + y) * line + left;
                uint32_t s = (uint32_t)(src * height + y) * line + left;

                if (d + width > 0x10000)
                {
                    continue;
                }

                for (int p = 0; p < 4; p++)
                {
                    if (src >= top && src <= bottom && s + width <= 0x10000)
                    {
                        std::memmove(&m.vga.planes[p][d], &m.vga.planes[p][s], width);
                    }
                    else
                    {
                        std::memset(&m.vga.planes[p][d], (attr & (1 << p)) ? 0xFF : 0x00, width);
                    }
                }
            }
        }

        return;
    }

    if (m.vga.mode > 7)
    {
        return;
    }

    uint32_t base = PageBase(Bda8(0x62));

    for (int i = 0; i < height; i++)
    {
        int dst = up ? top + i : bottom - i;
        int src = up ? dst + lines : dst - lines;

        uint32_t d = base + (dst * columns + left) * 2;

        if (src >= top && src <= bottom)
        {
            uint32_t from = base + (src * columns + left) * 2;

            for (int x = 0; x < (right - left + 1) * 2; x++)
            {
                SetMem8(d + x, Mem8(from + x));
            }
        }
        else
        {
            for (int x = 0; x <= right - left; x++)
            {
                SetMem8(d + x * 2, 0x20);
                SetMem8(d + x * 2 + 1, attr);
            }
        }
    }
}


void PcBios::Teletype(uint8_t ch, int page, uint8_t color)
{
    int columns = Bda16(0x4A);
    int rows = Bda8(0x84) + 1;

    bool graphics = m.vga.mode > 7;

    if (graphics)
    {
        page = 0;
    }

    uint16_t pos = Bda16(0x50 + (page & 7) * 2);

    int row = pos >> 8;
    int col = pos & 0xFF;

    switch (ch)
    {
    case 0x07:
        // BEL: короткий писк динамика 800 Гц
        if (m.speaker)
        {
            m.speaker->Write(SoundDevice::PortFrequency, 800);
            m.speaker->Write(SoundDevice::PortControl, 1);

            std::this_thread::sleep_for(std::chrono::milliseconds(120));

            m.speaker->Write(SoundDevice::PortControl, 0);
        }
        break;

    case 0x08:
        if (col > 0)
        {
            col--;
        }
        break;

    case 0x0A:
        row++;
        break;

    case 0x0D:
        col = 0;
        break;

    default:
        if (graphics)
        {
            WriteCharAt(page, row, col, ch, color, true);
        }
        else
        {
            WriteCharAt(page, row, col, ch, 0, false);
        }

        col++;
        break;
    }

    if (col >= columns)
    {
        col = 0;
        row++;
    }

    if (row >= rows)
    {
        // новая строка получает атрибут символа под курсором
        uint8_t attr = 0x07;

        if (m.vga.mode <= 7)
        {
            attr = Mem8(PageBase(page) + ((rows - 1) * columns + col) * 2 + 1);
        }
        else
        {
            attr = 0;
        }

        Scroll(1, attr, 0, 0, rows - 1, columns - 1, true);

        row = rows - 1;
    }

    SetCursor(page, row, col);
}


void PcBios::Print(const std::string& text, uint8_t attr)
{
    for (char ch : text)
    {
        uint8_t c = (uint8_t)ch;

        if (c >= 0x20 && m.vga.mode <= 7)
        {
            uint16_t pos = Bda16(0x50);

            WriteCharAt(0, pos >> 8, pos & 0xFF, c, attr, true);
        }

        Teletype(c, 0, attr);
    }
}


void PcBios::Video()
{
    PcCpu& c = Cpu();

    int page = BH & 7;

    if (pcTrace && AH != 0x0E && AH != 0x02 && AH != 0x03 && AH != 0x09 && AH != 0x0F)
    {
        std::fprintf(pcTrace, "int10 ax=%04X bx=%04X cx=%04X dx=%04X\n", c.Reg16(PcCpu::EAX), c.Reg16(PcCpu::EBX),
            c.Reg16(PcCpu::ECX), c.Reg16(PcCpu::EDX));
    }

    // Cirrus GD5446: свои режимы (5Fh, 64h, 74h…) и запросы драйверов (AH=12h BL=80h..AEh)
    if (m.cirrus.enabled)
    {
        struct CirrusMode { uint8_t number; uint16_t width, height; uint8_t bpp; };

        static const CirrusMode modes[] = {
            { 0x5F, 640, 480, 8 }, { 0x5C, 800, 600, 8 }, { 0x60, 1024, 768, 8 }, { 0x6D, 1280, 1024, 8 },
            { 0x66, 640, 480, 15 }, { 0x67, 800, 600, 15 }, { 0x68, 1024, 768, 15 }, { 0x69, 1280, 1024, 15 },
            { 0x64, 640, 480, 16 }, { 0x65, 800, 600, 16 }, { 0x74, 1024, 768, 16 }, { 0x75, 1280, 1024, 16 },
            { 0x71, 640, 480, 24 }, { 0x78, 800, 600, 24 }, { 0x79, 1024, 768, 24 },
            { 0x76, 640, 480, 32 }, { 0x7A, 800, 600, 32 },
        };

        auto find = [&](uint8_t number) -> const CirrusMode*
        {
            for (const CirrusMode& mode : modes)
            {
                if (mode.number == number)
                {
                    uint32_t bytes = (uint32_t)mode.width * mode.height * ((mode.bpp + 7) / 8);

                    return bytes + 0x4000 <= m.cirrus.vramSize ? &mode : nullptr;
                }
            }

            return nullptr;
        };

        if (AH == 0x00)
        {
            const CirrusMode* mode = find(AL & 0x7F);

            if (!mode)
            {
                m.cirrus.LeaveExtended();
            }
            else
            {
                bool clear = !(AL & 0x80);

                SetVideoMode(0x13, clear);
                m.cirrus.ProgramMode(mode->width, mode->height, mode->bpp);

                // очищается только видимый кадр, как у настоящего BIOS: драйвер XP держит узоры заливки сразу за кадром
                // и зовёт смену режима повторно — стёртый узор давал чёрные заливки
                if (clear)
                {
                    uint32_t frame = (uint32_t)mode->width * mode->height * ((mode->bpp + 7) / 8);
                    std::fill(m.vram.begin(), m.vram.begin() + std::min<uint32_t>(frame, m.cirrus.vramSize), (uint8_t)0);
                }

                SetBda8(0x49, (uint8_t)(AL & 0x7F));
                SetBda16(0x4A, (uint16_t)(mode->width / 8));
                SetBda8(0x84, (uint8_t)(mode->height / 16 - 1));
                SetBda16(0x85, 16);
                AL = 0x20;
                return;
            }
        }

        if (AH == 0x12)
        {
            switch (BL)
            {
            case 0x80:      // тип микросхемы
                c.SetReg16(PcCpu::EAX, 0x0039);
                BL = 0;
                return;

            case 0x81:      // версия BIOS
                c.SetReg16(PcCpu::EAX, 0x0100);
                return;

            case 0x82:      // ревизия
                AL = m.cirrus.cr[0x27] & 0x03;
                return;

            case 0x85:      // видеопамять, единицы по 64 КБ
                AL = (uint8_t)(m.cirrus.vramSize >> 16);
                return;

            case 0x9A:      // параметры пользователя
                c.SetReg16(PcCpu::EAX, 0x4060);
                c.SetReg16(PcCpu::ECX, 0x1132);
                return;

            case 0xA0:      // доступен ли режим AL
            {
                const CirrusMode* mode = find(AL & 0x7F);
                bool standard = (AL & 0x7F) <= 0x13;

                AH = (mode || standard) ? 0x01 : 0x00;
                c.SetReg16(PcCpu::EBX, 0x0E00);
                c.SetReg16(PcCpu::ESI, 0xFFFF);
                c.SetReg16(PcCpu::EDI, 0xFFFF);
                return;
            }

            case 0xA1:      // тип монитора
                BH = 0x07;
                return;

            case 0xA2:      // задать тип монитора
            case 0xA4:      // частота обновления
            case 0xAE:
                AL = 0x12;
                return;

            default:
                break;
            }
        }
    }

    switch (AH)
    {
    case 0x00:
        SetVideoMode(AL, !(AL & 0x80));
        AL = m.vga.mode == 3 ? 0x30 : 0x20;
        return;

    case 0x01:
    {
        SetBda16(0x60, c.Reg16(PcCpu::ECX));

        // курсор CGA (строки 0..7) переводим в строки знака высотой 16
        uint8_t start = CH & 0x1F;
        uint8_t end = CL & 0x1F;
        int height = Bda16(0x85);

        if (end < 8 && height > 8)
        {
            start = (uint8_t)(start * height / 8);
            end = (uint8_t)((end + 1) * height / 8 - 1);
        }

        m.vga.crtc[0x0A] = (uint8_t)((CH & 0x20) | start);
        m.vga.crtc[0x0B] = end;
        return;
    }

    case 0x02:
        SetCursor(page, DH, DL);
        return;

    case 0x03:
    {
        uint16_t pos = Bda16(0x50 + page * 2);

        c.SetReg16(PcCpu::EDX, pos);
        c.SetReg16(PcCpu::ECX, Bda16(0x60));
        return;
    }

    case 0x04:
        AH = 0;
        return;

    case 0x05:
        if (m.vga.mode <= 7)
        {
            SetBda8(0x62, AL & 7);
            SetBda16(0x4E, (uint16_t)((AL & 7) * Bda16(0x4C)));
            UpdateHardwareCursor();
        }
        return;

    case 0x06:
    case 0x07:
        Scroll(AL, BH, CH, CL, DH, DL, AH == 0x06);
        return;

    case 0x08:
    {
        uint16_t pos = Bda16(0x50 + page * 2);

        if (m.vga.mode <= 7)
        {
            uint32_t a = PageBase(page) + ((pos >> 8) * Bda16(0x4A) + (pos & 0xFF)) * 2;

            AL = Mem8(a);
            AH = Mem8(a + 1);
        }
        else
        {
            c.SetReg16(PcCpu::EAX, 0);
        }

        return;
    }

    case 0x09:
    case 0x0A:
    {
        uint16_t pos = Bda16(0x50 + page * 2);

        int row = pos >> 8;
        int col = pos & 0xFF;
        int columns = Bda16(0x4A);

        uint32_t count = c.Reg16(PcCpu::ECX);

        for (uint32_t i = 0; i < count; i++)
        {
            WriteCharAt(page, row, col, AL, BL, AH == 0x09 || m.vga.mode == 0x13);

            if (++col >= columns)
            {
                col = 0;
                row++;

                if (row > Bda8(0x84))
                {
                    break;
                }
            }
        }

        return;
    }

    case 0x0B:
        return;

    case 0x0C:      // точка
    case 0x0D:
    {
        uint32_t x = c.Reg16(PcCpu::ECX);
        uint32_t y = c.Reg16(PcCpu::EDX);

        if (PlanarMode())
        {
            if (AH == 0x0C)
            {
                PutPixelPlanar(x, y, AL);
            }
            else
            {
                AL = GetPixelPlanar(x, y);
            }

            return;
        }

        if (m.vga.mode != 0x13)
        {
            if (AH == 0x0D)
            {
                AL = 0;
            }
            return;
        }

        if (x >= 320 || y >= 200)
        {
            return;
        }

        uint32_t a = 0xA0000 + y * 320 + x;

        if (AH == 0x0C)
        {
            if (AL & 0x80)
            {
                SetMem8(a, (uint8_t)(Mem8(a) ^ (uint8_t)(AL & 0x7F)));
            }
            else
            {
                SetMem8(a, AL);
            }
        }
        else
        {
            AL = Mem8(a);
        }

        return;
    }

    case 0x0E:
        Teletype(AL, m.vga.mode == 0x13 ? 0 : Bda8(0x62), BL);
        return;

    case 0x0F:
        AL = Bda8(0x49);
        AH = (uint8_t)Bda16(0x4A);
        BH = Bda8(0x62);
        return;

    case 0x10:      // палитра
    {
        switch (AL)
        {
        case 0x00:
            m.vga.attr[BL & 0x0F] = BH;
            return;

        case 0x01:      // цвет рамки
            m.vga.attr[0x11] = BH;
            return;

        case 0x02:      // все 16 регистров палитры и рамка из ES:DX (так делает VGA-драйвер Windows)
        {
            uint32_t table = c.seg[PcCpu::ES].base + c.Reg16(PcCpu::EDX);

            for (int i = 0; i < 16; i++)
            {
                m.vga.attr[i] = c.ReadLin8(table + i);
            }

            m.vga.attr[0x11] = c.ReadLin8(table + 16);
            return;
        }

        case 0x08:
            BH = m.vga.attr[0x11];
            return;

        case 0x09:      // прочитать 16 регистров и рамку в ES:DX
        {
            uint32_t table = c.seg[PcCpu::ES].base + c.Reg16(PcCpu::EDX);

            for (int i = 0; i < 16; i++)
            {
                c.WriteLin8(table + i, m.vga.attr[i]);
            }

            c.WriteLin8(table + 16, m.vga.attr[0x11]);
            return;
        }

        case 0x13:      // страница цвета: BL = 0 — режим (BH), BL = 1 — номер страницы (BH)
            if (BL == 0)
            {
                m.vga.attr[0x10] = (uint8_t)((m.vga.attr[0x10] & ~0x80) | (BH ? 0x80 : 0));
            }
            else
            {
                m.vga.attr[0x14] = (m.vga.attr[0x10] & 0x80) ? (uint8_t)(BH & 0x0F) : (uint8_t)((BH & 3) << 2);
            }
            return;

        case 0x03:
            if (BL == 0)
            {
                m.vga.attr[0x10] &= ~0x08;
            }
            else
            {
                m.vga.attr[0x10] |= 0x08;
            }
            return;

        case 0x07:
            BH = m.vga.attr[BL & 0x1F];
            return;

        case 0x10:
            m.vga.dac[BL][0] = DH & 0x3F;
            m.vga.dac[BL][1] = CH & 0x3F;
            m.vga.dac[BL][2] = CL & 0x3F;
            return;

        case 0x12:
        case 0x17:
        {
            uint32_t table = c.seg[PcCpu::ES].base + c.Reg16(PcCpu::EDX);
            uint32_t first = c.Reg16(PcCpu::EBX);
            uint32_t n = c.Reg16(PcCpu::ECX);

            for (uint32_t i = 0; i < n && first + i < 256; i++)
            {
                for (int k = 0; k < 3; k++)
                {
                    if (AL == 0x12)
                    {
                        m.vga.dac[first + i][k] = c.ReadLin8(table + i * 3 + k) & 0x3F;
                    }
                    else
                    {
                        c.WriteLin8(table + i * 3 + k, m.vga.dac[first + i][k]);
                    }
                }
            }

            return;
        }

        case 0x15:
            DH = m.vga.dac[BL][0];
            CH = m.vga.dac[BL][1];
            CL = m.vga.dac[BL][2];
            return;

        case 0x1A:
            c.SetReg16(PcCpu::EBX, 0);
            return;

        default:
            return;
        }
    }

    case 0x11:      // шрифты
    {
        if (AL == 0x03)
        {
            // BIOS Set Block Specifier: BL задаёт обе таблицы знакогенератора VGA.
            m.vga.seq[3] = BL & 0x3F;
            return;
        }

        if (AL == 0x30)
        {
            uint16_t off;
            uint16_t height = Bda16(0x85);

            switch (BH)
            {
            case 0x00: off = (uint16_t)(Font8 + 128 * 8); break;
            case 0x01: off = Font8; break;
            case 0x02: case 0x05: off = Font14; break;
            case 0x03: off = Font8; break;
            case 0x04: off = (uint16_t)(Font8 + 128 * 8); break;
            default: off = Font16; break;
            }

            c.LoadSegReal(PcCpu::ES, 0xF000);
            c.SetReg16(PcCpu::EBP, off);
            c.SetReg16(PcCpu::ECX, height);
            DL = Bda8(0x84);
            return;
        }

        // загрузка встроенного шрифта меняет число строк текста
        int height = 0;

        switch (AL & 0x0F)
        {
        case 0x01: height = 14; break;
        case 0x02: height = 8; break;
        case 0x04: height = 16; break;
        default: break;
        }

        // шрифт — в знакогенератор (плоскость 2), блок BL
        if (height)
        {
            m.vga.LoadFont(PcFont(height), height, 0, 256, BL & 7);
        }
        else if ((AL & 0x0F) == 0x00)
        {
            // свой шрифт из ES:BP (DOS display.sys, кириллица): CX символов с DX, BH байт на символ
            int bytes = BH ? BH : 16;
            int count = c.Reg16(PcCpu::ECX);
            int first = c.Reg16(PcCpu::EDX);
            uint32_t table = c.seg[PcCpu::ES].base + c.Reg16(PcCpu::EBP);

            std::vector<uint8_t> font((size_t)count * bytes);

            for (size_t i = 0; i < font.size(); i++)
            {
                font[i] = c.ReadLin8(table + (uint32_t)i);
            }

            m.vga.LoadFont(font.data(), bytes, first, count, BL & 7);

            if (AL == 0x10)
            {
                height = bytes;
            }
        }

        // AL=01/02/04 только загружают шрифт; AL=11/12/14 также меняют геометрию.
        if (height && (AL & 0x10) && m.vga.mode <= 7)
        {
            int scanLines = m.vga.DisplayHeight();
            if (m.vga.crtc[0x09] & 0x80)
            {
                scanLines /= 2;
            }
            int rows = scanLines / height;

            m.vga.crtc[0x09] = (uint8_t)((m.vga.crtc[0x09] & 0xE0) | (height - 1));
            m.vga.charHeight = height;
            m.vga.textRows = rows;

            SetBda8(0x84, (uint8_t)(rows - 1));
            SetBda16(0x85, (uint16_t)height);
            SetBda16(0x4C, (uint16_t)(((rows * Bda16(0x4A) * 2) + 0xFF) & ~0xFF));
        }

        return;
    }

    case 0x12:
        switch (BL)
        {
        case 0x10:
            BH = 0;
            BL = 3;
            CH = 0;
            CL = 9;
            return;

        default:
            AL = 0x12;
            return;
        }

    case 0x13:      // вывод строки
    {
        uint32_t text = c.seg[PcCpu::ES].base + c.Reg16(PcCpu::EBP);
        uint32_t count = c.Reg16(PcCpu::ECX);
        uint8_t mode = AL;
        uint8_t attr = BL;

        uint16_t saved = Bda16(0x50 + page * 2);

        SetCursor(page, DH, DL);

        for (uint32_t i = 0; i < count; i++)
        {
            uint8_t ch = c.ReadLin8(text++);

            if (mode & 2)
            {
                attr = c.ReadLin8(text++);
            }

            if (ch >= 0x20 || (ch != 0x07 && ch != 0x08 && ch != 0x0A && ch != 0x0D))
            {
                uint16_t pos = Bda16(0x50 + page * 2);

                WriteCharAt(page, pos >> 8, pos & 0xFF, ch, attr, true);

                int col = (pos & 0xFF) + 1;
                int row = pos >> 8;

                if (col >= Bda16(0x4A))
                {
                    col = 0;
                    row++;
                }

                if (row > Bda8(0x84))
                {
                    Scroll(1, 0x07, 0, 0, Bda8(0x84), Bda16(0x4A) - 1, true);
                    row = Bda8(0x84);
                }

                SetCursor(page, row, col);
            }
            else
            {
                Teletype(ch, page, attr);
            }
        }

        if (!(mode & 1))
        {
            SetBda16(0x50 + page * 2, saved);
            UpdateHardwareCursor();
        }

        return;
    }

    case 0x1A:
        if (AL == 0x00)
        {
            BL = 0x08;
            BH = 0x00;
        }

        AL = 0x1A;
        return;

    case 0x1B:      // состояние видео
    {
        uint32_t dest = c.seg[PcCpu::ES].base + c.Reg16(PcCpu::EDI);

        for (int i = 0; i < 64; i++)
        {
            c.WriteLin8(dest + i, 0);
        }

        c.WriteLin16(dest + 0, VideoInfo);
        c.WriteLin16(dest + 2, 0xF000);
        c.WriteLin8(dest + 4, Bda8(0x49));
        c.WriteLin16(dest + 5, Bda16(0x4A));
        c.WriteLin16(dest + 7, Bda16(0x4C));
        c.WriteLin16(dest + 9, Bda16(0x4E));

        for (int i = 0; i < 16; i++)
        {
            c.WriteLin8(dest + 11 + i, Bda8(0x50 + i));
        }

        c.WriteLin8(dest + 0x22, (uint8_t)(Bda8(0x84) + 1));
        c.WriteLin16(dest + 0x23, Bda16(0x85));
        c.WriteLin8(dest + 0x25, 0x08);
        c.WriteLin16(dest + 0x27, 16);

        AL = 0x1B;
        return;
    }

    case 0x4F:
        Vesa();
        return;

    default:
        return;
    }
}



// ============================================================
// VESA BIOS Extensions 2.0
// ============================================================

namespace
{

    struct VbeMode
    {
        uint16_t number;
        int width;
        int height;
        int bpp;
    };

    VbeMode VbeModes[] =
    {
        { 0x100, 640, 400, 8 },
        { 0x101, 640, 480, 8 },
        { 0x103, 800, 600, 8 },
        { 0x105, 1024, 768, 8 },
        { 0x107, 1280, 1024, 8 },
        { 0x111, 640, 480, 16 },
        { 0x114, 800, 600, 16 },
        { 0x117, 1024, 768, 16 },
        { 0x11A, 1280, 1024, 16 },
        { 0x112, 640, 480, 32 },
        { 0x115, 800, 600, 32 },
        { 0x118, 1024, 768, 32 },
        { 0x11B, 1280, 1024, 32 },

        // широкие экраны 16:9 и 16:10 (номера из свободного диапазона, как у Bochs/QEMU)
        { 0x160, 1280, 720, 16 },
        { 0x161, 1280, 720, 32 },
        { 0x162, 1280, 800, 16 },
        { 0x163, 1280, 800, 32 },
        { 0x164, 1366, 768, 16 },
        { 0x165, 1366, 768, 32 },
        { 0x166, 1440, 900, 16 },
        { 0x167, 1440, 900, 32 },
        { 0x168, 1600, 900, 16 },
        { 0x169, 1600, 900, 32 },
        { 0x16A, 1680, 1050, 16 },
        { 0x16B, 1680, 1050, 32 },
        { 0x16C, 1920, 1080, 16 },
        { 0x16D, 1920, 1080, 32 },
        { 0x16E, 1920, 1200, 32 },
        { 0x16F, 2560, 1440, 32 },

        // 21:9 (ультраширокие мониторы); 3440x1440 и 3840x1600 при 32 битах — от 32 МБ видеопамяти
        { 0x170, 2560, 1080, 32 },
        { 0x171, 3440, 1440, 16 },
        { 0x172, 3440, 1440, 32 },
        { 0x173, 3840, 1600, 32 },
        { 0x174, 3840, 2160, 32 },

        // экраны телефонов (20:9)
        { 0x175, 2400, 1080, 32 },
        { 0x176, 3200, 1440, 32 },
        { 0x177, 3392, 2400, 16 },
        { 0x178, 3392, 2400, 32 },

        // своё разрешение (vm.cfg guiWidth + guiHeight): задаёт PcBiosSetCustomMode
        { 0x17E, 0, 0, 16 },
        { 0x17F, 0, 0, 32 },
    };

    // строки и список режимов в ПЗУ (сегмент F000)
    const uint16_t VbeModeList = 0xC800;
    const uint16_t VbeOem = 0xC900;
    const uint16_t VbeVendor = 0xC920;
    const uint16_t VbeProduct = 0xC930;
    const uint16_t VbeRevision = 0xC950;

}


void PcBiosSetCustomMode(int width, int height)
{
    for (VbeMode& mode : VbeModes)
    {
        if (mode.number == 0x17E || mode.number == 0x17F)
        {
            mode.width = std::clamp(width & ~7, 0, PcMaxFrameWidth);
            mode.height = std::clamp(height, 0, PcMaxFrameHeight);
        }
    }
}


// ============================================================
// Настоящий код VBE в ПЗУ видеокарты (C000:0100)
// ============================================================
//
// Windows Vista/7/8/10 вызывают видео-BIOS через свой программный эмулятор x86 (x86BiosCall): он не знает
// служебной ловушки эмулятора 0F FF, и драйвер экрана не запускался («Starting Windows» и тишина).
// Поэтому функции 4F00..4F03 — обычный 16-битный код с таблицами в ПЗУ и записью в регистры Bochs DISPI (1CEh/1CFh).
// Всё остальное (текстовые режимы, шрифты, 4F05...) по-прежнему идёт в обработчик BIOS в F000.

static void BuildVbeRom(uint8_t* video, uint32_t vramBytes, uint16_t int10)
{
    auto put16 = [&](uint32_t at, uint16_t v) { video[at] = (uint8_t)v; video[at + 1] = (uint8_t)(v >> 8); };
    auto put32 = [&](uint32_t at, uint32_t v) { for (int i = 0; i < 4; i++) video[at + i] = (uint8_t)(v >> (8 * i)); };

    // строки
    const char* vendor = "DimoboxCore";
    const char* product = "Dimobox Virtual VGA";
    const char* revision = "2.0";

    std::memcpy(video + 0x60, vendor, std::strlen(vendor) + 1);
    std::memcpy(video + 0x70, product, std::strlen(product) + 1);
    std::memcpy(video + 0x90, revision, std::strlen(revision) + 1);

    // VbeInfoBlock (512 байт) в 1000h
    std::memcpy(video + 0x1000, "VESA", 4);
    put16(0x1004, 0x0200);
    put16(0x1006, 0x0040); put16(0x1008, 0xC000);       // OEM-строка
    put32(0x100A, 0);                                   // возможности
    put16(0x100E, 0x1200); put16(0x1010, 0xC000);       // список режимов
    put16(0x1012, (uint16_t)std::min<uint32_t>(vramBytes / 65536, 0xFFFF));
    put16(0x1014, 0x0200);
    put16(0x1016, 0x0060); put16(0x1018, 0xC000);
    put16(0x101A, 0x0070); put16(0x101C, 0xC000);
    put16(0x101E, 0x0090); put16(0x1020, 0xC000);

    // список режимов (1200h), таблица «режим -> блок сведений» (1300h), блоки по 256 байт (1400h..)
    int n = 0;

    for (const VbeMode& mode : VbeModes)
    {
        uint32_t pitch = (uint32_t)mode.width * (mode.bpp / 8);

        if (mode.width == 0 || (uint64_t)pitch * mode.height > vramBytes || 0x1400u + (uint32_t)(n + 1) * 256 > 0x7E00)
        {
            continue;
        }

        uint32_t info = 0x1400 + (uint32_t)n * 256;

        put16(0x1200 + n * 2, mode.number);
        put16(0x1300 + n * 4, mode.number);
        put16(0x1302 + n * 4, (uint16_t)info);

        put16(info + 0, 0x009B);
        video[info + 2] = 0x07;
        put16(info + 4, 64);
        put16(info + 6, 64);
        put16(info + 8, 0xA000);
        put16(info + 16, (uint16_t)pitch);
        put16(info + 18, (uint16_t)mode.width);
        put16(info + 20, (uint16_t)mode.height);
        video[info + 22] = 8;
        video[info + 23] = 16;
        video[info + 24] = 1;
        video[info + 25] = (uint8_t)mode.bpp;
        video[info + 26] = 1;
        video[info + 27] = mode.bpp == 8 ? 4 : 6;

        uint32_t pages = vramBytes / (pitch * mode.height);

        video[info + 29] = (uint8_t)(pages > 1 ? (pages > 255 ? 254 : pages - 1) : 0);
        video[info + 30] = 1;

        const uint8_t masks16[8] = { 5, 11, 6, 5, 5, 0, 0, 0 };
        const uint8_t masks32[8] = { 8, 16, 8, 8, 8, 0, 8, 24 };

        if (mode.bpp == 16) std::memcpy(video + info + 31, masks16, 8);
        if (mode.bpp == 32) std::memcpy(video + info + 31, masks32, 8);

        put32(info + 40, PcFramebufferBase(vramBytes));
        put16(info + 50, (uint16_t)pitch);

        n++;
    }

    put16(0x1200 + n * 2, 0xFFFF);
    put16(0x1300 + n * 4, 0xFFFF);

    // код
    X86Emitter e(0x100);

    e.Bytes({ 0x80, 0xFC, 0x4F, 0x0F, 0x85 }); e.Rel16("hle");         // cmp ah,4Fh / jne hle
    e.Bytes({ 0x3C, 0x00, 0x0F, 0x84 }); e.Rel16("f00");
    e.Bytes({ 0x3C, 0x01, 0x0F, 0x84 }); e.Rel16("f01");
    e.Bytes({ 0x3C, 0x02, 0x0F, 0x84 }); e.Rel16("f02");
    e.Bytes({ 0x3C, 0x03, 0x0F, 0x84 }); e.Rel16("f03");
    e.Bytes({ 0x3C, 0x05, 0x0F, 0x84 }); e.Rel16("f05");
    e.Bytes({ 0x3C, 0x06, 0x0F, 0x84 }); e.Rel16("f06");
    e.Bytes({ 0x3C, 0x07, 0x0F, 0x84 }); e.Rel16("f07");
    e.Label("hle");
    e.Byte(0xEA); e.Word(int10); e.Word(0xF000);                        // jmp far F000:обработчик

    // 4F00: VbeInfoBlock -> ES:DI (512 байт, если там «VBE2», иначе 256)
    e.Label("f00");
    e.Bytes({ 0x51, 0x56, 0x57, 0x1E });                                // push cx si di ds
    e.Bytes({ 0xB9, 0x80, 0x00 });                                      // mov cx,128
    e.Bytes({ 0x26, 0x81, 0x3D, 0x56, 0x42 }); e.Byte(0x75); e.Rel8("f00copy");
    e.Bytes({ 0x26, 0x81, 0x7D, 0x02, 0x45, 0x32 }); e.Byte(0x75); e.Rel8("f00copy");
    e.Bytes({ 0xB9, 0x00, 0x01 });                                      // mov cx,256
    e.Label("f00copy");
    e.Bytes({ 0x0E, 0x1F, 0xBE, 0x00, 0x10, 0xFC, 0xF3, 0xA5 });         // push cs/pop ds, mov si,1000h, cld, rep movsw
    e.Bytes({ 0x1F, 0x5F, 0x5E, 0x59, 0xB8, 0x4F, 0x00, 0xCF });         // pop ds di si cx, mov ax,4Fh, iret

    // 4F01: сведения о режиме CX -> ES:DI
    e.Label("f01");
    e.Bytes({ 0x56, 0x53, 0x51, 0x57, 0x1E, 0x0E, 0x1F });              // push si bx cx di ds, ds = cs
    e.Bytes({ 0x81, 0xE1, 0xFF, 0x01, 0xBE, 0x00, 0x13 });              // and cx,1FFh, mov si,1300h
    e.Label("loop01");
    e.Bytes({ 0x8B, 0x1C, 0x83, 0xFB, 0xFF }); e.Byte(0x74); e.Rel8("fail01");
    e.Bytes({ 0x39, 0xCB }); e.Byte(0x74); e.Rel8("found01");
    e.Bytes({ 0x83, 0xC6, 0x04 }); e.Byte(0xEB); e.Rel8("loop01");
    e.Label("found01");
    e.Bytes({ 0x8B, 0x74, 0x02, 0xB9, 0x80, 0x00, 0xFC, 0xF3, 0xA5 });   // mov si,[si+2], mov cx,128, cld, rep movsw
    e.Bytes({ 0x1F, 0x5F, 0x59, 0x5B, 0x5E, 0xB8, 0x4F, 0x00, 0xCF });
    e.Label("fail01");
    e.Bytes({ 0x1F, 0x5F, 0x59, 0x5B, 0x5E, 0xB8, 0x4F, 0x01, 0xCF });

    // 4F02: режим BX (бит 15 — не очищать) -> регистры DISPI
    e.Label("f02");
    e.Bytes({ 0x56, 0x53, 0x51, 0x52, 0x1E, 0x0E, 0x1F });              // push si bx cx dx ds, ds = cs
    e.Bytes({ 0x89, 0xD9, 0x81, 0xE1, 0xFF, 0x01, 0x81, 0xF9, 0x00, 0x01, 0x0F, 0x82 }); e.Rel16("legacy02");
    e.Bytes({ 0xBE, 0x00, 0x13 });
    e.Label("loop02");
    e.Bytes({ 0x8B, 0x04, 0x3D, 0xFF, 0xFF, 0x0F, 0x84 }); e.Rel16("fail02");
    e.Bytes({ 0x39, 0xC8 }); e.Byte(0x74); e.Rel8("found02");
    e.Bytes({ 0x83, 0xC6, 0x04 }); e.Byte(0xEB); e.Rel8("loop02");
    e.Label("found02");
    e.Bytes({ 0x8B, 0x74, 0x02, 0xBA, 0xCE, 0x01 });                    // mov si,[si+2], mov dx,1CEh

    auto dispi = [&](uint8_t index, std::initializer_list<int> value)
    {
        e.Bytes({ 0xB8, index, 0x00, 0xEF, 0x42 });                     // mov ax,index / out dx,ax / inc dx
        e.Bytes(value);
        e.Bytes({ 0xEF, 0x4A });                                        // out dx,ax / dec dx
    };

    dispi(4, { 0x31, 0xC0 });                                           // выключить
    dispi(1, { 0x8B, 0x44, 0x12 });                                     // ширина [si+18]
    dispi(2, { 0x8B, 0x44, 0x14 });                                     // высота [si+20]
    dispi(3, { 0x31, 0xC0, 0x8A, 0x44, 0x19 });                         // бит на точку [si+25]
    dispi(6, { 0x8B, 0x44, 0x12 });                                     // виртуальная ширина
    dispi(8, { 0x31, 0xC0 });
    dispi(9, { 0x31, 0xC0 });
    dispi(4, { 0xB8, 0x41, 0x00, 0xF7, 0xC3, 0x00, 0x80, 0x74, 0x03, 0x0D, 0x80, 0x00 });   // 41h (+80h — не очищать)

    e.Bytes({ 0x1F, 0x5A, 0x59, 0x5B, 0x5E, 0xB8, 0x4F, 0x00, 0xCF });
    e.Label("fail02");
    e.Bytes({ 0x1F, 0x5A, 0x59, 0x5B, 0x5E, 0xB8, 0x4F, 0x01, 0xCF });
    e.Label("legacy02");
    e.Bytes({ 0x1F, 0x5A, 0x59, 0x5B, 0x5E }); e.Byte(0xE9); e.Rel16("hle");

    // 4F03: текущий режим по регистрам DISPI -> BX
    e.Label("f03");
    e.Bytes({ 0x56, 0x51, 0x52, 0x57, 0x1E, 0x0E, 0x1F });              // push si cx dx di ds, ds = cs
    e.Bytes({ 0xBA, 0xCE, 0x01, 0xB8, 0x04, 0x00, 0xEF, 0x42, 0xED, 0x4A });   // DISPI 4
    e.Bytes({ 0xA8, 0x01 }); e.Byte(0x75); e.Rel8("on03");
    e.Bytes({ 0xBB, 0x03, 0x00 }); e.Byte(0xEB); e.Rel8("done03");
    e.Label("on03");
    e.Bytes({ 0xB8, 0x01, 0x00, 0xEF, 0x42, 0xED, 0x4A, 0x89, 0xC1 });   // cx = ширина
    e.Bytes({ 0xB8, 0x03, 0x00, 0xEF, 0x42, 0xED, 0x4A, 0x88, 0xC3 });   // bl = бит на точку
    e.Bytes({ 0xB8, 0x02, 0x00, 0xEF, 0x42, 0xED, 0x4A });               // ax = высота
    e.Bytes({ 0xBE, 0x00, 0x13 });
    e.Label("loop03");
    e.Bytes({ 0x83, 0x3C, 0xFF }); e.Byte(0x74); e.Rel8("none03");
    e.Bytes({ 0x8B, 0x7C, 0x02, 0x39, 0x4D, 0x12 }); e.Byte(0x75); e.Rel8("next03");
    e.Bytes({ 0x39, 0x45, 0x14 }); e.Byte(0x75); e.Rel8("next03");
    e.Bytes({ 0x38, 0x5D, 0x19 }); e.Byte(0x75); e.Rel8("next03");
    e.Bytes({ 0x8B, 0x1C, 0x81, 0xCB, 0x00, 0x40 }); e.Byte(0xEB); e.Rel8("done03");
    e.Label("next03");
    e.Bytes({ 0x83, 0xC6, 0x04 }); e.Byte(0xEB); e.Rel8("loop03");
    e.Label("none03");
    e.Bytes({ 0xBB, 0x7F, 0x41 });                                      // свой режим 17Fh + LFB
    e.Label("done03");
    e.Bytes({ 0x1F, 0x5F, 0x5A, 0x59, 0x5E, 0xB8, 0x4F, 0x00, 0xCF });

    // 4F05: окно банка (BH=0 — установить DX, BH=1 — прочитать в DX) -> DISPI 5
    e.Label("f05");
    e.Bytes({ 0x52, 0x50, 0xBA, 0xCE, 0x01, 0xB8, 0x05, 0x00, 0xEF, 0x42, 0x80, 0xFF, 0x01 }); e.Byte(0x74); e.Rel8("get05");
    e.Bytes({ 0x58, 0x58, 0x50, 0xEF, 0x5A, 0xB8, 0x4F, 0x00, 0xCF });   // pop ax, pop ax (банк), push ax, out, pop dx
    e.Label("get05");
    e.Bytes({ 0xED, 0x5A, 0x5A, 0x89, 0xC2, 0xB8, 0x4F, 0x00, 0xCF });   // in ax,dx, pop dx x2, mov dx,ax

    // 4F06: длина строки (BL=0 — задать CX точек), ответ: BX байт, CX точек, DX строк
    e.Label("f06");
    e.Bytes({ 0x80, 0xFB, 0x00 }); e.Byte(0x75); e.Rel8("get06");
    e.Bytes({ 0x52, 0xBA, 0xCE, 0x01, 0xB8, 0x06, 0x00, 0xEF, 0x42, 0x89, 0xC8, 0xEF, 0x5A });
    e.Label("get06");
    e.Bytes({ 0xBA, 0xCE, 0x01, 0xB8, 0x06, 0x00, 0xEF, 0x42, 0xED, 0x89, 0xC1, 0x4A });     // cx = DISPI 6
    e.Bytes({ 0xB8, 0x03, 0x00, 0xEF, 0x42, 0xED, 0x05, 0x07, 0x00, 0xC1, 0xE8, 0x03 });    // ax = (бит + 7) / 8
    e.Bytes({ 0xF7, 0xE1, 0x89, 0xC3 });                                                    // bx = cx * ax
    e.Bytes({ 0xBA, 0xCE, 0x01, 0xB8, 0x02, 0x00, 0xEF, 0x42, 0xED, 0x89, 0xC2, 0xB8, 0x4F, 0x00, 0xCF });

    // 4F07: начало показа (BL=0/80h — задать CX, DX; BL=1 — прочитать)
    e.Label("f07");
    e.Bytes({ 0xF6, 0xC3, 0x01 }); e.Byte(0x75); e.Rel8("get07");
    e.Bytes({ 0x52, 0x51, 0xBA, 0xCE, 0x01, 0xB8, 0x08, 0x00, 0xEF, 0x42, 0x58, 0xEF, 0x4A });
    e.Bytes({ 0xB8, 0x09, 0x00, 0xEF, 0x42, 0x58, 0xEF, 0x89, 0xC2, 0xB8, 0x4F, 0x00, 0xCF });
    e.Label("get07");
    e.Bytes({ 0xBA, 0xCE, 0x01, 0xB8, 0x08, 0x00, 0xEF, 0x42, 0xED, 0x89, 0xC1, 0x4A });
    e.Bytes({ 0xB8, 0x09, 0x00, 0xEF, 0x42, 0xED, 0x89, 0xC2, 0x30, 0xFF, 0xB8, 0x4F, 0x00, 0xCF });

    if (!e.Finish())
    {
        return;     // ошибка сборки кода (не должно случаться): остаётся переход в BIOS
    }

    std::memcpy(video + 0x100, e.code.data(), std::min<size_t>(e.code.size(), 0xF00));
}


void PcBios::Vesa()
{
    PcCpu& c = Cpu();

    uint8_t function = AL;
    uint32_t vramBytes = m.pci.vramBytes;

    auto fits = [&](const VbeMode& mode)
    {
        return mode.width > 0 && (uint64_t)mode.width * mode.height * (mode.bpp / 8) <= vramBytes;
    };

    auto find = [&](uint16_t number) -> const VbeMode*
    {
        for (const VbeMode& mode : VbeModes)
        {
            if (mode.number == (number & 0x1FF) && fits(mode))
            {
                return &mode;
            }
        }

        return nullptr;
    };

    auto ok = [&]() { c.SetReg16(PcCpu::EAX, 0x004F); };
    auto fail = [&]() { c.SetReg16(PcCpu::EAX, 0x014F); };

    uint32_t dest = c.seg[PcCpu::ES].base + c.Reg16(PcCpu::EDI);

    switch (function)
    {
    case 0x00:      // сведения о контроллере
    {
        // строки и список режимов (в ПЗУ, чтобы указатели оставались верными)
        auto romText = [&](uint16_t off, const char* s)
        {
            std::memcpy(m.ram + 0xF0000 + off, s, std::strlen(s) + 1);
        };

        romText(VbeOem, "Dimobox VBE 2.0");
        romText(VbeVendor, "DimoboxCore");
        romText(VbeProduct, "Dimobox Virtual VGA");
        romText(VbeRevision, "1.0");

        uint16_t* list = (uint16_t*)(m.ram + 0xF0000 + VbeModeList);
        int n = 0;

        for (const VbeMode& mode : VbeModes)
        {
            if (fits(mode))
            {
                list[n++] = mode.number;
            }
        }

        list[n] = 0xFFFF;

        bool vbe2 = c.ReadLin8(dest) == 'V' && c.ReadLin8(dest + 1) == 'B' &&
            c.ReadLin8(dest + 2) == 'E' && c.ReadLin8(dest + 3) == '2';

        int size = vbe2 ? 512 : 256;

        for (int i = 0; i < size; i++)
        {
            c.WriteLin8(dest + i, 0);
        }

        c.WriteLin8(dest + 0, 'V');
        c.WriteLin8(dest + 1, 'E');
        c.WriteLin8(dest + 2, 'S');
        c.WriteLin8(dest + 3, 'A');
        c.WriteLin16(dest + 4, 0x0200);
        c.WriteLin16(dest + 6, VbeOem);
        c.WriteLin16(dest + 8, 0xF000);
        c.WriteLin32(dest + 10, 0x00000001);    // DAC с переключаемой шириной
        c.WriteLin16(dest + 14, VbeModeList);
        c.WriteLin16(dest + 16, 0xF000);
        c.WriteLin16(dest + 18, (uint16_t)(vramBytes / 65536));

        if (vbe2)
        {
            c.WriteLin16(dest + 20, 0x0100);
            c.WriteLin16(dest + 22, VbeVendor);
            c.WriteLin16(dest + 24, 0xF000);
            c.WriteLin16(dest + 26, VbeProduct);
            c.WriteLin16(dest + 28, 0xF000);
            c.WriteLin16(dest + 30, VbeRevision);
            c.WriteLin16(dest + 32, 0xF000);
        }

        ok();
        return;
    }

    case 0x01:      // сведения о режиме
    {
        const VbeMode* mode = find(c.Reg16(PcCpu::ECX));

        if (!mode)
        {
            fail();
            return;
        }

        int bytes = mode->bpp / 8;
        uint32_t pitch = (uint32_t)mode->width * bytes;

        for (int i = 0; i < 256; i++)
        {
            c.WriteLin8(dest + i, 0);
        }

        c.WriteLin16(dest + 0, 0x009B);         // есть, цвет, графика, линейный буфер
        c.WriteLin8(dest + 2, 0x07);            // окно A: чтение и запись
        c.WriteLin16(dest + 4, 64);             // шаг окна, КБ
        c.WriteLin16(dest + 6, 64);             // размер окна, КБ
        c.WriteLin16(dest + 8, 0xA000);
        c.WriteLin16(dest + 16, (uint16_t)pitch);
        c.WriteLin16(dest + 18, (uint16_t)mode->width);
        c.WriteLin16(dest + 20, (uint16_t)mode->height);
        c.WriteLin8(dest + 22, 8);
        c.WriteLin8(dest + 23, 16);
        c.WriteLin8(dest + 24, 1);
        c.WriteLin8(dest + 25, (uint8_t)mode->bpp);
        c.WriteLin8(dest + 26, 1);
        c.WriteLin8(dest + 27, mode->bpp == 8 ? 4 : 6);    // упакованные точки / прямой цвет

        uint32_t pages = vramBytes / (pitch * mode->height);

        c.WriteLin8(dest + 29, (uint8_t)(pages > 1 ? (pages > 255 ? 254 : pages - 1) : 0));
        c.WriteLin8(dest + 30, 1);

        if (mode->bpp == 16)
        {
            // RGB 5:6:5
            const uint8_t masks[8] = { 5, 11, 6, 5, 5, 0, 0, 0 };

            for (int i = 0; i < 8; i++)
            {
                c.WriteLin8(dest + 31 + i, masks[i]);
            }
        }
        else if (mode->bpp == 32)
        {
            // XRGB 8:8:8:8
            const uint8_t masks[8] = { 8, 16, 8, 8, 8, 0, 8, 24 };

            for (int i = 0; i < 8; i++)
            {
                c.WriteLin8(dest + 31 + i, masks[i]);
            }
        }

        c.WriteLin32(dest + 40, m.lfb);
        c.WriteLin16(dest + 50, (uint16_t)pitch);
        c.WriteLin8(dest + 52, 0);
        c.WriteLin8(dest + 53, 0);

        ok();
        return;
    }

    case 0x02:      // установить режим
    {
        uint16_t number = c.Reg16(PcCpu::EBX);

        if ((number & 0x1FF) < 0x100)
        {
            SetVideoMode((uint8_t)(number & 0x7F), !(number & 0x8000));
            ok();
            return;
        }

        const VbeMode* mode = find(number);

        if (!mode)
        {
            fail();
            return;
        }

        // как у VGA BIOS: обычные регистры от режима 13h, сверху — VBE
        SetVideoMode(0x13, true);

        PcVga::Vbe& vbe = m.vga.vbe;

        vbe.enabled = true;
        vbe.mode = (uint16_t)(number & 0x1FF);
        vbe.width = mode->width;
        vbe.height = mode->height;
        vbe.bpp = mode->bpp;
        vbe.pitch = (uint32_t)mode->width * (mode->bpp / 8);
        vbe.start = 0;
        vbe.bank = 0;

        m.vga.mode = 0x7F;      // не BIOS-режим: окно рисует по VBE

        // регистры Cirrus — для режимов, которые помещаются в её 4 МБ (иначе только VBE)
        if (m.cirrus.enabled && (uint32_t)mode->width * mode->height * (mode->bpp / 8) + 0x4000 <= m.cirrus.vramSize)
        {
            m.cirrus.ProgramMode(mode->width, mode->height, mode->bpp);
        }

        if (!(number & 0x8000))
        {
            std::fill(m.vram.begin(), m.vram.end(), (uint8_t)0);
        }

        SetBda8(0x49, 0x7F);

        ok();
        return;
    }

    case 0x03:      // текущий режим
        c.SetReg16(PcCpu::EBX, m.vga.vbe.enabled ? m.vga.vbe.mode : Bda8(0x49));
        ok();
        return;

    case 0x05:      // окно-банк
    {
        if (BH == 0)
        {
            uint32_t bank = c.Reg16(PcCpu::EDX);

            if ((size_t)bank * 65536 >= m.vram.size())
            {
                fail();
                return;
            }

            m.vga.vbe.bank = bank;
        }
        else
        {
            c.SetReg16(PcCpu::EDX, (uint16_t)m.vga.vbe.bank);
        }

        ok();
        return;
    }

    case 0x06:      // длина строки
    {
        PcVga::Vbe& vbe = m.vga.vbe;

        if (!vbe.enabled)
        {
            fail();
            return;
        }

        int bytes = vbe.bpp / 8;

        if (BL == 0)
        {
            vbe.pitch = (uint32_t)c.Reg16(PcCpu::ECX) * bytes;
        }
        else if (BL == 2)
        {
            vbe.pitch = c.Reg16(PcCpu::ECX);
        }

        if (vbe.pitch < (uint32_t)vbe.width * bytes)
        {
            vbe.pitch = (uint32_t)vbe.width * bytes;
        }

        uint32_t pitch = BL == 3 ? 0xFFFF : vbe.pitch;

        c.SetReg16(PcCpu::EBX, (uint16_t)pitch);
        c.SetReg16(PcCpu::ECX, (uint16_t)(pitch / bytes));
        c.SetReg16(PcCpu::EDX, (uint16_t)(m.vram.size() / pitch));
        ok();
        return;
    }

    case 0x07:      // начало кадра (прокрутка, двойная буферизация)
    {
        PcVga::Vbe& vbe = m.vga.vbe;

        if (!vbe.enabled)
        {
            fail();
            return;
        }

        int bytes = vbe.bpp / 8;

        if (BL == 0x00 || BL == 0x80)
        {
            vbe.start = (uint32_t)c.Reg16(PcCpu::EDX) * vbe.pitch + (uint32_t)c.Reg16(PcCpu::ECX) * bytes;
        }
        else
        {
            BH = 0;
            c.SetReg16(PcCpu::ECX, (uint16_t)((vbe.start % vbe.pitch) / bytes));
            c.SetReg16(PcCpu::EDX, (uint16_t)(vbe.start / vbe.pitch));
        }

        ok();
        return;
    }

    case 0x08:      // ширина ЦАП: всегда 6 бит
        BH = 6;
        ok();
        return;

    case 0x09:      // палитра 256 цветов: B, G, R, 0 на элемент
    {
        uint32_t first = c.Reg16(PcCpu::EDX);
        uint32_t count = c.Reg16(PcCpu::ECX);

        for (uint32_t i = 0; i < count && first + i < 256; i++)
        {
            for (int k = 0; k < 3; k++)
            {
                if (BL == 0x00 || BL == 0x80)
                {
                    m.vga.dac[first + i][2 - k] = c.ReadLin8(dest + i * 4 + k) & 0x3F;
                }
                else
                {
                    c.WriteLin8(dest + i * 4 + k, m.vga.dac[first + i][2 - k]);
                }
            }
        }

        ok();
        return;
    }

    default:
        fail();
        return;
    }
}


// ============================================================
// Мышь PS/2 через BIOS (INT 15h C2h, IRQ12)
// ============================================================

// EBDA там, куда указывает 40:0E: IO.SYS Windows 9x переносит её из 9FC00h в нижнюю память
uint8_t* PcBios::Ebda()
{
    uint32_t base = (uint32_t)Bda16(0x0E) << 4;

    return m.ram + (base >= 0x500 && base <= 0x9FC00 ? base : 0x9FC00);
}


void PcBios::MouseServices()
{
    PcCpu& c = Cpu();

    uint8_t* ebda = Ebda();

    if (pcTrace)
    {
        std::fprintf(pcTrace, "int15 C2%02X bx=%04X es=%04X\n", AL, c.Reg16(PcCpu::EBX), c.seg[PcCpu::ES].sel);
    }

    auto done = [&]()
    {
        AH = 0;
        SetCarry(false);
    };

    switch (AL)
    {
    case 0x00:      // включить (BH = 1) или выключить (BH = 0)
        if (BH == 1 && !(ebda[0x27] & 0x80))
        {
            // без обработчика включать нечего
            AH = 0x05;
            SetCarry(true);
            return;
        }

        ebda[0x26] = 0;
        ebda[0x27] = (uint8_t)(BH ? (ebda[0x27] | 0x40) : (ebda[0x27] & ~0x40));

        m.kbc.BiosMouse(BH != 0);
        done();
        return;

    case 0x01:      // сброс
        m.kbc.BiosMouseReset();
        m.kbc.BiosMouse(false);

        ebda[0x26] = 0;
        ebda[0x27] &= (uint8_t)~0x40;

        BH = 0x00;
        BL = 0xAA;
        done();
        return;

    case 0x02:      // частота
    case 0x03:      // разрешение
        done();
        return;

    case 0x04:      // тип устройства
        BH = m.kbc.MouseId();
        done();
        return;

    case 0x05:      // инициализация (BH — размер пакета)
        ebda[0x26] = 0;
        done();
        return;

    case 0x06:      // состояние и масштаб
        if (BH == 0)
        {
            BL = (ebda[0x27] & 0x40) ? 0x20 : 0x00;
            CL = 0x02;
            DL = 100;
        }

        done();
        return;

    case 0x07:      // обработчик ES:BX
    {
        uint16_t off = c.Reg16(PcCpu::EBX);
        uint16_t segment = c.seg[PcCpu::ES].sel;

        std::memcpy(ebda + 0x22, &off, 2);
        std::memcpy(ebda + 0x24, &segment, 2);

        if (off == 0 && segment == 0)
        {
            ebda[0x27] &= (uint8_t)~0x80;
        }
        else
        {
            ebda[0x27] |= 0x80;
        }

        done();
        return;
    }

    default:
        AH = 0x01;
        SetCarry(true);
        return;
    }
}


void PcBios::MouseIrq()
{
    PcCpu& c = Cpu();

    uint8_t* ebda = Ebda();

    uint8_t value = m.kbc.ReadData();

    c.SetReg16(PcCpu::EAX, 0);

    int index = ebda[0x26];

    // первый байт пакета всегда с битом 3: иначе ждём начала следующего
    if (index == 0 && !(value & 0x08))
    {
        return;
    }

    ebda[0x28 + index] = value;

    // оболочка Dimobox Core включает колесо (IntelliMouse): четвёртый байт — прокрутка
    int packet = (applet == Applet::Gui || applet == Applet::Setup) && m.kbc.MouseId() == 3 ? 4 : 3;

    if (++index < packet)
    {
        ebda[0x26] = (uint8_t)index;
        return;
    }

    ebda[0x26] = 0;

    // графическая оболочка Dimobox Core сама получает движения мыши
    if (applet == Applet::Gui)
    {
        uint8_t status = ebda[0x28];

        int dx = (status & 0x10) ? (int)ebda[0x29] - 256 : (int)ebda[0x29];
        int dy = (status & 0x20) ? (int)ebda[0x2A] - 256 : (int)ebda[0x2A];

        int wheel = packet == 4 ? (int)(int8_t)(uint8_t)(ebda[0x2B] << 4) >> 4 : 0;

        gui->MousePacket(status & 7, dx, dy, wheel);
        return;
    }

    // BIOS Setup: курсор и щелчки по пунктам
    if (applet == Applet::Setup)
    {
        uint8_t status = ebda[0x28];

        int dx = (status & 0x10) ? (int)ebda[0x29] - 256 : (int)ebda[0x29];
        int dy = (status & 0x20) ? (int)ebda[0x2A] - 256 : (int)ebda[0x2A];
        int wheel = packet == 4 ? (int)(int8_t)(uint8_t)(ebda[0x2B] << 4) >> 4 : 0;

        SetupMouse(status & 7, dx, dy, wheel);
        return;
    }

    if ((ebda[0x27] & 0xC0) != 0xC0)
    {
        return;
    }

    c.LoadSegReal(PcCpu::DS, Bda16(0x0E));
    c.SetReg16(PcCpu::EBX, ebda[0x28]);
    c.SetReg16(PcCpu::ECX, ebda[0x29]);
    c.SetReg16(PcCpu::EDX, ebda[0x2A]);
    c.SetReg16(PcCpu::EAX, 1);
}

bool PcBios::SetVesaMode(uint16_t number)
{
    for (const VbeMode& mode : VbeModes)
    {
        if (mode.number != number || mode.width == 0 || (uint64_t)mode.width * mode.height * (mode.bpp / 8) > m.vram.size())
        {
            continue;
        }

        SetVideoMode(0x13, true);

        PcVga::Vbe& vbe = m.vga.vbe;

        vbe.enabled = true;
        vbe.mode = number;
        vbe.width = mode.width;
        vbe.height = mode.height;
        vbe.bpp = mode.bpp;
        vbe.pitch = (uint32_t)mode.width * (mode.bpp / 8);
        vbe.start = 0;
        vbe.bank = 0;

        m.vga.mode = 0x7F;

        std::fill(m.vram.begin(), m.vram.end(), (uint8_t)0);

        SetBda8(0x49, 0x7F);

        return true;
    }

    return false;
}


// ============================================================
// Secure Boot: хэши загрузчиков
// ============================================================

bool PcBios::BootCode(const std::string& device, std::vector<uint8_t>& code)
{
    code.assign(512, 0);

    if (device == "floppy")
    {
        return m.floppy[0].IsOpen() && m.floppy[0].Read(0, 1, code.data());
    }

    if (device == "hdd")
    {
        PcDisk* disk = BiosHdd(0);
        return disk && disk->Read(0, 1, code.data()) && code[510] == 0x55 && code[511] == 0xAA;
    }

    if (device == "usb")
    {
        return m.usbDisk.IsOpen() && m.usbDisk.Read(0, 1, code.data()) && code[510] == 0x55 && code[511] == 0xAA;
    }

    PcCdrom& cd = m.cdrom;

    std::vector<uint8_t> s(2048);

    if (!cd.IsOpen() || !cd.Read(17, 1, s.data()) || std::memcmp(&s[7], "EL TORITO SPECIFICATION", 23) != 0)
    {
        return false;
    }

    uint32_t catalog = s[0x47] | (s[0x48] << 8) | (s[0x49] << 16) | ((uint32_t)s[0x4A] << 24);

    if (!cd.Read(catalog, 1, s.data()) || s[32] != 0x88)
    {
        return false;
    }

    uint32_t rba = s[40] | (s[41] << 8) | (s[42] << 16) | ((uint32_t)s[43] << 24);

    if (!cd.Read(rba, 1, s.data()))
    {
        return false;
    }

    std::memcpy(code.data(), s.data(), 512);
    return true;
}


std::string PcBios::BootHash(const std::vector<uint8_t>& code)
{
    // FNV-1a, 64 бита
    uint64_t h = 0xCBF29CE484222325ull;

    for (uint8_t b : code)
    {
        h = (h ^ b) * 0x100000001B3ull;
    }

    char text[17];

    std::snprintf(text, sizeof(text), "%016llx", (unsigned long long)h);

    return text;
}


bool PcBios::Trusted(const std::string& device)
{
    if (!m.config.secureBoot)
    {
        return true;
    }

    std::vector<uint8_t> code;

    if (!BootCode(device, code))
    {
        return true;        // загружать нечего — проверять тоже
    }

    if (m.config.secureDb.find(BootHash(code)) != std::string::npos)
    {
        return true;
    }

    secureViolation = device == "hdd" ? "hard disk C:" : device == "usb" ? "USB flash drive" : (device == "cd" ? "CD/DVD" : "floppy A:");

    Print("Secure Boot: the boot loader on " + secureViolation + " is not enrolled\r\n", 0x0C);

    return false;
}


// ============================================================
// PCI BIOS (INT 1Ah AH=B1h)
// ============================================================

void PcBios::PciBios()
{
    PcCpu& c = Cpu();
    PcPci& pci = m.pci;
    if (!pci.enabled)
    {
        AH = 0x81;
        SetCarry(true);
        return;
    }

    int bus = c.Reg8(7);
    int devfn = c.Reg8(3);
    int reg = c.Reg16(PcCpu::EDI) & 0xFF;

    auto ok = [&]() { AH = 0x00; SetCarry(false); };
    auto fail = [&](uint8_t code) { AH = code; SetCarry(true); };

    switch (AL)
    {
    case 0x01:      // проверка установки: механизм 1, версия 2.10, одна шина
        c.r[PcCpu::EDX] = 0x20494350;       // "PCI "
        c.r[PcCpu::EDI] = 0;
        AL = 0x01;
        c.Reg8(7) = 0x02;
        c.Reg8(3) = 0x10;
        c.Reg8(1) = 0x00;
        ok();
        return;

    case 0x02:      // найти устройство: CX — устройство, DX — производитель, SI — номер
    {
        int found = pci.Find(c.Reg16(PcCpu::EDX), c.Reg16(PcCpu::ECX), c.Reg16(PcCpu::ESI));

        if (found < 0)
        {
            fail(0x86);
            return;
        }

        c.Reg8(7) = 0;
        c.Reg8(3) = (uint8_t)found;
        ok();
        return;
    }

    case 0x03:      // найти по классу: ECX — класс, SI — номер
    {
        int found = pci.FindClass(c.r[PcCpu::ECX], c.Reg16(PcCpu::ESI));

        if (found < 0)
        {
            fail(0x86);
            return;
        }

        c.Reg8(7) = 0;
        c.Reg8(3) = (uint8_t)found;
        ok();
        return;
    }

    case 0x08: c.Reg8(1) = (uint8_t)pci.ReadConfig(bus, devfn, reg, 1); ok(); return;
    case 0x09: c.SetReg16(PcCpu::ECX, (uint16_t)pci.ReadConfig(bus, devfn, reg & 0xFE, 2)); ok(); return;
    case 0x0A: c.r[PcCpu::ECX] = pci.ReadConfig(bus, devfn, reg & 0xFC, 4); ok(); return;
    case 0x0B: pci.WriteConfig(bus, devfn, reg, c.Reg8(1), 1); ok(); return;
    case 0x0C: pci.WriteConfig(bus, devfn, reg & 0xFE, c.Reg16(PcCpu::ECX), 2); ok(); return;
    case 0x0D: pci.WriteConfig(bus, devfn, reg & 0xFC, c.r[PcCpu::ECX], 4); ok(); return;

    default:
        fail(0x81);     // функция не поддерживается
        return;
    }
}


// клавиша как у INT 16h по скан-коду набора 1 и модификаторам (графическая оболочка в DimoboxOS)
uint16_t PcBiosKeyCode(uint8_t scan, bool extended, bool shift, bool ctrl, bool alt, bool caps)
{
    if (extended)
    {
        for (const GrayKey& g : GrayKeys)
        {
            if (g.scan == scan)
            {
                return alt ? g.alt : (ctrl ? g.ctrl : g.normal);
            }
        }
    }

    if (scan >= 0x59)
    {
        return 0;
    }

    const uint16_t* row = KeyTable[scan];

    if (alt)
    {
        return row[3];
    }

    if (ctrl)
    {
        return row[2];
    }

    uint8_t ascii = (uint8_t)row[0];

    if (ascii >= 'a' && ascii <= 'z' && caps)
    {
        shift = !shift;
    }

    return shift ? row[1] : row[0];
}



// Windows 95/98/ME показывают при загрузке анимированный логотип (палитра крутится по таймеру в DOS-части
// системы). С ним VDD после запуска графической оболочки отдаёт драйверу VGA неверное состояние регистров
// (маска битов 00): всё рисуется «в пустоту», экран после логотипа чёрный, хотя Windows работает и ждёт ввода.
// Без логотипа (Logo=0 в MSDOS.SYS) всё рисуется. Поэтому перед загрузкой с диска C: в MSDOS.SYS Windows 9x
// дописывается Logo=0, если строки Logo= там ещё нет (своё значение пользователя не трогаем).
void PcBios::Win9xLogoFix()
{
    if (!m.config.win9xLogoFix || m.hdd[0].readOnly)
    {
        return;
    }

    std::vector<std::unique_ptr<PcVolume>> volumes = OpenDiskVolumes(m.hdd[0]);

    if (volumes.empty())
    {
        return;
    }

    PcVolume& volume = *volumes[0];
    std::vector<uint8_t> data;

    if (!volume.ReadFile("\\MSDOS.SYS", data) || data.size() > 64 * 1024)
    {
        return;
    }

    std::string text(data.begin(), data.end());
    std::string upper = text;

    for (char& c : upper)
    {
        c = (char)std::toupper((unsigned char)c);
    }

    size_t options = upper.find("[OPTIONS]");

    // MSDOS.SYS Windows 9x — текстовый, с разделом [Options]; у MS-DOS 6 он двоичный
    if (options == std::string::npos || upper.find("\nLOGO=") != std::string::npos || upper.find("[PATHS]") == std::string::npos)
    {
        return;
    }

    size_t lineEnd = text.find('\n', options);

    if (lineEnd == std::string::npos)
    {
        return;
    }

    text.insert(lineEnd + 1, "Logo=0\r\n");

    std::vector<uint8_t> patched(text.begin(), text.end());

    if (volume.WriteFile("\\MSDOS.SYS", patched))
    {
        m.hdd[0].Flush();
    }
}
