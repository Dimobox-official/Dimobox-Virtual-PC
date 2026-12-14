#include "Keyboard.h"
#include "Interrupt.h"
#include <iostream>


Keyboard::Keyboard()
{
    readPosition = 0;
    writePosition = 0;

    interrupt = nullptr;


    for (int i = 0; i < 64; i++)
    {
        buffer[i] = KeyEvent{ KeyCode::None, 0 };
    }
}

void Keyboard::ConnectInterrupt(Interrupt* irq)
{
    interrupt = irq;
}


void Keyboard::Press(KeyEvent key)
{
    std::lock_guard<std::mutex> guard(lock);

    std::cout
        << "Keyboard Press: code "
        << (int)key.code
        << " char "
        << (int)(unsigned char)key.ch
        << "\n";


    buffer[writePosition] = key;


    writePosition++;


    if (writePosition >= 64)
    {
        writePosition = 0;
    }



    if (interrupt != nullptr)
    {

        std::cout
            << "IRQ REQUEST\n";


        interrupt->Request(1);
    }

}


KeyEvent Keyboard::Read()
{
    std::lock_guard<std::mutex> guard(lock);

    if (readPosition == writePosition)
    {
        return KeyEvent{ KeyCode::None, 0 };
    }


    KeyEvent result =
        buffer[readPosition];


    readPosition++;


    if (readPosition >= 64)
    {
        readPosition = 0;
    }


    return result;
}
