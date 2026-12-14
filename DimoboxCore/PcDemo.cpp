#include "PcDemo.h"
#include "X86Emitter.h"

#include <cstdio>
#include <cstring>
#include <filesystem>


namespace
{

    const uint32_t ProgramBase = 0x8000;

    const uint32_t ScreenBase = 0xB8000;

    uint32_t Screen(int row, int col)
    {
        return ScreenBase + (uint32_t)(row * 160 + col * 2);
    }


    // Программа демо-диска: реальный режим с 0000:8000, затем 32-битный защищённый режим
    std::vector<uint8_t> BuildProgram()
    {
        X86Emitter e(ProgramBase);

        // ---- реальный режим ----

        auto print = [&](const char* label, uint8_t attr)
        {
            e.Byte(0xBE); e.Abs16(label);               // mov si, label
            e.Bytes({ 0xB3, attr });                    // mov bl, attr
            e.Byte(0xE8); e.Rel16("print");             // call print
        };

        e.Bytes({ 0x31, 0xC0 });                        // xor ax, ax
        e.Bytes({ 0x8E, 0xD8 });                        // mov ds, ax
        e.Bytes({ 0x8E, 0xC0 });                        // mov es, ax
        e.Bytes({ 0xB8, 0x03, 0x00 });                  // mov ax, 0003h
        e.Bytes({ 0xCD, 0x10 });                        // int 10h

        print("sTitle", 0x1F);
        print("sSub", 0x07);

        e.Bytes({ 0x66, 0x31, 0xC0 });                  // xor eax, eax
        e.Bytes({ 0x0F, 0xA2 });                        // cpuid
        e.Bytes({ 0x66, 0x89, 0x1E }); e.Abs16("vendor");   // mov [vendor], ebx
        e.Bytes({ 0x66, 0x89, 0x16 }); e.Abs16("vendor4");  // mov [vendor+4], edx
        e.Bytes({ 0x66, 0x89, 0x0E }); e.Abs16("vendor8");  // mov [vendor+8], ecx

        print("sCpu", 0x0A);
        print("vendor", 0x0F);
        print("sCrLf", 0x07);

        print("sMem", 0x0A);
        e.Bytes({ 0xB4, 0x88, 0xCD, 0x15 });            // mov ah, 88h; int 15h
        e.Byte(0xE8); e.Rel16("printdec");              // call printdec
        print("sKb", 0x07);

        // FPU: pi * 10000 -> целое
        print("sFpu", 0x0A);
        e.Bytes({ 0xDB, 0xE3 });                        // fninit
        e.Bytes({ 0xD9, 0xEB });                        // fldpi
        e.Bytes({ 0xDE, 0x0E }); e.Abs16("k10000");     // fimul word [k10000]
        e.Bytes({ 0xDF, 0x1E }); e.Abs16("fpuOut");     // fistp word [fpuOut]
        e.Byte(0xA1); e.Abs16("fpuOut");                // mov ax, [fpuOut]
        e.Byte(0xE8); e.Rel16("printdec");
        print("sCrLf", 0x07);

        // VGA 640x480x16: полосы всех 16 цветов (режим записи 2)
        print("sVgaKey", 0x0E);
        e.Bytes({ 0xB4, 0x00, 0xCD, 0x16 });            // ждать клавишу
        e.Bytes({ 0xB8, 0x12, 0x00, 0xCD, 0x10 });      // mov ax, 12h; int 10h
        e.Bytes({ 0xBA, 0xCE, 0x03, 0xB8, 0x05, 0x02, 0xEF });   // GC[5] = 2
        e.Bytes({ 0xB8, 0x00, 0xA0, 0x8E, 0xC0 });      // es = A000h
        e.Bytes({ 0x31, 0xFF });                        // xor di, di
        e.Bytes({ 0xBB, 0xE0, 0x01 });                  // mov bx, 480
        e.Label("vga_row");
        e.Bytes({ 0x31, 0xC9 });                        // xor cx, cx
        e.Label("vga_col");
        e.Bytes({ 0x89, 0xC8 });                        // mov ax, cx
        e.Bytes({ 0xB2, 0x05, 0xF6, 0xF2 });            // mov dl, 5; div dl
        e.Bytes({ 0x26, 0x88, 0x05 });                  // mov es:[di], al
        e.Byte(0x47);                                   // inc di
        e.Byte(0x41);                                   // inc cx
        e.Bytes({ 0x83, 0xF9, 0x50 });                  // cmp cx, 80
        e.Byte(0x72); e.Rel8("vga_col");
        e.Byte(0x4B);                                   // dec bx
        e.Byte(0x75); e.Rel8("vga_row");
        e.Bytes({ 0xBA, 0xCE, 0x03, 0xB8, 0x05, 0x00, 0xEF });   // GC[5] = 0
        print("sVga", 0x0F);
        e.Bytes({ 0xB4, 0x00, 0xCD, 0x16 });            // ждать клавишу
        e.Bytes({ 0xB8, 0x03, 0x00, 0xCD, 0x10 });      // назад в текст
        print("sTitle", 0x1F);
        print("sBack", 0x07);

        // VESA 1024x768, 256 цветов: горизонтальный градиент, окно 64 КБ по банкам
        print("sVesaKey", 0x0E);
        e.Bytes({ 0xB4, 0x00, 0xCD, 0x16 });            // ждать клавишу
        e.Bytes({ 0xB8, 0x02, 0x4F, 0xBB, 0x05, 0x01, 0xCD, 0x10 });   // VBE: режим 105h
        e.Bytes({ 0x31, 0xD2 });                        // xor dx, dx (банк)
        e.Label("vesa_bank");
        e.Byte(0x52);                                   // push dx
        e.Bytes({ 0xB8, 0x05, 0x4F, 0x31, 0xDB, 0xCD, 0x10 });   // 4F05h: банк DX
        e.Byte(0x5A);                                   // pop dx
        e.Bytes({ 0xB8, 0x00, 0xA0, 0x8E, 0xC0, 0x31, 0xFF });   // es = A000h, di = 0
        e.Label("vesa_pixel");
        e.Bytes({ 0x89, 0xF8, 0xD1, 0xE8, 0xD1, 0xE8 }); // mov ax, di; shr ax, 2
        e.Byte(0xAA);                                   // stosb
        e.Bytes({ 0x85, 0xFF });                        // test di, di
        e.Byte(0x75); e.Rel8("vesa_pixel");
        e.Byte(0x42);                                   // inc dx
        e.Bytes({ 0x83, 0xFA, 0x0C });                  // cmp dx, 12
        e.Byte(0x72); e.Rel8("vesa_bank");
        e.Bytes({ 0xB4, 0x00, 0xCD, 0x16 });            // ждать клавишу
        e.Bytes({ 0xB8, 0x03, 0x00, 0xCD, 0x10 });      // назад в текст
        print("sTitle", 0x1F);
        print("sVesaBack", 0x07);

        print("sKey", 0x0E);
        e.Bytes({ 0xB4, 0x00, 0xCD, 0x16 });            // mov ah, 0; int 16h
        e.Byte(0x50);                                   // push ax
        print("sGot", 0x07);
        e.Byte(0x58);                                   // pop ax
        e.Bytes({ 0xB4, 0x09, 0xB7, 0x00, 0xB3, 0x0F, 0xB9, 0x01, 0x00, 0xCD, 0x10 });  // символ с атрибутом
        print("sPm", 0x0E);

        // пауза 0.1 с (INT 15h AH=86h)
        e.Bytes({ 0xB4, 0x86, 0xB9, 0x01, 0x00, 0xBA, 0xA0, 0x86, 0xCD, 0x15 });

        e.Byte(0xFA);                                   // cli
        e.Bytes({ 0x0F, 0x01, 0x16 }); e.Abs16("gdtr"); // lgdt [gdtr]
        e.Bytes({ 0x0F, 0x20, 0xC0 });                  // mov eax, cr0
        e.Bytes({ 0x0C, 0x01 });                        // or al, 1
        e.Bytes({ 0x0F, 0x22, 0xC0 });                  // mov cr0, eax
        e.Byte(0xEA); e.Abs16("pm32"); e.Word(0x0008);  // jmp 08h:pm32

        // print: SI — строка, BL — атрибут
        e.Label("print");
        e.Bytes({ 0xB7, 0x00 });                        // mov bh, 0
        e.Label("print_loop");
        e.Byte(0xAC);                                   // lodsb
        e.Bytes({ 0x84, 0xC0 });                        // test al, al
        e.Byte(0x74); e.Rel8("print_done");             // jz
        e.Bytes({ 0x3C, 0x20 });                        // cmp al, 20h
        e.Byte(0x72); e.Rel8("print_tty");              // jb
        e.Bytes({ 0xB4, 0x09, 0xB9, 0x01, 0x00, 0xCD, 0x10 });  // mov ah, 9; mov cx, 1; int 10h
        e.Label("print_tty");
        e.Bytes({ 0xB4, 0x0E, 0xCD, 0x10 });            // mov ah, 0Eh; int 10h
        e.Byte(0xEB); e.Rel8("print_loop");
        e.Label("print_done");
        e.Byte(0xC3);

        // printdec: AX — число
        e.Label("printdec");
        e.Bytes({ 0xBB, 0x0A, 0x00 });                  // mov bx, 10
        e.Bytes({ 0x31, 0xC9 });                        // xor cx, cx
        e.Label("pd_div");
        e.Bytes({ 0x31, 0xD2 });                        // xor dx, dx
        e.Bytes({ 0xF7, 0xF3 });                        // div bx
        e.Byte(0x52);                                   // push dx
        e.Byte(0x41);                                   // inc cx
        e.Bytes({ 0x85, 0xC0 });                        // test ax, ax
        e.Byte(0x75); e.Rel8("pd_div");
        e.Label("pd_out");
        e.Byte(0x58);                                   // pop ax
        e.Bytes({ 0x04, 0x30 });                        // add al, '0'
        e.Bytes({ 0xB4, 0x0E, 0xCD, 0x10 });            // teletype
        e.Byte(0xE2); e.Rel8("pd_out");                 // loop
        e.Byte(0xC3);

        // ---- защищённый режим (32-битный код) ----

        e.Label("pm32");
        e.Bytes({ 0x66, 0xB8, 0x10, 0x00 });            // mov ax, 10h
        e.Bytes({ 0x8E, 0xD8, 0x8E, 0xC0, 0x8E, 0xD0, 0x8E, 0xE0, 0x8E, 0xE8 });
        e.Byte(0xBC); e.Dword(0x00090000);              // mov esp, 90000h

        // каталог страниц 20000h (пустой) и таблица 21000h: первые 4 МБ один к одному
        e.Byte(0xBF); e.Dword(0x20000);                 // mov edi, 20000h
        e.Bytes({ 0x31, 0xC0 });                        // xor eax, eax
        e.Byte(0xB9); e.Dword(1024);                    // mov ecx, 1024
        e.Bytes({ 0xF3, 0xAB });                        // rep stosd
        e.Byte(0xBF); e.Dword(0x21000);                 // mov edi, 21000h
        e.Byte(0xB8); e.Dword(3);                       // mov eax, 3
        e.Byte(0xB9); e.Dword(1024);                    // mov ecx, 1024
        e.Label("pt_fill");
        e.Byte(0xAB);                                   // stosd
        e.Byte(0x05); e.Dword(0x1000);                  // add eax, 1000h
        e.Byte(0xE2); e.Rel8("pt_fill");                // loop
        e.Bytes({ 0xC7, 0x05 }); e.Dword(0x20000); e.Dword(0x21003);   // mov dword [20000h], 21003h
        e.Byte(0xB8); e.Dword(0x20000);                 // mov eax, 20000h
        e.Bytes({ 0x0F, 0x22, 0xD8 });                  // mov cr3, eax
        e.Bytes({ 0x0F, 0x20, 0xC0 });                  // mov eax, cr0
        e.Byte(0x0D); e.Dword(0x80000000);              // or eax, 80000000h
        e.Bytes({ 0x0F, 0x22, 0xC0 });                  // mov cr0, eax
        e.Bytes({ 0xEB, 0x00 });                        // jmp $+2

        // PIC: ведущий на 20h, ведомый на 28h, разрешены IRQ0 и IRQ1
        e.Bytes({ 0xB0, 0x11, 0xE6, 0x20, 0xE6, 0xA0 });
        e.Bytes({ 0xB0, 0x20, 0xE6, 0x21 });
        e.Bytes({ 0xB0, 0x28, 0xE6, 0xA1 });
        e.Bytes({ 0xB0, 0x04, 0xE6, 0x21 });
        e.Bytes({ 0xB0, 0x02, 0xE6, 0xA1 });
        e.Bytes({ 0xB0, 0x01, 0xE6, 0x21, 0xE6, 0xA1 });
        e.Bytes({ 0xB0, 0xFC, 0xE6, 0x21 });
        e.Bytes({ 0xB0, 0xFF, 0xE6, 0xA1 });

        // IDT на 30000h: 48 шлюзов прерываний
        e.Byte(0xBF); e.Dword(0x30000);                 // mov edi, 30000h
        e.Bytes({ 0x31, 0xC9 });                        // xor ecx, ecx
        e.Label("idt_loop");
        e.Byte(0xB8); e.Abs32("exc");                   // mov eax, exc
        e.Bytes({ 0x83, 0xF9, 0x20 });                  // cmp ecx, 20h
        e.Byte(0x75); e.Rel8("idt_n1");
        e.Byte(0xB8); e.Abs32("irq0");
        e.Label("idt_n1");
        e.Bytes({ 0x83, 0xF9, 0x21 });                  // cmp ecx, 21h
        e.Byte(0x75); e.Rel8("idt_n2");
        e.Byte(0xB8); e.Abs32("irq1");
        e.Label("idt_n2");
        e.Bytes({ 0x89, 0xC2 });                        // mov edx, eax
        e.Byte(0x25); e.Dword(0xFFFF);                  // and eax, 0FFFFh
        e.Byte(0x0D); e.Dword(0x00080000);              // or eax, 80000h
        e.Byte(0xAB);                                   // stosd
        e.Bytes({ 0x81, 0xE2 }); e.Dword(0xFFFF0000);   // and edx, 0FFFF0000h
        e.Bytes({ 0x81, 0xCA }); e.Dword(0x8E00);       // or edx, 8E00h
        e.Bytes({ 0x89, 0xD0 });                        // mov eax, edx
        e.Byte(0xAB);                                   // stosd
        e.Byte(0x41);                                   // inc ecx
        e.Bytes({ 0x83, 0xF9, 0x30 });                  // cmp ecx, 30h
        e.Byte(0x72); e.Rel8("idt_loop");
        e.Bytes({ 0x0F, 0x01, 0x1D }); e.Abs32("idtr"); // lidt [idtr]
        e.Byte(0xFB);                                   // sti

        auto print32 = [&](const char* label, int row, int col, uint8_t attr)
        {
            e.Byte(0xBE); e.Abs32(label);               // mov esi, label
            e.Byte(0xBF); e.Dword(Screen(row, col));    // mov edi, экран
            e.Bytes({ 0xB4, attr });                    // mov ah, attr
            e.Byte(0xE8); e.Rel32("print32");
        };

        print32("mPm", 10, 2, 0x0A);
        print32("mPg", 11, 2, 0x0A);
        print32("mIrq", 12, 2, 0x0A);
        print32("mTicks", 14, 2, 0x0F);
        print32("mScan", 15, 2, 0x0F);
        print32("mHint", 17, 2, 0x07);
        print32("mDone", 18, 2, 0x07);

        e.Label("main");
        e.Byte(0xA1); e.Abs32("ticks");                 // mov eax, [ticks]
        e.Byte(0xBF); e.Dword(Screen(14, 26));
        e.Byte(0xE8); e.Rel32("hex32");
        e.Bytes({ 0x0F, 0xB6, 0x05 }); e.Abs32("lastcode");    // movzx eax, byte [lastcode]
        e.Byte(0xBF); e.Dword(Screen(15, 26));
        e.Byte(0xE8); e.Rel32("hex32");
        e.Byte(0xF4);                                   // hlt
        e.Byte(0xEB); e.Rel8("main");

        // print32: ESI — строка, EDI — экран, AH — атрибут
        e.Label("print32");
        e.Byte(0xAC);                                   // lodsb
        e.Bytes({ 0x84, 0xC0 });                        // test al, al
        e.Byte(0x74); e.Rel8("p32_done");
        e.Bytes({ 0x66, 0xAB });                        // stosw
        e.Byte(0xEB); e.Rel8("print32");
        e.Label("p32_done");
        e.Byte(0xC3);

        // hex32: EAX — число, EDI — экран
        e.Label("hex32");
        e.Byte(0xB9); e.Dword(8);                       // mov ecx, 8
        e.Label("hex_loop");
        e.Bytes({ 0xC1, 0xC0, 0x04 });                  // rol eax, 4
        e.Bytes({ 0x89, 0xC2 });                        // mov edx, eax
        e.Bytes({ 0x83, 0xE2, 0x0F });                  // and edx, 0Fh
        e.Bytes({ 0x8A, 0x92 }); e.Abs32("hexdigits");  // mov dl, [edx + hexdigits]
        e.Bytes({ 0x88, 0x17 });                        // mov [edi], dl
        e.Bytes({ 0xC6, 0x47, 0x01, 0x0E });            // mov byte [edi+1], 0Eh
        e.Bytes({ 0x83, 0xC7, 0x02 });                  // add edi, 2
        e.Byte(0xE2); e.Rel8("hex_loop");
        e.Byte(0xC3);

        // IRQ0: счётчик тиков
        e.Label("irq0");
        e.Bytes({ 0xFF, 0x05 }); e.Abs32("ticks");      // inc dword [ticks]
        e.Byte(0x50);                                   // push eax
        e.Bytes({ 0xB0, 0x20, 0xE6, 0x20 });            // EOI
        e.Byte(0x58);                                   // pop eax
        e.Byte(0xCF);                                   // iretd

        // IRQ1: последний скан-код
        e.Label("irq1");
        e.Byte(0x50);
        e.Bytes({ 0xE4, 0x60 });                        // in al, 60h
        e.Byte(0xA2); e.Abs32("lastcode");              // mov [lastcode], al
        e.Bytes({ 0xB0, 0x20, 0xE6, 0x20 });
        e.Byte(0x58);
        e.Byte(0xCF);

        // любое исключение: надпись EXC! и остановка
        e.Label("exc");
        e.Bytes({ 0xC7, 0x05 }); e.Dword(Screen(20, 0)); e.Dword(0x4F584F45);
        e.Bytes({ 0xC7, 0x05 }); e.Dword(Screen(20, 2)); e.Dword(0x4F214F43);
        e.Byte(0xFA);                                   // cli
        e.Label("exc_halt");
        e.Byte(0xF4);
        e.Byte(0xEB); e.Rel8("exc_halt");

        // ---- данные ----

        e.Align(4);
        e.Label("ticks"); e.Dword(0);
        e.Label("lastcode"); e.Byte(0);
        e.Align(2);
        e.Label("k10000"); e.Word(10000);
        e.Label("fpuOut"); e.Word(0);
        e.Label("hexdigits"); e.Text("0123456789ABCDEF");

        e.Label("vendor"); e.Dword(0);
        e.Label("vendor4"); e.Dword(0);
        e.Label("vendor8"); e.Dword(0);
        e.Byte(0);

        e.Align(8);
        e.Label("gdt");
        e.Bytes({ 0, 0, 0, 0, 0, 0, 0, 0 });
        e.Bytes({ 0xFF, 0xFF, 0x00, 0x00, 0x00, 0x9A, 0xCF, 0x00 });     // 08: код 4 ГБ
        e.Bytes({ 0xFF, 0xFF, 0x00, 0x00, 0x00, 0x92, 0xCF, 0x00 });     // 10: данные 4 ГБ
        e.Label("gdtr"); e.Word(23); e.Abs32("gdt");
        e.Label("idtr"); e.Word(0x30 * 8 - 1); e.Dword(0x30000);

        auto text = [&](const char* label, const char* s)
        {
            e.Label(label);
            e.Text(s);
            e.Byte(0);
        };

        text("sTitle", " Dimobox PC demo disk \r\n");
        text("sSub", "This disk checks the emulated PC: BIOS, CPU, memory and keyboard.\r\n\r\n");
        text("sCpu", "CPU vendor:      ");
        text("sCrLf", "\r\n");
        text("sMem", "Extended memory: ");
        text("sKb", " KB\r\n");
        text("sFpu", "FPU (x87):       pi x 10000 = ");
        text("sVgaKey", "\r\nPress any key for the VGA 640x480 16-color test...");
        text("sVga", " VGA 640x480, 16 colors. Press any key to continue. ");
        text("sBack", "VGA test done.\r\n");
        text("sVesaKey", "\r\nPress any key for the VESA 1024x768 256-color test...");
        text("sVesaBack", "VGA and VESA tests done.\r\n");
        text("sKey", "\r\nPress any key to switch to protected mode...");
        text("sGot", "\a\r\nKey received:    ");
        text("sPm", "\r\n\r\nEntering 32-bit protected mode with paging...\r\n");

        text("mPm", "Protected mode: ON (32-bit flat segments, ring 0)");
        text("mPg", "Paging: ON (first 4 MB mapped 1:1, CR3 = 00020000h)");
        text("mIrq", "Interrupts: PIC remapped to 20h, IRQ0 timer, IRQ1 keyboard");
        text("mTicks", "Timer ticks (IRQ0):");
        text("mScan", "Last scancode (IRQ1):");
        text("mHint", "Press keys: the scancode changes on every press and release.");
        text("mDone", "If the tick counter grows, protected mode and interrupts work.");

        e.Finish();

        return e.code;
    }


