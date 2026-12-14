#include "Disk.h"

#include <fstream>
#include <cstdio>
#include <filesystem>
#include <system_error>


Disk::Disk()
{
}


bool Disk::Load(const char* filename)
{
    std::ifstream file(
        filename,
        std::ios::binary
    );


    if (!file)
    {
        return false;
    }


    data.clear();


    char byte;


    while (file.get(byte))
    {
        data.push_back(
            static_cast<unsigned char>(byte)
        );
    }


    path = filename;


    return true;
}


bool Disk::Save()
{
    if (path.empty())
    {
        return true;    // диск только в памяти
    }


    std::string temp = path + ".tmp";


    {
        std::ofstream file(
            temp,
            std::ios::binary | std::ios::trunc
        );

        if (!file)
        {
            return false;
        }

        file.write(
            reinterpret_cast<const char*>(data.data()),
            static_cast<std::streamsize>(data.size())
        );

        file.flush();

        if (!file)
        {
            file.close();
            std::remove(temp.c_str());
            return false;
        }
    }


    // rename атомарно заменяет существующий файл
    std::error_code ec;

    std::filesystem::rename(temp, path, ec);

    if (ec)
    {
        std::remove(temp.c_str());

        return false;
    }


    return true;
}


unsigned char Disk::Read(int address)
{
    if (address >= 0 &&
        address < static_cast<int>(data.size()))
    {
        return data[address];
    }


    return 0;
}


bool Disk::Write(
    int address,
    unsigned char value
)
{
    if (address < 0 ||
        address >= static_cast<int>(data.size()))
    {
        return false;
    }


    data[address] = value;

    return true;
}


void Disk::Resize(int size)
{
    if (size < 0)
    {
        size = 0;
    }

    data.resize(static_cast<size_t>(size), 0);
}


void Disk::InitMemory(
    const std::vector<unsigned char>& image
)
{
    data = image;

    path.clear();
}


int Disk::Size()
{
    return static_cast<int>(data.size());
}


const unsigned char* Disk::Data() const
{
    return data.data();
}
