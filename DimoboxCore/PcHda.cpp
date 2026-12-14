#include "PcHda.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <vector>

#include "PcMachine.h"


namespace
{
    double NowUs()
    {
        using namespace std::chrono;

        return (double)duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count();
    }


    // регистры контроллера
    const uint32_t Gctl = 0x08;
    const uint32_t Wakeen = 0x0C;
    const uint32_t Statests = 0x0E;
    const uint32_t Intctl = 0x20;
    const uint32_t Intsts = 0x24;
    const uint32_t Walclk = 0x30;
    const uint32_t CorbBase = 0x40;
    const uint32_t CorbWp = 0x48;
    const uint32_t CorbRp = 0x4A;
    const uint32_t CorbCtl = 0x4C;
    const uint32_t CorbSts = 0x4D;
    const uint32_t CorbSize = 0x4E;
    const uint32_t RirbBase = 0x50;
    const uint32_t RirbWp = 0x58;
    const uint32_t RintCnt = 0x5A;
    const uint32_t RirbCtl = 0x5C;
    const uint32_t RirbSts = 0x5D;
    const uint32_t RirbSize = 0x5E;
    const uint32_t Icoi = 0x60;
    const uint32_t Icii = 0x64;
    const uint32_t Icis = 0x68;
    const uint32_t DplBase = 0x70;

    // поток n: 0x80 + n * 0x20
    const uint32_t SdCtl = 0x00;
    const uint32_t SdSts = 0x03;
    const uint32_t SdLpib = 0x04;
    const uint32_t SdCbl = 0x08;
    const uint32_t SdLvi = 0x0C;
    const uint32_t SdFifos = 0x10;
    const uint32_t SdFmt = 0x12;
    const uint32_t SdBdpl = 0x18;

    uint32_t StreamBase(int n) { return 0x80 + (uint32_t)n * 0x20; }

    // 16 бит; 44,1 и 48 кГц
    const uint32_t PcmCaps = (1u << 17) | (1u << 5) | (1u << 6);

    // усилитель: отключение звука, 74 шага по 1 дБ, 0 дБ на последнем шаге
    const uint32_t AmpSteps = 0x4A;
    const uint32_t AmpCaps = (1u << 31) | (3u << 16) | (AmpSteps << 8) | AmpSteps;
}


void PcHda::Reset()
{
    std::memset(reg, 0, sizeof(reg));

    Put16(0x00, 0x4401);        // GCAP: 4 вывода, 4 ввода, 64-битные адреса
    reg[0x02] = 0x00;           // версия 1.0
    reg[0x03] = 0x01;
    Put16(0x04, 0x003C);        // OUTPAY
    Put16(0x06, 0x001D);        // INPAY
    reg[Gctl] = 0x01;           // уже вне сброса (так оставляет BIOS)
    Put16(Statests, 0x0001);    // кодек 0 есть
    reg[CorbSize] = 0x42;       // только 256 записей
    reg[RirbSize] = 0x42;

    corbRp = 0;
    corbRpReset = false;
    rirbWp = 0;
    rirbCount = 0;

    for (int n = 0; n < Streams; n++)
    {
        StreamReset(n);
        reg[StreamBase(n) + SdCtl] = 0;
    }

    dacStream = 0;
    dacChannel = 0;
    dacFormat = 0x0011;
    ampGain[0] = ampGain[1] = AmpSteps;
    ampMute[0] = ampMute[1] = false;
    pinControl = 0x40;
    std::memset(power, 0, sizeof(power));
    unsolicited = 0;
    eapd = 0x02;
    configDefault = 0x90170110;

    std::lock_guard<std::mutex> guard(lock);

    pcm.clear();
    pcmPos = 0;
}


void PcHda::ControllerReset()
{
    // CRST = 0: всё, кроме возможностей, к начальным значениям; кодек сбрасывается тоже
    uint8_t caps[8];

    std::memcpy(caps, reg, 8);
    Reset();
    std::memcpy(reg, caps, 8);

    reg[Gctl] = 0;
    Put16(Statests, 0);
}


