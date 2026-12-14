#include "PcAc97.h"
#include "PcMachine.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>


namespace
{
    double NowUs()
    {
        using namespace std::chrono;
        return (double)duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count();
    }

    // биты регистра состояния канала (SR)
    const uint16_t SrDch = 0x01, SrCelv = 0x02, SrLvbci = 0x04, SrBcis = 0x08, SrFifoe = 0x10;

    // биты управления канала (CR)
    const uint8_t CrRpbm = 0x01, CrRr = 0x02, CrLvbie = 0x04, CrFeie = 0x08, CrIoce = 0x10;
}


void PcAc97::ChannelReset(Channel& c)
{
    c = Channel();
}


void PcAc97::ResetCodec()
{
    std::memset(mixer, 0, sizeof(mixer));

    mixer[0x00 / 2] = 0x0D50;       // возможности: 18 бит, 3D
    mixer[0x02 / 2] = 0x8000;       // Master: тихо (бит 15 — выключено)
    mixer[0x04 / 2] = 0x8000;
    mixer[0x06 / 2] = 0x8000;
    mixer[0x18 / 2] = 0x8808;       // PCM Out
    mixer[0x26 / 2] = 0x000F;       // всё готово (ADC, DAC, аналог, Vref)
    mixer[0x28 / 2] = 0x0001;       // переменная частота (VRA)
    mixer[0x2C / 2] = 48000;        // частота ЦАП
    mixer[0x32 / 2] = 48000;
    mixer[0x7C / 2] = 0x8384;       // SigmaTel
    mixer[0x7E / 2] = 0x7600;       // STAC9700
}


void PcAc97::Reset()
{
    ResetCodec();

    for (Channel& c : ch)
    {
        ChannelReset(c);
    }

    globalControl = 0;
    globalStatus = 0x00000100;      // первичный кодек готов
    semaphore = 0;

    std::lock_guard<std::mutex> guard(lock);
    pcm.clear();
    pcmPos = 0;
}


uint32_t PcAc97::MixerRead(uint32_t offset, int bytes)
{
    offset &= 0x7F;
    mixerReads++;

    uint32_t v = mixer[offset / 2];

    if (offset & 1)
    {
        v >>= 8;
    }

    semaphore = 0;      // доступ к кодеку закончен
    return bytes == 1 ? v & 0xFF : v & 0xFFFF;
}


void PcAc97::MixerWrite(uint32_t offset, uint32_t value, int bytes)
{
    offset &= 0x7E;
    semaphore = 0;
    mixerWrites++;

    if (bytes == 1)
    {
        return;
    }

    switch (offset)
    {
    case 0x00:
        ResetCodec();   // запись в регистр сброса — сброс только кодека (микшер), каналы DMA не трогает
        return;

    case 0x26:
        // младшие биты — только чтение (готовность)
        mixer[offset / 2] = (uint16_t)((value & 0xFF00) | 0x000F);
        return;

    case 0x28:
    case 0x7C:
    case 0x7E:
        return;

    case 0x2A:
        mixer[offset / 2] = (uint16_t)(value & 0x0001);
        if (!(value & 1))
        {
            mixer[0x2C / 2] = 48000;    // без VRA — фиксированные 48 кГц
            mixer[0x32 / 2] = 48000;
        }
        return;

    case 0x2C:
    case 0x32:
        // частота только при включённом VRA
        if (mixer[0x2A / 2] & 1)
        {
            mixer[offset / 2] = (uint16_t)std::clamp<uint32_t>(value & 0xFFFF, 8000, 48000);
        }
        return;

    default:
        mixer[offset / 2] = (uint16_t)value;
        return;
    }
}


uint8_t PcAc97::ChannelRead(Channel& c, uint32_t reg)
{
    switch (reg)
    {
    case 0x0: return (uint8_t)c.bdbar;
    case 0x1: return (uint8_t)(c.bdbar >> 8);
    case 0x2: return (uint8_t)(c.bdbar >> 16);
    case 0x3: return (uint8_t)(c.bdbar >> 24);
    case 0x4: return c.civ;
    case 0x5: return c.lvi;
    case 0x6: return (uint8_t)c.sr;
    case 0x7: return (uint8_t)(c.sr >> 8);
    case 0x8: return (uint8_t)c.picb;
    case 0x9: return (uint8_t)(c.picb >> 8);
    case 0xA: return c.piv;
    case 0xB: return c.cr;
    default: return 0;
    }
}


