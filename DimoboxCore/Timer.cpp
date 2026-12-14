#include "Timer.h"
#include "Interrupt.h"



Timer::Timer()
{
    ticks = 0;

    interval = 5;

    interrupt = nullptr;
}



void Timer::ConnectInterrupt(Interrupt* irq)
{
    interrupt = irq;
}



void Timer::Tick()
{
    ticks++;


    if (interval != 0 &&
        ticks % interval == 0)
    {

        if (interrupt != nullptr)
        {
            // IRQ 0 = Timer

            interrupt->Request(0);
        }

    }
}



unsigned long long Timer::GetTicks()
{
    return ticks;
}



void Timer::SetInterval(unsigned int value)
{
    interval = value;
}