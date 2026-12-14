#pragma once


// Самопроверка DimoFS на диске в памяти (DimoboxOS.dmb не трогается).
// Возвращает число проваленных проверок (0 = всё ок).
// Запуск: DimoboxCore.exe --test-fs
int RunFileSystemTests();
