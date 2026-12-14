#pragma once


class SoundDevice;


// Вывод звука через SDL2 Audio. Один поток SDL читает SoundDevice::Fill().
// SDL переносим на Android, поэтому этот класс — единственное место с SDL-звуком.
class SoundOutput
{

public:

    SoundOutput();

    ~SoundOutput();


    // true — звуковое устройство открыто; false — звука нет, эмулятор работает без него
    bool Start(SoundDevice& device);

    void Stop();


private:

    unsigned int deviceId;

};
