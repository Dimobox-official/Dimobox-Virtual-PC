#pragma once

#include <cstdint>
#include <deque>
#include <mutex>
#include <vector>

class PcState;

#include "SoundDevice.h"


class PcMachine;


// FM-синтезатор Yamaha OPL2 (AdLib): 9 каналов по 2 оператора, огибающие ADSR, 4 формы волны,
// таймеры (по ним игры находят AdLib). Порты 388h/389h и 220h..223h, 228h/229h.
class PcOpl2
{

public:


    // снимок состояния (PcSnapshot.cpp): сохранить или восстановить поля
    void Snapshot(PcState& s);
    void Reset();

    uint8_t Status();

    // bank 0 — порты 388h/220h/228h, bank 1 — 38Ah/222h (второй набор регистров OPL3)
    void WriteIndex(uint8_t index, int bank = 0) { this->index = (uint16_t)(index | (bank ? 0x100 : 0)); }

    void WriteData(uint8_t value);

    // count отсчётов моно (с прибавлением к samples); стерео OPL3 сводится в моно
    void Render(int* samples, int count, int rate);


private:

    // OPL3 (YMF262): 2 x 256 регистров, 18 каналов (36 операторов), режим OPL3 — бит 0 регистра 105h
    uint16_t index = 0;
    uint8_t reg[512] = {};

    double timerStart[2] = {};
    bool timerRunning[2] = {};
    uint8_t status = 0;

    struct Op
    {
        double phase = 0;
        double level = 96;          // ослабление, дБ
        int stage = 0;              // 0 тишина, 1 атака, 2 спад, 3 удержание, 4 затухание
        double out[2] = {};
    };

    Op ops[36];
    bool keyOn[18] = {};
    double lfoPhase = 0;

    bool Opl3() const { return (reg[0x105] & 1) != 0; }

    // канал — первый в 4-операторной паре (0-2, 9-11) и пара включена (регистр 104h)
    bool FourOpFirst(int channel) const;
    bool FourOpSecond(int channel) const;

    void KeyOn(int channel, bool on);

    double Operator(int op, int channel, double modulation, double dt);

};


// Sound Blaster 16 (DSP 4.05) на 220h, по умолчанию IRQ 5 и DMA 1/5, микшер CT1745, OPL3 (FM 18 каналов).
// Цифровой звук берётся из памяти через контроллер DMA 8237 и отдаётся в поток звука хоста.
class PcSb16 : public AudioSource
{

public:


    // снимок состояния (PcSnapshot.cpp): сохранить или восстановить поля
    void Snapshot(PcState& s);
    explicit PcSb16(PcMachine& machine) : m(machine) {}

    void Reset();

    bool Handles(uint16_t port) const
    {
        return (port >= 0x220 && port <= 0x22F) || (port >= 0x388 && port <= 0x38B);
    }

    uint8_t Read(uint16_t port);

    void Write(uint16_t port, uint8_t value);

    // из цикла устройств: забрать отсчёты из DMA, прерывания конца блока
    void Update();

    // поток звука: добавить к samples (моно)
    void Mix(short* samples, int count, int rate) override;

    bool enabled = true;

    static const int Irq = 5;


private:

    PcMachine& m;

    PcOpl2 opl;

    // DSP
    std::deque<uint8_t> output;
    std::vector<uint8_t> params;
    uint8_t command = 0;
    int paramsWanted = 0;
    bool resetLatch = false;
    bool speaker = false;
    uint8_t testRegister = 0;

    // регистры ASP/CSP (команды DSP 0Eh/0Fh): драйвер Windows 9x по ним ищет сопроцессор и без ответа
    // считает карту неисправной
    uint8_t asp[256] = {};
    uint32_t rate = 22050;
    uint32_t blockSize = 0x800;
    uint8_t lastRead = 0xAA;

    // DMA
    bool active = false;
    bool paused = false;
    bool autoInit = false;
    bool bits16 = false;
    bool stereo = false;
    bool signedData = false;
    uint32_t blockBytes = 0;
    uint32_t remaining = 0;
    double lastUs = 0;
    double owed = 0;
    bool exitAuto = false;

    bool irq8 = false;
    bool irq16 = false;

    // микшер
    uint8_t mixerIndex = 0;
    uint8_t mixer[256] = {};

    // готовые отсчёты (моно, частота rate) для потока звука
    std::mutex lock;
    std::deque<int16_t> pcm;
    uint32_t pcmRate = 22050;
    double pcmPos = 0;
    bool pcmPrimed = false;         // запас набран: без него звук рвётся на каждом опустошении очереди (треск, писк)
    bool pcmStreaming = false;      // для потока звука, защищено lock

    void Command(uint8_t value);

    void StartDma(bool sixteen, bool isAuto, bool isStereo, bool isSigned, uint32_t length);

    void RaiseIrq(bool sixteen);

    void MixerReset();
};
