#include "PcSb16.h"
#include "PcMachine.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cmath>
#include <cstring>


namespace
{

    double NowUs()
    {
        using namespace std::chrono;

        return (double)duration_cast<nanoseconds>(steady_clock::now().time_since_epoch()).count() / 1000.0;
    }

    const double Pi2 = 6.283185307179586;

    // операторы каналов OPL2: смещение регистра оператора 1 и 2 для канала 0..8
    const int ModOffset[9] = { 0, 1, 2, 8, 9, 10, 16, 17, 18 };
    const int CarOffset[9] = { 3, 4, 5, 11, 12, 13, 19, 20, 21 };

    // смещение регистра -> номер оператора (0..17), -1 — нет
    int OpIndex(int offset)
    {
        static const int table[22] = { 0, 1, 2, 3, 4, 5, -1, -1, 6, 7, 8, 9, 10, 11, -1, -1, 12, 13, 14, 15, 16, 17 };

        return offset >= 0 && offset < 22 ? table[offset] : -1;
    }

    const double Mult[16] = { 0.5, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 10, 12, 12, 15, 15 };

}



// ============================================================
// OPL3 (YMF262; в режиме OPL2 — как YM3812)
// ============================================================

namespace
{
    // номер оператора 0..35 -> смещение регистра (в своём банке)
    int OpRegister(int op)
    {
        int o = op % 18;

        return (op / 18) * 256 + (o < 6 ? o : (o < 12 ? o + 2 : o + 4));
    }

    // операторы канала 0..17
    int ChannelMod(int channel) { return (channel / 9) * 18 + OpIndex(ModOffset[channel % 9]); }
    int ChannelCar(int channel) { return (channel / 9) * 18 + OpIndex(CarOffset[channel % 9]); }

    // регистр канала (A0, B0, C0) с учётом банка
    int ChannelRegister(int base, int channel) { return (channel / 9) * 256 + base + channel % 9; }
}


void PcOpl2::Reset()
{
    std::memset(reg, 0, sizeof(reg));

    for (Op& o : ops)
    {
        o = Op();
    }

    for (bool& k : keyOn)
    {
        k = false;
    }

    index = 0;
    status = 0;
    timerRunning[0] = timerRunning[1] = false;
}


uint8_t PcOpl2::Status()
{
    double now = NowUs();

    // таймер 1: шаг 80 мкс, таймер 2: 320 мкс
    for (int t = 0; t < 2; t++)
    {
        if (!timerRunning[t])
        {
            continue;
        }

        double step = t == 0 ? 80.0 : 320.0;
        double period = (256 - reg[2 + t]) * step;

        if (now - timerStart[t] >= period)
        {
            bool masked = (reg[4] >> (6 - t)) & 1;

            if (!masked)
            {
                status |= 0x80 | (t == 0 ? 0x40 : 0x20);
            }

            timerStart[t] = now;
        }
    }

    // биты 1..2 = 0: OPL3 (у OPL2 там 1 — так программы различают микросхемы)
    return status;
}


bool PcOpl2::FourOpFirst(int channel) const
{
    int c = channel % 9;

    return Opl3() && c < 3 && ((reg[0x104] >> (c + (channel >= 9 ? 3 : 0))) & 1);
}


bool PcOpl2::FourOpSecond(int channel) const
{
    int c = channel % 9;

    return c >= 3 && c < 6 && FourOpFirst(channel - 3);
}


void PcOpl2::KeyOn(int channel, bool on)
{
    int list[4] = { ChannelMod(channel), ChannelCar(channel), -1, -1 };

    if (FourOpFirst(channel))
    {
        list[2] = ChannelMod(channel + 3);
        list[3] = ChannelCar(channel + 3);
    }

    for (int o : list)
    {
        if (o < 0)
        {
            continue;
        }

        if (on)
        {
            ops[o].stage = 1;
            ops[o].phase = 0;
        }
        else if (ops[o].stage != 0)
        {
            ops[o].stage = 4;
        }
    }

    keyOn[channel] = on;
}


