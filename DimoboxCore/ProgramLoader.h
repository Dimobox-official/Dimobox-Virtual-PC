#pragma once

#include <string>


class Bus;


enum class ProgramResult
{
    Finished,
    NotFound,
    InvalidFormat,
    UnsupportedVersion,
    TooLarge,
    InvalidEntry,
    IllegalOpcode,
    IllegalRegister,
    BadSyscall,
    OutOfRange,
    StepLimit,
    Aborted,
    MemoryFault,
    StackOverflow,
    StackUnderflow,
    InvalidCall,
    InvalidReturn,
    DivideError
};


// Загрузчик программ: DimoFS -> проверка DEXE -> RAM -> CPU.
// Не знает о Shell: возвращает результат, а вывод сообщений делает вызывающий.
class ProgramLoader
{

public:

    static ProgramResult Run(
        Bus& bus,
        const std::string& fileName
    );

    // то же для готового образа DEXE в памяти (не ограничен размером файла DimoFS)
    static ProgramResult RunBytes(
        Bus& bus,
        const std::string& bytes
    );

    static const char* Describe(
        ProgramResult result
    );

};