    std::vector<uint8_t> BuildBootSector(int sectors)
    {
        X86Emitter b(0x7C00);

        b.Byte(0xFA);                                   // cli
        b.Bytes({ 0x31, 0xC0, 0x8E, 0xD8, 0x8E, 0xC0, 0x8E, 0xD0 });     // ds = es = ss = 0
        b.Bytes({ 0xBC, 0x00, 0x7C });                  // mov sp, 7C00h
        b.Byte(0xFB);                                   // sti
        b.Bytes({ 0x88, 0x16 }); b.Abs16("drive");      // mov [drive], dl

        b.Byte(0xBE); b.Abs16("msg");                   // mov si, msg
        b.Label("p");
        b.Byte(0xAC);
        b.Bytes({ 0x84, 0xC0 });
        b.Byte(0x74); b.Rel8("pd");
        b.Bytes({ 0xB4, 0x0E, 0xBB, 0x07, 0x00, 0xCD, 0x10 });
        b.Byte(0xEB); b.Rel8("p");
        b.Label("pd");

        b.Byte(0xB8); b.Word((uint16_t)(0x0200 | sectors));   // mov ax, 02NNh
        b.Bytes({ 0xB9, 0x02, 0x00 });                  // mov cx, 0002h
        b.Bytes({ 0xB6, 0x00 });                        // mov dh, 0
        b.Bytes({ 0x8A, 0x16 }); b.Abs16("drive");      // mov dl, [drive]
        b.Bytes({ 0xBB, 0x00, 0x80 });                  // mov bx, 8000h
        b.Bytes({ 0xCD, 0x13 });                        // int 13h
        b.Byte(0x72); b.Rel8("err");                    // jc err
        b.Bytes({ 0xEA, 0x00, 0x80, 0x00, 0x00 });      // jmp 0000:8000h

        b.Label("err");
        b.Byte(0xBE); b.Abs16("emsg");
        b.Label("e");
        b.Byte(0xAC);
        b.Bytes({ 0x84, 0xC0 });
        b.Byte(0x74); b.Rel8("halt");
        b.Bytes({ 0xB4, 0x0E, 0xBB, 0x07, 0x00, 0xCD, 0x10 });
        b.Byte(0xEB); b.Rel8("e");
        b.Label("halt");
        b.Byte(0xF4);
        b.Byte(0xEB); b.Rel8("halt");

        b.Label("drive"); b.Byte(0);
        b.Label("msg"); b.Text("Dimobox demo: loading...\r\n"); b.Byte(0);
        b.Label("emsg"); b.Text("Disk read error\r\n"); b.Byte(0);

        b.Fill(0x7DFE);
        b.Bytes({ 0x55, 0xAA });

        b.Finish();

        return b.code;
    }

}



