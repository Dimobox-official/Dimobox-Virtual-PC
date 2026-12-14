#pragma once


class Interrupt;


class Timer
{
private:

    unsigned long long ticks;

    unsigned int interval;

    Interrupt* interrupt;


public:

    Timer();


    void ConnectInterrupt(Interrupt* irq);


    void Tick();


    unsigned long long GetTicks();


    void SetInterval(unsigned int value);
};