; counter.asm: цикл на EBX, вывод "Counter: 12345"
PRINT_STRING "Counter: "
MOV EBX, '1'
loop:
PRINT_REG EBX
INC EBX
CMP EBX, '6'
JNZ loop
PRINT_CHAR '\n'
HALT
