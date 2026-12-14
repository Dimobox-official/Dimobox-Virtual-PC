#pragma once

#include <atomic>


// Звуковое устройство: квадратная волна через порты ввода-вывода.
//
//   порт 0x80  запись: частота в Гц (20..20000); чтение: текущая частота
//   порт 0x81  запись: 0 — тишина, любое другое значение — звук
//
// Устройство не знает о SDL: SoundOutput (SoundOutput.cpp) вызывает Fill()
// из своего потока и отдаёт буфер звуковой карте.
// дополнительный источник звука (Sound Blaster): прибавляет свои отсчёты к буферу
class AudioSource
{

public:

    virtual ~AudioSource() = default;

    virtual void Mix(short* samples, int count, int rate) = 0;
};


class SoundDevice
{

public:

    static const unsigned short PortFrequency = 0x80;

    static const unsigned short PortControl = 0x81;

    static const int SampleRate = 44100;

    // подключённый источник (может быть nullptr)
    std::atomic<AudioSource*> source{ nullptr };

    // звук выключен из окна ВМ: всё считается как обычно (DMA гостя идёт), на выход — тишина
    std::atomic<bool> muted{ false };

    static const int DefaultFrequency = 440;


    SoundDevice();


    void Write(
        unsigned short port,
        unsigned int value
    );


    unsigned int Read(
        unsigned short port
    ) const;


    int Frequency() const;

    bool IsOn() const;

    // Общая громкость после смешивания всех источников, 0..100%; не останавливает DMA.
    int Volume() const;

    void SetVolume(int percent);


    // count отсчётов 16-бит моно; вызывается из потока звука
    void Fill(
        short* samples,
        int count
    );

    void FillSound(short* samples, int count);


private:

    std::atomic<int> frequency;

    std::atomic<bool> on;

    std::atomic<int> volumePercent{ 100 };

    // фаза волны: меняется только потоком звука
    double phase;

};
