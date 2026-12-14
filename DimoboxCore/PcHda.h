#pragma once

#include <cstdint>
#include <deque>
#include <mutex>

#include "SoundDevice.h"

class PcMachine;
class PcState;


// Intel High Definition Audio: контроллер ICH6 (PCI 8086:2668, регистры в памяти, BAR0 16 КБ, IRQ 11)
// и один кодек с выходом: группа функций Audio (узел 1), ЦАП (узел 2) и разъём «Динамики» (узел 3).
// Такой кодек понимают встроенные драйверы Windows Vista/7/8/10/11 и Linux (snd-hda-intel).
//
// Команды кодеку — через кольца CORB/RIRB или регистры немедленной команды. Звук — потоки вывода
// со списками буферов (BDL): отсчёты читаются из памяти гостя с настоящей скоростью и уходят в звук хоста.
class PcHda : public AudioSource
{

public:

    explicit PcHda(PcMachine& machine) : m(machine) {}

    // снимок состояния (PcSnapshot.cpp)
    void Snapshot(PcState& s);

    void Reset();

    // регистры: смещение в BAR0
    uint32_t Read(uint32_t offset, int bytes);

    void Write(uint32_t offset, uint32_t value, int bytes);

    // из цикла устройств: потоки DMA и прерывания
    void Update();

    // поток звука хоста: добавить к samples (моно)
    void Mix(short* samples, int count, int rate) override;

    // звук от самого эмулятора (оболочка Dimobox Core): отсчёты 16 бит моно идут на выход ЦАП как от гостя
    void PushPcm(const int16_t* samples, size_t count, int rate);

    void ClearPcm();

    // сколько отсчётов ещё в очереди
    size_t QueuedPcm();

    bool enabled = false;

    static const int Irq = 11;

    static const uint32_t Size = 0x4000;

    // потоки: 4 ввода (0..3), затем 4 вывода (4..7)
    static const int InputStreams = 4;
    static const int OutputStreams = 4;
    static const int Streams = InputStreams + OutputStreams;

    // кодек: идентификатор (как у выхода HDA в QEMU — драйверы берут его как обычный кодек)
    static const uint32_t CodecId = 0x1AF40021;


private:

    PcMachine& m;

    // регистры контроллера и потоков (0x00..0x17F) — как байты, с действиями при записи
    uint8_t reg[0x180] = {};

    // CORB/RIRB
    uint16_t corbRp = 0;
    bool corbRpReset = false;
    uint16_t rirbWp = 0;
    int rirbCount = 0;

    // потоки: позиция в списке буферов
    struct Stream
    {
        uint32_t bdlIndex = 0;
        uint32_t bdlOffset = 0;
        double owed = 0;
        double lastUs = 0;
        bool running = false;
    };

    Stream stream[Streams];

    // кодек
    uint8_t dacStream = 0;          // метка потока (4 бита) и канал ЦАП
    uint8_t dacChannel = 0;
    uint16_t dacFormat = 0x0011;    // 48 кГц, 16 бит, стерео
    uint8_t ampGain[2] = { 0x4A, 0x4A };
    bool ampMute[2] = {};
    uint8_t pinControl = 0x40;      // выход включён
    uint8_t power[4] = {};
    uint8_t unsolicited = 0;
    uint8_t eapd = 0x02;

    uint8_t dacChannels = 1;     // число каналов преобразователя минус 1 (F2D/72D)
    uint32_t configDefault = 0x90170110;     // встроенные динамики

    // звук для хоста (моно, частота потока)
    std::mutex lock;
    std::deque<int16_t> pcm;
    int pcmRate = 48000;
    double pcmPos = 0;

    uint32_t Get32(uint32_t o) const { return reg[o] | reg[o + 1] << 8 | reg[o + 2] << 16 | (uint32_t)reg[o + 3] << 24; }

    uint16_t Get16(uint32_t o) const { return (uint16_t)(reg[o] | reg[o + 1] << 8); }

    void Put32(uint32_t o, uint32_t v) { for (int i = 0; i < 4; i++) reg[o + i] = (uint8_t)(v >> (8 * i)); }

    void Put16(uint32_t o, uint16_t v) { reg[o] = (uint8_t)v; reg[o + 1] = (uint8_t)(v >> 8); }

    void WriteByte(uint32_t offset, uint8_t value);

    void ControllerReset();

    void StreamReset(int n);

    // выполнить команды из CORB до указателя записи
    void ProcessCorb();

    // команда кодеку -> ответ
    uint32_t Codec(uint32_t command);

    uint32_t Parameter(int nid, int id);

    uint32_t InterruptStatus() const;

    void UpdateIrq();

    void RunStream(int n, double nowUs);
};
