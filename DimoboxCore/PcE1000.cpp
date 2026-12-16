#include "PcNet.h"
#include "PcMachine.h"

#include <algorithm>
#include <cstring>


// ============================================================
// Intel PRO/1000 MT Desktop (82540EM, PCI 8086:100E) — model = 2
// ============================================================
//
// Драйвер есть в самих Windows 7/8/10/11 и в Linux (e1000). Регистры в памяти (BAR0, 128 КБ) и через
// пару портов IOADDR/IODATA (BAR1). Кольца дескрипторов приёма и передачи в памяти гостя, прерывания —
// ICR & IMS. Передача понимает обычные и расширенные дескрипторы: контрольные суммы IP/TCP/UDP и
// разбиение больших TCP-кадров (TSO), которые включает драйвер Windows.

namespace
{
    enum : uint32_t
    {
        Ctrl = 0x0000, Status = 0x0008, Eecd = 0x0010, Eerd = 0x0014, CtrlExt = 0x0018, Mdic = 0x0020,
        Icr = 0x00C0, Itr = 0x00C4, Ics = 0x00C8, Ims = 0x00D0, Imc = 0x00D8,
        Rctl = 0x0100, Tctl = 0x0400, Pba = 0x1000,
        Rdbal = 0x2800, Rdbah = 0x2804, Rdlen = 0x2808, Rdh = 0x2810, Rdt = 0x2818,
        Tdbal = 0x3800, Tdbah = 0x3804, Tdlen = 0x3808, Tdh = 0x3810, Tdt = 0x3818,
        Ral0 = 0x5400, Rah0 = 0x5404,
    };

    // причины прерываний
    const uint32_t IcrTxdw = 0x01, IcrTxqe = 0x02, IcrLsc = 0x04, IcrRxdmt0 = 0x10, IcrRxo = 0x40, IcrRxt0 = 0x80;

    uint16_t Get16(const uint8_t* p) { return (uint16_t)(p[0] | (p[1] << 8)); }
    uint32_t Get32(const uint8_t* p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }
    void Put16(uint8_t* p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }

    uint16_t BigGet16(const uint8_t* p) { return (uint16_t)((p[0] << 8) | p[1]); }
    void BigPut16(uint8_t* p, uint16_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }

    // сумма 16-битных слов (сетевой порядок) без свёртки
    uint32_t Sum(const uint8_t* p, size_t n, uint32_t s = 0)
    {
        for (size_t i = 0; i + 1 < n; i += 2)
        {
            s += BigGet16(p + i);
        }

        if (n & 1)
        {
            s += (uint32_t)p[n - 1] << 8;
        }

        return s;
    }

    uint16_t Fold(uint32_t s)
    {
        while (s >> 16)
        {
            s = (s & 0xFFFF) + (s >> 16);
        }

        return (uint16_t)s;
    }

    // контрольная сумма как у e1000: от css до cse (0 — до конца) в поле cso
    void PutSum(std::vector<uint8_t>& b, size_t cso, size_t css, size_t cse)
    {
        if (cse == 0 || cse >= b.size())
        {
            cse = b.size() - 1;
        }

        if (css >= b.size() || cso + 1 >= b.size() || css > cse)
        {
            return;
        }

        uint16_t v = (uint16_t)~Fold(Sum(b.data() + css, cse - css + 1));

        BigPut16(b.data() + cso, v);
    }

    uint32_t Crc32(const uint8_t* p, size_t n)
    {
        uint32_t c = 0xFFFFFFFF;

        for (size_t i = 0; i < n; i++)
        {
            c ^= p[i];

            for (int k = 0; k < 8; k++)
            {
                c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1)));
            }
        }

        return ~c;
    }
}


