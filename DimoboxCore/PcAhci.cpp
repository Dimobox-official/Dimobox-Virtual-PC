#include "PcAhci.h"
#include "PcMachine.h"

#include <cstring>
#include <vector>


namespace
{

    void PutString(uint16_t* words, int first, int count, const char* text)
    {
        // строки IDENTIFY: пары символов, первый — в старшем байте, остаток — пробелы
        size_t length = std::strlen(text);

        for (int i = 0; i < count; i++)
        {
            char a = (size_t)(i * 2) < length ? text[i * 2] : ' ';
            char b = (size_t)(i * 2 + 1) < length ? text[i * 2 + 1] : ' ';

            words[first + i] = (uint16_t)(((uint8_t)a << 8) | (uint8_t)b);
        }}

}



void PcAhci::Reset()
{
    ghc = 0x80000000;
    is = 0;
    clb = clbu = fb = fbu = 0;
    pxIs = pxIe = pxCmd = 0;
    tfd = 0x50;
    sctl = serr = sact = ci = 0;
}


void PcAhci::Identify(uint8_t* data)
{
    uint16_t w[256] = {};

    uint64_t sectors = disk ? disk->sectors : 0;
    uint32_t chs = (uint32_t)std::min<uint64_t>(sectors, 16383ull * 16 * 63);

    w[0] = 0x0040;                          // несъёмный диск
    w[1] = (uint16_t)std::min<uint64_t>(16383, chs / (16 * 63));
    w[3] = 16;
    w[6] = 63;
    PutString(w, 10, 10, "DMBX0001");
    PutString(w, 23, 4, "1.0");
    PutString(w, 27, 20, "Dimobox SATA Disk");
    w[47] = 0x8010;                         // до 16 секторов в блоке
    w[49] = 0x0300;                         // LBA, DMA
    w[53] = 0x0006;
    w[54] = w[1];
    w[55] = 16;
    w[56] = 63;
    w[57] = (uint16_t)chs;
    w[58] = (uint16_t)(chs >> 16);
    w[59] = 0x0110;

    uint32_t lba28 = (uint32_t)std::min<uint64_t>(sectors, 0x0FFFFFFF);

    w[60] = (uint16_t)lba28;
    w[61] = (uint16_t)(lba28 >> 16);
    w[63] = 0x0407;                         // MWDMA 0..2, выбран 2
    w[64] = 0x0003;
    w[65] = w[66] = w[67] = w[68] = 120;
    w[75] = 0;
    w[76] = 0x0006;                         // SATA 1.5 и 3 Гбит/с
    w[80] = 0x01F0;                         // ATA/ATAPI-4..8
    w[81] = 0x0029;
    w[82] = 0x4060;                         // кэш записи, упреждение
    w[83] = 0x7400;                         // LBA48, FLUSH CACHE EXT
    w[84] = 0x4000;
    w[85] = 0x4060;
    w[86] = 0x3400;
    w[87] = 0x4000;
    w[88] = 0x207F;                         // UDMA 0..6, выбран 5
    w[93] = 0x0000;
    w[100] = (uint16_t)sectors;
    w[101] = (uint16_t)(sectors >> 16);
    w[102] = (uint16_t)(sectors >> 32);
    w[103] = (uint16_t)(sectors >> 48);
    w[106] = 0x4000;                        // логический сектор 512 байт
    w[217] = 0x0001;                        // не вращается (SSD)

    std::memcpy(data, w, 512);
}


uint32_t PcAhci::Read(uint32_t offset)
{
    switch (offset)
    {
    // HBA: 32 слота команд, Gen 3, только AHCI, один порт
    case 0x00: return (31u << 8) | (3u << 20) | (1u << 18) | (1u << 13);
    case 0x04: return ghc;
    case 0x08: return is;
    case 0x0C: return 1;                    // порт 0
    case 0x10: return 0x00010300;           // AHCI 1.3
    case 0x24: return 0;
    case 0x28: return 0;
    default: break;
    }

    if (offset < 0x100 || offset >= 0x180)
    {
        return 0;
    }

    switch (offset - 0x100)
    {
    case 0x00: return clb;
    case 0x04: return clbu;
    case 0x08: return fb;
    case 0x0C: return fbu;
    case 0x10: return pxIs;
    case 0x14: return pxIe;
    case 0x18:
        // FR и CR повторяют FRE и ST
        return (pxCmd & ~0xC000u) | ((pxCmd & 0x10) ? 0x4000u : 0) | ((pxCmd & 1) ? 0x8000u : 0) | (disk ? 0 : 0);
    case 0x20: return tfd;
    case 0x24: return disk ? 0x00000101 : 0xFFFFFFFF;
    case 0x28: return disk ? 0x00000123 : 0;     // устройство есть, 3 Гбит/с, активно
    case 0x2C: return sctl;
    case 0x30: return serr;
    case 0x34: return sact;
    case 0x38: return ci;
    default: return 0;
    }
}