void PcOpl2::WriteData(uint8_t value)
{
    int r = index;

    if (r == 0x04)
    {
        if (value & 0x80)
        {
            status = 0;     // сброс флагов IRQ
            return;
        }

        for (int t = 0; t < 2; t++)
        {
            bool start = (value >> t) & 1;

            if (start && !timerRunning[t])
            {
                timerStart[t] = NowUs();
            }

            timerRunning[t] = start;
        }

        reg[4] = value;
        return;
    }

    // второй банк без режима OPL3 доступен только регистрами 104h/105h
    if (r >= 0x100 && r != 0x104 && r != 0x105 && !Opl3())
    {
        return;
    }

    int low = r & 0xFF;

    if (low >= 0xB0 && low <= 0xB8)
    {
        int channel = (r >> 8) * 9 + (low - 0xB0);
        bool was = (reg[r] & 0x20) != 0;
        bool now = (value & 0x20) != 0;

        reg[r] = value;

        if (was != now && !FourOpSecond(channel))
        {
            KeyOn(channel, now);
        }

        return;
    }

    reg[r] = value;
}


double PcOpl2::Operator(int op, int channel, double modulation, double dt)
{
    Op& o = ops[op];

    int offset = OpRegister(op);

    uint8_t r20 = reg[0x20 + offset];
    uint8_t r40 = reg[0x40 + offset];
    uint8_t r60 = reg[0x60 + offset];
    uint8_t r80 = reg[0x80 + offset];
    uint8_t rE0 = reg[0xE0 + offset];

    int ar = r60 >> 4, dr = r60 & 15, sl = r80 >> 4, rr = r80 & 15;

    auto attackTime = [](int v) { return v == 0 ? 1e12 : 2826.24 / (double)(1 << (v - 1)); };
    auto decayTime = [](int v) { return v == 0 ? 1e12 : 39280.6 / (double)(1 << (v - 1)); };

    double sustain = sl == 15 ? 93.0 : sl * 3.0;

    switch (o.stage)
    {
    case 1:
        o.level -= 96.0 * dt * 1000.0 / attackTime(ar);

        if (o.level <= 0)
        {
            o.level = 0;
            o.stage = 2;
        }
        break;

    case 2:
        o.level += 96.0 * dt * 1000.0 / decayTime(dr);

        if (o.level >= sustain)
        {
            o.level = sustain;
            o.stage = (r20 & 0x20) ? 3 : 4;     // EG-тип: держать или затухать
        }
        break;

    case 3:
        break;

    case 4:
        o.level += 96.0 * dt * 1000.0 / decayTime(rr);

        if (o.level >= 96)
        {
            o.level = 96;
            o.stage = 0;
        }
        break;

    default:
        o.level = 96;
        break;
    }

    if (o.stage == 0)
    {
        return 0;
    }

    // частота — от канала (у 4-операторного голоса — от первого канала пары)
    int fnum = reg[ChannelRegister(0xA0, channel)] | ((reg[ChannelRegister(0xB0, channel)] & 3) << 8);
    int block = (reg[ChannelRegister(0xB0, channel)] >> 2) & 7;

    double freq = fnum * 49716.0 / (double)(1 << (20 - block)) * Mult[r20 & 15];

    // вибрато
    if (r20 & 0x40)
    {
        double depth = (reg[0xBD] & 0x40) ? 0.014 : 0.007;

        freq *= 1.0 + depth * std::sin(Pi2 * lfoPhase * 6.4);
    }

    o.phase += freq * dt;
    o.phase -= std::floor(o.phase);

    double p = o.phase + modulation;

    p -= std::floor(p);

    double s = std::sin(Pi2 * p);

    // формы волны: OPL2 — 4 (если разрешены регистром 01h), OPL3 — 8
    int wave = Opl3() ? (rE0 & 7) : ((reg[1] & 0x20) ? (rE0 & 3) : 0);

    switch (wave)
    {
    case 1: s = s > 0 ? s : 0; break;                                           // половина синуса
    case 2: s = std::fabs(s); break;                                            // модуль
    case 3: s = (std::fmod(p, 0.5) < 0.25) ? std::fabs(s) : 0; break;           // четверти
    case 4: s = p < 0.5 ? std::sin(Pi2 * p * 2) : 0; break;                     // синус двойной частоты, через полпериода
    case 5: s = p < 0.5 ? std::fabs(std::sin(Pi2 * p * 2)) : 0; break;          // «верблюд»
    case 6: s = p < 0.5 ? 1.0 : -1.0; break;                                    // меандр
    case 7:                                                                     // экспоненциальная пила
    {
        double x = p < 0.5 ? p : p - 0.5;
        double v = std::pow(2.0, -x * 16.0);

        s = p < 0.5 ? v : -v;
        break;
    }
    default: break;
    }

    double attenuation = o.level + (r40 & 0x3F) * 0.75;

    // тремоло
    if (r20 & 0x80)
    {
        double depth = (reg[0xBD] & 0x80) ? 4.8 : 1.0;

        attenuation += depth * (0.5 + 0.5 * std::sin(Pi2 * lfoPhase * 3.7));
    }

    return s * std::pow(10.0, -attenuation / 20.0);
}


