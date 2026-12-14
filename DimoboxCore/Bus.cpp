#include "Bus.h"
#include <iostream>



void Bus::HandleKeyboard()
{

    if (interrupt.Check())
    {

        int irq = interrupt.GetIRQ();


        if (irq == 1)
        {
            KeyEvent key = keyboard.Read();



            shell.HandleKey(
                *this,
                key
            );
        }


        interrupt.Clear();

    }

}



Bus::Bus()
    : biosRom(BuildBiosImage(MemoryMap::ExtRamSize)),
    startTime(std::chrono::steady_clock::now())
{

}



// RAM машины в мегабайтах (16..512): POST проверяет именно этот объём
void Bus::SetRamSize(
    unsigned int ramMb
)
{
    ramSizeMb = ramMb;

    biosRom = BuildBiosImage(ramMb * 1024u * 1024u);
}



unsigned char Bus::Read(int address)
{

    // RAM

    if (address < 1024)
    {
        return memory.Read(address);
    }



    // BIOS ROM (только чтение)

    else if (address >= MemoryMap::BiosStart &&
        address < MemoryMap::BiosEnd)
    {
        return biosRom[address - MemoryMap::BiosStart];
    }



    // расширенная RAM 512 МБ

    else if (address >= MemoryMap::ExtRamStart &&
        address < MemoryMap::ExtRamEnd)
    {
        return extMemory.Read(
            (unsigned int)(address - MemoryMap::ExtRamStart)
        );
    }



    // Keyboard

    else if (address >= 0x2000 &&
        address < 0x2100)
    {
        return static_cast<unsigned char>(
            keyboard.Read().ch
            );
    }



    // Timer

    else if (address >= 0x3000 &&
        address < 0x3100)
    {
        return static_cast<unsigned char>(
            timer.GetTicks() & 0xFF
            );
    }



    // Disk

    else if (address >= 0x4000 &&
        address < 0x8000)
    {

        return disk.Read(
            address - 0x4000
        );

    }



    return 0;

}





void Bus::Write(
    int address,
    unsigned char value
)
{

    if (address < 1024)
    {
        memory.Write(
            address,
            value
        );
    }



    // BIOS ROM не записывается; запись игнорируется

    else if (address >= MemoryMap::BiosStart &&
        address < MemoryMap::BiosEnd)
    {
        return;
    }



    else if (address >= MemoryMap::ExtRamStart &&
        address < MemoryMap::ExtRamEnd)
    {
        extMemory.Write(
            (unsigned int)(address - MemoryMap::ExtRamStart),
            value
        );
    }



    else if (address >= 0x1000 &&
        address < 0x1050)
    {
        vga.Write(
            address - 0x1000,
            value
        );
    }

}


unsigned int Bus::IoRead(unsigned short port)
{
    if (port == PortClock)
    {
        // чтение таймера занимает около 1 мс, как тик аппаратного таймера:
        // опрос в цикле не тратит лимит шагов и не грузит процессор хоста
        std::this_thread::sleep_for(std::chrono::milliseconds(1));

        auto elapsed = std::chrono::steady_clock::now() - startTime;

        return (unsigned int)std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count();
    }

    if (port == SoundDevice::PortFrequency ||
        port == SoundDevice::PortControl)
    {
        return sound.Read(port);
    }

    // неизвестный порт читается как 0, как на реальной шине без устройства
    return 0;
}



void Bus::IoWrite(
    unsigned short port,
    unsigned int value
)
{
    if (port == SoundDevice::PortFrequency ||
        port == SoundDevice::PortControl)
    {
        sound.Write(port, value);
    }
}