void PcHda::StreamReset(int n)
{
    uint32_t b = StreamBase(n);

    std::memset(reg + b, 0, 0x20);
    reg[b + SdCtl] = 0x01;          // SRST читается как 1, пока поток в сбросе
    Put16(b + SdFifos, 0x00FF);

    stream[n] = Stream{};
}


uint32_t PcHda::Read(uint32_t offset, int bytes)
{
    // 2000h..: копии WALCLK и LPIB
    if (offset >= 0x2000)
    {
        offset -= 0x2000;
    }

    Put32(Intsts, InterruptStatus());
    Put32(Walclk, (uint32_t)(uint64_t)(NowUs() * 24.0));     // 24 МГц
    Put16(CorbRp, (uint16_t)(corbRp | (corbRpReset ? 0x8000 : 0)));
    Put16(RirbWp, rirbWp);

    for (int n = 0; n < Streams; n++)
    {
        reg[StreamBase(n) + SdSts] |= 0x20;     // FIFORDY
    }

    uint32_t v = 0;

    for (int i = 0; i < bytes; i++)
    {
        uint32_t o = offset + (uint32_t)i;

        v |= (uint32_t)(o < sizeof(reg) ? reg[o] : 0) << (8 * i);
    }

    return v;
}


void PcHda::Write(uint32_t offset, uint32_t value, int bytes)
{
    if (offset >= 0x2000)
    {
        offset -= 0x2000;
    }

    for (int i = 0; i < bytes; i++)
    {
        WriteByte(offset + (uint32_t)i, (uint8_t)(value >> (8 * i)));
    }

    UpdateIrq();
}


void PcHda::WriteByte(uint32_t o, uint8_t v)
{
    if (o >= sizeof(reg))
    {
        return;
    }

    if (o == Gctl)
    {
        bool was = reg[Gctl] & 1;

        if (!(v & 1))
        {
            ControllerReset();
            return;
        }

        reg[Gctl] = v & 0x03;

        // выход из сброса: кодек 0 сообщает о себе
        if (!was)
        {
            reg[Statests] |= 1;
        }

        return;
    }

    // в сбросе контроллер принимает только GCTL
    if (!(reg[Gctl] & 1))
    {
        return;
    }

    if (o < 0x80)
    {
        switch (o)
        {
        case 0x09: reg[o] = v & 0x01; return;          // UNSOL
        case Wakeen: case Wakeen + 1: reg[o] = v; return;
        case Statests: case Statests + 1: reg[o] &= (uint8_t)~v; return;
        case 0x10: reg[o] &= (uint8_t)~(v & 0x02); return;

        case Intctl: case Intctl + 1: case Intctl + 2: case Intctl + 3:
        case 0x34: case 0x35: case 0x36: case 0x37: case 0x38: case 0x39: case 0x3A: case 0x3B:
            reg[o] = v;
            return;

        case CorbBase: reg[o] = v & 0x80; return;
        case CorbBase + 1: case CorbBase + 2: case CorbBase + 3:
        case CorbBase + 4: case CorbBase + 5: case CorbBase + 6: case CorbBase + 7:
            reg[o] = v;
            return;

        case CorbWp: case CorbWp + 1:
            reg[o] = v;
            ProcessCorb();
            return;

        case CorbRp + 1:
            // бит 15: сброс указателя чтения; пока он 1, драйвер ждёт, что прочтёт 1
            if (v & 0x80)
            {
                corbRp = 0;
                corbRpReset = true;
            }
            else
            {
                corbRpReset = false;
            }
            return;

        case CorbCtl: reg[o] = v & 0x03; ProcessCorb(); return;
        case CorbSts: reg[o] &= (uint8_t)~(v & 0x01); return;

        case RirbBase: reg[o] = v & 0x80; return;
        case RirbBase + 1: case RirbBase + 2: case RirbBase + 3:
        case RirbBase + 4: case RirbBase + 5: case RirbBase + 6: case RirbBase + 7:
            reg[o] = v;
            return;

        case RirbWp + 1:
            if (v & 0x80)
            {
                rirbWp = 0;
            }
            return;

        case RintCnt: case RintCnt + 1: reg[o] = v; return;
        case RirbCtl: reg[o] = v & 0x07; return;
        case RirbSts: reg[o] &= (uint8_t)~(v & 0x05); return;

        case Icoi: case Icoi + 1: case Icoi + 2: case Icoi + 3:
            reg[o] = v;
            return;

        case Icis:
            if (v & 0x02)
            {
                reg[Icis] &= (uint8_t)~0x02;
            }

            // немедленная команда: ответ сразу, IRV = 1
            if (v & 0x01)
            {
                Put32(Icii, Codec(Get32(Icoi)));
                reg[Icis] = (uint8_t)((reg[Icis] & ~0x01) | 0x02);
            }
            return;

        case DplBase: reg[o] = v & 0x81; return;
        case DplBase + 1: case DplBase + 2: case DplBase + 3:
        case DplBase + 4: case DplBase + 5: case DplBase + 6: case DplBase + 7:
            reg[o] = v;
            return;

        default:
            return;
        }
    }

    // дескрипторы потоков
    int n = (int)((o - 0x80) / 0x20);
    uint32_t b = StreamBase(n);
    uint32_t l = o - b;
    Stream& s = stream[n];

    switch (l)
    {
    case SdCtl:
    {
        if (v & 0x01)
        {
            StreamReset(n);
            return;
        }

        bool run = (v & 0x02) != 0;

        if (run && !s.running)
        {
            s.running = true;
            s.lastUs = NowUs();
            s.owed = 0;

            if (Get32(b + SdLpib) == 0)
            {
                s.bdlIndex = 0;
                s.bdlOffset = 0;
            }
        }
        else if (!run)
        {
            s.running = false;
        }

        reg[o] = v & 0x1E;
        return;
    }

    case SdCtl + 1: case SdCtl + 2:
        reg[o] = v;
        return;

    case SdSts:
        reg[o] &= (uint8_t)~(v & 0x1C);
        return;

    case SdCbl: case SdCbl + 1: case SdCbl + 2: case SdCbl + 3:
    case SdLvi: case SdLvi + 1:
    case 0x0E: case 0x0F:
    case SdFifos: case SdFifos + 1:
    case SdFmt: case SdFmt + 1:
    case SdBdpl + 1: case SdBdpl + 2: case SdBdpl + 3:
    case 0x1C: case 0x1D: case 0x1E: case 0x1F:
        reg[o] = v;
        return;

    case SdBdpl:
        reg[o] = v & 0x80;
        return;

    default:
        return;
    }
}


