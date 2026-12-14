#pragma once

#include <atomic>

class Bus;
class Shell;


// Коды операций.
//
// Старые коды (0x10..0x30, 0xF0, 0xFF) сохранены без изменений.
// Программы DEXE используют также коды 0x40..0x65.
//
// Формат инструкции: байт опкода, затем операнды слева направо.
//   reg       1 байт: RegEax=0, RegEbx=1, RegEcx=2, RegEdx=3
//   imm8      1 байт, знаковый (-128..127)
//   addr16    2 байта, little-endian
//             - LOAD/STORE: абсолютный адрес RAM (область MemoryMap::UserStart..UserEnd)
//             - JMP/JZ/JNZ/CALL: смещение от MemoryMap::ProgramStart
enum Opcode : unsigned char
{
    // ---- совместимость (ОС и старые программы) ----
    OpWait = 0x10,          // WAIT                         1 байт
    OpPrintChar = 0x20,     // PRINT_CHAR imm8              2 байта; пишет в EAX
    OpPrintString = 0x30,   // PRINT_STRING n b1..bn        2+n байт; пишет в EAX
    OpSyscall = 0xF0,       // SYSCALL номер                2 байта
    OpHalt = 0xFF,          // HALT (только ОС)             1 байт

    // ---- регистры и управление (программы DEXE) ----
    OpMovRegImm = 0x40,     // MOV reg, imm8                3 байта
    OpAddRegImm = 0x41,     // ADD reg, imm8                3 байта; ZF = (результат == 0)
    OpSubRegImm = 0x42,     // SUB reg, imm8                3 байта; ZF = (результат == 0)
    OpCmpRegImm = 0x43,     // CMP reg, imm8                3 байта; только ZF = (reg == imm)
    OpIncReg = 0x44,        // INC reg                      2 байта; ZF = (результат == 0)
    OpDecReg = 0x45,        // DEC reg                      2 байта; ZF = (результат == 0)
    OpMovRegReg = 0x46,     // MOV reg, reg                 3 байта
    OpAddRegReg = 0x47,     // ADD reg, reg                 3 байта; ZF = (результат == 0)
    OpSubRegReg = 0x48,     // SUB reg, reg                 3 байта; ZF = (результат == 0)
    OpCmpRegReg = 0x49,     // CMP reg, reg                 3 байта; только ZF
    OpJmp = 0x50,           // JMP addr16                   3 байта
    OpJz = 0x51,            // JZ addr16                    3 байта; прыжок если ZF = 1
    OpJnz = 0x52,           // JNZ addr16                   3 байта; прыжок если ZF = 0
    OpPrintReg = 0x54,      // PRINT_REG reg                2 байта; пишет младший байт reg, EAX не трогает

    // ---- память и стек (программы DEXE) ----
    OpLoadRegAddr = 0x60,   // LOAD reg, addr16             4 байта; reg = 32-бит. значение из RAM
    OpStoreRegAddr = 0x61,  // STORE reg, addr16            4 байта; 32-бит. значение reg в RAM
    OpPushReg = 0x62,       // PUSH reg                     2 байта; SP -= 4, запись reg
    OpPopReg = 0x63,        // POP reg                      2 байта; чтение, SP += 4
    OpCall = 0x64,          // CALL addr16                  3 байта; push(адрес следующей), PC = addr
    OpRet = 0x65            // RET                          1 байт;  PC = pop()
};


// Регистры программ. PC и SP — отдельно, инструкциями не адресуются.
enum Register : unsigned char
{
    RegEax = 0,
    RegEbx = 1,
    RegEcx = 2,
    RegEdx = 3
};


// Системные вызовы программ. Аргументы передаются в самих инструкциях.
enum Syscall : unsigned char
{
    SysExit = 0x00          // завершить программу; код результата = EAX
};


// Набор команд, которым исполняется программа: по версии DEXE
// (1 — Dimobox, 2 — IA-32 подмножество, см. CpuX86.cpp)
enum class ProgramMode
{
    Dimobox,
    X86
};


// Итог одного шага или всей программы
enum class ExecResult
{
    Running,            // программа продолжается (только для шага)
    Exited,             // SysExit
    IllegalOpcode,      // неизвестный опкод
    IllegalRegister,    // номер регистра вне 0..3
    BadSyscall,         // неизвестный системный вызов
    OutOfRange,         // PC или операнд вышел за пределы области программы
    StepLimit,          // слишком много шагов (вероятно, бесконечный цикл)
    Aborted,            // ОС остановила CPU (закрыто окно)
    MemoryFault,        // LOAD/STORE вне области программы и стека
    StackOverflow,      // PUSH или CALL при полном стеке
    StackUnderflow,     // POP или RET при пустом стеке
    InvalidCall,        // CALL на адрес вне области программы
    InvalidReturn,      // RET на адрес вне области программы (повреждён стек)
    DivideError         // DIV/IDIV на ноль или результат не помещается в 32 бита
};


class CPU
{

public:

