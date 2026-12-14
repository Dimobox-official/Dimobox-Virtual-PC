#pragma once

class Memory
{
private:
    unsigned char data[1024];

public:

    Memory();

    void Clear();

    unsigned char Read(int address);

    void Write(int address, unsigned char value);
};