void PcHda::ProcessCorb()
{
    if (!(reg[CorbCtl] & 0x02))
    {
        return;
    }

    uint64_t corb = ((uint64_t)Get32(CorbBase + 4) << 32) | (Get32(CorbBase) & ~0x7Fu);
    uint64_t rirb = ((uint64_t)Get32(RirbBase + 4) << 32) | (Get32(RirbBase) & ~0x7Fu);
    uint16_t wp = reg[CorbWp];
    bool any = false;

    for (int guard = 0; corbRp != wp && guard < 256; guard++)
    {
        corbRp = (uint16_t)((corbRp + 1) & 0xFF);

        uint32_t command = 0;

        m.MemRead(corb + corbRp * 4u, &command, 4);

        uint32_t response[2] = { Codec(command), command >> 28 };

        // RIRB: ответ и номер кодека; DMA RIRB выключен — ответ теряется
        if (reg[RirbCtl] & 0x02)
        {
            rirbWp = (uint16_t)((rirbWp + 1) & 0xFF);
            m.MemWrite(rirb + rirbWp * 8u, response, 8);
            rirbCount++;
            any = true;

            int limit = Get16(RintCnt) & 0xFF;

            if (rirbCount >= (limit ? limit : 256))
            {
                rirbCount = 0;

                if (reg[RirbCtl] & 0x01)
                {
                    reg[RirbSts] |= 0x01;
                }
            }
        }
    }

    // команд больше нет — прерывание по ответам, даже если их меньше RINTCNT
    if (any && rirbCount > 0)
    {
        rirbCount = 0;

        if (reg[RirbCtl] & 0x01)
        {
            reg[RirbSts] |= 0x01;
        }
    }

    UpdateIrq();
}