    // предел шагов одной программы; защита от бесконечных циклов
    static const int MaxProgramSteps = 2000000;


    // ---- регистры ----
    // EAX — основной регистр результата; EBX, ECX, EDX — аргументы и временные значения.
    // Вызываемая функция может менять любой из них; сохранять — через PUSH/POP.

    int EAX;

    int EBX;

    int ECX;

    int EDX;

    // флаг нуля: устанавливают арифметика, CMP, INC/DEC; читают JZ/JNZ
    bool ZeroFlag;

    // регистры IA-32, которых нет в наборе Dimobox (версия DEXE 2)
    int EBP;

    int ESI;

    int EDI;

    // флаги IA-32 (версия DEXE 2): перенос, знак, переполнение, чётность, вспомогательный перенос
    bool CarryFlag;

    bool SignFlag;

    bool OverflowFlag;

    bool ParityFlag;

    bool AuxFlag;

    // направление строковых операций: false — вперёд (CLD), true — назад (STD)
    bool DirectionFlag;

    // счётчик тактов для RDTSC: растёт на каждую инструкцию IA-32
    unsigned long long TimeStampCounter;


    CPU();


    void Execute(
        Bus& bus
    );


    // просит Execute() завершиться (вызывается из главного потока)
    void Stop();


    // Выполняет программу, начиная с абсолютного адреса entry, в текущем потоке
    // (без нового CPU-потока). Регистры и SP сбрасываются перед запуском.
    // PC восстанавливается после выхода, поэтому прерванная ОС продолжает работу.
    // mode выбирает декодер: Dimobox (версия 1) или IA-32 (версия 2).
    ExecResult RunProgram(
        Bus& bus,
        unsigned int entry,
        int& exitCode,
        ProgramMode mode = ProgramMode::Dimobox
    );


    // EAX..EDX, EBP, ESI, EDI = 0, флаги = 0, SP = начало пустого стека
    void ResetRegisters();


    unsigned int GetPC() const;

    unsigned int GetSP() const;


private:

    unsigned int PC;

    // указатель стека: растёт вниз; SP == MemoryMap::StackEnd — стек пуст
    unsigned int SP;

    std::atomic<bool> running;


    bool FetchProgramByte(
        Bus& bus,
        unsigned char& out
    );

    bool FetchProgramWord(
        Bus& bus,
        unsigned int& out
    );

    void PrintFromProgram(
        Bus& bus,
        unsigned char c
    );

    int* RegisterPointer(
        unsigned char index
    );

    bool ReadWord(
        Bus& bus,
        unsigned int address,
        unsigned int& out
    );

    void WriteWord(
        Bus& bus,
        unsigned int address,
        unsigned int value
    );

    ExecResult PushValue(
        Bus& bus,
        unsigned int value
    );

    ExecResult PopValue(
        Bus& bus,
        unsigned int& out
    );

    ExecResult StepProgram(
        Bus& bus,
        int& exitCode
    );

    ExecResult ExecRegImm(
        Bus& bus,
        unsigned char opcode
    );

    ExecResult ExecRegReg(
        Bus& bus,
        unsigned char opcode
    );

    ExecResult ExecOneReg(
        Bus& bus,
        unsigned char opcode
    );

    ExecResult ExecJump(
        Bus& bus,
        unsigned char opcode
    );

    ExecResult ExecMemory(
        Bus& bus,
        unsigned char opcode
    );

    ExecResult ExecStackReg(
        Bus& bus,
        unsigned char opcode
    );

    ExecResult ExecCall(
        Bus& bus
    );

    ExecResult ExecRet(
        Bus& bus
    );


    // ---- IA-32 (версия DEXE 2): реализация в CpuX86.cpp ----

    // операнд ModRM: регистр (isRegister) или адрес в RAM
    struct X86Operand
    {
        bool isRegister = false;

        unsigned char reg = 0;

        unsigned int address = 0;
    };

    ExecResult StepX86(
        Bus& bus,
        int& exitCode
    );

    ExecResult ReadModRM(
        Bus& bus,
        X86Operand& operand,
        unsigned char& regField
    );

    ExecResult ReadOperand(
        Bus& bus,
        const X86Operand& operand,
        unsigned int& out
    );

    ExecResult WriteOperand(
        Bus& bus,
        const X86Operand& operand,
        unsigned int value
    );

    ExecResult ExecAluModRM(
        Bus& bus,
        unsigned char digit,
        bool destIsRm
    );

    ExecResult ExecAluGroup(
        Bus& bus,
        unsigned char opcode
    );

    ExecResult ExecImmGroup(
        Bus& bus,
        unsigned char opcode
    );

    ExecResult ExecIncDec(
        unsigned char index,
        bool increment
    );

    ExecResult ExecJcc(
        Bus& bus,
        unsigned char condition,
        bool nearForm
    );

    ExecResult ExecInt(
        Bus& bus,
        unsigned char vector,
        int& exitCode
    );

    ExecResult TakeRelative(
        int displacement
    );

