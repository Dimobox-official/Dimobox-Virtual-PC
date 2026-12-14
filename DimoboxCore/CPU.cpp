#include "CPU.h"
#include "Bus.h"
#include "MemoryMap.h"

#include <iostream>
#include <thread>
#include <chrono>



CPU::CPU()
{
    PC = 0;
    SP = MemoryMap::StackEnd;
    EAX = 0;
    EBX = 0;
    ECX = 0;
    EDX = 0;
    EBP = 0;
    ESI = 0;
    EDI = 0;
    ZeroFlag = false;
    CarryFlag = false;
    SignFlag = false;
    OverflowFlag = false;
    ParityFlag = false;
    AuxFlag = false;
    DirectionFlag = false;
    TimeStampCounter = 0;
    running = true;
}



void CPU::Stop()
{
    running = false;
}



void CPU::Execute(Bus& bus)
{
    std::cout
        << "CPU STARTED\n";

    int cycles = 0;



    while (running)
    {

        std::cout
            << "CPU PC = "
            << PC
            << "\n";

        unsigned char opcode =
            bus.Read(PC);


        PC++;

        cycles++;


        switch (opcode)
        {


            // WAIT
        case 0x10:
        {

            std::cout
                << "CPU waiting...\n";

            break;

        }



        // PRINT CHAR
        case 0x20:
        {

            unsigned char symbol =
                bus.Read(PC);


            PC++;


            bus.vga.Write(
                0,
                symbol
            );


            EAX = symbol;


            break;

        }




        // PRINT STRING
        case 0x30:
        {

            unsigned char length =
                bus.Read(PC);

            PC++;


            for (int i = 0; i < length; i++)
            {

                unsigned char symbol =
                    bus.Read(PC);

                PC++;


                bus.vga.Write(
                    0,
                    symbol
                );


                EAX = symbol;

            }


            break;
        }





        // HALT
           // HALT / WAIT FOR IRQ
        case 0xFF:
        {
            std::cout
                << "CPU halted, waiting IRQ...\n";

            while (running)
            {
                if (bus.interrupt.Check())
                {

                    std::cout
                        << "CPU SAW INTERRUPT\n";


                    int irq = bus.interrupt.GetIRQ();

                    // снимаем запрос ДО чтения буфера: клавиша, нажатая
                    // во время обработки, выставит новый IRQ и не потеряется
                    bus.interrupt.Clear();

                    if (irq == 1)
                    {
                        KeyEvent key = bus.keyboard.Read();

                        while (key.code != KeyCode::None)
                        {

                            std::cout
                                << "CPU KEY IRQ: "
                                << (int)key.code
                                << "\n";


                            bus.shell.HandleKey(
                                bus,
                                key
                            );


                            EAX = (unsigned char)key.ch;

                            key = bus.keyboard.Read();
                        }
                    }
                }

                std::this_thread::sleep_for(
                    std::chrono::milliseconds(10)
                );
            }

            break;
        }



        default:
        {

            std::cout
                << "Unknown opcode: "
                << (int)opcode
                << "\n";


            running = false;

            break;

        }


        }


    }



    std::cout
        << "CPU cycles: "
        << cycles
        << "\n";
}