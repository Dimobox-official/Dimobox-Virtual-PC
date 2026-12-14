#pragma once

#include <cstdint>
#include <deque>
#include <mutex>
#include <string>

#include "SoundDevice.h"


class PcMachine;


// Intel ICH AC'97 (PCI 8086:2415) с кодеком SigmaTel STAC9700 (как у QEMU).
// Драйвер есть в самой Windows XP (ac97intc), для Windows 98/ME и Linux (snd-intel8x0) — стандартные.
// Микшер — порты NAMBAR (BAR0, 256 байт), шинный мастер — NABMBAR (BAR1, 64 байта): каналы ввода, вывода и микрофона,
// у каждого список из 32 буферов (BDL) в памяти. Выводится канал PCM Out (стерео 16 бит, частота 8..48 кГц).
class PcAc97 : public AudioSource
{

public:

    explicit PcAc97(PcMachine& machine) : m(machine) {}

    void Reset();

    void ResetCodec();

    uint32_t MixerRead(uint32_t offset, int bytes);

    void MixerWrite(uint32_t offset, uint32_t value, int bytes);

    uint32_t BusRead(uint32_t offset, int bytes);

    void BusWrite(uint32_t offset, uint32_t value, int bytes);

    // продвинуть вывод по часам хоста, прерывание
    void Update();

    void Mix(short* samples, int count, int rate) override;

    // для отладки (state.txt тестового режима): обращения, состояние каналов, буфер звука
    std::string Debug();
    uint32_t mixerReads = 0, mixerWrites = 0, busReads = 0, busWrites = 0, irqs = 0, framesOut = 0;

    bool enabled = true;

    static const int Irq = 11;

    uint16_t mixerBase = 0;
    uint16_t busBase = 0;


private:

    PcMachine& m;

    uint16_t mixer[64] = {};

    struct Channel
    {
        uint32_t bdbar = 0;
        uint8_t civ = 0;
        uint8_t lvi = 0;
        uint16_t sr = 1;        // DCH: остановлен
        uint16_t picb = 0;
        uint8_t piv = 0;
        uint8_t cr = 0;

        uint32_t bufferAddress = 0;
        uint32_t bufferSamples = 0;
        uint32_t position = 0;  // отсчётов от начала буфера
        uint16_t bufferFlags = 0;
        double owed = 0;
        double lastUs = 0;
    };

    Channel ch[3];

    uint32_t globalControl = 0;
    uint32_t globalStatus = 0;
    uint8_t semaphore = 0;

    std::mutex lock;
    std::deque<int16_t> pcm;
    int pcmRate = 48000;
    double pcmPos = 0;

    void ChannelReset(Channel& c);
    void LoadBuffer(Channel& c);
    void Run(int index, double nowUs);
    uint8_t ChannelRead(Channel& c, uint32_t reg);
    void ChannelWrite(int index, uint32_t reg, uint32_t value, int bytes);
    void UpdateIrq();
};