void PcNe2000::E1kReset()
{
    std::memset(e1k, 0, sizeof(e1k));

    auto reg = [&](uint32_t off) -> uint32_t& { return e1k[off >> 2]; };

    reg(Status) = 0x00080081;               // FD, 1000 Мбит/с (LU — по «кабелю»)
    reg(Eecd) = 0x00000100;                  // EEPROM есть
    reg(Pba) = 0x00100030;
    reg(Ctrl) = 0x00140240;                  // SLU, ASDE, скорость 1000

    // RAL0/RAH0: MAC (AV — адрес действителен)
    reg(Ral0) = Get32(nat.guestMac);
    reg(Rah0) = Get16(nat.guestMac + 4) | 0x80000000u;

    // EEPROM 82540EM (как у QEMU): MAC, ID устройства, контрольная сумма слов 0..3F = BABAh
    static const uint16_t image[64] =
    {
        0x0000, 0x0000, 0x0000, 0x0000, 0xFFFF, 0x0000, 0x0000, 0x0000,
        0x3000, 0x1000, 0x6403, 0x100E, 0x8086, 0x100E, 0x8086, 0x3040,
        0x0008, 0x2000, 0x7E14, 0x0048, 0x1000, 0x00D8, 0x0000, 0x2700,
        0x6CC9, 0x3150, 0x0722, 0x040B, 0x0984, 0x0000, 0xC000, 0x0706,
        0x1008, 0x0000, 0x0F04, 0x7FFF, 0x4D01, 0xFFFF, 0xFFFF, 0xFFFF,
        0xFFFF, 0xFFFF, 0xFFFF, 0xFFFF, 0xFFFF, 0xFFFF, 0xFFFF, 0xFFFF,
        0x0100, 0x4000, 0x121C, 0xFFFF, 0xFFFF, 0xFFFF, 0xFFFF, 0xFFFF,
        0xFFFF, 0xFFFF, 0xFFFF, 0xFFFF, 0xFFFF, 0xFFFF, 0xFFFF, 0x0000,
    };

    std::memcpy(e1kEeprom, image, sizeof(image));

    for (int i = 0; i < 3; i++)
    {
        e1kEeprom[i] = Get16(nat.guestMac + i * 2);
    }

    uint16_t sum = 0;

    for (int i = 0; i < 63; i++)
    {
        sum = (uint16_t)(sum + e1kEeprom[i]);
    }

    e1kEeprom[63] = (uint16_t)(0xBABA - sum);

    // PHY Marvell 88E1011: связь есть, автосогласование завершено, 1000 Мбит/с полный дуплекс
    std::memset(e1kPhy, 0, sizeof(e1kPhy));
    e1kPhy[0] = 0x1140;
    e1kPhy[1] = 0x796D;
    e1kPhy[2] = 0x0141;
    e1kPhy[3] = 0x0C20;
    e1kPhy[4] = 0x0DE1;
    e1kPhy[5] = 0x45E1;
    e1kPhy[6] = 0x000F;
    e1kPhy[9] = 0x0E00;
    e1kPhy[10] = 0x3C00;
    e1kPhy[15] = 0x3000;
    e1kPhy[16] = 0x0368;
    e1kPhy[17] = 0xBC00;

    e1kTx.clear();
    e1kLinkReported = false;
    e1kIoAddr = 0;
    e1kEeBits = 0;
    e1kEeShift = 0;
    e1kEeOut = 0;
}


void PcNe2000::E1kIrq()
{
    if (e1k[Icr >> 2] & e1k[Ims >> 2])
    {
        m.RaiseIrq(Irq);
    }
}


void PcNe2000::E1kCause(uint32_t bits)
{
    e1k[Icr >> 2] |= bits;
    E1kIrq();
}