void PcOpl2::Render(int* samples, int count, int rate)
{
    double dt = 1.0 / rate;
    int channels = Opl3() ? 18 : 9;
    // У Windows без FM-музыки не обходить 9–18 каналов на каждом отсчёте.
    if (std::none_of(std::begin(ops), std::end(ops), [](const Op& op) { return op.stage != 0; }))
    {
        lfoPhase = std::fmod(lfoPhase + dt * count, 1000.0);
        return;
    }

    for (int i = 0; i < count; i++)
    {
        lfoPhase += dt;

        if (lfoPhase > 1000)
        {
            lfoPhase -= 1000;
        }

        double mix = 0;

        for (int c = 0; c < channels; c++)
        {
            if (FourOpSecond(c))
            {
                continue;
            }

            uint8_t c0 = reg[ChannelRegister(0xC0, c)];

            // OPL3: канал звучит, только если направлен влево или вправо (стерео сводим в моно)
            double pan = 1.0;

            if (Opl3())
            {
                int sides = ((c0 >> 4) & 1) + ((c0 >> 5) & 1);

                if (sides == 0)
                {
                    continue;
                }

                pan = sides * 0.5;
            }

            int op1 = ChannelMod(c);
            int op2 = ChannelCar(c);
            int feedback = (c0 >> 1) & 7;

            Op& m = ops[op1];

            if (FourOpFirst(c))
            {
                int op3 = ChannelMod(c + 3);
                int op4 = ChannelCar(c + 3);

                if (m.stage == 0 && ops[op2].stage == 0 && ops[op3].stage == 0 && ops[op4].stage == 0)
                {
                    continue;
                }

                bool cnt1 = (c0 & 1) != 0;
                bool cnt2 = (reg[ChannelRegister(0xC0, c + 3)] & 1) != 0;

                double fb = feedback ? (m.out[0] + m.out[1]) * 0.5 * (double)(1 << feedback) / 128.0 : 0.0;
                double a = Operator(op1, c, fb, dt);

                m.out[1] = m.out[0];
                m.out[0] = a;

                double out;

                if (!cnt1 && !cnt2)
                {
                    // 1 -> 2 -> 3 -> 4
                    double b = Operator(op2, c, a, dt);
                    double d = Operator(op3, c, b, dt);
                    out = Operator(op4, c, d, dt);
                }
                else if (cnt1 && !cnt2)
                {
                    // 1 + (2 -> 3 -> 4)
                    double b = Operator(op2, c, 0, dt);
                    double d = Operator(op3, c, b, dt);
                    out = (a + Operator(op4, c, d, dt)) * 0.5;
                }
                else if (!cnt1 && cnt2)
                {
                    // (1 -> 2) + (3 -> 4)
                    double b = Operator(op2, c, a, dt);
                    double d = Operator(op3, c, 0, dt);
                    out = (b + Operator(op4, c, d, dt)) * 0.5;
                }
                else
                {
                    // 1 + (2 -> 3) + 4
                    double b = Operator(op2, c, 0, dt);
                    double d = Operator(op3, c, b, dt);
                    out = (a + d + Operator(op4, c, 0, dt)) / 3.0;
                }

                mix += out * pan;
                continue;
            }

            if (m.stage == 0 && ops[op2].stage == 0)
            {
                continue;
            }

            bool additive = c0 & 1;

            double fb = feedback ? (m.out[0] + m.out[1]) * 0.5 * (double)(1 << feedback) / 128.0 : 0.0;
            double mo = Operator(op1, c, fb, dt);

            m.out[1] = m.out[0];
            m.out[0] = mo;

            double co = Operator(op2, c, additive ? 0.0 : mo, dt);

            mix += (additive ? (mo + co) * 0.5 : co) * pan;
        }

        samples[i] += (int)(mix * 5000.0);
    }
}