uint32_t PcAc97::BusRead(uint32_t offset, int bytes)
{
    offset &= 0x3F;
    busReads++;

    if (offset < 0x30 && offset != 0x2C)
    {
        Channel& c = ch[offset / 0x10];
        uint32_t reg = offset % 0x10;
        uint32_t v = 0;

        for (int i = 0; i < bytes; i++)
        {
            v |= (uint32_t)ChannelRead(c, reg + (uint32_t)i) << (8 * i);
        }

        return v;
    }

    switch (offset)
    {
    case 0x2C: return globalControl;
    case 0x30:
    {
        // прерывания каналов в GLOB_STA: 5 — ввод, 6 — вывод, 7 — микрофон
        uint32_t s = globalStatus & ~0xE0u;

        for (int i = 0; i < 3; i++)
        {
            if (ch[i].sr & (SrLvbci | SrBcis | SrFifoe))
            {
                s |= 0x20u << i;
            }
        }

        return bytes == 1 ? s & 0xFF : (bytes == 2 ? s & 0xFFFF : s);
    }

    case 0x34:
    {
        // семафор доступа к кодеку: чтение 0 — «свободно», и он сразу занят
        uint8_t v = semaphore;
        semaphore = 1;
        return v;
    }

    default:
        return 0;
    }
}


void PcAc97::LoadBuffer(Channel& c)
{
    uint8_t e[8] = {};

    m.MemRead((uint64_t)(c.bdbar & ~7u) + c.civ * 8u, e, 8);

    c.bufferAddress = (uint32_t)e[0] | ((uint32_t)e[1] << 8) | ((uint32_t)e[2] << 16) | ((uint32_t)e[3] << 24);
    c.bufferSamples = (uint32_t)(e[4] | (e[5] << 8));
    c.bufferFlags = (uint16_t)(e[6] | (e[7] << 8));
    c.position = 0;
    c.picb = (uint16_t)c.bufferSamples;
    c.piv = (uint8_t)((c.civ + 1) & 31);
}


void PcAc97::ChannelWrite(int index, uint32_t reg, uint32_t value, int bytes)
{
    Channel& c = ch[index];

    switch (reg)
    {
    case 0x0:
        if (bytes == 4)
        {
            c.bdbar = value & ~7u;
        }
        return;

    case 0x5:
        c.lvi = (uint8_t)(value & 31);

        // остановленный на последнем буфере канал продолжает, когда драйвер добавил буферы
        if ((c.cr & CrRpbm) && (c.sr & SrDch) && c.lvi != c.civ)
        {
            c.civ = (uint8_t)((c.civ + 1) & 31);
            c.sr &= (uint16_t)~(SrDch | SrCelv);
            LoadBuffer(c);
            c.lastUs = NowUs();
        }
        return;

    case 0x6:
        // запись 1 сбрасывает биты прерываний
        c.sr &= (uint16_t)~(value & (SrLvbci | SrBcis | SrFifoe));
        UpdateIrq();
        return;

    case 0xB:
    {
        if (value & CrRr)
        {
            ChannelReset(c);
            UpdateIrq();
            return;
        }

        bool run = (value & CrRpbm) && !(c.cr & CrRpbm);

        c.cr = (uint8_t)(value & 0x1D);

        if (run)
        {
            // запуск: текущий буфер из списка
            c.sr &= (uint16_t)~(SrDch | SrCelv);
            LoadBuffer(c);
            c.lastUs = NowUs();
            c.owed = 0;
        }
        else if (!(c.cr & CrRpbm))
        {
            c.sr |= SrDch;
        }

        UpdateIrq();
        return;
    }

    default:
        return;
    }
}


void PcAc97::BusWrite(uint32_t offset, uint32_t value, int bytes)
{
    offset &= 0x3F;
    busWrites++;

    if (offset < 0x2C)
    {
        int index = (int)(offset / 0x10);
        uint32_t reg = offset % 0x10;

        // двухбайтовая запись в SR (06h) и четырёхбайтовая в 04h (CIV, LVI, SR)
        if (reg == 0x4 && bytes >= 2)
        {
            ChannelWrite(index, 0x5, (value >> 8) & 0xFF, 1);

            if (bytes == 4)
            {
                ChannelWrite(index, 0x6, value >> 16, 2);
            }

            return;
        }

        if (reg == 0x8 && bytes == 4)
        {
            ChannelWrite(index, 0xB, value >> 24, 1);
            return;
        }

        ChannelWrite(index, reg, value, bytes);
        return;
    }

    switch (offset)
    {
    case 0x2C:
    {
        // бит 1 = 0 — холодный сброс (AC_RESET# активен), переход 0 -> 1 — кодек снова готов;
        // бит 2 — тёплый сброс: выполняется сразу и сам гаснет (драйвер ждёт, пока он станет 0)
        bool cold = !(value & 0x02);
        bool release = (value & 0x02) && !(globalControl & 0x02);

        globalControl = value & ~0x04u;

        if (cold)
        {
            ResetCodec();
            globalStatus &= ~0x100u;
        }
        else if (release || (value & 0x04))
        {
            globalStatus |= 0x100u;
        }
        return;
    }

    case 0x30:
        globalStatus &= ~(value & 0x00000C00u);     // биты прерываний резюме (запись 1 — сброс)
        return;

    case 0x34:
        semaphore = 0;
        return;

    default:
        return;
    }
}


