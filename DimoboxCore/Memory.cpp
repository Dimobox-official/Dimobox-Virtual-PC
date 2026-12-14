#include "Memory.h"


Memory::Memory()
{
    Clear();
}


void Memory::Clear()
{
    for (int i = 0; i < 1024; i++)
    {
        data[i] = 0;
    }
}


unsigned char Memory::Read(int address)
{
    return data[address];
}


void Memory::Write(int address, unsigned char value)
{
    data[address] = value;
}