// ============================================================
// Sound Blaster 16
// ============================================================

void PcSb16::MixerReset()
{
    std::memset(mixer, 0, sizeof(mixer));

    mixer[0x22] = 0xCC;     // общая громкость (SB Pro)
    mixer[0x30] = 0xF8;     // общая громкость L/R
    mixer[0x31] = 0xF8;
    mixer[0x32] = 0xF8;     // цифровой звук
    mixer[0x33] = 0xF8;
    mixer[0x34] = 0xF8;     // FM
    mixer[0x35] = 0xF8;
    mixer[0x80] = 0x02;     // IRQ 5
    mixer[0x81] = 0x22;     // DMA 1 и 5
}


void PcSb16::Reset()
{
    std::lock_guard<std::mutex> guard(lock);
    output.clear();
    params.clear();
    paramsWanted = 0;
    std::memset(asp, 0, sizeof(asp));
    asp[0x05] = 0x01;       // как у SB16 без сопроцессора (DOSBox)
    asp[0x09] = 0xF8;
    command = 0;
    resetLatch = false;
    speaker = false;
    rate = 22050;
    blockSize = 0x800;
    active = paused = autoInit = false;
    irq8 = irq16 = false;
    exitAuto = false;
    opl.Reset();
    MixerReset();
    mixerIndex = 0;
    pcm.clear();
    pcmRate = rate;
    pcmPos = 0;
    pcmPrimed = pcmStreaming = false;
}


void PcSb16::RaiseIrq(bool sixteen)
{
    (sixteen ? irq16 : irq8) = true;

    int line = Irq;
    switch (mixer[0x80])
    {
    case 1: line = 9; break; // IRQ 2 на AT перенаправлен на 9
    case 4: line = 7; break;
    case 8: line = 10; break;
    }
    m.RaiseIrq(line);
}


void PcSb16::StartDma(bool sixteen, bool isAuto, bool isStereo, bool isSigned, uint32_t length)
{
    bits16 = sixteen;
    autoInit = isAuto;
    stereo = isStereo;
    signedData = isSigned;

    // длина: в отсчётах (минус 1); в байтах — для счёта до прерывания
    blockBytes = length * (sixteen ? 2 : 1);
    remaining = blockBytes;
    active = true;
    paused = false;
    exitAuto = false;
    lastUs = NowUs();
    owed = 0;

    std::lock_guard<std::mutex> guard(lock);

    pcmRate = rate;
    pcmStreaming = isAuto;
}