// EECD: программный доступ к Microwire EEPROM (SK бит 0, CS бит 1, DI бит 2, DO бит 3): READ 110b + 6 бит адреса
void PcNe2000::E1kEecd(uint32_t v)
{
    uint32_t& eecd = e1k[Eecd >> 2];
    bool oldSk = (eecd & 1) != 0;
    bool sk = (v & 1) != 0, cs = (v & 2) != 0, di = (v & 4) != 0;

    eecd = (eecd & 0x108) | (v & 0x37) | 0x100 | ((v & 0x40) ? 0x80 : 0);    // REQ -> GNT

    if (!cs)
    {
        e1kEeBits = 0;
        e1kEeShift = 0;
        e1kEeOut = 0;
        eecd &= ~8u;
        return;
    }

    if (sk && !oldSk)
    {
        // фаза данных: биты выдаются по спаду, подъём ничего не меняет
        if (e1kEeBits >= 100)
        {
            return;
        }

        e1kEeShift = (e1kEeShift << 1) | (di ? 1 : 0);
        e1kEeBits++;

        if (e1kEeBits == 9)
        {
            if (((e1kEeShift >> 6) & 7) == 6)
            {
                e1kEeData = e1kEeprom[e1kEeShift & 0x3F];
                e1kEeOut = 0;
                e1kEeBits = 100;      // теперь только выдаём данные
                e1kEeDataBit = 16;
            }
            else
            {
                e1kEeBits = 0;
                e1kEeShift = 0;
            }
        }
    }
    else if (!sk && oldSk && e1kEeBits >= 100 && e1kEeDataBit > 0)
    {
        // данные выдаются по спаду: старший бит первым
        e1kEeDataBit--;
        eecd = (eecd & ~8u) | (((e1kEeData >> e1kEeDataBit) & 1) ? 8u : 0u);

        if (e1kEeDataBit == 0)
        {
            // следующее слово (последовательное чтение)
            e1kEeData = e1kEeprom[(++e1kEeShift) & 0x3F];
            e1kEeDataBit = 16;
        }
    }
}


uint32_t PcNe2000::E1kRead(uint32_t off)
{
    off &= 0x1FFFC;
    e1kReads[off >> 2]++;

    switch (off)
    {
    case Icr:
    {
        // чтение очищает причины
        uint32_t v = e1k[Icr >> 2];
        e1k[Icr >> 2] = 0;
        return v;
    }

    case Imc:
    case Ics:
        return 0;

    case Eerd:
        return e1k[Eerd >> 2];

    case Status:
        return e1k[Status >> 2] | (cable ? 0x02 : 0);

    default:
        break;
    }

    // статистика (4000h..40FFh) — счётчики, сбрасываются чтением
    if (off >= 0x4000 && off < 0x4100)
    {
        uint32_t v = e1k[off >> 2];
        e1k[off >> 2] = 0;
        return v;
    }

    return off < sizeof(e1k) ? e1k[off >> 2] : 0;
}


void PcNe2000::E1kWrite(uint32_t off, uint32_t v)
{
    off &= 0x1FFFC;
    e1kWrites[off >> 2]++;

    switch (off)
    {
    case Ctrl:
        if (v & 0x04000000)     // RST
        {
            E1kReset();
            return;
        }

        e1k[Ctrl >> 2] = v & ~0x04000000u;

        // SLU: связь сразу «поднята» — сообщить один раз (как настоящая карта: LSC только при смене состояния)
        if (!(v & 0x40))
        {
            e1kLinkReported = false;
        }
        else if (!e1kLinkReported)
        {
            e1kLinkReported = true;
            E1kCause(IcrLsc);
        }
        return;

    case Eecd:
        E1kEecd(v);
        return;

    case Eerd:
        if (v & 1)
        {
            uint32_t a = (v >> 8) & 0xFF;
            e1k[Eerd >> 2] = (a < 64 ? (uint32_t)e1kEeprom[a] << 16 : 0xFFFF0000u) | (a << 8) | 0x10;
        }
        return;

    case Mdic:
    {
        uint32_t reg = (v >> 16) & 0x1F;
        uint32_t phy = (v >> 21) & 0x1F;
        uint32_t op = (v >> 26) & 3;

        if (phy != 1)
        {
            e1k[Mdic >> 2] = v | 0x40000000u | 0x10000000u;     // ERROR | READY
        }
        else if (op == 2)
        {
            e1k[Mdic >> 2] = (v & ~0xFFFFu) | e1kPhy[reg] | 0x10000000u;
        }
        else
        {
            if (reg == 0 && (v & 0x8000))
            {
                v &= ~0x8000u;      // сброс PHY завершается сразу
            }

            if (reg != 1 && reg != 2 && reg != 3 && reg != 17)
            {
                e1kPhy[reg] = (uint16_t)v;
            }

            e1k[Mdic >> 2] = v | 0x10000000u;
        }

        if (v & 0x20000000)     // IE: прерывание по готовности
        {
            E1kCause(0x200);
        }
        return;
    }

    case Icr:
        e1k[Icr >> 2] &= ~v;
        return;

    case Ics:
        E1kCause(v);
        return;

    case Ims:
        e1k[Ims >> 2] |= v;
        E1kIrq();
        return;

    case Imc:
        e1k[Ims >> 2] &= ~v;
        return;

    case Rdh:
    case Rdt:
    case Tdh:
        e1k[off >> 2] = v & 0xFFFF;
        return;

    case Tdt:
        e1k[Tdt >> 2] = v & 0xFFFF;
        E1kTransmit();
        return;

    case Status:
        return;

    default:
        break;
    }

    if (off < sizeof(e1k))
    {
        e1k[off >> 2] = v;
    }
}


