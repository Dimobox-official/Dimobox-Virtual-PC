#pragma once

#include <atomic>
#include <functional>
#include <thread>


// Команды запущенной ВМ от менеджера. Эмулятор создаёт именованные события Windows
//   Local\DimoboxCore.<pid>.PowerOff / .Reset / .Pause / .Media / .Shutdown (кнопка питания ACPI)
// менеджер открывает их по номеру процесса и взводит (SetEvent).
class PcHostControl
{

public:

    enum Command { PowerOff = 0, Reset = 1, Pause = 2, Media = 3, Shutdown = 4 };

    ~PcHostControl();

    // handler вызывается из служебного потока
    bool Start(std::function<void(int)> handler);

    void Stop();


private:

    void* events[5] = {};

    std::thread worker;

    std::atomic<bool> running{ false };

    std::function<void(int)> onCommand;
};