std::vector<uint8_t> BuildPcDemoImage()
{
    std::vector<uint8_t> program = BuildProgram();

    int sectors = (int)((program.size() + 511) / 512);

    std::vector<uint8_t> image(1474560, 0);

    std::vector<uint8_t> boot = BuildBootSector(sectors);

    std::copy(boot.begin(), boot.end(), image.begin());
    std::copy(program.begin(), program.end(), image.begin() + 512);

    return image;
}



namespace
{

    // число в формате ISO 9660 «оба порядка байт»
    void Both32(uint8_t* p, uint32_t v)
    {
        for (int i = 0; i < 4; i++)
        {
            p[i] = (uint8_t)(v >> (8 * i));
            p[7 - i] = (uint8_t)(v >> (8 * i));
        }
    }

    void Both16(uint8_t* p, uint16_t v)
    {
        p[0] = (uint8_t)v;
        p[1] = (uint8_t)(v >> 8);
        p[2] = (uint8_t)(v >> 8);
        p[3] = (uint8_t)v;
    }

    void Padded(uint8_t* p, const char* text, int size)
    {
        for (int i = 0; i < size; i++)
        {
            p[i] = *text ? (uint8_t)*text++ : ' ';
        }
    }

    // запись каталога ISO 9660 (34 байта, имя из одного байта)
    void DirRecord(uint8_t* p, uint32_t extent, uint32_t size, uint8_t name)
    {
        p[0] = 34;
        Both32(p + 2, extent);
        Both32(p + 10, size);
        p[25] = 0x02;       // каталог
        Both16(p + 28, 1);
        p[32] = 1;
        p[33] = name;
    }

