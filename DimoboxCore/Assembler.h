#pragma once

#include <string>
#include <vector>


// Ошибка ассемблера: номер строки исходника (0 — ошибка всей программы)
struct AsmError
{
    int line;

    std::string message;
};


// Итог сборки: при ok = true exe содержит готовый DEXE (см. Executable.h),
// иначе exe пуст, а errors описывает все найденные ошибки.
struct AssembleResult
{
    bool ok = false;

    std::string exe;

    std::vector<AsmError> errors;
};


// Ассемблер DimoboxOS: текст -> DEXE -> ProgramLoader -> CPU.
//
// Инструкции и формат операндов повторяют декодер CpuProgram.cpp; opcode
// берутся из CPU.h. Ассемблер не выполняет программу и не знает о Shell.
//
// Двухпроходный: проход 1 находит метки и вычисляет смещения, проход 2
// кодирует инструкции и подставляет адреса меток.
class Assembler
{

public:

    static AssembleResult Assemble(
        const std::string& source
    );

    // "Line 4: Unknown instruction 'FOO'" или только сообщение, если строки нет
    static std::string Describe(
        const AsmError& error
    );

};
