#pragma once

#include <memory>
#include <vector>


// Расширенная RAM 512 МБ (MemoryMap::ExtRamStart..ExtRamEnd).
//
// Память разреженная: страница 4 КБ выделяется при первой записи, невыделенные
// страницы читаются как нули. Так адресное пространство 512 МБ не занимает
// 512 МБ памяти хоста, пока программа не использует его целиком.
class ExtendedMemory
{

public:

    static const unsigned int PageSize = 4096;

    static const unsigned int PageCount = 512u * 1024u * 1024u / PageSize;


    ExtendedMemory();


    // offset — смещение от начала расширенной RAM (0..512 МБ - 1)
    unsigned char Read(
        unsigned int offset
    ) const;


    void Write(
        unsigned int offset,
        unsigned char value
    );


    // сколько страниц реально выделено (для диагностики)
    unsigned int AllocatedPages() const;


private:

    std::vector<std::unique_ptr<unsigned char[]>> pages;

};