uint32_t PcNe2000::E1kIo(uint32_t off, uint32_t value, bool write)
{
    if (off < 4)
    {
        if (write)
        {
            e1kIoAddr = value & 0x1FFFC;
        }

        return e1kIoAddr;
    }

    if (write)
    {
        E1kWrite(e1kIoAddr, value);
        return 0;
    }

    return E1kRead(e1kIoAddr);
}


void PcNe2000::E1kSend(std::vector<uint8_t>& frame)
{
    if (frame.size() < 14)
    {
        return;
    }

    e1k[0x4080 >> 2]++;      // GPTC
    e1k[0x40D4 >> 2]++;      // TPT
    e1k[0x4088 >> 2] += (uint32_t)frame.size();

    if (cable)
    {
        nat.Send(frame.data(), frame.size());
    }
}


// большой TCP-кадр -> сегменты по MSS: заголовки копируются, длины, номера и суммы пересчитываются
void PcNe2000::E1kSegment(std::vector<uint8_t>& pkt)
{
    const E1kContext& c = e1kCtx;
    size_t hdr = c.hdrLen;

    if (hdr == 0 || hdr >= pkt.size() || c.mss == 0 || c.tucss + 18 > hdr ||
        c.ipcss + (c.ip ? 20 : 40) > hdr || (e1kTxsm && c.tucso + 2 > hdr) ||
        (e1kIxsm && c.ip && c.ipcso + 2 > hdr))
    {
        E1kSend(pkt);
        return;
    }

    bool ipv4 = c.ip;
    uint32_t seq = ((uint32_t)BigGet16(pkt.data() + c.tucss + 4) << 16) | BigGet16(pkt.data() + c.tucss + 6);
    uint16_t ipId = ipv4 ? BigGet16(pkt.data() + c.ipcss + 4) : 0;
    uint16_t pseudo = e1kTxsm ? BigGet16(pkt.data() + c.tucso) : 0;
    size_t payload = pkt.size() - hdr;
    size_t done = 0;

    for (int segment = 0; done < payload; segment++)
    {
        size_t chunk = std::min<size_t>(c.mss, payload - done);
        bool last = done + chunk >= payload;

        std::vector<uint8_t> s;
        s.reserve(hdr + chunk);
        s.insert(s.end(), pkt.begin(), pkt.begin() + hdr);
        s.insert(s.end(), pkt.begin() + hdr + done, pkt.begin() + hdr + done + chunk);

        if (ipv4)
        {
            BigPut16(s.data() + c.ipcss + 2, (uint16_t)(s.size() - c.ipcss));
            BigPut16(s.data() + c.ipcss + 4, (uint16_t)(ipId + segment));
        }
        else
        {
            BigPut16(s.data() + c.ipcss + 4, (uint16_t)(s.size() - c.ipcss - 40));     // IPv6 payload length
        }

        uint32_t sq = seq + (uint32_t)done;
        BigPut16(s.data() + c.tucss + 4, (uint16_t)(sq >> 16));
        BigPut16(s.data() + c.tucss + 6, (uint16_t)sq);

        if (!last)
        {
            s[c.tucss + 13] &= (uint8_t)~0x09;      // FIN и PSH — только в последнем сегменте
        }

        if (e1kTxsm)
        {
            // драйвер оставил сумму псевдозаголовка без длины: добавить длину TCP этого сегмента
            BigPut16(s.data() + c.tucso, Fold((uint32_t)pseudo + (uint32_t)(s.size() - c.tucss)));
            PutSum(s, c.tucso, c.tucss, 0);
        }

        if (e1kIxsm && ipv4)
        {
            BigPut16(s.data() + c.ipcso, 0);
            PutSum(s, c.ipcso, c.ipcss, c.ipcse);
        }

        E1kSend(s);

        done += chunk;
    }
}