void PcAc97::Run(int index, double nowUs)
{
    Channel& c = ch[index];

    if (!(c.cr & CrRpbm) || (c.sr & SrDch))
    {
        c.lastUs = nowUs;
        return;
    }

    double dt = (nowUs - c.lastUs) / 1e6;

    c.lastUs = nowUs;

    if (dt <= 0 || dt > 0.25)
    {
        return;
    }

    int rate = index == 1 ? (int)mixer[0x2C / 2] : 48000;

    c.owed += dt * rate;

    uint32_t frames = (uint32_t)c.owed;

    c.owed -= frames;

    std::vector<int16_t> out;

    for (int guard = 0; frames > 0 && guard < 64; guard++)
    {
        // отсчёты стерео: кадр = 2 отсчёта
        uint32_t left = c.bufferSamples > c.position ? (c.bufferSamples - c.position) / 2 : 0;
        uint32_t take = std::min(frames, left);

        if (take > 0 && index == 1)
        {
            std::vector<int16_t> data((size_t)take * 2);

            m.MemRead((uint64_t)c.bufferAddress + (uint64_t)c.position * 2, data.data(), data.size() * 2);

            for (uint32_t f = 0; f < take; f++)
            {
                out.push_back((int16_t)((data[f * 2] + data[f * 2 + 1]) / 2));
            }
        }

        c.position += take * 2;
        frames -= take;
        c.picb = (uint16_t)(c.bufferSamples > c.position ? c.bufferSamples - c.position : 0);

        if (c.position < c.bufferSamples)
        {
            break;
        }

        // буфер кончился
        if (c.bufferFlags & 0x8000)
        {
            c.sr |= SrBcis;
        }

        if (c.civ == c.lvi)
        {
            // последний буфер: канал останавливается
            c.sr |= SrDch | SrCelv | SrLvbci;
            break;
        }

        c.civ = (uint8_t)((c.civ + 1) & 31);
        LoadBuffer(c);
    }

    framesOut += (uint32_t)out.size();

    if (out.empty())
    {
        return;
    }

    // громкость: Master и PCM Out (5 бит, 1,5 дБ на шаг; бит 15 — тихо)
    uint16_t master = mixer[0x02 / 2], pcmVol = mixer[0x18 / 2];
    double gain = 1.0;

    if ((master & 0x8000) || (pcmVol & 0x8000))
    {
        gain = 0;
    }
    else
    {
        double att = ((master & 0x3F) + ((master >> 8) & 0x3F)) / 2.0 * 1.5 + (((pcmVol & 0x1F) + ((pcmVol >> 8) & 0x1F)) / 2.0 - 8) * 1.5;
        gain = std::pow(10.0, -std::max(0.0, att) / 20.0);
    }

    std::lock_guard<std::mutex> guard(lock);

    if (rate != pcmRate)
    {
        pcm.clear();
        pcmRate = rate;
    }

    for (int16_t s : out)
    {
        pcm.push_back((int16_t)(s * gain));
    }

    while (pcm.size() > (size_t)pcmRate / 2)
    {
        pcm.pop_front();
    }
}


void PcAc97::UpdateIrq()
{
    for (const Channel& c : ch)
    {
        if (((c.sr & SrBcis) && (c.cr & CrIoce)) || ((c.sr & SrLvbci) && (c.cr & CrLvbie)) || ((c.sr & SrFifoe) && (c.cr & CrFeie)))
        {
            m.RaiseIrq(Irq);
            irqs++;
            return;
        }
    }
}


void PcAc97::Update()
{
    if (!enabled)
    {
        return;
    }

    double now = NowUs();

    for (int i = 0; i < 3; i++)
    {
        Run(i, now);
    }

    UpdateIrq();
}


std::string PcAc97::Debug()
{
    int peak = 0;
    for (int16_t s : pcm) peak = std::max(peak, std::abs((int)s));

    char t[600];
    std::snprintf(t, sizeof(t), "ac97 nam %04X nabm %04X mr %u mw %u br %u bw %u irq %u frames %u gc %08X gs %08X master %04X pcm %04X rate %u vra %04X pcm %zu peak %d\n"
        "  PO bdbar %08X civ %u lvi %u sr %04X picb %u cr %02X buf %08X/%u  PI sr %04X cr %02X",
        mixerBase, busBase, mixerReads, mixerWrites, busReads, busWrites, irqs, framesOut, globalControl, globalStatus, mixer[1], mixer[0x0C],
        mixer[0x16], mixer[0x15], pcm.size(), peak, ch[1].bdbar, ch[1].civ, ch[1].lvi, ch[1].sr, ch[1].picb, ch[1].cr, ch[1].bufferAddress,
        ch[1].bufferSamples, ch[0].sr, ch[0].cr);
    return t;
}


void PcAc97::Mix(short* samples, int count, int outRate)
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