void PcAhci::Write(uint32_t offset, uint32_t value)
{
    switch (offset)
    {
    case 0x04:
        if (value & 1)
        {
            Reset();            // сброс HBA
            return;
        }

        ghc = 0x80000000 | (value & 0x2);
        UpdateIrq();
        return;

    case 0x08:
        is &= ~value;
        UpdateIrq();
        return;

    default:
        break;
    }

    if (offset < 0x100 || offset >= 0x180)
    {
        return;
    }

    switch (offset - 0x100)
    {
    case 0x00: clb = value & ~0x3FFu; return;
    case 0x04: clbu = value; return;
    case 0x08: fb = value & ~0xFFu; return;
    case 0x0C: fbu = value; return;

    case 0x10:
        pxIs &= ~value;

        if (!(pxIs & pxIe))
        {
            is &= ~1u;
        }

        UpdateIrq();
        return;

    case 0x14:
        pxIe = value & 0xFDC000FF;
        UpdateIrq();
        return;

    case 0x18:
        pxCmd = (pxCmd & 0xC000) | (value & 0xF3FF0F17);

        if (!(pxCmd & 1))
        {
            ci = 0;
        }

        ProcessCommands();
        return;

    case 0x2C:
        sctl = value;
        return;

    case 0x30:
        serr &= ~value;
        return;

    case 0x34:
        sact |= value;
        return;

    case 0x38:
        ci |= value;
        ProcessCommands();
        return;

    default:
        return;
    }
}


void PcAhci::ProcessCommands()
{
    if (!(pxCmd & 1))
    {
        return;
    }

    for (int slot = 0; slot < 32; slot++)
    {
        if (ci & (1u << slot))
        {
            Execute(slot);
            ci &= ~(1u << slot);
        }
    }
}


void PcAhci::Complete(bool error, bool pio)
{
    tfd = error ? 0x0441 : 0x0050;       // ERR + ABRT или DRDY

    if (pxCmd & 0x10)
    {
        uint64_t fisBase = ((uint64_t)fbu << 32) | fb;

        // D2H Register FIS (+40h) и для PIO — PIO Setup FIS (+20h)
        uint8_t d2h[20] = {};

        d2h[0] = 0x34;
        d2h[1] = 0x40;
        d2h[2] = (uint8_t)tfd;
        d2h[3] = (uint8_t)(tfd >> 8);

        m.MemWrite(fisBase + 0x40, d2h, sizeof(d2h));

        if (pio)
        {
            uint8_t ps[20] = {};

            ps[0] = 0x5F;
            ps[1] = 0x60;
            ps[2] = (uint8_t)tfd;
            ps[3] = (uint8_t)(tfd >> 8);

            m.MemWrite(fisBase + 0x20, ps, sizeof(ps));
        }
    }

    pxIs |= error ? (1u << 30) : (pio ? 0x3u : 0x1u);     // TFES или DHRS (+PSS)

    if (pxIs & pxIe)
    {
        is |= 1;
    }

    UpdateIrq();
}


void PcAhci::UpdateIrq()
{
    if ((ghc & 2) && (is & 1))
    {
        m.RaiseIrq(Irq);
    }
}