void PcNe2000::E1kTransmit()
{
    uint32_t* r = e1k;

    if (!(r[Tctl >> 2] & 2))
    {
        return;
    }

    uint64_t base = ((uint64_t)r[Tdbah >> 2] << 32) | (r[Tdbal >> 2] & ~0xFu);
    uint32_t count = r[Tdlen >> 2] / 16;

    if (count == 0)
    {
        return;
    }

    uint32_t cause = 0;
    int guard = 0;

    while (r[Tdh >> 2] != r[Tdt >> 2] && guard++ < 4096)
    {
        uint32_t head = r[Tdh >> 2] % count;
        uint8_t d[16];

        m.MemRead(base + (uint64_t)head * 16, d, 16);

        uint64_t addr = (uint64_t)Get32(d) | ((uint64_t)Get32(d + 4) << 32);
        uint32_t lower = Get32(d + 8);
        bool dext = (lower & 0x20000000) != 0;
        uint32_t dtyp = (lower >> 20) & 0xF;
        bool rs;

        if (dext && dtyp == 0)
        {
            // контекст: где лежат суммы IP и TCP/UDP, MSS и длина заголовков для TSO
            e1kCtx.ipcss = d[0];
            e1kCtx.ipcso = d[1];
            e1kCtx.ipcse = Get16(d + 2);
            e1kCtx.tucss = d[4];
            e1kCtx.tucso = d[5];
            e1kCtx.tucse = Get16(d + 6);
            e1kCtx.ip = (lower & 0x02000000) != 0;
            e1kCtx.tcp = (lower & 0x01000000) != 0;
            e1kCtx.tse = (lower & 0x04000000) != 0;
            e1kCtx.hdrLen = d[13];
            e1kCtx.mss = Get16(d + 14);
            rs = (lower & 0x08000000) != 0;
        }
        else
        {
            uint32_t length;
            bool eop;

            if (dext)
            {
                // данные: длина 20 бит, POPTS — какие суммы вставить
                length = lower & 0xFFFFF;
                eop = (lower & 0x01000000) != 0;
                rs = (lower & 0x08000000) != 0;

                if (e1kTx.empty())
                {
                    e1kIxsm = (d[13] & 1) != 0;
                    e1kTxsm = (d[13] & 2) != 0;
                    e1kTse = (lower & 0x04000000) != 0;
                }
            }
            else
            {
                length = lower & 0xFFFF;
                eop = (lower & 0x01000000) != 0;
                rs = (lower & 0x08000000) != 0;

                if (e1kTx.empty())
                {
                    e1kIxsm = e1kTxsm = e1kTse = false;
                    e1kLegacyCso = (lower >> 16) & 0xFF;
                    e1kLegacyCss = d[13];
                    e1kLegacyIc = (lower & 0x04000000) != 0;
                }
            }

            if (length > 0 && e1kTx.size() + length <= 256 * 1024)
            {
                size_t at = e1kTx.size();

                e1kTx.resize(at + length);
                m.MemRead(addr, e1kTx.data() + at, length);
            }

            if (eop)
            {
                if (dext && e1kTse && e1kCtx.tcp)
                {
                    E1kSegment(e1kTx);
                }
                else
                {
                    if (dext && e1kTxsm)
                    {
                        PutSum(e1kTx, e1kCtx.tucso, e1kCtx.tucss, e1kCtx.tucse);
                    }

                    if (dext && e1kIxsm)
                    {
                        PutSum(e1kTx, e1kCtx.ipcso, e1kCtx.ipcss, e1kCtx.ipcse);
                    }

                    if (!dext && e1kLegacyIc)
                    {
                        PutSum(e1kTx, e1kLegacyCso, e1kLegacyCss, 0);
                    }

                    E1kSend(e1kTx);
                }

                e1kTx.clear();
            }
        }

        // DD: дескриптор обработан
        if (rs)
        {
            uint8_t status = (uint8_t)(d[12] | 1);
            m.MemWrite(base + (uint64_t)head * 16 + 12, &status, 1);
            cause |= IcrTxdw;
        }

        r[Tdh >> 2] = (head + 1) % count;
    }

    E1kCause(cause | IcrTxqe);
}


