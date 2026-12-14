#include "Interrupt.h"
#include <iostream>


Interrupt::Interrupt()
{
    irqNumber = -1;
}


void Interrupt::Request(int irq)
{
    std::cout
        << "INTERRUPT REQUEST: "
        << irq
        << "\n";

    irqNumber = irq;
}


bool Interrupt::Check()
{
    return irqNumber != -1;
}


int Interrupt::GetIRQ()
{
    return irqNumber;
}


void Interrupt::Clear()
{
    irqNumber = -1;
}