void PcSb16::Command(uint8_t value)
{
    if (paramsWanted > 0)
    {
        params.push_back(value);

        if ((int)params.size() < paramsWanted)
        {
            return;
        }

        paramsWanted = 0;
    }
    else
    {
        command = value;
        params.clear();

        // сколько байтов параметров у команды
        int wanted = 0;

        if (value == 0x10 || value == 0x40 || value == 0xE0 || value == 0xE4 || value == 0x38 || value == 0x0F || value == 0xF9) wanted = 1;
        else if (value == 0x0E) wanted = 2;
        else if (value == 0x14 || value == 0x15 || value == 0x16 || value == 0x17 || value == 0x41 || value == 0x42 ||
            value == 0x48 || value == 0x80 || value == 0x74 || value == 0x75 || value == 0x76 || value == 0x77 || value == 0x24) wanted = 2;
        else if ((value & 0xF0) == 0xB0 || (value & 0xF0) == 0xC0) wanted = 3;

        if (wanted)
        {
            paramsWanted = wanted;
            return;
        }
    }

    auto word = [&](int at) { return (uint32_t)params[at] | ((uint32_t)params[at + 1] << 8); };

    switch (command)
    {
    case 0x10:      // прямой вывод 8-битного отсчёта
    {
        std::lock_guard<std::mutex> guard(lock);

        int16_t s = (int16_t)(((int)params[0] - 128) << 8);

        for (int i = 0; i < 4; i++)
        {
            pcm.push_back(s);
        }

        break;
    }

    case 0x14: case 0x15: case 0x16: case 0x17:     // 8 бит, однократно
        StartDma(false, false, false, false, word(0) + 1);
        break;

    case 0x1C: case 0x1D: case 0x1E: case 0x1F:     // 8 бит, автоповтор
        StartDma(false, true, false, false, blockSize + 1);
        break;

    case 0x40:      // постоянная времени
        rate = 1000000 / (256 - params[0]);

        if (mixer[0x0E] & 2)
        {
            rate /= 2;          // стерео SB Pro
        }
        break;

    case 0x41:
        rate = std::max(1u, ((uint32_t)params[0] << 8) | params[1]);
        break;

    case 0x42:      // частота записи с АЦП не меняет частоту воспроизведения
        break;

    case 0x48:
        blockSize = word(0);
        break;

    case 0x80:      // тишина заданной длины
        RaiseIrq(false);
        break;

    case 0x90: case 0x91:       // высокоскоростной 8 бит
        StartDma(false, command == 0x90, (mixer[0x0E] & 2) != 0, false, blockSize + 1);
        break;

    case 0xD0: paused = true; break;
    case 0xD4: paused = false; break;
    case 0xD5: paused = true; break;
    case 0xD6: paused = false; break;
    case 0xD9: case 0xDA: exitAuto = true; break;
    case 0xD1: speaker = true; break;
    case 0xD3: speaker = false; break;
    case 0xD8: output.push_back(speaker ? 0xFF : 0x00); break;

    case 0xE0: output.push_back((uint8_t)~params[0]); break;
    case 0xE1: output.push_back(4); output.push_back(5); break;     // DSP 4.05

    case 0xE3:
    {
        const char* text = "COPYRIGHT (C) CREATIVE TECHNOLOGY LTD, 1992.";

        for (const char* p = text; *p; p++)
        {
            output.push_back((uint8_t)*p);
        }

        output.push_back(0);
        break;
    }

    case 0x0E: asp[params[0]] = params[1]; break;       // ASP: записать регистр
    case 0x0F: output.push_back(asp[params[0]]); break; // ASP: прочитать регистр

    case 0xF9:      // ASP: служебный запрос (ответы как у SB16 без сопроцессора)
    {
        uint8_t answer = 0x00;

        switch (params[0])
        {
        case 0x0E: answer = 0xFF; break;
        case 0x0F: answer = 0x07; break;
        case 0x37: answer = 0x38; break;
        default: break;
        }

        output.push_back(answer);
        break;
    }

    case 0xE4: testRegister = params[0]; break;
    case 0xE8: output.push_back(testRegister); break;
    case 0xF2: RaiseIrq(false); break;
    case 0xF3: RaiseIrq(true); break;
    case 0xF8: output.push_back(0); break;

    default:
        if ((command & 0xF0) == 0xB0 || (command & 0xF0) == 0xC0)
        {
            // Bx/Cx: 16/8 бит; бит 2 — автоповтор; режим: 10h знаковые, 20h стерео
            bool sixteen = (command & 0xF0) == 0xB0;
            bool isAuto = (command & 0x04) != 0;
            uint8_t mode = params[0];

            StartDma(sixteen, isAuto, (mode & 0x20) != 0, (mode & 0x10) != 0, word(1) + 1);
        }
        break;
    }
}


