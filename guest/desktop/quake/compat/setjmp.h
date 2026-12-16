#ifndef DIMO_QUAKE_SETJMP_H
#define DIMO_QUAKE_SETJMP_H

// В первой версии порта Host_Error/Host_EndGame завершают модуль ловушкой.
// Возобновлять C-стек через расширения исключений WASM пока не требуется:
// обычный игровой цикл не использует этот аварийный путь.
typedef int jmp_buf[1];
#define setjmp(environment) (0)
#define longjmp(environment, value) __builtin_trap()

#endif
