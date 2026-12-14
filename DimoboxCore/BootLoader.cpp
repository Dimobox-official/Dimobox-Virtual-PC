#include "BootLoader.h"

#include "Bus.h"

#include <iostream>



BootLoader::BootLoader()
{

}





bool BootLoader::LoadOS(Bus& bus)
{

    std::cout
        << "Boot Loader starting...\n";



    if (bus.disk.Size() < 6)
    {

        std::cout
            << "Disk too small!\n";

        return false;

    }





    // Проверяем DIMO


    if (bus.disk.Read(0) != 'D' ||
        bus.disk.Read(1) != 'I' ||
        bus.disk.Read(2) != 'M' ||
        bus.disk.Read(3) != 'O')
    {

        std::cout
            << "Not Dimobox OS!\n";

        return false;

    }





    unsigned char version =
        bus.disk.Read(4);



    unsigned char size =
        bus.disk.Read(5);





    std::cout
        << "DimoboxOS detected!\n";


    std::cout
        << "Version: "
        << (int)version
        << "\n";



    std::cout
        << "Program size: "
        << (int)size
        << " bytes\n";







    // Загружаем только программу,
    // пропускаем заголовок


    for (int i = 0;
        i < size;
        i++)
    {

        unsigned char code =
            bus.disk.Read(
                6 + i
            );


        bus.Write(
            i,
            code
        );

    }





    std::cout
        << "OS loaded into RAM.\n";
    std::cout
        << "RAM[0] = "
        << (int)bus.memory.Read(0)
        << "\n";



    return true;

}