uint32_t PcHda::Parameter(int nid, int id)
{
    switch (nid)
    {
    case 0:         // корень
        switch (id)
        {
        case 0x00: return CodecId;
        case 0x02: return 0x00100101;
        case 0x04: return (1u << 16) | 1u;          // узел 1
        default: return 0;
        }

    case 1:         // группа функций Audio
        switch (id)
        {
        case 0x04: return (2u << 16) | 2u;          // узлы 2 и 3
        case 0x05: return 0x01;
        case 0x0A: return PcmCaps;
        case 0x0B: return 0x01;                     // PCM
        case 0x0F: return 0x0F;                     // D0..D3
        case 0x12: return AmpCaps;
        default: return 0;
        }

    case 2:         // ЦАП: стерео, усилитель на выходе
        switch (id)
        {
        case 0x09: return 0x0000001D;
        case 0x0A: return PcmCaps;
        case 0x0B: return 0x01;
        case 0x12: return AmpCaps;
        default: return 0;
        }

    case 3:         // разъём: выход, связан с ЦАП
        switch (id)
        {
        case 0x09: return 0x00400101;
        case 0x0C: return 0x10;
        case 0x0E: return 1;
        default: return 0;
        }

    default:
        return 0;
    }
}


uint32_t PcHda::Codec(uint32_t command)
{
    int cad = (int)(command >> 28);
    int nid = (int)((command >> 20) & 0xFF);
    uint32_t verb = command & 0xFFFFF;

    if (cad != 0 || nid > 3)
    {
        return 0;
    }

    // 4-битные команды с 16-битным параметром
    uint32_t payload = verb & 0xFFFF;

    switch (verb >> 16)
    {
    case 0x2:           // формат преобразователя
        if (nid == 2)
        {
            dacFormat = (uint16_t)payload;
        }
        return 0;

    case 0xA:
        return nid == 2 ? dacFormat : 0;

    case 0x3:           // усилитель: бит 15 выход, 13 левый, 12 правый, 7 тишина, 6..0 усиление
        if (nid == 2 && (payload & 0x8000))
        {
            for (int c = 0; c < 2; c++)
            {
                if (payload & (c == 0 ? 0x2000 : 0x1000))
                {
                    ampGain[c] = (uint8_t)std::min<uint32_t>(payload & 0x7F, AmpSteps);
                    ampMute[c] = (payload & 0x80) != 0;
                }
            }
        }
        return 0;

    case 0xB:
        if (nid == 2 && (payload & 0x8000))
        {
            int c = (payload & 0x2000) ? 0 : 1;

            return ampGain[c] | (ampMute[c] ? 0x80u : 0u);
        }
        return 0;

    default:
        break;
    }

    // 12-битные команды с 8-битным параметром
    uint32_t p = verb & 0xFF;

    switch (verb >> 8)
    {
    case 0xF00: return Parameter(nid, (int)p);
    case 0xF01: return 0;
    case 0xF02: return nid == 3 ? 0x02 : 0;

    case 0xF05: return (uint32_t)power[nid] | ((uint32_t)power[nid] << 4);
    case 0x705: power[nid] = (uint8_t)(p & 0x0F); return 0;

    case 0xF06: return nid == 2 ? (uint32_t)(dacStream << 4 | dacChannel) : 0;
    case 0x706:
        if (nid == 2)
        {
            dacStream = (uint8_t)(p >> 4);
            dacChannel = (uint8_t)(p & 0x0F);
        }
        return 0;

    case 0xF07: return nid == 3 ? pinControl : 0;
    case 0x707:
        if (nid == 3)
        {
            pinControl = (uint8_t)p;
        }
        return 0;

    case 0xF08: return unsolicited;
    case 0x708: unsolicited = (uint8_t)p; return 0;

    case 0xF09: return nid == 3 ? 0x80000000u : 0;

    case 0xF0C: return eapd;
    case 0x70C: eapd = (uint8_t)p; return 0;

    case 0xF1C: return nid == 3 ? configDefault : 0;
    case 0x71C: case 0x71D: case 0x71E: case 0x71F:
        if (nid == 3)
        {
            int shift = 8 * (int)((verb >> 8) - 0x71C);

            configDefault = (configDefault & ~(0xFFu << shift)) | (p << shift);
        }
        return 0;

    case 0xF20: return nid == 1 ? 0x1AF41100u : 0;      // код подсистемы

    case 0xF2D: return nid == 2 ? dacChannels : 0;      // каналов преобразователя (минус 1)
    case 0x72D:
        if (nid == 2)
        {
            dacChannels = (uint8_t)(p & 0x0F);
        }
        return 0;

    // остальные «получить» ничего не настраивают: ноль (как у кодека без этой возможности)

    default:
        return 0;
    }
}


