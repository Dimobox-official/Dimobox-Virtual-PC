#pragma once


// Самопроверка DEXE, ProgramLoader и запуска программ из Shell.
// Диск в памяти, DimoboxOS.dmb не трогается.
// Возвращает число проваленных проверок (0 = всё ок).
// Запуск: DimoboxCore.exe --test-exe
int RunExecutableTests();
