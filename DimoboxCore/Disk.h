#pragma once

#include <vector>
#include <string>


class Disk
{
private:

    std::vector<unsigned char> data;

    // файл образа; пусто — диск только в памяти (тесты)
    std::string path;


public:

    Disk();


    bool Load(
        const char* filename
    );


    // записывает образ обратно (через временный файл + rename,
    // чтобы сбой посреди записи не испортил DimoboxOS.dmb)
    bool Save();


    unsigned char Read(
        int address
    );


    bool Write(
        int address,
        unsigned char value
    );


    // меняет размер образа, новые байты = 0
    void Resize(
        int size
    );


    // пустой диск в памяти (без файла)
    void InitMemory(
        const std::vector<unsigned char>& image
    );


    int Size();


    const unsigned char* Data() const;
};