uint32_t PcHda::InterruptStatus() const
{
    uint32_t s = 0;

    for (int n = 0; n < Streams; n++)
    {
        uint8_t ctl = reg[StreamBase(n) + SdCtl];
        uint8_t sts = reg[StreamBase(n) + SdSts];

        // BCIS / FIFOE / DESE при разрешении IOCE / FEIE / DEIE
        if (sts & ctl & 0x1C)
        {
            s |= 1u << n;
        }
    }

    bool controller = ((reg[RirbSts] & 0x01) && (reg[RirbCtl] & 0x01)) || ((reg[RirbSts] & 0x04) && (reg[RirbCtl] & 0x04)) ||
        (Get16(Statests) & Get16(Wakeen)) || ((reg[CorbSts] & 0x01) && (reg[CorbCtl] & 0x01));

    if (controller)
    {
        s |= 1u << 30;
    }

    if (s)
    {
        s |= 1u << 31;
    }

    return s;
}


void PcHda::UpdateIrq()
{
    uint32_t ctl = Get32(Intctl);

    if (enabled && (ctl & 0x80000000u) && (InterruptStatus() & ctl & 0x7FFFFFFFu))
    {
        m.RaiseIrq(Irq);
    }
}


void PcHda::RunStream(int n, double nowUs)
{
    Stream& s = stream[n];
    uint32_t b = StreamBase(n);

    if (!s.running)
    {
        return;
    }

    double dt = (nowUs - s.lastUs) / 1e6;

    s.lastUs = nowUs;

    if (dt <= 0 || dt > 0.25)
    {
        return;
    }

    uint16_t fmt = Get16(b + SdFmt);
    int rate = (((fmt >> 14) & 1) ? 44100 : 48000) * (((fmt >> 11) & 7) + 1) / (((fmt >> 8) & 7) + 1);
    static const int sampleBytes[8] = { 1, 2, 4, 4, 4, 2, 2, 2 };
    int bytes = sampleBytes[(fmt >> 4) & 7];
    int channels = (fmt & 0x0F) + 1;
    uint32_t frameBytes = (uint32_t)(bytes * channels);

    uint32_t cbl = Get32(b + SdCbl);
    uint32_t lvi = reg[b + SdLvi];
    uint64_t bdl = ((uint64_t)Get32(b + 0x1C) << 32) | (Get32(b + SdBdpl) & ~0x7Fu);

    if (cbl == 0 || bdl == 0)
    {
        return;
    }

    s.owed += dt * rate;

    uint32_t frames = (uint32_t)s.owed;

    s.owed -= frames;
    frames = std::min<uint32_t>(frames, (uint32_t)rate / 4);

    uint32_t total = frames * frameBytes;
    bool output = n >= InputStreams;
    std::vector<uint8_t> data(output ? total : 0);
    uint32_t done = 0;

    for (int guard = 0; done < total && guard < 1024; guard++)
    {
        uint8_t e[16];

        m.MemRead(bdl + s.bdlIndex * 16u, e, 16);

        uint64_t address = 0;
        uint32_t length = 0;
        uint32_t flags = 0;

        std::memcpy(&address, e, 8);
        std::memcpy(&length, e + 8, 4);
        std::memcpy(&flags, e + 12, 4);

        uint32_t chunk = length > s.bdlOffset ? std::min(length - s.bdlOffset, total - done) : 0;

        if (output && chunk)
        {
            m.MemRead(address + s.bdlOffset, data.data() + done, chunk);
        }

        done += chunk;
        s.bdlOffset += chunk;
        Put32(b + SdLpib, (Get32(b + SdLpib) + chunk) % cbl);

        // конец буфера: прерывание, если просили (IOC), и следующий буфер по кругу до LVI
        if (s.bdlOffset >= length)
        {
            s.bdlOffset = 0;

            if (flags & 1)
            {
                reg[b + SdSts] |= 0x04;
            }

            s.bdlIndex = s.bdlIndex >= lvi ? 0 : s.bdlIndex + 1;
        }
    }

    // позиции всех потоков в памяти (DMA position buffer)
    if (reg[DplBase] & 0x01)
    {
        uint64_t dpl = ((uint64_t)Get32(DplBase + 4) << 32) | (Get32(DplBase) & ~0x7Fu);
        uint32_t position = Get32(b + SdLpib);

        m.MemWrite(dpl + (uint32_t)n * 8u, &position, 4);
    }

    // в звук хоста: поток, назначенный ЦАП, при включённом выходе разъёма
    uint8_t tag = (uint8_t)(reg[b + 2] >> 4);

    if (!output || tag == 0 || tag != dacStream || !(pinControl & 0x40) || done < frameBytes)
    {
        return;
    }

    double gain[2];

    for (int c = 0; c < 2; c++)
    {
        gain[c] = ampMute[c] ? 0.0 : std::pow(10.0, -((double)AmpSteps - ampGain[c]) / 20.0);
    }

    std::lock_guard<std::mutex> guard(lock);

    if (rate != pcmRate)
    {
        pcm.clear();
        pcmRate = rate;
    }

    for (uint32_t f = 0; f + frameBytes <= done; f += frameBytes)
    {
        double sum = 0;
        int used = std::min(channels, 2);

        for (int c = 0; c < used; c++)
        {
            const uint8_t* p = data.data() + f + (uint32_t)(c * bytes);
            int v;

            if (bytes == 1)
            {
                v = ((int)p[0] - 128) << 8;
            }
            else if (bytes == 2)
            {
                v = (int16_t)(p[0] | p[1] << 8);
            }
            else
            {
                v = (int32_t)(p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24) >> 16;
            }

            sum += v * gain[c];
        }

        pcm.push_back((int16_t)std::clamp((int)(sum / used), -32768, 32767));
    }

    // не больше полсекунды в очереди: отставание хоста не копится
    while (pcm.size() > (size_t)pcmRate / 2)
    {
        pcm.pop_front();
    }
}