uint8_t PcSb16::Read(uint16_t port)
{
    if (pcTrace && port >= 0x224 && port <= 0x22F && port != 0x22C && port != 0x22E)
    {
        static int traced = 0;

        if (traced++ < 4000)
        {
            std::fprintf(pcTrace, "sb16 in %03X (mixer idx %02X, out %zu)\n", port, mixerIndex, output.size());
        }
    }

    if (port >= 0x388 || port == 0x220 || port == 0x228 || port == 0x222)
    {
        return port == 0x389 || port == 0x38B ? 0xFF : opl.Status();
    }

    switch (port)
    {
    case 0x225:
        if (mixerIndex == 0x82)
        {
            return (uint8_t)((irq8 ? 1 : 0) | (irq16 ? 2 : 0));
        }

        return mixer[mixerIndex];

    case 0x22A:
        if (!output.empty())
        {
            lastRead = output.front();
            output.pop_front();
        }

        return lastRead;

    case 0x22C:
        return 0x7F;        // готов принять команду

    case 0x22E:
        irq8 = false;       // подтверждение 8-битного прерывания
        return output.empty() ? 0x7F : 0xFF;

    case 0x22F:
        irq16 = false;
        return 0xFF;

    default:
        return 0xFF;
    }
}


void PcSb16::Write(uint16_t port, uint8_t value)
{
    // отладка (headless trace.txt): первые обращения драйвера к DSP и микшеру
    if (pcTrace && port >= 0x224 && port <= 0x22F)
    {
        static int traced = 0;

        if (traced++ < 4000)
        {
            std::fprintf(pcTrace, "sb16 out %03X=%02X\n", port, value);
        }
    }

    switch (port)
    {
    case 0x388: case 0x220: case 0x228:
        opl.WriteIndex(value, 0);
        return;

    case 0x222: case 0x38A:
        opl.WriteIndex(value, 1);
        return;

    case 0x389: case 0x221: case 0x229: case 0x223: case 0x38B:
    {
        std::lock_guard<std::mutex> guard(lock);
        opl.WriteData(value);
        return;
    }

    case 0x224:
        mixerIndex = value;
        return;

    case 0x225:
    {
        std::lock_guard<std::mutex> guard(lock);
        if (mixerIndex == 0x00)
        {
            uint8_t irq = mixer[0x80], dma = mixer[0x81];
            MixerReset();
            mixer[0x80] = irq;
            mixer[0x81] = dma;
        }
        else if (mixerIndex == 0x80)
        {
            // Драйвер Win9x программирует ресурсы карты через CT1745.
            // Не занимать IRQ SCI (9) и сетевой карты (10).
            uint8_t irq = value & 0x0F;
            if (irq == 2 || irq == 4 || (irq == 1 && !m.config.acpi) || (irq == 8 && !m.config.network))
                mixer[0x80] = irq;
        }
        else if (mixerIndex == 0x81)
        {
            uint8_t low = value & 0x0B, high = value & 0xE0;
            if (low == 1 || low == 2 || low == 8) mixer[0x81] = (mixer[0x81] & 0xE0) | low;
            // При включённом AHA-1542 канал 6 занят SCSI.
            if (high == 0x20 || high == 0x80 || (high == 0x40 && !m.config.scsi))
                mixer[0x81] = (mixer[0x81] & 0x0B) | high;
        }
        else if (mixerIndex != 0x82)
        {
            mixer[mixerIndex] = value;
        }
        return;
    }

    case 0x226:
        if (value & 1)
        {
            resetLatch = true;
        }
        else if (resetLatch)
        {
            // сброс DSP: ответ AAh
            std::lock_guard<std::mutex> guard(lock);
            resetLatch = false;
            output.clear();
            output.push_back(0xAA);
            paramsWanted = 0;
            params.clear();
            irq8 = irq16 = false;
            active = paused = autoInit = exitAuto = false;
            pcm.clear();
            pcmPos = 0;
            pcmPrimed = pcmStreaming = false;
            speaker = false;
        }
        return;

    case 0x22C:
        Command(value);
        return;

    default:
        return;
    }
}


