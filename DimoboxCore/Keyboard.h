#pragma once

#include "Input.h"

#include <mutex>


class Interrupt;


class Keyboard
{

private:

    KeyEvent buffer[64];

    int readPosition;

    int writePosition;

    Interrupt* interrupt;

    // Press() вызывается из главного потока, Read() — из потока CPU
    std::mutex lock;


public:

    Keyboard();

    void ConnectInterrupt(Interrupt* irq);

    void Press(KeyEvent key);

    // KeyCode::None, если буфер пуст
    KeyEvent Read();

};