void PcHda::Update()
{
    if (!enabled || !(reg[Gctl] & 1))
    {
        return;
    }

    double now = NowUs();

    for (int n = 0; n < Streams; n++)
    {
        RunStream(n, now);
    }

    UpdateIrq();
}


void PcHda::PushPcm(const int16_t* samples, size_t count, int rate)
{
    std::lock_guard<std::mutex> guard(lock);

    if (rate != pcmRate)
    {
        pcm.clear();
        pcmRate = rate;
        pcmPos = 0;
    }

    pcm.insert(pcm.end(), samples, samples + count);
}


void PcHda::ClearPcm()
{
    std::lock_guard<std::mutex> guard(lock);

    pcm.clear();
    pcmPos = 0;
}


size_t PcHda::QueuedPcm()
{
    std::lock_guard<std::mutex> guard(lock);

    return pcm.size();
}


void PcHda::Mix(short* samples, int count, int outRate)
{
    if (!enabled)
    {
        return;
    }

    std::lock_guard<std::mutex> guard(lock);

    double step = (double)pcmRate / outRate;

    for (int i = 0; i < count && !pcm.empty(); i++)
    {
        samples[i] = (short)std::clamp(samples[i] + (int)pcm.front(), -32768, 32767);

        pcmPos += step;

        while (pcmPos >= 1.0 && !pcm.empty())
        {
            pcm.pop_front();
            pcmPos -= 1.0;
        }
    }
}
