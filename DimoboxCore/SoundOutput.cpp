#include "SoundOutput.h"
#include "SoundDevice.h"

#include <SDL2/SDL.h>


namespace
{

    // SDL вызывает обратный вызов из своего потока и просит заполнить stream
    void SDLCALL FillAudio(
        void* userdata,
        Uint8* stream,
        int length
    )
    {
        SoundDevice* device = static_cast<SoundDevice*>(userdata);

        device->Fill(
            reinterpret_cast<short*>(stream),
            length / (int)sizeof(short)
        );
    }

}



SoundOutput::SoundOutput()
    : deviceId(0)
{

}



SoundOutput::~SoundOutput()
{
    Stop();
}



bool SoundOutput::Start(SoundDevice& device)
{
    if (deviceId != 0)
    {
        return true;
    }

    if (SDL_InitSubSystem(SDL_INIT_AUDIO) != 0)
    {
        return false;
    }

    SDL_AudioSpec want = {};

    want.freq = SoundDevice::SampleRate;
    want.format = AUDIO_S16SYS;
    want.channels = 1;
    want.samples = 512;
    want.callback = FillAudio;
    want.userdata = &device;

    deviceId = SDL_OpenAudioDevice(nullptr, 0, &want, nullptr, 0);

    if (deviceId == 0)
    {
        return false;
    }

    SDL_PauseAudioDevice(deviceId, 0);

    return true;
}



void SoundOutput::Stop()
{
    if (deviceId != 0)
    {
        SDL_CloseAudioDevice(deviceId);

        deviceId = 0;
    }
}
