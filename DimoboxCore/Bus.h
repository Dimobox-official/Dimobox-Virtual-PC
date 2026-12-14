#pragma once

#include "Memory.h"
#include "VGA.h"
#include "Keyboard.h"
#include "Interrupt.h"
#include "Timer.h"
#include "Disk.h"
#include "Shell.h"
#include "CPU.h"
#include "FileSystem.h"
#include "ExtendedMemory.h"
#include "BiosRom.h"
#include "SoundDevice.h"
#include "MemoryMap.h"
#include "DimoGui.h"

#include <vector>
#include <chrono>
#include <thread>


class Bus
{

public:

    Memory memory;

    // расширенная RAM 512 МБ (адреса MemoryMap::ExtRamStart..ExtRamEnd)
    ExtendedMemory extMemory;

    // образ BIOS ROM (MemoryMap::BiosStart..BiosEnd), только чтение
    std::vector<unsigned char> biosRom;

    // объём RAM машины в МБ (по умолчанию 512; задаётся настройками ВМ через SetRamSize)
    unsigned int ramSizeMb = 512;

    // звук: порты 0x80 (частота) и 0x81 (включение)
    SoundDevice sound;

    // итог BIOS POST и наличие звукового устройства — для заголовка оболочки
    PostResult lastPost;

    bool audioAvailable = false;

    // порт 0x82: миллисекунды с запуска шины (IN EAX, 82h) — для пауз в программах
    static const unsigned short PortClock = 0x82;

    std::chrono::steady_clock::time_point startTime;

    VGA vga;

    Keyboard keyboard;

    Interrupt interrupt;

    Timer timer;

    Disk disk;

    Shell shell;

    // процессор: выполняет ОС и программы DEXE; Shell достаёт его отсюда
    CPU cpu;

    // DimoFS поверх bus.disk (монтируется в main после Disk::Load)
    FileSystem fs;

    // графическая оболочка (команда gui): кадр, клавиши и мышь между окном и потоком процессора
    DimoGuiLink guiLink;


    Bus();


    // порты ввода-вывода (IN / OUT)
    unsigned int IoRead(
        unsigned short port
    );


    void IoWrite(
        unsigned short port,
        unsigned int value
    );


    unsigned char Read(
        int address
    );


    void Write(
        int address,
        unsigned char value
    );


    void HandleKeyboard();


    // пересобирает BIOS под объём RAM машины (16..512 МБ) и запоминает его
    void SetRamSize(
        unsigned int ramMb
    );

};