bool PcNe2000::E1kReceive(const std::vector<uint8_t>& frame)
{
    uint32_t* r = e1k;

    if (!(r[Rctl >> 2] & 2))
    {
        return true;        // приём выключен: кадр пропадает
    }

    uint32_t count = r[Rdlen >> 2] / 16;

    if (count == 0)
    {
        return true;
    }

    // буфер дескриптора: 2048, 1024, 512 или 256 байт (BSEX — в 16 раз больше)
    static const uint32_t sizes[4] = { 2048, 1024, 512, 256 };
    uint32_t rctl = r[Rctl >> 2];
    uint32_t bufSize = sizes[(rctl >> 16) & 3] * ((rctl & 0x02000000) && ((rctl >> 16) & 3) ? 16 : 1);

    // У заполненного кольца этот кадр останется в очереди до следующего тика.
    // Проверяем место до вычисления CRC и копирования.
    bool withCrc = !(rctl & 0x04000000);
    size_t padded = std::max<size_t>(60, frame.size());
    size_t length = padded + (withCrc ? 4 : 0);
    uint32_t needed = (uint32_t)((length + bufSize - 1) / bufSize);
    uint32_t head = r[Rdh >> 2] % count;
    uint32_t tail = r[Rdt >> 2] % count;
    uint32_t free = tail >= head ? tail - head : count - head + tail;

    if (free < needed)
    {
        E1kCause(IcrRxo);
        return false;       // нет свободных дескрипторов: кадр подождёт
    }

    // При SECRC и обычном размере кадра DMA читает прямо из очереди NAT.
    std::vector<uint8_t> extended;
    if (length != frame.size())
    {
        extended.resize(length, 0);
        std::copy(frame.begin(), frame.end(), extended.begin());
        if (withCrc)
        {
            uint32_t crc = Crc32(extended.data(), padded);
            for (int i = 0; i < 4; i++) extended[padded + i] = (uint8_t)(crc >> (8 * i));
        }
    }
    const auto& data = extended.empty() ? frame : extended;
    uint64_t base = ((uint64_t)r[Rdbah >> 2] << 32) | (r[Rdbal >> 2] & ~0xFu);
    size_t done = 0;

    while (done < data.size())
    {
        uint8_t d[16];

        m.MemRead(base + (uint64_t)head * 16, d, 16);

        uint64_t addr = (uint64_t)Get32(d) | ((uint64_t)Get32(d + 4) << 32);
        size_t chunk = std::min<size_t>(bufSize, data.size() - done);

        m.MemWrite(addr, data.data() + done, chunk);

        done += chunk;

        Put16(d + 8, (uint16_t)chunk);
        Put16(d + 10, 0);
        d[12] = (uint8_t)(0x01 | (done >= data.size() ? 0x02 : 0) | 0x04);     // DD, EOP, IXSM (сумму не проверяли)
        d[13] = 0;
        Put16(d + 14, 0);

        m.MemWrite(base + (uint64_t)head * 16 + 8, d + 8, 8);

        head = (head + 1) % count;
    }

    r[Rdh >> 2] = head;

    r[0x4074 >> 2]++;       // GPRC
    r[0x40D0 >> 2]++;       // TPR
    r[0x4088 >> 2] += (uint32_t)data.size();

    // мало свободных дескрипторов (RDMTS: 1/2, 1/4, 1/8)
    uint32_t left = r[Rdt >> 2] % count >= head ? r[Rdt >> 2] % count - head : count - head + r[Rdt >> 2] % count;
    uint32_t threshold = count >> (1 + ((rctl >> 8) & 3));

    E1kCause(IcrRxt0 | (left <= threshold ? IcrRxdmt0 : 0));

    return true;
}
