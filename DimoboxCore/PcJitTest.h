#pragma once

// JIT против интерпретатора на случайном 32-битном коде (плоский режим); число расхождений.
// verbose — печатать первые расхождения и замер скорости цикла
int PcJitRandomTest(int iterations, bool verbose);
int PcJitStartupTest();
bool PcJitPageTableTest();

// DIMOBOX_JITSTAT=1: самые частые инструкции, отданные блоками интерпретатору
void PcJitPrintStepStats();

// статистика: опкод, выполненный 64-битным интерпретатором (0x100 | второй байт для 0F)
void PcJitStatOp64(int code, bool fromFail = false);

// то же для 64-битного режима
int PcJit64RandomTest(int iterations, bool verbose);

// то же в режиме совместимости long mode (32-битный код WOW64: CS 32 бита при EFER.LMA)
int PcJitCompatRandomTest(int iterations, bool verbose);

// то же для 16-битного защищённого режима с сегментами (загрузчик Windows)
int PcJit16RandomTest(int iterations, bool verbose);
