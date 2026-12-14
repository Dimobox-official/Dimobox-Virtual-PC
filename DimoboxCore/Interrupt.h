#pragma once

#include <atomic>


class Interrupt
{

private:

    // выставляется из главного потока, читается потоком CPU
    std::atomic<int> irqNumber;


public:

    Interrupt();


    void Request(int irq);


    bool Check();


    int GetIRQ();


    void Clear();

};