    ExecResult PushX86(
        Bus& bus,
        unsigned int value
    );

    ExecResult PopX86(
        Bus& bus,
        unsigned int& out
    );

    bool FetchX86Byte(
        Bus& bus,
        unsigned char& out
    );

    bool FetchX86Dword(
        Bus& bus,
        unsigned int& out
    );

    unsigned int ReadX86Register(
        unsigned char index
    );

    void WriteX86Register(
        unsigned char index,
        unsigned int value
    );

    // арифметика и логика; выставляет ZF, SF, CF, OF; digit — номер группы ALU IA-32
    unsigned int ComputeX86(
        unsigned char digit,
        unsigned int a,
        unsigned int b
    );

    bool ConditionX86(
        unsigned char condition
    );


    // ---- расширенный набор IA-32 (CpuX86Ops.cpp) ----

    unsigned int ReadX86Byte(
        unsigned char index
    );

    ExecResult ReadOperandSized(
        Bus& bus,
        const X86Operand& operand,
        unsigned char size,
        unsigned int& out
    );

    unsigned int ShiftX86(
        unsigned char digit,
        unsigned int value,
        unsigned int count
    );

    ExecResult ExecShiftGroup(
        Bus& bus,
        unsigned char opcode
    );

    ExecResult ExecGroupF7(
        Bus& bus
    );

    ExecResult ExecGroupFF(
        Bus& bus
    );

    ExecResult ExecImul(
        Bus& bus,
        unsigned char opcode
    );

    ExecResult ExecMovExt(
        Bus& bus,
        unsigned char opcode
    );

    ExecResult ExecCmov(
        Bus& bus,
        unsigned char condition
    );

    ExecResult ExecLeave(
        Bus& bus
    );

    ExecResult ExecPortIo(
        Bus& bus,
        unsigned char opcode
    );

    ExecResult ExecSetcc(
        Bus& bus,
        unsigned char condition
    );

    ExecResult ExecXchg(
        Bus& bus,
        unsigned char opcode
    );

    ExecResult ExecLoop(
        Bus& bus,
        unsigned char opcode
    );

    ExecResult ExecMovByte(
        Bus& bus,
        unsigned char opcode
    );

    ExecResult ExecPushPopFlags(
        Bus& bus,
        unsigned char opcode
    );

    unsigned int PackFlags() const;

    void UnpackFlags(
        unsigned int word
    );

    void WriteX86Byte(
        unsigned char index,
        unsigned int value
    );

    ExecResult WriteOperandSized(
        Bus& bus,
        const X86Operand& operand,
        unsigned char size,
        unsigned int value
    );

    // ZF, SF и PF по результату; AF не трогает
    void SetResultFlags(
        unsigned int result
    );


    // ---- расширение IA-32 (CpuX86Ext.cpp) ----

    // 8-битная ALU: digit — группа ALU, результат 8 бит, флаги по биту 7
    unsigned int ComputeX86Byte(
        unsigned char digit,
        unsigned int a,
        unsigned int b
    );

    // 00..3F (формы байтов 0, 2, 4), 80 /digit ib, 84 TEST r/m8, A8 TEST AL, imm8
    ExecResult ExecAluByte(
        Bus& bus,
        unsigned char opcode
    );

    // MOVS, STOS, LODS, CMPS, SCAS (A4..AF) с префиксом REP/REPE/REPNE
    ExecResult ExecStringOp(
        Bus& bus,
        unsigned char opcode,
        unsigned char rep
    );

    // BT, BTS, BTR, BTC (0F A3/AB/B3/BB, 0F BA), BSF, BSR, BSWAP, CMPXCHG, XADD
    ExecResult ExecBitOp(
        Bus& bus,
        unsigned char opcode
    );

    // одна операция бит: kind 0 — BT, 1 — BTS, 2 — BTR, 3 — BTC
    // bitString: для памяти смещение бита может выходить за слово (как в IA-32)
    ExecResult BitTest(
        Bus& bus,
        const X86Operand& target,
        unsigned int bitOffset,
        unsigned char kind,
        bool bitString
    );

    // CPUID (0F A2) и RDTSC (0F 31)
    ExecResult ExecSystemOp(
        Bus& bus,
        unsigned char opcode
    );


    // ---- ещё часть IA-32 (CpuX86Misc.cpp) ----

    ExecResult ExecGroupF6(
        Bus& bus
    );

    ExecResult ExecGroupFE(
        Bus& bus
    );

    ExecResult ExecShiftByteGroup(
        Bus& bus,
        unsigned char opcode
    );

    ExecResult ExecMoffs(
        Bus& bus,
        unsigned char opcode
    );

    ExecResult ExecPushAllPopAll(
        Bus& bus,
        unsigned char opcode
    );

    ExecResult ExecLahfSahf(
        Bus& bus,
        unsigned char opcode
    );

    ExecResult ExecXlat(
        Bus& bus
    );

    ExecResult ExecDoubleShift(
        Bus& bus,
        unsigned char opcode
    );

};