void PcSb16::Update()
{
    if (!active)
    {
        return;
    }

    double now = NowUs();
    double dt = (now - lastUs) / 1e6;

    lastUs = now;

    if (paused || dt <= 0 || dt > 0.5)
    {
        return;
    }

    owed += dt * rate;

    int frames = (int)owed;

    owed -= frames;

    frames = std::min(frames, 8192);

    if (!frames) return;
    uint8_t mask = mixer[0x81];
    int channel = bits16 ? (mask & 0x80 ? 7 : mask & 0x40 ? 6 : 5)
        : (mask & 0x08 ? 3 : mask & 0x01 ? 0 : 1);
    int bytesPerSample = bits16 ? 2 : 1;
    int perFrame = bytesPerSample * (stereo ? 2 : 1);

    // Most timer slices are much shorter than 512 samples. Keep their
    // intermediate PCM off the allocator, including during guest boot.
    int16_t local[512];
    std::vector<int16_t> overflow;
    if (frames > 512) overflow.resize((size_t)frames);
    int16_t* out = frames > 512 ? overflow.data() : local;
    int produced = 0;

    for (int f = 0; f < frames && active; f++)
    {
        uint8_t data[4] = {};

        m.DmaTransfer(channel, data, (uint32_t)perFrame);

        int sum = 0;

        for (int s = 0; s < (stereo ? 2 : 1); s++)
        {
            int v;

            if (bits16)
            {
                int16_t raw = (int16_t)(data[s * 2] | (data[s * 2 + 1] << 8));

                v = signedData ? raw : (int)(uint16_t)raw - 32768;
            }
            else
            {
                v = signedData ? (int)(int8_t)data[s] * 256 : ((int)data[s] - 128) * 256;
            }

            sum += v;
        }

        out[produced++] = (int16_t)(sum / (stereo ? 2 : 1));

        remaining -= std::min<uint32_t>(remaining, (uint32_t)perFrame);

        if (remaining == 0)
        {
            RaiseIrq(bits16);

            if (autoInit && !exitAuto)
            {
                remaining = blockBytes;
            }
            else
            {
                active = false;
            }
        }
    }

    std::lock_guard<std::mutex> guard(lock);

    pcmStreaming = active && autoInit;
    pcm.insert(pcm.end(), out, out + produced);

    // не больше 0,25 с в запасе: иначе звук отстаёт
    size_t limit = (size_t)pcmRate / 4 + 4096;

    if (pcm.size() > limit)
    {
        pcm.erase(pcm.begin(), pcm.begin() + (pcm.size() - limit));
    }
}


void PcSb16::Mix(short* samples, int count, int outRate)
{
    if (!enabled || count <= 0 || outRate <= 0)
    {
        return;
    }

    // No heap allocation for a normal Android audio callback.
    int scratch[1024];
    std::vector<int> large;
    if (count > 1024) large.resize((size_t)count);
    int* mix = count > 1024 ? large.data() : scratch;
    if (count <= 1024) std::fill_n(mix, count, 0);
    std::lock_guard<std::mutex> guard(lock);

    // цифровой звук с пересчётом частоты
    {
        double step = (double)pcmRate / outRate;

        // запас ~40 мс перед началом: гость кладёт звук порциями, поток вывода берёт ровно — без запаса каждая
        // пауза между порциями даёт щелчок
        size_t reserve = (size_t)pcmRate / 25;

        // короткий звук (DMA уже кончился, больше данных не будет) — сразу
        if (!pcmPrimed && (pcm.size() >= reserve || !pcmStreaming))
        {
            pcmPrimed = true;
        }

        // пересчёт частоты с линейной интерполяцией (ступеньки давали металлический призвук на 11/22 кГц)
        for (int i = 0; i < count && pcmPrimed && !pcm.empty(); i++)
        {
            int a = pcm[0];
            int b = pcm.size() > 1 ? pcm[1] : a;

            mix[(size_t)i] = a + (int)((b - a) * pcmPos);

            pcmPos += step;

            while (pcmPos >= 1.0 && !pcm.empty())
            {
                pcm.pop_front();
                pcmPos -= 1.0;
            }
        }

        if (pcm.empty())
        {
            pcmPrimed = false;
            pcmPos = 0;
        }
    }

    double digital = (mixer[0x32] >> 3) / 31.0;
    double master = (mixer[0x30] >> 3) / 31.0;

    for (int i = 0; i < count; i++)
    {
        mix[(size_t)i] = (int)(mix[(size_t)i] * digital * 0.8);
    }

    opl.Render(mix, count, outRate);

    for (int i = 0; i < count; i++)
    {
        int v = samples[i] + (int)(mix[(size_t)i] * master);

        samples[i] = (short)std::clamp(v, -32768, 32767);
    }
}