    bool WriteBytes(const std::string& path, const std::vector<uint8_t>& data)
    {
        std::filesystem::path p(std::u8string(reinterpret_cast<const char8_t*>(path.data()), path.size()));

        FILE* f = nullptr;

        if (_wfopen_s(&f, p.wstring().c_str(), L"wb") != 0 || !f)
        {
            return false;
        }

        bool ok = fwrite(data.data(), 1, data.size(), f) == data.size();

        fclose(f);

        return ok;
    }

}



std::vector<uint8_t> BuildPcDemoIso()
{
    std::vector<uint8_t> floppy = BuildPcDemoImage();

    // 16 — основной дескриптор, 17 — El Torito, 18 — конец набора, 19 — каталог загрузки,
    // 20 — корневой каталог, 21.. — образ дискеты
    const uint32_t imageLba = 21;
    const uint32_t imageSectors = (uint32_t)(floppy.size() / 2048);
    const uint32_t total = imageLba + imageSectors;

    std::vector<uint8_t> iso((size_t)total * 2048, 0);

    uint8_t* pvd = &iso[16 * 2048];

    pvd[0] = 1;
    std::memcpy(pvd + 1, "CD001", 5);
    pvd[6] = 1;
    Padded(pvd + 8, "DIMOBOX", 32);
    Padded(pvd + 40, "DIMOBOX_DEMO", 32);
    Both32(pvd + 80, total);
    Both16(pvd + 120, 1);
    Both16(pvd + 124, 1);
    Both16(pvd + 128, 2048);
    DirRecord(pvd + 156, 20, 2048, 0);
    Padded(pvd + 318, "DIMOBOXCORE", 128);
    pvd[881] = 1;

    uint8_t* boot = &iso[17 * 2048];

    std::memcpy(boot + 1, "CD001", 5);
    boot[6] = 1;
    std::memcpy(boot + 7, "EL TORITO SPECIFICATION", 23);
    boot[0x47] = 19;

    uint8_t* end = &iso[18 * 2048];

    end[0] = 0xFF;
    std::memcpy(end + 1, "CD001", 5);
    end[6] = 1;

    uint8_t* catalog = &iso[19 * 2048];

    catalog[0] = 1;
    catalog[0x1E] = 0x55;
    catalog[0x1F] = 0xAA;

    uint16_t sum = 0;

    for (int i = 0; i < 32; i += 2)
    {
        sum = (uint16_t)(sum + (catalog[i] | (catalog[i + 1] << 8)));
    }

    uint16_t fix = (uint16_t)(0x10000 - sum);

    catalog[0x1C] = (uint8_t)fix;
    catalog[0x1D] = (uint8_t)(fix >> 8);

    uint8_t* entry = catalog + 32;

    entry[0] = 0x88;        // загрузочная запись
    entry[1] = 0x02;        // эмуляция дискеты 1.44 МБ
    entry[6] = 1;
    entry[8] = (uint8_t)imageLba;

    uint8_t* root = &iso[20 * 2048];

    DirRecord(root, 20, 2048, 0);
    DirRecord(root + 34, 20, 2048, 1);

    std::copy(floppy.begin(), floppy.end(), iso.begin() + (size_t)imageLba * 2048);

    return iso;
}



bool CreatePcDemoIso(const std::string& path)
{
    return WriteBytes(path, BuildPcDemoIso());
}



bool CreatePcDemoFloppy(const std::string& path)
{
    std::vector<uint8_t> image = BuildPcDemoImage();

    std::filesystem::path p(std::u8string(reinterpret_cast<const char8_t*>(path.data()), path.size()));

    FILE* f = nullptr;

    if (_wfopen_s(&f, p.wstring().c_str(), L"wb") != 0 || !f)
    {
        return false;
    }

    bool ok = fwrite(image.data(), 1, image.size(), f) == image.size();

    fclose(f);

    return ok;
}