void PcAhci::Execute(int slot)
{
    uint64_t listBase = ((uint64_t)clbu << 32) | clb;

    uint8_t header[32];

    m.MemRead(listBase + (uint64_t)slot * 32, header, 32);

    uint32_t dw0;
    uint32_t ctba, ctbau;

    std::memcpy(&dw0, header, 4);
    std::memcpy(&ctba, header + 8, 4);
    std::memcpy(&ctbau, header + 12, 4);

    uint64_t table = ((uint64_t)ctbau << 32) | (ctba & ~0x7Fu);
    uint32_t prdtl = dw0 >> 16;

    uint8_t fis[64];

    m.MemRead(table, fis, 64);

    // список областей памяти (PRDT)
    struct Region
    {
        uint64_t address;
        uint32_t bytes;
    };

    std::vector<Region> regions;
    uint64_t capacity = 0;

    for (uint32_t i = 0; i < prdtl && i < 65535; i++)
    {
        uint8_t e[16];

        m.MemRead(table + 0x80 + (uint64_t)i * 16, e, 16);

        uint32_t dba, dbau, dbc;

        std::memcpy(&dba, e, 4);
        std::memcpy(&dbau, e + 4, 4);
        std::memcpy(&dbc, e + 12, 4);

        Region r{ ((uint64_t)dbau << 32) | (dba & ~1u), (dbc & 0x3FFFFF) + 1 };

        regions.push_back(r);
        capacity += r.bytes;
    }

    // перенос буфера в области PRDT и обратно
    auto scatter = [&](const uint8_t* data, uint64_t bytes)
    {
        uint64_t done = 0;

        for (const Region& r : regions)
        {
            if (done >= bytes)
            {
                break;
            }

            uint32_t n = (uint32_t)std::min<uint64_t>(r.bytes, bytes - done);

            m.MemWrite(r.address, data + done, n);
            done += n;
        }

        return done;
    };

    auto gather = [&](uint8_t* data, uint64_t bytes)
    {
        uint64_t done = 0;

        for (const Region& r : regions)
        {
            if (done >= bytes)
            {
                break;
            }

            uint32_t n = (uint32_t)std::min<uint64_t>(r.bytes, bytes - done);

            m.MemRead(r.address, data + done, n);
            done += n;
        }

        return done;
    };

    auto setTransferred = [&](uint32_t bytes)
    {
        m.MemWrite(listBase + (uint64_t)slot * 32 + 4, &bytes, 4);
    };

    if (fis[0] != 0x27 || !(fis[1] & 0x80))
    {
        Complete(false, false);     // не команда (например, сброс через Control)
        return;
    }

    uint8_t command = fis[2];

    uint64_t lba48 = (uint64_t)fis[4] | ((uint64_t)fis[5] << 8) | ((uint64_t)fis[6] << 16) |
        ((uint64_t)fis[8] << 24) | ((uint64_t)fis[9] << 32) | ((uint64_t)fis[10] << 40);
    uint64_t lba28 = (uint64_t)fis[4] | ((uint64_t)fis[5] << 8) | ((uint64_t)fis[6] << 16) | ((uint64_t)(fis[7] & 0x0F) << 24);

    uint32_t count48 = (uint32_t)fis[12] | ((uint32_t)fis[13] << 8);
    uint32_t count28 = fis[12];

    if (count48 == 0) count48 = 65536;
    if (count28 == 0) count28 = 256;

    if (!disk && command != 0xEC)
    {
        Complete(true, false);
        return;
    }

    switch (command)
    {
    case 0xEC:      // IDENTIFY DEVICE
    {
        if (!disk)
        {
            Complete(true, true);
            return;
        }

        uint8_t data[512];

        Identify(data);
        setTransferred((uint32_t)scatter(data, 512));
        Complete(false, true);
        return;
    }

    case 0xC8: case 0x25: case 0x20: case 0x24: case 0x60:      // чтение
    case 0xCA: case 0x35: case 0x30: case 0x34: case 0x61:      // запись
    {
        bool ext = command == 0x25 || command == 0x24 || command == 0x35 || command == 0x34;
        bool ncq = command == 0x60 || command == 0x61;
        bool write = command == 0xCA || command == 0x35 || command == 0x30 || command == 0x34 || command == 0x61;

        uint64_t lba = (ext || ncq) ? lba48 : lba28;
        uint32_t count = ext ? count48 : (ncq ? (((uint32_t)fis[11] << 8) | fis[3]) : count28);

        if (ncq && count == 0)
        {
            count = 65536;
        }

        if (lba + count > disk->sectors)
        {
            Complete(true, false);
            return;
        }

        std::vector<uint8_t> buffer((size_t)count * 512);

        bool ok;

        if (write)
        {
            gather(buffer.data(), buffer.size());
            ok = disk->Write(lba, count, buffer.data());
        }
        else
        {
            ok = disk->Read(lba, count, buffer.data());

            if (ok)
            {
                scatter(buffer.data(), buffer.size());
            }
        }

        setTransferred(ok ? count * 512 : 0);
        Complete(!ok, command == 0x20 || command == 0x24 || command == 0x30 || command == 0x34);
        return;
    }

    case 0xE7: case 0xEA:       // FLUSH CACHE (EXT)
        disk->Flush();
        Complete(false, false);
        return;

    case 0xEF: case 0xC6: case 0x40: case 0x42: case 0xE0: case 0xE1: case 0xE2: case 0xE3: case 0x06: case 0x91:
        // SET FEATURES, SET MULTIPLE, READ VERIFY, STANDBY/IDLE, DATA SET MANAGEMENT, параметры
        Complete(false, false);
        return;

    case 0xE5:      // CHECK POWER MODE: активен
        Complete(false, false);
        return;

    case 0x27: case 0xF8:       // READ NATIVE MAX ADDRESS (EXT): ответ в D2H FIS
    {
        uint64_t max = disk->sectors - 1;

        Complete(false, false);

        if (pxCmd & 0x10)
        {
            uint64_t fisBase = ((uint64_t)fbu << 32) | fb;
            uint8_t d2h[20] = { 0x34, 0x40, 0x50, 0x00,
                (uint8_t)max, (uint8_t)(max >> 8), (uint8_t)(max >> 16), 0x40,
                (uint8_t)(max >> 24), (uint8_t)(max >> 32), (uint8_t)(max >> 40), 0 };

            m.MemWrite(fisBase + 0x40, d2h, sizeof(d2h));
        }

        return;
    }

    default:
        Complete(true, false);      // команда не поддерживается: ABRT
        return;
    }
}
