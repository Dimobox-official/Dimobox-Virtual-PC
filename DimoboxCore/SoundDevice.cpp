#include "SoundDevice.h"

#include <algorithm>


SoundDevice::SoundDevice()
    : frequency(DefaultFrequency),
    on(false),
    phase(0.0)
{

}



void SoundDevice::Write(
    unsigned short port,
    unsigned int value
)
{
    if (port == PortFrequency)
    {
        frequency = (int)std::clamp<unsigned int>(value, 20u, 20000u);
    }
    else if (port == PortControl)
    {
        on = value != 0;
    }
}



unsigned int SoundDevice::Read(unsigned short port) const
{
    if (port == PortFrequency)
    {
        return (unsigned int)frequency.load();
    }

    if (port == PortControl)
    {
        return on.load() ? 1u : 0u;
    }

    return 0;
}



int SoundDevice::Frequency() const
{
    return frequency.load();
}



bool SoundDevice::IsOn() const
{
    return on.load();
}



int SoundDevice::Volume() const
{
    return volumePercent.load();
}


void SoundDevice::SetVolume(int percent)
{
    volumePercent.store(std::clamp(percent, 0, 100));
}


void SoundDevice::Fill(
    short* samples,
    int count
)
{
    FillSound(samples, count);

    // Сначала потребляем звук всех устройств, даже при нулевой громкости или mute.
    const int volume = muted.load() ? 0 : volumePercent.load();

    if (volume == 0)
    {
        std::fill(samples, samples + count, (short)0);
    }
    else if (volume < 100)
    {
        for (int i = 0; i < count; i++)
        {
            samples[i] = (short)((int)samples[i] * volume / 100);
        }
    }
}


void SoundDevice::FillSound(short* samples, int count)
{
    // громкость умеренная: квадратная волна звучит громче синуса той же амплитуды
    const short amplitude = 4000;

    if (!on.load())
    {
        std::fill(samples, samples + count, (short)0);

        if (AudioSource* extra = source.load())
        {
            extra->Mix(samples, count, SampleRate);
        }

        return;
    }

    double step = (double)frequency.load() / SampleRate;

    for (int i = 0; i < count; i++)
    {
        samples[i] = phase < 0.5 ? amplitude : -amplitude;

        phase += step;

        if (phase >= 1.0)
        {
            phase -= 1.0;
        }
    }

    if (AudioSource* extra = source.load())
    {
        extra->Mix(samples, count, SampleRate);
    }
}
