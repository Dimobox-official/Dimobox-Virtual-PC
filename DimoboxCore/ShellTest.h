#pragma once


// Самопроверка строки ввода Shell: клавиши подаются напрямую в HandleKey,
// экран проверяется через VGA. Окно SDL не нужно.
// Возвращает число проваленных проверок (0 = всё ок).
// Запуск: DimoboxCore.exe --test-shell
int RunShellTests();
