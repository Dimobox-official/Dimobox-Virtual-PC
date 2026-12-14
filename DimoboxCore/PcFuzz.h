#pragma once


// сверка инструкций процессора PC-режима (интерпретатор и JIT) с процессором компьютера: --test-fuzz
int RunCpuFuzz();

// то же для 64-битного режима (REX, R8..R15, команды x86-64): --test-fuzz64
int RunCpuFuzz64();
