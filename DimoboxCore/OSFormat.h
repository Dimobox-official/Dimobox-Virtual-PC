#pragma once


#define DIMO_MAGIC_0 'D'
#define DIMO_MAGIC_1 'I'
#define DIMO_MAGIC_2 'M'
#define DIMO_MAGIC_3 'O'


struct DimoHeader
{
    unsigned char magic[4];

    unsigned char version;

    unsigned char programSize;
};