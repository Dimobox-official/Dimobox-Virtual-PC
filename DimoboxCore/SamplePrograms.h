#pragma once

#include <string>


// Байты образца hello.exe (DEXE):
//   PRINT_STRING "Hello from DimoboxOS!"
//   SYSCALL SYS_EXIT
std::string HelloProgramBytes();


// Байты образца counter.exe (DEXE): цикл на регистре EBX.
//   PRINT_STRING "Counter: "
//   MOV EBX, '1'
// loop:
//   PRINT_REG EBX
//   INC EBX
//   CMP EBX, '6'
//   JNZ loop
//   PRINT_CHAR '\n'
//   SYSCALL SYS_EXIT
// Вывод: "Counter: 12345"
std::string CounterProgramBytes();


// Байты образца functions.exe (DEXE). Вычисляет square(3) = 9 через
// вложенные вызовы CALL/RET, печатает "Result: 9".
//   main:    PRINT_STRING "Result: "; EBX = 3; CALL square;
//            STORE EAX -> 0x300; LOAD EDX <- 0x300; EDX += '0'; PRINT_REG EDX
//   square:  PUSH EBX; ECX = EBX; CALL mul; POP EBX; RET
//   mul:     EAX = 0; while (ECX != 0) { EAX += EBX; ECX--; } RET
std::string FunctionsProgramBytes();


// Байты образца math.exe (DEXE). Считает 1 + 2 + ... + 10 функцией, сохраняет
// результат в RAM, загружает обратно и печатает десятичными цифрами.
// Вывод: "Sum 1..10 = 55". Код выхода (SYS_EXIT) = 55.
//   main:     PRINT_STRING "Sum 1..10 = "; EBX = 10; CALL sumTo;
//             STORE EAX -> 0x300; LOAD EDX <- 0x300; CALL printDec;
//             PRINT_REG EBX (EBX = 10: перевод строки); SYSCALL SYS_EXIT
//   sumTo:    EBX = n -> EAX = n + ... + 1; PUSH EBX / POP EBX (сохраняет аргумент)
//   printDec: EDX = число 0..99; считает десятки (EBX) и единицы (ECX),
//             печатает каждую цифру через CALL digit
//   digit:    EBX = цифра 0..9; PUSH EBX; PRINT_REG (EBX + '0'); POP EBX; RET
std::string MathProgramBytes();


// Записывает образцы программ в DimoboxOS.dmb (запуск: --install-samples).
// hello, counter, math собираются ассемблером из hello.asm, counter.asm, math.asm
// в текущей папке; functions.exe — из байтов выше.
// Возвращает код выхода процесса.
int InstallSamplePrograms();

class FileSystem;

// ставит functions.exe, ram.exe и tone.exe на смонтированный диск, если их ещё нет
void InstallBuiltinSamples(FileSystem& fs);


// Примеры версии 2 (IA-32), см. конец SamplePrograms.cpp.
// ram.exe — проверка верхнего слова RAM 512 МБ, "RAM OK" / "RAM ERR".
std::string RamTestProgramBytes();

// tone.exe — мелодия через порты звука 80h/81h, паузы по порту 82h (часы).
std::string ToneProgramBytes();
